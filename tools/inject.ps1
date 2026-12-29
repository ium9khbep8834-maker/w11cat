param(
    [string]$ProcessName = "StartMenuExperienceHost",
    [string]$DllPath = ""
)
# 向已运行的目标进程注入 DLL（CreateRemoteThread + LoadLibraryW）。
$ErrorActionPreference = 'Stop'
if (-not $DllPath) { $DllPath = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist\w11cat.dll' }
if (-not (Test-Path $DllPath)) { throw "dll not found: $DllPath" }
$DllPath = (Resolve-Path $DllPath).Path

Add-Type @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public class Injector {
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
        if (hp == IntPtr.Zero) return "OpenProcess failed: " + Marshal.GetLastWin32Error();
        IntPtr k32 = GetModuleHandleW("kernel32.dll");
        IntPtr loadLib = GetProcAddress(k32, "LoadLibraryW");
        byte[] bytes = Encoding.Unicode.GetBytes(dll + "\0");
        IntPtr mem = VirtualAllocEx(hp, IntPtr.Zero, (UIntPtr)bytes.Length, 0x3000, 0x04);
        if (mem == IntPtr.Zero) { CloseHandle(hp); return "VirtualAllocEx failed: " + Marshal.GetLastWin32Error(); }
        UIntPtr written;
        if (!WriteProcessMemory(hp, mem, bytes, (UIntPtr)bytes.Length, out written)) { CloseHandle(hp); return "WriteProcessMemory failed: " + Marshal.GetLastWin32Error(); }
        uint tid;
        IntPtr th = CreateRemoteThread(hp, IntPtr.Zero, UIntPtr.Zero, loadLib, mem, 0, out tid);
        if (th == IntPtr.Zero) { CloseHandle(hp); return "CreateRemoteThread failed: " + Marshal.GetLastWin32Error(); }
        WaitForSingleObject(th, 10000);
        uint code; GetExitCodeThread(th, out code);
        CloseHandle(th); CloseHandle(hp);
        return "OK thread=" + tid + " LoadLibraryW=0x" + code.ToString("X");
    }
}
"@

$procs = Get-Process $ProcessName -ErrorAction SilentlyContinue
if (-not $procs) { Write-Output "process not found: $ProcessName (先按 Win 打开一次开始菜单)"; exit 1 }
foreach ($p in $procs) {
    Write-Output ("PID=" + $p.Id + " " + [Injector]::Inject([uint32]$p.Id, $DllPath))
}
