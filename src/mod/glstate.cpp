#include "glstate.h"

#include <windows.h>

#include "log.h"

namespace mod {
namespace {

// ---- GL enums ---------------------------------------------------------------------
enum : unsigned {
    TEXTURE_2D = 0x0DE1, TEXTURE0 = 0x84C0, ACTIVE_TEXTURE = 0x84E0, CLIENT_ACTIVE_TEXTURE = 0x84E1,
    MAX_TEXTURE_UNITS = 0x84E2, MAX_COMBINED_TEXTURE_IMAGE_UNITS = 0x8B4D, TEXTURE_BINDING_2D = 0x8069,
    ARRAY_BUFFER = 0x8892, ELEMENT_ARRAY_BUFFER = 0x8893, ARRAY_BUFFER_BINDING = 0x8894,
    ELEMENT_ARRAY_BUFFER_BINDING = 0x8895, VERTEX_ARRAY_BINDING = 0x85B5, CURRENT_PROGRAM = 0x8B8D,
    FRAMEBUFFER = 0x8D40, FRAMEBUFFER_BINDING = 0x8CA6, RENDERBUFFER = 0x8D41, RENDERBUFFER_BINDING = 0x8CA7,
    BLEND = 0x0BE2, DEPTH_TEST = 0x0B71, CULL_FACE = 0x0B44, ALPHA_TEST = 0x0BC0, SCISSOR_TEST = 0x0C11,
    STENCIL_TEST = 0x0B90, FOG = 0x0B60, LIGHTING = 0x0B50,
    BLEND_SRC_RGB = 0x80C9, BLEND_DST_RGB = 0x80C8, BLEND_SRC_ALPHA = 0x80CB, BLEND_DST_ALPHA = 0x80CA,
    DEPTH_FUNC = 0x0B74, DEPTH_WRITEMASK = 0x0B72, CULL_FACE_MODE = 0x0B45, FRONT_FACE = 0x0B46,
    ALPHA_TEST_FUNC = 0x0BC1, ALPHA_TEST_REF = 0x0BC2, VIEWPORT = 0x0BA2, SCISSOR_BOX = 0x0C10,
    MATRIX_MODE = 0x0BA0, VERTEX_ARRAY = 0x8074, NORMAL_ARRAY = 0x8075, COLOR_ARRAY = 0x8076,
    TEXTURE_COORD_ARRAY = 0x8078,
};

using PfnGetIntegerv = void(__stdcall*)(unsigned, int*);
using PfnGetFloatv = void(__stdcall*)(unsigned, float*);
using PfnIsEnabled = unsigned char(__stdcall*)(unsigned);
using PfnCap = void(__stdcall*)(unsigned);
using PfnBindTexture = void(__stdcall*)(unsigned, unsigned);
using PfnUnit = void(__stdcall*)(unsigned);
using PfnBind = void(__stdcall*)(unsigned, unsigned);
using PfnBindOne = void(__stdcall*)(unsigned);
using PfnBlendFuncSeparate = void(__stdcall*)(unsigned, unsigned, unsigned, unsigned);
using PfnDepthMask = void(__stdcall*)(unsigned char);
using PfnAlphaFunc = void(__stdcall*)(unsigned, float);
using PfnRect = void(__stdcall*)(int, int, int, int);

struct Gl {
    PfnGetIntegerv getIntegerv;
    PfnGetFloatv getFloatv;
    PfnIsEnabled isEnabled;
    PfnCap enable, disable, enableClient, disableClient;
    PfnBindTexture bindTexture;
    PfnUnit activeTexture, clientActiveTexture;
    PfnBind bindBuffer, bindFramebuffer, bindRenderbuffer;
    PfnBindOne bindVertexArray, useProgram;
    PfnBlendFuncSeparate blendFuncSeparate;
    PfnUnit depthFunc, cullFace, frontFace, matrixMode;
    PfnDepthMask depthMask;
    PfnAlphaFunc alphaFunc;
    PfnRect viewport, scissor;
} gl = {};
bool g_loaded = false;

template <typename T>
void Load(T& out, HMODULE m, const char* name, PROC(WINAPI* gpa)(LPCSTR)) {
    out = reinterpret_cast<T>(GetProcAddress(m, name));
    if (!out && gpa) {
        PROC p = gpa(name);
        if (reinterpret_cast<uintptr_t>(p) > 3 && p != reinterpret_cast<PROC>(-1)) out = reinterpret_cast<T>(p);
    }
}

void LoadGl() {
    g_loaded = true;
    HMODULE m = GetModuleHandleW(L"opengl32.dll");
    if (!m) return;
    auto gpa = reinterpret_cast<PROC(WINAPI*)(LPCSTR)>(GetProcAddress(m, "wglGetProcAddress"));
    Load(gl.getIntegerv, m, "glGetIntegerv", gpa);
    Load(gl.getFloatv, m, "glGetFloatv", gpa);
    Load(gl.isEnabled, m, "glIsEnabled", gpa);
    Load(gl.enable, m, "glEnable", gpa);
    Load(gl.disable, m, "glDisable", gpa);
    Load(gl.enableClient, m, "glEnableClientState", gpa);
    Load(gl.disableClient, m, "glDisableClientState", gpa);
    Load(gl.bindTexture, m, "glBindTexture", gpa);
    Load(gl.activeTexture, m, "glActiveTexture", gpa);
    Load(gl.clientActiveTexture, m, "glClientActiveTexture", gpa);
    Load(gl.bindBuffer, m, "glBindBuffer", gpa);
    Load(gl.bindFramebuffer, m, "glBindFramebuffer", gpa);
    Load(gl.bindRenderbuffer, m, "glBindRenderbuffer", gpa);
    Load(gl.bindVertexArray, m, "glBindVertexArray", gpa);
    Load(gl.useProgram, m, "glUseProgram", gpa);
    Load(gl.blendFuncSeparate, m, "glBlendFuncSeparate", gpa);
    Load(gl.depthFunc, m, "glDepthFunc", gpa);
    Load(gl.cullFace, m, "glCullFace", gpa);
    Load(gl.frontFace, m, "glFrontFace", gpa);
    Load(gl.matrixMode, m, "glMatrixMode", gpa);
    Load(gl.depthMask, m, "glDepthMask", gpa);
    Load(gl.alphaFunc, m, "glAlphaFunc", gpa);
    Load(gl.viewport, m, "glViewport", gpa);
    Load(gl.scissor, m, "glScissor", gpa);
}

// ---- snapshot -------------------------------------------------------------------
constexpr int kMaxUnits = 16;
const unsigned kCaps[] = {BLEND, DEPTH_TEST, CULL_FACE, ALPHA_TEST, SCISSOR_TEST, STENCIL_TEST, FOG, LIGHTING};
const unsigned kClientArrays[] = {VERTEX_ARRAY, NORMAL_ARRAY, COLOR_ARRAY};

struct State {
    bool valid = false;
    int units = 0;
    int activeTexture = TEXTURE0, clientActiveTexture = TEXTURE0;
    int tex2d[kMaxUnits] = {};
    bool tex2dEnabled[kMaxUnits] = {};
    bool texCoordArray[kMaxUnits] = {};
    int arrayBuffer = 0, elementBuffer = 0, vertexArray = 0, program = 0, framebuffer = 0, renderbuffer = 0;
    bool caps[sizeof(kCaps) / sizeof(kCaps[0])] = {};
    bool clientArrays[sizeof(kClientArrays) / sizeof(kClientArrays[0])] = {};
    int blend[4] = {};
    int depthFunc = 0, depthMask = 1, cullMode = 0, frontFace = 0, alphaFunc = 0, matrixMode = 0;
    float alphaRef = 0;
    int viewport[4] = {}, scissor[4] = {};
};
constexpr int kSlots = 16;
State g_slots[kSlots];

int Get(unsigned pname) {
    int v = 0;
    gl.getIntegerv(pname, &v);
    return v;
}

}  // namespace

void GlStateCapture(int slot) {
    State& g_state = g_slots[((slot % kSlots) + kSlots) % kSlots];
    if (!g_loaded) LoadGl();
    if (!gl.getIntegerv || !gl.isEnabled || !gl.bindTexture) return;
    State& s = g_state;
    s.activeTexture = gl.activeTexture ? Get(ACTIVE_TEXTURE) : TEXTURE0;
    s.clientActiveTexture = gl.clientActiveTexture ? Get(CLIENT_ACTIVE_TEXTURE) : TEXTURE0;
    int units = gl.activeTexture ? Get(MAX_COMBINED_TEXTURE_IMAGE_UNITS) : 1;
    if (units <= 0) units = gl.activeTexture ? Get(MAX_TEXTURE_UNITS) : 1;
    s.units = units < 1 ? 1 : units > kMaxUnits ? kMaxUnits : units;
    int ffUnits = gl.activeTexture ? Get(MAX_TEXTURE_UNITS) : 1;  // fixed-function units (enable/coord arrays)
    for (int u = 0; u < s.units; ++u) {
        if (gl.activeTexture) gl.activeTexture(TEXTURE0 + u);
        s.tex2d[u] = Get(TEXTURE_BINDING_2D);
        s.tex2dEnabled[u] = u < ffUnits && gl.isEnabled(TEXTURE_2D);
        if (gl.clientActiveTexture && u < ffUnits) {
            gl.clientActiveTexture(TEXTURE0 + u);
            s.texCoordArray[u] = gl.isEnabled(TEXTURE_COORD_ARRAY) != 0;
        }
    }
    if (gl.activeTexture) gl.activeTexture(s.activeTexture);
    if (gl.clientActiveTexture) gl.clientActiveTexture(s.clientActiveTexture);

    s.arrayBuffer = gl.bindBuffer ? Get(ARRAY_BUFFER_BINDING) : 0;
    s.vertexArray = gl.bindVertexArray ? Get(VERTEX_ARRAY_BINDING) : 0;
    s.elementBuffer = gl.bindBuffer ? Get(ELEMENT_ARRAY_BUFFER_BINDING) : 0;
    s.program = gl.useProgram ? Get(CURRENT_PROGRAM) : 0;
    s.framebuffer = gl.bindFramebuffer ? Get(FRAMEBUFFER_BINDING) : 0;
    s.renderbuffer = gl.bindRenderbuffer ? Get(RENDERBUFFER_BINDING) : 0;
    for (size_t i = 0; i < sizeof(kCaps) / sizeof(kCaps[0]); ++i) s.caps[i] = gl.isEnabled(kCaps[i]) != 0;
    for (size_t i = 0; i < sizeof(kClientArrays) / sizeof(kClientArrays[0]); ++i)
        s.clientArrays[i] = gl.isEnabled(kClientArrays[i]) != 0;
    s.blend[0] = Get(BLEND_SRC_RGB);
    s.blend[1] = Get(BLEND_DST_RGB);
    s.blend[2] = Get(BLEND_SRC_ALPHA);
    s.blend[3] = Get(BLEND_DST_ALPHA);
    s.depthFunc = Get(DEPTH_FUNC);
    s.depthMask = Get(DEPTH_WRITEMASK);
    s.cullMode = Get(CULL_FACE_MODE);
    s.frontFace = Get(FRONT_FACE);
    s.alphaFunc = Get(ALPHA_TEST_FUNC);
    if (gl.getFloatv) gl.getFloatv(ALPHA_TEST_REF, &s.alphaRef);
    s.matrixMode = Get(MATRIX_MODE);
    gl.getIntegerv(VIEWPORT, s.viewport);
    gl.getIntegerv(SCISSOR_BOX, s.scissor);
    s.valid = true;
}

void GlStateRestore(int slot) {
    const State& g_state = g_slots[((slot % kSlots) + kSlots) % kSlots];
    const State& s = g_state;
    if (!s.valid || !g_loaded) return;
    auto setCap = [](unsigned cap, bool on) { on ? gl.enable(cap) : gl.disable(cap); };
    int ffUnits = gl.activeTexture ? Get(MAX_TEXTURE_UNITS) : 1;
    for (int u = 0; u < s.units; ++u) {
        if (gl.activeTexture) gl.activeTexture(TEXTURE0 + u);
        gl.bindTexture(TEXTURE_2D, (unsigned)s.tex2d[u]);
        if (u < ffUnits) setCap(TEXTURE_2D, s.tex2dEnabled[u]);
        if (gl.clientActiveTexture && u < ffUnits) {
            gl.clientActiveTexture(TEXTURE0 + u);
            s.texCoordArray[u] ? gl.enableClient(TEXTURE_COORD_ARRAY) : gl.disableClient(TEXTURE_COORD_ARRAY);
        }
    }
    if (gl.activeTexture) gl.activeTexture((unsigned)s.activeTexture);
    if (gl.clientActiveTexture) gl.clientActiveTexture((unsigned)s.clientActiveTexture);

    if (gl.bindVertexArray) gl.bindVertexArray((unsigned)s.vertexArray);  // before the element buffer (VAO state)
    if (gl.bindBuffer) {
        gl.bindBuffer(ARRAY_BUFFER, (unsigned)s.arrayBuffer);
        gl.bindBuffer(ELEMENT_ARRAY_BUFFER, (unsigned)s.elementBuffer);
    }
    if (gl.useProgram) gl.useProgram((unsigned)s.program);
    if (gl.bindFramebuffer) gl.bindFramebuffer(FRAMEBUFFER, (unsigned)s.framebuffer);
    if (gl.bindRenderbuffer) gl.bindRenderbuffer(RENDERBUFFER, (unsigned)s.renderbuffer);
    for (size_t i = 0; i < sizeof(kCaps) / sizeof(kCaps[0]); ++i) setCap(kCaps[i], s.caps[i]);
    for (size_t i = 0; i < sizeof(kClientArrays) / sizeof(kClientArrays[0]); ++i)
        s.clientArrays[i] ? gl.enableClient(kClientArrays[i]) : gl.disableClient(kClientArrays[i]);
    if (gl.blendFuncSeparate) gl.blendFuncSeparate(s.blend[0], s.blend[1], s.blend[2], s.blend[3]);
    gl.depthFunc((unsigned)s.depthFunc);
    gl.depthMask((unsigned char)(s.depthMask != 0));
    gl.cullFace((unsigned)s.cullMode);
    gl.frontFace((unsigned)s.frontFace);
    if (gl.alphaFunc) gl.alphaFunc((unsigned)s.alphaFunc, s.alphaRef);
    gl.matrixMode((unsigned)s.matrixMode);
    gl.viewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    gl.scissor(s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3]);
}

}  // namespace mod

