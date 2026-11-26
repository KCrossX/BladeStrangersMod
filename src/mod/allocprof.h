#pragma once
#include <stdint.h>

namespace mod {
// Allocation profiler for the Main heap (RE aid for the sim-heap design).
// Tracks every live Main block with its caller, thread phase and game mode.
// AllocProfRequest() (F5) arms a 60-frame window that also records which
// Main bytes and which .data words the battle step writes, then reports which
// allocations those writes landed in.
void AllocProfInstall();
// Highest end address ever handed out by this RFixedSizeHeap (0 if unknown).
uintptr_t HeapHighWater(void* heap);
// Describes the tracked Main block containing addr (caller, mode, phase).
bool AllocProfDescribe(uintptr_t addr, char* out, int n);

struct AllocInfo {
    uintptr_t ptr;
    unsigned size, caller, modeVt;
    int phase;  // 0 sim-step, 1 render-other, 2 other-thread
    bool audio;
};
// Finds the tracked Main block containing addr (slow linear scan; reports only).
bool AllocProfFind(uintptr_t addr, AllocInfo* out);
const char* AllocProfPhaseName(int phase);
void AllocProfRequest();
void AllocProfOnFrame();  // render thread, once per presented frame
// Called by battle.cpp around each battle step.
void AllocProfPreStep();
void AllocProfPostStep();
}  // namespace mod
