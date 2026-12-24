param(
    [string]$VuDir = "",
    [string]$Bf3GameDir = "",
    [string]$NgxCacheDir = "",
    [switch]$ForceReplaceDlss,
    [switch]$Uninstall,
    [switch]$Recover
)

$ErrorActionPreference = "Stop"

if ($Uninstall -and $Recover) {
    throw "Cannot specify -Uninstall and -Recover at the same time."
}

# Exact published (dxgi.dll, bf3_dlss12_worker_x64.exe) SHA-256 pairs across official releases v3.1.0 .. v3.1.5
$KnownOfficialBinaryPairs = New-Object System.Collections.Generic.List[object]
foreach ($pair in @(
    @{ Ver = "v3.1.0"; Dxgi = "cb3c649acaf0d8696a737b457fb01f4a8b0b8090fb280419c27659162d369278"; Worker = "83a445f06301f743380eff70fb958bdb241871cfa62e98490b473cb12ee0de60" },
    @{ Ver = "v3.1.1"; Dxgi = "de7da1c9ca884f59477d42949af001b1ad2027423c8421bd6e99bcef518d2f98"; Worker = "6857b11a8dd0dbf9fd82448f473c8923453866790353aa14d1418bae7a1836b2" },
    @{ Ver = "v3.1.2"; Dxgi = "5fcca8f25916c4d4795cf515e2c525fcf5664e489968a58cfc8cf73a1f25261e"; Worker = "cf61cf64faa8008dc89ab35338d3d91b8325beec9fc50dd335058ee277c32f60" },
    @{ Ver = "v3.1.3"; Dxgi = "9fc63f836d71230cbbcdbacc668030b778eeef242f34607965a9ad19531e8eac"; Worker = "f231f748b0c0b755ab22881286a937b939e993283f79496e10f944117b692535" },
    @{ Ver = "v3.1.4"; Dxgi = "0f5534d7af569c0e5f82a54873afc7ae699f1dcf3858735c317370922eef0928"; Worker = "e327ed698bfa4c0877184ab70874769b39dd237ad044b7cb1d73889862adb787" },
    @{ Ver = "v3.1.5"; Dxgi = "6d8a59e13166c6c1571ecdc9e8c55726f1be7b3edcc2b3fab58f142aaa26ff8d"; Worker = "ecf35493de085a6db83e0d85e4db6512303b182a39d0c3d5dbe21860a4960578" }
)) {
    $KnownOfficialBinaryPairs.Add($pair) | Out-Null
}

$KnownOfficialDxgiShas    = New-Object System.Collections.Generic.HashSet[string]
$KnownOfficialWorkerShas  = New-Object System.Collections.Generic.HashSet[string]
foreach ($p in $KnownOfficialBinaryPairs) {
    [void]$KnownOfficialDxgiShas.Add([string]$p.Dxgi)
    [void]$KnownOfficialWorkerShas.Add([string]$p.Worker)
}

$KnownOfficialIniShas = New-Object System.Collections.Generic.HashSet[string]
foreach ($h in @(
    "521f52ab6b67081deece4e5118ee4abc02e113bdd1b057267938a3e5f6604732",
    "6584607a242b5588f1a8696dd0d8e769175022b801e337953daf896b55a368d8",
    "ac14a835287930576167bd8b35ce5b828e57602f167cf5591270b4cd69d4d637",
    "f47d6fddbe1a1d3ad7e9481833b4ca3129c98b6edd6cdf51db5c1fdc6ebdd346",
    "2b3a0e452da161b416e0236645ce921c6da3e209b0b7e30f828b61a9deafa5ac",
    "f0ce330129cdb6bdb8ea09733a8ec3c9ce7660028b2f0d9ac4f57d998590f0bd",
    "fe38802944cfbe1fadc34be1a16683571d3129b59741a217d03514215cf60730",
    "4107167490fe0f564bde6fd24c8acaf7f32f51793ccff089a659e25665955c6f"
)) {
    [void]$KnownOfficialIniShas.Add($h)
}

$KnownOfficialUserCfgShas = New-Object System.Collections.Generic.HashSet[string]
foreach ($h in @(
    "44d97c0b909e2110902b7f2471c039ffb6e653896eaa65f4b7bbcffd771848e0",
    "9801a9708215062b6150a0aec482d70241f70a175fe55449b36293d4e33d170b",
    "f478fcf724275870345a3e918fce42a995f465bd9b938edbfe210d70cc2eaa94",
    "abbe2eec283915dd4d91d29624e3a0d0cadba217b9ad8d99425604f906365320"
)) {
    [void]$KnownOfficialUserCfgShas.Add($h)
}

$AllAllowedKeys = @("dxgi.dll", "bf3_dlss12_worker_x64.exe", "bf3_ssaa.ini", "nvngx_dlss.dll", "user.cfg")

function Test-OfficialBinaryPair {
    param([string]$DxgiSha, [string]$WorkerSha)
    if ([string]::IsNullOrWhiteSpace($DxgiSha) -or [string]::IsNullOrWhiteSpace($WorkerSha)) { return $false }
    $d = $DxgiSha.ToLowerInvariant()
    $w = $WorkerSha.ToLowerInvariant()
    foreach ($p in $KnownOfficialBinaryPairs) {
        if ($p.Dxgi -eq $d -and $p.Worker -eq $w) {
            return $true
        }
    }
    return $false
}

