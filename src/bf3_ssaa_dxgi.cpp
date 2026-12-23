#include <windows.h>
#include <windowsx.h>
#include <intrin.h>
#include <dxgi1_5.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <string>
#include <algorithm>
#include "bf3_dlaa_ipc.h"

// ============================================================================
// BF3 / Venice Unleashed — v3.1 Native DX12 Tensor Core DLAA + Pre-HUD Jitter & MV Suite
// - Native 1080p @ 240/280Hz Exclusive Fullscreen + Zero-Copy x86<->x64 Native DX12 DLSS 4 DLAA
// - Frostbite 2 Pre-HUD Injection (3D world reconstructed before Scaleform/VEXT/Renoir UI)
// - Pipelined Sim/Render 10-Matrix fb::RenderView Halton(2,3) Subpixel Jitter + FP64 Depth MVs
// - Proactive Options->Video Freeze Shield (Outputless Adapter Filter + Mode List Deduplicator)
// - Optional >1080p Super-DLAA / SSAA with 5-Tap Catmull-Rom + Flip-Model Tearing Support
// ============================================================================

static HMODULE g_SelfModule = nullptr;
static HMODULE g_RealDxgi = nullptr;
static HMODULE g_D3dCompiler = nullptr;
static INIT_ONCE g_RealDxgiOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_ModInitOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_User32HooksOnce = INIT_ONCE_STATIC_INIT;
static volatile LONG g_CrtInitialized = 0;
static bool g_BypassProcess = false;
static LARGE_INTEGER g_QpcFreq = {};

typedef BOOLEAN (NTAPI *PFN_RtlDllShutdownInProgress)(void);
static PFN_RtlDllShutdownInProgress g_RtlDllShutdownInProgress = nullptr;

extern "C" FARPROC g_RealDxgiProcs[20] = { nullptr };

static const char* const kDxgiExportNames[19] = {
    "ApplyCompatResolutionQuirking",
    "CompatString",
    "CompatValue",
    "DXGIDumpJournal",
    "PIXBeginCapture",
    "PIXEndCapture",
    "PIXGetCaptureState",
    "SetAppCompatStringPointer",
    "UpdateHMDEmulationStatus",
    "CreateDXGIFactory1",
    "CreateDXGIFactory2",
    "CreateDXGIFactory",
    "DXGID3D10CreateDevice",
    "DXGID3D10CreateLayeredDevice",
    "DXGID3D10GetLayeredDeviceSize",
    "DXGID3D10RegisterLayers",
    "DXGIDeclareAdapterRemovalSupport",
    "DXGIGetDebugInterface1",
    "DXGIReportAdapterConfiguration"
};

// AAMode:
// 4 = Native DX12 DLSS 4 Transformer DLAA + Pre-HUD + CAS [Default]
// 2 = Engine-Level Pre-HUD Motion-Vector YCoCg TAA + Edge SMAA + CAS (In-Process)
// 1 = Directional Subpixel Edge SMAA + CAS
// 0 = FidelityFX CAS Only (or Pure SSAA + CAS)
// 3 = Raw Bypass (100% Vanilla Passthrough)
struct SsaaConfig {
    bool enabled = true;
    bool exposeVirtualResolutions = false;
    bool hideOutputlessAdapters = true;
    bool sanitizeModeList = true;
    bool dlssLdrSrgbInput = true;      // 1 = Feed post-tonemap sRGB [0,1] into DLSS LDR (NVIDIA spec), 0 = Feed linear [0,1]
    bool nearWeaponAttenuation = true; // 1 = Attenuate <0.52m MV when shared [0,1] depth lacks split weapon viewport
    int aaMode = 4;
    int dlssPreset = 11;        // 11 = DLSS 4 Transformer Preset K, 10 = Preset J, 5 = CNN Preset E
    int casPresetIdx = 2;       // 0 = 0%, 1 = 25%, 2 = 45%, 3 = 65%
    float casSharpness = 0.45f;
    bool showToast = true;
    int osdMode = 0;            // 0 = Hidden [Default, MSI Afterburner friendly], 1 = Persistent Top-Center, 2 = Persistent Top-Right
    bool nvDlssIndicator = false; // F7: Official NVIDIA nvngx_dlss.dll built-in __NGX_SHOW_INDICATOR=1024 watermark
    int toggleNvIndKey = VK_F7;
    int toggleOsdKey = VK_F8;
    int toggleAaKey = VK_F10;
    int toggleCasKey = VK_F11;
    wchar_t modDir[MAX_PATH] = { 0 };
    wchar_t iniPath[MAX_PATH] = { 0 };
    wchar_t logPath[MAX_PATH] = { 0 };
};

static SsaaConfig g_Cfg;
static const float kCasPresets[4] = { 0.00f, 0.25f, 0.45f, 0.65f };
static const int kAaCycleOrder[5] = { 4, 2, 1, 0, 3 };

static double GetQpcMs() {
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    if (g_QpcFreq.QuadPart <= 0) QueryPerformanceFrequency(&g_QpcFreq);
    return (g_QpcFreq.QuadPart > 0) ? ((double)now.QuadPart * 1000.0 / (double)g_QpcFreq.QuadPart) : (double)GetTickCount64();
}

static bool IsProcessShuttingDown() {
    return g_RtlDllShutdownInProgress && g_RtlDllShutdownInProgress() != FALSE;
}

static void WriteLog(const char* fmt, ...) {
    if (!g_Cfg.logPath[0] || InterlockedCompareExchange(&g_CrtInitialized, 0, 0) == 0) return;
    HANDLE hFile = CreateFileW(g_Cfg.logPath, FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char lineBuf[2048];
    int prefixLen = snprintf(lineBuf, sizeof(lineBuf), "[%02d:%02d:%02d.%03d][P:%lu] ",
                             st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
    if (prefixLen < 0) prefixLen = 0;
    if ((size_t)prefixLen < sizeof(lineBuf) - 2) {
        va_list args;
        va_start(args, fmt);
        int bodyLen = vsnprintf(lineBuf + prefixLen, sizeof(lineBuf) - (size_t)prefixLen - 2, fmt, args);
        va_end(args);
        if (bodyLen >= 0) {
            size_t total = (size_t)prefixLen + (size_t)bodyLen;
            if (total >= sizeof(lineBuf) - 2) total = sizeof(lineBuf) - 2;
            lineBuf[total++] = '\r';
            lineBuf[total++] = '\n';
            DWORD written = 0;
            WriteFile(hFile, lineBuf, (DWORD)total, &written, nullptr);
        }
    }
    CloseHandle(hFile);
}

static void SaveConfigIni() {
    if (!g_Cfg.iniPath[0]) return;
    wchar_t buf[32];
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.enabled ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"Enabled", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.exposeVirtualResolutions ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"ExposeVirtualResolutions", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.hideOutputlessAdapters ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"HideOutputlessAdapters", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.sanitizeModeList ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"SanitizeModeList", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.aaMode);
    WritePrivateProfileStringW(L"BF3_SSAA", L"AAMode", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.dlssPreset);
    WritePrivateProfileStringW(L"BF3_SSAA", L"DlssPreset", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.dlssLdrSrgbInput ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"DlssLdrSrgbInput", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.nearWeaponAttenuation ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"NearWeaponAttenuation", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%.2f", g_Cfg.casSharpness);
    WritePrivateProfileStringW(L"BF3_SSAA", L"CasSharpness", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.osdMode);
    WritePrivateProfileStringW(L"BF3_SSAA", L"OsdMode", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.nvDlssIndicator ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"NvDlssIndicator", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.showToast ? 1 : 0);
    WritePrivateProfileStringW(L"BF3_SSAA", L"ShowToast", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.toggleNvIndKey);
    WritePrivateProfileStringW(L"BF3_SSAA", L"ToggleNVIndicatorKey", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.toggleOsdKey);
    WritePrivateProfileStringW(L"BF3_SSAA", L"ToggleOSDKey", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.toggleAaKey);
    WritePrivateProfileStringW(L"BF3_SSAA", L"ToggleAAKey", buf, g_Cfg.iniPath);
    _snwprintf_s(buf, _TRUNCATE, L"%d", g_Cfg.toggleCasKey);
    WritePrivateProfileStringW(L"BF3_SSAA", L"ToggleCASKey", buf, g_Cfg.iniPath);
}

static void LoadConfigIni() {
    GetModuleFileNameW(g_SelfModule, g_Cfg.modDir, MAX_PATH);
    wchar_t* slash = wcsrchr(g_Cfg.modDir, L'\\');
    if (slash) *(slash + 1) = L'\0';

    _snwprintf_s(g_Cfg.iniPath, _TRUNCATE, L"%sbf3_ssaa.ini", g_Cfg.modDir);
    _snwprintf_s(g_Cfg.logPath, _TRUNCATE, L"%sbf3_ssaa.log", g_Cfg.modDir);

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(g_Cfg.logPath, GetFileExInfoStandard, &fad)) {
        uint64_t sz = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (sz > (2ULL * 1024ULL * 1024ULL)) {
            HANDLE hTrunc = CreateFileW(g_Cfg.logPath, GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hTrunc != INVALID_HANDLE_VALUE) CloseHandle(hTrunc);
        }
    }

    if (GetFileAttributesW(g_Cfg.iniPath) == INVALID_FILE_ATTRIBUTES) {
        SaveConfigIni();
    }

    g_Cfg.enabled = GetPrivateProfileIntW(L"BF3_SSAA", L"Enabled", 1, g_Cfg.iniPath) != 0;
    g_Cfg.exposeVirtualResolutions = GetPrivateProfileIntW(L"BF3_SSAA", L"ExposeVirtualResolutions", 0, g_Cfg.iniPath) != 0;
    g_Cfg.hideOutputlessAdapters = GetPrivateProfileIntW(L"BF3_SSAA", L"HideOutputlessAdapters", 1, g_Cfg.iniPath) != 0;
    g_Cfg.sanitizeModeList = GetPrivateProfileIntW(L"BF3_SSAA", L"SanitizeModeList", 1, g_Cfg.iniPath) != 0;
    g_Cfg.aaMode = GetPrivateProfileIntW(L"BF3_SSAA", L"AAMode", 4, g_Cfg.iniPath);
    if (g_Cfg.aaMode < 0 || g_Cfg.aaMode > 4) g_Cfg.aaMode = 4;

    g_Cfg.dlssPreset = GetPrivateProfileIntW(L"BF3_SSAA", L"DlssPreset", 11, g_Cfg.iniPath);
    if (g_Cfg.dlssPreset < 0 || g_Cfg.dlssPreset > 15) g_Cfg.dlssPreset = 11;
    g_Cfg.dlssLdrSrgbInput = GetPrivateProfileIntW(L"BF3_SSAA", L"DlssLdrSrgbInput", 1, g_Cfg.iniPath) != 0;
    g_Cfg.nearWeaponAttenuation = GetPrivateProfileIntW(L"BF3_SSAA", L"NearWeaponAttenuation", 1, g_Cfg.iniPath) != 0;

    wchar_t casBuf[32] = { 0 };
    GetPrivateProfileStringW(L"BF3_SSAA", L"CasSharpness", L"0.45", casBuf, 32, g_Cfg.iniPath);
    g_Cfg.casSharpness = (float)_wtof(casBuf);
    if (g_Cfg.casSharpness < 0.0f) g_Cfg.casSharpness = 0.0f;
    if (g_Cfg.casSharpness > 1.0f) g_Cfg.casSharpness = 1.0f;

    float bestDiff = 999.0f;
    for (int i = 0; i < 4; ++i) {
        float d = fabsf(g_Cfg.casSharpness - kCasPresets[i]);
        if (d < bestDiff) { bestDiff = d; g_Cfg.casPresetIdx = i; }
    }

    g_Cfg.osdMode = GetPrivateProfileIntW(L"BF3_SSAA", L"OsdMode", 0, g_Cfg.iniPath);
    if (g_Cfg.osdMode < 0 || g_Cfg.osdMode > 2) g_Cfg.osdMode = 0;
    g_Cfg.nvDlssIndicator = GetPrivateProfileIntW(L"BF3_SSAA", L"NvDlssIndicator", 0, g_Cfg.iniPath) != 0;
    g_Cfg.showToast = GetPrivateProfileIntW(L"BF3_SSAA", L"ShowToast", 1, g_Cfg.iniPath) != 0;
    g_Cfg.toggleNvIndKey = GetPrivateProfileIntW(L"BF3_SSAA", L"ToggleNVIndicatorKey", VK_F7, g_Cfg.iniPath);
    g_Cfg.toggleOsdKey = GetPrivateProfileIntW(L"BF3_SSAA", L"ToggleOSDKey", VK_F8, g_Cfg.iniPath);
    g_Cfg.toggleAaKey = GetPrivateProfileIntW(L"BF3_SSAA", L"ToggleAAKey", VK_F10, g_Cfg.iniPath);
    g_Cfg.toggleCasKey = GetPrivateProfileIntW(L"BF3_SSAA", L"ToggleCASKey", VK_F11, g_Cfg.iniPath);
}

static bool ShouldBypassCurrentProcess() {
    const wchar_t* cmd = GetCommandLineW();
    if (!cmd) return false;
    if (wcsstr(cmd, L"-dedicated") || wcsstr(cmd, L"-server") ||
        wcsstr(cmd, L"-headless")  || wcsstr(cmd, L"-crashserver") ||
        wcsstr(cmd, L"-activate")  || wcsstr(cmd, L"--type=") ||
        wcsstr(cmd, L"bf3_dlss12_worker")) {
        return true;
    }
    return false;
}

// ============================================================================
// Thread-Safe, Hotpatch-Relocating x86 LDE32 & Atomic CMPXCHG8B Trampoline Hook
// ============================================================================
static SRWLOCK g_HookLock = SRWLOCK_INIT;
static uint8_t* g_TrampHeap = nullptr;
static size_t g_TrampOffset = 0;

static size_t DecodeX86InsnLen(const uint8_t* p, size_t* outOpOff = nullptr) {
    size_t len = 0;
    bool opSize16 = false;
    bool addrSize16 = false;
    while (true) {
        uint8_t b = p[len];
        if (b == 0x66) { opSize16 = true; ++len; continue; }
        if (b == 0x67) { addrSize16 = true; ++len; continue; }
        if (b == 0xF0 || b == 0xF2 || b == 0xF3 ||
            b == 0x2E || b == 0x36 || b == 0x3E ||
            b == 0x26 || b == 0x64 || b == 0x65) {
            ++len; continue;
        }
        break;
    }
    if (addrSize16) return 0;
    if (outOpOff) *outOpOff = len;

    uint8_t op = p[len++];
    auto parseModRm = [&](const uint8_t* base, size_t& idx) {
        uint8_t modrm = base[idx++];
        uint8_t mod = (modrm >> 6) & 3;
        uint8_t rm = modrm & 7;
        if (mod != 3 && rm == 4) {
            uint8_t sib = base[idx++];
            if (mod == 0 && (sib & 7) == 5) idx += 4;
        }
        if (mod == 0 && rm == 5) idx += 4;
        else if (mod == 1) idx += 1;
        else if (mod == 2) idx += 4;
    };

    if ((op >= 0x40 && op <= 0x5F) || op == 0x90 || op == 0x98 || op == 0x99 ||
        op == 0x9C || op == 0x9D || op == 0xC3 || op == 0xC9 || op == 0xCC) return len;
    if (op == 0x6A || op == 0xEB || (op >= 0x70 && op <= 0x7F)) return len + 1;
    if (op == 0x68 || op == 0xE8 || op == 0xE9) return len + (opSize16 ? 2 : 4);
    if ((op & 0xC7) == 0x04 || op == 0xA8) return len + 1;
    if ((op & 0xC7) == 0x05 || op == 0xA9) return len + (opSize16 ? 2 : 4);
    if (op >= 0xB8 && op <= 0xBF) return len + (opSize16 ? 2 : 4);
    if (op >= 0xB0 && op <= 0xB7) return len + 1;
    if (op >= 0xA0 && op <= 0xA3) return len + 4;
    if (op == 0xC2) return len + 2;
    if ((op & 0xC4) == 0x00 || (op >= 0x84 && op <= 0x8F) || (op >= 0xD0 && op <= 0xD3) ||
        op == 0xFF || op == 0xFE || (op >= 0xD8 && op <= 0xDF)) {
        parseModRm(p, len); return len;
    }
    if (op == 0x80 || op == 0x82 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0x6B) {
        parseModRm(p, len); return len + 1;
    }
    if (op == 0x81 || op == 0xC7 || op == 0x69) {
        parseModRm(p, len); return len + (opSize16 ? 2 : 4);
    }
    if (op == 0xF6) {
        uint8_t reg = (p[len] >> 3) & 7; parseModRm(p, len); return len + ((reg <= 1) ? 1 : 0);
    }
    if (op == 0xF7) {
        uint8_t reg = (p[len] >> 3) & 7; parseModRm(p, len); return len + ((reg <= 1) ? (opSize16 ? 2 : 4) : 0);
    }
    if (op == 0x0F) {
        uint8_t op2 = p[len++];
        if (op2 == 0x77) return len; // EMMS (no ModRM)
        if (op2 >= 0x80 && op2 <= 0x8F) return len + (opSize16 ? 2 : 4);
        if (op2 == 0x38) {
            ++len; parseModRm(p, len); return len;
        }
        if (op2 == 0x3A) {
            ++len; parseModRm(p, len); return len + 1;
        }
        if ((op2 >= 0x10 && op2 <= 0x1F) || (op2 >= 0x28 && op2 <= 0x2F) ||
            (op2 >= 0x40 && op2 <= 0x5F) ||
            (op2 >= 0x60 && op2 <= 0x6F) || (op2 >= 0x74 && op2 <= 0x76) || (op2 >= 0x7C && op2 <= 0x7F) ||
            (op2 >= 0x90 && op2 <= 0x9F) || (op2 >= 0xD0 && op2 <= 0xFE && op2 != 0xC2 && op2 != 0xC4 && op2 != 0xC5 && op2 != 0xC6) ||
            op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF || op2 == 0xAF) {
            parseModRm(p, len); return len;
        }
        if (op2 == 0x70 || op2 == 0x71 || op2 == 0x72 || op2 == 0x73 ||
            op2 == 0xC2 || op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6 ||
            op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA) {
            parseModRm(p, len); return len + 1;
        }
    }
    return 0;
}

static bool AtomicPatchBytes(uint8_t* src, size_t patchLen, const uint8_t* newBytes) {
    DWORD oldProt = 0;
    size_t protLen = (patchLen < 8) ? 8 : patchLen;
    if (!VirtualProtect(src, protLen, PAGE_EXECUTE_READWRITE, &oldProt)) return false;

    if (patchLen <= 8) {
        long long cur64 = 0;
        do {
            cur64 = _InterlockedCompareExchange64((volatile long long*)src, 0, 0);
            uint8_t merged[8];
            memcpy(merged, &cur64, 8);
            memcpy(merged, newBytes, patchLen);
            long long target64 = 0;
            memcpy(&target64, merged, 8);
            if (_InterlockedCompareExchange64((volatile long long*)src, target64, cur64) == cur64) {
                break;
            }
        } while (true);
    } else {
        // Patch bytes [8..patchLen) to NOPs first, then atomically flip first 8 bytes containing E9 rel32
        for (size_t i = 8; i < patchLen; ++i) src[i] = newBytes[i];
        MemoryBarrier();
        long long cur64 = 0;
        do {
            cur64 = _InterlockedCompareExchange64((volatile long long*)src, 0, 0);
            long long target64 = 0;
            memcpy(&target64, newBytes, 8);
            if (_InterlockedCompareExchange64((volatile long long*)src, target64, cur64) == cur64) {
                break;
            }
        } while (true);
    }

    VirtualProtect(src, protLen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), src, patchLen);
    return true;
}

static bool InstallInlineHook(void* targetFn, void* detourFn, void** outOrig) {
    if (!targetFn || !detourFn || !outOrig) return false;
    AcquireSRWLockExclusive(&g_HookLock);

    uint8_t* src = (uint8_t*)targetFn;
    if (src[0] == 0xEB && *(int8_t*)(src + 1) == -7) {
        uint8_t* hotSlot = src - 5;
        if (hotSlot[0] == 0xE9 || (hotSlot[0] == 0xFF && hotSlot[1] == 0x25)) {
            src = hotSlot;
        }
    }
    if (src[0] == 0xE9) {
        uintptr_t existingDst = (uintptr_t)(src + 5) + (intptr_t)(*(int32_t*)(src + 1));
        if (existingDst == (uintptr_t)detourFn) {
            ReleaseSRWLockExclusive(&g_HookLock);
            return *outOrig != nullptr;
        }
    }

    if (!g_TrampHeap) {
        g_TrampHeap = (uint8_t*)VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!g_TrampHeap) {
            ReleaseSRWLockExclusive(&g_HookLock);
            return false;
        }
    }
    if (g_TrampOffset + 96 > 8192) {
        ReleaseSRWLockExclusive(&g_HookLock);
        return false;
    }

    if (src[0] == 0xFF && src[1] == 0x25) {
        uint8_t* tramp = g_TrampHeap + g_TrampOffset;
        memcpy(tramp, src, 6);
        FlushInstructionCache(GetCurrentProcess(), tramp, 6);
        InterlockedExchangePointer(outOrig, tramp);

        uint8_t patch[6];
        patch[0] = 0xE9;
        *(int32_t*)(patch + 1) = (int32_t)((uintptr_t)detourFn - ((uintptr_t)src + 5));
        patch[5] = 0xCC;
        if (!AtomicPatchBytes(src, 6, patch)) {
            InterlockedExchangePointer(outOrig, nullptr);
            ReleaseSRWLockExclusive(&g_HookLock);
            return false;
        }
        g_TrampOffset += 16;
        ReleaseSRWLockExclusive(&g_HookLock);
        return true;
    }

    size_t stolen = 0;
    while (stolen < 5) {
        size_t opOff = 0;
        size_t ilen = DecodeX86InsnLen(src + stolen, &opOff);
        if (ilen == 0 || stolen + ilen > 24) {
            ReleaseSRWLockExclusive(&g_HookLock);
            return false;
        }
        uint8_t op = src[stolen + opOff];
        if ((op == 0xC3 || op == 0xC2 || op == 0xCC) && (stolen + ilen) < 5) {
            ReleaseSRWLockExclusive(&g_HookLock);
            return false;
        }
        stolen += ilen;
    }

    uint8_t* tramp = g_TrampHeap + g_TrampOffset;
    size_t cur = 0, dstOff = 0;
    while (cur < stolen) {
        size_t opOff = 0;
        size_t ilen = DecodeX86InsnLen(src + cur, &opOff);
        uint8_t op = src[cur + opOff];
        uintptr_t insnEnd = (uintptr_t)(src + cur + ilen);

        if (op == 0xEB && (ilen - opOff) == 2) {
            int8_t rel8 = *(int8_t*)(src + cur + opOff + 1);
            uintptr_t absTarget = insnEnd + (intptr_t)rel8;
            if (absTarget > (uintptr_t)src && absTarget < (uintptr_t)(src + stolen)) {
                ReleaseSRWLockExclusive(&g_HookLock);
                return false;
            }
            tramp[dstOff] = 0xE9;
            *(int32_t*)(tramp + dstOff + 1) = (int32_t)(absTarget - (uintptr_t)(tramp + dstOff + 5));
            dstOff += 5;
        } else if (op >= 0x70 && op <= 0x7F && (ilen - opOff) == 2) {
            int8_t rel8 = *(int8_t*)(src + cur + opOff + 1);
            uintptr_t absTarget = insnEnd + (intptr_t)rel8;
            if (absTarget > (uintptr_t)src && absTarget < (uintptr_t)(src + stolen)) {
                ReleaseSRWLockExclusive(&g_HookLock);
                return false;
            }
            tramp[dstOff] = 0x0F;
            tramp[dstOff + 1] = (uint8_t)(0x80 + (op - 0x70));
            *(int32_t*)(tramp + dstOff + 2) = (int32_t)(absTarget - (uintptr_t)(tramp + dstOff + 6));
            dstOff += 6;
        } else if ((op == 0xE8 || op == 0xE9) && (ilen - opOff) == 5) {
            int32_t oldRel = *(int32_t*)(src + cur + opOff + 1);
            uintptr_t absTarget = insnEnd + (intptr_t)oldRel;
            if (absTarget > (uintptr_t)src && absTarget < (uintptr_t)(src + stolen)) {
                ReleaseSRWLockExclusive(&g_HookLock);
                return false;
            }
            memcpy(tramp + dstOff, src + cur, opOff + 1);
            *(int32_t*)(tramp + dstOff + opOff + 1) = (int32_t)(absTarget - (uintptr_t)(tramp + dstOff + opOff + 5));
            dstOff += opOff + 5;
        } else if (op == 0x0F && (ilen - opOff) == 6 && src[cur + opOff + 1] >= 0x80 && src[cur + opOff + 1] <= 0x8F) {
            int32_t oldRel = *(int32_t*)(src + cur + opOff + 2);
            uintptr_t absTarget = insnEnd + (intptr_t)oldRel;
            if (absTarget > (uintptr_t)src && absTarget < (uintptr_t)(src + stolen)) {
                ReleaseSRWLockExclusive(&g_HookLock);
                return false;
            }
            memcpy(tramp + dstOff, src + cur, opOff + 2);
            *(int32_t*)(tramp + dstOff + opOff + 2) = (int32_t)(absTarget - (uintptr_t)(tramp + dstOff + opOff + 6));
            dstOff += opOff + 6;
        } else {
            memcpy(tramp + dstOff, src + cur, ilen);
            dstOff += ilen;
        }
        cur += ilen;
    }
    tramp[dstOff] = 0xE9;
    *(int32_t*)(tramp + dstOff + 1) = (int32_t)(((uintptr_t)src + stolen) - ((uintptr_t)(tramp + dstOff) + 5));
    size_t totalTrampBytes = dstOff + 5;
    FlushInstructionCache(GetCurrentProcess(), tramp, totalTrampBytes);
    InterlockedExchangePointer(outOrig, tramp);

    uint8_t patch[24];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    *(int32_t*)(patch + 1) = (int32_t)((uintptr_t)detourFn - ((uintptr_t)src + 5));
    if (!AtomicPatchBytes(src, stolen, patch)) {
        InterlockedExchangePointer(outOrig, nullptr);
        ReleaseSRWLockExclusive(&g_HookLock);
        return false;
    }

    g_TrampOffset += ((totalTrampBytes + 15) & ~15);
    ReleaseSRWLockExclusive(&g_HookLock);
    return true;
}

// ============================================================================
// Multi-Vtable Safe COM Hook Helper (Shared SRWLOCK prevents same-page VirtualProtect races)
// ============================================================================
struct VtblEntry {
    void** vtbl;
    void* origFn;
};

struct VtblHookTable {
    VtblEntry entries[16];
    volatile LONG count;

    void Hook(void* comObj, size_t index, void* detourFn) {
        if (!comObj) return;
        void** vtbl = *(void***)comObj;
        if (!vtbl) return;
        AcquireSRWLockExclusive(&g_HookLock);
        bool exists = false;
        LONG curCount = count;
        for (LONG i = 0; i < curCount; ++i) {
            if (entries[i].vtbl == vtbl) { exists = true; break; }
        }
        if (!exists && vtbl[index] != detourFn && curCount < 16) {
            DWORD oldProt = 0;
            if (VirtualProtect(&vtbl[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
                entries[curCount].vtbl = vtbl;
                entries[curCount].origFn = vtbl[index];
                MemoryBarrier();
                InterlockedIncrement(&count);
                InterlockedExchangePointer(&vtbl[index], detourFn);
                VirtualProtect(&vtbl[index], sizeof(void*), oldProt, &oldProt);
            }
        }
        ReleaseSRWLockExclusive(&g_HookLock);
    }

    void* GetOrig(void* comObj) {
        void** vtbl = *(void***)comObj;
        LONG curCount = InterlockedCompareExchange(&count, 0, 0);
        for (LONG i = 0; i < curCount; ++i) {
            if (entries[i].vtbl == vtbl) return entries[i].origFn;
        }
        return curCount > 0 ? entries[0].origFn : nullptr;
    }
};

struct ScopedTlsFlag {
    bool& flag;
    bool prev;
    ScopedTlsFlag(bool& f) : flag(f), prev(f) { flag = true; }
    ~ScopedTlsFlag() { flag = prev; }
};

// ============================================================================
// 4x4 Matrix Math (FP64 Exact Inversion & Row-Vector Multiplication)
// ============================================================================
struct Mat4f {
    float m[4][4];
};

static Mat4f TransposeMat4(const Mat4f& a) {
    Mat4f r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r.m[i][j] = a.m[j][i];
    return r;
}

static bool InvertMat4Double(const Mat4f& in, double outInv[16]) {
    double m[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            m[i * 4 + j] = (double)in.m[i][j];

    double inv[16];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];

    double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (fabs(det) < 1e-18) return false;
    double invDet = 1.0 / det;
    for (int i = 0; i < 16; ++i) outInv[i] = inv[i] * invDet;
    return true;
}

static bool InvertMat4f(const Mat4f& in, Mat4f& out) {
    double inv[16];
    if (!InvertMat4Double(in, inv)) return false;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out.m[i][j] = (float)inv[i * 4 + j];
    return true;
}

// Computes exact FP64 Reproj = Inv(CurrUnjitteredVP) * PrevUnjitteredVP
static Mat4f ComputeReprojectionMat4(const Mat4f& currVP, const Mat4f& prevVP) {
    Mat4f res = {};
    res.m[0][0] = res.m[1][1] = res.m[2][2] = res.m[3][3] = 1.0f;
    double invCurr[16];
    if (!InvertMat4Double(currVP, invCurr)) return res;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double acc = 0.0;
            for (int k = 0; k < 4; ++k) {
                acc += invCurr[r * 4 + k] * (double)prevVP.m[k][c];
            }
            res.m[r][c] = (float)acc;
        }
    }
    return res;
}

static float HaltonSeq(uint32_t index, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    while (index > 0) {
        f /= (float)base;
        r += f * (float)(index % base);
        index /= base;
    }
    return r - 0.5f;
}

// ============================================================================
// Render & Frostbite 2 Pipeline State
// ============================================================================
static HWND g_GameHwnd = nullptr;
static WNDPROC g_InitialWndProc = nullptr;
static WNDPROC g_OrigWndProc = nullptr;
static bool g_WndProcInstalled = false;
static bool g_WndIsUnicode = false;
static LONG g_SavedWndStyle = 0;
static bool g_HasSavedWndStyle = false;
static UINT g_MsgApplyBorderless = 0;
static uint32_t g_PresentFrameCount = 0;
static volatile DWORD g_RenderThreadId = 0;

static int g_MonLeft = 0;
static int g_MonTop = 0;
static int g_MonW = 1920;
static int g_MonH = 1080;
static int g_PhysW = 1920;
static int g_PhysH = 1080;
static int g_VirtW = 1920;
static int g_VirtH = 1080;
static BOOL g_VirtualFullscreen = TRUE;
static bool g_UsingFlipModel = false;
static bool g_AllowTearingSupported = false;
static UINT g_ActiveSwapChainFlags = 0;
static volatile LONG g_InsideInternalWindowMove = 0;
static __declspec(thread) bool t_InInternalSwapChainCall = false;
static __declspec(thread) bool t_InInternalContextCall = false;
static __declspec(thread) bool t_InResizeBuffers = false;

static IDXGISwapChain* g_ActiveSwapChain = nullptr;
static DXGI_SWAP_CHAIN_DESC g_CachedScDesc = {};
static bool g_HasCachedScDesc = false;
static ID3D11Device* g_Device = nullptr;
static ID3D11DeviceContext* g_Context = nullptr;
static ID3D11Device5* g_Device5 = nullptr;
static ID3D11DeviceContext4* g_Context4 = nullptr;
static LUID g_AdapterLuid = {};
static DXGI_FORMAT g_AppFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
static bool g_UseHardwareSrgbSrv = true;
static bool g_PipelineActive = false;

// Virtual 3D/UI BackBuffer (VirtW x VirtH)
static ID3D11Texture2D* g_VirtualBackBuffer = nullptr;
static ID3D11ShaderResourceView* g_VirtualSRV = nullptr;            // _SRGB SRV (linear decode)
static ID3D11ShaderResourceView* g_VirtualUnormSRV = nullptr;       // _UNORM SRV (direct sRGB copy/toast)
static ID3D11RenderTargetView* g_VirtualUnormRTV = nullptr;         // _UNORM RTV (write Pre-HUD result back)

// Local In-Process Pre-HUD MV & TAA Buffers (VirtW x VirtH — zero companion process dependency)
static ID3D11Texture2D* g_LocalMVecsTex = nullptr;
static ID3D11RenderTargetView* g_LocalMVecsRTV = nullptr;
static ID3D11ShaderResourceView* g_LocalMVecsSRV = nullptr;

static ID3D11Texture2D* g_PostTex = nullptr;
static ID3D11RenderTargetView* g_PostRTV = nullptr;
static ID3D11ShaderResourceView* g_PostSRV = nullptr;

static ID3D11Texture2D* g_HistoryTex[2] = { nullptr, nullptr };
static ID3D11ShaderResourceView* g_HistorySRV[2] = { nullptr, nullptr };
static int g_HistoryWriteIdx = 0;
static bool g_HistoryValid = false;

static ID3D11RenderTargetView* g_RealBackBufferRTV = nullptr;

