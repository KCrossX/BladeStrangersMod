#include <windows.h>

#include "../proxy/proxy.h"
#include "arena.h"
#include "audio.h"
#include "frameprof.h"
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
void ReportFrame() {
    LONGLONG now = FrameProfNow();
    double interval = g_lastSwapEnd ? 1000.0 * double(now - g_lastSwapEnd) / double(g_frameProfFreq.QuadPart) : 0;
    if (interval > 0 && BattleCurrent()) {  // overlay FPS graph: one sample per presented frame
        double fps = 1000.0 / interval;
        OverlayPushFps((float)(fps > 120 ? 120 : fps));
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
    bool console = GetPrivateProfileIntW(L"debug", L"console", 1, ini) != 0;
    g_padEnabled = GetPrivateProfileIntW(L"hotkeys", L"pad", 1, ini) != 0;

    LogInit(console);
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

    CrashLogInstall();
    LockTrackInstall();
    GlJournalInstall();
    TaskGateInstall();
    TexBackupInstall();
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
