// SPDX-License-Identifier: GPL-3.0-or-later
// DS games and the WiFi core can't use the radio at the same time. Many games start their wireless communication without
// being asked and show an error if that fails. All versions of the game's wireless library (WM) talk to the radio
// driver (WL) through a single function. We replace it and answer everything ourselves as if there were no other DS.

#define DSR_WL_LOG 40

typedef u32 (*DsrQueueFunc)(void* queue, void* msg, u32 block);

static struct {
	u32 entry;      // Address of the replaced function.
	u32 calls;
	u32 scans;
	u32 patches;
	u32 vram;       // Seen VRAMSTAT values.
	u16 state;      // WL station state: 0x10 idle, 0x20 class 1, 0x40 parent.
	u16 mode;
	u16 lastCmd[DSR_WL_LOG];
} dsrWl;

static DsrQueueFunc dsrWlSend, dsrWlReceive;
static void* dsrWlQueue;
static u16* volatile dsrWlPending = NULL;
static vu32 dsrWlDueFrame;
static u8 dsrMac[6];

// For reports to the ARM9, see dsrWlBeacon().
static u32* dsrWlMutex = NULL;
static vu16* dsrWlBusy;
static u32* dsrWlBuffer;        // Address of the pointer to a structure with the pointer to the buffer.
static vu32 dsrWlBeaconFrame;
static u32 dsrWlBeaconTime;

// Runs in the game's WM thread. msg: 6 halfwords header, command, number of parameters, parameters, then the space for
// the answer: command, size, result, data. The caller has already set the first 2 of them.
__attribute__((target("arm"), noinline, used)) static u16* dsrWlRequest(u16* msg) {
	u16* answer = msg + 8 + msg[7];
	u32 delay = 0;
	dsrWl.lastCmd[dsrWl.calls++ % DSR_WL_LOG] = msg[6];

	answer[2] = 0; // Success.
	switch (msg[6]) {
		case 0x000: // MLME_Reset
			if (dsrWl.state > 0x20) dsrWl.state = 0x20;
			break;
		case 0x002: // MLME_Scan
			answer[4] = 0; // Nothing found.
			dsrWl.scans++;
			delay = msg[37] / 16 + 2; // Max. time per channel.
			break;
		case 0x003: // MLME_Join
		case 0x004: // MLME_Auth
		case 0x006: // MLME_Ass
			answer[2] = 12; // Timeout.
			delay = 10;
			break;
		case 0x009: // MLME_Start
			dsrWlBeaconTime = msg[25] / 16; // About ms to frames.
			if (dsrWlBeaconTime < 2 || dsrWlBeaconTime > 60) dsrWlBeaconTime = 12;
			dsrWlBeaconFrame = dsrFrame + dsrWlBeaconTime;
			dsrWl.state = 0x40;
			break;
		case 0x00A: // MLME_MeasChannel
			answer[4] = msg[12] & 0xFF; // Channel, not busy.
			delay = msg[11] / 16 + 2;
			break;
		case 0x200: // PARAMSET_All
			dsrWl.mode = msg[14];
			break;
		case 0x281: // PARAMGET_MacAddress
			for (int i = 0; i < 3; i++) answer[3 + i] = dsrMac[i * 2] | dsrMac[i * 2 + 1] << 8;
			break;
		case 0x283: // PARAMGET_EnableChannel
			answer[3] = 0x3FFE; // 1-13, like a DS. Nintendo WFC searches all of them and a missing one is a fatal error.
			answer[4] = 1;
			break;
		case 0x284: // PARAMGET_Mode
			answer[3] = dsrWl.mode;
			break;
		case 0x301: // DEV_Shutdown
			dsrWl.state = 0;
			break;
		case 0x302: // DEV_Idle
		case 0x304: // DEV_Restart
			dsrWl.state = 0x10;
			break;
		case 0x303: // DEV_Class1
			dsrWl.state = 0x20;
			break;
		case 0x306: // DEV_GetVersion
			for (int i = 0; i < 8; i++) answer[3 + i] = 0;
			break;
		case 0x307: // DEV_GetWirelessCounter
			for (int i = 1; i < answer[1]; i++) answer[2 + i] = 0;
			break;
		case 0x308: // DEV_GetStateInfo
			answer[3] = dsrWl.state;
			break;
	}

	if (delay > 0) {
		// The VBlank handler wakes us up. Other threads can run until then.
		if (delay > 30) delay = 30;
		void* out;
		dsrWlDueFrame = dsrFrame + delay;
		dsrWlPending = msg;
		dsrWlReceive(dsrWlQueue, &out, 1);
	}
	return msg;
}

