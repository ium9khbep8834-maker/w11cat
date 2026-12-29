param(
    [string]$RepoRoot = ''
)
# Offline release verification: checks release.json, dist/SHA256SUMS.txt, artifact
# hashes, signature policy, and (if present) the deterministic release archive.
# Exits 0 only if all checks pass and release metadata is internally consistent.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'security-common.ps1')

if (-not $RepoRoot) { $RepoRoot = Split-Path -Parent $PSScriptRoot }
$releaseJson = Join-Path $RepoRoot 'release\release.json'
$dist = Join-Path $RepoRoot 'dist'
$sums = Join-Path $dist 'SHA256SUMS.txt'
$dll = Join-Path $dist 'w11cat.dll'
$watch = Join-Path $dist 'w11cat-watch.exe'
foreach ($p in @($releaseJson, $sums, $dll, $watch)) {
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { Write-Output ("VERIFY_FAIL missing " + $p); exit 1 }
}
$fail = 0
function Check([bool]$cond, [string]$name) {
    if ($cond) { Write-Output ("[OK]   " + $name) } else { Write-Output ("[FAIL] " + $name); $script:fail++ }
}
$meta = [System.IO.File]::ReadAllText($releaseJson, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
$dllSha = Get-FileSha256Hex -Path $dll
$watchSha = Get-FileSha256Hex -Path $watch
$sumDll = Get-ExpectedHashFromSums -SumsPath $sums -FileName 'w11cat.dll'
$sumWatch = Get-ExpectedHashFromSums -SumsPath $sums -FileName 'w11cat-watch.exe'
Check ([string]$meta.product -eq 'w11cat') 'release.json product=w11cat'
Check ($dllSha -eq $sumDll) 'dist/w11cat.dll matches dist/SHA256SUMS.txt'
Check ($watchSha -eq $sumWatch) 'dist/w11cat-watch.exe matches dist/SHA256SUMS.txt'
Check ($dllSha -eq [string]$meta.artifacts.'w11cat.dll'.sha256) 'release.json DLL hash matches dist artifact'
Check ($watchSha -eq [string]$meta.artifacts.'w11cat-watch.exe'.sha256) 'release.json watcher hash matches dist artifact'
$hashHeader = Join-Path $RepoRoot 'src\w11cat\watch\expected_dll_hash.h'
if (Test-Path -LiteralPath $hashHeader -PathType Leaf) {
    $hdr = [System.IO.File]::ReadAllText($hashHeader, [System.Text.Encoding]::UTF8)
    Check ($hdr -match [regex]::Escape($dllSha)) 'watcher embedded expected DLL hash matches dist artifact'
}
$sigDll = Get-AuthenticodeInfo -Path $dll
$sigWatch = Get-AuthenticodeInfo -Path $watch
$policy = $meta.signature
$sigCheck = Test-SignaturePolicy -Signature $sigDll -Required ([bool]$policy.required) -ExpectedSubject ([string]$policy.publisherSubject) -ExpectedThumbprint ([string]$policy.publisherThumbprint)
Check ($sigCheck.Ok) ("signature policy: " + $sigCheck.Reason)
if ($sigDll.IsSigned) { Write-Output ("       signer=" + $sigDll.SignerSubject + " status=" + $sigDll.Status) }
else { Write-Output "       signature status: NotSigned (unsigned release; SHA-256 integrity active)" }
$zip = Join-Path $RepoRoot ("build\release\w11cat-" + [string]$meta.version + ".zip")
if (Test-Path -LiteralPath $zip -PathType Leaf) {
    $zipSha = Get-FileSha256Hex -Path $zip
    Write-Output ("       archive SHA-256: " + $zipSha)
    Write-Output ("       archive size:    " + (Get-Item $zip).Length)
}
if ($fail -ne 0) { Write-Output ("VERIFY_FAIL count=" + $fail); exit 1 }
Write-Output 'VERIFY_OK'
exit 0
