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

.syntax unified
.arm
.cpu mpcore

.macro SVC_BEGIN name
    .section .text.\name, "ax", %progbits
    .global \name
    .type \name, %function
    .align 2
\name:
.endm

SVC_BEGIN svcCreateThread
    push {r0, r4}
    ldr r0, [sp, #0x8]
    ldr r4, [sp, #0xC]
    svc 0x08
    ldr r2, [sp], #4
    str r1, [r2]
    ldr r4, [sp], #4
    bx lr

SVC_BEGIN svcExitThread
    svc 0x09
    b .

SVC_BEGIN svcSleepThread
    svc 0x0A
    bx lr

SVC_BEGIN svcGetSystemTick
    svc 0x28
    bx lr

SVC_BEGIN svcStoreProcessDataCache
    svc 0x53
    bx lr
