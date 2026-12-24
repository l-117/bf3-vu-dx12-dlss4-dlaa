# BF3 / Venice Unleashed — Native DirectX 12 DLSS 4 Transformer DLAA (`v3.1.6`)

> **True Engine-Level Temporal Reconstruction for a 32-Bit DirectX 11 Classic**  
> Injects Frostbite 2 sub-pixel Halton camera jitter, FP64 inverse-reprojected camera motion vectors, and `Pre-HUD` UI separation into 32-bit *Battlefield 3* (`Venice Unleashed`), bridging zero-copy GPU VRAM textures directly into a headless 64-bit native DirectX 12 **NVIDIA DLSS 4 Transformer (`Preset K`) DLAA** companion worker (`~0.31 ms` D3D12 Tensor Core GPU execution time on RTX 5090 @ 1080p).

[English](#why-this-exists) · [简体中文说明](#简体中文说明)

---

## Why This Exists

*Battlefield 3* (`bf3.exe` / `vu.exe`) is a **32-bit (`PE32 / x86`) DirectX 11** application built on Frostbite 2, whereas NVIDIA's official NGX / **DLSS 4 (`nvngx_dlss.dll` v310+)** runtime exists exclusively for **64-bit (`PE32+ / x64`)**. Traditional workarounds (driver-level DSR/DLDSR or post-process wrappers) blur the entire HUD/minimap/crosshair, lack sub-pixel camera jitter and motion vectors, or force DWM borderless composition latency.

**`bf3-vu-dx12-dlss4-dlaa` (`v3.1.6`)** solves every piece of that puzzle natively:

1. **Zero-Copy Cross-Bitness VRAM Bridge (`x86 D3D11 <-> x64 Native D3D12`)**:
   - Shares 4 GPU-resident NT-handle textures (`R16G16B16A16_FLOAT` Pre-HUD color, `R32_FLOAT` raw center depth, `R16G16_FLOAT` motion vectors, and `R16G16B16A16_FLOAT` UAV output) plus dual shared hardware fences (`ID3D11Fence` <-> `ID3D12Fence`) and a 256-byte lock-free 4-slot IPC ring (`IPC ABI v6`).
   - Runs a zero-window companion worker (`bf3_dlss12_worker_x64.exe`, auto-terminated via Windows Job Object on game exit and dynamically resolving `dxgi.dll` / `d3d12.dll` strictly from `System32`) pinned to the exact same physical GPU `AdapterLuid`, executing **DLSS 4 Transformer Preset K (`DlssPreset=11`, `IsHDR=0`, `MVLowRes`)** at 100% native resolution (`DLAA`) with **`~0.31 ms`** D3D12 GPU kernel time on an RTX 5090 (plus sub-millisecond cross-process fence handoff, capped by a `15 ms` QPC failsafe timeout).
   - Worker startup, live `REBIND` (`Alt+Tab`, resolution switch), `F7` background worker retirement/respawn, and unexpected worker crash recovery are **asynchronous on the render thread**, seamlessly falling back to the built-in in-process `Pre-HUD MV-TAA` shader while NGX initializes in the background.
   - Feeds post-tonemap perceptual **sRGB `[0, 1]`** directly into DLSS LDR mode (`DlssLdrSrgbInput=1`, compliant with *NVIDIA DLSS Programming Guide §3.1.2*) and decodes to linear light right before FidelityFX CAS writeback (configurable in `bf3_ssaa.ini` for A/B comparison).
2. **Frostbite 2 Sim/Render Pipeline Sub-Pixel Jitter & Camera Reprojection Motion Vectors**:
   - Hooks `fb::RenderView::updateMatrices` (resolved via `veniceext.dll` `EngineBridge`) to pair 16-phase `Halton(2, 3)` sub-pixel projection jitter (`[-0.5, +0.5]` px) across all 6 projection-dependent matrices with sequence-validated `{ViewProj, Proj, Jitter}` main-camera snapshots.
   - Computes the camera inverse-reprojection matrix `Inv(CurrVP) * PrevVP` in **FP64 (`double`)** on CPU (preventing catastrophic cancellation far from the world origin on large Conquest maps), evaluates per-pixel camera motion vectors in **FP32** HLSL into `R16G16_FLOAT`, and isolates 1st-person weapon depth passes (`[0.0, 0.15]` split viewport cutoff + optional `< 0.52 m` fallback attenuation). *(Note: 2011 Frostbite 2 has no native G-Buffer per-object/skeletal velocity pass, so MVs represent static-world camera motion while DLSS 4 Transformer's internal responsiveness mask handles dynamic movers at 100% native DLAA).*
3. **Lossless `Pre-HUD` Injection (`0.008 ms` `CopyResource` Present)**:
   - Intercepts `vu-core.dll`'s `orig_UiDrawHud` trampoline *after* Frostbite 3D scene rendering & tonemapping, *before* Scaleform native HUD, 3D world icons, VEXT `UI:DrawHud`, and Coherent Renoir WebUI (`F12` / Commo Rose) draw, with atomic all-or-nothing virtual buffer setup and native passthrough fallback on resource/shader failure.
   - Temporarily unjitters `mainRenderView` during HUD rendering so 3D objective/teammate icons never micro-vibrate, applies **AMD FidelityFX CAS** sharpening in linear light, and presents at native Exclusive Fullscreen refresh rate (`240Hz` / `280Hz+`) with **100% pixel-crisp native UI**.
4. **Hybrid/Optimus-Safe Video Options Freeze Shield (`AppHangB1 f93d` Fix)**:
   - Fixes a notorious vanilla BF3/VU bug where opening **Options -> Video** freezes indefinitely on multi-GPU desktops (secondary headless compute GPUs, emulator virtual adapters) or high-refresh monitors with 200+ DXGI modes (`HideOutputlessAdapters=1` & `SanitizeModeList=1`), while automatically preserving render-only discrete RTX/Radeon GPUs on MUX-less Optimus laptops.
5. **Zero-Idle-Overhead Telemetry Bar (`F8`) & Official NVIDIA Watermark (`F7`)**:
   - **`F8`** (hidden by default for zero idle query/NVML overhead and MSI Afterburner compatibility) toggles a `< 0.003 ms` sub-viewport top bar displaying:  
     `FPS 240 1% 215 | LAT 3.4MS | GPU 64% 238W 53C | DLAA-K 0.31MS | CAS 25%`  
     (`1% Low` 99th-percentile frametime FPS, D3D11 Timestamp + Fence queue-depth **render pipeline latency estimate** `LAT`, background-thread `nvml.dll` GPU utilization/power/temperature when uniquely matched, and D3D12 Timestamp DLSS GPU execution time).
   - **`F7`** toggles the **official NVIDIA `nvngx_dlss.dll` CUDA developer watermark** (`DLSS v310.x / Render Preset: K / DLAA`) via per-process `__NGX_SHOW_INDICATOR=1024` environment injection — **zero Windows Registry edits**.

---

## Architecture

```mermaid
flowchart LR
    subgraph X86["32-bit Game Process (vu.exe / bf3.exe + dxgi.dll)"]
        SIM["Sim Thread: fb::RenderView::updateMatrices<br/>16-Phase Halton(2,3) Jitter + FP64 Reproj Matrix"]
        D3D["Render Thread: Frostbite 3D Scene + Tonemap"]
        PREP["Pre-HUD Hook (vu-core orig_UiDrawHud)<br/>sRGB/Linear Color + Raw Depth + Camera MVs"]
        CAS["sRGB->Linear + FidelityFX CAS + sRGB Writeback"]
        HUD["Native Scaleform HUD + VEXT + Renoir WebUI<br/>(100% Unjittered & Unblurred)"]
        PRES["Exclusive Fullscreen Present<br/>0.008ms CopyResource + Optional F8 Strip"]
    end

    subgraph X64["64-bit Companion Process (bf3_dlss12_worker_x64.exe)"]
        NGX["Native DirectX 12 + _nvngx.dll / nvngx_dlss.dll<br/>DLSS 4 Transformer Preset K (DLAA, ~0.31ms GPU)"]
        NVML["On-Demand Async System32\\nvml.dll Thread<br/>Sleeps INFINITE when F8 Hidden"]
    end

    SIM --> D3D --> PREP
    PREP -- "SHARED_NTHANDLE VRAM + FenceIn (N)" --> NGX
    NGX -- "UAV Output + FenceOut (N)" --> CAS
    NVML -. "256B Lock-Free SHM (ABI v6)" .-> PRES
    CAS --> HUD --> PRES
```

---

## In-Game Hotkeys

| Key | Function | Details |
| :---: | :--- | :--- |
| **`F7`** | **Official NVIDIA DLSS Watermark** | Asynchronously restarts companion worker with `__NGX_SHOW_INDICATOR=1024` (zero registry changes) to verify live `DLSS v310.x`, `Preset K`, and `DLAA` resolution. |
| **`F8`** | **Top Hardware Telemetry Bar** | Cycles **`Hidden [Default]` -> `Top-Center Persistent` -> `Top-Right Persistent`** (`FPS`, `1% Low`, render pipeline `LAT` estimate, `NVML` GPU `% / W / C`, `DLAA-K` GPU ms, `CAS %`). |
| **`F10`** | **Anti-Aliasing Mode Switch** | Cycles **`DLAA-DX12 (Preset K)` -> `Pre-HUD MV-TAA` -> `Edge SMAA` -> `CAS Only` -> `Raw Bypass`** live in-game for instant A/B comparison. |
| **`F11`** | **Two-Step FidelityFX CAS Control** | **1st press**: highlights/inspects current status without changing sharpness. **2nd press within `2.8s`**: cycles `0% -> 25% -> 45% -> 65%`. |

---

## Quick Installation

> **Important (`IPC ABI v6`)**: Always update `dxgi.dll` and `bf3_dlss12_worker_x64.exe` together as a pair.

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
   > `install_to_vu.ps1` updates `dxgi.dll` + `bf3_dlss12_worker_x64.exe` together with transaction-journal rollback protection (`-Recover`), archives pre-existing user files (including third-party `dxgi.dll` or older `nvngx_dlss.dll`) into `.bf3_dlss_backup/`, extracts an **Authenticode-signed x64 `nvngx_dlss.dll`** from your local NVIDIA driver NGX cache without downgrading a newer signed DLL, and records per-file SHA-256 ownership (`Manifest v2`) so `install_to_vu.ps1 -Uninstall` restores or preserves user files cleanly.

### Option B — Manual Installation
1. Copy `dxgi.dll`, `bf3_dlss12_worker_x64.exe`, and `bf3_ssaa.ini` next to `vu.exe` in your Venice Unleashed client folder.
2. Copy an official signed 64-bit `nvngx_dlss.dll` (`v310.x+`) into the same folder next to `vu.exe`.
3. Put these lines in your *Battlefield 3* `user.cfg` so Frostbite feeds unblurred frames into Pre-HUD DLAA:
   ```ini
   WorldRender.FxaaEnable 0
   WorldRender.MotionBlurEnable 0
   ShaderSystem.DxTransparencySupersamplingEnable 1
   WorldRender.SpotLightShadowmapResolution 2048
   ```

---

## Building From Source

Requires Visual Studio 2019 or 2022 (Community / Build Tools) with the **Desktop development with C++** workload (Windows 10/11 SDK, x86 + x64 MSVC compilers). Zero external SDK downloads are required.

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
| `DlssLdrSrgbInput` | `1` | `1` = Feed post-tonemap perceptual sRGB `[0, 1]` into DLSS LDR mode (*NVIDIA DLSS Guide §3.1.2*) and decode to linear before CAS; `0` = Feed linear `[0, 1]` directly. |
| `NearWeaponAttenuation` | `1` | `1` = Enable `< 0.52 m` fallback MV attenuation when a pass shares `[0, 1]` depth without a split `[0, 0.15]` 1P weapon viewport; `0` = Disable fallback heuristic. |
| `CasSharpness` | `0.25` | Pre-HUD AMD FidelityFX Contrast Adaptive Sharpening (`0.00` ~ `1.00`). |
| `OsdMode` | `0` | `0` = Hidden (zero idle telemetry overhead), `1` = Top-Center telemetry bar, `2` = Top-Right telemetry bar. |
| `NvDlssIndicator` | `0` | `1` = Enable official NVIDIA `nvngx_dlss.dll` diagnostic watermark (`F7`). |
| `ExposeVirtualResolutions` | `0` | `0` = Native `1.00x` Exclusive Fullscreen (`240Hz+`). Set `1` to unlock `>Native` virtual resolutions (`1.25x` ~ `2.00x` Flip-Model `Super-DLAA` + 5-tap Catmull-Rom downsampling). |
| `HideOutputlessAdapters` | `1` | Hides virtual/software & secondary headless compute GPUs to prevent Video Options freeze while preserving MUX-less Optimus dGPUs. |
| `SanitizeModeList` | `1` | Deduplicates DXGI scaling modes to prevent Video Options `AppHangB1` hang. |

---

## 简体中文说明

**`bf3-vu-dx12-dlss4-dlaa` (`v3.1.6`)** 是专为《战地 3》（**Venice Unleashed**）打造的原版引擎级 **64 位原生 DirectX 12 `DLSS 4 Transformer (Preset K) DLAA`** 渲染桥接套件：

- **突破 32 位限制的显存零拷贝直通（`IPC ABI v6`）**：通过 `SHARED_NTHANDLE` 与双共享硬件围栏 `ID3D12Fence`，将 32 位 D3D11 游戏的 Pre-HUD 画面、中心深度与相机重投影运动矢量零拷贝直通至后台无窗口 64 位 D3D12 伴生进程（worker 显式从 `System32` 加载 `dxgi.dll` / `d3d12.dll` 杜绝同目录位数干扰；RTX 5090 `1080p` 下 DLSS Tensor Core GPU 核耗时约 **`~0.31 ms`**；启动、切分辨率、`F7` 重启与异常崩溃恢复均为异步非阻塞，过渡帧无缝回退进程内 `Pre-HUD MV-TAA`）。
- **符合 NVIDIA LDR 规范的色彩链路 + 寒霜 2 `Pre-HUD` 无损剥离**：默认按 NVIDIA《DLSS Programming Guide §3.1.2》向 `IsHDR=0` 的 DLSS 提供 Tonemap 后的感知空间 `sRGB [0, 1]` 并在进入线性 FidelityFX CAS 前解码（可在 `bf3_ssaa.ini` 切换 `DlssLdrSrgbInput=1/0` 对比）；CPU 端以 **FP64 双精度**计算无抖动相机逆重投影矩阵（消除大图远原点单精度矩阵求逆抖动），在一切原生 Scaleform HUD、3D 标牌、VEXT UI 与 `F12` WebUI 绘制**之前**完成重建，准星与文字保持 **100% 原生像素级锐利**。（注：2011 年寒霜 2 无原生逐物体骨骼速度缓冲，MV 重建静态世界相机运动，动态目标依托 DLSS 4 Transformer 原生分辨率注意力反鬼影掩码处理。）
- **兼容混合显卡笔记本的「选项 -> 影像」防卡死护盾**：自动屏蔽虚拟显卡与多余无头计算副卡并去重 DXGI 显示模式，同时完整保留无独显直连（Optimus）笔记本上的无输出口独立显卡。
- **游戏内快捷键**：
  - **`F7`**：异步重启伴生进程开关 **NVIDIA 官方签名 `nvngx_dlss.dll` 内置开发者水印**（`__NGX_SHOW_INDICATOR=1024`，零注册表写入）。
  - **`F8`**：默认隐藏（零后台轮询开销），按键循环切换 `隐藏 -> 正上方常驻 -> 右上角常驻`（显示 `FPS`、`1% Low`、基于硬件 Timestamp + Fence 队列深度的**渲染管线延迟估计 `LAT`**、后台独立线程 `nvml.dll` 遥测及 `DLAA-K` GPU 耗时）。
  - **`F10`**：实时循环对比 `DLAA-DX12 [默认] -> 进程内 MV-TAA -> 边缘 SMAA -> 纯 CAS -> 原图直通`。
  - **`F11`**：防误触两段式锐化调节（按第 1 次仅高亮查看，2.8 秒内再按第 2 次切换 `0% / 25% / 45% / 65%`）。

---

## Security & Transparency

This project is an open-source client-side graphics enhancement suite for *Battlefield 3* running through **Venice Unleashed**:

- **Technical Architecture**: Uses a 32-bit `dxgi.dll` proxy (Direct3D 11 + Frostbite 2 camera/Pre-HUD integration) paired with a local 64-bit `bf3_dlss12_worker_x64.exe` companion process (native Direct3D 12 + NVIDIA DLSS 4) over shared GPU NT-handle textures, hardware fences, and 256-byte shared memory (`IPC ABI v6`). Zero network activity and zero Windows Registry modifications are performed.
- **Verifiable Cloud Builds**: Official release archives (`v3.1.2+`) are compiled directly on GitHub-hosted Windows runners via [`.github/workflows/build.yml`](.github/workflows/build.yml) with public build logs, `SHA256SUMS.txt` checksums, and **GitHub Artifact Attestations**:
  ```powershell
  gh attestation verify .\bf3-vu-dx12-dlss4-dlaa-v3.1.6-win.zip --repo l-117/bf3-vu-dx12-dlss4-dlaa
  ```
- **Clean Uninstallation & Security Policy**: Run `powershell -ExecutionPolicy Bypass -File .\install_to_vu.ps1 -Uninstall` (which verifies per-file SHA-256 ownership in `.bf3_dlss_install_manifest.json` (`Manifest v2`) to remove unmodified mod files, restore pre-existing files from `.bf3_dlss_backup/`, and preserve any files later upgraded or edited by the user). See **[SECURITY.md](SECURITY.md)** for manual uninstallation details, build-provenance verification steps, and vulnerability reporting guidelines.

---

## License & Disclaimer

- Source code in this repository is licensed under the **[MIT License](LICENSE)**.
- Not affiliated with Electronic Arts, DICE, the Venice Unleashed team, or NVIDIA Corporation. No proprietary EA, Venice Unleashed, or NVIDIA (`nvngx_dlss.dll`) binaries are distributed in this repository.