// 16-Slot Cached Main 3D Scene Depth Buffer SRVs (per-slot viewport depth ranges + 30-frame stale VRAM GC)
static constexpr int kDepthCacheSlots = 16;
struct DepthSrvCacheSlot {
    ID3D11Resource* res = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT samples = 1;
    uint32_t frameBinds = 0;
    uint32_t lastBindFrame = 0;
    float weaponMaxDepth = 0.0f;
    float worldMinDepth = 0.0f;
    float worldMaxDepth = 1.0f;
    bool hasWorldVp = false;
};

struct NonDepthSkipEntry {
    ID3D11Resource* res = nullptr;
    uint32_t lastSeenFrame = 0;
};

static SRWLOCK g_DepthCacheLock = SRWLOCK_INIT;
static DepthSrvCacheSlot g_DepthCache[kDepthCacheSlots] = {};
static NonDepthSkipEntry g_NonDepthSkip[8] = {};
static int g_NonDepthSkipWrite = 0;
static __declspec(thread) ID3D11DeviceContext* t_BoundDepthCtx = nullptr;
static __declspec(thread) int t_BoundDepthSlot = -1;

static ID3D11Resource* g_PrevBestDepthRes = nullptr;
static UINT g_PrevBestDepthSamples = 0;
static bool g_SceneDepthCapturedThisFrame = false;

// Cross-Process 64-bit Native DX12 NGX Worker State
static HANDLE g_JobObj = nullptr;
static HANDLE g_WorkerProc = nullptr;
static HANDLE g_ShmHandle = nullptr;
static HANDLE g_WakeEvent = nullptr;
static Bf3DlaaShm* volatile g_Shm = nullptr;
static uint64_t g_DlaaFrameSeq = 0;
static uint64_t g_DlaaCmdSeq = 0;
static uint64_t g_DlaaUnwaitedFrame = 0;
static int g_DlaaBoundW = 0;
static int g_DlaaBoundH = 0;
static int g_DlaaBoundPreset = -1;
static uint32_t g_DlaaBoundFlags = 0;
static uint32_t g_CurrentNgxFlags = BF3_NGX_DLSS_FLAG_MV_LOW_RES;
static int g_WorkerRetryFailures = 0;
static double g_WorkerNextRetryQpcMs = 0.0;
static double g_LastTimeoutLogQpcMs = 0.0;
static bool g_WorkerFailedPermanently = false;
static bool g_PendingBridgeCheck = false;
static bool g_PendingWorkerRestart = false;
static volatile LONG g_WorkerKnownDead = 0;
static int g_LastPushedTelemetryEnable = -1;

static ID3D11Texture2D* g_SharedColorTex = nullptr;
static ID3D11Texture2D* g_SharedDepthTex = nullptr;
static ID3D11Texture2D* g_SharedMVecsTex = nullptr;
static ID3D11Texture2D* g_SharedOutTex   = nullptr;
static ID3D11RenderTargetView* g_SharedColorRTV = nullptr;
static ID3D11RenderTargetView* g_SharedDepthRTV = nullptr;
static ID3D11RenderTargetView* g_SharedMVecsRTV = nullptr;
static ID3D11ShaderResourceView* g_SharedMVecsSRV = nullptr;
static ID3D11ShaderResourceView* g_SharedOutSRV   = nullptr;
static ID3D11Fence* g_SharedFenceIn  = nullptr;
static ID3D11Fence* g_SharedFenceOut = nullptr;
static HANDLE g_NtCol = nullptr, g_NtDep = nullptr, g_NtMv = nullptr, g_NtOut = nullptr;
static HANDLE g_NtFIn = nullptr, g_NtFOut = nullptr;

// Shaders & States
static ID3D11VertexShader* g_FullscreenVS = nullptr;
static ID3D11PixelShader* g_PrepInputsNoMsaaPS = nullptr;
static ID3D11PixelShader* g_PrepInputsMsaaPS = nullptr;
static ID3D11PixelShader* g_PrepLocalMvsNoMsaaPS = nullptr;
static ID3D11PixelShader* g_PrepLocalMvsMsaaPS = nullptr;
static ID3D11PixelShader* g_TemporalEdgeAaPS = nullptr;
static ID3D11PixelShader* g_CasWritebackPS = nullptr;
static ID3D11PixelShader* g_PresentToastPS = nullptr;
static ID3D11PixelShader* g_DownsampleCatmullPS = nullptr;
static ID3D11SamplerState* g_LinearClampSampler = nullptr;
static ID3D11SamplerState* g_PointClampSampler = nullptr;
static ID3D11BlendState* g_OpaqueBlendState = nullptr;
static ID3D11DepthStencilState* g_DisabledDepthState = nullptr;
static ID3D11RasterizerState* g_SolidRasterState = nullptr;
static ID3D11Buffer* g_ConstantBuffer = nullptr;

// Frostbite 2 Hooks & Pipelined Sim/Render Camera Jitter State
static bool g_VuUiHookInstalled = false;
static bool g_VextCamHookInstalled = false;
static void** g_VuEngineBridgePtrAddr = nullptr;
typedef void* (__cdecl *PFN_GetGameRenderer)();
typedef void (__thiscall *PFN_OrigUiDrawHud)(void* thisPtr);
typedef void (__thiscall *PFN_RenderViewUpdateMatrices)(void* renderView);
static PFN_OrigUiDrawHud g_OrigUiDrawHud = nullptr;
static PFN_RenderViewUpdateMatrices g_OrigUpdateMatrices = nullptr;

static volatile LONG g_TemporalJitterFlag = 0;
static volatile LONG g_RenderPost3dPhase = 0;
static __declspec(thread) bool t_InUiDrawHudCall = false;
static __declspec(thread) bool t_InUpdateMatrices = false;

static bool g_PreHudProcessedThisFrame = false;
static bool g_RenderCamLatchedThisFrame = false;
static bool g_PrevCameraValid = false;
static bool g_ForceDlaaReset = true;

struct CamFrameSnapshot {
    uint64_t seq = 0;
    Mat4f unjitProj = {};
    Mat4f unjitVP = {};
    float camPos[3] = { 0, 0, 0 };
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    bool valid = false;
};

struct JitteredViewEntry {
    void* rv = nullptr;
    uint64_t frameSeq = 0;
    float postP00 = 0.0f;
    float postP11 = 0.0f;
    float postP20 = 0.0f;
    float postP21 = 0.0f;
    Mat4f cleanP = {};
    Mat4f cleanPT = {};
    Mat4f cleanPInv = {};
    Mat4f cleanVP = {};
    Mat4f cleanVPT = {};
    Mat4f cleanVPInv = {};
};

static constexpr int kJitterTableSlots = 16;
static SRWLOCK g_CamLock = SRWLOCK_INIT;
static uint32_t g_JitterPhase = 0;
static uint64_t g_SimCamSeq = 0;
static uint64_t g_LastConsumedCamSeq = 0;
static uint32_t g_StaleCamSeqFrames = 0;
static bool g_RenderCamFreshThisFrame = false;
static bool g_SimCamSnapConsumed = true;
static CamFrameSnapshot g_SimCamSnap = {};
static CamFrameSnapshot g_LatchedRenderCam = {};
static JitteredViewEntry g_JitterTable[kJitterTableSlots] = {};

static Mat4f g_PrevUnjitVP = {};
static float g_PrevCamPos[3] = { 0, 0, 0 };
static float g_PrevProjYScale = 0.0f;

static ULONGLONG g_ToastStartTick = 0;
static ULONGLONG g_F11ArmTick = 0;
static uint32_t g_LastDlaa3dPresentFrame = 0;
static uint32_t g_LastTemporalPresentFrame = 0;
static uint32_t g_ConsecutiveHudless3dFrames = 0;
static double   g_WorkerCmdSentQpcMs = 0.0;
static bool     g_WorkerInitInFlight = false;
static bool g_F11InspectArmed = false;
static int  g_LastActiveOsdPos = 1;
static bool g_PrevToggleNvIndDown = false;
static bool g_PrevToggleOsdDown = false;
static bool g_PrevToggleAaDown = false;
static bool g_PrevToggleCasDown = false;
static bool g_CanFastCopyPresent = false;

static double   g_OsdFpsWindowStartMs = 0.0;
static uint32_t g_OsdFpsAccumFrames   = 0;
static int      g_OsdDisplayedFps     = 0;
static int      g_OsdDisplayed1PctFps = 0;
static float    g_OsdGpuMsAccum       = 0.0f;
static uint32_t g_OsdGpuMsSamples     = 0;
static float    g_OsdDisplayedGpuMs   = 0.0f;
static float    g_OsdLatMsAccum       = 0.0f;
static uint32_t g_OsdLatMsSamples     = 0;
static float    g_OsdDisplayedLatMs   = 0.0f;

static float    g_FrameDtRingMs[128]  = {};
static uint32_t g_FrameDtRingCount    = 0;
static uint32_t g_FrameDtRingCursor   = 0;
static double   g_PrevPresentQpcMs    = 0.0;

static constexpr int kLatRingSlots = 4;
struct GpuLatQuerySlot {
    ID3D11Query* disjoint    = nullptr;
    ID3D11Query* tsBegin     = nullptr;
    ID3D11Query* tsEnd       = nullptr;
    double       cpuBuildMs  = 0.0;
    uint32_t     queuedAhead = 0;
    bool         inFlight    = false;
};
static GpuLatQuerySlot g_LatSlots[kLatRingSlots] = {};
static int             g_LatWriteSlot            = 0;
static int             g_LatActiveSlot           = -1;
static double          g_CurFrameCpuStartQpcMs   = 0.0;
static ID3D11Fence*    g_LatencyFence            = nullptr;
static uint64_t        g_LatencyFenceSignaled    = 0;

template <typename T>
static void SafeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

static void SafeCloseHandle(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) { CloseHandle(h); h = nullptr; }
}

static bool IsVirtualSupersamplingConfigured() {
    return g_Cfg.enabled && g_PhysW > 0 && g_PhysH > 0 && (g_VirtW > g_PhysW || g_VirtH > g_PhysH);
}

static bool IsFlipTearingSwapChain() {
    return g_UsingFlipModel && (g_ActiveSwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
}

static bool IsCursorVirtualizationActive() {
    return IsVirtualSupersamplingConfigured() && g_GameHwnd != nullptr &&
           !IsIconic(g_GameHwnd) && GetForegroundWindow() == g_GameHwnd;
}

static bool IsDlaaWorkerProcessAlive() {
    if (!g_WorkerProc) return false;
    bool alive = (WaitForSingleObject(g_WorkerProc, 0) == WAIT_TIMEOUT);
    if (!alive) {
        InterlockedExchange(&g_WorkerKnownDead, 1);
    }
    return alive;
}

static bool IsDlaaWorkerReady() {
    Bf3DlaaShm* shm = g_Shm;
    if (!shm || !g_Context4 || !g_WorkerProc) return false;
    if (InterlockedCompareExchange(&g_WorkerKnownDead, 0, 0) != 0) return false;
    if (shm->workerState != BF3_DLAA_STATE_READY) return false;
    uint64_t ack = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->commandAck, 0, 0);
    if (ack != g_DlaaCmdSeq) return false;
    if (g_DlaaBoundW != g_VirtW || g_DlaaBoundH != g_VirtH ||
        g_DlaaBoundPreset != g_Cfg.dlssPreset || g_DlaaBoundFlags != g_CurrentNgxFlags) {
        return false;
    }
    return true;
}

static void RefreshTemporalJitterFlag() {
    bool want = g_Cfg.enabled && g_PipelineActive &&
                g_VuUiHookInstalled && g_VextCamHookInstalled &&
                (g_Cfg.aaMode == 2 || g_Cfg.aaMode == 4) &&
                (g_ConsecutiveHudless3dFrames < 2u);
    InterlockedExchange(&g_TemporalJitterFlag, want ? 1 : 0);
}

static bool QueryNativeDesktopMonitorRect(HMONITOR hMon, int& outLeft, int& outTop, int& outW, int& outH, wchar_t outDevice[32]) {
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, (LPMONITORINFO)&mi)) return false;

    if (outDevice) wcsncpy_s(outDevice, 32, mi.szDevice, _TRUNCATE);
    int fallbackLeft = mi.rcMonitor.left;
    int fallbackTop  = mi.rcMonitor.top;
    int fallbackW    = mi.rcMonitor.right - mi.rcMonitor.left;
    int fallbackH    = mi.rcMonitor.bottom - mi.rcMonitor.top;

    // Query ENUM_REGISTRY_SETTINGS so temporary Exclusive-Fullscreen scanout changes (e.g. testing 720p)
    // never overwrite the monitor's true native desktop resolution (1920x1080)!
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (mi.szDevice[0] && EnumDisplaySettingsExW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dm, 0) &&
        dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
        outW = (int)dm.dmPelsWidth;
        outH = (int)dm.dmPelsHeight;
        if (dm.dmFields & DM_POSITION) {
            outLeft = (int)dm.dmPosition.x;
            outTop  = (int)dm.dmPosition.y;
        } else {
            outLeft = fallbackLeft;
            outTop  = fallbackTop;
        }
        return true;
    }

    if (fallbackW >= 640 && fallbackH >= 480) {
        outLeft = fallbackLeft;
        outTop  = fallbackTop;
        outW    = fallbackW;
        outH    = fallbackH;
        return true;
    }
    return false;
}

static void RefreshMonitorRectForWindow(HWND hWnd) {
    HMONITOR hMon = MonitorFromWindow(hWnd ? hWnd : GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    int l = g_MonLeft, t = g_MonTop, w = g_MonW, h = g_MonH;
    if (QueryNativeDesktopMonitorRect(hMon, l, t, w, h, nullptr)) {
        g_MonLeft = l;
        g_MonTop  = t;
        g_MonW    = w;
        g_MonH    = h;
    }
}

static bool QueryDxgiTearingSupport(IUnknown* pFactoryObj) {
    if (!pFactoryObj) return false;
    IDXGIFactory5* fac5 = nullptr;
    BOOL allowTearing = FALSE;
    if (SUCCEEDED(pFactoryObj->QueryInterface(__uuidof(IDXGIFactory5), (void**)&fac5)) && fac5) {
        if (FAILED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
            allowTearing = FALSE;
        }
        fac5->Release();
    }
    return allowTearing != FALSE;
}

static DXGI_FORMAT MakeTypelessFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        default:
            return fmt;
    }
}

static DXGI_FORMAT MakeUnormFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return fmt;
    }
}

static DXGI_FORMAT MakeSrgbSrvFormat(DXGI_FORMAT fmt, bool& outIsHwSrgb) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            outIsHwSrgb = true;
            return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            outIsHwSrgb = true;
            return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            outIsHwSrgb = true;
            return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        default:
            outIsHwSrgb = false;
            return MakeUnormFormat(fmt);
    }
}

static DXGI_FORMAT MapDepthSrvFormat(DXGI_FORMAT texFmt) {
    switch (texFmt) {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

// ============================================================================
// Win32 Window & Cursor Virtualization Hooks (Zero Cross-Thread SendMessage!)
// ============================================================================
typedef BOOL (WINAPI *PFN_GetClientRect)(HWND, LPRECT);
typedef BOOL (WINAPI *PFN_GetWindowRect)(HWND, LPRECT);
typedef BOOL (WINAPI *PFN_ScreenToClient)(HWND, LPPOINT);
typedef BOOL (WINAPI *PFN_ClientToScreen)(HWND, LPPOINT);
typedef BOOL (WINAPI *PFN_GetCursorPos)(LPPOINT);
typedef BOOL (WINAPI *PFN_SetCursorPos)(int, int);
typedef BOOL (WINAPI *PFN_ClipCursor)(const RECT*);
typedef BOOL (WINAPI *PFN_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
typedef BOOL (WINAPI *PFN_MoveWindow)(HWND, int, int, int, int, BOOL);

static PFN_GetClientRect  Orig_GetClientRect  = nullptr;
static PFN_GetWindowRect  Orig_GetWindowRect  = nullptr;
static PFN_ScreenToClient Orig_ScreenToClient = nullptr;
static PFN_ClientToScreen Orig_ClientToScreen = nullptr;
static PFN_GetCursorPos   Orig_GetCursorPos   = nullptr;
static PFN_SetCursorPos   Orig_SetCursorPos   = nullptr;
static PFN_ClipCursor     Orig_ClipCursor     = nullptr;
static PFN_SetWindowPos   Orig_SetWindowPos   = nullptr;
static PFN_MoveWindow     Orig_MoveWindow     = nullptr;

static void EnsureUser32HooksInstalled();

static void ApplyBorderlessOnOwningThread(HWND hWnd) {
    if (!hWnd || !IsWindow(hWnd)) return;
    EnsureUser32HooksInstalled();
    PFN_SetWindowPos fnSwp = Orig_SetWindowPos ? Orig_SetWindowPos : &SetWindowPos;
    PFN_GetWindowRect fnGwr = Orig_GetWindowRect ? Orig_GetWindowRect : &GetWindowRect;

    LONG style = g_WndIsUnicode ? GetWindowLongW(hWnd, GWL_STYLE) : GetWindowLongA(hWnd, GWL_STYLE);
    if (!g_HasSavedWndStyle && (style & (WS_CAPTION | WS_THICKFRAME))) {
        g_SavedWndStyle = style;
        g_HasSavedWndStyle = true;
    }
    LONG targetStyle = (style & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU)) | WS_POPUP | WS_VISIBLE;

    RECT curRc = {};
    bool rectMatches = fnGwr(hWnd, &curRc) &&
                       curRc.left == g_MonLeft && curRc.top == g_MonTop &&
                       (curRc.right - curRc.left) == g_PhysW && (curRc.bottom - curRc.top) == g_PhysH;
    if (style == targetStyle && rectMatches) return;

    InterlockedIncrement(&g_InsideInternalWindowMove);
    if (style != targetStyle) {
        if (g_WndIsUnicode) SetWindowLongW(hWnd, GWL_STYLE, targetStyle);
        else SetWindowLongA(hWnd, GWL_STYLE, targetStyle);
    }
    fnSwp(hWnd, HWND_TOP, g_MonLeft, g_MonTop, g_PhysW, g_PhysH,
          ((style != targetStyle) ? SWP_FRAMECHANGED : 0u) | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InterlockedDecrement(&g_InsideInternalWindowMove);
}

static void ForceBorderlessPhysicalWindow(HWND hWnd) {
    if (!hWnd || !IsWindow(hWnd)) return;
    EnsureUser32HooksInstalled();
    DWORD wndTid = GetWindowThreadProcessId(hWnd, nullptr);
    if (wndTid == GetCurrentThreadId()) {
        ApplyBorderlessOnOwningThread(hWnd);
    } else {
        // Never invoke SetWindowLong / SWP_FRAMECHANGED cross-thread (prevents Main<->Render SendMessage deadlock)
        if (!g_MsgApplyBorderless) {
            g_MsgApplyBorderless = RegisterWindowMessageW(L"BF3_DLAA_APPLY_BORDERLESS_MSG");
        }
        if (g_MsgApplyBorderless) {
            PostMessageW(hWnd, g_MsgApplyBorderless, 1, 0);
        }
        PFN_SetWindowPos fnSwp = Orig_SetWindowPos ? Orig_SetWindowPos : &SetWindowPos;
        InterlockedIncrement(&g_InsideInternalWindowMove);
        fnSwp(hWnd, HWND_TOP, g_MonLeft, g_MonTop, g_PhysW, g_PhysH,
              SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
        InterlockedDecrement(&g_InsideInternalWindowMove);
    }
}

static BOOL WINAPI Hook_GetClientRect(HWND hWnd, LPRECT lpRect) {
    BOOL ok = Orig_GetClientRect(hWnd, lpRect);
    if (ok && lpRect && hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        lpRect->left = 0; lpRect->top = 0; lpRect->right = g_VirtW; lpRect->bottom = g_VirtH;
    }
    return ok;
}

static BOOL WINAPI Hook_GetWindowRect(HWND hWnd, LPRECT lpRect) {
    BOOL ok = Orig_GetWindowRect(hWnd, lpRect);
    if (ok && lpRect && hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        lpRect->left = g_MonLeft; lpRect->top = g_MonTop;
        lpRect->right = g_MonLeft + g_VirtW; lpRect->bottom = g_MonTop + g_VirtH;
    }
    return ok;
}

static BOOL WINAPI Hook_GetCursorPos(LPPOINT lpPoint) {
    BOOL ok = Orig_GetCursorPos(lpPoint);
    if (ok && lpPoint && IsCursorVirtualizationActive()) {
        int vw = g_VirtW, vh = g_VirtH, pw = g_PhysW, ph = g_PhysH;
        if (pw > 0 && ph > 0) {
            lpPoint->x = g_MonLeft + MulDiv(lpPoint->x - g_MonLeft, vw, pw);
            lpPoint->y = g_MonTop  + MulDiv(lpPoint->y - g_MonTop,  vh, ph);
        }
    }
    return ok;
}

static BOOL WINAPI Hook_SetCursorPos(int X, int Y) {
    if (IsCursorVirtualizationActive()) {
        int vw = g_VirtW, vh = g_VirtH, pw = g_PhysW, ph = g_PhysH;
        if (vw > 0 && vh > 0) {
            X = g_MonLeft + MulDiv(X - g_MonLeft, pw, vw);
            Y = g_MonTop  + MulDiv(Y - g_MonTop,  ph, vh);
        }
    }
    return Orig_SetCursorPos(X, Y);
}

static BOOL WINAPI Hook_ScreenToClient(HWND hWnd, LPPOINT lpPoint) {
    if (lpPoint && hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        lpPoint->x -= g_MonLeft;
        lpPoint->y -= g_MonTop;
        return TRUE;
    }
    return Orig_ScreenToClient(hWnd, lpPoint);
}

static BOOL WINAPI Hook_ClientToScreen(HWND hWnd, LPPOINT lpPoint) {
    if (lpPoint && hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        lpPoint->x += g_MonLeft;
        lpPoint->y += g_MonTop;
        return TRUE;
    }
    return Orig_ClientToScreen(hWnd, lpPoint);
}

static BOOL WINAPI Hook_ClipCursor(const RECT* lpRect) {
    if (lpRect && IsCursorVirtualizationActive()) {
        RECT physRc = { g_MonLeft, g_MonTop, g_MonLeft + g_PhysW, g_MonTop + g_PhysH };
        return Orig_ClipCursor(&physRc);
    }
    return Orig_ClipCursor(lpRect);
}

static BOOL WINAPI Hook_SetWindowPos(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags) {
    if (InterlockedCompareExchange(&g_InsideInternalWindowMove, 0, 0) == 0 &&
        hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        if (!(uFlags & SWP_NOSIZE) && (cx >= g_PhysW || cy >= g_PhysH)) {
            X = g_MonLeft; Y = g_MonTop; cx = g_PhysW; cy = g_PhysH;
            uFlags &= ~SWP_NOMOVE;
        }
    }
    return Orig_SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

static BOOL WINAPI Hook_MoveWindow(HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint) {
    if (InterlockedCompareExchange(&g_InsideInternalWindowMove, 0, 0) == 0 &&
        hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        if (nWidth >= g_PhysW || nHeight >= g_PhysH) {
            X = g_MonLeft; Y = g_MonTop; nWidth = g_PhysW; nHeight = g_PhysH;
        }
    }
    return Orig_MoveWindow(hWnd, X, Y, nWidth, nHeight, bRepaint);
}

static LRESULT CALLBACK SsaaWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (g_MsgApplyBorderless != 0 && uMsg == g_MsgApplyBorderless && hWnd == g_GameHwnd) {
        if (wParam == 1 && IsVirtualSupersamplingConfigured()) {
            ApplyBorderlessOnOwningThread(hWnd);
        }
        return 0;
    }
    if (hWnd == g_GameHwnd && IsVirtualSupersamplingConfigured()) {
        int vw = g_VirtW, vh = g_VirtH, pw = g_PhysW, ph = g_PhysH;
        if (pw > 0 && ph > 0) {
            switch (uMsg) {
                case WM_MOUSEMOVE:
                case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
                case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
                case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
                case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK: {
                    if (!IsIconic(hWnd)) {
                        int vx = MulDiv(GET_X_LPARAM(lParam), vw, pw);
                        int vy = MulDiv(GET_Y_LPARAM(lParam), vh, ph);
                        lParam = MAKELPARAM(vx, vy);
                    }
                    break;
                }
                case WM_MOUSEWHEEL:
                case WM_MOUSEHWHEEL: {
                    if (!IsIconic(hWnd)) {
                        int vsx = g_MonLeft + MulDiv(GET_X_LPARAM(lParam) - g_MonLeft, vw, pw);
                        int vsy = g_MonTop  + MulDiv(GET_Y_LPARAM(lParam) - g_MonTop,  vh, ph);
                        lParam = MAKELPARAM(vsx, vsy);
                    }
                    break;
                }
                case WM_SIZE: {
                    if (wParam != SIZE_MINIMIZED) lParam = MAKELPARAM(vw, vh);
                    break;
                }
            }
        }
    }
    return g_WndIsUnicode
        ? CallWindowProcW(g_OrigWndProc, hWnd, uMsg, wParam, lParam)
        : CallWindowProcA(g_OrigWndProc, hWnd, uMsg, wParam, lParam);
}

static BOOL CALLBACK InitUser32HooksCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!g_MsgApplyBorderless) {
        g_MsgApplyBorderless = RegisterWindowMessageW(L"BF3_DLAA_APPLY_BORDERLESS_MSG");
    }
    HMODULE hU32 = GetModuleHandleW(L"user32.dll");
    if (!hU32) hU32 = LoadLibraryW(L"user32.dll");
    if (!hU32) return TRUE;

    InstallInlineHook(GetProcAddress(hU32, "GetClientRect"),  &Hook_GetClientRect,  (void**)&Orig_GetClientRect);
    InstallInlineHook(GetProcAddress(hU32, "GetWindowRect"),  &Hook_GetWindowRect,  (void**)&Orig_GetWindowRect);
    InstallInlineHook(GetProcAddress(hU32, "GetCursorPos"),   &Hook_GetCursorPos,   (void**)&Orig_GetCursorPos);
    InstallInlineHook(GetProcAddress(hU32, "SetCursorPos"),   &Hook_SetCursorPos,   (void**)&Orig_SetCursorPos);
    InstallInlineHook(GetProcAddress(hU32, "ScreenToClient"), &Hook_ScreenToClient, (void**)&Orig_ScreenToClient);
    InstallInlineHook(GetProcAddress(hU32, "ClientToScreen"), &Hook_ClientToScreen, (void**)&Orig_ClientToScreen);
    InstallInlineHook(GetProcAddress(hU32, "ClipCursor"),     &Hook_ClipCursor,     (void**)&Orig_ClipCursor);
    InstallInlineHook(GetProcAddress(hU32, "SetWindowPos"),   &Hook_SetWindowPos,   (void**)&Orig_SetWindowPos);
    InstallInlineHook(GetProcAddress(hU32, "MoveWindow"),     &Hook_MoveWindow,     (void**)&Orig_MoveWindow);
    return TRUE;
}

static void EnsureUser32HooksInstalled() {
    InitOnceExecuteOnce(&g_User32HooksOnce, InitUser32HooksCallback, nullptr, nullptr);
}

// ============================================================================
// SM5.0 HLSL Shaders
// ============================================================================
static const char* kHlslSource = R"HLSL(
cbuffer SsaaCB : register(b0) {
    float2 VirtSize;
    float2 InvVirtSize;
    float2 PhysSize;
    float2 InvPhysSize;
    float  CasSharpness;
    int    AaMode;
    int    HistoryValid;
    int    SrcIsHwSrgb;
    float  ToastAlpha;
    int    HasMotionVecs;
    float2 JitterPx;
    float  WorldMinZ;
    float  WorldSpanZ;
    float  WeaponCutoffZ;
    int    DepthSamples;
    float  ProjA;
    float  ProjB;
    float  ProjS;
    float  ToastState;
    row_major float4x4 ReprojMat;
    int4   OsdRect;
    uint4  OsdChars[28];
};

Texture2D<float4>   SrcTex     : register(t0);
Texture2D<float4>   HistoryTex : register(t1);
Texture2D<float2>   MVecTex    : register(t2);
Texture2D<float>    DepthTex   : register(t3);
Texture2DMS<float>  DepthTexMS : register(t3);
SamplerState        LinSampler : register(s0);
SamplerState        PtSampler  : register(s1);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_Fullscreen(uint vid : SV_VertexID) {
    VSOut o;
    o.uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

float3 DecodeToLinear(float3 c) {
    if (SrcIsHwSrgb != 0) return max(0.0f, c);
    c = saturate(c);
    return (c <= 0.04045f) ? (c / 12.92f) : pow((c + 0.055f) / 1.055f, 2.4f);
}

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * pow(c, 1.0f / 2.4f) - 0.055f);
}

float Luma(float3 lin) {
    return dot(lin, float3(0.2126f, 0.7152f, 0.0722f));
}

float3 RGBToYCoCg(float3 c) {
    return float3(
        0.25f * c.r + 0.5f * c.g + 0.25f * c.b,
        0.5f  * c.r              - 0.5f  * c.b,
       -0.25f * c.r + 0.5f * c.g - 0.25f * c.b
    );
}

float3 YCoCgToRGB(float3 ycc) {
    float tmp = ycc.x - ycc.z;
    return max(0.0f, float3(tmp + ycc.y, ycc.x + ycc.z, tmp - ycc.y));
}

struct PrepOut {
    float4 colorLin : SV_Target0;
    float  depthR32 : SV_Target1;
    float2 mvecPx   : SV_Target2;
};

float2 EvalCameraMotionVec(int2 px, float zHw) {
    if ((HasMotionVecs & 1) == 0) return float2(0.0f, 0.0f);
    if (WeaponCutoffZ > 0.0005f && zHw <= WeaponCutoffZ + 0.0001f) {
        return float2(0.0f, 0.0f);
    }

    float zNdc = saturate((zHw - WorldMinZ) / max(WorldSpanZ, 1e-4f));

    // Near-camera 1P weapon receiver attenuation when engine uses shared [0, 1] depth
    float fgWeight = 1.0f;
    if ((HasMotionVecs & 2) != 0 && WeaponCutoffZ <= 0.0005f && abs(ProjB) > 1e-5f) {
        float denom = zNdc - ProjS * ProjA;
        if (abs(denom) > 1e-5f) {
            float viewDistM = abs(ProjB / denom);
            fgWeight = smoothstep(0.22f, 0.52f, viewDistM);
        }
    }

    float2 currUnjitPx = float2(px) + 0.5f - JitterPx;
    float2 unjitNdc;
    unjitNdc.x = (currUnjitPx.x * InvVirtSize.x) * 2.0f - 1.0f;
    unjitNdc.y = 1.0f - (currUnjitPx.y * InvVirtSize.y) * 2.0f;

    float4 prevClip = mul(float4(unjitNdc.x, unjitNdc.y, zNdc, 1.0f), ReprojMat);
    if (abs(prevClip.w) < 1e-6f) return float2(0.0f, 0.0f);

    float2 prevNdc = prevClip.xy / prevClip.w;
    float2 prevPx;
    prevPx.x = (prevNdc.x * 0.5f + 0.5f) * VirtSize.x;
    prevPx.y = (0.5f - prevNdc.y * 0.5f) * VirtSize.y;

    return (prevPx - currUnjitPx) * fgWeight;
}

// DX12 DLSS 4 Prep Pass (MVLowRes=1 handles internal depth-guided dilation, so feed raw center depth + center MV)
PrepOut PS_PrepDlaaInputs_NoMsaa(VSOut i) {
    PrepOut o;
    int2 px = int2(i.pos.xy);
    o.colorLin = float4(DecodeToLinear(SrcTex.Load(int3(px, 0)).rgb), 1.0f);
    float zCenter = DepthTex.Load(int3(px, 0)).r;
    o.depthR32 = zCenter;
    o.mvecPx   = EvalCameraMotionVec(px, zCenter);
    return o;
}

PrepOut PS_PrepDlaaInputs_Msaa(VSOut i) {
    PrepOut o;
    int2 px = int2(i.pos.xy);
    o.colorLin = float4(DecodeToLinear(SrcTex.Load(int3(px, 0)).rgb), 1.0f);
    bool revZ = (ProjB > 0.0f);
    float zBest = DepthTexMS.Load(px, 0).r;
    [loop]
    for (int s = 1; s < DepthSamples; ++s) {
        float zs = DepthTexMS.Load(px, s).r;
        zBest = revZ ? max(zBest, zs) : min(zBest, zs);
    }
    o.depthR32 = zBest;
    o.mvecPx   = EvalCameraMotionVec(px, zBest);
    return o;
}

// Local In-Process MV Prep Pass for Mode 2 (MV-TAA) & DLAA Fallback (with 3x3 closest-depth silhouette dilation)
float2 PS_PrepLocalMVecs_NoMsaa(VSOut i) : SV_Target0 {
    int2 px = int2(i.pos.xy);
    int2 maxPx = int2(VirtSize) - 1;
    float zBest = DepthTex.Load(int3(px, 0)).r;
    bool revZ = (ProjB > 0.0f);
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            float zN = DepthTex.Load(int3(clamp(px + int2(dx, dy), int2(0, 0), maxPx), 0)).r;
            zBest = revZ ? max(zBest, zN) : min(zBest, zN);
        }
    }
    return EvalCameraMotionVec(px, zBest);
}

