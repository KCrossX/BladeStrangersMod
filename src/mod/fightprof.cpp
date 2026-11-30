#include "fightprof.h"

#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <intrin.h>

#include "iat.h"
#include "log.h"

namespace mod {
namespace {

bool g_on = false;
volatile LONG g_waiting = 0;
DWORD g_tid = 0;
uintptr_t g_base = 0;
constexpr uintptr_t kImageSize = 0x45A000;
constexpr uint32_t kOutside = 0xFFFFFF;  // leaf outside game.exe

// Samples of the frame in progress (the sampler fills, the frame end drains).
constexpr int kMaxFrameSamples = 128, kMaxStack = 24;
struct Sample {
    uint32_t leaf;          // game.exe RVA, or kOutside
    uintptr_t module;       // allocation base of the leaf outside game.exe
    uint8_t n;
    uint32_t stack[kMaxStack];  // game.exe return addresses (unique)
};
Sample g_frame[kMaxFrameSamples];
int g_numFrame = 0;
CRITICAL_SECTION g_lock;

struct Slot {
    uintptr_t key;
    uint32_t count;
};
constexpr int kSlots = 8192;
struct Table {
    Slot leaf[kSlots], incl[kSlots], mod[256], outCaller[kSlots];
    uint32_t samples, frames;
};
Table g_all, g_slow;
bool g_inFight = false;

void Add(Slot* t, int size, uintptr_t key) {
    for (uint32_t i = (uint32_t)(key * 2654435761u) & (size - 1), guard = 0; guard < (uint32_t)size;
         i = (i + 1) & (size - 1), ++guard) {
        if (t[i].key == key) {
            ++t[i].count;
            return;
        }
        if (!t[i].key) {
            t[i].key = key;
            t[i].count = 1;
            return;
        }
    }
}

void Merge(Table& t, int frames) {
    for (int s = 0; s < g_numFrame; ++s) {
        const Sample& x = g_frame[s];
        Add(t.leaf, kSlots, x.leaf);
        if (x.leaf == kOutside) Add(t.mod, 256, x.module ? x.module : 1);
        if (x.leaf == kOutside && x.n) Add(t.outCaller, kSlots, x.stack[0]);
        for (int k = 0; k < x.n; ++k) Add(t.incl, kSlots, x.stack[k]);
    }
    t.samples += g_numFrame;
    t.frames += frames;
}

void Top(const Slot* t, int size, int n, const char* what, uint32_t samples, bool modules) {
    Log("  %s:", what);
    static bool used[kSlots];
    memset(used, 0, sizeof(used));
    for (int k = 0; k < n; ++k) {
        int best = -1;
        for (int i = 0; i < size; ++i)
            if (t[i].key && !used[i] && (best < 0 || t[i].count > t[best].count)) best = i;
        if (best < 0 || 100.0 * t[best].count / samples < 0.5) break;
        used[best] = true;
        if (modules) {
            char name[MAX_PATH] = "?";
            if (t[best].key > 1) {
                GetModuleFileNameA(reinterpret_cast<HMODULE>(t[best].key), name, MAX_PATH);
                if (char* s = strrchr(name, '\\')) memmove(name, s + 1, strlen(s));
            }
            Log("    %-24s %5.1f%%", t[best].key == 1 ? "(no module: JIT/heap)" : name,
                100.0 * t[best].count / samples);
        } else {
            Log("    %06X  %5.1f%%", (unsigned)t[best].key, 100.0 * t[best].count / samples);
        }
    }
}

void Report(const Table& t, const char* which, unsigned stageKb) {
    if (!t.samples) return;
    Log("fight profile (stage music %u KB), %s: %u samples over %u frames (~%.1f samples per frame)", stageKb, which,
        t.samples, t.frames, t.frames ? double(t.samples) / t.frames : 0.0);
    Top(t.leaf, kSlots, 25, "where the thread was (game.exe RVA; FFFFFF = outside game.exe)", t.samples, false);
    Top(t.mod, 256, 10, "outside game.exe, by module", t.samples, true);
    Top(t.outCaller, kSlots, 15, "outside game.exe, by the innermost game.exe return address (who called out)", t.samples, false);
    Top(t.incl, kSlots, 40, "game functions on the stack (inclusive: calls made from here)", t.samples, false);
}

DWORD WINAPI Sampler(void*) {
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_tid);
    if (!h) return 0;
    for (;;) {
        Sleep(1);
        if (!g_inFight || g_waiting) continue;
        if (SuspendThread(h) == (DWORD)-1) break;
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL;
        Sample x;
        x.n = 0;
        x.module = 0;
        bool ok = GetThreadContext(h, &c) && !g_waiting;
        if (ok) {
            if (c.Eip >= g_base && c.Eip < g_base + kImageSize) {
                x.leaf = (uint32_t)(c.Eip - g_base);
            } else {
                x.leaf = kOutside;
                MEMORY_BASIC_INFORMATION mi;
                if (VirtualQuery(reinterpret_cast<void*>(c.Eip), &mi, sizeof(mi)) && mi.Type == MEM_IMAGE)
                    x.module = reinterpret_cast<uintptr_t>(mi.AllocationBase);
            }
            __try {
                auto sp = reinterpret_cast<const uintptr_t*>(c.Esp);
                for (int i = 0; i < 0x1000 && x.n < kMaxStack; ++i) {
                    uintptr_t a = sp[i];
                    if (a < g_base + 0x1000 || a >= g_base + kImageSize) continue;
                    auto b = reinterpret_cast<const BYTE*>(a);
                    bool call = b[-5] == 0xE8 || (b[-6] == 0xFF && (b[-5] & 0x38) == 0x10) ||
                                (b[-2] == 0xFF && (b[-1] & 0x38) == 0x10) || (b[-3] == 0xFF && (b[-2] & 0x38) == 0x10);
                    if (!call) continue;
                    uint32_t r = (uint32_t)(a - g_base);
                    bool dup = false;
                    for (int k = 0; k < x.n && !dup; ++k) dup = x.stack[k] == r;
                    if (!dup) x.stack[x.n++] = r;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        ResumeThread(h);
        if (!ok) continue;
        EnterCriticalSection(&g_lock);
        if (g_numFrame < kMaxFrameSamples) g_frame[g_numFrame++] = x;
        LeaveCriticalSection(&g_lock);
    }
    CloseHandle(h);
    return 0;
}

}  // namespace

void FightProfInit(bool on) {
    g_on = on;
    if (!on) return;
    InitializeCriticalSection(&g_lock);
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    Log("fight profile: on ([debug] profile_fight=1) - samples the game thread during fights, ~1000 per second");
}

void FightProfSetWaiting(bool waiting) {
    if (g_on) InterlockedExchange(&g_waiting, waiting ? 1 : 0);
}

void FightProfFrameEnd(double intervalMs, bool inBattle, unsigned stageKb) {
    if (!g_on) return;
    if (!g_tid) {
        g_tid = GetCurrentThreadId();
        CloseHandle(CreateThread(nullptr, 0, Sampler, nullptr, 0, nullptr));
    }
    if (inBattle && !g_inFight) {
        memset(&g_all, 0, sizeof(g_all));
        memset(&g_slow, 0, sizeof(g_slow));
    } else if (!inBattle && g_inFight) {
        Report(g_all, "all frames", stageKb);
        Report(g_slow, "frames over 20 ms only", stageKb);
        FightProfGlReport(g_all.frames);
    }
    EnterCriticalSection(&g_lock);
    if (g_inFight && inBattle && intervalMs > 0) {
        Merge(g_all, 1);
        if (intervalMs > 20.0) Merge(g_slow, 1);
    }
    g_numFrame = 0;
    LeaveCriticalSection(&g_lock);
    g_inFight = inBattle;
    FightProfGlSetCounting(inBattle);
}

}  // namespace mod

// ---- GL call probe (profile_fight=1) ------------------------------------------------------------
// The sampler found the game thread spending 14-22 % of its working time in
// glGetFloatv (a state query: with a threaded driver it waits for the
// driver's own thread) and much of slow frames in texture uploads. This
// counts those calls per fight: what was asked, how often, how long.

namespace mod {
namespace {
using GetFv = void(__stdcall*)(unsigned, float*);
using GetIv = void(__stdcall*)(unsigned, int*);
using GetErr = unsigned(__stdcall*)();
using TexImg = void(__stdcall*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
using TexSub = void(__stdcall*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
GetFv g_getFv;
GetIv g_getIv;
GetErr g_getErr;
TexImg g_texImg;
TexSub g_texSub;
LARGE_INTEGER g_qpf;

struct GlStat {
    unsigned key;  // pname, or a size class for uploads
    unsigned calls;
    LONGLONG ticks;
};
constexpr int kGlStats = 64;
struct GlTable {
    const char* what;
    GlStat s[kGlStats];
    int n;
};
GlTable g_glFv = {"glGetFloatv"}, g_glIv = {"glGetIntegerv"}, g_glErr = {"glGetError"}, g_glImg = {"glTexImage2D"},
        g_glSub = {"glTexSubImage2D"};
bool g_glCount = false;  // inside a fight, on the game thread

void GlNote(GlTable& t, unsigned key, LONGLONG ticks) {
    for (int i = 0; i < t.n; ++i)
        if (t.s[i].key == key) {
            ++t.s[i].calls;
            t.s[i].ticks += ticks;
            return;
        }
    if (t.n < kGlStats) t.s[t.n++] = {key, 1, ticks};
}

inline LONGLONG Qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void __stdcall Hook_GetFv(unsigned pname, float* p) {
    if (!g_glCount) return g_getFv(pname, p);
    LONGLONG t = Qpc();
    g_getFv(pname, p);
    GlNote(g_glFv, pname, Qpc() - t);
}
void __stdcall Hook_GetIv(unsigned pname, int* p) {
    if (!g_glCount) return g_getIv(pname, p);
    LONGLONG t = Qpc();
    g_getIv(pname, p);
    GlNote(g_glIv, pname, Qpc() - t);
}
unsigned __stdcall Hook_GetErr() {
    if (!g_glCount) return g_getErr();
    LONGLONG t = Qpc();
    unsigned r = g_getErr();
    GlNote(g_glErr, 0, Qpc() - t);
    return r;
}
unsigned SizeClass(int w, int h) { return (unsigned)w << 16 | (unsigned)h; }

// ---- texture upload study ---------------------------------------------------------------------
// 512x1024 uploads (~0.5 per frame, ~1.1 ms each) are most of the driver time
// in slow frames. Per big upload (>= 256x256): its formats, whether the
// texture name was uploaded before (and at what size), and whether the same
// pixels were uploaded before (a sampled hash) - repeats point to a sprite
// cache that throws pages away and rebuilds them.
using BindTex = void(__stdcall*)(unsigned target, unsigned tex);
using GenDelTex = void(__stdcall*)(int n, unsigned* ids);
BindTex g_bindTex;
GenDelTex g_genTex, g_delTex;
unsigned g_boundTex = 0;
unsigned g_texGens = 0, g_texDels = 0;
struct TexName {
    unsigned id, size, uploads;
    const void* lastPx;      // pixel pointer of the previous upload
    int x0, y0, x1, y1;      // drawn (non-zero) box of the previous upload; x1 < x0 = none
};
constexpr int kTexNames = 4096;
TexName g_texNames[kTexNames];  // open addressing by id
struct PixHash {
    uint32_t hash;
    unsigned uploads;
};
constexpr int kPixHashes = 65536;
PixHash g_pix[kPixHashes];
struct UpStat {
    unsigned ifmt, fmt, type, size, caller;
    unsigned calls, sameName, sameNameSameSize, samePixels;
    LONGLONG ticks;
    unsigned measured, samePtr, empty;
    unsigned long long pageArea, boxArea, unionArea, boxRows, unionRows;
};
constexpr int kUpStats = 32;
UpStat g_up[kUpStats];
int g_numUp = 0;
unsigned g_bigUploads = 0, g_distinctNames = 0, g_distinctPixels = 0;

void __stdcall Hook_BindTex(unsigned target, unsigned tex) {
    if (target == 0x0DE1) g_boundTex = tex;  // GL_TEXTURE_2D
    g_bindTex(target, tex);
}
void __stdcall Hook_GenTex(int n, unsigned* ids) {
    if (g_glCount) g_texGens += n;
    g_genTex(n, ids);
}
void __stdcall Hook_DelTex(int n, unsigned* ids) {
    if (g_glCount) g_texDels += n;
    g_delTex(n, ids);
}

uint32_t SampleHash(const void* px, size_t bytes) {
    uint32_t h = 2166136261u ^ (uint32_t)bytes;
    __try {
        auto p = static_cast<const uint32_t*>(px);
        for (size_t i = 0; i < bytes / 4; i += 61) h = (h ^ p[i]) * 16777619u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return h;
}

void NoteBigUpload(int ifmt, int w, int h, unsigned fmt, unsigned type, const void* px, unsigned caller, LONGLONG ticks) {
    ++g_bigUploads;
    unsigned size = SizeClass(w, h);
    // the texture name
    bool sameName = false, sameSize = false;
    TexName* tn = nullptr;
    for (unsigned k = 0, i = (g_boundTex * 2654435761u) & (kTexNames - 1); k < 64; ++k, i = (i + 1) & (kTexNames - 1)) {
        TexName& t = g_texNames[i];
        if (!t.id) {
            t = {g_boundTex, size, 1, nullptr, 0, 0, -1, -1};
            ++g_distinctNames;
            tn = &t;
            break;
        }
        if (t.id == g_boundTex) {
            sameName = true;
            sameSize = t.size == size;
            t.size = size;
            ++t.uploads;
            tn = &t;
            break;
        }
    }
    // the pixels (RGBA/BGRA bytes only)
    bool samePixels = false;
    if (px && (fmt == 0x1908 || fmt == 0x80E1) && type == 0x1401) {
        uint32_t hh = SampleHash(px, size_t(w) * h * 4);
        for (unsigned k = 0, i = hh & (kPixHashes - 1); hh && k < 64; ++k, i = (i + 1) & (kPixHashes - 1)) {
            PixHash& p = g_pix[i];
            if (!p.hash) {
                p = {hh, 1};
                ++g_distinctPixels;
                break;
            }
            if (p.hash == hh) {
                samePixels = true;
                ++p.uploads;
                break;
            }
        }
    }
    // The drawn area: the box of non-zero pixels, and its union with the
    // previous upload's box into the same texture (what a partial upload
    // would have to send so the old sprite is cleared too).
    bool measured = false, samePtr = false, empty = false;
    int bx0 = w, by0 = h, bx1 = -1, by1 = -1, ux0 = 0, uy0 = 0, ux1 = -1, uy1 = -1;
    constexpr bool kStudyArea = false;  // measured 2026-11-30 (scans every pixel, ~1 ms per page)
    if (kStudyArea && px && tn && (fmt == 0x1908 || fmt == 0x80E1) && type == 0x1401) {
        __try {
            auto p = static_cast<const uint32_t*>(px);
            for (int y = 0; y < h; ++y) {
                const uint32_t* row = p + size_t(y) * w;
                int first = -1, last = -1;
                for (int x = 0; x < w; ++x)
                    if (row[x]) {
                        first = x;
                        break;
                    }
                if (first < 0) continue;
                for (int x = w - 1; x >= first; --x)
                    if (row[x]) {
                        last = x;
                        break;
                    }
                if (y < by0) by0 = y;
                by1 = y;
                if (first < bx0) bx0 = first;
                if (last > bx1) bx1 = last;
            }
            measured = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if (measured) {
            empty = bx1 < 0;
            samePtr = tn->lastPx == px;
            ux0 = bx0, uy0 = by0, ux1 = bx1, uy1 = by1;
            if (tn->x1 >= tn->x0) {
                if (ux1 < 0) ux0 = tn->x0, uy0 = tn->y0, ux1 = tn->x1, uy1 = tn->y1;
                else {
                    ux0 = min(ux0, tn->x0), uy0 = min(uy0, tn->y0);
                    ux1 = max(ux1, tn->x1), uy1 = max(uy1, tn->y1);
                }
            }
            tn->lastPx = px;
            tn->x0 = bx0, tn->y0 = by0, tn->x1 = bx1, tn->y1 = by1;
        }
    }
    UpStat* s = nullptr;
    for (int i = 0; i < g_numUp && !s; ++i)
        if (g_up[i].ifmt == (unsigned)ifmt && g_up[i].fmt == fmt && g_up[i].type == type && g_up[i].size == size &&
            g_up[i].caller == caller)
            s = &g_up[i];
    if (!s && g_numUp < kUpStats) {
        s = &g_up[g_numUp++];
        memset(s, 0, sizeof(*s));
        s->ifmt = (unsigned)ifmt, s->fmt = fmt, s->type = type, s->size = size, s->caller = caller;
    }
    if (!s) return;
    ++s->calls;
    s->ticks += ticks;
    if (sameName) ++s->sameName;
    if (sameSize) ++s->sameNameSameSize;
    if (samePixels) ++s->samePixels;
    if (measured) {
        ++s->measured;
        if (samePtr) ++s->samePtr;
        if (empty) ++s->empty;
        s->pageArea += (unsigned long long)w * h;
        if (bx1 >= 0) s->boxArea += (unsigned long long)(bx1 - bx0 + 1) * (by1 - by0 + 1), s->boxRows += by1 - by0 + 1;
        if (ux1 >= 0) s->unionArea += (unsigned long long)(ux1 - ux0 + 1) * (uy1 - uy0 + 1), s->unionRows += uy1 - uy0 + 1;
    }
}

void UploadReport(unsigned frames) {
    if (!g_bigUploads) return;
    Log("  texture uploads >= 256x256: %u (%.2f per frame) into %u different texture names, %u different pixel "
        "contents; %u textures created, %u deleted during the fight",
        g_bigUploads, frames ? double(g_bigUploads) / frames : 0.0, g_distinctNames, g_distinctPixels, g_texGens,
        g_texDels);
    for (int i = 0; i < g_numUp; ++i) {
        const UpStat& s = g_up[i];
        Log("    %ux%u ifmt 0x%04X fmt 0x%04X type 0x%04X from 0x%06X: %u uploads, %.1f ms (%.0f us each) | into a "
            "name uploaded before %u (same size %u), same pixels as an earlier upload %u",
            s.size >> 16, s.size & 0xFFFF, s.ifmt, s.fmt, s.type, s.caller, s.calls, 1000.0 * s.ticks / g_qpf.QuadPart,
            1000000.0 * s.ticks / g_qpf.QuadPart / s.calls, s.sameName, s.sameNameSameSize, s.samePixels);
        if (s.measured && s.pageArea)
            Log("      drawn area: %.1f%% of the page on average (%.0f rows); with the previous sprite in that texture "
                "%.1f%% (%.0f rows) | same pixel buffer as the previous upload %u of %u, all-empty pages %u",
                100.0 * s.boxArea / s.pageArea, double(s.boxRows) / s.measured, 100.0 * s.unionArea / s.pageArea,
                double(s.unionRows) / s.measured, s.samePtr, s.measured, s.empty);
    }
    memset(g_texNames, 0, sizeof(g_texNames));
    memset(g_pix, 0, sizeof(g_pix));
    g_numUp = 0;
    g_bigUploads = g_distinctNames = g_distinctPixels = g_texGens = g_texDels = 0;
}

void __stdcall Hook_TexImg(unsigned a, int b, int c, int w, int h, int f, unsigned g, unsigned i, const void* px) {
    if (!g_glCount) return g_texImg(a, b, c, w, h, f, g, i, px);
    LONGLONG t = Qpc();
    g_texImg(a, b, c, w, h, f, g, i, px);
    LONGLONG d = Qpc() - t;
    GlNote(g_glImg, SizeClass(w, h), d);
    if (w >= 256 && h >= 256 && b == 0)
        NoteBigUpload(c, w, h, g, i, px,
                      (unsigned)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))),
                      d);
}
void __stdcall Hook_TexSub(unsigned a, int b, int x, int y, int w, int h, unsigned g, unsigned i, const void* px) {
    if (!g_glCount) return g_texSub(a, b, x, y, w, h, g, i, px);
    LONGLONG t = Qpc();
    g_texSub(a, b, x, y, w, h, g, i, px);
    GlNote(g_glSub, SizeClass(w, h), Qpc() - t);
}

void GlReport(GlTable& t, unsigned frames, bool sizes) {
    if (!t.n) return;
    unsigned calls = 0;
    LONGLONG ticks = 0;
    for (int i = 0; i < t.n; ++i) calls += t.s[i].calls, ticks += t.s[i].ticks;
    double ms = 1000.0 * ticks / g_qpf.QuadPart;
    Log("  %s: %u calls (%.1f per frame), %.1f ms total = %.3f ms per frame", t.what, calls,
        frames ? double(calls) / frames : 0.0, ms, frames ? ms / frames : 0.0);
    for (int k = 0; k < 8; ++k) {
        int best = -1;
        for (int i = 0; i < t.n; ++i)
            if (t.s[i].calls && (best < 0 || t.s[i].ticks > t.s[best].ticks)) best = i;
        if (best < 0) break;
        double bms = 1000.0 * t.s[best].ticks / g_qpf.QuadPart;
        if (sizes)
            Log("    %4ux%-4u  %7u calls  %8.1f ms  (%.1f us each)", t.s[best].key >> 16, t.s[best].key & 0xFFFF,
                t.s[best].calls, bms, 1000.0 * bms / t.s[best].calls);
        else
            Log("    pname 0x%04X  %7u calls  %8.1f ms  (%.1f us each)", t.s[best].key, t.s[best].calls, bms,
                1000.0 * bms / t.s[best].calls);
        t.s[best].calls = 0;  // shown
    }
    t.n = 0;
}
}  // namespace

void FightProfGlInstall() {
    HMODULE game = GetModuleHandleW(nullptr);
    QueryPerformanceFrequency(&g_qpf);
    g_getFv = reinterpret_cast<GetFv>(HookIat(game, "OPENGL32.dll", "glGetFloatv", reinterpret_cast<void*>(&Hook_GetFv)));
    g_getIv = reinterpret_cast<GetIv>(HookIat(game, "OPENGL32.dll", "glGetIntegerv", reinterpret_cast<void*>(&Hook_GetIv)));
    g_getErr = reinterpret_cast<GetErr>(HookIat(game, "OPENGL32.dll", "glGetError", reinterpret_cast<void*>(&Hook_GetErr)));
    g_texImg = reinterpret_cast<TexImg>(HookIat(game, "OPENGL32.dll", "glTexImage2D", reinterpret_cast<void*>(&Hook_TexImg)));
    g_texSub = reinterpret_cast<TexSub>(HookIat(game, "OPENGL32.dll", "glTexSubImage2D", reinterpret_cast<void*>(&Hook_TexSub)));
    g_bindTex = reinterpret_cast<BindTex>(HookIat(game, "OPENGL32.dll", "glBindTexture", reinterpret_cast<void*>(&Hook_BindTex)));
    g_genTex = reinterpret_cast<GenDelTex>(HookIat(game, "OPENGL32.dll", "glGenTextures", reinterpret_cast<void*>(&Hook_GenTex)));
    g_delTex = reinterpret_cast<GenDelTex>(HookIat(game, "OPENGL32.dll", "glDeleteTextures", reinterpret_cast<void*>(&Hook_DelTex)));
    Log("fight profile: texture study - glBindTexture %s, glGenTextures %s, glDeleteTextures %s", g_bindTex ? "hooked" : "not imported",
        g_genTex ? "hooked" : "not imported", g_delTex ? "hooked" : "not imported");
    Log("fight profile: GL probe on - glGetFloatv %s, glGetIntegerv %s, glGetError %s, glTexImage2D %s, glTexSubImage2D %s",
        g_getFv ? "hooked" : "not imported", g_getIv ? "hooked" : "not imported", g_getErr ? "hooked" : "not imported",
        g_texImg ? "hooked" : "not imported", g_texSub ? "hooked" : "not imported");
    // A failed hook leaves the pointer null: the wrapper is not in the IAT then, never called.
}

void FightProfGlSetCounting(bool on) { g_glCount = on; }

void FightProfGlReport(unsigned frames) {
    Log("fight profile: GL calls during the fight (%u frames), by time:", frames);
    GlReport(g_glFv, frames, false);
    GlReport(g_glIv, frames, false);
    GlReport(g_glErr, frames, false);
    GlReport(g_glImg, frames, true);
    GlReport(g_glSub, frames, true);
    UploadReport(frames);
}
}  // namespace mod
