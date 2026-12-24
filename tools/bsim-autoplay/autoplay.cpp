// bsim_autoplay.dll: plays the game by itself, to test BSIM and its extensions. For testing only, never for players.
// Goes through the menus with game\macro.bin (recorded with Home in our own mod), picks random characters and
// stages, presses random buttons in fights, and meanwhile:
//   - times the game's drawing with the settings of bsim_drawing.dll switched on and off in turn
//   - freezes the fight now and then, and compares the picture with those settings on and off, pixel by pixel
//   - saves and loads the match through the interface, and checks that the fight then goes the same way again
//   - presses F4 and F3, the rollback stress tests of BSIM's test build
// Everything is in bsrollback.log, on lines with "autoplay:". run.ps1 builds, installs and starts it.
#include <windows.h>

#include <GL/gl.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bsim_extension.h"

namespace {

const BsimCore* g_core = nullptr;

void Say(const char* format, ...) {
    char line[400];
    const int start = snprintf(line, sizeof(line), "autoplay: ");
    va_list args;
    va_start(args, format);
    vsnprintf(line + start, sizeof(line) - size_t(start), format, args);
    va_end(args);
    g_core->log(line);
}

// ---- The game. Offsets from the start of game.exe
constexpr uint32_t kQueuePop = 0x2CA770, kInputManager = 0x5F36D8, kQueueInDevice = 0x1E8;
constexpr uint32_t kMode = 0x5F0878, kBattle = 0x5F08EC, kBattleState = 0x20, kFighting = 0x11;
constexpr uint32_t kApp = 0x5F0860, kDrawTime = 0xAC, kRngB = 0x5E243C, kIatSwapBuffers = 0x44E00C;
constexpr uint32_t kSelectScreen = 0x54422C;

auto Base() -> uintptr_t { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
template <class T>
auto At(uintptr_t address) -> T& { return *reinterpret_cast<T*>(address); }
auto Global(uint32_t rva) -> uint32_t { return At<uint32_t>(Base() + rva); }
auto Screen() -> uint32_t {
    const uint32_t mode = Global(kMode);
    return mode != 0 ? At<uint32_t>(mode) - uint32_t(Base()) : 0;
}
auto Fighting() -> bool {
    const uint32_t battle = Global(kBattle);
    return battle != 0 && At<uint32_t>(battle + kBattleState) == kFighting;
}

uint32_t g_random = 1;
auto Random(uint32_t n) -> uint32_t {
    g_random ^= g_random << 13;
    g_random ^= g_random >> 17;
    g_random ^= g_random << 5;
    return g_random % n;
}

// ---- Buttons: in place of what the devices send, once per tick that is played (not per replay)
constexpr size_t kStateSize = 0x34, kSlots = 8;
constexpr uint32_t kE = 2, kS = 4, kL = 8, kH = 0x10;  // the device's bits, from the table at 0x4A8280
constexpr uint32_t kDown = 0x44000, kUp = 0x22000, kLeft = 0x88000, kRight = 0x110000;
struct Event {
    uint32_t screen, on_screen, time;
    uint8_t slot;
    uint8_t state[kStateSize];
};
std::vector<Event> g_macro;
std::array<std::array<uint8_t, kStateSize>, 2> g_neutral = {}, g_state = {};
std::array<uint32_t, kSlots> g_popped = {};
uint32_t g_now = 0;  // ticks, counted outside of the rollback
uint32_t g_reads = 0;  // moments that the devices are read. In a pause they still are, once per drawn frame

using PopFn = bool(__fastcall*)(void* queue, void*, void* out);
PopFn g_real_pop = nullptr;
bool __fastcall PopHook(void* queue, void*, void* out) {
    uint8_t ignored[kStateSize];
    g_real_pop(queue, nullptr, ignored);
    const uint32_t manager = Global(kInputManager);
    for (uint32_t slot = 0; manager != 0 && slot < 2; ++slot) {
        const uint32_t device = At<uint32_t>(manager + 4 + slot * 4);
        if (device != 0 && device + kQueueInDevice == uint32_t(reinterpret_cast<uintptr_t>(queue)) && g_popped[slot] != g_reads) {
            g_popped[slot] = g_reads;
            memcpy(out, g_state[slot].data(), kStateSize);
            return true;
        }
    }
    return false;
}
void Hold(uint32_t slot, uint32_t buttons) {
    g_state[slot] = g_neutral[slot];
    memcpy(g_state[slot].data(), &buttons, 4);
}

auto ReadMacro() -> bool {
    FILE* file = fopen("macro.bin", "rb");
    if (file == nullptr) { return false; }
    char magic[4];
    int count = 0;
    bool good = fread(magic, 1, 4, file) == 4 && memcmp(magic, "BSM1", 4) == 0 && fread(&count, 4, 1, file) == 1 &&
                count > 0 && count < 10000;
    if (good) {
        g_macro.resize(size_t(count));
        good = fread(g_macro.data(), sizeof(Event), g_macro.size(), file) == g_macro.size();
    }
    fclose(file);
    for (uint32_t slot = 0; slot < 2; ++slot) {
        for (const Event& event : g_macro) {
            if (event.slot == slot) { memcpy(g_neutral[slot].data(), event.state, kStateSize); break; }
        }
        Hold(slot, 0);
    }
    return good;
}

// ---- Menus
uint32_t g_screen = 0, g_screen_since = 0, g_seed = 1, g_fight = 0;
size_t g_step = 0;
bool g_stepping = false;
uint32_t g_step_time = 0;
struct Press { uint32_t at, slot, buttons; };
std::vector<Press> g_presses;

void PlanSelect() {
    g_random = (g_seed * 2654435761u) ^ ((g_fight + 1) * 0x9E3779B9u);
    if (g_random == 0) { g_random = 1; }
    for (int i = 0; i < 8; ++i) { Random(2); }
    static constexpr uint32_t kDirections[] = {kDown, kUp, kLeft, kRight};
    g_presses.clear();
    uint32_t time = 50;
    const auto add = [&](uint32_t slot, uint32_t buttons, uint32_t gap) {
        g_presses.push_back({time, slot, buttons});
        time += gap;
    };
    for (uint32_t slot = 0; slot < 2; ++slot) {
        for (uint32_t n = 2 + Random(12); n > 0; --n) { add(slot, kDirections[Random(4)], 16); }
        add(slot, slot == 0 ? 1 : 3, 40);  // character
        add(slot, slot == 0 ? 1 : 3, 40);  // color
    }
    time += 60;
    const uint32_t stage = Random(12);
    for (uint32_t n = stage; n > 0; --n) { add(1, kLeft, 16); }
    time += 120;
    add(1, 3, 60);
    Say("fight %u: random picks, stage %u to the left", g_fight + 1, stage);
}

void Confirm(uint32_t time) {
    const bool down = time % 60 < 8;
    Hold(0, down ? 1 : 0);
    Hold(1, down ? 3 : 0);
}

uint32_t g_training = 0;  // how often to press down in the main menu to get to training mode. 0: play versus fights
constexpr uint32_t kMainMenu = 0x544478, kTrainingStart = 0x544334;
void SaveNextPicture();
void MainMenuToTraining(uint32_t time);
void Menus() {
    const uint32_t screen = Screen(), time = g_now - g_screen_since;
    if (screen != g_screen) {
        Say("screen %06X -> %06X", g_screen, screen);
        g_screen = screen;
        g_screen_since = g_now;
        g_stepping = false;
        if (screen == kSelectScreen) { PlanSelect(); }
        return;
    }
    if (screen == kSelectScreen) {
        if (time > g_presses.back().at + 60) { Confirm(time); return; }
        Hold(0, 0);
        Hold(1, 0);
        for (const Press& press : g_presses) {
            if (time >= press.at && time < press.at + 7) { Hold(press.slot, press.buttons); }
        }
        return;
    }
    if (g_training != 0 && screen == kMainMenu) { MainMenuToTraining(time); return; }
    if (g_training != 0 && screen == kTrainingStart) {  // picks a side for the second device, and goes on
        const uint32_t part = time % 240;
        Hold(0, 0);
        Hold(1, part >= 60 && part < 70 ? kLeft : part >= 130 && part < 140 ? 3 : 0);
        if (time == 110 || time == 200) { SaveNextPicture(); }
        return;
    }
    if (time == 31) {
        g_step = 0;
        while (g_step < g_macro.size() && g_macro[g_step].screen != screen) { ++g_step; }
        g_stepping = g_step < g_macro.size();
        g_step_time = g_now;
    }
    if (time <= 31 && g_macro.empty() == false) { Hold(0, 0); Hold(1, 0); if (!g_stepping) { return; } }
    if (!g_stepping) { Confirm(time); return; }
    while (g_step < g_macro.size() && g_macro[g_step].screen == screen) {
        const Event& event = g_macro[g_step];
        const uint32_t gap = g_step > 0 && g_macro[g_step - 1].screen == screen ? event.time - g_macro[g_step - 1].time : 0;
        if (time < event.on_screen || g_now - g_step_time < gap) { return; }
        if (event.slot < 2) { memcpy(g_state[event.slot].data(), event.state, kStateSize); }
        g_step_time = g_now;
        ++g_step;
    }
    g_stepping = false;
}

// ---- The settings of bsim_drawing.dll. It is found by its own struct, so it doesn't need anything for tests.
void(__cdecl* g_set[2])(int32_t) = {};
enum Mode { kOff, kAnswers, kNoErrorChecks, kModes };
constexpr const char* kModeNames[kModes] = {"off", "faster drawing", "and no error checks"};
void SetMode(int mode) {
    if (g_set[0] == nullptr) { return; }
    g_set[0](mode >= kAnswers);
    g_set[1](mode >= kNoErrorChecks);
}
void FindDrawing() {
    const auto dll = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"bsim_drawing.dll"));
    if (dll == 0) { Say("bsim_drawing.dll isn't loaded, so only the rest is tested"); return; }
    const auto& nt = At<IMAGE_NT_HEADERS32>(dll + At<uint32_t>(dll + 0x3C));
    const auto* section = IMAGE_FIRST_SECTION(&nt);
    const uint32_t end = uint32_t(dll) + nt.OptionalHeader.SizeOfImage;
    for (int i = 0; i < nt.FileHeader.NumberOfSections; ++i, ++section) {
        if ((section->Characteristics & IMAGE_SCN_MEM_WRITE) == 0) { continue; }
        const uintptr_t start = dll + section->VirtualAddress;
        for (uint32_t at = 0; at + sizeof(BsimExtension) <= section->Misc.VirtualSize; at += 4) {
            const auto& found = At<BsimExtension>(start + at);
            const auto tab = uint32_t(reinterpret_cast<uintptr_t>(found.tab));
            if (found.size == sizeof(BsimExtension) && found.working == 1 && found.setting_count == 2 && tab > dll &&
                tab < end && strcmp(found.tab, "Drawing") == 0) {
                g_set[0] = found.settings[0].set;
                g_set[1] = found.settings[1].set;
                Say("found the settings of bsim_drawing.dll");
                return;
            }
        }
    }
    Say("FAILED: the settings of bsim_drawing.dll weren't found");
}

