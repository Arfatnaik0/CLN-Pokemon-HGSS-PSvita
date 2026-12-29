// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 ssrecomp / FullDex / PS Vita port contributors.
// Modified 2026-11-28 for native-resolution foliage rendering and scene handoff.
// Modified 2026-12-16 for de-interleaved translucent batching, anyOpaque culling, and plain translucent shader.
// Modified 2026-12-17 for per-frame power-of-two clip W, solid c0=1 dilation, coplanar depth tie-breaking, and live alpha-state checks.
// Modified 2026-12-20 for exact-plane XY-overlap coplanar ranking, 4x4 sub-tile opacity promotion, FP16-safe UV inset, and DS-scaled seam dilation.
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

// Fast O(1)-cleared open-addressed table tracking overlapping Pass 1 polygons that share the
// exact same (minW, maxW) depth plane (no >> 2 merging, so intentional offsets like conttree_b
// vs tree04_2 never invert). Only polygons overlapping in screen XY increment rank, keeping
// rank tiny across multi-chunk tree rows so east-side widescreen trees never saturate.
struct CoplanarRankTable
{
    static constexpr u32 kCap = 1024u;
    static constexpr u32 kMask = kCap - 1u;
    static constexpr u32 kMaxIntervals = 8u;
    static constexpr u8 kMaxRank = 15u;
    static constexpr float kStepZ = 32.0f / 16777216.0f;

    struct Interval
    {
        s16 x0, x1, y0, y1;
        u8 rank;
        u8 pad;
    };
    struct Bucket
    {
        u64 key;
        u32 gen;
        u8 count;
        u8 nextEvict;
        Interval ivs[kMaxIntervals];
    };

    Bucket buckets[kCap] = {};
    u32 gen = 0u;

    void Reset()
    {
        gen++;
        if (gen == 0u)
        {
            for (u32 i = 0; i < kCap; i++) buckets[i].gen = 0u;
            gen = 1u;
        }
    }

    float NextTieZ(s32 minW, s32 maxW, s16 x0, s16 x1, s16 y0, s16 y1)
    {
        if (x1 < x0 || y1 < y0) return 0.0f;
        if (x1 == x0) x1 = (s16)std::min<int>(4096, (int)x0 + 1);
        if (y1 == y0) y1 = (s16)std::min<int>(4096, (int)y0 + 1);
        const u64 key = ((u64)(u32)minW << 32) | (u32)maxW;
        const u32 h = (u32)((key ^ (key >> 30)) * 0x9E3779B1u);
        u32 slot = h & kMask;
        for (u32 probe = 0; probe < 16u; probe++)
        {
            Bucket& b = buckets[slot];
            if (b.gen != gen)
            {
                b.gen = gen;
                b.key = key;
                b.count = 1u;
                b.nextEvict = 0u;
                b.ivs[0] = { x0, x1, y0, y1, 0u, 0u };
                return 0.0f;
            }
            if (b.key == key)
            {
                int bestRank = 0;
                for (u32 i = 0; i < b.count; i++)
                {
                    const Interval& iv = b.ivs[i];
                    if (iv.x1 > x0 && iv.x0 < x1 && iv.y1 > y0 && iv.y0 < y1)
                    {
                        const int cand = (int)iv.rank + 1;
                        if (cand > bestRank) bestRank = cand;
                    }
                }
                const u8 rank = (u8)std::min<int>(bestRank, kMaxRank);
                const u32 dst = (b.count < kMaxIntervals) ? b.count++ : (u32)(b.nextEvict++ % kMaxIntervals);
                b.ivs[dst] = { x0, x1, y0, y1, rank, 0u };
                return (float)rank * kStepZ;
            }
            slot = (slot + 1u) & kMask;
        }
        return 0.0f;
    }
};

struct VitaGLBatch
{
    u32 first = 0;
    u32 count = 0;
    u64 texKey = 0;       // 0 = untextured (white dummy tex)
    u16 subOpaqueMask = 0; // 4x4 UV sub-tile opacity mask for early Pass 1A promotion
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
    u16 opaqueGrid = 0;
    u8 wrapS = 0;         // 0=clamp, 1=repeat, 2=mirror
    u8 wrapT = 0;
    bool allOpaque = true;
    bool binaryAlpha = true;
    bool anyOpaque = true;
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
    bool hasFogClearer = false;
    bool clearFogged = false;
    float clearFogFactor = 0.0f;
    u32 clearFogQuadFirst = ~0u;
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
    u16 opaqueGrid = 0;
    bool occupied = false;
    bool valid = false;
    bool allOpaque = false;
    bool anyOpaque = true;
};

static inline u16 ComputeSubOpaqueMask(const s16 (*uv)[2], u32 nv, u32 texParam, u16 opaqueGrid) noexcept
{
    if (opaqueGrid == 0u || nv < 3u) return 0u;
    if (opaqueGrid == 0xFFFFu) return 0xFFFFu;
    const s32 tw = 8 << ((texParam >> 20) & 7u);
    const s32 th = 8 << ((texParam >> 23) & 7u);
    s32 minU = uv[0][0], maxU = uv[0][0], minV = uv[0][1], maxV = uv[0][1];
    for (u32 k = 1; k < nv; k++)
    {
        if (uv[k][0] < minU) minU = uv[k][0];
        if (uv[k][0] > maxU) maxU = uv[k][0];
        if (uv[k][1] < minV) minV = uv[k][1];
        if (uv[k][1] > maxV) maxV = uv[k][1];
    }
    if (maxU <= minU || maxV <= minV || minU < 0 || minV < 0 || maxU > tw * 16 || maxV > th * 16)
        return 0u;
    const int shiftX = __builtin_ctz((u32)tw) - 2;
    const int shiftY = __builtin_ctz((u32)th) - 2;
    const int x0 = (minU >> 4) >> shiftX;
    const int x1 = ((maxU - 1) >> 4) >> shiftX;
    const int y0 = (minV >> 4) >> shiftY;
    const int y1 = ((maxV - 1) >> 4) >> shiftY;
    u16 mask = 0u;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            mask |= (u16)(1u << ((y << 2) | x));
    return ((opaqueGrid & mask) == mask) ? mask : 0u;
}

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
std::mutex g_texDirtyMutex;
u64 g_dirtyTexBlocks[16] = {};
u64 g_dirtyPalBlocks[4] = {};
bool g_anyTexDirty = true;
bool g_hintAllFullViewport = false;
bool g_hintAnyExtended = true;

CpuTexMeta* FindCpuTex(u64 key) noexcept
{
    u32 idx = HashTexKey(key) & kCpuTexMask;
    for (u32 step = 0; step < kCpuTexCap; step++)
    {
        CpuTexMeta& e = g_cpuTexTable[idx];
        if (!e.occupied)
            return nullptr;
        if (e.key == key)
            return &e;
        idx = (idx + 1u) & kCpuTexMask;
    }
    return nullptr;
}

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

static inline u32 RgbaFrom555(u32 color, u32 alpha5) noexcept
{
    const u32 r5 = color & 0x1Fu;
    const u32 g5 = (color >> 5) & 0x1Fu;
    const u32 b5 = (color >> 10) & 0x1Fu;
    const u32 r8 = (r5 << 3) | (r5 >> 2);
    const u32 g8 = (g5 << 3) | (g5 >> 2);
    const u32 b8 = (b5 << 3) | (b5 >> 2);
    const u32 a8 = (alpha5 << 3) | (alpha5 >> 2);
    return r8 | (g8 << 8) | (b8 << 16) | (a8 << 24);
}

void DecodeTextureRGBA8(const u8* texMem, const u8* palMem, u32 texParam, u32 texPal, PendingTexUpload& up)
{
    u32* out = up.rgba.data();
    auto tex8 = [&](u32 a) -> u32 { return texMem[a & 0x7FFFFu]; };
    auto tex16 = [&](u32 a) -> u32 { a &= 0x7FFFEu; return (u32)texMem[a] | ((u32)texMem[a + 1] << 8); };
    auto pal16 = [&](u32 a) -> u32 { a &= 0x1FFFEu; return (u32)palMem[a] | ((u32)palMem[a + 1] << 8); };
    const u32 vramaddr = (texParam & 0xFFFFu) << 3;
    const int width = 8 << ((texParam >> 20) & 7u);
    const int height = 8 << ((texParam >> 23) & 7u);
    const u32 texels = (u32)(width * height);
    const u32 alpha0 = (texParam & (1u << 29)) ? 0u : 31u;
    const u32 format = (texParam >> 26) & 7u;

    const u32 widthMask = (u32)(width - 1);
    const int shiftX = __builtin_ctz((u32)width) - 2;
    const int shiftY = __builtin_ctz((u32)height) - 2;
    const int rowShift = shiftX + 2 + shiftY;
    u16 opaqueGrid = 0xFFFFu;

    switch (format)
    {
    case 3: // 16-color (dominant battle sprites & overworld textures)
    {
        u32 palLut[16];
        const u32 pbase = texPal << 4;
        palLut[0] = RgbaFrom555(pal16(pbase), alpha0);
        for (u32 i = 1; i < 16u; i++)
            palLut[i] = RgbaFrom555(pal16(pbase + (i << 1)), 31u);
        bool anyZero = false;
        const u32 bytes = texels >> 1;
        for (u32 bi = 0; bi < bytes; bi++)
        {
            const u32 b = texMem[(vramaddr + bi) & 0x7FFFFu];
            const u32 p0 = b & 0xFu;
            const u32 p1 = b >> 4;
            if (p0 == 0u || p1 == 0u)
            {
                anyZero = true;
                if (alpha0 == 0u)
                {
                    if (p0 == 0u)
                    {
                        const u32 pos0 = bi * 2u;
                        opaqueGrid &= (u16)~(1u << (((pos0 >> rowShift) << 2) | ((pos0 & widthMask) >> shiftX)));
                    }
                    if (p1 == 0u)
                    {
                        const u32 pos1 = bi * 2u + 1u;
                        opaqueGrid &= (u16)~(1u << (((pos1 >> rowShift) << 2) | ((pos1 & widthMask) >> shiftX)));
                    }
                }
            }
            out[bi * 2u] = palLut[p0];
            out[bi * 2u + 1u] = palLut[p1];
        }
        up.allOpaque = (alpha0 == 31u) || !anyZero;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = true;
        up.anyOpaque = true;
        return;
    }
    case 4: // 256-color
    {
        u32 palLut[256];
        const u32 pbase = texPal << 4;
        palLut[0] = RgbaFrom555(pal16(pbase), alpha0);
        for (u32 i = 1; i < 256u; i++)
            palLut[i] = RgbaFrom555(pal16(pbase + (i << 1)), 31u);
        bool anyZero = false;
        for (u32 pos = 0; pos < texels; pos++)
        {
            const u32 px = texMem[(vramaddr + pos) & 0x7FFFFu];
            if (px == 0u)
            {
                anyZero = true;
                if (alpha0 == 0u)
                    opaqueGrid &= (u16)~(1u << (((pos >> rowShift) << 2) | ((pos & widthMask) >> shiftX)));
            }
            out[pos] = palLut[px];
        }
        up.allOpaque = (alpha0 == 31u) || !anyZero;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = true;
        up.anyOpaque = true;
        return;
    }
    case 2: // 4-color
    {
        u32 palLut[4];
        const u32 pbase = texPal << 3;
        palLut[0] = RgbaFrom555(pal16(pbase), alpha0);
        for (u32 i = 1; i < 4u; i++)
            palLut[i] = RgbaFrom555(pal16(pbase + (i << 1)), 31u);
        bool anyZero = false;
        const u32 bytes = texels >> 2;
        for (u32 bi = 0; bi < bytes; bi++)
        {
            const u32 b = texMem[(vramaddr + bi) & 0x7FFFFu];
            const u32 p0 = b & 3u, p1 = (b >> 2) & 3u, p2 = (b >> 4) & 3u, p3 = (b >> 6) & 3u;
            if (p0 == 0u || p1 == 0u || p2 == 0u || p3 == 0u)
            {
                anyZero = true;
                if (alpha0 == 0u)
                {
                    const u32 ps[4] = { p0, p1, p2, p3 };
                    for (u32 j = 0; j < 4u; j++)
                        if (ps[j] == 0u)
                        {
                            const u32 pos = bi * 4u + j;
                            opaqueGrid &= (u16)~(1u << (((pos >> rowShift) << 2) | ((pos & widthMask) >> shiftX)));
                        }
                }
            }
            out[bi * 4u + 0u] = palLut[p0];
            out[bi * 4u + 1u] = palLut[p1];
            out[bi * 4u + 2u] = palLut[p2];
            out[bi * 4u + 3u] = palLut[p3];
        }
        up.allOpaque = (alpha0 == 31u) || !anyZero;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = true;
        up.anyOpaque = true;
        return;
    }
    case 1: // A3I5
    {
        u32 rgbLut[32];
        const u32 pbase = texPal << 4;
        for (u32 i = 0; i < 32u; i++)
            rgbLut[i] = RgbaFrom555(pal16(pbase + (i << 1)), 0u);
        u32 alphaAnd = 31u, partial = 0u, anyFull = 0u;
        for (u32 pos = 0; pos < texels; pos++)
        {
            const u32 pixel = texMem[(vramaddr + pos) & 0x7FFFFu];
            const u32 alpha = ((pixel >> 3) & 0x1Cu) + (pixel >> 6);
            alphaAnd &= alpha;
            if (alpha == 31u) anyFull = 1u;
            else
            {
                if (alpha != 0u) partial = 1u;
                opaqueGrid &= (u16)~(1u << (((pos >> rowShift) << 2) | ((pos & widthMask) >> shiftX)));
            }
            const u32 a8 = (alpha << 3) | (alpha >> 2);
            out[pos] = rgbLut[pixel & 0x1Fu] | (a8 << 24);
        }
        up.allOpaque = alphaAnd == 31u;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = partial == 0u;
        up.anyOpaque = anyFull != 0u;
        return;
    }
    case 6: // A5I3
    {
        u32 rgbLut[8];
        const u32 pbase = texPal << 4;
        for (u32 i = 0; i < 8u; i++)
            rgbLut[i] = RgbaFrom555(pal16(pbase + (i << 1)), 0u);
        u32 alphaAnd = 31u, partial = 0u, anyFull = 0u;
        for (u32 pos = 0; pos < texels; pos++)
        {
            const u32 pixel = texMem[(vramaddr + pos) & 0x7FFFFu];
            const u32 alpha = pixel >> 3;
            alphaAnd &= alpha;
            if (alpha == 31u) anyFull = 1u;
            else
            {
                if (alpha != 0u) partial = 1u;
                opaqueGrid &= (u16)~(1u << (((pos >> rowShift) << 2) | ((pos & widthMask) >> shiftX)));
            }
            const u32 a8 = (alpha << 3) | (alpha >> 2);
            out[pos] = rgbLut[pixel & 7u] | (a8 << 24);
        }
        up.allOpaque = alphaAnd == 31u;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = partial == 0u;
        up.anyOpaque = anyFull != 0u;
        return;
    }
    case 7: // Direct 16-bit
    {
        u32 alphaAnd = 31u;
        for (u32 pos = 0; pos < texels; pos++)
        {
            const u32 color = tex16(vramaddr + (pos << 1));
            const u32 alpha = (color & 0x8000u) ? 31u : 0u;
            alphaAnd &= alpha;
            if (alpha == 0u)
                opaqueGrid &= (u16)~(1u << (((pos >> rowShift) << 2) | ((pos & widthMask) >> shiftX)));
            out[pos] = RgbaFrom555(color, alpha);
        }
        up.allOpaque = alphaAnd == 31u;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = true;
        up.anyOpaque = true;
        return;
    }
    default: // Format 5 (4x4 compressed) or invalid
    {
        u32 alphaAnd = 31u, partial = 0u;
        for (int t = 0; t < height; t++)
        {
            for (int s = 0; s < width; s++)
            {
                const u32 pos = (u32)(t * width + s);
                u32 color = 0, alpha = 31u;
                if (format == 5u)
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
                }
                alphaAnd &= alpha;
                if (alpha < 31u)
                    opaqueGrid &= (u16)~(1u << (((t >> shiftY) << 2) | (s >> shiftX)));
                partial |= (alpha != 0u && alpha != 31u);
                out[pos] = RgbaFrom555(color, alpha);
            }
        }
        up.allOpaque = alphaAnd == 31u;
        up.opaqueGrid = up.allOpaque ? 0xFFFFu : opaqueGrid;
        up.binaryAlpha = partial == 0u;
        up.anyOpaque = true;
        return;
    }
    }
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
    u16 opaqueGrid = 0;
    u64 lastFrame = 0;
    bool allOpaque = true, binaryAlpha = true, anyOpaque = true;
};

