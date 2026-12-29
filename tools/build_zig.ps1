param(
    [string]$OutName = 'w11cat',
    [switch]$RecompileMinHook,
    [string]$ZigPath = '',
    [string]$SdkVersion = ''
)
# 使用 zig(0.15.x) 构建 w11cat.dll，无需安装 Visual Studio。
# 目标三元组 x86_64-windows-gnu（zig 自带 mingw-w64 头 + libc++），cppwinrt 头来自 Windows SDK。
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot          # 仓库根目录
$build = Join-Path $root 'build'
$obj = Join-Path $build 'zobj'
$zlib = Join-Path $build 'zlib'
$mh = Join-Path $root 'third_party\minhook'
$inc = Join-Path $root 'src\w11cat\patches'       # __chrono/system_clock.h 等适配补丁
New-Item -ItemType Directory -Force -Path $build, $obj, $zlib | Out-Null

# ---- 定位 zig ----
if (-not $ZigPath) {
    $cmd = Get-Command zig -ErrorAction SilentlyContinue
    if ($cmd) { $ZigPath = $cmd.Source }
    elseif (Test-Path 'C:\zig\zig.exe') { $ZigPath = 'C:\zig\zig.exe' }
    else { throw 'zig not found: install zig 0.15.x and add it to PATH, or pass -ZigPath' }
}
Write-Output "zig: $ZigPath"

# ---- 定位 Windows SDK（需含 cppwinrt\winrt\base.h）----
$kits = 'C:\Program Files (x86)\Windows Kits\10'
if (-not $SdkVersion) {
    $SdkVersion = Get-ChildItem "$kits\Include" -Directory -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName 'cppwinrt\winrt\base.h') } |
        Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
}
if (-not $SdkVersion) { throw "Windows SDK with cppwinrt headers not found under $kits\Include" }
$sdkInc = "$kits\Include\$SdkVersion"
$sdkLib = "$kits\Lib\$SdkVersion\um\x64"
Write-Output "sdk: $SdkVersion"

$env:ZIG_GLOBAL_CACHE_DIR = Join-Path $build 'zig-cache'
$env:ZIG_LOCAL_CACHE_DIR = Join-Path $build 'zig-cache'

# ---- MinHook（C 源码）----
if ($RecompileMinHook -or -not (Test-Path (Join-Path $obj 'hook.obj'))) {
    foreach ($f in @('buffer.c', 'hook.c', 'trampoline.c', 'hde\hde32.c', 'hde\hde64.c')) {
        $name = [IO.Path]::GetFileNameWithoutExtension($f)
        & $ZigPath cc -target x86_64-windows-gnu -O2 -fms-extensions -DUNICODE -D_UNICODE `
            -I (Join-Path $mh 'include') -I (Join-Path $mh 'src') `
            -c (Join-Path $mh "src\$f") -o (Join-Path $obj "$name.obj")
        if ($LASTEXITCODE -ne 0) { throw "MinHook compile failed: $f" }
    }
}

# ---- zig 的 mingw 目标默认追加 -luuid；源码用 INITGUID 自带 GUID 定义，
#      因此只需一个空的 libuuid.a 占位即可完成链接 ----
$uuidLib = Join-Path $zlib 'libuuid.a'
if (-not (Test-Path $uuidLib)) {
    & $ZigPath ar rcs $uuidLib
    if ($LASTEXITCODE -ne 0) { throw 'failed to create placeholder libuuid.a' }
}

$out = Join-Path $build "$OutName.dll"
$log = Join-Path $build "${OutName}_zig_build.log"
$args = @(
    'c++', '-target', 'x86_64-windows-gnu', '-std=c++20', '-O2', '-shared',
    '-DUNICODE', '-D_UNICODE', '-fms-extensions',
    '-Wno-nonportable-include-path', '-Wno-ignored-attributes', '-Wno-unknown-attributes',
    '-Wno-unused-parameter', '-Wno-unused-variable', '-Wno-sign-compare', '-Wno-missing-field-initializers',
    '-I', $inc, '-I', (Join-Path $mh 'include'), '-I', (Join-Path $sdkInc 'cppwinrt'),
    '-L', $zlib,
    (Join-Path $root 'src\w11cat\w11cat.cpp'),
    (Join-Path $obj 'buffer.obj'), (Join-Path $obj 'hde32.obj'), (Join-Path $obj 'hde64.obj'),
    (Join-Path $obj 'hook.obj'), (Join-Path $obj 'trampoline.obj'),
    (Join-Path $sdkLib 'windowsapp.lib'), (Join-Path $sdkLib 'user32.lib'),
    (Join-Path $sdkLib 'windowscodecs.lib'), (Join-Path $sdkLib 'ole32.lib'), (Join-Path $sdkLib 'shell32.lib'),
    '-o', $out
)
& $ZigPath @args *> $log
$code = $LASTEXITCODE
Get-Content $log -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 20
if ($code -ne 0 -or -not (Test-Path $out)) { throw "zig build failed (exit=$code), see $log" }
Write-Output ("ZIG_BUILD_OK {0} ({1} bytes)" -f $out, (Get-Item $out).Length)

# ---- 无窗口 watcher（GUI 子系统，登录自启不弹任何窗口）----
$watchSrc = Join-Path $root 'src\w11cat\watch\w11cat_watch.cpp'
if (Test-Path $watchSrc) {
    $watchOut = Join-Path $build 'w11cat-watch.exe'
    $watchLog = Join-Path $build 'watch_build.log'
    & $ZigPath c++ -target x86_64-windows-gnu -std=c++20 -O2 -municode -DUNICODE -D_UNICODE `
        $watchSrc -o $watchOut '-Wl,--subsystem,windows' -lshell32 -luser32 *> $watchLog
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $watchOut)) {
        Get-Content $watchLog -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 20
        throw "watch build failed, see $watchLog"
    }
    Write-Output ("WATCH_BUILD_OK {0} ({1} bytes)" -f $watchOut, (Get-Item $watchOut).Length)
}
