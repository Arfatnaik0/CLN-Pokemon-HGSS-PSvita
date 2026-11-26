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

#include "SsrProf.h" // ssrecomp
extern bool rc_wide_render_skip; // ssrecomp: GPU.cpp
extern bool rc_wide_replaces_ds3d; // PS Vita: GPU.cpp
extern bool rc_top_hidden_skip_3d; // PS Vita: GPU.cpp
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <thread>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#else
#include <mutex>
#include <condition_variable>
#endif
#include "SsrThreads.h"
#include "NDS.h"
#include "GPU.h"
#include "FIFO.h"
#include "GPU3D_Soft.h"
#include "Platform.h"
#include "GPU3D.h"

#include "GPU3D_Wide.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

extern "C" {
// Exported for Track A ARMv7 ASM fast paths (zero GPU3D struct layout changes):
// rc_async_g3d_active: bit 0 = async Core 1 geom worker active, bit 1 = GeometryEnabled
// rc_async_g3d_fast_gxstat: cached 32-bit GXSTAT when async active & !PendingTest, else 0xFFFFFFFFu
melonDS::u32 rc_async_g3d_active = 0;
melonDS::u32 rc_async_g3d_irqmode = 0;
melonDS::u32 rc_async_g3d_fast_gxstat = 0xFFFFFFFFu;
}

namespace melonDS
{

// ssrecomp: implemented in GPU3D_Wide.cpp.
void WideWait();
// How many polygons and vertices SubmitPolygon accepts. The hardware's limits, except while
// the frame is submitted again for the widescreen picture, which shows more of the scene.
void WideOnFlush(GPU3D& g, bool interpolate);
bool WideListsOnHelper();
void WideJoinLists(bool showingInterp);
bool WideReplayPaired(GPU3D& g, Vertex* vram, Polygon* pram, Polygon** list, u32& numPolys, u32& matched, size_t& frameSize);
void WideOnRender(GPU& gpu, bool showingInterp);
void WideGpuSendJoin(int slot);
void WideWaitForTextures();
void WideReplay(GPU3D& g, bool interpolate, Vertex* vram, Polygon* pram, Polygon** list,
    u32& numPolys, u32& matched);

// Pass 25: Thread-local fast Replay mode for SGX543MP4+ hardware 3D (zero GPU3D struct layout change).
static thread_local bool g_vitaGLFastReplay = false;
void SetVitaGLFastReplay(bool on) noexcept { g_vitaGLFastReplay = on; }

using Platform::Log;
using Platform::LogLevel;

static inline u64 MulHi64(u64 a, u64 b) noexcept
{
#ifdef __SIZEOF_INT128__
    return (u64)(((__uint128_t)a * b) >> 64);
#else
    u32 a0 = (u32)a;
    u32 a1 = (u32)(a >> 32);
    u32 b0 = (u32)b;
    u32 b1 = (u32)(b >> 32);
    u64 p00 = (u64)a0 * b0;
    u64 p01 = (u64)a0 * b1;
    u64 p10 = (u64)a1 * b0;
    u64 p11 = (u64)a1 * b1;
    u64 mid = (p00 >> 32) + (u32)p01 + (u32)p10;
    return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
}

static inline s64 FastDivS64ByConstU32(s64 num, s32 den, u32 den_abs, u64 recip) noexcept
{
    u64 anum = (num < 0) ? (0ULL - (u64)num) : (u64)num;
    u64 q = MulHi64(anum, recip);
    u64 rem = anum - q * (u64)den_abs;
    if (rem >= den_abs) q++;
    return ((num ^ (s64)den) < 0) ? -(s64)q : (s64)q;
}

static inline s64 FastDivS64ByInvDouble(s64 num, s32 den, u32 den_abs, double invDen) noexcept
{
    const u64 anum = (num < 0) ? (0ULL - (u64)num) : (u64)num;
    if (__builtin_expect(anum < ((u64)den_abs << 31), 1))
    {
        // Quotient fits in u32: single 1-cycle VFP vcvt.u32.f64 (zero __aeabi_d2ulz software calls!)
        const double da = (double)(u32)(anum >> 32) * 4294967296.0 + (double)(u32)anum;
        u32 q = (u32)(da * invDen);
        const u64 p = (u64)q * (u64)den_abs;
        if (p > anum) q--;
        else if (anum - p >= (u64)den_abs) q++;
        return ((num ^ (s64)den) < 0) ? -(s64)q : (s64)q;
    }
    if (__builtin_expect(anum < (1ULL << 52), 1))
    {
        const double da = (double)(u32)(anum >> 32) * 4294967296.0 + (double)(u32)anum;
        u64 q = (u64)(da * invDen);
        const u64 p = q * (u64)den_abs;
        if (p > anum) q--;
        else if (anum - p >= (u64)den_abs) q++;
        return ((num ^ (s64)den) < 0) ? -(s64)q : (s64)q;
    }
    return num / (s64)den;
}

static inline double FastRecipDouble(u32 den) noexcept
{
    double inv;
#if defined(__vita__) || (defined(__ARM_FP) && (__ARM_FP & 8))
    __asm__("vdiv.f64 %P0, %P1, %P2" : "=w"(inv) : "w"(1.0), "w"((double)den));
#else
    inv = 1.0 / (double)den;
#endif
    return inv;
}

// Geometry runs on the emulation and widescreen replay threads. Each keeps
// its own small table of exact reciprocals; model coordinates repeat often.
struct ViewportCache
{
    struct Projection {
        s32 x, y;
        u32 w, viewportX, viewportY;
        s32 screen[2], hires[2];
        double invW;
        bool hasHires;
    } projected[256]{};
    struct Reciprocal { u32 den; double inv; } reciprocals[128]{};
    struct Depth { u32 w; s32 z, result; } depths[128]{};


