#include "gljournal.h"

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>

#include "iat.h"
#include "log.h"
#include "stability.h"

namespace mod {
namespace {

using GLDelete = void(__stdcall*)(int n, const unsigned* names);
using GLGen = void(__stdcall*)(int n, unsigned* names);

// Object kinds, each with its own name space in GL.
enum Kind { kTexture, kBuffer, kVertexArray, kFramebuffer, kRenderbuffer, kNumKinds };
const char* const kKindNames[] = {"texture", "buffer", "vertex array", "framebuffer", "renderbuffer"};

struct Entry {
    const char* name;  // GL entry point
    Kind kind;
    bool gen;          // glGen* (else glDelete*)
    void* real;        // real function
    void* wrapper;     // our function
    int patched;       // how many pointers were redirected
};

// Real delete function per kind (first one found is used for flushing).
GLDelete g_realDelete[kNumKinds];

// ---- journal --------------------------------------------------------------------
struct List {
    unsigned* v = nullptr;
    int n = 0, cap = 0;
    void Add(unsigned x) {
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            v = static_cast<unsigned*>(realloc(v, cap * sizeof(unsigned)));
        }
        v[n++] = x;
    }
};
List g_deferred[kNumKinds];  // deleted by the game after the last save
List g_created[kNumKinds];   // created after the last save
bool g_active = false;       // a savestate exists
unsigned g_deferredTotal = 0, g_createdTotal = 0;

void OnDelete(Kind k, GLDelete real, int n, const unsigned* names) {
    StabilityNoteGlObjects(n);
    if (!g_realDelete[k]) g_realDelete[k] = real;
    if (!g_active) {
        real(n, names);
        return;
    }
    for (int i = 0; i < n; ++i) {
        if (names[i]) {
            g_deferred[k].Add(names[i]);
            ++g_deferredTotal;
        }
    }
}

void OnGen(Kind k, GLGen real, int n, unsigned* names) {
    StabilityNoteGlObjects(n);
    real(n, names);
    if (!g_active) return;
    for (int i = 0; i < n; ++i) {
        g_created[k].Add(names[i]);
        ++g_createdTotal;
    }
}

void Flush(List* lists, const char* what) {
    int total = 0;
    for (int k = 0; k < kNumKinds; ++k) {
        if (lists[k].n && g_realDelete[k]) {
            g_realDelete[k](lists[k].n, lists[k].v);
            total += lists[k].n;
        }
        lists[k].n = 0;
    }
    if (total) Log("gljournal: deleted %d GL objects (%s)", total, what);
}

// ---- wrappers (one per entry, they need distinct real pointers) ----------------
Entry g_entries[] = {
    {"glDeleteTextures", kTexture, false},
    {"glGenTextures", kTexture, true},
    {"glDeleteBuffers", kBuffer, false},
    {"glDeleteBuffersARB", kBuffer, false},
    {"glGenBuffers", kBuffer, true},
    {"glGenBuffersARB", kBuffer, true},
    {"glDeleteVertexArrays", kVertexArray, false},
    {"glGenVertexArrays", kVertexArray, true},
    {"glDeleteFramebuffers", kFramebuffer, false},
    {"glDeleteFramebuffersEXT", kFramebuffer, false},
    {"glGenFramebuffers", kFramebuffer, true},
    {"glGenFramebuffersEXT", kFramebuffer, true},
    {"glDeleteRenderbuffers", kRenderbuffer, false},
    {"glDeleteRenderbuffersEXT", kRenderbuffer, false},
    {"glGenRenderbuffers", kRenderbuffer, true},
    {"glGenRenderbuffersEXT", kRenderbuffer, true},
};
constexpr int kNumEntries = sizeof(g_entries) / sizeof(g_entries[0]);

#define GL_WRAP(i)                                                                                          \
    void __stdcall Wrap##i(int n, unsigned* names) {                                                        \
        Entry& e = g_entries[i];                                                                            \
        if (e.gen) OnGen(e.kind, reinterpret_cast<GLGen>(e.real), n, names);                                \
        else OnDelete(e.kind, reinterpret_cast<GLDelete>(e.real), n, names);                                \
    }
GL_WRAP(0) GL_WRAP(1) GL_WRAP(2) GL_WRAP(3) GL_WRAP(4) GL_WRAP(5) GL_WRAP(6) GL_WRAP(7)
GL_WRAP(8) GL_WRAP(9) GL_WRAP(10) GL_WRAP(11) GL_WRAP(12) GL_WRAP(13) GL_WRAP(14) GL_WRAP(15)
void* const kWrappers[] = {&Wrap0, &Wrap1, &Wrap2,  &Wrap3,  &Wrap4,  &Wrap5,  &Wrap6,  &Wrap7,
                           &Wrap8, &Wrap9, &Wrap10, &Wrap11, &Wrap12, &Wrap13, &Wrap14, &Wrap15};
