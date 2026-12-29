param(
    [Parameter(Mandatory=$true)][string]$OutName,
    [Parameter(Mandatory=$true)][string[]]$Sources,
    [string]$ExtraArgs = "",
    [switch]$Exe
)
$ErrorActionPreference = 'Stop'
$msvc = 'D:\VS2022BT\VC\Tools\MSVC\14.44.35207'
$sdkInc = 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.22621.0'
$sdkLib = 'C:\Program Files (x86)\Windows Kits\10\Lib\10.0.22621.0'
$env:INCLUDE = "$msvc\include;$sdkInc\ucrt;$sdkInc\shared;$sdkInc\um;$sdkInc\winrt;$sdkInc\cppwinrt"
$env:LIB = "$msvc\lib\x64;$sdkLib\ucrt\x64;$sdkLib\um\x64"
$env:PATH = "$msvc\bin\Hostx64\x64;$env:PATH"
$outDir = 'D:\Documents\Trae-CN\temp_20261226_02\build'
$outPath = Join-Path $outDir ($OutName + $(if ($Exe) { '.exe' } else { '.dll' }))
$clArgs = @('/nologo', '/std:c++20', '/EHsc', '/O2', '/DUNICODE', '/D_UNICODE', '/utf-8', '/W3', '/wd4100', '/wd4244', '/wd4267', '/wd4996', "/Fo$outDir\\", "/Fe$outPath")
if ($Exe) { $clArgs += '/MT' } else { $clArgs += @('/LD', '/MT') }
if ($ExtraArgs) { $clArgs += ($ExtraArgs -split '\s+') }
$clArgs += $Sources
$clArgs += @('/link', "/OUT:$outPath")
if ($ExtraArgs -match '/link\s+(.+)') { }
$fullLog = Join-Path $outDir ($OutName + '_build.log')
& cl.exe @clArgs 2>&1 | ForEach-Object { $_ } | Set-Content -Path $fullLog -Encoding UTF8
Get-Content -Path $fullLog -Encoding UTF8 | Select-Object -Last 25
if ($LASTEXITCODE -ne 0) { Write-Output "BUILD_FAILED exit=$LASTEXITCODE"; exit 1 }
Write-Output "BUILD_OK $outPath ($((Get-Item $outPath).Length) bytes)"
