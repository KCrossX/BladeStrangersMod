#include "rollback.h"

#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "allocprof.h"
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
#include "hudprobe.h"
#include "iat.h"
#include "savestate.h"
#include "snap2.h"
#include "texbackup.h"

namespace mod {
void LogAfter();         // afterimage trace (defined below)
void InstallModeHook();  // GameApp::v7 hook (defined below)
void DumpNetEvents();  // netplay crash forensics (defined below)
void CaptureCharObjects(unsigned callsSeen);  // character fingerprint (defined below)
void NoteCharCandidate(uintptr_t obj);
void AppendCharTrace(unsigned frame);
void InvalidateCharSprites();  // after a replay: characters decode their current sprite again (defined below)
void SpriteOnSave(unsigned frame);  // sprite buffers through rollbacks (defined below)
void SpriteOnLoad(unsigned frame);
void SpriteReplayDone();
void FlushPendingFills();  // end of v8, before the draw
void ResetSpriteBuffers();  // sprite buffers back into the snapshot (defined below)
void InstallSpriteSkip();      // replays skip the characters' sprite pixel work (defined below)
void InstallRoundSequenceLog();  // watch_round: logs the round task list (defined below)
void InstallRoundCheckWatch();   // watch_round=3 (defined below)
void LogBattlePhase(void* battle);  // watch_round=3: battle phase changes (defined below)
void InstallSkipWatch();          // watch_round=3: win-pose skip inputs (defined below)
void VoiceTrackSafe(unsigned f);  // win-pose voice in fight frames (defined below)
void VoiceOnLoad(unsigned f);
void VoiceSyncReport();
void InstallVoiceSync();
extern bool g_voiceSync, g_voiceFixed;
void InstallOomRelease();      // Device Heap out of memory: release waiting textures (defined below)
uint32_t CharFingerprint(unsigned frame);
void InstallRangeHook();  // desync dumps (defined below)
extern int g_numSoundRng;  // private sound-pick generators (defined below)
extern unsigned g_picksInFrame;  // sound variant picks in this frame (defined below)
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
int g_frozenUpdate = 4;  // [rollback] frozen_update: 0 render managers only, 1 + masked mode update, 2 + masked object update
// Inside the masked object update of a frozen frame (frozen_update=2). It
// would also reset the characters' afterimage jitter (0x22C240), which the
// next battle step reads to decide whether it draws a fight random number -
// one extra reset made the scripted-freeze replay test diverge (frame 3924:
// no draw where the recording had one). Afterimage calls are skipped there.
bool g_inFrozenLate = false;
unsigned g_frozenAfterSkips = 0;
constexpr uint32_t kUpdateMaskGlobal = 0x61F78C;  // object update mask (game's netplay stall: 0xFF000002)
bool g_requestToggle = false;
unsigned g_frame = 0;      // next sim frame to step
bool g_injecting = false;  // resimulation: pops come from the history
bool g_inResim = false;    // inside a re-simulated frame (GameApp::v7 replay)
int g_saveEvery = 2;       // [netplay] save_every (see NetNeedsSave)
bool g_gcCatchUp = false;    // [rollback] gc_catchup: skipped-draw catch-up of the draw cleanup (off: HUD flicker)
bool g_gcCatchUpAll = true;  // [rollback] gc_catchup_all: skipped-draw catch-up for all four cleanup lists (0 = textures only)
bool g_spriteSkip = true;    // [rollback] sprite_skip: replays skip the characters' sprite pixel fill
bool g_spritePagesOut = true;  // [rollback] sprite_pages_out (see NoteFill)
struct FillRec {  // a sprite decode's inputs (copies; see Thunk_TexFill)
    unsigned id;
    uint8_t desc[0x14];
    uint8_t holder[0x10];
    uint32_t pal[256];
};
constexpr int kBufHist = 6;
struct SpriteBuf {
    uintptr_t p;      // 0 = freed (entries are not reused within a fight: saves refer to them by index)
    size_t bytes;
    int owner;        // character 0 / 1
    unsigned actual;  // id of the decode whose pixels the buffer holds (0 = unknown)
    unsigned wanted;  // id of the decode the game state expects there (0 = unknown)
    FillRec hist[kBufHist];  // its latest decodes, by id % kBufHist
};
constexpr int kMaxSpriteBufs = 256;
SpriteBuf g_spriteBufs[kMaxSpriteBufs];
volatile LONG g_numSpriteBufs = 0;
SRWLOCK g_spriteBufLock = SRWLOCK_INIT;
unsigned g_spriteBufLogs = 0;
bool g_watchRound = false;  // [rollback] watch_round: hardware watch on the round state
int g_watchRoundMode = 1;   // watch_round=2: watch the round task list instead
bool g_frozenHud = false;    // [rollback] frozen_hud: frozen frames also run the battle HUD manager (did not cure the flicker)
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

void __fastcall Hook_AppLateBody(void* self, void* edx, float arg);
// v8 runs right before the frame is drawn: sprite fills a replay skipped and
// no live decode replaced are redone here (FlushPendingFills).
void __fastcall Hook_AppLate(void* self, void* edx, float arg) {
    Hook_AppLateBody(self, edx, arg);
    FlushPendingFills();
}

void __fastcall Hook_AppLateBody(void* self, void* edx, float arg) {
    if (g_netStalled && (g_frozenUpdate == 2 || g_frozenUpdate == 3)) {  // frozen frame: the whole object update under the stall mask
        *static_cast<uint32_t*>(GameRva(kUpdateMaskGlobal)) = 0xFF000002;
        g_inFrozenLate = true;
        g_appLate(self, edx, arg);
        g_inFrozenLate = false;
        *static_cast<uint32_t*>(GameRva(kUpdateMaskGlobal)) = 0;
        return;
    }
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
// Calls fn: thiscall(self), frame time in xmm1, plain ret (the second set of
// managers, 0x2CFA50, called by v8 at 0x09287D..).
__declspec(naked) void __stdcall CallDtFn(void* fn, void* self, float dt) {
    __asm {
        mov ecx, [esp + 8]
        movss xmm1, [esp + 12]
        call dword ptr [esp + 4]
        ret 12
    }
}

// frozen_update=4: the tail of v8 that keeps the HUD drawn, without v8's
// game-object loop (whose objects - afterimages and others - ignore the
// update mask and fed the next battle step on one side only: desyncs):
//  - the updater list [0x5C5074] (next at +0x0C, flags at +0x70, update =
//    vfunc +0x0C (dt on the stack)); v8 runs only entries whose flags match
//    the update mask - here the game's own stall mask 0xFF000002, so only
//    what the game itself updates while stalled;
//  - the second set of managers [0x5F8178] (if its +0xA8 object allows),
//    [0x5F8174], [0x5F8170] (0x2CFA50, thiscall, dt in xmm1).
constexpr uint32_t kStallMask = 0xFF000002;
using UpdaterFn = void(__fastcall*)(void* self, void* edx, float dt);
using Vf0CFn = int(__fastcall*)(void* self, void* edx);
using Vf28Fn = char(__fastcall*)(void* self, void* edx, int arg);
unsigned g_frozenTailUpdaters = 0;
// Which updater types the frozen-frame tail runs (vtable RVA, count), reported
// at the fight's end: the HUD needs some of them, the afterimage must not run.
struct TailType {
    uint32_t vt;
    unsigned n;
};
TailType g_tailTypes[64];
int g_numTailTypes = 0;
void NoteTailType(void* u) {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint32_t vt = (uint32_t)(*reinterpret_cast<uintptr_t*>(u) - base);
    for (int i = 0; i < g_numTailTypes; ++i)
        if (g_tailTypes[i].vt == vt) {
            ++g_tailTypes[i].n;
            return;
        }
    if (g_numTailTypes < 64) g_tailTypes[g_numTailTypes++] = {vt, 1};
}
void LogTailTypes() {
    if (!g_numTailTypes) return;
    char line[1024];
    int len = 0;
    for (int i = 0; i < g_numTailTypes && len < (int)sizeof(line) - 32; ++i)
        len += wsprintfA(line + len, " %06X x%u", g_tailTypes[i].vt, g_tailTypes[i].n);
    Log("rollback: frozen frames ran these updaters (vtable x calls):%s", line);
    g_numTailTypes = 0;
}

void FrozenHudTail(float dt) {
    auto mask = static_cast<uint32_t*>(GameRva(kUpdateMaskGlobal));
    *mask = kStallMask;
    __try {
        auto u = *static_cast<uint8_t**>(GameRva(0x5C5074));
        for (int guard = 0; u && reinterpret_cast<uintptr_t>(u) != 1 && guard < 100000; ++guard) {
            uint8_t* next = *reinterpret_cast<uint8_t**>(u + 0x0C);
            if (*reinterpret_cast<uint32_t*>(u + 0x70) & kStallMask) {
                auto vt = *reinterpret_cast<void***>(u);
                NoteTailType(u);
                reinterpret_cast<UpdaterFn>(vt[3])(u, nullptr, dt);
                ++g_frozenTailUpdaters;
            }
            u = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    *mask = 0;
    void* fn2d = GameRva(0x2CFA50);
    if (auto m = *static_cast<uint8_t**>(GameRva(0x5F8178))) {
        uint8_t* sub = m + 0xA8;
        auto vt = *reinterpret_cast<void***>(sub);
        int v = reinterpret_cast<Vf0CFn>(vt[3])(sub, nullptr);
        if (!reinterpret_cast<Vf28Fn>(vt[10])(sub, nullptr, v)) CallDtFn(fn2d, m, dt);
    }
    if (void* m = *static_cast<void**>(GameRva(0x5F8174))) CallDtFn(fn2d, m, dt);
    if (void* m = *static_cast<void**>(GameRva(0x5F8170))) CallDtFn(fn2d, m, dt);
}

}  // namespace
uintptr_t GuardCharObj(int c);  // g_charObj (defined further down)
namespace {
constexpr unsigned kCharGuardBytes = 0x2C00;  // the character object (kCharBytes)
constexpr unsigned kTrailBegin = 0x900, kTrailEnd = 0x990;
uint8_t g_charGuard[2][kCharGuardBytes];
bool g_charGuarded[2];
struct GuardHit {
    uint16_t off;
    unsigned n;
};
GuardHit g_guardHits[48];
int g_numGuardHits = 0;
unsigned g_trailRestores = 0;

void CharGuardBefore() {
    for (int c = 0; c < 2; ++c) {
        g_charGuarded[c] = false;
        if (!GuardCharObj(c)) continue;
        __try {
            memcpy(g_charGuard[c], reinterpret_cast<void*>(GuardCharObj(c)), kCharGuardBytes);
            g_charGuarded[c] = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}
void NoteGuardHit(unsigned off) {
    off &= ~3u;
    for (int i = 0; i < g_numGuardHits; ++i)
        if (g_guardHits[i].off == off) {
            ++g_guardHits[i].n;
            return;
        }
    if (g_numGuardHits < 48) g_guardHits[g_numGuardHits++] = {(uint16_t)off, 1};
}
void CharGuardAfter() {
    for (int c = 0; c < 2; ++c) {
        if (!g_charGuarded[c]) continue;
        auto p = reinterpret_cast<uint8_t*>(GuardCharObj(c));
        __try {
            if (memcmp(p, g_charGuard[c], kCharGuardBytes) == 0) continue;
            for (unsigned o = 0; o < kCharGuardBytes; o += 4)
                if (memcmp(p + o, g_charGuard[c] + o, 4) != 0) NoteGuardHit(o);
            if (memcmp(p + kTrailBegin, g_charGuard[c] + kTrailBegin, kTrailEnd - kTrailBegin) != 0) {
                memcpy(p + kTrailBegin, g_charGuard[c] + kTrailBegin, kTrailEnd - kTrailBegin);
                ++g_trailRestores;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}
void LogCharGuard() {
    if (g_numGuardHits) {
        char line[1024];
        int len = 0;
        for (int i = 0; i < g_numGuardHits && len < (int)sizeof(line) - 24; ++i)
            len += wsprintfA(line + len, " +%03X x%u", g_guardHits[i].off, g_guardHits[i].n);
        Log("rollback: frozen-frame HUD update changed character bytes (offset x times):%s; trail put back %u times",
            line, g_trailRestores);
    } else {
        Log("rollback: frozen-frame HUD update changed no character bytes");
    }
    g_numGuardHits = 0;
    g_trailRestores = 0;
}

void FrozenLateUpdate(void* app, float arg) {
    float dt = arg * *reinterpret_cast<float*>(static_cast<uint8_t*>(app) + 0x684);
    const uint32_t mgrs[3] = {0x5F8158, 0x5F8154, 0x5F8150};
    for (uint32_t rva : mgrs) {
        void* mgr = *static_cast<void**>(GameRva(rva));
        if (mgr) CallRenderUpdate(mgr, dt);
    }
    if (g_frozenUpdate == 4) {
        // The updaters include the afterimage: its step must not run here
        // (frozen frames differ between the games - desync at frame 3865).
        // The layer update still moved the afterimage on (desyncs at 4668 and
        // 2840 with only LSsLayer running): the characters' bytes are kept
        // around it - what changed is logged at the fight's end, the trail
        // (char+0x900..0x990) is put back.
        CharGuardBefore();
        g_inFrozenLate = true;
        FrozenHudTail(dt);
        g_inFrozenLate = false;
        CharGuardAfter();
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

// ---- replay profiler (diagnosis) ------------------------------------------------------------
// [rollback] profile_resim=1: while a replay runs GameApp::v8, a helper thread
// samples the render thread (suspend, read eip + stack, resume) and counts
// game code addresses: the leaf (eip) and, inclusively, every return address
// found on the stack. After enough samples the hottest ones are logged once.
bool g_profResim = false;
volatile LONG g_inReplayV8 = 0;
DWORD g_profTid = 0;
struct ProfSlot {
    uint32_t addr;
    uint32_t count;
};
constexpr int kProfSlots = 8192;
ProfSlot g_profLeaf[kProfSlots], g_profIncl[kProfSlots];
unsigned g_profSamples = 0;

void ProfAdd(ProfSlot* t, uint32_t a) {
    for (uint32_t i = (a * 2654435761u) >> 19;; i = (i + 1) & (kProfSlots - 1)) {
        if (t[i].addr == a) {
            ++t[i].count;
            return;
        }
        if (!t[i].addr) {
            t[i].addr = a;
            t[i].count = 1;
            return;
        }
    }
}

void ProfReport() {
    auto top = [](ProfSlot* t, int n, const char* what) {
        Log("resim profile: top %s (of %u samples while replays ran GameApp::v8):", what, g_profSamples);
        static bool used[kProfSlots];
        memset(used, 0, sizeof(used));
        for (int k = 0; k < n; ++k) {
            int best = -1;
            for (int i = 0; i < kProfSlots; ++i)
                if (t[i].addr && !used[i] && (best < 0 || t[i].count > t[best].count)) best = i;
            if (best < 0) break;
            used[best] = true;
            Log("  %06X  %5.1f%%", t[best].addr, 100.0 * t[best].count / g_profSamples);
        }
    };
    top(g_profIncl, 40, "return addresses on the stack (inclusive)");
    top(g_profLeaf, 20, "code locations (exclusive)");
}

DWORD WINAPI ProfThread(void*) {
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_profTid);
    if (!h) return 0;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    while (g_profSamples < 6000) {
        if (!g_inReplayV8) {
            Sleep(0);
            continue;
        }
        if (SuspendThread(h) == (DWORD)-1) break;
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(h, &c) && g_inReplayV8) {
            ++g_profSamples;
            if (c.Eip >= base && c.Eip < base + 0x45A000) ProfAdd(g_profLeaf, (uint32_t)(c.Eip - base));
            else ProfAdd(g_profLeaf, 0xFFFFFF);  // outside game.exe (driver, system, mod)
            uint32_t seen[48];
            int ns = 0;
            __try {
                auto sp = reinterpret_cast<const uintptr_t*>(c.Esp);
                for (int i = 0; i < 0x1000 && ns < 48; ++i) {
                    uintptr_t a = sp[i];
                    if (a < base + 0x1000 || a >= base + 0x45A000) continue;
                    auto b = reinterpret_cast<const BYTE*>(a);
                    bool call = b[-5] == 0xE8 || (b[-6] == 0xFF && (b[-5] & 0x38) == 0x10) ||
                                (b[-2] == 0xFF && (b[-1] & 0x38) == 0x10) || (b[-3] == 0xFF && (b[-2] & 0x38) == 0x10);
                    if (!call) continue;
                    uint32_t r = (uint32_t)(a - base);
                    bool dup = false;
                    for (int k = 0; k < ns && !dup; ++k) dup = seen[k] == r;
                    if (!dup) seen[ns++] = r;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            ResumeThread(h);
            for (int k = 0; k < ns; ++k) ProfAdd(g_profIncl, seen[k]);
        } else {
            ResumeThread(h);
        }
        // ~150 us between samples
        QueryPerformanceCounter(&t0);
        do {
            YieldProcessor();
            QueryPerformanceCounter(&t1);
        } while ((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart < 150);
    }
    CloseHandle(h);
    return 0;
}

void ReplayLate(unsigned frame) {
    const FrameRec& rec = Rec(frame);
    if (!g_replayLate || !g_appSelf || rec.frame != frame || !rec.haveLate) return;
    g_inResim = true;
    g_phase = 2;
    if (g_netActive) ReseedShadows(frame);
    if (!g_resimRenderUpdate) g_skipRenderUpdate = 1;
    if (g_profResim && !g_profTid) {
        g_profTid = GetCurrentThreadId();
        CloseHandle(CreateThread(nullptr, 0, ProfThread, nullptr, 0, nullptr));
    }
    static bool s_reported = false;
    if (g_profResim && !s_reported && g_profSamples >= 6000) {
        s_reported = true;
        ProfReport();
    }
    InterlockedExchange(&g_inReplayV8, 1);
    g_appLate(g_appSelf, nullptr, rec.lateArg);
    InterlockedExchange(&g_inReplayV8, 0);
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
    g_picksInFrame = 0;
    g_numClocks = 0;
    LONGLONG st0 = FrameProfNow();
    int r = BattleRawStep(battle);
    if (g_watchRoundMode == 3 && g_netActive) LogBattlePhase(battle);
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
        if (DiagOn()) CharFingerprint(g_frame);  // fills the snapshot ring (the hash itself isn't comparable: heap layouts differ)
        NetplayNoteChecksum(g_frame, g_rngHash ^ (g_rngCalls * 0x9E3779B1u), 0);
        // Offline diffing: a snapshot every 60 frames (live run only; re-runs overwrite the ring slot
        // but the file of a frame is written when it is first run live - good enough with confirmed input).
        if (DiagOn() && !resim && g_frame % 60 == 20) RollbackWriteCharDump(g_frame);  // no-op until the characters are known
        // (AppendCharTrace: per-frame character trace file - desync hunting only, off)
    }
    // Desync hunting: the first frames' random draws, to line up the two games' logs.
    if (g_netActive && DiagOn() && !resim && g_frame < 30) {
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
// The afterimage's per-frame step (0x22CAE0, thiscall, frame time in xmm1,
// plain ret): the trail state it advances decides whether the next battle
// step draws a fight random number (LDisplayAfterImage, draw at 0x22CCDF).
// A frozen frame's masked object update ran it on one side only - netplay
// desync at frame 4209. Skipped there; the naked thunk leaves xmm1 alone.
void* g_afterStepOrig = nullptr;
__declspec(naked) void Thunk_AfterStep() {
    __asm {
        cmp g_inFrozenLate, 0
        jne skip_step
        jmp dword ptr [g_afterStepOrig]
    skip_step:
        inc g_frozenAfterSkips
        ret
    }
}

void __fastcall Hook_AfterOn(void* self, void* edx) {
    if (g_inFrozenLate) {
        ++g_frozenAfterSkips;
        return;
    }
    NoteAfter(0);
    g_afterOn(self, edx);
}
void __fastcall Hook_AfterReset(void* self, void* edx) {
    if (g_inFrozenLate) {
        ++g_frozenAfterSkips;
        return;
    }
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

// Netplay diagnosis: at a fight's end one game hung in the teardown waiting
// for a task, with five threads that never started (suspended at their start
// routine, 0 ms CPU). Logs every thread the game creates during a netplay
// fight: creation flags, start routine, caller, frame, live or re-simulated.
using CreateThreadFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD);
CreateThreadFn g_createThread = nullptr;
HANDLE WINAPI Hook_CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE start, LPVOID arg,
                                DWORD flags, LPDWORD tid) {
    DWORD id = 0;
    HANDLE h = g_createThread(sa, stack, start, arg, flags, &id);
    if (tid) *tid = id;
    if (g_netActive) {
        static unsigned s_logs = 0;
        if (s_logs++ < 200) {
            static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            auto rva = [](uintptr_t a) { return a >= base && a < base + 0x800000 ? (unsigned)(a - base) : (unsigned)a; };
            Log("netplay: game created thread %lu%s, start 0x%06X, called from 0x%06X, at frame %u (%s)", id,
                (flags & CREATE_SUSPENDED) ? " SUSPENDED" : "", rva(reinterpret_cast<uintptr_t>(start)),
                rva(reinterpret_cast<uintptr_t>(_ReturnAddress())), g_frame, g_inResim ? "re-simulating" : "live");
        }
    }
    return h;
}

void RollbackInstall(const wchar_t* iniPath) {
    CrashLogSetExtra(&DumpNetEvents);
    InstallSpriteSkip();
    InstallOomRelease();
    if (DiagOn()) HudProbeInstall();
    g_createThread = reinterpret_cast<CreateThreadFn>(
        HookIat(GetModuleHandleW(nullptr), "KERNEL32.dll", "CreateThread", reinterpret_cast<void*>(&Hook_CreateThread)));
    Log("rollback: CreateThread hook %s", g_createThread ? "ok" : "missing (the game does not import it)");
    HookGame(0x092400, &Hook_AppLate, &g_appLate, "GameApp::v8 (per-frame object update)");
    InstallModeHook();
    g_replayLate = GetPrivateProfileIntW(L"rollback", L"replay_late", 1, iniPath) != 0;
    g_profResim = GetPrivateProfileIntW(L"rollback", L"profile_resim", 0, iniPath) != 0;
    g_gcCatchUp = GetPrivateProfileIntW(L"rollback", L"gc_catchup", 0, iniPath) != 0;
    g_gcCatchUpAll = GetPrivateProfileIntW(L"rollback", L"gc_catchup_all", 1, iniPath) != 0;
    g_spriteSkip = GetPrivateProfileIntW(L"rollback", L"sprite_skip", 1, iniPath) != 0;
    g_spritePagesOut = GetPrivateProfileIntW(L"rollback", L"sprite_pages_out", 1, iniPath) != 0;
    Log("rollback: netplay saves and loads %s the characters' sprite buffers (sprite_pages_out=%d)",
        g_spritePagesOut ? "leave out" : "include", g_spritePagesOut ? 1 : 0);
    g_watchRound = GetPrivateProfileIntW(L"rollback", L"watch_round", 0, iniPath) != 0;
    g_watchRoundMode = GetPrivateProfileIntW(L"rollback", L"watch_round", 0, iniPath);
    if (g_watchRound) InstallRoundSequenceLog();
    if (g_watchRoundMode == 3) InstallRoundCheckWatch();
    if (g_watchRoundMode == 3) InstallSkipWatch();
    int voiceSync = GetPrivateProfileIntW(L"netplay", L"voice_sync", 2, iniPath);
    g_voiceSync = voiceSync != 0;
    g_voiceFixed = voiceSync == 2;
    InstallVoiceSync();
    g_frozenHud = GetPrivateProfileIntW(L"rollback", L"frozen_hud", 0, iniPath) != 0;
    g_frozenUpdate = GetPrivateProfileIntW(L"rollback", L"frozen_update", 4, iniPath);
    Log("rollback: frozen frames run %s", g_frozenUpdate == 0 ? "the render managers only" : g_frozenUpdate == 1 ? "a masked mode update + the render managers" : g_frozenUpdate == 2 ? "a masked mode update + a masked object update (game-style stall)" : g_frozenUpdate == 3 ? "a masked object update only" : "the render managers + v8's HUD tail (stall-mask updaters, 2D managers)");
    Log("rollback: frozen frames %s the battle HUD (frozen_hud)", g_frozenHud ? "update" : "do not update");
    Log("rollback: draw cleanup catch-up for %s, replays %s the characters' sprite pixels", g_gcCatchUpAll ? "all lists" : "textures only",
        g_spriteSkip ? "skip" : "keep");
    g_saveEvery = GetPrivateProfileIntW(L"netplay", L"save_every", 2, iniPath);
    if (g_saveEvery < 1) g_saveEvery = 1;
    if (g_saveEvery > 4) g_saveEvery = 4;
    Log("rollback: netplay saves every %d predicted frame(s) (save_every)", g_saveEvery);
    g_resimRenderUpdate = GetPrivateProfileIntW(L"rollback", L"resim_render_update", 0, iniPath) != 0;
    HookGame(0x2CE1D0, reinterpret_cast<void*>(&Thunk_RenderUpdate), &g_renderUpdate, "render manager update");
    Log("rollback: re-simulated frames %s the render managers' update (resim_render_update=%d)",
        g_resimRenderUpdate ? "run" : "skip", g_resimRenderUpdate ? 1 : 0);
    Log("rollback: re-simulation %s GameApp::v8 after each replayed step (replay_late=%d)",
        g_replayLate ? "runs" : "skips", g_replayLate ? 1 : 0);
    HookGame(0x22F610, &Hook_AfterOn, &g_afterOn, "afterimage turn-on");
    HookGame(0x22C240, &Hook_AfterReset, &g_afterReset, "afterimage reset");
    HookGame(0x22CAE0, reinterpret_cast<void*>(&Thunk_AfterStep), &g_afterStepOrig, "afterimage step (frozen frames skip it)");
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
void RollbackNoteDeviceFree(void* p) {
    if (!g_numSpriteBufs) return;
    auto a = reinterpret_cast<uintptr_t>(p);
    size_t chunk = 0;  // the block's size, from its heap header
    __try {
        chunk = static_cast<uint32_t*>(p)[-1] & ~7u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    AcquireSRWLockExclusive(&g_spriteBufLock);
    for (LONG i = 0; i < g_numSpriteBufs; ++i) {
        const SpriteBuf& b = g_spriteBufs[i];
        if (!b.p) continue;
        if (a != b.p && (a > b.p || a + chunk <= b.p)) continue;  // not the block holding the buffer
        Snap2SkipRange(reinterpret_cast<void*>(b.p), b.bytes, false);
        g_spriteBufs[i].p = 0;  // dead (the index stays: saves refer to buffers by index)
        break;
    }
    ReleaseSRWLockExclusive(&g_spriteBufLock);
}
bool RollbackActive() { return g_active || g_netActive; }

void RollbackOnFrame() {
    void* battle = BattleCurrent();
    if (battle != g_loggedBattle) {
        if (g_loggedBattle && g_renderRngAlways)
            Log("rollback: fight over - %ld drawing-side random-number calls used the private copy", g_redirected);
        if (g_loggedBattle) AudioProbeReport("fight");
        if (g_loggedBattle) LogTailTypes();
        if (g_loggedBattle) VoiceSyncReport();
        if (g_loggedBattle && g_frozenUpdate == 4) LogCharGuard();
        if (g_loggedBattle && DiagOn()) AllocProfHeapReport("at fight end");
        if (g_loggedBattle && DiagOn()) AllocProfLeakReport();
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
// Netplay diagnosis: a fight desynced at a round end (one game's character
// entered a round-end state, LCharacter slot 154, the other's did not; its
// input history was being cleared, which the character code does while
// [settings+0x18874] is 2 or 3). Logs every change of that round-state field
// (and [settings+0x18768]) with the frame, live or re-simulated.
void NoteRoundState(bool resim) {
    static int s_last1 = -12345, s_last2 = -12345;
    static unsigned s_logs = 0;
    __try {
        auto app = *static_cast<uint8_t**>(GameRva(0x5F0860));
        if (!app) return;
        auto set = *reinterpret_cast<uint8_t**>(app + 0x9E4);
        if (!set) return;
        int v1 = *reinterpret_cast<int*>(set + 0x18874);
        int v2 = *reinterpret_cast<int*>(set + 0x18768);
        if (v1 == s_last1 && v2 == s_last2) return;
        if (s_logs++ < 300)
            Log("netplay: round state at frame %u (%s): [settings+0x18874] %d -> %d, [settings+0x18768] %d -> %d",
                g_frame, resim ? "re-simulated" : "live", s_last1, v1, s_last2, v2);
        s_last1 = v1;
        s_last2 = v2;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RunFrame(void* app, bool resim) {
    g_inResim = resim;
    if (g_netActive) VoiceTrackSafe(g_frame);  // voices that entered the table last frame
    g_phase = 1;
    LONGLONG t0 = FrameProfNow();
    g_modeUpdate(app, nullptr);
    LONGLONG t1 = FrameProfNow();
    g_phase = 0;
    g_inResim = false;
    if (g_netActive) NoteRoundState(resim);  // state after frame g_frame ran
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
    SpriteOnSave(f);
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
// Live frame f runs on a predicted remote input: it may become a rollback
// target. Saves cost ~3.6 ms (at 150 ms nearly every frame is unconfirmed),
// so only every save_every-th such frame is saved; a rollback then loads the
// latest save at or before the mispredicted frame and replays at most
// save_every-1 extra frames (~1.7 ms each) - far cheaper, rollbacks are ~8x
// rarer than saves. The first unconfirmed frame is always saved.
bool NetNeedsSave(unsigned f) {
    int c = NetplayConfirmedFrame();
    if ((int)f <= c) return false;
    return g_saveEvery <= 1 || (int)f == c + 1 || f % (unsigned)g_saveEvery == 0;
}

// Re-simulation saves only the first frame still waiting for its remote
// input. Remote inputs arrive in order, so the next misprediction is almost
// always at or after that frame, and rolling back to it is never wrong. A
// save costs ~1.3 ms against ~1 ms for re-running a frame, so saving every
// unconfirmed re-simulated frame made deep rollbacks the slowest frames.
bool NetResimNeedsSave(unsigned f) { return (int)f == NetplayConfirmedFrame() + 1; }

void NetStop(const char* why);

// ---- draw-side resource cleanup -----------------------------------------------------------
// The draw (RAppBase, 0x2B3665..) frees released resources - textures, vertex
// buffers and two more kinds - from four lists. An entry only the list still
// holds (refcount [+4] == 1) counts a byte down once per draw and is
// destroyed at 0. The game counts in draws assuming one draw per game frame;
// re-simulated frames and catch-up frames run without a draw, so released
// resources lingered. At a round end in the two-game test (mashing, 150 ms):
// the old round's 32 character textures (8 MB each) were freed by draws during
// a stall, a rollback brought them back with their countdowns, the replay and
// a catch-up frame ran without draws, and the new round's textures were loaded
// two draws later - the 832 MB Device Heap ran out and the allocator retried
// forever (hang). Skipped draws now count: after N frames ran without a draw,
// every waiting entry's countdown drops by N (the next draw destroys the ones
// at 0).
// A countdown at 0 is not enough: in the two-game test a second rollback
// brought the old round's textures back once more, and the very next game
// frame loaded the new round's textures before any draw could free the old
// ones (hang again). Entries that reach 0 here are released right away, the
// way the draw does it (0x2B37C3): clear the slot, drop the resource's
// reference under the lock at 0x61DEF0, deleting destructor (vtable slot 0,
// thiscall(1)) when it reaches 0.
struct GcList {
    uint32_t headRva;
    unsigned counter;
    unsigned resource;
};
constexpr GcList kGcLists[] = {
    {0x5E2350, 0x3C, 0x38}, {0x5E23C8, 0x1C, 0x18}, {0x5E235C, 0x9C, 0x98}, {0x5E2368, 0x30, 0x2C}};
constexpr uint32_t kGcLockRva = 0x61E0B8;
constexpr uint32_t kRefLockRva = 0x61DEF0;
unsigned g_gcCatchUps = 0, g_gcEntriesAdvanced = 0, g_gcReleased = 0;

using DeletingDtorFn = void(__fastcall*)(void* self, void* edx, int flags);
// Texture list entry whose RTexture has a pixel buffer ([tex+0x14], dlmalloc
// block) of at least 1 MB.
bool BigTexture(uint8_t* slot) {
    __try {
        auto tex = *reinterpret_cast<uint8_t**>(slot);
        if (!tex) return false;
        auto buf = *reinterpret_cast<uint32_t**>(tex + 0x14);
        if (!buf) return false;
        return (buf[-1] & ~7u) >= 0x100000;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void GcRelease(uint8_t* node, unsigned resOff) {
    auto res = *reinterpret_cast<uint8_t**>(node + resOff);
    if (!res) return;
    *reinterpret_cast<uint8_t**>(node + resOff) = nullptr;
    auto refLock = static_cast<CRITICAL_SECTION*>(GameRva(kRefLockRva));
    EnterCriticalSection(refLock);
    int32_t left = --*reinterpret_cast<int32_t*>(res + 4);
    LeaveCriticalSection(refLock);
    if (left == 0) {
        auto vt = *reinterpret_cast<DeletingDtorFn**>(res);
        vt[0](res, nullptr, 1);
    }
    ++g_gcReleased;
}

void GcSkippedDraws(unsigned n) {
    if (!g_gcCatchUp) return;  // [rollback] gc_catchup=0 (default): see ReleaseAllWaitingTextures
    // Releasing at once skips the game's grace period, in which a resource that
    // is used again (UI elements, cached textures) is simply picked up again -
    // releasing it made the UI flicker (reloaded the next frame). Only when the
    // Device Heap is getting full (round ends: two rounds' textures) is it worth it.
    // So only big textures are released at once (pixel buffer at +0x14 of at
    // least 1 MB: the 8 MB character textures); everything else keeps the
    // game's timing (countdowns still move on for the skipped draws).
    if (!n) return;
    auto lock = static_cast<CRITICAL_SECTION*>(GameRva(kGcLockRva));
    EnterCriticalSection(lock);
    // Diagnosis (texture list): entries waiting (refcount 1), their countdowns
    // before this catch-up, and how many entries hold a texture at all.
    unsigned texWaiting = 0, texTotal = 0, texMin = 255, texMax = 0, texRefMax = 0;
    __try {
        for (const GcList& l : kGcLists) {
            if (!g_gcCatchUpAll && l.headRva != kGcLists[0].headRva) continue;  // [rollback] gc_catchup_all=0: textures only
            auto node = *static_cast<uint8_t**>(GameRva(l.headRva));
            for (int guard = 0; node && reinterpret_cast<uintptr_t>(node) != 1 && guard < 200000; ++guard) {
                // Next entry first: releasing a resource can free this entry (the draw does the same).
                uint8_t* next = *reinterpret_cast<uint8_t**>(node + 0x0C);
                int32_t ref = *reinterpret_cast<int32_t*>(node + 4);
                if (l.headRva == kGcLists[0].headRva) {
                    ++texTotal;
                    if ((unsigned)ref > texRefMax) texRefMax = (unsigned)ref;
                }
                if (ref == 1) {
                    uint8_t& c = node[l.counter];
                    if (l.headRva == kGcLists[0].headRva) {
                        ++texWaiting;
                        if (c < texMin) texMin = c;
                        if (c > texMax) texMax = c;
                    }
                    if (c) {
                        c = c > n ? (uint8_t)(c - n) : 0;
                        ++g_gcEntriesAdvanced;
                    }
                    if (c == 0 && l.headRva == kGcLists[0].headRva && BigTexture(node + l.resource))
                        GcRelease(node, l.resource);
                }
                node = next;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static bool s_logged = false;
        if (!s_logged) {
            s_logged = true;
            Log("netplay: draw cleanup lists could not be walked (fault) - skipped-draw catch-up off for this frame");
        }
    }
    LeaveCriticalSection(lock);
    ++g_gcCatchUps;
    static unsigned s_texLogs = 0;
    if (texWaiting && s_texLogs++ < 150)
        Log("netplay: draw cleanup at frame %u (%u skipped draws): textures %u listed (max refcount %u), %u waiting "
            "with countdowns %u..%u",
            g_frame, n, texTotal, texRefMax, texWaiting, texMin, texMax);
}

// ---- out of memory: release waiting textures --------------------------------------------------
// The skipped-draw catch-up (GcSkippedDraws) made the HUD flicker on
// rollbacks (win count, timer, health bar gone for a frame): released early,
// a HUD texture the next frame would have picked up again had to be reloaded.
// It is off by default ([rollback] gc_catchup=0). What it was for - the round
// end where two rounds' character textures no longer fit - is handled at
// allocation time instead: RFixedSizeHeap::alloc (0x2FF740) does NOT retry a
// failed allocation - with the heap lock held it loops Sleep(100) forever
// (Sleep returns to 0x2FF758, the loop jumps back before the Sleep, never to
// the malloc). So the textures only the cleanup list still holds are released
// BEFORE a big Device Heap request that would not fit (PreAllocRelease in
// allocprof.cpp). Releasing them on the Sleep, as before, came too late.
using SleepFn = void(WINAPI*)(DWORD);
SleepFn g_sleep = nullptr;
unsigned g_oomReleases = 0;

unsigned ReleaseWaitingTexturesNow() {
    auto lock = static_cast<CRITICAL_SECTION*>(GameRva(kGcLockRva));
    unsigned before = g_gcReleased;
    EnterCriticalSection(lock);
    __try {
        auto node = *static_cast<uint8_t**>(GameRva(kGcLists[0].headRva));
        for (int guard = 0; node && reinterpret_cast<uintptr_t>(node) != 1 && guard < 200000; ++guard) {
            uint8_t* next = *reinterpret_cast<uint8_t**>(node + 0x0C);
            if (*reinterpret_cast<int32_t*>(node + 4) == 1) {
                node[kGcLists[0].counter] = 0;
                GcRelease(node, kGcLists[0].resource);
            }
            node = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    LeaveCriticalSection(lock);
    return g_gcReleased - before;
}

void ReleaseAllWaitingTexturesFor(size_t size) {
    unsigned n = ReleaseWaitingTexturesNow();
    if (g_oomReleases++ < 40)
        Log("netplay: Device Heap request of %u KB would not fit - released %u waiting textures first",
            (unsigned)(size >> 10), n);
}

void ReleaseAllWaitingTextures() {
    unsigned n = ReleaseWaitingTexturesNow();
    if (g_oomReleases++ < 40)
        Log("netplay: a game heap ran out (the game now waits forever) - released %u waiting textures", n);
}

void WINAPI Hook_Sleep(DWORD ms) {
    static uintptr_t retryRet = reinterpret_cast<uintptr_t>(GameRva(0x2FF758));
    if (ms == 100 && reinterpret_cast<uintptr_t>(_ReturnAddress()) == retryRet) {
        AllocProfNoteRetry();
        ReleaseAllWaitingTextures();
    }
    g_sleep(ms);
}

// ---- HUD on frozen frames ---------------------------------------------------------------------
// A frozen frame (stall or time-sync wait) runs no game update, only the
// render managers' (the full per-frame update would move the fight on). The
// battle HUD (win count, timer, health bars) is updated by the HUD manager
// (0x0E7570, thiscall, called once per frame from 0x0E1C67), so on
// frozen frames it was not - and those frames come in bursts around lag spikes
// and rollbacks, where the HUD flickered. With [rollback] frozen_hud=1 the HUD
// manager also runs on frozen frames (it only reads the fight's state).
constexpr uint32_t kHudUpdateRva = 0x0E7570;  // (0x0E72B0 was the function before it)
using HudUpdateFn = void(__fastcall*)(void* self, void* edx);
HudUpdateFn g_hudUpdate = nullptr;
void* g_hudMgr = nullptr;

unsigned g_frozenHudCalls = 0;

void __fastcall Hook_HudUpdate(void* self, void* edx) {
    g_hudMgr = self;
    g_hudUpdate(self, edx);
}

void FrozenHudUpdate() {
    if (!g_frozenHud || !g_hudMgr || !g_hudUpdate) return;
    g_hudUpdate(g_hudMgr, nullptr);
    ++g_frozenHudCalls;
}

void InstallOomRelease() {
    HookGame(kHudUpdateRva, &Hook_HudUpdate, &g_hudUpdate, "battle HUD manager update");
    g_sleep = reinterpret_cast<SleepFn>(
        HookIat(GetModuleHandleW(nullptr), "KERNEL32.dll", "Sleep", reinterpret_cast<void*>(&Hook_Sleep)));
    Log("rollback: out-of-memory texture release %s", g_sleep ? "installed" : "missing (no Sleep import)");
}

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
    SaveStateCheckHeaps("right after a rollback load", from);
    NetEv(why[0] == 's' ? 'S' : 'R', upTo, target, from, back);
    g_frame = from;
    g_rewindFrom = from;
    VoiceOnLoad(from);
    SpriteOnLoad(from);  // the sprite decodes the restored state expects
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
        HudProbeSetKind(2);
        HudProbeFrame(2);
        NetLatch(f);
        g_rsLatch += double(FrameProfNow() - l0) * ms;
        RunFrame(app, true);
        SaveStateCheckHeaps("after a re-simulated frame", f);
        if (g_battleFinished) {
            NetStop("battle ended during re-simulation");
            return false;
        }
    }
    GcSkippedDraws(upTo - from);  // the replayed frames had their draws when they first ran
    if (g_spriteSkip) {
        SpriteReplayDone();       // buffers that differ are decoded again before the draw if needed
        InvalidateCharSprites();  // sprites were not decoded during the replay
    }
    return true;
}

void NetStop(const char* why) {
    if (!g_netActive) return;
    g_netActive = false;
    AudioRollbackDone();  // sounds kept for a replay that did not finish
    ResetSpriteBuffers();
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
        ResetSpriteBuffers();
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
    SaveStateCheckHeaps("at the start of a frame (after the previous draw)", n);
    int m = NetplayPoll(n);
    if (NetplayLost()) {
        Log("netplay: connection lost at frame %u - netplay stops, the fight goes on locally", n);
        NetStop("the other game stopped answering");
        RunFrame(app, false);
        return;
    }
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
        // The other game stopped answering (closed, crashed, or left the
        // fight): don't wait forever - end netplay for this fight, the game
        // goes on locally.
        static unsigned s_stallFrame = ~0u;
        static DWORD s_stallSince = 0;  // the 10 s give-up counts from here
        static DWORD s_waitStart = 0;   // this stall's start, for the waiting log
        static unsigned s_waitLogs = 0;
        if (syncWait || n != s_stallFrame) {
            s_stallFrame = syncWait ? ~0u : n;
            s_stallSince = s_waitStart = GetTickCount();
            s_waitLogs = 0;
        } else if (!NetplayPeerJoined()) {
            // Nothing from the other game in this fight yet: it is still on the
            // results or character-select screens. Wait for it as long as it
            // takes; the give-up only counts once it has joined.
            DWORD now = GetTickCount();
            s_stallSince = now;
            if (now - s_waitStart >= 10000u * (s_waitLogs + 1)) {
                ++s_waitLogs;
                Log("netplay: waiting for the other game to reach this fight (%u s so far)", (now - s_waitStart) / 1000);
            }
        } else if (GetTickCount() - s_stallSince > 10000) {
            Log("netplay: no input from the other game for 10 s at frame %u - netplay stops, the fight goes on locally", n);
            s_stallFrame = ~0u;
            NetStop("the other game stopped answering");
            RunFrame(app, false);
            return;
        }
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
        HudProbeSetKind(1);
        FrozenHudUpdate();
        HudProbeFrame(1);

        if (g_frozenUpdate == 1 || g_frozenUpdate == 2) {  // [rollback] frozen_update: the game's own stall - a masked mode update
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
    HudProbeSetKind(0);
    HudProbeFrame(0);
    NetLatch(n);
    g_battleFinished = false;
    RunFrame(app, false);
    SaveStateCheckHeaps("after a live frame", n);
    // The fight just ended (the battle mode is being torn down): nothing may
    // roll back across that.
    if (g_battleFinished) NetStop("fight finished");
}

// Netplay diagnosis: a game that stops making frames (the Device Heap ran out
// and the allocator retries forever with Sleep(100)) logs nothing. A watchdog
// thread notices that the mode update has not run for 3 s during a netplay
// fight and logs what led there, once.
volatile LONG g_modeUpdates = 0;
DWORD WINAPI NetWatchdog(void*) {
    LONG last = -1;
    DWORD since = GetTickCount();
    bool reported = false;
    for (;;) {
        Sleep(500);
        LONG now = g_modeUpdates;
        if (now != last || !g_netActive) {
            last = now;
            since = GetTickCount();
            reported = false;
            continue;
        }
        if (reported || GetTickCount() - since < 3000) continue;
        reported = true;
        Log("netplay: WATCHDOG - no game frame for 3 s at netplay frame %u (%s); the game looks stuck", g_frame,
            g_inResim ? "re-simulating" : "live");
        SaveStateLogHeapUse();
        DumpNetEvents();
    }
}

void __fastcall Hook_ModeUpdate(void* self, void* edx) {
    static unsigned s_hudReport = 0;
    if (g_netActive && DiagOn() && ++s_hudReport % 600 == 0) HudProbeReport();
    InterlockedIncrement(&g_modeUpdates);
    PacingNoteUpdate();
    static bool s_watch = false;
    if (!s_watch && NetplayEnabled()) {
        s_watch = true;
        CloseHandle(CreateThread(nullptr, 0, NetWatchdog, nullptr, 0, nullptr));
    }
    g_netStalled = false;
    if (NetplayEnabled() && !g_active && BattleCurrent()) {
        LONGLONG t0 = FrameProfNow();
        NetModeUpdate(self);
        // A whole frame behind schedule (a slow rollback frame): run one more
        // game frame now and draw once. The game keeps 60 updates per second;
        // the screen shows one frame twice instead of the fight slowing down.
        for (int extra = PacingNetClock() ? 3 : 1; extra > 0 && g_netActive && !g_netStalled && !NetplayTimeSyncSlowing() &&
                                                   BattleCurrent() && PacingFrameBehind();
             --extra) {
            NetEv('C', g_frame);
            HudProbeSetKind(3);
            Hook_AppLate(self, nullptr, g_lastLateArg);  // this frame's v8 (appUpdate runs the next one's)
            HudProbeSetKind(0);
            NetModeUpdate(self);
            GcSkippedDraws(1);  // two game frames, one draw
            PacingConsumeFrame();
            NetplayNoteCatchUp();
            PacingNoteUpdate();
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
    LONGLONG t0 = FrameProfNow();
    g_modeUpdate(self, edx);
    FrameProfAdd(kProfModeUpdate, t0);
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
unsigned g_stageDrawsRedirected = 0;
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

// Sound variant picks (which of several voice lines plays): a generator made
// anew for every pick from the fight frame, the frame's own random draws so far
// and the pick's number in the frame. Re-simulated frames and the other game pick
// the same line. (They used to share the private generator with effects and
// display code, whose draws depend on drawing.)
unsigned g_picksInFrame = 0;  // reset at every battle step
uintptr_t SoundPickRng(uintptr_t real) {
    static uint32_t s_obj[5];
    s_obj[0] = *reinterpret_cast<uint32_t*>(real);  // vtable
    uint64_t x = ((uint64_t)g_frame << 32 | g_rngHash) ^ (uint64_t)++g_picksInFrame * 0xD6E8FEB86659FD93ull;
    for (int k = 1; k <= 4; ++k) {
        x += 0x9E3779B97F4A7C15ull;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        s_obj[k] = (uint32_t)(z ^ (z >> 31)) | 1u;
    }
    return reinterpret_cast<uintptr_t>(s_obj);
}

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
unsigned g_charBattle = 0;  // BattleSerial() of the fight the characters belong to
// The previous fight's characters are not this fight's (until the capture at frame 20).
uintptr_t GuardCharObj(int c) { return g_charBattle == BattleSerial() ? g_charObj[c] : 0; }

// ---- replays skip the characters' sprite pixel work ------------------------------------------
// Profile of replays (GameApp::v8): ~75% of the time was one memset in
// 0x2ACF70, the pixel fill of a sprite texture, reached from a character's
// animation player (LCharacter slot 14 -> player at char+0xC8, 0x26F110 ->
// RANI loader 0x8BAE0 -> 0x8BEC0 -> 0x2ACF70). Pixels are only seen when a
// frame is drawn; replayed frames are not. During a replay the fill is
// skipped for the two characters' players (their caches and return values
// run as usual), and after the replay their sprite caches (frame per slot at
// +0x898, slot count at +0x845) are marked empty, so the next live frame
// decodes the current sprite again - the picture is never stale.
constexpr uint32_t kAnimUpdateRva = 0x26F110;  // thiscall(player) -> al
constexpr uint32_t kTexFillRva = 0x2ACF70;     // ecx, edx, 1 stack arg (caller cleans); result unused
constexpr unsigned kPlayerOff = 0xC8;
using AnimUpdateFn = char(__fastcall*)(void* self, void* edx);
AnimUpdateFn g_animUpdate = nullptr;
void* g_texFillOrig = nullptr;
volatile LONG g_skipPixels = 0;
unsigned g_pixelFillsSkipped = 0, g_spriteCachesReset = 0;

// ---- sprite buffers through rollbacks -------------------------------------------------------
// A character's sprite cache: 16 slots, each a texture whose CPU-side buffer
// (up to 8 MB, Device Heap) a decode (0x2ACF70) writes whole; the page is
// uploaded later, while drawing (draw callback -> 0x2B3604 ... 0x2AA3DB).
// Replays skip the decode (sprite_skip) and netplay saves and loads leave
// these buffers out (sprite_pages_out), so after a rollback a buffer can hold
// other pixels than the restored game state expects: a pose the replay never
// decoded, or a mispredicted pose decoded live after the save (the player
// reuses the lowest free slot, so the slot holding the save's pose is often
// overwritten). The replay empties the sprite caches, so the next animation
// update decodes the current pose again - but the player does not run in
// every frame (hit-stop, super freeze), and until it does the game draws its
// current slot as it is: wrong poses, cut-off bodies, white boxes.
//
// So every decode is recorded per buffer (its inputs: ecx = descriptor on the
// caller's stack, [+0] destination buffer, [+4] flags, [+0xA] x [+0xE] bytes;
// edx = holder, [+0] pointer into the character's loaded sprite data, [+8] /
// [+0xA] width / height, cleared by the caller afterwards; stack = 256-colour
// palette - what they point to stays alive), with the decode the buffer really
// holds ("actual") and the one the game state expects ("wanted"). Saves keep
// the wanted decodes, loads put them back, replayed (skipped) decodes update
// them. At the end of the next object update (v8, right before the draw), a
// character whose animation player did not decode live gets its buffers with
// actual != wanted decoded again from the recorded inputs.
// (Earlier tries: running the animation player again after the replay - white
// boxes and shaking, it does more than decode; redoing every skipped decode
// right after the replay - ~7-10 ms per rollback.)
int g_fillOwner = -1;           // character whose animation player is running (-1: none)
volatile LONG g_liveFills = 0;  // decodes that really ran (any caller)
unsigned g_fillId = 0;          // id of the latest recorded decode
bool g_spriteCheck[2];          // after a replay, until this character decodes live or the v8 check ran
unsigned g_spriteBufsFull = 0;    // decodes into a buffer the full table could not take
unsigned g_fillsRedone = 0, g_fillsLost = 0, g_spriteChecksClean = 0;

// Saves keep each buffer's wanted decode (ring by save; NetNoteSaved).
struct SpriteSave {
    unsigned frame;
    int n;
    unsigned wanted[kMaxSpriteBufs];
};
SpriteSave g_spriteSaves[kRing * 2];
int g_spriteSaveNext = 0;

int SpriteBufIndex(uintptr_t p) {
    for (LONG i = 0; i < g_numSpriteBufs; ++i)
        if (g_spriteBufs[i].p == p) return (int)i;
    return -1;
}

const FillRec* SpriteRec(const SpriteBuf& b, unsigned id) {
    for (const FillRec& r : b.hist)
        if (r.id == id) return &r;
    return nullptr;
}

// Every decode of a character's sprite (replayed or live): record it.
extern "C" void __cdecl NoteFill(const uint8_t* desc, const uint8_t* holder, const uint32_t* pal, int skipped) {
    if (skipped) ++g_pixelFillsSkipped;
    if (!g_netActive || g_fillOwner < 0) return;
    __try {
        uintptr_t p = *reinterpret_cast<const uint32_t*>(desc);
        size_t bytes = (size_t)*reinterpret_cast<const uint16_t*>(desc + 0xA) *
                       (size_t)(uint16_t)*reinterpret_cast<const int16_t*>(desc + 0xE);
        if (!p || bytes < 0x10000 || bytes > 0x1000000) return;
        AcquireSRWLockExclusive(&g_spriteBufLock);
        int i = SpriteBufIndex(p);
        if (i < 0 && g_numSpriteBufs == kMaxSpriteBufs) ++g_spriteBufsFull;
        if (i < 0 && g_numSpriteBufs < kMaxSpriteBufs) {
            i = (int)g_numSpriteBufs;
            SpriteBuf& nb = g_spriteBufs[i];
            nb.p = p;
            nb.bytes = bytes;
            nb.owner = g_fillOwner;
            nb.actual = nb.wanted = 0;
            for (FillRec& r : nb.hist) r.id = 0;
            ++g_numSpriteBufs;
            int pages = g_spritePagesOut ? Snap2SkipRange(reinterpret_cast<void*>(p), bytes, true) : 0;
            if (g_spriteBufLogs < 4) {
                ++g_spriteBufLogs;
                Log("rollback: sprite buffer %08X (character %d), %u KB - %d pages left out of the snapshot", (unsigned)p,
                    g_fillOwner + 1, (unsigned)(bytes >> 10), pages);
            }
        }
        if (i >= 0) {
            SpriteBuf& b = g_spriteBufs[i];
            FillRec* slot = &b.hist[0];  // replace the oldest record
            for (FillRec& r : b.hist)
                if (r.id < slot->id) slot = &r;
            slot->id = ++g_fillId;
            memcpy(slot->desc, desc, sizeof(slot->desc));
            memcpy(slot->holder, holder, sizeof(slot->holder));
            memcpy(slot->pal, pal, sizeof(slot->pal));
            b.wanted = slot->id;
            if (!skipped) b.actual = slot->id;
        }
        ReleaseSRWLockExclusive(&g_spriteBufLock);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ++g_fillsLost;
    }
}

char __fastcall Hook_AnimUpdate(void* self, void* edx) {
    auto p = reinterpret_cast<uintptr_t>(self);
    int who = !g_charObj[0] || g_charBattle != BattleSerial() ? -1
              : p == g_charObj[0] + kPlayerOff                ? 0
              : p == g_charObj[1] + kPlayerOff                ? 1
                                                              : -1;
    bool skip = g_spriteSkip && g_inResim && g_netActive && who >= 0;
    g_fillOwner = who;
    LONG before = g_liveFills;
    if (skip) ++g_skipPixels;
    char r = g_animUpdate(self, edx);
    if (skip) --g_skipPixels;
    g_fillOwner = -1;
    // A live decode makes that character's current slot right whatever its
    // other buffers hold (the replay emptied the cache: they are decoded again
    // before being used).
    if (who >= 0 && !g_inResim && g_spriteCheck[who] && g_liveFills != before) {
        g_spriteCheck[who] = false;
        ++g_spriteChecksClean;
    }
    return r;
}

__declspec(naked) void Thunk_TexFill() {
    __asm {
        cmp g_skipPixels, 0
        jne skip_fill
        push ecx
        push edx
        push 0                    // live
        push dword ptr [esp + 16] // palette
        push edx                  // holder
        push ecx                  // descriptor
        call NoteFill
        add esp, 16
        pop edx
        pop ecx
        lock inc g_liveFills
        jmp dword ptr [g_texFillOrig]
    skip_fill:
        push 1                    // skipped
        push dword ptr [esp + 8]  // palette
        push edx
        push ecx
        call NoteFill
        add esp, 16
        mov al, 1
        ret
    }
}

void CallTexFill(void* desc, void* holder, void* pal) {
    void* fn = g_texFillOrig;
    __asm {
        mov ecx, desc
        mov edx, holder
        push pal
        call fn
        add esp, 4
    }
}

// After each netplay save (NetNoteSaved): the wanted decode of every buffer.
void SpriteOnSave(unsigned frame) {
    SpriteSave& s = g_spriteSaves[g_spriteSaveNext++ % (kRing * 2)];
    s.frame = frame;
    s.n = (int)g_numSpriteBufs;
    for (int i = 0; i < s.n; ++i) s.wanted[i] = g_spriteBufs[i].wanted;
}

// After a rollback load to the save of `frame`: wanted decodes as they were
// then (buffers first seen since: unknown). With the pages restored by the
// load (sprite_pages_out=0) the buffers hold exactly that.
void SpriteOnLoad(unsigned frame) {
    const SpriteSave* s = nullptr;  // the newest save of that frame
    for (int k = 1; k <= kRing * 2 && !s; ++k) {
        const SpriteSave& c = g_spriteSaves[(g_spriteSaveNext - k + kRing * 4) % (kRing * 2)];
        if (c.n >= 0 && c.frame == frame) s = &c;
    }
    // Buffers first seen after that save: the load put their pages back to what
    // the memory held then (Snap2Load); the next decode finds them anew.
    if (s && g_numSpriteBufs > s->n) g_numSpriteBufs = s->n;
    for (LONG i = 0; i < g_numSpriteBufs; ++i) {
        SpriteBuf& b = g_spriteBufs[i];
        b.wanted = s && i < s->n ? s->wanted[i] : 0;
        if (!g_spritePagesOut) b.actual = b.wanted;
    }
}

// End of a replay.
void SpriteReplayDone() { g_spriteCheck[0] = g_spriteCheck[1] = true; }

// End of a live (or frozen) v8, before the draw: a character that did not
// decode live since the replay gets its mismatched buffers decoded again.
void FlushPendingFills() {
    if (g_inResim) return;
    for (int c = 0; c < 2; ++c) {
        if (!g_spriteCheck[c]) continue;
        g_spriteCheck[c] = false;
        if (!GuardCharObj(c)) continue;  // the fight is gone
        for (LONG i = 0; i < g_numSpriteBufs; ++i) {
            SpriteBuf& b = g_spriteBufs[i];
            if (!b.p || b.owner != c || !b.wanted || b.actual == b.wanted) continue;
            const FillRec* r = SpriteRec(b, b.wanted);
            if (!r) {
                ++g_fillsLost;
                continue;
            }
            FillRec tmp = *r;  // the decode writes into its descriptor (flag 0x300000 path)
            __try {
                CallTexFill(tmp.desc, tmp.holder, tmp.pal);
                b.actual = b.wanted;
                ++g_fillsRedone;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ++g_fillsLost;
            }
        }
    }
}

// Fight start / netplay stopped: forget every buffer (and give their pages
// back to the snapshot).
void ResetSpriteBuffers() {
    AcquireSRWLockExclusive(&g_spriteBufLock);
    if (g_numSpriteBufs) Snap2SkipClear();
    g_numSpriteBufs = 0;
    g_spriteBufLogs = 0;
    g_spriteCheck[0] = g_spriteCheck[1] = false;
    for (SpriteSave& s : g_spriteSaves) s.n = -1;
    ReleaseSRWLockExclusive(&g_spriteBufLock);
}

void InstallSpriteSkip() {
    HookGame(kAnimUpdateRva, &Hook_AnimUpdate, &g_animUpdate, "animation player update (replays: no sprite pixels)");
    HookGame(kTexFillRva, reinterpret_cast<void*>(&Thunk_TexFill), &g_texFillOrig, "sprite texture fill");
}


// ---- round sequence (diagnosis, [rollback] watch_round=1) -----------------------------------
// The round state [settings+0x18874] is set by a command in the app's task
// list (0x098D70 runs the top task each frame: vt[1] done?, vt[2] step, then
// pops it; the list is the vector [app+0x9D4, app+0x9D8)). The KO -> next
// round stretch took 1-4 frames more in one netplay copy than the other: logs
// every change of the top task (vtable, list size) with the fight frame.

// ---- win-pose voice in fight frames (netplay) --------------------------------------------------
// The win pose (battle phase 23) waits for the winner's voice line: 0x298E10
// (ecx = character id) takes the first voice-table entry of that character
// and returns [sound data+0x40] != 0 - a playing-instance count the audio
// engine drops when playback really ends. That moment depends on real time:
// the copies left the win pose 1-4 frames apart, and a re-simulation gave a
// different frame than the live run. In netplay the answer comes from fight
// frames: a voice "plays" for its length - samples ([data+0x24]) at the
// nominal 48 kHz ([data+0x20] holds a randomly pitched rate) - plus 2 frames
// (measured audio latency), from the frame it entered the voice table.
// Starts are kept per slot with a short history so a rollback load puts
// back the start each restored entry had.
bool g_voiceSync = true;  // [netplay] voice_sync
// voice_sync=2: the wait lasts a fixed number of fight frames from the first
// question, whatever the audio does. Skipping the win pose really stops the
// voice; a rollback to before the skip then found it silent, the game dropped
// its table entry and the re-run ended the wait early (seed 16, 2026-12-24).
// Idea of the fixed wait: CodeEpsilon-5's Blade Strangers Improvement Mod.
bool g_voiceFixed = true;
constexpr unsigned kVoiceWaitFrames = 120;
struct WaitRec {
    unsigned frame, start;
    bool used;
};
WaitRec g_waitHist[64];  // by frame: asked then, and the first question of that wait

bool VoiceWaitFixed(unsigned f) {
    const WaitRec& prev = g_waitHist[(f - 1) % 64];
    unsigned start = prev.used && prev.frame == f - 1 ? prev.start : f;
    g_waitHist[f % 64] = {f, start, true};
    return f - start < kVoiceWaitFrames;
}

using VoicePlayingFn = bool(__fastcall*)(int ch);
VoicePlayingFn g_voicePlayingOrig = nullptr;
struct VoiceRec {
    uintptr_t data;
    unsigned start;
};
constexpr int kVoiceSlots = 32, kVoiceHist = 16;
VoiceRec g_vCur[kVoiceSlots];
VoiceRec g_vHist[kVoiceSlots][kVoiceHist];
unsigned g_vHistPos[kVoiceSlots];
unsigned g_voiceAnswers = 0, g_voiceDiffer = 0;

uint8_t* VoiceTable() { return static_cast<uint8_t*>(GameRva(0x61DB70)); }

// Entries that changed since the last look are new voices, started now.
void VoiceTrack(unsigned f) {
    uint8_t* t = VoiceTable();
    for (int i = 0; i < kVoiceSlots; ++i) {
        uintptr_t d = *reinterpret_cast<uintptr_t*>(t + i * 0x18);
        if (d == g_vCur[i].data) continue;
        g_vCur[i] = {d, f};
        if (d) g_vHist[i][g_vHistPos[i]++ % kVoiceHist] = {d, f};
    }
}

// After a rollback load to frame `f`: each restored entry gets back the
// latest start it had at or before f.
void VoiceOnLoad(unsigned f) {
    if (!g_voiceSync) return;
    for (WaitRec& w : g_waitHist)
        if (w.frame > f) w.used = false;  // questions of the undone frames
    __try {
        uint8_t* t = VoiceTable();
        for (int i = 0; i < kVoiceSlots; ++i) {
            uintptr_t d = *reinterpret_cast<uintptr_t*>(t + i * 0x18);
            VoiceRec best = {d, f};
            bool found = false;
            for (const VoiceRec& h : g_vHist[i])
                if (h.data == d && h.start <= f && (!found || h.start > best.start)) {
                    best = h;
                    found = true;
                }
            g_vCur[i] = best;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool VoicePlayingFrames(int i, unsigned f) {
    uintptr_t d = g_vCur[i].data;
    if (!d) return false;
    uint32_t samples = *reinterpret_cast<uint32_t*>(d + 0x24);
    unsigned len = (unsigned)(((uint64_t)samples * 60 + 47999) / 48000) + 2;
    return f - g_vCur[i].start < len;
}

bool __fastcall Hook_VoicePlaying(int ch) {
    if (!g_voiceSync || !g_netActive) return g_voicePlayingOrig(ch);
    if (g_voiceFixed) {
        bool r = VoiceWaitFixed(g_frame);
        ++g_voiceAnswers;
        if (!g_inResim && r != g_voicePlayingOrig(ch)) ++g_voiceDiffer;
        return r;
    }
    __try {
        VoiceTrack(g_frame);
        // Any of the character's entries still playing in fight frames - not
        // just the first one, as the game asks. Finished entries leave the
        // table in real time (0x297870 drops those whose playback really
        // ended), so after a rollback load the restored table held an old,
        // finished voice ahead of the new one: the first entry said "done"
        // and the win pose ended 2 frames earlier than in the other copy
        // (desync, fight 3 of the 2026-12-01 test). Entries finished in fight
        // frames count as already gone.
        uint8_t* t = VoiceTable();
        bool r = false;
        for (int i = 0; i < kVoiceSlots && !r; ++i) {
            if (!*reinterpret_cast<uintptr_t*>(t + i * 0x18) || *reinterpret_cast<int*>(t + i * 0x18 + 4) != ch) continue;
            r = VoicePlayingFrames(i, g_frame);
        }
        ++g_voiceAnswers;
        if (!g_inResim && r != g_voicePlayingOrig(ch)) ++g_voiceDiffer;  // vs the real playback (diagnosis)
        return r;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return g_voicePlayingOrig(ch);
    }
}

void VoiceTrackSafe(unsigned f) {
    if (!g_voiceSync) return;
    __try {
        VoiceTrack(f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void VoiceSyncReport() {
    if (g_voiceSync && g_voiceAnswers)
        Log("netplay: win-pose voice timed in fight frames - %u answers, %u differed from the real playback at that moment",
            g_voiceAnswers, g_voiceDiffer);
    g_voiceAnswers = g_voiceDiffer = 0;
    memset(g_vCur, 0, sizeof(g_vCur));
    memset(g_vHist, 0, sizeof(g_vHist));
    memset(g_waitHist, 0, sizeof(g_waitHist));
}

void InstallVoiceSync() { HookGame(0x298E10, &Hook_VoicePlaying, &g_voicePlayingOrig, "voice playing? (netplay: fight frames)"); }

// Voice table (0x61DB70, 32 slots of 0x18: +0 RSoundData*, +4 character id).
// 0x298E10 (char) = "that character's voice still has a playing instance"
// ([data+0x40] != 0, kept by the audio engine in real time); the win pose
// (battle phase 23) waits for it. Diagnosis: start / stop frame of each
// voice and its sound data fields, to find the length.
struct VoiceSeen {
    uintptr_t data;
    unsigned start;
    bool playing;
};
VoiceSeen g_voiceSeen[32];
unsigned g_voiceLogs = 0, g_seqLogs = 0, g_skipLogs = 0;  // per-fight log caps (VoiceScan resets them)
void VoiceScan() {
    if (!BattleCurrent() || g_inResim) return;
    static unsigned s_serial = 0;
    if (BattleSerial() != s_serial) {  // caps are per fight
        s_serial = BattleSerial();
        g_voiceLogs = g_seqLogs = g_skipLogs = 0;
    }
    __try {
        auto t = static_cast<uint8_t*>(GameRva(0x61DB70));
        for (int i = 0; i < 32; ++i) {
            uintptr_t d = *reinterpret_cast<uintptr_t*>(t + i * 0x18);
            int ch = *reinterpret_cast<int*>(t + i * 0x18 + 4);
            VoiceSeen& s = g_voiceSeen[i];
            bool playing = d && *reinterpret_cast<int*>(d + 0x40) != 0;
            if (d != s.data) {
                if (!d && s.data && g_voiceLogs < 300) {
                    ++g_voiceLogs;
                    Log("voice: slot %d emptied at frame %u (sound %08X, %u frames after it entered the table)", i,
                        g_frame, (unsigned)s.data, g_frame - s.start);
                }
                if (d && g_voiceLogs < 300) {
                    ++g_voiceLogs;
                    const uint32_t* f = reinterpret_cast<const uint32_t*>(d);
                    Log("voice: slot %d char %d sound %08X (vt %06X) at frame %u, playing %d | +10..+4C: %08X %08X %08X %08X "
                        "%08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X",
                        i, ch, (unsigned)d, VtableRva(d), g_frame, playing, f[4], f[5], f[6], f[7], f[8], f[9], f[10],
                        f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18], f[19]);
                }
                s = {d, g_frame, playing};
                continue;
            }
            if (d && playing != s.playing && g_voiceLogs < 300) {
                ++g_voiceLogs;
                Log("voice: slot %d char %d sound %08X %s at frame %u (%u frames after it entered the table)", i, ch,
                    (unsigned)d, playing ? "started playing" : "stopped playing", g_frame, g_frame - s.start);
            }
            s.playing = playing;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
using SeqFn = void(__fastcall*)(void* app, void* edx);
SeqFn g_seqOrig = nullptr;
uint32_t g_seqLastVt = 0;
unsigned g_seqLastN = 0;
void __fastcall Hook_Seq(void* app, void* edx) {
    VoiceScan();
    __try {
        auto a = static_cast<uint8_t*>(app);
        auto b = *reinterpret_cast<uintptr_t**>(a + 0x9D4), e = *reinterpret_cast<uintptr_t**>(a + 0x9D8);
        unsigned n = (unsigned)(e - b);
        uint32_t vt = (n && a[0x7B8]) ? VtableRva(e[-1]) : 0;
        if ((vt != g_seqLastVt || n != g_seqLastN) && g_seqLogs < 600 && BattleCurrent()) {
            ++g_seqLogs;
            Log("netplay: round sequence at frame %u%s: top task vtable %06X, %u tasks", g_frame,
                g_inResim ? " (re-simulated)" : "", vt, n);
        }
        g_seqLastVt = vt;
        g_seqLastN = n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_seqOrig(app, edx);
}
void InstallRoundSequenceLog() { HookGame(0x098D70, &Hook_Seq, &g_seqOrig, "round sequence runner (diagnosis)"); }


// watch_round=3: the round call is queued (0x0DC9C9) once 0x0C1030 ("byte
// [obj+4] > 0") is true for the object the battle mode passes at 0x0DC9AF.
// That turned true a frame apart in the two copies: watch who writes the byte.
using CheckFn = bool(__fastcall*)(void* self);
CheckFn g_checkOrig = nullptr;
uintptr_t g_checkObj = 0;
bool g_checkLast = false;
void SetWatchByte(uintptr_t addr);
bool __fastcall Hook_RoundCheck(void* self) {
    bool r = g_checkOrig(self);
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == base + 0x0DC9B4) {
        auto o = reinterpret_cast<uintptr_t>(self);
        if (o != g_checkObj) {
            g_checkObj = o;
            Log("netplay: round-call check object %08X (vtable %06X), frame %u", (unsigned)o, VtableRva(o), g_frame);
            SetWatchByte(o + 0x5C);  // battle+0x74: phase 23 (win pose) moves on to 27 when it is 2
        }
        if (r != g_checkLast && BattleCurrent())
            Log("netplay: round-call check turned %s at frame %u%s", r ? "true" : "false", g_frame,
                g_inResim ? " (re-simulated)" : "");
        g_checkLast = r;
    }
    return r;
}
void InstallRoundCheckWatch() { HookGame(0x0C1030, &Hook_RoundCheck, &g_checkOrig, "round-call check (diagnosis)"); }

// watch_round=3: every change of the battle phase machine (battle+0x18: current
// +8, requested +0xC, wait counter battle+0x2C) after a battle step, with the
// fight frame - to find the phase that lasts longer in one netplay copy.
void LogBattlePhase(void* battle) {
    static unsigned s_serial = 0, s_logs = 0;
    static int s_cur = -1, s_req = -1, s_wait = -1;
    if (BattleSerial() != s_serial) {
        s_serial = BattleSerial();
        s_logs = 0;
        s_cur = s_req = s_wait = -1;
    }
    __try {
        auto b = static_cast<uint8_t*>(battle);
        int cur = *reinterpret_cast<int*>(b + 0x20), req = *reinterpret_cast<int*>(b + 0x24),
            wait = *reinterpret_cast<int*>(b + 0x2C);
        bool waitEdge = (wait > 0) != (s_wait > 0);
        if ((cur != s_cur || req != s_req || waitEdge) && s_logs < 2000) {
            ++s_logs;
            Log("netplay: battle phase at frame %u%s: %d (requested %d), wait %d, +0x30 %d, +0x58 %d / +0x5C %d", g_frame,
                g_inResim ? " (re-simulated)" : "", cur, req, wait, *reinterpret_cast<int*>(b + 0x30),
                *reinterpret_cast<int*>(b + 0x58), *reinterpret_cast<int*>(b + 0x5C));
        }
        s_cur = cur;
        s_req = req;
        s_wait = wait;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}


// watch_round=3: the win pose (phase 23) also ends when a player presses a
// button: per player, 0x2CA040(slot, 0xFFE) - "pressed" bits [RInput+0x14] -
// called from 0x0DF8D4, and 0x2CA210 ([obj+0x14] of an object from the input
// manager at 0x9F091C) called from 0x0DF919. Logs every non-zero answer with
// the fight frame, so the two netplay copies can be compared.
using PressedFn = bool(__fastcall*)(int slot, unsigned mask);
using Bits14Fn = uint32_t(__fastcall*)(void* self);
PressedFn g_pressedOrig = nullptr;
Bits14Fn g_bits14Orig = nullptr;
bool __fastcall Hook_Pressed(int slot, unsigned mask) {
    bool r = g_pressedOrig(slot, mask);
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == base + 0x0DF8D9 && g_skipLogs < 300) {
        ++g_skipLogs;
        Log("netplay: win pose - pressed check slot %d mask %X -> %d at frame %u%s", slot, mask, (int)r, g_frame,
            g_inResim ? " (re-simulated)" : "");
    }
    return r;
}
uint32_t __fastcall Hook_Bits14(void* self) {
    uint32_t r = g_bits14Orig(self);
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == base + 0x0DF91E && g_skipLogs < 300) {
        ++g_skipLogs;
        Log("netplay: win pose - input manager object %08X (vtable %06X) bits %08X at frame %u%s", (unsigned)(uintptr_t)self,
            VtableRva(reinterpret_cast<uintptr_t>(self)), r, g_frame, g_inResim ? " (re-simulated)" : "");
    }
    return r;
}
void InstallSkipWatch() {
    HookGame(0x2CA040, &Hook_Pressed, &g_pressedOrig, "pressed check (diagnosis)");
    HookGame(0x2CA210, &Hook_Bits14, &g_bits14Orig, "input bits +0x14 (diagnosis)");
}

void InvalidateCharSprites() {
    for (uintptr_t c : g_charObj) {
        if (!c) continue;
        __try {
            auto p = reinterpret_cast<uint8_t*>(c + kPlayerOff);
            unsigned n = p[0x845];
            if (n > 16) n = 16;
            for (unsigned s = 0; s < n; ++s) *reinterpret_cast<uint16_t*>(p + 0x898 + s * 2) = 0xFFFF;
            ++g_spriteCachesReset;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    // (Tried 2026-12-01: calling the animation player once more here to decode
    // the current pose. It made things worse - translucent white boxes at the
    // round start and characters shaking while standing: the update does more
    // than decode.)
}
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

// Hardware write watchpoint (DR0) on one character field, main thread: logs
// the writing code and its callers (first 20 writes).
volatile LONG g_watchHits = 0;
uintptr_t g_watchAddr = 0;
int g_watchKind = 0;      // 0 = character field +0x24B4, 1 = round state [settings+0x18874]
uint32_t g_watchLast = 0xFFFFFFFF;

LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    if (!(c->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    uint32_t now = *reinterpret_cast<uint32_t*>(g_watchAddr);
    if (g_watchKind == 3) {  // the round-call check byte: changes made by game code
        static uintptr_t gb3 = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        now = *reinterpret_cast<uint32_t*>(g_watchAddr);
        if (now == g_watchLast) return EXCEPTION_CONTINUE_EXECUTION;
        g_watchLast = now;
        if (c->Eip < gb3 || c->Eip >= gb3 + 0x45A000) return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_watchKind == 0 && now == 0) return EXCEPTION_CONTINUE_EXECUTION;  // resets: not interesting
    if (g_watchKind == 2) {  // task list end pointer: pushes only
        static uintptr_t gb = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        bool push = now > g_watchLast;
        g_watchLast = now;
        if (!push || c->Eip < gb || c->Eip >= gb + 0x45A000) return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_watchKind == 1) {  // round state: only changes
        if (now == g_watchLast) return EXCEPTION_CONTINUE_EXECUTION;
        g_watchLast = now;
        static uintptr_t gbase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        if (c->Eip < gbase || c->Eip >= gbase + 0x45A000) return EXCEPTION_CONTINUE_EXECUTION;  // a snapshot restore
    }
    if (InterlockedIncrement(&g_watchHits) <= (g_watchKind ? 200 : 30)) {
        static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        char chain[200] = "";
        int n = 0;
        uintptr_t* sp = reinterpret_cast<uintptr_t*>(c->Esp);
        __try {
            for (int i = 0; i < 400 && n < (g_watchKind ? 16 : 6); ++i) {
                uintptr_t v = sp[i];
                if (v > base + 0x1000 && v < base + 0x44E000) {
                    wsprintfA(chain + lstrlenA(chain), " < %06X", (unsigned)(v - base));
                    ++n;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        Log("netplay: watch - %s written by %06X (now %d), frame %u%s%s",
            g_watchKind == 3 ? "battle+0x74 (ends phase 23 at 2)" : g_watchKind == 2 ? "round task list (push)" : g_watchKind ? "round state [settings+0x18874]" : "char field +0x24B4",
            (unsigned)(c->Eip - base), (int)now,
            g_frame, g_inResim ? " (re-simulated)" : "", chain);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

void SetCharWatch(uintptr_t addr) {
    static PVOID s_handler = nullptr;
    if (!s_handler) s_handler = AddVectoredExceptionHandler(1, WatchHandler);
    g_watchAddr = addr;
    g_watchHits = 0;
    CONTEXT c = {};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    HANDLE th = GetCurrentThread();
    if (!GetThreadContext(th, &c)) return;
    c.Dr0 = addr;
    c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1 | (1 << 16) | (3 << 18);  // L0, write, 4 bytes
    BOOL ok = SetThreadContext(th, &c);
    Log("netplay: hardware watch on %08X (%s) %s", (unsigned)addr,
        g_watchKind == 2 ? "round task list end" : g_watchKind ? "round state" : "char +0x24B4",
        ok ? "set" : "FAILED");
}

void SetWatchByte(uintptr_t addr) {  // DR0, 1-byte writes, this thread
    static PVOID s_handler = nullptr;
    if (!s_handler) s_handler = AddVectoredExceptionHandler(1, WatchHandler);
    g_watchAddr = addr;
    g_watchHits = 0;
    g_watchKind = 3;
    g_watchLast = *reinterpret_cast<uint32_t*>(addr);
    CONTEXT c = {};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    HANDLE th = GetCurrentThread();
    if (!GetThreadContext(th, &c)) return;
    c.Dr0 = addr;
    c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1 | (1 << 16) | (3 << 18);  // L0, write, 4 bytes
    BOOL ok = SetThreadContext(th, &c);
    Log("netplay: hardware watch on %08X (battle+0x74) %s", (unsigned)addr, ok ? "set" : "FAILED");
}

// True if obj's class (MSVC RTTI: vtable[-1] -> complete object locator,
// +0x0C -> type descriptor, name at +0x08) is an "LCharacter_..." class.
bool IsCharacterObject(uintptr_t obj) {
    static uintptr_t s_yes[8], s_no[64];
    static int s_nYes = 0, s_nNo = 0;
    __try {
        uintptr_t vt = *reinterpret_cast<uintptr_t*>(obj);
        for (int i = 0; i < s_nYes; ++i)
            if (s_yes[i] == vt) return true;
        for (int i = 0; i < s_nNo; ++i)
            if (s_no[i] == vt) return false;
        uintptr_t col = *reinterpret_cast<uintptr_t*>(vt - 4);
        uintptr_t td = *reinterpret_cast<uintptr_t*>(col + 0x0C);
        const char* name = reinterpret_cast<const char*>(td + 8);
        bool yes = strncmp(name, ".?AVLCharacter_", 15) == 0;
        if (yes && s_nYes < 8) s_yes[s_nYes++] = vt;
        if (!yes && s_nNo < 64) s_no[s_nNo++] = vt;
        return yes;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t g_charCand[2] = {};

// Netplay: an object made a display draw (0x22F30C) - if it is a character,
// remember it (the trace needs both characters).
void NoteCharCandidate(uintptr_t obj) {
    if (g_charBattle != BattleSerial()) {  // a new fight: forget the previous fight's characters
        g_charBattle = BattleSerial();
        g_charObj[0] = g_charObj[1] = 0;
        g_charCand[0] = g_charCand[1] = 0;
    }
    if (g_charObj[0] || !obj || !IsCharacterObject(obj)) return;
    if (g_charCand[0] == obj || g_charCand[1] == obj) return;
    if (!g_charCand[0]) {
        g_charCand[0] = obj;
        return;
    }
    g_charCand[1] = obj;
}

void CaptureCharObjects(unsigned callsSeen) {
    (void)callsSeen;
    unsigned battle = BattleSerial();
    if (battle != g_charBattle) {
        g_charBattle = battle;
        g_charObj[0] = g_charObj[1] = 0;
        g_charCand[0] = g_charCand[1] = 0;
    }
    if (g_charObj[0] || !g_charCand[0] || !g_charCand[1]) return;
    uintptr_t found[2] = {g_charCand[0], g_charCand[1]};
    // Same order in both games: by vtable (the character class), then address offset.
    if (VtableRva(found[0]) > VtableRva(found[1])) {
        uintptr_t t = found[0];
        found[0] = found[1];
        found[1] = t;
    }
    g_charObj[0] = found[0];
    g_charObj[1] = found[1];
    // SetCharWatch(found[0] + 0x24B4): hardware watchpoint used in the desync hunt - off (an
    // exception on every write of that field, replays included)
    if (g_watchRound) {  // [rollback] watch_round=1: who ends the KO / intro stretch
        __try {
            auto app = *static_cast<uint8_t**>(GameRva(0x5F0860));
            auto set = app ? *reinterpret_cast<uint8_t**>(app + 0x9E4) : nullptr;
            if (g_watchRoundMode == 3) {
                // armed by the round-call check hook
            } else if (set && g_watchRoundMode == 2) {  // who adds tasks to the round task list
                g_watchKind = 2;
                g_watchLast = *reinterpret_cast<uint32_t*>(app + 0x9D8);
                SetCharWatch(reinterpret_cast<uintptr_t>(app + 0x9D8));
            } else if (set) {
                g_watchKind = 1;
                g_watchLast = *reinterpret_cast<uint32_t*>(set + 0x18874);
                SetCharWatch(reinterpret_cast<uintptr_t>(set + 0x18874));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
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
        USHORT got = (g_diag || (g_netActive && DiagOn())) ? RtlCaptureStackBackTrace(0, 16, frames, nullptr) : 0;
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
        NoteCharCandidate(callerEsi);  // the character trace finds the characters here
        uintptr_t alt = SoundRngFor(obj);
        if (alt) {
            ++g_displayDrawsRedirected;
            return alt;
        }
    }
    if (obj && g_inSoundPick && (g_netActive || g_active)) {
        ++g_soundPicksRedirected;
        return SoundPickRng(obj);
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
    // Netplay: stage props (LStgobj_*: mini UFOs, police car, cat, ...; their
    // code is 0x253000..0x266000) draw from the fight's generator, but the game
    // updates them in an order that depends on their heap addresses, which
    // differ between the two games. Same draws, handed to different props: a
    // 1-in-256 roll at frame 141 started a different UFO in each game and the
    // fight's random sequence split (two-game test, fight 2). Props are scenery,
    // so their draws go to the private generator.
    // The stage's background manager (BGStageManager, vtable 0x55FCEC; draws
    // at 0x28A1A2 / 0x28A25B) also draws from the fight's generator on some
    // stages - and the two games may show different stages: one more draw on
    // one side at frame 4470 (two-copy test, fight 3). Scenery as well.
    if (obj && g_netActive) {
        uint32_t who = (retRva == 0x34F670 && g_rangeCaller) ? g_rangeCaller : retRva;
        if ((who >= 0x253000 && who < 0x266000) || (callerEsi && VtableRva(callerEsi) == 0x55FCEC)) {
            uintptr_t alt = SoundRngFor(obj);
            if (alt) {
                ++g_stageDrawsRedirected;
                return alt;
            }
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
    if (g_soundPicksRedirected || g_effectDrawsRedirected || g_displayDrawsRedirected || g_stageDrawsRedirected)
        Log("  private generator: %u sound variant picks, %u effect-object draws, %u display draws, %u stage-prop "
            "draws (kept off the fight's sequence)",
            g_soundPicksRedirected, g_effectDrawsRedirected, g_displayDrawsRedirected, g_stageDrawsRedirected);
    g_soundPicksRedirected = g_effectDrawsRedirected = g_displayDrawsRedirected = g_stageDrawsRedirected = 0;
    if (g_pixelFillsSkipped || g_spriteCachesReset)
        Log("  replays: %u sprite pixel fills skipped, %u character sprite caches reset; after a replay: %u characters decoded live first, %u buffers decoded again before the draw (%u lost); %ld buffers known, %u decodes without room",
            g_pixelFillsSkipped, g_spriteCachesReset, g_spriteChecksClean, g_fillsRedone, g_fillsLost, g_numSpriteBufs,
            g_spriteBufsFull);
    g_spriteBufsFull = 0;
    g_pixelFillsSkipped = g_spriteCachesReset = g_spriteChecksClean = g_fillsRedone = g_fillsLost = 0;
    if (g_gcCatchUps)
        Log("  draw cleanup: %u catch-ups for frames run without a draw, %u waiting resources moved on, %u released at once", g_gcCatchUps,
            g_gcEntriesAdvanced, g_gcReleased);
    g_gcCatchUps = g_gcEntriesAdvanced = g_gcReleased = 0;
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
    if (!DiagOn()) return false;  // the snapshot ring is only filled with diagnostics on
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

namespace mod {
// The two fighters' classes (vtable RVAs, P1 then P2), once the netplay driver
// has found them (frame 20 on); false before.
bool RollbackCharClasses(uint32_t out[2]) {
    if (!g_charObj[0] || !g_charObj[1]) return false;
    out[0] = VtableRva(g_charObj[0]);
    out[1] = VtableRva(g_charObj[1]);
    return true;
}
}  // namespace mod

namespace mod {
// Fight-start alignment (diagnosis): the first 30 battle updates of each fight,
// logged before each update - netplay frame (or none yet), the battle's phase
// machine (object at battle+0x18: "just changed" +4, current +8, requested
// +0x0C; frames to wait +0x2C), the round state and the two characters'
// classes. One copy's frame 0 began a battle update earlier than the other's.
void NoteBattleUpdateStart(void* battle) {
    if (!DiagOn()) return;
    static unsigned s_serial = 0, s_n = 0;
    if (BattleSerial() != s_serial) {
        s_serial = BattleSerial();
        s_n = 0;
    }
    if (++s_n > 30 || !NetplayEnabled()) return;
    __try {
        auto b = static_cast<uint8_t*>(battle);
        auto app = *static_cast<uint8_t**>(GameRva(0x5F0860));
        auto set = app ? *reinterpret_cast<uint8_t**>(app + 0x9E4) : nullptr;
        int round = set ? *reinterpret_cast<int*>(set + 0x18874) : -1;
        char frame[24];
        if (g_netActive) wsprintfA(frame, "netplay frame %u", g_frame);
        else lstrcpyA(frame, "before netplay");
        Log("fight start: battle update %u (%s%s) - phase %d -> %d (changed %d, wait %d), round state %d, characters "
            "%06X / %06X",
            s_n, frame, g_inResim ? ", re-simulated" : "", *reinterpret_cast<int*>(b + 0x20),
            *reinterpret_cast<int*>(b + 0x24), (int)*reinterpret_cast<int8_t*>(b + 0x1C), *reinterpret_cast<int*>(b + 0x2C),
            round, g_charObj[0] ? VtableRva(g_charObj[0]) : 0, g_charObj[1] ? VtableRva(g_charObj[1]) : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
}  // namespace mod
