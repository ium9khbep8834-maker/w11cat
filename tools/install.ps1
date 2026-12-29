param(
    [string]$InstallDir = "",
    [string]$DllSource = "",
    [string]$LogDir = "",
    [switch]$NoLog,
    [switch]$Interactive
)
# ============================================================
#  w11cat 一键部署
#  · 默认全自动：程序装到 %LOCALAPPDATA%\w11cat，日志默认开启，
#    注册登录自启计划任务并立即注入当前开始菜单 —— 不需要任何交互
#  · 想自定义安装目录 / 关日志：加 -Interactive 逐项询问，
#    或直接传 -InstallDir / -LogDir / -NoLog
# ============================================================
$ErrorActionPreference = 'Stop'
try { $Host.UI.RawUI.WindowTitle = 'w11cat 安装程序' } catch {}
$Unattended = -not $Interactive

$C_TITLE = 'Cyan'; $C_OK = 'Green'; $C_WARN = 'Yellow'; $C_ERR = 'Red'; $C_DIM = 'DarkGray'; $C_KEY = 'Magenta'
function Line([string]$t = '', [string]$c = 'Gray') { Write-Host $t -ForegroundColor $c }
function Rule([string]$c = 'DarkCyan') { Line ('─' * 66) $c }
function Step([int]$n, [string]$t) { Write-Host ''; Write-Host ("  [{0}] {1}" -f $n, $t) -ForegroundColor $C_TITLE }
function Ok([string]$t) { Write-Host ("      ✓ " + $t) -ForegroundColor $C_OK }
function Warn([string]$t) { Write-Host ("      ! " + $t) -ForegroundColor $C_WARN }
function Fail([string]$t) { Write-Host ("      ✗ " + $t) -ForegroundColor $C_ERR }

$repo = Split-Path -Parent $PSScriptRoot
if (-not $DllSource) { $DllSource = Join-Path $repo 'dist\w11cat.dll' }
if (-not $InstallDir) { $InstallDir = Join-Path $env:LOCALAPPDATA 'w11cat' }

try { Clear-Host } catch {}
Line ''; Line '  ╔══════════════════════════════════════════════════════════════╗' 'Cyan'
Line '  ║            w11cat · 开始菜单分类管理  安装程序               ║' 'Cyan'
Line '  ║      原生分类卡片保留 · 右键改名/换图标/增删应用/自定义分类  ║' 'DarkCyan'
Line '  ╚══════════════════════════════════════════════════════════════╝' 'Cyan'
Line ('        版本 1.0   ·   ' + (Get-Date -Format 'yyyy-MM-dd HH:mm') + '   ·   ' + $(if ($Unattended) { '全自动安装' } else { '交互安装' })) $C_DIM

# ---------- 1. 环境检查 ----------
Step 1 '检查系统环境'
if (-not (Test-Path $DllSource)) { Fail "找不到 DLL：$DllSource"; Fail '请确认解压完整（dist\w11cat.dll 应存在）'; exit 1 }
Ok ("DLL 来源：" + $DllSource + "（" + [Math]::Round((Get-Item $DllSource).Length / 1KB) + " KB）")

