param(
    [string]$VuDir = "",
    [string]$Bf3GameDir = "",
    [switch]$ForceReplaceDlss,
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"

function Get-ValidatedX64SignedDlssInfo {
    param([string]$FilePath)
    if ([string]::IsNullOrWhiteSpace($FilePath) -or -not (Test-Path -LiteralPath $FilePath)) {
        return $null
    }
    try {
        $fs = [System.IO.File]::OpenRead($FilePath)
        try {
            if ($fs.Length -lt 4096) { return $null }
            $br = New-Object System.IO.BinaryReader($fs)
            if ($br.ReadUInt16() -ne 0x5A4D) { return $null }
            $fs.Position = 0x3C
            $peOff = $br.ReadInt32()
            if ($peOff -lt 64 -or ($peOff + 6) -ge $fs.Length) { return $null }
            $fs.Position = $peOff
            if ($br.ReadUInt32() -ne 0x00004550) { return $null }
            $machine = $br.ReadUInt16()
            if ($machine -ne 0x8664) { return $null } # Must be 64-bit PE32+ (AMD64)
        } finally {
            $fs.Close()
        }
        $sig = Get-AuthenticodeSignature -LiteralPath $FilePath
        if (-not $sig -or $sig.Status -ne "Valid") {
            return $null
        }
        $item = Get-Item -LiteralPath $FilePath
        $rawVer = $item.VersionInfo.FileVersionRaw
        if (-not $rawVer) { return $null }
        return [PSCustomObject]@{
            FullName    = $item.FullName
            VersionRaw  = [version]$rawVer
            VersionText = $item.VersionInfo.FileVersion
        }
    } catch {
        return $null
    }
}

# 1. Auto-discover Venice Unleashed directory if not provided
if ([string]::IsNullOrWhiteSpace($VuDir)) {
    $candidates = @(
        (Join-Path $env:LOCALAPPDATA "VeniceUnleashed\client"),
        (Join-Path $env:LOCALAPPDATA "VeniceUnleashed")
    )
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c "vu.exe")) {
            $VuDir = $c
            break
        }
    }
}

if ([string]::IsNullOrWhiteSpace($VuDir) -or -not (Test-Path (Join-Path $VuDir "vu.exe"))) {
    throw "Could not auto-detect VeniceUnleashed folder containing vu.exe. Please pass -VuDir `"<path-to-VeniceUnleashed>`"."
}

$manifestPath = Join-Path $VuDir ".bf3_dlss_install_manifest.json"
$prevManifest = $null
if (Test-Path -LiteralPath $manifestPath) {
    try {
        $prevManifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        $prevManifest = $null
    }
}

$dxgiDst = Join-Path $VuDir "dxgi.dll"
$workerDst = Join-Path $VuDir "bf3_dlss12_worker_x64.exe"
$iniDst = Join-Path $VuDir "bf3_ssaa.ini"
$ngxDst = Join-Path $VuDir "nvngx_dlss.dll"
$ngxBak = "$ngxDst.bak"

# Handle clean ownership-aware uninstallation (-Uninstall)
if ($Uninstall) {
    Write-Host "[1/2] Removing BF3/VU DX12 DLSS 4 DLAA mod binaries from $VuDir..." -ForegroundColor Cyan
    foreach ($f in @($dxgiDst, $workerDst, (Join-Path $VuDir "bf3_ssaa.log"), (Join-Path $VuDir "bf3_dlss12_worker.log"))) {
        if (Test-Path -LiteralPath $f) {
            Remove-Item -LiteralPath $f -Force
            Write-Host "      Removed $(Split-Path $f -Leaf)" -ForegroundColor Green
        }
    }
    if ((Test-Path -LiteralPath $iniDst) -and (-not $prevManifest -or $prevManifest.iniCreatedByInstaller -eq $true)) {
        Remove-Item -LiteralPath $iniDst -Force
        Write-Host "      Removed bf3_ssaa.ini" -ForegroundColor Green
    } elseif (Test-Path -LiteralPath $iniDst) {
        Write-Host "      Preserved user-owned bf3_ssaa.ini" -ForegroundColor Yellow
    }

    Write-Host "[2/2] Restoring nvngx_dlss.dll ownership state..." -ForegroundColor Cyan
    $ngxOwnership = if ($prevManifest -and $prevManifest.ngxAction) { [string]$prevManifest.ngxAction } else { "" }
    if ($ngxOwnership -eq "replaced_with_backup" -or (Test-Path -LiteralPath $ngxBak)) {
        if (Test-Path -LiteralPath $ngxBak) {
            Move-Item -LiteralPath $ngxBak -Destination $ngxDst -Force
            Write-Host "      Restored original pre-install nvngx_dlss.dll from nvngx_dlss.dll.bak" -ForegroundColor Green
        }
    } elseif ($ngxOwnership -eq "installed_new") {
        if (Test-Path -LiteralPath $ngxDst) {
            Remove-Item -LiteralPath $ngxDst -Force
            Write-Host "      Removed installer-extracted nvngx_dlss.dll" -ForegroundColor Green
        }
    } elseif (Test-Path -LiteralPath $ngxDst) {
        Write-Host "      Preserved pre-existing user nvngx_dlss.dll (not installed by this script)" -ForegroundColor Yellow
    }

    if (Test-Path -LiteralPath $manifestPath) {
        Remove-Item -LiteralPath $manifestPath -Force
    }
    Write-Host "`n[DONE] Clean uninstallation complete." -ForegroundColor Green
    return
}

