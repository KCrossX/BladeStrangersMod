#pragma once

namespace mod {
// Runs mod initialization exactly once. Safe to call from any thread.
// Called from the wrapped winmm exports, i.e. only after SteamStub has
// decrypted game.exe and handed control to the game's own code.
void EnsureInit();
}  // namespace mod
