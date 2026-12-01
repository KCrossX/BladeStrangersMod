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

// Probe: counts sound starts (play on channel, 0x2F5D50) and channel stops
// by caller, channel and frame phase; report logs and resets the counts.
void AudioProbeInstall();

// Live audio across loads: Capture copies the audio manager, its channel
// objects and the reference counts of every sound data object played so far;
// Restore writes them back after memory is restored. Both run inside the
// load's copy (other threads suspended, no allocation). Restore returns the
// number of ranges.
void AudioKeepCapture();
int AudioKeepRestore();
// Called by every save (sounds started from now on belong after it).
void AudioOnSave();
// Inside a save's copy (audio lock held): which channels and voice objects
// hold which sound data, for AudioOnSave.
void AudioHoldersAtCopy();
// Inside a load's copy, before the restore (other threads suspended): the
// references held at the target save and dropped since, given back by
// AudioAfterLoad.
void AudioHoldersAtLoad();
// Before loading the save `back` saves ago (0 = latest): stops the sounds that
// started after that save; earlier ones (music, long sounds) keep playing.
// Returns how many were stopped.
int AudioStopNewerThan(int back);
// After a load's memory copy (threads running again): replays the sound-data
// releases of sounds that ended between the loaded save and the load.
int AudioAfterLoad();

// Rollback (F12): a ring load keeps every sound; sounds newer than the target
// save become pending (their data's reference is given back after the
// restore). Re-simulated plays that match the live frame's start are skipped;
// AudioRollbackDone stops pending sounds the corrected run never started.
int AudioRollbackLoad(int back);
int AudioRollbackDone();
void AudioProbeReport(const char* what);
}  // namespace mod
