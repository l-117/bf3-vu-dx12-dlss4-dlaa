param(
    [string]$VuDir = "",
    [string]$Bf3GameDir = "",
    [switch]$ForceReplaceDlss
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

# 1. Resolve source binaries (works from repo root after build.bat OR extracted release zip)
$srcRoot = $PSScriptRoot
$binDir = if (Test-Path (Join-Path $srcRoot "dxgi.dll")) {
    $srcRoot
} elseif (Test-Path (Join-Path $srcRoot "dist\dxgi.dll")) {
    Join-Path $srcRoot "dist"
} else {
    throw "Could not find dxgi.dll. Run build.bat first or run install_to_vu.ps1 from an extracted release archive."
}

# 2. Auto-discover Venice Unleashed directory if not provided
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

Write-Host "[1/3] Installing dxgi.dll & bf3_dlss12_worker_x64.exe (IPC ABI v6) -> $VuDir" -ForegroundColor Cyan
$dxgiSrc = Join-Path $binDir "dxgi.dll"
$workerSrc = Join-Path $binDir "bf3_dlss12_worker_x64.exe"
foreach ($reqSrc in @($dxgiSrc, $workerSrc)) {
    if (-not (Test-Path -LiteralPath $reqSrc) -or (Get-Item -LiteralPath $reqSrc).Length -lt 4096) {
        throw "Required binary is missing or incomplete: $reqSrc"
    }
}

$dxgiDst = Join-Path $VuDir "dxgi.dll"
$workerDst = Join-Path $VuDir "bf3_dlss12_worker_x64.exe"
$dxgiTmpBak = "$dxgiDst.install_bak"
$workerTmpBak = "$workerDst.install_bak"
$hadDxgi = Test-Path -LiteralPath $dxgiDst
$hadWorker = Test-Path -LiteralPath $workerDst

if ($hadDxgi) { Copy-Item -LiteralPath $dxgiDst -Destination $dxgiTmpBak -Force }
if ($hadWorker) { Copy-Item -LiteralPath $workerDst -Destination $workerTmpBak -Force }

try {
    Copy-Item -LiteralPath $dxgiSrc -Destination $dxgiDst -Force
    Copy-Item -LiteralPath $workerSrc -Destination $workerDst -Force
} catch {
    $copyErr = $_
    try {
        if ($hadDxgi -and (Test-Path -LiteralPath $dxgiTmpBak)) {
            Copy-Item -LiteralPath $dxgiTmpBak -Destination $dxgiDst -Force
        } elseif (-not $hadDxgi -and (Test-Path -LiteralPath $dxgiDst)) {
            Remove-Item -LiteralPath $dxgiDst -Force -ErrorAction SilentlyContinue
        }
        if ($hadWorker -and (Test-Path -LiteralPath $workerTmpBak)) {
            Copy-Item -LiteralPath $workerTmpBak -Destination $workerDst -Force
        } elseif (-not $hadWorker -and (Test-Path -LiteralPath $workerDst)) {
            Remove-Item -LiteralPath $workerDst -Force -ErrorAction SilentlyContinue
        }
    } catch {}
    throw "Failed to update dxgi.dll and bf3_dlss12_worker_x64.exe as an atomic pair (rolled back previous files). Close vu.exe / bf3.exe if running and retry. Details: $($copyErr.Exception.Message)"
} finally {
    if (Test-Path -LiteralPath $dxgiTmpBak) { Remove-Item -LiteralPath $dxgiTmpBak -Force -ErrorAction SilentlyContinue }
    if (Test-Path -LiteralPath $workerTmpBak) { Remove-Item -LiteralPath $workerTmpBak -Force -ErrorAction SilentlyContinue }
}

$iniDst = Join-Path $VuDir "bf3_ssaa.ini"
$iniSrc = if (Test-Path (Join-Path $binDir "bf3_ssaa.ini")) { Join-Path $binDir "bf3_ssaa.ini" } else { Join-Path $srcRoot "config\bf3_ssaa.ini" }
if (-not (Test-Path $iniDst)) {
    Copy-Item $iniSrc $iniDst -Force
    Write-Host "      Created default bf3_ssaa.ini" -ForegroundColor Green
} else {
    Write-Host "      Preserved existing bf3_ssaa.ini" -ForegroundColor Yellow
}

# 3. Locate official signed 64-bit nvngx_dlss.dll from local NVIDIA Driver NGX cache (never downgrade a newer valid target DLL)
$ngxDst = Join-Path $VuDir "nvngx_dlss.dll"
$existingInfo = Get-ValidatedX64SignedDlssInfo -FilePath $ngxDst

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

Write-Host "[2/3] Checking NVIDIA official signed DLSS runtime (nvngx_dlss.dll)..." -ForegroundColor Cyan
if ($existingInfo -and -not $ForceReplaceDlss -and (-not $bestNgx -or $existingInfo.VersionRaw -ge $bestNgx.VersionRaw)) {
    Write-Host ("      Preserved existing signed x64 nvngx_dlss.dll v{0} (>= local driver cache)" -f $existingInfo.VersionRaw) -ForegroundColor Green
} elseif ($bestNgx) {
    if (Test-Path -LiteralPath $ngxDst) {
        $bakPath = "$ngxDst.bak"
        Copy-Item -LiteralPath $ngxDst -Destination $bakPath -Force
        $oldLabel = if ($existingInfo) { "v$($existingInfo.VersionRaw)" } else { "unverified/invalid" }
        Copy-Item -LiteralPath $bestNgx.FullName -Destination $ngxDst -Force
        Write-Host ("      Updated nvngx_dlss.dll ({0} -> v{1}, backup saved to nvngx_dlss.dll.bak)" -f $oldLabel, $bestNgx.VersionRaw) -ForegroundColor Green
    } else {
        Copy-Item -LiteralPath $bestNgx.FullName -Destination $ngxDst -Force
        Write-Host ("      Extracted signed x64 NVIDIA DLSS runtime v{0} from local driver store ({1})" -f $bestNgx.VersionRaw, $bestNgx.FullName) -ForegroundColor Green
    }
} elseif (Test-Path -LiteralPath $ngxDst) {
    Write-Host "      [WARN] Existing nvngx_dlss.dll kept, but could not verify x64 Authenticode signature; ensure a signed 64-bit v310+ nvngx_dlss.dll is present." -ForegroundColor Yellow
} else {
    Write-Host "      [WARN] Could not auto-locate nvngx_dlss.dll in local NVIDIA NGX cache. Copy a signed 64-bit nvngx_dlss.dll (v310+ recommended for DLSS 4 Preset K) next to vu.exe." -ForegroundColor Yellow
}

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

Write-Host "`n[DONE] BF3/VU v3.1.2 Native DX12 DLSS 4 Transformer DLAA installed! In-game hotkeys: F7 (NVIDIA Watermark), F8 (Telemetry Bar), F10 (AA Mode), F11 (CAS Sharpness)." -ForegroundColor Green
