#include "rollback.h"

#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "arena.h"
#include "audio.h"
#include "battle.h"
#include "crashlog.h"
#include "frameprof.h"
#include "bufbackup.h"
#include "hooks.h"
#include "log.h"
#include "netplay.h"
#include "pacing.h"
#include "savestate.h"
#include "snap2.h"
#include "texbackup.h"

namespace mod {
void LogAfter();         // afterimage trace (defined below)
void InstallModeHook();  // GameApp::v7 hook (defined below)
void DumpNetEvents();  // netplay crash forensics (defined below)
void CaptureCharObjects(unsigned callsSeen);  // character fingerprint (defined below)
void AppendCharTrace(unsigned frame);
uint32_t CharFingerprint(unsigned frame);
void InstallRangeHook();  // desync dumps (defined below)
extern int g_numSoundRng;  // private sound-pick generators (defined below)
namespace {

constexpr int kRing = 8;       // reachable saves
constexpr int kBack = 7;       // frames re-simulated per rollback
constexpr int kEvery = 60;     // frames between rollbacks
constexpr int kHist = 32;      // per-frame history slots (>= kRing; netplay desync dumps reach ~20 back)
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
    uint32_t obj;             // generator object: RVA if inside game.exe (.data), else its address
    uint32_t chain[4];        // further game return addresses (netplay desync hunting)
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
bool g_netActive = false;       // netplay session drives this fight (rollback.cpp NetModeUpdate)
void* g_netBattle = nullptr;    // fight the netplay session was started for (or refused)
bool g_netStalled = false;      // this presented frame was a stall (no game frame ran)
bool g_netStallThisFrame = false;  // inside the frozen mode update of a stall
constexpr uint32_t kUpdateMaskGlobal = 0x61F78C;  // object update mask (game's netplay stall: 0xFF000002)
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
float g_lastLateArg = 1.0f;  // argument of the latest live v8 (netplay catch-up frames reuse it)
// Re-simulated frame cost, summed until RollbackLogResimProfile (netplay stats).
double g_rsV7 = 0, g_rsStep = 0, g_rsV8 = 0, g_rsLatch = 0, g_rsSave = 0, g_rsLoad = 0;
unsigned g_rsN = 0, g_rsLoads = 0;

void FrozenLateUpdate(void* app, float arg);  // defined below
void ReseedShadows(unsigned frame);

void __fastcall Hook_AppLate(void* self, void* edx, float arg) {
    if (g_netStalled) {  // netplay freeze: no game frame ran - only keep the draw lists valid
        FrozenLateUpdate(self, arg);
        return;
    }
    if (g_netActive && g_frame > 0) ReseedShadows(g_frame - 1);  // v8 of the frame that just ran
    g_phase = 2;
    g_lastLateArg = arg;
    LONGLONG t0 = FrameProfNow();
    g_appLate(self, edx, arg);
    FrameProfAdd(kProfObjUpdate, t0);
    g_phase = 0;
    if (!(g_active || g_netActive) || g_frame == 0) return;
    FrameRec& rec = Rec(g_frame - 1);  // the step that just ran (live)
    if (rec.frame != g_frame - 1) return;
    rec.haveLate = true;
    rec.lateArg = arg;
    g_appSelf = self;
    if (g_diag) Snap2DiagStepEnd();  // next save reports pages written outside step + v8
}

// The three render managers' per-frame update (0x2CE1D0, thiscall(mgr) with
// the frame time in xmm1, plain ret), called from GameApp::v8 (0x09270E..):
// scene-root update (vfunc 0x84) and draw-list rebuild (vfunc 0x68). Drawing
// work, about half of v8's cost; re-simulated frames are never drawn, so it is
// skipped there ([rollback] resim_render_update=0). The naked thunk keeps
// xmm1 untouched.
void* g_renderUpdate = nullptr;
volatile LONG g_skipRenderUpdate = 0;
bool g_resimRenderUpdate = false;  // [rollback] resim_render_update
unsigned g_renderUpdatesSkipped = 0;

__declspec(naked) void Thunk_RenderUpdate() {
    __asm {
        cmp g_skipRenderUpdate, 0
        jne skip
        jmp g_renderUpdate
    skip:
        inc g_renderUpdatesSkipped
        ret
    }
}

// Calls the original render manager update: thiscall(mgr), frame time in xmm1.
__declspec(naked) void __stdcall CallRenderUpdate(void* mgr, float dt) {
    __asm {
        mov ecx, [esp + 4]
        movss xmm1, [esp + 8]
        call g_renderUpdate
        ret 8
    }
}

// Netplay freeze (stall / time-sync wait): v8 must not advance any object
// (their late update feeds the next battle step, and only one game froze),
// but the draw lists must stay valid: only the three render managers run,
// as v8 itself calls them (0x092703: [0x5F8158], [0x5F8154], [0x5F8150],
// with dt = arg * [app+0x684]).
void FrozenLateUpdate(void* app, float arg) {
    float dt = arg * *reinterpret_cast<float*>(static_cast<uint8_t*>(app) + 0x684);
    const uint32_t mgrs[3] = {0x5F8158, 0x5F8154, 0x5F8150};
    for (uint32_t rva : mgrs) {
        void* mgr = *static_cast<void**>(GameRva(rva));
        if (mgr) CallRenderUpdate(mgr, dt);
    }
}

// Netplay: the random numbers v8 draws (outside the battle step) come from the
// private generator copies, and some of them feed the fight (afterimage jitter
// is read by the next battle step). Those copies also serve drawing, which
// differs between the two games - so before each frame's v8 they are reset to
// a value made from the frame number and the generator they mirror.
void ReseedShadows(unsigned frame) {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    AcquireSRWLockExclusive(&g_shadowLock);
    for (int i = 0; i < g_numShadows; ++i) {
        uint64_t x = (uint64_t)frame * 0x9E3779B97F4A7C15ull ^ (uint64_t)(g_shadow[i].real - base) * 0xBF58476D1CE4E5B9ull;
        for (int k = 1; k <= 4; ++k) {
            x += 0x9E3779B97F4A7C15ull;
            uint64_t z = x;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            z ^= z >> 31;
            g_shadow[i].obj[k] = (uint32_t)z | 1u;  // xorshift128 state must not be all zero
        }
    }
    ReleaseSRWLockExclusive(&g_shadowLock);
}

void ReplayLate(unsigned frame) {
    const FrameRec& rec = Rec(frame);
    if (!g_replayLate || !g_appSelf || rec.frame != frame || !rec.haveLate) return;
    g_inResim = true;
    g_phase = 2;
    if (g_netActive) ReseedShadows(frame);
    if (!g_resimRenderUpdate) g_skipRenderUpdate = 1;
    g_appLate(g_appSelf, nullptr, rec.lateArg);
    g_skipRenderUpdate = 0;
    g_phase = 0;
    g_inResim = false;
}

// One battle step with RNG fingerprinting, for frame g_frame (the v7 driver
// below sets g_frame and g_inResim). Original run: store; resim: compare.
int Step(void* battle) {
    // Stalled / time-sync frame: not a game frame. The battle step must not run
    // at all - under the freeze mask it still drew fight random numbers
    // (0x22F30C, twice a frame): the side that waited at the start of the
    // fight desynced. Returning 0 = "still running", as the F6 pause does.
    if (g_netStallThisFrame) return 0;
    bool resim = g_inResim;
    g_rngHash = 2166136261u;
    g_rngCalls = 0;
    g_numClocks = 0;
    LONGLONG st0 = FrameProfNow();
    int r = BattleRawStep(battle);
    if (resim) g_rsStep += 1000.0 * double(FrameProfNow() - st0) / double(g_frameProfFreq.QuadPart);
    if (r == 1) g_battleFinished = true;
    // Netplay: a re-simulated step that finishes the fight must not tear the
    // battle mode down in the middle of a rollback (the caller at 0x091A8E
    // does that on 1) - that crashed at match end. Report "running"; the
    // rollback stops netplay, and the next live step finishes the fight.
    if (r == 1 && resim && g_netActive) return 0;
    // Netplay sync check: this frame's random draws (count + running hash of
    // the generator states) - equal on both machines while they agree.
    if (g_netActive) {
        if (g_frame >= 20) CaptureCharObjects(g_rngCalls);
        CharFingerprint(g_frame);  // fills the snapshot ring (the hash itself isn't comparable: heap layouts differ)
        NetplayNoteChecksum(g_frame, g_rngHash ^ (g_rngCalls * 0x9E3779B1u), 0);
        // Offline diffing: a snapshot every 60 frames (live run only; re-runs overwrite the ring slot
        // but the file of a frame is written when it is first run live - good enough with confirmed input).
        if (!resim && g_frame % 60 == 20) RollbackWriteCharDump(g_frame);  // no-op until the characters are known
        if (!resim) AppendCharTrace(g_frame);  // every frame of the first 30 s into one file
    }
    // Desync hunting: the first frames' random draws, to line up the two games' logs.
    if (g_netActive && !resim && g_frame < 30) {
        char line[400] = "";
        unsigned m = g_rngCalls < 6 ? g_rngCalls : 6;
        for (unsigned i = 0; i < m && i < (unsigned)kMaxCalls; ++i)
            wsprintfA(line + lstrlenA(line), " %u:%06X:%08X", g_calls[i].slot, g_calls[i].ret, g_calls[i].state);
        Log("netplay: frame %u random draws %u, hash %08X, first:%s", g_frame, g_rngCalls, g_rngHash, line);
    }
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
    } else if (g_netActive) {
        // Netplay re-simulation runs with corrected inputs: different random
        // numbers are expected, so this frame's fingerprint is replaced.
        rec.frame = g_frame;
        rec.rngHash = g_rngHash;
        rec.rngCalls = g_rngCalls;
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
    CrashLogSetExtra(&DumpNetEvents);
    HookGame(0x092400, &Hook_AppLate, &g_appLate, "GameApp::v8 (per-frame object update)");
    InstallModeHook();
    g_replayLate = GetPrivateProfileIntW(L"rollback", L"replay_late", 1, iniPath) != 0;
    g_resimRenderUpdate = GetPrivateProfileIntW(L"rollback", L"resim_render_update", 0, iniPath) != 0;
    HookGame(0x2CE1D0, reinterpret_cast<void*>(&Thunk_RenderUpdate), &g_renderUpdate, "render manager update");
    Log("rollback: re-simulated frames %s the render managers' update (resim_render_update=%d)",
        g_resimRenderUpdate ? "run" : "skip", g_resimRenderUpdate ? 1 : 0);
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
    InstallRangeHook();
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
bool RollbackActive() { return g_active || g_netActive; }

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
    if (g_netActive && !battle) {
        g_netActive = false;
        NetplayEndFight("battle ended");
        TexBackupEnable(true);
        BufBackupEnable(true);
    }
    if (g_autoTest && !NetplayEnabled() && !g_active && battle && battle != g_autoStartedFor &&
        BattleFrameCount() >= 60) {
        g_autoStartedFor = battle;
        autoStart = true;
        Log("rollback test: starting automatically (auto_test=1)");
    }
    if (g_requestToggle && NetplayEnabled()) {
        g_requestToggle = false;
        Log("rollback test: F12 ignored - [netplay] mode is on");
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
    LONGLONG t0 = FrameProfNow();
    g_modeUpdate(app, nullptr);
    LONGLONG t1 = FrameProfNow();
    g_phase = 0;
    g_inResim = false;
    ++g_frame;
    if (resim) {
        ReplayLate(g_frame - 1);
        LONGLONG t2 = FrameProfNow();
        double f = 1000.0 / double(g_frameProfFreq.QuadPart);
        g_rsV7 += double(t1 - t0) * f;
        g_rsV8 += double(t2 - t1) * f;
        ++g_rsN;
    }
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
        if (kBack > g_rolledThisFrame) g_rolledThisFrame = kBack;  // overlay graph: deepest rollback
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

// ---- netplay driver ------------------------------------------------------------------------
// A netplay frame: [poll -> rollback if a remote input was mispredicted]
// save, input latch (netplay inputs), v7, v8. The game's own latch in
// appUpdate is skipped in netplay fights (battle.cpp), so each save is taken
// before its frame's latch and a rollback can re-run the latch with the
// corrected input.
void NetLatch(unsigned f) {
    void* players[2] = {NetplayLocalInput(), NetplayRemoteInput()};
    NetplaySetLatchFrame((int)f);
    BattleLatchInputs(players, 2);
    NetplaySetLatchFrame(-1);
}

// Frames of the reachable ring saves, oldest first (netplay saves only some
// frames, so "n saves back" is no longer "n frames back").
unsigned g_netSavedFrames[kRing];
int g_numNetSaved = 0;
unsigned g_rewindFrom = 0;  // frame the last NetRewind restarted from

// Last netplay events, written to the log if the game dies (crash forensics).
struct NetEvent {
    char type;  // R rollback, S stall, C catch-up, V live frame saved, N live frame not saved, X resim save
    unsigned n, target, from;
    int back, ringList, snapSaves;
    DWORD tick;
};
constexpr int kNetEvents = 256;
NetEvent g_netEv[kNetEvents];
unsigned g_netEvN = 0;

void NetEv(char type, unsigned n, unsigned target = 0, unsigned from = 0, int back = 0) {
    NetEvent& e = g_netEv[g_netEvN++ % kNetEvents];
    e = {type, n, target, from, back, g_numNetSaved, Snap2Saves(), GetTickCount()};
}

void DumpNetEvents() {
    if (!g_netEvN) return;
    Log("  last netplay events (oldest first; ring = saves the driver tracks, snap2 = saves snap2 holds):");
    unsigned first = g_netEvN > kNetEvents ? g_netEvN - kNetEvents : 0;
    for (unsigned i = first; i < g_netEvN; ++i) {
        const NetEvent& e = g_netEv[i % kNetEvents];
        Log("    %c frame %u  target %u  from %u  back %d  ring %d  snap2 %d  t=%lu", e.type, e.n, e.target, e.from,
            e.back, e.ringList, e.snapSaves, e.tick);
    }
}

void NetNoteSaved(unsigned f) {
    if (g_numNetSaved == kRing) {
        memmove(g_netSavedFrames, g_netSavedFrames + 1, (kRing - 1) * sizeof(unsigned));
        --g_numNetSaved;
    }
    g_netSavedFrames[g_numNetSaved++] = f;
}

// Saves back from the latest to the latest save of a frame <= f (its frame in
// *saved), or -1 if there is none. Any save at or before the first
// mispredicted frame holds correct state; an earlier one just means a few
// more frames to re-run.
int NetSavesBackTo(unsigned f, unsigned* saved) {
    for (int i = g_numNetSaved - 1; i >= 0; --i) {
        if (g_netSavedFrames[i] <= f) {
            *saved = g_netSavedFrames[i];
            return g_numNetSaved - 1 - i;
        }
    }
    return -1;
}

// Live frame f will be latched with a predicted remote input: it may become
// a rollback target.
bool NetNeedsSave(unsigned f) { return (int)f > NetplayConfirmedFrame(); }

// Re-simulation saves only the first frame still waiting for its remote
// input. Remote inputs arrive in order, so the next misprediction is almost
// always at or after that frame, and rolling back to it is never wrong. A
// save costs ~1.3 ms against ~1 ms for re-running a frame, so saving every
// unconfirmed re-simulated frame made deep rollbacks the slowest frames.
bool NetResimNeedsSave(unsigned f) { return (int)f == NetplayConfirmedFrame() + 1; }

void NetStop(const char* why);

// Loads the latest save at or before frame `target` and re-simulates up to
// (not including) frame `upTo`. Returns false if netplay had to stop.
bool NetRewind(void* app, unsigned target, unsigned upTo, const char* why) {
    unsigned from = 0;
    int back = NetSavesBackTo(target, &from);
    RingTimes lt;
    LONGLONG ld0 = FrameProfNow();
    bool loaded = back >= 0 && SaveStateRingLoad(back, &lt);
    g_rsLoad += 1000.0 * double(FrameProfNow() - ld0) / double(g_frameProfFreq.QuadPart);
    ++g_rsLoads;
    if (!loaded) {
        Log("netplay: %s - going back to frame %u from %u not possible (%s); netplay stops, the fight goes on DESYNCED",
            why, target, upTo, back < 0 ? "no save at or before that frame" : "load failed");
        NetStop("rewind failed");
        return false;
    }
    g_numNetSaved -= back;  // the loaded save is the latest again
    NetEv(why[0] == 's' ? 'S' : 'R', upTo, target, from, back);
    g_frame = from;
    g_rewindFrom = from;
    g_battleFinished = false;
    double ms = 1000.0 / double(g_frameProfFreq.QuadPart);
    for (unsigned f = from; f < upTo; ++f) {
        if (f > from && NetResimNeedsSave(f)) {
            LONGLONG s0 = FrameProfNow();
            if (!SaveStateRingSave(kRing, nullptr)) {
                NetStop("save during re-simulation failed");
                return false;
            }
            g_rsSave += double(FrameProfNow() - s0) * ms;
            NetNoteSaved(f);
            NetEv('X', f);
        }
        LONGLONG l0 = FrameProfNow();
        NetLatch(f);
        g_rsLatch += double(FrameProfNow() - l0) * ms;
        RunFrame(app, true);
        if (g_battleFinished) {
            NetStop("battle ended during re-simulation");
            return false;
        }
    }
    return true;
}

void NetStop(const char* why) {
    if (!g_netActive) return;
    g_netActive = false;
    NetplayEndFight(why);
    SaveStateSetGateTimeout(50);
    TexBackupEnable(true);
    BufBackupEnable(true);
}

void NetModeUpdate(void* app) {
    void* battle = BattleCurrent();
    if (battle != g_netBattle) {
        NetStop("new fight");
        g_netBattle = battle;
        if (NetplayBeginFight()) {
            QueryPerformanceFrequency(&g_freq);
            memset(g_hist, 0, sizeof(g_hist));
            g_frame = 0;
            g_rolledThisFrame = 0;
            g_numNetSaved = 0;
            g_numSoundRng = 0;  // fresh private sound-pick generators per fight
            TexBackupEnable(false);
            BufBackupEnable(false);
            // Round ends load data on worker threads: wait for their tasks
            // rather than refuse the save (that ended netplay for the fight).
            SaveStateSetGateTimeout(500);
            g_netActive = true;
        }
    }
    if (!g_netActive) {
        g_phase = 1;
        g_modeUpdate(app, nullptr);
        g_phase = 0;
        return;
    }

    LARGE_INTEGER frameStart;
    QueryPerformanceCounter(&frameStart);
    struct FrameTimer {  // per-frame cost of the netplay driver, for the stats line
        LARGE_INTEGER start;
        ~FrameTimer() {
            LARGE_INTEGER end;
            QueryPerformanceCounter(&end);
            NetplayNoteFrameWork(Ms(start, end));
        }
    } timer{frameStart};

    unsigned n = g_frame;
    int m = NetplayPoll(n);
    if (m >= 0) {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        if (!NetRewind(app, (unsigned)m, n, "rollback")) {
            if (!g_netActive && !g_battleFinished) RunFrame(app, false);
            return;
        }
        unsigned depth = n - g_rewindFrom;
        static unsigned s_logged = 0;
        if (s_logged++ < 30)
            Log("netplay: rollback at frame %u: mispredicted from frame %u, re-ran from frame %u (%u frames)", n,
                (unsigned)m, g_rewindFrom, depth);
        AudioRollbackDone();
        QueryPerformanceCounter(&b);
        if (int kept = SaveStateTrackedLocksKept()) {
            static unsigned s_keptLogs = 0;
            if (s_keptLogs++ < 20)
                Log("netplay: rollback at frame %u kept %d locks held by other threads live", n, kept);
        }
        // Overlay graph: the deepest rollback since the last presented frame
        // (two game frames can run before one present; summing showed 12).
        if ((int)depth > g_rolledThisFrame) g_rolledThisFrame = (int)depth;
        NetplayNoteRollback((int)depth, Ms(a, b));
    }

    bool syncWait = false;
    if (NetplayCanAdvance(n) && NetplayShouldWait(n)) syncWait = true;  // time sync: let the other side catch up
    if (syncWait || !NetplayCanAdvance(n)) {
        // Stall (or time-sync wait): frame n doesn't run this time.
        if (!syncWait) NetplayNoteStall();
        {
            void* inputs[16];
            NetplayPumpInputs(inputs, BattleFrameInputs(inputs, 16));
        }
        static unsigned s_logged = 0;
        if (!syncWait && s_logged++ < 30) Log("netplay: stall at frame %u (waiting for the other side, game frozen)", n);
        // The game's own netplay stall (GameApp::v7 0x0917A6): the mode update
        // runs with the global update mask 0x61F78C = 0xFF000002, which every
        // object tests before updating - everything holds still, the frame is
        // drawn normally (v8 runs as usual), and the fight does not advance.
        // v7 itself resets the mask to 0 at its end (0x0917DC). The earlier
        // stall (reload + re-run the previous frame every frame) crashed after
        // hundreds of loads in a row while waiting for the other game.
        // Masked mode update: still ran the rest of the frame update on one
        // side only (two-game test: desync after one-sided stalls). Now the
        // mode update does not run at all; v8 only refreshes the render
        // managers (FrozenLateUpdate), which keeps the draw lists valid - the
        // part whose absence crashed the very first stall.
        NetEv(syncWait ? 'W' : 'S', n);  // W = time-sync freeze, S = stall
        constexpr bool kStallRunsMaskedUpdate = false;
        if (kStallRunsMaskedUpdate) {
            g_netStallThisFrame = true;
            *static_cast<uint32_t*>(GameRva(kUpdateMaskGlobal)) = 0xFF000002;
            g_phase = 1;
            g_modeUpdate(app, nullptr);
            g_phase = 0;
            *static_cast<uint32_t*>(GameRva(kUpdateMaskGlobal)) = 0;
            g_netStallThisFrame = false;
        }
        g_netStalled = true;  // no catch-up frame on top of a stall; v8 -> render managers only
        return;
    }
    void* inputs[16];
    int numInputs = BattleFrameInputs(inputs, 16);
    NetplayAdvanceLocal(n, inputs, numInputs);
    // Only frames that run on a predicted remote input can be rolled back to;
    // a frame whose remote input is already here needs no save. (Frame 0 is
    // always saved: the first save of a fight is the slow full baseline.)
    if (n == 0 || NetNeedsSave(n)) {
        LARGE_INTEGER s0, s1;
        QueryPerformanceCounter(&s0);
        if (!Save(nullptr)) {
            NetStop("save failed");
            g_phase = 1;
            g_modeUpdate(app, nullptr);
            g_phase = 0;
            return;
        }
        QueryPerformanceCounter(&s1);
        NetNoteSaved(n);
        NetplayNoteSave(true, Ms(s0, s1));
        NetEv('V', n);
    } else {
        NetplayNoteSave(false, 0);
        NetEv('N', n);
    }
    NetLatch(n);
    g_battleFinished = false;
    RunFrame(app, false);
    // The fight just ended (the battle mode is being torn down): nothing may
    // roll back across that.
    if (g_battleFinished) NetStop("fight finished");
}

void __fastcall Hook_ModeUpdate(void* self, void* edx) {
    g_netStalled = false;
    if (NetplayEnabled() && !g_active && BattleCurrent()) {
        LONGLONG t0 = FrameProfNow();
        NetModeUpdate(self);
        // A whole frame behind schedule (a slow rollback frame): run one more
        // game frame now and draw once. The game keeps 60 updates per second;
        // the screen shows one frame twice instead of the fight slowing down.
        if (g_netActive && !g_netStalled && !NetplayTimeSyncSlowing() && BattleCurrent() && PacingFrameBehind()) {
            NetEv('C', g_frame);
            Hook_AppLate(self, nullptr, g_lastLateArg);  // this frame's v8 (appUpdate runs the next one's)
            NetModeUpdate(self);
            PacingConsumeFrame();
            NetplayNoteCatchUp();
        }
        FrameProfAdd(kProfModeUpdate, t0);
        return;
    }
    if (g_netActive) NetStop("left the fight");
    if (!BattleCurrent()) g_netBattle = nullptr;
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

// "Random int in range" helper 0x34F610 (thiscall(rng, a, b), ret 8, 704
// callers): its draw shows up as coming from 0x34F670, so the helper's own
// caller is kept for the desync dumps.
using RangeFn = int(__fastcall*)(void* self, void* edx, int a, int b);
RangeFn g_rangeFn = nullptr;
uint32_t g_rangeCaller = 0;

int __fastcall Hook_Range(void* self, void* edx, int a, int b) {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint32_t prev = g_rangeCaller;
    g_rangeCaller = (uint32_t)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - base);
    int r = g_rangeFn(self, edx, a, b);
    g_rangeCaller = prev;
    return r;
}

// Sound variant pick 0x297B90 (only caller 0x298D21, in the sound-play
// function 0x298B60): chooses one of up to 4 variants of a sound with the
// fight's random generator - but only after the audio system found a free
// channel (0x298CEB -> 0x2F59C0, skipped on -1). Channels free up as sounds
// finish playing in real time, so the fight's random sequence depended on
// audio playback (two-game test: desync). While the pick runs, generator
// calls go to a private copy. Calling convention (ecx, edx, stack args,
// caller cleans up) is kept by swapping only the return address.
void* g_soundPick = nullptr;
volatile LONG g_inSoundPick = 0;
uintptr_t g_soundPickRet = 0;
unsigned g_soundPicksRedirected = 0;
unsigned g_effectDrawsRedirected = 0;
unsigned g_displayDrawsRedirected = 0;

__declspec(naked) void Thunk_SoundPick() {
    __asm {
        pop g_soundPickRet
        inc g_inSoundPick
        call g_soundPick
        dec g_inSoundPick
        push g_soundPickRet
        ret
    }
}

struct SoundRng {
    uintptr_t real;
    uint32_t obj[5];  // RRandomXor32 copy: vtable + xorshift128 state
};
SoundRng g_soundRng[4];
int g_numSoundRng = 0;

uintptr_t SoundRngFor(uintptr_t obj) {
    for (int i = 0; i < g_numSoundRng; ++i)
        if (g_soundRng[i].real == obj) return reinterpret_cast<uintptr_t>(g_soundRng[i].obj);
    if (g_numSoundRng >= 4) return 0;
    SoundRng& s = g_soundRng[g_numSoundRng++];
    s.real = obj;
    memcpy(s.obj, reinterpret_cast<void*>(obj), sizeof(s.obj));
    return reinterpret_cast<uintptr_t>(s.obj);
}

void InstallRangeHook() {
    HookGame(0x34F610, &Hook_Range, &g_rangeFn, "random-in-range helper (desync dumps)");
    HookGame(0x297B90, reinterpret_cast<void*>(&Thunk_SoundPick), &g_soundPick, "sound variant pick (private RNG)");
}

// ---- character fingerprint (netplay desync hunting) --------------------------------------
// The two LCharacter objects (found as the first two objects drawing a random
// number from 0x22F30C in an early frame), hashed every frame over their first
// kCharBytes with every pointer rewritten as region + offset (exe image / each
// heap arena), so the value is comparable between two processes.
constexpr unsigned kCharBytes = 0x2C00;
constexpr int kCharRing = 64;
uintptr_t g_charObj[2] = {};
void* g_charBattle = nullptr;
uint32_t g_charSnap[kCharRing][2][kCharBytes / 4];
unsigned g_charSnapFrame[kCharRing];
Arena g_arenas[8];
int g_numArenas = -1;

uint32_t NormalizePtr(uint32_t v) {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (g_numArenas < 0) g_numArenas = ArenaList(g_arenas, 8);
    if (v >= base && v < base + 0x800000) return 0xE0000000u | (v - (uint32_t)base);
    for (int i = 0; i < g_numArenas; ++i) {
        uintptr_t b = reinterpret_cast<uintptr_t>(g_arenas[i].base);
        if (v >= b && v < b + g_arenas[i].size) return (0xA0000000u + ((uint32_t)i << 26)) | (v - (uint32_t)b);
    }
    return v;
}

void CaptureCharObjects(unsigned callsSeen) {
    void* battle = BattleCurrent();
    if (battle != g_charBattle) {
        g_charBattle = battle;
        g_charObj[0] = g_charObj[1] = 0;
    }
    if (g_charObj[0] || callsSeen < 2) return;
    uintptr_t found[2] = {};
    int n = 0;
    unsigned m = callsSeen < (unsigned)kMaxCalls ? callsSeen : (unsigned)kMaxCalls;
    for (unsigned i = 0; i < m && n < 2; ++i)
        if (g_calls[i].ret == 0x22F30C && g_calls[i].esi) found[n++] = g_calls[i].esi;
    if (n < 2 || found[0] == found[1]) return;
    // Same order in both games: by vtable (the character class), then address offset.
    if (VtableRva(found[0]) > VtableRva(found[1])) {
        uintptr_t t = found[0];
        found[0] = found[1];
        found[1] = t;
    }
    g_charObj[0] = found[0];
    g_charObj[1] = found[1];
    Log("netplay: character objects %08X (vtable %06X) and %08X (vtable %06X) - fingerprinted every frame",
        (unsigned)found[0], VtableRva(found[0]), (unsigned)found[1], VtableRva(found[1]));
}

uint32_t CharFingerprint(unsigned frame) {
    if (!g_charObj[0]) return 0;
    int slot = frame % kCharRing;
    g_charSnapFrame[slot] = frame;
    uint32_t h = 2166136261u;
    for (int c = 0; c < 2; ++c) {
        const uint32_t* p = reinterpret_cast<const uint32_t*>(g_charObj[c]);
        __try {
            for (unsigned i = 0; i < kCharBytes / 4; ++i) {
                uint32_t v = NormalizePtr(p[i]);
                g_charSnap[slot][c][i] = v;
                h = (h ^ v) * 16777619u;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_charObj[0] = g_charObj[1] = 0;
            return 0;
        }
    }
    return h;
}

void RollbackNoteRng(int slot, unsigned ret, unsigned state, unsigned callerEsi, uintptr_t obj) {
    if (!(g_active || g_netActive) || !BattleInStep()) return;
    if (g_rngCalls < (unsigned)kMaxCalls) {
        // Further game return addresses: skip mod frames and the first game frame (`ret`).
        uint32_t ret2 = 0, chain[4] = {};
        int nChain = 0;
        void* frames[16] = {};
        USHORT got = (g_diag || g_netActive) ? RtlCaptureStackBackTrace(0, 16, frames, nullptr) : 0;
        static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        bool seen = false;
        for (int i = 0; i < got; ++i) {
            uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
            if (a < base || a >= base + 0x800000) continue;
            if ((uint32_t)(a - base) == ret && !seen) {
                seen = true;
                continue;
            }
            if (!seen) continue;
            if (!ret2)
                ret2 = (uint32_t)(a - base);
            else if (nChain < 4)
                chain[nChain++] = (uint32_t)(a - base);
            else
                break;
        }
        uint32_t objId = (obj >= base && obj < base + 0x800000) ? (uint32_t)(obj - base) : (uint32_t)obj;
        if (ret == 0x34F670 && g_rangeCaller) ret2 = g_rangeCaller;  // via the range helper: who asked
        RngRec& rr = g_calls[g_rngCalls];
        rr = {(uint8_t)slot, ret, state, callerEsi, VtableRva(callerEsi), ret2, objId, {}};
        memcpy(rr.chain, chain, sizeof(chain));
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

uintptr_t RollbackRngRedirect(uintptr_t obj, uintptr_t callerEsi, uint32_t retRva) {
    // Netplay: the display code's per-frame draw (0x22F30C, LDisplay: the
    // afterimage jitter of characters, stage objects, effects). Display state
    // (the afterimage trail history at char+0x90C..) evolves with drawing,
    // which differs between the two games, so how many of these draws happen
    // differed - and they came from the fight's generator (two-game test:
    // trail byte char+0x916 differed at frame 159, the fight's random sequence
    // a few seconds later). They go to the private generator.
    if (obj && g_netActive && retRva == 0x22F30C) {
        uintptr_t alt = SoundRngFor(obj);
        if (alt) {
            ++g_displayDrawsRedirected;
            return alt;
        }
    }
    if (obj && g_inSoundPick && (g_netActive || g_active)) {
        uintptr_t alt = SoundRngFor(obj);
        if (alt) {
            ++g_soundPicksRedirected;
            return alt;
        }
    }
    // Netplay: visual effect objects (LEffect, vtable 0x55BEF8) draw a random
    // number every frame they exist (from 0x22F30C). An effect the fight is done
    // with lives on until the renderer drops its last reference, so how many
    // frames it keeps drawing depends on drawing - which differs between the
    // two games (two-game test: one more effect draw at frame 761 -> desync).
    // Their draws go to the private generator.
    if (obj && g_netActive && callerEsi && VtableRva(callerEsi) == 0x55BEF8) {
        uintptr_t alt = SoundRngFor(obj);
        if (alt) {
            ++g_effectDrawsRedirected;
            return alt;
        }
    }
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

void RollbackLogResimProfile() {
    if (g_soundPicksRedirected || g_effectDrawsRedirected || g_displayDrawsRedirected)
        Log("  private generator: %u sound variant picks, %u effect-object draws, %u display draws (kept off the "
            "fight's sequence)",
            g_soundPicksRedirected, g_effectDrawsRedirected, g_displayDrawsRedirected);
    g_soundPicksRedirected = g_effectDrawsRedirected = g_displayDrawsRedirected = 0;
    if (!g_rsN && !g_rsLoads) return;
    double n = g_rsN ? g_rsN : 1;
    Log("  re-simulated frames (%u, after %u loads avg %.2f ms): per frame - input latch %.3f, game update v7 %.3f "
        "(of which battle step %.3f), object update v8 %.3f, saves %.3f ms",
        g_rsN, g_rsLoads, g_rsLoads ? g_rsLoad / g_rsLoads : 0.0, g_rsLatch / n, g_rsV7 / n, g_rsStep / n,
        g_rsV8 / n, g_rsSave / n);
    g_renderUpdatesSkipped = 0;
    g_rsV7 = g_rsStep = g_rsV8 = g_rsLatch = g_rsSave = g_rsLoad = 0;
    g_rsN = g_rsLoads = 0;
}

void RollbackDumpFrames(unsigned first, unsigned last) {
    for (unsigned f = first; f <= last; ++f) {
        const FrameRec& rec = Rec(f);
        if (rec.frame != f) {
            Log("  frame %u: no longer in the history", f);
            continue;
        }
        Log("  frame %u: %u draws, hash %08X", f, rec.rngCalls, rec.rngHash);
        unsigned n = rec.rngCalls < (unsigned)kMaxCalls ? rec.rngCalls : (unsigned)kMaxCalls;
        for (unsigned i = 0; i < n; ++i) {
            const RngRec& c = rec.calls[i];
            Log("    #%u slot %u gen %08X state %08X | from %06X < %06X < %06X < %06X < %06X < %06X | esi vt %06X", i,
                c.slot, c.obj, c.state, c.ret, c.ret2, c.chain[0], c.chain[1], c.chain[2], c.chain[3], c.esiVtable);
        }
    }
}

void RollbackDumpEvents() { DumpNetEvents(); }

bool RollbackWriteCharDump(unsigned frame) {
    int slot = frame % kCharRing;
    if (g_charSnapFrame[slot] != frame || !g_charObj[0]) return false;
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (wchar_t* s = wcsrchr(path, L'\\')) wsprintfW(s + 1, L"desync_chars_f%u.bin", frame);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    WriteFile(f, g_charSnap[slot], sizeof(g_charSnap[slot]), &w, nullptr);
    CloseHandle(f);
    Log("netplay: wrote both characters' fingerprinted memory of frame %u to %ls", frame, path);
    return true;
}

// Every live frame's character snapshot (frames 20..1820) appended to
// chars_trace.bin: u32 frame + both characters' fingerprinted memory.
void AppendCharTrace(unsigned frame) {
    static HANDLE s_file = INVALID_HANDLE_VALUE;
    static void* s_battle = nullptr;
    void* battle = BattleCurrent();
    if (battle != s_battle) {
        if (s_file != INVALID_HANDLE_VALUE) CloseHandle(s_file);
        s_file = INVALID_HANDLE_VALUE;
        s_battle = battle;
    }
    int slot = frame % kCharRing;
    if (!g_charObj[0] || g_charSnapFrame[slot] != frame || frame > 1820) return;
    if (s_file == INVALID_HANDLE_VALUE) {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (wchar_t* s = wcsrchr(path, L'\\')) lstrcpyW(s + 1, L"chars_trace.bin");
        s_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (s_file == INVALID_HANDLE_VALUE) return;
        Log("netplay: tracing both characters every frame to %ls", path);
    }
    DWORD w;
    WriteFile(s_file, &frame, 4, &w, nullptr);
    WriteFile(s_file, g_charSnap[slot], sizeof(g_charSnap[slot]), &w, nullptr);
}

}  // namespace mod
