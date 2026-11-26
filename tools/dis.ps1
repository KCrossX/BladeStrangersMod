# Disassembles analysis\game.exe.unpacked.exe at an RVA with dumpbin and
# annotates call/jmp targets that are known virtual functions (vfuncs.tsv)
# or names from analysis\names.tsv (rva<TAB>name, optional, hand-maintained).
# Usage: tools\dis.ps1 0x2B3C30 [-Len 0x200]
param(
    [Parameter(Mandatory)] [string] $Rva,
    [string] $Len = '0x100',
    [string] $Exe = (Join-Path $PSScriptRoot '..\analysis\game.exe.unpacked.exe')
)
$ErrorActionPreference = 'Stop'
$base = 0x400000
$start = $base + [Convert]::ToUInt32($Rva, 16)
$end = $start + [Convert]::ToUInt32($Len, 16)

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -property installationPath
$dumpbin = Get-ChildItem "$vs\VC\Tools\MSVC\*\bin\Hostx64\x86\dumpbin.exe" | Select-Object -First 1 -ExpandProperty FullName

$names = @{}
$an = Join-Path $PSScriptRoot '..\analysis'
if (Test-Path "$an\vfuncs.tsv") {
    foreach ($r in Import-Csv "$an\vfuncs.tsv" -Delimiter "`t") {
        $va = [Convert]::ToUInt32($r.func_va.Substring(2), 16)
        $label = "$($r.class)::v$($r.index)"
        if ($names.ContainsKey($va)) { if (($names[$va] -split ' ').Count -lt 3) { $names[$va] += " $label" } }
        else { $names[$va] = $label }
    }
}
if (Test-Path "$an\names.tsv") {
    foreach ($l in Get-Content "$an\names.tsv") {
        if ($l -match '^\s*(0x[0-9A-Fa-f]+)\s+(.+)$') { $names[[uint32]($base + [Convert]::ToUInt32($matches[1].Substring(2), 16))] = $matches[2] }
    }
}

$range = '/range:0x{0:X},0x{1:X}' -f $start, $end
& $dumpbin /nologo /disasm $range $Exe | ForEach-Object {
    if ($_ -match '^\s+([0-9A-F]{8}):\s+(.*)$') {
        $addr = [Convert]::ToUInt32($matches[1], 16)
        $line = '{0:X6}: {1}' -f ($addr - $base), $matches[2]
        if ($matches[2] -match '(call|jmp)\s+([0-9A-F]{8})\s*$') {
            $t = [Convert]::ToUInt32($matches[2], 16)
            $line += '    ; -> {0:X6}' -f ($t - $base)
            if ($names.ContainsKey($t)) { $line += " $($names[$t])" }
        }
        $line
    }
}
