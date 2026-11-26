#include "proxy.h"

namespace proxy {

bool LoadReal() {
    // GetSystemDirectory returns SysWOW64 for a 32-bit process on 64-bit Windows.
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 12) return false;
    lstrcatW(path, L"\\winmm.dll");

    HMODULE real = LoadLibraryW(path);
    if (!real) return false;

    for (int i = 0; i < g_count; ++i) {
        g_procs[i] = GetProcAddress(real, g_names[i]);
    }
    return true;
}

}  // namespace proxy
