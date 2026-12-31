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
#include "wifi/ar6k_boot.h"
#include "wifi/ar6k_sdio.h"
#include "platform.h"


// Function 1 registers.
#define REG_MBOX0             (0x0FFu) // Last byte of the mailbox 0 window.
#define REG_ERROR_INT_STATUS  (0x402u)
#define REG_LOOKAHEAD_VALID   (0x405u)
#define REG_BMI_CREDITS       (0x450u) // Reading decrements the counter.

#define ERROR_INT_TX_OVERFLOW (1u)

// Boot ROM commands.
#define BMI_DONE              (1u)
#define BMI_WRITE_MEMORY      (3u)
#define BMI_EXECUTE           (4u)
#define BMI_READ_SOC_REG      (6u)
#define BMI_WRITE_SOC_REG     (7u)
#define BMI_GET_TARGET_ID     (8u)
#define BMI_LZ_STREAM_START   (13u)
#define BMI_LZ_DATA           (14u)
#define BMI_MAX_DATA          (500u)

// Chip internal registers.
#define SOC_RESET_CONTROL     (0x4000u)
#define SOC_CPU_CLOCK         (0x4020u)
#define SOC_CLOCK_CONTROL     (0x4028u)
#define SOC_RESET_CAUSE       (0x40C0u)
#define SOC_SYSTEM_SLEEP      (0x40C4u)
#define SOC_CHIP_ID           (0x40ECu)
#define SOC_LOCAL_SCRATCH0    (0x180C0u)

#define RESET_COLD            (1u<<8)

// Host interest area offsets.
#define HI_APP_HOST_INTEREST  (0x00u) // HTC protocol version.
#define HI_OPTION_FLAG        (0x10u)
#define HI_DSET_LIST_HEAD     (0x18u)
#define HI_BOARD_DATA         (0x54u)
#define HI_BOARD_DATA_INITED  (0x58u)
#define HI_MBOX_IO_BLOCK_SIZE (0x6Cu)
#define HI_MBOX_YIELD_LIMIT   (0x74u)

#define BOARD_VERSION         (0x10u) // Offset in the board data.

#define STUB_EXEC_OFFSET      (0x400000u) // RAM is mirrored here for code.

#define FW_MAGIC              (0x57463641u) // "A6FW"

enum
{
	FW_MAIN      = 0u, // Compressed.
	FW_DATA      = 1u,
	FW_STUB      = 2u,
	FW_STUB_ARGS = 3u,
	FW_NUM_PARTS = 4u
};

typedef struct
{
	u32 magic;
	struct
	{
		u32 addr;
		u32 size;
	} parts[FW_NUM_PARTS];
	u8 data[];
} FwFile;
static_assert(sizeof(FwFile) == 36, "Error: FwFile has the wrong size!");


#define TRY(expr)  do {const u32 tryRes = (expr); if(tryRes != 0) return tryRes;} while(0)



// Waits until the register is not 0 (after masking).
static u32 waitReg(const u32 reg, const u8 mask)
{
	const u32 start = getMs();
	while(getMs() - start < 2000)
	{
		u8 val;
		TRY(AR6K_read8(1, reg, &val));
		if(val & mask) return 0;

		coPoll();
	}

	return AR6K_ERR_TIMEOUT;
}

static u32 mboxWrite(const void *const data, const u32 size)
{
	const u8 *const data8 = (const u8*)data;
	for(u32 i = 0; i < size; i++) TRY(AR6K_write8(1, REG_MBOX0, data8[i]));

	return 0;
}

u32 AR6K_mboxRead32(u32 *const out)
{
	// The bit means at least 4 bytes are available so only check once per word.
	TRY(waitReg(REG_LOOKAHEAD_VALID, 1));

	u32 val = 0;
	for(u32 i = 0; i < 4; i++)
	{
		u8 tmp;
		TRY(AR6K_read8(1, REG_MBOX0, &tmp));
		val |= (u32)tmp<<(8 * i);
	}
	*out = val;

	return 0;
}

static u32 bmiCmd(const u32 *const cmd, const u32 words, const void *const data, const u32 size)
{
	// The boot ROM grants a credit when it's ready for a command.
	TRY(waitReg(REG_BMI_CREDITS, 0xFF));
	TRY(mboxWrite(cmd, words * 4));
	TRY(mboxWrite(data, size));

	u8 err;
	TRY(AR6K_read8(1, REG_ERROR_INT_STATUS, &err));
	return (err & ERROR_INT_TX_OVERFLOW ? AR6K_ERR_OVERFLOW : 0);
}

