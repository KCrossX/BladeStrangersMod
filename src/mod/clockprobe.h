#pragma once

namespace mod {
// Records clock reads made *inside the battle step* (game timer 0x2C9EE0,
// QueryPerformanceCounter, timeGetTime, GetTickCount), grouped by caller.
// Any of these means game logic can depend on real elapsed time, which breaks
// determinism and rollback re-simulation (which runs faster than real time).
void ClockProbeInstall();
void ClockProbeReset();
void ClockProbeReport();
// Called by the timeGetTime wrapper in winmm_wraps.cpp.
void ClockProbeNoteTimeGetTime(void* caller);
}  // namespace mod
