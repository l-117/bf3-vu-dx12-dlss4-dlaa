// ============================================================================
// BF3 / Venice Unleashed — Native 64-bit DirectX 12 + NVIDIA NGX DLSS 4 DLAA Engine
// Runs headless (zero window) on the exact same GPU LUID (RTX 5090), consuming
// zero-copy NT Shared Handles + Shared Hardware Fences from 32-bit vu.exe.
// ============================================================================
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <softpub.h>
#include <wintrust.h>
#include "bf3_dlaa_ipc.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "version.lib")

typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID riid, void** ppFactory);
typedef HRESULT (WINAPI *PFN_D3D12CreateDevice)(IUnknown* pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void** ppDevice);
typedef LONG    (WINAPI *PFN_WinVerifyTrust)(HWND hwnd, GUID* pgActionID, LPVOID pWVTData);

static HMODULE LoadSystem32Module(const wchar_t* dllName) {
    HMODULE h = LoadLibraryExW(dllName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (h) return h;
    wchar_t sysDir[MAX_PATH] = { 0 };
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len > 0 && len < MAX_PATH - 32) {
        wchar_t fullPath[MAX_PATH] = { 0 };
        _snwprintf_s(fullPath, _TRUNCATE, L"%s\\%s", sysDir, dllName);
        h = LoadLibraryExW(fullPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    return h;
}

typedef uint32_t NVSDK_NGX_Result;
#define NVSDK_NGX_SUCCEED(v) (((v) & 0xFFF00000u) != 0xBAD00000u)

enum NVSDK_NGX_Feature : int {
    NVSDK_NGX_Feature_SuperSampling = 1,
};

enum NVSDK_NGX_PerfQuality_Value : int {
    NVSDK_NGX_PerfQuality_Value_DLAA = 5,
};

struct NVSDK_NGX_Handle { uint32_t Id; };

// Binary-verified vtable layout of _nvngx.dll NVSDK_NGX_Parameter (x64 MSVC ABI)
struct NVSDK_NGX_Parameter_Vtbl {
    void (__fastcall *SetVoidPtr)(void* self, const char* name, void* val);
    void (__fastcall *SetD3d12Resource)(void* self, const char* name, ID3D12Resource* val);
    void (__fastcall *SetD3d11Resource)(void* self, const char* name, void* val);
    void (__fastcall *SetI)(void* self, const char* name, int val);
    void (__fastcall *SetUI)(void* self, const char* name, unsigned int val);
    void (__fastcall *SetD)(void* self, const char* name, double val);
    void (__fastcall *SetF)(void* self, const char* name, float val);
    void (__fastcall *SetULL)(void* self, const char* name, unsigned long long val);
    NVSDK_NGX_Result (__fastcall *GetVoidPtr)(const void* self, const char* name, void** out);
    NVSDK_NGX_Result (__fastcall *GetD3d12Resource)(const void* self, const char* name, ID3D12Resource** out);
    NVSDK_NGX_Result (__fastcall *GetD3d11Resource)(const void* self, const char* name, void** out);
    NVSDK_NGX_Result (__fastcall *GetI)(const void* self, const char* name, int* out);
    NVSDK_NGX_Result (__fastcall *GetUI)(const void* self, const char* name, unsigned int* out);
    NVSDK_NGX_Result (__fastcall *GetD)(const void* self, const char* name, double* out);
    NVSDK_NGX_Result (__fastcall *GetF)(const void* self, const char* name, float* out);
    NVSDK_NGX_Result (__fastcall *GetULL)(const void* self, const char* name, unsigned long long* out);
    void (__fastcall *Reset)(void* self);
};

struct NVSDK_NGX_Parameter {
    NVSDK_NGX_Parameter_Vtbl* vtbl;
};

typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_Init_ProjectID)(
    const char* InProjectId, int InEngineType, const char* InEngineVersion,
    const wchar_t* InApplicationDataPath, ID3D12Device* InDevice, uint32_t InSDKVersion, const void* InFeatureInfo);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_Init)(
    unsigned long long InAppId, const wchar_t* InAppDataPath, ID3D12Device* InDevice, uint32_t InSDKVersion);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_Shutdown1)(ID3D12Device* InDevice);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_GetCapabilityParameters)(NVSDK_NGX_Parameter** OutParams);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_AllocateParameters)(NVSDK_NGX_Parameter** OutParams);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_DestroyParameters)(NVSDK_NGX_Parameter* InParams);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_CreateFeature)(
    ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParams, NVSDK_NGX_Handle** OutHandle);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_EvaluateFeature)(
    ID3D12GraphicsCommandList* InCmdList, const NVSDK_NGX_Handle* InHandle, const NVSDK_NGX_Parameter* InParams, void* InCallback);
typedef NVSDK_NGX_Result (__fastcall *PFN_NVSDK_NGX_D3D12_ReleaseFeature)(NVSDK_NGX_Handle* InHandle);

static constexpr uint32_t kNumCmdAllocators = 3u;
static wchar_t g_ExeDir[MAX_PATH] = { 0 };
static wchar_t g_LogPath[MAX_PATH] = { 0 };
static Bf3DlaaShm* g_CrashShm = nullptr;
static ID3D12Fence* volatile g_CrashFenceOut = nullptr;

template <typename T>
static void SafeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

static void InitLogFileRollover() {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    bool truncate = false;
    if (GetFileAttributesExW(g_LogPath, GetFileExInfoStandard, &fad)) {
        uint64_t sz = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (sz > (2ULL * 1024ULL * 1024ULL)) truncate = true;
    }
    if (truncate) {
        FILE* fp = nullptr;
        if (_wfopen_s(&fp, g_LogPath, L"w") == 0 && fp) fclose(fp);
    }
}

static void WorkerLog(const char* fmt, ...) {
    if (!g_LogPath[0]) return;
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, g_LogPath, L"a") != 0 || !fp) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(fp, "[%02d:%02d:%02d.%03d][W:%lu] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
    va_list args;
    va_start(args, fmt);
    vfprintf(fp, fmt, args);
    va_end(args);
    fprintf(fp, "\n");
    fclose(fp);
}

static LONG WINAPI WorkerCrashFilter(EXCEPTION_POINTERS* ep) {
    DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
    if (g_CrashShm) {
        InterlockedExchange((volatile LONG*)&g_CrashShm->workerState, BF3_DLAA_STATE_ERROR);
    }
    ID3D12Fence* fOut = g_CrashFenceOut;
    if (fOut) {
        fOut->Signal(UINT64_MAX / 2ULL);
    }
    WorkerLog("[CRASH] Unhandled exception 0x%08lX; signaled fenceOut and marked ERROR", code);
    return EXCEPTION_EXECUTE_HANDLER;
}

static HMODULE LoadNgxDriverCore() {
    wchar_t ngxDir[MAX_PATH] = { 0 };
    DWORD cb = sizeof(ngxDir);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
                     L"NGXPath", RRF_RT_REG_SZ, nullptr, ngxDir, &cb) == ERROR_SUCCESS && ngxDir[0]) {
        wchar_t fullPath[MAX_PATH] = { 0 };
        _snwprintf_s(fullPath, _TRUNCATE, L"%s\\_nvngx.dll", ngxDir);
        HMODULE h = LoadLibraryExW(fullPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) return h;
        _snwprintf_s(fullPath, _TRUNCATE, L"%s\\nvngx.dll", ngxDir);
        h = LoadLibraryExW(fullPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) return h;
    }
    HMODULE h = LoadLibraryW(L"_nvngx.dll");
    return h ? h : LoadLibraryW(L"nvngx.dll");
}

