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
}  // namespace mod
