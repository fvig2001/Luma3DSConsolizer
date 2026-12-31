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

// Protocol based on DSiWifi by Max Thomas (MIT) and the NWM system module.

#include <string.h>
#include "types.h"
#include "wifi/ar6k_htc.h"
#include "wifi/ar6k_boot.h"
#include "wifi/ar6k_sdio.h"
#include "platform.h"


// Function 1 registers.
#define MBOX0_END             (0x1000u) // Accessing the last byte marks the end of a message.
#define REG_ERROR_INT_STATUS  (0x402u)
#define REG_LOOKAHEAD_VALID   (0x405u)
#define REG_LOOKAHEAD0        (0x408u)

#define ERROR_INT_TX_OVERFLOW (1u)

#define MSG_READY             (1u)
#define MSG_CONNECT           (2u)
#define MSG_CONNECT_RESP      (3u)
#define MSG_SETUP_COMPLETE    (4u)

#define FLAG_NEED_CREDITS     (1u) // Send.
#define FLAG_TRAILER          (2u) // Receive.

#define TRAILER_CREDITS       (1u)

#define MAX_FRAME_SIZE        (2048u)
#define NUM_ENDPOINTS         (9u)

typedef struct
{
	u8 endpoint;
	u8 flags;
	u16 size;       // Without header and padding.
	u8 trailerSize; // Receive only.
	u8 unused;
} FrameHeader;
static_assert(sizeof(FrameHeader) == 6, "Error: FrameHeader has the wrong size!");

#define TRY(expr)  do {const u32 tryRes = (expr); if(tryRes != 0) return tryRes;} while(0)


static u32 g_credits = 0;
static u8 g_endpoints[AR6K_SVC_NUM] = {0};
alignas(32) static u8 g_rxBuf[MAX_FRAME_SIZE];



static u32 paddedSize(const u32 size)
{
	return (size + AR6K_BLOCK_SIZE - 1) & ~(AR6K_BLOCK_SIZE - 1);
}

static u32 writeBytes(u32 *const addr, const void *const data, const u32 size)
{
	const u8 *const data8 = (const u8*)data;
	for(u32 i = 0; i < size; i++) TRY(AR6K_write8(1, (*addr)++, data8[i]));

	return 0;
}

static u32 sendFrame(const u8 endpoint, const u8 flags, const void *const head, const u32 headSize,
                     const void *const data, const u32 dataSize)
{
	const FrameHeader header = {endpoint, flags, headSize + dataSize, 0, 0};
	u32 addr = MBOX0_END - paddedSize(sizeof(header) + headSize + dataSize);
	TRY(writeBytes(&addr, &header, sizeof(header)));
	TRY(writeBytes(&addr, head, headSize));
	TRY(writeBytes(&addr, data, dataSize));
	while(addr < MBOX0_END) TRY(AR6K_write8(1, addr++, 0));

	u8 err;
	TRY(AR6K_read8(1, REG_ERROR_INT_STATUS, &err));
	return (err & ERROR_INT_TX_OVERFLOW ? AR6K_ERR_OVERFLOW : 0);
}

static void parseTrailer(const u8 *trailer, u32 size)
{
	while(size >= 2)
	{
		const u32 recordSize = trailer[1];
		if(recordSize > size - 2) break;

		if(trailer[0] == TRAILER_CREDITS)
		{
			// Pairs of endpoint and credits.
			for(u32 i = 0; i + 1 < recordSize; i += 2) g_credits += trailer[2 + i + 1];
		}

		trailer += 2 + recordSize;
		size -= 2 + recordSize;
	}
}

