#pragma once

namespace mod {
// Savestate v1 (training-mode quality): snapshot of the game's "Main" heap
// arena (RFixedSizeHeap id 0, 96 MB) plus game.exe's .data/.bss section.
// Must be called between frames on the render thread (from SwapBuffers).
// Reads [savestate] heaps=<ids> from bsmod.ini (default "0" = Main only).
void SaveStateConfigure(const wchar_t* iniPath);
void SaveStateSave();
void SaveStateLoad();
// Render thread, once per frame: drops the savestate when its battle ends.
void SaveStateOnFrame();
// Logs all RFixedSizeHeap instances found on the main thread's stack.
void SaveStateLogHeaps();
}  // namespace mod