float2 PS_PrepLocalMVecs_Msaa(VSOut i) : SV_Target0 {
    int2 px = int2(i.pos.xy);
    bool revZ = (ProjB > 0.0f);
    float zBest = DepthTexMS.Load(px, 0).r;
    [loop]
    for (int s = 1; s < DepthSamples; ++s) {
        float zs = DepthTexMS.Load(px, s).r;
        zBest = revZ ? max(zBest, zs) : min(zBest, zs);
    }
    return EvalCameraMotionVec(px, zBest);
}

// Motion-Vector Reprojected YCoCg TAA + Directional Subpixel Edge SMAA (runs at VirtSize)
float4 PS_TemporalAndEdgeAA(VSOut i) : SV_Target {
    int2 px = int2(i.pos.xy);
    int2 maxPx = int2(VirtSize) - 1;
    float3 cM = DecodeToLinear(SrcTex.Load(int3(px, 0)).rgb);

    if (AaMode == 0 || AaMode == 3) {
        return float4(cM, 1.0f);
    }

    float3 cN  = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 0, -1), int2(0,0), maxPx), 0)).rgb);
    float3 cS  = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 0,  1), int2(0,0), maxPx), 0)).rgb);
    float3 cW  = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2(-1,  0), int2(0,0), maxPx), 0)).rgb);
    float3 cE  = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 1,  0), int2(0,0), maxPx), 0)).rgb);
    float3 cNW = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2(-1, -1), int2(0,0), maxPx), 0)).rgb);
    float3 cNE = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 1, -1), int2(0,0), maxPx), 0)).rgb);
    float3 cSW = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2(-1,  1), int2(0,0), maxPx), 0)).rgb);
    float3 cSE = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 1,  1), int2(0,0), maxPx), 0)).rgb);

    float lM  = sqrt(Luma(cM));
    float lN  = sqrt(Luma(cN));
    float lS  = sqrt(Luma(cS));
    float lW  = sqrt(Luma(cW));
    float lE  = sqrt(Luma(cE));
    float lNW = sqrt(Luma(cNW));
    float lNE = sqrt(Luma(cNE));
    float lSW = sqrt(Luma(cSW));
    float lSE = sqrt(Luma(cSE));

    float lMin = min(lM, min(min(lN, lS), min(lW, lE)));
    float lMax = max(lM, max(max(lN, lS), max(lW, lE)));
    float lRange = lMax - lMin;

    float3 curr = cM;
    float edgeThresh = (AaMode == 1) ? max(0.055f, lMax * 0.135f) : max(0.080f, lMax * 0.180f);
    if (lRange > edgeThresh && (AaMode == 1 || HasMotionVecs == 0)) {
        float edgeH = abs(-2.0f * lW + lNW + lSW) + abs(-2.0f * lM + lN + lS) * 2.0f + abs(-2.0f * lE + lNE + lSE);
        float edgeV = abs(-2.0f * lN + lNW + lNE) + abs(-2.0f * lM + lW + lE) * 2.0f + abs(-2.0f * lS + lSW + lSE);
        bool isHorz = (edgeH >= edgeV);

        float lNeg = isHorz ? lN : lW;
        float lPos = isHorz ? lS : lE;
        float nSign = (abs(lNeg - lM) >= abs(lPos - lM)) ? -1.0f : 1.0f;

        float lAvg = (2.0f * (lN + lS + lW + lE) + (lNW + lNE + lSW + lSE)) / 12.0f;
        float subpix = smoothstep(0.0f, 1.0f, saturate(abs(lAvg - lM) / max(lRange, 1e-4f)));
        float blendAmt = subpix * subpix * ((AaMode == 1) ? 0.48f : 0.28f);

        float2 stepUV = isHorz ? float2(0.0f, nSign * blendAmt * InvVirtSize.y)
                               : float2(nSign * blendAmt * InvVirtSize.x, 0.0f);
        curr = DecodeToLinear(SrcTex.SampleLevel(LinSampler, i.uv + stepUV, 0).rgb);
    }

    if ((AaMode == 2 || AaMode == 4) && HistoryValid != 0) {
        float3 yM  = RGBToYCoCg(curr);
        float3 yN  = RGBToYCoCg(cN);
        float3 yS  = RGBToYCoCg(cS);
        float3 yW  = RGBToYCoCg(cW);
        float3 yE  = RGBToYCoCg(cE);
        float3 yNW = RGBToYCoCg(cNW);
        float3 yNE = RGBToYCoCg(cNE);
        float3 ySW = RGBToYCoCg(cSW);
        float3 ySE = RGBToYCoCg(cSE);

        float3 m1 = yM + yN + yS + yW + yE + yNW + yNE + ySW + ySE;
        float3 m2 = yM*yM + yN*yN + yS*yS + yW*yW + yE*yE + yNW*yNW + yNE*yNE + ySW*ySW + ySE*ySE;
        float3 mu = m1 / 9.0f;
        float3 sigma = sqrt(max(0.0f, m2 / 9.0f - mu * mu));

        float3 yCrossMin = min(yM, min(min(yN, yS), min(yW, yE)));
        float3 yCrossMax = max(yM, max(max(yN, yS), max(yW, yE)));

        float2 mvPx = (HasMotionVecs != 0) ? MVecTex.Load(int3(px, 0)).xy : float2(0.0f, 0.0f);
        float2 histUV = i.uv + mvPx * InvVirtSize;
        bool inBounds = all(histUV >= 0.0f) && all(histUV <= 1.0f);

        if (inBounds) {
            float3 histLin = (HasMotionVecs != 0)
                ? HistoryTex.SampleLevel(LinSampler, histUV, 0).rgb
                : HistoryTex.Load(int3(px, 0)).rgb;
            float3 yHist = RGBToYCoCg(histLin);

            float lumaDiff = abs(yM.x - yHist.x);
            float mvLen = length(mvPx);
            float disocc = saturate((lumaDiff - sigma.x * 0.65f) / max(0.032f, sigma.x * 2.40f + 0.015f));
            float motion = (HasMotionVecs != 0) ? (disocc * saturate(mvLen * 0.25f + 0.35f)) : disocc;

            float gamma = lerp(1.05f, 0.25f, motion);
            float3 boxMin = lerp(mu - gamma * sigma, yCrossMin, 0.35f);
            float3 boxMax = lerp(mu + gamma * sigma, yCrossMax, 0.35f);
            float3 yClip = clamp(yHist, boxMin, boxMax);

            float baseBlend = (HasMotionVecs != 0) ? 0.88f : 0.78f;
            float histWeight = lerp(baseBlend, (HasMotionVecs != 0) ? 0.35f : 0.0f, motion);
            curr = YCoCgToRGB(lerp(yM, yClip, histWeight));
        }
    }

    return float4(max(0.0f, curr), 1.0f);
}
)HLSL";

static const char* kHlslSourcePart2 = R"HLSL(
// Pre-HUD FidelityFX CAS + Linear->sRGB Writeback to VirtualBackBuffer (at VirtSize)
float4 PS_CasWriteback(VSOut i) : SV_Target {
    int2 px = int2(i.pos.xy);
    float3 rawCenter = SrcTex.Load(int3(px, 0)).rgb;
    if ((AaMode == 3 || CasSharpness <= 0.005f) && SrcIsHwSrgb == 0) {
        return float4(saturate(rawCenter), 1.0f);
    }
    float3 e = DecodeToLinear(rawCenter);
    float3 outLin = e;

    if (AaMode != 3 && CasSharpness > 0.005f) {
        int2 maxPx = int2(VirtSize) - 1;
        float3 a = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2(-1, -1), int2(0,0), maxPx), 0)).rgb);
        float3 b = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 0, -1), int2(0,0), maxPx), 0)).rgb);
        float3 c = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 1, -1), int2(0,0), maxPx), 0)).rgb);
        float3 d = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2(-1,  0), int2(0,0), maxPx), 0)).rgb);
        float3 f = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 1,  0), int2(0,0), maxPx), 0)).rgb);
        float3 g = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2(-1,  1), int2(0,0), maxPx), 0)).rgb);
        float3 h = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 0,  1), int2(0,0), maxPx), 0)).rgb);
        float3 j = DecodeToLinear(SrcTex.Load(int3(clamp(px + int2( 1,  1), int2(0,0), maxPx), 0)).rgb);

        float3 mnRGB  = min(min(min(d, e), min(f, b)), h);
        float3 mnRGB2 = min(mnRGB, min(min(a, c), min(g, j)));
        mnRGB += mnRGB2;

        float3 mxRGB  = max(max(max(d, e), max(f, b)), h);
        float3 mxRGB2 = max(mxRGB, max(max(a, c), max(g, j)));
        mxRGB += mxRGB2;

        float3 rcpMRGB = rcp(max(mxRGB, 1e-5f));
        float3 ampRGB  = sqrt(saturate(min(mnRGB, 2.0f - mxRGB) * rcpMRGB));
        float  peak    = -rcp(lerp(8.0f, 5.0f, saturate(CasSharpness)));
        float3 wRGB    = ampRGB * peak;
        float3 rcpWeightRGB = rcp(1.0f + 4.0f * wRGB);

        outLin = saturate(((b + d + f + h) * wRGB + e) * rcpWeightRGB);
    }

    return float4(LinearToSrgb(outLin), 1.0f);
}

// Complete A-Z, 0-9, punctuation 4x7 Bitmap Font for Top-Right Tactical OSD
uint GetGlyphRow(uint ch, uint row) {
    if (row >= 7) return 0;
    uint g = 0;
    switch (ch) {
        case 48: g = 0x69BD996u; break; // '0'
        case 49: g = 0x2622227u; break; // '1'
        case 50: g = 0x691248Fu; break; // '2'
        case 51: g = 0xE116196u; break; // '3'
        case 52: g = 0x26A9F22u; break; // '4'
        case 53: g = 0xF8E1196u; break; // '5'
        case 54: g = 0x68E9996u; break; // '6'
        case 55: g = 0xF122444u; break; // '7'
        case 56: g = 0x6996996u; break; // '8'
        case 57: g = 0x6997116u; break; // '9'
        case 58: g = 0x0040040u; break; // ':'
        case 37: g = 0x9924499u; break; // '%'
        case 40: g = 0x2444442u; break; // '('
        case 41: g = 0x4222224u; break; // ')'
        case 42: g = 0x096F690u; break; // '*'
        case 43: g = 0x044E440u; break; // '+'
        case 45: g = 0x000F000u; break; // '-'
        case 46: g = 0x0000066u; break; // '.'
        case 47: g = 0x1122488u; break; // '/'
        case 62: g = 0x0842480u; break; // '>'
        case 91: g = 0x6444446u; break; // '['
        case 93: g = 0x6222226u; break; // ']'
        case 124: g = 0x4444444u; break; // '|'
        case 65: g = 0x699F999u; break; // 'A'
        case 66: g = 0xE99E99Eu; break; // 'B'
        case 67: g = 0x6988896u; break; // 'C'
        case 68: g = 0xE99999Eu; break; // 'D'
        case 69: g = 0xF88E88Fu; break; // 'E'
        case 70: g = 0xF88E888u; break; // 'F'
        case 71: g = 0x698B997u; break; // 'G'
        case 72: g = 0x999F999u; break; // 'H'
        case 73: g = 0xE44444Eu; break; // 'I'
        case 74: g = 0x1111996u; break; // 'J'
        case 75: g = 0x9ACCA99u; break; // 'K'
        case 76: g = 0x888888Fu; break; // 'L'
        case 77: g = 0x9F99999u; break; // 'M'
        case 78: g = 0x9DDFB99u; break; // 'N'
        case 79: g = 0x6999996u; break; // 'O'
        case 80: g = 0xE99E888u; break; // 'P'
        case 81: g = 0x6999B97u; break; // 'Q'
        case 82: g = 0xE99EA99u; break; // 'R'
        case 83: g = 0x788611Eu; break; // 'S'
        case 84: g = 0xF444444u; break; // 'T'
        case 85: g = 0x9999996u; break; // 'U'
        case 86: g = 0x9999966u; break; // 'V'
        case 87: g = 0x99999F9u; break; // 'W'
        case 88: g = 0x9966699u; break; // 'X'
        case 89: g = 0x9996444u; break; // 'Y'
        case 90: g = 0xF12488Fu; break; // 'Z'
        default: return 0;
    }
    return (g >> ((6u - row) * 4u)) & 0xFu;
}

uint FetchOsdPackedChar(int charIdx) {
    if (charIdx < 0 || charIdx >= 112) return 32u;
    uint4 v = OsdChars[charIdx >> 2];
    int c = charIdx & 3;
    return (c == 0) ? v.x : ((c == 1) ? v.y : ((c == 2) ? v.z : v.w));
}

bool SampleOsdGlyphBit(int txScaled, int tyScaled, out uint outColorTag) {
    outColorTag = 0u;
    if (txScaled < 0 || tyScaled < 0 || tyScaled >= 7) return false;
    uint utx = uint(txScaled);
    uint charIdx = utx / 6u;
    uint subX = utx % 6u;
    if (subX >= 4u || charIdx >= 112u) return false;
    uint packed = FetchOsdPackedChar(int(charIdx));
    uint ch = packed & 0xFFu;
    if (ch <= 32u) return false;
    uint rowBits = GetGlyphRow(ch, uint(tyScaled));
    if (((rowBits >> (3u - subX)) & 1u) == 0u) return false;
    outColorTag = (packed >> 8u) & 0xFFu;
    return true;
}

float3 ResolveOsdTextColor(uint tag) {
    if (tag == 1u) return float3(0.62f, 0.73f, 0.84f);
    if (tag == 2u) return float3(0.24f, 0.98f, 0.72f);
    if (tag == 3u) return float3(0.98f, 0.80f, 0.30f);
    if (tag == 4u) return float3(0.38f, 0.46f, 0.54f);
    return float3(0.95f, 0.98f, 1.00f);
}

float3 ApplyToastOverlay(float3 srgb, int2 px) {
    if (ToastAlpha <= 0.001f || OsdRect.z <= 0 || OsdRect.w <= 0) return srgb;
    if (px.x < OsdRect.x || px.x >= OsdRect.x + OsdRect.z ||
        px.y < OsdRect.y || px.y >= OsdRect.y + OsdRect.w) {
        return srgb;
    }

    uint shift = (PhysSize.y >= 1800.0f) ? 1u : 0u;
    int sc = int(1u << shift);
    int rawLx = px.x - OsdRect.x;
    int rawLy = px.y - OsdRect.y;
    int lx = int(uint(rawLx) >> shift);
    int ly = int(uint(rawLy) >> shift);

    float3 accentRgb = (ToastState > 0.5f) ? float3(0.10f, 0.94f, 0.68f)
                     : ((ToastState < -0.5f) ? float3(0.48f, 0.52f, 0.56f) : float3(0.95f, 0.74f, 0.22f));
    float3 bg = float3(0.02f, 0.04f, 0.06f);
    bool accent = (rawLx < 2 * sc);
    bool border = (rawLx == 0 || rawLx == OsdRect.z - 1 || rawLy == 0 || rawLy == OsdRect.w - 1);

    float3 panelCol = accent ? accentRgb : (border ? float3(0.15f, 0.24f, 0.30f) : bg);
    float panelOpacity = accent ? 0.72f : (border ? 0.38f : 0.30f);

    int tx = lx - 8;
    int ty = ly - 5;
    uint colorTag = 0u;
    uint dummyTag = 0u;
    if (ty >= 0 && ty < 7 && SampleOsdGlyphBit(tx, ty, colorTag)) {
        panelCol = ResolveOsdTextColor(colorTag);
        panelOpacity = (colorTag == 4u) ? 0.72f : 0.92f;
    } else if (ty >= 1 && ty <= 7 && SampleOsdGlyphBit(tx - 1, ty - 1, dummyTag)) {
        panelCol = float3(0.0f, 0.0f, 0.0f);
        panelOpacity = 0.54f;
    }
    return lerp(srgb, panelCol, ToastAlpha * panelOpacity);
}

// 1:1 Present Blit + Toast (only run during 2.8s OSD Toast; otherwise hardware CopyResource is used!)
float4 PS_PresentToast(VSOut i) : SV_Target {
    int2 px = int2(i.pos.xy);
    float3 srgb = SrcTex.Load(int3(px, 0)).rgb;
    return float4(ApplyToastOverlay(srgb, px), 1.0f);
}

// >1080p Virtual Supersampling / Super-DLAA 5-Tap Catmull-Rom Downsampler + Toast (VirtSize -> PhysSize)
float4 PS_DownsampleCatmullRom(VSOut i) : SV_Target {
    int2 px = int2(i.pos.xy);
    if (AaMode == 3) {
        float3 raw = DecodeToLinear(SrcTex.SampleLevel(LinSampler, i.uv, 0).rgb);
        return float4(ApplyToastOverlay(LinearToSrgb(raw), px), 1.0f);
    }

    float2 samplePos = i.uv * VirtSize;
    float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
    float2 f = samplePos - texPos1;

    float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w3 = f * f * (-0.5f + 0.5f * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w12, 1e-5f);

    float2 tc0  = (texPos1 - 1.0f) * InvVirtSize;
    float2 tc3  = (texPos1 + 2.0f) * InvVirtSize;
    float2 tc12 = (texPos1 + offset12) * InvVirtSize;

    float3 s0 = DecodeToLinear(SrcTex.SampleLevel(LinSampler, float2(tc12.x, tc0.y),  0).rgb);
    float3 s1 = DecodeToLinear(SrcTex.SampleLevel(LinSampler, float2(tc0.x,  tc12.y), 0).rgb);
    float3 s2 = DecodeToLinear(SrcTex.SampleLevel(LinSampler, float2(tc12.x, tc12.y), 0).rgb);
    float3 s3 = DecodeToLinear(SrcTex.SampleLevel(LinSampler, float2(tc3.x,  tc12.y), 0).rgb);
    float3 s4 = DecodeToLinear(SrcTex.SampleLevel(LinSampler, float2(tc12.x, tc3.y),  0).rgb);

    float cw0 = w12.x * w0.y;
    float cw1 = w0.x  * w12.y;
    float cw2 = w12.x * w12.y;
    float cw3 = w3.x  * w12.y;
    float cw4 = w12.x * w3.y;

    float3 res = (s0 * cw0 + s1 * cw1 + s2 * cw2 + s3 * cw3 + s4 * cw4) /
                 max(cw0 + cw1 + cw2 + cw3 + cw4, 1e-5f);

    float3 c00 = DecodeToLinear(SrcTex.SampleLevel(PtSampler, (texPos1 + float2(0.0f, 0.0f)) * InvVirtSize, 0).rgb);
    float3 c10 = DecodeToLinear(SrcTex.SampleLevel(PtSampler, (texPos1 + float2(1.0f, 0.0f)) * InvVirtSize, 0).rgb);
    float3 c01 = DecodeToLinear(SrcTex.SampleLevel(PtSampler, (texPos1 + float2(0.0f, 1.0f)) * InvVirtSize, 0).rgb);
    float3 c11 = DecodeToLinear(SrcTex.SampleLevel(PtSampler, (texPos1 + float2(1.0f, 1.0f)) * InvVirtSize, 0).rgb);
    float3 mn = min(min(c00, c10), min(c01, c11));
    float3 mx = max(max(c00, c10), max(c01, c11));
    float3 srgb = LinearToSrgb(clamp(res, mn, mx));
    return float4(ApplyToastOverlay(srgb, px), 1.0f);
}
)HLSL";

struct alignas(16) SsaaConstants {
    float virtSize[2];
    float invVirtSize[2];
    float physSize[2];
    float invPhysSize[2];
    float casSharpness;
    int   aaMode;
    int   historyValid;
    int   srcIsHwSrgb;
    float toastAlpha;
    int   hasMotionVecs;
    float jitterPx[2];
    float worldMinZ;
    float worldSpanZ;
    float weaponCutoffZ;
    int   depthSamples;
    float projA;
    float projB;
    float projS;
    float toastState;
    Mat4f reprojMat;
    int   osdRect[4];
    uint32_t osdChars[112];
};
static_assert(sizeof(SsaaConstants) == 624, "SsaaConstants must match HLSL SsaaCB 624-byte layout");

struct OsdStripData {
    int boxX = 0;
    int boxY = 0;
    int boxW = 0;
    int boxH = 0;
    float stateCode = 0.0f;
    uint32_t packedChars[112] = {};
};

typedef HRESULT (WINAPI *PFN_D3DCompile)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

static bool EnsureShadersCompiled() {
    if (g_FullscreenVS && g_PrepInputsNoMsaaPS && g_PrepInputsMsaaPS &&
        g_PrepLocalMvsNoMsaaPS && g_PrepLocalMvsMsaaPS &&
        g_TemporalEdgeAaPS && g_CasWritebackPS && g_PresentToastPS &&
        g_DownsampleCatmullPS && g_ConstantBuffer) {
        return true;
    }
    if (!g_Device) return false;

    if (!g_D3dCompiler) {
        g_D3dCompiler = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!g_D3dCompiler) {
            wchar_t vuBinCompiler[MAX_PATH] = { 0 };
            _snwprintf_s(vuBinCompiler, _TRUNCATE, L"%svubin\\d3dcompiler_47.dll", g_Cfg.modDir);
            g_D3dCompiler = LoadLibraryW(vuBinCompiler);
            if (!g_D3dCompiler) g_D3dCompiler = LoadLibraryW(L"d3dcompiler_47.dll");
            if (!g_D3dCompiler) g_D3dCompiler = LoadLibraryW(L"d3dcompiler_43.dll");
        }
    }
    if (!g_D3dCompiler) return false;

    PFN_D3DCompile pfnCompile = (PFN_D3DCompile)GetProcAddress(g_D3dCompiler, "D3DCompile");
    if (!pfnCompile) return false;

    std::string fullHlsl = std::string(kHlslSource) + kHlslSourcePart2;

    auto compilePS = [&](const char* entry, ID3D11PixelShader*& outPs) -> bool {
        if (outPs) return true;
        ID3DBlob* code = nullptr;
        ID3DBlob* err = nullptr;
        HRESULT hr = pfnCompile(fullHlsl.c_str(), fullHlsl.size(), "bf3_dx12_dlaa_v31.hlsl",
                                nullptr, nullptr, entry, "ps_5_0",
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr) || !code) {
            WriteLog("[ERR] Shader %s compile failed hr=0x%08X: %s",
                     entry, (unsigned)hr, err ? (const char*)err->GetBufferPointer() : "");
            SafeRelease(err);
            return false;
        }
        SafeRelease(err);
        hr = g_Device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &outPs);
        code->Release();
        return SUCCEEDED(hr) && outPs != nullptr;
    };

    if (!g_FullscreenVS) {
        ID3DBlob *code = nullptr, *err = nullptr;
        HRESULT hr = pfnCompile(fullHlsl.c_str(), fullHlsl.size(), "bf3_dx12_dlaa_v31.hlsl",
                                nullptr, nullptr, "VS_Fullscreen", "vs_5_0",
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        SafeRelease(err);
        if (FAILED(hr) || !code) return false;
        g_Device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_FullscreenVS);
        code->Release();
    }

    if (!compilePS("PS_PrepDlaaInputs_NoMsaa", g_PrepInputsNoMsaaPS))   return false;
    if (!compilePS("PS_PrepDlaaInputs_Msaa",   g_PrepInputsMsaaPS))     return false;
    if (!compilePS("PS_PrepLocalMVecs_NoMsaa", g_PrepLocalMvsNoMsaaPS)) return false;
    if (!compilePS("PS_PrepLocalMVecs_Msaa",   g_PrepLocalMvsMsaaPS))   return false;
    if (!compilePS("PS_TemporalAndEdgeAA",     g_TemporalEdgeAaPS))     return false;
    if (!compilePS("PS_CasWriteback",          g_CasWritebackPS))       return false;
    if (!compilePS("PS_PresentToast",          g_PresentToastPS))       return false;
    if (!compilePS("PS_DownsampleCatmullRom",  g_DownsampleCatmullPS))  return false;

    if (!g_LinearClampSampler) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        g_Device->CreateSamplerState(&sd, &g_LinearClampSampler);

        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        g_Device->CreateSamplerState(&sd, &g_PointClampSampler);
    }
    if (!g_OpaqueBlendState) {
        D3D11_BLEND_DESC bd = {};
        for (int i = 0; i < 3; ++i) bd.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_Device->CreateBlendState(&bd, &g_OpaqueBlendState);
    }
    if (!g_DisabledDepthState) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        g_Device->CreateDepthStencilState(&dd, &g_DisabledDepthState);
    }
    if (!g_SolidRasterState) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        g_Device->CreateRasterizerState(&rd, &g_SolidRasterState);
    }
    if (!g_ConstantBuffer) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = (sizeof(SsaaConstants) + 15) & ~15;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_Device->CreateBuffer(&cbd, nullptr, &g_ConstantBuffer);
    }
    return g_FullscreenVS && g_ConstantBuffer;
}

// ============================================================================
// Complete Mid-Frame D3D11 Pipeline State Backup / Restore Guard
// ============================================================================
struct D3d11StateBackup {
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    UINT numVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11Predicate* pred = nullptr;
    BOOL predVal = FALSE;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11BlendState* bs = nullptr;
    FLOAT blendFactor[4] = {};
    UINT sampleMask = 0xFFFFFFFF;
    ID3D11DepthStencilState* dss = nullptr;
    UINT stencilRef = 0;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout* il = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11ClassInstance* vsCi[8] = {};
    UINT vsNumCi = 8;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11ClassInstance* gsCi[8] = {};
    UINT gsNumCi = 8;
    ID3D11HullShader* hs = nullptr;
    ID3D11ClassInstance* hsCi[8] = {};
    UINT hsNumCi = 8;
    ID3D11DomainShader* ds = nullptr;
    ID3D11ClassInstance* dsCi[8] = {};
    UINT dsNumCi = 8;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* psCi[8] = {};
    UINT psNumCi = 8;
    ID3D11ShaderResourceView* srvs[8] = {};
    ID3D11SamplerState* samplers[2] = {};
    ID3D11Buffer* cb = nullptr;

    void Capture(ID3D11DeviceContext* ctx) {
        ctx->OMGetRenderTargetsAndUnorderedAccessViews(
            D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv,
            0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
        ctx->RSGetViewports(&numVP, vps);
        ctx->GetPredication(&pred, &predVal);
        ctx->RSGetState(&rs);
        ctx->OMGetBlendState(&bs, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->IAGetInputLayout(&il);
        ctx->VSGetShader(&vs, vsCi, &vsNumCi); if (vsNumCi > 8u) vsNumCi = 8u;
        ctx->GSGetShader(&gs, gsCi, &gsNumCi); if (gsNumCi > 8u) gsNumCi = 8u;
        ctx->HSGetShader(&hs, hsCi, &hsNumCi); if (hsNumCi > 8u) hsNumCi = 8u;
        ctx->DSGetShader(&ds, dsCi, &dsNumCi); if (dsNumCi > 8u) dsNumCi = 8u;
        ctx->PSGetShader(&ps, psCi, &psNumCi); if (psNumCi > 8u) psNumCi = 8u;
        ctx->PSGetShaderResources(0, 8, srvs);
        ctx->PSGetSamplers(0, 2, samplers);
        ctx->PSGetConstantBuffers(0, 1, &cb);
        if (pred) ctx->SetPredication(nullptr, FALSE);
    }

    void Restore(ID3D11DeviceContext* ctx) {
        ScopedTlsFlag internalGuard(t_InInternalContextCall);
        ID3D11ShaderResourceView* nullSrvs[8] = {};
        ctx->PSSetShaderResources(0, 8, nullSrvs);
        UINT uStart = D3D11_PS_CS_UAV_REGISTER_COUNT;
        for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) {
            if (uavs[i]) {
                uStart = i;
                break;
            }
        }
        if (uStart < D3D11_PS_CS_UAV_REGISTER_COUNT) {
            UINT nRtv = 0;
            for (UINT i = 0; i < uStart && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                if (rtvs[i]) nRtv = i + 1;
            }
            const UINT keepCounts[D3D11_PS_CS_UAV_REGISTER_COUNT] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
            ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                nRtv, nRtv > 0 ? rtvs : nullptr, dsv,
                uStart, D3D11_PS_CS_UAV_REGISTER_COUNT - uStart, uavs + uStart, keepCounts);
        } else {
            ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        }
        ctx->RSSetViewports(numVP, numVP > 0 ? vps : nullptr);
        if (pred) ctx->SetPredication(pred, predVal);
        ctx->RSSetState(rs);
        ctx->OMSetBlendState(bs, blendFactor, sampleMask);
        ctx->OMSetDepthStencilState(dss, stencilRef);
        ctx->IASetPrimitiveTopology(topo);
        ctx->IASetInputLayout(il);
        ctx->VSSetShader(vs, vsNumCi ? vsCi : nullptr, vsNumCi);
        ctx->GSSetShader(gs, gsNumCi ? gsCi : nullptr, gsNumCi);
        ctx->HSSetShader(hs, hsNumCi ? hsCi : nullptr, hsNumCi);
        ctx->DSSetShader(ds, dsNumCi ? dsCi : nullptr, dsNumCi);
        ctx->PSSetShader(ps, psNumCi ? psCi : nullptr, psNumCi);
        ctx->PSSetShaderResources(0, 8, srvs);
        ctx->PSSetSamplers(0, 2, samplers);
        ctx->PSSetConstantBuffers(0, 1, &cb);

        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) SafeRelease(rtvs[i]);
        SafeRelease(dsv);
        for (int i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) SafeRelease(uavs[i]);
        SafeRelease(pred);
        SafeRelease(rs);
        SafeRelease(bs);
        SafeRelease(dss);
        SafeRelease(il);
        SafeRelease(vs); for (UINT i = 0; i < vsNumCi; ++i) SafeRelease(vsCi[i]);
        SafeRelease(gs); for (UINT i = 0; i < gsNumCi; ++i) SafeRelease(gsCi[i]);
        SafeRelease(hs); for (UINT i = 0; i < hsNumCi; ++i) SafeRelease(hsCi[i]);
        SafeRelease(ds); for (UINT i = 0; i < dsNumCi; ++i) SafeRelease(dsCi[i]);
        SafeRelease(ps); for (UINT i = 0; i < psNumCi; ++i) SafeRelease(psCi[i]);
        for (int i = 0; i < 8; ++i) SafeRelease(srvs[i]);
        SafeRelease(samplers[0]);
        SafeRelease(samplers[1]);
        SafeRelease(cb);
    }
};

// ============================================================================
// Cross-Process 64-bit Native DirectX 12 DLAA Bridge Lifecycle
// ============================================================================
static void ReleaseSharedBridgeResources() {
    SafeRelease(g_SharedColorRTV);
    SafeRelease(g_SharedDepthRTV);
    SafeRelease(g_SharedMVecsRTV);
    SafeRelease(g_SharedMVecsSRV);
    SafeRelease(g_SharedOutSRV);
    SafeRelease(g_SharedColorTex);
    SafeRelease(g_SharedDepthTex);
    SafeRelease(g_SharedMVecsTex);
    SafeRelease(g_SharedOutTex);
    SafeRelease(g_SharedFenceIn);
    SafeRelease(g_SharedFenceOut);
    SafeCloseHandle(g_NtCol);
    SafeCloseHandle(g_NtDep);
    SafeCloseHandle(g_NtMv);
    SafeCloseHandle(g_NtOut);
    SafeCloseHandle(g_NtFIn);
    SafeCloseHandle(g_NtFOut);
    g_DlaaBoundW = 0;
    g_DlaaBoundH = 0;
    g_DlaaBoundPreset = -1;
    g_DlaaBoundFlags = 0;
    g_DlaaUnwaitedFrame = 0;
    g_LastDlaa3dPresentFrame = 0;
    g_WorkerInitInFlight = false;
    g_WorkerCmdSentQpcMs = 0.0;
}

static void SyncTelemetryEnableToWorker(bool forcePush) {
    Bf3DlaaShm* shm = g_Shm;
    if (!shm) {
        g_LastPushedTelemetryEnable = -1;
        return;
    }
    const int want = (g_Cfg.osdMode != 0) ? 1 : 0;
    if (!forcePush && want == g_LastPushedTelemetryEnable) {
        return;
    }
    g_LastPushedTelemetryEnable = want;
    InterlockedExchange((volatile LONG*)&shm->nvTelemetryValid, 0);
    InterlockedExchange((volatile LONG*)&shm->lastGpuMs, 0);
    g_OsdDisplayedGpuMs = 0.0f;
    g_OsdGpuMsAccum = 0.0f;
    g_OsdGpuMsSamples = 0;
    InterlockedExchange((volatile LONG*)&shm->nvTelemetryEnable, want);
    if (g_WakeEvent) {
        SetEvent(g_WakeEvent);
    }
}

struct RetiredWorkerHandles {
    Bf3DlaaShm* shm;
    HANDLE shmHandle;
    HANDLE wakeEvent;
    HANDLE workerProc;
};

static DWORD WINAPI RetireWorkerCleanupThreadProc(LPVOID param) {
    RetiredWorkerHandles* h = (RetiredWorkerHandles*)param;
    if (!h) return 0;
    if (h->shm && h->wakeEvent && h->workerProc) {
        InterlockedExchange((volatile LONG*)&h->shm->command, BF3_DLAA_CMD_SHUTDOWN);
        SetEvent(h->wakeEvent);
        WaitForSingleObject(h->workerProc, 800);
    }
    if (h->workerProc && WaitForSingleObject(h->workerProc, 0) == WAIT_TIMEOUT) {
        TerminateProcess(h->workerProc, 0);
        WaitForSingleObject(h->workerProc, 200);
    }
    if (h->workerProc) CloseHandle(h->workerProc);
    if (h->shm) UnmapViewOfFile(h->shm);
    if (h->shmHandle) CloseHandle(h->shmHandle);
    if (h->wakeEvent) CloseHandle(h->wakeEvent);
    HeapFree(GetProcessHeap(), 0, h);
    return 0;
}

