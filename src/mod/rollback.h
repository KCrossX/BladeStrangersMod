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
// Hooks for the desync diagnostics (LEffect lifetime); reads [rollback]
// render_rng (1 = drawing-side random numbers use a private copy in every fight).
void RollbackInstall(const wchar_t* iniPath);
void RollbackToggle();
// Which part of the frame update is running: 1 GameApp::v7 (mode update,
// contains the battle step), 2 GameApp::v8 (object update), 0 elsewhere.
int RollbackFramePhase();
int RollbackTakeFramesThisFrame();
void RollbackLogResimProfile();
// Logs the recorded random draws of frames first..last (still in the history ring).
void RollbackDumpFrames(unsigned first, unsigned last);
void RollbackDumpEvents();
// Writes the two characters' fingerprinted memory of `frame` to desync_chars_f<frame>.bin.
bool RollbackWriteCharDump(unsigned frame);  // the last netplay driver events (rollbacks, freezes, saves)  // logs (and resets) the per-part cost of re-simulated frames  // frames re-simulated since the last call (overlay graph)
bool RollbackInResim();  // inside a re-simulated frame (F12 test)
unsigned RollbackCurrentFrame();  // F12 test frame being simulated
void NoteBattleUpdateStart(void* battle);  // fight-start alignment log (first 30 updates)
bool RollbackActive();
// A Device Heap block is being freed (allocprof): a sprite buffer left out of
// the snapshot goes back to normal tracking first.
void RollbackNoteDeviceFree(void* p);
bool RollbackCharClasses(uint32_t out[2]);  // fighters' vtable RVAs (P1, P2) once found in a netplay fight
int RollbackFrame(void* battle);  // replaces the battle step while active
void RollbackOnFrame();           // render thread, once per frame (stats)

// Hooks used by determinism.cpp (input queue pop, RNG calls).
// Returns true if it handled the pop (result in *ret).
bool RollbackPop(void* queue, void* out, bool (*realPop)(void* queue, void* out), bool* ret);
void RollbackNoteRng(int slot, unsigned ret, unsigned state, unsigned callerEsi, uintptr_t obj);
// RNG call outside the battle step: returns a private copy of the RNG object
// to use instead (render-side randomness), or 0 to use the real one.
uintptr_t RollbackRngRedirect(uintptr_t obj, uintptr_t callerEsi, uint32_t retRva);
// Clock read inside the battle step during the F12 test (clockprobe.cpp):
// api 0 = game timer, 1 = QPC, 2 = timeGetTime, 3 = GetTickCount.
void RollbackNoteClock(int api, unsigned caller);
}  // namespace mod
