param(
    [string]$InstallDir = "",
    [string]$DllSource = "",
    [string]$LogDir = "",
    [switch]$NoLog,
    [switch]$Interactive
)
# ============================================================
#  w11cat 一键部署（安全加固版）
#  · 默认全自动：程序装到 %LOCALAPPDATA%\w11cat，日志默认开启，
#    注册登录自启计划任务并立即注入当前开始菜单 —— 不需要任何交互
#  · 校验来源：release/release.json + dist/SHA256SUMS.txt（DLL/watcher 全量 SHA-256）
#  · 安装目录 ACL 检查/收紧、事务性文件替换（失败回滚）、计划任务所有权检查
# ============================================================
$ErrorActionPreference = 'Stop'
try { $Host.UI.RawUI.WindowTitle = 'w11cat 安装程序' } catch {}
. (Join-Path $PSScriptRoot 'security-common.ps1')

$Unattended = -not $Interactive
$C_TITLE = 'Cyan'; $C_OK = 'Green'; $C_WARN = 'Yellow'; $C_ERR = 'Red'; $C_DIM = 'DarkGray'
function Line([string]$t = '', [string]$c = 'Gray') { Write-Host $t -ForegroundColor $c }
function Rule([string]$c = 'DarkCyan') { Line ('─' * 66) $c }
function Step([int]$n, [string]$t) { Write-Host ''; Write-Host ("  [{0}] {1}" -f $n, $t) -ForegroundColor $C_TITLE }
function Ok([string]$t) { Write-Host ("      ✓ " + $t) -ForegroundColor $C_OK }
function Warn([string]$t) { Write-Host ("      ! " + $t) -ForegroundColor $C_WARN }
function Fail([string]$t) { Write-Host ("      ✗ " + $t) -ForegroundColor $C_ERR }

$repo = Split-Path -Parent $PSScriptRoot
if (-not $DllSource) { $DllSource = Join-Path $repo 'dist\w11cat.dll' }
$watchSource = Join-Path $repo 'dist\w11cat-watch.exe'
$sumsSource = Join-Path $repo 'dist\SHA256SUMS.txt'
$releaseJsonPath = Join-Path $repo 'release\release.json'
$version = '1.0.1'
$sourceCommit = ''
if (-not $InstallDir) { $InstallDir = Join-Path $env:LOCALAPPDATA 'w11cat' }
$installLogDir = ''

try { Clear-Host } catch {}
Line ''; Line '  ╔══════════════════════════════════════════════════════════════╗' 'Cyan'
Line '  ║            w11cat · 开始菜单分类管理  安装程序               ║' 'Cyan'
Line '  ║      原生分类卡片保留 · 右键改名/换图标/增删应用/自定义分类  ║' 'DarkCyan'
Line '  ╚══════════════════════════════════════════════════════════════╝' 'Cyan'
Line ('        版本 ' + $version + '   ·   ' + (Get-Date -Format 'yyyy-MM-dd HH:mm') + '   ·   ' + $(if ($Unattended) { '全自动安装' } else { '交互安装' })) $C_DIM