$os = Get-CimInstance Win32_OperatingSystem
$build = [int](Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuildNumber
Line ("      · 系统：" + $os.Caption + "  Build " + $build) $C_DIM
if ($build -lt 22000) { Fail '仅支持 Windows 11（Build 22000 及以上）'; exit 1 }

$smDll = Get-ChildItem 'C:\Windows\SystemApps\MicrosoftWindows.Client.Core_*\StartMenu.dll' -ErrorAction SilentlyContinue | Select-Object -First 1
if ($smDll) {
    $ver = (Get-Item $smDll.FullName).VersionInfo.FileVersion
    Line ("      · StartMenu.dll 版本：" + $ver) $C_DIM
    if ($ver -notlike '2610.*') { Warn '该项目仅在 2610.22004.400.0 上验证；版本不符时 Hook 会自动跳过，不会崩溃' }
} else { Warn '未找到 StartMenu.dll，注入可能无效' }

# ---------- 2. 安装目录 ----------
Step 2 '安装目录'
if (-not $Unattended) {
    Line ("      默认：" + $InstallDir) 'White'
    $ans = Read-Host '      回车使用默认目录，或输入其它路径'
    if ($ans.Trim()) { $InstallDir = $ans.Trim().Trim('"') }
}
New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
Ok ("安装到：" + $InstallDir)

# ---------- 3. 日志设置 ----------
Step 3 '日志设置'
$logEnabled = -not $NoLog
if (-not $Unattended -and -not $NoLog) {
    Line '      是否开启运行日志？（便于排查问题，只写很小的文本文件）' 'White'
    Line '        [1] 开启（推荐，默认）      [2] 不开启' $C_DIM
    $sel = Read-Host '      直接回车 = 开启'
    if ($sel.Trim() -eq '2') { $logEnabled = $false }
}
if ($logEnabled) {
    if (-not $LogDir) { $LogDir = Join-Path $InstallDir 'logs' }
    if (-not $Unattended) {
        Line ("      日志目录（回车使用默认：" + $LogDir + "）") 'White'
        $ans = Read-Host '      日志目录'
        if ($ans.Trim()) { $LogDir = $ans.Trim().Trim('"') }
    }
    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
    $logFile = 'w11cat.log'
    Ok ("日志已开启：" + (Join-Path $LogDir $logFile))
    Line ("      · 超过 4MB 自动轮转为 " + $logFile + ".old") $C_DIM
} else {
    Ok '日志已关闭（不产生任何日志文件）'
}

# ---------- 4. 部署文件 ----------
Step 4 '部署文件'
Get-CimInstance Win32_Process -Filter "Name='powershell.exe' OR Name='pwsh.exe'" |
    Where-Object { $_.CommandLine -like '*watch.ps1*' } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Get-Process 'w11cat-watch' -ErrorAction SilentlyContinue | ForEach-Object { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue }
foreach ($p in Get-Process StartMenuExperienceHost -ErrorAction SilentlyContinue) {
    try { Stop-Process -Id $p.Id -Force -ErrorAction Stop } catch {}
}
Start-Sleep -Milliseconds 800
$targetDll = Join-Path $InstallDir 'w11cat.dll'
Copy-Item $DllSource $targetDll -Force
Copy-Item (Join-Path $PSScriptRoot 'watch.ps1') (Join-Path $InstallDir 'watch.ps1') -Force
Copy-Item (Join-Path $PSScriptRoot 'uninstall.ps1') (Join-Path $InstallDir 'uninstall.ps1') -Force
$watchExe = Join-Path $InstallDir 'w11cat-watch.exe'
$exeSource = Join-Path $repo 'dist\w11cat-watch.exe'
if (-not (Test-Path $exeSource)) { $exeSource = Join-Path $repo 'build\w11cat-watch.exe' }
if (Test-Path $exeSource) {
    Copy-Item $exeSource $watchExe -Force
    Ok ("跟随注入器：" + $watchExe + "（无窗口）")
} else {
    $watchExe = ''
    Warn '未找到 w11cat-watch.exe，退回 powershell 方式（登录自启时会闪一下窗口）'
}
Ok ("主程序：" + $targetDll)

$dataDir = Join-Path $env:LOCALAPPDATA 'Win11StartCategoryStudio'
New-Item -ItemType Directory -Force -Path $dataDir | Out-Null
$settings = @{ log = @{ enabled = [bool]$logEnabled; dir = $(if ($logEnabled) { $LogDir } else { '' }); file = 'w11cat.log' } }
[IO.File]::WriteAllText((Join-Path $dataDir 'settings.json'), ($settings | ConvertTo-Json -Depth 4), [Text.UTF8Encoding]::new($false))
Ok ("设置文件：" + (Join-Path $dataDir 'settings.json'))
$cfgPath = Join-Path $dataDir 'config.json'
if (-not (Test-Path $cfgPath)) {
    [IO.File]::WriteAllText($cfgPath, "{`n  `"version`": 1,`n  `"customs`": [],`n  `"renames`": {},`n  `"icons`": {},`n  `"appDest`": {}`n}`n", [Text.UTF8Encoding]::new($false))
    Ok ("配置文件（新建）：" + $cfgPath)
} else { Ok ("配置文件（保留原有自定义）：" + $cfgPath) }

# ---------- 5. 开机自启 ----------
Step 5 '注册登录自启（永久常驻）'
$taskName = 'w11cat'
$ErrorActionPreference = 'Continue'
schtasks /Query /TN $taskName *> $null
$taskExists = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = 'Stop'
if ($taskExists) { schtasks /Delete /TN $taskName /F *> $null }
if ($watchExe -and (Test-Path $watchExe)) {
    # 直接跑无窗口原生 EXE：没有 powershell、没有控制台窗口
    $action = New-ScheduledTaskAction -Execute $watchExe -Argument ("--dll `"$targetDll`"") -WorkingDirectory $InstallDir
} else {
    $action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument ("-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$InstallDir\watch.ps1`" -DllPath `"$targetDll`"")
}
# 登录后延迟 45 秒再起：登录瞬间会话尚未初始化完成，隐藏进程会被系统直接终结（0xC000013A），
# 连脚本第一行都跑不到，导致重启后看起来「完全没生效」。
$triggerLogon = New-ScheduledTaskTrigger -AtLogOn
$triggerLogon.Delay = 'PT45S'
$triggers = @($triggerLogon)
try {
    # 周期自检：每日触发器 + 每 3 分钟重复（持续 1 天）→ watcher 被外部杀掉后最多 3 分钟自动复活。
    # 实测 AtLogOn 上的 Repetition 不会真正触发，必须由 Daily/Once 触发器承载重复。
    $daily = New-ScheduledTaskTrigger -Daily -At (Get-Date).Date
    $daily.Repetition = (New-ScheduledTaskTrigger -Once -At (Get-Date) -RepetitionInterval (New-TimeSpan -Minutes 3) -RepetitionDuration (New-TimeSpan -Days 1)).Repetition
    $triggers += $daily
} catch {
    Warn ("周期自检触发器设置失败（不影响登录自启）：" + $_.Exception.Message)
}
$set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew
try {
    Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $triggers -Settings $set -Description 'w11cat：开始菜单分类管理（跟随注入）' -Force | Out-Null
    Ok ("计划任务已注册：" + $taskName + "（登录 45 秒后自启，每 3 分钟自检复活，开始菜单重启后自动补注入）")
} catch {
    Warn ("计划任务注册失败：" + $_.Exception.Message + "，改用启动目录快捷方式")
    $lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'w11cat.lnk'
    $ws = New-Object -ComObject WScript.Shell
    $s = $ws.CreateShortcut($lnk)
    $s.TargetPath = 'powershell.exe'
    $s.Arguments = "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$InstallDir\watch.ps1`" -DllPath `"$targetDll`""
    $s.WorkingDirectory = $InstallDir
    $s.Save()
    Ok ("已创建启动快捷方式：" + $lnk)
}

# ---------- 6. 立即生效 ----------
Step 6 '立即启动并注入'
if ($watchExe -and (Test-Path $watchExe)) {
    Start-Process -FilePath $watchExe -ArgumentList @('--dll', $targetDll) -WindowStyle Hidden
} else {
    Start-Process powershell -WindowStyle Hidden -ArgumentList @('-NoProfile', '-WindowStyle', 'Hidden', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $InstallDir 'watch.ps1'), '-DllPath', $targetDll)
}
Start-Sleep -Milliseconds 700
& (Join-Path $PSScriptRoot 'ui.ps1') win | Out-Null
Start-Sleep -Seconds 3
$injected = 0
foreach ($h in Get-Process StartMenuExperienceHost -ErrorAction SilentlyContinue) {
    $has = $false
    try { $has = [bool]($h.Modules | Where-Object { $_.ModuleName -eq 'w11cat.dll' }) } catch {}
    if ($has) { $injected++; Ok ("已注入开始菜单宿主 pid=" + $h.Id) }
}
if ($injected -eq 0) { Warn '暂未检测到注入（开始菜单宿主可能还没起来，watcher 会自动补注入）' }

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
if ($logEnabled) {
    Line '  日志：' 'White'
    Line ("    " + (Join-Path $LogDir 'w11cat.log')) 'Gray'
} else { Line '  日志：已关闭（如需开启，重跑安装并加 -Interactive 或去掉 -NoLog）' 'Gray' }
Line ''
