#pragma once
#include <stddef.h>

namespace mod {
// Owns the game's big heap arenas so they support write-watch.
//
// The game allocates each RFixedSizeHeap arena with 0x2ED8B0 (__fastcall size):
// GlobalAlloc(GMEM_FIXED, size + 0x84), rounded up to 128 bytes, with the raw
// pointer stored at [result - 4]. For arena-sized requests we allocate with
// VirtualAlloc(MEM_WRITE_WATCH) instead, so GetWriteWatch can report exactly
// which pages changed - the basis of fast incremental savestates.
void ArenaInstall();

struct Arena {
    unsigned char* base;  // what the game got
    size_t size;          // requested size
    void* alloc;          // VirtualAlloc base
    size_t allocSize;
};
// Arenas created through write-watch memory (0 if the hook came too late).
int ArenaList(Arena* out, int max);
}  // namespace mod
