/*
    Copyright 2016-2025 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.

    Modified 2026 for ssrecomp / FullDex / PS Vita single-screen port.
*/

#include "GPU3D_Soft.h"
#include "GPU3D_Wide.h"
#include "GPU3D_WideGpu_VitaGL.h"
#include "SsrThreads.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <thread>
#include <vector>
#include "NDS.h"
#include "GPU.h"
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include "vita_diag.h"
namespace VitaPlatform { bool HasCore3(); }
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

extern bool rc_3d_render_skip; // ssrecomp: GPU.cpp
extern bool rc_wide_replaces_ds3d; // PS Vita: GPU.cpp
extern bool rc_wide_render_skip;   // PS Vita: GPU.cpp
extern bool rc_top_hidden_skip_3d; // PS Vita: GPU.cpp
std::atomic<uint8_t> rc_3d_const_fill_mode{0}; // 0=variable, 1=all-zero, 2=all-sentinel 0x1F010101
#if defined(__ANDROID__) && defined(OGLRENDERER_ENABLED)
namespace melonDS { void SsrKeepThreadOffSmallCores(); } // ssrecomp: GPU3D_WideGpu_GL.cpp
#endif

namespace melonDS
{

void RenderThreadFunc();
static Polygon* ThreadPolygons[2048];
static int ThreadNumPolygons = 0;

namespace
{

struct SoftTexEntry
{
    u64 key = 0;
    u32 texparam = 0;
    u32 texpal = 0;
    u16 width = 0;
    u16 height = 0;
    u16 wMask = 0;
    u16 hMask = 0;
    u8 wShift = 0;
    bool allOpaque = false;
    bool valid = false;
    bool inHash = false;
    u64 lastUsedFrame = 0;
    u64 texMask[16] {};
    u64 palMask[4] {};
    std::vector<u32> pixels;
};

static inline u32 Color5To6Packed(u16 c, u8 alpha) noexcept
{
    u32 r = (c << 1) & 0x3E; if (r) r++;
    u32 g = (c >> 4) & 0x3E; if (g) g++;
    u32 b = (c >> 9) & 0x3E; if (b) b++;
    return r | (g << 8) | (b << 16) | ((u32)alpha << 24);
}

static inline void MarkDirtyRange(u64* mask, u32 maskWords, u32 byteLimitMask, u32 start, u32 len) noexcept
{
    u32 last = start + (len ? len - 1 : 0);
    u32 startChunk = start >> 9;
    u32 endChunk = last >> 9;
    u32 chunkMask = byteLimitMask >> 9;
    for (u32 c = startChunk; c <= endChunk; c++)
    {
        u32 bit = c & chunkMask;
        u32 w = bit >> 6;
        if (w < maskWords)
            mask[w] |= 1ULL << (bit & 63u);
    }
}

static void DecodeTexEntry(const GPU& gpu, u32 texparam, u32 texpal, SoftTexEntry& e)
{
    const u32 fmt = (texparam >> 26) & 0x7;
    const u8 wShift = (u8)(3 + ((texparam >> 20) & 0x7));
    const u8 hShift = (u8)(3 + ((texparam >> 23) & 0x7));
    const u16 width = (u16)(1u << wShift);
    const u16 height = (u16)(1u << hShift);
    const u32 total = (u32)width * (u32)height;

    e.texparam = texparam & 0x3FF0FFFFu;
    e.texpal = (fmt == 7) ? 0u : (texpal & 0x1FFFu);
    e.width = width;
    e.height = height;
    e.wMask = width - 1;
    e.hMask = height - 1;
    e.wShift = wShift;
    e.pixels.resize(total);
    memset(e.texMask, 0, sizeof(e.texMask));
    memset(e.palMask, 0, sizeof(e.palMask));

    u32 vramBase = (texparam & 0xFFFFu) << 3;
    u8 alpha0 = (texparam & (1u << 29)) ? 0 : 31;
    bool allOpaque = true;
    u32* dst = e.pixels.data();

    switch (fmt)
    {
    case 1: // A3I5
        {
            const u32 palBase = (texpal & 0x1FFFu) << 4;
            MarkDirtyRange(e.texMask, 16, 0x7FFFFu, vramBase, total);
            MarkDirtyRange(e.palMask, 4, 0x1FFFFu, palBase, 32 * 2);
            u32 pal[32];
            for (u32 i = 0; i < 32; i++)
            {
                u16 c = gpu.ReadVRAMFlat_TexPal<u16>(palBase + (i << 1));
                pal[i] = Color5To6Packed(c, 0);
            }
            for (u32 i = 0; i < total; i++)
            {
                u8 px = gpu.ReadVRAMFlat_Texture<u8>(vramBase + i);
                u8 a = ((px >> 3) & 0x1C) + (px >> 6);
                if (a != 31) allOpaque = false;
                dst[i] = pal[px & 0x1F] | ((u32)a << 24);
            }
        }
        break;

    case 2: // 4-color
        {
            const u32 palBase = (texpal & 0x1FFFu) << 3;
            MarkDirtyRange(e.texMask, 16, 0x7FFFFu, vramBase, total >> 2);
            MarkDirtyRange(e.palMask, 4, 0x1FFFFu, palBase, 4 * 2);
            u32 pal[4];
            for (u32 i = 0; i < 4; i++)
            {
                u16 c = gpu.ReadVRAMFlat_TexPal<u16>(palBase + (i << 1));
                u8 a = (i == 0) ? alpha0 : 31;
                if (a != 31) allOpaque = false;
                pal[i] = Color5To6Packed(c, a);
            }
            for (u32 i = 0; i < total; i += 4)
            {
                u8 byte = gpu.ReadVRAMFlat_Texture<u8>(vramBase + (i >> 2));
                dst[i + 0] = pal[byte & 0x3];
                dst[i + 1] = pal[(byte >> 2) & 0x3];
                dst[i + 2] = pal[(byte >> 4) & 0x3];
                dst[i + 3] = pal[(byte >> 6) & 0x3];
            }
        }
        break;

    case 3: // 16-color
        {
            const u32 palBase = (texpal & 0x1FFFu) << 4;
            MarkDirtyRange(e.texMask, 16, 0x7FFFFu, vramBase, total >> 1);
            MarkDirtyRange(e.palMask, 4, 0x1FFFFu, palBase, 16 * 2);
            u32 pal[16];
            for (u32 i = 0; i < 16; i++)
            {
                u16 c = gpu.ReadVRAMFlat_TexPal<u16>(palBase + (i << 1));
                u8 a = (i == 0) ? alpha0 : 31;
                if (a != 31) allOpaque = false;
                pal[i] = Color5To6Packed(c, a);
            }
            for (u32 i = 0; i < total; i += 2)
            {
                u8 byte = gpu.ReadVRAMFlat_Texture<u8>(vramBase + (i >> 1));
                dst[i + 0] = pal[byte & 0xF];
                dst[i + 1] = pal[byte >> 4];
            }
        }
        break;

    case 4: // 256-color
        {
            const u32 palBase = (texpal & 0x1FFFu) << 4;
            MarkDirtyRange(e.texMask, 16, 0x7FFFFu, vramBase, total);
            MarkDirtyRange(e.palMask, 4, 0x1FFFFu, palBase, 256 * 2);
            u32 pal[256];
            for (u32 i = 0; i < 256; i++)
            {
                u16 c = gpu.ReadVRAMFlat_TexPal<u16>(palBase + (i << 1));
                u8 a = (i == 0) ? alpha0 : 31;
                if (a != 31) allOpaque = false;
                pal[i] = Color5To6Packed(c, a);
            }
            for (u32 i = 0; i < total; i++)
            {
                u8 px = gpu.ReadVRAMFlat_Texture<u8>(vramBase + i);
                dst[i] = pal[px];
            }
        }
        break;

    case 5: // 4x4 compressed
        {
            const u32 palBase = (texpal & 0x1FFFu) << 4;
            const u32 blocksX = width >> 2;
            const u32 blocksY = height >> 2;
            for (u32 by = 0; by < blocksY; by++)
            {
                for (u32 bx = 0; bx < blocksX; bx++)
                {
                    u32 blkAddr = vramBase + (by * blocksX + bx) * 4;
                    blkAddr &= 0x7FFFFu;
                    u32 slot1addr = 0x20000u + ((blkAddr & 0x1FFFCu) >> 1);
                    if (blkAddr >= 0x40000u)
                        slot1addr += 0x10000u;

                    MarkDirtyRange(e.texMask, 16, 0x7FFFFu, blkAddr, 4);
                    MarkDirtyRange(e.texMask, 16, 0x7FFFFu, slot1addr, 2);

                    u16 palinfo = gpu.ReadVRAMFlat_Texture<u16>(slot1addr);
                    u32 paloffset = (palinfo & 0x3FFFu) << 2;
                    u32 mode = palinfo >> 14;
                    u32 paddr = palBase + paloffset;
                    MarkDirtyRange(e.palMask, 4, 0x1FFFFu, paddr, (mode == 0 || mode == 2) ? 8 : 4);

                    u16 c0 = gpu.ReadVRAMFlat_TexPal<u16>(paddr);
                    u16 c1 = gpu.ReadVRAMFlat_TexPal<u16>(paddr + 2);
                    u32 tbl[4];
                    tbl[0] = Color5To6Packed(c0, 31);
                    tbl[1] = Color5To6Packed(c1, 31);
                    if (mode == 1)
                    {
                        u32 r = ((c0 & 0x001Fu) + (c1 & 0x001Fu)) >> 1;
                        u32 g = (((c0 & 0x03E0u) + (c1 & 0x03E0u)) >> 1) & 0x03E0u;
                        u32 b = (((c0 & 0x7C00u) + (c1 & 0x7C00u)) >> 1) & 0x7C00u;
                        tbl[2] = Color5To6Packed((u16)(r | g | b), 31);
                        tbl[3] = 0;
                        allOpaque = false;
                    }
                    else if (mode == 3)
                    {
                        u32 r0 = c0 & 0x001Fu, g0 = c0 & 0x03E0u, b0 = c0 & 0x7C00u;
                        u32 r1 = c1 & 0x001Fu, g1 = c1 & 0x03E0u, b1 = c1 & 0x7C00u;
                        tbl[2] = Color5To6Packed((u16)(((r0*5+r1*3)>>3) | (((g0*5+g1*3)>>3)&0x03E0u) | (((b0*5+b1*3)>>3)&0x7C00u)), 31);
                        tbl[3] = Color5To6Packed((u16)(((r0*3+r1*5)>>3) | (((g0*3+g1*5)>>3)&0x03E0u) | (((b0*3+b1*5)>>3)&0x7C00u)), 31);
                    }
                    else if (mode == 2)
                    {
                        tbl[2] = Color5To6Packed(gpu.ReadVRAMFlat_TexPal<u16>(paddr + 4), 31);
                        tbl[3] = Color5To6Packed(gpu.ReadVRAMFlat_TexPal<u16>(paddr + 6), 31);
                    }
                    else // mode == 0
                    {
                        tbl[2] = Color5To6Packed(gpu.ReadVRAMFlat_TexPal<u16>(paddr + 4), 31);
                        tbl[3] = 0;
                        allOpaque = false;
                    }

                    for (u32 r = 0; r < 4; r++)
                    {
                        u32 rowAddr = (blkAddr + r) & 0x7FFFFu;
                        u8 rowBits = (rowAddr >= 0x20000u && rowAddr < 0x40000u)
                            ? 0
                            : gpu.ReadVRAMFlat_Texture<u8>(rowAddr);
                        u32 baseIdx = ((by * 4 + r) << wShift) + bx * 4;
                        dst[baseIdx + 0] = tbl[rowBits & 0x3u];
                        dst[baseIdx + 1] = tbl[(rowBits >> 2) & 0x3u];
                        dst[baseIdx + 2] = tbl[(rowBits >> 4) & 0x3u];
                        dst[baseIdx + 3] = tbl[(rowBits >> 6) & 0x3u];
                    }
                }
            }
        }
        break;

    case 6: // A5I3
        {
            const u32 palBase = (texpal & 0x1FFFu) << 4;
            MarkDirtyRange(e.texMask, 16, 0x7FFFFu, vramBase, total);
            MarkDirtyRange(e.palMask, 4, 0x1FFFFu, palBase, 8 * 2);
            u32 pal[8];
            for (u32 i = 0; i < 8; i++)
            {
                u16 c = gpu.ReadVRAMFlat_TexPal<u16>(palBase + (i << 1));
                pal[i] = Color5To6Packed(c, 0);
            }
            for (u32 i = 0; i < total; i++)
            {
                u8 px = gpu.ReadVRAMFlat_Texture<u8>(vramBase + i);
                u8 a = px >> 3;
                if (a != 31) allOpaque = false;
                dst[i] = pal[px & 0x7] | ((u32)a << 24);
            }
        }
        break;

    case 7: // Direct color
        {
            MarkDirtyRange(e.texMask, 16, 0x7FFFFu, vramBase, total << 1);
            for (u32 i = 0; i < total; i++)
            {
                u16 c = gpu.ReadVRAMFlat_Texture<u16>(vramBase + (i << 1));
                u8 a = (c & 0x8000u) ? 31 : 0;
                if (a != 31) allOpaque = false;
                dst[i] = Color5To6Packed(c, a);
            }
        }
        break;
    }

    e.allOpaque = allOpaque;
    e.valid = true;
}

struct SoftTexCache
{
    static constexpr int kMaxEntries = 256;
    static constexpr int kHashSize = 512;
    static constexpr size_t kMaxBytes = 12 * 1024 * 1024;

    std::array<SoftTexEntry, kMaxEntries> entries;
    int hashTable[kHashSize];
    u64 pendingTexDirty[16] {};
    u64 pendingPalDirty[4] {};
    bool hasPendingTex = false;
    bool hasPendingPal = false;
    u64 widePendingTex[16] {};
    u64 widePendingPal[4] {};
    bool wideHasTex = false;
    bool wideHasPal = false;
    u64 wideEpoch = 1;
    size_t totalBytes = 0;
    u64 frameCounter = 0;

    SoftTexCache() { Clear(); }

    void Clear()
    {
        for (auto& e : entries)
        {
            e.valid = false;
            e.inHash = false;
            e.key = 0;
            std::vector<u32>().swap(e.pixels);
        }
        std::fill(std::begin(hashTable), std::end(hashTable), -1);
        memset(pendingTexDirty, 0, sizeof(pendingTexDirty));
        memset(pendingPalDirty, 0, sizeof(pendingPalDirty));
        hasPendingTex = false;
        hasPendingPal = false;
        memset(widePendingTex, 0, sizeof(widePendingTex));
        memset(widePendingPal, 0, sizeof(widePendingPal));
        wideHasTex = false;
        wideHasPal = false;
        if (++wideEpoch == 0) wideEpoch = 1;
        totalBytes = 0;
    }

    void AccumulateDirty(const NonStupidBitField<512 * 1024 / VRAMDirtyGranularity>& texDirty,
                         bool texChanged,
                         const NonStupidBitField<128 * 1024 / VRAMDirtyGranularity>& palDirty,
                         bool palChanged)
    {
        if (texChanged)
        {
            hasPendingTex = true;
            wideHasTex = true;
            for (int w = 0; w < 16; w++)
            {
                const u64 d = texDirty.Data[w];
                pendingTexDirty[w] |= d;
                widePendingTex[w] |= d;
            }
        }
        if (palChanged)
        {
            hasPendingPal = true;
            wideHasPal = true;
            for (int w = 0; w < 4; w++)
            {
                const u64 d = palDirty.Data[w];
                pendingPalDirty[w] |= d;
                widePendingPal[w] |= d;
            }
        }
    }

    void FlushDirty()
    {
        if (!hasPendingTex && !hasPendingPal) return;
        for (int i = 0; i < kMaxEntries; i++)
        {
            SoftTexEntry& e = entries[i];
            if (!e.valid) continue;
            bool dirty = false;
            if (hasPendingTex)
            {
                for (int w = 0; w < 16; w++)
                {
                    if (e.texMask[w] & pendingTexDirty[w]) { dirty = true; break; }
                }
            }
            if (!dirty && hasPendingPal)
            {
                for (int w = 0; w < 4; w++)
                {
                    if (e.palMask[w] & pendingPalDirty[w]) { dirty = true; break; }
                }
            }
            if (dirty) e.valid = false;
        }
        if (hasPendingTex) { memset(pendingTexDirty, 0, sizeof(pendingTexDirty)); hasPendingTex = false; }
        if (hasPendingPal) { memset(pendingPalDirty, 0, sizeof(pendingPalDirty)); hasPendingPal = false; }
    }

    void RebuildHash()
    {
        std::fill(std::begin(hashTable), std::end(hashTable), -1);
        for (int i = 0; i < kMaxEntries; i++)
        {
            entries[i].inHash = false;
            if (!entries[i].valid) continue;
            u32 h = (u32)(entries[i].key ^ (entries[i].key >> 27)) & (kHashSize - 1);
            while (hashTable[h] >= 0) h = (h + 1) & (kHashSize - 1);
            hashTable[h] = i;
            entries[i].inHash = true;
        }
    }