static HANDLE DupHandleFrom32BitParent(HANDLE hParent, uint32_t h32) {
    if (!h32) return nullptr;
    HANDLE hOut = nullptr;
    if (!DuplicateHandle(hParent, (HANDLE)(uintptr_t)h32, GetCurrentProcess(), &hOut, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        WorkerLog("[ERR] DuplicateHandle(0x%08X) failed winerr=%lu", h32, GetLastError());
        return nullptr;
    }
    return hOut;
}

// ============================================================================
// Genuine NVIDIA NVML (System32\nvml.dll) Hardware Telemetry & Official DLSS PE Version
// ============================================================================
struct NvmlUtilization {
    unsigned int gpu;
    unsigned int memory;
};

struct NvmlPciInfo {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

typedef int (*PFN_nvmlInit_v2)(void);
typedef int (*PFN_nvmlShutdown)(void);
typedef int (*PFN_nvmlDeviceGetCount_v2)(unsigned int*);
typedef int (*PFN_nvmlDeviceGetHandleByIndex_v2)(unsigned int, void**);
typedef int (*PFN_nvmlDeviceGetPciInfo_v3)(void*, NvmlPciInfo*);
typedef int (*PFN_nvmlDeviceGetUtilizationRates)(void*, NvmlUtilization*);
typedef int (*PFN_nvmlDeviceGetTemperature)(void*, int, unsigned int*);
typedef int (*PFN_nvmlDeviceGetPowerUsage)(void*, unsigned int*);
typedef int (*PFN_nvmlDeviceGetClockInfo)(void*, int, unsigned int*);

struct NvmlTelemetryContext {
    HMODULE                           hNvml        = nullptr;
    PFN_nvmlInit_v2                   fnInit       = nullptr;
    PFN_nvmlShutdown                  fnShutdown   = nullptr;
    PFN_nvmlDeviceGetCount_v2         fnGetCount   = nullptr;
    PFN_nvmlDeviceGetHandleByIndex_v2 fnGetByIdx   = nullptr;
    PFN_nvmlDeviceGetPciInfo_v3       fnGetPci     = nullptr;
    PFN_nvmlDeviceGetUtilizationRates fnGetUtil    = nullptr;
    PFN_nvmlDeviceGetTemperature      fnGetTemp    = nullptr;
    PFN_nvmlDeviceGetPowerUsage       fnGetPower   = nullptr;
    PFN_nvmlDeviceGetClockInfo        fnGetClock   = nullptr;
    void*                             nvmlDev      = nullptr;
    Bf3DlaaShm*                       shm          = nullptr;
    DXGI_ADAPTER_DESC1                savedAdDesc  = {};
    HANDLE                            hStopEvt     = nullptr;
    HANDLE                            hWakeEvt     = nullptr;
    HANDLE                            hThread      = nullptr;
    SRWLOCK                           ctrlLock     = SRWLOCK_INIT;
    bool                              configured   = false;
    bool                              permDisabled = false;
    bool                              waitReenable = false;
    bool                              nvmlInited   = false;
    int                               prevEnabled  = 0;

    void ClearPublishedMetrics() {
        if (!shm) return;
        InterlockedExchange((volatile LONG*)&shm->nvTelemetryValid, 0);
        InterlockedExchange((volatile LONG*)&shm->nvGpuUtilPct, 0);
        InterlockedExchange((volatile LONG*)&shm->nvGpuPowerW, 0);
        InterlockedExchange((volatile LONG*)&shm->nvGpuTempC, 0);
        InterlockedExchange((volatile LONG*)&shm->nvGpuClockMHz, 0);
    }

    bool InitNvmlOnWorkerThread() {
        if (nvmlDev) return true;
        if (permDisabled || waitReenable) return false;

        const DXGI_ADAPTER_DESC1& adDesc = savedAdDesc;
        if (!hNvml) {
            hNvml = LoadSystem32Module(L"nvml.dll");
            if (!hNvml) {
                permDisabled = true;
                WorkerLog("[WARN] System32\\nvml.dll unavailable; GPU power/temp telemetry disabled");
                return false;
            }
        }

        fnInit     = (PFN_nvmlInit_v2)GetProcAddress(hNvml, "nvmlInit_v2");
        fnShutdown = (PFN_nvmlShutdown)GetProcAddress(hNvml, "nvmlShutdown");
        fnGetCount = (PFN_nvmlDeviceGetCount_v2)GetProcAddress(hNvml, "nvmlDeviceGetCount_v2");
        fnGetByIdx = (PFN_nvmlDeviceGetHandleByIndex_v2)GetProcAddress(hNvml, "nvmlDeviceGetHandleByIndex_v2");
        fnGetPci   = (PFN_nvmlDeviceGetPciInfo_v3)GetProcAddress(hNvml, "nvmlDeviceGetPciInfo_v3");
        if (!fnGetPci) fnGetPci = (PFN_nvmlDeviceGetPciInfo_v3)GetProcAddress(hNvml, "nvmlDeviceGetPciInfo_v2");
        fnGetUtil  = (PFN_nvmlDeviceGetUtilizationRates)GetProcAddress(hNvml, "nvmlDeviceGetUtilizationRates");
        fnGetTemp  = (PFN_nvmlDeviceGetTemperature)GetProcAddress(hNvml, "nvmlDeviceGetTemperature");
        fnGetPower = (PFN_nvmlDeviceGetPowerUsage)GetProcAddress(hNvml, "nvmlDeviceGetPowerUsage");
        fnGetClock = (PFN_nvmlDeviceGetClockInfo)GetProcAddress(hNvml, "nvmlDeviceGetClockInfo");

        if (!fnInit || !fnShutdown || !fnGetCount || !fnGetByIdx || !fnGetPci) {
            permDisabled = true;
            return false;
        }
        if (!nvmlInited) {
            if (fnInit() != 0) {
                waitReenable = true;
                return false;
            }
            nvmlInited = true;
        }

        unsigned int devCount = 0;
        if (fnGetCount(&devCount) != 0 || devCount == 0) {
            waitReenable = true;
            return false;
        }

        const unsigned int wantPciId = ((unsigned int)adDesc.DeviceId << 16) | ((unsigned int)adDesc.VendorId & 0xFFFFu);
        void* exactSubsysCand = nullptr;
        unsigned int exactSubsysCount = 0;
        void* devOnlyCand = nullptr;
        unsigned int devOnlyCount = 0;

        for (unsigned int i = 0; i < devCount; ++i) {
            void* cand = nullptr;
            if (fnGetByIdx(i, &cand) != 0 || !cand) continue;
            NvmlPciInfo pci = {};
            if (fnGetPci(cand, &pci) == 0 && pci.pciDeviceId == wantPciId) {
                devOnlyCand = cand;
                ++devOnlyCount;
                if (pci.pciSubSystemId == adDesc.SubSysId) {
                    exactSubsysCand = cand;
                    ++exactSubsysCount;
                }
            }
        }

        if (exactSubsysCount == 1) {
            nvmlDev = exactSubsysCand;
        } else if (exactSubsysCount == 0 && devOnlyCount == 1) {
            nvmlDev = devOnlyCand;
        } else {
            permDisabled = true;
            ClearPublishedMetrics();
            WorkerLog("[WARN] NVML device mapping ambiguous or unmatched (targetPci=0x%08X, subsys=0x%08X, exact=%u, devMatches=%u); omitting GPU telemetry",
                      wantPciId, adDesc.SubSysId, exactSubsysCount, devOnlyCount);
            return false;
        }

        WorkerLog("[OK] Linked genuine NVIDIA NVML hardware telemetry (targetPci=0x%08X, subsys=0x%08X)",
                  wantPciId, adDesc.SubSysId);
        return true;
    }

    void SampleOnce() {
        if (!shm) return;
        if (InterlockedCompareExchange((volatile LONG*)&shm->nvTelemetryEnable, 0, 0) == 0) {
            ClearPublishedMetrics();
            return;
        }
        if (!nvmlDev && !InitNvmlOnWorkerThread()) {
            ClearPublishedMetrics();
            return;
        }
        NvmlUtilization u = {};
        unsigned int tempC = 0, powerMw = 0, clockMhz = 0;
        bool okUtil = (fnGetUtil && fnGetUtil(nvmlDev, &u) == 0);
        bool okTemp = (fnGetTemp && fnGetTemp(nvmlDev, 0, &tempC) == 0);
        bool okPwr  = (fnGetPower && fnGetPower(nvmlDev, &powerMw) == 0);
        bool okClk  = (fnGetClock && fnGetClock(nvmlDev, 0, &clockMhz) == 0);
        if (okUtil) InterlockedExchange((volatile LONG*)&shm->nvGpuUtilPct, (LONG)u.gpu);
        if (okPwr)  InterlockedExchange((volatile LONG*)&shm->nvGpuPowerW,  (LONG)((powerMw + 500u) / 1000u));
        if (okTemp) InterlockedExchange((volatile LONG*)&shm->nvGpuTempC,   (LONG)tempC);
        if (okClk)  InterlockedExchange((volatile LONG*)&shm->nvGpuClockMHz,(LONG)clockMhz);
        InterlockedExchange((volatile LONG*)&shm->nvTelemetryValid, (okUtil || okPwr || okTemp) ? 1 : 0);
    }

    static DWORD WINAPI ThreadProc(LPVOID param) {
        NvmlTelemetryContext* ctx = (NvmlTelemetryContext*)param;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        HANDLE waits[2] = { ctx->hStopEvt, ctx->hWakeEvt };
        while (true) {
            if (WaitForSingleObject(ctx->hStopEvt, 0) == WAIT_OBJECT_0) break;
            bool enabled = ctx->shm &&
                           InterlockedCompareExchange((volatile LONG*)&ctx->shm->nvTelemetryEnable, 0, 0) != 0;
            if (enabled) {
                ctx->SampleOnce();
                DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1000);
                if (wr == WAIT_OBJECT_0) break;
            } else {
                ctx->ClearPublishedMetrics();
                DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0) break;
            }
        }
        return 0;
    }

    void Configure(const DXGI_ADAPTER_DESC1& adDesc, Bf3DlaaShm* targetShm) {
        savedAdDesc = adDesc;
        shm = targetShm;
        configured = (adDesc.VendorId == 0x10DE && targetShm != nullptr);
        if (!configured) return;
        hStopEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hWakeEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        int en = (InterlockedCompareExchange((volatile LONG*)&targetShm->nvTelemetryEnable, 0, 0) != 0) ? 1 : 0;
        prevEnabled = en;
        if (en != 0) {
            EnsureThreadSpawnedAsync();
        }
    }

    void EnsureThreadSpawnedAsync() {
        if (!configured || permDisabled || !shm || !hStopEvt || !hWakeEvt) return;
        AcquireSRWLockExclusive(&ctrlLock);
        if (!hThread) {
            hThread = CreateThread(nullptr, 0, &NvmlTelemetryContext::ThreadProc, this, 0, nullptr);
        }
        if (hThread) {
            SetEvent(hWakeEvt);
        }
        ReleaseSRWLockExclusive(&ctrlLock);
    }

    void SyncEnableEdge(bool enabledNow) {
        if (!shm) return;
        int cur = enabledNow ? 1 : 0;
        if (cur == prevEnabled) return;
        prevEnabled = cur;
        if (cur != 0) {
            waitReenable = false;
            EnsureThreadSpawnedAsync();
        } else {
            waitReenable = false;
            ClearPublishedMetrics();
            if (hWakeEvt) SetEvent(hWakeEvt);
        }
    }

    bool Stop() {
        if (hStopEvt) SetEvent(hStopEvt);
        if (hWakeEvt) SetEvent(hWakeEvt);
        if (hThread) {
            DWORD wr = WaitForSingleObject(hThread, 1200);
            if (wr != WAIT_OBJECT_0) {
                WorkerLog("[WARN] NVML telemetry thread did not exit within 1200ms (wr=%lu); keeping nvml.dll/shm mapped until exit", wr);
                return false;
            }
            CloseHandle(hThread);
            hThread = nullptr;
        }
        if (hWakeEvt) {
            CloseHandle(hWakeEvt);
            hWakeEvt = nullptr;
        }
        if (hStopEvt) {
            CloseHandle(hStopEvt);
            hStopEvt = nullptr;
        }
        if (nvmlInited && fnShutdown) {
            fnShutdown();
            nvmlInited = false;
        }
        if (hNvml) {
            FreeLibrary(hNvml);
            hNvml = nullptr;
        }
        shm = nullptr;
        nvmlDev = nullptr;
        return true;
    }
};

