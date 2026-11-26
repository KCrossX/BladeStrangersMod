#include "texbackup.h"

#include <windows.h>
#include <stdlib.h>

#include "gljournal.h"
#include "iat.h"
#include "log.h"

namespace mod {
namespace {

// ---- GL constants and entry points --------------------------------------------
constexpr unsigned GL_TEXTURE_2D = 0x0DE1;
constexpr unsigned GL_TEXTURE_BINDING_2D = 0x8069;
constexpr unsigned GL_TEXTURE_WIDTH = 0x1000;
constexpr unsigned GL_TEXTURE_HEIGHT = 0x1001;
constexpr unsigned GL_TEXTURE_INTERNAL_FORMAT = 0x1003;
constexpr unsigned GL_UNPACK_ROW_LENGTH = 0x0CF2, GL_UNPACK_SKIP_ROWS = 0x0CF3, GL_UNPACK_SKIP_PIXELS = 0x0CF4,
                   GL_UNPACK_ALIGNMENT = 0x0CF5, GL_PACK_ROW_LENGTH = 0x0D02, GL_PACK_SKIP_ROWS = 0x0D03,
                   GL_PACK_SKIP_PIXELS = 0x0D04, GL_PACK_ALIGNMENT = 0x0D05;
constexpr unsigned GL_PIXEL_PACK_BUFFER = 0x88EB, GL_PIXEL_UNPACK_BUFFER = 0x88EC,
                   GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED, GL_PIXEL_UNPACK_BUFFER_BINDING = 0x88EF;

using PfnTexImage2D = void(__stdcall*)(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt,
                                       unsigned type, const void* px);
using PfnTexSubImage2D = void(__stdcall*)(unsigned target, int level, int x, int y, int w, int h, unsigned fmt,
                                          unsigned type, const void* px);
using PfnGetIntegerv = void(__stdcall*)(unsigned pname, int* out);
using PfnPixelStorei = void(__stdcall*)(unsigned pname, int v);
using PfnBindTexture = void(__stdcall*)(unsigned target, unsigned tex);
using PfnGetTexImage = void(__stdcall*)(unsigned target, int level, unsigned fmt, unsigned type, void* px);
using PfnGetTexLevelParameteriv = void(__stdcall*)(unsigned target, int level, unsigned pname, int* out);
using PfnBindBuffer = void(__stdcall*)(unsigned target, unsigned buf);

bool g_enabled = true;  // off during the rollback stress test (per-frame readbacks are too slow)
PfnTexImage2D g_texImage = nullptr;
PfnTexSubImage2D g_texSubImage = nullptr;
PfnGetIntegerv g_getIntegerv = nullptr;
PfnPixelStorei g_pixelStorei = nullptr;
PfnBindTexture g_bindTexture = nullptr;
PfnGetTexImage g_getTexImage = nullptr;
PfnGetTexLevelParameteriv g_getTexLevel = nullptr;
PfnBindBuffer g_bindBuffer = nullptr;
bool g_glLoaded = false;

void LoadGl() {
    g_glLoaded = true;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) return;
    g_getIntegerv = reinterpret_cast<PfnGetIntegerv>(GetProcAddress(gl, "glGetIntegerv"));
    g_pixelStorei = reinterpret_cast<PfnPixelStorei>(GetProcAddress(gl, "glPixelStorei"));
    g_bindTexture = reinterpret_cast<PfnBindTexture>(GetProcAddress(gl, "glBindTexture"));
    g_getTexImage = reinterpret_cast<PfnGetTexImage>(GetProcAddress(gl, "glGetTexImage"));
    g_getTexLevel = reinterpret_cast<PfnGetTexLevelParameteriv>(GetProcAddress(gl, "glGetTexLevelParameteriv"));
    using PfnGpa = PROC(WINAPI*)(LPCSTR);
    auto gpa = reinterpret_cast<PfnGpa>(GetProcAddress(gl, "wglGetProcAddress"));
    if (gpa) g_bindBuffer = reinterpret_cast<PfnBindBuffer>(gpa("glBindBuffer"));
}

int BytesPerPixel(unsigned fmt, unsigned type) {
    int comps;
    switch (fmt) {
        case 0x1906: /*ALPHA*/ case 0x1909: /*LUMINANCE*/ case 0x1903: /*RED*/ comps = 1; break;
        case 0x190A: /*LUMINANCE_ALPHA*/ case 0x8227: /*RG*/ comps = 2; break;
        case 0x1907: /*RGB*/ case 0x80E0: /*BGR*/ comps = 3; break;
        case 0x1908: /*RGBA*/ case 0x80E1: /*BGRA*/ comps = 4; break;
        default: return 0;
    }
    switch (type) {
        case 0x1401: /*UNSIGNED_BYTE*/ return comps;
        case 0x8033: case 0x8034: case 0x8363: case 0x8365: case 0x8366: return 2;  // packed 16-bit
        case 0x8367: case 0x8368: return 4;                                          // packed 32-bit
        case 0x1406: /*FLOAT*/ return comps * 4;
        default: return 0;
    }
}

// ---- backups ----------------------------------------------------------------------
struct Backup {
    unsigned tex;
    int w, h, ifmt;
    unsigned fmt, type;
    void* data;
};
Backup* g_backups = nullptr;
int g_numBackups = 0, g_capBackups = 0;
size_t g_backupBytes = 0;

bool HasBackup(unsigned tex) {
    for (int i = 0; i < g_numBackups; ++i) {
        if (g_backups[i].tex == tex) return true;
    }
    return false;
}

void DropBackups() {
    for (int i = 0; i < g_numBackups; ++i) free(g_backups[i].data);
    g_numBackups = 0;
    g_backupBytes = 0;
}

// Pixel-store state the game may have set; neutralized around our transfers.
struct PixelStore {
    int v[8];
    int packBuf, unpackBuf;
};
const unsigned kStore[8] = {GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS, GL_UNPACK_ALIGNMENT,
                            GL_PACK_ROW_LENGTH,   GL_PACK_SKIP_ROWS,   GL_PACK_SKIP_PIXELS,   GL_PACK_ALIGNMENT};

void PushPixelStore(PixelStore* s) {
    for (int i = 0; i < 8; ++i) {
        s->v[i] = 0;
        g_getIntegerv(kStore[i], &s->v[i]);
        g_pixelStorei(kStore[i], (kStore[i] == GL_UNPACK_ALIGNMENT || kStore[i] == GL_PACK_ALIGNMENT) ? 1 : 0);
    }
    s->packBuf = s->unpackBuf = 0;
    if (g_bindBuffer) {
        g_getIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &s->packBuf);
        g_getIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &s->unpackBuf);
        if (s->packBuf) g_bindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        if (s->unpackBuf) g_bindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
}