    const SoftTexEntry* GetOrDecode(const GPU& gpu, u32 texparam, u32 texpal)
    {
        const u32 fmt = (texparam >> 26) & 0x7;
        if (!fmt) return nullptr;
        const u64 p = (fmt == 7) ? 0ULL : (u64)(texpal & 0x1FFFu);
        const u64 key = ((u64)(texparam & 0x3FF0FFFFu) << 16) | p;

        u32 h = (u32)(key ^ (key >> 27)) & (kHashSize - 1);
        while (hashTable[h] >= 0)
        {
            int idx = hashTable[h];
            SoftTexEntry& e = entries[idx];
            if (e.key == key)
            {
                if (!e.valid)
                {
                    size_t oldBytes = e.pixels.capacity() * sizeof(u32);
                    DecodeTexEntry(gpu, texparam, texpal, e);
                    totalBytes = totalBytes - oldBytes + e.pixels.capacity() * sizeof(u32);
                }
                e.lastUsedFrame = frameCounter;
                return &e;
            }
            h = (h + 1) & (kHashSize - 1);
        }

        int slot = -1;
        int hashedInvalidSlot = -1;
        int lruSlot = 0;
        u64 bestAge = ~0ULL;
        for (int i = 0; i < kMaxEntries; i++)
        {
            if (!entries[i].valid)
            {
                if (!entries[i].inHash) { slot = i; break; }
                if (hashedInvalidSlot < 0) hashedInvalidSlot = i;
            }
            else if (entries[i].lastUsedFrame < bestAge)
            {
                bestAge = entries[i].lastUsedFrame;
                lruSlot = i;
            }
        }
        if (slot < 0) slot = (hashedInvalidSlot >= 0) ? hashedInvalidSlot : lruSlot;
        bool evicted = entries[slot].inHash || entries[slot].valid || entries[slot].key == key;
        size_t oldBytes = entries[slot].pixels.capacity() * sizeof(u32);
        if (totalBytes > kMaxBytes)
        {
            for (int i = 0; i < kMaxEntries; i++)
            {
                if (i != slot && entries[i].valid && entries[i].lastUsedFrame + 4 < frameCounter)
                {
                    totalBytes -= entries[i].pixels.capacity() * sizeof(u32);
                    entries[i].valid = false;
                    std::vector<u32>().swap(entries[i].pixels);
                    evicted = true;
                }
            }
        }

        SoftTexEntry& dst = entries[slot];
        dst.key = key;
        DecodeTexEntry(gpu, texparam, texpal, dst);
        dst.lastUsedFrame = frameCounter;
        totalBytes = totalBytes - oldBytes + dst.pixels.capacity() * sizeof(u32);
        if (evicted)
            RebuildHash();
        else
        {
            hashTable[h] = slot;
            dst.inHash = true;
        }
        return &dst;
    }
};

thread_local u8* tls_workerStencil = nullptr;
thread_local bool* tls_workerPrevShadowMask = nullptr;
thread_local const void* tls_workerPolyBase = nullptr;

struct SoftWorkerScratch
{
    std::vector<u8> polyListBytes;
    std::array<u32, 2048> polyEpoch {};
    std::array<s16, 2048> polyNextY {};
    u8 stencilBuffer[256 * 2] {};
    bool prevIsShadowMask = false;
};

struct SoftRendererExt
{
    static constexpr int kMaxExtraWorkers = 2;
    static constexpr int kCoopWorkerIdx = kMaxExtraWorkers + 1;

    SoftTexCache texCache;
    std::array<const SoftTexEntry*, 2048> polyTex {};
    std::array<std::unique_ptr<SoftWorkerScratch>, kMaxExtraWorkers + 2> workerScratch {};

    Platform::Thread* extraThreads[kMaxExtraWorkers] {};
    Platform::Semaphore* semaWorkerStart[kMaxExtraWorkers] {};
    Platform::Semaphore* semaWorkerDone[kMaxExtraWorkers] {};
    std::atomic<bool> stopExtraWorkers {false};

    u32 frameEpoch = 0;
    SoftRenderer* owner = nullptr;
    const GPU* curGpu = nullptr;
    bool curThreaded = false;
    bool curJitClear = false;
    bool curEdgeMark = false;
    u32 curClearZ = 0;
    u32 curBorderPolyId = 0;
    u32 curClearColor = 0;
    u32 curClearPolyId = 0;
    int curStripCounts[24] {};

    std::atomic<int> nextStrip {0};
    std::atomic<u8> stripRendered[24] {};
    std::atomic<u8> finalClaimed[24] {};
    std::atomic<u32> finishedMask {0};
    std::atomic_flag publishLock = ATOMIC_FLAG_INIT;
    std::atomic<int> publishedStrips {0};
    std::atomic<int> coopStage {0}; // 0=idle/done, 1=preparing setup, 2=active strip stealing
    std::atomic<int> coopActive {0};
    std::atomic<int> coopHelpers {0};
    bool colorBufZero = false;
    bool colorBufSentinel = false;
    void (*runWorkerFn)(SoftRenderer*, SoftRendererExt&, int) = nullptr;

    ~SoftRendererExt()
    {
        StopExtraWorkers();
    }

    void StopExtraWorkers()
    {
        stopExtraWorkers.store(true, std::memory_order_release);
        for (int i = 0; i < kMaxExtraWorkers; i++)
        {
            if (extraThreads[i])
                Platform::Semaphore_Post(semaWorkerStart[i]);
        }
        for (int i = 0; i < kMaxExtraWorkers; i++)
        {
            if (extraThreads[i])
            {
                Platform::Thread_Wait(extraThreads[i]);
                Platform::Thread_Free(extraThreads[i]);
                extraThreads[i] = nullptr;
            }
            if (semaWorkerStart[i])
            {
                Platform::Semaphore_Free(semaWorkerStart[i]);
                semaWorkerStart[i] = nullptr;
            }
            if (semaWorkerDone[i])
            {
                Platform::Semaphore_Free(semaWorkerDone[i]);
                semaWorkerDone[i] = nullptr;
            }
        }
    }
};

struct SoftExtRegistry
{
    static constexpr int kMaxRenderers = 8;
    struct Slot { const SoftRenderer* key = nullptr; std::unique_ptr<SoftRendererExt> val; };
    Slot slots[kMaxRenderers];
    std::mutex mtx;
};

static SoftExtRegistry g_softExtReg;

static inline SoftRendererExt& GetSoftExt(const SoftRenderer* self)
{
    if (__builtin_expect(g_softExtReg.slots[0].key == self, 1))
        return *g_softExtReg.slots[0].val;
    for (int i = 1; i < SoftExtRegistry::kMaxRenderers; i++)
    {
        if (g_softExtReg.slots[i].key == self)
            return *g_softExtReg.slots[i].val;
    }
    std::lock_guard<std::mutex> lk(g_softExtReg.mtx);
    for (int i = 0; i < SoftExtRegistry::kMaxRenderers; i++)
    {
        if (g_softExtReg.slots[i].key == self)
            return *g_softExtReg.slots[i].val;
    }
    for (int i = 0; i < SoftExtRegistry::kMaxRenderers; i++)
    {
        if (g_softExtReg.slots[i].key == nullptr)
        {
            g_softExtReg.slots[i].val = std::make_unique<SoftRendererExt>();
            g_softExtReg.slots[i].key = self;
            return *g_softExtReg.slots[i].val;
        }
    }
    abort();
}

static void DestroySoftExt(const SoftRenderer* self)
{
    std::lock_guard<std::mutex> lk(g_softExtReg.mtx);
    for (int i = 0; i < SoftExtRegistry::kMaxRenderers; i++)
    {
        if (g_softExtReg.slots[i].key == self)
        {
            g_softExtReg.slots[i].key = nullptr;
            g_softExtReg.slots[i].val.reset();
            return;
        }
    }
}

class FastInterpX
{
public:
    s32 x0, x1, xdiff, x;
    u32 yfactor;
    s32 w0n, w0d, w1d;
    bool wbuffer, linear, sameW;
    u32 xrecip_z;

    void Setup(s32 x0_, s32 x1_, s32 w0, s32 w1, bool wb) noexcept
    {
        x0 = x0_;
        x1 = x1_;
        xdiff = x1_ - x0_;
        wbuffer = wb;
        if ((u32)xdiff < SoftRecipDetail::kRecip22.size())
            xrecip_z = SoftRecipDetail::kRecip22[xdiff];
        else
            xrecip_z = (1 << 22) / xdiff;

        sameW = (w0 == w1);
        linear = sameW && !(w0 & 0x7F) && !(w1 & 0x7F);
        w0n = w0;
        w0d = w0;
        w1d = w1;
        yfactor = 0;
        x = 0;
    }

    inline void SetX(s32 xv) noexcept
    {
        s32 xx = xv - x0;
        this->x = xx;
        if (xdiff == 0 || (linear && !wbuffer)) return;
        if (sameW)
        {
            if (w0n == 0) { yfactor = 0; return; }
            if ((u32)xx <= (u32)xdiff && (u32)xdiff <= 256u && (u32)w0n <= 0xFFFFu)
            {
                yfactor = (xx == xdiff) ? 256u : SoftRecipDetail::FastUDivSmall((u32)xx << 8, xdiff);
                return;
            }
        }
        u32 num = (u32)(xx * w0n) << 8;
        u32 den = (u32)(xx * w0d + (xdiff - xx) * w1d);
        if (den == 0) yfactor = 0;
        else
        {
#if defined(__vita__) && defined(__VFP_FP__)
            double q;
            __asm__("vdiv.f64 %P0, %P1, %P2" : "=w"(q) : "w"((double)num), "w"((double)den));
            yfactor = (u32)q;
#else
            yfactor = num / den;
#endif
        }
    }

    inline bool CanBatchNeon() const noexcept
    {
        return !sameW && xdiff > 0 &&
               ((u32)xdiff <= 255u || ((u32)xdiff == 256u && std::max((u32)w0d, (u32)w1d) <= 65280u)) &&
               w0d > 0 && w1d > 0 && (u32)w0d <= 0xFFFFu && (u32)w1d <= 0xFFFFu;
    }

    inline void FillFactorBatch(s32 xStart, s32 xEnd, u16* out) const noexcept
    {
        s32 xx = xStart - x0;
        s32 count = xEnd - xStart;
        u32 stepNum = (u32)w0n << 8;
        s32 stepDen = w0d - w1d;
        u32 num = (u32)xx * stepNum;
        u32 den = (u32)(xx * w0d + (xdiff - xx) * w1d);

        int idx = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const uint32x4_t vOffsets = {0u, 1u, 2u, 3u};
        uint32x4_t vNum = vmlaq_n_u32(vdupq_n_u32(num), vOffsets, stepNum);
        uint32x4_t vDen = vaddq_u32(vdupq_n_u32(den), vreinterpretq_u32_s32(vmulq_n_s32(vreinterpretq_s32_u32(vOffsets), stepDen)));
        const uint32x4_t vNumStep4 = vdupq_n_u32(stepNum * 4u);
        const int32x4_t vDenStep4 = vdupq_n_s32(stepDen * 4);
        for (; idx + 4 <= count; idx += 4)
        {
            float32x4_t fNum = vcvtq_f32_u32(vNum);
            float32x4_t fDen = vcvtq_f32_u32(vDen);
            float32x4_t inv = vrecpeq_f32(fDen);
            inv = vmulq_f32(inv, vrecpsq_f32(fDen, inv));
            inv = vmulq_f32(inv, vrecpsq_f32(fDen, inv));
            uint32x4_t q = vcvtq_u32_f32(vmulq_f32(fNum, inv));
            uint32x4_t prod = vmulq_u32(q, vDen);
            q = vaddq_u32(q, vcgtq_u32(prod, vNum));
            uint32x4_t rem = vsubq_u32(vNum, vmulq_u32(q, vDen));
            q = vsubq_u32(q, vcgeq_u32(rem, vDen));
            uint16x4_t q16 = vmovn_u32(q);
            vst1_u16(&out[idx], q16);
            vNum = vaddq_u32(vNum, vNumStep4);
            vDen = vreinterpretq_u32_s32(vaddq_s32(vreinterpretq_s32_u32(vDen), vDenStep4));
        }
        num += (u32)idx * stepNum;
        den = (u32)((s32)den + idx * stepDen);
#endif
        for (; idx < count; idx++)
        {
#if defined(__vita__) && defined(__VFP_FP__)
            double q;
            __asm__("vdiv.f64 %P0, %P1, %P2" : "=w"(q) : "w"((double)num), "w"((double)den));
            out[idx] = (u16)(u32)q;
#else
            out[idx] = (u16)(num / den);
#endif
            num += stepNum;
            den = (u32)((s32)den + stepDen);
        }
    }

    inline s32 Interpolate(s32 y0, s32 y1) const noexcept
    {
        if (xdiff == 0 || y0 == y1) return y0;
        if (!linear)
        {
            if (y0 < y1)
                return y0 + (((y1 - y0) * (s32)yfactor) >> 8);
            else
                return y1 + (((y0 - y1) * (s32)(256u - yfactor)) >> 8);
        }
        const u32 diff = (u32)(y0 < y1 ? (y1 - y0) : (y0 - y1));
        const s32 base = y0 < y1 ? y0 : y1;
        const u32 step = (u32)(y0 < y1 ? x : (xdiff - x));
        if (step == 0) return base;
        if (step == (u32)xdiff) return base + (s32)diff;
        if (xdiff == 1) return base + (s32)((s64)diff * step);
        if (__builtin_expect((u32)xdiff <= 256u && step < (u32)xdiff && (diff >> 24) == 0u, 1))
            return base + (s32)SoftRecipDetail::FastUDivSmall(diff * step, xdiff);
        return base + (s32)((s64)diff * step / xdiff);
    }