u32 AR6K_htcReceive(Ar6kPacket *const packet, const u32 timeoutMs)
{
	const u32 start = getMs();
	while(1)
	{
		u8 valid;
		TRY(AR6K_read8(1, REG_LOOKAHEAD_VALID, &valid));
		if(valid & 1) break;
		if(getMs() - start >= timeoutMs) return AR6K_ERR_TIMEOUT;

		coWait();
	}

	// Get the size from the first 4 bytes without taking them out of the mailbox.
	u32 lookahead;
	TRY(AR6K_readReg32(REG_LOOKAHEAD0, &lookahead));
	const u32 frameSize = paddedSize(sizeof(FrameHeader) + (lookahead>>16));
	if((lookahead & 0xFFu) >= NUM_ENDPOINTS || frameSize > MAX_FRAME_SIZE) return AR6K_ERR_PROTOCOL;

	for(u32 i = 0; i < frameSize; i += AR6K_BLOCK_SIZE)
		TRY(AR6K_readBlock(1, MBOX0_END - frameSize + i, &g_rxBuf[i]));
	if(memcmp(g_rxBuf, &lookahead, 4) != 0) return AR6K_ERR_PROTOCOL;

	const FrameHeader *const header = (const FrameHeader*)g_rxBuf;
	const u8 *const data = &g_rxBuf[sizeof(FrameHeader)];
	u32 size = header->size;
	if(header->flags & FLAG_TRAILER)
	{
		const u32 trailerSize = header->trailerSize;
		if(trailerSize > size) return AR6K_ERR_PROTOCOL;
		size -= trailerSize;
		parseTrailer(data + size, trailerSize);
	}

	packet->endpoint = header->endpoint;
	packet->size     = size;
	packet->data     = data;

	return 0;
}

u32 AR6K_htcSend(const u8 endpoint, const void *const head, const u32 headSize,
                 const void *const data, const u32 dataSize)
{
	if(headSize + dataSize > AR6K_HTC_MAX_SEND) return AR6K_ERR_PROTOCOL;

	while(g_credits == 0)
	{
		Ar6kPacket dropped;
		TRY(AR6K_htcReceive(&dropped, 1000));
	}
	g_credits--;

	return sendFrame(endpoint, FLAG_NEED_CREDITS, head, headSize, data, dataSize);
}

// Waits for a control message.
static u32 receiveMsg(const u16 id, const u32 minSize, const u8 **const msg)
{
	Ar6kPacket packet;
	TRY(AR6K_htcReceive(&packet, 2000));

	*msg = packet.data;
	const bool ok = packet.endpoint == 0 && packet.size >= minSize && *(const u16*)packet.data == id;
	return (ok ? 0 : AR6K_ERR_PROTOCOL);
}

static u32 connectService(const Ar6kService service)
{
	// ID, service, flags, meta data size and padding.
	// Flags: Reduce credit dribble at half of the credits. Not for control.
	const u16 msg[4] = {MSG_CONNECT, 0x100u + service, (service == AR6K_SVC_WMI ? 0 : 5), 0};
	TRY(sendFrame(0, 0, msg, sizeof(msg), NULL, 0));

	// ID (2), service (2), status, endpoint, max message size (2), meta data size, padding.
	const u8 *resp;
	TRY(receiveMsg(MSG_CONNECT_RESP, 10, &resp));
	if(((const u16*)resp)[1] != msg[1] || resp[4] != 0 || resp[5] == 0 || resp[5] >= NUM_ENDPOINTS)
		return AR6K_ERR_PROTOCOL;
	g_endpoints[service] = resp[5];

	return 0;
}

u32 AR6K_htcStart(void)
{
	// ID, credits, credit size.
	const u8 *msg;
	g_credits = 0;
	TRY(receiveMsg(MSG_READY, 6, &msg));
	const u32 credits = ((const u16*)msg)[1];

	for(u32 i = 0; i < AR6K_SVC_NUM; i++) TRY(connectService(i));

	const u16 complete = MSG_SETUP_COMPLETE;
	TRY(sendFrame(0, 0, &complete, sizeof(complete), NULL, 0));
	g_credits = credits;

	return 0;
}

u8 AR6K_htcGetEndpoint(const Ar6kService service)
{
	return g_endpoints[service];
}
