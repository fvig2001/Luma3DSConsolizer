// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Remote input for DS games. Runs on the ARM7 next to the game.

    There are no threads and we must not use any of the game's hardware (timers, DMA, interrupts). So everything runs on
    a separate stack that gets a bit of time once per frame. The LCD's line counter is the only clock.
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "wifi/input_redirection.h"
#include "wifi/wifi.h"
#include "wifi/game_net.h"

#define REG_VCOUNT     (*(vu16*)0x04000006)
#define LINES          (263u)
#define STACK_WORDS    (0x2000u / 4)
#define STACK_PATTERN  (0x5AC3C35Au)
#define RETRY_MS       (5000u)
#define STABLE_MS      (60000u)
#define RESTART_MS     (5000u)

void coSwitch(void **oldSp, void *newSp);

// Per frame before we are connected. The sound of most games is updated every 82 lines so never stop it for longer.
#define CONNECT_LINES  (64u)
#define URGENT_LINES   (190u) // For the key exchange if it failed before. The router repeats its messages after a short time.

DsrShared g_shared = {0};

alignas(8) static u32 g_stack[STACK_WORDS];
static void *g_sp = NULL, *g_hostSp;
static u32 g_startLine, g_budget;

static u32 elapsedLines(void)
{
	const u32 line = REG_VCOUNT;
	return (line >= g_startLine ? line - g_startLine : line + LINES - g_startLine);
}

static void publish(void)
{
	const WifiStatus *const status = wifiGetStatus();
	g_shared.step             = status->step;
	g_shared.bootStep         = status->bootStep;
	g_shared.disconnectReason = status->disconnectReason;
	if(status->rejectedCmd != 0) g_shared.rejectedCmd = status->rejectedCmd; // Keep it for the next tries.

	const u8 *const ip = wifiGetIp();
	if(ip != NULL) for(u32 i = 0; i < 4; i++) g_shared.ip[i] = ip[i];
	g_shared.connected = ip != NULL;
	g_shared.pressed   = inputRedirectionGetPressed();
	g_shared.touch     = inputRedirectionGetTouch();
	g_shared.packets   = inputRedirectionGetPackets();
	if(inputRedirectionHomePressed()) g_shared.home++;
	if(inputRedirectionPowerPressed()) g_shared.power++;
}

void coYield(void)
{
	publish();
	coSwitch(&g_sp, g_hostSp);
}

static bool g_blocking = false;
static u32 g_lastLine;

// Nobody calls run() in a block so we have to count the frames ourselves.
static void countFrames(void)
{
	const u32 line = REG_VCOUNT;
	if(line < g_lastLine)
	{
		g_shared.frames++;
		g_shared.blockFrames++;
	}
	g_lastLine = line;
}

void coBlock(const bool block)
{
	if(block == g_blocking) return;

	if(block) coYield(); // Start with a full frame.
	g_lastLine = REG_VCOUNT;
	g_blocking = block;
}

void coPoll(void)
{
	if(g_blocking)                         countFrames();
	else if(elapsedLines() >= g_budget) coYield();
}

static bool g_keysFailed = false;

static bool isKeyExchange(void)
{
	const WifiStep step = wifiGetStatus()->step;
	return step == WIFI_STEP_MSG1 || step == WIFI_STEP_MSG3;
}

static bool isUrgent(void)
{
	return g_keysFailed && isKeyExchange();
}

void coWait(void)
{
	if(g_blocking || g_shared.connected || isUrgent()) coPoll();
	else                                               coYield(); // Leave the time to the game.
}

u32 getMs(void)
{
	return g_shared.frames * 67 / 4; // 59.83 frames per second.
}

void TIMER_sleepMs(const u32 ms)
{
	if(g_blocking)
	{
		// 15.7 lines per ms.
		u32 last = REG_VCOUNT;
		for(u32 lines = ms * 16 + 1; lines > 0;)
		{
			countFrames();
			const u32 line = REG_VCOUNT;
			if(line == last) continue;
			last = line;
			lines--;
		}
		return;
	}

	const u32 start = getMs();
	do coYield(); while(getMs() - start < ms);
}

void TIMER_sleepUs(const u32 us)
{
	TIMER_sleepMs(us / 1000);
}

static u32 getRandom(void)
{
	// The WiFi code hashes this. The counters only make sure that numbers are different when they are used again.
	static u32 pos = 0;
	const u32 val = g_shared.random[pos % 16];
	pos++;

	return val ^ g_shared.frames ^ (u32)REG_VCOUNT<<16 ^ pos<<25;
}

u32 PRNG_GetRand0(void)
{
	return getRandom();
}

u32 PRNG_GetRand1(void)
{
	return getRandom();
}

static void stopIfRequested(void)
{
	if(g_shared.stop == 0) return;

	wifiStop();
	publish();
	g_shared.stopped = 1;
	while(true) coYield();
}

static bool isConfigured(void)
{
	for(u32 i = 0; i < DSR_MAX_NETWORKS; i++)
		if(g_shared.networks[i].ssidSize != 0) return true;

	return false;
}

