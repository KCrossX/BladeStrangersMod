#include <windows.h>

#include "../proxy/proxy.h"
#include "battle.h"
#include "hooks.h"
#include "iat.h"
#include "log.h"
#include "memscan.h"
#include "mod.h"
#include "probes.h"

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
    if (fgPid == GetCurrentProcessId()) {
        if (KeyPressed(VK_F1)) Log("F1: save state (not implemented yet) at frame %u", g_frame);
        if (KeyPressed(VK_F2)) Log("F2: load state (not implemented yet) at frame %u", g_frame);
        if (KeyPressed(VK_F3)) {
            LogStackScan("F3 in SwapBuffers");
            BattleRequestStackScan();
        }
        if (KeyPressed(VK_F4)) MemScanRequest();
        if (KeyPressed(VK_F6)) BattleTogglePause();
        if (KeyPressed(VK_F7)) BattleStep();
        if (KeyPressed(VK_F8)) BattleToggleDouble();
    }
    MemScanOnFrame();
    if (g_frame == 300) LogStackScan("frame 300 in SwapBuffers");
    ProbesOnFrame(g_frame, 300);
    BattleOnFrame(g_frame);
}

BOOL WINAPI Hook_SwapBuffers(HDC dc) {
    OnFrame();
    return g_realSwapBuffers(dc);
}

BOOL WINAPI Hook_wglSwapBuffers(HDC dc) {
    OnFrame();
    return g_realWglSwapBuffers(dc);
}

// ---- init -----------------------------------------------------------------

BOOL CALLBACK InitOnce(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t ini[MAX_PATH];
    GetModuleFileNameW(nullptr, ini, MAX_PATH);
    if (wchar_t* slash = wcsrchr(ini, L'\\')) lstrcpyW(slash + 1, L"bsmod.ini");
    bool console = GetPrivateProfileIntW(L"debug", L"console", 1, ini) != 0;

    LogInit(console);
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_lastStat);

    g_game = GetModuleHandleW(nullptr);
    Log("bsmod loaded. game.exe base = %p (static base 0x00400000)", g_game);
    HooksInit();

    g_realSwapBuffers = reinterpret_cast<SwapBuffersFn>(
        HookIat(g_game, "GDI32.dll", "SwapBuffers", reinterpret_cast<void*>(&Hook_SwapBuffers)));
    g_realWglSwapBuffers = reinterpret_cast<SwapBuffersFn>(
        HookIat(g_game, "OPENGL32.dll", "wglSwapBuffers", reinterpret_cast<void*>(&Hook_wglSwapBuffers)));
    Log("IAT hook GDI32!SwapBuffers: %s", g_realSwapBuffers ? "ok" : "not imported");
    Log("IAT hook OPENGL32!wglSwapBuffers: %s", g_realWglSwapBuffers ? "ok" : "not imported");
    if (!g_realSwapBuffers && !g_realWglSwapBuffers) Log("WARNING: no present hook installed; frame counter disabled");

    BattleInstall();  // before probes, so a probe on the same RVA is skipped by MinHook
    ProbesInstallFromIni(ini);

    Log("hotkeys: F1 = save state, F2 = load state (stubs), F3 = log stacks, F4 = one-frame memory diff, "
        "F6 = pause battle, F7 = frame advance, F8 = double speed");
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
