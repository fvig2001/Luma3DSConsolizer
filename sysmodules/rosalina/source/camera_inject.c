// Loads /luma/camera/camera.bin and shares it with the camera sysmodule,
// where the code.ips hook copies it into apps' buffers.
#include <3ds.h>
#include "camera_inject.h"
#include "csvc.h"
#include "draw.h"
#include "ifile.h"
#include "menu.h"
#include "process_patches.h"

#define CAM_LOCAL_VA    0x0C000000  // in Rosalina
#define CAM_REMOTE_VA   0x07000000  // in the camera process; the hook expects this
#define CAM_BLOCK_SIZE  0x000EC000  // header page + 400x240, 320x240, 640x480 YUYV
#define CAM_MAGIC       0x464D4143  // "CAMF"

static bool allocated = false, mapped = false;

static Result loadImage(const char **stage)
{
    Result res = 0;
    u32 tmp;
    vu32 *magic = (vu32 *)CAM_LOCAL_VA;

    if (!allocated)
    {
        *stage = "Memory allocation failed";
        res = svcControlMemoryEx(&tmp, CAM_LOCAL_VA, 0, CAM_BLOCK_SIZE, MEMOP_ALLOC | MEMOP_REGION_SYSTEM, MEMPERM_READ | MEMPERM_WRITE, true);
        if (R_FAILED(res)) return res;
        allocated = true;
    }

    *magic = 0; // the hook uses the real camera while we're writing
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, CAM_LOCAL_VA, 32);

    IFile file;
    u64 size = 0, total = 0;
    *stage = "Can't open /luma/camera/camera.bin";
    res = IFile_Open(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, "/luma/camera/camera.bin"), FS_OPEN_READ);
    if (R_FAILED(res)) return res;

    *stage = "camera.bin has the wrong size or can't be read";
    res = IFile_GetSize(&file, &size);
    if (R_SUCCEEDED(res) && size != CAM_BLOCK_SIZE) res = -1;
    if (R_SUCCEEDED(res)) res = IFile_Read(&file, &total, (void *)CAM_LOCAL_VA, CAM_BLOCK_SIZE);
    if (R_SUCCEEDED(res) && total != CAM_BLOCK_SIZE) res = -1;
    IFile_Close(&file);

    u32 fileMagic = *magic;
    *magic = 0;
    if (R_FAILED(res)) return res;
    if (fileMagic != CAM_MAGIC) { *stage = "camera.bin has a bad header"; return -1; }

    if (!mapped)
    {
        Handle cam;
        *stage = "Camera process not found";
        res = OpenProcessByName("camera", &cam);
        if (R_FAILED(res)) return res;

        *stage = "Mapping into the camera process failed";
        res = svcMapProcessMemoryEx(cam, CAM_REMOTE_VA, CUR_PROCESS_HANDLE, CAM_LOCAL_VA, CAM_BLOCK_SIZE, MAPEXFLAGS_PRIVATE);
        svcCloseHandle(cam);
        if (R_FAILED(res)) return res;
        mapped = true;
    }

    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, CAM_LOCAL_VA, CAM_BLOCK_SIZE);
    *magic = CAM_MAGIC; // publish last
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, CAM_LOCAL_VA, 32);
    *stage = "Image loaded";
    return 0;
}

static void showResult(const char *message, Result res)
{
    Draw_Lock();
    Draw_ClearFramebuffer();
    Draw_FlushFramebuffer();
    Draw_Unlock();

    do
    {
        Draw_Lock();
        Draw_DrawString(10, 10, COLOR_TITLE, "Camera image");
        Draw_DrawString(10, 30, COLOR_WHITE, message);
        Draw_DrawFormattedString(10, 40, COLOR_WHITE, "Result: 0x%08lx", (u32)res);
        Draw_DrawString(10, 60, COLOR_WHITE, "Press B to go back.");
        Draw_FlushFramebuffer();
        Draw_Unlock();
    }
    while (!(waitInput() & KEY_B) && !menuShouldExit);
}

void CameraInject_MenuLoad(void)
{
    const char *stage = "";
    Result res = loadImage(&stage);
    showResult(stage, res);
}

void CameraInject_MenuDisable(void)
{
    if (allocated)
    {
        *(vu32 *)CAM_LOCAL_VA = 0;
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, CAM_LOCAL_VA, 32);
    }
    showResult("Using the real camera", 0);
}
