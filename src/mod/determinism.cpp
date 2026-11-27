#include "determinism.h"

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <MinHook.h>

#include "allocprof.h"
#include "battle.h"
#include "clockprobe.h"
#include "hooks.h"
#include "log.h"
#include "macro.h"
#include "netplay.h"
#include "pacing.h"
#include "rollback.h"
#include "rva.h"
#include "savestate.h"

namespace mod {
namespace {

// ---- input queue hook ----------------------------------------------------------------
// 0x2CA770: bool __thiscall InputQueue::pop(State* out), ret 4. Pops one 0x34-byte
// device state from a 5-slot ring filled by another thread; called by
// RInput::update (0x2CA560) once per latch.
constexpr int kStateBytes = 0x34;
using PopFn = bool(__fastcall*)(void* queue, int edx, void* out);
PopFn g_pop = nullptr;

struct Pop {
    void* queue;
    unsigned frame;
    bool ok;
    unsigned char data[kStateBytes];
};
Pop* g_pops = nullptr;
int g_numPops = 0, g_capPops = 0;
int g_cursor = 0;
bool g_outOfSync = false;

// ---- test state --------------------------------------------------------------------------
enum Stage { kIdle, kArm, kRecord, kReplay1, kReplay2 };
Stage g_stage = kIdle;
int g_frames = 600;  // battle steps per run
int g_step = 0;      // steps completed in the current run
void* g_battle = nullptr;

struct Region {
    unsigned char* base;
    unsigned size;
    int firstPage;
    int pages;
};
Region g_regions[3];
int g_pages = 0;  // pages per frame snapshot

// 32-bit page hashes: run A and run B are stored [frame * g_pages + page];
// run C is compared on the fly (600 frames x ~24.7k pages x 2 runs = ~118 MB).
uint32_t* g_hashA = nullptr;
uint32_t* g_hashB = nullptr;
uint32_t* g_rowC = nullptr;

// Per-frame counts, filled during run C.
int* g_ab = nullptr;      // pages A != B
int* g_abOnly = nullptr;  // of those, B == C (consistent after every load)
int* g_bc = nullptr;      // pages B != C (differ between identical replays)

// Per-page stats, filled during run C.
uint32_t* g_rowPre = nullptr;     // hashes right before the battle step
uint16_t* g_bcFrames = nullptr;   // frames this page differed B vs C
uint16_t* g_stepWrites = nullptr; // frames this page changed *inside* the battle step
int* g_bcFirst = nullptr;         // first frame it differed B vs C

// Page lists kept for the report (first frame of each kind, plus last frame).
constexpr int kMaxListed = 64;
struct PageList {
    int frame = -1;
    int n = 0;
    int pages[kMaxListed];
};
PageList g_firstBC, g_firstABonly, g_lastABonly;

// Byte-level evidence for pages that differ between the two replays: during
// run B, copy pages that differ from A (first occurrence); during run C, diff
// the same frame's page against the copy.
constexpr int kMaxCaptures = 48;
struct Capture {
    int page;
    int frame;
    unsigned char* bytes;   // run B content
    bool diffed;
    int ranges;             // differing dword ranges found
    unsigned rangeOff[8];   // byte offset in page
    unsigned rangeLen[8];   // bytes
    uint32_t valB[8], valC[8];
};
Capture g_caps[kMaxCaptures];
int g_numCaps = 0;

int RunIndex() { return g_stage == kRecord ? 0 : g_stage == kReplay1 ? 1 : g_stage == kReplay2 ? 2 : -1; }

// Every input queue seen (they live in the startup frame). Savestates keep
// their bytes live: the queue pairs with a kernel semaphore counting free
// slots (producer push at 0x2C27A0 waits on [queue+0x18]), which a memory
// restore cannot roll back.
void* g_queues[8];
int g_numQueues = 0;

void NoteQueue(void* q) {
    for (int i = 0; i < g_numQueues; ++i) {
        if (g_queues[i] == q) return;
    }
    if (g_numQueues < 8) g_queues[g_numQueues++] = q;
}

bool RealPop(void* queue, void* out) { return g_pop(queue, 0, out); }

bool __fastcall Hook_Pop(void* queue, int edx, void* out) {
    NoteQueue(queue);
    bool handled;
    if (NetplayPop(queue, out, &handled)) return handled;
    if (MacroPop(queue, out, &handled)) return handled;
    if (RollbackPop(queue, out, &RealPop, &handled)) return handled;
    int run = RunIndex();
    if (run == 0 && g_step < g_frames) {
        bool r = g_pop(queue, edx, out);
        if (g_numPops == g_capPops) {
            g_capPops = g_capPops ? g_capPops * 2 : 4096;
            g_pops = static_cast<Pop*>(realloc(g_pops, g_capPops * sizeof(Pop)));
        }
        Pop& p = g_pops[g_numPops++];
        p.queue = queue;
        p.frame = (unsigned)g_step;
        p.ok = r;
        if (r) memcpy(p.data, out, kStateBytes);
        return r;
    }
    if ((run == 1 || run == 2) && !g_outOfSync && g_step < g_frames) {
        if (g_cursor < g_numPops && g_pops[g_cursor].queue == queue) {
            // Still pop the real queue (into scratch) so its free-slot
            // semaphore stays balanced; skipping this left the producer with
            // no free slots and killed input after the test.
            unsigned char scratch[kStateBytes];
            g_pop(queue, edx, scratch);
            const Pop& p = g_pops[g_cursor++];
            if (p.ok) memcpy(out, p.data, kStateBytes);
            return p.ok;
        }
        g_outOfSync = true;
        Log("determinism: input replay out of sync at frame %d (pop %d of %d) - replaying live input from here",
            g_step, g_cursor, g_numPops);
    }
    return g_pop(queue, edx, out);
}

// ---- RNG call trace ----------------------------------------------------------------------
// Every RRandomXor32 generator call (xorshift128, state at +4..+0x10) during the
// three runs: frame, caller, object, state before the call, thread. The report
// shows the first call where replays B and C differ.
struct RngCall {
    uint16_t frame;
    uint8_t slot;
    uint8_t otherThread;
    uint32_t obj;
    uint32_t ret;    // caller RVA (or absolute if outside game.exe)
    uint32_t state;  // [obj+4] before the call
};
constexpr int kRngSlots = 9;
const uint32_t kRngRvas[kRngSlots] = {0x34F740, 0x34F6A0, 0x34F6C0, 0x34F710, 0x34F750,
                                      0x34F800, 0x34F870, 0x34F790, 0x34F880};
const int kRngVfunc[kRngSlots] = {2, 3, 6, 7, 8, 9, 10, 11, 12};
constexpr int kRngCap = 1 << 17;
RngCall* g_rng[3] = {};
volatile LONG g_rngCount[3] = {};
DWORD g_renderTid = 0;
uintptr_t g_gameBase = 0;

}  // namespace
}  // namespace mod

