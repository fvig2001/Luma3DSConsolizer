// SPDX-License-Identifier: GPL-3.0-or-later
// Based on tmio.c of libn3ds. Polls because the interrupts belong to the game.
// Only supports the WiFi controller of the DSi and reading single blocks.

#include "types.h"
#include "drivers/tmio.h"
#include "platform.h"

// The controller has its own timeouts. This is only for when it doesn't respond at all.
#define TIMEOUT_MS  (2500u)

// 32 bit registers made of two 16 bit ones are written like calico does it.
static void write32(vu32 *const reg, const u32 val)
{
	((vu16*)reg)[0] = val;
	((vu16*)reg)[1] = val>>16;
}

bool TMIO_present(void)
{
	// Bit 8-9: Number of ports. Everything reads as 0 if we have no access.
	return (getTmioRegs(0)->sd_portsel>>8 & 3u) != 0;
}

static void setBits(vu16 *const reg, const u16 clear, const u16 set)
{
	*reg = (*reg & ~clear) | set;
}

// Same steps and values as dsiwifi. The chip stopped answering with the ones of libn3ds in DS mode.
void TMIO_init(void)
{
	Tmio *const regs = getTmioRegs(0);

	// 32 bit FIFO.
	regs->sd_fifo32_cnt   = FIFO32_CLEAR | FIFO32_EN;
	regs->dma_ext_mode    = DMA_EXT_DMA_MODE;
	regs->sd_blocklen32   = 128;
	regs->sd_blockcount32 = 1;

	setBits(&regs->soft_rst, 3, 0);
	setBits(&regs->soft_rst, 0, 3);

	// No interrupts.
	write32(&regs->sd_status_mask, STATUS_MASK_ALL);
	setBits(&regs->ext_cdet_mask, 0, 0xDB);
	setBits(&regs->ext_cdet_dat3_mask, 0, 0xDB);

	setBits(&regs->sd_portsel, 3, 0);
	regs->sd_clk_ctrl = SD_CLK_DEFAULT;
	regs->sd_option   = OPTION_BUS_WIDTH1 | OPTION_UNK14 | OPTION_DEFAULT_TIMINGS;
	regs->sd_blocklen = 128;
	regs->sd_stop     = STOP_AUTO_STOP;
}

void TMIO_deinit(void)
{
	Tmio *const regs = getTmioRegs(0);
	regs->sd_fifo32_cnt    = 0;
	write32(&regs->sd_status_mask, STATUS_MASK_ALL);
}

void TMIO_initPort(TmioPort *const port, const u8 portNum)
{
	port->portNum     = portNum;
	port->sd_clk_ctrl = SD_CLK_DEFAULT;
	port->sd_blocklen = 512;
	port->sd_option   = OPTION_BUS_WIDTH1 | OPTION_UNK14 | OPTION_DEFAULT_TIMINGS;
}

static void setPort(Tmio *const regs, const TmioPort *const port)
{
	// The clock must be off while its divider changes.
	if(regs->sd_clk_ctrl != port->sd_clk_ctrl)
	{
		setBits(&regs->sd_clk_ctrl, SD_CLK_EN, 0);
		setBits(&regs->sd_clk_ctrl, 0x2FF, port->sd_clk_ctrl & 0x2FF);
		setBits(&regs->sd_clk_ctrl, 0, port->sd_clk_ctrl & SD_CLK_EN);
	}
	if(((regs->sd_option ^ port->sd_option) & OPTION_BUS_WIDTH1) != 0)
		setBits(&regs->sd_option, OPTION_BUS_WIDTH1, port->sd_option & OPTION_BUS_WIDTH1);

	regs->sd_blocklen   = port->sd_blocklen;
	regs->sd_blocklen32 = port->sd_blocklen;
}

void TMIO_powerupSequence(TmioPort *const port)
{
	TMIO_setClock(port, 25000000);
	setPort(getTmioRegs(0), port);
	TIMER_sleepUs(300); // At least 74 clocks at ~262 kHz.
}

// Status bits stay set until they are acknowledged so we can't miss anything, even if the game runs in between.
static u32 getStatus(const Tmio *const regs)
{
	const vu16 *const reg = (const vu16*)&regs->sd_status;
	const u32 low = reg[0];
	return low | (u32)reg[1]<<16;
}

