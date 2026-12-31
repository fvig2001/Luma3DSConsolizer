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

// Variables of AgbBg. Keep in sync with arm9/source/agb_remote_input.c
typedef struct
{
    u32 held;
    u32 down;
    u32 up;
} PadState;

typedef struct
{
    u32 unk[4];
    vu8 signaled;
} Event;
static_assert(sizeof(Event) == 20, "Error: Event has the wrong size!");

#define STATE_HOME_DIALOG  (2u)

// The notice is open when a game starts. Closes after some time or by touching the screen, which also opens it again.
#define NOTICE_CLOSED      (12u)

typedef struct
{
    PadState *pad;   // Buttons of the console. Used for the dialog that the HOME button opens.
    const vu8 *state;
    Event *events;   // HOME button pressed, power button pressed. Set by a system notification.
    const vu8 *noticeState; // Information about sleep mode on the bottom screen.
} AgbBgVars;

extern const AgbBgVars g_agbBg;
