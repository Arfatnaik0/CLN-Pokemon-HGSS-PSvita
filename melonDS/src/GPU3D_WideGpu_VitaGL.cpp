// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 ssrecomp / FullDex / PS Vita port contributors.
// Modified 2026-11-28 for native-resolution foliage rendering and scene handoff.
// PS Vita SGX543MP4+ hardware 3D renderer for ssrecomp widescreen view (via vitaGL / GLES2).
#include "GPU3D_WideGpu_VitaGL.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "GPU.h"
#include "GPU3D.h"

#ifdef __vita__
#include <vitaGL.h>
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

namespace melonDS::VitaGLWide
{
namespace
{
struct VitaGLVert
{
    float px, py, pz, pw;
    float r, g, b, a;
    float u, v, fog, mode; // mode: 0=modulate, 1=decal, 2=untextured
};
static_assert(sizeof(VitaGLVert) == 48, "VitaGLVert stride");

struct VitaGLBatch
{
    u32 first = 0;
    u32 count = 0;
    u64 texKey = 0;       // 0 = untextured (white dummy tex)
    u8 pixels = 0;        // 0=all, 1=opaque only, 2=translucent only
    bool fullAlpha = false; // polygon alpha is one
    bool decal = false;     // texture alpha controls color only
    bool unfogged = false;
    bool early = false;   // opaque & never discards -> no-discard shader (hardware HSR)
    bool depthLequal = false;
    bool depthWrite = true;
    u8 polyId = 0;        // translucent polygon ID + 1 (1..64)
};

struct PendingTexUpload
{
    u64 key = 0;
    u16 w = 0;
    u16 h = 0;
    u8 wrapS = 0;         // 0=clamp, 1=repeat, 2=mirror
    u8 wrapT = 0;
    bool allOpaque = true;
    bool binaryAlpha = true;
    std::vector<u32> rgba;
};

struct VitaGLScene
{
    int w = 0;
    int h = 0;
    u64 serial = 0;
    bool valid = false;
    bool wDepth = false;
    bool blendEnabled = false;
    bool usesTranslucentIds = false;
    float alphaRef = 0.0f;
    float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
    float clearDepthVal = 1.0f;
    u8 clearStencil = 0;
    float fogColor[3] = { 0.f, 0.f, 0.f };
    std::vector<VitaGLVert> verts;
    std::vector<VitaGLBatch> batches;
};

struct CpuTexMeta
{
    u64 key = 0;
    u32 tex0 = 0, tex1 = 0, pal0 = 0, pal1 = 0;
    u64 lastBuild = 0;
    bool occupied = false;
    bool valid = false;
};

static inline u32 HashTexKey(u64 key) noexcept
{
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 33;
    return (u32)key;
}

static inline float FastInvSqrt(float x) noexcept
{
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    float32x2_t vx = vdup_n_f32(x);
    float32x2_t est = vrsqrte_f32(vx);
    est = vmul_f32(est, vrsqrts_f32(vmul_f32(vx, est), est));
    return vget_lane_f32(est, 0);
#else
    return 1.0f / std::sqrt(x);
#endif
}

std::atomic<bool> g_enabled { false };
std::mutex g_sceneMutex;
constexpr int kNumSceneSlots = 6;
VitaGLScene g_scenes[kNumSceneSlots];
int g_pendingIdx = -1;
int g_frontIdx = -1;
int g_prevFrontIdx = -1;
int g_renderIdx = -1;
std::atomic<u64> g_frontSerial { 0 };
std::atomic<bool> g_hasScene { false };

// Thread-safe FIFO of decoded DS textures awaiting glTexImage2D on Core 2 (never dropped if a frame skips!)
std::mutex g_uploadMutex;
std::vector<PendingTexUpload> g_pendingUploads;
std::vector<u64> g_pendingEvictKeys;
bool g_pendingClearGlCache = false;

// Flat open-addressing CPU texture metadata cache (zero heap allocations, L2-resident on Cortex-A9).
constexpr u32 kCpuTexCap = 1024;
constexpr u32 kCpuTexMask = kCpuTexCap - 1u;
CpuTexMeta g_cpuTexTable[kCpuTexCap];
u32 g_cpuTexCount = 0;
u64 g_buildCounter = 0;
u64 g_dirtyTexBlocks[16] = {};
u64 g_dirtyPalBlocks[4] = {};
bool g_anyTexDirty = true;
bool g_hintAllFullViewport = false;
bool g_hintAnyExtended = true;

CpuTexMeta* FindOrInsertCpuTex(u64 key) noexcept
{
    u32 idx = HashTexKey(key) & kCpuTexMask;
    u32 firstFree = kCpuTexCap;
    for (u32 step = 0; step < kCpuTexCap; step++)
    {
        CpuTexMeta& e = g_cpuTexTable[idx];
        if (!e.occupied)
        {
            u32 ins = (firstFree < kCpuTexCap) ? firstFree : idx;
            CpuTexMeta& dst = g_cpuTexTable[ins];
            dst = {};
            dst.key = key;
            dst.occupied = true;
            g_cpuTexCount++;
            return &dst;
        }
        if (e.key == key) return &e;
        idx = (idx + 1u) & kCpuTexMask;
    }
    return nullptr;
}

void RebuildCpuTexTable() noexcept
{
    static CpuTexMeta tmp[kCpuTexCap];
    u32 n = 0;
    for (u32 i = 0; i < kCpuTexCap; i++)
    {
        if (g_cpuTexTable[i].occupied)
            tmp[n++] = g_cpuTexTable[i];
        g_cpuTexTable[i].occupied = false;
    }
    g_cpuTexCount = 0;
    for (u32 i = 0; i < n; i++)
    {
        u32 idx = HashTexKey(tmp[i].key) & kCpuTexMask;
        while (g_cpuTexTable[idx].occupied) idx = (idx + 1u) & kCpuTexMask;
        g_cpuTexTable[idx] = tmp[i];
        g_cpuTexCount++;
    }
}

void SourceRanges(u32 texParam, u32 texPal, u32& tex0, u32& tex1, u32& pal0, u32& pal1)
{
    const u32 vramaddr = (texParam & 0xFFFFu) << 3;
    const u32 texels = (8u << ((texParam >> 20) & 7u)) * (8u << ((texParam >> 23) & 7u));
    switch ((texParam >> 26) & 7u)
    {
    case 1: tex0 = vramaddr; tex1 = vramaddr + texels; pal0 = texPal << 4; pal1 = pal0 + 64; break;
    case 2: tex0 = vramaddr; tex1 = vramaddr + texels / 4; pal0 = texPal << 3; pal1 = pal0 + 8; break;
    case 3: tex0 = vramaddr; tex1 = vramaddr + texels / 2; pal0 = texPal << 4; pal1 = pal0 + 32; break;
    case 4: tex0 = vramaddr; tex1 = vramaddr + texels; pal0 = texPal << 4; pal1 = pal0 + 512; break;
    case 6: tex0 = vramaddr; tex1 = vramaddr + texels; pal0 = texPal << 4; pal1 = pal0 + 16; break;
    case 7: tex0 = vramaddr; tex1 = vramaddr + texels * 2; pal0 = pal1 = 0; break;
    default: tex0 = 0; tex1 = 512 * 1024; pal0 = 0; pal1 = 128 * 1024; break;
    }
}

bool AnyBlockChanged(const u64* blocks, u32 words, u32 from, u32 to)
{
    if (to <= from) return false;
    const u32 mask = words * 64u * 512u - 1u;
    if (to - from > mask) return true;
    for (u32 a = from & ~511u; a < to; a += 512u)
    {
        const u32 b = (a & mask) >> 9;
        if (blocks[b >> 6] & (1ull << (b & 63u))) return true;
    }
    return false;
}

void DecodeTextureRGBA8(const u8* texMem, const u8* palMem, u32 texParam, u32 texPal, PendingTexUpload& up)
{
    u32 alphaAnd = 31, partial = 0;
    u32* out = up.rgba.data();
    auto tex8 = [&](u32 a) -> u32 { return texMem[a & 0x7FFFFu]; };
    auto tex16 = [&](u32 a) -> u32 { a &= 0x7FFFEu; return (u32)texMem[a] | ((u32)texMem[a + 1] << 8); };
    auto pal16 = [&](u32 a) -> u32 { a &= 0x1FFFEu; return (u32)palMem[a] | ((u32)palMem[a + 1] << 8); };
    const u32 vramaddr = (texParam & 0xFFFFu) << 3;
    const int width = 8 << ((texParam >> 20) & 7u);
    const int height = 8 << ((texParam >> 23) & 7u);
    const u32 alpha0 = (texParam & (1u << 29)) ? 0u : 31u;
    const u32 format = (texParam >> 26) & 7u;

    for (int t = 0; t < height; t++)
    {
        for (int s = 0; s < width; s++)
        {
            const u32 pos = (u32)(t * width + s);
            u32 color = 0, alpha = 31;
            switch (format)
            {
            case 1: // A3I5
            {
                const u32 pixel = tex8(vramaddr + pos);
                color = pal16((texPal << 4) + ((pixel & 0x1Fu) << 1));
                alpha = ((pixel >> 3) & 0x1Cu) + (pixel >> 6);
                break;
            }
            case 2: // 4-color
            {
                const u32 pixel = (tex8(vramaddr + (pos >> 2)) >> ((s & 3) << 1)) & 3u;
                color = pal16((texPal << 3) + (pixel << 1));
                alpha = pixel == 0 ? alpha0 : 31u;
                break;
            }
            case 3: // 16-color
            {
                u32 pixel = tex8(vramaddr + (pos >> 1));
                pixel = (s & 1) ? (pixel >> 4) : (pixel & 0xFu);
                color = pal16((texPal << 4) + (pixel << 1));
                alpha = pixel == 0 ? alpha0 : 31u;
                break;
            }
            case 4: // 256-color
            {
                const u32 pixel = tex8(vramaddr + pos);
                color = pal16((texPal << 4) + (pixel << 1));
                alpha = pixel == 0 ? alpha0 : 31u;
                break;
            }
            case 5: // 4x4 texel compressed
            {
                u32 addr = vramaddr + (u32)(t & 0x3FC) * (u32)(width >> 2) + (u32)(s & 0x3FC) + (u32)(t & 3);
                addr &= 0x7FFFFu;
                u32 slot1addr = 0x20000u + ((addr & 0x1FFFCu) >> 1);
                if (addr >= 0x40000u) slot1addr += 0x10000u;
                const u32 val = (addr >= 0x20000u && addr < 0x40000u) ? 0u : (tex8(addr) >> (2 * (s & 3)));
                const u32 palinfo = tex16(slot1addr);
                const u32 paloffset = (palinfo & 0x3FFFu) << 2;
                const u32 base = texPal << 4;
                const u32 mode = palinfo >> 14;
                const u32 c0 = pal16(base + paloffset);
                const u32 c1 = pal16(base + paloffset + 2);
                switch (val & 3u)
                {
                case 0: color = c0; break;
                case 1: color = c1; break;
                case 2:
                    if (mode == 1)
                        color = (((c0 & 0x1Fu) + (c1 & 0x1Fu)) >> 1) |
                                ((((c0 & 0x3E0u) + (c1 & 0x3E0u)) >> 1) & 0x3E0u) |
                                ((((c0 & 0x7C00u) + (c1 & 0x7C00u)) >> 1) & 0x7C00u);
                    else if (mode == 3)
                        color = (((c0 & 0x1Fu) * 5u + (c1 & 0x1Fu) * 3u) >> 3) |
                                ((((c0 & 0x3E0u) * 5u + (c1 & 0x3E0u) * 3u) >> 3) & 0x3E0u) |
                                ((((c0 & 0x7C00u) * 5u + (c1 & 0x7C00u) * 3u) >> 3) & 0x7C00u);
                    else
                        color = pal16(base + paloffset + 4);
                    break;
                default:
                    if (mode == 2)
                        color = pal16(base + paloffset + 6);
                    else if (mode == 3)
                        color = (((c0 & 0x1Fu) * 3u + (c1 & 0x1Fu) * 5u) >> 3) |
                                ((((c0 & 0x3E0u) * 3u + (c1 & 0x3E0u) * 5u) >> 3) & 0x3E0u) |
                                ((((c0 & 0x7C00u) * 3u + (c1 & 0x7C00u) * 5u) >> 3) & 0x7C00u);
                    else
                    {
                        color = 0;
                        alpha = 0;
                    }
                    break;
                }
                break;
            }
            case 6: // A5I3
            {
                const u32 pixel = tex8(vramaddr + pos);
                color = pal16((texPal << 4) + ((pixel & 7u) << 1));
                alpha = pixel >> 3;
                break;
            }
            case 7: // Direct 16-bit
                color = tex16(vramaddr + (pos << 1));
                alpha = (color & 0x8000u) ? 31u : 0u;
                break;
            default:
                break;
            }
            const u32 r5 = color & 0x1Fu;
            const u32 g5 = (color >> 5) & 0x1Fu;
            const u32 b5 = (color >> 10) & 0x1Fu;
            const u32 r8 = (r5 << 3) | (r5 >> 2);
            const u32 g8 = (g5 << 3) | (g5 >> 2);
            const u32 b8 = (b5 << 3) | (b5 >> 2);
            alphaAnd &= alpha;
            partial |= (alpha != 0u && alpha != 31u);
            const u32 a8 = (alpha << 3) | (alpha >> 2);
            out[pos] = r8 | (g8 << 8) | (b8 << 16) | (a8 << 24);
        }
    }
    up.allOpaque = alphaAnd == 31u;
    up.binaryAlpha = partial == 0;
}

inline float EvalFogFactor(u32 z, u32 fogOffset, u32 fogShift, const u8* fogDensity)
{
    u32 id, frac;
    if (z < fogOffset)
    {
        id = 0;
        frac = 0;
    }
    else
    {
        u32 dz = ((z - fogOffset) >> 2) << fogShift;
        id = dz >> 17;
        if (id >= 32u)
        {
            id = 32u;
            frac = 0;
        }
        else
        {
            frac = dz & 0x1FFFFu;
        }
    }
    u32 density = ((u32)fogDensity[id] * (0x20000u - frac) + (u32)fogDensity[id + 1] * frac) >> 17;
    if (density >= 127u) density = 128u;
    return (float)density * (1.0f / 128.0f);
}

#ifdef __vita__
// Display-thread-only (Core 2) vitaGL resources!
struct GlTexEntry
{
    GLuint id = 0;
    u16 w = 0;
    u16 h = 0;
    u64 lastFrame = 0;
    bool allOpaque = true, binaryAlpha = true;
};

struct GlState
{
    bool initialized = false;
    bool failed = false;
    GLuint progModulate = 0, progCutout = 0;
    GLuint progOpaque = 0;
    GLuint progAlpha = 0;
    GLint locOpTex = -1, locOpFade = -1, locOpFog = -1;
    GLint locAlTex = -1, locAlFade = -1, locAlFog = -1, locAlRange = -1;
    GLuint whiteTex = 0;
    static constexpr int kVboRing = 6;
    GLuint vbos[kVboRing] = {};
    size_t vboCap[kVboRing] = {};
    int vboIdx = 0;
    u64 frameCounter = 0;
    std::unordered_map<u64, GlTexEntry> texCache;
};
GlState g_gl;

static const char* kVertCg =
    "struct _VOut {\n"
    "  float4 v_color : COLOR;\n"
    "  float4 v_uv : TEXCOORD0;\n"
    "  float4 position : POSITION;\n"
    "};\n"
    "_VOut main(float4 a_pos, float4 a_color, float4 a_uv) {\n"
    "  _VOut OUT;\n"
    "  OUT.position = a_pos;\n"
    "  OUT.v_color = a_color;\n"
    "  OUT.v_uv = a_uv;\n"
    "  return OUT;\n"
    "}\n";

static const char* kFragOpaqueCg =
    "float4 main(\n"
    "  uniform sampler2D u_tex,\n"
    "  uniform float4 u_fade,\n"
    "  uniform float4 u_fogColor,\n"
    "  float4 v_color : COLOR,\n"
    "  float4 v_uv : TEXCOORD0\n"
    ") : COLOR {\n"
    "  float4 tc = tex2D(u_tex, v_uv.xy);\n"
    "  float3 rgb = (v_uv.w > 1.5) ? v_color.rgb :\n"
    "               ((v_uv.w > 0.5) ? lerp(v_color.rgb, tc.rgb, tc.a) : (tc.rgb * v_color.rgb));\n"
    "  rgb = lerp(rgb, u_fogColor.rgb, v_uv.z);\n"
    "  return float4(rgb * u_fade.rgb + u_fade.aaa, 1.0);\n"
    "}\n";

static const char* kFragAlphaCg =
    "float4 main(\n"
    "  uniform sampler2D u_tex,\n"
    "  uniform float4 u_fade,\n"
    "  uniform float4 u_fogColor,\n"
    "  uniform float4 u_alphaRange,\n"
    "  float4 v_color : COLOR,\n"
    "  float4 v_uv : TEXCOORD0\n"
    ") : COLOR {\n"
    "  float4 tc = tex2D(u_tex, v_uv.xy);\n"
    "  float isUntex = step(1.5, v_uv.w);\n"
    "  float isDecal = step(0.5, v_uv.w) * (1.0 - isUntex);\n"
    "  float3 rgb = (isUntex > 0.5) ? v_color.rgb :\n"
    "               ((isDecal > 0.5) ? lerp(v_color.rgb, tc.rgb, tc.a) : (tc.rgb * v_color.rgb));\n"
    "  float a = (isUntex > 0.5 || isDecal > 0.5) ? v_color.a : (tc.a * v_color.a);\n"
    "  if (a <= u_alphaRange.x || a > u_alphaRange.y) discard;\n"
    "  rgb = lerp(rgb, u_fogColor.rgb, v_uv.z);\n"
    "  return float4(rgb * u_fade.rgb + u_fade.aaa, a);\n"
    "}\n";

GLuint CompileCgShader(GLenum type, const char* src, const char* tag)
{
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512] = {};
        GLsizei len = 0;
        glGetShaderInfoLog(sh, sizeof(log) - 1, &len, log);
        fprintf(stderr, "[vitagl3d] shader %s compile failed: %s\n", tag, log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

GLuint LinkCgProgram(GLuint vs, GLuint fs, const char* tag)
{
    GLuint prog = glCreateProgram();
    if (!prog) return 0;
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "a_pos");
    glBindAttribLocation(prog, 1, "a_color");
    glBindAttribLocation(prog, 2, "a_uv");
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[512] = {};
        GLsizei len = 0;
        glGetProgramInfoLog(prog, sizeof(log) - 1, &len, log);
        fprintf(stderr, "[vitagl3d] program %s link failed: %s\n", tag, log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

bool InitGL()
{
    if (g_gl.initialized) return !g_gl.failed;
    g_gl.initialized = true;

    GLuint vs = CompileCgShader(GL_CG_VERTEX_SHADER_EXT, kVertCg, "wide_vs");
    GLuint fsOp = CompileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kFragOpaqueCg, "wide_fs_opaque");
    GLuint fsAl = CompileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kFragAlphaCg, "wide_fs_alpha");
    if (!vs || !fsOp || !fsAl)
    {
        if (vs) glDeleteShader(vs);
        if (fsOp) glDeleteShader(fsOp);
        if (fsAl) glDeleteShader(fsAl);
        g_gl.failed = true;
        g_enabled.store(false, std::memory_order_release);
        return false;
    }

    g_gl.progOpaque = LinkCgProgram(vs, fsOp, "wide_opaque");
    g_gl.progAlpha = LinkCgProgram(vs, fsAl, "wide_alpha");
    // Plain modulated geometry dominates field scenes. These optional shaders
    // avoid evaluating decal, fog and fade for every native-resolution fragment.
    auto linkModulate = [&](bool cutout) {
        const char* code = cutout
            ? "float4 main(uniform sampler2D u_tex, float4 c : COLOR, float4 uv : TEXCOORD0) : COLOR {"
              " float4 t = tex2D(u_tex, uv.xy); if (t.a < 0.5) discard; return float4(t.rgb * c.rgb, 1.0); }"
            : "float4 main(uniform sampler2D u_tex, float4 c : COLOR, float4 uv : TEXCOORD0) : COLOR {"
              " return float4(tex2D(u_tex, uv.xy).rgb * c.rgb, 1.0); }";
        const char* tag = cutout ? "wide_cutout" : "wide_modulate";
        GLuint fs = CompileCgShader(GL_CG_FRAGMENT_SHADER_EXT, code, tag);
        if (!fs) return GLuint(0);
        GLuint prog = LinkCgProgram(vs, fs, tag);
        glDeleteShader(fs);
        return prog;
    };
    if (g_gl.progOpaque && g_gl.progAlpha)
    {
        g_gl.progModulate = linkModulate(false);
        g_gl.progCutout = linkModulate(true);
    }
    glDeleteShader(vs);
    glDeleteShader(fsOp);
    glDeleteShader(fsAl);
    if (!g_gl.progOpaque || !g_gl.progAlpha)
    {
        if (g_gl.progOpaque) glDeleteProgram(g_gl.progOpaque);
        if (g_gl.progAlpha) glDeleteProgram(g_gl.progAlpha);
        g_gl.progOpaque = g_gl.progAlpha = 0;
        g_gl.failed = true;
        g_enabled.store(false, std::memory_order_release);
        return false;
    }

    g_gl.locOpTex = glGetUniformLocation(g_gl.progOpaque, "u_tex");
    g_gl.locOpFade = glGetUniformLocation(g_gl.progOpaque, "u_fade");
    g_gl.locOpFog = glGetUniformLocation(g_gl.progOpaque, "u_fogColor");

    g_gl.locAlTex = glGetUniformLocation(g_gl.progAlpha, "u_tex");
    g_gl.locAlFade = glGetUniformLocation(g_gl.progAlpha, "u_fade");
    g_gl.locAlFog = glGetUniformLocation(g_gl.progAlpha, "u_fogColor");
    g_gl.locAlRange = glGetUniformLocation(g_gl.progAlpha, "u_alphaRange");

    glGenTextures(1, &g_gl.whiteTex);
    glBindTexture(GL_TEXTURE_2D, g_gl.whiteTex);
    const u32 white = 0xFFFFFFFFu;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenBuffers(GlState::kVboRing, g_gl.vbos);
    memset(g_gl.vboCap, 0, sizeof(g_gl.vboCap));
    fprintf(stderr, "[vitagl3d] SGX543MP4+ hardware 3D shaders ready (progOp=%u progAl=%u)\n",
            (unsigned)g_gl.progOpaque, (unsigned)g_gl.progAlpha);
    return true;
}

GLenum WrapModeGL(u8 wrap)
{
    if (wrap == 1) return GL_REPEAT;
#ifdef GL_MIRRORED_REPEAT
    if (wrap == 2) return GL_MIRRORED_REPEAT;
#endif
    return GL_CLAMP_TO_EDGE;
}

void UploadPendingTextures(const std::vector<PendingTexUpload>& uploads, const std::vector<u64>& evictKeys, bool clearFirst)
{
    if (clearFirst)
    {
        for (auto& kv : g_gl.texCache)
            if (kv.second.id) glDeleteTextures(1, &kv.second.id);
        g_gl.texCache.clear();
    }
    else if (!evictKeys.empty())
    {
        for (u64 key : evictKeys)
        {
            auto it = g_gl.texCache.find(key);
            if (it != g_gl.texCache.end() && (g_gl.frameCounter - it->second.lastFrame) > 6)
            {
                if (it->second.id) glDeleteTextures(1, &it->second.id);
                g_gl.texCache.erase(it);
            }
        }
    }
    if (uploads.empty()) return;
    for (const PendingTexUpload& up : uploads)
    {
        auto it = g_gl.texCache.find(up.key);
        GLuint tid = 0;
        bool reuseInPlace = false;
        if (it != g_gl.texCache.end())
        {
            // Reuse existing GPU texture in-place if idle > 5 frames (outside vitaGL's <=4 purge window);
            // otherwise orphan via delete+gen so in-flight GPU reads are never stalled.
            if (it->second.w == up.w && it->second.h == up.h &&
                (g_gl.frameCounter - it->second.lastFrame) > 5)
            {
                tid = it->second.id;
                reuseInPlace = true;
            }
            else
            {
                glDeleteTextures(1, &it->second.id);
                glGenTextures(1, &tid);
                it->second.id = tid;
                it->second.w = up.w;
                it->second.h = up.h;
            }
            it->second.lastFrame = g_gl.frameCounter;
        }
        else
        {
            glGenTextures(1, &tid);
            g_gl.texCache[up.key] = { tid, up.w, up.h, g_gl.frameCounter };
        }
        auto& entry = g_gl.texCache.at(up.key);
        entry.allOpaque = up.allOpaque;
        entry.binaryAlpha = up.binaryAlpha;
        glBindTexture(GL_TEXTURE_2D, tid);
        if (reuseInPlace)
        {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, up.w, up.h, GL_RGBA, GL_UNSIGNED_BYTE, up.rgba.data());
        }
        else
        {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, WrapModeGL(up.wrapS));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, WrapModeGL(up.wrapT));
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, up.w, up.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, up.rgba.data());
        }
    }
}
#endif // __vita__
} // namespace

