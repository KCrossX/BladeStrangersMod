#pragma once

namespace mod {
// Opens bsmod.log next to game.exe; optionally allocates a console window.
void LogInit(bool console);
void Log(const char* fmt, ...);
}  // namespace mod
