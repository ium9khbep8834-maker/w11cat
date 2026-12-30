# End-to-end tests of the README one-liner bootstrap logic against a local mock
# release (file:// URL): valid release, tampered ZIP, ZIP traversal, missing installer.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
. (Join-Path (Split-Path -Parent $PSScriptRoot) 'tools\security-common.ps1')

$root = Split-Path -Parent $PSScriptRoot
$readme = [IO.File]::ReadAllText((Join-Path $root 'README.md'), [Text.Encoding]::UTF8)
$cmdLine = (($readme -split "\r?\n") | Where-Object { $_ -like 'powershell -NoProfile -ExecutionPolicy Bypass -Command "*' } | Select-Object -First 1)
if (-not $cmdLine) { throw 'README one-liner not found' }
$cmdLine = $cmdLine.TrimEnd()
if (-not $cmdLine.EndsWith('"')) { throw 'README one-liner does not end with a closing quote' }
$scriptText = $cmdLine.Substring($cmdLine.IndexOf('"') + 1)
$scriptText = $scriptText.Substring(0, $scriptText.Length - 1)
if (-not $scriptText.Contains("https://github.com/ium9khbep8834-maker/w11cat/releases/download/v")) { throw 'README one-liner base URL format changed; update test_bootstrap.ps1' }
if ($scriptText -notmatch '\$ver=''([0-9]+\.[0-9]+\.[0-9]+)''') { throw 'README one-liner version literal ($ver=...) not found' }
$readmeVer = $Matches[1]
$zipName = 'w11cat-' + $readmeVer + '.zip'
$pkgRoot = 'w11cat-' + $readmeVer

$script:pass = 0; $script:fail = 0
function Check([bool]$cond, [string]$name) {
    if ($cond) { $script:pass++; Write-Output ("PASS: " + $name) } else { $script:fail++; Write-Output ("FAIL: " + $name) }
}
function New-MockZip([string]$path, [hashtable]$entries) {
    $fs = [IO.File]::Open($path, [IO.FileMode]::CreateNew)
    try {
        $zip = New-Object IO.Compression.ZipArchive($fs, [IO.Compression.ZipArchiveMode]::Create)
        try {
            foreach ($k in ($entries.Keys | Sort-Object)) {
                $e = $zip.CreateEntry($k)
                $w = New-Object IO.StreamWriter($e.Open())
                $w.Write([string]$entries[$k])
                $w.Dispose()
            }
        } finally { $zip.Dispose() }
    } finally { $fs.Dispose() }
}
function Set-MockRelease([string]$mockRoot, [string]$zipName, [string]$zipPath, [string]$sumsContent) {
    $verDir = Join-Path $mockRoot ('v' + $readmeVer)
    New-Item -ItemType Directory -Force -Path $verDir | Out-Null
    Copy-Item -LiteralPath $zipPath -Destination (Join-Path $verDir $zipName) -Force
    [IO.File]::WriteAllText((Join-Path $verDir 'SHA256SUMS.txt'), $sumsContent, (New-Object Text.UTF8Encoding($false)))
}
function Run-Bootstrap([string]$mockRoot, [string]$scriptFile) {
    $baseFile = 'file:///' + ($mockRoot -replace '\\', '/').TrimEnd('/') + '/v'
    $s = $scriptText.Replace("https://github.com/ium9khbep8834-maker/w11cat/releases/download/v", $baseFile)
    # Force the child console output encoding to UTF-8 so Chinese status lines survive redirection.
    [IO.File]::WriteAllText($scriptFile, ("[Console]::OutputEncoding = [System.Text.Encoding]::UTF8`r`n" + $s), (New-Object Text.UTF8Encoding($true)))
    $outFile = Join-Path (Split-Path $scriptFile) 'out.txt'
    $p = Start-Process -FilePath 'powershell.exe' -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $scriptFile) -Wait -PassThru -NoNewWindow -RedirectStandardOutput $outFile -RedirectStandardError ($outFile + '.err')
    $out = ''
    if (Test-Path -LiteralPath $outFile) { $out = [IO.File]::ReadAllText($outFile, [Text.Encoding]::UTF8) }
    if (Test-Path -LiteralPath ($outFile + '.err')) { $out += [IO.File]::ReadAllText(($outFile + '.err'), [Text.Encoding]::UTF8) }
    return [pscustomobject]@{ ExitCode = $p.ExitCode; Output = $out }
}

