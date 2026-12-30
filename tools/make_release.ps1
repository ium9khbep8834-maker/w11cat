param(
    [string]$Version = '1.0.1',
    [switch]$UpdateMetadata,
    [string]$SourceCommit = '',
    [switch]$RequireSignature,
    [string]$ExpectedPublisherSubject = '',
    [string]$ExpectedPublisherThumbprint = ''
)
# Builds release metadata (release/release.json) and deterministic release archive
# (build/release/w11cat-<ver>.zip + build/release/SHA256SUMS.txt).
# Run -UpdateMetadata BEFORE the metadata commit; then run again (without it) after
# all files are committed to produce the final archive containing release.json.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'security-common.ps1')

$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root 'dist'
$releaseDir = Join-Path $root 'release'
$outDir = Join-Path $root 'build\release'
New-Item -ItemType Directory -Force -Path $releaseDir, $outDir | Out-Null

$dll = Join-Path $dist 'w11cat.dll'
$watch = Join-Path $dist 'w11cat-watch.exe'
$sumsPath = Join-Path $dist 'SHA256SUMS.txt'
foreach ($p in @($dll, $watch, $sumsPath)) {
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw "Missing build artifact: $p" }
}
$dllSha = Get-FileSha256Hex -Path $dll
$watchSha = Get-FileSha256Hex -Path $watch
$expDll = Get-ExpectedHashFromSums -SumsPath $sumsPath -FileName 'w11cat.dll'
$expWatch = Get-ExpectedHashFromSums -SumsPath $sumsPath -FileName 'w11cat-watch.exe'
if ($dllSha -ne $expDll) { throw "dist/w11cat.dll does not match dist/SHA256SUMS.txt" }
if ($watchSha -ne $expWatch) { throw "dist/w11cat-watch.exe does not match dist/SHA256SUMS.txt" }

$releaseJsonPath = Join-Path $releaseDir 'release.json'

if ($UpdateMetadata) {
    if (-not $SourceCommit) {
        $git = Get-Command git -ErrorAction SilentlyContinue
        if ($git) {
            $SourceCommit = (& git -C $root rev-parse HEAD 2>$null | Select-Object -First 1)
        }
    }
    if (-not $SourceCommit) { $SourceCommit = 'working-tree' }
    $zigVersion = ''
    try {
        $zig = if (Get-Command zig -ErrorAction SilentlyContinue) { (Get-Command zig).Source } elseif (Test-Path 'C:\zig\zig.exe') { 'C:\zig\zig.exe' } else { '' }
        if ($zig) { $zigVersion = (& $zig version 2>$null | Select-Object -First 1) }
    } catch {}
    # Vendored MinHook snapshot digest (dependency version record).
    $mhFiles = Get-ChildItem -LiteralPath (Join-Path $root 'third_party\minhook') -Recurse -File | Sort-Object FullName
    $mhSha = [System.Security.Cryptography.SHA256]::Create()
    $mhParts = @()
    foreach ($mf in $mhFiles) {
        $rel = $mf.FullName.Substring($root.Length + 1).Replace('\', '/')
        $mhParts += ($rel + '=' + (Get-FileSha256Hex -Path $mf.FullName))
    }
    $mhDigest = ([System.BitConverter]::ToString($mhSha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes(($mhParts -join "`n")))) -replace '-', '').ToLowerInvariant()
    $sigDll = Get-AuthenticodeInfo -Path $dll
    $sigWatch = Get-AuthenticodeInfo -Path $watch
    $bothSigned = ($sigDll.IsSigned -and $sigWatch.IsSigned)
    if ($RequireSignature -and (-not $bothSigned -or $sigDll.Status -ne 'Valid' -or $sigWatch.Status -ne 'Valid')) {
        throw 'RequireSignature specified but dist binaries are not validly signed'
    }
    $meta = [ordered]@{
        product = 'w11cat'
        version = $Version
        releaseTag = ('v' + $Version)
        sourceCommit = $SourceCommit
        builtAtUtc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        toolchain = [ordered]@{
            zig = $zigVersion
            windowsSdk = '10.0.22621.0'
            cppwinrt = 'Windows SDK 10.0.22621.0'
            minhook = [ordered]@{
                version = 'vendored snapshot'
                filesDigestSha256 = $mhDigest
            }
        }
        buildArgs = '-target x86_64-windows-gnu -std=c++20 -O2 -shared -DUNICODE -D_UNICODE (see tools/build_zig.ps1)'
        artifacts = [ordered]@{
            'w11cat.dll' = [ordered]@{ sha256 = $dllSha; size = (Get-Item $dll).Length }
            'w11cat-watch.exe' = [ordered]@{ sha256 = $watchSha; size = (Get-Item $watch).Length }
        }
        signature = [ordered]@{
            signed = [bool]$bothSigned
            required = [bool]$RequireSignature
            status = $(if ($bothSigned) { [string]$sigDll.Status } else { 'NotSigned' })
            publisherSubject = $ExpectedPublisherSubject
            publisherThumbprint = $ExpectedPublisherThumbprint.ToUpperInvariant()
            note = $(if ($bothSigned) { 'Authenticode signed' } else { 'Unsigned release: no trusted code-signing certificate configured; integrity enforced by SHA-256 release metadata and embedded watcher hash' })
        }
        requiresDllSha256 = $dllSha
    }
    $json = $meta | ConvertTo-Json -Depth 6
    [System.IO.File]::WriteAllText($releaseJsonPath, $json + "`n", (New-Object System.Text.UTF8Encoding($false)))
    Write-Output ("RELEASE_METADATA_WRITTEN " + $releaseJsonPath + " sourceCommit=" + $SourceCommit)
}

