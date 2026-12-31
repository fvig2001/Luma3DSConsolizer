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

#include "agb_remote_input.h"
#include "fs.h"
#include "memory.h"
#include "strings.h"
#include "fmt.h"
#include "wifi_firmware.h"
#include "wifi_settings.h"
#include "../../remote_input/include/remote_input_arm11.h"
#include "agb_remote_input_bin.h"
#include "agb_wifi_bin.h"

// See agb_remote_input/ for the code that this adds to AgbBg, and remote_input/ for the Wi-Fi code that it calls.

#define PAYLOAD_MAGIC    0x52424741 // "AGBR"
#define FAST_MEM_ADDR    0x100000 // AgbBg copies some of its code here on start.

#define REG_PRNG         (*(vu32 *)0x10011000)

typedef struct
{
    u32 magic;
    u32 loadAddr;     // In FCRAM. Copies itself from there to AXIWRAM on start.
    u32 runAddr;
    u32 runEnd;       // Before we change it: The end of the memory we can use.
    u32 dataBlock;    // Runtime address.
    u32 inputHook;    // Same.
    u32 initHook;     // Same but must be called at the load address.
    u32 presentHook;  // Runtime address.
    u32 initOriginal; // Filled in by us. Same for everything below.
    u32 presentOriginal;
    u32 padState;
    u32 state;
    u32 events;
    u32 noticeState;
} PayloadHeader;

// Keep in sync with agb_remote_input/include/data_block.h
typedef struct
{
    u32 random[16];
    u8 wifiCode[];
} DataBlock;

// In FCRAM, behind what wifi_firmware.c uses.
#ifndef WIFI_CODE_ADDR
#define WIFI_CODE_ADDR   ((u8 *)0x22000000)
#endif
#define MAX_FIRMWARE_SIZE 0x8000u

// The Wi-Fi code, the networks of the console and the firmware of the Wi-Fi chip. Returns the size, a multiple of 32.
// Networks or firmware may be missing. The code in AgbBg shows a message then.
static u32 makeWifiCode(void)
{
    u8 *code = WIFI_CODE_ADDR;
    memcpy(code, agb_wifi_bin, agb_wifi_bin_size);
    RiHeader *header = (RiHeader *)code;
    if(header->magic != RI_MAGIC || header->version != RI_VERSION || header->dataOffset < agb_wifi_bin_size) return 0;

    memset(code + agb_wifi_bin_size, 0, header->dataOffset - agb_wifi_bin_size);
    setWantedIp(code, agb_wifi_bin_size);

    RiData *data = (RiData *)(code + header->dataOffset);
    readWifiNetworks(data->networks);
    data->firmwareSize = readWifiFirmware(data->firmware, MAX_FIRMWARE_SIZE);

    u32 size = header->dataOffset + sizeof(RiData) + data->firmwareSize;
    memset(code + size, 0, 32);
    size = (size + 31) & ~31;
    header->size = size;
    return size;
}

// Parameters in the startup code for copying a part of the code to AXIWRAM and clearing the memory behind it.
typedef struct
{
    u32 src;
    u32 size;
    u32 bssAddr;
    u32 bssSize;
} FastMemParams;

static const FastMemParams *findFastMemParams(const u8 *code, u32 codeSize, u32 baseAddr)
{
    for(u32 i = 0; i < 0x400; i += 4)
    {
        const FastMemParams *params = (const FastMemParams *)(code + i);
        u32 offset = params->src - baseAddr;
        if(offset < codeSize && params->size != 0 && params->size <= codeSize - offset &&
           params->bssAddr == FAST_MEM_ADDR + params->size) return params;
    }

    return NULL;
}

static bool isInBlRange(u32 from, u32 to)
{
    s32 distance = (s32)((to & ~1) - (from + 4));
    return distance >= -0x400000 && distance < 0x400000;
}

static void writeThumbBl(u16 *dst, u32 from, u32 to)
{
    u32 distance = (to & ~1) - (from + 4);
    dst[0] = 0xF000 | ((distance >> 12) & 0x7FF);
    dst[1] = 0xF800 | ((distance >> 1) & 0x7FF);
}

