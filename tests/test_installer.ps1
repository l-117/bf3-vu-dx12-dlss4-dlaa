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
    $rawScript = $rawScript.Replace('$KnownOfficialDxgiShas = @(', "`$KnownOfficialDxgiShas = @(`"$dSha`",")
    $rawScript = $rawScript.Replace('$KnownOfficialWorkerShas = @(', "`$KnownOfficialWorkerShas = @(`"$wSha`",")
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

    Write-Host '=== ALL 13 INSTALLER, CROSS-VERSION UPGRADE, COPY-ISOLATION & RECOVERY CI TESTS PASSED ==='
} finally {
    if (Test-Path -LiteralPath $testRoot) {
        Remove-Item -LiteralPath $testRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