void SetEnabled(bool enabled)
{
    g_enabled.store(enabled, std::memory_order_release);
}

bool IsEnabled()
{
    return g_enabled.load(std::memory_order_acquire);
}

void PrewarmGL()
{
#ifdef __vita__
    if (g_enabled.load(std::memory_order_acquire))
        InitGL();
#endif
}

void NoteTexChanges(const u64* texBlocks16, const u64* palBlocks4)
{
    if (!texBlocks16 || !palBlocks4) return;
    bool any = false;
    for (int i = 0; i < 16; i++)
    {
        if (texBlocks16[i]) { g_dirtyTexBlocks[i] |= texBlocks16[i]; any = true; }
    }
    for (int i = 0; i < 4; i++)
    {
        if (palBlocks4[i]) { g_dirtyPalBlocks[i] |= palBlocks4[i]; any = true; }
    }
    if (any) g_anyTexDirty = true;
}

void CaptureRenderRegs(const GPU& gpu, RenderRegs& out)
{
    const GPU3D& g = gpu.GPU3D;
    out.RenderDispCnt = g.RenderDispCnt;
    out.RenderAlphaRef = g.RenderAlphaRef;
    out.RenderClearAttr1 = g.RenderClearAttr1;
    out.RenderClearAttr2 = g.RenderClearAttr2;
    out.RenderFogColor = g.RenderFogColor;
    out.RenderFogOffset = g.RenderFogOffset;
    out.RenderFogShift = g.RenderFogShift;
    memcpy(out.RenderFogDensityTable, g.RenderFogDensityTable, sizeof(out.RenderFogDensityTable));
    memcpy(out.RenderToonTable, g.RenderToonTable, sizeof(out.RenderToonTable));
    out.TexMem = gpu.VRAMFlat_Texture;
    out.PalMem = gpu.VRAMFlat_TexPal;
}