static void ShutdownDlaaWorker() {
    Bf3DlaaShm* shm = (Bf3DlaaShm*)InterlockedExchangePointer((PVOID volatile*)&g_Shm, nullptr);
    g_LastPushedTelemetryEnable = -1;
    InterlockedExchange(&g_WorkerKnownDead, 1);
    RefreshTemporalJitterFlag();
    if (shm && g_WakeEvent && g_WorkerProc) {
        InterlockedExchange((volatile LONG*)&shm->command, BF3_DLAA_CMD_SHUTDOWN);
        SetEvent(g_WakeEvent);
        WaitForSingleObject(g_WorkerProc, 800);
    }
    if (g_WorkerProc && WaitForSingleObject(g_WorkerProc, 0) == WAIT_TIMEOUT) {
        TerminateProcess(g_WorkerProc, 0);
        WaitForSingleObject(g_WorkerProc, 200);
    }
    SafeCloseHandle(g_WorkerProc);
    if (shm) {
        UnmapViewOfFile(shm);
    }
    SafeCloseHandle(g_ShmHandle);
    SafeCloseHandle(g_WakeEvent);
    SafeCloseHandle(g_JobObj);
    ReleaseSharedBridgeResources();
}

static void RetireDlaaWorkerAsync() {
    Bf3DlaaShm* shm = (Bf3DlaaShm*)InterlockedExchangePointer((PVOID volatile*)&g_Shm, nullptr);
    HANDLE shmHandle = g_ShmHandle; g_ShmHandle = nullptr;
    HANDLE wakeEvent = g_WakeEvent; g_WakeEvent = nullptr;
    HANDLE workerProc = g_WorkerProc; g_WorkerProc = nullptr;
    g_LastPushedTelemetryEnable = -1;
    InterlockedExchange(&g_WorkerKnownDead, 1);
    RefreshTemporalJitterFlag();
    ReleaseSharedBridgeResources();

    if (!shm && !shmHandle && !wakeEvent && !workerProc) {
        return;
    }
    if (shm && wakeEvent) {
        InterlockedExchange((volatile LONG*)&shm->command, BF3_DLAA_CMD_SHUTDOWN);
        SetEvent(wakeEvent);
    }

    RetiredWorkerHandles* pkg = (RetiredWorkerHandles*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(RetiredWorkerHandles));
    if (pkg) {
        pkg->shm = shm;
        pkg->shmHandle = shmHandle;
        pkg->wakeEvent = wakeEvent;
        pkg->workerProc = workerProc;
        HANDLE hCleanup = CreateThread(nullptr, 0, &RetireWorkerCleanupThreadProc, pkg, 0, nullptr);
        if (hCleanup) {
            CloseHandle(hCleanup);
            return;
        }
        RetireWorkerCleanupThreadProc(pkg);
        return;
    }

    if (workerProc) {
        if (WaitForSingleObject(workerProc, 800) == WAIT_TIMEOUT) {
            TerminateProcess(workerProc, 0);
            WaitForSingleObject(workerProc, 200);
        }
        CloseHandle(workerProc);
    }
    if (shm) UnmapViewOfFile(shm);
    if (shmHandle) CloseHandle(shmHandle);
    if (wakeEvent) CloseHandle(wakeEvent);
}

static ID3D11Texture2D* CreateSharedNtTex2D(UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags, HANDLE* outNtHandle) {
    if (!g_Device) return nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bindFlags;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_Device->CreateTexture2D(&td, nullptr, &tex)) || !tex) return nullptr;

    IDXGIResource1* res1 = nullptr;
    HRESULT hr = tex->QueryInterface(__uuidof(IDXGIResource1), (void**)&res1);
    if (SUCCEEDED(hr) && res1) {
        hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, outNtHandle);
        res1->Release();
    }
    if (FAILED(hr) || !*outNtHandle) {
        tex->Release();
        return nullptr;
    }
    return tex;
}

static bool RebuildOrRebindDlaaBridge() {
    if (g_WorkerFailedPermanently || g_Cfg.aaMode != 4 || !g_Device5 || !g_Context4 || g_VirtW < 320 || g_VirtH < 240) {
        return false;
    }

    // Skip redundant rebind if already bound at exact target dimensions, preset, and NGX flags
    if (IsDlaaWorkerProcessAlive() && IsDlaaWorkerReady()) {
        if (g_WorkerInitInFlight) {
            g_WorkerInitInFlight = false;
            g_WorkerRetryFailures = 0;
            RefreshTemporalJitterFlag();
            WriteLog("[OK] Linked 64-bit Native DX12 DLSS 4 Transformer DLAA Worker (%dx%d, Preset=%d, Flags=0x%02X)",
                     g_DlaaBoundW, g_DlaaBoundH, g_DlaaBoundPreset, g_DlaaBoundFlags);
        }
        return true;
    }

    double nowMs = GetQpcMs();
    if (g_WorkerInitInFlight) {
        bool alive = IsDlaaWorkerProcessAlive();
        if (alive && g_Shm) {
            uint64_t ack = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&g_Shm->commandAck, 0, 0);
            int32_t st = g_Shm->workerState;
            if (ack < g_DlaaCmdSeq && st != BF3_DLAA_STATE_ERROR && (nowMs - g_WorkerCmdSentQpcMs) < 8000.0) {
                return false; // Non-blocking: local MV-TAA covers frames while NGX boots in background
            }
            if (ack == g_DlaaCmdSeq && st == BF3_DLAA_STATE_READY) {
                g_WorkerInitInFlight = false;
                g_WorkerRetryFailures = 0;
                RefreshTemporalJitterFlag();
                if (IsDlaaWorkerReady()) {
                    return true;
                }
            } else {
                WriteLog("[ERR] Async DX12 NGX DLAA Worker init/rebind failed (state=%d, ack=%llu/%llu)",
                         st, (unsigned long long)ack, (unsigned long long)g_DlaaCmdSeq);
                ++g_WorkerRetryFailures;
                g_WorkerNextRetryQpcMs = nowMs + 3000.0;
                if (g_WorkerRetryFailures >= 3) g_WorkerFailedPermanently = true;
                ShutdownDlaaWorker();
                return false;
            }
        } else {
            WriteLog("[ERR] Async DX12 NGX DLAA Worker exited during startup");
            ++g_WorkerRetryFailures;
            g_WorkerNextRetryQpcMs = nowMs + 3000.0;
            if (g_WorkerRetryFailures >= 3) g_WorkerFailedPermanently = true;
            ShutdownDlaaWorker();
            return false;
        }
    }

    if (nowMs < g_WorkerNextRetryQpcMs) {
        return false;
    }

    // Never close/overwrite parent NT handles if a previous REBIND is still unacknowledged by a live worker
    bool workerAlive = IsDlaaWorkerProcessAlive();
    if (workerAlive && g_Shm) {
        uint64_t ack = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&g_Shm->commandAck, 0, 0);
        if (ack < g_DlaaCmdSeq || g_Shm->workerState == BF3_DLAA_STATE_ERROR) {
            ShutdownDlaaWorker();
            workerAlive = false;
        }
    }

    ReleaseSharedBridgeResources();

    const UINT w = (UINT)g_VirtW;
    const UINT h = (UINT)g_VirtH;
    g_SharedColorTex = CreateSharedNtTex2D(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &g_NtCol);
    g_SharedDepthTex = CreateSharedNtTex2D(w, h, DXGI_FORMAT_R32_FLOAT,          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &g_NtDep);
    g_SharedMVecsTex = CreateSharedNtTex2D(w, h, DXGI_FORMAT_R16G16_FLOAT,       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &g_NtMv);
    g_SharedOutTex   = CreateSharedNtTex2D(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &g_NtOut);

    if (!g_SharedColorTex || !g_SharedDepthTex || !g_SharedMVecsTex || !g_SharedOutTex) {
        WriteLog("[WARN] Could not allocate Shared NT textures for DX12 DLAA bridge");
        ReleaseSharedBridgeResources();
        ++g_WorkerRetryFailures;
        g_WorkerNextRetryQpcMs = GetQpcMs() + 2000.0;
        if (g_WorkerRetryFailures >= 3) g_WorkerFailedPermanently = true;
        return false;
    }

    if (FAILED(g_Device->CreateRenderTargetView(g_SharedColorTex, nullptr, &g_SharedColorRTV)) ||
        FAILED(g_Device->CreateRenderTargetView(g_SharedDepthTex, nullptr, &g_SharedDepthRTV)) ||
        FAILED(g_Device->CreateRenderTargetView(g_SharedMVecsTex, nullptr, &g_SharedMVecsRTV)) ||
        FAILED(g_Device->CreateShaderResourceView(g_SharedMVecsTex, nullptr, &g_SharedMVecsSRV)) ||
        FAILED(g_Device->CreateShaderResourceView(g_SharedOutTex,   nullptr, &g_SharedOutSRV))) {
        ReleaseSharedBridgeResources();
        ++g_WorkerRetryFailures;
        g_WorkerNextRetryQpcMs = GetQpcMs() + 2000.0;
        if (g_WorkerRetryFailures >= 3) g_WorkerFailedPermanently = true;
        return false;
    }

    if (FAILED(g_Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void**)&g_SharedFenceIn)) ||
        FAILED(g_Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void**)&g_SharedFenceOut)) ||
        FAILED(g_SharedFenceIn->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &g_NtFIn)) ||
        FAILED(g_SharedFenceOut->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &g_NtFOut))) {
        WriteLog("[WARN] Could not allocate Shared Hardware Fences for DX12 DLAA bridge");
        ReleaseSharedBridgeResources();
        ++g_WorkerRetryFailures;
        g_WorkerNextRetryQpcMs = GetQpcMs() + 2000.0;
        if (g_WorkerRetryFailures >= 3) g_WorkerFailedPermanently = true;
        return false;
    }

    g_DlaaFrameSeq = 0;
    g_DlaaUnwaitedFrame = 0;
    g_ForceDlaaReset = true;

    DWORD pid = GetCurrentProcessId();
    static ULONGLONG s_ShmNonce = 0;
    if (s_ShmNonce == 0) {
        LARGE_INTEGER qpc = {};
        QueryPerformanceCounter(&qpc);
        s_ShmNonce = (ULONGLONG)qpc.QuadPart;
    } else if (!g_Shm) {
        ++s_ShmNonce;
    }
    wchar_t shmName[128] = { 0 };
    wchar_t evtName[128] = { 0 };
    _snwprintf_s(shmName, _TRUNCATE, L"Local\\BF3_DX12_DLAA_SHM_%lu_%llX", pid, s_ShmNonce);
    _snwprintf_s(evtName, _TRUNCATE, L"Local\\BF3_DX12_DLAA_EVT_%lu_%llX", pid, s_ShmNonce);

    if (!g_Shm) {
        g_ShmHandle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Bf3DlaaShm), shmName);
        g_WakeEvent = CreateEventW(nullptr, FALSE, FALSE, evtName);
        if (!g_ShmHandle || !g_WakeEvent) {
            SafeCloseHandle(g_WakeEvent);
            SafeCloseHandle(g_ShmHandle);
            ReleaseSharedBridgeResources();
            g_WorkerFailedPermanently = true;
            return false;
        }
        Bf3DlaaShm* mapped = (Bf3DlaaShm*)MapViewOfFile(g_ShmHandle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Bf3DlaaShm));
        if (!mapped) {
            SafeCloseHandle(g_WakeEvent);
            SafeCloseHandle(g_ShmHandle);
            ReleaseSharedBridgeResources();
            g_WorkerFailedPermanently = true;
            return false;
        }
        ZeroMemory(mapped, sizeof(Bf3DlaaShm));
        mapped->magic = BF3_DLAA_IPC_MAGIC;
        mapped->version = BF3_DLAA_IPC_VERSION;
        mapped->parentPid = pid;
        InterlockedExchangePointer((PVOID volatile*)&g_Shm, mapped);
    }

    Bf3DlaaShm* shm = g_Shm;
    shm->adapterLuidHigh = g_AdapterLuid.HighPart;
    shm->adapterLuidLow  = g_AdapterLuid.LowPart;
    shm->width           = w;
    shm->height          = h;
    shm->dlssPreset      = (uint32_t)g_Cfg.dlssPreset;
    shm->hTexColor32     = (uint32_t)(uintptr_t)g_NtCol;
    shm->hTexDepth32     = (uint32_t)(uintptr_t)g_NtDep;
    shm->hTexMVecs32     = (uint32_t)(uintptr_t)g_NtMv;
    shm->hTexOut32       = (uint32_t)(uintptr_t)g_NtOut;
    shm->hFenceIn32      = (uint32_t)(uintptr_t)g_NtFIn;
    shm->hFenceOut32     = (uint32_t)(uintptr_t)g_NtFOut;
    shm->createFlags     = g_CurrentNgxFlags;
    shm->showNgxIndicator= g_Cfg.nvDlssIndicator ? 1u : 0u;
    SyncTelemetryEnableToWorker(true);
    InterlockedExchange64((volatile LONG64*)&shm->targetFrame, 0);
    InterlockedExchange64((volatile LONG64*)&shm->claimedFrame, 0);
    InterlockedExchange64((volatile LONG64*)&shm->submittedFrame, 0);
    InterlockedExchange64((volatile LONG64*)&shm->failedFrame, 0);

    workerAlive = IsDlaaWorkerProcessAlive();
    if (!workerAlive) {
        SafeCloseHandle(g_WorkerProc);
        uint64_t seq = ++g_DlaaCmdSeq;
        shm->workerState = BF3_DLAA_STATE_INIT;
        shm->command = BF3_DLAA_CMD_NONE;
        InterlockedExchange((volatile LONG*)&shm->lastGpuMs, 0);
        InterlockedExchange((volatile LONG*)&shm->nvTelemetryValid, 0);
        InterlockedExchange64((volatile LONG64*)&shm->commandSeq, (LONG64)seq);
        InterlockedExchange64((volatile LONG64*)&shm->commandAck, 0);

        wchar_t workerExe[MAX_PATH] = { 0 };
        _snwprintf_s(workerExe, _TRUNCATE, L"%sbf3_dlss12_worker_x64.exe", g_Cfg.modDir);
        if (GetFileAttributesW(workerExe) == INVALID_FILE_ATTRIBUTES) {
            WriteLog("[WARN] bf3_dlss12_worker_x64.exe not found; falling back to in-process MV-TAA");
            g_WorkerFailedPermanently = true;
            ReleaseSharedBridgeResources();
            return false;
        }

        if (!g_JobObj) {
            g_JobObj = CreateJobObjectW(nullptr, nullptr);
            if (g_JobObj) {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
                jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(g_JobObj, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
            }
        }

        wchar_t cmdLine[1024] = { 0 };
        _snwprintf_s(cmdLine, _TRUNCATE, L"\"%s\" %s %s", workerExe, shmName, evtName);
        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_FORCEOFFFEEDBACK;
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(workerExe, cmdLine, nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, g_Cfg.modDir, &si, &pi)) {
            WriteLog("[ERR] Failed to launch bf3_dlss12_worker_x64.exe winerr=%lu", GetLastError());
            g_WorkerFailedPermanently = true;
            ReleaseSharedBridgeResources();
            return false;
        }
        if (g_JobObj) AssignProcessToJobObject(g_JobObj, pi.hProcess);
        InterlockedExchange(&g_WorkerKnownDead, 0);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        g_WorkerProc = pi.hProcess;

        g_DlaaBoundW = (int)w;
        g_DlaaBoundH = (int)h;
        g_DlaaBoundPreset = g_Cfg.dlssPreset;
        g_DlaaBoundFlags = g_CurrentNgxFlags;
        g_WorkerCmdSentQpcMs = GetQpcMs();
        g_WorkerInitInFlight = true;
        RefreshTemporalJitterFlag();
        WriteLog("[INIT] Spawned async 64-bit Native DX12 DLSS 4 Worker (%ux%u, Preset=%d, Flags=0x%02X, NvIndicator=%u)",
                 w, h, g_Cfg.dlssPreset, g_CurrentNgxFlags, shm->showNgxIndicator);
        return false;
    } else {
        InterlockedExchange((volatile LONG*)&shm->lastGpuMs, 0);
        MemoryBarrier();
        uint64_t seq = ++g_DlaaCmdSeq;
        InterlockedExchange64((volatile LONG64*)&shm->commandSeq, (LONG64)seq);
        SetEvent(g_WakeEvent);

        g_DlaaBoundW = (int)w;
        g_DlaaBoundH = (int)h;
        g_DlaaBoundPreset = g_Cfg.dlssPreset;
        g_DlaaBoundFlags = g_CurrentNgxFlags;
        g_WorkerCmdSentQpcMs = GetQpcMs();
        g_WorkerInitInFlight = true;
        RefreshTemporalJitterFlag();
        WriteLog("[INIT] Issued async REBIND to DX12 DLAA Worker (%ux%u, seq=%llu)",
                 w, h, (unsigned long long)seq);
        return false;
    }
}

// ============================================================================
// Frostbite 2 Engine Hooks:
// 1. fb::RenderView::updateMatrices — Pipelined Drift-Free 10-Matrix Subpixel Halton Jitter
// 2. vu-core orig_UiDrawHud — Exact Pre-HUD Execution Point (Before Scaleform, VEXT & Renoir WebUI)
// ============================================================================
static void* GetMainRenderView() {
    if (!g_VuEngineBridgePtrAddr) return nullptr;
    void* bridge = *g_VuEngineBridgePtrAddr;
    if (!bridge) return nullptr;
    PFN_GetGameRenderer fnGetGr = *(PFN_GetGameRenderer*)((uint8_t*)bridge + 0xCC);
    if (!fnGetGr) return nullptr;
    void* gr = fnGetGr();
    if (!gr) return nullptr;
    return (uint8_t*)gr + 0x50;
}

static void StripJitterFromRenderViewLocked(void* rv) {
    if (!rv) return;
    Mat4f* pProj    = (Mat4f*)((uint8_t*)rv + 0x2C0);
    Mat4f* pProjT   = (Mat4f*)((uint8_t*)rv + 0x340);
    Mat4f* pProjInv = (Mat4f*)((uint8_t*)rv + 0x380);
    Mat4f* pVP      = (Mat4f*)((uint8_t*)rv + 0x3C0);
    Mat4f* pVPT     = (Mat4f*)((uint8_t*)rv + 0x400);
    Mat4f* pVPInv   = (Mat4f*)((uint8_t*)rv + 0x440);

    for (int i = 0; i < kJitterTableSlots; ++i) {
        if (g_JitterTable[i].rv == rv) {
            if (fabsf(pProj->m[0][0] - g_JitterTable[i].postP00) < 1e-5f &&
                fabsf(pProj->m[1][1] - g_JitterTable[i].postP11) < 1e-5f &&
                fabsf(pProj->m[2][0] - g_JitterTable[i].postP20) < 1e-5f &&
                fabsf(pProj->m[2][1] - g_JitterTable[i].postP21) < 1e-5f) {
                *pProj    = g_JitterTable[i].cleanP;
                *pProjT   = g_JitterTable[i].cleanPT;
                *pProjInv = g_JitterTable[i].cleanPInv;
                *pVP      = g_JitterTable[i].cleanVP;
                *pVPT     = g_JitterTable[i].cleanVPT;
                *pVPInv   = g_JitterTable[i].cleanVPInv;
            }
            g_JitterTable[i].rv = nullptr;
            break;
        }
    }
}

static void __fastcall Hook_RenderView_UpdateMatrices(void* rv, void* /*edxUnused*/) {
    if (!rv || !g_OrigUpdateMatrices) return;
    if (t_InUpdateMatrices) {
        g_OrigUpdateMatrices(rv);
        return;
    }

    ScopedTlsFlag recGuard(t_InUpdateMatrices);
    AcquireSRWLockExclusive(&g_CamLock);

    // Step 1: Strip any previously applied jitter on this RenderView before native updateMatrices runs
    StripJitterFromRenderViewLocked(rv);

    // Step 2: Run Frostbite 2's native updateMatrices under lock (leaf SIMD math, zero locks inside)
    g_OrigUpdateMatrices(rv);

    Mat4f* pView    = (Mat4f*)((uint8_t*)rv + 0x200);
    Mat4f* pViewInv = (Mat4f*)((uint8_t*)rv + 0x280);
    Mat4f* pProj    = (Mat4f*)((uint8_t*)rv + 0x2C0);
    Mat4f* pProjT   = (Mat4f*)((uint8_t*)rv + 0x340);
    Mat4f* pProjInv = (Mat4f*)((uint8_t*)rv + 0x380);
    Mat4f* pVP      = (Mat4f*)((uint8_t*)rv + 0x3C0);
    Mat4f* pVPT     = (Mat4f*)((uint8_t*)rv + 0x400);
    Mat4f* pVPInv   = (Mat4f*)((uint8_t*)rv + 0x440);

    // Step 3: Filter strictly for Main 3D Perspective Camera Views
    int virtW = g_VirtW;
    int virtH = g_VirtH;
    if (virtW <= 0 || virtH <= 0 ||
        fabsf(pProj->m[3][3]) > 1e-4f || fabsf(pProj->m[2][3]) < 0.5f ||
        fabsf(pProj->m[0][0]) < 1e-4f || fabsf(pProj->m[1][1]) < 1e-4f) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    float viewAspect = fabsf(pProj->m[1][1] / pProj->m[0][0]);
    float targetAspect = (float)virtW / (float)virtH;
    if (fabsf(viewAspect - targetAspect) > 0.12f) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    // Reject planar water/mirror reflection views (reflection matrices invert handedness: det3x3 < 0)
    float det3 = pViewInv->m[0][0] * (pViewInv->m[1][1] * pViewInv->m[2][2] - pViewInv->m[1][2] * pViewInv->m[2][1])
               - pViewInv->m[0][1] * (pViewInv->m[1][0] * pViewInv->m[2][2] - pViewInv->m[1][2] * pViewInv->m[2][0])
               + pViewInv->m[0][2] * (pViewInv->m[1][0] * pViewInv->m[2][1] - pViewInv->m[1][1] * pViewInv->m[2][0]);
    if (det3 < 0.1f) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    void* mainRv = GetMainRenderView();
    if (mainRv && rv != mainRv) {
        const float* descTrans = (const float*)((uint8_t*)mainRv + 0x30);
        Mat4f* mainViewInv = (Mat4f*)((uint8_t*)mainRv + 0x280);
        float dx1 = pViewInv->m[3][0] - descTrans[0];
        float dy1 = pViewInv->m[3][1] - descTrans[1];
        float dz1 = pViewInv->m[3][2] - descTrans[2];
        float distSq1 = dx1 * dx1 + dy1 * dy1 + dz1 * dz1;

        float dx2 = pViewInv->m[3][0] - mainViewInv->m[3][0];
        float dy2 = pViewInv->m[3][1] - mainViewInv->m[3][1];
        float dz2 = pViewInv->m[3][2] - mainViewInv->m[3][2];
        float distSq2 = dx2 * dx2 + dy2 * dy2 + dz2 * dz2;

        if (std::min(distSq1, distSq2) > 4.0f) {
            ReleaseSRWLockExclusive(&g_CamLock);
            return;
        }
    }

    // Never suppress Simulation Thread's Frame N+1 update when Render Thread is in Frame N HUD/Present!
    bool isHudCallOnRenderThread = t_InUiDrawHudCall ||
                                   (InterlockedCompareExchange(&g_RenderPost3dPhase, 0, 0) != 0 &&
                                    GetCurrentThreadId() == g_RenderThreadId);
    if (isHudCallOnRenderThread) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    const bool isMainSimView = (mainRv != nullptr && rv == mainRv);
    bool isAuthoritativeWorldView = isMainSimView;
    if (!isAuthoritativeWorldView && mainRv) {
        Mat4f* mainProj = (Mat4f*)((uint8_t*)mainRv + 0x2C0);
        if (fabsf(pProj->m[0][0] - mainProj->m[0][0]) < 0.01f &&
            fabsf(pProj->m[1][1] - mainProj->m[1][1]) < 0.01f &&
            fabsf(pProj->m[2][2] - mainProj->m[2][2]) < 1e-3f &&
            fabsf(pProj->m[3][2] - mainProj->m[3][2]) < 1e-2f) {
            isAuthoritativeWorldView = true;
        }
    }
    if (!isAuthoritativeWorldView) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    bool jitterEnabled = InterlockedCompareExchange(&g_TemporalJitterFlag, 0, 0) != 0;

    // Advance Halton phase once per pipelined Simulation frame as soon as previous frame was latched by Render
    if (isMainSimView && g_SimCamSnapConsumed) {
        g_JitterPhase = (g_JitterPhase + 1u) & 15u;
        ++g_SimCamSeq;
        g_SimCamSnapConsumed = false;
    }

    float jPxX = 0.0f;
    float jPxY = 0.0f;
    if (jitterEnabled) {
        uint32_t idx = (g_JitterPhase & 15u) + 1u;
        jPxX = HaltonSeq(idx, 2u);
        jPxY = HaltonSeq(idx, 3u);
    }

    if (isMainSimView) {
        g_SimCamSnap.seq       = g_SimCamSeq;
        g_SimCamSnap.unjitProj = *pProj;
        g_SimCamSnap.unjitVP   = *pVP;
        g_SimCamSnap.camPos[0] = pViewInv->m[3][0];
        g_SimCamSnap.camPos[1] = pViewInv->m[3][1];
        g_SimCamSnap.camPos[2] = pViewInv->m[3][2];
        g_SimCamSnap.jitterX   = jPxX;
        g_SimCamSnap.jitterY   = jPxY;
        g_SimCamSnap.valid     = true;
    }

    if (!jitterEnabled || (fabsf(jPxX) < 1e-6f && fabsf(jPxY) < 1e-6f)) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    float jxNdc =  (2.0f * jPxX) / (float)virtW;
    float jyNdc = -(2.0f * jPxY) / (float)virtH;

    Mat4f cleanP     = *pProj;
    Mat4f cleanPT    = *pProjT;
    Mat4f cleanPInv  = *pProjInv;
    Mat4f cleanVP    = *pVP;
    Mat4f cleanVPT   = *pVPT;
    Mat4f cleanVPInv = *pVPInv;

    Mat4f jitP = cleanP;
    for (int r = 0; r < 4; ++r) {
        jitP.m[r][0] += jxNdc * jitP.m[r][3];
        jitP.m[r][1] += jyNdc * jitP.m[r][3];
    }

    Mat4f jitVP = {};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            jitVP.m[r][c] = pView->m[r][0] * jitP.m[0][c] +
                            pView->m[r][1] * jitP.m[1][c] +
                            pView->m[r][2] * jitP.m[2][c] +
                            pView->m[r][3] * jitP.m[3][c];
        }
    }

    Mat4f jitPInv = cleanPInv;
    Mat4f jitVPInv = cleanVPInv;
    if (!InvertMat4f(jitP, jitPInv) || !InvertMat4f(jitVP, jitVPInv)) {
        ReleaseSRWLockExclusive(&g_CamLock);
        return;
    }

    Mat4f jitPT  = TransposeMat4(jitP);
    Mat4f jitVPT = TransposeMat4(jitVP);

    *pProj    = jitP;
    *pProjT   = jitPT;
    *pProjInv = jitPInv;
    *pVP      = jitVP;
    *pVPT     = jitVPT;
    *pVPInv   = jitVPInv;

    int slot = -1;
    for (int i = 0; i < kJitterTableSlots; ++i) {
        if (g_JitterTable[i].rv == rv) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < kJitterTableSlots; ++i) {
            if (g_JitterTable[i].rv == nullptr) { slot = i; break; }
        }
    }
    if (slot < 0) {
        uint64_t oldestSeq = UINT64_MAX;
        slot = 0;
        for (int i = 0; i < kJitterTableSlots; ++i) {
            if (g_JitterTable[i].rv != mainRv && g_JitterTable[i].frameSeq < oldestSeq) {
                oldestSeq = g_JitterTable[i].frameSeq;
                slot = i;
            }
        }
    }
    JitteredViewEntry& rec = g_JitterTable[slot];
    rec.rv        = rv;
    rec.frameSeq  = g_SimCamSeq;
    rec.cleanP    = cleanP;
    rec.cleanPT   = cleanPT;
    rec.cleanPInv = cleanPInv;
    rec.cleanVP   = cleanVP;
    rec.cleanVPT  = cleanVPT;
    rec.cleanVPInv= cleanVPInv;
    rec.postP00   = jitP.m[0][0];
    rec.postP11   = jitP.m[1][1];
    rec.postP20   = jitP.m[2][0];
    rec.postP21   = jitP.m[2][1];

    ReleaseSRWLockExclusive(&g_CamLock);
}

static void LatchRenderCameraIfNeeded() {
    if (g_RenderCamLatchedThisFrame) return;
    void* mainRv = GetMainRenderView();
    AcquireSRWLockExclusive(&g_CamLock);
    if (!mainRv) {
        g_SimCamSnap.valid = false;
        g_StaleCamSeqFrames = 0;
    } else if (g_SimCamSnap.valid) {
        bool isFreshSeq = (g_SimCamSnap.seq != g_LastConsumedCamSeq);
        if (isFreshSeq) {
            g_LastConsumedCamSeq = g_SimCamSnap.seq;
            g_StaleCamSeqFrames = 0;
        } else if (g_StaleCamSeqFrames < 100u) {
            ++g_StaleCamSeqFrames;
        }
        if (g_StaleCamSeqFrames <= 2u) {
            g_LatchedRenderCam = g_SimCamSnap;
            g_RenderCamFreshThisFrame = isFreshSeq;
            g_SimCamSnapConsumed = true;
            g_RenderCamLatchedThisFrame = true;
        }
    }
    ReleaseSRWLockExclusive(&g_CamLock);
}

// ============================================================================
// Core Pre-HUD 3D Reconstruction & Anti-Aliasing Execution
// ============================================================================
static bool IsF11InspectCurrentlyArmed() {
    if (!g_F11InspectArmed || g_F11ArmTick == 0) return false;
    if ((GetTickCount64() - g_F11ArmTick) >= 2800ULL) {
        g_F11InspectArmed = false;
        return false;
    }
    return true;
}

static float ComputeEffectiveOsdAlpha() {
    IsF11InspectCurrentlyArmed();
    if (g_Cfg.osdMode == 1 || g_Cfg.osdMode == 2) {
        return 1.0f;
    }
    if (!g_Cfg.showToast || g_ToastStartTick == 0) {
        return 0.0f;
    }
    ULONGLONG elapsed = GetTickCount64() - g_ToastStartTick;
    if (elapsed >= 2800ULL) {
        return 0.0f;
    }
    return (elapsed < 2250ULL) ? 1.0f : (float)(2800ULL - elapsed) / 550.0f;
}

static bool EnsureLatencyQueriesCreated() {
    if (!g_Device) return false;
    if (!g_LatencyFence && g_Device5) {
        g_Device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void**)&g_LatencyFence);
        g_LatencyFenceSignaled = 0;
    }
    for (int i = 0; i < kLatRingSlots; ++i) {
        if (!g_LatSlots[i].disjoint) {
            D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
            if (FAILED(g_Device->CreateQuery(&qd, &g_LatSlots[i].disjoint))) return false;
        }
        if (!g_LatSlots[i].tsBegin) {
            D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP, 0 };
            if (FAILED(g_Device->CreateQuery(&qd, &g_LatSlots[i].tsBegin))) return false;
        }
        if (!g_LatSlots[i].tsEnd) {
            D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP, 0 };
            if (FAILED(g_Device->CreateQuery(&qd, &g_LatSlots[i].tsEnd))) return false;
        }
    }
    return true;
}

static void AbortActiveLatencyQuery() {
    if (g_LatActiveSlot >= 0 && g_LatActiveSlot < kLatRingSlots && g_Context) {
        ScopedTlsFlag internalGuard(t_InInternalContextCall);
        GpuLatQuerySlot& s = g_LatSlots[g_LatActiveSlot];
        if (s.tsEnd) g_Context->End(s.tsEnd);
        if (s.disjoint) g_Context->End(s.disjoint);
        s.inFlight = false;
    }
    g_LatActiveSlot = -1;
    g_CurFrameCpuStartQpcMs = 0.0;
}

static void ReleaseLatencyQueries() {
    AbortActiveLatencyQuery();
    for (int i = 0; i < kLatRingSlots; ++i) {
        SafeRelease(g_LatSlots[i].disjoint);
        SafeRelease(g_LatSlots[i].tsBegin);
        SafeRelease(g_LatSlots[i].tsEnd);
        g_LatSlots[i] = GpuLatQuerySlot{};
    }
    SafeRelease(g_LatencyFence);
    g_LatencyFenceSignaled = 0;
    g_LatWriteSlot = 0;
}