    double ReciprocalOf(u32 den) noexcept
    {
        auto& entry = reciprocals[(den * 0x9e3779b1u) >> 25];
        if (entry.den != den)
            entry = {den, FastRecipDouble(den)};
        return entry.inv;
    }
};

// VitaSDK resolves thread-local addresses through a runtime call. Hide that
// lookup from the vertex loops so they share one lookup per polygon.
[[gnu::noinline]] static ViewportCache& GetViewportCache() noexcept
{
    static thread_local ViewportCache cache;
    return cache;
}

static inline void FastDivU32Pair(u32 numX, u32 numY, u32 den, double inv, u32& outX, u32& outY) noexcept
{
    u32 qx = (u32)((double)numX * inv);
    u64 px = (u64)qx * den;
    if (px > numX) qx--;
    else if (numX - px >= den) qx++;

    u32 qy = (u32)((double)numY * inv);
    u64 py = (u64)qy * den;
    if (py > numY) qy--;
    else if (numY - py >= den) qy++;

    outX = qx;
    outY = qy;
}

static inline s32 FastFinalZByInv(s32 posZ, u32 denW, double invW) noexcept
{
    bool neg = (posZ < 0);
    u64 anum = (u64)(neg ? -(s64)posZ : (s64)posZ) * 0x4000ULL;
    if (anum >= 0x4001ULL * (u64)denW)
        return neg ? 0 : 0xFFFFFF;
    double da = (double)(u32)(anum >> 32) * 4294967296.0 + (double)(u32)anum;
    u32 q = (u32)(da * invW);
    u64 p = (u64)q * (u64)denW;
    if (p > anum) q--;
    else if (anum - p >= (u64)denW) q++;
    s32 sq = neg ? -(s32)q : (s32)q;
    s32 z = (sq + 0x3FFF) * 0x200;
    if (z < 0) z = 0;
    else if (z > 0xFFFFFF) z = 0xFFFFFF;
    return z;
}

// 3D engine notes
//
// vertex/polygon RAM is filled when a complete polygon is defined, after it's been culled and clipped
// 04000604 reads from bank used by renderer
// bank used by renderer is emptied at scanline ~192
// banks are swapped at scanline ~194
// TODO: needs more investigation. it's weird.
//
// clipping rules:
// * if a shared vertex in a strip is clipped, affected polygons are converted into single polygons
//   strip is resumed at the first eligible polygon
//
// clipping exhibits oddities on the real thing. bad precision? fancy algorithm? TODO: investigate.
//
// vertex color precision:
// * vertex colors are kept at 5-bit during clipping. makes for shitty results.
// * vertex colors are converted to 9-bit before drawing, as such:
//   if (x > 0) x = (x << 4) + 0xF
//   the added bias affects interpolation.
//
// depth buffer:
// Z-buffering mode: val = ((Z * 0x800 * 0x1000) / W) + 0x7FFEFF (nope, wrong. TODO update)
// W-buffering mode: val = W
//
// formula for clear depth: (GBAtek is wrong there)
// clearZ = (val * 0x200) + 0x1FF;
//
// alpha is 5-bit
//
// matrix push/pop on the position matrix are always applied to the vector matrix too, even in position-only mode
// store/restore too, probably (TODO: confirm)
// (the idea is that each position matrix has an associated vector matrix)
//
// TODO: check if translate works on the vector matrix? seems pointless
//
// viewport Y coordinates are upside-down
//
// several registers are latched upon VBlank, the renderer uses the latched registers
// latched registers include:
// DISP3DCNT
// alpha test ref value
// fog color, offset, density table
// toon table
// edge table
// clear attributes
//
// TODO: check how DISP_1DOT_DEPTH works and whether it's latched
//
// TODO: emulate GPU hanging
// * when calling BEGIN with an incomplete polygon defined
// * probably same with BOXTEST
// * when sending vertices immediately after a BOXTEST
//
// TODO: test results should probably not be presented immediately, even if we set the busy flag


// command execution notes
//
// timings given by GBAtek are for individual commands
// actual display lists have different timing characteristics
// * vertex pipeline: individual vertex commands are able to execute in parallel
//   with certain other commands
// * similarly, the normal command can execute in parallel with a subsequent vertex
// * polygon pipeline: each vertex which completes a polygon takes longer to run
//   and imposes rules on when further vertex commands can run
//   (one every 9-cycle time slot during polygon setup)
//   polygon setup time is 27 cycles for a triangle and 36 for a quad
//   except: only one time slot is taken if the polygon is rejected by culling/clipping
// * additionally, some commands (BEGIN, LIGHT_VECTOR, BOXTEST) stall the polygon pipeline


const u8 CmdNumParams[256] =
{
    // 0x00
    0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x10
    1, 0, 1, 1, 1, 0, 16, 12, 16, 12, 9, 3, 3,
    0, 0, 0,
    // 0x20
    1, 1, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1,
    0, 0, 0, 0,
    // 0x30
    1, 1, 1, 1, 32,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x40
    1, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x50
    1,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x60
    1,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x70
    3, 2, 1,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x80+
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

GPU3D* GPU3D::AsyncGeomOwner = nullptr;

// Multi-core async GPU3D geometry engine: Core 0 enqueues raw GXFIFO words and direct
// command port writes into a 64K-entry lock-free SPSC ring buffer (~0.02 ms/frame) while
// a dedicated Core 1 worker executes vertex/matrix/lighting geometry in parallel with ARM9.
// All state lives outside GPU3D so sizeof(GPU3D) and ARMv5/NDS ASM offsets stay unchanged.
struct AsyncGeomState
{
    static constexpr u32 kRingSize = 65536u;
    static constexpr u32 kRingMask = kRingSize - 1u;

    static constexpr u16 kTagFifoWord = 0u;
    static constexpr u16 kTagDirectNop = 0x100u;
    static constexpr u16 kTagGxStatReset = 0x200u;

    u32 Val[kRingSize];
    u16 Tag[kRingSize];

    alignas(64) std::atomic<u32> WriteIdx{0};
    alignas(64) std::atomic<u32> ReadIdx{0};
    alignas(64) std::atomic<bool> WorkerSleeping{false};
    std::atomic<bool> SyncWanted{false};
    std::atomic<bool> OverflowFlag{false};
    std::atomic<bool> Quit{false};

    // Core-0-only shadow GXFIFO parser state (detects BOX/POS/VEC tests without touching Core 1)
    u32 ShadowNumCmd = 0;
    u32 ShadowCurCmd = 0;
    u32 ShadowParamCnt = 0;
    u32 ShadowTotalParams = 0;
    u32 ShadowGXStatLow16 = 0;
    u32 ShadowMtxMode = 0;
    u32 ShadowPosSp = 0;
    u32 ShadowProjSp = 0;
    u32 ShadowTexSp = 0;
    bool PendingTest = false;
    bool PendingPushPop = false;
    u32 UnwokenWrites = 0;

    // Core-1-only unbounded overflow buffer behind CmdStallQueue (zero GPU3D struct layout change)
    std::deque<GPU3D::CmdFIFOEntry> StallOverflow;

    void DrainStall(GPU3D& g) noexcept
    {
        auto pushDirect = [&](const GPU3D::CmdFIFOEntry& entry) noexcept {
            if (g.CmdFIFO.IsEmpty() && !g.CmdPIPE.IsFull())
                g.CmdPIPE.WriteUnchecked(entry);
            else
                g.CmdFIFO.WriteUnchecked(entry);
            g.GXStat |= (1u << 27);
            if (__builtin_expect((u32)(entry.Command - 0x11u) <= 1u, 0))
            {
                g.GXStat |= (1u << 14);
                g.NumPushPopCommands++;
            }
            else if (__builtin_expect((u32)(entry.Command - 0x70u) <= 2u, 0))
            {
                g.GXStat |= (1u << 0);
                g.NumTestCommands++;
            }
        };
        while (!g.CmdStallQueue.IsEmpty() && !g.CmdFIFO.IsFull())
            pushDirect(g.CmdStallQueue.Read());
        while (g.CmdStallQueue.IsEmpty() && !StallOverflow.empty() && !g.CmdFIFO.IsFull())
        {
            pushDirect(StallOverflow.front());
            StallOverflow.pop_front();
        }
    }

    inline void RefreshFastGXStat() noexcept
    {
        if ((rc_async_g3d_active & 1u) != 0 && !PendingTest)
        {
            rc_async_g3d_fast_gxstat = ShadowGXStatLow16 |
                                       ((ShadowPosSp & 0x1Fu) << 8) |
                                       ((ShadowProjSp & 0x1u) << 13) |
                                       rc_async_g3d_irqmode | (1u << 25) | (1u << 26);
        }
        else
        {
            rc_async_g3d_fast_gxstat = 0xFFFFFFFFu;
        }
    }

    GPU3D* Owner = nullptr;
    std::thread Worker;

#ifdef __vita__
    SceUID WakeFlag = -1;
    SceUID SyncFlag = -1;
#else
    std::mutex Mtx;
    std::condition_variable WakeCV;
    std::condition_variable SyncCV;
    bool SyncSignaled = false;
#endif

    static bool Wanted() noexcept
    {
        static const bool enabled = []() {
            const char* env = getenv("SSR_ASYNC_G3D");
#ifdef __vita__
            return !(env && env[0] == '0');
#else
            return env && env[0] == '1';
#endif
        }();
        return enabled;
    }

    void WakeWorker(bool force) noexcept
    {
        if (!force && !WorkerSleeping.load(std::memory_order_seq_cst))
            return;
#ifdef __vita__
        if (WakeFlag >= 0) sceKernelSetEventFlag(WakeFlag, 1u);
#else
        {
            std::lock_guard<std::mutex> lk(Mtx);
        }
        WakeCV.notify_one();
#endif
    }

    void WaitWake() noexcept
    {
#ifdef __vita__
        unsigned bits = 0;
        sceKernelWaitEventFlag(WakeFlag, 1u, SCE_EVENT_WAITAND | SCE_EVENT_WAITCLEAR, &bits, nullptr);
#else
        std::unique_lock<std::mutex> lk(Mtx);
        WakeCV.wait(lk, [this]() {
            return WriteIdx.load(std::memory_order_acquire) != ReadIdx.load(std::memory_order_relaxed) ||
                   SyncWanted.load(std::memory_order_acquire) ||
                   Quit.load(std::memory_order_acquire);
        });
#endif
    }

    void SignalSyncDone() noexcept
    {
#ifdef __vita__
        if (SyncFlag >= 0) sceKernelSetEventFlag(SyncFlag, 1u);
#else
        {
            std::lock_guard<std::mutex> lk(Mtx);
            SyncSignaled = true;
        }
        SyncCV.notify_one();
#endif
    }

    void Start(GPU3D* owner) noexcept
    {
        if (Owner == owner) return;
        if (Owner != nullptr) Stop(Owner);

        WriteIdx.store(0, std::memory_order_relaxed);
        ReadIdx.store(0, std::memory_order_relaxed);
        WorkerSleeping.store(false, std::memory_order_relaxed);
        SyncWanted.store(false, std::memory_order_relaxed);
        OverflowFlag.store(false, std::memory_order_relaxed);
        Quit.store(false, std::memory_order_relaxed);
        ShadowNumCmd = owner->NumCommands;
        ShadowCurCmd = owner->CurCommand;
        ShadowParamCnt = owner->ParamCount;
        ShadowTotalParams = owner->TotalParams;
        rc_async_g3d_irqmode = owner->GXStat & 0xC0000000u;
        ShadowGXStatLow16 = (owner->GXStat & 0x8002u);
        ShadowMtxMode = owner->MatrixMode & 3u;
        ShadowPosSp = owner->PosMatrixStackPointer & 0x3Fu;
        ShadowProjSp = owner->ProjMatrixStackPointer & 0x1u;
        ShadowTexSp = owner->TexMatrixStackPointer & 0x1u;
        PendingTest = (owner->NumTestCommands != 0);
        PendingPushPop = false;
        UnwokenWrites = 0;
        StallOverflow.clear();

#ifdef __vita__
        WakeFlag = sceKernelCreateEventFlag("hg-g3d-wake", SCE_EVENT_WAITMULTIPLE, 0, nullptr);
        SyncFlag = sceKernelCreateEventFlag("hg-g3d-sync", SCE_EVENT_WAITMULTIPLE, 0, nullptr);
        if (WakeFlag < 0 || SyncFlag < 0)
        {
            if (WakeFlag >= 0) { sceKernelDeleteEventFlag(WakeFlag); WakeFlag = -1; }
            if (SyncFlag >= 0) { sceKernelDeleteEventFlag(SyncFlag); SyncFlag = -1; }
            return;
        }
#else
        SyncSignaled = false;
#endif
        Owner = owner;
        GPU3D::AsyncGeomOwner = owner;
        rc_async_g3d_active = 1u | (owner->GeometryEnabled ? 2u : 0u);
        RefreshFastGXStat();
        Worker = std::thread([this, owner]() { WorkerMain(owner); });
    }

    void Stop(GPU3D* owner) noexcept
    {
        if (Owner != owner) return;
        Sync();
        Quit.store(true, std::memory_order_seq_cst);
        WakeWorker(true);
        if (Worker.joinable()) Worker.join();
#ifdef __vita__
        if (WakeFlag >= 0) { sceKernelDeleteEventFlag(WakeFlag); WakeFlag = -1; }
        if (SyncFlag >= 0) { sceKernelDeleteEventFlag(SyncFlag); SyncFlag = -1; }
#endif
        StallOverflow.clear();
        rc_async_g3d_active = 0u;
        rc_async_g3d_fast_gxstat = 0xFFFFFFFFu;
        GPU3D::AsyncGeomOwner = nullptr;
        Owner = nullptr;
    }

    void Sync() noexcept
    {
        if (!Owner) return;
#ifdef __vita__
        if (ReadIdx.load(std::memory_order_acquire) != WriteIdx.load(std::memory_order_relaxed))
        {
            sceKernelClearEventFlag(SyncFlag, ~1u);
            SyncWanted.store(true, std::memory_order_seq_cst);
            WakeWorker(true);
            unsigned bits = 0;
            sceKernelWaitEventFlag(SyncFlag, 1u, SCE_EVENT_WAITAND, &bits, nullptr);
        }
#else
        if (ReadIdx.load(std::memory_order_acquire) != WriteIdx.load(std::memory_order_relaxed))
        {
            {
                std::lock_guard<std::mutex> lk(Mtx);
                SyncSignaled = false;
            }
            SyncWanted.store(true, std::memory_order_seq_cst);
            WakeWorker(true);
            std::unique_lock<std::mutex> lk(Mtx);
            SyncCV.wait(lk, [this]() { return SyncSignaled; });
        }
#endif
        UnwokenWrites = 0;
    }

    void EnsureSpace(u32 needed) noexcept
    {
        const u32 w = WriteIdx.load(std::memory_order_relaxed);
        if (__builtin_expect((w - ReadIdx.load(std::memory_order_acquire)) + needed < kRingSize - 16u, 1))
            return;
        WakeWorker(true);
        while ((w - ReadIdx.load(std::memory_order_acquire)) + needed >= kRingSize - 16u)
        {
            WakeWorker(true);
            std::this_thread::yield();
        }
    }

    inline void PushOne(u16 tag, u32 val, bool wakeNow) noexcept
    {
        EnsureSpace(1u);
        const u32 w = WriteIdx.load(std::memory_order_relaxed);
        const u32 slot = w & kRingMask;
        Val[slot] = val;
        Tag[slot] = tag;
        WriteIdx.store(w + 1u, std::memory_order_seq_cst);
        if (wakeNow || ++UnwokenWrites >= 32u)
        {
            UnwokenWrites = 0;
            WakeWorker(false);
        }
    }

    inline void PushFifoBurst(const u32* src, u32 count) noexcept
    {
        u32 pos = 0;
        while (pos < count)
        {
            const u32 chunk = std::min(count - pos, 4096u);
            EnsureSpace(chunk);
            const u32 w = WriteIdx.load(std::memory_order_relaxed);
            const u32 start = w & kRingMask;
            const u32 first = std::min(chunk, kRingSize - start);
            memcpy(&Val[start], src + pos, first * sizeof(u32));
            memset(&Tag[start], 0, first * sizeof(u16));
            if (first < chunk)
            {
                const u32 rem = chunk - first;
                memcpy(&Val[0], src + pos + first, rem * sizeof(u32));
                memset(&Tag[0], 0, rem * sizeof(u16));
            }
            WriteIdx.store(w + chunk, std::memory_order_seq_cst);
            UnwokenWrites += chunk;
            if (UnwokenWrites >= 32u)
            {
                UnwokenWrites = 0;
                WakeWorker(false);
            }
            pos += chunk;
        }
    }

    void WorkerMain(GPU3D* owner) noexcept
    {
        SsrHelperThreadStart(-3);
        for (;;)
        {
            u32 r = ReadIdx.load(std::memory_order_relaxed);
            u32 w = WriteIdx.load(std::memory_order_acquire);
            if (r != w)
            {
                while (r != w)
                {
                    const u32 chunkEnd = ((w - r) > 512u) ? (r + 512u) : w;
                    owner->DrainAsyncBatch(r, chunkEnd);
                    r = chunkEnd;
                    ReadIdx.store(r, std::memory_order_seq_cst);
                    w = WriteIdx.load(std::memory_order_acquire);
                }
                if (SyncWanted.exchange(false, std::memory_order_seq_cst))
                    SignalSyncDone();
                continue;
            }
            if (SyncWanted.exchange(false, std::memory_order_seq_cst))
            {
                SignalSyncDone();
                continue;
            }
            if (Quit.load(std::memory_order_acquire))
                break;

            bool gotWork = false;
            for (int spin = 0; spin < 128; spin++)
            {
                if (WriteIdx.load(std::memory_order_acquire) != r ||
                    SyncWanted.load(std::memory_order_acquire) ||
                    Quit.load(std::memory_order_acquire))
                {
                    gotWork = true;
                    break;
                }
            }
            if (gotWork) continue;

            WorkerSleeping.store(true, std::memory_order_seq_cst);
            if (WriteIdx.load(std::memory_order_acquire) != r ||
                SyncWanted.load(std::memory_order_acquire) ||
                Quit.load(std::memory_order_acquire))
            {
                WorkerSleeping.store(false, std::memory_order_relaxed);
                continue;
            }
            WaitWake();
            WorkerSleeping.store(false, std::memory_order_relaxed);
        }
    }
};

static AsyncGeomState g_asyncGeom;

static constexpr u8 kFast1Param[256] = {
    0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, // 0x00
    1,0,0,1,1,0,0,0, 0,0,0,0,0,0,0,0, // 0x10 (0x10, 0x13, 0x14)
    1,1,1,0,1,1,1,1, 1,1,1,1,0,0,0,0, // 0x20 (0x20..0x22, 0x24..0x2B)
    1,1,1,1,0,0,0,0, 0,0,0,0,0,0,0,0, // 0x30 (0x30..0x33)
    1,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, // 0x40 (0x40)
    1,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, // 0x50 (0x50)
    1,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, // 0x60 (0x60)
};

// Parameter count table for fast Core 0 shadow scanning in TrackShadowPackedBurst.
// 0xFF marks matrix-stack (0x10..0x14) and test (0x70..0x72) opcodes that Core 0 must track.
static constexpr u8 kShadowFastParams[256] = {
    // 0x00
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x10 (0x10..0x14 tracked on Core 0)
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 16, 12, 16, 12, 9, 3, 3, 0, 0, 0,
    // 0x20
    1, 1, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0,
    // 0x30
    1, 1, 1, 1, 32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x40
    1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x50
    1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x60
    1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // 0x70 (0x70..0x72 tracked on Core 0)
    0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

static inline void TrackShadowCmd(u8 cmd, u32 param) noexcept
{
    auto& st = g_asyncGeom;
    if (__builtin_expect((u32)(cmd - 0x70u) <= 2u, 0))
    {
        st.PendingTest = true;
        rc_async_g3d_fast_gxstat = 0xFFFFFFFFu;
        return;
    }
    if (__builtin_expect((u32)(cmd - 0x10u) <= 4u, 0))
    {
        switch (cmd)
        {
        case 0x10:
            st.ShadowMtxMode = param & 3u;
            break;
        case 0x11:
            if (st.ShadowMtxMode == 0u)
            {
                if (st.ShadowProjSp > 0u) st.ShadowGXStatLow16 |= 0x8000u;
                st.ShadowProjSp = (st.ShadowProjSp + 1u) & 1u;
            }
            else if (st.ShadowMtxMode == 3u)
            {
                if (st.ShadowTexSp > 0u) st.ShadowGXStatLow16 |= 0x8000u;
                st.ShadowTexSp = (st.ShadowTexSp + 1u) & 1u;
            }
            else
            {
                if (st.ShadowPosSp > 30u) st.ShadowGXStatLow16 |= 0x8000u;
                st.ShadowPosSp = (st.ShadowPosSp + 1u) & 0x3Fu;
            }
            st.RefreshFastGXStat();
            break;
        case 0x12:
            if (st.ShadowMtxMode == 0u)
            {
                if (st.ShadowProjSp == 0u) st.ShadowGXStatLow16 |= 0x8000u;
                st.ShadowProjSp = (st.ShadowProjSp - 1u) & 1u;
            }
            else if (st.ShadowMtxMode == 3u)
            {
                if (st.ShadowTexSp == 0u) st.ShadowGXStatLow16 |= 0x8000u;
                st.ShadowTexSp = (st.ShadowTexSp - 1u) & 1u;
            }
            else
            {
                const s32 offset = (s32)(param << 26) >> 26;
                st.ShadowPosSp = (u32)(st.ShadowPosSp - offset) & 0x3Fu;
                if (st.ShadowPosSp > 30u) st.ShadowGXStatLow16 |= 0x8000u;
            }
            st.RefreshFastGXStat();
            break;
        case 0x13:
        case 0x14:
            if ((st.ShadowMtxMode == 1u || st.ShadowMtxMode == 2u) && (param & 0x1Fu) == 31u)
            {
                st.ShadowGXStatLow16 |= 0x8000u;
                st.RefreshFastGXStat();
            }
            break;
        }
    }
}

static inline void TrackShadowPackedWord(u32 val) noexcept
{
    auto& st = g_asyncGeom;
    if (st.ShadowNumCmd == 0)
    {
        st.ShadowNumCmd = 4;
        st.ShadowCurCmd = val;
        st.ShadowParamCnt = 0;
        st.ShadowTotalParams = CmdNumParams[st.ShadowCurCmd & 0xFF];
        if (st.ShadowTotalParams > 0) return;
    }
    else
    {
        st.ShadowParamCnt++;
        if (st.ShadowParamCnt < st.ShadowTotalParams) return;
    }
    for (;;)
    {
        const u8 cmd = (u8)(st.ShadowCurCmd & 0xFF);
        TrackShadowCmd(cmd, val);
        if (st.ShadowParamCnt >= st.ShadowTotalParams)
        {
            st.ShadowCurCmd >>= 8;
            st.ShadowNumCmd--;
            if (st.ShadowNumCmd == 0) break;
            st.ShadowParamCnt = 0;
            st.ShadowTotalParams = CmdNumParams[st.ShadowCurCmd & 0xFF];
        }
        if (st.ShadowParamCnt < st.ShadowTotalParams) break;
    }
}

static inline void TrackShadowPackedBurst(const u32* src, u32 count) noexcept
{
    auto& st = g_asyncGeom;
    for (u32 i = 0; i < count; i++)
    {
        if (st.ShadowNumCmd == 0)
        {
            const u32 packed = src[i];
            const u32 sum = (u32)kShadowFastParams[(u8)packed] +
                            (u32)kShadowFastParams[(u8)(packed >> 8)] +
                            (u32)kShadowFastParams[(u8)(packed >> 16)] +
                            (u32)kShadowFastParams[(u8)(packed >> 24)];
            if (__builtin_expect(sum < 0xFFu && i + sum < count, 1))
            {
                i += sum;
                continue;
            }
        }
        if (st.ShadowNumCmd && st.ShadowTotalParams > st.ShadowParamCnt + 1u)
        {
            const u32 skip = std::min(st.ShadowTotalParams - st.ShadowParamCnt - 1u, count - i);
            st.ShadowParamCnt += skip;
            i += skip - 1u;
            continue;
        }
        TrackShadowPackedWord(src[i]);
    }
}

void GPU3D::EnsureAsyncGeom() noexcept
{
    if (AsyncGeomOwner == this) return;
    if (!InReplay && this == &NDS.GPU.GPU3D && AsyncGeomState::Wanted())
        g_asyncGeom.Start(this);
}

void GPU3D::SyncAsyncGeom() noexcept
{
    if (!IsAsyncGeomActive()) return;
    g_asyncGeom.Sync();
    if (g_asyncGeom.OverflowFlag.exchange(false, std::memory_order_relaxed))
        DispCnt |= (1u << 13);
    GXStat = (GXStat & 0x3FFFFFFFu) | rc_async_g3d_irqmode;
    g_asyncGeom.ShadowGXStatLow16 = (GXStat & 0x8002u);
    g_asyncGeom.ShadowMtxMode = MatrixMode & 3u;
    g_asyncGeom.ShadowPosSp = PosMatrixStackPointer & 0x3Fu;
    g_asyncGeom.ShadowProjSp = ProjMatrixStackPointer & 0x1u;
    g_asyncGeom.ShadowTexSp = TexMatrixStackPointer & 0x1u;
    g_asyncGeom.PendingTest = false;
    g_asyncGeom.PendingPushPop = false;
    g_asyncGeom.RefreshFastGXStat();
}

bool GPU3D::TryFastReadGXStat(u32& outVal) const noexcept
{
    if (!IsAsyncGeomActive()) return false;
    if (g_asyncGeom.PendingTest) return false;
    outVal = rc_async_g3d_fast_gxstat;
    return outVal != 0xFFFFFFFFu;
}

void MatrixLoadIdentity(s32* m);

GPU3D::GPU3D(melonDS::NDS& nds, std::unique_ptr<Renderer3D>&& renderer) noexcept :
    NDS(nds),
    CurrentRenderer(renderer ? std::move(renderer) : std::make_unique<SoftRenderer>())
{
}

GPU3D::~GPU3D() noexcept
{
    if (AsyncGeomOwner == this)
        g_asyncGeom.Stop(this);
}

void Vertex::DoSavestate(Savestate* file) noexcept
{
    file->VarArray(Position, sizeof(Position));
    file->VarArray(Color, sizeof(Color));
    file->VarArray(TexCoords, sizeof(TexCoords));

    file->Bool32(&Clipped);

    file->VarArray(FinalPosition, sizeof(FinalPosition));
    file->VarArray(FinalColor, sizeof(FinalColor));
    file->VarArray(HiresPosition, sizeof(HiresPosition));
}

void GPU3D::SetCurrentRenderer(std::unique_ptr<Renderer3D>&& renderer) noexcept
{
    CurrentRenderer = std::move(renderer);
    CurrentRenderer->Reset(NDS.GPU);
}

void GPU3D::ResetRenderingState() noexcept
{
    RenderNumPolygons = 0;

    RenderDispCnt = 0;
    RenderAlphaRef = 0;

    memset(RenderEdgeTable, 0, 8*2);
    memset(RenderToonTable, 0, 32*2);

    RenderFogColor = 0;
    RenderFogOffset = 0;
    RenderFogShift = 0;
    memset(RenderFogDensityTable, 0, 34);

    RenderClearAttr1 = 0x3F000000;
    RenderClearAttr2 = 0x00007FFF;
}

void GPU3D::Reset() noexcept
{
    SyncAsyncGeom();
    if (IsAsyncGeomActive())
    {
        g_asyncGeom.ShadowNumCmd = 0;
        g_asyncGeom.ShadowCurCmd = 0;
        g_asyncGeom.ShadowParamCnt = 0;
        g_asyncGeom.ShadowTotalParams = 0;
        rc_async_g3d_irqmode = 0;
        g_asyncGeom.ShadowGXStatLow16 = 0;
        g_asyncGeom.ShadowMtxMode = 0;
        g_asyncGeom.ShadowPosSp = 0;
        g_asyncGeom.ShadowProjSp = 0;
        g_asyncGeom.ShadowTexSp = 0;
        g_asyncGeom.PendingTest = false;
        g_asyncGeom.PendingPushPop = false;
        g_asyncGeom.StallOverflow.clear();
        rc_async_g3d_active = 1u;
        g_asyncGeom.RefreshFastGXStat();
    }

    CmdFIFO.Clear();
    CmdPIPE.Clear();

    CmdStallQueue.Clear();

    ZeroDotWLimit = 0xFFFFFF;

    GXStat = 0;

    memset(ExecParams, 0, 32*4);
    ExecParamCount = 0;
    ExecCommand = 0xFF;

    CycleCount = 0;
    VertexPipeline = 0;
    NormalPipeline = 0;
    PolygonPipeline = 0;
    VertexSlotCounter = 0;
    VertexSlotsFree = 1;

    NumPushPopCommands = 0;
    NumTestCommands = 0;

    MatrixMode = 0;

    MatrixLoadIdentity(ProjMatrix);
    MatrixLoadIdentity(PosMatrix);
    MatrixLoadIdentity(VecMatrix);
    MatrixLoadIdentity(TexMatrix);

    ClipMatrixDirty = true;
    UpdateClipMatrix();

    memset(Viewport, 0, sizeof(Viewport));

    memset(ProjMatrixStack, 0, 16*4);
    memset(PosMatrixStack, 0, 31 * 16*4);
    memset(VecMatrixStack, 0, 31 * 16*4);
    memset(TexMatrixStack, 0, 16*4);

    ProjMatrixStackPointer = 0;
    PosMatrixStackPointer = 0;
    TexMatrixStackPointer = 0;

    NumCommands = 0;
    CurCommand = 0;
    ParamCount = 0;
    TotalParams = 0;

    GeometryEnabled = false;
    RenderingEnabled = false;

    DispCnt = 0;
    AlphaRefVal = 0;
    AlphaRef = 0;

    memset(ToonTable, 0, sizeof(ToonTable));
    memset(EdgeTable, 0, sizeof(EdgeTable));

    // TODO: confirm initial polyid/color/fog values
    FogOffset = 0;
    FogColor = 0;
    memset(FogDensityTable, 0, sizeof(FogDensityTable));

    ClearAttr1 = 0x3F000000;
    ClearAttr2 = 0x00007FFF;

    ResetRenderingState();

    AbortFrame = false;

    Timestamp = 0;

    PolygonMode = 0;
    memset(CurVertex, 0, sizeof(CurVertex));
    memset(VertexColor, 0, sizeof(VertexColor));
    memset(TexCoords, 0, sizeof(TexCoords));
    memset(RawTexCoords, 0, sizeof(RawTexCoords));
    memset(Normal, 0, sizeof(Normal));

    memset(LightDirection, 0, sizeof(LightDirection));
    memset(LightColor, 0, sizeof(LightColor));
    memset(MatDiffuse, 0, sizeof(MatDiffuse));
    memset(MatAmbient, 0, sizeof(MatAmbient));
    memset(MatSpecular, 0, sizeof(MatSpecular));
    memset(MatEmission, 0, sizeof(MatSpecular));

    UseShininessTable = false;
    // Shininess table seems to be uninitialized garbage, at least on n3dsxl hw?
    // Also doesn't seem to be cleared properly unless the system is fully powered off?
    memset(ShininessTable, 0, sizeof(ShininessTable));

    PolygonAttr = 0;
    CurPolygonAttr = 0;

    TexParam = 0;
    TexPalette = 0;

    memset(PosTestResult, 0, 4*4);
    memset(VecTestResult, 0, 2*3);

    memset(TempVertexBuffer, 0, sizeof(TempVertexBuffer));
    VertexNum = 0;
    VertexNumInPoly = 0;
    NumConsecutivePolygons = 0;
    LastStripPolygon = nullptr;
    NumOpaquePolygons = 0;

    CurVertexRAM = &VertexRAM[0];
    CurPolygonRAM = &PolygonRAM[0];
    NumVertices = 0;
    NumPolygons = 0;
    CurRAMBank = 0;

    FlushRequest = 0;
    FlushAttributes = 0;
    WideSkipDSGeom = false;
    WideSkippedLastFrame = false;
    HiddenSkipDSGeom = false;

    RenderXPos = 0;

    if (CurrentRenderer)
        CurrentRenderer->Reset(NDS.GPU);
}

void GPU3D::DoSavestate(Savestate* file) noexcept
{
    SyncAsyncGeom();
    file->Section("GP3D");

    SoftRenderer* softRenderer = dynamic_cast<SoftRenderer*>(CurrentRenderer.get());
    if (softRenderer && softRenderer->IsThreaded())
    {
        softRenderer->SetupRenderThread(NDS.GPU);
    }

    if (!file->Saving)
    {
        WideSkipDSGeom = false;
        WideSkippedLastFrame = false;
        HiddenSkipDSGeom = false;
    }

    CmdFIFO.DoSavestate(file);
    CmdPIPE.DoSavestate(file);

    file->Var32(&NumCommands);
    file->Var32(&CurCommand);
    file->Var32(&ParamCount);
    file->Var32(&TotalParams);

    file->Var32(&NumPushPopCommands);
    file->Var32(&NumTestCommands);

    file->Var32(&DispCnt);
    file->Var8(&AlphaRefVal);
    file->Var8(&AlphaRef);

    file->VarArray(ToonTable, 32*2);
    file->VarArray(EdgeTable, 8*2);

    file->Var32(&FogColor);
    file->Var32(&FogOffset);
    file->VarArray(FogDensityTable, 32);

    file->Var32(&ClearAttr1);
    file->Var32(&ClearAttr2);

    file->Var32(&RenderDispCnt);
    file->Var8(&RenderAlphaRef);

    file->VarArray(RenderToonTable, 32*2);
    file->VarArray(RenderEdgeTable, 8*2);

    file->Var32(&RenderFogColor);
    file->Var32(&RenderFogOffset);
    file->Var32(&RenderFogShift);
    file->VarArray(RenderFogDensityTable, 34);

    file->Var32(&RenderClearAttr1);
    file->Var32(&RenderClearAttr2);

    file->Var16(&RenderXPos);

    file->Var32(&ZeroDotWLimit);

    file->Var32(&GXStat);

    file->VarArray(ExecParams, 32*4);
    file->Var32(&ExecParamCount);
    if (!file->Saving) ExecCommand = 0xFF;
    file->Var32((u32*)&CycleCount);
    file->Var64(&Timestamp);

    file->Var32(&MatrixMode);

    file->VarArray(ProjMatrix, 16*4);
    file->VarArray(PosMatrix, 16*4);
    file->VarArray(VecMatrix, 16*4);
    file->VarArray(TexMatrix, 16*4);

    file->VarArray(ProjMatrixStack, 16*4);
    file->VarArray(PosMatrixStack, 32*16*4);
    file->VarArray(VecMatrixStack, 32*16*4);
    file->VarArray(TexMatrixStack, 16*4);

    file->Var32((u32*)&ProjMatrixStackPointer);
    file->Var32((u32*)&PosMatrixStackPointer);
    file->Var32((u32*)&TexMatrixStackPointer);

    file->VarArray(Viewport, sizeof(Viewport));

    file->VarArray(PosTestResult, 4*4);
    file->VarArray(VecTestResult, 2*3);

    file->Var32(&VertexNum);
    file->Var32(&VertexNumInPoly);
    file->Var32(&NumConsecutivePolygons);

    for (Vertex& vtx : TempVertexBuffer)
    {
        vtx.DoSavestate(file);
    }

    if (file->Saving)
    {
        u32 index = LastStripPolygon ? (u32)(LastStripPolygon - &PolygonRAM[0]) : UINT32_MAX;
        file->Var32(&index);
    }
    else
    {
        u32 index = UINT32_MAX;
        file->Var32(&index);
        LastStripPolygon = (index == UINT32_MAX) ? nullptr : &PolygonRAM[index];
    }

    file->Var32(&CurRAMBank);
    file->Var32(&NumVertices);
    file->Var32(&NumPolygons);
    file->Var32(&NumOpaquePolygons);

    file->Var32(&FlushRequest);
    file->Var32(&FlushAttributes);

    for (Vertex& vtx : VertexRAM)
    {
        vtx.DoSavestate(file);
    }

    for(int i = 0; i < 2048*2; i++)
    {
        Polygon* poly = &PolygonRAM[i];

        // this is a bit ugly, but eh
        // we can't save the pointers as-is, that's a bad idea
        if (file->Saving)
        {
            for (int j = 0; j < 10; j++)
            {
                Vertex* ptr = poly->Vertices[j];
                u32 index = ptr ? (u32)(ptr - &VertexRAM[0]) : UINT32_MAX;
                file->Var32(&index);
            }
        }
        else
        {
            for (int j = 0; j < 10; j++)
            {
                u32 index = UINT32_MAX;
                file->Var32(&index);
                poly->Vertices[j] = index == UINT32_MAX ? nullptr : &VertexRAM[index];
            }
        }

        file->Var32(&poly->NumVertices);

        file->VarArray(poly->FinalZ, sizeof(s32)*10);
        file->VarArray(poly->FinalW, sizeof(s32)*10);
        file->Bool32(&poly->WBuffer);

        file->Var32(&poly->Attr);
        file->Var32(&poly->TexParam);
        file->Var32(&poly->TexPalette);

        file->Bool32(&poly->FacingView);
        file->Bool32(&poly->Translucent);

        file->Bool32(&poly->IsShadowMask);
        file->Bool32(&poly->IsShadow);

        if (file->IsAtLeastVersion(4, 1))
            file->Var32((u32*)&poly->Type);
        else
            poly->Type = 0;

        file->Var32(&poly->VTop);
        file->Var32(&poly->VBottom);
        file->Var32((u32*)&poly->YTop);
        file->Var32((u32*)&poly->YBottom);
        file->Var32((u32*)&poly->XTop);
        file->Var32((u32*)&poly->XBottom);

        file->Var32(&poly->SortKey);

        if (!file->Saving)
        {
            poly->Degenerate = false;

            for (u32 j = 0; j < poly->NumVertices; j++)
            {
                if (poly->Vertices[j]->Position[3] == 0)
                    poly->Degenerate = true;
            }

            if (poly->YBottom > 192) poly->Degenerate = true;
        }
    }

    {
        // The savestate keeps melonDS's 64-entry layout for the stall queue (see GPU3D.h);
        // at a frame's end it is all but always empty.
        FIFO<CmdFIFOEntry, 64> stall;
        if (file->Saving)
            for (u32 i = 0; i < CmdStallQueue.Level() && i < 64; i++)
                stall.Write(CmdStallQueue.Peek(i));
        stall.DoSavestate(file);
        if (!file->Saving)
        {
            CmdStallQueue.Clear();
            while (!stall.IsEmpty())
                CmdStallQueue.Write(stall.Read());
        }
    }

    file->Var32((u32*)&VertexPipeline);
    file->Var32((u32*)&NormalPipeline);
    file->Var32((u32*)&PolygonPipeline);
    file->Var32((u32*)&VertexSlotCounter);
    file->Var32(&VertexSlotsFree);

    if (!file->Saving)
    {
        ClipMatrixDirty = true;
        UpdateClipMatrix();

        CurVertexRAM = &VertexRAM[CurRAMBank ? 6144 : 0];
        CurPolygonRAM = &PolygonRAM[CurRAMBank ? 2048 : 0];
    }

    file->Var32(&RenderNumPolygons);
    if (file->Saving)
    {
        for (const Polygon* p : RenderPolygonRAM)
        {
            u32 index = p ? (p - &PolygonRAM[0]) : UINT32_MAX;

            file->Var32(&index);
        }
    }
    else
    {
        for (int i = 0; i < RenderPolygonRAM.size(); ++i)
        {
            u32 index = UINT32_MAX;
            file->Var32(&index);

            RenderPolygonRAM[i] = index == UINT32_MAX ? nullptr : &PolygonRAM[index];
        }
    }

    file->VarArray(CurVertex, sizeof(s16)*3);
    file->VarArray(VertexColor, sizeof(u8)*3);
    file->VarArray(TexCoords, sizeof(s16)*2);
    file->VarArray(RawTexCoords, sizeof(s16)*2);
    file->VarArray(Normal, sizeof(s16)*3);

    file->VarArray(LightDirection, sizeof(s16)*4*3);
    file->VarArray(LightColor, sizeof(u8)*4*3);
    file->VarArray(MatDiffuse, sizeof(u8)*3);
    file->VarArray(MatAmbient, sizeof(u8)*3);
    file->VarArray(MatSpecular, sizeof(u8)*3);
    file->VarArray(MatEmission, sizeof(u8)*3);

    file->Bool32(&UseShininessTable);
    file->VarArray(ShininessTable, 128*sizeof(u8));

    file->Bool32(&AbortFrame);
    file->Bool32(&GeometryEnabled);
    file->Bool32(&RenderingEnabled);
    file->Var32(&PolygonMode);
    file->Var32(&PolygonAttr);
    file->Var32(&CurPolygonAttr);
    file->Var32(&TexParam);
    file->Var32(&TexPalette);
    RenderFrameIdentical = false;
    if (softRenderer && softRenderer->IsThreaded())
    {
        softRenderer->EnableRenderThread();
    }
    if (!file->Saving && IsAsyncGeomActive())
    {
        g_asyncGeom.ShadowNumCmd = NumCommands;
        g_asyncGeom.ShadowCurCmd = CurCommand;
        g_asyncGeom.ShadowParamCnt = ParamCount;
        g_asyncGeom.ShadowTotalParams = TotalParams;
        rc_async_g3d_irqmode = GXStat & 0xC0000000u;
        g_asyncGeom.ShadowGXStatLow16 = (GXStat & 0x8002u);
        g_asyncGeom.ShadowMtxMode = MatrixMode & 3u;
        g_asyncGeom.ShadowPosSp = PosMatrixStackPointer & 0x3Fu;
        g_asyncGeom.ShadowProjSp = ProjMatrixStackPointer & 0x1u;
        g_asyncGeom.ShadowTexSp = TexMatrixStackPointer & 0x1u;
        g_asyncGeom.PendingTest = (NumTestCommands != 0);
        g_asyncGeom.PendingPushPop = false;
        g_asyncGeom.StallOverflow.clear();
        rc_async_g3d_active = 1u | (GeometryEnabled ? 2u : 0u);
        g_asyncGeom.RefreshFastGXStat();
        if (GeometryEnabled && !FlushRequest && (!CmdPIPE.IsEmpty() || (GXStat & (1u << 27))))
            RunCore<true>();
    }
}



void GPU3D::SetEnabled(bool geometry, bool rendering) noexcept
{
    SyncAsyncGeom();
    GeometryEnabled = geometry;
    RenderingEnabled = rendering;
    if (IsAsyncGeomActive())
    {
        rc_async_g3d_active = 1u | (GeometryEnabled ? 2u : 0u);
        g_asyncGeom.RefreshFastGXStat();
    }

    if (!rendering) ResetRenderingState();
}



void MatrixLoadIdentity(s32* m)
{
    m[0] = 0x1000; m[1] = 0;      m[2] = 0;       m[3] = 0;
    m[4] = 0;      m[5] = 0x1000; m[6] = 0;       m[7] = 0;
    m[8] = 0;      m[9] = 0;      m[10] = 0x1000; m[11] = 0;
    m[12] = 0;     m[13] = 0;     m[14] = 0;      m[15] = 0x1000;
}

void MatrixLoad4x4(s32* m, s32* s)
{
    memcpy(m, s, 16*4);
}

void MatrixLoad4x3(s32* m, s32* s)
{
    m[0] = s[0];  m[1] = s[1];  m[2] = s[2];    m[3] = 0;
    m[4] = s[3];  m[5] = s[4];  m[6] = s[5];    m[7] = 0;
    m[8] = s[6];  m[9] = s[7];  m[10] = s[8];   m[11] = 0;
    m[12] = s[9]; m[13] = s[10]; m[14] = s[11]; m[15] = 0x1000;
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
// Zero ARM-to-NEON transfer stalls on Cortex-A9: load vector directly into NEON via vld1q_s32
// and use vmull_lane_s32 / vmlal_lane_s32 instead of scalar vmov.32 transfers!
static inline int32x4_t NEON_Vec4MulMat4Q(int32x4_t sv, int32x4_t r0, int32x4_t r1, int32x4_t r2, int32x4_t r3) noexcept
{
    int32x2_t sv_lo = vget_low_s32(sv);
    int32x2_t sv_hi = vget_high_s32(sv);

    int64x2_t acc_lo = vmull_lane_s32(vget_low_s32(r0), sv_lo, 0);
    acc_lo = vmlal_lane_s32(acc_lo, vget_low_s32(r1), sv_lo, 1);
    acc_lo = vmlal_lane_s32(acc_lo, vget_low_s32(r2), sv_hi, 0);
    acc_lo = vmlal_lane_s32(acc_lo, vget_low_s32(r3), sv_hi, 1);

    int64x2_t acc_hi = vmull_lane_s32(vget_high_s32(r0), sv_lo, 0);
    acc_hi = vmlal_lane_s32(acc_hi, vget_high_s32(r1), sv_lo, 1);
    acc_hi = vmlal_lane_s32(acc_hi, vget_high_s32(r2), sv_hi, 0);
    acc_hi = vmlal_lane_s32(acc_hi, vget_high_s32(r3), sv_hi, 1);

    return vcombine_s32(vshrn_n_s64(acc_lo, 12), vshrn_n_s64(acc_hi, 12));
}

static inline int32x4_t NEON_Vec3MulMat4Q(int32x4_t sv, int32x4_t r0, int32x4_t r1, int32x4_t r2) noexcept
{
    int32x2_t sv_lo = vget_low_s32(sv);
    int32x2_t sv_hi = vget_high_s32(sv);

    int64x2_t acc_lo = vmull_lane_s32(vget_low_s32(r0), sv_lo, 0);
    acc_lo = vmlal_lane_s32(acc_lo, vget_low_s32(r1), sv_lo, 1);
    acc_lo = vmlal_lane_s32(acc_lo, vget_low_s32(r2), sv_hi, 0);

    int64x2_t acc_hi = vmull_lane_s32(vget_high_s32(r0), sv_lo, 0);
    acc_hi = vmlal_lane_s32(acc_hi, vget_high_s32(r1), sv_lo, 1);
    acc_hi = vmlal_lane_s32(acc_hi, vget_high_s32(r2), sv_hi, 0);

    return vcombine_s32(vshrn_n_s64(acc_lo, 12), vshrn_n_s64(acc_hi, 12));
}

// Bit-exact for w == 0x1000: ((A + (r3 << 12)) >> 12) == (A >> 12) + r3 (saves 2x vmlal + 1x vldr!)
static inline int32x4_t NEON_Pos3MulMat4(const s16 v[3], int32x4_t r0, int32x4_t r1, int32x4_t r2, int32x4_t r3) noexcept
{
    int32x4_t sv = vmovl_s16(vld1_s16(v));
    return vaddq_s32(NEON_Vec3MulMat4Q(sv, r0, r1, r2), r3);
}

void MatrixMult4x4(s32* m, s32* s)
{
    int32x4_t r0 = vld1q_s32(&m[0]);
    int32x4_t r1 = vld1q_s32(&m[4]);
    int32x4_t r2 = vld1q_s32(&m[8]);
    int32x4_t r3 = vld1q_s32(&m[12]);

    int32x4_t o0 = NEON_Vec4MulMat4Q(vld1q_s32(&s[0]),  r0, r1, r2, r3);
    int32x4_t o1 = NEON_Vec4MulMat4Q(vld1q_s32(&s[4]),  r0, r1, r2, r3);
    int32x4_t o2 = NEON_Vec4MulMat4Q(vld1q_s32(&s[8]),  r0, r1, r2, r3);
    int32x4_t o3 = NEON_Vec4MulMat4Q(vld1q_s32(&s[12]), r0, r1, r2, r3);

    vst1q_s32(&m[0], o0);
    vst1q_s32(&m[4], o1);
    vst1q_s32(&m[8], o2);
    vst1q_s32(&m[12], o3);
}

void MatrixMult4x3(s32* m, s32* s)
{
    int32x4_t r0 = vld1q_s32(&m[0]);
    int32x4_t r1 = vld1q_s32(&m[4]);
    int32x4_t r2 = vld1q_s32(&m[8]);
    int32x4_t r3 = vld1q_s32(&m[12]);

    int32x4_t s0 = vld1q_s32(&s[0]);
    int32x4_t s1 = vld1q_s32(&s[3]);
    int32x4_t s2 = vld1q_s32(&s[6]);
    // s[9..11] sits inside ExecParams[32], so loading 4 words & ignoring lane 3 is 100% in-bounds!
    int32x4_t s3 = vld1q_s32(&s[9]);

    int32x4_t o0 = NEON_Vec3MulMat4Q(s0, r0, r1, r2);
    int32x4_t o1 = NEON_Vec3MulMat4Q(s1, r0, r1, r2);
    int32x4_t o2 = NEON_Vec3MulMat4Q(s2, r0, r1, r2);
    int32x4_t o3 = vaddq_s32(NEON_Vec3MulMat4Q(s3, r0, r1, r2), r3);

    vst1q_s32(&m[0], o0);
    vst1q_s32(&m[4], o1);
    vst1q_s32(&m[8], o2);
    vst1q_s32(&m[12], o3);
}

void MatrixMult3x3(s32* m, s32* s)
{
    int32x4_t r0 = vld1q_s32(&m[0]);
    int32x4_t r1 = vld1q_s32(&m[4]);
    int32x4_t r2 = vld1q_s32(&m[8]);

    int32x4_t o0 = NEON_Vec3MulMat4Q(vld1q_s32(&s[0]), r0, r1, r2);
    int32x4_t o1 = NEON_Vec3MulMat4Q(vld1q_s32(&s[3]), r0, r1, r2);
    int32x4_t o2 = NEON_Vec3MulMat4Q(vld1q_s32(&s[6]), r0, r1, r2);

    vst1q_s32(&m[0], o0);
    vst1q_s32(&m[4], o1);
    vst1q_s32(&m[8], o2);
}

void MatrixScale(s32* m, s32* s)
{
    int32x4_t sv = vld1q_s32(s);
    int32x2_t sv_lo = vget_low_s32(sv);
    int32x2_t sv_hi = vget_high_s32(sv);
    int32x4_t r0 = vld1q_s32(&m[0]);
    int32x4_t r1 = vld1q_s32(&m[4]);
    int32x4_t r2 = vld1q_s32(&m[8]);
    vst1q_s32(&m[0], vcombine_s32(vshrn_n_s64(vmull_lane_s32(vget_low_s32(r0), sv_lo, 0), 12),
                                  vshrn_n_s64(vmull_lane_s32(vget_high_s32(r0), sv_lo, 0), 12)));
    vst1q_s32(&m[4], vcombine_s32(vshrn_n_s64(vmull_lane_s32(vget_low_s32(r1), sv_lo, 1), 12),
                                  vshrn_n_s64(vmull_lane_s32(vget_high_s32(r1), sv_lo, 1), 12)));
    vst1q_s32(&m[8], vcombine_s32(vshrn_n_s64(vmull_lane_s32(vget_low_s32(r2), sv_hi, 0), 12),
                                  vshrn_n_s64(vmull_lane_s32(vget_high_s32(r2), sv_hi, 0), 12)));
}

void MatrixTranslate(s32* m, s32* s)
{
    int32x4_t r0 = vld1q_s32(&m[0]);
    int32x4_t r1 = vld1q_s32(&m[4]);
    int32x4_t r2 = vld1q_s32(&m[8]);
    int32x4_t r3 = vld1q_s32(&m[12]);
    vst1q_s32(&m[12], vaddq_s32(r3, NEON_Vec3MulMat4Q(vld1q_s32(s), r0, r1, r2)));
}
#else
void MatrixMult4x4(s32* m, s32* s)
{
    s32 tmp[16];
    memcpy(tmp, m, 16*4);

    // m = s*m
    m[0] = ((s64)s[0]*tmp[0] + (s64)s[1]*tmp[4] + (s64)s[2]*tmp[8] + (s64)s[3]*tmp[12]) >> 12;
    m[1] = ((s64)s[0]*tmp[1] + (s64)s[1]*tmp[5] + (s64)s[2]*tmp[9] + (s64)s[3]*tmp[13]) >> 12;
    m[2] = ((s64)s[0]*tmp[2] + (s64)s[1]*tmp[6] + (s64)s[2]*tmp[10] + (s64)s[3]*tmp[14]) >> 12;
    m[3] = ((s64)s[0]*tmp[3] + (s64)s[1]*tmp[7] + (s64)s[2]*tmp[11] + (s64)s[3]*tmp[15]) >> 12;

    m[4] = ((s64)s[4]*tmp[0] + (s64)s[5]*tmp[4] + (s64)s[6]*tmp[8] + (s64)s[7]*tmp[12]) >> 12;
    m[5] = ((s64)s[4]*tmp[1] + (s64)s[5]*tmp[5] + (s64)s[6]*tmp[9] + (s64)s[7]*tmp[13]) >> 12;
    m[6] = ((s64)s[4]*tmp[2] + (s64)s[5]*tmp[6] + (s64)s[6]*tmp[10] + (s64)s[7]*tmp[14]) >> 12;
    m[7] = ((s64)s[4]*tmp[3] + (s64)s[5]*tmp[7] + (s64)s[6]*tmp[11] + (s64)s[7]*tmp[15]) >> 12;

    m[8] = ((s64)s[8]*tmp[0] + (s64)s[9]*tmp[4] + (s64)s[10]*tmp[8] + (s64)s[11]*tmp[12]) >> 12;
    m[9] = ((s64)s[8]*tmp[1] + (s64)s[9]*tmp[5] + (s64)s[10]*tmp[9] + (s64)s[11]*tmp[13]) >> 12;
    m[10] = ((s64)s[8]*tmp[2] + (s64)s[9]*tmp[6] + (s64)s[10]*tmp[10] + (s64)s[11]*tmp[14]) >> 12;
    m[11] = ((s64)s[8]*tmp[3] + (s64)s[9]*tmp[7] + (s64)s[10]*tmp[11] + (s64)s[11]*tmp[15]) >> 12;

    m[12] = ((s64)s[12]*tmp[0] + (s64)s[13]*tmp[4] + (s64)s[14]*tmp[8] + (s64)s[15]*tmp[12]) >> 12;
    m[13] = ((s64)s[12]*tmp[1] + (s64)s[13]*tmp[5] + (s64)s[14]*tmp[9] + (s64)s[15]*tmp[13]) >> 12;
    m[14] = ((s64)s[12]*tmp[2] + (s64)s[13]*tmp[6] + (s64)s[14]*tmp[10] + (s64)s[15]*tmp[14]) >> 12;
    m[15] = ((s64)s[12]*tmp[3] + (s64)s[13]*tmp[7] + (s64)s[14]*tmp[11] + (s64)s[15]*tmp[15]) >> 12;
}

void MatrixMult4x3(s32* m, s32* s)
{
    s32 tmp[16];
    memcpy(tmp, m, 16*4);

    // m = s*m
    m[0] = ((s64)s[0]*tmp[0] + (s64)s[1]*tmp[4] + (s64)s[2]*tmp[8]) >> 12;
    m[1] = ((s64)s[0]*tmp[1] + (s64)s[1]*tmp[5] + (s64)s[2]*tmp[9]) >> 12;
    m[2] = ((s64)s[0]*tmp[2] + (s64)s[1]*tmp[6] + (s64)s[2]*tmp[10]) >> 12;
    m[3] = ((s64)s[0]*tmp[3] + (s64)s[1]*tmp[7] + (s64)s[2]*tmp[11]) >> 12;

    m[4] = ((s64)s[3]*tmp[0] + (s64)s[4]*tmp[4] + (s64)s[5]*tmp[8]) >> 12;
    m[5] = ((s64)s[3]*tmp[1] + (s64)s[4]*tmp[5] + (s64)s[5]*tmp[9]) >> 12;
    m[6] = ((s64)s[3]*tmp[2] + (s64)s[4]*tmp[6] + (s64)s[5]*tmp[10]) >> 12;
    m[7] = ((s64)s[3]*tmp[3] + (s64)s[4]*tmp[7] + (s64)s[5]*tmp[11]) >> 12;

    m[8] = ((s64)s[6]*tmp[0] + (s64)s[7]*tmp[4] + (s64)s[8]*tmp[8]) >> 12;
    m[9] = ((s64)s[6]*tmp[1] + (s64)s[7]*tmp[5] + (s64)s[8]*tmp[9]) >> 12;
    m[10] = ((s64)s[6]*tmp[2] + (s64)s[7]*tmp[6] + (s64)s[8]*tmp[10]) >> 12;
    m[11] = ((s64)s[6]*tmp[3] + (s64)s[7]*tmp[7] + (s64)s[8]*tmp[11]) >> 12;

    m[12] = ((s64)s[9]*tmp[0] + (s64)s[10]*tmp[4] + (s64)s[11]*tmp[8] + (s64)0x1000*tmp[12]) >> 12;
    m[13] = ((s64)s[9]*tmp[1] + (s64)s[10]*tmp[5] + (s64)s[11]*tmp[9] + (s64)0x1000*tmp[13]) >> 12;
    m[14] = ((s64)s[9]*tmp[2] + (s64)s[10]*tmp[6] + (s64)s[11]*tmp[10] + (s64)0x1000*tmp[14]) >> 12;
    m[15] = ((s64)s[9]*tmp[3] + (s64)s[10]*tmp[7] + (s64)s[11]*tmp[11] + (s64)0x1000*tmp[15]) >> 12;
}

void MatrixMult3x3(s32* m, s32* s)
{
    s32 tmp[12];
    memcpy(tmp, m, 12*4);

    // m = s*m
    m[0] = ((s64)s[0]*tmp[0] + (s64)s[1]*tmp[4] + (s64)s[2]*tmp[8]) >> 12;
    m[1] = ((s64)s[0]*tmp[1] + (s64)s[1]*tmp[5] + (s64)s[2]*tmp[9]) >> 12;
    m[2] = ((s64)s[0]*tmp[2] + (s64)s[1]*tmp[6] + (s64)s[2]*tmp[10]) >> 12;
    m[3] = ((s64)s[0]*tmp[3] + (s64)s[1]*tmp[7] + (s64)s[2]*tmp[11]) >> 12;

    m[4] = ((s64)s[3]*tmp[0] + (s64)s[4]*tmp[4] + (s64)s[5]*tmp[8]) >> 12;
    m[5] = ((s64)s[3]*tmp[1] + (s64)s[4]*tmp[5] + (s64)s[5]*tmp[9]) >> 12;
    m[6] = ((s64)s[3]*tmp[2] + (s64)s[4]*tmp[6] + (s64)s[5]*tmp[10]) >> 12;
    m[7] = ((s64)s[3]*tmp[3] + (s64)s[4]*tmp[7] + (s64)s[5]*tmp[11]) >> 12;

    m[8] = ((s64)s[6]*tmp[0] + (s64)s[7]*tmp[4] + (s64)s[8]*tmp[8]) >> 12;
    m[9] = ((s64)s[6]*tmp[1] + (s64)s[7]*tmp[5] + (s64)s[8]*tmp[9]) >> 12;
    m[10] = ((s64)s[6]*tmp[2] + (s64)s[7]*tmp[6] + (s64)s[8]*tmp[10]) >> 12;
    m[11] = ((s64)s[6]*tmp[3] + (s64)s[7]*tmp[7] + (s64)s[8]*tmp[11]) >> 12;
}

void MatrixScale(s32* m, s32* s)
{
    m[0] = ((s64)s[0]*m[0]) >> 12;
    m[1] = ((s64)s[0]*m[1]) >> 12;
    m[2] = ((s64)s[0]*m[2]) >> 12;
    m[3] = ((s64)s[0]*m[3]) >> 12;

    m[4] = ((s64)s[1]*m[4]) >> 12;
    m[5] = ((s64)s[1]*m[5]) >> 12;
    m[6] = ((s64)s[1]*m[6]) >> 12;
    m[7] = ((s64)s[1]*m[7]) >> 12;

    m[8] = ((s64)s[2]*m[8]) >> 12;
    m[9] = ((s64)s[2]*m[9]) >> 12;
    m[10] = ((s64)s[2]*m[10]) >> 12;
    m[11] = ((s64)s[2]*m[11]) >> 12;
}

void MatrixTranslate(s32* m, s32* s)
{
    m[12] += ((s64)s[0]*m[0] + (s64)s[1]*m[4] + (s64)s[2]*m[8]) >> 12;
    m[13] += ((s64)s[0]*m[1] + (s64)s[1]*m[5] + (s64)s[2]*m[9]) >> 12;
    m[14] += ((s64)s[0]*m[2] + (s64)s[1]*m[6] + (s64)s[2]*m[10]) >> 12;
    m[15] += ((s64)s[0]*m[3] + (s64)s[1]*m[7] + (s64)s[2]*m[11]) >> 12;
}
#endif

void GPU3D::UpdateClipMatrix() noexcept
{
    if (!ClipMatrixDirty) return;
    ClipMatrixDirty = false;

    memcpy(ClipMatrix, ProjMatrix, 16*4);
    MatrixMult4x4(ClipMatrix, PosMatrix);
}



void GPU3D::AddCycles(s32 num) noexcept
{
    CycleCount += num;

    if (VertexPipeline > 0)
    {
        if (VertexPipeline > num) VertexPipeline -= num;
        else                      VertexPipeline = 0;
    }

    if (PolygonPipeline > 0)
    {
        if (PolygonPipeline > num)
        {
            PolygonPipeline -= num;
            VertexSlotCounter += num;
            while (VertexSlotCounter > 9)
            {
                VertexSlotCounter -= 9;
                VertexSlotsFree >>= 1;
            }
        }
        else
        {
            PolygonPipeline = 0;
            VertexSlotCounter = 0;
            VertexSlotsFree = 0x1;
        }
    }
}

void GPU3D::NextVertexSlot() noexcept
{
    s32 num = (9 - VertexSlotCounter) + 1;

    for (;;)
    {
        CycleCount += num;

        if (VertexPipeline > 0)
        {
            if (VertexPipeline > num) VertexPipeline -= num;
            else                      VertexPipeline = 0;
        }

        if (PolygonPipeline > 0)
        {
            if (PolygonPipeline > num)
            {
                PolygonPipeline -= num;
                VertexSlotCounter = 1;
                VertexSlotsFree >>= 1;
                if (VertexSlotsFree & 0x1)
                {
                    VertexSlotsFree &= ~0x1;
                    break;
                }
                else
                {
                    num = 9;
                    continue;
                }
            }
            else
            {
                PolygonPipeline = 0;
                VertexSlotCounter = 0;
                VertexSlotsFree = 1;
                break;
            }
        }
    }
}

void GPU3D::StallPolygonPipeline(s32 delay, s32 nonstalldelay) noexcept
{
    if (PolygonPipeline > 0)
    {
        CycleCount += PolygonPipeline + delay;

        // can be safely assumed those two will go to zero
        VertexPipeline = 0;
        NormalPipeline = 0;

        PolygonPipeline = 0;
        VertexSlotCounter = 0;
        VertexSlotsFree = 1;
    }
    else
    {
        if (VertexPipeline > nonstalldelay)
            AddCycles((VertexPipeline - nonstalldelay) + 1);
        else
            AddCycles(NormalPipeline + 1);
    }
}



template<int comp, s32 plane, bool attribs>
void ClipSegment(Vertex* outbuf, Vertex* vin, Vertex* vout)
{
    s64 factor_num = vin->Position[3] - (plane*vin->Position[comp]);
    s32 factor_den = factor_num - (vout->Position[3] - (plane*vout->Position[comp]));
    u32 den_abs = (factor_den < 0) ? (u32)(-(s64)factor_den) : (u32)factor_den;
#if defined(__SIZEOF_INT128__)
    u64 recip = (den_abs == 1) ? ~0ULL : (~0ULL / den_abs);
#define INTERPOLATE(var)  { outbuf->var = (vin->var + (s32)FastDivS64ByConstU32((s64)(vout->var - vin->var) * factor_num, factor_den, den_abs, recip)); }
#else
    double invDen = FastRecipDouble(den_abs);
#define INTERPOLATE(var)  { outbuf->var = (vin->var + (s32)FastDivS64ByInvDouble((s64)(vout->var - vin->var) * factor_num, factor_den, den_abs, invDen)); }
#endif

    if (comp != 0) INTERPOLATE(Position[0]);
    if (comp != 1) INTERPOLATE(Position[1]);
    if (comp != 2) INTERPOLATE(Position[2]);
    INTERPOLATE(Position[3]);
    outbuf->Position[comp] = plane*outbuf->Position[3];

    if (attribs)
    {
        INTERPOLATE(Color[0]);
        INTERPOLATE(Color[1]);
        INTERPOLATE(Color[2]);

        INTERPOLATE(TexCoords[0]);
        INTERPOLATE(TexCoords[1]);
    }

    outbuf->Clipped = true;

#undef INTERPOLATE
}

template<int comp, bool attribs>
int ClipAgainstPlane(const GPU3D& gpu, Vertex* vertices, int nverts, int clipstart)
{
    Vertex temp[10];
    int prev, next;
    int c = clipstart;

    if (clipstart == 2)
    {
        temp[0] = vertices[0];
        temp[1] = vertices[1];
    }

    for (int i = clipstart; i < nverts; i++)
    {
        prev = i-1; if (prev < 0) prev = nverts-1;
        next = i+1; if (next >= nverts) next = 0;

        Vertex vtx = vertices[i];
        if (vtx.Position[comp] > vtx.Position[3])
        {
            if ((comp == 2) && (!(gpu.CurPolygonAttr & (1<<12)))) return 0;

            Vertex* vprev = &vertices[prev];
            if (vprev->Position[comp] <= vprev->Position[3])
            {
                ClipSegment<comp, 1, attribs>(&temp[c], &vtx, vprev);
                c++;
            }

            Vertex* vnext = &vertices[next];
            if (vnext->Position[comp] <= vnext->Position[3])
            {
                ClipSegment<comp, 1, attribs>(&temp[c], &vtx, vnext);
                c++;
            }
        }
        else
            temp[c++] = vtx;
    }

    nverts = c; c = clipstart;
    for (int i = clipstart; i < nverts; i++)
    {
        prev = i-1; if (prev < 0) prev = nverts-1;
        next = i+1; if (next >= nverts) next = 0;

        Vertex vtx = temp[i];
        if (vtx.Position[comp] < -vtx.Position[3])
        {
            Vertex* vprev = &temp[prev];
            if (vprev->Position[comp] >= -vprev->Position[3])
            {
                ClipSegment<comp, -1, attribs>(&vertices[c], &vtx, vprev);
                c++;
            }

            Vertex* vnext = &temp[next];
            if (vnext->Position[comp] >= -vnext->Position[3])
            {
                ClipSegment<comp, -1, attribs>(&vertices[c], &vtx, vnext);
                c++;
            }
        }
        else
            vertices[c++] = vtx;
    }

    // checkme
    for (int i = 0; i < c; i++)
    {
        Vertex* vtx = &vertices[i];

        vtx->Color[0] &= ~0xFFF; vtx->Color[0] += 0xFFF;
        vtx->Color[1] &= ~0xFFF; vtx->Color[1] += 0xFFF;
        vtx->Color[2] &= ~0xFFF; vtx->Color[2] += 0xFFF;
    }

    return c;
}

template<bool attribs>
int ClipPolygon(GPU3D& gpu, Vertex* vertices, int nverts, int clipstart)
{
    // clip.
    // for each vertex:
    // if it's outside, check if the previous and next vertices are inside
    // if so, place a new vertex at the edge of the view volume

    // TODO: check for 1-dot polygons
    // TODO: the hardware seems to use a different algorithm. it reacts differently to vertices with W=0
    // some vertices that should get Y=-0x1000 get Y=0x1000 for some reason on hardware. it doesn't make sense.
    // clipping seems to process the Y plane before the X plane.

    u32 any_out = 0;
    u32 all_out = ~0u;
    for (int i = 0; i < nverts; i++)
    {
        const s32 x = vertices[i].Position[0];
        const s32 y = vertices[i].Position[1];
        const s32 z = vertices[i].Position[2];
        const s32 w = vertices[i].Position[3];
        u32 code = ((x > w) ? 1u : 0u)
                 | ((x < -w) ? 2u : 0u)
                 | ((y > w) ? 4u : 0u)
                 | ((y < -w) ? 8u : 0u)
                 | ((z > w) ? 16u : 0u)
                 | ((z < -w) ? 32u : 0u);
        any_out |= code;
        all_out &= code;
    }

    if (any_out == 0)
    {
        if constexpr (attribs)
        {
            for (int i = 0; i < nverts; i++)
            {
                Vertex* vtx = &vertices[i];
                vtx->Color[0] = (vtx->Color[0] & ~0xFFF) + 0xFFF;
                vtx->Color[1] = (vtx->Color[1] & ~0xFFF) + 0xFFF;
                vtx->Color[2] = (vtx->Color[2] & ~0xFFF) + 0xFFF;
            }
        }
        return nverts;
    }

    if (clipstart == 0 && all_out != 0)
        return 0;

    bool clippedAny = false;

    // Z clipping (skip when no vertex is outside Z planes)
    if (any_out & 0x30u)
    {
        nverts = ClipAgainstPlane<2, attribs>(gpu, vertices, nverts, clipstart);
        if (nverts == 0) return 0;
        clippedAny = true;
    }

    // Y clipping (skip when no vertex is outside Y planes)
    bool needY = (any_out & 0x0Cu) != 0;
    if (clippedAny && !needY)
    {
        for (int i = 0; i < nverts; i++)
        {
            const s32 y = vertices[i].Position[1], w = vertices[i].Position[3];
            if (y > w || y < -w) { needY = true; break; }
        }
    }
    if (needY)
    {
        nverts = ClipAgainstPlane<1, attribs>(gpu, vertices, nverts, clipstart);
        if (nverts == 0) return 0;
        clippedAny = true;
    }

    // X clipping (skip when no vertex is outside X planes)
    bool needX = (any_out & 0x03u) != 0;
    if (clippedAny && !needX)
    {
        for (int i = 0; i < nverts; i++)
        {
            const s32 x = vertices[i].Position[0], w = vertices[i].Position[3];
            if (x > w || x < -w) { needX = true; break; }
        }
    }
    if (needX)
    {
        nverts = ClipAgainstPlane<0, attribs>(gpu, vertices, nverts, clipstart);
        clippedAny = true;
    }

    if constexpr (attribs)
    {
        if (!clippedAny)
        {
            for (int i = 0; i < nverts; i++)
            {
                Vertex* vtx = &vertices[i];
                vtx->Color[0] = (vtx->Color[0] & ~0xFFF) + 0xFFF;
                vtx->Color[1] = (vtx->Color[1] & ~0xFFF) + 0xFFF;
                vtx->Color[2] = (vtx->Color[2] & ~0xFFF) + 0xFFF;
            }
        }
    }

    return nverts;
}

bool ClipCoordsEqual(Vertex* a, Vertex* b)
{
    return a->Position[0] == b->Position[0] &&
           a->Position[1] == b->Position[1] &&
           a->Position[2] == b->Position[2] &&
           a->Position[3] == b->Position[3];
}

void GPU3D::SubmitPolygonWideSkip() noexcept
{
    const int nverts = (PolygonMode & 0x1) ? 4 : 3;
    if (!HiddenSkipDSGeom)
    {
        if (__builtin_expect(RawCurrent.capacity() < 4096, 0)) RawCurrent.reserve(4096);
        RawPolygon& raw = RawCurrent.emplace_back();
        for (int i = 0; i < nverts; i++)
        {
            const Vertex& src = TempVertexBuffer[i];
            RawVertex& dst = raw.Vertices[i];
#if defined(__ARM_NEON)
            vst1q_s32(dst.Position, vld1q_s32(src.Position));
#else
            dst.Position[0] = src.Position[0];
            dst.Position[1] = src.Position[1];
            dst.Position[2] = src.Position[2];
            dst.Position[3] = src.Position[3];
#endif
            dst.TexCoords[0] = src.TexCoords[0];
            dst.TexCoords[1] = src.TexCoords[1];
            dst.Color[0] = (u8)(src.Color[0] >> 12);
            dst.Color[1] = (u8)(src.Color[1] >> 12);
            dst.Color[2] = (u8)(src.Color[2] >> 12);
            dst.Pad = 0;
        }
        raw.PolygonMode = PolygonMode;
        raw.PolygonAttr = CurPolygonAttr;
        raw.TexParam = TexParam;
        raw.TexPalette = TexPalette;
        raw.NumConsecutivePolygons = NumConsecutivePolygons;
        raw.Viewport[0] = (u8)Viewport[0];
        raw.Viewport[1] = (u8)Viewport[1];
        raw.Viewport[2] = (u8)Viewport[2];
        raw.Viewport[3] = (u8)Viewport[3];
        raw.StripStart = LastStripPolygon == nullptr;
    }

    if (nverts == 4)
    {
        PolygonPipeline = 35;
        VertexSlotCounter = 1;
        VertexSlotsFree = (PolygonMode & 0x2) ? 0b11100 : 0b11110;
    }
    else
    {
        PolygonPipeline = 26;
        VertexSlotCounter = 1;
        VertexSlotsFree = (PolygonMode & 0x2) ? 0b1000 : 0b1110;
    }
    if (NumPolygons < PolygonLimit && NumVertices + (u32)nverts <= VertexLimit)
    {
        NumPolygons++;
        NumVertices += (u32)nverts;
        LastStripPolygon = (PolygonMode >= 2) ? &CurPolygonRAM[0] : nullptr;
    }
    else
    {
        LastStripPolygon = nullptr;
        if (IsAsyncGeomActive()) g_asyncGeom.OverflowFlag.store(true, std::memory_order_relaxed);
        else DispCnt |= (1 << 13);
    }
}

void GPU3D::SubmitPolygon() noexcept
{
    if (!InReplay && (HiddenSkipDSGeom || (WideSkipDSGeom && Wide.Owner == this)))
    {
        SubmitPolygonWideSkip();
        return;
    }

    Vertex clippedvertices[10];
    Vertex* reusedvertices[2];
    int clipstart = 0;
    int lastpolyverts = 0;

    int nverts = PolygonMode & 0x1 ? 4:3;
    int prev, next;

    // submitting a polygon starts the polygon pipeline
    // noting that for now we are only reserving one vertex slot
    // further slots only get reserved if the polygon makes it through culling/clipping
    PolygonPipeline = 8;
    VertexSlotCounter = 1;
    VertexSlotsFree = 0b11110;

    // culling
    // TODO: work out how it works on the real thing
    // the normalization part is a wild guess

    auto recordRawPolygon = [&]() {
        if (RawCurrent.capacity() < 4096) RawCurrent.reserve(4096);
        RawPolygon& raw = RawCurrent.emplace_back();
        for (int i = 0; i < nverts; i++)
        {
            const Vertex& src = TempVertexBuffer[i];
            RawVertex& dst = raw.Vertices[i];
#if defined(__ARM_NEON)
            vst1q_s32(dst.Position, vld1q_s32(src.Position));
#else
            dst.Position[0] = src.Position[0];
            dst.Position[1] = src.Position[1];
            dst.Position[2] = src.Position[2];
            dst.Position[3] = src.Position[3];
#endif
            dst.TexCoords[0] = src.TexCoords[0];
            dst.TexCoords[1] = src.TexCoords[1];
            dst.Color[0] = (u8)(src.Color[0] >> 12);
            dst.Color[1] = (u8)(src.Color[1] >> 12);
            dst.Color[2] = (u8)(src.Color[2] >> 12);
            dst.Pad = 0;
        }
        raw.PolygonMode = PolygonMode;
        raw.PolygonAttr = CurPolygonAttr;
        raw.TexParam = TexParam;
        raw.TexPalette = TexPalette;
        raw.NumConsecutivePolygons = NumConsecutivePolygons;
        raw.Viewport[0] = (u8)Viewport[0];
        raw.Viewport[1] = (u8)Viewport[1];
        raw.Viewport[2] = (u8)Viewport[2];
        raw.Viewport[3] = (u8)Viewport[3];
        raw.StripStart = LastStripPolygon == nullptr;
    };

    if ((WideSkipDSGeom || InterpolationEnabled) && Wide.Owner == this && !InReplay)
    {
        recordRawPolygon();
        if (WideSkipDSGeom)
        {
            if (nverts == 4)
            {
                PolygonPipeline = 35;
                VertexSlotCounter = 1;
                VertexSlotsFree = (PolygonMode & 0x2) ? 0b11100 : 0b11110;
            }
            else
            {
                PolygonPipeline = 26;
                VertexSlotCounter = 1;
                VertexSlotsFree = (PolygonMode & 0x2) ? 0b1000 : 0b1110;
            }
            if (NumPolygons < PolygonLimit && NumVertices + nverts <= VertexLimit)
            {
                NumPolygons++;
                NumVertices += nverts;
                LastStripPolygon = (PolygonMode >= 2) ? &CurPolygonRAM[0] : nullptr;
            }
            else
            {
                LastStripPolygon = nullptr;
                if (IsAsyncGeomActive()) g_asyncGeom.OverflowFlag.store(true, std::memory_order_relaxed);
                else DispCnt |= (1 << 13);
            }
            return;
        }
    }

    Vertex *v0, *v1, *v2, *v3;
    s64 normalX, normalY, normalZ;
    s64 dot;

    v0 = &TempVertexBuffer[0];
    v1 = &TempVertexBuffer[1];
    v2 = &TempVertexBuffer[2];
    v3 = &TempVertexBuffer[3];

    normalX = ((s64)(v0->Position[1]-v1->Position[1]) * (v2->Position[3]-v1->Position[3]))
        - ((s64)(v0->Position[3]-v1->Position[3]) * (v2->Position[1]-v1->Position[1]));
    normalY = ((s64)(v0->Position[3]-v1->Position[3]) * (v2->Position[0]-v1->Position[0]))
        - ((s64)(v0->Position[0]-v1->Position[0]) * (v2->Position[3]-v1->Position[3]));
    normalZ = ((s64)(v0->Position[0]-v1->Position[0]) * (v2->Position[1]-v1->Position[1]))
        - ((s64)(v0->Position[1]-v1->Position[1]) * (v2->Position[0]-v1->Position[0]));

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

    dot = ((s64)v1->Position[0] * normalX) + ((s64)v1->Position[1] * normalY) + ((s64)v1->Position[3] * normalZ);

    bool facingview = (dot <= 0);

    if (dot < 0)
    {
        if (!(CurPolygonAttr & (1<<7)))
        {
            LastStripPolygon = NULL;
            return;
        }
    }
    else if (dot > 0)
    {
        if (!(CurPolygonAttr & (1<<6)))
        {
            LastStripPolygon = NULL;
            return;
        }
    }

    // Backface culling is invariant to widescreen X-scaling (x -> x * k, k > 0 scales dot by k),
    // so when not interpolating we can skip recording backface-culled polygons for wide replay.
    if (!InterpolationEnabled && Wide.Owner == this && !InReplay)
        recordRawPolygon();

    // PS Vita single-pass wide geometry: when the widescreen renderer replaces DS 4:3 3D,
    // RawCurrent already has all culled polygons for Wide replay; skip DS 4:3 clipping,
    // double-precision viewport divides, FinalZ, and DS VertexRAM/PolygonRAM population.
    if (WideSkipDSGeom && !InReplay)
    {
        if (nverts == 4)
        {
            PolygonPipeline = 35;
            VertexSlotCounter = 1;
            VertexSlotsFree = (PolygonMode & 0x2) ? 0b11100 : 0b11110;
        }
        else
        {
            PolygonPipeline = 26;
            VertexSlotCounter = 1;
            VertexSlotsFree = (PolygonMode & 0x2) ? 0b1000 : 0b1110;
        }
        if (NumPolygons < PolygonLimit && NumVertices + nverts <= VertexLimit)
        {
            NumPolygons++;
            NumVertices += nverts;
            LastStripPolygon = (PolygonMode >= 2) ? &CurPolygonRAM[0] : nullptr;
        }
        else
        {
            LastStripPolygon = nullptr;
            if (IsAsyncGeomActive()) g_asyncGeom.OverflowFlag.store(true, std::memory_order_relaxed);
            else DispCnt |= (1 << 13);
        }
        return;
    }

    // for strips, check whether we can attach to the previous polygon
    // this requires two original vertices shared with the previous polygon, and that
    // the two polygons be of the same type

    if (PolygonMode >= 2 && LastStripPolygon)
    {
        int id0, id1;
        if (PolygonMode == 2)
        {
            if (NumConsecutivePolygons & 1)
            {
                id0 = 2;
                id1 = 1;
            }
            else
            {
                id0 = 0;
                id1 = 2;
            }

            lastpolyverts = 3;
        }
        else
        {
            id0 = 3;
            id1 = 2;

            lastpolyverts = 4;
        }

        if (LastStripPolygon->NumVertices == lastpolyverts &&
            !LastStripPolygon->Vertices[id0]->Clipped &&
            !LastStripPolygon->Vertices[id1]->Clipped)
        {
            reusedvertices[0] = LastStripPolygon->Vertices[id0];
            reusedvertices[1] = LastStripPolygon->Vertices[id1];

            clippedvertices[0] = *reusedvertices[0];
            clippedvertices[1] = *reusedvertices[1];

            clipstart = 2;
        }
    }

    for (int i = clipstart; i < nverts; i++)
        clippedvertices[i] = TempVertexBuffer[i];

    // detect lines, for the OpenGL renderer

    int polytype = 0;
    if (nverts == 3)
    {
        if (ClipCoordsEqual(&clippedvertices[0], &clippedvertices[1]) ||
            ClipCoordsEqual(&clippedvertices[0], &clippedvertices[2]) ||
            ClipCoordsEqual(&clippedvertices[1], &clippedvertices[2]))
        {
            polytype = 1;
        }
    }
    else if (nverts == 4)
    {
        // TODO
    }

    // clipping
    if (__builtin_expect(InReplay && g_vitaGLFastReplay, 0))
    {
        // Pass 25: Fast VitaGL hardware-3D Replay path!
        // SGX543MP4+ clips Left/Right/Top/Bottom in hardware with full projective precision.
        // We only run software Sutherland-Hodgman ClipPolygon when near/far Z planes or w<=0
        // are intersected (<2% of polygons), and skip SW-only FinalPosition/ViewportCache/YSort.
        u32 allOut = 0x3Fu, anyOut = 0u;
        bool anyWLe0 = false;
        for (int i = 0; i < nverts; i++)
        {
            const s32 vx = clippedvertices[i].Position[0];
            const s32 vy = clippedvertices[i].Position[1];
            const s32 vz = clippedvertices[i].Position[2];
            const s32 vw = clippedvertices[i].Position[3];
            if (vw <= 0)
            {
                anyWLe0 = true;
                break;
            }
            const u32 c = (vx > vw ? 1u : 0u) | (vx < -vw ? 2u : 0u) |
                          (vy > vw ? 4u : 0u) | (vy < -vw ? 8u : 0u) |
                          (vz > vw ? 16u : 0u) | (vz < -vw ? 32u : 0u);
            allOut &= c;
            anyOut |= c;
        }
        if (!anyWLe0)
        {
            if (allOut != 0u || (!(CurPolygonAttr & (1 << 12)) && (anyOut & 16u)))
            {
                LastStripPolygon = NULL;
                return;
            }
        }
        if (anyWLe0 || (anyOut & 48u))
        {
            nverts = ClipPolygon<true>(*this, clippedvertices, nverts, clipstart);
            if (nverts == 0)
            {
                LastStripPolygon = NULL;
                return;
            }
        }
        if (NumPolygons >= PolygonLimit || NumVertices + nverts > VertexLimit)
        {
            LastStripPolygon = NULL;
            return;
        }

        const float vpScaleX = (float)Viewport[4] * 8.0f;
        const float vpScaleY = (float)Viewport[5] * 8.0f;
        const s32 vpOffX = (s32)(Viewport[0] << 4);
        const s32 vpOffY = (s32)(Viewport[3] << 4);
        float invWF[10];
        for (int i = clipstart; i < nverts; i++)
        {
            Vertex* vtx = &clippedvertices[i];
            vtx->Position[3] &= 0x00FFFFFF;
            const u32 w = (u32)vtx->Position[3];
            if (w == 0x1000u)
            {
                const float invW = 1.0f / 4096.0f;
                invWF[i] = invW;
                vtx->HiresPosition[0] = (s32)((float)(vtx->Position[0] + 4096) * (vpScaleX * invW)) + vpOffX;
                vtx->HiresPosition[1] = (s32)((float)(4096 - vtx->Position[1]) * (vpScaleY * invW)) + vpOffY;
            }
            else if (w != 0u)
            {
                const float invW = 1.0f / (float)w;
                invWF[i] = invW;
                const float fx = (float)(vtx->Position[0] + (s32)w) * invW * vpScaleX + (float)vpOffX;
                const float fy = (float)((s32)w - vtx->Position[1]) * invW * vpScaleY + (float)vpOffY;
                vtx->HiresPosition[0] = (s32)std::clamp(fx, -4096.0f, 8192.0f);
                vtx->HiresPosition[1] = (s32)std::clamp(fy, -4096.0f, 8192.0f);
            }
            else
            {
                invWF[i] = 0.0f;
                vtx->HiresPosition[0] = vpOffX;
                vtx->HiresPosition[1] = vpOffY;
            }
        }

        Polygon* poly = &CurPolygonRAM[NumPolygons++];
        poly->NumVertices = 0;
        poly->Attr = CurPolygonAttr;
        poly->TexParam = TexParam;
        poly->TexPalette = TexPalette;
        poly->Degenerate = false;
        poly->Type = polytype;
        poly->FacingView = facingview;

        const u32 texfmt = (TexParam >> 26) & 0x7u;
        const u32 polyalpha = (CurPolygonAttr >> 16) & 0x1Fu;
        poly->Translucent = (texfmt == 1u || texfmt == 6u) || (polyalpha > 0u && polyalpha < 31u);
        poly->IsShadowMask = ((CurPolygonAttr & 0x3F000030u) == 0x00000030u);
        poly->IsShadow = ((CurPolygonAttr & 0x30u) == 0x30u) && !poly->IsShadowMask;
        if (!poly->Translucent) NumOpaquePolygons++;

        if (LastStripPolygon && clipstart > 0)
        {
            if (nverts == lastpolyverts)
            {
                poly->Vertices[0] = reusedvertices[0];
                poly->Vertices[1] = reusedvertices[1];
            }
            else
            {
                CurVertexRAM[NumVertices] = *reusedvertices[0];
                poly->Vertices[0] = &CurVertexRAM[NumVertices];
                CurVertexRAM[NumVertices + 1] = *reusedvertices[1];
                poly->Vertices[1] = &CurVertexRAM[NumVertices + 1];
                NumVertices += 2;
            }
            poly->NumVertices += 2;
        }
        for (int i = clipstart; i < nverts; i++)
        {
            Vertex* vtx = &CurVertexRAM[NumVertices++];
            *vtx = clippedvertices[i];
            poly->Vertices[i] = vtx;
            poly->NumVertices++;
            vtx->FinalColor[0] = vtx->Color[0] >> 12;
            if (vtx->FinalColor[0]) vtx->FinalColor[0] = (vtx->FinalColor[0] << 4) + 0xF;
            vtx->FinalColor[1] = vtx->Color[1] >> 12;
            if (vtx->FinalColor[1]) vtx->FinalColor[1] = (vtx->FinalColor[1] << 4) + 0xF;
            vtx->FinalColor[2] = vtx->Color[2] >> 12;
            if (vtx->FinalColor[2]) vtx->FinalColor[2] = (vtx->FinalColor[2] << 4) + 0xF;
        }

        u32 wsize = 0;
        s32 ytop = 192, ybot = 0;
        const bool needTransSort = poly->Translucent && !(FlushAttributes & 0x1);
        for (int i = 0; i < nverts; i++)
        {
            Vertex* vtx = poly->Vertices[i];
            const u32 w = (u32)vtx->Position[3];
            if (w == 0u) poly->Degenerate = true;
            else
            {
                const u32 ws = (35u - (u32)__builtin_clz(w)) & ~3u;
                if (ws > wsize) wsize = ws;
            }
            if (needTransSort)
            {
                const s32 py = std::clamp(vtx->HiresPosition[1] >> 4, 0, 192);
                if (py < ytop) ytop = py;
                if (py > ybot) ybot = py;
            }
        }
        poly->SortKey = needTransSort ? ((ybot << 8) | ytop | 0x10000) : 0;
        poly->WBuffer = (FlushAttributes & 0x2);
        const bool isWBuf = poly->WBuffer;
        for (int i = 0; i < nverts; i++)
        {
            Vertex* vtx = poly->Vertices[i];
            const s32 rw = vtx->Position[3];
            s32 wn, wshifted;
            if (wsize < 16u)
            {
                wn = rw << (16u - wsize);
                wshifted = wn >> (16u - wsize);
            }
            else
            {
                wn = rw >> (wsize - 16u);
                wshifted = wn << (wsize - 16u);
            }
            s32 z;
            if (isWBuf)
                z = wshifted;
            else if (rw == 0x1000)
            {
                const s32 depth = vtx->Position[2];
                z = depth <= -4096 ? 0 : depth > 4096 ? 0xFFFFFF : (depth * 4 + 0x3FFF) * 0x200;
            }
            else if (rw > 0)
            {
                const float invW = (i >= clipstart) ? invWF[i] : (1.0f / (float)rw);
                const float zf = ((float)vtx->Position[2] * 16384.0f * invW + 16383.0f) * 512.0f;
                z = (s32)std::clamp(zf, 0.0f, 16777215.0f);
            }
            else
                z = 0x7FFE00;
            poly->FinalZ[i] = z;
            poly->FinalW[i] = wn;
        }
        LastStripPolygon = (PolygonMode >= 2) ? poly : NULL;
        return;
    }

    nverts = ClipPolygon<true>(*this, clippedvertices, nverts, clipstart);
    if (nverts == 0)
    {
        LastStripPolygon = NULL;
        return;
    }

    // reject the polygon if it's not going to fit in polygon/vertex RAM

    if (NumPolygons >= PolygonLimit || NumVertices+nverts > VertexLimit)
    {
        LastStripPolygon = NULL;
        if (IsAsyncGeomActive()) g_asyncGeom.OverflowFlag.store(true, std::memory_order_relaxed);
        else DispCnt |= (1<<13);
        return;
    }

    // compute screen coordinates (sharing one reciprocal across FinalPosition, HiresPosition, FinalZ)

    auto& cache = GetViewportCache();
    const bool hires = InReplay || IsRendererAccelerated();
    const u32 viewportX = (u32)Viewport[0] | ((u32)Viewport[4] << 16);
    const u32 viewportY = (u32)Viewport[3] | ((u32)Viewport[5] << 16);
    double invWBuf[10];
    for (int i = clipstart; i < nverts; i++)
    {
        Vertex* vtx = &clippedvertices[i];

        // W is truncated to 24 bits at this point
        // if this W is zero, the polygon isn't rendered
        vtx->Position[3] &= 0x00FFFFFF;

        // viewport transform
        // note: the DS performs these divisions using a 32-bit divider
        // thus, if W is greater than 0xFFFF, some precision is sacrificed
        // to make the numbers fit into the divider
        u32 posX, posY;
        u32 w = vtx->Position[3];
        // The orthographic camera uses W=1.0 in 20.12 fixed point.
        // Keep the DS divider's unsigned 32-bit numerator and truncation.
        if (w == 0x1000)
        {
            const u32 x = (u32)vtx->Position[0] + w;
            const u32 y = w - (u32)vtx->Position[1];
            vtx->FinalPosition[0] = (((x * Viewport[4]) >> 13) + Viewport[0]) & 0x1FF;
            vtx->FinalPosition[1] = (((y * Viewport[5]) >> 13) + Viewport[3]) & 0xFF;
            if (hires)
            {
                vtx->HiresPosition[0] = (((s64)(s32)x * Viewport[4]) / 512 + (Viewport[0] << 4)) & 0x1FFF;
                vtx->HiresPosition[1] = (((s64)(s32)y * Viewport[5]) / 512 + (Viewport[3] << 4)) & 0xFFF;
            }
            invWBuf[i] = 1.0 / 4096.0;
            continue;
        }

        const s32 x = vtx->Position[0], y = vtx->Position[1];
        const u32 hash = (u32)x * 0x9e3779b1u + (u32)y * 0x85ebca77u + w * 0xc2b2ae3du;
        auto& cached = cache.projected[hash >> 24];
        if (w && cached.w == w && cached.x == x && cached.y == y &&
            cached.viewportX == viewportX && cached.viewportY == viewportY && (!hires || cached.hasHires))
        {
            memcpy(vtx->FinalPosition, cached.screen, sizeof(cached.screen));
            if (hires) memcpy(vtx->HiresPosition, cached.hires, sizeof(cached.hires));
            invWBuf[i] = cached.invW;
            continue;
        }

        double invW = 0.0;
        if (w == 0)
        {
            posX = 0;
            posY = 0;
        }
        else
        {
            posX = vtx->Position[0] + w;
            posY = -vtx->Position[1] + w;
            u32 den = w;

            if (w > 0xFFFF)
            {
                posX >>= 1;
                posY >>= 1;
                den  >>= 1;
            }

            den <<= 1;
            u32 qx, qy;
            const double invDen = cache.ReciprocalOf(den);
            FastDivU32Pair(posX * Viewport[4], posY * Viewport[5], den, invDen, qx, qy);
            posX = qx + Viewport[0];
            posY = qy + Viewport[3];
            // When w <= 0xFFFF, den == 2*w exactly so invW = 2.0 * invDen (0 extra vdiv.f64).
            invW = w <= 0xFFFF ? invDen * 2.0 : (w == den ? invDen : cache.ReciprocalOf(w));
        }

        vtx->FinalPosition[0] = posX & 0x1FF;
        vtx->FinalPosition[1] = posY & 0xFF;

        // hi-res positions
        // SoftRenderer never reads HiresPosition; skip outside Replay / accelerated renderers.
        if (w != 0 && hires)
        {
            const s64 nx = ((s64)(vtx->Position[0] + (s32)w) * (s64)Viewport[4]) << 3;
            const s64 ny = ((s64)(-vtx->Position[1] + (s32)w) * (s64)Viewport[5]) << 3;
            posX = (u32)FastDivS64ByInvDouble(nx, (s32)w, w, invW) + (Viewport[0] << 4);
            posY = (u32)FastDivS64ByInvDouble(ny, (s32)w, w, invW) + (Viewport[3] << 4);

            vtx->HiresPosition[0] = posX & 0x1FFF;
            vtx->HiresPosition[1] = posY & 0xFFF;
        }
        if (w)
        {
            cached.x = x;
            cached.y = y;
            cached.w = w;
            cached.viewportX = viewportX;
            cached.viewportY = viewportY;
            cached.invW = invW;
            cached.hasHires = hires;
            memcpy(cached.screen, vtx->FinalPosition, sizeof(cached.screen));
            if (hires) memcpy(cached.hires, vtx->HiresPosition, sizeof(cached.hires));
        }
        invWBuf[i] = invW;
    }

    // zero-dot W check:
    // * if the polygon's vertices all have the same screen coordinates, it is considered to be zero-dot
    // * if all the vertices have a W greater than the threshold defined in register 0x04000610,
    //   the polygon is rejected, unless bit13 in the polygon attributes is set

    if (!(CurPolygonAttr & (1<<13)))
    {
        bool zerodot = true;
        bool allbehind = true;

        for (int i = 0; i < nverts; i++)
        {
            Vertex* vtx = &clippedvertices[i];

            if (vtx->FinalPosition[0] != clippedvertices[0].FinalPosition[0] ||
                vtx->FinalPosition[1] != clippedvertices[0].FinalPosition[1])
            {
                zerodot = false;
                break;
            }

            if (vtx->Position[3] <= ZeroDotWLimit)
            {
                allbehind = false;
                break;
            }
        }

        if (zerodot && allbehind)
        {
            LastStripPolygon = NULL;
            return;
        }
    }

    // build the actual polygon

    if (nverts == 4)
    {
        PolygonPipeline = 35;
        VertexSlotCounter = 1;
        if (PolygonMode & 0x2) VertexSlotsFree = 0b11100;
        else                   VertexSlotsFree = 0b11110;
    }
    else
    {
        PolygonPipeline = 26;
        VertexSlotCounter = 1;
        if (PolygonMode & 0x2) VertexSlotsFree = 0b1000;
        else                   VertexSlotsFree = 0b1110;
    }

    Polygon* poly = &CurPolygonRAM[NumPolygons++];
    poly->NumVertices = 0;

    poly->Attr = CurPolygonAttr;
    poly->TexParam = TexParam;
    poly->TexPalette = TexPalette;

    poly->Degenerate = false;
    poly->Type = 0;

    poly->FacingView = facingview;

    u32 texfmt = (TexParam >> 26) & 0x7;
    u32 polyalpha = (CurPolygonAttr >> 16) & 0x1F;
    poly->Translucent = (texfmt == 1 || texfmt == 6) || (polyalpha > 0 && polyalpha < 31);

    poly->IsShadowMask = ((CurPolygonAttr & 0x3F000030) == 0x00000030);
    poly->IsShadow = ((CurPolygonAttr & 0x30) == 0x30) && !poly->IsShadowMask;

    if (!poly->Translucent) NumOpaquePolygons++;

    poly->Type = polytype;

    if (LastStripPolygon && clipstart > 0)
    {
        if (nverts == lastpolyverts)
        {
            poly->Vertices[0] = reusedvertices[0];
            poly->Vertices[1] = reusedvertices[1];
        }
        else
        {
            Vertex v0 = *reusedvertices[0];
            Vertex v1 = *reusedvertices[1];

            CurVertexRAM[NumVertices] = v0;
            poly->Vertices[0] = &CurVertexRAM[NumVertices];
            CurVertexRAM[NumVertices+1] = v1;
            poly->Vertices[1] = &CurVertexRAM[NumVertices+1];
            NumVertices += 2;
        }

        poly->NumVertices += 2;
    }

    for (int i = clipstart; i < nverts; i++)
    {
        Vertex* vtx = &CurVertexRAM[NumVertices];
        *vtx = clippedvertices[i];
        poly->Vertices[i] = vtx;

        NumVertices++;
        poly->NumVertices++;

        vtx->FinalColor[0] = vtx->Color[0] >> 12;
        if (vtx->FinalColor[0]) vtx->FinalColor[0] = ((vtx->FinalColor[0] << 4) + 0xF);
        vtx->FinalColor[1] = vtx->Color[1] >> 12;
        if (vtx->FinalColor[1]) vtx->FinalColor[1] = ((vtx->FinalColor[1] << 4) + 0xF);
        vtx->FinalColor[2] = vtx->Color[2] >> 12;
        if (vtx->FinalColor[2]) vtx->FinalColor[2] = ((vtx->FinalColor[2] << 4) + 0xF);
    }

    // determine bounds of the polygon
    // also determine the W shift and normalize W
    // normalization works both ways
    // (ie two W's that span 12 bits or less will be brought to 16 bits)

    u32 vtop = 0, vbot = 0;
    s32 ytop = 192, ybot = 0;
    s32 xtop = 256, xbot = 0;
    u32 wsize = 0;

    for (int i = 0; i < nverts; i++)
    {
        Vertex* vtx = poly->Vertices[i];

        if (vtx->FinalPosition[1] < ytop)
        {
            xtop = vtx->FinalPosition[0];
            ytop = vtx->FinalPosition[1];
            vtop = i;
        }
        if (vtx->FinalPosition[1] > ybot || (vtx->FinalPosition[1] == ybot && vtx->FinalPosition[0] > xbot))
        {
            xbot = vtx->FinalPosition[0];
            ybot = vtx->FinalPosition[1];
            vbot = i;
        }

        u32 w = (u32)vtx->Position[3];
        if (w == 0) poly->Degenerate = true;
        else
        {
            u32 ws = (35u - (u32)__builtin_clz(w)) & ~3u;
            if (ws > wsize) wsize = ws;
        }
    }

    poly->VTop = vtop; poly->VBottom = vbot;
    poly->YTop = ytop; poly->YBottom = ybot;
    poly->XTop = xtop; poly->XBottom = xbot;

    if (ybot > 192) poly->Degenerate = true;

    poly->SortKey = (ybot << 8) | ytop;
    if (poly->Translucent) poly->SortKey |= 0x10000;

    poly->WBuffer = (FlushAttributes & 0x2);

    for (int i = 0; i < nverts; i++)
    {
        Vertex* vtx = poly->Vertices[i];
        s32 w, wshifted;

        // W is normalized, such that all the polygon's W values fit within 16 bits
        // the viewport transform for X/Y/Z uses the original W values, but
        // when W-buffering is used, the normalized W is used
        // W normalization is applied to separate polygons, even within strips

        if (wsize < 16)
        {
            w = vtx->Position[3] << (16 - wsize);
            wshifted = w >> (16 - wsize);
        }
        else
        {
            w = vtx->Position[3] >> (wsize - 16);
            wshifted = w << (wsize - 16);
        }

        s32 z;
        if (FlushAttributes & 0x2)
            z = wshifted;
        else if (vtx->Position[3] == 0x1000)
        {
            const s32 depth = vtx->Position[2];
            z = depth <= -4096 ? 0 : depth > 4096 ? 0xFFFFFF : (depth * 4 + 0x3FFF) * 0x200;
        }
        else if (vtx->Position[3])
        {
            const u32 den = vtx->Position[3];
            const s32 posZ = vtx->Position[2];
            auto& depth = cache.depths[(den * 0x9e3779b1u) >> 25];
            if (depth.w != den || depth.z != posZ)
            {
                const double inv = i >= clipstart ? invWBuf[i] : cache.ReciprocalOf(den);
                depth = {den, posZ, FastFinalZByInv(posZ, den, inv)};
            }
            z = depth.result;
        }
        else
            z = 0x7FFE00;

        poly->FinalZ[i] = z;
        poly->FinalW[i] = w;
    }

    if (PolygonMode >= 2)
        LastStripPolygon = poly;
    else
        LastStripPolygon = NULL;
}

void GPU3D::SubmitVertex() noexcept
{
    const u32 vIdx = VertexNumInPoly;
    Vertex* vertextrans = &TempVertexBuffer[vIdx];

    UpdateClipMatrix();
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    {
        int32x4_t r0 = vld1q_s32(&ClipMatrix[0]);
        int32x4_t r1 = vld1q_s32(&ClipMatrix[4]);
        int32x4_t r2 = vld1q_s32(&ClipMatrix[8]);
        int32x4_t r3 = vld1q_s32(&ClipMatrix[12]);
        vst1q_s32(vertextrans->Position, NEON_Pos3MulMat4(CurVertex, r0, r1, r2, r3));
    }
#else
    s64 vertex[4] = {(s64)CurVertex[0], (s64)CurVertex[1], (s64)CurVertex[2], 0x1000};

    vertextrans->Position[0] = (vertex[0]*ClipMatrix[0] + vertex[1]*ClipMatrix[4] + vertex[2]*ClipMatrix[8] + vertex[3]*ClipMatrix[12]) >> 12;
    vertextrans->Position[1] = (vertex[0]*ClipMatrix[1] + vertex[1]*ClipMatrix[5] + vertex[2]*ClipMatrix[9] + vertex[3]*ClipMatrix[13]) >> 12;
    vertextrans->Position[2] = (vertex[0]*ClipMatrix[2] + vertex[1]*ClipMatrix[6] + vertex[2]*ClipMatrix[10] + vertex[3]*ClipMatrix[14]) >> 12;
    vertextrans->Position[3] = (vertex[0]*ClipMatrix[3] + vertex[1]*ClipMatrix[7] + vertex[2]*ClipMatrix[11] + vertex[3]*ClipMatrix[15]) >> 12;
#endif

    // this probably shouldn't be.
    // the way color is handled during clipping needs investigation. TODO
    vertextrans->Color[0] = (VertexColor[0] << 12) + 0xFFF;
    vertextrans->Color[1] = (VertexColor[1] << 12) + 0xFFF;
    vertextrans->Color[2] = (VertexColor[2] << 12) + 0xFFF;

    if (__builtin_expect((TexParam >> 30) == 3, 0))
    {
        const s64 vx = (s64)CurVertex[0], vy = (s64)CurVertex[1], vz = (s64)CurVertex[2];
        vertextrans->TexCoords[0] = ((vx*TexMatrix[0] + vy*TexMatrix[4] + vz*TexMatrix[8]) >> 24) + RawTexCoords[0];
        vertextrans->TexCoords[1] = ((vx*TexMatrix[1] + vy*TexMatrix[5] + vz*TexMatrix[9]) >> 24) + RawTexCoords[1];
    }
    else
    {
        vertextrans->TexCoords[0] = TexCoords[0];
        vertextrans->TexCoords[1] = TexCoords[1];
    }

    vertextrans->Clipped = false;

    const u32 nextVIdx = vIdx + 1u;
    VertexNum++;
    VertexNumInPoly = nextVIdx;

    switch (PolygonMode)
    {
    case 0: // triangle
        if (nextVIdx == 3)
        {
            VertexNumInPoly = 0;
            SubmitPolygon();
            NumConsecutivePolygons++;
        }
        break;

    case 1: // quad
        if (nextVIdx == 4)
        {
            VertexNumInPoly = 0;
            SubmitPolygon();
            NumConsecutivePolygons++;
        }
        break;

    case 2: // triangle strip
        if (NumConsecutivePolygons & 1)
        {
            Vertex tmp = TempVertexBuffer[1];
            TempVertexBuffer[1] = TempVertexBuffer[0];
            TempVertexBuffer[0] = tmp;

            VertexNumInPoly = 2;
            SubmitPolygon();
            NumConsecutivePolygons++;

            TempVertexBuffer[1] = TempVertexBuffer[2];
        }
        else if (nextVIdx == 3)
        {
            VertexNumInPoly = 2;
            SubmitPolygon();
            NumConsecutivePolygons++;

            TempVertexBuffer[0] = TempVertexBuffer[1];
            TempVertexBuffer[1] = TempVertexBuffer[2];
        }
        break;

    case 3: // quad strip
        if (nextVIdx == 4)
        {
            Vertex tmp = TempVertexBuffer[3];
            TempVertexBuffer[3] = TempVertexBuffer[2];
            TempVertexBuffer[2] = tmp;

            VertexNumInPoly = 2;
            SubmitPolygon();
            NumConsecutivePolygons++;

            TempVertexBuffer[0] = TempVertexBuffer[3];
            TempVertexBuffer[1] = TempVertexBuffer[2];
        }
        break;
    }

    VertexPipeline = 7;
    AddCycles(3);
}

void GPU3D::CalculateLighting() noexcept
{
    if ((TexParam >> 30) == 2)
    {
        TexCoords[0] = RawTexCoords[0] + (((s64)Normal[0]*TexMatrix[0] + (s64)Normal[1]*TexMatrix[4] + (s64)Normal[2]*TexMatrix[8]) >> 21);
        TexCoords[1] = RawTexCoords[1] + (((s64)Normal[0]*TexMatrix[1] + (s64)Normal[1]*TexMatrix[5] + (s64)Normal[2]*TexMatrix[9]) >> 21);
    }

    const u32 lightMask = CurPolygonAttr & 0xFu;
    if (__builtin_expect(lightMask == 0u, 0))
    {
        VertexColor[0] = MatEmission[0];
        VertexColor[1] = MatEmission[1];
        VertexColor[2] = MatEmission[2];
        NormalPipeline = 7;
        AddCycles(1);
        return;
    }

    s32 normaltrans[3]; // should be 1 bit sign 10 bits frac
    normaltrans[0] = ((Normal[0]*VecMatrix[0] + Normal[1]*VecMatrix[4] + Normal[2]*VecMatrix[8]) << 9) >> 21;
    normaltrans[1] = ((Normal[0]*VecMatrix[1] + Normal[1]*VecMatrix[5] + Normal[2]*VecMatrix[9]) << 9) >> 21;
    normaltrans[2] = ((Normal[0]*VecMatrix[2] + Normal[1]*VecMatrix[6] + Normal[2]*VecMatrix[10]) << 9) >> 21;

    s32 c = 0;
    u32 vtxbuff[3] =
    {
        (u32)MatEmission[0] << 14,
        (u32)MatEmission[1] << 14,
        (u32)MatEmission[2] << 14
    };
    const bool hasSpec = (MatSpecular[0] | MatSpecular[1] | MatSpecular[2]) != 0;
    for (u32 m = lightMask; m; m &= m - 1u)
    {
        const int i = __builtin_ctz(m);

        // (credit to azusa for working out most of the details of the diff. algorithm, and essentially the entire spec. algorithm)
        
        // calculate dot product
        // bottom 9 bits are discarded after multiplying and before adding
        s32 dot = ((LightDirection[i][0]*normaltrans[0]) >> 9) +
                  ((LightDirection[i][1]*normaltrans[1]) >> 9) +
                  ((LightDirection[i][2]*normaltrans[2]) >> 9);

        if (dot > 0) 
        {
            // -- diffuse lighting --
            
            // convert dot to signed 11 bit int
            // then we truncate the result of the multiplications to an unsigned 20 bits before adding to the vtx color
            s32 diffdot = (dot << 21) >> 21;
            vtxbuff[0] += (MatDiffuse[0] * LightColor[i][0] * diffdot) & 0xFFFFF;
            vtxbuff[1] += (MatDiffuse[1] * LightColor[i][1] * diffdot) & 0xFFFFF;
            vtxbuff[2] += (MatDiffuse[2] * LightColor[i][2] * diffdot) & 0xFFFFF;
        }

        if (__builtin_expect(!hasSpec, 1))
        {
            vtxbuff[0] += (MatAmbient[0] << 9) * LightColor[i][0];
            vtxbuff[1] += (MatAmbient[1] << 9) * LightColor[i][1];
            vtxbuff[2] += (MatAmbient[2] << 9) * LightColor[i][2];
            c++;
            continue;
        }

        s32 shinelevel;
        if (dot > 0)
        {
            // -- specular lighting --
            dot += normaltrans[2];
            dot = (dot << 21) >> 21;
            dot = ((dot * dot) >> 10) & 0x3FF;
            shinelevel = ((dot * SpecRecip[i]) >> 8) - (1<<9);

            if (shinelevel < 0) shinelevel = 0;
            else
            {
                shinelevel = (shinelevel << 18) >> 18;
                if (shinelevel < 0) shinelevel = 0;
                else if (shinelevel > 0x1FF) shinelevel = 0x1FF;
            }
        }
        else shinelevel = 0;

        if (UseShininessTable)
        {
            shinelevel >>= 2;
            shinelevel = ShininessTable[shinelevel];
            shinelevel <<= 1;
        }

        vtxbuff[0] += ((MatSpecular[0] * shinelevel) + (MatAmbient[0] << 9)) * LightColor[i][0];
        vtxbuff[1] += ((MatSpecular[1] * shinelevel) + (MatAmbient[1] << 9)) * LightColor[i][1];
        vtxbuff[2] += ((MatSpecular[2] * shinelevel) + (MatAmbient[2] << 9)) * LightColor[i][2];

        c++;
    }

    VertexColor[0] = (vtxbuff[0] >> 14 > 31) ? 31 : (vtxbuff[0] >> 14);
    VertexColor[1] = (vtxbuff[1] >> 14 > 31) ? 31 : (vtxbuff[1] >> 14);
    VertexColor[2] = (vtxbuff[2] >> 14 > 31) ? 31 : (vtxbuff[2] >> 14);

    if (c < 1) c = 1;
    NormalPipeline = 7;
    AddCycles(c);
}


void GPU3D::BoxTest(const u32* params) noexcept
{
    Vertex cube[8];
    Vertex face[10];
    int res;

    AddCycles(254);
    GXStat &= ~(1<<1);

    s16 x0 = (s16)(params[0] & 0xFFFF);
    s16 y0 = ((s32)params[0]) >> 16;
    s16 z0 = (s16)(params[1] & 0xFFFF);
    s16 x1 = ((s32)params[1]) >> 16;
    s16 y1 = (s16)(params[2] & 0xFFFF);
    s16 z1 = ((s32)params[2]) >> 16;

    x1 += x0;
    y1 += y0;
    z1 += z0;

    cube[0].Position[0] = x0; cube[0].Position[1] = y0; cube[0].Position[2] = z0;
    cube[1].Position[0] = x1; cube[1].Position[1] = y0; cube[1].Position[2] = z0;
    cube[2].Position[0] = x1; cube[2].Position[1] = y1; cube[2].Position[2] = z0;
    cube[3].Position[0] = x0; cube[3].Position[1] = y1; cube[3].Position[2] = z0;
    cube[4].Position[0] = x0; cube[4].Position[1] = y1; cube[4].Position[2] = z1;
    cube[5].Position[0] = x0; cube[5].Position[1] = y0; cube[5].Position[2] = z1;
    cube[6].Position[0] = x1; cube[6].Position[1] = y0; cube[6].Position[2] = z1;
    cube[7].Position[0] = x1; cube[7].Position[1] = y1; cube[7].Position[2] = z1;

    UpdateClipMatrix();
    {
        // Factored 64-bit box corner transform: 6 vector multiplies instead of 24 (100% bit-exact).
        s64 tx0[4], tx1[4], ty0[4], ty1[4], tz0[4], tz1[4], tw[4];
        for (int c = 0; c < 4; c++)
        {
            const s64 m0 = ClipMatrix[c];
            const s64 m1 = ClipMatrix[4 + c];
            const s64 m2 = ClipMatrix[8 + c];
            tx0[c] = (s64)x0 * m0;
            tx1[c] = (s64)x1 * m0;
            ty0[c] = (s64)y0 * m1;
            ty1[c] = (s64)y1 * m1;
            tz0[c] = (s64)z0 * m2;
            tz1[c] = (s64)z1 * m2;
            tw[c]  = (s64)0x1000 * ClipMatrix[12 + c];
        }
        for (int c = 0; c < 4; c++)
        {
            const s64 z0w = tz0[c] + tw[c];
            const s64 z1w = tz1[c] + tw[c];
            const s64 y0z0 = ty0[c] + z0w, y1z0 = ty1[c] + z0w;
            const s64 y0z1 = ty0[c] + z1w, y1z1 = ty1[c] + z1w;
            cube[0].Position[c] = (s32)((tx0[c] + y0z0) >> 12);
            cube[1].Position[c] = (s32)((tx1[c] + y0z0) >> 12);
            cube[2].Position[c] = (s32)((tx1[c] + y1z0) >> 12);
            cube[3].Position[c] = (s32)((tx0[c] + y1z0) >> 12);
            cube[4].Position[c] = (s32)((tx0[c] + y1z1) >> 12);
            cube[5].Position[c] = (s32)((tx0[c] + y0z1) >> 12);
            cube[6].Position[c] = (s32)((tx1[c] + y0z1) >> 12);
            cube[7].Position[c] = (s32)((tx1[c] + y1z1) >> 12);
        }
    }

    // ssrecomp: with the widescreen world on, the test is made against the wide view, so
    // that the game also draws what is only visible beside the DS's own picture. This is
    // the one place where widescreen changes what the game itself sees.
    //
    // And against a view a tenth larger every way: the boxes games test are not always
    // the whole of what is drawn (Black 2's rocks and lamp posts beside the stairs up to
    // Aspertia City's lookout went out of the picture's bottom edge a few pixels before
    // they had left it, and the trees and posts at the wide view's sides likewise), so
    // things vanished, or appeared, while still in sight. What is beyond the view is cut
    // off by the clipping as ever: it only costs the geometry engine a little more work.
    if (Wide.Owner == this && Wide.ViewWidth > 256)
    {
        constexpr u64 kRecip10 = (~0ULL) / 10ULL;
        const s64 vw10 = (s64)Wide.ViewWidth * 10;
        if (vw10 > 0 && vw10 <= 0xFFFFFFFFLL)
        {
            const u32 vwDen = (u32)vw10;
            static u32 s_lastVwDen = 0;
            static u64 s_lastVwRecip = 0;
            if (vwDen != s_lastVwDen)
            {
                s_lastVwRecip = (~0ULL) / vwDen;
                s_lastVwDen = vwDen;
            }
            const u64 vwRecip = s_lastVwRecip;
            for (int i = 0; i < 8; i++)
            {
                cube[i].Position[0] = (s32)FastDivS64ByConstU32((s64)cube[i].Position[0] * (256 * 9), (s32)vwDen, vwDen, vwRecip);
                cube[i].Position[1] = (s32)FastDivS64ByConstU32((s64)cube[i].Position[1] * 9, 10, 10u, kRecip10);
            }
        }
        else
        {
            for (int i = 0; i < 8; i++)
            {
                cube[i].Position[0] = (s32)((s64)cube[i].Position[0] * 256 * 9 / vw10);
                cube[i].Position[1] = (s32)((s64)cube[i].Position[1] * 9 / 10);
            }
        }
    }

    // 8-corner outcode early-accept / early-reject (100% equivalent to 6 ClipPolygon<false> calls).
    u32 codes[8];
    u32 all_out = ~0u;
    for (int i = 0; i < 8; i++)
    {
        const s32 x = cube[i].Position[0], y = cube[i].Position[1], z = cube[i].Position[2], w = cube[i].Position[3];
        const u32 c = ((x > w) ? 1u : 0u) | ((x < -w) ? 2u : 0u)
                    | ((y > w) ? 4u : 0u) | ((y < -w) ? 8u : 0u)
                    | ((z > w) ? 16u : 0u) | ((z < -w) ? 32u : 0u);
        codes[i] = c;
        all_out &= c;
    }
    if (all_out != 0)
        return;

    const bool farCull = !(CurPolygonAttr & (1 << 12));
    static constexpr u8 kFaces[6][4] = {
        {0, 1, 2, 3}, // front (-Z)
        {4, 5, 6, 7}, // back (+Z)
        {0, 3, 4, 5}, // left (-X)
        {1, 2, 7, 6}, // right (+X)
        {0, 1, 6, 5}, // bottom (-Y)
        {2, 3, 4, 7}, // top (+Y)
    };
    for (int f = 0; f < 6; f++)
    {
        const u8 i0 = kFaces[f][0], i1 = kFaces[f][1], i2 = kFaces[f][2], i3 = kFaces[f][3];
        const u32 any = codes[i0] | codes[i1] | codes[i2] | codes[i3];
        if (any == 0)
        {
            GXStat |= (1<<1);
            return;
        }
        if ((codes[i0] & codes[i1] & codes[i2] & codes[i3]) != 0)
            continue;
        if (farCull && (any & 16u))
            continue;
        face[0] = cube[i0]; face[1] = cube[i1]; face[2] = cube[i2]; face[3] = cube[i3];
        res = ClipPolygon<false>(*this, face, 4, 0);
        if (res > 0)
        {
            GXStat |= (1<<1);
            return;
        }
    }
}

void GPU3D::PosTest() noexcept
{
    UpdateClipMatrix();
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    int32x4_t r0 = vld1q_s32(&ClipMatrix[0]);
    int32x4_t r1 = vld1q_s32(&ClipMatrix[4]);
    int32x4_t r2 = vld1q_s32(&ClipMatrix[8]);
    int32x4_t r3 = vld1q_s32(&ClipMatrix[12]);
    vst1q_s32(PosTestResult, NEON_Pos3MulMat4(CurVertex, r0, r1, r2, r3));
#else
    s64 vertex[4] = {(s64)CurVertex[0], (s64)CurVertex[1], (s64)CurVertex[2], 0x1000};

    PosTestResult[0] = (vertex[0]*ClipMatrix[0] + vertex[1]*ClipMatrix[4] + vertex[2]*ClipMatrix[8] + vertex[3]*ClipMatrix[12]) >> 12;
    PosTestResult[1] = (vertex[0]*ClipMatrix[1] + vertex[1]*ClipMatrix[5] + vertex[2]*ClipMatrix[9] + vertex[3]*ClipMatrix[13]) >> 12;
    PosTestResult[2] = (vertex[0]*ClipMatrix[2] + vertex[1]*ClipMatrix[6] + vertex[2]*ClipMatrix[10] + vertex[3]*ClipMatrix[14]) >> 12;
    PosTestResult[3] = (vertex[0]*ClipMatrix[3] + vertex[1]*ClipMatrix[7] + vertex[2]*ClipMatrix[11] + vertex[3]*ClipMatrix[15]) >> 12;
#endif

    AddCycles(5);
}

void GPU3D::VecTest(u32 param) noexcept
{
    // TODO: maybe it overwrites the normal registers, too

    s16 normal[3];

    normal[0] = (s16)((param & 0x000003FF) << 6) >> 6;
    normal[1] = (s16)((param & 0x000FFC00) >> 4) >> 6;
    normal[2] = (s16)((param & 0x3FF00000) >> 14) >> 6;

    VecTestResult[0] = (normal[0]*VecMatrix[0] + normal[1]*VecMatrix[4] + normal[2]*VecMatrix[8]) >> 9;
    VecTestResult[1] = (normal[0]*VecMatrix[1] + normal[1]*VecMatrix[5] + normal[2]*VecMatrix[9]) >> 9;
    VecTestResult[2] = (normal[0]*VecMatrix[2] + normal[1]*VecMatrix[6] + normal[2]*VecMatrix[10]) >> 9;

    if (VecTestResult[0] & 0x1000) VecTestResult[0] |= 0xF000;
    if (VecTestResult[1] & 0x1000) VecTestResult[1] |= 0xF000;
    if (VecTestResult[2] & 0x1000) VecTestResult[2] |= 0xF000;

    AddCycles(4);
}



void GPU3D::CmdFIFOWrite(const CmdFIFOEntry& entry) noexcept
{
    if (CmdFIFO.IsEmpty() && !CmdPIPE.IsFull())
    {
        CmdPIPE.WriteUnchecked(entry);
    }
    else
    {
        if (__builtin_expect(CmdFIFO.IsFull(), 0))
        {
            // store it to the stall queue. stall the system.
            // worst case is if a STMxx opcode causes this, which is why our stall queue
            // has 64 entries. this is less complicated than trying to make STMxx stall-able.

            CmdStallQueue.Write(entry);
            NDS.GXFIFOStall();
            return;
        }

        CmdFIFO.WriteUnchecked(entry);
    }

    GXStat |= (1<<27);

    if (__builtin_expect((u32)(entry.Command - 0x11u) <= 1u, 0))
    {
        GXStat |= (1<<14); // push/pop matrix
        NumPushPopCommands++;
    }
    else if (__builtin_expect((u32)(entry.Command - 0x70u) <= 2u, 0))
    {
        GXStat |= (1<<0); // box/pos/vec test
        NumTestCommands++;
    }
}

void GPU3D::CmdFIFOWriteAsync(const CmdFIFOEntry& entry) noexcept
{
    if (__builtin_expect(!CmdStallQueue.IsEmpty() || !g_asyncGeom.StallOverflow.empty(), 0))
    {
        if (!FlushRequest) RunCore<true>();
        if (!CmdStallQueue.IsEmpty() || !g_asyncGeom.StallOverflow.empty())
        {
            if (g_asyncGeom.StallOverflow.empty() && !CmdStallQueue.IsFull())
                CmdStallQueue.Write(entry);
            else
                g_asyncGeom.StallOverflow.push_back(entry);
            return;
        }
    }

    if (CmdFIFO.IsEmpty() && !CmdPIPE.IsFull())
    {
        CmdPIPE.WriteUnchecked(entry);
    }
    else
    {
        if (__builtin_expect(CmdFIFO.IsFull(), 0))
        {
            if (!FlushRequest) RunCore<true>();
            if (__builtin_expect(CmdFIFO.IsFull(), 0))
            {
                if (g_asyncGeom.StallOverflow.empty() && !CmdStallQueue.IsFull())
                    CmdStallQueue.Write(entry);
                else
                    g_asyncGeom.StallOverflow.push_back(entry);
                return;
            }
        }
        CmdFIFO.WriteUnchecked(entry);
    }

    GXStat |= (1<<27);
    if (__builtin_expect((u32)(entry.Command - 0x11u) <= 1u, 0))
    {
        GXStat |= (1<<14);
        NumPushPopCommands++;
    }
    else if (__builtin_expect((u32)(entry.Command - 0x70u) <= 2u, 0))
    {
        GXStat |= (1<<0);
        NumTestCommands++;
    }
}

void GPU3D::CmdFIFOReadSlow() noexcept
{
    if (!CmdStallQueue.IsEmpty())
    {
        while (!CmdStallQueue.IsEmpty())
        {
            if (CmdFIFO.IsFull()) break;
            CmdFIFOEntry entry = CmdStallQueue.Read();
            CmdFIFOWrite(entry);
        }

        if (CmdStallQueue.IsEmpty())
            NDS.GXFIFOUnstall();
    }

    if ((NDS.GXFIFODMAMask & ~NDS.CPUStop) != 0 && CmdFIFO.Level() < 128)
        NDS.CheckDMAs(0, 0x07);
    if ((GXStat >> 30) != 0 || (NDS.IF[0] & (1u << IRQ_GXFIFO)))
        CheckFIFOIRQ();
}

GPU3D::CmdFIFOEntry GPU3D::CmdFIFORead() noexcept
{
    CmdFIFOEntry ret = CmdPIPE.ReadUnchecked(); // both callers have checked the pipe

    if (CmdPIPE.Level() <= 2)
    {
        if (!CmdFIFO.IsEmpty())
            CmdPIPE.WriteUnchecked(CmdFIFO.ReadUnchecked());
        if (!CmdFIFO.IsEmpty())
            CmdPIPE.WriteUnchecked(CmdFIFO.ReadUnchecked());

        if (!IsAsyncGeomActive())
        {
            if (__builtin_expect(!CmdStallQueue.IsEmpty() ||
                ((NDS.GXFIFODMAMask & ~NDS.CPUStop) != 0 && CmdFIFO.Level() < 128) ||
                (GXStat >> 30) != 0 || (NDS.IF[0] & (1u << IRQ_GXFIFO)) != 0, 0))
            {
                CmdFIFOReadSlow();
            }
        }
        else if (__builtin_expect(!CmdStallQueue.IsEmpty() || !g_asyncGeom.StallOverflow.empty(), 0))
        {
            g_asyncGeom.DrainStall(*this);
        }
    }

    return ret;
}

void GPU3D::ExecuteCommand() noexcept
{
    ExecuteCommandEntry(CmdFIFORead());
}

void GPU3D::ExecuteCommandEntry(CmdFIFOEntry entry) noexcept
{

    //printf("FIFO: processing %02X %08X. Levels: FIFO=%d, PIPE=%d\n", entry.Command, entry.Param, CmdFIFO->Level(), CmdPIPE->Level());

    // each FIFO entry takes 1 cycle to be processed
    // commands (presumably) run when all the needed parameters have been read
    // which is where we add the remaining cycles if any

    u32 paramsRequiredCount = CmdNumParams[entry.Command];
    if (paramsRequiredCount <= 1)
    {
        // fast path for command which only have a single parameter

        // ssrecomp: every FIFO entry carries its command, so one that arrives while another
        // command still waits for parameters means that command lost some (dropped by the
        // old 64-entry stall queue, and kept in savestates made then). Without this, every
        // later command took its neighbour's parameters until another loss happened to undo
        // it; a valid command stream never gets here.
        ExecParamCount = 0;

        /*printf("[GXS:%08X] 0x%02X,  0x%08X", GXStat, entry.Command, entry.Param);*/

        switch (entry.Command)
        {
        case 0x10: // matrix mode
            VertexPipelineCmdDelayed4();
            MatrixMode = entry.Param & 0x3;
            break;

        case 0x11: // push matrix
            VertexPipelineCmdDelayed4();
            NumPushPopCommands--;
            if (MatrixMode == 0)
            {
                if (ProjMatrixStackPointer > 0) GXStat |= (1<<15);

                memcpy(ProjMatrixStack, ProjMatrix, 16*4);
                ProjMatrixStackPointer++;
                ProjMatrixStackPointer &= 0x1;
            }
            else if (MatrixMode == 3)
            {
                if (TexMatrixStackPointer > 0) GXStat |= (1<<15);

                memcpy(TexMatrixStack, TexMatrix, 16*4);
                TexMatrixStackPointer++;
                TexMatrixStackPointer &= 0x1;
            }
            else
            {
                if (PosMatrixStackPointer > 30) GXStat |= (1<<15);

                memcpy(PosMatrixStack[PosMatrixStackPointer & 0x1F], PosMatrix, 16*4);
                memcpy(VecMatrixStack[PosMatrixStackPointer & 0x1F], VecMatrix, 16*4);
                PosMatrixStackPointer++;
                PosMatrixStackPointer &= 0x3F;
            }
            AddCycles(16);
            break;

        case 0x12: // pop matrix
            VertexPipelineCmdDelayed4();
            NumPushPopCommands--;
            if (MatrixMode == 0)
            {
                if (ProjMatrixStackPointer == 0) GXStat |= (1<<15);

                ProjMatrixStackPointer--;
                ProjMatrixStackPointer &= 0x1;
                memcpy(ProjMatrix, ProjMatrixStack, 16*4);
                ClipMatrixDirty = true;
                AddCycles(35);
            }
            else if (MatrixMode == 3)
            {
                if (TexMatrixStackPointer == 0) GXStat |= (1<<15);

                TexMatrixStackPointer--;
                TexMatrixStackPointer &= 0x1;
                memcpy(TexMatrix, TexMatrixStack, 16*4);
                AddCycles(17);
            }
            else
            {
                s32 offset = (s32)(entry.Param << 26) >> 26;
                PosMatrixStackPointer -= offset;
                PosMatrixStackPointer &= 0x3F;

                if (PosMatrixStackPointer > 30) GXStat |= (1<<15);

                memcpy(PosMatrix, PosMatrixStack[PosMatrixStackPointer & 0x1F], 16*4);
                memcpy(VecMatrix, VecMatrixStack[PosMatrixStackPointer & 0x1F], 16*4);
                ClipMatrixDirty = true;
                AddCycles(35);
            }
            break;

        case 0x13: // store matrix
            VertexPipelineCmdDelayed4();
            if (MatrixMode == 0)
            {
                memcpy(ProjMatrixStack, ProjMatrix, 16*4);
            }
            else if (MatrixMode == 3)
            {
                memcpy(TexMatrixStack, TexMatrix, 16*4);
            }
            else
            {
                u32 addr = entry.Param & 0x1F;
                if (addr > 30) GXStat |= (1<<15);

                memcpy(PosMatrixStack[addr], PosMatrix, 16*4);
                memcpy(VecMatrixStack[addr], VecMatrix, 16*4);
            }
            AddCycles(16);
            break;

        case 0x14: // restore matrix
            VertexPipelineCmdDelayed4();
            if (MatrixMode == 0)
            {
                memcpy(ProjMatrix, ProjMatrixStack, 16*4);
                ClipMatrixDirty = true;
                AddCycles(35);
            }
            else if (MatrixMode == 3)
            {
                memcpy(TexMatrix, TexMatrixStack, 16*4);
                AddCycles(17);
            }
            else
            {
                u32 addr = entry.Param & 0x1F;
                if (addr > 30) GXStat |= (1<<15);

                memcpy(PosMatrix, PosMatrixStack[addr], 16*4);
                memcpy(VecMatrix, VecMatrixStack[addr], 16*4);
                ClipMatrixDirty = true;
                AddCycles(35);
            }
            break;

        case 0x15: // identity
            VertexPipelineCmdDelayed4();
            if (MatrixMode == 0)
            {
                MatrixLoadIdentity(ProjMatrix);
                ClipMatrixDirty = true;
                AddCycles(18);
            }
            else if (MatrixMode == 3)
                MatrixLoadIdentity(TexMatrix);
            else
            {
                MatrixLoadIdentity(PosMatrix);
                if (MatrixMode == 2)
                    MatrixLoadIdentity(VecMatrix);
                ClipMatrixDirty = true;
                AddCycles(18);
            }
            break;

        case 0x20: // vertex color
            VertexPipelineCmdDelayed6();
            {
                u32 c = entry.Param;
                u32 r = c & 0x1F;
                u32 g = (c >> 5) & 0x1F;
                u32 b = (c >> 10) & 0x1F;
                VertexColor[0] = r;
                VertexColor[1] = g;
                VertexColor[2] = b;
            }
            break;

        case 0x21: // normal
            VertexPipelineCmdDelayed4();
            Normal[0] = (s16)((entry.Param & 0x000003FF) << 6) >> 6;
            Normal[1] = (s16)((entry.Param & 0x000FFC00) >> 4) >> 6;
            Normal[2] = (s16)((entry.Param & 0x3FF00000) >> 14) >> 6;
            CalculateLighting();
            break;

        case 0x22: // texcoord
            VertexPipelineCmdDelayed4();
            RawTexCoords[0] = entry.Param & 0xFFFF;
            RawTexCoords[1] = entry.Param >> 16;
            if ((TexParam >> 30) == 1)
            {
                TexCoords[0] = (RawTexCoords[0]*TexMatrix[0] + RawTexCoords[1]*TexMatrix[4] + TexMatrix[8] + TexMatrix[12]) >> 12;
                TexCoords[1] = (RawTexCoords[0]*TexMatrix[1] + RawTexCoords[1]*TexMatrix[5] + TexMatrix[9] + TexMatrix[13]) >> 12;
            }
            else
            {
                TexCoords[0] = RawTexCoords[0];
                TexCoords[1] = RawTexCoords[1];
            }
            break;

        case 0x24: // 10-bit vertex
            VertexPipelineSubmitCmd();
            CurVertex[0] = (entry.Param & 0x000003FF) << 6;
            CurVertex[1] = (entry.Param & 0x000FFC00) >> 4;
            CurVertex[2] = (entry.Param & 0x3FF00000) >> 14;
            SubmitVertex();
            break;

        case 0x25: // vertex XY
            VertexPipelineSubmitCmd();
            CurVertex[0] = entry.Param & 0xFFFF;
            CurVertex[1] = entry.Param >> 16;
            SubmitVertex();
            break;

        case 0x26: // vertex XZ
            VertexPipelineSubmitCmd();
            CurVertex[0] = entry.Param & 0xFFFF;
            CurVertex[2] = entry.Param >> 16;
            SubmitVertex();
            break;

        case 0x27: // vertex YZ
            VertexPipelineSubmitCmd();
            CurVertex[1] = entry.Param & 0xFFFF;
            CurVertex[2] = entry.Param >> 16;
            SubmitVertex();
            break;

        case 0x28: // 10-bit delta vertex
            VertexPipelineSubmitCmd();
            CurVertex[0] += (s16)((entry.Param & 0x000003FF) << 6) >> 6;
            CurVertex[1] += (s16)((entry.Param & 0x000FFC00) >> 4) >> 6;
            CurVertex[2] += (s16)((entry.Param & 0x3FF00000) >> 14) >> 6;
            SubmitVertex();
            break;

        case 0x29: // polygon attributes
            VertexPipelineCmdDelayed8();
            PolygonAttr = entry.Param;
            break;

        case 0x2A: // texture param
            VertexPipelineCmdDelayed8();
            TexParam = entry.Param;
            break;

        case 0x2B: // texture palette
            VertexPipelineCmdDelayed8();
            TexPalette = entry.Param & 0x1FFF;
            break;

        case 0x30: // diffuse/ambient material
            VertexPipelineCmdDelayed6();
            MatDiffuse[0] = entry.Param & 0x1F;
            MatDiffuse[1] = (entry.Param >> 5) & 0x1F;
            MatDiffuse[2] = (entry.Param >> 10) & 0x1F;
            MatAmbient[0] = (entry.Param >> 16) & 0x1F;
            MatAmbient[1] = (entry.Param >> 21) & 0x1F;
            MatAmbient[2] = (entry.Param >> 26) & 0x1F;
            if (entry.Param & 0x8000)
            {
                VertexColor[0] = MatDiffuse[0];
                VertexColor[1] = MatDiffuse[1];
                VertexColor[2] = MatDiffuse[2];
            }
            AddCycles(3);
            break;

        case 0x31: // specular/emission material
            VertexPipelineCmdDelayed6();
            MatSpecular[0] = entry.Param & 0x1F;
            MatSpecular[1] = (entry.Param >> 5) & 0x1F;
            MatSpecular[2] = (entry.Param >> 10) & 0x1F;
            MatEmission[0] = (entry.Param >> 16) & 0x1F;
            MatEmission[1] = (entry.Param >> 21) & 0x1F;
            MatEmission[2] = (entry.Param >> 26) & 0x1F;
            UseShininessTable = (entry.Param & 0x8000) != 0;
            AddCycles(3);
            break;

        case 0x32: // light direction
            StallPolygonPipeline(8 + 1,  2); // 0x32 can run 6 cycles after a vertex
            {
                u32 l = entry.Param >> 30;
                s16 dir[3];
                dir[0] = (s16)((entry.Param & 0x000003FF) << 6) >> 6;
                dir[1] = (s16)((entry.Param & 0x000FFC00) >> 4) >> 6;
                dir[2] = (s16)((entry.Param & 0x3FF00000) >> 14) >> 6;
                // the order of operations here is very specific: discard bottom 12 bits -> negate -> then sign extend to convert to 11 bit signed int
                // except for when used to calculate the specular reciprocal; then it's: sign extend -> discard lsb -> negate.
                LightDirection[l][0] = (-((dir[0]*VecMatrix[0] + dir[1]*VecMatrix[4] + dir[2]*VecMatrix[8] ) >> 12) << 21) >> 21;
                LightDirection[l][1] = (-((dir[0]*VecMatrix[1] + dir[1]*VecMatrix[5] + dir[2]*VecMatrix[9] ) >> 12) << 21) >> 21;
                LightDirection[l][2] = (-((dir[0]*VecMatrix[2] + dir[1]*VecMatrix[6] + dir[2]*VecMatrix[10]) >> 12) << 21) >> 21;
                s32 den =              -(((dir[0]*VecMatrix[2] + dir[1]*VecMatrix[6] + dir[2]*VecMatrix[10]) << 9) >> 21) + (1<<9);

                if (den == 0) SpecRecip[l] = 0;
                else SpecRecip[l] = (1<<18) / den;
            }
            AddCycles(5);
            break;

        case 0x33: // light color
            VertexPipelineCmdDelayed8();
            {
                u32 l = entry.Param >> 30;
                LightColor[l][0] = entry.Param & 0x1F;
                LightColor[l][1] = (entry.Param >> 5) & 0x1F;
                LightColor[l][2] = (entry.Param >> 10) & 0x1F;
            }
            AddCycles(1);
            break;

        case 0x40: // begin polygons
            StallPolygonPipeline(1, 0);
            // TODO: check if there was a polygon being defined but incomplete
            // such cases seem to freeze the GPU
            PolygonMode = entry.Param & 0x3;
            VertexNum = 0;
            VertexNumInPoly = 0;
            NumConsecutivePolygons = 0;
            LastStripPolygon = NULL;
            CurPolygonAttr = PolygonAttr;
            break;

        case 0x41: // end polygons
            VertexPipelineCmdDelayed8();
            // TODO: research this?
            // it doesn't seem to have any effect whatsoever, but
            // its timing characteristics are different from those of other
            // no-op commands
            break;

        case 0x50: // flush
            VertexPipelineCmdDelayed4();
            FlushRequest = 1;
            FlushAttributes = entry.Param & 0x3;
            CycleCount = 325;
            // probably safe to just reset all pipelines
            // but needs checked
            VertexPipeline = 0;
            NormalPipeline = 0;
            PolygonPipeline = 0;
            VertexSlotCounter = 0;
            VertexSlotsFree = 1;
            break;

        case 0x60: // viewport x1,y1,x2,y2
            VertexPipelineCmdDelayed8();
            // note: viewport Y coordinates are upside-down
            Viewport[0] = entry.Param & 0xFF;                             // x0
            Viewport[1] = (191 - ((entry.Param >> 8) & 0xFF)) & 0xFF;     // y0
            Viewport[2] = (entry.Param >> 16) & 0xFF;                     // x1
            Viewport[3] = (191 - (entry.Param >> 24)) & 0xFF;             // y1
            Viewport[4] = (Viewport[2] - Viewport[0] + 1) & 0x1FF;          // width
            Viewport[5] = (Viewport[1] - Viewport[3] + 1) & 0xFF;           // height
            break;

        case 0x72: // vec test
            VertexPipelineCmdDelayed6();
            NumTestCommands--;
            VecTest(entry.Param);
            break;

        default:
            VertexPipelineCmdDelayed4();
            //printf("!! UNKNOWN GX COMMAND %02X %08X\n", entry.Command, entry.Param);
            break;
        }
    }
    else
    {
        if (ExecParamCount && ExecCommand != 0xFF && entry.Command != ExecCommand)
            ExecParamCount = 0; // the same as above
        ExecCommand = entry.Command;
        ExecParams[ExecParamCount] = entry.Param;
        ExecParamCount++;

        if (ExecParamCount == 1)
        {
            // delay the first command entry as needed
            switch (entry.Command)
            {
            // commands that stall the polygon pipeline
            case 0x23: VertexPipelineSubmitCmd(); break;
            case 0x34:
            case 0x71:
                VertexPipelineCmdDelayed8();
                break;
            case 0x70: StallPolygonPipeline(10 + 1, 0); break;
            default: VertexPipelineCmdDelayed4(); break;
            }
        }
        else
        {
            AddCycles(1);
        }

        // Batch-pop remaining queued parameters of this multi-param command in one pass
        // while CycleCount <= 0 (exact cycle/DMA/IRQ equivalence with looping through Run()).
        while (ExecParamCount < paramsRequiredCount && CycleCount <= 0 && !CmdPIPE.IsEmpty())
        {
            if (NumPushPopCommands == 0) GXStat &= ~(1<<14);
            if (NumTestCommands == 0)    GXStat &= ~(1<<0);
            if (__builtin_expect(CmdPIPE.Peek().Command != ExecCommand, 0))
                break;
            CmdFIFOEntry next = CmdFIFORead();
            ExecParams[ExecParamCount++] = next.Param;
            AddCycles(1);
        }

        if (ExecParamCount >= paramsRequiredCount)
        {
            ExecParamCount = 0;

            switch (entry.Command)
                {
                case 0x16: // load 4x4
                    if (MatrixMode == 0)
                    {
                        MatrixLoad4x4(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(18);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixLoad4x4(TexMatrix, (s32*)ExecParams);
                        AddCycles(10);
                    }
                    else
                    {
                        MatrixLoad4x4(PosMatrix, (s32*)ExecParams);
                        if (MatrixMode == 2)
                            MatrixLoad4x4(VecMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(18);
                    }
                    break;

                case 0x17: // load 4x3
                    if (MatrixMode == 0)
                    {
                        MatrixLoad4x3(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(18);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixLoad4x3(TexMatrix, (s32*)ExecParams);
                        AddCycles(7);
                    }
                    else
                    {
                        MatrixLoad4x3(PosMatrix, (s32*)ExecParams);
                        if (MatrixMode == 2)
                            MatrixLoad4x3(VecMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(18);
                    }
                    break;

                case 0x18: // mult 4x4
                    if (MatrixMode == 0)
                    {
                        MatrixMult4x4(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(35 - 16);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixMult4x4(TexMatrix, (s32*)ExecParams);
                        AddCycles(33 - 16);
                    }
                    else
                    {
                        MatrixMult4x4(PosMatrix, (s32*)ExecParams);
                        if (MatrixMode == 2)
                        {
                            MatrixMult4x4(VecMatrix, (s32*)ExecParams);
                            AddCycles(35 + 30 - 16);
                        }
                        else AddCycles(35 - 16);
                        ClipMatrixDirty = true;
                    }
                    break;

                case 0x19: // mult 4x3
                    if (MatrixMode == 0)
                    {
                        MatrixMult4x3(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(35 - 12);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixMult4x3(TexMatrix, (s32*)ExecParams);
                        AddCycles(33 - 12);
                    }
                    else
                    {
                        MatrixMult4x3(PosMatrix, (s32*)ExecParams);
                        if (MatrixMode == 2)
                        {
                            MatrixMult4x3(VecMatrix, (s32*)ExecParams);
                            AddCycles(35 + 30 - 12);
                        }
                        else AddCycles(35 - 12);
                        ClipMatrixDirty = true;
                    }
                    break;

                case 0x1A: // mult 3x3
                    if (MatrixMode == 0)
                    {
                        MatrixMult3x3(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(35 - 9);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixMult3x3(TexMatrix, (s32*)ExecParams);
                        AddCycles(33 - 9);
                    }
                    else
                    {
                        MatrixMult3x3(PosMatrix, (s32*)ExecParams);
                        if (MatrixMode == 2)
                        {
                            MatrixMult3x3(VecMatrix, (s32*)ExecParams);
                            AddCycles(35 + 30 - 9);
                        }
                        else AddCycles(35 - 9);
                        ClipMatrixDirty = true;
                    }
                    break;

                case 0x1B: // scale
                    if (MatrixMode == 0)
                    {
                        MatrixScale(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(35 - 3);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixScale(TexMatrix, (s32*)ExecParams);
                        AddCycles(33 - 3);
                    }
                    else
                    {
                        MatrixScale(PosMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(35 - 3);
                    }
                    break;

                case 0x1C: // translate
                    if (MatrixMode == 0)
                    {
                        MatrixTranslate(ProjMatrix, (s32*)ExecParams);
                        ClipMatrixDirty = true;
                        AddCycles(35 - 3);
                    }
                    else if (MatrixMode == 3)
                    {
                        MatrixTranslate(TexMatrix, (s32*)ExecParams);
                        AddCycles(33 - 3);
                    }
                    else
                    {
                        MatrixTranslate(PosMatrix, (s32*)ExecParams);
                        if (MatrixMode == 2)
                        {
                            MatrixTranslate(VecMatrix, (s32*)ExecParams);
                            AddCycles(35 + 30 - 3);
                        }
                        else AddCycles(35 - 3);
                        ClipMatrixDirty = true;
                    }
                    break;

                case 0x23: // full vertex
                    CurVertex[0] = ExecParams[0] & 0xFFFF;
                    CurVertex[1] = ExecParams[0] >> 16;
                    CurVertex[2] = ExecParams[1] & 0xFFFF;
                    SubmitVertex();
                    break;

                case 0x34: // shininess table
                    {
                        for (int i = 0; i < 128; i += 4)
                        {
                            u32 val = ExecParams[i >> 2];
                            ShininessTable[i + 0] = val & 0xFF;
                            ShininessTable[i + 1] = (val >> 8) & 0xFF;
                            ShininessTable[i + 2] = (val >> 16) & 0xFF;
                            ShininessTable[i + 3] = val >> 24;
                        }
                    }
                    break;

                case 0x71: // pos test
                    NumTestCommands -= 2;
                    CurVertex[0] = ExecParams[0] & 0xFFFF;
                    CurVertex[1] = ExecParams[0] >> 16;
                    CurVertex[2] = ExecParams[1] & 0xFFFF;
                    PosTest();
                    break;

                case 0x70: // box test
                    NumTestCommands -= 3;
                    BoxTest(ExecParams);
                    break;

                default:
                    __builtin_unreachable();
                }
        }
    }
}

s32 GPU3D::CyclesToRunFor() const noexcept
{
    if (CycleCount < 0) return 0;
    return CycleCount;
}

void GPU3D::FinishWork(s32 cycles) noexcept
{
    AddCycles(cycles);
    if (NormalPipeline)
        NormalPipeline -= std::min(NormalPipeline, cycles);

    CycleCount = 0;

    if (VertexPipeline || NormalPipeline || PolygonPipeline)
        return;

    GXStat &= ~(1<<27);
}

template<bool AsyncMode>
void GPU3D::RunCore() noexcept
{
    if constexpr (!AsyncMode)
    {
        SsrProf::Scope prof(SsrProf::Geometry); // ssrecomp
        const u64 now = __builtin_expect(NDS.ARM9ClockShift == 1, 1)
            ? (NDS.ARM9Timestamp >> 1)
            : (NDS.ARM9Timestamp >> NDS.ARM9ClockShift);
        if (!GeometryEnabled || FlushRequest ||
            (CmdPIPE.IsEmpty() && !(GXStat & (1<<27))))
        {
            Timestamp = now;
            return;
        }

        s32 cycles = (s32)(now - Timestamp);
        CycleCount -= cycles;
        Timestamp = now;
    }
    else
    {
        if (!GeometryEnabled || FlushRequest ||
            (CmdPIPE.IsEmpty() && !(GXStat & (1<<27))))
        {
            return;
        }
        CycleCount = -0x1000000;
    }

    if (CycleCount <= 0)
    {
        // Keep ClipMatrix rows hot in NEON registers across long vertex streams!
        bool clipLoaded = false;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        int32x4_t cm0{}, cm1{}, cm2{}, cm3{};
#endif
        const bool hiddenSkipActive = HiddenSkipDSGeom && !InReplay;
        const bool wideSkipActive = hiddenSkipActive || (WideSkipDSGeom && (Wide.Owner == this) && !InReplay);

        auto copyWideVert = [](Vertex& d, const Vertex& s) noexcept {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            vst1q_s32(d.Position, vld1q_s32(s.Position));
            vst1q_s32(d.Color, vld1q_s32(s.Color));
#else
            memcpy(&d, &s, 32);
#endif
        };

        auto submitVertexFast = [&]() noexcept {
            const u32 vIdx = VertexNumInPoly;
            if (!hiddenSkipActive)
            {
                Vertex* vertextrans = &TempVertexBuffer[vIdx];

                if (__builtin_expect(!clipLoaded || ClipMatrixDirty, 0))
                {
                    UpdateClipMatrix();
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                    cm0 = vld1q_s32(&ClipMatrix[0]);
                    cm1 = vld1q_s32(&ClipMatrix[4]);
                    cm2 = vld1q_s32(&ClipMatrix[8]);
                    cm3 = vld1q_s32(&ClipMatrix[12]);
#endif
                    clipLoaded = true;
                }
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                vst1q_s32(vertextrans->Position, NEON_Pos3MulMat4(CurVertex, cm0, cm1, cm2, cm3));
#else
                const s64 vx = (s64)CurVertex[0], vy = (s64)CurVertex[1], vz = (s64)CurVertex[2];
                vertextrans->Position[0] = (vx*ClipMatrix[0] + vy*ClipMatrix[4] + vz*ClipMatrix[8] + ((s64)ClipMatrix[12] << 12)) >> 12;
                vertextrans->Position[1] = (vx*ClipMatrix[1] + vy*ClipMatrix[5] + vz*ClipMatrix[9] + ((s64)ClipMatrix[13] << 12)) >> 12;
                vertextrans->Position[2] = (vx*ClipMatrix[2] + vy*ClipMatrix[6] + vz*ClipMatrix[10] + ((s64)ClipMatrix[14] << 12)) >> 12;
                vertextrans->Position[3] = (vx*ClipMatrix[3] + vy*ClipMatrix[7] + vz*ClipMatrix[11] + ((s64)ClipMatrix[15] << 12)) >> 12;
#endif
                vertextrans->Color[0] = (VertexColor[0] << 12) + 0xFFF;
                vertextrans->Color[1] = (VertexColor[1] << 12) + 0xFFF;
                vertextrans->Color[2] = (VertexColor[2] << 12) + 0xFFF;

                if (__builtin_expect((TexParam >> 30) == 3, 0))
                {
                    const s64 tx = (s64)CurVertex[0], ty = (s64)CurVertex[1], tz = (s64)CurVertex[2];
                    vertextrans->TexCoords[0] = ((tx*TexMatrix[0] + ty*TexMatrix[4] + tz*TexMatrix[8]) >> 24) + RawTexCoords[0];
                    vertextrans->TexCoords[1] = ((tx*TexMatrix[1] + ty*TexMatrix[5] + tz*TexMatrix[9]) >> 24) + RawTexCoords[1];
                }
                else
                {
                    vertextrans->TexCoords[0] = TexCoords[0];
                    vertextrans->TexCoords[1] = TexCoords[1];
                }
                vertextrans->Clipped = false;
            }

            const u32 nextVIdx = vIdx + 1u;
            VertexNum++;
            VertexNumInPoly = nextVIdx;

            auto emitPoly = [&]() noexcept {
                if (wideSkipActive) SubmitPolygonWideSkip();
                else SubmitPolygon();
            };

            switch (PolygonMode)
            {
            case 0:
                if (nextVIdx == 3) { VertexNumInPoly = 0; emitPoly(); NumConsecutivePolygons++; }
                break;
            case 1:
                if (nextVIdx == 4) { VertexNumInPoly = 0; emitPoly(); NumConsecutivePolygons++; }
                break;
            case 2:
                if (NumConsecutivePolygons & 1)
                {
                    if (!hiddenSkipActive)
                    {
                        if (wideSkipActive)
                        {
                            Vertex tmp;
                            copyWideVert(tmp, TempVertexBuffer[1]);
                            copyWideVert(TempVertexBuffer[1], TempVertexBuffer[0]);
                            copyWideVert(TempVertexBuffer[0], tmp);
                        }
                        else
                        {
                            Vertex tmp = TempVertexBuffer[1];
                            TempVertexBuffer[1] = TempVertexBuffer[0];
                            TempVertexBuffer[0] = tmp;
                        }
                    }
                    VertexNumInPoly = 2;
                    emitPoly();
                    NumConsecutivePolygons++;
                    if (!hiddenSkipActive)
                    {
                        if (wideSkipActive) copyWideVert(TempVertexBuffer[1], TempVertexBuffer[2]);
                        else TempVertexBuffer[1] = TempVertexBuffer[2];
                    }
                }
                else if (nextVIdx == 3)
                {
                    VertexNumInPoly = 2;
                    emitPoly();
                    NumConsecutivePolygons++;
                    if (!hiddenSkipActive)
                    {
                        if (wideSkipActive)
                        {
                            copyWideVert(TempVertexBuffer[0], TempVertexBuffer[1]);
                            copyWideVert(TempVertexBuffer[1], TempVertexBuffer[2]);
                        }
                        else
                        {
                            TempVertexBuffer[0] = TempVertexBuffer[1];
                            TempVertexBuffer[1] = TempVertexBuffer[2];
                        }
                    }
                }
                break;
            case 3:
                if (nextVIdx == 4)
                {
                    if (!hiddenSkipActive)
                    {
                        if (wideSkipActive)
                        {
                            Vertex tmp;
                            copyWideVert(tmp, TempVertexBuffer[3]);
                            copyWideVert(TempVertexBuffer[3], TempVertexBuffer[2]);
                            copyWideVert(TempVertexBuffer[2], tmp);
                        }
                        else
                        {
                            Vertex tmp = TempVertexBuffer[3];
                            TempVertexBuffer[3] = TempVertexBuffer[2];
                            TempVertexBuffer[2] = tmp;
                        }
                    }
                    VertexNumInPoly = 2;
                    emitPoly();
                    NumConsecutivePolygons++;
                    if (!hiddenSkipActive)
                    {
                        if (wideSkipActive)
                        {
                            copyWideVert(TempVertexBuffer[0], TempVertexBuffer[3]);
                            copyWideVert(TempVertexBuffer[1], TempVertexBuffer[2]);
                        }
                        else
                        {
                            TempVertexBuffer[0] = TempVertexBuffer[3];
                            TempVertexBuffer[1] = TempVertexBuffer[2];
                        }
                    }
                }
                break;
            }
            if constexpr (!AsyncMode)
            {
                VertexPipeline = 7;
                AddCycles(3);
            }
        };

        while ((AsyncMode || CycleCount <= 0) && !CmdPIPE.IsEmpty() && !FlushRequest)
        {
            if (__builtin_expect((GXStat & ((1u << 14) | (1u << 0))) != 0u, 0))
            {
                if (NumPushPopCommands == 0) GXStat &= ~(1u << 14);
                if (NumTestCommands == 0)    GXStat &= ~(1u << 0);
            }

            CmdFIFOEntry entry = CmdPIPE.ReadUnchecked();
            if (CmdPIPE.Level() <= 2)
            {
                if (!CmdFIFO.IsEmpty())
                    CmdPIPE.WriteUnchecked(CmdFIFO.ReadUnchecked());
                if (!CmdFIFO.IsEmpty())
                    CmdPIPE.WriteUnchecked(CmdFIFO.ReadUnchecked());

                if constexpr (!AsyncMode)
                {
                    if (__builtin_expect(!CmdStallQueue.IsEmpty() ||
                        ((NDS.GXFIFODMAMask & ~NDS.CPUStop) != 0 && CmdFIFO.Level() < 128) ||
                        (GXStat >> 30) != 0 || (NDS.IF[0] & (1u << IRQ_GXFIFO)) != 0, 0))
                    {
                        CmdFIFOReadSlow();
                    }
                }
                else if (__builtin_expect(!CmdStallQueue.IsEmpty() || !g_asyncGeom.StallOverflow.empty(), 0))
                {
                    g_asyncGeom.DrainStall(*this);
                }
            }

            // Direct inline dispatch for hot 0/1-param vertex-stream commands (~85% of GX traffic).
            switch (entry.Command)
            {
            case 0x22: // TEXCOORD (41% of all commands!)
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed4();
                RawTexCoords[0] = (s16)(entry.Param & 0xFFFF);
                RawTexCoords[1] = (s16)(entry.Param >> 16);
                if (__builtin_expect((TexParam >> 30) == 1, 0))
                {
                    TexCoords[0] = (RawTexCoords[0]*TexMatrix[0] + RawTexCoords[1]*TexMatrix[4] + TexMatrix[8] + TexMatrix[12]) >> 12;
                    TexCoords[1] = (RawTexCoords[0]*TexMatrix[1] + RawTexCoords[1]*TexMatrix[5] + TexMatrix[9] + TexMatrix[13]) >> 12;
                }
                else
                {
                    TexCoords[0] = RawTexCoords[0];
                    TexCoords[1] = RawTexCoords[1];
                }
                break;

            case 0x25: // VTX_XY
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineSubmitCmd();
                CurVertex[0] = (s16)(entry.Param & 0xFFFF);
                CurVertex[1] = (s16)(entry.Param >> 16);
                submitVertexFast();
                break;

            case 0x26: // VTX_XZ
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineSubmitCmd();
                CurVertex[0] = (s16)(entry.Param & 0xFFFF);
                CurVertex[2] = (s16)(entry.Param >> 16);
                submitVertexFast();
                break;

            case 0x27: // VTX_YZ
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineSubmitCmd();
                CurVertex[1] = (s16)(entry.Param & 0xFFFF);
                CurVertex[2] = (s16)(entry.Param >> 16);
                submitVertexFast();
                break;

            case 0x24: // VTX_10
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineSubmitCmd();
                CurVertex[0] = (s16)((entry.Param & 0x000003FF) << 6);
                CurVertex[1] = (s16)((entry.Param & 0x000FFC00) >> 4);
                CurVertex[2] = (s16)((entry.Param & 0x3FF00000) >> 14);
                submitVertexFast();
                break;

            case 0x28: // VTX_DIFF
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineSubmitCmd();
                CurVertex[0] += (s16)((entry.Param & 0x000003FF) << 6) >> 6;
                CurVertex[1] += (s16)((entry.Param & 0x000FFC00) >> 4) >> 6;
                CurVertex[2] += (s16)((entry.Param & 0x3FF00000) >> 14) >> 6;
                submitVertexFast();
                break;

            case 0x21: // NORMAL
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed4();
                Normal[0] = (s16)((entry.Param & 0x000003FF) << 6) >> 6;
                Normal[1] = (s16)((entry.Param & 0x000FFC00) >> 4) >> 6;
                Normal[2] = (s16)((entry.Param & 0x3FF00000) >> 14) >> 6;
                CalculateLighting();
                break;

            case 0x20: // COLOR
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed6();
                VertexColor[0] = entry.Param & 0x1F;
                VertexColor[1] = (entry.Param >> 5) & 0x1F;
                VertexColor[2] = (entry.Param >> 10) & 0x1F;
                break;

            case 0x23: // VTX_16 (2-param full vertex: ~5.5% of GX traffic)
                if (ExecParamCount && ExecCommand != 0xFF && ExecCommand != 0x23)
                    ExecParamCount = 0;
                ExecCommand = 0x23;
                if (ExecParamCount == 0)
                {
                    ExecParams[0] = entry.Param;
                    ExecParamCount = 1;
                    if constexpr (!AsyncMode) VertexPipelineSubmitCmd();
                    if ((AsyncMode || CycleCount <= 0) && !CmdPIPE.IsEmpty() && CmdPIPE.Peek().Command == 0x23)
                    {
                        CmdFIFOEntry next = CmdFIFORead();
                        ExecParamCount = 0;
                        if constexpr (!AsyncMode) AddCycles(1);
                        CurVertex[0] = (s16)(ExecParams[0] & 0xFFFF);
                        CurVertex[1] = (s16)(ExecParams[0] >> 16);
                        CurVertex[2] = (s16)(next.Param & 0xFFFF);
                        submitVertexFast();
                    }
                }
                else
                {
                    ExecParamCount = 0;
                    if constexpr (!AsyncMode) AddCycles(1);
                    CurVertex[0] = (s16)(ExecParams[0] & 0xFFFF);
                    CurVertex[1] = (s16)(ExecParams[0] >> 16);
                    CurVertex[2] = (s16)(entry.Param & 0xFFFF);
                    submitVertexFast();
                }
                break;

            case 0x29: // POLYGON_ATTR
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed8();
                PolygonAttr = entry.Param;
                break;

            case 0x2A: // TEXIMAGE_PARAM
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed8();
                TexParam = entry.Param;
                break;

            case 0x2B: // PLTT_BASE
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed8();
                TexPalette = entry.Param & 0x1FFF;
                break;

            case 0x40: // BEGIN_VTXS
                ExecParamCount = 0;
                if constexpr (!AsyncMode) StallPolygonPipeline(1, 0);
                PolygonMode = entry.Param & 0x3;
                VertexNum = 0;
                VertexNumInPoly = 0;
                NumConsecutivePolygons = 0;
                LastStripPolygon = NULL;
                CurPolygonAttr = PolygonAttr;
                break;

            case 0x41: // END_VTXS
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed8();
                break;

            case 0x00: // NOP
                ExecParamCount = 0;
                if constexpr (!AsyncMode) VertexPipelineCmdDelayed4();
                break;

            default:
                ExecuteCommandEntry(entry);
                if (ClipMatrixDirty) clipLoaded = false;
                break;
            }
        }
    }

    if ((AsyncMode || CycleCount <= 0) && CmdPIPE.IsEmpty())
    {
        if constexpr (AsyncMode)
        {
            CycleCount = 0;
            VertexPipeline = 0;
            NormalPipeline = 0;
            PolygonPipeline = 0;
            VertexSlotCounter = 0;
            VertexSlotsFree = 1;
            GXStat &= ~(1<<27);
        }
        else
        {
            if (GXStat & (1<<27)) FinishWork(-CycleCount);
            else                  CycleCount = 0;
        }

        if (NumPushPopCommands == 0) GXStat &= ~(1<<14);
        if (NumTestCommands == 0)    GXStat &= ~(1<<0);
    }
    else if constexpr (AsyncMode)
    {
        if (!FlushRequest)
        {
            CycleCount = 0;
            VertexPipeline = 0;
            NormalPipeline = 0;
            PolygonPipeline = 0;
            VertexSlotCounter = 0;
            VertexSlotsFree = 1;
        }
    }
}

void GPU3D::Run() noexcept
{
    if (IsAsyncGeomActive()) return;
    RunCore<false>();
}

void GPU3D::DrainAsyncBatch(u32 startIdx, u32 endIdx) noexcept
{
    auto& st = g_asyncGeom;

    // Drain any residual FIFO/PIPE/stall entries first so the direct path below sees an empty pipeline.
    if (!FlushRequest && (!CmdPIPE.IsEmpty() || !CmdFIFO.IsEmpty() || !CmdStallQueue.IsEmpty() || !st.StallOverflow.empty()))
        RunCore<true>();
    if (!FlushRequest)
        CycleCount = -0x1000000;

    bool clipLoaded = false;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    int32x4_t cm0{}, cm1{}, cm2{}, cm3{};
#endif
    const bool hiddenSkipActive = HiddenSkipDSGeom && !InReplay;
    const bool wideSkipActive = hiddenSkipActive || (WideSkipDSGeom && (Wide.Owner == this) && !InReplay);

    auto copyWideVert = [](Vertex& d, const Vertex& s) noexcept {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        vst1q_s32(d.Position, vld1q_s32(s.Position));
        vst1q_s32(d.Color, vld1q_s32(s.Color));
#else
        memcpy(&d, &s, 32);
#endif
    };

    auto submitVertexFast = [&]() noexcept {
        const u32 vIdx = VertexNumInPoly;
        if (!hiddenSkipActive)
        {
            Vertex* vertextrans = &TempVertexBuffer[vIdx];

            if (__builtin_expect(!clipLoaded || ClipMatrixDirty, 0))
            {
                UpdateClipMatrix();
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                cm0 = vld1q_s32(&ClipMatrix[0]);
                cm1 = vld1q_s32(&ClipMatrix[4]);
                cm2 = vld1q_s32(&ClipMatrix[8]);
                cm3 = vld1q_s32(&ClipMatrix[12]);
#endif
                clipLoaded = true;
            }
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            vst1q_s32(vertextrans->Position, NEON_Pos3MulMat4(CurVertex, cm0, cm1, cm2, cm3));
#else
            const s64 vx = (s64)CurVertex[0], vy = (s64)CurVertex[1], vz = (s64)CurVertex[2];
            vertextrans->Position[0] = (vx*ClipMatrix[0] + vy*ClipMatrix[4] + vz*ClipMatrix[8] + ((s64)ClipMatrix[12] << 12)) >> 12;
            vertextrans->Position[1] = (vx*ClipMatrix[1] + vy*ClipMatrix[5] + vz*ClipMatrix[9] + ((s64)ClipMatrix[13] << 12)) >> 12;
            vertextrans->Position[2] = (vx*ClipMatrix[2] + vy*ClipMatrix[6] + vz*ClipMatrix[10] + ((s64)ClipMatrix[14] << 12)) >> 12;
            vertextrans->Position[3] = (vx*ClipMatrix[3] + vy*ClipMatrix[7] + vz*ClipMatrix[11] + ((s64)ClipMatrix[15] << 12)) >> 12;
#endif
            vertextrans->Color[0] = (VertexColor[0] << 12) + 0xFFF;
            vertextrans->Color[1] = (VertexColor[1] << 12) + 0xFFF;
            vertextrans->Color[2] = (VertexColor[2] << 12) + 0xFFF;

            if (__builtin_expect((TexParam >> 30) == 3, 0))
            {
                const s64 tx = (s64)CurVertex[0], ty = (s64)CurVertex[1], tz = (s64)CurVertex[2];
                vertextrans->TexCoords[0] = ((tx*TexMatrix[0] + ty*TexMatrix[4] + tz*TexMatrix[8]) >> 24) + RawTexCoords[0];
                vertextrans->TexCoords[1] = ((tx*TexMatrix[1] + ty*TexMatrix[5] + tz*TexMatrix[9]) >> 24) + RawTexCoords[1];
            }
            else
            {
                vertextrans->TexCoords[0] = TexCoords[0];
                vertextrans->TexCoords[1] = TexCoords[1];
            }
            vertextrans->Clipped = false;
        }

        const u32 nextVIdx = vIdx + 1u;
        VertexNum++;
        VertexNumInPoly = nextVIdx;

        auto emitPoly = [&]() noexcept {
            if (wideSkipActive) SubmitPolygonWideSkip();
            else SubmitPolygon();
        };

        switch (PolygonMode)
        {
        case 0:
            if (nextVIdx == 3) { VertexNumInPoly = 0; emitPoly(); NumConsecutivePolygons++; }
            break;
        case 1:
            if (nextVIdx == 4) { VertexNumInPoly = 0; emitPoly(); NumConsecutivePolygons++; }
            break;
        case 2:
            if (NumConsecutivePolygons & 1)
            {
                if (!hiddenSkipActive)
                {
                    if (wideSkipActive)
                    {
                        Vertex tmp;
                        copyWideVert(tmp, TempVertexBuffer[1]);
                        copyWideVert(TempVertexBuffer[1], TempVertexBuffer[0]);
                        copyWideVert(TempVertexBuffer[0], tmp);
                    }
                    else
                    {
                        Vertex tmp = TempVertexBuffer[1];
                        TempVertexBuffer[1] = TempVertexBuffer[0];
                        TempVertexBuffer[0] = tmp;
                    }
                }
                VertexNumInPoly = 2;
                emitPoly();
                NumConsecutivePolygons++;
                if (!hiddenSkipActive)
                {
                    if (wideSkipActive) copyWideVert(TempVertexBuffer[1], TempVertexBuffer[2]);
                    else TempVertexBuffer[1] = TempVertexBuffer[2];
                }
            }
            else if (nextVIdx == 3)
            {
                VertexNumInPoly = 2;
                emitPoly();
                NumConsecutivePolygons++;
                if (!hiddenSkipActive)
                {
                    if (wideSkipActive)
                    {
                        copyWideVert(TempVertexBuffer[0], TempVertexBuffer[1]);
                        copyWideVert(TempVertexBuffer[1], TempVertexBuffer[2]);
                    }
                    else
                    {
                        TempVertexBuffer[0] = TempVertexBuffer[1];
                        TempVertexBuffer[1] = TempVertexBuffer[2];
                    }
                }
            }
            break;
        case 3:
            if (nextVIdx == 4)
            {
                if (!hiddenSkipActive)
                {
                    if (wideSkipActive)
                    {
                        Vertex tmp;
                        copyWideVert(tmp, TempVertexBuffer[3]);
                        copyWideVert(TempVertexBuffer[3], TempVertexBuffer[2]);
                        copyWideVert(TempVertexBuffer[2], tmp);
                    }
                    else
                    {
                        Vertex tmp = TempVertexBuffer[3];
                        TempVertexBuffer[3] = TempVertexBuffer[2];
                        TempVertexBuffer[2] = tmp;
                    }
                }
                VertexNumInPoly = 2;
                emitPoly();
                NumConsecutivePolygons++;
                if (!hiddenSkipActive)
                {
                    if (wideSkipActive)
                    {
                        copyWideVert(TempVertexBuffer[0], TempVertexBuffer[3]);
                        copyWideVert(TempVertexBuffer[1], TempVertexBuffer[2]);
                    }
                    else
                    {
                        TempVertexBuffer[0] = TempVertexBuffer[3];
                        TempVertexBuffer[1] = TempVertexBuffer[2];
                    }
                }
            }
            break;
        }
    };

    auto execDirect = [&](u8 cmd, u32 param) noexcept {
        if (__builtin_expect(FlushRequest != 0, 0))
        {
            CmdFIFOEntry entry;
            entry.Command = cmd;
            entry.Param = param;
            CmdFIFOWriteAsync(entry);
            return;
        }
        switch (cmd)
        {
        case 0x22: // TEXCOORD (~41% of commands)
            ExecParamCount = 0;
            RawTexCoords[0] = (s16)(param & 0xFFFF);
            RawTexCoords[1] = (s16)(param >> 16);
            if (__builtin_expect((TexParam >> 30) == 1, 0))
            {
                TexCoords[0] = (RawTexCoords[0]*TexMatrix[0] + RawTexCoords[1]*TexMatrix[4] + TexMatrix[8] + TexMatrix[12]) >> 12;
                TexCoords[1] = (RawTexCoords[0]*TexMatrix[1] + RawTexCoords[1]*TexMatrix[5] + TexMatrix[9] + TexMatrix[13]) >> 12;
            }
            else
            {
                TexCoords[0] = RawTexCoords[0];
                TexCoords[1] = RawTexCoords[1];
            }
            break;
        case 0x25: // VTX_XY
            ExecParamCount = 0;
            CurVertex[0] = (s16)(param & 0xFFFF);
            CurVertex[1] = (s16)(param >> 16);
            submitVertexFast();
            break;
        case 0x26: // VTX_XZ
            ExecParamCount = 0;
            CurVertex[0] = (s16)(param & 0xFFFF);
            CurVertex[2] = (s16)(param >> 16);
            submitVertexFast();
            break;
        case 0x27: // VTX_YZ
            ExecParamCount = 0;
            CurVertex[1] = (s16)(param & 0xFFFF);
            CurVertex[2] = (s16)(param >> 16);
            submitVertexFast();
            break;
        case 0x24: // VTX_10
            ExecParamCount = 0;
            CurVertex[0] = (s16)((param & 0x000003FF) << 6);
            CurVertex[1] = (s16)((param & 0x000FFC00) >> 4);
            CurVertex[2] = (s16)((param & 0x3FF00000) >> 14);
            submitVertexFast();
            break;
        case 0x28: // VTX_DIFF
            ExecParamCount = 0;
            CurVertex[0] += (s16)((param & 0x000003FF) << 6) >> 6;
            CurVertex[1] += (s16)((param & 0x000FFC00) >> 4) >> 6;
            CurVertex[2] += (s16)((param & 0x3FF00000) >> 14) >> 6;
            submitVertexFast();
            break;
        case 0x21: // NORMAL
            ExecParamCount = 0;
            Normal[0] = (s16)((param & 0x000003FF) << 6) >> 6;
            Normal[1] = (s16)((param & 0x000FFC00) >> 4) >> 6;
            Normal[2] = (s16)((param & 0x3FF00000) >> 14) >> 6;
            CalculateLighting();
            break;
        case 0x20: // COLOR
            ExecParamCount = 0;
            VertexColor[0] = param & 0x1F;
            VertexColor[1] = (param >> 5) & 0x1F;
            VertexColor[2] = (param >> 10) & 0x1F;
            break;
        case 0x23: // VTX_16
            if (ExecParamCount && ExecCommand != 0xFF && ExecCommand != 0x23)
                ExecParamCount = 0;
            ExecCommand = 0x23;
            if (ExecParamCount == 0)
            {
                ExecParams[0] = param;
                ExecParamCount = 1;
            }
            else
            {
                ExecParamCount = 0;
                CurVertex[0] = (s16)(ExecParams[0] & 0xFFFF);
                CurVertex[1] = (s16)(ExecParams[0] >> 16);
                CurVertex[2] = (s16)(param & 0xFFFF);
                submitVertexFast();
            }
            break;
        case 0x29: // POLYGON_ATTR
            ExecParamCount = 0;
            PolygonAttr = param;
            break;
        case 0x2A: // TEXIMAGE_PARAM
            ExecParamCount = 0;
            TexParam = param;
            break;
        case 0x2B: // PLTT_BASE
            ExecParamCount = 0;
            TexPalette = param & 0x1FFF;
            break;
        case 0x40: // BEGIN_VTXS
            ExecParamCount = 0;
            PolygonMode = param & 0x3;
            VertexNum = 0;
            VertexNumInPoly = 0;
            NumConsecutivePolygons = 0;
            LastStripPolygon = NULL;
            CurPolygonAttr = PolygonAttr;
            break;
        case 0x41: // END_VTXS
        case 0x00: // NOP
            ExecParamCount = 0;
            break;
        default:
            if (__builtin_expect((u32)(cmd - 0x11u) <= 1u, 0)) NumPushPopCommands++;
            else if (__builtin_expect((u32)(cmd - 0x70u) <= 2u, 0)) NumTestCommands++;
            {
                CmdFIFOEntry entry;
                entry.Command = cmd;
                entry.Param = param;
                ExecuteCommandEntry(entry);
            }
            if (ClipMatrixDirty) clipLoaded = false;
            break;
        }
    };

    u32 numCmd = NumCommands;
    u32 curCmd = CurCommand;
    u32 pCnt = ParamCount;
    u32 totP = TotalParams;

    for (u32 pos = startIdx; pos != endIdx; pos++)
    {
        const u32 slot = pos & AsyncGeomState::kRingMask;
        const u16 tag = st.Tag[slot];
        const u32 val = st.Val[slot];

        if (tag == AsyncGeomState::kTagFifoWord)
        {
            if (numCmd == 0)
            {
                if (__builtin_expect(!FlushRequest && (u32)(endIdx - pos) >= 5u, 1))
                {
                    const u8 c0 = (u8)val;
                    const u8 c1 = (u8)(val >> 8);
                    const u8 c2 = (u8)(val >> 16);
                    const u8 c3 = (u8)(val >> 24);
                    if (kFast1Param[c0] & kFast1Param[c1] & kFast1Param[c2] & kFast1Param[c3])
                    {
                        const u32 s1 = (pos + 1u) & AsyncGeomState::kRingMask;
                        const u32 s2 = (pos + 2u) & AsyncGeomState::kRingMask;
                        const u32 s3 = (pos + 3u) & AsyncGeomState::kRingMask;
                        const u32 s4 = (pos + 4u) & AsyncGeomState::kRingMask;
                        if (__builtin_expect(st.Tag[s1] == AsyncGeomState::kTagFifoWord &&
                                             st.Tag[s2] == AsyncGeomState::kTagFifoWord &&
                                             st.Tag[s3] == AsyncGeomState::kTagFifoWord &&
                                             st.Tag[s4] == AsyncGeomState::kTagFifoWord, 1))
                        {
                            const u8 cmds[4] = { c0, c1, c2, c3 };
                            const u32 vals[4] = { st.Val[s1], st.Val[s2], st.Val[s3], st.Val[s4] };
                            for (int k = 0; k < 4; k++)
                                execDirect(cmds[k], vals[k]);
                            pos += 4u;
                            continue;
                        }
                    }
                }
                numCmd = 4;
                curCmd = val;
                pCnt = 0;
                totP = CmdNumParams[curCmd & 0xFF];
                if (totP > 0) continue;
            }
            else
            {
                pCnt++;
                if (pCnt < totP)
                {
                    const u8 cmd = curCmd & 0xFF;
                    if (__builtin_expect(cmd != 0, 1))
                        execDirect(cmd, val);
                    continue;
                }
            }

            for (;;)
            {
                const u8 cmd = curCmd & 0xFF;
                if (cmd || (numCmd == 4 && curCmd == 0))
                    execDirect(cmd, val);

                if (pCnt >= totP)
                {
                    curCmd >>= 8;
                    numCmd--;
                    if (numCmd == 0) break;

                    pCnt = 0;
                    totP = CmdNumParams[curCmd & 0xFF];
                }
                if (pCnt < totP) break;
            }
        }
        else if (tag <= AsyncGeomState::kTagDirectNop)
        {
            const u8 cmd = (tag == AsyncGeomState::kTagDirectNop) ? 0u : (u8)tag;
            execDirect(cmd, val);
        }
        else if (tag == AsyncGeomState::kTagGxStatReset)
        {
            if (val & 0x8000u)
            {
                GXStat &= ~0x8000u;
                ProjMatrixStackPointer = 0;
                TexMatrixStackPointer = 0;
            }
        }
    }

    NumCommands = numCmd;
    CurCommand = curCmd;
    ParamCount = pCnt;
    TotalParams = totP;

    if (!FlushRequest)
    {
        CycleCount = 0;
        VertexPipeline = 0;
        NormalPipeline = 0;
        PolygonPipeline = 0;
        VertexSlotCounter = 0;
        VertexSlotsFree = 1;
        GXStat &= ~(1u << 27);
        if (NumPushPopCommands == 0) GXStat &= ~(1u << 14);
        if (NumTestCommands == 0)    GXStat &= ~(1u << 0);
    }
}


void GPU3D::CheckFIFOIRQ() noexcept
{
    const bool async = IsAsyncGeomActive();
    const u32 mode = async ? (rc_async_g3d_irqmode >> 30) : (GXStat >> 30);
    bool irq = false;
    if (mode == 1)      irq = async || (CmdFIFO.Level() < 128);
    else if (mode == 2) irq = async || CmdFIFO.IsEmpty();

    const bool asserted = (NDS.IF[0] & (1u << IRQ_GXFIFO)) != 0;
    if (irq == asserted) return;
    if (irq) NDS.SetIRQ(0, IRQ_GXFIFO);
    else NDS.ClearIRQ(0, IRQ_GXFIFO);
}

void GPU3D::CheckFIFODMA() noexcept
{
    if ((NDS.GXFIFODMAMask & ~NDS.CPUStop) && (IsAsyncGeomActive() || CmdFIFO.Level() < 128))
        NDS.CheckDMAs(0, 0x07);
}

void GPU3D::VCount144(GPU& gpu) noexcept
{
    CurrentRenderer->VCount144(gpu);
}

void GPU3D::RestartFrame(GPU& gpu) noexcept
{
    SyncAsyncGeom();
    CurrentRenderer->RestartFrame(gpu);
}

void GPU3D::Stop(const GPU& gpu) noexcept
{
    if (CurrentRenderer)
        CurrentRenderer->Stop(gpu);
}


bool YSort(Polygon* a, Polygon* b)
{
    // polygon sorting rules:
    // * opaque polygons come first
    // * polygons with lower bottom Y come first
    // * upon equal bottom Y, polygons with lower top Y come first
    // * upon equal bottom AND top Y, original ordering is used
    // the SortKey is calculated as to implement these rules

    return a->SortKey < b->SortKey;
}

// ssrecomp: replays the frame just submitted with every vertex moved halfway back
// towards where the same polygon was in the previous frame.
void GPU3D::BuildInterpolatedFrame() noexcept
{
    InterpPending = false;
    const bool deferred = InterpDeferred;
    InterpDeferred = false;
    if (!deferred && (RawCurrent.empty() || RawPrevious.empty())) return;

    if (InterpVertexRAM.empty())
    {
        InterpVertexRAM.resize(6144);
        InterpPolygonRAM.resize(2048);
    }

    u32 matched = 0;
    size_t frameSize = RawCurrent.size();
    if (deferred)
    {
        // ssrecomp: the frame flushed at VBlank, as the wide view's helper thread copied it.
        if (WideSkippedLastFrame)
        {
            // WideSkipDSGeom: DS-res SoftRenderer is skipped, so Core 0 skips replaying 2,000
            // polygons into InterpPolygonRAM and just checks the Core 1 pairing match count.
            if (!WideReplayPaired(*this, nullptr, nullptr, nullptr, InterpNumPolygons, matched, frameSize))
                return;
        }
        else if (!WideReplayPaired(*this, InterpVertexRAM.data(), InterpPolygonRAM.data(), InterpRenderPolygonRAM.data(),
                InterpNumPolygons, matched, frameSize))
            return;
    }
    else
        WideReplay(*this, true, InterpVertexRAM.data(), InterpPolygonRAM.data(), InterpRenderPolygonRAM.data(),
            InterpNumPolygons, matched);
    InterpPending = InterpNumPolygons && matched * 2 >= frameSize;
    // ssrecomp: why an in-between frame was left out, in game.log (the first 400; and every one
    // with SSR_INTERP_LOG): too few polygons found in both frames.
    if (!InterpPending)
        InterpSkipLog("matched", (u32)matched, (u32)frameSize);
}

// ssrecomp: one line in game.log per in-between frame left out, saying why (see VBlank and
// BuildInterpolatedFrame). A frame of 60 left without one shows as a jolt in the motion.
void GPU3D::InterpSkipLog(const char* why, u32 a, u32 b) noexcept
{
    static const bool all = getenv("SSR_INTERP_LOG") != nullptr;
    static u32 logged = 0;
    InterpSkipped++;
    if (!all && logged >= 400) return;
    logged++;
    if (!strcmp(why, "matched"))
        fprintf(stderr, "[60fps] vblank %u: no in-between frame: %u of %u polygons found in the frame before\n", VBlankCount, a, b);
    else if (!strcmp(why, "gap"))
        fprintf(stderr, "[60fps] vblank %u: no in-between frame: the game's 3D frame took %u display frames, not 2\n", VBlankCount, a);
    else
        fprintf(stderr, "[60fps] vblank %u: no in-between frame: %s\n", VBlankCount, why);
}

void GPU3D::VBlank() noexcept
{
    SyncAsyncGeom();
    VBlankCount++;
    if (GeometryEnabled)
    {
        if (RenderingEnabled)
        {
            // ssrecomp: the pictures still being sent to the graphics chip read the registers
            // and polygons this changes (GPU3D_WideGpu.h, WideGpuSend).
            {
                SsrProf::Scope prof(SsrProf::SendWait);
                WideGpuSendJoin(-1);
            }
            if (FlushRequest)
            {
                WideSkippedLastFrame = (WideSkipDSGeom || HiddenSkipDSGeom) && (NumPolygons > 0);
                if (WideSkipDSGeom || HiddenSkipDSGeom)
                {
                    RenderNumPolygons = 0;
                    RenderFrameIdentical = false;
                }
                else
                {
                    if (NumPolygons)
                    {
                        // separate translucent polygons from opaque ones

                        u32 io = 0, it = NumOpaquePolygons;
                        for (u32 i = 0; i < NumPolygons; i++)
                        {
                            Polygon* poly = &CurPolygonRAM[i];
                            if (poly->Translucent)
                                RenderPolygonRAM[it++] = poly;
                            else
                                RenderPolygonRAM[io++] = poly;
                        }

                        // apply Y-sorting

                        std::stable_sort(RenderPolygonRAM.begin(),
                            RenderPolygonRAM.begin() + ((FlushAttributes & 0x1) ? NumOpaquePolygons : NumPolygons),
                            YSort);
                    }

                    RenderNumPolygons = NumPolygons;
                    RenderFrameIdentical = false;
                }

                // ssrecomp: interpolate only on a steady every-other-frame cadence, and never
                // while the 3D image is being captured into video memory.
                InterpPending = false;
                InterpShowReal = false;
                if (InterpolationEnabled || Wide.Owner == this)
                {
                    const bool capturing = (NDS.GPU.GPU2D_A.CaptureCnt & (1u << 31)) != 0;
                    const bool interpolate = InterpolationEnabled && VBlankCount - LastFlushVBlank == 2 && !capturing;
                    // (A game drawing at 60 frames a second needs none: a gap of 1 is not logged.)
                    if (InterpolationEnabled && !interpolate && VBlankCount - LastFlushVBlank != 1)
                        InterpSkipLog(capturing ? "the screen is being captured" : "gap", VBlankCount - LastFlushVBlank, 0);
                    // ssrecomp: the wide view's lists are built on a helper thread where there is
                    // one (WideListsOnHelper), started first so that they are ready by the time
                    // the in-between frame is drawn; they are built with the in-between lists
                    // whenever one may be needed, as the DS-resolution one decides below.
                    const bool helper = Wide.Owner == this && WideListsOnHelper();
                    if (helper)
                    {
                        SsrProf::Scope prof(SsrProf::WideFlush);
                        WideOnFlush(*this, interpolate);
                    }
                    if (interpolate && helper)
                        InterpDeferred = true; // built when it is drawn, from the helper's pairs
                    else if (interpolate)
                    {
                        SsrProf::Scope prof(SsrProf::Interp);
                        BuildInterpolatedFrame();
                    }
                    if (Wide.Owner == this && !helper)
                    {
                        SsrProf::Scope prof(SsrProf::WideFlush);
                        WideOnFlush(*this, InterpPending);
                    }
                    RawPrevious.swap(RawCurrent);
                    RawCurrent.clear();
                }
                LastFlushVBlank = VBlankCount;
            }
            else
            {
                RenderFrameIdentical = RenderDispCnt == DispCnt
                    && RenderAlphaRef == AlphaRef
                    && RenderClearAttr1 == ClearAttr1
                    && RenderClearAttr2 == ClearAttr2
                    && RenderFogColor == FogColor
                    && RenderFogOffset == FogOffset * 0x200
                    && memcmp(RenderEdgeTable, EdgeTable, 8*2) == 0
                    && memcmp(RenderFogDensityTable + 1, FogDensityTable, 32) == 0
                    && memcmp(RenderToonTable, ToonTable, 32*2) == 0;

                // ssrecomp: the previous display frame showed the in-between image.
                if (InterpShowReal)
                {
                    RenderFrameIdentical = false;
                    InterpShowReal = false;
                }
            }

            RenderDispCnt = DispCnt;
            RenderAlphaRef = AlphaRef;

            memcpy(RenderEdgeTable, EdgeTable, 8*2);
            memcpy(RenderToonTable, ToonTable, 32*2);

            RenderFogColor = FogColor;
            RenderFogOffset = FogOffset * 0x200;
            RenderFogShift = (RenderDispCnt >> 8) & 0xF;
            RenderFogDensityTable[0] = FogDensityTable[0];
            memcpy(&RenderFogDensityTable[1], FogDensityTable, 32);
            RenderFogDensityTable[33] = FogDensityTable[31];

            RenderClearAttr1 = ClearAttr1;
            RenderClearAttr2 = ClearAttr2;
        }

        if (FlushRequest)
        {
            CurRAMBank = CurRAMBank?0:1;
            CurVertexRAM = &VertexRAM[CurRAMBank ? 6144 : 0];
            CurPolygonRAM = &PolygonRAM[CurRAMBank ? 2048 : 0];

            NumVertices = 0;
            NumPolygons = 0;
            NumOpaquePolygons = 0;

            FlushRequest = 0;

            // Latch single-pass wide/hidden geometry skip for the NEXT frame (also active with 60 FPS
            // interpolation: RawCurrent still records all vertices for Core 1 wide replay/pairing!).
            const u16 blendCnt = NDS.GPU.GPU2D_A.BlendCnt;
            const bool blendWith3D = (((blendCnt >> 6) & 3u) == 1u) && (
                (((blendCnt & 0x0100u) != 0u) && ((blendCnt & 0x001Eu) != 0u) && (NDS.GPU.GPU2D_A.EVB > 0)) ||
                (((blendCnt & 0x0001u) != 0u) && ((blendCnt & 0x3E00u) != 0u) && (NDS.GPU.GPU2D_A.EVB > 0) && (NDS.GPU.GPU2D_A.EVA < 16)));
            const bool noCapOrMain = !(NDS.GPU.GPU2D_A.CaptureCnt & (1u << 31)) &&
                ((NDS.GPU.GPU2D_A.DispCnt >> 16) & 3) != 3;
            HiddenSkipDSGeom = rc_top_hidden_skip_3d && !InReplay && noCapOrMain;
            WideSkipDSGeom = !HiddenSkipDSGeom && rc_wide_replaces_ds3d && Wide.Owner == this &&
                !blendWith3D && noCapOrMain;

            // If any post-SWAP_BUFFERS commands were buffered while FlushRequest was set,
            // execute them now that FlushRequest is cleared (worker is idle here).
            if (IsAsyncGeomActive() && (!CmdPIPE.IsEmpty() || !CmdFIFO.IsEmpty() || !CmdStallQueue.IsEmpty() || !g_asyncGeom.StallOverflow.empty()))
            {
                g_asyncGeom.DrainStall(*this);
                RunCore<true>();
            }
        }
    }
}

void GPU3D::VCount215(GPU& gpu) noexcept
{
    SsrProf::Scope prof(SsrProf::Render3D); // ssrecomp
    const bool skipWide = rc_wide_render_skip || rc_top_hidden_skip_3d;
    if (InterpDeferred)
    {
        // ssrecomp: the in-between frame of the frame flushed at VBlank (see VBlank).
        SsrProf::Scope prof(SsrProf::Interp);
        BuildInterpolatedFrame();
    }
    // ssrecomp: the widescreen picture drawn in the background reads texture memory, which
    // rendering a frame is about to bring up to date. (Not one drawn by the graphics chip
    // through GPU3D_WideGpu.h: its data was copied when it was sent.)
    WideWaitForTextures();
    // Join the wide polygon list builder BEFORE waking SoftRenderer on Cores 1/2/3 so
    // wide lists can never suffer priority inversion against the DS-res 3D workers.
    if (Wide.Owner == this && !skipWide)
        WideJoinLists(InterpPending);
    if (InterpPending)
    {
        // ssrecomp: draw the in-between frame now; the real one follows on the next display frame.
        std::array<Polygon*,2048> realList = RenderPolygonRAM;
        const u32 realCount = RenderNumPolygons;
        RenderPolygonRAM = InterpRenderPolygonRAM;
        RenderNumPolygons = InterpNumPolygons;
        CurrentRenderer->RenderFrame(gpu);
        RenderPolygonRAM = realList;
        RenderNumPolygons = realCount;
        InterpPending = false;
        InterpShowReal = true;
        InterpolatedFrames++;
        if (Wide.Owner == this && !skipWide) { SsrProf::Scope prof(SsrProf::WideRender); WideOnRender(gpu, true); }
        return;
    }
    CurrentRenderer->RenderFrame(gpu);
    if (Wide.Owner == this && !skipWide) { SsrProf::Scope prof(SsrProf::WideRender); WideOnRender(gpu, false); }
}

void GPU3D::SetRenderXPos(u16 xpos) noexcept
{
    if (!RenderingEnabled) return;

    RenderXPos = xpos & 0x01FF;
}


u32* GPU3D::GetLine(int line) noexcept
{
    if (!AbortFrame)
    {
        u32* rawline = CurrentRenderer->GetLine(line);

        if (RenderXPos == 0) return rawline;

        // apply X scroll

        if (RenderXPos & 0x100)
        {
            int i = 0, j = RenderXPos;
            for (; j < 512; i++, j++)
                ScrolledLine[i] = 0;
            for (j = 0; i < 256; i++, j++)
                ScrolledLine[i] = rawline[j];
        }
        else
        {
            int i = 0, j = RenderXPos;
            for (; j < 256; i++, j++)
                ScrolledLine[i] = rawline[j];
            for (; i < 256; i++)
                ScrolledLine[i] = 0;
        }
    }
    else
    {
        memset(ScrolledLine, 0, 256*4);
    }

    return ScrolledLine;
}

bool GPU3D::IsRendererAccelerated() const noexcept
{
    return CurrentRenderer && CurrentRenderer->Accelerated;
}

void GPU3D::WriteToGXFIFO(u32 val) noexcept
{
    EnsureAsyncGeom();
    if (IsAsyncGeomActive())
    {
        TrackShadowPackedWord(val);
        g_asyncGeom.PushOne(AsyncGeomState::kTagFifoWord, val, false);
        return;
    }

    if (NumCommands == 0)
    {
        NumCommands = 4;
        CurCommand = val;
        ParamCount = 0;
        TotalParams = CmdNumParams[CurCommand & 0xFF];

        if (TotalParams > 0) return;
    }
    else
    {
        ParamCount++;
        if (ParamCount < TotalParams)
        {
            const u8 cmd = CurCommand & 0xFF;
            if (__builtin_expect(cmd != 0, 1))
            {
                CmdFIFOEntry entry;
                entry.Command = cmd;
                entry.Param = val;
                CmdFIFOWrite(entry);
            }
            return;
        }
    }

    for (;;)
    {
        if ((CurCommand & 0xFF) || (NumCommands == 4 && CurCommand == 0))
        {
            CmdFIFOEntry entry;
            entry.Command = CurCommand & 0xFF;
            entry.Param = val;
            CmdFIFOWrite(entry);
        }

        if (ParamCount >= TotalParams)
        {
            CurCommand >>= 8;
            NumCommands--;
            if (NumCommands == 0) break;

            ParamCount = 0;
            TotalParams = CmdNumParams[CurCommand & 0xFF];
        }
        if (ParamCount < TotalParams)
            break;
    }
}

void GPU3D::WriteToGXFIFO_Burst(const u32* src, u32 count) noexcept
{
    EnsureAsyncGeom();
    if (IsAsyncGeomActive())
    {
        TrackShadowPackedBurst(src, count);
        g_asyncGeom.PushFifoBurst(src, count);
        return;
    }

    u32 numCmd = NumCommands;
    u32 curCmd = CurCommand;
    u32 pCnt = ParamCount;
    u32 totP = TotalParams;

    auto pushEntry = [&](u8 cmd, u32 param) noexcept {
        CmdFIFOEntry entry;
        entry.Command = cmd;
        entry.Param = param;
        if (CmdFIFO.IsEmpty() && !CmdPIPE.IsFull())
        {
            CmdPIPE.WriteUnchecked(entry);
        }
        else if (__builtin_expect(!CmdFIFO.IsFull(), 1))
        {
            CmdFIFO.WriteUnchecked(entry);
        }
        else
        {
            CmdStallQueue.Write(entry);
            NDS.GXFIFOStall();
            return;
        }
        GXStat |= (1 << 27);
        if (__builtin_expect((u32)(cmd - 0x11u) <= 1u, 0))
        {
            GXStat |= (1 << 14);
            NumPushPopCommands++;
        }
        else if (__builtin_expect((u32)(cmd - 0x70u) <= 2u, 0))
        {
            GXStat |= (1 << 0);
            NumTestCommands++;
        }
    };

    for (u32 i = 0; i < count; i++)
    {
        // Fast path for packed 4x1-param vertex/material packets (e.g. TEXCOORD + VTX_XY + TEXCOORD + VTX_XY).
        if (numCmd == 0 && i + 4 < count && (!CmdFIFO.IsEmpty() || CmdPIPE.IsFull()) && CmdFIFO.Level() <= 252u)
        {
            const u32 packed = src[i];
            const u8 c0 = (u8)packed;
            const u8 c1 = (u8)(packed >> 8);
            const u8 c2 = (u8)(packed >> 16);
            const u8 c3 = (u8)(packed >> 24);
            if (kFast1Param[c0] & kFast1Param[c1] & kFast1Param[c2] & kFast1Param[c3])
            {
                CmdFIFOEntry e;
                e.Command = c0; e.Param = src[i + 1]; CmdFIFO.WriteUnchecked(e);
                e.Command = c1; e.Param = src[i + 2]; CmdFIFO.WriteUnchecked(e);
                e.Command = c2; e.Param = src[i + 3]; CmdFIFO.WriteUnchecked(e);
                e.Command = c3; e.Param = src[i + 4]; CmdFIFO.WriteUnchecked(e);
                GXStat |= (1u << 27);
                i += 4;
                continue;
            }
        }
        // Interior parameters all enqueue the same command. Leave the final
        // parameter to the decoder, as it can emit trailing zero-argument commands.
        if (numCmd && totP > pCnt + 2 && (!CmdFIFO.IsEmpty() || CmdPIPE.IsFull()))
        {
            const u32 n = std::min({totP - pCnt - 1, count - i, 256u - CmdFIFO.Level()});
            if (n >= 2)
            {
                const u8 cmd = (u8)curCmd;
                CmdFIFOEntry entry{};
                entry.Command = cmd;
                for (u32 j = 0; j < n; ++j)
                {
                    entry.Param = src[i + j];
                    CmdFIFO.WriteUnchecked(entry);
                }
                GXStat |= 1u << 27;
                if (cmd >= 0x70 && cmd <= 0x72)
                {
                    NumTestCommands += n;
                    GXStat |= 1u;
                }
                // Matrix push/pop have at most one parameter.
                pCnt += n;
                i += n - 1;
                continue;
            }
        }
        const u32 val = src[i];
        if (numCmd == 0)
        {
            numCmd = 4;
            curCmd = val;
            pCnt = 0;
            totP = CmdNumParams[curCmd & 0xFF];
            if (totP > 0) continue;
        }
        else
        {
            pCnt++;
            if (pCnt < totP)
            {
                const u8 cmd = curCmd & 0xFF;
                if (__builtin_expect(cmd != 0, 1))
                    pushEntry(cmd, val);
                continue;
            }
        }

        for (;;)
        {
            const u8 cmd = curCmd & 0xFF;
            if (cmd || (numCmd == 4 && curCmd == 0))
                pushEntry(cmd, val);

            if (pCnt >= totP)
            {
                curCmd >>= 8;
                numCmd--;
                if (numCmd == 0) break;

                pCnt = 0;
                totP = CmdNumParams[curCmd & 0xFF];
            }
            if (pCnt < totP)
                break;
        }
    }

    NumCommands = numCmd;
    CurCommand = curCmd;
    ParamCount = pCnt;
    TotalParams = totP;
}


u8 GPU3D::Read8(u32 addr) noexcept
{
    switch (addr)
    {
    case 0x04000600:
        if (IsAsyncGeomActive())
        {
            u32 v = 0;
            if (TryFastReadGXStat(v)) return v & 0xFF;
            SyncAsyncGeom();
        }
        else Run();
        return GXStat & 0xFF;
    case 0x04000601:
        {
            if (IsAsyncGeomActive())
            {
                u32 v = 0;
                if (TryFastReadGXStat(v)) return (v >> 8) & 0xFF;
                SyncAsyncGeom();
            }
            else Run();
            return ((GXStat >> 8) & 0xFF) |
                   (PosMatrixStackPointer & 0x1F) |
                   ((ProjMatrixStackPointer & 0x1) << 5);
        }
    case 0x04000602:
        {
            if (IsAsyncGeomActive())
            {
                u32 v = 0;
                if (TryFastReadGXStat(v)) return (v >> 16) & 0xFF;
                SyncAsyncGeom();
            }
            else Run();

            u32 fifolevel = CmdFIFO.Level();

            return fifolevel & 0xFF;
        }
    case 0x04000603:
        {
            if (IsAsyncGeomActive())
            {
                u32 v = 0;
                if (TryFastReadGXStat(v)) return (v >> 24) & 0xFF;
                SyncAsyncGeom();
            }
            else Run();

            u32 fifolevel = CmdFIFO.Level();

            return ((GXStat >> 24) & 0xFF) |
                   (fifolevel >> 8) |
                   (fifolevel < 128 ? (1<<1) : 0) |
                   (fifolevel == 0  ? (1<<2) : 0);
        }
    }

    Log(LogLevel::Debug, "unknown GPU3D read8 %08X\n", addr);
    return 0;
}

u16 GPU3D::Read16(u32 addr) noexcept
{
    switch (addr)
    {
    case 0x04000060:
        if (IsAsyncGeomActive() && g_asyncGeom.OverflowFlag.exchange(false, std::memory_order_relaxed))
            DispCnt |= (1u << 13);
        return DispCnt;

    case 0x04000320:
        return 46; // TODO, eventually

    case 0x04000600:
        {
            if (IsAsyncGeomActive())
            {
                u32 v = 0;
                if (TryFastReadGXStat(v)) return (u16)v;
                SyncAsyncGeom();
            }
            else Run();

            return (GXStat & 0xFFFF) |
                   ((PosMatrixStackPointer & 0x1F) << 8) |
                   ((ProjMatrixStackPointer & 0x1) << 13);
        }
    case 0x04000602:
        {
            if (IsAsyncGeomActive())
            {
                u32 v = 0;
                if (TryFastReadGXStat(v)) return (u16)(v >> 16);
                SyncAsyncGeom();
            }
            else Run();

            u32 fifolevel = CmdFIFO.Level();

            return (GXStat >> 16) |
                   fifolevel |
                   (fifolevel < 128 ? (1<<9) : 0) |
                   (fifolevel == 0  ? (1<<10) : 0);
        }

    case 0x04000604:
        SyncAsyncGeom();
        return NumPolygons;
    case 0x04000606:
        SyncAsyncGeom();
        return NumVertices;

    case 0x04000630: SyncAsyncGeom(); return VecTestResult[0];
    case 0x04000632: SyncAsyncGeom(); return VecTestResult[1];
    case 0x04000634: SyncAsyncGeom(); return VecTestResult[2];
    }

    Log(LogLevel::Debug, "unknown GPU3D read16 %08X\n", addr);
    return 0;
}

u32 GPU3D::Read32(u32 addr) noexcept
{
    switch (addr)
    {
    case 0x04000060:
        if (IsAsyncGeomActive() && g_asyncGeom.OverflowFlag.exchange(false, std::memory_order_relaxed))
            DispCnt |= (1u << 13);
        return DispCnt;

    case 0x04000320:
        return 46; // TODO, eventually

    case 0x04000600:
        {
            if (IsAsyncGeomActive())
            {
                u32 v = 0;
                if (TryFastReadGXStat(v)) return v;
                SyncAsyncGeom();
            }
            else Run();

            u32 fifolevel = CmdFIFO.Level();

            return GXStat |
                   ((PosMatrixStackPointer & 0x1F) << 8) |
                   ((ProjMatrixStackPointer & 0x1) << 13) |
                   (fifolevel << 16) |
                   (fifolevel < 128 ? (1<<25) : 0) |
                   (fifolevel == 0  ? (1<<26) : 0);
        }

    case 0x04000604:
        SyncAsyncGeom();
        return NumPolygons | (NumVertices << 16);

    case 0x04000620: SyncAsyncGeom(); return PosTestResult[0];
    case 0x04000624: SyncAsyncGeom(); return PosTestResult[1];
    case 0x04000628: SyncAsyncGeom(); return PosTestResult[2];
    case 0x0400062C: SyncAsyncGeom(); return PosTestResult[3];

    case 0x04000680: SyncAsyncGeom(); return VecMatrix[0];
    case 0x04000684: SyncAsyncGeom(); return VecMatrix[1];
    case 0x04000688: SyncAsyncGeom(); return VecMatrix[2];
    case 0x0400068C: SyncAsyncGeom(); return VecMatrix[4];
    case 0x04000690: SyncAsyncGeom(); return VecMatrix[5];
    case 0x04000694: SyncAsyncGeom(); return VecMatrix[6];
    case 0x04000698: SyncAsyncGeom(); return VecMatrix[8];
    case 0x0400069C: SyncAsyncGeom(); return VecMatrix[9];
    case 0x040006A0: SyncAsyncGeom(); return VecMatrix[10];
    }

    if (addr >= 0x04000640 && addr < 0x04000680)
    {
        SyncAsyncGeom();
        UpdateClipMatrix();
        return ClipMatrix[(addr & 0x3C) >> 2];
    }

    //printf("unknown GPU3D read32 %08X\n", addr);
    return 0;
}

void GPU3D::Write8(u32 addr, u8 val) noexcept
{
    if (!RenderingEnabled && addr >= 0x04000320 && addr < 0x04000400) return;
    if (!GeometryEnabled  && addr >= 0x04000400 && addr < 0x04000700) return;

    switch (addr)
    {
    case 0x04000340:
        AlphaRefVal = val & 0x1F;
        AlphaRef = (DispCnt & (1<<2)) ? AlphaRefVal : 0;
        return;

    case 0x04000601:
        if (IsAsyncGeomActive())
        {
            if (val & 0x80u)
            {
                g_asyncGeom.ShadowGXStatLow16 &= ~0x8000u;
                g_asyncGeom.ShadowProjSp = 0;
                g_asyncGeom.ShadowTexSp = 0;
                g_asyncGeom.RefreshFastGXStat();
                g_asyncGeom.PushOne(AsyncGeomState::kTagGxStatReset, (u32)val << 8, false);
            }
            return;
        }
        if (val & 0x80)
        {
            GXStat &= ~0x8000;
            ProjMatrixStackPointer = 0;
            //PosMatrixStackPointer = 0;
            TexMatrixStackPointer = 0; // CHECKME
        }
        return;
    case 0x04000603:
        if (IsAsyncGeomActive())
        {
            const u32 irqMode = (u32)(val & 0xC0u) << 24;
            rc_async_g3d_irqmode = irqMode;
            g_asyncGeom.RefreshFastGXStat();
            if (irqMode == (1u << 30) || irqMode == (2u << 30))
                NDS.SetIRQ(0, IRQ_GXFIFO);
            else if (NDS.IF[0] & (1u << IRQ_GXFIFO))
                NDS.ClearIRQ(0, IRQ_GXFIFO);
            return;
        }
        val &= 0xC0;
        GXStat &= 0x3FFFFFFF;
        GXStat |= (val << 24);
        CheckFIFOIRQ();
        return;
    }

    if (addr >= 0x04000330 && addr < 0x04000340)
    {
        ((u8*)EdgeTable)[addr - 0x04000330] = val;
        return;
    }

    if (addr >= 0x04000360 && addr < 0x04000380)
    {
        FogDensityTable[addr - 0x04000360] = val & 0x7F;
        return;
    }

    if (addr >= 0x04000380 && addr < 0x040003C0)
    {
        ((u8*)ToonTable)[addr - 0x04000380] = val;
        return;
    }

    Log(LogLevel::Debug, "unknown GPU3D write8 %08X %02X\n", addr, val);
}

void GPU3D::Write16(u32 addr, u16 val) noexcept
{
    if (!RenderingEnabled && addr >= 0x04000320 && addr < 0x04000400) return;
    if (!GeometryEnabled  && addr >= 0x04000400 && addr < 0x04000700) return;

    switch (addr)
    {
    case 0x04000060:
        DispCnt = (val & 0x4FFF) | (DispCnt & 0x3000);
        if (val & (1<<12)) DispCnt &= ~(1<<12);
        if (val & (1<<13)) DispCnt &= ~(1<<13);
        AlphaRef = (DispCnt & (1<<2)) ? AlphaRefVal : 0;
        return;

    case 0x04000340:
        AlphaRefVal = val & 0x1F;
        AlphaRef = (DispCnt & (1<<2)) ? AlphaRefVal : 0;
        return;

    case 0x04000350:
        ClearAttr1 = (ClearAttr1 & 0xFFFF0000) | val;
        return;
    case 0x04000352:
        ClearAttr1 = (ClearAttr1 & 0xFFFF) | (val << 16);
        return;
    case 0x04000354:
        ClearAttr2 = (ClearAttr2 & 0xFFFF0000) | val;
        return;
    case 0x04000356:
        ClearAttr2 = (ClearAttr2 & 0xFFFF) | (val << 16);
        return;

    case 0x04000358:
        FogColor = (FogColor & 0xFFFF0000) | val;
        return;
    case 0x0400035A:
        FogColor = (FogColor & 0xFFFF) | (val << 16);
        return;
    case 0x0400035C:
        FogOffset = val & 0x7FFF;
        return;

    case 0x04000600:
        if (IsAsyncGeomActive())
        {
            if (val & 0x8000u)
            {
                g_asyncGeom.ShadowGXStatLow16 &= ~0x8000u;
                g_asyncGeom.ShadowProjSp = 0;
                g_asyncGeom.ShadowTexSp = 0;
                g_asyncGeom.RefreshFastGXStat();
                g_asyncGeom.PushOne(AsyncGeomState::kTagGxStatReset, val, false);
            }
            return;
        }
        if (val & 0x8000)
        {
            GXStat &= ~0x8000;
            ProjMatrixStackPointer = 0;
            //PosMatrixStackPointer = 0;
            TexMatrixStackPointer = 0; // CHECKME
        }
        return;
    case 0x04000602:
        if (IsAsyncGeomActive())
        {
            const u32 irqMode = (u32)(val & 0xC000u) << 16;
            rc_async_g3d_irqmode = irqMode;
            g_asyncGeom.RefreshFastGXStat();
            if (irqMode == (1u << 30) || irqMode == (2u << 30))
                NDS.SetIRQ(0, IRQ_GXFIFO);
            else if (NDS.IF[0] & (1u << IRQ_GXFIFO))
                NDS.ClearIRQ(0, IRQ_GXFIFO);
            return;
        }
        val &= 0xC000;
        GXStat &= 0x3FFFFFFF;
        GXStat |= (val << 16);
        CheckFIFOIRQ();
        return;

    case 0x04000610:
        val &= 0x7FFF;
        ZeroDotWLimit = (val * 0x200) + 0x1FF;
        return;
    }

    if (addr >= 0x04000330 && addr < 0x04000340)
    {
        EdgeTable[(addr - 0x04000330) >> 1] = val;
        return;
    }

    if (addr >= 0x04000360 && addr < 0x04000380)
    {
        addr -= 0x04000360;
        FogDensityTable[addr] = val & 0x7F;
        FogDensityTable[addr+1] = (val >> 8) & 0x7F;
        return;
    }

    if (addr >= 0x04000380 && addr < 0x040003C0)
    {
        ToonTable[(addr - 0x04000380) >> 1] = val;
        return;
    }

    Log(LogLevel::Debug, "unknown GPU3D write16 %08X %04X\n", addr, val);
}

void GPU3D::Write32(u32 addr, u32 val) noexcept
{
    if (!RenderingEnabled && addr >= 0x04000320 && addr < 0x04000400) return;
    if (!GeometryEnabled  && addr >= 0x04000400 && addr < 0x04000700) return;

    switch (addr)
    {
    case 0x04000060:
        DispCnt = (val & 0x4FFF) | (DispCnt & 0x3000);
        if (val & (1<<12)) DispCnt &= ~(1<<12);
        if (val & (1<<13)) DispCnt &= ~(1<<13);
        AlphaRef = (DispCnt & (1<<2)) ? AlphaRefVal : 0;
        return;

    case 0x04000340:
        AlphaRefVal = val & 0x1F;
        AlphaRef = (DispCnt & (1<<2)) ? AlphaRefVal : 0;
        return;

    case 0x04000350:
        ClearAttr1 = val;
        return;
    case 0x04000354:
        ClearAttr2 = val;
        return;

    case 0x04000358:
        FogColor = val;
        return;
    case 0x0400035C:
        FogOffset = val & 0x7FFF;
        return;

    case 0x04000600:
        if (IsAsyncGeomActive())
        {
            const u32 irqMode = val & 0xC0000000u;
            rc_async_g3d_irqmode = irqMode;
            if (val & 0x8000u)
            {
                g_asyncGeom.ShadowGXStatLow16 &= ~0x8000u;
                g_asyncGeom.ShadowProjSp = 0;
                g_asyncGeom.ShadowTexSp = 0;
                g_asyncGeom.PushOne(AsyncGeomState::kTagGxStatReset, val, false);
            }
            g_asyncGeom.RefreshFastGXStat();
            if (irqMode == (1u << 30) || irqMode == (2u << 30))
                NDS.SetIRQ(0, IRQ_GXFIFO);
            else if (NDS.IF[0] & (1u << IRQ_GXFIFO))
                NDS.ClearIRQ(0, IRQ_GXFIFO);
            return;
        }
        if (val & 0x8000)
        {
            GXStat &= ~0x8000;
            ProjMatrixStackPointer = 0;
            //PosMatrixStackPointer = 0;
            TexMatrixStackPointer = 0; // CHECKME
        }
        val &= 0xC0000000;
        GXStat &= 0x3FFFFFFF;
        GXStat |= val;
        CheckFIFOIRQ();
        return;

    case 0x04000610:
        val &= 0x7FFF;
        ZeroDotWLimit = (val * 0x200) + 0x1FF;
        return;
    }

    if (addr >= 0x04000400 && addr < 0x04000440)
    {
        WriteToGXFIFO(val);
        return;
    }

    if (addr >= 0x04000440 && addr < 0x040005CC)
    {
        EnsureAsyncGeom();
        const u8 cmd = (u8)((addr & 0x1FCu) >> 2);
        if (IsAsyncGeomActive())
        {
            TrackShadowCmd(cmd, val);
            const u16 tag = (cmd == 0u) ? AsyncGeomState::kTagDirectNop : (u16)cmd;
            g_asyncGeom.PushOne(tag, val, cmd == 0x50u || (u32)(cmd - 0x70u) <= 2u);
            return;
        }
        CmdFIFOEntry entry;
        entry.Command = cmd;
        entry.Param = val;
        CmdFIFOWrite(entry);
        return;
    }

    if (addr >= 0x04000330 && addr < 0x04000340)
    {
        addr = (addr - 0x04000330) >> 1;
        EdgeTable[addr] = val & 0xFFFF;
        EdgeTable[addr+1] = val >> 16;
        return;
    }

    if (addr >= 0x04000360 && addr < 0x04000380)
    {
        addr -= 0x04000360;
        FogDensityTable[addr] = val & 0x7F;
        FogDensityTable[addr+1] = (val >> 8) & 0x7F;
        FogDensityTable[addr+2] = (val >> 16) & 0x7F;
        FogDensityTable[addr+3] = (val >> 24) & 0x7F;
        return;
    }

    if (addr >= 0x04000380 && addr < 0x040003C0)
    {
        addr = (addr - 0x04000380) >> 1;
        ToonTable[addr] = val & 0xFFFF;
        ToonTable[addr+1] = val >> 16;
        return;
    }

    Log(LogLevel::Debug, "unknown GPU3D write32 %08X %08X\n", addr, val);
}

void GPU3D::Blit(const GPU& gpu) noexcept
{
    if (CurrentRenderer)
        CurrentRenderer->Blit(gpu);
}

Renderer3D::Renderer3D(bool Accelerated)
: Accelerated(Accelerated)
{ }

}

