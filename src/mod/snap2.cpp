#include "snap2.h"

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "allocprof.h"
#include "arena.h"
#include "log.h"

namespace mod {
namespace {

constexpr size_t kPage = 4096;

// ---- shadow storage: a simple page pool -------------------------------------------
// Pages are handed out from fixed-size chunks and never returned until
// Snap2Drop. The game is a 32-bit process: arenas (~1.4 GB) plus the shadow
// (~1.3 GB) leave little address space, and a 16 MB chunk for the log pool
// failed in the two-game test (240 MB of logs) - so the log pool takes 2 MB
// chunks, which still fit into a fragmented address space.
struct PagePool {
    size_t chunkPages;
    unsigned char** chunks = nullptr;
    int numChunks = 0, capChunks = 0;
    size_t used = 0;  // pages handed out
    explicit PagePool(size_t cp) : chunkPages(cp) {}
    unsigned char* Get(uint32_t index) { return chunks[index / chunkPages] + (index % chunkPages) * kPage; }
    bool Alloc(uint32_t* index) {
        if (used == size_t(numChunks) * chunkPages) {
            if (numChunks == capChunks) {
                int cap = capChunks ? capChunks * 2 : 64;
                auto grown = static_cast<unsigned char**>(realloc(chunks, cap * sizeof(*chunks)));
                if (!grown) return false;
                chunks = grown;
                capChunks = cap;
            }
            auto c = static_cast<unsigned char*>(
                VirtualAlloc(nullptr, chunkPages * kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!c) return false;
            chunks[numChunks++] = c;
        }
        *index = (uint32_t)used++;
        return true;
    }
    void Free() {
        for (int i = 0; i < numChunks; ++i) VirtualFree(chunks[i], 0, MEM_RELEASE);
        free(chunks);
        *this = PagePool(chunkPages);
    }
};
PagePool g_shadowPool(4096);  // shadow pages, 16 MB chunks
PagePool g_logPool(512);      // "before" images (recycled when the ring drops entries), 2 MB chunks
bool g_logOverflow = false;     // this save could not log every before-image: older saves are gone
bool g_shadowOverflow = false;  // a page could not get a shadow: the snapshot cannot be trusted
unsigned g_fillPages = 0;       // before-images stored as a fill value (no log page)

constexpr uint32_t kNoSlot = 0xFFFFFFFF;  // page never written: content is zero
// Before-images of pages filled with one byte value (freed heap memory is
// 0xDD, unused memory 0) are stored as kFillBase + value, without a log page.
constexpr uint32_t kFillBase = 0xFFFFFE00;
inline bool IsFill(uint32_t v) { return (v & 0xFFFFFF00) == kFillBase; }
// Byte value if the page is one value throughout, else -1.
inline int UniformByte(const unsigned char* p, size_t n) {
    uint32_t w = *reinterpret_cast<const uint32_t*>(p);
    if ((w & 0xFF) * 0x01010101u != w) return -1;
    for (size_t i = 4; i < n; i += 4)
        if (*reinterpret_cast<const uint32_t*>(p + i) != w) return -1;
    return (int)(w & 0xFF);
}

// ---- tracked regions --------------------------------------------------------------------
struct Region {
    unsigned char* base;
    size_t size;
    size_t pages;
    bool writeWatch;   // arenas: GetWriteWatch; others: compare with shadow
    uint32_t* slot;    // per page: shadow slot or kNoSlot
    // Arenas: the largest never-written gap at baseline, [holeLo, holeHi) in
    // pages. Queries cover [0, max(holeLo, usedEnd) + margin) and
    // [holeHi - margin, pages): the bottom of the arena grows upward with
    // allocations, the top holds data written before tracking began.
    size_t holeLo, holeHi;
    size_t usedEnd;    // arenas: heap high-water mark, in pages (Snap2SetUsedEnd)
    bool fullOnly;     // a safety check found writes outside the split query
    uint32_t* mark;    // per page, during a load only: where its restored content comes from
    ULONG_PTR* wbuf;   // arenas: this region's own write-watch results (queries run in parallel)
    size_t wn;         // entries in wbuf from the last query
    uint8_t* stepBit;  // outside-write diagnostic: page written by the last battle step
    uint8_t* skip;     // arenas: pages left out of saves and loads (Snap2SkipRange), lazily allocated
};
Region g_regions[10];
int g_numRegions = 0;
bool g_baseline = false;


// ---- log ring -------------------------------------------------------------------------------
struct LogPage {
    uint16_t region;
    uint32_t page;
    uint32_t before;  // log pool index, or kNoSlot = page was zero / unwritten
};
struct LogEntry {
    LogPage* pages = nullptr;
    int n = 0, cap = 0;
    void Add(const LogPage& p) {
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            pages = static_cast<LogPage*>(realloc(pages, cap * sizeof(LogPage)));
        }
        pages[n++] = p;
    }
};
// Reachable saves S_oldest .. S_latest; logs connect consecutive saves:
// g_log[0] holds the before-images of the changes from the previous save to
// the latest one, g_log[1] the step before that, etc. logs = saves - 1.
constexpr int kMaxRing = 16;
LogEntry g_log[kMaxRing];
// Pages a load restores (scratch). Sized for every tracked page and taken from
// VirtualAlloc, not malloc: loads run with the other threads suspended, and one
// of them could be holding the CRT heap lock.
struct Touched {
    LogPage* pages = nullptr;
    size_t n = 0, cap = 0;
    void Add(const LogPage& p) {
        if (n < cap) pages[n++] = p;
    }
} g_touched;
constexpr uint32_t kUnset = 0xFFFFFFFE;       // Region::mark: page not touched by this load
constexpr uint32_t kFromShadow = 0xFFFFFFFD;  // Region::mark: restore from the shadow
int g_saves = 0;  // reachable saves
uint32_t* g_freeLog = nullptr;  // recycled log pool pages
int g_numFreeLog = 0, g_capFreeLog = 0;

Snap2Stats g_stats;
LARGE_INTEGER g_freq;

// Per-region save timing, summed until Snap2ProfileLog.
constexpr int kProfRegions = 10;
struct RegionProf {
    double watchMs, copyMs;
    double pages;
    unsigned checks, outside, firstOutside, limitPages;  // full-range safety checks
};
RegionProf g_prof[kProfRegions];
unsigned g_profSaves = 0;
double g_profQueryMs = 0;  // wall time of all arena queries per save (parallel)
unsigned g_saveCounter = 1;  // first full check after 120 saves
// Load phases, summed until Snap2ProfileLog: write-watch query (arenas),
// .data/frame compare, plan (marks from logs), restore copies, drop+shift
// logs, write-watch reset.
double g_ldPh[6];
unsigned g_ldN = 0;
double g_ldLogPages = 0, g_ldTouched = 0, g_ldResetMB = 0;
// Pages left out (Snap2SkipRange), summed until Snap2ProfileLog.
double g_skipSaved = 0, g_skipLoaded = 0, g_skipPagesNow = 0;
// Every range left out, with the save it began after. A load to that save or an
// earlier one goes back to when the memory was something else (another block,
// free memory with heap bookkeeping in it): the pages were not saved since, so
// all of them are put back from the shadow, which still holds the content of
// that last save. Kept after the range is given back, for the same reason.
struct SkipRec {
    int region;
    size_t p0, p1;
    unsigned after;  // g_saveId when it began
    bool active;
};
constexpr int kSkipRecs = 512;
SkipRec g_skipRecs[kSkipRecs];
int g_numSkipRecs = 0;
unsigned g_saveId = 0;  // id of the latest save (loads count it back)
unsigned g_skipUndone = 0;

double MsSince(const LARGE_INTEGER& a) {
    LARGE_INTEGER b;
    QueryPerformanceCounter(&b);
    return 1000.0 * double(b.QuadPart - a.QuadPart) / double(g_freq.QuadPart);
}

bool LogPageAlloc(uint32_t* idx) {
    if (g_numFreeLog) {
        *idx = g_freeLog[--g_numFreeLog];
        return true;
    }
    return g_logPool.Alloc(idx);
}

void LogPageFree(uint32_t idx) {
    if (idx == kNoSlot || IsFill(idx)) return;
    if (g_numFreeLog == g_capFreeLog) {
        g_capFreeLog = g_capFreeLog ? g_capFreeLog * 2 : 4096;
        g_freeLog = static_cast<uint32_t*>(realloc(g_freeLog, g_capFreeLog * sizeof(uint32_t)));
    }
    g_freeLog[g_numFreeLog++] = idx;
}

void DropLog(LogEntry& e) {
    for (int i = 0; i < e.n; ++i) LogPageFree(e.pages[i].before);
    e.n = 0;
}

void AddRegion(unsigned char* base, size_t size, bool ww) {
    Region& r = g_regions[g_numRegions++];
    r.base = base;
    r.size = size;
    r.pages = (size + kPage - 1) / kPage;
    r.writeWatch = ww;
    r.holeLo = r.holeHi = r.pages;  // no gap known: whole region until the baseline has looked
    r.fullOnly = false;
    r.mark = static_cast<uint32_t*>(malloc(r.pages * sizeof(uint32_t)));
    for (size_t i = 0; i < r.pages; ++i) r.mark[i] = kUnset;
    r.usedEnd = 0;
    r.wn = 0;
    r.skip = nullptr;
    r.stepBit = nullptr;
    r.wbuf = ww ? static_cast<ULONG_PTR*>(
                      VirtualAlloc(nullptr, r.pages * sizeof(ULONG_PTR), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))
                : nullptr;
    r.slot =static_cast<uint32_t*>(malloc(r.pages * sizeof(uint32_t)));
    for (size_t i = 0; i < r.pages; ++i) r.slot[i] = kNoSlot;
}

// Copies one page (handles the partial last page of non-arena regions).
void CopyPage(unsigned char* dst, const unsigned char* src, size_t bytes) { memcpy(dst, src, bytes); }
size_t PageBytes(const Region& r, size_t page) {
    size_t off = page * kPage;
    return off + kPage <= r.size ? kPage : r.size - off;
}

// Written pages in [lo, lo+bytes) since the last reset, appended to buf.
// The query and the reset are one atomic call (WRITE_WATCH_FLAG_RESET): saves
// no longer suspend the other threads, and a separate reset could clear a
// page another thread wrote between the two calls. Queries go in chunks of
// 8,192 entries: a buffer with room for every page of the largest arena
// (~850 KB) made each call cost ~0.75 ms more. When a chunk fills, the next
// one continues after the last page returned.
size_t QueryRange(unsigned char* lo, size_t bytes, ULONG_PTR* buf, size_t cap, bool reset) {
    constexpr ULONG_PTR kChunk = 8192;
    unsigned char* end = lo + bytes;
    size_t n = 0;
    while (lo < end && n < cap) {
        ULONG_PTR count = cap - n < kChunk ? cap - n : kChunk;
        DWORD gran = 0;
        if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0, lo, end - lo, reinterpret_cast<PVOID*>(buf + n), &count,
                          &gran) != 0)
            break;
        n += count;
        if (count < kChunk) break;  // got everything
        lo = reinterpret_cast<unsigned char*>(buf[n - 1]) + kPage;
    }
    return n;
}