void SetReplayHints(bool allFullViewport, bool anyExtended)
{
    g_hintAllFullViewport = allFullViewport;
    g_hintAnyExtended = anyExtended;
}

bool BuildScene(const GPU& gpu, Polygon* const* list, u32 count, int W, int H)
{
    RenderRegs regs;
    CaptureRenderRegs(gpu, regs);
    return BuildSceneRegs(regs, list, count, W, H);
}

bool BuildSceneRegs(const RenderRegs& g, Polygon* const* list, u32 count, int W, int H)
{
#ifndef __vita__
    (void)g; (void)list; (void)count; (void)W; (void)H;
    return false;
#else
    if (!g_enabled.load(std::memory_order_acquire) || W <= 0 || H <= 0) return false;

    // Pick the oldest (lowest serial) free 6-buffer slot not currently held as pending,
    // front, prev-front (for 2-slot frameAhead), or rendering.
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        u64 oldestSerial = ~0ull;
        for (int i = 0; i < kNumSceneSlots; i++)
        {
            if (i == g_pendingIdx || i == g_frontIdx || i == g_prevFrontIdx || i == g_renderIdx)
                continue;
            const u64 s = g_scenes[i].valid ? g_scenes[i].serial : 0ull;
            if (s < oldestSerial)
            {
                oldestSerial = s;
                slot = i;
            }
        }
        if (slot < 0) return false;
        // A queued draw can still ask for an old serial. Retire it before the
        // builder releases the mutex and mutates this slot's vertex vectors.
        g_scenes[slot].valid = false;
        g_scenes[slot].serial = 0;
    }

    VitaGLScene& sc = g_scenes[slot];
    sc.w = W;
    sc.h = H;
    sc.usesTranslucentIds = false;
    sc.verts.clear();
    sc.batches.clear();
    std::vector<PendingTexUpload> newUploads;
    std::vector<u64> newEvicts;
    g_buildCounter++;

    // Keep CPU & GL texture caches synchronized via safe LRU eviction (never wipe in-flight Frame N textures!)
    if (g_cpuTexCount > 512u)
    {
        bool evicted = false;
        for (u32 i = 0; i < kCpuTexCap; i++)
        {
            CpuTexMeta& m = g_cpuTexTable[i];
            if (m.occupied && (g_buildCounter - m.lastBuild) >= 16u)
            {
                newEvicts.push_back(m.key);
                m.occupied = false;
                m.valid = false;
                evicted = true;
            }
        }
        if (evicted) RebuildCpuTexTable();
    }

    // Invalidate any CPU texture metadata whose 512-byte VRAM source blocks changed
    if (g_anyTexDirty)
    {
        for (u32 i = 0; i < kCpuTexCap; i++)
        {
            CpuTexMeta& m = g_cpuTexTable[i];
            if (m.occupied && m.valid &&
                (AnyBlockChanged(g_dirtyTexBlocks, 16, m.tex0, m.tex1) ||
                 AnyBlockChanged(g_dirtyPalBlocks, 4, m.pal0, m.pal1)))
            {
                m.valid = false;
            }
        }
        memset(g_dirtyTexBlocks, 0, sizeof(g_dirtyTexBlocks));
        memset(g_dirtyPalBlocks, 0, sizeof(g_dirtyPalBlocks));
        g_anyTexDirty = false;
    }

    const u32 dispCnt = g.RenderDispCnt;
    const bool texturing = (dispCnt & 1u) != 0;
    const bool highlightMode = (dispCnt & 2u) != 0;
    const bool alphaTest = (dispCnt & 4u) != 0;
    const bool blendEnabled = (dispCnt & 8u) != 0;
    const bool fogEnabled = (dispCnt & (1u << 7)) != 0;
    const bool fogColorOn = !(dispCnt & (1u << 6));
    sc.blendEnabled = blendEnabled;
    sc.alphaRef = alphaTest ? ((float)g.RenderAlphaRef / 31.0f) : 0.0f;

    const u32 a1 = g.RenderClearAttr1;
    const u32 clearAlpha = (a1 >> 16) & 0x1Fu;
    if (clearAlpha)
    {
        const u32 r = (a1 << 3) & 0xF8u;
        const u32 gr = (a1 >> 2) & 0xF8u;
        const u32 b = (a1 >> 7) & 0xF8u;
        sc.clearColor[0] = (float)(r | (r >> 5)) * (1.0f / 255.0f);
        sc.clearColor[1] = (float)(gr | (gr >> 5)) * (1.0f / 255.0f);
        sc.clearColor[2] = (float)(b | (b >> 5)) * (1.0f / 255.0f);
        sc.clearColor[3] = 1.0f;
    }
    else
    {
        sc.clearColor[0] = sc.clearColor[1] = sc.clearColor[2] = sc.clearColor[3] = 0.0f;
    }

    const u32 clearDepth = ((g.RenderClearAttr2 & 0x7FFFu) * 0x200u) + 0x1FFu;
    sc.wDepth = false;
    for (u32 i = 0; i < count; i++)
    {
        if (list[i]) { sc.wDepth = list[i]->WBuffer; break; }
    }
    // In GLES2 [-1, 1] NDC (without glClipControl), raw 1/W values for world W (~65K..262K)
    // collapse into ~7 bits of depth precision. Scaling 1/W by a positive frame-constant wScale
    // preserves exact linear screen-space 1/W ordering while utilizing the full 24-bit depth buffer.
    float wScale = 1.0f;
    if (sc.wDepth)
    {
        float minFrameW = (float)std::max<u32>(clearDepth, 1u);
        for (u32 i = 0; i < count; i++)
        {
            const Polygon* poly = list[i];
            if (!poly || poly->Degenerate || poly->IsShadowMask || poly->IsShadow ||
                poly->Type != 0 || poly->NumVertices < 3)
                continue;
            const u32 nv = std::min<u32>(poly->NumVertices, 10u);
            for (u32 k = 0; k < nv; k++)
            {
                const float wz = (float)poly->FinalZ[k];
                if (wz >= 1.0f && wz < minFrameW) minFrameW = wz;
            }
        }
        wScale = std::max(1.0f, 0.5f * minFrameW);
    }
    sc.clearDepthVal = sc.wDepth
        ? std::min(1.0f, wScale / (float)std::max<u32>(clearDepth, 1u))
        : ((float)clearDepth * (1.0f / 16777216.0f));
    sc.clearStencil = clearAlpha ? 0x80u : 0u;

    const u32 fc = g.RenderFogColor;
    {
        const u32 fr = (fc << 3) & 0xF8u;
        const u32 fg = (fc >> 2) & 0xF8u;
        const u32 fb = (fc >> 7) & 0xF8u;
        sc.fogColor[0] = (float)(fr | (fr >> 5)) * (1.0f / 255.0f);
        sc.fogColor[1] = (float)(fg | (fg >> 5)) * (1.0f / 255.0f);
        sc.fogColor[2] = (float)(fb | (fb >> 5)) * (1.0f / 255.0f);
    }

    const float invX = 2.0f / (256.0f * 16.0f);
    const float invY = 2.0f / (192.0f * 16.0f);
    const u8* const texMem = g.TexMem;
    const u8* const palMem = g.PalMem;

    // 1-entry MRU cache + flat L2-resident table avoids unordered_map overhead on Core 3!
    u64 lastTexKey = ~0ull;
    auto ensureTexture = [&](u32 texParam, u32 texPal) -> u64 {
        const u32 fmt = (texParam >> 26) & 7u;
        if (!texturing || fmt == 0) return 0ull;
        const u64 key = (u64)(texParam & 0x3FFFFFFFu) | ((u64)(fmt == 7u ? 0u : texPal) << 32);
        if (key == lastTexKey) return key;
        CpuTexMeta* meta = FindOrInsertCpuTex(key);
        if (!meta) return 0ull;
        meta->lastBuild = g_buildCounter;
        if (!meta->valid)
        {
            const u16 tw = (u16)(8u << ((texParam >> 20) & 7u));
            const u16 th = (u16)(8u << ((texParam >> 23) & 7u));
            SourceRanges(texParam, texPal, meta->tex0, meta->tex1, meta->pal0, meta->pal1);
            PendingTexUpload up;
            up.key = key;
            up.w = tw;
            up.h = th;
            up.wrapS = (texParam & (1u << 16)) ? ((texParam & (1u << 18)) ? 2u : 1u) : 0u;
            up.wrapT = (texParam & (1u << 17)) ? ((texParam & (1u << 19)) ? 2u : 1u) : 0u;
            up.rgba.resize((size_t)tw * th);
            DecodeTextureRGBA8(texMem, palMem, texParam, texPal, up);
            newUploads.push_back(std::move(up));
            meta->valid = true;
        }
        lastTexKey = key;
        return key;
    };

    auto drawable = [](const Polygon* poly) -> bool {
        return poly && !poly->Degenerate && !poly->IsShadowMask && !poly->IsShadow &&
               poly->Type == 0 && poly->NumVertices >= 3;
    };
    auto frontFirst = [](const Polygon* poly) -> bool {
        return !poly->Translucent && !(poly->Attr & (1u << 14));
    };
    auto neverDiscards = [&](const Polygon* poly) -> bool {
        const u32 polyAlpha = (poly->Attr >> 16) & 31u;
        if ((polyAlpha != 31u && polyAlpha != 0u) || g.RenderAlphaRef >= 31u) return false;
        const u32 fmt = texturing ? ((poly->TexParam >> 26) & 7u) : 0u;
        return fmt == 0u || ((fmt == 2u || fmt == 3u || fmt == 4u) && !(poly->TexParam & (1u << 29)));
    };

    const float invHalfW = 2.0f / (float)W;
    const float invHalfH = 2.0f / (float)H;
    auto appendPoly = [&](const Polygon* poly, u64 texKey, s32 depthBias, bool dilateSeam) {
        const u32 attr = poly->Attr;
        const u32 polyAlphaRaw = (attr >> 16) & 31u;
        const float polyAlpha = (polyAlphaRaw == 0u ? 31.0f : (float)polyAlphaRaw) * (1.0f / 31.0f);
        const u32 blendMode = (attr >> 4) & 3u;
        const bool isToon = (blendMode == 2u) && !highlightMode;
        const bool isHighlight = (blendMode == 2u) && highlightMode;
        const bool polyFog = fogEnabled && fogColorOn && ((attr & (1u << 15)) != 0);
        const float modeVal = (texKey == 0ull) ? 2.0f : ((blendMode & 1u) ? 1.0f : 0.0f);
        const float invTexW = texKey ? (1.0f / (float)((8u << ((poly->TexParam >> 20) & 7u)) * 16u)) : 0.0f;
        const float invTexH = texKey ? (1.0f / (float)((8u << ((poly->TexParam >> 23) & 7u)) * 16u)) : 0.0f;

        VitaGLVert v[10];
        const u32 nv = std::min<u32>(poly->NumVertices, 10u);
        // Use exact unquantized clip-space Position[0,1,3] whenever the polygon uses the full
        // viewport and agrees with HiresPosition (guards against large-W > 0xFFFFFF & ExtendToEdges!).
        bool useExactClip = (nv >= 3);
        for (u32 i = 0; i < nv && useExactClip; i++)
        {
            const Vertex* vtx = poly->Vertices[i];
            if (vtx->Position[3] <= 0) { useExactClip = false; break; }
            const s32 hx = vtx->HiresPosition[0];
            const s32 hy = vtx->HiresPosition[1];
            if (hx < 0 || hx > 4096 || hy < 0 || hy > 3072) continue;
            const float invRW = 1.0f / (float)vtx->Position[3];
            const float rawNdcX = (float)vtx->Position[0] * invRW;
            const float rawNdcY = (float)vtx->Position[1] * invRW;
            const float hiNdcX = (float)hx * invX - 1.0f;
            const float hiNdcY = 1.0f - (float)hy * invY;
            if (std::fabs(rawNdcX - hiNdcX) > 0.008f || std::fabs(rawNdcY - hiNdcY) > 0.008f)
                useExactClip = false;
        }
        float maxPolyW = 0.0f;
        for (u32 i = 0; i < nv; i++)
        {
            const Vertex* vtx = poly->Vertices[i];
            float z01;
            if (sc.wDepth)
            {
                // FinalZ holds continuous wshifted in W-buffer mode (FinalW has per-polygon wsize shifts).
                const float effW = std::max(1.0f, (float)poly->FinalZ[i] - (float)depthBias);
                z01 = std::min(1.0f, wScale / effW);
            }
            else
            {
                const float effZ = std::clamp((float)poly->FinalZ[i] - (float)depthBias, 0.0f, 16777215.0f);
                z01 = effZ * (1.0f / 16777216.0f);
            }
            const float ndcZ = z01 * 2.0f - 1.0f;

            u32 vr = (u32)(vtx->FinalColor[0] >> 3);
            u32 vg = (u32)(vtx->FinalColor[1] >> 3);
            u32 vb = (u32)(vtx->FinalColor[2] >> 3);
            if (isHighlight)
            {
                const u16 tc = g.RenderToonTable[vr >> 1];
                u32 hr = (tc << 1) & 0x3Eu; if (hr) hr++;
                u32 hg = (tc >> 4) & 0x3Eu; if (hg) hg++;
                u32 hb = (tc >> 9) & 0x3Eu; if (hb) hb++;
                vg = std::min<u32>(63u, vr + hg);
                vb = std::min<u32>(63u, vr + hb);
                vr = std::min<u32>(63u, vr + hr);
            }
            else if (isToon)
            {
                const u16 tc = g.RenderToonTable[vr >> 1];
                vr = (tc << 1) & 0x3Eu; if (vr) vr++;
                vg = (tc >> 4) & 0x3Eu; if (vg) vg++;
                vb = (tc >> 9) & 0x3Eu; if (vb) vb++;
            }

            VitaGLVert& o = v[i];
            if (useExactClip)
            {
                const float rw = (float)vtx->Position[3];
                o.px = (float)vtx->Position[0];
                o.py = (float)vtx->Position[1];
                o.pz = ndcZ * rw;
                o.pw = rw;
            }
            else
            {
                const float w = poly->FinalW[i] > 0 ? (float)poly->FinalW[i] : 1.0f;
                const float ndcX = (float)vtx->HiresPosition[0] * invX - 1.0f;
                const float ndcY = 1.0f - (float)vtx->HiresPosition[1] * invY;
                o.px = ndcX * w;
                o.py = ndcY * w;
                o.pz = ndcZ * w;
                o.pw = w;
            }
            if (o.pw > maxPolyW) maxPolyW = o.pw;
            o.r = (float)vr * (1.0f / 63.0f);
            o.g = (float)vg * (1.0f / 63.0f);
            o.b = (float)vb * (1.0f / 63.0f);
            o.a = polyAlpha;
            o.u = (float)vtx->TexCoords[0] * invTexW;
            o.v = (float)vtx->TexCoords[1] * invTexH;
            o.fog = polyFog ? EvalFogFactor((u32)std::max(0, poly->FinalZ[i]), g.RenderFogOffset, g.RenderFogShift, g.RenderFogDensityTable) : 0.0f;
            o.mode = modeVal;
        }
        // Normalize homogeneous clip coordinates per polygon so SGX543MP4+ receives well-conditioned
        // pw in (0, 1] instead of raw DS 20.12 W (~2M..3.2M), preserving exact projective interpolation.
        if (maxPolyW > 1e-4f)
        {
            const float invMaxW = 1.0f / maxPolyW;
            for (u32 i = 0; i < nv; i++)
            {
                v[i].px *= invMaxW;
                v[i].py *= invMaxW;
                v[i].pz *= invMaxW;
                v[i].pw *= invMaxW;
            }
        }

        // Pull textured UVs slightly inward toward polygon UV centroid (matching GPU3D_Wide's 0.0002
        // barycentric inset) so moving sub-pixel interpolation never wraps under GL_REPEAT or bleeds
        // into an adjacent atlas/transparent border texel.
        if (texKey != 0ull && nv >= 3)
        {
            float uCen = 0.0f, vCen = 0.0f;
            const float invN = 1.0f / (float)nv;
            for (u32 i = 0; i < nv; i++) { uCen += v[i].u; vCen += v[i].v; }
            uCen *= invN;
            vCen *= invN;
            for (u32 i = 0; i < nv; i++)
            {
                const float du = uCen - v[i].u;
                const float dv = vCen - v[i].v;
                const float au = std::fabs(du);
                const float av = std::fabs(dv);
                if (au > 1e-6f) v[i].u += (du > 0.0f ? 1.0f : -1.0f) * std::min(au * 0.0005f, 0.0005f);
                if (av > 1e-6f) v[i].v += (dv > 0.0f ? 1.0f : -1.0f) * std::min(av * 0.0005f, 0.0005f);
            }
        }

        // Close sub-pixel T-junction and moving-camera fixed-point slivers between adjacent opaque
        // ground/terrain polygons (mirrors GPU3D_Wide's 0.34px edge margin on software rasterization).
        if (dilateSeam && nv >= 3)
        {
            float sx[10], sy[10];
            bool allPosW = true;
            for (u32 i = 0; i < nv; i++)
            {
                if (v[i].pw <= 1e-4f) { allPosW = false; break; }
                const float iw = 1.0f / v[i].pw;
                sx[i] = (v[i].px * iw * 0.5f + 0.5f) * (float)W;
                sy[i] = (0.5f - v[i].py * iw * 0.5f) * (float)H;
            }
            if (allPosW)
            {
                float area2 = 0.0f;
                for (u32 i = 0; i < nv; i++)
                {
                    const u32 j = (i + 1u == nv) ? 0u : (i + 1u);
                    area2 += sx[i] * sy[j] - sx[j] * sy[i];
                }
                if (std::fabs(area2) >= 8.0f)
                {
                    const float sign = (area2 > 0.0f) ? 1.0f : -1.0f;
                    float nx[10], ny[10];
                    for (u32 i = 0; i < nv; i++)
                    {
                        const u32 j = (i + 1u == nv) ? 0u : (i + 1u);
                        const float dx = sx[j] - sx[i];
                        const float dy = sy[j] - sy[i];
                        const float len2 = dx * dx + dy * dy;
                        if (len2 > 1e-4f)
                        {
                            const float invL = FastInvSqrt(len2);
                            nx[i] = sign * dy * invL;
                            ny[i] = -sign * dx * invL;
                        }
                        else
                        {
                            nx[i] = ny[i] = 0.0f;
                        }
                    }
                    constexpr float kMarginPx = 0.35f;
                    for (u32 i = 0; i < nv; i++)
                    {
                        const u32 prev = (i == 0u) ? (nv - 1u) : (i - 1u);
                        const float bx = nx[prev] + nx[i];
                        const float by = ny[prev] + ny[i];
                        const float dot = nx[prev] * nx[i] + ny[prev] * ny[i];
                        const float denom = std::max(0.75f, 1.0f + dot);
                        const float scMiter = kMarginPx / denom;
                        const float ox = bx * scMiter;
                        const float oy = by * scMiter;
                        v[i].px += (ox * invHalfW) * v[i].pw;
                        v[i].py -= (oy * invHalfH) * v[i].pw;
                    }
                }
            }
        }
        for (u32 i = 1; i + 1 < nv; i++)
        {
            sc.verts.push_back(v[0]);
            sc.verts.push_back(v[i]);
            sc.verts.push_back(v[i + 1]);
        }
    };

    sc.verts.reserve(count * 6);
    sc.batches.reserve(128);

    // Pass 1: Opaque non-decal polygons (sorted by early-Z + texture key to minimize state switches!)
    // Since hardware Z-buffer resolves opaque occlusion regardless of draw order (except rare exact-Z ties,
    // which DS resolves by first-drawn winning with GL_LESS — so we preserve game order within runs!).
    auto pushBatch = [&](const Polygon* poly, u32 first, u32 vcnt, u64 texKey, u8 pixels, bool early, bool lequal, bool dwrite, u8 pid) {
        if (!vcnt) return;
        const u32 alpha = (poly->Attr >> 16) & 31u;
        const bool fullAlpha = alpha == 0 || alpha == 31;
        const bool decal = texKey && (poly->Attr & (1u << 4));
        const bool unfogged = !(fogEnabled && fogColorOn && (poly->Attr & (1u << 15)));
        sc.usesTranslucentIds |= pixels == 2;
        if (!sc.batches.empty())
        {
            VitaGLBatch& prev = sc.batches.back();
            if (prev.first + prev.count == first && prev.texKey == texKey && prev.pixels == pixels &&
                prev.fullAlpha == fullAlpha && prev.decal == decal && prev.unfogged == unfogged &&
                prev.early == early && prev.depthLequal == lequal && prev.depthWrite == dwrite && prev.polyId == pid)
            {
                prev.count += vcnt;
                return;
            }
        }
        VitaGLBatch b;
        b.fullAlpha = fullAlpha;
        b.decal = decal;
        b.unfogged = unfogged;
        b.first = first;
        b.count = vcnt;
        b.texKey = texKey;
        b.pixels = pixels;
        b.early = early;
        b.depthLequal = lequal;
        b.depthWrite = dwrite;
        b.polyId = pid;
        sc.batches.push_back(b);
    };

    for (u32 i = 0; i < count; i++)
    {
        const Polygon* poly = list[i];
        if (!drawable(poly) || !frontFirst(poly)) continue;
        const u64 texKey = ensureTexture(poly->TexParam, poly->TexPalette);
        const bool early = neverDiscards(poly);
        const u32 first = (u32)sc.verts.size();
        appendPoly(poly, texKey, 0, early);
        pushBatch(poly, first, (u32)sc.verts.size() - first, texKey, 0, early, false, true, 0);
    }

    // Pass 2: Decals & Translucent polygons strictly in game order
    for (u32 i = 0; i < count; i++)
    {
        const Polygon* poly = list[i];
        if (!drawable(poly) || frontFirst(poly)) continue;
        const u32 attr = poly->Attr;
        const u32 polyAlpha = (attr >> 16) & 0x1Fu;
        const bool hasTrans = poly->Translucent && polyAlpha != 0u;
        const bool hasOpaque = !poly->Translucent || polyAlpha == 31u || polyAlpha == 0u;
        const bool lequal = (attr & (1u << 14)) != 0;
        const s32 bias = lequal ? (poly->WBuffer ? 0xFF : 0x200) : 0;
        const bool writeDepth = !hasTrans || ((attr & (1u << 11)) != 0);
        const u8 pid = hasTrans ? (u8)(((attr >> 24) & 0x3Fu) + 1u) : 0u;
        const u64 texKey = ensureTexture(poly->TexParam, poly->TexPalette);

        const u32 first = (u32)sc.verts.size();
        appendPoly(poly, texKey, bias, false);
        const u32 vcnt = (u32)sc.verts.size() - first;
        if (!vcnt) continue;
        if (hasOpaque)
            pushBatch(poly, first, vcnt, texKey, hasTrans ? 1u : 0u, false, lequal, true, 0);
        if (hasTrans)
            pushBatch(poly, first, vcnt, texKey, 2u, false, lequal, writeDepth, pid);
    }

    if (!newEvicts.empty() || !newUploads.empty())
    {
        std::lock_guard<std::mutex> ulock(g_uploadMutex);
        for (u64 k : newEvicts) g_pendingEvictKeys.push_back(k);
        for (auto& up : newUploads) g_pendingUploads.push_back(std::move(up));
    }

    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        sc.valid = true;
        g_pendingIdx = slot;
    }
    return true;
