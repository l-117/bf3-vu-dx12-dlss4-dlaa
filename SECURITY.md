# Security & Build Transparency Policy

## Scope & Technical Purpose

`bf3-vu-dx12-dlss4-dlaa` is an open-source client-side graphics enhancement suite for *Battlefield 3* running on **Venice Unleashed (`vu.exe`)**. Its sole purpose is bridging 32-bit DirectX 11 scene rendering into 64-bit native DirectX 12 **NVIDIA DLSS 4 Transformer (`Preset K`) DLAA** while keeping the native Scaleform HUD sharp.

Because low-level graphics mods use techniques that can look opaque in binary-only distributions, every component in this project is open-source, auditable, and built transparently:

- **32-bit DXGI Proxy (`dxgi.dll`)**: Loaded from the Venice Unleashed client folder to forward standard DXGI exports to `C:\Windows\System32\dxgi.dll`, hook D3D11 SwapChain/Context presentation and Frostbite 2's `RenderView::updateMatrices` + `vu-core` `orig_UiDrawHud` Pre-HUD boundary, and share GPU textures via NT handles (`D3D11_RESOURCE_MISC_SHARED_NTHANDLE`).
- **64-bit Companion Worker (`bf3_dlss12_worker_x64.exe`)**: Spawned locally by `dxgi.dll` inside a Win32 Job Object (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`) to invoke NVIDIA's official 64-bit NGX DirectX 12 interface (`_nvngx.dll` / `nvngx_dlss.dll`) and optional `System32\nvml.dll` GPU telemetry.
- **Zero Network Activity & Zero Registry Edits**: Neither `dxgi.dll` nor `bf3_dlss12_worker_x64.exe` opens network sockets, performs outbound HTTP requests, installs drivers/services, or modifies the Windows Registry (even the `F7` official NVIDIA DLSS indicator uses per-process `__NGX_SHOW_INDICATOR=1024` environment injection).
- **No Redistribution of Proprietary Binaries**: No EA, Venice Unleashed, or NVIDIA (`nvngx_dlss.dll`) binaries are stored in this repository or packaged in release archives. `install_to_vu.ps1` locates an official **Microsoft/NVIDIA Authenticode-signed 64-bit `nvngx_dlss.dll`** already installed on the user's machine by the NVIDIA display driver.

## Verifying Release Provenance

Starting with **`v3.1.2`**, official release archives are compiled directly on **GitHub-hosted Windows runners** via [`.github/workflows/build.yml`](.github/workflows/build.yml) with public build logs, `SHA256SUMS.txt`, and **GitHub Artifact Attestations** (SLSA build provenance):

1. **Verify GitHub Artifact Attestation** (proves the `.zip` was built directly from this repository on GitHub Actions):
   ```powershell
   gh attestation verify .\bf3-vu-dx12-dlss4-dlaa-v3.1.6-win.zip --repo l-117/bf3-vu-dx12-dlss4-dlaa
   ```
2. **Verify SHA-256 Checksum**:
   ```powershell
   Get-FileHash .\bf3-vu-dx12-dlss4-dlaa-v3.1.6-win.zip -Algorithm SHA256
   ```
   Compare the output against `SHA256SUMS.txt` attached to the GitHub Release (and printed in the GitHub Actions build log).
3. **Build Locally From Source**:
   You can skip prebuilt binaries altogether and compile both targets locally in seconds using Visual Studio 2019/2022 Build Tools with zero third-party SDK downloads:
   ```bat
   build.bat
   ```

## Clean Uninstallation

This mod makes no system-wide changes and records per-file SHA-256 ownership (`schemaVersion: 2`) in `.bf3_dlss_install_manifest.json` while storing pre-install user backups exclusively inside `.bf3_dlss_backup/`:

- **Automated Ownership-Aware Uninstallation (Recommended)**:
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\install_to_vu.ps1 -VuDir "C:\Path\To\VeniceUnleashed\client" -Uninstall
  ```
  - **Fail-Closed Manifest Protection**: If `.bf3_dlss_install_manifest.json` is missing or corrupted, automatic uninstallation stops without deleting any files so pre-existing third-party mods (`dxgi.dll`) or configs are never touched.
  - **Original Backup Restoration**: Any pre-existing `dxgi.dll` (e.g., ReShade) or older `nvngx_dlss.dll` replaced during installation is SHA-256 verified and restored from its content-addressed immutable backup `.bf3_dlss_backup/<file>.<sha16>.original` (unrelated user `*.bak` files in the game directory are never touched). If an expected backup is missing, uninstallation reports an incomplete status and preserves the manifest.
  - **Post-Install User Modification Protection**: Files newly created by the installer (`nvngx_dlss.dll`, `bf3_ssaa.ini`, optional `Battlefield 3\user.cfg`) are removed only if their SHA-256 still matches `installedSha256`; if you later upgraded `nvngx_dlss.dll` or edited `bf3_ssaa.ini` / `user.cfg`, your modified file is preserved.
  - **Interrupted Transaction Recovery**: If an installation was interrupted by a locked file and rollback could not complete simultaneously, `.bf3_dlss_txn/` preserves the pre-transaction snapshots (blocking accidental overwrite on retry) until you run `.\install_to_vu.ps1 -VuDir "..." -Recover`.
- **Manual Uninstallation**:
  1. Delete `bf3_dlss12_worker_x64.exe`, `bf3_ssaa.log`, `bf3_dlss12_worker.log`, and `.bf3_dlss_install_manifest.json` next to `vu.exe` (plus `bf3_ssaa.ini` and `Battlefield 3\user.cfg` if you want to remove configuration files).
  2. For `dxgi.dll` and `nvngx_dlss.dll`: if `.bf3_dlss_backup\dxgi.dll.*.original` or `.bf3_dlss_backup\nvngx_dlss.dll.*.original` exists, move it back over `dxgi.dll` / `nvngx_dlss.dll` and remove `.bf3_dlss_backup\`; otherwise delete `dxgi.dll` (and `nvngx_dlss.dll` only if it was newly added for this mod).

## Reporting Security Issues

If you discover a security vulnerability, memory-safety bug, or unexpected behavior, please open an issue or report it privately via GitHub's **Report a vulnerability** tab on this repository (`https://github.com/l-117/bf3-vu-dx12-dlss4-dlaa/security/advisories/new`).
