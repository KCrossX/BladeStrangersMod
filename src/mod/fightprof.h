#pragma once

namespace mod {
// [debug] profile_fight=1: a helper thread samples the game's render/update
// thread during every fight (not while it waits for the next frame) and logs,
// at the fight end, where the time went - for all frames and for slow frames
// (over 20 ms) separately: game code locations, the game functions on the
// stack (inclusive), and the modules (GL driver, system) outside game.exe.
void FightProfInit(bool on);
void FightProfSetWaiting(bool waiting);  // around the frame pacing wait
// Once per presented frame, on the render thread.
void FightProfFrameEnd(double intervalMs, bool inBattle, unsigned stageKb);
// GL call probe: counts state queries and texture uploads during fights.
void FightProfGlInstall();
void FightProfGlSetCounting(bool on);
void FightProfGlReport(unsigned frames);
}  // namespace mod
