#include "audio.h"

#include "hooks.h"
#include "rva.h"

namespace mod {
namespace {
// thiscall(channel, unused) - callers push a dummy argument; ret 4.
using ChannelStopFn = void(__fastcall*)(void* ch, int edx, int unused);

BYTE* Manager() { return *static_cast<BYTE**>(GameRva(rva::kAudioManagerGlobal)); }
}  // namespace

CRITICAL_SECTION* AudioLock() {
    BYTE* mgr = Manager();
    return mgr ? reinterpret_cast<CRITICAL_SECTION*>(mgr + 0x108) : nullptr;
}

int AudioStopAll() {
    BYTE* mgr = Manager();
    if (!mgr) return 0;
    auto stop = reinterpret_cast<ChannelStopFn>(GameRva(rva::kAudioChannelStop));
    int stopped = 0;
    for (int i = 0; i < 32; ++i) {
        BYTE* ch = *reinterpret_cast<BYTE**>(mgr + 0x88 + 4 * i);
        if (!ch || !*reinterpret_cast<void**>(ch + 0x28)) continue;
        stop(ch, 0, 0);
        ++stopped;
    }
    return stopped;
}

}  // namespace mod