u32 AR6K_bmiGetTargetId(u32 *const version, u32 *const type)
{
	const u32 cmd = BMI_GET_TARGET_ID;
	TRY(bmiCmd(&cmd, 1, NULL, 0));

	*type = 0;
	TRY(AR6K_mboxRead32(version));
	if(*version != 0xFFFFFFFFu) return 0;

	// Extended format: Size (including itself), version, type.
	u32 size;
	TRY(AR6K_mboxRead32(&size));
	TRY(AR6K_mboxRead32(version));
	return AR6K_mboxRead32(type);
}

static u32 bmiWriteMem(u32 addr, const u8 *data, u32 size)
{
	while(size > 0)
	{
		const u32 chunk = (size > BMI_MAX_DATA ? BMI_MAX_DATA : size);
		const u32 cmd[3] = {BMI_WRITE_MEMORY, addr, chunk};
		TRY(bmiCmd(cmd, 3, data, chunk));

		addr += chunk;
		data += chunk;
		size -= chunk;
	}

	return 0;
}

static u32 bmiWriteMem32(const u32 addr, const u32 val)
{
	return bmiWriteMem(addr, (const u8*)&val, 4);
}

static u32 bmiWriteReg(const u32 addr, const u32 val)
{
	const u32 cmd[3] = {BMI_WRITE_SOC_REG, addr, val};
	return bmiCmd(cmd, 3, NULL, 0);
}

static u32 bmiSetRegBits(const u32 addr, const u32 bits)
{
	const u32 cmd[2] = {BMI_READ_SOC_REG, addr};
	u32 val;
	TRY(bmiCmd(cmd, 2, NULL, 0));
	TRY(AR6K_mboxRead32(&val));
	return bmiWriteReg(addr, val | bits);
}

static u32 bmiLzStart(const u32 addr)
{
	const u32 cmd[2] = {BMI_LZ_STREAM_START, addr};
	return bmiCmd(cmd, 2, NULL, 0);
}

static u32 bmiWriteLz(const u32 addr, const u8 *data, u32 size)
{
	TRY(bmiLzStart(addr));
	while(size > 0)
	{
		const u32 chunk = (size > BMI_MAX_DATA ? BMI_MAX_DATA : size);
		const u32 cmd[2] = {BMI_LZ_DATA, chunk};
		TRY(bmiCmd(cmd, 2, data, chunk));

		data += chunk;
		size -= chunk;
	}

	// Starting another stream makes the boot ROM flush its caches.
	return bmiLzStart(0);
}

static u32 bmiExecute(const u32 addr, const u32 arg, u32 *const result)
{
	const u32 cmd[3] = {BMI_EXECUTE, addr, arg};
	TRY(bmiCmd(cmd, 3, NULL, 0));
	return AR6K_mboxRead32(result);
}

// Returns NULL if there is no valid firmware.
static const FwFile* getFirmware(void)
{
	const FwFile *const fw = (const FwFile*)g_shared.firmware;
	if(fw == NULL || g_shared.firmwareSize < sizeof(FwFile) || fw->magic != FW_MAGIC) return NULL;

	u32 left = g_shared.firmwareSize - sizeof(FwFile);
	for(u32 i = 0; i < FW_NUM_PARTS; i++)
	{
		const u32 size = fw->parts[i].size;
		if(size == 0 || size > left) return NULL;
		left -= size;
	}

	return (left == 0 ? fw : NULL);
}

// Same as for GBA games in Luma3DS.
static u32 upload(const FwFile *const fw)
{
	const u8 *data[FW_NUM_PARTS];
	data[0] = fw->data;
	for(u32 i = 1; i < FW_NUM_PARTS; i++) data[i] = data[i - 1] + fw->parts[i - 1].size;

	u32 options;
	TRY(AR6K_diagRead32(AR6K_HOST_INTEREST + HI_OPTION_FLAG, &options));
	curTry()->options = options;
	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_OPTION_FLAG, options | 1u<<3));

	// The stub arguments are overwritten by the main firmware so the order is important.
	TRY(bmiWriteMem(fw->parts[FW_STUB_ARGS].addr, data[FW_STUB_ARGS], fw->parts[FW_STUB_ARGS].size));
	TRY(bmiWriteMem(fw->parts[FW_STUB].addr, data[FW_STUB], fw->parts[FW_STUB].size));
	u32 result;
	TRY(bmiExecute(fw->parts[FW_STUB].addr + STUB_EXEC_OFFSET, 0, &result));
	g_shared.stubResult = result;
	TRY(bmiWriteLz(fw->parts[FW_MAIN].addr, data[FW_MAIN], fw->parts[FW_MAIN].size));
	TRY(bmiWriteMem(fw->parts[FW_DATA].addr, data[FW_DATA], fw->parts[FW_DATA].size));
	return bmiWriteMem32(AR6K_HOST_INTEREST + HI_DSET_LIST_HEAD, fw->parts[FW_DATA].addr);
}

