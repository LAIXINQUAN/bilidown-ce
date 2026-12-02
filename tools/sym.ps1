#Requires -Version 5.1
<#
.SYNOPSIS
    Translate a bilidown-native crash report (crashes\crash-*.txt) into source locations.

.DESCRIPTION
    crash.cpp writes every stack frame as "module+offset" (e.g. bilidown.exe+0x565e7).
    This script feeds those offsets to llvm-symbolizer to recover "file:line:column".
    That only works when the binary was built with -g (build.bat already passes it).

    Note the offset arithmetic: llvm-symbolizer expects an address relative to the
    image's PREFERRED base (0x140000000 for a default PE32+), while the report holds
    the RUNTIME address. So we read the preferred ImageBase out of the PE header and
    synthesize  ImageBase + RVA  for each frame.

.PARAMETER Report
    Path of the crash report. Defaults to the newest crashes\crash-*.txt.

.PARAMETER Exe
    The exact bilidown.exe that produced the report. Defaults to build\out\bilidown.exe,
    then to the "program path" recorded inside the report.

.EXAMPLE
    .\sym.ps1
    .\sym.ps1 -Report "$env:APPDATA\bilidown-native\crashes\crash-20261202-124606-11620.txt"
#>
[CmdletBinding()]
param(
    [string]$Report,
    [string]$Exe
)

$ErrorActionPreference = 'Stop'

$bin = 'E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin'
$symExe = Join-Path $bin 'llvm-symbolizer.exe'
if (-not (Test-Path $symExe)) { throw "llvm-symbolizer not found: $symExe" }

if (-not $Report) {
    $dir = Join-Path $env:APPDATA 'bilidown-native\crashes'
    $latest = Get-ChildItem $dir -Filter 'crash-*.txt' -ErrorAction SilentlyContinue |
              Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $latest) { throw "no crash-*.txt under $dir" }
    $Report = $latest.FullName
}
$Report = (Resolve-Path $Report).Path
$text = Get-Content $Report -Encoding UTF8

$crashedExe = $null
$l = $text | Where-Object { $_ -match '程序路径:\s*(.+?)\s*$' } | Select-Object -First 1
if ($l -and $l -match '程序路径:\s*(.+?)\s*$') { $crashedExe = $Matches[1] }

if (-not $Exe) {
    foreach ($cand in @((Join-Path $PSScriptRoot '..\build\out\bilidown.exe'), $crashedExe)) {
        if ($cand -and (Test-Path $cand)) { $Exe = (Resolve-Path $cand).Path; break }
    }
}
if (-not $Exe) { throw 'cannot locate the exe, pass -Exe' }
$Exe = (Resolve-Path $Exe).Path

# Preferred ImageBase straight out of the PE optional header.
$bytes = [IO.File]::ReadAllBytes($Exe)
$peOff = [BitConverter]::ToUInt32($bytes, 0x3C)
$magic = [BitConverter]::ToUInt16($bytes, $peOff + 24)
$optOff = $peOff + 24
$imgBase = if ($magic -eq 0x20B) { [BitConverter]::ToUInt64($bytes, $optOff + 24) }
           else                { [uint64][BitConverter]::ToUInt32($bytes, $optOff + 28) }

Write-Host ""
Write-Host "report : $Report" -ForegroundColor Cyan
Write-Host "exe    : $Exe" -ForegroundColor Cyan
Write-Host ("base   : 0x{0:x}   ({1:N0} B)" -f $imgBase, $bytes.Length) -ForegroundColor Cyan
Write-Host ""

$exeName = [IO.Path]::GetFileName($Exe).ToLowerInvariant()

Write-Host "stack (innermost first):" -ForegroundColor Yellow
$found = 0
foreach ($line in $text) {
    $m = [regex]::Match($line, '^\s*#\d+\s+0x([0-9a-fA-F]+)\s+(\S+?)\+0x([0-9a-fA-F]+)\s*$')
    if (-not $m.Success) { continue }
    $mod = $m.Groups[2].Value
    $off = [Convert]::ToUInt64($m.Groups[3].Value, 16)

    if ($mod.ToLowerInvariant() -ne $exeName) {
        Write-Host ("  {0}+0x{1:x}   (system dll, outside this project)" -f $mod, $off) -ForegroundColor DarkGray
        continue
    }

    $found++
    $va = $imgBase + $off
    $out = & $symExe --obj=$Exe --functions --inlining --demangle ('0x{0:x}' -f $va) 2>&1
    $fn  = @($out)[0]
    $loc = @($out)[1]
    Write-Host ("  {0}+0x{1:x}  ->  0x{2:x}" -f $mod, $off, $va) -ForegroundColor Gray
    if ($fn)  { $s = if ($fn.Length -gt 78) { $fn.Substring(0,75) + '...' } else { $fn }
                Write-Host ("      {0}" -f $s) -ForegroundColor White }
    if ($loc) { Write-Host ("      {0}" -f $loc) -ForegroundColor Green }
}

$addrLine = $text | Where-Object { $_ -match '出错地址:\s*0x([0-9a-fA-F]+)' } | Select-Object -First 1
if ($addrLine -and $addrLine -match '出错地址:\s*0x([0-9a-fA-F]+)') {
    $runtimeVa = [Convert]::ToUInt64($Matches[1], 16)
    # Map the runtime fault address back through the module base recorded in the report.
    $baseOfExe = $null
    foreach ($line in $text) {
        $mm = [regex]::Match($line, '^\s*0x([0-9a-fA-F]+)\s+(\S+)\s*$')
        if ($mm.Success -and $mm.Groups[2].Value.ToLowerInvariant() -eq $exeName) {
            $baseOfExe = [Convert]::ToUInt64($mm.Groups[1].Value, 16)
        }
    }
    Write-Host ""
    Write-Host "fault address:" -ForegroundColor Yellow
    if ($baseOfExe) {
        $rva = $runtimeVa - $baseOfExe
        $va2 = $imgBase + $rva
        Write-Host ("  0x{0:x}  (rva 0x{1:x})" -f $runtimeVa, $rva) -ForegroundColor Gray
        & $symExe --obj=$Exe --functions --inlining --demangle ('0x{0:x}' -f $va2) 2>&1 |
            Select-Object -First 2 | ForEach-Object {
                if ($_ -match ':\d+:\d+$') { Write-Host ("      {0}" -f $_) -ForegroundColor Green }
                else { Write-Host ("      {0}" -f $_) -ForegroundColor White }
            }
    } else {
        Write-Host "  module base not found in the report, cannot map this address" -ForegroundColor DarkYellow
    }
}
if ($found -eq 0) { Write-Host "no frame matched the requested exe; wrong -Exe?" -ForegroundColor DarkYellow }
Write-Host ""