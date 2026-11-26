#pragma once
#include <windows.h>

namespace mod {
// Replaces module's import of dll!func with replacement. Returns the previous
// IAT value (the real function) or nullptr if the import was not found.
void* HookIat(HMODULE module, const char* dll, const char* func, void* replacement);
}  // namespace mod
