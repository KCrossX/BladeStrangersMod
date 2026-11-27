#pragma once

namespace mod {
// Phase 4 determinism test (F11, in battle).
//
//   Run A (record): save, then for N battle frames record every input-queue
//                   pop (0x2CA770) and hash .data, the startup frame and the
//                   Main arena in 4 KB pages right after each battle step.
//   Run B (replay): load, feed the recorded input pops back, hash the same.
//   Run C (replay): load again, replay again, hash.
//   Report:         per frame, pages where A != B and where B != C, then the
//                   first differing pages mapped to their allocation.
//
// A != B with B == C: a difference that appears after every load (state not
//   restored, or a first-run side effect). B != C: nondeterminism or noise.
void DeterminismInstall(const wchar_t* iniPath);  // input-queue hook
void DeterminismRequest();                        // F11
void DeterminismOnFrame();                        // render thread, between frames
void DeterminismBeforeStep();                     // battle.cpp, before each battle step
void DeterminismAfterStep();                      // battle.cpp, after each battle step
bool DeterminismActive();
// Input queues seen so far (lock + indices + 5-slot ring, 0x12C bytes each).
// They pair with a kernel semaphore, so savestates keep their bytes live.
int DeterminismInputQueues(void** out, int max);
// Pops the game's input queue directly (no rollback/netplay interception).
bool DeterminismRealPop(void* queue, void* out);
constexpr unsigned kInputQueueBytes = 0x12C;
}  // namespace mod
