#include "probes.h"

#include <windows.h>
#include <intrin.h>
#include <stdlib.h>
#include <MinHook.h>

#include "hooks.h"
#include "log.h"

// ---- per-slot naked thunks --------------------------------------------------
// Each thunk: count++, remember tid / ecx / return address, then tail-jump to
// the MinHook trampoline. Only eax is clobbered (never an argument register on
// x86 cdecl/stdcall/thiscall/fastcall).

namespace mod {
namespace {
constexpr int kMaxProbes = 120;  // must match X120 below
}
}  // namespace mod

extern "C" {
volatile LONG g_probeCount[mod::kMaxProbes];
DWORD g_probeTid[mod::kMaxProbes];
DWORD g_probeThis[mod::kMaxProbes];
DWORD g_probeRet[mod::kMaxProbes];
void* g_probeOrig[mod::kMaxProbes];
}

#define PROBE_THUNK(i)                                              \
    extern "C" __declspec(naked) void ProbeThunk##i() {             \
        __asm lock inc dword ptr [g_probeCount + (i) * 4]           \
        __asm mov eax, fs:[0x24]                                    \
        __asm mov dword ptr [g_probeTid + (i) * 4], eax             \
        __asm mov dword ptr [g_probeThis + (i) * 4], ecx            \
        __asm mov eax, [esp]                                        \
        __asm mov dword ptr [g_probeRet + (i) * 4], eax             \
        __asm jmp dword ptr [g_probeOrig + (i) * 4]                 \
    }
// Indices must be literal tokens for ##, so build them by decimal digit
// pasting: X10(1) -> 10..19, X10() -> 0..9.
#define X10(M, d) M(d##0) M(d##1) M(d##2) M(d##3) M(d##4) M(d##5) M(d##6) M(d##7) M(d##8) M(d##9)
#define X120(M) X10(M, ) X10(M, 1) X10(M, 2) X10(M, 3) X10(M, 4) X10(M, 5) \
                X10(M, 6) X10(M, 7) X10(M, 8) X10(M, 9) X10(M, 10) X10(M, 11)
X120(PROBE_THUNK)

#define PROBE_REF(i) &ProbeThunk##i,

namespace mod {
namespace {

void (*const kThunks[kMaxProbes])() = {X120(PROBE_REF)};

struct Probe {
    char name[48];
    uint32_t rva;
    LONG lastCount;
};
Probe g_probes[kMaxProbes];
int g_numProbes = 0;
unsigned g_lastSummaryFrame = 0;

uintptr_t g_base, g_textLo, g_textHi;

void InitImageRanges() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".text", 6) == 0) {
            g_textLo = g_base + sec->VirtualAddress;
            g_textHi = g_textLo + sec->Misc.VirtualSize;
        }
    }
}

uint32_t Rva(uintptr_t va) { return static_cast<uint32_t>(va - g_base); }

bool AddProbe(const char* name, uint32_t rva) {
    if (g_numProbes >= kMaxProbes) {
        Log("probe %s: out of slots", name);
        return false;
    }
    // Skip duplicates (same function reached through several vtables).
    for (int i = 0; i < g_numProbes; ++i) {
        if (g_probes[i].rva == rva) return false;
    }
    int i = g_numProbes;
    void* target = GameRva(rva);
    MH_STATUS s = MH_CreateHook(target, reinterpret_cast<void*>(kThunks[i]), &g_probeOrig[i]);
    if (s == MH_OK) s = MH_EnableHook(target);
    if (s != MH_OK) {
        Log("probe %s @0x%06X: %s", name, rva, MH_StatusToString(s));
        return false;
    }
    lstrcpynA(g_probes[i].name, name, sizeof(g_probes[i].name));
    g_probes[i].rva = rva;
    g_numProbes = i + 1;
    return true;
}

void AddVtableProbes(const char* name, uint32_t vtRva, int count) {
    auto vt = reinterpret_cast<uintptr_t*>(GameRva(vtRva));
    int added = 0;
    for (int slot = 0; slot < count; ++slot) {
        uintptr_t fn = vt[slot];
        if (fn < g_textLo || fn >= g_textHi) {
            Log("probe %s: slot %d (%p) not in .text, stopping", name, slot, (void*)fn);
            break;
        }
        char n[48];
        wsprintfA(n, "%s[%d]", name, slot);
        if (AddProbe(n, Rva(fn))) ++added;
    }
    Log("probe %s: vtable 0x%06X, %d slots hooked", name, vtRva, added);
}