#define DSR_IPC_FIFO_CNT  (*(vu16*)0x04000184)
#define DSR_IPC_FIFO_SEND (*(vu32*)0x04000188)

// The radio reports each beacon it has sent while the game waits for other players. Before GoldenEye 007 stops that, it
// waits until 2 beacons have told everybody. So send the same message to the ARM9 as the game's WM library would.
static void dsrWlBeacon(void) {
	if (dsrWl.state != 0x40 || dsrWlMutex == NULL || (s32)(dsrFrame - dsrWlBeaconFrame) < 0) return;

	// Is somebody using the buffer or the FIFO? Try again in the next frame.
	if (dsrWlMutex[2] != 0 || (*dsrWlBusy & BIT(0)) || (DSR_IPC_FIFO_CNT & BIT(1))) return;
	const u32 wm = *dsrWlBuffer;
	if (wm < 0x02000000 || wm >= 0x03000000 || (wm & 3)) return;
	const u32 buffer = ((u32*)wm)[2];
	if (buffer < 0x02000000 || buffer >= 0x03000000 || (buffer & 3)) return;

	*dsrWlBusy |= BIT(0); // The ARM9 clears it.
	((vu16*)buffer)[0] = 8; // WM_StartParent
	((vu16*)buffer)[1] = 0; // Success.
	((vu16*)buffer)[4] = 2; // Beacon sent.
	DSR_IPC_FIFO_SEND = buffer << 6 | 10; // Channel of the WM library.
	dsrWlBeaconFrame = dsrFrame + dsrWlBeaconTime;
}

static void dsrWlFixAgain(void);

static void dsrWlVBlank(void) {
	dsrWlFixAgain();
	dsrWlBeacon();
	u16* msg = dsrWlPending;
	if (msg != NULL && (s32)(dsrFrame - dsrWlDueFrame) >= 0) {
		dsrWlPending = NULL;
		dsrWlSend(dsrWlQueue, msg, 0);
	}
}

// We may be looking at a copy of the code so follow the veneers to the real functions.
static u32 dsrBranchTarget(const u32* instr) {
	const u32* target = (u32*)((u32)instr + 8 + ((s32)(*instr << 8) >> 6));
	return *target == 0xE51FF004 ? target[1] : (u32)target; // ldr pc, [pc, #-4]
}

// get: The function which waits for the buffer for reports to the ARM9. The addresses we need are behind it.
static void dsrWlFindBuffer(const u32* get) {
	dsrWlMutex = NULL;
	for (int i = 2; i < 24; i++) {
		if (get[i] != 0xE12FFF1E) continue; // bx lr
		for (int j = 2; j < i; j++) {
			// ldr r0, [r0, #x]; ldr r0, [r0, #8]
			if (get[j] != 0xE5900008 || (get[j - 1] & 0xFFFFF000) != 0xE5900000 || (get[i + 2] & 0xFF7FFFFF) != 0x027FFF96) continue;
			dsrWlBusy   = (vu16*)get[i + 2];
			dsrWlBuffer = (u32*)(get[i + 3] + (get[j - 1] & 0xFFF));
			dsrWlMutex  = (u32*)get[i + 1];
		}
		return;
	}
}