if (-not (Test-Path -LiteralPath $releaseJsonPath -PathType Leaf)) { throw 'release/release.json missing; run with -UpdateMetadata first' }
$metaRead = [System.IO.File]::ReadAllText($releaseJsonPath, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
if ([string]$metaRead.version -ne $Version) { throw "release.json version mismatch: $($metaRead.version) != $Version" }
if ([string]$metaRead.artifacts.'w11cat.dll'.sha256 -ne $dllSha) { throw 'release.json DLL hash does not match dist/w11cat.dll (rebuild metadata first)' }
if ([string]$metaRead.artifacts.'w11cat-watch.exe'.sha256 -ne $watchSha) { throw 'release.json watcher hash does not match dist/w11cat-watch.exe (rebuild metadata first)' }

# ---- deterministic release zip ----
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$stageRootName = "w11cat-$Version"
$zipPath = Join-Path $outDir ("$stageRootName.zip")
if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }

$tracked = @()
$git = Get-Command git -ErrorAction SilentlyContinue
if ($git) {
    $tracked = @(& git -C $root ls-files 2>$null)
}
if ($tracked.Count -eq 0) { throw 'No tracked files (git ls-files returned empty)' }
$fileList = New-Object System.Collections.Generic.List[string]
foreach ($rel in ($tracked | Sort-Object)) {
    if ($rel -notmatch '^(README\.md|SECURITY\.md|LICENSE|dist/|docs/|release/|src/|tests/|third_party/|tools/|ci/|\.github/|\.gitignore$|\.gitattributes$)') { continue }
    $full = Join-Path $root ($rel -replace '/', '\')
    if (Test-Path -LiteralPath $full -PathType Leaf) { [void]$fileList.Add($rel) }
}
foreach ($must in @('release/release.json', 'dist/SHA256SUMS.txt')) {
    if (-not $fileList.Contains($must)) { [void]$fileList.Add($must) }
}
$sorted = @($fileList | Sort-Object)

$fixedTime = [DateTimeOffset]::new(2026, 1, 1, 0, 0, 0, [TimeSpan]::Zero)
$fs = [System.IO.File]::Open($zipPath, [System.IO.FileMode]::CreateNew)
try {
    $zip = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($rel in $sorted) {
            $full = Join-Path $root ($rel -replace '/', '\')
            if (-not (Test-Path -LiteralPath $full -PathType Leaf)) { continue }
            $entryName = "$stageRootName/$rel"
            $entry = $zip.CreateEntry($entryName, [System.IO.Compression.CompressionLevel]::Optimal)
            $entry.LastWriteTime = $fixedTime
            $outStream = $entry.Open()
            try {
                $inStream = [System.IO.File]::OpenRead($full)
                try { $inStream.CopyTo($outStream) } finally { $inStream.Dispose() }
            } finally { $outStream.Dispose() }
        }
    } finally { $zip.Dispose() }
} finally { $fs.Dispose() }

$zipSha = Get-FileSha256Hex -Path $zipPath
$sumsOut = @(
    ("{0} *{1}.zip" -f $zipSha, $stageRootName),
    ("{0} *dist/w11cat.dll" -f $dllSha),
    ("{0} *dist/w11cat-watch.exe" -f $watchSha)
) -join "`n"
[System.IO.File]::WriteAllText((Join-Path $outDir 'SHA256SUMS.txt'), $sumsOut + "`n", (New-Object System.Text.UTF8Encoding($false)))
Write-Output ("RELEASE_ZIP " + $zipPath)
Write-Output ("RELEASE_ZIP_SHA256 " + $zipSha)
Write-Output ("RELEASE_ZIP_SIZE " + (Get-Item $zipPath).Length)
Write-Output ("RELEASE_ASSET_SUMS " + (Join-Path $outDir 'SHA256SUMS.txt'))
