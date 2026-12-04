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

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include "GPU2D_Soft.h"
#include "GPU.h"
#include "GPU3D.h"
#include "Platform.h"
#include "SsrProf.h" // ssrecomp
#include "SsrThreads.h"
#ifdef __vita__
#include "NDS.h"
#include <cstdio>
#include <psp2/kernel/processmgr.h>
extern bool rc_skip_sub2d;
extern bool rc_wide_replaces_ds3d;
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

// ssrecomp: layers (bit 0-3 BG0-BG3, bit 4 sprites) the frontend asks not to be drawn, per 2D engine.
// Display only; the emulated registers are not touched.
unsigned rc_hide_layers[2] = { 0, 0 };
extern std::atomic<uint8_t> rc_3d_const_fill_mode; // GPU3D_Soft.cpp: 0=var, 1=zero, 2=sentinel

namespace melonDS
{
namespace GPU2D
{

namespace
{
struct EngineThreadScratch
{
    Unit* CurUnit = nullptr;
    u32* _3DLine = nullptr;
    u8* CurBGXMosaicTable = nullptr;
    alignas(16) u32 BGOBJLine[256 * 3]{};
    alignas(8) u8 WindowMask[256]{};
    alignas(16) u32 Scrolled3DLine[256]{};
    const u8* ActivePal = nullptr;
    const u8* ActiveOAM = nullptr;
    bool LineHasLayer = false;
    bool WindowMaskAllFF = false;
};

thread_local EngineThreadScratch tEngineScratch;
thread_local bool tInPpuWorker = false;
} // namespace

#define CurUnit (tEngineScratch.CurUnit)
#define BGOBJLine (tEngineScratch.BGOBJLine)
#define _3DLine (tEngineScratch._3DLine)
#define WindowMask (tEngineScratch.WindowMask)
#define CurBGXMosaicTable (tEngineScratch.CurBGXMosaicTable)

#ifdef __vita__
namespace
{
std::atomic<u64> PpuSampleUs[2]{};
u32 PpuSampleFrame = ~0u;

class PpuSample
{
public:
    PpuSample(const melonDS::GPU& gpu, u32 engine, u32 line, bool sprites)
        : Gpu(gpu), Engine(engine), Line(line), Sprites(sprites),
          Active(!tInPpuWorker && ((gpu.NDS.NumFrames & 127u) == 0))
    {
        if (!Active) return;
        if (PpuSampleFrame != gpu.NDS.NumFrames)
        {
            PpuSampleFrame = gpu.NDS.NumFrames;
            PpuSampleUs[0].store(0, std::memory_order_relaxed);
            PpuSampleUs[1].store(0, std::memory_order_relaxed);
        }
        StartUs = sceKernelGetProcessTimeLow();
    }
    ~PpuSample()
    {
        if (!Active) return;
        const u32 dt = sceKernelGetProcessTimeLow() - StartUs;
        PpuSampleUs[Engine].fetch_add(dt, std::memory_order_relaxed);
        if (Engine == (rc_skip_sub2d ? 0u : 1u) && Line == 191 && !Sprites)
            fprintf(stderr, "[vita-ppu] frame=%u A=%.2f B=%.2f ms (A includes 3D wait) dispA=%08x dispB=%08x capture=%08x\n",
                PpuSampleFrame, PpuSampleUs[0].load(std::memory_order_relaxed) / 1e3,
                PpuSampleUs[1].load(std::memory_order_relaxed) / 1e3,
                Gpu.GPU2D_A.DispCnt, Gpu.GPU2D_B.DispCnt, Gpu.GPU2D_A.CaptureCnt);
    }
private:
    const melonDS::GPU& Gpu;
    u32 Engine, Line;
    bool Sprites, Active;
    u32 StartUs = 0;
};
}
#endif

static inline __attribute__((always_inline)) u32 ColorBlend4Fast(u32 val1, u32 val2, u32 eva, u32 evb) noexcept
{
    if (eva + evb <= 16)
    {
        const u32 rb = (((val1 & 0x3F003Fu) * eva + (val2 & 0x3F003Fu) * evb + 0x080008u) >> 4) & 0x3F003Fu;
        const u32 g  = (((val1 & 0x003F00u) * eva + (val2 & 0x003F00u) * evb + 0x000800u) >> 4) & 0x003F00u;
        return rb | g | 0xFF000000u;
    }
    u32 r =  (((val1 & 0x00003F) * eva) + ((val2 & 0x00003F) * evb) + 0x000008) >> 4;
    u32 g = ((((val1 & 0x003F00) * eva) + ((val2 & 0x003F00) * evb) + 0x000800) >> 4) & 0x007F00;
    u32 b = ((((val1 & 0x3F0000) * eva) + ((val2 & 0x3F0000) * evb) + 0x080000) >> 4) & 0x7F0000;
    if (r > 0x00003F) r = 0x00003F;
    if (g > 0x003F00) g = 0x003F00;
    if (b > 0x3F0000) b = 0x3F0000;
    return r | g | b | 0xFF000000;
}

// ssrecomp: inlined into the per-pixel loops that call it.
inline __attribute__((always_inline)) u32 SoftRenderer::ColorComposite(int i, u32 val1, u32 val2) const
{
    u32 flag1 = val1 >> 24;
    u32 blendCnt = CurUnit->BlendCnt;

    if (!(flag1 & 0xC0))
    {
        if (!(blendCnt & flag1) || !(WindowMask[i] & 0x20))
            return val1;

        u32 coloreffect = (blendCnt >> 6) & 0x3;
        if (coloreffect == 1)
        {
            u32 flag2 = val2 >> 24;
            u32 target2 = (flag2 & 0x80) ? 0x1000u : ((flag2 & 0x40) ? 0x0100u : (flag2 << 8));
            if (blendCnt & target2)
            {
#ifdef __vita__
                if (CurUnit->Num == 0 && ::rc_wide_replaces_ds3d && !rc_wide_3d_transparent &&
                    (flag1 & 0x0Eu) && (flag2 & 0x40u) && (blendCnt & 0x0100u) && (blendCnt & 0x001Eu) && CurUnit->EVB > 0)
                    return val1;
#endif
                return ColorBlend4Fast(val1, val2, CurUnit->EVA, CurUnit->EVB);
            }
            return val1;
        }
        if (coloreffect == 2) return ColorBrightnessUp(val1, CurUnit->EVY, 0x8);
        if (coloreffect == 3) return ColorBrightnessDown(val1, CurUnit->EVY, 0x7);
        return val1;
    }

    u32 coloreffect = 0;
    u32 eva = 0, evb = 0;
    u32 flag2 = val2 >> 24;

    u32 target2;
    if      (flag2 & 0x80) target2 = 0x1000;
    else if (flag2 & 0x40) target2 = 0x0100;
    else                   target2 = flag2 << 8;

    if ((flag1 & 0x80) && (blendCnt & target2))
    {
        // sprite blending
        coloreffect = 1;
        if (flag1 & 0x40)
        {
            eva = flag1 & 0x1F;
            evb = 16 - eva;
        }
        else
        {
            eva = CurUnit->EVA;
            evb = CurUnit->EVB;
        }
    }
    else if ((flag1 & 0x40) && (blendCnt & target2))
    {
        // 3D layer blending
        coloreffect = 4;
    }
    else
    {
        if      (flag1 & 0x80) flag1 = 0x10;
        else if (flag1 & 0x40) flag1 = 0x01;

        if ((blendCnt & flag1) && (WindowMask[i] & 0x20))
        {
            coloreffect = (blendCnt >> 6) & 0x3;

            if (coloreffect == 1)
            {
                if (blendCnt & target2)
                {
                    eva = CurUnit->EVA;
                    evb = CurUnit->EVB;
                }
                else
                    coloreffect = 0;
            }
        }
    }

    switch (coloreffect)
    {
    case 0: return val1;
    case 1:
#ifdef __vita__
        if (CurUnit->Num == 0 && ::rc_wide_replaces_ds3d && !rc_wide_3d_transparent &&
            (((blendCnt >> 6) & 3u) == 1u) && (flag2 & 0x40u) && (blendCnt & 0x0100u) &&
            (blendCnt & 0x001Eu) && !(flag1 & 0x40u) &&
            (((flag1 & 0x80u) ? 0x10u : (flag1 & 0x0Eu)) & blendCnt) && evb > 0)
            return val1;
#endif
        return ColorBlend4Fast(val1, val2, eva, evb);
    case 2: return ColorBrightnessUp(val1, CurUnit->EVY, 0x8);
    case 3: return ColorBrightnessDown(val1, CurUnit->EVY, 0x7);
    case 4: return ColorBlend5(val1, val2);
    }

    return val1;
}

#ifdef __vita__
int rc_edge_unit = 0;
#endif

void SoftRenderer::RecordEdges(u32 line)
{
    // The 6 bits per channel of a layer pixel as the finished line has them (see the end of
    // DrawScanline).
    auto toXRGB = [](u32 v) -> u32 {
        u32 r = (v << 18) & 0xFC0000, g = (v << 2) & 0xFC00, b = (v >> 14) & 0xFC;
        u32 c = r | g | b;
        return c | ((c & 0xC0C0C0) >> 6);
    };
    const u32 blendCnt = CurUnit->BlendCnt;
    for (int side = 0; side < 2; side++)
    {
        int i = side ? 255 : 0;
        const int dir = side ? -1 : 1;
        {
            // The outermost column is the 3D world alone, with a flat 2D layer from the next
            // column in (a background scrolled by one pixel: the sky of the Fly animation):
            // the 2D layer is what the view continues beside the screen. (See MergedEdgeColumn.)
            auto is3D = [&](int x) { return (BGOBJLine[x] >> 24 & 0xC0) == 0x40; };
            bool inner = is3D(i) && !is3D(i + dir);
            for (int k = 2; k < 9 && inner; k++)
                inner = (BGOBJLine[i + dir * k] >> 24) == (BGOBJLine[i + dir] >> 24);
            if (inner) i += dir;
        }
        const u32 val1 = BGOBJLine[i], val2 = BGOBJLine[256 + i];
        const u32 flag1 = val1 >> 24, flag2 = val2 >> 24;
        u32 eva = 16, evb = 0; // shows as it is
        if ((flag1 & 0xC0) == 0x40)
            eva = 0, evb = 16; // the 3D layer is on top
        else if ((flag2 & 0xC0) == 0x40)
        {
            // Over a 3D pixel: blended with it? The same choice as ColorComposite's.
            if ((flag1 & 0x80) && (blendCnt & 0x0100))
            {
                // A semi-transparent sprite.
                if (flag1 & 0x40) eva = flag1 & 0x1F, evb = 16 - eva;
                else eva = CurUnit->EVA, evb = CurUnit->EVB;
            }
            else
            {
                const u32 target1 = (flag1 & 0x80) ? 0x10 : flag1;
                if ((blendCnt & target1) && (WindowMask[i] & 0x20) && ((blendCnt >> 6) & 3) == 1 && (blendCnt & 0x0100))
                    eva = CurUnit->EVA, evb = CurUnit->EVB;
            }
        }
        // The colour as the screen shows it: with the brightening or darkening of the colour
        // effects where it applies (as ColorComposite), then the master brightness (as the end
        // of DrawScanline). Fades to black or white are made with either; without them the
        // continuation beside the screen stayed bright while the screen went dark (the message
        // box's border lines at the end of a battle).
        u32 shown = val1;
        if (eva == 16 && evb == 0 && (flag1 & 0xC0) != 0x40)
        {
            const u32 target1 = (flag1 & 0x80) ? 0x10 : flag1;
            if ((blendCnt & target1) && (WindowMask[i] & 0x20))
            {
                const u32 effect = (blendCnt >> 6) & 3;
                if (effect == 2) shown = ColorBrightnessUp(val1, CurUnit->EVY, 0x8);
                else if (effect == 3) shown = ColorBrightnessDown(val1, CurUnit->EVY, 0x7);
            }
        }
        const u32 master = CurUnit->MasterBrightness;
        const u32 factor = std::min<u32>(master & 0x1F, 16);
        if ((master >> 14) == 1) shown = ColorBrightnessUp(shown, factor, 0x0);
        else if ((master >> 14) == 2) shown = ColorBrightnessDown(shown, factor, 0xF);
        EdgeColour[CurUnit->Num][line * 2 + side] = toXRGB(shown);
        EdgeBlend[CurUnit->Num][line * 2 + side] = (u16)(eva | evb << 8);
        bool flat = true;
        for (int k = 1; k < 8 && flat; k++)
        {
            const u32 v = BGOBJLine[i + dir * k];
            flat = (v & 0x3F3F3F) == (val1 & 0x3F3F3F) && (v >> 24) == flag1;
        }
        // A bitmap background: where the game shows a captured picture of the screen
        // (BG2 or BG3 as an extended bitmap, or BG2 in the large-bitmap mode).
        const u32 mode = CurUnit->DispCnt & 7;
        const bool bitmap = (flag1 & 0xC0) == 0 &&
            (((flag1 & 0x04) && ((mode == 5 && (CurUnit->BGCnt[2] & 0x80)) || mode == 6)) ||
             ((flag1 & 0x08) && mode >= 3 && mode <= 5 && (CurUnit->BGCnt[3] & 0x80)));
        EdgeFlat[CurUnit->Num][line * 2 + side] = (flat ? 1 : 0) | (bitmap ? 2 : 0);
    }
}

// ssrecomp: most lines of a frame come out the same as in the frame before (a menu on the
// bottom screen, the overworld standing still). A line is drawn again only if something it
// is made from changed: the engine's registers, the sprite pixels of the line (drawn
// beforehand by DrawSprites), the 3D line, or any of its VRAM or palette (CacheEpoch counts
// those changes). Otherwise the finished line is copied from the last time.
namespace
{
constexpr size_t kMaxUnitRegsBytes = 256;
constexpr s32 kBgRefSentinel = 0x70000000;

inline size_t UnitRegsLen(const Unit* u) noexcept
{
    const u8* a = (const u8*)&u->DispCnt;
    const u8* b = (const u8*)(&u->MasterBrightness + 1);
    return (size_t)(b - a);
}

inline u32 ExpandColor16(u16 color) noexcept
{
    return ((u32)(color & 0x001F) << 1) |
           ((u32)(color & 0x03E0) << 4) |
           ((u32)(color & 0x7C00) << 7);
}

inline void PpuCpuRelax() noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__arm__) || defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

struct LocalPpuProfScope
{
    bool Active;
    explicit LocalPpuProfScope(SsrProf::Part p) : Active(!tInPpuWorker && SsrProf::On)
    {
        if (Active) SsrProf::Enter(p);
    }
    ~LocalPpuProfScope()
    {
        if (Active) SsrProf::Leave();
    }
};

struct LineCache
{
    u32 spriteRevision = 0, epoch = 0, hide = 0;
    s32 refStep[4]{};
    u32 endWin0Active = 0, endWin1Active = 0;
    u32* lastDst = nullptr;
    u32* prevDst = nullptr;
    u8 has3D = 0; // 0=none, 1=variable (compare CacheInput3D), 2=const-zero, 3=const-sentinel
    u8 valid = 0;
};

struct SpriteCache
{
    u32 revision = 0, epoch = 0, dispCnt = 0, mosaicY = 0;
    array2d<u16, 4, 2> priorityRange{};
    bool valid = false, hasObj = false, hasWin = false;
};

struct ActiveOamEntry
{
    u8 sprnum;
    u8 y0;
    u8 height;
    u8 prio;
};

struct LineRegSnap
{
    alignas(8) u8 Regs[kMaxUnitRegsBytes]{};
    u32* Dst = nullptr;
    u16 RenderXPos = 0;
    bool Enabled = false;
    bool RegsCopied = true;
    u8 HasNewRefMask = 0;
    s32 NewRef[4]{};
    u32 PalSlot = 0;
    u32 OamSlot = 0;
};

struct PpuAsyncState
{
    static constexpr u32 kSnapRingSize = 64u;
    static constexpr u32 kSnapRingMask = kSnapRingSize - 1u;

    SoftRenderer* Owner = nullptr;
    melonDS::GPU* Gpu = nullptr;
    Unit WorkerUnit[2];

    Platform::Thread* Worker[2]{nullptr, nullptr};
    Platform::Semaphore* WakeSema[2]{nullptr, nullptr};
    Platform::Semaphore* DoneSema[2]{nullptr, nullptr};

    std::atomic<int> PublishedLine[2]{-1, -1};
    std::atomic<int> CompletedLine[2]{-1, -1};
    std::atomic<u64> FrameGen[2]{0, 0};
    std::atomic<u32> WorkerWaiting[2]{0, 0};
    std::atomic<u32> DrainWaiting[2]{0, 0};
    std::atomic<bool> Shutdown{false};

    int last3DReader = -1;
    bool FrameAsync[2]{false, false};
    u32 SnapBgVramSeq[2]{0, 0};
    u32 SnapObjVramSeq[2]{0, 0};
    u32 SnapPalSeq[2]{0, 0};
    u32 SnapOamSeq[2]{0, 0};
    u32 SnapRegSeq[2]{0, 0};
    u32 LastBgVramSeq[2]{0, 0};
    u32 LastObjVramSeq[2]{0, 0};
    u32 LastPalSeq[2]{0, 0};
    u32 LastOamSeq[2]{0, 0};
    u8 PendingBgRefMask[2]{0, 0};

    // Pass 22: 16-slot Palette & OAM snapshot rings eliminate mid-frame WaitPpuWorkerLine stalls
    // on Core 0 (battle lcd.hbl 2.8-5.2 ms) when HBlank IRQs/DMAs update Engine A palette or OAM.
    u32 PalWriteIdx[2]{0, 0};
    u32 OamWriteIdx[2]{0, 0};
    std::atomic<u32> WorkerPalReadIdx[2]{0, 0};
    std::atomic<u32> WorkerOamReadIdx[2]{0, 0};
    u32 PalRingSeq[2][kSnapRingSize]{};
    u32 OamRingSeq[2][kSnapRingSize]{};
    alignas(8) u8 PalRing[2][kSnapRingSize][0x400]{};
    alignas(8) u8 OamRing[2][kSnapRingSize][0x400]{};

    LineRegSnap LineSnaps[2][192]{};

    // Per-instance caches (multi-instance safe)
    LineCache Cache[2][192]{};
    u32 CacheInput3D[192][256]{};
    alignas(8) u8 CacheUnitRegs[2][192][kMaxUnitRegsBytes]{};
    u32 CacheEpoch[2]{1, 1};
    alignas(8) u8 LastPalBytes[2][0x400]{};
    alignas(8) u8 LastOamBytes[2][0x400]{};
    u32 CurSpriteRevision[2]{0, 0};
    u32 NextSpriteRevision[2]{0, 0};

    SpriteCache SpriteLines[2][192]{};
    u32 SpriteEpoch[2]{1, 1};
    u32 SpriteObjPool[2][192][256]{};
    u8 SpriteWinPool[2][192][256]{};
    int PendingSpriteCacheLine[2]{-1, -1};

