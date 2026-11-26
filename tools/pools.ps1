# Finds the game's fixed-size object pools in the running game.exe (.data scan)
# and reports, per pool: element size/count, chunks, and which RTTI classes the
# live elements are (first dword = vtable).
# Pool descriptor layout (from the grow function at 0x29CE30):
#   +0x00 CRITICAL_SECTION   +0x1C heap index   +0x20 chunk list head
#   +0x24 alignment          +0x28 element size  +0x2C elements per chunk
#   +0x30 total elements     +0x38 extra         +0x3C element free-list head
param([string] $Process = 'game')
$ErrorActionPreference = 'Stop'
$root = Join-Path $PSScriptRoot '..'

Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class PM {
  [DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(uint a, bool i, uint p);
  [DllImport("kernel32.dll")] public static extern bool ReadProcessMemory(IntPtr p, IntPtr a, byte[] b, int n, out IntPtr r);
  public static byte[] Read(IntPtr p, uint a, int n) { var b = new byte[n]; IntPtr r; return ReadProcessMemory(p, (IntPtr)(long)a, b, n, out r) ? b : null; }
}
'@ -ErrorAction SilentlyContinue

$p = Get-Process $Process
$h = [PM]::OpenProcess(0x410, $false, $p.Id)
$base = [Convert]::ToUInt32(((Select-String "$root\game\bsmod.log" -Pattern 'game.exe base = ([0-9A-F]+)').Matches[0].Groups[1].Value), 16)

# vtable VA -> class name
$vt = @{}
foreach ($r in Import-Csv "$root\analysis\vtables.tsv" -Delimiter "`t") { $vt[[uint32]($base + [Convert]::ToUInt32($r.vtable_rva.Substring(2), 16))] = $r.class }

$dataRva = 0x5BC000; $dataSize = 0x662DC
$data = [PM]::Read($h, $base + $dataRva, $dataSize)
function U32([byte[]]$b, [int]$o) { [BitConverter]::ToUInt32($b, $o) }

$pools = @()
for ($o = 0; $o -le $dataSize - 0x40; $o += 4) {
    $idx = U32 $data ($o + 0x1C); $align = U32 $data ($o + 0x24); $esz = U32 $data ($o + 0x28); $per = U32 $data ($o + 0x2C); $tot = U32 $data ($o + 0x30)
    if ($idx -gt 3 -or $align -eq 0 -or ($align -band ($align - 1)) -ne 0 -or $align -gt 64) { continue }
    if ($esz -lt 4 -or $esz -gt 0x100000 -or $per -lt 1 -or $per -gt 200000 -or $tot -lt $per -or ($tot % $per) -ne 0) { continue }
    $chunk = U32 $data ($o + 0x20)
    if ($chunk -lt 0x10000) { continue }
    # CRITICAL_SECTION sanity: LockCount <= -1
    if ([BitConverter]::ToInt32($data, $o + 4) -gt -1) { continue }
    $pools += [pscustomobject]@{ Rva = $dataRva + $o; HeapIdx = $idx; Align = $align; ElemSize = $esz; PerChunk = $per; Total = $tot; Chunk = $chunk; Free = (U32 $data ($o + 0x3C)) }
}

"{0} pool descriptors found in .data" -f $pools.Count
foreach ($pl in $pools) {
    # walk chunks: first dword of a chunk = next chunk; elements start after an aligned header
    $classes = @{}; $chunks = 0; $c = $pl.Chunk; $bytes = 0
    $chunkBytes = [int]($pl.ElemSize * $pl.PerChunk + 64)
    while ($c -ne 0 -and $chunks -lt 64) {
        $buf = [PM]::Read($h, $c, [Math]::Min($chunkBytes, 4 * 1024 * 1024))
        if (-not $buf) { break }
        $chunks++; $bytes += $chunkBytes
        $first = ([uint32](($c + 3 + $pl.Align - 1) -band (-bnot ($pl.Align - 1))))
        $start = [int]($first - $c); if ($start -lt 4) { $start = [int](( 4 + $pl.Align - 1) -band (-bnot ($pl.Align - 1))) }
        for ($e = 0; $e -lt $pl.PerChunk -and ($start + $e * $pl.ElemSize + 4) -le $buf.Length; $e++) {
            $v = U32 $buf ($start + $e * $pl.ElemSize)
            if ($vt.ContainsKey($v)) { $classes[$vt[$v]] = 1 + [int]$classes[$vt[$v]] }
        }
        $c = U32 $buf 0
    }
    $top = ($classes.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 6 | ForEach-Object { "$($_.Key) x$($_.Value)" }) -join ', '
    "pool @rva 0x{0:X6} heap {1} elem {2,6} B x {3,5}/chunk, total {4,6}, {5} chunk(s) ~{6,6} KB | {7}" -f $pl.Rva, $pl.HeapIdx, $pl.ElemSize, $pl.PerChunk, $pl.Total, $chunks, [int]($bytes / 1024), $top
}