    inline s32 InterpolateZ(s32 z0, s32 z1) const noexcept
    {
        if (xdiff == 0 || z0 == z1) return z0;
        if (wbuffer)
        {
            if (z0 < z1)
                return z0 + (((s64)(z1 - z0) * yfactor) >> 8);
            else
                return z1 + (((s64)(z0 - z1) * (256 - (s32)yfactor)) >> 8);
        }
        s32 base, disp, factor;
        if (z0 < z1) { base = z0; disp = z1 - z0; factor = x; }
        else         { base = z1; disp = z0 - z1; factor = xdiff - x; }
        disp >>= 9;
        return base + (((s64)disp * factor * xrecip_z) >> 13);
    }
};

static inline u32 SampleTexHoisted(const u32* pixels, s32 wMask, s32 hMask, s32 width, s32 height,
                                   u8 wShift, u32 wrapS, u32 wrapT, s16 s16v, s16 t16v) noexcept
{
    s32 s = s16v >> 4;
    s32 t = t16v >> 4;

    if (wrapS == 1u)
        s &= wMask;
    else if (wrapS == 2u)
        s = (s & width) ? (wMask - (s & wMask)) : (s & wMask);
    else
    {
        if (s < 0) s = 0;
        else if (s > wMask) s = wMask;
    }

    if (wrapT == 1u)
        t &= hMask;
    else if (wrapT == 2u)
        t = (t & height) ? (hMask - (t & hMask)) : (t & hMask);
    else
    {
        if (t < 0) t = 0;
        else if (t > hMask) t = hMask;
    }

    return pixels[((u32)t << wShift) + (u32)s];
}

static inline u32 SampleTexEntry(const SoftTexEntry* tex, u32 texparam, s16 s16v, s16 t16v) noexcept
{
    s32 s = s16v >> 4;
    s32 t = t16v >> 4;
    const s32 wMask = tex->wMask;
    const s32 hMask = tex->hMask;

    if (texparam & (1u << 16))
    {
        if ((texparam & (1u << 18)) && (s & tex->width))
            s = wMask - (s & wMask);
        else
            s &= wMask;
    }
    else
    {
        if (s < 0) s = 0;
        else if (s > wMask) s = wMask;
    }

    if (texparam & (1u << 17))
    {
        if ((texparam & (1u << 19)) && (t & tex->height))
            t = hMask - (t & hMask);
        else
            t &= hMask;
    }
    else
    {
        if (t < 0) t = 0;
        else if (t > hMask) t = hMask;
    }

    return tex->pixels[((u32)t << tex->wShift) + (u32)s];
}

static inline u32 RenderPixelFast(const GPU& gpu, const Polygon* polygon, const SoftTexEntry* tex,
                                  u8 vr, u8 vg, u8 vb, s16 s, s16 t) noexcept
{
    u8 r, g, b, a;
    u32 blendmode = (polygon->Attr >> 4) & 0x3;
    u32 polyalpha = (polygon->Attr >> 16) & 0x1F;
    bool wireframe = (polyalpha == 0);

    if (blendmode == 2) [[unlikely]]
    {
        if (gpu.GPU3D.RenderDispCnt & (1 << 1))
        {
            vg = vr;
            vb = vr;
        }
        else
        {
            u16 tooncolor = gpu.GPU3D.RenderToonTable[vr >> 1];
            vr = (tooncolor << 1) & 0x3E; if (vr) vr++;
            vg = (tooncolor >> 4) & 0x3E; if (vg) vg++;
            vb = (tooncolor >> 9) & 0x3E; if (vb) vb++;
        }
    }

    if (tex)
    {
        u32 texel = SampleTexEntry(tex, polygon->TexParam, s, t);
        u8 tr = texel & 0x3Fu;
        u8 tg = (texel >> 8) & 0x3Fu;
        u8 tb = (texel >> 16) & 0x3Fu;
        u8 talpha = texel >> 24;

        if (blendmode & 0x1)
        {
            if (talpha == 0)      { r = vr; g = vg; b = vb; }
            else if (talpha == 31){ r = tr; g = tg; b = tb; }
            else
            {
                r = ((tr * talpha) + (vr * (31 - talpha))) >> 5;
                g = ((tg * talpha) + (vg * (31 - talpha))) >> 5;
                b = ((tb * talpha) + (vb * (31 - talpha))) >> 5;
            }
            a = polyalpha;
        }
        else
        {
            r = ((tr + 1) * (vr + 1) - 1) >> 6;
            g = ((tg + 1) * (vg + 1) - 1) >> 6;
            b = ((tb + 1) * (vb + 1) - 1) >> 6;
            a = ((talpha + 1) * (polyalpha + 1) - 1) >> 5;
        }
    }
    else
    {
        r = vr;
        g = vg;
        b = vb;
        a = polyalpha;
    }

    if ((blendmode == 2) && (gpu.GPU3D.RenderDispCnt & (1 << 1))) [[unlikely]]
    {
        u16 tooncolor = gpu.GPU3D.RenderToonTable[vr >> 1];
        vr = (tooncolor << 1) & 0x3E; if (vr) vr++;
        vg = (tooncolor >> 4) & 0x3E; if (vg) vg++;
        vb = (tooncolor >> 9) & 0x3E; if (vb) vb++;
        r += vr; g += vg; b += vb;
        if (r > 63) r = 63;
        if (g > 63) g = 63;
        if (b > 63) b = 63;
    }

    if (wireframe) a = 31;
    return r | (g << 8) | (b << 16) | (a << 24);
}

} // namespace


void SoftRenderer::StopRenderThread()
{
    if (RenderThreadRunning.load(std::memory_order_relaxed))
    {
        // Tell the render thread to stop drawing new frames, and finish up the current one.
        RenderThreadRunning = false;

        Platform::Semaphore_Post(Sema_RenderStart);

        Platform::Thread_Wait(RenderThread);
        Platform::Thread_Free(RenderThread);
        RenderThread = nullptr;
    }
    GetSoftExt(this).StopExtraWorkers();
}

void SoftRenderer::SetupRenderThread(GPU& gpu)
{
    ThreadNumPolygons = 0;
    if (Threaded)
    {
        if (!RenderThreadRunning.load(std::memory_order_relaxed))
        { // If the render thread isn't already running...
            RenderThreadRunning = true; // "Time for work, render thread!"
            RenderThread = Platform::Thread_Create([this, &gpu]() {
                RenderThreadFunc(gpu);
            });
        }
#ifdef __vita__
        // Pass 29: Pre-spawn Core 3 SoftRenderer strip worker (3D w1) and pre-allocate worker
        // scratch buffers at boot so the first non-skipped 3D transition frame (Intro->Title #34)
        // never incurs a 96-128 ms lazy pthread_create + allocation spike.
        if (VitaPlatform::HasCore3())
        {
            SoftRendererExt& ext = GetSoftExt(this);
            auto preAlloc = [&](int idx) {
                if (!ext.workerScratch[idx])
                {
                    ext.workerScratch[idx] = std::make_unique<SoftWorkerScratch>();
                    ext.workerScratch[idx]->polyListBytes.resize(2048 * sizeof(RendererPolygon));
                }
            };
            preAlloc(0);
            preAlloc(1);
            preAlloc(SoftRendererExt::kCoopWorkerIdx);
            if (!ext.extraThreads[0])
            {
                ext.semaWorkerStart[0] = Platform::Semaphore_Create();
                ext.semaWorkerDone[0] = Platform::Semaphore_Create();
                ext.stopExtraWorkers.store(false, std::memory_order_relaxed);
                ext.extraThreads[0] = Platform::Thread_Create([&ext]() {
                    SsrHelperThreadStart(4);
                    for (;;)
                    {
                        Platform::Semaphore_Wait(ext.semaWorkerStart[0]);
                        if (ext.stopExtraWorkers.load(std::memory_order_acquire))
                            return;
                        SsrNoteCore(true);
                        if (ext.runWorkerFn)
                            ext.runWorkerFn(ext.owner, ext, 1);
                        Platform::Semaphore_Post(ext.semaWorkerDone[0]);
                    }
                });
            }
        }
#endif

        // "Be on standby, but don't start rendering until I tell you to!"
        Platform::Semaphore_Reset(Sema_RenderStart);

        // "Oh, sorry, were you already in the middle of a frame from the last iteration?"
        if (RenderThreadRendering)
            // "Tell me when you're done, I'll wait here."
            Platform::Semaphore_Wait(Sema_RenderDone);

        // "All good? Okay, let me give you your training."
        // "(Maybe you're still the same thread, but I have to tell you this stuff anyway.)"

        // "This is the signal you'll send when you're done with a frame."
        // "I'll listen for it when I need to show something to the frontend."
        Platform::Semaphore_Reset(Sema_RenderDone);

        // "This is the signal I'll send when I want you to start rendering."
        // "Don't do anything until you get the message."
        Platform::Semaphore_Reset(Sema_RenderStart);

        // "This is the signal you'll send every time you finish drawing a line."
        // "I might need some of your scanlines before you finish the whole buffer,"
        // "so let me know as soon as you're done with each one."
        Platform::Semaphore_Reset(Sema_ScanlineCount);
        ScanlineDone.store(0, std::memory_order_relaxed);
        WaitingForLine.store(-1, std::memory_order_relaxed);
    }
    else
    {
        StopRenderThread();
    }
}

void SoftRenderer::EnableRenderThread()
{
    if (Threaded && Sema_RenderStart)
    {
        Platform::Semaphore_Post(Sema_RenderStart);
    }
}

SoftRenderer::SoftRenderer() noexcept
    : Renderer3D(false)
{
    (void)GetSoftExt(this);
    Sema_RenderStart = Platform::Semaphore_Create();
    Sema_RenderDone = Platform::Semaphore_Create();
    Sema_ScanlineCount = Platform::Semaphore_Create();

    RenderThreadRunning = false;
    RenderThreadRendering = false;
    RenderThread = nullptr;
}

SoftRenderer::~SoftRenderer()
{
    StopRenderThread();
    DestroySoftExt(this);

    Platform::Semaphore_Free(Sema_RenderStart);
    Platform::Semaphore_Free(Sema_RenderDone);
    Platform::Semaphore_Free(Sema_ScanlineCount);
}

void SoftRenderer::Reset(GPU& gpu)
{
    memset(ColorBuffer, 0, BufferSize * 2 * 4);
    memset(DepthBuffer, 0, BufferSize * 2 * 4);
    memset(AttrBuffer, 0, BufferSize * 2 * 4);
    rc_3d_const_fill_mode.store(0, std::memory_order_release);
    rc_ds3d_in_colorbuf = false;
    SoftRendererExt& ext = GetSoftExt(this);
    ext.colorBufZero = false;
    ext.colorBufSentinel = false;
    ext.texCache.Clear();

    if (tls_workerPrevShadowMask)
        *tls_workerPrevShadowMask = false;
    else
        PrevIsShadowMask = false;

    SetupRenderThread(gpu);
    EnableRenderThread();
}

void SoftRenderer::SetThreaded(bool threaded, GPU& gpu) noexcept
{
    if (Threaded != threaded)
    {
        Threaded = threaded;
        SetupRenderThread(gpu);
        EnableRenderThread();
    }
}

void SoftRenderer::TextureLookup(const GPU& gpu, u32 texparam, u32 texpal, s16 s, s16 t, u16* color, u8* alpha) const
{
    u32 vramaddr = (texparam & 0xFFFF) << 3;

    s32 width = 8 << ((texparam >> 20) & 0x7);
    s32 height = 8 << ((texparam >> 23) & 0x7);

    s >>= 4;
    t >>= 4;

    // texture wrapping
    // TODO: optimize this somehow
    // testing shows that it's hardly worth optimizing, actually

    if (texparam & (1<<16))
    {
        if (texparam & (1<<18))
        {
            if (s & width) s = (width-1) - (s & (width-1));
            else           s = (s & (width-1));
        }
        else
            s &= width-1;
    }
    else
    {
        if (s < 0) s = 0;
        else if (s >= width) s = width-1;
    }

    if (texparam & (1<<17))
    {
        if (texparam & (1<<19))
        {
            if (t & height) t = (height-1) - (t & (height-1));
            else            t = (t & (height-1));
        }
        else
            t &= height-1;
    }
    else
    {
        if (t < 0) t = 0;
        else if (t >= height) t = height-1;
    }

    u8 alpha0;
    if (texparam & (1<<29)) alpha0 = 0;
    else                    alpha0 = 31;

    switch ((texparam >> 26) & 0x7)
    {
    case 1: // A3I5
        {
            vramaddr += ((t * width) + s);
            u8 pixel = gpu.ReadVRAMFlat_Texture<u8>(vramaddr);

            texpal <<= 4;
            *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + ((pixel&0x1F)<<1));
            *alpha = ((pixel >> 3) & 0x1C) + (pixel >> 6);
        }
        break;

    case 2: // 4-color
        {
            vramaddr += (((t * width) + s) >> 2);
            u8 pixel = gpu.ReadVRAMFlat_Texture<u8>(vramaddr);
            pixel >>= ((s & 0x3) << 1);
            pixel &= 0x3;

            texpal <<= 3;
            *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + (pixel<<1));
            *alpha = (pixel==0) ? alpha0 : 31;
        }
        break;

    case 3: // 16-color
        {
            vramaddr += (((t * width) + s) >> 1);
            u8 pixel = gpu.ReadVRAMFlat_Texture<u8>(vramaddr);
            if (s & 0x1) pixel >>= 4;
            else         pixel &= 0xF;

            texpal <<= 4;
            *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + (pixel<<1));
            *alpha = (pixel==0) ? alpha0 : 31;
        }
        break;

    case 4: // 256-color
        {
            vramaddr += ((t * width) + s);
            u8 pixel = gpu.ReadVRAMFlat_Texture<u8>(vramaddr);

            texpal <<= 4;
            *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + (pixel<<1));
            *alpha = (pixel==0) ? alpha0 : 31;
        }
        break;

    case 5: // compressed
        {
            vramaddr += ((t & 0x3FC) * (width>>2)) + (s & 0x3FC);
            vramaddr += (t & 0x3);
            vramaddr &= 0x7FFFF; // address used for all calcs wraps around after slot 3

            u32 slot1addr = 0x20000 + ((vramaddr & 0x1FFFC) >> 1);
            if (vramaddr >= 0x40000)
                slot1addr += 0x10000;

            u8 val;
            if (vramaddr >= 0x20000 && vramaddr < 0x40000) // reading slot 1 for texels should always read 0
                val = 0;
            else
            {
                val = gpu.ReadVRAMFlat_Texture<u8>(vramaddr);
                val >>= (2 * (s & 0x3));
            }

            u16 palinfo = gpu.ReadVRAMFlat_Texture<u16>(slot1addr);
            u32 paloffset = (palinfo & 0x3FFF) << 2;
            texpal <<= 4;

            switch (val & 0x3)
            {
            case 0:
                *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset);
                *alpha = 31;
                break;

            case 1:
                *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset + 2);
                *alpha = 31;
                break;

            case 2:
                if ((palinfo >> 14) == 1)
                {
                    u16 color0 = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset);
                    u16 color1 = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset + 2);

                    u32 r0 = color0 & 0x001F;
                    u32 g0 = color0 & 0x03E0;
                    u32 b0 = color0 & 0x7C00;
                    u32 r1 = color1 & 0x001F;
                    u32 g1 = color1 & 0x03E0;
                    u32 b1 = color1 & 0x7C00;

                    u32 r = (r0 + r1) >> 1;
                    u32 g = ((g0 + g1) >> 1) & 0x03E0;
                    u32 b = ((b0 + b1) >> 1) & 0x7C00;

                    *color = r | g | b;
                }
                else if ((palinfo >> 14) == 3)
                {
                    u16 color0 = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset);
                    u16 color1 = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset + 2);

                    u32 r0 = color0 & 0x001F;
                    u32 g0 = color0 & 0x03E0;
                    u32 b0 = color0 & 0x7C00;
                    u32 r1 = color1 & 0x001F;
                    u32 g1 = color1 & 0x03E0;
                    u32 b1 = color1 & 0x7C00;

                    u32 r = (r0*5 + r1*3) >> 3;
                    u32 g = ((g0*5 + g1*3) >> 3) & 0x03E0;
                    u32 b = ((b0*5 + b1*3) >> 3) & 0x7C00;

                    *color = r | g | b;
                }
                else
                    *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset + 4);
                *alpha = 31;
                break;

            case 3:
                if ((palinfo >> 14) == 2)
                {
                    *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset + 6);
                    *alpha = 31;
                }
                else if ((palinfo >> 14) == 3)
                {
                    u16 color0 = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset);
                    u16 color1 = gpu.ReadVRAMFlat_TexPal<u16>(texpal + paloffset + 2);

                    u32 r0 = color0 & 0x001F;
                    u32 g0 = color0 & 0x03E0;
                    u32 b0 = color0 & 0x7C00;
                    u32 r1 = color1 & 0x001F;
                    u32 g1 = color1 & 0x03E0;
                    u32 b1 = color1 & 0x7C00;

                    u32 r = (r0*3 + r1*5) >> 3;
                    u32 g = ((g0*3 + g1*5) >> 3) & 0x03E0;
                    u32 b = ((b0*3 + b1*5) >> 3) & 0x7C00;

                    *color = r | g | b;
                    *alpha = 31;
                }
                else
                {
                    *color = 0;
                    *alpha = 0;
                }
                break;
            }
        }
        break;

    case 6: // A5I3
        {
            vramaddr += ((t * width) + s);
            u8 pixel = gpu.ReadVRAMFlat_Texture<u8>(vramaddr);

            texpal <<= 4;
            *color = gpu.ReadVRAMFlat_TexPal<u16>(texpal + ((pixel&0x7)<<1));
            *alpha = (pixel >> 3);
        }
        break;

    case 7: // direct color
        {
            vramaddr += (((t * width) + s) << 1);
            *color = gpu.ReadVRAMFlat_Texture<u16>(vramaddr);
            *alpha = (*color & 0x8000) ? 31 : 0;
        }
        break;
    }
}

// depth test is 'less or equal' instead of 'less than' under the following conditions:
// * when drawing a front-facing pixel over an opaque back-facing pixel
// * when drawing wireframe edges, under certain conditions (TODO)
//
// range is different based on depth-buffering mode
// Z-buffering: +-0x200
// W-buffering: +-0xFF

bool DepthTest_Equal_Z(s32 dstz, s32 z, u32 dstattr)
{
    s32 diff = dstz - z;
    if ((u32)(diff + 0x200) <= 0x400)
        return true;

    return false;
}

bool DepthTest_Equal_W(s32 dstz, s32 z, u32 dstattr)
{
    s32 diff = dstz - z;
    if ((u32)(diff + 0xFF) <= 0x1FE)
        return true;

    return false;
}

bool DepthTest_LessThan(s32 dstz, s32 z, u32 dstattr)
{
    if (z < dstz)
        return true;

    return false;
}

bool DepthTest_LessThan_FrontFacing(s32 dstz, s32 z, u32 dstattr)
{
    if ((dstattr & 0x00400010) == 0x00000010) // opaque, back facing
    {
        if (z <= dstz)
            return true;
    }
    else
    {
        if (z < dstz)
            return true;
    }

    return false;
}

u32 SoftRenderer::AlphaBlend(const GPU3D& gpu3d, u32 srccolor, u32 dstcolor, u32 alpha) const noexcept
{
    u32 dstalpha = dstcolor >> 24;

    if (dstalpha == 0)
        return srccolor;

    u32 srcR = srccolor & 0x3F;
    u32 srcG = (srccolor >> 8) & 0x3F;
    u32 srcB = (srccolor >> 16) & 0x3F;

    if (gpu3d.RenderDispCnt & (1<<3))
    {
        u32 dstR = dstcolor & 0x3F;
        u32 dstG = (dstcolor >> 8) & 0x3F;
        u32 dstB = (dstcolor >> 16) & 0x3F;

        alpha++;
        srcR = ((srcR * alpha) + (dstR * (32-alpha))) >> 5;
        srcG = ((srcG * alpha) + (dstG * (32-alpha))) >> 5;
        srcB = ((srcB * alpha) + (dstB * (32-alpha))) >> 5;
        alpha--;
    }

    if (alpha > dstalpha)
        dstalpha = alpha;

    return srcR | (srcG << 8) | (srcB << 16) | (dstalpha << 24);
}

u32 SoftRenderer::RenderPixel(const GPU& gpu, const Polygon* polygon, u8 vr, u8 vg, u8 vb, s16 s, s16 t) const
{
    u8 r, g, b, a;

    u32 blendmode = (polygon->Attr >> 4) & 0x3;
    u32 polyalpha = (polygon->Attr >> 16) & 0x1F;
    bool wireframe = (polyalpha == 0);

    if (blendmode == 2)
    {
        if (gpu.GPU3D.RenderDispCnt & (1<<1))
        {
            // highlight mode: color is calculated normally
            // except all vertex color components are set
            // to the red component
            // the toon color is added to the final color

            vg = vr;
            vb = vr;
        }
        else
        {
            // toon mode: vertex color is replaced by toon color

            u16 tooncolor = gpu.GPU3D.RenderToonTable[vr >> 1];

            vr = (tooncolor << 1) & 0x3E; if (vr) vr++;
            vg = (tooncolor >> 4) & 0x3E; if (vg) vg++;
            vb = (tooncolor >> 9) & 0x3E; if (vb) vb++;
        }
    }

    if ((gpu.GPU3D.RenderDispCnt & (1<<0)) && (((polygon->TexParam >> 26) & 0x7) != 0))
    {
        u8 tr, tg, tb;

        u16 tcolor; u8 talpha;
        TextureLookup(gpu, polygon->TexParam, polygon->TexPalette, s, t, &tcolor, &talpha);

        tr = (tcolor << 1) & 0x3E; if (tr) tr++;
        tg = (tcolor >> 4) & 0x3E; if (tg) tg++;
        tb = (tcolor >> 9) & 0x3E; if (tb) tb++;

        if (blendmode & 0x1)
        {
            // decal

            if (talpha == 0)
            {
                r = vr;
                g = vg;
                b = vb;
            }
            else if (talpha == 31)
            {
                r = tr;
                g = tg;
                b = tb;
            }
            else
            {
                r = ((tr * talpha) + (vr * (31-talpha))) >> 5;
                g = ((tg * talpha) + (vg * (31-talpha))) >> 5;
                b = ((tb * talpha) + (vb * (31-talpha))) >> 5;
            }
            a = polyalpha;
        }
        else
        {
            // modulate

            r = ((tr+1) * (vr+1) - 1) >> 6;
            g = ((tg+1) * (vg+1) - 1) >> 6;
            b = ((tb+1) * (vb+1) - 1) >> 6;
            a = ((talpha+1) * (polyalpha+1) - 1) >> 5;
        }
    }
    else
    {
        r = vr;
        g = vg;
        b = vb;
        a = polyalpha;
    }

    if ((blendmode == 2) && (gpu.GPU3D.RenderDispCnt & (1<<1)))
    {
        u16 tooncolor = gpu.GPU3D.RenderToonTable[vr >> 1];

        vr = (tooncolor << 1) & 0x3E; if (vr) vr++;
        vg = (tooncolor >> 4) & 0x3E; if (vg) vg++;
        vb = (tooncolor >> 9) & 0x3E; if (vb) vb++;

        r += vr;
        g += vg;
        b += vb;

        if (r > 63) r = 63;
        if (g > 63) g = 63;
        if (b > 63) b = 63;
    }

    // checkme: can wireframe polygons use texture alpha?
    if (wireframe) a = 31;

    return r | (g << 8) | (b << 16) | (a << 24);
}

