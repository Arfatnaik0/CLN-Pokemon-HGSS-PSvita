// Draws a merged-view scene with the SDL renderer: every piece is uploaded at DS
// resolution and the graphics card does the scaling, so the cost no longer depends on
// the size of the window. MergedCompose in merged.h draws the same picture on the CPU
// and is what the headless tests use; the two have to be kept in step.
// Modified 2026 for the PS Vita single-screen port.
#pragma once

#include <chrono>
#include <vector>
#include <SDL.h>
#if defined(__vita__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "merged.h"
#include "GPU3D_WideGpu_VitaGL.h"

class GpuCompositor
{
public:
    explicit GpuCompositor(SDL_Renderer* renderer) : R(renderer)
    {
#ifdef __vita__
        // VITA_GXM_SupportsBlendMode unconditionally returns SDL_FALSE; avoid per-frame custom blend probes.
        Premultiplied = SDL_BLENDMODE_INVALID;
        PremulSupported = false;
        EdgeCustomFailed = true;
#else
        // Filtered pieces with holes in them are drawn with premultiplied alpha, so that
        // the colour of a pixel that is left out does not bleed into its neighbours.
        Premultiplied = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            SDL_BLENDOPERATION_ADD, SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
        PremulSupported = Premultiplied != SDL_BLENDMODE_INVALID;
#endif
    }

    ~GpuCompositor()
    {
        for (Tex& s : Slots) DestroyTex(s);
        DestroyTex(WideTex);
        for (int i = 0; i < 2; i++)
        {
            DestroyTex(EdgeTex[i]);
            DestroyTex(EdgeInTex[i]);
            DestroyTex(FillTex[i]);
            DestroyTex(CoverTex[i]);
            DestroyTex(NarrowTex[i]);
        }
        DestroyTex(WeatherTex);
        DestroyTex(BoxTex);
        DestroyTex(LayeredFgTex);
        FlushGraveyard(true);
    }