function Normalize-DirPath {
    param([string]$PathText)
    if ([string]::IsNullOrWhiteSpace($PathText)) { return "" }
    $resolved = ""
    if (Test-Path -LiteralPath $PathText) {
        $resolved = (Resolve-Path -LiteralPath $PathText).ProviderPath
    } else {
        $psCwd = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
        $combined = if ([System.IO.Path]::IsPathRooted($PathText)) {
            $PathText
        } else {
            Join-Path $psCwd $PathText
        }
        $resolved = [System.IO.Path]::GetFullPath($combined)
    }
    $trimmed = $resolved.TrimEnd([char[]]@('/', '\'))
    if ($trimmed -match '^[A-Za-z]:$') {
        return "$trimmed\"
    }
    return $trimmed
}

function Test-SameDirPath {
    param([string]$PathA, [string]$PathB)
    if ([string]::IsNullOrWhiteSpace($PathA) -or [string]::IsNullOrWhiteSpace($PathB)) { return $false }
    $na = Normalize-DirPath -PathText $PathA
    $nb = Normalize-DirPath -PathText $PathB
    if ($env:OS -eq "Windows_NT") {
        return ($na -ieq $nb)
    }
    return ($na -ceq $nb)
}

function Resolve-ChildRelPath {
    param([string]$BaseDir, [string]$RelPath)
    $cur = $BaseDir
    foreach ($seg in ($RelPath -split '[\\/]')) {
        if ([string]::IsNullOrWhiteSpace($seg)) { continue }
        if ($seg -eq "." -or $seg -eq "..") {
            throw "Unsafe relative path segment in '$RelPath'."
        }
        $cur = Join-Path $cur $seg
    }
    return $cur
}

function Get-ManifestRecordedVuRoot {
    param([object]$ManifestObj)
    if (-not $ManifestObj) { return "" }
    if (-not [string]::IsNullOrWhiteSpace([string]$ManifestObj.vuRootPath)) {
        return [string]$ManifestObj.vuRootPath
    }
    # Infer original VU install directory from v3.1.4 Manifest v2 local targetPath fields
    if ($ManifestObj.files) {
        foreach ($localKey in @("dxgi.dll", "bf3_dlss12_worker_x64.exe", "bf3_ssaa.ini", "nvngx_dlss.dll")) {
            $prop = $ManifestObj.files.PSObject.Properties[$localKey]
            if ($prop -and $prop.Value -and -not [string]::IsNullOrWhiteSpace([string]$prop.Value.targetPath)) {
                $parentDir = Split-Path -Parent ([string]$prop.Value.targetPath)
                if (-not [string]::IsNullOrWhiteSpace($parentDir)) {
                    return $parentDir
                }
            }
        }
    }
    return ""
}

function Test-Sha256Hex {
    param([string]$Value)
    return (-not [string]::IsNullOrWhiteSpace($Value)) -and ($Value -cmatch '^[0-9a-f]{64}$')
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
    $json = $InputObject | ConvertTo-Json -Depth 10
    if ([string]::IsNullOrWhiteSpace($json)) {
        throw "Refusing to write empty JSON payload to '$FilePath'."
    }
    $tmpName = "$(Split-Path -Leaf $FilePath).tmp.$PID.$([Guid]::NewGuid().ToString('N').Substring(0, 8))"
    $tmpPath = if ($parent) { Join-Path $parent $tmpName } else { $tmpName }
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    try {
        [System.IO.File]::WriteAllText($tmpPath, $json, $utf8NoBom)
        $verifyRaw = [System.IO.File]::ReadAllText($tmpPath, $utf8NoBom)
        $null = $verifyRaw | ConvertFrom-Json
        Move-Item -LiteralPath $tmpPath -Destination $FilePath -Force
    } finally {
        if (Test-Path -LiteralPath $tmpPath -PathType Leaf) {
            Remove-Item -LiteralPath $tmpPath -Force -ErrorAction SilentlyContinue
        }
    }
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
            if ($machine -ne 0x8664) { return $null }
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
    $props = @($obj.files.PSObject.Properties)
    if ($props.Count -eq 0) {
        throw "Installation manifest at '$ManifestPath' contains an empty 'files' map."
    }

    foreach ($p in $props) {
        $k = [string]$p.Name
        $e = $p.Value
        if ($k -notin $AllAllowedKeys) {
            throw "Installation manifest contains unrecognized file key '$k'."
        }
        if (-not $e -or [string]::IsNullOrWhiteSpace([string]$e.action)) {
            throw "Installation manifest entry '$k' is missing 'action'."
        }
        $act     = [string]$e.action
        $instSha = if ($null -ne $e.installedSha256) { ([string]$e.installedSha256).ToLowerInvariant() } else { "" }
        $origSha = if ($null -ne $e.originalSha256)  { ([string]$e.originalSha256).ToLowerInvariant() }  else { "" }
        $bakRel  = if ($null -ne $e.backupRelPath)   { [string]$e.backupRelPath }   else { "" }

        if ($act -eq "installed_new") {
            if (-not (Test-Sha256Hex -Value $instSha)) {
                throw "Manifest entry '$k' (installed_new) has missing or invalid installedSha256."
            }
        } elseif ($act -eq "replaced_with_backup") {
            if (-not (Test-Sha256Hex -Value $instSha)) {
                throw "Manifest entry '$k' (replaced_with_backup) has missing or invalid installedSha256."
            }
            if (-not (Test-Sha256Hex -Value $origSha)) {
                throw "Manifest entry '$k' (replaced_with_backup) has missing or invalid originalSha256."
            }
            if ([string]::IsNullOrWhiteSpace($bakRel) -or ($bakRel -notmatch '^\.bf3_dlss_backup/[A-Za-z0-9._-]+$') -or ($bakRel -match '\.\.')) {
                throw "Manifest entry '$k' (replaced_with_backup) has missing or unsafe backupRelPath '$bakRel'."
            }
        } elseif ($act -eq "user_modified_with_backup") {
            if (-not (Test-Sha256Hex -Value $origSha)) {
                throw "Manifest entry '$k' (user_modified_with_backup) has missing or invalid originalSha256."
            }
            if ([string]::IsNullOrWhiteSpace($bakRel) -or ($bakRel -notmatch '^\.bf3_dlss_backup/[A-Za-z0-9._-]+$') -or ($bakRel -match '\.\.')) {
                throw "Manifest entry '$k' (user_modified_with_backup) has missing or unsafe backupRelPath '$bakRel'."
            }
        } elseif ($act -eq "preserved_existing") {
            if (-not (Test-Sha256Hex -Value $origSha)) {
                throw "Manifest entry '$k' (preserved_existing) has missing or invalid originalSha256."
            }
        } else {
            throw "Manifest entry '$k' has unsupported action '$act'."
        }

        if ($k -eq "user.cfg") {
            if ([string]::IsNullOrWhiteSpace([string]$e.targetPath)) {
                throw "Manifest entry 'user.cfg' is missing targetPath."
            }
        }
    }

    if ($null -ne $obj.additionalUserConfigs) {
        foreach ($extra in @($obj.additionalUserConfigs)) {
            if (-not $extra -or ([string]$extra.action -ne "installed_new") -or [string]::IsNullOrWhiteSpace([string]$extra.targetPath)) {
                throw "Manifest additionalUserConfigs entry is invalid."
            }
            $exSha = if ($null -ne $extra.installedSha256) { ([string]$extra.installedSha256).ToLowerInvariant() } else { "" }
            if (-not (Test-Sha256Hex -Value $exSha)) {
                throw "Manifest additionalUserConfigs entry has invalid installedSha256."
            }
        }
    }

    return $obj
}

function Read-TransactionStrict {
    param(
        [string]$TxnJsonPath,
        [string]$TxnDir
    )
    if (-not (Test-Path -LiteralPath $TxnJsonPath -PathType Leaf)) {
        throw "Transaction directory '$TxnDir' is missing txn.json; refusing automatic recovery so backup files remain untouched."
    }
    $raw = Get-Content -LiteralPath $TxnJsonPath -Raw -Encoding UTF8
    if ([string]::IsNullOrWhiteSpace($raw)) {
        throw "Transaction journal '$TxnJsonPath' is empty; refusing automatic recovery so backup files remain untouched."
    }
    $obj = $null
    try {
        $obj = $raw | ConvertFrom-Json
    } catch {
        throw "Transaction journal '$TxnJsonPath' contains invalid JSON ($($_.Exception.Message)); refusing automatic recovery."
    }
    if (-not $obj -or $obj.schemaVersion -ne 2 -or [string]::IsNullOrWhiteSpace([string]$obj.vuRootPath) -or -not $obj.items) {
        throw "Transaction journal '$TxnJsonPath' failed schemaVersion 2 validation; refusing automatic recovery so backups remain preserved."
    }
    $phase = if ($null -ne $obj.phase -and -not [string]::IsNullOrWhiteSpace([string]$obj.phase)) { [string]$obj.phase } else { "applying" }
    if ($phase -notin @("prepared", "applying", "committed")) {
        throw "Transaction journal '$TxnJsonPath' has unrecognized phase '$phase'."
    }

    $items = @($obj.items)
    if ($items.Count -lt 3) {
        throw "Transaction journal '$TxnJsonPath' has incomplete items list (count=$($items.Count)); refusing automatic recovery."
    }

    $allowedIds = @("dxgi", "worker", "ini", "ngx", "manifest", "usercfg")
    $seenIds = @{}
    foreach ($it in $items) {
        $id = [string]$it.id
        if ([string]::IsNullOrWhiteSpace($id) -or ($id -notin $allowedIds) -or $seenIds.ContainsKey($id)) {
            throw "Transaction journal '$TxnJsonPath' contains invalid or duplicate item id '$id'."
        }
        $seenIds[$id] = $true

        if ($null -eq $it.existedBefore -or $null -eq $it.writeStarted -or $null -eq $it.writeCompleted -or $null -eq $it.isVuLocal) {
            throw "Transaction item '$id' is missing required boolean state fields."
        }
        if ([bool]$it.isVuLocal) {
            $fn = [string]$it.fileName
            if ([string]::IsNullOrWhiteSpace($fn) -or ($fn -match '[\\/]') -or ($fn -eq "..")) {
                throw "Transaction item '$id' has invalid local fileName '$fn'."
            }
        } else {
            if ([string]::IsNullOrWhiteSpace([string]$it.targetPath)) {
                throw "External transaction item '$id' is missing targetPath."
            }
        }

        if ([bool]$it.existedBefore) {
            $preSha  = if ($null -ne $it.preTxnSha256) { ([string]$it.preTxnSha256).ToLowerInvariant() } else { "" }
            $bakName = [string]$it.txnBackupName
            if (-not (Test-Sha256Hex -Value $preSha)) {
                throw "Transaction item '$id' (existedBefore=true) has invalid preTxnSha256."
            }
            if ([string]::IsNullOrWhiteSpace($bakName) -or ($bakName -notmatch '^[A-Za-z0-9._-]+\.txn_bak$')) {
                throw "Transaction item '$id' has invalid txnBackupName '$bakName'."
            }
            if ($phase -ne "committed") {
                $bakFull = Join-Path $TxnDir $bakName
                if (-not (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                    throw "Required transaction backup file '$bakFull' is missing."
                }
                $actualBakSha = Get-FileSha256Lower -FilePath $bakFull
                if ($actualBakSha -ne $preSha) {
                    throw "Transaction backup '$bakFull' failed SHA-256 verification ($actualBakSha != $preSha)."
                }
            }
        } else {
            if ([bool]$it.writeStarted -and $id -ne "manifest" -and $phase -ne "committed") {
                $intSha = if ($null -ne $it.intendedSha256) { ([string]$it.intendedSha256).ToLowerInvariant() } else { "" }
                if (-not (Test-Sha256Hex -Value $intSha)) {
                    throw "Transaction item '$id' (writeStarted=true, existedBefore=false) is missing valid intendedSha256."
                }
            }
        }
    }

    foreach ($reqId in @("dxgi", "worker", "manifest")) {
        if (-not $seenIds.ContainsKey($reqId)) {
            throw "Transaction journal '$TxnJsonPath' is missing required item '$reqId'."
        }
    }
    return $obj
}

# 1. Auto-discover and resolve Venice Unleashed directory (PowerShell session-CWD safe via Resolve-Path)
if ([string]::IsNullOrWhiteSpace($VuDir)) {
    $candidates = @(
        (Join-Path $env:LOCALAPPDATA "VeniceUnleashed\client"),
        (Join-Path $env:LOCALAPPDATA "VeniceUnleashed")
    )
    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath (Join-Path $c "vu.exe") -PathType Leaf)) {
            $VuDir = $c
            break
        }
    }
}

