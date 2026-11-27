#pragma once

namespace mod {
// Mod version shown on screen and (later) compared in the netplay handshake.
constexpr const char* kModVersion = "0.1.0";
constexpr const char* kModName = "Blade Strangers Rollback";
// The one game.exe build every address in rva.h belongs to.
constexpr unsigned long kSupportedPeTimestamp = 1617093048;
}  // namespace mod
