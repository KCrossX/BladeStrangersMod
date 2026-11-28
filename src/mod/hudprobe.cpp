#include "hudprobe.h"

#include <windows.h>
#include <stdint.h>

#include "hooks.h"
#include "log.h"

// Diagnosis: the battle HUD (win count, timer, health bar) flickers on
// rollbacks. Counts calls of the HUD classes' own virtual functions per kind
// of frame (live, frozen/stalled, re-simulated, catch-up), to see which kind
// of frame skips the HUD's per-frame work.
namespace mod {

volatile LONG g_hudKind = 0;  // set by the netplay driver (HudProbeSetKind)
volatile LONG g_hudCalls[4][16];
volatile LONG g_hudFrames[4];
volatile LONG g_hudCaller[16];  // last return address seen per hooked function
void* g_hudOrig[16];

namespace {
const uint32_t kHudFns[] = {0x0BD700, 0x0BD7F0, 0x0BDB50, 0x0BB740, 0x0BE580, 0x0BEE20, 0x0BF6D0, 0x0BF6E0, 0x0BFB70};
const char* const kHudNames[] = {"Upper.3", "Upper.4", "Upper.11", "Upper.15", "Hp.4",
                                 "Hp.13",   "Timer.3", "Timer.13", "Frame.13"};
constexpr int kNum = sizeof(kHudFns) / sizeof(kHudFns[0]);
}  // namespace

#define HUD_THUNK(i)                                                   \
    __declspec(naked) void HudThunk##i() {                             \
        __asm push eax                                                 \
        __asm mov eax, g_hudKind                                       \
        __asm shl eax, 6                                               \
        __asm lock inc dword ptr [g_hudCalls + eax + i * 4]            \
        __asm mov eax, [esp + 4]                                       \
        __asm mov dword ptr [g_hudCaller + i * 4], eax                 \
        __asm pop eax                                                  \
        __asm jmp dword ptr [g_hudOrig + i * 4]                        \
    }
HUD_THUNK(0)
HUD_THUNK(1)
HUD_THUNK(2)
HUD_THUNK(3)
HUD_THUNK(4)
HUD_THUNK(5)
HUD_THUNK(6)
HUD_THUNK(7)
HUD_THUNK(8)

void HudProbeInstall() {
    void* thunks[] = {&HudThunk0, &HudThunk1, &HudThunk2, &HudThunk3, &HudThunk4,
                      &HudThunk5, &HudThunk6, &HudThunk7, &HudThunk8};
    for (int i = 0; i < kNum; ++i) HookGame(kHudFns[i], thunks[i], &g_hudOrig[i], kHudNames[i]);
}

void HudProbeSetKind(int kind) { InterlockedExchange(&g_hudKind, kind); }
void HudProbeFrame(int kind) { InterlockedIncrement(&g_hudFrames[kind]); }

void HudProbeReport() {
    static const char* const kinds[] = {"live", "frozen", "re-simulated", "catch-up"};
    static int s_callerLogs = 0;
    if (s_callerLogs++ < 2) {
        uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        char line[512];
        int len = wsprintfA(line, "hud probe: called from");
        for (int i = 0; i < kNum; ++i) {
            uintptr_t a = (uintptr_t)g_hudCaller[i];
            len += wsprintfA(line + len, " %s<0x%06X", kHudNames[i], a >= base && a < base + 0x800000 ? (unsigned)(a - base) : 0);
        }
        Log("%s", line);
    }
    for (int k = 0; k < 4; ++k) {
        LONG f = InterlockedExchange(&g_hudFrames[k], 0);
        char line[512];
        int len = wsprintfA(line, "hud probe: %u %s frames, calls per frame:", (unsigned)f, kinds[k]);
        for (int i = 0; i < kNum; ++i) {
            LONG c = InterlockedExchange(&g_hudCalls[k][i], 0);
            len += wsprintfA(line + len, " %s %u.%02u", kHudNames[i], f ? (unsigned)(c / f) : 0,
                             f ? (unsigned)((c % f) * 100 / f) : 0);
        }
        if (f) Log("%s", line);
    }
}

}  // namespace mod