    alignas(16) u32 BgPal32[2][256]{};
    alignas(16) u32 ObjPal32[2][256]{};
    bool Pal32Valid[2]{false, false};

    ActiveOamEntry ActiveSprites[2][128]{};
    int NumActiveSprites[2]{0, 0};
    bool ActiveSpritesValid[2]{false, false};

    PpuAsyncState(SoftRenderer* owner, melonDS::GPU& gpu)
        : Owner(owner), Gpu(&gpu), WorkerUnit{Unit(0, gpu), Unit(1, gpu)}
    {
    }
};

constexpr int kMaxPpuSlots = 16;
struct PpuSlot
{
    std::atomic<const SoftRenderer*> Ptr{nullptr};
    PpuAsyncState* State = nullptr;
};

std::mutex gPpuSlotMtx;
PpuSlot gPpuSlots[kMaxPpuSlots];
thread_local PpuAsyncState* tCurPpuState = nullptr;

inline PpuAsyncState* GetPpuState(const SoftRenderer* r) noexcept
{
    if (tCurPpuState && tCurPpuState->Owner == r)
        return tCurPpuState;
    if (gPpuSlots[0].Ptr.load(std::memory_order_acquire) == r)
        return (tCurPpuState = gPpuSlots[0].State);
    for (int i = 1; i < kMaxPpuSlots; i++)
    {
        if (gPpuSlots[i].Ptr.load(std::memory_order_acquire) == r)
            return (tCurPpuState = gPpuSlots[i].State);
    }
    return nullptr;
}

inline bool PpuForceSync() noexcept
{
    static const bool sForce = []() {
        const char* v = std::getenv("SSR_2D_SYNC");
        return v && v[0] == '1';
    }();
    return sForce;
}

inline void RefreshPal32(PpuAsyncState* st, u32 num, const u8* palBytes) noexcept
{
    const u16* bg = (const u16*)palBytes;
    const u16* obj = (const u16*)(palBytes + 0x200);
    u32* bg32 = st->BgPal32[num];
    u32* obj32 = st->ObjPal32[num];
    for (int i = 0; i < 256; i++)
    {
        bg32[i] = ExpandColor16(bg[i]);
        obj32[i] = ExpandColor16(obj[i]);
    }
    st->Pal32Valid[num] = true;
}

inline void RebuildActiveSprites(PpuAsyncState* st, u32 num, const u8* oamBytes) noexcept
{
    static const u8 kSpriteHeight[16] = {
        8, 8, 16, 8,
        16, 8, 32, 8,
        32, 16, 32, 8,
        64, 32, 64, 8
    };
    const u16* oam = (const u16*)oamBytes;
    int count = 0;
    ActiveOamEntry* out = st->ActiveSprites[num];
    for (int sprnum = 127; sprnum >= 0; sprnum--)
    {
        const u16* attrib = &oam[sprnum * 4];
        if ((attrib[0] & 0x0300) == 0x0200)
            continue;
        u32 height = kSpriteHeight[(attrib[0] >> 14) | ((attrib[1] & 0xC000) >> 12)];
        if ((attrib[0] & 0x0300) == 0x0300)
            height <<= 1;
        out[count++] = ActiveOamEntry{
            (u8)sprnum,
            (u8)(attrib[0] & 0xFF),
            (u8)height,
            (u8)((attrib[2] >> 10) & 0x3)
        };
    }
    st->NumActiveSprites[num] = count;
    st->ActiveSpritesValid[num] = true;
}

inline void SyncEngineBgVramAndPal(PpuAsyncState* st, melonDS::GPU& gpu, u32 num, const u8* palSrc) noexcept
{
    if (num == 0)
    {
        if (st->LastBgVramSeq[0] != melonDS::rc_vram2d_bg_seq[0])
        {
            auto bgDirty = gpu.VRAMDirty_ABG.DeriveState(gpu.VRAMMap_ABG, gpu);
            bool changed = gpu.MakeVRAMFlat_ABGCoherent(bgDirty);
            auto bgExtPalDirty = gpu.VRAMDirty_ABGExtPal.DeriveState(gpu.VRAMMap_ABGExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_ABGExtPalCoherent(bgExtPalDirty);
            auto objExtPalDirty = gpu.VRAMDirty_AOBJExtPal.DeriveState(&gpu.VRAMMap_AOBJExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_AOBJExtPalCoherent(objExtPalDirty);
            st->LastBgVramSeq[0] = melonDS::rc_vram2d_bg_seq[0];
            if (changed) st->CacheEpoch[0]++;
        }
    }
    else
    {
        if (st->LastBgVramSeq[1] != melonDS::rc_vram2d_bg_seq[1])
        {
            auto bgDirty = gpu.VRAMDirty_BBG.DeriveState(gpu.VRAMMap_BBG, gpu);
            bool changed = gpu.MakeVRAMFlat_BBGCoherent(bgDirty);
            auto bgExtPalDirty = gpu.VRAMDirty_BBGExtPal.DeriveState(gpu.VRAMMap_BBGExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_BBGExtPalCoherent(bgExtPalDirty);
            auto objExtPalDirty = gpu.VRAMDirty_BOBJExtPal.DeriveState(&gpu.VRAMMap_BOBJExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_BOBJExtPalCoherent(objExtPalDirty);
            st->LastBgVramSeq[1] = melonDS::rc_vram2d_bg_seq[1];
            if (changed) st->CacheEpoch[1]++;
        }
    }
    if (st->LastPalSeq[num] != gpu.PalSeq[num] || !st->Pal32Valid[num])
    {
        st->LastPalSeq[num] = gpu.PalSeq[num];
        if (!st->Pal32Valid[num] || memcmp(st->LastPalBytes[num], palSrc, 0x400) != 0)
        {
            memcpy(st->LastPalBytes[num], palSrc, 0x400);
            RefreshPal32(st, num, palSrc);
            st->CacheEpoch[num]++;
        }
    }
}

inline void SyncEngineObjVramAndOam(PpuAsyncState* st, melonDS::GPU& gpu, u32 num, const u8* oamSrc) noexcept
{
    bool changed = false;
    if (st->LastObjVramSeq[num] != melonDS::rc_vram2d_obj_seq[num])
    {
        if (num == 0)
        {
            auto objDirty = gpu.VRAMDirty_AOBJ.DeriveState(gpu.VRAMMap_AOBJ, gpu);
            changed = gpu.MakeVRAMFlat_AOBJCoherent(objDirty);
        }
        else
        {
            auto objDirty = gpu.VRAMDirty_BOBJ.DeriveState(gpu.VRAMMap_BOBJ, gpu);
            changed = gpu.MakeVRAMFlat_BOBJCoherent(objDirty);
        }
        st->LastObjVramSeq[num] = melonDS::rc_vram2d_obj_seq[num];
    }
    if (st->LastOamSeq[num] != gpu.OamSeq[num] || !st->ActiveSpritesValid[num])
    {
        st->LastOamSeq[num] = gpu.OamSeq[num];
        if (!st->ActiveSpritesValid[num] || memcmp(st->LastOamBytes[num], oamSrc, 0x400) != 0)
        {
            memcpy(st->LastOamBytes[num], oamSrc, 0x400);
            RebuildActiveSprites(st, num, oamSrc);
            changed = true;
        }
    }
    if (changed)
        st->SpriteEpoch[num]++;
}

inline void InvalidateLineCache(PpuAsyncState* st) noexcept
{
    if (!st) return;
    for (int e = 0; e < 2; e++)
    {
        for (int l = 0; l < 192; l++)
        {
            st->Cache[e][l].valid = 0;
            st->Cache[e][l].lastDst = nullptr;
            st->Cache[e][l].prevDst = nullptr;
        }
    }
}

} // namespace

SoftRenderer::SoftRenderer(melonDS::GPU& gpu)
    : Renderer2D(), GPU(gpu)
{
    // mosaic table is initialized at compile-time
    PpuAsyncState* st = new PpuAsyncState(this, gpu);
    {
        std::lock_guard<std::mutex> lk(gPpuSlotMtx);
        for (int i = 0; i < kMaxPpuSlots; i++)
        {
            if (gPpuSlots[i].Ptr.load(std::memory_order_relaxed) == nullptr)
            {
                gPpuSlots[i].State = st;
                gPpuSlots[i].Ptr.store(this, std::memory_order_release);
                tCurPpuState = st;
                st = nullptr;
                break;
            }
        }
    }
    delete st;
}

void SoftRenderer::DrawScanline(u32 line, Unit* unit)
{
#ifdef __vita__
    PpuSample sample(GPU, unit->Num, line, false);
#endif
    CurUnit = unit;
    PpuAsyncState* st = GetPpuState(this);
    const u32 num = CurUnit->Num;

    int stride = GPU.GPU3D.IsRendererAccelerated() ? (256*3 + 1) : 256;
    u32* dst;

    int n3dline = line;
    if (tInPpuWorker)
    {
        dst = st->LineSnaps[num][line].Dst;
        tEngineScratch.ActivePal = st->PalRing[num][st->LineSnaps[num][line].PalSlot & PpuAsyncState::kSnapRingMask];
    }
    else
    {
        line = GPU.VCount;
        dst = &Framebuffer[num][stride * line];
        tEngineScratch.ActivePal = &GPU.Palette[num ? 0x400 : 0];
        SyncEngineBgVramAndPal(st, GPU, num, tEngineScratch.ActivePal);
    }

    bool forceblank = false;

    // scanlines that end up outside of the GPU drawing range
    // (as a result of writing to VCount) are filled white
    if (line > 192) forceblank = true;

    // GPU B can be completely disabled by POWCNT1
    // oddly that's not the case for GPU A
    if (CurUnit->Num && !CurUnit->Enabled) forceblank = true;

    if (line == 0 && CurUnit->CaptureCnt & (1 << 31) && !forceblank)
        CurUnit->CaptureLatch = true;

    if (CurUnit->Num == 0)
    {
        if (!GPU.GPU3D.IsRendererAccelerated())
        {
            if ((CurUnit->DispCnt & 0x8) || CurUnit->CaptureLatch)
            {
                if (tInPpuWorker)
                {
                    u32* rawline = GPU.GPU3D.GetCurrentRenderer().GetLine(n3dline);
                    const u16 rx = st->LineSnaps[0][line].RenderXPos;
                    if (rx == 0)
                    {
                        _3DLine = rawline;
                    }
                    else
                    {
                        u32* sc = tEngineScratch.Scrolled3DLine;
                        if (rx & 0x100)
                        {
                            int i = 0, j = rx;
                            for (; j < 512; i++, j++) sc[i] = 0;
                            for (j = 0; i < 256; i++, j++) sc[i] = rawline[j];
                        }
                        else
                        {
                            int i = 0, j = rx;
                            for (; j < 256; i++, j++) sc[i] = rawline[j];
                            for (; i < 256; i++) sc[i] = 0;
                        }
                        _3DLine = sc;
                    }
                }
                else
                {
                    LocalPpuProfScope prof(SsrProf::Wait3D); // ssrecomp
                    _3DLine = GPU.GPU3D.GetLine(n3dline);
                }
            }
            else
            {
                _3DLine = nullptr;
            }
        }
        else if (CurUnit->CaptureLatch && (((CurUnit->CaptureCnt >> 29) & 0x3) != 1))
        {
            _3DLine = GPU.GPU3D.GetLine(n3dline);
            //GPU3D::GLRenderer::PrepareCaptureFrame();
        }
    }

    if (forceblank)
    {
        for (int i = 0; i < 256; i++)
            dst[i] = 0xFFFFFFFF;

        if (GPU.GPU3D.IsRendererAccelerated())
        {
            dst[256*3] = 0;
        }
        if (st && line < 192)
            st->Cache[num][line].valid = 0;
        return;
    }

    u32 dispmode = CurUnit->DispCnt >> 16;
    dispmode &= (CurUnit->Num ? 0x1 : 0x3);

    LineCache* cache = nullptr;
    if (st && line < 192 && (u32)n3dline == line && dispmode == 1 && !CurUnit->CaptureLatch && !GPU.GPU3D.IsRendererAccelerated())
    {
        cache = &st->Cache[num][line];
#ifdef __vita__
        const u32 hideAndEdge = rc_hide_layers[num] | ((rc_edge_unit == (int)num) ? 0x80000000u : 0u);
#else
        const u32 hideAndEdge = rc_hide_layers[num];
#endif
        const bool with3D = num == 0 && (CurUnit->DispCnt & 0x8) && _3DLine;
        u8 mode3D = 0;
        if (with3D)
        {
            const uint8_t cm = rc_3d_const_fill_mode.load(std::memory_order_acquire);
            const u16 rx = tInPpuWorker ? st->LineSnaps[0][line].RenderXPos : GPU.GPU3D.GetRenderXPos();
            if (cm == 1u)
                mode3D = 2u; // all-zero stays all-zero even when scrolled
            else if (cm == 2u && rx == 0u)
                mode3D = 3u; // constant 0x1F010101 across all 256 pixels
            else
                mode3D = 1u;
        }
        if (cache->valid && cache->epoch == st->CacheEpoch[num] && cache->hide == hideAndEdge &&
            cache->spriteRevision == st->CurSpriteRevision[num] && cache->has3D == mode3D &&
            memcmp(st->CacheUnitRegs[num][line], &CurUnit->DispCnt, UnitRegsLen(CurUnit)) == 0 &&
            (mode3D != 1u || memcmp(st->CacheInput3D[line], _3DLine, sizeof(st->CacheInput3D[line])) == 0))
        {
            // What DrawScanline_BGOBJ changes besides the picture: the mosaic counter.
            if (CurUnit->BGMosaicY >= CurUnit->BGMosaicYMax)
            {
                CurUnit->BGMosaicY = 0;
                CurUnit->BGMosaicYMax = CurUnit->BGMosaicSize[1];
            }
            else
                CurUnit->BGMosaicY++;
            CurUnit->UpdateMosaicCounters(line);
            CurUnit->Win0Active = (CurUnit->Win0Active & ~0x2u) | (cache->endWin0Active & 0x2u);
            CurUnit->Win1Active = (CurUnit->Win1Active & ~0x2u) | (cache->endWin1Active & 0x2u);
            for (int k = 0; k < 2; k++)
            {
                CurUnit->BGXRefInternal[k] += cache->refStep[k];
                CurUnit->BGYRefInternal[k] += cache->refStep[2 + k];
            }
            if (cache->valid >= 2 && cache->prevDst == dst)
            {
                std::swap(cache->lastDst, cache->prevDst);
            }
            else if (cache->lastDst && cache->lastDst != dst)
            {
                memcpy(dst, cache->lastDst, 256 * sizeof(u32));
                cache->prevDst = cache->lastDst;
                cache->lastDst = dst;
                cache->valid = 2;
            }
            return;
        }
        cache->valid = 0;
        cache->epoch = st->CacheEpoch[num];
        cache->hide = hideAndEdge;
        cache->spriteRevision = st->CurSpriteRevision[num];
        cache->has3D = mode3D;
        memcpy(st->CacheUnitRegs[num][line], &CurUnit->DispCnt, UnitRegsLen(CurUnit));
        if (mode3D == 1u) memcpy(st->CacheInput3D[line], _3DLine, sizeof(st->CacheInput3D[line]));
    }

    // always render regular graphics
    const s32 refsBefore[4] = { CurUnit->BGXRefInternal[0], CurUnit->BGXRefInternal[1],
                                CurUnit->BGYRefInternal[0], CurUnit->BGYRefInternal[1] };
    DrawScanline_BGOBJ(line);
    if (cache)
    {
        cache->refStep[0] = CurUnit->BGXRefInternal[0] - refsBefore[0];
        cache->refStep[1] = CurUnit->BGXRefInternal[1] - refsBefore[1];
        cache->refStep[2] = CurUnit->BGYRefInternal[0] - refsBefore[2];
        cache->refStep[3] = CurUnit->BGYRefInternal[1] - refsBefore[3];
        cache->endWin0Active = CurUnit->Win0Active;
        cache->endWin1Active = CurUnit->Win1Active;
    }
    CurUnit->UpdateMosaicCounters(line);

    const u32* colorLine = dst;
    switch (dispmode)
    {
    case 0: // screen off
        {
            for (int i = 0; i < 256; i++)
                dst[i] = 0x003F3F3F;
        }
        break;

    case 1: // regular display
        {
            if (GPU.GPU3D.IsRendererAccelerated())
                memcpy(dst, BGOBJLine, sizeof(BGOBJLine));
            else
                colorLine = BGOBJLine;
        }
        break;

    case 2: // VRAM display
        {
            u32 vrambank = (CurUnit->DispCnt >> 18) & 0x3;
            if (GPU.VRAMMap_LCDC & (1<<vrambank))
            {
                u16* vram = (u16*)GPU.VRAM[vrambank];
                vram = &vram[line * 256];

                for (int i = 0; i < 256; i++)
                {
                    u16 color = vram[i];
                    u8 r = (color & 0x001F) << 1;
                    u8 g = (color & 0x03E0) >> 4;
                    u8 b = (color & 0x7C00) >> 9;

                    dst[i] = r | (g << 8) | (b << 16);
                }
            }
            else
            {
                for (int i = 0; i < 256; i++)
                {
                    dst[i] = 0;
                }
            }
        }
        break;

    case 3: // FIFO display
        {
            for (int i = 0; i < 256; i++)
            {
                u16 color = CurUnit->DispFIFOBuffer[i];
                u8 r = (color & 0x001F) << 1;
                u8 g = (color & 0x03E0) >> 4;
                u8 b = (color & 0x7C00) >> 9;

                dst[i] = r | (g << 8) | (b << 16);
            }
        }
        break;
    }

    // capture
    if ((CurUnit->Num == 0) && CurUnit->CaptureLatch)
    {
        u32 capwidth, capheight;
        switch ((CurUnit->CaptureCnt >> 20) & 0x3)
        {
        case 0: capwidth = 128; capheight = 128; break;
        case 1: capwidth = 256; capheight = 64;  break;
        case 2: capwidth = 256; capheight = 128; break;
        case 3: capwidth = 256; capheight = 192; break;
        }

        if (line < capheight)
            DoCapture(line, capwidth);
    }

    u32 masterBrightness = CurUnit->MasterBrightness;

    if (GPU.GPU3D.IsRendererAccelerated())
    {
        u32 xpos = GPU.GPU3D.GetRenderXPos();

        dst[256*3] = masterBrightness |
                     (CurUnit->DispCnt & 0x30000) |
                     (xpos << 24) | ((xpos & 0x100) << 15);
        return;
    }

    // master brightness
    if (dispmode != 0)
    {
        if ((masterBrightness >> 14) == 1)
        {
            // up
            u32 factor = masterBrightness & 0x1F;
            if (factor > 16) factor = 16;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            const uint8x16_t sixBits = vdupq_n_u8(0x3Fu);
            const uint8x8_t factor8 = vdup_n_u8((u8)factor);
            const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
            for (int i = 0; i < 256; i += 4)
            {
                const uint8x16_t src = vreinterpretq_u8_u32(vld1q_u32(&colorLine[i]));
                const uint8x16_t c = vandq_u8(src, sixBits);
                const uint8x16_t diff = vsubq_u8(sixBits, c);
                const uint16x8_t lo = vshrq_n_u16(vmull_u8(vget_low_u8(diff), factor8), 4);
                const uint16x8_t hi = vshrq_n_u16(vmull_u8(vget_high_u8(diff), factor8), 4);
                const uint8x16_t add = vcombine_u8(vmovn_u16(lo), vmovn_u16(hi));
                const uint8x16_t out = vaddq_u8(c, add);
                const uint8x16_t expanded = vorrq_u8(vshlq_n_u8(out, 2), vshrq_n_u8(out, 4));
                const uint32x4_t swapped = vreinterpretq_u32_u8(vrev32q_u8(expanded));
                vst1q_u32(&dst[i], vorrq_u32(vshrq_n_u32(swapped, 8), alpha));
            }
            if (cache) { cache->lastDst = dst; cache->prevDst = nullptr; cache->valid = 1; }
            return;
#else
            for (int i = 0; i < 256; i++)
            {
                dst[i] = ColorBrightnessUp(colorLine[i], factor, 0x0);
            }
            colorLine = dst;
#endif
        }
        else if ((masterBrightness >> 14) == 2)
        {
            // down
            u32 factor = masterBrightness & 0x1F;
            if (factor > 16) factor = 16;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            const uint8x16_t sixBits = vdupq_n_u8(0x3Fu);
            const uint8x8_t factor8 = vdup_n_u8((u8)factor);
            const uint16x8_t bias16 = vdupq_n_u16(0xFu);
            const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
            for (int i = 0; i < 256; i += 4)
            {
                const uint8x16_t src = vreinterpretq_u8_u32(vld1q_u32(&colorLine[i]));
                const uint8x16_t c = vandq_u8(src, sixBits);
                const uint16x8_t lo = vshrq_n_u16(vmlal_u8(bias16, vget_low_u8(c), factor8), 4);
                const uint16x8_t hi = vshrq_n_u16(vmlal_u8(bias16, vget_high_u8(c), factor8), 4);
                const uint8x16_t sub = vcombine_u8(vmovn_u16(lo), vmovn_u16(hi));
                const uint8x16_t out = vsubq_u8(c, sub);
                const uint8x16_t expanded = vorrq_u8(vshlq_n_u8(out, 2), vshrq_n_u8(out, 4));
                const uint32x4_t swapped = vreinterpretq_u32_u8(vrev32q_u8(expanded));
                vst1q_u32(&dst[i], vorrq_u32(vshrq_n_u32(swapped, 8), alpha));
            }
            if (cache) { cache->lastDst = dst; cache->prevDst = nullptr; cache->valid = 1; }
            return;
#else
            for (int i = 0; i < 256; i++)
            {
                dst[i] = ColorBrightnessDown(colorLine[i], factor, 0xF);
            }
            colorLine = dst;
#endif
        }
    }

    // convert to 32-bit BGRA
    // note: 32-bit RGBA would be more straightforward, but
    // BGRA seems to be more compatible (Direct2D soft, cairo...)
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    {
        const uint8x16_t sixBits = vdupq_n_u8(0x3F);
        const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
        for (int i = 0; i < 256; i += 4)
        {
            const uint8x16_t c = vandq_u8(vreinterpretq_u8_u32(vld1q_u32(&colorLine[i])), sixBits);
            const uint8x16_t expanded = vorrq_u8(vshlq_n_u8(c, 2), vshrq_n_u8(c, 4));
            const uint32x4_t swapped = vreinterpretq_u32_u8(vrev32q_u8(expanded));
            vst1q_u32(&dst[i], vorrq_u32(vshrq_n_u32(swapped, 8), alpha));
        }
    }
#else
    for (int i = 0; i < 256; i+=2)
    {
        u64 c = *(const u64*)&colorLine[i];

        u64 r = (c << 18) & 0xFC000000FC0000;
        u64 g = (c << 2) & 0xFC000000FC00;
        u64 b = (c >> 14) & 0xFC000000FC;
        c = r | g | b;

        *(u64*)&dst[i] = c | ((c & 0x00C0C0C000C0C0C0) >> 6) | 0xFF000000FF000000;
    }
#endif

    if (cache)
    {
        cache->lastDst = dst;
        cache->prevDst = nullptr;
        cache->valid = 1;
    }
}

void SoftRenderer::VBlankEnd(Unit* unitA, Unit* unitB)
{
#ifdef OGLRENDERER_ENABLED
    if (Renderer3D& renderer3d = GPU.GPU3D.GetCurrentRenderer(); renderer3d.Accelerated)
    {
        if ((unitA->CaptureCnt & (1<<31)) && (((unitA->CaptureCnt >> 29) & 0x3) != 1))
        {
            renderer3d.PrepareCaptureFrame();
        }
    }
#endif
}

void SoftRenderer::DoCapture(u32 line, u32 width)
{
    u32 captureCnt = CurUnit->CaptureCnt;
    u32 dstvram = (captureCnt >> 16) & 0x3;

    // TODO: confirm this
    // it should work like VRAM display mode, which requires VRAM to be mapped to LCDC
    if (!(GPU.VRAMMap_LCDC & (1<<dstvram)))
        return;

    u16* dst = (u16*)GPU.VRAM[dstvram];
    u32 dstaddr = (((captureCnt >> 18) & 0x3) << 14) + (line * width);

    // TODO: handle 3D in GPU3D::CurrentRenderer->Accelerated mode!!

    u32* srcA;
    if (captureCnt & (1<<24))
    {
        srcA = _3DLine;
    }
    else
    {
        srcA = BGOBJLine;
        if (GPU.GPU3D.IsRendererAccelerated())
        {
            // in GPU3D::CurrentRenderer->Accelerated mode, compositing is normally done on the GPU
            // but when doing display capture, we do need the composited output
            // so we do it here

            for (int i = 0; i < 256; i++)
            {
                u32 val1 = BGOBJLine[i];
                u32 val2 = BGOBJLine[256+i];
                u32 val3 = BGOBJLine[512+i];

                u32 compmode = (val3 >> 24) & 0xF;

                if (compmode == 4)
                {
                    // 3D on top, blending

                    u32 _3dval = _3DLine[i];
                    if ((_3dval >> 24) > 0)
                        val1 = ColorBlend5(_3dval, val1);
                    else
                        val1 = val2;
                }
                else if (compmode == 1)
                {
                    // 3D on bottom, blending

                    u32 _3dval = _3DLine[i];
                    if ((_3dval >> 24) > 0)
                    {
                        u32 eva = (val3 >> 8) & 0x1F;
                        u32 evb = (val3 >> 16) & 0x1F;

                        val1 = ColorBlend4(val1, _3dval, eva, evb);
                    }
                    else
                        val1 = val2;
                }
                else if (compmode <= 3)
                {
                    // 3D on top, normal/fade

                    u32 _3dval = _3DLine[i];
                    if ((_3dval >> 24) > 0)
                    {
                        u32 evy = (val3 >> 8) & 0x1F;

                        val1 = _3dval;
                        if      (compmode == 2) val1 = ColorBrightnessUp(val1, evy, 0x8);
                        else if (compmode == 3) val1 = ColorBrightnessDown(val1, evy, 0x7);
                    }
                    else
                        val1 = val2;
                }

                BGOBJLine[i] = val1;
            }
        }
    }

    u16* srcB = NULL;
    u32 srcBaddr = line * 256;

    if (captureCnt & (1<<25))
    {
        srcB = &CurUnit->DispFIFOBuffer[0];
        srcBaddr = 0;
    }
    else
    {
        u32 srcvram = (CurUnit->DispCnt >> 18) & 0x3;
        if (GPU.VRAMMap_LCDC & (1<<srcvram))
            srcB = (u16*)GPU.VRAM[srcvram];

        if (((CurUnit->DispCnt >> 16) & 0x3) != 2)
            srcBaddr += ((captureCnt >> 26) & 0x3) << 14;
    }

    dstaddr &= 0xFFFF;
    srcBaddr &= 0xFFFF;

    static_assert(VRAMDirtyGranularity == 512);
    GPU.VRAMDirty[dstvram][(dstaddr * 2) / VRAMDirtyGranularity] = true;

    switch ((captureCnt >> 29) & 0x3)
    {
    case 0: // source A
        {
            for (u32 i = 0; i < width; i++)
            {
                u32 val = srcA[i];

                // TODO: check what happens when alpha=0

                u32 r = (val >> 1) & 0x1F;
                u32 g = (val >> 9) & 0x1F;
                u32 b = (val >> 17) & 0x1F;
                u32 a = ((val >> 24) != 0) ? 0x8000 : 0;

                dst[dstaddr] = r | (g << 5) | (b << 10) | a;
                dstaddr = (dstaddr + 1) & 0xFFFF;
            }
        }
        break;

    case 1: // source B
        {
            if (srcB)
            {
                for (u32 i = 0; i < width; i++)
                {
                    dst[dstaddr] = srcB[srcBaddr];
                    srcBaddr = (srcBaddr + 1) & 0xFFFF;
                    dstaddr = (dstaddr + 1) & 0xFFFF;
                }
            }
            else
            {
                for (u32 i = 0; i < width; i++)
                {
                    dst[dstaddr] = 0;
                    dstaddr = (dstaddr + 1) & 0xFFFF;
                }
            }
        }
        break;

    case 2: // sources A+B
    case 3:
        {
            u32 eva = captureCnt & 0x1F;
            u32 evb = (captureCnt >> 8) & 0x1F;

            // checkme
            if (eva > 16) eva = 16;
            if (evb > 16) evb = 16;

            if (srcB)
            {
                for (u32 i = 0; i < width; i++)
                {
                    u32 val = srcA[i];

                    // TODO: check what happens when alpha=0

                    u32 rA = (val >> 1) & 0x1F;
                    u32 gA = (val >> 9) & 0x1F;
                    u32 bA = (val >> 17) & 0x1F;
                    u32 aA = ((val >> 24) != 0) ? 1 : 0;

                    val = srcB[srcBaddr];

                    u32 rB = val & 0x1F;
                    u32 gB = (val >> 5) & 0x1F;
                    u32 bB = (val >> 10) & 0x1F;
                    u32 aB = val >> 15;

                    u32 rD = ((rA * aA * eva) + (rB * aB * evb) + 8) >> 4;
                    u32 gD = ((gA * aA * eva) + (gB * aB * evb) + 8) >> 4;
                    u32 bD = ((bA * aA * eva) + (bB * aB * evb) + 8) >> 4;
                    u32 aD = (eva>0 ? aA : 0) | (evb>0 ? aB : 0);

                    if (rD > 0x1F) rD = 0x1F;
                    if (gD > 0x1F) gD = 0x1F;
                    if (bD > 0x1F) bD = 0x1F;

                    dst[dstaddr] = rD | (gD << 5) | (bD << 10) | (aD << 15);
                    srcBaddr = (srcBaddr + 1) & 0xFFFF;
                    dstaddr = (dstaddr + 1) & 0xFFFF;
                }
            }
            else
            {
                for (u32 i = 0; i < width; i++)
                {
                    u32 val = srcA[i];

                    // TODO: check what happens when alpha=0

                    u32 rA = (val >> 1) & 0x1F;
                    u32 gA = (val >> 9) & 0x1F;
                    u32 bA = (val >> 17) & 0x1F;
                    u32 aA = ((val >> 24) != 0) ? 1 : 0;

                    u32 rD = ((rA * aA * eva) + 8) >> 4;
                    u32 gD = ((gA * aA * eva) + 8) >> 4;
                    u32 bD = ((bA * aA * eva) + 8) >> 4;
                    u32 aD = (eva>0 ? aA : 0);

                    dst[dstaddr] = rD | (gD << 5) | (bD << 10) | (aD << 15);
                    dstaddr = (dstaddr + 1) & 0xFFFF;
                }
            }
        }
        break;
    }
}

#define DoDrawBG(type, line, num) \
    do \
    { \
        if ((bgCnt[num] & 0x0040) && (CurUnit->BGMosaicSize[0] > 0)) \
        { \
            if (GPU.GPU3D.IsRendererAccelerated()) DrawBG_##type<true, DrawPixel_Accel>(line, num); \
            else DrawBG_##type<true, DrawPixel_Normal>(line, num); \
        } \
        else \
        { \
            if (GPU.GPU3D.IsRendererAccelerated()) DrawBG_##type<false, DrawPixel_Accel>(line, num); \
            else DrawBG_##type<false, DrawPixel_Normal>(line, num); \
        } \
    } while (false)

#define DoDrawBG_Large(line) \
    do \
    { \
        if ((bgCnt[2] & 0x0040) && (CurUnit->BGMosaicSize[0] > 0)) \
        { \
            if (GPU.GPU3D.IsRendererAccelerated()) DrawBG_Large<true, DrawPixel_Accel>(line); \
            else DrawBG_Large<true, DrawPixel_Normal>(line); \
        } \
        else \
        { \
            if (GPU.GPU3D.IsRendererAccelerated()) DrawBG_Large<false, DrawPixel_Accel>(line); \
            else DrawBG_Large<false, DrawPixel_Normal>(line); \
        } \
    } while (false)

#define DoInterleaveSprites(prio) \
    if (GPU.GPU3D.IsRendererAccelerated()) InterleaveSprites<DrawPixel_Accel>(prio); else InterleaveSprites<DrawPixel_Normal>(prio);

template<u32 bgmode>
void SoftRenderer::DrawScanlineBGMode(u32 line)
{
    u32 dispCnt = CurUnit->DispCnt & ~(rc_hide_layers[CurUnit->Num] << 8);
    u16* bgCnt = CurUnit->BGCnt;
    for (int i = 3; i >= 0; i--)
    {
        if ((bgCnt[3] & 0x3) == i)
        {
            if (dispCnt & 0x0800)
            {
                if (bgmode >= 3)
                    DoDrawBG(Extended, line, 3);
                else if (bgmode >= 1)
                    DoDrawBG(Affine, line, 3);
                else
                    DoDrawBG(Text, line, 3);
            }
        }
        if ((bgCnt[2] & 0x3) == i)
        {
            if (dispCnt & 0x0400)
            {
                if (bgmode == 5)
                    DoDrawBG(Extended, line, 2);
                else if (bgmode == 4 || bgmode == 2)
                    DoDrawBG(Affine, line, 2);
                else
                    DoDrawBG(Text, line, 2);
            }
        }
        if ((bgCnt[1] & 0x3) == i)
        {
            if (dispCnt & 0x0200)
            {
                DoDrawBG(Text, line, 1);
            }
        }
        if ((bgCnt[0] & 0x3) == i)
        {
            if (dispCnt & 0x0100)
            {
                if (!CurUnit->Num && (dispCnt & 0x8))
                    DrawBG_3D();
                else
                    DoDrawBG(Text, line, 0);
            }
        }
        if ((dispCnt & 0x1000) && !OBJLineZero[CurUnit->Num])
        {
            DoInterleaveSprites(0x40000 | (i<<16));
        }

    }
}

void SoftRenderer::DrawScanlineBGMode6(u32 line)
{
    u32 dispCnt = CurUnit->DispCnt & ~(rc_hide_layers[CurUnit->Num] << 8);
    u16* bgCnt = CurUnit->BGCnt;
    for (int i = 3; i >= 0; i--)
    {
        if ((bgCnt[2] & 0x3) == i)
        {
            if (dispCnt & 0x0400)
            {
                DoDrawBG_Large(line);
            }
        }
        if ((bgCnt[0] & 0x3) == i)
        {
            if (dispCnt & 0x0100)
            {
                if ((!CurUnit->Num) && (dispCnt & 0x8))
                    DrawBG_3D();
            }
        }
        if ((dispCnt & 0x1000) && !OBJLineZero[CurUnit->Num])
        {
            DoInterleaveSprites(0x40000 | (i<<16))
        }
    }
}

void SoftRenderer::DrawScanlineBGMode7(u32 line)
{
    u32 dispCnt = CurUnit->DispCnt & ~(rc_hide_layers[CurUnit->Num] << 8);
    u16* bgCnt = CurUnit->BGCnt;
    // mode 7 only has text-mode BG0 and BG1

    for (int i = 3; i >= 0; i--)
    {
        if ((bgCnt[1] & 0x3) == i)
        {
            if (dispCnt & 0x0200)
            {
                DoDrawBG(Text, line, 1);
            }
        }
        if ((bgCnt[0] & 0x3) == i)
        {
            if (dispCnt & 0x0100)
            {
                if (!CurUnit->Num && (dispCnt & 0x8))
                    DrawBG_3D();
                else
                    DoDrawBG(Text, line, 0);
            }
        }
        if ((dispCnt & 0x1000) && !OBJLineZero[CurUnit->Num])
        {
            DoInterleaveSprites(0x40000 | (i<<16))
        }
    }
}

void SoftRenderer::DrawScanline_BGOBJ(u32 line)
{
    if (line < 192)
        for (int i = 0; i < 4; i++)
        {
            LineScroll[CurUnit->Num][line][i][0] = CurUnit->BGXPos[i];
            LineScroll[CurUnit->Num][line][i][1] = CurUnit->BGYPos[i];
        }
    const u8* const palBytes = tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0];
    // (Not where OAMSnap is taken: sprites are drawn a line ahead, so that is at the end of
    // the previous frame, after the game has set the palettes for this one.)
    if (line == 0)
        memcpy(PalSnap[CurUnit->Num], palBytes, 0x400);
    if (line < 192)
    {
        LineBlend[CurUnit->Num][line][0] = CurUnit->BlendCnt;
        LineBlend[CurUnit->Num][line][1] = CurUnit->EVY;
        LineBlend[CurUnit->Num][line][2] = CurUnit->MasterBrightness;
    }

    // forced blank disables BG/OBJ compositing
    if (CurUnit->DispCnt & (1<<7))
    {
        for (int i = 0; i < 256; i++)
            BGOBJLine[i] = 0xFF3F3F3F;
        if (line < 192) memset(&LayerFlags[CurUnit->Num][line * 256], 0x20, 256);

        return;
    }

    u64 backdrop = *(const u16*)palBytes;
    {
        u8 r = (backdrop & 0x001F) << 1;
        u8 g = (backdrop & 0x03E0) >> 4;
        u8 b = (backdrop & 0x7C00) >> 9;

        backdrop = r | (g << 8) | (b << 16) | 0x20000000;
        backdrop |= (backdrop << 32);

        for (int i = 0; i < 256; i+=2)
            *(u64*)&BGOBJLine[i] = backdrop;
    }

    if (CurUnit->DispCnt & 0xE000)
    {
        CurUnit->CalculateWindowMask(line, WindowMask, OBJWindow[CurUnit->Num]);
        tEngineScratch.WindowMaskAllFF = false;
    }
    else
    {
        memset(WindowMask, 0xFF, 256);
        tEngineScratch.WindowMaskAllFF = true;
    }

    ApplySpriteMosaicX();
    CurBGXMosaicTable = MosaicTable[CurUnit->BGMosaicSize[0]].data();

    switch (CurUnit->DispCnt & 0x7)
    {
    case 0: DrawScanlineBGMode<0>(line); break;
    case 1: DrawScanlineBGMode<1>(line); break;
    case 2: DrawScanlineBGMode<2>(line); break;
    case 3: DrawScanlineBGMode<3>(line); break;
    case 4: DrawScanlineBGMode<4>(line); break;
    case 5: DrawScanlineBGMode<5>(line); break;
    case 6: DrawScanlineBGMode6(line); break;
    case 7: DrawScanlineBGMode7(line); break;
    }

    // color special effects
    // can likely be optimized

    if (!GPU.GPU3D.IsRendererAccelerated())
    {
        u8* layerFlags = line < 192 ? &LayerFlags[CurUnit->Num][line * 256] : nullptr;
#ifdef __vita__
        if (line < 192 && rc_edge_unit >= 0 && CurUnit->Num == (u32)rc_edge_unit) RecordEdges(line);
#else
        if (line < 192) RecordEdges(line);
#endif
        u8* objPrio = line < 192 ? &ObjPrio[CurUnit->Num][line * 256] : nullptr;
        const u32* objLine = OBJLine[CurUnit->Num];
        const bool blendActive = (CurUnit->BlendCnt & 0x3FC0) != 0;
        if (!blendActive)
        {
            if (layerFlags)
            {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                const uint8x16_t prioBits = vdupq_n_u8(3);
                const uint8x16_t opaqueBit = vdupq_n_u8(4);
                const bool noObjects = OBJLineZero[CurUnit->Num];
                if (noObjects) memset(objPrio, 4, 256);
                for (int i = 0; i < 256; i += 16)
                {
                    const auto layers = vld4q_u8(reinterpret_cast<const u8*>(&BGOBJLine[i]));
                    vst1q_u8(&layerFlags[i], layers.val[3]);
                    if (!noObjects)
                    {
                        const auto objects = vld4q_u8(reinterpret_cast<const u8*>(&objLine[i]));
                        const uint8x16_t prio = vandq_u8(objects.val[2], prioBits);
                        const uint8x16_t opaque = vtstq_u8(objects.val[2], opaqueBit);
                        vst1q_u8(&objPrio[i], vbslq_u8(opaque, prio, opaqueBit));
                    }
                }
#else
                if (OBJLineZero[CurUnit->Num])
                {
                    memset(objPrio, 4, 256);
                    for (int i = 0; i < 256; i++)
                        layerFlags[i] = BGOBJLine[i] >> 24;
                }
                else
                {
                    for (int i = 0; i < 256; i++)
                    {
                        layerFlags[i] = BGOBJLine[i] >> 24;
                        objPrio[i] = (objLine[i] & 0x40000) ? (objLine[i] >> 16) & 3 : 4;
                    }
                }
#endif
            }
        }
        else
        {
            const bool noObjects = OBJLineZero[CurUnit->Num];
            if (noObjects && objPrio) memset(objPrio, 4, 256);
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            const u32 blendCnt = CurUnit->BlendCnt;
            const u32 effect = (blendCnt >> 6) & 3;
            const bool noWin = tEngineScratch.WindowMaskAllFF;
            const uint8x16_t blend1Vec = vdupq_n_u8((u8)(blendCnt & 0x3Fu));
            const uint8x16_t blend2Vec = vdupq_n_u8((u8)((blendCnt >> 8) & 0x3Fu));
            const uint8x16_t win20Vec = vdupq_n_u8(0x20u);
            const uint8x16_t sixBits = vdupq_n_u8(0x3Fu);
            const uint8x16_t specialMask = vdupq_n_u8(0xC0u);
            const uint8x16_t opaqueAlpha = vdupq_n_u8(0xFFu);
            const uint8x8_t eva8 = vdup_n_u8(CurUnit->EVA);
            const uint8x8_t evb8 = vdup_n_u8(CurUnit->EVB);
            const uint8x8_t evy8 = vdup_n_u8(CurUnit->EVY);
            const uint16x8_t round8 = vdupq_n_u16(8u);
            const uint16x8_t round7 = vdupq_n_u16(7u);
            const uint8x16_t prioBits = vdupq_n_u8(3);
            const uint8x16_t opaqueBit = vdupq_n_u8(4);

            for (int i = 0; i < 256; i += 16)
            {
                auto top = vld4q_u8(reinterpret_cast<const u8*>(&BGOBJLine[i]));
                if (layerFlags) vst1q_u8(&layerFlags[i], top.val[3]);
                if (objPrio && !noObjects)
                {
                    const auto objects = vld4q_u8(reinterpret_cast<const u8*>(&objLine[i]));
                    const uint8x16_t prio = vandq_u8(objects.val[2], prioBits);
                    const uint8x16_t opaque = vtstq_u8(objects.val[2], opaqueBit);
                    vst1q_u8(&objPrio[i], vbslq_u8(opaque, prio, opaqueBit));
                }

                uint8x16_t hasSpec = vandq_u8(top.val[3], specialMask);
                if (effect == 1)
                {
                    // Many battle lines enable all second targets and no first
                    // targets (BLDCNT=3F40). Ordinary top pixels then pass through,
                    // even when there is a sprite or 3D pixel underneath.
                    const uint64x2_t candidates = vreinterpretq_u64_u8(
                        vandq_u8(top.val[3], vorrq_u8(blend1Vec, specialMask)));
                    if ((vgetq_lane_u64(candidates, 0) | vgetq_lane_u64(candidates, 1)) == 0)
                        continue;
                    const auto bot = vld4q_u8(reinterpret_cast<const u8*>(&BGOBJLine[256 + i]));
                    hasSpec = vorrq_u8(hasSpec, vandq_u8(bot.val[3], specialMask));
                    const uint64x2_t sp64 = vreinterpretq_u64_u8(hasSpec);
                    if ((vgetq_lane_u64(sp64, 0) | vgetq_lane_u64(sp64, 1)) == 0)
                    {
                        uint8x16_t mask = vandq_u8(vtstq_u8(top.val[3], blend1Vec), vtstq_u8(bot.val[3], blend2Vec));
                        if (!noWin) mask = vandq_u8(mask, vtstq_u8(vld1q_u8(&WindowMask[i]), win20Vec));

                        auto blendCh = [&](uint8x16_t c1, uint8x16_t c2) -> uint8x16_t {
                            uint16x8_t lo = vmlal_u8(vmlal_u8(round8, vget_low_u8(c1), eva8), vget_low_u8(c2), evb8);
                            uint16x8_t hi = vmlal_u8(vmlal_u8(round8, vget_high_u8(c1), eva8), vget_high_u8(c2), evb8);
                            uint8x16_t r = vcombine_u8(vmovn_u16(vshrq_n_u16(lo, 4)), vmovn_u16(vshrq_n_u16(hi, 4)));
                            return vminq_u8(r, sixBits);
                        };
                        top.val[0] = vbslq_u8(mask, blendCh(top.val[0], bot.val[0]), top.val[0]);
                        top.val[1] = vbslq_u8(mask, blendCh(top.val[1], bot.val[1]), top.val[1]);
                        top.val[2] = vbslq_u8(mask, blendCh(top.val[2], bot.val[2]), top.val[2]);
                        top.val[3] = vbslq_u8(mask, opaqueAlpha, top.val[3]);
                        vst4q_u8(reinterpret_cast<u8*>(&BGOBJLine[i]), top);
                        continue;
                    }
                }
                else
                {
                    const uint64x2_t sp64 = vreinterpretq_u64_u8(hasSpec);
                    if ((vgetq_lane_u64(sp64, 0) | vgetq_lane_u64(sp64, 1)) == 0)
                    {
                        if (effect == 0) continue;
                        uint8x16_t mask = vtstq_u8(top.val[3], blend1Vec);
                        if (!noWin) mask = vandq_u8(mask, vtstq_u8(vld1q_u8(&WindowMask[i]), win20Vec));
                        if (effect == 2)
                        {
                            auto upCh = [&](uint8x16_t c) -> uint8x16_t {
                                uint8x16_t d = vsubq_u8(sixBits, vandq_u8(c, sixBits));
                                uint16x8_t lo = vmlal_u8(round8, vget_low_u8(d), evy8);
                                uint16x8_t hi = vmlal_u8(round8, vget_high_u8(d), evy8);
                                uint8x16_t add = vcombine_u8(vmovn_u16(vshrq_n_u16(lo, 4)), vmovn_u16(vshrq_n_u16(hi, 4)));
                                return vaddq_u8(vandq_u8(c, sixBits), add);
                            };
                            top.val[0] = vbslq_u8(mask, upCh(top.val[0]), top.val[0]);
                            top.val[1] = vbslq_u8(mask, upCh(top.val[1]), top.val[1]);
                            top.val[2] = vbslq_u8(mask, upCh(top.val[2]), top.val[2]);
                            top.val[3] = vbslq_u8(mask, opaqueAlpha, top.val[3]);
                        }
                        else // effect == 3
                        {
                            auto dnCh = [&](uint8x16_t c) -> uint8x16_t {
                                uint8x16_t cc = vandq_u8(c, sixBits);
                                uint16x8_t lo = vmlal_u8(round7, vget_low_u8(cc), evy8);
                                uint16x8_t hi = vmlal_u8(round7, vget_high_u8(cc), evy8);
                                uint8x16_t sub = vcombine_u8(vmovn_u16(vshrq_n_u16(lo, 4)), vmovn_u16(vshrq_n_u16(hi, 4)));
                                return vsubq_u8(cc, sub);
                            };
                            top.val[0] = vbslq_u8(mask, dnCh(top.val[0]), top.val[0]);
                            top.val[1] = vbslq_u8(mask, dnCh(top.val[1]), top.val[1]);
                            top.val[2] = vbslq_u8(mask, dnCh(top.val[2]), top.val[2]);
                            top.val[3] = vbslq_u8(mask, opaqueAlpha, top.val[3]);
                        }
                        vst4q_u8(reinterpret_cast<u8*>(&BGOBJLine[i]), top);
                        continue;
                    }
                }

                for (int k = 0; k < 16; k++)
                {
                    const int px = i + k;
                    BGOBJLine[px] = ColorComposite(px, BGOBJLine[px], BGOBJLine[256 + px]);
                }
            }
#else
            for (int i = 0; i < 256; i++)
            {
                u32 val1 = BGOBJLine[i];
                u32 val2 = BGOBJLine[256+i];

                if (layerFlags) layerFlags[i] = val1 >> 24;
                if (objPrio && !noObjects) objPrio[i] = (objLine[i] & 0x40000) ? (objLine[i] >> 16) & 3 : 4;
                BGOBJLine[i] = ColorComposite(i, val1, val2);
            }
#endif
        }
    }
    else
    {
        if (CurUnit->Num == 0)
        {
            for (int i = 0; i < 256; i++)
            {
                u32 val1 = BGOBJLine[i];
                u32 val2 = BGOBJLine[256+i];
                u32 val3 = BGOBJLine[512+i];

                u32 flag1 = val1 >> 24;
                u32 flag2 = val2 >> 24;

                u32 bldcnteffect = (CurUnit->BlendCnt >> 6) & 0x3;

                u32 target1;
                if      (flag1 & 0x80) target1 = 0x0010;
                else if (flag1 & 0x40) target1 = 0x0001;
                else                   target1 = flag1;

                u32 target2;
                if      (flag2 & 0x80) target2 = 0x1000;
                else if (flag2 & 0x40) target2 = 0x0100;
                else                   target2 = flag2 << 8;

                if (((flag1 & 0xC0) == 0x40) && (CurUnit->BlendCnt & target2))
                {
                    // 3D on top, blending

                    BGOBJLine[i]     = val2;
                    BGOBJLine[256+i] = ColorComposite(i, val2, val3);
                    BGOBJLine[512+i] = 0x04000000;
                }
                else if ((flag1 & 0xC0) == 0x40)
                {
                    // 3D on top, normal/fade

                    if (bldcnteffect == 1)             bldcnteffect = 0;
                    if (!(CurUnit->BlendCnt & 0x0001)) bldcnteffect = 0;
                    if (!(WindowMask[i] & 0x20))       bldcnteffect = 0;

                    BGOBJLine[i]     = val2;
                    BGOBJLine[256+i] = ColorComposite(i, val2, val3);
                    BGOBJLine[512+i] = (bldcnteffect << 24) | (CurUnit->EVY << 8);
                }
                else if (((flag2 & 0xC0) == 0x40) && ((CurUnit->BlendCnt & 0x01C0) == 0x0140))
                {
                    // 3D on bottom, blending

                    u32 eva, evb;
                    if ((flag1 & 0xC0) == 0xC0)
                    {
                        eva = flag1 & 0x1F;
                        evb = 16 - eva;
                    }
                    else if (((CurUnit->BlendCnt & target1) && (WindowMask[i] & 0x20)) ||
                            ((flag1 & 0xC0) == 0x80))
                    {
                        eva = CurUnit->EVA;
                        evb = CurUnit->EVB;
                    }
                    else
                        bldcnteffect = 7;

                    BGOBJLine[i]     = val1;
                    BGOBJLine[256+i] = ColorComposite(i, val1, val3);
                    BGOBJLine[512+i] = (bldcnteffect << 24) | (CurUnit->EVB << 16) | (CurUnit->EVA << 8);
                }
                else
                {
                    // no potential 3D pixel involved

                    BGOBJLine[i]     = ColorComposite(i, val1, val2);
                    BGOBJLine[256+i] = 0;
                    BGOBJLine[512+i] = 0x07000000;
                }
            }
        }
        else
        {
            for (int i = 0; i < 256; i++)
            {
                u32 val1 = BGOBJLine[i];
                u32 val2 = BGOBJLine[256+i];

                BGOBJLine[i]     = ColorComposite(i, val1, val2);
                BGOBJLine[256+i] = 0;
                BGOBJLine[512+i] = 0x07000000;
            }
        }
    }

    if (CurUnit->BGMosaicY >= CurUnit->BGMosaicYMax)
    {
        CurUnit->BGMosaicY = 0;
        CurUnit->BGMosaicYMax = CurUnit->BGMosaicSize[1];
    }
    else
        CurUnit->BGMosaicY++;

    /*if (OBJMosaicY >= OBJMosaicYMax)
    {
        OBJMosaicY = 0;
        OBJMosaicYMax = OBJMosaicSize[1];
    }
    else
        OBJMosaicY++;*/
}



void SoftRenderer::DrawPixel_Accel(u32* dst, u16 color, u32 flag)
{
    u8 r = (color & 0x001F) << 1;
    u8 g = (color & 0x03E0) >> 4;
    u8 b = (color & 0x7C00) >> 9;

    *(dst+512) = *(dst+256);
    *(dst+256) = *dst;
    *dst = r | (g << 8) | (b << 16) | flag;
}

void SoftRenderer::DrawBG_3D()
{
    int i = 0;

    if (GPU.GPU3D.IsRendererAccelerated())
    {
        for (i = 0; i < 256; i++)
        {
            if (!(WindowMask[i] & 0x01)) continue;

            BGOBJLine[i+512] = BGOBJLine[i+256];
            BGOBJLine[i+256] = BGOBJLine[i];
            BGOBJLine[i] = 0x40000000; // 3D-layer placeholder
        }
    }
    else
    {
        // Hardware-composited battles supply a known transparent DS layer.
        // A scrolled transparent line is still transparent in every window.
        if (rc_3d_const_fill_mode.load(std::memory_order_acquire) == 1u) return;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        if (!(CurUnit->DispCnt & 0xE000))
        {
            const uint32x4_t colorMask = vdupq_n_u32(0x00FFFFFFu);
            const uint32x4_t layerFlag = vdupq_n_u32(0x40000000u);
            for (i = 0; i < 256; i += 4)
            {
                const auto pixels = vld1q_u32(&_3DLine[i]);
                const auto opaque = vcgtq_u32(pixels, colorMask);
                const auto top = vld1q_u32(&BGOBJLine[i]);
                const auto bottom = vld1q_u32(&BGOBJLine[i + 256]);
                vst1q_u32(&BGOBJLine[i + 256], vbslq_u32(opaque, top, bottom));
                vst1q_u32(&BGOBJLine[i], vbslq_u32(opaque, vorrq_u32(pixels, layerFlag), top));
            }
            return;
        }
#endif
        for (i = 0; i < 256; i++)
        {
            u32 c = _3DLine[i];

            if ((c >> 24) == 0) continue;
            if (!(WindowMask[i] & 0x01)) continue;

            BGOBJLine[i+256] = BGOBJLine[i];
            BGOBJLine[i] = c | 0x40000000;
        }
    }
}

template<bool mosaic, SoftRenderer::DrawPixel drawPixel>
void SoftRenderer::DrawBG_Text(u32 line, u32 bgnum)
{
    // workaround for backgrounds missing on aarch64 with lto build
    asm volatile ("" : : : "memory");

    u16 bgcnt = CurUnit->BGCnt[bgnum];

    u32 tilesetaddr, tilemapaddr;
    u16* pal;
    u32 extpal, extpalslot;

    u16 xoff = CurUnit->BGXPos[bgnum];
    u16 yoff = CurUnit->BGYPos[bgnum] + line;

    if (bgcnt & 0x0040)
    {
        // vertical mosaic
        yoff -= CurUnit->BGMosaicY;
    }

    u32 widexmask = (bgcnt & 0x4000) ? 0x100 : 0;

    extpal = (CurUnit->DispCnt & 0x40000000);
    if (extpal) extpalslot = ((bgnum<2) && (bgcnt&0x2000)) ? (2+bgnum) : bgnum;

    u8* bgvram;
    u32 bgvrammask;
    CurUnit->GetBGVRAM(bgvram, bgvrammask);
    const u8* const activePalBytes = tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0];
    if (CurUnit->Num)
    {
        tilesetaddr = ((bgcnt & 0x003C) << 12);
        tilemapaddr = ((bgcnt & 0x1F00) << 3);

        pal = (u16*)activePalBytes;
    }
    else
    {
        tilesetaddr = ((CurUnit->DispCnt & 0x07000000) >> 8) + ((bgcnt & 0x003C) << 12);
        tilemapaddr = ((CurUnit->DispCnt & 0x38000000) >> 11) + ((bgcnt & 0x1F00) << 3);

        pal = (u16*)activePalBytes;
    }

    // adjust Y position in tilemap
    if (bgcnt & 0x8000)
    {
        tilemapaddr += ((yoff & 0x1F8) << 3);
        if (bgcnt & 0x4000)
            tilemapaddr += ((yoff & 0x100) << 3);
    }
    else
        tilemapaddr += ((yoff & 0xF8) << 3);

    if (!mosaic)
    {
        // ssrecomp: without mosaic, one tile row at a time (the same pixels as the loops
        // below): the row's 8 pixels are read at once, and a row with none is skipped.
        const u32 flag = 0x01000000 << bgnum;
        const u8 winbit = 1 << bgnum;
        const u32 yrow = yoff & 0x7;
        u32 x = xoff;

        PpuAsyncState* const st = (!GPU.GPU3D.IsRendererAccelerated() && !extpal) ? GetPpuState(this) : nullptr;
        if (st && drawPixel == DrawPixel_Normal)
        {
            const u32 num = CurUnit->Num;
            const u32* const pal32 = st->BgPal32[num];
            const bool noWin = tEngineScratch.WindowMaskAllFF;
            const bool needUnderlay =
                ((CurUnit->BlendCnt & 0x3F00) != 0 &&
                 (((CurUnit->BlendCnt & 0x00C0) == 0x0040) || !OBJLineZero[num] || (!num && (CurUnit->DispCnt & 0x8)))) ||
                CurUnit->CaptureLatch;

            auto runFast = [&](auto underlayTag, auto noWinTag) {
                constexpr bool kUnderlay = decltype(underlayTag)::value;
                constexpr bool kNoWin = decltype(noWinTag)::value;
                auto putPx = [&](u32* d, u32 p32) {
                    if constexpr (kUnderlay) *(d + 256) = *d;
                    *d = p32 | flag;
                };
                if (bgcnt & 0x0080)
                {
                    for (int i = 0; i < 256;)
                    {
                        const u16 tile = *(u16*)&bgvram[(tilemapaddr + ((x & 0xF8) >> 2) + ((x & widexmask) << 3)) & bgvrammask];
                        const u32 first = x & 0x7;
                        const int n = std::min<int>(8 - first, 256 - i);
                        const u32 ty = (tile & 0x0800) ? (7 - yrow) : yrow;
                        const u32 flip = (tile & 0x0400) ? 7 : 0;
                        u64 row;
                        memcpy(&row, &bgvram[(tilesetaddr + ((tile & 0x03FF) << 6) + (ty << 3)) & bgvrammask], 8);
                        if (row)
                        {
                            if constexpr (kNoWin)
                            {
                                if (first == 0 && n == 8 && flip == 0 &&
                                    (((row - 0x0101010101010101ULL) & ~row & 0x8080808080808080ULL) == 0))
                                {
                                    u32* dst = &BGOBJLine[i];
                                    for (int k = 0; k < 8; k++)
                                        putPx(&dst[k], pal32[(u8)(row >> (k * 8))]);
                                    i += 8; x += 8;
                                    continue;
                                }
                                for (int k = 0; k < n; k++)
                                {
                                    const u8 c = (u8)(row >> (((first + k) ^ flip) * 8));
                                    if (c) putPx(&BGOBJLine[i + k], pal32[c]);
                                }
                            }
                            else
                            {
                                for (int k = 0; k < n; k++)
                                {
                                    const u8 c = (u8)(row >> (((first + k) ^ flip) * 8));
                                    if (c && (WindowMask[i + k] & winbit))
                                        putPx(&BGOBJLine[i + k], pal32[c]);
                                }
                            }
                        }
                        i += n;
                        x += n;
                    }
                }
                else
                {
                    for (int i = 0; i < 256;)
                    {
                        const u16 tile = *(u16*)&bgvram[(tilemapaddr + ((x & 0xF8) >> 2) + ((x & widexmask) << 3)) & bgvrammask];
                        const u32 first = x & 0x7;
                        const int n = std::min<int>(8 - first, 256 - i);
                        const u32 ty = (tile & 0x0800) ? (7 - yrow) : yrow;
                        const u32 flip = (tile & 0x0400) ? 7 : 0;
                        u32 row;
                        memcpy(&row, &bgvram[(tilesetaddr + ((tile & 0x03FF) << 5) + (ty << 2)) & bgvrammask], 4);
                        if (row)
                        {
                            const u32* const tpal32 = pal32 + ((tile & 0xF000) >> 8);
                            for (int k = 0; k < n; k++)
                            {
                                const u8 c = (row >> (((first + k) ^ flip) * 4)) & 0xF;
                                if (c && (kNoWin || (WindowMask[i + k] & winbit)))
                                    putPx(&BGOBJLine[i + k], tpal32[c]);
                            }
                        }
                        i += n;
                        x += n;
                    }
                }
            };

            if (needUnderlay)
            {
                if (noWin) runFast(std::true_type{}, std::true_type{});
                else       runFast(std::true_type{}, std::false_type{});
            }
            else
            {
                if (noWin) runFast(std::false_type{}, std::true_type{});
                else       runFast(std::false_type{}, std::false_type{});
            }
            return;
        }

        for (int i = 0; i < 256;)
        {
            const u16 tile = *(u16*)&bgvram[(tilemapaddr + ((x & 0xF8) >> 2) + ((x & widexmask) << 3)) & bgvrammask];
            const u32 first = x & 0x7;
            const int n = std::min<int>(8 - first, 256 - i);
            const u32 ty = (tile & 0x0800) ? (7 - yrow) : yrow;
            const u32 flip = (tile & 0x0400) ? 7 : 0;
            if (bgcnt & 0x0080)
            {
                u64 row;
                memcpy(&row, &bgvram[(tilesetaddr + ((tile & 0x03FF) << 6) + (ty << 3)) & bgvrammask], 8);
                if (row)
                {
                    u16* tpal = extpal ? CurUnit->GetBGExtPal(extpalslot, tile >> 12) : pal;
                    for (int k = 0; k < n; k++)
                    {
                        const u8 c = row >> (((first + k) ^ flip) * 8);
                        if (c && (WindowMask[i + k] & winbit))
                            drawPixel(&BGOBJLine[i + k], tpal[c], flag);
                    }
                }
            }
            else
            {
                u32 row;
                memcpy(&row, &bgvram[(tilesetaddr + ((tile & 0x03FF) << 5) + (ty << 2)) & bgvrammask], 4);
                if (row)
                {
                    u16* tpal = pal + ((tile & 0xF000) >> 8);
                    for (int k = 0; k < n; k++)
                    {
                        const u8 c = (row >> (((first + k) ^ flip) * 4)) & 0xF;
                        if (c && (WindowMask[i + k] & winbit))
                            drawPixel(&BGOBJLine[i + k], tpal[c], flag);
                    }
                }
            }
            i += n;
            x += n;
        }
        return;
    }

    u16 curtile;
    u16* curpal;
    u32 pixelsaddr;
    u8 color;
    u32 lastxpos;

    if (bgcnt & 0x0080)
    {
        // 256-color

        // preload shit as needed
        if ((xoff & 0x7) || mosaic)
        {
            curtile = *(u16*)&bgvram[(tilemapaddr + ((xoff & 0xF8) >> 2) + ((xoff & widexmask) << 3)) & bgvrammask];

            if (extpal) curpal = CurUnit->GetBGExtPal(extpalslot, curtile>>12);
            else        curpal = pal;

            pixelsaddr = tilesetaddr + ((curtile & 0x03FF) << 6)
                                     + (((curtile & 0x0800) ? (7-(yoff&0x7)) : (yoff&0x7)) << 3);
        }

        if (mosaic) lastxpos = xoff;

        for (int i = 0; i < 256; i++)
        {
            u32 xpos;
            if (mosaic) xpos = xoff - CurBGXMosaicTable[i];
            else        xpos = xoff;

            if ((!mosaic && (!(xpos & 0x7))) ||
                (mosaic && ((xpos >> 3) != (lastxpos >> 3))))
            {
                // load a new tile
                curtile = *(u16*)&bgvram[(tilemapaddr + ((xpos & 0xF8) >> 2) + ((xpos & widexmask) << 3)) & bgvrammask];

                if (extpal) curpal = CurUnit->GetBGExtPal(extpalslot, curtile>>12);
                else        curpal = pal;

                pixelsaddr = tilesetaddr + ((curtile & 0x03FF) << 6)
                                         + (((curtile & 0x0800) ? (7-(yoff&0x7)) : (yoff&0x7)) << 3);

                if (mosaic) lastxpos = xpos;
            }

            // draw pixel
            if (WindowMask[i] & (1<<bgnum))
            {
                u32 tilexoff = (curtile & 0x0400) ? (7-(xpos&0x7)) : (xpos&0x7);
                color = bgvram[(pixelsaddr + tilexoff) & bgvrammask];

                if (color)
                    drawPixel(&BGOBJLine[i], curpal[color], 0x01000000<<bgnum);
            }

            xoff++;
        }
    }
    else
    {
        // 16-color

        // preload shit as needed
        if ((xoff & 0x7) || mosaic)
        {
            curtile = *(u16*)&bgvram[((tilemapaddr + ((xoff & 0xF8) >> 2) + ((xoff & widexmask) << 3))) & bgvrammask];
            curpal = pal + ((curtile & 0xF000) >> 8);
            pixelsaddr = tilesetaddr + ((curtile & 0x03FF) << 5)
                                     + (((curtile & 0x0800) ? (7-(yoff&0x7)) : (yoff&0x7)) << 2);
        }

        if (mosaic) lastxpos = xoff;

        for (int i = 0; i < 256; i++)
        {
            u32 xpos;
            if (mosaic) xpos = xoff - CurBGXMosaicTable[i];
            else        xpos = xoff;

            if ((!mosaic && (!(xpos & 0x7))) ||
                (mosaic && ((xpos >> 3) != (lastxpos >> 3))))
            {
                // load a new tile
                curtile = *(u16*)&bgvram[(tilemapaddr + ((xpos & 0xF8) >> 2) + ((xpos & widexmask) << 3)) & bgvrammask];
                curpal = pal + ((curtile & 0xF000) >> 8);
                pixelsaddr = tilesetaddr + ((curtile & 0x03FF) << 5)
                                         + (((curtile & 0x0800) ? (7-(yoff&0x7)) : (yoff&0x7)) << 2);

                if (mosaic) lastxpos = xpos;
            }

            // draw pixel
            if (WindowMask[i] & (1<<bgnum))
            {
                u32 tilexoff = (curtile & 0x0400) ? (7-(xpos&0x7)) : (xpos&0x7);
                if (tilexoff & 0x1)
                {
                    color = bgvram[(pixelsaddr + (tilexoff >> 1)) & bgvrammask] >> 4;
                }
                else
                {
                    color = bgvram[(pixelsaddr + (tilexoff >> 1)) & bgvrammask] & 0x0F;
                }

                if (color)
                    drawPixel(&BGOBJLine[i], curpal[color], 0x01000000<<bgnum);
            }

            xoff++;
        }
    }
}

template<bool mosaic, SoftRenderer::DrawPixel drawPixel>
void SoftRenderer::DrawBG_Affine(u32 line, u32 bgnum)
{
    u16 bgcnt = CurUnit->BGCnt[bgnum];

    u32 tilesetaddr, tilemapaddr;
    u16* pal;

    u32 coordmask;
    u32 yshift;
    switch (bgcnt & 0xC000)
    {
    case 0x0000: coordmask = 0x07800; yshift = 7; break;
    case 0x4000: coordmask = 0x0F800; yshift = 8; break;
    case 0x8000: coordmask = 0x1F800; yshift = 9; break;
    case 0xC000: coordmask = 0x3F800; yshift = 10; break;
    }

    u32 overflowmask;
    if (bgcnt & 0x2000) overflowmask = 0;
    else                overflowmask = ~(coordmask | 0x7FF);

    s16 rotA = CurUnit->BGRotA[bgnum-2];
    s16 rotB = CurUnit->BGRotB[bgnum-2];
    s16 rotC = CurUnit->BGRotC[bgnum-2];
    s16 rotD = CurUnit->BGRotD[bgnum-2];

    s32 rotX = CurUnit->BGXRefInternal[bgnum-2];
    s32 rotY = CurUnit->BGYRefInternal[bgnum-2];

    if (bgcnt & 0x0040)
    {
        // vertical mosaic
        rotX -= (CurUnit->BGMosaicY * rotB);
        rotY -= (CurUnit->BGMosaicY * rotD);
    }

    u8* bgvram;
    u32 bgvrammask;
    CurUnit->GetBGVRAM(bgvram, bgvrammask);
    pal = (u16*)(tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0]);

    if (CurUnit->Num)
    {
        tilesetaddr = ((bgcnt & 0x003C) << 12);
        tilemapaddr = ((bgcnt & 0x1F00) << 3);
    }
    else
    {
        tilesetaddr = ((CurUnit->DispCnt & 0x07000000) >> 8) + ((bgcnt & 0x003C) << 12);
        tilemapaddr = ((CurUnit->DispCnt & 0x38000000) >> 11) + ((bgcnt & 0x1F00) << 3);
    }

    u16 curtile;
    u8 color;

    yshift -= 3;

    for (int i = 0; i < 256; i++)
    {
        if (WindowMask[i] & (1<<bgnum))
        {
            s32 finalX, finalY;
            if (mosaic)
            {
                int im = CurBGXMosaicTable[i];
                finalX = rotX - (im * rotA);
                finalY = rotY - (im * rotC);
            }
            else
            {
                finalX = rotX;
                finalY = rotY;
            }

            if ((!((finalX|finalY) & overflowmask)))
            {
                curtile = bgvram[(tilemapaddr + ((((finalY & coordmask) >> 11) << yshift) + ((finalX & coordmask) >> 11))) & bgvrammask];

                // draw pixel
                u32 tilexoff = (finalX >> 8) & 0x7;
                u32 tileyoff = (finalY >> 8) & 0x7;

                color = bgvram[(tilesetaddr + (curtile << 6) + (tileyoff << 3) + tilexoff) & bgvrammask];

                if (color)
                    drawPixel(&BGOBJLine[i], pal[color], 0x01000000<<bgnum);
            }
        }

        rotX += rotA;
        rotY += rotC;
    }

    CurUnit->BGXRefInternal[bgnum-2] += rotB;
    CurUnit->BGYRefInternal[bgnum-2] += rotD;
}

template<bool mosaic, SoftRenderer::DrawPixel drawPixel>
void SoftRenderer::DrawBG_Extended(u32 line, u32 bgnum)
{
    u16 bgcnt = CurUnit->BGCnt[bgnum];

    u32 tilesetaddr, tilemapaddr;
    u16* pal;
    u32 extpal;

    u8* bgvram;
    u32 bgvrammask;
    CurUnit->GetBGVRAM(bgvram, bgvrammask);

    extpal = (CurUnit->DispCnt & 0x40000000);

    s16 rotA = CurUnit->BGRotA[bgnum-2];
    s16 rotB = CurUnit->BGRotB[bgnum-2];
    s16 rotC = CurUnit->BGRotC[bgnum-2];
    s16 rotD = CurUnit->BGRotD[bgnum-2];

    s32 rotX = CurUnit->BGXRefInternal[bgnum-2];
    s32 rotY = CurUnit->BGYRefInternal[bgnum-2];

    if (bgcnt & 0x0040)
    {
        // vertical mosaic
        rotX -= (CurUnit->BGMosaicY * rotB);
        rotY -= (CurUnit->BGMosaicY * rotD);
    }

    if (bgcnt & 0x0080)
    {
        // bitmap modes

        u32 xmask, ymask;
        u32 yshift;
        switch (bgcnt & 0xC000)
        {
        case 0x0000: xmask = 0x07FFF; ymask = 0x07FFF; yshift = 7; break;
        case 0x4000: xmask = 0x0FFFF; ymask = 0x0FFFF; yshift = 8; break;
        case 0x8000: xmask = 0x1FFFF; ymask = 0x0FFFF; yshift = 9; break;
        case 0xC000: xmask = 0x1FFFF; ymask = 0x1FFFF; yshift = 9; break;
        }

        u32 ofxmask, ofymask;
        if (bgcnt & 0x2000)
        {
            ofxmask = 0;
            ofymask = 0;
        }
        else
        {
            ofxmask = ~xmask;
            ofymask = ~ymask;
        }

        if (CurUnit->Num) tilemapaddr = ((bgcnt & 0x1F00) << 6);
        else              tilemapaddr = ((bgcnt & 0x1F00) << 6);

        if (bgcnt & 0x0004)
        {
            // direct color bitmap

            u16 color;

            for (int i = 0; i < 256; i++)
            {
                if (WindowMask[i] & (1<<bgnum))
                {
                    s32 finalX, finalY;
                    if (mosaic)
                    {
                        int im = CurBGXMosaicTable[i];
                        finalX = rotX - (im * rotA);
                        finalY = rotY - (im * rotC);
                    }
                    else
                    {
                        finalX = rotX;
                        finalY = rotY;
                    }

                    if (!(finalX & ofxmask) && !(finalY & ofymask))
                    {
                        color = *(u16*)&bgvram[(tilemapaddr + (((((finalY & ymask) >> 8) << yshift) + ((finalX & xmask) >> 8)) << 1)) & bgvrammask];

                        if (color & 0x8000)
                            drawPixel(&BGOBJLine[i], color, 0x01000000<<bgnum);
                    }
                }

                rotX += rotA;
                rotY += rotC;
            }
        }
        else
        {
            // 256-color bitmap

            pal = (u16*)(tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0]);

            u8 color;

            for (int i = 0; i < 256; i++)
            {
                if (WindowMask[i] & (1<<bgnum))
                {
                    s32 finalX, finalY;
                    if (mosaic)
                    {
                        int im = CurBGXMosaicTable[i];
                        finalX = rotX - (im * rotA);
                        finalY = rotY - (im * rotC);
                    }
                    else
                    {
                        finalX = rotX;
                        finalY = rotY;
                    }

                    if (!(finalX & ofxmask) && !(finalY & ofymask))
                    {
                        color = bgvram[(tilemapaddr + (((finalY & ymask) >> 8) << yshift) + ((finalX & xmask) >> 8)) & bgvrammask];

                        if (color)
                            drawPixel(&BGOBJLine[i], pal[color], 0x01000000<<bgnum);
                    }
                }

                rotX += rotA;
                rotY += rotC;
            }
        }
    }
    else
    {
        // mixed affine/text mode

        u32 coordmask;
        u32 yshift;
        switch (bgcnt & 0xC000)
        {
        case 0x0000: coordmask = 0x07800; yshift = 7; break;
        case 0x4000: coordmask = 0x0F800; yshift = 8; break;
        case 0x8000: coordmask = 0x1F800; yshift = 9; break;
        case 0xC000: coordmask = 0x3F800; yshift = 10; break;
        }

        u32 overflowmask;
        if (bgcnt & 0x2000) overflowmask = 0;
        else                overflowmask = ~(coordmask | 0x7FF);

        pal = (u16*)(tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0]);
        if (CurUnit->Num)
        {
            tilesetaddr = ((bgcnt & 0x003C) << 12);
            tilemapaddr = ((bgcnt & 0x1F00) << 3);
        }
        else
        {
            tilesetaddr = ((CurUnit->DispCnt & 0x07000000) >> 8) + ((bgcnt & 0x003C) << 12);
            tilemapaddr = ((CurUnit->DispCnt & 0x38000000) >> 11) + ((bgcnt & 0x1F00) << 3);
        }

