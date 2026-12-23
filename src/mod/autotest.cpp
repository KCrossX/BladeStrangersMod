#include "autotest.h"

#include <windows.h>
#include <stdint.h>

#include "battle.h"
#include "log.h"
#include "macro.h"

namespace mod {
namespace {

int g_fights = 0;         // fights to play, 0 = off
int g_done = 0;           // fights finished
unsigned g_menuLimitS;    // give up after this long without a fight
bool g_inFight = false;
unsigned g_playedVisit = 0;  // the screen visit (g_modeFrame) the macro was played on
bool g_ended = false;
DWORD g_menuSince = 0, g_endAt = 0;
uint32_t g_mode = 0;
unsigned g_frame = 0, g_modeFrame = 0;

BOOL CALLBACK CloseWindowOf(HWND w, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w)) PostMessageW(w, WM_CLOSE, 0, 0);
    return TRUE;
}

void End(const char* result) {
    MacroRelease();
    Log("autotest: %s - %d of %d fights", result, g_done, g_fights);
    g_ended = true;
    g_endAt = GetTickCount();
}

}  // namespace

void AutoTestInstall(const wchar_t* ini) {
    g_fights = GetPrivateProfileIntW(L"test", L"fights", 0, ini);
    g_menuLimitS = GetPrivateProfileIntW(L"test", L"menu_limit_s", 120, ini);
    if (g_fights > 0) Log("autotest: ON - %d fights, then the game closes", g_fights);
}

void AutoTestOnFrame() {
    if (g_fights <= 0) return;
    ++g_frame;
    DWORD now = GetTickCount();
    if (g_ended) {
        // The other copy may still need our last inputs (netplay resends them
        // for 4 s after a fight).
        static bool s_closed = false;
        if (!s_closed && now - g_endAt > 8000) {
            s_closed = true;
            EnumWindows(&CloseWindowOf, 0);
        }
        if (now - g_endAt > 20000) TerminateProcess(GetCurrentProcess(), 0);
        return;
    }
    uint32_t mode = MacroCurrentScreen();
    if (mode != g_mode) {
        Log("autotest: screen %06X -> %06X (after %u frames)", g_mode, mode, g_frame - g_modeFrame);
        g_mode = mode;
        g_modeFrame = g_frame;
    }
    if (!g_menuSince) g_menuSince = now;

    bool fight = BattleCurrent() != nullptr;
    if (fight != g_inFight) {
        g_inFight = fight;
        if (fight) {
            MacroRelease();
            Log("autotest: fight %d of %d begins, %lu s in the menus", g_done + 1, g_fights, (now - g_menuSince) / 1000);
        } else {
            ++g_done;
            g_menuSince = now;
            Log("autotest: fight %d of %d ended", g_done, g_fights);
            if (g_done >= g_fights) {
                End("DONE");
                return;
            }
        }
    }
    if (fight) return;
    if (now - g_menuSince > g_menuLimitS * 1000) {
        End("STUCK IN THE MENUS");
        return;
    }
    // On a screen the macro knows (title, character select): its recorded steps
    // from there on, once per visit. Anywhere else (opening movie, results):
    // press confirm.
    if (MacroPlaying()) {
        g_playedVisit = g_modeFrame;  // this visit has had its steps
        return;
    }
    if (g_playedVisit != g_modeFrame && MacroKnows(mode)) {
        // No confirm press here before its steps: one in the first half second of
        // character select picked whichever character was highlighted.
        MacroRelease();
        if (g_frame - g_modeFrame > 30 && MacroPlay(mode)) g_playedVisit = g_modeFrame;
        return;
    }
    MacroPulseConfirm(g_frame);
}

}  // namespace mod
