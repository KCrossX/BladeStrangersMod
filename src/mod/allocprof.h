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
void AllocProfRequest();
void AllocProfOnFrame();  // render thread, once per presented frame
// Called by battle.cpp around each battle step.
void AllocProfPreStep();
void AllocProfPostStep();
}  // namespace mod
