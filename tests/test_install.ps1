# Install transaction / recovery / watcher identity tests (offline: temp directories only).
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $root 'tools\security-common.ps1')

$script:pass = 0
$script:fail = 0
function Check([bool]$cond, [string]$name) {
    if ($cond) { $script:pass++; Write-Output ("PASS: " + $name) }
    else { $script:fail++; Write-Output ("FAIL: " + $name) }
}

$tmp = New-SecureTempDir -Prefix 'w11cat_insttest'
$watcherProc = $null

function New-InstallDir([string]$name) {
    $d = Join-Path $tmp $name
    New-Item -ItemType Directory -Force -Path $d | Out-Null
    return $d
}
function New-OldInstall([string]$d) {
    $files = @('w11cat.dll', 'w11cat-watch.exe', 'watch.ps1', 'uninstall.ps1', 'security-common.ps1', 'SHA256SUMS.txt', 'release.json')
    foreach ($n in $files) { [IO.File]::WriteAllText((Join-Path $d $n), ('old-' + $n), (New-Object Text.UTF8Encoding($false))) }
    $marker = [ordered]@{ product = 'w11cat'; version = '0.9'; installDir = $d; artifacts = [ordered]@{ 'w11cat.dll' = @{ sha256 = (Get-FileSha256Hex -Path (Join-Path $d 'w11cat.dll')) } } }
    [IO.File]::WriteAllText((Join-Path $d 'install.json'), ($marker | ConvertTo-Json -Depth 5), (New-Object Text.UTF8Encoding($false)))
    return @($files + 'install.json')
}
function New-NewSources([string]$s) {
    New-Item -ItemType Directory -Force -Path $s | Out-Null
    $map = [ordered]@{}
    $hashes = @{}
    foreach ($n in @('w11cat.dll', 'w11cat-watch.exe', 'watch.ps1', 'uninstall.ps1', 'security-common.ps1', 'SHA256SUMS.txt', 'release.json', 'install.json')) {
        $p = Join-Path $s $n
        [IO.File]::WriteAllText($p, ('new-' + $n), (New-Object Text.UTF8Encoding($false)))
        $map[$n] = $p
        if ($n -eq 'w11cat.dll' -or $n -eq 'w11cat-watch.exe') { $hashes[$n] = Get-FileSha256Hex -Path $p }
    }
    return @{ Files = $map; Hashes = $hashes }
}
function Get-DirSnapshot([string]$d, [string[]]$names) {
    $h = @{}
    foreach ($n in $names) { $p = Join-Path $d $n; if (Test-Path -LiteralPath $p -PathType Leaf) { $h[$n] = Get-FileSha256Hex -Path $p } }
    return $h
}

