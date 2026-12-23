#include "autotest.h"

#include <windows.h>
#include <stdint.h>

#include "battle.h"
#include "log.h"
#include "macro.h"
#include "netplay.h"
#include "rollback.h"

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

// ---- varied fights ([test] random_select) ------------------------------------------------
// Character select by seeded presses instead of the macro: both players move
// around and pick a character and colour, then a stage. Both copies of a
// two-copy test get the same seed and so make the same picks.
constexpr uint32_t kSelectScreen = 0x54422C;  // LGameMode_selectChara
constexpr uint32_t kDown = 0x44000, kUp = 0x22000, kLeft = 0x88000, kRight = 0x110000;
uint32_t g_randomSelect = 0;  // seed, 0 = off (the macro picks)
uint32_t g_stageSeed = 0;     // [test] stage_seed: the stage's own seed, so each copy can take another stage
uint32_t g_rng = 1;
uint32_t Rand(uint32_t n) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng % n;
}
struct Press {
    unsigned at;  // frames after the screen came up
    uint8_t slot;
    uint32_t buttons;
};
Press g_press[80];
int g_numPress = 0;
unsigned g_pressVisit = 0;

void PlanSelect() {
    g_rng = (g_randomSelect * 2654435761u) ^ ((uint32_t)(g_done + 1) * 0x9E3779B9u);
    if (!g_rng) g_rng = 1;
    for (int i = 0; i < 8; ++i) Rand(2);
    static const uint32_t kDirs[] = {kDown, kUp, kLeft, kRight};
    g_numPress = 0;
    unsigned t = 50;
    auto add = [&](uint8_t slot, uint32_t b, unsigned gap) {
        g_press[g_numPress++] = {t, slot, b};
        t += gap;
    };
    for (uint8_t slot = 0; slot < 2; ++slot) {
        for (uint32_t n = 2 + Rand(12); n > 0; --n) add(slot, kDirs[Rand(4)], 16);
        add(slot, slot == 0 ? 1 : 3, 40);  // character
        add(slot, slot == 0 ? 1 : 3, 40);  // colour
    }
    t += 60;
    if (g_stageSeed) {
        g_rng = (g_stageSeed * 0x85EBCA6Bu) ^ ((uint32_t)(g_done + 1) * 0xC2B2AE35u) ^ 0x5A5A5A5Au;
        if (!g_rng) g_rng = 1;
        for (int i = 0; i < 8; ++i) Rand(2);
    }
    uint32_t stage = Rand(12);
    for (uint32_t n = stage; n > 0; --n) add(1, kLeft, 16);
    t += 120;
    add(1, 3, 60);
    g_pressVisit = g_modeFrame;
    Log("autotest: random picks for fight %d (seed %u): %d presses, stage %u to the left", g_done + 1, g_randomSelect,
        g_numPress, stage);
}

// True while the planned presses are being made.
bool DriveSelect() {
    if (g_pressVisit != g_modeFrame) PlanSelect();
    unsigned f = g_frame - g_modeFrame;
    uint32_t hold[2] = {0, 0};
    for (int i = 0; i < g_numPress; ++i)
        if (f >= g_press[i].at && f < g_press[i].at + 7) hold[g_press[i].slot] = g_press[i].buttons;
    MacroHold(0, hold[0]);
    MacroHold(1, hold[1]);
    return f < g_press[g_numPress - 1].at + 60;
}

const char* CharName(uint32_t vt) {
    static const struct {
        uint32_t vt;
        const char* name;
    } kNames[] = {{0x5568E4, "ali"}, {0x556D68, "lio"}, {0x5571EC, "mas"}, {0x557670, "sol"}, {0x557AF4, "pia"},
                  {0x557FF8, "gun"}, {0x55847C, "aba"}, {0x559030, "cul"}, {0x5594B4, "hel"}, {0x559938, "isa"},
                  {0x559DBC, "quo"}, {0x55A22C, "lin"}, {0x55A6C4, "bkw"}, {0x55AB48, "emi"}, {0x55AFCC, "kws"},
                  {0x55B450, "nok"}, {0x55B8D4, "sho"}};
    for (const auto& n : kNames)
        if (n.vt == vt) return n.name;
    return nullptr;
}

unsigned g_fightFrame = 0;
bool g_namesLogged = false;
// During a fight: names the characters once; keeps both players mashing after
// netplay has stopped (the other copy is gone), so that the fight still ends.
void DuringFight() {
    ++g_fightFrame;
    uint32_t c[2];
    if (!g_namesLogged && g_fightFrame > 120 && RollbackCharClasses(c) && CharName(c[0]) && CharName(c[1])) {
        g_namesLogged = true;
        Log("autotest: characters %s vs %s", CharName(c[0]), CharName(c[1]));
    }
    if (g_fightFrame > 300 && NetplayEnabled() && !NetplaySessionActive() && g_fightFrame % 6 == 0) {
        static const uint32_t kDirs[] = {0, kDown, kLeft, kRight};
        for (uint8_t slot = 0; slot < 2; ++slot) MacroHold(slot, kDirs[Rand(4)] | (1u << Rand(4)));
    }
}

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
    g_randomSelect = GetPrivateProfileIntW(L"test", L"random_select", 0, ini);
    g_stageSeed = GetPrivateProfileIntW(L"test", L"stage_seed", 0, ini);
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
            g_fightFrame = 0;
            g_namesLogged = false;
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
    if (fight) {
        DuringFight();
        return;
    }
    if (now - g_menuSince > g_menuLimitS * 1000) {
        End("STUCK IN THE MENUS");
        return;
    }
    if (g_randomSelect && mode == kSelectScreen) {
        if (MacroPlaying()) MacroRelease();
        if (DriveSelect()) return;
        MacroPulseConfirm(g_frame);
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