struct GlState
{
    bool initialized = false;
    bool failed = false;
    GLuint progModulate = 0, progCutout = 0, progTransPlain = 0;
    GLuint progOpaque = 0;
    GLuint progAlpha = 0;
    GLuint progFogOnly = 0;
    GLuint progFogAlpha = 0;
    GLint locOpTex = -1, locOpFade = -1, locOpFog = -1;
    GLint locAlTex = -1, locAlFade = -1, locAlFog = -1, locAlRange = -1;
    GLint locTpTex = -1, locTpRange = -1;
    GLint locFgFade = -1, locFgFog = -1;
    GLint locFaTex = -1, locFaFade = -1, locFaFog = -1, locFaRange = -1;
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
    "  rgb = lerp(rgb, u_fogColor.rgb, v_uv.z * u_fogColor.a);\n"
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
    "  rgb = lerp(rgb, u_fogColor.rgb, v_uv.z * u_fogColor.a);\n"
    "  return float4(rgb * u_fade.rgb + u_fade.aaa, a);\n"
    "}\n";

static const char* kFragFogOnlyCg =
    "float4 main(\n"
    "  uniform float4 u_fade,\n"
    "  uniform float4 u_fogColor,\n"
    "  float4 v_color : COLOR,\n"
    "  float4 v_uv : TEXCOORD0\n"
    ") : COLOR {\n"
    "  return float4(u_fogColor.rgb * u_fade.rgb + u_fade.aaa, v_uv.z);\n"
    "}\n";

static const char* kFragFogAlphaCg =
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
    "  float a = (isUntex > 0.5 || isDecal > 0.5) ? v_color.a : (tc.a * v_color.a);\n"
    "  if (a <= u_alphaRange.x || a > u_alphaRange.y) discard;\n"
    "  return float4(u_fogColor.rgb * u_fade.rgb + u_fade.aaa, v_uv.z);\n"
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
        const char* transPlainCode =
            "float4 main(uniform sampler2D u_tex, uniform float4 u_alphaRange, float4 c : COLOR, float4 uv : TEXCOORD0) : COLOR {"
            " float4 t = tex2D(u_tex, uv.xy); float a = t.a * c.a;"
            " if (a <= u_alphaRange.x || a > u_alphaRange.y) discard; return float4(t.rgb * c.rgb, a); }";
        GLuint fsTp = CompileCgShader(GL_CG_FRAGMENT_SHADER_EXT, transPlainCode, "wide_trans_plain");
        if (fsTp) { g_gl.progTransPlain = LinkCgProgram(vs, fsTp, "wide_trans_plain"); glDeleteShader(fsTp); }
        GLuint fsFg = CompileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kFragFogOnlyCg, "wide_fs_fog");
        if (fsFg) { g_gl.progFogOnly = LinkCgProgram(vs, fsFg, "wide_fog"); glDeleteShader(fsFg); }
        GLuint fsFa = CompileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kFragFogAlphaCg, "wide_fs_fog_alpha");
        if (fsFa) { g_gl.progFogAlpha = LinkCgProgram(vs, fsFa, "wide_fog_alpha"); glDeleteShader(fsFa); }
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

    if (g_gl.progTransPlain)
    {
        g_gl.locTpTex = glGetUniformLocation(g_gl.progTransPlain, "u_tex");
        g_gl.locTpRange = glGetUniformLocation(g_gl.progTransPlain, "u_alphaRange");
    }

    if (g_gl.progFogOnly)
    {
        g_gl.locFgFade = glGetUniformLocation(g_gl.progFogOnly, "u_fade");
        g_gl.locFgFog = glGetUniformLocation(g_gl.progFogOnly, "u_fogColor");
    }
    if (g_gl.progFogAlpha)
    {
        g_gl.locFaTex = glGetUniformLocation(g_gl.progFogAlpha, "u_tex");
        g_gl.locFaFade = glGetUniformLocation(g_gl.progFogAlpha, "u_fade");
        g_gl.locFaFog = glGetUniformLocation(g_gl.progFogAlpha, "u_fogColor");
        g_gl.locFaRange = glGetUniformLocation(g_gl.progFogAlpha, "u_alphaRange");
    }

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
            g_gl.texCache[up.key] = { tid, up.w, up.h, up.opaqueGrid, g_gl.frameCounter,
                                      up.allOpaque, up.binaryAlpha, up.anyOpaque };
        }
        auto& entry = g_gl.texCache.at(up.key);
        entry.allOpaque = up.allOpaque;
        entry.binaryAlpha = up.binaryAlpha;
        entry.anyOpaque = up.anyOpaque;
        entry.opaqueGrid = up.opaqueGrid;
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
void MergePendingUploads(std::vector<u64>& newEvicts, std::vector<PendingTexUpload>& newUploads)
{
    if (newEvicts.empty() && newUploads.empty())
        return;
    std::lock_guard<std::mutex> ulock(g_uploadMutex);
    bool overflowEvicts = false;
    for (u64 k : newEvicts)
    {
        if (g_pendingEvictKeys.size() < 512u)
            g_pendingEvictKeys.push_back(k);
        else
        {
            overflowEvicts = true;
            break;
        }
    }
    if (overflowEvicts)
    {
        // Eviction queue overflowed while RenderScene() was idle: request a full GL texture
        // cache clear on resume so dropped evict keys can never leak GLuints in g_gl.texCache.
        g_pendingEvictKeys.clear();
        g_pendingClearGlCache = true;
        for (u32 i = 0; i < kCpuTexCap; i++)
        {
            if (g_cpuTexTable[i].occupied)
                g_cpuTexTable[i].valid = false;
        }
    }
    // Move replaced entries to the back so g_pendingUploads stays oldest->newest and the
    // current frame's textures are never evicted ahead of stale queued frames.
    const size_t curFrameCount = newUploads.size();
    for (auto& up : newUploads)
    {
        for (auto it = g_pendingUploads.begin(); it != g_pendingUploads.end(); ++it)
        {
            if (it->key == up.key)
            {
                g_pendingUploads.erase(it);
                break;
            }
        }
        g_pendingUploads.push_back(std::move(up));
    }
    // Bound queued RGBA texture uploads so scenes where RenderScene() is skipped
    // (e.g. ws=0 DS SoftRenderer fallback during evolution or cutscenes) can never
    // accumulate unbounded uploads and exhaust the Vita's Newlib heap (std::bad_alloc).
    constexpr size_t kMaxPendingUploadCount = 64u;
    constexpr size_t kMaxPendingUploadBytes = 4u * 1024u * 1024u;
    size_t totalBytes = 0;
    for (const auto& up : g_pendingUploads)
        totalBytes += up.rgba.size() * sizeof(u32);
    const size_t oldFloor = g_pendingUploads.size() > curFrameCount ? (g_pendingUploads.size() - curFrameCount) : 0u;
    size_t drop = 0;
    while ((drop < oldFloor && (g_pendingUploads.size() - drop) > kMaxPendingUploadCount) ||
           (totalBytes > kMaxPendingUploadBytes && (g_pendingUploads.size() - drop) > 1u))
    {
        const auto& stale = g_pendingUploads[drop];
        totalBytes -= stale.rgba.size() * sizeof(u32);
        // Mark CPU meta invalid so the texture is cleanly re-decoded when RenderScene resumes.
        if (CpuTexMeta* e = FindCpuTex(stale.key))
            e->valid = false;
        drop++;
    }
    if (drop > 0)
        g_pendingUploads.erase(g_pendingUploads.begin(), g_pendingUploads.begin() + (ptrdiff_t)drop);
    if (overflowEvicts)
    {
        // Surviving queued uploads will be uploaded right after the GL cache clear.
        for (const auto& up : g_pendingUploads)
        {
            if (CpuTexMeta* e = FindCpuTex(up.key))
                e->valid = true;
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
    std::lock_guard<std::mutex> lock(g_texDirtyMutex);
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

bool HasDirtyTex()
{
    std::lock_guard<std::mutex> lock(g_texDirtyMutex);
    return g_anyTexDirty;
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
    sc.hasFogClearer = false;
    sc.clearFogged = false;
    sc.clearFogFactor = 0.0f;
    sc.clearFogQuadFirst = ~0u;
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
    {
        u64 localTex[16];
        u64 localPal[4];
        bool anyDirty = false;
        {
            std::lock_guard<std::mutex> dlock(g_texDirtyMutex);
            anyDirty = g_anyTexDirty;
            if (anyDirty)
            {
                memcpy(localTex, g_dirtyTexBlocks, sizeof(localTex));
                memcpy(localPal, g_dirtyPalBlocks, sizeof(localPal));
                memset(g_dirtyTexBlocks, 0, sizeof(g_dirtyTexBlocks));
                memset(g_dirtyPalBlocks, 0, sizeof(g_dirtyPalBlocks));
                g_anyTexDirty = false;
            }
        }
        if (anyDirty)
        {
            for (u32 i = 0; i < kCpuTexCap; i++)
            {
                CpuTexMeta& m = g_cpuTexTable[i];
                if (m.occupied && m.valid &&
                    (AnyBlockChanged(localTex, 16, m.tex0, m.tex1) ||
                     AnyBlockChanged(localPal, 4, m.pal0, m.pal1)))
                {
                    m.valid = false;
                }
            }
        }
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
    float maxFrameW = 1.0f;
    {
        float minFrameW = (float)std::max<u32>(clearDepth, 1u);
        float minFrameWAny = minFrameW;
        for (u32 i = 0; i < count; i++)
        {
            const Polygon* poly = list[i];
            if (!poly || poly->Degenerate || poly->IsShadowMask || poly->IsShadow ||
                poly->Type != 0 || poly->NumVertices < 3)
                continue;
            const u32 nv = std::min<u32>(poly->NumVertices, 10u);
            for (u32 k = 0; k < nv; k++)
            {
                const float pw0 = (float)poly->Vertices[k]->Position[3];
                const float pw1 = (float)poly->FinalW[k];
                if (pw0 > maxFrameW) maxFrameW = pw0;
                if (pw1 > maxFrameW) maxFrameW = pw1;
                if (sc.wDepth)
                {
                    const float wz = (float)poly->FinalZ[k];
                    if (wz >= 64.0f && wz < minFrameW) minFrameW = wz;
                    if (wz >= 1.0f && wz < minFrameWAny) minFrameWAny = wz;
                }
            }
        }
        if (sc.wDepth)
        {
            if (minFrameW >= (float)std::max<u32>(clearDepth, 1u) && minFrameWAny < minFrameW)
                minFrameW = minFrameWAny;
            wScale = std::max(1.0f, 0.5f * minFrameW);
        }
    }
    int frameWExp = 0;
    std::frexpf(maxFrameW, &frameWExp);
    const float invFrameW = std::ldexpf(1.0f, -frameWExp);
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
    sc.clearFogged = fogEnabled && fogColorOn && clearAlpha && ((a1 & (1u << 15)) != 0);
    sc.clearFogFactor = sc.clearFogged
        ? EvalFogFactor(clearDepth, g.RenderFogOffset, g.RenderFogShift, g.RenderFogDensityTable)
        : 0.0f;
    if (fogEnabled && fogColorOn)
    {
        bool anyFogged = sc.clearFogged;
        bool anyTransUnfogged = false;
        for (u32 i = 0; i < count; i++)
        {
            const Polygon* poly = list[i];
            if (!poly || poly->Degenerate || poly->IsShadowMask || poly->IsShadow ||
                poly->Type != 0 || poly->NumVertices < 3)
                continue;
            if (poly->Attr & (1u << 15)) anyFogged = true;
            else if (poly->Translucent) anyTransUnfogged = true;
        }
        sc.hasFogClearer = anyFogged && anyTransUnfogged;
        if (!sc.hasFogClearer && sc.clearFogged && sc.clearFogFactor > 0.0f)
        {
            const float fk = sc.clearFogFactor;
            for (int c = 0; c < 3; c++)
                sc.clearColor[c] = sc.clearColor[c] * (1.0f - fk) + sc.fogColor[c] * fk;
        }
    }

    const float invX = 2.0f / (256.0f * 16.0f);
    const float invY = 2.0f / (192.0f * 16.0f);
    const u8* const texMem = g.TexMem;
    const u8* const palMem = g.PalMem;

    // 1-entry MRU cache + flat L2-resident table avoids unordered_map overhead on Core 3!
    u64 lastTexKey = ~0ull;
    bool lastTexOpaque = true;
    bool lastTexAnyOpaque = true;
    u16 lastTexOpaqueGrid = 0xFFFFu;
    auto ensureTexture = [&](u32 texParam, u32 texPal, bool* outAllOpaque = nullptr, bool* outAnyOpaque = nullptr, u16* outOpaqueGrid = nullptr) -> u64 {
        const u32 fmt = (texParam >> 26) & 7u;
        if (!texturing || fmt == 0)
        {
            if (outAllOpaque) *outAllOpaque = true;
            if (outAnyOpaque) *outAnyOpaque = true;
            if (outOpaqueGrid) *outOpaqueGrid = 0xFFFFu;
            return 0ull;
        }
        const u64 key = (u64)(texParam & 0x3FFFFFFFu) | ((u64)(fmt == 7u ? 0u : texPal) << 32);
        if (key == lastTexKey)
        {
            if (outAllOpaque) *outAllOpaque = lastTexOpaque;
            if (outAnyOpaque) *outAnyOpaque = lastTexAnyOpaque;
            if (outOpaqueGrid) *outOpaqueGrid = lastTexOpaqueGrid;
            return key;
        }
        CpuTexMeta* meta = FindOrInsertCpuTex(key);
        if (!meta)
        {
            if (outAllOpaque) *outAllOpaque = false;
            if (outAnyOpaque) *outAnyOpaque = true;
            if (outOpaqueGrid) *outOpaqueGrid = 0u;
            return 0ull;
        }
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
            meta->allOpaque = up.allOpaque;
            meta->anyOpaque = up.anyOpaque;
            meta->opaqueGrid = up.opaqueGrid;
            newUploads.push_back(std::move(up));
            meta->valid = true;
        }
        lastTexKey = key;
        lastTexOpaque = meta->allOpaque;
        lastTexAnyOpaque = meta->anyOpaque;
        lastTexOpaqueGrid = meta->opaqueGrid;
        if (outAllOpaque) *outAllOpaque = meta->allOpaque;
        if (outAnyOpaque) *outAnyOpaque = meta->anyOpaque;
        if (outOpaqueGrid) *outOpaqueGrid = meta->opaqueGrid;
        return key;
    };

    auto drawable = [](const Polygon* poly) -> bool {
        return poly && !poly->Degenerate && !poly->IsShadowMask && !poly->IsShadow &&
               poly->Type == 0 && poly->NumVertices >= 3;
    };
    auto frontFirst = [](const Polygon* poly) -> bool {
        return !poly->Translucent && !(poly->Attr & (1u << 14));
    };
    auto neverDiscards = [&](const Polygon* poly, bool texAllOpaque) -> bool {
        const u32 polyAlpha = (poly->Attr >> 16) & 31u;
        if ((polyAlpha != 31u && polyAlpha != 0u) || g.RenderAlphaRef >= 31u) return false;
        const u32 fmt = texturing ? ((poly->TexParam >> 26) & 7u) : 0u;
        return fmt == 0u || texAllOpaque || ((fmt == 2u || fmt == 3u || fmt == 4u) && !(poly->TexParam & (1u << 29)));
    };

    const float invHalfW = 2.0f / (float)W;
    const float invHalfH = 2.0f / (float)H;
    static thread_local CoplanarRankTable coplanarRanks;
    coplanarRanks.Reset();
    auto appendPoly = [&](const Polygon* poly, u64 texKey, s32 depthBias, bool dilateSeam, float tieZ) {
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
        for (u32 i = 0; i < nv; i++)
        {
            const Vertex* vtx = poly->Vertices[i];
            float z01;
            if (sc.wDepth)
            {
                // FinalZ holds continuous wshifted in W-buffer mode (FinalW has per-polygon wsize shifts).
                const float effW = std::max(1.0f, (float)poly->FinalZ[i] - (float)depthBias);
                const float baseZ = std::min(1.0f, wScale / effW);
                z01 = std::max(0.0f, baseZ - tieZ);
                if (tieZ > 0.0f && baseZ > sc.clearDepthVal && z01 <= sc.clearDepthVal)
                    z01 = std::min(baseZ, sc.clearDepthVal + (2.0f / 16777216.0f));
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
            // Scale clip coords by one per-frame power-of-two invFrameW (zero mantissa rounding!)
            // so shared vertices between adjacent polygons remain 100% bit-identical on SGX543MP4+.
            if (useExactClip)
            {
                const float rw = (float)vtx->Position[3];
                o.px = (float)vtx->Position[0] * invFrameW;
                o.py = (float)vtx->Position[1] * invFrameW;
                o.pz = (ndcZ * rw) * invFrameW;
                o.pw = rw * invFrameW;
            }
            else
            {
                const float w = poly->FinalW[i] > 0 ? (float)poly->FinalW[i] : 1.0f;
                const float ndcX = (float)vtx->HiresPosition[0] * invX - 1.0f;
                const float ndcY = 1.0f - (float)vtx->HiresPosition[1] * invY;
                o.px = (ndcX * w) * invFrameW;
                o.py = (ndcY * w) * invFrameW;
                o.pz = (ndcZ * w) * invFrameW;
                o.pw = w * invFrameW;
            }
            o.r = (float)vr * (1.0f / 63.0f);
            o.g = (float)vg * (1.0f / 63.0f);
            o.b = (float)vb * (1.0f / 63.0f);
            o.a = polyAlpha;
            o.u = (float)vtx->TexCoords[0] * invTexW;
            o.v = (float)vtx->TexCoords[1] * invTexH;
            o.fog = polyFog ? EvalFogFactor((u32)std::max(0, poly->FinalZ[i]), g.RenderFogOffset, g.RenderFogShift, g.RenderFogDensityTable) : 0.0f;
            o.mode = modeVal;
        }

        // Clip-space frustum cull: reject polygons strictly outside [-pw, +pw] in X or Y
        // (saves VBO upload & SGX543MP4+ TA vertex processing in dense forests/cities).
        {
            u32 outMask = 0xFu;
            for (u32 i = 0; i < nv && outMask; i++)
            {
                const float w = v[i].pw;
                if (w <= 0.0f) { outMask = 0; break; }
                u32 m = 0;
                if (v[i].px < -w) m |= 1u;
                if (v[i].px >  w) m |= 2u;
                if (v[i].py < -w) m |= 4u;
                if (v[i].py >  w) m |= 8u;
                outMask &= m;
            }
            if (outMask) return;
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
            // invTexW/H include the 1/16 fixed-point texel scale, so 4*invTex is 0.25 texels
            // (>= 8 FP16 ULPs on 32x32 tiles) while keeping GL_NEAREST strictly inside each texel.
            const float maxInsetU = 4.0f * invTexW;
            const float maxInsetV = 4.0f * invTexH;
            for (u32 i = 0; i < nv; i++)
            {
                const float du = uCen - v[i].u;
                const float dv = vCen - v[i].v;
                const float au = std::fabs(du);
                const float av = std::fabs(dv);
                if (au > 1e-6f) v[i].u += (du > 0.0f ? 1.0f : -1.0f) * std::min(au * 0.125f, maxInsetU);
                if (av > 1e-6f) v[i].v += (dv > 0.0f ? 1.0f : -1.0f) * std::min(av * 0.125f, maxInsetV);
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
                if (v[i].pw <= 1e-7f) { allPosW = false; break; }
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
                    const float marginPx = 0.36f * ((float)H * (1.0f / 192.0f));
                    for (u32 i = 0; i < nv; i++)
                    {
                        const u32 prev = (i == 0u) ? (nv - 1u) : (i - 1u);
                        const float bx = nx[prev] + nx[i];
                        const float by = ny[prev] + ny[i];
                        const float dot = nx[prev] * nx[i] + ny[prev] * ny[i];
                        const float denom = std::max(0.75f, 1.0f + dot);
                        const float scMiter = marginPx / denom;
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
    auto pushBatch = [&](const Polygon* poly, u32 first, u32 vcnt, u64 texKey, u8 pixels, bool early, bool lequal, bool dwrite, u8 pid, u16 subOpaqueMask = 0u) {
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
                prev.subOpaqueMask == subOpaqueMask &&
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
        b.subOpaqueMask = subOpaqueMask;
        b.pixels = pixels;
        b.early = early;
        b.depthLequal = lequal;
        b.depthWrite = dwrite;
        b.polyId = pid;
        sc.batches.push_back(b);
    };

    auto calcPolyTieZ = [&](const Polygon* poly) -> float {
        const u32 nv = std::min<u32>(poly->NumVertices, 10u);
        s32 minW = poly->FinalZ[0], maxW = poly->FinalZ[0];
        float sx0 = 1e9f, sx1 = -1e9f, sy0 = 1e9f, sy1 = -1e9f;
        const float hScaleX = (float)W * (1.0f / 4096.0f);
        const float hScaleY = (float)H * (1.0f / 3072.0f);
        for (u32 k = 0; k < nv; k++)
        {
            if (poly->FinalZ[k] < minW) minW = poly->FinalZ[k];
            if (poly->FinalZ[k] > maxW) maxW = poly->FinalZ[k];
            const float sx = (float)poly->Vertices[k]->HiresPosition[0] * hScaleX;
            const float sy = (float)poly->Vertices[k]->HiresPosition[1] * hScaleY;
            if (sx < sx0) sx0 = sx;
            if (sx > sx1) sx1 = sx;
            if (sy < sy0) sy0 = sy;
            if (sy > sy1) sy1 = sy;
        }
        return coplanarRanks.NextTieZ(
            minW, maxW,
            (s16)std::clamp<int>((int)std::floor(sx0), -4096, 4096),
            (s16)std::clamp<int>((int)std::ceil(sx1), -4096, 4096),
            (s16)std::clamp<int>((int)std::floor(sy0), -4096, 4096),
            (s16)std::clamp<int>((int)std::ceil(sy1), -4096, 4096));
    };

    // Pass 1A: Solid opaque polygons (early == true, never discards) drawn FIRST so SGX543MP4+
    // TBDR hardware HSR populates depth before any cutout/discard shader runs!
    struct CutoutItem
    {
        u32 polyIdx;
        u64 texKey;
        float tieZ;
    };
    static thread_local std::vector<CutoutItem> cutoutItems;
    cutoutItems.clear();
    for (u32 i = 0; i < count; i++)
    {
        const Polygon* poly = list[i];
        if (!drawable(poly) || !frontFirst(poly)) continue;
        bool texOpaque = false;
        u16 texOpaqueGrid = 0u;
        const u64 texKey = ensureTexture(poly->TexParam, poly->TexPalette, &texOpaque, nullptr, &texOpaqueGrid);
        u16 subMask = 0u;
        if (neverDiscards(poly, texOpaque))
        {
            subMask = 0xFFFFu;
        }
        else if (texKey != 0ull && texOpaqueGrid != 0u && g.RenderAlphaRef < 31u)
        {
            const u32 polyAlpha = (poly->Attr >> 16) & 31u;
            if (polyAlpha == 31u || polyAlpha == 0u)
            {
                s16 uvs[10][2];
                const u32 nv = std::min<u32>(poly->NumVertices, 10u);
                for (u32 k = 0; k < nv; k++)
                {
                    uvs[k][0] = poly->Vertices[k]->TexCoords[0];
                    uvs[k][1] = poly->Vertices[k]->TexCoords[1];
                }
                subMask = ComputeSubOpaqueMask(uvs, nv, poly->TexParam, texOpaqueGrid);
            }
        }
        const float tieZ = sc.wDepth ? calcPolyTieZ(poly) : 0.0f;
        if (subMask != 0u)
        {
            const u32 first = (u32)sc.verts.size();
            const bool dilate = sc.wDepth;
            appendPoly(poly, texKey, 0, dilate, tieZ);
            pushBatch(poly, first, (u32)sc.verts.size() - first, texKey, 0, true, false, true, 0, subMask);
        }
        else
        {
            cutoutItems.push_back({ i, texKey, tieZ });
        }
    }

    // Pass 1B: Cutout opaque polygons (with alpha discard) in original submission order
    // (preserves front-to-back overlapping canopy order in Ilex Forest while still drawing AFTER Pass 1A HSR!).
    for (const CutoutItem& item : cutoutItems)
    {
        const Polygon* poly = list[item.polyIdx];
        const u32 first = (u32)sc.verts.size();
        appendPoly(poly, item.texKey, 0, sc.wDepth, item.tieZ);
        pushBatch(poly, first, (u32)sc.verts.size() - first, item.texKey, 0, false, false, true, 0);
    }

    // Pass 2: Decals & Translucent polygons.
    // De-interleave opaque decals/opaque texels (pixels=0/1) ahead of translucent texels (pixels=2)
    // so PowerVR SGX543MP4+ TBDR never alternates punch-through and blended passes per polygon,
    // and consecutive same-texture/same-polyId translucent polygons coalesce into single draw calls.
    struct Pass2TransItem
    {
        const Polygon* poly;
        u32 first;
        u32 vcnt;
        u64 texKey;
        bool lequal;
        bool writeDepth;
        u8 pid;
    };
    static thread_local std::vector<Pass2TransItem> pass2Trans;
    pass2Trans.clear();
    for (u32 i = 0; i < count; i++)
    {
        const Polygon* poly = list[i];
        if (!drawable(poly) || frontFirst(poly)) continue;
        const u32 attr = poly->Attr;
        const u32 polyAlpha = (attr >> 16) & 0x1Fu;
        const bool hasTrans = poly->Translucent && polyAlpha != 0u;
        const bool lequal = (attr & (1u << 14)) != 0;
        const s32 bias = lequal ? (poly->WBuffer ? 0xFF : 0x200) : 0;
        const bool writeDepth = !hasTrans || ((attr & (1u << 11)) != 0);
        const u8 pid = hasTrans ? (u8)(((attr >> 24) & 0x3Fu) + 1u) : 0u;
        bool texAnyOpaque = true;
        const u64 texKey = ensureTexture(poly->TexParam, poly->TexPalette, nullptr, &texAnyOpaque);
        const bool hasOpaque = !poly->Translucent || ((polyAlpha == 31u || polyAlpha == 0u) && texAnyOpaque);

        const u32 first = (u32)sc.verts.size();
        appendPoly(poly, texKey, bias, false, 0.0f);
        const u32 vcnt = (u32)sc.verts.size() - first;
        if (!vcnt) continue;
        if (hasOpaque)
            pushBatch(poly, first, vcnt, texKey, hasTrans ? 1u : 0u, false, lequal, true, 0);
        if (hasTrans)
            pass2Trans.push_back({ poly, first, vcnt, texKey, lequal, writeDepth, pid });
    }
    for (const Pass2TransItem& it : pass2Trans)
        pushBatch(it.poly, it.first, it.vcnt, it.texKey, 2u, false, it.lequal, it.writeDepth, it.pid);

    if (sc.hasFogClearer && sc.clearFogged && sc.clearFogFactor > 0.0f)
    {
        sc.clearFogQuadFirst = (u32)sc.verts.size();
        const float zNdc = sc.clearDepthVal * 2.0f - 1.0f;
        VitaGLVert q[4] = {};
        const float xs[4] = { -1.f, 1.f, 1.f, -1.f };
        const float ys[4] = { -1.f, -1.f, 1.f, 1.f };
        for (int k = 0; k < 4; k++)
        {
            q[k].px = xs[k]; q[k].py = ys[k]; q[k].pz = zNdc; q[k].pw = 1.0f;
            q[k].r = q[k].g = q[k].b = q[k].a = 1.0f;
            q[k].fog = sc.clearFogFactor;
            q[k].mode = 2.0f;
        }
        sc.verts.push_back(q[0]); sc.verts.push_back(q[1]); sc.verts.push_back(q[2]);
        sc.verts.push_back(q[0]); sc.verts.push_back(q[2]); sc.verts.push_back(q[3]);
    }

    MergePendingUploads(newEvicts, newUploads);

    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        sc.valid = true;
        g_pendingIdx = slot;
    }
    return true;
#endif
}

bool BuildSceneFromRaw(const RenderRegs& g,
                       const void* rawCur, u32 curCount,
                       const void* rawPrev, u32 prevCount,
                       const RawPairingView* pairing, bool interpolate,
                       s64 xnum, s64 xden, u32 flushAttrs, int W, int H)
{
#ifndef __vita__
    (void)g; (void)rawCur; (void)curCount; (void)rawPrev; (void)prevCount;
    (void)pairing; (void)interpolate; (void)xnum; (void)xden; (void)flushAttrs; (void)W; (void)H;
    return false;
#else
    if (!g_enabled.load(std::memory_order_acquire)) return false;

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
        g_scenes[slot].valid = false;
        g_scenes[slot].serial = 0;
    }

    VitaGLScene& sc = g_scenes[slot];
    sc.w = W;
    sc.h = H;
    sc.verts.clear();
    sc.batches.clear();
    sc.usesTranslucentIds = false;
    sc.hasFogClearer = false;
    sc.clearFogged = false;
    sc.clearFogFactor = 0.0f;
    sc.clearFogQuadFirst = ~0u;
    std::vector<PendingTexUpload> newUploads;
    std::vector<u64> newEvicts;
    g_buildCounter++;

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

    {
        u64 localTex[16];
        u64 localPal[4];
        bool anyDirty = false;
        {
            std::lock_guard<std::mutex> dlock(g_texDirtyMutex);
            anyDirty = g_anyTexDirty;
            if (anyDirty)
            {
                memcpy(localTex, g_dirtyTexBlocks, sizeof(localTex));
                memcpy(localPal, g_dirtyPalBlocks, sizeof(localPal));
                memset(g_dirtyTexBlocks, 0, sizeof(g_dirtyTexBlocks));
                memset(g_dirtyPalBlocks, 0, sizeof(g_dirtyPalBlocks));
                g_anyTexDirty = false;
            }
        }
        if (anyDirty)
        {
            for (u32 i = 0; i < kCpuTexCap; i++)
            {
                CpuTexMeta& m = g_cpuTexTable[i];
                if (m.occupied && m.valid &&
                    (AnyBlockChanged(localTex, 16, m.tex0, m.tex1) ||
                     AnyBlockChanged(localPal, 4, m.pal0, m.pal1)))
                {
                    m.valid = false;
                }
            }
        }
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
    sc.wDepth = (flushAttrs & 0x2u) != 0;
    const bool autoSortTrans = (flushAttrs & 0x1u) == 0;

    const u32 fc = g.RenderFogColor;
    {
        const u32 fr = (fc << 3) & 0xF8u;
        const u32 fg = (fc >> 2) & 0xF8u;
        const u32 fb = (fc >> 7) & 0xF8u;
        sc.fogColor[0] = (float)(fr | (fr >> 5)) * (1.0f / 255.0f);
        sc.fogColor[1] = (float)(fg | (fg >> 5)) * (1.0f / 255.0f);
        sc.fogColor[2] = (float)(fb | (fb >> 5)) * (1.0f / 255.0f);
    }
    sc.clearFogged = fogEnabled && fogColorOn && clearAlpha && ((a1 & (1u << 15)) != 0);
    sc.clearFogFactor = sc.clearFogged
        ? EvalFogFactor(clearDepth, g.RenderFogOffset, g.RenderFogShift, g.RenderFogDensityTable)
        : 0.0f;

    const GPU3D::RawPolygon* const curArr = static_cast<const GPU3D::RawPolygon*>(rawCur);
    const GPU3D::RawPolygon* const prevArr = static_cast<const GPU3D::RawPolygon*>(rawPrev);
    const bool canInterp = interpolate && prevArr && prevCount > 0 && pairing &&
                           (pairing->Matched * 2u >= curCount);

    struct PrepPoly
    {
        s32 pos[6][4];
        u8 col[6][3];
        s16 uv[6][2];
        u32 attr, texParam, texPal;
        u8 vp[4];
        u8 nv;
        bool translucent;
        bool fullVp;
        float sortYTop, sortYBot;
    };
    static thread_local std::vector<PrepPoly> prep;
    prep.clear();
    prep.reserve(curCount);

    float minFrameW = (float)std::max<u32>(clearDepth, 1u);
    float minFrameWAny = minFrameW;
    float maxFrameW = 1.0f;

    for (u32 i = 0; i < curCount; i++)
    {
        const GPU3D::RawPolygon& cur = curArr[i];
        const u32 attr = cur.PolygonAttr;
        const u32 blendMode = (attr >> 4) & 3u;
        if (blendMode == 3u) continue; // shadow mask/volume
        const u32 nv = (cur.PolygonMode & 1u) ? 4u : 3u;

        PrepPoly p;
        p.attr = attr;
        p.texParam = cur.TexParam;
        p.texPal = cur.TexPalette;
        p.vp[0] = cur.Viewport[0];
        p.vp[1] = cur.Viewport[1];
        p.vp[2] = cur.Viewport[2];
        p.vp[3] = cur.Viewport[3];
        p.nv = (u8)nv;

        for (u32 k = 0; k < nv; k++)
        {
            for (int c = 0; c < 4; c++) p.pos[k][c] = cur.Vertices[k].Position[c];
            for (int c = 0; c < 3; c++) p.col[k][c] = cur.Vertices[k].Color[c];
            p.uv[k][0] = cur.Vertices[k].TexCoords[0];
            p.uv[k][1] = cur.Vertices[k].TexCoords[1];
        }

        // Inline 60fps interpolation (identical to GPU3D_Wide::Replay including Pass 34 UV-flip guard)
        if (canInterp && pairing->Partner)
        {
            const s32 mi = pairing->Partner[i];
            if (mi >= 0 && (u32)mi < prevCount)
            {
                const GPU3D::RawPolygon& prev = prevArr[mi];
                const u32 tp = cur.TexParam;
                const s32 texSize[2] = { (8 << ((tp >> 20) & 7)) * 16, (8 << ((tp >> 23) & 7)) * 16 };
                bool texStep[2] = { false, false };
                for (int c = 0; c < 2; c++)
                {
                    const int d0 = cur.Vertices[0].TexCoords[c] - prev.Vertices[0].TexCoords[c];
                    int minD = d0, maxD = d0;
                    int lo = cur.Vertices[0].TexCoords[c], hi = lo;
                    bool alike = d0 != 0;
                    for (u32 k = 1; k < nv; k++)
                    {
                        const int t = cur.Vertices[k].TexCoords[c];
                        const int di = t - prev.Vertices[k].TexCoords[c];
                        if (di < minD) minD = di;
                        if (di > maxD) maxD = di;
                        lo = std::min(lo, t);
                        hi = std::max(hi, t);
                        if (di != d0) alike = false;
                    }
                    const bool repeatBit = (tp & (1u << (16 + c))) != 0;
                    const bool repeats = repeatBit && (hi - lo > texSize[c] + 16);
                    const bool uvFlipOrScale = (minD < 0 && maxD > 0) || (maxD - minD > 32);
                    texStep[c] = !repeatBit || uvFlipOrScale || (alike && hi > lo && std::abs(d0) >= hi - lo && !repeats);
                }
                for (u32 k = 0; k < nv; k++)
                {
                    const GPU3D::RawVertex& pv = prev.Vertices[k];
                    for (int c = 0; c < 4; c++)
                        p.pos[k][c] = (s32)(((s64)p.pos[k][c] + pv.Position[c]) / 2);
                    for (int c = 0; c < 3; c++)
                        p.col[k][c] = (u8)(((u32)p.col[k][c] + (u32)pv.Color[c]) >> 1);
                    for (int c = 0; c < 2; c++)
                    {
                        const int d = p.uv[k][c] - pv.TexCoords[c];
                        if (!texStep[c] && d > -512 && d < 512)
                            p.uv[k][c] = (s16)((p.uv[k][c] + pv.TexCoords[c]) / 2);
                    }
                }
            }
        }

        // Widescreen X-squeeze (identical to GPU3D_Wide::Replay)
        if (xnum != xden)
        {
            bool fillsView = (nv == 4u);
            bool left = false, right = false, top = false, bottom = false;
            for (u32 k = 0; fillsView && k < 4u; k++)
            {
                const s64 w = p.pos[k][3];
                const s64 tol = std::max<s64>(16, std::abs(w) / 32);
                if (w <= 0 || std::abs(std::abs((s64)p.pos[k][0]) - w) > tol ||
                    std::abs(std::abs((s64)p.pos[k][1]) - w) > tol ||
                    std::abs((s64)p.pos[0][3] - w) > tol)
                    fillsView = false;
                left |= p.pos[k][0] < 0;
                right |= p.pos[k][0] > 0;
                top |= p.pos[k][1] > 0;
                bottom |= p.pos[k][1] < 0;
            }
            fillsView = fillsView && left && right && top && bottom;
            if (fillsView)
            {
                if (cur.TexParam & (1u << 16))
                {
                    s32 centre = (p.uv[0][0] + p.uv[1][0] + p.uv[2][0] + p.uv[3][0]) / 4;
                    for (u32 k = 0; k < 4u; k++)
                        p.uv[k][0] = (s16)std::clamp<s64>(centre + (s64)(p.uv[k][0] - centre) * xden / xnum, -32768, 32767);
                }
            }
            else if (xden == 4096)
            {
                for (u32 k = 0; k < nv; k++)
                {
                    const s64 prod = (s64)p.pos[k][0] * xnum;
                    p.pos[k][0] = (s32)((prod < 0 ? prod + 4095 : prod) >> 12);
                }
            }
            else
            {
                for (u32 k = 0; k < nv; k++)
                    p.pos[k][0] = (s32)((s64)p.pos[k][0] * xnum / xden);
            }
        }

        // Exact DS clip-space backface / frontface culling (matching GPU3D::SubmitPolygon)
        {
            const s32* v0 = p.pos[0];
            const s32* v1 = p.pos[1];
            const s32* v2 = p.pos[2];
            s64 normalX = ((s64)(v0[1] - v1[1]) * (v2[3] - v1[3])) - ((s64)(v0[3] - v1[3]) * (v2[1] - v1[1]));
            s64 normalY = ((s64)(v0[3] - v1[3]) * (v2[0] - v1[0])) - ((s64)(v0[0] - v1[0]) * (v2[3] - v1[3]));
            s64 normalZ = ((s64)(v0[0] - v1[0]) * (v2[1] - v1[1])) - ((s64)(v0[1] - v1[1]) * (v2[0] - v1[0]));
            const u64 normMag = (u64)((normalX >> 31) ^ (normalX >> 63)) |
                                (u64)((normalY >> 31) ^ (normalY >> 63)) |
                                (u64)((normalZ >> 31) ^ (normalZ >> 63));
            if (normMag)
            {
                const u32 shift = (67u - (u32)__builtin_clzll(normMag)) & ~3u;
                normalX >>= shift;
                normalY >>= shift;
                normalZ >>= shift;
            }
            const s64 dot = ((s64)v1[0] * normalX) + ((s64)v1[1] * normalY) + ((s64)v1[3] * normalZ);
            if (dot < 0 && !(attr & (1u << 7))) continue;
            if (dot > 0 && !(attr & (1u << 6))) continue;
        }

        // Clip-space frustum cull (6 planes: +/-W in X, Y, Z) + DS far-plane cull (bit 12 == 0)
        bool needZClip = false;
        bool farCulled = false;
        {
            u32 outMask = 0x3Fu;
            for (u32 k = 0; k < nv; k++)
            {
                const s32 x = p.pos[k][0], y = p.pos[k][1], z = p.pos[k][2], w = p.pos[k][3];
                if (z > w && !(attr & (1u << 12))) { farCulled = true; break; }
                if (w <= 0 || z < -w || z > w) needZClip = true;
                if (w <= 0) { outMask = 0; continue; }
                u32 m = 0;
                if (x < -w) m |= 1u;
                if (x >  w) m |= 2u;
                if (y < -w) m |= 4u;
                if (y >  w) m |= 8u;
                if (z < -w) m |= 16u;
                if (z >  w) m |= 32u;
                outMask &= m;
            }
            if (farCulled || outMask) continue;
        }

        // Inline Sutherland-Hodgman Z-plane clip (z >= -w and z <= w) for the ~2-3% of polygons
        // straddling the camera near/far planes so every vertex passed to VitaGL has w > 0 and -w <= z <= w.
        if (needZClip)
        {
            auto clipZPlane = [](PrepPoly& poly, bool nearPlane) -> bool {
                s32 outPos[6][4];
                u8 outCol[6][3];
                s16 outUv[6][2];
                u32 outN = 0;
                const u32 n = poly.nv;
                for (u32 a = 0; a < n && outN < 6u; a++)
                {
                    const u32 b = (a + 1u == n) ? 0u : (a + 1u);
                    const s64 da = nearPlane ? ((s64)poly.pos[a][2] + poly.pos[a][3]) : ((s64)poly.pos[a][3] - poly.pos[a][2]);
                    const s64 db = nearPlane ? ((s64)poly.pos[b][2] + poly.pos[b][3]) : ((s64)poly.pos[b][3] - poly.pos[b][2]);
                    const bool inA = (da >= 0);
                    const bool inB = (db >= 0);
                    if (inA && outN < 6u)
                    {
                        for (int c = 0; c < 4; c++) outPos[outN][c] = poly.pos[a][c];
                        for (int c = 0; c < 3; c++) outCol[outN][c] = poly.col[a][c];
                        outUv[outN][0] = poly.uv[a][0];
                        outUv[outN][1] = poly.uv[a][1];
                        outN++;
                    }
                    if (inA != inB && outN < 6u)
                    {
                        const double denom = (double)(da - db);
                        const double t = (denom != 0.0) ? std::clamp((double)da / denom, 0.0, 1.0) : 0.0;
                        for (int c = 0; c < 4; c++)
                            outPos[outN][c] = (s32)std::llround((double)poly.pos[a][c] + t * (double)(poly.pos[b][c] - poly.pos[a][c]));
                        for (int c = 0; c < 3; c++)
                            outCol[outN][c] = (u8)std::clamp((int)std::lround((double)poly.col[a][c] + t * (double)(poly.col[b][c] - poly.col[a][c])), 0, 31);
                        for (int c = 0; c < 2; c++)
                            outUv[outN][c] = (s16)std::clamp((int)std::lround((double)poly.uv[a][c] + t * (double)(poly.uv[b][c] - poly.uv[a][c])), -32768, 32767);
                        outN++;
                    }
                }
                if (outN < 3u) return false;
                poly.nv = (u8)outN;
                for (u32 k = 0; k < outN; k++)
                {
                    for (int c = 0; c < 4; c++) poly.pos[k][c] = outPos[k][c];
                    for (int c = 0; c < 3; c++) poly.col[k][c] = outCol[k][c];
                    poly.uv[k][0] = outUv[k][0];
                    poly.uv[k][1] = outUv[k][1];
                }
                return true;
            };
            if (!clipZPlane(p, true) || !clipZPlane(p, false)) continue;
            bool badW = false;
            for (u32 k = 0; k < p.nv; k++)
            {
                if (p.pos[k][3] <= 0) { badW = true; break; }
            }
            if (badW) continue;
        }
        const u32 pnv = p.nv;

        const u32 polyAlpha = (attr >> 16) & 31u;
        const u32 fmt = texturing ? ((cur.TexParam >> 26) & 7u) : 0u;
        p.translucent = (polyAlpha > 0u && polyAlpha < 31u) || (fmt == 1u) || (fmt == 6u);
        const u32 vpW = (cur.Viewport[2] - cur.Viewport[0] + 1u) & 0x1FFu;
        const u32 vpH = (cur.Viewport[1] - cur.Viewport[3] + 1u) & 0xFFu;
        p.fullVp = (cur.Viewport[0] == 0u && cur.Viewport[3] == 0u && vpW == 256u && vpH == 192u);

        for (u32 k = 0; k < pnv; k++)
        {
            const float wz = (float)p.pos[k][3];
            if (wz > maxFrameW) maxFrameW = wz;
            if (sc.wDepth)
            {
                if (wz >= 64.0f && wz < minFrameW) minFrameW = wz;
                if (wz >= 1.0f && wz < minFrameWAny) minFrameWAny = wz;
            }
        }
        if (p.translucent && autoSortTrans)
        {
            float yMin = 1e9f, yMax = -1e9f;
            for (u32 k = 0; k < pnv; k++)
            {
                const float w = p.pos[k][3] > 0 ? (float)p.pos[k][3] : 1.0f;
                const float sy = (1.0f - (float)p.pos[k][1] / w) * 96.0f;
                if (sy < yMin) yMin = sy;
                if (sy > yMax) yMax = sy;
            }
            p.sortYTop = yMin;
            p.sortYBot = yMax;
        }
        else
        {
            p.sortYTop = p.sortYBot = 0.0f;
        }

        prep.push_back(p);
    }

    if (sc.wDepth && minFrameW >= (float)std::max<u32>(clearDepth, 1u) && minFrameWAny < minFrameW)
        minFrameW = minFrameWAny;
    const float wScale = sc.wDepth ? std::max(1.0f, 0.5f * minFrameW) : 1.0f;
    int frameWExp = 0;
    std::frexpf(maxFrameW, &frameWExp);
    const float invFrameW = std::ldexpf(1.0f, -frameWExp);
    sc.clearDepthVal = sc.wDepth
        ? std::min(1.0f, wScale / (float)std::max<u32>(clearDepth, 1u))
        : ((float)clearDepth * (1.0f / 16777216.0f));
    sc.clearStencil = clearAlpha ? 0x80u : 0u;
    if (fogEnabled && fogColorOn)
    {
        bool anyFogged = sc.clearFogged;
        bool anyTransUnfogged = false;
        for (const PrepPoly& pp : prep)
        {
            if (pp.attr & (1u << 15)) anyFogged = true;
            else if (pp.translucent) anyTransUnfogged = true;
        }
        sc.hasFogClearer = anyFogged && anyTransUnfogged;
        if (!sc.hasFogClearer && sc.clearFogged && sc.clearFogFactor > 0.0f)
        {
            const float fk = sc.clearFogFactor;
            for (int c = 0; c < 3; c++)
                sc.clearColor[c] = sc.clearColor[c] * (1.0f - fk) + sc.fogColor[c] * fk;
        }
    }

    const u8* const texMem = g.TexMem;
    const u8* const palMem = g.PalMem;
    u64 lastTexKey = ~0ull;
    bool lastTexOpaque = true;
    bool lastTexAnyOpaque = true;
    u16 lastTexOpaqueGrid = 0xFFFFu;
    auto ensureTexture = [&](u32 texParam, u32 texPal, bool* outAllOpaque = nullptr, bool* outAnyOpaque = nullptr, u16* outOpaqueGrid = nullptr) -> u64 {
        const u32 fmt = (texParam >> 26) & 7u;
        if (!texturing || fmt == 0u)
        {
            if (outAllOpaque) *outAllOpaque = true;
            if (outAnyOpaque) *outAnyOpaque = true;
            if (outOpaqueGrid) *outOpaqueGrid = 0xFFFFu;
            return 0ull;
        }
        const u64 key = (u64)(texParam & 0x3FFFFFFFu) | ((u64)(fmt == 7u ? 0u : texPal) << 32);
        if (key == lastTexKey)
        {
            if (outAllOpaque) *outAllOpaque = lastTexOpaque;
            if (outAnyOpaque) *outAnyOpaque = lastTexAnyOpaque;
            if (outOpaqueGrid) *outOpaqueGrid = lastTexOpaqueGrid;
            return key;
        }
        CpuTexMeta* meta = FindOrInsertCpuTex(key);
        if (!meta)
        {
            if (outAllOpaque) *outAllOpaque = false;
            if (outAnyOpaque) *outAnyOpaque = true;
            if (outOpaqueGrid) *outOpaqueGrid = 0u;
            return 0ull;
        }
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
            meta->allOpaque = up.allOpaque;
            meta->anyOpaque = up.anyOpaque;
            meta->opaqueGrid = up.opaqueGrid;
            newUploads.push_back(std::move(up));
            meta->valid = true;
        }
        lastTexKey = key;
        lastTexOpaque = meta->allOpaque;
        lastTexAnyOpaque = meta->anyOpaque;
        lastTexOpaqueGrid = meta->opaqueGrid;
        if (outAllOpaque) *outAllOpaque = meta->allOpaque;
        if (outAnyOpaque) *outAnyOpaque = meta->anyOpaque;
        if (outOpaqueGrid) *outOpaqueGrid = meta->opaqueGrid;
        return key;
    };

    auto frontFirst = [](const PrepPoly& p) -> bool {
        return !p.translucent && !(p.attr & (1u << 14));
    };
    auto neverDiscards = [&](const PrepPoly& p, bool texAllOpaque) -> bool {
        const u32 polyAlpha = (p.attr >> 16) & 31u;
        if ((polyAlpha != 31u && polyAlpha != 0u) || g.RenderAlphaRef >= 31u) return false;
        const u32 fmt = texturing ? ((p.texParam >> 26) & 7u) : 0u;
        return fmt == 0u || texAllOpaque || ((fmt == 2u || fmt == 3u || fmt == 4u) && !(p.texParam & (1u << 29)));
    };

    const float invHalfW = 2.0f / (float)W;
    const float invHalfH = 2.0f / (float)H;
    static thread_local CoplanarRankTable coplanarRanks;
    coplanarRanks.Reset();
    auto appendPoly = [&](const PrepPoly& p, u64 texKey, s32 depthBias, bool dilateSeam, float tieZ) {
        const u32 attr = p.attr;
        const u32 polyAlphaRaw = (attr >> 16) & 31u;
        const float polyAlpha = (polyAlphaRaw == 0u ? 31.0f : (float)polyAlphaRaw) * (1.0f / 31.0f);
        const u32 blendMode = (attr >> 4) & 3u;
        const bool isToon = (blendMode == 2u) && !highlightMode;
        const bool isHighlight = (blendMode == 2u) && highlightMode;
        const bool polyFog = fogEnabled && fogColorOn && ((attr & (1u << 15)) != 0);
        const float modeVal = (texKey == 0ull) ? 2.0f : ((blendMode & 1u) ? 1.0f : 0.0f);
        const float invTexW = texKey ? (1.0f / (float)((8u << ((p.texParam >> 20) & 7u)) * 16u)) : 0.0f;
        const float invTexH = texKey ? (1.0f / (float)((8u << ((p.texParam >> 23) & 7u)) * 16u)) : 0.0f;

        float vpScaleX = 1.0f, vpOffX = 0.0f, vpScaleY = 1.0f, vpOffY = 0.0f;
        if (!p.fullVp)
        {
            const float vw = (float)((p.vp[2] - p.vp[0] + 1u) & 0x1FFu);
            const float vh = (float)((p.vp[1] - p.vp[3] + 1u) & 0xFFu);
            vpScaleX = vw * (1.0f / 256.0f);
            vpOffX = ((float)p.vp[0] + 0.5f * vw) * (1.0f / 128.0f) - 1.0f;
            vpScaleY = vh * (1.0f / 192.0f);
            vpOffY = 1.0f - ((float)p.vp[3] + 0.5f * vh) * (1.0f / 96.0f);
        }

        VitaGLVert v[6];
        const u32 nv = p.nv;
        for (u32 k = 0; k < nv; k++)
        {
            const float rx = (float)p.pos[k][0];
            const float ry = (float)p.pos[k][1];
            const float rz = (float)p.pos[k][2];
            const float rw = (float)p.pos[k][3];

            float pzRaw;
            u32 fogZ = 0u;
            if (sc.wDepth)
            {
                fogZ = rw > 0.0f ? (u32)rw : 0u;
                if (depthBias == 0 && rw >= wScale)
                {
                    // Exact W-buffer clip Z without (wScale/rw)*rw roundtrip rounding;
                    // 1.0f + 2.0f * tieZ is bit-exact in float32 for rank*4-ULP D24S8 tie-breaking.
                    pzRaw = std::clamp(2.0f * wScale - rw * (1.0f + 2.0f * tieZ), -rw, rw);
                    if (tieZ > 0.0f)
                    {
                        const float baseZ = wScale / rw;
                        if (baseZ > sc.clearDepthVal && baseZ - tieZ <= sc.clearDepthVal)
                        {
                            const float z01 = std::min(baseZ, sc.clearDepthVal + (2.0f / 16777216.0f));
                            pzRaw = (z01 * 2.0f - 1.0f) * rw;
                        }
                    }
                }
                else
                {
                    const float effW = std::max(1.0f, rw - (float)depthBias);
                    const float baseZ = std::min(1.0f, wScale / effW);
                    float z01 = std::max(0.0f, baseZ - tieZ);
                    if (tieZ > 0.0f && baseZ > sc.clearDepthVal && z01 <= sc.clearDepthVal)
                        z01 = std::min(baseZ, sc.clearDepthVal + (2.0f / 16777216.0f));
                    pzRaw = (z01 * 2.0f - 1.0f) * rw;
                }
            }
            else
            {
                const float rawZ = (rw > 0.0f) ? (rz / rw) : 0.0f;
                const float dsZ = std::clamp((rawZ * 0.5f + 0.5f) * 16777216.0f - (float)depthBias, 0.0f, 16777215.0f);
                const float z01 = dsZ * (1.0f / 16777216.0f);
                fogZ = (u32)dsZ;
                pzRaw = (z01 * 2.0f - 1.0f) * rw;
            }

            u32 vr = p.col[k][0] ? (((u32)p.col[k][0] << 1) + 1u) : 0u;
            u32 vg = p.col[k][1] ? (((u32)p.col[k][1] << 1) + 1u) : 0u;
            u32 vb = p.col[k][2] ? (((u32)p.col[k][2] << 1) + 1u) : 0u;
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

            // Scale clip coords by one per-frame power-of-two invFrameW (zero mantissa rounding!)
            // so shared vertices between adjacent polygons remain 100% bit-identical on SGX543MP4+.
            VitaGLVert& o = v[k];
            if (p.fullVp)
            {
                o.px = rx * invFrameW;
                o.py = ry * invFrameW;
            }
            else
            {
                o.px = (rx * vpScaleX + rw * vpOffX) * invFrameW;
                o.py = (ry * vpScaleY + rw * vpOffY) * invFrameW;
            }
            o.pz = pzRaw * invFrameW;
            o.pw = rw * invFrameW;
            o.r = (float)vr * (1.0f / 63.0f);
            o.g = (float)vg * (1.0f / 63.0f);
            o.b = (float)vb * (1.0f / 63.0f);
            o.a = polyAlpha;
            o.u = (float)p.uv[k][0] * invTexW;
            o.v = (float)p.uv[k][1] * invTexH;
            o.fog = polyFog ? EvalFogFactor(fogZ, g.RenderFogOffset, g.RenderFogShift, g.RenderFogDensityTable) : 0.0f;
            o.mode = modeVal;
        }

        if (texKey != 0ull && nv >= 3u)
        {
            float uCen = 0.0f, vCen = 0.0f;
            const float invN = 1.0f / (float)nv;
            for (u32 k = 0; k < nv; k++) { uCen += v[k].u; vCen += v[k].v; }
            uCen *= invN;
            vCen *= invN;
            // invTexW/H include the 1/16 fixed-point texel scale, so 4*invTex is 0.25 texels
            // (>= 8 FP16 ULPs on 32x32 tiles) while keeping GL_NEAREST strictly inside each texel.
            const float maxInsetU = 4.0f * invTexW;
            const float maxInsetV = 4.0f * invTexH;
            for (u32 k = 0; k < nv; k++)
            {
                const float du = uCen - v[k].u;
                const float dv = vCen - v[k].v;
                const float au = std::fabs(du);
                const float av = std::fabs(dv);
                if (au > 1e-6f) v[k].u += (du > 0.0f ? 1.0f : -1.0f) * std::min(au * 0.125f, maxInsetU);
                if (av > 1e-6f) v[k].v += (dv > 0.0f ? 1.0f : -1.0f) * std::min(av * 0.125f, maxInsetV);
            }
        }

        if (dilateSeam && nv >= 3u)
        {
            float sx[6], sy[6];
            bool allPosW = true;
            for (u32 k = 0; k < nv; k++)
            {
                if (v[k].pw <= 1e-7f) { allPosW = false; break; }
                const float iw = 1.0f / v[k].pw;
                sx[k] = (v[k].px * iw * 0.5f + 0.5f) * (float)W;
                sy[k] = (0.5f - v[k].py * iw * 0.5f) * (float)H;
            }
            if (allPosW)
            {
                float area2 = 0.0f;
                for (u32 k = 0; k < nv; k++)
                {
                    const u32 j = (k + 1u == nv) ? 0u : (k + 1u);
                    area2 += sx[k] * sy[j] - sx[j] * sy[k];
                }
                if (std::fabs(area2) >= 8.0f)
                {
                    const float sign = (area2 > 0.0f) ? 1.0f : -1.0f;
                    float nx[6], ny[6];
                    for (u32 k = 0; k < nv; k++)
                    {
                        const u32 j = (k + 1u == nv) ? 0u : (k + 1u);
                        const float dx = sx[j] - sx[k];
                        const float dy = sy[j] - sy[k];
                        const float len2 = dx * dx + dy * dy;
                        if (len2 > 1e-4f)
                        {
                            const float invL = FastInvSqrt(len2);
                            nx[k] = sign * dy * invL;
                            ny[k] = -sign * dx * invL;
                        }
                        else
                        {
                            nx[k] = ny[k] = 0.0f;
                        }
                    }
                    const float marginPx = 0.36f * ((float)H * (1.0f / 192.0f));
                    for (u32 k = 0; k < nv; k++)
                    {
                        const u32 prev = (k == 0u) ? (nv - 1u) : (k - 1u);
                        const float bx = nx[prev] + nx[k];
                        const float by = ny[prev] + ny[k];
                        const float dot = nx[prev] * nx[k] + ny[prev] * ny[k];
                        const float denom = std::max(0.75f, 1.0f + dot);
                        const float scMiter = marginPx / denom;
                        v[k].px += (bx * scMiter * invHalfW) * v[k].pw;
                        v[k].py -= (by * scMiter * invHalfH) * v[k].pw;
                    }
                }
            }
        }

        for (u32 k = 1; k + 1u < nv; k++)
        {
            sc.verts.push_back(v[0]);
            sc.verts.push_back(v[k]);
            sc.verts.push_back(v[k + 1]);
        }
    };

    sc.verts.reserve(prep.size() * 6);
    sc.batches.reserve(128);

    auto pushBatch = [&](const PrepPoly& p, u32 first, u32 vcnt, u64 texKey, u8 pixels, bool early, bool lequal, bool dwrite, u8 pid, u16 subOpaqueMask = 0u) {
        if (!vcnt) return;
        const u32 alpha = (p.attr >> 16) & 31u;
        const bool fullAlpha = alpha == 0u || alpha == 31u;
        const bool decal = texKey && (p.attr & (1u << 4));
        const bool unfogged = !(fogEnabled && fogColorOn && (p.attr & (1u << 15)));
        sc.usesTranslucentIds |= (pixels == 2u);
        if (!sc.batches.empty())
        {
            VitaGLBatch& prev = sc.batches.back();
            if (prev.first + prev.count == first && prev.texKey == texKey && prev.pixels == pixels &&
                prev.subOpaqueMask == subOpaqueMask &&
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
        b.subOpaqueMask = subOpaqueMask;
        b.pixels = pixels;
        b.early = early;
        b.depthLequal = lequal;
        b.depthWrite = dwrite;
        b.polyId = pid;
        sc.batches.push_back(b);
    };

    auto calcPrepTieZ = [&](const PrepPoly& p) -> float {
        s32 minW = p.pos[0][3], maxW = p.pos[0][3];
        float vpScaleX = 1.0f, vpOffX = 0.0f, vpScaleY = 1.0f, vpOffY = 0.0f;
        if (!p.fullVp)
        {
            const float vw = (float)((p.vp[2] - p.vp[0] + 1u) & 0x1FFu);
            const float vh = (float)((p.vp[1] - p.vp[3] + 1u) & 0xFFu);
            vpScaleX = vw * (1.0f / 256.0f);
            vpOffX = ((float)p.vp[0] + 0.5f * vw) * (1.0f / 128.0f) - 1.0f;
            vpScaleY = vh * (1.0f / 192.0f);
            vpOffY = 1.0f - ((float)p.vp[3] + 0.5f * vh) * (1.0f / 96.0f);
        }
        float sx0 = 1e9f, sx1 = -1e9f, sy0 = 1e9f, sy1 = -1e9f;
        for (u32 k = 0; k < p.nv; k++)
        {
            const s32 w = p.pos[k][3];
            if (w < minW) minW = w;
            if (w > maxW) maxW = w;
            if (w > 0)
            {
                const float iw = 1.0f / (float)w;
                float ndcX = (float)p.pos[k][0] * iw;
                float ndcY = (float)p.pos[k][1] * iw;
                if (!p.fullVp)
                {
                    ndcX = ndcX * vpScaleX + vpOffX;
                    ndcY = ndcY * vpScaleY + vpOffY;
                }
                const float sx = (ndcX * 0.5f + 0.5f) * (float)W;
                const float sy = (0.5f - ndcY * 0.5f) * (float)H;
                if (sx < sx0) sx0 = sx;
                if (sx > sx1) sx1 = sx;
                if (sy < sy0) sy0 = sy;
                if (sy > sy1) sy1 = sy;
            }
        }
        return coplanarRanks.NextTieZ(
            minW, maxW,
            (s16)std::clamp<int>((int)std::floor(sx0), -4096, 4096),
            (s16)std::clamp<int>((int)std::ceil(sx1), -4096, 4096),
            (s16)std::clamp<int>((int)std::floor(sy0), -4096, 4096),
            (s16)std::clamp<int>((int)std::ceil(sy1), -4096, 4096));
    };

    struct SolidItem { u32 idx; u64 texKey; u16 subOpaqueMask; float tieZ; };
    struct CutoutItem { u32 idx; u64 texKey; float tieZ; };
    static thread_local std::vector<SolidItem> solidItems;
    static thread_local std::vector<CutoutItem> cutoutItems;
    static thread_local std::vector<u32> pass2OpaqueDecals;
    static thread_local std::vector<u32> pass2Translucent;
    solidItems.clear();
    cutoutItems.clear();
    pass2OpaqueDecals.clear();
    pass2Translucent.clear();

    const u32 prepCount = (u32)prep.size();
    for (u32 i = 0; i < prepCount; i++)
    {
        const PrepPoly& p = prep[i];
        if (!frontFirst(p))
        {
            if (p.translucent) pass2Translucent.push_back(i);
            else pass2OpaqueDecals.push_back(i);
            continue;
        }
        bool texOpaque = false;
        u16 texOpaqueGrid = 0u;
        const u64 texKey = ensureTexture(p.texParam, p.texPal, &texOpaque, nullptr, &texOpaqueGrid);
        u16 subMask = 0u;
        if (neverDiscards(p, texOpaque))
        {
            subMask = 0xFFFFu;
        }
        else if (texKey != 0ull && texOpaqueGrid != 0u && g.RenderAlphaRef < 31u)
        {
            const u32 polyAlpha = (p.attr >> 16) & 31u;
            if (polyAlpha == 31u || polyAlpha == 0u)
                subMask = ComputeSubOpaqueMask(p.uv, p.nv, p.texParam, texOpaqueGrid);
        }
        // Compute coplanar tieZ in original DS submission order before Pass 1A/1B split
        // so coplanar cutout decals submitted before/after solid tiles keep exact DS priority.
        const float tieZ = sc.wDepth ? calcPrepTieZ(p) : 0.0f;
        if (subMask != 0u)
        {
            solidItems.push_back({ i, texKey, subMask, tieZ });
        }
        else
        {
            cutoutItems.push_back({ i, texKey, tieZ });
        }
    }

    // Pass 1A: Solid opaque polygons (early == true, never discards) in strict DS submission order
    // so coplanar GL_LESS/GL_GREATER polygons (roads, doors, signs, walls) tie-break accurately
    // while still populating SGX543MP4+ TBDR HSR depth before Pass 1B cutouts!
    for (const SolidItem& item : solidItems)
    {
        const PrepPoly& p = prep[item.idx];
        const u32 first = (u32)sc.verts.size();
        // Every solidItem passed neverDiscards() or 4x4 sub-tile opacity (e.g. nsandp straight borders).
        const bool dilate = sc.wDepth;
        appendPoly(p, item.texKey, 0, dilate, item.tieZ);
        pushBatch(p, first, (u32)sc.verts.size() - first, item.texKey, 0, true, false, true, 0, item.subOpaqueMask);
    }

    // Pass 1B: Cutout opaque polygons in submission order (dilated in wDepth mode so corner
    // path/snow/shoreline T-junctions over black clear void close while alpha=0 texels still discard).
    for (const CutoutItem& item : cutoutItems)
    {
        const PrepPoly& p = prep[item.idx];
        const u32 first = (u32)sc.verts.size();
        appendPoly(p, item.texKey, 0, sc.wDepth, item.tieZ);
        pushBatch(p, first, (u32)sc.verts.size() - first, item.texKey, 0, false, false, true, 0);
    }

    // Pass 2A: Opaque decals (depth-equal)
    for (u32 idx : pass2OpaqueDecals)
    {
        const PrepPoly& p = prep[idx];
        const u64 texKey = ensureTexture(p.texParam, p.texPal);
        const s32 bias = sc.wDepth ? 0xFF : 0x200;
        const u32 first = (u32)sc.verts.size();
        appendPoly(p, texKey, bias, false, 0.0f);
        pushBatch(p, first, (u32)sc.verts.size() - first, texKey, 0, false, true, true, 0);
    }

    // Pass 2B: Translucent polygons (Y-sorted when autoSortTrans is set, else submission order)
    if (autoSortTrans && pass2Translucent.size() > 1u)
    {
        std::stable_sort(pass2Translucent.begin(), pass2Translucent.end(), [&](u32 a, u32 b) {
            if (prep[a].sortYBot != prep[b].sortYBot) return prep[a].sortYBot < prep[b].sortYBot;
            return prep[a].sortYTop < prep[b].sortYTop;
        });
    }
    struct RawTransItem
    {
        u32 idx;
        u32 first;
        u32 vcnt;
        u64 texKey;
        bool lequal;
        bool writeDepth;
        u8 pid;
    };
    static thread_local std::vector<RawTransItem> rawTrans;
    rawTrans.clear();
    for (u32 idx : pass2Translucent)
    {
        const PrepPoly& p = prep[idx];
        const u32 attr = p.attr;
        const u32 polyAlpha = (attr >> 16) & 0x1Fu;
        const bool hasTrans = polyAlpha != 0u;
        const bool lequal = (attr & (1u << 14)) != 0;
        const s32 bias = lequal ? (sc.wDepth ? 0xFF : 0x200) : 0;
        const bool writeDepth = !hasTrans || ((attr & (1u << 11)) != 0);
        const u8 pid = hasTrans ? (u8)(((attr >> 24) & 0x3Fu) + 1u) : 0u;
        bool texAnyOpaque = true;
        const u64 texKey = ensureTexture(p.texParam, p.texPal, nullptr, &texAnyOpaque);
        const bool hasOpaque = (polyAlpha == 31u || polyAlpha == 0u) && texAnyOpaque;
        const u32 first = (u32)sc.verts.size();
        appendPoly(p, texKey, bias, false, 0.0f);
        const u32 vcnt = (u32)sc.verts.size() - first;
        if (!vcnt) continue;
        if (hasOpaque)
            pushBatch(p, first, vcnt, texKey, hasTrans ? 1u : 0u, false, lequal, true, 0);
        if (hasTrans)
            rawTrans.push_back({ idx, first, vcnt, texKey, lequal, writeDepth, pid });
    }
    for (const RawTransItem& it : rawTrans)
        pushBatch(prep[it.idx], it.first, it.vcnt, it.texKey, 2u, false, it.lequal, it.writeDepth, it.pid);

    if (sc.hasFogClearer && sc.clearFogged && sc.clearFogFactor > 0.0f)
    {
        sc.clearFogQuadFirst = (u32)sc.verts.size();
        const float zNdc = sc.clearDepthVal * 2.0f - 1.0f;
        VitaGLVert q[4] = {};
        const float xs[4] = { -1.f, 1.f, 1.f, -1.f };
        const float ys[4] = { -1.f, -1.f, 1.f, 1.f };
        for (int k = 0; k < 4; k++)
        {
            q[k].px = xs[k]; q[k].py = ys[k]; q[k].pz = zNdc; q[k].pw = 1.0f;
            q[k].r = q[k].g = q[k].b = q[k].a = 1.0f;
            q[k].fog = sc.clearFogFactor;
            q[k].mode = 2.0f;
        }
        sc.verts.push_back(q[0]); sc.verts.push_back(q[1]); sc.verts.push_back(q[2]);
        sc.verts.push_back(q[0]); sc.verts.push_back(q[2]); sc.verts.push_back(q[3]);
    }

    MergePendingUploads(newEvicts, newUploads);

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

    // Setup viewport & scissor (OpenGL origin is bottom-left); keep GL_SCISSOR_TEST disabled
    // on full-screen clears so SGX543MP4+ uses its 0-cost TBDR hardware tile clear!
    const int glY = outH - (vy + vh);
    glViewport(vx, glY, vw, vh);
    const int scX = clipW > 0 ? clipX : vx;
    const int scY = clipH > 0 ? (outH - (clipY + clipH)) : glY;
    const int scW = clipW > 0 ? clipW : vw;
    const int scH = clipH > 0 ? clipH : vh;
    const bool fullScreenScissor = (scX == 0 && scY == 0 && scW == outW && scH == outH);
    if (fullScreenScissor)
    {
        glDisable(GL_SCISSOR_TEST);
    }
    else
    {
        glScissor(scX, scY, scW, scH);
        glEnable(GL_SCISSOR_TEST);
    }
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
        GLenum curDepthFunc = 0;
        int curDepthMask = -1;
        glDisable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        const bool deferFog = sc.hasFogClearer && g_gl.progFogOnly && g_gl.progFogAlpha;
        const float inlineFogScale = deferFog ? 0.0f : 1.0f;
        auto bindProg = [&](GLuint prog) {
            if (curProg == prog) return;
            curProg = prog;
            glUseProgram(prog);
            if (prog == g_gl.progOpaque)
            {
                glUniform1i(g_gl.locOpTex, 0);
                glUniform4f(g_gl.locOpFade, fadeScale, fadeScale, fadeScale, fadeAdd);
                glUniform4f(g_gl.locOpFog, sc.fogColor[0], sc.fogColor[1], sc.fogColor[2], inlineFogScale);
            }
            else if (prog == g_gl.progAlpha)
            {
                glUniform1i(g_gl.locAlTex, 0);
                glUniform4f(g_gl.locAlFade, fadeScale, fadeScale, fadeScale, fadeAdd);
                glUniform4f(g_gl.locAlFog, sc.fogColor[0], sc.fogColor[1], sc.fogColor[2], inlineFogScale);
            }
            else if (prog == g_gl.progTransPlain)
            {
                glUniform1i(g_gl.locTpTex, 0);
            }
            else if (prog == g_gl.progFogOnly)
            {
                glUniform4f(g_gl.locFgFade, fadeScale, fadeScale, fadeScale, fadeAdd);
                glUniform4f(g_gl.locFgFog, sc.fogColor[0], sc.fogColor[1], sc.fogColor[2], 1.0f);
            }
            else if (prog == g_gl.progFogAlpha)
            {
                glUniform1i(g_gl.locFaTex, 0);
                glUniform4f(g_gl.locFaFade, fadeScale, fadeScale, fadeScale, fadeAdd);
                glUniform4f(g_gl.locFaFog, sc.fogColor[0], sc.fogColor[1], sc.fogColor[2], 1.0f);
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
            const bool subOpaqueOk = b.early && b.subOpaqueMask != 0u && texture &&
                                     ((texture->opaqueGrid & b.subOpaqueMask) == b.subOpaqueMask);
            const bool solid = b.fullAlpha && (b.decal || !texture || texture->allOpaque || subOpaqueOk);
            const bool binary = solid || (b.fullAlpha && texture && texture->binaryAlpha);
            if (b.pixels == 2 && binary) continue;
            const bool passesOne = b.pixels == 1 || sc.alphaRef < 1.0f;
            const bool plain = !b.decal && b.unfogged && fadeK == 1.0f && whiteK == 0.0f;
            const GLenum dfunc = sc.wDepth
                ? (b.depthLequal ? GL_GEQUAL : GL_GREATER)
                : (b.depthLequal ? GL_LEQUAL : GL_LESS);
            if (curDepthFunc != dfunc) { curDepthFunc = dfunc; glDepthFunc(dfunc); }
            const int dmask = b.depthWrite ? 1 : 0;
            if (curDepthMask != dmask) { curDepthMask = dmask; glDepthMask(b.depthWrite ? GL_TRUE : GL_FALSE); }

            if (solid && passesOne)
            {
                bindProg(plain && g_gl.progModulate ? g_gl.progModulate : g_gl.progOpaque);
                if (curBlend) { glDisable(GL_BLEND); curBlend = false; }
                if (sc.usesTranslucentIds) glStencilFunc(GL_ALWAYS, 0x80, 0xFF);
                glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
            }
            else if (b.pixels != 2)
            {
                // Opaque cutout or opaque pixels of a mixed polygon
                if (b.pixels == 1 && texture && !texture->anyOpaque) continue;
                if (plain && binary && passesOne && g_gl.progCutout)
                    bindProg(g_gl.progCutout);
                else if (plain && b.texKey != 0ull && g_gl.progTransPlain)
                {
                    bindProg(g_gl.progTransPlain);
                    const float minA = (b.pixels == 1) ? 0.967f : sc.alphaRef;
                    glUniform4f(g_gl.locTpRange, minA, 1.01f, 0.0f, 0.0f);
                }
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
                if (plain && b.texKey != 0ull && g_gl.progTransPlain)
                {
                    bindProg(g_gl.progTransPlain);
                    glUniform4f(g_gl.locTpRange, sc.alphaRef, 0.967f, 0.0f, 0.0f);
                }
                else
                {
                    bindProg(g_gl.progAlpha);
                    glUniform4f(g_gl.locAlRange, sc.alphaRef, 0.967f, 0.0f, 0.0f);
                }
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

        // Deferred DS post-process fog for caves with unfogged light-circle polygons (Dark Cave):
        // Step A writes per-pixel fog mask (1=fogged, 0=cleared by unfogged translucent polygons) into stencil;
        // Step B blends fogColor once per fogged pixel (stencil 1 -> 0 prevents double-fogging).
        if (deferFog)
        {
            glEnable(GL_STENCIL_TEST);
            glStencilMask(0xFF);
            glClearStencil(sc.clearFogged ? 1 : 0);
            glClear(GL_STENCIL_BUFFER_BIT);
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glDepthMask(GL_FALSE);
            curDepthMask = 0;
            if (curBlend) { glDisable(GL_BLEND); curBlend = false; }
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
            const GLenum transMaskFunc = sc.wDepth ? GL_GEQUAL : GL_LEQUAL;
            for (const VitaGLBatch& b : sc.batches)
            {
                // DS hardware ANDs translucent polygon fog bit with destination (GPU3D_Soft.cpp:1563),
                // so fogged translucent batches never overwrite stencil 0 -> 1.
                if (b.pixels == 2 && !b.unfogged) continue;
                const GlTexEntry* texture = bindTex(b.texKey);
                const bool subOpaqueOk = b.early && b.subOpaqueMask != 0u && texture &&
                                         ((texture->opaqueGrid & b.subOpaqueMask) == b.subOpaqueMask);
                const bool solid = b.fullAlpha && (b.decal || !texture || texture->allOpaque || subOpaqueOk);
                const bool binary = solid || (b.fullAlpha && texture && texture->binaryAlpha);
                if (b.pixels == 2 && binary) continue;
                const bool passesOne = b.pixels == 1 || sc.alphaRef < 1.0f;
                const GLenum dfunc = (b.pixels == 2) ? transMaskFunc : GL_EQUAL;
                if (curDepthFunc != dfunc) { curDepthFunc = dfunc; glDepthFunc(dfunc); }
                glStencilFunc(GL_ALWAYS, b.unfogged ? 0 : 1, 0xFF);
                if (solid && passesOne)
                {
                    bindProg(g_gl.progModulate ? g_gl.progModulate : g_gl.progOpaque);
                }
                else if (b.pixels != 2)
                {
                    if (b.pixels == 1 && texture && !texture->anyOpaque) continue;
                    if (binary && passesOne && g_gl.progCutout)
                        bindProg(g_gl.progCutout);
                    else
                    {
                        bindProg(g_gl.progAlpha);
                        const float minA = (b.pixels == 1) ? 0.967f : sc.alphaRef;
                        glUniform4f(g_gl.locAlRange, minA, 1.01f, 0.0f, 0.0f);
                    }
                }
                else
                {
                    bindProg(g_gl.progAlpha);
                    glUniform4f(g_gl.locAlRange, sc.alphaRef, 0.967f, 0.0f, 0.0f);
                }
                glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
            }

            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glEnable(GL_BLEND);
            curBlend = true;
            glBlendEquation(GL_FUNC_ADD);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            glStencilFunc(GL_EQUAL, 1, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, GL_ZERO);

            for (const VitaGLBatch& b : sc.batches)
            {
                if (b.unfogged) continue;
                const GlTexEntry* texture = bindTex(b.texKey);
                const bool subOpaqueOk = b.early && b.subOpaqueMask != 0u && texture &&
                                         ((texture->opaqueGrid & b.subOpaqueMask) == b.subOpaqueMask);
                const bool solid = b.fullAlpha && (b.decal || !texture || texture->allOpaque || subOpaqueOk);
                const bool binary = solid || (b.fullAlpha && texture && texture->binaryAlpha);
                if (b.pixels == 2 && binary) continue;
                const bool passesOne = b.pixels == 1 || sc.alphaRef < 1.0f;
                const GLenum dfunc = (b.pixels == 2) ? transMaskFunc : GL_EQUAL;
                if (curDepthFunc != dfunc) { curDepthFunc = dfunc; glDepthFunc(dfunc); }
                if (solid && passesOne)
                {
                    bindProg(g_gl.progFogOnly);
                }
                else if (b.pixels != 2)
                {
                    if (b.pixels == 1 && texture && !texture->anyOpaque) continue;
                    bindProg(g_gl.progFogAlpha);
                    const float minA = (b.pixels == 1) ? 0.967f : sc.alphaRef;
                    glUniform4f(g_gl.locFaRange, minA, 1.01f, 0.0f, 0.0f);
                }
                else
                {
                    bindProg(g_gl.progFogAlpha);
                    glUniform4f(g_gl.locFaRange, sc.alphaRef, 0.967f, 0.0f, 0.0f);
                }
                glDrawArrays(GL_TRIANGLES, (GLint)b.first, (GLsizei)b.count);
            }
            // Apply rear clear-plane fog after all fogged geometry has cleared its stencil (1 -> 0),
            // using GL_ALWAYS to avoid W-buffer float precision loss on GL_EQUAL.
            if (sc.clearFogQuadFirst != ~0u && !keepUnderlyingBg)
            {
                if (curDepthFunc != GL_ALWAYS) { curDepthFunc = GL_ALWAYS; glDepthFunc(GL_ALWAYS); }
                bindProg(g_gl.progFogOnly);
                glDrawArrays(GL_TRIANGLES, (GLint)sc.clearFogQuadFirst, 6);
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
    if (g_gl.progTransPlain) { glDeleteProgram(g_gl.progTransPlain); g_gl.progTransPlain = 0; }
    if (g_gl.progFogOnly) { glDeleteProgram(g_gl.progFogOnly); g_gl.progFogOnly = 0; }
    if (g_gl.progFogAlpha) { glDeleteProgram(g_gl.progFogAlpha); g_gl.progFogAlpha = 0; }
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
    {
        std::lock_guard<std::mutex> dlock(g_texDirtyMutex);
        memset(g_dirtyTexBlocks, 0xFF, sizeof(g_dirtyTexBlocks));
        memset(g_dirtyPalBlocks, 0xFF, sizeof(g_dirtyPalBlocks));
        g_anyTexDirty = true;
    }
}
} // namespace melonDS::VitaGLWide
