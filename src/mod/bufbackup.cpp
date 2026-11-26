#include "bufbackup.h"

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

#include "gljournal.h"
#include "log.h"

namespace mod {
namespace {

enum : unsigned {
    ARRAY_BUFFER = 0x8892, ARRAY_BUFFER_BINDING = 0x8894, BUFFER_SIZE = 0x8764, BUFFER_USAGE = 0x8765,
};

// target -> its binding query (only targets we can identify)
unsigned BindingFor(unsigned target) {
    switch (target) {
        case 0x8892: return 0x8894;  // ARRAY_BUFFER
        case 0x8893: return 0x8895;  // ELEMENT_ARRAY_BUFFER
        case 0x88EB: return 0x88ED;  // PIXEL_PACK_BUFFER
        case 0x88EC: return 0x88EF;  // PIXEL_UNPACK_BUFFER
        case 0x8A11: return 0x8A28;  // UNIFORM_BUFFER
        case 0x8F36: return 0x8F36;  // COPY_READ_BUFFER (binding enum is the same)
        case 0x8F37: return 0x8F37;  // COPY_WRITE_BUFFER
        default: return 0;
    }
}

using PfnBufferData = void(__stdcall*)(unsigned target, intptr_t size, const void* data, unsigned usage);
using PfnBufferSubData = void(__stdcall*)(unsigned target, intptr_t offset, intptr_t size, const void* data);
using PfnMapBuffer = void*(__stdcall*)(unsigned target, unsigned access);
using PfnMapBufferRange = void*(__stdcall*)(unsigned target, intptr_t offset, intptr_t length, unsigned access);
using PfnGetBufferSubData = void(__stdcall*)(unsigned target, intptr_t offset, intptr_t size, void* data);
using PfnGetBufferParameteriv = void(__stdcall*)(unsigned target, unsigned pname, int* out);
using PfnBindBuffer = void(__stdcall*)(unsigned target, unsigned buf);
using PfnGetIntegerv = void(__stdcall*)(unsigned pname, int* out);

PfnGetBufferSubData g_getSubData = nullptr;
PfnGetBufferParameteriv g_getParam = nullptr;
PfnBindBuffer g_bind = nullptr;
PfnGetIntegerv g_getIntegerv = nullptr;
PfnBufferData g_realBufferData = nullptr;  // for the restore

struct Backup {
    unsigned buf;
    int size;
    unsigned usage;
    void* data;
};
Backup* g_backups = nullptr;
int g_num = 0, g_cap = 0;
size_t g_bytes = 0;

bool Has(unsigned buf) {
    for (int i = 0; i < g_num; ++i) {
        if (g_backups[i].buf == buf) return true;
    }
    return false;
}

void Drop() {
    for (int i = 0; i < g_num; ++i) free(g_backups[i].data);
    g_num = 0;
    g_bytes = 0;
}

// Before the game modifies the buffer bound to `target`.
bool g_enabled = true;  // off during the rollback stress test

void MaybeBackup(unsigned target) {
    if (!g_enabled || !GlJournalActive() || !g_getSubData || !g_getParam || !g_getIntegerv) return;
    unsigned binding = BindingFor(target);
    if (!binding) return;
    int buf = 0;
    g_getIntegerv(binding, &buf);
    if (buf <= 0 || Has((unsigned)buf) || GlJournalBufferCreatedSinceSave((unsigned)buf)) return;
    int size = 0, usage = 0;
    g_getParam(target, BUFFER_SIZE, &size);
    g_getParam(target, BUFFER_USAGE, &usage);
    if (size <= 0) return;  // no storage yet
    void* data = malloc((size_t)size);
    if (!data) return;
    g_getSubData(target, 0, size, data);
    if (g_num == g_cap) {
        g_cap = g_cap ? g_cap * 2 : 32;
        g_backups = static_cast<Backup*>(realloc(g_backups, g_cap * sizeof(Backup)));
    }
    g_backups[g_num++] = {(unsigned)buf, size, (unsigned)usage, data};
    g_bytes += (size_t)size;
}

// ---- hooked entry points (one wrapper per GLEW pointer) -------------------------
struct Hook {
    const char* name;
    void* real;
    void* wrapper;
    int patched;
};
Hook g_hooks[7];

void __stdcall W_BufferData(unsigned t, intptr_t s, const void* d, unsigned u) {
    MaybeBackup(t);
    reinterpret_cast<PfnBufferData>(g_hooks[0].real)(t, s, d, u);
}
void __stdcall W_BufferDataARB(unsigned t, intptr_t s, const void* d, unsigned u) {
    MaybeBackup(t);
    reinterpret_cast<PfnBufferData>(g_hooks[1].real)(t, s, d, u);
}
void __stdcall W_BufferSubData(unsigned t, intptr_t o, intptr_t s, const void* d) {
    MaybeBackup(t);
    reinterpret_cast<PfnBufferSubData>(g_hooks[2].real)(t, o, s, d);
}
void __stdcall W_BufferSubDataARB(unsigned t, intptr_t o, intptr_t s, const void* d) {
    MaybeBackup(t);
    reinterpret_cast<PfnBufferSubData>(g_hooks[3].real)(t, o, s, d);
}
void* __stdcall W_MapBuffer(unsigned t, unsigned a) {
    MaybeBackup(t);
    return reinterpret_cast<PfnMapBuffer>(g_hooks[4].real)(t, a);
}
void* __stdcall W_MapBufferARB(unsigned t, unsigned a) {
    MaybeBackup(t);
    return reinterpret_cast<PfnMapBuffer>(g_hooks[5].real)(t, a);
}
void* __stdcall W_MapBufferRange(unsigned t, intptr_t o, intptr_t l, unsigned a) {
    MaybeBackup(t);
    return reinterpret_cast<PfnMapBufferRange>(g_hooks[6].real)(t, o, l, a);
}

bool g_patched = false;

}  // namespace

void BufBackupOnFrame() {
    if (g_patched) return;
    g_patched = true;
    g_hooks[0] = {"glBufferData", nullptr, reinterpret_cast<void*>(&W_BufferData), 0};
    g_hooks[1] = {"glBufferDataARB", nullptr, reinterpret_cast<void*>(&W_BufferDataARB), 0};
    g_hooks[2] = {"glBufferSubData", nullptr, reinterpret_cast<void*>(&W_BufferSubData), 0};
    g_hooks[3] = {"glBufferSubDataARB", nullptr, reinterpret_cast<void*>(&W_BufferSubDataARB), 0};
    g_hooks[4] = {"glMapBuffer", nullptr, reinterpret_cast<void*>(&W_MapBuffer), 0};
    g_hooks[5] = {"glMapBufferARB", nullptr, reinterpret_cast<void*>(&W_MapBufferARB), 0};
    g_hooks[6] = {"glMapBufferRange", nullptr, reinterpret_cast<void*>(&W_MapBufferRange), 0};

    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    auto gpa = gl ? reinterpret_cast<PROC(WINAPI*)(LPCSTR)>(GetProcAddress(gl, "wglGetProcAddress")) : nullptr;
    if (!gpa) return;
    auto valid = [](PROC p) { return reinterpret_cast<uintptr_t>(p) > 3 && p != reinterpret_cast<PROC>(-1); };
    PROC p;
    if (valid(p = gpa("glGetBufferSubData"))) g_getSubData = reinterpret_cast<PfnGetBufferSubData>(p);
    if (valid(p = gpa("glGetBufferParameteriv"))) g_getParam = reinterpret_cast<PfnGetBufferParameteriv>(p);
    if (valid(p = gpa("glBindBuffer"))) g_bind = reinterpret_cast<PfnBindBuffer>(p);
    g_getIntegerv = reinterpret_cast<PfnGetIntegerv>(GetProcAddress(gl, "glGetIntegerv"));

    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uintptr_t *lo = nullptr, *hi = nullptr;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".data", 6) == 0) {
            lo = reinterpret_cast<uintptr_t*>(base + sec->VirtualAddress);
            hi = reinterpret_cast<uintptr_t*>(base + sec->VirtualAddress + (sec->Misc.VirtualSize & ~3u));
        }
    }
    if (!lo) return;
    char buf[400];
    int n = 0;
    for (Hook& h : g_hooks) {
        PROC addr = gpa(h.name);
        if (!valid(addr)) continue;
        h.real = reinterpret_cast<void*>(addr);
        for (uintptr_t* q = lo; q < hi; ++q) {
            if (*q == reinterpret_cast<uintptr_t>(addr)) {
                *q = reinterpret_cast<uintptr_t>(h.wrapper);
                ++h.patched;
            }
        }
        if (h.patched) n += wsprintfA(buf + n, "%s%s x%d", n ? ", " : "", h.name, h.patched);
    }
    buf[n] = 0;
    g_realBufferData = reinterpret_cast<PfnBufferData>(g_hooks[0].real ? g_hooks[0].real : g_hooks[1].real);
    Log("bufbackup: hooked %s%s", n ? buf : "nothing", g_getSubData ? "" : " (no glGetBufferSubData - disabled)");
}

void BufBackupOnSave() { Drop(); }
void BufBackupEnable(bool on) {
    g_enabled = on;
    if (!on) Drop();
}

void BufBackupOnLoad() {
    if (!g_num || !g_bind || !g_realBufferData) {
        Drop();
        return;
    }
    int bound = 0;
    g_getIntegerv(ARRAY_BUFFER_BINDING, &bound);
    for (int i = 0; i < g_num; ++i) {
        const Backup& b = g_backups[i];
        g_bind(ARRAY_BUFFER, b.buf);
        g_realBufferData(ARRAY_BUFFER, b.size, b.data, b.usage);
    }
    g_bind(ARRAY_BUFFER, (unsigned)bound);
    Log("bufbackup: restored %d buffer(s), %u KB", g_num, (unsigned)(g_bytes / 1024));
    Drop();
}

}  // namespace mod
