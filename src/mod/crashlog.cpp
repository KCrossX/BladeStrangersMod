#include "crashlog.h"

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <intrin.h>

#include "hooks.h"
#include "log.h"
#include "rva.h"

namespace mod {
namespace {

uintptr_t g_base, g_textLo, g_textHi;
volatile LONG g_logged = 0;

void InitRanges() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".text", 6) == 0) {
            g_textLo = g_base + sec->VirtualAddress;
            g_textHi = g_textLo + sec->Misc.VirtualSize;
        }
    }
}

bool InGameText(uintptr_t a) { return a >= g_textLo && a < g_textHi; }

bool SafeRead(uintptr_t a, uintptr_t* out) {
    __try {
        *out = *reinterpret_cast<uintptr_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Same heuristic as probes.cpp: return address preceded by a call opcode.
bool LooksLikeReturn(uintptr_t ret) {
    if (ret < g_textLo + 8 || ret >= g_textHi) return false;
    auto p = reinterpret_cast<const BYTE*>(ret);
    return p[-5] == 0xE8 || (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
           (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) ||
           (p[-4] == 0xFF && (p[-3] & 0x38) == 0x10);
}

void Where(uintptr_t a, char* out, int n) {
    if (InGameText(a)) {
        wsprintfA(out, "game.exe+0x%06X", (unsigned)(a - g_base));
        return;
    }
    HMODULE m = nullptr;
    char name[MAX_PATH];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(a), &m) &&
        GetModuleFileNameA(m, name, sizeof(name))) {
        const char* s = strrchr(name, '\\');
        _snprintf_s(out, n, _TRUNCATE, "%s+0x%X", s ? s + 1 : name, (unsigned)(a - reinterpret_cast<uintptr_t>(m)));
        return;
    }
    wsprintfA(out, "%08X (no module)", (unsigned)a);
}

thread_local bool t_inHandler = false;
void LogFault(EXCEPTION_POINTERS* ep);

LONG CALLBACK Handler(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW && code != STATUS_HEAP_CORRUPTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Our own probing reads (SafeRead's __try) raise first-chance faults that
    // come back through this handler: ignore them instead of logging (they
    // filled the log with WINMM.dll+0x6E2D entries).
    if (t_inHandler) return EXCEPTION_CONTINUE_SEARCH;
    // Faults inside the mod itself are guarded probes (__try reads); a real
    // crash there still reaches the FATAL unhandled-exception line.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Handler), &self);
    HMODULE at = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(ep->ContextRecord->Eip), &at) &&
        at == self)
        return EXCEPTION_CONTINUE_SEARCH;
    // Log the first few faults anywhere (a crash in a driver or ntdll still
    // has game.exe frames below it). Some may be first-chance faults that
    // something handles; the last ones before the process dies are the crash.
    if (InterlockedIncrement(&g_logged) > 6) return EXCEPTION_CONTINUE_SEARCH;
    t_inHandler = true;
    LogFault(ep);
    t_inHandler = false;
    return EXCEPTION_CONTINUE_SEARCH;
}

void LogFault(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    CONTEXT* c = ep->ContextRecord;

    char where[MAX_PATH + 32];
    Where(c->Eip, where, sizeof(where));
    const ULONG_PTR* info = ep->ExceptionRecord->ExceptionInformation;
    if (code == EXCEPTION_ACCESS_VIOLATION)
        Log("CRASH?: access violation (%s %08X) at %s, tid %lu", info[0] == 8 ? "execute" : info[0] ? "write" : "read",
            (unsigned)info[1], where, GetCurrentThreadId());
    else
        Log("CRASH?: exception %08X at %s, tid %lu", code, where, GetCurrentThreadId());
    Log("  eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X", c->Eax, c->Ebx, c->Ecx, c->Edx,
        c->Esi, c->Edi, c->Ebp, c->Esp);
    // For a call into freed memory, ecx is usually `this` and [esp] the caller.
    uintptr_t v;
    if (SafeRead(c->Ecx, &v)) Log("  [ecx] = %08X (vtable if ecx is an object)", (unsigned)v);
    Log("  candidate call chain (innermost first):");
    int found = 0;
    // Stay inside this thread's stack (scanning past StackBase faulted inside
    // the handler and spammed the log).
    uintptr_t top = reinterpret_cast<uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    uintptr_t limit = (c->Esp + 0x4000 < top) ? c->Esp + 0x4000 : top;
    for (uintptr_t sp = c->Esp; sp + 4 <= limit && found < 24; sp += 4) {
        if (!SafeRead(sp, &v)) break;
        if (LooksLikeReturn(v)) {
            Log("    esp+0x%04X  ret game.exe+0x%06X", (unsigned)(sp - c->Esp), (unsigned)(v - g_base));
            ++found;
        }
    }
}

// Last stop before the process dies: runs for exceptions nothing handled.
LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;

void (*g_extra)() = nullptr;  // CrashLogSetExtra
void RunExtra() {
    static volatile LONG s_once = 0;
    if (g_extra && InterlockedExchange(&s_once, 1) == 0) g_extra();
}

LONG WINAPI LastChance(EXCEPTION_POINTERS* ep) {
    char where[MAX_PATH + 32];
    Where(ep->ContextRecord->Eip, where, sizeof(where));
    Log("FATAL: unhandled exception %08X at %s, tid %lu - the game is about to close",
        ep->ExceptionRecord->ExceptionCode, where, GetCurrentThreadId());
    RunExtra();
    return g_prevFilter ? g_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

// CRT abort() (0x3FEFF5) ends in __fastfail, which skips every exception
// handler, so it is hooked directly. Its callers are mostly the TLSF
// allocator's integrity checks (0x358B..0x35A6) and std::terminate.
using AbortFn = void(__cdecl*)();
AbortFn g_abort = nullptr;

void __cdecl Hook_Abort() {
    Log("FATAL: abort() called, tid %lu - the game is about to close", GetCurrentThreadId());
    RunExtra();
    uintptr_t top = reinterpret_cast<uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    uintptr_t sp = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
    Log("  call chain (innermost first; 0x358B..0x35A6 = TLSF heap integrity check):");
    int found = 0;
    for (uintptr_t a = sp; a + 4 <= top && a < sp + 0x4000 && found < 24; a += 4) {
        uintptr_t v = *reinterpret_cast<uintptr_t*>(a);
        if (LooksLikeReturn(v)) {
            Log("    sp+0x%04X  ret game.exe+0x%06X", (unsigned)(a - sp), (unsigned)(v - g_base));
            ++found;
        }
    }
    g_abort();
}

}  // namespace

void CrashLogSetExtra(void (*fn)()) { g_extra = fn; }

void CrashLogInstall() {
    InitRanges();
    AddVectoredExceptionHandler(1, Handler);
    g_prevFilter = SetUnhandledExceptionFilter(LastChance);
    HookGame(rva::kCrtAbort, &Hook_Abort, &g_abort, "CRT abort");
    Log("crash logger installed");
}

}  // namespace mod
