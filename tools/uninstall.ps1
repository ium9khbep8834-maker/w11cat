param(
    [string]$InstallDir = "",
    [switch]$Unattended,
    [switch]$KeepData
)
# ============================================================
#  w11cat 卸载（中文交互）
#  · 删除登录自启计划任务
#  · 结束 watcher 与已注入的开始菜单宿主（下次打开即为纯原生）
#  · 可选删除配置与日志
# ============================================================
$ErrorActionPreference = 'Continue'
try { $Host.UI.RawUI.WindowTitle = 'w11cat 卸载程序' } catch {}

$C_TITLE = 'Cyan'; $C_OK = 'Green'; $C_WARN = 'Yellow'; $C_ERR = 'Red'; $C_DIM = 'DarkGray'
function Line([string]$t = '', [string]$c = 'Gray') { Write-Host $t -ForegroundColor $c }
function Rule([string]$c = 'DarkCyan') { Line ('─' * 66) $c }
function Step([int]$n, [string]$t) { Write-Host ''; Write-Host ("  [{0}] {1}" -f $n, $t) -ForegroundColor $C_TITLE }
function Ok([string]$t) { Write-Host ("      ✓ " + $t) -ForegroundColor $C_OK }
function Warn([string]$t) { Write-Host ("      ! " + $t) -ForegroundColor $C_WARN }

if (-not $InstallDir) { $InstallDir = Join-Path $env:LOCALAPPDATA 'w11cat' }
$dataDir = Join-Path $env:LOCALAPPDATA 'Win11StartCategoryStudio'

try { Clear-Host } catch {}
Line ''; Line '  ╔══════════════════════════════════════════════════════════════╗' 'Cyan'
Line '  ║            w11cat · 开始菜单分类管理  卸载程序               ║' 'Cyan'
Line '  ╚══════════════════════════════════════════════════════════════╝' 'Cyan'

# ---------- 1. 停止自启 ----------
Step 1 '移除开机自启'
$ErrorActionPreference = 'Continue'
schtasks /Query /TN 'w11cat' *> $null
$taskExists = ($LASTEXITCODE -eq 0)
if ($taskExists) {
    schtasks /Delete /TN 'w11cat' /F *> $null
    Ok '已删除计划任务 w11cat'
} else { Line '      · 未发现计划任务（可能已移除）' $C_DIM }
$ErrorActionPreference = 'Continue'
$lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'w11cat.lnk'
if (Test-Path $lnk) { Remove-Item $lnk -Force; Ok '已删除启动目录快捷方式' }

# ---------- 2. 结束常驻进程 ----------
Step 2 '结束常驻跟随进程'
$killed = 0
Get-CimInstance Win32_Process -Filter "Name='powershell.exe' OR Name='pwsh.exe'" |
    Where-Object { $_.CommandLine -like '*watch.ps1*' } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue; $killed++ }
Get-Process 'w11cat-watch' -ErrorAction SilentlyContinue |
    ForEach-Object { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue; $killed++ }
if ($killed -gt 0) { Ok ("已结束 " + $killed + " 个 watcher 进程") } else { Line '      · 没有正在运行的 watcher' $C_DIM }

# ---------- 3. 卸载注入 ----------
Step 3 '卸载开始菜单中的注入模块'
$hosts = Get-Process StartMenuExperienceHost -ErrorAction SilentlyContinue
$any = $false
foreach ($h in $hosts) {
    $has = $false
    try { $has = [bool]($h.Modules | Where-Object { $_.ModuleName -like 'w11cat*' }) } catch {}
    if ($has) {
        try { Stop-Process -Id $h.Id -Force -ErrorAction Stop; Ok ("已结束已注入宿主 pid=" + $h.Id + "（下次打开开始菜单为纯原生）"); $any = $true } catch { Warn ("无法结束 pid=" + $h.Id) }
    }
}
if (-not $any) { Line '      · 未发现加载了 w11cat 的宿主' $C_DIM }

# ---------- 4. 清理数据 ----------
Step 4 '清理配置与日志'
$del = $false
if (-not $Unattended) {
    Line ("      配置与日志目录：" + $dataDir) 'White'
    Line '        [1] 删除（恢复完全干净的原生状态）   [2] 保留（以后重装可直接沿用）' $C_DIM
    do { $sel = Read-Host '      请输入 1 或 2' } while ($sel -notin @('1', '2'))
    $del = ($sel -eq '1')
} else { $del = (-not $KeepData) }
if ($del -and (Test-Path $dataDir)) { Remove-Item $dataDir -Recurse -Force; Ok '已删除配置与日志' }
elseif (Test-Path $dataDir) { Line '      · 已保留配置与日志' $C_DIM }

# ---------- 5. 删除程序文件 ----------
Step 5 '删除程序文件'
if (Test-Path $InstallDir) {
    try { Remove-Item $InstallDir -Recurse -Force -ErrorAction Stop; Ok ("已删除：" + $InstallDir) }
    catch { Warn ("删除失败（文件可能被占用）：" + $InstallDir) }
} else { Line '      · 安装目录不存在' $C_DIM }

Line ''
Rule 'DarkCyan'
Line '  卸载完成，开始菜单已恢复原生' $C_OK
Rule 'DarkCyan'
Line '  按 Win 打开开始菜单即可确认（不再有自定义右键菜单）' 'Gray'
Line ''
