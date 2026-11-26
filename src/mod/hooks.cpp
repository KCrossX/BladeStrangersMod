#include "hooks.h"

#include <MinHook.h>

#include "log.h"

namespace mod {

bool HooksInit() {
    MH_STATUS s = MH_Initialize();
    Log("MinHook init: %s", MH_StatusToString(s));
    return s == MH_OK;
}

void* GameRva(uint32_t rva) {
    return reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr)) + rva;
}

bool HookGame(uint32_t rva, void* detour, void** original, const char* name) {
    void* target = GameRva(rva);
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK) s = MH_EnableHook(target);
    Log("hook %s @ rva 0x%06X (%p): %s", name, rva, target, MH_StatusToString(s));
    return s == MH_OK;
}

}  // namespace mod