// Arenas are queried only where they are used: the query cost scales with the
// range (832 MB arena ~1 ms). Two tries that failed: "up to the highest page
// written, plus a 16 / 256-page tail" - each time a page sat just below the
// tail, because the top of every arena is a written block (data from before
// allocation tracking began). So the arena is split at its largest unwritten
// gap at baseline: bottom part (grows with allocations, bounded by the heap
// high-water mark) and top part.
constexpr size_t kMarginPages = 64;  // 256 KB past each used part (TLSF headers of free blocks)
constexpr size_t kMinTopPages = 16;  // always query the last 64 KB (TLSF end sentinel)
// Third try: the "gap" idea failed too - the largest never-written gap was only
// 10-14 pages (the game writes nearly every arena page once, probably clearing
// it at startup), Main had none. But the full-range checks showed battle
// writes stay low in each arena. So the bottom part is bounded by the heap
// high-water mark alone; pages above it that were written once (startup) are
// assumed static, and the periodic full-range check verifies that. If a check
// ever finds a write there, the region falls back to full queries for good
// (r.fullOnly).
size_t BottomEnd(const Region& r) {
    if (r.fullOnly || !r.usedEnd) return r.pages;
    size_t e = r.usedEnd + kMarginPages;
    return e < r.pages ? e : r.pages;
}
size_t TopStart(const Region&r) { return r.pages - kMinTopPages; }
bool SplitQuery(const Region& r) { return BottomEnd(r) < TopStart(r); }
size_t QueriedPages(const Region& r) { return SplitQuery(r) ? BottomEnd(r) + (r.pages - TopStart(r)) : r.pages; }

// Pages written since the last reset, for a write-watch region. full = whole
// region (baseline and the periodic safety check).
// Results go to r.wbuf / r.wn.
size_t DirtyPages(Region& r, bool reset, bool full = false) {
    size_t n;
    if (full || !SplitQuery(r)) {
        n = QueryRange(r.base, r.size, r.wbuf, r.pages, reset);
    } else {
        size_t lo = BottomEnd(r), hi = TopStart(r);
        n = QueryRange(r.base, lo * kPage, r.wbuf, r.pages, reset);
        n += QueryRange(r.base + hi * kPage, r.size - hi * kPage, r.wbuf + n, r.pages - n, reset);
    }
    r.wn = n;
    return n;
}

// ---- parallel queries -------------------------------------------------------------------
// The write-watch query is ~1 ms per save (cost scales with the range) and runs
// 9 times per 7-frame rollback. Each arena is queried on its own helper thread.
// Helpers are created at startup (creating threads while others are suspended
// could deadlock on the loader lock) and are never suspended by savestate.cpp.
constexpr int kHelpers = 3;
struct Helper {
    HANDLE thread, go, done;
    DWORD tid;
    void (*job)(Helper&);
    // query job
    Region* r;
    bool reset, full;
    // restore job: entries [k0, k1) of the load's touched-page list
    size_t k0, k1;
    unsigned bytes;
} g_helpers[kHelpers];
int g_numHelpers = 0;
bool g_parallel = true;

