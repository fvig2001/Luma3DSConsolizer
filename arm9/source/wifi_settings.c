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

#include "wifi_settings.h"
#include "fs.h"
#include "memory.h"

// Written by Rosalina when input redirection gets started: The address of the console, 4 bytes. In the folder of Luma.
#define IP_FILE_PATH     "input_redirection_ip.bin"
// In front of the address that the program asks the router for, see remote_input/include/wifi/net.h
#define IP_MAGIC         "DSRWANTEDIP4"

#define REG_CFG11_SPI    (*(vu16 *)0x101401C0)
#define SPI1_NEW_IF      (1u << 0)

#define REG_NSPI_CNT     (*(vu32 *)0x10160800)
#define REG_NSPI_CS      (*(vu8  *)0x10160804)
#define REG_NSPI_BLKLEN  (*(vu32 *)0x10160808)
#define REG_NSPI_FIFO    (*(vu32 *)0x1016080C)
#define REG_NSPI_STAT    (*(vu8  *)0x10160810)
#define NSPI_4MHZ        (3u)
#define NSPI_CS_1        (1u << 6)
#define NSPI_SEND        (1u << 13)
#define NSPI_ENABLE      (1u << 15)
#define NSPI_FIFO_BUSY   (1u << 0)
#define NSPI_FLASH       (NSPI_ENABLE | NSPI_CS_1 | NSPI_4MHZ)

#define FLASH_READ       (3u)
#define SLOT_SIZE        (0x200u)
#define WAIT_LOOPS       (1000000u) // Much more than a block needs. Never hang here.

static bool waitTransfer(void)
{
    for(u32 i = 0; i < WAIT_LOOPS; i++)
        if(!(REG_NSPI_CNT & NSPI_ENABLE)) return true;
    return false;
}

static bool waitFifo(void)
{
    for(u32 i = 0; i < WAIT_LOOPS; i++)
        if(!(REG_NSPI_STAT & NSPI_FIFO_BUSY)) return true;
    return false;
}

// size: Multiple of 4.
static bool readFlash(u32 addr, u32 *out, u32 size)
{
    if(!waitTransfer()) return false;

    REG_NSPI_BLKLEN = 4;
    REG_NSPI_CNT = NSPI_FLASH | NSPI_SEND;
    bool ok = waitFifo();
    REG_NSPI_FIFO = FLASH_READ | (addr >> 16 & 0xFF) << 8 | (addr >> 8 & 0xFF) << 16 | (addr & 0xFF) << 24;
    ok = ok && waitTransfer();

    if(ok)
    {
        REG_NSPI_BLKLEN = size;
        REG_NSPI_CNT = NSPI_FLASH;
        for(u32 i = 0; i < size && ok; i += 4)
        {
            if((i & 31) == 0) ok = waitFifo();
            if(ok) *out++ = REG_NSPI_FIFO;
        }
        ok = ok && waitTransfer();
    }
    REG_NSPI_CS = 0;

    return ok;
}

static u16 crc16(const u8 *data, u32 size)
{
    u32 crc = 0;
    while(size-- > 0)
    {
        crc ^= *data++;
        for(u32 i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xA001 : 0);
    }
    return (u16)crc;
}

static u16 get16(const u8 *data)
{
    return (u16)(data[0] | data[1] << 8);
}

// Same as loadNetworks() in remote_input/source/arm7/host.c: 3 slots with the name and the finished WPA2 key.
u32 readWifiNetworks(DsrNetwork networks[DSR_MAX_NETWORKS])
{
    __attribute__((aligned(4))) u8 slot[SLOT_SIZE];
    u32 num = 0;
    memset(networks, 0, DSR_MAX_NETWORKS * sizeof(DsrNetwork));

    u16 oldInterface = REG_CFG11_SPI;
    REG_CFG11_SPI = oldInterface | SPI1_NEW_IF;

    if(readFlash(0x20, (u32 *)slot, 4))
    {
        u32 settings = get16(slot) * 8;
        for(u32 i = 0; i < DSR_MAX_NETWORKS && settings >= 0x400 + DSR_MAX_NETWORKS * SLOT_SIZE; i++)
        {
            if(!readFlash(settings - 0x400 - (DSR_MAX_NETWORKS - i) * SLOT_SIZE, (u32 *)slot, SLOT_SIZE)) break;

            u32 ssidSize = get16(slot + 0xE8);
            if(slot[0xE7] == 0xFF || ssidSize == 0 || ssidSize > 32 || (slot[0x181] != 5 && slot[0x181] != 7) ||
               crc16(slot, 0xFE) != get16(slot + 0xFE) || crc16(slot + 0x100, 0xFE) != get16(slot + 0x1FE)) continue;

            memcpy(networks[num].ssid, slot + 0x40, 32);
            memcpy(networks[num].pmk, slot + 0x100, 32);
            networks[num++].ssidSize = ssidSize;
        }
    }

    REG_CFG11_SPI = oldInterface;
    memset(slot, 0, sizeof(slot));
    return num;
}

void setWantedIp(u8 *program, u32 size)
{
    u8 ip[4];
    if(fileRead(ip, IP_FILE_PATH, sizeof(ip)) != sizeof(ip)) return;

    u8 *pos = memsearch(program, IP_MAGIC, size, sizeof(IP_MAGIC) - 1);
    if(pos != NULL) memcpy(pos + sizeof(IP_MAGIC) - 1, ip, sizeof(ip));
}
