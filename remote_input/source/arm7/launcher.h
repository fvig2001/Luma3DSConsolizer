// SPDX-License-Identifier: GPL-3.0-or-later
// Between launcher.s, launcher.c and host.c.
#pragma once

// What the processors tell each other.
#define LAUNCHER_OK         1
#define LAUNCHER_FAILED     2 // The game starts without us and only gets the memory of a DS.
#define LAUNCHER_ARM9_DONE  3

#ifndef __ASSEMBLER__
#include "types.h"
#include "platform.h"

void hostInit(DsrHostConfig *config);
void hostUseLauncher(void);    // Before hostInit(): The memory is the one of a DS.
bool hostHasNetworks(void);
void hostReset(void);          // The game starts again without us being started again.
#endif
