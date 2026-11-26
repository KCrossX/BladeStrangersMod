// The six winmm functions game.exe imports. Each one triggers mod init on
// first use and then calls the real winmm.dll.
#include <windows.h>
#include <mmsystem.h>

#include "../proxy/proxy.h"
#include "../proxy/winmm_indices.h"
#include "mod.h"
#include "clockprobe.h"
#include <intrin.h>

using proxy::Real;

extern "C" {

MMRESULT WINAPI Wrap_timeBeginPeriod(UINT period) {
    mod::EnsureInit();
    return Real<decltype(&timeBeginPeriod)>(proxy::idx_timeBeginPeriod)(period);
}

MMRESULT WINAPI Wrap_timeEndPeriod(UINT period) {
    mod::EnsureInit();
    return Real<decltype(&timeEndPeriod)>(proxy::idx_timeEndPeriod)(period);
}

DWORD WINAPI Wrap_timeGetTime() {
    mod::EnsureInit();
    mod::ClockProbeNoteTimeGetTime(_ReturnAddress());
    return Real<decltype(&timeGetTime)>(proxy::idx_timeGetTime)();
}

UINT WINAPI Wrap_joyGetNumDevs() {
    mod::EnsureInit();
    return Real<decltype(&joyGetNumDevs)>(proxy::idx_joyGetNumDevs)();
}

MMRESULT WINAPI Wrap_joyGetDevCapsW(UINT_PTR id, LPJOYCAPSW caps, UINT size) {
    mod::EnsureInit();
    return Real<decltype(&joyGetDevCapsW)>(proxy::idx_joyGetDevCapsW)(id, caps, size);
}

MMRESULT WINAPI Wrap_joyGetPosEx(UINT id, LPJOYINFOEX info) {
    mod::EnsureInit();
    return Real<decltype(&joyGetPosEx)>(proxy::idx_joyGetPosEx)(id, info);
}

}  // extern "C"