void SoftRenderer::PlotTranslucentPixel(const GPU3D& gpu3d, u32 pixeladdr, u32 color, u32 z, u32 polyattr, u32 shadow)
{
    u32 dstattr = AttrBuffer[pixeladdr];
    u32 attr = (polyattr & 0xE0F0) | ((polyattr >> 8) & 0xFF0000) | (1<<22) | (dstattr & 0xFF001F0F);

    if (shadow)
    {
        // for shadows, opaque pixels are also checked
        if (dstattr & (1<<22))
        {
            if ((dstattr & 0x007F0000) == (attr & 0x007F0000))
                return;
        }
        else
        {
            if ((dstattr & 0x3F000000) == (polyattr & 0x3F000000))
                return;
        }
    }
    else
    {
        // skip if translucent polygon IDs are equal
        if ((dstattr & 0x007F0000) == (attr & 0x007F0000))
            return;
    }

    // fog flag
    if (!(dstattr & (1<<15)))
        attr &= ~(1<<15);

    color = AlphaBlend(gpu3d, color, ColorBuffer[pixeladdr], color>>24);

    if (z != -1)
        DepthBuffer[pixeladdr] = z;

    ColorBuffer[pixeladdr] = color;
    AttrBuffer[pixeladdr] = attr;
}

void SoftRenderer::SetupPolygonLeftEdge(SoftRenderer::RendererPolygon* rp, s32 y) const
{
    Polygon* polygon = rp->PolyData;

    while (y >= polygon->Vertices[rp->NextVL]->FinalPosition[1] && rp->CurVL != polygon->VBottom)
    {
        rp->CurVL = rp->NextVL;

        if (polygon->FacingView)
        {
            rp->NextVL = rp->CurVL + 1;
            if (rp->NextVL >= polygon->NumVertices)
                rp->NextVL = 0;
        }
        else
        {
            rp->NextVL = rp->CurVL - 1;
            if ((s32)rp->NextVL < 0)
                rp->NextVL = polygon->NumVertices - 1;
        }
    }

    rp->XL = rp->SlopeL.Setup(polygon->Vertices[rp->CurVL]->FinalPosition[0], polygon->Vertices[rp->NextVL]->FinalPosition[0],
                              polygon->Vertices[rp->CurVL]->FinalPosition[1], polygon->Vertices[rp->NextVL]->FinalPosition[1],
                              polygon->FinalW[rp->CurVL], polygon->FinalW[rp->NextVL], y, polygon->WBuffer);
}

void SoftRenderer::SetupPolygonRightEdge(SoftRenderer::RendererPolygon* rp, s32 y) const
{
    Polygon* polygon = rp->PolyData;

    while (y >= polygon->Vertices[rp->NextVR]->FinalPosition[1] && rp->CurVR != polygon->VBottom)
    {
        rp->CurVR = rp->NextVR;

        if (polygon->FacingView)
        {
            rp->NextVR = rp->CurVR - 1;
            if ((s32)rp->NextVR < 0)
                rp->NextVR = polygon->NumVertices - 1;
        }
        else
        {
            rp->NextVR = rp->CurVR + 1;
            if (rp->NextVR >= polygon->NumVertices)
                rp->NextVR = 0;
        }
    }

    rp->XR = rp->SlopeR.Setup(polygon->Vertices[rp->CurVR]->FinalPosition[0], polygon->Vertices[rp->NextVR]->FinalPosition[0],
                              polygon->Vertices[rp->CurVR]->FinalPosition[1], polygon->Vertices[rp->NextVR]->FinalPosition[1],
                              polygon->FinalW[rp->CurVR], polygon->FinalW[rp->NextVR], y, polygon->WBuffer);
}

void SoftRenderer::SetupPolygon(SoftRenderer::RendererPolygon* rp, Polygon* polygon) const
{
    u32 nverts = polygon->NumVertices;

    u32 vtop = polygon->VTop, vbot = polygon->VBottom;
    s32 ytop = polygon->YTop, ybot = polygon->YBottom;

    rp->PolyData = polygon;

    rp->CurVL = vtop;
    rp->CurVR = vtop;

    if (polygon->FacingView)
    {
        rp->NextVL = rp->CurVL + 1;
        if (rp->NextVL >= nverts) rp->NextVL = 0;
        rp->NextVR = rp->CurVR - 1;
        if ((s32)rp->NextVR < 0) rp->NextVR = nverts - 1;
    }
    else
    {
        rp->NextVL = rp->CurVL - 1;
        if ((s32)rp->NextVL < 0) rp->NextVL = nverts - 1;
        rp->NextVR = rp->CurVR + 1;
        if (rp->NextVR >= nverts) rp->NextVR = 0;
    }

    if (ybot == ytop)
    {
        vtop = 0; vbot = 0;
        int i;

        i = 1;
        if (polygon->Vertices[i]->FinalPosition[0] < polygon->Vertices[vtop]->FinalPosition[0]) vtop = i;
        if (polygon->Vertices[i]->FinalPosition[0] > polygon->Vertices[vbot]->FinalPosition[0]) vbot = i;

        i = nverts - 1;
        if (polygon->Vertices[i]->FinalPosition[0] < polygon->Vertices[vtop]->FinalPosition[0]) vtop = i;
        if (polygon->Vertices[i]->FinalPosition[0] > polygon->Vertices[vbot]->FinalPosition[0]) vbot = i;

        rp->CurVL = vtop; rp->NextVL = vtop;
        rp->CurVR = vbot; rp->NextVR = vbot;

        rp->XL = rp->SlopeL.SetupDummy(polygon->Vertices[rp->CurVL]->FinalPosition[0], polygon->WBuffer);
        rp->XR = rp->SlopeR.SetupDummy(polygon->Vertices[rp->CurVR]->FinalPosition[0], polygon->WBuffer);
    }
    else
    {
        SetupPolygonLeftEdge(rp, ytop);
        SetupPolygonRightEdge(rp, ytop);
    }
}

void SoftRenderer::RenderShadowMaskScanline(const GPU3D& gpu3d, RendererPolygon* rp, s32 y)
{
    Polygon* polygon = rp->PolyData;

    u32 polyattr = (polygon->Attr & 0x3F008000);
    if (!polygon->FacingView) polyattr |= (1<<4);

    u32 polyalpha = (polygon->Attr >> 16) & 0x1F;
    bool wireframe = (polyalpha == 0);

    bool (*fnDepthTest)(s32 dstz, s32 z, u32 dstattr);
    if (polygon->Attr & (1<<14))
        fnDepthTest = polygon->WBuffer ? DepthTest_Equal_W : DepthTest_Equal_Z;
    else if (polygon->FacingView)
        fnDepthTest = DepthTest_LessThan_FrontFacing;
    else
        fnDepthTest = DepthTest_LessThan;

    u8* stencilBuf = tls_workerStencil ? tls_workerStencil : StencilBuffer;
    bool& prevShadowMask = tls_workerPrevShadowMask ? *tls_workerPrevShadowMask : PrevIsShadowMask;

    if (!prevShadowMask)
        memset(&stencilBuf[256 * (y&0x1)], 0, 256);

    prevShadowMask = true;

    if (polygon->YTop != polygon->YBottom)
    {
        if (y >= polygon->Vertices[rp->NextVL]->FinalPosition[1] && rp->CurVL != polygon->VBottom)
        {
            SetupPolygonLeftEdge(rp, y);
        }

        if (y >= polygon->Vertices[rp->NextVR]->FinalPosition[1] && rp->CurVR != polygon->VBottom)
        {
            SetupPolygonRightEdge(rp, y);
        }
    }

    Vertex *vlcur, *vlnext, *vrcur, *vrnext;
    s32 xstart, xend;
    bool l_filledge, r_filledge;
    s32 l_edgelen, r_edgelen;
    s32 l_edgecov, r_edgecov;
    Interpolator<1>* interp_start;
    Interpolator<1>* interp_end;

    xstart = rp->XL;
    xend = rp->XR;

    s32 wl = rp->SlopeL.Interp.Interpolate(polygon->FinalW[rp->CurVL], polygon->FinalW[rp->NextVL]);
    s32 wr = rp->SlopeR.Interp.Interpolate(polygon->FinalW[rp->CurVR], polygon->FinalW[rp->NextVR]);

    s32 zl = rp->SlopeL.Interp.InterpolateZ(polygon->FinalZ[rp->CurVL], polygon->FinalZ[rp->NextVL]);
    s32 zr = rp->SlopeR.Interp.InterpolateZ(polygon->FinalZ[rp->CurVR], polygon->FinalZ[rp->NextVR]);

    // right vertical edges are pushed 1px to the left as long as either:
    // the left edge slope is not 0, or the span is not 0 pixels wide, and it is not at the leftmost pixel of the screen
    if (rp->SlopeR.Increment==0 && (rp->SlopeL.Increment!=0 || xstart != xend) && (xend != 0))
        xend--;

    // if the left and right edges are swapped, render backwards.
    if (xstart > xend)
    {
        vlcur = polygon->Vertices[rp->CurVR];
        vlnext = polygon->Vertices[rp->NextVR];
        vrcur = polygon->Vertices[rp->CurVL];
        vrnext = polygon->Vertices[rp->NextVL];

        interp_start = &rp->SlopeR.Interp;
        interp_end = &rp->SlopeL.Interp;

        rp->SlopeR.EdgeParams<true>(&l_edgelen, &l_edgecov);
        rp->SlopeL.EdgeParams<true>(&r_edgelen, &r_edgecov);

        std::swap(xstart, xend);
        std::swap(wl, wr);
        std::swap(zl, zr);

        // CHECKME: edge fill rules for swapped opaque shadow mask polygons
        if ((gpu3d.RenderDispCnt & ((1<<4)|(1<<5))) || ((polyalpha < 31) && (gpu3d.RenderDispCnt & (1<<3))) || wireframe)
        {
            l_filledge = true;
            r_filledge = true;
        }
        else
        {
            l_filledge = (rp->SlopeR.Negative || !rp->SlopeR.XMajor)
                || (y == polygon->YBottom-1) && rp->SlopeR.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]);
            r_filledge = (!rp->SlopeL.Negative && rp->SlopeL.XMajor)
                || (!(rp->SlopeL.Negative && rp->SlopeL.XMajor) && rp->SlopeR.Increment==0)
                || (y == polygon->YBottom-1) && rp->SlopeL.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]);
        }
    }
    else
    {
        vlcur = polygon->Vertices[rp->CurVL];
        vlnext = polygon->Vertices[rp->NextVL];
        vrcur = polygon->Vertices[rp->CurVR];
        vrnext = polygon->Vertices[rp->NextVR];

        interp_start = &rp->SlopeL.Interp;
        interp_end = &rp->SlopeR.Interp;

        rp->SlopeL.EdgeParams<false>(&l_edgelen, &l_edgecov);
        rp->SlopeR.EdgeParams<false>(&r_edgelen, &r_edgecov);

        // CHECKME: edge fill rules for unswapped opaque shadow mask polygons
        if ((gpu3d.RenderDispCnt & ((1<<4)|(1<<5))) || ((polyalpha < 31) && (gpu3d.RenderDispCnt & (1<<3))) || wireframe)
        {
            l_filledge = true;
            r_filledge = true;
        }
        else
        {
            l_filledge = ((rp->SlopeL.Negative || !rp->SlopeL.XMajor)
                || (y == polygon->YBottom-1) && rp->SlopeL.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]))
                || (rp->SlopeL.Increment == rp->SlopeR.Increment) && (xstart+l_edgelen == xend+1);
            r_filledge = (!rp->SlopeR.Negative && rp->SlopeR.XMajor) || (rp->SlopeR.Increment==0)
                || (y == polygon->YBottom-1) && rp->SlopeR.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]);
        }
    }

    // color/texcoord attributes aren't needed for shadow masks
    // all the pixels are guaranteed to have the same alpha
    // even if a texture is used (decal blending is used for shadows)
    // similarly, we can perform alpha test early (checkme)

    if (wireframe) polyalpha = 31;
    if (polyalpha <= gpu3d.RenderAlphaRef) return;

    // in wireframe mode, there are special rules for equal Z (TODO)

    int yedge = 0;
    if (y == polygon->YTop)           yedge = 0x4;
    else if (y == polygon->YBottom-1) yedge = 0x8;
    int edge;

    s32 x = xstart;
    FastInterpX interpX;
    interpX.Setup(xstart, xend+1, wl, wr, polygon->WBuffer);

    if (x < 0) x = 0;
    s32 xlimit;

    // for shadow masks: set stencil bits where the depth test fails.
    // draw nothing.

    // part 1: left edge
    edge = yedge | 0x1;
    xlimit = xstart+l_edgelen;
    if (xlimit > xend+1) xlimit = xend+1;
    if (xlimit > 256) xlimit = 256;

    if (!l_filledge) x = xlimit;
    else
    for (; x < xlimit; x++)
    {
        u32 pixeladdr = FirstPixelOffset + (y*ScanlineWidth) + x;

        interpX.SetX(x);

        s32 z = interpX.InterpolateZ(zl, zr);
        u32 dstattr = AttrBuffer[pixeladdr];

        if (!fnDepthTest(DepthBuffer[pixeladdr], z, dstattr))
            stencilBuf[256*(y&0x1) + x] = 1;

        if (dstattr & 0xF)
        {
            pixeladdr += BufferSize;
            if (!fnDepthTest(DepthBuffer[pixeladdr], z, AttrBuffer[pixeladdr]))
                stencilBuf[256*(y&0x1) + x] |= 0x2;
        }
    }

    // part 2: polygon inside
    edge = yedge;
    xlimit = xend-r_edgelen+1;
    if (xlimit > xend+1) xlimit = xend+1;
    if (xlimit > 256) xlimit = 256;
    if (wireframe && !edge) x = std::max(x, xlimit);
    else for (; x < xlimit; x++)
    {
        u32 pixeladdr = FirstPixelOffset + (y*ScanlineWidth) + x;

        interpX.SetX(x);

        s32 z = interpX.InterpolateZ(zl, zr);
        u32 dstattr = AttrBuffer[pixeladdr];

        if (!fnDepthTest(DepthBuffer[pixeladdr], z, dstattr))
            stencilBuf[256*(y&0x1) + x] = 1;

        if (dstattr & 0xF)
        {
            pixeladdr += BufferSize;
            if (!fnDepthTest(DepthBuffer[pixeladdr], z, AttrBuffer[pixeladdr]))
                stencilBuf[256*(y&0x1) + x] |= 0x2;
        }
    }

    // part 3: right edge
    edge = yedge | 0x2;
    xlimit = xend+1;
    if (xlimit > 256) xlimit = 256;

    if (r_filledge)
    for (; x < xlimit; x++)
    {
        u32 pixeladdr = FirstPixelOffset + (y*ScanlineWidth) + x;

        interpX.SetX(x);

        s32 z = interpX.InterpolateZ(zl, zr);
        u32 dstattr = AttrBuffer[pixeladdr];

        if (!fnDepthTest(DepthBuffer[pixeladdr], z, dstattr))
            stencilBuf[256*(y&0x1) + x] = 1;

        if (dstattr & 0xF)
        {
            pixeladdr += BufferSize;
            if (!fnDepthTest(DepthBuffer[pixeladdr], z, AttrBuffer[pixeladdr]))
                stencilBuf[256*(y&0x1) + x] |= 0x2;
        }
    }

    rp->XL = rp->SlopeL.Step();
    rp->XR = rp->SlopeR.Step();
}

