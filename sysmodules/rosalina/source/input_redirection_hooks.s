@   This file is part of Luma3DS
@   Copyright (C) 2016-2020 Aurora Wright, TuxSH
@
@   This program is free software: you can redistribute it and/or modify
@   it under the terms of the GNU General Public License as published by
@   the Free Software Foundation, either version 3 of the License, or
@   (at your option) any later version.
@
@   This program is distributed in the hope that it will be useful,
@   but WITHOUT ANY WARRANTY; without even the implied warranty of
@   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
@   GNU General Public License for more details.
@
@   You should have received a copy of the GNU General Public License
@   along with this program.  If not, see <http://www.gnu.org/licenses/>.
@
@   Additional Terms 7.b and 7.c of GPLv3 apply to this file:
@       * Requiring preservation of specified reasonable legal notices or
@         author attributions in that material or in the Appropriate Legal
@         Notices displayed by works containing it.
@       * Prohibiting misrepresentation of the origin of that material,
@         or requiring that modified versions of such material be marked in
@         reasonable ways as different from the original version.

@ Hooks mainly written by Stary (PoC originally by Shiny Quagsire)

.section .rodata.input_redirection_hook, "a", %progbits
.balign 4
.arm

@@@@@ HID hook @@@@@
.global hidCodePatchFunc
.type   hidCodePatchFunc, %function
hidCodePatchFunc:
push {r4-r6, lr}

