/*
*   This file is part of Luma3DS
*   Copyright (C) 2016-2020 Aurora Wright, TuxSH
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

#include <3ds.h>
#include <arpa/inet.h>
#include "utils.h" // for makeArmBranch
#include "minisoc.h"
#include "input_redirection.h"
#include "process_patches.h"
#include "menus.h"
#include "memory.h"
#include "sleep.h"
#include "sock_util.h"
#include "luma_config.h"
#include "csvc.h"
#include "menus/miscellaneous.h"

bool inputRedirectionEnabled = false;
Handle inputRedirectionThreadStartedEvent;

static MyThread inputRedirectionThread;
static u8 CTR_ALIGN(8) inputRedirectionThreadStack[0x4000];

MyThread *inputRedirectionCreateThread(void)
{
    if(R_FAILED(MyThread_Create(&inputRedirectionThread, inputRedirectionThreadMain, inputRedirectionThreadStack, 0x4000, 0x20, CORE_SYSTEM)))
        svcBreak(USERBREAK_PANIC);
    return &inputRedirectionThread;
}

//                       local hid,  local tsrd  localcprd,  localtswr,  localcpwr,  remote hid, remote ts,  remote circle
static u32 hidData[] = { 0x00000FFF, 0x02000000, 0x007FF7FF, 0x00000000, 0x00000000, 0x00000FFF, 0x02000000, 0x007FF7FF };
//                      remote ir
static u32 irData[] = { 0x80800081 }; // Default: C-Stick at the center, no buttons.

int inputRedirectionStartResult;

/* ------------------------------------------------------------------------------------------------
   Motion (accelerometer + gyroscope) redirection

   The hid module has a function (FUN_0010428c on 11.17.0-50) that reads the gyroscope over i2c::HID,
   normalizes the axes of the chip fitted in this console (byte swap, axis order, sign; [r4+6] selects the
   chip variant) and stores 3 s16 to the output buffer in r1/r5. The caller then publishes that buffer in the
   shared memory gyroscope ring, and skips it when the function's result (r0) is negative.
   Every path through that function ends with `add sp, sp, #0xc ; ldmia sp!, {r4, r5, pc}`, at two
   places. We hook both: our stub (motionCodePatchFunc, see input_redirection_hooks.s) overwrites the
   output buffer with the redirected sample while motion packets keep arriving, so hid itself publishes
   the data, with its own timestamps, indices and events.

   The accelerometer goes through a different function (FUN_00106f58): it receives the samples read from the
   sensor (r1 = array of 3 s16 each, r2 = number of samples) and writes them into the accelerometer ring (8
   entries). We hook its entry, replace the samples with the redirected one, then run the displaced
   instructions and continue (motionAccelCodePatchFunc).

   Layout of motionData (read by the stub from the hid process):
       +0  u32  active (0 = leave the real sensors alone)
       +4  u32  reserved
       +24 u32  accel hook calls (counter, written by the hook)
       +28 u32  gyro hook calls (counter, written by the hook)
       +8  s16  accel[3]   in hid's output order: x, y, z
       +16 s16  gyro[3]    in hid's output order (the order of the shared memory ring entries): x (roll), z (yaw), y (pitch)
   ------------------------------------------------------------------------------------------------ */

#define MOTION_TIMEOUT_TICKS    (SYSCLOCK_ARM11 / 2) // 500ms without motion packets => release sensors

bool inputRedirectionMotionHookAvailable = false;      // gyroscope
bool inputRedirectionAccelHookAvailable = false;       // accelerometer (ring writer)
bool inputRedirectionAccelCallerHookAvailable = false; // accelerometer (caller of the ring writer)

// Words 6-11 are diagnostics written by the hooks: [6]/[7] samples replaced (accel/gyro), [8]/[9] times the accel/gyro
// stub was entered at all, [10] sample count of the last accel call, [11] the active word the accel stub last saw.
// [12]/[13]: same for the second accelerometer hook (in the caller of the ring writer).
static u32 CTR_ALIGN(8) motionData[16];
static s16 *const motionAccel = (s16 *)&motionData[2];
static s16 *const motionGyro = (s16 *)&motionData[4];
static u64 motionLastRxTick = 0;

