#pragma once
#include <stdint.h>
#include <stddef.h>

// ============================================================================
// Cross-Bitness (32-bit x86 Game <-> 64-bit x64 Native DX12 NGX Worker) IPC ABI v6
// ============================================================================
#define BF3_DLAA_IPC_MAGIC   0x42463334u
#define BF3_DLAA_IPC_VERSION 6u

enum Bf3DlaaWorkerCmd : int32_t {
    BF3_DLAA_CMD_NONE     = 0,
    BF3_DLAA_CMD_REBIND   = 1,
    BF3_DLAA_CMD_SHUTDOWN = 2,
};

enum Bf3DlaaWorkerState : int32_t {
    BF3_DLAA_STATE_INIT   = 0,
    BF3_DLAA_STATE_READY  = 1,
    BF3_DLAA_STATE_REBIND = 2,
    BF3_DLAA_STATE_ERROR  = -1,
};

enum Bf3NgxDlssCreateFlags : uint32_t {
    BF3_NGX_DLSS_FLAG_NONE           = 0u,
    BF3_NGX_DLSS_FLAG_IS_HDR         = (1u << 0),
    BF3_NGX_DLSS_FLAG_MV_LOW_RES     = (1u << 1),
    BF3_NGX_DLSS_FLAG_MV_JITTERED    = (1u << 2),
    BF3_NGX_DLSS_FLAG_DEPTH_INVERTED = (1u << 3),
    BF3_NGX_DLSS_FLAG_AUTO_EXPOSURE  = (1u << 6),
};

#pragma pack(push, 8)
struct Bf3DlaaFrameParams {
    float    jitterX;       // Subpixel Halton jitter X in [-0.5, +0.5] pixels
    float    jitterY;       // Subpixel Halton jitter Y in [-0.5, +0.5] pixels
    float    mvScaleX;      // +1.0f
    float    mvScaleY;      // +1.0f
    int32_t  resetHistory;  // 1 on level load / camera cut / mode switch / frame gap
    uint32_t pad;
};
static_assert(sizeof(Bf3DlaaFrameParams) == 24, "Bf3DlaaFrameParams must be 24 bytes");

struct Bf3DlaaShm {
    uint32_t magic;
    uint32_t version;
    uint32_t parentPid;
    int32_t  adapterLuidHigh;
    uint32_t adapterLuidLow;
    uint32_t width;
    uint32_t height;
    uint32_t dlssPreset;            // 11 = DLSS 4 Transformer Preset K (default), 10 = Preset J, 5 = CNN Preset E

    uint32_t hTexColor32;           // R16G16B16A16_FLOAT Shared NT Handle (Post-Tonemap Linear Pre-HUD Scene Color)
    uint32_t hTexDepth32;           // R32_FLOAT          Shared NT Handle (Raw Center Hardware Depth)
    uint32_t hTexMVecs32;           // R16G16_FLOAT       Shared NT Handle (Unjittered Pixel Motion Vectors: prev - curr)
    uint32_t hTexOut32;             // R16G16B16A16_FLOAT Shared NT Handle (UAV DLAA Reconstructed Linear Output)
    uint32_t hFenceIn32;            // D3D11 -> D3D12 Shared GPU Fence
    uint32_t hFenceOut32;           // D3D12 -> D3D11 Shared GPU Fence

    uint32_t createFlags;           // Bf3NgxDlssCreateFlags bitmask
    volatile int32_t workerState;   // Written strictly by worker
    volatile int32_t command;       // BF3_DLAA_CMD_SHUTDOWN; rebinds driven monotonically by commandSeq
    float    lastGpuMs;             // Measured RTX 5090 D3D12 DLAA GPU execution time (ms)

    volatile uint64_t commandSeq;
    volatile uint64_t commandAck;
    volatile uint64_t targetFrame;
    volatile uint64_t claimedFrame;
    volatile uint64_t submittedFrame;
    volatile uint64_t failedFrame;
    uint32_t showNgxIndicator;      // 1 = Activate official nvngx_dlss.dll built-in __NGX_SHOW_INDICATOR=1024 watermark
    volatile uint32_t nvTelemetryValid;

    Bf3DlaaFrameParams frames[4];

    volatile uint32_t nvGpuUtilPct; // Real NVML GPU core utilization (%)
    volatile uint32_t nvGpuPowerW;  // Real NVML GPU board power draw (W)
    volatile uint32_t nvGpuTempC;   // Real NVML GPU core temperature (C)
    volatile uint32_t nvGpuClockMHz;// Real NVML GPU graphics clock (MHz)
    uint32_t dlssVerMajor;          // Official signed nvngx_dlss.dll PE version (e.g. 310)
    uint32_t dlssVerMinor;
    uint32_t dlssVerBuild;
    volatile uint32_t nvTelemetryEnable;
};
#pragma pack(pop)

static_assert(sizeof(Bf3DlaaShm) == 256, "Bf3DlaaShm must be identically 256 bytes across x86 and x64");
static_assert((offsetof(Bf3DlaaShm, commandSeq)     % 8) == 0, "commandSeq must be 8-byte aligned");
static_assert((offsetof(Bf3DlaaShm, commandAck)     % 8) == 0, "commandAck must be 8-byte aligned");
static_assert((offsetof(Bf3DlaaShm, targetFrame)    % 8) == 0, "targetFrame must be 8-byte aligned");
static_assert((offsetof(Bf3DlaaShm, claimedFrame)   % 8) == 0, "claimedFrame must be 8-byte aligned");
static_assert((offsetof(Bf3DlaaShm, submittedFrame) % 8) == 0, "submittedFrame must be 8-byte aligned");
static_assert((offsetof(Bf3DlaaShm, failedFrame)    % 8) == 0, "failedFrame must be 8-byte aligned");
static_assert(offsetof(Bf3DlaaShm, nvTelemetryEnable) == 252, "nvTelemetryEnable must sit at offset 252");