try {
    # ---------- 1. 来源完整性 / 签名策略 / 环境检查 ----------
    Step 1 '检查安装来源与系统环境'
    if (-not (Test-Path -LiteralPath $DllSource -PathType Leaf)) { throw "找不到 DLL：$DllSource" }
    if (-not (Test-Path -LiteralPath $watchSource -PathType Leaf)) { throw "找不到 watcher：$watchSource" }
    if (-not (Test-Path -LiteralPath $sumsSource -PathType Leaf)) { throw "缺少发布哈希清单：$sumsSource（拒绝无清单安装）" }
    if (-not (Test-Path -LiteralPath $releaseJsonPath -PathType Leaf)) { throw "缺少发布元数据：$releaseJsonPath（拒绝无可追溯来源安装）" }

    $release = [System.IO.File]::ReadAllText($releaseJsonPath, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
    if ([string]$release.product -ne 'w11cat') { throw 'release.json product mismatch' }
    if ([string]$release.version -ne $version) { throw ("release.json version mismatch: " + [string]$release.version) }
    $sourceCommit = [string]$release.sourceCommit
    $expectedDll = Get-ExpectedHashFromSums -SumsPath $sumsSource -FileName 'w11cat.dll'
    $expectedWatch = Get-ExpectedHashFromSums -SumsPath $sumsSource -FileName 'w11cat-watch.exe'
    if (-not $expectedDll -or -not $expectedWatch) { throw 'SHA256SUMS.txt 缺少 w11cat.dll 或 w11cat-watch.exe 的哈希' }
    $actualDll = Assert-FileSha256 -Path $DllSource -ExpectedSha256 $expectedDll -Label 'w11cat.dll'
    $actualWatch = Assert-FileSha256 -Path $watchSource -ExpectedSha256 $expectedWatch -Label 'w11cat-watch.exe'
    Ok ("DLL SHA-256 校验通过：" + $actualDll)
    Ok ("Watcher SHA-256 校验通过：" + $actualWatch)
    Ok ("发布元数据：v" + $version + "  sourceCommit=" + $sourceCommit)

    $sigPolicy = $release.signature
    $sigInfo = Get-AuthenticodeInfo -Path $DllSource
    $sigCheck = Test-SignaturePolicy -Signature $sigInfo -Required ([bool]$sigPolicy.required) -ExpectedSubject ([string]$sigPolicy.publisherSubject) -ExpectedThumbprint ([string]$sigPolicy.publisherThumbprint)
    if (-not $sigCheck.Ok) { throw ("发布签名校验失败：" + $sigCheck.Reason) }
    if ($sigInfo.IsSigned) {
        Ok ("Authenticode 签名：Valid/PolicyOK signer=" + $sigInfo.SignerSubject)
    } else {
        Warn '签名状态：未签名（unsigned release，未配置受信任代码签名证书；完整性由发布清单 SHA-256 保证）'
    }

    $os = Get-CimInstance Win32_OperatingSystem
    $build = [int](Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuildNumber
    Line ("      · 系统：" + $os.Caption + "  Build " + $build) $C_DIM
    if ($build -lt 22000) { throw '仅支持 Windows 11（Build 22000 及以上）' }
    $smDll = Get-ChildItem 'C:\Windows\SystemApps\MicrosoftWindows.Client.Core_*\StartMenu.dll' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($smDll) {
        $ver = (Get-Item $smDll.FullName).VersionInfo.FileVersion
        Line ("      · StartMenu.dll 版本：" + $ver) $C_DIM
        if ($ver -notlike '2610.*') { Warn '该项目仅在 2610.22004.400.0 上验证；版本不符时 Hook 会自动跳过，不会崩溃' }
    } else { Warn '未找到 StartMenu.dll，注入可能无效' }

    # ---------- 2. 安装目录与 ACL ----------
    Step 2 '安装目录与访问权限'
    if (-not $Unattended) {
        Line ("      默认：" + $InstallDir) 'White'
        $ans = Read-Host '      回车使用默认目录，或输入其它绝对路径'
        if ($ans.Trim()) { $InstallDir = $ans.Trim().Trim('"') }
    }
    $resolvedInstallDir = Resolve-SafeLocalPath -Path $InstallDir
    if (-not $resolvedInstallDir) { throw ("安装目录必须是本机绝对路径且不含 .. 等非法片段：" + $InstallDir) }
    $InstallDir = $resolvedInstallDir
    if (Test-Path -LiteralPath $InstallDir) {
        if (-not (Test-Path -LiteralPath $InstallDir -PathType Container)) { throw "安装目录路径已被文件占用：$InstallDir" }
        # Best-effort cleanup of leftover transaction dirs from an interrupted install or a watcher
        # that was still running during a previous upgrade/uninstall (e.g. .backup-*\w11cat-watch.exe).
        # Only ever done inside a directory proven to belong to w11cat.
        $cleanupTx = {
            foreach ($tx in @(Get-ChildItem -LiteralPath $InstallDir -Force -Directory -ErrorAction SilentlyContinue |
                    Where-Object { $_.Name -like '.backup-*' -or $_.Name -like '.stage-*' })) {
                try { Remove-Item -LiteralPath $tx.FullName -Recurse -Force -ErrorAction Stop } catch {}
            }
        }
        $existingMarker = Read-InstallMarker -InstallDir $InstallDir
        if ($null -ne $existingMarker) {
            if (-not (Test-InstallDirOwned -InstallDir $InstallDir)) { throw "安装目录的 install.json 校验不通过，拒绝覆盖：$InstallDir" }
            & $cleanupTx
        } else {
            $existingItems = @(Get-ChildItem -LiteralPath $InstallDir -Force -ErrorAction SilentlyContinue)
            if ($existingItems.Count -gt 0) {
                $isLegacy = (Test-Path -LiteralPath (Join-Path $InstallDir 'w11cat.dll')) -and (Test-Path -LiteralPath (Join-Path $InstallDir 'w11cat-watch.exe'))
                $onlyOurLeftovers = (@($existingItems | Where-Object {
                            -not ($_.PSIsContainer -and ($_.Name -like '.backup-*' -or $_.Name -like '.stage-*' -or $_.Name -eq 'logs'))
                        }).Count -eq 0)
                if (-not ($isLegacy -or $onlyOurLeftovers)) { throw "目标目录非空且不是 w11cat 安装目录，拒绝覆盖：$InstallDir" }
                & $cleanupTx
            }
        }
    } else {
        New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
    }
    $aclResult = Protect-InstallDirectory -Path $InstallDir
    if ($aclResult.Changed) { Ok '安装目录存在宽泛写入权限，已收紧为当前用户/SYSTEM/Administrators' }
    else { Ok '安装目录 ACL 检查通过（无其他用户可写权限）' }
    $installLogDir = Join-Path $InstallDir 'logs'
    Write-InstallLog -Dir $installLogDir -Message ("install start version=" + $version + " commit=" + $sourceCommit + " target=" + $InstallDir)

    # ---------- 3. 计划任务所有权预检查 ----------
    Step 3 '检查已有计划任务'
    $taskName = 'w11cat'
    $existingTask = Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    if ($existingTask) {
        if (-not (Test-W11CatTaskOwned -Task $existingTask)) {
            throw "已存在同名计划任务 '$taskName'，但它不是 w11cat 创建的；为安全起见拒绝删除/覆盖"
        }
        Ok '检测到既有 w11cat 计划任务（属于 w11cat，可安全更新）'
    } else {
        Line '      · 未发现同名计划任务' $C_DIM
    }

    # ---------- 4. 日志设置 ----------
    Step 4 '日志设置'
    $logEnabled = -not $NoLog
    if (-not $Unattended -and -not $NoLog) {
        Line '      是否开启运行日志？（便于排查问题，只写很小的文本文件）' 'White'
        Line '        [1] 开启（推荐，默认）      [2] 不开启' $C_DIM
        $sel = Read-Host '      直接回车 = 开启'
        if ($sel.Trim() -eq '2') { $logEnabled = $false }
    }
    $finalLogDir = $installLogDir
    if ($logEnabled) {
        if (-not $LogDir) { $LogDir = Join-Path $InstallDir 'logs' }
        if (-not $Unattended) {
            Line ("      日志目录（回车使用默认：" + $LogDir + "）") 'White'
            $ans = Read-Host '      日志目录'
            if ($ans.Trim()) { $LogDir = $ans.Trim().Trim('"') }
        }
        $resolvedLogDir = Resolve-SafeLocalPath -Path $LogDir
        if (-not $resolvedLogDir) { throw ("日志目录必须是本机绝对路径且合法：" + $LogDir) }
        $finalLogDir = $resolvedLogDir
        New-Item -ItemType Directory -Force -Path $finalLogDir | Out-Null
        Ok ("日志已开启：" + (Join-Path $finalLogDir 'w11cat.log'))
        Line ("      · 超过 4MB 自动轮转为 w11cat.log.old") $C_DIM
    } else {
        Ok '日志已关闭（不产生任何日志文件）'
    }

    # ---------- 5. 部署文件（事务性替换） ----------
    Step 5 '部署文件（事务性替换，失败自动回滚）'
    $stopped = 0
    $watchExeForStop = Join-Path $InstallDir 'w11cat-watch.exe'
    foreach ($wp in @(Get-CimInstance Win32_Process -Filter "Name='w11cat-watch.exe'" -ErrorAction SilentlyContinue)) {
        try {
            $wx = [string]$wp.ExecutablePath
            $ours = $false
            if ($wx) {
                $safeWx = Resolve-SafeLocalPath -Path $wx
                if ($safeWx -and ($safeWx -ieq $watchExeForStop)) { $ours = $true }
            } elseif ($wp.CommandLine -and ([string]$wp.CommandLine).IndexOf($InstallDir, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
                $ours = $true
            } else {
                # Path not readable (e.g. watcher started from an elevated context).
                # w11cat-watch.exe holds a machine-wide single-instance mutex, so a
                # leftover instance would block the new one; it is our own process name.
                $ours = $true
            }
            if ($ours) {
                Stop-Process -Id ([int]$wp.ProcessId) -Force -ErrorAction SilentlyContinue
                $stopped++
            }
        } catch {}
    }
    if ($stopped -gt 0) {
        for ($wi = 0; $wi -lt 25; $wi++) {
            if (@(Get-CimInstance Win32_Process -Filter "Name='w11cat-watch.exe'" -ErrorAction SilentlyContinue).Count -eq 0) { break }
            Start-Sleep -Milliseconds 120
        }
        $still = @(Get-CimInstance Win32_Process -Filter "Name='w11cat-watch.exe'" -ErrorAction SilentlyContinue).Count
        if ($still -gt 0) { Warn ("仍有 " + $still + " 个 w11cat-watch.exe 未能结束（可能权限不足），新注入器可能无法启动；请以管理员身份重跑安装") }
    }
    $watcherCmd = Join-Path $InstallDir 'watch.ps1'
    $legacyProcs = Get-CimInstance Win32_Process -Filter "Name='powershell.exe' OR Name='pwsh.exe'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -and ($_.CommandLine -like '*watch.ps1*') -and ($_.CommandLine.IndexOf($watcherCmd, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) }
    foreach ($lp in @($legacyProcs)) { Stop-Process -Id $lp.ProcessId -Force -ErrorAction SilentlyContinue; $stopped++ }
    if ($stopped -gt 0) { Ok ("已停止 " + $stopped + " 个旧 watcher 进程") }

    # 只结束确实加载了 w11cat.dll 的开始菜单宿主（用于完成旧版本替换），不无条件结束系统进程
    $hostStopped = 0
    foreach ($h in @(Get-Process -Name 'StartMenuExperienceHost' -ErrorAction SilentlyContinue)) {
        try {
            $hasOld = [bool]($h.Modules | Where-Object { $_.ModuleName -eq 'w11cat.dll' })
            if ($hasOld) { Stop-Process -Id $h.Id -Force -ErrorAction SilentlyContinue; $hostStopped++ }
        } catch {}
    }
    if ($hostStopped -gt 0) { Ok ("已结束 " + $hostStopped + " 个已加载旧版 w11cat.dll 的宿主进程") }
    Start-Sleep -Milliseconds 500

    $stamp = [Guid]::NewGuid().ToString('N')
    $stageDir = Join-Path $InstallDir ('.stage-' + $stamp)
    $backupDir = Join-Path $InstallDir ('.backup-' + $stamp)
    New-Item -ItemType Directory -Force -Path $stageDir, $backupDir | Out-Null
    $deployList = @(
        @{ Name = 'w11cat.dll'; Src = $DllSource },
        @{ Name = 'w11cat-watch.exe'; Src = $watchSource },
        @{ Name = 'watch.ps1'; Src = (Join-Path $PSScriptRoot 'watch.ps1') },
        @{ Name = 'uninstall.ps1'; Src = (Join-Path $PSScriptRoot 'uninstall.ps1') },
        @{ Name = 'security-common.ps1'; Src = (Join-Path $PSScriptRoot 'security-common.ps1') },
        @{ Name = 'SHA256SUMS.txt'; Src = $sumsSource },
        @{ Name = 'release.json'; Src = $releaseJsonPath }
    )
    try {
        foreach ($f in $deployList) {
            if (-not (Test-Path -LiteralPath $f.Src -PathType Leaf)) { throw ("缺少安装文件：" + $f.Name) }
            Copy-Item -LiteralPath $f.Src -Destination (Join-Path $stageDir $f.Name) -Force
        }
        # 校验暂存副本与发布清单一致
        Assert-FileSha256 -Path (Join-Path $stageDir 'w11cat.dll') -ExpectedSha256 $expectedDll -Label 'staged w11cat.dll' | Out-Null
        Assert-FileSha256 -Path (Join-Path $stageDir 'w11cat-watch.exe') -ExpectedSha256 $expectedWatch -Label 'staged w11cat-watch.exe' | Out-Null

        $markerObj = [ordered]@{
            product = 'w11cat'
            version = $version
            installDir = $InstallDir
            installedAt = (Get-Date).ToString('o')
            sourceCommit = $sourceCommit
            artifacts = [ordered]@{
                'w11cat.dll' = @{ sha256 = $expectedDll }
                'w11cat-watch.exe' = @{ sha256 = $expectedWatch }
            }
        }
        $markerJson = $markerObj | ConvertTo-Json -Depth 5
        [System.IO.File]::WriteAllText((Join-Path $stageDir 'install.json'), $markerJson, (New-Object System.Text.UTF8Encoding($false)))

        $movedNew = New-Object System.Collections.ArrayList
        $movedOld = New-Object System.Collections.ArrayList
        try {
            foreach ($f in (@($deployList) + @(@{ Name = 'install.json'; Src = (Join-Path $stageDir 'install.json') }))) {
                $dst = Join-Path $InstallDir $f.Name
                if (Test-Path -LiteralPath $dst) {
                    Move-Item -LiteralPath $dst -Destination (Join-Path $backupDir $f.Name) -Force
                    [void]$movedOld.Add($f.Name)
                }
                $srcFile = if ($f.Name -eq 'install.json') { $f.Src } else { Join-Path $stageDir $f.Name }
                Move-Item -LiteralPath $srcFile -Destination $dst -Force
                [void]$movedNew.Add($f.Name)
            }
        } catch {
            foreach ($n in @($movedNew)) {
                $dst = Join-Path $InstallDir $n
                if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Force -ErrorAction SilentlyContinue }
            }
            foreach ($n in @($movedOld)) {
                $bk = Join-Path $backupDir $n
                if (Test-Path -LiteralPath $bk) { Move-Item -LiteralPath $bk -Destination (Join-Path $InstallDir $n) -Force -ErrorAction SilentlyContinue }
            }
            throw
        }
        $aclProblems = @()
        foreach ($fname in @('w11cat.dll', 'w11cat-watch.exe', 'watch.ps1', 'uninstall.ps1', 'security-common.ps1')) {
            $aclProblems += @(Get-InstallDirectoryAclProblems -Path (Join-Path $InstallDir $fname))
        }
        if ($aclProblems.Count -gt 0) { throw ("部署文件 ACL 检查失败：" + ($aclProblems -join '; ')) }
        Remove-Item -LiteralPath $backupDir -Recurse -Force -ErrorAction SilentlyContinue
        foreach ($ob in @(Get-ChildItem -LiteralPath $InstallDir -Force -Directory -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -like '.backup-*' -or $_.Name -like '.stage-*' })) {
            try { Remove-Item -LiteralPath $ob.FullName -Recurse -Force -ErrorAction Stop } catch {}
        }
        Ok ("主程序：" + (Join-Path $InstallDir 'w11cat.dll'))
        Ok ("跟随注入器：" + (Join-Path $InstallDir 'w11cat-watch.exe') + "（无窗口）")
        Write-InstallLog -Dir $installLogDir -Message ("deployed version=" + $version + " dllSha=" + $expectedDll)
    } finally {
        if (Test-Path -LiteralPath $stageDir) { Remove-Item -LiteralPath $stageDir -Recurse -Force -ErrorAction SilentlyContinue }
    }

    # ---------- 6. 注册登录自启 ----------
    Step 6 '注册登录自启（永久常驻）'
    $targetDll = Join-Path $InstallDir 'w11cat.dll'
    $watchExe = Join-Path $InstallDir 'w11cat-watch.exe'
    $isAdmin = $false
    try { $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator) } catch {}
    $lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'w11cat.lnk'
    $taskOk = $false
    $taskPointsHere = $false
    if ($existingTask) {
        try {
            $act0 = @($existingTask.Actions) | Select-Object -First 1
            if ($act0 -and $act0.Execute -and ([string]$act0.Execute -ieq $watchExe) -and ([string]$act0.Arguments).IndexOf($targetDll, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) { $taskPointsHere = $true }
        } catch {}
    }
    if ($existingTask -and $taskPointsHere -and (-not $isAdmin)) {
        # Non-elevated session cannot modify the task; the existing owned task already
        # points at this installation, so keep it instead of creating a duplicate launcher.
        Ok ("既有计划任务已指向本安装，保留不变（当前为非管理员会话，无需重建）：" + $taskName)
        $taskOk = $true
        Write-InstallLog -Dir $installLogDir -Message ("task kept (non-elevated) action=" + $watchExe)
    } else {
        if ($existingTask) {
            try { Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction Stop }
            catch { Warn ("无法移除旧计划任务：" + $_.Exception.Message) }
        }
        $action = New-ScheduledTaskAction -Execute $watchExe -Argument ("--dll `"$targetDll`"") -WorkingDirectory $InstallDir
        $triggerLogon = New-ScheduledTaskTrigger -AtLogOn
        $triggerLogon.Delay = 'PT45S'
        $triggers = @($triggerLogon)
        try {
            $daily = New-ScheduledTaskTrigger -Daily -At (Get-Date).Date
            $daily.Repetition = (New-ScheduledTaskTrigger -Once -At (Get-Date) -RepetitionInterval (New-TimeSpan -Minutes 3) -RepetitionDuration (New-TimeSpan -Days 1)).Repetition
            $triggers += $daily
        } catch {
            Warn ("周期自检触发器设置失败（不影响登录自启）：" + $_.Exception.Message)
        }
        $set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew
        try {
            Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $triggers -Settings $set -Description 'w11cat：开始菜单分类管理（跟随注入）[w11cat-managed]' -Force | Out-Null
            Ok ("计划任务已注册：" + $taskName + "（登录 45 秒后自启，每 3 分钟自检复活，开始菜单重启后自动补注入）")
            Write-InstallLog -Dir $installLogDir -Message ("task registered action=" + $watchExe)
            $taskOk = $true
        } catch {
            Warn ("计划任务注册失败（" + $_.Exception.Message + "）；改用启动目录快捷方式（直接启动 w11cat-watch.exe，不经过 PowerShell）")
        }
    }
    if ($taskOk) {
        # Remove a leftover w11cat startup shortcut from earlier versions/fallbacks to avoid double launchers.
        if (Test-Path -LiteralPath $lnk) {
            try {
                $ws = New-Object -ComObject WScript.Shell
                $s = $ws.CreateShortcut($lnk)
                $t = [string]$s.TargetPath; $a = [string]$s.Arguments
                $ownedLnk = ($t -match '(?i)w11cat') -or (($t -match '(?i)powershell') -and ($a -match [regex]::Escape($InstallDir)))
                if ($ownedLnk) { Remove-Item -LiteralPath $lnk -Force -ErrorAction SilentlyContinue; Ok '已清理旧的启动目录快捷方式（计划任务已接管自启）' }
            } catch {}
        }
    } else {
        try {
            $ws = New-Object -ComObject WScript.Shell
            $s = $ws.CreateShortcut($lnk)
            $s.TargetPath = $watchExe
            $s.Arguments = '--dll "' + $targetDll + '"'
            $s.WorkingDirectory = $InstallDir
            $s.Description = 'w11cat 跟随注入器'
            $s.WindowStyle = 7
            $s.Save()
            Ok ("已创建启动快捷方式（直接运行无窗口注入器）：" + $lnk)
            Write-InstallLog -Dir $installLogDir -Message ("startup shortcut action=" + $watchExe)
        } catch {
            Warn ("创建启动快捷方式失败：" + $_.Exception.Message + "；下次登录后需手动运行 " + $watchExe)
        }
    }

    # ---------- 7. 立即启动并注入 ----------
    Step 7 '立即启动并注入'
    Start-Process -FilePath $watchExe -ArgumentList ('--dll "' + $targetDll + '"') -WindowStyle Hidden
    Start-Sleep -Milliseconds 1200
    $watchAlive = $false
    foreach ($wp2 in @(Get-CimInstance Win32_Process -Filter "Name='w11cat-watch.exe'" -ErrorAction SilentlyContinue)) {
        try {
            if ($wp2.ExecutablePath -and ((Resolve-SafeLocalPath -Path ([string]$wp2.ExecutablePath)) -ieq $watchExe)) { $watchAlive = $true }
        } catch {}
    }
    if (-not $watchAlive) { Warn '注入器进程未检测到（可能被安全软件拦截或已有旧实例）；请查看 watch.log' }
    $injected = 0
    foreach ($h in @(Get-Process -Name 'StartMenuExperienceHost' -ErrorAction SilentlyContinue)) {
        try { if ([bool]($h.Modules | Where-Object { $_.ModuleName -eq 'w11cat.dll' })) { $injected++ } } catch {}
    }
    if ($injected -eq 0) {
        try { & (Join-Path $PSScriptRoot 'ui.ps1') win | Out-Null } catch {}
        Start-Sleep -Seconds 3
        foreach ($h in @(Get-Process -Name 'StartMenuExperienceHost' -ErrorAction SilentlyContinue)) {
            try { if ([bool]($h.Modules | Where-Object { $_.ModuleName -eq 'w11cat.dll' })) { $injected++ } } catch {}
        }
    }
    if ($injected -gt 0) { Ok ("已注入开始菜单宿主（" + $injected + " 个进程）") }
    else { Warn '暂未检测到注入（开始菜单宿主可能还没起来，watcher 会自动补注入）' }
    Write-InstallLog -Dir $installLogDir -Message ("install done injected=" + $injected)

    # ---------- 完成 ----------
    Line ''
    Rule 'DarkCyan'
    Line '  安装完成' $C_OK
    Rule 'DarkCyan'
    Line '  怎么用：' 'White'
    Line '    1. 按 Win 打开开始菜单，右下角切到「视图：类别」' 'Gray'
    Line '    2. 右键分类卡片（或卡片里的磁贴）' 'Gray'
    Line '    3. 菜单里可以改名、换图标、添加/移除应用、移动应用、新建/删除分类' 'Gray'
    Line ''
    Line '  卸载：' 'White'
    Line ("    powershell -ExecutionPolicy Bypass -File `"" + (Join-Path $InstallDir 'uninstall.ps1') + "`"") 'Gray'
    Line '  日志：' 'White'
    if ($logEnabled) { Line ("    " + (Join-Path $finalLogDir 'w11cat.log')) 'Gray' }
    else { Line '    已关闭（如需开启，重跑安装并加 -Interactive 或去掉 -NoLog）' 'Gray' }
    Line ''
} catch {
    Fail ("安装终止：" + $_.Exception.Message)
    if ($installLogDir) { Write-InstallLog -Dir $installLogDir -Message ("install FAILED: " + $_.Exception.Message) }
    exit 1
}
