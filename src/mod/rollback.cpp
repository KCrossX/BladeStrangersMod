#include "rollback.h"

#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "audio.h"
#include "battle.h"
#include "bufbackup.h"
#include "hooks.h"
#include "log.h"
#include "pacing.h"
#include "savestate.h"
#include "snap2.h"
#include "texbackup.h"

namespace mod {
void LogAfter();         // afterimage trace (defined below)
void InstallModeHook();  // GameApp::v7 hook (defined below)
namespace {

constexpr int kRing = 8;       // reachable saves
constexpr int kBack = 7;       // frames re-simulated per rollback
constexpr int kEvery = 60;     // frames between rollbacks
constexpr int kHist = 16;      // per-frame history slots (>= kRing)
constexpr int kStateBytes = 0x34;
constexpr int kMaxPops = 64;   // input pops per frame (was 16; extra pops were silently dropped)

struct Pop {
    void* queue;
    bool ok;
    bool used;  // handed out during the current replayed latch
    unsigned char data[kStateBytes];
};
constexpr int kMaxCalls = 48;
struct RngRec {
    uint8_t slot;
    uint32_t ret, state;
    uint32_t esi, esiVtable;  // caller's esi (usually its object) and that object's vtable RVA
    uint32_t ret2;            // next game return address up the stack (past helper wrappers)
};
constexpr int kMaxClocks = 16;
struct ClockRec {
    uint8_t api;
    uint32_t caller;
};
struct FrameRec {
    unsigned frame;        // sim frame this slot holds
    int numPops;
    Pop pops[kMaxPops];
    // Input diagnostics: live pops beyond kMaxPops (lost), live pops made
    // outside the input latch (replayed at the wrong time), and from the last
    // replay: recorded pops not asked for, and asks with nothing recorded.
    int overflow, outsideLatch, replayUnused, replayExtra;
    uint32_t rngHash;      // fingerprint of the original run
    unsigned rngCalls;
    RngRec calls[kMaxCalls];  // first calls of the original run (diagnostics)
    unsigned numClocks;       // clock reads inside the original step
    ClockRec clocks[kMaxClocks];
    unsigned resimNumClocks;  // ... and inside its latest re-simulation
    ClockRec resimClocks[kMaxClocks];
    bool haveLate;            // GameApp::v8 ran after this frame's step (live)
    float lateArg;            // ... with this argument
};
FrameRec g_hist[kHist];

bool g_active = false;
bool g_requestToggle = false;
unsigned g_frame = 0;      // next sim frame to step
bool g_injecting = false;  // resimulation: pops come from the history
bool g_inResim = false;    // inside a re-simulated frame (GameApp::v7 replay)
// [rollback] diagnostics: the desync-hunt traces (caller stack walks, LEffect
// and afterimage traces, clock and outside-latch input traces, and the
// pages-written-between-frames report, which queries every arena once more
// per frame). ~1.5 ms per frame; the RNG check itself always runs.
bool g_diag = false;
bool g_battleFinished = false;  // a battle step returned 1 (mode finished)
int g_phase = 0;           // 1 inside GameApp::v7 (mode update), 2 inside v8, 0 elsewhere
int g_rolledThisFrame = 0; // frames re-simulated since the last overlay sample
DWORD g_mainTid = 0;       // render thread (sets on start)
unsigned g_injectFrame = 0;
int g_injectCursor = 0;
uint32_t g_rngHash = 0;    // running fingerprint of the current step
unsigned g_rngCalls = 0;
RngRec g_calls[kMaxCalls]; // calls of the current step
unsigned g_numClocks = 0;  // clock reads of the current step
ClockRec g_clocks[kMaxClocks];

// Render-side RNG: calls made outside the battle step (particles, effects drawn
// between steps) run on private copies of the RNG objects, so the sim's RNG only
// advances inside steps. Without this, re-simulated frames (no rendering in
// between) see a different RNG state than the live run did.
constexpr int kShadows = 32;
struct Shadow {
    uintptr_t real;
    uint32_t obj[5];  // RRandomXor32: vtable + xorshift128 state (0x14 bytes)
};
Shadow g_shadow[kShadows];
int g_numShadows = 0;
void* g_shadowBattle = nullptr;    // fight the copies belong to
bool g_renderRngAlways = true;     // [rollback] render_rng
void* g_loggedBattle = nullptr;    // fight whose start was logged
bool g_autoTest = false;           // [rollback] auto_test
void* g_autoStartedFor = nullptr;  // fight the test already ran in
SRWLOCK g_shadowLock = SRWLOCK_INIT;
volatile LONG g_redirected = 0;

// stats
LARGE_INTEGER g_freq;
double g_saveSum = 0, g_saveMax = 0;
unsigned g_saveCount = 0;
double g_breakdown[5];
int g_rollbacks = 0, g_checked = 0, g_mismatch = 0, g_dumps = 0;
unsigned g_totalOverflow = 0, g_totalOutside = 0, g_totalUnused = 0, g_totalExtra = 0;

// Vtable RVA of the object at p, or 0 if p doesn't look like a game object.
uint32_t VtableRva(uintptr_t p) {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    __try {
        uintptr_t v = *reinterpret_cast<uintptr_t*>(p);
        return (v >= base && v < base + 0x800000) ? (uint32_t)(v - base) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

double Ms(LARGE_INTEGER a, LARGE_INTEGER b) { return 1000.0 * double(b.QuadPart - a.QuadPart) / double(g_freq.QuadPart); }

FrameRec& Rec(unsigned frame) { return g_hist[frame % kHist]; }

// Input-queue reads that happen outside the input latch, grouped by who made
// them. A read inside a re-simulated step takes from the real queue (events
// of future frames) - the suspected cause of the rare input-shaped desync.
struct OutsidePop {
    uint32_t caller, caller2;  // first two game return addresses (RVAs)
    void* queue;
    uint8_t inStep, resim, ok;
    unsigned count;
};
OutsidePop g_outside[24];
int g_numOutside = 0;

void NoteOutsidePop(void* queue, bool ok) {
    void* frames[10] = {};
    USHORT got = RtlCaptureStackBackTrace(0, 10, frames, nullptr);
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint32_t c[2] = {};
    int nc = 0;
    for (int i = 0; i < got && nc < 2; ++i) {
        uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (a >= base && a < base + 0x800000) c[nc++] = (uint32_t)(a - base);
    }
    uint8_t inStep = BattleInStep(), resim = g_inResim, k = ok;
    for (int i = 0; i < g_numOutside; ++i) {
        OutsidePop& o = g_outside[i];
        if (o.caller == c[0] && o.caller2 == c[1] && o.queue == queue && o.inStep == inStep && o.resim == resim &&
            o.ok == k) {
            ++o.count;
            return;
        }
    }
    if (g_numOutside < 24) g_outside[g_numOutside++] = {c[0], c[1], queue, inStep, resim, k, 1};
}

void LogOutsidePops() {
    for (int i = 0; i < g_numOutside; ++i) {
        const OutsidePop& o = g_outside[i];
        Log("  outside-latch reads: %6u x  from 0x%06X (then 0x%06X)  queue %p  %s, %s, %s", o.count, o.caller,
            o.caller2, o.queue, o.inStep ? "IN STEP" : "outside step", o.resim ? "RE-SIMULATION" : "live",
            o.ok ? "returned an input" : "empty");
    }
}

// Every clock read inside the battle step during the test, by caller.
struct ClockSite {
    uint32_t caller;
    uint8_t api;
    unsigned live, resim;
};
ClockSite g_clockSites[32];
int g_numClockSites = 0;

void Stop(const char* why) {
    if (!g_active) return;
    g_active = false;
    TexBackupEnable(true);
    BufBackupEnable(true);
    Log("rollback test: stopped (%s) after %u frames, %d rollbacks, %d resimulated frames checked, %d RNG mismatches",
        why, g_frame, g_rollbacks, g_checked, g_mismatch);
    Log("rollback test: input pops lost over the per-frame limit %u; replay: recorded but not asked for %u, asked "
        "with nothing recorded %u",
        g_totalOverflow, g_totalUnused, g_totalExtra);
    if (g_diag) {
        Log("rollback test: input pops made outside the input latch %u", g_totalOutside);
        LogOutsidePops();
        LogAfter();
        Snap2DiagReport(40);
        static const char* const kClk[] = {"game timer", "QueryPerformanceCounter", "timeGetTime", "GetTickCount"};
        Log("rollback test: clock reads inside the fight step (%d call sites; counts live / re-simulated, over %u "
            "frames and %d re-simulated):",
            g_numClockSites, g_frame, g_checked);
        for (int i = 0; i < g_numClockSites; ++i)
            Log("    0x%06X  %-24s %7u / %u", g_clockSites[i].caller, kClk[g_clockSites[i].api & 3],
                g_clockSites[i].live, g_clockSites[i].resim);
    }
    BeepAsync(g_mismatch ? 400 : 1000, 100, 2);
}

bool Save(RingTimes* t) {
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    RingTimes tm;
    bool ok = SaveStateRingSave(kRing, &tm);
    QueryPerformanceCounter(&b);
    if (ok && !tm.baseline) {
        double ms = Ms(a, b);
        g_saveSum += ms;
        if (ms > g_saveMax) g_saveMax = ms;
        ++g_saveCount;
        g_breakdown[0] += tm.audioMs;
        g_breakdown[1] += tm.gateMs;
        g_breakdown[2] += tm.copyMs;
        g_breakdown[3] += tm.glMs;
        g_breakdown[4] += tm.prepMs;
    }
    if (t) *t = tm;
    return ok;
}

// ---- LEffect lifetime trace (rare desync diagnostic) ------------------------------------
// The rare desync: from some frame on, a re-simulated frame has one extra
// object in the update list - an LEffect (vtable 0x55BEF8) that the live run
// never had. Every LEffect construction (0x2364A0) and destruction (0x236690)
// is recorded with its call stack, live and re-simulated, so the first such
// mismatch can show what creates it.
struct EffectEvent {
    unsigned frame;      // sim frame being stepped (or next to step, outside a step)
    uint8_t kind;        // 0 = constructed, 1 = destroyed
    uint8_t inStep, resim;
    uint32_t self;
    uint32_t stack[8];   // return addresses as RVAs (0 = none)
};
constexpr int kEffectEvents = 1024;
EffectEvent g_effectEv[kEffectEvents];
unsigned g_effectEvN = 0;  // total recorded (ring index = n % size)

using EffectFn = void*(__fastcall*)(void* self, void* edx);
EffectFn g_effectCtor = nullptr, g_effectDtor = nullptr;

void NoteEffect(int kind, void* self) {
    if (!g_diag || !g_active || GetCurrentThreadId() != g_mainTid) return;
    EffectEvent& e = g_effectEv[g_effectEvN++ % kEffectEvents];
    e.frame = g_frame;
    e.kind = (uint8_t)kind;
    e.inStep = BattleInStep();
    e.resim = g_inResim;
    e.self = (uint32_t)(uintptr_t)self;
    void* frames[8] = {};
    USHORT got = RtlCaptureStackBackTrace(2, 8, frames, nullptr);
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (int i = 0; i < 8; ++i) {
        uintptr_t a = i < got ? reinterpret_cast<uintptr_t>(frames[i]) : 0;
        e.stack[i] = (a >= base && a < base + 0x800000) ? (uint32_t)(a - base) : (uint32_t)a;
    }
}

void* __fastcall Hook_EffectCtor(void* self, void* edx) {
    NoteEffect(0, self);
    return g_effectCtor(self, edx);
}
void* __fastcall Hook_EffectDtor(void* self, void* edx) {
    NoteEffect(1, self);
    return g_effectDtor(self, edx);
}

void DumpEffectEvents(unsigned frame) {
    unsigned lo = frame >= 10 ? frame - 10 : 0;
    unsigned n = g_effectEvN < kEffectEvents ? g_effectEvN : kEffectEvents;
    Log("  LEffect constructions/destructions for frames %u..%u (live run first, then re-simulation):", lo, frame);
    int shown = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (unsigned k = 0; k < n; ++k) {
            const EffectEvent& e = g_effectEv[(g_effectEvN - n + k) % kEffectEvents];
            if (e.frame < lo || e.frame > frame + 1 || e.resim != pass) continue;
            Log("    %s frame %u %s %s %08X  stack %06X %06X %06X %06X %06X %06X %06X %06X",
                e.resim ? "resim" : "live ", e.frame, e.inStep ? "in step " : "outside ",
                e.kind ? "destroyed  " : "constructed", e.self, e.stack[0], e.stack[1], e.stack[2], e.stack[3],
                e.stack[4], e.stack[5], e.stack[6], e.stack[7]);
            if (++shown >= 80) return;
        }
    }
    if (!shown) Log("    (none recorded in that window)");
}

// ---- GameApp::v8: per-frame object update outside the battle step ----------------------
// appUpdate calls GameApp::v8 (0x092400, thiscall, one float argument) every
// frame right after the mode update that contains the battle step. It walks
// the game's object table and calls two methods on every object; one of them
// resets each afterimage's jitter (0x22C240, ~14 calls per frame). A rollback
// only replayed battle steps, so jitter left by one replayed step reached the
// next, and the afterimage drew an extra fight random number: the rare
// desync. Re-simulation now runs v8 after every replayed step with the
// argument the live frame used.
using AppLateFn = void(__fastcall*)(void* self, void* edx, float arg);
AppLateFn g_appLate = nullptr;
void* g_appSelf = nullptr;
bool g_replayLate = true;  // [rollback] replay_late

void __fastcall Hook_AppLate(void* self, void* edx, float arg) {
    g_phase = 2;
    g_appLate(self, edx, arg);
    g_phase = 0;
    if (!g_active || g_frame == 0) return;
    FrameRec& rec = Rec(g_frame - 1);  // the step that just ran (live)
    if (rec.frame != g_frame - 1) return;
    rec.haveLate = true;
    rec.lateArg = arg;
    g_appSelf = self;
    if (g_diag) Snap2DiagStepEnd();  // next save reports pages written outside step + v8
}

void ReplayLate(unsigned frame) {
    const FrameRec& rec = Rec(frame);
    if (!g_replayLate || !g_appSelf || rec.frame != frame || !rec.haveLate) return;
    g_inResim = true;
    g_phase = 2;
    g_appLate(g_appSelf, nullptr, rec.lateArg);
    g_phase = 0;
    g_inResim = false;
}

// One battle step with RNG fingerprinting, for frame g_frame (the v7 driver
// below sets g_frame and g_inResim). Original run: store; resim: compare.
int Step(void* battle) {
    bool resim = g_inResim;
    g_rngHash = 2166136261u;
    g_rngCalls = 0;
    g_numClocks = 0;
    int r = BattleRawStep(battle);
    if (r == 1) g_battleFinished = true;
    FrameRec& rec = Rec(g_frame);
    if (!resim) {
        if (rec.frame != g_frame) {  // slot reused: no pops recorded this frame
            rec.numPops = 0;
            rec.overflow = rec.outsideLatch = 0;
        }
        rec.frame = g_frame;
        rec.haveLate = false;  // set by Hook_AppLate right after this step
        rec.rngHash = g_rngHash;
        rec.rngCalls = g_rngCalls;
        memcpy(rec.calls, g_calls, sizeof(g_calls));
        rec.numClocks = g_numClocks;
        memcpy(rec.clocks, g_clocks, sizeof(g_clocks));
    } else if (rec.frame == g_frame) {
        ++g_checked;
        rec.resimNumClocks = g_numClocks;
        memcpy(rec.resimClocks, g_clocks, sizeof(g_clocks));
        if (rec.rngHash != g_rngHash || rec.rngCalls != g_rngCalls) {
            ++g_mismatch;
            if (g_mismatch <= 10)
                Log("rollback test: RNG MISMATCH re-simulating frame %u: original %u calls hash %08X, now %u calls hash "
                    "%08X",
                    g_frame, rec.rngCalls, rec.rngHash, g_rngCalls, g_rngHash);
            if (g_mismatch <= 3) {
                unsigned m = rec.rngCalls < g_rngCalls ? rec.rngCalls : g_rngCalls;
                if (m > (unsigned)kMaxCalls) m = kMaxCalls;
                for (unsigned i = 0; i < m; ++i) {
                    const RngRec &o = rec.calls[i], &c = g_calls[i];
                    if (o.slot == c.slot && o.ret == c.ret && o.state == c.state) continue;
                    Log("  first differing call #%u: original slot %u from 0x%06X state %08X, now slot %u from 0x%06X "
                        "state %08X",
                        i, o.slot, o.ret, o.state, c.slot, c.ret, c.state);
                    break;
                }
            }
            // Different call counts: dump both call lists (caller and its object).
            if (rec.rngCalls != g_rngCalls && g_dumps < 3) {
                ++g_dumps;
                for (int run = 0; run < 2; ++run) {
                    const RngRec* list = run ? g_calls : rec.calls;
                    unsigned n = run ? g_rngCalls : rec.rngCalls;
                    if (n > (unsigned)kMaxCalls) n = kMaxCalls;
                    Log("  %s calls of frame %u:", run ? "re-simulated" : "original", g_frame);
                    for (unsigned i = 0; i < n; ++i)
                        Log("    #%2u slot %u from 0x%06X (then 0x%06X) state %08X  esi %08X (vtable 0x%06X)", i,
                        list[i].slot, list[i].ret, list[i].ret2, list[i].state, list[i].esi, list[i].esiVtable);
                }
                if (g_dumps == 1) DumpEffectEvents(g_frame);
                static const char* const kClk[] = {"timer", "QPC", "timeGetTime", "GetTickCount"};
                Log("  clock reads inside the step (live | re-simulated), frames before the mismatch:");
                for (unsigned f = g_frame >= 7 ? g_frame - 7 : 0; f <= g_frame; ++f) {
                    const FrameRec& fr = Rec(f);
                    if (fr.frame != f) continue;
                    char a[512] = "", b[512] = "";  // 16 entries x <= 24 chars
                    for (unsigned i = 0; i < fr.numClocks && i < (unsigned)kMaxClocks; ++i)
                        wsprintfA(a + lstrlenA(a), "%s@%X ", kClk[fr.clocks[i].api & 3], fr.clocks[i].caller);
                    for (unsigned i = 0; i < fr.resimNumClocks && i < (unsigned)kMaxClocks; ++i)
                        wsprintfA(b + lstrlenA(b), "%s@%X ", kClk[fr.resimClocks[i].api & 3], fr.resimClocks[i].caller);
                    Log("    frame %u: %u reads [%s] | %u reads [%s]", f, fr.numClocks, a, fr.resimNumClocks, b);
                }
                Log("  input pops per frame (recorded live / lost over the limit / outside the latch / replay: "
                    "unused, unanswered):");
                for (unsigned f = g_frame >= 7 ? g_frame - 7 : 0; f <= g_frame; ++f) {
                    const FrameRec& fr = Rec(f);
                    if (fr.frame != f) continue;
                    Log("    frame %u: %d / %d / %d / %d, %d", f, fr.numPops, fr.overflow, fr.outsideLatch,
                        fr.replayUnused, fr.replayExtra);
                }
            }
        }
    }
    return r;
}

void ReplayLatch(unsigned frame) {
    FrameRec& rec = Rec(frame);
    for (int i = 0; i < rec.numPops; ++i) rec.pops[i].used = false;
    rec.replayExtra = 0;
    g_injecting = true;
    g_injectFrame = frame;
    g_injectCursor = 0;
    BattleAdvanceInputs();
    g_injecting = false;
    rec.replayUnused = 0;
    for (int i = 0; i < rec.numPops; ++i) rec.replayUnused += !rec.pops[i].used;
    g_totalUnused += rec.replayUnused;
    g_totalExtra += rec.replayExtra;
}

}  // namespace

// ---- afterimage on/reset trace (desync lead) ---------------------------------------------
// LDisplayAfterImage::tick (0x22CAE0, inside each character's update) draws a
// fight random number when its jitter fields (+0x23C/+0x240) are non-zero.
// 0x22F610 turns the afterimage on (jitter 9.0 / 0.75), 0x22C240 resets it.
// Logged by caller and context, to see whether either runs between frames.
struct AfterSite {
    uint8_t fn, inStep, resim;
    uint32_t caller, caller2;
    unsigned count;
};
AfterSite g_after[32];
int g_numAfter = 0;
using ThisFn = void(__fastcall*)(void* self, void* edx);
ThisFn g_afterOn = nullptr, g_afterReset = nullptr;

void NoteAfter(int fn) {
    if (!g_diag || !g_active || GetCurrentThreadId() != g_mainTid) return;
    void* frames[8] = {};
    USHORT got = RtlCaptureStackBackTrace(1, 8, frames, nullptr);
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint32_t c[2] = {};
    int nc = 0;
    for (int i = 0; i < got && nc < 2; ++i) {
        uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (a >= base && a < base + 0x800000) c[nc++] = (uint32_t)(a - base);
    }
    uint8_t inStep = BattleInStep(), resim = g_inResim;
    for (int i = 0; i < g_numAfter; ++i) {
        AfterSite& s = g_after[i];
        if (s.fn == fn && s.inStep == inStep && s.resim == resim && s.caller == c[0] && s.caller2 == c[1]) {
            ++s.count;
            return;
        }
    }
    if (g_numAfter < 32) g_after[g_numAfter++] = {(uint8_t)fn, inStep, resim, c[0], c[1], 1};
}
void __fastcall Hook_AfterOn(void* self, void* edx) {
    NoteAfter(0);
    g_afterOn(self, edx);
}
void __fastcall Hook_AfterReset(void* self, void* edx) {
    NoteAfter(1);
    g_afterReset(self, edx);
}
void LogAfter() {
    Log("rollback test: afterimage turn-on (0x22F610) / reset (0x22C240) calls:");
    if (!g_numAfter) Log("    none");
    for (int i = 0; i < g_numAfter; ++i) {
        const AfterSite& s = g_after[i];
        Log("    %-8s %6u x  from 0x%06X (then 0x%06X)  %s, %s", s.fn ? "reset" : "turn-on", s.count, s.caller,
            s.caller2, s.inStep ? "inside the step" : "BETWEEN FRAMES", s.resim ? "re-simulation" : "live");
    }
}

void RollbackInstall(const wchar_t* iniPath) {
    HookGame(0x092400, &Hook_AppLate, &g_appLate, "GameApp::v8 (per-frame object update)");
    InstallModeHook();
    g_replayLate = GetPrivateProfileIntW(L"rollback", L"replay_late", 1, iniPath) != 0;
    Log("rollback: re-simulation %s GameApp::v8 after each replayed step (replay_late=%d)",
        g_replayLate ? "runs" : "skips", g_replayLate ? 1 : 0);
    HookGame(0x22F610, &Hook_AfterOn, &g_afterOn, "afterimage turn-on");
    HookGame(0x22C240, &Hook_AfterReset, &g_afterReset, "afterimage reset");
    g_renderRngAlways = GetPrivateProfileIntW(L"rollback", L"render_rng", 1, iniPath) != 0;
    g_autoTest = GetPrivateProfileIntW(L"rollback", L"auto_test", 1, iniPath) != 0;
    g_diag = GetPrivateProfileIntW(L"rollback", L"diagnostics", 0, iniPath) != 0;
    Log("rollback: test diagnostics %s (diagnostics=%d)", g_diag ? "on" : "off", g_diag ? 1 : 0);
    if (g_autoTest) Log("rollback: the F12 test starts automatically in every fight (auto_test=1)");
    Log("rollback: drawing-side random numbers use a private copy %s",
        g_renderRngAlways ? "in every fight" : "only during the F12 test");
    HookGame(0x2364A0, &Hook_EffectCtor, &g_effectCtor, "LEffect ctor");
    HookGame(0x236690, &Hook_EffectDtor, &g_effectDtor, "LEffect dtor");
}

void RollbackToggle() { g_requestToggle = true; }
int RollbackFramePhase() { return g_phase; }
int RollbackTakeFramesThisFrame() {
    int n = g_rolledThisFrame;
    g_rolledThisFrame = 0;
    return n;
}
unsigned RollbackCurrentFrame() { return g_frame; }
bool RollbackInResim() { return g_inResim; }
bool RollbackActive() { return g_active; }

void RollbackOnFrame() {
    void* battle = BattleCurrent();
    if (battle != g_loggedBattle) {
        if (g_loggedBattle && g_renderRngAlways)
            Log("rollback: fight over - %ld drawing-side random-number calls used the private copy", g_redirected);
        if (g_loggedBattle) AudioProbeReport("fight");
        g_loggedBattle = battle;
        g_redirected = 0;
    }
    // [rollback] auto_test=1: start the test by itself 1 s into every fight
    // (once per fight; F12 still stops it).
    bool autoStart = false;
    if (g_autoTest && !g_active && battle && battle != g_autoStartedFor && BattleFrameCount() >= 60) {
        g_autoStartedFor = battle;
        autoStart = true;
        Log("rollback test: starting automatically (auto_test=1)");
    }
    if (g_requestToggle || autoStart) {
        g_requestToggle = false;
        if (g_active) {
            Stop("F12");
        } else if (!BattleCurrent()) {
            Log("rollback test: start a battle first");
        } else {
            g_autoStartedFor = battle;  // a manual start counts too
            QueryPerformanceFrequency(&g_freq);
            memset(g_hist, 0, sizeof(g_hist));
            memset(g_breakdown, 0, sizeof(g_breakdown));
            g_frame = 0;
            g_saveSum = g_saveMax = 0;
            g_saveCount = 0;
            g_rollbacks = g_checked = g_mismatch = g_dumps = 0;
            g_totalOverflow = g_totalOutside = g_totalUnused = g_totalExtra = 0;
            g_numOutside = 0;
            g_numClockSites = 0;
            g_numAfter = 0;
            Snap2DiagReset();
            g_mainTid = GetCurrentThreadId();
            g_effectEvN = 0;
            AcquireSRWLockExclusive(&g_shadowLock);
            g_numShadows = 0;
            ReleaseSRWLockExclusive(&g_shadowLock);
            g_redirected = 0;
            TexBackupEnable(false);
            BufBackupEnable(false);
            g_active = true;
            Log("rollback test: started - save every frame (ring %d), roll back %d frames every %d frames; silent",
                kRing, kBack, kEvery);
            BeepAsync(1000, 80, 1);
        }
    }
    if (g_active && !BattleCurrent()) Stop("battle ended");
    if (g_active && g_saveCount >= 300) {
        double n = g_saveCount;
        Log("rollback test: frame %u - per-frame save avg %.2f ms (max %.2f): audio %.2f, task gate %.2f, copy+suspend "
            "%.2f, GL %.2f, prep %.2f | rollbacks %d, checked %d, RNG mismatches %d | %ld render-side RNG calls on %d "
            "private copies",
            g_frame, g_saveSum / n, g_saveMax, g_breakdown[0] / n, g_breakdown[1] / n, g_breakdown[2] / n,
            g_breakdown[3] / n, g_breakdown[4] / n, g_rollbacks, g_checked, g_mismatch, g_redirected, g_numShadows);
        SaveStateLogCopyBreakdown();
        g_saveSum = g_saveMax = 0;
        g_saveCount = 0;
        memset(g_breakdown, 0, sizeof(g_breakdown));
    }
}

// Battle step while the test runs: the step itself plus the RNG check. Frames,
// saves and re-simulation are driven one level up, by the GameApp::v7 hook.
int RollbackFrame(void* battle) { return Step(battle); }

// ---- the rollback unit: GameApp::v7 (+ v8) --------------------------------------------
// GameApp::v7 (0x091720) is the per-frame mode update. Besides the battle
// step it calls 0x099AB0, 0x099650, two objects' vfunc 5 and 0x1979F0 every
// frame, and v8 (0x092400) follows it. Driving saves and re-simulation from
// the battle step left all of that out of every replayed frame. A frame is
// now: [input latch] save, v7 (with the battle step), v8.
using ModeUpdateFn = void(__fastcall*)(void* self, void* edx);
ModeUpdateFn g_modeUpdate = nullptr;

// Runs one frame's v7 (resim: v8 too, as appUpdate would) and advances g_frame.
void RunFrame(void* app, bool resim) {
    g_inResim = resim;
    g_phase = 1;
    g_modeUpdate(app, nullptr);
    g_phase = 0;
    g_inResim = false;
    ++g_frame;
    if (resim) ReplayLate(g_frame - 1);
}

void RollbackModeUpdate(void* app) {
    unsigned n = g_frame;
    RingTimes st;
    if (!Save(&st)) {
        Stop("save failed (task busy or not in battle)");
        g_modeUpdate(app, nullptr);
        return;
    }
    if (st.baseline) Log("rollback test: baseline taken at frame %u", n);

    if (n >= (unsigned)kBack && n % kEvery == 0 && n >= (unsigned)kEvery) {
        LARGE_INTEGER a, b, c, d;
        QueryPerformanceCounter(&a);
        RingTimes lt;
        if (!SaveStateRingLoad(kBack, &lt)) {
            Stop("load failed");
            RunFrame(app, false);
            return;
        }
        QueryPerformanceCounter(&b);
        // Re-simulate frames n-7 .. n-1 (state restored = before frame n-7's v7).
        g_frame = n - kBack;
        g_battleFinished = false;
        double saveMs = 0;
        for (int i = 0; i < kBack; ++i) {
            if (i > 0) {
                ReplayLatch(g_frame);
                LARGE_INTEGER s0, s1;
                QueryPerformanceCounter(&s0);
                if (!SaveStateRingSave(kRing, nullptr)) {
                    Stop("save during resimulation failed");
                    break;
                }
                QueryPerformanceCounter(&s1);
                saveMs += Ms(s0, s1);
            }
            RunFrame(app, true);
            if (g_battleFinished) {
                Stop("battle ended during resimulation");
                return;
            }
        }
        QueryPerformanceCounter(&c);
        g_rolledThisFrame += kBack;  // overlay graph
        AudioRollbackDone();  // stop sounds the corrected frames never started
        // Back at frame n: its latch (recorded live this frame) and save.
        ReplayLatch(n);
        SaveStateRingSave(kRing, nullptr);
        QueryPerformanceCounter(&d);
        ++g_rollbacks;
        if (g_rollbacks <= 20 || g_rollbacks % 10 == 0)
            Log("rollback test: rollback #%d at frame %u - load %.2f ms (%u pages, %d sounds stopped), resim %d frames "
                "%.2f ms (of which saves %.2f ms), final save %.2f ms; total %.2f ms",
                g_rollbacks, n, Ms(a, b), lt.pages, lt.sounds, kBack, Ms(b, c), saveMs, Ms(c, d), Ms(a, d));
    }
    RunFrame(app, false);
}

void __fastcall Hook_ModeUpdate(void* self, void* edx) {
    if (g_active && BattleCurrent()) {
        RollbackModeUpdate(self);
        return;
    }
    g_phase = 1;
    g_modeUpdate(self, edx);
    g_phase = 0;
}

void InstallModeHook() {
    HookGame(0x091720, &Hook_ModeUpdate, &g_modeUpdate, "GameApp::v7 (mode update: the rollback unit)");
}

bool RollbackPop(void* queue, void* out, bool (*realPop)(void* queue, void* out), bool* ret) {
    if (!g_active) return false;
    if (g_injecting) {
        // Resimulation: hand back the pops recorded for this frame, in order;
        // the real queue is left alone (its events belong to future frames).
        // Each recorded pop is handed out once, matched by queue, in recording
        // order per queue (the latch may visit the input objects in any order).
        FrameRec& rec = Rec(g_injectFrame);
        for (int i = 0; i < rec.numPops; ++i) {
            Pop& p = rec.pops[i];
            if (p.used || p.queue != queue) continue;
            p.used = true;
            if (p.ok) memcpy(out, p.data, kStateBytes);
            *ret = p.ok;
            return true;
        }
        ++rec.replayExtra;
        *ret = false;
        return true;
    }
    // Live: pop for real and record it under the frame about to be stepped.
    bool r = realPop(queue, out);
    FrameRec& rec = Rec(g_frame);
    if (rec.frame != g_frame) {
        rec.frame = g_frame;
        rec.numPops = 0;
        rec.overflow = rec.outsideLatch = 0;
    }
    if (!BattleInLatch()) {
        ++rec.outsideLatch;
        ++g_totalOutside;
        if (g_diag) NoteOutsidePop(queue, r);
    }
    if (rec.numPops >= kMaxPops) {
        ++rec.overflow;
        ++g_totalOverflow;
    } else {
        Pop& p = rec.pops[rec.numPops++];
        p.queue = queue;
        p.ok = r;
        p.used = false;
        if (r) memcpy(p.data, out, kStateBytes);
    }
    *ret = r;
    return true;
}

void RollbackNoteRng(int slot, unsigned ret, unsigned state, unsigned callerEsi) {
    if (!g_active || !BattleInStep()) return;
    if (g_rngCalls < (unsigned)kMaxCalls) {
        // Second game return address: skip mod frames and the first game frame (`ret`).
        uint32_t ret2 = 0;
        void* frames[12] = {};
        USHORT got = g_diag ? RtlCaptureStackBackTrace(0, 12, frames, nullptr) : 0;
        static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        bool seen = false;
        for (int i = 0; i < got; ++i) {
            uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
            if (a < base || a >= base + 0x800000) continue;
            if ((uint32_t)(a - base) == ret && !seen) {
                seen = true;
                continue;
            }
            if (seen) {
                ret2 = (uint32_t)(a - base);
                break;
            }
        }
        g_calls[g_rngCalls] = {(uint8_t)slot, ret, state, callerEsi, VtableRva(callerEsi), ret2};
    }
    uint32_t h = g_rngHash;
    h = (h ^ (uint32_t)slot) * 16777619u;
    h = (h ^ ret) * 16777619u;
    h = (h ^ state) * 16777619u;
    g_rngHash = h;
    ++g_rngCalls;
}

void RollbackNoteClock(int api, unsigned caller) {
    if (!g_diag || !g_active || !BattleInStep() || GetCurrentThreadId() != g_mainTid) return;
    if (g_numClocks < (unsigned)kMaxClocks) g_clocks[g_numClocks] = {(uint8_t)api, caller};
    ++g_numClocks;
    int i = 0;
    for (; i < g_numClockSites; ++i)
        if (g_clockSites[i].caller == caller && g_clockSites[i].api == api) break;
    if (i == g_numClockSites && g_numClockSites < 32) g_clockSites[g_numClockSites++] = {caller, (uint8_t)api, 0, 0};
    if (i < 32) ++(g_inResim ? g_clockSites[i].resim : g_clockSites[i].live);
}

uintptr_t RollbackRngRedirect(uintptr_t obj) {
    if (!obj || BattleInStep()) return 0;
    // During F12, and (render_rng=1) in every fight: netplay needs the fight's
    // random numbers to be independent of what each player's screen draws.
    // Outside fights (menus, character select) the game's own generator is used.
    void* battle = g_active || g_renderRngAlways ? BattleCurrent() : nullptr;
    if (!battle) return 0;
    uintptr_t lo = reinterpret_cast<uintptr_t>(&g_shadow[0]);
    uintptr_t hi = reinterpret_cast<uintptr_t>(&g_shadow[kShadows]);
    if (obj >= lo && obj < hi) return 0;  // nested virtual call on a copy
    uintptr_t found = 0;
    AcquireSRWLockExclusive(&g_shadowLock);
    if (battle != g_shadowBattle) {  // new fight: fresh copies
        g_shadowBattle = battle;
        g_numShadows = 0;
    }
    for (int i = 0; i < g_numShadows; ++i)
        if (g_shadow[i].real == obj) {
            found = reinterpret_cast<uintptr_t>(g_shadow[i].obj);
            break;
        }
    if (!found && g_numShadows < kShadows) {
        Shadow& sh = g_shadow[g_numShadows];
        memcpy(sh.obj, reinterpret_cast<void*>(obj), sizeof(sh.obj));
        sh.obj[1] ^= 0x9E3779B9u;  // decorrelate from the sim stream
        if (!(sh.obj[1] | sh.obj[2] | sh.obj[3] | sh.obj[4])) sh.obj[1] = 1;
        sh.real = obj;
        ++g_numShadows;
        found = reinterpret_cast<uintptr_t>(sh.obj);
    }
    ReleaseSRWLockExclusive(&g_shadowLock);
    if (found) InterlockedIncrement(&g_redirected);
    return found;
}

}  // namespace mod