        u16 curtile;
        u16* curpal;
        u8 color;

        yshift -= 3;

        for (int i = 0; i < 256; i++)
        {
            if (WindowMask[i] & (1<<bgnum))
            {
                s32 finalX, finalY;
                if (mosaic)
                {
                    int im = CurBGXMosaicTable[i];
                    finalX = rotX - (im * rotA);
                    finalY = rotY - (im * rotC);
                }
                else
                {
                    finalX = rotX;
                    finalY = rotY;
                }

                if ((!((finalX|finalY) & overflowmask)))
                {
                    curtile = *(u16*)&bgvram[(tilemapaddr + (((((finalY & coordmask) >> 11) << yshift) + ((finalX & coordmask) >> 11)) << 1)) & bgvrammask];

                    if (extpal) curpal = CurUnit->GetBGExtPal(bgnum, curtile>>12);
                    else        curpal = pal;

                    // draw pixel
                    u32 tilexoff = (finalX >> 8) & 0x7;
                    u32 tileyoff = (finalY >> 8) & 0x7;

                    if (curtile & 0x0400) tilexoff = 7-tilexoff;
                    if (curtile & 0x0800) tileyoff = 7-tileyoff;

                    color = bgvram[(tilesetaddr + ((curtile & 0x03FF) << 6) + (tileyoff << 3) + tilexoff) & bgvrammask];

                    if (color)
                        drawPixel(&BGOBJLine[i], curpal[color], 0x01000000<<bgnum);
                }
            }

            rotX += rotA;
            rotY += rotC;
        }
    }

