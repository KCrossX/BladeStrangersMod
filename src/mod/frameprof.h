#pragma once

#include <windows.h>

namespace mod {
// Per-frame time breakdown for slow-frame reports (main.cpp logs it).
enum FrameProfSlot {
    kProfModeUpdate,  // GameApp::v7 hook (netplay: rollbacks, saves, the frame's own step)
    kProfObjUpdate,   // GameApp::v8
    kProfOnFrame,     // the mod's per-frame work in SwapBuffers
    kProfPacing,      // frame pacing wait
    kProfSwap,        // the real SwapBuffers
    kProfSlots
};
extern double g_frameProf[kProfSlots];
extern LARGE_INTEGER g_frameProfFreq;

inline LONGLONG FrameProfNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
inline void FrameProfAdd(int slot, LONGLONG start) {
    g_frameProf[slot] += 1000.0 * double(FrameProfNow() - start) / double(g_frameProfFreq.QuadPart);
}
}  // namespace mod