static void Motion_Update(const u8 *data, u32 flags)
{
    flags &= INPUT_REDIRECTION_MOTION_ACCEL_VALID | INPUT_REDIRECTION_MOTION_GYRO_VALID;
    if(flags == 0)
        return; // Nothing valid in this packet: don't (re)activate anything

    if(flags & INPUT_REDIRECTION_MOTION_ACCEL_VALID)
        memcpy(motionAccel, data, 6);

    if(flags & INPUT_REDIRECTION_MOTION_GYRO_VALID)
    {
        s16 g[3];
        memcpy(g, data + 6, 6);     // wire order: x(roll), y(pitch), z(yaw)
        motionGyro[0] = g[0];       // hid order:  x(roll), z(yaw), y(pitch)
        motionGyro[1] = g[2];
        motionGyro[2] = g[1];
        // hid's caller treats -32768 specially (cmn r2, #0x8000), so never send it
        for(u32 i = 0; i < 3; i++)
            if(motionGyro[i] == -32768)
                motionGyro[i] = -32767;
    }

    motionLastRxTick = svcGetSystemTick();
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 5" :: "r"(0) : "memory"); // DMB: samples before the flags
    motionData[0] = flags; // a sensor missing from the latest packet goes back to the real hardware
}

void InputRedirection_GetMotionDiagnostics(u32 out[8])
{
    out[6] = motionData[12]; // accel caller hook entered
    out[7] = motionData[13]; // accel caller hook replaced samples
    out[0] = motionData[7];  // gyro samples replaced
    out[1] = motionData[6];  // accel samples replaced
    out[2] = motionData[9];  // gyro stub entered
    out[3] = motionData[8];  // accel stub entered
    out[4] = motionData[10]; // sample count of the last accel call
    out[5] = motionData[11]; // active word seen by the last accel call
}

// Called every iteration of the receive loop
static void Motion_Tick(void)
{
    if(motionData[0] != 0 && svcGetSystemTick() - motionLastRxTick > MOTION_TIMEOUT_TICKS)
        motionData[0] = 0; // sender stopped sending motion: hand the sensors back to the hardware
}



void inputRedirectionThreadMain(void)
{
    Result res = 0;
    inputRedirectionStartResult = 0;

    res = miniSocInit();
    if(R_FAILED(res))
    {
        // Socket services broken
        inputRedirectionStartResult = res;

        miniSocExit();
        // Still signal the event
        svcSignalEvent(inputRedirectionThreadStartedEvent);
        return;
    }

    int sock = socSocket(AF_INET, SOCK_DGRAM, 0);
    u32 tries = 15;
    while(sock == -1 && --tries > 0)
    {
        svcSleepThread(100 * 1000 * 1000LL);
        sock = socSocket(AF_INET, SOCK_DGRAM, 0);
    }

    if (sock < -10000 || tries == 0) {
        // Socket services broken
        inputRedirectionStartResult = -1;

        miniSocExit();
        // Still signal the event
        svcSignalEvent(inputRedirectionThreadStartedEvent);
        return;
    }

    struct sockaddr_in saddr;
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(4950);
    saddr.sin_addr.s_addr = socGethostid();
    res = socBind(sock, (struct sockaddr*)&saddr, sizeof(struct sockaddr_in));
    if(res != 0)
    {
        socClose(sock);
        miniSocExit();
        inputRedirectionStartResult = res;

        // Still signal the event
        svcSignalEvent(inputRedirectionThreadStartedEvent);
        return;
    }

    inputRedirectionEnabled = true;
    svcSignalEvent(inputRedirectionThreadStartedEvent);

    u32 *hidDataPhys = PA_FROM_VA_PTR(hidData);
    hidDataPhys += 5; // skip to +20

    u32 *irDataPhys = PA_FROM_VA_PTR(irData);

    char buf[INPUT_REDIRECTION_PACKET_MOTION_SIZE];
    u32 oldSpecialButtons = 0, specialButtons = 0;
    while(inputRedirectionEnabled && !preTerminationRequested)
    {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;
        pfd.revents = 0;

        if (Sleep__Status())
        {
            while (!Wifi__IsConnected()
                    && inputRedirectionEnabled && !preTerminationRequested)
                svcSleepThread(1000000000ULL);
        }

        int pollres = socPoll(&pfd, 1, 10);
        if(pollres > 0 && (pfd.revents & POLLIN))
        {
            int n = socRecvfrom(sock, buf, sizeof(buf), 0, NULL, 0);
            if(n < 0)
                break;
            else if(n < 12)
                continue;

            memcpy(hidDataPhys, buf, 12);
            if(n >= 20)
            {
                memcpy(irDataPhys, buf + 12, 4);

                oldSpecialButtons = specialButtons;
                memcpy(&specialButtons, buf + 16, 4);

                if(!(oldSpecialButtons & 1) && (specialButtons & 1)) // HOME button pressed
                    srvPublishToSubscriber(0x204, 0);
                else if((oldSpecialButtons & 1) && !(specialButtons & 1)) // HOME button released
                    srvPublishToSubscriber(0x205, 0);

                if(!(oldSpecialButtons & 2) && (specialButtons & 2)) // POWER button pressed
                    srvPublishToSubscriber(0x202, 0);

                if(!(oldSpecialButtons & 4) && (specialButtons & 4)) // POWER button held long
                    srvPublishToSubscriber(0x203, 0);
            }

            if(n >= INPUT_REDIRECTION_PACKET_MOTION_SIZE)
            {
                u32 motionFlags;
                memcpy(&motionFlags, buf + 32, 4);
                Motion_Update((const u8 *)buf + 20, motionFlags);
            }
        }
        else if(pollres < -10000)
            break;

        Motion_Tick();
    }

    motionData[0] = 0;
    inputRedirectionEnabled = false;
    struct linger linger;
    linger.l_onoff = 1;
    linger.l_linger = 0;

    socSetsockopt(sock, SOL_SOCKET, SO_LINGER, &linger, sizeof(struct linger));
    socClose(sock);

    miniSocExit();
}

