// SPDX-License-Identifier: GPL-3.0-or-later
// Native test of arm9/source/wifi_firmware.c. Makes a system module like NWM with random "firmware" in it. The hardware for
// AES and SHA is replaced by something simple.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <sys/mman.h>

static unsigned char *work;
#define WORK_ADDR work
#include "wifi_firmware.c"
#include "lzss.inc"

#define BASE       0x100000u
#define WORK_SIZE  0x800000u

static u8 module[0x40000], expected[0x10000];
static u32 moduleSize, expectedSize;
static int served;

// ---- What the code needs from Luma ----

void sha(void *res, const void *src, u32 size, u32 mode)
{
	assert(((uintptr_t)res & 3) == 0 && ((uintptr_t)src & 3) == 0 && mode == SHA_256_MODE);
	u32 hash = 0x811C9DC5;
	for(u32 i = 0; i < size; i++) hash = (hash ^ ((const u8*)src)[i]) * 0x01000193;
	for(u32 i = 0; i < 8; i++) ((u32*)res)[i] = hash = hash * 0x01000193 + i;
}

void decryptNcchSection(const Ncch *ncch, u8 type, void *data, u32 size)
{
	assert((size & 15) == 0 && ((uintptr_t)data & 3) == 0);
	u32 key = ncch->sig[0] | ncch->partitionId[0]<<8 | type<<16;
	for(u32 i = 0; i < size; i++)
	{
		key = key * 1103515245 + 12345;
		((u8*)data)[i] ^= key>>16;
	}
}

bool remountCtrNandPartition(bool switchMainDir) { assert(!switchMainDir); return true; }
FRESULT f_opendir(DIR *dir, const TCHAR *path) { served = 0; return strcmp(path, CONTENT_PATH) == 0 ? FR_OK : FR_NO_PATH; }
FRESULT f_closedir(DIR *dir) { return FR_OK; }
FRESULT f_readdir(DIR *dir, FILINFO *info)
{
	static const char *const names[] = {"00000016.tmd", "cmd", "00000021.app", ""};
	strcpy(info->fname, names[served++]);
	return FR_OK;
}

u32 fileRead(void *dest, const char *path, u32 maxSize)
{
	assert(strcmp(path, CONTENT_PATH "/00000021.app") == 0);
	if(moduleSize > maxSize) return 0;
	memcpy(dest, module, moduleSize);
	return moduleSize;
}

// ---- The module ----

static u8 random8(void) { return rand()>>8; }

static u32 makeCode(u8 *code, bool withPool)
{
	static const u32 sizes[4] = {6001, 488, 790, 56};
	static const u32 addrs[4] = {MAIN_ADDR, DATA_ADDR, STUB_ADDR, MAIN_ADDR};
	u32 size = 0, start[4], end[4];
	while(size < 0x3000) code[size++] = random8();
	size += 0x4000; // Zeros. Something to compress.

	memcpy(expected, "A6FW", 4);
	expectedSize = 36;
	for(u32 i = 0; i < 4; i++)
	{
		start[i] = BASE + size;
		for(u32 j = 0; j < sizes[i]; j++) expected[expectedSize++] = code[size++] = random8();
		end[i] = BASE + size;
		size += 1 + rand() % 40;
		memcpy(&expected[4 + i * 8], &addrs[i], 4);
		memcpy(&expected[8 + i * 8], &sizes[i], 4);
	}

	size = (size + 0x803) & ~3;
	const u32 pool[16] = {MAIN_ADDR, 0, end[0], start[0], BASE + 9, BASE, BASE + 9, BASE, end[1], start[1], DATA_ADDR,
	                      end[2], start[2], withPool ? STUB_ADDR : 1, end[3], start[3]};
	memcpy(&code[size], pool, sizeof(pool));
	return size + sizeof(pool) + 0x100;
}

// Backwards LZSS. Only looks for repeated bytes, that's enough for the zeros. The start stays as it is, so it can be
// decompressed in place.
static u32 compress(u8 *out, const u8 *in, const u32 size)
{
	static u8 rev[0x20000]; // From the end to the start.
	u32 pos = size, n = 0;
	while(pos > 0x2000)
	{
		u8 *const flags = &rev[n++];
		*flags = 0;
		for(u32 bit = 0; bit < 8; bit++)
		{
			u32 len = 0;
			while(len < 18 && pos + 2 < size && in[pos - 1 - len] == in[pos + 2 - len]) len++; // 3 bytes back.
			if(len >= 3)
			{
				*flags |= 0x80>>bit;
				rev[n++] = (len - 3)<<4;
				rev[n++] = 0;
				pos -= len;
			}
			else rev[n++] = in[--pos];
		}
	}

	memcpy(out, in, pos);
	for(u32 i = 0; i < n; i++) out[pos + i] = rev[n - 1 - i];
	u32 outSize = pos + n, pad = 0;
	for(; (outSize & 3) != 0; pad++) out[outSize++] = 0xFF;
	const u32 footer[2] = {(8 + pad)<<24 | (n + 8 + pad), size - outSize - 8};
	assert(size > outSize + 8);
	memcpy(&out[outSize], footer, 8);
	return outSize + 8;
}

