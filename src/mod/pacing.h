#pragma once

namespace mod {
// Frame pacing control.
//
// The game paces itself in frameCallback (0x2B38F0): pacer object at global
// 0x5F36AC, mode [pacer+0x20] (2 = timer: Sleep((int)(16.67 ms - elapsed)),
// 1 = no sleep, rely on V-sync), target fps [pacer+0x60]. Integer Sleep()
// makes frame times jitter (median 16.5-17.4 ms, spikes to 21-34 ms).
//
// Modes (bsmod.ini [pacing] mode=, F10 cycles):
//   0 game     - unchanged
//   1 precise  - the game's timer pacing, but the Sleep at 0x2B3994 is replaced
//                by an exact wait on a fixed 16.667 ms schedule
//   2 vsync    - pacer mode 1 + wglSwapIntervalEXT(1); only allowed on a ~60 Hz
//                display (game logic runs once per frame)
void PacingInstall(const wchar_t* iniPath);
void PacingOnFrame();  // render thread, GL context current
void PacingCycle();
// Plays `count` beeps without blocking the caller (mode feedback).
void BeepAsync(unsigned freq, unsigned ms, int count);
}  // namespace mod