void hidCodePatchFunc(void);
void irCodePatchFunc(void);
void motionCodePatchFunc(void);
void motionAccelCodePatchFunc(void);
void motionAccelCallerCodePatchFunc(void);

static Result InputRedirection_DoUndoIrPatches(Handle processHandle, bool doPatch)
{
    static u32* hookLoc = NULL;
    static u32* syncLoc = NULL;
    static u32* cppFlagLoc = NULL;
    static u32  origIrSync = 0;
    static u32  origCppFlag = 0;

    static bool patchPrepared = false;

    static u32  irOrigReadingCode[5] = {
        0xE5940000, // ldr r0, [r4]
        0xE1A01005, // mov r1, r5
        0xE3A03005, // mov r3, #5
        0xE3A02011, // mov r2, #17
        0x00000000  // (bl i2c_read_raw goes here)
    };

    static u32  irHook[] = {
        0xE5940000, // ldr r0, [r4]
        0xE1A01005, // mov r1, r5
        0xE59FC000, // ldr r12, [pc] (actually +8)
        0xE12FFF3C, // blx r12
        0x00000000  // irCodePhys goes here
    };

    static u32  syncHookCode[] = {
        0xE5900000, // ldr r0, [r0]
        0xEF000024, // svc 0x24
        0xE3A00000, // mov r0, #0
        0xE51FF004, // ldr pc, [pc, #-4]
        0x00000000, // (return address goes here)
    };

    // Find offsets for required patches
    s64     startAddress, textTotalRoundedSize, rodataTotalRoundedSize, dataTotalRoundedSize;
    u32     totalSize;
    Result  res;

    svcGetProcessInfo(&textTotalRoundedSize, processHandle, 0x10002); // only patch .text + .data
    svcGetProcessInfo(&rodataTotalRoundedSize, processHandle, 0x10003);
    svcGetProcessInfo(&dataTotalRoundedSize, processHandle, 0x10004);

    totalSize = (u32)(textTotalRoundedSize + rodataTotalRoundedSize + dataTotalRoundedSize);

    svcGetProcessInfo(&startAddress, processHandle, 0x10005);
    res = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, processHandle, (u32) startAddress, totalSize, 0);

    if(R_SUCCEEDED(res) && !patchPrepared)
    {
        static const u32 irOrigWaitSyncCode[] = {
            0xEF000024, // svc 0x24 (WaitSynchronization)
            0xE1B01FA0, // movs r1, r0, lsr#31
            0xE1A0A000, // mov r10, r0
        }, irOrigWaitSyncCodeOld[] = {
            0xE0AC6000, // adc r6, r12, r0
            0xE5D70000, // ldrb r0, [r7]
        }; // pattern for 8.1

        static const u32 irOrigCppFlagCode[] = {
            0xE3550000, // cmp r5, #0
            0xE3A0B080, // mov r11, #0x80
        };

        u32 irDataPhys = (u32)PA_FROM_VA_PTR(irData);
        u32 irCodePhys = (u32)PA_FROM_VA_PTR(&irCodePatchFunc);

        u32 *off = (u32 *)memsearch((u8 *)0x00100000, &irOrigReadingCode, totalSize, sizeof(irOrigReadingCode) - 4);
        if(off == NULL)
        {
            svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
            return -1;
        }

        u32 *off2 = (u32 *)memsearch((u8 *)0x00100000, &irOrigWaitSyncCode, totalSize, sizeof(irOrigWaitSyncCode));
        if(off2 == NULL)
        {
            off2 = (u32 *)memsearch((u8 *)0x00100000, &irOrigWaitSyncCodeOld, totalSize, sizeof(irOrigWaitSyncCodeOld));
            if(off2 == NULL)
            {
                svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
                return -2;
            }
        }

        u32 *off3 = (u32 *)memsearch((u8 *)0x00100000, &irOrigCppFlagCode, totalSize, sizeof(irOrigCppFlagCode));
        if(off3 == NULL)
        {
            svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
            return -3;
        }

        origIrSync = *off2;
        origCppFlag = *off3;

        *(void **)(irCodePhys + 8) = decodeArmBranch(off + 4);
        *(void **)(irCodePhys + 12) = (void*)irDataPhys;

        irHook[4] = irCodePhys;
        irOrigReadingCode[4] = off[4]; // Copy the branch.
        syncHookCode[4] = (u32)off2 + 4; // Hook return address

        hookLoc = PA_FROM_VA_PTR(off);
        syncLoc = PA_FROM_VA_PTR(off2);
        cppFlagLoc = PA_FROM_VA_PTR(off3);

        patchPrepared = true;
    }

    if (R_SUCCEEDED(res))
    {
        if (doPatch)
        {
            memcpy(hookLoc, &irHook, sizeof(irHook));

            // We keep the WaitSynchronization1 to avoid general slowdown because of the high cpu load
            if (*syncLoc == 0xEF000024) // svc 0x24 (WaitSynchronization)
            {
                syncLoc[-1] = 0xE51FF004;
                syncLoc[0] = (u32)PA_FROM_VA_PTR(&syncHookCode);
            }
            else
            {
                // This "NOP"s out a WaitSynchronisation1 (on the event bound to the 'IR' interrupt) or the check of a previous one
                *syncLoc = 0xE3A00000; // mov r0, #0
            }

            // This NOPs out a flag check in ir:user's CPP emulation
            *cppFlagLoc = 0xE3150000; // tst r5, #0
        }
        else
        {
            memcpy(hookLoc, irOrigReadingCode, sizeof(irOrigReadingCode));

            if (*syncLoc == 0xE3A00000)
                *syncLoc = origIrSync;
            else
            {
                syncLoc[-1] = 0xE5900000; // ldr r0, [r0]
                syncLoc[0] = 0xEF000024; // svc 0x24
            }

            *cppFlagLoc = origCppFlag;
        }
    }

    svcInvalidateEntireInstructionCache();
    svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);

    return res;
}

