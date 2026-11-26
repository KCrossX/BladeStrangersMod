#include "taskgate.h"

#include <windows.h>

#include "hooks.h"
#include "rva.h"

namespace mod {
namespace {
using PumpFn = void(__fastcall*)(void* threadRecord, int edx);
PumpFn g_pump = nullptr;
SRWLOCK g_gate = SRWLOCK_INIT;

void __fastcall Hook_Pump(void* rec, int edx) {
    // Shared re-entry (a task that pumps again) never blocks, because the
    // exclusive side only ever *tries* to acquire and never waits in line.
    AcquireSRWLockShared(&g_gate);
    g_pump(rec, edx);
    ReleaseSRWLockShared(&g_gate);
}
}  // namespace

void TaskGateInstall() { HookGame(rva::kTaskPump, &Hook_Pump, &g_pump, "task pump (savestate gate)"); }

bool TaskGateClose(unsigned timeoutMs) {
    DWORD start = GetTickCount();
    while (!TryAcquireSRWLockExclusive(&g_gate)) {
        if (GetTickCount() - start >= timeoutMs) return false;
        Sleep(0);
    }
    return true;
}

void TaskGateOpen() { ReleaseSRWLockExclusive(&g_gate); }

}  // namespace mod