// ---- Drawing times: the game's own measurement of each frame, in us
std::array<std::vector<float>, kModes> g_times;
auto Median(std::vector<float> values) -> double {
    if (values.empty()) { return 0; }
    std::nth_element(values.begin(), values.begin() + long(values.size() / 2), values.end());
    return values[values.size() / 2] / 1000.0;
}
void ReportTimes() {
    for (int mode = 0; mode < kModes; ++mode) {
        Say("fight %u drawing time, %s: median %.2f ms of %u frames", g_fight, kModeNames[mode], Median(g_times[size_t(mode)]),
            unsigned(g_times[size_t(mode)].size()));
        g_times[size_t(mode)].clear();
    }
}

// ---- Pictures, before the mod draws its own menu and numbers over them
using SwapFn = BOOL(WINAPI*)(HDC);
SwapFn g_real_swap = nullptr;
std::vector<uint8_t>* g_picture = nullptr;  // where the next frame goes
int g_width = 0, g_height = 0;
void OverlayDone(HDC dc);
void AfterDrill();
BOOL WINAPI SwapHook(HDC dc) {
    OverlayDone(dc);
    if (g_picture != nullptr) {
        RECT area = {};
        GetClientRect(WindowFromDC(dc), &area);
        g_width = int(area.right);
        g_height = int(area.bottom);
        g_picture->resize(size_t(g_width) * size_t(g_height) * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadBuffer(GL_BACK);
        glReadPixels(0, 0, g_width, g_height, GL_RGBA, GL_UNSIGNED_BYTE, g_picture->data());
        g_picture = nullptr;
    }
    AfterDrill();
    return g_real_swap(dc);
}
auto Differences(const std::vector<uint8_t>& left, const std::vector<uint8_t>& right) -> int {
    if (left.size() != right.size()) { return -1; }
    int count = 0;
    for (size_t i = 0; i < left.size(); i += 4) { count += memcmp(&left[i], &right[i], 3) != 0; }
    return count;
}
void SavePicture(const char* name, const std::vector<uint8_t>& pixels) {
    FILE* file = fopen(name, "wb");
    if (file == nullptr) { return; }
    fprintf(file, "P6 %d %d 255\n", g_width, g_height);
    for (int y = g_height; y-- > 0;) {
        for (int x = 0; x < g_width; ++x) { fwrite(&pixels[size_t(y * g_width + x) * 4], 1, 3, file); }
    }
    fclose(file);
}
// The same frozen moment: off, off again (what changes by itself), then each setting.
constexpr int kShots = 4, kShotTicks = 6;
constexpr int kShotModes[kShots] = {kOff, kOff, kAnswers, kNoErrorChecks};
std::array<std::vector<uint8_t>, kShots> g_shots;
int g_frozen = -1;
int g_compared = 0, g_same = 0, g_unsteady = 0, g_different = 0, g_flat = 0;
std::vector<uint8_t> g_last_moment;  // another moment has to give another picture, or this test sees nothing
int g_moments_same = 0;
void Freeze() {
    const int shot = g_frozen / kShotTicks, step = g_frozen % kShotTicks;
    if (shot < kShots) {
        if (step == 0) { SetMode(kShotModes[shot]); }
        if (step == 3) { g_picture = &g_shots[size_t(shot)]; }
        ++g_frozen;
        return;
    }
    g_frozen = -1;
    const auto& first = g_shots[0];
    bool flat = true;
    for (size_t i = 4; i < first.size() && flat; i += 4) { flat = memcmp(&first[i], first.data(), 3) == 0; }
    const int by_itself = Differences(first, g_shots[1]);
    const int answers = Differences(first, g_shots[2]), no_checks = Differences(first, g_shots[3]);
    ++g_compared;
    if (Differences(first, g_last_moment) == 0) { ++g_moments_same; }
    g_last_moment = first;
    if (flat || first.empty()) { ++g_flat; }
    else if (by_itself != 0) { ++g_unsteady; }
    else if (answers == 0 && no_checks == 0) { ++g_same; }
    else { ++g_different; }
    if (by_itself != 0 || answers != 0 || no_checks != 0) {
        Say("picture %d: pixels that differ: %d by itself, %d with faster drawing, %d without error checks", g_compared, by_itself, answers, no_checks);
    }
    if (g_compared == 1 || (by_itself == 0 && (answers != 0 || no_checks != 0) && g_different <= 3)) {
        for (int i = 0; i < kShots; ++i) {
            char name[60];
            snprintf(name, sizeof(name), "autoplay-%d-%d.ppm", g_compared, i);
            SavePicture(name, g_shots[size_t(i)]);
        }
    }
}

// ---- Saving and loading through the interface: the same buttons again have to give the same random numbers
constexpr int kReplayTicks = 90;
int g_replay = -1;
std::array<std::array<uint32_t, 2>, kReplayTicks> g_held;
// What has to come out the same: the random numbers, and where the fighters are, with their health and so on.
struct Sample {
    std::array<uint32_t, 4> random = {};
    std::array<std::array<uint8_t, 12>, 2> position = {};
    std::array<std::array<uint8_t, 10>, 2> gauges = {};
    bool found = false;
    auto operator==(const Sample&) const -> bool = default;
};
std::array<Sample, kReplayTicks> g_samples;
int g_replays = 0, g_refused = 0;
// Every third time, a third run presses other buttons. That has to come out different, or this test sees nothing.
int g_controls = 0, g_controls_seen = 0;
int g_run = 0;  // 0 records, 1 the same buttons, 2 other buttons

// The state of the two devices, before their queue. The interface doesn't promise to load it: a button that was
// held before the load can count as held already. So the odd replays put it back, as a player's own test would have to,
// and the even ones don't, and the log says how each came out.
constexpr size_t kDeviceSize = 0x1E8;
std::array<std::array<uint8_t, kDeviceSize>, 2> g_devices;
int g_plain = 0, g_plain_same = 0, g_put_back = 0, g_put_back_same = 0, g_device_differed = 0;
bool g_this_differed = false;
auto Device(uint32_t slot) -> uint8_t* { return &At<uint8_t>(At<uint32_t>(Global(kInputManager) + 4 + slot * 4)); }
auto PutsBack() -> bool { return g_replays % 2 == 0; }

auto TakeSample() -> Sample {
    Sample sample;
    memcpy(sample.random.data(), &At<uint8_t>(Base() + kRngB + 4), sizeof(sample.random));
    const uint32_t app = Global(kApp), battle = app != 0 ? At<uint32_t>(app + 0x9E4) : 0;
    for (uint32_t player = 0; battle != 0 && player < 2; ++player) {
        const uint32_t slot = At<uint32_t>(battle + 0x4EA8 * player + 0x9968) & 0xFFF;
        const uint32_t fighter = slot != 0 && slot <= 1024 ? Global(0x5F1538 + 4 * (slot - 1)) : 0;
        if (fighter == 0) { return sample; }
        memcpy(sample.position[player].data(), &At<uint8_t>(fighter + 0x5C), 12);
        memcpy(sample.gauges[player].data(), &At<uint8_t>(fighter + 0x1BDA), 10);
    }
    sample.found = battle != 0;
    return sample;
}

auto Mash() -> uint32_t {
    static constexpr uint32_t kDirections[] = {0, kDown, kLeft, kRight, kUp, kDown | kLeft, kDown | kRight};
    return kDirections[Random(7)] | (Random(3) != 0 ? 2u << Random(4) : 0);
}
void BeforeReplayTick() {
    if (g_replay == 0) {
        const BsimSaveResult result = g_run != 0 ? g_core->load_match() : g_core->save_match();
        if (result != BsimSaveResult::kDone) {
            Say("%s was refused: %d", g_run != 0 ? "load_match" : "save_match", int(result));
            ++g_refused;
            g_replay = -1;
            return;
        }
    }
    if (g_replay == 0) {
        g_this_differed = false;
        for (uint32_t slot = 0; slot < 2; ++slot) {
            if (g_run == 0) {
                memcpy(g_devices[slot].data(), Device(slot), kDeviceSize);
            } else {
                g_this_differed = g_this_differed || memcmp(g_devices[slot].data(), Device(slot), kDeviceSize) != 0;
                if (PutsBack()) { memcpy(Device(slot), g_devices[slot].data(), kDeviceSize); }
            }
        }
    }
    auto& held = g_held[size_t(g_replay)];
    if (g_run == 0) { held = g_replay % 5 == 0 ? std::array{Mash(), Mash()} : g_held[size_t(g_replay - 1)]; }
    Hold(0, g_run == 2 ? kLeft : held[0]);
    Hold(1, g_run == 2 ? kRight : held[1]);
}
void NextRun(bool different) {
    if (g_run == 1) {
        g_device_differed += g_this_differed ? 1 : 0;
        if (PutsBack()) {
            ++g_put_back;
            g_put_back_same += different ? 0 : 1;
        } else {
            ++g_plain;
            g_plain_same += different ? 0 : 1;
        }
        ++g_replays;
    } else if (g_run == 2) {
        ++g_controls;
        g_controls_seen += different ? 1 : 0;
    }
    const bool more = g_run == 0 || (g_run == 1 && g_replays % 3 == 1);
    g_run = more ? g_run + 1 : 0;
    g_replay = more ? 0 : -1;
}
void AfterReplayTick() {
    const Sample now = TakeSample();
    Sample& expected = g_samples[size_t(g_replay)];
    if (g_run == 0) {
        expected = now;
        if (!now.found) { Say("FAILED: the fighters weren't found"); }
    } else if (now != expected) {
        if (g_run == 1) {
            Say("replay %d (devices %s): DIFFERENT from tick %d on: random numbers %d, positions %d, gauges %d", g_replays + 1, PutsBack() ? "put back" : "left alone", g_replay,
                now.random != expected.random, now.position != expected.position, now.gauges != expected.gauges);
        }
        NextRun(true);
        return;
    }
    if (++g_replay == kReplayTicks) { NextRun(false); }
}

// ---- The keys of BSIM's test build: its rollback asks Windows, and gets the answer from here
int g_key = 0;
SHORT WINAPI KeyState(int key) { return key == g_key ? SHORT(0x8000) : SHORT(0); }
auto PatchImport(uintptr_t dll, const char* wanted, void* replacement) -> bool {
    const auto& nt = At<IMAGE_NT_HEADERS32>(dll + At<uint32_t>(dll + 0x3C));
    const auto* library = &At<IMAGE_IMPORT_DESCRIPTOR>(dll + nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; library->Name != 0; ++library) {
        for (uint32_t i = 0;; ++i) {
            const uint32_t name = At<uint32_t>(dll + library->OriginalFirstThunk + i * 4);
            if (name == 0) { break; }
            if ((name >> 31) != 0 || strcmp(&At<char>(dll + name + 2), wanted) != 0) { continue; }
            auto& slot = At<void*>(dll + library->FirstThunk + i * 4);
            DWORD old;
            VirtualProtect(&slot, 4, PAGE_READWRITE, &old);
            slot = replacement;
            VirtualProtect(&slot, 4, old, &old);
            return true;
        }
    }
    return false;
}

// ---- Training mode, with bsim_training.dll: its keys, and pictures of what it draws
constexpr uint32_t kFighterClock = 0x30;  // 16 bits, goes up by 1 in every tick
constexpr uint32_t kDrillStart = 200, kDrillSave = 680, kDrillLoads = 2, kDrillLength = 240;
void MainMenuToTraining(uint32_t time) {
    constexpr uint32_t kFirst = 60, kEach = 16, kHeld = 6;
    const uint32_t step = time < kFirst ? g_training + 1 : (time - kFirst) / kEach;
    const bool down = time >= kFirst && (time - kFirst) % kEach < kHeld;
    Hold(0, 0);
    Hold(1, down && step < g_training ? kDown : down && step == g_training ? 3 : 0);
}
auto Fighter(uint32_t player) -> uint32_t {
    const uint32_t app = Global(kApp), battle = app != 0 ? At<uint32_t>(app + 0x9E4) : 0;
    if (battle == 0) { return 0; }
    const uint32_t slot = At<uint32_t>(battle + 0x4EA8 * player + 0x9968) & 0xFFF;
    return slot != 0 && slot <= 1024 ? Global(0x5F1538 + 4 * (slot - 1)) : 0;
}
HWND g_window = nullptr;
HWND WINAPI OurWindow() { return g_window; }
auto Clock() -> uint16_t { return At<uint16_t>(Fighter(0) + kFighterClock); }

double g_overlay_time = 0;
uint32_t g_overlay_frames = 0;
LARGE_INTEGER g_overlay_start = {};
SwapFn g_training_swap = nullptr;
BOOL WINAPI TimedSwap(HDC dc) {
    glFinish();
    QueryPerformanceCounter(&g_overlay_start);
    return g_training_swap(dc);  // it draws, and then calls our SwapHook
}
void OverlayDone(HDC dc) {
    g_window = WindowFromDC(dc);
    if (g_overlay_start.QuadPart == 0) { return; }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    g_overlay_time += double(now.QuadPart - g_overlay_start.QuadPart) * 1000 / double(frequency.QuadPart);
    ++g_overlay_frames;
    g_overlay_start = {};
}

std::vector<uint8_t> g_drill_picture;
int g_drill_pictures = 0, g_drill_same = 0, g_drill_different = 0;
std::array<Sample, kDrillLength> g_drill_samples;
bool g_drill_failed = false;
void DrillFrameDone();
void DrillCheck(bool right, const char* what) {
    Say("%s: %s", right ? "right" : "FAILED", what);
    g_drill_failed = g_drill_failed || !right;
}
// Buttons for a moment of the drill. The same clock gives the same ones, so they repeat after going back.
auto DrillButtons(uint32_t time) -> uint32_t {
    if (time < 60) { return kRight; }
    static constexpr uint32_t kMoves[] = {kL, kE, kDown | kL, kS, kRight | kL, kH, kDown | kH, kE | kS};
    const uint32_t part = (time - 60) / 60;
    return (time - 60) % 60 < 4 ? kMoves[part % 8] : 0;
}
// The keyboard and controllers themselves, whose keys the fight also looks at.
constexpr uint32_t kKeysHeld = 0x3E7, kKeysReleased = 0x585, kUnusedKey = 0xCE;
template <class F>
void ForEachKeys(F&& f) {
    const uint32_t manager = Global(kInputManager);
    for (uint32_t kind = 0; kind < 7; ++kind) {
        const uint32_t list = manager + 0x60 + kind * 12;
        for (uint32_t entry = At<uint32_t>(list); entry != At<uint32_t>(list + 4); entry += 4) {
            const uint32_t item = At<uint32_t>(entry);
            if (item != 0 && At<uint32_t>(item + 12) != 0) { f(At<uint32_t>(item + 12)); }
        }
    }
}
uint32_t g_after_buttons = 0;
bool g_key_reached_tick = false;
auto Attacking() -> bool {
    const uint32_t action = At<uint16_t>(Fighter(0) + 0x1C22);
    return action >= 33 && action <= 353;
}
auto Gauge() -> int { return At<uint16_t>(Fighter(0) + 0x1BE0); }
// Buttons that change during a pause.
void AfterDrillButtons(int frame) {
    static int gauge = 0;
    const auto hold = [&](int from, uint32_t buttons) { if (frame == from) { g_after_buttons = buttons; } };
    hold(240, kL);
    if (frame == 249) { DrillCheck(!Attacking(), "nothing yet"); }
    if (frame == 310) { DrillCheck(Attacking(), "button held during the pause"); }
    if (frame == 399) { DrillCheck(!Attacking(), "the move is over, button still held"); }
    hold(420, 0);
    hold(430, kL);
    if (frame == 425) { ForEachKeys([](uint32_t keys) { At<uint8_t>(keys + kKeysHeld + kUnusedKey) = 1; }); g_key_reached_tick = false; }
    if (frame == 500) {
        DrillCheck(Attacking(), "button pressed again during the pause");
        DrillCheck(g_key_reached_tick, "change of a key during the pause");
        g_after_buttons = 0;
    }
    hold(620, kL);
    hold(630, 0);
    if (frame == 700) { DrillCheck(!Attacking(), "button let go before the next frame does nothing"); gauge = Gauge(); }
    hold(710, kH | kE | kS);
    if (frame == 780) { DrillCheck(Gauge() == gauge - 1000, "super held during the pause"); }
    if (frame > 215) {
        ++g_reads;
        Hold(0, g_after_buttons);
        g_state[1] = g_state[0];
    }
}
// Pause, two single frames, and on. Once per drawn frame, because a pause also stops our ticks.
int g_after_drill = 0;
bool g_after_drill_done = false;
void AfterDrill() {
    static uint16_t paused = 0;
    DrillFrameDone();
    if (g_after_drill_done) { g_key = g_key == 0 ? VK_HOME : 0; }  // so that the pause can't stop the end
    if (g_after_drill == 0 || g_after_drill_done) { return; }
    const int frame = g_after_drill++;
    constexpr int kHeld = 4;
    const auto press = [&](int from, int key) { if (frame >= from && frame < from + kHeld) { g_key = key; } };
    g_key = 0;
    press(9, VK_HOME);
    press(60, VK_END);
    press(90, VK_END);
    press(130, VK_HOME);
    press(170, VK_PRIOR);
    press(190, VK_NEXT);
    if (frame == 25) { paused = Clock(); }
    if (frame == 59) { DrillCheck(Clock() == paused, "stands still while paused"); }
    if (frame == 89) { DrillCheck(uint16_t(Clock() - paused) == 1, "one frame ahead"); }
    if (frame == 129) { DrillCheck(uint16_t(Clock() - paused) == 2, "two frames ahead"); }
    if (frame == 169) { DrillCheck(uint16_t(Clock() - paused) > 20, "goes on after the pause"); }
    if (frame == 40 || frame == 120 || frame == 185 || frame == 205) { g_picture = &g_drill_picture; }
    for (const int home : {220, 320, 400, 510, 600}) { press(home, VK_HOME); }
    for (const int first : {250, 440, 640, 720}) {
        for (int step = 0; step < 3; ++step) { press(first + step * 20, VK_END); }
    }
    AfterDrillButtons(frame);
    if (frame == 785) { g_after_drill_done = true; }
    // Another tick has to run for the end.
    if (frame >= 781) { g_key = VK_END; }
}
auto FreezeLeft() -> int {
    int left = 0;
    for (uint32_t player = 0; player < 2; ++player) {
        const uint32_t fighter = Fighter(player);
        for (const uint32_t timer : {0x32, 0x36, 0x3A}) { left = std::max(left, fighter != 0 ? int(At<int16_t>(fighter + timer)) : 0); }
    }
    return left;
}
// Tries buttons together until the scene freezes for a super, and takes pictures of the meter there.
bool g_find_freeze = false;
bool FindFreeze(uint32_t time, void(__cdecl* run_tick)()) {
    constexpr uint32_t kEach = 75, kWalk = 150, kAfter = 420;
    static constexpr uint32_t kButtons[] = {kH | kE | kS, kL | kE | kS, kL | kH, kH | kS, kH | kE, kL | kS, kL | kE, kH};  // the first is the usual super
    static constexpr uint32_t kWith[] = {0, kDown, kRight, kLeft};
    static uint32_t found = 0;
    const uint32_t part = (time - std::min(time, kWalk)) / kEach, count = 8 * 4;
    const uint32_t buttons = kButtons[part / 4 % 8] | kWith[part % 4];
    const bool press = time >= kWalk && found == 0 && (time - kWalk) % kEach < 4;
    Hold(0, time < kWalk ? kRight : press ? buttons : 0);
    g_state[1] = g_state[0];
    run_tick();
    const int left = FreezeLeft();
    static int last_left = 0;
    if ((left > 0) != (last_left > 0)) { Say("tick %u: freeze %d -> %d", unsigned(time), last_left, left); }
    last_left = left;
    static uint32_t last_action = 0;
    const uint32_t action = At<uint16_t>(Fighter(0) + 0x1C22);
    if (action != last_action || (press && (time - kWalk) % kEach == 0)) {
        const auto* gauges = &At<uint16_t>(Fighter(0) + 0x1BDA);
        Say("tick %u: buttons %X, action %u -> %u, gauges %u %u %u %u %u", unsigned(time), unsigned(press ? buttons : 0), unsigned(last_action), unsigned(action), gauges[0], gauges[1], gauges[2], gauges[3], gauges[4]);
    }
    last_action = action;
    if (found == 0 && left > 0) {
        found = time;
        Say("tick %u: buttons %X freeze the scene for %d ticks, action %u", unsigned(time), unsigned(buttons), left, unsigned(At<uint16_t>(Fighter(0) + 0x1C22)));
    }
    if (found != 0 && (left == 40 || time == found + 110 || time == found + 230 || time == found + 330 || time == found + 430 || time == found + 500)) { g_picture = &g_drill_picture; }
    if (found == 0 && part < count) { return false; }
    if (found != 0 && time < found + 90 + kAfter) { return false; }
    DrillCheck(found != 0, "a scene freeze");
    return true;
}
bool Drill(uint32_t time, void(__cdecl* run_tick)()) {
    if (g_find_freeze) { return FindFreeze(time, run_tick); }
    static uint32_t loads = 0, last_action = 0;
    if (time == 1) {
        const auto dll = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"bsim_training.dll"));
        DrillCheck(dll != 0 && PatchImport(dll, "GetAsyncKeyState", reinterpret_cast<void*>(&KeyState)) &&
                       PatchImport(dll, "GetForegroundWindow", reinterpret_cast<void*>(&OurWindow)), "test keys");
        auto& swap = At<SwapFn>(Base() + kIatSwapBuffers);
        DWORD old;
        VirtualProtect(&swap, 4, PAGE_READWRITE, &old);
        g_training_swap = swap;
        swap = &TimedSwap;
        VirtualProtect(&swap, 4, old, &old);
        Say("fight of kind %u", unsigned(At<uint32_t>(At<uint32_t>(Global(kApp) + 0x9E4) + 0x18768)));
    }
    if (g_after_drill == 0) { g_key = 0; }
    const uint32_t end = kDrillSave + (kDrillLoads + 1) * kDrillLength;
    uint32_t moment = time;
    if (time >= kDrillSave && time < end) {
        moment = (time - kDrillSave) % kDrillLength;
        if (moment == 0) { g_key = time == kDrillSave ? VK_INSERT : VK_DELETE; loads += time == kDrillSave ? 0 : 1; }
        // Different buttons in the last tick, so that a held one could be mistaken for a new one.
        Hold(0, moment == kDrillLength - 1 ? 1 : DrillButtons(moment + 60));
        g_state[1] = g_state[0];  // whichever device plays
    } else if (time < end) {
        Hold(0, DrillButtons(time - std::min(time, kDrillStart)));
        g_state[1] = g_state[0];
    } else {
        g_after_drill = std::max(g_after_drill, 1);  // the rest is in AfterDrill
        Hold(0, time < end + 6 ? 1 : g_after_buttons);
        ForEachKeys([](uint32_t keys) { g_key_reached_tick = g_key_reached_tick || At<uint8_t>(keys + kKeysReleased + kUnusedKey) != 0; });
        g_state[1] = g_state[0];
        if (g_after_drill_done) {
            Say("replays: %u loads, %d samples the same, %d different", unsigned(loads), g_drill_same, g_drill_different);
            DrillCheck(loads == kDrillLoads && g_drill_same == int(kDrillLoads * (kDrillLength - 1)) && g_drill_different == 0, "same fight after loading");
            Say("drawing the overlay: %.3f ms on average, %u frames", g_overlay_time / std::max(g_overlay_frames, 1u), unsigned(g_overlay_frames));
            return true;
        }
    }
    // In versus, the second player walks back, which blocks, and the first one follows.
    if (At<uint32_t>(At<uint32_t>(Global(kApp) + 0x9E4) + 0x18768) != 7 && time < end) {
        uint32_t buttons = 0;
        memcpy(&buttons, g_state[0].data(), 4);
        Hold(1, buttons == 0 || time < kDrillStart ? kRight : buttons);  // the macro put this one on the left
        Hold(0, kRight);
    }
    const int freeze = FreezeLeft();
    if (freeze == 88 || freeze == 40) { Say("tick %u: scene freeze, %d left", unsigned(time), freeze); }
    if (freeze == 40) { g_picture = &g_drill_picture; }
    // A picture in every phase of the moves.
    const uint32_t fighter = Fighter(0);
    const uint32_t action = fighter != 0 ? At<uint16_t>(fighter + 0x1C22) : 0;
    const uint32_t frame = fighter != 0 ? At<uint16_t>(fighter + 0x262E) : 0;
    if (time > kDrillStart && time < kDrillSave && action > 35 && frame % 4 == 3 && g_drill_pictures < 40) { g_picture = &g_drill_picture; }
    if (action != last_action) { Say("tick %u: action %u -> %u", unsigned(time), unsigned(last_action), unsigned(action)); }
    last_action = action;
    static uint32_t last_other = 0;
    const uint32_t other = Fighter(1) != 0 ? At<uint16_t>(Fighter(1) + 0x1C22) : 0;
    if (other != last_other) { Say("tick %u: other one %u -> %u, health %u", unsigned(time), unsigned(last_other), unsigned(other), unsigned(At<uint16_t>(Fighter(1) + 0x1BDA))); }
    last_other = other;
    run_tick();
    if (time >= kDrillSave && time < end && moment != 0) {  // the key works in the tick after it
        const Sample now = TakeSample();
        Sample& expected = g_drill_samples[moment];
        if (time < kDrillSave + kDrillLength) { expected = now; }
        else if (now == expected) { ++g_drill_same; }
        else { ++g_drill_different; }
    }
    return false;
}
void SaveNextPicture() { g_picture = &g_drill_picture; }
void DrillFrameDone() {
    if (g_drill_picture.empty()) { return; }
    char name[60];
    snprintf(name, sizeof(name), "autoplay-t%02d.ppm", g_drill_pictures++);
    SavePicture(name, g_drill_picture);
    g_drill_picture.clear();
}

