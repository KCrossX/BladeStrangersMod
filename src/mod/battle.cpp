#include "battle.h"

#include "allocprof.h"
#include "determinism.h"
#include "rollback.h"
#include "latency.h"
#include "macro.h"
#include "netplay.h"

#include <windows.h>

#include "hooks.h"
#include "log.h"
#include "probes.h"
#include "rva.h"

namespace mod {
namespace {

// LMode::v4 - per-frame update of a game mode. Called as
// `mov ecx, mode; call [vtbl+0x10]`, no stack args, int result.
using ModeUpdateFn = int(__fastcall*)(void* self, void* edx);
ModeUpdateFn g_battleUpdate = nullptr;

LARGE_INTEGER g_freq;
LONGLONG g_updateTicks = 0;
unsigned g_updateCalls = 0;
unsigned g_lastReport = 0;
volatile bool g_wantStack = true;  // scan once on the first call

// Step control lives below with the input latch. Everything runs on the
// render thread: keys are read in OnFrame (after update + present) and take
// effect on the next frame's input update and battle update.

// ---- input latch -------------------------------------------------------------
// RInput::update (0x2CA560), void __thiscall(this). Saves the previous button
// state, polls the device into [this+0x1B4], runs v14 (net override), then
// computes edges: +0x14 pressed, +0x18 released, +0x1C/+0x20 auto-repeat.
// Called from appUpdate (0x2B2BB8) BEFORE the mode update, once per RInput.
// The battle only sees a "press" if this runs exactly once per sim step, so it
// is gated together with the battle update.
using InputUpdateFn = void(__fastcall*)(void* self, void* edx);
InputUpdateFn g_inputUpdate = nullptr;

constexpr int kMaxInputs = 16;
struct InputSeen {
    void* self;
    unsigned frame;
};
InputSeen g_inputs[kMaxInputs];
unsigned g_frameNo = 0;  // advanced in BattleOnFrame (once per presented frame)
unsigned g_skippedInputUpdates = 0;

bool g_paused = false;
int g_stepRequests = 0;
bool g_double = false;
void* g_battle = nullptr;
unsigned g_battleSerial = 0;  // fights started (a new fight may reuse the old address)

bool InBattle() {
    void* current = *static_cast<void**>(GameRva(rva::kCurrentModeGlobal));
    return current && current == g_battle;
}

void RememberInput(void* self) {
    int freeSlot = -1;
    for (int i = 0; i < kMaxInputs; ++i) {
        if (g_inputs[i].self == self) {
            g_inputs[i].frame = g_frameNo;
            return;
        }
        if (freeSlot < 0 && (!g_inputs[i].self || g_frameNo - g_inputs[i].frame > 600)) freeSlot = i;
    }
    if (freeSlot >= 0) g_inputs[freeSlot] = {self, g_frameNo};
}

int g_inLatch = 0;  // >0 while the input latch (RInput::update) runs

void __fastcall Hook_InputUpdate(void* self, void* edx) {
    RememberInput(self);
    // Netplay fight: the latch runs inside the rollback driver (GameApp::v7
    // hook) after the frame's save, with the frame's netplay inputs.
    if (NetplaySessionActive() && InBattle()) return;
    // Paused and no step queued for this frame: leave the latch untouched so
    // presses made while paused register as presses on the stepped frame.
    if (g_paused && g_stepRequests == 0 && InBattle()) {
        ++g_skippedInputUpdates;
        return;
    }
    LatencyOnInputLatch();
    ++g_inLatch;
    g_inputUpdate(self, edx);
    MacroAfterInputUpdate(self);
    --g_inLatch;
}

// Runs the input latch for every RInput updated this frame (for extra sim
// steps within one presented frame).
void AdvanceInputs() {
    ++g_inLatch;
    for (int i = 0; i < kMaxInputs; ++i) {
        if (g_inputs[i].self && g_inputs[i].frame == g_frameNo) g_inputUpdate(g_inputs[i].self, nullptr);
    }
    --g_inLatch;
}

// ---- battle step ---------------------------------------------------------------

unsigned g_battleFrames = 0;
void* g_battleCounted = nullptr;
bool g_inStep = false;  // render thread is inside the battle update

int StepOnce(void* self, void* edx) {
    if (self != g_battleCounted) {  // new battle object -> restart the count
        g_battleCounted = self;
        g_battleFrames = 0;
    }
    ++g_battleFrames;
    AllocProfPreStep();
    DeterminismBeforeStep();
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    g_inStep = true;
    int r = g_battleUpdate(self, edx);
    g_inStep = false;
    QueryPerformanceCounter(&b);
    AllocProfPostStep();
    DeterminismAfterStep();
    g_updateTicks += b.QuadPart - a.QuadPart;
    ++g_updateCalls;
    return r;
}

int __fastcall Hook_BattleUpdate(void* self, void* edx) {
    if (self != g_battle) {  // first update of a new fight: fixed netplay seed
        ++g_battleSerial;
        NetplayOnNewBattle();
    }
    NoteBattleUpdateStart(self);
    g_battle = self;
    if (RollbackActive()) return RollbackFrame(self);
    if (g_wantStack) {
        g_wantStack = false;
        Log("battle update: this=%p", self);
        LogStackScan("LGameMode_battle::v4");
    }

    // Return value 1 = mode finished; the caller (0x091A8E) then tears the
    // mode down. 0 = keep running. Never step again after a 1.
    if (g_paused) {
        if (g_stepRequests == 0) return 0;
        --g_stepRequests;
        return StepOnce(self, edx);
    }
    int r = StepOnce(self, edx);
    if (g_double && r != 1) {
        AdvanceInputs();  // each sim step gets its own input latch
        r = StepOnce(self, edx);
    }
    return r;
}

}  // namespace

void BattleInstall() {
    QueryPerformanceFrequency(&g_freq);
    HookGame(rva::kBattleUpdate, &Hook_BattleUpdate, &g_battleUpdate, "LGameMode_battle::v4 (update)");
    HookGame(rva::kInputUpdate, &Hook_InputUpdate, &g_inputUpdate, "RInput::update (latch)");
}

void BattleRequestStackScan() { g_wantStack = true; }

void BattleTogglePause() {
    g_paused = !g_paused;
    g_stepRequests = 0;
    Log("battle: %s", g_paused ? "PAUSED (F7 = advance one frame)" : "resumed");
}

void BattleStep() {
    if (!g_paused) return;
    ++g_stepRequests;
}

int BattleRawStep(void* self) { return StepOnce(self, nullptr); }
void BattleAdvanceInputs() { AdvanceInputs(); }

int BattleFrameInputs(void** out, int max) {
    int n = 0;
    for (int i = 0; i < kMaxInputs && n < max; ++i) {
        if (g_inputs[i].self && g_inputs[i].frame == g_frameNo) out[n++] = g_inputs[i].self;
    }
    return n;
}

void BattleLatchInputs(void* const* extra, int numExtra) {
    ++g_inLatch;
    void* done[kMaxInputs + 4];
    int nDone = 0;
    auto latch = [&](void* in) {
        if (!in) return;
        for (int i = 0; i < nDone; ++i) {
            if (done[i] == in) return;
        }
        done[nDone++] = in;
        g_inputUpdate(in, nullptr);
    };
    for (int i = 0; i < numExtra && i < 4; ++i) latch(extra[i]);
    for (int i = 0; i < kMaxInputs; ++i) {
        if (g_inputs[i].self && g_inputs[i].frame == g_frameNo) latch(g_inputs[i].self);
    }
    --g_inLatch;
}

// Once the game has left the fight (the current mode is no longer it) the
// battle is forgotten: the next fight can reuse the same address, and before
// this it was not recognised as new (no reseed at its first update, the
// previous fight's character pointers kept - the frozen-frame guard then
// wrote into freed memory: desyncs from frame 0 in fights 3-5).
void* BattleCurrent() {
    if (InBattle()) return g_battle;
    g_battle = nullptr;
    return nullptr;
}
unsigned BattleSerial() { return g_battleSerial; }
bool BattleInStep() { return g_inStep; }
bool BattleInLatch() { return g_inLatch > 0; }
unsigned BattleFrameCount() { return g_battleFrames; }
void BattleSetFrameCount(unsigned n) { g_battleFrames = n; }

void BattleToggleDouble() {
    g_double = !g_double;
    Log("battle: double speed %s", g_double ? "ON" : "OFF");
}

void BattleOnFrame(unsigned frame) {
    ++g_frameNo;
    if (frame - g_lastReport < 300) return;
    g_lastReport = frame;
    if (g_updateCalls == 0) return;

    double avgUs = 1e6 * double(g_updateTicks) / double(g_freq.QuadPart) / g_updateCalls;
    // The app object measures its own update (rva::kAppUpdate) and stores
    // the duration as a float at +0xB0.
    float appUpdateMs = -1.f;
    if (void* app = ProbeLastThis("appUpdate")) appUpdateMs = *reinterpret_cast<float*>(static_cast<char*>(app) + 0xB0);
    int inputs = 0;
    for (int i = 0; i < kMaxInputs; ++i) inputs += (g_inputs[i].self && g_inputs[i].frame == g_frameNo - 1);
    Log("battle update: %u calls, avg %.1f us | game-measured appUpdate %.3f (raw [app+0xB0]) | %d RInputs, "
        "%u latch updates held while paused",
        g_updateCalls, avgUs, appUpdateMs, inputs, g_skippedInputUpdates);
    g_skippedInputUpdates = 0;
    g_updateTicks = 0;
    g_updateCalls = 0;
}

}  // namespace mod
