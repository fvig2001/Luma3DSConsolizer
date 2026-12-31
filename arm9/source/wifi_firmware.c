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

#include "wifi_firmware.h"
#include "crypto.h"
#include "firm.h"
#include "fmt.h"
#include "fs.h"
#include "memory.h"
#include "strings.h"
#include "fatfs/ff.h"

#define CONTENT_PATH     "nand:/title/00040130/00002d02/content"

// In FCRAM, far behind the FIRM that is being patched at the same time.
#ifndef WORK_ADDR
#define WORK_ADDR        ((u8 *)0x21000000)
#endif
#define MAX_FILE_SIZE    0x200000u
#define MAX_CODE_SIZE    0x400000u

// Where the parts of the firmware belong in the memory of the chip.
#define MAIN_ADDR        0x524C00u
#define DATA_ADDR        0x53FE18u
#define STUB_ADDR        0x527000u

// What remote_input/source/wifi/ar6k_boot.c expects.
typedef struct
{
    char magic[4]; // "A6FW"
    struct
    {
        u32 addr, size;
    } parts[4];    // Main firmware (compressed), data, boot stub and arguments for the stub.
    u8 data[];     // In the same order.
} WifiFirmware;

static bool findModule(char *path, u32 pathSize)
{
    DIR dir;
    FILINFO info;
    bool found = false;

    if(f_opendir(&dir, CONTENT_PATH) != FR_OK) return false;
    while(!found && f_readdir(&dir, &info) == FR_OK && info.fname[0] != 0)
    {
        if(strlen(info.fname) != 12 || info.fname[9] != 'a') continue; // Not an .app
        snprintf(path, pathSize, "%s/%s", CONTENT_PATH, info.fname);
        found = true;
    }
    f_closedir(&dir);

    return found;
}

static bool checkHash(const void *data, u32 size, const u8 *expected)
{
    __attribute__((aligned(4))) u8 hash[SHA_256_HASH_SIZE];
    sha(hash, data, size, SHA_256_MODE);
    return memcmp(hash, expected, sizeof(hash)) == 0;
}

// Returns the decrypted and decompressed code of the module or NULL.
static const u8 *loadCode(u32 *codeSize, u32 *baseAddr)
{
    char path[64];
    if(!remountCtrNandPartition(false) || !findModule(path, sizeof(path))) return NULL;

    Cxi *cxi = (Cxi *)WORK_ADDR;
    Ncch *ncch = &cxi->ncch;
    u32 fileSize = fileRead(cxi, path, MAX_FILE_SIZE);
    if(fileSize < sizeof(Cxi) || memcmp(ncch->magic, "NCCH", 4) != 0) return NULL;

    // Only the original encryption, without newer keys, fixed keys and seeds.
    bool encrypted = (ncch->flags[7] & 4) == 0;
    if(encrypted && (ncch->flags[3] != 0 || (ncch->flags[7] & 0x21) != 0)) return NULL;
    if(ncch->flags[6] != 0 || ncch->exHeaderSize != 0x400) return NULL;

    if(encrypted) decryptNcchSection(ncch, 1, &cxi->exHeader, sizeof(ExHeader));
    if(!checkHash(&cxi->exHeader, 0x400, ncch->exHeaderHash)) return NULL;

    if(ncch->exeFsOffset < sizeof(Cxi) / 0x200 || ncch->exeFsOffset > fileSize / 0x200 ||
       ncch->exeFsSize < 2 || ncch->exeFsSize > fileSize / 0x200 - ncch->exeFsOffset) return NULL;
    u32 exeFsSize = ncch->exeFsSize * 0x200;
    ExeFsHeader *exeFs = (ExeFsHeader *)((u8 *)cxi + ncch->exeFsOffset * 0x200);
    if(encrypted) decryptNcchSection(ncch, 2, exeFs, exeFsSize);

    const ExeFsFileHeader *file = &exeFs->fileHeaders[0];
    u32 size = file->size;
    if(memcmp(file->name, ".code\0\0\0", 8) != 0 || file->offset != 0 || size < 8 || (size & 3) != 0 ||
       size > exeFsSize - sizeof(ExeFsHeader)) return NULL;

    // This also protects the decompression, which doesn't check anything.
    u8 *code = (u8 *)exeFs + sizeof(ExeFsHeader);
    if(!checkHash(code, size, exeFs->fileHashes[9])) return NULL;

    const SystemControlInfo *info = &cxi->exHeader.systemControlInfo;
    if((info->flag & 1) != 0)
    {
        u32 newSize = size + *(u32 *)(code + size - 4);
        if(newSize < size || newSize > MAX_CODE_SIZE) return NULL;
        lzss_decompress(code + size);
        size = newSize;
    }

    *codeSize = size;
    *baseAddr = info->textCodeSet.address;
    return code;
}

u32 readWifiFirmware(void *out, u32 maxSize)
{
    u32 codeSize, baseAddr;
    const u8 *code = loadCode(&codeSize, &baseAddr);
    if(code == NULL || maxSize < sizeof(WifiFirmware)) return 0;

    // The upload function has all addresses in one literal pool: Main address, unused, {end, start} of 3 variants of the
    // main firmware, {end, start} of data, data address, {end, start} of stub, stub address, {end, start} of arguments.
    const u32 *pool = NULL;
    for(u32 i = 0; i + 64 <= codeSize && pool == NULL; i += 4)
    {
        const u32 *words = (const u32 *)(code + i);
        if(words[0] == MAIN_ADDR && words[10] == DATA_ADDR && words[13] == STUB_ADDR) pool = words;
    }
    if(pool == NULL) return 0;

    static const struct
    {
        u32 addr, index;
    } parts[4] = {{MAIN_ADDR, 2}, {DATA_ADDR, 8}, {STUB_ADDR, 11}, {MAIN_ADDR, 14}};
    WifiFirmware *firmware = (WifiFirmware *)out;
    u32 pos = 0;
    memcpy(firmware->magic, "A6FW", 4);
    for(u32 i = 0; i < 4; i++)
    {
        u32 end = pool[parts[i].index] - baseAddr, start = pool[parts[i].index + 1] - baseAddr;
        if(start >= end || end > codeSize || end - start > maxSize - sizeof(WifiFirmware) - pos) return 0;

        firmware->parts[i].addr = parts[i].addr;
        firmware->parts[i].size = end - start;
        memcpy(firmware->data + pos, code + start, end - start);
        pos += end - start;
    }

    return sizeof(WifiFirmware) + pos;
}
