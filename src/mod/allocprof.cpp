#include "allocprof.h"

#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "battle.h"
#include "hooks.h"
#include "log.h"
#include "netplay.h"
#include "rollback.h"
#include "rva.h"
#include "stability.h"

namespace mod {
void NoteHeap(void* heap);  // below: remembers the four game heaps by id
void PreAllocRelease(void* heap, size_t size, size_t align);  // below
void ReleaseAllWaitingTexturesFor(size_t size);              // rollback.cpp
namespace {

// ---- game allocator entry points -------------------------------------------
// operator new  0x29CAF0  __fastcall(size)  -> current heap ->v1(size, 4) or CRT
// operator delete 0x29CB50 __fastcall(ptr)  -> current heap ->v2(ptr) or CRT
// RFixedSizeHeap v1 alloc   0x2FF6D0 thiscall(size, align)       ret 8
// RFixedSizeHeap v2 free    0x2FF780 thiscall(ptr)               ret 4
// RFixedSizeHeap v3 realloc 0x2FF7F0 thiscall(ptr, size, align)  ret 0xC
using NewFn = void*(__fastcall*)(size_t size, int edx);
using DeleteFn = void(__fastcall*)(void* p, int edx);
using HeapAllocFn = void*(__fastcall*)(void* heap, int edx, size_t size, size_t align);
using HeapFreeFn = void(__fastcall*)(void* heap, int edx, void* p);
using HeapReallocFn = void*(__fastcall*)(void* heap, int edx, void* p, size_t size, size_t align);
NewFn g_new;
DeleteFn g_delete;
HeapAllocFn g_heapAlloc;
HeapFreeFn g_heapFree;
HeapReallocFn g_heapRealloc;

thread_local uintptr_t t_outerCaller = 0;  // caller of operator new/delete, if any

// ---- environment ----------------------------------------------------------------
uintptr_t g_base;
BYTE* g_mainLo = nullptr;
BYTE* g_mainHi = nullptr;
void* g_mainHeap = nullptr;
DWORD g_renderTid = 0;

void* MainHeapFromContext() {
    // [0x5F3718] -> { bool enabled; RHeap* current; ... }
    auto ctx = *static_cast<BYTE**>(GameRva(rva::kHeapContextGlobal));
    if (!ctx || !ctx[0]) return nullptr;
    return *reinterpret_cast<void**>(ctx + 4);
}

bool AudioLockHeldByMe() {
    auto mgr = *static_cast<BYTE**>(GameRva(rva::kAudioManagerGlobal));
    if (!mgr) return false;
    auto cs = reinterpret_cast<RTL_CRITICAL_SECTION*>(mgr + 0x108);
    return static_cast<DWORD>(reinterpret_cast<uintptr_t>(cs->OwningThread)) == GetCurrentThreadId();
}

uint32_t CurrentModeVtRva() {
    auto mode = *static_cast<uintptr_t**>(GameRva(rva::kCurrentModeGlobal));
    if (!mode) return 0;
    return static_cast<uint32_t>(*mode - g_base);
}

// ---- live block table (open addressing, keyed by pointer) ------------------------
enum Phase : uint8_t { kSimStep = 0, kRenderOther = 1, kOtherThread = 2 };
const char* const kPhaseNames[] = {"sim-step", "render-other", "other-thread"};

struct Block {
    uintptr_t ptr;  // 0 = empty, 1 = tombstone
    uint32_t size;
    uint32_t caller;   // RVA (or absolute if outside game.exe)
    uint32_t modeVt;   // RVA of current mode's vtable at alloc time
    uint32_t frame;
    uint8_t phase;
    uint8_t audio;
};
constexpr uint32_t kTableBits = 20;
constexpr uint32_t kTableSize = 1u << kTableBits;
Block* g_table = nullptr;
uint32_t g_live = 0;
CRITICAL_SECTION g_lock;
unsigned g_frame = 0;

uint32_t Hash(uintptr_t p) { return (uint32_t)((p >> 3) * 2654435761u) >> (32 - kTableBits); }

void Insert(const Block& b) {
    for (uint32_t i = Hash(b.ptr);; i = (i + 1) & (kTableSize - 1)) {
        if (g_table[i].ptr <= 1 || g_table[i].ptr == b.ptr) {
            if (g_table[i].ptr <= 1) ++g_live;
            g_table[i] = b;
            return;
        }
    }
}

void Remove(uintptr_t p) {
    for (uint32_t i = Hash(p);; i = (i + 1) & (kTableSize - 1)) {
        if (g_table[i].ptr == 0) return;
        if (g_table[i].ptr == p) {
            g_table[i].ptr = 1;
            --g_live;
            return;
        }
    }
}

// ---- window counters -----------------------------------------------------------
bool g_window = false;
int g_windowFrames = 0;
constexpr int kWindowFrames = 60;
struct CallerCount {
    uint32_t caller;
    uint32_t allocs, frees, bytes;
    uint8_t phase, audio;
};
constexpr int kMaxCallers = 512;
CallerCount g_callers[kMaxCallers];
int g_numCallers = 0;
uint32_t g_phaseAllocs[3], g_phaseFrees[3], g_audioAllocs;

void CountCaller(uint32_t caller, uint8_t phase, uint8_t audio, bool alloc, uint32_t bytes) {
    for (int i = 0; i < g_numCallers; ++i) {
        CallerCount& c = g_callers[i];
        if (c.caller == caller && c.phase == phase && c.audio == audio) {
            alloc ? ++c.allocs : ++c.frees;
            c.bytes += bytes;
            return;
        }
    }
    if (g_numCallers < kMaxCallers) g_callers[g_numCallers++] = {caller, alloc ? 1u : 0u, alloc ? 0u : 1u, bytes, phase, audio};
}

uint8_t CurrentPhase() {
    if (GetCurrentThreadId() != g_renderTid) return kOtherThread;
    return BattleInStep() ? kSimStep : kRenderOther;
}

uint32_t CallerRva(uintptr_t a) {
    return (a >= g_base && a < g_base + 0x800000) ? (uint32_t)(a - g_base) : (uint32_t)a;
}

void RecordAlloc(void* p, size_t size, uintptr_t ret) {
    if (!p) return;
    Block b;
    b.ptr = reinterpret_cast<uintptr_t>(p);
    b.size = (uint32_t)size;
    b.caller = CallerRva(t_outerCaller ? t_outerCaller : ret);
    b.modeVt = CurrentModeVtRva();
    b.frame = g_frame;
    b.phase = CurrentPhase();
    b.audio = AudioLockHeldByMe();
    EnterCriticalSection(&g_lock);
    Insert(b);
    if (g_window) {
        ++g_phaseAllocs[b.phase];
        g_audioAllocs += b.audio;
        CountCaller(b.caller, b.phase, b.audio, true, b.size);
    }
    LeaveCriticalSection(&g_lock);
}

void RecordFree(void* p, uintptr_t ret) {
    if (!p) return;
    EnterCriticalSection(&g_lock);
    Remove(reinterpret_cast<uintptr_t>(p));
    if (g_window) {
        uint8_t ph = CurrentPhase();
        ++g_phaseFrees[ph];
        CountCaller(CallerRva(t_outerCaller ? t_outerCaller : ret), ph, AudioLockHeldByMe(), false, 0);
    }
    LeaveCriticalSection(&g_lock);
}

// ---- per-heap high-water marks (all RFixedSizeHeaps) ----------------------------
// TLSF splits blocks off the low end of its free space, so everything a heap
// has ever handed out lies below its high-water mark. Savestates copy each
// heap only up to there (plus the arena's last page, where TLSF keeps its end
// sentinel).
struct HighWater {
    void* heap;
    volatile uintptr_t hw;
};
HighWater g_hw[8];

void NoteHighWater(void* heap, void* p, size_t size) {
    if (!p) return;
    StabilityNoteAlloc();
    uintptr_t end = reinterpret_cast<uintptr_t>(p) + size;
    for (HighWater& h : g_hw) {
        if (h.heap == heap || (!h.heap && InterlockedCompareExchangePointer(&h.heap, heap, nullptr) == nullptr)) {
            uintptr_t cur = h.hw;
            while (end > cur) {
                uintptr_t prev = (uintptr_t)InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&h.hw), (LONG)end, (LONG)cur);
                if (prev == cur) break;
                cur = prev;
            }
            return;
        }
    }
}

