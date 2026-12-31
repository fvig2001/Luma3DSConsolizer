/*
*   This file is part of Luma3DS
*   Copyright (C) 2016-2020 Aurora Wright, TuxSH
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

#include <3ds/types.h>
#include "MyThread.h"

extern bool inputRedirectionEnabled;
extern Handle inputRedirectionThreadStartedEvent;

extern int inputRedirectionStartResult;
extern bool inputRedirectionMotionHookAvailable; ///< true if the hid gyroscope hook was found and installed
extern bool inputRedirectionAccelHookAvailable;  ///< true if the hid accelerometer hook was found and installed

/// Counters written by the gyroscope/accelerometer hooks since InputRedirection was started (diagnostics):
/// out = { gyro samples replaced, accel samples replaced, gyro hook entered, accel hook entered }
void InputRedirection_GetMotionDiagnostics(u32 out[4]);

MyThread *inputRedirectionCreateThread(void);
void inputRedirectionThreadMain(void);
Result InputRedirection_Disable(s64 timeout);
Result InputRedirection_DoOrUndoPatches(void);

/// Starts input redirection (patches + socket thread). Safe to call from any thread.
/// Returns 0 on success (or if already running).
Result InputRedirection_Start(void);
extern bool inputRedirectionDsEnabled;
void InputRedirection_LoadDsSetting(void);
void InputRedirection_SetDsSetting(bool enabled);

/// One-shot button press (KEY_* bits: A/B/X/Y/L/R/D-Pad/Start/Select/ZL/ZR)
Result InputRedirection_PrepareButtonPress(void);
void InputRedirection_PerformButtonPress(u32 keys);

/// Thread that waits for wifi, then starts input redirection (up to 5 attempts).
MyThread *inputRedirectionAutoStartCreateThread(void);
void inputRedirectionAutoStartThreadMain(void);

/**
 * Wire format (UDP port 4950, little endian). Old 20-byte packets still work.
 *   0  u32 hid pad        4  u32 touch        8  u32 circle pad
 *   12 u32 c-stick/ZL/ZR  16 u32 special buttons (HOME/POWER)
 *   -- optional motion extension (packet length >= 36) --
 *   20 s16 accel x,y,z    26 s16 gyro x(roll), y(pitch), z(yaw)   (raw HID units)
 *   32 u32 motion flags: bit0 = accel valid, bit1 = gyro valid
 */
#define INPUT_REDIRECTION_PACKET_BASE_SIZE    20
#define INPUT_REDIRECTION_PACKET_MOTION_SIZE  36
#define INPUT_REDIRECTION_MOTION_ACCEL_VALID  BIT(0)
#define INPUT_REDIRECTION_MOTION_GYRO_VALID   BIT(1)


