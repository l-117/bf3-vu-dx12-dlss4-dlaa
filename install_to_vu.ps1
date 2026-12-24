param(
    [string]$VuDir = "",
    [string]$Bf3GameDir = "",
    [switch]$ForceReplaceDlss,
    [switch]$Uninstall,
    [switch]$Recover
)

$ErrorActionPreference = "Stop"

if ($Uninstall -and $Recover) {
    throw "Cannot specify -Uninstall and -Recover at the same time."
}

function Get-FileSha256Lower {
    param([string]$FilePath)
    if ([string]::IsNullOrWhiteSpace($FilePath) -or -not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        return $null
    }
    return (Get-FileHash -LiteralPath $FilePath -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Write-JsonUtf8NoBom {
    param(
        [string]$FilePath,
        [object]$InputObject
    )
    $parent = Split-Path -Parent $FilePath
    if ($parent -and -not (Test-Path -LiteralPath $parent)) {
        New-Item -ItemType Directory -Force -Path $parent | Out-Null
    }
    $json = $InputObject | ConvertTo-Json -Depth 8
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($FilePath, $json, $utf8NoBom)
}

function Get-ValidatedX64SignedDlssInfo {
    param([string]$FilePath)
    if ([string]::IsNullOrWhiteSpace($FilePath) -or -not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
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

function Read-ManifestV2Strict {
    param([string]$ManifestPath)
    if (-not (Test-Path -LiteralPath $ManifestPath -PathType Leaf)) {
        return $null
    }
    $raw = Get-Content -LiteralPath $ManifestPath -Raw -Encoding UTF8
    if ([string]::IsNullOrWhiteSpace($raw)) {
        throw "Installation manifest at '$ManifestPath' is empty or corrupted."
    }
    $obj = $null
    try {
        $obj = $raw | ConvertFrom-Json
    } catch {
        throw "Installation manifest at '$ManifestPath' contains invalid JSON: $($_.Exception.Message)"
    }
    if (-not $obj -or $obj.schemaVersion -ne 2 -or -not $obj.files) {
        $verText = if ($obj -and $null -ne $obj.schemaVersion) { [string]$obj.schemaVersion } else { "missing" }
        throw "Unsupported or invalid installation manifest schemaVersion ($verText) at '$ManifestPath'."
    }
    return $obj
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

$VuDir = [System.IO.Path]::GetFullPath($VuDir)
$manifestPath = Join-Path $VuDir ".bf3_dlss_install_manifest.json"
$backupDir    = Join-Path $VuDir ".bf3_dlss_backup"
$txnDir       = Join-Path $VuDir ".bf3_dlss_txn"
$txnJsonPath  = Join-Path $txnDir "txn.json"

$dxgiDst      = Join-Path $VuDir "dxgi.dll"
$workerDst    = Join-Path $VuDir "bf3_dlss12_worker_x64.exe"
$iniDst       = Join-Path $VuDir "bf3_ssaa.ini"
$ngxDst       = Join-Path $VuDir "nvngx_dlss.dll"
$legacyDxgiBak   = "$dxgiDst.install_bak"
$legacyWorkerBak = "$workerDst.install_bak"

$hasPendingTxn = (Test-Path -LiteralPath $txnDir) -or
                 (Test-Path -LiteralPath $legacyDxgiBak) -or
                 (Test-Path -LiteralPath $legacyWorkerBak)

# 2. Handle explicit transaction recovery (-Recover) or block overwriting pending recovery backups
if ($Recover) {
    if (-not $hasPendingTxn) {
        Write-Host "[OK] No incomplete installation transaction found in $VuDir." -ForegroundColor Green
        return
    }
    Write-Host "[1/1] Recovering incomplete installation transaction in $VuDir..." -ForegroundColor Cyan
    $errors = @()

    if (Test-Path -LiteralPath $txnJsonPath -PathType Leaf) {
        $txnObj = Get-Content -LiteralPath $txnJsonPath -Raw -Encoding UTF8 | ConvertFrom-Json
        foreach ($item in $txnObj.items) {
            $dstPath = [string]$item.targetPath
            $existed = [bool]$item.existedBefore
            $expSha  = [string]$item.preTxnSha256
            $bakPath = if ($item.txnBackupName) { Join-Path $txnDir ([string]$item.txnBackupName) } else { "" }

            try {
                if ($existed) {
                    $curSha = Get-FileSha256Lower -FilePath $dstPath
                    if ($curSha -ne $expSha) {
                        if (-not $bakPath -or -not (Test-Path -LiteralPath $bakPath -PathType Leaf)) {
                            throw "Missing transaction backup '$bakPath' for '$dstPath'"
                        }
                        $bakSha = Get-FileSha256Lower -FilePath $bakPath
                        if ($expSha -and $bakSha -ne $expSha) {
                            throw "Transaction backup hash mismatch for '$bakPath' ($bakSha != $expSha)"
                        }
                        Copy-Item -LiteralPath $bakPath -Destination $dstPath -Force
                        $afterSha = Get-FileSha256Lower -FilePath $dstPath
                        if ($expSha -and $afterSha -ne $expSha) {
                            throw "Post-restore hash verification failed for '$dstPath'"
                        }
                        Write-Host "      Restored $dstPath" -ForegroundColor Green
                    }
                } else {
                    if (Test-Path -LiteralPath $dstPath -PathType Leaf) {
                        Remove-Item -LiteralPath $dstPath -Force -ErrorAction Stop
                        Write-Host "      Removed partially installed $dstPath" -ForegroundColor Green
                    }
                }
            } catch {
                $errors += "$dstPath ($($_.Exception.Message))"
            }
        }
        if ($errors.Count -eq 0 -and $txnObj.newOriginalBackups) {
            foreach ($newOrig in $txnObj.newOriginalBackups) {
                $origPath = Join-Path $VuDir ([string]$newOrig)
                if (Test-Path -LiteralPath $origPath -PathType Leaf) {
                    Remove-Item -LiteralPath $origPath -Force -ErrorAction SilentlyContinue
                }
            }
            if ((Test-Path -LiteralPath $backupDir) -and @(Get-ChildItem -LiteralPath $backupDir -Force -ErrorAction SilentlyContinue).Count -eq 0) {
                Remove-Item -LiteralPath $backupDir -Force -ErrorAction SilentlyContinue
            }
        }
    } elseif (-not (Test-Path -LiteralPath $txnDir)) {
        foreach ($pair in @(
            @{ Bak = $legacyDxgiBak;   Dst = $dxgiDst },
            @{ Bak = $legacyWorkerBak; Dst = $workerDst }
        )) {
            if (Test-Path -LiteralPath $pair.Bak -PathType Leaf) {
                try {
                    Copy-Item -LiteralPath $pair.Bak -Destination $pair.Dst -Force
                    Remove-Item -LiteralPath $pair.Bak -Force -ErrorAction Stop
                    Write-Host "      Restored $($pair.Dst) from legacy .install_bak" -ForegroundColor Green
                } catch {
                    $errors += "$($pair.Dst) ($($_.Exception.Message))"
                }
            }
        }
    } else {
        throw "Transaction directory '$txnDir' is missing txn.json; refusing automatic recovery so backup files remain untouched."
    }

    if ($errors.Count -gt 0) {
        throw ("Recovery incomplete (backups preserved in '$txnDir'): " + ($errors -join "; "))
    }
    if (Test-Path -LiteralPath $txnDir) {
        Remove-Item -LiteralPath $txnDir -Recurse -Force
    }
    Write-Host "`n[DONE] Transaction recovery complete." -ForegroundColor Green
    return
}

if ($hasPendingTxn) {
    throw "A previous installation transaction did not complete cleanly and recovery backups are preserved on disk ('$txnDir'). Refusing to overwrite existing recovery backups. Close vu.exe / bf3.exe and run: .\install_to_vu.ps1 -VuDir `"$VuDir`" -Recover"
}

# 3. Handle strict ownership-aware uninstallation (-Uninstall, Manifest v2 required)
if ($Uninstall) {
    if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        throw "No installation manifest found at '$manifestPath'. Automatic uninstallation stopped to protect pre-existing files (such as third-party dxgi.dll, bf3_ssaa.ini, or nvngx_dlss.dll)."
    }
    $manifest = Read-ManifestV2Strict -ManifestPath $manifestPath

    # Pre-flight verification: ensure all required .bf3_dlss_backup/*.original files exist and match SHA-256 before removing anything
    foreach ($prop in $manifest.files.PSObject.Properties) {
        $key   = $prop.Name
        $entry = $prop.Value
        if ([string]$entry.action -eq "replaced_with_backup") {
            $targetPath = if ($entry.targetPath) { [string]$entry.targetPath } else { Join-Path $VuDir $key }
            $instSha    = [string]$entry.installedSha256
            $origSha    = [string]$entry.originalSha256
            $bakRel     = [string]$entry.backupRelPath
            $bakFull    = if ($bakRel) { Join-Path $VuDir ($bakRel -replace '/', '\') } else { "" }
            $curSha     = Get-FileSha256Lower -FilePath $targetPath

            if ($origSha -and $curSha -eq $origSha) {
                continue
            }
            if ($instSha -and $curSha -and $curSha -ne $instSha) {
                continue
            }
            if (-not $bakFull -or -not (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                throw "Uninstallation incomplete (aborted before modifying files; manifest preserved at '$manifestPath'): Original backup '$bakRel' for '$key' is missing."
            }
            $actualBakSha = Get-FileSha256Lower -FilePath $bakFull
            if ($origSha -and $actualBakSha -ne $origSha) {
                throw "Uninstallation incomplete (aborted before modifying files; manifest preserved at '$manifestPath'): Original backup '$bakRel' for '$key' failed SHA-256 verification."
            }
        }
    }

    Write-Host "[1/2] Reverting tracked files in $VuDir using Manifest v2..." -ForegroundColor Cyan
    $uninstallErrors = @()
    $remainingProps  = [ordered]@{}

    foreach ($prop in $manifest.files.PSObject.Properties) {
        $key   = $prop.Name
        $entry = $prop.Value
        $targetPath = if ($entry.targetPath) { [string]$entry.targetPath } else { Join-Path $VuDir $key }
        $action     = [string]$entry.action
        $instSha    = [string]$entry.installedSha256
        $origSha    = [string]$entry.originalSha256
        $bakRel     = [string]$entry.backupRelPath
        $bakFull    = if ($bakRel) { Join-Path $VuDir ($bakRel -replace '/', '\') } else { "" }

        try {
            if ($action -eq "installed_new") {
                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    $curSha = Get-FileSha256Lower -FilePath $targetPath
                    if (-not $instSha) {
                        throw "Manifest entry for '$key' is missing installedSha256"
                    }
                    if ($curSha -eq $instSha) {
                        Remove-Item -LiteralPath $targetPath -Force -ErrorAction Stop
                        Write-Host "      Removed installer-created $key" -ForegroundColor Green
                    } else {
                        Write-Host "      Preserved $key (modified or upgraded by user after installation)" -ForegroundColor Yellow
                    }
                }
            } elseif ($action -eq "replaced_with_backup") {
                if (-not $bakFull -or -not (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                    throw "Original backup '$bakRel' is missing; refusing to claim complete uninstallation"
                }
                $actualBakSha = Get-FileSha256Lower -FilePath $bakFull
                if ($origSha -and $actualBakSha -ne $origSha) {
                    throw "Original backup '$bakRel' failed SHA-256 verification ($actualBakSha != $origSha)"
                }

                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    $curSha = Get-FileSha256Lower -FilePath $targetPath
                    if ($instSha -and $curSha -ne $instSha -and $curSha -ne $origSha) {
                        Write-Host "      Preserved $key (user replaced/upgraded it after installation; original pre-mod backup kept at '$bakRel')" -ForegroundColor Yellow
                        $remainingProps[$key] = $entry
                        continue
                    }
                }

                Copy-Item -LiteralPath $bakFull -Destination $targetPath -Force
                $restoredSha = Get-FileSha256Lower -FilePath $targetPath
                if ($origSha -and $restoredSha -ne $origSha) {
                    throw "Restored file '$targetPath' failed SHA-256 verification"
                }
                Remove-Item -LiteralPath $bakFull -Force -ErrorAction SilentlyContinue
                Write-Host "      Restored original pre-install $key from $bakRel" -ForegroundColor Green
            } elseif ($action -eq "preserved_existing") {
                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    Write-Host "      Preserved pre-existing user file $key" -ForegroundColor Yellow
                }
            } else {
                throw "Unknown manifest file action '$action' for '$key'"
            }
        } catch {
            $uninstallErrors += "$key ($($_.Exception.Message))"
            $remainingProps[$key] = $entry
        }
    }

    Write-Host "[2/2] Cleaning up runtime logs and metadata..." -ForegroundColor Cyan
    foreach ($logFile in @((Join-Path $VuDir "bf3_ssaa.log"), (Join-Path $VuDir "bf3_dlss12_worker.log"))) {
        if (Test-Path -LiteralPath $logFile -PathType Leaf) {
            Remove-Item -LiteralPath $logFile -Force -ErrorAction SilentlyContinue
        }
    }

    if ($uninstallErrors.Count -gt 0) {
        $partialManifest = [ordered]@{
            schemaVersion = 2
            modVersion    = $manifest.modVersion
            files         = $remainingProps
        }
        Write-JsonUtf8NoBom -FilePath $manifestPath -InputObject $partialManifest
        throw ("Uninstallation incomplete (manifest preserved at '$manifestPath'): " + ($uninstallErrors -join "; "))
    }

    if ((Test-Path -LiteralPath $backupDir) -and @(Get-ChildItem -LiteralPath $backupDir -Force -ErrorAction SilentlyContinue).Count -eq 0) {
        Remove-Item -LiteralPath $backupDir -Force -ErrorAction SilentlyContinue
    }
    if ($remainingProps.Count -gt 0) {
        $keptManifest = [ordered]@{
            schemaVersion = 2
            modVersion    = $manifest.modVersion
            files         = $remainingProps
        }
        Write-JsonUtf8NoBom -FilePath $manifestPath -InputObject $keptManifest
        Write-Host "      Note: Kept manifest & original backup in .bf3_dlss_backup for user-upgraded file(s)." -ForegroundColor Yellow
    } else {
        Remove-Item -LiteralPath $manifestPath -Force -ErrorAction Stop
    }

    Write-Host "`n[DONE] Clean uninstallation complete." -ForegroundColor Green
    return
}

# 4. Resolve source binaries (works from repo root after build.bat OR extracted release zip)
$srcRoot = $PSScriptRoot
$binDir = if (Test-Path (Join-Path $srcRoot "dxgi.dll")) {
    $srcRoot
} elseif (Test-Path (Join-Path $srcRoot "dist\dxgi.dll")) {
    Join-Path $srcRoot "dist"
} else {
    throw "Could not find dxgi.dll. Run build.bat first or run install_to_vu.ps1 from an extracted release archive."
}

$dxgiSrc   = Join-Path $binDir "dxgi.dll"
$workerSrc = Join-Path $binDir "bf3_dlss12_worker_x64.exe"
$iniSrc    = if (Test-Path (Join-Path $binDir "bf3_ssaa.ini")) { Join-Path $binDir "bf3_ssaa.ini" } else { Join-Path $srcRoot "config\bf3_ssaa.ini" }
$cfgSrc    = if (Test-Path (Join-Path $binDir "user.cfg")) { Join-Path $binDir "user.cfg" } else { Join-Path $srcRoot "config\user.cfg" }

foreach ($reqSrc in @($dxgiSrc, $workerSrc, $iniSrc)) {
    if (-not (Test-Path -LiteralPath $reqSrc -PathType Leaf)) {
        throw "Required source file is missing: $reqSrc"
    }
}
if ((Get-Item -LiteralPath $dxgiSrc).Length -lt 4096 -or (Get-Item -LiteralPath $workerSrc).Length -lt 4096) {
    throw "Required binary is incomplete (< 4096 bytes) in '$binDir'."
}

# Load existing Manifest v2 if present (ignore/upgrade legacy v1 gracefully on install, fail if corrupt JSON)
$prevManifest = $null
if (Test-Path -LiteralPath $manifestPath -PathType Leaf) {
    $rawPrev = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8
    if (-not [string]::IsNullOrWhiteSpace($rawPrev)) {
        $parsedPrev = $rawPrev | ConvertFrom-Json
        if ($parsedPrev -and $parsedPrev.schemaVersion -eq 2 -and $parsedPrev.files) {
            $prevManifest = $parsedPrev
        }
    }
}

# Pre-scan local NVIDIA NGX driver cache for signed x64 nvngx_dlss.dll before starting transaction
$existingNgxInfo = Get-ValidatedX64SignedDlssInfo -FilePath $ngxDst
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
$bestNgx = $validatedNgx | Sort-Object VersionRaw -Descending | Select-Object -First 1

$shouldWriteNgx = $false
if ($existingNgxInfo -and -not $ForceReplaceDlss -and (-not $bestNgx -or $existingNgxInfo.VersionRaw -ge $bestNgx.VersionRaw)) {
    $shouldWriteNgx = $false
} elseif ($bestNgx) {
    $shouldWriteNgx = $true
}

$hasValidBf3Dir = (-not [string]::IsNullOrWhiteSpace($Bf3GameDir)) -and (Test-Path (Join-Path $Bf3GameDir "bf3.exe"))
$cfgDst = if ($hasValidBf3Dir) { [System.IO.Path]::GetFullPath((Join-Path $Bf3GameDir "user.cfg")) } else { "" }

# 5. Build Transaction Journal (.bf3_dlss_txn) BEFORE modifying any destination file
$txnTargets = @(
    @{ Id = "dxgi";     Path = $dxgiDst },
    @{ Id = "worker";   Path = $workerDst },
    @{ Id = "ini";      Path = $iniDst },
    @{ Id = "ngx";      Path = $ngxDst },
    @{ Id = "manifest"; Path = $manifestPath }
)
if ($cfgDst) {
    $txnTargets += @{ Id = "usercfg"; Path = $cfgDst }
}

$txnCommitted = $false
$allRolledBack = $true
$newOrigBackups = New-Object System.Collections.Generic.List[string]
$txnItems = New-Object System.Collections.Generic.List[object]

New-Item -ItemType Directory -Force -Path $txnDir | Out-Null

try {
    foreach ($t in $txnTargets) {
        $p = [string]$t.Path
        $existed = Test-Path -LiteralPath $p -PathType Leaf
        $sha = ""
        $bakName = ""
        if ($existed) {
            $bakName = "$($t.Id).txn_bak"
            $bakFull = Join-Path $txnDir $bakName
            Copy-Item -LiteralPath $p -Destination $bakFull -Force
            $sha = Get-FileSha256Lower -FilePath $bakFull
        }
        $txnItems.Add([ordered]@{
            id            = [string]$t.Id
            targetPath    = $p
            existedBefore = $existed
            preTxnSha256  = $sha
            txnBackupName = $bakName
        }) | Out-Null
    }

    Write-JsonUtf8NoBom -FilePath $txnJsonPath -InputObject ([ordered]@{
        schemaVersion      = 1
        createdUtc         = [DateTime]::UtcNow.ToString("o")
        items              = $txnItems
        newOriginalBackups = @()
    })

    function Resolve-OwnershipForOverwrite {
        param(
            [string]$Key,
            [string]$DstPath,
            [string]$SrcPath
        )
        $hadBefore = Test-Path -LiteralPath $DstPath -PathType Leaf
        $curDiskSha = if ($hadBefore) { Get-FileSha256Lower -FilePath $DstPath } else { $null }
        $prevEntry = if ($prevManifest -and $prevManifest.files.PSObject.Properties[$Key]) { $prevManifest.files.PSObject.Properties[$Key].Value } else { $null }

        $action = "installed_new"
        $origSha = $null
        $bakRel = $null

        if ($hadBefore) {
            if ($prevEntry -and $prevEntry.installedSha256 -and ($curDiskSha -eq [string]$prevEntry.installedSha256)) {
                # Current file on disk is our own previous mod installation: preserve original pre-mod ownership!
                $action  = [string]$prevEntry.action
                $origSha = $prevEntry.originalSha256
                $bakRel  = $prevEntry.backupRelPath
            } else {
                # Pre-existing user/third-party file (e.g., ReShade dxgi.dll or user nvngx_dlss.dll): archive to .bf3_dlss_backup/
                New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
                $origFileName = "$Key.original"
                $origRelPath  = ".bf3_dlss_backup/$origFileName"
                $origFullPath = Join-Path $backupDir $origFileName
                $alreadyHadOrig = Test-Path -LiteralPath $origFullPath -PathType Leaf
                Copy-Item -LiteralPath $DstPath -Destination $origFullPath -Force
                if (-not $alreadyHadOrig) {
                    $newOrigBackups.Add($origRelPath) | Out-Null
                    Write-JsonUtf8NoBom -FilePath $txnJsonPath -InputObject ([ordered]@{
                        schemaVersion      = 1
                        createdUtc         = [DateTime]::UtcNow.ToString("o")
                        items              = $txnItems
                        newOriginalBackups = @($newOrigBackups)
                    })
                }
                $action  = "replaced_with_backup"
                $origSha = Get-FileSha256Lower -FilePath $origFullPath
                $bakRel  = $origRelPath
            }
        }

        $allRolledBack = $false
        Copy-Item -LiteralPath $SrcPath -Destination $DstPath -Force
        $newSha = Get-FileSha256Lower -FilePath $DstPath

        return [ordered]@{
            action          = $action
            targetPath      = $DstPath
            installedSha256 = $newSha
            originalSha256  = $origSha
            backupRelPath   = $bakRel
        }
    }

    function Resolve-OwnershipForPreserveOrCreate {
        param(
            [string]$Key,
            [string]$DstPath,
            [string]$SrcPath
        )
        $hadBefore = Test-Path -LiteralPath $DstPath -PathType Leaf
        $prevEntry = if ($prevManifest -and $prevManifest.files.PSObject.Properties[$Key]) { $prevManifest.files.PSObject.Properties[$Key].Value } else { $null }

        if (-not $hadBefore) {
            $script:allRolledBack = $false
            Copy-Item -LiteralPath $SrcPath -Destination $DstPath -Force
            return [ordered]@{
                action          = "installed_new"
                targetPath      = $DstPath
                installedSha256 = (Get-FileSha256Lower -FilePath $DstPath)
                originalSha256  = $null
                backupRelPath   = $null
            }
        }

        $curSha = Get-FileSha256Lower -FilePath $DstPath
        if ($prevEntry -and $prevEntry.installedSha256 -and ($curSha -eq [string]$prevEntry.installedSha256)) {
            return [ordered]@{
                action          = [string]$prevEntry.action
                targetPath      = $DstPath
                installedSha256 = [string]$prevEntry.installedSha256
                originalSha256  = $prevEntry.originalSha256
                backupRelPath   = $prevEntry.backupRelPath
            }
        }

        return [ordered]@{
            action          = "preserved_existing"
            targetPath      = $DstPath
            installedSha256 = $null
            originalSha256  = $curSha
            backupRelPath   = $null
        }
    }

    $manifestFiles = [ordered]@{}

    Write-Host "[1/3] Installing dxgi.dll & bf3_dlss12_worker_x64.exe (IPC ABI v6, rollback-protected) -> $VuDir" -ForegroundColor Cyan
    $allRolledBack = $false
    $manifestFiles["dxgi.dll"]                  = Resolve-OwnershipForOverwrite -Key "dxgi.dll" -DstPath $dxgiDst -SrcPath $dxgiSrc
    $manifestFiles["bf3_dlss12_worker_x64.exe"] = Resolve-OwnershipForOverwrite -Key "bf3_dlss12_worker_x64.exe" -DstPath $workerDst -SrcPath $workerSrc

    $hadIniBefore = Test-Path -LiteralPath $iniDst -PathType Leaf
    $manifestFiles["bf3_ssaa.ini"] = Resolve-OwnershipForPreserveOrCreate -Key "bf3_ssaa.ini" -DstPath $iniDst -SrcPath $iniSrc
    if (-not $hadIniBefore) {
        Write-Host "      Created default bf3_ssaa.ini" -ForegroundColor Green
    } else {
        Write-Host "      Preserved existing bf3_ssaa.ini" -ForegroundColor Yellow
    }

    Write-Host "[2/3] Checking NVIDIA official signed DLSS runtime (nvngx_dlss.dll)..." -ForegroundColor Cyan
    $hadNgxBefore = Test-Path -LiteralPath $ngxDst -PathType Leaf
    if ($shouldWriteNgx -and $bestNgx) {
        $ngxEntry = Resolve-OwnershipForOverwrite -Key "nvngx_dlss.dll" -DstPath $ngxDst -SrcPath $bestNgx.FullName
        $manifestFiles["nvngx_dlss.dll"] = $ngxEntry
        if ($hadNgxBefore) {
            if ($ngxEntry.action -eq "replaced_with_backup") {
                $oldLabel = if ($existingNgxInfo) { "v$($existingNgxInfo.VersionRaw)" } else { "unverified/older" }
                Write-Host ("      Updated nvngx_dlss.dll ({0} -> v{1}, original backup archived to {2})" -f $oldLabel, $bestNgx.VersionRaw, $ngxEntry.backupRelPath) -ForegroundColor Green
            } else {
                Write-Host ("      Updated installer-managed nvngx_dlss.dll -> v{0}" -f $bestNgx.VersionRaw) -ForegroundColor Green
            }
        } else {
            Write-Host ("      Extracted signed x64 NVIDIA DLSS runtime v{0} from local driver store ({1})" -f $bestNgx.VersionRaw, $bestNgx.FullName) -ForegroundColor Green
        }
    } elseif ($hadNgxBefore) {
        $curNgxSha = Get-FileSha256Lower -FilePath $ngxDst
        $prevNgx = if ($prevManifest -and $prevManifest.files.PSObject.Properties["nvngx_dlss.dll"]) { $prevManifest.files.PSObject.Properties["nvngx_dlss.dll"].Value } else { $null }
        if ($prevNgx -and $prevNgx.installedSha256 -and ($curNgxSha -eq [string]$prevNgx.installedSha256)) {
            $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                action          = [string]$prevNgx.action
                targetPath      = $ngxDst
                installedSha256 = [string]$prevNgx.installedSha256
                originalSha256  = $prevNgx.originalSha256
                backupRelPath   = $prevNgx.backupRelPath
            }
        } else {
            $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                action          = "preserved_existing"
                targetPath      = $ngxDst
                installedSha256 = $null
                originalSha256  = $curNgxSha
                backupRelPath   = $null
            }
        }
        if ($existingNgxInfo) {
            Write-Host ("      Preserved existing signed x64 nvngx_dlss.dll v{0} (>= local driver cache)" -f $existingNgxInfo.VersionRaw) -ForegroundColor Green
        } else {
            Write-Host "      [WARN] Existing nvngx_dlss.dll kept, but could not verify x64 Authenticode signature; ensure a signed 64-bit v310+ nvngx_dlss.dll is present." -ForegroundColor Yellow
        }
    } else {
        Write-Host "      [WARN] Could not auto-locate nvngx_dlss.dll in local NVIDIA NGX cache. Copy a signed 64-bit nvngx_dlss.dll (v310+ recommended for DLSS 4 Preset K) next to vu.exe." -ForegroundColor Yellow
    }

    if ($cfgDst) {
        $hadCfgBefore = Test-Path -LiteralPath $cfgDst -PathType Leaf
        $manifestFiles["user.cfg"] = Resolve-OwnershipForPreserveOrCreate -Key "user.cfg" -DstPath $cfgDst -SrcPath $cfgSrc
        if (-not $hadCfgBefore) {
            Write-Host "[3/3] Installed recommended user.cfg (disables blurry FXAA & Motion Blur) -> $cfgDst" -ForegroundColor Green
        } else {
            Write-Host "[3/3] Existing user.cfg found at $cfgDst (preserved untouched)." -ForegroundColor Yellow
        }
    } elseif ($prevManifest -and $prevManifest.files.PSObject.Properties["user.cfg"]) {
        $manifestFiles["user.cfg"] = $prevManifest.files.PSObject.Properties["user.cfg"].Value
        Write-Host "[3/3] Tip: Add 'WorldRender.FxaaEnable 0' and 'WorldRender.MotionBlurEnable 0' to your Battlefield 3 user.cfg for crispest Pre-HUD DLAA input." -ForegroundColor Cyan
    } else {
        Write-Host "[3/3] Tip: Add 'WorldRender.FxaaEnable 0' and 'WorldRender.MotionBlurEnable 0' to your Battlefield 3 user.cfg for crispest Pre-HUD DLAA input." -ForegroundColor Cyan
    }

    $manifestV2 = [ordered]@{
        schemaVersion = 2
        modVersion    = "v3.1.4"
        installedUtc  = [DateTime]::UtcNow.ToString("o")
        files         = $manifestFiles
    }
    Write-JsonUtf8NoBom -FilePath $manifestPath -InputObject $manifestV2
    $txnCommitted = $true
} catch {
    $installErr = $_
    $rollbackFailures = @()
    foreach ($item in $txnItems) {
        $dstPath = [string]$item.targetPath
        $existed = [bool]$item.existedBefore
        $expSha  = [string]$item.preTxnSha256
        $bakPath = if ($item.txnBackupName) { Join-Path $txnDir ([string]$item.txnBackupName) } else { "" }

        try {
            if ($existed) {
                $curSha = Get-FileSha256Lower -FilePath $dstPath
                if ($curSha -ne $expSha) {
                    if (-not $bakPath -or -not (Test-Path -LiteralPath $bakPath -PathType Leaf)) {
                        throw "Missing transaction backup '$bakPath'"
                    }
                    Copy-Item -LiteralPath $bakPath -Destination $dstPath -Force
                    $afterSha = Get-FileSha256Lower -FilePath $dstPath
                    if ($expSha -and $afterSha -ne $expSha) {
                        throw "Post-rollback SHA-256 mismatch"
                    }
                }
            } else {
                if (Test-Path -LiteralPath $dstPath -PathType Leaf) {
                    Remove-Item -LiteralPath $dstPath -Force -ErrorAction Stop
                }
            }
        } catch {
            $rollbackFailures += "$dstPath ($($_.Exception.Message))"
        }
    }

    if ($rollbackFailures.Count -eq 0) {
        foreach ($newOrig in $newOrigBackups) {
            $origFull = Join-Path $VuDir ($newOrig -replace '/', '\')
            if (Test-Path -LiteralPath $origFull -PathType Leaf) {
                Remove-Item -LiteralPath $origFull -Force -ErrorAction SilentlyContinue
            }
        }
        if ((Test-Path -LiteralPath $backupDir) -and @(Get-ChildItem -LiteralPath $backupDir -Force -ErrorAction SilentlyContinue).Count -eq 0) {
            Remove-Item -LiteralPath $backupDir -Force -ErrorAction SilentlyContinue
        }
        $allRolledBack = $true
        throw "Failed to complete installation; successfully rolled back all files to their pre-install state. Close vu.exe / bf3.exe if running and retry. Details: $($installErr.Exception.Message)"
    } else {
        $allRolledBack = $false
        $failList = $rollbackFailures -join "; "
        throw "CRITICAL: Installation failed AND automatic rollback was incomplete. Recovery backups are preserved in '$txnDir'. Close vu.exe / bf3.exe and run: .\install_to_vu.ps1 -VuDir `"$VuDir`" -Recover. Failed items: $failList. Original error: $($installErr.Exception.Message)"
    }
} finally {
    if ($txnCommitted -or $allRolledBack) {
        if (Test-Path -LiteralPath $txnDir) {
            Remove-Item -LiteralPath $txnDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

Write-Host "`n[DONE] BF3/VU v3.1.4 Native DX12 DLSS 4 Transformer DLAA installed! (Run with -Uninstall to revert cleanly.) In-game hotkeys: F7 (NVIDIA Watermark), F8 (Telemetry Bar), F10 (AA Mode), F11 (CAS Sharpness)." -ForegroundColor Green