extern "C" void* g_rngOrig[mod::kRngSlots];
void* g_rngOrig[mod::kRngSlots];

// Returns a replacement `this` for the call (render-side RNG copy), or 0.
// callerEsi: the caller's esi (often its `this`; diagnostics only).
extern "C" uintptr_t __cdecl RecordRng(int slot, uintptr_t obj, uintptr_t ret, uintptr_t callerEsi) {
    using namespace mod;
    uint32_t r = (uint32_t)((ret >= g_gameBase && ret < g_gameBase + 0x800000) ? ret - g_gameBase : ret);
    if (uintptr_t alt = RollbackRngRedirect(obj, callerEsi, r)) return alt;  // drawing-side / private call in a fight
    if (RollbackActive()) {
        RollbackNoteRng(slot, r, obj ? *reinterpret_cast<uint32_t*>(obj + 4) : 0, (unsigned)callerEsi, obj);
    }
    int run = RunIndex();
    if (run < 0 || g_step >= g_frames || !g_rng[run]) return 0;
    LONG i = InterlockedIncrement(&g_rngCount[run]) - 1;
    if (i >= kRngCap) return 0;
    RngCall& c = g_rng[run][i];
    c.frame = (uint16_t)g_step;
    c.slot = (uint8_t)slot;
    c.otherThread = GetCurrentThreadId() != g_renderTid;
    c.obj = (uint32_t)obj;
    c.ret = (uint32_t)((ret >= g_gameBase && ret < g_gameBase + 0x800000) ? ret - g_gameBase : ret);
    c.state = obj ? *reinterpret_cast<uint32_t*>(obj + 4) : 0;
    return 0;
}

