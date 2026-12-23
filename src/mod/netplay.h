#pragma once

#include <stdint.h>

namespace mod {
// Phase 6 netplay core: input exchange, prediction and the decisions the
// rollback driver (rollback.cpp, GameApp::v7 hook) acts on.
//
// [netplay] mode=1 is the simulated-opponent mode: the remote player lives on
// this machine behind a fake network link (latency, jitter, loss), so the
// whole path - packets, prediction, rollback, stalls - runs without a partner.
// The transport is behind a small Link interface; Steam P2P replaces the fake
// link later.
//
// Inputs are canonical 32-bit button masks per sim frame. Local input sampled
// at frame F applies to frame F + delay on both machines.
void NetplayInstall(const wchar_t* iniPath);
bool NetplayEnabled();  // [netplay] mode != 0

// A new battle mode is about to run its first update: give the fight's random
// generators the fixed netplay seed (both games start from the same state).
void NetplayOnNewBattle();
// Render thread, every presented frame (UDP mode: holds the seed outside fights).
void NetplayOnFrame();
// The battle step of frame `frame` just ran: its sync checksum (the last run of
// a frame wins until the frame is final and sent).
void NetplayNoteChecksum(unsigned frame, uint32_t value, uint32_t charHash);

// Fight session. Begin resolves the local and remote players' RInput objects;
// false = netplay can't run in this fight (logged), play continues offline.
bool NetplayBeginFight();
void NetplayEndFight(const char* why);
bool NetplaySessionActive();  // between Begin and End
// The other game has sent a packet in this fight (it reached the fight too).
bool NetplayPeerJoined();
// GekkoNet ended the connection (nothing from the other game for 10 s, or it left).
bool NetplayLost();

// Once per live frame, before anything else: receive packets. Returns the
// earliest already-simulated frame (< nextFrame) whose remote input was
// mispredicted, or -1.
int NetplayPoll(unsigned nextFrame);
// May frame F be simulated now, or would it run too far past the last
// confirmed remote input (stall)?
bool NetplayCanAdvance(unsigned frame);
// Time sync: this side runs ahead of the other; freeze this presented frame.
bool NetplayShouldWait(unsigned frame);
// Time sync is slowing this side down: no catch-up frames (they would undo it).
bool NetplayTimeSyncSlowing();
// Live frame F: read the local device (and drain every input queue), store
// the local input for F + delay, send packets, step the simulated peer.
// `inputs` = the RInput objects the game updated this frame.
void NetplayAdvanceLocal(unsigned frame, void* const* inputs, int numInputs);
// Stalled frame: just empty the input queues (keeps device events flowing).
void NetplayPumpInputs(void* const* inputs, int numInputs);
// The input latch for frame f is about to run (f = -1: latch over).
void NetplaySetLatchFrame(int frame);
// Input-queue pop hook (determinism.cpp): during a netplay latch, the local and
// remote players' queues return that frame's inputs, others return nothing.
// Returns true if handled (result in *ret).
bool NetplayPop(void* queue, void* out, bool* ret);
// The two players' RInput objects (for the latch).
void* NetplayLocalInput();
void* NetplayRemoteInput();

// Stats for the overlay and the log.
float NetplayPingMs();  // last round trip, < 0 = none yet
int NetplayDelay();
void NetplayNoteRollback(int frames, double ms);
void NetplayNoteStall();
void NetplayNoteCatchUp();  // an extra game frame ran without its own present
void NetplayNoteSave(bool saved, double ms);  // live frame: saved or skipped (input already confirmed)
void NetplayNoteFrameWork(double ms);         // whole netplay driver cost of one presented frame
// Highest frame whose remote input is confirmed (frames up to it never roll back).
int NetplayConfirmedFrame();
}  // namespace mod