// ---- The plan of a fight
uint32_t g_fights = 2, g_fight_ticks = 2400, g_in_fight = 0, g_replay_every = 540;
bool g_stress = false, g_ended = false;
uint32_t g_stress_step = 0, g_stress_since = 0;
uint32_t g_menu_since = 0, g_end_at = 0;

BOOL CALLBACK CloseOurs(HWND window, LPARAM) {
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    if (process == GetCurrentProcessId() && IsWindowVisible(window)) { PostMessageW(window, WM_CLOSE, 0, 0); }
    return TRUE;
}
void End(const char* why) {
    if (g_ended) { return; }
    g_ended = true;
    g_end_at = g_now;
    Say("pictures: %d compared, %d the same, %d DIFFERENT, %d changed by themselves, %d empty", g_compared, g_same, g_different, g_unsteady, g_flat);
    Say("controls: %d of %d replays with other buttons came out different; %d moments looked like the one before", g_controls_seen, g_controls, g_moments_same);
    Say("save and load: %d replays, %d the same, %d refused", g_put_back, g_put_back_same, g_refused);
    Say("save and load without putting the devices back: %d replays, %d the same. After %d of all %d loads, the devices had changed",
        g_plain, g_plain_same, g_device_differed, g_replays);
    Say("%s after %u fights", why, g_fight);
}

