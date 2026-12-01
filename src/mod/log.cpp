#include "log.h"

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>

namespace mod {
namespace {
HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_console = nullptr;
CRITICAL_SECTION g_lock;
}  // namespace

void LogInit(bool console) {
    InitializeCriticalSection(&g_lock);

    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) lstrcpyW(slash + 1, L"bsmod.log");
    // The previous run's log is kept as bsmod.prev.log (a restart used to
    // overwrite results that were not read yet).
    if (slash) {
        wchar_t prev[MAX_PATH];
        lstrcpyW(prev, path);
        lstrcpyW(prev + (slash + 1 - path), L"bsmod.prev.log");
        MoveFileExW(path, prev, MOVEFILE_REPLACE_EXISTING);
    }
    g_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);

    if (console && AllocConsole()) {
        g_console = GetStdHandle(STD_OUTPUT_HANDLE);
        SetConsoleTitleW(L"bsmod");
    }
}

void Log(const char* fmt, ...) {
    char buf[1024];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute,
                        t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    int m = _vsnprintf_s(buf + n, sizeof(buf) - n - 2, _TRUNCATE, fmt, ap);
    va_end(ap);
    n = (m < 0) ? (int)strlen(buf) : n + m;
    buf[n++] = '\r';
    buf[n++] = '\n';

    EnterCriticalSection(&g_lock);
    DWORD written;
    if (g_file != INVALID_HANDLE_VALUE) WriteFile(g_file, buf, n, &written, nullptr);
    if (g_console) WriteFile(g_console, buf, n, &written, nullptr);
    LeaveCriticalSection(&g_lock);
}


namespace {
bool g_diagOn = false;
}
bool DiagOn() { return g_diagOn; }
void SetDiag(bool on) { g_diagOn = on; }

}  // namespace mod