#endif
}

void Publish()
{
    std::lock_guard<std::mutex> lock(g_sceneMutex);
    if (g_pendingIdx >= 0 && g_scenes[g_pendingIdx].valid)
    {
        const u64 newSerial = g_frontSerial.load(std::memory_order_relaxed) + 1;
        g_scenes[g_pendingIdx].serial = newSerial;
        if (g_frontIdx >= 0 && g_frontIdx != g_pendingIdx)
            g_prevFrontIdx = g_frontIdx;
        g_frontIdx = g_pendingIdx;
        g_pendingIdx = -1;
        g_frontSerial.store(newSerial, std::memory_order_release);
        g_hasScene.store(true, std::memory_order_release);
    }
}

bool HasScene()
{
    return g_enabled.load(std::memory_order_acquire) && g_hasScene.load(std::memory_order_acquire);
}

u64 FrontSerial()
{
    return g_frontSerial.load(std::memory_order_acquire);
}

bool RenderScene(int vx, int vy, int vw, int vh, int outW, int outH, float fadeK, u64 targetSerial,
                 int clipX, int clipY, int clipW, int clipH, bool preserveBg, float whiteK)
{
#ifndef __vita__
    (void)vx; (void)vy; (void)vw; (void)vh; (void)outW; (void)outH; (void)fadeK; (void)targetSerial;
    (void)clipX; (void)clipY; (void)clipW; (void)clipH; (void)preserveBg; (void)whiteK;
    return false;
#else
    if (!g_enabled.load(std::memory_order_acquire) || vw <= 0 || vh <= 0) return false;
    if (!InitGL()) return false;

    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        if (targetSerial != 0)
        {
            for (int i = 0; i < kNumSceneSlots; i++)
            {
                if (g_scenes[i].valid && g_scenes[i].serial == targetSerial)
                {
                    slot = i;
                    break;
                }
            }
        }
        if (slot < 0) slot = g_frontIdx;
        g_renderIdx = slot;
    }
    if (slot < 0 || !g_scenes[slot].valid)
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        g_renderIdx = -1;
        return false;
    }

    const VitaGLScene& sc = g_scenes[slot];
    g_gl.frameCounter++;

    // Save SDL2 opengles2 GL state completely so SDL2 2D HUD composition continues seamlessly
    GLint savedProg = 0, savedVbo = 0, savedTex = 0, savedActiveTex = GL_TEXTURE0;
    GLint savedVp[4] = { 0, 0, outW, outH };
    GLint savedScissor[4] = { 0, 0, outW, outH };
    GLint savedSrcRgb = GL_SRC_ALPHA, savedDstRgb = GL_ONE_MINUS_SRC_ALPHA;
    GLint savedSrcA = GL_ONE, savedDstA = GL_ONE_MINUS_SRC_ALPHA;
    GLint savedEqRgb = GL_FUNC_ADD, savedEqA = GL_FUNC_ADD;
    GLint savedAttrEn[3] = { 0, 0, 0 };
    GLfloat savedClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    glGetIntegerv(GL_CURRENT_PROGRAM, &savedProg);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &savedVbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActiveTex);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex);
    glGetIntegerv(GL_VIEWPORT, savedVp);
    glGetIntegerv(GL_SCISSOR_BOX, savedScissor);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClearColor);
    const GLboolean savedBlend = glIsEnabled(GL_BLEND);
    const GLboolean savedScissorOn = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_BLEND_SRC_RGB, &savedSrcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &savedDstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &savedSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &savedDstA);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &savedEqRgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &savedEqA);
    for (int i = 0; i < 3; i++)
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &savedAttrEn[i]);

    // Drain and upload ALL pending decoded DS textures queued since last display frame
    {
        std::vector<PendingTexUpload> uploads;
        std::vector<u64> evicts;
        bool clearGl = false;
        {
            std::lock_guard<std::mutex> ulock(g_uploadMutex);
            uploads.swap(g_pendingUploads);
            evicts.swap(g_pendingEvictKeys);
            clearGl = g_pendingClearGlCache;
            g_pendingClearGlCache = false;
        }
        UploadPendingTextures(uploads, evicts, clearGl);
    }

    // Setup viewport & scissor (OpenGL origin is bottom-left); optional clip rect crops sub-screen regions.
    const int glY = outH - (vy + vh);
    glViewport(vx, glY, vw, vh);
    const int scX = clipW > 0 ? clipX : vx;
    const int scY = clipH > 0 ? (outH - (clipY + clipH)) : glY;
    const int scW = clipW > 0 ? clipW : vw;
    const int scH = clipH > 0 ? clipH : vh;
    glScissor(scX, scY, scW, scH);
    glEnable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    const bool keepUnderlyingBg = preserveBg && (sc.clearColor[3] == 0.0f);
    const float fadeScale = fadeK * (1.0f - whiteK);
    const float fadeAdd = whiteK;
    glClearColor(sc.clearColor[0] * fadeScale + fadeAdd, sc.clearColor[1] * fadeScale + fadeAdd,
                 sc.clearColor[2] * fadeScale + fadeAdd, sc.clearColor[3]);
    glClearDepthf(sc.clearDepthVal);
    // When preserving an underlying 2D BG behind transparent ClearAlpha==0 (Battles/Bag),
    // seed stencil bit 0x80 so translucent 3D polygons alpha-blend directly over BG3!
    const u8 effClearStencil = keepUnderlyingBg ? 0x80u : sc.clearStencil;
    if (sc.usesTranslucentIds) glClearStencil(effClearStencil);
    glClear((keepUnderlyingBg ? 0u : GL_COLOR_BUFFER_BIT) | GL_DEPTH_BUFFER_BIT |
            (sc.usesTranslucentIds ? GL_STENCIL_BUFFER_BIT : 0u));

    if (!sc.verts.empty() && !sc.batches.empty())
    {
        // Stream vertex array into 6-slot VBO ring (outside vitaGL's <=4 purge window!)
        g_gl.vboIdx = (g_gl.vboIdx + 1) % GlState::kVboRing;
        glBindBuffer(GL_ARRAY_BUFFER, g_gl.vbos[g_gl.vboIdx]);
        const size_t vBytes = sc.verts.size() * sizeof(VitaGLVert);
        if (vBytes <= g_gl.vboCap[g_gl.vboIdx])
        {
            glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)vBytes, sc.verts.data());
        }
        else
        {
            const size_t newCap = std::max(vBytes, (size_t)256 * 1024);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)newCap, nullptr, GL_DYNAMIC_DRAW);
            glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)vBytes, sc.verts.data());
            g_gl.vboCap[g_gl.vboIdx] = newCap;
        }

        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(VitaGLVert), (const void*)0);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(VitaGLVert), (const void*)16);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(VitaGLVert), (const void*)32);

        glEnable(GL_DEPTH_TEST);
        glDepthRangef(0.0f, 1.0f);
        if (sc.usesTranslucentIds)
        {
            glEnable(GL_STENCIL_TEST);
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        }
        else glDisable(GL_STENCIL_TEST);

        GLuint curProg = 0;
        GLuint curTex = 0;
        bool curBlend = false;
        glDisable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        auto bindProg = [&](GLuint prog) {
            if (curProg == prog) return;
            curProg = prog;
            glUseProgram(prog);
            if (prog == g_gl.progOpaque)
            {
                glUniform1i(g_gl.locOpTex, 0);
                glUniform4f(g_gl.locOpFade, fadeScale, fadeScale, fadeScale, fadeAdd);
                glUniform4f(g_gl.locOpFog, sc.fogColor[0], sc.fogColor[1], sc.fogColor[2], 1.0f);
            }
            else if (prog == g_gl.progAlpha)
            {
                glUniform1i(g_gl.locAlTex, 0);
                glUniform4f(g_gl.locAlFade, fadeScale, fadeScale, fadeScale, fadeAdd);
                glUniform4f(g_gl.locAlFog, sc.fogColor[0], sc.fogColor[1], sc.fogColor[2], 1.0f);
            }
        };

        auto bindTex = [&](u64 key) {
            GLuint tid = g_gl.whiteTex;
            const GlTexEntry* texture = nullptr;
            if (key != 0ull)
            {
                auto it = g_gl.texCache.find(key);
                if (it != g_gl.texCache.end())
                {
                    texture = &it->second;
                    tid = it->second.id;
                    it->second.lastFrame = g_gl.frameCounter;
                }
            }
            if (curTex != tid)
            {
                curTex = tid;
                glBindTexture(GL_TEXTURE_2D, tid);
            }
            return texture;
        };

        for (const VitaGLBatch& b : sc.batches)
        {
            const GlTexEntry* texture = bindTex(b.texKey);
            // Use the metadata of the bound GL texture. Ahead-of-time frames
            // can share a key with a newer upload that changed its alpha.
            const bool solid = b.fullAlpha && (b.decal || !texture || texture->allOpaque);
            const bool binary = solid || (b.fullAlpha && texture && texture->binaryAlpha);
            if (b.pixels == 2 && binary) continue;
            const bool passesOne = b.pixels == 1 || sc.alphaRef < 1.0f;
            const bool plain = !b.decal && b.unfogged && fadeK == 1.0f && whiteK == 0.0f;
            const GLenum dfunc = sc.wDepth
                ? (b.depthLequal ? GL_GEQUAL : GL_GREATER)
                : (b.depthLequal ? GL_LEQUAL : GL_LESS);
            glDepthFunc(dfunc);
            glDepthMask(b.depthWrite ? GL_TRUE : GL_FALSE);

            if (b.early || (solid && passesOne))
            {
                bindProg(plain && g_gl.progModulate ? g_gl.progModulate : g_gl.progOpaque);
                if (curBlend) { glDisable(GL_BLEND); curBlend = false; }
                if (sc.usesTranslucentIds) glStencilFunc(GL_ALWAYS, 0x80, 0xFF);
                glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
            }
            else if (b.pixels != 2)
            {
                // Opaque cutout or opaque pixels of a mixed polygon
                if (plain && binary && passesOne && g_gl.progCutout)
                    bindProg(g_gl.progCutout);
                else
                {
                    bindProg(g_gl.progAlpha);
                    const float minA = (b.pixels == 1) ? 0.967f : sc.alphaRef;
                    glUniform4f(g_gl.locAlRange, minA, 1.01f, 0.0f, 0.0f);
                }
                if (curBlend) { glDisable(GL_BLEND); curBlend = false; }
                if (sc.usesTranslucentIds) glStencilFunc(GL_ALWAYS, 0x80, 0xFF);
                glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
            }
            else
            {
                // Translucent pixels (a <= 0.967f)
                bindProg(g_gl.progAlpha);
                glUniform4f(g_gl.locAlRange, sc.alphaRef, 0.967f, 0.0f, 0.0f);
                const GLint ref = (GLint)(0x80u | b.polyId);
                if (sc.blendEnabled)
                {
                    if (!(effClearStencil & 0x80u))
                    {
                        if (curBlend) { glDisable(GL_BLEND); curBlend = false; }
                        glStencilFunc(GL_NOTEQUAL, ref, 0x80u);
                        glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
                    }
                    if (!curBlend) { glEnable(GL_BLEND); curBlend = true; }
                    glStencilFunc(GL_NOTEQUAL, ref, 0xFFu);
                    glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
                }
                else
                {
                    if (curBlend) { glDisable(GL_BLEND); curBlend = false; }
                    glStencilFunc(GL_NOTEQUAL, ref, 0xFFu);
                    glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
                }
            }
        }
    }

    // Restore exact GL state for SDL2 opengles2 2D renderer
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(savedClearColor[0], savedClearColor[1], savedClearColor[2], savedClearColor[3]);
    if (savedBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glBlendEquationSeparate((GLenum)savedEqRgb, (GLenum)savedEqA);
    glBlendFuncSeparate((GLenum)savedSrcRgb, (GLenum)savedDstRgb, (GLenum)savedSrcA, (GLenum)savedDstA);
    glViewport(savedVp[0], savedVp[1], savedVp[2], savedVp[3]);
    glScissor(savedScissor[0], savedScissor[1], savedScissor[2], savedScissor[3]);
    if (savedScissorOn) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    for (int i = 0; i < 3; i++)
    {
        if (savedAttrEn[i]) glEnableVertexAttribArray((GLuint)i);
        else glDisableVertexAttribArray((GLuint)i);
    }
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)savedVbo);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)savedTex);
    glActiveTexture((GLenum)savedActiveTex);
    glUseProgram((GLuint)savedProg);

    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        g_renderIdx = -1;
    }
    return true;
