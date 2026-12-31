// Battles drawn across a wide view.
// Modified 2026 for the PS Vita single-screen port.
//
// A battle's top screen is a background map (with the two platforms on it), the Pokémon
// in 3D, and the HP boxes as sprites that run off the left and right edges of the screen.
// The background map is 512 pixels wide and the game only shows its left half; the right
// half is more of the same sky and ground. So the picture is widened by drawing that map
// beyond both edges of the screen (wrapping around it as the hardware would), and the HP
// boxes, which belong to the edges of the screen, are moved out to the edges of the view.
// Everything else is the screen exactly as the game drew it.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif
#if defined(__vita__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "NDS.h"
#include "GPU2D_Soft.h"
#include "merged.h"
#if defined(__vita__)
extern void SsrHelperThreadStart(int role);
#endif

class BattleWide
{
#ifdef __vita__
    static bool SameBlocks(const void* a, const void* b, size_t bytes)
    {
#if defined(__ARM_NEON)
        const auto* left = static_cast<const uint8_t*>(a);
        const auto* right = static_cast<const uint8_t*>(b);
        size_t i = 0;
        for (; i + 64 <= bytes; i += 64)
        {
            const uint8x16_t ab = vorrq_u8(veorq_u8(vld1q_u8(left+i), vld1q_u8(right+i)),
                                           veorq_u8(vld1q_u8(left+i+16), vld1q_u8(right+i+16)));
            const uint8x16_t cd = vorrq_u8(veorq_u8(vld1q_u8(left+i+32), vld1q_u8(right+i+32)),
                                           veorq_u8(vld1q_u8(left+i+48), vld1q_u8(right+i+48)));
            const uint32x4_t diff = vreinterpretq_u32_u8(vorrq_u8(ab, cd));
            const uint32x2_t pair = vorr_u32(vget_low_u32(diff), vget_high_u32(diff));
            if (vget_lane_u32(pair, 0) | vget_lane_u32(pair, 1)) return false;
        }
        return i == bytes || memcmp(left + i, right + i, bytes - i) == 0;
#else
        return memcmp(a, b, bytes) == 0;
#endif
    }
#endif
public:
    struct Layer { int num, prio; bool c256; int mapH; melonDS::u32 charBase, mapBase; };

    // Everything the picture is made from, as the frame left it: taken by Grab right after the
    // frame (quick), used by Render (the slow part). With `keep`, Grab copies it all, so that
    // Render can run while the next frame is emulated and changes the console's state (the
    // pipeline's drawing job); without, it points at the console's state.
    struct Capture
    {
        const melonDS::NDS* nds = nullptr; // set: VRAM read from the console, not the copies
        int unitNum = 0, extend = 0;
        float viewWidth = 0;
        melonDS::u32 dispcnt = 0;
        melonDS::u16 bgcnt[4] = {};
        melonDS::u8 shown = 0;
        Layer layers[4] = {};
        int nLayers = 0;
        uint8_t windowLayers = 0, layerMask = 0;
        const uint32_t* pixels = nullptr;   // the top screen
        const uint8_t* flags = nullptr;     // and its layer flags
        const melonDS::u8* objPrio = nullptr;
        const melonDS::u16 (*lineScroll)[4][2] = nullptr;
        const melonDS::u16 (*lineBlend)[3] = nullptr;
        const melonDS::u8* pal = nullptr;   // BG at 0, sprites at 0x200
        const melonDS::u8* oam = nullptr;
        WideImage world;                    // pixels null: none
        // The copies (keep).
        std::vector<uint32_t> pixelsCopy, worldCopy;
        std::vector<uint8_t> flagsCopy, objPrioCopy, bgVram, objVram;
        melonDS::u16 lineScrollCopy[192][4][2];
        melonDS::u16 lineBlendCopy[192][3];
        melonDS::u8 palCopy[0x400], oamCopy[0x400];
        melonDS::u32 bgWriteSeq = 0;
        melonDS::u32 bgVramSeq = 0;
        melonDS::u32 bgVramMask = 0;
        int bgVramUnit = -1;
        melonDS::u32 objVramMask = 0;
        melonDS::u32 objVramSeq = 0;
        int objVramUnit = -1;
#ifdef __vita__
        uint32_t bgContentVersion = 0;
        bool flagsChanged = true;
        bool prevValid = false;
#endif

        melonDS::u16 Bg16(melonDS::u32 a) const
        {
            if (nds) return unitNum == 0 ? nds->GPU.ReadVRAM_ABG<melonDS::u16>(a) : nds->GPU.ReadVRAM_BBG<melonDS::u16>(a);
            melonDS::u16 v;
            memcpy(&v, &bgVram[a & (bgVram.size() - 1) & ~1u], 2);
            return v;
        }
        melonDS::u8 Bg8(melonDS::u32 a) const
        {
            if (nds) return unitNum == 0 ? nds->GPU.ReadVRAM_ABG<melonDS::u8>(a) : nds->GPU.ReadVRAM_BBG<melonDS::u8>(a);
            return bgVram[a & (bgVram.size() - 1)];
        }
        melonDS::u8 Obj8(melonDS::u32 a) const
        {
            if (nds) return nds->GPU.ReadVRAM_OBJ<melonDS::u8>(a);
            return objVram[a & (objVram.size() - 1)];
        }
    };

    // Builds the picture for a view `extend` base pixels wider than the screen on each side.
    // `world` is the widescreen 3D picture across the whole view (`viewWidth` base pixels),
    // if there is one: beside the screen the 3D parts of the battle come from it (the grass
    // sweeping past as a battle opens, a Pokémon or trainer crossing the edge). Returns
    // false (and the battle is drawn as before) if the top screen is not built the way
    // described above.
    bool Build(melonDS::NDS& nds, const ScreenImage& top, int extend, const WideImage* world, float viewWidth, WideImage& out, int unitNum)
    {
        if (!Grab(nds, top, extend, world, viewWidth, unitNum, false)) return false;
        Render(out);
        return true;
    }