// thiscall thunks: save all registers, record (slot, ecx, return address), then
// swap the saved ecx (pushad slot +24) for RecordRng's replacement if nonzero.
#define RNG_THUNK(i)                                                      \
    extern "C" __declspec(naked) void RngThunk##i() {                     \
        __asm pushad                                                      \
        __asm push dword ptr [esp + 4]                                    \
        __asm push dword ptr [esp + 36]                                   \
        __asm push ecx                                                    \
        __asm push i                                                      \
        __asm call RecordRng                                              \
        __asm add esp, 16                                                 \
        __asm mov edx, dword ptr [esp + 24]                               \
        __asm test eax, eax                                               \
        __asm cmovz eax, edx                                              \
        __asm mov dword ptr [esp + 24], eax                               \
        __asm popad                                                      \
        __asm jmp dword ptr [g_rngOrig + i * 4]                           \
    }
RNG_THUNK(0) RNG_THUNK(1) RNG_THUNK(2) RNG_THUNK(3) RNG_THUNK(4) RNG_THUNK(5) RNG_THUNK(6) RNG_THUNK(7) RNG_THUNK(8)

namespace mod {
namespace {

void (*const kRngThunks[kRngSlots])() = {&RngThunk0, &RngThunk1, &RngThunk2, &RngThunk3, &RngThunk4,
                                         &RngThunk5, &RngThunk6, &RngThunk7, &RngThunk8};

void RngInstall() {
    g_gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    int ok = 0;
    for (int i = 0; i < kRngSlots; ++i) {
        void* target = GameRva(kRngRvas[i]);
        if (MH_CreateHook(target, reinterpret_cast<void*>(kRngThunks[i]), &g_rngOrig[i]) == MH_OK &&
            MH_EnableHook(target) == MH_OK)
            ++ok;
        else
            Log("determinism: could not hook RRandomXor32::v%d at 0x%06X", kRngVfunc[i], kRngRvas[i]);
    }
    for (int r = 0; r < 3; ++r)
        g_rng[r] = static_cast<RngCall*>(VirtualAlloc(nullptr, kRngCap * sizeof(RngCall), MEM_COMMIT | MEM_RESERVE,
                                                       PAGE_READWRITE));
    Log("determinism: RNG trace hooks %d/%d", ok, kRngSlots);
}

void LogRngCall(char tag, int i, const RngCall& c) {
    Log("      %c #%6d frame %4u  v%-2d obj %08X  state %08X  from 0x%06X%s", tag, i, c.frame, kRngVfunc[c.slot], c.obj,
        c.state, c.ret, c.otherThread ? "  [other thread]" : "");
}

void RngCompare(int x, int y, const char* what) {
    int nx = (int)g_rngCount[x] < kRngCap ? (int)g_rngCount[x] : kRngCap;
    int ny = (int)g_rngCount[y] < kRngCap ? (int)g_rngCount[y] : kRngCap;
    int n = nx < ny ? nx : ny;
    int i = 0;
    for (; i < n; ++i) {
        const RngCall &a = g_rng[x][i], &b = g_rng[y][i];
        if (a.frame != b.frame || a.slot != b.slot || a.obj != b.obj || a.ret != b.ret || a.state != b.state) break;
    }
    if (i == n && nx == ny) {
        Log("  RNG %s: identical, %d calls", what, nx);
        return;
    }
    Log("  RNG %s: first difference at call #%d (of %d / %d calls):", what, i, nx, ny);
    for (int k = (i > 4 ? i - 4 : 0); k < i + 4; ++k) {
        if (k < nx) LogRngCall((char)('A' + x), k, g_rng[x][k]);
        if (k < ny) LogRngCall((char)('A' + y), k, g_rng[y][k]);
    }
}

void RngReport() {
    for (int r = 0; r < 3; ++r) {
        int n = (int)g_rngCount[r] < kRngCap ? (int)g_rngCount[r] : kRngCap;
        int other = 0;
        for (int i = 0; i < n; ++i) other += g_rng[r][i].otherThread;
        Log("  RNG run %c: %ld calls%s, %d from other threads", 'A' + r, g_rngCount[r],
            g_rngCount[r] > kRngCap ? " (trace full)" : "", other);
    }
    RngCompare(1, 2, "B vs C");
    RngCompare(0, 1, "A vs B");
}

// ---- hashing ---------------------------------------------------------------------------------
uint32_t HashPage(const unsigned char* p) {
    const uint32_t* w = reinterpret_cast<const uint32_t*>(p);
    uint32_t a = 0x811C9DC5u, b = 0x9747B28Cu;
    for (int i = 0; i < 1024; i += 2) {
        a = (a ^ w[i]) * 0x01000193u;
        b = (b ^ w[i + 1]) * 0x9E3779B1u;
    }
    return a ^ ((b << 13) | (b >> 19));
}

const unsigned char* PagePtr(int page, unsigned char* tmp) {
    for (const Region& r : g_regions) {
        if (page < r.firstPage || page >= r.firstPage + r.pages) continue;
        unsigned off = (unsigned)(page - r.firstPage) * 4096;
        if (off + 4096 <= r.size) return r.base + off;
        memset(tmp, 0, 4096);  // partial last page
        memcpy(tmp, r.base + off, r.size - off);
        return tmp;
    }
    return nullptr;
}

void HashAll(uint32_t* out) {
    unsigned char tmp[4096];
    for (int p = 0; p < g_pages; ++p) out[p] = HashPage(PagePtr(p, tmp));
}

void Abort(const char* why) {
    Log("determinism: test aborted - %s", why);
    BeepAsync(300, 200, 2);
    g_stage = kIdle;
}

template <typename T>
T* Alloc(size_t count) {
    return static_cast<T*>(VirtualAlloc(nullptr, count * sizeof(T), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
}
template <typename T>
void Free(T*& p) {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    p = nullptr;
}

bool SetupRegions() {
    g_pages = 0;
    for (int i = 0; i < 3; ++i) {
        Region& r = g_regions[i];
        if (!SaveStateRegion(i, &r.base, &r.size)) return false;
        r.firstPage = g_pages;
        r.pages = (int)((r.size + 4095) / 4096);
        g_pages += r.pages;
    }
    Free(g_hashA);
    Free(g_hashB);
    Free(g_rowC);
    Free(g_ab);
    Free(g_abOnly);
    Free(g_bc);
    Free(g_rowPre);
    Free(g_bcFrames);
    Free(g_stepWrites);
    Free(g_bcFirst);
    for (int i = 0; i < g_numCaps; ++i) Free(g_caps[i].bytes);
    g_numCaps = 0;
    g_firstBC = g_firstABonly = g_lastABonly = PageList();
    g_hashA = Alloc<uint32_t>(size_t(g_frames) * g_pages);
    g_hashB = Alloc<uint32_t>(size_t(g_frames) * g_pages);
    g_rowC = Alloc<uint32_t>(g_pages);
    g_ab = Alloc<int>(g_frames);
    g_abOnly = Alloc<int>(g_frames);
    g_bc = Alloc<int>(g_frames);
    g_rowPre = Alloc<uint32_t>(g_pages);
    g_bcFrames = Alloc<uint16_t>(g_pages);
    g_stepWrites = Alloc<uint16_t>(g_pages);
    g_bcFirst = Alloc<int>(g_pages);
    return g_hashA && g_hashB && g_rowC && g_ab && g_abOnly && g_bc && g_rowPre && g_bcFrames && g_stepWrites &&
           g_bcFirst;
}

// Run B: copy pages that differ from A (first occurrence of each page).
void CaptureB(int frame, const uint32_t* a, const uint32_t* b) {
    if (g_numCaps >= kMaxCaptures) return;
    unsigned char tmp[4096];
    for (int p = 0; p < g_pages && g_numCaps < kMaxCaptures; ++p) {
        if (a[p] == b[p]) continue;
        bool have = false;
        for (int i = 0; i < g_numCaps && !have; ++i) have = g_caps[i].page == p;
        if (have) continue;
        Capture& c = g_caps[g_numCaps];
        c = Capture();
        c.page = p;
        c.frame = frame;
        c.bytes = Alloc<unsigned char>(4096);
        if (!c.bytes) return;
        memcpy(c.bytes, PagePtr(p, tmp), 4096);
        ++g_numCaps;
    }
}

// Run C: byte-diff captured pages at their capture frame.
void DiffC(int frame) {
    unsigned char tmp[4096];
    for (int i = 0; i < g_numCaps; ++i) {
        Capture& c = g_caps[i];
        if (c.frame != frame || c.diffed) continue;
        c.diffed = true;
        const uint32_t* now = reinterpret_cast<const uint32_t*>(PagePtr(c.page, tmp));
        const uint32_t* was = reinterpret_cast<const uint32_t*>(c.bytes);
        for (int w = 0; w < 1024 && c.ranges < 8;) {
            if (now[w] == was[w]) {
                ++w;
                continue;
            }
            int e = w + 1;
            while (e < 1024 && now[e] != was[e]) ++e;
            c.rangeOff[c.ranges] = (unsigned)w * 4;
            c.rangeLen[c.ranges] = (unsigned)(e - w) * 4;
            c.valB[c.ranges] = was[w];
            c.valC[c.ranges] = now[w];
            ++c.ranges;
            w = e;
        }
    }
}

void Note(PageList& l, int frame, int page) {
    if (l.frame != frame) {
        l.frame = frame;
        l.n = 0;
    }
    if (l.n < kMaxListed) l.pages[l.n++] = page;
}

// Run C, after each step: compare against A and B, fill counts and lists.
void CompareC(int f) {
    HashAll(g_rowC);
    const uint32_t* a = g_hashA + size_t(f) * g_pages;
    const uint32_t* b = g_hashB + size_t(f) * g_pages;
    int ab = 0, only = 0, bc = 0;
    bool firstBC = g_firstBC.frame < 0, firstOnly = g_firstABonly.frame < 0;
    for (int p = 0; p < g_pages; ++p) {
        bool dab = a[p] != b[p], dbc = b[p] != g_rowC[p];
        ab += dab;
        bc += dbc;
        if (g_rowPre[p] != g_rowC[p] && g_stepWrites[p] < 0xFFFF) ++g_stepWrites[p];
        if (dbc) {
            if (!g_bcFrames[p]) g_bcFirst[p] = f;
            if (g_bcFrames[p] < 0xFFFF) ++g_bcFrames[p];
        }
        if (dab && !dbc) {
            ++only;
            if (firstOnly) Note(g_firstABonly, f, p);
            if (f == g_frames - 1) Note(g_lastABonly, f, p);
        }
        if (dbc && firstBC) Note(g_firstBC, f, p);
    }
    if (g_firstBC.frame != f && firstBC) g_firstBC.frame = -1;  // nothing noted this frame
    if (g_firstABonly.frame != f && firstOnly) g_firstABonly.frame = -1;
    g_ab[f] = ab;
    g_abOnly[f] = only;
    g_bc[f] = bc;
    DiffC(f);
}

// ---- report ------------------------------------------------------------------------------------
void Describe(int page, char* out, int n) {
    for (int i = 0; i < 3; ++i) {
        const Region& r = g_regions[i];
        if (page < r.firstPage || page >= r.firstPage + r.pages) continue;
        unsigned off = (unsigned)(page - r.firstPage) * 4096;
        uintptr_t addr = reinterpret_cast<uintptr_t>(r.base) + off;
        if (i == 0) {
            wsprintfA(out, ".data RVA 0x%06X", (unsigned)(addr - reinterpret_cast<uintptr_t>(GameRva(0))));
        } else if (i == 1) {
            wsprintfA(out, "startup frame +0x%X (%08X)", off, (unsigned)addr);
        } else {
            char d[200];
            AllocProfDescribe(addr, d, sizeof(d));
            wsprintfA(out, "Main %08X: %s", (unsigned)addr, d);
        }
        return;
    }
    lstrcpynA(out, "?", n);
}

uintptr_t PageAddr(int page) {
    for (const Region& r : g_regions) {
        if (page >= r.firstPage && page < r.firstPage + r.pages)
            return reinterpret_cast<uintptr_t>(r.base) + (unsigned)(page - r.firstPage) * 4096;
    }
    return 0;
}

void LogList(const PageList& l) {
    for (int i = 0; i < l.n;) {
        int j = i + 1;
        while (j < l.n && l.pages[j] == l.pages[j - 1] + 1) ++j;
        char d[320];
        Describe(l.pages[i], d, sizeof(d));
        Log("    %d page(s): %s", j - i, d);
        // byte-level evidence, if this page was captured and differed B vs C
        for (int c = 0; c < g_numCaps; ++c) {
            const Capture& cap = g_caps[c];
            if (cap.page < l.pages[i] || cap.page >= l.pages[i] + (j - i) || !cap.ranges) continue;
            uintptr_t base = PageAddr(cap.page);
            for (int r = 0; r < cap.ranges; ++r) {
                uintptr_t a = base + cap.rangeOff[r];
                char where[64];
                if (cap.page < g_regions[0].firstPage + g_regions[0].pages)
                    wsprintfA(where, "RVA 0x%06X", (unsigned)(a - reinterpret_cast<uintptr_t>(GameRva(0))));
                else
                    wsprintfA(where, "%08X", (unsigned)a);
                Log("        %s, %u bytes: B %08X -> C %08X", where, cap.rangeLen[r], cap.valB[r], cap.valC[r]);
            }
        }
        i = j;
    }
}

// Groups every page that ever differed between the two replays by owner, and
// says whether the battle step itself writes it.
struct Owner {
    int region;          // 0 .data, 1 startup frame, 2 Main
    unsigned caller, modeVt;
    int phase;           // -1 untracked
    int pages, simPages, frames, first;
    uintptr_t sample;
    unsigned blockSize;
};

void OwnerSummary() {
    constexpr int kMaxOwners = 96;
    static Owner owners[kMaxOwners];
    int n = 0, total = 0, totalSim = 0;
    for (int p = 0; p < g_pages; ++p) {
        if (!g_bcFrames[p]) continue;
        ++total;
        bool sim = g_stepWrites[p] > 0;
        totalSim += sim;
        Owner key = {};
        key.phase = -1;
        for (int r = 0; r < 3; ++r) {
            if (p >= g_regions[r].firstPage && p < g_regions[r].firstPage + g_regions[r].pages) key.region = r;
        }
        uintptr_t addr = PageAddr(p);
        if (key.region == 2) {
            AllocInfo info;
            if (AllocProfFind(addr, &info)) {
                key.caller = info.caller;
                key.modeVt = info.modeVt;
                key.phase = info.phase;
                key.blockSize = info.size;
            }
        }
        int i = 0;
        for (; i < n; ++i) {
            const Owner& o = owners[i];
            if (o.region == key.region && o.caller == key.caller && o.modeVt == key.modeVt && o.phase == key.phase) break;
        }
        if (i == n) {
            if (n == kMaxOwners) continue;
            owners[n] = key;
            owners[n].first = g_bcFirst[p];
            owners[n].sample = addr;
            ++n;
        }
        Owner& o = owners[i];
        ++o.pages;
        o.simPages += sim;
        o.frames += g_bcFrames[p];
        if (g_bcFirst[p] < o.first) o.first = g_bcFirst[p];
    }
    Log("  pages that ever differed between the two replays: %d, of which %d are also written by the battle step "
        "itself (the rest are written only by rendering, audio or other threads)",
        total, totalSim);
    if (!total) return;
    Log("  by owner (pages | written by battle step | first frame | avg frames differing | owner):");
    bool used[kMaxOwners] = {};
    for (int k = 0; k < n && k < 40; ++k) {
        int best = -1;
        for (int i = 0; i < n; ++i) {
            if (!used[i] && (best < 0 || owners[i].pages > owners[best].pages)) best = i;
        }
        used[best] = true;
        const Owner& o = owners[best];
        char what[160];
        if (o.region == 0)
            wsprintfA(what, ".data (e.g. RVA 0x%06X)", (unsigned)(o.sample - reinterpret_cast<uintptr_t>(GameRva(0))));
        else if (o.region == 1)
            lstrcpyA(what, "startup frame (app/manager objects)");
        else if (o.phase < 0)
            wsprintfA(what, "Main, untracked (allocator metadata or pre-tracking), e.g. %08X", (unsigned)o.sample);
        else
            wsprintfA(what, "Main blocks from caller 0x%06X (size %u), mode 0x%06X, allocated during %s",
                      o.caller, o.blockSize, o.modeVt, AllocProfPhaseName(o.phase));
        Log("  %5d | %5d | %5d | %5d | %s", o.pages, o.simPages, o.first, o.frames / o.pages, what);
    }
}

void Report() {
    Log("==== determinism report: %d frames, %d pages hashed per frame (%u KB), %d input pops recorded%s ====",
        g_frames, g_pages, (unsigned)(g_pages * 4), g_numPops, g_outOfSync ? ", REPLAY WENT OUT OF SYNC" : "");
    int maxAB = 0, maxBC = 0, maxOnly = 0;
    int prevAB = -1, prevBC = -1, prevOnly = -1, lines = 0;
    Log("  frame | A!=B pages | of those B==C | B!=C pages   (first 40 lines where a count changes)");
    for (int f = 0; f < g_frames; ++f) {
        if (g_ab[f] > maxAB) maxAB = g_ab[f];
        if (g_bc[f] > maxBC) maxBC = g_bc[f];
        if (g_abOnly[f] > maxOnly) maxOnly = g_abOnly[f];
        if ((g_ab[f] != prevAB || g_bc[f] != prevBC || g_abOnly[f] != prevOnly) && lines < 40) {
            Log("  %5d | %10d | %13d | %10d", f, g_ab[f], g_abOnly[f], g_bc[f]);
            ++lines;
        }
        prevAB = g_ab[f];
        prevBC = g_bc[f];
        prevOnly = g_abOnly[f];
    }
    Log("  max over all frames: A!=B %d, A!=B with B==C %d, B!=C %d (of %d pages). A growing count would mean "
        "diverging game state; a small flat count is bookkeeping noise.",
        maxAB, maxOnly, maxBC, g_pages);
    if (maxAB == 0 && maxBC == 0) {
        Log("  RESULT: all three runs identical for %d frames - fully deterministic.", g_frames);
    } else {
        if (g_firstBC.frame >= 0) {
            OwnerSummary();
            Log("  B != C first at frame %d (differs between two identical replays):", g_firstBC.frame);
            LogList(g_firstBC);
        } else {
            Log("  B == C for every frame: replays are deterministic.");
        }
        if (g_firstABonly.frame >= 0) {
            Log("  A != B with B == C first at frame %d (differs after every load):", g_firstABonly.frame);
            LogList(g_firstABonly);
        }
        if (g_lastABonly.n) {
            Log("  last frame (%d), A != B with B == C:", g_lastABonly.frame);
            LogList(g_lastABonly);
        }
    }
    RngReport();
    ClockProbeReport();
    Log("==== end determinism report ====");
}

}  // namespace

bool DeterminismRealPop(void* queue, void* out) { return g_pop ? g_pop(queue, 0, out) : false; }

int DeterminismInputQueues(void** out, int max) {
    int n = g_numQueues < max ? g_numQueues : max;
    for (int i = 0; i < n; ++i) out[i] = g_queues[i];
    return n;
}

void DeterminismInstall(const wchar_t* iniPath) {
    g_frames = GetPrivateProfileIntW(L"determinism", L"frames", 600, iniPath);
    if (g_frames < 1) g_frames = 1;
    if (g_frames > 1800) g_frames = 1800;
    HookGame(rva::kInputQueuePop, &Hook_Pop, &g_pop, "input queue pop (determinism)");
    RngInstall();
    ClockProbeInstall();
}

bool DeterminismActive() { return g_stage != kIdle; }

void DeterminismRequest() {
    if (g_stage != kIdle) {
        Log("determinism: a test is already running");
        return;
    }
    if (!BattleCurrent()) {
        Log("determinism: start a battle first");
        return;
    }
    g_stage = kArm;
}

void DeterminismBeforeStep() {
    // Hash before the step in *every* run, not just C: the third run of the
    // previous version was slower than the other two and differed from both,
    // which points at frame-time-dependent state. Equal work per frame keeps
    // the runs' timing comparable.
    if (RunIndex() >= 0 && g_step < g_frames) HashAll(g_rowPre);
}

void DeterminismAfterStep() {
    int run = RunIndex();
    if (run < 0 || g_step >= g_frames) return;
    if (run == 0) {
        HashAll(g_hashA + size_t(g_step) * g_pages);
    } else if (run == 1) {
        uint32_t* b = g_hashB + size_t(g_step) * g_pages;
        HashAll(b);
        CaptureB(g_step, g_hashA + size_t(g_step) * g_pages, b);
    } else {
        CompareC(g_step);
    }
    ++g_step;
}

void DeterminismOnFrame() {
    if (g_stage == kIdle) return;
    if (g_stage != kArm && BattleCurrent() != g_battle) {
        Abort("the battle ended");
        return;
    }
    switch (g_stage) {
        case kArm:
            if (!SaveStateSave()) return Abort("save refused (see above)");
            if (!SetupRegions()) return Abort("could not allocate hash buffers");
            g_battle = BattleCurrent();
            g_renderTid = GetCurrentThreadId();
            for (int r = 0; r < 3; ++r) g_rngCount[r] = 0;
            ClockProbeReset();
            g_numPops = 0;
            g_cursor = 0;
            g_outOfSync = false;
            g_step = 0;
            g_stage = kRecord;
            Log("determinism: run A (record) - %d frames from battle frame %u; play normally", g_frames,
                BattleFrameCount());
            BeepAsync(1000, 80, 1);
            break;
        case kRecord:
        case kReplay1:
            if (g_step < g_frames) return;
            if (!SaveStateLoad()) return Abort("load refused (see above)");
            g_stage = g_stage == kRecord ? kReplay1 : kReplay2;
            g_step = 0;
            g_cursor = 0;
            Log("determinism: run %c (replay) from battle frame %u", g_stage == kReplay1 ? 'B' : 'C',
                BattleFrameCount());
            break;
        case kReplay2:
            if (g_step < g_frames) return;
            Report();
            g_stage = kIdle;
            BeepAsync(1000, 80, 2);
            break;
        default:
            break;
    }
}

}  // namespace mod