void __cdecl AroundTick(uintptr_t /*app*/, void(__cdecl* run_tick)()) {
    ++g_now;
    ++g_reads;
    if (g_now == 1) {
        FindDrawing();
        const auto rollback = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"bsim_rollback.dll"));
        if (g_stress && (rollback == 0 || !PatchImport(rollback, "GetAsyncKeyState", reinterpret_cast<void*>(&KeyState)))) {
            Say("FAILED: no test keys. Is this the test build?");
            g_stress = false;
        }
    }
    if (g_ended) {
        if (g_now == g_end_at + 120) { EnumWindows(&CloseOurs, 0); }
        if (g_now == g_end_at + 600) { TerminateProcess(GetCurrentProcess(), 0); }
        run_tick();
        return;
    }
    if (g_training != 0) { DrillFrameDone(); }
    const bool fighting = Fighting();
    if (Global(kBattle) == 0) {
        if (g_in_fight != 0) {
            ReportTimes();
            g_in_fight = 0;
            g_replay = -1;
            g_frozen = -1;
            g_menu_since = g_now;
            if (g_fight >= g_fights) { End("DONE"); }
        }
        Menus();
        if (g_now - g_menu_since > 60 * (g_training != 0 ? 70 : 150)) { End("FAILED: stuck in the menus"); }
        run_tick();
        return;
    }
    if (!fighting) {  // intro, round end, results
        g_replay = -1;
        g_frozen = -1;
        Confirm(g_now);
        run_tick();
        return;
    }
    if (g_in_fight == 0) {
        ++g_fight;
        Say("fight %u of %u begins", g_fight, g_fights);
        g_menu_since = g_now;
    }
    const uint32_t time = ++g_in_fight;
    if (g_training != 0) {
        if (Drill(time, run_tick)) { End(g_drill_failed ? "FAILED" : "DONE"); }
        return;
    }
    if (g_frozen >= 0) {
        Freeze();
        if (g_frozen >= 0) { return; }  // no tick: the fight stands still
    }
    // F4, then F3. While one runs, the match can't be saved, which says when it is done: the last part of F4 waits
    // for the next round. Nothing else meanwhile.
    if (g_stress && g_stress_step < 4 && time >= 600 && g_replay < 0) {
        SetMode(kAnswers);
        const uint32_t waited = g_now - g_stress_since;
        if (g_stress_step % 2 == 0) {
            g_key = g_stress_step == 0 ? VK_F4 : VK_F3;
            ++g_stress_step;
            g_stress_since = g_now;
        } else if (waited == 10) {
            g_key = 0;
        } else if (waited > 60 && waited % 60 == 0 && g_core->save_match() != BsimSaveResult::kNotNow) {
            Say("%s is done after %u ticks", g_stress_step == 1 ? "F4" : "F3", unsigned(waited));
            ++g_stress_step;
        }
        if (time % 5 == 0) { Hold(0, Mash()); Hold(1, Mash()); }
        run_tick();
        return;
    }
    if (g_replay >= 0) {
        BeforeReplayTick();
        run_tick();
        if (g_replay >= 0) { AfterReplayTick(); }
        return;
    }
    // Drawing times: 60 ticks with each setting in turn, without the first ones after a change.
    const uint32_t part = time % 60;
    const int mode = int(time / 60 % kModes);
    if (part == 0) { SetMode(mode); }
    if (part > 8) {
        if (const uint32_t app = Global(kApp); app != 0) { g_times[size_t(mode)].push_back(At<float>(app + kDrawTime)); }
    }
    if (time % 540 == 539) { g_frozen = 0; }
    if (time % g_replay_every == 300 % g_replay_every) { g_replay = 0; g_run = 0; }
    if (time % 5 == 0) { Hold(0, Mash()); Hold(1, Mash()); }
    if (time > g_fight_ticks && g_fight >= g_fights && g_replay < 0) {
        ReportTimes();
        End("DONE");
    }
    run_tick();
}