void SoftRenderer::RenderPolygonScanline(const GPU& gpu, RendererPolygon* rp, s32 y)
{
    Polygon* polygon = rp->PolyData;

    u32 polyattr = (polygon->Attr & 0x3F008000);
    if (!polygon->FacingView) polyattr |= (1<<4);

    u32 polyalpha = (polygon->Attr >> 16) & 0x1F;
    bool wireframe = (polyalpha == 0);

    bool (*fnDepthTest)(s32 dstz, s32 z, u32 dstattr);
    if (polygon->Attr & (1<<14))
        fnDepthTest = polygon->WBuffer ? DepthTest_Equal_W : DepthTest_Equal_Z;
    else if (polygon->FacingView)
        fnDepthTest = DepthTest_LessThan_FrontFacing;
    else
        fnDepthTest = DepthTest_LessThan;

    if (tls_workerPrevShadowMask)
        *tls_workerPrevShadowMask = false;
    else
        PrevIsShadowMask = false;

    if (polygon->YTop != polygon->YBottom)
    {
        if (y >= polygon->Vertices[rp->NextVL]->FinalPosition[1] && rp->CurVL != polygon->VBottom)
        {
            SetupPolygonLeftEdge(rp, y);
        }

        if (y >= polygon->Vertices[rp->NextVR]->FinalPosition[1] && rp->CurVR != polygon->VBottom)
        {
            SetupPolygonRightEdge(rp, y);
        }
    }

    Vertex *vlcur, *vlnext, *vrcur, *vrnext;
    s32 xstart, xend;
    bool l_filledge, r_filledge;
    s32 l_edgelen, r_edgelen;
    s32 l_edgecov, r_edgecov;
    Interpolator<1>* interp_start;
    Interpolator<1>* interp_end;

    xstart = rp->XL;
    xend = rp->XR;

    s32 wl = rp->SlopeL.Interp.Interpolate(polygon->FinalW[rp->CurVL], polygon->FinalW[rp->NextVL]);
    s32 wr = rp->SlopeR.Interp.Interpolate(polygon->FinalW[rp->CurVR], polygon->FinalW[rp->NextVR]);

    s32 zl = rp->SlopeL.Interp.InterpolateZ(polygon->FinalZ[rp->CurVL], polygon->FinalZ[rp->NextVL]);
    s32 zr = rp->SlopeR.Interp.InterpolateZ(polygon->FinalZ[rp->CurVR], polygon->FinalZ[rp->NextVR]);

    // right vertical edges are pushed 1px to the left as long as either:
    // the left edge slope is not 0, or the span is not 0 pixels wide, and it is not at the leftmost pixel of the screen
    if (rp->SlopeR.Increment==0 && (rp->SlopeL.Increment!=0 || xstart != xend) && (xend != 0))
        xend--;

    // if the left and right edges are swapped, render backwards.
    // on hardware, swapped edges seem to break edge length calculation,
    // causing X-major edges to be rendered wrong when filled,
    // and resulting in buggy looking anti-aliasing on X-major edges

    if (xstart > xend)
    {
        vlcur = polygon->Vertices[rp->CurVR];
        vlnext = polygon->Vertices[rp->NextVR];
        vrcur = polygon->Vertices[rp->CurVL];
        vrnext = polygon->Vertices[rp->NextVL];

        interp_start = &rp->SlopeR.Interp;
        interp_end = &rp->SlopeL.Interp;

        rp->SlopeR.EdgeParams<true>(&l_edgelen, &l_edgecov);
        rp->SlopeL.EdgeParams<true>(&r_edgelen, &r_edgecov);

        std::swap(xstart, xend);
        std::swap(wl, wr);
        std::swap(zl, zr);

        // edge fill rules for swapped opaque edges:
        // * right edge is filled if slope > 1, or if the left edge = 0, but is never filled if it is < -1
        // * left edge is filled if slope <= 1
        // * the bottom-most pixel of negative x-major slopes are filled if they are next to a flat bottom edge
        // edges are always filled if antialiasing/edgemarking are enabled,
        // if the pixels are translucent and alpha blending is enabled, or if the polygon is wireframe
        // checkme: do swapped line polygons exist?
        if ((gpu.GPU3D.RenderDispCnt & ((1<<4)|(1<<5))) || ((polyalpha < 31) && (gpu.GPU3D.RenderDispCnt & (1<<3))) || wireframe)
        {
            l_filledge = true;
            r_filledge = true;
        }
        else
        {
            l_filledge = (rp->SlopeR.Negative || !rp->SlopeR.XMajor)
                || (y == polygon->YBottom-1) && rp->SlopeR.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]);
            r_filledge = (!rp->SlopeL.Negative && rp->SlopeL.XMajor)
                || (!(rp->SlopeL.Negative && rp->SlopeL.XMajor) && rp->SlopeR.Increment==0)
                || (y == polygon->YBottom-1) && rp->SlopeL.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]);
        }
    }
    else
    {
        vlcur = polygon->Vertices[rp->CurVL];
        vlnext = polygon->Vertices[rp->NextVL];
        vrcur = polygon->Vertices[rp->CurVR];
        vrnext = polygon->Vertices[rp->NextVR];

        interp_start = &rp->SlopeL.Interp;
        interp_end = &rp->SlopeR.Interp;

        rp->SlopeL.EdgeParams<false>(&l_edgelen, &l_edgecov);
        rp->SlopeR.EdgeParams<false>(&r_edgelen, &r_edgecov);

        // edge fill rules for unswapped opaque edges:
        // * right edge is filled if slope > 1
        // * left edge is filled if slope <= 1
        // * edges with slope = 0 are always filled
        // * the bottom-most pixel of negative x-major slopes are filled if they are next to a flat bottom edge
        // * edges are filled if both sides are identical and fully overlapping
        // edges are always filled if antialiasing/edgemarking are enabled,
        // if the pixels are translucent and alpha blending is enabled, or if the polygon is wireframe
        if ((gpu.GPU3D.RenderDispCnt & ((1<<4)|(1<<5))) || ((polyalpha < 31) && (gpu.GPU3D.RenderDispCnt & (1<<3))) || wireframe)
        {
            l_filledge = true;
            r_filledge = true;
        }
        else
        {
            l_filledge = ((rp->SlopeL.Negative || !rp->SlopeL.XMajor)
                || (y == polygon->YBottom-1) && rp->SlopeL.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]))
                || (rp->SlopeL.Increment == rp->SlopeR.Increment) && (xstart+l_edgelen == xend+1);
            r_filledge = (!rp->SlopeR.Negative && rp->SlopeR.XMajor) || (rp->SlopeR.Increment==0)
                || (y == polygon->YBottom-1) && rp->SlopeR.XMajor && (vlnext->FinalPosition[0] != vrnext->FinalPosition[0]);
        }
    }

    // interpolate attributes along Y

    s32 rl = interp_start->Interpolate(vlcur->FinalColor[0], vlnext->FinalColor[0]);
    s32 gl = interp_start->Interpolate(vlcur->FinalColor[1], vlnext->FinalColor[1]);
    s32 bl = interp_start->Interpolate(vlcur->FinalColor[2], vlnext->FinalColor[2]);

    s32 sl = interp_start->Interpolate(vlcur->TexCoords[0], vlnext->TexCoords[0]);
    s32 tl = interp_start->Interpolate(vlcur->TexCoords[1], vlnext->TexCoords[1]);

    s32 rr = interp_end->Interpolate(vrcur->FinalColor[0], vrnext->FinalColor[0]);
    s32 gr = interp_end->Interpolate(vrcur->FinalColor[1], vrnext->FinalColor[1]);
    s32 br = interp_end->Interpolate(vrcur->FinalColor[2], vrnext->FinalColor[2]);

    s32 sr = interp_end->Interpolate(vrcur->TexCoords[0], vrnext->TexCoords[0]);
    s32 tr = interp_end->Interpolate(vrcur->TexCoords[1], vrnext->TexCoords[1]);

    // in wireframe mode, there are special rules for equal Z (TODO)

    int yedge = 0;
    if (y == polygon->YTop)           yedge = 0x4;
    else if (y == polygon->YBottom-1) yedge = 0x8;
    int edge;

    s32 x = xstart;
    FastInterpX interpX;
    interpX.Setup(xstart, xend+1, wl, wr, polygon->WBuffer);

    u8* stencilBuf = tls_workerStencil ? tls_workerStencil : StencilBuffer;
    const RendererPolygon* polyBase = tls_workerPolyBase ? static_cast<const RendererPolygon*>(tls_workerPolyBase) : PolygonList;
    const SoftTexEntry* tex = GetSoftExt(this).polyTex[(size_t)(rp - polyBase)];
    const u32 dispCnt = gpu.GPU3D.RenderDispCnt;
    const u32 alphaRef = gpu.GPU3D.RenderAlphaRef;
    const bool aaOn = (dispCnt & (1 << 4)) != 0;
    const bool isShadow = polygon->IsShadow;
    const bool depthUpdateTranslucent = (polygon->Attr & (1 << 11)) != 0;
    const u32 blendmode = (polygon->Attr >> 4) & 0x3;
    const bool flatColor = (rl == rr) && (gl == gr) && (bl == br);
    const bool constS = (sl == sr);
    const bool constT = (tl == tr);
    const bool equalDepth = (polygon->Attr & (1 << 14)) != 0;
    const u32 ffMask = polygon->FacingView ? 0x00400010u : 0u;
    const s32 eqTol = polygon->WBuffer ? 0xFF : 0x200;
    const u32 eqSpan = polygon->WBuffer ? 0x1FEu : 0x400u;

    auto depthPass = [&](s32 dstz, s32 z, u32 dstattr) noexcept -> bool {
        if (__builtin_expect(!equalDepth, 1))
            return ((dstattr & ffMask) == 0x00000010u) ? (z <= dstz) : (z < dstz);
        return (u32)((dstz - z) + eqTol) <= eqSpan;
    };

    const bool zConst = (interpX.xdiff == 0 || zl == zr);
    const bool zAsc = (zl < zr);
    const s32 zBase = zAsc ? zl : zr;
    const s32 zDiff = zAsc ? (zr - zl) : (zl - zr);
    const bool wbuf = polygon->WBuffer;
    const s64 zStep = (!wbuf && !zConst) ? ((s64)(zDiff >> 9) * (s64)interpX.xrecip_z) : 0;
    const s64 zDelta = zAsc ? zStep : -zStep;
    const u32 rowBase = FirstPixelOffset + (u32)(y * ScanlineWidth);

    if (x < 0) x = 0;
    const s32 xSpanStart = x;
    const s32 xSpanEnd = std::min<s32>(256, xend + 1);
    u16 yfactors[256];
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const bool batchedSpan = (xSpanEnd - xSpanStart >= 4) && interpX.CanBatchNeon() &&
                             xSpanStart >= interpX.x0 && xSpanEnd <= interpX.x1;
    if (batchedSpan)
        interpX.FillFactorBatch(xSpanStart, xSpanEnd, yfactors);
#else
    constexpr bool batchedSpan = false;
    (void)xSpanStart;
    (void)xSpanEnd;
    (void)yfactors;