DWORD WINAPI HelperMain(void* arg) {
    Helper& h = *static_cast<Helper*>(arg);
    for (;;) {
        WaitForSingleObject(h.go, INFINITE);
        h.job(h);
        SetEvent(h.done);
    }
}

void QueryJob(Helper& h) { DirtyPages(*h.r, h.reset, h.full); }

// Queries every arena (results in each region's wbuf/wn), in parallel when
// helpers exist. `fullAll` = whole-range query for all of them.
void QueryArenas(bool reset, bool fullAll) {
    Region* arenas[10];
    int na = 0;
    for (int ri = 0; ri < g_numRegions; ++ri)
        if (g_regions[ri].writeWatch) arenas[na++] = &g_regions[ri];
    int used = 0;
    if (g_parallel) {
        // First arena on this thread, the others on helpers.
        for (int i = 1; i < na && used < g_numHelpers; ++i, ++used) {
            Helper& h = g_helpers[used];
            h.job = &QueryJob;
            h.r = arenas[i];
            h.reset = reset;
            h.full = fullAll;
            SetEvent(h.go);
        }
    }
    if (na) DirtyPages(*arenas[0], reset, fullAll);
    for (int i = used + 1; i < na; ++i) DirtyPages(*arenas[i], reset, fullAll);  // no helper left
    for (int i = 0; i < used; ++i) WaitForSingleObject(g_helpers[i].done, INFINITE);
}

// Records page p of region ri as changed: optionally log its shadow content
// (the "before" image, needed only when older saves stay reachable), then
// refresh the shadow from live memory.
// ---- outside-the-step write diagnostic ----------------------------------------------------
// During the F12 test: pages a save finds changed that the preceding battle
// step did NOT write were written between frames (render, input, tasks, other
// threads). A rollback undoes those writes and only replays steps, so any of
// them that the step later reads makes re-simulation diverge.
bool g_outsideDiag = false;   // the next save compares against the last step's pages
bool g_stepMarked = false;    // stepBit holds a live step's pages
struct OutsideHit {
    uint32_t key;             // region << 24 | page (0 = empty)
    unsigned frames;          // saves that found it written outside the step
    uint16_t firstOff, lastOff;
    unsigned diffBytes;       // bytes that differed, summed
    uint32_t addr;            // first changed byte (kept: the regions are gone when a fight ends)
    uint8_t kind;             // 0 arena, 1 .data, 2 stack frame
};
constexpr int kOutsideHits = 4096;
OutsideHit g_outsideHits[kOutsideHits];
LogPage* g_stepList = nullptr;  // pages set in stepBit (to clear them)
size_t g_stepListN = 0, g_stepListCap = 0;

void NoteOutside(int ri, size_t p, const unsigned char* oldPage, const unsigned char* live, size_t n) {
    size_t first = n, last = 0, diff = 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char o = oldPage ? oldPage[i] : 0;
        if (o != live[i]) {
            if (first == n) first = i;
            last = i;
            ++diff;
        }
    }
    if (!diff) return;
    uint32_t key = ((uint32_t)ri << 24) | (uint32_t)p;
    uint32_t h = (key * 2654435761u) % kOutsideHits;
    for (int probe = 0; probe < 64; ++probe, h = (h + 1) % kOutsideHits) {
        OutsideHit& e = g_outsideHits[h];
        if (e.key == key || !e.key) {
            if (!e.key) {
                e.key = key;
                e.firstOff = (uint16_t)first;
                e.addr = (uint32_t)(reinterpret_cast<uintptr_t>(live) + first);
                e.kind = (uint8_t)(g_regions[ri].writeWatch ? 0 : ri == g_numRegions - 2 ? 1 : 2);
            }
            ++e.frames;
            e.lastOff = (uint16_t)last;
            e.diffBytes += (unsigned)diff;
            return;
        }
    }
}

bool CommitPage(int ri, size_t p, LogEntry* log, unsigned* bytes) {
    Region& r = g_regions[ri];
    size_t n = PageBytes(r, p);
    if (g_outsideDiag && g_stepMarked && r.stepBit && !r.stepBit[p])
        NoteOutside(ri, p, r.slot[p] != kNoSlot ? g_shadowPool.Get(r.slot[p]) : nullptr, r.base + p * kPage, n);
    uint32_t before = kNoSlot;
    bool logged = log != nullptr;
    if (r.slot[p] != kNoSlot) {
        int fill = n == kPage ? UniformByte(g_shadowPool.Get(r.slot[p]), n) : -1;
        if (log && fill >= 0) {
            before = kFillBase + (uint32_t)fill;  // one byte value throughout: no log page needed
            ++g_fillPages;
        } else if (log) {
            if (LogPageAlloc(&before)) {
                memcpy(g_logPool.Get(before), g_shadowPool.Get(r.slot[p]), n);
                *bytes += (unsigned)n;
            } else {
                // No memory for the before-image: the query already cleared
                // the page's written flag, so the new content must still go
                // to the shadow (else the write is lost and a later load
                // restores half a change - heap corruption). Older saves can
                // no longer be rebuilt: Snap2Save drops them.
                g_logOverflow = true;
                logged = false;
            }
        }
    } else if (!g_shadowPool.Alloc(&r.slot[p])) {
        g_shadowOverflow = true;  // cannot track this page at all: the snapshot is unusable
        return false;
    }
    memcpy(g_shadowPool.Get(r.slot[p]), r.base + p * kPage, n);
    *bytes += (unsigned)n;
    if (logged) log->Add({(uint16_t)ri, (uint32_t)p, before});
    return true;
}

// Puts page p back to its shadow content (zero if it has no shadow).
void RevertPage(Region& r, size_t p, unsigned* bytes) {
    size_t n = PageBytes(r, p);
    if (r.slot[p] == kNoSlot) memset(r.base + p * kPage, 0, n);
    else memcpy(r.base + p * kPage, g_shadowPool.Get(r.slot[p]), n);
    *bytes += (unsigned)n;
}

}  // namespace

