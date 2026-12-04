// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 ssrecomp / FullDex / PS Vita port contributors.
// PS Vita SGX543MP4+ hardware 3D renderer for ssrecomp widescreen view (via vitaGL / GLES2).
// Zero glReadPixels() stalls: builds batched triangle lists on emulator thread (Core 0/1),
// uploads only dirty decoded DS textures and renders directly into the 960x544 backbuffer
// on the display thread (Core 2) before SDL2 2D HUD composition.
#pragma once
#include "types.h"

namespace melonDS
{
class GPU;
struct Polygon;

namespace VitaGLWide
{
// Enable/disable hardware VitaGL 3D path (called from frontend after verifying opengles2 renderer).
void SetEnabled(bool enabled);
bool IsEnabled();
void PrewarmGL();

// Track dirty 512-byte VRAM texture/palette blocks (called from WideAccess::Draw on emulator thread).
void NoteTexChanges(const u64* texBlocks16, const u64* palBlocks4);
bool HasDirtyTex();

// Snapshot of GPU3D render registers + flat VRAM pointers for async Core 1 BuildSceneRegs().
struct RenderRegs
{
    u32 RenderDispCnt = 0;
    u32 RenderAlphaRef = 0;
    u32 RenderClearAttr1 = 0;
    u32 RenderClearAttr2 = 0;
    u32 RenderFogColor = 0;
    u32 RenderFogOffset = 0;
    u32 RenderFogShift = 0;
    u8 RenderFogDensityTable[34] = {};
    u16 RenderToonTable[32] = {};
    const u8* TexMem = nullptr;
    const u8* PalMem = nullptr;
};

// Snapshot render registers from gpu on Core 0 before handing off to Core 3 worker.
void CaptureRenderRegs(const GPU& gpu, RenderRegs& out);

// Hints from WideAccess::Replay/ExtendToEdges for fast BuildSceneRegs exact-clip path.
void SetReplayHints(bool allFullViewport, bool anyExtended);

// Build batched vertex/draw scene from snapshotted regs (safe to run asynchronously on Core 3!).
bool BuildSceneRegs(const RenderRegs& regs, Polygon* const* list, u32 count, int w, int h);

struct RawPairingView
{
    const s32* Partner = nullptr;
    u32 Matched = 0;
};

// Direct RawPolygon -> VitaGL scene builder (bypasses DS SubmitPolygon/Replay 100% on Vita!).
// rawCur/rawPrev point to GPU3D::RawPolygon arrays.
bool BuildSceneFromRaw(const RenderRegs& regs,
                       const void* rawCur, u32 curCount,
                       const void* rawPrev, u32 prevCount,
                       const RawPairingView* pairing, bool interpolate,
                       s64 xnum, s64 xden, u32 flushAttrs, int w, int h);

// Build batched vertex/draw scene for a widescreen 3D frame on the emulator thread (no GL calls!).
// Queues the built scene into the pending slot; call Publish() on the next frame (matching WideAccess::Publish).
bool BuildScene(const GPU& gpu, Polygon* const* list, u32 count, int w, int h);

// Promote the latest pending scene to the front display slot (keeps exact 1-frame sync with 2D HUD).
void Publish();

// Check whether a hardware 3D scene is ready for the display thread.
bool HasScene();
u64 FrontSerial();

// Render the latest hardware 3D scene directly into the currently bound vitaGL backbuffer
// inside viewport (vx, vy, vw, vh) of a (outW x outH) top-down screen, applying brightness fadeK (0..1).
// Optional clip rect (clipX, clipY, clipW, clipH) restricts the scissor box for cropped DS screens.
// preserveBg=true preserves the underlying 2D background (e.g. Battle/Bag BG3) when 3D ClearAlpha == 0
// and alpha-blends translucent 3D directly over it.
// Restores all GL state modified so SDL2's opengles2 batcher continues seamlessly.
// Returns false if shader initialization failed (caller should fall back to software).
bool RenderScene(int vx, int vy, int vw, int vh, int outW, int outH, float fadeK, u64 targetSerial = 0,
                 int clipX = -1, int clipY = -1, int clipW = -1, int clipH = -1, bool preserveBg = false,
                 float whiteK = 0.0f);

// Clear cached GL textures/programs/VBOs on shutdown (must be called on display thread).
void ShutdownGL();
// Clear CPU scene buffers on reset/shutdown.
void Reset();
} // namespace VitaGLWide
} // namespace melonDS
