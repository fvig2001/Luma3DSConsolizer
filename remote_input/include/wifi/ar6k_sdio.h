#pragma once

/*
 *   This file is part of Luma3DS
 *   Copyright (C) 2026 Luma3DS contributors
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "types.h"


#ifdef __cplusplus
extern "C"
{
#endif

// SDIO access to the Atheros AR6014 WiFi chip (TMIO controller 2, port 0).
// All functions returning u32 return 0 on success. Otherwise the TMIO status
// error bits (upper half, see STATUS_ERR_* in drivers/tmio.h) or one of these.
#define AR6K_ERR_TIMEOUT  (1u) // The chip didn't get ready in time.
#define AR6K_ERR_R5       (2u) // The chip rejected a register access.
#define AR6K_ERR_VOLTAGE  (3u) // The chip doesn't support 3.3V.
#define AR6K_ERR_NO_ACCESS (13u) // The controller is not accessible.

#define AR6K_BLOCK_SIZE   (128u)


// Connects the chip and initializes the controller.
u32 AR6K_powerOn(void);

// Turns the controller off.
void AR6K_powerOff(void);

// Brings the SDIO interface up in 1 bit mode.
u32 AR6K_sdioInit(void);

// Switches to 4 bit bus width and sets the block sizes.
u32 AR6K_sdioSetupBus(void);

// Enables function 1 (the WiFi function).
u32 AR6K_sdioEnableFunc1(void);

// Single byte access (CMD52).
u32 AR6K_read8(const u8 func, const u32 addr, u8 *const out);
u32 AR6K_write8(const u8 func, const u32 addr, const u8 val);

// Multi byte access with incrementing address (CMD53 byte mode, 1 block).
// buf must be AR6K_BLOCK_SIZE bytes big.
u32 AR6K_readBlock(const u8 func, const u32 addr, void *const buf);

// Little endian function 1 register access.
u32 AR6K_readReg32(const u32 addr, u32 *const out);

// Chip internal memory/register access through the diagnostic window.
u32 AR6K_diagRead32(const u32 addr, u32 *const out);
u32 AR6K_diagWrite32(const u32 addr, const u32 val);

#ifdef __cplusplus
} // extern "C"
#endif
