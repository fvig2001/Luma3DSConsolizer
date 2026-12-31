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

// Register layout and init order are based on DSiWifi by Max Thomas (MIT)
// and the WiFi/SDIO stubs in libn3ds by profi200 (GPLv3).

#include "types.h"
#include "wifi/ar6k_sdio.h"
#include "platform.h"
#include "drivers/tmio.h"


#define DEFAULT_CLOCK  (25000000u)

#define CMD0_GO_IDLE_STATE       (CMD_RESP_NONE | 0u)
#define CMD3_SEND_RELATIVE_ADDR  (CMD_RESP_R6   | 3u)
#define CMD5_IO_SEND_OP_COND     (CMD_RESP_R4   | 5u)
#define CMD7_SELECT_CARD         (CMD_RESP_R1b  | 7u)
#define CMD52_IO_RW_DIRECT       (CMD_RESP_R5   | 52u)
#define CMD53_IO_READ_EXTENDED   (CMD_SEC_SDIO | CMD_DATA_R | CMD_DATA_EN | CMD_RESP_R5 | 53u)

// CMD5.
#define OCR_READY     (1u<<31)
#define OCR_3_2_3_3V  (1u<<20)

// CMD52/53.
#define ARG_WRITE     (1u<<31)
#define ARG_FUNC(f)   ((u32)(f)<<28)
#define ARG_INC_ADDR  (1u<<26)
#define ARG_ADDR(a)   (((a) & 0x1FFFFu)<<9)
// Error, invalid function, out of range. Bits 14-15 are about the previous command so ignore them.
#define R5_ERRORS     (1u<<11 | 1u<<9 | 1u<<8)

// Function 0 registers (CCCR).
#define CCCR_REVISION       (0x00u)
#define CCCR_IO_ENABLE      (0x02u)
#define CCCR_IO_READY       (0x03u)
#define CCCR_INT_ENABLE     (0x04u)
#define CCCR_BUS_CONTROL    (0x07u)
#define CCCR_FUNC0_BLKSIZE  (0x10u)
#define CCCR_POWER_CONTROL  (0x12u)
#define CCCR_FUNC1_BLKSIZE  (0x110u)

#define BUS_CONTROL_CD_DISABLE  (1u<<7) // Disconnect the DAT3 pull-up.
#define BUS_CONTROL_4BIT        (2u)

// Function 1 registers.
#define REG_WINDOW_DATA       (0x474u)
#define REG_WINDOW_WRITE_ADDR (0x478u)
#define REG_WINDOW_READ_ADDR  (0x47Cu)


static TmioPort g_port = {0};



#ifdef __ARM11__
#define REG_WIFI_POWER   (*(vu8*)(g_ioBase + 0x40180u))
#define REG_WIFI_IFACE   (*(vu16*)(g_ioBase + 0x47014u)) // 0: Atheros chip, 1: DS WiFi.
#define REG_WIFI_NRST    (*(vu16*)(g_ioBase + 0x47028u)) // 0: The Atheros chip is held in reset.
#define INIT_CLOCK       (400000u)

// State before the first AR6K_powerOn().
static bool g_poweredOn = false;
static u8 g_oldPower = 0;
static u16 g_oldIface = 0;

u32 AR6K_powerOn(void)
{
	if(!g_poweredOn)
	{
		g_oldPower  = REG_WIFI_POWER;
		g_oldIface  = REG_WIFI_IFACE & 1u;
		g_poweredOn = true;
	}
	REG_WIFI_POWER = 1;
	REG_WIFI_IFACE &= ~1u;

	// Always go through a reset to get a known state. This erases the firmware, so AR6K_restartFirmware() uploads it.
	REG_WIFI_NRST &= ~1u;
	TIMER_sleepMs(10);
	REG_WIFI_NRST |= 1u;
	TIMER_sleepMs(10); // Needs at least ~2 ms.

	TMIO_init();

	return 0;
}

void AR6K_powerOff(void)
{
	if(!g_poweredOn) return;
	g_poweredOn = false;
	TMIO_deinit();

	REG_WIFI_NRST &= ~1u;
	REG_WIFI_IFACE = (REG_WIFI_IFACE & ~1u) | g_oldIface;
	REG_WIFI_POWER = g_oldPower;
}
#else
#define REG_GPIO_WIFI  (*(vu16*)0x04004C04)
#define GPIO_WIFI_DS   (1u<<8) // Selects DS WiFi.

