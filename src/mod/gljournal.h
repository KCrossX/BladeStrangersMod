#pragma once

namespace mod {
// GL object journal for savestates.
//
// Restoring memory brings back render objects that hold OpenGL object names
// (buffers, textures, ...) the game deleted after the save - they then draw
// nothing (seen: a projectile restored after it had died was invisible but
// still hit). While a savestate exists:
//  - glDelete* calls are deferred (names stay valid for restored objects);
//  - on save, deferred deletes are really executed (the new snapshot no
//    longer references them) and the created-since-save list is cleared;
//  - on load, deferred names are live again (dropped from the list), and names
//    created after the save are really deleted (nothing restored uses them).
// All GL calls happen on the render thread.
void GlJournalInstall();   // IAT hooks for GL 1.1 entry points
void GlJournalOnFrame();   // once, with the GL context current: patch GLEW pointers
// ring = how many saves stay reachable (1 for F1/F2, 8 for rollback).
void GlJournalOnSave(int ring = 1, bool quiet = false);
// back = how many saves back the load goes (0 = latest).
void GlJournalOnLoad(int back = 0, bool quiet = false);
// The savestate is gone (battle ended): execute deferred deletes, stop journaling.
void GlJournalDeactivate();
bool GlJournalActive();
bool GlJournalTextureCreatedSinceSave(unsigned tex);
bool GlJournalBufferCreatedSinceSave(unsigned buf);
}  // namespace mod
