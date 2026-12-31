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

// Minimal IPv4: Gets an address with DHCP, answers ARP and pings and receives UDP.
// No hardware access so it can be tested on a PC.
#define NET_MAX_PACKET  (1000u) // Biggest packet we send.

// Sends an ethernet packet. Errors must be handled by the owner.
typedef void (*NetSendFunc)(const u8 dst[6], const u16 type, const void *const data, const u32 size);

// Received UDP data for our address.
typedef void (*NetUdpFunc)(const u16 port, const u8 *const data, const u32 size);


// Changed by Luma in the finished binary, see arm9/source/twl_remote_input.c
typedef struct
{
	char magic[12]; // "DSRWANTEDIP4"
	u8 ip[4];       // 0.0.0.0: Let the server choose.
} NetWantedIp;

extern volatile NetWantedIp g_netWantedIp;

// The seed should be random.
void netInit(const u8 mac[6], const u32 seed, const NetSendFunc send, const NetUdpFunc udp);

// Handles a received ethernet packet.
void netHandle(const u8 src[6], const u16 type, const u8 *const data, const u32 size);

// Must be called regularly with the passed time.
void netTick(const u32 ms);

// True if the network doesn't answer anymore. Connect again.
bool netIsLost(void);

// Returns our address or NULL if we don't have one (yet).
const u8* netGetIp(void);
u32 netGetState(void); // Debugging.

// Sends a UDP broadcast from our address (debugging). Does nothing without an address or if it's too big.
void netBroadcastUdp(const u16 port, const void *const data, const u32 size);

#ifdef __cplusplus
} // extern "C"
#endif