static_assert(sizeof(kWrappers) / sizeof(kWrappers[0]) == kNumEntries, "one wrapper per entry");

bool g_patched = false;

void NoteRealDeletes() {
    for (int i = 0; i < kNumEntries; ++i) {
        const Entry& e = g_entries[i];
        if (!e.gen && e.real && !g_realDelete[e.kind]) g_realDelete[e.kind] = reinterpret_cast<GLDelete>(e.real);
    }
}

}  // namespace

void GlJournalInstall() {
    for (int i = 0; i < kNumEntries; ++i) g_entries[i].wrapper = kWrappers[i];
    // GL 1.1 entry points are imported from OPENGL32.dll directly.
    HMODULE game = GetModuleHandleW(nullptr);
    for (int i = 0; i < kNumEntries; ++i) {
        Entry& e = g_entries[i];
        void* prev = HookIat(game, "OPENGL32.dll", e.name, e.wrapper);
        if (prev) {
            e.real = prev;
            ++e.patched;
        }
    }
    NoteRealDeletes();
}

// Extension entry points are loaded at runtime (the game bundles GLEW) into
// function-pointer variables in game.exe's .data. Find them by value and
// redirect them - works regardless of when the game loaded them.
void GlJournalOnFrame() {
    if (g_patched) return;
    g_patched = true;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    using PfnGpa = PROC(WINAPI*)(LPCSTR);
    auto gpa = gl ? reinterpret_cast<PfnGpa>(GetProcAddress(gl, "wglGetProcAddress")) : nullptr;
    if (!gpa) return;

    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uintptr_t* lo = nullptr;
    uintptr_t* hi = nullptr;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".data", 6) == 0) {
            lo = reinterpret_cast<uintptr_t*>(base + sec->VirtualAddress);
            hi = reinterpret_cast<uintptr_t*>(base + sec->VirtualAddress + (sec->Misc.VirtualSize & ~3u));
        }
    }
    if (!lo) return;

    for (int i = 0; i < kNumEntries; ++i) {
        Entry& e = g_entries[i];
        if (e.real) continue;  // GL 1.1, already hooked via the IAT
        auto addr = reinterpret_cast<uintptr_t>(gpa(e.name));
        if (!addr || addr <= 3 || addr == uintptr_t(-1)) continue;
        e.real = reinterpret_cast<void*>(addr);
        for (uintptr_t* p = lo; p < hi; ++p) {
            if (*p == addr) {
                *p = reinterpret_cast<uintptr_t>(e.wrapper);
                ++e.patched;
            }
        }
    }
    NoteRealDeletes();
    char buf[512];
    int n = 0;
    for (int i = 0; i < kNumEntries; ++i) {
        if (g_entries[i].patched) n += wsprintfA(buf + n, "%s%s x%d", n ? ", " : "", g_entries[i].name, g_entries[i].patched);
    }
    buf[n] = 0;
    Log("gljournal: hooked %s", n ? buf : "nothing (no GL object functions found)");
}

bool GlJournalActive() { return g_active; }

static bool CreatedSinceSave(Kind k, unsigned name) {
    const List& l = g_created[k];
    for (int i = 0; i < l.n; ++i) {
        if (l.v[i] == name) return true;
    }
    return false;
}

bool GlJournalTextureCreatedSinceSave(unsigned tex) { return CreatedSinceSave(kTexture, tex); }
bool GlJournalBufferCreatedSinceSave(unsigned buf) { return CreatedSinceSave(kBuffer, buf); }

void GlJournalOnSave() {
    Flush(g_deferred, "deferred since the previous save");
    for (int k = 0; k < kNumKinds; ++k) g_created[k].n = 0;
    g_active = true;
}

void GlJournalDeactivate() {
    if (!g_active) return;
    Flush(g_deferred, "savestate dropped");
    for (int k = 0; k < kNumKinds; ++k) g_created[k].n = 0;
    g_active = false;
}

void GlJournalOnLoad() {
    if (!g_active) return;
    int revived = 0;
    for (int k = 0; k < kNumKinds; ++k) {
        revived += g_deferred[k].n;
        g_deferred[k].n = 0;  // restored objects own these names again
    }
    Flush(g_created, "created after the save, unreferenced after the load");
    if (revived) Log("gljournal: %d deferred GL deletes revived by the load", revived);
}

}  // namespace mod
