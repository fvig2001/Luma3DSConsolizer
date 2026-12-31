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

/*
    Remote input for GBA games in AGB_FIRM.

    This runs inside of AgbBg, the only process on the Arm11 side of AGB_FIRM. Luma's Arm9 code adds it to AgbBg
    and hooks the function that sets the GBA button override registers once per frame.
    Everything about WiFi is in a separate program, see remote_input/. It runs in our own low priority thread.
*/

#include "types.h"
#include "svc.h"
#include "agb_bg.h"
#include "data_block.h"
#include "message.h"
#include "remote_input_arm11.h"

// The lowest. The default for threads in AgbBg is 0x30 and the kernel doesn't switch between threads with the same
// priority on its own, so we would block them while waiting for the hardware.
#define THREAD_PRIORITY  (0x3F)
#define THREAD_CORE      (-2)   // Default of the process.
#define RUN_US           (10000u)
#define UPDATE_NS        (5000000ll)
#define CONNECT_NS       (1000000ll)

// AgbBg gets 0x10100000-0x10500000 mapped here by the AGB_FIRM kernel, accessible from user mode.
#define IO_COMMON_BASE   (0x1EC00000u)

// Don't slow down the start of the game.
#define THREAD_START_FRAME  (300u) // ~5 seconds.

// Values for DsrShared.error.
#define ERR_NOT_FOUND    (9u)
#define ERR_SECURITY     (10u)

static alignas(8) u8 threadStack[0x1000]; // The Wi-Fi code has its own.

// Written by our thread and read by the hook. The hook resets the last 2.
static vu16 remotePressed = 0;
static vu8 remoteHome = 0;
static vu8 remotePower = 0;

extern const vu32 g_runEnd; // Filled in by Luma. See start.s

static u32 getTicks(void)
{
    return (u32)svcGetSystemTick();
}

// Returns NULL if the Wi-Fi code is not valid.
static const RiApi *startWifiCode(void)
{
    const RiHeader *header = (const RiHeader *)__data_block__.wifiCode;
    if(header->magic != RI_MAGIC || header->version != RI_VERSION || header->size != g_runEnd - (u32)header) return NULL;

    RiHost host = {.ioBase = IO_COMMON_BASE, .getTicks = getTicks, .ticksPerMs = TICKS_PER_MS};
    for(u32 i = 0; i < 16; i++) host.random[i] = __data_block__.random[i];

    const RiStartFunc start = (RiStartFunc)((u32)header + header->startOffset);
    return start(&host);
}

static void showConnected(const DsrShared *s)
{
    char text[16];
    char *out = text;
    for(u32 i = 0; i < 4; i++)
    {
        const u32 num = s->ip[i];
        if(i != 0) *out++ = '.';
        if(num >= 100) *out++ = '0' + num / 100;
        if(num >= 10) *out++ = '0' + num / 10 % 10;
        *out++ = '0' + num % 10;
    }
    *out = '\0';

    messageShow("Wi-Fi connected", text);
}

static void showFailed(u32 error)
{
    const char *text;
    switch(error)
    {
        case DSR_ERR_NO_CONFIG:  text = "No WPA2 network saved"; break;
        case RI_ERR_NO_FIRMWARE: text = "No Wi-Fi firmware"; break;
        case ERR_SECURITY:       text = "Needs WPA2 (AES)"; break;
        case ERR_NOT_FOUND:      text = "Network not found"; break;
        default:                 text = "Trying again...";
    }

    messageShow("Wi-Fi failed", text);
}

static void threadMain(void *arg)
{
    (void)arg;

    const RiApi *api = startWifiCode();
    if(api == NULL)
    {
        messageShow("Remote input", "Wi-Fi code not valid");
        svcExitThread();
    }

    const DsrShared *s = api->shared;
    bool connected = false, failed = false;
    u32 failures = 0, home = 0, power = 0;
    while(true)
    {
        api->run(RUN_US);

        // It turns WiFi off, releases all buttons and tries again on errors.
        remotePressed = s->pressed & 0x3FFu;
        if(s->home != home) remoteHome = 1;
        if(s->power != power) remotePower = 1;
        home  = s->home;
        power = s->power;

        const bool wasConnected = connected;
        connected = s->connected != 0;
        if(connected && !wasConnected)
        {
            failed = false;
            showConnected(s);
        }
        // Only once and not for each new try. Also not if the connection was just lost.
        else if((s->failures != failures || s->stopped) && !wasConnected && !failed)
        {
            failed = true;
            showFailed(s->error);
        }
        failures = s->failures;

        if(s->stopped) svcExitThread(); // Trying again doesn't help.
        svcSleepThread(connected ? UPDATE_NS : CONNECT_NS);
    }
}

// Called once per frame by AgbBg just before it uses the pad state and events. Must return quickly.
// Returns the pressed buttons for the GBA.
u32 agbInputGetPressed(void)
{
    static u32 frame = 0, lastPressed = 0, blocked = 0;
    if(frame <= THREAD_START_FRAME && frame++ == THREAD_START_FRAME)
    {
        // On errors the game continues without us.
        u32 handle = 0;
        svcCreateThread(&handle, threadMain, NULL, threadStack + sizeof(threadStack), THREAD_PRIORITY, THREAD_CORE);
    }

    if(remoteHome != 0)
    {
        remoteHome = 0;
        g_agbBg.events[0].signaled = 1;
    }
    if(remotePower != 0)
    {
        remotePower = 0;
        g_agbBg.events[1].signaled = 1;
    }

    // AgbBg calculates all of these from the hardware registers every frame.
    const u32 pressed = remotePressed;
    g_agbBg.pad->held |= pressed;
    g_agbBg.pad->down |= pressed & ~lastPressed;
    g_agbBg.pad->up   |= lastPressed & ~pressed;
    lastPressed = pressed;

    // Buttons pressed in the dialog must not do anything in the game, even if they are still held when it closes.
    if(*g_agbBg.state == STATE_HOME_DIALOG) blocked = pressed;
    else blocked &= pressed;

    return pressed & ~blocked;
}
