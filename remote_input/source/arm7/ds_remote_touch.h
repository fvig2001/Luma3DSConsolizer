// SPDX-License-Identifier: GPL-3.0-or-later
// The game's ARM7 code reads the touch screen with TP_ExecSampling(). We put our own function in front of it which
// returns the position received over WiFi. The original one is used while there isn't any.

typedef u32 (*DsrSampleFunc)(u32* data, s32 range, u16* maxDiff);

static struct {
	u32 entry;       // Address of the replaced function.
	u32 calls;
	u32 remoteCalls;
	u32 lastTouch;
	u32 lastData;
	u32 calib[3];
} dsrTp;

static bool dsrTpOld = false; // maxDiff isn't a pointer.
static u32 dsrTpOriginal[5]; // The replaced instructions and a jump behind them.

static u32 dsrTouched(void); // 0-11: X, 12-23: Y, 24: touched. Both axes are 0-0xFFF.

// raw1/raw2 and dot1/dot2 are the 2 points of the calibration. pos: 1/16 pixels.
static u32 dsrTpToRaw(const s32 pos, const s32 raw1, const s32 raw2, const s32 dot1, const s32 dot2) {
	s32 raw = pos;
	if (dot1 != dot2 && raw1 != raw2) raw = raw1 + (pos - dot1 * 16) * (raw2 - raw1) / ((dot2 - dot1) * 16);
	if (raw < 0) raw = 0;
	if (raw > 0xFFF) raw = 0xFFF;
	return raw;
}

static u32 dsrTpConvert(const u32 touch, const u8* calib) {
	const u16* raw = (u16*)calib;
	s32 x = touch & 0xFFF;                  // 256 pixels.
	s32 y = (touch >> 12 & 0xFFF) * 3 / 4;  // 192 pixels.
	// Games may ignore the outermost pixels.
	if (x < 16) x = 16;
	if (x > 254 * 16) x = 254 * 16;
	if (y < 16) y = 16;
	if (y > 190 * 16) y = 190 * 16;

	return dsrTpToRaw(x, raw[0], raw[3], calib[4], calib[10])
	     | dsrTpToRaw(y, raw[1], raw[4], calib[5], calib[11]) << 12
	     | BIT(24); // Touched. Bits 25-26: 0 = both axes are valid.
}

__attribute__((target("arm"), noinline, used)) static u32 dsrTpSample(u32* data, s32 range, u16* maxDiff) {
	dsrTp.calls++;
	const u32 touch = dsrTouched();
	if (!(touch & BIT(24))) {
		return ((DsrSampleFunc)dsrTpOriginal)(data, range, maxDiff);
	}

	// User settings of the console.
	const u8* calib = (u8*)((valueBits & isSdk5) ? 0x02FFFC80 : 0x027FFC80) + 0x58;
	for (int i = 0; i < 3; i++) dsrTp.calib[i] = ((u32*)calib)[i];
	*data = (*data & 0xF8000000) | dsrTpConvert(touch, calib);
	if (!dsrTpOld) *maxDiff = 0;
	dsrTp.remoteCalls++;
	dsrTp.lastTouch = touch;
	dsrTp.lastData = *data;
	return 1; // Success. Only the version for the touch screen hardware of the DSi returns something.
}

static bool dsrTpPatchAt(u32* p) {
	if ((p[0] & 0xFFFFF000) != 0xE92D4000) return false;
	const bool newer = (p[8] >> 24) == 0xEB && p[12] == 0xE3A00A01 && p[13] == 0xE2600000;
	const bool sdk4 = newer && p[7] == 0x42666000 && p[9] == 0xE1B04000; // rsbmi r6, r6, #0; movs r4, r0
	const bool sdk5 = newer && p[7] == 0x42699000 && p[9] == 0xE1B07000; // rsbmi r9, r9, #0; movs r7, r0
	// Super Mario 64 DS: rsbmi r6, r6, #0; bl; movs r10, r0
	const bool sdk2 = p[5] == 0x42666000 && (p[6] >> 24) == 0xEB && p[7] == 0xE1B0A000 && p[10] == 0xE3A00A01 && p[11] == 0xE2600000;
	// DSi mode with the touch screen hardware of the DSi: mov r3, #0; mov r0, #3; mov r1, #9; and r0, r0, #0xC0; cmp r0, #0x40
	const bool twl = p[2] == 0xE3A03000 && p[6] == 0xE3A00003 && p[7] == 0xE3A01009 && p[15] == 0xE20000C0 && p[16] == 0xE3500040;
	if (!sdk2 && !sdk4 && !sdk5 && !twl) return false;
	dsrTpOld = sdk2;

	// In all known versions none of these instructions depends on its address.
	for (int i = 0; i < 3; i++) dsrTpOriginal[i] = p[i];
	dsrTpOriginal[3] = 0xE51FF004; // ldr pc, [pc, #-4]
	dsrTpOriginal[4] = (u32)&p[3];

	const int lock = enterCriticalSection();
	p[0] = 0xE59FC000; // ldr r12, [pc]
	p[1] = 0xE12FFF1C; // bx r12
	p[2] = (u32)dsrTpSample;
	leaveCriticalSection(lock);
	dsrTp.entry = (u32)p;
	return true;
}

static bool dsrTpScan(u32 addr, const u32 end) {
	for (; addr < end; addr += 4) {
		if (dsrTpPatchAt((u32*)addr)) return true;
	}
	return false;
}

static void dsrTpPatch(void) {
	dsrTpScan(0x037F8000, 0x0380F000);
}

// A soft reset of the game loads the original code again.
static void dsrTpCheck(void) {
	if (dsrTp.entry != 0 && *(vu32*)dsrTp.entry != 0xE59FC000) dsrTpPatchAt((u32*)dsrTp.entry);
}