$tmp = New-SecureTempDir -Prefix 'w11cat_boottest'
try {
    $runDir = Join-Path $tmp 'run'
    New-Item -ItemType Directory -Force -Path $runDir | Out-Null

    # 1) valid mock release
    $mock1 = Join-Path $tmp 'mock1'
    $marker1 = Join-Path $tmp 'marker1.txt'
    $zip1 = Join-Path $tmp 'good.zip'
    $mockInstaller = "Set-Content -LiteralPath '" + $marker1 + "' -Value 'ran' -Encoding ASCII`n"
    New-MockZip -path $zip1 -entries @{ ($pkgRoot + '/tools/install.ps1') = $mockInstaller }
    $z1 = Get-FileSha256Hex -Path $zip1
    Set-MockRelease -mockRoot $mock1 -zipName $zipName -zipPath $zip1 -sumsContent ($z1 + ' *' + $zipName + "`n")
    $r1 = Run-Bootstrap -mockRoot $mock1 -scriptFile (Join-Path $runDir 'b1.ps1')
    Check ($r1.ExitCode -eq 0 -and (Test-Path -LiteralPath $marker1)) 'valid mock release passes SHA-256 + ZIP checks and runs fixed installer path'
    Check ($r1.Output -match 'SHA-256 校验通过') 'valid release prints SHA-256 verification result'

    # 2) tampered ZIP (one byte flipped) must fail before extraction/install
    $mock2 = Join-Path $tmp 'mock2'
    $marker2 = Join-Path $tmp 'marker2.txt'
    $zip2 = Join-Path $tmp 'tampered.zip'
    New-MockZip -path $zip2 -entries @{ ($pkgRoot + '/tools/install.ps1') = ("Set-Content -LiteralPath '" + $marker2 + "' -Value 'ran'`n") }
    $z2 = Get-FileSha256Hex -Path $zip2
    $bytes = [IO.File]::ReadAllBytes($zip2)
    $bytes[$bytes.Length - 1] = $bytes[$bytes.Length - 1] -bxor 0xFF
    [IO.File]::WriteAllBytes($zip2, $bytes)
    Set-MockRelease -mockRoot $mock2 -zipName $zipName -zipPath $zip2 -sumsContent ($z2 + ' *' + $zipName + "`n")
    $r2 = Run-Bootstrap -mockRoot $mock2 -scriptFile (Join-Path $runDir 'b2.ps1')
    Check ($r2.ExitCode -ne 0 -and -not (Test-Path -LiteralPath $marker2)) 'tampered ZIP rejected, installer not executed'
    Check ($r2.Output -match 'SHA-256 校验失败') 'tampered ZIP reports SHA-256 mismatch'

    # 3) ZIP traversal entry with matching hash must be rejected before extraction
    $mock3 = Join-Path $tmp 'mock3'
    $marker3 = Join-Path $tmp 'marker3.txt'
    $zip3 = Join-Path $tmp 'traversal.zip'
    New-MockZip -path $zip3 -entries @{ ($pkgRoot + '/../evil.txt') = 'x'; ($pkgRoot + '/tools/install.ps1') = ("Set-Content -LiteralPath '" + $marker3 + "' -Value 'ran'`n") }
    $z3 = Get-FileSha256Hex -Path $zip3
    Set-MockRelease -mockRoot $mock3 -zipName $zipName -zipPath $zip3 -sumsContent ($z3 + ' *' + $zipName + "`n")
    $r3 = Run-Bootstrap -mockRoot $mock3 -scriptFile (Join-Path $runDir 'b3.ps1')
    Check ($r3.ExitCode -ne 0 -and -not (Test-Path -LiteralPath $marker3)) 'ZIP traversal entry rejected, installer not executed'

    # 4) ZIP missing fixed install.ps1 path must fail
    $mock4 = Join-Path $tmp 'mock4'
    $zip4 = Join-Path $tmp 'missing_installer.zip'
    New-MockZip -path $zip4 -entries @{ ($pkgRoot + '/README.md') = 'no installer here' }
    $z4 = Get-FileSha256Hex -Path $zip4
    Set-MockRelease -mockRoot $mock4 -zipName $zipName -zipPath $zip4 -sumsContent ($z4 + ' *' + $zipName + "`n")
    $r4 = Run-Bootstrap -mockRoot $mock4 -scriptFile (Join-Path $runDir 'b4.ps1')
    Check ($r4.ExitCode -ne 0) 'ZIP without fixed tools/install.ps1 rejected'

    Write-Output ("BOOTSTRAP_TESTS pass=" + $script:pass + " fail=" + $script:fail)
} finally {
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
}
if ($script:fail -ne 0) { exit 1 }
exit 0
