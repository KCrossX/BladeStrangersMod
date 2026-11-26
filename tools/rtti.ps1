# Extracts MSVC x86 RTTI from a PE32 image: every vtable with its class name,
# base classes, and virtual function addresses.
# Writes:
#   <Out>\vtables.tsv   class, vtable VA, vtable RVA, COL offset, #funcs, bases
#   <Out>\vfuncs.tsv    class, vtable VA, index, function VA, function RVA
# Usage: tools\rtti.ps1 [-Exe analysis\game.exe.unpacked.exe] [-Out analysis]
param(
    [string] $Exe = (Join-Path $PSScriptRoot '..\analysis\game.exe.unpacked.exe'),
    [string] $Out = (Join-Path $PSScriptRoot '..\analysis')
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

public static class Rtti {
    class Sec { public string Name; public uint VA, VS, Raw, RawSize; }
    static byte[] d; static List<Sec> secs = new List<Sec>(); static uint imageBase;

    static uint U32(int o) { return BitConverter.ToUInt32(d, o); }
    static int Off(uint va) {
        uint rva = va - imageBase;
        foreach (var s in secs) if (rva >= s.VA && rva < s.VA + Math.Max(s.VS, s.RawSize)) {
            uint o = rva - s.VA; return o < s.RawSize ? (int)(s.Raw + o) : -1; }
        return -1;
    }
    static Sec SecOf(uint va) {
        uint rva = va - imageBase;
        foreach (var s in secs) if (rva >= s.VA && rva < s.VA + Math.Max(s.VS, s.RawSize)) return s;
        return null;
    }
    static string CStr(int o) { int e = o; while (e < d.Length && d[e] != 0) e++; return Encoding.ASCII.GetString(d, o, e - o); }
    public static string Clean(string n) {
        if (n.StartsWith(".?AV") || n.StartsWith(".?AU")) n = n.Substring(4);
        if (n.EndsWith("@@")) n = n.Substring(0, n.Length - 2);
        return n;
    }

    public static string Run(string exe, string outDir) {
        d = File.ReadAllBytes(exe);
        int pe = (int)U32(0x3c), opt = pe + 24;
        imageBase = U32(opt + 28);
        int nsec = BitConverter.ToUInt16(d, pe + 6), ss = opt + BitConverter.ToUInt16(d, pe + 20);
        for (int i = 0; i < nsec; i++) { int s = ss + 40 * i; secs.Add(new Sec {
            Name = Encoding.ASCII.GetString(d, s, 8).TrimEnd('\0'), VS = U32(s + 8), VA = U32(s + 12),
            RawSize = U32(s + 16), Raw = U32(s + 20) }); }
        Sec text = secs.Find(s => s.Name == ".text");

        // 1. TypeDescriptors: ".?AV"/".?AU" names; TD = name - 8.
        var tds = new Dictionary<uint, string>();
        foreach (var s in secs) {
            if (s.Name != ".data" && s.Name != ".rdata") continue;
            int end = (int)(s.Raw + s.RawSize) - 4;
            for (int o = (int)s.Raw + 8; o < end; o++) {
                if (d[o] == '.' && d[o+1] == '?' && d[o+2] == 'A' && (d[o+3] == 'V' || d[o+3] == 'U')) {
                    uint va = imageBase + s.VA + (uint)(o - s.Raw) - 8;
                    tds[va] = CStr(o);
                }
            }
        }

        // 2. COLs (signature 0, pTypeDescriptor in tds) and 3. vtables (dword == COL VA).
        var cols = new Dictionary<uint, uint[]>(); // colVA -> {offset, td, chd}
        Sec rdata = secs.Find(s => s.Name == ".rdata");
        int rEnd = (int)(rdata.Raw + rdata.RawSize) - 20;
        for (int o = (int)rdata.Raw; o < rEnd; o += 4) {
            if (U32(o) != 0) continue;
            uint td = U32(o + 12);
            if (!tds.ContainsKey(td)) continue;
            uint colVa = imageBase + rdata.VA + (uint)(o - rdata.Raw);
            cols[colVa] = new uint[] { U32(o + 4), td, U32(o + 16) };
        }

        var vt = new StringBuilder("class\tvtable_va\tvtable_rva\tthis_offset\tnfuncs\tbases\n");
        var vf = new StringBuilder("class\tvtable_va\tindex\tfunc_va\tfunc_rva\n");
        int nvt = 0;
        uint textLo = imageBase + text.VA, textHi = textLo + text.VS;
        for (int o = (int)rdata.Raw; o < rEnd; o += 4) {
            uint colVa = U32(o);
            uint[] col;
            if (!cols.TryGetValue(colVa, out col)) continue;
            uint vtVa = imageBase + rdata.VA + (uint)(o - rdata.Raw) + 4;
            string cls = Clean(tds[col[1]]);

            // Base classes from the ClassHierarchyDescriptor.
            var bases = new List<string>();
            int chd = Off(col[2]);
            if (chd > 0) {
                uint nb = U32(chd + 8); int arr = Off(U32(chd + 12));
                for (uint b = 1; arr > 0 && b < nb && b < 64; b++) {
                    int bcd = Off(U32(arr + (int)(4 * b)));
                    if (bcd > 0 && tds.ContainsKey(U32(bcd))) bases.Add(Clean(tds[U32(bcd)]));
                }
            }

            int n = 0;
            for (int p = o + 4; p + 4 <= d.Length; p += 4, n++) {
                uint f = U32(p);
                if (f < textLo || f >= textHi) break;
                if (n > 0 && cols.ContainsKey(U32(p))) break;
                vf.AppendFormat("{0}\t0x{1:X8}\t{2}\t0x{3:X8}\t0x{4:X6}\n", cls, vtVa, n, f, f - imageBase);
            }
            vt.AppendFormat("{0}\t0x{1:X8}\t0x{2:X6}\t{3}\t{4}\t{5}\n", cls, vtVa, vtVa - imageBase, col[0], n,
                            string.Join(",", bases));
            nvt++;
        }
        File.WriteAllText(Path.Combine(outDir, "vtables.tsv"), vt.ToString());
        File.WriteAllText(Path.Combine(outDir, "vfuncs.tsv"), vf.ToString());
        return string.Format("image base 0x{0:X8}: {1} type descriptors, {2} COLs, {3} vtables", imageBase, tds.Count, cols.Count, nvt);
    }
}
'@

[Rtti]::Run((Resolve-Path $Exe).Path, (Resolve-Path $Out).Path)
