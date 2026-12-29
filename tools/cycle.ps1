param(
    [string]$DllPath = ""
)
# 调试用：停止旧 watcher → 结束当前开始菜单宿主 → 重启 watcher → 按 Win 打开菜单 → 打印日志尾部。
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
if (-not $DllPath) { $DllPath = Join-Path $root 'dist\w11cat.dll' }
if (-not (Test-Path $DllPath)) { throw "dll not found: $DllPath" }
$DllPath = (Resolve-Path $DllPath).Path

Get-CimInstance Win32_Process -Filter "Name='powershell.exe' OR Name='pwsh.exe'" |
    Where-Object { $_.CommandLine -like '*watch.ps1*' } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }

foreach ($p in Get-Process StartMenuExperienceHost -ErrorAction SilentlyContinue) {
    try { Stop-Process -Id $p.Id -Force -ErrorAction Stop } catch {}
}
Start-Sleep -Milliseconds 900

$watchLog = Join-Path $root 'build\watch.log'
Remove-Item $watchLog -ErrorAction SilentlyContinue
Start-Process powershell -WindowStyle Hidden -ArgumentList @(
    '-NoProfile', '-ExecutionPolicy', 'Bypass',
    '-File', (Join-Path $PSScriptRoot 'watch.ps1'),
    '-DllPath', $DllPath
)
Start-Sleep -Milliseconds 600
powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'ui.ps1') win
Start-Sleep -Seconds 3

Write-Output "--- watch.log ---"
Get-Content $watchLog -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 4
Write-Output "--- w11cat.log tail ---"
Get-Content "$env:LOCALAPPDATA\Win11StartCategoryStudio\logs\w11cat.log" -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 12