void Snap2DiagStepEnd() {
    if (!g_baseline) return;
    size_t total = 0;
    for (int ri = 0; ri < g_numRegions; ++ri) total += g_regions[ri].pages;
    if (g_stepListCap < total) {
        if (g_stepList) VirtualFree(g_stepList, 0, MEM_RELEASE);
        g_stepList = static_cast<LogPage*>(
            VirtualAlloc(nullptr, total * sizeof(LogPage), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_stepListCap = g_stepList ? total : 0;
        if (!g_stepList) return;
    }
    // Clear marks left from a step whose save never came (e.g. a rollback).
    for (size_t k = 0; k < g_stepListN; ++k) g_regions[g_stepList[k].region].stepBit[g_stepList[k].page] = 0;
    g_stepListN = 0;
    auto mark = [](int ri, size_t p) {
        Region& r = g_regions[ri];
        if (r.stepBit[p] || g_stepListN >= g_stepListCap) return;
        r.stepBit[p] = 1;
        g_stepList[g_stepListN++] = {(uint16_t)ri, (uint32_t)p, 0};
    };
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (!r.stepBit) {
            r.stepBit = static_cast<uint8_t*>(VirtualAlloc(nullptr, r.pages, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!r.stepBit) return;
        }
    }
    QueryArenas(false, true);  // whole arenas, no reset: everything the step wrote
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (r.writeWatch) {
            for (size_t k = 0; k < r.wn; ++k) {
                size_t p = (reinterpret_cast<unsigned char*>(r.wbuf[k]) - r.base) / kPage;
                if (p < r.pages) mark(ri, p);
            }
        } else {
            for (size_t p = 0; p < r.pages; ++p)
                if (memcmp(r.base + p * kPage, g_shadowPool.Get(r.slot[p]), PageBytes(r, p)) != 0) mark(ri, p);
        }
    }
    g_stepMarked = true;
    g_outsideDiag = true;
}

void Snap2DiagReport(int top) {
    uintptr_t gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    int shown = 0, used = 0;
    for (const OutsideHit& e : g_outsideHits) used += e.key != 0;
    Log("snap2: pages written between frames (outside the battle step), %d distinct; most frequent first:", used);
    bool done[kOutsideHits] = {};
    for (; shown < top; ++shown) {
        int best = -1;
        for (int i = 0; i < kOutsideHits; ++i)
            if (g_outsideHits[i].key && !done[i] && (best < 0 || g_outsideHits[i].frames > g_outsideHits[best].frames))
                best = i;
        if (best < 0) break;
        done[best] = true;
        const OutsideHit& e = g_outsideHits[best];
        int ri = (int)(e.key >> 24);
        size_t p = e.key & 0xFFFFFF;
        uintptr_t addr = e.addr;
        const char* kind = e.kind == 0 ? "arena" : e.kind == 1 ? ".data" : "frame";
        char desc[256] = "";
        if (e.kind == 1) wsprintfA(desc, "game.exe+0x%06X", (unsigned)(addr - gameBase));
        else if (e.kind == 2) lstrcpynA(desc, "startup stack frame", sizeof(desc));
        else if (!AllocProfDescribe(addr, desc, sizeof(desc))) lstrcpynA(desc, "-", sizeof(desc));
        Log("  %5u frames  %s %d page %u bytes +0x%03X..+0x%03X (%u bytes changed in all)  %08X  %s", e.frames, kind, ri,
            (unsigned)p, e.firstOff, e.lastOff, e.diffBytes, (unsigned)addr, desc);
    }
}

void Snap2DiagReset() { memset(g_outsideHits, 0, sizeof(g_outsideHits)); }

void Snap2Init(bool parallel) {
    g_parallel = parallel;
    if (!parallel || g_numHelpers) return;
    for (int i = 0; i < kHelpers; ++i) {
        Helper& h = g_helpers[i];
        h.go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        h.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        h.thread = CreateThread(nullptr, 64 * 1024, HelperMain, &h, 0, &h.tid);
        if (!h.go || !h.done || !h.thread) break;
        SetThreadPriority(h.thread, THREAD_PRIORITY_ABOVE_NORMAL);
        ++g_numHelpers;
    }
    Log("snap2: %d write-watch helper threads", g_numHelpers);
}

bool Snap2IsHelperThread(DWORD tid) {
    for (int i = 0; i < g_numHelpers; ++i)
        if (g_helpers[i].tid == tid) return true;
    return false;
}

void Snap2ProfileLog() {
    if (!g_profSaves) return;
    double n = g_profSaves;
    if (g_skipPagesNow > 0 || g_skipSaved > 0)
        Log("  snap2 pages left out (sprite buffers): %.0f now; per save %.1f, per load %.1f; ranges undone by loads %u", g_skipPagesNow,
            g_skipSaved / n, g_ldN ? g_skipLoaded / g_ldN : 0.0, g_skipUndone);
    g_skipUndone = 0;
    g_skipSaved = 0;
    g_skipLoaded = 0;
    for (int ri = 0; ri < g_numRegions && ri < kProfRegions; ++ri) {
        const Region& r = g_regions[ri];
        const char* kind = ri < g_numRegions - 2 ? "arena" : ri == g_numRegions - 2 ? ".data" : "frame";
        const RegionProf& pr = g_prof[ri];
        Log("  snap2 save per region: %s %u MB (queried %u MB) - write-watch query %.2f ms, copy/compare %.2f "
            "ms, %.1f pages",
            kind, (unsigned)(r.size >> 20), r.writeWatch ? (unsigned)((QueriedPages(r) * kPage) >> 20) : 0,
            pr.watchMs / n, pr.copyMs / n, pr.pages / n);
        if (r.writeWatch)
            Log("    baseline gap pages %u..%u, heap high-water page %u, of %u pages -> queried 0..%u and %u..%u",
                (unsigned)r.holeLo, (unsigned)r.holeHi, (unsigned)r.usedEnd, (unsigned)r.pages,
                (unsigned)(SplitQuery(r) ? BottomEnd(r) : r.pages), (unsigned)(SplitQuery(r) ? TopStart(r) : r.pages),
                (unsigned)r.pages);
        if (pr.checks)
            Log("    full-range check x%u: %u pages written outside the queried range%s (first at page %u, limit %u)",
                pr.checks, pr.outside, pr.outside ? " - LIMIT TOO LOW, region now queried in full" : "",
                pr.firstOutside, pr.limitPages);
    }
    Log("  snap2 save: all arena write-watch queries %.2f ms wall time (%s, %d helper threads)", g_profQueryMs / n,
        g_parallel && g_numHelpers ? "parallel" : "one after another", g_numHelpers);
    memset(g_prof, 0, sizeof(g_prof));
    g_profSaves = 0;
    g_profQueryMs = 0;
    if (g_ldN) {
        double m = g_ldN;
        Log("  snap2 load phases (%u loads): query %.2f, .data/frame compare %.2f, plan %.2f (%.0f log pages), "
            "restore %.2f (%.0f pages), drop logs %.2f, reset %.2f ms (%.0f MB span)",
            g_ldN, g_ldPh[0] / m, g_ldPh[1] / m, g_ldPh[2] / m, g_ldLogPages / m, g_ldPh[3] / m, g_ldTouched / m,
            g_ldPh[4] / m, g_ldPh[5] / m, g_ldResetMB / m);
        memset(g_ldPh, 0, sizeof(g_ldPh));
        g_ldN = 0;
        g_ldLogPages = g_ldTouched = g_ldResetMB = 0;
    }
}

// Used ends given before the baseline (regions do not exist yet): kept here
// and applied when the regions are created, so the baseline already knows
// which part of each arena is in use.
struct PendingEnd {
    const unsigned char* in;
    const unsigned char* end;
};
PendingEnd g_pendingEnds[16];
int g_numPendingEnds = 0;

void Snap2SetUsedEnd(const void* inRegion, const void* usedEnd) {
    auto a = static_cast<const unsigned char*>(inRegion);
    auto e = static_cast<const unsigned char*>(usedEnd);
    if (!g_baseline && g_numPendingEnds < 16) g_pendingEnds[g_numPendingEnds++] = {a, e};
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (!r.writeWatch || a < r.base || a >= r.base + r.size) continue;
        if (e <= r.base) return;
        size_t pages = (size_t(e - r.base) + kPage - 1) / kPage;
        if (pages > r.pages) pages = r.pages;
        if (pages > r.usedEnd) r.usedEnd = pages;  // high-water marks only grow
        return;
    }
}

