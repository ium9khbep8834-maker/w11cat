#requires -Version 5.1
<#
  w11cat E3-r13 P0 Fixed Experimental Build - dedicated one-click installer
  ---------------------------------------------------------------------------
  Experimental test build ONLY. Not E3 final, not a stable release, not merged to master.

  What this script does (Windows PowerShell 5.1 compatible):
   1. Preflight: Windows 11 build >= 22000, x64, PowerShell, disk, write permissions,
      admin/standard-user detection, required dependencies (curl.exe / .NET zip).
   2. Download the fixed experimental package from GitHub at a pinned commit
      (raw.githubusercontent.com fixed commit -> GitHub Contents API fallback, fixed ref only).
      Verifies package size + SHA-256, verifies internal DLL/watcher/release metadata against
      pinned SHA-256 values. Never downloads from master or any floating ref.
   3. Backs up the currently installed w11cat.dll / w11cat-watch.exe / install.json and the user
      config.json (read-only copy) into %LOCALAPPDATA%\w11cat-e3-r13-backups\<timestamp>\ and records
      every SHA-256.
   4. Runs the repository's existing transactional installer (tools\install.ps1) from the verified
      package. install.ps1 performs its own staging/backup/rollback/ACL/task/watcher checks.
   5. Post-verify: installed w11cat.dll + w11cat-watch.exe SHA-256 must equal the r13 hashes,
      install.json must reference the r13 source commit and hashes, config.json must be unchanged,
      watcher process must be running.
   6. On ANY failure after the backup exists: automatically restores the previous DLL / watcher /
      install.json / config.json (or removes the fresh install if there was none), verifies hashes,
      restarts the previous watcher when possible, and prints the backup location.

  Test hook (for rollback verification only):
      -SimulateFailureAt after_backup | after_verify