auto __cdecl SetActive(int32_t active) -> int32_t {
    auto& swap = At<SwapFn>(Base() + kIatSwapBuffers);
    DWORD old;
    VirtualProtect(&swap, 4, PAGE_READWRITE, &old);
    if (active != 0) { g_real_swap = swap; swap = &SwapHook; } else { swap = g_real_swap; }
    VirtualProtect(&swap, 4, old, &old);
    auto* detour = reinterpret_cast<void*>(&PopHook);
    return active != 0 ? g_core->hook(kQueuePop, detour, reinterpret_cast<void**>(&g_real_pop), "autoplay (buttons)")
                       : g_core->unhook(kQueuePop, detour);
}

BsimExtension g_extension = {};

}  // namespace

extern "C" __declspec(dllexport) constexpr BsimDeclaration BsimExtensionDeclaration = {
    .size = sizeof(BsimDeclaration),
    .interface_version = kBsimInterface,
    .network_version = 0,
    .gameplay = BsimGameplay::kOffline,  // it freezes the game and loads
    .switching = BsimSwitching::kAnytime,
    .id = BsimText<kBsimIdSize>("autoplay"),
    .version = BsimText<kBsimVersionSize>("1.0"),
};

extern "C" __declspec(dllexport) auto __cdecl BsimLoad(const BsimCore* core) -> const BsimExtension* {
    g_core = core;
    const auto option = [](const wchar_t* name, int standard) {
        return uint32_t(GetPrivateProfileIntW(L"extension.autoplay", name, standard, g_core->ini_path));
    };
    g_fights = option(L"fights", 2);
    g_seed = option(L"seed", 1);
    g_stress = option(L"stress", 0) != 0;
    g_training = option(L"training", 0);
    g_find_freeze = option(L"find_freeze", 0) != 0;
    g_fight_ticks = option(L"fight_ticks", 2400);
    g_replay_every = std::max(option(L"replay_every", 540), 200u);
    g_extension.size = sizeof(g_extension);
    g_extension.working = ReadMacro() ? 1 : 0;
    if (g_extension.working == 0) { Say("FAILED: no macro.bin next to game.exe"); }
    g_extension.set_active = &SetActive;
    g_extension.around_tick = &AroundTick;
    return &g_extension;
}
