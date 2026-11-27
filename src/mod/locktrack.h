#pragma once

#include <windows.h>

namespace mod {
// Tracks which CRITICAL_SECTIONs the game's other threads hold right now
// (IAT hooks on game.exe's Enter/TryEnter/LeaveCriticalSection).
//
// A savestate load rewrites game memory; a lock a worker thread holds at that
// moment must keep its live state, or the worker's LeaveCriticalSection hits a
// lock the restore marked free (0xC0000264 in RtlpNotOwnerCriticalSection,
// seen at a round end under netplay rollbacks). The lock scan in savestate.cpp
// only covers .data, the startup frame and Main, once per fight; this covers
// every lock, wherever and whenever it was created.
void LockTrackInstall();
// Locks held by threads other than the caller. Call with those threads
// suspended (savestate loads) for a consistent answer. Returns the count.
int LockTrackHeldByOthers(CRITICAL_SECTION** out, int max);
}  // namespace mod
