// SPDX-License-Identifier: GPL-3.0-or-later
// Native test of HOME, POWER and the in-game menu in DSi mode. extract.py takes the functions out of host.c.
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "types.h"
#include "platform.h"
DsrShared g_shared;
static u32 dsrFrame = 1000, vbits, timer, shared[16], left, runs;
static DsrMenu menu;
static struct { const volatile uint32_t *valueBits; volatile uint32_t *saveTimer; DsrMenu *menu; } g_config = {&vbits, &timer, &menu};
enum { WAITING, CONNECTING, RUNNING, OFF };
static struct { u32 state, lastRun, connectFrames; } g_hostStatus;
static bool g_worked, off, busy;
static u32 g_lostFailures, g_homeCount, g_homeFrame, g_powerCount, g_powerFrame, g_menuFrame;
static bool g_wantHome, g_wantPower;
static u16 wifiIrq;
static bool spiBusy(void) { return busy; }
static void setPowerOff(const bool o) { off = o; }
static void leaveToHome(void) { left++; g_wantHome = false; }
static vu32* sharedAddr(void) { return shared; }
static void run(u32 lines) { runs++; }
static void runCore(u32 lines) { runs++; }
static volatile bool g_coreRuns;
#include "host.inc"
#undef REG_WIFIIRQ
#define REG_WIFIIRQ wifiIrq
#include "host2.inc"
static void frame(void) { dsrFrame++; checkHomePower(false, 0); openMenu(); }
int main(void)
{
	// Nothing happens and nothing is shown before we are connected.
	updateMenuStatus(); assert(menu.status[0] == 0 && menu.status[1] == 0);
	g_shared.home = 1; frame(); assert(shared[5] == 0);
	g_homeCount = 1; g_hostStatus.state = RUNNING; g_shared.connected = 1; g_shared.pressed = 0xF801;
	g_shared.ip[0] = 192; g_shared.ip[1] = 168; g_shared.ip[2] = 1; g_shared.ip[3] = 206;

	// HOME opens the menu, but not while saving.
	vbits = IGM_ACCESSIBLE; timer = 60; g_shared.home++; frame(); assert(shared[5] == 0);
	for(int i = 0; i < 59; i++) { timer--; frame(); }
	assert(shared[5] == 0); timer = 0; frame(); assert(shared[5] == OPEN_MENU);
	shared[5] = 0; assert(menuFrame(1) == 0x801 && g_menuFrame == 0);
	assert(menu.status[0] == 0xA8C0<<8 && menu.status[1] == (0xCE01<<8 | 2<<24));
	g_shared.home++; menuFrame(0); assert(left == 0);       // Too early, an accident.
	for(int i = 0; i < 40; i++) menuFrame(0);
	assert(left == 0);

	// Connecting again in the menu.
	g_shared.connected = 0; g_shared.failures = 1; assert(menuFrame(0) == 0 && menu.status[0] == 0 && menu.status[1] == 1<<24);
	g_shared.connected = 1; assert(menuFrame(0) == 0x801 && menu.status[1]>>24 == 2);

	// HOME again leaves the game, but not while saving. There are no interrupts so the menu must count the time.
	timer = 50; g_shared.home++; menuFrame(0); assert(left == 0);
	for(int i = 0; i < 10; i++) menuFrame(0);
	assert(left == 1 && timer == 0);
	frame(); assert(shared[5] == 0);                        // Closed. It must not open again.

	// Given up: Too late or the game is talking to another DS.
	g_shared.home++; frame(); assert(shared[5] == OPEN_MENU); wifiIrq = 1; frame(); assert(shared[5] == 0);
	wifiIrq = 0; frame(); assert(shared[5] == 0);
	g_shared.home++; for(int i = 0; i < 200; i++) frame(); assert(shared[5] == 0);

	// Without the menu HOME must be pressed twice.
	vbits = 0; left = 0;
	g_shared.home++; frame(); for(int i = 0; i < 130; i++) frame(); g_shared.home++; frame(); assert(left == 0 && shared[5] == 0);
	g_shared.home++; frame(); assert(left == 1);

	// POWER once, in the game and in the menu. Doesn't keep asking.
	for(int i = 0; i < 2; i++)
	{
		busy = true; g_shared.power++; if(i) menuFrame(0); else frame(); assert(!off);
		busy = false; if(i) menuFrame(0); else frame(); assert(off);
		for(int j = 0; j < 10; j++) { if(i) menuFrame(0); else frame(); }
		assert(!off);
	}

	// Gives up after some tries.
	g_worked = true; g_shared.connected = 0; menuFrame(0); g_shared.failures += RECONNECT_TRIES; menuFrame(0);
	assert(g_hostStatus.state == OFF && menu.status[1] == 3<<24 && menuFrame(0) == 0);
	puts("DSi mode menu test OK");
}
