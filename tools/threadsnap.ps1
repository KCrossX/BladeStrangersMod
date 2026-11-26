# Snapshots where the threads of a running 32-bit game.exe are executing:
# suspends each thread briefly, reads its WOW64 context, prints EIP as a
# module+offset and candidate return addresses (game.exe RVAs) from its stack.
# Usage: tools\threadsnap.ps1 [-ThreadId <tid>] [-Samples 3]
param([int] $ThreadId = 0, [int] $Samples = 3, [string] $Process = 'game', [int] $ProcessId = 0)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Snap {
    [StructLayout(LayoutKind.Sequential)]
    public struct WOW64_FLOATING_SAVE_AREA { public uint ControlWord, StatusWord, TagWord, ErrorOffset, ErrorSelector, DataOffset, DataSelector;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 80)] public byte[] RegisterArea; public uint Cr0NpxState; }
    [StructLayout(LayoutKind.Sequential)]
    public struct WOW64_CONTEXT { public uint ContextFlags, Dr0, Dr1, Dr2, Dr3, Dr6, Dr7; public WOW64_FLOATING_SAVE_AREA FloatSave;
        public uint SegGs, SegFs, SegEs, SegDs, Edi, Esi, Ebx, Edx, Ecx, Eax, Ebp, Eip, SegCs, EFlags, Esp, SegSs;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 512)] public byte[] ExtendedRegisters; }
    [DllImport("kernel32.dll", SetLastError = true)] public static extern IntPtr OpenThread(uint access, bool inherit, uint tid);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern int Wow64SuspendThread(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern int ResumeThread(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool Wow64GetThreadContext(IntPtr h, ref WOW64_CONTEXT c);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool ReadProcessMemory(IntPtr p, IntPtr a, byte[] b, int n, out IntPtr r);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);

    public static WOW64_CONTEXT Get(uint tid, out bool ok) {
        var c = new WOW64_CONTEXT(); c.ContextFlags = 0x10007; // CONTROL|INTEGER|SEGMENTS
        ok = false;
        IntPtr h = OpenThread(0x0002 | 0x0008 | 0x0040, false, tid); // SUSPEND_RESUME|GET_CONTEXT|QUERY_INFORMATION
        if (h == IntPtr.Zero) return c;
        if (Wow64SuspendThread(h) != -1) { ok = Wow64GetThreadContext(h, ref c); ResumeThread(h); }
        CloseHandle(h);
        return c;
    }
    public static byte[] Read(IntPtr proc, uint addr, int n) {
        var b = new byte[n]; IntPtr r;
        return ReadProcessMemory(proc, (IntPtr)(long)addr, b, n, out r) ? b : null;
    }
}
'@

$p = if ($ProcessId) { Get-Process -Id $ProcessId } else {
    # newest accessible instance (a leftover/zombie game.exe may also exist)
    Get-Process $Process | Where-Object { $_.Path } | Sort-Object StartTime -Descending | Select-Object -First 1 }
$proc = [Snap]::OpenProcess(0x0410, $false, $p.Id)   # QUERY_INFORMATION|VM_READ
$mods = @()
# 32-bit module list via the mod's log is unreliable; use game.exe base from bsmod.log.
$log = Join-Path $PSScriptRoot '..\game\bsmod.log'
$base = [Convert]::ToUInt32(((Select-String $log -Pattern 'game.exe base = ([0-9A-F]+)').Matches[0].Groups[1].Value), 16)
$exe = [IO.File]::ReadAllBytes((Join-Path $PSScriptRoot '..\analysis\game.exe.unpacked.exe'))
$textLo = $base + 0x1000; $textHi = $base + 0x44D000
function Fmt([uint32]$a) { if ($a -ge $textLo -and $a -lt $textHi) { 'game.exe+0x{0:X6}' -f ($a - $base) } else { '{0:X8}' -f $a } }
function IsRet([uint32]$a) {
    if ($a -lt $textLo + 8 -or $a -ge $textHi) { return $false }
    $o = $a - $base - 0x1000 + 0x400
    ($exe[$o-5] -eq 0xE8) -or ($exe[$o-6] -eq 0xFF -and ($exe[$o-5] -band 0x38) -eq 0x10) -or ($exe[$o-3] -eq 0xFF -and ($exe[$o-2] -band 0x38) -eq 0x10) -or ($exe[$o-2] -eq 0xFF -and ($exe[$o-1] -band 0x38) -eq 0x10) -or ($exe[$o-7] -eq 0xFF -and ($exe[$o-6] -band 0x38) -eq 0x10)
}

$threads = $p.Threads | Where-Object { $ThreadId -eq 0 -or $_.Id -eq $ThreadId }
foreach ($t in $threads) {
    $eips = @()
    for ($s = 0; $s -lt $Samples; $s++) {
        $ok = $false; $c = [Snap]::Get([uint32]$t.Id, [ref]$ok)
        if ($ok) { $eips += (Fmt $c.Eip) }
    }
    if (-not $ok) { continue }
    "tid {0,6} cpu {1,8:N1}s  eip samples: {2}" -f $t.Id, $t.TotalProcessorTime.TotalSeconds, ($eips -join ', ')
    "    eax {0:X8} ebx {1:X8} ecx {2:X8} edx {3:X8} esi {4:X8} edi {5:X8} ebp {6:X8} esp {7:X8}" -f $c.Eax,$c.Ebx,$c.Ecx,$c.Edx,$c.Esi,$c.Edi,$c.Ebp,$c.Esp
    $stk = [Snap]::Read($proc, $c.Esp, 0x2000)
    if ($stk) {
        $n = 0
        for ($i = 0; $i -lt $stk.Length -and $n -lt 14; $i += 4) {
            $v = [BitConverter]::ToUInt32($stk, $i)
            if (IsRet $v) { "    esp+0x{0:X4} ret {1}" -f $i, (Fmt $v); $n++ }
        }
    }
}
[void][Snap]::CloseHandle($proc)
