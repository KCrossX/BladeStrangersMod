#pragma once

namespace mod {
// Savestate v1 (training-mode quality): snapshot of the game's "Main" heap
// arena (RFixedSizeHeap id 0, 96 MB) plus game.exe's .data/.bss section.
// Must be called between frames on the render thread (from SwapBuffers).
// Reads [savestate] heaps=<ids> from bsmod.ini (default "0" = Main only).
void SaveStateConfigure(const wchar_t* iniPath);
// Both return false when refused (not in battle, mid-transition, task busy...).
bool SaveStateSave();
bool SaveStateLoad();

// Ring saves for rollback (Phase 5): lightweight - no texture/buffer backups,
// no stability gate, quiet. ring = reachable saves; load goes `back` saves back.
struct RingTimes {
    double prepMs, audioMs, gateMs, copyMs, glMs;
    unsigned pages;
    int sounds;
    bool baseline;
};
bool SaveStateRingSave(int ring, RingTimes* times);
bool SaveStateRingLoad(int back, RingTimes* times);
// How long ring saves/loads wait for running engine tasks (default 50 ms).
void SaveStateSetGateTimeout(unsigned ms);
// Locks held by other threads (now, or in the loaded save) kept live by the last load.
int SaveStateTrackedLocksKept();
// Logs (and resets) the average per-phase cost of ring saves since the last call.
void SaveStateLogCopyBreakdown();

// Memory the determinism test hashes, valid after a successful save:
// 0 = game.exe .data, 1 = startup stack frame, 2 = Main arena.
bool SaveStateRegion(int which, unsigned char** base, unsigned* size);
// Render thread, once per frame: drops the savestate when its battle ends.
void SaveStateOnFrame();
// Logs all RFixedSizeHeap instances found on the main thread's stack.
void SaveStateLogHeaps();
// [savestate] heap_check=1: walks the four heaps; logs and returns false on the first broken one.
bool SaveStateCheckHeaps(const char* when, unsigned frame);
// Logs how full each heap is (watchdog).
void SaveStateLogHeapUse();
// Bytes left at the top of heap id (0 Main, 1 Device Heap, ...), SIZE_MAX if unknown.
size_t SaveStateHeapTopFree(int id);
}  // namespace mod
