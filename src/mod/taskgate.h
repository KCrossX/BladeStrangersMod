#pragma once

namespace mod {
// Task gate: keeps savestate copies from cutting through a running engine task.
//
// Threads run their queued tasks through 0x3407C0 (thiscall(threadRecord)):
// the game's busy worker thread calls it in a tight loop (0x301B70..0x301BCB),
// the render thread from the main loop and the sleep wrapper. A task suspended
// halfway (seen: a data blob in Main with garbage offsets -> crash reading
// 0x6BC2C80C at 0x0CD946 right after two quick loads) leaves memory and the
// task system inconsistent. Each 0x3407C0 call holds the gate shared; a
// save/load closes it exclusively, which waits for running task batches to
// finish and blocks new ones until it reopens.
void TaskGateInstall();
// Tries for up to timeoutMs; false = a task is still running (refuse).
bool TaskGateClose(unsigned timeoutMs);
void TaskGateOpen();
}  // namespace mod
