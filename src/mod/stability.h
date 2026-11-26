#pragma once

namespace mod {
// "Is the game in a steady state?" gate for savestates.
//
// A save taken in the middle of a transition (e.g. training mode's restart,
// which tears down and rebuilds objects and GL resources) captured a
// half-finished state; loading it crashed (render thread read 0xCCCCCCCC at
// 0x30C64D). The game is considered unstable for 30 frames after any frame
// with:
//  - a heap allocation from a thread other than the render thread (async
//    loading; 0 during normal fighting),
//  - more than 250 GL objects created or deleted,
//  - more than 1500 Main/other heap allocations.
void StabilityNoteAlloc();     // any RFixedSizeHeap alloc, any thread
void StabilityNoteGlObjects(int n);
void StabilityOnFrame();       // render thread, once per frame
// Returns nullptr when steady, else a short reason for the log.
const char* StabilityUnsteadyReason();
}  // namespace mod
