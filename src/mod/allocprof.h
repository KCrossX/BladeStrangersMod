#pragma once
#include <stdint.h>

namespace mod {
// Allocation profiler for the Main heap (RE aid for the sim-heap design).
// Tracks every live Main block with its caller, thread phase and game mode.
// AllocProfRequest() (F5) arms a 60-frame window that also records which
// Main bytes and which .data words the battle step writes, then reports which
// allocations those writes landed in.
void AllocProfInstall();
// Called on the allocator's retry Sleep: logs (once) the request that failed.
void AllocProfNoteRetry();
// Size of the newest music track of 8 MB or more: at a fight end, identifies its stage.
unsigned AllocProfLastBgmKb();
// Main-heap allocations made with the audio lock held go to the game's CRT
// heap instead (outside every snapshot). Report logs counts and callers.
void AllocProfSetAudioPrivate(bool on);
void AllocProfAudioReport();
bool AllocProfInMain(const void* p);  // inside the Main heap's arena
// Highest end address ever handed out by this RFixedSizeHeap (0 if unknown).
uintptr_t HeapHighWater(void* heap);
// Logs how full each of the four game heaps is (in use, free inside, top).
void AllocProfHeapReport(const char* when);
// Big Device Heap blocks still allocated, by call chain (fight-end leak check).
void AllocProfLeakReport();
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
