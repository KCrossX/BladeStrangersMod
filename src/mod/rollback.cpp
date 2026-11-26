#include "rollback.h"

#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "battle.h"
#include "bufbackup.h"
#include "log.h"
#include "pacing.h"
#include "savestate.h"
#include "texbackup.h"

namespace mod {
namespace {

constexpr int kRing = 8;       // reachable saves
constexpr int kBack = 7;       // frames re-simulated per rollback
constexpr int kEvery = 60;     // frames between rollbacks
constexpr int kHist = 16;      // per-frame history slots (>= kRing)
constexpr int kStateBytes = 0x34;
constexpr int kMaxPops = 16;   // input pops per frame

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
};
struct FrameRec {
    unsigned frame;        // sim frame this slot holds
    int numPops;
    Pop pops[kMaxPops];
    uint32_t rngHash;      // fingerprint of the original run
    unsigned rngCalls;
    RngRec calls[kMaxCalls];  // first calls of the original run (diagnostics)
};
FrameRec g_hist[kHist];

bool g_active = false;
bool g_requestToggle = false;
unsigned g_frame = 0;      // next sim frame to step
bool g_injecting = false;  // resimulation: pops come from the history
unsigned g_injectFrame = 0;
int g_injectCursor = 0;
uint32_t g_rngHash = 0;    // running fingerprint of the current step
unsigned g_rngCalls = 0;
RngRec g_calls[kMaxCalls]; // calls of the current step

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
SRWLOCK g_shadowLock = SRWLOCK_INIT;
volatile LONG g_redirected = 0;

// stats
LARGE_INTEGER g_freq;
double g_saveSum = 0, g_saveMax = 0;
unsigned g_saveCount = 0;
double g_breakdown[5];
int g_rollbacks = 0, g_checked = 0, g_mismatch = 0, g_dumps = 0;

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

void Stop(const char* why) {
    if (!g_active) return;
    g_active = false;
    TexBackupEnable(true);
    BufBackupEnable(true);
    Log("rollback test: stopped (%s) after %u frames, %d rollbacks, %d resimulated frames checked, %d RNG mismatches",
        why, g_frame, g_rollbacks, g_checked, g_mismatch);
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

// One step with RNG fingerprinting. Original run: store; resim: compare.
int Step(void* battle, bool resim) {
    g_rngHash = 2166136261u;
    g_rngCalls = 0;
    int r = BattleRawStep(battle);
    FrameRec& rec = Rec(g_frame);
    if (!resim) {
        if (rec.frame != g_frame) rec.numPops = 0;  // slot reused: no pops recorded this frame
        rec.frame = g_frame;
        rec.rngHash = g_rngHash;
        rec.rngCalls = g_rngCalls;
        memcpy(rec.calls, g_calls, sizeof(g_calls));
    } else if (rec.frame == g_frame) {
        ++g_checked;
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
                        Log("    #%2u slot %u from 0x%06X state %08X  esi %08X (vtable 0x%06X)", i, list[i].slot,
                            list[i].ret, list[i].state, list[i].esi, list[i].esiVtable);
                }
            }
        }
    }
    ++g_frame;
    return r;
}

void ReplayLatch(unsigned frame) {
    FrameRec& rec = Rec(frame);
    for (int i = 0; i < rec.numPops; ++i) rec.pops[i].used = false;
    g_injecting = true;
    g_injectFrame = frame;
    g_injectCursor = 0;
    BattleAdvanceInputs();
    g_injecting = false;
}

}  // namespace

void RollbackToggle() { g_requestToggle = true; }
bool RollbackActive() { return g_active; }

void RollbackOnFrame() {
    if (g_requestToggle) {
        g_requestToggle = false;
        if (g_active) {
            Stop("F12");
        } else if (!BattleCurrent()) {
            Log("rollback test: start a battle first");
        } else {
            QueryPerformanceFrequency(&g_freq);
            memset(g_hist, 0, sizeof(g_hist));
            memset(g_breakdown, 0, sizeof(g_breakdown));
            g_frame = 0;
            g_saveSum = g_saveMax = 0;
            g_saveCount = 0;
            g_rollbacks = g_checked = g_mismatch = g_dumps = 0;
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

int RollbackFrame(void* battle) {
    unsigned n = g_frame;
    RingTimes st;
    if (!Save(&st)) {
        Stop("save failed (task busy or not in battle)");
        return BattleRawStep(battle);
    }
    if (st.baseline) Log("rollback test: baseline taken at frame %u", n);

    if (n >= (unsigned)kBack && n % kEvery == 0 && n >= (unsigned)kEvery) {
        LARGE_INTEGER a, b, c, d;
        QueryPerformanceCounter(&a);
        RingTimes lt;
        if (!SaveStateRingLoad(kBack, &lt)) {
            Stop("load failed");
            return Step(battle, false);
        }
        QueryPerformanceCounter(&b);
        // Re-simulate frames n-7 .. n-1 (state restored = before step n-7).
        g_frame = n - kBack;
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
            if (Step(battle, true) == 1) {
                Stop("battle ended during resimulation");
                return 1;
            }
        }
        QueryPerformanceCounter(&c);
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
    return Step(battle, false);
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
        *ret = false;
        return true;
    }
    // Live: pop for real and record it under the frame about to be stepped.
    bool r = realPop(queue, out);
    FrameRec& rec = Rec(g_frame);
    if (rec.frame != g_frame || rec.numPops >= kMaxPops) {
        if (rec.frame != g_frame) {
            rec.frame = g_frame;
            rec.numPops = 0;
        }
    }
    if (rec.numPops < kMaxPops) {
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
    if (g_rngCalls < (unsigned)kMaxCalls)
        g_calls[g_rngCalls] = {(uint8_t)slot, ret, state, callerEsi, VtableRva(callerEsi)};
    uint32_t h = g_rngHash;
    h = (h ^ (uint32_t)slot) * 16777619u;
    h = (h ^ ret) * 16777619u;
    h = (h ^ state) * 16777619u;
    g_rngHash = h;
    ++g_rngCalls;
}

uintptr_t RollbackRngRedirect(uintptr_t obj) {
    if (!g_active || !obj || BattleInStep()) return 0;
    uintptr_t lo = reinterpret_cast<uintptr_t>(&g_shadow[0]);
    uintptr_t hi = reinterpret_cast<uintptr_t>(&g_shadow[kShadows]);
    if (obj >= lo && obj < hi) return 0;  // nested virtual call on a copy
    uintptr_t found = 0;
    AcquireSRWLockExclusive(&g_shadowLock);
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
