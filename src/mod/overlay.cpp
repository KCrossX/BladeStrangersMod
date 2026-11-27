#include "overlay.h"

#include <GL/gl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "battle.h"
#include "hooks.h"
#include "log.h"
#include "macro.h"
#include "netplay.h"
#include "rva.h"
#include "version.h"

namespace mod {
namespace {

// ---- GL beyond 1.1 (loaded through wglGetProcAddress) -------------------------------------
enum : unsigned {
    kTexture0 = 0x84C0, kActiveTexture = 0x84E0, kClientActiveTexture = 0x84E1, kArrayBuffer = 0x8892,
    kArrayBufferBinding = 0x8894, kVertexArrayBinding = 0x85B5, kCurrentProgram = 0x8B8D, kFramebuffer = 0x8D40,
    kFramebufferBinding = 0x8CA6,
};
using PfnUnit = void(APIENTRY*)(unsigned);
using PfnBind = void(APIENTRY*)(unsigned, unsigned);
PfnUnit g_useProgram, g_bindVertexArray, g_activeTexture, g_clientActiveTexture;
PfnBind g_bindBuffer, g_bindFramebuffer;
bool g_glLoaded = false;

template <typename T>
void LoadExt(T& out, const char* name) {
    PROC p = wglGetProcAddress(name);
    out = (reinterpret_cast<uintptr_t>(p) > 3 && p != reinterpret_cast<PROC>(-1)) ? reinterpret_cast<T>(p) : nullptr;
}

void LoadGl() {
    g_glLoaded = true;
    LoadExt(g_useProgram, "glUseProgram");
    LoadExt(g_bindVertexArray, "glBindVertexArray");
    LoadExt(g_activeTexture, "glActiveTexture");
    LoadExt(g_clientActiveTexture, "glClientActiveTexture");
    LoadExt(g_bindBuffer, "glBindBuffer");
    LoadExt(g_bindFramebuffer, "glBindFramebuffer");
}

// ---- settings and data ----------------------------------------------------------------------
bool g_showLabel = true;   // [overlay] label
bool g_showStats = true;   // [overlay] stats (start state); Insert toggles
bool g_unsupported = false;
unsigned long g_badStamp = 0;
constexpr uint32_t kTitleModeVt = 0x5444A4;  // LGameMode_title

constexpr int kSamples = 240;  // 4 s at 60 fps
struct Series {
    float v[kSamples];
    int head = 0, n = 0;
    void Push(float x) {
        v[head] = x;
        head = (head + 1) % kSamples;
        if (n < kSamples) ++n;
    }
    float At(int i) const { return v[(head - n + i + kSamples) % kSamples]; }  // 0 = oldest
    float Avg() const {
        float s = 0;
        for (int i = 0; i < n; ++i) s += At(i);
        return n ? s / n : 0;
    }
    float Peak() const {
        float p = 0;
        for (int i = 0; i < n; ++i) p = At(i) > p ? At(i) : p;
        return p;
    }
    float Min() const {
        float m = n ? At(0) : 0;
        for (int i = 1; i < n; ++i) m = At(i) < m ? At(i) : m;
        return m;
    }
};
Series g_rollback, g_ping, g_fps;

bool OnTitleScreen() {
    auto mode = *static_cast<uintptr_t**>(GameRva(rva::kCurrentModeGlobal));
    if (!mode) return false;
    return *mode - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) == kTitleModeVt;
}

// ---- text: bitmap fonts from a Windows font, one display list per character ----------
struct Font {
    GLuint base = 0;
    int px = 0;
    HFONT h = nullptr;
};
Font g_small, g_big;

void EnsureFont(Font& f, HDC dc, int px, int weight) {
    if (f.base && f.px == px) return;
    if (f.base) glDeleteLists(f.base, 96);
    if (f.h) DeleteObject(f.h);
    f.px = px;
    f.h = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, ANSI_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                      ANTIALIASED_QUALITY, VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, f.h);
    f.base = glGenLists(96);
    // wglUseFontBitmaps is known to fail on its first call with some drivers.
    if (!wglUseFontBitmapsW(dc, 32, 96, f.base)) wglUseFontBitmapsW(dc, 32, 96, f.base);
    SelectObject(dc, old);
}

int TextWidth(HDC dc, const Font& f, const char* s) {
    HGDIOBJ old = SelectObject(dc, f.h);
    SIZE sz = {};
    GetTextExtentPoint32A(dc, s, lstrlenA(s), &sz);
    SelectObject(dc, old);
    return sz.cx;
}

// Text with a 1-pixel shadow; y is the baseline.
void Text(const Font& f, float x, float y, const char* s, float r, float g, float b, float a = 1.f) {
    glListBase(f.base - 32);
    glColor4f(0, 0, 0, a * 0.8f);
    glRasterPos2f(x + 1, y + 1);
    glCallLists(lstrlenA(s), GL_UNSIGNED_BYTE, s);
    glColor4f(r, g, b, a);
    glRasterPos2f(x, y);
    glCallLists(lstrlenA(s), GL_UNSIGNED_BYTE, s);
}

void Rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    glColor4f(r, g, b, a);
    glBegin(GL_QUADS);
    glVertex2f(x, y);
    glVertex2f(x + w, y);
    glVertex2f(x + w, y + h);
    glVertex2f(x, y + h);
    glEnd();
}

// Pulse graph of the last 4 s: a spike = a network hiccup / a rollback.
void MiniGraph(float x, float y, float w, float h, const Series& s, float minScale, float r, float g, float b) {
    Rect(x, y, w, h, 1, 1, 1, 0.08f);
    float peak = s.Peak();
    float scale = peak * 1.15f > minScale ? peak * 1.15f : minScale;
    if (s.n < 2) return;
    glLineWidth(1.5f);
    glColor4f(r, g, b, 0.95f);
    glBegin(GL_LINE_STRIP);
    for (int i = 0; i < s.n; ++i) {
        float px = x + w * (float)(kSamples - s.n + i) / (kSamples - 1);
        float py = y + h - 1 - (h - 2) * (s.At(i) / scale);
        glVertex2f(px, py);
    }
    glEnd();
    glLineWidth(1.f);
}

// Bottom-centre strip, values are current / average / peak over the last 4 s:
// [ping graph] Ping 48 / 45 / 60 ms | [rollback graph] Rollback 2 / 0.4 / 7 f | Delay --
void Strip(HDC dc, int w, int h) {
    const Font& f = g_small;
    char ping[64], rb[64], delay[32], fps[64];
    if (g_fps.n)
        _snprintf_s(fps, sizeof(fps), _TRUNCATE, "FPS %.0f / %.0f / %.0f", g_fps.At(g_fps.n - 1), g_fps.Avg(),
                    g_fps.Min());
    else
        lstrcpyA(fps, "FPS --");
    if (g_ping.n)
        _snprintf_s(ping, sizeof(ping), _TRUNCATE, "Ping %.0f / %.0f / %.0f ms", g_ping.At(g_ping.n - 1), g_ping.Avg(),
                    g_ping.Peak());
    else
        lstrcpyA(ping, "Ping --");
    if (g_rollback.n)
        _snprintf_s(rb, sizeof(rb), _TRUNCATE, "Rollback %.0f / %.1f / %.0f f", g_rollback.At(g_rollback.n - 1),
                    g_rollback.Avg(), g_rollback.Peak());
    else
        lstrcpyA(rb, "Rollback --");
    if (NetplaySessionActive())
        _snprintf_s(delay, sizeof(delay), _TRUNCATE, "Delay %df", NetplayDelay());
    else
        lstrcpyA(delay, "Delay --");

    float pad = f.px * 0.7f, gap = f.px * 0.5f, sep = f.px * 1.2f;
    float gw = f.px * 4.5f, barH = f.px * 1.9f, gh = barH - f.px * 0.7f;
    float tw1 = (float)TextWidth(dc, f, ping), tw2 = (float)TextWidth(dc, f, rb), tw3 = (float)TextWidth(dc, f, delay);
    float tw4 = (float)TextWidth(dc, f, fps);
    float total = pad + gw + gap + tw1 + sep + gw + gap + tw2 + sep + tw3 + sep + gw + gap + tw4 + pad;
    float x = (w - total) * 0.5f, y = h - barH - f.px * 0.4f;
    Rect(x, y, total, barH, 0.05f, 0.05f, 0.08f, 0.6f);
    float gy = y + (barH - gh) * 0.5f, base = y + barH * 0.5f + f.px * 0.36f;
    float cx = x + pad;
    MiniGraph(cx, gy, gw, gh, g_ping, 60.f, 0.35f, 0.8f, 1.f);
    cx += gw + gap;
    Text(f, cx, base, ping, 0.92f, 0.92f, 0.95f);
    cx += tw1 + sep;
    MiniGraph(cx, gy, gw, gh, g_rollback, 8.f, 1.f, 0.7f, 0.25f);
    cx += gw + gap;
    Text(f, cx, base, rb, 0.92f, 0.92f, 0.95f);
    cx += tw2 + sep;
    Text(f, cx, base, delay, 0.92f, 0.92f, 0.95f);
    cx += tw3 + sep;
    MiniGraph(cx, gy, gw, gh, g_fps, 60.f, 0.45f, 0.95f, 0.45f);
    cx += gw + gap;
    Text(f, cx, base, fps, 0.92f, 0.92f, 0.95f);
}

}  // namespace

void OverlayInstall(const wchar_t* iniPath) {
    g_showLabel = GetPrivateProfileIntW(L"overlay", L"label", 1, iniPath) != 0;
    g_showStats = GetPrivateProfileIntW(L"overlay", L"stats", 1, iniPath) != 0;
}

void OverlaySetUnsupported(unsigned long peTimestamp) {
    g_unsupported = true;
    g_badStamp = peTimestamp;
}

