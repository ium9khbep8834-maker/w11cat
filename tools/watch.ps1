param(
    [string]$DllPath = "",
    [int]$IntervalMs = 300,
    [int]$MaxSeconds = 0
)
# 常驻跟随注入：轮询开始菜单宿主，对新出现的宿主自动注入。
# 关闭本窗口即停止跟随（已注入的宿主继续有效，直到宿主退出）。
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot
if (-not $DllPath) {
    $DllPath = Join-Path $root 'dist\w11cat.dll'
    if (-not (Test-Path $DllPath)) { $DllPath = Join-Path $PSScriptRoot 'w11cat.dll' }
}
if (-not (Test-Path $DllPath)) { throw "dll not found: $DllPath" }
$DllPath = (Resolve-Path $DllPath).Path

Add-Type @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public class W11Injector {
    [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr VirtualAllocEx(IntPtr h, IntPtr addr, UIntPtr size, uint type, uint protect);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool WriteProcessMemory(IntPtr h, IntPtr addr, byte[] buf, UIntPtr size, out UIntPtr written);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr CreateRemoteThread(IntPtr h, IntPtr attr, UIntPtr stack, IntPtr start, IntPtr param, uint flags, out uint tid);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool GetExitCodeThread(IntPtr h, out uint code);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)] public static extern IntPtr GetModuleHandleW(string name);
    [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)] public static extern IntPtr LoadLibraryW(string path);
    [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr GetProcAddress(IntPtr mod, string name);
    public static string Inject(uint pid, string dll) {
        IntPtr hp = OpenProcess(0x1FFFFF, false, pid);
        if (hp == IntPtr.Zero) return "ERR OpenProcess " + Marshal.GetLastWin32Error();
        IntPtr k32 = GetModuleHandleW("kernel32.dll");
        IntPtr loadLib = GetProcAddress(k32, "LoadLibraryW");
        byte[] bytes = Encoding.Unicode.GetBytes(dll + "\0");
        IntPtr mem = VirtualAllocEx(hp, IntPtr.Zero, (UIntPtr)bytes.Length, 0x3000, 0x04);
        if (mem == IntPtr.Zero) { CloseHandle(hp); return "ERR VirtualAllocEx " + Marshal.GetLastWin32Error(); }
        UIntPtr written;
        if (!WriteProcessMemory(hp, mem, bytes, (UIntPtr)bytes.Length, out written)) { CloseHandle(hp); return "ERR WriteProcessMemory " + Marshal.GetLastWin32Error(); }
        uint tid;
        IntPtr th = CreateRemoteThread(hp, IntPtr.Zero, UIntPtr.Zero, loadLib, mem, 0, out tid);
        if (th == IntPtr.Zero) { CloseHandle(hp); return "ERR CreateRemoteThread " + Marshal.GetLastWin32Error(); }
        WaitForSingleObject(th, 10000);
        uint code; GetExitCodeThread(th, out code);
        CloseHandle(th); CloseHandle(hp);
        return "OK 0x" + code.ToString("X");
    }
}
"@

$logDir = Join-Path $PSScriptRoot 'logs'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$logFile = Join-Path $logDir 'watch.log'
function WLog([string]$msg) {
    try { Add-Content -Path $logFile -Encoding UTF8 -Value ("[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss.fff'), $msg) } catch {}
}
WLog ("watcher start pid=$PID dll=$DllPath")

$done = @{}
$start = Get-Date
$loop = 0
while ($true) {
    if ($MaxSeconds -gt 0 -and ((Get-Date) - $start).TotalSeconds -gt $MaxSeconds) { break }
    $loop++
    $live = @{}
    foreach ($p in Get-Process StartMenuExperienceHost -ErrorAction SilentlyContinue) {
        $id = [int]$p.Id
        $live[$id] = $true
        $needInject = -not $done.ContainsKey($id)
        if (-not $needInject -and ($loop % 10) -eq 0) {
            # 定期复核：宿主可能重新加载/卸载过模块
            try { $needInject = -not [bool]($p.Modules | Where-Object { $_.ModuleName -eq 'w11cat.dll' }) } catch { $needInject = $false }
        }
        if (-not $needInject) { continue }
        $r = [W11Injector]::Inject([uint32]$id, $DllPath)
        if ($r -like 'OK*') {
            $done[$id] = $true
            WLog ("injected pid=" + $id + " " + $r)
        } else {
            $failCount = if ($failCount) { $failCount + 1 } else { 1 }
            if ($failCount -le 3 -or ($failCount % 100) -eq 0) { WLog ("inject FAILED pid=" + $id + " " + $r + " (try " + $failCount + ")") }
        }
    }
    foreach ($k in @($done.Keys)) { if (-not $live.ContainsKey($k)) { $done.Remove($k) } }
    Start-Sleep -Milliseconds $IntervalMs
}
