#pragma once
#include <windows.h>

namespace mod {
// On-screen overlay, drawn with plain OpenGL right before the game presents
// a frame (all GL state the game set is saved and restored around it).
//  - outside fights: "Blade Strangers Rollback vX.Y.Z" in a corner
//  - unsupported game build: a red warning (the mod stays inactive)
//  - stats panel (toggle: Insert): ping, rollback and frame time graphs over the
//    last 4 seconds, each with current / average / peak
void OverlayInstall(const wchar_t* iniPath);
void OverlaySetUnsupported(unsigned long peTimestamp);
void OverlayToggleStats();
void OverlayDraw(HDC dc);       // render thread, before SwapBuffers
// Data for the graphs, one sample per presented frame (rollback) or per
// measurement (ping, in ms; none until netplay exists).
void OverlayPushRollback(int frames);
void OverlayPushFrame(float ms, float workMs);  // per shown frame: time since the last one, busy part of it
void OverlayPushPing(float ms);
}  // namespace mod