static void HarvestCompletedLatencyQueries() {
    if (!g_Context) return;
    ScopedTlsFlag internalGuard(t_InInternalContextCall);
    for (int i = 0; i < kLatRingSlots; ++i) {
        if (i == g_LatActiveSlot || !g_LatSlots[i].inFlight) continue;
        GpuLatQuerySlot& s = g_LatSlots[i];
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        HRESULT hrDj = g_Context->GetData(s.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hrDj != S_OK) continue;
        UINT64 t0 = 0, t1 = 0;
        HRESULT hr0 = g_Context->GetData(s.tsBegin, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        HRESULT hr1 = g_Context->GetData(s.tsEnd,   &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr0 != S_OK || hr1 != S_OK) continue;
        s.inFlight = false;
        if (!dj.Disjoint && dj.Frequency > 0 && t1 >= t0) {
            double gpuSpanMs = (double)(t1 - t0) * 1000.0 / (double)dj.Frequency;
            double totalLatMs = std::max(s.cpuBuildMs, gpuSpanMs) + (double)s.queuedAhead * gpuSpanMs;
            if (totalLatMs > 0.05 && totalLatMs < 250.0) {
                g_OsdLatMsAccum += (float)totalLatMs;
                ++g_OsdLatMsSamples;
                if (g_OsdDisplayedLatMs <= 0.01f) g_OsdDisplayedLatMs = (float)totalLatMs;
            }
        }
    }
}

static void BeginFrameLatencyMeasurementOnContext() {
    if (ComputeEffectiveOsdAlpha() <= 0.001f) return;
    if (g_CurFrameCpuStartQpcMs > 0.0 || !g_Context || !g_Device) return;
    g_CurFrameCpuStartQpcMs = GetQpcMs();
    if (!EnsureLatencyQueriesCreated() || g_LatActiveSlot >= 0) return;

    HarvestCompletedLatencyQueries();
    int slot = g_LatWriteSlot;
    if (g_LatSlots[slot].inFlight) return; // All 4 slots still in-flight on GPU; skip cleanly without stalling
    ScopedTlsFlag internalGuard(t_InInternalContextCall);
    g_Context->Begin(g_LatSlots[slot].disjoint);
    g_Context->End(g_LatSlots[slot].tsBegin);
    g_LatActiveSlot = slot;
    g_LatWriteSlot = (slot + 1) % kLatRingSlots;
}

static void EndFrameLatencyMeasurementBeforePresent() {
    if (g_LatActiveSlot < 0 || !g_Context) return;
    double nowMs = GetQpcMs();
    double cpuMs = (g_CurFrameCpuStartQpcMs > 0.0 && nowMs >= g_CurFrameCpuStartQpcMs)
                   ? (nowMs - g_CurFrameCpuStartQpcMs)
                   : 0.0;
    uint32_t queuedAhead = 0;
    if (g_LatencyFence && g_Context4 && g_LatencyFenceSignaled > 0) {
        uint64_t done = g_LatencyFence->GetCompletedValue();
        if (g_LatencyFenceSignaled > done) {
            uint64_t diff = g_LatencyFenceSignaled - done;
            queuedAhead = (diff > 4ULL) ? 4u : (uint32_t)diff;
        }
    }
    ScopedTlsFlag internalGuard(t_InInternalContextCall);
    GpuLatQuerySlot& s = g_LatSlots[g_LatActiveSlot];
    g_Context->End(s.tsEnd);
    g_Context->End(s.disjoint);
    s.cpuBuildMs = (cpuMs >= 0.0 && cpuMs < 150.0) ? cpuMs : 0.0;
    s.queuedAhead = queuedAhead;
    s.inFlight = true;
    g_LatActiveSlot = -1;
}

static void ResetOsdFrameMetrics() {
    g_OsdFpsWindowStartMs = 0.0;
    g_OsdFpsAccumFrames   = 0;
    g_OsdDisplayedFps     = 0;
    g_OsdDisplayed1PctFps = 0;
    g_OsdGpuMsAccum       = 0.0f;
    g_OsdGpuMsSamples     = 0;
    g_OsdDisplayedGpuMs   = 0.0f;
    g_OsdLatMsAccum       = 0.0f;
    g_OsdLatMsSamples     = 0;
    g_OsdDisplayedLatMs   = 0.0f;
    g_FrameDtRingCount    = 0;
    g_FrameDtRingCursor   = 0;
    g_PrevPresentQpcMs    = 0.0;
}

static void UpdateOsdFrameMetrics() {
    double nowMs = GetQpcMs();
    if (g_PrevPresentQpcMs > 0.0 && nowMs > g_PrevPresentQpcMs) {
        double dt = nowMs - g_PrevPresentQpcMs;
        if (dt > 0.1 && dt < 500.0) {
            g_FrameDtRingMs[g_FrameDtRingCursor] = (float)dt;
            g_FrameDtRingCursor = (g_FrameDtRingCursor + 1u) & 127u;
            if (g_FrameDtRingCount < 128u) ++g_FrameDtRingCount;
        }
    }
    g_PrevPresentQpcMs = nowMs;

    HarvestCompletedLatencyQueries();

    if (g_OsdFpsWindowStartMs <= 0.0 || nowMs < g_OsdFpsWindowStartMs) {
        g_OsdFpsWindowStartMs = nowMs;
        g_OsdFpsAccumFrames = 0;
        g_OsdGpuMsAccum = 0.0f;
        g_OsdGpuMsSamples = 0;
        g_OsdLatMsAccum = 0.0f;
        g_OsdLatMsSamples = 0;
        return;
    }
    ++g_OsdFpsAccumFrames;

    if (g_Cfg.aaMode == 4 && IsDlaaWorkerReady() && g_Shm &&
        g_LastDlaa3dPresentFrame > 0 && (g_PresentFrameCount - g_LastDlaa3dPresentFrame) <= 2u) {
        LONG bits = InterlockedCompareExchange((volatile LONG*)&g_Shm->lastGpuMs, 0, 0);
        float ms = 0.0f;
        memcpy(&ms, &bits, sizeof(ms));
        if (ms > 0.005f && ms < 50.0f) {
            g_OsdGpuMsAccum += ms;
            ++g_OsdGpuMsSamples;
            if (g_OsdDisplayedGpuMs <= 0.005f) g_OsdDisplayedGpuMs = ms;
        }
    }

    double elapsedMs = nowMs - g_OsdFpsWindowStartMs;
    double targetWinMs = (g_OsdDisplayedFps == 0) ? 120.0 : 350.0;
    if (elapsedMs >= targetWinMs && elapsedMs > 1.0) {
        int fps = (int)((double)g_OsdFpsAccumFrames * 1000.0 / elapsedMs + 0.5);
        if (fps < 1) fps = 1;
        if (fps > 9999) fps = 9999;
        g_OsdDisplayedFps = fps;

        if (g_FrameDtRingCount >= 4u) {
            float sorted[128];
            uint32_t n = g_FrameDtRingCount;
            for (uint32_t i = 0; i < n; ++i) sorted[i] = g_FrameDtRingMs[i];
            uint32_t kWorst = std::max(1u, (n + 99u) / 100u);
            std::partial_sort(sorted, sorted + kWorst, sorted + n, [](float a, float b) { return a > b; });
            float sumWorst = 0.0f;
            for (uint32_t i = 0; i < kWorst; ++i) sumWorst += sorted[i];
            float avgWorstMs = sumWorst / (float)kWorst;
            int lowFps = (avgWorstMs > 0.1f) ? (int)(1000.0f / avgWorstMs + 0.5f) : fps;
            if (lowFps < 1) lowFps = 1;
            if (lowFps > fps) lowFps = fps;
            g_OsdDisplayed1PctFps = lowFps;
        } else {
            g_OsdDisplayed1PctFps = fps;
        }

        if (g_OsdLatMsSamples > 0) {
            g_OsdDisplayedLatMs = g_OsdLatMsAccum / (float)g_OsdLatMsSamples;
        }

        if (g_OsdGpuMsSamples > 0) {
            g_OsdDisplayedGpuMs = g_OsdGpuMsAccum / (float)g_OsdGpuMsSamples;
        } else if (g_LastDlaa3dPresentFrame == 0 || (g_PresentFrameCount - g_LastDlaa3dPresentFrame) > 24u) {
            g_OsdDisplayedGpuMs = 0.0f;
        }

        g_OsdFpsWindowStartMs = nowMs;
        g_OsdFpsAccumFrames = 0;
        g_OsdGpuMsAccum = 0.0f;
        g_OsdGpuMsSamples = 0;
        g_OsdLatMsAccum = 0.0f;
        g_OsdLatMsSamples = 0;
    }
}

static void BuildTopOsdStrip(OsdStripData& out) {
    for (int i = 0; i < 112; ++i) out.packedChars[i] = 32u;
    int len = 0;
    auto appendTok = [&](const char* s, uint32_t colorTag) {
        if (!s) return;
        for (int i = 0; s[i] != '\0' && len < 112; ++i) {
            char c = s[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            out.packedChars[len++] = ((colorTag & 0xFFu) << 8) | (uint32_t)(uint8_t)c;
        }
    };

    char buf[40] = { 0 };
    appendTok("FPS ", 1u);
    if (g_OsdDisplayedFps > 0) {
        _snprintf_s(buf, _TRUNCATE, "%d", g_OsdDisplayedFps);
        appendTok(buf, 0u);
        if (g_OsdDisplayed1PctFps > 0) {
            appendTok(" 1% ", 1u);
            _snprintf_s(buf, _TRUNCATE, "%d", g_OsdDisplayed1PctFps);
            appendTok(buf, 0u);
        }
    } else {
        appendTok("--", 0u);
    }

    appendTok(" | ", 4u);
    appendTok("LAT ", 1u);
    if (g_OsdDisplayedLatMs > 0.01f) {
        _snprintf_s(buf, _TRUNCATE, "%.1fMS", g_OsdDisplayedLatMs);
        appendTok(buf, (g_OsdDisplayedLatMs > 16.5f) ? 3u : 0u);
    } else {
        appendTok("--", 0u);
    }

    Bf3DlaaShm* shm = g_Shm;
    if (g_Cfg.osdMode != 0 && shm &&
        InterlockedCompareExchange((volatile LONG*)&shm->nvTelemetryEnable, 0, 0) != 0 &&
        InterlockedCompareExchange((volatile LONG*)&shm->nvTelemetryValid, 0, 0) != 0) {
        uint32_t gpuUtil = (uint32_t)InterlockedCompareExchange((volatile LONG*)&shm->nvGpuUtilPct, 0, 0);
        uint32_t gpuPwr  = (uint32_t)InterlockedCompareExchange((volatile LONG*)&shm->nvGpuPowerW, 0, 0);
        uint32_t gpuTmp  = (uint32_t)InterlockedCompareExchange((volatile LONG*)&shm->nvGpuTempC, 0, 0);
        appendTok(" | ", 4u);
        appendTok("GPU ", 1u);
        if (gpuPwr > 0 && gpuTmp > 0) {
            _snprintf_s(buf, _TRUNCATE, "%u%% %uW %uC", gpuUtil, gpuPwr, gpuTmp);
        } else if (gpuPwr > 0) {
            _snprintf_s(buf, _TRUNCATE, "%u%% %uW", gpuUtil, gpuPwr);
        } else {
            _snprintf_s(buf, _TRUNCATE, "%u%%", gpuUtil);
        }
        appendTok(buf, 0u);
    }

    appendTok(" | ", 4u);
    bool workerReady = (g_Cfg.aaMode == 4 && IsDlaaWorkerReady());
    bool ran3dRecently = workerReady && g_LastDlaa3dPresentFrame > 0 &&
                         (g_PresentFrameCount - g_LastDlaa3dPresentFrame) <= 15u;
    char pCh = (g_Cfg.dlssPreset == 11) ? 'K' : ((g_Cfg.dlssPreset == 10) ? 'J' : ((g_Cfg.dlssPreset == 5) ? 'E' : 'D'));

    if (workerReady && ran3dRecently) {
        out.stateCode = 1.0f;
        _snprintf_s(buf, _TRUNCATE, "DLAA-%c ", pCh);
        appendTok(buf, 2u);
        float ms = g_OsdDisplayedGpuMs;
        if (ms <= 0.005f && shm) {
            LONG bits = InterlockedCompareExchange((volatile LONG*)&shm->lastGpuMs, 0, 0);
            memcpy(&ms, &bits, sizeof(ms));
        }
        if (ms > 0.005f) {
            _snprintf_s(buf, _TRUNCATE, "%.2fMS", ms);
            appendTok(buf, 0u);
        } else {
            appendTok("ON", 2u);
        }
        if (g_Cfg.nvDlssIndicator) {
            appendTok(" [NV]", 2u);
        }
    } else if (workerReady) {
        out.stateCode = 0.0f;
        _snprintf_s(buf, _TRUNCATE, "DLAA-%c ", pCh);
        appendTok(buf, 2u);
        appendTok("READY", 3u);
        if (g_Cfg.nvDlssIndicator) {
            appendTok(" [NV]", 2u);
        }
    } else if (g_Cfg.aaMode == 4) {
        out.stateCode = 0.0f;
        appendTok("TAA-FALLBACK", 3u);
    } else if (g_Cfg.aaMode == 2) {
        out.stateCode = 0.0f;
        appendTok("MV-TAA ", 3u);
        appendTok("ON", 0u);
    } else if (g_Cfg.aaMode == 1) {
        out.stateCode = 0.0f;
        appendTok("EDGE SMAA", 3u);
    } else if (g_Cfg.aaMode == 0) {
        out.stateCode = 0.0f;
        appendTok("CAS ONLY", 3u);
    } else {
        out.stateCode = -1.0f;
        appendTok("BYPASS OFF", 4u);
    }

    if (g_VirtW != g_PhysW || g_VirtH != g_PhysH) {
        appendTok(" | ", 4u);
        _snprintf_s(buf, _TRUNCATE, "%d>%dP", g_VirtH, g_PhysH);
        appendTok(buf, 0u);
    }

    appendTok(" | ", 4u);
    int casPct = (int)(g_Cfg.casSharpness * 100.0f + 0.5f);
    if (g_Cfg.aaMode == 3) {
        appendTok("CAS ", 1u);
        appendTok("OFF", 4u);
    } else if (IsF11InspectCurrentlyArmed()) {
        _snprintf_s(buf, _TRUNCATE, "CAS %d%% [F11]", casPct);
        appendTok(buf, 3u);
    } else {
        appendTok("CAS ", 1u);
        _snprintf_s(buf, _TRUNCATE, "%d%%", casPct);
        appendTok(buf, 0u);
    }

    int sc = (g_PhysH >= 1800) ? 2 : 1;
    int unscaledTextW = (len > 0) ? (len * 6 - 2) : 0;
    int boxW = (8 + unscaledTextW + 7) * sc;
    int boxH = 17 * sc;
    int boxY = 4 * sc;
    int posMode = (g_Cfg.osdMode == 1 || g_Cfg.osdMode == 2) ? g_Cfg.osdMode : g_LastActiveOsdPos;
    int boxX = (posMode == 2) ? (g_PhysW - boxW - 8 * sc) : ((g_PhysW - boxW) / 2);
    if (boxX < 0) boxX = 0;
    if (boxY < 0) boxY = 0;
    if (boxX + boxW > g_PhysW) boxW = std::max(0, g_PhysW - boxX);
    if (boxY + boxH > g_PhysH) boxH = std::max(0, g_PhysH - boxY);

    out.boxX = boxX;
    out.boxY = boxY;
    out.boxW = boxW;
    out.boxH = boxH;
}

static void FillConstantBuffer(
    float toastAlpha,
    int effectiveAaMode,
    bool hasValidMvs,
    float jitterX,
    float jitterY,
    float worldMinZ,
    float worldMaxZ,
    float weaponMaxZ,
    UINT depthSamples,
    const Mat4f& reprojMat,
    const Mat4f& unjitProj,
    int srcDecodeMode, // -1 = use g_UseHardwareSrgbSrv, 1 = source already in target space (no decode), 0 = software sRGB->Linear decode
    const OsdStripData* osd = nullptr)
{
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(g_Context->Map(g_ConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;

    SsaaConstants cb = {};
    cb.virtSize[0]    = (float)g_VirtW;
    cb.virtSize[1]    = (float)g_VirtH;
    cb.invVirtSize[0] = 1.0f / (float)g_VirtW;
    cb.invVirtSize[1] = 1.0f / (float)g_VirtH;
    cb.physSize[0]    = (float)g_PhysW;
    cb.physSize[1]    = (float)g_PhysH;
    cb.invPhysSize[0] = 1.0f / (float)g_PhysW;
    cb.invPhysSize[1] = 1.0f / (float)g_PhysH;
    cb.casSharpness   = g_Cfg.casSharpness;
    cb.aaMode         = effectiveAaMode;
    cb.historyValid   = g_HistoryValid ? 1 : 0;
    cb.srcIsHwSrgb    = (srcDecodeMode < 0) ? (g_UseHardwareSrgbSrv ? 1 : 0) : (srcDecodeMode != 0 ? 1 : 0);
    cb.toastAlpha     = toastAlpha;
    cb.hasMotionVecs  = hasValidMvs ? (1 | (g_Cfg.nearWeaponAttenuation ? 2 : 0)) : 0;
    cb.jitterPx[0]    = jitterX;
    cb.jitterPx[1]    = jitterY;
    cb.worldMinZ      = worldMinZ;
    cb.worldSpanZ     = (worldMaxZ - worldMinZ > 0.05f) ? (worldMaxZ - worldMinZ) : 1.0f;
    cb.weaponCutoffZ  = (worldMinZ > 0.01f) ? worldMinZ : weaponMaxZ;
    cb.depthSamples   = (int)depthSamples;
    cb.projA          = unjitProj.m[2][2];
    cb.projB          = unjitProj.m[3][2];
    cb.projS          = unjitProj.m[2][3];
    cb.toastState     = osd ? osd->stateCode : 0.0f;
    cb.reprojMat      = reprojMat;

    if (osd && toastAlpha > 0.001f) {
        cb.osdRect[0] = osd->boxX;
        cb.osdRect[1] = osd->boxY;
        cb.osdRect[2] = osd->boxW;
        cb.osdRect[3] = osd->boxH;
        memcpy(cb.osdChars, osd->packedChars, sizeof(cb.osdChars));
    }

    memcpy(mapped.pData, &cb, sizeof(cb));
    g_Context->Unmap(g_ConstantBuffer, 0);
}

static void SetupSubRectPassState(FLOAT vpX, FLOAT vpY, FLOAT vpW, FLOAT vpH) {
    D3D11_VIEWPORT vp = { vpX, vpY, vpW, vpH, 0.0f, 1.0f };
    g_Context->RSSetViewports(1, &vp);
    g_Context->RSSetState(g_SolidRasterState);
    const FLOAT zeroFactor[4] = { 0, 0, 0, 0 };
    g_Context->OMSetBlendState(g_OpaqueBlendState, zeroFactor, 0xFFFFFFFF);
    g_Context->OMSetDepthStencilState(g_DisabledDepthState, 0);
    g_Context->IASetInputLayout(nullptr);
    g_Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_Context->VSSetShader(g_FullscreenVS, nullptr, 0);
    g_Context->GSSetShader(nullptr, nullptr, 0);
    g_Context->HSSetShader(nullptr, nullptr, 0);
    g_Context->DSSetShader(nullptr, nullptr, 0);
    ID3D11SamplerState* samplers[2] = { g_LinearClampSampler, g_PointClampSampler };
    g_Context->PSSetSamplers(0, 2, samplers);
    g_Context->PSSetConstantBuffers(0, 1, &g_ConstantBuffer);
}

static void SetupFullscreenPassState(UINT vpW, UINT vpH) {
    SetupSubRectPassState(0.0f, 0.0f, (FLOAT)vpW, (FLOAT)vpH);
}

static void ExecutePreHud3dReconstruction(bool allowTemporal) {
    if (!g_Cfg.enabled || g_Cfg.aaMode == 3 || g_PreHudProcessedThisFrame) return;
    if (!g_Context || !g_VirtualSRV || !g_VirtualUnormRTV || !g_PostRTV || !g_PostSRV) return;
    if (!EnsureShadersCompiled()) return;

    LatchRenderCameraIfNeeded();

    ID3D11ShaderResourceView* bestDepthSRV = nullptr;
    ID3D11Resource* bestDepthRes = nullptr;
    UINT bestDepthSamples = 1;
    float slotWeaponMaxZ = 0.0f;
    float slotWorldMinZ = 0.0f;
    float slotWorldMaxZ = 1.0f;

    AcquireSRWLockShared(&g_DepthCacheLock);
    uint32_t bestBinds = 0;
    for (int i = 0; i < kDepthCacheSlots; ++i) {
        if (g_DepthCache[i].srv && g_DepthCache[i].frameBinds > bestBinds) {
            bestBinds        = g_DepthCache[i].frameBinds;
            bestDepthSRV     = g_DepthCache[i].srv;
            bestDepthRes     = g_DepthCache[i].res;
            bestDepthSamples = g_DepthCache[i].samples;
            slotWeaponMaxZ   = g_DepthCache[i].weaponMaxDepth;
            slotWorldMinZ    = g_DepthCache[i].worldMinDepth;
            slotWorldMaxZ    = g_DepthCache[i].worldMaxDepth;
        }
    }
    if (bestDepthSRV) bestDepthSRV->AddRef();
    ReleaseSRWLockShared(&g_DepthCacheLock);

    const CamFrameSnapshot& cam = g_LatchedRenderCam;
    bool camValidThisFrame = g_RenderCamLatchedThisFrame && cam.valid;
    bool hasValidDepthAndCam = allowTemporal && g_SceneDepthCapturedThisFrame && bestDepthSRV != nullptr && camValidThisFrame;

    if (hasValidDepthAndCam) {
        uint32_t desiredFlags = BF3_NGX_DLSS_FLAG_MV_LOW_RES |
                                ((cam.unjitProj.m[3][2] > 0.0f) ? BF3_NGX_DLSS_FLAG_DEPTH_INVERTED : 0u);
        if (desiredFlags != g_CurrentNgxFlags) {
            g_CurrentNgxFlags = desiredFlags;
            g_PendingBridgeCheck = true;
        }
    }

    bool depthSourceChanged = (bestDepthRes != nullptr && g_PrevBestDepthRes != nullptr &&
                               (bestDepthRes != g_PrevBestDepthRes || bestDepthSamples != g_PrevBestDepthSamples));

    bool frameGap = allowTemporal &&
                    ((g_LastTemporalPresentFrame == 0) || ((g_PresentFrameCount - g_LastTemporalPresentFrame) > 2u));
    if (frameGap) {
        g_PrevCameraValid = false;
        g_ForceDlaaReset = true;
        if (!g_RenderCamFreshThisFrame) {
            AcquireSRWLockExclusive(&g_CamLock);
            g_SimCamSnap.valid = false;
            ReleaseSRWLockExclusive(&g_CamLock);
            camValidThisFrame = false;
            hasValidDepthAndCam = false;
        }
    }

    // True camera cut check (strictly decoupled from g_ForceDlaaReset so Mode 2 MV-TAA accumulates properly!)
    bool cameraCut = !g_PrevCameraValid || depthSourceChanged;
    if (g_PrevCameraValid && camValidThisFrame) {
        float dx = cam.camPos[0] - g_PrevCamPos[0];
        float dy = cam.camPos[1] - g_PrevCamPos[1];
        float dz = cam.camPos[2] - g_PrevCamPos[2];
        if ((dx * dx + dy * dy + dz * dz) > 36.0f) cameraCut = true;
        if (g_PrevProjYScale > 0.01f && fabsf(cam.unjitProj.m[1][1] - g_PrevProjYScale) / g_PrevProjYScale > 0.22f) {
            cameraCut = true;
        }
    }
    if (cameraCut) {
        g_HistoryValid = false;
    }

    Mat4f reprojMat = {};
    reprojMat.m[0][0] = reprojMat.m[1][1] = reprojMat.m[2][2] = reprojMat.m[3][3] = 1.0f;
    if (hasValidDepthAndCam && g_PrevCameraValid && !cameraCut) {
        reprojMat = ComputeReprojectionMat4(cam.unjitVP, g_PrevUnjitVP);
    }

    // Check if any previously timed-out DX12 frame has now finished on GPU or rolled back cleanly
    if (g_DlaaUnwaitedFrame > 0) {
        Bf3DlaaShm* qs = g_Shm;
        const bool gpuDone = !g_SharedFenceOut || g_SharedFenceOut->GetCompletedValue() >= g_DlaaUnwaitedFrame;
        const bool rolledBack = qs &&
            (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&qs->targetFrame, 0, 0) < g_DlaaUnwaitedFrame &&
            (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&qs->claimedFrame, 0, 0) < g_DlaaUnwaitedFrame &&
            (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&qs->submittedFrame, 0, 0) < g_DlaaUnwaitedFrame;
        if (gpuDone || rolledBack) {
            g_DlaaUnwaitedFrame = 0;
        }
    }

    bool canAttemptDx12 = allowTemporal && (g_Cfg.aaMode == 4) && hasValidDepthAndCam &&
                          IsDlaaWorkerReady() && (g_DlaaUnwaitedFrame == 0) &&
                          g_SharedColorRTV && g_SharedDepthRTV && g_SharedMVecsRTV && g_SharedOutSRV;
    if (g_Cfg.aaMode == 4 && !IsDlaaWorkerReady() && !g_WorkerFailedPermanently) {
        g_PendingBridgeCheck = true;
    }

    D3d11StateBackup backup;
    backup.Capture(g_Context);
    {
        ScopedTlsFlag internalGuard(t_InInternalContextCall);

        ID3D11ShaderResourceView* nullSrvs[4] = {};
        ID3D11RenderTargetView* nullRtvs[3] = {};
        g_Context->PSSetShaderResources(0, 4, nullSrvs);
        g_Context->OMSetRenderTargets(3, nullRtvs, nullptr);
        SetupFullscreenPassState((UINT)g_VirtW, (UINT)g_VirtH);

        bool ranDx12Dlaa = false;

        // Path 1: Zero-Copy Native 64-bit DirectX 12 DLSS 4 Transformer DLAA on RTX 5090
        if (canAttemptDx12) {
            const bool feedSrgbLdr = g_Cfg.dlssLdrSrgbInput && (g_VirtualUnormSRV != nullptr);
            FillConstantBuffer(0.0f, 4, true, cam.jitterX, cam.jitterY,
                               slotWorldMinZ, slotWorldMaxZ, slotWeaponMaxZ, bestDepthSamples,
                               reprojMat, cam.unjitProj, feedSrgbLdr ? 1 : -1);

            ID3D11RenderTargetView* prepRtvs[3] = { g_SharedColorRTV, g_SharedDepthRTV, g_SharedMVecsRTV };
            g_Context->OMSetRenderTargets(3, prepRtvs, nullptr);
            ID3D11ShaderResourceView* prepSrvs[4] = { feedSrgbLdr ? g_VirtualUnormSRV : g_VirtualSRV, nullptr, nullptr, bestDepthSRV };
            g_Context->PSSetShaderResources(0, 4, prepSrvs);
            g_Context->PSSetShader((bestDepthSamples > 1) ? g_PrepInputsMsaaPS : g_PrepInputsNoMsaaPS, nullptr, 0);
            g_Context->Draw(3, 0);
            g_Context->PSSetShaderResources(0, 4, nullSrvs);
            g_Context->OMSetRenderTargets(3, nullRtvs, nullptr);

            Bf3DlaaShm* shm = g_Shm;
            if (shm) {
                uint64_t frameId = ++g_DlaaFrameSeq;
                Bf3DlaaFrameParams& fp = shm->frames[frameId & 3u];
                fp.jitterX      = cam.jitterX;
                fp.jitterY      = cam.jitterY;
                fp.mvScaleX     = 1.0f;
                fp.mvScaleY     = 1.0f;
                fp.resetHistory = (cameraCut || g_ForceDlaaReset) ? 1 : 0;
                fp.pad          = 0;
                MemoryBarrier();

                bool submitted = false;
                bool workerEvalFailed = false;
                if (SUCCEEDED(g_Context4->Signal(g_SharedFenceIn, frameId))) {
                    g_Context->Flush();
                    InterlockedExchange64((volatile LONG64*)&shm->targetFrame, (LONG64)frameId);
                    SetEvent(g_WakeEvent);

                    // High-precision QPC spin/yield wait (eliminates 15.625ms GetTickCount64 false-timeout race!)
                    double spinStartMs = GetQpcMs();
                    uint32_t spins = 0;
                    while (true) {
                        uint64_t sub = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->submittedFrame, 0, 0);
                        if (sub >= frameId) {
                            submitted = true;
                            uint64_t failId = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->failedFrame, 0, 0);
                            workerEvalFailed = (failId == frameId);
                            break;
                        }
                        ++spins;
                        if ((spins & 255u) == 0) {
                            if (shm->workerState != BF3_DLAA_STATE_READY ||
                                (GetQpcMs() - spinStartMs) > 15.0 ||
                                !IsDlaaWorkerProcessAlive()) {
                                break;
                            }
                        }
                        if (spins <= 2048u) {
                            YieldProcessor();
                        } else {
                            SwitchToThread();
                        }
                    }

                    if (!submitted) {
                        // Atomically clear targetFrame to 0 (no pending work) so consecutive timeouts never revive frameId - 1
                        InterlockedCompareExchange64((volatile LONG64*)&shm->targetFrame, 0, (LONG64)frameId);
                        uint64_t claimed = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->claimedFrame, 0, 0);
                        if (claimed >= frameId) {
                            g_DlaaUnwaitedFrame = frameId;
                        }
                        g_ForceDlaaReset = true;
                        double nowMs = GetQpcMs();
                        if ((nowMs - g_LastTimeoutLogQpcMs) > 1000.0) {
                            g_LastTimeoutLogQpcMs = nowMs;
                            WriteLog("[WARN] DX12 DLAA frame %llu timed out (>15ms QPC); seamless fallback to local MV-TAA",
                                     (unsigned long long)frameId);
                        }
                        if (!IsDlaaWorkerProcessAlive() || shm->workerState == BF3_DLAA_STATE_ERROR) {
                            g_PendingBridgeCheck = true;
                        }
                    }
                }

                if (submitted) {
                    HRESULT hrWait = g_Context4->Wait(g_SharedFenceOut, frameId);
                    if (FAILED(hrWait)) {
                        g_DlaaUnwaitedFrame = frameId;
                        g_ForceDlaaReset = true;
                        g_PendingBridgeCheck = true;
                    } else if (!workerEvalFailed) {
                        g_ForceDlaaReset = false;
                        g_HistoryValid = false; // Invalidate TAA history while DLSS is active

                        // Decode DLSS sRGB LDR output -> Linear for FidelityFX CAS when feedSrgbLdr is enabled
                        FillConstantBuffer(0.0f, 4, true, cam.jitterX, cam.jitterY,
                                           slotWorldMinZ, slotWorldMaxZ, slotWeaponMaxZ, bestDepthSamples,
                                           reprojMat, cam.unjitProj, feedSrgbLdr ? 0 : 1);
                        g_Context->OMSetRenderTargets(1, &g_VirtualUnormRTV, nullptr);
                        ID3D11ShaderResourceView* casSrvs[4] = { g_SharedOutSRV, nullptr, nullptr, nullptr };
                        g_Context->PSSetShaderResources(0, 4, casSrvs);
                        g_Context->PSSetShader(g_CasWritebackPS, nullptr, 0);
                        g_Context->Draw(3, 0);
                        g_Context->PSSetShaderResources(0, 4, nullSrvs);
                        ranDx12Dlaa = true;
                        g_LastDlaa3dPresentFrame = g_PresentFrameCount;
                    } else {
                        g_ForceDlaaReset = true;
                    }
                    if (shm->workerState == BF3_DLAA_STATE_ERROR) {
                        g_PendingBridgeCheck = true;
                    }
                }
            }
        }

        // Path 2: In-Process Pre-HUD Motion-Vector YCoCg TAA / Edge SMAA / CAS (Modes 2, 1, 0, or DLAA fallback)
        if (!ranDx12Dlaa) {
            if (g_Cfg.aaMode == 4) {
                g_ForceDlaaReset = true; // Ensure DLSS resets history on next active DLAA frame
            }
            int effectiveMode = allowTemporal ? ((g_Cfg.aaMode == 4) ? 2 : g_Cfg.aaMode)
                                              : ((g_Cfg.aaMode == 0) ? 0 : 1);

            bool builtLocalMvs = false;
            if (effectiveMode == 2 && hasValidDepthAndCam && g_LocalMVecsRTV && g_LocalMVecsSRV) {
                FillConstantBuffer(0.0f, 2, true, cam.jitterX, cam.jitterY,
                                   slotWorldMinZ, slotWorldMaxZ, slotWeaponMaxZ, bestDepthSamples,
                                   reprojMat, cam.unjitProj, -1);
                g_Context->OMSetRenderTargets(1, &g_LocalMVecsRTV, nullptr);
                ID3D11ShaderResourceView* mvSrvs[4] = { nullptr, nullptr, nullptr, bestDepthSRV };
                g_Context->PSSetShaderResources(0, 4, mvSrvs);
                g_Context->PSSetShader((bestDepthSamples > 1) ? g_PrepLocalMvsMsaaPS : g_PrepLocalMvsNoMsaaPS, nullptr, 0);
                g_Context->Draw(3, 0);
                g_Context->PSSetShaderResources(0, 4, nullSrvs);
                g_Context->OMSetRenderTargets(1, nullRtvs, nullptr);
                builtLocalMvs = true;
            }

            FillConstantBuffer(0.0f, effectiveMode, builtLocalMvs, cam.jitterX, cam.jitterY,
                               slotWorldMinZ, slotWorldMaxZ, slotWeaponMaxZ, bestDepthSamples,
                               reprojMat, cam.unjitProj, -1);

            int histReadIdx = 1 - g_HistoryWriteIdx;
            g_Context->OMSetRenderTargets(1, &g_PostRTV, nullptr);
            ID3D11ShaderResourceView* taaSrvs[4] = {
                g_VirtualSRV,
                (effectiveMode == 2 && g_HistoryValid) ? g_HistorySRV[histReadIdx] : nullptr,
                builtLocalMvs ? g_LocalMVecsSRV : nullptr,
                nullptr
            };
            g_Context->PSSetShaderResources(0, 4, taaSrvs);
            g_Context->PSSetShader(g_TemporalEdgeAaPS, nullptr, 0);
            g_Context->Draw(3, 0);
            g_Context->PSSetShaderResources(0, 4, nullSrvs);

            if (effectiveMode == 2 && g_HistoryTex[g_HistoryWriteIdx]) {
                g_Context->CopyResource(g_HistoryTex[g_HistoryWriteIdx], g_PostTex);
                g_HistoryWriteIdx = 1 - g_HistoryWriteIdx;
                g_HistoryValid = true;
            } else {
                g_HistoryValid = false;
            }

            // g_PostSRV is already linear R16G16B16A16_FLOAT; ensure DecodeToLinear does not double-decode when !g_UseHardwareSrgbSrv
            if (!g_UseHardwareSrgbSrv) {
                FillConstantBuffer(0.0f, effectiveMode, builtLocalMvs, cam.jitterX, cam.jitterY,
                                   slotWorldMinZ, slotWorldMaxZ, slotWeaponMaxZ, bestDepthSamples,
                                   reprojMat, cam.unjitProj, 1);
            }
            g_Context->OMSetRenderTargets(1, &g_VirtualUnormRTV, nullptr);
            ID3D11ShaderResourceView* casSrvs[4] = { g_PostSRV, nullptr, nullptr, nullptr };
            g_Context->PSSetShaderResources(0, 4, casSrvs);
            g_Context->PSSetShader(g_CasWritebackPS, nullptr, 0);
            g_Context->Draw(3, 0);
            g_Context->PSSetShaderResources(0, 4, nullSrvs);
        }
    }

    if (allowTemporal && camValidThisFrame) {
        g_PrevUnjitVP     = cam.unjitVP;
        g_PrevCamPos[0]   = cam.camPos[0];
        g_PrevCamPos[1]   = cam.camPos[1];
        g_PrevCamPos[2]   = cam.camPos[2];
        g_PrevProjYScale  = cam.unjitProj.m[1][1];
        g_PrevCameraValid = true;
        g_LastTemporalPresentFrame = g_PresentFrameCount;
    }
    if (bestDepthRes) {
        g_PrevBestDepthRes = bestDepthRes;
        g_PrevBestDepthSamples = bestDepthSamples;
    }
    SafeRelease(bestDepthSRV);

    backup.Restore(g_Context);
    g_PreHudProcessedThisFrame = true;
}

static void __fastcall Hook_OrigUiDrawHud(void* thisPtr, void* /*edxUnused*/) {
    DWORD tid = GetCurrentThreadId();
    DWORD rTid = g_RenderThreadId;
    if (rTid == 0 || tid == rTid) {
        if (g_ConsecutiveHudless3dFrames != 0u) {
            g_ConsecutiveHudless3dFrames = 0u;
            RefreshTemporalJitterFlag();
        }
        InterlockedExchange(&g_RenderPost3dPhase, 1);
        ExecutePreHud3dReconstruction(true);
    }

    // Temporarily strip subpixel jitter from mainRv while Scaleform native 3D HUD markers render,
    // then restore if Simulation hasn't already updated mainRv!
    bool savedMainJitter = false;
    void* mainRv = nullptr;
    Mat4f savedP, savedPT, savedPInv, savedVP, savedVPT, savedVPInv;
    JitteredViewEntry savedEntry = {};

    AcquireSRWLockExclusive(&g_CamLock);
    mainRv = GetMainRenderView();
    if (mainRv) {
        for (int i = 0; i < kJitterTableSlots; ++i) {
            if (g_JitterTable[i].rv == mainRv) {
                Mat4f* pProj = (Mat4f*)((uint8_t*)mainRv + 0x2C0);
                if (fabsf(pProj->m[0][0] - g_JitterTable[i].postP00) < 1e-5f &&
                    fabsf(pProj->m[1][1] - g_JitterTable[i].postP11) < 1e-5f &&
                    fabsf(pProj->m[2][0] - g_JitterTable[i].postP20) < 1e-5f &&
                    fabsf(pProj->m[2][1] - g_JitterTable[i].postP21) < 1e-5f) {
                    savedEntry  = g_JitterTable[i];
                    savedP      = *(Mat4f*)((uint8_t*)mainRv + 0x2C0);
                    savedPT     = *(Mat4f*)((uint8_t*)mainRv + 0x340);
                    savedPInv   = *(Mat4f*)((uint8_t*)mainRv + 0x380);
                    savedVP     = *(Mat4f*)((uint8_t*)mainRv + 0x3C0);
                    savedVPT    = *(Mat4f*)((uint8_t*)mainRv + 0x400);
                    savedVPInv  = *(Mat4f*)((uint8_t*)mainRv + 0x440);
                    StripJitterFromRenderViewLocked(mainRv);
                    savedMainJitter = true;
                }
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_CamLock);

    if (g_OrigUiDrawHud) {
        ScopedTlsFlag hudGuard(t_InUiDrawHudCall);
        g_OrigUiDrawHud(thisPtr);
    }

    if (savedMainJitter && mainRv) {
        AcquireSRWLockExclusive(&g_CamLock);
        Mat4f* pProj = (Mat4f*)((uint8_t*)mainRv + 0x2C0);
        if (fabsf(pProj->m[2][0] - savedEntry.cleanP.m[2][0]) < 1e-5f &&
            fabsf(pProj->m[2][1] - savedEntry.cleanP.m[2][1]) < 1e-5f &&
            fabsf(pProj->m[0][0] - savedEntry.cleanP.m[0][0]) < 1e-5f) {
            *(Mat4f*)((uint8_t*)mainRv + 0x2C0) = savedP;
            *(Mat4f*)((uint8_t*)mainRv + 0x340) = savedPT;
            *(Mat4f*)((uint8_t*)mainRv + 0x380) = savedPInv;
            *(Mat4f*)((uint8_t*)mainRv + 0x3C0) = savedVP;
            *(Mat4f*)((uint8_t*)mainRv + 0x400) = savedVPT;
            *(Mat4f*)((uint8_t*)mainRv + 0x440) = savedVPInv;
            for (int i = 0; i < kJitterTableSlots; ++i) {
                if (g_JitterTable[i].rv == nullptr || g_JitterTable[i].rv == mainRv) {
                    g_JitterTable[i] = savedEntry;
                    break;
                }
            }
        }
        ReleaseSRWLockExclusive(&g_CamLock);
    }
}

static uint32_t GetPeSizeOfImage(HMODULE hMod) {
    if (!hMod) return 0;
    const auto* dos = (const IMAGE_DOS_HEADER*)hMod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return 0;
    const auto* nt = (const IMAGE_NT_HEADERS*)((const uint8_t*)hMod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->OptionalHeader.SizeOfImage;
}

static void TryInstallFrostbiteHooks() {
    if (!g_VuUiHookInstalled) {
        HMODULE hVuCore = GetModuleHandleW(L"vu-core.dll");
        if (hVuCore && GetPeSizeOfImage(hVuCore) >= 0x908C60u) {
            uint8_t* base = (uint8_t*)hVuCore;
            uint8_t* callSite = base + 0x11BE4C;
            uint8_t* hashSite = base + 0x11BE93;
            void** trampSlot  = (void**)(base + 0x908C58);
            if (callSite[0] == 0xFF && callSite[1] == 0x15 &&
                *(void***)(callSite + 2) == trampSlot &&
                hashSite[0] == 0x68 && *(uint32_t*)(hashSite + 1) == 0xCC803C3Au) {
                void* curTramp = *trampSlot;
                if (curTramp != nullptr && curTramp != (void*)&Hook_OrigUiDrawHud) {
                    DWORD oldProt = 0;
                    if (VirtualProtect(trampSlot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                        g_OrigUiDrawHud = (PFN_OrigUiDrawHud)curTramp;
                        InterlockedExchangePointer(trampSlot, (void*)&Hook_OrigUiDrawHud);
                        VirtualProtect(trampSlot, sizeof(void*), oldProt, &oldProt);
                        g_VuUiHookInstalled = true;
                        RefreshTemporalJitterFlag();
                        WriteLog("[OK] Installed Frostbite 2 Pre-HUD Hook (vu-core UiDrawHud trampoline=%p)", curTramp);
                    }
                }
            }
        }
    }

    if (!g_VextCamHookInstalled) {
        HMODULE hVext = GetModuleHandleW(L"veniceext.dll");
        if (hVext && GetPeSizeOfImage(hVext) >= 0x8E9D070u) {
            uint8_t* base = (uint8_t*)hVext;
            uint8_t* bridgeInsn = base + 0x72F999;
            uint8_t* updMatInsn = base + 0xADC409;
            uint8_t* rvOffInsn  = base + 0xADC443;
            void** bridgeSlot   = (void**)(base + 0x8CC12C4);
            void** updMatSlot   = (void**)(base + 0x8E9D06C);

            if (bridgeInsn[0] == 0xA1 && *(void***)(bridgeInsn + 1) == bridgeSlot &&
                updMatInsn[0] == 0xA1 && *(void***)(updMatInsn + 1) == updMatSlot &&
                rvOffInsn[0] == 0x8D && rvOffInsn[1] == 0x4F && rvOffInsn[2] == 0x50) {
                g_VuEngineBridgePtrAddr = bridgeSlot;
                void* targetUpdateMat = *updMatSlot;
                if (targetUpdateMat != nullptr) {
                    if (InstallInlineHook(targetUpdateMat, (void*)&Hook_RenderView_UpdateMatrices, (void**)&g_OrigUpdateMatrices)) {
                        g_VextCamHookInstalled = true;
                        RefreshTemporalJitterFlag();
                        WriteLog("[OK] Installed Frostbite 2 RenderView::updateMatrices Subpixel Jitter Hook (bf3=%p)", targetUpdateMat);
                    }
                }
            }
        }
    }
}

// ============================================================================
// Resource Cleanup & Allocation
// ============================================================================
static void ReleaseDepthCache() {
    AcquireSRWLockExclusive(&g_DepthCacheLock);
    for (int i = 0; i < kDepthCacheSlots; ++i) {
        SafeRelease(g_DepthCache[i].srv);
        g_DepthCache[i] = DepthSrvCacheSlot{};
    }
    for (int i = 0; i < 8; ++i) {
        g_NonDepthSkip[i] = NonDepthSkipEntry{};
    }
    ReleaseSRWLockExclusive(&g_DepthCacheLock);
    g_PrevBestDepthRes = nullptr;
    g_PrevBestDepthSamples = 0;
    g_SceneDepthCapturedThisFrame = false;
}

static void ReleaseRenderBuffers() {
    SafeRelease(g_VirtualSRV);
    SafeRelease(g_VirtualUnormSRV);
    SafeRelease(g_VirtualUnormRTV);
    SafeRelease(g_VirtualBackBuffer);
    SafeRelease(g_LocalMVecsRTV);
    SafeRelease(g_LocalMVecsSRV);
    SafeRelease(g_LocalMVecsTex);
    SafeRelease(g_PostRTV);
    SafeRelease(g_PostSRV);
    SafeRelease(g_PostTex);
    for (int i = 0; i < 2; ++i) {
        SafeRelease(g_HistorySRV[i]);
        SafeRelease(g_HistoryTex[i]);
    }
    SafeRelease(g_RealBackBufferRTV);
    ReleaseDepthCache();
    g_PipelineActive = false;
    InterlockedExchange(&g_TemporalJitterFlag, 0);
    g_CanFastCopyPresent = false;
    g_HistoryValid = false;
    g_PrevCameraValid = false;
    g_ForceDlaaReset = true;
    g_LastTemporalPresentFrame = 0;
    AcquireSRWLockExclusive(&g_CamLock);
    g_SimCamSnap.valid = false;
    g_StaleCamSeqFrames = 0;
    ReleaseSRWLockExclusive(&g_CamLock);
}

static void ReleaseAllD3dResources() {
    ShutdownDlaaWorker();
    ReleaseLatencyQueries();
    ReleaseRenderBuffers();
    SafeRelease(g_FullscreenVS);
    SafeRelease(g_PrepInputsNoMsaaPS);
    SafeRelease(g_PrepInputsMsaaPS);
    SafeRelease(g_PrepLocalMvsNoMsaaPS);
    SafeRelease(g_PrepLocalMvsMsaaPS);
    SafeRelease(g_TemporalEdgeAaPS);
    SafeRelease(g_CasWritebackPS);
    SafeRelease(g_PresentToastPS);
    SafeRelease(g_DownsampleCatmullPS);
    SafeRelease(g_LinearClampSampler);
    SafeRelease(g_PointClampSampler);
    SafeRelease(g_OpaqueBlendState);
    SafeRelease(g_DisabledDepthState);
    SafeRelease(g_SolidRasterState);
    SafeRelease(g_ConstantBuffer);
    SafeRelease(g_Context4);
    SafeRelease(g_Device5);
    SafeRelease(g_Context);
    SafeRelease(g_Device);
}

// ============================================================================
// COM Vtable Hooks (D3D11 Device, Immediate/Deferred Context, DXGI Factory/Output/SwapChain)
// ============================================================================
static VtblHookTable g_Vtbl_CreateRTV;
static VtblHookTable g_Vtbl_CreateDefCtx;
static VtblHookTable g_Vtbl_CtxOMSetRT;
static VtblHookTable g_Vtbl_CtxOMSetRTAndUAV;
static VtblHookTable g_Vtbl_CtxRSSetVP;

static VtblHookTable g_Vtbl_FactoryEnumAdapters;
static VtblHookTable g_Vtbl_FactoryEnumAdapters1;
static VtblHookTable g_Vtbl_FactoryCreateSwapChain;
static VtblHookTable g_Vtbl_AdapterEnumOutputs;
static VtblHookTable g_Vtbl_OutputGetDisplayModeList;
static VtblHookTable g_Vtbl_OutputFindClosestMode;

static VtblHookTable g_Vtbl_ScRelease;
static VtblHookTable g_Vtbl_ScPresent;
static VtblHookTable g_Vtbl_ScGetBuffer;
static VtblHookTable g_Vtbl_ScSetFullscreen;
static VtblHookTable g_Vtbl_ScGetFullscreen;
static VtblHookTable g_Vtbl_ScGetDesc;
static VtblHookTable g_Vtbl_ScResizeBuffers;
static VtblHookTable g_Vtbl_ScResizeTarget;

typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateRenderTargetView)(
    ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateDeferredContext)(
    ID3D11Device*, UINT, ID3D11DeviceContext**);
typedef void (STDMETHODCALLTYPE *PFN_CtxOMSetRenderTargets)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
typedef void (STDMETHODCALLTYPE *PFN_CtxOMSetRenderTargetsAndUAVs)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
    UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
typedef void (STDMETHODCALLTYPE *PFN_CtxRSSetViewports)(
    ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScGetBuffer)(IDXGISwapChain*, UINT, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScPresent)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScSetFullscreen)(IDXGISwapChain*, BOOL, IDXGIOutput*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScGetFullscreen)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScGetDesc)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ScResizeTarget)(IDXGISwapChain*, const DXGI_MODE_DESC*);
typedef ULONG   (STDMETHODCALLTYPE *PFN_ScRelease)(IDXGISwapChain*);

static void OnContextBindDepthStencil(ID3D11DeviceContext* pCtx, ID3D11DepthStencilView* pDSV) {
    if (t_InInternalContextCall || !g_Device) return;
    if (pCtx == g_Context) {
        g_RenderThreadId = GetCurrentThreadId();
        if (InterlockedCompareExchange(&g_RenderPost3dPhase, 0, 0) != 0) {
            t_BoundDepthCtx = nullptr;
            t_BoundDepthSlot = -1;
            return;
        }
        if (g_Cfg.enabled) {
            BeginFrameLatencyMeasurementOnContext();
        }
    }

    t_BoundDepthCtx = nullptr;
    t_BoundDepthSlot = -1;
    if (!pDSV) return;

    ID3D11Resource* res = nullptr;
    pDSV->GetResource(&res);
    if (!res) return;

    const uint32_t curFrame = g_PresentFrameCount;
    AcquireSRWLockExclusive(&g_DepthCacheLock);

    int hitIdx = -1;
    for (int i = 0; i < kDepthCacheSlots; ++i) {
        if (g_DepthCache[i].res == res && g_DepthCache[i].srv) {
            hitIdx = i;
            break;
        }
    }
    if (hitIdx >= 0) {
        g_DepthCache[hitIdx].frameBinds++;
        g_DepthCache[hitIdx].lastBindFrame = curFrame;
        t_BoundDepthCtx = pCtx;
        t_BoundDepthSlot = hitIdx;
        g_SceneDepthCapturedThisFrame = true;
        ReleaseSRWLockExclusive(&g_DepthCacheLock);
        if (pCtx == g_Context) LatchRenderCameraIfNeeded();
        res->Release();
        return;
    }

    // Check negative skip cache to avoid repeated QueryInterface/GetDesc on shadowmaps/small DSVs
    for (int i = 0; i < 8; ++i) {
        if (g_NonDepthSkip[i].res == res && (curFrame - g_NonDepthSkip[i].lastSeenFrame) <= 30u) {
            g_NonDepthSkip[i].lastSeenFrame = curFrame;
            ReleaseSRWLockExclusive(&g_DepthCacheLock);
            res->Release();
            return;
        }
    }
    ReleaseSRWLockExclusive(&g_DepthCacheLock);

    bool matched = false;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) && tex) {
        D3D11_TEXTURE2D_DESC td = {};
        tex->GetDesc(&td);
        if (td.Width == (UINT)g_VirtW && td.Height == (UINT)g_VirtH &&
            (td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            DXGI_FORMAT srvFmt = MapDepthSrvFormat(td.Format);
            if (srvFmt != DXGI_FORMAT_UNKNOWN) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
                sd.Format = srvFmt;
                if (td.SampleDesc.Count > 1) {
                    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
                } else {
                    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    sd.Texture2D.MipLevels = 1;
                }
                ID3D11ShaderResourceView* newSrv = nullptr;
                if (SUCCEEDED(g_Device->CreateShaderResourceView(tex, &sd, &newSrv)) && newSrv) {
                    AcquireSRWLockExclusive(&g_DepthCacheLock);
                    int slot = -1;
                    for (int i = 0; i < kDepthCacheSlots; ++i) {
                        if (g_DepthCache[i].res == res && g_DepthCache[i].srv) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot >= 0) {
                        newSrv->Release();
                        g_DepthCache[slot].frameBinds++;
                        g_DepthCache[slot].lastBindFrame = curFrame;
                    } else {
                        for (int i = 0; i < kDepthCacheSlots; ++i) {
                            if (!g_DepthCache[i].srv) { slot = i; break; }
                        }
                        if (slot < 0) {
                            // Evict oldest unused depth buffer (never evict a buffer bound on curFrame if an older slot exists)
                            uint32_t oldestAge = 0;
                            uint32_t minBinds = UINT32_MAX;
                            slot = 0;
                            for (int i = 0; i < kDepthCacheSlots; ++i) {
                                uint32_t age = curFrame - g_DepthCache[i].lastBindFrame;
                                if (age > oldestAge || (age == oldestAge && g_DepthCache[i].frameBinds < minBinds)) {
                                    oldestAge = age;
                                    minBinds = g_DepthCache[i].frameBinds;
                                    slot = i;
                                }
                            }
                            SafeRelease(g_DepthCache[slot].srv);
                        }
                        g_DepthCache[slot] = DepthSrvCacheSlot{};
                        g_DepthCache[slot].res = res;
                        g_DepthCache[slot].srv = newSrv;
                        g_DepthCache[slot].samples = td.SampleDesc.Count;
                        g_DepthCache[slot].frameBinds = 1;
                        g_DepthCache[slot].lastBindFrame = curFrame;
                    }
                    t_BoundDepthCtx = pCtx;
                    t_BoundDepthSlot = slot;
                    g_SceneDepthCapturedThisFrame = true;
                    matched = true;
                    ReleaseSRWLockExclusive(&g_DepthCacheLock);
                    if (pCtx == g_Context) LatchRenderCameraIfNeeded();
                }
            }
        }
        tex->Release();
    }

    if (!matched) {
        AcquireSRWLockExclusive(&g_DepthCacheLock);
        g_NonDepthSkip[g_NonDepthSkipWrite].res = res;
        g_NonDepthSkip[g_NonDepthSkipWrite].lastSeenFrame = curFrame;
        g_NonDepthSkipWrite = (g_NonDepthSkipWrite + 1) & 7;
        ReleaseSRWLockExclusive(&g_DepthCacheLock);
    }

    res->Release();
}