if ([string]::IsNullOrWhiteSpace($VuDir) -or -not (Test-Path -LiteralPath $VuDir -PathType Container)) {
    throw "Could not auto-detect VeniceUnleashed folder containing vu.exe. Please pass -VuDir `"<path-to-VeniceUnleashed>`"."
}

$VuDir = Normalize-DirPath -PathText $VuDir
if (-not (Test-Path -LiteralPath (Join-Path $VuDir "vu.exe") -PathType Leaf)) {
    throw "Resolved -VuDir '$VuDir' does not contain vu.exe. Please pass the VeniceUnleashed folder containing vu.exe."
}

$normalizedBf3Dir = ""
if (-not [string]::IsNullOrWhiteSpace($Bf3GameDir) -and (Test-Path -LiteralPath $Bf3GameDir -PathType Container)) {
    $candBf3 = Normalize-DirPath -PathText $Bf3GameDir
    if (Test-Path -LiteralPath (Join-Path $candBf3 "bf3.exe") -PathType Leaf) {
        $normalizedBf3Dir = $candBf3
    }
}
$hasValidBf3Dir = (-not [string]::IsNullOrWhiteSpace($normalizedBf3Dir))
$cfgDst = if ($hasValidBf3Dir) { Join-Path $normalizedBf3Dir "user.cfg" } else { "" }

$manifestPath    = Join-Path $VuDir ".bf3_dlss_install_manifest.json"
$backupDir       = Join-Path $VuDir ".bf3_dlss_backup"
$txnDir          = Join-Path $VuDir ".bf3_dlss_txn"
$txnJsonPath     = Join-Path $txnDir "txn.json"

$dxgiDst         = Join-Path $VuDir "dxgi.dll"
$workerDst       = Join-Path $VuDir "bf3_dlss12_worker_x64.exe"
$iniDst          = Join-Path $VuDir "bf3_ssaa.ini"
$ngxDst          = Join-Path $VuDir "nvngx_dlss.dll"
$legacyDxgiBak   = "$dxgiDst.install_bak"
$legacyWorkerBak = "$workerDst.install_bak"

$VuTargetMap = @{
    "dxgi.dll"                  = $dxgiDst
    "bf3_dlss12_worker_x64.exe" = $workerDst
    "bf3_ssaa.ini"              = $iniDst
    "nvngx_dlss.dll"            = $ngxDst
}

$hasPendingTxn = (Test-Path -LiteralPath $txnDir) -or
                 (Test-Path -LiteralPath $legacyDxgiBak) -or
                 (Test-Path -LiteralPath $legacyWorkerBak)

function Invoke-PostCommitCleanup {
    param(
        [object]$TxnObj,
        [string]$ActiveVuDir,
        [string]$ActiveBackupDir
    )
    if ($TxnObj.postCommitCleanupRelPaths) {
        foreach ($relClean in $TxnObj.postCommitCleanupRelPaths) {
            if (-not [string]::IsNullOrWhiteSpace([string]$relClean)) {
                $cleanFull = Resolve-ChildRelPath -BaseDir $ActiveVuDir -RelPath ([string]$relClean)
                if (Test-Path -LiteralPath $cleanFull -PathType Leaf) {
                    Remove-Item -LiteralPath $cleanFull -Force -ErrorAction SilentlyContinue
                }
            }
        }
    }
    if ((Test-Path -LiteralPath $ActiveBackupDir) -and @(Get-ChildItem -LiteralPath $ActiveBackupDir -Force -ErrorAction SilentlyContinue).Count -eq 0) {
        Remove-Item -LiteralPath $ActiveBackupDir -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-TxnItemsRollback {
    param(
        [object]$TxnObj,
        [string]$ActiveVuDir,
        [string]$ActiveTxnDir,
        [string]$ActiveBackupDir,
        [bool]$IsImmediateRollback
    )
    $failures = @()
    $sameRoot = Test-SameDirPath -PathA ([string]$TxnObj.vuRootPath) -PathB $ActiveVuDir
    $origRootStillExists = (-not $sameRoot) -and (Test-Path -LiteralPath ([string]$TxnObj.vuRootPath))

    foreach ($item in $TxnObj.items) {
        if (-not [bool]$item.writeStarted) {
            continue
        }

        $dstPath = ""
        if ([bool]$item.isVuLocal) {
            $dstPath = Join-Path $ActiveVuDir ([string]$item.fileName)
        } else {
            if ($origRootStillExists) {
                continue
            }
            $dstPath = [string]$item.targetPath
        }

        $existed = [bool]$item.existedBefore
        $expSha  = if ($null -ne $item.preTxnSha256)   { ([string]$item.preTxnSha256).ToLowerInvariant() }   else { "" }
        $intSha  = if ($null -ne $item.intendedSha256) { ([string]$item.intendedSha256).ToLowerInvariant() } else { "" }
        $bakPath = if ($item.txnBackupName) { Join-Path $ActiveTxnDir ([string]$item.txnBackupName) } else { "" }

        try {
            if ($existed) {
                $curSha = Get-FileSha256Lower -FilePath $dstPath
                if ($curSha -eq $expSha) {
                    continue
                }
                if (-not $IsImmediateRollback -and $curSha -and $intSha -and ($curSha -ne $intSha) -and ([string]$item.id -ne "manifest")) {
                    throw "File was modified by user after failed install (sha256=$curSha); preserved current file and kept backup '$bakPath'"
                }
                if (-not $bakPath -or -not (Test-Path -LiteralPath $bakPath -PathType Leaf)) {
                    throw "Missing transaction backup '$bakPath'"
                }
                Copy-Item -LiteralPath $bakPath -Destination $dstPath -Force
                $afterSha = Get-FileSha256Lower -FilePath $dstPath
                if ($expSha -and $afterSha -ne $expSha) {
                    throw "Post-restore SHA-256 verification failed for '$dstPath'"
                }
                if (-not $IsImmediateRollback) {
                    Write-Host "      Restored $dstPath" -ForegroundColor Green
                }
            } else {
                if (Test-Path -LiteralPath $dstPath -PathType Leaf) {
                    $curSha = Get-FileSha256Lower -FilePath $dstPath
                    if (-not $IsImmediateRollback -and $intSha -and ($curSha -ne $intSha) -and ([string]$item.id -ne "manifest")) {
                        throw "Newly present file '$dstPath' does not match installer payload (user-added file preserved)"
                    }
                    Remove-Item -LiteralPath $dstPath -Force -ErrorAction Stop
                    if (-not $IsImmediateRollback) {
                        Write-Host "      Removed partially installed $dstPath" -ForegroundColor Green
                    }
                }
            }
        } catch {
            $failures += "$dstPath ($($_.Exception.Message))"
        }
    }

    if ($failures.Count -eq 0 -and $TxnObj.newBackupFiles) {
        foreach ($relBak in $TxnObj.newBackupFiles) {
            if (-not [string]::IsNullOrWhiteSpace([string]$relBak)) {
                $fullBak = Resolve-ChildRelPath -BaseDir $ActiveVuDir -RelPath ([string]$relBak)
                if (Test-Path -LiteralPath $fullBak -PathType Leaf) {
                    Remove-Item -LiteralPath $fullBak -Force -ErrorAction SilentlyContinue
                }
            }
        }
        if ((Test-Path -LiteralPath $ActiveBackupDir) -and @(Get-ChildItem -LiteralPath $ActiveBackupDir -Force -ErrorAction SilentlyContinue).Count -eq 0) {
            Remove-Item -LiteralPath $ActiveBackupDir -Force -ErrorAction SilentlyContinue
        }
    }

    return ,$failures
}

# 2. Handle explicit transaction recovery (-Recover) or block overwriting pending recovery backups
if ($Recover) {
    if (-not $hasPendingTxn) {
        Write-Host "[OK] No incomplete installation transaction found in $VuDir." -ForegroundColor Green
        return
    }
    Write-Host "[1/1] Recovering installation transaction in $VuDir..." -ForegroundColor Cyan
    $errors = @()

    if (Test-Path -LiteralPath $txnDir) {
        $txnObj = Read-TransactionStrict -TxnJsonPath $txnJsonPath -TxnDir $txnDir
        $phase  = if ($null -ne $txnObj.phase -and -not [string]::IsNullOrWhiteSpace([string]$txnObj.phase)) { [string]$txnObj.phase } else { "applying" }

        if ($phase -eq "committed") {
            # Installation already committed Manifest v2 cleanly; never roll back permanent backups or manifest!
            if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
                throw "Transaction journal reports 'committed' but '$manifestPath' is missing; keeping '$txnDir' untouched."
            }
            $null = Read-ManifestV2Strict -ManifestPath $manifestPath
            Invoke-PostCommitCleanup -TxnObj $txnObj -ActiveVuDir $VuDir -ActiveBackupDir $backupDir
            Remove-Item -LiteralPath $txnDir -Recurse -Force
            Write-Host "`n[DONE] Completed post-commit cleanup for already-committed installation (permanent backups preserved)." -ForegroundColor Green
            return
        } elseif ($phase -eq "prepared") {
            # No destination files were modified; clean up temporary transaction directory only
            if ($txnObj.newBackupFiles) {
                foreach ($relBak in $txnObj.newBackupFiles) {
                    if (-not [string]::IsNullOrWhiteSpace([string]$relBak)) {
                        $fullBak = Resolve-ChildRelPath -BaseDir $VuDir -RelPath ([string]$relBak)
                        if (Test-Path -LiteralPath $fullBak -PathType Leaf) {
                            Remove-Item -LiteralPath $fullBak -Force -ErrorAction SilentlyContinue
                        }
                    }
                }
            }
        } else {
            $errors = Invoke-TxnItemsRollback -TxnObj $txnObj -ActiveVuDir $VuDir -ActiveTxnDir $txnDir -ActiveBackupDir $backupDir -IsImmediateRollback $false
        }
    } else {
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

    $recordedVuRoot    = Get-ManifestRecordedVuRoot -ManifestObj $manifest
    $hasKnownVuRoot    = (-not [string]::IsNullOrWhiteSpace($recordedVuRoot))
    $isSameVuRoot      = $hasKnownVuRoot -and (Test-SameDirPath -PathA $recordedVuRoot -PathB $VuDir)
    $origVuStillExists = (-not $isSameVuRoot) -and $hasKnownVuRoot -and (Test-Path -LiteralPath $recordedVuRoot)
    # If original VU root cannot be confirmed at all or is a live original folder from which this copy was made, isolate external user.cfg unless -Bf3GameDir explicitly matches!
    $isolateExternalCfg = (-not $hasKnownVuRoot) -or $origVuStillExists

    # Pre-flight verification: ensure all required .bf3_dlss_backup/*.original files exist and match SHA-256 before removing anything
    foreach ($prop in $manifest.files.PSObject.Properties) {
        $key   = [string]$prop.Name
        $entry = $prop.Value
        $targetPath = if ($VuTargetMap.ContainsKey($key)) {
            $VuTargetMap[$key]
        } else {
            [string]$entry.targetPath
        }

        if ($key -eq "user.cfg") {
            $cfgDir = Split-Path -Parent $targetPath
            if (-not $cfgDir -or -not (Test-Path -LiteralPath (Join-Path $cfgDir "bf3.exe") -PathType Leaf)) {
                continue
            }
            if ($isolateExternalCfg -and -not ($hasValidBf3Dir -and (Test-SameDirPath -PathA $normalizedBf3Dir -PathB $cfgDir))) {
                continue
            }
        }

        $act = [string]$entry.action
        if ($act -eq "replaced_with_backup") {
            $instSha = ([string]$entry.installedSha256).ToLowerInvariant()
            $origSha = ([string]$entry.originalSha256).ToLowerInvariant()
            $bakRel  = [string]$entry.backupRelPath
            $bakFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath $bakRel
            $curSha  = Get-FileSha256Lower -FilePath $targetPath

            if ($curSha -eq $origSha) { continue }
            if ($curSha -and ($curSha -ne $instSha)) { continue }
            if (-not (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                throw "Uninstallation incomplete (aborted before modifying files; manifest preserved at '$manifestPath'): Original backup '$bakRel' for '$key' is missing."
            }
            $actualBakSha = Get-FileSha256Lower -FilePath $bakFull
            if ($actualBakSha -ne $origSha) {
                throw "Uninstallation incomplete (aborted before modifying files; manifest preserved at '$manifestPath'): Original backup '$bakRel' for '$key' failed SHA-256 verification."
            }
        } elseif ($act -eq "user_modified_with_backup") {
            $origSha = ([string]$entry.originalSha256).ToLowerInvariant()
            $bakRel  = [string]$entry.backupRelPath
            $bakFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath $bakRel
            $curSha  = Get-FileSha256Lower -FilePath $targetPath
            if ($curSha -ne $origSha) {
                if (-not (Test-Path -LiteralPath $bakFull -PathType Leaf) -or ((Get-FileSha256Lower -FilePath $bakFull) -ne $origSha)) {
                    throw "Uninstallation incomplete (aborted before modifying files; manifest preserved at '$manifestPath'): Archived backup '$bakRel' for '$key' is missing or corrupted."
                }
            }
        }
    }

    Write-Host "[1/2] Reverting tracked files in $VuDir using Manifest v2..." -ForegroundColor Cyan
    $uninstallErrors = @()
    $remainingProps  = [ordered]@{}
    $remainingExtras = @()

    foreach ($prop in $manifest.files.PSObject.Properties) {
        $key   = [string]$prop.Name
        $entry = $prop.Value
        $targetPath = if ($VuTargetMap.ContainsKey($key)) {
            $VuTargetMap[$key]
        } else {
            [string]$entry.targetPath
        }

        if ($key -eq "user.cfg") {
            $cfgDir = Split-Path -Parent $targetPath
            if ($isolateExternalCfg -and -not ($hasValidBf3Dir -and (Test-SameDirPath -PathA $normalizedBf3Dir -PathB $cfgDir))) {
                Write-Host "      Skipped external user.cfg ('$targetPath') to isolate copied/unconfirmed VU directory" -ForegroundColor Yellow
                continue
            }
            if (-not $cfgDir -or -not (Test-Path -LiteralPath (Join-Path $cfgDir "bf3.exe") -PathType Leaf)) {
                Write-Host "      Skipped user.cfg ('$targetPath') because bf3.exe was not found in parent directory" -ForegroundColor Yellow
                continue
            }
        }

        $action  = [string]$entry.action
        $instSha = if ($entry.installedSha256) { ([string]$entry.installedSha256).ToLowerInvariant() } else { "" }
        $origSha = if ($entry.originalSha256)  { ([string]$entry.originalSha256).ToLowerInvariant() }  else { "" }
        $bakRel  = [string]$entry.backupRelPath
        $bakFull = if ($bakRel) { Resolve-ChildRelPath -BaseDir $VuDir -RelPath $bakRel } else { "" }

        try {
            if ($action -eq "installed_new") {
                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    $curSha = Get-FileSha256Lower -FilePath $targetPath
                    if ($curSha -eq $instSha) {
                        Remove-Item -LiteralPath $targetPath -Force -ErrorAction Stop
                        Write-Host "      Removed installer-created $key" -ForegroundColor Green
                    } else {
                        Write-Host "      Preserved $key (modified or upgraded by user after installation)" -ForegroundColor Yellow
                    }
                }
            } elseif ($action -eq "replaced_with_backup") {
                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    $curSha = Get-FileSha256Lower -FilePath $targetPath
                    if ($curSha -eq $origSha) {
                        if ($bakFull -and (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                            Remove-Item -LiteralPath $bakFull -Force -ErrorAction SilentlyContinue
                        }
                        Write-Host "      Verified $key already matches original pre-install file" -ForegroundColor Green
                        continue
                    }
                    if ($curSha -ne $instSha) {
                        Write-Host "      Preserved $key (user replaced/upgraded it after installation; original pre-mod backup kept at '$bakRel')" -ForegroundColor Yellow
                        $remainingProps[$key] = $entry
                        continue
                    }
                }

                if (-not $bakFull -or -not (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                    throw "Original backup '$bakRel' is missing; refusing to claim complete uninstallation"
                }
                $actualBakSha = Get-FileSha256Lower -FilePath $bakFull
                if ($actualBakSha -ne $origSha) {
                    throw "Original backup '$bakRel' failed SHA-256 verification ($actualBakSha != $origSha)"
                }

                Copy-Item -LiteralPath $bakFull -Destination $targetPath -Force
                $restoredSha = Get-FileSha256Lower -FilePath $targetPath
                if ($restoredSha -ne $origSha) {
                    throw "Restored file '$targetPath' failed SHA-256 verification"
                }
                Remove-Item -LiteralPath $bakFull -Force -ErrorAction SilentlyContinue
                Write-Host "      Restored original pre-install $key from $bakRel" -ForegroundColor Green
            } elseif ($action -eq "user_modified_with_backup") {
                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    $curSha = Get-FileSha256Lower -FilePath $targetPath
                    if ($curSha -eq $origSha) {
                        if ($bakFull -and (Test-Path -LiteralPath $bakFull -PathType Leaf)) {
                            Remove-Item -LiteralPath $bakFull -Force -ErrorAction SilentlyContinue
                        }
                        Write-Host "      Verified $key already matches original pre-install file" -ForegroundColor Green
                        continue
                    }
                }
                Write-Host "      Preserved $key (user-upgraded file kept; original pre-mod backup retained at '$bakRel')" -ForegroundColor Yellow
                $remainingProps[$key] = $entry
            } elseif ($action -eq "preserved_existing") {
                if (Test-Path -LiteralPath $targetPath -PathType Leaf) {
                    Write-Host "      Preserved pre-existing user file $key" -ForegroundColor Yellow
                }
            }
        } catch {
            $uninstallErrors += "$key ($($_.Exception.Message))"
            $remainingProps[$key] = $entry
        }
    }

    if ($null -ne $manifest.additionalUserConfigs) {
        foreach ($extra in @($manifest.additionalUserConfigs)) {
            $exPath = [string]$extra.targetPath
            $exSha  = ([string]$extra.installedSha256).ToLowerInvariant()
            $exDir  = Split-Path -Parent $exPath
            if ($isolateExternalCfg -and -not ($hasValidBf3Dir -and (Test-SameDirPath -PathA $normalizedBf3Dir -PathB $exDir))) {
                continue
            }
            if (-not $exDir -or -not (Test-Path -LiteralPath (Join-Path $exDir "bf3.exe") -PathType Leaf)) {
                continue
            }
            try {
                if (Test-Path -LiteralPath $exPath -PathType Leaf) {
                    $curExSha = Get-FileSha256Lower -FilePath $exPath
                    if ($curExSha -eq $exSha) {
                        Remove-Item -LiteralPath $exPath -Force -ErrorAction Stop
                        Write-Host "      Removed installer-created external user.cfg ($exPath)" -ForegroundColor Green
                    } else {
                        Write-Host "      Preserved external user.cfg ($exPath, modified by user)" -ForegroundColor Yellow
                    }
                }
            } catch {
                $uninstallErrors += "user.cfg[$exPath] ($($_.Exception.Message))"
                $remainingExtras += $extra
            }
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
            vuRootPath    = $VuDir
            files         = $remainingProps
        }
        if ($remainingExtras.Count -gt 0) {
            $partialManifest["additionalUserConfigs"] = $remainingExtras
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
            vuRootPath    = $VuDir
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
$binDir = if (Test-Path -LiteralPath (Join-Path $srcRoot "dxgi.dll") -PathType Leaf) {
    $srcRoot
} elseif (Test-Path -LiteralPath (Join-Path (Join-Path $srcRoot "dist") "dxgi.dll") -PathType Leaf) {
    Join-Path $srcRoot "dist"
} else {
    throw "Could not find dxgi.dll. Run build.bat first or run install_to_vu.ps1 from an extracted release archive."
}

$dxgiSrc   = Join-Path $binDir "dxgi.dll"
$workerSrc = Join-Path $binDir "bf3_dlss12_worker_x64.exe"
$iniSrc    = if (Test-Path -LiteralPath (Join-Path $binDir "bf3_ssaa.ini") -PathType Leaf) { Join-Path $binDir "bf3_ssaa.ini" } else { Join-Path $srcRoot (Join-Path "config" "bf3_ssaa.ini") }
$cfgSrc    = if (Test-Path -LiteralPath (Join-Path $binDir "user.cfg") -PathType Leaf)     { Join-Path $binDir "user.cfg" }     else { Join-Path $srcRoot (Join-Path "config" "user.cfg") }

foreach ($reqSrc in @($dxgiSrc, $workerSrc, $iniSrc)) {
    if (-not (Test-Path -LiteralPath $reqSrc -PathType Leaf)) {
        throw "Required source file is missing: $reqSrc"
    }
}
if ((Get-Item -LiteralPath $dxgiSrc).Length -lt 4096 -or (Get-Item -LiteralPath $workerSrc).Length -lt 4096) {
    throw "Required binary is incomplete (< 4096 bytes) in '$binDir'."
}

# Dynamically register current package's own SHA-256 digests so manual installation of the current release is recognized (S22)
$srcDxgiSha   = Get-FileSha256Lower -FilePath $dxgiSrc
$srcWorkerSha = Get-FileSha256Lower -FilePath $workerSrc
$srcIniSha    = Get-FileSha256Lower -FilePath $iniSrc
$srcCfgSha    = if (Test-Path -LiteralPath $cfgSrc -PathType Leaf) { Get-FileSha256Lower -FilePath $cfgSrc } else { $null }

$KnownOfficialBinaryPairs.Add(@{ Ver = "current"; Dxgi = $srcDxgiSha; Worker = $srcWorkerSha }) | Out-Null
[void]$KnownOfficialDxgiShas.Add($srcDxgiSha)
[void]$KnownOfficialWorkerShas.Add($srcWorkerSha)
[void]$KnownOfficialIniShas.Add($srcIniSha)
if ($srcCfgSha) { [void]$KnownOfficialUserCfgShas.Add($srcCfgSha) }

# Pre-scan NVIDIA NGX driver cache (or explicit -NgxCacheDir) for signed x64 nvngx_dlss.dll before starting transaction
$existingNgxInfo = Get-ValidatedX64SignedDlssInfo -FilePath $ngxDst
$validatedNgx = @()
if (-not [string]::IsNullOrWhiteSpace($NgxCacheDir)) {
    if (Test-Path -LiteralPath $NgxCacheDir) {
        $normNgxCacheDir = Normalize-DirPath -PathText $NgxCacheDir
        $validatedNgx = @(
            Get-ChildItem -LiteralPath $normNgxCacheDir -Recurse -File -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -like "*_E658700.bin" -or $_.Name -ieq "nvngx_dlss.dll" } |
                ForEach-Object { Get-ValidatedX64SignedDlssInfo -FilePath $_.FullName } |
                Where-Object { $_ -ne $null }
        )
    }
} else {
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
}
$bestNgx    = $validatedNgx | Sort-Object VersionRaw -Descending | Select-Object -First 1
$bestNgxSha = if ($bestNgx) { Get-FileSha256Lower -FilePath $bestNgx.FullName } else { $null }

$shouldWriteNgx = $false
if ($existingNgxInfo -and -not $ForceReplaceDlss -and (-not $bestNgx -or $existingNgxInfo.VersionRaw -ge $bestNgx.VersionRaw)) {
    $shouldWriteNgx = $false
} elseif ($bestNgx) {
    $shouldWriteNgx = $true
}

# 5. Load existing Manifest v2 (with v3.1.4 poisoned-backup repair), OR migrate Manifest v1 (v3.1.3) / verified official install
$prevManifest = $null
$rawPrevManifestObj = $null
$isV1Migration = $false
$postCommitCleanupRels = New-Object System.Collections.Generic.List[string]

if (Test-Path -LiteralPath $manifestPath -PathType Leaf) {
    $rawPrev = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8
    if ([string]::IsNullOrWhiteSpace($rawPrev)) {
        throw "Existing installation manifest '$manifestPath' is empty or corrupted."
    }
    $rawPrevManifestObj = $rawPrev | ConvertFrom-Json
    if ($rawPrevManifestObj.schemaVersion -eq 2) {
        $prevManifest = Read-ManifestV2Strict -ManifestPath $manifestPath
    } elseif ($rawPrevManifestObj.schemaVersion -eq 1) {
        $isV1Migration = $true
    } else {
        throw "Unsupported existing manifest schemaVersion '$($rawPrevManifestObj.schemaVersion)' at '$manifestPath'."
    }
}

$curDxgiDiskSha   = Get-FileSha256Lower -FilePath $dxgiDst
$curWorkerDiskSha = Get-FileSha256Lower -FilePath $workerDst
$curIniDiskSha    = Get-FileSha256Lower -FilePath $iniDst
$curNgxDiskSha    = Get-FileSha256Lower -FilePath $ngxDst
$curCfgDiskSha    = if ($cfgDst) { Get-FileSha256Lower -FilePath $cfgDst } else { $null }

# Capture recorded VU root BEFORE S14 sanitization mutates local entries (critical for v3.1.4 manifests that lacked top-level vuRootPath)
$initialPrevRecordedVuRoot = Get-ManifestRecordedVuRoot -ManifestObj $prevManifest
$isSameInitialPrevVuRoot   = (-not [string]::IsNullOrWhiteSpace($initialPrevRecordedVuRoot)) -and (Test-SameDirPath -PathA $initialPrevRecordedVuRoot -PathB $VuDir)

# Sanitize v3.1.4-poisoned Manifest v2 where v3.1.3 (or earlier) official mod binaries were mistakenly archived as user third-party backups (S14)
if ($prevManifest -and $prevManifest.files) {
    $pDxgiProp = $prevManifest.files.PSObject.Properties["dxgi.dll"]
    $pWorkProp = $prevManifest.files.PSObject.Properties["bf3_dlss12_worker_x64.exe"]
    if ($pDxgiProp -and $pWorkProp) {
        $pDxgi = $pDxgiProp.Value
        $pWork = $pWorkProp.Value
        if (([string]$pDxgi.action -eq "replaced_with_backup") -and ([string]$pWork.action -eq "replaced_with_backup")) {
            $dOrigSha = ([string]$pDxgi.originalSha256).ToLowerInvariant()
            $wOrigSha = ([string]$pWork.originalSha256).ToLowerInvariant()
            $dBakFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath ([string]$pDxgi.backupRelPath)
            $wBakFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath ([string]$pWork.backupRelPath)
            $dBakDisk = Get-FileSha256Lower -FilePath $dBakFull
            $wBakDisk = Get-FileSha256Lower -FilePath $wBakFull

            if (($dBakDisk -eq $dOrigSha) -and ($wBakDisk -eq $wOrigSha) -and (Test-OfficialBinaryPair -DxgiSha $dOrigSha -WorkerSha $wOrigSha)) {
                Write-Host "[INFO] Detected legacy official mod binaries inside v3.1.4 backup entries; repairing ownership to installed_new." -ForegroundColor Yellow
                $postCommitCleanupRels.Add([string]$pDxgi.backupRelPath) | Out-Null
                $postCommitCleanupRels.Add([string]$pWork.backupRelPath) | Out-Null

                $prevManifest.files | Add-Member -NotePropertyName "dxgi.dll" -NotePropertyValue ([PSCustomObject]@{
                    action          = "installed_new"
                    installedSha256 = ([string]$pDxgi.installedSha256).ToLowerInvariant()
                    originalSha256  = $null
                    backupRelPath   = $null
                }) -Force
                $prevManifest.files | Add-Member -NotePropertyName "bf3_dlss12_worker_x64.exe" -NotePropertyValue ([PSCustomObject]@{
                    action          = "installed_new"
                    installedSha256 = ([string]$pWork.installedSha256).ToLowerInvariant()
                    originalSha256  = $null
                    backupRelPath   = $null
                }) -Force

                $pIniProp = $prevManifest.files.PSObject.Properties["bf3_ssaa.ini"]
                if ($pIniProp -and ([string]$pIniProp.Value.action -eq "preserved_existing") -and $curIniDiskSha -and $KnownOfficialIniShas.Contains($curIniDiskSha)) {
                    $prevManifest.files | Add-Member -NotePropertyName "bf3_ssaa.ini" -NotePropertyValue ([PSCustomObject]@{
                        action          = "installed_new"
                        installedSha256 = $curIniDiskSha
                        originalSha256  = $null
                        backupRelPath   = $null
                    }) -Force
                }

                $pCfgProp = $prevManifest.files.PSObject.Properties["user.cfg"]
                if ($isSameInitialPrevVuRoot -and $pCfgProp -and ([string]$pCfgProp.Value.action -eq "preserved_existing")) {
                    $prevCfgPath = [string]$pCfgProp.Value.targetPath
                    $prevCfgDiskSha = if ($prevCfgPath) { Get-FileSha256Lower -FilePath $prevCfgPath } else { $null }
                    if ($prevCfgDiskSha -and $KnownOfficialUserCfgShas.Contains($prevCfgDiskSha)) {
                        $prevManifest.files | Add-Member -NotePropertyName "user.cfg" -NotePropertyValue ([PSCustomObject]@{
                            action          = "installed_new"
                            targetPath      = $prevCfgPath
                            installedSha256 = $prevCfgDiskSha
                            originalSha256  = $null
                            backupRelPath   = $null
                        }) -Force
                    }
                }
            }
        }
    }
}

$isVerifiedLegacyModPair = (-not $prevManifest) -and (-not $isV1Migration) -and
                           (Test-OfficialBinaryPair -DxgiSha $curDxgiDiskSha -WorkerSha $curWorkerDiskSha)

if ($isV1Migration -or $isVerifiedLegacyModPair) {
    if ($isVerifiedLegacyModPair) {
        Write-Host "[INFO] Detected manually or legacy-installed official mod binaries; adopting into Manifest v2." -ForegroundColor Cyan
    }
    $migFiles = [ordered]@{}
    if ($curDxgiDiskSha -and $KnownOfficialDxgiShas.Contains($curDxgiDiskSha)) {
        $migFiles["dxgi.dll"] = [PSCustomObject]@{
            action          = "installed_new"
            installedSha256 = $curDxgiDiskSha
            originalSha256  = $null
            backupRelPath   = $null
        }
    }
    if ($curWorkerDiskSha -and $KnownOfficialWorkerShas.Contains($curWorkerDiskSha)) {
        $migFiles["bf3_dlss12_worker_x64.exe"] = [PSCustomObject]@{
            action          = "installed_new"
            installedSha256 = $curWorkerDiskSha
            originalSha256  = $null
            backupRelPath   = $null
        }
    }
    if ($curIniDiskSha) {
        $v1IniCreated = if ($isV1Migration -and $null -ne $rawPrevManifestObj.iniCreatedByInstaller) { [bool]$rawPrevManifestObj.iniCreatedByInstaller } else { $isVerifiedLegacyModPair }
        if ($v1IniCreated -and $KnownOfficialIniShas.Contains($curIniDiskSha)) {
            $migFiles["bf3_ssaa.ini"] = [PSCustomObject]@{
                action          = "installed_new"
                installedSha256 = $curIniDiskSha
                originalSha256  = $null
                backupRelPath   = $null
            }
        } else {
            $migFiles["bf3_ssaa.ini"] = [PSCustomObject]@{
                action          = "preserved_existing"
                installedSha256 = $null
                originalSha256  = $curIniDiskSha
                backupRelPath   = $null
            }
        }
    }
    if ($cfgDst -and $curCfgDiskSha) {
        if ($KnownOfficialUserCfgShas.Contains($curCfgDiskSha)) {
            $migFiles["user.cfg"] = [PSCustomObject]@{
                action          = "installed_new"
                targetPath      = $cfgDst
                installedSha256 = $curCfgDiskSha
                originalSha256  = $null
                backupRelPath   = $null
            }
        } else {
            $migFiles["user.cfg"] = [PSCustomObject]@{
                action          = "preserved_existing"
                targetPath      = $cfgDst
                installedSha256 = $null
                originalSha256  = $curCfgDiskSha
                backupRelPath   = $null
            }
        }
    }
    if ($curNgxDiskSha -and $isV1Migration) {
        $v1NgxAct = [string]$rawPrevManifestObj.ngxAction
        if ($v1NgxAct -eq "installed_new" -and $bestNgxSha -and ($curNgxDiskSha -eq $bestNgxSha)) {
            $migFiles["nvngx_dlss.dll"] = [PSCustomObject]@{
                action          = "installed_new"
                installedSha256 = $curNgxDiskSha
                originalSha256  = $null
                backupRelPath   = $null
            }
        } elseif ($v1NgxAct -eq "preserved_user_dll" -or $v1NgxAct -eq "installed_new") {
            $migFiles["nvngx_dlss.dll"] = [PSCustomObject]@{
                action          = "preserved_existing"
                installedSha256 = $null
                originalSha256  = $curNgxDiskSha
                backupRelPath   = $null
            }
        }
    }
    $prevManifest = [PSCustomObject]@{
        schemaVersion = 2
        modVersion    = if ($isV1Migration) { [string]$rawPrevManifestObj.modVersion } else { "legacy-v3.1.x" }
        vuRootPath    = $VuDir
        files         = [PSCustomObject]$migFiles
    }
}

$prevRecordedVuRoot = if (-not [string]::IsNullOrWhiteSpace($initialPrevRecordedVuRoot)) {
    $initialPrevRecordedVuRoot
} else {
    Get-ManifestRecordedVuRoot -ManifestObj $prevManifest
}
$isSamePrevVuRoot   = (-not [string]::IsNullOrWhiteSpace($prevRecordedVuRoot)) -and (Test-SameDirPath -PathA $prevRecordedVuRoot -PathB $VuDir)

# 6. Build Transaction Journal (.bf3_dlss_txn, schemaVersion 2 with persistent phase) BEFORE modifying any destination file
$txnTargets = @(
    @{ Id = "dxgi";     FileName = "dxgi.dll";                        IsVuLocal = $true;  Path = $dxgiDst },
    @{ Id = "worker";   FileName = "bf3_dlss12_worker_x64.exe";       IsVuLocal = $true;  Path = $workerDst },
    @{ Id = "ini";      FileName = "bf3_ssaa.ini";                    IsVuLocal = $true;  Path = $iniDst },
    @{ Id = "ngx";      FileName = "nvngx_dlss.dll";                  IsVuLocal = $true;  Path = $ngxDst },
    @{ Id = "manifest"; FileName = ".bf3_dlss_install_manifest.json"; IsVuLocal = $true;  Path = $manifestPath }
)
if ($cfgDst) {
    $txnTargets += @{ Id = "usercfg"; FileName = "user.cfg"; IsVuLocal = $false; Path = $cfgDst }
}

$txnPhase       = "prepared"
$txnCommitted   = $false
$allRolledBack  = $true
$newBackupFiles = New-Object System.Collections.Generic.List[string]
$txnItems       = New-Object System.Collections.Generic.List[object]
$txnCreatedUtc  = [DateTime]::UtcNow.ToString("o")

function Save-TxnJournal {
    Write-JsonUtf8NoBom -FilePath $txnJsonPath -InputObject ([ordered]@{
        schemaVersion             = 2
        phase                     = $script:txnPhase
        vuRootPath                = $VuDir
        createdUtc                = $txnCreatedUtc
        items                     = $txnItems
        newBackupFiles            = @($newBackupFiles)
        postCommitCleanupRelPaths = @($postCommitCleanupRels)
    })
}

function Set-TxnItemWriteStarted {
    param(
        [string]$ItemId,
        [string]$IntendedSha256
    )
    if ($script:txnPhase -eq "prepared") {
        $script:txnPhase = "applying"
    }
    foreach ($it in $txnItems) {
        if ([string]$it.id -eq $ItemId) {
            $it.writeStarted   = $true
            $it.intendedSha256 = $IntendedSha256
            break
        }
    }
    $script:allRolledBack = $false
    Save-TxnJournal
}

function Set-TxnItemWriteCompleted {
    param([string]$ItemId)
    foreach ($it in $txnItems) {
        if ([string]$it.id -eq $ItemId) {
            $it.writeCompleted = $true
            break
        }
    }
    Save-TxnJournal
}

New-Item -ItemType Directory -Force -Path $txnDir | Out-Null

try {
    foreach ($t in $txnTargets) {
        $p = [string]$t.Path
        $existed = Test-Path -LiteralPath $p -PathType Leaf
        $sha = $null
        $bakName = $null
        if ($existed) {
            $bakName = "$($t.Id).txn_bak"
            $bakFull = Join-Path $txnDir $bakName
            Copy-Item -LiteralPath $p -Destination $bakFull -Force
            $sha = Get-FileSha256Lower -FilePath $bakFull
        }
        $txnItems.Add([ordered]@{
            id             = [string]$t.Id
            fileName       = [string]$t.FileName
            isVuLocal      = [bool]$t.IsVuLocal
            targetPath     = $p
            existedBefore  = $existed
            preTxnSha256   = $sha
            txnBackupName  = $bakName
            intendedSha256 = $null
            writeStarted   = $false
            writeCompleted = $false
        }) | Out-Null
    }
    Save-TxnJournal

    function Archive-ImmutableBackupFile {
        param(
            [string]$SourceFile,
            [string]$FileKey,
            [string]$SuffixKind # "original" or "user-modified"
        )
        if ($script:txnPhase -eq "prepared") {
            $script:txnPhase = "applying"
        }
        $srcSha = Get-FileSha256Lower -FilePath $SourceFile
        $sha16  = $srcSha.Substring(0, 16)
        New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
        $bName = if ($SuffixKind -eq "original") { "$FileKey.$sha16.original" } else { "$FileKey.user-modified.$sha16.bak" }
        $bRel  = ".bf3_dlss_backup/$bName"
        $bFull = Join-Path $backupDir $bName

        if (Test-Path -LiteralPath $bFull -PathType Leaf) {
            $existingBakSha = Get-FileSha256Lower -FilePath $bFull
            if ($existingBakSha -ne $srcSha) {
                throw "Immutable backup integrity conflict at '$bFull' ($existingBakSha != $srcSha)."
            }
        } else {
            Copy-Item -LiteralPath $SourceFile -Destination $bFull -Force
            $verifyBakSha = Get-FileSha256Lower -FilePath $bFull
            if ($verifyBakSha -ne $srcSha) {
                throw "Failed to verify newly created backup '$bFull'."
            }
            $newBackupFiles.Add($bRel) | Out-Null
            Save-TxnJournal
        }
        return @{ Sha256 = $srcSha; RelPath = $bRel; FullPath = $bFull }
    }

    # Migrate legacy v3.1.3 nvngx_dlss.dll.bak via Archive-ImmutableBackupFile (verifies pre-existing .original SHA-256 & preserves user-upgraded C — S15/S16/S17)
    if ($isV1Migration -and ([string]$rawPrevManifestObj.ngxAction -eq "replaced_with_backup")) {
        $v1DotBak = Join-Path $VuDir "nvngx_dlss.dll.bak"
        if (Test-Path -LiteralPath $v1DotBak -PathType Leaf) {
            $v1Archived = Archive-ImmutableBackupFile -SourceFile $v1DotBak -FileKey "nvngx_dlss.dll" -SuffixKind "original"
            $postCommitCleanupRels.Add("nvngx_dlss.dll.bak") | Out-Null
            Save-TxnJournal

            if ($curNgxDiskSha -and $bestNgxSha -and ($curNgxDiskSha -eq $bestNgxSha)) {
                $prevManifest.files | Add-Member -NotePropertyName "nvngx_dlss.dll" -NotePropertyValue ([PSCustomObject]@{
                    action          = "replaced_with_backup"
                    installedSha256 = $curNgxDiskSha
                    originalSha256  = $v1Archived.Sha256
                    backupRelPath   = $v1Archived.RelPath
                }) -Force
            } else {
                # Current nvngx_dlss.dll cannot be confirmed as the v3.1.3 installer-extracted binary (user may have manually upgraded B -> C)
                $prevManifest.files | Add-Member -NotePropertyName "nvngx_dlss.dll" -NotePropertyValue ([PSCustomObject]@{
                    action          = "user_modified_with_backup"
                    installedSha256 = $null
                    originalSha256  = $v1Archived.Sha256
                    backupRelPath   = $v1Archived.RelPath
                }) -Force
            }
        }
    }

    function Resolve-OwnershipForOverwrite {
        param(
            [string]$TxnId,
            [string]$Key,
            [string]$DstPath,
            [string]$SrcPath
        )
        $srcSha     = Get-FileSha256Lower -FilePath $SrcPath
        $hadBefore  = Test-Path -LiteralPath $DstPath -PathType Leaf
        $curDiskSha = if ($hadBefore) { Get-FileSha256Lower -FilePath $DstPath } else { $null }
        $prevEntry  = if ($prevManifest -and $prevManifest.files.PSObject.Properties[$Key]) { $prevManifest.files.PSObject.Properties[$Key].Value } else { $null }
        $prevAct    = if ($prevEntry) { [string]$prevEntry.action } else { "" }

        $action  = "installed_new"
        $origSha = $null
        $bakRel  = $null

        if ($hadBefore) {
            if ($prevEntry -and $prevEntry.installedSha256 -and ($curDiskSha -eq ([string]$prevEntry.installedSha256).ToLowerInvariant())) {
                $action  = $prevAct
                $origSha = if ($prevEntry.originalSha256) { ([string]$prevEntry.originalSha256).ToLowerInvariant() } else { $null }
                $bakRel  = if ($prevEntry.backupRelPath)  { [string]$prevEntry.backupRelPath }  else { $null }
                if ($action -eq "replaced_with_backup") {
                    $chkFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath $bakRel
                    if (-not (Test-Path -LiteralPath $chkFull -PathType Leaf) -or ((Get-FileSha256Lower -FilePath $chkFull) -ne $origSha)) {
                        throw "Existing permanent backup '$bakRel' for '$Key' is missing or failed SHA-256 verification."
                    }
                }
            } elseif ($prevEntry -and ($prevAct -in @("replaced_with_backup", "user_modified_with_backup")) -and $prevEntry.originalSha256 -and $prevEntry.backupRelPath) {
                $firstOrigSha = ([string]$prevEntry.originalSha256).ToLowerInvariant()
                $firstBakRel  = [string]$prevEntry.backupRelPath
                $firstBakFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath $firstBakRel
                if (-not (Test-Path -LiteralPath $firstBakFull -PathType Leaf) -or ((Get-FileSha256Lower -FilePath $firstBakFull) -ne $firstOrigSha)) {
                    throw "Existing permanent backup '$firstBakRel' for '$Key' is missing or failed SHA-256 verification."
                }
                if ($curDiskSha -ne $firstOrigSha) {
                    $inter = Archive-ImmutableBackupFile -SourceFile $DstPath -FileKey $Key -SuffixKind "user-modified"
                    Write-Host "      Archived intermediate user-modified $Key -> $($inter.RelPath) (initial backup $firstBakRel kept immutable)" -ForegroundColor Yellow
                }
                $action  = "replaced_with_backup"
                $origSha = $firstOrigSha
                $bakRel  = $firstBakRel
            } else {
                $archived = Archive-ImmutableBackupFile -SourceFile $DstPath -FileKey $Key -SuffixKind "original"
                $action   = "replaced_with_backup"
                $origSha  = $archived.Sha256
                $bakRel   = $archived.RelPath
            }
        } elseif ($prevEntry -and ($prevAct -in @("replaced_with_backup", "user_modified_with_backup")) -and $prevEntry.originalSha256 -and $prevEntry.backupRelPath) {
            # Repair install after target file was deleted: retain existing permanent backup record (S20)
            $firstOrigSha = ([string]$prevEntry.originalSha256).ToLowerInvariant()
            $firstBakRel  = [string]$prevEntry.backupRelPath
            $firstBakFull = Resolve-ChildRelPath -BaseDir $VuDir -RelPath $firstBakRel
            if (-not (Test-Path -LiteralPath $firstBakFull -PathType Leaf) -or ((Get-FileSha256Lower -FilePath $firstBakFull) -ne $firstOrigSha)) {
                throw "Existing permanent backup '$firstBakRel' for '$Key' is missing or failed SHA-256 verification during repair install."
            }
            $action  = "replaced_with_backup"
            $origSha = $firstOrigSha
            $bakRel  = $firstBakRel
            Write-Host "      Repairing missing $Key (retained permanent pre-mod backup $firstBakRel)" -ForegroundColor Yellow
        }

        Set-TxnItemWriteStarted -ItemId $TxnId -IntendedSha256 $srcSha
        Copy-Item -LiteralPath $SrcPath -Destination $DstPath -Force
        $newSha = Get-FileSha256Lower -FilePath $DstPath
        if ($newSha -ne $srcSha) {
            throw "Copied file '$DstPath' failed SHA-256 verification ($newSha != $srcSha)."
        }
        Set-TxnItemWriteCompleted -ItemId $TxnId

        return [ordered]@{
            action          = $action
            installedSha256 = $newSha
            originalSha256  = $origSha
            backupRelPath   = $bakRel
        }
    }

    function Resolve-OwnershipForPreserveOrCreate {
        param(
            [string]$TxnId,
            [string]$Key,
            [string]$DstPath,
            [string]$SrcPath,
            [object]$MatchedPrevEntry,
            [bool]$IncludeTargetPath
        )
        $hadBefore = Test-Path -LiteralPath $DstPath -PathType Leaf

        $entry = [ordered]@{}
        if (-not $hadBefore) {
            $srcSha = Get-FileSha256Lower -FilePath $SrcPath
            Set-TxnItemWriteStarted -ItemId $TxnId -IntendedSha256 $srcSha
            Copy-Item -LiteralPath $SrcPath -Destination $DstPath -Force
            $writtenSha = Get-FileSha256Lower -FilePath $DstPath
            if ($writtenSha -ne $srcSha) {
                throw "Copied config '$DstPath' failed SHA-256 verification."
            }
            Set-TxnItemWriteCompleted -ItemId $TxnId

            $entry["action"] = "installed_new"
            if ($IncludeTargetPath) { $entry["targetPath"] = $DstPath }
            $entry["installedSha256"] = $writtenSha
            $entry["originalSha256"]  = $null
            $entry["backupRelPath"]   = $null
            return $entry
        }

        $curSha = Get-FileSha256Lower -FilePath $DstPath
        if ($MatchedPrevEntry -and $MatchedPrevEntry.installedSha256 -and ($curSha -eq ([string]$MatchedPrevEntry.installedSha256).ToLowerInvariant())) {
            $entry["action"] = [string]$MatchedPrevEntry.action
            if ($IncludeTargetPath) { $entry["targetPath"] = $DstPath }
            $entry["installedSha256"] = ([string]$MatchedPrevEntry.installedSha256).ToLowerInvariant()
            $entry["originalSha256"]  = if ($MatchedPrevEntry.originalSha256) { ([string]$MatchedPrevEntry.originalSha256).ToLowerInvariant() } else { $null }
            $entry["backupRelPath"]   = $MatchedPrevEntry.backupRelPath
            return $entry
        }

        $entry["action"] = "preserved_existing"
        if ($IncludeTargetPath) { $entry["targetPath"] = $DstPath }
        $entry["installedSha256"] = $null
        $entry["originalSha256"]  = $curSha
        $entry["backupRelPath"]   = $null
        return $entry
    }

    $manifestFiles = [ordered]@{}

    Write-Host "[1/3] Installing dxgi.dll & bf3_dlss12_worker_x64.exe (IPC ABI v6, rollback-protected) -> $VuDir" -ForegroundColor Cyan
    $manifestFiles["dxgi.dll"]                  = Resolve-OwnershipForOverwrite -TxnId "dxgi"   -Key "dxgi.dll"                  -DstPath $dxgiDst   -SrcPath $dxgiSrc
    $manifestFiles["bf3_dlss12_worker_x64.exe"] = Resolve-OwnershipForOverwrite -TxnId "worker" -Key "bf3_dlss12_worker_x64.exe" -DstPath $workerDst -SrcPath $workerSrc

    $hadIniBefore = Test-Path -LiteralPath $iniDst -PathType Leaf
    $prevIniEntry = if ($prevManifest -and $prevManifest.files.PSObject.Properties["bf3_ssaa.ini"]) { $prevManifest.files.PSObject.Properties["bf3_ssaa.ini"].Value } else { $null }
    $manifestFiles["bf3_ssaa.ini"] = Resolve-OwnershipForPreserveOrCreate -TxnId "ini" -Key "bf3_ssaa.ini" -DstPath $iniDst -SrcPath $iniSrc -MatchedPrevEntry $prevIniEntry -IncludeTargetPath $false
    if (-not $hadIniBefore) {
        Write-Host "      Created default bf3_ssaa.ini" -ForegroundColor Green
    } else {
        Write-Host "      Preserved existing bf3_ssaa.ini" -ForegroundColor Yellow
    }

    Write-Host "[2/3] Checking NVIDIA official signed DLSS runtime (nvngx_dlss.dll)..." -ForegroundColor Cyan
    $hadNgxBefore = Test-Path -LiteralPath $ngxDst -PathType Leaf
    if ($shouldWriteNgx -and $bestNgx) {
        $ngxEntry = Resolve-OwnershipForOverwrite -TxnId "ngx" -Key "nvngx_dlss.dll" -DstPath $ngxDst -SrcPath $bestNgx.FullName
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
        if ($prevNgx -and ([string]$prevNgx.action -eq "user_modified_with_backup") -and $prevNgx.originalSha256 -and $prevNgx.backupRelPath) {
            $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                action          = "user_modified_with_backup"
                installedSha256 = $null
                originalSha256  = ([string]$prevNgx.originalSha256).ToLowerInvariant()
                backupRelPath   = [string]$prevNgx.backupRelPath
            }
        } elseif ($prevNgx -and $prevNgx.installedSha256 -and ($curNgxSha -eq ([string]$prevNgx.installedSha256).ToLowerInvariant())) {
            $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                action          = [string]$prevNgx.action
                installedSha256 = ([string]$prevNgx.installedSha256).ToLowerInvariant()
                originalSha256  = if ($prevNgx.originalSha256) { ([string]$prevNgx.originalSha256).ToLowerInvariant() } else { $null }
                backupRelPath   = $prevNgx.backupRelPath
            }
        } elseif ($prevNgx -and ([string]$prevNgx.action -eq "replaced_with_backup") -and $prevNgx.originalSha256 -and $prevNgx.backupRelPath) {
            # User upgraded nvngx_dlss.dll after a previous replaced_with_backup install: keep user DLL AND preserve original backup record!
            $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                action          = "user_modified_with_backup"
                installedSha256 = $null
                originalSha256  = ([string]$prevNgx.originalSha256).ToLowerInvariant()
                backupRelPath   = [string]$prevNgx.backupRelPath
            }
        } else {
            $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                action          = "preserved_existing"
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
        $prevNgxMissing = if ($prevManifest -and $prevManifest.files.PSObject.Properties["nvngx_dlss.dll"]) { $prevManifest.files.PSObject.Properties["nvngx_dlss.dll"].Value } else { $null }
        if ($prevNgxMissing -and ([string]$prevNgxMissing.action -in @("replaced_with_backup", "user_modified_with_backup")) -and $prevNgxMissing.originalSha256 -and $prevNgxMissing.backupRelPath) {
            $chkNgxBak = Resolve-ChildRelPath -BaseDir $VuDir -RelPath ([string]$prevNgxMissing.backupRelPath)
            if ((Test-Path -LiteralPath $chkNgxBak -PathType Leaf) -and ((Get-FileSha256Lower -FilePath $chkNgxBak) -eq ([string]$prevNgxMissing.originalSha256).ToLowerInvariant())) {
                $manifestFiles["nvngx_dlss.dll"] = [ordered]@{
                    action          = "user_modified_with_backup"
                    installedSha256 = $null
                    originalSha256  = ([string]$prevNgxMissing.originalSha256).ToLowerInvariant()
                    backupRelPath   = [string]$prevNgxMissing.backupRelPath
                }
            }
        }
        Write-Host "      [WARN] Could not auto-locate nvngx_dlss.dll in local NVIDIA NGX cache. Copy a signed 64-bit nvngx_dlss.dll (v310+ recommended for DLSS 4 Preset K) next to vu.exe." -ForegroundColor Yellow
    }

    # Collect previously installer-created external user.cfg entries ONLY when operating on the exact same confirmed VU root (S18 & S19)
    $carriedExtraCfgs = @()
    if ($isSamePrevVuRoot -and $prevManifest) {
        if ($prevManifest.files.PSObject.Properties["user.cfg"]) {
            $prevPrimaryCfg = $prevManifest.files.PSObject.Properties["user.cfg"].Value
            if (([string]$prevPrimaryCfg.action -eq "installed_new") -and -not [string]::IsNullOrWhiteSpace([string]$prevPrimaryCfg.targetPath)) {
                $carriedExtraCfgs += [PSCustomObject]@{
                    action          = "installed_new"
                    targetPath      = [string]$prevPrimaryCfg.targetPath
                    installedSha256 = ([string]$prevPrimaryCfg.installedSha256).ToLowerInvariant()
                }
            }
        }
        if ($null -ne $prevManifest.additionalUserConfigs) {
            foreach ($ex in @($prevManifest.additionalUserConfigs)) {
                $exDir = Split-Path -Parent ([string]$ex.targetPath)
                $dup = $false
                foreach ($c in $carriedExtraCfgs) {
                    if (Test-SameDirPath -PathA (Split-Path -Parent ([string]$c.targetPath)) -PathB $exDir) { $dup = $true; break }
                }
                if (-not $dup) {
                    $carriedExtraCfgs += [PSCustomObject]@{
                        action          = "installed_new"
                        targetPath      = [string]$ex.targetPath
                        installedSha256 = ([string]$ex.installedSha256).ToLowerInvariant()
                    }
                }
            }
        }
    }

    $extraUserConfigsToSave = @()
    if ($cfgDst) {
        $cfgParentDir = Split-Path -Parent $cfgDst
        $matchedPrevCfgForThisDir = $null
        foreach ($c in $carriedExtraCfgs) {
            if (Test-SameDirPath -PathA (Split-Path -Parent ([string]$c.targetPath)) -PathB $cfgParentDir) {
                $matchedPrevCfgForThisDir = $c
            } else {
                $extraUserConfigsToSave += $c
            }
        }

        $hadCfgBefore = Test-Path -LiteralPath $cfgDst -PathType Leaf
        $manifestFiles["user.cfg"] = Resolve-OwnershipForPreserveOrCreate -TxnId "usercfg" -Key "user.cfg" -DstPath $cfgDst -SrcPath $cfgSrc -MatchedPrevEntry $matchedPrevCfgForThisDir -IncludeTargetPath $true
        if (-not $hadCfgBefore) {
            Write-Host "[3/3] Installed recommended user.cfg (disables blurry FXAA & Motion Blur) -> $cfgDst" -ForegroundColor Green
        } else {
            Write-Host "[3/3] Existing user.cfg found at $cfgDst (preserved untouched)." -ForegroundColor Yellow
        }
    } else {
        if ($isSamePrevVuRoot -and $prevManifest -and $prevManifest.files.PSObject.Properties["user.cfg"]) {
            $manifestFiles["user.cfg"] = $prevManifest.files.PSObject.Properties["user.cfg"].Value
            if ($null -ne $prevManifest.additionalUserConfigs) {
                foreach ($ex in @($prevManifest.additionalUserConfigs)) {
                    $extraUserConfigsToSave += [PSCustomObject]@{
                        action          = "installed_new"
                        targetPath      = [string]$ex.targetPath
                        installedSha256 = ([string]$ex.installedSha256).ToLowerInvariant()
                    }
                }
            }
        }
        Write-Host "[3/3] Tip: Add 'WorldRender.FxaaEnable 0' and 'WorldRender.MotionBlurEnable 0' to your Battlefield 3 user.cfg for crispest Pre-HUD DLAA input." -ForegroundColor Cyan
    }

    $manifestV2 = [ordered]@{
        schemaVersion = 2
        modVersion    = "v3.1.6"
        vuRootPath    = $VuDir
        installedUtc  = [DateTime]::UtcNow.ToString("o")
        files         = $manifestFiles
    }
    if ($extraUserConfigsToSave.Count -gt 0) {
        $manifestV2["additionalUserConfigs"] = @($extraUserConfigsToSave)
    }

    Set-TxnItemWriteStarted -ItemId "manifest" -IntendedSha256 $null
    Write-JsonUtf8NoBom -FilePath $manifestPath -InputObject $manifestV2
    $txnPhase = "committed"
    Set-TxnItemWriteCompleted -ItemId "manifest"
    $txnCommitted = $true

    # Post-commit cleanup runs ONLY after txn.json has been durably persisted with phase="committed" (S15)
    Invoke-PostCommitCleanup -TxnObj ([PSCustomObject]@{ postCommitCleanupRelPaths = @($postCommitCleanupRels) }) -ActiveVuDir $VuDir -ActiveBackupDir $backupDir
} catch {
    $installErr = $_
    if ($txnCommitted) {
        # Installation itself already durably committed; if post-commit cleanup threw, do NOT roll back committed files!
        throw $installErr
    }
    $txnSnapshot = [PSCustomObject]@{
        vuRootPath     = $VuDir
        items          = $txnItems
        newBackupFiles = @($newBackupFiles)
    }
    $rollbackFailures = Invoke-TxnItemsRollback -TxnObj $txnSnapshot -ActiveVuDir $VuDir -ActiveTxnDir $txnDir -ActiveBackupDir $backupDir -IsImmediateRollback $true

    if ($rollbackFailures.Count -eq 0) {
        $allRolledBack = $true
        throw "Failed to complete installation; successfully rolled back all modified files to their pre-install state. Close vu.exe / bf3.exe if running and retry. Details: $($installErr.Exception.Message)"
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

Write-Host "`n[DONE] BF3/VU v3.1.6 Native DX12 DLSS 4 Transformer DLAA installed! (Run with -Uninstall to revert cleanly.) In-game hotkeys: F7 (NVIDIA Watermark), F8 (Telemetry Bar), F10 (AA Mode), F11 (CAS Sharpness)." -ForegroundColor Green
