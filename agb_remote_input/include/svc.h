/*
*   This file is part of Luma3DS
*   Copyright (C) 2016-2021 Aurora Wright, TuxSH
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
*
*   Additional Terms 7.b and 7.c of GPLv3 apply to this file:
*       * Requiring preservation of specified reasonable legal notices or
*         author attributions in that material or in the Appropriate Legal
*         Notices displayed by works containing it.
*       * Prohibiting misrepresentation of the origin of that material,
*         or requiring that modified versions of such material be marked in
*         reasonable ways as different from the original version.
*/

#pragma once

#include "types.h"

// AgbBg is only allowed to use a few system calls. All of these are in its list.
s32 svcCreateThread(u32 *handle, void (*entry)(void *), void *arg, void *stackTop, s32 priority, s32 core);
void __attribute__((noreturn)) svcExitThread(void);
void svcSleepThread(s64 ns);
u64 svcGetSystemTick(void);

// Writes the data cache back to memory.
s32 svcStoreProcessDataCache(u32 process, const void *addr, u32 size);

#define CUR_PROCESS_HANDLE  (0xFFFF8001u)

#define TICKS_PER_MS        (268112u) // Rounded up. The clock is 268111856 Hz.