// ---- hooks --------------------------------------------------------------------------
void* __fastcall Hook_New(size_t size, int edx) {
    uintptr_t saved = t_outerCaller;
    t_outerCaller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    void* r = g_new(size, edx);
    t_outerCaller = saved;
    return r;
}

void __fastcall Hook_Delete(void* p, int edx) {
    uintptr_t saved = t_outerCaller;
    t_outerCaller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    g_delete(p, edx);
    t_outerCaller = saved;
}

// ---- audio allocations outside Main ----------------------------------------------------
// Main-heap allocations made while the audio manager's lock is held (every
// audio method takes it) come from the game's own CRT malloc instead, so
// savestates and rollback never rewrite memory that XAudio2's thread calls
// into. Block format matches operator new's CRT fallback: [p-4] = raw malloc
// pointer, which the game's operator delete frees for any pointer outside the
// heap; [p-8] = size (for realloc).
bool g_audioPrivate = false;
using CrtMallocFn = void*(__cdecl*)(size_t);
using CrtFreeFn = void(__cdecl*)(void*);
CrtMallocFn g_crtMalloc = nullptr;
CrtFreeFn g_crtFree = nullptr;
volatile LONG g_audioPrivAllocs = 0, g_audioPrivFrees = 0, g_audioPrivLive = 0;
struct PrivCaller {
    uint32_t caller;
    unsigned count, bytes;
};
PrivCaller g_privCallers[24];
int g_numPrivCallers = 0;

bool InMainArena(void* p) {
    if (!g_mainHeap) return true;
    auto base = *reinterpret_cast<uintptr_t*>(static_cast<BYTE*>(g_mainHeap) + 0x34);
    auto size = *reinterpret_cast<uintptr_t*>(static_cast<BYTE*>(g_mainHeap) + 0x38);
    auto a = reinterpret_cast<uintptr_t>(p);
    return a >= base && a < base + size;
}

void* PrivAlloc(size_t size, size_t align) {
    if (align < 4) align = 4;
    auto raw = static_cast<BYTE*>(g_crtMalloc(size + align + 8));
    if (!raw) return nullptr;
    uintptr_t p = (reinterpret_cast<uintptr_t>(raw) + 8 + align - 1) & ~(uintptr_t)(align - 1);
    reinterpret_cast<void**>(p)[-1] = raw;
    reinterpret_cast<size_t*>(p)[-2] = size;
    InterlockedIncrement(&g_audioPrivAllocs);
    InterlockedIncrement(&g_audioPrivLive);
    return reinterpret_cast<void*>(p);
}

void PrivFree(void* p) {
    if (!p) return;
    g_crtFree(static_cast<void**>(p)[-1]);
    InterlockedIncrement(&g_audioPrivFrees);
    InterlockedDecrement(&g_audioPrivLive);
}

void NotePrivCaller(size_t size) {
    uint32_t c = (uint32_t)(t_outerCaller ? t_outerCaller - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))
                                          : 0);
    EnterCriticalSection(&g_lock);
    int i = 0;
    for (; i < g_numPrivCallers; ++i)
        if (g_privCallers[i].caller == c) break;
    if (i == g_numPrivCallers && g_numPrivCallers < 24) g_privCallers[g_numPrivCallers++] = {c, 0, 0};
    if (i < 24) {
        ++g_privCallers[i].count;
        g_privCallers[i].bytes += (unsigned)size;
    }
    LeaveCriticalSection(&g_lock);
}

