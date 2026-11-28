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

   Unlike buttons/touch/circle pad, there is no hook in the hid module for motion data. Instead we map
   the page of the hid process that holds the HID shared memory into Rosalina and write sensor samples
   into the accelerometer (+0x108) and gyroscope (+0x158) ring buffers ourselves, the same way the hid
   module does (tick, previous tick, index, current entry, ring entries).

   Injection only happens while the sender keeps sending motion packets; when they stop for a while,
   we stop writing and the real sensors are used again.
   ------------------------------------------------------------------------------------------------ */

#define HIDSHM_ACCEL_OFF        0x108
#define HIDSHM_GYRO_OFF         0x158
#define HIDSHM_ACCEL_ENTRIES    8
#define HIDSHM_GYRO_ENTRIES     32
#define HIDSHM_RING_HDR         0x20    // ticks (2x8), index (+0x10), current entry (+0x18), ring (+0x20)
#define HIDSHM_ENTRY_SIZE       6

#define MOTION_WINDOW_VA        0x00300000  // must not collide with the 0x00100000 window used by the patches
#define MOTION_TIMEOUT_TICKS    (SYSCLOCK_ARM11 / 2) // 500ms without motion packets => release sensors

static Handle motionHidProc = 0;
static u8 *motionShm = NULL;
static s16 motionAccel[3];          // x, y, z   (memory order)
static s16 motionGyro[3];           // x, z, y   (memory order of libctru's angularRate: roll, yaw, pitch)
static bool motionAccelValid = false, motionGyroValid = false;
static u64 motionLastRxTick = 0;

static bool Motion_LooksLikeHidShm(const u8 *p)
{
    // Every ring has a small "last written index", and the hid module has already written ticks by the time we run.
    const u32 *w = (const u32 *)p;
    u64 padTick = *(const u64 *)p;
    return padTick != 0
        && w[0x10 / 4] < 8                                   // pad index
        && w[(0xA8 + 0x10) / 4] < 8                          // touch index
        && w[(HIDSHM_ACCEL_OFF + 0x10) / 4] < HIDSHM_ACCEL_ENTRIES
        && w[(HIDSHM_GYRO_OFF + 0x10) / 4] < HIDSHM_GYRO_ENTRIES;
}

static bool Motion_Map(void)
{
    if(motionShm != NULL)
        return true;

    if(motionHidProc == 0 && R_FAILED(OpenProcessByName("hid", &motionHidProc)))
        return false;

    // Look for a one-page SHARED region in hid that looks like the HID shared memory.
    u32 addr = 0x00100000;
    while(addr < 0x40000000)
    {
        MemInfo mi;
        PageInfo pi;
        if(R_FAILED(svcQueryProcessMemory(&mi, &pi, motionHidProc, addr)))
            break;

        if(mi.state == MEMSTATE_SHARED && mi.size >= 0x1000 && (mi.perm & MEMPERM_READ))
        {
            if(R_SUCCEEDED(svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, MOTION_WINDOW_VA, motionHidProc, mi.base_addr, 0x1000, 0)))
            {
                if(Motion_LooksLikeHidShm((u8 *)MOTION_WINDOW_VA))
                {
                    motionShm = (u8 *)MOTION_WINDOW_VA;
                    return true;
                }
                svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, MOTION_WINDOW_VA, 0x1000);
            }
        }

        u32 next = mi.base_addr + mi.size;
        if(next <= addr)
            break;
        addr = next;
    }

    return false;
}

static void Motion_Unmap(void)
{
    if(motionShm != NULL)
    {
        svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, MOTION_WINDOW_VA, 0x1000);
        motionShm = NULL;
    }
    if(motionHidProc != 0)
    {
        svcCloseHandle(motionHidProc);
        motionHidProc = 0;
    }
    motionAccelValid = motionGyroValid = false;
}

static void Motion_WriteRing(u32 sectionOff, u32 numEntries, const s16 sample[3])
{
    u8 *sec = motionShm + sectionOff;
    vu32 *words = (vu32 *)sec;

    u32 idx = words[4];                 // +0x10: index last written by hid
    if(idx >= numEntries)
        idx = 0;
    idx = (idx + 1) % numEntries;

    u64 now = svcGetSystemTick();
    u64 prev = ((u64)words[1] << 32) | words[0];
    if(now == prev)
        now++; // libctru ignores the section if tick == previous tick

    s16 *entry = (s16 *)(sec + HIDSHM_RING_HDR + idx * HIDSHM_ENTRY_SIZE);
    s16 *cur = (s16 *)(sec + 0x18);
    for(u32 i = 0; i < 3; i++)
        entry[i] = cur[i] = sample[i];

    words[2] = words[0]; words[3] = words[1];       // previous tick
    words[0] = (u32)now; words[1] = (u32)(now >> 32);
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 5" :: "r"(0) : "memory"); // DMB: data before index
    words[4] = idx;
}

static void Motion_Update(const u8 *data, u32 flags)
{
    if(flags & INPUT_REDIRECTION_MOTION_ACCEL_VALID)
    {
        memcpy(motionAccel, data, 6);
        motionAccelValid = true;
    }
    if(flags & INPUT_REDIRECTION_MOTION_GYRO_VALID)
    {
        s16 g[3];
        memcpy(g, data + 6, 6);     // wire order: x(roll), y(pitch), z(yaw)
        motionGyro[0] = g[0];       // memory order: x(roll), z(yaw), y(pitch)
        motionGyro[1] = g[2];
        motionGyro[2] = g[1];
        motionGyroValid = true;
    }
    motionLastRxTick = svcGetSystemTick();
}

// Called every iteration of the receive loop (<= ~100Hz)
static void Motion_Tick(void)
{
    if(!motionAccelValid && !motionGyroValid)
        return;

    u64 now = svcGetSystemTick();
    if(now - motionLastRxTick > MOTION_TIMEOUT_TICKS)
    {
        // Sender went away/stopped sending motion: hand sensors back to the hardware
        motionAccelValid = motionGyroValid = false;
        return;
    }

    if(!Motion_Map())
        return;

    // Keep our sample on top of whatever the real sensor wrote: rewrite at the loop rate
    if(motionAccelValid)
        Motion_WriteRing(HIDSHM_ACCEL_OFF, HIDSHM_ACCEL_ENTRIES, motionAccel);
    if(motionGyroValid)
        Motion_WriteRing(HIDSHM_GYRO_OFF, HIDSHM_GYRO_ENTRIES, motionGyro);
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

    Motion_Unmap();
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

    static bool patchPrepared = false;
    static u32 *hidRegPatchOffsets[2];
    static u32 *hidPatchJumpLoc;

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
        }
        else
        {
            memcpy(hidRegPatchOffsets[0], &hidOrigRegisterAndValue, sizeof(hidOrigRegisterAndValue));
            memcpy(hidRegPatchOffsets[1], &hidOrigRegisterAndValue, sizeof(hidOrigRegisterAndValue));
            memcpy(hidPatchJumpLoc, &hidOrigCode, sizeof(hidOrigCode));
        }
    }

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
