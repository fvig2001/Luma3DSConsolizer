// SPDX-License-Identifier: GPL-3.0-or-later
// Native test of how launcher.c changes a game. extract.py takes the functions out of it. The "game" only has the few
// instructions they look for.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <sys/mman.h>
#include "types.h"
typedef void (*KeysFunc)(u16 *extKeys, u16 value);
static void launcherKeysThumb(void) {}
static void launcherKeysTitle(void) {}
static u32 launcherKeysReturn;
static vu16 launcherKeysThumbPop[1];
static KeysFunc launcherNewKeys = (KeysFunc)0x0DFCC123;
#include "launcher.inc"

#define WORDS    (0x1000u)
#define RUNTIME  (0x037F8000u)
#define IRQ      (100u)        // Word of the interrupt handler.
#define TABLE    (IRQ + 200)
#define KEYS     (1000u)       // Word of the addresses behind the function for X and Y.
static u32 *code;

static u32 runtime(const u32 word) { return RUNTIME + word * 4; }

static void makeGame(const u32 extKeys)
{
	memset(code, 0, WORDS * 4);
	code[IRQ]      = 0xE92D4000; // stmdb sp!, {lr}
	code[IRQ + 1]  = 0xE3A0C301; // mov r12, #0x04000000
	code[IRQ + 2]  = 0xE28CCE21; // add r12, r12, #0x210
	code[IRQ + 20] = 0xE12FFF10; // bx r0
	code[IRQ + 21] = runtime(TABLE);
	code[IRQ + 22] = runtime(IRQ + 23);
	code[TABLE]    = 0x037F9000;
	code[KEYS]     = 0x04000136;
	code[KEYS + 1] = extKeys;
}

