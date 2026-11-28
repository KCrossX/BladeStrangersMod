#include "window.h"

#include <limits.h>
#include <stdio.h>

#include "log.h"

namespace mod {
namespace {

wchar_t g_ini[MAX_PATH];
bool g_enabled = true;
bool g_restoreSize = true;
HWND g_hwnd = nullptr;
unsigned g_frames = 0;
bool g_restored = false;
RECT g_last = {};

// Fullscreen (or borderless covering the monitor): leave the window alone.
bool CoversMonitor(HWND hwnd) {
    RECT r;
    if (!GetWindowRect(hwnd, &r)) return true;
    MONITORINFO mi = {sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
           r.bottom >= mi.rcMonitor.bottom;
}

// The saved rectangle must still be reachable (monitors can change).
bool OnSomeMonitor(const RECT& r) {
    RECT probe = {r.left + 40, r.top + 10, r.left + 120, r.top + 30};  // the title bar's left part
    return MonitorFromRect(&probe, MONITOR_DEFAULTTONULL) != nullptr;
}

void WriteInt(const wchar_t* key, int v) {
    wchar_t s[16];
    swprintf_s(s, L"%d", v);
    WritePrivateProfileStringW(L"window", key, s, g_ini);
}

void Restore() {
    int x = GetPrivateProfileIntW(L"window", L"x", INT_MIN, g_ini);
    int y = GetPrivateProfileIntW(L"window", L"y", INT_MIN, g_ini);
    int w = GetPrivateProfileIntW(L"window", L"width", 0, g_ini);
    int h = GetPrivateProfileIntW(L"window", L"height", 0, g_ini);
    if (x == INT_MIN || y == INT_MIN) {
        Log("window: no saved position yet (it is saved once you move or resize the window)");
        return;
    }
    RECT cur;
    GetWindowRect(g_hwnd, &cur);
    if (!g_restoreSize || w < 200 || h < 150) {
        w = cur.right - cur.left;
        h = cur.bottom - cur.top;
    }
    RECT r = {x, y, x + w, y + h};
    if (!OnSomeMonitor(r)) {
        Log("window: saved position %d,%d is off every monitor - not used", x, y);
        return;
    }
    SetWindowPos(g_hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    Log("window: restored to %d,%d, %dx%d", x, y, w, h);
}

}  // namespace

void WindowInstall(const wchar_t* iniPath) {
    lstrcpynW(g_ini, iniPath, MAX_PATH);
    g_enabled = GetPrivateProfileIntW(L"window", L"remember", 1, iniPath) != 0;
    g_restoreSize = GetPrivateProfileIntW(L"window", L"remember_size", 1, iniPath) != 0;
}

void WindowOnFrame(HDC dc) {
    if (!g_enabled) return;
    ++g_frames;
    if (!g_hwnd) {
        // The game draws into a child window inside its frame: move and
        // remember the top-level window (moving the child shifted only the
        // picture inside the frame).
        HWND draw = WindowFromDC(dc);
        if (!draw) return;
        g_hwnd = GetAncestor(draw, GA_ROOT);
        if (!g_hwnd) g_hwnd = draw;
        wchar_t c1[64] = L"", c2[64] = L"";
        GetClassNameW(draw, c1, 64);
        GetClassNameW(g_hwnd, c2, 64);
        Log("window: drawing window %p (%ls), top-level window %p (%ls)", draw, c1, g_hwnd, c2);
    }
    // Restore once the game has finished setting its window up.
    if (!g_restored && g_frames >= 30) {
        g_restored = true;
        if (!CoversMonitor(g_hwnd)) Restore();
        GetWindowRect(g_hwnd, &g_last);
        return;
    }
    if (!g_restored || g_frames % 30) return;
    // Save on change (twice a second at most), windowed and not minimized only.
    if (IsIconic(g_hwnd) || IsZoomed(g_hwnd) || CoversMonitor(g_hwnd)) return;
    RECT r;
    if (!GetWindowRect(g_hwnd, &r) || EqualRect(&r, &g_last)) return;
    g_last = r;
    WriteInt(L"x", r.left);
    WriteInt(L"y", r.top);
    WriteInt(L"width", r.right - r.left);
    WriteInt(L"height", r.bottom - r.top);
}

}  // namespace mod