// True if `ret` looks like a return address: preceded by a call instruction.
bool LooksLikeReturn(uintptr_t ret) {
    if (ret < g_textLo + 8 || ret >= g_textHi) return false;
    auto p = reinterpret_cast<const BYTE*>(ret);
    if (p[-5] == 0xE8) return true;                                  // call rel32
    if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;        // call [disp32] / [reg+disp32]
    if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;        // call [reg+disp8]
    if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;        // call reg / [reg]
    if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return true;        // call [reg+sib+disp32]
    if (p[-4] == 0xFF && (p[-3] & 0x38) == 0x10) return true;        // call [reg+sib+disp8]
    return false;
}

}  // namespace

void ProbesInstallFromIni(const wchar_t* iniPath) {
    InitImageRanges();

    static wchar_t section[8192];
    DWORD n = GetPrivateProfileSectionW(L"probes", section, ARRAYSIZE(section), iniPath);
    if (n == 0) {
        Log("probes: no [probes] section in bsmod.ini");
        return;
    }
    for (wchar_t* line = section; *line; line += lstrlenW(line) + 1) {
        if (*line == L';' || *line == L'#') continue;
        wchar_t* eq = wcschr(line, L'=');
        if (!eq) continue;
        char name[48];
        WideCharToMultiByte(CP_ACP, 0, line, (int)(eq - line), name, sizeof(name) - 1, nullptr, nullptr);
        name[min((int)(eq - line), (int)sizeof(name) - 1)] = 0;
        const wchar_t* v = eq + 1;
        if (wcsncmp(v, L"vt:", 3) == 0) {
            wchar_t* end;
            uint32_t vt = wcstoul(v + 3, &end, 0);
            int count = (*end == L':') ? (int)wcstoul(end + 1, nullptr, 0) : 1;
            AddVtableProbes(name, vt, count);
        } else {
            AddProbe(name, wcstoul(v, nullptr, 0));
        }
    }
    Log("probes: %d installed", g_numProbes);
}

void ProbesOnFrame(unsigned frame, unsigned periodFrames) {
    if (g_numProbes == 0 || frame - g_lastSummaryFrame < periodFrames) return;
    unsigned frames = frame - g_lastSummaryFrame;
    g_lastSummaryFrame = frame;

    Log("---- probes over %u frames (render tid %lu) ----", frames, GetCurrentThreadId());
    for (int i = 0; i < g_numProbes; ++i) {
        LONG c = g_probeCount[i];
        LONG delta = c - g_probes[i].lastCount;
        g_probes[i].lastCount = c;
        if (delta == 0) continue;
        Log("  %-32s @0x%06X  %7.2f/frame  tid %5lu  this %08X  from 0x%06X", g_probes[i].name, g_probes[i].rva,
            double(delta) / frames, g_probeTid[i], g_probeThis[i],
            g_probeRet[i] ? Rva(g_probeRet[i]) : 0);
    }
}

void* ProbeLastThis(const char* name) {
    for (int i = 0; i < g_numProbes; ++i) {
        if (lstrcmpA(g_probes[i].name, name) == 0) return reinterpret_cast<void*>(g_probeThis[i]);
    }
    return nullptr;
}

void LogStackScan(const char* label) {
    auto nt = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    auto sp = reinterpret_cast<uintptr_t*>(_AddressOfReturnAddress());
    auto top = reinterpret_cast<uintptr_t*>(nt->StackBase);
    Log("stack scan [%s] tid %lu (candidate return addresses in game.exe, innermost first):", label,
        GetCurrentThreadId());
    int found = 0;
    for (uintptr_t* p = sp; p < top && found < 40; ++p) {
        if (LooksLikeReturn(*p)) {
            Log("    sp+0x%04X  ret 0x%06X", (unsigned)((p - sp) * 4), Rva(*p));
            ++found;
        }
    }
}

}  // namespace mod