    void Draw(const Scene& scene, const ScreenImage screens[2], int outW, int outH, bool smooth, const WideImage* wide)
    {
        drawFrameCounter++;
        FlushGraveyard();

        uint32_t bg = 0;
        if (scene.bgScreen >= 0) bg = screens[scene.bgScreen].pixels[scene.bgY * 256 + scene.bgX] & 0xFFFFFF;
        const bool useWide = scene.wide && !scene.narrow && wide && wide->vitaGLScreen < 0 &&
            (wide->pixels || wide->vitaGL) && wide->w > 0 && wide->h > 0;
        const MergedView v = MergedMakeView(outW, outH);

        SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(R, useWide ? 0 : (bg >> 16) & 0xFF, useWide ? 0 : (bg >> 8) & 0xFF, useWide ? 0 : bg & 0xFF, 255);
        SDL_RenderClear(R);

        if (useWide) DrawWide(scene, screens, outW, outH, v, smooth, *wide);
        else if (scene.edgeFill && !scene.items.empty() && scene.items[0].screen >= 0) DrawEdgeFill(screens[scene.items[0].screen], outW, v);
        else if ((scene.softBars || (scene.wide && scene.narrow)) && !scene.items.empty() && scene.items[0].screen >= 0 && v.originX > 0)
            DrawNarrowBars(screens[scene.items[0].screen], outW, outH, v, scene.wide && scene.narrow);

        FrameUnique.clear();

        int slot = 0;
        bool first = true;
        for (const Element& item : scene.items)
        {
            Element el = item;
            const bool isFirst = first;
            first = false;
            if (useWide && isFirst && wide->placed) continue;
            if (useWide && isFirst) el.drop |= LAYER_3D;
            // (Over the world, its backdrop where the world has something is left out: see
            // MergedWideCovers.)
            const bool overWorld = useWide && isFirst && !wide->placed;
            if (el.wideOnly && !useWide) continue;
            if (!useWide) el.holeCount = 0;
            const float s = v.unit * el.scale;
            SDL_Rect dst;
            dst.x = (int)(v.originX + el.dx * v.unit);
            dst.y = (int)(v.originY + el.dy * v.unit);
            dst.w = (int)(el.sw * s * el.stretchX + 0.5f);
            dst.h = (int)(el.sh * s + 0.5f);
            if (dst.w <= 0 || dst.h <= 0 || el.sw <= 0 || el.sh <= 0) continue;
#ifdef __vita__
            const bool isLayeredVitaGL = wide && wide->vitaGL && wide->vitaGLLayered && !wide->placed &&
                wide->vitaGLScreen >= 0 && el.screen == wide->vitaGLScreen;
            auto finishLayeredVitaGL = [&](const ScreenImage& lsrc, bool lnearest) {
                if (!isLayeredVitaGL) return;
                SDL_RenderFlush(R);
                const float fadeK = wide->fadeMode == 2 ? (16 - wide->fade) / 16.0f : 1.0f;
                const float whiteK = wide->fadeMode == 1 ? wide->fade / 16.0f : 0.0f;
                const bool cropped = (el.sx != 0 || el.sy != 0 || el.sw != 256 || el.sh != 192);
                const int vpW = cropped ? (int)(256.0f * s * el.stretchX + 0.5f) : dst.w;
                const int vpH = cropped ? (int)(192.0f * s + 0.5f) : dst.h;
                const int vpX = cropped ? (dst.x - (int)(el.sx * s * el.stretchX + 0.5f)) : dst.x;
                const int vpY = cropped ? (dst.y - (int)(el.sy * s + 0.5f)) : dst.y;
                if (melonDS::VitaGLWide::RenderScene(vpX, vpY, vpW, vpH, outW, outH, fadeK,
                                                     wide->vitaGLSerial ? wide->vitaGLSerial : wide->serial,
                                                     dst.x, dst.y, dst.w, dst.h, true, whiteK))
                {
                    DrawLayeredFgOverlay(lsrc.pixels, 256, lsrc.flags, wide->vitaGLObjPrio, nullptr,
                                         wide->vitaGLBg0Prio, wide->vitaGLFgBgMask, dst,
                                         el.sx, el.sy, el.sw, el.sh, lnearest);
                }
            };
            if (wide && wide->vitaGL && !wide->vitaGLLayered && wide->vitaGLScreen >= 0 && el.screen == wide->vitaGLScreen)
            {
                SDL_RenderFlush(R);
                const float fadeK = wide->fadeMode == 2 ? (16 - wide->fade) / 16.0f : 1.0f;
                const bool cropped = (el.sx != 0 || el.sy != 0 || el.sw != 256 || el.sh != 192);
                const int vpW = cropped ? (int)(256.0f * s * el.stretchX + 0.5f) : dst.w;
                const int vpH = cropped ? (int)(192.0f * s + 0.5f) : dst.h;
                const int vpX = cropped ? (dst.x - (int)(el.sx * s * el.stretchX + 0.5f)) : dst.x;
                const int vpY = cropped ? (dst.y - (int)(el.sy * s + 0.5f)) : dst.y;
                if (melonDS::VitaGLWide::RenderScene(vpX, vpY, vpW, vpH, outW, outH, fadeK, wide->serial,
                                                     dst.x, dst.y, dst.w, dst.h))
                {
                    if (wide->fadeMode == 1 && wide->fade)
                    {
                        SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_BLEND);
                        SDL_SetRenderDrawColor(R, 255, 255, 255, (16 * wide->fade - 1));
                        SDL_RenderFillRect(R, &dst);
                    }
                    el.drop |= LAYER_3D;
                }
            }
#endif
            // The outline first, for a plain rectangle as for a piece (the chosen battle button's
            // outline is drawn around its backing rectangle: here it was left out, so the Switch
            // showed no outline on the chosen button).
            if (el.border)
            {
                int t = (int)(v.unit * (el.borderWidth ? el.borderWidth : 6) / 8.0f + 0.5f);
                if (t < 1) t = 1;
                SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
                SDL_SetRenderDrawColor(R, (el.borderColor >> 16) & 0xFF, (el.borderColor >> 8) & 0xFF, el.borderColor & 0xFF, 255);
                if (el.borderRadius <= 0)
                {
                    const SDL_Rect frame[4] = {
                        { dst.x - t, dst.y - t, dst.w + 2 * t, t }, { dst.x - t, dst.y + dst.h, dst.w + 2 * t, t },
                        { dst.x - t, dst.y, t, dst.h }, { dst.x + dst.w, dst.y, t, dst.h },
                    };
                    SDL_RenderFillRects(R, frame, 4);
                }
                else
                {
                    // A rounded outline, merging vertically-adjacent identical spans into tall rects
                    // (cuts 150-250 1px GL quads per battle button down to ~12 pixel-identical rects!).
                    Spans.clear();
                    const float r = el.borderRadius * v.unit;
                    auto pushSpan = [&](int xa, int xb, int y) {
                        const int sw = xb - xa;
                        if (sw <= 0) return;
                        // Check last 2 rects (left & right outline edges alternate per row)
                        for (int k = 1; k <= 2 && (int)Spans.size() >= k; k++)
                        {
                            SDL_Rect& prev = Spans[Spans.size() - k];
                            if (prev.x == xa && prev.w == sw && prev.y + prev.h == y)
                            {
                                prev.h++;
                                return;
                            }
                        }
                        Spans.push_back({ xa, y, sw, 1 });
                    };
                    for (int y = dst.y - t; y < dst.y + dst.h + t; y++)
                        OutlineRow(dst.x, dst.y, dst.w, dst.h, t, r, y, [&](int xa, int xb) { pushSpan(xa, xb, y); });
                    SDL_RenderFillRects(R, Spans.data(), (int)Spans.size());
                }
            }

            if (el.screen < 0)
            {
                SDL_SetRenderDrawBlendMode(R, el.alpha == 255 ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(R, (el.keys[0] >> 16) & 0xFF, (el.keys[0] >> 8) & 0xFF, el.keys[0] & 0xFF, el.alpha);
                if (el.borderRadius <= 0)
                    SDL_RenderFillRect(R, &dst);
                else
                {
                    // With its corners rounded like its outline (merging identical middle rows into 1 rect).
                    Spans.clear();
                    const float r = el.borderRadius * v.unit;
                    for (int y = dst.y; y < dst.y + dst.h; y++)
                    {
                        int xa = dst.x, xb = dst.x + dst.w;
                        RoundedRowExtent(dst.x, dst.y, dst.w, dst.h, r, y, xa, xb);
                        const int sw = xb - xa;
                        if (sw > 0)
                        {
                            if (!Spans.empty() && Spans.back().x == xa && Spans.back().w == sw && Spans.back().y + Spans.back().h == y)
                                Spans.back().h++;
                            else
                                Spans.push_back({ xa, y, sw, 1 });
                        }
                    }
                    SDL_RenderFillRects(R, Spans.data(), (int)Spans.size());
                }
                continue;
            }
            const ScreenImage& src = screens[el.screen];

            const bool nearest = el.crisp || !smooth;
            const bool keyed = el.keys[0] != 0xFFFFFFFF;
            const bool spriteKey = el.dropSpriteCorner > 0 && src.flags;
            const bool plain = !(el.drop && src.flags) && !keyed && !spriteKey && el.alpha == 255 && el.cutX >= 256 && !el.holeCount;
            if (!overWorld && el.holeCount == 0)
            {
                SDL_Texture* reused = nullptr;
                bool reusedPremul = false;
                for (size_t ui = 0; ui < FrameUnique.size(); ui += 1)
                {
                    const auto& u = FrameUnique[ui];
                    if (u.screen == el.screen && u.sx == el.sx && u.sy == el.sy && u.sw == el.sw && u.sh == el.sh &&
                        u.cutX == el.cutX && u.cutY == el.cutY && u.drop == el.drop && u.alpha == el.alpha &&
                        u.crisp == nearest && u.spriteKey == spriteKey && u.keyTol == el.keyTolerance &&
                        u.keyRing == el.keyRing && u.dropSC == el.dropSpriteCorner &&
                        u.keys[0] == el.keys[0] && u.keys[1] == el.keys[1] && u.keys[2] == el.keys[2] && u.keys[3] == el.keys[3])
                    {
                        reused = u.tex;
                        reusedPremul = u.premul;
                        break;
                    }
                }
                if (reused)
                {
                    SDL_SetTextureScaleMode(reused, nearest ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
                    SDL_SetTextureBlendMode(reused, plain ? SDL_BLENDMODE_NONE : reusedPremul ? Premultiplied : SDL_BLENDMODE_BLEND);
                    DrawPiece(reused, dst, el);
#ifdef __vita__
                    finishLayeredVitaGL(src, nearest);
#endif
                    continue;
                }
            }
            const int slotIndex = slot++;
            if ((int)Slots.size() <= slotIndex) Slots.resize(slotIndex + 1);
            // Uploading every piece every frame cost the Switch 13 ms a frame in a Gen 4
            // battle waiting for a command (the strip's thirty-odd pieces, none of them
            // changing): a piece the same as last frame keeps its texture. (Not the piece under
            // the widescreen world, whose holes follow the world's picture.)
            Tex& cached = Slots[slotIndex];
            const auto tp = std::chrono::steady_clock::now();
            const uint64_t sig = overWorld ? 0 : Signature(el, src, plain, nearest);
            SignatureMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp).count();
            SDL_Texture* tex = (!overWorld && cached.hasSig && cached.w == el.sw && cached.h == el.sh && cached.sig == sig)
                ? cached.slots[cached.cur]
                : nullptr;
            if (tex)
            {
                SDL_SetTextureScaleMode(tex, nearest ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
                const bool pm = !nearest && slotIndex < (int)CachedPremul.size() && CachedPremul[slotIndex];
                SDL_SetTextureBlendMode(tex, plain ? SDL_BLENDMODE_NONE : pm ? Premultiplied : SDL_BLENDMODE_BLEND);
                if (el.holeCount == 0)
                {
                    FrameUnique.push_back({ sig, el.screen, el.sx, el.sy, el.sw, el.sh, el.cutX, el.cutY, el.drop, el.alpha, nearest, false, spriteKey, pm, { el.keys[0], el.keys[1], el.keys[2], el.keys[3] }, el.keyTolerance, el.keyRing, el.dropSpriteCorner, tex, plain });
                }
                DrawPiece(tex, dst, el);
#ifdef __vita__
                finishLayeredVitaGL(src, nearest);
#endif
                continue;
            }
            const bool simpleWorldMask = !plain && overWorld && src.flags && el.drop == LAYER_3D && el.alpha == 255 &&
                !keyed && !spriteKey && !el.holeCount && el.sw <= 256 &&
                (el.cutX >= el.sx + el.sw || el.cutY >= el.sy + el.sh);
            int simpleWideX[256];
            const int* simpleWideXPtr = simpleWideX;
            int simpleVisY0 = 0, simpleVisY1 = el.sh - 1;
            int simpleBandY0 = 0, simpleBandY1 = el.sh - 1;
            bool simpleSubBand = false;
            uint64_t vitaWorldSig = 0;
            bool vitaWorldCacheable = false;
            if (simpleWorldMask)
            {
                const auto tu0 = std::chrono::steady_clock::now();
                bool allWideXValid = false;
                if (wide->vitaGL && el.sw > 0)
                {
                    const int wx0 = (int)std::floor(MergedWideX(v.originX + (el.sx + 0.5f) * v.unit, wide->w, outW, outH));
                    const int wx1 = (int)std::floor(MergedWideX(v.originX + (el.sx + el.sw - 0.5f) * v.unit, wide->w, outW, outH));
                    if (wx0 >= 0 && wx0 < wide->w && wx1 >= 0 && wx1 < wide->w)
                        allWideXValid = true;
                }
                if (allWideXValid)
                {
                    simpleWideXPtr = nullptr;
                }
                else
                {
                    for (int x = 0; x < el.sw; x++)
                    {
                        const int wx = (int)std::floor(MergedWideX(v.originX + (el.sx + x + 0.5f) * v.unit, wide->w, outW, outH));
                        simpleWideX[x] = (wx >= 0 && wx < wide->w) ? wx : -1;
                    }
                }
                if (!MaskWorldHasVisible(simpleWideXPtr, el, src, *wide, v, outW, outH, &simpleVisY0, &simpleVisY1))
                {
                    UnderWorldMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tu0).count();
                    continue;
                }
                if (wide->vitaGL)
                {
                    if (!el.flipX && !el.flipY)
                    {
                        simpleBandY0 = nearest ? simpleVisY0 : std::max(0, simpleVisY0 - 1);
                        simpleBandY1 = nearest ? simpleVisY1 : std::min(el.sh - 1, simpleVisY1 + 1);
                        simpleSubBand = (simpleBandY0 > 0 || simpleBandY1 + 1 < el.sh);
                    }
                    // Under VitaGL hardware wide 3D, the 2D overlay mask depends ONLY on src.flags,
                    // src.pixels, and viewport geometry (never on wide->pixels). Cache the uploaded
                    // texture across frames when the visible 2D rows are identical (e.g. static text boxes).
                    vitaWorldCacheable = true;
                    uint64_t h = 0xcbf29ce484222325ull;
                    auto mix = [&](uint64_t x) { h ^= x; h *= 0x100000001b3ull; };
                    mix(((uint64_t)(uint32_t)simpleVisY0 << 32) | (uint32_t)simpleVisY1);
                    mix(((uint64_t)(uint32_t)wide->w << 32) | (uint32_t)wide->h);
                    mix(((uint64_t)(uint32_t)outW << 32) | (uint32_t)outH);
                    mix((uint64_t)(nearest ? 1u : 0u));
                    for (int y = simpleVisY0; y <= simpleVisY1; y++)
                    {
                        const int sy = el.sy + y;
                        h = HashWords32(src.pixels + sy * 256 + el.sx, el.sw, h);
                        const uint8_t* fl = src.flags + sy * 256 + el.sx;
                        int x = 0;
                        for (; x + 4 <= el.sw; x += 4)
                        {
                            uint32_t fw;
                            memcpy(&fw, fl + x, 4);
                            h ^= fw;
                            h *= 0x100000001b3ull;
                        }
                        for (; x < el.sw; x++) { h ^= fl[x]; h *= 0x100000001b3ull; }
                    }
                    vitaWorldSig = h;
                    if (cached.hasSig && cached.w == el.sw && cached.h == el.sh && cached.sig == vitaWorldSig && cached.slots[cached.cur])
                    {
                        tex = cached.slots[cached.cur];
                        SDL_SetTextureScaleMode(tex, nearest ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
                        const bool pm = !nearest && slotIndex < (int)CachedPremul.size() && CachedPremul[slotIndex];
                        SDL_SetTextureBlendMode(tex, pm ? Premultiplied : SDL_BLENDMODE_BLEND);
                        UnderWorldMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tu0).count();
                        if (simpleSubBand)
                        {
                            SDL_Rect srect = { 0, simpleBandY0, el.sw, simpleBandY1 - simpleBandY0 + 1 };
                            const int dy0 = (int)std::lround(simpleBandY0 * s);
                            const int dy1 = (int)std::lround((simpleBandY1 + 1) * s);
                            SDL_Rect drect = { dst.x, dst.y + dy0, dst.w, std::max(1, dy1 - dy0) };
                            SDL_RenderCopy(R, tex, &srect, &drect);
                        }
                        else
                        {
                            DrawPiece(tex, dst, el);
                        }
                        continue;
                    }
                }
            }
            tex = Make(cached, el.sw, el.sh, true);
            if (!tex) continue;
            SDL_SetTextureScaleMode(tex, nearest ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
            cached.hasSig = !overWorld || vitaWorldCacheable;
            cached.sig = vitaWorldCacheable ? vitaWorldSig : sig;
            const auto tu = std::chrono::steady_clock::now();
            bool thisPremul = false;
            if (plain)
            {
                SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
                WriteTex2D(tex, src.pixels + el.sy * 256 + el.sx, el.sw, el.sh, 256);
            }
            else
            {
                // Pixels that are left out get alpha 0.
                bool premul = false;
                if (!nearest && PremulSupported)
                {
                    premul = SDL_SetTextureBlendMode(tex, Premultiplied) == 0;
                    if (!premul) PremulSupported = false;
                }
                thisPremul = premul;
                if (!premul) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
                if ((int)CachedPremul.size() <= slotIndex) CachedPremul.resize(slotIndex + 1);
                CachedPremul[slotIndex] = premul;
                const uint32_t al = el.alpha;
                bool anyVisible = false;
                if (simpleWorldMask)
                {
                    const int y0 = simpleSubBand ? simpleBandY0 : 0;
                    const int y1 = simpleSubBand ? simpleBandY1 : (el.sh - 1);
                    const int bandH = y1 - y0 + 1;
                    SDL_Rect upd = { 0, y0, el.sw, bandH };
                    void* locked = nullptr;
                    int pitchBytes = 0;
                    if (SDL_LockTexture(tex, simpleSubBand ? &upd : nullptr, &locked, &pitchBytes) == 0 && (pitchBytes & 3) == 0)
                    {
                        MaskWorldPieceDirect((uint32_t*)locked, pitchBytes >> 2, simpleWideXPtr, el, src, *wide, v, outW, outH, premul, y0, y1);
                        SDL_UnlockTexture(tex);
                    }
                    else
                    {
                        Buf.resize((size_t)el.sw * bandH);
                        MaskWorldPieceDirect(Buf.data(), el.sw, simpleWideXPtr, el, src, *wide, v, outW, outH, premul, y0, y1);
                        if (simpleSubBand)
                            SDL_UpdateTexture(tex, &upd, Buf.data(), el.sw * 4);
                        else
                            WriteTex2D(tex, Buf.data(), el.sw, el.sh, el.sw);
                    }
                }
                else
                {
                    Buf.resize((size_t)el.sw * el.sh);
                    for (int y = 0; y < el.sh; y++)
                    {
                        const int sy = el.sy + y;
                        const uint32_t* row = src.pixels + sy * 256 + el.sx;
                        const uint8_t* frow = src.flags ? src.flags + sy * 256 + el.sx : nullptr;
                        uint32_t* out = &Buf[(size_t)y * el.sw];
                        for (int x = 0; x < el.sw; x++)
                        {
                            uint32_t c = row[x] & 0xFFFFFF;
                            bool skip = el.Skips(el.sx + x, sy) ||
                                (el.drop && frow && (LayerClass(frow[x]) & el.drop)) ||
                                (overWorld && frow && LayerClass(frow[x]) == LAYER_BACKDROP &&
                                    MergedWideCovers(*wide, v, outW, outH, el.sx + x, sy)) ||
                                (spriteKey && LayerClass(frow[x]) == LAYER_OBJ && std::min(x, el.sw - 1 - x) < el.dropSpriteCorner &&
                                    std::min(y, el.sh - 1 - y) < el.dropSpriteCorner) ||
                                (keyed && MergedKeyed(el, c) &&
                                    (!el.keyRing || std::min({ x, el.sw - 1 - x, y, el.sh - 1 - y }) < el.keyRing));
                            if (skip)
                                out[x] = premul ? 0 : c;
                            else
                            {
                                anyVisible = true;
                                if (premul && al != 255)
                                    out[x] = (al << 24) | ((((c >> 16) & 0xFF) * al / 255) << 16) |
                                        ((((c >> 8) & 0xFF) * al / 255) << 8) | ((c & 0xFF) * al / 255);
                                else
                                    out[x] = (al << 24) | c;
                            }
                        }
                    }
                    if (overWorld && !anyVisible)
                    {
                        UnderWorldMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tu).count();
                        continue;
                    }
                    WriteTex2D(tex, Buf.data(), el.sw, el.sh, el.sw);
                }
            }
            (overWorld ? UnderWorldMs : UploadMs) += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tu).count();
            Uploads++;
            if (!overWorld && el.holeCount == 0)
            {
                FrameUnique.push_back({ sig, el.screen, el.sx, el.sy, el.sw, el.sh, el.cutX, el.cutY, el.drop, el.alpha, nearest, false, spriteKey, thisPremul, { el.keys[0], el.keys[1], el.keys[2], el.keys[3] }, el.keyTolerance, el.keyRing, el.dropSpriteCorner, tex, plain });
            }
            if (simpleSubBand)
            {
                SDL_Rect srect = { 0, simpleBandY0, el.sw, simpleBandY1 - simpleBandY0 + 1 };
                const int dy0 = (int)std::lround(simpleBandY0 * s);
                const int dy1 = (int)std::lround((simpleBandY1 + 1) * s);
                SDL_Rect drect = { dst.x, dst.y + dy0, dst.w, std::max(1, dy1 - dy0) };
                SDL_RenderCopy(R, tex, &srect, &drect);
            }
            else
            {
                DrawPiece(tex, dst, el);
#ifdef __vita__
                finishLayeredVitaGL(src, nearest);
#endif
            }
        }
        if (!useWide && scene.edgeFill && !scene.items.empty() && scene.items[0].screen >= 0)
        {
            DrawEdgeCover(screens[scene.items[0].screen], v);
            if (scene.wideBox[0] >= 0) DrawWideBox(screens[scene.items[0].screen], v, scene.wideBox[0], scene.wideBox[1], smooth);
        }
    }

