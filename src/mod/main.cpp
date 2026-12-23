#include <windows.h>

#include "../proxy/proxy.h"
#include "arena.h"
#include "audio.h"
#include "autotest.h"
#include "frameprof.h"
#include "fightprof.h"
#include "glfast.h"
#include "locktrack.h"
#include "macro.h"
#include "window.h"
#include "netplay.h"
#include "overlay.h"
#include "version.h"
#include "battle.h"
#include "allocprof.h"
#include "crashlog.h"
#include "determinism.h"
#include "rollback.h"
#include "gljournal.h"
#include "latency.h"
#include "pacing.h"
#include "hooks.h"
#include "iat.h"
#include "log.h"
#include "memscan.h"
#include "mod.h"
#include "probes.h"
#include "savestate.h"
#include "stability.h"
#include "taskgate.h"
#include "texbackup.h"
#include "bufbackup.h"

namespace mod {
namespace {

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
HMODULE g_game = nullptr;

// ---- frame hook -----------------------------------------------------------

using SwapBuffersFn = BOOL(WINAPI*)(HDC);
SwapBuffersFn g_realSwapBuffers = nullptr;
SwapBuffersFn g_realWglSwapBuffers = nullptr;

LARGE_INTEGER g_freq;
LARGE_INTEGER g_lastStat;
unsigned g_frame = 0;
unsigned g_framesSinceStat = 0;
bool g_keyWasDown[256];

// ---- controller shortcuts (XInput) ------------------------------------------------------
// Right stick click = save (F1), left stick click = load (F2), on any XInput pad.
// The pad is read directly; the game sees the clicks too ([hotkeys] pad=0 turns
// this off).
struct XGamepad {
    WORD wButtons;
    BYTE bLeftTrigger, bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
};
struct XState {
    DWORD dwPacketNumber;
    XGamepad Gamepad;
};
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XState*);
XInputGetStateFn g_xinputGetState = nullptr;
bool g_padEnabled = true, g_padTried = false;
WORD g_padPrev = 0;
constexpr WORD kPadLeftThumb = 0x0040, kPadRightThumb = 0x0080;

// Buttons that went down this frame, over all connected pads.
WORD PadPressed() {
    if (!g_padEnabled) return 0;
    if (!g_padTried) {
        g_padTried = true;
        const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
        for (const wchar_t* d : dlls) {
            if (HMODULE m = LoadLibraryW(d)) {
                g_xinputGetState = reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState"));
                if (g_xinputGetState) {
                    Log("controller shortcuts: right stick click = save, left stick click = load (%ls)", d);
                    break;
                }
            }
        }
        if (!g_xinputGetState) Log("controller shortcuts: XInput not available");
    }
    if (!g_xinputGetState) return 0;
    WORD now = 0;
    for (DWORD i = 0; i < 4; ++i) {
        XState s = {};
        if (g_xinputGetState(i, &s) == ERROR_SUCCESS) now |= s.Gamepad.wButtons;
    }
    WORD pressed = now & ~g_padPrev;
    g_padPrev = now;
    return pressed;
}

bool KeyPressed(int vk) {
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    bool pressed = down && !g_keyWasDown[vk];
    g_keyWasDown[vk] = down;
    return pressed;
}

// Called once per presented frame, on the render thread.
void OnFrame() {
    GlFastOnFrame();
    ++g_frame;
    ++g_framesSinceStat;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double secs = double(now.QuadPart - g_lastStat.QuadPart) / double(g_freq.QuadPart);
    if (secs >= 10.0) {
        Log("frame %u, %.2f fps over last %.1fs", g_frame, g_framesSinceStat / secs, secs);
        g_lastStat = now;
        g_framesSinceStat = 0;
    }

    // Only react to hotkeys while the game window has focus.
    DWORD fgPid = 0;
    if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &fgPid);
    MacroOnFrame(fgPid == GetCurrentProcessId());  // its End key works in every copy
    AutoTestOnFrame();
    if (fgPid == GetCurrentProcessId()) {
        // F1/F2/F11 are ignored while a test owns the savestate.
        bool busy = DeterminismActive() || RollbackActive();
        WORD pad = PadPressed();
        if ((KeyPressed(VK_F1) || (pad & kPadRightThumb)) && !busy) SaveStateSave();
        if ((KeyPressed(VK_F2) || (pad & kPadLeftThumb)) && !busy) SaveStateLoad();
        if (KeyPressed(VK_F11) && !busy) DeterminismRequest();
        if (KeyPressed(VK_F12) && !DeterminismActive()) RollbackToggle();
        if (KeyPressed(VK_F3)) {
            LogStackScan("F3 in SwapBuffers");
            BattleRequestStackScan();
        }
        if (KeyPressed(VK_F4)) MemScanRequest();
        if (KeyPressed(VK_F5)) AllocProfRequest();
        if (KeyPressed(VK_F6)) BattleTogglePause();
        if (KeyPressed(VK_F7)) BattleStep();
        if (KeyPressed(VK_F8)) BattleToggleDouble();
        if (KeyPressed(VK_F9)) LatencyToggleFinish();
        if (KeyPressed(VK_F10)) PacingCycle();
        if (KeyPressed(VK_INSERT)) OverlayToggleStats();
    }
    // One rollback-graph sample per presented frame during fights (frames
    // re-simulated this frame; the F12 test for now, netplay later).
    if (BattleCurrent()) OverlayPushRollback(RollbackTakeFramesThisFrame());
    if (NetplaySessionActive() && NetplayPingMs() >= 0) OverlayPushPing(NetplayPingMs());
    MemScanOnFrame();
    AllocProfOnFrame();
    GlJournalOnFrame();
    BufBackupOnFrame();
    SaveStateOnFrame();
    StabilityOnFrame();
    DeterminismOnFrame();
    RollbackOnFrame();
    NetplayOnFrame();
    if (g_frame == 300) {
        LogStackScan("frame 300 in SwapBuffers");
        SaveStateLogHeaps();
    }
    ProbesOnFrame(g_frame, 300);
    BattleOnFrame(g_frame);
}

