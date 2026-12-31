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

// Packet layer between us and the running firmware (HTC).
// Returns the same errors as ar6k_sdio.h/ar6k_boot.h or this one.
#define AR6K_ERR_PROTOCOL  (7u) // Unexpected data from the chip.

#define AR6K_HTC_MAX_SEND  (1600u) // Ethernet frames of the game. The mailbox has 2048 bytes.

// Services for AR6K_htcGetEndpoint().
typedef enum
{
	AR6K_SVC_WMI  = 0u,
	AR6K_SVC_BE   = 1u, // Best effort data.
	AR6K_SVC_BK   = 2u, // Background data.
	AR6K_SVC_VI   = 3u, // Video data.
	AR6K_SVC_VO   = 4u, // Voice data.
	AR6K_SVC_NUM  = 5u
} Ar6kService;

typedef struct
{
	u8 endpoint;
	u16 size;
	const u8 *data; // Valid until the next receive or send. 2 bytes aligned.
} Ar6kPacket;


// Waits for the firmware and connects all services.
u32 AR6K_htcStart(void);

u8 AR6K_htcGetEndpoint(const Ar6kService service);

// Sends 2 buffers as one packet. May receive and drop packets while waiting for credits.
u32 AR6K_htcSend(const u8 endpoint, const void *const head, const u32 headSize,
                 const void *const data, const u32 dataSize);

// Waits for a packet. Returns AR6K_ERR_TIMEOUT if there is none.
u32 AR6K_htcReceive(Ar6kPacket *const packet, const u32 timeoutMs);

#ifdef __cplusplus
} // extern "C"
#endif
