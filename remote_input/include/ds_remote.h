// SPDX-License-Identifier: GPL-3.0-or-later
// Interface between the WiFi core (its own binary at a fixed address) and whatever hosts it on the DS ARM7.
#pragma once

#include <stdint.h>

#define DSR_MAGIC         (0x31525344u) // "DSR1"
#define DSR_MAX_NETWORKS  (3u)

// Values for DsrShared.error in addition to the ones of the WiFi code.
#define DSR_ERR_NO_CONFIG (100u)

typedef struct
{
	uint8_t ssid[32];
	uint8_t pmk[32];
	uint32_t ssidSize;         // 0 = not used.
} DsrNetwork;

#define DSR_TRACE_SIZE  (32u)
#define DSR_MAX_TRIES   (6u)

// Test only: What happened in each try to connect.
typedef struct
{
	uint32_t variant;      // Bit 0: Small key command, bit 1: Protocol version 2 instead of 3.
	uint32_t error;        // 0 while running or connected.
	uint32_t step;
	uint32_t rejected[2];  // First 2 commands the chip rejected. Error code<<16 | command.
	uint32_t numRejected;
	uint32_t keyMessages;  // Key exchange messages from the router.
	uint32_t keyFrames;    // Duration of the key exchange.
	uint32_t dataPackets;  // Received after it.
	uint32_t dhcpState;    // 0: No offer, 1: Waiting for the confirmation, 2: Got an address.
	uint32_t options;      // Firmware options before we change them.
} DsrTry;

typedef struct
{
	// Set by the host before the first call of run().
	uint32_t random[16];
	DsrNetwork networks[DSR_MAX_NETWORKS];

	// Optional, made by arm9/source/wifi_firmware.c. Without it the core restarts what is left in the RAM of the chip.
	const uint8_t *firmware;
	uint32_t firmwareSize;

	// Set by the host at any time. The core disconnects, sets stopped and does nothing from then on.
	volatile uint32_t stop;

	// Everything below is set by the core.
	volatile uint32_t stopped;
	volatile uint32_t connected;
	volatile uint32_t pressed;   // Bits 0-11: A, B, Select, Start, right, left, up, down, R, L, X, Y.
	volatile uint32_t touch;     // Bits 0-11: X, 12-23: Y, 24: Touched. Both axes are 0-0xFFF.
	volatile uint8_t ip[4];
	volatile uint32_t packets;   // Number of input packets.

	// Debugging.
	volatile uint32_t step;          // See WifiStep.
	volatile uint32_t bootStep;
	volatile uint32_t error;         // Last error and the step it happened in.
	volatile uint32_t errorStep;
	volatile uint32_t failures;
	volatile uint32_t disconnectReason;
	volatile uint32_t rejectedCmd;
	volatile uint32_t chipId;
	volatile uint32_t badCmd;        // Last SDIO command that failed and its status.
	volatile uint32_t badStatus;
	volatile uint32_t frames;
	volatile uint32_t connectFrames; // How long the last connection took.
	volatile uint32_t lines;         // Time used by the last call in scanlines (63.6 us each).
	volatile uint32_t maxLines;      // The host may reset this.
	volatile uint32_t stackUsed;

	// The first failure of all tries with the SDIO commands before it. No data, so it can't contain any keys.
	volatile uint32_t firstError;
	volatile uint32_t firstStep;     // step<<8 | bootStep.
	volatile uint32_t ram[8];        // Parts of the chip's RAM after turning it on and before the start. See ar6k_boot.c.
	volatile uint32_t stubResult;
	volatile uint32_t numTries;
	volatile DsrTry tries[DSR_MAX_TRIES]; // The last one stays at the end if there are more.
	volatile uint32_t blockFrames;   // How long the part took that can't be interrupted.
	volatile uint32_t traceCount;    // Number of commands. The last one is at (traceCount - 1) % DSR_TRACE_SIZE.
	struct
	{
		uint32_t cmd, arg, resp, status;
	} trace[DSR_TRACE_SIZE];
	volatile uint32_t burst[8];      // How often 0, 1, ... 7 or more packets were waiting at once.

	// How often these were pressed.
	volatile uint32_t home;
	volatile uint32_t power;

	// Time used in all key exchanges together in scanlines. Only set on the ARM7.
	volatile uint32_t keyLines;

	// Nintendo Wi-Fi Connection of DS games over our connection (see game_wm.c). Older cores don't have this, so only use
	// it if netMagic is DSR_NET_MAGIC. The host calls netCheck() once per frame and after each run(), never while run()
	// is running. It works in interrupt handlers and returns quickly.
	volatile uint32_t netMagic;
	void (*netCheck)(void);
	volatile uint32_t net[8];        // Debugging, see GnStat in game_wm.c.

	// Debugging: The core sends reports over the network once a second (see gameNetDebugTick()). If debugMagic is
	// DSR_DEBUG_MAGIC, the host may set hostDebug to add its own part (words 16-117, see host.c).
	volatile uint32_t debugMagic;
	void (*volatile hostDebug)(uint32_t *out);
} DsrShared;