# 2. Resolve source binaries (works from repo root after build.bat OR extracted release zip)
$srcRoot = $PSScriptRoot
$binDir = if (Test-Path (Join-Path $srcRoot "dxgi.dll")) {
    $srcRoot
} elseif (Test-Path (Join-Path $srcRoot "dist\dxgi.dll")) {
    Join-Path $srcRoot "dist"
} else {
    throw "Could not find dxgi.dll. Run build.bat first or run install_to_vu.ps1 from an extracted release archive."
}

Write-Host "[1/3] Installing dxgi.dll & bf3_dlss12_worker_x64.exe (IPC ABI v6, rollback-protected) -> $VuDir" -ForegroundColor Cyan
$dxgiSrc = Join-Path $binDir "dxgi.dll"
$workerSrc = Join-Path $binDir "bf3_dlss12_worker_x64.exe"
foreach ($reqSrc in @($dxgiSrc, $workerSrc)) {
    if (-not (Test-Path -LiteralPath $reqSrc) -or (Get-Item -LiteralPath $reqSrc).Length -lt 4096) {
        throw "Required binary is missing or incomplete: $reqSrc"
    }
}

$dxgiTmpBak = "$dxgiDst.install_bak"
$workerTmpBak = "$workerDst.install_bak"
$hadDxgi = Test-Path -LiteralPath $dxgiDst
$hadWorker = Test-Path -LiteralPath $workerDst

$installCommitted = $false
$dxgiTouched = $false
$workerTouched = $false
$dxgiRestored = $true
$workerRestored = $true
$origDxgiSha = ""
$origWorkerSha = ""
$manualRecoveryHints = @()

try {
    if ($hadDxgi) {
        Copy-Item -LiteralPath $dxgiDst -Destination $dxgiTmpBak -Force
        $origDxgiSha = (Get-FileHash -LiteralPath $dxgiTmpBak -Algorithm SHA256).Hash
    }
    if ($hadWorker) {
        Copy-Item -LiteralPath $workerDst -Destination $workerTmpBak -Force
        $origWorkerSha = (Get-FileHash -LiteralPath $workerTmpBak -Algorithm SHA256).Hash
    }

    $dxgiTouched = $true
    $dxgiRestored = $false
    Copy-Item -LiteralPath $dxgiSrc -Destination $dxgiDst -Force

    $workerTouched = $true
    $workerRestored = $false
    Copy-Item -LiteralPath $workerSrc -Destination $workerDst -Force

    $installCommitted = $true
} catch {
    $copyErr = $_
    if (-not $dxgiTouched) {
        $dxgiRestored = $true
    } elseif ($hadDxgi) {
        try {
            $curSha = if (Test-Path -LiteralPath $dxgiDst) { (Get-FileHash -LiteralPath $dxgiDst -Algorithm SHA256 -ErrorAction SilentlyContinue).Hash } else { "" }
            if ($origDxgiSha -and $curSha -eq $origDxgiSha) {
                $dxgiRestored = $true
            } elseif (Test-Path -LiteralPath $dxgiTmpBak) {
                Copy-Item -LiteralPath $dxgiTmpBak -Destination $dxgiDst -Force
                $dxgiRestored = $true
            }
        } catch {
            $dxgiRestored = $false
            $manualRecoveryHints += "Restore '$dxgiTmpBak' -> '$dxgiDst' ($($_.Exception.Message))"
        }
    } else {
        try {
            if (Test-Path -LiteralPath $dxgiDst) {
                Remove-Item -LiteralPath $dxgiDst -Force -ErrorAction Stop
            }
            $dxgiRestored = $true
        } catch {
            $dxgiRestored = $false
            $manualRecoveryHints += "Delete partially copied '$dxgiDst' ($($_.Exception.Message))"
        }
    }

    if (-not $workerTouched) {
        $workerRestored = $true
    } elseif ($hadWorker) {
        try {
            $curWorkerSha = if (Test-Path -LiteralPath $workerDst) { (Get-FileHash -LiteralPath $workerDst -Algorithm SHA256 -ErrorAction SilentlyContinue).Hash } else { "" }
            if ($origWorkerSha -and $curWorkerSha -eq $origWorkerSha) {
                $workerRestored = $true
            } elseif (Test-Path -LiteralPath $workerTmpBak) {
                Copy-Item -LiteralPath $workerTmpBak -Destination $workerDst -Force
                $workerRestored = $true
            }
        } catch {
            $workerRestored = $false
            $manualRecoveryHints += "Restore '$workerTmpBak' -> '$workerDst' ($($_.Exception.Message))"
        }
    } else {
        try {
            if (Test-Path -LiteralPath $workerDst) {
                Remove-Item -LiteralPath $workerDst -Force -ErrorAction Stop
            }
            $workerRestored = $true
        } catch {
            $workerRestored = $false
            $manualRecoveryHints += "Delete partially copied '$workerDst' ($($_.Exception.Message))"
        }
    }

    if ($dxgiRestored -and $workerRestored) {
        throw "Failed to update dxgi.dll and bf3_dlss12_worker_x64.exe together; successfully rolled back previous files. Close vu.exe / bf3.exe if running and retry. Details: $($copyErr.Exception.Message)"
    } else {
        $hintText = $manualRecoveryHints -join "; "
        throw "CRITICAL: Update failed AND automatic rollback was incomplete (backup files preserved on disk!). Close vu.exe / bf3.exe and manually recover: $hintText. Original error: $($copyErr.Exception.Message)"
    }
} finally {
    if ($installCommitted -or $dxgiRestored) {
        if (Test-Path -LiteralPath $dxgiTmpBak) { Remove-Item -LiteralPath $dxgiTmpBak -Force -ErrorAction SilentlyContinue }
    }
    if ($installCommitted -or $workerRestored) {
        if (Test-Path -LiteralPath $workerTmpBak) { Remove-Item -LiteralPath $workerTmpBak -Force -ErrorAction SilentlyContinue }
    }
}