void OverlayToggleStats() { g_showStats = !g_showStats; }
void OverlayPushRollback(int frames) { g_rollback.Push((float)frames); }
void OverlayPushPing(float ms) { g_ping.Push(ms); }
void OverlayPushFps(float fps) { g_fps.Push(fps); }

void OverlayDraw(HDC dc) {
    bool inFight = !g_unsupported && BattleCurrent() != nullptr;
    bool label = g_unsupported || (g_showLabel && !inFight);
    bool stats = g_showStats && inFight;
    const char* macro = MacroStatus();
    if (!label && !stats && !macro[0]) return;
    if (!wglGetCurrentContext()) return;
    if (!g_glLoaded) LoadGl();

    RECT rc = {};
    GetClientRect(WindowFromDC(dc), &rc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    // ---- save the game's GL state -----------------------------------------------------------
    GLint program = 0, fbo = 0, vao = 0, arrayBuf = 0, activeTex = kTexture0, clientTex = kTexture0;
    if (g_useProgram) glGetIntegerv(kCurrentProgram, &program);
    if (g_bindFramebuffer) glGetIntegerv(kFramebufferBinding, &fbo);
    if (g_bindVertexArray) glGetIntegerv(kVertexArrayBinding, &vao);
    if (g_bindBuffer) glGetIntegerv(kArrayBufferBinding, &arrayBuf);
    if (g_activeTexture) glGetIntegerv(kActiveTexture, &activeTex);
    if (g_clientActiveTexture) glGetIntegerv(kClientActiveTexture, &clientTex);
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);
    if (g_activeTexture) g_activeTexture(kTexture0);
    if (g_clientActiveTexture) g_clientActiveTexture(kTexture0);
    glMatrixMode(GL_TEXTURE);
    glPushMatrix();
    glLoadIdentity();
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(0, w, h, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    // ---- our state ------------------------------------------------------------------------------
    if (g_useProgram) g_useProgram(0);
    if (g_bindFramebuffer) g_bindFramebuffer(kFramebuffer, 0);
    if (g_bindVertexArray) g_bindVertexArray(0);
    if (g_bindBuffer) g_bindBuffer(kArrayBuffer, 0);
    if (g_activeTexture) {
        for (int u = 7; u >= 0; --u) {
            g_activeTexture(kTexture0 + u);
            glDisable(GL_TEXTURE_2D);
        }
    } else {
        glDisable(GL_TEXTURE_2D);
    }
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_FOG);
    glDisable(GL_LIGHTING);
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glViewport(0, 0, w, h);

    int small = h / 60;
    small = small < 11 ? 11 : small > 18 ? 18 : small;
    EnsureFont(g_small, dc, small, FW_SEMIBOLD);

    // ---- content ----------------------------------------------------------------------------
    char buf[200];
    if (g_unsupported) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s v%s: unsupported game build (PE timestamp %lu, expected %lu)",
                    kModName, kModVersion, g_badStamp, kSupportedPeTimestamp);
        Text(g_small, 12, 12 + (float)small, buf, 1.f, 0.35f, 0.35f);
        Text(g_small, 12, 12 + small * 2.3f, "The mod is inactive. Update the mod or the game.", 1.f, 0.35f, 0.35f);
    } else if (label) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s v%s", kModName, kModVersion);
        if (OnTitleScreen()) {
            int big = h / 26;
            big = big < 16 ? 16 : big > 44 ? 44 : big;
            EnsureFont(g_big, dc, big, FW_BOLD);
            int tw = TextWidth(dc, g_big, buf);
            Text(g_big, (float)(w - tw) * 0.5f, h * 0.95f, buf, 1.f, 1.f, 1.f, 0.9f);
        } else {
            int tw = TextWidth(dc, g_small, buf);
            Text(g_small, (float)(w - tw - 12), (float)(h - 12), buf, 1.f, 1.f, 1.f, 0.75f);
        }
    }
    if (stats) Strip(dc, w, h);
    if (macro[0]) {  // menu macro recording / playing: top centre, in red
        int tw = TextWidth(dc, g_small, macro);
        float x = (float)(w - tw) * 0.5f, y = 10.f + small * 1.2f;
        Rect(x - 8, y - small - 2, (float)tw + 16, small * 1.6f, 0.f, 0.f, 0.f, 0.6f);
        Text(g_small, x, y, macro, 1.f, 0.35f, 0.35f);
    }

    // ---- restore -------------------------------------------------------------------------------
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_TEXTURE);
    glPopMatrix();
    glPopClientAttrib();
    glPopAttrib();  // also restores the matrix mode, enables, blend, viewport
    if (g_activeTexture) g_activeTexture((unsigned)activeTex);
    if (g_clientActiveTexture) g_clientActiveTexture((unsigned)clientTex);
    if (g_bindBuffer) g_bindBuffer(kArrayBuffer, (unsigned)arrayBuf);
    if (g_bindVertexArray) g_bindVertexArray((unsigned)vao);
    if (g_bindFramebuffer) g_bindFramebuffer(kFramebuffer, (unsigned)fbo);
    if (g_useProgram) g_useProgram((unsigned)program);
}

}  // namespace mod
