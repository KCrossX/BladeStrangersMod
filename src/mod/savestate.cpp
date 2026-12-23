#include "savestate.h"

#include <windows.h>
#include <intrin.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdlib.h>

#include "allocprof.h"
#include "audio.h"
#include "determinism.h"
#include "battle.h"
#include "gljournal.h"
#include "locktrack.h"
#include "pacing.h"
#include "stability.h"
#include "taskgate.h"
#include "texbackup.h"
#include "glfast.h"
#include "glstate.h"
#include "bufbackup.h"
#include "snap2.h"
#include "hooks.h"
#include "log.h"
#include "rva.h"

namespace mod {
namespace {

// RFixedSizeHeap layout (from ctor/init at 0x2FF5A0):
//   +0x00 vtable  +0x04 bool  +0x08 CRITICAL_SECTION (lock for alloc/free)
//   +0x30 id      +0x34 arena base  +0x38 arena size
// The TLSF-style allocator control data lives inside the arena itself.
struct HeapInfo {
    BYTE* obj;
    int id;
    BYTE* base;
    size_t size;
};
const char* const kHeapNames[] = {"Main", "Device Heap", "BGM", "RANI Anime Data"};

HeapInfo g_heaps[8];
int g_numHeaps = 0;
bool g_heapsScanned = false;
bool g_heapCheck = false;        // [savestate] heap_check
bool g_heapCheckFailed = false;  // report the first failure only

struct Blob {
    BYTE* src;
    size_t size;
    BYTE* copy;
    bool scanLocks;
};

constexpr int kMaxBlobs = 32;

struct State {
    bool valid = false;
    Blob blobs[kMaxBlobs];
    int numBlobs = 0;
    void* battle = nullptr;
    unsigned battleFrame = 0;
    size_t totalBytes = 0;
    BYTE* stackLo = nullptr;  // start of the snapshotted startup frame
};
State g_state;

// Phase 5 (snap2) mode, chosen when the arenas support write-watch.
bool g_useSnap2 = false;
void* g_snap2Battle = nullptr;
bool g_snap2NeedBaseline = false;
BYTE* g_v2Data = nullptr;
size_t g_v2DataSize = 0;
int g_ringSize = 1;   // reachable saves (1 = F1/F2)
int g_loadBack = 0;   // saves to go back on the next load
int g_saveIndex = 0;  // saves made in this battle (GL state ring slot)

// Byte ranges that must keep their *live* value on load: Windows lock objects
// (CRITICAL_SECTIONs) inside the snapshot. Restoring an old lock state over a
// lock another thread holds right now would corrupt it and deadlock.
//
// Lesson from the second F2 test: the DebugInfo == -1 heuristic matched ~2,100
// spots in the Main arena that were really allocator (TLSF) bitmaps and list
// heads. Keeping their live bytes while the rest of the arena rolled back
// mixed two allocator states, so the next allocation failed and the game's
// alloc (0x2FF6D0) slept forever holding the heap lock. So:
//  - strong matches (debug info points back) are always kept live;
//  - weak matches are only kept live if, at load time, the live bytes look
//    like a lock held by some *other* thread (an unlocked lock restores fine).
struct Keep {
    BYTE* p;
    size_t n;
    bool strong;  // debug-info back-link matched (statistics only)
    bool always;  // known lock we hold across the copy: always keep live
};
Keep* g_keep = nullptr;
int g_numKeep = 0, g_capKeep = 0, g_numStrong = 0;

// [savestate] audio_live: saves and loads no longer stop every sound; a load
// keeps the audio manager, its channels and sound-data reference counts live
// (audio.cpp). Needs audio_private=1 (per-sound objects outside Main).
bool g_audioLive = false;
bool g_audioKeepNewer = true;  // [savestate] audio_keep_newer: rollbacks keep newer sounds playing
int g_audioRangesKept = 0;

// Live state of each lock candidate, captured at every load (sized at scan time:
// loads run with other threads suspended and must not allocate).
struct LiveLock {
    LONG lockCount, recursion;
    HANDLE owner;
};
LiveLock* g_liveLocks = nullptr;
int g_liveLocksN = 0;
int g_locksFreedAtLastLoad = 0;
unsigned g_locksFreedTotal = 0;

void AddKeep(BYTE* p, size_t n, bool strong, bool always = false) {
    if (g_numKeep == g_capKeep) {
        g_capKeep = g_capKeep ? g_capKeep * 2 : 256;
        g_keep = static_cast<Keep*>(realloc(g_keep, g_capKeep * sizeof(Keep)));
    }
    g_keep[g_numKeep++] = {p, n, strong, always};
    g_numStrong += strong;
}

// Third F2 test: "strong" matches were 1,638 doubly-linked list nodes
// (next->prev == self looks exactly like DebugInfo->CriticalSection == cs),
// i.e. TLSF free lists again. So no candidate is trusted by shape alone: it
// is kept live only if, in the live memory or in the snapshot, it looks held
// by a thread that really exists in this process (and isn't us).
DWORD g_tids[512];
int g_numTids = 0;

void RefreshThreadIds() {
    g_numTids = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = {sizeof(te)};
    DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok && g_numTids < 512; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID == pid) g_tids[g_numTids++] = te.th32ThreadID;
    }
    CloseHandle(snap);
}

bool IsOurThread(DWORD tid) {
    for (int i = 0; i < g_numTids; ++i) {
        if (g_tids[i] == tid) return true;
    }
    return false;
}

bool HeldByOtherThread(const BYTE* p) {
    auto cs = reinterpret_cast<const RTL_CRITICAL_SECTION*>(p);
    auto owner = static_cast<DWORD>(reinterpret_cast<uintptr_t>(cs->OwningThread));
    return owner != 0 && owner != GetCurrentThreadId() && cs->RecursionCount > 0 && cs->RecursionCount < 64 &&
           cs->LockCount <= -2 && IsOurThread(owner);
}

int g_keptAtLastLoad = 0;

// One bit per 4 KB page of the 4 GB address space (128 KB): readable or not.
// Built with one VirtualQuery walk per save; per-candidate VirtualQuery calls
// over a 96 MB scan took minutes and froze the game (first F1 test).
uint32_t* g_readable = nullptr;

void BuildReadableMap() {
    constexpr size_t kWords = (size_t(1) << 20) / 32;  // 2^20 pages
    if (!g_readable) g_readable = static_cast<uint32_t*>(VirtualAlloc(nullptr, kWords * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    memset(g_readable, 0, kWords * 4);
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)); ) {
        uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        uintptr_t next = base + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            for (uintptr_t pg = base >> 12; pg < (next >> 12); ++pg) g_readable[pg >> 5] |= 1u << (pg & 31);
        }
        if (next <= a) break;  // wrapped around the top of the address space
        a = next;
    }
}