$iniSrc = if (Test-Path (Join-Path $binDir "bf3_ssaa.ini")) { Join-Path $binDir "bf3_ssaa.ini" } else { Join-Path $srcRoot "config\bf3_ssaa.ini" }
$iniCreatedByInstaller = if ($prevManifest -and $null -ne $prevManifest.iniCreatedByInstaller) { [bool]$prevManifest.iniCreatedByInstaller } else { $false }
if (-not (Test-Path -LiteralPath $iniDst)) {
    Copy-Item -LiteralPath $iniSrc -Destination $iniDst -Force
    $iniCreatedByInstaller = $true
    Write-Host "      Created default bf3_ssaa.ini" -ForegroundColor Green
} else {
    Write-Host "      Preserved existing bf3_ssaa.ini" -ForegroundColor Yellow
}

# 3. Locate official signed 64-bit nvngx_dlss.dll from local NVIDIA Driver NGX cache (never downgrade a newer valid target DLL)
$hadNgxBefore = Test-Path -LiteralPath $ngxDst
$existingInfo = Get-ValidatedX64SignedDlssInfo -FilePath $ngxDst
$prevNgxAction = if ($prevManifest -and $prevManifest.ngxAction) { [string]$prevManifest.ngxAction } else { "" }

$validatedNgx = @()
$ngxSearchRoots = @(
    "C:\ProgramData\NVIDIA\NGX\models\dlss\versions",
    "C:\Windows\System32\DriverStore\FileRepository"
)

if (Test-Path -LiteralPath $ngxSearchRoots[0]) {
    $validatedNgx = @(
        Get-ChildItem -Path $ngxSearchRoots[0] -Recurse -File -Include "*_E658700.bin","nvngx_dlss.dll" -ErrorAction SilentlyContinue |
            ForEach-Object { Get-ValidatedX64SignedDlssInfo -FilePath $_.FullName } |
            Where-Object { $_ -ne $null }
    )
}
if ($validatedNgx.Count -eq 0 -and (Test-Path -LiteralPath $ngxSearchRoots[1])) {
    $validatedNgx = @(
        Get-ChildItem -Path $ngxSearchRoots[1] -Recurse -File -Filter "nvngx_dlss.dll" -ErrorAction SilentlyContinue |
            ForEach-Object { Get-ValidatedX64SignedDlssInfo -FilePath $_.FullName } |
            Where-Object { $_ -ne $null }
    )
}

$bestNgx = $validatedNgx |
    Sort-Object VersionRaw -Descending |
    Select-Object -First 1

$ngxAction = if ($prevNgxAction) { $prevNgxAction } elseif ($hadNgxBefore) { "preserved_user_dll" } else { "none" }

