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
#include "wifi/wpa.h"


#ifdef __cplusplus
extern "C"
{
#endif

// Firmware control (WMI). Returns the same errors as ar6k_htc.h.
typedef enum
{
	AR6K_SEC_OPEN  = 0u,
	AR6K_SEC_WEP   = 1u,
	AR6K_SEC_WPA   = 2u,
	AR6K_SEC_WPA2  = 3u
} Ar6kSecurity;

typedef struct
{
	u8 bssid[6];
	u16 channel;     // Frequency in MHz.
	u8 snr;          // In dB above noise.
	u8 security;     // See Ar6kSecurity.
	char ssid[33];   // Empty if hidden.
	u8 rsnIe[WPA_MAX_IE_SIZE]; // WPA2 settings including ID and size. ID is 0 if there are none.
} Ar6kAp;


// Waits until the firmware accepts commands. Call after AR6K_htcStart().
u32 AR6K_wmiStart(void);

// Our MAC address. Valid after AR6K_wmiStart().
const u8* AR6K_wmiGetMac(void);

// Listens on all channels. numAps is the array size on input and number of found APs on output.
u32 AR6K_wmiScan(Ar6kAp *const aps, u32 *const numAps);

// The same for only one channel (in MHz).
u32 AR6K_wmiScanChannel(const u16 channel, Ar6kAp *const aps, u32 *const numAps);

typedef enum
{
	AR6K_PACKET_OTHER        = 0u, // Nothing important.
	AR6K_PACKET_CONNECTED    = 1u, // data = RSN element we sent to the AP or NULL.
	AR6K_PACKET_DISCONNECTED = 2u, // type = reason of the chip<<8 | protocol reason.
	AR6K_PACKET_ERROR        = 3u, // The firmware didn't like a command. type = command.
	AR6K_PACKET_DATA         = 4u  // type = ethernet type. data = contents without ethernet header.
} Ar6kPacketKind;

typedef struct
{
	Ar6kPacketKind kind;
	u32 type;
	u8 dst[6];       // Data only.
	u8 src[6];
	const u8 *data;  // Valid until the next receive or send.
	u32 size;
} Ar6kEthPacket;


// Starts connecting. Only for APs with usable RSN settings (see wpaParseRsn()).
u32 AR6K_wmiConnect(const Ar6kAp *const ap);

u32 AR6K_wmiDisconnect(void);

// Waits for a packet. Returns AR6K_ERR_TIMEOUT if there is none.
u32 AR6K_wmiReceive(Ar6kEthPacket *const packet, const u32 timeoutMs);

u32 AR6K_wmiSend(const u8 dst[6], const u16 type, const void *const data, const u32 size);

// Makes sure all data before this is sent before the next commands take effect.
u32 AR6K_wmiSync(void);

u32 AR6K_wmiSetPairwiseKey(const u8 key[16]);
u32 AR6K_wmiSetGroupKey(const u8 index, const u8 *const key, const u8 keySize, const u8 rsc[8]);

// ID of the last received event for debugging.
u16 AR6K_wmiGetLastEvent(void);

#ifdef __cplusplus
} // extern "C"
#endif