// The readable-page map is built once, but the scan then runs for ~0.5 s with
// other threads still running; one of them freed a region in between and the
// read faulted (first F12 test, 0x013C0000). So the read itself is guarded.
bool DebugInfoPointsTo(uintptr_t dbg, const RTL_CRITICAL_SECTION* cs) {
    __try {
        return reinterpret_cast<const RTL_CRITICAL_SECTION_DEBUG*>(dbg)->CriticalSection == cs;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool Readable(uintptr_t p) {
    uintptr_t pg = p >> 12;
    return (g_readable[pg >> 5] >> (pg & 31)) & 1;
}

// Finds CRITICAL_SECTIONs in [start, start+size):
//  a) DebugInfo points to an RTL_CRITICAL_SECTION_DEBUG whose CriticalSection
//     field points back at us (strong match), or
//  b) DebugInfo == -1 (no debug info, the Win8+ default), with an unlocked or
//     plausible lock shape: LockCount <= -1, RecursionCount >= 0 small, and
//     OwningThread == 0 iff RecursionCount == 0.
void FindLocks(BYTE* start, size_t size) {
    auto end = start + size - sizeof(CRITICAL_SECTION);
    for (BYTE* p = start; p <= end; p += 4) {
        auto cs = reinterpret_cast<RTL_CRITICAL_SECTION*>(p);
        auto dbg = reinterpret_cast<uintptr_t>(cs->DebugInfo);
        bool match = false, strong = false;
        if (dbg == uintptr_t(-1)) {
            LONG rc = cs->RecursionCount;
            match = cs->LockCount <= -1 && rc >= 0 && rc < 64 && ((cs->OwningThread == nullptr) == (rc == 0)) &&
                    cs->SpinCount < 0x10000000;
            // Reject long runs of 0xFF bytes (fill patterns): require the
            // OwningThread/RecursionCount words to not both be -1.
            if (match && cs->LockCount == -1 && reinterpret_cast<uintptr_t>(cs->LockSemaphore) == uintptr_t(-1))
                match = false;
        } else if (dbg >= 0x10000 && (dbg & 3) == 0 && Readable(dbg) && Readable(dbg + 8)) {
            match = strong = DebugInfoPointsTo(dbg, cs);
        }
        if (match) {
            AddKeep(p, sizeof(CRITICAL_SECTION), strong);
            p += sizeof(CRITICAL_SECTION) - 4;
        }
    }
}

LARGE_INTEGER g_freq;

double MsSince(const LARGE_INTEGER& a) {
    LARGE_INTEGER b;
    QueryPerformanceCounter(&b);
    return 1000.0 * double(b.QuadPart - a.QuadPart) / double(g_freq.QuadPart);
}

bool Committed(const void* p, size_t size) {
    MEMORY_BASIC_INFORMATION mbi;
    auto a = static_cast<const BYTE*>(p);
    auto end = a + size;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
        a = static_cast<const BYTE*>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

// The heaps are locals of the startup function (0x29AF..), which is still on
// the render thread's stack below the run loop. Scan upward from here.
void ScanHeaps() {
    g_heapsScanned = true;
    g_numHeaps = 0;
    auto vt = reinterpret_cast<uintptr_t>(GameRva(rva::kFixedSizeHeapVtable));
    auto tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    auto p = reinterpret_cast<uintptr_t*>(_AddressOfReturnAddress());
    auto top = reinterpret_cast<uintptr_t*>(tib->StackBase);
    for (; p + 16 < top && g_numHeaps < 8; ++p) {
        if (*p != vt) continue;
        auto obj = reinterpret_cast<BYTE*>(p);
        int id = *reinterpret_cast<int*>(obj + 0x30);
        BYTE* base = *reinterpret_cast<BYTE**>(obj + 0x34);
        size_t size = *reinterpret_cast<size_t*>(obj + 0x38);
        if (id < 0 || id > 7 || !base || size < 0x100000 || !Committed(base, 0x1000)) continue;
        g_heaps[g_numHeaps++] = {obj, id, base, size};
    }
}

HeapInfo* FindHeap(int id) {
    if (!g_heapsScanned) ScanHeaps();
    for (int i = 0; i < g_numHeaps; ++i) {
        if (g_heaps[i].id == id) return &g_heaps[i];
    }
    return nullptr;
}

bool GetDataSection(BYTE** start, size_t* size) {
    auto base = static_cast<BYTE*>(GameRva(0));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".data", 6) == 0) {
            *start = base + sec->VirtualAddress;
            *size = (sec->Misc.VirtualSize + 0xFFF) & ~size_t(0xFFF);
            return true;
        }
    }
    return false;
}

// Which heap arenas to snapshot (bsmod.ini [savestate] heaps=0,1). .data is
// always included. Lock scanning is only done for .data and Main: other arenas
// are too big to scan (reading untouched pages is slow) and are assumed to
// hold no CRITICAL_SECTIONs.
int g_heapIds[4] = {0, 1, 2, 3};
int g_numHeapIds = 4;

void FreeBlobs() {
    for (int i = 0; i < g_state.numBlobs; ++i) VirtualFree(g_state.blobs[i].copy, 0, MEM_RELEASE);
    g_state.numBlobs = 0;
    g_state.valid = false;
}

// Adds [src, src+size) as one or more blobs of at most 64 MB each, so large
// arenas don't need one huge contiguous buffer in our 32-bit address space.
bool AddBlobs(BYTE* src, size_t size, bool scanLocks) {
    constexpr size_t kChunk = 64u << 20;
    for (size_t off = 0; off < size; off += kChunk) {
        if (g_state.numBlobs == kMaxBlobs) {
            Log("savestate: too many blobs");
            return false;
        }
        size_t n = (size - off < kChunk) ? size - off : kChunk;
        auto copy = static_cast<BYTE*>(VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!copy) {
            Log("savestate: could not allocate %u KB for a snapshot buffer (error %lu)", (unsigned)(n / 1024),
                GetLastError());
            return false;
        }
        g_state.blobs[g_state.numBlobs++] = {src + off, n, copy, scanLocks};
    }
    return true;
}