Write-Host "[2/3] Checking NVIDIA official signed DLSS runtime (nvngx_dlss.dll)..." -ForegroundColor Cyan
if ($existingInfo -and -not $ForceReplaceDlss -and (-not $bestNgx -or $existingInfo.VersionRaw -ge $bestNgx.VersionRaw)) {
    if (-not $prevNgxAction) { $ngxAction = "preserved_user_dll" }
    Write-Host ("      Preserved existing signed x64 nvngx_dlss.dll v{0} (>= local driver cache)" -f $existingInfo.VersionRaw) -ForegroundColor Green
} elseif ($bestNgx) {
    if ($hadNgxBefore) {
        if ($prevNgxAction -eq "installed_new") {
            Copy-Item -LiteralPath $bestNgx.FullName -Destination $ngxDst -Force
            $ngxAction = "installed_new"
            Write-Host ("      Updated installer-managed nvngx_dlss.dll -> v{0}" -f $bestNgx.VersionRaw) -ForegroundColor Green
        } else {
            if (-not (Test-Path -LiteralPath $ngxBak)) {
                Copy-Item -LiteralPath $ngxDst -Destination $ngxBak -Force
            }
            $oldLabel = if ($existingInfo) { "v$($existingInfo.VersionRaw)" } else { "unverified/invalid" }
            Copy-Item -LiteralPath $bestNgx.FullName -Destination $ngxDst -Force
            $ngxAction = "replaced_with_backup"
            Write-Host ("      Updated nvngx_dlss.dll ({0} -> v{1}, original user backup preserved at nvngx_dlss.dll.bak)" -f $oldLabel, $bestNgx.VersionRaw) -ForegroundColor Green
        }
    } else {
        Copy-Item -LiteralPath $bestNgx.FullName -Destination $ngxDst -Force
        $ngxAction = "installed_new"
        Write-Host ("      Extracted signed x64 NVIDIA DLSS runtime v{0} from local driver store ({1})" -f $bestNgx.VersionRaw, $bestNgx.FullName) -ForegroundColor Green
    }
} elseif ($hadNgxBefore) {
    if (-not $prevNgxAction) { $ngxAction = "preserved_user_dll" }
    Write-Host "      [WARN] Existing nvngx_dlss.dll kept, but could not verify x64 Authenticode signature; ensure a signed 64-bit v310+ nvngx_dlss.dll is present." -ForegroundColor Yellow
} else {
    $ngxAction = "none"
    Write-Host "      [WARN] Could not auto-locate nvngx_dlss.dll in local NVIDIA NGX cache. Copy a signed 64-bit nvngx_dlss.dll (v310+ recommended for DLSS 4 Preset K) next to vu.exe." -ForegroundColor Yellow
}

$manifestObj = [ordered]@{
    schemaVersion         = 1
    modVersion            = "v3.1.3"
    iniCreatedByInstaller = $iniCreatedByInstaller
    ngxAction             = $ngxAction
} | ConvertTo-Json
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText($manifestPath, $manifestObj, $utf8NoBom)

# 4. Optional user.cfg placement for disabling Frostbite post-FXAA & Motion Blur
if (-not [string]::IsNullOrWhiteSpace($Bf3GameDir) -and (Test-Path (Join-Path $Bf3GameDir "bf3.exe"))) {
    $cfgDst = Join-Path $Bf3GameDir "user.cfg"
    $cfgSrc = if (Test-Path (Join-Path $binDir "user.cfg")) { Join-Path $binDir "user.cfg" } else { Join-Path $srcRoot "config\user.cfg" }
    if (-not (Test-Path $cfgDst)) {
        Copy-Item $cfgSrc $cfgDst -Force
        Write-Host "[3/3] Installed recommended user.cfg (disables blurry FXAA & Motion Blur) -> $cfgDst" -ForegroundColor Green
    } else {
        Write-Host "[3/3] Existing user.cfg found at $cfgDst (ensure WorldRender.FxaaEnable 0 & WorldRender.MotionBlurEnable 0 are set)." -ForegroundColor Yellow
    }
} else {
    Write-Host "[3/3] Tip: Add 'WorldRender.FxaaEnable 0' and 'WorldRender.MotionBlurEnable 0' to your Battlefield 3 user.cfg for crispest Pre-HUD DLAA input." -ForegroundColor Cyan
}

Write-Host "`n[DONE] BF3/VU v3.1.3 Native DX12 DLSS 4 Transformer DLAA installed! (Run with -Uninstall to revert cleanly.) In-game hotkeys: F7 (NVIDIA Watermark), F8 (Telemetry Bar), F10 (AA Mode), F11 (CAS Sharpness)." -ForegroundColor Green
