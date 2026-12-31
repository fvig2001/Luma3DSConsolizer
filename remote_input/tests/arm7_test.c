// SPDX-License-Identifier: GPL-3.0-or-later
// Runs main.c of the ARM7 binary on a PC like a host would do it: When does it try to connect again and how much time
// does it take from the game? The WiFi code is replaced.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

// Same job as coSwitch() in start.s. The saved stack pointers are replaced by contexts.
static ucontext_t g_hostCtx, g_coCtx;
static int g_inCo = 0;
#include "../source/arm7/main.c"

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
#define CHIP_ERROR  (0x400000u) // What tmio.c returns if the chip doesn't answer.
static WifiStatus g_status;
static u32 g_starts, g_stops, g_startError, g_updateError, g_msSum;
static WifiStep g_failStep = WIFI_STEP_SCAN;
static bool g_on;
static const u8 IP[4] = {192, 168, 1, 77};
const WifiStatus* wifiGetStatus(void) { return &g_status; }
void gameNetCheck(void) {}
void gameWmDebug(u32 *const out) { (void)out; }
void gameNetSetDebugDefault(const GameNetDebugFunc fill) { (void)fill; }
const u8* wifiGetIp(void) { return g_on ? IP : NULL; }
u32 wifiStart(void)
{
	const u32 res = g_startError;
	g_starts++;
	g_status.step = g_failStep;
	coYield();
	if(res != 0) return res;
	g_status.step = WIFI_STEP_IP;
	g_on = true;
	return 0;
}
u32 wifiUpdate(const u32 ms)
{
	g_msSum += ms;
	if(g_updateError == 0) return 0;
	const u32 res = g_updateError;
	g_updateError = 0;
	g_on = false;
	return res;
}
void wifiStop(void) { g_stops++; g_on = false; }
u16 inputRedirectionGetPressed(void) { return g_on ? 0x805 : 0; }
u32 inputRedirectionGetTouch(void) { return 0; }
u32 inputRedirectionGetPackets(void) { return 0; }
static bool g_home;
bool inputRedirectionHomePressed(void) { const bool h = g_home; g_home = false; return h; }
bool inputRedirectionPowerPressed(void) { return false; }

// ---- Host ----
static void frames(const u32 n) { for(u32 i = 0; i < n; i++) run(DSR_RUN(1, 20)); }

// Seconds until the next try, rounded. The game runs at about 60 frames per second.
static u32 secondsToNextTry(void)
{
	const u32 old = g_starts;
	u32 n = 0;
	while(g_starts == old && n < 10000) { frames(1); n++; }
	CHECK(g_starts == old + 1);
	return (n + 30) / 60;
}

static void connectNow(void)
{
	g_startError = 0;
	frames(5);
	CHECK(g_shared.connected);
}

int main(int argc, char **argv)
{
	if(mmap((void*)0x4000000, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) return 1;
	getcontext(&g_coCtx); g_coCtx.uc_stack.ss_sp = g_coStack; g_coCtx.uc_stack.ss_size = sizeof(g_coStack); makecontext(&g_coCtx, coMain, 0);
	if(argc > 1) // Without networks.
	{
		frames(1000);
		CHECK(g_starts == 0 && g_shared.error == DSR_ERR_NO_CONFIG);
		return 0;
	}
	g_shared.networks[1].ssidSize = 4;

	// It never worked: Always the same time, but with other settings each time.
	g_startError = WIFI_ERR_NOT_FOUND; frames(2); CHECK(g_starts == 1 && g_shared.failures == 1);
	for(u32 i = 0; i < 5; i++)
	{
		CHECK(secondsToNextTry() == 5 && curTry()->variant == (i + 1) % 4);
		frames(1); CHECK(g_shared.failures == i + 2 && !g_shared.connected);
	}
	g_startError = 0; CHECK(secondsToNextTry() == 5); connectNow();
	CHECK(g_shared.pressed == 0x805 && memcmp((void*)g_shared.ip, IP, 4) == 0);
	g_home = true; frames(1); CHECK(g_shared.home == 1);

	// The host may not call it in every frame.
	u32 ms = g_msSum; frames(60); CHECK(g_msSum - ms >= 990 && g_msSum - ms <= 1020);
	ms = g_msSum; for(u32 i = 0; i < 20; i++) run(DSR_RUN(3, 20)); CHECK(g_msSum - ms >= 990 && g_msSum - ms <= 1020);
	ms = g_msSum; for(u32 i = 0; i < 20; i++) run(DSR_RUN(0, 20)); CHECK(g_msSum == ms);

	// The connection is lost: First immediately, then less often because it slows down the game.
	g_updateError = WIFI_ERR_LOST; g_startError = WIFI_ERR_NOT_FOUND;
	CHECK(secondsToNextTry() == 0); CHECK(g_shared.pressed == 0 && !g_shared.connected);
	static const u32 waits[6] = {5, 15, 30, 60, 60, 60};
	for(u32 i = 0; i < 6; i++) CHECK(secondsToNextTry() == waits[i]);

	// The waiting times start again only if the connection has worked for a minute.
	g_startError = 0; CHECK(secondsToNextTry() == 60); connectNow(); frames(30 * 60);
	g_updateError = WIFI_ERR_DISCONNECTED; CHECK(secondsToNextTry() == 60); connectNow(); frames(70 * 60);
	g_updateError = WIFI_ERR_DISCONNECTED; CHECK(secondsToNextTry() == 0); connectNow(); frames(70 * 60);

	// After a soft reset the chip doesn't answer. Wait until the game has finished its startup. The router may refuse the
	// first try then, so the next one must follow immediately.
	g_updateError = CHIP_ERROR; g_startError = WIFI_ERR_DISCONNECTED;
	CHECK(secondsToNextTry() == 5); CHECK(secondsToNextTry() == 0);
	g_startError = 0; CHECK(secondsToNextTry() == 5); connectNow(); frames(70 * 60);

	// Time per frame while connecting. More for the key exchange, but only if it failed before.
	g_updateError = WIFI_ERR_LOST; g_startError = WIFI_ERR_HANDSHAKE; g_failStep = WIFI_STEP_MSG1;
	CHECK(secondsToNextTry() == 0); frames(1); CHECK(g_budget == CONNECT_LINES);
	g_startError = 0; CHECK(secondsToNextTry() == 5); frames(1); CHECK(g_budget == URGENT_LINES);
	connectNow(); CHECK(g_budget == 20); // What the host wants.

	// Never again after the host has asked to stop.
	g_shared.stop = 1; frames(2); CHECK(g_shared.stopped && g_stops == 1 && !g_shared.connected);
	const u32 starts = g_starts; frames(10000); CHECK(g_starts == starts);
	printf("ARM7 reconnect test OK\n");
	return 0;
}