#define DSR_DEBUG_MAGIC   (0x31474244u) // "DBG1"

#define DSR_NET_MAGIC     (0x3154454Eu) // "NET1"

#define DSR_RUN(frames, lines)  (((frames) + 1u)<<16 | (lines))

#define DSR_HOST_MAGIC    (0x32485344u) // "DSH2"

// Between the in-game menu of the host and the core.
typedef struct
{
	// Set by hostInit(). Called once per frame while the menu is open, first: for the first time. Returns the pressed
	// buttons like DsrShared.pressed. NULL: No remote input.
	uint32_t (*frame)(uint32_t first);
	// Added to the time for the status line. Bits 8-23: Half of the IP address each, bits 24-27 of the second one:
	// 0: nothing, 1: connecting, 2: connected, 3: gave up.
	uint32_t status[2];
} DsrMenu;

typedef struct
{
	// Set by the caller.
	uint32_t sdk5;
	const void *arm9;                           // The game's ARM9 code in RAM.
	void (*vblank)(void);                       // The original functions. Our own ones call them.
	void (*keys)(uint16_t *extKeys, uint16_t value);
	const volatile uint32_t *valueBits;         // Settings of nds-bootstrap.
	volatile uint32_t *saveTimer;               // Not 0: The game has just saved.
	DsrMenu *menu;

	// Set by hostInit(). To be called instead of the original functions.
	void (*newVblank)(void);
	void (*newKeys)(uint16_t *extKeys, uint16_t value);
} DsrHostConfig;

// At the start of the binary. The host copies it to its address and clears the memory behind it up to endAddr.
typedef struct
{
	uint32_t magic;
	uint32_t startAddr;
	uint32_t endAddr;
	// Returns after about the given number of scanlines. Works in interrupt handlers. Call it once per frame or use
	// DSR_RUN() and tell how many frames have passed since the last call (0 is fine).
	void (*run)(uint32_t lines);
	DsrShared *shared;

	// Optional, for hosts without space for their own code (nds-bootstrap in DSi mode). Everything run() needs is done
	// by the core then. Older cores don't have DSR_HOST_MAGIC here.
	uint32_t hostMagic;
	void (*hostInit)(DsrHostConfig *config); // Call it before the game starts. firmware must already be set.
	const void *hostStatus;                  // For debugging.
	uint32_t hostStatusSize;
} DsrHeader;

#define DSL_MAGIC         (0x344C5344u) // "DSL4"

// Directly behind DsrHeader. Luma3DS puts the program into the RAM and the firmware of the Wi-Fi chip to endAddr before
// anything else gets started. It also sets the sizes and the sum, so others (nds-bootstrap) can check and use it.
typedef struct
{
	uint32_t magic;
	uint32_t boot;         // See remote_input_twl.h. Subtract startAddr for the offset in the program.
	uint32_t coreSize;     // The memory from there up to endAddr must be cleared before the first use.
	uint32_t firmwareSize; // 0: Not from Luma3DS.
	uint32_t sum;          // See dsrCalcSum().
} DslInfo;

static inline uint32_t dsrAddSum(uint32_t sum, const uint32_t *ptr, const uint32_t *const end)
{
	while(ptr < end) sum = (sum<<1 | sum>>31) + *ptr++;
	return sum;
}

// Of everything except DslInfo. Only valid until the first use because the program has variables. firmware: Where it is now.
static inline uint32_t dsrCalcSumAt(const DsrHeader *const core, const uint32_t *const firmware)
{
	const DslInfo *const info = (const DslInfo*)(core + 1);
	uint32_t sum = dsrAddSum(0, (const uint32_t*)core, (const uint32_t*)info);
	sum = dsrAddSum(sum, (const uint32_t*)(info + 1), (const uint32_t*)core + info->coreSize / 4);
	return dsrAddSum(sum, firmware, firmware + info->firmwareSize / 4);
}

static inline uint32_t dsrCalcSum(const DsrHeader *const core)
{
	return dsrCalcSumAt(core, (const uint32_t*)core->endAddr);
}
