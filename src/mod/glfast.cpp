#include "glfast.h"

#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "iat.h"
#include "log.h"

// Cheaper answers to GL state queries the game makes many times per frame.
// Measured with [debug] profile_fight=1 on one replayed fight (2026-11-30):
// every glGetFloatv call asks for GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT (0x84FF),
// a constant of the hardware - 64 calls per frame on the training stage, 108
// on the heaviest stage, ~12.6 us each with the NVIDIA driver (a query waits
// for the driver's own thread): 0.8-1.4 ms of every frame. glGetError: ~20
// calls per frame, ~17 us each.

namespace mod {
namespace {
constexpr unsigned kMaxAniso = 0x84FF;
using GetFv = void(__stdcall*)(unsigned, float*);
using GetErr = unsigned(__stdcall*)();
GetFv g_getFv;
GetErr g_getErr;
bool g_haveAniso = false;
float g_aniso = 0;

void __stdcall Hook_GetFv(unsigned pname, float* p) {
    if (pname == kMaxAniso) {
        if (!g_haveAniso) {
            g_getFv(pname, &g_aniso);
            g_haveAniso = true;
        }
        *p = g_aniso;
        return;
    }
    g_getFv(pname, p);
}

unsigned __stdcall Hook_GetErr() { return 0; }  // GL_NO_ERROR, without asking the driver

// ---- shader location lookups ------------------------------------------------------------------
// With the queries above answered locally, the driver wait moved on to
// glGetAttribLocation (called every frame from 0x2AE7B6 / 0x33DB7D / 0x33DBB2
// with constant names) and glCheckFramebufferStatus (0x2F6BA4). These are
// extension functions: the game keeps their addresses in .data globals filled
// from wglGetProcAddress at GL startup, so the hook swaps those pointers
// (found by the "push name / call / mov [global], eax" pattern) once filled.
// A location stays valid until the program is linked again or deleted.
using GetLoc = int(__stdcall*)(unsigned program, const char* name);
using ProgFn = void(__stdcall*)(unsigned program);
using FboStatus = unsigned(__stdcall*)(unsigned target);
struct Slot {
    const char* name;
    void** slot;  // the game's global holding the function pointer
    void* real;
    void* hook;
};
GetLoc g_getAttrib, g_getUniform;
ProgFn g_link, g_delProg;
FboStatus g_fboStatus;
bool g_cacheLoc = false, g_slotsDone = false;

// Open-addressing table: the game looks up >1000 uniforms over its shaders at
// startup (a 1024-entry list filled up before the per-frame attribute lookups
// got in). A relink or delete clears the whole table - only ~40 happen, at
// startup and loads.
struct LocEntry {
    unsigned program;  // 0 = empty
    int loc;
    uint32_t hash;
    bool uniform;
    char name[48];
};
constexpr int kLocs = 16384;
LocEntry g_locs[kLocs];
int g_numLocs = 0;
unsigned g_locCalls = 0, g_locMisses = 0, g_fboCalls = 0;
unsigned g_forgets = 0;  // programs linked again or deleted
LONGLONG g_fboTicks = 0;

uint32_t Hash(const char* s) {
    uint32_t h = 2166136261u;
    for (; *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

int Lookup(bool uniform, GetLoc real, unsigned program, const char* name) {
    ++g_locCalls;
    uint32_t h = Hash(name);
    uint32_t start = (h ^ (program * 2654435761u) ^ (uniform ? 0x9E3779B9u : 0)) & (kLocs - 1), free = kLocs;
    for (uint32_t k = 0; k < 64; ++k) {
        uint32_t i = (start + k) & (kLocs - 1);
        const LocEntry& e = g_locs[i];
        if (!e.program) {
            free = i;
            break;
        }
        if (e.program == program && e.hash == h && e.uniform == uniform && !strcmp(e.name, name)) return e.loc;
    }
    ++g_locMisses;
    static int s_logged = 0;
    if (s_logged < 40 || g_locMisses % 5000 == 0) {
        ++s_logged;
        Log("render: location lookup miss #%d - %s program %u name \"%.40s\" (cache %d entries, %u forgets)", s_logged,
            uniform ? "uniform" : "attrib", program, name, g_numLocs, g_forgets);
    }
    int loc = real(program, name);
    if (program && free < kLocs && strlen(name) < sizeof(g_locs[0].name)) {
        ++g_numLocs;
        LocEntry& e = g_locs[free];
        e.program = program;
        e.loc = loc;
        e.hash = h;
        e.uniform = uniform;
        strcpy_s(e.name, name);
    }
    return loc;
}
int __stdcall Hook_GetAttrib(unsigned p, const char* n) { return Lookup(false, g_getAttrib, p, n); }
int __stdcall Hook_GetUniform(unsigned p, const char* n) { return Lookup(true, g_getUniform, p, n); }
void Forget(unsigned program) {
    ++g_forgets;
    (void)program;
    if (g_numLocs) memset(g_locs, 0, sizeof(g_locs));
    g_numLocs = 0;
}
void __stdcall Hook_Link(unsigned p) {
    Forget(p);
    g_link(p);
}
void __stdcall Hook_DelProg(unsigned p) {
    Forget(p);
    g_delProg(p);
}
// Framebuffer completeness: ~10-14 checks per frame, ~65 us each (a driver
// round trip). A framebuffer found complete stays complete until an
// attachment changes or it is deleted, so the answer is kept per framebuffer
// (bound one tracked through glBindFramebuffer) and dropped on any of those.
constexpr unsigned kFbComplete = 0x8CD5, kFramebuffer = 0x8D40, kDrawFramebuffer = 0x8CA9;
using BindFb = void(__stdcall*)(unsigned target, unsigned fb);
using FbTex = void(__stdcall*)(unsigned, unsigned, unsigned, unsigned, int);
using FbRb = void(__stdcall*)(unsigned, unsigned, unsigned, unsigned);
using DelFbs = void(__stdcall*)(int n, const unsigned* ids);
BindFb g_bindFb;
FbTex g_fbTex;
FbRb g_fbRb;
DelFbs g_delFbs;
bool g_cacheFbo = false;  // all four tracking hooks in place
bool g_cacheFboWanted = false;  // [render] cache_fbo_status
unsigned g_boundFb = 0, g_fboHits = 0;
constexpr unsigned kFbIds = 4096;
bool g_fbComplete[kFbIds];

void __stdcall Hook_BindFb(unsigned target, unsigned fb) {
    if (target == kFramebuffer || target == kDrawFramebuffer) g_boundFb = fb;
    g_bindFb(target, fb);
}
void ForgetFb(unsigned fb) {
    if (fb < kFbIds) g_fbComplete[fb] = false;
}
void __stdcall Hook_FbTex(unsigned t, unsigned a, unsigned tt, unsigned tex, int level) {
    ForgetFb(g_boundFb);
    g_fbTex(t, a, tt, tex, level);
}
void __stdcall Hook_FbRb(unsigned t, unsigned a, unsigned rt, unsigned rb) {
    ForgetFb(g_boundFb);
    g_fbRb(t, a, rt, rb);
}
void __stdcall Hook_DelFbs(int n, const unsigned* ids) {
    for (int i = 0; i < n; ++i) ForgetFb(ids[i]);
    g_delFbs(n, ids);
}
unsigned __stdcall Hook_FboStatus(unsigned target) {
    ++g_fboCalls;
    bool cacheable = g_cacheFbo && (target == kFramebuffer || target == kDrawFramebuffer) && g_boundFb &&
                     g_boundFb < kFbIds;
    if (cacheable && g_fbComplete[g_boundFb]) {
        ++g_fboHits;
        return kFbComplete;
    }
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    unsigned r = g_fboStatus(target);
    QueryPerformanceCounter(&b);
    g_fboTicks += b.QuadPart - a.QuadPart;
    if (cacheable && r == kFbComplete) g_fbComplete[g_boundFb] = true;
    return r;
}

enum { kSlotAttrib, kSlotUniform, kSlotLink, kSlotDelProg, kSlotFboStatus, kSlotBindFb, kSlotFbTex, kSlotFbRb, kSlotDelFbs };
Slot g_slots[] = {
    {"glGetAttribLocation", nullptr, nullptr, reinterpret_cast<void*>(&Hook_GetAttrib)},
    {"glGetUniformLocation", nullptr, nullptr, reinterpret_cast<void*>(&Hook_GetUniform)},
    {"glLinkProgram", nullptr, nullptr, reinterpret_cast<void*>(&Hook_Link)},
    {"glDeleteProgram", nullptr, nullptr, reinterpret_cast<void*>(&Hook_DelProg)},
    {"glCheckFramebufferStatus", nullptr, nullptr, reinterpret_cast<void*>(&Hook_FboStatus)},
    {"glBindFramebuffer", nullptr, nullptr, reinterpret_cast<void*>(&Hook_BindFb)},
    {"glFramebufferTexture2D", nullptr, nullptr, reinterpret_cast<void*>(&Hook_FbTex)},
    {"glFramebufferRenderbuffer", nullptr, nullptr, reinterpret_cast<void*>(&Hook_FbRb)},
    {"glDeleteFramebuffers", nullptr, nullptr, reinterpret_cast<void*>(&Hook_DelFbs)},
};

// The game.exe global a "push <name>; call ...; mov [global], eax" sequence fills.
void** FindSlot(const char* name) {
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    size_t size = nt->OptionalHeader.SizeOfImage, len = strlen(name) + 1;
    for (size_t s = 1; s + len < size; ++s) {
        if (base[s - 1] != 0 || memcmp(base + s, name, len)) continue;
        uint32_t str = (uint32_t)(uintptr_t)(base + s);
        for (size_t p = 0; p + 24 < size; ++p) {
            if (base[p] != 0x68 || *reinterpret_cast<uint32_t*>(base + p + 1) != str) continue;
            for (size_t q = p + 5; q < p + 24; ++q)
                if (base[q] == 0xA3) {
                    auto g = reinterpret_cast<void**>(*reinterpret_cast<uint32_t*>(base + q + 1));
                    if (reinterpret_cast<BYTE*>(g) > base && reinterpret_cast<BYTE*>(g) < base + size) return g;
                }
        }
    }
    return nullptr;
}

// ---- partial sprite-page uploads ----------------------------------------------------------------
// The characters' sprite pages (1024x2048 / 512x1024, BGRA) are uploaded
// whole with glTexImage2D every time a sprite frame is decoded into one
// (~0.5 per frame, 4.2 / 1.2 ms each). Measured on a replayed fight: the
// sprite covers ~16-25 % of the page, the rest is zero. For a texture this
// code already filled at the same size and format, only the rows from the
// first to the last non-zero row - together with the rows the previous
// upload had there - are sent with glTexSubImage2D. Rows outside both were
// zero before and are zero now, so the texture ends up equal to the buffer.
// Anything else (first upload, other size/format, other uploads into it, a
// savestate load) goes through whole or resets the tracking.
using TexImg = void(__stdcall*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
using TexSub = void(__stdcall*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
using BindTex = void(__stdcall*)(unsigned, unsigned);
using GenDelTex = void(__stdcall*)(int, unsigned*);
TexImg g_pTexImg;
TexSub g_pTexSub;
BindTex g_pBindTex;
GenDelTex g_pGenTex, g_pDelTex;
unsigned g_pBound = 0;
bool g_partialOn = false;  // all five hooks in place
struct PageTex {
    unsigned id;  // 0 = empty slot
    int w, h, ifmt;
    unsigned fmt;
    int y0, y1;  // non-zero rows of what the texture holds; y1 < y0 = none
};
constexpr int kPages = 4096;
PageTex g_pages[kPages];
unsigned g_partialUploads = 0, g_fullUploads = 0, g_skippedUploads = 0;
unsigned long long g_rowsSent = 0, g_rowsWhole = 0;

PageTex* PageFind(unsigned id, bool add) {
    if (!id) return nullptr;
    for (unsigned k = 0, i = (id * 2654435761u) & (kPages - 1); k < 64; ++k, i = (i + 1) & (kPages - 1)) {
        PageTex& p = g_pages[i];
        if (p.id == id) return &p;
        if (!p.id) {
            if (!add) return nullptr;
            p = {id, 0, 0, 0, 0, 0, -1};
            return &p;
        }
    }
    return nullptr;
}
void PageForget(unsigned id) {
    if (PageTex* p = PageFind(id, false)) p->w = 0;  // unknown again: next upload whole
}

bool RowEmpty(const uint32_t* row, int w) {
    auto p = reinterpret_cast<const uint64_t*>(row);
    uint64_t acc = 0;
    for (int i = 0; i < w / 2; ++i) acc |= p[i];
    return acc == 0;
}

void __stdcall Hook_PTexImg(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt,
                            unsigned type, const void* px) {
    PageTex* p = nullptr;
    bool candidate = target == 0x0DE1 && level == 0 && border == 0 && px && w >= 256 && h >= 256 && (w & 1) == 0 &&
                     (fmt == 0x80E1 || fmt == 0x1908) && type == 0x1401;
    if (candidate && g_partialOn) p = PageFind(g_pBound, true);
    if (!p) {
        g_pTexImg(target, level, ifmt, w, h, border, fmt, type, px);
        return;
    }
    // Rows holding the sprite now.
    auto pix = static_cast<const uint32_t*>(px);
    int y0 = 0, y1 = h - 1;
    __try {
        while (y0 < h && RowEmpty(pix + size_t(y0) * w, w)) ++y0;
        while (y1 >= y0 && RowEmpty(pix + size_t(y1) * w, w)) --y1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        p->w = 0;
        g_pTexImg(target, level, ifmt, w, h, border, fmt, type, px);
        return;
    }
    bool known = p->w == w && p->h == h && p->ifmt == ifmt && p->fmt == fmt;
    if (!known) {  // first time (or changed): whole upload, creates the storage
        g_pTexImg(target, level, ifmt, w, h, border, fmt, type, px);
        *p = {g_pBound, w, h, ifmt, fmt, y0, y1};
        ++g_fullUploads;
        return;
    }
    int u0 = y0, u1 = y1;  // with the previous content's rows
    if (p->y1 >= p->y0) {
        if (u1 < u0) u0 = p->y0, u1 = p->y1;
        else u0 = min(u0, p->y0), u1 = max(u1, p->y1);
    }
    g_rowsWhole += h;
    if (u1 >= u0) {
        g_pTexSub(target, 0, 0, u0, w, u1 - u0 + 1, fmt, type, pix + size_t(u0) * w);
        g_rowsSent += u1 - u0 + 1;
        ++g_partialUploads;
    } else {
        ++g_skippedUploads;  // empty before and after: nothing to send
    }
    p->y0 = y0;
    p->y1 = y1;
}
void __stdcall Hook_PTexSub(unsigned target, int level, int x, int y, int w, int h, unsigned fmt, unsigned type,
                            const void* px) {
    if (target == 0x0DE1) PageForget(g_pBound);  // some other change: no longer tracked
    g_pTexSub(target, level, x, y, w, h, fmt, type, px);
}
void __stdcall Hook_PBindTex(unsigned target, unsigned tex) {
    if (target == 0x0DE1) g_pBound = tex;
    g_pBindTex(target, tex);
}
void __stdcall Hook_PGenTex(int n, unsigned* ids) {
    g_pGenTex(n, ids);
    for (int i = 0; i < n; ++i) PageForget(ids[i]);
}
void __stdcall Hook_PDelTex(int n, unsigned* ids) {
    for (int i = 0; i < n; ++i) PageForget(ids[i]);
    g_pDelTex(n, ids);
}
}  // namespace

void GlFastForgetTextures() {
    if (g_partialOn) memset(g_pages, 0, sizeof(g_pages));
}

void GlFastUploadReport(unsigned frames) {
    if (!g_partialOn || !frames || !(g_partialUploads + g_fullUploads + g_skippedUploads)) return;
    Log("render: sprite pages - %u partial uploads (%.1f%% of their rows sent), %u whole (first fill), %u skipped "
        "(empty)",
        g_partialUploads, g_rowsWhole ? 100.0 * g_rowsSent / g_rowsWhole : 0.0, g_fullUploads, g_skippedUploads);
    g_partialUploads = g_fullUploads = g_skippedUploads = 0;
    g_rowsSent = g_rowsWhole = 0;
}

namespace {
void InstallPartialUploads(const wchar_t* ini) {
    if (!GetPrivateProfileIntW(L"render", L"partial_uploads", 1, ini)) {
        Log("render: partial sprite-page uploads off");
        return;
    }
    HMODULE game = GetModuleHandleW(nullptr);
    void* img = HookIat(game, "OPENGL32.dll", "glTexImage2D", reinterpret_cast<void*>(&Hook_PTexImg));
    void* sub = HookIat(game, "OPENGL32.dll", "glTexSubImage2D", reinterpret_cast<void*>(&Hook_PTexSub));
    void* bind = HookIat(game, "OPENGL32.dll", "glBindTexture", reinterpret_cast<void*>(&Hook_PBindTex));
    void* gen = HookIat(game, "OPENGL32.dll", "glGenTextures", reinterpret_cast<void*>(&Hook_PGenTex));
    void* del = HookIat(game, "OPENGL32.dll", "glDeleteTextures", reinterpret_cast<void*>(&Hook_PDelTex));
    g_pTexImg = reinterpret_cast<TexImg>(img);
    g_pTexSub = reinterpret_cast<TexSub>(sub);
    g_pBindTex = reinterpret_cast<BindTex>(bind);
    g_pGenTex = reinterpret_cast<GenDelTex>(gen);
    g_pDelTex = reinterpret_cast<GenDelTex>(del);
    g_partialOn = img && sub && bind && gen && del;
    Log("render: partial sprite-page uploads %s", g_partialOn ? "on" : "NOT installed (a GL import is missing)");
}
}  // namespace


// Render thread, every frame until the game's GL pointers are filled in.
void GlFastOnFrame() {
    if (!g_cacheLoc || g_slotsDone) return;
    static bool searched = false;
    if (!searched) {
        searched = true;
        for (Slot& s : g_slots) {
            __try {
                s.slot = FindSlot(s.name);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                s.slot = nullptr;
            }
        }
    }
    for (const Slot& s : g_slots)
        if (s.slot && !*s.slot) return;  // GL not started yet
    g_slotsDone = true;
    char found[256] = "";
    for (Slot& s : g_slots) {
        if (!s.slot) continue;
        s.real = *s.slot;
        DWORD old;
        if (VirtualProtect(s.slot, 4, PAGE_READWRITE, &old)) *s.slot = s.hook;
        lstrcatA(found, " ");
        lstrcatA(found, s.name);
    }
    g_getAttrib = reinterpret_cast<GetLoc>(g_slots[kSlotAttrib].real);
    g_getUniform = reinterpret_cast<GetLoc>(g_slots[kSlotUniform].real);
    g_link = reinterpret_cast<ProgFn>(g_slots[kSlotLink].real);
    g_delProg = reinterpret_cast<ProgFn>(g_slots[kSlotDelProg].real);
    g_fboStatus = reinterpret_cast<FboStatus>(g_slots[kSlotFboStatus].real);
    g_bindFb = reinterpret_cast<BindFb>(g_slots[kSlotBindFb].real);
    g_fbTex = reinterpret_cast<FbTex>(g_slots[kSlotFbTex].real);
    g_fbRb = reinterpret_cast<FbRb>(g_slots[kSlotFbRb].real);
    g_delFbs = reinterpret_cast<DelFbs>(g_slots[kSlotDelFbs].real);
    g_cacheFbo = g_cacheFboWanted && g_bindFb && g_fbTex && g_fbRb && g_delFbs;
    // A slot not found keeps its null real pointer, but then its hook is not installed either.
    Log("render: shader location lookups cached; framebuffer status %s; hooked:%s",
        g_cacheFbo ? "cached" : "not cached (tracking hooks missing or off)", found);
}

void GlFastReport(unsigned frames) {
    if (!g_slotsDone || !frames) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    Log("render: %u shader location lookups (%.1f per frame), %u asked the driver, %u program links/deletes; %u framebuffer status checks "
        "(%.1f per frame, %u answered from the cache, driver time %.3f ms per frame)",
        g_locCalls, double(g_locCalls) / frames, g_locMisses, g_forgets, g_fboCalls, double(g_fboCalls) / frames,
        g_fboHits,         1000.0 * g_fboTicks / f.QuadPart / frames);
    g_locCalls = g_locMisses = g_fboCalls = g_fboHits = 0;
    g_fboTicks = 0;
}

void GlFastInstall(const wchar_t* ini) {
    g_cacheLoc = GetPrivateProfileIntW(L"render", L"cache_locations", 1, ini) != 0;
    g_cacheFboWanted = GetPrivateProfileIntW(L"render", L"cache_fbo_status", 1, ini) != 0;
    InstallPartialUploads(ini);
    bool cache = GetPrivateProfileIntW(L"render", L"cache_constants", 1, ini) != 0;
    bool noErr = GetPrivateProfileIntW(L"render", L"skip_gl_errors", 1, ini) != 0;
    HMODULE game = GetModuleHandleW(nullptr);
    if (cache)
        g_getFv = reinterpret_cast<GetFv>(HookIat(game, "OPENGL32.dll", "glGetFloatv", reinterpret_cast<void*>(&Hook_GetFv)));
    if (noErr)
        g_getErr = reinterpret_cast<GetErr>(HookIat(game, "OPENGL32.dll", "glGetError", reinterpret_cast<void*>(&Hook_GetErr)));
    Log("render: max-anisotropy query answered from a cached value %s; glGetError skipped %s",
        cache ? (g_getFv ? "(on)" : "(hook failed)") : "(off)", noErr ? (g_getErr ? "(on)" : "(hook failed)") : "(off)");
}
}  // namespace mod