// Builds the copy ranges for one save. Rebuilt on every save because the
// other heaps' used extent grows.
//
// Fifth F2 test (fast fail 0xC0000409 = abort() from a TLSF integrity check):
// Main objects own blocks in the other heaps. If such an object is destroyed
// after a save, its block is freed in (say) the Device Heap; restoring Main
// brings the object back still pointing at the freed block, and the next free
// is a double free. So every heap is snapshotted - but only up to its
// high-water mark (TLSF carves blocks from the low end of its free space),
// plus the arena's last page where TLSF keeps its end sentinel.
bool PrepareBlobs() {
    QueryPerformanceFrequency(&g_freq);
    FreeBlobs();

    BYTE* data;
    size_t dataSize;
    if (!GetDataSection(&data, &dataSize)) {
        Log("savestate: game.exe .data section not found");
        return false;
    }
    if (Snap2Available()) {
        // Phase 5 path: no full-size buffers; snap2 tracks changed pages.
        g_useSnap2 = true;
        g_v2Data = data;
        g_v2DataSize = dataSize;
        BYTE* hi = reinterpret_cast<BYTE*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
        auto ret = reinterpret_cast<uintptr_t>(GameRva(rva::kRunLoopReturn));
        g_state.stackLo = nullptr;
        for (auto p = static_cast<uintptr_t*>(_AddressOfReturnAddress()); reinterpret_cast<BYTE*>(p + 1) <= hi; ++p) {
            if (*p == ret) {
                g_state.stackLo = reinterpret_cast<BYTE*>(p + 1);
                break;
            }
        }
        if (!g_state.stackLo) {
            Log("savestate: startup frame not found on the render thread stack");
            return false;
        }
        return true;
    }
    size_t total = dataSize;
    bool ok = AddBlobs(data, dataSize, true);

    // Tenth F2 test (pause menu open, then load -> call through null from the
    // sub-mode stack at [mgr+0x7AC..0x7B0], mgr = 0x0077E514): the game's app
    // and manager objects are locals of the startup function, on the render
    // thread's stack, like the heap objects. Snapshot that frame: everything
    // above the slot holding the run loop's return address into it.
    BYTE* stackLo = nullptr;
    BYTE* stackHi = reinterpret_cast<BYTE*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    auto runLoopRet = reinterpret_cast<uintptr_t>(GameRva(rva::kRunLoopReturn));
    for (auto p = static_cast<uintptr_t*>(_AddressOfReturnAddress()); reinterpret_cast<BYTE*>(p + 1) <= stackHi; ++p) {
        if (*p == runLoopRet) {
            stackLo = reinterpret_cast<BYTE*>(p + 1);
            break;
        }
    }
    if (!stackLo) {
        Log("savestate: startup frame not found on the render thread stack");
        FreeBlobs();
        return false;
    }
    g_state.stackLo = stackLo;
    ok = ok && AddBlobs(stackLo, stackHi - stackLo, true);
    total += stackHi - stackLo;
    for (int i = 0; ok && i < g_numHeapIds; ++i) {
        HeapInfo* h = FindHeap(g_heapIds[i]);
        if (!h) {
            Log("savestate: heap id %d not found", g_heapIds[i]);
            ok = false;
            break;
        }
        size_t used = h->size;
        if (h->id != 0) {  // Main is copied whole (its lock scan covers it all)
            uintptr_t hw = HeapHighWater(h->obj);
            if (hw > reinterpret_cast<uintptr_t>(h->base)) {
                size_t off = ((hw - reinterpret_cast<uintptr_t>(h->base)) + 0xFFFF) & ~size_t(0xFFFF);
                used = off + 0x10000 < h->size ? off + 0x10000 : h->size;  // +64 KB margin
            } else if (hw == 0) {
                Log("savestate: heap %d has no recorded allocations - copying it whole", h->id);
            }
        }
        ok = AddBlobs(h->base, used, h->id == 0);
        total += used;
        if (ok && used < h->size) {
            ok = AddBlobs(h->base + h->size - 0x1000, 0x1000, false);  // TLSF end sentinel
            total += 0x1000;
        }
    }
    if (!ok) {
        FreeBlobs();
        return false;
    }
    g_state.totalBytes = total;
    return true;
}

void LogScope() {
    char buf[256];
    int n = 0;
    for (int i = 0; i < g_numHeapIds; ++i) {
        HeapInfo* h = FindHeap(g_heapIds[i]);
        size_t used = 0;
        for (int b = 0; b < g_state.numBlobs; ++b) {
            const Blob& bl = g_state.blobs[b];
            if (bl.src >= h->base && bl.src < h->base + h->size) used += bl.size;
        }
        n += wsprintfA(buf + n, "%s%s %u/%u MB", i ? ", " : "", kHeapNames[h->id], (unsigned)(used >> 20),
                       (unsigned)(h->size >> 20));
        // Sanity check of the high-water mark: the 64 KB right above the copied
        // range should never have been written (all zero).
        size_t head = used > 0x1000 && used < h->size ? used - 0x1000 : 0;  // exclude the sentinel page
        if (h->id != 0 && head && head + 0x10000 <= h->size - 0x1000) {
            const uint32_t* p = reinterpret_cast<const uint32_t*>(h->base + head);
            bool dirty = false;
            for (size_t k = 0; k < 0x10000 / 4 && !dirty; ++k) dirty = p[k] != 0;
            if (dirty) Log("savestate: WARNING heap %d has data above its high-water mark - snapshot may be incomplete", h->id);
        }
    }
    unsigned frameKb = (unsigned)((reinterpret_cast<BYTE*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase) -
                                   g_state.stackLo) / 1024);
    Log("savestate: scope %u MB in %d buffers: .data + startup frame %u KB + %s", (unsigned)(g_state.totalBytes >> 20),
        g_state.numBlobs, frameKb, buf);
}

// ---- other threads are suspended during every copy ----------------------------
// Sixth F2 test: C0000264 (STATUS_RESOURCE_NOT_OWNED) in the game's busy worker
// thread (0x301B84 -> 0x3404AF -> 0x340824). It entered a job-system lock in
// .data (RVA ~0x61F514) *while* the load was copying .data, the copy wrote the
// saved "unlocked" state over it, and its LeaveCriticalSection failed. Locks
// can only be judged reliably if nothing else runs during the copy.
HANDLE g_suspended[512];
int g_numSuspended = 0;

// ntdll!NtGetNextThread walks only this process's threads and hands back
// handles directly. The Toolhelp snapshot it replaces captures every thread on
// the system and cost ~28 ms per call (two calls per save: ~58 of 63 ms).
using NtGetNextThreadFn = LONG(NTAPI*)(HANDLE process, HANDLE thread, ACCESS_MASK access, ULONG attributes,
                                      ULONG flags, PHANDLE next);
NtGetNextThreadFn g_ntGetNextThread = nullptr;
bool g_ntResolved = false;

void SuspendOthersToolhelp();

// Suspends every other thread of the process and refreshes g_tids (the thread
// list HeldByOtherThread checks) in the same pass.
void SuspendOthers() {
    if (!g_ntResolved) {
        g_ntResolved = true;
        g_ntGetNextThread = reinterpret_cast<NtGetNextThreadFn>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread"));
    }
    if (!g_ntGetNextThread) {
        RefreshThreadIds();
        SuspendOthersToolhelp();
        return;
    }
    g_numSuspended = 0;
    g_numTids = 0;
    DWORD me = GetCurrentThreadId();
    HANDLE cur = nullptr;
    for (;;) {
        HANDLE next = nullptr;
        LONG st = g_ntGetNextThread(GetCurrentProcess(), cur, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                    THREAD_QUERY_LIMITED_INFORMATION, 0, 0, &next);
        // `cur` was only needed as the cursor unless we kept it as suspended.
        if (cur && (g_numSuspended == 0 || g_suspended[g_numSuspended - 1] != cur)) CloseHandle(cur);
        if (st < 0 || !next) break;
        cur = next;
        DWORD tid = GetThreadId(next);
        if (g_numTids < 512) g_tids[g_numTids++] = tid;
        if (tid == me || Snap2IsHelperThread(tid) || g_numSuspended >= 512) continue;
        if (SuspendThread(next) == (DWORD)-1) continue;
        g_suspended[g_numSuspended++] = next;
    }
    // SuspendThread only requests the stop; GetThreadContext waits until the
    // thread has really stopped. All requests go out first so the waits
    // overlap (it used to wait after each thread: ~2 ms for ~24 threads).
    for (int i = 0; i < g_numSuspended; ++i) {
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL;
        GetThreadContext(g_suspended[i], &c);
    }
}

void SuspendOthersToolhelp() {
    g_numSuspended = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = {sizeof(te)};
    DWORD pid = GetCurrentProcessId(), me = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snap, &te); ok && g_numSuspended < 512; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || Snap2IsHelperThread(te.th32ThreadID)) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) == (DWORD)-1) {
            CloseHandle(t);
            continue;
        }
        // SuspendThread is asynchronous; GetThreadContext waits until the
        // thread has really stopped.
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL;
        GetThreadContext(t, &c);
        g_suspended[g_numSuspended++] = t;
    }
    CloseHandle(snap);
}

