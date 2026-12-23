#pragma once

namespace mod {
// Unattended test run ([test] fights=N, 0 = off; tools\soak.ps1 sets it):
// plays the menu macro at the title screen, presses confirm on the screens
// after each fight until the next one starts, and closes the game after N
// fights. Its log lines start with "autotest:" (the script reads them).
void AutoTestInstall(const wchar_t* iniPath);
void AutoTestOnFrame();  // render thread, once per presented frame, after MacroOnFrame
}  // namespace mod
