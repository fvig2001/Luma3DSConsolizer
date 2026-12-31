// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Everything between the core and the game: Reads the network settings, connects after the start of the game and puts
    the received buttons where the game reads them. Used if the game was started without nds-bootstrap (launcher.c) or if
    the host has no space for this. In nds-bootstrap this is the DSi mode. In DS mode it has its own version in
    ds_remote_host.h, with the same 3 files for patching the game.
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "drivers/tmio.h"
#include "launcher.h"
#include "wifi/game_net.h"

#define REG_IPC_SYNC_CNT (*(vu16*)0x04000180)

#define REG_VCOUNT      (*(vu16*)0x04000006)
#define REG_TIMER(n)    (*(vu16*)(0x04000100 + (n) * 4))
#define REG_SPICNT      (*(vu16*)0x040001C0)
#define REG_SPIDATA     (*(vu16*)0x040001C2)
#define REG_IME         (*(vu32*)0x04000208)
#define REG_GPIO_WIFI   (*(vu16*)0x04004C04)
#define SPI_BUSY        BIT(7)

#define START_FRAME     (300u) // The game has finished its startup checks by then.
#define CONNECT_LINES   (200u) // Of 263. The rest is for the game.
#define CONNECT_FRAMES  (900u)
#define RECONNECT_TRIES (10u)  // Takes about 7 minutes because the core waits longer after each one.
#define KEY_LINES       (20u)  // Only used if many packets are waiting.
#define KEY_LAST_LINE   (165u) // So we never run in the VBlank. The game updates its graphics there.
#define VBLANK_LINES    (6u)   // If the game doesn't read its buttons often enough.
#define MENU_LINES      (100u) // The game is paused so there is more time than usual.
#define MENU_DELAY      (30u)  // Frames. So pressing HOME twice by accident doesn't leave the game.
#define MENU_TIMEOUT    (180u) // Frames. Don't open the menu much later than expected. Saving takes 60.
#define TWICE_FRAMES    (120u)
#define POWER_FRAMES    (10u)

#define REG_SOUNDVOL    (*(vu8*)0x04000500)
#define REG_I2CDATA     (*(vu8*)0x04004500)
#define REG_I2CCNT      (*(vu8*)0x04004501)
#define REG_WIFIIRQ     (*(vu16*)0x04808012) // W_IE like in nds-bootstrap. W_IF may stay set after a soft reset.
#define PM_CONTROL      (0u)
#define PM_POWER_OFF    BIT(6)
#define MCU_DEVICE      (0x4Au)

#define DSI_MODE        BIT(4)         // valueBits of nds-bootstrap. The launcher sets this one, too.
#define IGM_ACCESSIBLE  BIT(9)
#define OPEN_MENU       (0x4C4D4749u)  // "IGML"

void run(uint32_t lines);

// What the shared files expect from nds-bootstrap.
#define isSdk5 BIT(13)
static u32 valueBits;
static struct { const void *arm9destination; } g_game;
#define ndsHeader (&g_game)

static u32 dsrFrame = 0;

static int enterCriticalSection(void)
{
	const int old = REG_IME;
	REG_IME = 0;
	return old;
}

