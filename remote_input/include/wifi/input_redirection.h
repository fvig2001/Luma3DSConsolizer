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

// Receiver for the InputRedirection protocol of Luma3DS. Existing apps for it work with this.
// No hardware access so it can be tested on a PC.
#define INPUT_REDIRECTION_PORT  (4950u)


void inputRedirectionHandle(const u8 *const data, const u32 size);

// Releases all buttons if no packet arrived for some time. Must be called regularly with the passed time.
void inputRedirectionNewFrame(void);
void inputRedirectionTick(const u32 ms);

// Returns the pressed DS buttons. This includes the circle pad as D-pad.
u16 inputRedirectionGetPressed(void);

// Returns 0 or the touched position. See DsrShared.
u32 inputRedirectionGetTouch(void);

// Returns the number of packets since the start.
u32 inputRedirectionGetPackets(void);

// Return true once after the button was pressed.
bool inputRedirectionHomePressed(void);
bool inputRedirectionPowerPressed(void);

void inputRedirectionReset(void);

#ifdef __cplusplus
} // extern "C"
#endif
