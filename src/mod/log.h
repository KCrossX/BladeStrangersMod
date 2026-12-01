#pragma once

namespace mod {
// Opens bsmod.log next to game.exe; optionally allocates a console window.
void LogInit(bool console);
void Log(const char* fmt, ...);
// [debug] diagnostics (default 0): investigation-only probes, dumps and reports
// (character fingerprints and dumps, allocation and HUD probes, leak report,
// first-frames logs). Set once at startup.
bool DiagOn();
void SetDiag(bool on);
}  // namespace mod