static Result InputRedirection_DoUndoHidPatches(Handle processHandle, bool doPatches)
{
    static const u32 hidOrigRegisterAndValue[] = { 0x1EC46000, 0x4001 };
    static const u32 hidOrigCode[] = {
        0xE92D4070, // push {r4-r6, lr}
        0xE1A05001, // mov  r5, r1
        0xEE1D4F70, // mrc  p15, 0, r4, c13, c0, 3
        0xE3A01801, // mov  r1, #0x10000
        0xE5A41080, // str  r1, [r4,#0x80]!
    };

    // Prologue of the hid function reading one motion sensor over i2c::HID, and its two identical exits
    static const u32 motionFuncPrologue[] = {
        0xE92D4030, // stmdb sp!, {r4, r5, lr}
        0xE1A04000, // mov   r4, r0
        0xE5D00006, // ldrb  r0, [r0, #6]
        0xE24DD00C, // sub   sp, sp, #0xc
        0xE1A05001, // mov   r5, r1
        0xE3500002, // cmp   r0, #2
    };
    static const u32 motionOrigExit[2] = {
        0xE28DD00C, // add   sp, sp, #0xc
        0xE8BD8030, // ldmia sp!, {r4, r5, pc}
    };
    static const u32 motionExitOffsets[2] = { 0x7C, 0xD4 }; // from the function start (non-gyro/failure exit, gyro exit)

    // Accelerometer: hid function (FUN_00106f58 on 11.17.0-50) that writes `count` samples of 3 s16 (r1 = samples,
    // r2 = count) into the 8 entries ring of a shared memory section (r0). We hook its entry and overwrite the
    // samples it is about to publish.
    static const u32 accelFuncPrologue[] = {
        0xE92D47F0, // stmdb sp!, {r4-r10, lr}
        0xE1A05000, // mov   r5, r0
        0xE2527000, // subs  r7, r2, #0
        0xE1A09001, // mov   r9, r1
        0xE5904010, // ldr   r4, [r0, #0x10]
        0xE3A06000, // mov   r6, #0
        0xC3A08000, // movgt r8, #0
    };
    static const u32 accelOrigEntry[2] = {
        0xE92D47F0, // stmdb sp!, {r4-r10, lr}
        0xE1A05000, // mov   r5, r0
    };
    static const u32 accelRingWrapInsn = 0xE3540007; // cmp r4, #7 (at +0x20): 8 entries ring

    // Accelerometer, second hook: the function that reads the sensor (FUN_00105db8) builds the final sample at
    // [sp+0x18] (calibrated, axes reordered), calls the ring writer with it, then stores the raw sample at [sp] in the
    // "latest value" fields. We replace `ldr r0, [r4, #0x24] ; bl ringWriter` (right before the call) by a jump to a
    // stub that overwrites both samples, then does the displaced work and calls the ring writer.
    static const u32 accelCallerPattern[] = {
        0xE1DD00B8, // ldrh  r0, [sp, #8]
        0xE3A02001, // mov   r2, #1
        0xE28D1018, // add   r1, sp, #0x18
        0xE2600000, // rsb   r0, r0, #0
        0xE1CD01B8, // strh  r0, [sp, #0x18]
        0xE1DD00BC, // ldrh  r0, [sp, #0xc]
        0xE1CD01BA, // strh  r0, [sp, #0x1a]
        0xE1DD00BA, // ldrh  r0, [sp, #0xa]
        0xE2600000, // rsb   r0, r0, #0
        0xE1CD01BC, // strh  r0, [sp, #0x1c]
    };
    static const u32 accelCallerLoadInsn = 0xE5940024; // ldr r0, [r4, #0x24] (word 10, then word 11 is the bl)

    static bool patchPrepared = false;
    static u32 *hidRegPatchOffsets[2];
    static u32 *hidPatchJumpLoc;
    static u32 *motionHookLocs[2];
    static bool motionHookFound = false;
    static u32 *accelHookLoc = NULL;
    static bool accelHookFound = false;
    static u32 *accelCallerLoc = NULL;
    static u32 accelCallerOrig[2];
    static bool accelCallerFound = false;

    // Find offsets for required patches
    s64     startAddress, textTotalRoundedSize, rodataTotalRoundedSize, dataTotalRoundedSize;
    u32     totalSize;
    Result  res;

    svcGetProcessInfo(&textTotalRoundedSize, processHandle, 0x10002); // only patch .text + .data
    svcGetProcessInfo(&rodataTotalRoundedSize, processHandle, 0x10003);
    svcGetProcessInfo(&dataTotalRoundedSize, processHandle, 0x10004);

    totalSize = (u32)(textTotalRoundedSize + rodataTotalRoundedSize + dataTotalRoundedSize);

    svcGetProcessInfo(&startAddress, processHandle, 0x10005);
    res = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, processHandle, (u32) startAddress, totalSize, 0);

    if (R_SUCCEEDED(res) && !patchPrepared)
    {
        u32 *off = (u32 *)memsearch((u8 *)0x00100000, &hidOrigRegisterAndValue, totalSize, sizeof(hidOrigRegisterAndValue));
        if(off == NULL)
        {
            svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
            return -1;
        }

        u32 *off2 = (u32 *)memsearch((u8 *)off + sizeof(hidOrigRegisterAndValue), &hidOrigRegisterAndValue, totalSize - ((u32)off - 0x00100000), sizeof(hidOrigRegisterAndValue));
        if(off2 == NULL)
        {
            svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
            return -2;
        }

        u32 *off3 = (u32 *)memsearch((u8 *)0x00100000, &hidOrigCode, totalSize, sizeof(hidOrigCode));
        if(off3 == NULL)
        {
            svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
            return -3;
        }

        hidRegPatchOffsets[0] = off;
        hidRegPatchOffsets[1] = off2;
        hidPatchJumpLoc = off3;

        // Motion hook is optional: if hid differs from the known layout, buttons/touch still work
        u32 *moff = (u32 *)memsearch((u8 *)0x00100000, &motionFuncPrologue, totalSize, sizeof(motionFuncPrologue));
        if(moff != NULL)
        {
            bool ok = true;
            for(u32 i = 0; i < 2; i++)
            {
                u32 *exitLoc = (u32 *)((u8 *)moff + motionExitOffsets[i]);
                if(exitLoc[0] != motionOrigExit[0] || exitLoc[1] != motionOrigExit[1])
                    ok = false;
                motionHookLocs[i] = exitLoc;
            }
            motionHookFound = ok;
        }
        inputRedirectionMotionHookAvailable = motionHookFound;

        // The gyroscope ring writer (32 entries) has the very same prologue as this one, and may come first in
        // the code: keep searching until the one with the 8 entries ring is found.
        u8 *accelSearchPos = (u8 *)0x00100000;
        u32 accelSearchSize = totalSize;
        while(accelSearchSize >= sizeof(accelFuncPrologue))
        {
            u32 *aoff = (u32 *)memsearch(accelSearchPos, &accelFuncPrologue, accelSearchSize, sizeof(accelFuncPrologue));
            if(aoff == NULL)
                break;

            if(aoff[8] == accelRingWrapInsn)
            {
                accelHookLoc = aoff;
                accelHookFound = true;
                break;
            }

            u8 *next = (u8 *)aoff + 4;
            accelSearchSize -= (u32)(next - accelSearchPos);
            accelSearchPos = next;
        }
        inputRedirectionAccelHookAvailable = accelHookFound;

        u32 *coff = (u32 *)memsearch((u8 *)0x00100000, &accelCallerPattern, totalSize, sizeof(accelCallerPattern));
        if(coff != NULL && coff[10] == accelCallerLoadInsn && (coff[11] & 0xFF000000) == 0xEB000000) // ldr r0 ; bl
        {
            accelCallerLoc = coff + 10;
            accelCallerOrig[0] = coff[10];
            accelCallerOrig[1] = coff[11];
            accelCallerFound = true;
        }
        inputRedirectionAccelCallerHookAvailable = accelCallerFound;

        patchPrepared = true;
    }

    if(R_SUCCEEDED(res))
    {
        if (doPatches)
        {
            u32 hidDataPhys = (u32)PA_FROM_VA_PTR(hidData);
            u32 hidCodePhys = (u32)PA_FROM_VA_PTR(&hidCodePatchFunc);
            u32 hidHook[] = {
                0xE59F3004, // ldr r3,  [pc, #4]
                0xE59FC004, // ldr r12, [pc, #4]
                0xE12FFF1C, // bx  r12
                hidDataPhys,
                hidCodePhys,
            };

            *hidRegPatchOffsets[0] = *hidRegPatchOffsets[1] = hidDataPhys;
            memcpy(hidPatchJumpLoc, &hidHook, sizeof(hidHook));

            if(motionHookFound)
            {
                u32 motionCodePhys = (u32)PA_FROM_VA_PTR(&motionCodePatchFunc);
                *(u32 *)(motionCodePhys + 4) = (u32)PA_FROM_VA_PTR(motionData);
                for(u32 i = 0; i < 2; i++)
                {
                    motionHookLocs[i][0] = 0xE51FF004; // ldr pc, [pc, #-4]
                    motionHookLocs[i][1] = motionCodePhys;
                }
            }

            if(accelHookFound)
            {
                u32 accelCodePhys = (u32)PA_FROM_VA_PTR(&motionAccelCodePatchFunc);
                *(u32 *)(accelCodePhys + 4) = (u32)PA_FROM_VA_PTR(motionData);
                *(u32 *)(accelCodePhys + 8) = (u32)accelHookLoc + 8; // hid's own address: back to the rest of the function
                accelHookLoc[0] = 0xE51FF004; // ldr pc, [pc, #-4]
                accelHookLoc[1] = accelCodePhys;
            }

            if(accelCallerFound)
            {
                u32 callerCodePhys = (u32)PA_FROM_VA_PTR(&motionAccelCallerCodePatchFunc);
                *(u32 *)(callerCodePhys + 4) = (u32)PA_FROM_VA_PTR(motionData);
                *(u32 *)(callerCodePhys + 8) = (u32)accelCallerLoc + 8;                 // after the bl
                *(u32 *)(callerCodePhys + 12) = (u32)decodeArmBranch(accelCallerLoc + 1); // the ring writer (the bl is still in place here)
                accelCallerLoc[0] = 0xE51FF004; // ldr pc, [pc, #-4]
                accelCallerLoc[1] = callerCodePhys;
            }
        }
        else
        {
            memcpy(hidRegPatchOffsets[0], &hidOrigRegisterAndValue, sizeof(hidOrigRegisterAndValue));
            memcpy(hidRegPatchOffsets[1], &hidOrigRegisterAndValue, sizeof(hidOrigRegisterAndValue));
            memcpy(hidPatchJumpLoc, &hidOrigCode, sizeof(hidOrigCode));

            if(motionHookFound)
            {
                for(u32 i = 0; i < 2; i++)
                    memcpy(motionHookLocs[i], motionOrigExit, sizeof(motionOrigExit));
            }

            if(accelHookFound)
                memcpy(accelHookLoc, accelOrigEntry, sizeof(accelOrigEntry));

            if(accelCallerFound)
                memcpy(accelCallerLoc, accelCallerOrig, sizeof(accelCallerOrig));
        }
    }

    svcInvalidateEntireInstructionCache();
    svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x00100000, totalSize);
    return res;
}