// Netplay diagnosis: a game heap used by another thread during a fight. A
// rollback rewinds the heap arenas, so a block another thread allocated (or
// freed) after the save is undone under it - suspected cause of the TLSF heap
// check abort (0x358B..) after a rollback with button mashing.
volatile LONG g_foreignOps = 0;
void NoteForeign(void* heap, const char* what, size_t size, void* ret) {
    if (!g_renderTid || GetCurrentThreadId() == g_renderTid || !NetplaySessionActive()) return;
    LONG n = InterlockedIncrement(&g_foreignOps);
    if (n <= 40 || (n & 1023) == 0) {
        int id = -1;
        __try {
            id = *reinterpret_cast<int*>(static_cast<BYTE*>(heap) + 0x30);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        Log("heap: other thread %lu %s %u bytes in heap %d (%p) from 0x%06X (outer 0x%06X), mode %06X - #%ld in this "
            "netplay session",
            GetCurrentThreadId(), what, (unsigned)size, id, heap, CallerRva(reinterpret_cast<uintptr_t>(ret)),
            t_outerCaller ? CallerRva(t_outerCaller) : 0, CurrentModeVtRva(), n);
    }
}

// Netplay diagnosis: the Device Heap filled up during a mashing fight (55
// blocks of 8 MB, each next to a 0x68 block) and the game hung retrying an
// allocation. Logs big blocks (>= 1 MB) allocated and freed during a netplay
// session, with the call chain.
volatile LONG g_bigAllocs = 0, g_bigFrees = 0;
unsigned g_lastBgmKb = 0;  // newest music track of 8 MB or more (at a fight end: the stage music; training 10.3 MB)
void* g_bigLive[512];
int g_numBigLive = 0;
// Return addresses into game.exe found on the stack (the game's code has no
// frame pointers, so a stack walk finds nothing): values just after a call.
void ChainText(char* out, int cap) {
    out[0] = 0;
    int shown = 0;
    auto sp = static_cast<uintptr_t*>(_AddressOfReturnAddress());
    auto top = reinterpret_cast<uintptr_t*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    for (int i = 0; i < 0x600 && sp + i < top && shown < 12; ++i) {
        uintptr_t a = sp[i];
        if (a < g_base + 0x1000 || a >= g_base + 0x45A000) continue;
        auto b = reinterpret_cast<const BYTE*>(a);
        bool afterCall = b[-5] == 0xE8 || (b[-6] == 0xFF && (b[-5] & 0x38) == 0x10) ||
                         (b[-2] == 0xFF && (b[-1] & 0x38) == 0x10) || (b[-3] == 0xFF && (b[-2] & 0x38) == 0x10);
        if (!afterCall) continue;
        int len = lstrlenA(out);
        if (len + 10 >= cap) break;
        wsprintfA(out + len, shown ? " < %06X" : "%06X", (unsigned)(a - g_base));
        ++shown;
    }
}

// Netplay diagnosis: the heap check found a free chunk linked to itself right
// after a re-simulated frame (a double free). A free of a chunk that is
// already free is logged with where it came from and skipped.
volatile LONG g_doubleFrees = 0;
bool DoubleFree(void* heap, void* p) {
    if (!p || !NetplaySessionActive()) return false;
    uint32_t head = 0;
    __try {
        head = static_cast<uint32_t*>(p)[-1];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (head & 2) return false;  // in use: a normal free
    LONG n = InterlockedIncrement(&g_doubleFrees);
    if (n <= 40) {
        char chain[200];
        ChainText(chain, sizeof(chain));
        Log("heap: DOUBLE FREE #%ld of %p (head %08X) in heap %d, %s%s, thread %lu - skipped | %s", n, p, head,
            *reinterpret_cast<int*>(static_cast<BYTE*>(heap) + 0x30),
            RollbackInResim() ? "re-simulating, " : "", BattleInStep() ? "in the battle step" : "outside the battle step",
            GetCurrentThreadId(), chain);
    }
    return true;
}
int HeapId(void* heap) { return *reinterpret_cast<int*>(static_cast<BYTE*>(heap) + 0x30); }
constexpr int kBgmHeapId = 2;  // music tracks: logged in and out of netplay


// Leak hunt (2026-11-30): the Device Heap grew ~24 MB per fight in both
// netplay copies until a texture no longer fit (fight 9). Every block of
// 1 MB or more in it is tracked from startup - in and out of fights - with
// its call chain and the fight it was made in; at a fight end the blocks
// still allocated (checked in the heap: dlmalloc "in use" bit and size) are
// listed by call chain, those from earlier fights apart.
struct DevBlock {
    void* p;
    uint32_t size;
    unsigned serial;  // BattleSerial() when allocated (0 = before any fight)
    char chain[112];
};
constexpr int kDevBlocks = 2048;
DevBlock g_dev[kDevBlocks];
int g_numDev = 0;
CRITICAL_SECTION g_devLock;
bool g_devLockReady = false;
void DevNoteAlloc(void* heap, size_t size, void* r) {
    if (!DiagOn() || !r || size < 0x100000 || HeapId(heap) != 1 || !g_devLockReady) return;
    char chain[112];
    ChainText(chain, sizeof(chain));
    EnterCriticalSection(&g_devLock);
    if (g_numDev < kDevBlocks) {
        DevBlock& b = g_dev[g_numDev++];
        b.p = r;
        b.size = (uint32_t)size;
        b.serial = BattleSerial();
        lstrcpynA(b.chain, chain, sizeof(b.chain));
    }
    LeaveCriticalSection(&g_devLock);
}
void DevNoteFree(void* heap, void* p) {
    if (!DiagOn() || !p || HeapId(heap) != 1 || !g_devLockReady) return;
    EnterCriticalSection(&g_devLock);
    for (int i = 0; i < g_numDev; ++i)
        if (g_dev[i].p == p) {
            g_dev[i] = g_dev[--g_numDev];
            break;
        }
    LeaveCriticalSection(&g_devLock);
}

void NoteBigAlloc(void* heap, size_t size, void* r) {
    if (size < 0x100000 || (!NetplaySessionActive() && HeapId(heap) != kBgmHeapId)) return;
    if (HeapId(heap) == kBgmHeapId && size >= 0x800000) g_lastBgmKb = (unsigned)(size >> 10);
    LONG n = InterlockedIncrement(&g_bigAllocs);
    EnterCriticalSection(&g_lock);
    if (r && g_numBigLive < 512) g_bigLive[g_numBigLive++] = r;
    int live = g_numBigLive;
    LeaveCriticalSection(&g_lock);
    if (n <= 400 && DiagOn()) {
        char chain[160];
        ChainText(chain, sizeof(chain));
        Log("heap: big alloc #%ld: %u KB in heap %d -> %p, netplay frame %u %s, %s, %d big blocks live | %s", n,
            (unsigned)(size >> 10), *reinterpret_cast<int*>(static_cast<BYTE*>(heap) + 0x30), r,
            RollbackCurrentFrame(), RollbackInResim() ? "(re-simulating)" : "(live)",
            BattleInStep() ? "in the battle step" : "outside the battle step", live, chain);
    }
}

// An allocation the heap could not satisfy: the game then retries forever
// (Sleep(100) loop at 0x2FF740). Logged once with the recent netplay events.
volatile LONG g_oomLogged = 0;
void NoteOutOfMemory(void* heap, size_t size) {
    if (InterlockedExchange(&g_oomLogged, 1)) return;
    char chain[200];
    ChainText(chain, sizeof(chain));
    Log("heap: OUT OF MEMORY - %u KB in heap %d failed (netplay frame %u %s); the game will retry forever | %s",
        (unsigned)(size >> 10), *reinterpret_cast<int*>(static_cast<BYTE*>(heap) + 0x30), RollbackCurrentFrame(),
        RollbackInResim() ? "re-simulating" : "live", chain);
    if (NetplaySessionActive()) RollbackDumpEvents();
}
void NoteBigFree(void* heap, void* p) {
    if (!p || (!NetplaySessionActive() && HeapId(heap) != kBgmHeapId)) return;
    bool found = false;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_numBigLive; ++i)
        if (g_bigLive[i] == p) {
            g_bigLive[i] = g_bigLive[--g_numBigLive];
            found = true;
            break;
        }
    int live = g_numBigLive;
    LeaveCriticalSection(&g_lock);
    uint32_t chunk = 0;
    __try {
        chunk = static_cast<uint32_t*>(p)[-1] & ~7u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (!found && chunk < 0x100000) return;  // log every free of a big block, also one freed again after a load
    LONG n = InterlockedIncrement(&g_bigFrees);
    if (n <= 400 && DiagOn()) {
        char chain[160];
        ChainText(chain, sizeof(chain));
        Log("heap: big free #%ld: %u KB in heap %d at %p, netplay frame %u %s, %d big blocks live | %s", n,
            chunk >> 10, HeapId(heap), p, RollbackCurrentFrame(), RollbackInResim() ? "(re-simulating)" : "(live)",
            live, chain);
    }
}

// The request in progress on this thread: the allocator never returns null
// (it retries forever), so the Sleep hook in the retry loop reports it.
thread_local void* t_allocHeap = nullptr;
thread_local size_t t_allocSize = 0;
void NoteAllocRetryImpl() {
    if (t_allocHeap) NoteOutOfMemory(t_allocHeap, t_allocSize);
}

void* __fastcall Hook_HeapAlloc(void* heap, int edx, size_t size, size_t align) {
    if (g_audioPrivate && heap == g_mainHeap && AudioLockHeldByMe()) {
        NotePrivCaller(size);
        return PrivAlloc(size, align);
    }
    NoteForeign(heap, "alloc", size, _ReturnAddress());
    NoteHeap(heap);
    PreAllocRelease(heap, size, align);
    t_allocHeap = heap;
    t_allocSize = size;
    void* r = g_heapAlloc(heap, edx, size, align);
    t_allocHeap = nullptr;
    if (!r && size) NoteOutOfMemory(heap, size);
    NoteBigAlloc(heap, size, r);
    DevNoteAlloc(heap, size, r);
    NoteHighWater(heap, r, size);
    if (heap == g_mainHeap) RecordAlloc(r, size, reinterpret_cast<uintptr_t>(_ReturnAddress()));
    return r;
}

void __fastcall Hook_HeapFree(void* heap, int edx, void* p) {
    if (heap == g_mainHeap && p && !InMainArena(p)) {  // an audio block from PrivAlloc
        PrivFree(p);
        return;
    }
    if (DoubleFree(heap, p)) return;
    if (p) NoteForeign(heap, "free", 0, _ReturnAddress());
    NoteBigFree(heap, p);
    DevNoteFree(heap, p);
    if (p && HeapId(heap) == 1) RollbackNoteDeviceFree(p);
    if (heap == g_mainHeap) RecordFree(p, reinterpret_cast<uintptr_t>(_ReturnAddress()));
    g_heapFree(heap, edx, p);
}

void* __fastcall Hook_HeapRealloc(void* heap, int edx, void* p, size_t size, size_t align) {
    if (heap == g_mainHeap && p && !InMainArena(p)) {  // grow/shrink an audio block privately
        void* n = PrivAlloc(size, align);
        if (n) {
            size_t old = static_cast<size_t*>(p)[-2];
            memcpy(n, p, old < size ? old : size);
            PrivFree(p);
        }
        return n;
    }
    if (g_audioPrivate && heap == g_mainHeap && !p && AudioLockHeldByMe()) {
        NotePrivCaller(size);
        return PrivAlloc(size, align);
    }
    NoteForeign(heap, "realloc", size, _ReturnAddress());
    void* r = g_heapRealloc(heap, edx, p, size, align);
    NoteHighWater(heap, r, size);
    if (heap == g_mainHeap) {
        RecordFree(p, reinterpret_cast<uintptr_t>(_ReturnAddress()));
        RecordAlloc(r, size, reinterpret_cast<uintptr_t>(_ReturnAddress()));
    }
    return r;
}

// ---- sim write tracking (window only) --------------------------------------------
BYTE* g_mainCopy = nullptr;
size_t g_mainSize = 0;
BYTE* g_data = nullptr;
size_t g_dataSize = 0;
BYTE* g_dataCopy = nullptr;
uint32_t* g_lineDirty = nullptr;  // 1 bit per 64-byte line of Main
uint32_t* g_dataDirty = nullptr;  // 1 bit per dword of .data

inline void SetBit(uint32_t* bm, size_t i) { bm[i >> 5] |= 1u << (i & 31); }
inline bool GetBit(const uint32_t* bm, size_t i) { return (bm[i >> 5] >> (i & 31)) & 1; }

void FindDataSection() {
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".data", 6) == 0) {
            g_data = reinterpret_cast<BYTE*>(g_base + sec->VirtualAddress);
            g_dataSize = sec->Misc.VirtualSize & ~size_t(3);
        }
    }
}