#endif

    s32 xlimit;
    s32 xcov = 0;

    // part 1: left edge
    edge = yedge | 0x1;
    xlimit = xstart + l_edgelen;
    if (xlimit > xend + 1) xlimit = xend + 1;
    if (xlimit > 256) xlimit = 256;
    if (l_edgecov & (1 << 31))
    {
        xcov = (l_edgecov >> 12) & 0x3FF;
        if (xcov == 0x3FF) xcov = 0;
    }

    if (!l_filledge) x = xlimit;
    else if (x < xlimit)
    {
        s64 zAcc = (!wbuf && !zConst) ? (zStep * (s64)(zAsc ? (x - interpX.x0) : (interpX.xdiff - (x - interpX.x0)))) : 0;
        for (; x < xlimit; x++)
        {
            u32 pixeladdr = rowBase + (u32)x;
            u32 dstattr = AttrBuffer[pixeladdr];

            if (isShadow) [[unlikely]]
            {
                u8 stencil = stencilBuf[256 * (y & 0x1) + x];
                if (!stencil) { zAcc += zDelta; continue; }
                if (!(stencil & 0x1)) pixeladdr += BufferSize;
                if (!(stencil & 0x2)) dstattr &= ~0xF;
            }

            s32 z;
            if (!wbuf)
            {
                if (zConst) z = zBase;
                else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
            }
            else
            {
                if (batchedSpan)
                {
                    interpX.x = x - interpX.x0;
                    interpX.yfactor = yfactors[x - xSpanStart];
                }
                else
                    interpX.SetX(x);
                z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? interpX.yfactor : (256u - interpX.yfactor))) >> 8));
            }

            if (!depthPass(DepthBuffer[pixeladdr], z, dstattr))
            {
                if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;

                pixeladdr += BufferSize;
                dstattr = AttrBuffer[pixeladdr];
                if (!depthPass(DepthBuffer[pixeladdr], z, dstattr))
                    continue;
            }

            if (!wbuf)
            {
                if (batchedSpan)
                {
                    interpX.x = x - interpX.x0;
                    interpX.yfactor = yfactors[x - xSpanStart];
                }
                else
                    interpX.SetX(x);
            }

            u32 vr = flatColor ? (u32)rl : interpX.Interpolate(rl, rr);
            u32 vg = flatColor ? (u32)gl : interpX.Interpolate(gl, gr);
            u32 vb = flatColor ? (u32)bl : interpX.Interpolate(bl, br);

            s16 s = constS ? (s16)sl : (s16)interpX.Interpolate(sl, sr);
            s16 t = constT ? (s16)tl : (s16)interpX.Interpolate(tl, tr);

            u32 color = RenderPixelFast(gpu, polygon, tex, vr >> 3, vg >> 3, vb >> 3, s, t);
            u8 alpha = color >> 24;

            if (alpha <= alphaRef) continue;

            if (alpha == 31)
            {
                u32 attr = polyattr | edge;

                if (aaOn) [[unlikely]]
                {
                    s32 cov = l_edgecov;
                    if (cov & (1 << 31))
                    {
                        cov = xcov >> 5;
                        if (cov > 31) cov = 31;
                        xcov += (l_edgecov & 0x3FF);
                    }
                    attr |= (cov << 8);

                    if (pixeladdr < BufferSize)
                    {
                        ColorBuffer[pixeladdr + BufferSize] = ColorBuffer[pixeladdr];
                        DepthBuffer[pixeladdr + BufferSize] = DepthBuffer[pixeladdr];
                        AttrBuffer[pixeladdr + BufferSize] = AttrBuffer[pixeladdr];
                    }
                }

                DepthBuffer[pixeladdr] = z;
                ColorBuffer[pixeladdr] = color;
                AttrBuffer[pixeladdr] = attr;
            }
            else
            {
                if (!depthUpdateTranslucent) z = -1;
                PlotTranslucentPixel(gpu.GPU3D, pixeladdr, color, z, polyattr, isShadow);

                if ((dstattr & 0xF) && (pixeladdr < BufferSize))
                    PlotTranslucentPixel(gpu.GPU3D, pixeladdr + BufferSize, color, z, polyattr, isShadow);
            }
        }
    }

    // part 2: polygon inside
    edge = yedge;
    xlimit = xend - r_edgelen + 1;
    if (xlimit > xend + 1) xlimit = xend + 1;
    if (xlimit > 256) xlimit = 256;

    if (wireframe && !edge) x = std::max(x, xlimit);
    else if (x < xlimit)
    {
        s64 zAcc = (!wbuf && !zConst) ? (zStep * (s64)(zAsc ? (x - interpX.x0) : (interpX.xdiff - (x - interpX.x0)))) : 0;
        const bool fastModulate = !isShadow && (!aaOn || edge == 0) && !wireframe && !equalDepth && (blendmode == 0);
        if (fastModulate && tex)
        {
            const u32* const texPixels = tex->pixels.data();
            const s32 texWMask = (s32)tex->wMask;
            const s32 texHMask = (s32)tex->hMask;
            const s32 texWidth = (s32)tex->width;
            const s32 texHeight = (s32)tex->height;
            const u8 texWShift = tex->wShift;
            const u32 texParam = polygon->TexParam;
            const u32 wrapS = (texParam & (1u << 16)) ? ((texParam & (1u << 18)) ? 2u : 1u) : 0u;
            const u32 wrapT = (texParam & (1u << 17)) ? ((texParam & (1u << 19)) ? 2u : 1u) : 0u;
            const u32 fvr1 = ((u32)rl >> 3) + 1u;
            const u32 fvg1 = ((u32)gl >> 3) + 1u;
            const u32 fvb1 = ((u32)bl >> 3) + 1u;
            const bool whiteFlat = flatColor && fvr1 == 64u && fvg1 == 64u && fvb1 == 64u;
            const bool guaranteedOpaque = tex->allOpaque && polyalpha == 31u && alphaRef < 31u;
            const u32 polyAlpha1 = polyalpha + 1u;
            const u32 outAttr = polyattr | (u32)edge;
            const bool perspX = !interpX.linear && interpX.xdiff != 0;
            const bool sAsc = sl < sr;
            const s32 sBase = sAsc ? sl : sr;
            const s32 sDiff = sAsc ? (sr - sl) : (sl - sr);
            const bool tAsc = tl < tr;
            const s32 tBase = tAsc ? tl : tr;
            const s32 tDiff = tAsc ? (tr - tl) : (tl - tr);

            for (; x < xlimit; x++)
            {
                u32 pixeladdr = rowBase + (u32)x;
                u32 dstattr = AttrBuffer[pixeladdr];

                s32 z;
                if (!wbuf)
                {
                    if (zConst) z = zBase;
                    else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
                }
                else
                {
                    if (batchedSpan)
                    {
                        interpX.x = x - interpX.x0;
                        interpX.yfactor = yfactors[x - xSpanStart];
                    }
                    else
                        interpX.SetX(x);
                    z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? interpX.yfactor : (256u - interpX.yfactor))) >> 8));
                }

                const s32 dstz = DepthBuffer[pixeladdr];
                if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz) : (z < dstz)))
                {
                    if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;
                    pixeladdr += BufferSize;
                    dstattr = AttrBuffer[pixeladdr];
                    const s32 dstz2 = DepthBuffer[pixeladdr];
                    if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz2) : (z < dstz2)))
                        continue;
                }

                if (!wbuf)
                {
                    if (batchedSpan)
                    {
                        interpX.x = x - interpX.x0;
                        interpX.yfactor = yfactors[x - xSpanStart];
                    }
                    else
                        interpX.SetX(x);
                }

                s16 s, t;
                if (perspX)
                {
                    const u32 yf = interpX.yfactor;
                    s = constS ? (s16)sl : (s16)(sBase + ((sDiff * (s32)(sAsc ? yf : (256u - yf))) >> 8));
                    t = constT ? (s16)tl : (s16)(tBase + ((tDiff * (s32)(tAsc ? yf : (256u - yf))) >> 8));
                }
                else
                {
                    s = constS ? (s16)sl : (s16)interpX.Interpolate(sl, sr);
                    t = constT ? (s16)tl : (s16)interpX.Interpolate(tl, tr);
                }
                const u32 texel = SampleTexHoisted(texPixels, texWMask, texHMask, texWidth, texHeight,
                                                   texWShift, wrapS, wrapT, s, t);
                u32 color;
                if (whiteFlat && polyalpha == 31u)
                {
                    color = texel;
                }
                else
                {
                    const u32 tr = texel & 0x3Fu;
                    const u32 tg = (texel >> 8) & 0x3Fu;
                    const u32 tb = (texel >> 16) & 0x3Fu;
                    const u32 ta = texel >> 24;
                    u32 r, g, b;
                    if (whiteFlat) { r = tr; g = tg; b = tb; }
                    else if (flatColor)
                    {
                        r = ((tr + 1u) * fvr1 - 1u) >> 6;
                        g = ((tg + 1u) * fvg1 - 1u) >> 6;
                        b = ((tb + 1u) * fvb1 - 1u) >> 6;
                    }
                    else
                    {
                        const u32 vr1 = ((u32)interpX.Interpolate(rl, rr) >> 3) + 1u;
                        const u32 vg1 = ((u32)interpX.Interpolate(gl, gr) >> 3) + 1u;
                        const u32 vb1 = ((u32)interpX.Interpolate(bl, br) >> 3) + 1u;
                        r = ((tr + 1u) * vr1 - 1u) >> 6;
                        g = ((tg + 1u) * vg1 - 1u) >> 6;
                        b = ((tb + 1u) * vb1 - 1u) >> 6;
                    }
                    const u32 a = (polyalpha == 31u) ? ta : (((ta + 1u) * polyAlpha1 - 1u) >> 5);
                    color = r | (g << 8) | (b << 16) | (a << 24);
                }

                if (guaranteedOpaque)
                {
                    DepthBuffer[pixeladdr] = z;
                    ColorBuffer[pixeladdr] = color;
                    AttrBuffer[pixeladdr] = outAttr;
                    continue;
                }

                const u8 alpha = color >> 24;
                if (alpha <= alphaRef) continue;
                if (alpha == 31)
                {
                    DepthBuffer[pixeladdr] = z;
                    ColorBuffer[pixeladdr] = color;
                    AttrBuffer[pixeladdr] = outAttr;
                }
                else
                {
                    if (!depthUpdateTranslucent) z = -1;
                    PlotTranslucentPixel(gpu.GPU3D, pixeladdr, color, z, polyattr, false);
                    if ((dstattr & 0xF) && (pixeladdr < BufferSize))
                        PlotTranslucentPixel(gpu.GPU3D, pixeladdr + BufferSize, color, z, polyattr, false);
                }
            }
        }
        else if (fastModulate && !tex)
        {
            if (polyalpha <= alphaRef)
            {
                x = xlimit;
            }
            else if (flatColor)
            {
                const u32 color = ((u32)rl >> 3) | (((u32)gl >> 3) << 8) | (((u32)bl >> 3) << 16) | (polyalpha << 24);
                const u32 outAttr = polyattr | (u32)edge;
                if (polyalpha == 31u)
                {
                    for (; x < xlimit; x++)
                    {
                        u32 pixeladdr = rowBase + (u32)x;
                        u32 dstattr = AttrBuffer[pixeladdr];
                        s32 z;
                        if (!wbuf)
                        {
                            if (zConst) z = zBase;
                            else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
                        }
                        else
                        {
                            const u32 yf = batchedSpan ? yfactors[x - xSpanStart] : (interpX.SetX(x), interpX.yfactor);
                            z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? yf : (256u - yf))) >> 8));
                        }
                        const s32 dstz = DepthBuffer[pixeladdr];
                        if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz) : (z < dstz)))
                        {
                            if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;
                            pixeladdr += BufferSize;
                            dstattr = AttrBuffer[pixeladdr];
                            const s32 dstz2 = DepthBuffer[pixeladdr];
                            if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz2) : (z < dstz2)))
                                continue;
                        }
                        DepthBuffer[pixeladdr] = z;
                        ColorBuffer[pixeladdr] = color;
                        AttrBuffer[pixeladdr] = outAttr;
                    }
                }
                else
                {
                    for (; x < xlimit; x++)
                    {
                        u32 pixeladdr = rowBase + (u32)x;
                        u32 dstattr = AttrBuffer[pixeladdr];
                        s32 z;
                        if (!wbuf)
                        {
                            if (zConst) z = zBase;
                            else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
                        }
                        else
                        {
                            const u32 yf = batchedSpan ? yfactors[x - xSpanStart] : (interpX.SetX(x), interpX.yfactor);
                            z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? yf : (256u - yf))) >> 8));
                        }
                        const s32 dstz = DepthBuffer[pixeladdr];
                        if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz) : (z < dstz)))
                        {
                            if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;
                            pixeladdr += BufferSize;
                            dstattr = AttrBuffer[pixeladdr];
                            const s32 dstz2 = DepthBuffer[pixeladdr];
                            if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz2) : (z < dstz2)))
                                continue;
                        }
                        if (!depthUpdateTranslucent) z = -1;
                        PlotTranslucentPixel(gpu.GPU3D, pixeladdr, color, z, polyattr, false);
                        if ((dstattr & 0xF) && (pixeladdr < BufferSize))
                            PlotTranslucentPixel(gpu.GPU3D, pixeladdr + BufferSize, color, z, polyattr, false);
                    }
                }
            }
            else
            {
                const u32 outAttr = polyattr | (u32)edge;
                const u32 alphaShift = polyalpha << 24;
                for (; x < xlimit; x++)
                {
                    u32 pixeladdr = rowBase + (u32)x;
                    u32 dstattr = AttrBuffer[pixeladdr];
                    s32 z;
                    if (!wbuf)
                    {
                        if (zConst) z = zBase;
                        else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
                    }
                    else
                    {
                        if (batchedSpan)
                        {
                            interpX.x = x - interpX.x0;
                            interpX.yfactor = yfactors[x - xSpanStart];
                        }
                        else
                            interpX.SetX(x);
                        z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? interpX.yfactor : (256u - interpX.yfactor))) >> 8));
                    }
                    const s32 dstz = DepthBuffer[pixeladdr];
                    if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz) : (z < dstz)))
                    {
                        if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;
                        pixeladdr += BufferSize;
                        dstattr = AttrBuffer[pixeladdr];
                        const s32 dstz2 = DepthBuffer[pixeladdr];
                        if (!(((dstattr & ffMask) == 0x00000010u) ? (z <= dstz2) : (z < dstz2)))
                            continue;
                    }
                    if (!wbuf)
                    {
                        if (batchedSpan)
                        {
                            interpX.x = x - interpX.x0;
                            interpX.yfactor = yfactors[x - xSpanStart];
                        }
                        else
                            interpX.SetX(x);
                    }
                    const u32 vr = (u32)interpX.Interpolate(rl, rr) >> 3;
                    const u32 vg = (u32)interpX.Interpolate(gl, gr) >> 3;
                    const u32 vb = (u32)interpX.Interpolate(bl, br) >> 3;
                    const u32 color = vr | (vg << 8) | (vb << 16) | alphaShift;
                    if (polyalpha == 31u)
                    {
                        DepthBuffer[pixeladdr] = z;
                        ColorBuffer[pixeladdr] = color;
                        AttrBuffer[pixeladdr] = outAttr;
                    }
                    else
                    {
                        if (!depthUpdateTranslucent) z = -1;
                        PlotTranslucentPixel(gpu.GPU3D, pixeladdr, color, z, polyattr, false);
                        if ((dstattr & 0xF) && (pixeladdr < BufferSize))
                            PlotTranslucentPixel(gpu.GPU3D, pixeladdr + BufferSize, color, z, polyattr, false);
                    }
                }
            }
        }
        else
        for (; x < xlimit; x++)
        {
            u32 pixeladdr = rowBase + (u32)x;
            u32 dstattr = AttrBuffer[pixeladdr];

            if (isShadow) [[unlikely]]
            {
                u8 stencil = stencilBuf[256 * (y & 0x1) + x];
                if (!stencil) { zAcc += zDelta; continue; }
                if (!(stencil & 0x1)) pixeladdr += BufferSize;
                if (!(stencil & 0x2)) dstattr &= ~0xF;
            }

            s32 z;
            if (!wbuf)
            {
                if (zConst) z = zBase;
                else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
            }
            else
            {
                if (batchedSpan)
                {
                    interpX.x = x - interpX.x0;
                    interpX.yfactor = yfactors[x - xSpanStart];
                }
                else
                    interpX.SetX(x);
                z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? interpX.yfactor : (256u - interpX.yfactor))) >> 8));
            }

            if (!depthPass(DepthBuffer[pixeladdr], z, dstattr))
            {
                if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;

                pixeladdr += BufferSize;
                dstattr = AttrBuffer[pixeladdr];
                if (!depthPass(DepthBuffer[pixeladdr], z, dstattr))
                    continue;
            }

            if (!wbuf)
            {
                if (batchedSpan)
                {
                    interpX.x = x - interpX.x0;
                    interpX.yfactor = yfactors[x - xSpanStart];
                }
                else
                    interpX.SetX(x);
            }

            u32 vr = flatColor ? (u32)rl : interpX.Interpolate(rl, rr);
            u32 vg = flatColor ? (u32)gl : interpX.Interpolate(gl, gr);
            u32 vb = flatColor ? (u32)bl : interpX.Interpolate(bl, br);

            s16 s = constS ? (s16)sl : (s16)interpX.Interpolate(sl, sr);
            s16 t = constT ? (s16)tl : (s16)interpX.Interpolate(tl, tr);

            u32 color = RenderPixelFast(gpu, polygon, tex, vr >> 3, vg >> 3, vb >> 3, s, t);
            u8 alpha = color >> 24;

            if (alpha <= alphaRef) continue;

            if (alpha == 31)
            {
                u32 attr = polyattr | edge;

                if (aaOn && (attr & 0xF)) [[unlikely]]
                {
                    attr |= (0x1F << 8);

                    if (pixeladdr < BufferSize)
                    {
                        ColorBuffer[pixeladdr + BufferSize] = ColorBuffer[pixeladdr];
                        DepthBuffer[pixeladdr + BufferSize] = DepthBuffer[pixeladdr];
                        AttrBuffer[pixeladdr + BufferSize] = AttrBuffer[pixeladdr];
                    }
                }

                DepthBuffer[pixeladdr] = z;
                ColorBuffer[pixeladdr] = color;
                AttrBuffer[pixeladdr] = attr;
            }
            else
            {
                if (!depthUpdateTranslucent) z = -1;
                PlotTranslucentPixel(gpu.GPU3D, pixeladdr, color, z, polyattr, isShadow);

                if ((dstattr & 0xF) && (pixeladdr < BufferSize))
                    PlotTranslucentPixel(gpu.GPU3D, pixeladdr + BufferSize, color, z, polyattr, isShadow);
            }
        }
    }

    // part 3: right edge
    edge = yedge | 0x2;
    xlimit = xend + 1;
    if (xlimit > 256) xlimit = 256;
    if (r_edgecov & (1 << 31))
    {
        xcov = (r_edgecov >> 12) & 0x3FF;
        if (xcov == 0x3FF) xcov = 0;
    }

    if (r_filledge && x < xlimit)
    {
        s64 zAcc = (!wbuf && !zConst) ? (zStep * (s64)(zAsc ? (x - interpX.x0) : (interpX.xdiff - (x - interpX.x0)))) : 0;
        for (; x < xlimit; x++)
        {
            u32 pixeladdr = rowBase + (u32)x;
            u32 dstattr = AttrBuffer[pixeladdr];

            if (isShadow) [[unlikely]]
            {
                u8 stencil = stencilBuf[256 * (y & 0x1) + x];
                if (!stencil) { zAcc += zDelta; continue; }
                if (!(stencil & 0x1)) pixeladdr += BufferSize;
                if (!(stencil & 0x2)) dstattr &= ~0xF;
            }

            s32 z;
            if (!wbuf)
            {
                if (zConst) z = zBase;
                else { z = zBase + (s32)(zAcc >> 13); zAcc += zDelta; }
            }
            else
            {
                if (batchedSpan)
                {
                    interpX.x = x - interpX.x0;
                    interpX.yfactor = yfactors[x - xSpanStart];
                }
                else
                    interpX.SetX(x);
                z = zConst ? zBase : (zBase + (s32)(((s64)zDiff * (s32)(zAsc ? interpX.yfactor : (256u - interpX.yfactor))) >> 8));
            }

            if (!depthPass(DepthBuffer[pixeladdr], z, dstattr))
            {
                if (!(dstattr & 0xF) || pixeladdr >= BufferSize) continue;

                pixeladdr += BufferSize;
                dstattr = AttrBuffer[pixeladdr];
                if (!depthPass(DepthBuffer[pixeladdr], z, dstattr))
                    continue;
            }

            if (!wbuf)
            {
                if (batchedSpan)
                {
                    interpX.x = x - interpX.x0;
                    interpX.yfactor = yfactors[x - xSpanStart];
                }
                else
                    interpX.SetX(x);
            }

            u32 vr = flatColor ? (u32)rl : interpX.Interpolate(rl, rr);
            u32 vg = flatColor ? (u32)gl : interpX.Interpolate(gl, gr);
            u32 vb = flatColor ? (u32)bl : interpX.Interpolate(bl, br);

            s16 s = constS ? (s16)sl : (s16)interpX.Interpolate(sl, sr);
            s16 t = constT ? (s16)tl : (s16)interpX.Interpolate(tl, tr);

            u32 color = RenderPixelFast(gpu, polygon, tex, vr >> 3, vg >> 3, vb >> 3, s, t);
            u8 alpha = color >> 24;

            if (alpha <= alphaRef) continue;

            if (alpha == 31)
            {
                u32 attr = polyattr | edge;

                if (aaOn) [[unlikely]]
                {
                    s32 cov = r_edgecov;
                    if (cov & (1 << 31))
                    {
                        cov = 0x1F - (xcov >> 5);
                        if (cov < 0) cov = 0;
                        xcov += (r_edgecov & 0x3FF);
                    }
                    attr |= (cov << 8);

                    if (pixeladdr < BufferSize)
                    {
                        ColorBuffer[pixeladdr + BufferSize] = ColorBuffer[pixeladdr];
                        DepthBuffer[pixeladdr + BufferSize] = DepthBuffer[pixeladdr];
                        AttrBuffer[pixeladdr + BufferSize] = AttrBuffer[pixeladdr];
                    }
                }

                DepthBuffer[pixeladdr] = z;
                ColorBuffer[pixeladdr] = color;
                AttrBuffer[pixeladdr] = attr;
            }
            else
            {
                if (!depthUpdateTranslucent) z = -1;
                PlotTranslucentPixel(gpu.GPU3D, pixeladdr, color, z, polyattr, isShadow);

                if ((dstattr & 0xF) && (pixeladdr < BufferSize))
                    PlotTranslucentPixel(gpu.GPU3D, pixeladdr + BufferSize, color, z, polyattr, isShadow);
            }
        }
    }
    (void)fnDepthTest;

    rp->XL = rp->SlopeL.Step();
    rp->XR = rp->SlopeR.Step();
}

void SoftRenderer::RenderScanline(const GPU& gpu, s32 y, const u16* strip, int count)
{
    for (int i = 0; i < count; i++)
    {
        RendererPolygon* rp = &PolygonList[strip[i]];
        Polygon* polygon = rp->PolyData;

        if (y >= polygon->YTop && (y < polygon->YBottom || (y == polygon->YTop && polygon->YBottom == polygon->YTop)))
        {
            if (polygon->IsShadowMask)
                RenderShadowMaskScanline(gpu.GPU3D, rp, y);
            else
                RenderPolygonScanline(gpu, rp, y);
        }
    }
}

u32 SoftRenderer::CalculateFogDensity(const GPU3D& gpu3d, u32 pixeladdr) const
{
    u32 z = DepthBuffer[pixeladdr];
    u32 densityid, densityfrac;

    if (z < gpu3d.RenderFogOffset)
    {
        densityid = 0;
        densityfrac = 0;
    }
    else
    {
        // technically: Z difference is shifted right by two, then shifted left by fog shift
        // then bit 0-16 are the fractional part and bit 17-31 are the density index
        // on hardware, the final value can overflow the 32-bit range with a shift big enough,
        // causing fog to 'wrap around' and accidentally apply to larger Z ranges

        z -= gpu3d.RenderFogOffset;
        z = (z >> 2) << gpu3d.RenderFogShift;

        densityid = z >> 17;
        if (densityid >= 32)
        {
            densityid = 32;
            densityfrac = 0;
        }
        else
            densityfrac = z & 0x1FFFF;
    }

    // checkme (may be too precise?)
    u32 density =
        ((gpu3d.RenderFogDensityTable[densityid] * (0x20000-densityfrac)) +
         (gpu3d.RenderFogDensityTable[densityid+1] * densityfrac)) >> 17;
    if (density >= 127) density = 128;

    return density;
}

