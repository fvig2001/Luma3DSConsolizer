// SPDX-License-Identifier: GPL-3.0-or-later
/*
    How Luma starts the program for DS games that are started by the 3DS itself, for example cartridges.

    TwlBg contains Nintendo's DS program that loads a game, turns off everything DS games don't have and then jumps to the
    game on both processors. arm9/source/twl_remote_input.c has to
    - put DslFile, our program and the firmware ("the file") into this program so that its first byte gets loaded to DSL_FILE_ADDR,
    - set the sizes and the sum in DslInfo of our program, see ds_remote.h,
    - replace its first ARM7 instruction (DSL_ARM7_START) by a jump to boot,
    - change the end of it: Both processors jump to DSL_ARM7_ENTRY or DSL_ARM9_ENTRY before they write SCFG_EXT. r6: The
      value they would write, r10: Bit 31 is set if they would not write it, r11: address of the game, lr: The position
      behind the last call, 2 instructions before the original end.
    - clear only bit 15 of r6 for DS games and not bit 14. That's how the program recognizes them. All others (DSi
      titles) have both bits set. The program returns to the original end for them, see launcher.s for what it expects
      there.

    Everything else is done by the program in the file. If it can't work with a game, the game starts normally.

    The program also stays in memory if a DSi title gets started. nds-bootstrap takes it from there, see DslInfo in
    ds_remote.h. So it doesn't need any files.
*/
#pragma once

#include <stdint.h>

#define DSL_FILE_MAGIC  (0x46525344u) // "DSRF"

#define DSL_FILE_ADDR   (0x02700004u)
#define DSL_ARM7_START  (0x02280200u)
#define DSL_ARM7_ENTRY  (0x0D000000u)
#define DSL_ARM9_ENTRY  (0x0D100000u)

// At the start of the file, followed by the program and the firmware of the Wi-Fi chip.
typedef struct
{
	uint32_t magic;
	uint32_t coreSize;
	uint32_t firmwareSize;
	uint32_t unused;
} DslFile;
