#pragma once
#include <stdint.h>

namespace mod {
// Menu macro: record the trip from the title screen into a fight once, then
// replay it (in both game copies at once for the two-copy netplay test).
//
// Recording (Home, focused window only): every input device's state change is
// stored with the game screen it happened on (the current game mode's vtable)
// and how long that screen had been up. Playback (End, any window - both
// copies see the key): an event fires once its screen is current and has been
// up long enough, keeping the recorded spacing between events on the same
// screen, so loading times may vary. While playing, the real devices are read
// but ignored; playback ends with the recording or when a fight starts.
//
// [macro] file = path of the recording (default macro.bin next to game.exe;
// game2 uses ..\game\macro.bin).
void MacroInstall(const wchar_t* iniPath);
void MacroOnFrame(bool focused);  // render thread, once per presented frame
// Input-queue pop hook (determinism.cpp). True if handled (result in *ret).
bool MacroPop(void* queue, void* out, bool* ret);
// Status line for the overlay while recording or playing ("" when idle).
const char* MacroStatus();
// battle.cpp, right after RInput::update: records the object's resulting state.
void MacroAfterInputUpdate(void* rinput);
// For unattended runs (autotest.cpp). Screen = the game mode's vtable RVA.
uint32_t MacroCurrentScreen();
bool MacroPlaying();
bool MacroKnows(uint32_t screen);  // the recording has steps on this screen
// Plays the recording from its first step on `fromScreen` (0 = the start).
bool MacroPlay(uint32_t fromScreen);
// Presses confirm once a second with the recording's own press.
void MacroPulseConfirm(uint32_t frame);
// Holds these buttons on a device slot (0 and 1 are the two players) until changed.
void MacroHold(uint8_t slot, uint32_t buttons);
void MacroRelease();  // real devices again
}  // namespace mod