try {
    $allNames = @('w11cat.dll', 'w11cat-watch.exe', 'watch.ps1', 'uninstall.ps1', 'security-common.ps1', 'SHA256SUMS.txt', 'release.json', 'install.json')

    # ---- 1. successful transactional deploy ----
    $d1 = New-InstallDir 'd1'
    [void](New-OldInstall $d1)
    $s1 = New-NewSources (Join-Path $tmp 'src_new')
    $dep = Invoke-W11CatFileDeploy -InstallDir $d1 -Files $s1.Files -Hashes $s1.Hashes -Version '1.0.0' -SourceCommit 'abc'
    Check ($dep.Ok) 'deploy: succeeds'
    Check ((Get-FileSha256Hex -Path (Join-Path $d1 'w11cat.dll')) -eq $s1.Hashes['w11cat.dll']) 'deploy: new dll installed with expected hash'
    Check ((Get-Content -Raw (Join-Path $d1 'watch.ps1')) -eq 'new-watch.ps1') 'deploy: script replaced'
    Check (-not (Test-Path -LiteralPath (Join-Path $d1 '.txn'))) 'deploy: committed transaction dir cleaned'
    Check ((Invoke-W11CatTransactionRecovery -InstallDir $d1).Ok) 'deploy: no recovery needed after clean deploy'

    # ---- 2. failed verification rolls back every file ----
    $d2 = New-InstallDir 'd2'
    [void](New-OldInstall $d2)
    $before = Get-DirSnapshot $d2 $allNames
    $s2 = New-NewSources (Join-Path $tmp 'src_new2')
    $dep2 = Invoke-W11CatFileDeploy -InstallDir $d2 -Files $s2.Files -Hashes $s2.Hashes -PostVerify { throw 'simulated verification failure' }
    $after = Get-DirSnapshot $d2 $allNames
    Check (-not $dep2.Ok) 'rollback: deploy reports failure'
    Check ($dep2.Rollback -and $dep2.Rollback.Ok) 'rollback: rollback succeeded'
    $same = $true
    foreach ($n in $allNames) { if ($before[$n] -ne $after[$n]) { $same = $false } }
    Check $same 'rollback: every file restored to previous content'
    Check (-not (Test-Path -LiteralPath (Join-Path $d2 '.txn'))) 'rollback: transaction dir cleaned after successful rollback'

    # ---- 3. crash during BackingUp (one file moved, one not yet) ----
    $d3 = New-InstallDir 'd3'
    [void](New-OldInstall $d3)
    $oldDllSha = Get-FileSha256Hex -Path (Join-Path $d3 'w11cat.dll')
    $oldWatchSha = Get-FileSha256Hex -Path (Join-Path $d3 'w11cat-watch.exe')
    $tx3 = New-W11CatTransaction -InstallDir $d3 -Version '1' -SourceCommit 'c'
    $newDll = Join-Path $tmp 'crash_new_dll.bin'; [IO.File]::WriteAllText($newDll, 'new-dll-bytes')
    $newDllSha = Get-FileSha256Hex -Path $newDll
    $tx3.State.files = @(
        [pscustomobject]@{ name = 'w11cat.dll'; existed = $true; preSha = $oldDllSha; newSha = $newDllSha },
        [pscustomobject]@{ name = 'w11cat-watch.exe'; existed = $true; preSha = $oldWatchSha; newSha = $oldWatchSha }
    )
    Set-W11CatTxPhase -TxDir $tx3.Dir -State $tx3.State -Phase 'BackingUp'
    Move-Item -LiteralPath (Join-Path $d3 'w11cat.dll') -Destination (Join-Path (Join-Path $tx3.Dir 'old') 'w11cat.dll') -Force
    $rec3 = Invoke-W11CatTransactionRecovery -InstallDir $d3
    Check ($rec3.Ok) 'recovery BackingUp: reports ok'
    Check ((Get-FileSha256Hex -Path (Join-Path $d3 'w11cat.dll')) -eq $oldDllSha) 'recovery BackingUp: moved file restored from backup'
    Check ((Get-FileSha256Hex -Path (Join-Path $d3 'w11cat-watch.exe')) -eq $oldWatchSha) 'recovery BackingUp: untouched file kept'
    Check (-not (Test-Path -LiteralPath $tx3.Dir)) 'recovery BackingUp: transaction dir cleaned'
    Check ((@($rec3.Actions) -join ' ') -match 'rolled back') 'recovery BackingUp: action recorded'

    # ---- 4. crash during Deploying (old backed up, new partially deployed) ----
    $d4 = New-InstallDir 'd4'
    [void](New-OldInstall $d4)
    $oldDllSha4 = Get-FileSha256Hex -Path (Join-Path $d4 'w11cat.dll')
    $tx4 = New-W11CatTransaction -InstallDir $d4 -Version '1' -SourceCommit 'c'
    $newSrc = Join-Path $tmp 'new4.dll'; [IO.File]::WriteAllText($newSrc, 'new-dll-4')
    $newSha4 = Get-FileSha256Hex -Path $newSrc
    $tx4.State.files = @(
        [pscustomobject]@{ name = 'w11cat.dll'; existed = $true; preSha = $oldDllSha4; newSha = $newSha4 },
        [pscustomobject]@{ name = 'new-only.txt'; existed = $false; preSha = ''; newSha = $newSha4 }
    )
    Set-W11CatTxPhase -TxDir $tx4.Dir -State $tx4.State -Phase 'Deploying'
    Move-Item -LiteralPath (Join-Path $d4 'w11cat.dll') -Destination (Join-Path (Join-Path $tx4.Dir 'old') 'w11cat.dll') -Force
    Copy-Item -LiteralPath $newSrc -Destination (Join-Path $d4 'new-only.txt') -Force
    $rec4 = Invoke-W11CatTransactionRecovery -InstallDir $d4
    Check ($rec4.Ok) 'recovery Deploying: reports ok'
    Check ((Get-FileSha256Hex -Path (Join-Path $d4 'w11cat.dll')) -eq $oldDllSha4) 'recovery Deploying: old dll restored'
    Check (-not (Test-Path -LiteralPath (Join-Path $d4 'new-only.txt'))) 'recovery Deploying: new-only file removed'

    # ---- 5. crash after Committed (backup dir still present) ----
    $d5 = New-InstallDir 'd5'
    [void](New-OldInstall $d5)
    $tx5 = New-W11CatTransaction -InstallDir $d5 -Version '1' -SourceCommit 'c'
    $tx5.State.files = @([pscustomobject]@{ name = 'w11cat.dll'; existed = $true; preSha = 'x'; newSha = 'y' })
    [IO.File]::WriteAllText((Join-Path (Join-Path $tx5.Dir 'old') 'w11cat.dll'), 'old-backup')
    Set-W11CatTxPhase -TxDir $tx5.Dir -State $tx5.State -Phase 'Committed'
    $newContent = 'committed-new-content'
    [IO.File]::WriteAllText((Join-Path $d5 'w11cat.dll'), $newContent)
    $rec5 = Invoke-W11CatTransactionRecovery -InstallDir $d5
    Check ($rec5.Ok) 'recovery Committed: reports ok'
    Check (-not (Test-Path -LiteralPath $tx5.Dir)) 'recovery Committed: stale backup dir removed'
    Check ((Get-Content -Raw (Join-Path $d5 'w11cat.dll')) -eq $newContent) 'recovery Committed: deployed file untouched'

    # ---- 6. unreadable state must stop and preserve backups ----
    $d6 = New-InstallDir 'd6'
    [void](New-OldInstall $d6)
    $badTx = Join-Path (Join-Path $d6 '.txn') 'bad'
    New-Item -ItemType Directory -Force -Path (Join-Path $badTx 'old') | Out-Null
    [IO.File]::WriteAllText((Join-Path $badTx 'state.json'), '{ not json')
    [IO.File]::WriteAllText((Join-Path (Join-Path $badTx 'old') 'w11cat.dll'), 'precious-backup')
    $rec6 = Invoke-W11CatTransactionRecovery -InstallDir $d6
    Check (-not $rec6.Ok) 'recovery corrupt state: reports failure'
    Check (Test-Path -LiteralPath (Join-Path (Join-Path $badTx 'old') 'w11cat.dll')) 'recovery corrupt state: backup preserved'
    Check ((@($rec6.Errors) -join ' ') -match 'unreadable') 'recovery corrupt state: reason recorded'

    # ---- 7. rollback impossible: backup missing and target missing -> keeps txn, reports file ----
    $d7 = New-InstallDir 'd7'
    [void](New-OldInstall $d7)
    $tx7 = New-W11CatTransaction -InstallDir $d7 -Version '1' -SourceCommit 'c'
    $tx7.State.files = @([pscustomobject]@{ name = 'w11cat.dll'; existed = $true; preSha = $oldDllSha; newSha = $oldDllSha })
    Set-W11CatTxPhase -TxDir $tx7.Dir -State $tx7.State -Phase 'Deploying'
    Remove-Item -LiteralPath (Join-Path $d7 'w11cat.dll') -Force
    $rec7 = Invoke-W11CatTransactionRecovery -InstallDir $d7
    Check (-not $rec7.Ok) 'recovery rollback-failure: reports failure'
    Check ((@($rec7.Errors) -join ' ') -match 'backup missing') 'recovery rollback-failure: names missing backup'
    Check (Test-Path -LiteralPath $tx7.Dir) 'recovery rollback-failure: transaction dir kept for retry'

    # ---- 8. legacy residue: only owned dirs are removed ----
    $d8 = New-InstallDir 'd8'
    [void](New-OldInstall $d8)
    $bkOwn = Join-Path $d8 '.backup-1234'; New-Item -ItemType Directory -Force -Path $bkOwn | Out-Null
    [IO.File]::WriteAllText((Join-Path $bkOwn 'w11cat-watch.exe'), 'old-watch')
    $bkForeign = Join-Path $d8 '.backup-foreign'; New-Item -ItemType Directory -Force -Path $bkForeign | Out-Null
    [IO.File]::WriteAllText((Join-Path $bkForeign 'notes.txt'), 'user data')
    Check (Test-W11CatOwnedResidueDir -Dir $bkOwn) 'residue: own backup recognised'
    Check (-not (Test-W11CatOwnedResidueDir -Dir $bkForeign)) 'residue: foreign dir rejected'
    $rr = Remove-W11CatLegacyResidue -InstallDir $d8
    Check (-not (Test-Path -LiteralPath $bkOwn)) 'residue: own leftover removed after commit'
    Check (Test-Path -LiteralPath (Join-Path $bkForeign 'notes.txt')) 'residue: foreign dir untouched'
    Check (@($rr.Kept).Count -eq 1) 'residue: kept dir reported'

    # ---- 9. watcher identity + status file (real watcher binary, isolated temp install) ----
    $wSrc = Join-Path $root 'dist\w11cat-watch.exe'
    $dSrc = Join-Path $root 'dist\w11cat.dll'
    if ((Test-Path -LiteralPath $wSrc) -and (Test-Path -LiteralPath $dSrc)) {
        $w9 = New-InstallDir 'w9'
        $w9exe = Join-Path $w9 'w11cat-watch.exe'
        $w9dll = Join-Path $w9 'w11cat.dll'
        Copy-Item -LiteralPath $wSrc -Destination $w9exe -Force
        Copy-Item -LiteralPath $dSrc -Destination $w9dll -Force
        $watcherProc = Start-Process -FilePath $w9exe -ArgumentList @('--dll', $w9dll) -WindowStyle Hidden -PassThru
        $ready = Wait-W11CatWatcherReady -InstallDir $w9 -ProcessId ([int]$watcherProc.Id) -TimeoutSeconds 8
        Check ($ready.Ok) 'watcher: startup confirmed via watch.state (pid + paths + start time)'
        if ($ready.Ok) {
            Check ($ready.DllSha256 -eq (Get-FileSha256Hex -Path $w9dll)) 'watcher: reported dll sha equals installed dll'
            Check ($ready.Exe -eq '' -or ($ready.Exe -ieq $w9exe)) 'watcher: executable path matches install dir'
        }
        $st = Read-W11CatKeyValueFile -Path (Join-Path $w9 'watch.state')
        Check ($st -and $st['pid'] -eq [string]$watcherProc.Id) 'watcher: status file names the started pid'
        $info9 = Get-W11CatWatcherInfo -InstallDir $w9
        Check (@($info9.Confirmed | Where-Object { $_.Pid -eq [int]$watcherProc.Id }).Count -eq 1) 'watcher identity: own process confirmed'
        $w10 = New-InstallDir 'w10'
        $info10 = Get-W11CatWatcherInfo -InstallDir $w10
        Check (@($info10.Confirmed | Where-Object { $_.Pid -eq [int]$watcherProc.Id }).Count -eq 0) 'watcher identity: other install dir does not claim this process'
        Check (@($info10.Unknown | Where-Object { $_.Pid -eq [int]$watcherProc.Id }).Count -eq 1) 'watcher identity: foreign-process view is unknown, not confirmed'
        $stop9 = Stop-W11CatWatchers -InstallDir $w9
        Check (@($stop9.Stopped | Where-Object { $_.Pid -eq [int]$watcherProc.Id }).Count -eq 1) 'watcher identity: confirmed process stopped'
        Check (-not (Get-Process -Id $watcherProc.Id -ErrorAction SilentlyContinue)) 'watcher identity: process gone after stop'
        $watcherProc = $null
    } else {
        Check $false 'watcher: dist binaries present'
    }

    Write-Output ("INSTALL_TESTS pass=" + $script:pass + " fail=" + $script:fail)
} finally {
    if ($watcherProc) { try { Stop-Process -Id $watcherProc.Id -Force -ErrorAction SilentlyContinue } catch {} }
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
}
if ($script:fail -ne 0) { exit 1 }
exit 0
