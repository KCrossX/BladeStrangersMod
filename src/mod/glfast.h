#pragma once

namespace mod {
// [render] cache_constants / skip_gl_errors: answers the game's per-frame GL
// state queries without a driver round trip (see glfast.cpp).
void GlFastInstall(const wchar_t* ini);
// [render] cache_locations: per frame on the render thread (swaps the game's GL
// extension pointers once they are filled), and the per-fight count.
void GlFastOnFrame();
void GlFastReport(unsigned frames);
// [render] partial_uploads: per-fight count, and a reset when GL textures may have
// been rewritten behind the game's back (savestate loads).
void GlFastUploadReport(unsigned frames);
void GlFastForgetTextures();
}  // namespace mod