// The host makes sure that the chip is not held in reset. A full reset would erase the firmware, which the 3DS side
// uploads before it starts DS mode.
u32 AR6K_powerOn(void)
{
	if((REG_GPIO_WIFI & GPIO_WIFI_DS) != 0)
	{
		REG_GPIO_WIFI &= ~GPIO_WIFI_DS;
		TIMER_sleepMs(10);
	}
	if(!TMIO_present()) return AR6K_ERR_NO_ACCESS;
	TMIO_init();

	return 0;
}

void AR6K_powerOff(void)
{
	if(TMIO_present()) TMIO_deinit();
}
#endif

static u32 selectCard(TmioPort *const port)
{
	u32 res = TMIO_sendCommand(port, CMD0_GO_IDLE_STATE, 0);
	if(res != 0) return res;

	u32 ocr;
	u32 tries = 200;
	while(1)
	{
		res = TMIO_sendCommand(port, CMD5_IO_SEND_OP_COND, OCR_3_2_3_3V);
		if(res != 0) return res;

		ocr = port->resp[0];
		if(ocr & OCR_READY) break;
		if(--tries == 0) return AR6K_ERR_TIMEOUT;

		TIMER_sleepMs(5);
	}
	if((ocr & OCR_3_2_3_3V) == 0) return AR6K_ERR_VOLTAGE;
#ifdef __ARM11__
	TMIO_setClock(port, INIT_CLOCK);
#endif

	res = TMIO_sendCommand(port, CMD3_SEND_RELATIVE_ADDR, 0);
	if(res != 0) return res;

	return TMIO_sendCommand(port, CMD7_SELECT_CARD, port->resp[0] & 0xFFFF0000u);
}

#ifdef __ARM11__
u32 AR6K_sdioInit(void)
{
	TmioPort *const port = &g_port;
	TMIO_initPort(port, 0);
	TMIO_setBuffer(port, NULL, 0);
	TMIO_powerupSequence(port);

	const u32 res = selectCard(port);
	if(res != 0) return res;
	TMIO_setClock(port, DEFAULT_CLOCK);

	return 0;
}
#else
u32 AR6K_sdioInit(void)
{
	TmioPort *const port = &g_port;
	TMIO_initPort(port, 0);
	TMIO_setBuffer(port, NULL, 0);
	TMIO_setBusWidth(port, 4); // Like dsiwifi. Commands only use one line.
	TMIO_powerupSequence(port);

	// The 3DS side leaves the chip selected. It doesn't accept the commands for selecting it in this state.
	u8 revision;
	if(AR6K_read8(0, CCCR_REVISION, &revision) != 0)
	{
		TMIO_setClock(port, 400000);
		TMIO_setBusWidth(port, 1);
		const u32 res = selectCard(port);
		if(res != 0) return res;
	}
	TMIO_setClock(port, DEFAULT_CLOCK);

	// Turn function 1 off and on again. The 3DS side leaves it in a state in which the first access makes the chip
	// silent until the next start of the console's DS mode. dsiwifi does the same and warns that a delay between
	// both writes erases the firmware. Measured in test 18: No wrong bits after 15 us (this code), a few after 53 us (two
	// normal writes) and everything is gone after 2 ms.
	// Everything until the firmware runs again happens in one go. See AR6K_restartFirmware().
	coBlock(true);
	const u32 off = ARG_WRITE | ARG_FUNC(0) | ARG_ADDR(CCCR_IO_ENABLE);
	TMIO_setBuffer(port, NULL, 0);
	u32 res = TMIO_sendCommandTwice(port, CMD52_IO_RW_DIRECT, off, off | 1u<<1);
	if(res != 0) return res;
	if((port->resp[0] & R5_ERRORS) != 0) return AR6K_ERR_R5;
	TIMER_sleepMs(7);

	// We poll.
	res = AR6K_write8(0, CCCR_INT_ENABLE, 0);
	return (res != 0 ? res : AR6K_write8(0, CCCR_POWER_CONTROL, 2));
}
#endif