static NvmlTelemetryContext g_NvmlCtx;

static bool VerifyFileAuthenticodeCacheOnly(const wchar_t* filePath, LONG* outStatus) {
    if (outStatus) *outStatus = ERROR_MOD_NOT_FOUND;
    HMODULE hWinTrust = LoadSystem32Module(L"wintrust.dll");
    if (!hWinTrust) return false;
    PFN_WinVerifyTrust fnVerify = (PFN_WinVerifyTrust)GetProcAddress(hWinTrust, "WinVerifyTrust");
    if (!fnVerify) return false;

    WINTRUST_FILE_INFO fi = {};
    fi.cbStruct = sizeof(fi);
    fi.pcwszFilePath = filePath;

    WINTRUST_DATA wd = {};
    wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID actionId = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG status = fnVerify(NULL, &actionId, &wd);
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    fnVerify(NULL, &actionId, &wd);
    if (outStatus) *outStatus = status;
    return status == ERROR_SUCCESS;
}

static void PopulateOfficialDlssDllVersion(Bf3DlaaShm* shm) {
    if (!shm) return;
    wchar_t dlssPath[MAX_PATH] = { 0 };
    _snwprintf_s(dlssPath, _TRUNCATE, L"%snvngx_dlss.dll", g_ExeDir);
    DWORD dummy = 0;
    DWORD verSz = GetFileVersionInfoSizeW(dlssPath, &dummy);
    if (verSz == 0 || verSz > 65536) return;
    BYTE* verBuf = (BYTE*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, verSz);
    if (!verBuf) return;
    if (GetFileVersionInfoW(dlssPath, 0, verSz, verBuf)) {
        VS_FIXEDFILEINFO* ffi = nullptr;
        UINT ffiLen = 0;
        if (VerQueryValueW(verBuf, L"\\", (LPVOID*)&ffi, &ffiLen) && ffi && ffiLen >= sizeof(VS_FIXEDFILEINFO)) {
            shm->dlssVerMajor = HIWORD(ffi->dwFileVersionMS);
            shm->dlssVerMinor = LOWORD(ffi->dwFileVersionMS);
            shm->dlssVerBuild = HIWORD(ffi->dwFileVersionLS);
            LONG trustStatus = 0;
            if (VerifyFileAuthenticodeCacheOnly(dlssPath, &trustStatus)) {
                WorkerLog("[OK] Verified Authenticode-signed NVIDIA nvngx_dlss.dll v%u.%u.%u.%u",
                          shm->dlssVerMajor, shm->dlssVerMinor, shm->dlssVerBuild, (unsigned)LOWORD(ffi->dwFileVersionLS));
            } else {
                WorkerLog("[WARN] Detected nvngx_dlss.dll v%u.%u.%u.%u (Authenticode check status=0x%08lX)",
                          shm->dlssVerMajor, shm->dlssVerMinor, shm->dlssVerBuild, (unsigned long)trustStatus);
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, verBuf);
}

struct WorkerSession {
    ID3D12Device*              dev                            = nullptr;
    ID3D12CommandQueue*        queue                          = nullptr;
    ID3D12CommandAllocator*    allocs[kNumCmdAllocators]      = {};
    uint64_t                   allocFenceVals[kNumCmdAllocators] = {};
    uint32_t                   allocCursor                    = 0;
    ID3D12GraphicsCommandList* cmd                            = nullptr;
    ID3D12Fence*               localFence                     = nullptr;
    HANDLE                     localEvt                       = nullptr;
    uint64_t                   localVal                       = 0;
    ID3D12QueryHeap*           tsHeap                         = nullptr;
    ID3D12Resource*            tsReadback                     = nullptr;
    uint64_t                   tsPendingFenceVal              = 0;
    uint64_t                   gpuFreq                        = 0;

    ID3D12Resource*            texColor     = nullptr;
    ID3D12Resource*            texDepth     = nullptr;
    ID3D12Resource*            texMVecs     = nullptr;
    ID3D12Resource*            texOutShared = nullptr;
    ID3D12Resource*            texOutUav    = nullptr;
    bool                       sharedHasUav = false;
    ID3D12Fence*               fenceIn      = nullptr;
    ID3D12Fence*               fenceOut     = nullptr;
    uint32_t                   boundW       = 0;
    uint32_t                   boundH       = 0;
    uint32_t                   boundFlags   = 0;

    PFN_NVSDK_NGX_D3D12_Init_ProjectID          fnInitProj = nullptr;
    PFN_NVSDK_NGX_D3D12_Init                    fnInit     = nullptr;
    PFN_NVSDK_NGX_D3D12_Shutdown1               fnShutdown = nullptr;
    PFN_NVSDK_NGX_D3D12_GetCapabilityParameters fnGetCap   = nullptr;
    PFN_NVSDK_NGX_D3D12_AllocateParameters      fnAllocP   = nullptr;
    PFN_NVSDK_NGX_D3D12_DestroyParameters       fnDestroyP = nullptr;
    PFN_NVSDK_NGX_D3D12_CreateFeature           fnCreateF  = nullptr;
    PFN_NVSDK_NGX_D3D12_EvaluateFeature         fnEvalF    = nullptr;
    PFN_NVSDK_NGX_D3D12_ReleaseFeature          fnRelF     = nullptr;

    NVSDK_NGX_Parameter*       caps         = nullptr;
    NVSDK_NGX_Parameter*       params       = nullptr;
    NVSDK_NGX_Handle*          dlssHandle   = nullptr;

    bool WaitLocalFence(uint64_t targetVal, DWORD timeoutMs, HANDLE hParent) {
        if (!dev || !localFence || !localEvt) return false;
        if (targetVal == 0 || localFence->GetCompletedValue() >= targetVal) {
            return SUCCEEDED(dev->GetDeviceRemovedReason());
        }
        if (FAILED(dev->GetDeviceRemovedReason())) return false;
        if (FAILED(localFence->SetEventOnCompletion(targetVal, localEvt))) return false;
        if (hParent) {
            HANDLE wh[2] = { localEvt, hParent };
            DWORD wr = WaitForMultipleObjects(2, wh, FALSE, timeoutMs);
            if (wr != WAIT_OBJECT_0) return localFence->GetCompletedValue() >= targetVal;
        } else {
            WaitForSingleObject(localEvt, timeoutMs);
        }
        return localFence->GetCompletedValue() >= targetVal && SUCCEEDED(dev->GetDeviceRemovedReason());
    }

    bool WaitGpuIdle(HANDLE hParent, DWORD timeoutMs = 5000) {
        if (!queue || !localFence || !localEvt) return false;
        ++localVal;
        if (FAILED(queue->Signal(localFence, localVal))) return false;
        return WaitLocalFence(localVal, timeoutMs, hParent);
    }

    bool SignalFenceOutOrdered(uint64_t targetVal, HANDLE hParent) {
        if (!fenceOut) {
            return false;
        }
        if (queue && SUCCEEDED(queue->Signal(fenceOut, targetVal))) {
            return true;
        }
        const bool idleOk = WaitGpuIdle(hParent, 5000);
        const bool devRemoved = !dev || FAILED(dev->GetDeviceRemovedReason());
        if (!idleOk && !devRemoved) {
            WorkerLog("[ERR] GPU drain timed out in SignalFenceOutOrdered(target=%llu); refusing unsafe CPU fence signal",
                      (unsigned long long)targetVal);
            return false;
        }
        if (fenceOut->GetCompletedValue() < targetVal) {
            HRESULT hrSig = fenceOut->Signal(targetVal);
            if (FAILED(hrSig) || fenceOut->GetCompletedValue() < targetVal) {
                WorkerLog("[ERR] CPU fenceOut->Signal(%llu) failed: hr=0x%08X completed=%llu",
                          (unsigned long long)targetVal, (unsigned)hrSig,
                          (unsigned long long)fenceOut->GetCompletedValue());
                return false;
            }
        }
        return idleOk;
    }

    bool ReleaseBoundResources(HANDLE hParent, bool unblockOldFenceOut) {
        const bool hasBoundGpuObjects = (dlssHandle != nullptr) || (texColor != nullptr) ||
                                        (texDepth != nullptr) || (texMVecs != nullptr) ||
                                        (texOutShared != nullptr) || (texOutUav != nullptr);
        if (hasBoundGpuObjects) {
            const bool idleOk = WaitGpuIdle(hParent, 5000);
            const bool devRemoved = !dev || FAILED(dev->GetDeviceRemovedReason());
            if (!idleOk && !devRemoved) {
                WorkerLog("[ERR] WaitGpuIdle timed out while GPU resources remain in-flight; aborting unsafe release");
                g_CrashFenceOut = nullptr;
                return false;
            }
            if (unblockOldFenceOut && fenceOut && (idleOk || devRemoved)) {
                fenceOut->Signal(UINT64_MAX / 2ULL);
            }
        } else if (unblockOldFenceOut && fenceOut) {
            fenceOut->Signal(UINT64_MAX / 2ULL);
        }
        g_CrashFenceOut = nullptr;
        if (dlssHandle && fnRelF) {
            fnRelF(dlssHandle);
            dlssHandle = nullptr;
        }
        if (texOutUav && texOutUav != texOutShared) {
            SafeRelease(texOutUav);
        } else {
            texOutUav = nullptr;
        }
        SafeRelease(texColor);
        SafeRelease(texDepth);
        SafeRelease(texMVecs);
        SafeRelease(texOutShared);
        SafeRelease(fenceIn);
        SafeRelease(fenceOut);
        sharedHasUav = false;
        boundW = 0;
        boundH = 0;
        boundFlags = 0;
        tsPendingFenceVal = 0;
        return true;
    }

    bool BindAndCreateDlss(HANDLE hParent, Bf3DlaaShm* shm) {
        if (!ReleaseBoundResources(hParent, true)) {
            return false;
        }

        const uint32_t w = shm->width;
        const uint32_t h = shm->height;
        const uint32_t preset = (shm->dlssPreset <= 15u) ? shm->dlssPreset : 11u;
        const uint32_t cFlags = shm->createFlags;

        if (w < 320 || h < 240 || w > 16384 || h > 16384) {
            WorkerLog("[ERR] Invalid target resolution %ux%u", w, h);
            return false;
        }

        uint32_t slot = allocCursor % kNumCmdAllocators;
        if (!WaitLocalFence(allocFenceVals[slot], 5000, hParent)) {
            WorkerLog("[ERR] GPU allocator fence failed before BindAndCreateDlss");
            return false;
        }

        HANDLE hCol  = DupHandleFrom32BitParent(hParent, shm->hTexColor32);
        HANDLE hDep  = DupHandleFrom32BitParent(hParent, shm->hTexDepth32);
        HANDLE hMv   = DupHandleFrom32BitParent(hParent, shm->hTexMVecs32);
        HANDLE hOut  = DupHandleFrom32BitParent(hParent, shm->hTexOut32);
        HANDLE hFIn  = DupHandleFrom32BitParent(hParent, shm->hFenceIn32);
        HANDLE hFOut = DupHandleFrom32BitParent(hParent, shm->hFenceOut32);

        HRESULT hr1 = hCol  ? dev->OpenSharedHandle(hCol,  IID_PPV_ARGS(&texColor))     : E_HANDLE;
        HRESULT hr2 = hDep  ? dev->OpenSharedHandle(hDep,  IID_PPV_ARGS(&texDepth))     : E_HANDLE;
        HRESULT hr3 = hMv   ? dev->OpenSharedHandle(hMv,   IID_PPV_ARGS(&texMVecs))     : E_HANDLE;
        HRESULT hr4 = hOut  ? dev->OpenSharedHandle(hOut,  IID_PPV_ARGS(&texOutShared)) : E_HANDLE;
        HRESULT hr5 = hFIn  ? dev->OpenSharedHandle(hFIn,  IID_PPV_ARGS(&fenceIn))      : E_HANDLE;
        HRESULT hr6 = hFOut ? dev->OpenSharedHandle(hFOut, IID_PPV_ARGS(&fenceOut))     : E_HANDLE;

        if (hCol)  CloseHandle(hCol);
        if (hDep)  CloseHandle(hDep);
        if (hMv)   CloseHandle(hMv);
        if (hOut)  CloseHandle(hOut);
        if (hFIn)  CloseHandle(hFIn);
        if (hFOut) CloseHandle(hFOut);

        if (FAILED(hr1) || FAILED(hr2) || FAILED(hr3) || FAILED(hr4) || FAILED(hr5) || FAILED(hr6)) {
            WorkerLog("[ERR] OpenSharedHandle failed: %08X %08X %08X %08X %08X %08X",
                      (unsigned)hr1, (unsigned)hr2, (unsigned)hr3, (unsigned)hr4, (unsigned)hr5, (unsigned)hr6);
            ReleaseBoundResources(hParent, false);
            return false;
        }

        g_CrashFenceOut = fenceOut;

        D3D12_RESOURCE_DESC outDesc = texOutShared->GetDesc();
        sharedHasUav = (outDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
        if (sharedHasUav) {
            texOutUav = texOutShared;
        } else {
            D3D12_HEAP_PROPERTIES hp = {};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC uavRd = outDesc;
            uavRd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &uavRd,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&texOutUav)))) {
                WorkerLog("[ERR] Failed to allocate fallback UAV texture");
                ReleaseBoundResources(hParent, true);
                return false;
            }
        }

        params->vtbl->Reset(params);
        if (preset > 0) {
            params->vtbl->SetUI(params, "DLSS.Hint.Render.Preset.DLAA", preset);
        }
        params->vtbl->SetUI(params, "Width", w);
        params->vtbl->SetUI(params, "Height", h);
        params->vtbl->SetUI(params, "OutWidth", w);
        params->vtbl->SetUI(params, "OutHeight", h);
        params->vtbl->SetI(params, "PerfQualityValue", NVSDK_NGX_PerfQuality_Value_DLAA);
        params->vtbl->SetI(params, "DLSS.Feature.Create.Flags", (int)cFlags);
        params->vtbl->SetUI(params, "CreationNodeMask", 1u);
        params->vtbl->SetUI(params, "VisibilityNodeMask", 1u);

        if (FAILED(allocs[slot]->Reset()) || FAILED(cmd->Reset(allocs[slot], nullptr))) {
            WorkerLog("[ERR] Failed to reset D3D12 command list for CreateFeature");
            ReleaseBoundResources(hParent, true);
            return false;
        }
        NVSDK_NGX_Result rCr = fnCreateF(cmd, NVSDK_NGX_Feature_SuperSampling, params, &dlssHandle);
        HRESULT hrCl = cmd->Close();
        HRESULT hrInitSig = E_FAIL;
        bool initGpuDone = false;
        if (SUCCEEDED(hrCl)) {
            ID3D12CommandList* initLists[] = { cmd };
            queue->ExecuteCommandLists(1, initLists);
            ++localVal;
            hrInitSig = queue->Signal(localFence, localVal);
            if (SUCCEEDED(hrInitSig)) {
                allocFenceVals[slot] = localVal;
                ++allocCursor;
                initGpuDone = WaitLocalFence(localVal, 5000, hParent);
            }
        }

        if (FAILED(hrCl) || !NVSDK_NGX_SUCCEED(rCr) || !dlssHandle || FAILED(hrInitSig) || !initGpuDone) {
            WorkerLog("[ERR] NVSDK_NGX_D3D12_CreateFeature(DLAA %ux%u, preset=%u, flags=0x%X) failed res=0x%08X hrCl=0x%08X hrSig=0x%08X gpuDone=%d",
                      w, h, preset, cFlags, rCr, (unsigned)hrCl, (unsigned)hrInitSig, initGpuDone ? 1 : 0);
            const bool devRemoved = !dev || FAILED(dev->GetDeviceRemovedReason());
            if (FAILED(hrCl) || initGpuDone || devRemoved) {
                ReleaseBoundResources(hParent, true);
            } else {
                g_CrashFenceOut = nullptr;
            }
            return false;
        }

        boundW = w;
        boundH = h;
        boundFlags = cFlags;
        WorkerLog("[OK] Native DX12 DLAA active: %ux%u | DLSS Preset=%u (11=Transformer-K) | Flags=0x%02X | ZeroCopyUAV=%d",
                  w, h, preset, cFlags, sharedHasUav ? 1 : 0);
        return true;
    }
};

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(WorkerCrashFilter);

    GetModuleFileNameW(nullptr, g_ExeDir, MAX_PATH);
    wchar_t* slash = wcsrchr(g_ExeDir, L'\\');
    if (slash) *(slash + 1) = L'\0';
    SetCurrentDirectoryW(g_ExeDir);
    _snwprintf_s(g_LogPath, _TRUNCATE, L"%sbf3_dlss12_worker.log", g_ExeDir);
    InitLogFileRollover();

    if (argc < 3) {
        WorkerLog("[ERR] Missing IPC arguments");
        return 1;
    }

    HANDLE hMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, argv[1]);
    HANDLE hWakeEvt = OpenEventW(SYNCHRONIZE, FALSE, argv[2]);
    if (!hMap || !hWakeEvt) {
        WorkerLog("[ERR] Failed to open IPC mapping/event");
        if (hWakeEvt) CloseHandle(hWakeEvt);
        if (hMap) CloseHandle(hMap);
        return 1;
    }

    Bf3DlaaShm* shm = (Bf3DlaaShm*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Bf3DlaaShm));
    if (!shm || shm->magic != BF3_DLAA_IPC_MAGIC || shm->version != BF3_DLAA_IPC_VERSION) {
        WorkerLog("[ERR] Invalid IPC shared memory header");
        if (shm) UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }
    g_CrashShm = shm;

    HANDLE hParent = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, shm->parentPid);
    if (!hParent) {
        WorkerLog("[ERR] OpenProcess(parent=%u) failed winerr=%lu", shm->parentPid, GetLastError());
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    WorkerSession ws;
    // Set __NGX_SHOW_INDICATOR=1024 BEFORE _nvngx.dll / nvngx_dlss.dll load so nvngx_dlss.dll's UCRT
    // snapshots it on DLL_PROCESS_ATTACH and renders NVIDIA's official built-in DLSS 4 watermark (zero registry writes!)
    if (shm->showNgxIndicator != 0) {
        SetEnvironmentVariableW(L"__NGX_SHOW_INDICATOR", L"1024");
        SetEnvironmentVariableA("__NGX_SHOW_INDICATOR", "1024");
        _putenv_s("__NGX_SHOW_INDICATOR", "1024");
    } else {
        SetEnvironmentVariableW(L"__NGX_SHOW_INDICATOR", nullptr);
        SetEnvironmentVariableA("__NGX_SHOW_INDICATOR", nullptr);
        _putenv_s("__NGX_SHOW_INDICATOR", "");
    }
    PopulateOfficialDlssDllVersion(shm);

    HMODULE hNgx = LoadNgxDriverCore();
    if (!hNgx) {
        WorkerLog("[ERR] Could not load _nvngx.dll from NGXCore");
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        CloseHandle(hParent);
        UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    ws.fnInitProj = (PFN_NVSDK_NGX_D3D12_Init_ProjectID)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_Init_ProjectID");
    ws.fnInit     = (PFN_NVSDK_NGX_D3D12_Init)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_Init");
    ws.fnShutdown = (PFN_NVSDK_NGX_D3D12_Shutdown1)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_Shutdown1");
    ws.fnGetCap   = (PFN_NVSDK_NGX_D3D12_GetCapabilityParameters)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_GetCapabilityParameters");
    ws.fnAllocP   = (PFN_NVSDK_NGX_D3D12_AllocateParameters)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_AllocateParameters");
    ws.fnDestroyP = (PFN_NVSDK_NGX_D3D12_DestroyParameters)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_DestroyParameters");
    ws.fnCreateF  = (PFN_NVSDK_NGX_D3D12_CreateFeature)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_CreateFeature");
    ws.fnEvalF    = (PFN_NVSDK_NGX_D3D12_EvaluateFeature)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_EvaluateFeature");
    ws.fnRelF     = (PFN_NVSDK_NGX_D3D12_ReleaseFeature)GetProcAddress(hNgx, "NVSDK_NGX_D3D12_ReleaseFeature");

    if (!ws.fnInitProj || !ws.fnAllocP || !ws.fnDestroyP || !ws.fnCreateF || !ws.fnEvalF || !ws.fnRelF || !ws.fnShutdown) {
        WorkerLog("[ERR] Missing required NVSDK_NGX_D3D12 exports");
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        CloseHandle(hParent);
        UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    HMODULE hSysDxgi = LoadSystem32Module(L"dxgi.dll");
    HMODULE hSysD3d12 = LoadSystem32Module(L"d3d12.dll");
    PFN_CreateDXGIFactory1 fnCreateFactory1 = hSysDxgi
        ? (PFN_CreateDXGIFactory1)GetProcAddress(hSysDxgi, "CreateDXGIFactory1")
        : nullptr;
    PFN_D3D12CreateDevice fnD3D12CreateDevice = hSysD3d12
        ? (PFN_D3D12CreateDevice)GetProcAddress(hSysD3d12, "D3D12CreateDevice")
        : nullptr;
    if (!fnCreateFactory1 || !fnD3D12CreateDevice) {
        WorkerLog("[ERR] Failed to resolve System32 dxgi.dll!CreateDXGIFactory1 or d3d12.dll!D3D12CreateDevice");
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        CloseHandle(hParent);
        UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    IDXGIFactory4* fac = nullptr;
    fnCreateFactory1(IID_PPV_ARGS(&fac));
    LUID adapterLuid = { shm->adapterLuidLow, shm->adapterLuidHigh };
    IDXGIAdapter1* ad = nullptr;
    if (!fac || FAILED(fac->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(&ad))) || !ad) {
        WorkerLog("[ERR] EnumAdapterByLuid(%08X:%08X) failed", (unsigned)shm->adapterLuidHigh, shm->adapterLuidLow);
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        SafeRelease(fac);
        CloseHandle(hParent);
        UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    DXGI_ADAPTER_DESC1 adDesc = {};
    ad->GetDesc1(&adDesc);
    char gpuName[128] = { 0 };
    WideCharToMultiByte(CP_UTF8, 0, adDesc.Description, -1, gpuName, sizeof(gpuName) - 1, nullptr, nullptr);
    WorkerLog("[INIT] === Session Native x64 DX12 Worker attached to %s (LUID=%08X:%08X, ParentPID=%u, OfficialNvIndicator=%u) ===",
              gpuName, (unsigned)shm->adapterLuidHigh, shm->adapterLuidLow, shm->parentPid, shm->showNgxIndicator);

    g_NvmlCtx.Configure(adDesc, shm);

    HRESULT hrDev = fnD3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&ws.dev));
    SafeRelease(ad);
    SafeRelease(fac);
    if (FAILED(hrDev) || !ws.dev) {
        WorkerLog("[ERR] D3D12CreateDevice failed hr=0x%08X", (unsigned)hrDev);
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        g_CrashShm = nullptr;
        bool nvmlStopped = g_NvmlCtx.Stop();
        CloseHandle(hParent);
        if (nvmlStopped) UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    bool d3dOk = SUCCEEDED(ws.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&ws.queue))) && ws.queue;
    for (uint32_t i = 0; i < kNumCmdAllocators && d3dOk; ++i) {
        d3dOk = SUCCEEDED(ws.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ws.allocs[i]))) && ws.allocs[i];
    }
    if (d3dOk) {
        d3dOk = SUCCEEDED(ws.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ws.allocs[0], nullptr, IID_PPV_ARGS(&ws.cmd))) && ws.cmd;
        if (d3dOk) ws.cmd->Close();
    }
    if (d3dOk) {
        d3dOk = SUCCEEDED(ws.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ws.localFence))) && ws.localFence;
    }
    ws.localEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!d3dOk || !ws.localEvt) {
        WorkerLog("[ERR] Failed to initialize D3D12 queue/allocators/fence");
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        g_CrashShm = nullptr;
        bool nvmlStopped = g_NvmlCtx.Stop();
        if (ws.localEvt) CloseHandle(ws.localEvt);
        SafeRelease(ws.localFence);
        SafeRelease(ws.cmd);
        for (uint32_t i = 0; i < kNumCmdAllocators; ++i) SafeRelease(ws.allocs[i]);
        SafeRelease(ws.queue);
        SafeRelease(ws.dev);
        CloseHandle(hParent);
        if (nvmlStopped) UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }
    if (FAILED(ws.queue->GetTimestampFrequency(&ws.gpuFreq))) {
        ws.gpuFreq = 0;
    }

    D3D12_QUERY_HEAP_DESC qhd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
    if (SUCCEEDED(ws.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&ws.tsHeap))) && ws.tsHeap) {
        D3D12_HEAP_PROPERTIES rbhp = {};
        rbhp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbrd = {};
        rbrd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbrd.Width = 16; rbrd.Height = 1; rbrd.DepthOrArraySize = 1; rbrd.MipLevels = 1;
        rbrd.SampleDesc.Count = 1; rbrd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ws.dev->CreateCommittedResource(&rbhp, D3D12_HEAP_FLAG_NONE, &rbrd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&ws.tsReadback));
    }

    wchar_t tmpDir[MAX_PATH] = { 0 };
    GetTempPathW(MAX_PATH, tmpDir);
    const uint32_t kVers[3] = { 0x0000015u, 0x0000014u, 0x0000013u };
    NVSDK_NGX_Result rInit = 0xBAD00000u;
    for (int i = 0; i < 3; ++i) {
        rInit = ws.fnInitProj("a0f57b54-1daf-4934-90ae-c4035c19df04", 0, "3.1.0", tmpDir, ws.dev, kVers[i], nullptr);
        if (NVSDK_NGX_SUCCEED(rInit)) break;
        if (ws.fnInit) {
            rInit = ws.fnInit(231313132ULL, tmpDir, ws.dev, kVers[i]);
            if (NVSDK_NGX_SUCCEED(rInit)) break;
        }
    }
    if (!NVSDK_NGX_SUCCEED(rInit)) {
        WorkerLog("[ERR] NVSDK_NGX_D3D12_Init failed res=0x%08X", rInit);
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        g_CrashShm = nullptr;
        bool nvmlStopped = g_NvmlCtx.Stop();
        SafeRelease(ws.tsReadback);
        SafeRelease(ws.tsHeap);
        CloseHandle(ws.localEvt);
        SafeRelease(ws.localFence);
        SafeRelease(ws.cmd);
        for (uint32_t i = 0; i < kNumCmdAllocators; ++i) SafeRelease(ws.allocs[i]);
        SafeRelease(ws.queue);
        SafeRelease(ws.dev);
        CloseHandle(hParent);
        if (nvmlStopped) UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    if (ws.fnGetCap && NVSDK_NGX_SUCCEED(ws.fnGetCap(&ws.caps)) && ws.caps) {
        int ssAvail = 1;
        if (NVSDK_NGX_SUCCEED(ws.caps->vtbl->GetI(ws.caps, "SuperSampling.Available", &ssAvail)) && ssAvail == 0) {
            WorkerLog("[WARN] NGX reports SuperSampling.Available=0; attempting CreateFeature directly");
        }
    }
    ws.fnAllocP(&ws.params);
    if (!ws.params) {
        WorkerLog("[ERR] Could not allocate NGX evaluation parameters");
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        g_CrashShm = nullptr;
        bool nvmlStopped = g_NvmlCtx.Stop();
        if (ws.caps) ws.fnDestroyP(ws.caps);
        ws.fnShutdown(ws.dev);
        SafeRelease(ws.tsReadback);
        SafeRelease(ws.tsHeap);
        CloseHandle(ws.localEvt);
        SafeRelease(ws.localFence);
        SafeRelease(ws.cmd);
        for (uint32_t i = 0; i < kNumCmdAllocators; ++i) SafeRelease(ws.allocs[i]);
        SafeRelease(ws.queue);
        SafeRelease(ws.dev);
        CloseHandle(hParent);
        if (nvmlStopped) UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    uint64_t initCmdSeq = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->commandSeq, 0, 0);
    if (!ws.BindAndCreateDlss(hParent, shm)) {
        InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
        InterlockedExchange64((volatile LONG64*)&shm->commandAck, (LONG64)initCmdSeq);
        g_CrashFenceOut = nullptr;
        g_CrashShm = nullptr;
        bool nvmlStopped = g_NvmlCtx.Stop();
        ws.fnDestroyP(ws.params);
        if (ws.caps) ws.fnDestroyP(ws.caps);
        ws.fnShutdown(ws.dev);
        SafeRelease(ws.tsReadback);
        SafeRelease(ws.tsHeap);
        CloseHandle(ws.localEvt);
        SafeRelease(ws.localFence);
        SafeRelease(ws.cmd);
        for (uint32_t i = 0; i < kNumCmdAllocators; ++i) SafeRelease(ws.allocs[i]);
        SafeRelease(ws.queue);
        SafeRelease(ws.dev);
        CloseHandle(hParent);
        if (nvmlStopped) UnmapViewOfFile(shm);
        CloseHandle(hWakeEvt);
        CloseHandle(hMap);
        return 1;
    }

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_READY);
    MemoryBarrier();
    InterlockedExchange64((volatile LONG64*)&shm->commandAck, (LONG64)initCmdSeq);

    uint64_t lastFrame = 0;
    uint64_t lastCmdSeq = initCmdSeq;
    HANDLE waitHandles[2] = { hWakeEvt, hParent };

    while (true) {
        DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, 200);
        if (wr == WAIT_OBJECT_0 + 1) {
            WorkerLog("[EXIT] Parent process exited; shutting down DX12 DLAA worker cleanly.");
            break;
        }

        if (shm->command == BF3_DLAA_CMD_SHUTDOWN) {
            WorkerLog("[EXIT] Received CMD_SHUTDOWN.");
            break;
        }

        const bool telemetryEnabled = InterlockedCompareExchange((volatile LONG*)&shm->nvTelemetryEnable, 0, 0) != 0;
        g_NvmlCtx.SyncEnableEdge(telemetryEnabled);

        if (FAILED(ws.dev->GetDeviceRemovedReason())) {
            WorkerLog("[ERR] D3D12 device removed (reason=0x%08X); marking worker ERROR",
                      (unsigned)ws.dev->GetDeviceRemovedReason());
            if (ws.fenceOut) ws.fenceOut->Signal(UINT64_MAX / 2ULL);
            InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
            break;
        }

        uint64_t cmdSeq = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->commandSeq, 0, 0);
        if (cmdSeq > lastCmdSeq) {
            InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_REBIND);
            bool ok = ws.BindAndCreateDlss(hParent, shm);
            lastFrame = 0;
            InterlockedExchange((volatile LONG*)&shm->lastGpuMs, 0);
            InterlockedExchange64((volatile LONG64*)&shm->claimedFrame, 0);
            InterlockedExchange64((volatile LONG64*)&shm->submittedFrame, 0);
            InterlockedExchange64((volatile LONG64*)&shm->failedFrame, 0);
            lastCmdSeq = cmdSeq;
            InterlockedExchange((volatile LONG*)&shm->workerState, ok ? BF3_DLAA_STATE_READY : BF3_DLAA_STATE_ERROR);
            MemoryBarrier();
            InterlockedExchange64((volatile LONG64*)&shm->commandAck, (LONG64)cmdSeq);
            if (!ok) {
                WorkerLog("[ERR] REBIND seq=%llu failed; terminating worker session for clean host recovery",
                          (unsigned long long)cmdSeq);
                break;
            }
            continue;
        }

        if (shm->workerState != BF3_DLAA_STATE_READY || !ws.dlssHandle) {
            continue;
        }

        uint64_t tgt = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->targetFrame, 0, 0);
        if (tgt <= lastFrame) {
            continue;
        }

        // Verify ring-buffer CommandAllocator is 100% idle on GPU before resetting or claiming frame
        uint32_t slot = ws.allocCursor % kNumCmdAllocators;
        if (!ws.WaitLocalFence(ws.allocFenceVals[slot], 250, hParent)) {
            if (FAILED(ws.dev->GetDeviceRemovedReason())) {
                if (ws.fenceOut) ws.fenceOut->Signal(UINT64_MAX / 2ULL);
                InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
                break;
            }
            continue;
        }

        // Re-check commandSeq and targetFrame in case host issued REBIND or cancelled a timed-out frame
        if ((uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->commandSeq, 0, 0) > lastCmdSeq) {
            continue;
        }
        tgt = (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->targetFrame, 0, 0);
        if (tgt <= lastFrame) {
            continue;
        }

        InterlockedExchange64((volatile LONG64*)&shm->claimedFrame, (LONG64)tgt);
        if ((uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->commandSeq, 0, 0) > lastCmdSeq ||
            (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&shm->targetFrame, 0, 0) != tgt) {
            InterlockedExchange64((volatile LONG64*)&shm->claimedFrame, (LONG64)lastFrame);
            continue;
        }
        const Bf3DlaaFrameParams fp = shm->frames[tgt & 3u];

        if (telemetryEnabled && ws.tsPendingFenceVal > 0 && ws.tsReadback && ws.gpuFreq > 0 &&
            ws.localFence->GetCompletedValue() >= ws.tsPendingFenceVal) {
            uint64_t* ts = nullptr;
            if (SUCCEEDED(ws.tsReadback->Map(0, nullptr, (void**)&ts)) && ts) {
                if (ts[1] > ts[0]) {
                    float gpuMs = (float)((double)(ts[1] - ts[0]) * 1000.0 / (double)ws.gpuFreq);
                    LONG gpuMsBits = 0;
                    memcpy(&gpuMsBits, &gpuMs, sizeof(gpuMsBits));
                    InterlockedExchange((volatile LONG*)&shm->lastGpuMs, gpuMsBits);
                }
                ws.tsReadback->Unmap(0, nullptr);
            }
            ws.tsPendingFenceVal = 0;
        } else if (!telemetryEnabled) {
            ws.tsPendingFenceVal = 0;
        }
        bool profileThisFrame = telemetryEnabled && (ws.tsPendingFenceVal == 0) && ((tgt % 16ULL) == 1ULL) &&
                                ws.tsHeap && ws.tsReadback && ws.gpuFreq > 0;

        if (FAILED(ws.queue->Wait(ws.fenceIn, tgt)) ||
            FAILED(ws.allocs[slot]->Reset()) ||
            FAILED(ws.cmd->Reset(ws.allocs[slot], nullptr))) {
            bool drainOk = ws.SignalFenceOutOrdered(tgt, hParent);
            lastFrame = tgt;
            InterlockedExchange64((volatile LONG64*)&shm->failedFrame, (LONG64)tgt);
            if (!drainOk) {
                InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
                break;
            }
            InterlockedExchange64((volatile LONG64*)&shm->submittedFrame, (LONG64)tgt);
            continue;
        }

        // Explicit D3D12 cross-API barriers: COMMON -> SRV / UAV
        D3D12_RESOURCE_BARRIER preBarriers[4] = {};
        UINT numPre = 3;
        preBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preBarriers[0].Transition = { ws.texColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
        preBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preBarriers[1].Transition = { ws.texDepth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
        preBarriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preBarriers[2].Transition = { ws.texMVecs, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
        if (ws.sharedHasUav) {
            preBarriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            preBarriers[3].Transition = { ws.texOutShared, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
            numPre = 4;
        }
        ws.cmd->ResourceBarrier(numPre, preBarriers);

        ws.params->vtbl->SetD3d12Resource(ws.params, "Color", ws.texColor);
        ws.params->vtbl->SetD3d12Resource(ws.params, "Output", ws.texOutUav);
        ws.params->vtbl->SetD3d12Resource(ws.params, "Depth", ws.texDepth);
        ws.params->vtbl->SetD3d12Resource(ws.params, "MotionVectors", ws.texMVecs);
        ws.params->vtbl->SetF(ws.params, "Jitter.Offset.X", fp.jitterX);
        ws.params->vtbl->SetF(ws.params, "Jitter.Offset.Y", fp.jitterY);
        ws.params->vtbl->SetF(ws.params, "MV.Scale.X", fp.mvScaleX);
        ws.params->vtbl->SetF(ws.params, "MV.Scale.Y", fp.mvScaleY);
        ws.params->vtbl->SetI(ws.params, "Reset", fp.resetHistory);
        ws.params->vtbl->SetUI(ws.params, "DLSS.Render.Subrect.Dimensions.Width", ws.boundW);
        ws.params->vtbl->SetUI(ws.params, "DLSS.Render.Subrect.Dimensions.Height", ws.boundH);

        if (profileThisFrame) ws.cmd->EndQuery(ws.tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        NVSDK_NGX_Result rEval = ws.fnEvalF(ws.cmd, ws.dlssHandle, ws.params, nullptr);
        if (profileThisFrame) {
            ws.cmd->EndQuery(ws.tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
            ws.cmd->ResolveQueryData(ws.tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, ws.tsReadback, 0);
        }

        if (ws.sharedHasUav) {
            D3D12_RESOURCE_BARRIER postBarriers[4] = {};
            postBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postBarriers[0].Transition = { ws.texColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            postBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postBarriers[1].Transition = { ws.texDepth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            postBarriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postBarriers[2].Transition = { ws.texMVecs, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            postBarriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postBarriers[3].Transition = { ws.texOutShared, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON };
            ws.cmd->ResourceBarrier(4, postBarriers);
        } else if (ws.texOutUav != ws.texOutShared) {
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[0].Transition = { ws.texOutUav, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
            b[1].Transition = { ws.texOutShared, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
            ws.cmd->ResourceBarrier(2, b);
            ws.cmd->CopyResource(ws.texOutShared, ws.texOutUav);

            D3D12_RESOURCE_BARRIER postB[5] = {};
            postB[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postB[0].Transition = { ws.texOutUav, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
            postB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postB[1].Transition = { ws.texOutShared, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
            postB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postB[2].Transition = { ws.texColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            postB[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postB[3].Transition = { ws.texDepth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            postB[4].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            postB[4].Transition = { ws.texMVecs, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON };
            ws.cmd->ResourceBarrier(5, postB);
        }

        HRESULT hrClose = ws.cmd->Close();
        if (!NVSDK_NGX_SUCCEED(rEval) || FAILED(hrClose) || FAILED(ws.dev->GetDeviceRemovedReason())) {
            WorkerLog("[WARN] EvaluateFeature/Close failed (ngx=0x%08X hr=0x%08X); signaling fenceOut fallback",
                      rEval, (unsigned)hrClose);
            bool drainOk = ws.SignalFenceOutOrdered(tgt, hParent);
            lastFrame = tgt;
            InterlockedExchange64((volatile LONG64*)&shm->failedFrame, (LONG64)tgt);
            if (!drainOk) {
                InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
                break;
            }
            InterlockedExchange64((volatile LONG64*)&shm->submittedFrame, (LONG64)tgt);
            continue;
        }

        ID3D12CommandList* execLists[] = { ws.cmd };
        ws.queue->ExecuteCommandLists(1, execLists);

        if (FAILED(ws.queue->Signal(ws.fenceOut, tgt))) {
            bool drainOk = ws.SignalFenceOutOrdered(tgt, hParent);
            InterlockedExchange64((volatile LONG64*)&shm->failedFrame, (LONG64)tgt);
            if (!drainOk) {
                lastFrame = tgt;
                InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
                break;
            }
        }
        ++ws.localVal;
        if (FAILED(ws.queue->Signal(ws.localFence, ws.localVal))) {
            WorkerLog("[ERR] localFence Signal(%llu) failed after frame %llu",
                      (unsigned long long)ws.localVal, (unsigned long long)tgt);
            lastFrame = tgt;
            InterlockedExchange64((volatile LONG64*)&shm->failedFrame, (LONG64)tgt);
            InterlockedExchange((volatile LONG*)&shm->workerState, BF3_DLAA_STATE_ERROR);
            InterlockedExchange64((volatile LONG64*)&shm->submittedFrame, (LONG64)tgt);
            break;
        }
        ws.allocFenceVals[slot] = ws.localVal;
        ++ws.allocCursor;
        if (profileThisFrame) {
            ws.tsPendingFenceVal = ws.localVal;
        }

        lastFrame = tgt;
        InterlockedExchange64((volatile LONG64*)&shm->submittedFrame, (LONG64)tgt);
    }

    bool cleanRelease = ws.ReleaseBoundResources(hParent, true);
    g_CrashFenceOut = nullptr;
    g_CrashShm = nullptr;
    bool nvmlStopped = g_NvmlCtx.Stop();
    if (cleanRelease) {
        if (ws.params && ws.fnDestroyP) ws.fnDestroyP(ws.params);
        if (ws.caps && ws.fnDestroyP) ws.fnDestroyP(ws.caps);
        if (ws.dev && ws.fnShutdown) ws.fnShutdown(ws.dev);
        SafeRelease(ws.tsReadback);
        SafeRelease(ws.tsHeap);
        if (ws.localEvt) CloseHandle(ws.localEvt);
        SafeRelease(ws.localFence);
        SafeRelease(ws.cmd);
        for (uint32_t i = 0; i < kNumCmdAllocators; ++i) SafeRelease(ws.allocs[i]);
        SafeRelease(ws.queue);
        SafeRelease(ws.dev);
    }
    if (nvmlStopped) UnmapViewOfFile(shm);
    CloseHandle(hWakeEvt);
    CloseHandle(hMap);
    CloseHandle(hParent);
    return 0;
}
