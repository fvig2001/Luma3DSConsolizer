/*
*   This file is part of Luma3DS
*   Copyright (C) 2023 Aurora Wright, TuxSH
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
#include "memory.h"
#include "fmt.h"
#include "luma_config.h"
#include "screen_filters.h"
#include "config_template_ini.h"
#include "ifile.h"
#include "menus/miscellaneous.h"
#include "menus/sysconfig.h"
#include "plugin/plgloader.h"

typedef struct CfgData {
    u16 formatVersionMajor, formatVersionMinor;

    u32 config, multiConfig, bootConfig;
    u32 splashDurationMsec;

    u64 hbldr3dsxTitleId;
    u32 rosalinaMenuCombo;
    u32 pluginLoaderFlags;
    s16 ntpTzOffetMinutes;

    ScreenFilter topScreenFilter;
    ScreenFilter bottomScreenFilter;

    u64 autobootTwlTitleId;
    u8 autobootCtrAppmemtype;
    bool autobootCtrUseNs;
} CfgData;

bool saveSettingsRequest = false;
LumaMcuConfig lumaMcuConfig = {
    .volumeSliderOverride = PCT_OVERRIDE_UNSET,
    .ledMasterBrightnessOverride = PCT_OVERRIDE_UNSET,
};

// Offset of LumaMcuConfig within the 200-byte MCU free register area (8 last bytes, non-checksummed data first)
#define LUMA_MCU_CONFIG_FREE_REG_OFFSET (200 - 8)

void LumaConfig_LoadMcuConfig(void)
{
    // Initial values provided by the bootloader (which reads them from the MCU)
    s64 out = 0;
    svcGetSystemInfo(&out, 0x10000, 7);
    lumaMcuConfig.volumeSliderOverride = (u8)out;
    svcGetSystemInfo(&out, 0x10000, 8);
    lumaMcuConfig.volumeSliderOverrideStereoBalance = (s8)out;
    svcGetSystemInfo(&out, 0x10000, 9);
    lumaMcuConfig.ledMasterBrightnessOverride = (u8)out;
    svcGetSystemInfo(&out, 0x10000, 0xA);
    lumaMcuConfig.flags = (u8)out;
}

Result LumaConfig_SaveMcuConfig(void)
{
    // Select the free register index, then write the data, in a single I2C transaction (so that this
    // doesn't race with other users of the free register area). This works because the register address
    // is auto-incremented after the index is written (0x60 -> 0x61), but not past 0x61 (instead, the free
    // register index is incremented)
    u8 buf[1 + sizeof(LumaMcuConfig)];
    buf[0] = LUMA_MCU_CONFIG_FREE_REG_OFFSET;
    memcpy(buf + 1, &lumaMcuConfig, sizeof(LumaMcuConfig));

    Result res = mcuHwcInit();
    if (R_SUCCEEDED(res))
    {
        res = MCUHWC_WriteRegister(0x60, buf, sizeof(buf));
        mcuHwcExit();
    }

    return res;
}

// Layout of the 8-byte Luma block in the MCU free register area, see arm9 CfgDataMcu
#define LUMA_MCU_CFG_SIZE               8
#define LUMA_MCU_CFG_OFF_LUMA_VERSION   4   // u16, checksummed
#define LUMA_MCU_CFG_OFF_BOOTCFG        6   // u8, checksummed
#define LUMA_MCU_CFG_OFF_CHECKSUM       7   // u8

// Bits of the boot config, see BOOTCFG_* in arm9/source/config.h
#define LUMA_BOOTCFG_NAND_BIT           BIT(0)
#define LUMA_BOOTCFG_EMUINDEX_SHIFT     1
#define LUMA_BOOTCFG_EMUINDEX_MASK      (3u << LUMA_BOOTCFG_EMUINDEX_SHIFT)
#define LUMA_BOOTCFG_NOFORCEFLAG_BIT    BIT(3)

static u8 LumaConfig_ComputeMcuChecksum(const u8 *data)
{
    // Same as computeConfigMcuChecksum in arm9/source/config.c
    u8 checksum = 0;
    for (u32 i = LUMA_MCU_CFG_OFF_LUMA_VERSION; i < LUMA_MCU_CFG_OFF_CHECKSUM; i++)
        checksum += data[i];
    return ~checksum;
}

Result LumaConfig_SetNextBootNand(bool useEmuNand, u32 emuNandIndex)
{
    u8 data[LUMA_MCU_CFG_SIZE];
    u8 buf[1 + LUMA_MCU_CFG_SIZE];

    // EmuNAND requires Luma3DS to have been launched from the SD card (the arm9 loader forces SysNAND otherwise)
    if (useEmuNand)
    {
        s64 out = 0;
        svcGetSystemInfo(&out, 0x10000, 0x203);
        if (!(bool)out)
            return -2;
    }

    Result res = mcuHwcInit();
    if (R_FAILED(res))
        return res;

    // Select the free register index, then read the whole Luma block
    u8 index = LUMA_MCU_CONFIG_FREE_REG_OFFSET;
    res = MCUHWC_WriteRegister(0x60, &index, 1);
    if (R_SUCCEEDED(res))
        res = MCUHWC_ReadRegister(0x61, data, sizeof(data));

    // Refuse to touch data that isn't valid (the arm9 loader would discard it anyway)
    if (R_SUCCEEDED(res) && LumaConfig_ComputeMcuChecksum(data) != data[LUMA_MCU_CFG_OFF_CHECKSUM])
        res = -1;

    if (R_SUCCEEDED(res))
    {
        u8 bootCfg = data[LUMA_MCU_CFG_OFF_BOOTCFG];

        // Make sure the arm9 loader forces these options on the next MCU reboot (it doesn't if the no-force flag is set)
        bootCfg &= ~(LUMA_BOOTCFG_NAND_BIT | LUMA_BOOTCFG_EMUINDEX_MASK | LUMA_BOOTCFG_NOFORCEFLAG_BIT);
        if (useEmuNand)
            bootCfg |= LUMA_BOOTCFG_NAND_BIT | ((emuNandIndex & 3) << LUMA_BOOTCFG_EMUINDEX_SHIFT);

        data[LUMA_MCU_CFG_OFF_BOOTCFG] = bootCfg;
        data[LUMA_MCU_CFG_OFF_CHECKSUM] = LumaConfig_ComputeMcuChecksum(data);

        // Write index + data in a single transaction (see LumaConfig_SaveMcuConfig)
        buf[0] = LUMA_MCU_CONFIG_FREE_REG_OFFSET;
        memcpy(buf + 1, data, sizeof(data));
        res = MCUHWC_WriteRegister(0x60, buf, sizeof(buf));
    }

    mcuHwcExit();
    return res;
}

void LumaConfig_SetMcuConfigFlags(u8 mask, u8 value)
{
    u8 newFlags = (lumaMcuConfig.flags & ~mask) | (value & mask);
    if (newFlags != lumaMcuConfig.flags)
    {
        lumaMcuConfig.flags = newFlags;
        LumaConfig_SaveMcuConfig();
    }
}

#define CONSOLIZER_CONFIG_FLAGS_MASK    MCUCFG_FLAG_AUTO_INPUT_REDIRECTION

static bool consolizerConfigChangedByUser = false;

static Result LumaConfig_OpenConsolizerConfig(IFile *file, u32 flags)
{
    s64 out = 0;
    svcGetSystemInfo(&out, 0x10000, 0x203);
    FS_ArchiveID archiveId = (bool)out ? ARCHIVE_SDMC : ARCHIVE_NAND_RW;

    return IFile_Open(file, archiveId, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, "/luma/consolizer.bin"), flags);
}

static void LumaConfig_WriteConsolizerConfig(void)
{
    IFile file;
    u64 total;
    u8 flags = lumaMcuConfig.flags & CONSOLIZER_CONFIG_FLAGS_MASK;

    if (R_SUCCEEDED(LumaConfig_OpenConsolizerConfig(&file, FS_OPEN_CREATE | FS_OPEN_WRITE)))
    {
        IFile_Write(&file, &total, &flags, sizeof(flags), FS_WRITE_FLUSH);
        IFile_Close(&file);
    }
}

void LumaConfig_SaveConsolizerConfig(void)
{
    consolizerConfigChangedByUser = true;
    LumaConfig_WriteConsolizerConfig();
}

void LumaConfig_LoadConsolizerConfig(void)
{
    IFile file;
    u64 total = 0;
    u8 flags = 0;

    if (consolizerConfigChangedByUser)
        return;

    if (R_SUCCEEDED(LumaConfig_OpenConsolizerConfig(&file, FS_OPEN_READ)))
    {
        Result res = IFile_Read(&file, &total, &flags, sizeof(flags));
        IFile_Close(&file);
        if (R_SUCCEEDED(res) && total == sizeof(flags))
            LumaConfig_SetMcuConfigFlags(CONSOLIZER_CONFIG_FLAGS_MASK, flags);
    }
    else if (lumaMcuConfig.flags & CONSOLIZER_CONFIG_FLAGS_MASK)
        LumaConfig_WriteConsolizerConfig(); // setting made before this file existed
}

void LumaConfig_ConvertComboToString(char *out, u32 combo)
{
    static const char *keys[] = {
        "A", "B", "Select", "Start", "Right", "Left", "Up", "Down", "R", "L", "X", "Y",
        "?", "?",
        "ZL", "ZR",
        "?", "?", "?", "?",
        "Touch",
        "?", "?", "?",
        "CStick Right", "CStick Left", "CStick Up", "CStick Down",
        "CPad Right", "CPad Left", "CPad Up", "CPad Down",
    };

    char *outOrig = out;
    out[0] = 0;
    for(s32 i = 31; i >= 0; i--)
    {
        if(combo & (1 << i))
        {
            strcpy(out, keys[i]);
            out += strlen(keys[i]);
            *out++ = '+';
        }
    }

    if (out != outOrig)
        out[-1] = 0;
}

static size_t LumaConfig_SaveLumaIniConfigToStr(char *out, size_t outSize, const CfgData *cfg)
{
    char lumaVerStr[64];
    char lumaRevSuffixStr[16];
    char rosalinaMenuComboStr[128];

    const char *splashPosStr;
    const char *n3dsCpuStr;
    const char *autobootModeStr;

    s64 outInfo;
    svcGetSystemInfo(&outInfo, 0x10000, 0);
    u32 version = (u32)outInfo;

    svcGetSystemInfo(&outInfo, 0x10000, 1);
    u32 commitHash = (u32)outInfo;

    svcGetSystemInfo(&outInfo, 0x10000, 0x200);
    bool isRelease = (bool)outInfo;

    switch (MULTICONFIG(SPLASH)) {
        default: case 0: splashPosStr = "off"; break;
        case 1: splashPosStr = "before payloads"; break;
        case 2: splashPosStr = "after payloads"; break;
    }

    switch (MULTICONFIG(NEWCPU)) {
        default: case 0: n3dsCpuStr = "off"; break;
        case 1: n3dsCpuStr = "clock"; break;
        case 2: n3dsCpuStr = "l2"; break;
        case 3: n3dsCpuStr = "clock+l2"; break;
    }

    switch (MULTICONFIG(AUTOBOOTMODE)) {
        default: case 0: autobootModeStr = "off"; break;
        case 1: autobootModeStr = "3ds"; break;
        case 2: autobootModeStr = "dsi"; break;
    }

    if (GET_VERSION_REVISION(version) != 0) {
        snprintf(lumaVerStr, sizeof(lumaVerStr), "Luma3DS v%d.%d.%d", (int)GET_VERSION_MAJOR(version), (int)GET_VERSION_MINOR(version), (int)GET_VERSION_REVISION(version));
    } else {
        snprintf(lumaVerStr, sizeof(lumaVerStr), "Luma3DS v%d.%d", (int)GET_VERSION_MAJOR(version), (int)GET_VERSION_MINOR(version));
    }

    if (isRelease) {
        strcpy(lumaRevSuffixStr, "");
    } else {
        snprintf(lumaRevSuffixStr, sizeof(lumaRevSuffixStr), "-%08lx", (u32)commitHash);
    }

    LumaConfig_ConvertComboToString(rosalinaMenuComboStr, cfg->rosalinaMenuCombo);

    static const int pinOptionToDigits[] = { 0, 4, 6, 8 };
    int pinNumDigits = pinOptionToDigits[MULTICONFIG(PIN)];

    char topScreenFilterGammaStrs[3][32];
    char topScreenFilterContrastStrs[3][32];
    char bottomScreenFilterGammaStrs[3][32];
    char bottomScreenFilterContrastStrs[3][32];
    for (u32 ch = 0; ch < 3; ch++)
    {
        floatToString(topScreenFilterGammaStrs[ch], cfg->topScreenFilter.gamma[ch], 6, false);
        floatToString(topScreenFilterContrastStrs[ch], cfg->topScreenFilter.contrast[ch], 6, false);
        floatToString(bottomScreenFilterGammaStrs[ch], cfg->bottomScreenFilter.gamma[ch], 6, false);
        floatToString(bottomScreenFilterContrastStrs[ch], cfg->bottomScreenFilter.contrast[ch], 6, false);
    }

    int n = snprintf(
        out, outSize, (const char *)config_template_ini,
        lumaVerStr, lumaRevSuffixStr,

        (int)cfg->formatVersionMajor, (int)cfg->formatVersionMinor,
        (int)CONFIG(AUTOBOOTEMU), (int)CONFIG(LOADEXTFIRMSANDMODULES),
        (int)CONFIG(PATCHGAMES), (int)CONFIG(REDIRECTAPPTHREADS),
        (int)CONFIG(PATCHVERSTRING), (int)CONFIG(SHOWGBABOOT),

        1 + (int)MULTICONFIG(DEFAULTEMU), 4 - (int)MULTICONFIG(BRIGHTNESS),
        splashPosStr, (unsigned int)cfg->splashDurationMsec,
        pinNumDigits, n3dsCpuStr,
        autobootModeStr,

        cfg->hbldr3dsxTitleId, rosalinaMenuComboStr, (int)(cfg->pluginLoaderFlags & 1),
        (int)cfg->ntpTzOffetMinutes,

        (int)cfg->topScreenFilter.cct, (int)cfg->bottomScreenFilter.cct,
        topScreenFilterGammaStrs[0], topScreenFilterGammaStrs[1], topScreenFilterGammaStrs[2],
        bottomScreenFilterGammaStrs[0], bottomScreenFilterGammaStrs[1], bottomScreenFilterGammaStrs[2],
        topScreenFilterContrastStrs[0], topScreenFilterContrastStrs[1], topScreenFilterContrastStrs[2],
        bottomScreenFilterContrastStrs[0], bottomScreenFilterContrastStrs[1], bottomScreenFilterContrastStrs[2],
        (int)cfg->topScreenFilter.invert, (int)cfg->bottomScreenFilter.invert,

        cfg->autobootTwlTitleId, (int)cfg->autobootCtrAppmemtype, (int)cfg->autobootCtrUseNs,

        (int)CONFIG(PATCHUNITINFO), (int)CONFIG(ENABLEDSIEXTFILTER),
        (int)CONFIG(DISABLEARM11EXCHANDLERS), (int)CONFIG(ENABLESAFEFIRMROSALINA)
    );

    return n < 0 ? 0 : (size_t)n;
}

void LumaConfig_RequestSaveSettings(void) {
    saveSettingsRequest = true;
}

Result LumaConfig_SaveSettings(void)
{
    char inibuf[0x2000 + 0x400]; // eyeballed. TODO use #embed

    Result res;

    IFile file;
    u64 total;

    CfgData configData;

    u32 formatVersion;
    u32 config, multiConfig, bootConfig;
    u32 splashDurationMsec;

    u8 autobootCtrAppmemtype;
    bool autobootCtrUseNs;
    u64 autobootTwlTitleId;

    s64 out;
    bool isSdMode;

    svcGetSystemInfo(&out, 0x10000, 2);
    formatVersion = (u32)out;
    svcGetSystemInfo(&out, 0x10000, 3);
    config = (u32)out;
    svcGetSystemInfo(&out, 0x10000, 4);
    multiConfig = (u32)out;
    svcGetSystemInfo(&out, 0x10000, 5);
    bootConfig = (u32)out;
    svcGetSystemInfo(&out, 0x10000, 6);
    splashDurationMsec = (u32)out;

    svcGetSystemInfo(&out, 0x10000, 0x10);
    autobootTwlTitleId = (u64)out;
    svcGetSystemInfo(&out, 0x10000, 0x11);
    autobootCtrAppmemtype = (u8)out;
    svcGetSystemInfo(&out, 0x10000, 0x12);
    autobootCtrUseNs = (bool)out;

    svcGetSystemInfo(&out, 0x10000, 0x203);
    isSdMode = (bool)out;

    configData.formatVersionMajor = (u16)(formatVersion >> 16);
    configData.formatVersionMinor = (u16)formatVersion;
    configData.config = config;
    configData.multiConfig = multiConfig;
    configData.bootConfig = bootConfig;
    configData.splashDurationMsec = splashDurationMsec;
    configData.hbldr3dsxTitleId = Luma_SharedConfig->selected_hbldr_3dsx_tid;
    configData.rosalinaMenuCombo = menuCombo;
    configData.pluginLoaderFlags = PluginLoader__IsEnabled();
    configData.ntpTzOffetMinutes = (s16)lastNtpTzOffset;
    configData.topScreenFilter = topScreenFilter;
    configData.bottomScreenFilter = bottomScreenFilter;
    configData.autobootTwlTitleId = autobootTwlTitleId;
    configData.autobootCtrAppmemtype = autobootCtrAppmemtype;
    configData.autobootCtrUseNs = autobootCtrUseNs;

    size_t n = LumaConfig_SaveLumaIniConfigToStr(inibuf, sizeof(inibuf), &configData);

    // Output was truncated
    if (n >= sizeof(inibuf)) {
        __builtin_trap();
    }

    FS_ArchiveID archiveId = isSdMode ? ARCHIVE_SDMC : ARCHIVE_NAND_RW;
    if (n > 0)
        res = IFile_Open(&file, archiveId, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, "/luma/config.ini"), FS_OPEN_CREATE | FS_OPEN_WRITE);
    else
        res = -1;

    if(R_SUCCEEDED(res))
        res = IFile_SetSize(&file, n);
    if(R_SUCCEEDED(res))
        res = IFile_Write(&file, &total, inibuf, n, 0);
    IFile_Close(&file);

    return res;
}
