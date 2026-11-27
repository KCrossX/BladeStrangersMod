#include "clockprobe.h"

#include <windows.h>
#include <intrin.h>
#include <stdint.h>

#include "battle.h"
#include "hooks.h"
#include "iat.h"
#include "log.h"
#include "rollback.h"
#include "rva.h"

namespace mod {
namespace {

enum Api { kGameTimer, kQpc, kTimeGetTime, kGetTickCount, kNumApis };
const char* const kApiNames[] = {"game timer 0x2C9EE0", "QueryPerformanceCounter", "timeGetTime", "GetTickCount"};

struct Site {
    uint32_t caller;
    int api;
    unsigned count;
};
constexpr int kMaxSites = 64;
Site g_sites[kMaxSites];
int g_numSites = 0;
uintptr_t g_base = 0;
CRITICAL_SECTION g_lock;

void Note(int api, void* ret) {
    if (!BattleInStep()) return;
    auto a = reinterpret_cast<uintptr_t>(ret);
    uint32_t caller = (uint32_t)((a >= g_base && a < g_base + 0x800000) ? a - g_base : a);
    if (RollbackActive()) RollbackNoteClock(api, caller);
    EnterCriticalSection(&g_lock);
    int i = 0;
    for (; i < g_numSites; ++i) {
        if (g_sites[i].caller == caller && g_sites[i].api == api) break;
    }
    if (i == g_numSites && g_numSites < kMaxSites) g_sites[g_numSites++] = {caller, api, 0};
    if (i < kMaxSites) ++g_sites[i].count;
    LeaveCriticalSection(&g_lock);
}

// 0x2C9EE0: microseconds since start as a 64-bit value in edx:eax, no args.
using TimerFn = uint64_t(__cdecl*)();
TimerFn g_timer = nullptr;
uint64_t __cdecl Hook_Timer() {
    Note(kGameTimer, _ReturnAddress());
    return g_timer();
}

using QpcFn = BOOL(WINAPI*)(LARGE_INTEGER*);
QpcFn g_qpc = nullptr;
BOOL WINAPI Hook_Qpc(LARGE_INTEGER* out) {
    Note(kQpc, _ReturnAddress());
    return g_qpc(out);
}

using TickFn = DWORD(WINAPI*)();
TickFn g_tick = nullptr;
DWORD WINAPI Hook_Tick() {
    Note(kGetTickCount, _ReturnAddress());
    return g_tick();
}

}  // namespace

void ClockProbeInstall() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    InitializeCriticalSection(&g_lock);
    HookGame(rva::kGameTimer, &Hook_Timer, &g_timer, "game timer (clock probe)");
    HMODULE game = GetModuleHandleW(nullptr);
    g_qpc = reinterpret_cast<QpcFn>(HookIat(game, "KERNEL32.dll", "QueryPerformanceCounter", reinterpret_cast<void*>(&Hook_Qpc)));
    g_tick = reinterpret_cast<TickFn>(HookIat(game, "KERNEL32.dll", "GetTickCount", reinterpret_cast<void*>(&Hook_Tick)));
    Log("clock probe: QueryPerformanceCounter %s, GetTickCount %s", g_qpc ? "hooked" : "missing",
        g_tick ? "hooked" : "missing");
}

void ClockProbeNoteTimeGetTime(void* caller) { Note(kTimeGetTime, caller); }

void ClockProbeReset() {
    EnterCriticalSection(&g_lock);
    g_numSites = 0;
    LeaveCriticalSection(&g_lock);
}

void ClockProbeReport() {
    EnterCriticalSection(&g_lock);
    if (!g_numSites) {
        Log("  clock reads inside the battle step: none");
    } else {
        Log("  clock reads inside the battle step (caller, clock, calls over all three runs):");
        for (int i = 0; i < g_numSites; ++i)
            Log("    0x%06X  %-24s %u", g_sites[i].caller, kApiNames[g_sites[i].api], g_sites[i].count);
    }
    LeaveCriticalSection(&g_lock);
}

}  // namespace mod