    // The two halves of Build. Grab returns false if the top screen is not a battle's (Render
    // must then not be called); the capture stays valid until the next Grab.
    bool Grab(melonDS::NDS& nds, const ScreenImage& top, int extend, const WideImage* world, float viewWidth, int unitNum, bool keep, bool sharePixels = false)
    {
#ifdef __vita__
        JoinOnly();
#endif
        using namespace melonDS;
        Capture& C = Cap;
        GrabFrame.store(nds.NumFrames, std::memory_order_relaxed);
        if (extend <= 0 || !top.flags) return false;
        const GPU2D::Unit& unit = unitNum == 0 ? nds.GPU.GPU2D_A : nds.GPU.GPU2D_B;
        const u32 dispcnt = unit.DispCnt;
        if ((dispcnt & 7) != 0 || ((dispcnt >> 16) & 3) != 1) return false; // all text layers, normal display

        if ((dispcnt & (1u << 30))) return false;                   // extended palettes: not handled

        // Every layer that is 512 pixels wide is drawn beyond the screen (the main background,
        // and in the opening of a battle the grass sweeping past); a narrower one would only
        // repeat itself. Front to back, as the 2D engine stacks them.
        // With windows on, the area beside the screen is outside them all, and shows only what
        // the game lets through there (a move's effect is shown through a window shaped like
        // the Pokémon, with its background hidden elsewhere).
        const u8 shown = (dispcnt & 0xE000) ? unit.WinCnt[2] : 0x3F;
        Layer* layers = C.layers;
        int nLayers = 0;
        for (int prio = 0; prio < 4; prio++)
            for (int b = 0; b < 4; b++)
            {
                const u16 cnt = unit.BGCnt[b];
                if (!(dispcnt & (0x100 << b)) || !(shown & (1 << b)) || (b == 0 && (dispcnt & 8)) || (cnt & 3) != prio || !(cnt & 0x4000)) continue;
                Layer& l = layers[nLayers++];
                l.num = b;
                l.prio = prio;
                l.c256 = cnt & 0x80;
                l.mapH = (cnt & 0x8000) ? 512 : 256;
                l.charBase = ((cnt >> 2) & 0xF) * 0x4000;
                l.mapBase = ((cnt >> 8) & 0x1F) * 0x800;
                if (unitNum == 0)
                {
                    l.charBase += ((dispcnt >> 24) & 7) * 0x10000;
                    l.mapBase += ((dispcnt >> 27) & 7) * 0x10000;
                }
            }
        // Windows (the stats shown after a level up): a background whose pixels on the screen
        // fill the rectangle they are in, away from both edges of the screen, whatever the
        // size of its map. They are not continued beyond the screen, stay where the game
        // put them, in front, and are not moved with the wild Pokémon's side (which would
        // cut one in two at the bottom of its rows).
        uint8_t windowLayers = 0;
#ifdef __vita__
        const bool previousCapture = keep && VitaRowsAvailable;
        VitaRowsAvailable = false;
        const bool sameFlags = previousCapture &&
            SameBlocks(C.flagsCopy.data(), top.flags, 256 * 192);
        if (sameFlags) windowLayers = C.windowLayers;
        else
#endif
        {
            // One pass over the screen for all four backgrounds (fast 4-pixel word skip; 4-row stride on Vita).
            int n[4] = {}, x0[4] = { 256, 256, 256, 256 }, x1[4] = { -1, -1, -1, -1 };
            int y0[4] = { 192, 192, 192, 192 }, y1[4] = { -1, -1, -1, -1 };
            static const int8_t single[16] = { -1, 0, 1, -1, 2, -1, -1, -1, 3, -1, -1, -1, -1, -1, -1, -1 };
#ifdef __vita__
            constexpr int kRowStep = 4;
#else
            constexpr int kRowStep = 1;
#endif
            for (int y = 0; y < 192; y += kRowStep)
            {
                const uint8_t* fl = top.flags + y * 256;
                for (int x = 0; x < 256; x += 4)
                {
                    uint32_t fw;
                    memcpy(&fw, fl + x, 4);
                    // Skip 4 pixels at once when all 4 have bit 6 or 7 set (3D/OBJ) or low nibble == 0 (backdrop)
                    if ((fw & 0xC0C0C0C0u) == 0x40404040u || (fw & 0xDFDFDFDFu) == 0)
                        continue;
                    for (int k = 0; k < 4; k++)
                    {
                        const uint8_t c = LayerClass(fl[x + k]);
                        if (c > 0x0F) continue;
                        const int b = single[c];
                        if (b < 0) continue;
                        const int xx = x + k;
                        n[b]++;
                        if (xx < x0[b]) x0[b] = xx;
                        if (xx > x1[b]) x1[b] = xx;
                        if (y < y0[b]) y0[b] = y;
                        if (y > y1[b]) y1[b] = y;
                    }
                }
            }
            for (int b = 0; b < 4; b++)
                if (n[b] * kRowStep >= 256 && x0[b] > 0 && x1[b] < 255 &&
                    n[b] * kRowStep * 10 >= (x1[b] - x0[b] + 1) * (y1[b] - y0[b] + kRowStep) * 9)
                    windowLayers |= 1 << b;
        }
        {
            int kept = 0;
            for (int i = 0; i < nLayers; i++)
                if (!(windowLayers & (1 << layers[i].num))) layers[kept++] = layers[i];
            nLayers = kept;
        }
        uint8_t layerMask = 0;
        for (int i = 0; i < nLayers; i++) layerMask |= 1 << layers[i].num;
        if (!nLayers) return false;                                 // nothing more to show beside the screen

        C.unitNum = unitNum;
        C.extend = extend;
        C.viewWidth = viewWidth;
        C.dispcnt = dispcnt;
        C.bgWriteSeq = nds.GPU.BgVramWriteSeq[unitNum];
        for (int b = 0; b < 4; b++) C.bgcnt[b] = unit.BGCnt[b];
        C.shown = shown;
        C.nLayers = nLayers;
        C.windowLayers = windowLayers;
        C.layerMask = layerMask;
        // The palettes, the scroll, the blending and the sprites the frame was drawn with
        // (the game changes them for the next one before this runs; with the current ones the
        // sides of the view would be a frame ahead of the screen in a fade).
        auto renderer = static_cast<GPU2D::SoftRenderer*>(&nds.GPU.GetRenderer2D());
#ifdef __vita__
        // The Vita compositor uses the DS top screen for its 3D pixels.
        C.world = WideImage();
#else
        C.world = world ? *world : WideImage();
#endif
        if (!keep)
        {
            C.nds = &nds;
            C.pixels = top.pixels;
            C.flags = top.flags;
            C.objPrio = renderer->ObjPrio[unitNum];
            C.lineScroll = renderer->LineScroll[unitNum];
            C.lineBlend = renderer->LineBlend[unitNum];
            C.pal = renderer->PalSnap[unitNum];
            C.oam = renderer->OAMSnap[unitNum];
            return true;
        }
        C.nds = nullptr;
        if (!sharePixels && C.pixelsCopy.size() != 256 * 192) C.pixelsCopy.resize(256 * 192);
        if (C.flagsCopy.size() != 256 * 192) C.flagsCopy.resize(256 * 192);
        if (C.objPrioCopy.size() != 256 * 192) C.objPrioCopy.resize(256 * 192);
#ifdef __vita__
        // Keep Core 0/2 Grab() lean: share immutable FrontBuffer pixels when pipelined at 1x
        // (eliminates 196 KB serial memcpy every battle frame) and skip ObjPrio copy when
        // both LayerFlags and OAM are unchanged.
        C.flagsChanged = !sameFlags;
        C.prevValid = previousCapture;
        const bool sameOam = previousCapture && SameBlocks(C.oamCopy, renderer->OAMSnap[unitNum], 0x400);
        const u32 curObjSeq = melonDS::rc_vram2d_obj_seq[unitNum];
        const bool objSeqChanged = !previousCapture || C.objVramUnit != unitNum || C.objVramSeq != curObjSeq;
        if (!sharePixels) memcpy(C.pixelsCopy.data(), top.pixels, 256 * 192 * sizeof(uint32_t));
        if (!sameFlags) memcpy(C.flagsCopy.data(), top.flags, 256 * 192);
        if (!sameFlags || !sameOam || objSeqChanged)
        {
            memcpy(C.objPrioCopy.data(), renderer->ObjPrio[unitNum], 256 * 192);
            C.objVramSeq = curObjSeq;
        }
#else
        if (!sharePixels) memcpy(C.pixelsCopy.data(), top.pixels, 256 * 192 * sizeof(uint32_t));
        memcpy(C.flagsCopy.data(), top.flags, 256 * 192);
        memcpy(C.objPrioCopy.data(), renderer->ObjPrio[unitNum], 256 * 192);
#endif
        memcpy(C.lineScrollCopy, renderer->LineScroll[unitNum], sizeof(C.lineScrollCopy));
        memcpy(C.lineBlendCopy, renderer->LineBlend[unitNum], sizeof(C.lineBlendCopy));
        memcpy(C.palCopy, renderer->PalSnap[unitNum], sizeof(C.palCopy));
        memcpy(C.oamCopy, renderer->OAMSnap[unitNum], sizeof(C.oamCopy));
        C.pixels = sharePixels ? top.pixels : C.pixelsCopy.data();
        C.flags = C.flagsCopy.data();
        C.objPrio = C.objPrioCopy.data();
        C.lineScroll = C.lineScrollCopy;
        C.lineBlend = C.lineBlendCopy;
        C.pal = C.palCopy;
        C.oam = C.oamCopy;
        if (C.world.pixels && C.world.w > 0 && C.world.h > 0)
        {
            C.worldCopy.assign(C.world.pixels, C.world.pixels + (size_t)C.world.w * C.world.h);
            C.world.pixels = C.worldCopy.data();
        }
        // VRAM: only copy mapped 16 KB pages actually used by the backgrounds and visible edge sprites.
        const u32 bgSize = unitNum == 0 ? 512 * 1024 : 128 * 1024, objSize = unitNum == 0 ? 256 * 1024 : 128 * 1024;
        if (C.bgVram.size() != bgSize) C.bgVram.resize(bgSize);
        if (C.objVram.size() != objSize) C.objVram.resize(objSize);
        u32 pageMask = 0;
        for (int i = 0; i < nLayers; i++)
        {
            const Layer& l = layers[i];
            auto mark = [&](u32 from, u32 len) {
                for (u32 a = from & ~0x3FFFu; a < from + len; a += 0x4000) pageMask |= 1u << ((a & (bgSize - 1)) >> 14);
            };
            mark(l.charBase, (l.c256 ? 64 : 32) * 1024);
            mark(l.mapBase, 0x800 * (l.mapH == 512 ? 4 : 2));
        }
        const u32 curVramSeq = C.bgWriteSeq;
        const u32 dirtyPages = nds.GPU.BgVramDirtyMask[unitNum];
        if (C.bgVramUnit != unitNum || (pageMask & ~C.bgVramMask) != 0 || (pageMask & dirtyPages) != 0)
        {
            const u32 copyMask = (C.bgVramUnit == unitNum)
                ? ((pageMask & ~C.bgVramMask) | (pageMask & dirtyPages))
                : pageMask;
#ifdef __vita__
            bool bgContentChanged = C.bgVramUnit != unitNum;
#endif
            for (u32 m = copyMask; m; m &= m - 1u)
            {
                const u32 p = (u32)__builtin_ctz(m);
                const u32 map = unitNum == 0 ? nds.GPU.VRAMMap_ABG[p] : nds.GPU.VRAMMap_BBG[p];
#ifdef __vita__
                const u8* direct = unitNum == 0 ? nds.GPU.VRAMPtr_ABG[p] : nds.GPU.VRAMPtr_BBG[p];
                if (direct && C.bgVramUnit == unitNum && (C.bgVramMask & (1u << p)) &&
                    SameBlocks(&C.bgVram[p << 14], direct, 0x4000)) continue;
                if (!map && C.bgVramUnit == unitNum && (C.bgVramMask & (1u << p)))
                {
                    static const u8 zeros[0x4000] = {};
                    if (SameBlocks(&C.bgVram[p << 14], zeros, sizeof(zeros))) continue;
                }
                bgContentChanged = true;
#endif
                if (!map)
                    memset(&C.bgVram[p << 14], 0, 0x4000);
                else
                    CopyPage(&C.bgVram[p << 14], unitNum == 0 ? nds.GPU.VRAMPtr_ABG[p] : nds.GPU.VRAMPtr_BBG[p],
                        [&](u32 a) { return unitNum == 0 ? nds.GPU.ReadVRAM_ABG<u32>(a) : nds.GPU.ReadVRAM_BBG<u32>(a); }, p << 14);
            }
#ifdef __vita__
            if (bgContentChanged) ++C.bgContentVersion;
#endif
            nds.GPU.BgVramDirtyMask[unitNum] &= ~copyMask;
            C.bgVramMask = (C.bgVramUnit == unitNum) ? (C.bgVramMask | pageMask) : pageMask;
            C.bgVramSeq = curVramSeq;
            C.bgVramUnit = unitNum;
        }
        // Mark only OBJ VRAM pages referenced by visible non-front sprites (on Vita, only edge-crossing sprites).
        bool objPage[16] = {};
        if (shown & 0x10)
        {
            static const uint8_t sizes[4][4][2] = {
                { { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
                { { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
                { { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
                { { 8, 8 }, { 8, 8 }, { 8, 8 }, { 8, 8 } } };
            const u16* oam = (const u16*)C.oam;
            const u32 objMask = objSize - 1;
            const bool mapping1D = (dispcnt & 0x10) != 0;
            const u32 strideShift = (dispcnt >> 20) & 3;
            for (int o = 0; o < 128; o++)
            {
                const u16 a0 = oam[o * 4], a1 = oam[o * 4 + 1], a2 = oam[o * 4 + 2];
                if ((a0 & 0x300) == 0x200 || (a0 >> 14) == 3) continue;
                const int mode = (a0 >> 10) & 3;
                const bool c256 = (a0 & 0x2000) != 0;
                if (mode == 2 || mode == 3 || (a0 & 0x100) || ((a2 >> 10) & 3) == 0 || (c256 && (dispcnt & (1u << 31)))) continue;
                const int sw = sizes[a0 >> 14][a1 >> 14][0], sh = sizes[a0 >> 14][a1 >> 14][1];
#ifdef __vita__
                int ox = a1 & 0x1FF, oy = a0 & 0xFF;
                if (ox >= 256) ox -= 512;
                if (oy + sh > 256) oy -= 256;
                if (oy >= 192 || oy + sh <= 0 || ox + sw <= -extend || ox >= 256 + extend) continue;
                if (ox >= 0 && ox + sw <= 256) continue;
#endif
                const u32 tile = a2 & 0x3FF;
                const u32 bpp = c256 ? 8u : 4u;
                const u32 start = mapping1D ? (tile * (32u << strideShift)) : ((tile & (c256 ? 0x3FEu : 0x3FFu)) * 32u);
                const u32 span = mapping1D ? ((u32)(sw * sh) * bpp / 8u) : ((u32)((sh >> 3) * 1024 + (sw >> 3) * 8 * bpp));
                const u32 p0 = (start & objMask) >> 14;
                const u32 pEnd = ((start + span) & objMask) >> 14;
                objPage[p0] = true;
                for (u32 a = start & ~0x3FFFu; a < start + span; a += 0x4000)
                    objPage[(a & objMask) >> 14] = true;
                objPage[pEnd] = true;
            }
        }
        const u32 objBase = unitNum == 0 ? 0x06400000 : 0x06600000;
        u32 objNeedMask = 0;
        for (u32 p = 0; p < (objSize >> 14); p++)
            if (objPage[p]) objNeedMask |= (1u << p);
        const u32 objDirty = melonDS::rc_obj_vram_dirty_mask[unitNum];
        if (C.objVramUnit != unitNum || (objNeedMask & ~C.objVramMask) != 0 || (objNeedMask & objDirty) != 0)
        {
            const u32 objCopyMask = (C.objVramUnit == unitNum)
                ? ((objNeedMask & ~C.objVramMask) | (objNeedMask & objDirty))
                : objNeedMask;
            for (u32 m = objCopyMask; m; m &= m - 1u)
            {
                const u32 p = (u32)__builtin_ctz(m);
                const u32 map = unitNum == 0 ? nds.GPU.VRAMMap_AOBJ[p] : nds.GPU.VRAMMap_BOBJ[p];
                if (!map)
                    memset(&C.objVram[p << 14], 0, 0x4000);
                else
                    CopyPage(&C.objVram[p << 14], unitNum == 0 ? nds.GPU.VRAMPtr_AOBJ[p] : nds.GPU.VRAMPtr_BOBJ[p],
                        [&](u32 a) { return nds.GPU.ReadVRAM_OBJ<u32>(objBase + a); }, p << 14);
            }
            melonDS::rc_obj_vram_dirty_mask[unitNum] &= ~objCopyMask;
            C.objVramMask = (C.objVramUnit == unitNum) ? (C.objVramMask | objNeedMask) : objNeedMask;
            C.objVramUnit = unitNum;
        }
        return true;
    }

    // Draws the picture from the last Grab into `out` (valid until the next Render).
    void Render(WideImage& out)
    {
        using namespace melonDS;
        const Capture& C = Cap;
        const int unitNum = C.unitNum, extend = C.extend;
        const float viewWidth = C.viewWidth;
        const u32 dispcnt = C.dispcnt;
        const u8 shown = C.shown;
        const Layer* layers = C.layers;
        const int nLayers = C.nLayers;
        const uint8_t windowLayers = C.windowLayers, layerMask = C.layerMask;
        ScreenImage top {};
        top.pixels = C.pixels;
        top.flags = C.flags;
        const WideImage* world = C.world.pixels ? &C.world : nullptr;
        const int outW = 256 + 2 * extend;

        // Exact frame memoization: skip full CPU battle widening when battle inputs are unchanged
        // and no glide/ghost animation is in progress (e.g., idle command/move selection frames
        // and 30 Hz duplicate battle frames). Uses NEON word hashing on Vita (~0.08 ms).
        {
            const bool stableAnim = (Glide >= 1.0f) && !Ghosts[0].moving && !Ghosts[1].moving && !Ghosts[0].seen && !Ghosts[1].seen && !world;
            if (stableAnim && Pixels.size() == (size_t)outW * 192 && LastOutW == outW)
            {
                uint64_t h = 0xcbf29ce484222325ull;
                auto mix64 = [&](uint64_t v) { h ^= v; h *= 0x100000001b3ull; };
                auto mixBytes = [&](const void* source, size_t size) {
                    const auto* bytes = static_cast<const uint8_t*>(source);
#if defined(__vita__) && defined(__ARM_NEON)
                    if (((uintptr_t)bytes & 3u) == 0 && size >= 32)
                    {
                        const uint32_t* w = reinterpret_cast<const uint32_t*>(bytes);
                        const size_t n = size >> 2;
                        uint32x4_t v0 = vdupq_n_u32((uint32_t)h ^ 0x9E3779B9u);
                        uint32x4_t v1 = vdupq_n_u32((uint32_t)(h >> 32) ^ 0x85EBCA6Bu);
                        size_t i = 0;
                        for (; i + 8 <= n; i += 8)
                        {
                            v0 = vaddq_u32(veorq_u32(v0, vld1q_u32(w + i)), v1);
                            v1 = veorq_u32(v1, vaddq_u32(vld1q_u32(w + i + 4), vshlq_n_u32(v0, 7)));
                            v0 = veorq_u32(v0, vshrq_n_u32(v1, 13));
                        }
                        v0 = veorq_u32(v0, vaddq_u32(v1, vshlq_n_u32(v1, 11)));
                        mix64(((uint64_t)vgetq_lane_u32(v0, 0) << 32) | vgetq_lane_u32(v0, 1));
                        mix64(((uint64_t)vgetq_lane_u32(v0, 2) << 32) | vgetq_lane_u32(v0, 3));
                        for (; i < n; i++) mix64(w[i]);
                        const size_t remOff = n << 2;
                        if (remOff < size)
                        {
                            uint64_t tail = 0;
                            memcpy(&tail, bytes + remOff, size - remOff);
                            mix64(tail);
                        }
                        return;
                    }
#endif
                    for (size_t i = 0; i < size; i += sizeof(uint64_t))
                    {
                        uint64_t word = 0;
                        memcpy(&word, bytes + i, std::min(sizeof(word), size - i));
                        mix64(word);
                    }
                };
                mix64(((uint64_t)dispcnt << 32) | ((uint64_t)shown << 16) | ((uint64_t)windowLayers << 8) | layerMask);
                mix64(((uint64_t)C.bgWriteSeq << 32) | (uint32_t)unitNum);
#ifdef __vita__
                mix64(((uint64_t)C.bgContentVersion << 32) | C.bgVramSeq);
                mix64(C.objVramMask);
#endif
                mixBytes(C.bgcnt, sizeof(C.bgcnt));
                mixBytes(top.pixels, 256 * 192 * sizeof(uint32_t));
                mixBytes(top.flags, 256 * 192);
                mixBytes(C.objPrio, 256 * 192);
                mixBytes(C.pal, sizeof(C.palCopy));
                mixBytes(C.oam, sizeof(C.oamCopy));
                mixBytes(C.lineScroll, sizeof(C.lineScrollCopy));
                mixBytes(C.lineBlend, sizeof(C.lineBlendCopy));
                if (h == LastRenderHash)
                {
                    const unsigned now = GrabFrame.load(std::memory_order_relaxed);
                    LastFrame = now;
                    out = WideImage();
                    out.pixels = Pixels.data();
                    out.w = outW;
                    out.h = 192;
                    out.placed = true;
                    out.baseX = -extend;
                    out.serial = RenderSerial;
#ifdef __vita__
                    VitaRowsAvailable = !C.nds && PrevRenderValid;
#endif
                    return;
                }
                LastRenderHash = h;
            }
            else
            {
                LastRenderHash = 0;
            }
            LastOutW = outW;
        }
        auto vram16 = [&](u32 a) -> u16 { return C.Bg16(a); };
        auto vram8 = [&](u32 a) -> u8 { return C.Bg8(a); };
        const u8* palSnap = C.pal;
        auto palette = [&](u32 off) -> u16 { u16 v; memcpy(&v, palSnap + (off & 0x3FE), 2); return v; };

        // Fast 15-bit RGB555 -> ARGB8888 conversion (zero-cache-footprint bit ops on Vita).
#ifdef __vita__
        auto rgb555ToArgb = [](u16 c) -> uint32_t {
            const uint32_t r = (c & 0x1Fu) << 1;
            const uint32_t g = ((c >> 5) & 0x1Fu) << 1;
            const uint32_t b = ((c >> 10) & 0x1Fu) << 1;
            return 0xFF000000u | (((r << 2) | (r >> 4)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 2) | (b >> 4));
        };
#else
        static uint32_t kRgb555[32768];
        static bool kRgb555Init = false;
        if (!kRgb555Init)
        {
            for (int c = 0; c < 32768; c++)
            {
                const int r = (c & 0x1F) << 1, g = ((c >> 5) & 0x1F) << 1, b = ((c >> 10) & 0x1F) << 1;
                kRgb555[c] = 0xFF000000u | (((uint32_t)((r << 2) | (r >> 4))) << 16) |
                             (((uint32_t)((g << 2) | (g >> 4))) << 8) | ((uint32_t)((b << 2) | (b >> 4)));
            }
            kRgb555Init = true;
        }
        auto rgb555ToArgb = [](u16 c) -> uint32_t { return kRgb555[c & 0x7FFFu]; };
#endif

        // A colour with the effects the game applies to the 2D layer it is on (target: BG0-3,
        // 4 the sprites, 5 the backdrop): the brightness effect if the layer is one of its
        // targets, then the master brightness, as the 2D engine does, converted to 8 bits per
        // channel as its output is. With the registers each line was drawn with.
        const u16 (*lineBlend)[3] = C.lineBlend;
        // Precompute per-row fast flag: true when neither brightness effect nor master brightness is active.
        uint8_t rowNoEffect[192];
        for (int y = 0; y < 192; y++)
        {
            const int eff = (shown & 0x20) ? ((lineBlend[y][0] >> 6) & 3) : 0;
            const int mbm = (lineBlend[y][2] >> 14) & 3;
            const int mbv = lineBlend[y][2] & 0x1F;
            rowNoEffect[y] = ((eff < 2 || lineBlend[y][1] == 0) && (mbm != 1 && mbm != 2 || mbv == 0)) ? 1 : 0;
        }
        // The same colour on the same layer comes back pixel after pixel along a row (the sky,
        // the ground): the last one worked out for each layer is kept.
        struct ColourMemo { int y = -1; u16 c = 0; uint32_t out = 0; } colourMemo[6];
        auto colourOf = [&](u16 c, int target, int y) -> uint32_t {
            if (rowNoEffect[y]) return rgb555ToArgb(c);
            const u16 blend = lineBlend[y][0];
            const int effect = (blend & (1 << target)) && (shown & 0x20) ? (blend >> 6) & 3 : 0;
            const int evy = std::min<int>(16, lineBlend[y][1]);
            const int mbMode = (lineBlend[y][2] >> 14) & 3, mb = std::min(16, lineBlend[y][2] & 0x1F);
            if (effect < 2 && (mbMode != 1 && mbMode != 2)) return rgb555ToArgb(c);
            int ch[3] = { (c & 0x1F) << 1, ((c >> 5) & 0x1F) << 1, ((c >> 10) & 0x1F) << 1 };
            for (int& v : ch)
            {
                if (effect == 2) v += ((63 - v) * evy + 8) >> 4;
                else if (effect == 3) v -= (v * evy + 7) >> 4;
                if (mbMode == 1) v += ((63 - v) * mb) >> 4;
                else if (mbMode == 2) v -= (v * mb + 15) >> 4;
            }
            auto to8 = [](int v) { return (uint32_t)((v << 2) | (v >> 4)); };
            return 0xFF000000 | (to8(ch[0]) << 16) | (to8(ch[1]) << 8) | to8(ch[2]);
        };
        auto colour = [&](u16 c, int target, int y) -> uint32_t {
            if (rowNoEffect[y]) return rgb555ToArgb(c);
            ColourMemo& m = colourMemo[target];
            if (m.y != y || m.c != c)
            {
                m.y = y;
                m.c = c;
                m.out = colourOf(c, target, y);
            }
            return m.out;
        };
        const u16 backdropColour = palette(0);

#ifdef __vita__
        // PS Vita single-pass direct widescreen battle composer (~1.2 ms vs 42+ ms multi-pass BFS):
        // Widens the full 512px DS battle sky/ground tilemap, edge-crossing trainer/platform sprites,
        // moving slide-off ghosts, bottom message box, and shifts both HP boxes to the 16:9 edges
        // directly into `Pixels` without the 25ms+ enemyShift 9-neighbor connected-components BFS.
        {
            const int w = outW;
            const u8* const bgVramDirect = C.nds ? nullptr : C.bgVram.data();
            const u32 bgVramMask = C.nds ? 0u : (u32)(C.bgVram.size() - 1);
            auto fastBg16 = [&](u32 a) -> u16 {
                if (!bgVramDirect) return C.Bg16(a);
                u16 v;
                memcpy(&v, bgVramDirect + (a & bgVramMask & ~1u), 2);
                return v;
            };
            auto fastBg8 = [&](u32 a) -> u8 {
                return bgVramDirect ? bgVramDirect[a & bgVramMask] : C.Bg8(a);
            };

            // 1. Edge-crossing OAM sprites only (lazily clear Back/BackPrio per touched row only!)
            bool anyEdgeSprite = false;
            uint8_t backRowCleared[192] = {};
            uint8_t edgeSpriteRow[192] = {};
            Boxes.clear();
            if (shown & 0x10)
            {
                static const uint8_t sizes[4][4][2] = {
                    { { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
                    { { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
                    { { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
                    { { 8, 8 }, { 8, 8 }, { 8, 8 }, { 8, 8 } } };
                const u16* oam = (const u16*)C.oam;
                const u32 objBase = unitNum == 0 ? 0x06400000 : 0x06600000;
                const u32 objPal = 0x200;
                const u32 objAddrMask = unitNum == 0 ? 0x3FFFFu : 0x1FFFFu;
                const bool mapping1D = (dispcnt & 0x10) != 0;
                const u32 strideShift = (dispcnt >> 20) & 3;
                const u8* objVramDirect = C.nds ? nullptr : C.objVram.data();
                const u32 objVramMask = C.nds ? 0u : (u32)(C.objVram.size() - 1);
                for (int o = 127; o >= 0; o--)
                {
                    const u16 a0 = oam[o * 4], a1 = oam[o * 4 + 1], a2 = oam[o * 4 + 2];
                    if ((a0 & 0x300) == 0x200 || (a0 >> 14) == 3) continue;
                    const int mode = (a0 >> 10) & 3;
                    const bool c256 = (a0 & 0x2000) != 0;
                    const int objPrio = (a2 >> 10) & 3;
                    if (mode == 2 || mode == 3 || objPrio == 0 || (a0 & 0x100) || (c256 && (dispcnt & (1u << 31)))) continue;
                    const int sw = sizes[a0 >> 14][a1 >> 14][0], sh = sizes[a0 >> 14][a1 >> 14][1];
                    int ox = a1 & 0x1FF, oy = a0 & 0xFF;
                    if (ox >= 256) ox -= 512;
                    if (oy + sh > 256) oy -= 256;
                    if (oy >= 192 || oy + sh <= 0) continue;
                    if (ox >= 0 && ox + sw <= 256) continue;
                    if (ox + sw <= -extend || ox >= 256 + extend) continue;
                    if (!anyEdgeSprite)
                    {
                        if (Back.size() != (size_t)w * 192) Back.resize((size_t)w * 192);
                        if (BackPrio.size() != (size_t)w * 192) BackPrio.resize((size_t)w * 192);
                        anyEdgeSprite = true;
                    }
                    if (objPrio != 3) Boxes.push_back({ ox, oy, sw, sh });
                    const u32 tile = a2 & 0x3FF;
                    const bool xFlip = (a1 & 0x1000) != 0, yFlip = (a1 & 0x2000) != 0;
                    const u32 tileBase = mapping1D ? (tile * (32u << strideShift)) : ((tile & (c256 ? 0x3FEu : 0x3FFu)) * 32u);
                    const u32 rowTileStride = mapping1D ? ((u32)(sw >> 3) * (c256 ? 64u : 32u)) : 1024u;
                    const u32 palBase = objPal + (c256 ? 0u : ((u32)(a2 >> 12) * 32u));
                    const int yStart = std::max(0, oy), yEnd = std::min(192, oy + sh);
                    const int xStart = std::max(ox, -extend), xEnd = std::min(ox + sw, 256 + extend);
                    const uint8_t sideBits = (uint8_t)((xStart < 0 ? 1u : 0u) | (xEnd > 256 ? 2u : 0u));
                    for (int y = yStart; y < yEnd; y++)
                    {
                        if (!backRowCleared[y])
                        {
                            memset(&Back[(size_t)y * w], 0, (size_t)w * sizeof(uint32_t));
                            memset(&BackPrio[(size_t)y * w], 4, (size_t)w);
                            backRowCleared[y] = 1;
                        }
                        edgeSpriteRow[y] |= sideBits;
                        const int py = yFlip ? (sh - 1 - (y - oy)) : (y - oy);
                        const u32 tyBase = tileBase + (u32)(py >> 3) * rowTileStride + (u32)(py & 7) * (c256 ? 8u : 4u);
                        uint32_t* backRow = &Back[(size_t)y * w + extend];
                        uint8_t* prioRow = &BackPrio[(size_t)y * w + extend];
                        for (int x = xStart; x < xEnd; x++)
                        {
                            if (objPrio > prioRow[x]) continue;
                            const int px = xFlip ? (sw - 1 - (x - ox)) : (x - ox);
                            const u32 addr = c256
                                ? ((tyBase + (u32)(px >> 3) * 64u + (u32)(px & 7)) & objAddrMask)
                                : ((tyBase + (u32)(px >> 3) * 32u + (u32)((px & 7) >> 1)) & objAddrMask);
                            const u8 v = objVramDirect ? objVramDirect[addr & objVramMask] : C.Obj8(objBase + addr);
                            const int idx = c256 ? v : ((px & 1) ? (v >> 4) : (v & 0xF));
                            if (!idx) continue;
                            prioRow[x] = (uint8_t)objPrio;
                            backRow[x] = colour(palette(palBase + (u32)idx * 2u), 4, y);
                        }
                    }
                }
            }

            // Update trainer slide-off ghosts (only active during intro/Poké Ball throw)
            for (int side = 0; side < 2; side++)
            {
                Ghost& g = Ghosts[side];
                int x0 = 1 << 20, x1 = -(1 << 20), y0 = 1 << 20, y1 = -(1 << 20);
                if (anyEdgeSprite)
                {
                    for (const Box& b : Boxes)
                        if (side == 0 ? b.x < 0 : b.x + b.w > 256)
                        {
                            x0 = std::min(x0, b.x); x1 = std::max(x1, b.x + b.w);
                            y0 = std::min(y0, b.y); y1 = std::max(y1, b.y + b.h);
                        }
                }
                if (x1 > x0)
                {
                    const float edgeX = side == 0 ? (float)x0 : (float)x1;
                    g.vel = g.seen ? 0.5f * g.vel + 0.5f * (edgeX - g.edge) : 0;
                    g.edge = edgeX;
                    g.seen = true;
                    g.moving = false;
                    g.x = (float)x0;
                    g.y = std::max(0, y0);
                    g.w = x1 - x0;
                    g.h = std::min(192, y1) - g.y;
                    g.px.assign((size_t)g.w * g.h, 0);
                    g.prio.assign((size_t)g.w * g.h, 4);
                    for (int y = 0; y < g.h; y++)
                    {
                        if (!backRowCleared[g.y + y]) continue;
                        for (int x = std::max(x0, -extend); x < std::min(x1, 256 + extend); x++)
                        {
                            const int idx = (g.y + y) * w + x + extend;
                            if (BackPrio[idx] == 1 || BackPrio[idx] == 2)
                            {
                                g.px[(size_t)y * g.w + x - x0] = Back[idx];
                                g.prio[(size_t)y * g.w + x - x0] = BackPrio[idx];
                            }
                        }
                    }
                }
                else if (g.seen && (side == 0 ? g.vel < -0.5f : g.vel > 0.5f))
                {
                    g.moving = true;
                    g.seen = false;
                }
                else if (!g.moving)
                    g.seen = false;
                if (g.moving)
                {
                    g.x += g.vel;
                    if (side == 0 ? g.x + g.w <= -extend : g.x >= 256 + extend) g.moving = false;
                }
            }

            // 2. Core-2 per-row change tracking + Fast EdgePrio & RowFlat scan
            const bool canDiffRows = !C.nds && C.prevValid && PrevRenderValid && PrevRenderWidth == w &&
                PrevTopPixels.size() == 256 * 192 && PrevObjPrio.size() == 256 * 192;
            const u8* const objPrioAt = C.objPrio;
            const bool objPrioChanged = !canDiffRows || !SameBlocks(PrevObjPrio.data(), objPrioAt, 256 * 192);
            if (objPrioChanged)
            {
                if (PrevObjPrio.size() != 256 * 192) PrevObjPrio.resize(256 * 192);
                memcpy(PrevObjPrio.data(), objPrioAt, 256 * 192);
            }
            if (PrevTopPixels.size() != 256 * 192) PrevTopPixels.resize(256 * 192);
            bool sameRow[192];
            uint8_t rowFlat[192];
            uint32_t rowColour[192];
            uint8_t edgePrio[192][2];
            for (int y = 0; y < 192; y++)
            {
                const int off = y * 256;
                const uint32_t* px = top.pixels + off;
                const bool pxSame = canDiffRows && SameBlocks(PrevTopPixels.data() + off, px, 256 * sizeof(uint32_t));
                sameRow[y] = pxSame && !C.flagsChanged && !objPrioChanged;
                if (sameRow[y])
                {
                    rowFlat[y] = CachedRowFlat[y];
                    rowColour[y] = CachedRowColour[y];
                    edgePrio[y][0] = CachedEdgePrio[y][0];
                    edgePrio[y][1] = CachedEdgePrio[y][1];
                    continue;
                }
                if (!pxSame) memcpy(PrevTopPixels.data() + off, px, 256 * sizeof(uint32_t));
                const uint8_t* fl = top.flags + off;
                const uint8_t c0 = LayerClass(fl[0]), c1 = LayerClass(fl[255]);
                edgePrio[y][0] = (c0 & 0x0F) ? (uint8_t)(C.bgcnt[__builtin_ctz(c0)] & 3) : 4;
                edgePrio[y][1] = (c1 & 0x0F) ? (uint8_t)(C.bgcnt[__builtin_ctz(c1)] & 3) : 4;
                const uint32_t p0 = px[0] & 0xFFFFFFu;
                bool same = (((px[64] ^ p0) | (px[128] ^ p0) | (px[192] ^ p0) | (px[255] ^ p0)) & 0xFFFFFFu) == 0;
                if (same)
                {
#if defined(__ARM_NEON)
                    const uint32x4_t mask24 = vdupq_n_u32(0xFFFFFFu);
                    const uint32x4_t ref = vdupq_n_u32(p0);
                    for (int x = 0; x < 256; x += 16)
                    {
                        const uint32x4_t d0 = veorq_u32(vandq_u32(vld1q_u32(px + x), mask24), ref);
                        const uint32x4_t d1 = veorq_u32(vandq_u32(vld1q_u32(px + x + 4), mask24), ref);
                        const uint32x4_t d2 = veorq_u32(vandq_u32(vld1q_u32(px + x + 8), mask24), ref);
                        const uint32x4_t d3 = veorq_u32(vandq_u32(vld1q_u32(px + x + 12), mask24), ref);
                        const uint32x4_t acc = vorrq_u32(vorrq_u32(d0, d1), vorrq_u32(d2, d3));
                        const uint32x2_t pair = vorr_u32(vget_low_u32(acc), vget_high_u32(acc));
                        if (vget_lane_u32(pair, 0) | vget_lane_u32(pair, 1)) { same = false; break; }
                    }
#else
                    for (int x = 1; x < 256; x++)
                    {
                        if ((px[x] & 0xFFFFFFu) != p0) { same = false; break; }
                    }
#endif
                }
                rowFlat[y] = same ? 1 : 0;
                rowColour[y] = 0xFF000000u | p0;
                CachedRowFlat[y] = rowFlat[y];
                CachedRowColour[y] = rowColour[y];
                CachedEdgePrio[y][0] = edgePrio[y][0];
                CachedEdgePrio[y][1] = edgePrio[y][1];
            }

            // 3. Fast HP-box edge flood-fill (skip 48 KB NEON mask build when flags & objPrio unchanged!)
            const bool prevShift1 = CachedHpShift[1];
            const bool prevShift2 = CachedHpShift[2];
            const int prevY0_1 = CachedHpY0[0], prevY1_1 = CachedHpY1[0];
            const int prevY0_2 = CachedHpY0[1], prevY1_2 = CachedHpY1[1];
            auto hpPixel = [&](int i) { return objPrioAt[i] == 0 && LayerClass(top.flags[i]) == LAYER_OBJ; };
            bool anyEdgeHp = false;
            for (int y = 0; y < 192 && !anyEdgeHp; y++)
                if (hpPixel(y * 256) || hpPixel(y * 256 + 255)) anyEdgeHp = true;
            // Allow up to 8px horizontal shake margin off the screen edge when an HP box was
            // already shifted on the previous frame (prevents damage-hit shake teleport flicker).
            if (!anyEdgeHp && prevShift1 && prevY0_1 <= prevY1_1)
            {
                const int ya = std::max(0, prevY0_1 - 6), yb = std::min(191, prevY1_1 + 6);
                for (int y = ya; y <= yb && !anyEdgeHp; y++)
                    for (int x = 1; x <= 8; x++)
                        if (hpPixel(y * 256 + x)) { anyEdgeHp = true; break; }
            }
            if (!anyEdgeHp && prevShift2 && prevY0_2 <= prevY1_2)
            {
                const int ya = std::max(0, prevY0_2 - 6), yb = std::min(191, prevY1_2 + 6);
                for (int y = ya; y <= yb && !anyEdgeHp; y++)
                    for (int x = 247; x <= 254; x++)
                        if (hpPixel(y * 256 + x)) { anyEdgeHp = true; break; }
            }

            bool hpChanged = anyEdgeHp != CachedEdgeHp || PrevRenderWidth != w;
            if (anyEdgeHp && (hpChanged || C.flagsChanged || objPrioChanged || CachedHpMask.size() != 256 * 192))
            {
                HpMask.resize(256 * 192);
#if defined(__ARM_NEON)
                const uint8x16_t zero = vdupq_n_u8(0);
                const uint8x16_t bit4 = vdupq_n_u8(0x10), bit6 = vdupq_n_u8(0x40), bit7 = vdupq_n_u8(0x80);
                for (int i = 0; i < 256 * 192; i += 16)
                {
                    const uint8x16_t flags = vld1q_u8(top.flags + i);
                    const uint8x16_t obj = vorrq_u8(vtstq_u8(flags, bit7), vbicq_u8(vtstq_u8(flags, bit4), vtstq_u8(flags, bit6)));
                    vst1q_u8(HpMask.data() + i, vandq_u8(obj, vceqq_u8(vld1q_u8(objPrioAt + i), zero)));
                }
#else
                for (int i = 0; i < 256 * 192; i++) HpMask[i] = hpPixel(i);
#endif
                hpChanged = hpChanged || HpMask.size() != CachedHpMask.size() ||
                    !SameBlocks(HpMask.data(), CachedHpMask.data(), HpMask.size());
            }
            CachedEdgeHp = anyEdgeHp;
            auto& shift = CachedHpShift;
            auto& rowHasHp = CachedHpRows;
            auto& hpX0 = CachedHpX0;
            auto& hpX1 = CachedHpX1;
            if (hpChanged)
            {
                memset(shift, 0, sizeof(CachedHpShift));
                memset(rowHasHp, 0, sizeof(CachedHpRows));
                for (int y = 0; y < 192; y++)
                {
                    hpX0[y][0] = hpX0[y][1] = 256;
                    hpX1[y][0] = hpX1[y][1] = -1;
                }
            }
            if (hpChanged && anyEdgeHp)
            {
                HpMask.swap(CachedHpMask);
                if (Label.size() != 256 * 192) Label.resize(256 * 192);
                memset(Label.data(), 0, 256 * 192);
                shift[1] = shift[2] = true;
                int moved[3] = {};
                for (int side = 1; side <= 2; side++)
                {
                    Stack.clear();
                    const int edgeX = side == 1 ? 0 : 255;
                    // Label whole horizontal runs on discovery. Adjacent rows include
                    // one extra pixel at each end to retain diagonal connectivity.
                    auto labelRun = [&](int y, int x) {
                        const int base = y * 256;
                        int left = x, right = x;
                        while (left && CachedHpMask[base + left - 1] && !Label[base + left - 1]) --left;
                        while (right < 255 && CachedHpMask[base + right + 1] && !Label[base + right + 1]) ++right;
                        memset(Label.data() + base + left, side, right - left + 1);
                        moved[side] += right - left + 1;
                        rowHasHp[y] |= (uint8_t)side;
                        hpX0[y][side-1] = std::min<int>(hpX0[y][side-1], left);
                        hpX1[y][side-1] = std::max<int>(hpX1[y][side-1], right);
                        Stack.push_back((y << 16) | (left << 8) | right);
                        return right;
                    };
                    for (int y = 0; y < 192; ++y)
                    {
                        const int p = y * 256 + edgeX;
                        if (CachedHpMask[p] && !Label[p]) labelRun(y, edgeX);
                    }
                    const bool hadPrev = (side == 1)
                        ? (prevShift1 && prevY0_1 <= prevY1_1)
                        : (prevShift2 && prevY0_2 <= prevY1_2);
                    if (moved[side] == 0 && hadPrev)
                    {
                        const int ya = std::max(0, (side == 1 ? prevY0_1 : prevY0_2) - 6);
                        const int yb = std::min(191, (side == 1 ? prevY1_1 : prevY1_2) + 6);
                        const int xa = (side == 1) ? 1 : 247;
                        const int xb = (side == 1) ? 8 : 254;
                        for (int y = ya; y <= yb; ++y)
                            for (int x = xa; x <= xb; ++x)
                            {
                                const int p = y * 256 + x;
                                if (CachedHpMask[p] && !Label[p]) x = labelRun(y, x);
                            }
                    }
                    while (!Stack.empty())
                    {
                        const int run = Stack.back();
                        Stack.pop_back();
                        const int y = run >> 16;
                        const int left = std::max(0, ((run >> 8) & 255) - 1);
                        const int right = std::min(255, (run & 255) + 1);
                        for (int ny : {y - 1, y + 1})
                        {
                            if (ny < 0 || ny >= 192) continue;
                            for (int x = left; x <= right; ++x)
                            {
                                const int p = ny * 256 + x;
                                if (CachedHpMask[p] && !Label[p]) x = labelRun(ny, x);
                            }
                        }
                    }
                }
                if (moved[1] == 0 || moved[1] > 256 * 192 / 3) shift[1] = false;
                if (moved[2] == 0 || moved[2] > 256 * 192 / 3) shift[2] = false;
                for (int y = 0; y < 192; y++)
                {
                    if ((rowHasHp[y] & 1) && hpX1[y][0] == 255) shift[1] = false;
                    if ((rowHasHp[y] & 2) && hpX0[y][1] == 0) shift[2] = false;
                }
                CachedHpY0[0] = CachedHpY0[1] = 192;
                CachedHpY1[0] = CachedHpY1[1] = -1;
                for (int y = 0; y < 192; y++)
                {
                    if ((rowHasHp[y] & 1) && shift[1])
                    {
                        if (y < CachedHpY0[0]) CachedHpY0[0] = (int16_t)y;
                        CachedHpY1[0] = (int16_t)y;
                    }
                    if ((rowHasHp[y] & 2) && shift[2])
                    {
                        if (y < CachedHpY0[1]) CachedHpY0[1] = (int16_t)y;
                        CachedHpY1[1] = (int16_t)y;
                    }
                }
                // Build center 256x192 shifted-HP mask (bit0=original HP erased, bit1=shifted HP stamped in center)
                // for layered VitaGL 3D foreground overlay pass (only rebuilt when HP boxes change!).
                CenterHpMask.assign(256 * 192, 0);
                for (int y = 0; y < 192; y++)
                {
                    if (!rowHasHp[y]) continue;
                    const uint8_t* lblRow = &Label[y * 256];
                    uint8_t* mRow = &CenterHpMask[y * 256];
                    if ((rowHasHp[y] & 1) && shift[1])
                    {
                        for (int sx = hpX0[y][0]; sx <= hpX1[y][0]; sx++)
                        {
                            if (lblRow[sx] == 1)
                            {
                                mRow[sx] |= 1u;
                                const int cx = sx - extend;
                                if (cx >= 0 && cx < 256) mRow[cx] |= 2u;
                            }
                        }
                    }
                    if ((rowHasHp[y] & 2) && shift[2])
                    {
                        for (int sx = hpX0[y][1]; sx <= hpX1[y][1]; sx++)
                        {
                            if (lblRow[sx] == 2)
                            {
                                mRow[sx] |= 1u;
                                const int cx = sx + extend;
                                if (cx >= 0 && cx < 256) mRow[cx] |= 2u;
                            }
                        }
                    }
                }
            }
            else if (hpChanged && !anyEdgeHp)
            {
                CenterHpMask.clear();
                CachedHpY0[0] = CachedHpY0[1] = 192;
                CachedHpY1[0] = CachedHpY1[1] = -1;
            }

            // 4. Single-pass direct output into Pixels (cached BG + CachedBgPrio + fast sprite overlay)
            uint32_t palArgb[256];
            for (int pi = 0; pi < 256; pi++)
                palArgb[pi] = rgb555ToArgb(palette((u32)pi * 2u));

            struct TileMemo { u32 mapAddr = ~0u; int sy = -1; u8 idx[8]; } tileMemo[4];
            auto layerPixelWithPrio = [&](int x, int y, uint8_t& outPrio) -> uint32_t {
                const bool noEff = rowNoEffect[y] != 0;
                for (int i = 0; i < nLayers; i++)
                {
                    const Layer& l = layers[i];
                    const int sx = (C.lineScroll[y][l.num][0] + x) & 511;
                    const int sy = (C.lineScroll[y][l.num][1] + y) & (l.mapH - 1);
                    const int tx = sx >> 3, ty = sy >> 3;
                    const u32 block = (tx >> 5) + ((ty >> 5) << 1);
                    const u32 mapAddr = l.mapBase + block * 0x800 + (((ty & 31) << 5) + (tx & 31)) * 2;
                    TileMemo& tm = tileMemo[i];
                    if (tm.mapAddr != mapAddr || tm.sy != sy)
                    {
                        tm.mapAddr = mapAddr;
                        tm.sy = sy;
                        const u16 e = fastBg16(mapAddr);
                        const int py = (e & 0x800) ? (7 - (sy & 7)) : (sy & 7);
                        const bool xf = (e & 0x400) != 0;
                        if (l.c256)
                        {
                            const u32 base = l.charBase + (e & 0x3FF) * 64 + py * 8;
                            for (int p = 0; p < 8; p++) tm.idx[p] = fastBg8(base + (xf ? (7 - p) : p));
                        }
                        else
                        {
                            const u32 base = l.charBase + (e & 0x3FF) * 32 + py * 4;
                            const u8 palOff = (u8)((e >> 12) * 16);
                            for (int p = 0; p < 4; p++)
                            {
                                const u8 two = fastBg8(base + p);
                                const u8 lo = two & 0xFu, hi = two >> 4;
                                if (!xf)
                                {
                                    tm.idx[p * 2] = lo ? (u8)(lo + palOff) : 0;
                                    tm.idx[p * 2 + 1] = hi ? (u8)(hi + palOff) : 0;
                                }
                                else
                                {
                                    tm.idx[7 - p * 2] = lo ? (u8)(lo + palOff) : 0;
                                    tm.idx[6 - p * 2] = hi ? (u8)(hi + palOff) : 0;
                                }
                            }
                        }
                    }
                    const int idx = tm.idx[sx & 7];
                    if (idx)
                    {
                        outPrio = (uint8_t)l.prio;
                        return noEff ? palArgb[idx] : colour(palette((u32)idx * 2u), l.num, y);
                    }
                }
                outPrio = 4;
                return noEff ? palArgb[0] : colour(backdropColour, 5, y);
            };

            // Fast per-layer, per-tile 8-pixel horizontal span decoder for widened side strips
            // (eliminates 8x redundant map/scroll/layer lookup per pixel on animated battle BGs).
            auto fillStrip = [&](uint32_t* dst, uint8_t* dstPrio, int startX, int count, int y) {
                const bool noEff = rowNoEffect[y] != 0;
                const uint32_t bd = noEff ? palArgb[0] : colour(backdropColour, 5, y);
                std::fill_n(dst, count, bd);
                memset(dstPrio, 4, (size_t)count);
                for (int i = nLayers - 1; i >= 0; i--)
                {
                    const Layer& l = layers[i];
                    const uint8_t lprio = (uint8_t)l.prio;
                    const int scrollX = C.lineScroll[y][l.num][0];
                    const int sy = (C.lineScroll[y][l.num][1] + y) & (l.mapH - 1);
                    const int ty = sy >> 3;
                    const u32 mapRowBase = l.mapBase + (u32)((ty >> 5) << 1) * 0x800u + (u32)((ty & 31) << 5) * 2u;
                    int k = 0;
                    while (k < count)
                    {
                        const int sx = (scrollX + startX + k) & 511;
                        const int tx = sx >> 3;
                        const int subX = sx & 7;
                        const int span = std::min(count - k, 8 - subX);
                        const u32 mapAddr = mapRowBase + (u32)(tx >> 5) * 0x800u + (u32)(tx & 31) * 2u;
                        const u16 e = fastBg16(mapAddr);
                        const int py = (e & 0x800) ? (7 - (sy & 7)) : (sy & 7);
                        const bool xf = (e & 0x400) != 0;
                        if (l.c256)
                        {
                            const u32 base = l.charBase + (u32)(e & 0x3FF) * 64u + (u32)py * 8u;
                            for (int p = 0; p < span; p++)
                            {
                                const u8 idx = fastBg8(base + (u32)(xf ? (7 - (subX + p)) : (subX + p)));
                                if (idx)
                                {
                                    dst[k + p] = noEff ? palArgb[idx] : colour(palette((u32)idx * 2u), l.num, y);
                                    dstPrio[k + p] = lprio;
                                }
                            }
                        }
                        else
                        {
                            const u32 base = l.charBase + (u32)(e & 0x3FF) * 32u + (u32)py * 4u;
                            u32 row4 = 0;
                            if (bgVramDirect)
                                memcpy(&row4, bgVramDirect + (base & bgVramMask & ~3u), 4);
                            else
                                row4 = (u32)fastBg8(base) | ((u32)fastBg8(base + 1) << 8) |
                                       ((u32)fastBg8(base + 2) << 16) | ((u32)fastBg8(base + 3) << 24);
                            if (row4)
                            {
                                const u8 palOff = (u8)((e >> 12) * 16);
                                if (!xf && subX == 0 && span == 8 && noEff)
                                {
                                    const uint32_t* palRow = palArgb + palOff;
                                    for (int p = 0; p < 4; p++)
                                    {
                                        const u8 two = (u8)(row4 >> (p * 8));
                                        if (!two) continue;
                                        const u8 lo = two & 0xFu, hi = two >> 4;
                                        if (lo) { dst[k + p * 2] = palRow[lo]; dstPrio[k + p * 2] = lprio; }
                                        if (hi) { dst[k + p * 2 + 1] = palRow[hi]; dstPrio[k + p * 2 + 1] = lprio; }
                                    }
                                }
                                else if (noEff)
                                {
                                    const uint32_t* palRow = palArgb + palOff;
                                    if (!xf)
                                    {
                                        u32 r4 = row4 >> (subX * 4);
                                        for (int p = 0; p < span; p++, r4 >>= 4)
                                        {
                                            const u8 nib = (u8)(r4 & 0xFu);
                                            if (nib) { dst[k + p] = palRow[nib]; dstPrio[k + p] = lprio; }
                                        }
                                    }
                                    else
                                    {
                                        for (int p = 0; p < span; p++)
                                        {
                                            const u8 nib = (u8)((row4 >> ((7 - (subX + p)) * 4)) & 0xFu);
                                            if (nib) { dst[k + p] = palRow[nib]; dstPrio[k + p] = lprio; }
                                        }
                                    }
                                }
                                else
                                {
                                    for (int p = 0; p < span; p++)
                                    {
                                        const int px = xf ? (7 - (subX + p)) : (subX + p);
                                        const u8 nib = (u8)((row4 >> (px * 4)) & 0xFu);
                                        if (nib)
                                        {
                                            const u8 idx = (u8)(palOff + nib);
                                            dst[k + p] = colour(palette((u32)idx * 2u), l.num, y);
                                            dstPrio[k + p] = lprio;
                                        }
                                    }
                                }
                            }
                        }
                        k += span;
                    }
                }
            };

            const u32 bgVersion = C.nds ? C.bgWriteSeq : C.bgContentVersion;
            const bool commonChanged = CachedBgWidth != w || CachedBgUnit != unitNum ||
                CachedLiveBg != (C.nds != nullptr) || CachedBgSeq != bgVersion ||
                CachedBgDisp != dispcnt || CachedBgShown != shown || CachedBgLayers != layerMask ||
                memcmp(CachedBgCnt, C.bgcnt, sizeof(CachedBgCnt)) ||
                memcmp(CachedBgPal, C.pal, sizeof(CachedBgPal));
            bool bgRowChanged[192];
            if (CachedBgPx.size() != (size_t)w * 192)
            {
                CachedBgPx.resize((size_t)w * 192);
                memset(CachedBgStripValid, 0, sizeof(CachedBgStripValid));
            }
            if (CachedBgPrio.size() != (size_t)w * 192) CachedBgPrio.resize((size_t)w * 192);
            for (int y = 0; y < 192; y++)
            {
                bool changed = commonChanged ||
                    memcmp(CachedBgBlend[y], C.lineBlend[y], sizeof(CachedBgBlend[y]));
                for (int i = 0; i < nLayers && !changed; ++i)
                {
                    const int bg = layers[i].num;
                    changed = memcmp(CachedBgScroll[y][bg], C.lineScroll[y][bg], sizeof(CachedBgScroll[y][bg])) != 0;
                }
                if (changed) CachedBgStripValid[y] = 0;
                const uint8_t* const flRow = top.flags + y * 256;
                const uint8_t* const lblRow = anyEdgeHp ? &Label[y * 256] : nullptr;
                const uint8_t cL = LayerClass(flRow[0]);
                const uint8_t cR = LayerClass(flRow[255]);
                const bool needL = !rowFlat[y] && ((lblRow && lblRow[0] && shift[lblRow[0]]) || (cL & layerMask) || cL == LAYER_3D || cL == LAYER_OBJ);
                const bool needR = !rowFlat[y] && ((lblRow && lblRow[255] && shift[lblRow[255]]) || (cR & layerMask) || cR == LAYER_3D || cR == LAYER_OBJ);
                const bool fillL = needL && !(CachedBgStripValid[y] & 1u);
                const bool fillR = needR && !(CachedBgStripValid[y] & 2u);
                bgRowChanged[y] = changed || fillL || fillR;
                if (fillL || fillR)
                {
                    uint32_t* bg = CachedBgPx.data() + (size_t)y * w;
                    uint8_t* bgp = CachedBgPrio.data() + (size_t)y * w;
                    if (fillL) { fillStrip(bg, bgp, -extend, extend, y); CachedBgStripValid[y] |= 1u; }
                    if (fillR) { fillStrip(bg + extend + 256, bgp + extend + 256, 256, extend, y); CachedBgStripValid[y] |= 2u; }
                }
                if ((changed || hpChanged) && anyEdgeHp)
                {
                    uint32_t* bg = CachedBgPx.data() + (size_t)y * w + extend;
                    uint8_t dummyPrio = 4;
                    for (int side = 0; side < 2; side++)
                        if ((rowHasHp[y] & (side + 1)) && shift[side + 1])
                            for (int x = hpX0[y][side]; x <= hpX1[y][side]; x++)
                                if (Label[y * 256 + x] == side + 1) bg[x] = layerPixelWithPrio(x, y, dummyPrio);
                }

            }
            CachedBgWidth = w;
            CachedBgUnit = unitNum;
            CachedLiveBg = C.nds != nullptr;
            CachedBgSeq = bgVersion;
            CachedBgDisp = dispcnt;
            CachedBgShown = shown;
            CachedBgLayers = layerMask;
            memcpy(CachedBgCnt, C.bgcnt, sizeof(CachedBgCnt));
            memcpy(CachedBgScroll, C.lineScroll, sizeof(CachedBgScroll));
            memcpy(CachedBgBlend, C.lineBlend, sizeof(CachedBgBlend));
            memcpy(CachedBgPal, C.pal, sizeof(CachedBgPal));
            uint64_t rewrittenRows[3] = {};
            const bool havePreviousPixels = Pixels.size() == (size_t)w * 192;
            if (!havePreviousPixels) Pixels.resize((size_t)w * 192);
            RowScratch.resize(w);
            const bool anyGhost = Ghosts[0].moving || Ghosts[1].moving;
#if defined(__ARM_NEON)
            const uint32x4_t opaque32 = vdupq_n_u32(0xFF000000u);
#endif
            for (int y = 0; y < 192; y++)
            {
                if (!C.nds && sameRow[y] && !bgRowChanged[y] && !hpChanged && !edgeSpriteRow[y] && !anyGhost && !PrevHadEdgeSprite)
                    continue;
                uint32_t* const row = RowScratch.data();
                const uint32_t* const bgRow = &CachedBgPx[(size_t)y * w];
                const uint8_t* const bgpRow = &CachedBgPrio[(size_t)y * w];
                const uint32_t* const topRow = top.pixels + y * 256;
                const uint8_t* const flRow = top.flags + y * 256;
                const uint8_t* const lblRow = anyEdgeHp ? &Label[y * 256] : nullptr;

                // Left strip (x = 0..extend-1)
                const uint8_t cL = LayerClass(flRow[0]);
                const bool flatL = !(lblRow && lblRow[0] && shift[lblRow[0]]) && !(cL & layerMask) && cL != LAYER_3D && cL != LAYER_OBJ;
                if (flatL)
                    std::fill_n(row, extend, 0xFF000000u | topRow[0]);
                else if (rowFlat[y])
                    std::fill_n(row, extend, rowColour[y]);
                else
                {
                    std::copy_n(bgRow, extend, row);
                    if (edgeSpriteRow[y] & 1u)
                    {
                        const uint32_t* const bRow = &Back[(size_t)y * w];
                        const uint8_t* const bpRow = &BackPrio[(size_t)y * w];
                        const uint8_t epL = edgePrio[y][0];
                        for (int x = 0; x < extend; x++)
                        {
                            const uint8_t sp = bpRow[x];
                            if (sp <= epL && sp <= bgpRow[x] && bRow[x])
                                row[x] = bRow[x];
                        }
                    }
                }

                // Center (x = extend..extend+255): fast NEON opaque copy
                uint32_t* const ctr = row + extend;
#if defined(__ARM_NEON)
                for (int sx = 0; sx < 256; sx += 16)
                {
                    vst1q_u32(ctr + sx, vorrq_u32(vld1q_u32(topRow + sx), opaque32));
                    vst1q_u32(ctr + sx + 4, vorrq_u32(vld1q_u32(topRow + sx + 4), opaque32));
                    vst1q_u32(ctr + sx + 8, vorrq_u32(vld1q_u32(topRow + sx + 8), opaque32));
                    vst1q_u32(ctr + sx + 12, vorrq_u32(vld1q_u32(topRow + sx + 12), opaque32));
                }
#else
                for (int sx = 0; sx < 256; sx++) ctr[sx] = 0xFF000000u | topRow[sx];
#endif

                // Right strip (x = extend+256..w-1)
                const uint8_t cR = LayerClass(flRow[255]);
                const bool flatR = !(lblRow && lblRow[255] && shift[lblRow[255]]) && !(cR & layerMask) && cR != LAYER_3D && cR != LAYER_OBJ;
                if (flatR)
                    std::fill_n(row + extend + 256, extend, 0xFF000000u | topRow[255]);
                else if (rowFlat[y])
                    std::fill_n(row + extend + 256, extend, rowColour[y]);
                else
                {
                    const int rOff = extend + 256;
                    std::copy_n(bgRow + rOff, extend, row + rOff);
                    if (edgeSpriteRow[y] & 2u)
                    {
                        const uint32_t* const bRow = &Back[(size_t)y * w + rOff];
                        const uint8_t* const bpRow = &BackPrio[(size_t)y * w + rOff];
                        const uint8_t* const bgpR = bgpRow + rOff;
                        const uint8_t epR = edgePrio[y][1];
                        for (int x = 0; x < extend; x++)
                        {
                            const uint8_t sp = bpRow[x];
                            if (sp <= epR && sp <= bgpR[x] && bRow[x])
                                row[rOff + x] = bRow[x];
                        }
                    }
                }

                // Clear original HP-box footprints in center (fill with battle BG behind them)
                if (rowHasHp[y])
                {
                    if ((rowHasHp[y] & 1) && shift[1])
                    {
                        for (int sx = hpX0[y][0]; sx <= hpX1[y][0]; sx++)
                            if (lblRow[sx] == 1) ctr[sx] = bgRow[extend + sx];
                    }
                    if ((rowHasHp[y] & 2) && shift[2])
                    {
                        for (int sx = hpX0[y][1]; sx <= hpX1[y][1]; sx++)
                            if (lblRow[sx] == 2) ctr[sx] = bgRow[extend + sx];
                    }
                }

                // Moving trainer slide-off ghosts (if any)
                if (anyGhost)
                {
                    for (const Ghost& g : Ghosts)
                    {
                        if (!g.moving || y < g.y || y >= g.y + g.h) continue;
                        const int gx = (int)std::lround(g.x);
                        for (int i = 0; i < g.w; i++)
                        {
                            const int sx = gx + i;
                            const size_t gi = (size_t)(y - g.y) * g.w + i;
                            const uint32_t c = g.px[gi];
                            if (!c || sx < -extend || sx >= 256 + extend) continue;
                            if (sx < 0 || sx >= 256)
                            {
                                if (g.prio[gi] > edgePrio[y][sx >= 256 ? 1 : 0]) continue;
                            }
                            else if ((LayerClass(flRow[sx]) & windowLayers) != 0)
                                continue;
                            row[sx + extend] = c;
                        }
                    }
                }

                // Stamp shifted HP boxes out at the left and right edges of the 16:9 screen
                if (rowHasHp[y])
                {
                    if ((rowHasHp[y] & 1) && shift[1])
                    {
                        for (int sx = hpX0[y][0]; sx <= hpX1[y][0]; sx++)
                            if (lblRow[sx] == 1) row[sx] = 0xFF000000u | topRow[sx];
                    }
                    if ((rowHasHp[y] & 2) && shift[2])
                    {
                        for (int sx = hpX0[y][1]; sx <= hpX1[y][1]; sx++)
                            if (lblRow[sx] == 2) row[sx + 2 * extend] = 0xFF000000u | topRow[sx];
                    }
                }

                uint32_t* const savedRow = Pixels.data() + (size_t)y * w;
                if (!havePreviousPixels || !SameBlocks(savedRow, row, size_t(w) * sizeof(uint32_t)))
                {
                    memcpy(savedRow, row, size_t(w) * sizeof(uint32_t));
                    rewrittenRows[y >> 6] |= uint64_t{1} << (y & 63);
                }
            }

            const unsigned now = GrabFrame.load(std::memory_order_relaxed);
            Counted = true;
            LastFrame = now;
            out = WideImage();
            out.pixels = Pixels.data();
            out.w = w;
            out.h = 192;
            out.placed = true;
            out.baseX = -extend;
            VitaRowsAvailable = !C.nds;
            PrevRenderValid = !C.nds;
            PrevRenderWidth = w;
            PrevHadEdgeSprite = anyEdgeSprite || anyGhost;
            if (rewrittenRows[0] || rewrittenRows[1] || rewrittenRows[2]) ++RenderSerial;
            out.serial = RenderSerial;
            std::copy_n(rewrittenRows, 3, out.rewrittenRows);
            return;
        }
#endif

        // The sprites other than the HP boxes (which are the only ones at the front, priority
        // 0): the trainer, and the platforms the Pokémon stand on as they slide in at the start
        // of a battle. They are drawn here too: beyond the edges of the screen, where the 2D
        // engine does not draw them, and under an HP box moved away from the edge.
        Back.assign((size_t)outW * 192, 0);
        BackPrio.assign((size_t)outW * 192, 4);
        // Where the wild Pokémon's platform is while it is a sprite (as it slides in).
        int platLeft = 1 << 20, platRight = -(1 << 20);
        Boxes.clear();
        auto outIndex = [&](int x, int y) { return y * outW + x + extend; };
        {
            static const uint8_t sizes[4][4][2] = {
                { { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
                { { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
                { { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
                { { 8, 8 }, { 8, 8 }, { 8, 8 }, { 8, 8 } } };
            const u16* oam = (const u16*)C.oam;
            const u32 objBase = unitNum == 0 ? 0x06400000 : 0x06600000;
            const u32 objPal = 0x200;
            const u32 objAddrMask = unitNum == 0 ? 0x3FFFFu : 0x1FFFFu;
            const bool mapping1D = (dispcnt & 0x10) != 0;
            const u32 strideShift = (dispcnt >> 20) & 3;
            const u8* objVramDirect = C.nds ? nullptr : C.objVram.data();
            const u32 objVramMask = C.nds ? 0u : (u32)(C.objVram.size() - 1);
            for (int o = 127; o >= 0; o--)                                  // the first sprite in front
            {
                const u16 a0 = oam[o * 4], a1 = oam[o * 4 + 1], a2 = oam[o * 4 + 2];
                if ((a0 & 0x300) == 0x200 || (a0 >> 14) == 3) continue;     // hidden
                int sw = sizes[a0 >> 14][a1 >> 14][0], sh = sizes[a0 >> 14][a1 >> 14][1];
                const bool affine = a0 & 0x100;
                if ((a0 & 0x300) == 0x300) { sw *= 2; sh *= 2; }            // double-size rotation
                int ox = a1 & 0x1FF, oy = a0 & 0xFF;
                if (ox >= 256) ox -= 512;
                if (oy + sh > 256) oy -= 256;
                const int objPrio = (a2 >> 10) & 3;
                const bool front = objPrio == 0;
                if (objPrio == 3 && oy + sh / 2 < 100 && !affine)
                {
                    platLeft = std::min(platLeft, ox);
                    platRight = std::max(platRight, ox + sw);
                }
                const int mode = (a0 >> 10) & 3;
                const bool c256 = a0 & 0x2000;
                if (mode == 2) continue;                                    // a window, not a picture
                if (front || !(shown & 0x10)) continue;                     // an HP box, or hidden outside the windows
                if (affine || mode == 3 || (c256 && (dispcnt & (1u << 31)))) continue; // not decoded here
                if (objPrio != 3) Boxes.push_back({ ox, oy, sw, sh });
                const u32 tile = a2 & 0x3FF;
                const bool xFlip = (a1 & 0x1000) != 0;
                const bool yFlip = (a1 & 0x2000) != 0;
                const u32 tileBase = mapping1D ? (tile * (32u << strideShift)) : ((tile & (c256 ? 0x3FEu : 0x3FFu)) * 32u);
                const u32 rowTileStride = mapping1D ? ((u32)(sw >> 3) * (c256 ? 64u : 32u)) : 1024u;
                const u32 palBase = objPal + (c256 ? 0u : ((u32)(a2 >> 12) * 32u));
                const int yStart = std::max(0, oy), yEnd = std::min(192, oy + sh);
                const int xStart = std::max(ox, -extend), xEnd = std::min(ox + sw, 256 + extend);
                for (int y = yStart; y < yEnd; y++)
                {
                    const int py = yFlip ? (sh - 1 - (y - oy)) : (y - oy);
                    const u32 tyBase = tileBase + (u32)(py >> 3) * rowTileStride + (u32)(py & 7) * (c256 ? 8u : 4u);
                    uint32_t* backRow = &Back[(size_t)y * outW + extend];
                    uint8_t* prioRow = &BackPrio[(size_t)y * outW + extend];
                    for (int x = xStart; x < xEnd; x++)
                    {
                        if (objPrio > prioRow[x]) continue;
                        const int px = xFlip ? (sw - 1 - (x - ox)) : (x - ox);
                        u32 addr;
                        if (c256)
                            addr = (tyBase + (u32)(px >> 3) * 64u + (u32)(px & 7)) & objAddrMask;
                        else
                            addr = (tyBase + (u32)(px >> 3) * 32u + (u32)((px & 7) >> 1)) & objAddrMask;
                        const u8 v = objVramDirect ? objVramDirect[addr & objVramMask] : C.Obj8(objBase + addr);
                        const int idx = c256 ? v : ((px & 1) ? (v >> 4) : (v & 0xF));
                        if (!idx) continue;
                        prioRow[x] = (uint8_t)objPrio;
                        backRow[x] = colour(palette(palBase + (u32)idx * 2u), 4, y);
                    }
                }
            }
        }

        // A trainer leaving the screen (the player, after throwing the Poké Ball) is hidden by
        // the game once it is past the edge of the screen, before it is past the edge of the
        // view: it is kept going, at the speed it had, until it is out of the view.
        for (int side = 0; side < 2; side++)
        {
            Ghost& g = Ghosts[side];
            // The sprites across this edge, with those touching them.
            int x0 = 1 << 20, x1 = -(1 << 20), y0 = 1 << 20, y1 = -(1 << 20);
            for (const Box& b : Boxes)
                if (side == 0 ? b.x < 0 : b.x + b.w > 256)
                {
                    x0 = std::min(x0, b.x); x1 = std::max(x1, b.x + b.w);
                    y0 = std::min(y0, b.y); y1 = std::max(y1, b.y + b.h);
                }
            if (x1 > x0)
                for (bool grew = true; grew;)
                {
                    grew = false;
                    for (const Box& b : Boxes)
                        if (b.x <= x1 && b.x + b.w >= x0 && b.y <= y1 && b.y + b.h >= y0 &&
                            (b.x < x0 || b.x + b.w > x1 || b.y < y0 || b.y + b.h > y1))
                        {
                            x0 = std::min(x0, b.x); x1 = std::max(x1, b.x + b.w);
                            y0 = std::min(y0, b.y); y1 = std::max(y1, b.y + b.h);
                            grew = true;
                        }
                }
            if (x1 > x0)
            {
                // Seen: its picture, and how fast it is moving.
                const float edgeX = side == 0 ? x0 : x1;
                g.vel = g.seen ? 0.5f * g.vel + 0.5f * (edgeX - g.edge) : 0;
                g.edge = edgeX;
                g.seen = true;
                g.moving = false;
                g.x = x0;
                g.y = std::max(0, y0);
                g.w = x1 - x0;
                g.h = std::min(192, y1) - g.y;
                g.px.assign((size_t)g.w * g.h, 0);
                g.prio.assign((size_t)g.w * g.h, 4);
                for (int y = 0; y < g.h; y++)
                    for (int x = std::max(x0, -extend); x < std::min(x1, 256 + extend); x++)
                    {
                        const int i = outIndex(x, g.y + y);
                        if (BackPrio[i] == 1 || BackPrio[i] == 2)
                        {
                            g.px[(size_t)y * g.w + x - x0] = Back[i];
                            g.prio[(size_t)y * g.w + x - x0] = BackPrio[i];
                        }
                    }
            }
            else if (g.seen && (side == 0 ? g.vel < -0.5f : g.vel > 0.5f))
            {
                g.moving = true;                                        // gone: carried on
                g.seen = false;
            }
            else if (!g.moving)
                g.seen = false;
            if (g.moving)
            {
                g.x += g.vel;
                if (side == 0 ? g.x + g.w <= -extend : g.x >= 256 + extend) g.moving = false;
            }
        }

        // The 2D layers at a point: the colour and the priority of the frontmost (4 for the
        // backdrop), and whether it is a sprite (in front of a background of the same priority).
        // The 8 pixels of the tile row last read on each background, as palette indices (0:
        // clear): the pixels beside the screen are asked for one after the other along a row,
        // so a tile's map entry and its row of pixels are read once instead of for each pixel.
        struct TileMemo { u32 mapAddr = ~0u; int sy = -1; u8 idx[8]; } tileMemo[4];
        auto layerPixel = [&](int x, int y, int& prio, bool& obj) -> uint32_t {
            uint32_t sprite = Back[outIndex(x, y)];
            const int spritePrio = BackPrio[outIndex(x, y)];
            if ((x < 0 || x >= 256) && spritePrio > EdgePrio[y * 2 + (x >= 256)]) sprite = 0;
            obj = false;
            if ((x < 0 || x >= 256) && RowFlat[y])
            {
                // A row the screen shows in one colour (see RowFlat) is that colour beside it,
                // without the sprites the game keeps off the screen there.
                prio = RowPrio[y];
                return RowColour[y];
            }
            for (int i = 0; i <= nLayers; i++)
            {
                if (sprite && (i == nLayers || layers[i].prio >= spritePrio))
                {
                    prio = spritePrio;
                    obj = true;
                    return sprite;
                }
                if (i == nLayers) break;
                const Layer& l = layers[i];
                const int sx = (C.lineScroll[y][l.num][0] + x) & 511;
                const int sy = (C.lineScroll[y][l.num][1] + y) & (l.mapH - 1);
                const int tx = sx >> 3, ty = sy >> 3;
                const u32 block = (tx >> 5) + ((ty >> 5) << 1);
                const u32 mapAddr = l.mapBase + block * 0x800 + (((ty & 31) << 5) + (tx & 31)) * 2;
                TileMemo& tm = tileMemo[i];
                if (tm.mapAddr != mapAddr || tm.sy != sy)
                {
                    tm.mapAddr = mapAddr;
                    tm.sy = sy;
                    const u16 e = vram16(mapAddr);
                    const int py = (e & 0x800) ? 7 - (sy & 7) : sy & 7;
                    for (int p = 0; p < 8; p++)
                    {
                        const int px = (e & 0x400) ? 7 - p : p;
                        int v;
                        if (l.c256)
                            v = vram8(l.charBase + (e & 0x3FF) * 64 + py * 8 + px);
                        else
                        {
                            const u8 two = vram8(l.charBase + (e & 0x3FF) * 32 + py * 4 + (px >> 1));
                            v = (px & 1) ? two >> 4 : two & 0xF;
                            if (v) v += (e >> 12) * 16;
                        }
                        tm.idx[p] = (u8)v;
                    }
                }
                const int idx = tm.idx[sx & 7];
                if (idx)
                {
                    prio = l.prio;
                    return colour(palette(idx * 2), l.num, y);
                }
            }
            prio = 4;
            return colour(backdropColour, 5, y);
        };

        // A row of the screen in one colour from edge to edge (the plain screen a battle
        // opens with) is continued in that colour, not with the rest of the map: the half of
        // the map the game does not show is not always more of the same (in the opening, it
        // and the wide 3D picture have things there that would flash beside the screen).
        RowFlat.assign(192, 0);
        RowColour.assign(192, 0);
        RowPrio.assign(192, 4);
        // Beside the screen a sprite is only drawn where it would be in front of the
        // background at that edge of the screen in its row: the message box hides the
        // trainer on the screen, and does beside it too (where its map is empty).
        EdgePrio.assign(192 * 2, 4);
        for (int y = 0; y < 192; y++)
            for (int side = 0; side < 2; side++)
            {
                const uint8_t c = LayerClass(top.flags[y * 256 + (side ? 255 : 0)]);
                if (c & 0x0F) EdgePrio[y * 2 + side] = C.bgcnt[__builtin_ctz(c)] & 3;
            }
        for (int y = 0; y < 192; y++)
        {
            // In one colour, whatever draws it (in the opening a sprite in the same blue
            // stands at the edge); the priority is that of the background showing.
            const uint32_t* px = &top.pixels[y * 256];
            bool same = true;
            uint8_t bg = 0;
            for (int x = 0; x < 256 && same; x++)
            {
                same = (px[x] & 0xFFFFFF) == (px[0] & 0xFFFFFF);
                const uint8_t c = LayerClass(top.flags[y * 256 + x]);
                if (!bg && (c & 0x0F)) bg = c;
            }
            if (!same) continue;
            RowFlat[y] = 1;
            RowColour[y] = 0xFF000000 | px[0];
            if (bg) RowPrio[y] = C.bgcnt[__builtin_ctz(bg)] & 3;
        }

        // With the 3D layer (BG0) over them where it is in front.
        const bool use3D = world && world->pixels && !world->placed && world->w > 0 && (dispcnt & 0x100) && (dispcnt & 8) && (shown & 1);
        const int prio3D = C.bgcnt[0] & 3;
        const float viewLeft = 128 - viewWidth / 2;
        auto bgPixel = [&](int x, int y) -> uint32_t {
            int prio;
            bool obj;
            const uint32_t c = layerPixel(x, y, prio, obj);
            if (!use3D || prio < prio3D || (obj && prio == prio3D)) return c;
            // Nor what the 3D picture has there (in the opening, white pieces the game keeps
            // just off the screen).
            if ((x < 0 || x >= 256) && RowFlat[y]) return c;
            int wx = (int)((x + 0.5f - viewLeft) / viewWidth * world->w), wy = (int)((y + 0.5f) / 192 * world->h);
            if (wx < 0 || wx >= world->w || wy < 0 || wy >= world->h) return c;
            const uint32_t w3 = world->pixels[(size_t)wy * world->w + wx];
            const uint32_t a = w3 >> 24;
            if (!a) return c;
            const uint32_t t = colour((u16)((((w3 >> 19) & 0x1F)) | (((w3 >> 11) & 0x1F) << 5) | (((w3 >> 3) & 0x1F) << 10)), 0, y);
            if (a == 255) return t;
            auto mix = [&](int sh) {
                const uint32_t v = ((t >> sh) & 0xFF) * a + ((c >> sh) & 0xFF) * (255 - a);
                return ((v + (v >> 8) + 128) >> 8) << sh;
            };
            return 0xFF000000 | mix(16) | mix(8) | mix(0);
        };

        // The HP boxes: groups of their sprites' pixels that touch the left or the right edge
        // of the screen (but not both, and not most of the screen, which would be an effect).
        const u8* objPrioAt = C.objPrio;
        auto hpPixel = [&](int i) { return objPrioAt[i] == 0 && LayerClass(top.flags[i]) == LAYER_OBJ; };
        Label.assign(256 * 192, 0);
        int moved[3] = {};
        for (int side = 1; side <= 2; side++)
        {
            Stack.clear();
            const int edgeX = side == 1 ? 0 : 255;
            for (int y = 0; y < 192; y++)
                if (hpPixel(y * 256 + edgeX) && !Label[y * 256 + edgeX])
                {
                    Label[y * 256 + edgeX] = side;
                    Stack.push_back(y * 256 + edgeX);
                }
            while (!Stack.empty())
            {
                const int p = Stack.back();
                Stack.pop_back();
                moved[side]++;
                const int x = p & 255, y = p >> 8;
                // Neighbours across corners too: the slanted edges of the boxes are lines of
                // single pixels.
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++)
                    {
                        if (x + dx < 0 || x + dx > 255 || y + dy < 0 || y + dy > 191) continue;
                        const int q = p + dy * 256 + dx;
                        if (!Label[q] && hpPixel(q))
                        {
                            Label[q] = side;
                            Stack.push_back(q);
                        }
                    }
            }
        }
        bool shift[3] = { false, true, true };
        for (int side = 1; side <= 2; side++)
            if (moved[side] > 256 * 192 / 3) shift[side] = false;
        for (int y = 0; y < 192; y++)
            if (Label[y * 256] && Label[y * 256] == Label[y * 256 + 255]) shift[Label[y * 256]] = false;

        // The wild Pokémon stands at the right of the screen, and the player's at the left;
        // on a wide view the player's is at the left of the view, by its HP box, so the wild
        // one is moved out to the right as far, with the top of the picture it is in. Between
        // the two Pokémon the background (bands of sky and ground) is stretched to fill the
        // gap. As a battle opens it glides there once its platform has slid into place (not
        // before: the grass sweeping past would be torn).
        // Counted in emulated frames, not in calls: how often this runs depends on which
        // frames are drawn (the display's rate, skipped frames, screenshots).
        const unsigned now = GrabFrame.load(std::memory_order_relaxed);
        const int steps = !Counted ? 1 : now < LastFrame ? 0 : (int)std::min<unsigned>(now - LastFrame, 60);
        Counted = true;
        LastFrame = now;
        Calls += steps;
        // Not while something large in 3D is in front across its rows (the grass of the
        // opening, fading out): the Pokémon is part of it, and could not move with the
        // background.
        bool busy = false;
        if (Glide < 1)
        {
            Comp.assign(256 * 192, 0);
            auto isFg = [&](int i) { return LayerClass(top.flags[i]) == LAYER_3D; }; // the grass is 3D, as the Pokémon
            for (int start = 0; start < 256 * EnemyBottom && !busy; start++)
            {
                if (Comp[start] || !isFg(start)) continue;
                Stack.clear();
                Comp[start] = 1;
                Stack.push_back(start);
                int x0 = 256, x1 = -1;
                while (!Stack.empty())
                {
                    const int p = Stack.back();
                    Stack.pop_back();
                    const int x = p & 255, y = p >> 8;
                    x0 = std::min(x0, x); x1 = std::max(x1, x);
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++)
                        {
                            if (x + dx < 0 || x + dx > 255 || y + dy < 0 || y + dy > 191) continue;
                            const int q = p + dy * 256 + dx;
                            if (!Comp[q] && isFg(q))
                            {
                                Comp[q] = 1;
                                Stack.push_back(q);
                            }
                        }
                }
                busy = x1 - x0 >= 160;
            }
        }
        if (platRight > platLeft)
        {
            if ((platLeft + platRight) / 2 < 192) Glide = 0;
            else if (!busy) Glide = std::min(1.0f, Glide + steps / 20.0f);
        }
        else if ((Glide > 0 || Calls > 300) && !busy)                   // after the opening, or joined late
            Glide = std::min(1.0f, Glide + steps / 20.0f);
        const int enemyShift = (int)std::lround(extend * Glide);

        const int w = 256 + 2 * extend;
        // The picture as the screen shows it, continued beyond its edges; and where something
        // stands in front of the backgrounds (a Pokémon, a trainer, a move's effect), with the
        // backgrounds alone there.
        Picture.resize((size_t)w * 192);
        Fg.assign((size_t)w * 192, 0);
        Plain.resize((size_t)w * 192);
        auto plainPixel = [&](int x, int y) {
            // The background layers without the sprites.
            const size_t i = outIndex(x, y);
            const uint32_t keep = Back[i];
            Back[i] = 0;
            int prio;
            bool obj;
            const uint32_t c = layerPixel(x, y, prio, obj);
            Back[i] = keep;
            return c;
        };
        // The backgrounds reaching the screen's sides that are not continued beyond them (the
        // message box): never something in front, which a move's effect touching them would
        // otherwise carry along.
        uint8_t boxLayers = 0;
        for (int y = 0; y < 192; y++)
            for (int side = 0; side < 2; side++)
            {
                const int i = y * 256 + (side ? 255 : 0);
                const uint8_t c = LayerClass(top.flags[i]);
                if (!(Label[i] && shift[Label[i]]) && c < LAYER_OBJ && !(c & layerMask)) boxLayers |= c;
            }
        Ui.assign((size_t)w * 192, 0);
        for (int y = 0; y < 192; y++)
        {
            uint32_t* row = &Picture[(size_t)y * w];
            uint8_t* fg = &Fg[(size_t)y * w];
            uint32_t* plain = &Plain[(size_t)y * w];
            // Where another background reaches the edge of the screen in this row (the
            // message box along the bottom), it is continued instead, in its edge colour:
            // the map has nothing to show under it.
            uint32_t edge[2];
            bool flat[2];
            for (int side = 0; side < 2; side++)
            {
                const int i = y * 256 + (side ? 255 : 0);
                const uint8_t c = LayerClass(top.flags[i]);
                flat[side] = !(Label[i] && shift[Label[i]]) && !(c & layerMask) && c != LAYER_3D && c != LAYER_OBJ;
                edge[side] = 0xFF000000 | top.pixels[i];
            }
            for (int x = 0; x < w; x++)
            {
                const int sx = x - extend;
                bool computed = false;
                if (sx >= 0 && sx < 256)
                {
                    const int i = y * 256 + sx;
                    if (Label[i] && shift[Label[i]])
                    {
                        row[x] = bgPixel(sx, y);
                        computed = true;
                    }
                    else
                    {
                        row[x] = 0xFF000000 | top.pixels[i];
                        const uint8_t c = LayerClass(top.flags[i]);
                        Ui[(size_t)y * w + x] = (c & windowLayers) != 0;
                        fg[x] = c == LAYER_3D || c == LAYER_OBJ || (c != LAYER_BACKDROP && !(c & layerMask) && !(c & boxLayers));
                    }
                }
                else if (flat[sx >= 256])
                    row[x] = edge[sx >= 256];
                else
                {
                    row[x] = bgPixel(sx, y);
                    computed = true;
                }
                if (computed && enemyShift > 0)
                {
                    if (!use3D && Back[(size_t)y * w + x] == 0)
                    {
                        plain[x] = row[x];
                        fg[x] = 0;
                    }
                    else
                    {
                        plain[x] = plainPixel(sx, y);
                        fg[x] = plain[x] != row[x];
                    }
                }
                else if (fg[x] && enemyShift > 0)
                    plain[x] = plainPixel(sx, y);
            }
        }

        // The wild Pokémon's side, moved out to the right (see above): the backgrounds of the
        // rows it is in, and each thing in front of them that is on its side, whole (a move's
        // effect reaching past those rows is not cut in two).
        Move.assign((size_t)w * 192, 0);
        Bridge.assign((size_t)w * 192, 0);
        int streamL = w, streamR = -1;
        if (enemyShift > 0)
        {
            // (The pieces that are neither Pokémon's, each with its middle: see below.)
            std::vector<int> parts;
            std::vector<std::pair<int, int>> partEnds;
            Comp.assign((size_t)w * 192, 0);
            for (int sy = 0; sy < 192; sy++)
            {
                const int rowOff = sy * w;
                for (int sx = 0; sx < w; sx++)
                {
                    const int start = rowOff + sx;
                    if (!Fg[start] || Comp[start] || Ui[start]) continue;
                    Stack.clear();
                    Members.clear();
                    Comp[start] = 1;
                    Stack.push_back((sy << 16) | sx);
                    int x0 = w, x1 = -1, y0 = 192, y1 = -1;
                    bool atEnemy = false, atPlayer = false;
                    const int exTarget = extend + EnemyX, pxTarget = extend + PlayerX;
                    while (!Stack.empty())
                    {
                        const int packed = Stack.back();
                        Stack.pop_back();
                        const int x = packed & 0xFFFF, y = packed >> 16;
                        const int p = y * w + x;
                        Members.push_back(p);
                        if (!atEnemy && std::abs(x - exTarget) <= 10 && std::abs(y - EnemyY) <= 10) atEnemy = true;
                        if (!atPlayer && std::abs(x - pxTarget) <= 10 && std::abs(y - PlayerY) <= 10) atPlayer = true;
                        if (x < x0) x0 = x;
                        if (x > x1) x1 = x;
                        if (y < y0) y0 = y;
                        if (y > y1) y1 = y;
                        const int ny0 = y > 0 ? y - 1 : 0, ny1 = y < 191 ? y + 1 : 191;
                        const int nx0 = x > 0 ? x - 1 : 0, nx1 = x + 1 < w ? x + 1 : w - 1;
                        for (int ny = ny0; ny <= ny1; ny++)
                        {
                            const int nbase = ny * w;
                            for (int nx = nx0; nx <= nx1; nx++)
                            {
                                const int q = nbase + nx;
                                if (Fg[q] && !Comp[q] && !Ui[q])
                                {
                                    Comp[q] = 1;
                                    Stack.push_back((ny << 16) | nx);
                                }
                            }
                        }
                    }
                    // The wild Pokémon moves out as one piece, and so does a small effect on it.
                    // A move running from one Pokémon to the other is kept and drawn below, long
                    // enough to still reach: shifting only its far half left a hole, and filling
                    // that hole smeared two colours across the stream.
                    if (x0 == 0 && x1 == w - 1) continue;
                    const int x0s = x0 - extend, x1s = x1 - extend;
                    const int cx = (x0 + x1) / 2 - extend, cy = (y0 + y1) / 2;
                    const int bw = x1 - x0, bh = y1 - y0;
                    auto nearEnemy = [&](int x, int y, int r) {
                        const int dx = x - EnemyX, dy = y - EnemyY;
                        return dx * dx + dy * dy <= r * r;
                    };
                    const bool spans = x0s < EnemyGapLeft && x1s > EnemyGapRight;
                    // The whole stream, including where it covers the wild Pokémon. Moving that
                    // end across on its own cut Flamethrower in a straight line through the middle.
                    if (atEnemy && spans)
                        for (int p : Members) Bridge[p] = 1;
                    else if (atEnemy || (!atPlayer && bw <= 72 && bh <= 72 && nearEnemy(cx, cy, 36)))
                        for (int p : Members) Move[p] = 1;
                    else if (!atPlayer)
                    {
                        for (int p : Members) Bridge[p] = 1;
                        parts.insert(parts.end(), Members.begin(), Members.end());
                        partEnds.push_back({ (int)parts.size(), cx });
                    }
                }
            }
            // One span for the whole stream. Lengthening each row by its own width put a
            // horizontal cut through Flamethrower: the rows above the middle of the screen
            // and the rows below it no longer lined up.
            for (int y = 0; y < 192; y++)
            {
                const uint8_t* bridge = &Bridge[(size_t)y * w];
                for (int x = 0; x < w; x++)
                    if (bridge[x]) { streamL = std::min(streamL, x); streamR = std::max(streamR, x); }
            }
            if (streamR < 0 || streamR - streamL < 64 || streamR - extend < EnemyGapRight)
            {
                // Not a stream between the two Pokémon. A short effect on the wild Pokémon's
                // side (its shadow, a hit spark) moves with it.
                streamR = -1;
                // Each such piece whole, by where its middle is: with the wild Pokémon when it
                // is nearer its place than the middle of the screen, else left where it is.
                // Moved pixel by pixel from the gap's right edge on, the Pokémon just caught,
                // shown in the middle of the screen while the game asks for a nickname, was cut
                // in two there, its right half moved out.
                int first = 0;
                for (const auto& end : partEnds)
                {
                    const bool moves = end.second >= (128 + EnemyX) / 2;
                    for (int k = first; k < end.first; k++)
                    {
                        Bridge[parts[k]] = 0;
                        if (moves) Move[parts[k]] = 1;
                    }
                    first = end.first;
                }
                for (int y = 0; y < 192; y++)
                {
                    uint8_t* bridge = &Bridge[(size_t)y * w];
                    uint8_t* move = &Move[(size_t)y * w];
                    for (int x = 0; x < w; x++)
                        if (bridge[x])
                        {
                            bridge[x] = 0;
                            if (x - extend >= EnemyGapRight) move[x] = 1;
                        }
                }
            }
        }

        Pixels.resize((size_t)w * 192);
        // Precompute EnemyGap stretch source index once per frame (eliminates ~20,800 __aeabi_idiv calls/frame!).
        int stretchFrom[512];
        if (enemyShift > 0)
        {
            const int gapW = EnemyGapRight - EnemyGapLeft;
            const int gapDen = gapW + enemyShift;
            for (int sx = EnemyGapLeft; sx < 256 + extend; sx++)
            {
                const int from = (sx >= EnemyGapRight + enemyShift)
                    ? (sx - enemyShift)
                    : (EnemyGapLeft + (sx - EnemyGapLeft) * gapW / gapDen);
                stretchFrom[sx + extend] = from + extend;
            }
        }
        for (int y = 0; y < 192; y++)
        {
            uint32_t* row = &Pixels[(size_t)y * w];
            const uint32_t* pic = &Picture[(size_t)y * w];
            const uint8_t* fg = &Fg[(size_t)y * w];
            const uint8_t* move = &Move[(size_t)y * w];
            const uint8_t* bridge = &Bridge[(size_t)y * w];
            const uint8_t* ui = &Ui[(size_t)y * w];
            const uint32_t* plain = &Plain[(size_t)y * w];
            if (enemyShift > 0)
            {
                // The backgrounds, those of the wild Pokémon's rows moved, with the gap between
                // the two Pokémon stretched to fill.
                for (int x = 0; x < w; x++)
                    row[x] = (y < EnemyBottom ? fg[x] : move[x]) ? plain[x] : pic[x];
                if (y < EnemyBottom)
                {
                    Row.assign(row, row + w);
                    for (int dx = EnemyGapLeft + extend; dx < w; dx++)
                        row[dx] = Row[stretchFrom[dx]];
                    for (int x = 0; x < w; x++)
                        if (fg[x] && !move[x] && !bridge[x]) row[x] = pic[x];
                }
                for (int x = 0; x + enemyShift < w; x++)
                    if (move[x]) row[x + enemyShift] = pic[x];
                // The same mapping on every row, so the stream stays the shape the game drew
                // and still reaches the Pokémon that moved out.
                if (streamR >= streamL)
                {
                    bool rowHas = false;
                    for (int x = 0; x < w && !rowHas; x++) rowHas = bridge[x] != 0;
                    if (rowHas)
                    {
                        if (y >= EnemyBottom)
                            for (int x = 0; x < w; x++)
                                if (bridge[x]) row[x] = plain[x];
                        const int oldW = streamR - streamL;
                        const int newW = oldW + enemyShift;
                        if ((int)ScalePx.size() < newW + 1) { ScalePx.resize(newW + 1); ScaleOn.resize(newW + 1); }
                        for (int d = 0; d <= newW; d++) ScaleOn[d] = 0;
                        for (int x = streamL; x <= streamR; x++)
                        {
                            if (!bridge[x]) continue;
                            int d0 = (x - streamL) * newW / oldW;
                            int d1 = (x + 1 - streamL) * newW / oldW;
                            if (d1 <= d0) d1 = d0 + 1;
                            for (int d = d0; d < d1 && d <= newW; d++)
                            {
                                ScalePx[d] = pic[x];
                                ScaleOn[d] = 1;
                            }
                        }
                        for (int d = 0; d <= newW && streamL + d < w; d++)
                        {
                            if (!ScaleOn[d]) continue;
                            const int dst = streamL + d;
                            if (ui[dst]) continue;
                            if (fg[dst] && !move[dst] && !bridge[dst]) continue;
                            row[dst] = ScalePx[d];
                        }
                    }
                }
                for (int x = 0; x < w; x++)
                    if (ui[x]) row[x] = pic[x];
            }
            else
                std::copy(pic, pic + w, row);
            for (const Ghost& g : Ghosts)
                if (g.moving && y >= g.y && y < g.y + g.h)
                {
                    const int gx = (int)std::lround(g.x);
                    for (int i = 0; i < g.w; i++)
                    {
                        const int sx = gx + i;
                        const size_t gi = (size_t)(y - g.y) * g.w + i;
                        const uint32_t c = g.px[gi];
                        if (!c || sx < -extend || sx >= 256 + extend) continue;
                        // Behind the message box, as the game draws the trainer: on the
                        // screen, and beside it in the box's rows (see EdgePrio).
                        if (sx < 0 || sx >= 256 ? g.prio[gi] > EdgePrio[y * 2 + (sx >= 256)]
                                                : (LayerClass(top.flags[y * 256 + sx]) & (boxLayers | windowLayers)) != 0) continue;
                        row[sx + extend] = c;
                    }
                }
            for (int sx = 0; sx < 256; sx++)
            {
                const int l = Label[y * 256 + sx];
                if (l && shift[l]) row[l == 1 ? sx : sx + 2 * extend] = 0xFF000000 | top.pixels[y * 256 + sx];
            }
        }
        out = WideImage();
        out.pixels = Pixels.data();
        out.w = w;
        out.h = 192;
        out.placed = true;
        out.baseX = -extend;
    }

    // Between battles: the next one opens with the wild Pokémon in its place on the screen.
    void Reset()
    {
#ifdef __vita__
        JoinOnly();
#endif
        Glide = 0;
        Calls = 0;
        Counted = false;
        Ghosts[0] = Ghosts[1] = Ghost();
        LastRenderHash = 0;
        LastOutW = 0;
#ifdef __vita__
        VitaRowsAvailable = false;
        PrevRenderValid = false;
        PrevRenderWidth = 0;
        PrevHadEdgeSprite = false;
        CachedBgWidth = 0;
        CachedEdgeHp = false;
        memset(CachedHpShift, 0, sizeof(CachedHpShift));
        memset(CachedHpRows, 0, sizeof(CachedHpRows));
        CachedHpY0[0] = CachedHpY0[1] = 192;
        CachedHpY1[0] = CachedHpY1[1] = -1;
#endif
        Cap.bgVramSeq = 0;
        Cap.bgVramMask = 0;
        Cap.bgVramUnit = -1;
        Cap.objVramSeq = 0;
        Cap.objVramUnit = -1;
    }

private:
    // Copies one 16 KB page of VRAM: straight from its bank when only one is mapped there,
    // else through the console's own reads (which combine the banks mapped together).
    template<typename F>
    static void CopyPage(uint8_t* dst, const uint8_t* direct, F read32, melonDS::u32 base)
    {
        if (direct)
        {
            memcpy(dst, direct, 0x4000);
            return;
        }
        for (melonDS::u32 a = 0; a < 0x4000; a += 4)
        {
            const melonDS::u32 v = read32(base + a);
            memcpy(dst + a, &v, 4);
        }
    }

    Capture Cap;
    // The rows of the wild Pokémon's side, and the stretch of plain background between the
    // two Pokémon, in screen pixels.
    static constexpr int EnemyBottom = 104, EnemyGapLeft = 100, EnemyGapRight = 126;
    // Where the two Pokémon stand on the screen.
    static constexpr int EnemyX = 192, EnemyY = 56, PlayerX = 60, PlayerY = 105;
    std::vector<uint32_t> Pixels, Picture, Plain;
    std::vector<uint8_t> Fg, Move, Bridge, Comp, Ui;
    std::vector<uint32_t> ScalePx;
    std::vector<uint8_t> ScaleOn;
    std::vector<int> Members;
    std::vector<uint8_t> Label;
    std::vector<uint32_t> Back, Row;
    std::vector<uint8_t> BackPrio;
    std::vector<uint8_t> RowFlat, RowPrio;
    std::vector<uint32_t> RowColour;
    std::vector<uint8_t> EdgePrio;   // per row, left and right: priority of the background at the screen's edge
    float Glide = 0;
    struct Box { int x, y, w, h; };
    std::vector<Box> Boxes;
    // A trainer's sprites last seen across the left or the right edge of the screen.
    struct Ghost
    {
        bool seen = false, moving = false;
        float x = 0, vel = 0, edge = 0;
        int y = 0, w = 0, h = 0;
        std::vector<uint32_t> px;
        std::vector<uint8_t> prio;
    };
    Ghost Ghosts[2];
    int Calls = 0;
    unsigned LastFrame = 0;
    std::atomic<unsigned> GrabFrame { 0 };
    bool Counted = false;
    uint64_t LastRenderHash = 0;
    uint64_t RenderSerial = 0;
    int LastOutW = 0;
#ifdef __vita__
    bool VitaRowsAvailable = false;
    bool PrevRenderValid = false;
    bool PrevHadEdgeSprite = false;
    int PrevRenderWidth = 0;
    std::vector<uint32_t> RowScratch;
    std::vector<uint32_t> PrevTopPixels;
    std::vector<uint8_t> PrevObjPrio;
    uint8_t CachedRowFlat[192] = {};
    uint32_t CachedRowColour[192] = {};
    uint8_t CachedEdgePrio[192][2] = {};
    bool CachedLiveBg = false;
    std::vector<uint32_t> CachedBgPx;
    std::vector<uint8_t> CachedBgPrio;
    uint32_t CachedBgSeq = 0, CachedBgDisp = 0;
    int CachedBgWidth = 0, CachedBgUnit = -1;
    uint8_t CachedBgShown = 0, CachedBgLayers = 0;
    uint8_t CachedBgPal[0x200] = {};
    uint8_t CachedBgStripValid[192] = {};
    uint16_t CachedBgCnt[4] = {}, CachedBgScroll[192][4][2] = {}, CachedBgBlend[192][3] = {};
    std::vector<uint8_t> HpMask, CachedHpMask, CenterHpMask;
    bool CachedEdgeHp = false, CachedHpShift[3] = {};
    uint8_t CachedHpRows[192] = {};
    int16_t CachedHpX0[192][2], CachedHpX1[192][2];
    int16_t CachedHpY0[2] = { 192, 192 }, CachedHpY1[2] = { -1, -1 };
public:
    ~BattleWide()
    {
        ShutdownAsync();
    }
    void KickAsync()
    {
        if (AsyncPending) JoinOnly();
        if (!EnsureAsyncWorker()) return;
        AsyncPending = true;
        sceKernelSignalSema(AsyncWorkSema, 1);
    }
    bool JoinAsync(WideImage& out)
    {
        if (!AsyncPending) return false;
        JoinOnly();
        out = AsyncOut;
        return true;
    }
    void JoinOnly()
    {
        if (!AsyncPending) return;
        sceKernelWaitSema(AsyncDoneSema, 1, nullptr);
        AsyncPending = false;
    }
    const uint8_t* CenterHpMaskPtr() const { return (CachedEdgeHp && CenterHpMask.size() == 256 * 192) ? CenterHpMask.data() : nullptr; }
    const uint8_t* ObjPrioPtr() const { return Cap.objPrio; }
private:
    bool EnsureAsyncWorker()
    {
        if (AsyncStarted) return true;
        AsyncWorkSema = sceKernelCreateSema("bw-work", 0, 0, 1, nullptr);
        AsyncDoneSema = sceKernelCreateSema("bw-done", 0, 0, 1, nullptr);
        if (AsyncWorkSema < 0 || AsyncDoneSema < 0)
        {
            if (AsyncWorkSema >= 0) { sceKernelDeleteSema(AsyncWorkSema); AsyncWorkSema = -1; }
            if (AsyncDoneSema >= 0) { sceKernelDeleteSema(AsyncDoneSema); AsyncDoneSema = -1; }
            return false;
        }
        AsyncQuit.store(false, std::memory_order_relaxed);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        const int rc = pthread_create(&AsyncThread, &attr, AsyncWorkerEntry, this);
        pthread_attr_destroy(&attr);
        if (rc != 0)
        {
            sceKernelDeleteSema(AsyncWorkSema);
            sceKernelDeleteSema(AsyncDoneSema);
            AsyncWorkSema = AsyncDoneSema = -1;
            return false;
        }
        AsyncStarted = true;
        return true;
    }
    void ShutdownAsync()
    {
        if (!AsyncStarted) return;
        JoinOnly();
        AsyncQuit.store(true, std::memory_order_release);
        sceKernelSignalSema(AsyncWorkSema, 1);
        pthread_join(AsyncThread, nullptr);
        sceKernelDeleteSema(AsyncWorkSema);
        sceKernelDeleteSema(AsyncDoneSema);
        AsyncWorkSema = AsyncDoneSema = -1;
        AsyncStarted = false;
    }
    static void* AsyncWorkerEntry(void* arg)
    {
        auto* self = static_cast<BattleWide*>(arg);
        SsrHelperThreadStart(9);
        for (;;)
        {
            sceKernelWaitSema(self->AsyncWorkSema, 1, nullptr);
            if (self->AsyncQuit.load(std::memory_order_acquire)) break;
            self->Render(self->AsyncOut);
            sceKernelSignalSema(self->AsyncDoneSema, 1);
        }
        return nullptr;
    }
    bool AsyncStarted = false;
    bool AsyncPending = false;
    std::atomic<bool> AsyncQuit{false};
    SceUID AsyncWorkSema = -1, AsyncDoneSema = -1;
    pthread_t AsyncThread = {};
    WideImage AsyncOut;
#endif
    std::vector<int> Stack;
};
