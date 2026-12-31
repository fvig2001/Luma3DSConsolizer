@ SPDX-License-Identifier: GPL-3.0-or-later
    .cpu arm7tdmi
    .arm

    .section .header, "a"
    .word 0x31525344
    .word __run_start__
    .word __run_end__
    .word run
    .word g_shared
    .word 0x32485344 @ DSR_HOST_MAGIC
    .word hostInit
    .word g_hostStatus
    .word g_hostStatusSize

    .text
@ void coSwitch(void **oldSp, void *newSp). Works in every CPU mode because it only touches the current stack.
    .global coSwitch
    .type coSwitch, %function
    .align 2
coSwitch:
    push {r4-r11, lr}
    str sp, [r0]
    mov sp, r1
    pop {r4-r11, lr}
    bx lr