#endif
}

void ShutdownGL()
{
#ifdef __vita__
    if (!g_gl.initialized) return;
    for (auto& kv : g_gl.texCache)
        if (kv.second.id) glDeleteTextures(1, &kv.second.id);
    g_gl.texCache.clear();
    if (g_gl.whiteTex) { glDeleteTextures(1, &g_gl.whiteTex); g_gl.whiteTex = 0; }
    if (g_gl.vbos[0])
    {
        glDeleteBuffers(GlState::kVboRing, g_gl.vbos);
        memset(g_gl.vbos, 0, sizeof(g_gl.vbos));
        memset(g_gl.vboCap, 0, sizeof(g_gl.vboCap));
    }
    if (g_gl.progModulate) { glDeleteProgram(g_gl.progModulate); g_gl.progModulate = 0; }
    if (g_gl.progCutout) { glDeleteProgram(g_gl.progCutout); g_gl.progCutout = 0; }
    if (g_gl.progOpaque) { glDeleteProgram(g_gl.progOpaque); g_gl.progOpaque = 0; }
    if (g_gl.progAlpha) { glDeleteProgram(g_gl.progAlpha); g_gl.progAlpha = 0; }
    g_gl.initialized = false;
    g_gl.failed = false;
#endif
}

void Reset()
{
    std::lock_guard<std::mutex> lock(g_sceneMutex);
    for (auto& s : g_scenes)
    {
        s.valid = false;
        s.verts.clear();
        s.batches.clear();
    }
    {
        std::lock_guard<std::mutex> ulock(g_uploadMutex);
        g_pendingUploads.clear();
        g_pendingEvictKeys.clear();
        g_pendingClearGlCache = true;
    }
    g_pendingIdx = -1;
    g_frontIdx = -1;
    g_prevFrontIdx = -1;
    g_renderIdx = -1;
    g_hasScene.store(false, std::memory_order_release);
    memset(g_cpuTexTable, 0, sizeof(g_cpuTexTable));
    g_cpuTexCount = 0;
    g_buildCounter = 0;
    g_hintAllFullViewport = false;
    g_hintAnyExtended = true;
    memset(g_dirtyTexBlocks, 0xFF, sizeof(g_dirtyTexBlocks));
    memset(g_dirtyPalBlocks, 0xFF, sizeof(g_dirtyPalBlocks));
    g_anyTexDirty = true;
}
} // namespace melonDS::VitaGLWide