namespace {
// Per arena, for the whole session: pages ever seen written. A baseline finds
// written pages with GetWriteWatch(RESET), which only reports writes since the
// last reset - so a second baseline (F1 first, then F12 with another ring
// size, or a new fight) saw only ~7,600 of ~300,000 pages and treated the rest
// as zero; reverting one of those wrote zeros over live objects (two crashes).
struct Ever {
    unsigned char* base;
    size_t pages;
    uint8_t* bits;
};
Ever g_ever[8];

uint8_t* EverBits(unsigned char* base, size_t pages) {
    for (Ever& e : g_ever) {
        if (e.base == base && e.pages == pages) return e.bits;
        if (!e.base) {
            // VirtualAlloc (zeroed), not calloc: this can run with threads suspended.
            e.bits = static_cast<uint8_t*>(VirtualAlloc(nullptr, pages, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!e.bits) return nullptr;
            e.base = base;
            e.pages = pages;
            return e.bits;
        }
    }
    return nullptr;
}
// ---- lost-write diagnosis ------------------------------------------------------------------
// A load restored one page of a freed heap block but not the next page,
// whose write had gone unrecorded (heap check after a load, two-game test).
// Two ways a write can be lost: CommitPage failing (pool memory) after the
// query already cleared the page's written flag, and anything else that
// leaves a page different from its shadow without a written flag. Messages
// are kept here and logged after the save (no Log while heap locks are held).
unsigned g_commitFailures = 0;
bool g_verify = false;
unsigned g_verifySaves = 0;
char g_diagMsg[8][200];
int g_numDiagMsg = 0;
void DiagMsg(const char* fmt, ...) {
    if (g_numDiagMsg >= 8) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(g_diagMsg[g_numDiagMsg++], 200, _TRUNCATE, fmt, ap);
    va_end(ap);
}
void NoteCommitFailure(int ri, size_t p) {
    if (g_commitFailures++ < 4)
        DiagMsg("snap2: SAVE LOST A PAGE - region %d page %u could not be recorded (shadow pool %u MB, log pool %u MB, "
                "%d recycled log pages)",
                ri, (unsigned)p, (unsigned)(g_shadowPool.used * kPage >> 20), (unsigned)(g_logPool.used * kPage >> 20),
                g_numFreeLog);
}
// Right after a save every tracked page must equal its shadow.
void VerifyAfterSave() {
    unsigned bad = 0, checked = 0;
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (!r.writeWatch) continue;
        size_t lim = SplitQuery(r) ? BottomEnd(r) : r.pages;
        for (size_t p = 0; p < r.pages; ++p) {
            if (p >= lim && p < TopStart(r)) continue;
            if (r.slot[p] == kNoSlot) continue;  // never shadowed (free memory above the used end at baseline)
            ++checked;
            const unsigned char* live = r.base + p * kPage;
            size_t n = PageBytes(r, p);
            bool same;
            if (r.slot[p] == kNoSlot) {
                same = true;
                for (size_t i = 0; i < n; i += 4)
                    if (*reinterpret_cast<const uint32_t*>(live + i)) {
                        same = false;
                        break;
                    }
            } else {
                same = memcmp(live, g_shadowPool.Get(r.slot[p]), n) == 0;
            }
            if (same) continue;
            if (bad++ < 4) {
                ULONG_PTR one[1];
                ULONG_PTR cnt = 1;
                DWORD gran = 0;
                bool flagged = GetWriteWatch(0, r.base + p * kPage, kPage, reinterpret_cast<PVOID*>(one), &cnt, &gran) == 0 && cnt;
                DiagMsg("snap2: LOST WRITE - region %d page %u (%p) differs from its shadow right after a save; "
                        "written flag now %s, shadow slot %s",
                        ri, (unsigned)p, r.base + p * kPage, flagged ? "set" : "clear", r.slot[p] == kNoSlot ? "none" : "yes");
            }
        }
    }
    DiagMsg("snap2: shadow check after save #%u: %u pages compared, %u differ (log pool %u MB, %u before-images stored as a fill value so far)",
            g_verifySaves, checked, bad, (unsigned)(g_logPool.used * kPage >> 20), g_fillPages);
}
}  // namespace

bool Snap2Available() {
    Arena a[8];
    return ArenaList(a, 8) >= 4;
}

bool Snap2HasBaseline() { return g_baseline; }
int Snap2Saves() { return g_saves; }
Snap2Stats Snap2LastStats() { return g_stats; }

void Snap2Drop() {
    for (int i = 0; i < kMaxRing; ++i) {
        free(g_log[i].pages);
        g_log[i] = LogEntry();
    }
    // The outside-write diagnostic's page list points into these regions.
    g_stepListN = 0;
    g_stepMarked = false;
    g_outsideDiag = false;
    for (int i = 0; i < g_numRegions; ++i) {
        // Remember which arena pages this snapshot knew to be written: the
        // write-watch bits were reset by it, so the next baseline can't see them.
        if (g_regions[i].writeWatch) {
            if (uint8_t* ever = EverBits(g_regions[i].base, g_regions[i].pages))
                for (size_t p = 0; p < g_regions[i].pages; ++p)
                    if (g_regions[i].slot[p] != kNoSlot) ever[p] = 1;
        }
        free(g_regions[i].slot);
        free(g_regions[i].mark);
        if (g_regions[i].wbuf) VirtualFree(g_regions[i].wbuf, 0, MEM_RELEASE);
        g_regions[i].wbuf = nullptr;
        if (g_regions[i].stepBit) VirtualFree(g_regions[i].stepBit, 0, MEM_RELEASE);
        g_regions[i].stepBit = nullptr;
        if (g_regions[i].skip) VirtualFree(g_regions[i].skip, 0, MEM_RELEASE);
        g_regions[i].skip = nullptr;
    }
    g_skipPagesNow = 0;
    g_numSkipRecs = 0;
    g_saveId = 0;
    g_numRegions = 0;
    g_shadowPool.Free();
    g_logPool.Free();
    free(g_freeLog);
    g_freeLog = nullptr;
    g_numFreeLog = g_capFreeLog = 0;
    g_saves = 0;
    g_baseline = false;
}

