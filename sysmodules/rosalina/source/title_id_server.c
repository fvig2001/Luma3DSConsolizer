/*
*   This file is part of Luma3DS
*
*   This program is free software: you can redistribute it and/or modify
*   it under the terms of the GNU General Public License as published by
*   the Free Software Foundation, either version 3 of the License, or
*   (at your option) any later version.
*/

/*
*   Protocol (UDP):
*     request:  4 bytes "TID?"
*     reply:   16 bytes "TID1", u32 status (0 = OK, 1 = no application), u64 title ID
*              (integers are little-endian)
*/

#include <3ds.h>
#include <arpa/inet.h>
#include <string.h>
#include "title_id_server.h"
#include "ifile.h"
#include "MyThread.h"
#include "menu.h"
#include "minisoc.h"
#include "pmdbgext.h"
#include "sleep.h"
#include "sock_util.h"

typedef struct TitleIdReply {
    char magic[4];
    u32 status;
    u64 titleId;
} TitleIdReply;

volatile bool titleIdServerEnabled = false;

static MyThread titleIdServerThread;
static u8 CTR_ALIGN(8) titleIdServerThreadStack[0x2000];
static Handle startedEvent;
static Result startResult;
static volatile int enableBusy = 0; // the menu and the auto-start thread can both start the server

static void titleIdServerThreadMain(void)
{
    Result res = miniSocInit();
    if (R_FAILED(res))
    {
        startResult = res;
        svcSignalEvent(startedEvent);
        return;
    }

    int sock = socSocket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(TITLE_ID_SERVER_PORT);
    saddr.sin_addr.s_addr = socGethostid();

    if (sock < 0 || socBind(sock, (struct sockaddr *)&saddr, sizeof(saddr)) != 0)
    {
        if (sock >= 0)
            socClose(sock);
        miniSocExit();
        startResult = -1;
        svcSignalEvent(startedEvent);
        return;
    }

    titleIdServerEnabled = true;
    svcSignalEvent(startedEvent);

    while (titleIdServerEnabled && !preTerminationRequested)
    {
        if (Sleep__Status())
        {
            while (!Wifi__IsConnected() && titleIdServerEnabled && !preTerminationRequested)
                svcSleepThread(1000 * 1000 * 1000LL);
        }

        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pollres = socPoll(&pfd, 1, 100);
        if (pollres < -10000)
            break;
        if (pollres <= 0 || !(pfd.revents & POLLIN))
            continue;

        char request[4];
        struct sockaddr_in client;
        socklen_t clientLen = sizeof(client);
        int n = socRecvfrom(sock, request, sizeof(request), 0, (struct sockaddr *)&client, &clientLen);
        if (n < 0)
            break;
        if (n != 4 || memcmp(request, "TID?", 4) != 0)
            continue;

        TitleIdReply reply = { { 'T', 'I', 'D', '1' }, 1, 0 };
        FS_ProgramInfo programInfo;
        u32 pid, launchFlags;
        if (R_SUCCEEDED(PMDBG_GetCurrentAppInfo(&programInfo, &pid, &launchFlags)))
        {
            reply.status = 0;
            reply.titleId = programInfo.programId;
        }

        socSendto(sock, &reply, sizeof(reply), 0, (struct sockaddr *)&client, clientLen);
    }

    titleIdServerEnabled = false;
    socClose(sock);
    miniSocExit();
}

Result TitleIdServer_Disable(s64 timeout)
{
    titleIdServerEnabled = false;
    if (titleIdServerThread.handle == 0)
        return 0;
    return MyThread_Join(&titleIdServerThread, timeout);
}

static Result TitleIdServer_Start(void)
{
    // Reap a previous thread that may have exited on a socket error
    Result res = TitleIdServer_Disable(5 * 1000 * 1000 * 1000LL);
    if (res != 0)
        return res;

    res = svcCreateEvent(&startedEvent, RESET_STICKY);
    if (R_FAILED(res))
        return res;

    startResult = 0;
    res = MyThread_Create(&titleIdServerThread, titleIdServerThreadMain,
                          titleIdServerThreadStack, sizeof(titleIdServerThreadStack), 0x20, CORE_SYSTEM);
    if (R_SUCCEEDED(res))
    {
        res = svcWaitSynchronization(startedEvent, 10 * 1000 * 1000 * 1000LL);
        if (res == 0)
            res = startResult;
    }

    svcCloseHandle(startedEvent);
    return res;
}

Result TitleIdServer_Enable(void)
{
    if (titleIdServerEnabled)
        return 0;
    if (__sync_lock_test_and_set(&enableBusy, 1))
        return -1;

    Result res = TitleIdServer_Start();
    __sync_lock_release(&enableBusy);
    return res;
}

// Stored in a file, as there is no free bit left in the MCU settings
bool titleIdAutoStart = false;

static Result openAutoStartFile(IFile *file, u32 flags)
{
    s64 isSdMode = 0;
    svcGetSystemInfo(&isSdMode, 0x10000, 0x203);
    return IFile_Open(file, isSdMode ? ARCHIVE_SDMC : ARCHIVE_NAND_RW, fsMakePath(PATH_EMPTY, ""),
                      fsMakePath(PATH_ASCII, "/luma/title_id_autostart.bin"), flags);
}

void TitleIdServer_LoadAutoStart(void)
{
    IFile file;
    u64 total = 0;
    u8 value = 0;
    if (R_FAILED(openAutoStartFile(&file, FS_OPEN_READ)))
        return;
    titleIdAutoStart = R_SUCCEEDED(IFile_Read(&file, &total, &value, 1)) && total == 1 && value == 1;
    IFile_Close(&file);
}

void TitleIdServer_SetAutoStart(bool enabled)
{
    IFile file;
    u64 total = 0;
    u8 value = enabled ? 1 : 0;
    if (R_FAILED(openAutoStartFile(&file, FS_OPEN_CREATE | FS_OPEN_WRITE)))
        return;
    if (R_SUCCEEDED(IFile_Write(&file, &total, &value, 1, FS_WRITE_FLUSH)))
        titleIdAutoStart = enabled;
    IFile_Close(&file);
}
