// SPDX-License-Identifier: GPL-3.0-or-later
// Runs main.c of the ARM11 binary on a PC like a host would do it. The WiFi code is replaced.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

// Same job as coSwitch() in start.s. The saved stack pointers are replaced by contexts.
static ucontext_t g_hostCtx, g_coCtx;
static int g_inCo = 0;
void coSwitch(void **oldSp, void *newSp);
#include "../source/arm11/main.c"

static char g_coStack[65536];
void coSwitch(void **oldSp, void *newSp)
{
	(void)oldSp; (void)newSp;
	g_inCo = !g_inCo;
	if(g_inCo) swapcontext(&g_hostCtx, &g_coCtx);
	else swapcontext(&g_coCtx, &g_hostCtx);
}

#define CHECK(x) do { if(!(x)) { printf("check failed: %s (line %d)\n", #x, __LINE__); exit(1); } } while(0)

// ---- WiFi ----
static WifiStatus g_status;
static u32 g_starts, g_updates, g_stops, g_failStarts, g_failUpdate, g_msSum;
static bool g_on;
static const u8 IP[4] = {192, 168, 1, 77};
const WifiStatus* wifiGetStatus(void) { return &g_status; }
const u8* wifiGetIp(void) { return g_on ? IP : NULL; }
u32 wifiStart(void)
{
	g_starts++;
	TIMER_sleepMs(100);
	if(g_failStarts != 0) { g_failStarts--; return WIFI_ERR_NOT_FOUND; }
	g_on = true;
	return 0;
}
u32 wifiUpdate(const u32 ms)
{
	g_updates++; g_msSum += ms;
	if(g_failUpdate) { g_failUpdate = 0; g_on = false; return WIFI_ERR_DISCONNECTED; }
	return 0;
}
void wifiStop(void) { g_stops++; g_on = false; }
u16 inputRedirectionGetPressed(void) { return g_on ? 0x805 : 0; }
u32 inputRedirectionGetTouch(void) { return 0; }
u32 inputRedirectionGetPackets(void) { return 0; }
static bool g_home;
bool inputRedirectionHomePressed(void) { const bool h = g_home; g_home = false; return h; }
bool inputRedirectionPowerPressed(void) { return false; }

// ---- Host ----
static u32 g_ticks = 0xFFFFF000u; // Overflows early.
static u32 getTicks(void) { return g_ticks += 10; }

int main(int argc, char **argv)
{
	const bool noConfig = argc > 1 && strcmp(argv[1], "config") == 0, noFw = argc > 1 && strcmp(argv[1], "fw") == 0;
	static struct { RiHeader header; u32 bss[4]; RiData data; u8 fw[4]; } file = {{RI_MAGIC, RI_VERSION, sizeof(file), 0, offsetof(__typeof__(file), data)}};
	if(!noConfig) { memcpy(file.data.networks[0].ssid, "Home", 4); file.data.networks[0].ssidSize = 4; memset(file.data.networks[0].pmk, 0xAB, 32); }
	file.data.firmwareSize = (noFw ? 5 : 4); // 5: Bigger than the file.
	const RiHost host = {0x10100000, getTicks, 1000, {1, 2, 3}};
	const RiApi *const api = startC(&host, &file.header);
	getcontext(&g_coCtx); g_coCtx.uc_stack.ss_sp = g_coStack; g_coCtx.uc_stack.ss_size = sizeof(g_coStack); makecontext(&g_coCtx, coMain, 0);

	#define RUN(n) for(u32 i = 0; i < (n); i++) { g_ticks += 16000; api->run(500); }
	if(noConfig || noFw)
	{
		RUN(3);
		CHECK(api->shared->stopped && g_starts == 0 && api->shared->error == (noConfig ? DSR_ERR_NO_CONFIG : RI_ERR_NO_FIRMWARE));
		return 0;
	}
	g_failStarts = 1;
	RUN(20);
	CHECK(api->shared->failures == 1 && api->shared->error == WIFI_ERR_NOT_FOUND && !api->shared->connected);
	RUN(250); // Waits 5 seconds before it tries again: 313 frames of 16 ms.
	CHECK(g_starts == 1);
	RUN(80);
	CHECK(g_starts == 2 && api->shared->connected && api->shared->pressed == 0x805 && memcmp((void*)api->shared->ip, IP, 4) == 0);
	CHECK(api->shared->networks[0].ssidSize == 4 && api->shared->networks[0].pmk[31] == 0xAB);
	g_home = true; RUN(2); CHECK(api->shared->home == 1);
	const u32 ms = g_msSum; RUN(100); CHECK(g_msSum - ms >= 1590 && g_msSum - ms <= 1610);
	g_failUpdate = 1; RUN(2); CHECK(!api->shared->connected && api->shared->pressed == 0 && api->shared->failures == 2);
	RUN(340); CHECK(api->shared->connected && g_starts == 3);
	api->shared->stop = 1; RUN(3); CHECK(api->shared->stopped && !api->shared->connected && g_stops == 1);
	RUN(400); CHECK(g_starts == 3);
	printf("ARM11 host test OK\n");
	return 0;
}
