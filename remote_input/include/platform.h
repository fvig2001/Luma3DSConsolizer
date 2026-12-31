// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "types.h"
#include "ds_remote.h"

extern DsrShared g_shared;

#ifdef __ARM11__
extern u32 g_ioBase; // See RiHost.
#endif

// Gives control back to the host until the next frame.
void coYield(void);

// Same but only if our time for this frame is used up. Must be called regularly by everything that takes long.
void coPoll(void);

// Call this instead if there is nothing to do until the chip has something for us.
void coWait(void);

// Test only.
DsrTry* curTry(void);

// Until the end of the block nothing yields, so the host has to wait.
void coBlock(const bool block);

// In steps of one frame.
u32 getMs(void);

// These always wait at least until the next frame. Except in a block, where they are precise.
void TIMER_sleepMs(const u32 ms);
void TIMER_sleepUs(const u32 us);

u32 PRNG_GetRand0(void);
u32 PRNG_GetRand1(void);
