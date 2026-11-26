#pragma once

namespace mod {
// Input-to-screen latency measurement and an optional low-latency mode.
//
// Measures per frame, logged every 300 frames:
//  - input read -> SwapBuffers call (CPU time from the input latch to present)
//  - frame interval and missed frames (interval > 1.5x the median)
//  - input read -> GPU finished the frame (GL fence, non-blocking), and how
//    many frames the driver had queued ("frames in flight")
// Low-latency mode calls glFinish() right after SwapBuffers so the driver
// cannot queue frames ahead (bsmod.ini [latency] finish=1, toggle with F9).
void LatencyConfigure(const wchar_t* iniPath);
void LatencyOnInputLatch();  // render thread, from RInput::update
void LatencyBeforeSwap();    // render thread, GL context current
void LatencyAfterSwap();
void LatencyToggleFinish();
}  // namespace mod
