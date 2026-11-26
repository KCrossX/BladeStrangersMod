#include "memscan.h"

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

#include "log.h"

namespace mod {
namespace {

constexpr size_t kPage = 4096;

struct Region {
    uintptr_t base;
    size_t size;
    DWORD type;     // MEM_PRIVATE / MEM_IMAGE / MEM_MAPPED
    uintptr_t allocBase;
    uint64_t* hashes;  // one per page
};

Region* g_regions = nullptr;
int g_numRegions = 0;
int g_state = 0;  // 0 idle, 1 take first snapshot, 2 take second + report

uint64_t HashPage(const void* p) {
    // FNV-1a over 64-bit words; fast enough for a one-off scan.
    auto w = static_cast<const uint64_t*>(p);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < kPage / 8; ++i) h = (h ^ w[i]) * 1099511628211ull;
    return h;
}

bool Writable(DWORD protect) {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return (protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

void FreeRegions() {
    for (int i = 0; i < g_numRegions; ++i) free(g_regions[i].hashes);
    free(g_regions);
    g_regions = nullptr;
    g_numRegions = 0;
}

void Snapshot() {
    FreeRegions();
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Snapshot), &self);
    int cap = 1024;
    g_regions = static_cast<Region*>(calloc(cap, sizeof(Region)));
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)); a += mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || !Writable(mbi.Protect)) continue;
        if (reinterpret_cast<HMODULE>(mbi.AllocationBase) == self) continue;
        if (g_numRegions == cap) {
            cap *= 2;
            g_regions = static_cast<Region*>(realloc(g_regions, cap * sizeof(Region)));
        }
        Region& r = g_regions[g_numRegions++];
        r.base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        r.size = mbi.RegionSize;
        r.type = mbi.Type;
        r.allocBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
        size_t pages = r.size / kPage;
        r.hashes = static_cast<uint64_t*>(malloc(pages * sizeof(uint64_t)));
        for (size_t p = 0; p < pages; ++p) r.hashes[p] = HashPage(reinterpret_cast<void*>(r.base + p * kPage));
    }
}

const char* TypeName(DWORD t) {
    return t == MEM_IMAGE ? "image" : t == MEM_MAPPED ? "mapped" : "private";
}

void ModuleName(uintptr_t allocBase, char* out, int n) {
    out[0] = 0;
    if (!GetModuleFileNameA(reinterpret_cast<HMODULE>(allocBase), out, n)) return;
    const char* s = strrchr(out, '\\');
    if (s) memmove(out, s + 1, strlen(s));
}

void CompareAndReport() {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);

    size_t totalBytes = 0, changedPages = 0, changedRegions = 0;
    Log("memscan: regions that changed during one frame (region base, size, type, changed pages):");
    for (int i = 0; i < g_numRegions; ++i) {
        Region& r = g_regions[i];
        totalBytes += r.size;
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(r.base), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            !Writable(mbi.Protect)) {
            continue;  // freed or reprotected in between
        }
        size_t pages = r.size / kPage, changed = 0;
        for (size_t p = 0; p < pages; ++p) {
            if (HashPage(reinterpret_cast<void*>(r.base + p * kPage)) != r.hashes[p]) ++changed;
        }
        if (!changed) continue;
        changedPages += changed;
        ++changedRegions;
        char mod[MAX_PATH];
        ModuleName(r.allocBase, mod, sizeof(mod));
        Log("    %08X  %8u KB  %-7s  %6u / %6u pages  %s", (unsigned)r.base, (unsigned)(r.size / 1024), TypeName(r.type),
            (unsigned)changed, (unsigned)pages, mod);
    }
    QueryPerformanceCounter(&b);
    Log("memscan: %d writable regions, %.1f MB total; %u regions / %u pages (%.1f MB) changed in one frame "
        "(compare took %.0f ms)",
        g_numRegions, totalBytes / 1048576.0, (unsigned)changedRegions, (unsigned)changedPages,
        changedPages * kPage / 1048576.0, 1000.0 * (b.QuadPart - a.QuadPart) / f.QuadPart);
    FreeRegions();
}

}  // namespace

void MemScanRequest() {
    if (g_state == 0) g_state = 1;
}

void MemScanOnFrame() {
    if (g_state == 1) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        Snapshot();
        QueryPerformanceCounter(&b);
        Log("memscan: snapshot of %d regions took %.0f ms; diffing after the next frame", g_numRegions,
            1000.0 * (b.QuadPart - a.QuadPart) / f.QuadPart);
        g_state = 2;
    } else if (g_state == 2) {
        CompareAndReport();
        g_state = 0;
    }
}

}  // namespace mod