void ResumeOthers() {
    for (int i = 0; i < g_numSuspended; ++i) {
        ResumeThread(g_suspended[i]);
        CloseHandle(g_suspended[i]);
    }
    g_numSuspended = 0;
}

// ---- Phase 5: incremental snapshots (snap2) ----------------------------------------
// Used when the arenas were allocated with write-watch (arena.cpp). The first
// save of a battle takes a baseline; later saves copy only changed pages.
struct KeptBytes {
    BYTE* p;
    size_t n;
    BYTE bytes[0x130];
};
constexpr int kMaxKept = 160;
KeptBytes g_kept[kMaxKept];
int g_trackedKeptAtLastLoad = 0;

// Locks other threads held at each ring save (by save index).
constexpr int kHeldSlots = 16;
constexpr int kHeldPerSave = 48;
struct HeldAtSave {
    int n;
    CRITICAL_SECTION* cs[kHeldPerSave];
};
HeldAtSave g_heldAtSave[kHeldSlots];
const HeldAtSave* g_loadHeldAtSave = nullptr;  // set during a ring load
unsigned g_gateTimeoutMs = 50;                 // ring saves/loads: wait for running tasks this long

// Runs with other threads suspended and locks held.
void CopySnap2(bool toSnapshot) {
    BYTE* stackHi = reinterpret_cast<BYTE*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    // Arena queries stop above each heap's high-water mark (lock-free read).
    auto setUsedEnds = [] {
        for (int i = 0; i < g_numHeaps; ++i)
            if (uintptr_t hw = HeapHighWater(g_heaps[i].obj))
                Snap2SetUsedEnd(g_heaps[i].base, reinterpret_cast<void*>(hw));
    };
    if (toSnapshot) {
        if (g_snap2NeedBaseline) {
            setUsedEnds();  // the baseline shadows only the used part of each arena
            for (int i = 0; i < g_numHeaps; ++i) {
                BYTE* m = *reinterpret_cast<BYTE**>(g_heaps[i].obj + 0x3C);  // dlmalloc state: top chunk at +0x18
                if (m >= g_heaps[i].base && m < g_heaps[i].base + g_heaps[i].size)
                    Snap2SetUsedEnd(g_heaps[i].base, *reinterpret_cast<BYTE**>(m + 0x18) + 0x20);
            }
            Snap2Baseline(g_v2Data, g_v2DataSize, g_state.stackLo, stackHi - g_state.stackLo);
            g_snap2NeedBaseline = false;
            setUsedEnds();
        } else {
            setUsedEnds();
            Snap2Save(g_ringSize);
        }
        return;
    }
    setUsedEnds();
    // Keep the live bytes of locks held by other threads (and of the locks and
    // queues we always keep) across the restore.
    int nk = 0;
    for (int k = 0; k < g_numKeep && nk < kMaxKept; ++k) {
        const Keep& kp = g_keep[k];
        if (!kp.always && !HeldByOtherThread(kp.p)) continue;
        if (kp.n > sizeof(g_kept[0].bytes)) continue;
        g_kept[nk].p = kp.p;
        g_kept[nk].n = kp.n;
        memcpy(g_kept[nk].bytes, kp.p, kp.n);
        ++nk;
    }
    // Every lock another thread holds right now (locktrack.cpp), wherever it
    // lives - the scan above only knows .data, the startup frame and Main.
    {
        CRITICAL_SECTION* held[96 + kHeldPerSave];
        int nh = LockTrackHeldByOthers(held, 96);
        if (g_loadHeldAtSave) {
            for (int i = 0; i < g_loadHeldAtSave->n && i < kHeldPerSave; ++i) held[nh++] = g_loadHeldAtSave->cs[i];
        }
        int added = 0;
        for (int i = 0; i < nh && nk < kMaxKept; ++i) {
            BYTE* p = reinterpret_cast<BYTE*>(held[i]);
            bool dup = false;
            for (int k = 0; k < nk && !dup; ++k) dup = g_kept[k].p == p;
            if (dup) continue;
            g_kept[nk].p = p;
            g_kept[nk].n = sizeof(CRITICAL_SECTION);
            memcpy(g_kept[nk].bytes, p, sizeof(CRITICAL_SECTION));
            ++nk;
            ++added;
        }
        g_trackedKeptAtLastLoad = added;
    }
    // Lock state of every lock candidate before the restore (see below).
    bool haveLive = g_liveLocks && g_liveLocksN >= g_numKeep;
    if (haveLive) {
        for (int k = 0; k < g_numKeep; ++k) {
            auto cs = reinterpret_cast<const RTL_CRITICAL_SECTION*>(g_keep[k].p);
            g_liveLocks[k] = {cs->LockCount, cs->RecursionCount, cs->OwningThread};
        }
    }
    if (g_audioLive) AudioKeepCapture();  // sounds keep playing through the load
    Snap2Load(g_loadBack);
    for (int k = 0; k < nk; ++k) memcpy(g_kept[k].p, g_kept[k].bytes, g_kept[k].n);
    g_keptAtLastLoad = nk;
    if (g_audioLive) g_audioRangesKept = AudioKeepRestore();
    // A lock that is free now must stay free. Saves no longer pause other
    // threads, so a save can capture a lock while another thread holds it;
    // restoring that "held" state left the game waiting on a lock nobody
    // would release (freeze in EnterCriticalSection at 0x09157B). Only the
    // three state fields are written back, and only when the live lock was
    // exactly free (-1 / 0 / no owner) - list nodes that merely look like
    // locks almost never have that pattern.
    if (haveLive) {
        int unstuck = 0;
        for (int k = 0; k < g_numKeep; ++k) {
            if (g_keep[k].n != sizeof(CRITICAL_SECTION)) continue;
            const LiveLock& l = g_liveLocks[k];
            if (l.lockCount != -1 || l.recursion != 0 || l.owner != nullptr) continue;  // not free live
            auto cs = reinterpret_cast<RTL_CRITICAL_SECTION*>(g_keep[k].p);
            if (cs->LockCount == -1 && cs->RecursionCount == 0 && cs->OwningThread == nullptr) continue;
            cs->LockCount = -1;
            cs->RecursionCount = 0;
            cs->OwningThread = nullptr;
            ++unstuck;
        }
        g_locksFreedAtLastLoad = unstuck;
        g_locksFreedTotal += unstuck;
    }
}

// Copies with the allocator locks of all included heaps held (so no other
// thread is inside an allocator), then with every other thread suspended.
// CopyAll phase timing for snap2 saves, summed until SaveStateLogCopyBreakdown:
// locks, thread list, suspend, copy, resume+unlock.
bool g_suspendOnSave = false;  // [savestate] suspend_on_save
double g_ldProf[5];             // same phases for snap2 loads
unsigned g_ldProfN = 0;
double g_ldPages = 0;
double g_cpProf[5];
unsigned g_cpProfN = 0, g_cpThreads = 0;
LARGE_INTEGER g_cpFreq;
double CpLap(LARGE_INTEGER& t) {
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    double ms = 1000.0 * double(n.QuadPart - t.QuadPart) / double(g_cpFreq.QuadPart);
    t = n;
    return ms;
}

// The frame pacer's clock ([0x5F36AC], in the snapshotted startup stack frame):
// last frame time (+0x28 length, +0x30 stamp), +0x58 pacing stamp, +0x70..0x7F
// fps statistics. A load used to rewind the stamps, so the next frame counted the
// rewound time again and the game ran that many extra updates: netplay fights ran
// at 67 frames a second, and replays with scripted rollbacks at 100.
struct ClockField {
    int off, n;
};
constexpr ClockField kClockFields[] = {{0x28, 0x10}, {0x58, 8}, {0x70, 0x10}};

