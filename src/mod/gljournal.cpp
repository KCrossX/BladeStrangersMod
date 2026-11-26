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
// Every create/delete is tagged with a generation: the number of saves made so
// far. An event between save s and save s+1 has generation s. Restoring save
// T must revive deferred deletes with gen >= T and delete objects created with
// gen >= T. Deferred deletes older than the oldest reachable save are executed.
struct Item {
    unsigned name;
    unsigned gen;
};
struct List {
    Item* v = nullptr;
    int n = 0, cap = 0;
    void Add(unsigned x, unsigned gen) {
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            v = static_cast<Item*>(realloc(v, cap * sizeof(Item)));
        }
        v[n++] = {x, gen};
    }
};
List g_deferred[kNumKinds];  // deleted by the game, kept alive for reachable saves
List g_created[kNumKinds];   // created since the oldest reachable save
bool g_active = false;       // a savestate exists
unsigned g_gen = 0;          // saves made so far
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
            g_deferred[k].Add(names[i], g_gen);
            ++g_deferredTotal;
        }
    }
}

void OnGen(Kind k, GLGen real, int n, unsigned* names) {
    StabilityNoteGlObjects(n);
    real(n, names);
    if (!g_active) return;
    for (int i = 0; i < n; ++i) {
        g_created[k].Add(names[i], g_gen);
        ++g_createdTotal;
    }
}

// Removes the items matching `pred` from a list; if `del`, really deletes them.
template <typename Pred>
int Extract(List& l, Kind k, bool del, Pred pred) {
    unsigned batch[256];
    int nb = 0, total = 0, w = 0;
    for (int i = 0; i < l.n; ++i) {
        if (!pred(l.v[i])) {
            l.v[w++] = l.v[i];
            continue;
        }
        ++total;
        if (del && g_realDelete[k]) {
            batch[nb++] = l.v[i].name;
            if (nb == 256) {
                g_realDelete[k](nb, batch);
                nb = 0;
            }
        }
    }
    if (nb) g_realDelete[k](nb, batch);
    l.n = w;
    return total;
}

bool InList(const List& l, unsigned name) {
    for (int i = 0; i < l.n; ++i) {
        if (l.v[i].name == name) return true;
    }
    return false;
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

// Created since the latest save (texture/buffer backups skip those).
static bool CreatedSinceSave(Kind k, unsigned name) {
    const List& l = g_created[k];
    for (int i = 0; i < l.n; ++i) {
        if (l.v[i].name == name && l.v[i].gen >= g_gen) return true;
    }
    return false;
}

bool GlJournalTextureCreatedSinceSave(unsigned tex) { return CreatedSinceSave(kTexture, tex); }
bool GlJournalBufferCreatedSinceSave(unsigned buf) { return CreatedSinceSave(kBuffer, buf); }

void GlJournalOnSave(int ring, bool quiet) {
    if (ring < 1) ring = 1;
    if (!g_active) g_gen = 0;
    g_active = true;
    ++g_gen;
    // Oldest reachable save after this one: events before it are final.
    unsigned oldest = g_gen >= (unsigned)ring ? g_gen - (unsigned)ring + 1 : 0;
    int deleted = 0;
    for (int k = 0; k < kNumKinds; ++k) {
        deleted += Extract(g_deferred[k], (Kind)k, true, [&](const Item& it) { return it.gen < oldest; });
        Extract(g_created[k], (Kind)k, false, [&](const Item& it) { return it.gen < oldest; });
    }
    if (deleted && !quiet) Log("gljournal: deleted %d GL objects (deleted before the oldest reachable save)", deleted);
}

void GlJournalDeactivate() {
    if (!g_active) return;
    int deleted = 0;
    for (int k = 0; k < kNumKinds; ++k) {
        deleted += Extract(g_deferred[k], (Kind)k, true, [](const Item&) { return true; });
        g_created[k].n = 0;
    }
    if (deleted) Log("gljournal: deleted %d GL objects (savestate dropped)", deleted);
    g_active = false;
    g_gen = 0;
}

void GlJournalOnLoad(int back, bool quiet) {
    if (!g_active) return;
    unsigned target = g_gen >= (unsigned)back ? g_gen - (unsigned)back : 0;
    int revived = 0, deleted = 0;
    for (int k = 0; k < kNumKinds; ++k) {
        // Objects created after the target save: unreferenced after the load.
        // If such an object was also deleted (deferred), drop that entry too.
        List& c = g_created[k];
        for (int i = 0; i < c.n; ++i) {
            if (c.v[i].gen < target) continue;
            unsigned name = c.v[i].name;
            Extract(g_deferred[k], (Kind)k, false, [&](const Item& it) { return it.name == name; });
        }
        deleted += Extract(c, (Kind)k, true, [&](const Item& it) { return it.gen >= target; });
        // Deleted after the target save: restored objects own these again.
        revived += Extract(g_deferred[k], (Kind)k, false, [&](const Item& it) { return it.gen >= target; });
    }
    g_gen = target;
    if (!quiet && (deleted || revived))
        Log("gljournal: load %d save(s) back: deleted %d GL objects created later, revived %d", back, deleted, revived);
}

}  // namespace mod
