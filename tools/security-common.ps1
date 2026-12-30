# w11cat shared security helpers (Windows PowerShell 5.1 compatible)
# Used by install/uninstall/inject/watch scripts and the test suite.

function Get-FileSha256Hex {
    param([Parameter(Mandatory=$true)][string]$Path)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)
        try {
            $hash = $sha.ComputeHash($fs)
        } finally {
            $fs.Dispose()
        }
        return ([System.BitConverter]::ToString($hash) -replace '-', '').ToLowerInvariant()
    } finally {
        $sha.Dispose()
    }
}

function Read-Sha256Sums {
    param([Parameter(Mandatory=$true)][string]$Path)
    $out = @{}
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $out }
    $info = Get-Item -LiteralPath $Path
    if ($info.Length -gt 65536) { throw "SHA256SUMS file too large: $Path" }
    foreach ($line in [System.IO.File]::ReadAllLines($Path)) {
        $t = $line.Trim()
        if ($t.Length -eq 0 -or $t.StartsWith('#')) { continue }
        if ($t -match '^([0-9a-fA-F]{64})\s+\*?(.+)$') {
            $h = $Matches[1].ToLowerInvariant()
            $name = $Matches[2].Trim()
            $out[$name.ToLowerInvariant()] = $h
        }
    }
    return $out
}

function Get-ExpectedHashFromSums {
    param(
        [Parameter(Mandatory=$true)][string]$SumsPath,
        [Parameter(Mandatory=$true)][string]$FileName
    )
    $sums = Read-Sha256Sums -Path $SumsPath
    $key = $FileName.ToLowerInvariant().Replace('\', '/')
    if ($sums.ContainsKey($key)) { return $sums[$key] }
    $base = [System.IO.Path]::GetFileName($FileName).ToLowerInvariant()
    if ($sums.ContainsKey($base)) { return $sums[$base] }
    return $null
}

function Test-FileSha256 {
    param(
        [Parameter(Mandatory=$true)][string]$Path,
        [Parameter(Mandatory=$true)][string]$ExpectedSha256
    )
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    if ($ExpectedSha256 -notmatch '^[0-9a-fA-F]{64}$') { return $false }
    try {
        $actual = Get-FileSha256Hex -Path $Path
    } catch {
        return $false
    }
    return ($actual -eq $ExpectedSha256.ToLowerInvariant())
}

function Assert-FileSha256 {
    param(
        [Parameter(Mandatory=$true)][string]$Path,
        [Parameter(Mandatory=$true)][string]$ExpectedSha256,
        [string]$Label = ''
    )
    $name = if ($Label) { $Label } else { [System.IO.Path]::GetFileName($Path) }
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Integrity check failed: file not found: $Path"
    }
    if ($ExpectedSha256 -notmatch '^[0-9a-fA-F]{64}$') {
        throw "Integrity check failed: invalid expected SHA-256 for $name"
    }
    $actual = Get-FileSha256Hex -Path $Path
    if ($actual -ne $ExpectedSha256.ToLowerInvariant()) {
        throw "Integrity check failed for ${name}: expected $($ExpectedSha256.ToLowerInvariant()) got $actual"
    }
    return $actual
}