    CurUnit->BGXRefInternal[bgnum-2] += rotB;
    CurUnit->BGYRefInternal[bgnum-2] += rotD;
}

template<bool mosaic, SoftRenderer::DrawPixel drawPixel>
void SoftRenderer::DrawBG_Large(u32 line) // BG is always BG2
{
    u16 bgcnt = CurUnit->BGCnt[2];

    u16* pal;

    // large BG sizes:
    // 0: 512x1024
    // 1: 1024x512
    // 2: 512x256
    // 3: 512x512
    u32 xmask, ymask;
    u32 yshift;
    switch (bgcnt & 0xC000)
    {
    case 0x0000: xmask = 0x1FFFF; ymask = 0x3FFFF; yshift = 9; break;
    case 0x4000: xmask = 0x3FFFF; ymask = 0x1FFFF; yshift = 10; break;
    case 0x8000: xmask = 0x1FFFF; ymask = 0x0FFFF; yshift = 9; break;
    case 0xC000: xmask = 0x1FFFF; ymask = 0x1FFFF; yshift = 9; break;
    }

    u32 ofxmask, ofymask;
    if (bgcnt & 0x2000)
    {
        ofxmask = 0;
        ofymask = 0;
    }
    else
    {
        ofxmask = ~xmask;
        ofymask = ~ymask;
    }

    s16 rotA = CurUnit->BGRotA[0];
    s16 rotB = CurUnit->BGRotB[0];
    s16 rotC = CurUnit->BGRotC[0];
    s16 rotD = CurUnit->BGRotD[0];

    s32 rotX = CurUnit->BGXRefInternal[0];
    s32 rotY = CurUnit->BGYRefInternal[0];

    if (bgcnt & 0x0040)
    {
        // vertical mosaic
        rotX -= (CurUnit->BGMosaicY * rotB);
        rotY -= (CurUnit->BGMosaicY * rotD);
    }

    u8* bgvram;
    u32 bgvrammask;
    CurUnit->GetBGVRAM(bgvram, bgvrammask);

    // 256-color bitmap

    pal = (u16*)(tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0]);

    u8 color;

    for (int i = 0; i < 256; i++)
    {
        if (WindowMask[i] & (1<<2))
        {
            s32 finalX, finalY;
            if (mosaic)
            {
                int im = CurBGXMosaicTable[i];
                finalX = rotX - (im * rotA);
                finalY = rotY - (im * rotC);
            }
            else
            {
                finalX = rotX;
                finalY = rotY;
            }

            if (!(finalX & ofxmask) && !(finalY & ofymask))
            {
                color = bgvram[((((finalY & ymask) >> 8) << yshift) + ((finalX & xmask) >> 8)) & bgvrammask];

                if (color)
                    drawPixel(&BGOBJLine[i], pal[color], 0x01000000<<2);
            }
        }

        rotX += rotA;
        rotY += rotC;
    }

    CurUnit->BGXRefInternal[0] += rotB;
    CurUnit->BGYRefInternal[0] += rotD;
}