static void STDMETHODCALLTYPE Hook_CtxOMSetRenderTargets(
    ID3D11DeviceContext* pThis,
    UINT NumViews,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView)
{
    PFN_CtxOMSetRenderTargets orig = (PFN_CtxOMSetRenderTargets)g_Vtbl_CtxOMSetRT.GetOrig(pThis);
    OnContextBindDepthStencil(pThis, pDepthStencilView);
    orig(pThis, NumViews, ppRenderTargetViews, pDepthStencilView);
}

static void STDMETHODCALLTYPE Hook_CtxOMSetRenderTargetsAndUAVs(
    ID3D11DeviceContext* pThis,
    UINT NumRTVs,
    ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView,
    UINT UAVStartSlot,
    UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
    const UINT* pUAVInitialCounts)
{
    PFN_CtxOMSetRenderTargetsAndUAVs orig = (PFN_CtxOMSetRenderTargetsAndUAVs)g_Vtbl_CtxOMSetRTAndUAV.GetOrig(pThis);
    if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        OnContextBindDepthStencil(pThis, pDepthStencilView);
    }
    orig(pThis, NumRTVs, ppRenderTargetViews, pDepthStencilView, UAVStartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
}

static void STDMETHODCALLTYPE Hook_CtxRSSetViewports(
    ID3D11DeviceContext* pThis,
    UINT NumViewports,
    const D3D11_VIEWPORT* pViewports)
{
    PFN_CtxRSSetViewports orig = (PFN_CtxRSSetViewports)g_Vtbl_CtxRSSetVP.GetOrig(pThis);
    if (!t_InInternalContextCall && t_BoundDepthCtx == pThis && t_BoundDepthSlot >= 0 &&
        NumViewports > 0 && pViewports) {
        if (pThis != g_Context || InterlockedCompareExchange(&g_RenderPost3dPhase, 0, 0) == 0) {
            const D3D11_VIEWPORT& vp = pViewports[0];
            if (fabsf(vp.Width - (float)g_VirtW) < 2.0f && fabsf(vp.Height - (float)g_VirtH) < 2.0f) {
                AcquireSRWLockExclusive(&g_DepthCacheLock);
                int s = t_BoundDepthSlot;
                if (s >= 0 && s < kDepthCacheSlots && g_DepthCache[s].srv) {
                    if (vp.MaxDepth <= 0.30f && vp.MaxDepth > 0.001f) {
                        if (vp.MaxDepth > g_DepthCache[s].weaponMaxDepth) {
                            g_DepthCache[s].weaponMaxDepth = vp.MaxDepth;
                        }
                    } else if (vp.MaxDepth >= 0.85f) {
                        // Latch split world depth (e.g. [0.15, 1.0]) so later [0.0, 1.0] fullscreen passes never wipe worldMinDepth!
                        if (!g_DepthCache[s].hasWorldVp ||
                            (vp.MinDepth > g_DepthCache[s].worldMinDepth && vp.MinDepth < 0.45f)) {
                            g_DepthCache[s].worldMinDepth = vp.MinDepth;
                            g_DepthCache[s].worldMaxDepth = vp.MaxDepth;
                            g_DepthCache[s].hasWorldVp = true;
                        }
                    }
                }
                ReleaseSRWLockExclusive(&g_DepthCacheLock);
            }
        }
    }
    orig(pThis, NumViewports, pViewports);
}

static void HookContextVtable(ID3D11DeviceContext* pCtx) {
    if (!pCtx) return;
    g_Vtbl_CtxOMSetRT.Hook(pCtx, 33, &Hook_CtxOMSetRenderTargets);
    g_Vtbl_CtxOMSetRTAndUAV.Hook(pCtx, 34, &Hook_CtxOMSetRenderTargetsAndUAVs);
    g_Vtbl_CtxRSSetVP.Hook(pCtx, 44, &Hook_CtxRSSetViewports);
}

static HRESULT STDMETHODCALLTYPE Hook_CreateDeferredContext(
    ID3D11Device* pThis,
    UINT ContextFlags,
    ID3D11DeviceContext** ppDeferredContext)
{
    PFN_CreateDeferredContext orig = (PFN_CreateDeferredContext)g_Vtbl_CreateDefCtx.GetOrig(pThis);
    HRESULT hr = orig(pThis, ContextFlags, ppDeferredContext);
    if (SUCCEEDED(hr) && ppDeferredContext && *ppDeferredContext && pThis == g_Device) {
        HookContextVtable(*ppDeferredContext);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateRenderTargetView(
    ID3D11Device* pThis,
    ID3D11Resource* pResource,
    const D3D11_RENDER_TARGET_VIEW_DESC* pDesc,
    ID3D11RenderTargetView** ppRTView)
{
    PFN_CreateRenderTargetView orig = (PFN_CreateRenderTargetView)g_Vtbl_CreateRTV.GetOrig(pThis);
    if (g_VirtualBackBuffer && pResource == (ID3D11Resource*)g_VirtualBackBuffer) {
        if (!pDesc || pDesc->Format == DXGI_FORMAT_UNKNOWN) {
            D3D11_RENDER_TARGET_VIEW_DESC fixedDesc = {};
            fixedDesc.Format = (g_AppFormat != DXGI_FORMAT_UNKNOWN && g_AppFormat != MakeTypelessFormat(g_AppFormat))
                               ? g_AppFormat
                               : MakeUnormFormat(g_AppFormat);
            fixedDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            return orig(pThis, pResource, &fixedDesc, ppRTView);
        }
    }
    return orig(pThis, pResource, pDesc, ppRTView);
}

static bool RebuildRenderBuffers(IDXGISwapChain* pSwapChain) {
    if (!g_Device || !pSwapChain) return false;
    ReleaseRenderBuffers();

    auto rollbackToPassthrough = [&](const char* reason) -> bool {
        WriteLog("[ERR] RebuildRenderBuffers failed (%s); falling back to native swapchain passthrough", reason);
        ReleaseRenderBuffers();
        g_VirtW = g_PhysW;
        g_VirtH = g_PhysH;
        if (g_HasCachedScDesc) {
            g_CachedScDesc.BufferDesc.Width = (UINT)g_PhysW;
            g_CachedScDesc.BufferDesc.Height = (UINT)g_PhysH;
        }
        RefreshTemporalJitterFlag();
        return false;
    };

    if (!EnsureShadersCompiled()) {
        return rollbackToPassthrough("EnsureShadersCompiled");
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)g_VirtW;
    td.Height = (UINT)g_VirtH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = MakeTypelessFormat(g_AppFormat);
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(g_Device->CreateTexture2D(&td, nullptr, &g_VirtualBackBuffer)) || !g_VirtualBackBuffer) {
        return rollbackToPassthrough("g_VirtualBackBuffer");
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = MakeSrgbSrvFormat(g_AppFormat, g_UseHardwareSrgbSrv);
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    if (FAILED(g_Device->CreateShaderResourceView(g_VirtualBackBuffer, &srvd, &g_VirtualSRV))) {
        return rollbackToPassthrough("g_VirtualSRV");
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC unormSrvd = srvd;
    unormSrvd.Format = MakeUnormFormat(g_AppFormat);
    if (FAILED(g_Device->CreateShaderResourceView(g_VirtualBackBuffer, &unormSrvd, &g_VirtualUnormSRV))) {
        return rollbackToPassthrough("g_VirtualUnormSRV");
    }

    D3D11_RENDER_TARGET_VIEW_DESC unormRtvd = {};
    unormRtvd.Format = MakeUnormFormat(g_AppFormat);
    unormRtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    PFN_CreateRenderTargetView origCreateRtv = (PFN_CreateRenderTargetView)g_Vtbl_CreateRTV.GetOrig(g_Device);
    HRESULT hrRtv = origCreateRtv
        ? origCreateRtv(g_Device, g_VirtualBackBuffer, &unormRtvd, &g_VirtualUnormRTV)
        : g_Device->CreateRenderTargetView(g_VirtualBackBuffer, &unormRtvd, &g_VirtualUnormRTV);
    if (FAILED(hrRtv) || !g_VirtualUnormRTV) {
        return rollbackToPassthrough("g_VirtualUnormRTV");
    }

    // Local In-Process Motion-Vector Target (VirtW x VirtH, R16G16_FLOAT)
    D3D11_TEXTURE2D_DESC mvd = {};
    mvd.Width = (UINT)g_VirtW;
    mvd.Height = (UINT)g_VirtH;
    mvd.MipLevels = 1;
    mvd.ArraySize = 1;
    mvd.Format = DXGI_FORMAT_R16G16_FLOAT;
    mvd.SampleDesc.Count = 1;
    mvd.Usage = D3D11_USAGE_DEFAULT;
    mvd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_Device->CreateTexture2D(&mvd, nullptr, &g_LocalMVecsTex)) ||
        FAILED(g_Device->CreateRenderTargetView(g_LocalMVecsTex, nullptr, &g_LocalMVecsRTV)) ||
        FAILED(g_Device->CreateShaderResourceView(g_LocalMVecsTex, nullptr, &g_LocalMVecsSRV))) {
        return rollbackToPassthrough("g_LocalMVecsTex");
    }

    // Pre-HUD intermediate & TAA history at VirtW x VirtH
    D3D11_TEXTURE2D_DESC hd = {};
    hd.Width = (UINT)g_VirtW;
    hd.Height = (UINT)g_VirtH;
    hd.MipLevels = 1;
    hd.ArraySize = 1;
    hd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    hd.SampleDesc.Count = 1;
    hd.Usage = D3D11_USAGE_DEFAULT;
    hd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(g_Device->CreateTexture2D(&hd, nullptr, &g_PostTex)) ||
        FAILED(g_Device->CreateRenderTargetView(g_PostTex, nullptr, &g_PostRTV)) ||
        FAILED(g_Device->CreateShaderResourceView(g_PostTex, nullptr, &g_PostSRV))) {
        return rollbackToPassthrough("g_PostTex");
    }

    D3D11_TEXTURE2D_DESC histDesc = hd;
    histDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(g_Device->CreateTexture2D(&histDesc, nullptr, &g_HistoryTex[i])) ||
            FAILED(g_Device->CreateShaderResourceView(g_HistoryTex[i], nullptr, &g_HistorySRV[i]))) {
            return rollbackToPassthrough("g_HistoryTex");
        }
    }

    PFN_ScGetBuffer origGetBuf = (PFN_ScGetBuffer)g_Vtbl_ScGetBuffer.GetOrig(pSwapChain);
    ID3D11Texture2D* pRealBB = nullptr;
    {
        ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
        origGetBuf(pSwapChain, 0, __uuidof(ID3D11Texture2D), (void**)&pRealBB);
    }
    g_CanFastCopyPresent = false;
    if (pRealBB) {
        D3D11_TEXTURE2D_DESC bbDesc = {};
        pRealBB->GetDesc(&bbDesc);
        g_CanFastCopyPresent = (bbDesc.Width == td.Width &&
                                bbDesc.Height == td.Height &&
                                bbDesc.SampleDesc.Count == td.SampleDesc.Count &&
                                MakeTypelessFormat(bbDesc.Format) == td.Format);
        D3D11_RENDER_TARGET_VIEW_DESC bbRtvDesc = {};
        bbRtvDesc.Format = MakeUnormFormat(bbDesc.Format);
        bbRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        HRESULT hrBbRtv = origCreateRtv
            ? origCreateRtv(g_Device, pRealBB, &bbRtvDesc, &g_RealBackBufferRTV)
            : g_Device->CreateRenderTargetView(pRealBB, &bbRtvDesc, &g_RealBackBufferRTV);
        if (FAILED(hrBbRtv) || !g_RealBackBufferRTV) {
            if (origCreateRtv) origCreateRtv(g_Device, pRealBB, nullptr, &g_RealBackBufferRTV);
            else g_Device->CreateRenderTargetView(pRealBB, nullptr, &g_RealBackBufferRTV);
        }
        pRealBB->Release(); // Keep zero extra public COM reference on swapchain buffer 0!
    }
    if (!g_RealBackBufferRTV) {
        return rollbackToPassthrough("g_RealBackBufferRTV");
    }

    g_PipelineActive = true;

    // Only spawn/rebind companion DX12 DLSS 4 worker when AAMode == 4 (Mode 2 runs 100% in-process!)
    if (g_Cfg.aaMode == 4) {
        RebuildOrRebindDlaaBridge();
    }
    RefreshTemporalJitterFlag();

    g_HistoryValid = false;
    g_ForceDlaaReset = true;
    g_F11InspectArmed = false;
    g_F11ArmTick = 0;
    if (g_Cfg.osdMode == 1 || g_Cfg.osdMode == 2) {
        g_LastActiveOsdPos = g_Cfg.osdMode;
    }
    ResetOsdFrameMetrics();
    g_ToastStartTick = GetTickCount64();
    WriteLog("[OK] v3.1 Pipeline ready: Virtual=%dx%d -> Physical=%dx%d | AA=%d DLSS_Preset=%d LDR_sRGB=%d CAS=%.2f OSD=%d DX12Worker=%d",
             g_VirtW, g_VirtH, g_PhysW, g_PhysH, g_Cfg.aaMode, g_Cfg.dlssPreset, g_Cfg.dlssLdrSrgbInput ? 1 : 0,
             g_Cfg.casSharpness, g_Cfg.osdMode, IsDlaaWorkerReady() ? 1 : 0);
    return true;
}

