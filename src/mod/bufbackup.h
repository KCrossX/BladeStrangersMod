#pragma once

namespace mod {
// GL buffer content backup for savestates.
//
// The HUD keeps its geometry in GL buffers and only rebuilds it when a value
// changes. After a load the restored HUD believed its buffers held save-time
// geometry while they held post-save geometry (seen: HP bar stayed reduced
// after loading a full-HP state until the next hit; HUD garbled for ~10
// frames). While a savestate exists, the first glBufferData /
// glBufferSubData / glMapBuffer(Range) on an existing buffer reads its
// contents back; a load re-uploads them. Entry points are GLEW pointers in
// game.exe .data, patched by value (like the GL journal).
void BufBackupOnFrame();  // once with the GL context current: patch pointers
void BufBackupOnSave();   // drop backups
void BufBackupOnLoad();   // re-upload backups, then drop them
void BufBackupEnable(bool on);  // off: no backups taken (rollback stress test)
}  // namespace mod