// OBJ line buffer:
// * bit0-15: color (bit15=1: direct color, bit15=0: palette index, bit12=0 to indicate extpal)
// * bit16-17: BG-relative priority
// * bit18: non-transparent sprite pixel exists here
// * bit19: X mosaic should be applied here
// * bit24-31: compositor flags

void SoftRenderer::ApplySpriteMosaicX()
{
    // apply X mosaic if needed
    // X mosaic for sprites is applied after all sprites are rendered

    if (CurUnit->OBJMosaicSize[0] == 0) return;

    u32* objLine = OBJLine[CurUnit->Num];

    u8* curOBJXMosaicTable = MosaicTable[CurUnit->OBJMosaicSize[0]].data();

    u32 lastcolor = objLine[0];

    for (u32 i = 1; i < 256; i++)
    {
        u32 currentcolor = objLine[i];

        if (!(lastcolor & currentcolor & 0x100000) || curOBJXMosaicTable[i] == 0)
            lastcolor = currentcolor;
        else
            objLine[i] = lastcolor;
    }
}

template <SoftRenderer::DrawPixel drawPixel>
void SoftRenderer::InterleaveSprites(u32 prio)
{
    u32* objLine = OBJLine[CurUnit->Num];
    const u8* const palBytes = tEngineScratch.ActivePal ? tEngineScratch.ActivePal : &GPU.Palette[CurUnit->Num ? 0x400 : 0];
    u16* pal = (u16*)(palBytes + 0x200);
    const auto& range = OBJPriorityRange[CurUnit->Num][(prio >> 16) & 3];
    // X mosaic can propagate a pixel into another sprite's range and carry its priority.
    const u32 begin = CurUnit->OBJMosaicSize[0] ? 0 : range[0];
    const u32 end = CurUnit->OBJMosaicSize[0] ? 256 : range[1];

    if (CurUnit->DispCnt & 0x80000000)
    {
        u16* extpal = CurUnit->GetOBJExtPal();

        for (u32 i = begin; i < end; i++)
        {
            if ((objLine[i] & 0x70000) != prio) continue;
            if (!(WindowMask[i] & 0x10))        continue;

            u16 color;
            u32 pixel = objLine[i];

            if (pixel & 0x8000)
                color = pixel & 0x7FFF;
            else if (pixel & 0x1000)
                color = pal[pixel & 0xFF];
            else
                color = extpal[pixel & 0xFFF];

            drawPixel(&BGOBJLine[i], color, pixel & 0xFF000000);
        }
    }
    else
    {
        // optimized no-extpal version

        for (u32 i = begin; i < end; i++)
        {
            if ((objLine[i] & 0x70000) != prio) continue;
            if (!(WindowMask[i] & 0x10))        continue;

            u16 color;
            u32 pixel = objLine[i];

            if (pixel & 0x8000)
                color = pixel & 0x7FFF;
            else
                color = pal[pixel & 0xFF];

            drawPixel(&BGOBJLine[i], color, pixel & 0xFF000000);
        }
    }
}

