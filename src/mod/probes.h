#pragma once
#include <stdint.h>

// Lightweight call probes on game.exe functions, for reverse engineering.
// A probe counts calls and records the calling thread, `this` (ecx) and the
// return address, without touching arguments - safe for any calling convention.
//
// Configured in bsmod.ini:
//   [probes]
//   swap=0x123456            ; single function RVA
//   battle=vt:0x5441C4:10    ; first 10 slots of the vtable at that RVA
namespace mod {

void ProbesInstallFromIni(const wchar_t* iniPath);

// Called once per frame; logs a per-probe summary every `periodFrames` frames.
void ProbesOnFrame(unsigned frame, unsigned periodFrames);

// `this` (ecx) recorded on the most recent call of the named probe, or nullptr.
void* ProbeLastThis(const char* name);

// Logs candidate return addresses in game.exe found on the current stack.
void LogStackScan(const char* label);

}  // namespace mod
