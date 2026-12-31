/*
 *   This file is part of libn3ds
 *   Copyright (C) 2024 profi200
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

// Based on tmio.c of libn3ds. AgbBg isn't allowed to use the interrupts of this controller so this one polls.
// Only supports controller 2 (WiFi) and reading single blocks.

#include "types.h"
#include "drivers/tmio.h"
#include "platform.h"

// The controller has its own timeouts. This is only for when it doesn't respond at all.
#define TIMEOUT_MS  (1500u)



bool TMIO_present(void)
{
	return true;
}

void TMIO_init(void)
{
	Tmio *const regs = getTmioRegs(0);

	// Setup 32 bit FIFO.
	regs->sd_fifo32_cnt   = FIFO32_CLEAR | FIFO32_EN;
	regs->sd_blocklen32   = 512;
	regs->sd_blockcount32 = 1;
	regs->dma_ext_mode    = DMA_EXT_DMA_MODE;

	regs->soft_rst = SOFT_RST_RST;
	regs->soft_rst = SOFT_RST_NORST;

	regs->sd_portsel         = PORTSEL_P0;
	regs->sd_blockcount      = 1;
	regs->sd_status_mask     = STATUS_MASK_ALL; // No interrupts.
	regs->sd_clk_ctrl        = SD_CLK_DEFAULT;
	regs->sd_blocklen        = 512;
	regs->sd_option          = OPTION_BUS_WIDTH1 | OPTION_UNK14 | OPTION_DEFAULT_TIMINGS;
	regs->ext_cdet_mask      = EXT_CDET_MASK_ALL;
	regs->ext_cdet_dat3_mask = EXT_CDET_DAT3_MASK_ALL;

	// Disable SDIO interrupts.
	regs->sdio_mode        = 0;
	regs->sdio_status_mask = SDIO_STATUS_MASK_ALL;
	regs->ext_sdio_irq     = EXT_SDIO_IRQ_MASK_ALL;
}

void TMIO_deinit(void)
{
	Tmio *const regs = getTmioRegs(0);
	regs->sd_fifo32_cnt    = 0;
	regs->sd_status_mask   = STATUS_MASK_ALL;
	regs->sdio_status_mask = SDIO_STATUS_MASK_ALL;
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
	regs->sd_portsel    = port->portNum % 2u;
	regs->sd_clk_ctrl   = port->sd_clk_ctrl;
	regs->sd_blocklen   = port->sd_blocklen;
	regs->sd_option     = port->sd_option;
	regs->sd_blocklen32 = port->sd_blocklen;
}

void TMIO_powerupSequence(TmioPort *const port)
{
	port->sd_clk_ctrl = SD_CLK_EN | SD_CLK_DEFAULT;
	setPort(getTmioRegs(0), port);
	TIMER_sleepUs(300); // At least 74 clocks at ~262 kHz.
}

// Status bits stay set until they are acknowledged so we can't miss anything.
static u32 waitStatus(const Tmio *const regs, const u32 bit)
{
	const u32 start = getMs();
	while(1)
	{
		const u32 status = regs->sd_status;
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
		const u32 err = regs->sd_status & STATUS_MASK_ERR;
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
	regs->sd_status = STATUS_CMD_BUSY;

	setPort(regs, port);
	regs->sd_blockcount = port->blocks;
	regs->sd_stop       = STOP_AUTO_STOP;
	regs->sd_arg        = arg;
	regs->sd_fifo32_cnt = FIFO32_CLEAR | FIFO32_EN;
	regs->sd_cmd        = cmd; // Start.

	// Response and data end are also set on errors.
	u32 err = waitStatus(regs, STATUS_RESP_END);
	port->resp[0] = regs->sd_resp[0];
	if(err == 0 && (cmd & CMD_DATA_EN) != 0)
	{
		err = readBlock(regs, (u32*)port->buf, port->sd_blocklen);
		if(err == 0) err = waitStatus(regs, STATUS_DATA_END);
	}

	if(err != 0)
	{
		g_shared.badCmd    = cmd & 63u;
		g_shared.badStatus = regs->sd_status;
	}

	return err;
}