#define DoDrawSprite(type, ...) \
    if (iswin) \
    { \
        DrawSprite_##type<true>(__VA_ARGS__); \
    } \
    else \
    { \
        DrawSprite_##type<false>(__VA_ARGS__); \
    }

void SoftRenderer::DrawSprites(u32 line, Unit* unit)
{
#ifdef __vita__
    PpuSample sample(GPU, unit->Num, line, true);
#endif
    CurUnit = unit;
    const u32 num = CurUnit->Num;
    PpuAsyncState* st = GetPpuState(this);
    const u8* const activeOamBytes = tInPpuWorker
        ? (tEngineScratch.ActiveOAM ? tEngineScratch.ActiveOAM : st->OamRing[num][0])
        : &GPU.OAM[num ? 0x400 : 0];
    if (!tInPpuWorker)
        tEngineScratch.ActiveOAM = activeOamBytes;

    if (line == 0)
    {
        // reset those counters here
        // TODO: find out when those are supposed to be reset
        // it would make sense to reset them at the end of VBlank
        // however, sprites are rendered one scanline in advance
        // so they need to be reset a bit earlier

        CurUnit->OBJMosaicY = 0;
        CurUnit->OBJMosaicYCount = 0;

        // ssrecomp: the sprites of the frame being drawn (the game changes OAM for the next
        // one before this frame is shown).
        memcpy(OAMSnap[num], activeOamBytes, 0x400);
    }

    if (!(CurUnit->DispCnt & 0x1000))
    {
        if (st) st->CurSpriteRevision[num] = 0;
        if (!OBJLineZero[num]) { memset(OBJLine[num], 0, 256*4); OBJLineZero[num] = true; }
        if (!OBJWinZero[num]) { memset(OBJWindow[num], 0, 256); OBJWinZero[num] = true; }
        return;
    }

    if (!tInPpuWorker && st)
        SyncEngineObjVramAndOam(st, GPU, num, activeOamBytes);

    const u32 mosaicY = CurUnit->OBJMosaicY;
    SpriteCache* cache = (st && line < 192) ? &st->SpriteLines[num][line] : nullptr;
    if (cache && cache->valid && cache->epoch == st->SpriteEpoch[num] &&
        cache->dispCnt == CurUnit->DispCnt && cache->mosaicY == mosaicY)
    {
        st->CurSpriteRevision[num] = cache->revision;
        if (cache->hasObj)
            memcpy(OBJLine[num], st->SpriteObjPool[num][line], sizeof(OBJLine[num]));
        else if (!OBJLineZero[num])
            memset(OBJLine[num], 0, sizeof(OBJLine[num]));
        OBJLineZero[num] = !cache->hasObj;
        if (cache->hasWin)
            memcpy(OBJWindow[num], st->SpriteWinPool[num][line], sizeof(OBJWindow[num]));
        else if (!OBJWinZero[num])
            memset(OBJWindow[num], 0, sizeof(OBJWindow[num]));
        OBJWinZero[num] = !cache->hasWin;
        OBJPriorityRange[num] = cache->priorityRange;
        return;
    }

    DrawSpritesLine(line);
    const bool hasObj = !OBJLineZero[num];
    const bool hasWin = !OBJWinZero[num];
    u32 revision = 0;
    if (st && (hasObj || hasWin))
    {
        // Keep the old revision when an OAM or VRAM write leaves this line's pixels
        // intact. Check the pixels exactly and only after the sprite cache misses.
        if (cache && cache->valid && cache->hasObj == hasObj && cache->hasWin == hasWin &&
            (!hasObj || memcmp(st->SpriteObjPool[num][line], OBJLine[num], sizeof(OBJLine[num])) == 0) &&
            (!hasWin || memcmp(st->SpriteWinPool[num][line], OBJWindow[num], sizeof(OBJWindow[num])) == 0))
        {
            revision = cache->revision;
        }
        else
        {
            if (++st->NextSpriteRevision[num] == 0)
            {
                for (auto& state : st->Cache[num]) state.valid = 0;
                for (auto& state : st->SpriteLines[num]) state.valid = false;
                st->NextSpriteRevision[num] = 1;
            }
            revision = st->NextSpriteRevision[num];
            if (cache && hasObj) memcpy(st->SpriteObjPool[num][line], OBJLine[num], sizeof(OBJLine[num]));
            if (cache && hasWin) memcpy(st->SpriteWinPool[num][line], OBJWindow[num], sizeof(OBJWindow[num]));
        }
    }
    if (st) st->CurSpriteRevision[num] = revision;
    if (cache)
    {
        cache->revision = revision;
        cache->epoch = st->SpriteEpoch[num];
        cache->dispCnt = CurUnit->DispCnt;
        cache->mosaicY = mosaicY;
        cache->priorityRange = OBJPriorityRange[num];
        cache->hasObj = hasObj;
        cache->hasWin = hasWin;
        cache->valid = true;
    }
}

void SoftRenderer::DrawSpritesLine(u32 line)
{
    const u32 num = CurUnit->Num;
    for (auto& range : OBJPriorityRange[num]) range = {256, 0};
    if (!OBJLineZero[num]) { memset(OBJLine[num], 0, 256*4); OBJLineZero[num] = true; }
    if (!OBJWinZero[num]) { memset(OBJWindow[num], 0, 256); OBJWinZero[num] = true; }
    if (!(CurUnit->DispCnt & 0x1000)) return;

    const u8* const oamBytes = tEngineScratch.ActiveOAM ? tEngineScratch.ActiveOAM : &GPU.OAM[num ? 0x400 : 0];
    tEngineScratch.ActiveOAM = oamBytes;
    const u16* const oam = (const u16*)oamBytes;

    const s32 spritewidth[16] =
    {
        8, 16, 8, 8,
        16, 32, 8, 8,
        32, 32, 16, 8,
        64, 64, 32, 8
    };
    const s32 spriteheight[16] =
    {
        8, 8, 16, 8,
        16, 8, 32, 8,
        32, 16, 32, 8,
        64, 32, 64, 8
    };

    // ssrecomp: the sprites sorted by priority in one pass, instead of four passes over
    // all 128; each priority's sprites keep their order (128 down to 0).
    u8 byPrio[4][128];
    int numByPrio[4] = {0, 0, 0, 0};
    PpuAsyncState* const st = GetPpuState(this);
    if (st && st->ActiveSpritesValid[num])
    {
        const int count = st->NumActiveSprites[num];
        const ActiveOamEntry* const entries = st->ActiveSprites[num];
        for (int k = 0; k < count; k++)
        {
            const ActiveOamEntry e = entries[k];
            if (((line - e.y0) & 0xFFu) >= e.height) continue;
            byPrio[e.prio][numByPrio[e.prio]++] = e.sprnum;
        }
    }
    else
    {
        // Those not on this line (by the tests below) are left out here already.
        for (int sprnum = 127; sprnum >= 0; sprnum--)
        {
            const u16* attrib = &oam[sprnum*4];
            if ((attrib[0] & 0x0300) == 0x0200) continue; // disabled
            u32 height = spriteheight[(attrib[0] >> 14) | ((attrib[1] & 0xC000) >> 12)];
            if ((attrib[0] & 0x0300) == 0x0300) height <<= 1; // double size
            if (((line - (attrib[0] & 0xFF)) & 0xFF) >= height) continue;
            const int prio = (attrib[2] >> 10) & 0x3;
            byPrio[prio][numByPrio[prio]++] = sprnum;
        }
    }

    for (int prio = 3; prio >= 0; prio--)
    {
        for (int k = 0; k < numByPrio[prio]; k++)
        {
            const int sprnum = byPrio[prio][k];
            const u16* attrib = &oam[sprnum*4];

            bool iswin = (((attrib[0] >> 10) & 0x3) == 2);

            u32 sprline;
            if ((attrib[0] & 0x1000) && !iswin)
            {
                // apply Y mosaic
                sprline = CurUnit->OBJMosaicY;
            }
            else
                sprline = line;

            const bool affine = attrib[0] & 0x0100;
            const bool doubled = affine && (attrib[0] & 0x0200);
            const u32 sizeparam = (attrib[0] >> 14) | ((attrib[1] & 0xC000) >> 12);
            const s32 width = spritewidth[sizeparam];
            const s32 height = spriteheight[sizeparam];
            const s32 boundwidth = width << doubled;
            const s32 boundheight = height << doubled;
            const u32 ypos = (sprline - (attrib[0] & 0xFF)) & 0xFF;
            const s32 xpos = static_cast<s32>(static_cast<u32>(attrib[1]) << 23) >> 23;
            if (xpos <= -boundwidth)
                continue;

            if (iswin)
                OBJWinZero[num] = false;
            else
            {
                OBJLineZero[num] = false;
                auto& range = OBJPriorityRange[num][prio];
                range[0] = std::min<int>(range[0], std::max(0, xpos));
                range[1] = std::max<int>(range[1], std::min(256, xpos + boundwidth));
            }
            if (affine)
            {
                DoDrawSprite(Rotscale, sprnum, boundwidth, boundheight, width, height, xpos, ypos);
            }
            else
            {
                DoDrawSprite(Normal, sprnum, width, height, xpos, ypos);
            }
        }
    }
}

