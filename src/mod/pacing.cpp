#include "pacing.h"

#include <windows.h>
#include <intrin.h>
#include <stdint.h>

#include "frameprof.h"
#include "fightprof.h"
#include "hooks.h"
#include "log.h"
#include "netplay.h"
#include "rva.h"

namespace mod {
namespace {

// Sleep wrapper 0x2C9DB0: __fastcall(ms). The frame pacing call returns to
// 0x2B3999; other callers (loaders, alloc retry) are left alone.
using SleepFn = void(__fastcall*)(int ms, int edx);
SleepFn g_sleep = nullptr;

int g_mode = 0;      // requested mode
int g_applied = -1;  // mode applied to the game so far
LARGE_INTEGER g_freq;
LONGLONG g_period = 0;  // 1/60 s in QPC ticks
LONGLONG g_next = 0;    // next frame deadline (precise mode)
int g_origPacerMode = -1;

using PfnSwapInterval = BOOL(WINAPI*)(int);
using PfnGetSwapInterval = int(WINAPI*)();
PfnSwapInterval g_wglSwapInterval = nullptr;
PfnGetSwapInterval g_wglGetSwapInterval = nullptr;
bool g_glLoaded = false;
int g_origSwapInterval = -1;
int g_refreshHz = 0;

const char* const kNames[] = {"game", "precise", "vsync"};
bool g_windowed = true;

// Safety net for V-sync mode: if frames come faster than 15 ms on average,
// V-sync is not holding them and the game would run too fast.
LONGLONG g_vsyncCheckStart = 0;
int g_vsyncCheckFrames = 0;
bool g_vsyncReported = false;

// Audible mode feedback (the console is hidden behind a fullscreen game).
// Beep() blocks, so play it on a short-lived thread.
struct BeepArgs {
    DWORD freq, ms;
    int count;
};
DWORD WINAPI BeepThread(LPVOID p) {
    auto a = static_cast<BeepArgs*>(p);
    for (int i = 0; i < a->count; ++i) {
        Beep(a->freq, a->ms);
        Sleep(60);
    }
    delete a;
    return 0;
}

}  // namespace

void BeepAsync(unsigned freq, unsigned ms, int count) {
    if (HANDLE t = CreateThread(nullptr, 0, BeepThread, new BeepArgs{freq, ms, count}, 0, nullptr)) CloseHandle(t);
}

namespace {

LONGLONG Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int* PacerMode() {
    BYTE* pacer = *static_cast<BYTE**>(GameRva(rva::kPacerGlobal));
    return pacer ? reinterpret_cast<int*>(pacer + 0x20) : nullptr;
}

// Waits until the next 1/60 s deadline: coarse Sleep(1) until ~2 ms before,
// then spin. The schedule advances by exactly one period per frame, so there
// is no drift. A late frame doesn't wait at all (the next ones catch up); only
// more than a whole frame behind re-anchors the schedule to now.
// (Bug fixed 2026-11-27: lateness was measured from the *previous* deadline,
// so any frame whose work took over 16.7 ms re-anchored and then waited a
// full extra period - 20 ms of work became a 37 ms frame. Netplay rollback
// frames hit this constantly: 44-53 fps.)
// One clock for netplay fights ([pacing] net_clock). The game turns the measured
// frame time into updates (appUpdate accumulator) while the netplay driver adds
// catch-up frames for the same lateness. With the clock on, the game's own fixed
// step ([pacer+0xB9] = 0: every frame counts as one) is used, and only the driver
// catches up, one frame per whole missed 1/60 s of this schedule.
bool g_netClock = true;
bool NetClock() { return g_netClock && g_applied == 1 && NetplaySessionActive(); }

// Updates per drawn frame in netplay fights, logged every 600 drawn frames.
unsigned g_updThis = 0, g_updHist[4], g_updPresents = 0;
double g_updAsked = 0;
LONGLONG g_updStart = 0;

// Called once per frame callback (before its updates).
void CountUpdates() {
    if (!NetplaySessionActive()) {
        g_updPresents = g_updThis = 0;
        return;
    }
    BYTE* p = *static_cast<BYTE**>(GameRva(rva::kPacerGlobal));
    if (g_updPresents == 0) {
        memset(g_updHist, 0, sizeof(g_updHist));
        g_updAsked = 0;
        g_updStart = Now();
    } else {
        ++g_updHist[g_updThis > 3 ? 3 : g_updThis];
        g_updAsked += *reinterpret_cast<float*>(p + 0x44);
    }
    g_updThis = 0;
    if (g_updPresents++ == 600) {
        double s = double(Now() - g_updStart) / double(g_freq.QuadPart);
        Log("pacing: 600 frame callbacks in %.2f s; game time asked for %.0f updates; callbacks with 0 / 1 / 2 / 3+ "
            "updates: %u / %u / %u / %u | speed %.3f, left over %.3f, last step %.3f, flags B8 %d B9 %d, target %d",
            s, g_updAsked, g_updHist[0], g_updHist[1], g_updHist[2], g_updHist[3], *reinterpret_cast<float*>(p + 0x3C),
            *reinterpret_cast<float*>(p + 0x4C), *reinterpret_cast<float*>(p + 0x44), p[0xB8], p[0xB9],
            *reinterpret_cast<int*>(p + 0x60));
        g_updPresents = 0;
    }
}

void PreciseWait() {
    CountUpdates();
    static bool s_fixed = false;
    if (NetClock() != s_fixed || s_fixed) {
        s_fixed = NetClock();
        (*static_cast<BYTE**>(GameRva(rva::kPacerGlobal)))[0xB9] = s_fixed ? 0 : 1;
    }
    LONGLONG now = Now();
    if (g_next == 0) g_next = now;
    g_next += g_period;
    if (now >= g_next) {
        if (now - g_next > g_period * (NetClock() ? 4 : 1)) g_next = now;  // more than a frame behind: stop catching up
        return;
    }
    LONGLONG coarse = g_freq.QuadPart / 500;  // 2 ms
    while (g_next - Now() > coarse) Sleep(1);
    while (Now() < g_next) YieldProcessor();
}

void __fastcall Hook_Sleep(int ms, int edx) {
    void* ret = _ReturnAddress();
    if (g_applied == 1 && (ret == GameRva(rva::kFramePacingSleepRet) || ret == GameRva(rva::kFramePacingSleepRet2))) {
        LONGLONG t = FrameProfNow();
        FightProfSetWaiting(true);
        PreciseWait();
        FightProfSetWaiting(false);
        FrameProfAdd(kProfPacing, t);
        return;
    }
    g_sleep(ms, edx);
}

HDC(WINAPI* g_getDC)() = nullptr;

// Windowed vs fullscreen: a window that exactly covers its monitor and has no
// caption is fullscreen/borderless; anything else is composed by DWM. Checked
// again on every mode change - the player can switch in the game's options.
void DetectWindow() {
    HWND wnd = g_getDC ? WindowFromDC(g_getDC()) : nullptr;
    if (!wnd) return;
    RECT r;
    GetWindowRect(wnd, &r);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
    bool covers = r.left == mi.rcMonitor.left && r.top == mi.rcMonitor.top && r.right == mi.rcMonitor.right &&
                  r.bottom == mi.rcMonitor.bottom;
    bool caption = (GetWindowLongW(wnd, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
    g_windowed = !(covers && !caption);
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) g_refreshHz = (int)dm.dmDisplayFrequency;
    Log("pacing: game window %ldx%ld, %s, display %d Hz", r.right - r.left, r.bottom - r.top,
        g_windowed ? "windowed" : "fullscreen/borderless", g_refreshHz);
}

void LoadGl() {
    g_glLoaded = true;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    using PfnWglGetProcAddress = PROC(WINAPI*)(LPCSTR);
    auto gpa = gl ? reinterpret_cast<PfnWglGetProcAddress>(GetProcAddress(gl, "wglGetProcAddress")) : nullptr;
    if (gpa) {
        g_wglSwapInterval = reinterpret_cast<PfnSwapInterval>(gpa("wglSwapIntervalEXT"));
        g_wglGetSwapInterval = reinterpret_cast<PfnGetSwapInterval>(gpa("wglGetSwapIntervalEXT"));
    }
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) g_refreshHz = (int)dm.dmDisplayFrequency;
    g_origSwapInterval = g_wglGetSwapInterval ? g_wglGetSwapInterval() : -1;

    using PfnGetCurrentDC = HDC(WINAPI*)();
    g_getDC = gl ? reinterpret_cast<PfnGetCurrentDC>(GetProcAddress(gl, "wglGetCurrentDC")) : nullptr;
    DetectWindow();
    Log("pacing: display %d Hz, game swap interval %d (%s)", g_refreshHz, g_origSwapInterval,
        g_origSwapInterval > 0 ? "V-sync ON" : g_origSwapInterval == 0 ? "V-sync off" : "unknown");
}

void Apply(int mode) {
    int* pm = PacerMode();
    if (!pm) return;  // pacer not created yet; retry next frame
    if (mode == 2) DetectWindow();
    if (g_origPacerMode < 0) {
        g_origPacerMode = *pm;  // first time the pacer exists: remember the game's choice
        Log("pacing: game pacer mode %d (2 = timer, 1 = vsync), target %d fps", g_origPacerMode,
            *reinterpret_cast<int*>(reinterpret_cast<BYTE*>(pm) - 0x20 + 0x60));
    }
    if (mode == 2 && (g_refreshHz < 59 || g_refreshHz > 61 || !g_wglSwapInterval)) {
        Log("pacing: vsync mode refused - display is %d Hz (needs ~60 Hz, game logic runs once per frame)%s",
            g_refreshHz, g_wglSwapInterval ? "" : " / wglSwapIntervalEXT missing");
        mode = 1;
    }
    // Measured 2026-11-26: in a window, the driver/DWM ignores the swap
    // interval, so with the game's sleep disabled it ran at ~1000 fps (game
    // logic at ~16x speed). Only allow V-sync pacing in fullscreen.
    if (mode == 2 && g_windowed) {
        Log("pacing: vsync mode refused - the game is windowed and V-sync does not hold frames there; "
            "using precise timer instead");
        mode = 1;
    }
    // Restore game defaults first, then apply the new mode.
    if (g_origPacerMode >= 0) *pm = g_origPacerMode;
    if (g_wglSwapInterval && g_origSwapInterval >= 0) g_wglSwapInterval(g_origSwapInterval);
    g_next = 0;
    g_vsyncCheckFrames = 0;
    g_vsyncReported = false;
    if (mode == 2) {
        *pm = 1;
        g_wglSwapInterval(1);
    }
    bool changed = g_applied >= 0;  // not the initial apply at startup
    g_applied = mode;
    g_mode = mode;
    Log("pacing: mode %d (%s) active", mode, kNames[mode]);
    // 1 beep = game default, 2 = precise timer, 3 = V-sync (rising pitch)
    if (changed) BeepAsync(500 + 250 * mode, 90, mode + 1);
}

}  // namespace

void PacingInstall(const wchar_t* iniPath) {
    QueryPerformanceFrequency(&g_freq);
    g_period = g_freq.QuadPart / 60;
    g_mode = GetPrivateProfileIntW(L"pacing", L"mode", 0, iniPath);
    if (g_mode < 0 || g_mode > 2) g_mode = 0;
    g_netClock = GetPrivateProfileIntW(L"pacing", L"net_clock", 1, iniPath) != 0;
    HookGame(rva::kSleepWrapper, &Hook_Sleep, &g_sleep, "sleep wrapper (frame pacing)");
}

void PacingOnFrame() {
    if (!g_glLoaded) LoadGl();
    if (g_applied != g_mode) Apply(g_mode);
    // The game sets its pacer mode itself after boot (starts at 1, switches to
    // 2 = timer later), so V-sync mode must be enforced every frame. In other
    // modes, track the game's own value so switching back restores it.
    if (int* pm = PacerMode()) {
        if (g_applied == 2) {
            if (*pm != 1) *pm = 1;
            // Continuous health check over 60-frame windows. Game logic runs
            // once per frame, so with V-sync pacing any drift is game-speed
            // drift: too fast = V-sync not holding frames (seen windowed and
            // right after switching), too slow = missed refreshes (seen
            // 2026-11-26: 37-69 missed of 300 -> game at ~50 fps).
            if (g_vsyncCheckFrames++ == 0) g_vsyncCheckStart = Now();
            if (g_vsyncCheckFrames == 61) {
                double avgMs = 1000.0 * double(Now() - g_vsyncCheckStart) / double(g_freq.QuadPart) / 60.0;
                g_vsyncCheckFrames = 0;
                if (avgMs < 16.0 || avgMs > 17.3) {
                    Log("pacing: V-sync pacing off target (%.2f ms/frame = game at %.0f%% speed) - falling back to "
                        "precise timer",
                        avgMs, 100.0 * 16.6667 / avgMs);
                    g_mode = 1;
                    BeepAsync(400, 120, 3);  // three low beeps = fell back
                } else if (!g_vsyncReported) {
                    g_vsyncReported = true;
                    Log("pacing: V-sync holds frames at %.2f ms/frame", avgMs);
                }
            }
        } else if (*pm != g_origPacerMode) {
            Log("pacing: game switched its pacer mode %d -> %d", g_origPacerMode, *pm);
            g_origPacerMode = *pm;
        }
    }
}

void PacingCycle() {
    g_mode = (g_applied + 1) % 3;
}

// g_next is the deadline the last present waited for; the coming present's
// deadline is one period later.
void PacingDelayNextFrame(double ms) {
    if (ms <= 0) return;
    LONGLONG ticks = (LONGLONG)(ms * (double)g_freq.QuadPart / 1000.0);
    if (g_applied == 1 && g_next != 0) {
        g_next += ticks;  // the next present waits this much longer
    } else {
        Sleep((DWORD)(ms + 0.5));  // other pacing modes: just wait here
    }
}

bool PacingFrameBehind() {
    if (g_applied != 1 || g_next == 0) return false;
    return Now() >= g_next + g_period;
}

bool PacingNetClock() { return NetClock(); }
void PacingNoteUpdate() { ++g_updThis; }

void PacingConsumeFrame() {
    if (g_applied == 1 && g_next != 0) g_next += g_period;
}

}  // namespace mod