bool Snap2Baseline(unsigned char* data, size_t dataSize, unsigned char* frame, size_t frameSize) {
    QueryPerformanceFrequency(&g_freq);
    Snap2Drop();
    memset(g_prof, 0, sizeof(g_prof));
    g_profSaves = 0;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    Arena arenas[8];
    int na = ArenaList(arenas, 8);
    if (na < 1) return false;
    // Track each arena by its page-aligned VirtualAlloc range: GetWriteWatch
    // reports real page addresses, and the game's arena pointer is +0x80 into
    // the allocation. (First version used the game pointer: every "page" then
    // straddled two real pages and loads restored bytes to the wrong places.)
    for (int i = 0; i < na; ++i)
        AddRegion(static_cast<unsigned char*>(arenas[i].alloc), arenas[i].allocSize, true);
    AddRegion(data, dataSize, false);
    AddRegion(frame, frameSize, false);
    // Used ends known before the baseline (heap high-water marks and tops).
    {
        PendingEnd pend[16];
        int np = g_numPendingEnds;
        memcpy(pend, g_pendingEnds, sizeof(pend));
        for (int i = 0; i < np; ++i) Snap2SetUsedEnd(pend[i].in, pend[i].end);
        g_numPendingEnds = 0;
    }

    size_t totalPages = 0;
    for (int i = 0; i < g_numRegions; ++i) totalPages += g_regions[i].pages;
    if (g_touched.cap < totalPages) {
        if (g_touched.pages) VirtualFree(g_touched.pages, 0, MEM_RELEASE);
        g_touched.pages = static_cast<LogPage*>(
            VirtualAlloc(nullptr, totalPages * sizeof(LogPage), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_touched.cap = g_touched.pages ? totalPages : 0;
    }
    for (int i = 0; i < g_numRegions; ++i) {
        if (g_regions[i].writeWatch && !g_regions[i].wbuf) {
            Log("snap2: no memory for write-watch results - baseline aborted");
            return false;
        }
    }

    unsigned bytes = 0, pages = 0, skippedAbove = 0;
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (r.writeWatch) {
            const ULONG_PTR* wb = r.wbuf;
            // Pages written since the last reset, plus every page an earlier
            // snapshot knew was written (see Ever).
            size_t n = DirtyPages(r, true, true);
            uint8_t* ever = EverBits(r.base, r.pages);
            if (!ever) {
                Log("snap2: no memory for the written-page map - baseline aborted");
                return false;
            }
            for (size_t k = 0; k < n; ++k) {
                size_t p = (reinterpret_cast<unsigned char*>(wb[k]) - r.base) / kPage;
                if (p < r.pages) ever[p] = 1;
            }
            // Pages above the heap's used end (free memory, never written in a
            // fight) get no shadow: saves ~450 MB of the 32-bit address space,
            // which the rollback logs ran out of at round ends. If one is
            // written later (the heap grows), its first save logs it as zero -
            // at every earlier save it was free memory, its content unused.
            bool split = SplitQuery(r);
            size_t lim = BottomEnd(r), topStart = TopStart(r);
            for (size_t p = 0; p < r.pages; ++p) {
                if (!ever[p]) continue;
                if (split && p >= lim && p < topStart) {
                    ++skippedAbove;
                    continue;
                }
                // A page without a shadow counts as zero, so running out of
                // memory here must not be silent.
                if (!g_shadowPool.Alloc(&r.slot[p])) {
                    Log("snap2: out of memory for the shadow after %u pages - baseline aborted", pages);
                    g_baseline = false;
                    return false;
                }
                memcpy(g_shadowPool.Get(r.slot[p]), r.base + p * kPage, PageBytes(r, p));
                bytes += (unsigned)PageBytes(r, p);
                ++pages;
            }
        } else {
            for (size_t p = 0; p < r.pages; ++p) {
                if (!g_shadowPool.Alloc(&r.slot[p])) return false;
                memcpy(g_shadowPool.Get(r.slot[p]), r.base + p * kPage, PageBytes(r, p));
                bytes += (unsigned)PageBytes(r, p);
                ++pages;
            }
        }
    }
    g_baseline = true;
    g_saves = 1;  // the baseline itself is the first reachable save
    g_stats = {pages, bytes, MsSince(t), (unsigned)(g_shadowPool.used * kPage >> 20)};
    Log("snap2: baseline %u pages (%u MB) in %.1f ms; %u pages above the heaps' used ends left out (%u MB)", pages,
        bytes >> 20, g_stats.ms, skippedAbove, skippedAbove / 256);
    g_logOverflow = g_shadowOverflow = false;
    {
        // Address space left for rollback logs (32-bit process).
        size_t freeTotal = 0, freeLargest = 0;
        MEMORY_BASIC_INFORMATION mbi;
        for (const unsigned char* a = nullptr; VirtualQuery(a, &mbi, sizeof(mbi)) == sizeof(mbi);) {
            if (mbi.State == MEM_FREE) {
                freeTotal += mbi.RegionSize;
                if (mbi.RegionSize > freeLargest) freeLargest = mbi.RegionSize;
            }
            const unsigned char* next = static_cast<const unsigned char*>(mbi.BaseAddress) + mbi.RegionSize;
            if (next <= a) break;
            a = next;
        }
        Log("snap2: address space left after the baseline: %u MB free, largest free block %u MB",
            (unsigned)(freeTotal >> 20), (unsigned)(freeLargest >> 20));
    }
    return true;
}

void Snap2Save(int ring) {
    if (!g_baseline) return;
    if (ring < 1) ring = 1;
    if (ring > kMaxRing) ring = kMaxRing;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    int logs = g_saves - 1;
    LogEntry* log = nullptr;
    if (ring > 1) {
        // The oldest save falls out when the ring is full.
        if (logs >= ring - 1) {
            DropLog(g_log[logs - 1]);
            --logs;
        }
        LogEntry fresh = g_log[logs];  // reuse its buffer
        for (int i = logs; i > 0; --i) g_log[i] = g_log[i - 1];
        g_log[0] = fresh;
        g_log[0].n = 0;
        log = &g_log[0];
        ++logs;
    } else {
        for (int i = 0; i < logs; ++i) DropLog(g_log[i]);
        logs = 0;
    }
    unsigned bytes = 0, pages = 0;
    // Every 120th save queries each whole arena, to check nothing is written
    // outside the limited range (such pages are still committed here, but
    // would have been missed by earlier saves).
    bool check = g_saveCounter % 120 == 0;
    {
        LARGE_INTEGER q0, q1;
        QueryPerformanceCounter(&q0);
        QueryArenas(true, check);
        QueryPerformanceCounter(&q1);
        g_profQueryMs += 1000.0 * double(q1.QuadPart - q0.QuadPart) / double(g_freq.QuadPart);
    }
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        LARGE_INTEGER a, b, c;
        QueryPerformanceCounter(&a);
        unsigned regionPages = 0;
        if (r.writeWatch) {
            bool split = SplitQuery(r);
            size_t lim = BottomEnd(r), top = TopStart(r);
            size_t n = r.wn;
            QueryPerformanceCounter(&b);
            for (size_t k = 0; k < n; ++k) {
                size_t p = (reinterpret_cast<unsigned char*>(r.wbuf[k]) - r.base) / kPage;
                if (check && split && p >= lim && p < top && ri < kProfRegions) {
                    ++g_prof[ri].outside;
                    if (!g_prof[ri].firstOutside) g_prof[ri].firstOutside = (unsigned)p;
                }
                if (p < r.pages) {
                    if (r.skip && r.skip[p]) {
                        ++g_skipSaved;
                        continue;
                    }
                    if (CommitPage(ri, p, log, &bytes)) ++regionPages;
                    else NoteCommitFailure(ri, p);
                }
            }
            if (check && ri < kProfRegions) {
                ++g_prof[ri].checks;
                g_prof[ri].limitPages = (unsigned)lim;
            }
            if (check && split && ri < kProfRegions && g_prof[ri].outside) r.fullOnly = true;
        } else {
            b = a;  // no write-watch query: the compare scan counts as "copy"
            for (size_t p = 0; p < r.pages; ++p) {
                if (memcmp(r.base + p * kPage, g_shadowPool.Get(r.slot[p]), PageBytes(r, p)) == 0) continue;
                if (CommitPage(ri, p, log, &bytes)) ++regionPages;
            }
        }
        QueryPerformanceCounter(&c);
        if (ri < kProfRegions) {
            g_prof[ri].watchMs += 1000.0 * double(b.QuadPart - a.QuadPart) / double(g_freq.QuadPart);
            g_prof[ri].copyMs += 1000.0 * double(c.QuadPart - b.QuadPart) / double(g_freq.QuadPart);
            g_prof[ri].pages += regionPages;
        }
        pages += regionPages;
    }
    ++g_profSaves;
    ++g_saveCounter;
    ++g_saveId;
    // Outside-write diagnostic: the step's page marks are used up by this save.
    if (g_stepMarked) {
        for (size_t k = 0; k < g_stepListN; ++k) g_regions[g_stepList[k].region].stepBit[g_stepList[k].page] = 0;
        g_stepListN = 0;
        g_stepMarked = false;
    }
    g_outsideDiag = false;
    g_saves = logs + 1;
    if (g_logOverflow) {
        // Older saves can no longer be rebuilt (some before-images are missing):
        // only this save stays reachable. A deeper rollback fails cleanly.
        for (int i = 0; i < g_saves - 1 && i < kMaxRing; ++i) DropLog(g_log[i]);
        g_saves = 1;
        g_logOverflow = false;
        DiagMsg("snap2: out of address space for rollback logs (log pool %u MB) - older saves dropped, only this "
                "one can be loaded", (unsigned)(g_logPool.used * kPage >> 20));
    }
    if (g_shadowOverflow) {
        g_baseline = false;  // a page has no shadow: loads would restore garbage, so none are allowed
        DiagMsg("snap2: out of address space for the shadow (%u MB) - snapshot disabled for this fight",
                (unsigned)(g_shadowPool.used * kPage >> 20));
    }
    if (g_verify && ++g_verifySaves % 1800 == 0) VerifyAfterSave();  // ~150 ms: rarely (every ~30 s)
    g_stats = {pages, bytes, MsSince(t), (unsigned)(g_shadowPool.used * kPage >> 20)};
}

