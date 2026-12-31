// SPDX-License-Identifier: GPL-3.0-or-later
// Interface of the ARM11 binary for GBA mode. The state uses the same struct as the ARM7 one.
//
// arm9/source/agb_remote_input.c adds the networks and the Wi-Fi firmware, so the result is a single block ("the file").
// What agb_remote_input/ must do with it:
//  1. Read the whole file to an address that is a multiple of 32, in memory that is readable, writable and executable.
//  2. Check magic, version and size.
//  3. Write back the data cache and invalidate the instruction cache for it.
//  4. Fill in RiHost, call start() once and then run() regularly.
#pragma once

#include <stdint.h>
#include "ds_remote.h"

#define RI_MAGIC    (0x31314952u) // "RI11"
#define RI_VERSION  (1u)

// Values for DsrShared.error in addition to the ones of the WiFi code.
#define RI_ERR_NO_FIRMWARE  (101u)

typedef struct
{
	uint32_t magic;
	uint32_t version;
	uint32_t size;        // Of the whole file. Includes the memory for variables, so nothing behind it is used.
	uint32_t startOffset; // Of start(). See RiStartFunc.
	uint32_t dataOffset;  // Of RiData. At the end of the file if it was not added yet.
} RiHeader;

// Added by arm9/source/agb_remote_input.c
typedef struct
{
	DsrNetwork networks[DSR_MAX_NETWORKS];
	uint32_t firmwareSize;
	uint8_t firmware[];   // See WifiFirmware in arm9/source/wifi_firmware.c
} RiData;

typedef struct
{
	uint32_t ioBase;              // Where the registers at 0x10100000 are mapped.
	uint32_t (*getTicks)(void);   // Any clock that counts up. May overflow, but not more than once between 2 calls of run().
	uint32_t ticksPerMs;

	uint32_t random[16];
} RiHost;

typedef struct
{
	// Returns after about this time. Needs about 500 bytes of stack. Never call it from 2 threads or interrupts at once.
	void (*run)(uint32_t budgetUs);
	DsrShared *shared;            // Set stop and call run() until stopped is set to turn everything off.
} RiApi;

// The host struct is copied. Returns NULL if it was already called.
typedef const RiApi* (*RiStartFunc)(const RiHost *host);
