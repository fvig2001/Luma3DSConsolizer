// SPDX-License-Identifier: GPL-3.0-or-later
// The game's ARM9 code must read the buttons from the RAM where patchKeyInputs() puts them instead of from REG_KEYINPUT.
// nds-bootstrap only finds places where the addresses of both button registers are at most 2 words apart. In Pokemon
// Diamond they are 3 words apart in the most important one.
// Code that the game loads later (overlays) has its own copies, for example the Nintendo WFC settings of Pokemon. So after
// the first search we keep searching slowly.

#define DSR_KEYS_MAX       12
#define DSR_KEYS_DISTANCE  8          // Words.
#define DSR_KEYS_SIZE      0x300000   // Bytes to search. The code may have been compressed so the header doesn't help.
#define DSR_KEYS_PER_FRAME 0x8000     // The first time.
#define DSR_KEYS_AGAIN     0x800      // Later, for overlays. All of it about every 26 seconds, to leave the game time on the bus.

static struct {
	u32 count;
	u32 everPressed; // All buttons received so far.
	u32 fixedAgain;
	u32 addr[DSR_KEYS_MAX];
	u32 searches;    // Finished searches of all of it.
} dsrKeys;

static u32 dsrKeysPos = 0;

// The ARM9 may still have the old address in its data cache, for example when the code of an overlay runs all the time.
// Set after each change, the host asks the ARM9 to flush its cache (see dsrVBlank() in nds-bootstrap).
static bool dsrKeysChanged = false;

// Debugging: 0x04000130 without the other address near it.
#define DSR_KEYS_MISSES 32
static struct {
	u32 count;
	u32 addr[DSR_KEYS_MISSES];
} dsrKeysMiss;

static void dsrKeysAddMiss(const u32 addr) {
	for (u32 i = 0; i < dsrKeysMiss.count && i < DSR_KEYS_MISSES; i++) {
		if (dsrKeysMiss.addr[i] == addr) return;
	}
	if (dsrKeysMiss.count < DSR_KEYS_MISSES) dsrKeysMiss.addr[dsrKeysMiss.count] = addr;
	dsrKeysMiss.count++;
}

static void dsrKeysVBlank(void) {
	const u32 xyAddr  = (valueBits & isSdk5) ? 0x02FFFFA8 : 0x027FFFA8;
	const u32 newAddr = xyAddr - 0x30;

	// After a soft reset the original code is back.
	for (u32 i = 0; i < dsrKeys.count && i < DSR_KEYS_MAX; i++) {
		vu32* ptr = (vu32*)dsrKeys.addr[i];
		if (*ptr == 0x04000130) {
			*ptr = newAddr;
			dsrKeys.fixedAgain++;
			dsrKeysChanged = true;
		}
	}

	if (dsrKeysPos >= DSR_KEYS_SIZE) {
		dsrKeysPos = 0;
		dsrKeys.searches++;
	}
	const u32 chunk = (dsrKeys.searches == 0 ? DSR_KEYS_PER_FRAME : DSR_KEYS_AGAIN);
	const u32* start = (u32*)ndsHeader->arm9destination;
	const u32* ptr = start + dsrKeysPos / 4;
	const u32* end = ptr + chunk / 4;
	dsrKeysPos += chunk;
	for (; ptr < end; ptr++) {
		if (*ptr != 0x04000130) continue;
		for (int i = -DSR_KEYS_DISTANCE; i <= DSR_KEYS_DISTANCE; i++) {
			if (ptr + i < start || ptr[i] != xyAddr) continue;
			// The oldest ones may belong to an overlay that is gone. The search finds them again anyway.
			dsrKeys.addr[dsrKeys.count++ % DSR_KEYS_MAX] = (u32)ptr;
			*(vu32*)ptr = newAddr;
			dsrKeysChanged = true;
			break;
		}
		if (*ptr == 0x04000130) dsrKeysAddMiss((u32)ptr);
	}
}