void CopyAll(bool toSnapshot) {
    if (!g_cpFreq.QuadPart) QueryPerformanceFrequency(&g_cpFreq);
    LARGE_INTEGER cpt;
    QueryPerformanceCounter(&cpt);
    double lap[5] = {};
    CRITICAL_SECTION* locks[5];
    int nlocks = 0;
    // Lock order matches the game's: audio code takes the audio lock and then
    // allocates (heap lock), so take the audio lock first.
    if (CRITICAL_SECTION* al = AudioLock()) {
        locks[nlocks] = al;
        EnterCriticalSection(locks[nlocks++]);
    }
    for (int i = 0; i < g_numHeapIds; ++i) {
        locks[nlocks] = reinterpret_cast<CRITICAL_SECTION*>(FindHeap(g_heapIds[i])->obj + 0x08);
        EnterCriticalSection(locks[nlocks++]);
    }
    // Nothing below may take a lock another thread could hold (no Log, no
    // allocation): the other threads are frozen wherever they were.
    lap[0] = CpLap(cpt);
    // (thread list is refreshed by SuspendOthers itself)
    lap[1] = CpLap(cpt);
    // Incremental saves only read game memory and write our own shadow, with
    // the heap and audio locks held and the task gate closed, so they no longer
    // suspend the other threads (1.75 ms of a 3.6 ms save). Loads and the
    // baseline still do: the Phase 3 crash was a load overwriting a lock while
    // another thread was using it. [savestate] suspend_on_save=1 restores it.
    bool suspend = !(toSnapshot && g_useSnap2 && !g_snap2NeedBaseline && !g_suspendOnSave);
    if (suspend) SuspendOthers();
    else g_numSuspended = 0;
    if (!toSnapshot && g_audioLive) AudioHoldersAtLoad();
    BYTE* pacer = toSnapshot ? nullptr : *static_cast<BYTE**>(GameRva(rva::kPacerGlobal));
    BYTE clock[0x28];
    int clockN = 0;
    if (pacer)
        for (const ClockField& f : kClockFields) memcpy(clock + clockN, pacer + f.off, f.n), clockN += f.n;
    auto keepClock = [&] {
        int at = 0;
        if (pacer)
            for (const ClockField& f : kClockFields) memcpy(pacer + f.off, clock + at, f.n), at += f.n;
    };
    lap[2] = CpLap(cpt);
    if (g_useSnap2) {
        unsigned threads = (unsigned)g_numSuspended;
        bool baseline = g_snap2NeedBaseline;  // CopySnap2 clears it
        CopySnap2(toSnapshot);
        keepClock();
        if (toSnapshot && g_audioLive) AudioHoldersAtCopy();
        lap[3] = CpLap(cpt);
        ResumeOthers();
        while (nlocks) LeaveCriticalSection(locks[--nlocks]);
        lap[4] = CpLap(cpt);
        if (toSnapshot && !baseline) {
            for (int i = 0; i < 5; ++i) g_cpProf[i] += lap[i];
            ++g_cpProfN;
            g_cpThreads += threads;
        } else if (!toSnapshot) {
            for (int i = 0; i < 5; ++i) g_ldProf[i] += lap[i];
            ++g_ldProfN;
            g_ldPages += Snap2LastStats().dirtyPages;
        }
        return;
    }
    for (int i = 0; i < g_state.numBlobs; ++i) {
        Blob& b = g_state.blobs[i];
        if (toSnapshot) {
            memcpy(b.copy, b.src, b.size);
        } else {
            // Carry the live bytes of every lock into the snapshot first, so
            // the restore leaves them untouched.
            for (int k = 0; k < g_numKeep; ++k) {
                const Keep& kp = g_keep[k];
                if (kp.p < b.src || kp.p >= b.src + b.size) continue;
                if (!kp.always && !HeldByOtherThread(kp.p) && !HeldByOtherThread(b.copy + (kp.p - b.src))) continue;
                memcpy(b.copy + (kp.p - b.src), kp.p, kp.n);
                ++g_keptAtLastLoad;
            }
            memcpy(b.src, b.copy, b.size);
        }
    }
    keepClock();
    if (toSnapshot && g_audioLive) AudioHoldersAtCopy();
    ResumeOthers();
    while (nlocks) LeaveCriticalSection(locks[--nlocks]);
}

// Locks don't move during a battle, so the (slow) scan runs once per battle.
void* g_locksScannedFor = nullptr;

bool RefreshLocks(void* battle) {
    if (battle == g_locksScannedFor) return false;
    g_locksScannedFor = battle;
    BuildReadableMap();
    g_numKeep = 0;
    g_numStrong = 0;
    if (g_useSnap2) {
        // Same scan scope as v1: .data, startup frame, Main.
        FindLocks(g_v2Data, g_v2DataSize);
        BYTE* stackHi = reinterpret_cast<BYTE*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
        FindLocks(g_state.stackLo, stackHi - g_state.stackLo);
        if (HeapInfo* m = FindHeap(0)) FindLocks(m->base, m->size);
    }
    for (int i = 0; i < g_state.numBlobs; ++i) {
        if (g_state.blobs[i].scanLocks) FindLocks(g_state.blobs[i].src, g_state.blobs[i].size);
    }
    // The audio manager's lock lives inside the manager object (in Main) and
    // we hold it during every copy: never overwrite it.
    if (CRITICAL_SECTION* al = AudioLock()) AddKeep(reinterpret_cast<BYTE*>(al), sizeof(CRITICAL_SECTION), false, true);
    // Same for the heap locks (heap objects live in the snapshotted startup frame).
    for (int i = 0; i < g_numHeaps; ++i) AddKeep(g_heaps[i].obj + 0x08, sizeof(CRITICAL_SECTION), false, true);
    // Input queues are transport between the input thread and the game, paired
    // with a kernel semaphore of free slots: restoring their indices
    // desynchronizes the two and input dies (seen after the determinism test).
    void* queues[8];
    int nq = DeterminismInputQueues(queues, 8);
    for (int i = 0; i < nq; ++i) AddKeep(static_cast<BYTE*>(queues[i]), kInputQueueBytes, false, true);
    if (g_liveLocksN < g_numKeep) {
        if (g_liveLocks) VirtualFree(g_liveLocks, 0, MEM_RELEASE);
        g_liveLocksN = g_numKeep + 256;
        g_liveLocks = static_cast<LiveLock*>(
            VirtualAlloc(nullptr, g_liveLocksN * sizeof(LiveLock), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!g_liveLocks) g_liveLocksN = 0;
    }
    return true;
}

}  // namespace