#ifndef __ARM11__
// Test only: Is the firmware still there?
static u32 dumpRam(volatile u32 *const out)
{
	static const u32 addrs[4] = {AR6K_HOST_INTEREST + HI_BOARD_DATA_INITED, 0x524C00, 0x527000, 0x53FE18};
	for(u32 i = 0; i < 4; i++)
	{
		u32 val;
		TRY(AR6K_diagRead32(addrs[i], &val));
		out[i] = val;
	}

	return 0;
}
#endif

// Same steps as calico (devkitPro) and DSiWifi (Max Thomas).
// fw: NULL restarts what is in the RAM of the chip.
static u32 restart(Ar6kBootInfo *const info, const FwFile *const fw)
{
	*info = (Ar6kBootInfo){0};
	info->step = 1;
#ifndef __ARM11__ // There the chip was just reset and is already in the boot ROM.
	TRY(AR6K_diagRead32(SOC_CHIP_ID, &info->chipId));

	// Back to the boot ROM. The RAM keeps its contents.
	if(g_shared.failures == 0) TRY(dumpRam(&g_shared.ram[0]));

	info->step = 2;
	TRY(AR6K_diagWrite32(SOC_RESET_CONTROL, RESET_COLD));
	TIMER_sleepMs(8);
	u32 cause;
	TRY(AR6K_diagRead32(SOC_RESET_CAUSE, &cause));
	if((cause & 7u) != 2) return AR6K_ERR_RESET;
#endif

	info->step = 3;
	u32 version, type;
	TRY(AR6K_bmiGetTargetId(&version, &type));

	info->step = 4;
	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_APP_HOST_INTEREST, 2));
	TRY(bmiSetRegBits(SOC_LOCAL_SCRATCH0, 1u<<3));
	TRY(bmiSetRegBits(SOC_SYSTEM_SLEEP, 1));
#ifndef __ARM11__ // Not needed after a reset.
	TRY(bmiWriteReg(SOC_CLOCK_CONTROL, 5));
#endif
	TRY(bmiWriteReg(SOC_CPU_CLOCK, 0));

	info->step = 9;
	if(fw != NULL)
	{
		TRY(upload(fw));
#ifndef __ARM11__ // These stay 0 if nothing was uploaded.
		if(g_shared.failures == 0) TRY(dumpRam(&g_shared.ram[4]));
#endif
	}

	info->step = 5;
	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_MBOX_IO_BLOCK_SIZE, AR6K_BLOCK_SIZE));
#ifndef __ARM11__
	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_MBOX_YIELD_LIMIT, 0x63));
#endif

	info->step = 6;
	const u32 cmd = BMI_DONE;
	TRY(bmiCmd(&cmd, 1, NULL, 0));

	coBlock(false);
	info->step = 7;
	const u32 start = getMs();
	while(1)
	{
		u32 ready;
		TRY(AR6K_diagRead32(AR6K_HOST_INTEREST + HI_BOARD_DATA_INITED, &ready));
		if(ready != 0) break;
		if(getMs() - start > 3000) return AR6K_ERR_TIMEOUT;

		TIMER_sleepMs(1);
	}

	info->step = 8;
	TRY(AR6K_diagRead32(AR6K_HOST_INTEREST + HI_BOARD_DATA, &info->boardData));
	TRY(AR6K_diagRead32(info->boardData + BOARD_VERSION, &info->boardVersion));
	return (info->boardVersion>>24 == 0x60 ? 0 : AR6K_ERR_BOARD);
}

u32 AR6K_restartFirmware(Ar6kBootInfo *const info)
{
	const FwFile *const fw = getFirmware();
#ifdef __ARM11__
	if(fw == NULL)
	{
		*info = (Ar6kBootInfo){0};
		return AR6K_ERR_FW_FILE;
	}
#else
	// The 3DS side leaves its firmware in the RAM and AR6K_sdioInit() doesn't damage it. So only upload ours if that one
	// doesn't start. Later we don't know what happened to the chip.
	// The same in DS and DSi mode. In DS mode AR6K_powerOn() first takes the chip back from the radio of the DS, which
	// doesn't touch the RAM either (test 18). Not tested on a console in DS mode yet.
	static bool first = true;
	if(first || fw == NULL)
	{
		first = false;
		const u32 res = restart(info, NULL);
		if(res == 0 || fw == NULL) return res;

		coBlock(true);
	}
#endif
	return restart(info, fw);
}