void SoftRenderer::ScanlineFinalPass(const GPU3D& gpu3d, s32 y)
{
    const u32 dispCnt = gpu3d.RenderDispCnt;
    if (!(dispCnt & ((1<<5)|(1<<7)|(1<<4))))
        return;

    if (dispCnt & (1<<5))
    {
        // edge marking
        // only applied to topmost pixels

        for (int x = 0; x < 256; x++)
        {
            u32 pixeladdr = FirstPixelOffset + (y*ScanlineWidth) + x;

            u32 attr = AttrBuffer[pixeladdr];
            if (!(attr & 0xF)) continue;

            u32 polyid = attr >> 24; // opaque polygon IDs are used for edgemarking
            u32 z = DepthBuffer[pixeladdr];

            if (((polyid != (AttrBuffer[pixeladdr-1] >> 24)) && (z < DepthBuffer[pixeladdr-1])) ||
                ((polyid != (AttrBuffer[pixeladdr+1] >> 24)) && (z < DepthBuffer[pixeladdr+1])) ||
                ((polyid != (AttrBuffer[pixeladdr-ScanlineWidth] >> 24)) && (z < DepthBuffer[pixeladdr-ScanlineWidth])) ||
                ((polyid != (AttrBuffer[pixeladdr+ScanlineWidth] >> 24)) && (z < DepthBuffer[pixeladdr+ScanlineWidth])))
            {
                u16 edgecolor = gpu3d.RenderEdgeTable[polyid >> 3];
                u32 edgeR = (edgecolor << 1) & 0x3E; if (edgeR) edgeR++;
                u32 edgeG = (edgecolor >> 4) & 0x3E; if (edgeG) edgeG++;
                u32 edgeB = (edgecolor >> 9) & 0x3E; if (edgeB) edgeB++;

                ColorBuffer[pixeladdr] = edgeR | (edgeG << 8) | (edgeB << 16) | (ColorBuffer[pixeladdr] & 0xFF000000);

                // break antialiasing coverage (checkme)
                AttrBuffer[pixeladdr] = (AttrBuffer[pixeladdr] & 0xFFFFE0FF) | 0x00001000;
            }
        }
    }

    if (gpu3d.RenderDispCnt & (1<<7))
    {
        // fog

        // hardware testing shows that the fog step is 0x80000>>SHIFT
        // basically, the depth values used in GBAtek need to be
        // multiplied by 0x200 to match Z-buffer values

        // fog is applied to the topmost two pixels, which is required for
        // proper antialiasing

        // TODO: check the 'fog alpha glitch with small Z' GBAtek talks about

        bool fogcolor = !(gpu3d.RenderDispCnt & (1<<6));

        u32 fogR = (gpu3d.RenderFogColor << 1) & 0x3E; if (fogR) fogR++;
        u32 fogG = (gpu3d.RenderFogColor >> 4) & 0x3E; if (fogG) fogG++;
        u32 fogB = (gpu3d.RenderFogColor >> 9) & 0x3E; if (fogB) fogB++;
        u32 fogA = (gpu3d.RenderFogColor >> 16) & 0x1F;

        for (int x = 0; x < 256; x++)
        {
            u32 pixeladdr = FirstPixelOffset + (y*ScanlineWidth) + x;
            u32 density, srccolor, srcR, srcG, srcB, srcA;

            u32 attr = AttrBuffer[pixeladdr];
            if (attr & (1<<15))
            {
                density = CalculateFogDensity(gpu3d, pixeladdr);

                srccolor = ColorBuffer[pixeladdr];
                srcR = srccolor & 0x3F;
                srcG = (srccolor >> 8) & 0x3F;
                srcB = (srccolor >> 16) & 0x3F;
                srcA = (srccolor >> 24) & 0x1F;

                if (fogcolor)
                {
                    srcR = ((fogR * density) + (srcR * (128-density))) >> 7;
                    srcG = ((fogG * density) + (srcG * (128-density))) >> 7;
                    srcB = ((fogB * density) + (srcB * (128-density))) >> 7;
                }

                srcA = ((fogA * density) + (srcA * (128-density))) >> 7;

                ColorBuffer[pixeladdr] = srcR | (srcG << 8) | (srcB << 16) | (srcA << 24);
            }

            // fog for lower pixel
            // TODO: make this code nicer, but avoid using a loop

            if (!(attr & 0xF)) continue;
            pixeladdr += BufferSize;

            attr = AttrBuffer[pixeladdr];
            if (!(attr & (1<<15))) continue;

            density = CalculateFogDensity(gpu3d, pixeladdr);

            srccolor = ColorBuffer[pixeladdr];
            srcR = srccolor & 0x3F;
            srcG = (srccolor >> 8) & 0x3F;
            srcB = (srccolor >> 16) & 0x3F;
            srcA = (srccolor >> 24) & 0x1F;

            if (fogcolor)
            {
                srcR = ((fogR * density) + (srcR * (128-density))) >> 7;
                srcG = ((fogG * density) + (srcG * (128-density))) >> 7;
                srcB = ((fogB * density) + (srcB * (128-density))) >> 7;
            }

            srcA = ((fogA * density) + (srcA * (128-density))) >> 7;

            ColorBuffer[pixeladdr] = srcR | (srcG << 8) | (srcB << 16) | (srcA << 24);
        }
    }

    if (gpu3d.RenderDispCnt & (1<<4))
    {
        // anti-aliasing

        // edges were flagged and their coverages calculated during rendering
        // this is where such edge pixels are blended with the pixels underneath

        for (int x = 0; x < 256; x++)
        {
            u32 pixeladdr = FirstPixelOffset + (y*ScanlineWidth) + x;

            u32 attr = AttrBuffer[pixeladdr];
            if (!(attr & 0xF)) continue;

            u32 coverage = (attr >> 8) & 0x1F;
            if (coverage == 0x1F) continue;

            if (coverage == 0)
            {
                ColorBuffer[pixeladdr] = ColorBuffer[pixeladdr+BufferSize];
                continue;
            }

            u32 topcolor = ColorBuffer[pixeladdr];
            u32 topR = topcolor & 0x3F;
            u32 topG = (topcolor >> 8) & 0x3F;
            u32 topB = (topcolor >> 16) & 0x3F;
            u32 topA = (topcolor >> 24) & 0x1F;

            u32 botcolor = ColorBuffer[pixeladdr+BufferSize];
            u32 botR = botcolor & 0x3F;
            u32 botG = (botcolor >> 8) & 0x3F;
            u32 botB = (botcolor >> 16) & 0x3F;
            u32 botA = (botcolor >> 24) & 0x1F;

            coverage++;

            // only blend color if the bottom pixel isn't fully transparent
            if (botA > 0)
            {
                topR = ((topR * coverage) + (botR * (32-coverage))) >> 5;
                topG = ((topG * coverage) + (botG * (32-coverage))) >> 5;
                topB = ((topB * coverage) + (botB * (32-coverage))) >> 5;
            }

            // alpha is always blended
            topA = ((topA * coverage) + (botA * (32-coverage))) >> 5;

            ColorBuffer[pixeladdr] = topR | (topG << 8) | (topB << 16) | (topA << 24);
        }
    }
}

void SoftRenderer::ClearBuffers(const GPU& gpu)
{
    u32 clearz = ((gpu.GPU3D.RenderClearAttr2 & 0x7FFF) * 0x200) + 0x1FF;
    u32 polyid = gpu.GPU3D.RenderClearAttr1 & 0x3F000000; // this sets the opaque polygonID

    // fill top and bottom screen borders for edge marking
    std::fill_n(&ColorBuffer[0], ScanlineWidth, 0u);
    std::fill_n(&DepthBuffer[0], ScanlineWidth, clearz);
    std::fill_n(&AttrBuffer[0], ScanlineWidth, polyid);

    std::fill_n(&ColorBuffer[ScanlineWidth * 193], ScanlineWidth, 0u);
    std::fill_n(&DepthBuffer[ScanlineWidth * 193], ScanlineWidth, clearz);
    std::fill_n(&AttrBuffer[ScanlineWidth * 193], ScanlineWidth, polyid);

    // clear the screen (when clear-bitmap is not used, scanlines 0..191 are cleared
    // just-in-time in RenderPolygons so RenderScanline(0) starts immediately and stays hot in L1 cache)

    if (gpu.GPU3D.RenderDispCnt & (1<<14))
    {
        for (int x = ScanlineWidth; x < ScanlineWidth*193; x+=ScanlineWidth)
        {
            ColorBuffer[x] = 0;
            DepthBuffer[x] = clearz;
            AttrBuffer[x] = polyid;
            ColorBuffer[x+257] = 0;
            DepthBuffer[x+257] = clearz;
            AttrBuffer[x+257] = polyid;
        }

        u8 xoff = (gpu.GPU3D.RenderClearAttr2 >> 16) & 0xFF;
        u8 yoff = (gpu.GPU3D.RenderClearAttr2 >> 24) & 0xFF;

        for (int y = 0; y < ScanlineWidth*192; y+=ScanlineWidth)
        {
            for (int x = 0; x < 256; x++)
            {
                u16 val2 = gpu.ReadVRAMFlat_Texture<u16>(0x40000 + (yoff << 9) + (xoff << 1));
                u16 val3 = gpu.ReadVRAMFlat_Texture<u16>(0x60000 + (yoff << 9) + (xoff << 1));

                // TODO: confirm color conversion
                u32 r = (val2 << 1) & 0x3E; if (r) r++;
                u32 g = (val2 >> 4) & 0x3E; if (g) g++;
                u32 b = (val2 >> 9) & 0x3E; if (b) b++;
                u32 a = (val2 & 0x8000) ? 0x1F000000 : 0;
                u32 color = r | (g << 8) | (b << 16) | a;

                u32 z = ((val3 & 0x7FFF) * 0x200) + 0x1FF;

                u32 pixeladdr = FirstPixelOffset + y + x;
                ColorBuffer[pixeladdr] = color;
                DepthBuffer[pixeladdr] = z;
                AttrBuffer[pixeladdr] = polyid | (val3 & 0x8000);

                xoff++;
            }

            yoff++;
        }
    }
}

static inline void FillWords256(u32* dst, u32 val) noexcept
{
#ifdef __ARM_NEON
    const uint32x4_t v = vdupq_n_u32(val);
    for (int i = 0; i < 256; i += 16)
    {
        vst1q_u32(dst + i, v);
        vst1q_u32(dst + i + 4, v);
        vst1q_u32(dst + i + 8, v);
        vst1q_u32(dst + i + 12, v);
    }
#else
    std::fill_n(dst, 256, val);
#endif
}

void SoftRenderer::RenderPolygons(const GPU& gpu, bool threaded, Polygon** polygons, int npolys)
{
    SoftRendererExt& ext = GetSoftExt(this);
    ext.texCache.frameCounter++;
    ext.texCache.FlushDirty();
    const bool texEnabled = (gpu.GPU3D.RenderDispCnt & (1 << 0)) != 0;

    int stripCounts[PolygonStripCount] {};
    for (int i = 0; i < npolys; i++)
    {
        Polygon* polygon = polygons[i];
        if (polygon->Degenerate) continue;
        const s32 top = std::max<s32>(0, polygon->YTop);
        const s32 last = polygon->YBottom == polygon->YTop ? polygon->YTop : polygon->YBottom - 1;
        const s32 bottom = std::min<s32>(191, last);
        if (bottom < top) continue;

        ext.polyTex[i] = (texEnabled && ((polygon->TexParam >> 26) & 0x7) != 0)
            ? ext.texCache.GetOrDecode(gpu, polygon->TexParam, polygon->TexPalette)
            : nullptr;

        SetupPolygon(&PolygonList[i], polygon);
        // Keep game submission order within each strip for translucent pixels and shadows.
        for (int strip = top / PolygonStripRows; strip <= bottom / PolygonStripRows; strip++)
            PolygonStrips[strip][stripCounts[strip]++] = i;
    }

    const bool jitClear = !(gpu.GPU3D.RenderDispCnt & (1<<14));
    const u32 clearz = ((gpu.GPU3D.RenderClearAttr2 & 0x7FFF) * 0x200) + 0x1FF;
    const u32 borderPolyId = gpu.GPU3D.RenderClearAttr1 & 0x3F000000;
    u32 clearColor = 0, clearPolyId = borderPolyId;
    if (jitClear)
    {
        u32 r = (gpu.GPU3D.RenderClearAttr1 << 1) & 0x3E; if (r) r++;
        u32 g = (gpu.GPU3D.RenderClearAttr1 >> 4) & 0x3E; if (g) g++;
        u32 b = (gpu.GPU3D.RenderClearAttr1 >> 9) & 0x3E; if (b) b++;
        u32 a = (gpu.GPU3D.RenderClearAttr1 >> 16) & 0x1F;
        clearColor = r | (g << 8) | (b << 16) | (a << 24);
        clearPolyId |= (gpu.GPU3D.RenderClearAttr1 & 0x8000);
    }
    auto clearScanline = [&](s32 y) {
        if (!jitClear) return;
        const u32 rowBase = (u32)(y + 1) * ScanlineWidth;
        ColorBuffer[rowBase] = 0;
        DepthBuffer[rowBase] = clearz;
        AttrBuffer[rowBase] = borderPolyId;
        FillWords256(&ColorBuffer[rowBase + 1], clearColor);
        FillWords256(&DepthBuffer[rowBase + 1], clearz);
        FillWords256(&AttrBuffer[rowBase + 1], clearPolyId);
        ColorBuffer[rowBase + 257] = 0;
        DepthBuffer[rowBase + 257] = clearz;
        AttrBuffer[rowBase + 257] = borderPolyId;
    };

#ifdef __vita__
    // Run DS SoftRenderer across Core 1 (3D, prio 96) + Core 3 (3D w1, prio 96) + Core 0
    // cooperative strip-stealing in VCount144() (zero Core 2 priority inversion!).
    // Split any non-empty 3D frame (npolys >= 1) across all 3 cores so even full-screen
    // low-poly battle wipes/swirls parallelize cleanly.
    int activeExtra = (threaded && VitaPlatform::HasCore3() && npolys >= 1) ? 1 : 0;
#else
    int activeExtra = (threaded && npolys >= 16) ? ((npolys >= 64) ? 2 : 1) : 0;
#endif

    if (activeExtra == 0)
    {
        tls_workerStencil = nullptr;
        tls_workerPrevShadowMask = nullptr;
        tls_workerPolyBase = nullptr;

        clearScanline(0);
        RenderScanline(gpu, 0, PolygonStrips[0], stripCounts[0]);

        for (s32 y = 1; y < 192; y++)
        {
            clearScanline(y);
            const int strip = y / PolygonStripRows;
            RenderScanline(gpu, y, PolygonStrips[strip], stripCounts[strip]);
            ScanlineFinalPass(gpu.GPU3D, y-1);

            if (threaded)
                PublishScanline(y);
        }

        ScanlineFinalPass(gpu.GPU3D, 191);

        if (threaded)
            PublishScanline(192);
        return;
    }

    ext.frameEpoch++;
    if (ext.frameEpoch == 0)
    {
        ext.frameEpoch = 1;
        for (auto& ws : ext.workerScratch)
            if (ws) ws->polyEpoch.fill(0);
    }
    ext.owner = this;
    ext.curGpu = &gpu;
    ext.curThreaded = threaded;
    ext.curJitClear = jitClear;
    ext.curEdgeMark = (gpu.GPU3D.RenderDispCnt & (1 << 5)) != 0;
    ext.curClearZ = clearz;
    ext.curBorderPolyId = borderPolyId;
    ext.curClearColor = clearColor;
    ext.curClearPolyId = clearPolyId;
    memcpy(ext.curStripCounts, stripCounts, sizeof(stripCounts));
    ext.nextStrip.store(0, std::memory_order_relaxed);
    ext.finishedMask.store(0, std::memory_order_relaxed);
    ext.publishedStrips.store(0, std::memory_order_relaxed);
    ext.publishLock.clear(std::memory_order_relaxed);
    for (int s = 0; s < PolygonStripCount; s++)
    {
        ext.stripRendered[s].store(0, std::memory_order_relaxed);
        ext.finalClaimed[s].store(0, std::memory_order_relaxed);
    }

    auto ensureScratch = [&](int idx) {
        if (!ext.workerScratch[idx])
        {
            ext.workerScratch[idx] = std::make_unique<SoftWorkerScratch>();
            ext.workerScratch[idx]->polyListBytes.resize(2048 * sizeof(RendererPolygon));
        }
    };
    for (int w = 0; w <= activeExtra; w++)
        ensureScratch(w);
    ensureScratch(SoftRendererExt::kCoopWorkerIdx);

    auto workerLoopFn = [](SoftRenderer* self, SoftRendererExt& ext, int workerIdx) {
        SoftWorkerScratch& ws = *ext.workerScratch[workerIdx];
        RendererPolygon* wPolys = reinterpret_cast<RendererPolygon*>(ws.polyListBytes.data());
        tls_workerStencil = ws.stencilBuffer;
        tls_workerPrevShadowMask = &ws.prevIsShadowMask;
        tls_workerPolyBase = wPolys;

        const GPU& g = *ext.curGpu;
        const u32 epoch = ext.frameEpoch;
        const bool edgeMark = ext.curEdgeMark;

        auto advancePublish = [&](int doneStrip) {
            ext.finishedMask.fetch_or(1u << (u32)doneStrip, std::memory_order_seq_cst);
            if (!ext.curThreaded) return;
            while (!ext.publishLock.test_and_set(std::memory_order_acquire))
            {
                int p = ext.publishedStrips.load(std::memory_order_relaxed);
                const u32 mask = ext.finishedMask.load(std::memory_order_acquire);
                while (p < PolygonStripCount && (mask & (1u << (u32)p)))
                    p++;
                if (p > ext.publishedStrips.load(std::memory_order_relaxed))
                {
                    ext.publishedStrips.store(p, std::memory_order_relaxed);
                    self->PublishScanline(p * PolygonStripRows);
                }
                ext.publishLock.clear(std::memory_order_release);
                const int curP = ext.publishedStrips.load(std::memory_order_relaxed);
                if (curP >= PolygonStripCount || !(ext.finishedMask.load(std::memory_order_seq_cst) & (1u << (u32)curP)))
                    break;
            }
        };

        auto tryFinalizeStrip = [&](int t) {
            if (t < 0 || t >= PolygonStripCount) return;
            if (!ext.stripRendered[t].load(std::memory_order_acquire)) return;
            if (t > 0 && !ext.stripRendered[t - 1].load(std::memory_order_acquire)) return;
            if (t + 1 < PolygonStripCount && !ext.stripRendered[t + 1].load(std::memory_order_acquire)) return;
            if (ext.finalClaimed[t].exchange(1, std::memory_order_acq_rel) != 0) return;

            const s32 fy0 = t * PolygonStripRows;
            const s32 fy1 = std::min<s32>(191, fy0 + PolygonStripRows - 1);
            for (s32 fy = fy0; fy <= fy1; fy++)
                self->ScanlineFinalPass(g.GPU3D, fy);
            advancePublish(t);
        };

        for (;;)
        {
            const int s = ext.nextStrip.fetch_add(1, std::memory_order_relaxed);
            if (s >= PolygonStripCount) break;

            const s32 y0 = s * PolygonStripRows;
            const s32 y1 = std::min<s32>(191, y0 + PolygonStripRows - 1);
            const int count = ext.curStripCounts[s];
            const u16* stripPolys = self->PolygonStrips[s];

            for (int i = 0; i < count; i++)
            {
                const u16 pIdx = stripPolys[i];
                Polygon* poly = self->PolygonList[pIdx].PolyData;
                const s32 pStart = std::max<s32>(0, poly->YTop);
                if (ws.polyEpoch[pIdx] != epoch || ws.polyNextY[pIdx] > y0 || ws.polyNextY[pIdx] < pStart)
                {
                    wPolys[pIdx] = self->PolygonList[pIdx];
                    ws.polyEpoch[pIdx] = epoch;
                    ws.polyNextY[pIdx] = (s16)pStart;
                }
                s32 curY = ws.polyNextY[pIdx];
                if (curY < y0)
                {
                    RendererPolygon* rp = &wPolys[pIdx];
                    u32 polyalpha = (poly->Attr >> 16) & 0x1F;
                    if (polyalpha == 0) polyalpha = 31;
                    if (!(poly->IsShadowMask && polyalpha <= g.GPU3D.RenderAlphaRef))
                    {
                        for (s32 yy = curY; yy < y0; yy++)
                        {
                            if (poly->YTop != poly->YBottom)
                            {
                                if (yy >= poly->Vertices[rp->NextVL]->FinalPosition[1] && rp->CurVL != poly->VBottom)
                                    self->SetupPolygonLeftEdge(rp, yy);
                                if (yy >= poly->Vertices[rp->NextVR]->FinalPosition[1] && rp->CurVR != poly->VBottom)
                                    self->SetupPolygonRightEdge(rp, yy);
                            }
                            rp->XL = rp->SlopeL.Step();
                            rp->XR = rp->SlopeR.Step();
                        }
                    }
                    ws.polyNextY[pIdx] = (s16)y0;
                }
            }

            ws.prevIsShadowMask = false;
            for (s32 y = y0; y <= y1; y++)
            {
                if (ext.curJitClear)
                {
                    const u32 rowBase = (u32)(y + 1) * ScanlineWidth;
                    self->ColorBuffer[rowBase] = 0;
                    self->DepthBuffer[rowBase] = ext.curClearZ;
                    self->AttrBuffer[rowBase] = ext.curBorderPolyId;
                    FillWords256(&self->ColorBuffer[rowBase + 1], ext.curClearColor);
                    FillWords256(&self->DepthBuffer[rowBase + 1], ext.curClearZ);
                    FillWords256(&self->AttrBuffer[rowBase + 1], ext.curClearPolyId);
                    self->ColorBuffer[rowBase + 257] = 0;
                    self->DepthBuffer[rowBase + 257] = ext.curClearZ;
                    self->AttrBuffer[rowBase + 257] = ext.curBorderPolyId;
                }

                for (int i = 0; i < count; i++)
                {
                    const u16 pIdx = stripPolys[i];
                    RendererPolygon* rp = &wPolys[pIdx];
                    Polygon* poly = rp->PolyData;
                    if (y >= poly->YTop && (y < poly->YBottom || (y == poly->YTop && poly->YBottom == poly->YTop)))
                    {
                        if (poly->IsShadowMask)
                            self->RenderShadowMaskScanline(g.GPU3D, rp, y);
                        else
                            self->RenderPolygonScanline(g, rp, y);
                        ws.polyNextY[pIdx] = (s16)(y + 1);
                    }
                }

                if (!edgeMark)
                    self->ScanlineFinalPass(g.GPU3D, y);
            }

            if (!edgeMark)
            {
                advancePublish(s);
            }
            else
            {
                ext.stripRendered[s].store(1, std::memory_order_seq_cst);
                tryFinalizeStrip(s - 1);
                tryFinalizeStrip(s);
                tryFinalizeStrip(s + 1);
            }
        }

        tls_workerStencil = nullptr;
        tls_workerPrevShadowMask = nullptr;
        tls_workerPolyBase = nullptr;
    };

    ext.runWorkerFn = workerLoopFn;
    ext.coopActive.store(1, std::memory_order_seq_cst);
    ext.coopStage.store(2, std::memory_order_seq_cst);

    for (int k = 0; k < activeExtra; k++)
    {
        if (!ext.extraThreads[k])
        {
            ext.semaWorkerStart[k] = Platform::Semaphore_Create();
            ext.semaWorkerDone[k] = Platform::Semaphore_Create();
            ext.stopExtraWorkers.store(false, std::memory_order_relaxed);
            ext.extraThreads[k] = Platform::Thread_Create([&ext, k]() {
                SsrHelperThreadStart(k == 0 ? 4 : 8);
                for (;;)
                {
                    Platform::Semaphore_Wait(ext.semaWorkerStart[k]);
                    if (ext.stopExtraWorkers.load(std::memory_order_acquire))
                        return;
                    SsrNoteCore(true);
                    if (ext.runWorkerFn)
                        ext.runWorkerFn(ext.owner, ext, k + 1);
                    Platform::Semaphore_Post(ext.semaWorkerDone[k]);
                }
            });
        }
        Platform::Semaphore_Post(ext.semaWorkerStart[k]);
    }

    workerLoopFn(this, ext, 0);

    for (int k = 0; k < activeExtra; k++)
        Platform::Semaphore_Wait(ext.semaWorkerDone[k]);

    // Close cooperative strip-stealing window and ensure Core 0 finishes any stolen strip
    // before publishing completion or letting the next frame overwrite strip state.
    ext.coopActive.store(0, std::memory_order_seq_cst);
    ext.coopStage.store(0, std::memory_order_seq_cst);
    while (ext.coopHelpers.load(std::memory_order_seq_cst) != 0)
    {
    }

    if (threaded)
        PublishScanline(192);
}

