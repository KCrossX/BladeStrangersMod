#pragma once

namespace mod {
// OpenGL state snapshot for savestates.
//
// The game caches GL state on the CPU (bound textures, blend mode, ...) and
// skips redundant GL calls. A load restores that cache to its save-time
// values, but the real GL state stays wherever it was (and the texture restore
// rebinds textures) - so the game skipped binds and drew HUD elements with
// the wrong texture (seen: whole UI atlas pages drawn over the HUD).
// Save and load run at the same point of a frame, so the real GL state at
// save time matches the cache saved with it: capture it on save, put it back
// on load (after the texture restore). Render thread, context current.
// slot = ring position (F1/F2 use 0; rollback uses save index % 16).
void GlStateCapture(int slot = 0);
void GlStateRestore(int slot = 0);
}  // namespace mod