static Ncch* makeModule(const bool compressed, const bool encrypted, const u32 exeFsOffset, const bool withPool)
{
	static u8 code[0x20000];
	memset(module, 0, sizeof(module));
	memset(code, 0, sizeof(code));
	const u32 codeSize = makeCode(code, withPool);

	Cxi *const cxi = (Cxi*)module;
	ExeFsHeader *const exeFs = (ExeFsHeader*)&module[exeFsOffset * 0x200];
	u8 *const data = (u8*)(exeFs + 1);
	u32 size = codeSize;
	if(compressed) size = compress(data, code, codeSize);
	else memcpy(data, code, codeSize);

	for(u32 i = 0; i < sizeof(cxi->ncch.sig); i++) cxi->ncch.sig[i] = random8();
	for(u32 i = 0; i < 8; i++) cxi->ncch.partitionId[i] = random8();
	memcpy(cxi->ncch.magic, "NCCH", 4);
	cxi->ncch.exHeaderSize = 0x400;
	cxi->ncch.exeFsOffset  = exeFsOffset;
	cxi->ncch.exeFsSize    = (sizeof(ExeFsHeader) + size + 0x1FF) / 0x200;
	cxi->ncch.flags[7]     = encrypted ? 2 : 4;
	cxi->exHeader.systemControlInfo.flag = compressed ? 1 : 0;
	cxi->exHeader.systemControlInfo.textCodeSet.address = BASE;
	memcpy(exeFs->fileHeaders[0].name, ".code\0\0", 8);
	exeFs->fileHeaders[0].size = size;

	_Alignas(4) u8 hash[32];
	sha(hash, &cxi->exHeader, 0x400, SHA_256_MODE);
	memcpy(cxi->ncch.exHeaderHash, hash, 32);
	sha(hash, data, size, SHA_256_MODE);
	memcpy(exeFs->fileHashes[9], hash, 32);
	if(encrypted)
	{
		decryptNcchSection(&cxi->ncch, 1, &cxi->exHeader, sizeof(ExHeader));
		decryptNcchSection(&cxi->ncch, 2, exeFs, cxi->ncch.exeFsSize * 0x200);
	}
	moduleSize = (exeFsOffset + cxi->ncch.exeFsSize) * 0x200;
	return &cxi->ncch;
}

static _Alignas(4) u8 out[0x10000];
static u32 get(const u32 maxSize)
{
	memset(out, 0xAA, sizeof(out));
	const u32 size = readWifiFirmware(out, maxSize);
	for(u32 i = maxSize; i < sizeof(out); i++) assert(out[i] == 0xAA);
	return size;
}

static bool isGood(void) { return get(0x8000) == expectedSize && memcmp(out, expected, expectedSize) == 0; }

int main(void)
{
	work = mmap(NULL, WORK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(work != MAP_FAILED);

	for(u32 i = 0; i < 50; i++)
	{
		srand(i);
		makeModule(true, true, 6, true);   assert(isGood());
		makeModule(false, true, 6, true);  assert(isGood());
		makeModule(true, false, 5, true);  assert(isGood());
	}

	// Space.
	makeModule(true, true, 6, true);
	assert(get(expectedSize) == expectedSize && get(expectedSize - 1) == 0 && get(36) == 0 && get(0) == 0);

	// Damaged or unknown modules.
	makeModule(true, true, 6, false);                          assert(get(0x8000) == 0);
	makeModule(true, true, 6, true); module[moduleSize / 2] ^= 1; assert(get(0x8000) == 0);
	makeModule(true, true, 6, true); module[0x300] ^= 1;       assert(get(0x8000) == 0);
	makeModule(true, true, 6, true)->sig[0] ^= 1;              assert(get(0x8000) == 0); // Wrong key.
	makeModule(true, true, 6, true)->flags[3] = 1;             assert(get(0x8000) == 0); // Newer key.
	makeModule(true, true, 6, true)->flags[7] |= 0x20;         assert(get(0x8000) == 0);
	makeModule(true, true, 6, true)->exeFsOffset = 0xFFFFFFFF; assert(get(0x8000) == 0);
	makeModule(true, true, 6, true)->exeFsSize = 0x7FFFFFFF;   assert(get(0x8000) == 0);
	makeModule(true, true, 6, true)->magic[0] = 0;             assert(get(0x8000) == 0);
	makeModule(true, true, 6, true); moduleSize /= 2;          assert(get(0x8000) == 0);
	makeModule(true, true, 6, true); moduleSize = 0;           assert(get(0x8000) == 0);

	puts("Firmware OK");
	return 0;
}