static u32 setBlockSize(const u32 reg)
{
	const u32 res = AR6K_write8(0, reg, AR6K_BLOCK_SIZE & 0xFFu);
	return (res != 0 ? res : AR6K_write8(0, reg + 1, AR6K_BLOCK_SIZE>>8));
}

u32 AR6K_sdioSetupBus(void)
{
	u8 busControl;
	u32 res = AR6K_read8(0, CCCR_BUS_CONTROL, &busControl);
	if(res != 0) return res;

	res = AR6K_write8(0, CCCR_BUS_CONTROL, busControl | BUS_CONTROL_CD_DISABLE | BUS_CONTROL_4BIT);
	if(res != 0) return res;
	TMIO_setBusWidth(&g_port, 4);

	res = setBlockSize(CCCR_FUNC0_BLKSIZE);
	return (res != 0 ? res : setBlockSize(CCCR_FUNC1_BLKSIZE));
}

u32 AR6K_sdioEnableFunc1(void)
{
	u32 res = AR6K_write8(0, CCCR_IO_ENABLE, 1u<<1);
	if(res != 0) return res;

	for(u32 tries = 100; tries > 0; tries--)
	{
		u8 ready;
		res = AR6K_read8(0, CCCR_IO_READY, &ready);
		if(res != 0) return res;
		if(ready & 1u<<1) return 0;

		TIMER_sleepMs(1);
	}

	return AR6K_ERR_TIMEOUT;
}

u32 AR6K_read8(const u8 func, const u32 addr, u8 *const out)
{
	TMIO_setBuffer(&g_port, NULL, 0);
	const u32 res = TMIO_sendCommand(&g_port, CMD52_IO_RW_DIRECT, ARG_FUNC(func) | ARG_ADDR(addr));
	if(res != 0) return res;

	const u32 resp = g_port.resp[0];
	*out = resp & 0xFFu;

	return (resp & R5_ERRORS ? AR6K_ERR_R5 : 0);
}

u32 AR6K_write8(const u8 func, const u32 addr, const u8 val)
{
	TMIO_setBuffer(&g_port, NULL, 0);
	const u32 res = TMIO_sendCommand(&g_port, CMD52_IO_RW_DIRECT, ARG_WRITE | ARG_FUNC(func) | ARG_ADDR(addr) | val);
	if(res != 0) return res;

	return (g_port.resp[0] & R5_ERRORS ? AR6K_ERR_R5 : 0);
}

u32 AR6K_readBlock(const u8 func, const u32 addr, void *const buf)
{
	TMIO_setBlockLen(&g_port, AR6K_BLOCK_SIZE);
	TMIO_setBuffer(&g_port, buf, 1);
	const u32 res = TMIO_sendCommand(&g_port, CMD53_IO_READ_EXTENDED,
	                                 ARG_FUNC(func) | ARG_INC_ADDR | ARG_ADDR(addr) | AR6K_BLOCK_SIZE);
	if(res != 0) return res;

	return (g_port.resp[0] & R5_ERRORS ? AR6K_ERR_R5 : 0);
}

u32 AR6K_readReg32(const u32 addr, u32 *const out)
{
	u32 val = 0;
	for(u32 i = 0; i < 4; i++)
	{
		u8 tmp;
		const u32 res = AR6K_read8(1, addr + i, &tmp);
		if(res != 0) return res;
		val |= (u32)tmp<<(8 * i);
	}
	*out = val;

	return 0;
}

// The access is triggered by writing the least significant byte so it must be last.
static u32 setWindowAddr(const u32 reg, const u32 addr)
{
	for(u32 i = 4; i-- > 0;)
	{
		const u32 res = AR6K_write8(1, reg + i, addr>>(8 * i));
		if(res != 0) return res;
	}

	return 0;
}

u32 AR6K_diagRead32(const u32 addr, u32 *const out)
{
	const u32 res = setWindowAddr(REG_WINDOW_READ_ADDR, addr);
	return (res != 0 ? res : AR6K_readReg32(REG_WINDOW_DATA, out));
}

u32 AR6K_diagWrite32(const u32 addr, const u32 val)
{
	for(u32 i = 0; i < 4; i++)
	{
		const u32 res = AR6K_write8(1, REG_WINDOW_DATA + i, val>>(8 * i));
		if(res != 0) return res;
	}

	return setWindowAddr(REG_WINDOW_WRITE_ADDR, addr);
}