void SaveStateConfigure(const wchar_t* iniPath) {
    wchar_t buf[64];
    GetPrivateProfileStringW(L"savestate", L"heaps", L"0,1,2,3", buf, ARRAYSIZE(buf), iniPath);
    g_numHeapIds = 0;
    for (wchar_t* p = buf; *p && g_numHeapIds < 4;) {
        wchar_t* end;
        long id = wcstol(p, &end, 10);
        if (end == p) break;
        if (id >= 0 && id <= 3) g_heapIds[g_numHeapIds++] = (int)id;
        p = (*end == L',') ? end + 1 : end;
    }
    if (g_numHeapIds == 0) g_heapIds[g_numHeapIds++] = 0;
    char ids[32] = "";
    for (int i = 0; i < g_numHeapIds; ++i) wsprintfA(ids + lstrlenA(ids), i ? ",%d" : "%d", g_heapIds[i]);
    // Default 0. (Briefly 1 after two crashes that turned out to be the
    // second-baseline bug in snap2.cpp, not this.)
    g_suspendOnSave = GetPrivateProfileIntW(L"savestate", L"suspend_on_save", 0, iniPath) != 0;
    g_audioLive = GetPrivateProfileIntW(L"savestate", L"audio_live", 1, iniPath) != 0 &&
                  GetPrivateProfileIntW(L"savestate", L"audio_private", 1, iniPath) != 0;
    g_audioKeepNewer = GetPrivateProfileIntW(L"savestate", L"audio_keep_newer", 1, iniPath) != 0;
    Log("savestate: %s", g_audioLive ? "sounds keep playing through saves and loads (audio_live=1); a load stops "
                                       "only sounds started after the loaded save"
                                     : "every save and load stops all sounds");
    Log("savestate: configured heaps = %s (+ .data), incremental saves %s other threads", ids,
        g_suspendOnSave ? "suspend" : "do not suspend");
    Snap2Init(GetPrivateProfileIntW(L"savestate", L"parallel_query", 1, iniPath) != 0);
    g_heapCheck = GetPrivateProfileIntW(L"savestate", L"heap_check", 0, iniPath) != 0;
    if (g_heapCheck) Log("savestate: heap_check on - the four heaps are walked after loads and around netplay frames");
    Snap2SetVerify(g_heapCheck);
}

