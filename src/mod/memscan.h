#pragma once

namespace mod {
// One-frame memory diff for savestate sizing. MemScanRequest() arms it; the
// next two MemScanOnFrame() calls hash every writable committed page of the
// process (excluding our own module and stacks are included as-is) and the
// second one logs which regions changed in that single frame.
void MemScanRequest();
void MemScanOnFrame();
}  // namespace mod
