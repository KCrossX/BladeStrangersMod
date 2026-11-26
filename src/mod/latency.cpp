#include "latency.h"

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

#include "log.h"
#include "pacing.h"

namespace mod {
namespace {

// ---- GL entry points (ARB_sync is core since GL 3.2) -------------------------
typedef struct __GLsync* GLsync;
using PfnFenceSync = GLsync(__stdcall*)(unsigned condition, unsigned flags);
using PfnClientWaitSync = unsigned(__stdcall*)(GLsync sync, unsigned flags, uint64_t timeout);
using PfnDeleteSync = void(__stdcall*)(GLsync sync);
using PfnFinish = void(__stdcall*)();
constexpr unsigned GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
constexpr unsigned GL_ALREADY_SIGNALED = 0x911A;
constexpr unsigned GL_CONDITION_SATISFIED = 0x911C;
constexpr unsigned GL_WAIT_FAILED = 0x911D;

PfnFenceSync glFenceSync_ = nullptr;
PfnClientWaitSync glClientWaitSync_ = nullptr;
PfnDeleteSync glDeleteSync_ = nullptr;
PfnFinish glFinish_ = nullptr;
bool g_glTried = false;

void LoadGl() {
    g_glTried = true;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) return;
    glFinish_ = reinterpret_cast<PfnFinish>(GetProcAddress(gl, "glFinish"));
    using PfnWglGetProcAddress = PROC(WINAPI*)(LPCSTR);
    auto wglGetProcAddress_ = reinterpret_cast<PfnWglGetProcAddress>(GetProcAddress(gl, "wglGetProcAddress"));
    if (wglGetProcAddress_) {
        glFenceSync_ = reinterpret_cast<PfnFenceSync>(wglGetProcAddress_("glFenceSync"));
        glClientWaitSync_ = reinterpret_cast<PfnClientWaitSync>(wglGetProcAddress_("glClientWaitSync"));
        glDeleteSync_ = reinterpret_cast<PfnDeleteSync>(wglGetProcAddress_("glDeleteSync"));
    }
    Log("latency: glFinish %s, GL fences %s", glFinish_ ? "ok" : "missing",
        (glFenceSync_ && glClientWaitSync_ && glDeleteSync_) ? "ok" : "missing (no GPU-completion timing)");
}

// ---- state ------------------------------------------------------------------------
LARGE_INTEGER g_freq;
bool g_finish = false;

LONGLONG g_latchThisFrame = 0;  // first input latch since the last present
LONGLONG g_lastSwapReturn = 0;

struct Fence {
    GLsync sync;
    LONGLONG latch;   // input-read time of that frame
    unsigned frame;
};
constexpr int kFences = 8;
Fence g_fences[kFences];
unsigned g_frame = 0;

constexpr int kWindow = 300;
float g_cpuMs[kWindow];       // latch -> swap call
float g_gpuMs[kWindow];       // latch -> GPU done
float g_inflight[kWindow];    // frames until the fence signaled
float g_intervalMs[kWindow];  // swap return -> swap return
float g_swapMs[kWindow];      // time spent inside SwapBuffers (+ glFinish)
int g_nCpu = 0, g_nGpu = 0, g_nInterval = 0, g_nSwap = 0;
LONGLONG g_swapCall = 0;

double Ms(LONGLONG ticks) { return 1000.0 * double(ticks) / double(g_freq.QuadPart); }

LONGLONG Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int CmpFloat(const void* a, const void* b) {
    float x = *static_cast<const float*>(a), y = *static_cast<const float*>(b);
    return (x > y) - (x < y);
}

void Stats(float* v, int n, float* avg, float* p50, float* p95, float* mx) {
    if (n == 0) {
        *avg = *p50 = *p95 = *mx = 0;
        return;
    }
    static float tmp[kWindow];
    double sum = 0;
    for (int i = 0; i < n; ++i) {
        tmp[i] = v[i];
        sum += v[i];
    }
    qsort(tmp, n, sizeof(float), CmpFloat);
    *avg = float(sum / n);
    *p50 = tmp[n / 2];
    *p95 = tmp[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1];
    *mx = tmp[n - 1];
}

void PollFences(LONGLONG now) {
    if (!glClientWaitSync_) return;
    for (Fence& f : g_fences) {
        if (!f.sync) continue;
        unsigned r = glClientWaitSync_(f.sync, 0, 0);  // non-blocking
        if (r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED || r == GL_WAIT_FAILED) {
            if (r != GL_WAIT_FAILED && f.latch && g_nGpu < kWindow) {
                g_gpuMs[g_nGpu] = float(Ms(now - f.latch));
                g_inflight[g_nGpu] = float(g_frame - f.frame);
                ++g_nGpu;
            }
            glDeleteSync_(f.sync);
            f.sync = nullptr;
        }
    }
}

void Report() {
    float a, m, p, x;
    Stats(g_intervalMs, g_nInterval, &a, &m, &p, &x);
    int missed = 0;
    for (int i = 0; i < g_nInterval; ++i) missed += g_intervalMs[i] > 1.5f * m;
    Log("latency [%s]: frame interval avg %.2f ms (median %.2f, p95 %.2f, max %.2f), %d missed of %d",
        g_finish ? "glFinish ON" : "glFinish off", a, m, p, x, missed, g_nInterval);
    Stats(g_cpuMs, g_nCpu, &a, &m, &p, &x);
    Log("latency: input read -> SwapBuffers call   avg %5.2f ms  median %5.2f  p95 %5.2f  max %5.2f", a, m, p, x);
    Stats(g_swapMs, g_nSwap, &a, &m, &p, &x);
    Log("latency: time blocked in SwapBuffers%s  avg %5.2f ms  median %5.2f  p95 %5.2f  max %5.2f",
        g_finish ? "+glFinish" : "         ", a, m, p, x);
    if (g_nGpu) {
        Stats(g_gpuMs, g_nGpu, &a, &m, &p, &x);
        float fa, fm, fp, fx;
        Stats(g_inflight, g_nGpu, &fa, &fm, &fp, &fx);
        Log("latency: input read -> GPU frame done      avg %5.2f ms  median %5.2f  p95 %5.2f  max %5.2f | "
            "frames queued ahead: avg %.2f max %.0f",
            a, m, p, x, fa, fx);
        // On screen ~ GPU done + on average half a refresh until scanout;
        // the game's own 1-frame input buffer delays the *action* by one more frame.
        Log("latency: est. input read -> on screen ~%.1f ms; button press -> action on screen ~%.1f ms "
            "(adds the game's 1-frame input buffer; excludes display/controller lag)",
            a + 8.3f, a + 8.3f + 16.7f);
    }
    g_nCpu = g_nGpu = g_nInterval = g_nSwap = 0;
}

}  // namespace