// ---- heap consistency check (diagnosis) ----------------------------------------------------
// The RFixedSizeHeap allocator is dlmalloc (an mspace): mstate at [heap+0x3C]
// (+0x0C topsize, +0x10 least_addr, +0x18 top, +0x28 small bins); chunks have
// prev_foot at +0, head at +4 (size | 1 prev in use | 2 in use), free chunks
// link fd +8 / bk +0xC. Walks every chunk from the mstate's own chunk to top
// and checks sizes, in-use bits and free-list links - the things the
// allocator's own checks abort on, but found right after the step that broke
// them instead of at the next unlucky alloc/free.
bool SaveStateCheckHeaps(const char* when, unsigned frame) {
    if (!g_heapCheck || g_heapCheckFailed) return true;
    if (!g_heapsScanned) ScanHeaps();
    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceCounter(&t0);
    char bad[256] = "";
    BYTE* badQ = nullptr;
    BYTE* badPrev = nullptr;
    unsigned chunks = 0;
    for (int hi = 0; hi < g_numHeaps && !bad[0]; ++hi) {
        const HeapInfo& h = g_heaps[hi];
        auto cs = reinterpret_cast<CRITICAL_SECTION*>(h.obj + 0x08);
        if (!TryEnterCriticalSection(cs)) continue;  // another thread is in it right now
        __try {
            BYTE* lo = h.base;
            BYTE* end = h.base + h.size;
            BYTE* m = *reinterpret_cast<BYTE**>(h.obj + 0x3C);
            if (m < lo || m >= end) {
                wsprintfA(bad, "heap %d: control block %p outside the arena", h.id, m);
                __leave;
            }
            BYTE* top = *reinterpret_cast<BYTE**>(m + 0x18);
            BYTE* dv = *reinterpret_cast<BYTE**>(m + 0x14);  // "designated victim": free but in no bin
            uint32_t topsize = *reinterpret_cast<uint32_t*>(m + 0x0C);

            BYTE* q = m - 8;
            bool prevInUse = true;
            BYTE* prevQ = nullptr;
            unsigned n = 0;
            while (q != top) {
                if (q < lo || q + 16 > end) {
                    wsprintfA(bad, "heap %d: chunk %p outside the arena (after %u chunks)", h.id, q, n);
                    break;
                }
                uint32_t head = *reinterpret_cast<uint32_t*>(q + 4);
                uint32_t size = head & ~7u;
                if (size < 16 || q + size > end || (q < top && q + size > top)) {
                    badQ = q;
                    badPrev = prevQ;
                    wsprintfA(bad, "heap %d: chunk %p has a bad size %08X (head %08X)", h.id, q, size, head);
                    break;
                }
                if (((head & 1) != 0) != prevInUse) {
                    badQ = q;
                    badPrev = prevQ;
                    wsprintfA(bad, "heap %d: chunk %p says the previous chunk is %s, it is not (head %08X)", h.id, q,
                              (head & 1) ? "in use" : "free", head);
                    break;
                }
                bool inUse = (head & 2) != 0;
                if (!inUse && q != dv) {
                    BYTE* fd = *reinterpret_cast<BYTE**>(q + 8);
                    BYTE* bk = *reinterpret_cast<BYTE**>(q + 12);
                    bool fdOk = (fd >= m && fd < m + 0x200) || (fd >= lo && fd < end);
                    bool bkOk = (bk >= m && bk < m + 0x200) || (bk >= lo && bk < end);
                    if (!fdOk || !bkOk || *reinterpret_cast<BYTE**>(fd + 12) != q ||
                        *reinterpret_cast<BYTE**>(bk + 8) != q) {
                        badQ = q;
                        badPrev = prevQ;
                        wsprintfA(bad, "heap %d: free chunk %p (size %X) has broken links fd %p bk %p", h.id, q, size,
                                  fd, bk);
                        break;
                    }
                    if (*reinterpret_cast<uint32_t*>(q + size) != size) {
                        badQ = q;
                        badPrev = prevQ;
                        wsprintfA(bad, "heap %d: free chunk %p (size %X): next chunk's footer says %X", h.id, q, size,
                                  *reinterpret_cast<uint32_t*>(q + size));
                        break;
                    }
                }
                prevInUse = inUse;
                prevQ = q;
                q += size;
                if (++n > 20000000) break;
            }
            chunks += n;
            if (!bad[0] && q == top) {
                uint32_t th = *reinterpret_cast<uint32_t*>(top + 4);
                if ((th & ~7u) != topsize || ((th & 1) != 0) != prevInUse)
                    wsprintfA(bad, "heap %d: top chunk %p head %08X vs topsize %X", h.id, top, th, topsize);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            wsprintfA(bad, "heap %d: access violation while walking it", h.id);
        }
        LeaveCriticalSection(cs);
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    double ms = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(fq.QuadPart);
    static unsigned s_runs = 0;
    if (s_runs++ < 3) Log("heap check (%s, frame %u): %u chunks in %.2f ms - %s", when, frame, chunks, ms, bad[0] ? "BAD" : "ok");
    if (bad[0]) {
        g_heapCheckFailed = true;
        Log("HEAP CHECK FAILED %s (frame %u): %s", when, frame, bad);
        BYTE* who[2] = {badPrev, badQ};
        const char* names[2] = {"previous chunk", "this chunk"};
        for (int i = 0; i < 2; ++i) {
            if (!who[i]) continue;
            char desc[320];
            Snap2DescribeAddr(who[i] + 4, desc, sizeof(desc));
            uint32_t w[4] = {};
            __try {
                memcpy(w, who[i], sizeof(w));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            uint32_t extent = (w[1] & ~7u) ? (w[1] & ~7u) + 8 : 16;
            if (extent > 0x10000) extent = 0x10000;
            int kept = 0;
            for (int k = 0; k < g_keptAtLastLoad && k < kMaxKept; ++k)
                if (g_kept[k].p < who[i] + extent && g_kept[k].p + g_kept[k].n > who[i]) {
                    ++kept;
                    Log("    kept-live range #%d at %p (+0x%X into the chunk), %u bytes, written back after the load", k,
                        g_kept[k].p, (unsigned)(g_kept[k].p - who[i]), (unsigned)g_kept[k].n);
                }
            Log("  %s %p: words %08X %08X %08X %08X | %s | %d kept-live ranges inside", names[i], who[i], w[0], w[1],
                w[2], w[3], desc, kept);
        }
        Log("  %d ranges were kept live by the last load (locks held by other threads, input queues, ...)",
            g_keptAtLastLoad);
        if (badPrev && badQ) {
            char d2[320];
            Snap2DescribeAddr(badQ - 4, d2, sizeof(d2));
            Log("  the word before this chunk (previous chunk's footer area) %p: %s", badQ - 4, d2);
        }
        return false;
    }
    return true;
}

// ---- ring API for rollback ---------------------------------------------------------------
namespace {
double Since(LARGE_INTEGER& t) {
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    double ms = 1000.0 * double(n.QuadPart - t.QuadPart) / double(g_freq.QuadPart);
    t = n;
    return ms;
}
}  // namespace

void SaveStateLogCopyBreakdown() {
    if (g_locksFreedTotal) {
        Log("  loads so far freed %u locks that were held in the save but free at load time", g_locksFreedTotal);
        g_locksFreedTotal = 0;
    }
    if (!g_cpProfN) return;
    double n = g_cpProfN;
    Log("  copy+suspend per save: locks %.2f, thread list %.2f, suspend %.2f (%.1f threads), snap2 copy %.2f, "
        "resume+unlock %.2f ms",
        g_cpProf[0] / n, g_cpProf[1] / n, g_cpProf[2] / n, g_cpThreads / n, g_cpProf[3] / n, g_cpProf[4] / n);
    memset(g_cpProf, 0, sizeof(g_cpProf));
    g_cpProfN = g_cpThreads = 0;
    if (g_ldProfN) {
        double m = g_ldProfN;
        Log("  per load (%u loads, %.0f pages avg): locks %.2f, suspend %.2f, snap2 restore %.2f, resume+unlock %.2f ms",
            g_ldProfN, g_ldPages / m, g_ldProf[0] / m, g_ldProf[2] / m, g_ldProf[3] / m, g_ldProf[4] / m);
        memset(g_ldProf, 0, sizeof(g_ldProf));
        g_ldProfN = 0;
        g_ldPages = 0;
    }
    Snap2ProfileLog();
}

bool SaveStateRingSave(int ring, RingTimes* times) {
    RingTimes tm = {};
    QueryPerformanceFrequency(&g_freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    void* battle = BattleCurrent();
    if (!battle || !Snap2Available()) return false;
    bool baseline = g_snap2Battle != battle || !Snap2HasBaseline() || g_ringSize != ring;
    if (baseline) {
        g_useSnap2 = false;
        if (!PrepareBlobs() || !g_useSnap2) return false;
        RefreshLocks(battle);
        g_snap2Battle = battle;
        g_saveIndex = 0;
    }
    g_ringSize = ring;
    g_snap2NeedBaseline = baseline;
    tm.prepMs = Since(t);
    tm.sounds = g_audioLive ? 0 : AudioStopAll();
    tm.audioMs = Since(t);
    if (!TaskGateClose(g_gateTimeoutMs)) return false;
    tm.gateMs = Since(t);
    CopyAll(true);
    Snap2FlushDiag();  // lost-write diagnosis (heap_check)
    {
        // Locks other threads hold in this save's image (see SaveStateRingLoad).
        HeldAtSave& h = g_heldAtSave[(unsigned)(g_saveIndex + 1) % kHeldSlots];
        h.n = LockTrackHeldByOthers(h.cs, kHeldPerSave);
    }
    TaskGateOpen();
    if (g_audioLive) AudioOnSave();
    tm.copyMs = Since(t);
    tm.pages = Snap2LastStats().dirtyPages;
    if (baseline) {
        GlJournalDeactivate();  // a fresh ring starts from this save
    }
    GlJournalOnSave(ring, true);
    ++g_saveIndex;
    GlStateCapture(g_saveIndex);
    tm.glMs = Since(t);
    g_state.valid = true;
    g_state.battle = battle;
    g_state.battleFrame = BattleFrameCount();
    tm.baseline = baseline;
    if (times) *times = tm;
    return true;
}

void SaveStateSetGateTimeout(unsigned ms) { g_gateTimeoutMs = ms; }
int SaveStateTrackedLocksKept() { return g_trackedKeptAtLastLoad; }

bool SaveStateRingLoad(int back, RingTimes* times) {
    RingTimes tm = {};
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (!g_state.valid || !g_useSnap2 || BattleCurrent() != g_state.battle || back >= Snap2Saves()) return false;
    // Live audio: sounds started in the frames being rewound play on for the
    // re-simulation to take over (audio_keep_newer=0: they are stopped, and
    // re-simulation starts them again).
    tm.sounds = !g_audioLive        ? AudioStopAll()
                : g_audioKeepNewer ? AudioRollbackLoad(back)
                                   : AudioStopNewerThan(back);
    tm.audioMs = Since(t);
    if (!TaskGateClose(g_gateTimeoutMs)) return false;
    tm.gateMs = Since(t);
    g_loadBack = back;
    // A lock another thread held when the target save was taken comes back
    // "held" by the restore; if that thread has released it since, the next
    // EnterCriticalSection waits forever. Keep those locks live too.
    g_loadHeldAtSave = &g_heldAtSave[(unsigned)(g_saveIndex - back) % kHeldSlots];
    CopyAll(false);
    g_loadHeldAtSave = nullptr;
    g_loadBack = 0;
    TaskGateOpen();
    if (g_audioLive) AudioAfterLoad();  // releases lost by the restore (threads running again)
    tm.copyMs = Since(t);
    tm.pages = Snap2LastStats().dirtyPages;
    GlJournalOnLoad(back, true);
    g_saveIndex -= back;
    GlStateRestore(g_saveIndex);
    tm.glMs = Since(t);
    if (times) *times = tm;
    return true;
}

bool SaveStateRegion(int which, unsigned char** base, unsigned* size) {
    if (which == 0) {
        size_t n;
        if (!GetDataSection(base, &n)) return false;
        *size = (unsigned)n;
        return true;
    }
    if (which == 1) {
        if (!g_state.stackLo) return false;
        *base = g_state.stackLo;
        *size = (unsigned)(reinterpret_cast<BYTE*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase) - g_state.stackLo);
        return true;
    }
    if (which == 2) {
        HeapInfo* h = FindHeap(0);
        if (!h) return false;
        *base = h->base;
        *size = (unsigned)h->size;
        return true;
    }
    return false;
}

void SaveStateOnFrame() {
    // A savestate belongs to one battle; once that battle is gone, drop it so
    // the GL journal stops deferring deletes.
    if (g_state.valid && BattleCurrent() != g_state.battle && !BattleCurrent()) {
        g_state.valid = false;
        GlJournalDeactivate();
        TexBackupOnSave();  // drop texture and buffer backups too
        BufBackupOnSave();
        Snap2Drop();
        g_snap2Battle = nullptr;
        Log("savestate: battle ended - savestate dropped");
    }
}

void SaveStateLogHeaps() {
    ScanHeaps();
    Log("heaps: %d RFixedSizeHeap found on the render thread stack", g_numHeaps);
    for (int i = 0; i < g_numHeaps; ++i) {
        const HeapInfo& h = g_heaps[i];
        Log("  id %d %-16s obj %p  arena %p..%p (%u MB)", h.id, h.id < 4 ? kHeapNames[h.id] : "?", h.obj, h.base,
            h.base + h.size, (unsigned)(h.size >> 20));
    }
}

bool SaveStateSave() {
    void* battle = BattleCurrent();
    if (!battle) {
        Log("savestate: save refused - not in a battle");
        return false;
    }
    if (const char* why = StabilityUnsteadyReason()) {
        Log("savestate: save refused - game is mid-transition (%s); try again in a moment", why);
        BeepAsync(300, 200, 1);
        return false;
    }
    if (!PrepareBlobs()) return false;
    if (g_useSnap2) {
        g_snap2NeedBaseline = g_snap2Battle != battle || !Snap2HasBaseline();
        g_snap2Battle = battle;
    } else {
        LogScope();
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    bool scanned = RefreshLocks(battle);
    double scanMs = MsSince(t);
    QueryPerformanceCounter(&t);
    int sounds = g_audioLive ? 0 : AudioStopAll();  // (audio_live=0) snapshot must contain no playing sounds
    if (!TaskGateClose(100)) {
        Log("savestate: save refused - an engine task is still running; try again");
        BeepAsync(300, 200, 1);
        return false;
    }
    CopyAll(true);
    TaskGateOpen();
    if (g_audioLive) AudioOnSave();
    GlJournalOnSave();  // GL calls only outside CopyAll (threads suspended there)
    TexBackupOnSave();
    BufBackupOnSave();
    GlStateCapture();   // real GL state matching the game's cached state just saved
    g_state.valid = true;
    g_state.battle = battle;
    g_state.battleFrame = BattleFrameCount();
    if (scanned)
        Log("savestate: SAVED at battle frame %u in %.1f ms (+%.1f ms lock scan: %d lock-shaped candidates, %d with "
            "back-linked debug info), %d sounds stopped",
            g_state.battleFrame, MsSince(t), scanMs, g_numKeep, g_numStrong, sounds);
    else
        Log("savestate: SAVED at battle frame %u in %.1f ms (lock scan cached), %d sounds stopped", g_state.battleFrame,
            MsSince(t), sounds);
    if (g_useSnap2) {
        Snap2Stats s = Snap2LastStats();
        Log("savestate: snap2 %s: %u pages, %u KB copied in %.2f ms (shadow %u MB)",
            g_snap2NeedBaseline ? "baseline" : "save", s.dirtyPages, s.bytes / 1024, s.ms, s.shadowMB);
    }
    return true;
}

bool SaveStateLoad() {
    if (!g_state.valid) {
        Log("savestate: load refused - nothing saved");
        return false;
    }
    if (BattleCurrent() != g_state.battle) {
        Log("savestate: load refused - saved in a different battle (or not in battle now)");
        return false;
    }
    if (const char* why = StabilityUnsteadyReason()) {
        Log("savestate: load refused - game is mid-transition (%s); try again in a moment", why);
        BeepAsync(300, 200, 1);
        return false;
    }
    unsigned from = BattleFrameCount();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    g_keptAtLastLoad = 0;
    // Sounds started after the save have not happened in the restored timeline
    // (audio_live=1); with audio_live=0 everything stops.
    int sounds = g_audioLive ? AudioStopNewerThan(0) : AudioStopAll();
    if (!TaskGateClose(100)) {
        Log("savestate: load refused - an engine task is still running; try again");
        BeepAsync(300, 200, 1);
        return false;
    }
    CopyAll(false);
    TaskGateOpen();
    if (g_audioLive) AudioAfterLoad();  // releases lost by the restore (threads running again)
    GlJournalOnLoad();
    TexBackupOnLoad();
    GlFastForgetTextures();
    BufBackupOnLoad();
    GlStateRestore();   // last: the texture restore above rebinds textures
    BattleSetFrameCount(g_state.battleFrame);
    Log("savestate: LOADED battle frame %u (was at %u) in %.1f ms, %d locks kept live, %d locks freed (held in the "
        "save, free now), %d sounds stopped, %d audio ranges kept live",
        g_state.battleFrame, from, MsSince(t), g_keptAtLastLoad, g_locksFreedAtLastLoad, sounds,
        g_audioLive ? g_audioRangesKept : 0);
    if (g_useSnap2) {
        Snap2Stats s = Snap2LastStats();
        Log("savestate: snap2 load: %u pages, %u KB copied in %.2f ms", s.dirtyPages, s.bytes / 1024, s.ms);
    }
    return true;
}

}  // namespace mod

namespace mod {
// Watchdog diagnosis: how full each heap is (no lock: the game is stuck).
void SaveStateLogHeapUse() {
    if (!g_heapsScanned) return;
    for (int hi = 0; hi < g_numHeaps; ++hi) {
        const HeapInfo& h = g_heaps[hi];
        __try {
            BYTE* m = *reinterpret_cast<BYTE**>(h.obj + 0x3C);
            BYTE* top = *reinterpret_cast<BYTE**>(m + 0x18);
            uint32_t topsize = *reinterpret_cast<uint32_t*>(m + 0x0C);
            unsigned long long used = 0, freeb = 0;
            unsigned big = 0, n = 0;
            unsigned long long bigBytes = 0;
            for (BYTE* q = m - 8; q < top && n < 20000000; ++n) {
                uint32_t size = *reinterpret_cast<uint32_t*>(q + 4) & ~7u;
                if (size < 16) break;
                if (*reinterpret_cast<uint32_t*>(q + 4) & 2) {
                    used += size;
                    if (size >= 0x100000) {
                        ++big;
                        bigBytes += size;
                    }
                } else {
                    freeb += size;
                }
                q += size;
            }
            Log("heap %d (%s): %u MB in use, %u MB free below the top, %u MB left at the top; %u blocks >= 1 MB in "
                "use (%u MB)",
                h.id, h.id < 4 ? kHeapNames[h.id] : "?", (unsigned)(used >> 20), (unsigned)(freeb >> 20),
                topsize >> 20, big, (unsigned)(bigBytes >> 20));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("heap %d: could not be read", h.id);
        }
    }
}
}  // namespace mod

namespace mod {
// Bytes left at the top of heap `id` (dlmalloc top chunk), or SIZE_MAX if unknown.
size_t SaveStateHeapTopFree(int id) {
    if (!g_heapsScanned) ScanHeaps();
    for (int i = 0; i < g_numHeaps; ++i) {
        if (g_heaps[i].id != id) continue;
        __try {
            BYTE* m = *reinterpret_cast<BYTE**>(g_heaps[i].obj + 0x3C);
            if (m < g_heaps[i].base || m >= g_heaps[i].base + g_heaps[i].size) return SIZE_MAX;
            return *reinterpret_cast<uint32_t*>(m + 0x0C);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return SIZE_MAX;
        }
    }
    return SIZE_MAX;
}
}  // namespace mod