static u32 readThumbBl(const u16 *src, u32 from)
{
    s32 distance = (s32)((((u32)src[0] & 0x7FF) << 21) | (((u32)src[1] & 0x7FF) << 10)) >> 9;
    return from + 4 + distance;
}

u32 addAgbRemoteInput(Cxi *cxi, u8 *code, u32 codeSize, u32 maxSize)
{
    const PayloadHeader *header = (const PayloadHeader *)agb_remote_input_bin;
    SystemControlInfo *info = &cxi->exHeader.systemControlInfo;
    u32 baseAddr = info->textCodeSet.address;
    u32 payloadOffset = header->loadAddr - baseAddr;
    u32 dataBlockOffset = payloadOffset + header->dataBlock - header->runAddr;
    u32 wifiSize = makeWifiCode();
    u32 maxWifiSize = header->runEnd - header->dataBlock - sizeof(DataBlock);
    if(wifiSize == 0 || wifiSize > maxWifiSize) return 0;
    u32 newCodeSize = (dataBlockOffset + sizeof(DataBlock) + wifiSize + 0x1FF) & ~0x1FF;

    if(header->magic != PAYLOAD_MAGIC || payloadOffset < codeSize + info->bssSize ||
       newCodeSize > maxSize - (u32)(code - (u8 *)cxi)) return 0;

    const FastMemParams *fastMem = findFastMemParams(code, codeSize, baseAddr);
    if(fastMem == NULL || header->runAddr < fastMem->bssAddr + fastMem->bssSize) return 0;

    // Function that overrides the GBA buttons once per frame. Just before it removes opposite directions:
    // movs r0, #0x40; ands r0, r4; movs r1, #0x20; ands r1, r4; lsls r0, r0, #1; lsrs r1, r1, #1
    static const u8 inputPattern[] = {0x40, 0x20, 0x20, 0x40, 0x20, 0x21, 0x21, 0x40, 0x40, 0x00, 0x49, 0x08};
    u8 *inputOff = memsearch(code, inputPattern, codeSize, sizeof(inputPattern));
    if(inputOff == NULL) return 0;

    // It runs in AXIWRAM
    u32 inputOffset = (u32)(inputOff - code) - (fastMem->src - baseAddr);
    if(inputOffset >= fastMem->size) return 0;
    u32 inputAddr = FAST_MEM_ADDR + inputOffset;

    // Called once per frame and screen to set the framebuffer. Arguments for it and then the call:
    // str r2, [sp]; str r0, [sp, #4]; ldr r2, [sp, #16]; mov r3, lr; mov r0, r5; str r1, [sp, #8]; bl (this one)
    static const u8 presentPattern[] = {0x00, 0x92, 0x01, 0x90, 0x04, 0x9A, 0x73, 0x46, 0x28, 0x46, 0x02, 0x91};
    u8 *presentOff = memsearch(code, presentPattern, codeSize, sizeof(presentPattern));
    if(presentOff == NULL) return 0;

    presentOff += sizeof(presentPattern);
    u32 presentOffset = (u32)(presentOff - code) - (fastMem->src - baseAddr);
    if(presentOffset >= fastMem->size) return 0;
    u32 presentAddr = FAST_MEM_ADDR + presentOffset;

    // Startup code after the copy to AXIWRAM. The GBA is not running yet:
    // ldr r0, =0x08000D70; bl (this one); ldr r0, [r4]
    static const u8 initPattern[] = {0x24, 0x48, 0x00, 0xF0, 0x21, 0xF9, 0x20, 0x68};
    u8 *initOff = memsearch(code, initPattern, 0x400, sizeof(initPattern));
    if(initOff == NULL) return 0;

    initOff += 2;
    u32 initAddr = baseAddr + (u32)(initOff - code);
    u32 initHook = header->initHook - header->runAddr + header->loadAddr;

    // Variables. The pad state is in the literal pool of the hooked function. Both others are used by the function that checks the events once per frame.
    static const u8 eventPattern[] = {0x1B, 0x48, 0x70, 0xB5, 0x00, 0x25, 0x1B, 0x4C, 0x01, 0x7C, 0x00, 0x29, 0x04, 0xD0,
                                      0x05, 0x74, 0xE0, 0x79, 0x02, 0x21, 0x08, 0x43, 0xE0, 0x71};
    u8 *eventOff = memsearch(code, eventPattern, codeSize, sizeof(eventPattern));
    if(eventOff == NULL || ((u32)(inputOff - code) & 3) != 2 || ((u32)(eventOff - code) & 3) != 0) return 0;

    u32 padState = *(u32 *)(inputOff + 0x36);
    u32 powerEvent = *(u32 *)(eventOff + 0x70);
    u32 state = *(u32 *)(eventOff + 0x74);

    // The notice on the bottom screen: ldr r1, =vars; mov r0, r1; adds r0, #0xD8; bl (update function)
    static const u8 noticePattern[] = {0x0B, 0x49, 0x08, 0x46, 0xD8, 0x30};
    u8 *noticeOff = memsearch(code, noticePattern, codeSize, sizeof(noticePattern));
    if(noticeOff == NULL || ((u32)(noticeOff - code) & 3) != 2) return 0;
    u32 noticeState = *(u32 *)(noticeOff + 0x2E) + 0xD8 + 4;

    u32 fastMemEnd = fastMem->bssAddr + fastMem->bssSize;
    if(padState - FAST_MEM_ADDR >= fastMemEnd - FAST_MEM_ADDR || powerEvent - FAST_MEM_ADDR >= fastMemEnd - FAST_MEM_ADDR ||
       state - FAST_MEM_ADDR >= fastMemEnd - FAST_MEM_ADDR || noticeState - FAST_MEM_ADDR >= fastMemEnd - FAST_MEM_ADDR) return 0;

    // The function for the input does what the 2 replaced instructions did
    if(!isInBlRange(inputAddr, header->inputHook) || !isInBlRange(initAddr, initHook) ||
       !isInBlRange(presentAddr, header->presentHook)) return 0;
    u32 initOriginal = readThumbBl((u16 *)initOff, initAddr) | 1;
    u32 presentOriginal = readThumbBl((u16 *)presentOff, presentAddr) | 1;
    writeThumbBl((u16 *)inputOff, inputAddr, header->inputHook);
    writeThumbBl((u16 *)initOff, initAddr, initHook);
    writeThumbBl((u16 *)presentOff, presentAddr, header->presentHook);

    // The kernel loads everything as one block. This includes .bss now because we are behind it.
    memset(code + codeSize, 0, newCodeSize - codeSize);
    memcpy(code + payloadOffset, agb_remote_input_bin, agb_remote_input_bin_size);
    PayloadHeader *newHeader = (PayloadHeader *)(code + payloadOffset);
    newHeader->runEnd = header->dataBlock + sizeof(DataBlock) + wifiSize;
    newHeader->initOriginal = initOriginal;
    newHeader->presentOriginal = presentOriginal;
    newHeader->padState = padState;
    newHeader->state = state + 6;
    newHeader->events = powerEvent - 0x14; // The one for the HOME button is in front of it.
    newHeader->noticeState = noticeState;

    DataBlock *data = (DataBlock *)(code + dataBlockOffset);
    memcpy(data->wifiCode, WIFI_CODE_ADDR, wifiSize);
    memset(WIFI_CODE_ADDR, 0, wifiSize); // Contains the keys of the networks.
    for(u32 i = 0; i < 16; i++) data->random[i] = REG_PRNG;

    info->dataCodeSet.size += newCodeSize - codeSize;
    info->dataCodeSet.phyRegionSize = (info->dataCodeSet.size + 0xFFF) >> 12;
    info->bssSize = 0;

    u32 mediaUnitShift = 9 + cxi->ncch.flags[6];
    ExeFsHeader *exefs = (ExeFsHeader *)(code - sizeof(ExeFsHeader));
    u32 newCxiSize = (u32)(code - (u8 *)cxi) + newCodeSize;
    exefs->fileHeaders[0].size = newCodeSize;
    cxi->ncch.exeFsSize = (sizeof(ExeFsHeader) + newCodeSize) >> mediaUnitShift;
    cxi->ncch.contentSize = newCxiSize >> mediaUnitShift;

    return newCxiSize;
}
