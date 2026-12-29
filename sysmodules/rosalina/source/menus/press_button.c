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

#include <3ds.h>
#include "menus/press_button.h"
#include "input_redirection.h"
#include "draw.h"

// Not HID bits: these two are sent as system notifications
#define PRESS_HOME      BIT(30)
#define PRESS_POWER     BIT(31)

static u32 pendingButton = 0;

static void selectButton(u32 button)
{
    // Don't let the application see the A press used to choose the entry
    waitForKeysReleased(3000);

    if(!(button & (PRESS_HOME | PRESS_POWER)))
    {
        Result res = InputRedirection_PrepareButtonPress();
        if(R_FAILED(res))
        {
            do
            {
                Draw_Lock();
                Draw_DrawString(10, 10, COLOR_TITLE, "Press button");
                Draw_DrawFormattedString(10, 30, COLOR_WHITE, "Failed (0x%08lx).\n\nPress B to go back.", (u32)res);
                Draw_FlushFramebuffer();
                Draw_Unlock();
            }
            while(!(waitInput() & KEY_B) && !menuShouldExit);
            return;
        }
    }

    pendingButton = button;
    menuRequestClose();
}

void PressButtonMenu_SendPending(void)
{
    u32 button = pendingButton;
    pendingButton = 0;

    if(button == 0)
        return;

    if(button & PRESS_HOME)
    {
        svcSleepThread(300 * 1000 * 1000LL);
        srvPublishToSubscriber(0x204, 0); // HOME pressed
        svcSleepThread(100 * 1000 * 1000LL);
        srvPublishToSubscriber(0x205, 0); // HOME released
    }
    else if(button & PRESS_POWER)
    {
        svcSleepThread(300 * 1000 * 1000LL);
        srvPublishToSubscriber(0x202, 0); // POWER pressed
    }
    else
        InputRedirection_PerformButtonPress(button);
}

static void pressSelect(void) { selectButton(KEY_SELECT); }
static void pressStart(void) { selectButton(KEY_START); }
static void pressA(void) { selectButton(KEY_A); }
static void pressB(void) { selectButton(KEY_B); }
static void pressX(void) { selectButton(KEY_X); }
static void pressY(void) { selectButton(KEY_Y); }
static void pressL(void) { selectButton(KEY_L); }
static void pressR(void) { selectButton(KEY_R); }
static void pressZL(void) { selectButton(KEY_ZL); }
static void pressZR(void) { selectButton(KEY_ZR); }
static void pressUp(void) { selectButton(KEY_DUP); }
static void pressDown(void) { selectButton(KEY_DDOWN); }
static void pressLeft(void) { selectButton(KEY_DLEFT); }
static void pressRight(void) { selectButton(KEY_DRIGHT); }
static void pressHOME(void) { selectButton(PRESS_HOME); }
static void pressPOWER(void) { selectButton(PRESS_POWER); }

Menu pressButtonMenu = {
    "Press button",
    {
        { "Select", METHOD, .method = &pressSelect },
        { "Start", METHOD, .method = &pressStart },
        { "A", METHOD, .method = &pressA },
        { "B", METHOD, .method = &pressB },
        { "X", METHOD, .method = &pressX },
        { "Y", METHOD, .method = &pressY },
        { "L", METHOD, .method = &pressL },
        { "R", METHOD, .method = &pressR },
        { "ZL", METHOD, .method = &pressZL, .visibility = &menuCheckN3ds },
        { "ZR", METHOD, .method = &pressZR, .visibility = &menuCheckN3ds },
        { "Up", METHOD, .method = &pressUp },
        { "Down", METHOD, .method = &pressDown },
        { "Left", METHOD, .method = &pressLeft },
        { "Right", METHOD, .method = &pressRight },
        { "HOME", METHOD, .method = &pressHOME },
        { "POWER", METHOD, .method = &pressPOWER },
        {},
    }
};