function Resolve-SafeLocalPath {
    param(
        [string]$Path,
        [switch]$MustExist,
        [int]$MaxLength = 1024
    )
    if ([string]::IsNullOrWhiteSpace($Path)) { return $null }
    if ($Path.Length -gt $MaxLength) { return $null }
    if ($Path -match '[\x00-\x1F]') { return $null }
    if (-not [System.IO.Path]::IsPathRooted($Path)) { return $null }
    foreach ($rawSeg in ($Path -replace '/', '\').Split('\')) {
        if ($rawSeg -eq '.' -or $rawSeg -eq '..') { return $null }
    }
    try {
        $full = [System.IO.Path]::GetFullPath($Path)
    } catch {
        return $null
    }
    if ($full -notmatch '^[A-Za-z]:\\') { return $null }
    $rest = $full.Substring(3)
    foreach ($seg in $rest.Split('\')) {
        if ($seg.Length -eq 0) { continue }
        if ($seg.Contains(':')) { return $null }
        $base = $seg.TrimEnd('.', ' ')
        if ($base -match '^(?i:CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])$') { return $null }
    }
    if ($MustExist -and -not (Test-Path -LiteralPath $full)) { return $null }
    return $full
}

function Test-ArchiveEntryNameSafe {
    param([string]$Name)
    if ([string]::IsNullOrEmpty($Name)) { return $false }
    if ($Name.Length -gt 1024) { return $false }
    if ($Name -match '[\x00-\x1F]') { return $false }
    if ($Name.Contains('\')) { return $false }
    if ($Name.Contains(':')) { return $false }
    if ($Name.StartsWith('/')) { return $false }
    if ($Name -match '^[A-Za-z]:') { return $false }
    foreach ($seg in $Name.Split('/')) {
        if ($seg -eq '..' -or $seg -eq '.') { return $false }
    }
    return $true
}

function Assert-SafeZipArchive {
    param(
        [Parameter(Mandatory=$true)][string]$ZipPath,
        [Parameter(Mandatory=$true)][string]$DestDir,
        [int]$MaxEntries = 500,
        [long]$MaxTotalBytes = 67108864,
        [long]$MaxEntryBytes = 16777216
    )
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zipFull = [System.IO.Path]::GetFullPath($ZipPath)
    if (-not (Test-Path -LiteralPath $zipFull -PathType Leaf)) { throw "ZIP not found: $zipFull" }
    $destRoot = [System.IO.Path]::GetFullPath($DestDir).TrimEnd('\') + '\'
    $archive = [System.IO.Compression.ZipFile]::OpenRead($zipFull)
    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    try {
        $count = 0
        $total = [long]0
        foreach ($e in $archive.Entries) {
            $count++
            if ($count -gt $MaxEntries) { throw "ZIP entry count exceeds limit ($MaxEntries)" }
            $name = $e.FullName
            if (-not (Test-ArchiveEntryNameSafe -Name $name)) { throw "Unsafe ZIP entry name: $name" }
            if (-not $seen.Add($name)) { throw "Duplicate ZIP entry: $name" }
            $mode = (($e.ExternalAttributes -shr 16) -band 0xF000)
            if ($mode -eq 0xA000) { throw "ZIP contains a symbolic link: $name" }
            if ($e.Length -lt 0 -or $e.Length -gt $MaxEntryBytes) { throw "ZIP entry too large: $name ($($e.Length) bytes)" }
            $total += $e.Length
            if ($total -gt $MaxTotalBytes) { throw "ZIP uncompressed size exceeds limit ($MaxTotalBytes bytes)" }
            $target = [System.IO.Path]::GetFullPath([System.IO.Path]::Combine($destRoot, $name))
            if (-not $target.StartsWith($destRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
                throw "ZIP path traversal detected: $name"
            }
            if ($target -eq $destRoot.TrimEnd('\')) {
                throw "Invalid ZIP entry target: $name"
            }
        }
        return [pscustomobject]@{ EntryCount = $count; TotalBytes = $total }
    } finally {
        $archive.Dispose()
    }
}

function Expand-SafeZipArchive {
    param(
        [Parameter(Mandatory=$true)][string]$ZipPath,
        [Parameter(Mandatory=$true)][string]$DestDir
    )
    $info = Assert-SafeZipArchive -ZipPath $ZipPath -DestDir $DestDir
    if (-not (Test-Path -LiteralPath $DestDir)) {
        New-Item -ItemType Directory -Force -Path $DestDir | Out-Null
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [System.IO.Compression.ZipFile]::ExtractToDirectory([System.IO.Path]::GetFullPath($ZipPath), [System.IO.Path]::GetFullPath($DestDir))
    return $info
}

function Get-InstallDirectoryAclProblems {
    param([Parameter(Mandatory=$true)][string]$Path)
    $problems = @()
    if (-not (Test-Path -LiteralPath $Path)) { return $problems }
    $allowed = @(
        ([System.Security.Principal.WindowsIdentity]::GetCurrent()).User.Value,
        'S-1-5-18',
        'S-1-5-32-544'
    )
    $writeMask = [int64](
        [int64][System.Security.AccessControl.FileSystemRights]::WriteData -bor
        [int64][System.Security.AccessControl.FileSystemRights]::AppendData -bor
        [int64][System.Security.AccessControl.FileSystemRights]::WriteAttributes -bor
        [int64][System.Security.AccessControl.FileSystemRights]::WriteExtendedAttributes -bor
        [int64][System.Security.AccessControl.FileSystemRights]::Delete -bor
        [int64][System.Security.AccessControl.FileSystemRights]::DeleteSubdirectoriesAndFiles -bor
        [int64][System.Security.AccessControl.FileSystemRights]::ChangePermissions -bor
        [int64][System.Security.AccessControl.FileSystemRights]::TakeOwnership
    )
    $acl = Get-Acl -LiteralPath $Path
    foreach ($r in $acl.Access) {
        if ($r.AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Allow) { continue }
        $bits = [int64]$r.FileSystemRights
        if (($bits -band $writeMask) -eq 0) { continue }
        $sid = $null
        try {
            $sid = $r.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value
        } catch {
            $sid = [string]$r.IdentityReference.Value
        }
        if ($allowed -notcontains $sid) {
            $problems += ("{0} : {1} : {2}" -f $r.IdentityReference.Value, $r.FileSystemRights, $r.InheritanceFlags)
        }
    }
    return $problems
}

function Protect-InstallDirectory {
    param([Parameter(Mandatory=$true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) {
        New-Item -ItemType Directory -Force -Path $Path | Out-Null
    }
    $pre = @(Get-InstallDirectoryAclProblems -Path $Path)
    if ($pre.Count -eq 0) {
        return [pscustomobject]@{ Changed = $false; Problems = @() }
    }
    $acl = Get-Acl -LiteralPath $Path
    $acl.SetAccessRuleProtection($true, $false)
    foreach ($rule in @($acl.Access)) {
        [void]$acl.RemoveAccessRuleSpecific($rule)
    }
    $me = ([System.Security.Principal.WindowsIdentity]::GetCurrent()).User
    $sids = @(
        $me,
        (New-Object System.Security.Principal.SecurityIdentifier('S-1-5-18')),
        (New-Object System.Security.Principal.SecurityIdentifier('S-1-5-32-544'))
    )
    foreach ($sid in $sids) {
        $rule = New-Object System.Security.AccessControl.FileSystemAccessRule(
            $sid,
            [System.Security.AccessControl.FileSystemRights]::FullControl,
            [System.Security.AccessControl.InheritanceFlags]'ContainerInherit,ObjectInherit',
            [System.Security.AccessControl.PropagationFlags]::None,
            [System.Security.AccessControl.AccessControlType]::Allow)
        $acl.AddAccessRule($rule)
    }
    try { $acl.SetOwner($me) } catch {}
    Set-Acl -LiteralPath $Path -AclObject $acl
    $post = @(Get-InstallDirectoryAclProblems -Path $Path)
    if ($post.Count -gt 0) {
        throw ("Install directory ACL is not safe after hardening: " + ($post -join '; '))
    }
    return [pscustomobject]@{ Changed = $true; Problems = $pre }
}

function Test-W11CatTaskOwned {
    param($Task)
    if ($null -eq $Task) { return $false }
    $actions = @($Task.Actions)
    if ($actions.Count -eq 0) { return $false }
    $desc = ''
    if ($Task.PSObject.Properties.Name -contains 'Description') { $desc = [string]$Task.Description }
    foreach ($a in $actions) {
        if ($null -eq $a) { return $false }
        $exe = [System.IO.Path]::GetFileName([string]$a.Execute).ToLowerInvariant()
        $argsText = [string]$a.Arguments
        if ($exe -eq 'w11cat-watch.exe') {
            if ($argsText -notmatch '(?i)w11cat\.dll') { return $false }
            if ($desc -notmatch '(?i)w11cat') { return $false }
            if (([string]$a.Execute) -notmatch '(?i)\\w11cat\\' -and $desc -notmatch '(?i)\[w11cat-managed\]') { return $false }
        } elseif ($exe -eq 'powershell.exe' -or $exe -eq 'pwsh.exe') {
            if ($argsText -notmatch '(?i)watch\.ps1' -or $argsText -notmatch '(?i)w11cat') { return $false }
            if ($desc -notmatch '(?i)w11cat' -and $argsText -notmatch '(?i)\\w11cat\\') { return $false }
        } else {
            return $false
        }
    }
    return $true
}

function Read-InstallMarker {
    param([Parameter(Mandatory=$true)][string]$InstallDir)
    $markerPath = Join-Path $InstallDir 'install.json'
    if (-not (Test-Path -LiteralPath $markerPath -PathType Leaf)) { return $null }
    try {
        $info = Get-Item -LiteralPath $markerPath
        if ($info.Length -gt 65536) { return $null }
        return ([System.IO.File]::ReadAllText($markerPath, [System.Text.Encoding]::UTF8) | ConvertFrom-Json)
    } catch {
        return $null
    }
}

function Test-InstallDirOwned {
    param([Parameter(Mandatory=$true)][string]$InstallDir)
    $m = Read-InstallMarker -InstallDir $InstallDir
    if ($null -eq $m) { return $false }
    if ([string]$m.product -ne 'w11cat') { return $false }
    if (-not $m.installDir) { return $false }
    try {
        $a = [System.IO.Path]::GetFullPath([string]$m.installDir).TrimEnd('\')
        $b = [System.IO.Path]::GetFullPath($InstallDir).TrimEnd('\')
        return ($a -ieq $b)
    } catch {
        return $false
    }
}

function Get-AuthenticodeInfo {
    param([Parameter(Mandatory=$true)][string]$Path)
    try {
        $sig = Get-AuthenticodeSignature -LiteralPath $Path -ErrorAction Stop
        $cert = $sig.SignerCertificate
        return [pscustomobject]@{
            Status = [string]$sig.Status
            StatusMessage = [string]$sig.StatusMessage
            SignatureType = [string]$sig.SignatureType
            IsSigned = (([string]$sig.Status -ne 'NotSigned') -and ([string]$sig.SignatureType -ne 'None'))
            SignerSubject = $(if ($cert) { [string]$cert.Subject } else { '' })
            SignerThumbprint = $(if ($cert) { ([string]$cert.Thumbprint).ToUpperInvariant() } else { '' })
        }
    } catch {
        return [pscustomobject]@{
            Status = 'Error'
            StatusMessage = $_.Exception.Message
            SignatureType = 'Unknown'
            IsSigned = $false
            SignerSubject = ''
            SignerThumbprint = ''
        }
    }
}

function Test-SignaturePolicy {
    param(
        $Signature,
        [bool]$Required = $false,
        [string]$ExpectedSubject = '',
        [string]$ExpectedThumbprint = ''
    )
    if (-not $Required) {
        return [pscustomobject]@{ Ok = $true; Reason = 'signature not required for this release (unsigned mode; integrity via SHA-256)' }
    }
    if ($null -eq $Signature -or -not $Signature.IsSigned) {
        return [pscustomobject]@{ Ok = $false; Reason = 'release signature is required but file is not signed' }
    }
    if ([string]$Signature.Status -ne 'Valid') {
        return [pscustomobject]@{ Ok = $false; Reason = ("release signature status is not Valid: " + [string]$Signature.Status) }
    }
    if ($ExpectedSubject) {
        if ([string]$Signature.SignerSubject -notlike ("*" + $ExpectedSubject + "*")) {
            return [pscustomobject]@{ Ok = $false; Reason = 'release signer subject does not match expected publisher' }
        }
    }
    if ($ExpectedThumbprint) {
        if ([string]$Signature.SignerThumbprint -ne $ExpectedThumbprint.ToUpperInvariant()) {
            return [pscustomobject]@{ Ok = $false; Reason = 'release signer thumbprint does not match expected publisher' }
        }
    }
    return [pscustomobject]@{ Ok = $true; Reason = 'signature Valid and publisher matches' }
}

function New-SecureTempDir {
    param([string]$Prefix = 'w11cat')
    $base = [System.IO.Path]::GetTempPath()
    $name = $Prefix + '-' + [Guid]::NewGuid().ToString('N')
    $dir = Join-Path $base $name
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    return $dir
}

function Write-InstallLog {
    param(
        [Parameter(Mandatory=$true)][string]$Dir,
        [Parameter(Mandatory=$true)][string]$Message
    )
    try {
        if (-not (Test-Path -LiteralPath $Dir)) { New-Item -ItemType Directory -Force -Path $Dir | Out-Null }
        $path = Join-Path $Dir 'install.log'
        $line = '[' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + '] ' + $Message + [Environment]::NewLine
        [System.IO.File]::AppendAllText($path, $line, (New-Object System.Text.UTF8Encoding($false)))
    } catch {}
}

function Resolve-DllExpectedHash {
    param(
        [Parameter(Mandatory=$true)][string]$DllPath,
        [string]$RepoRoot = ''
    )
    $candidates = @()
    $dllDir = Split-Path -Parent $DllPath
    if ($dllDir) { $candidates += (Join-Path $dllDir 'SHA256SUMS.txt') }
    if ($RepoRoot) {
        $candidates += (Join-Path $RepoRoot 'dist\SHA256SUMS.txt')
        $candidates += (Join-Path $RepoRoot 'SHA256SUMS.txt')
    }
    foreach ($c in $candidates) {
        if (Test-Path -LiteralPath $c -PathType Leaf) {
            $h = Get-ExpectedHashFromSums -SumsPath $c -FileName ([System.IO.Path]::GetFileName($DllPath))
            if ($h) { return $h }
        }
    }
    return $null
}

function Initialize-W11InjectorType {
    if ('W11CatInjector' -as [type]) { return }
    $src = @'
using System;
using System.IO;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Security.Cryptography;

public static class W11CatInjector {
    const uint PROCESS_CREATE_THREAD = 0x0002;
    const uint PROCESS_VM_OPERATION = 0x0008;
    const uint PROCESS_VM_WRITE = 0x0020;
    const uint INJECT_ACCESS = PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE;
    const uint MEM_COMMIT = 0x1000;
    const uint MEM_RESERVE = 0x2000;
    const uint MEM_RELEASE = 0x8000;
    const uint PAGE_READWRITE = 0x04;
    const uint WAIT_OBJECT_0 = 0;
    const uint WAIT_TIMEOUT = 258;
    const uint WAIT_FAILED = 0xFFFFFFFF;
    const uint TH32CS_SNAPMODULE = 0x00000008;
    const uint TH32CS_SNAPMODULE32 = 0x00000010;
    const int ERROR_BAD_LENGTH = 24;
    const uint PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
    const uint STILL_ACTIVE = 259;

    [StructLayout(LayoutKind.Sequential)]
    struct FILETIME {
        public uint dwLowDateTime;
        public uint dwHighDateTime;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct MODULEENTRY32W {
        public uint dwSize;
        public uint th32ModuleID;
        public uint th32ProcessID;
        public uint GlblcntUsage;
        public uint ProccntUsage;
        public IntPtr modBaseAddr;
        public uint modBaseSize;
        public IntPtr hModule;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string szModule;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string szExePath;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr VirtualAllocEx(IntPtr hp, IntPtr addr, UIntPtr size, uint type, uint protect);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool WriteProcessMemory(IntPtr hp, IntPtr addr, byte[] buf, UIntPtr size, out UIntPtr written);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr CreateRemoteThread(IntPtr hp, IntPtr attr, UIntPtr stack, IntPtr start, IntPtr param, uint flags, out uint tid);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetExitCodeThread(IntPtr h, out uint code);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool VirtualFreeEx(IntPtr hp, IntPtr addr, UIntPtr size, uint freeType);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr GetModuleHandleW(string name);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr GetProcAddress(IntPtr mod, string name);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr CreateToolhelp32Snapshot(uint flags, uint pid);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool Module32FirstW(IntPtr snap, ref MODULEENTRY32W me);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool Module32NextW(IntPtr snap, ref MODULEENTRY32W me);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetExitCodeProcess(IntPtr h, out uint code);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetProcessTimes(IntPtr h, out FILETIME creation, out FILETIME exit, out FILETIME kernel, out FILETIME user);

    class Pending {
        public IntPtr hp;
        public IntPtr th;
        public IntPtr mem;
        public uint pid;
        public ulong startKey;
    }
    static readonly List<Pending> pending = new List<Pending>();

    static ulong ProcStartKey(uint pid) {
        if (pid == 0) return 0;
        IntPtr h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid);
        if (h == IntPtr.Zero) return 0;
        try {
            FILETIME c, e, k, u;
            if (!GetProcessTimes(h, out c, out e, out k, out u)) return 0;
            return ((ulong)c.dwHighDateTime << 32) | c.dwLowDateTime;
        } finally { CloseHandle(h); }
    }

    // Returns false only when the original target process is provably gone
    // (exited or pid reused by another process). Query failures are treated as
    // "still alive" so remote memory is never freed without proof.
    static bool IsSameProcessAlive(uint pid, ulong startKey) {
        if (pid == 0) return false;
        IntPtr h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid);
        if (h == IntPtr.Zero) {
            int err = Marshal.GetLastWin32Error();
            if (err == 87) return false;
            return true;
        }
        try {
            uint code;
            if (GetExitCodeProcess(h, out code) && code != STILL_ACTIVE) return false;
            FILETIME c, e, k, u;
            if (startKey != 0 && GetProcessTimes(h, out c, out e, out k, out u)) {
                ulong key = ((ulong)c.dwHighDateTime << 32) | c.dwLowDateTime;
                if (key != startKey) return false;
            }
            return true;
        } finally { CloseHandle(h); }
    }

    // Parity with C++ watcher CleanupDeferred:
    //  - process gone: drop record + handles (remote memory died with process)
    //  - WAIT_OBJECT_0: thread provably finished -> free remote memory, close handles
    //  - WAIT_TIMEOUT / WAIT_FAILED / unexpected while process alive: retain record for retry
    public static string CleanupPending() {
        int cleaned = 0;
        int retained = 0;
        for (int i = 0; i < pending.Count; ) {
            Pending p = pending[i];
            uint w = WaitForSingleObject(p.th, 0);
            if (!IsSameProcessAlive(p.pid, p.startKey)) {
                CloseHandle(p.th);
                CloseHandle(p.hp);
                pending.RemoveAt(i);
                cleaned++;
            } else if (w == WAIT_OBJECT_0) {
                uint code;
                GetExitCodeThread(p.th, out code);
                VirtualFreeEx(p.hp, p.mem, UIntPtr.Zero, MEM_RELEASE);
                CloseHandle(p.th);
                CloseHandle(p.hp);
                pending.RemoveAt(i);
                cleaned++;
            } else {
                retained++;
                i++;
            }
        }
        return "pending=" + pending.Count + " cleaned=" + cleaned + " retained=" + retained;
    }

    public static int PendingCount() { return pending.Count; }

    static bool HasModulePath(uint pid, string fullPath) {
        IntPtr snap = IntPtr.Zero;
        for (int attempt = 0; attempt < 5; attempt++) {
            snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
            if (snap != IntPtr.Zero && snap.ToInt64() != -1) break;
            if (Marshal.GetLastWin32Error() != ERROR_BAD_LENGTH) return false;
            System.Threading.Thread.Sleep(10);
        }
        if (snap == IntPtr.Zero || snap.ToInt64() == -1) return false;
        bool found = false;
        try {
            MODULEENTRY32W me = new MODULEENTRY32W();
            me.dwSize = (uint)Marshal.SizeOf(typeof(MODULEENTRY32W));
            if (Module32FirstW(snap, ref me)) {
                do {
                    try {
                        string p = Path.GetFullPath(me.szExePath);
                        if (string.Equals(p, fullPath, StringComparison.OrdinalIgnoreCase)) { found = true; break; }
                    } catch {}
                } while (Module32NextW(snap, ref me));
            }
        } finally { CloseHandle(snap); }
        return found;
    }

    // Returns "OK 0x<code>" on success, or "ERR:<class> <detail>".
    public static string InjectVerified(uint pid, string dllPath, string expectedSha256) {
        string fullPath;
        try { fullPath = Path.GetFullPath(dllPath); }
        catch (Exception ex) { return "ERR:BadPath " + ex.Message; }
        if (!Path.IsPathRooted(fullPath)) return "ERR:BadPath path must be absolute";
        if (expectedSha256 == null || expectedSha256.Length != 64) return "ERR:BadExpectedHash invalid expected hash";

        FileStream fs = null;
        try {
            FileAttributes attr = File.GetAttributes(fullPath);
            if ((attr & FileAttributes.ReparsePoint) != 0) return "ERR:Integrity DLL is a reparse point/symlink";
            // FileShare.Read denies writers/deleters until we finish loading (reduces TOCTOU window).
            fs = new FileStream(fullPath, FileMode.Open, FileAccess.Read, FileShare.Read);
            if (fs.Length <= 0 || fs.Length > 32L * 1024L * 1024L) return "ERR:Integrity abnormal DLL size";
            byte[] actual;
            using (SHA256 sha = SHA256.Create()) { actual = sha.ComputeHash(fs); }
            string actualHex = BitConverter.ToString(actual).Replace("-", "").ToLowerInvariant();
            if (!string.Equals(actualHex, expectedSha256.ToLowerInvariant(), StringComparison.Ordinal)) {
                return "ERR:Integrity SHA-256 mismatch expected=" + expectedSha256.ToLowerInvariant() + " actual=" + actualHex;
            }

            IntPtr hp = OpenProcess(INJECT_ACCESS, false, pid);
            if (hp == IntPtr.Zero) {
                int err = Marshal.GetLastWin32Error();
                if (err == 5) return "ERR:AccessDenied OpenProcess err=5";
                if (err == 87) return "ERR:ProcessExited OpenProcess err=87";
                return "ERR:OpenProcess err=" + err;
            }
            IntPtr mem = IntPtr.Zero;
            IntPtr th = IntPtr.Zero;
            try {
                IntPtr k32 = GetModuleHandleW("kernel32.dll");
                IntPtr loadLib = GetProcAddress(k32, "LoadLibraryW");
                if (loadLib == IntPtr.Zero) return "ERR:GetProcAddress LoadLibraryW failed";
                byte[] bytes = Encoding.Unicode.GetBytes(fullPath + "\0");
                mem = VirtualAllocEx(hp, IntPtr.Zero, (UIntPtr)bytes.Length, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                if (mem == IntPtr.Zero) return "ERR:VirtualAllocEx err=" + Marshal.GetLastWin32Error();
                UIntPtr written;
                if (!WriteProcessMemory(hp, mem, bytes, (UIntPtr)bytes.Length, out written) || written.ToUInt64() != (ulong)bytes.Length) {
                    return "ERR:WriteProcessMemory err=" + Marshal.GetLastWin32Error() + " written=" + written.ToUInt64();
                }
                uint tid;
                th = CreateRemoteThread(hp, IntPtr.Zero, UIntPtr.Zero, loadLib, mem, 0, out tid);
                if (th == IntPtr.Zero) return "ERR:CreateRemoteThread err=" + Marshal.GetLastWin32Error();
                ulong startKey = ProcStartKey(pid);

                uint wr = WaitForSingleObject(th, 15000);
                uint waitErr = (wr == WAIT_FAILED) ? (uint)Marshal.GetLastWin32Error() : 0;
                if (wr == WAIT_OBJECT_0) {
                    uint code;
                    bool got = GetExitCodeThread(th, out code);
                    bool loaded = got && code != 0 && HasModulePath(pid, fullPath);
                    bool freed = VirtualFreeEx(hp, mem, UIntPtr.Zero, MEM_RELEASE);
                    mem = IntPtr.Zero;
                    CloseHandle(th); th = IntPtr.Zero;
                    CloseHandle(hp); hp = IntPtr.Zero;
                    if (!got) return "ERR:GetExitCodeThread failed";
                    if (code == 0) return "ERR:LoadLibrary LoadLibraryW returned 0";
                    if (!loaded) return "ERR:ModuleNotLoaded LoadLibraryW=0x" + code.ToString("X") + " but module not found in target";
                    return "OK 0x" + code.ToString("X") + (freed ? "" : " (warn: VirtualFreeEx failed)");
                }
                // WAIT_TIMEOUT / WAIT_FAILED / unexpected: cannot prove the remote thread
                // ended. Never free remote memory and never drop the cleanup record:
                // move ownership to the deferred cleanup list (with process-start key).
                Pending p = new Pending();
                p.hp = hp; p.th = th; p.mem = mem; p.pid = pid; p.startKey = startKey;
                pending.Add(p);
                hp = IntPtr.Zero; th = IntPtr.Zero; mem = IntPtr.Zero; // ownership moved to deferred cleanup
                if (wr == WAIT_TIMEOUT) {
                    return "ERR:WaitTimeout thread still running; remote memory retained for deferred cleanup";
                }
                return "ERR:WaitFailed wait=" + wr + " err=" + waitErr + "; remote memory retained for deferred cleanup";
            } finally {
                if (th != IntPtr.Zero) CloseHandle(th);
                if (mem != IntPtr.Zero && hp != IntPtr.Zero) VirtualFreeEx(hp, mem, UIntPtr.Zero, MEM_RELEASE);
                if (hp != IntPtr.Zero) CloseHandle(hp);
            }
        } catch (Exception ex) {
            return "ERR:Exception " + ex.GetType().Name + ": " + ex.Message;
        } finally {
            if (fs != null) fs.Dispose();
        }
    }
}
'@
    Add-Type -TypeDefinition $src -Language CSharp
}