void Report();

}  // namespace

void AllocProfNoteRetry() { NoteAllocRetryImpl(); }
unsigned AllocProfLastBgmKb() { return g_lastBgmKb; }

// Fight end: the big Device Heap blocks still allocated, grouped by call
// chain; blocks made in an earlier fight (or before the first) come first.
void AllocProfLeakReport() {
    if (!g_devLockReady) return;
    struct Group {
        const char* chain;
        unsigned n, older;
        unsigned long long bytes, olderBytes;
        unsigned minSerial, maxSerial;
    };
    static Group groups[64];
    int ng = 0;
    unsigned now = BattleSerial(), stale = 0;
    unsigned long long total = 0, olderTotal = 0;
    EnterCriticalSection(&g_devLock);
    for (int i = 0; i < g_numDev;) {
        DevBlock& b = g_dev[i];
        uint32_t head = 0;
        __try {
            head = static_cast<uint32_t*>(b.p)[-1];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if (!(head & 2) || (head & ~7u) < b.size) {  // freed behind our back (a rollback restore)
            g_dev[i] = g_dev[--g_numDev];
            ++stale;
            continue;
        }
        // A fight loads its textures before its first battle update (the serial
        // still counts the previous fight): "older" = two or more fights back.
        bool older = b.serial + 1 < now;
        Group* g = nullptr;
        for (int k = 0; k < ng && !g; ++k)
            if (!lstrcmpA(groups[k].chain, b.chain)) g = &groups[k];
        if (!g && ng < 64) {
            g = &groups[ng++];
            *g = {b.chain, 0, 0, 0, 0, b.serial, b.serial};
        }
        if (g) {
            ++g->n;
            g->bytes += b.size;
            if (older) ++g->older, g->olderBytes += b.size;
            if (b.serial < g->minSerial) g->minSerial = b.serial;
            if (b.serial > g->maxSerial) g->maxSerial = b.serial;
        }
        total += b.size;
        if (older) olderTotal += b.size;
        ++i;
    }
    Log("leak check (fight %u ends): %d big Device Heap blocks live, %u MB; %u MB of them from two or more fights back (%u tracked "
        "blocks were gone)",
        now, g_numDev, (unsigned)(total >> 20), (unsigned)(olderTotal >> 20), stale);
    for (int pass = 0; pass < 2; ++pass)
        for (int k = 0; k < ng; ++k) {
            const Group& g = groups[k];
            if ((pass == 0) != (g.older > 0)) continue;
            Log("  %3u blocks %5u MB (%u from earlier fights, %u MB), fights %u..%u | %s", g.n, (unsigned)(g.bytes >> 20),
                g.older, (unsigned)(g.olderBytes >> 20), g.minSerial, g.maxSerial, g.chain);
        }
    LeaveCriticalSection(&g_devLock);
}

void AllocProfInstall() {
    InitializeCriticalSection(&g_devLock);
    g_devLockReady = true;
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    InitializeCriticalSection(&g_lock);
    g_table = static_cast<Block*>(VirtualAlloc(nullptr, kTableSize * sizeof(Block), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    FindDataSection();
    HookGame(rva::kOperatorNew, &Hook_New, &g_new, "operator new");
    HookGame(rva::kOperatorDelete, &Hook_Delete, &g_delete, "operator delete");
    HookGame(rva::kHeapAlloc, &Hook_HeapAlloc, &g_heapAlloc, "RFixedSizeHeap::alloc");
    HookGame(rva::kHeapFree, &Hook_HeapFree, &g_heapFree, "RFixedSizeHeap::free");
    HookGame(rva::kHeapRealloc, &Hook_HeapRealloc, &g_heapRealloc, "RFixedSizeHeap::realloc");
    g_crtMalloc = reinterpret_cast<CrtMallocFn>(GameRva(rva::kCrtMalloc));
    g_crtFree = reinterpret_cast<CrtFreeFn>(GameRva(rva::kCrtFree));
}

void AllocProfSetAudioPrivate(bool on) {
    g_audioPrivate = on;
    Log("allocprof: audio allocations (made with the audio lock held) %s", on ? "go to the CRT heap, outside every snapshot"
                                                                             : "stay in the Main heap");
}

bool AllocProfInMain(const void* p) { return InMainArena(const_cast<void*>(p)); }

void AllocProfAudioReport() {
    if (!g_audioPrivate) return;
    Log("  audio blocks outside Main: %ld allocated, %ld freed, %ld live; by caller:", g_audioPrivAllocs,
        g_audioPrivFrees, g_audioPrivLive);
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_numPrivCallers; ++i)
        Log("    0x%06X  %6u blocks  %8u bytes", g_privCallers[i].caller, g_privCallers[i].count, g_privCallers[i].bytes);
    g_numPrivCallers = 0;
    LeaveCriticalSection(&g_lock);
}

bool AllocProfFind(uintptr_t addr, AllocInfo* out) {
    EnterCriticalSection(&g_lock);
    bool found = false;
    for (uint32_t i = 0; i < kTableSize; ++i) {
        const Block& b = g_table[i];
        if (b.ptr > 1 && addr >= b.ptr && addr < b.ptr + (b.size ? b.size : 1)) {
            out->ptr = b.ptr;
            out->size = b.size;
            out->caller = b.caller;
            out->modeVt = b.modeVt;
            out->phase = b.phase;
            out->audio = b.audio != 0;
            found = true;
            break;
        }
    }
    LeaveCriticalSection(&g_lock);
    return found;
}

const char* AllocProfPhaseName(int phase) { return phase >= 0 && phase < 3 ? kPhaseNames[phase] : "?"; }

bool AllocProfDescribe(uintptr_t addr, char* out, int n) {
    // Linear scan of the live-block table; only used for short reports.
    EnterCriticalSection(&g_lock);
    const Block* best = nullptr;
    for (uint32_t i = 0; i < kTableSize; ++i) {
        const Block& b = g_table[i];
        if (b.ptr > 1 && addr >= b.ptr && addr < b.ptr + (b.size ? b.size : 1)) {
            best = &b;
            break;
        }
    }
    if (best) {
        wsprintfA(out, "block %08X+0x%X (size %u) caller 0x%06X, allocated in mode 0x%06X during %s%s",
                  (unsigned)best->ptr, (unsigned)(addr - best->ptr), best->size, best->caller, best->modeVt,
                  kPhaseNames[best->phase], best->audio ? " [audio]" : "");
    }
    LeaveCriticalSection(&g_lock);
    if (!best) lstrcpynA(out, "no tracked block (allocator metadata, or allocated before tracking began)", n);
    return best != nullptr;
}

uintptr_t HeapHighWater(void* heap) {
    for (const HighWater& h : g_hw) {
        if (h.heap == heap) return h.hw;
    }
    return 0;
}

// Soak-test check: how full each game heap is (walks its dlmalloc chunks).
// The "big blocks live" count in the big alloc/free lines drifts upward in
// netplay (blocks allocated in a rewound frame vanish with the restore, never
// freed), so it can't show a leak; this can.
void* g_heapById[4];
void NoteHeap(void* heap) {
    int id = HeapId(heap);
    if (id >= 0 && id < 4) g_heapById[id] = heap;
}
static const char* const kHeapNames[4] = {"Main", "Device", "BGM", "Anime"};
bool WalkHeap(void* heap, unsigned* usedKb, unsigned* freeKb, unsigned* topKb, unsigned* largestFreeKb, unsigned* sizeKb) {
    __try {
        BYTE* h = static_cast<BYTE*>(heap);
        uintptr_t m = *reinterpret_cast<uintptr_t*>(h + 0x3C);  // dlmalloc mstate (at the arena start)
        uintptr_t top = *reinterpret_cast<uintptr_t*>(m + 0x18);
        uintptr_t topsize = *reinterpret_cast<uintptr_t*>(m + 0x0C);
        unsigned long long used = 0, fr = 0;
        uintptr_t largest = 0;
        for (uintptr_t q = m - 8; q < top;) {
            uint32_t head = *reinterpret_cast<uint32_t*>(q + 4);
            uint32_t s = head & ~7u;
            if (s < 16) return false;
            if (head & 2) used += s;
            else {
                fr += s;
                if (s > largest) largest = s;
            }
            q += s;
        }
        *usedKb = (unsigned)(used >> 10);
        *freeKb = (unsigned)(fr >> 10);
        *topKb = (unsigned)(topsize >> 10);
        *largestFreeKb = (unsigned)(largest >> 10);
        *sizeKb = *reinterpret_cast<uint32_t*>(h + 0x38) >> 10;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
void AllocProfHeapReport(const char* when) {
    for (int id = 0; id < 4; ++id) {
        if (!g_heapById[id]) continue;
        unsigned used, fr, top, largest, size;
        if (!WalkHeap(g_heapById[id], &used, &fr, &top, &largest, &size)) {
            Log("heap %d (%s) %s: walk failed (heap changing?)", id, kHeapNames[id], when);
            continue;
        }
        Log("heap %d (%s) %s: %u MB in use of %u MB, free %u MB inside (largest %u KB) + %u MB untouched at the top", id,
            kHeapNames[id], when, used >> 10, size >> 10, fr >> 10, largest, top >> 10);
    }
}

// Would dlmalloc satisfy a request of `size` (alignment `align`) right now?
// Reads the mstate without the heap's lock: a heuristic, erring towards "no".
// mstate (32-bit dlmalloc): +0x04 treemap, +0x08 dvsize, +0x0C topsize,
// +0x130 treebins[32]; tree chunk: +0x04 head, +0x10/+0x14 children.
bool HeapCanFit(void* heap, size_t size, size_t align) {
    __try {
        auto m = *reinterpret_cast<BYTE**>(static_cast<BYTE*>(heap) + 0x3C);
        size_t need = ((size + 8 + 7) & ~size_t(7)) + (align > 8 ? align + 32 : 0);
        uint32_t treemap = *reinterpret_cast<uint32_t*>(m + 0x04);
        if (*reinterpret_cast<uint32_t*>(m + 0x0C) > need + 0x100) return true;  // top
        if (*reinterpret_cast<uint32_t*>(m + 0x08) >= need) return true;          // dv
        uint32_t x = (uint32_t)(need >> 8);
        int idx;
        if (x == 0) idx = 0;
        else if (x > 0xFFFF) idx = 31;
        else {
            unsigned long k;
            _BitScanReverse(&k, x);
            idx = (int)((k << 1) + ((need >> (k + 7)) & 1));
        }
        if (idx < 31 && (treemap >> (idx + 1)) != 0) return true;  // a larger bin: every chunk there fits
        if (!(treemap & (1u << idx))) return false;
        BYTE* stack[64];
        int sp = 0;
        stack[sp++] = *reinterpret_cast<BYTE**>(m + 0x130 + 4 * idx);
        for (int guard = 0; sp && guard < 4096; ++guard) {
            BYTE* t = stack[--sp];
            if (!t) continue;
            if ((*reinterpret_cast<uint32_t*>(t + 4) & ~7u) >= need) return true;
            for (int c = 0; c < 2 && sp < 64; ++c) stack[sp++] = *reinterpret_cast<BYTE**>(t + 0x10 + 4 * c);
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// Device Heap out of memory: RFixedSizeHeap::alloc (0x2FF740) does NOT retry
// a failed allocation - its loop only sleeps (Sleep(100) forever). Textures
// waiting in the draw's cleanup list (frames re-simulated without a draw
// don't count them down; 42 x 8 MB waited at the last hang) are therefore
// released before a big allocation that would not fit.
unsigned g_preReleases = 0;
void PreAllocRelease(void* heap, size_t size, size_t align) {
    if (size < 0x100000 || HeapId(heap) != 1 || HeapCanFit(heap, size, align)) return;
    ReleaseAllWaitingTexturesFor(size);
    bool ok = HeapCanFit(heap, size, align);
    if (g_preReleases++ < 40)
        Log("heap: Device Heap had no room for %u KB - released waiting textures first: %s", (unsigned)(size >> 10),
            ok ? "fits now" : "STILL NO ROOM (the game will hang)");
}

void AllocProfRequest() {
    if (g_window) return;
    if (!BattleCurrent()) {
        Log("allocprof: start a battle first");
        return;
    }
    if (!g_mainHeap) {
        Log("allocprof: Main heap not known yet");
        return;
    }
    g_mainSize = g_mainHi - g_mainLo;
    if (!g_mainCopy) {
        g_mainCopy = static_cast<BYTE*>(VirtualAlloc(nullptr, g_mainSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_dataCopy = static_cast<BYTE*>(VirtualAlloc(nullptr, g_dataSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_lineDirty = static_cast<uint32_t*>(VirtualAlloc(nullptr, g_mainSize / 64 / 8 + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_dataDirty = static_cast<uint32_t*>(VirtualAlloc(nullptr, g_dataSize / 4 / 8 + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!g_mainCopy || !g_dataCopy || !g_lineDirty || !g_dataDirty) {
            Log("allocprof: out of memory for the window buffers");
            return;
        }
    }
    memset(g_lineDirty, 0, g_mainSize / 64 / 8 + 64);
    memset(g_dataDirty, 0, g_dataSize / 4 / 8 + 64);
    EnterCriticalSection(&g_lock);
    g_numCallers = 0;
    memset(g_phaseAllocs, 0, sizeof(g_phaseAllocs));
    memset(g_phaseFrees, 0, sizeof(g_phaseFrees));
    g_audioAllocs = 0;
    g_windowFrames = 0;
    g_window = true;
    LeaveCriticalSection(&g_lock);
    Log("allocprof: recording %d frames (expect a stutter)...", kWindowFrames);
}

void AllocProfPreStep() {
    if (!g_window) return;
    memcpy(g_mainCopy, g_mainLo, g_mainSize);
    memcpy(g_dataCopy, g_data, g_dataSize);
}

void AllocProfPostStep() {
    if (!g_window) return;
    for (size_t pg = 0; pg < g_mainSize; pg += 4096) {
        size_t n = (g_mainSize - pg < 4096) ? g_mainSize - pg : 4096;
        if (memcmp(g_mainLo + pg, g_mainCopy + pg, n) == 0) continue;
        for (size_t l = 0; l < n; l += 64) {
            size_t ln = (n - l < 64) ? n - l : 64;
            if (memcmp(g_mainLo + pg + l, g_mainCopy + pg + l, ln) != 0) SetBit(g_lineDirty, (pg + l) / 64);
        }
    }
    auto a = reinterpret_cast<const uint32_t*>(g_data);
    auto b = reinterpret_cast<const uint32_t*>(g_dataCopy);
    for (size_t i = 0; i < g_dataSize / 4; ++i) {
        if (a[i] != b[i]) SetBit(g_dataDirty, i);
    }
}

void AllocProfOnFrame() {
    ++g_frame;
    if (!g_renderTid) g_renderTid = GetCurrentThreadId();
    if (!g_mainHeap) {
        if (void* h = MainHeapFromContext()) {
            g_mainHeap = h;
            g_mainLo = *reinterpret_cast<BYTE**>(static_cast<BYTE*>(h) + 0x34);
            g_mainHi = g_mainLo + *reinterpret_cast<size_t*>(static_cast<BYTE*>(h) + 0x38);
            Log("allocprof: Main heap %p arena %p..%p (blocks allocated before now are untracked)", h, g_mainLo, g_mainHi);
        }
    }
    if (g_window && BattleCurrent() && ++g_windowFrames >= kWindowFrames) {
        g_window = false;
        Report();
    }
}

namespace {

void Report() {
    EnterCriticalSection(&g_lock);
    Log("==== allocprof report: %d frames, %u live tracked Main blocks ====", g_windowFrames, g_live);
    Log("allocations in window by phase: sim-step %u allocs / %u frees, render-other %u / %u, other-thread %u / %u; "
        "%u with audio lock held",
        g_phaseAllocs[0], g_phaseFrees[0], g_phaseAllocs[1], g_phaseFrees[1], g_phaseAllocs[2], g_phaseFrees[2],
        g_audioAllocs);
    Log("top callers in window (caller RVA, phase, audio, allocs, frees, bytes):");
    // simple selection of the 40 busiest
    bool used[kMaxCallers] = {};
    for (int k = 0; k < 40; ++k) {
        int best = -1;
        for (int i = 0; i < g_numCallers; ++i) {
            if (!used[i] && (best < 0 || g_callers[i].allocs + g_callers[i].frees > g_callers[best].allocs + g_callers[best].frees)) best = i;
        }
        if (best < 0) break;
        used[best] = true;
        const CallerCount& c = g_callers[best];
        Log("  0x%06X  %-12s %s  %6u allocs %6u frees %9u bytes", c.caller, kPhaseNames[c.phase], c.audio ? "AUDIO" : "     ",
            c.allocs, c.frees, c.bytes);
    }

    // Which live blocks did the sim step write into?
    size_t lines = g_mainSize / 64;
    size_t dirtyLines = 0;
    for (size_t i = 0; i < lines; ++i) dirtyLines += GetBit(g_lineDirty, i);
    uint32_t* covered = static_cast<uint32_t*>(calloc(lines / 32 + 2, 4));

    struct Group {
        uint32_t modeVt, caller;
        uint8_t phase, audio;
        uint32_t blocks, bytes;
    };
    constexpr int kMaxGroups = 1024;
    static Group groups[kMaxGroups];
    int ngroups = 0;
    struct ModeGroup {
        uint32_t modeVt;
        uint8_t phase;
        uint32_t blocks, bytes, simBlocks, simBytes;
    };
    static ModeGroup modes[64];
    int nmodes = 0;

    for (uint32_t i = 0; i < kTableSize; ++i) {
        const Block& b = g_table[i];
        if (b.ptr <= 1) continue;
        auto p = reinterpret_cast<BYTE*>(b.ptr);
        if (p < g_mainLo || p >= g_mainHi) continue;
        size_t l0 = (p - g_mainLo) / 64, l1 = (p + (b.size ? b.size : 1) - 1 - g_mainLo) / 64;
        bool written = false;
        for (size_t l = l0; l <= l1 && l < lines; ++l) {
            SetBit(covered, l);
            if (GetBit(g_lineDirty, l)) written = true;
        }
        int m = 0;
        for (; m < nmodes; ++m) {
            if (modes[m].modeVt == b.modeVt && modes[m].phase == b.phase) break;
        }
        if (m == nmodes && nmodes < 64) modes[nmodes++] = {b.modeVt, b.phase, 0, 0, 0, 0};
        if (m < 64) {
            modes[m].blocks++;
            modes[m].bytes += b.size;
            if (written) {
                modes[m].simBlocks++;
                modes[m].simBytes += b.size;
            }
        }
        if (!written) continue;
        int g = 0;
        for (; g < ngroups; ++g) {
            if (groups[g].modeVt == b.modeVt && groups[g].caller == b.caller && groups[g].phase == b.phase &&
                groups[g].audio == b.audio)
                break;
        }
        if (g == ngroups && ngroups < kMaxGroups) groups[ngroups++] = {b.modeVt, b.caller, b.phase, b.audio, 0, 0};
        if (g < kMaxGroups) {
            groups[g].blocks++;
            groups[g].bytes += b.size;
        }
    }
    size_t untrackedDirty = 0;
    for (size_t i = 0; i < lines; ++i) untrackedDirty += GetBit(g_lineDirty, i) && !GetBit(covered, i);
    free(covered);

    Log("sim step wrote %u distinct 64-byte lines of Main (%u KB); %u of those lines are outside any tracked block "
        "(allocator metadata or blocks allocated before tracking began)",
        (unsigned)dirtyLines, (unsigned)(dirtyLines * 64 / 1024), (unsigned)untrackedDirty);
    Log("live tracked blocks by mode at allocation time (mode vtable RVA, phase): blocks, KB, of which written by sim");
    for (int m = 0; m < nmodes; ++m) {
        Log("  mode 0x%06X %-12s %7u blocks %8u KB | sim-written %6u blocks %7u KB", modes[m].modeVt,
            kPhaseNames[modes[m].phase], modes[m].blocks, modes[m].bytes / 1024, modes[m].simBlocks, modes[m].simBytes / 1024);
    }
    Log("blocks written by the sim step, grouped by (mode at alloc, alloc phase, caller): top 50 by bytes");
    bool gused[kMaxGroups] = {};
    for (int k = 0; k < 50; ++k) {
        int best = -1;
        for (int g = 0; g < ngroups; ++g) {
            if (!gused[g] && (best < 0 || groups[g].bytes > groups[best].bytes)) best = g;
        }
        if (best < 0) break;
        gused[best] = true;
        const Group& gr = groups[best];
        Log("  mode 0x%06X %-12s %s caller 0x%06X  %6u blocks %8u bytes", gr.modeVt, kPhaseNames[gr.phase],
            gr.audio ? "AUDIO" : "     ", gr.caller, gr.blocks, gr.bytes);
    }

    // .data words written by the sim step, as ranges (gaps <= 16 bytes merged)
    Log(".data ranges written by the sim step (RVA, bytes):");
    size_t words = g_dataSize / 4;
    uint32_t dataRva = (uint32_t)(reinterpret_cast<uintptr_t>(g_data) - g_base);
    int ranges = 0;
    for (size_t i = 0; i < words && ranges < 80;) {
        if (!GetBit(g_dataDirty, i)) {
            ++i;
            continue;
        }
        size_t j = i, last = i;
        while (j < words && j - last <= 4) {
            if (GetBit(g_dataDirty, j)) last = j;
            ++j;
        }
        Log("  0x%06X  %u", dataRva + (uint32_t)(i * 4), (unsigned)((last - i + 1) * 4));
        ++ranges;
        i = last + 1;
    }
    Log("==== end allocprof report ====");
    LeaveCriticalSection(&g_lock);
}

}  // namespace
}  // namespace mod