void PopPixelStore(const PixelStore& s) {
    for (int i = 0; i < 8; ++i) g_pixelStorei(kStore[i], s.v[i]);
    if (g_bindBuffer) {
        if (s.packBuf) g_bindBuffer(GL_PIXEL_PACK_BUFFER, s.packBuf);
        if (s.unpackBuf) g_bindBuffer(GL_PIXEL_UNPACK_BUFFER, s.unpackBuf);
    }
}

// Called just before the game modifies the texture currently bound to
// GL_TEXTURE_2D, using the game's own format/type for the readback.
void MaybeBackup(unsigned target, int level, unsigned fmt, unsigned type) {
    if (!g_enabled || !GlJournalActive() || target != GL_TEXTURE_2D || level != 0) return;
    if (!g_glLoaded) LoadGl();
    if (!g_getIntegerv || !g_getTexImage || !g_getTexLevel || !g_pixelStorei) return;
    int tex = 0;
    g_getIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    if (tex <= 0 || HasBackup((unsigned)tex) || GlJournalTextureCreatedSinceSave((unsigned)tex)) return;
    int w = 0, h = 0, ifmt = 0;
    g_getTexLevel(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
    g_getTexLevel(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
    g_getTexLevel(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
    int bpp = BytesPerPixel(fmt, type);
    if (w <= 0 || h <= 0 || bpp == 0) return;  // no storage yet, or a format we don't handle
    size_t bytes = size_t(w) * h * bpp;
    void* data = malloc(bytes);
    if (!data) return;
    PixelStore ps;
    PushPixelStore(&ps);
    g_getTexImage(GL_TEXTURE_2D, 0, fmt, type, data);
    PopPixelStore(ps);
    if (g_numBackups == g_capBackups) {
        g_capBackups = g_capBackups ? g_capBackups * 2 : 16;
        g_backups = static_cast<Backup*>(realloc(g_backups, g_capBackups * sizeof(Backup)));
    }
    g_backups[g_numBackups++] = {(unsigned)tex, w, h, ifmt, fmt, type, data};
    g_backupBytes += bytes;
}

void __stdcall Hook_TexImage2D(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt,
                               unsigned type, const void* px) {
    MaybeBackup(target, level, fmt, type);
    g_texImage(target, level, ifmt, w, h, border, fmt, type, px);
}

void __stdcall Hook_TexSubImage2D(unsigned target, int level, int x, int y, int w, int h, unsigned fmt,
                                  unsigned type, const void* px) {
    MaybeBackup(target, level, fmt, type);
    g_texSubImage(target, level, x, y, w, h, fmt, type, px);
}

}  // namespace

void TexBackupInstall() {
    HMODULE game = GetModuleHandleW(nullptr);
    g_texImage = reinterpret_cast<PfnTexImage2D>(
        HookIat(game, "OPENGL32.dll", "glTexImage2D", reinterpret_cast<void*>(&Hook_TexImage2D)));
    g_texSubImage = reinterpret_cast<PfnTexSubImage2D>(
        HookIat(game, "OPENGL32.dll", "glTexSubImage2D", reinterpret_cast<void*>(&Hook_TexSubImage2D)));
    Log("texbackup: glTexImage2D %s, glTexSubImage2D %s", g_texImage ? "hooked" : "missing",
        g_texSubImage ? "hooked" : "missing");
}

void TexBackupOnSave() { DropBackups(); }
void TexBackupEnable(bool on) {
    g_enabled = on;
    if (!on) DropBackups();
}

void TexBackupOnLoad() {
    if (!g_numBackups) return;
    int bound = 0;
    g_getIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    PixelStore ps;
    PushPixelStore(&ps);
    for (int i = 0; i < g_numBackups; ++i) {
        const Backup& b = g_backups[i];
        g_bindTexture(GL_TEXTURE_2D, b.tex);
        g_texImage(GL_TEXTURE_2D, 0, b.ifmt, b.w, b.h, 0, b.fmt, b.type, b.data);
    }
    PopPixelStore(ps);
    g_bindTexture(GL_TEXTURE_2D, (unsigned)bound);
    Log("texbackup: restored %d texture(s), %u KB", g_numBackups, (unsigned)(g_backupBytes / 1024));
    DropBackups();
}

}  // namespace mod