void LatencyConfigure(const wchar_t* iniPath) {
    QueryPerformanceFrequency(&g_freq);
    g_finish = GetPrivateProfileIntW(L"latency", L"finish", 0, iniPath) != 0;
    Log("latency: low-latency mode (glFinish after SwapBuffers) %s; F9 toggles", g_finish ? "ON" : "off");
}

void LatencyOnInputLatch() {
    if (!g_latchThisFrame) g_latchThisFrame = Now();
}

void LatencyBeforeSwap() {
    if (!g_glTried) LoadGl();
    LONGLONG now = Now();
    PollFences(now);
    if (g_latchThisFrame && g_nCpu < kWindow) g_cpuMs[g_nCpu++] = float(Ms(now - g_latchThisFrame));
    g_swapCall = now;
}

void LatencyAfterSwap() {
    if (g_finish && glFinish_) glFinish_();
    LONGLONG now = Now();
    if (g_nSwap < kWindow) g_swapMs[g_nSwap++] = float(Ms(now - g_swapCall));
    if (g_lastSwapReturn && g_nInterval < kWindow) g_intervalMs[g_nInterval++] = float(Ms(now - g_lastSwapReturn));
    g_lastSwapReturn = now;

    // Fence after the swap: it signals when the GPU has finished this frame.
    if (glFenceSync_) {
        Fence& f = g_fences[g_frame % kFences];
        if (f.sync) glDeleteSync_(f.sync);  // never signaled within 8 frames
        f = {glFenceSync_(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), g_latchThisFrame, g_frame};
    }
    g_latchThisFrame = 0;
    ++g_frame;
    if (g_nInterval >= kWindow) Report();
}

void LatencyToggleFinish() {
    g_finish = !g_finish;
    g_nCpu = g_nGpu = g_nInterval = g_nSwap = 0;  // start a fresh window for A/B comparison
    Log("latency: low-latency mode (glFinish) %s", g_finish ? "ON" : "OFF");
    BeepAsync(g_finish ? 1400 : 300, 150, 1);  // high = ON, low = OFF
}

}  // namespace mod
