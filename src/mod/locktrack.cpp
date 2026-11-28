#include "locktrack.h"

#include "iat.h"
#include "log.h"

namespace mod {
namespace {

constexpr int kPerThread = 32;  // locks one thread holds at once (nesting/recursion)
constexpr int kThreads = 64;

struct Held {
    DWORD tid;
    volatile LONG n;
    CRITICAL_SECTION* cs[kPerThread];
    unsigned overflow;
};
Held g_threads[kThreads];
volatile LONG g_numThreads = 0;
DWORD g_tls = TLS_OUT_OF_INDEXES;

using CsFn = void(WINAPI*)(LPCRITICAL_SECTION);
using TryFn = BOOL(WINAPI*)(LPCRITICAL_SECTION);
CsFn g_enter = nullptr, g_leave = nullptr;
TryFn g_tryEnter = nullptr;

Held* Mine() {
    Held* h = static_cast<Held*>(TlsGetValue(g_tls));
    if (h) return h;
    LONG i = InterlockedIncrement(&g_numThreads) - 1;
    if (i >= kThreads) return nullptr;  // more threads than slots: untracked
    h = &g_threads[i];
    h->tid = GetCurrentThreadId();
    TlsSetValue(g_tls, h);
    return h;
}

void Push(LPCRITICAL_SECTION cs) {
    Held* h = Mine();
    if (!h) return;
    if (h->n < kPerThread) {
        h->cs[h->n] = cs;
        h->n = h->n + 1;
    } else {
        ++h->overflow;
    }
}

void Pop(LPCRITICAL_SECTION cs) {
    Held* h = Mine();
    if (!h) return;
    for (LONG i = h->n - 1; i >= 0; --i) {
        if (h->cs[i] != cs) continue;
        for (LONG j = i; j < h->n - 1; ++j) h->cs[j] = h->cs[j + 1];
        h->n = h->n - 1;
        return;
    }
}

// The record covers the whole time the lock may be taken: pushed before the
// real Enter, popped after the real Leave. The other order left two gaps - a
// load that suspended a thread just after it took a lock (not yet recorded)
// or just before it released one (record already gone) overwrote a lock the
// thread really held, and its Leave failed with C0000264 (two-game test,
// job-system worker at 0x1A5D80). A lock counted as held a moment too long
// is harmless: the load only keeps its live bytes.
void WINAPI Hook_Enter(LPCRITICAL_SECTION cs) {
    Push(cs);
    g_enter(cs);
}

BOOL WINAPI Hook_TryEnter(LPCRITICAL_SECTION cs) {
    Push(cs);
    BOOL r = g_tryEnter(cs);
    if (!r) Pop(cs);
    return r;
}

void WINAPI Hook_Leave(LPCRITICAL_SECTION cs) {
    g_leave(cs);
    Pop(cs);
}

}  // namespace

void LockTrackInstall() {
    g_tls = TlsAlloc();
    if (g_tls == TLS_OUT_OF_INDEXES) {
        Log("locktrack: no TLS slot - not installed");
        return;
    }
    HMODULE game = GetModuleHandleW(nullptr);
    g_enter = reinterpret_cast<CsFn>(HookIat(game, "KERNEL32.dll", "EnterCriticalSection", (void*)&Hook_Enter));
    g_leave = reinterpret_cast<CsFn>(HookIat(game, "KERNEL32.dll", "LeaveCriticalSection", (void*)&Hook_Leave));
    g_tryEnter = reinterpret_cast<TryFn>(HookIat(game, "KERNEL32.dll", "TryEnterCriticalSection", (void*)&Hook_TryEnter));
    Log("locktrack: Enter/Leave/TryEnterCriticalSection hooks %s/%s/%s", g_enter ? "ok" : "missing",
        g_leave ? "ok" : "missing", g_tryEnter ? "ok" : "missing");
    // Half a pair would unbalance the bookkeeping: undo if one is missing.
    if (!g_enter || !g_leave) {
        if (g_enter) HookIat(game, "KERNEL32.dll", "EnterCriticalSection", (void*)g_enter);
        if (g_leave) HookIat(game, "KERNEL32.dll", "LeaveCriticalSection", (void*)g_leave);
        if (g_tryEnter) HookIat(game, "KERNEL32.dll", "TryEnterCriticalSection", (void*)g_tryEnter);
        g_enter = g_leave = nullptr;
        g_tryEnter = nullptr;
        Log("locktrack: disabled");
    }
}

int LockTrackHeldByOthers(CRITICAL_SECTION** out, int max) {
    DWORD me = GetCurrentThreadId();
    LONG nt = g_numThreads < kThreads ? g_numThreads : kThreads;
    int n = 0;
    for (LONG t = 0; t < nt; ++t) {
        const Held& h = g_threads[t];
        if (h.tid == me) continue;
        LONG c = h.n;
        for (LONG i = 0; i < c && i < kPerThread; ++i) {
            CRITICAL_SECTION* cs = h.cs[i];
            bool dup = false;
            for (int k = 0; k < n; ++k) dup |= out[k] == cs;
            if (!dup && n < max) out[n++] = cs;
        }
    }
    return n;
}

}  // namespace mod
