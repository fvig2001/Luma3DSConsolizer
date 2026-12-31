@ SPDX-License-Identifier: GPL-3.0-or-later
    .arm

    @ See RiHeader.
    .section .header, "a"
header:
    .word 0x31314952
    .word 1
    .word __mem_end__ - header  @ The script for adding the data changes this.
    .word _start - header
    .word __mem_end__ - header

@ Address of a symbol relative to the current code, so it needs no relocation.
.macro getAddr reg, sym
    ldr \reg, 1f
0:  add \reg, pc, \reg
    b 2f
1:  .word \sym - (0b + 8)
2:
.endm

    .text
@ const RiApi* start(const RiHost *host). Works at any address.
    .global _start
    .hidden _start
    .type _start, %function
    .align 2
_start:
    push {r4, lr}

    @ Already started? Doing this twice would break all addresses.
    getAddr r1, started
    ldr r2, [r1]
    cmp r2, #0
    movne r0, #0
    popne {r4, pc}
    mov r2, #1
    str r2, [r1]

    getAddr r4, header          @ Everything is linked for address 0.
    getAddr r1, __rel_start__
    getAddr r2, __rel_end__
relocLoop:
    cmp r1, r2
    ldrlo r3, [r1], #8          @ Address and type. CMake checks that all have the same type.
    ldrlo r12, [r4, r3]
    addlo r12, r12, r4
    strlo r12, [r4, r3]
    blo relocLoop

    getAddr r1, __bss_start__
    getAddr r2, __mem_end__
    mov r3, #0
clearLoop:
    cmp r1, r2
    strlo r3, [r1], #4
    blo clearLoop

    mov r1, r4
    bl startC
    pop {r4, pc}

    .data
    .align 2
started:
    .word 0

    .text
@ void coSwitch(void **oldSp, void *newSp). r3 is only there to keep the stacks aligned.
    .global coSwitch
    .hidden coSwitch
    .type coSwitch, %function
    .align 2
coSwitch:
    push {r3-r11, lr}
    str sp, [r0]
    mov sp, r1
    pop {r3-r11, lr}
    bx lr