template<bool window>
void SoftRenderer::DrawSprite_Rotscale(u32 num, u32 boundwidth, u32 boundheight, u32 width, u32 height, s32 xpos, s32 ypos)
{
    u16* oam = (u16*)(tEngineScratch.ActiveOAM ? tEngineScratch.ActiveOAM : &GPU.OAM[CurUnit->Num ? 0x400 : 0]);
    u16* attrib = &oam[num * 4];
    u16* rotparams = &oam[(((attrib[1] >> 9) & 0x1F) * 16) + 3];

    u32 pixelattr = ((attrib[2] & 0x0C00) << 6) | 0xC0000;
    u32 tilenum = attrib[2] & 0x03FF;
    u32 spritemode = window ? 0 : ((attrib[0] >> 10) & 0x3);

    u32 ytilefactor;

    u8* objvram;
    u32 objvrammask;
    CurUnit->GetOBJVRAM(objvram, objvrammask);

    u32* objLine = OBJLine[CurUnit->Num];
    u8* objWindow = OBJWindow[CurUnit->Num];

    s32 centerX = boundwidth >> 1;
    s32 centerY = boundheight >> 1;

    if ((attrib[0] & 0x1000) && !window)
    {
        // apply Y mosaic
        pixelattr |= 0x100000;
    }

    u32 xoff;
    if (xpos >= 0)
    {
        xoff = 0;
        if ((xpos+boundwidth) > 256)
            boundwidth = 256-xpos;
    }
    else
    {
        xoff = -xpos;
        xpos = 0;
    }

    s16 rotA = (s16)rotparams[0];
    s16 rotB = (s16)rotparams[4];
    s16 rotC = (s16)rotparams[8];
    s16 rotD = (s16)rotparams[12];

    s32 rotX = ((xoff-centerX) * rotA) + ((ypos-centerY) * rotB) + (width << 7);
    s32 rotY = ((xoff-centerX) * rotC) + ((ypos-centerY) * rotD) + (height << 7);

    width <<= 8;
    height <<= 8;

    u16 color = 0; // transparent in all cases

    if (spritemode == 3)
    {
        u32 alpha = attrib[2] >> 12;
        if (!alpha) return;
        alpha++;

        pixelattr |= (0xC0000000 | (alpha << 24));

        u32 pixelsaddr;
        if (CurUnit->DispCnt & 0x40)
        {
            if (CurUnit->DispCnt & 0x20)
            {
                // 'reserved'
                // draws nothing

                return;
            }
            else
            {
                pixelsaddr = tilenum << (7 + ((CurUnit->DispCnt >> 22) & 0x1));
                ytilefactor = ((width >> 8) * 2);
            }
        }
        else
        {
            if (CurUnit->DispCnt & 0x20)
            {
                pixelsaddr = ((tilenum & 0x01F) << 4) + ((tilenum & 0x3E0) << 7);
                ytilefactor = (256 * 2);
            }
            else
            {
                pixelsaddr = ((tilenum & 0x00F) << 4) + ((tilenum & 0x3F0) << 7);
                ytilefactor = (128 * 2);
            }
        }

        for (; xoff < boundwidth;)
        {
            if ((u32)rotX < width && (u32)rotY < height)
            {
                color = *(u16*)&objvram[(pixelsaddr + ((rotY >> 8) * ytilefactor) + ((rotX >> 8) << 1)) & objvrammask];

                if (color & 0x8000)
                {
                    if (window) objWindow[xpos] = 1;
                    else        objLine[xpos] = color | pixelattr;
                }
                else if (!window)
                {
                    if (objLine[xpos] == 0)
                        objLine[xpos] = pixelattr & 0x180000;
                }
            }

            rotX += rotA;
            rotY += rotC;
            xoff++;
            xpos++;
        }
    }
    else
    {
        u32 pixelsaddr = tilenum;
        if (CurUnit->DispCnt & 0x10)
        {
            pixelsaddr <<= ((CurUnit->DispCnt >> 20) & 0x3);
            ytilefactor = (width >> 11) << ((attrib[0] & 0x2000) ? 1:0);
        }
        else
        {
            ytilefactor = 0x20;
        }

        if (spritemode == 1) pixelattr |= 0x80000000;
        else                 pixelattr |= 0x10000000;

        ytilefactor <<= 5;
        pixelsaddr <<= 5;

        if (attrib[0] & 0x2000)
        {
            // 256-color

            if (!window)
            {
                if (!(CurUnit->DispCnt & 0x80000000))
                    pixelattr |= 0x1000;
                else
                    pixelattr |= ((attrib[2] & 0xF000) >> 4);
            }

            for (; xoff < boundwidth;)
            {
                if ((u32)rotX < width && (u32)rotY < height)
                {
                    color = objvram[(pixelsaddr + ((rotY>>11)*ytilefactor) + ((rotY&0x700)>>5) + ((rotX>>11)*64) + ((rotX&0x700)>>8)) & objvrammask];

                    if (color)
                    {
                        if (window) objWindow[xpos] = 1;
                        else        objLine[xpos] = color | pixelattr;
                    }
                    else if (!window)
                    {
                        if (objLine[xpos] == 0)
                            objLine[xpos] = pixelattr & 0x180000;
                    }
                }

                rotX += rotA;
                rotY += rotC;
                xoff++;
                xpos++;
            }
        }
        else
        {
            // 16-color
            if (!window)
            {
                pixelattr |= 0x1000;
                pixelattr |= ((attrib[2] & 0xF000) >> 8);
            }

            for (; xoff < boundwidth;)
            {
                if ((u32)rotX < width && (u32)rotY < height)
                {
                    color = objvram[(pixelsaddr + ((rotY>>11)*ytilefactor) + ((rotY&0x700)>>6) + ((rotX>>11)*32) + ((rotX&0x700)>>9)) & objvrammask];
                    if (rotX & 0x100)
                        color >>= 4;
                    else
                        color &= 0x0F;

                    if (color)
                    {
                        if (window) objWindow[xpos] = 1;
                        else        objLine[xpos] = color | pixelattr;
                    }
                    else if (!window)
                    {
                        if (objLine[xpos] == 0)
                            objLine[xpos] = pixelattr & 0x180000;
                    }
                }

                rotX += rotA;
                rotY += rotC;
                xoff++;
                xpos++;
            }
        }
    }
}

template<bool window>
void SoftRenderer::DrawSprite_Normal(u32 num, u32 width, u32 height, s32 xpos, s32 ypos)
{
    u16* oam = (u16*)(tEngineScratch.ActiveOAM ? tEngineScratch.ActiveOAM : &GPU.OAM[CurUnit->Num ? 0x400 : 0]);
    u16* attrib = &oam[num * 4];

    u32 pixelattr = ((attrib[2] & 0x0C00) << 6) | 0xC0000;
    u32 tilenum = attrib[2] & 0x03FF;
    u32 spritemode = window ? 0 : ((attrib[0] >> 10) & 0x3);

    u32 wmask = width - 8; // really ((width - 1) & ~0x7)

    if ((attrib[0] & 0x1000) && !window)
    {
        // apply Y mosaic
        pixelattr |= 0x100000;
    }

    u8* objvram;
    u32 objvrammask;
    CurUnit->GetOBJVRAM(objvram, objvrammask);

    u32* objLine = OBJLine[CurUnit->Num];
    u8* objWindow = OBJWindow[CurUnit->Num];

    // yflip
    if (attrib[1] & 0x2000)
        ypos = height-1 - ypos;

    u32 xoff;
    u32 xend = width;
    if (xpos >= 0)
    {
        xoff = 0;
        if ((xpos+xend) > 256)
            xend = 256-xpos;
    }
    else
    {
        xoff = -xpos;
        xpos = 0;
    }

    u16 color = 0; // transparent in all cases

    if (spritemode == 3)
    {
        // bitmap sprite

        u32 alpha = attrib[2] >> 12;
        if (!alpha) return;
        alpha++;

        pixelattr |= (0xC0000000 | (alpha << 24));

        u32 pixelsaddr = tilenum;
        if (CurUnit->DispCnt & 0x40)
        {
            if (CurUnit->DispCnt & 0x20)
            {
                // 'reserved'
                // draws nothing

                return;
            }
            else
            {
                pixelsaddr <<= (7 + ((CurUnit->DispCnt >> 22) & 0x1));
                pixelsaddr += (ypos * width * 2);
            }
        }
        else
        {
            if (CurUnit->DispCnt & 0x20)
            {
                pixelsaddr = ((tilenum & 0x01F) << 4) + ((tilenum & 0x3E0) << 7);
                pixelsaddr += (ypos * 256 * 2);
            }
            else
            {
                pixelsaddr = ((tilenum & 0x00F) << 4) + ((tilenum & 0x3F0) << 7);
                pixelsaddr += (ypos * 128 * 2);
            }
        }

        s32 pixelstride;

        if (attrib[1] & 0x1000) // xflip
        {
            pixelsaddr += ((width-1) << 1);
            pixelsaddr -= (xoff << 1);
            pixelstride = -2;
        }
        else
        {
            pixelsaddr += (xoff << 1);
            pixelstride = 2;
        }

        for (; xoff < xend;)
        {
            color = *(u16*)&objvram[pixelsaddr & objvrammask];

            pixelsaddr += pixelstride;

            if (color & 0x8000)
            {
                if (window) objWindow[xpos] = 1;
                else        objLine[xpos] = color | pixelattr;
            }
            else if (!window)
            {
                if (objLine[xpos] == 0)
                    objLine[xpos] = pixelattr & 0x180000;
            }

            xoff++;
            xpos++;
        }
    }
    else
    {
        u32 pixelsaddr = tilenum;
        if (CurUnit->DispCnt & 0x10)
        {
            pixelsaddr <<= ((CurUnit->DispCnt >> 20) & 0x3);
            pixelsaddr += ((ypos >> 3) * (width >> 3)) << ((attrib[0] & 0x2000) ? 1:0);
        }
        else
        {
            pixelsaddr += ((ypos >> 3) * 0x20);
        }

        if (spritemode == 1) pixelattr |= 0x80000000;
        else                 pixelattr |= 0x10000000;

        if (attrib[0] & 0x2000)
        {
            // 256-color
            pixelsaddr <<= 5;
            pixelsaddr += ((ypos & 0x7) << 3);
            s32 pixelstride;

            if (!window)
            {
                if (!(CurUnit->DispCnt & 0x80000000))
                    pixelattr |= 0x1000;
                else
                    pixelattr |= ((attrib[2] & 0xF000) >> 4);
            }

            if (attrib[1] & 0x1000) // xflip
            {
                pixelsaddr += (((width-1) & wmask) << 3);
                pixelsaddr += ((width-1) & 0x7);
                pixelsaddr -= ((xoff & wmask) << 3);
                pixelsaddr -= (xoff & 0x7);
                pixelstride = -1;
            }
            else
            {
                pixelsaddr += ((xoff & wmask) << 3);
                pixelsaddr += (xoff & 0x7);
                pixelstride = 1;
            }

            for (; xoff < xend;)
            {
                color = objvram[pixelsaddr & objvrammask];

                pixelsaddr += pixelstride;

                if (color)
                {
                    if (window) objWindow[xpos] = 1;
                    else        objLine[xpos] = color | pixelattr;
                }
                else if (!window)
                {
                    if (objLine[xpos] == 0)
                        objLine[xpos] = pixelattr & 0x180000;
                }

                xoff++;
                xpos++;
                if (!(xoff & 0x7)) pixelsaddr += (56 * pixelstride);
            }
        }
        else
        {
            // 16-color
            pixelsaddr <<= 5;
            pixelsaddr += ((ypos & 0x7) << 2);
            s32 pixelstride;

            if (!window)
            {
                pixelattr |= 0x1000;
                pixelattr |= ((attrib[2] & 0xF000) >> 8);
            }

            // TODO: optimize VRAM access!!
            // TODO: do xflip better? the 'two pixels per byte' thing makes it a bit shitty

            if (attrib[1] & 0x1000) // xflip
            {
                pixelsaddr += (((width-1) & wmask) << 2);
                pixelsaddr += (((width-1) & 0x7) >> 1);
                pixelsaddr -= ((xoff & wmask) << 2);
                pixelsaddr -= ((xoff & 0x7) >> 1);
                pixelstride = -1;
            }
            else
            {
                pixelsaddr += ((xoff & wmask) << 2);
                pixelsaddr += ((xoff & 0x7) >> 1);
                pixelstride = 1;
            }

            for (; xoff < xend;)
            {
                if (attrib[1] & 0x1000)
                {
                    if (xoff & 0x1) { color = objvram[pixelsaddr & objvrammask] & 0x0F; pixelsaddr--; }
                    else              color = objvram[pixelsaddr & objvrammask] >> 4;
                }
                else
                {
                    if (xoff & 0x1) { color = objvram[pixelsaddr & objvrammask] >> 4; pixelsaddr++; }
                    else              color = objvram[pixelsaddr & objvrammask] & 0x0F;
                }

                if (color)
                {
                    if (window) objWindow[xpos] = 1;
                    else        objLine[xpos] = color | pixelattr;
                }
                else if (!window)
                {
                    if (objLine[xpos] == 0)
                        objLine[xpos] = pixelattr & 0x180000;
                }

                xoff++;
                xpos++;
                if (!(xoff & 0x7)) pixelsaddr += ((attrib[1] & 0x1000) ? -28 : 28);
            }
        }
    }
}

namespace
{

PpuAsyncState* FindPpuStateByRenderer(const Renderer2D* r) noexcept
{
    if (!r) return nullptr;
    if (gPpuSlots[0].Ptr.load(std::memory_order_acquire) == (const SoftRenderer*)r)
        return gPpuSlots[0].State;
    for (int i = 1; i < kMaxPpuSlots; i++)
    {
        if (gPpuSlots[i].Ptr.load(std::memory_order_acquire) == (const SoftRenderer*)r)
            return gPpuSlots[i].State;
    }
    return nullptr;
}

inline void SignalWakePpuWorker(PpuAsyncState* st, u32 num) noexcept
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (st->WorkerWaiting[num].load(std::memory_order_seq_cst) == 1)
    {
        if (st->WorkerWaiting[num].exchange(0, std::memory_order_acq_rel) == 1)
            Platform::Semaphore_Post(st->WakeSema[num]);
    }
}

inline void WaitPpuWorkerLine(PpuAsyncState* st, u32 num, int targetLine) noexcept
{
    if (st->CompletedLine[num].load(std::memory_order_acquire) >= targetLine)
        return;

    SignalWakePpuWorker(st, num);
    for (int spin = 0; spin < 512; spin++)
    {
        if (st->CompletedLine[num].load(std::memory_order_acquire) >= targetLine)
            return;
        PpuCpuRelax();
    }

    while (st->CompletedLine[num].load(std::memory_order_acquire) < targetLine)
    {
        SignalWakePpuWorker(st, num);
        st->DrainWaiting[num].store(1, std::memory_order_seq_cst);
        if (st->CompletedLine[num].load(std::memory_order_seq_cst) >= targetLine)
        {
            st->DrainWaiting[num].store(0, std::memory_order_relaxed);
            break;
        }
        Platform::Semaphore_Wait(st->DoneSema[num]);
        st->DrainWaiting[num].store(0, std::memory_order_relaxed);
    }
}

inline void CopyUnitToWorker(Unit& dst, const Unit& src) noexcept
{
    const size_t len = UnitRegsLen(&src);
    if (len <= kMaxUnitRegsBytes)
        memcpy(&dst.DispCnt, &src.DispCnt, len);
    dst.Enabled = src.Enabled;
    dst.Win0Active = src.Win0Active;
    dst.Win1Active = src.Win1Active;
    dst.BGMosaicY = src.BGMosaicY;
    dst.BGMosaicYMax = src.BGMosaicYMax;
    dst.OBJMosaicYCount = src.OBJMosaicYCount;
    dst.OBJMosaicY = src.OBJMosaicY;
    dst.OBJMosaicYMax = src.OBJMosaicYMax;
    dst.BGXRefInternal[0] = src.BGXRefInternal[0];
    dst.BGXRefInternal[1] = src.BGXRefInternal[1];
    dst.BGYRefInternal[0] = src.BGYRefInternal[0];
    dst.BGYRefInternal[1] = src.BGYRefInternal[1];
    dst.CaptureLatch = src.CaptureLatch;
}

inline void CopyWorkerEvolvedBack(Unit& dst, const Unit& src) noexcept
{
    // Bit 0 (Y-in-window) is owned by Core 0 CheckWindows() across lines 0..262;
    // only bit 1 (X-in-window) evolves inside worker CalculateWindowMask().
    dst.Win0Active = (dst.Win0Active & ~0x2u) | (src.Win0Active & 0x2u);
    dst.Win1Active = (dst.Win1Active & ~0x2u) | (src.Win1Active & 0x2u);
    dst.BGMosaicY = src.BGMosaicY;
    dst.BGMosaicYMax = src.BGMosaicYMax;
    dst.OBJMosaicYCount = src.OBJMosaicYCount;
    dst.OBJMosaicY = src.OBJMosaicY;
    dst.OBJMosaicYMax = src.OBJMosaicYMax;
    dst.BGXRefInternal[0] = src.BGXRefInternal[0];
    dst.BGXRefInternal[1] = src.BGXRefInternal[1];
    dst.BGYRefInternal[0] = src.BGYRefInternal[0];
    dst.BGYRefInternal[1] = src.BGYRefInternal[1];
}