Result InputRedirection_Disable(s64 timeout)
{
    if(!inputRedirectionEnabled)
        return 0;

    Result res = InputRedirection_DoOrUndoPatches();
    if(R_FAILED(res))
        return res;

    inputRedirectionEnabled = false;
    res = MyThread_Join(&inputRedirectionThread, timeout);
    svcCloseHandle(inputRedirectionThreadStartedEvent);

    return res;
}

Result InputRedirection_DoOrUndoPatches(void)
{
    static bool hidPatched = false;
    static bool irPatched = false;

    Handle hidProcHandle = 0, irProcHandle = 0;

    // Prevent hid and ir from running, in any case

    svcKernelSetState(0x10000, 4);

    Result res = OpenProcessByName("hid", &hidProcHandle);
    if (R_FAILED(res))
        goto cleanup;

    res = OpenProcessByName("ir", &irProcHandle);
    if (R_FAILED(res))
        goto cleanup;

    if(R_SUCCEEDED(res))
    {
        res = InputRedirection_DoUndoHidPatches(hidProcHandle, !hidPatched);
        if (R_SUCCEEDED(res))
            hidPatched = !hidPatched;
    }

    if(R_SUCCEEDED(res) && GET_VERSION_MINOR(osGetKernelVersion()) >= 44)
    {
        res = InputRedirection_DoUndoIrPatches(irProcHandle, !irPatched);
        if (R_SUCCEEDED(res))
            irPatched = !irPatched;
        else if (!irPatched)
        {
            InputRedirection_DoUndoHidPatches(hidProcHandle, false);
            hidPatched = false;
        }
    }

cleanup:
    svcKernelSetState(0x10000, 4);

    svcCloseHandle(hidProcHandle);
    svcCloseHandle(irProcHandle);
    return res;
}


