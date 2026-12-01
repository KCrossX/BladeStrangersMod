#pragma once

namespace mod {
// Typed hooks on the battle game mode (LGameMode_battle).
void BattleInstall();
// Per-frame bookkeeping from the render thread (after present).
void BattleOnFrame(unsigned frame);
// Request a stack scan on the next battle update.
void BattleRequestStackScan();
// Step-control test hooks: skip the battle update, advance one frame while
// paused, or run the update twice per frame.
void BattleTogglePause();
void BattleStep();
void BattleToggleDouble();

// The running LGameMode_battle object, or nullptr when not in a battle.
void* BattleCurrent();
unsigned BattleSerial();  // increments at every new fight (addresses can repeat)
// One battle step without any hook logic (rollback resimulation).
int BattleRawStep(void* self);
// Runs the input latch once more for every RInput updated this frame.
void BattleAdvanceInputs();
// RInput objects the game updated this presented frame.
int BattleFrameInputs(void** out, int max);
// Netplay latch: runs RInput::update once on `extra` and on every RInput
// updated this frame (each object once).
void BattleLatchInputs(void* const* extra, int numExtra);
// True while the render thread is inside the battle update (one sim step).
bool BattleInStep();
bool BattleInLatch();  // inside the input latch (live or replayed)
// Number of battle steps run in the current battle (sim frame index).
unsigned BattleFrameCount();
void BattleSetFrameCount(unsigned n);
}  // namespace mod
