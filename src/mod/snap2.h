#pragma once
#include <stddef.h>

namespace mod {
// Incremental snapshots (Phase 5).
//
// Tracked memory: the four heap arenas (allocated with MEM_WRITE_WATCH by
// arena.cpp), game.exe .data and the startup stack frame.
//
//   shadow  = tracked memory as of the latest save (sparse for the arenas:
//             only pages ever written; others are known to be zero)
//   log[i]  = "before" images of the pages that changed between save i-1 and
//             save i, so older saves are reached by undoing logs in reverse
//
// Save cost and load cost are proportional to the pages that changed, not to
// the ~780 MB the game uses. Callers must make the memory quiescent (other
// threads suspended, locks held) around Snap2Save / Snap2Load.
bool Snap2Available();      // arenas were created with write-watch
bool Snap2Baseline(unsigned char* data, size_t dataSize, unsigned char* frame, size_t frameSize);
bool Snap2HasBaseline();
void Snap2Drop();           // forget everything (battle ended)

// Records the changes since the previous save as a new log entry. ring = how
// many saves to keep reachable (1 for F1/F2, ~8 for rollback).
void Snap2Save(int ring);
// Returns memory to the state of the save `back` saves ago (0 = latest).
bool Snap2Load(int back);
// Diagnosis: what the last load did to the page holding addr.
void Snap2DescribeAddr(const void* addr, char* out, int cap);
// Diagnosis: shadow check every 60 saves; messages logged by Snap2FlushDiag (after a save).
void Snap2SetVerify(bool on);
void Snap2FlushDiag();
int Snap2Saves();           // saves currently reachable
// Leave the whole pages inside [p, p+bytes) out of saves and loads (skip=true),
// or track them again (false). For memory whose content does not matter after
// a load (sprite page buffers). Returns the pages changed. Clear: all back.
int Snap2SkipRange(const void* p, size_t bytes, bool skip);
void Snap2SkipClear();

struct Snap2Stats {
    unsigned dirtyPages;     // pages handled by the last operation
    unsigned bytes;          // bytes copied
    double ms;               // time taken
    unsigned shadowMB;       // shadow memory in use
};
Snap2Stats Snap2LastStats();
// Logs average per-region save cost (write-watch query vs copy) since the last
// call, then resets the sums. Must not run while other threads are suspended.
void Snap2ProfileLog();
// Starts the helper threads that query the arenas in parallel (call at
// startup, never while other threads are suspended). parallel=false keeps
// queries on the calling thread.
void Snap2Init(bool parallel);
// Helper threads must never be suspended by a savestate (it waits on them).
bool Snap2IsHelperThread(unsigned long tid);

// Outside-the-step write diagnostic (F12 test): call right after a live battle
// step; the next save then records pages written outside the step.
void Snap2DiagStepEnd();
void Snap2DiagReset();
void Snap2DiagReport(int top);
// Tells snap2 how far into an arena the heap has ever allocated (high-water
// mark); write-watch queries stop a margin above max(this, baseline extent).
void Snap2SetUsedEnd(const void* inRegion, const void* usedEnd);
}  // namespace mod