// p: ldrh r0, [r1, #14]. 11 instructions before are the start or 1 instruction before the start of the function.
static bool dsrWlPatchAt(u32* p) {
	if (p[0] != 0xE1D100BE || p[1] != 0xE0810080 || p[2] != 0xE1D001B4 || p[3] != 0xE350000E) return false;

	const u32* send    = &p[-6];
	const u32* queue   = &p[-5]; // ldr r0, [pc, #x]
	const u32* receive = &p[-2];
	u32* entry = &p[-11];
	if (entry[0] == 0xE59FC000 || entry[1] == 0xE59FC000) return true; // A copy of the patched code.
	if ((*entry & 0xFFFF0000) != 0xE92D0000) entry++;
	if ((*entry & 0xFFFF0000) != 0xE92D0000 || (*send >> 24) != 0xEB || (*receive >> 24) != 0xEB
	 || (*queue & 0xFFFFF000) != 0xE59F0000) return false;

	dsrWlSend    = (DsrQueueFunc)dsrBranchTarget(send);
	dsrWlReceive = (DsrQueueFunc)dsrBranchTarget(receive);
	dsrWlQueue   = *(void**)((u32)queue + 8 + (*queue & 0xFFF));

	if ((p[5] >> 24) == 0xEB) dsrWlFindBuffer((u32*)dsrBranchTarget(&p[5]));

	const int lock = enterCriticalSection();
	entry[0] = 0xE59FC000; // ldr r12, [pc]
	entry[1] = 0xE12FFF1C; // bx r12
	entry[2] = (u32)dsrWlRequest;
	leaveCriticalSection(lock);
	dsrWl.entry = (u32)entry;
	dsrWl.patches++;
	return true;
}

// After a soft reset the original code is back. Nobody waits for our answer anymore.
static void dsrWlFixAgain(void) {
	u32* entry = (u32*)dsrWl.entry;
	if (entry == NULL || entry[0] == 0xE59FC000) return;
	if (dsrWl.state == 0x40) dsrWl.state = 0x20; // No more beacons.
	if (dsrWlPatchAt(entry + 10) || dsrWlPatchAt(entry + 11)) dsrWlPending = NULL;
}

static bool dsrWlScan(u32 start, const u32 end) {
	for (start += 44; start < end - 16; start += 4) {
		if (*(u32*)start == 0xE1D100BE && dsrWlPatchAt((u32*)start)) return true;
	}
	return false;
}

// Some games leave the library in main RAM. The address depends on the SDK and on whether they have extra DSi features.
static void dsrWlScanRam(void) {
	if ((valueBits & isSdk5) && *(vu8*)0x02FFFE12 != 0) { // Unit code in the header.
		dsrWlScan(0x02FE0000, 0x02FFB000); // Pokemon Black/White.
	} else if (!dsrWlScan(0x027C0000, 0x027D8000)) { // Super Mario 64 DS.
		dsrWlScan(0x027E0000, 0x027FB000); // GoldenEye 007, Pokemon Ranger.
	}
}

#define REG_VRAMSTAT (*(vu8*)0x04000240)

static bool dsrWlVramChecked = false;
static u32 dsrWlVramTries = 0, dsrWlVramFrame = 0;
static u8 dsrWlVramStat = 0;

// Scanning VRAM costs the game time on the bus to the RAM, because our code runs there. Doing it in each frame disturbed
// the graphics of games that keep their own wireless code there (Pokemon Diamond). So only a few times after the game
// has given VRAM to the ARM7, while it copies its code there.
#define DSR_WL_VRAM_TRIES 8
#define DSR_WL_VRAM_DELAY 30 // Frames.

// Games with an ARM7 wireless library that runs in VRAM copy it there each time they start wireless communication.
// nds-bootstrap moves the original to the DSi WRAM.
static void dsrWlPatch(void) {
#ifndef ALTERNATIVE
	if (dsrWlScan(0x037C0000, 0x037DC000)) return;
#else
	if (dsrWlScan(0x03000000, 0x0301C000)) return;
#endif
	if (dsrWlScan(0x037F8000, 0x0380F000)) return;
	dsrWlScanRam();
}

// In case the game has loaded the original code again. The function is at the start of the code.
static void dsrWlCheck(void) {
	const u8 stat = REG_VRAMSTAT;
	dsrWl.vram |= 1 << (stat & 3);
	if (stat != dsrWlVramStat) {
		dsrWlVramStat = stat;
		dsrWlVramChecked = false;
		dsrWlVramTries = 0;
		dsrWlVramFrame = dsrFrame;
	}
	if (stat == 0 || dsrWlVramChecked || dsrWlVramTries >= DSR_WL_VRAM_TRIES || (s32)(dsrFrame - dsrWlVramFrame) < 0) return;
	dsrWlVramTries++;
	dsrWlVramFrame = dsrFrame + DSR_WL_VRAM_DELAY;
	dsrWlVramChecked = dsrWlScan(0x06000000, 0x06001800);
}