namespace {
// Restores entries [k0, k1) of the touched-page list to their marked source.
unsigned RestoreTouched(size_t k0, size_t k1) {
    unsigned bytes = 0;
    for (size_t k = k0; k < k1; ++k) {
        const LogPage& tp = g_touched.pages[k];
        Region& r = g_regions[tp.region];
        size_t p = tp.page;
        uint32_t src = r.mark[p];
        r.mark[p] = kUnset;
        size_t n = PageBytes(r, p);
        if (src == kFromShadow) {
            RevertPage(r, p, &bytes);
        } else {
            unsigned char* shadow = g_shadowPool.Get(r.slot[p]);
            if (src == kNoSlot) memset(shadow, 0, n);
            else if (IsFill(src)) memset(shadow, (int)(src & 0xFF), n);
            else memcpy(shadow, g_logPool.Get(src), n);
            memcpy(r.base + p * kPage, shadow, n);
            bytes += (unsigned)n * 2;
        }
    }
    return bytes;
}
void RestoreJob(Helper& h) { h.bytes = RestoreTouched(h.k0, h.k1); }
}  // namespace

bool Snap2Load(int back) {
    if (!g_baseline || back < 0 || back >= g_saves || !g_touched.cap) return false;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    unsigned bytes = 0, pages = 0;
    // Page span each region gets written to by this load (for the final reset).
    size_t touchLo[10], touchHi[10];
    for (int ri = 0; ri < g_numRegions; ++ri) touchLo[ri] = SIZE_MAX, touchHi[ri] = 0;
    auto touch = [&](int ri, size_t p) {
        if (p < touchLo[ri]) touchLo[ri] = p;
        if (p + 1 > touchHi[ri]) touchHi[ri] = p + 1;
    };
    // Each page is restored once, straight to its final content. (The first
    // version reverted pages changed since the latest save, then undid the
    // logs one save at a time: a page the fight writes every frame was copied
    // twice per log, ~15 times for a 7-frame rollback.)
    //   mark[p] = kFromShadow: changed since the latest save, not in any undone
    //             log -> the shadow already holds its target content
    //   mark[p] = log slot / kNoSlot: the before-image from the OLDEST undone
    //             log containing it (that is its content at the target save)
    g_touched.n = 0;
    auto note = [&](int ri, size_t p, uint32_t src) {
        Region& r = g_regions[ri];
        if (r.skip && r.skip[p]) {  // left out: keeps its live content
            ++g_skipLoaded;
            return;
        }
        if (r.mark[p] == kUnset) {
            g_touched.Add({(uint16_t)ri, (uint32_t)p, 0});
            touch(ri, p);
        }
        r.mark[p] = src;
    };
    LARGE_INTEGER lp0, lp1;
    QueryPerformanceCounter(&lp0);
    double ph[6] = {};
    auto lap = [&](int i) {
        QueryPerformanceCounter(&lp1);
        ph[i] += 1000.0 * double(lp1.QuadPart - lp0.QuadPart) / double(g_freq.QuadPart);
        lp0 = lp1;
    };
    // 0. Ranges left out since after the target save (or later): track them again
    //    and restore them whole.
    {
        unsigned target = g_saveId - (unsigned)back;
        int kept = 0;
        for (int i = 0; i < g_numSkipRecs; ++i) {
            const SkipRec s = g_skipRecs[i];
            if (s.after < target) {
                g_skipRecs[kept++] = s;
                continue;
            }
            Region& r = g_regions[s.region];
            for (size_t p = s.p0; p < s.p1; ++p) {
                if (r.skip && s.active && r.skip[p]) {
                    r.skip[p] = 0;
                    --g_skipPagesNow;
                }
                if (r.slot[p] != kNoSlot) note(s.region, p, kFromShadow);
            }
            ++g_skipUndone;
        }
        g_numSkipRecs = kept;
        g_saveId = target;
    }
    // 1. Pages written since the latest save.
    QueryArenas(false, false);
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (r.writeWatch) {
            size_t n = r.wn;
            for (size_t k = 0; k < n; ++k) {
                size_t p = (reinterpret_cast<unsigned char*>(r.wbuf[k]) - r.base) / kPage;
                if (p < r.pages) note(ri, p, kFromShadow);
            }
            lap(0);
        } else {
            for (size_t p = 0; p < r.pages; ++p) {
                if (memcmp(r.base + p * kPage, g_shadowPool.Get(r.slot[p]), PageBytes(r, p)) == 0) continue;
                note(ri, p, kFromShadow);
            }
            lap(1);
        }
    }
    unsigned logPages = 0;
    // 2. Pages in the logs being undone, newest log first: older logs overwrite
    //    the mark, so the oldest before-image wins.
    for (int i = 0; i < back; ++i) {
        const LogEntry& e = g_log[i];
        for (int k = 0; k < e.n; ++k) note(e.pages[k].region, e.pages[k].page, e.pages[k].before);
        logPages += (unsigned)e.n;
    }
    lap(2);
    // 3. Restore each touched page once (and the shadow, for logged pages),
    //    split across this thread and the helpers (every page is distinct).
    {
        size_t total = g_touched.n;
        int parts = 1;
        if (g_parallel && g_numHelpers && total >= 256) parts = 1 + g_numHelpers;
        size_t per = (total + parts - 1) / parts;
        for (int i = 1; i < parts; ++i) {
            Helper& h = g_helpers[i - 1];
            h.job = &RestoreJob;
            h.k0 = per * i < total ? per * i : total;
            h.k1 = per * (i + 1) < total ? per * (i + 1) : total;
            SetEvent(h.go);
        }
        bytes += RestoreTouched(0, per < total ? per : total);
        for (int i = 1; i < parts; ++i) {
            WaitForSingleObject(g_helpers[i - 1].done, INFINITE);
            bytes += g_helpers[i - 1].bytes;
        }
        pages = (unsigned)total;
    }
    lap(3);
    for (int i = 0; i < back; ++i) DropLog(g_log[i]);
    // Shift the remaining logs so the restored save is the latest again.
    if (back > 0) {
        int logs = g_saves - 1;
        for (int i = 0; i + back < logs; ++i) {
            LogEntry tmp = g_log[i];
            g_log[i] = g_log[i + back];
            g_log[i + back] = tmp;  // emptied entries move to the back (buffers kept)
        }
        g_saves -= back;
    }
    lap(4);
    // 3. Our own restore writes counted as "dirty": clear the tracking.
    // Only the span this load wrote needs it (see DirtyPages).
    size_t resetPages = 0;
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        if (r.writeWatch && touchHi[ri] > touchLo[ri]) {
            ResetWriteWatch(r.base + touchLo[ri] * kPage, (touchHi[ri] - touchLo[ri]) * kPage);
            resetPages += touchHi[ri] - touchLo[ri];
        }
    }
    lap(5);
    for (int i = 0; i < 6; ++i) g_ldPh[i] += ph[i];
    ++g_ldN;
    g_ldLogPages += logPages;
    g_ldTouched += (double)g_touched.n;
    g_ldResetMB += double(resetPages * kPage) / (1024.0 * 1024.0);
    g_stats = {pages, bytes, MsSince(t), (unsigned)(g_shadowPool.used * kPage >> 20)};
    return true;
}

}  // namespace mod

