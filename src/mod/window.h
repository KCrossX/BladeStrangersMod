#pragma once

#include <windows.h>

namespace mod {
// Remembers the game window's position and size between runs ([window] in
// bsmod.ini, written back whenever the window is moved or resized). Each game
// copy has its own bsmod.ini, so the two-copy test keeps both windows apart.
void WindowInstall(const wchar_t* iniPath);
void WindowOnFrame(HDC dc);  // render thread, every present
}  // namespace mod