void SoftRenderer::VCount144(GPU& gpu)
{
    if (RenderThreadRunning.load(std::memory_order_relaxed) && !gpu.GPU3D.AbortFrame)
    {
#ifdef __vita__
        VitaDiag::stage.store(9, std::memory_order_relaxed); // waiting for 3D frame
        const uint64_t w0 = SsrStats().Wait3DNs.load(std::memory_order_relaxed);
#endif
        {
            SsrWaitTimer t(SsrStats().Wait3DNs);
            SoftRendererExt& ext = GetSoftExt(this);
            // If Core 1 is still finishing ClearBuffers/GetOrDecode setup (coopStage == 1),
            // yield briefly until strip-stealing opens (coopStage == 2) or finishes (0) so
            // Core 0 never sleeps through the entire frame while Core 1 & Core 3 rasterize.
            int spins = 0;
            while (ext.coopStage.load(std::memory_order_acquire) == 1 && spins < 200)
            {
                spins++;
#ifdef __vita__
                sceKernelDelayThread(100);
#else
                std::this_thread::yield();
#endif
            }
            if (ext.coopActive.load(std::memory_order_acquire) != 0)
            {
                ext.coopHelpers.fetch_add(1, std::memory_order_seq_cst);
                if (ext.coopActive.load(std::memory_order_seq_cst) != 0 &&
                    ext.nextStrip.load(std::memory_order_relaxed) < PolygonStripCount &&
                    ext.runWorkerFn)
                {
                    ext.runWorkerFn(this, ext, SoftRendererExt::kCoopWorkerIdx);
                }
                ext.coopHelpers.fetch_sub(1, std::memory_order_seq_cst);
            }
            Platform::Semaphore_Wait(Sema_RenderDone);
        }
#ifdef __vita__
        const uint64_t wMs = (SsrStats().Wait3DNs.load(std::memory_order_relaxed) - w0) / 1000000ull;
        static int slow3dLogs = 0;
        if (wMs >= 15 && slow3dLogs < 10 && (rc_wide_replaces_ds3d || gpu.GPU3D.WideSkipDSGeom || gpu.GPU3D.WideSkippedLastFrame))
        {
            slow3dLogs++;
            fprintf(stderr, "[vita-3d-wait] %llums npolys=%d rcWide=%d ws=%d wsLast=%d cap=%u bld=%04x/%u disp=%08x\n",
                (unsigned long long)wMs, ThreadNumPolygons, (int)rc_wide_replaces_ds3d,
                (int)gpu.GPU3D.WideSkipDSGeom, (int)gpu.GPU3D.WideSkippedLastFrame,
                (unsigned)((gpu.GPU2D_A.CaptureCnt >> 31) & 1u), (unsigned)gpu.GPU2D_A.BlendCnt,
                (unsigned)gpu.GPU2D_A.EVB, (unsigned)gpu.GPU2D_A.DispCnt);
        }
        VitaDiag::stage.store(4, std::memory_order_relaxed);
#endif
    }
}

void SoftRenderer::RenderFrame(GPU& gpu)
{
    auto textureDirty = gpu.VRAMDirty_Texture.DeriveState(gpu.VRAMMap_Texture, gpu);
    auto texPalDirty = gpu.VRAMDirty_TexPal.DeriveState(gpu.VRAMMap_TexPal, gpu);

    bool textureChanged = gpu.MakeVRAMFlat_TextureCoherent(textureDirty);
    bool texPalChanged = gpu.MakeVRAMFlat_TexPalCoherent(texPalDirty);
    GetSoftExt(this).texCache.AccumulateDirty(textureDirty, textureChanged, texPalDirty, texPalChanged);
#ifdef __vita__
    if ((textureChanged || texPalChanged) && VitaGLWide::IsEnabled())
        VitaGLWide::NoteTexChanges(textureDirty.Data, texPalDirty.Data);
#endif

    FrameIdentical = !(textureChanged || texPalChanged) && gpu.GPU3D.RenderFrameIdentical;
    bool wideSkip = false;
    {
        // ssrecomp: a picture nobody will see (rc_3d_render_skip) is not drawn: the last one stays,
        // as for a frame identical to the last. Not while the game captures the picture or shows
        // main memory, which reads it. The next picture that is drawn is then drawn in full,
        // identical to the skipped one or not.
        static const SoftRenderer* skipped = nullptr; // (whose last picture was not drawn)
        if (gpu.GPU3D.WideSkippedLastFrame)
        {
            wideSkip = true;
        }
#ifdef __vita__
        else if (rc_wide_replaces_ds3d &&
                 (!VitaGLWide::IsEnabled() || (Wide.Owner == &gpu.GPU3D && !rc_wide_render_skip && Wide.FrontVitaGL)) &&
                 gpu.GPU3D.RenderNumPolygons > 0)
#else
        else if (rc_wide_replaces_ds3d && gpu.GPU3D.RenderNumPolygons > 0)
#endif
        {
            const u16 blendCnt = gpu.GPU2D_A.BlendCnt;
#ifdef __vita__
            bool blendWith3D = (((blendCnt >> 6) & 3u) == 1u) && (
                (((blendCnt & 0x0001u) != 0u) && ((blendCnt & 0x3E00u) != 0u) && (gpu.GPU2D_A.EVB > 0) && (gpu.GPU2D_A.EVA < 16)) ||
                (rc_wide_3d_transparent && ((blendCnt & 0x0100u) != 0u) && ((blendCnt & 0x001Eu) != 0u) && (gpu.GPU2D_A.EVB > 0)));
            if (!blendWith3D && rc_wide_3d_transparent)
            {
                const auto& engA = gpu.GPU2D_A;
                const u32 dispA = engA.DispCnt;
                const u32 clearAlpha = (gpu.GPU3D.RenderClearAttr1 >> 16) & 0x1Fu;
                if ((gpu.GPU3D.RenderDispCnt & (1u << 14)) || (clearAlpha != 0u && clearAlpha != 31u))
                    blendWith3D = true;
                else if (dispA & 0xE000u)
                {
                    if (((dispA & (1u << 13)) && !(engA.WinCnt[0] & 1u)) ||
                        ((dispA & (1u << 14)) && !(engA.WinCnt[1] & 1u)) ||
                        ((dispA & (1u << 15)) && !(engA.WinCnt[3] & 1u)) ||
                        !(engA.WinCnt[2] & 1u))
                        blendWith3D = true;
                }
            }
#else
            const bool blendWith3D = (((blendCnt >> 6) & 3u) == 1u) && (
                (((blendCnt & 0x0100u) != 0u) && ((blendCnt & 0x001Eu) != 0u) && (gpu.GPU2D_A.EVB > 0)) ||
                (((blendCnt & 0x0001u) != 0u) && ((blendCnt & 0x3E00u) != 0u) && (gpu.GPU2D_A.EVB > 0) && (gpu.GPU2D_A.EVA < 16)));
#endif
            wideSkip = !blendWith3D;
        }
        const bool skip = (rc_3d_render_skip || rc_top_hidden_skip_3d || wideSkip) && !(gpu.GPU2D_A.CaptureCnt & (1u << 31)) && ((gpu.GPU2D_A.DispCnt >> 16) & 3) != 3;
        if (skip) FrameIdentical = true;
        else if (skipped == this) FrameIdentical = false;
        if (skip) skipped = this;
        else if (skipped == this) skipped = nullptr;
    }

    SoftRendererExt& ext = GetSoftExt(this);
    auto updateSkippedColorBuf = [&]() {
        if (wideSkip && !rc_3d_render_skip && (gpu.GPU3D.RenderNumPolygons > 0 || gpu.GPU3D.WideSkippedLastFrame))
        {
            if (rc_wide_3d_transparent)
            {
                if (!ext.colorBufZero)
                {
                    memset(&ColorBuffer[0], 0, BufferSize * sizeof(u32));
                    ext.colorBufZero = true;
                    ext.colorBufSentinel = false;
                }
                rc_3d_const_fill_mode.store(1, std::memory_order_release);
            }
            else if (!ext.colorBufSentinel ||
                     (ColorBuffer[FirstPixelOffset] >> 24) == 0 ||
                     (ColorBuffer[96 * ScanlineWidth + FirstPixelOffset + 128] >> 24) == 0 ||
                     (ColorBuffer[191 * ScanlineWidth + FirstPixelOffset + 255] >> 24) == 0)
            {
                std::fill_n(&ColorBuffer[0], BufferSize, 0x1F010101u);
                ext.colorBufSentinel = true;
                ext.colorBufZero = false;
                rc_3d_const_fill_mode.store(2, std::memory_order_release);
            }
            else
            {
                rc_3d_const_fill_mode.store(2, std::memory_order_release);
            }
            rc_ds3d_in_colorbuf = false;
        }
        else if (!wideSkip || (!gpu.GPU3D.RenderNumPolygons && !gpu.GPU3D.WideSkippedLastFrame))
        {
            rc_3d_const_fill_mode.store(0, std::memory_order_release);
            rc_ds3d_in_colorbuf = !(ext.colorBufZero || ext.colorBufSentinel);
        }
    };
    if (RenderThreadRunning.load(std::memory_order_relaxed))
    {
        if (FrameIdentical && !RenderThreadRendering.load(std::memory_order_acquire) &&
            ScanlineDone.load(std::memory_order_acquire) >= 192)
        {
            updateSkippedColorBuf();
            WaitingForLine.store(-1, std::memory_order_release);
            ScanlineDone.store(192, std::memory_order_release);
            Platform::Semaphore_Post(Sema_RenderDone);
            return;
        }
        ext.colorBufZero = false;
        ext.colorBufSentinel = false;
        rc_3d_const_fill_mode.store(0, std::memory_order_release);
        rc_ds3d_in_colorbuf = true;
        ThreadNumPolygons = (int)gpu.GPU3D.RenderNumPolygons;
        memcpy(ThreadPolygons, &gpu.GPU3D.RenderPolygonRAM[0], ThreadNumPolygons * sizeof(Polygon*));
        ScanlineDone.store(0, std::memory_order_release);
        WaitingForLine.store(-1, std::memory_order_release);
        ext.coopStage.store(FrameIdentical ? 0 : 1, std::memory_order_release);
        // "Render thread, you're up! Get moving."
        Platform::Semaphore_Post(Sema_RenderStart);
    }
    else if (!FrameIdentical)
    {
        ext.colorBufZero = false;
        ext.colorBufSentinel = false;
        rc_3d_const_fill_mode.store(0, std::memory_order_release);
        rc_ds3d_in_colorbuf = true;
        ClearBuffers(gpu);
        RenderPolygons(gpu, false, &gpu.GPU3D.RenderPolygonRAM[0], gpu.GPU3D.RenderNumPolygons);
    }
    else
    {
        updateSkippedColorBuf();
    }
}

void SoftRenderer::ConsumeWideDirtyMasks(bool& outTexDirty, u64 outTex[16], bool& outPalDirty, u64 outPal[4], u64& outEpoch) const noexcept
{
    SoftTexCache& cache = GetSoftExt(const_cast<SoftRenderer*>(this)).texCache;
    outEpoch = cache.wideEpoch;
    outTexDirty = cache.wideHasTex;
    outPalDirty = cache.wideHasPal;
    if (cache.wideHasTex)
    {
        memcpy(outTex, cache.widePendingTex, sizeof(cache.widePendingTex));
        memset(cache.widePendingTex, 0, sizeof(cache.widePendingTex));
        cache.wideHasTex = false;
    }
    if (cache.wideHasPal)
    {
        memcpy(outPal, cache.widePendingPal, sizeof(cache.widePendingPal));
        memset(cache.widePendingPal, 0, sizeof(cache.widePendingPal));
        cache.wideHasPal = false;
    }
}

void SoftRenderer::RestartFrame(GPU& gpu)
{
    SetupRenderThread(gpu);
    EnableRenderThread();
}

void SoftRenderer::RenderThreadFunc(GPU& gpu)
{
#if defined(__ANDROID__) && defined(OGLRENDERER_ENABLED)
    SsrKeepThreadOffSmallCores(); // ssrecomp
#endif
    for (;;)
    {
        // Wait for a notice from the main thread to start rendering (or to stop entirely).
        Platform::Semaphore_Wait(Sema_RenderStart);
        if (!RenderThreadRunning) return;

        // Protect the GPU state from the main thread.
        // Some melonDS frontends (though not ours)
        // will repeatedly save or load states;
        // if they do so while the render thread is busy here,
        // the ensuing race conditions may cause a crash
        // (since some of the GPU state includes pointers).
        RenderThreadRendering = true;
        SsrNoteCore(true);
        if (FrameIdentical)
        { // If no rendering is needed, just say we're done.
            GetSoftExt(this).coopStage.store(0, std::memory_order_release);
            PublishScanline(192);
        }
        else
        {
            ClearBuffers(gpu);
            RenderPolygons(gpu, true, ThreadPolygons, ThreadNumPolygons);
            GetSoftExt(this).coopStage.store(0, std::memory_order_release);
        }

        // Tell the main thread that we're done rendering
        // and that it's safe to access the GPU state again.
        Platform::Semaphore_Post(Sema_RenderDone);

        RenderThreadRendering = false;
    }
}

u32* SoftRenderer::GetLine(int line)
{
    if (RenderThreadRunning.load(std::memory_order_relaxed))
    {
        if (line < 192 && ScanlineDone.load(std::memory_order_acquire) <= line)
        {
#ifdef __vita__
            VitaDiag::detail.store((uint32_t)line, std::memory_order_relaxed);
            VitaDiag::stage.store(8, std::memory_order_relaxed); // waiting for 3D line
#endif
            // Wait in 24-scanline batches so Core 0 and Core 1 do not ping-pong the kernel
            // semaphore 192 times per frame on 3D scenes like the Title Screen.
            SsrWaitTimer t(SsrStats().Wait3DNs);
            const int waitTarget = std::min(191, line + 23);
            while (ScanlineDone.load(std::memory_order_acquire) <= line)
            {
                WaitingForLine.store(waitTarget, std::memory_order_seq_cst);
                if (ScanlineDone.load(std::memory_order_seq_cst) > waitTarget)
                {
                    if (WaitingForLine.exchange(-1, std::memory_order_acq_rel) >= 0)
                        break;
                    Platform::Semaphore_Wait(Sema_ScanlineCount);
                    break;
                }
                Platform::Semaphore_Wait(Sema_ScanlineCount);
            }
#ifdef __vita__
            VitaDiag::stage.store(4, std::memory_order_relaxed);
#endif
        }
    }

    return &ColorBuffer[(line * ScanlineWidth) + FirstPixelOffset];
}

}
