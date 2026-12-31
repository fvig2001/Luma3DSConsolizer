// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Remote input for GBA games. Runs inside of whatever controls the GBA mode on the ARM11.

    Like the ARM7 version this has its own stack and gets a bit of time regularly. So it doesn't matter if the host has
    threads. The host also provides the clock.
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "remote_input_arm11.h"
#include "wifi/input_redirection.h"
#include "wifi/wifi.h"

#define STACK_WORDS  (0x4000u / 4)
#define RETRY_MS     (5000u)

void coSwitch(void **oldSp, void *newSp);

DsrShared g_shared = {0};
u32 g_ioBase = 0;

static RiHost g_host;
alignas(8) static u32 g_stack[STACK_WORDS];
static void *g_sp, *g_hostSp;
static u32 g_startTicks, g_budget;
static u32 g_lastTicks, g_ms, g_restTicks;

static void publish(void)
{
	const WifiStatus *const status = wifiGetStatus();
	g_shared.step             = status->step;
	g_shared.bootStep         = status->bootStep;
	g_shared.disconnectReason = status->disconnectReason;
	if(status->rejectedCmd != 0) g_shared.rejectedCmd = status->rejectedCmd;

	const u8 *const ip = wifiGetIp();
	if(ip != NULL) for(u32 i = 0; i < 4; i++) g_shared.ip[i] = ip[i];
	g_shared.connected = ip != NULL;
	g_shared.pressed   = inputRedirectionGetPressed();
	g_shared.touch     = inputRedirectionGetTouch();
	g_shared.packets   = inputRedirectionGetPackets();
	if(inputRedirectionHomePressed()) g_shared.home++;
	if(inputRedirectionPowerPressed()) g_shared.power++;
}

u32 getMs(void)
{
	const u32 now = g_host.getTicks();
	g_restTicks += now - g_lastTicks;
	g_lastTicks = now;

	const u32 ms = g_restTicks / g_host.ticksPerMs;
	g_restTicks -= ms * g_host.ticksPerMs;
	g_ms += ms;
	g_shared.frames = (u32)((u64)g_ms * 4 / 67); // The input code counts in frames.

	return g_ms;
}

void coYield(void)
{
	publish();
	coSwitch(&g_sp, g_hostSp);
}

void coPoll(void)
{
	if(g_host.getTicks() - g_startTicks >= g_budget) coYield();
}

void coWait(void)
{
	coPoll();
}

void coBlock(const bool block)
{
	(void)block; // Only the ARM7 needs this.
}

void TIMER_sleepMs(const u32 ms)
{
	const u32 start = getMs();
	do coYield(); while(getMs() - start <= ms); // Never shorter.
}

void TIMER_sleepUs(const u32 us)
{
	TIMER_sleepMs((us + 999) / 1000);
}

static u32 getRandom(void)
{
	// The WiFi code hashes this. The clock only makes sure that numbers are different when they are used again.
	static u32 pos = 0;
	const u32 val = g_shared.random[pos % 16];
	pos++;

	return val ^ g_host.getTicks() ^ pos<<24;
}

u32 PRNG_GetRand0(void)
{
	return getRandom();
}

u32 PRNG_GetRand1(void)
{
	return getRandom();
}

DsrTry* curTry(void)
{
	return (DsrTry*)&g_shared.tries[0];
}

static void __attribute__((noreturn)) stop(void)
{
	wifiStop();
	publish();
	g_shared.stopped = 1;
	while(true) coYield();
}

static void coMain(void)
{
	u32 res = 0;
	if(g_shared.networks[0].ssidSize == 0) res = DSR_ERR_NO_CONFIG;
	else if(g_shared.firmwareSize == 0) res = RI_ERR_NO_FIRMWARE;
	if(res != 0)
	{
		g_shared.error = res;
		stop(); // Trying again doesn't help.
	}

	while(g_shared.stop == 0)
	{
		const u32 start = getMs();
		g_shared.numTries++;
		memset(curTry(), 0, sizeof(DsrTry));
		res = wifiStart();
		if(res == 0)
		{
			g_shared.connectFrames = (getMs() - start) * 4 / 67;

			u32 last = getMs();
			while(res == 0 && g_shared.stop == 0)
			{
				coYield();
				const u32 now = getMs();
				res = wifiUpdate(now - last);
				last = now;
			}
		}
		if(res == 0) break; // The host wants us to stop.

		// wifiStart() and wifiUpdate() already turned everything off.
		g_shared.error     = res;
		g_shared.errorStep = wifiGetStatus()->step;
		g_shared.failures++;

		const u32 failed = getMs();
		while(getMs() - failed < RETRY_MS && g_shared.stop == 0) coYield();
	}

	stop();
}

static void run(uint32_t budgetUs)
{
	g_startTicks = g_host.getTicks();
	g_budget     = (u32)((u64)budgetUs * g_host.ticksPerMs / 1000);
	getMs(); // The clock may overflow while the code waits for something else.
	coSwitch(&g_hostSp, g_sp);
}

// Called by start.s.
const RiApi* startC(const RiHost *const host, const RiHeader *const header)
{
	g_host   = *host;
	g_ioBase = host->ioBase;
	memcpy(g_shared.random, host->random, sizeof(g_shared.random));
	if(header->size >= header->dataOffset + sizeof(RiData))
	{
		const RiData *const data = (const RiData*)((const u8*)header + header->dataOffset);
		const u32 maxSize = header->size - header->dataOffset - sizeof(RiData);
		memcpy(g_shared.networks, data->networks, sizeof(g_shared.networks));
		g_shared.firmware     = data->firmware;
		g_shared.firmwareSize = (data->firmwareSize <= maxSize ? data->firmwareSize : 0);
	}
	g_lastTicks = host->getTicks();

	// What coSwitch() expects: r3-r11 and the address to continue at.
	u32 *const sp = &g_stack[STACK_WORDS - 10];
	sp[9] = (u32)coMain;
	g_sp = sp;

	static const RiApi api = {run, &g_shared};
	return &api;
}