DsrTry* curTry(void)
{
	const u32 num = g_shared.numTries;
	return (DsrTry*)&g_shared.tries[num == 0 ? 0 : (num > DSR_MAX_TRIES ? DSR_MAX_TRIES : num) - 1];
}

static void coMain(void)
{
	u32 variant = 0;
	bool worked = false;
	// After losing the connection. The game gets slower during each try, so wait longer each time.
	static const u8 retrySeconds[5] = {0, 5, 15, 30, 60};
	u32 retries = 0;
	if(!isConfigured()) g_shared.error = DSR_ERR_NO_CONFIG;

	while(true)
	{
		stopIfRequested();
		if(!isConfigured())
		{
			coYield();
			continue;
		}

		const u32 start = g_shared.frames;
		g_shared.numTries++;
		memset(curTry(), 0, sizeof(DsrTry));
		curTry()->variant = variant;
		bool broken = false;
		u32 res = wifiStart();
		if(res == 0)
		{
			g_shared.connectFrames = g_shared.frames - start;
			g_shared.maxLines = 0;
			worked = true;

			const u32 connected = getMs();
			u32 last = connected;
			while(res == 0)
			{
				coYield();
				stopIfRequested();

				const u32 now = getMs();
				res = wifiUpdate(now - last);
				last = now;
			}
			if(last - connected >= STABLE_MS) retries = 0;
			// The chip doesn't answer anymore. Most likely a soft reset: The game has set up the hardware again.
			broken = res != WIFI_ERR_DISCONNECTED && res != WIFI_ERR_LOST;
		}

		coBlock(false);

		// Keep the state for debugging. wifiStart() and wifiUpdate() already turned everything off.
		if(isKeyExchange()) g_keysFailed = true;
		g_shared.error     = res;
		g_shared.errorStep = wifiGetStatus()->step;
		curTry()->error = res;
		curTry()->step  = wifiGetStatus()->step;
		if(!worked) variant = (variant + 1) % 4;
		if(g_shared.failures == 0)
		{
			g_shared.firstError = res;
			g_shared.firstStep  = wifiGetStatus()->step<<8 | wifiGetStatus()->bootStep;
		}
		g_shared.failures++;

		u32 delay = RETRY_MS;
		if(broken) delay = RESTART_MS; // Don't use the hardware before the game has finished its startup. Not counted.
		else if(worked)
		{
			delay = retrySeconds[retries] * 1000u;
			if(retries < sizeof(retrySeconds) - 1) retries++;
		}
		const u32 failed = getMs();
		while(getMs() - failed < delay && g_shared.stop == 0) coYield();
	}
}

// See gameNetSetDebugDefault(). Like the one in host.c without the buttons.
static void debugFill(u32 *const out)
{
	out[2] = *(vu32*)0x027FFE0C; // Game code.
	out[3] = g_shared.frames & 0xFFFFFFu;
	for(u32 i = 0; i < 8; i++) out[4 + i] = g_shared.net[i];
	gameWmDebug(&out[12]);
	if(g_shared.hostDebug != NULL) g_shared.hostDebug(out);
	out[118] = g_shared.stackUsed;
	out[119] = g_shared.keyLines;
}

void run(uint32_t lines)
{
	const u32 frames = (lines>>16 == 0 ? 1 : (lines>>16) - 1); // See DSR_RUN().
	lines &= 0xFFFF;

	g_startLine = REG_VCOUNT;
	if(g_shared.connected) g_budget = lines;
	else                   g_budget = (isUrgent() ? URGENT_LINES : CONNECT_LINES);
	const bool keys = isKeyExchange();
	g_shared.frames += frames;

	const bool first = g_sp == NULL;
	if(first)
	{
		g_shared.netCheck = gameNetCheck;
		g_shared.netMagic = DSR_NET_MAGIC;
		gameNetSetDebugDefault(debugFill);
		g_shared.debugMagic = DSR_DEBUG_MAGIC;

		for(u32 i = 0; i < STACK_WORDS; i++) g_stack[i] = STACK_PATTERN;

		// What coSwitch() expects: r4-r11 and the address to continue at.
		u32 *const sp = &g_stack[STACK_WORDS - 9];
		memset(sp, 0, 8 * 4);
		sp[8] = (u32)coMain;
		g_sp = sp;
	}
	coSwitch(&g_hostSp, g_sp);

	// Check a bit of the stack per frame.
	static u32 unused = 0;
	for(u32 i = 0; i < 16; i++)
	{
		if(unused < STACK_WORDS && g_stack[unused] == STACK_PATTERN) unused++;
		else
		{
			g_shared.stackUsed = (STACK_WORDS - unused) * 4;
			unused = 0;
			break;
		}
	}

	const u32 used = elapsedLines();
	g_shared.lines = used;
	if(keys) g_shared.keyLines += used;
	if(!first && used > g_shared.maxLines) g_shared.maxLines = used;
}
