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
#include "wifi/input_redirection.h"
#include "platform.h"


// Apps send their state every 50 ms even if nothing changed.
#define TIMEOUT_MS  (500u)

// D-pad (1 = pressed). Same order as on the GBA.
#define DPAD_RIGHT  (1u<<4)
#define DPAD_LEFT   (1u<<5)
#define DPAD_UP     (1u<<6)
#define DPAD_DOWN   (1u<<7)

// Circle pad. 12 bits per axis. Apps use up to about 1500 in each direction.
#define CPAD_CENTER     (0x800)
#define CPAD_DEAD_ZONE  (400)

// Touch screen. 12 bits per axis below.
#define TOUCH_PRESSED   (1u<<24)

// HOME/power buttons (1 = pressed).
#define SPECIAL_HOME        (1u<<0)
#define SPECIAL_POWER       (1u<<1)
#define SPECIAL_POWER_HELD  (1u<<2)


static u16 g_pressed = 0;
static u16 g_tapped = 0; // Recently pressed buttons, even if they are already released.
static u32 g_tapFrame = 0;
static u32 g_lastTouch = 0;   // Same for the touch screen.
static u32 g_touchFrame = 0;
static u32 g_touch = 0;
static u32 g_releaseFrame = 0;  // When the pen was last lifted.
static u32 g_liftFrame = 0;     // Report no touch for 2 frames from here.
static bool g_lift = false;
static u32 g_packets = 0;
static u32 g_timeLeft = 0;
static u8 g_special = 0;
static bool g_homePressed = false;
static bool g_powerPressed = false;



// The GBA and DS have no analog input so this is converted to the 8 directions of the D-pad. All of them are equally large.
static u16 cpadToDpad(const u32 cpad)
{
	const s32 x = (s32)(cpad & 0xFFFu) - CPAD_CENTER;
	const s32 y = (s32)(cpad>>12 & 0xFFFu) - CPAD_CENTER;
	if(x * x + y * y < CPAD_DEAD_ZONE * CPAD_DEAD_ZONE) return 0;

	// 5/12 is about tan(22.5 degrees).
	const s32 absX = (x < 0 ? -x : x);
	const s32 absY = (y < 0 ? -y : y);
	u16 dpad = 0;
	if(absX * 12 > absY * 5) dpad |= (x < 0 ? DPAD_LEFT : DPAD_RIGHT);
	if(absY * 12 > absX * 5) dpad |= (y < 0 ? DPAD_DOWN : DPAD_UP);

	return dpad;
}

void inputRedirectionHandle(const u8 *const data, const u32 size)
{
	// Buttons (0 = pressed), touch screen, circle pad and optionally New 3DS and HOME/power buttons (4 each).
	// The first 12 buttons have the same order as on the GBA and DS. Everything else is not used.
	if(size < 12) return;

	const u16 old = g_pressed;
	const u16 buttons = ~((u32)data[1]<<8 | data[0]) & 0xFFFu;
	if((buttons & ~old) != 0)
	{
		g_tapped  |= buttons & ~old;
		g_tapFrame = g_shared.frames;
	}
	g_pressed  = buttons;
	g_pressed |= cpadToDpad((u32)data[10]<<16 | (u32)data[9]<<8 | data[8]);
	const u32 oldTouch = g_touch;
	g_touch    = (u32)data[7]<<24 | (u32)data[6]<<16 | (u32)data[5]<<8 | data[4];
	if((g_touch & TOUCH_PRESSED) == 0)
	{
		g_touch = 0;
		if(oldTouch != 0) g_releaseFrame = g_shared.frames;
	}
	else
	{
		if(oldTouch == 0)
		{
			g_touchFrame = g_shared.frames;
			// Pressed again before the game could see the lift, for example when packets arrive in a burst.
			// Without this 2 strokes become 1.
			if(g_lastTouch != 0 && g_shared.frames - g_releaseFrame < 2)
			{
				g_lift      = true;
				g_liftFrame = g_shared.frames;
			}
		}
		g_lastTouch = g_touch;
	}
	g_timeLeft = TIMEOUT_MS;
	g_packets++;

	// The state is repeated while a button is held but we only want to know when it was pressed.
	// Remember it because the release may arrive before anyone looks at it.
	const u8 special = (size >= 20 ? data[16] : 0);
	const u8 down    = special & ~g_special;
	g_special = special;
	if((down & SPECIAL_HOME) != 0) g_homePressed = true;
	if((down & (SPECIAL_POWER | SPECIAL_POWER_HELD)) != 0) g_powerPressed = true;
}

// Several packets may arrive in a frame. The game must not miss a button that was only pressed for a short time.
// It reads them once per frame, but we don't know when.
void inputRedirectionNewFrame(void)
{
	if(g_shared.frames - g_tapFrame >= 2) g_tapped = 0;
	if(g_touch == 0 && g_shared.frames - g_touchFrame >= 3) g_lastTouch = 0; // Games want to see it twice.
	if(g_lift && g_shared.frames - g_liftFrame >= 2) g_lift = false;
}

void inputRedirectionTick(const u32 ms)
{
	if(g_timeLeft > ms) g_timeLeft -= ms;
	else inputRedirectionReset();
}

u16 inputRedirectionGetPressed(void)
{
	return g_pressed | g_tapped;
}

u32 inputRedirectionGetTouch(void)
{
	if(g_lift) return 0;

	return (g_touch == 0 ? g_lastTouch : g_touch);
}

u32 inputRedirectionGetPackets(void)
{
	return g_packets;
}

bool inputRedirectionHomePressed(void)
{
	const bool pressed = g_homePressed;
	g_homePressed = false;

	return pressed;
}

bool inputRedirectionPowerPressed(void)
{
	const bool pressed = g_powerPressed;
	g_powerPressed = false;

	return pressed;
}

void inputRedirectionReset(void)
{
	g_pressed      = 0;
	g_tapped       = 0;
	g_touch        = 0;
	g_lastTouch    = 0;
	g_lift         = false;
	g_timeLeft     = 0;
	// Keep g_special. A button held during a short interruption must not count as pressed again.
	g_homePressed  = false;
	g_powerPressed = false;
}