push {r3}
mov r5, r1
mrc p15, 0, r4, c13, c0, 3
mov r1, #0x10000
str r1, [r4,#0x80]!
ldr r0, [r0]
svc 0x32
mov r12, r0
pop {r3}

cmp r12, #0
bne skip_touch_cp_cpy

ldrd r0, [r4,#8]    @ load the touch/cp regs into into r0/1
strd r0, [r3, #12]  @ write to r3+12
ldrd r0, [r3, #4]   @ read from r3+4
strd r0, [r5]

skip_touch_cp_cpy:

@                 +0          +4          +8          +12         +16         +20         +24         +28
@                 local hid,  local tsrd  localcprd,  localtswr,  localcpwr,  remote hid, remote ts,  remote circle
@u32 hidData[] = {0x00000FFF, 0x02000000, 0x007FF7FF, 0x00000000, 0x00000000, 0x00000FFF, 0x02000000, 0x007FF7FF};

mov r0, r3 @ Base address.
ldr r1, =0x1ec46000 @ HID reg address.
mov r3, #0xf00
orr r3, #0xff

@ HID reg. Copy +20 => +0 if remote is not exactly 0xfff. Else, pass local through.
ldr r1, [r1]        @ Read HID reg.
ldr r2, [r0, #20]   @ Load remote HID reg.
cmp r2, r3          @ Is remote 0xfff?
movne r1, r2        @ If not, load remote.
str r1, [r0]

@ Touch screen. Copy +24 => +4 if remote is not exactly 0x2000000. Else, pass local through (+12 => +4)
cmp r12, #0         @ full success check

mov r3, #0x2000000
ldreq r1, [r0, #12] @ Load the original (written) touch value.
movne r1, r3
ldr r2, [r0, #24]   @ Load the remote touch value.
cmp r2, r3          @ Is remote 0x2000000?
movne r1, r2        @ If not, load remote.
str r1, [r0, #4]    @ Store.

@ Circle pad. Copy +28 => +8 if remote is not exactly 0x7FF7FF. Else, pass local through. (+16 => +8)
cmp r12, #0         @ full success check

ldr r3, =0x7ff7ff
ldreq r1, [r0, #16] @ Load the original (written) circle value.
movne r1, r3
ldr r2, [r0, #28]   @ Load the remote circle value.
cmp r2, r3          @ Is remote 0x7FF7FF?
movne r1, r2        @ If not, load remote.
str r1, [r0, #8]    @ Store.

ldr r0, [r4,#4]

pop {r4-r6, pc}

.pool

@@@@@ IR hook @@@@@
.global irCodePatchFunc
.type   irCodePatchFunc, %function
irCodePatchFunc:
add lr, lr, #4 @ Skip the address in the hook when we return to the original function
b skip_vars

i2c_readdeviceraw_addr:
    .word 0
redirected_input_addr:
    .word 0

skip_vars:
stmfd sp!, {r4-r5, lr}
ir_check_i2c:
@ Original code. Does an i2c read at device 17 func 5.
@ r0 and r1 were set up by the hook

mov r4, r1                  @ save r1
mov r2, #17
mov r3, #5

adr r12, i2c_readdeviceraw_addr
ldr r12, [r12]
blx r12

adr r5, redirected_input_addr
ldr r5, [r5]

ldr r1, =0x80800081         @ no c-stick activity / zlzr not pressed
cmp r0, #0                  @ check if the i2c read succeeded completely

ldreq r2, [r4]
tsteq r2, #0x100            @ apparently this is set only if the c-stick hasn't been moved yet
movne r2, r1

cmp r1, r2
ldreq r0, [r5]              @ Pull the remote input in.
streq r0, [r4]              @ store it instead of the value read from i2c

@ Return!
mov r0, #0                  @ For ir:user.
ldmfd sp!, {r4-r5, pc}
.pool

@@@@@ Motion hook @@@@@
@ Runs in place of `add sp, sp, #0xc ; ldmia sp!, {r4, r5, pc}` at both exits of the hid function that reads the
@ gyroscope over i2c::HID (r5 = output buffer of 3x s16). The caller tests bit 31 of r0 (the i2c result) and
@ throws the sample away when it is set, so:
@  - when not redirecting, r0 must come out untouched (a failed real read must stay a failed read, otherwise the
@    caller would publish the uninitialized buffer)
@  - when redirecting, r0 is set to 0 so the redirected sample is used even if the real read failed
@ motionData layout: +0 active bits (bit1 = gyro, bit0 = accel), +8 accel[3], +16 gyro[3], +28 gyro call counter
.global motionCodePatchFunc
.type   motionCodePatchFunc, %function
motionCodePatchFunc:
    b       motion_skip_vars
motion_data_addr:
    .word   0                       @ filled in by Rosalina (physical address of motionData)

motion_skip_vars:
    ldr     r1, motion_data_addr
    ldr     r3, [r1, #36]           @ diagnostics: count the times this stub is entered
    add     r3, r3, #1
    str     r3, [r1, #36]
    ldr     r2, [r1]
    tst     r2, #2                  @ gyroscope redirected?
    beq     motion_exit             @ no: leave r0 and the real data alone

    ldr     r3, [r1, #28]           @ diagnostics: count the replaced samples
    add     r3, r3, #1
    str     r3, [r1, #28]

    ldrh    r2, [r1, #16]
    strh    r2, [r5]
    ldrh    r2, [r1, #18]
    strh    r2, [r5, #2]
    ldrh    r2, [r1, #20]
    strh    r2, [r5, #4]
    mov     r0, #0                  @ report success to the caller

motion_exit:
    add     sp, sp, #0xc            @ original exit code
    ldmia   sp!, {r4, r5, pc}
.pool

@@@@@ Accelerometer hook @@@@@
@ Runs at the entry of the hid function writing accelerometer samples to the shared memory ring:
@   r0 = ring section, r1 = samples (3x s16 each), r2 = number of samples
@ It executes the two displaced instructions of the original prologue, replaces the samples with the redirected
@ one while the accelerometer is redirected, and jumps back to the third instruction of the function.
@ The original code reloads r3-r4, r6-r10 and r12 before using them, so those are free to use after the pushes.
@ motionData layout: +0 active bits (bit0 = accel), +8 accel[3], +24 call counter
.global motionAccelCodePatchFunc
.type   motionAccelCodePatchFunc, %function
motionAccelCodePatchFunc:
    b       accel_skip_vars
accel_data_addr:
    .word   0                       @ filled in by Rosalina (physical address of motionData)
accel_return_addr:
    .word   0                       @ filled in by Rosalina (address of the 3rd instruction of the hid function)

accel_skip_vars:
    stmdb   sp!, {r4, r5, r6, r7, r8, r9, r10, lr}  @ displaced instruction 1
    mov     r5, r0                                  @ displaced instruction 2

    ldr     r3, accel_data_addr
    ldr     r4, [r3, #32]           @ diagnostics: count the times this stub is entered,
    add     r4, r4, #1              @ and keep the last sample count and active word it saw
    str     r4, [r3, #32]
    str     r2, [r3, #40]
    ldr     r4, [r3]
    str     r4, [r3, #44]
    tst     r4, #1                  @ accelerometer redirected?
    beq     accel_exit
    cmp     r2, #0
    ble     accel_exit

    ldr     r10, [r3, #24]          @ diagnostics: count the calls
    add     r10, r10, #1
    str     r10, [r3, #24]

    ldrh    r6, [r3, #8]
    ldrh    r7, [r3, #10]
    ldrh    r8, [r3, #12]
    mov     r9, r1
    mov     r10, r2
accel_fill:
    strh    r6, [r9], #2
    strh    r7, [r9], #2
    strh    r8, [r9], #2
    subs    r10, r10, #1
    bne     accel_fill

accel_exit:
    ldr     pc, accel_return_addr
.pool

@@@@@ Accelerometer hook, second one (in the function reading the sensor) @@@@@
@ Replaces `ldr r0, [r4, #0x24] ; bl <ring writer>` right before the call. At this point:
@   [sp, #0x18] = final sample for the ring (3x s16), r1 = sp + 0x18, r2 = 1, [sp] = raw sample that gets stored
@   in the "latest value" fields right after the call, r4 = hid globals. Everything it needs is free to clobber:
@   r3, r12 and lr (lr is set to the instruction after the original bl).
@ We overwrite both samples with the redirected one while the accelerometer is redirected, then do the work of
@ the two displaced instructions: load r0 and call the ring writer, returning to the instruction after the bl.
@ motionData layout: +0 active bits (bit0 = accel), +8 accel[3], +48 entered counter, +52 replaced counter
.global motionAccelCallerCodePatchFunc
.type   motionAccelCallerCodePatchFunc, %function
motionAccelCallerCodePatchFunc:
    b       acaller_skip_vars
acaller_data_addr:
    .word   0                       @ filled in by Rosalina (physical address of motionData)
acaller_return_addr:
    .word   0                       @ filled in by Rosalina (instruction after the original bl)
acaller_target_addr:
    .word   0                       @ filled in by Rosalina (the ring writer, target of the original bl)

acaller_skip_vars:
    ldr     r0, [r4, #0x24]         @ displaced instruction 1
    ldr     r3, acaller_data_addr
    ldr     r12, [r3, #48]          @ diagnostics: entered
    add     r12, r12, #1
    str     r12, [r3, #48]
    ldr     r12, [r3]
    tst     r12, #1                 @ accelerometer redirected?
    beq     acaller_call

    ldr     r12, [r3, #52]          @ diagnostics: replaced
    add     r12, r12, #1
    str     r12, [r3, #52]

    ldrh    r12, [r3, #8]
    strh    r12, [r1]               @ ring sample
    strh    r12, [sp]               @ latest value
    ldrh    r12, [r3, #10]
    strh    r12, [r1, #2]
    strh    r12, [sp, #2]
    ldrh    r12, [r3, #12]
    strh    r12, [r1, #4]
    strh    r12, [sp, #4]

acaller_call:
    ldr     lr, acaller_return_addr @ displaced instruction 2: bl <ring writer>
    ldr     pc, acaller_target_addr
.pool