static u32 waitStatus(const Tmio *const regs, const u32 bit)
{
	const u32 start = getMs();
	while(1)
	{
		const u32 status = getStatus(regs);
		if(status & bit) return status & STATUS_MASK_ERR;
		if(getMs() - start > TIMEOUT_MS) return STATUS_ERR_CMD_TIMEOUT;
		coPoll();
	}
}

static u32 readBlock(Tmio *const regs, u32 *buf, const u32 size)
{
	const u32 start = getMs();
	while((regs->sd_fifo32_cnt & FIFO32_FULL) == 0)
	{
		const u32 err = getStatus(regs) & STATUS_MASK_ERR;
		if(err != 0) return err;
		if(getMs() - start > TIMEOUT_MS) return STATUS_ERR_DATA_TIMEOUT;
		coPoll();
	}

	vu32 *const fifo = getTmioFifo(regs);
	for(u32 i = 0; i < size / 4; i++) buf[i] = *fifo;

	return 0;
}

u32 TMIO_sendCommand(TmioPort *const port, const u16 cmd, const u32 arg)
{
	coPoll();

	Tmio *const regs = getTmioRegs(0);

	// Acknowledge everything from the last command.
	write32(&regs->sd_status, 0);

	setPort(regs, port);
	write32(&regs->sd_arg, arg);
	regs->sd_blockcount = port->blocks;
	if((cmd & CMD_DATA_EN) != 0) regs->sd_fifo32_cnt = FIFO32_CLEAR | FIFO32_EN;
	regs->sd_cmd        = cmd; // Start.

	// Response and data end are also set on errors.
	u32 err = waitStatus(regs, STATUS_RESP_END);
	port->resp[0] = regs->sd_resp[0];
	if(err == 0 && (cmd & CMD_DATA_EN) != 0)
	{
		err = readBlock(regs, (u32*)port->buf, port->sd_blocklen);
		if(err == 0) err = waitStatus(regs, STATUS_DATA_END);
	}

	if(g_shared.failures == 0)
	{
		// Single bytes are part of the argument and response. Hide the ones of the mailbox because of the network name and keys.
		const bool hide = (cmd & 63u) == 52 && (arg>>28 & 7u) == 1 && (arg>>9 & 0x1FFFFu) < 0x400;
		const u32 mask  = (hide ? ~0xFFu : ~0u);
		const u32 pos = g_shared.traceCount++ % DSR_TRACE_SIZE;
		g_shared.trace[pos].cmd    = cmd;
		g_shared.trace[pos].arg    = arg & mask;
		g_shared.trace[pos].resp   = port->resp[0] & mask;
		g_shared.trace[pos].status = getStatus(regs);
	}
	if(err != 0)
	{
		g_shared.badCmd    = cmd & 63u;
		g_shared.badStatus = getStatus(regs);
	}

	return err;
}

// Not waitStatus() because it may give the time to the game. The controller has its own timeout, which also ends this.
static u32 waitResponse(const Tmio *const regs)
{
	for(u32 tries = 0x100000; tries > 0; tries--)
	{
		const u32 status = getStatus(regs);
		if((status & (STATUS_RESP_END | STATUS_MASK_ERR)) != 0) return status & STATUS_MASK_ERR;
	}

	return STATUS_ERR_CMD_TIMEOUT;
}

u32 TMIO_sendCommandTwice(TmioPort *const port, const u16 cmd, const u32 arg1, const u32 arg2)
{
	coPoll();

	Tmio *const regs = getTmioRegs(0);
	vu16 *const status = (vu16*)&regs->sd_status;
	vu16 *const argLow = (vu16*)&regs->sd_arg;

	write32(&regs->sd_status, 0);
	setPort(regs, port);
	write32(&regs->sd_arg, arg1);
	regs->sd_blockcount = 0;
	regs->sd_cmd        = cmd;
	const u32 err1 = waitResponse(regs);

	// The controller ignores commands while it's busy.
	for(u32 tries = 0x1000; (status[1] & STATUS_CMD_BUSY>>16) != 0 && tries > 0; tries--);
	write32(&regs->sd_status, 0);
	argLow[0] = arg2;
	regs->sd_cmd = cmd;
	const u32 err2 = waitResponse(regs);
	port->resp[0] = regs->sd_resp[0];

	const u32 err = (err1 != 0 ? err1 : err2);
	if(err != 0)
	{
		g_shared.badCmd    = cmd & 63u;
		g_shared.badStatus = getStatus(regs);
	}

	return err;
}