static ULONG STDMETHODCALLTYPE Hook_ScRelease(IDXGISwapChain* pThis) {
    PFN_ScRelease orig = (PFN_ScRelease)g_Vtbl_ScRelease.GetOrig(pThis);
    ULONG refs = orig(pThis);
    if (refs == 0 && pThis == g_ActiveSwapChain) {
        g_ActiveSwapChain = nullptr;
        g_HasCachedScDesc = false;
        if (!IsProcessShuttingDown()) {
            ReleaseAllD3dResources();
        }
    }
    return refs;
}

static HRESULT STDMETHODCALLTYPE Hook_ScGetBuffer(IDXGISwapChain* pThis, UINT Buffer, REFIID riid, void** ppSurface) {
    PFN_ScGetBuffer orig = (PFN_ScGetBuffer)g_Vtbl_ScGetBuffer.GetOrig(pThis);
    if (!t_InInternalSwapChainCall && g_Cfg.enabled && pThis == g_ActiveSwapChain &&
        Buffer == 0 && g_PipelineActive && g_VirtualBackBuffer != nullptr) {
        return g_VirtualBackBuffer->QueryInterface(riid, ppSurface);
    }
    return orig(pThis, Buffer, riid, ppSurface);
}

static HRESULT STDMETHODCALLTYPE Hook_ScGetDesc(IDXGISwapChain* pThis, DXGI_SWAP_CHAIN_DESC* pDesc) {
    if (!pDesc) return DXGI_ERROR_INVALID_CALL;
    PFN_ScGetDesc orig = (PFN_ScGetDesc)g_Vtbl_ScGetDesc.GetOrig(pThis);
    if (t_InInternalSwapChainCall) {
        return orig(pThis, pDesc);
    }
    if (g_Cfg.enabled && pThis == g_ActiveSwapChain && g_HasCachedScDesc) {
        *pDesc = g_CachedScDesc;
        pDesc->BufferDesc.Width = (UINT)g_VirtW;
        pDesc->BufferDesc.Height = (UINT)g_VirtH;
        pDesc->BufferDesc.Format = g_AppFormat;
        if (IsVirtualSupersamplingConfigured() || IsFlipTearingSwapChain()) {
            pDesc->Windowed = !g_VirtualFullscreen;
        }
        return S_OK;
    }
    ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
    HRESULT hr = orig(pThis, pDesc);
    if (SUCCEEDED(hr) && g_Cfg.enabled && pThis == g_ActiveSwapChain) {
        g_CachedScDesc = *pDesc;
        g_HasCachedScDesc = true;
        pDesc->BufferDesc.Width = (UINT)g_VirtW;
        pDesc->BufferDesc.Height = (UINT)g_VirtH;
        pDesc->BufferDesc.Format = g_AppFormat;
        if (IsVirtualSupersamplingConfigured() || IsFlipTearingSwapChain()) {
            pDesc->Windowed = !g_VirtualFullscreen;
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_ScSetFullscreenState(IDXGISwapChain* pThis, BOOL Fullscreen, IDXGIOutput* pTarget) {
    PFN_ScSetFullscreen orig = (PFN_ScSetFullscreen)g_Vtbl_ScSetFullscreen.GetOrig(pThis);
    ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
    if (g_Cfg.enabled && pThis == g_ActiveSwapChain) {
        g_VirtualFullscreen = Fullscreen;
        if (IsVirtualSupersamplingConfigured() || IsFlipTearingSwapChain()) {
            if (Fullscreen) {
                ForceBorderlessPhysicalWindow(g_GameHwnd);
            }
            orig(pThis, FALSE, nullptr);
            if (g_HasCachedScDesc) g_CachedScDesc.Windowed = !Fullscreen;
            return S_OK;
        }
        HRESULT hr = orig(pThis, Fullscreen, pTarget);
        if (SUCCEEDED(hr) && g_HasCachedScDesc) {
            g_CachedScDesc.Windowed = !Fullscreen;
        }
        return hr;
    }
    return orig(pThis, Fullscreen, pTarget);
}

static HRESULT STDMETHODCALLTYPE Hook_ScGetFullscreenState(IDXGISwapChain* pThis, BOOL* pFullscreen, IDXGIOutput** ppTarget) {
    PFN_ScGetFullscreen orig = (PFN_ScGetFullscreen)g_Vtbl_ScGetFullscreen.GetOrig(pThis);
    if (!t_InInternalSwapChainCall && g_Cfg.enabled && pThis == g_ActiveSwapChain &&
        (IsVirtualSupersamplingConfigured() || IsFlipTearingSwapChain())) {
        if (pFullscreen) *pFullscreen = g_VirtualFullscreen;
        if (ppTarget) {
            *ppTarget = nullptr;
            if (g_VirtualFullscreen) {
                pThis->GetContainingOutput(ppTarget);
            }
        }
        return S_OK;
    }
    ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
    return orig(pThis, pFullscreen, ppTarget);
}

static HRESULT STDMETHODCALLTYPE Hook_ScResizeTarget(IDXGISwapChain* pThis, const DXGI_MODE_DESC* pNewTargetParameters) {
    PFN_ScResizeTarget orig = (PFN_ScResizeTarget)g_Vtbl_ScResizeTarget.GetOrig(pThis);
    ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
    if (g_Cfg.enabled && pThis == g_ActiveSwapChain && pNewTargetParameters) {
        RefreshMonitorRectForWindow(g_GameHwnd);
        int reqW = (pNewTargetParameters->Width > 0) ? (int)pNewTargetParameters->Width : g_VirtW;
        int reqH = (pNewTargetParameters->Height > 0) ? (int)pNewTargetParameters->Height : g_VirtH;
        if (reqW > g_MonW || reqH > g_MonH) {
            DXGI_MODE_DESC physMode = *pNewTargetParameters;
            physMode.Width = (UINT)g_MonW;
            physMode.Height = (UINT)g_MonH;
            orig(pThis, &physMode);
            ForceBorderlessPhysicalWindow(g_GameHwnd);
            return S_OK;
        }
    }
    return orig(pThis, pNewTargetParameters);
}

static HRESULT STDMETHODCALLTYPE Hook_ScResizeBuffers(
    IDXGISwapChain* pThis, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    PFN_ScResizeBuffers orig = (PFN_ScResizeBuffers)g_Vtbl_ScResizeBuffers.GetOrig(pThis);
    if (!g_Cfg.enabled || pThis != g_ActiveSwapChain || t_InResizeBuffers) {
        return orig(pThis, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    ScopedTlsFlag resizeGuard(t_InResizeBuffers);
    ScopedTlsFlag scGuard(t_InInternalSwapChainCall);

    if (g_Context) {
        AbortActiveLatencyQuery();
        ScopedTlsFlag internalGuard(t_InInternalContextCall);
        ID3D11ShaderResourceView* nullSrvs[8] = {};
        g_Context->PSSetShaderResources(0, 8, nullSrvs);
        g_Context->OMSetRenderTargets(0, nullptr, nullptr);
    }
    ReleaseRenderBuffers();
    RefreshMonitorRectForWindow(g_GameHwnd);

    if (Width > 0 && Height > 0) {
        g_VirtW = (int)Width;
        g_VirtH = (int)Height;
    } else if (!IsVirtualSupersamplingConfigured() && g_GameHwnd) {
        RECT clientRc = {};
        PFN_GetClientRect fnGcr = Orig_GetClientRect ? Orig_GetClientRect : &GetClientRect;
        if (fnGcr(g_GameHwnd, &clientRc) &&
            (clientRc.right - clientRc.left) > 0 &&
            (clientRc.bottom - clientRc.top) > 0) {
            g_VirtW = clientRc.right - clientRc.left;
            g_VirtH = clientRc.bottom - clientRc.top;
        }
    }
    if (NewFormat != DXGI_FORMAT_UNKNOWN) {
        g_AppFormat = NewFormat;
    }

    UINT realW = (UINT)g_VirtW;
    UINT realH = (UINT)g_VirtH;
    bool enterBorderlessSsaa = (g_VirtW > g_MonW || g_VirtH > g_MonH);
    if (enterBorderlessSsaa) {
        g_PhysW = g_MonW;
        g_PhysH = g_MonH;
        realW = (UINT)g_PhysW;
        realH = (UINT)g_PhysH;
    } else {
        g_PhysW = g_VirtW;
        g_PhysH = g_VirtH;
    }

    UINT realCount = g_UsingFlipModel ? ((BufferCount < 2) ? 2 : BufferCount) : BufferCount;
    DXGI_FORMAT realFmt = (NewFormat != DXGI_FORMAT_UNKNOWN || g_UsingFlipModel)
                          ? MakeUnormFormat(g_AppFormat)
                          : DXGI_FORMAT_UNKNOWN;
    UINT realFlags = g_UsingFlipModel ? g_ActiveSwapChainFlags : SwapChainFlags;

    HRESULT hr = orig(pThis, realCount, realW, realH, realFmt, realFlags);
    if (SUCCEEDED(hr)) {
        if (g_HasCachedScDesc) {
            g_CachedScDesc.BufferDesc.Width = (UINT)g_VirtW;
            g_CachedScDesc.BufferDesc.Height = (UINT)g_VirtH;
            g_CachedScDesc.BufferDesc.Format = g_AppFormat;
            BOOL actualFs = FALSE;
            PFN_ScGetFullscreen origGetFs = (PFN_ScGetFullscreen)g_Vtbl_ScGetFullscreen.GetOrig(pThis);
            if (origGetFs && SUCCEEDED(origGetFs(pThis, &actualFs, nullptr)) &&
                !enterBorderlessSsaa && !IsFlipTearingSwapChain()) {
                g_VirtualFullscreen = actualFs;
                g_CachedScDesc.Windowed = !actualFs;
            }
        }
        RebuildRenderBuffers(pThis);
        if (enterBorderlessSsaa || (IsFlipTearingSwapChain() && g_VirtualFullscreen)) {
            ForceBorderlessPhysicalWindow(g_GameHwnd);
        }
    }
    return hr;
}

static void PollHotkeys() {
    if (!g_GameHwnd || GetForegroundWindow() != g_GameHwnd) {
        g_PrevToggleNvIndDown = false;
        g_PrevToggleOsdDown = false;
        g_PrevToggleAaDown = false;
        g_PrevToggleCasDown = false;
        return;
    }

    bool nvIndDown = (g_Cfg.toggleNvIndKey > 0) && ((GetAsyncKeyState(g_Cfg.toggleNvIndKey) & 0x8000) != 0);
    if (nvIndDown && !g_PrevToggleNvIndDown) {
        g_Cfg.nvDlssIndicator = !g_Cfg.nvDlssIndicator;
        if (g_Cfg.nvDlssIndicator && g_Cfg.aaMode != 4) {
            g_Cfg.aaMode = 4;
            g_HistoryValid = false;
            g_ForceDlaaReset = true;
            RefreshTemporalJitterFlag();
        }
        g_PendingWorkerRestart = true;
        g_ToastStartTick = GetTickCount64();
        SaveConfigIni();
        WriteLog("[HOTKEY] Official NVIDIA nvngx_dlss.dll ShowDlssIndicator switched to %d", g_Cfg.nvDlssIndicator ? 1 : 0);
    }
    g_PrevToggleNvIndDown = nvIndDown;

    bool osdDown = (g_Cfg.toggleOsdKey > 0) && ((GetAsyncKeyState(g_Cfg.toggleOsdKey) & 0x8000) != 0);
    if (osdDown && !g_PrevToggleOsdDown) {
        // Cycle: 1 (Top-Center Persistent) -> 2 (Top-Right Persistent, NVIDIA Alt+R spot) -> 0 (Hidden) -> 1
        if (g_Cfg.osdMode == 1)      g_Cfg.osdMode = 2;
        else if (g_Cfg.osdMode == 2) g_Cfg.osdMode = 0;
        else                         g_Cfg.osdMode = 1;

        if (g_Cfg.osdMode == 1 || g_Cfg.osdMode == 2) {
            g_LastActiveOsdPos = g_Cfg.osdMode;
        } else {
            // Turning off persistent OSD hides immediately (no lingering 2.8s toast)
            g_ToastStartTick = 0;
            g_F11InspectArmed = false;
            g_F11ArmTick = 0;
        }
        SyncTelemetryEnableToWorker(false);
        SaveConfigIni();
        WriteLog("[HOTKEY] OsdMode switched to %d", g_Cfg.osdMode);
    }
    g_PrevToggleOsdDown = osdDown;

    bool aaDown = (GetAsyncKeyState(g_Cfg.toggleAaKey) & 0x8000) != 0;
    if (aaDown && !g_PrevToggleAaDown) {
        int nextMode = 4;
        for (int i = 0; i < 5; ++i) {
            if (kAaCycleOrder[i] == g_Cfg.aaMode) {
                nextMode = kAaCycleOrder[(i + 1) % 5];
                break;
            }
        }
        g_Cfg.aaMode = nextMode;
        g_HistoryValid = false;
        g_ForceDlaaReset = true;
        RefreshTemporalJitterFlag();
        if (g_Cfg.aaMode == 4 && !IsDlaaWorkerReady() && !g_WorkerFailedPermanently) {
            g_PendingBridgeCheck = true;
        }
        g_F11InspectArmed = false;
        g_F11ArmTick = 0;
        g_ToastStartTick = GetTickCount64();
        SaveConfigIni();
        WriteLog("[HOTKEY] AAMode switched to %d (DX12Worker=%d)", g_Cfg.aaMode, IsDlaaWorkerReady() ? 1 : 0);
    }
    g_PrevToggleAaDown = aaDown;

    bool casDown = (GetAsyncKeyState(g_Cfg.toggleCasKey) & 0x8000) != 0;
    if (casDown && !g_PrevToggleCasDown) {
        bool canArmFirst = (g_Cfg.osdMode != 0) || g_Cfg.showToast;
        if (canArmFirst && !IsF11InspectCurrentlyArmed()) {
            // 1st press: inspect / arm current DLAA + CAS status without changing CAS
            ULONGLONG nowTick = GetTickCount64();
            g_F11InspectArmed = true;
            g_F11ArmTick = nowTick;
            g_ToastStartTick = nowTick;
        } else {
            // 2nd+ press within 2.8s: cycle CAS sharpness
            ULONGLONG nowTick = GetTickCount64();
            g_Cfg.casPresetIdx = (g_Cfg.casPresetIdx + 1) % 4;
            g_Cfg.casSharpness = kCasPresets[g_Cfg.casPresetIdx];
            g_F11InspectArmed = true;
            g_F11ArmTick = nowTick;
            g_ToastStartTick = nowTick;
            SaveConfigIni();
            WriteLog("[HOTKEY] CAS Sharpness switched to %.2f", g_Cfg.casSharpness);
        }
    }
    g_PrevToggleCasDown = casDown;
}

static void ResetPerFrameStateAndCollectStaleDepth() {
    AbortActiveLatencyQuery();
    InterlockedExchange(&g_RenderPost3dPhase, 0);
    g_PreHudProcessedThisFrame = false;
    g_RenderCamLatchedThisFrame = false;
    g_RenderCamFreshThisFrame = false;
    g_SceneDepthCapturedThisFrame = false;

    const uint32_t curFrame = g_PresentFrameCount;
    AcquireSRWLockExclusive(&g_DepthCacheLock);
    for (int i = 0; i < kDepthCacheSlots; ++i) {
        g_DepthCache[i].frameBinds = 0;
        g_DepthCache[i].weaponMaxDepth = 0.0f;
        g_DepthCache[i].worldMinDepth = 0.0f;
        g_DepthCache[i].worldMaxDepth = 1.0f;
        g_DepthCache[i].hasWorldVp = false;
        // Reclaim stale depth buffer VRAM within ~30 frames after Options -> Video MSAA/Quality changes
        if (g_DepthCache[i].srv && (curFrame - g_DepthCache[i].lastBindFrame) > 30u) {
            SafeRelease(g_DepthCache[i].srv);
            g_DepthCache[i] = DepthSrvCacheSlot{};
        }
    }
    ReleaseSRWLockExclusive(&g_DepthCacheLock);
}

static HRESULT STDMETHODCALLTYPE Hook_ScPresent(IDXGISwapChain* pThis, UINT SyncInterval, UINT Flags) {
    PFN_ScPresent orig = (PFN_ScPresent)g_Vtbl_ScPresent.GetOrig(pThis);
    if (!g_Cfg.enabled || pThis != g_ActiveSwapChain || (Flags & DXGI_PRESENT_TEST)) {
        if (pThis == g_ActiveSwapChain && !(Flags & DXGI_PRESENT_TEST)) {
            InterlockedExchange(&g_RenderPost3dPhase, 0);
        }
        ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
        return orig(pThis, SyncInterval, Flags);
    }

    g_RenderThreadId = GetCurrentThreadId();
    ++g_PresentFrameCount;
    TryInstallFrostbiteHooks();

    if (g_GameHwnd && !g_WndProcInstalled && IsVirtualSupersamplingConfigured()) {
        EnsureUser32HooksInstalled();
        g_WndIsUnicode = IsWindowUnicode(g_GameHwnd) != FALSE;
        WNDPROC cur = (WNDPROC)(g_WndIsUnicode
            ? GetWindowLongW(g_GameHwnd, GWL_WNDPROC)
            : GetWindowLongA(g_GameHwnd, GWL_WNDPROC));
        if (cur && cur != &SsaaWndProc && (cur != g_InitialWndProc || g_PresentFrameCount >= 5)) {
            g_OrigWndProc = cur; // Set BEFORE SetWindowLong so recursive WndProc calls never see nullptr!
            WNDPROC prev = (WNDPROC)(g_WndIsUnicode
                ? SetWindowLongW(g_GameHwnd, GWL_WNDPROC, (LONG)&SsaaWndProc)
                : SetWindowLongA(g_GameHwnd, GWL_WNDPROC, (LONG)&SsaaWndProc));
            if (prev) g_OrigWndProc = prev;
            g_WndProcInstalled = true;
        }
    }

    PollHotkeys();

    // If a 3D frame rendered without triggering UiDrawHud, run non-temporal spatial CAS/EdgeAA only
    // (never temporal over post-HUD Coherent Renoir WebUI!) and disable camera jitter after 2 consecutive HUD-less 3D frames
    if (!g_PreHudProcessedThisFrame && g_SceneDepthCapturedThisFrame) {
        if (g_ConsecutiveHudless3dFrames < 100u) {
            ++g_ConsecutiveHudless3dFrames;
            if (g_ConsecutiveHudless3dFrames == 2u) {
                RefreshTemporalJitterFlag();
            }
        }
        if (g_Cfg.aaMode != 3) {
            ExecutePreHud3dReconstruction(false);
        }
    }

    if (!g_PipelineActive || !g_VirtualBackBuffer || !g_RealBackBufferRTV || !g_Context || !EnsureShadersCompiled()) {
        if (g_VirtualBackBuffer && g_RealBackBufferRTV && g_Context && g_CanFastCopyPresent) {
            ID3D11Resource* realBB = nullptr;
            g_RealBackBufferRTV->GetResource(&realBB);
            if (realBB) {
                ScopedTlsFlag internalGuard(t_InInternalContextCall);
                g_Context->CopyResource(realBB, g_VirtualBackBuffer);
                realBB->Release();
            }
        }
        ResetPerFrameStateAndCollectStaleDepth();
        ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
        return orig(pThis, SyncInterval, Flags);
    }

    const bool needDownsample = (g_VirtW != g_PhysW || g_VirtH != g_PhysH);
    const float toastAlpha = ComputeEffectiveOsdAlpha();
    const bool osdVisible = (toastAlpha > 0.001f);
    SyncTelemetryEnableToWorker(false);
    if (g_Cfg.aaMode == 4 && g_WorkerProc && ((g_PresentFrameCount & 31u) == 0u || g_DlaaUnwaitedFrame > 0)) {
        if (!IsDlaaWorkerProcessAlive()) {
            g_PendingBridgeCheck = true;
        }
    }
    OsdStripData osd = {};
    if (osdVisible) {
        UpdateOsdFrameMetrics();
        BuildTopOsdStrip(osd);
    } else if (g_OsdDisplayedFps != 0 || g_FrameDtRingCount != 0) {
        ResetOsdFrameMetrics();
    }

    // Native 1080p fast path: 0.008ms hardware DMA CopyResource + <0.003ms sub-viewport top strip (~4,400 px only!)
    if (!needDownsample && g_CanFastCopyPresent) {
        ID3D11Resource* realBB = nullptr;
        g_RealBackBufferRTV->GetResource(&realBB);
        if (realBB) {
            ScopedTlsFlag internalGuard(t_InInternalContextCall);
            g_Context->CopyResource(realBB, g_VirtualBackBuffer);
            realBB->Release();
        }
        if (toastAlpha > 0.001f && osd.boxW > 0 && osd.boxH > 0) {
            D3d11StateBackup backup;
            backup.Capture(g_Context);
            {
                ScopedTlsFlag internalGuard(t_InInternalContextCall);
                ID3D11ShaderResourceView* nullSrvs[4] = {};
                g_Context->PSSetShaderResources(0, 4, nullSrvs);
                SetupSubRectPassState((FLOAT)osd.boxX, (FLOAT)osd.boxY, (FLOAT)osd.boxW, (FLOAT)osd.boxH);

                Mat4f ident = {};
                ident.m[0][0] = ident.m[1][1] = ident.m[2][2] = ident.m[3][3] = 1.0f;
                FillConstantBuffer(toastAlpha, g_Cfg.aaMode, false, 0.0f, 0.0f,
                                   0.0f, 1.0f, 0.0f, 1, ident, ident, -1, &osd);

                g_Context->OMSetRenderTargets(1, &g_RealBackBufferRTV, nullptr);
                ID3D11ShaderResourceView* srvs[4] = { g_VirtualUnormSRV, nullptr, nullptr, nullptr };
                g_Context->PSSetShaderResources(0, 4, srvs);
                g_Context->PSSetShader(g_PresentToastPS, nullptr, 0);
                g_Context->Draw(3, 0);
                g_Context->PSSetShaderResources(0, 4, nullSrvs);
            }
            backup.Restore(g_Context);
        }
    } else {
        D3d11StateBackup backup;
        backup.Capture(g_Context);
        {
            ScopedTlsFlag internalGuard(t_InInternalContextCall);
            ID3D11ShaderResourceView* nullSrvs[4] = {};
            g_Context->PSSetShaderResources(0, 4, nullSrvs);
            SetupFullscreenPassState((UINT)g_PhysW, (UINT)g_PhysH);

            Mat4f ident = {};
            ident.m[0][0] = ident.m[1][1] = ident.m[2][2] = ident.m[3][3] = 1.0f;
            FillConstantBuffer(toastAlpha, g_Cfg.aaMode, false, 0.0f, 0.0f,
                               0.0f, 1.0f, 0.0f, 1, ident, ident, -1,
                               (toastAlpha > 0.001f) ? &osd : nullptr);

            g_Context->OMSetRenderTargets(1, &g_RealBackBufferRTV, nullptr);
            if (needDownsample) {
                ID3D11ShaderResourceView* srvs[4] = { g_VirtualSRV, nullptr, nullptr, nullptr };
                g_Context->PSSetShaderResources(0, 4, srvs);
                g_Context->PSSetShader(g_DownsampleCatmullPS, nullptr, 0);
            } else {
                ID3D11ShaderResourceView* srvs[4] = { g_VirtualUnormSRV, nullptr, nullptr, nullptr };
                g_Context->PSSetShaderResources(0, 4, srvs);
                g_Context->PSSetShader(g_PresentToastPS, nullptr, 0);
            }
            g_Context->Draw(3, 0);
            g_Context->PSSetShaderResources(0, 4, nullSrvs);
        }
        backup.Restore(g_Context);
    }

    EndFrameLatencyMeasurementBeforePresent();
    if (osdVisible && g_LatencyFence && g_Context4) {
        ScopedTlsFlag internalGuard(t_InInternalContextCall);
        ++g_LatencyFenceSignaled;
        g_Context4->Signal(g_LatencyFence, g_LatencyFenceSignaled);
    }

    D3d11StateBackup flipGuard;
    if (g_UsingFlipModel) flipGuard.Capture(g_Context);

    UINT presentFlags = Flags;
    if (g_UsingFlipModel && g_AllowTearingSupported && SyncInterval == 0) {
        BOOL isFs = FALSE;
        PFN_ScGetFullscreen origGetFs = (PFN_ScGetFullscreen)g_Vtbl_ScGetFullscreen.GetOrig(pThis);
        if (origGetFs) {
            ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
            origGetFs(pThis, &isFs, nullptr);
        }
        if (!isFs) presentFlags |= DXGI_PRESENT_ALLOW_TEARING;
    }

    HRESULT hr = S_OK;
    {
        ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
        hr = orig(pThis, SyncInterval, presentFlags);
    }

    if (g_UsingFlipModel) flipGuard.Restore(g_Context);

    // Keep cached Windowed state synced if user Alt+Tabbed out of Exclusive Fullscreen
    if (hr == DXGI_STATUS_OCCLUDED &&
        g_HasCachedScDesc && !IsVirtualSupersamplingConfigured() && !IsFlipTearingSwapChain()) {
        BOOL actualFs = FALSE;
        PFN_ScGetFullscreen origGetFs = (PFN_ScGetFullscreen)g_Vtbl_ScGetFullscreen.GetOrig(pThis);
        if (origGetFs) {
            ScopedTlsFlag scGuard(t_InInternalSwapChainCall);
            if (SUCCEEDED(origGetFs(pThis, &actualFs, nullptr))) {
                g_VirtualFullscreen = actualFs;
                g_CachedScDesc.Windowed = !actualFs;
            }
        }
    }

    ResetPerFrameStateAndCollectStaleDepth();

    // Perform any deferred DX12 worker restart / startup / rebind cleanly post-Present (never mid-HUD!)
    if (g_PendingWorkerRestart) {
        g_PendingWorkerRestart = false;
        g_PendingBridgeCheck = false;
        g_WorkerRetryFailures = 0;
        g_WorkerFailedPermanently = false;
        g_WorkerNextRetryQpcMs = 0.0;
        RetireDlaaWorkerAsync();
        if (g_Cfg.aaMode == 4) {
            RebuildOrRebindDlaaBridge();
        }
    } else if (g_PendingBridgeCheck || g_WorkerInitInFlight) {
        g_PendingBridgeCheck = false;
        if (g_Cfg.aaMode == 4 && !g_WorkerFailedPermanently) {
            RebuildOrRebindDlaaBridge();
        }
    }

    return hr;
}

// ============================================================================
// Proactive Options -> Video Freeze Shield + Pre-Cached Display Mode Sanitizer
// - Hides virtual/software & secondary headless compute GPUs while preserving MUX-less Optimus dGPUs
// - Deduplicates 244 Scaling/Interlaced mode triplets -> ~35 clean progressive modes in RAM
// - Keys g_ModeCache by HMONITOR + DeviceName + Registry Desktop Size (immune to IDXGIOutput* reuse!)
// ============================================================================
typedef HRESULT (STDMETHODCALLTYPE *PFN_GetDisplayModeList)(IDXGIOutput*, DXGI_FORMAT, UINT, UINT*, DXGI_MODE_DESC*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_FindClosestMatchingMode)(IDXGIOutput*, const DXGI_MODE_DESC*, DXGI_MODE_DESC*, IUnknown*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_AdapterEnumOutputs)(IDXGIAdapter*, UINT, IDXGIOutput**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_FactoryEnumAdapters)(IDXGIFactory*, UINT, IDXGIAdapter**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_FactoryEnumAdapters1)(IDXGIFactory1*, UINT, IDXGIAdapter1**);

static bool IsSupportedColorModeFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
}

struct CachedOutputModes {
    HMONITOR hMonitor = nullptr;
    wchar_t deviceName[32] = { 0 };
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT flags = 0;
    UINT nativeW = 0;
    UINT nativeH = 0;
    uint64_t lastUseSeq = 0;
    std::vector<DXGI_MODE_DESC> combinedModes;
};

static SRWLOCK g_ModeCacheLock = SRWLOCK_INIT;
static CachedOutputModes g_ModeCache[16] = {};
static uint64_t g_ModeCacheUseCounter = 0;

static void SanitizeAndFilterRealModes(
    UINT nativeW,
    UINT nativeH,
    const std::vector<DXGI_MODE_DESC>& rawModes,
    std::vector<DXGI_MODE_DESC>& outCleanModes)
{
    if (!g_Cfg.sanitizeModeList) {
        outCleanModes = rawModes;
        return;
    }
    outCleanModes.clear();
    outCleanModes.reserve(rawModes.size());

    const bool filterTiny = (nativeW >= 1024 && nativeH >= 720);
    for (const auto& m : rawModes) {
        if (filterTiny && (m.Width < 1024 || m.Height < 720)) continue;
        if (m.ScanlineOrdering != DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE &&
            m.ScanlineOrdering != DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED) {
            continue;
        }
        double hz = (m.RefreshRate.Denominator > 0)
                    ? ((double)m.RefreshRate.Numerator / (double)m.RefreshRate.Denominator)
                    : 60.0;

        int dupIdx = -1;
        for (size_t i = 0; i < outCleanModes.size(); ++i) {
            const auto& e = outCleanModes[i];
            if (e.Width == m.Width && e.Height == m.Height && e.Format == m.Format) {
                double ehz = (e.RefreshRate.Denominator > 0)
                             ? ((double)e.RefreshRate.Numerator / (double)e.RefreshRate.Denominator)
                             : 60.0;
                if (fabs(hz - ehz) < 0.15) {
                    dupIdx = (int)i;
                    break;
                }
            }
        }
        if (dupIdx < 0) {
            DXGI_MODE_DESC clean = m;
            clean.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
            clean.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
            outCleanModes.push_back(clean);
        } else if (m.Scaling == DXGI_MODE_SCALING_UNSPECIFIED) {
            DXGI_MODE_DESC clean = m;
            clean.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
            outCleanModes[dupIdx] = clean;
        }
    }
    if (outCleanModes.empty()) {
        outCleanModes = rawModes;
    }
}

static void BuildVirtualSsaaModes(
    UINT nativeW,
    UINT nativeH,
    DXGI_FORMAT fmt,
    const std::vector<DXGI_MODE_DESC>& realModes,
    std::vector<DXGI_MODE_DESC>& outVirtModes)
{
    outVirtModes.clear();
    if (!g_Cfg.enabled || !g_Cfg.exposeVirtualResolutions || !IsSupportedColorModeFormat(fmt) || realModes.empty()) return;
    if (nativeW < 1024 || nativeH < 720) return;

    DXGI_RATIONAL bestRate = realModes.back().RefreshRate;
    double bestHz = 0.0;
    for (const auto& m : realModes) {
        if (m.Width == nativeW && m.Height == nativeH && m.RefreshRate.Denominator > 0) {
            double hz = (double)m.RefreshRate.Numerator / (double)m.RefreshRate.Denominator;
            if (hz > bestHz) {
                bestHz = hz;
                bestRate = m.RefreshRate;
            }
        }
    }

    const int numNumer[6] = { 5, 4, 3, 5, 7, 2 };
    const int numDenom[6] = { 4, 3, 2, 3, 4, 1 };
    for (int s = 0; s < 6; ++s) {
        UINT vw = ((nativeW * numNumer[s]) / numDenom[s]) & ~1u;
        UINT vh = ((nativeH * numNumer[s]) / numDenom[s]) & ~1u;
        if (vw <= nativeW || vh <= nativeH || vw > 7680 || vh > 4320) continue;
        bool alreadyReal = false;
        for (const auto& rm : realModes) {
            if (rm.Width == vw && rm.Height == vh) { alreadyReal = true; break; }
        }
        if (alreadyReal) continue;
        DXGI_MODE_DESC vm = {};
        vm.Width = vw; vm.Height = vh; vm.RefreshRate = bestRate; vm.Format = fmt;
        vm.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
        vm.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
        outVirtModes.push_back(vm);
    }
}

static bool QueryNativeOutputSize(IDXGIOutput* pOutput, DXGI_OUTPUT_DESC& outDesc, UINT& outW, UINT& outH) {
    outDesc = {};
    outW = 0;
    outH = 0;
    if (!pOutput || FAILED(pOutput->GetDesc(&outDesc))) return false;

    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (outDesc.DeviceName[0] && EnumDisplaySettingsExW(outDesc.DeviceName, ENUM_REGISTRY_SETTINGS, &dm, 0) &&
        dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
        outW = (UINT)dm.dmPelsWidth;
        outH = (UINT)dm.dmPelsHeight;
        return true;
    }
    outW = (UINT)(outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left);
    outH = (UINT)(outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top);
    return (outW >= 640 && outH >= 480);
}

static bool GetOrBuildCachedModesCopy(
    IDXGIOutput* pThis,
    DXGI_FORMAT EnumFormat,
    UINT Flags,
    std::vector<DXGI_MODE_DESC>& outModes,
    UINT* outNativeW = nullptr,
    UINT* outNativeH = nullptr)
{
    DXGI_OUTPUT_DESC od = {};
    UINT nativeW = 0, nativeH = 0;
    if (!QueryNativeOutputSize(pThis, od, nativeW, nativeH)) return false;
    if (outNativeW) *outNativeW = nativeW;
    if (outNativeH) *outNativeH = nativeH;

    AcquireSRWLockExclusive(&g_ModeCacheLock);
    for (int i = 0; i < 16; ++i) {
        if (g_ModeCache[i].lastUseSeq > 0 &&
            g_ModeCache[i].hMonitor == od.Monitor &&
            g_ModeCache[i].format == EnumFormat &&
            g_ModeCache[i].flags == Flags &&
            g_ModeCache[i].nativeW == nativeW &&
            g_ModeCache[i].nativeH == nativeH &&
            wcscmp(g_ModeCache[i].deviceName, od.DeviceName) == 0) {
            g_ModeCache[i].lastUseSeq = ++g_ModeCacheUseCounter;
            outModes = g_ModeCache[i].combinedModes;
            ReleaseSRWLockExclusive(&g_ModeCacheLock);
            return true;
        }
    }
    ReleaseSRWLockExclusive(&g_ModeCacheLock);

    PFN_GetDisplayModeList orig = (PFN_GetDisplayModeList)g_Vtbl_OutputGetDisplayModeList.GetOrig(pThis);
    if (!orig) return false;

    UINT rawCount = 0;
    if (FAILED(orig(pThis, EnumFormat, Flags, &rawCount, nullptr)) || rawCount == 0) return false;

    std::vector<DXGI_MODE_DESC> rawModes(rawCount);
    if (FAILED(orig(pThis, EnumFormat, Flags, &rawCount, rawModes.data())) || rawCount == 0) return false;
    rawModes.resize(rawCount);

    std::vector<DXGI_MODE_DESC> cleanModes;
    SanitizeAndFilterRealModes(nativeW, nativeH, rawModes, cleanModes);

    std::vector<DXGI_MODE_DESC> virtModes;
    BuildVirtualSsaaModes(nativeW, nativeH, EnumFormat, cleanModes, virtModes);

    std::vector<DXGI_MODE_DESC> combined;
    combined.reserve(cleanModes.size() + virtModes.size());
    combined.insert(combined.end(), cleanModes.begin(), cleanModes.end());
    combined.insert(combined.end(), virtModes.begin(), virtModes.end());

    AcquireSRWLockExclusive(&g_ModeCacheLock);
    int victim = 0;
    uint64_t oldestSeq = UINT64_MAX;
    for (int i = 0; i < 16; ++i) {
        if (g_ModeCache[i].lastUseSeq == 0) { victim = i; break; }
        if (g_ModeCache[i].lastUseSeq < oldestSeq) {
            oldestSeq = g_ModeCache[i].lastUseSeq;
            victim = i;
        }
    }
    CachedOutputModes& slot = g_ModeCache[victim];
    slot.hMonitor = od.Monitor;
    wcsncpy_s(slot.deviceName, 32, od.DeviceName, _TRUNCATE);
    slot.format = EnumFormat;
    slot.flags = Flags;
    slot.nativeW = nativeW;
    slot.nativeH = nativeH;
    slot.lastUseSeq = ++g_ModeCacheUseCounter;
    slot.combinedModes = combined;
    outModes = std::move(combined);
    ReleaseSRWLockExclusive(&g_ModeCacheLock);
    return true;
}

static HRESULT STDMETHODCALLTYPE Hook_GetDisplayModeList(
    IDXGIOutput* pThis, DXGI_FORMAT EnumFormat, UINT Flags, UINT* pNumModes, DXGI_MODE_DESC* pDesc)
{
    PFN_GetDisplayModeList orig = (PFN_GetDisplayModeList)g_Vtbl_OutputGetDisplayModeList.GetOrig(pThis);
    if (!pNumModes || !g_Cfg.enabled ||
        (!g_Cfg.exposeVirtualResolutions && !g_Cfg.sanitizeModeList) ||
        !IsSupportedColorModeFormat(EnumFormat)) {
        return orig(pThis, EnumFormat, Flags, pNumModes, pDesc);
    }

    std::vector<DXGI_MODE_DESC> modes;
    if (!GetOrBuildCachedModesCopy(pThis, EnumFormat, Flags, modes) || modes.empty()) {
        return orig(pThis, EnumFormat, Flags, pNumModes, pDesc);
    }

    UINT totalCount = (UINT)modes.size();
    if (!pDesc) { *pNumModes = totalCount; return S_OK; }
    if (*pNumModes < totalCount) { *pNumModes = totalCount; return DXGI_ERROR_MORE_DATA; }

    memcpy(pDesc, modes.data(), totalCount * sizeof(DXGI_MODE_DESC));
    *pNumModes = totalCount;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE Hook_FindClosestMatchingMode(
    IDXGIOutput* pThis, const DXGI_MODE_DESC* pModeToMatch, DXGI_MODE_DESC* pClosestMatch, IUnknown* pConcernedDevice)
{
    PFN_FindClosestMatchingMode orig = (PFN_FindClosestMatchingMode)g_Vtbl_OutputFindClosestMode.GetOrig(pThis);
    if (g_Cfg.enabled && g_Cfg.exposeVirtualResolutions && pModeToMatch && pClosestMatch) {
        DXGI_OUTPUT_DESC od = {};
        UINT monW = 0, monH = 0;
        if (QueryNativeOutputSize(pThis, od, monW, monH) &&
            monW >= 1024 && monH >= 720 && (pModeToMatch->Width > monW || pModeToMatch->Height > monH)) {
            DXGI_FORMAT qFmt = (pModeToMatch->Format != DXGI_FORMAT_UNKNOWN) ? pModeToMatch->Format : DXGI_FORMAT_R8G8B8A8_UNORM;
            DXGI_MODE_DESC nativeQuery = *pModeToMatch;
            nativeQuery.Width = monW;
            nativeQuery.Height = monH;
            nativeQuery.Format = qFmt;
            DXGI_MODE_DESC nativeMatch = {};
            if (SUCCEEDED(orig(pThis, &nativeQuery, &nativeMatch, pConcernedDevice))) {
                *pClosestMatch = nativeMatch;
                pClosestMatch->Width = pModeToMatch->Width;
                pClosestMatch->Height = pModeToMatch->Height;
                return S_OK;
            }
        }
    }
    return orig(pThis, pModeToMatch, pClosestMatch, pConcernedDevice);
}

static HRESULT STDMETHODCALLTYPE Hook_AdapterEnumOutputs(IDXGIAdapter* pThis, UINT Output, IDXGIOutput** ppOutput) {
    PFN_AdapterEnumOutputs orig = (PFN_AdapterEnumOutputs)g_Vtbl_AdapterEnumOutputs.GetOrig(pThis);
    HRESULT hr = orig(pThis, Output, ppOutput);
    if (SUCCEEDED(hr) && ppOutput && *ppOutput) {
        g_Vtbl_OutputGetDisplayModeList.Hook(*ppOutput, 8, &Hook_GetDisplayModeList);
        g_Vtbl_OutputFindClosestMode.Hook(*ppOutput, 9, &Hook_FindClosestMatchingMode);
        if (g_Cfg.exposeVirtualResolutions || g_Cfg.sanitizeModeList) {
            std::vector<DXGI_MODE_DESC> warm;
            GetOrBuildCachedModesCopy(*ppOutput, DXGI_FORMAT_R8G8B8A8_UNORM, 0, warm);
            GetOrBuildCachedModesCopy(*ppOutput, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_ENUM_MODES_INTERLACED, warm);
            GetOrBuildCachedModesCopy(*ppOutput, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_ENUM_MODES_INTERLACED, warm);
        }
    }
    return hr;
}

static bool AdapterHasConnectedOutput(IDXGIAdapter* ad) {
    if (!ad) return false;
    PFN_AdapterEnumOutputs origEnumOut = (PFN_AdapterEnumOutputs)g_Vtbl_AdapterEnumOutputs.GetOrig(ad);
    IDXGIOutput* out0 = nullptr;
    HRESULT hr = origEnumOut ? origEnumOut(ad, 0, &out0) : ad->EnumOutputs(0, &out0);
    if (SUCCEEDED(hr) && out0) {
        out0->Release();
        return true;
    }
    return false;
}

struct RawAdapterProbeInfo {
    UINT vendorId = 0;
    SIZE_T dedicatedVram = 0;
    bool isSoftware = false;
    bool hasOutput = false;
};

static void InspectAdapterCandidate(IDXGIAdapter* cand, RawAdapterProbeInfo& info) {
    info = RawAdapterProbeInfo{};
    if (!cand) return;
    DXGI_ADAPTER_DESC desc = {};
    if (SUCCEEDED(cand->GetDesc(&desc))) {
        info.vendorId = desc.VendorId;
        info.dedicatedVram = desc.DedicatedVideoMemory;
        if (desc.VendorId == 0x1414) {
            info.isSoftware = true;
        }
    }
    IDXGIAdapter1* ad1 = nullptr;
    if (SUCCEEDED(cand->QueryInterface(__uuidof(IDXGIAdapter1), (void**)&ad1)) && ad1) {
        DXGI_ADAPTER_DESC1 desc1 = {};
        if (SUCCEEDED(ad1->GetDesc1(&desc1)) && (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            info.isSoftware = true;
        }
        ad1->Release();
    }
    info.hasOutput = AdapterHasConnectedOutput(cand);
}

static void ComputeFilteredAdapterKeepMask(const RawAdapterProbeInfo* infos, UINT count, bool keepMask[32]) {
    for (UINT i = 0; i < 32; ++i) keepMask[i] = false;
    if (count == 0) return;

    auto vendorHasDisplayOutput = [&](UINT vid) -> bool {
        for (UINT i = 0; i < count; ++i) {
            if (!infos[i].isSoftware && infos[i].hasOutput && infos[i].vendorId == vid) {
                return true;
            }
        }
        return false;
    };

    UINT keptCount = 0;
    for (UINT i = 0; i < count; ++i) {
        const RawAdapterProbeInfo& a = infos[i];
        bool keep = false;
        if (!a.isSoftware) {
            if (a.hasOutput) {
                keep = true;
            } else {
                // Preserve render-only discrete GPUs on MUX-less Optimus / hybrid laptops (e.g. iGPU has panel,
                // NVIDIA/AMD dGPU has 0 outputs), while hiding secondary headless compute cards when the same
                // vendor already drives a display (e.g. RTX 5090 w/ monitor + headless RTX PRO 6000) and hiding
                // virtual/emulator display adapters (MuMu, Basic Render, etc.).
                const bool isDiscreteHwVendor = (a.vendorId == 0x10DEu || a.vendorId == 0x1002u);
                const bool hasRealDiscreteVram = (a.dedicatedVram >= (SIZE_T)(512ULL * 1024ULL * 1024ULL));
                if (isDiscreteHwVendor && hasRealDiscreteVram && !vendorHasDisplayOutput(a.vendorId)) {
                    keep = true;
                }
            }
        }
        keepMask[i] = keep;
        if (keep) ++keptCount;
    }

    if (keptCount == 0) {
        keepMask[0] = true;
    }
}

static HRESULT STDMETHODCALLTYPE Hook_FactoryEnumAdapters(IDXGIFactory* pThis, UINT Adapter, IDXGIAdapter** ppAdapter) {
    PFN_FactoryEnumAdapters orig = (PFN_FactoryEnumAdapters)g_Vtbl_FactoryEnumAdapters.GetOrig(pThis);
    if (!ppAdapter) return DXGI_ERROR_INVALID_CALL;
    if (!g_Cfg.enabled || !g_Cfg.hideOutputlessAdapters) {
        HRESULT hr = orig(pThis, Adapter, ppAdapter);
        if (SUCCEEDED(hr) && *ppAdapter) g_Vtbl_AdapterEnumOutputs.Hook(*ppAdapter, 7, &Hook_AdapterEnumOutputs);
        return hr;
    }

    RawAdapterProbeInfo infos[32] = {};
    UINT rawCount = 0;
    for (UINT rawIdx = 0; rawIdx < 32; ++rawIdx) {
        IDXGIAdapter* cand = nullptr;
        if (FAILED(orig(pThis, rawIdx, &cand)) || !cand) break;
        InspectAdapterCandidate(cand, infos[rawIdx]);
        cand->Release();
        ++rawCount;
    }

    bool keepMask[32] = {};
    ComputeFilteredAdapterKeepMask(infos, rawCount, keepMask);

    UINT logicalIdx = 0;
    for (UINT rawIdx = 0; rawIdx < rawCount; ++rawIdx) {
        if (!keepMask[rawIdx]) continue;
        if (logicalIdx == Adapter) {
            IDXGIAdapter* chosen = nullptr;
            HRESULT hr = orig(pThis, rawIdx, &chosen);
            if (SUCCEEDED(hr) && chosen) {
                g_Vtbl_AdapterEnumOutputs.Hook(chosen, 7, &Hook_AdapterEnumOutputs);
                *ppAdapter = chosen;
                return S_OK;
            }
            break;
        }
        ++logicalIdx;
    }
    *ppAdapter = nullptr;
    return DXGI_ERROR_NOT_FOUND;
}

static HRESULT STDMETHODCALLTYPE Hook_FactoryEnumAdapters1(IDXGIFactory1* pThis, UINT Adapter, IDXGIAdapter1** ppAdapter) {
    PFN_FactoryEnumAdapters1 orig = (PFN_FactoryEnumAdapters1)g_Vtbl_FactoryEnumAdapters1.GetOrig(pThis);
    if (!ppAdapter) return DXGI_ERROR_INVALID_CALL;
    if (!g_Cfg.enabled || !g_Cfg.hideOutputlessAdapters) {
        HRESULT hr = orig(pThis, Adapter, ppAdapter);
        if (SUCCEEDED(hr) && *ppAdapter) g_Vtbl_AdapterEnumOutputs.Hook(*ppAdapter, 7, &Hook_AdapterEnumOutputs);
        return hr;
    }

    RawAdapterProbeInfo infos[32] = {};
    UINT rawCount = 0;
    for (UINT rawIdx = 0; rawIdx < 32; ++rawIdx) {
        IDXGIAdapter1* cand = nullptr;
        if (FAILED(orig(pThis, rawIdx, &cand)) || !cand) break;
        InspectAdapterCandidate(cand, infos[rawIdx]);
        cand->Release();
        ++rawCount;
    }

    bool keepMask[32] = {};
    ComputeFilteredAdapterKeepMask(infos, rawCount, keepMask);

    UINT logicalIdx = 0;
    for (UINT rawIdx = 0; rawIdx < rawCount; ++rawIdx) {
        if (!keepMask[rawIdx]) continue;
        if (logicalIdx == Adapter) {
            IDXGIAdapter1* chosen = nullptr;
            HRESULT hr = orig(pThis, rawIdx, &chosen);
            if (SUCCEEDED(hr) && chosen) {
                g_Vtbl_AdapterEnumOutputs.Hook(chosen, 7, &Hook_AdapterEnumOutputs);
                *ppAdapter = chosen;
                return S_OK;
            }
            break;
        }
        ++logicalIdx;
    }
    *ppAdapter = nullptr;
    return DXGI_ERROR_NOT_FOUND;
}

typedef HRESULT (STDMETHODCALLTYPE *PFN_FactoryCreateSwapChain)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
static HRESULT STDMETHODCALLTYPE Hook_FactoryCreateSwapChain(
    IDXGIFactory* pThis, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
{
    PFN_FactoryCreateSwapChain orig = (PFN_FactoryCreateSwapChain)g_Vtbl_FactoryCreateSwapChain.GetOrig(pThis);
    if (!g_Cfg.enabled || !pDevice || !pDesc || !ppSwapChain || !pDesc->OutputWindow) {
        return orig(pThis, pDevice, pDesc, ppSwapChain);
    }

    // Never hijack secondary/child/overlay swapchains if main game swapchain is already active!
    LONG wndStyle = GetWindowLongW(pDesc->OutputWindow, GWL_STYLE);
    if ((wndStyle & WS_CHILD) != 0 ||
        (g_ActiveSwapChain != nullptr && g_GameHwnd != nullptr && IsWindow(g_GameHwnd) && pDesc->OutputWindow != g_GameHwnd)) {
        return orig(pThis, pDevice, pDesc, ppSwapChain);
    }

    ID3D11Device* d3d11Dev = nullptr;
    if (FAILED(pDevice->QueryInterface(__uuidof(ID3D11Device), (void**)&d3d11Dev)) || !d3d11Dev) {
        return orig(pThis, pDevice, pDesc, ppSwapChain);
    }

    ReleaseAllD3dResources();
    g_Device = d3d11Dev;
    g_Device->GetImmediateContext(&g_Context);
    g_Device->QueryInterface(__uuidof(ID3D11Device5), (void**)&g_Device5);
    if (g_Context) g_Context->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&g_Context4);

    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(g_Device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
        IDXGIAdapter* ad = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&ad)) && ad) {
            DXGI_ADAPTER_DESC adDesc = {};
            if (SUCCEEDED(ad->GetDesc(&adDesc))) g_AdapterLuid = adDesc.AdapterLuid;
            ad->Release();
        }
        dxgiDev->Release();
    }

    g_Vtbl_CreateRTV.Hook(g_Device, 9, &Hook_CreateRenderTargetView);
    g_Vtbl_CreateDefCtx.Hook(g_Device, 27, &Hook_CreateDeferredContext);
    if (g_Context) {
        HookContextVtable(g_Context);
    }

    g_GameHwnd = pDesc->OutputWindow;
    g_WndIsUnicode = IsWindowUnicode(g_GameHwnd) != FALSE;
    g_InitialWndProc = (WNDPROC)(g_WndIsUnicode
        ? GetWindowLongW(g_GameHwnd, GWL_WNDPROC)
        : GetWindowLongA(g_GameHwnd, GWL_WNDPROC));
    g_SavedWndStyle = g_WndIsUnicode
        ? GetWindowLongW(g_GameHwnd, GWL_STYLE)
        : GetWindowLongA(g_GameHwnd, GWL_STYLE);
    g_HasSavedWndStyle = true;
    g_WndProcInstalled = false;
    g_PresentFrameCount = 0;
    g_LastDlaa3dPresentFrame = 0;

    RefreshMonitorRectForWindow(g_GameHwnd);
    g_AllowTearingSupported = QueryDxgiTearingSupport(pThis);

    RECT clientRc = {};
    int clientW = g_MonW, clientH = g_MonH;
    PFN_GetClientRect fnGcr = Orig_GetClientRect ? Orig_GetClientRect : &GetClientRect;
    if (fnGcr(g_GameHwnd, &clientRc) && (clientRc.right - clientRc.left) > 0 && (clientRc.bottom - clientRc.top) > 0) {
        clientW = clientRc.right - clientRc.left;
        clientH = clientRc.bottom - clientRc.top;
    }

    g_VirtW = (pDesc->BufferDesc.Width > 0) ? (int)pDesc->BufferDesc.Width : clientW;
    g_VirtH = (pDesc->BufferDesc.Height > 0) ? (int)pDesc->BufferDesc.Height : clientH;
    g_AppFormat = (pDesc->BufferDesc.Format != DXGI_FORMAT_UNKNOWN)
        ? pDesc->BufferDesc.Format
        : DXGI_FORMAT_R8G8B8A8_UNORM;
    g_VirtualFullscreen = !pDesc->Windowed;

    DXGI_SWAP_CHAIN_DESC realDesc = *pDesc;
    realDesc.BufferDesc.Format = MakeUnormFormat(g_AppFormat);
    g_UsingFlipModel = false;

    if (g_VirtW > g_MonW || g_VirtH > g_MonH) {
        g_PhysW = g_MonW;
        g_PhysH = g_MonH;
        ForceBorderlessPhysicalWindow(g_GameHwnd);
        realDesc.BufferDesc.Width = (UINT)g_PhysW;
        realDesc.BufferDesc.Height = (UINT)g_PhysH;
        realDesc.Windowed = TRUE;

        DXGI_SWAP_CHAIN_DESC flipDesc = realDesc;
        flipDesc.SampleDesc.Count = 1;
        flipDesc.SampleDesc.Quality = 0;
        flipDesc.BufferCount = (realDesc.BufferCount < 2) ? 2 : realDesc.BufferCount;
        flipDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (g_AllowTearingSupported) {
            flipDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        HRESULT hrFlip = orig(pThis, pDevice, &flipDesc, ppSwapChain);
        if (SUCCEEDED(hrFlip) && *ppSwapChain) {
            g_UsingFlipModel = true;
            g_ActiveSwapChainFlags = flipDesc.Flags;
            realDesc = flipDesc;
        } else {
            HRESULT hrLeg = orig(pThis, pDevice, &realDesc, ppSwapChain);
            if (FAILED(hrLeg) || !*ppSwapChain) {
                ReleaseAllD3dResources();
                return hrLeg;
            }
            g_ActiveSwapChainFlags = realDesc.Flags;
        }
    } else {
        g_PhysW = g_VirtW;
        g_PhysH = g_VirtH;
        HRESULT hrNat = orig(pThis, pDevice, &realDesc, ppSwapChain);
        if (FAILED(hrNat) || !*ppSwapChain) {
            // Fallback to unmodified app format if driver rejected MakeUnormFormat
            realDesc.BufferDesc.Format = pDesc->BufferDesc.Format;
            hrNat = orig(pThis, pDevice, &realDesc, ppSwapChain);
            if (FAILED(hrNat) || !*ppSwapChain) {
                ReleaseAllD3dResources();
                return hrNat;
            }
        }
        g_ActiveSwapChainFlags = realDesc.Flags;
    }

    g_ActiveSwapChain = *ppSwapChain;
    g_CachedScDesc = realDesc;
    g_CachedScDesc.BufferDesc.Width = (UINT)g_VirtW;
    g_CachedScDesc.BufferDesc.Height = (UINT)g_VirtH;
    g_CachedScDesc.BufferDesc.Format = g_AppFormat;
    g_CachedScDesc.Windowed = !g_VirtualFullscreen;
    g_HasCachedScDesc = true;

    g_Vtbl_ScRelease.Hook(g_ActiveSwapChain,       2,  &Hook_ScRelease);
    g_Vtbl_ScPresent.Hook(g_ActiveSwapChain,       8,  &Hook_ScPresent);
    g_Vtbl_ScGetBuffer.Hook(g_ActiveSwapChain,     9,  &Hook_ScGetBuffer);
    g_Vtbl_ScSetFullscreen.Hook(g_ActiveSwapChain, 10, &Hook_ScSetFullscreenState);
    g_Vtbl_ScGetFullscreen.Hook(g_ActiveSwapChain, 11, &Hook_ScGetFullscreenState);
    g_Vtbl_ScGetDesc.Hook(g_ActiveSwapChain,       12, &Hook_ScGetDesc);
    g_Vtbl_ScResizeBuffers.Hook(g_ActiveSwapChain, 13, &Hook_ScResizeBuffers);
    g_Vtbl_ScResizeTarget.Hook(g_ActiveSwapChain,  14, &Hook_ScResizeTarget);

    TryInstallFrostbiteHooks();
    RebuildRenderBuffers(g_ActiveSwapChain);
    RefreshTemporalJitterFlag();
    return S_OK;
}

static void HookFactoryInterfaces(void* pFactoryObj) {
    if (!pFactoryObj || g_BypassProcess || !g_Cfg.enabled) return;
    IUnknown* unk = (IUnknown*)pFactoryObj;
    const bool hookAdapterModes = g_Cfg.exposeVirtualResolutions || g_Cfg.hideOutputlessAdapters || g_Cfg.sanitizeModeList;

    IDXGIFactory* fac = nullptr;
    if (SUCCEEDED(unk->QueryInterface(__uuidof(IDXGIFactory), (void**)&fac)) && fac) {
        if (hookAdapterModes) {
            g_Vtbl_FactoryEnumAdapters.Hook(fac, 7, &Hook_FactoryEnumAdapters);
        }
        g_Vtbl_FactoryCreateSwapChain.Hook(fac, 10, &Hook_FactoryCreateSwapChain);
        fac->Release();
    }
    if (hookAdapterModes) {
        IDXGIFactory1* fac1 = nullptr;
        if (SUCCEEDED(unk->QueryInterface(__uuidof(IDXGIFactory1), (void**)&fac1)) && fac1) {
            g_Vtbl_FactoryEnumAdapters1.Hook(fac1, 12, &Hook_FactoryEnumAdapters1);
            fac1->Release();
        }
    }
}

// ============================================================================
// System DXGI Loader & Export Forwarding
// ============================================================================
typedef HRESULT (WINAPI *PFN_SetAppCompatStringPointer)(SIZE_T, const char*);
static SRWLOCK g_AppCompatLock = SRWLOCK_INIT;
static SIZE_T g_PendingAppCompatLen = 0;
static const char* g_PendingAppCompatPtr = nullptr;
static bool g_HasPendingAppCompat = false;

static bool IsReadableCommittedSpan(const void* ptr, SIZE_T len) {
    if (!ptr) return false;
    const uintptr_t start = (uintptr_t)ptr;
    const uintptr_t end = (len > 1) ? (start + len - 1) : start;
    if (end < start) return false;
    uintptr_t cur = start;
    while (cur <= end) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (VirtualQuery((LPCVOID)cur, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        uintptr_t regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (regionEnd <= cur) return false;
        cur = regionEnd;
    }
    return true;
}

static BOOL CALLBACK InitRealDxgiProcsCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t dxgiPath[MAX_PATH];
    UINT len = GetSystemDirectoryW(dxgiPath, MAX_PATH - 12);
    if (len > 0 && len < MAX_PATH - 12) {
        if (dxgiPath[len - 1] != L'\\') {
            dxgiPath[len++] = L'\\';
        }
        const wchar_t kName[] = L"dxgi.dll";
        for (UINT i = 0; i <= 8; ++i) {
            dxgiPath[len + i] = kName[i];
        }
        g_RealDxgi = LoadLibraryW(dxgiPath);
        if (g_RealDxgi) {
            AcquireSRWLockExclusive(&g_AppCompatLock);
            for (int i = 0; i < 19; ++i) {
                InterlockedExchangePointer((PVOID volatile*)&g_RealDxgiProcs[i], (PVOID)GetProcAddress(g_RealDxgi, kDxgiExportNames[i]));
            }
            const bool replayPending = g_HasPendingAppCompat;
            const SIZE_T replayLen = g_PendingAppCompatLen;
            const char* replayPtr = g_PendingAppCompatPtr;
            g_HasPendingAppCompat = false;
            g_PendingAppCompatLen = 0;
            g_PendingAppCompatPtr = nullptr;
            PFN_SetAppCompatStringPointer fnCompat = (PFN_SetAppCompatStringPointer)g_RealDxgiProcs[7];
            ReleaseSRWLockExclusive(&g_AppCompatLock);

            // Note: Windows dxgi!SetAppCompatStringPointer stores the caller's persistent buffer pointer directly
            // (mov [g_AppCompatSize], rcx; mov [g_pAppCompatStr], rdx), so never pass a temporary stack copy;
            // verify the caller's buffer remains committed before replaying.
            if (replayPending && fnCompat) {
                if (replayPtr == nullptr) {
                    fnCompat(0, nullptr);
                } else if (IsReadableCommittedSpan(replayPtr, (replayLen > 0) ? replayLen : 1)) {
                    fnCompat(replayLen, replayPtr);
                }
            }
            return TRUE;
        }
    }
    return FALSE;
}

extern "C" void __stdcall EnsureRealDxgi() {
    InitOnceExecuteOnce(&g_RealDxgiOnce, InitRealDxgiProcsCallback, nullptr, nullptr);
}

static BOOL CALLBACK InitModSuiteCallback(PINIT_ONCE, PVOID, PVOID*) {
    EnsureRealDxgi();
    QueryPerformanceFrequency(&g_QpcFreq);
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        g_RtlDllShutdownInProgress = (PFN_RtlDllShutdownInProgress)GetProcAddress(hNtdll, "RtlDllShutdownInProgress");
    }

    g_BypassProcess = ShouldBypassCurrentProcess();
    if (!g_BypassProcess) {
        // Pin dxgi.dll in process so trampolines in bf3.exe / vu-core.dll / user32.dll can never dangle
        HMODULE pinnedSelf = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               (LPCWSTR)&InitModSuiteCallback, &pinnedSelf) && pinnedSelf) {
            g_SelfModule = pinnedSelf;
        }
        if (InterlockedCompareExchange(&g_CrtInitialized, 0, 0) != 0) {
            LoadConfigIni();
            WriteLog("[INIT] === Session BF3 v3.1 Native DX12 DLSS 4 DLAA + Pre-HUD Suite (enabled=%d, aa=%d, preset=%d, cas=%.2f, hideHeadless=%d, sanitizeModes=%d) ===",
                     g_Cfg.enabled ? 1 : 0, g_Cfg.aaMode, g_Cfg.dlssPreset, g_Cfg.casSharpness,
                     g_Cfg.hideOutputlessAdapters ? 1 : 0, g_Cfg.sanitizeModeList ? 1 : 0);
        }
    }
    return TRUE;
}

static void EnsureModInitialized() {
    EnsureRealDxgi();
    if (InterlockedCompareExchange(&g_CrtInitialized, 0, 0) != 0) {
        InitOnceExecuteOnce(&g_ModInitOnce, InitModSuiteCallback, nullptr, nullptr);
    }
}

typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID, void**);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory2)(UINT, REFIID, void**);

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    EnsureModInitialized();
    PFN_CreateDXGIFactory fn = (PFN_CreateDXGIFactory)g_RealDxgiProcs[11];
    if (!fn) return E_FAIL;
    HRESULT hr = fn(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) HookFactoryInterfaces(*ppFactory);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    EnsureModInitialized();
    PFN_CreateDXGIFactory fn = (PFN_CreateDXGIFactory)g_RealDxgiProcs[9];
    if (!fn) return E_FAIL;
    HRESULT hr = fn(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) HookFactoryInterfaces(*ppFactory);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
    EnsureModInitialized();
    PFN_CreateDXGIFactory2 fn = (PFN_CreateDXGIFactory2)g_RealDxgiProcs[10];
    if (!fn) return E_FAIL;
    HRESULT hr = fn(Flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) HookFactoryInterfaces(*ppFactory);
    return hr;
}