void PpuWorkerMain(PpuAsyncState* st, u32 num) noexcept
{
    SsrHelperThreadStart((int)(6 + num));
    tInPpuWorker = true;
    tCurPpuState = st;

    u64 workerGen = 0;
    int nextLine = 0;
    u32 workerPalSeq = ~0u;
    u32 workerOamSeq = ~0u;

    for (;;)
    {
        const u64 gen = st->FrameGen[num].load(std::memory_order_acquire);
        if (gen != workerGen)
        {
            workerGen = gen;
            nextLine = 0;
        }

        const int pub = (nextLine < 192) ? st->PublishedLine[num].load(std::memory_order_acquire) : -1;
        if (nextLine >= 192 || nextLine > pub)
        {
            for (int spin = 0; spin < 256; spin++)
            {
                if (st->Shutdown.load(std::memory_order_acquire))
                    break;
                const u64 g2 = st->FrameGen[num].load(std::memory_order_acquire);
                if (g2 != workerGen)
                {
                    workerGen = g2;
                    nextLine = 0;
                    break;
                }
                if (nextLine < 192 && nextLine <= st->PublishedLine[num].load(std::memory_order_acquire))
                    break;
                PpuCpuRelax();
            }

            const u64 g3 = st->FrameGen[num].load(std::memory_order_acquire);
            if (g3 != workerGen)
            {
                workerGen = g3;
                nextLine = 0;
                continue;
            }
            const int pubNow = st->PublishedLine[num].load(std::memory_order_acquire);
            if (nextLine < 192 && nextLine <= pubNow)
                continue;
            if (st->Shutdown.load(std::memory_order_acquire))
                break;

            st->WorkerWaiting[num].store(1, std::memory_order_seq_cst);
            const u64 gCheck = st->FrameGen[num].load(std::memory_order_seq_cst);
            const int pubCheck = st->PublishedLine[num].load(std::memory_order_seq_cst);
            if (st->Shutdown.load(std::memory_order_seq_cst) ||
                gCheck != workerGen ||
                (nextLine < 192 && nextLine <= pubCheck))
            {
                st->WorkerWaiting[num].store(0, std::memory_order_relaxed);
                continue;
            }
            Platform::Semaphore_Wait(st->WakeSema[num]);
            st->WorkerWaiting[num].store(0, std::memory_order_relaxed);
            continue;
        }

        Unit* const wu = &st->WorkerUnit[num];

        const int curPub = st->PublishedLine[num].load(std::memory_order_acquire);
        while (nextLine < 192 && nextLine <= curPub)
        {
            const LineRegSnap& snap = st->LineSnaps[num][nextLine];
            const u32 palSlot = snap.PalSlot & PpuAsyncState::kSnapRingMask;
            const u8* const palBytes = st->PalRing[num][palSlot];
            const u32 linePalSeq = st->PalRingSeq[num][palSlot];
            if (workerPalSeq != linePalSeq || !st->Pal32Valid[num])
            {
                workerPalSeq = linePalSeq;
                if (!st->Pal32Valid[num] || memcmp(st->LastPalBytes[num], palBytes, 0x400) != 0)
                {
                    memcpy(st->LastPalBytes[num], palBytes, 0x400);
                    RefreshPal32(st, num, palBytes);
                    st->CacheEpoch[num]++;
                }
            }

            const u32 oamSlot = snap.OamSlot & PpuAsyncState::kSnapRingMask;
            const u8* const oamBytes = st->OamRing[num][oamSlot];
            const u32 lineOamSeq = st->OamRingSeq[num][oamSlot];
            if (workerOamSeq != lineOamSeq || !st->ActiveSpritesValid[num])
            {
                workerOamSeq = lineOamSeq;
                if (!st->ActiveSpritesValid[num] || memcmp(st->LastOamBytes[num], oamBytes, 0x400) != 0)
                {
                    memcpy(st->LastOamBytes[num], oamBytes, 0x400);
                    RebuildActiveSprites(st, num, oamBytes);
                    st->SpriteEpoch[num]++;
                }
            }

            tEngineScratch.ActivePal = palBytes;
            tEngineScratch.ActiveOAM = oamBytes;

            if (snap.RegsCopied)
            {
                const size_t regsLen = UnitRegsLen(wu);
                if (regsLen <= kMaxUnitRegsBytes)
                {
                    const u32 oldWin0 = wu->Win0Active;
                    const u32 oldWin1 = wu->Win1Active;
                    const s32 oldRx0 = wu->BGXRefInternal[0], oldRx1 = wu->BGXRefInternal[1];
                    const s32 oldRy0 = wu->BGYRefInternal[0], oldRy1 = wu->BGYRefInternal[1];
                    const u8 oldBgMY = wu->BGMosaicY, oldBgMYM = wu->BGMosaicYMax;
                    const u8 oldObjMYC = wu->OBJMosaicYCount, oldObjMY = wu->OBJMosaicY, oldObjMYM = wu->OBJMosaicYMax;

                    memcpy(&wu->DispCnt, snap.Regs, regsLen);

                    wu->Win0Active = (oldWin0 & 0x2u) | (wu->Win0Active & ~0x2u);
                    wu->Win1Active = (oldWin1 & 0x2u) | (wu->Win1Active & ~0x2u);
                    wu->BGXRefInternal[0] = (snap.HasNewRefMask & 1) ? snap.NewRef[0] : oldRx0;
                    wu->BGXRefInternal[1] = (snap.HasNewRefMask & 2) ? snap.NewRef[1] : oldRx1;
                    wu->BGYRefInternal[0] = (snap.HasNewRefMask & 4) ? snap.NewRef[2] : oldRy0;
                    wu->BGYRefInternal[1] = (snap.HasNewRefMask & 8) ? snap.NewRef[3] : oldRy1;
                    wu->BGMosaicY = oldBgMY;
                    wu->BGMosaicYMax = oldBgMYM;
                    wu->OBJMosaicYCount = oldObjMYC;
                    wu->OBJMosaicY = oldObjMY;
                    wu->OBJMosaicYMax = oldObjMYM;
                }
            }
            else if (snap.HasNewRefMask)
            {
                if (snap.HasNewRefMask & 1) wu->BGXRefInternal[0] = snap.NewRef[0];
                if (snap.HasNewRefMask & 2) wu->BGXRefInternal[1] = snap.NewRef[1];
                if (snap.HasNewRefMask & 4) wu->BGYRefInternal[0] = snap.NewRef[2];
                if (snap.HasNewRefMask & 8) wu->BGYRefInternal[1] = snap.NewRef[3];
            }
            wu->Enabled = snap.Enabled;

            st->Owner->DrawScanline((u32)nextLine, wu);
            if (nextLine < 191)
                st->Owner->DrawSprites((u32)(nextLine + 1), wu);

            // The producer consults these cursors only when the corresponding
            // snapshot changes. CompletedLine still publishes every scanline.
            if (nextLine == 0 || snap.PalSlot != st->LineSnaps[num][nextLine - 1].PalSlot)
                st->WorkerPalReadIdx[num].store(snap.PalSlot, std::memory_order_release);
            if (nextLine == 0 || snap.OamSlot != st->LineSnaps[num][nextLine - 1].OamSlot)
                st->WorkerOamReadIdx[num].store(snap.OamSlot, std::memory_order_release);
            st->CompletedLine[num].store(nextLine, std::memory_order_release);
            nextLine++;
        }

        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (st->DrainWaiting[num].load(std::memory_order_seq_cst) == 1)
        {
            if (st->CompletedLine[num].load(std::memory_order_acquire) >=
                st->PublishedLine[num].load(std::memory_order_acquire))
            {
                if (st->DrainWaiting[num].exchange(0, std::memory_order_acq_rel) == 1)
                    Platform::Semaphore_Post(st->DoneSema[num]);
            }
        }
    }

    tEngineScratch.ActivePal = nullptr;
    tEngineScratch.ActiveOAM = nullptr;
    tCurPpuState = nullptr;
    tInPpuWorker = false;
}

inline void EnsurePpuWorker(PpuAsyncState* st, u32 num)
{
    if (!st->Worker[num])
    {
        st->WakeSema[num] = Platform::Semaphore_Create();
        st->DoneSema[num] = Platform::Semaphore_Create();
        st->Worker[num] = Platform::Thread_Create([st, num]() { PpuWorkerMain(st, num); });
    }
}

inline void FillLineSnap(PpuAsyncState* st, GPU& gpu, u32 num, u32 line, u32* dstLine, bool trackRefDelta) noexcept
{
    const Unit& u = (num == 0) ? gpu.GPU2D_A : gpu.GPU2D_B;
    if (num == 0)
    {
        if (line == 0) st->last3DReader = -1;
        if ((u.DispCnt & 8u) || u.CaptureLatch) st->last3DReader = (int)line;
    }
    LineRegSnap& snap = st->LineSnaps[num][line];
    const u32 curRegSeq = rc_gpu2d_reg_seq[num];
    if (line == 0 || st->SnapRegSeq[num] != curRegSeq)
    {
        const size_t regsLen = UnitRegsLen(&u);
        if (regsLen <= kMaxUnitRegsBytes)
            memcpy(snap.Regs, &u.DispCnt, regsLen);
        st->SnapRegSeq[num] = curRegSeq;
        snap.RegsCopied = true;
    }
    else
    {
        snap.RegsCopied = false;
    }
    snap.Dst = dstLine;
    snap.RenderXPos = (num == 0) ? gpu.GPU3D.GetRenderXPos() : 0;
    snap.Enabled = u.Enabled;
    u8 mask = 0;
    if (trackRefDelta)
    {
        mask = st->PendingBgRefMask[num];
        if (mask)
        {
            if (mask & 1) snap.NewRef[0] = u.BGXRefInternal[0];
            if (mask & 2) snap.NewRef[1] = u.BGXRefInternal[1];
            if (mask & 4) snap.NewRef[2] = u.BGYRefInternal[0];
            if (mask & 8) snap.NewRef[3] = u.BGYRefInternal[1];
            st->PendingBgRefMask[num] = 0;
        }
    }
    else
    {
        st->PendingBgRefMask[num] = 0;
    }
    snap.HasNewRefMask = mask;
    snap.PalSlot = st->PalWriteIdx[num];
    snap.OamSlot = st->OamWriteIdx[num];
}

inline void SyncVramCoherentForEngine(PpuAsyncState* st, GPU& gpu, u32 num) noexcept
{
    if (num == 0)
    {
        if (st->LastBgVramSeq[0] != melonDS::rc_vram2d_bg_seq[0])
        {
            auto bgDirty = gpu.VRAMDirty_ABG.DeriveState(gpu.VRAMMap_ABG, gpu);
            bool changed = gpu.MakeVRAMFlat_ABGCoherent(bgDirty);
            auto bgExtPalDirty = gpu.VRAMDirty_ABGExtPal.DeriveState(gpu.VRAMMap_ABGExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_ABGExtPalCoherent(bgExtPalDirty);
            auto objExtPalDirty = gpu.VRAMDirty_AOBJExtPal.DeriveState(&gpu.VRAMMap_AOBJExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_AOBJExtPalCoherent(objExtPalDirty);
            st->LastBgVramSeq[0] = melonDS::rc_vram2d_bg_seq[0];
            if (changed) st->CacheEpoch[0]++;
        }
        if (st->LastObjVramSeq[0] != melonDS::rc_vram2d_obj_seq[0])
        {
            auto objDirty = gpu.VRAMDirty_AOBJ.DeriveState(gpu.VRAMMap_AOBJ, gpu);
            bool changed = gpu.MakeVRAMFlat_AOBJCoherent(objDirty);
            st->LastObjVramSeq[0] = melonDS::rc_vram2d_obj_seq[0];
            if (changed) st->SpriteEpoch[0]++;
        }
    }
    else
    {
        if (st->LastBgVramSeq[1] != melonDS::rc_vram2d_bg_seq[1])
        {
            auto bgDirty = gpu.VRAMDirty_BBG.DeriveState(gpu.VRAMMap_BBG, gpu);
            bool changed = gpu.MakeVRAMFlat_BBGCoherent(bgDirty);
            auto bgExtPalDirty = gpu.VRAMDirty_BBGExtPal.DeriveState(gpu.VRAMMap_BBGExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_BBGExtPalCoherent(bgExtPalDirty);
            auto objExtPalDirty = gpu.VRAMDirty_BOBJExtPal.DeriveState(&gpu.VRAMMap_BOBJExtPal, gpu);
            changed |= gpu.MakeVRAMFlat_BOBJExtPalCoherent(objExtPalDirty);
            st->LastBgVramSeq[1] = melonDS::rc_vram2d_bg_seq[1];
            if (changed) st->CacheEpoch[1]++;
        }
        if (st->LastObjVramSeq[1] != melonDS::rc_vram2d_obj_seq[1])
        {
            auto objDirty = gpu.VRAMDirty_BOBJ.DeriveState(gpu.VRAMMap_BOBJ, gpu);
            bool changed = gpu.MakeVRAMFlat_BOBJCoherent(objDirty);
            st->LastObjVramSeq[1] = melonDS::rc_vram2d_obj_seq[1];
            if (changed) st->SpriteEpoch[1]++;
        }
    }
}

} // namespace

void PpuMarkBgRefDirty(Renderer2D* r, u32 num, u8 mask)
{
    if (PpuAsyncState* st = FindPpuStateByRenderer(r))
    {
        if (st->FrameAsync[num])
            st->PendingBgRefMask[num] |= mask;
    }
}

void PpuShutdownRenderer(Renderer2D* r)
{
    PpuAsyncState* st = FindPpuStateByRenderer(r);
    if (!st) return;

    st->Shutdown.store(true, std::memory_order_release);
    for (int i = 0; i < 2; i++)
    {
        if (st->WakeSema[i]) Platform::Semaphore_Post(st->WakeSema[i]);
        if (st->Worker[i])
        {
            Platform::Thread_Wait(st->Worker[i]);
            Platform::Thread_Free(st->Worker[i]);
            st->Worker[i] = nullptr;
        }
        if (st->WakeSema[i]) { Platform::Semaphore_Free(st->WakeSema[i]); st->WakeSema[i] = nullptr; }
        if (st->DoneSema[i]) { Platform::Semaphore_Free(st->DoneSema[i]); st->DoneSema[i] = nullptr; }
    }

    {
        std::lock_guard<std::mutex> lk(gPpuSlotMtx);
        for (int i = 0; i < kMaxPpuSlots; i++)
        {
            if (gPpuSlots[i].State == st)
            {
                gPpuSlots[i].Ptr.store(nullptr, std::memory_order_release);
                gPpuSlots[i].State = nullptr;
                break;
            }
        }
    }
    if (tCurPpuState == st)
        tCurPpuState = nullptr;
    delete st;
}

void PpuWaitFor3DReads(Renderer2D* r)
{
    PpuAsyncState* st = FindPpuStateByRenderer(r);
    if (st && st->FrameAsync[0])
        WaitPpuWorkerLine(st, 0, st->last3DReader);
}

void PpuJoinEngine(GPU& gpu, Renderer2D* r, u32 num)
{
    PpuAsyncState* st = FindPpuStateByRenderer(r);
    if (!st || num > 1 || !st->FrameAsync[num])
        return;

    const int pub = st->PublishedLine[num].load(std::memory_order_relaxed);
    if (pub >= 0)
        WaitPpuWorkerLine(st, num, pub);

    Unit& dstU = (num == 0) ? gpu.GPU2D_A : gpu.GPU2D_B;
    CopyWorkerEvolvedBack(dstU, st->WorkerUnit[num]);
    st->FrameAsync[num] = false;
    st->PublishedLine[num].store(-1, std::memory_order_relaxed);
    st->CompletedLine[num].store(-1, std::memory_order_relaxed);
}

void PpuInvalidateCaches(Renderer2D* r)
{
    PpuAsyncState* st = FindPpuStateByRenderer(r);
    if (!st) return;

    for (u32 num = 0; num < 2; num++)
    {
        if (st->FrameAsync[num])
        {
            const int pub = st->PublishedLine[num].load(std::memory_order_relaxed);
            if (pub >= 0) WaitPpuWorkerLine(st, num, pub);
            st->FrameAsync[num] = false;
            st->PublishedLine[num].store(-1, std::memory_order_relaxed);
            st->CompletedLine[num].store(-1, std::memory_order_relaxed);
        }
        st->PendingBgRefMask[num] = 0;
    }
    InvalidateLineCache(st);
}

void PpuStartLine0Sprites(GPU& gpu, Renderer2D* r)
{
    PpuJoinEngine(gpu, r, 0);
    PpuJoinEngine(gpu, r, 1);

    r->DrawSprites(0, &gpu.GPU2D_A);
    r->DrawSprites(0, &gpu.GPU2D_B);
}

bool PpuTryStartAsyncFrame(GPU& gpu, Renderer2D* r, bool skip2D, bool skipSub2D, u32* fbA, u32* fbB)
{
    PpuAsyncState* st = FindPpuStateByRenderer(r);
    if (!st) return false;

    if (PpuForceSync() || gpu.GPU3D.IsRendererAccelerated() || skip2D || gpu.VCount != 0 ||
        gpu.GPU3D.AbortFrame || gpu.GPU2D_A.UsesFIFO() || (gpu.GPU2D_A.CaptureCnt & (1u << 31)))
    {
        return false;
    }

    EnsurePpuWorker(st, 0);
    if (!skipSub2D) EnsurePpuWorker(st, 1);

    SyncVramCoherentForEngine(st, gpu, 0);
    st->SnapBgVramSeq[0] = melonDS::rc_vram2d_bg_seq[0];
    st->SnapObjVramSeq[0] = melonDS::rc_vram2d_obj_seq[0];
    if (!skipSub2D)
    {
        SyncVramCoherentForEngine(st, gpu, 1);
        st->SnapBgVramSeq[1] = melonDS::rc_vram2d_bg_seq[1];
        st->SnapObjVramSeq[1] = melonDS::rc_vram2d_obj_seq[1];
    }

    for (u32 num = 0; num < 2; num++)
    {
        if (num == 1 && skipSub2D)
        {
            st->FrameAsync[1] = false;
            continue;
        }

        const Unit& srcU = (num == 0) ? gpu.GPU2D_A : gpu.GPU2D_B;
        CopyUnitToWorker(st->WorkerUnit[num], srcU);
        st->SnapPalSeq[num] = gpu.PalSeq[num];
        st->SnapOamSeq[num] = gpu.OamSeq[num];
        st->PalWriteIdx[num] = 0;
        st->OamWriteIdx[num] = 0;
        st->WorkerPalReadIdx[num].store(0, std::memory_order_relaxed);
        st->WorkerOamReadIdx[num].store(0, std::memory_order_relaxed);
        st->PalRingSeq[num][0] = gpu.PalSeq[num];
        st->OamRingSeq[num][0] = gpu.OamSeq[num];
        memcpy(st->PalRing[num][0], &gpu.Palette[num ? 0x400 : 0], 0x400);
        memcpy(st->OamRing[num][0], &gpu.OAM[num ? 0x400 : 0], 0x400);

        u32* const dstLine = (num == 0) ? fbA : fbB;
        FillLineSnap(st, gpu, num, 0, dstLine, false);

        st->CompletedLine[num].store(-1, std::memory_order_relaxed);
        st->FrameGen[num].fetch_add(1, std::memory_order_release);
        st->PublishedLine[num].store(0, std::memory_order_release);
        st->FrameAsync[num] = true;
        SignalWakePpuWorker(st, num);
    }

    return true;
}

bool PpuAdvanceAsyncLine(GPU& gpu, Renderer2D* r, u32 line, bool skip2D, bool skipSub2D, u32* dstA, u32* dstB)
{
    PpuAsyncState* st = FindPpuStateByRenderer(r);
    if (!st || !st->FrameAsync[0])
        return false;

    const bool mustAbort =
        skip2D ||
        gpu.VCount != line ||
        gpu.GPU3D.AbortFrame ||
        gpu.GPU2D_A.UsesFIFO() ||
        (gpu.GPU2D_A.CaptureCnt & (1u << 31)) ||
        (st->FrameAsync[1] != !skipSub2D);

    if (mustAbort)
    {
        PpuJoinEngine(gpu, r, 0);
        PpuJoinEngine(gpu, r, 1);
        return false;
    }

    for (u32 num = 0; num < 2; num++)
    {
        if (!st->FrameAsync[num]) continue;

        const bool vramChanged = (melonDS::rc_vram2d_bg_seq[num] != st->SnapBgVramSeq[num]) ||
                                 (melonDS::rc_vram2d_obj_seq[num] != st->SnapObjVramSeq[num]);
        const bool palChanged = (gpu.PalSeq[num] != st->SnapPalSeq[num]);
        const bool oamChanged = (gpu.OamSeq[num] != st->SnapOamSeq[num]);
        if (vramChanged || palChanged || oamChanged)
        {
            const bool palRingFull = palChanged &&
                ((st->PalWriteIdx[num] + 1u) - st->WorkerPalReadIdx[num].load(std::memory_order_acquire) >= PpuAsyncState::kSnapRingSize);
            const bool oamRingFull = oamChanged &&
                ((st->OamWriteIdx[num] + 1u) - st->WorkerOamReadIdx[num].load(std::memory_order_acquire) >= PpuAsyncState::kSnapRingSize);
            if (vramChanged || palRingFull || oamRingFull)
                WaitPpuWorkerLine(st, num, (int)line - 1);
            if (vramChanged)
            {
                SyncVramCoherentForEngine(st, gpu, num);
                st->SnapBgVramSeq[num] = melonDS::rc_vram2d_bg_seq[num];
                st->SnapObjVramSeq[num] = melonDS::rc_vram2d_obj_seq[num];
            }
            if (palChanged)
            {
                const u32 idx = ++st->PalWriteIdx[num];
                const u32 slot = idx & PpuAsyncState::kSnapRingMask;
                memcpy(st->PalRing[num][slot], &gpu.Palette[num ? 0x400 : 0], 0x400);
                st->PalRingSeq[num][slot] = gpu.PalSeq[num];
                st->SnapPalSeq[num] = gpu.PalSeq[num];
            }
            if (oamChanged)
            {
                const u32 idx = ++st->OamWriteIdx[num];
                const u32 slot = idx & PpuAsyncState::kSnapRingMask;
                memcpy(st->OamRing[num][slot], &gpu.OAM[num ? 0x400 : 0], 0x400);
                st->OamRingSeq[num][slot] = gpu.OamSeq[num];
                st->SnapOamSeq[num] = gpu.OamSeq[num];
            }
        }

        FillLineSnap(st, gpu, num, line, (num == 0) ? dstA : dstB, true);
        st->PublishedLine[num].store((int)line, std::memory_order_release);
        if ((line & 7u) == 0 || line == 191)
            SignalWakePpuWorker(st, num);
    }

    return true;
}

}
}