namespace mod {
// Diagnosis: what the last load did to the page holding `addr`.
void Snap2DescribeAddr(const void* addr, char* out, int cap) {
    auto a = static_cast<const unsigned char*>(addr);
    for (int ri = 0; ri < g_numRegions; ++ri) {
        const Region& r = g_regions[ri];
        if (a < r.base || a >= r.base + r.size) continue;
        size_t p = (size_t)(a - r.base) / kPage;
        bool touched = false;
        for (size_t k = 0; k < g_touched.n; ++k)
            if (g_touched.pages[k].region == ri && g_touched.pages[k].page == p) touched = true;
        int inLogs = 0;
        for (int i = 0; i < g_saves - 1 && i < kMaxRing; ++i)
            for (int k = 0; k < g_log[i].n; ++k)
                if (g_log[i].pages[k].region == ri && g_log[i].pages[k].page == p) ++inLogs;
        _snprintf_s(out, cap, _TRUNCATE,
                    "region %d page %u (%s, queried up to page %u%s), restored by the last load: %s, in %d remaining "
                    "logs, shadow slot %s",
                    ri, (unsigned)p, r.writeWatch ? "write-watch" : "compare", (unsigned)BottomEnd(r),
                    p >= BottomEnd(r) && p < TopStart(r) ? " - OUTSIDE the queried range" : "",
                    touched ? "yes" : "no", inLogs, r.slot[p] == kNoSlot ? "none" : "yes");
        return;
    }
    _snprintf_s(out, cap, _TRUNCATE, "not in any tracked region");
}
}  // namespace mod

namespace mod {
void Snap2SetVerify(bool on) { g_verify = on; }
void Snap2FlushDiag() {
    for (int i = 0; i < g_numDiagMsg; ++i) Log("%s", g_diagMsg[i]);
    g_numDiagMsg = 0;
}
}  // namespace mod

namespace mod {
// Pages left out of saves and loads: only whole pages inside [p, p + bytes).
// A page that is skipped is neither committed (its shadow goes stale) nor
// restored (it keeps its live content); when the range is given back, later
// writes are tracked again and their before-images come from that stale
// shadow - fine for memory whose content did not matter while it was left out.
int Snap2SkipRange(const void* p, size_t bytes, bool skip) {
    auto lo = reinterpret_cast<uintptr_t>(p), hi = lo + bytes;
    for (int ri = 0; ri < g_numRegions; ++ri) {
        Region& r = g_regions[ri];
        auto base = reinterpret_cast<uintptr_t>(r.base);
        if (!r.writeWatch || lo < base || hi > base + r.size) continue;
        size_t p0 = (lo - base + kPage - 1) / kPage, p1 = (hi - base) / kPage;
        if (p1 <= p0) return 0;
        if (!r.skip) {
            if (!skip) return 0;
            r.skip = static_cast<uint8_t*>(VirtualAlloc(nullptr, r.pages, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!r.skip) return 0;
        }
        if (p1 > r.pages) p1 = r.pages;
        if (skip) {
            if (g_numSkipRecs == kSkipRecs) {  // drop ended ranges no reachable save predates
                int kept = 0;
                for (int i = 0; i < g_numSkipRecs; ++i)
                    if (g_skipRecs[i].active || g_skipRecs[i].after + kMaxRing >= g_saveId) g_skipRecs[kept++] = g_skipRecs[i];
                g_numSkipRecs = kept;
            }
            if (g_numSkipRecs == kSkipRecs) return 0;
            g_skipRecs[g_numSkipRecs++] = {ri, p0, p1, g_saveId, true};
        } else {
            for (int i = 0; i < g_numSkipRecs; ++i)
                if (g_skipRecs[i].region == ri && g_skipRecs[i].p0 == p0 && g_skipRecs[i].p1 == p1) g_skipRecs[i].active = false;
        }
        int changed = 0;
        for (size_t q = p0; q < p1; ++q) {
            if (r.skip[q] == (uint8_t)skip) continue;
            r.skip[q] = (uint8_t)skip;
            ++changed;
        }
        g_skipPagesNow += skip ? changed : -changed;
        return changed;
    }
    return 0;
}

// The shadow is stale for those pages: the next save starts from a new baseline.
void Snap2SkipClear() {
    if (g_skipPagesNow > 0 || g_numSkipRecs) g_baseline = false;
    g_numSkipRecs = 0;
    for (int ri = 0; ri < g_numRegions; ++ri)
        if (g_regions[ri].skip) memset(g_regions[ri].skip, 0, g_regions[ri].pages);
    g_skipPagesNow = 0;
}
}  // namespace mod