Result InputRedirection_Start(void)
{
    static volatile int busy = 0;

    if(inputRedirectionEnabled)
        return 0;

    if(__sync_lock_test_and_set(&busy, 1))
        return -1; // another thread (menu / auto-start) is already starting it

    for(u32 i = 6; i < 16; i++)
        motionData[i] = 0;

    Result res = InputRedirection_DoOrUndoPatches();
    if(R_SUCCEEDED(res))
    {
        res = svcCreateEvent(&inputRedirectionThreadStartedEvent, RESET_STICKY);
        if(R_SUCCEEDED(res))
        {
            inputRedirectionCreateThread();
            res = svcWaitSynchronization(inputRedirectionThreadStartedEvent, 10 * 1000 * 1000 * 1000LL);
            if(res == 0)
                res = (Result)inputRedirectionStartResult;

            if(res != 0)
            {
                svcCloseHandle(inputRedirectionThreadStartedEvent);
                inputRedirectionEnabled = false;
                // The thread exits by itself on failure: reap its handle so retries don't leak
                MyThread_Join(&inputRedirectionThread, 1000 * 1000 * 1000LL);
                InputRedirection_DoOrUndoPatches();
            }
            inputRedirectionStartResult = 0;
        }
    }

    if(res == 0)
        miscellaneousMenu.items[2].title = "Stop InputRedirection";

    __sync_lock_release(&busy);
    return res;
}