private:
    // A texture ring (6-slot ring on Vita because vitaGL's glTexSubImage2D reallocates and
    // memcpy's the entire texture in uncached CDRAM whenever vgl_framecount - last_frame <= 4),
    // and for piece slots what was last uploaded to it (Signature).
    struct Tex
    {
#ifdef __vita__
        static constexpr int kRing = 6;
#else
        static constexpr int kRing = 1;
#endif
        SDL_Texture* slots[kRing] = {};
        int w = 0, h = 0;
        uint8_t cur = 0;
        uint64_t sig = 0;
        bool hasSig = false;
    };

    struct RetiredTex
    {
        SDL_Texture* tex = nullptr;
        uint32_t frame = 0;
    };
    std::vector<RetiredTex> graveyard;
    uint32_t drawFrameCounter = 0;

    void RetireTex(SDL_Texture* t)
    {
        if (!t) return;
        graveyard.push_back({ t, drawFrameCounter });
    }

    void FlushGraveyard(bool all = false)
    {
        for (size_t i = 0; i < graveyard.size();)
        {
            if (all || (uint32_t)(drawFrameCounter - graveyard[i].frame) >= (uint32_t)(Tex::kRing + 1))
            {
                SDL_DestroyTexture(graveyard[i].tex);
                graveyard[i] = graveyard.back();
                graveyard.pop_back();
            }
            else
                i++;
        }
    }

    void DestroyTex(Tex& x)
    {
        for (int i = 0; i < Tex::kRing; i++)
        {
            if (x.slots[i]) { RetireTex(x.slots[i]); x.slots[i] = nullptr; }
        }
        x.w = x.h = 0;
        x.cur = 0;
        x.hasSig = false;
    }

    SDL_Texture* Make(Tex& x, int w, int h, bool advance = false)
    {
        if (x.w != w || x.h != h)
        {
            DestroyTex(x);
            x.w = w;
            x.h = h;
        }
        else if (advance && Tex::kRing > 1)
        {
            x.cur = (uint8_t)((x.cur + 1) % Tex::kRing);
        }
        if (!x.slots[x.cur])
            x.slots[x.cur] = SDL_CreateTexture(R, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        return x.slots[x.cur];
    }

    void DrawPiece(SDL_Texture* tex, const SDL_Rect& dst, const Element& el)
    {
        // (A mirrored piece, as MergedCompose draws it: the message box's closing edge in
        // the battle strip was drawn the wrong way round here, a dark line beside the text.)
        if (el.flipX || el.flipY)
            SDL_RenderCopyEx(R, tex, nullptr, &dst, 0.0, nullptr,
                (SDL_RendererFlip)((el.flipX ? SDL_FLIP_HORIZONTAL : 0) | (el.flipY ? SDL_FLIP_VERTICAL : 0)));
        else
            SDL_RenderCopy(R, tex, nullptr, &dst);
    }

    static uint64_t HashWords32(const uint32_t* data, int count, uint64_t seed)
    {
        uint32_t h0 = (uint32_t)(seed >> 32), h1 = (uint32_t)seed;
        uint32_t h2 = h0 ^ 0x9E3779B9u, h3 = h1 ^ 0x85EBCA6Bu;
        int i = 0;
#if defined(__vita__) && defined(__ARM_NEON)
        uint32x4_t v0 = { h0, h1, h2, h3 };
        uint32x4_t v1 = { h1 ^ 0x9E3779B9u, h2 ^ 0x85EBCA6Bu, h3 ^ 0xC2B2AE35u, h0 ^ 0x27D4EB2Fu };
        for (; i + 16 <= count; i += 16)
        {
            __builtin_prefetch(data + i + 64, 0, 0);
            const uint32x4_t x0 = vld1q_u32(data + i);
            const uint32x4_t x1 = vld1q_u32(data + i + 4);
            const uint32x4_t x2 = vld1q_u32(data + i + 8);
            const uint32x4_t x3 = vld1q_u32(data + i + 12);
            v0 = vaddq_u32(veorq_u32(v0, x0), v1);
            v1 = veorq_u32(v1, vaddq_u32(x1, vshlq_n_u32(v0, 7)));
            v0 = vaddq_u32(veorq_u32(v0, x2), vshrq_n_u32(v1, 13));
            v1 = veorq_u32(v1, vaddq_u32(x3, vshlq_n_u32(v0, 5)));
        }
        for (; i + 8 <= count; i += 8)
        {
            const uint32x4_t x0 = vld1q_u32(data + i);
            const uint32x4_t x1 = vld1q_u32(data + i + 4);
            v0 = vaddq_u32(veorq_u32(v0, x0), v1);
            v1 = veorq_u32(v1, vaddq_u32(x1, vshlq_n_u32(v0, 7)));
            v0 = veorq_u32(v0, vshrq_n_u32(v1, 13));
        }
        v0 = veorq_u32(v0, vaddq_u32(v1, vshlq_n_u32(v1, 11)));
        h0 = vgetq_lane_u32(v0, 0) * 16777619u;
        h1 = vgetq_lane_u32(v0, 1) * 2246822519u;
        h2 = vgetq_lane_u32(v0, 2) * 3266489917u;
        h3 = vgetq_lane_u32(v0, 3) * 668265263u;
#else
        for (; i + 4 <= count; i += 4)
        {
            h0 = (h0 ^ data[i]) * 16777619u;
            h1 = (h1 ^ data[i + 1]) * 2246822519u;
            h2 = (h2 ^ data[i + 2]) * 3266489917u;
            h3 = (h3 ^ data[i + 3]) * 668265263u;
        }
#endif
        for (; i < count; i++)
            h0 = (h0 ^ data[i]) * 16777619u;
        const uint32_t a = (h0 ^ h2) * 2246822519u + (h1 >> 13);
        const uint32_t b = (h1 ^ h3) * 3266489917u + (h2 >> 11);
        return ((uint64_t)a << 32) | b;
    }

    // Write-only sequential texture transfer helper (avoids double-copy and VITA_GXM row-loop when LockTexture works).
    static bool RowEqual32(const uint32_t* a, const uint32_t* b, int w) noexcept
    {
        int x = 0;
#if defined(__vita__) && defined(__ARM_NEON)
        uint32x4_t diff = vdupq_n_u32(0);
        for (; x + 16 <= w; x += 16)
        {
            const uint32x4_t d0 = veorq_u32(vld1q_u32(a + x),      vld1q_u32(b + x));
            const uint32x4_t d1 = veorq_u32(vld1q_u32(a + x + 4),  vld1q_u32(b + x + 4));
            const uint32x4_t d2 = veorq_u32(vld1q_u32(a + x + 8),  vld1q_u32(b + x + 8));
            const uint32x4_t d3 = veorq_u32(vld1q_u32(a + x + 12), vld1q_u32(b + x + 12));
            diff = vorrq_u32(diff, vorrq_u32(vorrq_u32(d0, d1), vorrq_u32(d2, d3)));
            const uint64x2_t d64 = vreinterpretq_u64_u32(diff);
            if (vgetq_lane_u64(d64, 0) | vgetq_lane_u64(d64, 1)) return false;
        }
        for (; x + 4 <= w; x += 4)
        {
            const uint32x4_t d0 = veorq_u32(vld1q_u32(a + x), vld1q_u32(b + x));
            const uint64x2_t d64 = vreinterpretq_u64_u32(d0);
            if (vgetq_lane_u64(d64, 0) | vgetq_lane_u64(d64, 1)) return false;
        }
#endif
        for (; x < w; x++)
            if (a[x] != b[x]) return false;
        return true;
    }

    static void CopyRow32(uint32_t* dst, const uint32_t* src, int w) noexcept
    {
        int x = 0;
#if defined(__vita__) && defined(__ARM_NEON)
        for (; x + 8 <= w; x += 8)
        {
            vst1q_u32(dst + x,     vld1q_u32(src + x));
            vst1q_u32(dst + x + 4, vld1q_u32(src + x + 4));
        }
        for (; x + 4 <= w; x += 4)
            vst1q_u32(dst + x, vld1q_u32(src + x));
#endif
        for (; x < w; x++) dst[x] = src[x];
    }

    static void WriteTex2D(SDL_Texture* tex, const uint32_t* src, int w, int h, int srcStridePx)
    {
        void* locked = nullptr;
        int pitchBytes = 0;
        if (SDL_LockTexture(tex, nullptr, &locked, &pitchBytes) == 0 && (pitchBytes & 3) == 0)
        {
            const int dstStridePx = pitchBytes >> 2;
            uint32_t* dst = (uint32_t*)locked;
            if (dstStridePx == w && srcStridePx == w)
            {
                const int n = w * h;
                int i = 0;
#if defined(__vita__) && defined(__ARM_NEON)
                for (; i + 8 <= n; i += 8)
                {
                    __builtin_prefetch(src + i + 32, 0, 0);
                    vst1q_u32(dst + i, vld1q_u32(src + i));
                    vst1q_u32(dst + i + 4, vld1q_u32(src + i + 4));
                }
                for (; i + 4 <= n; i += 4) vst1q_u32(dst + i, vld1q_u32(src + i));
#endif
                for (; i < n; i++) dst[i] = src[i];
            }
            else
            {
                for (int y = 0; y < h; y++)
                {
                    const uint32_t* sr = src + (size_t)y * srcStridePx;
                    uint32_t* dr = dst + (size_t)y * dstStridePx;
                    int x = 0;
#if defined(__vita__) && defined(__ARM_NEON)
                    for (; x + 8 <= w; x += 8)
                    {
                        vst1q_u32(dr + x, vld1q_u32(sr + x));
                        vst1q_u32(dr + x + 4, vld1q_u32(sr + x + 4));
                    }
                    for (; x + 4 <= w; x += 4) vst1q_u32(dr + x, vld1q_u32(sr + x));
#endif
                    for (; x < w; x++) dr[x] = sr[x];
                }
            }
            SDL_UnlockTexture(tex);
            return;
        }
        SDL_UpdateTexture(tex, nullptr, src, srcStridePx * 4);
    }

    // What a piece's texture is made from: its source pixels (and their layers, when they
    // decide what is left out) and everything else that goes into the upload.
    static uint64_t Signature(const Element& el, const ScreenImage& src, bool plain, bool nearest)
    {
        uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u;
        auto mix32 = [&](uint32_t v) { h1 = (h1 ^ v) * 16777619u; h2 = (h2 + v) * 2246822519u; };
        mix32(((uint32_t)(el.screen + 1) << 16) | (uint32_t)el.sx);
        mix32(((uint32_t)el.sy << 16) | (uint32_t)el.sw);
        mix32(((uint32_t)el.sh << 16) | ((uint32_t)el.alpha << 8) | ((uint32_t)el.drop << 2) | (plain ? 1u : 0u) | (nearest ? 2u : 0u));
        for (uint32_t k : el.keys) mix32(k);
        mix32(((uint32_t)el.keyTolerance << 16) | (uint32_t)el.keyRing);
        mix32(((uint32_t)el.cutX << 16) | (uint32_t)el.cutY);
        mix32(((uint32_t)el.dropSpriteCorner << 8) | (uint32_t)el.holeCount);
        for (int i = 0; i < el.holeCount; i++)
            for (int j = 0; j < 4; j++) mix32((uint32_t)el.holes[i][j]);
        const bool flags = !plain && src.flags;
        uint64_t acc = ((uint64_t)h1 << 32) | h2;
        if (el.sx == 0 && el.sw == 256)
        {
            acc = HashWords32(src.pixels + el.sy * 256, el.sh * 256, acc);
            if (flags)
                acc = HashWords32(reinterpret_cast<const uint32_t*>(src.flags + el.sy * 256), (el.sh * 256) >> 2, acc);
            return acc;
        }
        for (int y = 0; y < el.sh; y++)
        {
            const uint32_t* row = src.pixels + (el.sy + y) * 256 + el.sx;
            acc = HashWords32(row, el.sw, acc);
            if (flags)
            {
                const uint8_t* f = src.flags + (el.sy + y) * 256 + el.sx;
                if (((uintptr_t)f & 3u) == 0 && (el.sw & 3) == 0)
                    acc = HashWords32(reinterpret_cast<const uint32_t*>(f), el.sw >> 2, acc);
                else
                {
                    uint32_t l1 = (uint32_t)acc;
                    int i = 0;
                    for (; i + 3 < el.sw; i += 4)
                    {
                        uint32_t fw;
                        std::memcpy(&fw, f + i, 4);
                        l1 = (l1 ^ fw) * 2246822519u;
                    }
                    for (; i < el.sw; i++) l1 = (l1 ^ f[i]) * 2246822519u;
                    acc = (acc & 0xFFFFFFFF00000000ull) | l1;
                }
            }
        }
        return acc;
    }

    SDL_Texture* Slot(int i, int w, int h)
    {
        if ((int)Slots.size() <= i) Slots.resize(i + 1);
        return Make(Slots[i], w, h, false);
    }

    static bool MaskWorldHasVisible(const int* wideX, const Element& el, const ScreenImage& src,
        const WideImage& wide, const MergedView& v, int outW, int outH, int* outVisY0 = nullptr, int* outVisY1 = nullptr)
    {
        const bool allowZeroBackdrop = (wide.fadeMode != 1 || wide.fade == 0);
        const bool wantBounds = (outVisY0 != nullptr && outVisY1 != nullptr);
        int visY0 = el.sh, visY1 = -1;
#if defined(__vita__) && defined(__ARM_NEON)
        const uint8x16_t layerBits16 = vdupq_n_u8(0xC0), layer3D16 = vdupq_n_u8(0x40), backdropBits16 = vdupq_n_u8(0xDF);
        const uint8x16_t zero16 = vdupq_n_u8(0);
#endif
        for (int y = 0; y < el.sh; y++)
        {
            const int sy = el.sy + y;
            const uint32_t* row = src.pixels + sy * 256 + el.sx;
            const uint8_t* flags = src.flags + sy * 256 + el.sx;
            const int wy = (int)((v.originY + (sy + 0.5f) * v.unit) * wide.h / outH);
            const bool vitaGLCoveredRow = wide.vitaGL && (wy >= 0 && wy < wide.h);
            const uint32_t* worldRow = (!wide.vitaGL && wide.pixels && wy >= 0 && wy < wide.h)
                ? wide.pixels + (size_t)wy * wide.w : nullptr;
            bool rowVis = false;
            int x = 0;
#if defined(__vita__) && defined(__ARM_NEON)
            for (; x + 16 <= el.sw && !rowVis; x += 16)
            {
                const uint8x16_t f = vld1q_u8(flags + x);
                const uint8x16_t is3D = vceqq_u8(vandq_u8(f, layerBits16), layer3D16);
                const uint8x16_t non3D = vmvnq_u8(is3D);
                const uint64x2_t n64 = vreinterpretq_u64_u8(non3D);
                if ((vgetq_lane_u64(n64, 0) | vgetq_lane_u64(n64, 1)) == 0)
                    continue;
                const uint8x16_t isBackdrop = vceqq_u8(vandq_u8(f, backdropBits16), zero16);
                const uint8x16_t overlay2D = vbicq_u8(non3D, isBackdrop);
                const uint64x2_t o64 = vreinterpretq_u64_u8(overlay2D);
                if ((vgetq_lane_u64(o64, 0) | vgetq_lane_u64(o64, 1)) != 0)
                {
                    rowVis = true;
                    break;
                }
                if (vitaGLCoveredRow)
                {
                    if (!wideX || (wideX[x] >= 0 && wideX[x + 15] >= 0))
                        continue;
                    const uint64x2_t b64 = vreinterpretq_u64_u8(isBackdrop);
                    for (int h = 0; h < 2 && !rowVis; h++)
                    {
                        uint64_t bm = h ? vgetq_lane_u64(b64, 1) : vgetq_lane_u64(b64, 0);
                        while (bm)
                        {
                            const int i = (__builtin_ctzll(bm) >> 3) + (h * 8);
                            bm &= ~(0xFFull << ((i & 7) * 8));
                            if (wideX[x + i] < 0 && (!allowZeroBackdrop || (row[x + i] & 0xFFFFFFu)))
                            {
                                rowVis = true;
                                break;
                            }
                        }
                    }
                    continue;
                }
                if (!worldRow)
                {
                    if (!allowZeroBackdrop) { rowVis = true; break; }
                    const uint32x4_t rgbMask = vdupq_n_u32(0x00FFFFFFu);
                    const uint32x4_t anyRgb = vorrq_u32(
                        vorrq_u32(vandq_u32(vld1q_u32(row + x), rgbMask), vandq_u32(vld1q_u32(row + x + 4), rgbMask)),
                        vorrq_u32(vandq_u32(vld1q_u32(row + x + 8), rgbMask), vandq_u32(vld1q_u32(row + x + 12), rgbMask)));
                    const uint64x2_t r64 = vreinterpretq_u64_u32(anyRgb);
                    if ((vgetq_lane_u64(r64, 0) | vgetq_lane_u64(r64, 1)) != 0)
                    {
                        rowVis = true;
                        break;
                    }
                    continue;
                }
                const uint64x2_t b64 = vreinterpretq_u64_u8(isBackdrop);
                for (int h = 0; h < 2 && !rowVis; h++)
                {
                    uint64_t bm = h ? vgetq_lane_u64(b64, 1) : vgetq_lane_u64(b64, 0);
                    while (bm)
                    {
                        const int i = (__builtin_ctzll(bm) >> 3) + (h * 8);
                        bm &= ~(0xFFull << ((i & 7) * 8));
                        const int wx = wideX[x + i];
                        if (wx < 0)
                        {
                            if (!allowZeroBackdrop || (row[x + i] & 0xFFFFFFu))
                            {
                                rowVis = true;
                                break;
                            }
                        }
                        else
                        {
                            const uint32_t wp = worldRow[wx];
                            if (!(wp >> 24) && (!allowZeroBackdrop || ((wp | row[x + i]) & 0xFFFFFFu)))
                            {
                                rowVis = true;
                                break;
                            }
                        }
                    }
                }
            }
#endif
            for (; x < el.sw && !rowVis; x++)
            {
                if ((flags[x] & 0xC0) == 0x40) continue;
                if (!(flags[x] & 0xDF))
                {
                    if (vitaGLCoveredRow && (!wideX || wideX[x] >= 0))
                        continue;
                    if (worldRow && wideX && wideX[x] >= 0)
                    {
                        const uint32_t wp = worldRow[wideX[x]];
                        if ((wp >> 24) || (allowZeroBackdrop && ((wp | row[x]) & 0xFFFFFFu) == 0))
                            continue;
                    }
                    else if (allowZeroBackdrop && (row[x] & 0xFFFFFFu) == 0)
                    {
                        continue;
                    }
                }
                rowVis = true;
            }
            if (rowVis)
            {
                if (!wantBounds) return true;
                if (y < visY0) visY0 = y;
                visY1 = y;
            }
        }
        if (visY1 >= visY0)
        {
            *outVisY0 = visY0;
            *outVisY1 = visY1;
            return true;
        }
        return false;
    }

    // Writes strictly sequentially to `outBase` (stride `outStridePx`), safe for direct uncached CDRAM.
    static void MaskWorldPieceDirect(uint32_t* outBase, int outStridePx, const int* wideX, const Element& el,
        const ScreenImage& src, const WideImage& wide, const MergedView& v, int outW, int outH, bool premul,
        int yStart = 0, int yEnd = -1)
    {
        if (yEnd < 0) yEnd = el.sh - 1;
        const uint32_t transparentMask = premul ? 0u : 0x00FFFFFFu;
#if defined(__vita__) && defined(__ARM_NEON)
        const uint8x8_t layerBits = vdup_n_u8(0xC0), layer3D = vdup_n_u8(0x40), backdropBits = vdup_n_u8(0xDF);
        const uint32x4_t opaque = vdupq_n_u32(0xFF000000u), transparent = vdupq_n_u32(transparentMask);
#endif
        for (int y = yStart; y <= yEnd; y++)
        {
            const int sy = el.sy + y;
            const uint32_t* row = src.pixels + sy * 256 + el.sx;
            const uint8_t* flags = src.flags + sy * 256 + el.sx;
            uint32_t* out = outBase + (size_t)(y - yStart) * outStridePx;
            const int wy = (int)((v.originY + (sy + 0.5f) * v.unit) * wide.h / outH);
            const bool vitaGLCoveredRow = wide.vitaGL && (wy >= 0 && wy < wide.h);
            const uint32_t* worldRow = (!wide.vitaGL && wide.pixels && wy >= 0 && wy < wide.h)
                ? wide.pixels + (size_t)wy * wide.w : nullptr;
            const auto covered = [&](int x) {
                if (vitaGLCoveredRow) return !wideX || wideX[x] >= 0;
                return wideX && wideX[x] >= 0 && worldRow && (worldRow[wideX[x]] >> 24);
            };
            int x = 0;
#if defined(__vita__) && defined(__ARM_NEON)
            for (; x + 8 <= el.sw; x += 8)
            {
                const uint8x8_t f = vld1_u8(flags + x);
                const uint8x8_t backdrop = vceq_u8(vand_u8(f, backdropBits), vdup_n_u8(0));
                uint8x8_t visible;
                if (vitaGLCoveredRow && (!wideX || (wideX[x] >= 0 && wideX[x + 7] >= 0)))
                {
                    visible = vmvn_u8(vorr_u8(vceq_u8(vand_u8(f, layerBits), layer3D), backdrop));
                }
                else if (wideX && (vitaGLCoveredRow || worldRow) && vget_lane_u64(vreinterpret_u64_u8(backdrop), 0))
                {
                    uint64_t bm = vget_lane_u64(vreinterpret_u64_u8(backdrop), 0);
                    uint8_t covArr[8] = {};
                    while (bm)
                    {
                        const int i = __builtin_ctzll(bm) >> 3;
                        bm &= ~(0xFFull << (i * 8));
                        const int wx = wideX[x + i];
                        if (wx >= 0 && (vitaGLCoveredRow || (worldRow && (worldRow[wx] >> 24)))) covArr[i] = 0xFF;
                    }
                    visible = vmvn_u8(vorr_u8(vceq_u8(vand_u8(f, layerBits), layer3D), vld1_u8(covArr)));
                }
                else
                {
                    visible = vmvn_u8(vceq_u8(vand_u8(f, layerBits), layer3D));
                }
                const int16x8_t mask = vmovl_s8(vreinterpret_s8_u8(visible));
                const uint32x4_t low = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(mask)));
                const uint32x4_t high = vreinterpretq_u32_s32(vmovl_s16(vget_high_s16(mask)));
                vst1q_u32(out + x, vandq_u32(vorrq_u32(vld1q_u32(row + x), opaque), vorrq_u32(low, transparent)));
                vst1q_u32(out + x + 4, vandq_u32(vorrq_u32(vld1q_u32(row + x + 4), opaque), vorrq_u32(high, transparent)));
            }
#endif
            for (; x < el.sw; x++)
            {
                const bool skip = (flags[x] & 0xC0) == 0x40 || (!(flags[x] & 0xDF) && covered(x));
                out[x] = skip ? row[x] & transparentMask : row[x] | 0xFF000000u;
            }
        }
    }

    // The widescreen 3D picture with the game's fade, and the continuation of whatever 2D
    // reaches the left or right edge of the top screen (a wipe closing in, a flash).
    void DrawWide(const Scene& scene, const ScreenImage screens[2], int outW, int outH, const MergedView& v, bool smooth,
        const WideImage& wide)
    {
#ifdef __vita__
        if (wide.vitaGL && !(wide.placed && wide.vitaGLLayered))
        {
            SDL_RenderFlush(R);
            if (wide.placed)
            {
                const int dx = (int)std::lround(v.originX + wide.baseX * v.unit);
                const int dy = (int)std::lround(v.originY);
                const int dw = (int)std::lround(wide.w * v.unit);
                const int dh = (int)std::lround(wide.h * v.unit);
                melonDS::VitaGLWide::RenderScene(dx, dy, dw, dh, outW, outH, 1.0f, wide.serial);
                return;
            }
            const float fadeK = (wide.fadeMode == 2) ? ((float)(16 - wide.fade) * (1.0f / 16.0f)) : 1.0f;
            int x0, x1;
            MergedViewColumns(outW, outH, x0, x1);
            melonDS::VitaGLWide::RenderScene(x0, 0, x1 - x0, outH, outW, outH, fadeK, wide.serial);
            goto wide_after_world;
        }
#endif
        {
        const int sx0 = (int)std::floor(MergedWideX(v.originX, wide.w, outW, outH));
        const int sx1 = (int)std::ceil(MergedWideX(v.originX + 256 * v.unit, wide.w, outW, outH));
        uint64_t wsig = ((uint64_t)(uint32_t)wide.w << 32) ^ (uint32_t)wide.h ^ ((uint64_t)wide.placed << 56);
        if (!wide.placed) wsig ^= ((uint64_t)(uint32_t)sx0 << 16) ^ (uint32_t)sx1;
        if (wide.serial)
            wsig ^= wide.serial * 11400714819323198485ull;
        else
            wsig = HashWords32(wide.pixels, wide.w * wide.h, wsig);

        SDL_Texture* tex = (WideTex.hasSig && WideTex.w == wide.w && WideTex.h == wide.h &&
            WideTex.sig == wsig && WideTex.slots[WideTex.cur])
            ? WideTex.slots[WideTex.cur] : nullptr;
        if (!tex)
        {
            const auto t0 = std::chrono::steady_clock::now();
            if (wide.placed && wide.pixels && wide.h > 0 && wide.h <= 192)
            {
                // Pass 29: Row-dirty BattleWide upload across the 6-slot CDRAM ring.
                // Compares against cached WidePlacedShadow so static battle frames upload 0 bytes,
                // and text/HP/idle animations upload ONLY changed row bands instead of all 348 KB.
                const bool needInit = (WidePlacedW != wide.w || WidePlacedH != wide.h ||
                    WideTex.w != wide.w || WideTex.h != wide.h || !WideTex.slots[WideTex.cur]);
                if (needInit)
                {
                    WidePlacedShadow.resize((size_t)wide.w * wide.h);
                    memcpy(WidePlacedShadow.data(), wide.pixels, (size_t)wide.w * wide.h * sizeof(uint32_t));
                    WidePlacedW = wide.w;
                    WidePlacedH = wide.h;
                    memset(WideSlotDirty, 0xFF, sizeof(WideSlotDirty));
                    tex = Make(WideTex, wide.w, wide.h, true);
                    if (!tex) return;
                    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
                    SDL_SetTextureScaleMode(tex, smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
                    WriteTex2D(tex, wide.pixels, wide.w, wide.h, wide.w);
                    WideSlotDirty[WideTex.cur][0] = WideSlotDirty[WideTex.cur][1] = WideSlotDirty[WideTex.cur][2] = 0;
                    WideUploads++;
                }
                else
                {
                    uint64_t diffMask[3] = {};
                    for (int y = 0; y < wide.h; y++)
                    {
                        const uint32_t* sr = wide.pixels + (size_t)y * wide.w;
                        uint32_t* sh = WidePlacedShadow.data() + (size_t)y * wide.w;
                        if (!RowEqual32(sr, sh, wide.w))
                        {
                            CopyRow32(sh, sr, wide.w);
                            diffMask[y >> 6] |= 1ULL << (y & 63);
                        }
                    }
                    if ((diffMask[0] | diffMask[1] | diffMask[2]) == 0)
                    {
                        tex = WideTex.slots[WideTex.cur];
                        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
                        SDL_SetTextureScaleMode(tex, smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
                    }
                    else
                    {
                        for (int s = 0; s < Tex::kRing; s++)
                        {
                            WideSlotDirty[s][0] |= diffMask[0];
                            WideSlotDirty[s][1] |= diffMask[1];
                            WideSlotDirty[s][2] |= diffMask[2];
                        }
                        tex = Make(WideTex, wide.w, wide.h, true);
                        if (!tex) return;
                        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
                        SDL_SetTextureScaleMode(tex, smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
                        uint64_t* sd = WideSlotDirty[WideTex.cur];
                        int dirtyCount = 0;
                        struct Band { int y0, y1; } bands[6];
                        int numBands = 0, cur0 = -1, cur1 = -1;
                        for (int y = 0; y < wide.h; y++)
                        {
                            if (!(sd[y >> 6] & (1ULL << (y & 63)))) continue;
                            dirtyCount++;
                            if (cur0 < 0) cur0 = cur1 = y;
                            else if (y - cur1 <= 5) cur1 = y;
                            else if (numBands < 5) { bands[numBands++] = { cur0, cur1 }; cur0 = cur1 = y; }
                            else cur1 = y;
                        }
                        if (cur0 >= 0) bands[numBands++] = { cur0, cur1 };
                        if (dirtyCount >= (wide.h * 3) / 4)
                        {
                            WriteTex2D(tex, wide.pixels, wide.w, wide.h, wide.w);
                        }
                        else
                        {
                            for (int b = 0; b < numBands; b++)
                            {
                                const int by0 = bands[b].y0;
                                const int bh = bands[b].y1 - by0 + 1;
                                SDL_Rect upd = { 0, by0, wide.w, bh };
                                void* locked = nullptr;
                                int pitchBytes = 0;
                                if (SDL_LockTexture(tex, &upd, &locked, &pitchBytes) == 0 && (pitchBytes & 3) == 0)
                                {
                                    const int dstStride = pitchBytes >> 2;
                                    uint32_t* dst = (uint32_t*)locked;
                                    for (int y = 0; y < bh; y++)
                                        CopyRow32(dst + (size_t)y * dstStride, wide.pixels + (size_t)(by0 + y) * wide.w, wide.w);
                                    SDL_UnlockTexture(tex);
                                }
                                else
                                {
                                    SDL_UpdateTexture(tex, &upd, wide.pixels + (size_t)by0 * wide.w, wide.w * 4);
                                }
                            }
                        }
                        sd[0] = sd[1] = sd[2] = 0;
                        WideUploads++;
                    }
                }
                WideTex.sig = wsig;
                WideTex.hasSig = true;
                WideUploadMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            }
            else
            {
                WidePlacedW = WidePlacedH = 0;
                tex = Make(WideTex, wide.w, wide.h, true);
                if (!tex) return;
                SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
                SDL_SetTextureScaleMode(tex, smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
                if (wide.placed)
                {
                    WriteTex2D(tex, wide.pixels, wide.w, wide.h, wide.w);
                }
                else
                {
                    void* locked = nullptr;
                    int pitchBytes = 0;
                    if (SDL_LockTexture(tex, nullptr, &locked, &pitchBytes) == 0 && (pitchBytes & 3) == 0)
                    {
                        MergedFillWideHolesTo(wide, sx0, sx1, (uint32_t*)locked, pitchBytes >> 2);
                        SDL_UnlockTexture(tex);
                    }
                    else
                    {
                        const uint32_t* px = MergedFillWideHoles(wide, sx0, sx1, WideFilled);
                        SDL_UpdateTexture(tex, nullptr, px, wide.w * 4);
                    }
                }
                WideTex.sig = wsig;
                WideTex.hasSig = true;
                WideUploadMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                WideUploads++;
            }
        }
        else
        {
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(tex, smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
        }
        if (wide.placed)
        {
            // The widened top screen, at its place in the view.
            SDL_SetTextureColorMod(tex, 255, 255, 255);
            const SDL_FRect dst = { v.originX + wide.baseX * v.unit, v.originY, wide.w * v.unit, wide.h * v.unit };
            SDL_RenderCopyF(R, tex, nullptr, &dst);
#ifdef __vita__
            if (wide.vitaGL && wide.vitaGLLayered)
            {
                SDL_RenderFlush(R);
                const SDL_Rect dst43 = {
                    (int)std::lround(v.originX),
                    (int)std::lround(v.originY),
                    (int)std::lround(256.0f * v.unit),
                    (int)std::lround(192.0f * v.unit)
                };
                const float fadeK = (wide.fadeMode == 2) ? ((float)(16 - wide.fade) * (1.0f / 16.0f)) : 1.0f;
                const float whiteK = (wide.fadeMode == 1) ? ((float)wide.fade * (1.0f / 16.0f)) : 0.0f;
                if (melonDS::VitaGLWide::RenderScene(dst43.x, dst43.y, dst43.w, dst43.h, outW, outH,
                                                     fadeK, wide.vitaGLSerial ? wide.vitaGLSerial : wide.serial,
                                                     dst43.x, dst43.y, dst43.w, dst43.h, true, whiteK))
                {
                    const int extendPx = -wide.baseX;
                    const uint32_t* ctrPx = (wide.pixels && extendPx >= 0 && extendPx + 256 <= wide.w)
                        ? (wide.pixels + extendPx) : screens[0].pixels;
                    const int ctrStride = (ctrPx == screens[0].pixels) ? 256 : wide.w;
                    DrawLayeredFgOverlay(ctrPx, ctrStride, screens[0].flags, wide.vitaGLObjPrio,
                                         wide.vitaGLShiftedHp, wide.vitaGLBg0Prio, wide.vitaGLFgBgMask,
                                         dst43, 0, 0, 256, 192, !smooth);
                }
            }
#endif
            return;
        }
        int k = 255;
        if (wide.fadeMode == 2) k = 255 * (16 - wide.fade) / 16;
        SDL_SetTextureColorMod(tex, k, k, k);
        int x0, x1;
        MergedViewColumns(outW, outH, x0, x1);
        const SDL_Rect worldRect = { x0, 0, x1 - x0, outH };
        SDL_RenderCopy(R, tex, nullptr, &worldRect);
        }
#ifdef __vita__
    wide_after_world:
#endif
        if (wide.fadeMode == 1 && wide.fade)
        {
            SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(R, 255, 255, 255, 255 * wide.fade / 16);
            SDL_RenderFillRect(R, nullptr);
        }

        const ScreenImage& top = screens[scene.items[0].screen];
        if (!top.flags) return;
        const int left = (int)v.originX, right = (int)(v.originX + 256 * v.unit);
        const int y0 = (int)v.originY, h = (int)(192 * v.unit + 0.5f);
        // Rows of the top screen that are only black backdrop (a door's wipe): black across the view.
        {
            SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
            SDL_SetRenderDrawColor(R, 0, 0, 0, 255);
            for (int y = 0; y < 192;)
            {
                if (!MergedBlankRow(top, y)) { y++; continue; }
                int e = y + 1;
                while (e < 192 && MergedBlankRow(top, e)) e++;
                const SDL_Rect r = { 0, y0 + (int)(y * v.unit), outW, (int)(e * v.unit + 0.5f) - (int)(y * v.unit) };
                SDL_RenderFillRect(R, &r);
                y = e;
            }
        }
        // Each row's continuation is rgb * eva / 16 + world * evb / 16 (see EdgeContinuation):
        // drawn premultiplied, with evb / 16 as the alpha that the world below is multiplied
        // by. Where the renderer can't blend that way, the usual blending comes close.
        if (!EdgeCustomFailed && EdgeMode == SDL_BLENDMODE_INVALID)
            EdgeMode = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_SRC_ALPHA, SDL_BLENDOPERATION_ADD,
                SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
        bool continued[192] = {};
        for (int side = 0; side < 2; side++)
        {
            // A 16-pixel-wide texture per side, repeated outwards from the screen's edge: lazily
            // populated only when at least one row on this side has an active 2D continuation.
            bool any = false, anyInner = false;
            bool uniformSolid = true;
            uint32_t uniformPx = 0;
            int firstContY = -1, lastContY = -1, contCount = 0;
            const uint32_t nonePx = EdgeCustomFailed ? 0u : 0xFF000000u;
            const uint32_t noneInPx = EdgeCustomFailed ? 0u : 0xFF000000u;
            int filledUpTo = 0;
            for (int y = 0; y < 192; y++)
            {
                const EdgeContinuation c = MergedEdgeContinuation(scene, top, y, side);
                if (c.none()) continue;
                if (firstContY < 0) firstContY = y;
                lastContY = y;
                contCount++;
                if (!any)
                {
                    if (y > 0)
                    {
                        std::fill(Edge, Edge + y * 16, nonePx);
                        std::fill(EdgeIn, EdgeIn + y, noneInPx);
                    }
                    filledUpTo = y;
                    any = true;
                }
                else if (filledUpTo < y)
                {
                    std::fill(Edge + filledUpTo * 16, Edge + y * 16, nonePx);
                    std::fill(EdgeIn + filledUpTo, EdgeIn + y, noneInPx);
                }
                filledUpTo = y + 1;
                continued[y] = true;
                // (Continued from the next column in: the outermost column, the 3D world alone,
                // is covered by the same, or a slit shows at the screen's edge. Elsewhere: left as it is.)
                const bool inner = MergedEdgeColumn(top, y, side) != (side ? 255 : 0);
                anyInner |= inner;
                EdgeIn[y] = noneInPx;
                uint32_t* row = &Edge[y * 16];
                if (c.pattern)
                {
                    uniformSolid = false;
                    const int from = c.row >= 0 ? c.row : y; // (another of the band's rows where a sprite is over this one's edge)
                    if (inner) EdgeIn[y] = (EdgeCustomFailed ? 0xFF000000u : 0u) | (top.pixels[from * 256 + (side ? 239 : 16)] & 0xFFFFFF);
                    for (int k = 0; k < 16; k++)
                        row[k] = (EdgeCustomFailed ? 0xFF000000u : 0u) | (top.pixels[from * 256 + (side ? 240 : 0) + k] & 0xFFFFFF);
                    continue;
                }
                uint32_t r = (c.rgb >> 16) & 0xFF, g = (c.rgb >> 8) & 0xFF, b = c.rgb & 0xFF;
                uint32_t px;
                if (!EdgeCustomFailed)
                {
                    r = std::min(255u, r * c.eva / 16);
                    g = std::min(255u, g * c.eva / 16);
                    b = std::min(255u, b * c.eva / 16);
                    px = (uint32_t)std::min(255, c.evb * 255 / 16) << 24 | r << 16 | g << 8 | b;
                    uniformSolid = false;
                }
                else
                {
                    // src * a + world * (1 - a), with a = 1 - evb / 16 and src scaled to match.
                    const int a = 16 - std::min(c.evb, 16);
                    if (a > 0)
                    {
                        r = std::min(255u, r * c.eva / a);
                        g = std::min(255u, g * c.eva / a);
                        b = std::min(255u, b * c.eva / a);
                    }
                    px = (uint32_t)(a * 255 / 16) << 24 | r << 16 | g << 8 | b;
                    if (contCount == 1) uniformPx = px;
                    else if (px != uniformPx) uniformSolid = false;
                }
                std::fill(row, row + 16, px);
                if (inner) EdgeIn[y] = px;
            }
            if (!any) continue;
            const float barW = side == 0 ? (float)left : (float)(outW - right);
            if (barW <= 0) continue;
            // Fast path for contiguous solid-color side bars (e.g., indoors black margins):
            // 1 solid FillRect instead of hashing, CDRAM texture upload, and 10+ tiled RenderCopyF draws.
            if (uniformSolid && !anyInner && contCount == (lastContY - firstContY + 1))
            {
                const uint8_t a = (uint8_t)(uniformPx >> 24);
                SDL_SetRenderDrawBlendMode(R, a == 255 ? SDL_BLENDMODE_NONE : SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(R, (uniformPx >> 16) & 0xFF, (uniformPx >> 8) & 0xFF, uniformPx & 0xFF, a);
                const int ry0 = y0 + (int)(firstContY * v.unit);
                const int ry1 = y0 + (int)((lastContY + 1) * v.unit + 0.5f);
                const SDL_Rect bar = side == 0
                    ? SDL_Rect { 0, ry0, left, ry1 - ry0 }
                    : SDL_Rect { right, ry0, outW - right, ry1 - ry0 };
                SDL_RenderFillRect(R, &bar);
                continue;
            }
            if (filledUpTo < 192)
            {
                std::fill(Edge + filledUpTo * 16, Edge + 192 * 16, nonePx);
                std::fill(EdgeIn + filledUpTo, EdgeIn + 192, noneInPx);
            }
            const uint64_t esig = HashWords32(Edge, 16 * 192, EdgeCustomFailed ? 0x12345u : 0x54321u);
            SDL_Texture* e = (EdgeTex[side].hasSig && EdgeTex[side].w == 16 && EdgeTex[side].h == 192 &&
                EdgeTex[side].sig == esig && EdgeTex[side].slots[EdgeTex[side].cur])
                ? EdgeTex[side].slots[EdgeTex[side].cur] : nullptr;
            if (!e)
            {
                e = Make(EdgeTex[side], 16, 192, true);
                if (!e) continue;
                if (EdgeCustomFailed || SDL_SetTextureBlendMode(e, EdgeMode) != 0)
                {
                    if (!EdgeCustomFailed)
                    {
                        EdgeCustomFailed = true;
                        side--; // the same side again, with the colours for the usual blending
                        continue;
                    }
                    SDL_SetTextureBlendMode(e, SDL_BLENDMODE_BLEND);
                }
                SDL_SetTextureScaleMode(e, SDL_ScaleModeNearest);
                WriteTex2D(e, Edge, 16, 192, 16);
                EdgeTex[side].sig = esig;
                EdgeTex[side].hasSig = true;
            }
            else
            {
                SDL_SetTextureBlendMode(e, EdgeCustomFailed ? SDL_BLENDMODE_BLEND : EdgeMode);
                SDL_SetTextureScaleMode(e, SDL_ScaleModeNearest);
            }
            // Copies 16 base pixels wide, outwards from the screen's edge (the last one cut at
            // the edge of the view).
            const float tw = 16 * v.unit;
            for (int k = 0; k * tw < barW; k++)
            {
                const float x = side == 0 ? v.originX - (k + 1) * tw : v.originX + 256 * v.unit + k * tw;
                const float x0 = std::max(x, 0.0f), x1 = std::min(x + tw, (float)outW);
                if (x1 <= x0) continue;
                const SDL_Rect src = { (int)std::lround((x0 - x) / v.unit), 0,
                    std::max(1, (int)std::lround((x1 - x0) / v.unit)), 192 };
                const SDL_FRect dst = { x0, (float)y0, x1 - x0, (float)h };
                SDL_RenderCopyF(R, e, &src, &dst);
            }
            if (anyInner)
            {
                const uint64_t isig = HashWords32(EdgeIn, 192, EdgeCustomFailed ? 0x2468u : 0x8642u);
                SDL_Texture* in = (EdgeInTex[side].hasSig && EdgeInTex[side].w == 1 && EdgeInTex[side].h == 192 &&
                    EdgeInTex[side].sig == isig && EdgeInTex[side].slots[EdgeInTex[side].cur])
                    ? EdgeInTex[side].slots[EdgeInTex[side].cur] : nullptr;
                if (!in)
                {
                    in = Make(EdgeInTex[side], 1, 192, true);
                    if (in)
                    {
                        SDL_SetTextureBlendMode(in, EdgeCustomFailed ? SDL_BLENDMODE_BLEND : EdgeMode);
                        SDL_SetTextureScaleMode(in, SDL_ScaleModeNearest);
                        WriteTex2D(in, EdgeIn, 1, 192, 1);
                        EdgeInTex[side].sig = isig;
                        EdgeInTex[side].hasSig = true;
                    }
                }
                else
                {
                    SDL_SetTextureBlendMode(in, EdgeCustomFailed ? SDL_BLENDMODE_BLEND : EdgeMode);
                    SDL_SetTextureScaleMode(in, SDL_ScaleModeNearest);
                }
                if (in)
                {
                    const SDL_FRect dst = { side ? v.originX + 255 * v.unit : v.originX, (float)y0, v.unit, (float)h };
                    SDL_RenderCopyF(R, in, nullptr, &dst);
                }
            }
        }
        // The weather's particles beside the screen (Scene::weatherObj): the top screen's
        // sprites, drawn again one screen width to the left and to the right.
        if (scene.weatherObj && (left > 0 || right < outW))
        {
            // Fast cached-RAM pre-scan: avoid locking and zeroing 192 KB of uncached CDRAM
            // when the frame has no weather OBJ sprites (true 100% of indoors & clear outdoors).
            bool hasAnyWeatherObj = false;
#if defined(__vita__) && defined(__ARM_NEON)
            const uint8x16_t pBit80 = vdupq_n_u8(0x80), pBit40 = vdupq_n_u8(0x40), pBit10 = vdupq_n_u8(0x10);
            const uint8x16_t pZero8 = vdupq_n_u8(0);
            for (int y = 0; y < 192 && !hasAnyWeatherObj; y++)
            {
                if (continued[y]) continue;
                const uint8_t* fl = top.flags + y * 256;
                uint8x16_t acc = pZero8;
                for (int x = 0; x < 256; x += 16)
                {
                    const uint8x16_t f = vld1q_u8(fl + x);
                    acc = vorrq_u8(acc, vorrq_u8(vtstq_u8(f, pBit80),
                        vandq_u8(vceqq_u8(vandq_u8(f, pBit40), pZero8), vtstq_u8(f, pBit10))));
                }
                const uint64x2_t a64 = vreinterpretq_u64_u8(acc);
                if (vgetq_lane_u64(a64, 0) | vgetq_lane_u64(a64, 1))
                    hasAnyWeatherObj = true;
            }
#else
            for (int y = 0; y < 192 && !hasAnyWeatherObj; y++)
            {
                if (continued[y]) continue;
                const uint8_t* fl = top.flags + y * 256;
                for (int x = 0; x < 256; x++)
                    if (LayerClass(fl[x]) == LAYER_OBJ) { hasAnyWeatherObj = true; break; }
            }
#endif
            // (Rows where 2D is continued beside the screen are left out.)
            SDL_Texture* w = hasAnyWeatherObj ? Make(WeatherTex, 256, 192, true) : nullptr;
            if (w)
            {
                void* locked = nullptr;
                int pitchBytes = 0;
                const bool useLock = SDL_LockTexture(w, nullptr, &locked, &pitchBytes) == 0 && (pitchBytes & 3) == 0;
                uint32_t* wBase = useLock ? (uint32_t*)locked : Weather;
                const int wStride = useLock ? (pitchBytes >> 2) : 256;
                int minY = 192, maxY = -1;
#if defined(__vita__) && defined(__ARM_NEON)
                const uint8x16_t bit80 = vdupq_n_u8(0x80), bit40 = vdupq_n_u8(0x40), bit10 = vdupq_n_u8(0x10);
                const uint8x16_t zero8 = vdupq_n_u8(0);
                const uint32x4_t zero32 = vdupq_n_u32(0), opaque32 = vdupq_n_u32(0xFF000000u);
                const uint32x4_t rgbMask32 = vdupq_n_u32(0x00FFFFFFu);
#endif
                for (int y = 0; y < 192; y++)
                {
                    uint32_t* row = wBase + (size_t)y * wStride;
                    if (continued[y])
                    {
#if defined(__vita__) && defined(__ARM_NEON)
                        for (int x = 0; x < 256; x += 4) vst1q_u32(row + x, zero32);
#else
                        std::fill(row, row + 256, 0u);
#endif
                        continue;
                    }
                    const uint8_t* fl = top.flags + y * 256;
                    const uint32_t* px = top.pixels + y * 256;
                    bool rowHasObj = false;
#if defined(__vita__) && defined(__ARM_NEON)
                    uint8x16_t anyRowObj = zero8;
                    for (int x = 0; x < 256; x += 16)
                    {
                        const uint8x16_t f = vld1q_u8(fl + x);
                        const uint8x16_t isObj = vorrq_u8(vtstq_u8(f, bit80),
                            vandq_u8(vceqq_u8(vandq_u8(f, bit40), zero8), vtstq_u8(f, bit10)));
                        anyRowObj = vorrq_u8(anyRowObj, isObj);
                        const uint64x2_t o64 = vreinterpretq_u64_u8(isObj);
                        if (!(vgetq_lane_u64(o64, 0) | vgetq_lane_u64(o64, 1)))
                        {
                            for (int k = 0; k < 16; k += 4) vst1q_u32(row + x + k, zero32);
                            continue;
                        }
                        const int16x8_t mlo = vmovl_s8(vreinterpret_s8_u8(vget_low_u8(isObj)));
                        const int16x8_t mhi = vmovl_s8(vreinterpret_s8_u8(vget_high_u8(isObj)));
                        const uint32x4_t m0 = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(mlo)));
                        const uint32x4_t m1 = vreinterpretq_u32_s32(vmovl_s16(vget_high_s16(mlo)));
                        const uint32x4_t m2 = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(mhi)));
                        const uint32x4_t m3 = vreinterpretq_u32_s32(vmovl_s16(vget_high_s16(mhi)));
                        vst1q_u32(row + x, vandq_u32(m0, vorrq_u32(opaque32, vandq_u32(vld1q_u32(px + x), rgbMask32))));
                        vst1q_u32(row + x + 4, vandq_u32(m1, vorrq_u32(opaque32, vandq_u32(vld1q_u32(px + x + 4), rgbMask32))));
                        vst1q_u32(row + x + 8, vandq_u32(m2, vorrq_u32(opaque32, vandq_u32(vld1q_u32(px + x + 8), rgbMask32))));
                        vst1q_u32(row + x + 12, vandq_u32(m3, vorrq_u32(opaque32, vandq_u32(vld1q_u32(px + x + 12), rgbMask32))));
                    }
                    const uint64x2_t r64 = vreinterpretq_u64_u8(anyRowObj);
                    rowHasObj = (vgetq_lane_u64(r64, 0) | vgetq_lane_u64(r64, 1)) != 0;
#else
                    for (int x = 0; x < 256; x++)
                    {
                        const bool obj = LayerClass(fl[x]) == LAYER_OBJ;
                        row[x] = obj ? (0xFF000000u | (px[x] & 0xFFFFFF)) : 0u;
                        rowHasObj |= obj;
                    }
#endif
                    if (rowHasObj)
                    {
                        if (y < minY) minY = y;
                        maxY = y;
                    }
                }
                if (useLock) SDL_UnlockTexture(w);
                else SDL_UpdateTexture(w, nullptr, Weather, 256 * 4);
                if (maxY >= minY)
                {
                    SDL_SetTextureBlendMode(w, SDL_BLENDMODE_BLEND);
                    SDL_SetTextureScaleMode(w, SDL_ScaleModeNearest);
                    for (int side = 0; side < 2; side++)
                    {
                        const SDL_FRect dst = { v.originX + (side ? 256 : -256) * v.unit, (float)y0, 256 * v.unit, (float)h };
                        SDL_RenderCopyF(R, w, nullptr, &dst);
                    }
                }
            }
        }
        (void)outH;
    }

    // The bars beside a 4:3 picture on a wide view (MergedNarrowBars): a colour per row.
    void DrawNarrowBars(const ScreenImage& top, int outW, int outH, const MergedView& v, bool calm)
    {
        uint32_t bars[2][192];
        MergedNarrowBars(top, bars[0], bars[1], calm);
        const int left = (int)v.originX, right = (int)(v.originX + 256 * v.unit);
        const float y0 = v.originY, h = 192 * v.unit;
        for (int side = 0; side < 2; side++)
        {
            SDL_Texture* t = Make(NarrowTex[side], 1, 192, true);
            if (!t) continue;
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(t, SDL_ScaleModeNearest);
            SDL_UpdateTexture(t, nullptr, bars[side], 4);
            const SDL_FRect dst = side == 0 ? SDL_FRect { 0, y0, (float)left, h } : SDL_FRect { (float)right, y0, (float)(outW - right), h };
            if (dst.w > 0) SDL_RenderCopyF(R, t, nullptr, &dst);
        }
        (void)outH;
    }

    // The bars beside a battle: each row's outermost pixel that isn't black (EdgeFillColour),
    // darkening outwards (see Scene::edgeFill). The darkening is baked into a 16-pixel-wide texture per side.
    void DrawEdgeFill(const ScreenImage& top, int outW, const MergedView& v)
    {
        const int left = (int)v.originX, right = (int)(v.originX + 256 * v.unit);
        if (left <= 0) return;
        const int y0 = (int)v.originY, h = (int)(192 * v.unit + 0.5f);
        for (int side = 0; side < 2; side++)
        {
            for (int y = 0; y < 192; y++)
            {
                const uint32_t c = EdgeFillColour(top, y, side);
                for (int x = 0; x < 16; x++)
                {
                    // Column 0 is the outer edge on the left side, the inner one on the right.
                    const int d = side ? x : 15 - x;
                    const uint32_t k = 256 - (256 - EdgeFillOuter) * d / 15;
                    Fill[y * 16 + x] = 0xFF000000 | ((((c >> 16) & 0xFF) * k >> 8) << 16) | ((((c >> 8) & 0xFF) * k >> 8) << 8) | ((c & 0xFF) * k >> 8);
                }
            }
            SDL_Texture* t = Make(FillTex[side], 16, 192, true);
            if (!t) continue;
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);
            SDL_UpdateTexture(t, nullptr, Fill, 16 * 4);
            const SDL_Rect dst = side == 0 ? SDL_Rect { 0, y0, left, h } : SDL_Rect { right, y0, outW - right, h };
            SDL_RenderCopy(R, t, nullptr, &dst);
        }
    }

    // After the screen: its own black outermost columns beside an edge fill take the bar's
    // colour (EdgeFillInset, as MergedCompose does), two columns a side, the rest left clear.
    void DrawEdgeCover(const ScreenImage& top, const MergedView& v)
    {
        const int left = (int)v.originX, right = (int)(v.originX + 256 * v.unit);
        if (left <= 0) return;
        const int y0 = (int)v.originY, h = (int)(192 * v.unit + 0.5f), w = (int)(2 * v.unit + 0.5f);
        for (int side = 0; side < 2; side++)
        {
            bool any = false;
            for (int y = 0; y < 192; y++)
            {
                const int inset = EdgeFillInset(top, y, side);
                const uint32_t c = EdgeFillColour(top, y, side) & 0xFFFFFF;
                for (int x = 0; x < 2; x++)
                {
                    // Column 0 is the screen's column 0 on the left side, its column 254 on the right.
                    const bool on = side ? x >= 2 - inset : x < inset;
                    Cover[y * 2 + x] = on ? 0xFF000000 | c : 0;
                    any |= on;
                }
            }
            if (!any) continue;
            SDL_Texture* t = Make(CoverTex[side], 2, 192, true);
            if (!t) continue;
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(t, SDL_ScaleModeNearest);
            SDL_UpdateTexture(t, nullptr, Cover, 2 * 4);
            const SDL_Rect dst = side == 0 ? SDL_Rect { left, y0, w, h } : SDL_Rect { right - w, y0, w, h };
            SDL_RenderCopy(R, t, nullptr, &dst);
        }
    }

    // A text box widened to the view (Scene::wideBox), over the screen: its rows as WideBoxPixel
    // gives them, one texture from `shift` columns left of the screen to as far right of it.
    void DrawWideBox(const ScreenImage& top, const MergedView& v, int y0, int y1, bool smooth)
    {
        const int shift = WideBoxShift(v.originX, v.unit);
        if (shift <= 0 || y0 < 0 || y1 >= 192 || y1 < y0) return;
        const int w = 256 + 2 * shift, h = y1 - y0 + 1;
        BoxBuf.resize((size_t)w * h);
        for (int y = 0; y < h; y++)
        {
            const WideBoxRow f = WideBoxFill(top, y0 + y);
            for (int x = 0; x < w; x++)
                BoxBuf[(size_t)y * w + x] = 0xFF000000 | WideBoxPixel(top, y0 + y, x - shift, shift, f);
        }
        SDL_Texture* t = Make(BoxTex, w, h, true);
        if (!t) return;
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_NONE);
        SDL_SetTextureScaleMode(t, smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
        SDL_UpdateTexture(t, nullptr, BoxBuf.data(), w * 4);
        const SDL_Rect dst = { (int)(v.originX - shift * v.unit), (int)(v.originY + y0 * v.unit),
                               (int)(w * v.unit + 0.5f), (int)(h * v.unit + 0.5f) };
        SDL_RenderCopy(R, t, nullptr, &dst);
    }

#ifdef __vita__
    __attribute__((noinline))
    void DrawLayeredFgOverlay(const uint32_t* pxSrc, int pxStride, const uint8_t* flags,
                              const uint8_t* objPrio, const uint8_t* battleHpMask,
                              uint8_t bg0Prio, uint8_t fgBgMask, const SDL_Rect& dst,
                              int sx, int sy, int sw, int sh, bool nearest)
    {
        if (!pxSrc || !flags || sw <= 0 || sh <= 0) return;
        const bool checkObj = (objPrio != nullptr);
        const bool checkHp = (battleHpMask != nullptr);
        if (!fgBgMask && !checkObj && !checkHp) return;

        auto isFgPixel = [&](int idx) -> bool {
            if (checkHp)
            {
                const uint8_t hm = battleHpMask[idx];
                if (hm & 2u) return true;
                if (hm & 1u) return false;
            }
            const uint8_t lc = LayerClass(flags[idx]);
            if (lc & fgBgMask) return true;
            return checkObj && lc == LAYER_OBJ && objPrio[idx] <= bg0Prio;
        };

        int visY0 = sh, visY1 = -1;
        uint8_t rowHasFg[256] = {};
#if defined(__ARM_NEON)
        const uint8x16_t vBit7 = vdupq_n_u8(0x80), vBit6 = vdupq_n_u8(0x40), vBit4 = vdupq_n_u8(0x10);
        const uint8x16_t vMaskC0 = vdupq_n_u8(0xC0), vAllFF = vdupq_n_u8(0xFF);
        const uint8x16_t vFgBg = vdupq_n_u8(fgBgMask), vPrio = vdupq_n_u8(bg0Prio);
        const uint8x16_t vTwo = vdupq_n_u8(2), vOne = vdupq_n_u8(1), vZero = vdupq_n_u8(0);
#endif
        for (int y = 0; y < sh; y++)
        {
            const int rowBase = (sy + y) * 256 + sx;
            const uint8_t* frow = flags + rowBase;
            const uint8_t* prow = checkObj ? (objPrio + rowBase) : nullptr;
            const uint8_t* hrow = checkHp ? (battleHpMask + rowBase) : nullptr;
            bool rowAny = false;
            int x = 0;
#if defined(__ARM_NEON)
            for (; x + 16 <= sw; x += 16)
            {
                const uint8x16_t f = vld1q_u8(frow + x);
                const uint8x16_t isObj = vorrq_u8(vtstq_u8(f, vBit7), vbicq_u8(vtstq_u8(f, vBit4), vtstq_u8(f, vBit6)));
                const uint8x16_t is3D = vceqq_u8(vandq_u8(f, vMaskC0), vBit6);
                const uint8x16_t isBg = vbicq_u8(vbicq_u8(vAllFF, isObj), is3D);
                uint8x16_t fg = fgBgMask ? vandq_u8(isBg, vtstq_u8(f, vFgBg)) : vZero;
                if (checkObj)
                    fg = vorrq_u8(fg, vandq_u8(isObj, vcleq_u8(vld1q_u8(prow + x), vPrio)));
                if (checkHp)
                {
                    const uint8x16_t hm = vld1q_u8(hrow + x);
                    fg = vbicq_u8(fg, vtstq_u8(hm, vOne));
                    fg = vorrq_u8(fg, vtstq_u8(hm, vTwo));
                }
                const uint64x2_t fg64 = vreinterpretq_u64_u8(fg);
                if ((vgetq_lane_u64(fg64, 0) | vgetq_lane_u64(fg64, 1)) != 0)
                {
                    rowAny = true;
                    break;
                }
            }
#endif
            for (; x < sw && !rowAny; x++)
                if (isFgPixel(rowBase + x)) rowAny = true;
            if (rowAny)
            {
                if (y < 256) rowHasFg[y] = 1;
                if (y < visY0) visY0 = y;
                visY1 = y;
            }
        }
        if (visY1 < visY0) return;

        // Pass 28: Split foreground rows into up to 4 disjoint Y-bands (coalescing gaps <= 4 rows)
        // so Battle HP bars (top) and dialogue box (bottom) do NOT lock/zero/upload/blend ~90 empty
        // transparent middle rows in CDRAM & SGX543MP4+ every animated frame (-55..65% traffic!).
        struct YBand { int y0, y1; };
        YBand bands[4];
        int numBands = 0;
        {
            int cur0 = -1, cur1 = -1;
            for (int y = visY0; y <= visY1; y++)
            {
                if (y < 256 && !rowHasFg[y]) continue;
                if (cur0 < 0)
                {
                    cur0 = cur1 = y;
                }
                else if (y - cur1 <= 5)
                {
                    cur1 = y;
                }
                else if (numBands < 3)
                {
                    bands[numBands++] = { cur0, cur1 };
                    cur0 = cur1 = y;
                }
                else
                {
                    cur1 = y;
                }
            }
            if (cur0 >= 0) bands[numBands++] = { cur0, cur1 };
        }
        if (!nearest)
        {
            for (int b = 0; b < numBands; b++)
            {
                bands[b].y0 = std::max(0, bands[b].y0 - 1);
                bands[b].y1 = std::min(sh - 1, bands[b].y1 + 1);
            }
            int merged = 0;
            for (int b = 0; b < numBands; b++)
            {
                if (merged > 0 && bands[b].y0 <= bands[merged - 1].y1 + 1)
                    bands[merged - 1].y1 = std::max(bands[merged - 1].y1, bands[b].y1);
                else
                    bands[merged++] = bands[b];
            }
            numBands = merged;
        }

        uint64_t sig = 0xcbf29ce484222325ull;
        auto mix = [&](uint64_t x) { sig ^= x; sig *= 0x100000001b3ull; };
        mix(((uint64_t)(uint32_t)sw << 32) | (uint32_t)sh);
        mix(((uint64_t)(uint32_t)visY0 << 32) | (uint32_t)visY1);
        mix(((uint64_t)bg0Prio << 8) | fgBgMask | (nearest ? 0x10000ull : 0ull) | (checkHp ? 0x20000ull : 0ull));
        // Only hash rows that actually contain foreground pixels (skips empty middle rows in battles).
        for (int b = 0; b < numBands; b++)
        {
            mix(((uint64_t)(uint32_t)bands[b].y0 << 32) | (uint32_t)bands[b].y1);
            for (int y = bands[b].y0; y <= bands[b].y1; y++)
            {
                if (y < 256 && !rowHasFg[y]) { mix((uint64_t)(uint32_t)y ^ 0xA5A5u); continue; }
                const int rowBase = (sy + y) * 256 + sx;
                sig = HashWords32(pxSrc + (size_t)(sy + y) * pxStride + sx, sw, sig);
                if (((uintptr_t)(flags + rowBase) & 3u) == 0 && (sw & 3) == 0)
                {
                    sig = HashWords32(reinterpret_cast<const uint32_t*>(flags + rowBase), sw >> 2, sig);
                    if (checkObj) sig = HashWords32(reinterpret_cast<const uint32_t*>(objPrio + rowBase), sw >> 2, sig);
                    if (checkHp) sig = HashWords32(reinterpret_cast<const uint32_t*>(battleHpMask + rowBase), sw >> 2, sig);
                }
                else
                {
                    for (int x = 0; x < sw; x++) mix((uint64_t)flags[rowBase + x]);
                }
            }
        }

        SDL_Texture* tex = (LayeredFgTex.hasSig && LayeredFgTex.w == sw && LayeredFgTex.h == sh &&
                            LayeredFgTex.sig == sig && LayeredFgTex.slots[LayeredFgTex.cur])
            ? LayeredFgTex.slots[LayeredFgTex.cur] : nullptr;
        if (!tex)
        {
            tex = Make(LayeredFgTex, sw, sh, true);
            if (!tex) return;
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(tex, nearest ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
            LayeredFgTex.hasSig = true;
            LayeredFgTex.sig = sig;
#if defined(__ARM_NEON)
            const uint32x4_t vOpaque = vdupq_n_u32(0xFF000000u);
#endif
            for (int b = 0; b < numBands; b++)
            {
                const int bandY0 = bands[b].y0;
                const int bandY1 = bands[b].y1;
                const int bandH = bandY1 - bandY0 + 1;
                SDL_Rect upd = { 0, bandY0, sw, bandH };
                void* locked = nullptr;
                int pitchBytes = 0;
                const bool didLock = (SDL_LockTexture(tex, &upd, &locked, &pitchBytes) == 0 && (pitchBytes & 3) == 0);
                uint32_t* outBase = nullptr;
                int outStride = sw;
                if (didLock)
                {
                    outBase = (uint32_t*)locked;
                    outStride = pitchBytes >> 2;
                }
                else
                {
                    LayeredFgBuf.resize((size_t)sw * bandH);
                    outBase = LayeredFgBuf.data();
                }
                for (int y = bandY0; y <= bandY1; y++)
                {
                    uint32_t* dstRow = outBase + (size_t)(y - bandY0) * outStride;
                    if (y < 256 && !rowHasFg[y])
                    {
                        memset(dstRow, 0, (size_t)sw * 4u);
                        continue;
                    }
                    const int rowBase = (sy + y) * 256 + sx;
                    const uint32_t* pr = pxSrc + (size_t)(sy + y) * pxStride + sx;
                    int x = 0;
#if defined(__ARM_NEON)
                    const uint8_t* frow = flags + rowBase;
                    const uint8_t* prow = checkObj ? (objPrio + rowBase) : nullptr;
                    const uint8_t* hrow = checkHp ? (battleHpMask + rowBase) : nullptr;
                    for (; x + 16 <= sw; x += 16)
                    {
                        const uint8x16_t f = vld1q_u8(frow + x);
                        const uint8x16_t isObj = vorrq_u8(vtstq_u8(f, vBit7), vbicq_u8(vtstq_u8(f, vBit4), vtstq_u8(f, vBit6)));
                        const uint8x16_t is3D = vceqq_u8(vandq_u8(f, vMaskC0), vBit6);
                        const uint8x16_t isBg = vbicq_u8(vbicq_u8(vAllFF, isObj), is3D);
                        uint8x16_t fg = fgBgMask ? vandq_u8(isBg, vtstq_u8(f, vFgBg)) : vZero;
                        if (checkObj)
                            fg = vorrq_u8(fg, vandq_u8(isObj, vcleq_u8(vld1q_u8(prow + x), vPrio)));
                        if (checkHp)
                        {
                            const uint8x16_t hm = vld1q_u8(hrow + x);
                            fg = vbicq_u8(fg, vtstq_u8(hm, vOne));
                            fg = vorrq_u8(fg, vtstq_u8(hm, vTwo));
                        }
                        const int8x16_t sfg = vreinterpretq_s8_u8(fg);
                        const int16x8_t lo16 = vmovl_s8(vget_low_s8(sfg));
                        const int16x8_t hi16 = vmovl_s8(vget_high_s8(sfg));
                        const uint32x4_t m0 = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(lo16)));
                        const uint32x4_t m1 = vreinterpretq_u32_s32(vmovl_s16(vget_high_s16(lo16)));
                        const uint32x4_t m2 = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(hi16)));
                        const uint32x4_t m3 = vreinterpretq_u32_s32(vmovl_s16(vget_high_s16(hi16)));
                        vst1q_u32(dstRow + x,      vandq_u32(vorrq_u32(vld1q_u32(pr + x),      vOpaque), m0));
                        vst1q_u32(dstRow + x + 4,  vandq_u32(vorrq_u32(vld1q_u32(pr + x + 4),  vOpaque), m1));
                        vst1q_u32(dstRow + x + 8,  vandq_u32(vorrq_u32(vld1q_u32(pr + x + 8),  vOpaque), m2));
                        vst1q_u32(dstRow + x + 12, vandq_u32(vorrq_u32(vld1q_u32(pr + x + 12), vOpaque), m3));
                    }
#endif
                    for (; x < sw; x++)
                        dstRow[x] = isFgPixel(rowBase + x) ? (pr[x] | 0xFF000000u) : 0u;
                }
                if (didLock)
                    SDL_UnlockTexture(tex);
                else
                    SDL_UpdateTexture(tex, &upd, LayeredFgBuf.data(), sw * 4);
            }
        }
        else
        {
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(tex, nearest ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
        }

        const float scaleY = (float)dst.h / (float)sh;
        for (int b = 0; b < numBands; b++)
        {
            const int bandY0 = bands[b].y0;
            const int bandY1 = bands[b].y1;
            const int bandH = bandY1 - bandY0 + 1;
            const SDL_Rect srect = { 0, bandY0, sw, bandH };
            const int dy0 = (int)std::lround(bandY0 * scaleY);
            const int dy1 = (int)std::lround((bandY1 + 1) * scaleY);
            const SDL_Rect drect = { dst.x, dst.y + dy0, dst.w, std::max(1, dy1 - dy0) };
            SDL_RenderCopy(R, tex, &srect, &drect);
        }
    }
