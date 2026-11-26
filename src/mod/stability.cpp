#include "stability.h"

#include <windows.h>

namespace mod {
namespace {
DWORD g_renderTid = 0;
volatile LONG g_otherAllocs = 0;  // this frame
volatile LONG g_allocs = 0;       // this frame
LONG g_glObjects = 0;             // this frame (render thread only)

unsigned g_frame = 0;
unsigned g_lastUnsteady = 0;
const char* g_lastReason = nullptr;
char g_reason[96];

constexpr unsigned kQuietFrames = 30;
constexpr LONG kMaxAllocs = 1500;
// Ordinary moves create ~96 GL objects in a frame (refused too often at 40);
// training restart creates/deletes many hundreds.
constexpr LONG kMaxGlObjects = 250;
}  // namespace

void StabilityNoteAlloc() {
    InterlockedIncrement(&g_allocs);
    if (g_renderTid && GetCurrentThreadId() != g_renderTid) InterlockedIncrement(&g_otherAllocs);
}

void StabilityNoteGlObjects(int n) { g_glObjects += n; }

void StabilityOnFrame() {
    if (!g_renderTid) g_renderTid = GetCurrentThreadId();
    ++g_frame;
    LONG other = InterlockedExchange(&g_otherAllocs, 0);
    LONG allocs = InterlockedExchange(&g_allocs, 0);
    LONG gl = g_glObjects;
    g_glObjects = 0;
    if (other > 0) {
        wsprintfA(g_reason, "%ld heap allocations from other threads (async loading)", other);
    } else if (gl > kMaxGlObjects) {
        wsprintfA(g_reason, "%ld GL objects created/deleted in one frame", gl);
    } else if (allocs > kMaxAllocs) {
        wsprintfA(g_reason, "%ld heap allocations in one frame", allocs);
    } else {
        return;
    }
    g_lastUnsteady = g_frame;
    g_lastReason = g_reason;
}

const char* StabilityUnsteadyReason() {
    if (g_lastReason && g_frame - g_lastUnsteady < kQuietFrames) return g_lastReason;
    return nullptr;
}

}  // namespace mod
