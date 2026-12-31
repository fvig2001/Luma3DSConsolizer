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

// Firmware start through the boot ROM (BMI). Returns the same errors as
// ar6k_sdio.h or one of these.
#define AR6K_ERR_OVERFLOW  (4u) // The chip didn't empty the mailbox fast enough.
#define AR6K_ERR_RESET     (5u) // The chip didn't restart.
#define AR6K_ERR_BOARD     (6u) // The board data is invalid.
#define AR6K_ERR_FW_FILE   (14u) // ARM11 only: The firmware is missing or invalid.

// Chip RAM with parameters shared between the firmware and us.
#define AR6K_HOST_INTEREST  (0x520000u)

typedef struct
{
	u32 step;        // Last step started.
	u32 chipId;
	u32 boardData;   // Chip address of the board data (EEPROM copy).
	u32 boardVersion;
} Ar6kBootInfo;


// Reads 4 bytes from the mailbox.
u32 AR6K_mboxRead32(u32 *const out);

// Asks the boot ROM for the chip version. Only before the firmware is started.
u32 AR6K_bmiGetTargetId(u32 *const version, u32 *const type);

// Uploads the firmware and starts it. On ARM7 the first call restarts the one that is already in the chip's RAM and only
// uploads ours if that fails. It's also the only one if there is no file.
// Function 1 must be enabled.
u32 AR6K_restartFirmware(Ar6kBootInfo *const info);

#ifdef __cplusplus
} // extern "C"
#endif
