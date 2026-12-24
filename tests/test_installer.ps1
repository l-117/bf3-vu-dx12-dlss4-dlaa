$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
$psPath   = Join-Path $repoRoot 'install_to_vu.ps1'

$tokens = $null
$parseErrs = $null
[void][System.Management.Automation.Language.Parser]::ParseFile($psPath, [ref]$tokens, [ref]$parseErrs)
if ($parseErrs.Count -gt 0) {
    throw "PowerShell syntax errors in install_to_vu.ps1:`n$($parseErrs | Out-String)"
}

$testRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("bf3_dlss_ci_tests_" + [Guid]::NewGuid().ToString('N').Substring(0, 10))
New-Item -ItemType Directory -Force -Path $testRoot | Out-Null

try {
    # Locate a real Authenticode-signed 64-bit DLL on Windows for genuine Get-ValidatedX64SignedDlssInfo testing
    $mockNgxCache = Join-Path $testRoot 'mock_ngx_cache'
    New-Item -ItemType Directory -Force -Path $mockNgxCache | Out-Null
    $signedSample = $null
    foreach ($cand in @(
        'C:\ProgramData\NVIDIA\NGX\models\dlss\versions\20318480\files\160_E658700.bin',
        (Join-Path $env:SystemRoot 'System32\d3d12.dll'),
        (Join-Path $env:SystemRoot 'System32\dxgi.dll')
    )) {
        if ($cand -and (Test-Path -LiteralPath $cand -PathType Leaf)) {
            $sig = Get-AuthenticodeSignature -LiteralPath $cand -ErrorAction SilentlyContinue
            if ($sig -and $sig.Status -eq 'Valid') {
                $signedSample = $cand
                break
            }
        }
    }
    if (-not $signedSample) {
        throw 'Could not locate a valid Authenticode-signed x64 DLL on this Windows host for installer testing.'
    }
    $cachedDlssPath = Join-Path $mockNgxCache 'nvngx_dlss.dll'
    Copy-Item -LiteralPath $signedSample -Destination $cachedDlssPath -Force
    $cachedDlssSha = (Get-FileHash -LiteralPath $cachedDlssPath -Algorithm SHA256).Hash.ToLowerInvariant()

    function New-Sandbox([string]$Name) {
        $vu = Join-Path $testRoot "$Name\vu"
        $bf = Join-Path $testRoot "$Name\bf3"
        New-Item -ItemType Directory -Force -Path $vu, $bf | Out-Null
        [System.IO.File]::WriteAllBytes((Join-Path $vu 'vu.exe'), [byte[]](1..32))
        [System.IO.File]::WriteAllBytes((Join-Path $bf 'bf3.exe'), [byte[]](1..32))
        return @{ Vu = $vu; Bf = $bf }
    }

    # 1. Fresh install (with user.cfg) -> -Uninstall WITHOUT passing -Bf3GameDir removes everything cleanly
    $s1 = New-Sandbox 's01_fresh'
    & $psPath -VuDir $s1.Vu -Bf3GameDir $s1.Bf -NgxCacheDir $mockNgxCache | Out-Null
    & $psPath -VuDir $s1.Vu -Uninstall | Out-Null
    foreach ($f in @('dxgi.dll', 'bf3_dlss12_worker_x64.exe', 'bf3_ssaa.ini', 'nvngx_dlss.dll', '.bf3_dlss_install_manifest.json')) {
        if (Test-Path -LiteralPath (Join-Path $s1.Vu $f)) { throw "S1 leftover in VU: $f" }
    }
    if (Test-Path -LiteralPath (Join-Path $s1.Bf 'user.cfg')) { throw 'S1 leftover user.cfg in BF3!' }
    Write-Host '[PASS] S01: Fresh install + -Uninstall cleaned all files including external user.cfg'

    # 2. Pre-existing third-party ReShade dxgi.dll + custom ini/cfg + signed user DLSS + unrelated .bak across multi-install
    $s2 = New-Sandbox 's02_reshade'
    [System.IO.File]::WriteAllText((Join-Path $s2.Vu 'dxgi.dll'), 'RESHADE_DXGI_ORIGINAL_A')
    [System.IO.File]::WriteAllText((Join-Path $s2.Vu 'bf3_ssaa.ini'), 'USER_CUSTOM_INI')
    Copy-Item -LiteralPath $cachedDlssPath -Destination (Join-Path $s2.Vu 'nvngx_dlss.dll') -Force
    [System.IO.File]::WriteAllText((Join-Path $s2.Vu 'nvngx_dlss.dll.bak'), 'USER_UNRELATED_DOT_BAK')
    [System.IO.File]::WriteAllText((Join-Path $s2.Bf 'user.cfg'), 'USER_CUSTOM_CFG')

    & $psPath -VuDir $s2.Vu -Bf3GameDir $s2.Bf -NgxCacheDir $mockNgxCache | Out-Null
    & $psPath -VuDir $s2.Vu -Bf3GameDir $s2.Bf -NgxCacheDir $mockNgxCache | Out-Null
    & $psPath -VuDir $s2.Vu -Uninstall | Out-Null

    if ([System.IO.File]::ReadAllText((Join-Path $s2.Vu 'dxgi.dll')) -ne 'RESHADE_DXGI_ORIGINAL_A') { throw 'S2 ReShade dxgi.dll not restored' }
    if ([System.IO.File]::ReadAllText((Join-Path $s2.Vu 'bf3_ssaa.ini')) -ne 'USER_CUSTOM_INI') { throw 'S2 user ini modified' }
    if (((Get-FileHash (Join-Path $s2.Vu 'nvngx_dlss.dll') -Algorithm SHA256).Hash.ToLowerInvariant()) -ne $cachedDlssSha) { throw 'S2 user DLSS modified' }
    if ([System.IO.File]::ReadAllText((Join-Path $s2.Vu 'nvngx_dlss.dll.bak')) -ne 'USER_UNRELATED_DOT_BAK') { throw 'S2 unrelated .bak touched' }
    if ([System.IO.File]::ReadAllText((Join-Path $s2.Bf 'user.cfg')) -ne 'USER_CUSTOM_CFG') { throw 'S2 user.cfg modified' }
    Write-Host '[PASS] S02: Third-party dxgi.dll restored across multi-install & unrelated .bak untouched'

    # 3. Replaced older/unverified user nvngx_dlss.dll restored without touching user .bak
    $s3 = New-Sandbox 's03_replace_ngx'
    [System.IO.File]::WriteAllText((Join-Path $s3.Vu 'nvngx_dlss.dll'), 'USER_OLD_DLSS_BYTES')
    [System.IO.File]::WriteAllText((Join-Path $s3.Vu 'nvngx_dlss.dll.bak'), 'USER_UNRELATED_DOT_BAK_3')
    & $psPath -VuDir $s3.Vu -NgxCacheDir $mockNgxCache | Out-Null
    & $psPath -VuDir $s3.Vu -Uninstall | Out-Null
    if ([System.IO.File]::ReadAllText((Join-Path $s3.Vu 'nvngx_dlss.dll')) -ne 'USER_OLD_DLSS_BYTES') { throw 'S3 old user DLSS not restored' }
    if ([System.IO.File]::ReadAllText((Join-Path $s3.Vu 'nvngx_dlss.dll.bak')) -ne 'USER_UNRELATED_DOT_BAK_3') { throw 'S3 unrelated .bak modified' }
    Write-Host '[PASS] S03: Replaced user nvngx_dlss.dll restored cleanly from content-addressed .original'

    # 4. Post-install user-upgraded nvngx_dlss.dll & user-edited user.cfg preserved on -Uninstall
    $s4 = New-Sandbox 's04_post_mod'
    & $psPath -VuDir $s4.Vu -Bf3GameDir $s4.Bf -NgxCacheDir $mockNgxCache | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $s4.Vu 'nvngx_dlss.dll'), 'USER_NEWER_DLSS_AFTER_INSTALL')
    [System.IO.File]::AppendAllText((Join-Path $s4.Bf 'user.cfg'), "`nGameTime.MaxVariableFps 240`n")
    & $psPath -VuDir $s4.Vu -Uninstall | Out-Null
    if ([System.IO.File]::ReadAllText((Join-Path $s4.Vu 'nvngx_dlss.dll')) -ne 'USER_NEWER_DLSS_AFTER_INSTALL') { throw 'S4 upgraded DLSS lost' }
    if ([System.IO.File]::ReadAllText((Join-Path $s4.Bf 'user.cfg')) -notmatch 'MaxVariableFps 240') { throw 'S4 edited user.cfg lost' }
    Write-Host '[PASS] S04: Post-install user-upgraded DLSS & edited user.cfg preserved on -Uninstall'

    # 5. Missing & corrupt JSON manifest fail-closed
    $s5 = New-Sandbox 's05_bad_manifest'
    [System.IO.File]::WriteAllText((Join-Path $s5.Vu 'dxgi.dll'), 'FOREIGN_DXGI')
    [System.IO.File]::WriteAllText((Join-Path $s5.Vu 'bf3_ssaa.ini'), 'FOREIGN_INI')
    $ok5a = $false; try { & $psPath -VuDir $s5.Vu -Uninstall } catch { $ok5a = $true }
    if (-not $ok5a -or -not (Test-Path (Join-Path $s5.Vu 'dxgi.dll'))) { throw 'S5a failed' }
    [System.IO.File]::WriteAllText((Join-Path $s5.Vu '.bf3_dlss_install_manifest.json'), '{ broken')
    $ok5b = $false; try { & $psPath -VuDir $s5.Vu -Uninstall } catch { $ok5b = $true }
    if (-not $ok5b -or -not (Test-Path (Join-Path $s5.Vu 'dxgi.dll'))) { throw 'S5b failed' }
    Write-Host '[PASS] S05: Missing & corrupt manifest failed closed with 0 deletions'

    # 6. Missing .original backup aborts before modifying files & preserves manifest
    $s6 = New-Sandbox 's06_missing_bak'
    [System.IO.File]::WriteAllText((Join-Path $s6.Vu 'dxgi.dll'), 'ORIG_DXGI_6')
    & $psPath -VuDir $s6.Vu -NgxCacheDir $mockNgxCache | Out-Null
    Remove-Item (Join-Path $s6.Vu '.bf3_dlss_backup\*') -Force
    $err6 = ''; try { & $psPath -VuDir $s6.Vu -Uninstall } catch { $err6 = $_.Exception.Message }
    if ($err6 -notmatch 'Uninstallation incomplete' -or -not (Test-Path (Join-Path $s6.Vu '.bf3_dlss_install_manifest.json')) -or -not (Test-Path (Join-Path $s6.Vu 'bf3_dlss12_worker_x64.exe'))) {
        throw "S6 failed: err=$err6"
    }
    Write-Host '[PASS] S06: Missing .original backup aborted pre-flight before deleting any mod files'

    # 7. Single-failure rollback (running worker.exe FileShare.Read lock)
    $s7 = New-Sandbox 's07_single_rollback'
    [System.IO.File]::WriteAllText((Join-Path $s7.Vu 'dxgi.dll'), 'OLD_DXGI_7')
    [System.IO.File]::WriteAllText((Join-Path $s7.Vu 'bf3_dlss12_worker_x64.exe'), 'OLD_WORKER_7')
    $lk7 = [System.IO.File]::Open((Join-Path $s7.Vu 'bf3_dlss12_worker_x64.exe'), 'Open', 'Read', 'Read')
    $err7 = ''
    try { & $psPath -VuDir $s7.Vu -NgxCacheDir $mockNgxCache } catch { $err7 = $_.Exception.Message } finally { $lk7.Close() }
    if ($err7 -notmatch 'successfully rolled back' -or ([System.IO.File]::ReadAllText((Join-Path $s7.Vu 'dxgi.dll')) -ne 'OLD_DXGI_7') -or (Test-Path (Join-Path $s7.Vu '.bf3_dlss_txn')) -or (Test-Path (Join-Path $s7.Vu '.bf3_dlss_backup'))) {
        throw "S7 failed: err=$err7"
    }
    Write-Host '[PASS] S07: Single-failure rolled back cleanly and removed temporary directories'

    # 8. Double-failure + blocked retry + -Recover + Round 6 P2 #5 (post-failure user-added DLSS & edited INI preserved by writeStarted=false!)
    $s8 = New-Sandbox 's08_double_fail_and_post_edit'
    [System.IO.File]::WriteAllText((Join-Path $s8.Vu 'dxgi.dll'), 'ORIG_DXGI_8')
    [System.IO.File]::WriteAllText((Join-Path $s8.Vu 'bf3_dlss12_worker_x64.exe'), 'ORIG_WORKER_8')
    [System.IO.File]::WriteAllText((Join-Path $s8.Vu 'bf3_ssaa.ini'), 'ORIG_INI_8')

    $err8a = & {
        $vuP = $s8.Vu
        $dxgiT = Join-Path $vuP 'dxgi.dll'
        $workT = Join-Path $vuP 'bf3_dlss12_worker_x64.exe'
        $dxgiTxn = Join-Path $vuP '.bf3_dlss_txn\dxgi.txn_bak'
        function Copy-Item {
            param([string]$LiteralPath, [string]$Destination, [switch]$Force)
            if ($Destination -eq $workT -and $LiteralPath -notlike '*.txn_bak' -and $LiteralPath -notlike '*.original') {
                throw [System.IO.IOException]::new('Simulated lock on worker.exe')
            }
            if ($LiteralPath -eq $dxgiTxn -and $Destination -eq $dxgiT) {
                throw [System.IO.IOException]::new('Simulated lock on dxgi.dll rollback')
            }
            Microsoft.PowerShell.Management\Copy-Item -LiteralPath $LiteralPath -Destination $Destination -Force:$Force
        }
        try { & $psPath -VuDir $vuP -NgxCacheDir $mockNgxCache; return 'NO_ERR' } catch { return $_.Exception.Message }
    }
    if ($err8a -notmatch 'CRITICAL: Installation failed AND automatic rollback was incomplete') { throw "S8a wrong err: $err8a" }

    # Retry without -Recover MUST block without overwriting backup
    $err8b = ''; try { & $psPath -VuDir $s8.Vu -NgxCacheDir $mockNgxCache } catch { $err8b = $_.Exception.Message }
    if ($err8b -notmatch 'Refusing to overwrite existing recovery backups') { throw "S8b did not block: $err8b" }

    # Before running -Recover, user edits bf3_ssaa.ini and drops in their own nvngx_dlss.dll (neither was writeStarted!)
    [System.IO.File]::WriteAllText((Join-Path $s8.Vu 'bf3_ssaa.ini'), 'USER_EDITED_INI_AFTER_CRASH')
    [System.IO.File]::WriteAllText((Join-Path $s8.Vu 'nvngx_dlss.dll'), 'USER_ADDED_DLSS_AFTER_CRASH')

    & $psPath -VuDir $s8.Vu -Recover | Out-Null
    if ([System.IO.File]::ReadAllText((Join-Path $s8.Vu 'dxgi.dll')) -ne 'ORIG_DXGI_8') { throw 'S8c dxgi.dll not recovered' }
    if ([System.IO.File]::ReadAllText((Join-Path $s8.Vu 'bf3_ssaa.ini')) -ne 'USER_EDITED_INI_AFTER_CRASH') { throw 'S8c user post-crash INI edit reverted!' }
    if (-not (Test-Path (Join-Path $s8.Vu 'nvngx_dlss.dll')) -or ([System.IO.File]::ReadAllText((Join-Path $s8.Vu 'nvngx_dlss.dll')) -ne 'USER_ADDED_DLSS_AFTER_CRASH')) {
        throw 'S8c user post-crash added nvngx_dlss.dll was deleted by -Recover!'
    }
    Write-Host '[PASS] S08: Double-failure blocked retry, recovered dxgi.dll, and preserved post-crash user INI & DLSS'

    # 9. Round 6 P1 #1: Upgrade from Manifest v1 (v3.1.3) -> v3.1.5 -> -Uninstall leaves ZERO old mod files!
    $s9 = New-Sandbox 's09_v313_upgrade'
    Copy-Item (Join-Path $repoRoot 'config\bf3_ssaa.ini') (Join-Path $s9.Vu 'bf3_ssaa.ini') -Force
    Copy-Item (Join-Path $repoRoot 'config\user.cfg') (Join-Path $s9.Bf 'user.cfg') -Force
    Copy-Item $cachedDlssPath (Join-Path $s9.Vu 'nvngx_dlss.dll') -Force

    $fakeOldDxgi = Join-Path $s9.Vu 'dxgi.dll'
    $fakeOldWork = Join-Path $s9.Vu 'bf3_dlss12_worker_x64.exe'
    [System.IO.File]::WriteAllBytes($fakeOldDxgi, ([byte[]](0..255) * 32))
    [System.IO.File]::WriteAllBytes($fakeOldWork, ([byte[]](255..0) * 32))
    $v1Json = '{"schemaVersion":1,"modVersion":"v3.1.3","iniCreatedByInstaller":true,"ngxAction":"installed_new"}'
    [System.IO.File]::WriteAllText((Join-Path $s9.Vu '.bf3_dlss_install_manifest.json'), $v1Json, (New-Object System.Text.UTF8Encoding($false)))

    $dSha = (Get-FileHash $fakeOldDxgi -Algorithm SHA256).Hash.ToLowerInvariant()
    $wSha = (Get-FileHash $fakeOldWork -Algorithm SHA256).Hash.ToLowerInvariant()
    $patchedDir = Join-Path $testRoot 's09_upgrader'
    New-Item -ItemType Directory -Force -Path $patchedDir | Out-Null
    $patchedPs = Join-Path $patchedDir 'install_to_vu.ps1'
    $rawScript = Get-Content -LiteralPath $psPath -Raw -Encoding UTF8
    $rawScript = $rawScript.Replace('foreach ($pair in @(', "foreach (`$pair in @(`n    @{ Ver = `"s09_mock`"; Dxgi = `"$dSha`"; Worker = `"$wSha`" },")
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\dxgi.dll') -Destination (Join-Path $patchedDir 'dxgi.dll') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_dlss12_worker_x64.exe') -Destination (Join-Path $patchedDir 'bf3_dlss12_worker_x64.exe') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_ssaa.ini') -Destination (Join-Path $patchedDir 'bf3_ssaa.ini') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\user.cfg') -Destination (Join-Path $patchedDir 'user.cfg') -Force
    [System.IO.File]::WriteAllText($patchedPs, $rawScript, (New-Object System.Text.UTF8Encoding($false)))

    & $patchedPs -VuDir $s9.Vu -Bf3GameDir $s9.Bf -NgxCacheDir $mockNgxCache | Out-Null
    & $psPath -VuDir $s9.Vu -Uninstall | Out-Null
    foreach ($f in @('dxgi.dll', 'bf3_dlss12_worker_x64.exe', 'bf3_ssaa.ini', 'nvngx_dlss.dll', '.bf3_dlss_install_manifest.json')) {
        if (Test-Path -LiteralPath (Join-Path $s9.Vu $f)) { throw "S9 FAILED: v3.1.3->v3.1.5->Uninstall left behind '$f'!" }
    }
    if (Test-Path -LiteralPath (Join-Path $s9.Bf 'user.cfg')) { throw 'S9 FAILED: user.cfg left behind after v3.1.3->v3.1.5->Uninstall!' }
    Write-Host '[PASS] S09: v3.1.3 (Manifest v1) -> v3.1.5 upgrade -> -Uninstall removed 100% of old & new mod files'

    # 10. Round 6 P1 #2: Copied VU directory (DirA -> DirB) -> -Uninstall in DirB MUST NOT delete files in DirA or shared BF3 user.cfg!
    $s10 = New-Sandbox 's10_copied_dir'
    & $psPath -VuDir $s10.Vu -Bf3GameDir $s10.Bf -NgxCacheDir $mockNgxCache | Out-Null
    $vuCopy = Join-Path $testRoot 's10_copied_dir\vu_copy'
    Copy-Item -LiteralPath $s10.Vu -Destination $vuCopy -Recurse -Force
    & $psPath -VuDir $vuCopy -Uninstall | Out-Null

    if (-not (Test-Path (Join-Path $s10.Vu 'dxgi.dll')) -or -not (Test-Path (Join-Path $s10.Vu 'bf3_dlss12_worker_x64.exe')) -or -not (Test-Path (Join-Path $s10.Bf 'user.cfg'))) {
        throw 'S10 FAILED: Uninstalling copied directory deleted files in original directory!'
    }
    if ((Test-Path (Join-Path $vuCopy 'dxgi.dll')) -or (Test-Path (Join-Path $vuCopy 'bf3_dlss12_worker_x64.exe')) -or (Test-Path (Join-Path $vuCopy '.bf3_dlss_install_manifest.json'))) {
        throw 'S10 FAILED: Copied directory was not uninstalled locally!'
    }
    Write-Host '[PASS] S10: Uninstalling a copied VU directory operated strictly inside the copy without touching original'

    # 11. Round 6 P1 #3: Immutable original backup A preserved when user replaces dxgi.dll with B and reinstall fails & rolls back!
    $s11 = New-Sandbox 's11_immutable_orig'
    [System.IO.File]::WriteAllText((Join-Path $s11.Vu 'dxgi.dll'), 'THIRD_PARTY_A_ORIGINAL')
    $shaA = (Get-FileHash (Join-Path $s11.Vu 'dxgi.dll') -Algorithm SHA256).Hash.ToLowerInvariant()
    & $psPath -VuDir $s11.Vu -NgxCacheDir $mockNgxCache | Out-Null

    # User manually replaces dxgi.dll with B
    [System.IO.File]::WriteAllText((Join-Path $s11.Vu 'dxgi.dll'), 'THIRD_PARTY_B_REPLACEMENT')
    # Reinstall fails when writing user.cfg -> rolls back
    $err11 = & {
        $vuP = $s11.Vu
        $bfP = $s11.Bf
        $cfgTarget = Join-Path $bfP 'user.cfg'
        function Copy-Item {
            param([string]$LiteralPath, [string]$Destination, [switch]$Force)
            if ($Destination -eq $cfgTarget) {
                throw [System.IO.IOException]::new('Simulated failure writing user.cfg')
            }
            Microsoft.PowerShell.Management\Copy-Item -LiteralPath $LiteralPath -Destination $Destination -Force:$Force
        }
        try { & $psPath -VuDir $vuP -Bf3GameDir $bfP -NgxCacheDir $mockNgxCache; return 'NO_ERR' } catch { return $_.Exception.Message }
    }
    if ($err11 -notmatch 'successfully rolled back') { throw "S11 expected rollback, got: $err11" }
    if ([System.IO.File]::ReadAllText((Join-Path $s11.Vu 'dxgi.dll')) -ne 'THIRD_PARTY_B_REPLACEMENT') { throw 'S11 current dxgi.dll not rolled back to B' }
    $man11 = Get-Content (Join-Path $s11.Vu '.bf3_dlss_install_manifest.json') -Raw | ConvertFrom-Json
    $origRel11 = [string]$man11.files.'dxgi.dll'.backupRelPath
    $origFull11 = Join-Path $s11.Vu ($origRel11 -replace '/', '\')
    if ([System.IO.File]::ReadAllText($origFull11) -ne 'THIRD_PARTY_A_ORIGINAL' -or ([string]$man11.files.'dxgi.dll'.originalSha256 -ne $shaA)) {
        throw 'S11 FAILED: Permanent original backup A was overwritten or out of sync with manifest!'
    }
    Write-Host '[PASS] S11: Permanent original backup A stayed 100% immutable after user replaced with B and reinstall failed'

    # 12. Round 6 P2 #4: Entry-level strict Manifest v2 validation (missing installedSha256 on replaced_with_backup)
    $s12 = New-Sandbox 's12_partial_manifest'
    [System.IO.File]::WriteAllText((Join-Path $s12.Vu 'dxgi.dll'), 'ORIG_A_12')
    & $psPath -VuDir $s12.Vu -NgxCacheDir $mockNgxCache | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $s12.Vu 'dxgi.dll'), 'USER_NEW_12')
    $m12Path = Join-Path $s12.Vu '.bf3_dlss_install_manifest.json'
    $m12 = Get-Content $m12Path -Raw | ConvertFrom-Json
    $m12.files.'dxgi.dll'.installedSha256 = ''
    [System.IO.File]::WriteAllText($m12Path, ($m12 | ConvertTo-Json -Depth 8), (New-Object System.Text.UTF8Encoding($false)))
    $ok12 = $false; try { & $psPath -VuDir $s12.Vu -Uninstall } catch { $ok12 = $true }
    if (-not $ok12 -or ([System.IO.File]::ReadAllText((Join-Path $s12.Vu 'dxgi.dll')) -ne 'USER_NEW_12')) {
        throw 'S12 FAILED: Entry-level incomplete manifest overwrote USER_NEW_12!'
    }
    Write-Host '[PASS] S12: Entry-level Manifest v2 schema check blocked missing installedSha256 overwrite'

    # 13. Round 6 P2 #6: Structurally corrupt txn.json ("{}") on -Recover MUST throw and preserve .bf3_dlss_txn backups!
    $s13 = New-Sandbox 's13_empty_txn_json'
    New-Item -ItemType Directory -Force -Path (Join-Path $s13.Vu '.bf3_dlss_txn') | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $s13.Vu '.bf3_dlss_txn\dxgi.txn_bak'), 'PRECIOUS_TXN_BACKUP_13')
    [System.IO.File]::WriteAllText((Join-Path $s13.Vu '.bf3_dlss_txn\txn.json'), '{}')
    $ok13 = $false; try { & $psPath -VuDir $s13.Vu -Recover } catch { $ok13 = $true }
    if (-not $ok13 -or -not (Test-Path (Join-Path $s13.Vu '.bf3_dlss_txn\dxgi.txn_bak'))) {
        throw 'S13 FAILED: Empty {} txn.json deleted .bf3_dlss_txn backup directory!'
    }
    Write-Host '[PASS] S13: Structurally empty {} txn.json rejected by Read-TransactionStrict and preserved backups'

    # 14. Round 7 P1-1: Chained upgrade through poisoned v3.1.4 Manifest v2 (where official mod pair was stored as replaced_with_backup) -> v3.1.6 -> -Uninstall leaves 0 files!
    $s14 = New-Sandbox 's14_v314_poisoned_chain'
    New-Item -ItemType Directory -Force -Path (Join-Path $s14.Vu '.bf3_dlss_backup') | Out-Null
    $oldModDxgiBak = Join-Path $s14.Vu '.bf3_dlss_backup\dxgi.dll.original'
    $oldModWorkBak = Join-Path $s14.Vu '.bf3_dlss_backup\bf3_dlss12_worker_x64.exe.original'
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\dxgi.dll') -Destination $oldModDxgiBak -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_dlss12_worker_x64.exe') -Destination $oldModWorkBak -Force
    $oldModDxgiSha = (Get-FileHash $oldModDxgiBak -Algorithm SHA256).Hash.ToLowerInvariant()
    $oldModWorkSha = (Get-FileHash $oldModWorkBak -Algorithm SHA256).Hash.ToLowerInvariant()

    [System.IO.File]::WriteAllBytes((Join-Path $s14.Vu 'dxgi.dll'), ([byte[]](10..209) * 30))
    [System.IO.File]::WriteAllBytes((Join-Path $s14.Vu 'bf3_dlss12_worker_x64.exe'), ([byte[]](209..10) * 30))
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_ssaa.ini') -Destination (Join-Path $s14.Vu 'bf3_ssaa.ini') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\user.cfg') -Destination (Join-Path $s14.Bf 'user.cfg') -Force
    $midDxgiSha = (Get-FileHash (Join-Path $s14.Vu 'dxgi.dll') -Algorithm SHA256).Hash.ToLowerInvariant()
    $midWorkSha = (Get-FileHash (Join-Path $s14.Vu 'bf3_dlss12_worker_x64.exe') -Algorithm SHA256).Hash.ToLowerInvariant()
    $defIniSha  = (Get-FileHash (Join-Path $s14.Vu 'bf3_ssaa.ini') -Algorithm SHA256).Hash.ToLowerInvariant()
    $defCfgSha  = (Get-FileHash (Join-Path $s14.Bf 'user.cfg') -Algorithm SHA256).Hash.ToLowerInvariant()

    # Simulate exact v3.1.4 Manifest v2 (no top-level vuRootPath, local targetPath fields, poisoned replaced_with_backup + preserved_existing)
    $poisonedV314 = [ordered]@{
        schemaVersion = 2
        modVersion    = 'v3.1.4'
        files         = [ordered]@{
            'dxgi.dll' = [ordered]@{
                action          = 'replaced_with_backup'
                targetPath      = (Join-Path $s14.Vu 'dxgi.dll')
                installedSha256 = $midDxgiSha
                originalSha256  = $oldModDxgiSha
                backupRelPath   = '.bf3_dlss_backup/dxgi.dll.original'
            }
            'bf3_dlss12_worker_x64.exe' = [ordered]@{
                action          = 'replaced_with_backup'
                targetPath      = (Join-Path $s14.Vu 'bf3_dlss12_worker_x64.exe')
                installedSha256 = $midWorkSha
                originalSha256  = $oldModWorkSha
                backupRelPath   = '.bf3_dlss_backup/bf3_dlss12_worker_x64.exe.original'
            }
            'bf3_ssaa.ini' = [ordered]@{
                action          = 'preserved_existing'
                targetPath      = (Join-Path $s14.Vu 'bf3_ssaa.ini')
                installedSha256 = $null
                originalSha256  = $defIniSha
                backupRelPath   = $null
            }
            'user.cfg' = [ordered]@{
                action          = 'preserved_existing'
                targetPath      = (Join-Path $s14.Bf 'user.cfg')
                installedSha256 = $null
                originalSha256  = $defCfgSha
                backupRelPath   = $null
            }
        }
    }
    [System.IO.File]::WriteAllText((Join-Path $s14.Vu '.bf3_dlss_install_manifest.json'), ($poisonedV314 | ConvertTo-Json -Depth 8), (New-Object System.Text.UTF8Encoding($false)))

    $emptyNgxCache = Join-Path $testRoot 'empty_ngx_cache'
    New-Item -ItemType Directory -Force -Path $emptyNgxCache | Out-Null

    & $psPath -VuDir $s14.Vu -Bf3GameDir $s14.Bf -NgxCacheDir $emptyNgxCache | Out-Null
    & $psPath -VuDir $s14.Vu -Uninstall | Out-Null
    foreach ($f in @('dxgi.dll', 'bf3_dlss12_worker_x64.exe', 'bf3_ssaa.ini', '.bf3_dlss_install_manifest.json', '.bf3_dlss_backup')) {
        if (Test-Path -LiteralPath (Join-Path $s14.Vu $f)) { throw "S14 FAILED: Poisoned v3.1.4 upgrade chain left behind '$f'!" }
    }
    if (Test-Path -LiteralPath (Join-Path $s14.Bf 'user.cfg')) { throw 'S14 FAILED: user.cfg left behind after poisoned v3.1.4 upgrade chain!' }
    Write-Host '[PASS] S14: Chained v3.1.3 -> v3.1.4 (poisoned Manifest v2) -> v3.1.6 -> -Uninstall cleaned 100% of mod files'

    # 15. Round 7 P1-2B: Post-commit .bf3_dlss_txn cleanup failure after v1 .bak migration -> -Recover MUST preserve .original & Manifest v2!
    $s15 = New-Sandbox 's15_committed_txn_recover'
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\dxgi.dll') -Destination (Join-Path $s15.Vu 'dxgi.dll') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_dlss12_worker_x64.exe') -Destination (Join-Path $s15.Vu 'bf3_dlss12_worker_x64.exe') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_ssaa.ini') -Destination (Join-Path $s15.Vu 'bf3_ssaa.ini') -Force
    Copy-Item -LiteralPath $cachedDlssPath -Destination (Join-Path $s15.Vu 'nvngx_dlss.dll') -Force
    [System.IO.File]::WriteAllText((Join-Path $s15.Vu 'nvngx_dlss.dll.bak'), 'USER_PRECIOUS_DLSS_A_15')
    [System.IO.File]::WriteAllText((Join-Path $s15.Vu '.bf3_dlss_install_manifest.json'), '{"schemaVersion":1,"modVersion":"v3.1.3","iniCreatedByInstaller":true,"ngxAction":"replaced_with_backup"}', (New-Object System.Text.UTF8Encoding($false)))

    & {
        $vuP = $s15.Vu
        $txnTarget = Join-Path $vuP '.bf3_dlss_txn'
        function Remove-Item {
            param([string]$LiteralPath, [switch]$Recurse, [switch]$Force, $ErrorAction)
            if ($LiteralPath -eq $txnTarget) {
                return
            }
            Microsoft.PowerShell.Management\Remove-Item -LiteralPath $LiteralPath -Recurse:$Recurse -Force:$Force
        }
        & $psPath -VuDir $vuP -NgxCacheDir $mockNgxCache | Out-Null
    }
    if (-not (Test-Path (Join-Path $s15.Vu '.bf3_dlss_txn\txn.json')) -or (Test-Path (Join-Path $s15.Vu 'nvngx_dlss.dll.bak'))) {
        throw 'S15 setup did not reach post-commit leftover txn.json state'
    }
    & $psPath -VuDir $s15.Vu -Recover | Out-Null
    if (Test-Path (Join-Path $s15.Vu '.bf3_dlss_txn')) { throw 'S15 -Recover did not clean leftover committed .bf3_dlss_txn' }
    $man15 = Get-Content (Join-Path $s15.Vu '.bf3_dlss_install_manifest.json') -Raw | ConvertFrom-Json
    if ($man15.schemaVersion -ne 2) { throw 'S15 FAILED: -Recover reverted committed Manifest v2 back to v1!' }
    & $psPath -VuDir $s15.Vu -Uninstall | Out-Null
    if ([System.IO.File]::ReadAllText((Join-Path $s15.Vu 'nvngx_dlss.dll')) -ne 'USER_PRECIOUS_DLSS_A_15') {
        throw 'S15 FAILED: Original DLSS backup A was lost after committed -Recover + -Uninstall!'
    }
    Write-Host '[PASS] S15: Persistent phase=committed in txn.json prevented -Recover from deleting migrated .original backup'

    # 16. Round 7 P1-2A: v1 replaced_with_backup + user manually upgraded DLSS B -> C (no driver cache candidate) -> -Uninstall preserves C & keeps backup A!
    $s16 = New-Sandbox 's16_v1_user_upgraded_dlss'
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\dxgi.dll') -Destination (Join-Path $s16.Vu 'dxgi.dll') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_dlss12_worker_x64.exe') -Destination (Join-Path $s16.Vu 'bf3_dlss12_worker_x64.exe') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_ssaa.ini') -Destination (Join-Path $s16.Vu 'bf3_ssaa.ini') -Force
    [System.IO.File]::WriteAllText((Join-Path $s16.Vu 'nvngx_dlss.dll.bak'), 'USER_ORIGINAL_DLSS_A_16')
    [System.IO.File]::WriteAllText((Join-Path $s16.Vu 'nvngx_dlss.dll'), 'USER_MANUALLY_UPGRADED_DLSS_C_16')
    [System.IO.File]::WriteAllText((Join-Path $s16.Vu '.bf3_dlss_install_manifest.json'), '{"schemaVersion":1,"modVersion":"v3.1.3","iniCreatedByInstaller":true,"ngxAction":"replaced_with_backup"}', (New-Object System.Text.UTF8Encoding($false)))

    & $psPath -VuDir $s16.Vu -NgxCacheDir $emptyNgxCache | Out-Null
    & $psPath -VuDir $s16.Vu -Uninstall | Out-Null
    if ([System.IO.File]::ReadAllText((Join-Path $s16.Vu 'nvngx_dlss.dll')) -ne 'USER_MANUALLY_UPGRADED_DLSS_C_16') {
        throw 'S16 FAILED: Uninstallation overwrote user-upgraded DLSS C with older backup A!'
    }
    $shaA16 = (Get-FileHash -InputStream ([System.IO.MemoryStream]::new([System.Text.Encoding]::UTF8.GetBytes('USER_ORIGINAL_DLSS_A_16'))) -Algorithm SHA256).Hash.ToLowerInvariant().Substring(0, 16)
    $keptBak16 = Join-Path $s16.Vu ".bf3_dlss_backup\nvngx_dlss.dll.$shaA16.original"
    if (-not (Test-Path -LiteralPath $keptBak16) -or ([System.IO.File]::ReadAllText($keptBak16) -ne 'USER_ORIGINAL_DLSS_A_16')) {
        throw 'S16 FAILED: Original backup A was not retained in .bf3_dlss_backup!'
    }
    Write-Host '[PASS] S16: User-upgraded DLSS C preserved during v1 migration + -Uninstall while retaining backup A'

    # 17. Round 7 P1-2C: Pre-existing corrupted .original target during v1 .bak migration MUST abort before deleting nvngx_dlss.dll.bak!
    $s17 = New-Sandbox 's17_corrupt_preexisting_orig'
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\dxgi.dll') -Destination (Join-Path $s17.Vu 'dxgi.dll') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_dlss12_worker_x64.exe') -Destination (Join-Path $s17.Vu 'bf3_dlss12_worker_x64.exe') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_ssaa.ini') -Destination (Join-Path $s17.Vu 'bf3_ssaa.ini') -Force
    [System.IO.File]::WriteAllText((Join-Path $s17.Vu 'nvngx_dlss.dll.bak'), 'INTACT_DOT_BAK_A_17')
    [System.IO.File]::WriteAllText((Join-Path $s17.Vu 'nvngx_dlss.dll'), 'CURRENT_DLSS_17')
    [System.IO.File]::WriteAllText((Join-Path $s17.Vu '.bf3_dlss_install_manifest.json'), '{"schemaVersion":1,"modVersion":"v3.1.3","iniCreatedByInstaller":true,"ngxAction":"replaced_with_backup"}', (New-Object System.Text.UTF8Encoding($false)))
    $sha17 = (Get-FileHash (Join-Path $s17.Vu 'nvngx_dlss.dll.bak') -Algorithm SHA256).Hash.ToLowerInvariant().Substring(0, 16)
    New-Item -ItemType Directory -Force -Path (Join-Path $s17.Vu '.bf3_dlss_backup') | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $s17.Vu ".bf3_dlss_backup\nvngx_dlss.dll.$sha17.original"), 'CORRUPTED_PREEXISTING_ORIGINAL')

    $err17 = ''; try { & $psPath -VuDir $s17.Vu -NgxCacheDir $emptyNgxCache } catch { $err17 = $_.Exception.Message }
    if ($err17 -notmatch 'Immutable backup integrity conflict' -or -not (Test-Path (Join-Path $s17.Vu 'nvngx_dlss.dll.bak')) -or ([System.IO.File]::ReadAllText((Join-Path $s17.Vu 'nvngx_dlss.dll.bak')) -ne 'INTACT_DOT_BAK_A_17')) {
        throw "S17 FAILED: Corrupted pre-existing .original did not abort safely or lost .bak! err=$err17"
    }
    Write-Host '[PASS] S17: Pre-existing corrupted .original detected via SHA-256 and preserved intact nvngx_dlss.dll.bak'

    # 18. Round 7 P1-3a: Copied v3.1.4 folder (manifest lacking vuRootPath) upgraded in CopyB -> -Uninstall in CopyB MUST NOT delete DirA's user.cfg!
    $s18 = New-Sandbox 's18_copied_v314_dir'
    & $psPath -VuDir $s18.Vu -Bf3GameDir $s18.Bf -NgxCacheDir $emptyNgxCache | Out-Null
    # Strip top-level vuRootPath and add v3.1.4-style local targetPath on dxgi.dll
    $m18Path = Join-Path $s18.Vu '.bf3_dlss_install_manifest.json'
    $m18 = Get-Content $m18Path -Raw | ConvertFrom-Json
    $m18.PSObject.Properties.Remove('vuRootPath')
    $m18.modVersion = 'v3.1.4'
    $m18.files.'dxgi.dll' | Add-Member -NotePropertyName 'targetPath' -NotePropertyValue (Join-Path $s18.Vu 'dxgi.dll') -Force
    [System.IO.File]::WriteAllText($m18Path, ($m18 | ConvertTo-Json -Depth 8), (New-Object System.Text.UTF8Encoding($false)))

    $vuCopy18 = Join-Path $testRoot 's18_copied_v314_dir\vu_copy_b'
    Copy-Item -LiteralPath $s18.Vu -Destination $vuCopy18 -Recurse -Force
    & $psPath -VuDir $vuCopy18 -NgxCacheDir $emptyNgxCache | Out-Null
    & $psPath -VuDir $vuCopy18 -Uninstall | Out-Null
    if (-not (Test-Path (Join-Path $s18.Bf 'user.cfg')) -or -not (Test-Path (Join-Path $s18.Vu 'dxgi.dll'))) {
        throw 'S18 FAILED: Upgrading & uninstalling copied v3.1.4 directory deleted original user.cfg!'
    }
    Write-Host '[PASS] S18: Inferred original VU root from v3.1.4 local targetPath and isolated external user.cfg on copy upgrade'

    # 19. Round 7 P1-3b: Same VU switching -Bf3GameDir BfA -> BfB (where BfB\user.cfg pre-existed with identical bytes) -> cleans BfA, preserves BfB!
    $s19 = New-Sandbox 's19_switch_bf3_dir'
    $bf19B = Join-Path $testRoot 's19_switch_bf3_dir\bf3_b'
    New-Item -ItemType Directory -Force -Path $bf19B | Out-Null
    [System.IO.File]::WriteAllBytes((Join-Path $bf19B 'bf3.exe'), [byte[]](1..32))
    # Pre-existing user-owned user.cfg in BfB with identical default bytes!
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\user.cfg') -Destination (Join-Path $bf19B 'user.cfg') -Force

    & $psPath -VuDir $s19.Vu -Bf3GameDir $s19.Bf -NgxCacheDir $emptyNgxCache | Out-Null
    if (-not (Test-Path (Join-Path $s19.Bf 'user.cfg'))) { throw 'S19 setup did not create BfA\user.cfg' }
    & $psPath -VuDir $s19.Vu -Bf3GameDir $bf19B -NgxCacheDir $emptyNgxCache | Out-Null
    & $psPath -VuDir $s19.Vu -Uninstall | Out-Null

    if (Test-Path (Join-Path $s19.Bf 'user.cfg')) {
        throw 'S19 FAILED: Installer-created user.cfg in previous BfA directory was orphaned!'
    }
    if (-not (Test-Path (Join-Path $bf19B 'user.cfg'))) {
        throw 'S19 FAILED: User pre-existing user.cfg in BfB was deleted because its SHA-256 matched!'
    }
    Write-Host '[PASS] S19: Switching -Bf3GameDir cleaned installer-created BfA\user.cfg and preserved pre-existing BfB\user.cfg'

    # 20. Round 7 P2-1: Repair install after mod dxgi.dll was deleted MUST retain third-party dxgi.dll backup restoration record!
    $s20 = New-Sandbox 's20_repair_retains_backup'
    [System.IO.File]::WriteAllText((Join-Path $s20.Vu 'dxgi.dll'), 'THIRD_PARTY_RESHADE_20')
    & $psPath -VuDir $s20.Vu -NgxCacheDir $emptyNgxCache | Out-Null
    Remove-Item -LiteralPath (Join-Path $s20.Vu 'dxgi.dll') -Force
    & $psPath -VuDir $s20.Vu -NgxCacheDir $emptyNgxCache | Out-Null
    & $psPath -VuDir $s20.Vu -Uninstall | Out-Null
    if (-not (Test-Path (Join-Path $s20.Vu 'dxgi.dll')) -or ([System.IO.File]::ReadAllText((Join-Path $s20.Vu 'dxgi.dll')) -ne 'THIRD_PARTY_RESHADE_20')) {
        throw 'S20 FAILED: Repair install after missing dxgi.dll lost third-party dxgi.dll restoration record!'
    }
    Write-Host '[PASS] S20: Repair install after missing dxgi.dll retained and restored third-party dxgi.dll backup'

    # 21. Round 7 P2-2: PowerShell Set-Location vs .NET [Environment]::CurrentDirectory divergence with relative -VuDir / -Bf3GameDir!
    $procCwdRoot = Join-Path $testRoot 's21_proc_cwd'
    $psCwdRoot   = Join-Path $testRoot 's21_ps_cwd'
    New-Item -ItemType Directory -Force -Path (Join-Path $procCwdRoot 'rel_vu'), (Join-Path $psCwdRoot 'rel_vu'), (Join-Path $psCwdRoot 'rel_bf3') | Out-Null
    # ONLY $psCwdRoot\rel_vu has vu.exe!
    [System.IO.File]::WriteAllBytes((Join-Path $psCwdRoot 'rel_vu\vu.exe'), [byte[]](1..32))
    [System.IO.File]::WriteAllBytes((Join-Path $psCwdRoot 'rel_bf3\bf3.exe'), [byte[]](1..32))

    $savedPsLoc   = Get-Location
    $savedProcCwd = [System.Environment]::CurrentDirectory
    try {
        Set-Location -LiteralPath $psCwdRoot
        [System.Environment]::CurrentDirectory = $procCwdRoot
        & $psPath -VuDir 'rel_vu' -Bf3GameDir 'rel_bf3' -NgxCacheDir $emptyNgxCache | Out-Null
        if (Test-Path (Join-Path $procCwdRoot 'rel_vu\dxgi.dll')) {
            throw 'S21 FAILED: Relative -VuDir wrote to [Environment]::CurrentDirectory instead of PowerShell Set-Location!'
        }
        if (-not (Test-Path (Join-Path $psCwdRoot 'rel_vu\dxgi.dll')) -or -not (Test-Path (Join-Path $psCwdRoot 'rel_bf3\user.cfg'))) {
            throw 'S21 FAILED: Relative -VuDir / -Bf3GameDir did not install into PowerShell session directory!'
        }
        & $psPath -VuDir 'rel_vu' -Uninstall | Out-Null
        if ((Test-Path (Join-Path $psCwdRoot 'rel_vu\dxgi.dll')) -or (Test-Path (Join-Path $psCwdRoot 'rel_bf3\user.cfg'))) {
            throw 'S21 FAILED: Relative -VuDir -Uninstall did not clean PowerShell session directory!'
        }
    } finally {
        [System.Environment]::CurrentDirectory = $savedProcCwd
        Set-Location -LiteralPath $savedPsLoc.Path
    }
    Write-Host '[PASS] S21: Relative -VuDir / -Bf3GameDir resolved strictly against PowerShell session location'

    # 22. Round 7 P3: Manual deployment of current package files followed by automated installer + -Uninstall cleans up 100%!
    $s22 = New-Sandbox 's22_manual_then_auto'
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\dxgi.dll') -Destination (Join-Path $s22.Vu 'dxgi.dll') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_dlss12_worker_x64.exe') -Destination (Join-Path $s22.Vu 'bf3_dlss12_worker_x64.exe') -Force
    Copy-Item -LiteralPath (Join-Path $repoRoot 'dist\bf3_ssaa.ini') -Destination (Join-Path $s22.Vu 'bf3_ssaa.ini') -Force
    & $psPath -VuDir $s22.Vu -Bf3GameDir $s22.Bf -NgxCacheDir $mockNgxCache | Out-Null
    & $psPath -VuDir $s22.Vu -Uninstall | Out-Null
    foreach ($f in @('dxgi.dll', 'bf3_dlss12_worker_x64.exe', 'bf3_ssaa.ini', 'nvngx_dlss.dll', '.bf3_dlss_install_manifest.json')) {
        if (Test-Path -LiteralPath (Join-Path $s22.Vu $f)) { throw "S22 FAILED: Manual->Auto->Uninstall left behind '$f'!" }
    }
    if (Test-Path -LiteralPath (Join-Path $s22.Bf 'user.cfg')) { throw 'S22 FAILED: Manual->Auto->Uninstall left behind user.cfg!' }
    Write-Host '[PASS] S22: Manually deployed current-version files cleanly adopted by installer and removed on -Uninstall'

    Write-Host '=== ALL 22 INSTALLER, MULTI-VERSION CHAIN, TXN-PHASE, COPY-ISOLATION & RECOVERY CI TESTS PASSED ==='
} finally {
    if (Test-Path -LiteralPath $testRoot) {
        Remove-Item -LiteralPath $testRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
