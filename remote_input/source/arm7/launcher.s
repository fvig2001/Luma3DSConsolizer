@ SPDX-License-Identifier: GPL-3.0-or-later
@ Start without nds-bootstrap, see include/remote_input_twl.h.
#include "launcher.h"

    .cpu arm7tdmi
    .arm

#define IPCSYNC     0x04000180
#define ARM7_STACK  0x0DFFE000
#define ARM7_MEM    0x0380F600 @ Nintendo's last code was at both. DS games don't expect anything there.
#define ARM9_MEM    0x023FEE00

@ Copies r3 (end) - r2 bytes from r0 to r2. May copy up to 28 bytes more. Changes r4-r11.
.macro copyBlocks
1:  ldmia r0!, {r4-r11}
    stmia r2!, {r4-r11}
    cmp r2, r3
    blo 1b
.endm

@ Runs where the file was loaded, before Nintendo's code. The ARM9 has already started its part of the program and may use
@ this memory soon. So this must be fast and continue in our own memory. No stack yet. Must be near the header because of
@ the adr.
    .section .boot, "ax", %progbits
    .global launcherBoot
launcherBoot:
    mov r12, #0x04000000
    str r12, [r12, #0x208]      @ No interrupts.

    adr r0, launcherBoot
    ldr r1, =launcherBoot
    ldr r2, =__run_start__
    sub r1, r1, r2
    sub r0, r0, r1              @ The program in the file
    ldr r12, [r0, #-12]         @ coreSize
    ldr lr, [r0, #-8]           @ firmwareSize
    add r1, r0, r12             @ The firmware behind it
    add r3, r2, r12
    copyBlocks
    mov r0, r1
    ldr r2, =__run_end__
    add r3, r2, lr
    copyBlocks
    ldr pc, =bootCopied

bootCopied:
    ldr r2, =__data_end__
    ldr r3, =__run_end__
    mov r1, #0
2:  cmp r2, r3
    strlo r1, [r2], #4
    blo 2b

    ldr sp, =ARM7_STACK
    ldr r2, =launcherInstall
    mov lr, pc
    bx r2

    mov r12, #0x04000000        @ The replaced instruction.
    ldr pc, =0x02280204
    .pool

    .text
@ Functions of Nintendo's program, relative to the address in lr. They are in memory that only one processor uses.
#define SEND_ARM7   0xE0
#define WAIT_ARM7   0xF4
#define SEND_ARM9   0xC8
#define WAIT_ARM9   0xDC
#define CONTINUE    8          @ The original end.

@ r8: lr from above. Changes r0-r3.
.macro callLauncher offset, value
    mov r0, #\value
    mov lr, pc
    add pc, r8, #\offset
.endm

@ Both are called before the game starts. The stack belongs to Nintendo's program. It also sets:
@ r6:  Value for SCFG_EXT. DS games: with bit 15 cleared and bit 14 not yet. Others: both set.
@ r10: Bit 31: Don't write SCFG_EXT.
@ r11: Address of the game.
    .global launcherArm7
    .align 2
launcherArm7:
    tst r6, #0x8000
    bne titleArm7
    mov r9, sp
    ldr sp, =ARM7_STACK
    sub sp, sp, #8
    mov r0, sp
    mov r1, r6
    mov r2, r10
    ldr r3, =launcherMain
    mov lr, pc
    bx r3
    ldr r4, [sp]                @ New value of SCFG_EXT. r0: LAUNCHER_OK or LAUNCHER_FAILED
    adr r1, arm7Code
    adr r2, arm7CodeEnd
    ldr r12, =ARM7_MEM
    b startGame

@ DSi titles keep all of their memory. So nothing needs to be turned off and Nintendo's program can start them.
titleArm7:
    mov r8, lr
    mov r9, sp
    ldr sp, =ARM7_STACK
    mov r0, r6
    mov r1, r10
    ldr r3, =launcherTitle
    mov lr, pc
    bx r3
    mov r6, r0
    mov sp, r9
    callLauncher SEND_ARM7, LAUNCHER_OK
    callLauncher WAIT_ARM7, LAUNCHER_OK
    callLauncher SEND_ARM7, 0
    callLauncher WAIT_ARM7, 0
    add pc, r8, #CONTINUE

@ The game jumps here after it has loaded itself again.
    .global launcherReset
launcherReset:
    mov r10, sp
    ldr sp, =ARM7_STACK
    ldr r2, =launcherRestart
    mov lr, pc
    bx r2
    mov sp, r10
    mov r12, r0
    mov lr, r0
    mov r0, #0
    mov r1, #0
    mov r2, #0
    mov r3, #0
    bx r12
    .pool

    .global launcherArm9
launcherArm9:
    tst r6, #0x8000
    bne titleArm9
    mov r9, sp
    adr r1, arm9Code
    adr r2, arm9CodeEnd
    ldr r12, =ARM9_MEM
    b startGame

titleArm9:                      @ Only waits until the game's ARM7 code is ready.
    mov r8, lr
    callLauncher WAIT_ARM9, LAUNCHER_OK
    callLauncher SEND_ARM9, LAUNCHER_OK
    callLauncher WAIT_ARM9, 0
    callLauncher SEND_ARM9, 0
    add pc, r8, #CONTINUE

startGame:                      @ r1-r2: Code, r12: Memory for it that always stays accessible
    mov r5, r12
1:  ldr r3, [r1], #4
    str r3, [r5], #4
    cmp r1, r2
    blo 1b
    mov sp, r9
    mov lr, r11
    ldr r1, =0x04004008         @ SCFG_EXT
    ldr r2, =IPCSYNC            @ 0 on both sides
    bx r12
    .pool

.macro waitForOther value
1:  ldrh r3, [r2]
    and r3, r3, #15
    cmp r3, #\value
    bne 1b
.endm

.macro send value
    mov r3, #\value << 8
    strh r3, [r2]
.endm

.macro jumpToGame
    mov r0, #0
    mov r1, #0
    mov r2, #0
    mov r3, #0
    mov r4, #0
    mov r5, #0
    mov r6, #0
    mov r7, #0
    mov r8, #0
    mov r9, #0
    mov r10, #0
    mov r11, #0
    mov r12, #0
    bx lr
.endm

@ The ARM9 decides for both processors how much memory there is. Nobody may use ours while it turns it off. Also, the
@ ARM9 stands still if the ARM7 waits in the memory that both use.
arm7Code:
    mov r0, r0, lsl #8
    strh r0, [r2]
    waitForOther LAUNCHER_ARM9_DONE
    str r4, [r1]
    send 0
    waitForOther 0
    jumpToGame
arm7CodeEnd:

arm9Code:
1:  ldrh r0, [r2]
    ands r0, r0, #15
    beq 1b

    cmp r0, #LAUNCHER_OK
    orreq r3, r6, #0xC000
    biceq r3, r3, #0x80000000
    beq 2f
    bic r3, r6, #0xC000         @ Like without us.
    tst r10, #0x80000000
    bne 3f
2:  str r3, [r1]
3:
    send LAUNCHER_ARM9_DONE
    waitForOther 0
    send 0
    jumpToGame
arm9CodeEnd:

@ Called by DSi games instead of writing X and Y (r1) for the ARM9. Returns behind that.
    .global launcherKeysTitle
    .align 2
launcherKeysTitle:
    ldr r3, =launcherNewKeys
    ldr r3, [r3]
    ldr r0, =0x02FFFFA8
    ldr lr, =launcherKeysReturn
    ldr lr, [lr]
    bx r3
    .pool

@ Replaces the end of the game's function for X and Y if it is Thumb code.
    .thumb
    .global launcherKeysThumb
    .thumb_func
    .align 2
launcherKeysThumb:
    ldr r3, =launcherNewKeys
    ldr r3, [r3]
    bl 1f
    .global launcherKeysThumbPop
launcherKeysThumbPop:
    pop {r4}                    @ Filled in by launcher.c, depends on the game.
    pop {r3}
1:  bx r3
    .pool
