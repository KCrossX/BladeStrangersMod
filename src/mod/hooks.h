#pragma once
#include <windows.h>
#include <stdint.h>

// Inline hooks on game.exe code via MinHook. Addresses are given as RVAs
// (offsets from the image base) taken from analysis\game.exe.unpacked.exe;
// game.exe is ASLR-relocated, so never use absolute 0x4xxxxx addresses.
namespace mod {

bool HooksInit();

// Address in the running game for an RVA from the unpacked exe.
void* GameRva(uint32_t rva);

// Hooks game.exe at rva. *original receives a trampoline to call through.
// The hook is created and enabled immediately.
bool HookGame(uint32_t rva, void* detour, void** original, const char* name);

template <typename Fn>
bool HookGame(uint32_t rva, Fn detour, Fn* original, const char* name) {
    return HookGame(rva, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original), name);
}

}  // namespace mod