#define AUTOSTART_MAX_TRIES     5
#define AUTOSTART_POLL_NS       (2 * 1000 * 1000 * 1000LL)
#define AUTOSTART_RETRY_NS      (3 * 1000 * 1000 * 1000LL)

static MyThread inputRedirectionAutoStartThread;
static u8 CTR_ALIGN(8) inputRedirectionAutoStartThreadStack[0x2000];

MyThread *inputRedirectionAutoStartCreateThread(void)
{
    if(R_FAILED(MyThread_Create(&inputRedirectionAutoStartThread, inputRedirectionAutoStartThreadMain, inputRedirectionAutoStartThreadStack, sizeof(inputRedirectionAutoStartThreadStack), 0x30, CORE_SYSTEM)))
        return NULL;
    return &inputRedirectionAutoStartThread;
}

static bool autoStartShouldStop(void)
{
    return preTerminationRequested
        || inputRedirectionEnabled
        || !(lumaMcuConfig.flags & MCUCFG_FLAG_AUTO_INPUT_REDIRECTION); // user turned the option off meanwhile
}

static bool autoStartSystemReady(void)
{
    s64 dummyInfo;
    bool isN3DS = svcGetSystemInfo(&dummyInfo, 0x10001, 0) == 0;
    bool registered = false;

    if(R_FAILED(srvIsServiceRegistered(&registered, "soc:U")) || !registered)
        return false;

    if(isN3DS && (R_FAILED(srvIsServiceRegistered(&registered, "ir:rst")) || !registered))
        return false;

    return true;
}

void inputRedirectionAutoStartThreadMain(void)
{
    // 1) Wait until soc:U (and ir:rst on N3DS) exist and wifi is connected
    while(!autoStartShouldStop())
    {
        if(autoStartSystemReady() && Wifi__IsConnected())
            break;
        svcSleepThread(AUTOSTART_POLL_NS);
    }

    if(autoStartShouldStop())
        return;

    svcSleepThread(1000 * 1000 * 1000LL); // let the connection get an IP address

    // 2) Starting can fail (e.g. socket/IP not ready yet), so retry up to 5 times
    for(u32 attempt = 0; attempt < AUTOSTART_MAX_TRIES && !autoStartShouldStop(); attempt++)
    {
        if(InputRedirection_Start() == 0)
            return;

        svcSleepThread(AUTOSTART_RETRY_NS);
    }
}
