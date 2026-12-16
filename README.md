# BF3 / Venice Unleashed — Native DirectX 12 DLSS 4 Transformer DLAA (`v3.1`)

> **True Engine-Level Temporal Reconstruction for a 32-Bit DirectX 11 Classic**  
> Injects Frostbite 2 sub-pixel Halton camera jitter, FP64 depth-reprojected motion vectors, and `Pre-HUD` UI separation into 32-bit *Battlefield 3* (`Venice Unleashed`), bridging zero-copy GPU VRAM textures directly into a headless 64-bit native DirectX 12 **NVIDIA DLSS 4 Transformer (`Preset K`) DLAA** companion worker (`~0.31 ms` per frame on RTX 5090 @ 1080p).

[English](#why-this-exists) · [简体中文说明](#简体中文说明)

---

## Why This Exists

*Battlefield 3* (`bf3.exe` / `vu.exe`) is a **32-bit (`PE32 / x86`) DirectX 11** application built on Frostbite 2, whereas NVIDIA's official NGX / **DLSS 4 (`nvngx_dlss.dll` v310+)** runtime exists exclusively for **64-bit (`PE32+ / x64`)**. Traditional workarounds (driver-level DSR/DLDSR or post-process wrappers) blur the entire HUD/minimap/crosshair, lack sub-pixel camera jitter and motion vectors, or force DWM borderless composition latency.

**`bf3-vu-dx12-dlss4-dlaa` (`v3.1`)** solves every piece of that puzzle natively:

1. **Zero-Copy Cross-Bitness VRAM Bridge (`x86 D3D11 <-> x64 Native D3D12`)**:
   - Shares 4 GPU-resident NT-handle textures (`R16G16B16A16_FLOAT` linear Pre-HUD color, `R32_FLOAT` raw center depth, `R16G16_FLOAT` motion vectors, and `R16G16B16A16_FLOAT` UAV output) plus dual shared hardware fences (`ID3D11Fence` <-> `ID3D12Fence`) and a 256-byte lock-free 4-slot IPC ring (`IPC ABI v5`).
   - Runs a zero-window companion worker (`bf3_dlss12_worker_x64.exe`, auto-terminated via Windows Job Object on game exit) pinned to the exact same physical GPU `AdapterLuid`, executing **DLSS 4 Transformer Preset K (`DlssPreset=11`, `IsHDR=0`, `MVLowRes`)** at 100% native resolution (`DLAA`) in **`~0.31 ms`** on an RTX 5090.
   - Startup and live `REBIND` (`Alt+Tab`, resolution switch, or `F7` watermark toggle) are **100% non-blocking (`0.00 ms` render-thread stall)**, seamlessly falling back to the built-in in-process `Pre-HUD MV-TAA` shader for the few frames while NGX initializes asynchronously.
2. **Frostbite 2 Sim/Render Pipeline Sub-Pixel Jitter & FP64 Motion Vectors**:
   - Hooks `fb::RenderView::updateMatrices` (resolved via `veniceext.dll` `EngineBridge`) to pair 16-phase `Halton(2, 3)` sub-pixel projection jitter (`[-0.5, +0.5]` px) across all 6 projection-dependent matrices with lock-free `{ViewProj, Proj, Jitter}` simulation/render snapshots.
   - Reconstructs per-pixel camera motion vectors in **FP64** inverse-reprojection precision with automatic 1st-person weapon depth cutoff/attenuation (eliminating gun-barrel ghosting while panning).
3. **Lossless `Pre-HUD` Injection (`0.008 ms` `CopyResource` Present)**:
   - Intercepts `vu-core.dll`'s `orig_UiDrawHud` trampoline *after* Frostbite 3D scene rendering & tonemapping, *before* Scaleform native HUD, 3D world icons, VEXT `UI:DrawHud`, and Coherent Renoir WebUI (`F12` / Commo Rose) draw.
   - Temporarily unjitters `mainRenderView` during HUD rendering so 3D objective/teammate icons never micro-vibrate, applies **AMD FidelityFX CAS** sharpening to the reconstructed 3D scene, and presents at native Exclusive Fullscreen refresh rate (`240Hz` / `280Hz+`) with **100% pixel-crisp native UI**.
4. **Built-In Video Options Freeze Shield (`AppHangB1 f93d` Fix)**:
   - Fixes a notorious vanilla BF3/VU bug where opening **Options -> Video** freezes indefinitely on modern multi-GPU systems (headless compute GPUs, Android emulator virtual adapters) or high-refresh monitors with 200+ DXGI modes (`HideOutputlessAdapters=1` & `SanitizeModeList=1`).
5. **Lightweight Hardware Telemetry Bar (`F8`) & Official NVIDIA Watermark (`F7`)**:
   - **`F8`** toggles an ultra-low-overhead (`< 0.003 ms` sub-viewport pixel shader, zero GDI/D2D allocations) `Alt+R`-style top bar displaying:  
     `FPS 240 1% 215 | LAT 3.4MS | GPU 64% 238W 53C | DLAA-K 0.31MS | CAS 25%`  
     (`1% Low` 99th-percentile frametime FPS, hardware D3D11 Timestamp + Fence queue-depth render latency `LAT`, real `nvml.dll` GPU utilization/power/temperature, and D3D12 Timestamp DLSS execution time).
   - **`F7`** toggles the **official NVIDIA `nvngx_dlss.dll` CUDA developer watermark** (`DLSS v310.x / Render Preset: K / DLAA`) via per-process `__NGX_SHOW_INDICATOR=1024` environment injection — **zero Windows Registry edits** and zero impact on other games.

---

## Architecture

```mermaid
flowchart LR
    subgraph X86["32-bit Game Process (vu.exe / bf3.exe + dxgi.dll)"]
        SIM["Sim Thread: fb::RenderView::updateMatrices<br/>16-Phase Halton(2,3) Jitter + FP64 Reproj Snapshot"]
        D3D["Render Thread: Frostbite 3D Scene + Tonemap"]
        PREP["Pre-HUD Hook (vu-core orig_UiDrawHud)<br/>Linear Color + Raw Depth + Unjittered Motion Vectors"]
        CAS["FidelityFX CAS + Linear->sRGB Writeback"]
        HUD["Native Scaleform HUD + VEXT + Renoir WebUI<br/>(100% Unjittered & Unblurred)"]
        PRES["Exclusive Fullscreen Present<br/>0.008ms CopyResource + 0.003ms F8 Telemetry Strip"]
    end

    subgraph X64["64-bit Companion Process (bf3_dlss12_worker_x64.exe)"]
        NGX["Native DirectX 12 + _nvngx.dll / nvngx_dlss.dll<br/>DLSS 4 Transformer Preset K (DLAA, ~0.31ms)"]
        NVML["Background System32\\nvml.dll Sampler (400ms)<br/>GPU Core % / Board Power W / Temp C"]
    end

    SIM --> D3D --> PREP
    PREP -- "SHARED_NTHANDLE VRAM + FenceIn (N)" --> NGX
    NGX -- "UAV Output + FenceOut (N)" --> CAS
    NVML -. "256B Lock-Free SHM (ABI v5)" .-> PRES
    CAS --> HUD --> PRES
```

---

## In-Game Hotkeys

| Key | Function | Details |
| :---: | :--- | :--- |
| **`F7`** | **Official NVIDIA DLSS Watermark** | Toggles `nvngx_dlss.dll`'s built-in diagnostic overlay (`__NGX_SHOW_INDICATOR=1024`, zero registry changes) to verify live `DLSS v310.x`, `Preset K`, and `DLAA` resolution. |
| **`F8`** | **Top Hardware Telemetry Bar** | Cycles **`Top-Center Persistent [Default]` -> `Top-Right Persistent` -> `Hidden`** (`FPS`, `1% Low`, hardware `LAT`, `NVML` GPU `% / W / C`, `DLAA-K` ms, `CAS %`). |
| **`F10`** | **Anti-Aliasing Mode Switch** | Cycles **`DLAA-DX12 (Preset K)` -> `Pre-HUD MV-TAA` -> `Edge SMAA` -> `CAS Only` -> `Raw Bypass`** live in-game for instant A/B comparison. |
| **`F11`** | **Two-Step FidelityFX CAS Control** | **1st press**: highlights/inspects current status without changing sharpness. **2nd press within `2.8s`**: cycles `0% -> 25% -> 45% -> 65%`. |

---

## Quick Installation

### Requirements
- Windows 10 / 11 (64-bit) with WDDM 2.7+
- NVIDIA RTX GPU (RTX 20 / 30 / 40 / 50 series) with a current Game Ready / Studio driver (`nvngx_dlss.dll` **v310+** recommended for DLSS 4 Transformer `Preset K`; falls back cleanly to in-process `Pre-HUD MV-TAA` on non-RTX GPUs!)
- *Battlefield 3* + **Venice Unleashed (`vu.exe`)**

### Option A — Automated PowerShell Installer (Recommended)
1. Download the latest release `.zip` (or build from source via `build.bat`).
2. Run in PowerShell:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\install_to_vu.ps1 -VuDir "C:\Path\To\VeniceUnleashed\client" -Bf3GameDir "C:\Path\To\Battlefield 3"
   ```
   > If your VU client is installed in the default `%LOCALAPPDATA%\VeniceUnleashed\client`, you can omit `-VuDir`.  
   > `install_to_vu.ps1` automatically extracts an **Authenticode-signed `nvngx_dlss.dll`** directly from your local NVIDIA driver NGX cache (`C:\ProgramData\NVIDIA\NGX\models\dlss\...`) — **no proprietary NVIDIA DLLs are redistributed in this repository**.

### Option B — Manual Installation
1. Copy `dxgi.dll`, `bf3_dlss12_worker_x64.exe`, and `bf3_ssaa.ini` next to `vu.exe` in your Venice Unleashed client folder (note: `dxgi.dll` automatically bypasses `-server` / `-dedicated` / `-headless` / Chromium child processes).
2. Copy an official 64-bit `nvngx_dlss.dll` (`v310.x+` from your NVIDIA driver or TechPowerUp/DLSS Swapper) into the same folder next to `vu.exe`.
3. Put these lines in your *Battlefield 3* `user.cfg` so Frostbite feeds unblurred linear frames into Pre-HUD DLAA:
   ```ini
   WorldRender.FxaaEnable 0
   WorldRender.MotionBlurEnable 0
   ShaderSystem.DxTransparencySupersamplingEnable 1
   WorldRender.SpotLightShadowmapResolution 2048
   ```

---

## Building From Source

Requires Visual Studio 2019 or 2022 (Community / Build Tools) with the **Desktop development with C++** workload (Windows 10/11 SDK, x86 + x64 MSVC compilers). Zero external SDK downloads are required (`_nvngx.dll` and `nvml.dll` interfaces are dynamically bound against the installed NVIDIA driver).

```bat
build.bat
```

Outputs are written to `dist\dxgi.dll` (`x86`) and `dist\bf3_dlss12_worker_x64.exe` (`x64`).

---

## Configuration (`bf3_ssaa.ini`)

| Key | Default | Description |
| :--- | :---: | :--- |
| `Enabled` | `1` | Master switch (`0` = pure DXGI pass-through). |
| `AAMode` | `4` | `4` = Native DX12 DLSS 4 DLAA, `2` = In-Process Pre-HUD `MV-TAA`, `1` = Edge `SMAA`, `0` = `CAS` Only, `3` = Bypass. |
| `DlssPreset` | `11` | `11` = DLSS 4 Transformer **Preset K**, `10` = Transformer **Preset J**, `5` = CNN **Preset E**. |
| `CasSharpness` | `0.25` | Pre-HUD AMD FidelityFX Contrast Adaptive Sharpening (`0.00` ~ `1.00`). |
| `OsdMode` | `1` | `1` = Top-Center telemetry bar, `2` = Top-Right telemetry bar, `0` = Hidden. |
| `NvDlssIndicator` | `0` | `1` = Enable official NVIDIA `nvngx_dlss.dll` diagnostic watermark (`F7`). |
| `ExposeVirtualResolutions` | `0` | `0` = Native `1.00x` Exclusive Fullscreen (`240Hz+`). Set `1` to unlock `>Native` virtual resolutions (`1.25x` ~ `2.00x` Flip-Model `Super-DLAA` + 5-tap Catmull-Rom downsampling). |
| `HideOutputlessAdapters` | `1` | Hides 0-output headless/virtual GPUs from BF3 to prevent Video Options freeze. |
| `SanitizeModeList` | `1` | Deduplicates DXGI scaling modes to prevent Video Options `AppHangB1` hang. |

---

## 简体中文说明

**`bf3-vu-dx12-dlss4-dlaa` (`v3.1`)** 是专为《战地 3》（**Venice Unleashed**）打造的原版引擎级 **64 位原生 DirectX 12 `DLSS 4 Transformer (Preset K) DLAA`** 渲染桥接套件：

- **突破 32 位限制的显存零拷贝直通**：通过 `SHARED_NTHANDLE` 与双共享硬件围栏 `ID3D12Fence`，将 32 位 D3D11 游戏的线性场景颜色、中心深度与运动矢量零拷贝直通至后台无窗口 64 位 D3D12 伴生进程（单帧 Tensor Core 耗时在 RTX 5090 `1080p` 下仅 **`~0.31 ms`**，异步热启动/重绑 `0.00 ms` 零主线程卡顿）。
- **寒霜 2 `Pre-HUD` 无损剥离 + 亚像素抖动 + FP64 运动矢量**：直接挂钩 `fb::RenderView::updateMatrices` 注入 16 相位 Halton 亚像素相机抖动与双精度深度重投影运动矢量，并在 `vu-core` 绘制一切原生 Scaleform HUD、3D 标牌、VEXT UI 与 `F12` WebUI **之前**完成 DLAA 重建与 FidelityFX CAS 锐化——远处铁丝网、高压电线与植被彻底告别闪烁，同时准星、小地图与文字保持 **100% 原生像素级锐利**，独占全屏 `240Hz / 280Hz` 满帧运行。
- **原版「选项 -> 影像」防卡死护盾**：自动屏蔽无显示器输出的计算副卡/模拟器虚拟显卡并精简重复 DXGI 模式，顺带根治原版 BF3/VU 进影像设置页必死的 `AppHangB1 (f93d)` 老 Bug。
- **游戏内快捷键**：
  - **`F7`**：一键开关 **NVIDIA 官方签名 `nvngx_dlss.dll` 内置开发者防伪水印**（进程环境块注入 `__NGX_SHOW_INDICATOR=1024`，绝不污染系统注册表）。
  - **`F8`**：切换类 NVIDIA `Alt+R` 的顶部极简遥测常驻条（`正上方 -> 右上角 -> 隐藏`，含 `1% Low`、硬件围栏实测整帧延迟 `LAT`、`nvml.dll` 核心占用/功耗/温度及 `DLAA-K` 耗时）。
  - **`F10`**：实时循环对比 `DLAA-DX12 [默认] -> 进程内 MV-TAA -> 边缘 SMAA -> 纯 CAS -> 原图直通`。
  - **`F11`**：防误触两段式锐化调节（按第 1 次仅高亮查看，2.8 秒内再按第 2 次切换 `0% / 25% / 45% / 65%`）。

### 一键安装方法
1. 下载 Release 压缩包（或双击 `build.bat` 本地编译）。
2. 右键使用 PowerShell 运行 `install_to_vu.ps1`（脚本会自动定位 VU 客户端目录，并自动从你本机 NVIDIA 显卡驱动的 `C:\ProgramData\NVIDIA\NGX\models\dlss` 缓存中提取官方数字签名的 `nvngx_dlss.dll`），同时将 `config\user.cfg` 放入《战地 3》根目录关闭原版糊脸 FXAA 与动态模糊即可直接开玩！

---

## License & Disclaimer

- Source code in this repository is licensed under the **[MIT License](LICENSE)**.
- Not affiliated with Electronic Arts, DICE, the Venice Unleashed team, or NVIDIA Corporation. No proprietary EA, Venice Unleashed, or NVIDIA (`nvngx_dlss.dll`) binaries are distributed in this repository.
