#pragma once
#include <windows.h>

namespace mod {
// Audio quarantine for savestates.
//
// Each playing sound is an audio channel (32 slots at [audioMgr+0x88]) with a
// per-playback XAudio2Implementer (IXAudio2VoiceCallback, in Main) at
// [ch+0x28] that owns an IXAudio2SourceVoice at [impl+0x10]. XAudio2's own
// thread calls back into that object, so nothing may be playing when Main is
// snapshotted or restored. The game's channel stop (0x2FE590) stops and
// destroys the voice (DestroyVoice waits for in-flight callbacks) and frees
// the callback object.

// Stops every playing sound via the game's own channel stop. Returns how many.
int AudioStopAll();
// The audio manager's lock (inside the manager object), or nullptr.
CRITICAL_SECTION* AudioLock();
}  // namespace mod