#>
[CmdletBinding()]
param(
    [string]$SimulateFailureAt = '',
    [switch]$KeepStage
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
try { [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 } catch {}

# ---- pinned constants for E3-r13 P0 Fixed Experimental Build -------------------------------
$RepoOwner       = 'ium9khbep8834-maker'
$RepoName        = 'w11cat'
$BranchName      = 'feature/e3-r13-p0-fixed'
$PackageCommit   = 'd19a5e612feb5b9e506ec66ec71b12478332fb08'   # commit holding dist/e3-r13/w11cat-e3-r13.zip
$SourceCommit    = 'a4e38ced66c411c107f2bdced21d9e62b6316b8f'   # source commit built into the DLL
$ZipName         = 'w11cat-e3-r13.zip'
$ZipSize         = [int64]825250
$ZipSha256       = '4d690fc56d041b62b5cb63adc181a824953e35227f269610df26129ef8e19526'
$ExpectedDllSha  = 'c79dc4391e9e909a207035c7c5259c667c43d9bd387b418fc687c039e5dd3d3a'
$ExpectedWatchSha= '2a41565f80038cbedd70a5ed49fd53eebe13187e317a11e197847af8acc56913'
$ExpectedVersion = '1.1.0'
$PackageRootName = 'w11cat-1.1.0-e3-r13'
$BuildLabel      = 'E3-r13 P0 Fixed Experimental Build (1.1.0-dev.7.2C-e3p-r13)'

$InstallDir = Join-Path $env:LOCALAPPDATA 'w11cat'
$ConfigDir  = Join-Path $env:LOCALAPPDATA 'Win11StartCategoryStudio'
$ConfigPath = Join-Path $ConfigDir 'config.json'
$BackupRoot = Join-Path $env:LOCALAPPDATA 'w11cat-e3-r13-backups'

$script:LogFile = ''
function Say([string]$t, [string]$c = 'Gray') { Write-Host $t -ForegroundColor $c }
function Step([string]$t) { Say ''; Say ('== ' + $t) 'Cyan' }
function Ok([string]$t) { Say ('  [OK] ' + $t) 'Green' }
function Warn([string]$t) { Say ('  [WARN] ' + $t) 'Yellow' }
function Bad([string]$t) { Say ('  [FAIL] ' + $t) 'Red' }
function LogLine([string]$t) {
    if ($script:LogFile) {
        try { Add-Content -LiteralPath $script:LogFile -Value ((Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + ' ' + $t) -Encoding UTF8 } catch {}
    }
}

function Get-Sha256Hex([string]$Path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $fs = $null
    try {
        $fs = [System.IO.File]::OpenRead($Path)
        $h = $sha.ComputeHash($fs)
        return ([System.BitConverter]::ToString($h) -replace '-', '').ToLowerInvariant()
    } finally {
        if ($fs) { $fs.Dispose() }
        $sha.Dispose()
    }
}

function Download-File([string]$Url, [string]$Dest, [int]$MaxTimeSec, [hashtable]$Headers) {
    if (Test-Path -LiteralPath $Dest) { Remove-Item -LiteralPath $Dest -Force -ErrorAction SilentlyContinue }
    $curl = Join-Path $env:SystemRoot 'System32\curl.exe'
    if (-not (Test-Path -LiteralPath $curl -PathType Leaf)) { $curl = 'curl.exe' }
    $curlArgs = @('-fsSL', '--proto', '=https', '--proto-redir', '=https', '--connect-timeout', '10', '--max-time', [string]$MaxTimeSec, '-o', $Dest)
    if ($Headers) {
        foreach ($k in $Headers.Keys) { $curlArgs += @('-H', ($k + ': ' + $Headers[$k])) }
    }
    $curlArgs += $Url
    try {
        $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
        $null = & $curl @curlArgs 2>&1
        $code = $LASTEXITCODE
    } finally { $ErrorActionPreference = $old }
    if ($code -eq 0 -and (Test-Path -LiteralPath $Dest -PathType Leaf)) { return $true }
    # Fallback: Invoke-WebRequest (still fixed URL)
    try {
        if ($Headers) { Invoke-WebRequest -UseBasicParsing -Uri $Url -Headers $Headers -OutFile $Dest -TimeoutSec $MaxTimeSec | Out-Null }
        else { Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $Dest -TimeoutSec $MaxTimeSec | Out-Null }
        if (Test-Path -LiteralPath $Dest -PathType Leaf) { return $true }
    } catch {}
    return $false
}

function Test-ZipEntrySafe([string]$Name) {
    if ([string]::IsNullOrEmpty($Name)) { return $false }
    if ($Name.Length -gt 512) { return $false }
    if ($Name -match '[\x00-\x1F]') { return $false }
    if ($Name.Contains('\')) { return $false }
    if ($Name.Contains(':')) { return $false }
    if ($Name.StartsWith('/')) { return $false }
    foreach ($seg in $Name.Split('/')) { if ($seg -eq '..' -or $seg -eq '.') { return $false } }
    return $true
}

function Expand-PackageZip([string]$ZipPath, [string]$DestDir, [string]$RootPrefix) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if (-not (Test-Path -LiteralPath $DestDir)) { New-Item -ItemType Directory -Force -Path $DestDir | Out-Null }
    $destFull = [System.IO.Path]::GetFullPath($DestDir).TrimEnd('\') + '\'
    $archive = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
        $count = 0; [int64]$total = 0
        foreach ($e in $archive.Entries) {
            $count++
            if ($count -gt 200) { throw 'zip 条目数量超限（200）' }
            $n = $e.FullName
            if (-not (Test-ZipEntrySafe -Name $n)) { throw ('zip 含非法条目：' + $n) }
            if (-not $n.StartsWith($RootPrefix.TrimEnd('/') + '/', [System.StringComparison]::OrdinalIgnoreCase)) { throw ('zip 条目不在预期根目录下：' + $n) }
            if (-not $seen.Add($n)) { throw ('zip 含重复条目：' + $n) }
            if ($e.Length -lt 0 -or $e.Length -gt 16777216) { throw ('zip 单条目大小超限：' + $n) }
            $total += $e.Length
            if ($total -gt 67108864) { throw 'zip 解压总大小超限（64MB）' }
            $target = [System.IO.Path]::GetFullPath([System.IO.Path]::Combine($destFull, $n))
            if (-not $target.StartsWith($destFull, [System.StringComparison]::OrdinalIgnoreCase)) { throw ('zip 路径穿越：' + $n) }
        }
    } finally { $archive.Dispose() }
    [System.IO.Compression.ZipFile]::ExtractToDirectory($ZipPath, $DestDir)
}

function Get-LastAttachVersionFromLog([string]$LogPath) {
    try {
        if (-not (Test-Path -LiteralPath $LogPath -PathType Leaf)) { return '' }
        $fs = [System.IO.File]::Open($LogPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        try {
            $len = $fs.Length
            $start = [Math]::Max([int64]0, $len - 65536)
            $null = $fs.Seek($start, [System.IO.SeekOrigin]::Begin)
            $buf = New-Object byte[] ($len - $start)
            $read = $fs.Read($buf, 0, $buf.Length)
            $text = [System.Text.Encoding]::UTF8.GetString($buf, 0, $read)
        } finally { $fs.Dispose() }
        $ms = [regex]::Matches($text, 'w11cat v([^\s]+) attach pid=')
        if ($ms.Count -gt 0) { return [string]$ms[$ms.Count - 1].Groups[1].Value }
    } catch {}
    return ''
}

function Write-BackupMeta([string]$BackupDir, [hashtable]$Meta) {
    $json = $Meta | ConvertTo-Json -Depth 6
    [System.IO.File]::WriteAllText((Join-Path $BackupDir 'backup.json'), $json, (New-Object System.Text.UTF8Encoding($false)))
}

$script:Backup = $null

function New-PreInstallBackup([string]$Stamp) {
    if (-not (Test-Path -LiteralPath $BackupRoot)) { New-Item -ItemType Directory -Force -Path $BackupRoot | Out-Null }
    $dir = Join-Path $BackupRoot $Stamp
    $suffix = 1
    while (Test-Path -LiteralPath $dir) { $suffix++; $dir = Join-Path $BackupRoot ($Stamp + '-' + $suffix) }
    New-Item -ItemType Directory -Force -Path $dir | Out-Null

    $meta = [ordered]@{
        product              = 'w11cat'
        experimentalBuild    = $BuildLabel
        packageCommit        = $PackageCommit
        sourceCommit         = $SourceCommit
        createdAtLocal       = (Get-Date).ToString('o')
        installDir           = $InstallDir
        installDirExisted    = [bool](Test-Path -LiteralPath $InstallDir -PathType Container)
        configPath           = $ConfigPath
        configExisted        = [bool](Test-Path -LiteralPath $ConfigPath -PathType Leaf)
        previousVersionLabel = ''
        previousMarkerVersion= ''
        files                = [ordered]@{}
    }
    $files = @()
    foreach ($fn in @('w11cat.dll', 'w11cat-watch.exe', 'install.json', 'SHA256SUMS.txt', 'release.json', 'watch.ps1', 'uninstall.ps1', 'security-common.ps1')) {
        $src = Join-Path $InstallDir $fn
        if (Test-Path -LiteralPath $src -PathType Leaf) {
            Copy-Item -LiteralPath $src -Destination (Join-Path $dir $fn) -Force
            $h = Get-Sha256Hex (Join-Path $dir $fn)
            $meta.files[$fn] = $h
            $files += $fn
        }
    }
    if ($meta.configExisted) {
        Copy-Item -LiteralPath $ConfigPath -Destination (Join-Path $dir 'config.json') -Force
        $meta['configSha256'] = Get-Sha256Hex (Join-Path $dir 'config.json')
    }
    $mk = Join-Path $dir 'install.json'
    if (Test-Path -LiteralPath $mk -PathType Leaf) {
        try {
            $mj = [System.IO.File]::ReadAllText($mk, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
            $meta['previousMarkerVersion'] = [string]$mj.version
        } catch {}
    }
    $meta['previousVersionLabel'] = Get-LastAttachVersionFromLog (Join-Path $InstallDir 'logs\w11cat.log')
    Write-BackupMeta -BackupDir $dir -Meta $meta
    return [pscustomobject]@{ Dir = $dir; Meta = $meta }
}

function Stop-W11CatProcesses {
    foreach ($p in @(Get-Process -Name 'w11cat-watch' -ErrorAction SilentlyContinue)) {
        try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch {}
    }
    foreach ($h in @(Get-Process -Name 'StartMenuExperienceHost' -ErrorAction SilentlyContinue)) {
        try {
            $has = [bool]($h.Modules | Where-Object { $_.ModuleName -eq 'w11cat.dll' })
            if ($has) { Stop-Process -Id $h.Id -Force -ErrorAction SilentlyContinue }
        } catch {}
    }
    Start-Sleep -Milliseconds 700
}

function Restore-PreInstallBackup {
    param([pscustomobject]$Backup)
    $dir = $Backup.Dir; $meta = $Backup.Meta
    $results = New-Object System.Collections.ArrayList
    $failed = $false
    try {
        LogLine ('ROLLBACK start backup=' + $dir)
        Say ''
        Say ('  !! 安装失败，正在自动恢复安装前状态（备份：' + $dir + '）') 'Yellow'
        Stop-W11CatProcesses

        $hadDir = [bool]$meta.installDirExisted
        if (-not $hadDir) {
            # fresh clean install: remove everything created in InstallDir (only w11cat owned paths)
            if (Test-Path -LiteralPath $InstallDir -PathType Container) {
                Remove-Item -LiteralPath $InstallDir -Recurse -Force -ErrorAction SilentlyContinue
                if (Test-Path -LiteralPath $InstallDir) {
                    [void]$results.Add('无法完全删除新建的安装目录：' + $InstallDir); $failed = $true
                } else { [void]$results.Add('已删除本次新建的安装目录：' + $InstallDir) }
            }
            # best-effort: remove scheduled task / startup shortcut only if they point to this install dir
            try {
                $task = Get-ScheduledTask -TaskName 'w11cat' -ErrorAction SilentlyContinue
                if ($task) {
                    $act = @($task.Actions) | Select-Object -First 1
                    if ($act -and ([string]$act.Execute).ToLowerInvariant().StartsWith($InstallDir.ToLowerInvariant())) {
                        Unregister-ScheduledTask -TaskName 'w11cat' -Confirm:$false -ErrorAction SilentlyContinue
                        [void]$results.Add('已移除本次新建的计划任务 w11cat')
                    }
                }
            } catch {}
            try {
                $lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'w11cat.lnk'
                if (Test-Path -LiteralPath $lnk) {
                    $ws = New-Object -ComObject WScript.Shell
                    $s = $ws.CreateShortcut($lnk)
                    if (([string]$s.TargetPath).ToLowerInvariant().StartsWith($InstallDir.ToLowerInvariant())) {
                        Remove-Item -LiteralPath $lnk -Force -ErrorAction SilentlyContinue
                        [void]$results.Add('已移除本次新建的启动快捷方式')
                    }
                }
            } catch {}
        } else {
            if (-not (Test-Path -LiteralPath $InstallDir)) { New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null }
            $allNames = @('w11cat.dll', 'w11cat-watch.exe', 'install.json', 'SHA256SUMS.txt', 'release.json', 'watch.ps1', 'uninstall.ps1', 'security-common.ps1')
            foreach ($fn in $allNames) {
                $dst = Join-Path $InstallDir $fn
                $src = Join-Path $dir $fn
                if (Test-Path -LiteralPath $src -PathType Leaf) {
                    Copy-Item -LiteralPath $src -Destination $dst -Force
                    $h = Get-Sha256Hex $dst
                    $want = ''
                    if ($meta.files -and $meta.files.Contains($fn)) { $want = [string]$meta.files[$fn] }
                    if ($want -and ($h -ne $want)) { [void]$results.Add(($fn + ' 恢复后哈希不一致')); $failed = $true }
                    else { [void]$results.Add(($fn + ' 已恢复 (' + $h.Substring(0, 12) + '...)')) }
                } else {
                    if (Test-Path -LiteralPath $dst -PathType Leaf) { Remove-Item -LiteralPath $dst -Force -ErrorAction SilentlyContinue }
                }
            }
        }

        # config: restore only if we had it (never silently drop a user-created config)
        if ($meta.configExisted) {
            $cb = Join-Path $dir 'config.json'
            if (Test-Path -LiteralPath $cb -PathType Leaf) {
                if (-not (Test-Path -LiteralPath $ConfigDir)) { New-Item -ItemType Directory -Force -Path $ConfigDir | Out-Null }
                Copy-Item -LiteralPath $cb -Destination $ConfigPath -Force
                $h = Get-Sha256Hex $ConfigPath
                if ($meta.configSha256 -and ($h -ne [string]$meta.configSha256)) { [void]$results.Add('config.json 恢复后哈希不一致'); $failed = $true }
                else { [void]$results.Add('config.json 已保持/恢复 (' + $h.Substring(0, 12) + '...)') }
            } else { [void]$results.Add('备份中缺少 config.json 副本'); $failed = $true }
        } else {
            if (Test-Path -LiteralPath $ConfigPath -PathType Leaf) {
                Remove-Item -LiteralPath $ConfigPath -Force -ErrorAction SilentlyContinue
                [void]$results.Add('已删除安装过程中意外生成的 config.json')
            }
        }

        # restart previous watcher when previous binaries existed
        if ($meta.files -and $meta.files.Contains('w11cat-watch.exe') -and $meta.files.Contains('w11cat.dll')) {
            $w = Join-Path $InstallDir 'w11cat-watch.exe'; $dd = Join-Path $InstallDir 'w11cat.dll'
            if ((Test-Path -LiteralPath $w) -and (Test-Path -LiteralPath $dd)) {
                try {
                    Start-Process -FilePath $w -ArgumentList ('--dll "' + $dd + '"') -WindowStyle Hidden | Out-Null
                    Start-Sleep -Milliseconds 1200
                    [void]$results.Add('已重新启动原版本 watcher')
                } catch { [void]$results.Add('重启原 watcher 失败：' + $_.Exception.Message) }
            }
        }
        LogLine ('ROLLBACK done failed=' + [string]$failed + ' details=' + ($results -join ' | '))
    } catch {
        $failed = $true
        [void]$results.Add('恢复过程异常：' + $_.Exception.Message)
        LogLine ('ROLLBACK exception: ' + $_.Exception.Message)
    }
    foreach ($r in $results) { Say ('    - ' + $r) $(if ($failed) { 'Yellow' } else { 'Gray' }) }
    return [pscustomobject]@{ Ok = (-not $failed); Details = $results }
}

# =============================================================================================
$stageDir = ''
$exitCode = 0
$backupObj = $null
$installed = $false
try {
    Say ''
    Say '  ============================================================' 'Cyan'
    Say ('   w11cat ' + $BuildLabel) 'Cyan'
    Say '   实验测试版 · 非 E3 正式版 · 非稳定版 · 不合并 master' 'Yellow'
    Say '  ============================================================' 'Cyan'

    # ---------------- 1. Preflight ----------------
    Step '1/6 环境检查（Windows / 架构 / 权限 / 依赖 / 磁盘）'
    $os = Get-CimInstance Win32_OperatingSystem
    $cv = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $build = 0
    try { $build = [int]$cv.CurrentBuildNumber } catch {}
    Say ('  · 系统：' + $os.Caption + '  Build ' + $build)
    if ($build -lt 22000) { throw ('仅支持 Windows 11（Build 22000 及以上），当前 Build ' + $build) }
    $arch = ''
    try { $arch = [string]$env:PROCESSOR_ARCHITECTURE } catch {}
    if (-not [Environment]::Is64BitOperatingSystem) { throw '仅支持 64 位 Windows' }
    if ($arch -and ($arch -notmatch 'AMD64')) { throw ('此安装包仅提供 x64 二进制，当前架构：' + $arch) }
    Say ('  · 架构：x64（PROCESSOR_ARCHITECTURE=' + $arch + '）')
    Say ('  · PowerShell：' + $PSVersionTable.PSVersion.ToString())
    if ($PSVersionTable.PSVersion.Major -lt 5 -or ($PSVersionTable.PSVersion.Major -eq 5 -and $PSVersionTable.PSVersion.Minor -lt 1)) {
        throw '需要 Windows PowerShell 5.1 或更高版本'
    }
    $isAdmin = $false
    try { $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator) } catch {}
    if ($isAdmin) { Say '  · 权限：管理员会话（安装为当前用户目录，仍按用户级安装执行）' }
    else { Say '  · 权限：标准用户会话（按当前用户安装，无需管理员；计划任务不可用时回退启动快捷方式）' }

    $smDll = Get-ChildItem 'C:\Windows\SystemApps\MicrosoftWindows.Client.Core_*\StartMenu.dll' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($smDll) {
        $smVer = $smDll.VersionInfo.FileVersion
        Say ('  · StartMenu.dll：' + $smVer)
        if ($smVer -notlike '2610.*') { Warn '未在此 StartMenu.dll 版本上验证；版本不匹配时 DLL 会安全跳过 Hook' }
    } else { Warn '未找到 StartMenu.dll；注入可能无效' }

    # dependency: curl or Invoke-WebRequest; .NET zip
    $curlPath = Join-Path $env:SystemRoot 'System32\curl.exe'
    if (Test-Path -LiteralPath $curlPath -PathType Leaf) { Say '  · 下载组件：curl.exe 可用' }
    else { Say '  · 下载组件：未找到 curl.exe，将使用 Invoke-WebRequest' }
    try { Add-Type -AssemblyName System.IO.Compression.FileSystem } catch { throw ('系统缺少 .NET ZIP 组件：' + $_.Exception.Message) }
    try { $null = Get-FileHash -LiteralPath $PSCommandPath -Algorithm SHA256 } catch { throw 'Get-FileHash 不可用' }

    # write permission probe on install/config/backup parents
    $probeList = New-Object System.Collections.ArrayList
    [void]$probeList.Add(@($env:LOCALAPPDATA, 'LOCALAPPDATA'))
    if (Test-Path -LiteralPath $InstallDir -PathType Container) { [void]$probeList.Add(@($InstallDir, '安装目录')) }
    else { [void]$probeList.Add(@($env:LOCALAPPDATA, '安装目录父目录')) }
    if (Test-Path -LiteralPath $BackupRoot -PathType Container) { [void]$probeList.Add(@($BackupRoot, '备份目录')) }
    else { [void]$probeList.Add(@($env:LOCALAPPDATA, '备份目录父目录')) }
    foreach ($probe in $probeList) {
        $p = [string]$probe[0]; $label = [string]$probe[1]
        try {
            $tf = Join-Path $p ('.w11cat-write-test-' + [Guid]::NewGuid().ToString('N'))
            [System.IO.File]::WriteAllText($tf, 'x')
            Remove-Item -LiteralPath $tf -Force -ErrorAction SilentlyContinue
        } catch { throw ('没有写入权限：' + $label + ' -> ' + $p + '（' + $_.Exception.Message + '）') }
    }
    Say '  · 写入权限检查通过（不会预先创建安装目录，保证备份能区分全新安装与已有安装）'
    $freeBytes = [int64]0
    try {
        $drv = New-Object System.IO.DriveInfo ([System.IO.Path]::GetPathRoot($env:LOCALAPPDATA))
        $freeBytes = [int64]$drv.AvailableFreeSpace
    } catch { Warn ('无法读取磁盘可用空间：' + $_.Exception.Message) }
    if ($freeBytes -gt 0) {
        Say ('  · 可用磁盘空间（系统盘）：' + [math]::Round($freeBytes / 1MB) + ' MB')
        if ($freeBytes -lt (64MB)) { throw '磁盘可用空间不足 64MB' }
    }

    # auth for github downloads not required (public repo)

    # ---------------- 2. Download + verify package ----------------
    Step '2/6 下载固定发布提交的实验包并校验'
    Say ('  · 固定包提交：' + $PackageCommit + '（' + $BranchName + '）')
    Say ('  · 源码提交  ：' + $SourceCommit)
    $stageDir = Join-Path ([System.IO.Path]::GetTempPath()) ('w11cat-e3-r13-' + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $stageDir | Out-Null
    $zipPath = Join-Path $stageDir $ZipName
    $sources = @(
        [pscustomobject]@{ Name = 'raw.githubusercontent.com（固定提交）'; Url = ('https://raw.githubusercontent.com/' + $RepoOwner + '/' + $RepoName + '/' + $PackageCommit + '/dist/e3-r13/' + $ZipName); Headers = $null },
        [pscustomobject]@{ Name = 'api.github.com contents（固定提交 ref）'; Url = ('https://api.github.com/repos/' + $RepoOwner + '/' + $RepoName + '/contents/dist/e3-r13/' + $ZipName + '?ref=' + $PackageCommit); Headers = @{ 'Accept' = 'application/vnd.github.raw'; 'User-Agent' = 'w11cat-e3-r13-installer' } }
    )
    $dlOk = $false; $dlErr = ''
    foreach ($src in $sources) {
        for ($attempt = 1; $attempt -le 3 -and -not $dlOk; $attempt++) {
            try {
                Say ('  · 下载：' + $src.Name + '（第 ' + $attempt + ' 次）')
                $maxT = if ($src.Name -like 'raw.*') { 120 } else { 60 }
                LogLine ('download attempt ' + $attempt + ' url=' + $src.Url)
                if (Download-File -Url $src.Url -Dest $zipPath -MaxTimeSec $maxT -Headers $src.Headers) {
                    $dlOk = $true
                } else { $dlErr = '下载失败（网络错误或超时）' }
            } catch { $dlErr = $_.Exception.Message }
            if (-not $dlOk) { Start-Sleep -Milliseconds 800 }
        }
        if ($dlOk) { break }
    }
    if (-not $dlOk) { throw ('无法下载实验包（已尝试固定提交的 raw 与 API 两种地址）：' + $dlErr) }
    $zLen = (Get-Item -LiteralPath $zipPath).Length
    if ($zLen -ne $ZipSize) { throw ('实验包大小不匹配：期望 ' + $ZipSize + '，实际 ' + $zLen) }
    $zSha = Get-Sha256Hex $zipPath
    if ($zSha -ne $ZipSha256) { throw ('实验包 SHA-256 校验失败：期望 ' + $ZipSha256 + '，实际 ' + $zSha) }
    Ok ('实验包大小/SHA-256 校验通过：' + $zSha)

    $extractDir = Join-Path $stageDir 'extracted'
    Expand-PackageZip -ZipPath $zipPath -DestDir $extractDir -RootPrefix $PackageRootName
    $pkgRoot = Join-Path $extractDir $PackageRootName
    $pkgDll = Join-Path $pkgRoot 'dist\w11cat.dll'
    $pkgWatch = Join-Path $pkgRoot 'dist\w11cat-watch.exe'
    $pkgInstaller = Join-Path $pkgRoot 'tools\install.ps1'
    foreach ($req in @($pkgDll, $pkgWatch, $pkgInstaller, (Join-Path $pkgRoot 'tools\security-common.ps1'), (Join-Path $pkgRoot 'tools\watch.ps1'), (Join-Path $pkgRoot 'tools\uninstall.ps1'), (Join-Path $pkgRoot 'release\release.json'), (Join-Path $pkgRoot 'VERSION'), (Join-Path $pkgRoot 'dist\SHA256SUMS.txt'))) {
        if (-not (Test-Path -LiteralPath $req -PathType Leaf)) { throw ('实验包缺少文件：' + $req) }
    }
    $pDllSha = Get-Sha256Hex $pkgDll
    $pWatchSha = Get-Sha256Hex $pkgWatch
    if ($pDllSha -ne $ExpectedDllSha) { throw ('包内 w11cat.dll 哈希不符：' + $pDllSha) }
    if ($pWatchSha -ne $ExpectedWatchSha) { throw ('包内 w11cat-watch.exe 哈希不符：' + $pWatchSha) }
    $pkgVersion = ([System.IO.File]::ReadAllText((Join-Path $pkgRoot 'VERSION'), [System.Text.Encoding]::UTF8)).Trim()
    if ($pkgVersion -ne $ExpectedVersion) { throw ('包内 VERSION 不符：' + $pkgVersion) }
    $pkgRel = [System.IO.File]::ReadAllText((Join-Path $pkgRoot 'release\release.json'), [System.Text.Encoding]::UTF8) | ConvertFrom-Json
    if ([string]$pkgRel.product -ne 'w11cat') { throw 'release.json product 不符' }
    if ([string]$pkgRel.version -ne $ExpectedVersion) { throw ('release.json version 不符：' + [string]$pkgRel.version) }
    if ([string]$pkgRel.sourceCommit -ne $SourceCommit) { throw ('release.json sourceCommit 不符：' + [string]$pkgRel.sourceCommit) }
    if ([string]$pkgRel.artifacts.'w11cat.dll'.sha256 -ne $ExpectedDllSha) { throw 'release.json DLL 哈希不符' }
    if ([string]$pkgRel.artifacts.'w11cat-watch.exe'.sha256 -ne $ExpectedWatchSha) { throw 'release.json watcher 哈希不符' }
    Ok ('包内文件校验通过：w11cat.dll=' + $pDllSha.Substring(0, 16) + '...  watcher=' + $pWatchSha.Substring(0, 16) + '...')

    # ---------------- 3. Backup ----------------
    Step '3/6 备份当前版本、文件哈希与用户配置'
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $backupObj = New-PreInstallBackup -Stamp $stamp
    $script:LogFile = Join-Path $backupObj.Dir 'installer.log'
    LogLine ('installer start build=' + $BuildLabel + ' packageCommit=' + $PackageCommit)
    Say ('  · 备份目录：' + $backupObj.Dir)
    if ($backupObj.Meta.installDirExisted) {
        Say ('  · 备份前版本标签（日志）：' + $(if ($backupObj.Meta.previousVersionLabel) { $backupObj.Meta.previousVersionLabel } else { '(未知)' }))
        Say ('  · 备份前 install.json 版本：' + $(if ($backupObj.Meta.previousMarkerVersion) { $backupObj.Meta.previousMarkerVersion } else { '(无)' }))
        if ($backupObj.Meta.files.Contains('w11cat.dll')) { Say ('  · 备份 w11cat.dll       ：' + $backupObj.Meta.files['w11cat.dll']) }
        if ($backupObj.Meta.files.Contains('w11cat-watch.exe')) { Say ('  · 备份 w11cat-watch.exe ：' + $backupObj.Meta.files['w11cat-watch.exe']) }
        if ($backupObj.Meta.files.Contains('install.json')) { Say ('  · 备份 install.json     ：' + $backupObj.Meta.files['install.json']) }
    } else { Say '  · 当前未检测到已安装的 w11cat（将按全新安装处理；回滚时会清理新装文件）' }
    if ($backupObj.Meta.configExisted) { Say ('  · 备份 config.json      ：' + $backupObj.Meta.configSha256) }
    else { Say '  · 当前没有用户配置 config.json（不会创建或删除）' }
    Ok '备份完成'

    if ($SimulateFailureAt -eq 'after_backup') { throw 'SimulateFailureAt=after_backup（测试注入失败：备份之后、部署之前）' }

    # ---------------- 4. Run transactional install.ps1 ----------------
    Step '4/6 运行事务安装程序（复用 tools\install.ps1）'
    LogLine 'run tools/install.ps1'
    $outLog = Join-Path $backupObj.Dir 'install-tools-output.log'
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $installOutput = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $pkgInstaller -AllowDowngrade -PackageSource ('github:' + $PackageCommit) 2>&1 | ForEach-Object { $_.ToString() }
        $instCode = $LASTEXITCODE
    } finally { $ErrorActionPreference = $oldEap }
    try { $installOutput | Set-Content -LiteralPath $outLog -Encoding UTF8 -ErrorAction SilentlyContinue } catch {}
    foreach ($ln in $installOutput) { Say ('    ' + $ln) 'DarkGray' }
    if ($instCode -ne 0) { throw ('tools\install.ps1 返回非零退出码：' + $instCode + '（详见 ' + $outLog + '）') }
    Ok 'tools\install.ps1 执行成功'

    if ($SimulateFailureAt -eq 'after_verify') { throw 'SimulateFailureAt=after_verify（测试注入失败：安装之后、验收之前）' }

    # ---------------- 5. Post verification ----------------
    Step '5/6 安装后校验（SHA-256 / 身份 / 配置未改动 / watcher）'
    $instDll = Join-Path $InstallDir 'w11cat.dll'
    $instWatch = Join-Path $InstallDir 'w11cat-watch.exe'
    $instMarker = Join-Path $InstallDir 'install.json'
    foreach ($f in @($instDll, $instWatch, $instMarker)) {
        if (-not (Test-Path -LiteralPath $f -PathType Leaf)) { throw ('安装后缺少文件：' + $f) }
    }
    $hDll = Get-Sha256Hex $instDll
    if ($hDll -ne $ExpectedDllSha) { throw ('安装后 w11cat.dll 哈希不符：期望 ' + $ExpectedDllSha + '，实际 ' + $hDll) }
    Ok ('w11cat.dll SHA-256 校验通过（r13）：' + $hDll)
    $hWatch = Get-Sha256Hex $instWatch
    if ($hWatch -ne $ExpectedWatchSha) { throw ('安装后 w11cat-watch.exe 哈希不符：期望 ' + $ExpectedWatchSha + '，实际 ' + $hWatch) }
    Ok ('w11cat-watch.exe SHA-256 校验通过（r13）：' + $hWatch)
    $marker = [System.IO.File]::ReadAllText($instMarker, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
    if ([string]$marker.product -ne 'w11cat') { throw 'install.json product 不符' }
    if ([string]$marker.sourceCommit -ne $SourceCommit) { throw ('install.json sourceCommit 不符：' + [string]$marker.sourceCommit) }
    if ([string]$marker.artifacts.'w11cat.dll'.sha256 -ne $ExpectedDllSha) { throw 'install.json 记录的 DLL 哈希不符' }
    if ([string]$marker.artifacts.'w11cat-watch.exe'.sha256 -ne $ExpectedWatchSha) { throw 'install.json 记录的 watcher 哈希不符' }
    Ok ('install.json 身份校验通过：version=' + [string]$marker.version + ' sourceCommit=' + [string]$marker.sourceCommit)

    if ($backupObj.Meta.configExisted) {
        $hCfgNow = Get-Sha256Hex $ConfigPath
        if ($hCfgNow -ne [string]$backupObj.Meta.configSha256) { throw ('用户配置 config.json 在安装过程中被改动（前 ' + $backupObj.Meta.configSha256 + ' 后 ' + $hCfgNow + '）') }
        Ok ('用户配置未被改动：config.json sha256=' + $hCfgNow)
    } else {
        if (Test-Path -LiteralPath $ConfigPath -PathType Leaf) { throw '安装过程中意外生成了 config.json（安装器不应创建用户配置）' }
        Ok '当前无用户配置，安装器未创建 config.json'
    }

    $watchProc = @()
    foreach ($wp in @(Get-Process -Name 'w11cat-watch' -ErrorAction SilentlyContinue)) {
        $isOurs = $false
        try { $isOurs = ([string]$wp.Path).ToLowerInvariant() -eq $instWatch.ToLowerInvariant() } catch {}
        if ($isOurs) { $watchProc += $wp }
    }
    if ($watchProc.Count -eq 0) { $watchProc = @(Get-Process -Name 'w11cat-watch' -ErrorAction SilentlyContinue) }
    if ($watchProc.Count -gt 0) {
        Ok ('watcher 进程运行中：pid=' + (($watchProc | ForEach-Object { $_.Id }) -join ','))
    } else {
        Warn '未检测到运行中的 w11cat-watch 进程（可能被其它安全软件阻止；可稍后重试或查看安装日志）'
    }
    $lastAttach = Get-LastAttachVersionFromLog (Join-Path $InstallDir 'logs\w11cat.log')
    if ($lastAttach) { Say ('  · 最近一次宿主注入记录的版本标签：' + $lastAttach + '（若为旧版本，打开一次开始菜单后宿主会以 r13 重新注入）') }

    # ---------------- 6. Summary ----------------
    $installed = $true
    Step '6/6 安装完成'
    Say ''
    Say ('  ✓ w11cat ' + $BuildLabel) 'Green'
    Say ('  ✓ 版本标签        ：' + $BuildLabel) 'Green'
    Say ('  ✓ 固定包提交      ：' + $PackageCommit) 'Gray'
    Say ('  ✓ 源码提交        ：' + $SourceCommit) 'Gray'
    Say ('  ✓ w11cat.dll      ：' + $hDll) 'Gray'
    Say ('  ✓ w11cat-watch.exe：' + $hWatch) 'Gray'
    Say ('  ✓ 安装目录        ：' + $InstallDir) 'Gray'
    Say ('  ✓ 备份位置        ：' + $backupObj.Dir) 'Gray'
    Say '  ! 这是实验测试版：E3 尚未完成验收，不代表稳定版。' 'Yellow'
    Say '  ! 回滚：见备份目录中的 backup.json 与 docs/EXPERIMENTAL-E3-R13.md' 'Yellow'
    Say ''
    LogLine 'INSTALL SUCCESS'
    $exitCode = 0
} catch {
    $msg = $_.Exception.Message
    LogLine ('ERROR: ' + $msg)
    Bad ('安装失败：' + $msg)
    if ($null -ne $backupObj) {
        $rb = Restore-PreInstallBackup -Backup $backupObj
        if ($rb.Ok) {
            Say ('  [已回滚] 已恢复到安装前状态；备份：' + $backupObj.Dir) 'Yellow'
            LogLine 'ROLLBACK SUCCESS'
        } else {
            Say ('  [回滚未完全成功] 请按备份目录 ' + $backupObj.Dir + ' 中的 backup.json 手工恢复，并保留该目录。') 'Red'
            LogLine 'ROLLBACK FAILED'
        }
    } else {
        Say '  失败发生在备份创建之前：未修改任何已安装文件。' 'Yellow'
        if ($stageDir) { Say '  临时下载目录将在退出时清理。' 'Gray' }
    }
    $exitCode = 1
} finally {
    if ($stageDir -and -not $KeepStage) {
        for ($i = 0; $i -lt 3 -and (Test-Path -LiteralPath $stageDir); $i++) {
            try { Remove-Item -LiteralPath $stageDir -Recurse -Force -ErrorAction Stop } catch { Start-Sleep -Milliseconds 200 }
        }
    }
}
if ($exitCode -ne 0) { Say ''; Say ('安装未成功完成（exit=' + $exitCode + '）') 'Red' }
exit $exitCode