int main(void)
{
	code = mmap(NULL, WORDS * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	assert(code != MAP_FAILED);
	assert(mmap((void*)VENEER, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == (void*)VENEER);
	s32 toRuntime;

	// The interrupt table and its address after the game has copied itself.
	makeGame(0x027FFFA8);
	assert(findVblank(code, WORDS, &toRuntime) == &code[TABLE]);
	assert((u32)code + toRuntime == RUNTIME);
	assert(!usesSdk5(code, WORDS));
	const s32 offset = toRuntime;

	// Damaged or unknown games.
	code[TABLE] = 0x02000000;             assert(findVblank(code, WORDS, &toRuntime) == NULL);
	makeGame(0x027FFFA8); code[IRQ + 21] = runtime(WORDS);     assert(findVblank(code, WORDS, &toRuntime) == NULL);
	makeGame(0x027FFFA8); code[IRQ + 21] = 0x037F0000;         assert(findVblank(code, WORDS, &toRuntime) == NULL);
	makeGame(0x027FFFA8); code[IRQ + 1] = 0;                   assert(findVblank(code, WORDS, &toRuntime) == NULL);
	makeGame(0x027FFFA8); assert(!patchKeys(code, WORDS, offset)); // Nothing writes X and Y.

	// Arm: The call must reach the jump from where the game runs. ldr pc can't switch to our Thumb code on the ARM7.
	makeGame(0x02FFFFA8); code[KEYS - 3] = 0xE1C010B0;
	assert(usesSdk5(code, WORDS) && patchKeys(code, WORDS, offset));
	const u32 bl = code[KEYS - 3];
	// After a soft reset only the known position is searched.
	code[KEYS - 3] = 0xE1C010B0;
	assert(patchKeys(code, WORDS, offset) == KEYS); code[KEYS - 3] = 0xE1C010B0;
	assert(patchKeys(code + KEYS - 16, 18, offset) == 16 && code[KEYS - 3] == bl);
	assert(bl>>24 == 0xEB && runtime(KEYS - 3) + 8 + ((s32)(bl<<8)>>6) == (u32)VENEER);
	assert(VENEER[0] == 0xE59FC000 && VENEER[1] == 0xE12FFF1C && VENEER[2] == (u32)launcherNewKeys);

	// Thumb: The end of the function gets replaced, so the registers it restores must be kept.
	static const u16 end[6] = {0x46C0, 0x8001, 0xBC10, 0xBC08, 0x4718, 0x46C0};
	makeGame(0x027FFFA8); memcpy(&code[KEYS - 3], end, sizeof(end));
	assert(patchKeys(code, WORDS, offset));
	const u16 *const patched = (u16*)&code[KEYS - 3];
	const u32 jump = (u32)launcherKeysThumb | 1;
	assert(patched[0] == 0x46C0 && patched[1] == 0x46C0 && patched[2] == 0x4B00 && patched[3] == 0x4718);
	assert(memcmp(&patched[4], &jump, 4) == 0 && launcherKeysThumbPop[0] == 0xBC10);

	// Thumb with an unknown end: Don't change anything.
	makeGame(0x027FFFA8); memcpy(&code[KEYS - 3], end, sizeof(end)); ((u16*)&code[KEYS - 3])[3] = 0x4770;
	static u32 before[WORDS]; memcpy(before, code, sizeof(before));
	assert(!patchKeys(code, WORDS, offset) && memcmp(before, code, sizeof(before)) == 0);

	// DSi mode: The table is somewhere else, the start code contains the address of the interrupt handler.
	makeGame(0x02FFFFA8);
	code[10] = 0x0380FFFC; code[11] = runtime(IRQ); code[IRQ + 22] = runtime(TABLE) - 0x3C;
	assert(findVblankTitle(code, WORDS, &toRuntime) == &code[TABLE] && toRuntime == offset);
	code[TABLE] = 0;             assert(findVblankTitle(code, WORDS, &toRuntime) == NULL); code[TABLE] = 0x037F9000;
	code[IRQ + 21] = 0x02000000; assert(findVblankTitle(code, WORDS, &toRuntime) == NULL); code[IRQ + 21] = runtime(TABLE);
	code[IRQ + 21] = 0x037F0000; assert(findVblankTitle(code, WORDS, &toRuntime) == NULL); code[IRQ + 21] = runtime(TABLE);
	code[11] = 0;                assert(findVblankTitle(code, WORDS, &toRuntime) == NULL);

	// The address for X and Y becomes our function and the write a jump to it. Nothing else may change.
	code[KEYS - 8] = 0xE59F001C; // ldr r0, [pc, #28]
	code[KEYS - 3] = 0xE1C010B0; // strh r1, [r0]
	memcpy(before, code, sizeof(before));
	assert(patchKeysTitle(code, WORDS, offset) == KEYS && launcherKeysReturn == runtime(KEYS - 2));
	assert(code[KEYS - 3] == 0xE12FFF10 && code[KEYS + 1] == (u32)launcherKeysTitle);
	before[KEYS - 3] = code[KEYS - 3]; before[KEYS + 1] = code[KEYS + 1];
	assert(memcmp(before, code, sizeof(before)) == 0);
	code[KEYS + 1] = 0x02FFFFA8; code[KEYS - 3] = 0xE1C010B0; code[KEYS - 8] = 0xE59F0018; // Loads the other address.
	assert(!patchKeysTitle(code, WORDS, offset) && code[KEYS - 3] == 0xE1C010B0 && code[KEYS + 1] == 0x02FFFFA8);

	// The end of a soft reset in DSi mode.
	static const u32 reset[4] = {0xE59F3020, 0xE593C034, 0xE1A0E00C, 0xE3A00000}; // ldr r3, [pc, #32]
	memcpy(&code[2000], reset, sizeof(reset)); code[2010] = 0x02FFFE00;
	assert(findResetTitle(code, WORDS) == &code[2010]);
	code[2010] = 0x027FFE00; assert(findResetTitle(code, WORDS) == NULL);
	code[2010] = 0x02FFFE00; assert(findResetTitle(code, 2010) == NULL);

	// The memory test in the start code of the ARM7 always reports a DS with 4 MB.
	#define CHECK (3000u)
	static const u32 report[5] = {0xE3A01001, 0xE59F2004, 0xE1C210B0, 0xE12FFF1E, 0x027FFFFA};
	memset(code, 0, WORDS * 4);
	code[CHECK - 1] = 0xE12FFF1E;  // bx lr of the function before it
	code[CHECK + 2] = 0xE59F0018;  // ldr r0, [pc, #24]
	code[CHECK + 10] = 0x027FFFFA;
	assert(patchMirrorCheck(code, WORDS) == &code[CHECK] && memcmp(&code[CHECK], report, sizeof(report)) == 0);
	assert(code[CHECK + 10] == 0x027FFFFA && code[CHECK - 1] == 0xE12FFF1E);
	// After a soft reset.
	code[CHECK] = 0; writeMirrorCheck(&code[CHECK]); assert(memcmp(&code[CHECK], report, sizeof(report)) == 0);
	// Unknown code: Nothing loads the address, or no function start.
	memset(code, 0, WORDS * 4); code[CHECK - 1] = 0xE12FFF1E; code[CHECK + 2] = 0xE59F0014; code[CHECK + 10] = 0x027FFFFA;
	memcpy(before, code, sizeof(before));
	assert(patchMirrorCheck(code, WORDS) == NULL && memcmp(before, code, sizeof(before)) == 0);
	memset(code, 0, WORDS * 4); code[CHECK + 2] = 0xE59F0018; code[CHECK + 10] = 0x027FFFFA;
	assert(patchMirrorCheck(code, WORDS) == NULL);
	code[8] = 0x027FFFFA; assert(patchMirrorCheck(code, WORDS) == NULL); // Not at the start.

	puts("Launcher OK");
	return 0;
}