static void leaveCriticalSection(const int old)
{
	REG_IME = old;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "ds_remote_wl.h"
#include "ds_remote_keys.h"
#include "ds_remote_touch.h"
#pragma GCC diagnostic pop

enum { WAITING, CONNECTING, RUNNING, OFF };

typedef struct
{
	u32 portsel, clock, option, mask, gpio;
} WifiRegs;

// No network names, keys or addresses in here.
struct
{
	u32 magic;
	u32 frame, state;
	u32 networks;     // Bits 0-2: Usable settings found.
	u32 keyCalls, lastRun, vblankRuns, connectFrames;
	u32 maskChanges;  // Somebody else has used the controller while we were running.
	WifiRegs boot;    // Before the game has started.
	WifiRegs start;   // After START_FRAME. Different if the game has started the Wi-Fi chip itself.
	WifiRegs now;
	u32 wl[9];        // See dsrWl.
	u32 keys[4], tp[4];
} g_hostStatus = {.magic = 0x54534844}; // "DHST"
const u32 g_hostStatusSize = sizeof(g_hostStatus);

static DsrHostConfig g_config;
static bool g_worked = false;
static bool g_dsMemory = false; // Started by launcher.c.
static volatile bool g_coreRuns = false;
static u32 g_lostFailures; // Value of g_shared.failures when the connection was lost.

static u32 g_homeCount, g_homeFrame, g_powerCount;
static u32 g_powerFrame;   // When we asked to turn off the console. 0: Not.
static u32 g_menuFrame;    // When HOME was pressed to open the in-game menu. 0: Not.
static bool g_wantHome, g_wantPower;

static void readRegs(WifiRegs *const out)
{
	const Tmio *const regs = getTmioRegs(0);
	out->portsel = regs->sd_portsel;
	out->clock   = regs->sd_clk_ctrl;
	out->option  = regs->sd_option;
	out->mask    = regs->sd_status_mask;
	out->gpio    = REG_GPIO_WIFI;
}

static u8 spi(const u8 val)
{
	REG_SPIDATA = val;
	while(REG_SPICNT & SPI_BUSY);
	return REG_SPIDATA;
}

static void readNvram(const u32 addr, u8 *dst, u32 size)
{
	REG_SPICNT = BIT(15) | BIT(11) | BIT(8); // Enable, hold chip select, firmware chip, 4 MHz.
	spi(3);
	spi(addr>>16);
	spi(addr>>8);
	spi(addr);
	while(size-- > 1) *dst++ = spi(0);
	REG_SPICNT = BIT(15) | BIT(8);
	*dst = spi(0);
}

static u16 crc16(const u8 *data, u32 size)
{
	u32 crc = 0;
	while(size-- > 0)
	{
		crc ^= *data++;
		for(u32 i = 0; i < 8; i++) crc = crc>>1 ^ (crc & 1 ? 0xA001 : 0);
	}
	return crc;
}

// Network settings of the console. 3 slots with the name and the finished WPA2 key.
static void loadNetworks(void)
{
	const u16 spiBak = REG_SPICNT;
	readNvram(0x36, dsrMac, 6);

	u8 offset[2];
	readNvram(0x20, offset, 2);
	const u32 settings = (offset[0] | offset[1]<<8) * 8;

	for(u32 i = 0; i < DSR_MAX_NETWORKS; i++)
	{
		static u8 slot[0x200];
		readNvram(settings - 0x400 - (3 - i) * 0x200, slot, 0x200);

		const u32 ssidSize = slot[0xE8] | slot[0xE9]<<8;
		if(slot[0xE7] != 0xFF && ssidSize > 0 && ssidSize <= 32 && (slot[0x181] == 5 || slot[0x181] == 7)
		&& crc16(slot, 0xFE) == (slot[0xFE] | slot[0xFF]<<8) && crc16(slot + 0x100, 0xFE) == (slot[0x1FE] | slot[0x1FF]<<8))
		{
			DsrNetwork *const network = &g_shared.networks[i];
			memcpy(network->ssid, slot + 0x40, 32);
			memcpy(network->pmk, slot + 0x100, 32);
			network->ssidSize = ssidSize;
			g_hostStatus.networks |= BIT(i);
		}
		memset(slot, 0, sizeof(slot));
	}
	REG_SPICNT = spiBak;
}

// Called before the start and again just before connecting. The core hashes this so it only has to be different each time.
static void addRandom(void)
{
	const u32 base = (valueBits & isSdk5) ? 0x02FFFC00 : 0x027FFC00;
	u32 val = 0x811C9DC5;
	for(u32 i = 0; i < 16; i++)
	{
		val = (val ^ ((vu32*)base)[i]) * 0x01000193;                // Boot info.
		val = (val ^ ((vu32*)(base + 0x1E8))[i & 1]) * 0x01000193;  // Start time.
		val = (val ^ REG_VCOUNT ^ (u32)REG_TIMER(i & 3)<<16) * 0x01000193;
		for(u32 j = 0; j < 64; j++) val = (val ^ ((const vu32*)0x037F8000)[i * 64 + j]) * 0x01000193;
		g_shared.random[i] = (g_shared.random[i] ^ val) * 0x01000193 + i;
	}
}

static void callCore(const u32 lines)
{
	g_coreRuns = true;
	run(lines);
	g_coreRuns = false;
}

static void runCore(const u32 lines)
{
	const u32 frames = dsrFrame - g_hostStatus.lastRun;
	g_hostStatus.lastRun = dsrFrame;
	callCore(DSR_RUN(frames, lines));
}

// The game has a second function for the touch screen hardware of the DSi. It is in the part of its code that only
// exists in DSi mode. The game (or nds-bootstrap) decides which one is used.
static void patchTouch(void)
{
	if(g_dsMemory)
	{
		dsrTpPatch();
		return;
	}

	const bool twl = *(vu8*)0x02FFE1BF & BIT(0);
	if(twl && (dsrTpScan(0x03000000, 0x03037000) || dsrTpScan(0x037C0000, 0x037F8000))) return;
	dsrTpPatch();
}

// The additional memory of the DSi would only be a mirror here. Branches don't work in the copies.
static void patchWireless(void)
{
	if(!g_dsMemory)
	{
		dsrWlPatch();
		if(dsrWl.entry == 0) dsrWlScan(0x03000000, 0x03037000); // DSi WRAM, depends on the game.
	}
	else if(!dsrWlScan(0x037F8000, 0x0380F000)) dsrWlScanRam();
}

// In DSi mode the game connects the antenna to the radio of the DS while its wireless communication is on, for example
// the C-Gear of Pokemon Black/White. That takes the Wi-Fi chip away from us. Nothing uses the radio of the DS anymore, so
// make the function for this do nothing.
static u32 *g_radioSwitch = NULL;

static bool patchRadioSwitchIn(const u32 start, const u32 end)
{
	static const u32 code[10] =
	{
		0xE3500000, // cmp r0, #0             Behind ldr r1, =REG_GPIO_WIFI.
		0x11D100B0, // ldrneh r0, [r1]
		0x12000001, // andne r0, r0, #1
		0x13800C01, // orrne r0, r0, #0x100
		0x11C100B0, // strneh r0, [r1]
		0x01D100B0, // ldreqh r0, [r1]
		0x02000001, // andeq r0, r0, #1
		0x01C100B0, // streqh r0, [r1]
		0xE12FFF1E, // bx lr
		0x04004C04
	};
	for(u32 *func = (u32*)start; func < (u32*)end - 11; func++)
	{
		if(func[0] != 0xE59F1020 || memcmp(&func[1], code, sizeof(code)) != 0) continue;
		func[0] = 0xE12FFF1E; // bx lr
		g_radioSwitch = func;
		return true;
	}
	return false;
}

static void patchRadioSwitch(void)
{
	if(g_dsMemory || patchRadioSwitchIn(0x037F8000, 0x0380F000)) return;
	patchRadioSwitchIn(0x02FE0000, 0x02FFB000);
}

// After a soft reset the original code is back.
static void checkRadioSwitch(void)
{
	if(g_radioSwitch != NULL && *(vu32*)g_radioSwitch != 0xE12FFF1E)
		patchRadioSwitchIn((u32)g_radioSwitch, (u32)(g_radioSwitch + 12));
}

static bool spiBusy(void)
{
	return (REG_SPICNT & (SPI_BUSY | BIT(11))) != 0;
}

static u8 accessPm(const u8 reg, const u8 val)
{
	REG_SPICNT = BIT(15) | BIT(11) | 2; // Enable, hold chip select, power management chip, 1 MHz.
	spi(reg);
	REG_SPICNT = BIT(15) | 2;
	return spi(val);
}

static void setPowerOff(const bool off)
{
	const u16 spiBak = REG_SPICNT;
	const u8 val = accessPm(PM_CONTROL | BIT(7), 0) & ~PM_POWER_OFF;
	accessPm(PM_CONTROL, (off ? val | PM_POWER_OFF : val));
	REG_SPICNT = spiBak;
}

// The delay is needed for the MCU. Same as in libnds.
static void i2cWait(void)
{
	while(REG_I2CCNT & BIT(7));
	for(vu32 i = 0; i < 0x180; i++);
}

static bool i2cSend(const u8 val, const u8 cnt)
{
	i2cWait();
	REG_I2CDATA = val;
	REG_I2CCNT  = cnt;
	while(REG_I2CCNT & BIT(7));
	return (REG_I2CCNT & BIT(4)) != 0;
}

static void writeMcu(const u8 reg, const u8 val)
{
	for(u32 i = 0; i < 8; i++)
	{
		if(i2cSend(MCU_DEVICE, 0xC2) && i2cSend(reg, 0xC0))
		{
			const bool ok = i2cSend(val, 0xC0);
			i2cWait();
			REG_I2CCNT = 0xC5;
			if(ok) return;
		}
		else REG_I2CCNT = 0xC5;
	}
}

// Without a title to start the console returns to the HOME Menu.
static void leaveToHome(void)
{
	REG_SOUNDVOL = 0;
	REG_IME = 0;
	if(*(vu32*)0x02000300 == 0x434E4C54) *(vu32*)0x02000300 = 0; // "TLNC"
	writeMcu(0x12, 1);
	writeMcu(0x70, 1);
	writeMcu(0x11, 1);
	while(1);
}

static vu32* sharedAddr(void)
{
	return (vu32*)((valueBits & isSdk5) ? 0x02FFFA0C : 0x027FFA0C);
}

// Also does what was asked for as soon as the game has finished saving.
static void checkHomePower(const bool inMenu, const u32 menuFrames)
{
	if(g_powerFrame != 0 && dsrFrame - g_powerFrame >= POWER_FRAMES && !spiBusy())
	{
		setPowerOff(false); // Still running.
		g_powerFrame = 0;
	}
	if(g_hostStatus.state != RUNNING) return;

	if(g_shared.power != g_powerCount && g_powerFrame == 0) g_wantPower = true;
	g_powerCount = g_shared.power;

	if(g_shared.home != g_homeCount)
	{
		g_homeCount = g_shared.home;
		if(inMenu)                                       g_wantHome = menuFrames >= MENU_DELAY;
		else if(*g_config.valueBits & IGM_ACCESSIBLE)    g_menuFrame = dsrFrame;
		else if(g_homeFrame != 0 && dsrFrame - g_homeFrame <= TWICE_FRAMES) g_wantHome = true;
		g_homeFrame = dsrFrame;
	}

	if(*g_config.saveTimer != 0 || spiBusy()) return;
	if(g_wantPower)
	{
		// The 3DS closes the game and shows its own dialog.
		g_wantPower  = false;
		g_powerFrame = dsrFrame;
		setPowerOff(true);
	}
	else if(g_wantHome) leaveToHome();
}

// nds-bootstrap looks at this in its own VBlank handler in the next frame. It may have to wait for the SD card.
static void openMenu(void)
{
	if(g_menuFrame == 0 || *g_config.saveTimer != 0) return;

	vu32 *const request = &sharedAddr()[5];
	if(dsrFrame - g_menuFrame < MENU_TIMEOUT && REG_WIFIIRQ == 0) *request = OPEN_MENU;
	else
	{
		if(*request == OPEN_MENU) *request = 0;
		g_menuFrame = 0;
	}
}

static void lostConnection(void)
{
	g_lostFailures = g_shared.failures;
	g_hostStatus.state = CONNECTING;
}

static void updateMenuStatus(void)
{
	u32 ip = 0, status = 0;
	if(g_hostStatus.state == CONNECTING)   status = 1;
	else if(g_hostStatus.state == OFF)     status = 3;
	else if(g_hostStatus.state == RUNNING)
	{
		status = 2;
		for(u32 i = 0; i < 4; i++) ip |= (u32)g_shared.ip[i]<<(i * 8);
	}
	g_config.menu->status[0] = (ip & 0xFFFF)<<8;
	g_config.menu->status[1] = (ip>>16)<<8 | status<<24;
}

static void connect(void);

// Called by the in-game menu once per frame because there are no interrupts.
static uint32_t menuFrame(const uint32_t first)
{
	static u32 frames;
	if(first)
	{
		frames = 0;
		g_menuFrame = 0;
	}
	if(frames < MENU_DELAY) frames++;

	dsrFrame++;
	if(*g_config.saveTimer > 0 && ++*g_config.saveTimer == 60) *g_config.saveTimer = 0;
	if(g_hostStatus.state == CONNECTING) connect();
	else if(g_hostStatus.state == RUNNING)
	{
		runCore(MENU_LINES);
		if(!g_shared.connected) lostConnection();
	}
	checkHomePower(true, frames);
	updateMenuStatus();

	return (g_hostStatus.state == RUNNING ? g_shared.pressed & 0xFFF : 0);
}

static u32 dsrTouched(void)
{
	return g_hostStatus.state == RUNNING ? g_shared.touch : 0;
}

static void updateStatus(void)
{
	const u32 mask = g_hostStatus.now.mask;
	readRegs(&g_hostStatus.now);
	if(g_hostStatus.state == RUNNING && mask != g_hostStatus.now.mask) g_hostStatus.maskChanges++;

	g_hostStatus.frame = dsrFrame;
	memcpy(g_hostStatus.wl, &dsrWl, sizeof(g_hostStatus.wl));
	memcpy(g_hostStatus.keys, &dsrKeys, sizeof(g_hostStatus.keys));
	memcpy(g_hostStatus.tp, &dsrTp, sizeof(g_hostStatus.tp));
}

// Never stop the game completely. It may show an error if the ARM7 doesn't answer for some seconds. Also called while
// waiting for the next try. The core returns immediately then.
static void connect(void)
{
	callCore(CONNECT_LINES);
	if(g_shared.connected)
	{
		g_worked = true;
		g_hostStatus.state   = RUNNING;
		g_hostStatus.lastRun = dsrFrame;
	}
	else if(g_worked)
	{
		if(g_shared.failures - g_lostFailures >= RECONNECT_TRIES) g_hostStatus.state = OFF;
	}
	else if(++g_hostStatus.connectFrames >= CONNECT_FRAMES || g_shared.failures >= 2) g_hostStatus.state = OFF;
}

// Games in DSi mode use the Wi-Fi chip themselves for Nintendo WFC, without the function in ds_remote_wl.h. That fails
// because we use it, and the game asks for a reset. If the user agreement isn't accepted they refuse Nintendo WFC before
// that and continue. This only changes the copy of the system settings in RAM.
static void refuseWfc(void)
{
	if((*g_config.valueBits & DSI_MODE) == 0 || (*(vu8*)0x02FFFE12 & BIT(1)) == 0) return; // Unit code in the header.

	const u32 settings = *(vu32*)0x02FFFDFC;
	if(settings < 0x02000000 || settings >= 0x02FFFF00 || (settings & 3) != 0) return;
	if(*(vu32*)settings & BIT(24)) *(vu32*)settings &= ~BIT(24);
}

static void newVblank(void)
{
	g_config.vblank();

	dsrFrame++;
	// The game is using the SPI bus, for example to read the settings for its wireless library at the start of it. A
	// thread of Pokemon Diamond with a high priority then waits in a loop until the bus is free, and if we make the
	// transfer take longer the thread that does it may never get to run again. So keep this as short as possible.
	if(spiBusy())
	{
		dsrWlVBlank();
		checkHomePower(false, 0);
		return;
	}
	dsrKeysVBlank();
	if(dsrKeysChanged)
	{
		// The card engine of nds-bootstrap flushes the caches of the ARM9 for this.
		dsrKeysChanged = false;
		REG_IPC_SYNC_CNT = (REG_IPC_SYNC_CNT & 0xF0FFu) | 0xAu<<8 | BIT(13);
	}
	dsrWlVBlank();
	switch(g_hostStatus.state)
	{
		case WAITING:
			if(dsrFrame < START_FRAME) break;
			readRegs(&g_hostStatus.start);
			addRandom();
			// Before the core switches off the radio of the DS.
			patchWireless();
			patchRadioSwitch();
			patchTouch();
			g_hostStatus.state = CONNECTING;
			break;

		case CONNECTING:
			dsrWlCheck();
			refuseWfc();
			dsrTpCheck();
			checkRadioSwitch();
			connect();
			break;

		case RUNNING:
			dsrWlCheck();
			refuseWfc();
			dsrTpCheck();
			checkRadioSwitch();
			if(dsrFrame - g_hostStatus.lastRun > 2)
			{
				runCore(VBLANK_LINES);
				g_hostStatus.vblankRuns++;
			}
			// For example after the HOME Menu dialog of the 3DS. It stops everything here, including us.
			if(!g_shared.connected) lostConnection();
			break;
	}
	if(g_hostStatus.state == RUNNING || g_hostStatus.state == CONNECTING) gameNetCheck();
	checkHomePower(false, 0);
	openMenu();
	updateStatus();
}

// The original one writes both button registers for the game's ARM9 code: X and Y to extKeys, the others 0x30 before it.
// 0 = pressed.
static void newKeys(u16 *const extKeys, const u16 value)
{
	g_config.keys(extKeys, value);

	g_hostStatus.keyCalls++;
	if(g_hostStatus.state != RUNNING) return;

	// Interrupts are handled one after the other so this can't happen while the core is already running.
	if(REG_VCOUNT <= KEY_LAST_LINE && !spiBusy()) // See newVblank().
	{
		runCore(KEY_LINES);
		gameNetCheck();
	}
	const u32 pressed = g_shared.pressed;
	dsrKeys.everPressed |= pressed;
	*(vu16*)((u32)extKeys - 0x30) &= ~(pressed & 0x3FF);
	*(vu16*)extKeys &= ~(pressed & 0xC00);
}

void hostUseLauncher(void)
{
	g_dsMemory = true;
}

// The patches in the game are repeated once per frame if necessary. The core doesn't notice anything.
void hostReset(void)
{
	if(g_coreRuns) // Interrupted, it can't continue.
	{
		g_coreRuns = false;
		g_hostStatus.state = OFF;
	}
	if(g_hostStatus.state == WAITING) dsrFrame = 0;

	dsrWlPending = NULL; // Nobody waits for it anymore.
	dsrWl.state  = 0;
	dsrWl.mode   = 0;
	g_homeFrame  = 0;
	g_wantHome   = false;
	g_wantPower  = false;
}

bool hostHasNetworks(void)
{
	return g_hostStatus.networks != 0;
}

// See gameNetSetDebug().
static void debugFill(u32 *const out)
{
	out[2]  = *(vu32*)0x027FFE0C; // Game code.
	out[3]  = dsrFrame | g_hostStatus.state<<24;
	for(u32 i = 0; i < 8; i++) out[4 + i] = g_shared.net[i];
	gameWmDebug(&out[12]);
	out[16] = dsrKeys.count;
	out[17] = dsrKeys.everPressed;
	out[18] = dsrKeys.fixedAgain;
	out[19] = dsrKeys.searches | dsrKeysPos<<8;
	for(u32 i = 0; i < DSR_KEYS_MAX; i++) out[20 + i] = dsrKeys.addr[i];
	out[32] = dsrKeysMiss.count;
	const u32 misses = dsrKeysMiss.count < DSR_KEYS_MISSES ? dsrKeysMiss.count : DSR_KEYS_MISSES;
	for(u32 i = 0; i < misses; i++) out[33 + i] = dsrKeysMiss.addr[i];
	out[65] = (u32)g_game.arm9destination;
	// The code around the newest 3 (or patched ones if there are none).
	for(u32 j = 0; j < 3; j++)
	{
		u32 addr = 0;
		if(misses > j) addr = dsrKeysMiss.addr[misses - 1 - j];
		else if(dsrKeys.count > j) addr = dsrKeys.addr[(dsrKeys.count - 1 - j) % DSR_KEYS_MAX];
		out[66 + j] = addr;
		if(addr == 0) continue;
		for(u32 i = 0; i < 16; i++) out[69 + j * 16 + i] = *(vu32*)(addr - 32 + i * 4);
	}
	out[117] = valueBits;
	out[210] = *(vu16*)((valueBits & isSdk5) ? 0x02FFFFFA : 0x027FFFFA); // Main memory the game has found, 1: 4 MB.
	out[118] = g_shared.stackUsed;
	out[119] = g_shared.keyLines;
}

void hostInit(DsrHostConfig *const config)
{
	g_config = *config;
	valueBits = config->sdk5 ? isSdk5 : 0;
	g_game.arm9destination = config->arm9;

	readRegs(&g_hostStatus.boot);
	loadNetworks();
	addRandom();

	config->newVblank = newVblank;
	config->newKeys   = newKeys;
	config->menu->frame = menuFrame;
	gameNetSetDebug(debugFill);
}
