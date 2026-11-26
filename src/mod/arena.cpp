#include "arena.h"

#include <windows.h>

#include "hooks.h"
#include "log.h"
#include "rva.h"

namespace mod {
namespace {

using ArenaAllocFn = void*(__fastcall*)(size_t size, int edx);
ArenaAllocFn g_arenaAlloc = nullptr;

constexpr size_t kMinArena = 16u << 20;  // only the big heap arenas
constexpr uintptr_t kOursMarker = 0xA1EA0000;  // stored at [result-4] (never a GlobalAlloc pointer)

Arena g_arenas[8];
int g_numArenas = 0;

void* __fastcall Hook_ArenaAlloc(size_t size, int edx) {
    if (size < kMinArena || g_numArenas == 8) {
        void* p = g_arenaAlloc(size, edx);
        Log("arena: %u KB via the game's allocator -> %p", (unsigned)(size >> 10), p);
        return p;
    }
    size_t total = size + 0x1000;
    void* mem = VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!mem) {
        Log("arena: write-watch allocation of %u MB failed (error %lu), falling back", (unsigned)(size >> 20),
            GetLastError());
        return g_arenaAlloc(size, edx);
    }
    // Same contract as the original: 128-byte aligned, [result-4] = "raw".
    auto result = static_cast<unsigned char*>(mem) + 0x80;
    *reinterpret_cast<uintptr_t*>(result - 4) = kOursMarker;
    g_arenas[g_numArenas++] = {result, size, mem, total};
    Log("arena: %u MB with write-watch at %p", (unsigned)(size >> 20), result);
    return result;
}

}  // namespace

void ArenaInstall() { HookGame(rva::kArenaAlloc, &Hook_ArenaAlloc, &g_arenaAlloc, "arena allocator (write-watch)"); }

int ArenaList(Arena* out, int max) {
    int n = g_numArenas < max ? g_numArenas : max;
    for (int i = 0; i < n; ++i) out[i] = g_arenas[i];
    return n;
}

}  // namespace mod