#define DEFINE_DXGI_PASSTHROUGH(idx, name) \
    extern "C" __declspec(naked) void Proxy_##name() { \
        __asm { cmp dword ptr [g_RealDxgiProcs + idx * 4], 0 } \
        __asm { jnz short fast_jmp_##idx } \
        __asm { push ecx } \
        __asm { push edx } \
        __asm { call EnsureRealDxgi } \
        __asm { pop edx } \
        __asm { pop ecx } \
    fast_jmp_##idx: \
        __asm { jmp dword ptr [g_RealDxgiProcs + idx * 4] } \
    }

extern "C" HRESULT WINAPI Proxy_SetAppCompatStringPointer(SIZE_T Size, const char* Str) {
    PFN_SetAppCompatStringPointer fn = (PFN_SetAppCompatStringPointer)InterlockedCompareExchangePointer(
        (PVOID volatile*)&g_RealDxgiProcs[7], nullptr, nullptr);
    if (fn) {
        return fn(Size, Str);
    }

    AcquireSRWLockExclusive(&g_AppCompatLock);
    fn = (PFN_SetAppCompatStringPointer)g_RealDxgiProcs[7];
    if (fn) {
        ReleaseSRWLockExclusive(&g_AppCompatLock);
        return fn(Size, Str);
    }
    g_PendingAppCompatLen = Size;
    g_PendingAppCompatPtr = Str;
    g_HasPendingAppCompat = true;
    ReleaseSRWLockExclusive(&g_AppCompatLock);
    return S_OK;
}

DEFINE_DXGI_PASSTHROUGH(0,  ApplyCompatResolutionQuirking)
DEFINE_DXGI_PASSTHROUGH(1,  CompatString)
DEFINE_DXGI_PASSTHROUGH(2,  CompatValue)
DEFINE_DXGI_PASSTHROUGH(3,  DXGIDumpJournal)
DEFINE_DXGI_PASSTHROUGH(4,  PIXBeginCapture)
DEFINE_DXGI_PASSTHROUGH(5,  PIXEndCapture)
DEFINE_DXGI_PASSTHROUGH(6,  PIXGetCaptureState)
DEFINE_DXGI_PASSTHROUGH(8,  UpdateHMDEmulationStatus)
DEFINE_DXGI_PASSTHROUGH(12, DXGID3D10CreateDevice)
DEFINE_DXGI_PASSTHROUGH(13, DXGID3D10CreateLayeredDevice)
DEFINE_DXGI_PASSTHROUGH(14, DXGID3D10GetLayeredDeviceSize)
DEFINE_DXGI_PASSTHROUGH(15, DXGID3D10RegisterLayers)
DEFINE_DXGI_PASSTHROUGH(16, DXGIDeclareAdapterRemovalSupport)
DEFINE_DXGI_PASSTHROUGH(17, DXGIGetDebugInterface1)
DEFINE_DXGI_PASSTHROUGH(18, DXGIReportAdapterConfiguration)

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_SelfModule = hModule;
        InterlockedExchange(&g_CrtInitialized, 1);
        DisableThreadLibraryCalls(hModule);
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        // Loader-lock safe non-blocking shutdown hint (zero waits, zero COM Release calls!)
        Bf3DlaaShm* shm = g_Shm;
        if (shm) {
            InterlockedExchange((volatile LONG*)&shm->command, BF3_DLAA_CMD_SHUTDOWN);
        }
        if (g_WakeEvent) {
            SetEvent(g_WakeEvent);
        }
    }
    return TRUE;
}
