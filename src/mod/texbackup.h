#pragma once

namespace mod {
// Texture content backup for savestates.
//
// The game updates some textures in place (font/glyph caches, UI) with
// glTexSubImage2D / glTexImage2D. Restoring memory restores the cache
// bookkeeping but not the GPU pixels, so restored text sampled the wrong
// glyphs (seen: garbled "Combo Damage" / input-display icons after F2).
// While a savestate exists, the first update of an existing texture reads its
// level 0 back; a load re-uploads every backed-up texture.
void TexBackupInstall();  // IAT hooks on glTexImage2D / glTexSubImage2D
void TexBackupOnSave();   // drop backups (the new save is the new baseline)
void TexBackupOnLoad();   // re-upload backups, then drop them
void TexBackupEnable(bool on);  // off: no backups taken (rollback stress test)
}  // namespace mod
