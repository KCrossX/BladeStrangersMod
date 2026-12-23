#include "macro.h"

#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "battle.h"
#include "determinism.h"
#include "hooks.h"
#include "log.h"
#include "netplay.h"
#include "pacing.h"
#include "rva.h"

namespace mod {
namespace {

constexpr int kStateBytes = 0x34;
constexpr uint32_t kInputMgrGlobal = 0x5F36D8;  // RInput objects at [mgr + 4 + slot*4]
constexpr unsigned kQueueOffset = 0x1E8;       // RInput's device queue
constexpr int kSlots = 8;
constexpr int kMaxEvents = 8192;

struct Event {
    uint32_t mode;       // game mode vtable RVA when it happened
    uint32_t tInMode;    // frames that mode had been current
    uint32_t t;          // frames since recording started
    uint8_t slot;        // input device slot (manager index)
    uint8_t state[kStateBytes];
};

wchar_t g_path[MAX_PATH];
Event* g_ev = nullptr;
int g_numEv = 0;

enum Mode { kIdle, kRecording, kPlaying, kPulsing } g_state = kIdle;
uint32_t g_frame = 0;        // presented frames (macro clock)
uint32_t g_curMode = 0;      // current game mode vtable RVA
uint32_t g_modeSince = 0;    // frame the current mode began
uint32_t g_recStart = 0;
uint8_t g_last[kSlots][kStateBytes];  // recording: last state per slot
bool g_haveLast[kSlots];

// playback
int g_next = 0;
uint32_t g_lastFired = 0;
uint8_t g_play[kSlots][kStateBytes];  // current replayed state per slot
bool g_playUsed[kSlots];              // slots the recording drives
bool g_playChanged[kSlots];
unsigned g_popsTrue[kSlots], g_popsAll[kSlots];  // recording diagnostics: queue events per slot
uint32_t g_popFrame[kSlots];                      // playback: frame of each device's last handed-out event

uint32_t ModeRva() {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    __try {
        uintptr_t mode = *static_cast<uintptr_t*>(GameRva(rva::kCurrentModeGlobal));
        if (!mode) return 0;
        return (uint32_t)(*reinterpret_cast<uintptr_t*>(mode) - base);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int SlotOfQueue(void* queue) {
    __try {
        uintptr_t mgr = *static_cast<uintptr_t*>(GameRva(kInputMgrGlobal));
        if (!mgr) return -1;
        for (int i = 0; i < kSlots; ++i) {
            uintptr_t in = *reinterpret_cast<uintptr_t*>(mgr + 4 + i * 4);
            if (in && reinterpret_cast<void*>(in + kQueueOffset) == queue) return i;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return -1;
}

bool Save() {
    HANDLE f = CreateFileW(g_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w;
    const char magic[4] = {'B', 'S', 'M', '1'};
    WriteFile(f, magic, 4, &w, nullptr);
    WriteFile(f, &g_numEv, 4, &w, nullptr);
    WriteFile(f, g_ev, (DWORD)(g_numEv * sizeof(Event)), &w, nullptr);
    CloseHandle(f);
    return true;
}

bool Load() {
    HANDLE f = CreateFileW(g_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD r = 0;
    char magic[4] = {};
    int n = 0;
    bool ok = ReadFile(f, magic, 4, &r, nullptr) && r == 4 && memcmp(magic, "BSM1", 4) == 0 &&
              ReadFile(f, &n, 4, &r, nullptr) && r == 4 && n >= 0 && n <= kMaxEvents &&
              ReadFile(f, g_ev, (DWORD)(n * sizeof(Event)), &r, nullptr) && r == n * sizeof(Event);
    CloseHandle(f);
    if (ok) g_numEv = n;
    return ok;
}

void StartRecording() {
    g_numEv = 0;
    memset(g_haveLast, 0, sizeof(g_haveLast));
    g_recStart = g_frame;
    g_state = kRecording;
    Log("macro: RECORDING - play the menus up to the fight; Home again to stop (stops by itself when a fight starts)");
    BeepAsync(1500, 60, 1);
}

void StopRecording(const char* why) {
    g_state = kIdle;
    bool ok = Save();
    Log("macro: recording stopped (%s) - %d input changes, saved to %ls%s", why, g_numEv, g_path,
        ok ? "" : " - SAVE FAILED");
    BeepAsync(1500, 60, 2);
}

void StartPlayback() {
    if (!Load() || g_numEv == 0) {
        Log("macro: nothing to play (%ls missing or empty) - record with Home first", g_path);
        return;
    }
    g_next = 0;
    g_lastFired = g_frame;
    memset(g_play, 0, sizeof(g_play));
    memset(g_playUsed, 0, sizeof(g_playUsed));
    memset(g_playChanged, 0, sizeof(g_playChanged));
    for (int i = 0; i < g_numEv; ++i)
        if (g_ev[i].slot < kSlots) g_playUsed[g_ev[i].slot] = true;
    g_state = kPlaying;
    Log("macro: PLAYING %d input changes from %ls (End again to stop)", g_numEv, g_path);
    BeepAsync(1000, 60, 1);
}

void StopPlayback(const char* why) {
    g_state = kIdle;
    Log("macro: playback stopped (%s) at event %d of %d", why, g_next, g_numEv);
}

// Fires every due event for this frame.
void Advance() {
    while (g_next < g_numEv) {
        const Event& e = g_ev[g_next];
        if (e.mode != g_curMode) return;  // wait for its screen
        if (g_frame - g_modeSince < e.tInMode) return;
        if (g_next > 0) {
            const Event& p = g_ev[g_next - 1];
            if (p.mode == e.mode && g_frame - g_lastFired < e.t - p.t) return;  // keep the recorded spacing
        }
        if (e.slot < kSlots) {
            memcpy(g_play[e.slot], e.state, kStateBytes);
            g_playChanged[e.slot] = true;
        }
        {
            uint32_t b;
            memcpy(&b, e.state, 4);
            Log("macro: step %d - screen %06X +%u, slot %d buttons %08X", g_next + 1, e.mode, g_frame - g_modeSince,
                e.slot, b);
        }
        g_lastFired = g_frame;
        ++g_next;
    }
    StopPlayback("end of the recording");
}

// Hands one press (or its release) to the devices the recording drives.
bool FindPress(uint8_t slot, const Event** down, const Event** up) {
    for (int i = 0; i + 1 < g_numEv; ++i) {
        uint32_t b;
        memcpy(&b, g_ev[i].state, 4);
        if (g_ev[i].slot != slot || b != 3) continue;  // 3 = confirm in the menus
        *down = &g_ev[i];
        for (int k = i + 1; k < g_numEv; ++k)
            if (g_ev[k].slot == slot) {
                *up = &g_ev[k];
                return true;
            }
    }
    return false;
}

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

}  // namespace

// On-screen status text for the overlay ("" when idle).
const char* MacroStatus() {
    static char s[96];
    if (g_state == kRecording)
        wsprintfA(s, "MACRO REC  %d inputs  (Home = stop)", g_numEv);
    else if (g_state == kPlaying)
        wsprintfA(s, "MACRO PLAY  step %d of %d  (End = stop)", g_next, g_numEv);
    else
        return "";
    return s;
}

void MacroInstall(const wchar_t* ini) {
    g_ev = static_cast<Event*>(VirtualAlloc(nullptr, kMaxEvents * sizeof(Event), MEM_COMMIT | MEM_RESERVE,
                                            PAGE_READWRITE));
    wchar_t rel[MAX_PATH];
    GetPrivateProfileStringW(L"macro", L"file", L"macro.bin", rel, MAX_PATH, ini);
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(nullptr, dir, MAX_PATH);
    if (wchar_t* s = wcsrchr(dir, L'\\')) s[1] = 0;
    if (rel[0] && rel[1] == L':')
        lstrcpynW(g_path, rel, MAX_PATH);
    else
        wsprintfW(g_path, L"%s%s", dir, rel);
    Log("macro: Home = record menu inputs (focused window), End = play them (every open copy) - file %ls", g_path);
}

void MacroOnFrame(bool focused) {
    ++g_frame;
    uint32_t m = ModeRva();
    if (m != g_curMode) {
        g_curMode = m;
        g_modeSince = g_frame;
    }
    static bool s_homeWas = false, s_endWas = false;
    bool home = KeyDown(VK_HOME), end = KeyDown(VK_END);
    if (home && !s_homeWas && focused) {
        if (g_state == kRecording)
            StopRecording("Home");
        else if (g_state == kIdle)
            StartRecording();
    }
    if (end && !s_endWas) {  // any window: one press starts every copy
        if (g_state == kPlaying)
            StopPlayback("End");
        else if (g_state == kIdle)
            StartPlayback();
    }
    s_homeWas = home;
    s_endWas = end;
    if (g_state == kRecording && BattleCurrent()) StopRecording("fight started");
    if (g_state == kRecording && (g_frame - g_recStart) % 30 == 0) {  // what each device holds, and its queue traffic
        char line[300] = "";
        __try {
            uintptr_t mgr = *static_cast<uintptr_t*>(GameRva(kInputMgrGlobal));
            for (int i = 0; mgr && i < kSlots; ++i) {
                uintptr_t in = *reinterpret_cast<uintptr_t*>(mgr + 4 + i * 4);
                if (!in) continue;
                wsprintfA(line + lstrlenA(line), " [%d] %08X q%u/%u", i, *reinterpret_cast<uint32_t*>(in + 0x1B4),
                          g_popsTrue[i], g_popsAll[i]);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        Log("macro: rec screen %06X +%u:%s", g_curMode, g_frame - g_modeSince, line);
        memset(g_popsTrue, 0, sizeof(g_popsTrue));
        memset(g_popsAll, 0, sizeof(g_popsAll));
    }
    if (g_state == kPlaying) {
        // A fight before the first step (End pressed mid-fight): wait for the
        // recording's first screen instead of giving up.
        if (BattleCurrent()) {
            if (g_next > 0) StopPlayback("fight started");
        } else {
            Advance();
        }
        if (g_state == kPlaying && g_frame % 60 == 0 && g_next < g_numEv)
            Log("macro: waiting - on screen %06X for %u frames; next step %d wants screen %06X at +%u", g_curMode,
                g_frame - g_modeSince, g_next + 1, g_ev[g_next].mode, g_ev[g_next].tInMode);
    }
}

// Recording source: an input object's state right after RInput::update ran
// (battle.cpp hook), whatever filled it.
void MacroAfterInputUpdate(void* rinput) {
    if (g_state != kRecording) return;
    int slot = SlotOfQueue(static_cast<uint8_t*>(rinput) + kQueueOffset);
    if (slot < 0) return;
    const uint8_t* cur = static_cast<uint8_t*>(rinput) + 0x1B4;
    if (g_numEv < kMaxEvents && (!g_haveLast[slot] || memcmp(g_last[slot], cur, kStateBytes) != 0)) {
        Event& e = g_ev[g_numEv++];
        e.mode = g_curMode;
        e.tInMode = g_frame - g_modeSince;
        e.t = g_frame - g_recStart;
        e.slot = (uint8_t)slot;
        memcpy(e.state, cur, kStateBytes);
        memcpy(g_last[slot], cur, kStateBytes);
        g_haveLast[slot] = true;
        if (g_numEv <= 24) {
            uint32_t b;
            memcpy(&b, cur, 4);
            Log("macro: recorded #%d - screen %06X (+%u frames), device slot %d, buttons %08X", g_numEv, e.mode,
                e.tInMode, slot, b);
        }
    }
}

bool MacroPop(void* queue, void* out, bool* ret) {
    if (g_state == kIdle) return false;
    int slot = SlotOfQueue(queue);
    if (slot < 0) return false;
    if (g_state == kRecording) {
        bool r = DeterminismRealPop(queue, out);
        ++g_popsAll[slot];
        if (r) ++g_popsTrue[slot];
        *ret = r;
        return true;
    }
    // Playing: keep the real queue drained, hand out the recorded state.
    uint8_t scratch[kStateBytes];
    DeterminismRealPop(queue, scratch);
    if (!g_playUsed[slot]) {
        *ret = false;  // a device the recording never touched: no input
        return true;
    }
    // One event per device per frame, like a real queue: a reader that pops
    // until "empty" (one does, every frame) looped forever when every pop
    // returned an event - both games hung at the first replayed frame.
    if (g_popFrame[slot] == g_frame) {
        *ret = false;
        return true;
    }
    g_popFrame[slot] = g_frame;
    memcpy(out, g_play[slot], kStateBytes);
    *ret = true;
    g_playChanged[slot] = false;
    return true;
}

uint32_t MacroCurrentScreen() { return ModeRva(); }
bool MacroPlaying() { return g_state == kPlaying; }
bool MacroKnows(uint32_t screen) {
    if (!g_numEv && !Load()) return false;
    for (int i = 0; i < g_numEv; ++i)
        if (screen && g_ev[i].mode == screen) return true;
    return false;
}

bool MacroPlay(uint32_t fromScreen) {
    if (g_state == kRecording) return false;
    int first = 0;
    if (fromScreen) {
        if (!g_numEv && !Load()) return false;
        while (first < g_numEv && g_ev[first].mode != fromScreen) ++first;
        if (first == g_numEv) return false;
    }
    g_state = kIdle;
    StartPlayback();
    if (g_state != kPlaying) return false;
    g_next = first;
    return true;
}

void MacroPulseConfirm(uint32_t frame) {
    if (g_state == kRecording || g_state == kPlaying) return;
    if (g_state != kPulsing) {
        memset(g_playUsed, 0, sizeof(g_playUsed));
        g_state = kPulsing;
    }
    for (uint8_t slot = 0; slot < kSlots; ++slot) {
        const Event *down, *up;
        if (!FindPress(slot, &down, &up)) continue;
        memcpy(g_play[slot], (frame % 60 < 8 ? down : up)->state, kStateBytes);
        g_playUsed[slot] = true;
    }
}

void MacroHold(uint8_t slot, uint32_t buttons) {
    if (g_state == kRecording || slot >= kSlots) return;
    if (g_state != kPulsing) {
        if (!g_numEv) Load();  // for the neutral states
        memset(g_playUsed, 0, sizeof(g_playUsed));
        g_state = kPulsing;
    }
    memset(g_play[slot], 0, kStateBytes);
    for (int i = 0; i < g_numEv; ++i)
        if (g_ev[i].slot == slot) {
            memcpy(g_play[slot], g_ev[i].state, kStateBytes);
            break;
        }
    memcpy(g_play[slot], &buttons, 4);
    g_playUsed[slot] = true;
}

void MacroRelease() {
    if (g_state == kPlaying || g_state == kPulsing) g_state = kIdle;
}

}  // namespace mod
