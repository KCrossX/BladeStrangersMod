#pragma once
#include <windows.h>

namespace mod {
// On-screen overlay, drawn with plain OpenGL right before the game presents
// a frame (all GL state the game set is saved and restored around it).
//  - outside fights: "Blade Strangers Rollback vX.Y.Z" in a corner
//  - unsupported game build: a red warning (the mod stays inactive)
//  - stats panel (toggle: Insert): ping and rollback line graphs over the
//    last 4 seconds, each with current / average / peak
void OverlayInstall(const wchar_t* iniPath);
void OverlaySetUnsupported(unsigned long peTimestamp);
void OverlayToggleStats();
void OverlayDraw(HDC dc);       // render thread, before SwapBuffers
// Data for the graphs, one sample per presented frame (rollback) or per
// measurement (ping, in ms; none until netplay exists).
void OverlayPushRollback(int frames);
void OverlayPushFps(float fps);  // one sample per presented frame (1000 / frame interval)
void OverlayPushPing(float ms);
}  // namespace mod
