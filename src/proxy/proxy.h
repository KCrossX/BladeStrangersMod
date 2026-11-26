#pragma once
#include <windows.h>

// Real winmm.dll export table, filled by proxy::LoadReal().
namespace proxy {
extern const char* const g_names[];
extern const int g_count;
extern FARPROC g_procs[];

// Loads %SystemRoot%\SysWOW64 (or System32) winmm.dll and resolves every export.
bool LoadReal();

template <typename Fn>
inline Fn Real(int idx) { return reinterpret_cast<Fn>(g_procs[idx]); }
}  // namespace proxy