#endif

public:
    // Time spent handing the widescreen picture to the renderer (for the frontend's timing line).
    double WideUploadMs = 0;
    unsigned WideUploads = 0;
    // (For SSR_EMU_PROF: the pieces' signatures, the piece under the world, the other pieces
    // that were uploaded, and how many were.)
    double SignatureMs = 0, UnderWorldMs = 0, UploadMs = 0;
    unsigned Uploads = 0;

private:
    SDL_Renderer* R;
    SDL_BlendMode Premultiplied;
    bool PremulSupported = true;
    std::vector<Tex> Slots;
    std::vector<bool> CachedPremul; // (each slot's last blend mode, for a texture not uploaded again)
    Tex WideTex, EdgeTex[2], EdgeInTex[2], FillTex[2], CoverTex[2], NarrowTex[2], WeatherTex;
    std::vector<uint32_t> WidePlacedShadow;
    int WidePlacedW = 0, WidePlacedH = 0;
    uint64_t WideSlotDirty[Tex::kRing][3] = {};
    uint32_t Fill[16 * 192];
    uint32_t Cover[2 * 192];
    Tex BoxTex;
    std::vector<uint32_t> BoxBuf;
    Tex LayeredFgTex;
    std::vector<uint32_t> LayeredFgBuf;
    std::vector<SDL_Rect> Spans;
    std::vector<uint32_t> Buf, WideFilled;
    struct UniquePiece
    {
        uint64_t sig;
        int screen, sx, sy, sw, sh, cutX, cutY;
        uint8_t drop, alpha;
        bool crisp, overWorld, spriteKey, premul;
        uint32_t keys[4];
        int keyTol, keyRing, dropSC;
        SDL_Texture* tex;
        bool plain;
    };
    std::vector<UniquePiece> FrameUnique;
    uint32_t Edge[16 * 192];
    uint32_t EdgeIn[192]; // the screen's own outermost column, where a row is continued from the next one in
    uint32_t Weather[256 * 192];
    SDL_BlendMode EdgeMode = SDL_BLENDMODE_INVALID;
    bool EdgeCustomFailed = false;
};
