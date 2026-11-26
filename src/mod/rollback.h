#pragma once

#include <stdint.h>

namespace mod {
// Phase 5 rollback stress test (F12 toggles).
//
// Every battle frame: save into a ring of 8 (state before the step, after the
// input latch), then step. Every 60 frames: load 7 saves back and re-simulate
// those frames immediately - each with its recorded input-queue pops - saving
// again along the way, then continue with the current frame. Each frame's RNG
// calls are fingerprinted when it first runs and checked when re-simulated.
// Runs silent (sounds are stopped at every save) and without texture/buffer
// backups, to show what still breaks visually under rollback.
void RollbackToggle();
bool RollbackActive();
int RollbackFrame(void* battle);  // replaces the battle step while active
void RollbackOnFrame();           // render thread, once per frame (stats)

// Hooks used by determinism.cpp (input queue pop, RNG calls).
// Returns true if it handled the pop (result in *ret).
bool RollbackPop(void* queue, void* out, bool (*realPop)(void* queue, void* out), bool* ret);
void RollbackNoteRng(int slot, unsigned ret, unsigned state, unsigned callerEsi);
// RNG call outside the battle step: returns a private copy of the RNG object
// to use instead (render-side randomness), or 0 to use the real one.
uintptr_t RollbackRngRedirect(uintptr_t obj);
}  // namespace mod