bool g_unsupported = false;  // game.exe is not the build rva.h was made for

}  // namespace (reopened below)
double g_frameProf[kProfSlots];
LARGE_INTEGER g_frameProfFreq;
namespace {

// Netplay fights: frames that took over 25 ms (present to present), with
// where the time went. "other" is everything unmeasured: the game's own
// rendering and the rest of its main loop.
LONGLONG g_lastSwapEnd = 0;
int g_slowLogs = 0;

// Per-fight frame times (any fight: offline versus, training, netplay), for
// a baseline to compare netplay against. Present-to-present intervals in a
// 0.25 ms histogram up to 100 ms, plus the average time per part of the frame.
struct FightFrames {
    unsigned hist[401];
    unsigned n;
    double sum, max;
    double parts[kProfSlots];
    LONGLONG start;
    bool net;  // a netplay session ran during the fight
};
FightFrames g_ff;
bool g_ffIn = false;

double FfPercentile(double p) {  // frame time (ms) that p of the frames stay under
    unsigned want = (unsigned)(p * g_ff.n), seen = 0;
    for (int i = 0; i <= 400; ++i) {
        seen += g_ff.hist[i];
        if (seen > want) return (i + 1) * 0.25;
    }
    return 100.0;
}

void FfReport() {
    if (g_ff.n < 120) return;
    GlFastReport(g_ff.n);
    GlFastUploadReport(g_ff.n);
    double secs = double(FrameProfNow() - g_ff.start) / double(g_frameProfFreq.QuadPart);
    unsigned over17 = 0, over20 = 0, over25 = 0, over33 = 0;
    for (int i = 0; i <= 400; ++i) {
        double ms = i * 0.25;
        if (ms >= 17.5) over17 += g_ff.hist[i];
        if (ms >= 20.0) over20 += g_ff.hist[i];
        if (ms >= 25.0) over25 += g_ff.hist[i];
        if (ms >= 33.25) over33 += g_ff.hist[i];
    }
    double n = g_ff.n;
    Log("frame times (%s fight, stage music %u KB): %u frames in %.1f s = %.2f fps | avg %.2f ms, median %.2f, 95%% %.2f, 99%% %.2f, "
        "max %.1f | frames over 17.5 ms %u (%.1f%%), over 20 ms %u, over 25 ms %u, over 33 ms %u",
        g_ff.net ? "netplay" : "local", AllocProfLastBgmKb(), g_ff.n, secs, n / secs, g_ff.sum / n, FfPercentile(0.5),
        FfPercentile(0.95), FfPercentile(0.99), g_ff.max, over17, 100.0 * over17 / n, over20, over25, over33);
    Log("frame times: avg per frame - mode update %.2f, object update %.2f, mod per-frame %.2f, pacing wait %.2f, "
        "SwapBuffers %.2f, other (game rendering etc.) %.2f ms",
        g_ff.parts[kProfModeUpdate] / n, g_ff.parts[kProfObjUpdate] / n, g_ff.parts[kProfOnFrame] / n,
        g_ff.parts[kProfPacing] / n, g_ff.parts[kProfSwap] / n,
        (g_ff.sum - g_ff.parts[kProfModeUpdate] - g_ff.parts[kProfObjUpdate] - g_ff.parts[kProfOnFrame] -
         g_ff.parts[kProfPacing] - g_ff.parts[kProfSwap]) / n);
}

void FfNote(double interval, LONGLONG now) {
    bool in = BattleCurrent() != nullptr;
    if (in && !g_ffIn) {
        memset(&g_ff, 0, sizeof(g_ff));
        g_ff.start = now;
    } else if (!in && g_ffIn) {
        FfReport();
    }
    g_ffIn = in;
    if (!in || interval <= 0) return;
    int b = (int)(interval / 0.25);
    ++g_ff.hist[b > 400 ? 400 : b];
    ++g_ff.n;
    g_ff.sum += interval;
    g_ff.net = g_ff.net || NetplaySessionActive();
    if (interval > g_ff.max) g_ff.max = interval;
    for (int i = 0; i < kProfSlots; ++i) g_ff.parts[i] += g_frameProf[i];
}

void ReportFrame() {
    LONGLONG now = FrameProfNow();
    double interval = g_lastSwapEnd ? 1000.0 * double(now - g_lastSwapEnd) / double(g_frameProfFreq.QuadPart) : 0;
    FfNote(interval, now);
    FightProfFrameEnd(interval, BattleCurrent() != nullptr, AllocProfLastBgmKb());
    if (interval > 0 && BattleCurrent()) {  // overlay frame time graph: one sample per presented frame
        double work = interval - g_frameProf[kProfPacing] - g_frameProf[kProfSwap];
        OverlayPushFrame((float)interval, (float)(work > 0 ? work : 0));
    }
    if (g_lastSwapEnd && NetplaySessionActive() && g_slowLogs < 120) {
        if (interval > 25.0) {
            ++g_slowLogs;
            double known = 0;
            for (double v : g_frameProf) known += v;
            Log("slow frame: %.1f ms | mode update (netplay) %.1f, object update %.1f, mod per-frame %.1f, pacing "
                "wait %.1f, SwapBuffers %.1f, other %.1f",
                interval, g_frameProf[kProfModeUpdate], g_frameProf[kProfObjUpdate], g_frameProf[kProfOnFrame],
                g_frameProf[kProfPacing], g_frameProf[kProfSwap], interval - known);
        }
    }
    if (!NetplaySessionActive()) g_slowLogs = 0;
    for (double& v : g_frameProf) v = 0;
    g_lastSwapEnd = now;
}

BOOL WINAPI Hook_SwapBuffers(HDC dc) {
    if (g_unsupported) {  // only the warning
        OverlayDraw(dc);
        return g_realSwapBuffers(dc);
    }
    LONGLONG t0 = FrameProfNow();
    WindowOnFrame(dc);
    OnFrame();
    PacingOnFrame();
    OverlayDraw(dc);
    FrameProfAdd(kProfOnFrame, t0);
    LatencyBeforeSwap();
    LONGLONG t1 = FrameProfNow();
    BOOL r = g_realSwapBuffers(dc);
    FrameProfAdd(kProfSwap, t1);
    LatencyAfterSwap();
    ReportFrame();
    return r;
}

BOOL WINAPI Hook_wglSwapBuffers(HDC dc) {
    if (!g_unsupported) OnFrame();
    OverlayDraw(dc);
    return g_realWglSwapBuffers(dc);
}

// ---- init -----------------------------------------------------------------

BOOL CALLBACK InitOnce(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t ini[MAX_PATH];
    GetModuleFileNameW(nullptr, ini, MAX_PATH);
    if (wchar_t* slash = wcsrchr(ini, L'\\')) lstrcpyW(slash + 1, L"bsmod.ini");
    // tools\soak.ps1 points test runs at their own settings file.
    wchar_t testIni[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"BSMOD_INI", testIni, MAX_PATH);
    if (len > 0 && len < MAX_PATH) lstrcpyW(ini, testIni);
    bool console = GetPrivateProfileIntW(L"debug", L"console", 1, ini) != 0;
    bool profileFight = GetPrivateProfileIntW(L"debug", L"profile_fight", 0, ini) != 0;
    g_padEnabled = GetPrivateProfileIntW(L"hotkeys", L"pad", 1, ini) != 0;

    LogInit(console);
    SetDiag(GetPrivateProfileIntW(L"debug", L"diagnostics", 0, ini) != 0);
    FightProfInit(profileFight);
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceFrequency(&g_frameProfFreq);
    QueryPerformanceCounter(&g_lastStat);

    g_game = GetModuleHandleW(nullptr);
    Log("%s v%s loaded. game.exe base = %p (static base 0x00400000)", kModName, kModVersion, g_game);
    OverlayInstall(ini);
    WindowInstall(ini);

    // Every address in rva.h belongs to one game build: on any other build,
    // install nothing but the on-screen warning.
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_game);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<BYTE*>(g_game) + dos->e_lfanew);
    DWORD stamp = nt->FileHeader.TimeDateStamp;
    g_unsupported = stamp != kSupportedPeTimestamp;
    if (!g_unsupported) HooksInit();
    if (!g_unsupported) ArenaInstall();  // first: must be in place before the game creates its heaps

    g_realSwapBuffers = reinterpret_cast<SwapBuffersFn>(
        HookIat(g_game, "GDI32.dll", "SwapBuffers", reinterpret_cast<void*>(&Hook_SwapBuffers)));
    g_realWglSwapBuffers = reinterpret_cast<SwapBuffersFn>(
        HookIat(g_game, "OPENGL32.dll", "wglSwapBuffers", reinterpret_cast<void*>(&Hook_wglSwapBuffers)));
    Log("IAT hook GDI32!SwapBuffers: %s", g_realSwapBuffers ? "ok" : "not imported");
    Log("IAT hook OPENGL32!wglSwapBuffers: %s", g_realWglSwapBuffers ? "ok" : "not imported");
    if (!g_realSwapBuffers && !g_realWglSwapBuffers) Log("WARNING: no present hook installed; frame counter disabled");
    if (g_unsupported) {
        Log("UNSUPPORTED game build: PE timestamp %lu, this mod is for %lu - mod inactive (on-screen warning only)",
            stamp, kSupportedPeTimestamp);
        OverlaySetUnsupported(stamp);
        return TRUE;
    }
    Log("game build check: PE timestamp %lu - supported", stamp);
    Log("diagnostics (probes, dumps, leak and heap reports) %s ([debug] diagnostics=%d)", DiagOn() ? "on" : "off",
        DiagOn() ? 1 : 0);

    CrashLogInstall();
    LockTrackInstall();
    GlJournalInstall();
    TaskGateInstall();
    TexBackupInstall();
    GlFastInstall(ini);  // before the profile probe, so the probe sees (and times) the cached answers
    if (profileFight) FightProfGlInstall();
    SaveStateConfigure(ini);
    LatencyConfigure(ini);
    PacingInstall(ini);
    AllocProfInstall();
    AllocProfSetAudioPrivate(GetPrivateProfileIntW(L"savestate", L"audio_private", 1, ini) != 0);
    DeterminismInstall(ini);
    BattleInstall();  // before probes, so a probe on the same RVA is skipped by MinHook
    RollbackInstall(ini);
    NetplayInstall(ini);
    MacroInstall(ini);
    AutoTestInstall(ini);
    AudioProbeInstall();
    ProbesInstallFromIni(ini);

    Log("hotkeys: F1 = save state, F2 = load state (battle only), F3 = log stacks, F4 = one-frame memory diff, F5 = allocation profile (battle), "
        "F6 = pause battle, F7 = frame advance, F8 = double speed, F9 = low-latency mode, F10 = cycle frame pacing, F11 = determinism test, F12 = rollback stress test");
    return TRUE;
}

}  // namespace

void EnsureInit() { InitOnceExecuteOnce(&g_initOnce, InitOnce, nullptr, nullptr); }

}  // namespace mod

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        // Only resolve the real winmm here. game.exe is still encrypted by
        // SteamStub at this point, so hooks wait for mod::EnsureInit().
        if (!proxy::LoadReal()) return FALSE;
    }
    return TRUE;
}
