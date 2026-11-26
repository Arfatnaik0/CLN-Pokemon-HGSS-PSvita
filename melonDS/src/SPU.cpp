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
#include "SsrThreads.h"
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include "Platform.h"
#include "NDS.h"
#include "Mic.h"
#include "DSi.h"
#include "DSi_I2S.h"
#include "SPU.h"

#include "blip-buf/blip_buf.h"

#define INTERNAL_SAMPLE_RATE 16756991.f

namespace melonDS
{
using Platform::Log;
using Platform::LogLevel;


// SPU TODO
// * capture addition modes, overflow bugs
// * channel hold


const s8 SPUChannel::ADPCMIndexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

const u16 SPUChannel::ADPCMTable[89] =
{
    0x0007, 0x0008, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E,
    0x0010, 0x0011, 0x0013, 0x0015, 0x0017, 0x0019, 0x001C, 0x001F,
    0x0022, 0x0025, 0x0029, 0x002D, 0x0032, 0x0037, 0x003C, 0x0042,
    0x0049, 0x0050, 0x0058, 0x0061, 0x006B, 0x0076, 0x0082, 0x008F,
    0x009D, 0x00AD, 0x00BE, 0x00D1, 0x00E6, 0x00FD, 0x0117, 0x0133,
    0x0151, 0x0173, 0x0198, 0x01C1, 0x01EE, 0x0220, 0x0256, 0x0292,
    0x02D4, 0x031C, 0x036C, 0x03C3, 0x0424, 0x048E, 0x0502, 0x0583,
    0x0610, 0x06AB, 0x0756, 0x0812, 0x08E0, 0x09C3, 0x0ABD, 0x0BD0,
    0x0CFF, 0x0E4C, 0x0FBA, 0x114C, 0x1307, 0x14EE, 0x1706, 0x1954,
    0x1BDC, 0x1EA5, 0x21B6, 0x2515, 0x28CA, 0x2CDF, 0x315B, 0x364B,
    0x3BB9, 0x41B2, 0x4844, 0x4F7E, 0x5771, 0x602F, 0x69CE, 0x7462,
    0x7FFF
};

const s16 SPUChannel::PSGTable[8][8] =
{
    {-0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF,  0x7FFF},
    {-0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF,  0x7FFF,  0x7FFF},
    {-0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF},
    {-0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF},
    {-0x7FFF, -0x7FFF, -0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF},
    {-0x7FFF, -0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF},
    {-0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF,  0x7FFF},
    {-0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF, -0x7FFF}
};

template <typename T>
constexpr T ipow(T num, unsigned int pow)
{
    T product = 1;
    for (int i = 0; i < pow; ++i)
    {
        product *= num;
    }

    return product;
}

template <typename T>
constexpr T factorial(T num)
{
    T product = 1;
    for (T i = 1; i <= num; ++i)
    {
        product *= i;
    }

    return product;
}

// We can't use std::cos in constexpr functions until C++26,
// so we need to compute the cosine ourselves with the Taylor series.
// Code adapted from https://prosepoetrycode.potterpcs.net/2015/07/a-simple-constexpr-power-function-c/
template <int Iterations = 10>
constexpr double cosine (double theta)
{
    return (ipow(-1, Iterations) * ipow(theta, 2 * Iterations)) /
            static_cast<double>(factorial(2ull * Iterations))
        + cosine<Iterations-1>(theta);
}

template <>
constexpr double cosine<0> (double theta)
{
    return 1.0;
}

// generate interpolation tables
// values are 1:1:14 fixed-point
constexpr std::array<s16, 0x100> InterpCos = []() constexpr {
    std::array<s16, 0x100> interp {};

    for (int i = 0; i < 0x100; i++)
    {
        float ratio = (i * M_PI) / 255.0f;
        ratio = 1.0f - cosine(ratio);

        interp[i] = (s16)(ratio * 0x2000);
    }

    return interp;
}();

constexpr array2d<s16, 0x100, 4> InterpCubic = []() constexpr {
    array2d<s16, 0x100, 4> interp {};

    for (int i = 0; i < 0x100; i++)
    {
        s32 i1 = i << 6;
        s32 i2 = (i * i) >> 2;
        s32 i3 = (i * i * i) >> 10;

        interp[i][0] = -i3 + 2*i2 - i1;
        interp[i][1] = i3 - 2*i2 + 0x4000;
        interp[i][2] = -i3 + i2 + i1;
        interp[i][3] = i3 - i2;
    }

    return interp;
}();

const std::array<s16, 0x200> InterpSNESGauss = {
    0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000,
    0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x002, 0x002, 0x002, 0x002, 0x002,
    0x002, 0x002, 0x003, 0x003, 0x003, 0x003, 0x003, 0x004, 0x004, 0x004, 0x004, 0x004, 0x005, 0x005, 0x005, 0x005,
    0x006, 0x006, 0x006, 0x006, 0x007, 0x007, 0x007, 0x008, 0x008, 0x008, 0x009, 0x009, 0x009, 0x00A, 0x00A, 0x00A,
    0x00B, 0x00B, 0x00B, 0x00C, 0x00C, 0x00D, 0x00D, 0x00E, 0x00E, 0x00F, 0x00F, 0x00F, 0x010, 0x010, 0x011, 0x011,
    0x012, 0x013, 0x013, 0x014, 0x014, 0x015, 0x015, 0x016, 0x017, 0x017, 0x018, 0x018, 0x019, 0x01A, 0x01B, 0x01B,
    0x01C, 0x01D, 0x01D, 0x01E, 0x01F, 0x020, 0x020, 0x021, 0x022, 0x023, 0x024, 0x024, 0x025, 0x026, 0x027, 0x028,
    0x029, 0x02A, 0x02B, 0x02C, 0x02D, 0x02E, 0x02F, 0x030, 0x031, 0x032, 0x033, 0x034, 0x035, 0x036, 0x037, 0x038,
    0x03A, 0x03B, 0x03C, 0x03D, 0x03E, 0x040, 0x041, 0x042, 0x043, 0x045, 0x046, 0x047, 0x049, 0x04A, 0x04C, 0x04D,
    0x04E, 0x050, 0x051, 0x053, 0x054, 0x056, 0x057, 0x059, 0x05A, 0x05C, 0x05E, 0x05F, 0x061, 0x063, 0x064, 0x066,
    0x068, 0x06A, 0x06B, 0x06D, 0x06F, 0x071, 0x073, 0x075, 0x076, 0x078, 0x07A, 0x07C, 0x07E, 0x080, 0x082, 0x084,
    0x086, 0x089, 0x08B, 0x08D, 0x08F, 0x091, 0x093, 0x096, 0x098, 0x09A, 0x09C, 0x09F, 0x0A1, 0x0A3, 0x0A6, 0x0A8,
    0x0AB, 0x0AD, 0x0AF, 0x0B2, 0x0B4, 0x0B7, 0x0BA, 0x0BC, 0x0BF, 0x0C1, 0x0C4, 0x0C7, 0x0C9, 0x0CC, 0x0CF, 0x0D2,
    0x0D4, 0x0D7, 0x0DA, 0x0DD, 0x0E0, 0x0E3, 0x0E6, 0x0E9, 0x0EC, 0x0EF, 0x0F2, 0x0F5, 0x0F8, 0x0FB, 0x0FE, 0x101,
    0x104, 0x107, 0x10B, 0x10E, 0x111, 0x114, 0x118, 0x11B, 0x11E, 0x122, 0x125, 0x129, 0x12C, 0x130, 0x133, 0x137,
    0x13A, 0x13E, 0x141, 0x145, 0x148, 0x14C, 0x150, 0x153, 0x157, 0x15B, 0x15F, 0x162, 0x166, 0x16A, 0x16E, 0x172,
    0x176, 0x17A, 0x17D, 0x181, 0x185, 0x189, 0x18D, 0x191, 0x195, 0x19A, 0x19E, 0x1A2, 0x1A6, 0x1AA, 0x1AE, 0x1B2,
    0x1B7, 0x1BB, 0x1BF, 0x1C3, 0x1C8, 0x1CC, 0x1D0, 0x1D5, 0x1D9, 0x1DD, 0x1E2, 0x1E6, 0x1EB, 0x1EF, 0x1F3, 0x1F8,
    0x1FC, 0x201, 0x205, 0x20A, 0x20F, 0x213, 0x218, 0x21C, 0x221, 0x226, 0x22A, 0x22F, 0x233, 0x238, 0x23D, 0x241,
    0x246, 0x24B, 0x250, 0x254, 0x259, 0x25E, 0x263, 0x267, 0x26C, 0x271, 0x276, 0x27B, 0x280, 0x284, 0x289, 0x28E,
    0x293, 0x298, 0x29D, 0x2A2, 0x2A6, 0x2AB, 0x2B0, 0x2B5, 0x2BA, 0x2BF, 0x2C4, 0x2C9, 0x2CE, 0x2D3, 0x2D8, 0x2DC,
    0x2E1, 0x2E6, 0x2EB, 0x2F0, 0x2F5, 0x2FA, 0x2FF, 0x304, 0x309, 0x30E, 0x313, 0x318, 0x31D, 0x322, 0x326, 0x32B,
    0x330, 0x335, 0x33A, 0x33F, 0x344, 0x349, 0x34E, 0x353, 0x357, 0x35C, 0x361, 0x366, 0x36B, 0x370, 0x374, 0x379,
    0x37E, 0x383, 0x388, 0x38C, 0x391, 0x396, 0x39B, 0x39F, 0x3A4, 0x3A9, 0x3AD, 0x3B2, 0x3B7, 0x3BB, 0x3C0, 0x3C5,
    0x3C9, 0x3CE, 0x3D2, 0x3D7, 0x3DC, 0x3E0, 0x3E5, 0x3E9, 0x3ED, 0x3F2, 0x3F6, 0x3FB, 0x3FF, 0x403, 0x408, 0x40C,
    0x410, 0x415, 0x419, 0x41D, 0x421, 0x425, 0x42A, 0x42E, 0x432, 0x436, 0x43A, 0x43E, 0x442, 0x446, 0x44A, 0x44E,
    0x452, 0x455, 0x459, 0x45D, 0x461, 0x465, 0x468, 0x46C, 0x470, 0x473, 0x477, 0x47A, 0x47E, 0x481, 0x485, 0x488,
    0x48C, 0x48F, 0x492, 0x496, 0x499, 0x49C, 0x49F, 0x4A2, 0x4A6, 0x4A9, 0x4AC, 0x4AF, 0x4B2, 0x4B5, 0x4B7, 0x4BA,
    0x4BD, 0x4C0, 0x4C3, 0x4C5, 0x4C8, 0x4CB, 0x4CD, 0x4D0, 0x4D2, 0x4D5, 0x4D7, 0x4D9, 0x4DC, 0x4DE, 0x4E0, 0x4E3,
    0x4E5, 0x4E7, 0x4E9, 0x4EB, 0x4ED, 0x4EF, 0x4F1, 0x4F3, 0x4F5, 0x4F6, 0x4F8, 0x4FA, 0x4FB, 0x4FD, 0x4FF, 0x500,
    0x502, 0x503, 0x504, 0x506, 0x507, 0x508, 0x50A, 0x50B, 0x50C, 0x50D, 0x50E, 0x50F, 0x510, 0x511, 0x511, 0x512,
    0x513, 0x514, 0x514, 0x515, 0x516, 0x516, 0x517, 0x517, 0x517, 0x518, 0x518, 0x518, 0x518, 0x518, 0x519, 0x519
};

namespace
{

constexpr u32 kSpuRingCap = 1024;
constexpr u32 kSpuRingMask = kSpuRingCap - 1;
constexpr int kMaxSpuSlots = 16;

enum SpuCmdOp : u8
{
    CmdNone = 0,
    CmdWrite8,
    CmdWrite16,
    CmdWrite32,
    CmdSetPowerCnt,
    CmdSetBias,
    CmdMix,
    CmdEndFrame,
    CmdSyncBarrier,
};

struct SpuCmd
{
    u8 Op = CmdNone;
    u32 A = 0;
    u32 B = 0;
    u64 Seq = 0;
};

struct SpuMixCtx
{
    melonDS::NDS* NDS = nullptr;
    SPUChannel* Channels = nullptr;
    SPUCaptureUnit* Capture = nullptr;
    blip_t* BlipLeft = nullptr;
    blip_t* BlipRight = nullptr;
    int* BlipTimer = nullptr;
    s16* OutputLastSamples = nullptr;
    u16 Cnt = 0;
    u8 MasterVolume = 0;
    u16 Bias = 0;
    bool ApplyBias = false;
    bool Degrade10Bit = false;
    bool Mute = false;
    u32 MixInterval = 1024;
};

struct SpuAsyncState
{
    SPU* Owner = nullptr;
    Platform::Thread* Worker = nullptr;
    Platform::Semaphore* WakeSema = nullptr;
    Platform::Semaphore* DoneSema = nullptr;

    std::atomic<u32> Head{0};
    std::atomic<u32> Tail{0};
    SpuCmd Ring[kSpuRingCap]{};

    std::atomic<u32> WorkerWaiting{0};
    std::atomic<u32> DrainWaiting{0};
    std::atomic<u32> SpaceWaiting{0};
    std::atomic<bool> Shutdown{false};

    u64 SubmittedSeq = 0;
    std::atomic<u64> CompletedSeq{0};

    u32 PendingMixBatches = 0;
    bool WasSyncMode = false;

    // Core 0 shadow mirror of SPU state for non-blocking reads and capture detection
    u32 ShadowChCnt[16]{};
    u16 ShadowChTimerReload[16]{};
    u32 ShadowChLoopPos[16]{};
    u32 ShadowChLength[16]{};
    bool ShadowChHasOneShot[16]{};
    s64 ShadowChMinTicks[16]{};
    u16 ShadowCnt = 0;
    u16 ShadowBias = 0;
    u8 ShadowCapCnt[2]{};
    u32 ShadowCapDst[2]{};
};

struct SpuSlot
{
    std::atomic<const SPU*> Ptr{nullptr};
    SpuAsyncState* State = nullptr;
};

std::mutex gSpuSlotMtx;
SpuSlot gSpuSlots[kMaxSpuSlots];
thread_local bool tInSpuWorker = false;

inline bool SpuForceSync()
{
    static const bool sForceSync = []() {
        const char* v = std::getenv("SSR_SPU_SYNC");
        return v && v[0] == '1';
    }();
    return sForceSync;
}

struct LocalSsrProfScope
{
    bool Active;
    explicit LocalSsrProfScope(SsrProf::Part p) : Active(!tInSpuWorker && SsrProf::On)
    {
        if (Active) SsrProf::Enter(p);
    }
    ~LocalSsrProfScope()
    {
        if (Active) SsrProf::Leave();
    }
};

inline SpuAsyncState* GetSpuState(const SPU* spu)
{
    if (gSpuSlots[0].Ptr.load(std::memory_order_acquire) == spu)
        return gSpuSlots[0].State;
    for (int i = 1; i < kMaxSpuSlots; i++)
    {
        if (gSpuSlots[i].Ptr.load(std::memory_order_acquire) == spu)
            return gSpuSlots[i].State;
    }
    return nullptr;
}

inline void SignalWakeWorker(SpuAsyncState* st)
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (st->WorkerWaiting.load(std::memory_order_seq_cst) == 1)
    {
        if (st->WorkerWaiting.exchange(0, std::memory_order_acq_rel) == 1)
            Platform::Semaphore_Post(st->WakeSema);
    }
}

inline void CpuRelax()
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__arm__) || defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

void SpuWorkerMain(SPU* spu, SpuAsyncState* st)
{
    SsrHelperThreadStart(5);
    tInSpuWorker = true;

    for (;;)
    {
        u32 head = st->Head.load(std::memory_order_relaxed);
        u32 tail = st->Tail.load(std::memory_order_acquire);
        if (head == tail)
        {
            for (int spin = 0; spin < 256 && head == tail; spin++)
            {
                CpuRelax();
                tail = st->Tail.load(std::memory_order_acquire);
            }
        }
        if (head == tail)
        {
            if (st->Shutdown.load(std::memory_order_acquire))
                break;

            st->WorkerWaiting.store(1, std::memory_order_seq_cst);
            tail = st->Tail.load(std::memory_order_seq_cst);
            if (head != tail || st->Shutdown.load(std::memory_order_seq_cst))
            {
                st->WorkerWaiting.store(0, std::memory_order_relaxed);
                continue;
            }
            Platform::Semaphore_Wait(st->WakeSema);
            st->WorkerWaiting.store(0, std::memory_order_relaxed);
            continue;
        }

        while (head != tail)
        {
            const SpuCmd cmd = st->Ring[head & kSpuRingMask];
            switch (cmd.Op)
            {
            case CmdWrite8:  spu->Write8(cmd.A, (u8)cmd.B); break;
            case CmdWrite16: spu->Write16(cmd.A, (u16)cmd.B); break;
            case CmdWrite32: spu->Write32(cmd.A, cmd.B); break;
            case CmdSetPowerCnt: spu->SetPowerCnt(cmd.A); break;
            case CmdSetBias: spu->SetBias((u16)cmd.A); break;
            case CmdMix:     spu->Mix(cmd.A); break;
            case CmdEndFrame:
                spu->EndFrame();
                st->CompletedSeq.store(cmd.Seq, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (st->DrainWaiting.load(std::memory_order_seq_cst) == 1)
                {
                    if (st->DrainWaiting.exchange(0, std::memory_order_acq_rel) == 1)
                        Platform::Semaphore_Post(st->DoneSema);
                }
                break;
            case CmdSyncBarrier:
                st->CompletedSeq.store(cmd.Seq, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (st->DrainWaiting.load(std::memory_order_seq_cst) == 1)
                {
                    if (st->DrainWaiting.exchange(0, std::memory_order_acq_rel) == 1)
                        Platform::Semaphore_Post(st->DoneSema);
                }
                break;
            default:
                break;
            }
            head++;
            st->Head.store(head, std::memory_order_release);
            if (st->SpaceWaiting.load(std::memory_order_seq_cst) == 1)
            {
                if (st->SpaceWaiting.exchange(0, std::memory_order_acq_rel) == 1)
                    Platform::Semaphore_Post(st->DoneSema);
            }
            tail = st->Tail.load(std::memory_order_acquire);
        }
    }

    tInSpuWorker = false;
}

inline void EnsureSpuWorker(SPU* spu, SpuAsyncState* st)
{
    if (!st->Worker)
    {
        st->WakeSema = Platform::Semaphore_Create();
        st->DoneSema = Platform::Semaphore_Create();
        st->Shutdown.store(false, std::memory_order_relaxed);
        st->Worker = Platform::Thread_Create([spu, st]() { SpuWorkerMain(spu, st); });
    }
}

void PushSpuCmd(SPU* spu, SpuAsyncState* st, u8 op, u32 a, u32 b, u64 seq, bool wakeNow)
{
    EnsureSpuWorker(spu, st);

    for (;;)
    {
        const u32 tail = st->Tail.load(std::memory_order_relaxed);
        const u32 head = st->Head.load(std::memory_order_acquire);
        if ((tail - head) < kSpuRingCap)
        {
            st->Ring[tail & kSpuRingMask] = SpuCmd{op, a, b, seq};
            st->Tail.store(tail + 1, std::memory_order_release);
            break;
        }
        SignalWakeWorker(st);
        st->SpaceWaiting.store(1, std::memory_order_seq_cst);
        if ((tail - st->Head.load(std::memory_order_seq_cst)) < kSpuRingCap)
        {
            st->SpaceWaiting.store(0, std::memory_order_relaxed);
            continue;
        }
        Platform::Semaphore_Wait(st->DoneSema);
        st->SpaceWaiting.store(0, std::memory_order_relaxed);
    }

    if (wakeNow || st->WorkerWaiting.load(std::memory_order_relaxed) == 1)
    {
        SignalWakeWorker(st);
    }
}

void WaitSpuSeq(SpuAsyncState* st, u64 seq)
{
    if (st->CompletedSeq.load(std::memory_order_acquire) >= seq)
        return;

    SignalWakeWorker(st);
    for (int spin = 0; spin < 512; spin++)
    {
        if (st->CompletedSeq.load(std::memory_order_acquire) >= seq)
            return;
        CpuRelax();
    }

    while (st->CompletedSeq.load(std::memory_order_acquire) < seq)
    {
        SignalWakeWorker(st);
        st->DrainWaiting.store(1, std::memory_order_seq_cst);
        if (st->CompletedSeq.load(std::memory_order_seq_cst) >= seq)
        {
            st->DrainWaiting.store(0, std::memory_order_relaxed);
            break;
        }
        Platform::Semaphore_Wait(st->DoneSema);
        st->DrainWaiting.store(0, std::memory_order_relaxed);
    }
}

void DrainSpuWorker(SPU* spu, SpuAsyncState* st)
{
    if (!st || !st->Worker)
        return;

    const u32 head = st->Head.load(std::memory_order_acquire);
    const u32 tail = st->Tail.load(std::memory_order_relaxed);
    if (head == tail && st->CompletedSeq.load(std::memory_order_acquire) >= st->SubmittedSeq)
        return;

    const u64 seq = ++st->SubmittedSeq;
    st->PendingMixBatches = 0;
    PushSpuCmd(spu, st, CmdSyncBarrier, 0, 0, seq, true);
    WaitSpuSeq(st, seq);
}

inline void UpdateShadowOneShot(SpuAsyncState* st, int ch, bool keyOn, bool timingChanged)
{
    const u32 cnt = st->ShadowChCnt[ch];
    const bool active = (cnt & (1u << 31)) != 0;
    const u32 rep = (cnt >> 27) & 0x3;
    const u32 fmt = (cnt >> 29) & 0x3;
    const u32 totallen = st->ShadowChLoopPos[ch] + st->ShadowChLength[ch];
    if (active && rep == 2 && fmt < 3 && totallen >= 16)
    {
        st->ShadowChHasOneShot[ch] = true;
        if (keyOn)
        {
            const s64 samples = (fmt == 0) ? (s64)totallen
                              : (fmt == 1) ? (s64)(totallen >> 1)
                                           : (s64)(totallen << 1);
            st->ShadowChMinTicks[ch] = samples;
        }
        else if (timingChanged)
        {
            st->ShadowChMinTicks[ch] = 0;
        }
    }
    else
    {
        st->ShadowChHasOneShot[ch] = false;
        st->ShadowChMinTicks[ch] = 0;
    }
}

// Fast channel-outer SPU batch mixer (runs only when Capture[0/1] disabled and ConsoleType != 1)
void MixBatchFast(const SpuMixCtx& ctx, u32 batch, u32 spucycles)
{
    s32 leftBuf[32] = {};
    s32 rightBuf[32] = {};
    s32 ch1BufL[32];
    s32 ch1BufR[32];
    s32 ch3BufL[32];
    s32 ch3BufR[32];

    const u16 cnt = ctx.Cnt;
    const bool needCh1L = (cnt & 0x0300u) == 0x0100u || (cnt & 0x0300u) == 0x0300u;
    const bool needCh1R = (cnt & 0x0C00u) == 0x0400u || (cnt & 0x0C00u) == 0x0C00u;
    const bool needCh3L = (cnt & 0x0300u) == 0x0200u || (cnt & 0x0300u) == 0x0300u;
    const bool needCh3R = (cnt & 0x0C00u) == 0x0800u || (cnt & 0x0C00u) == 0x0C00u;
    const bool needCh1 = needCh1L || needCh1R;
    const bool needCh3 = needCh3L || needCh3R;

    if (needCh1)
    {
        memset(ch1BufL, 0, batch * sizeof(s32));
        memset(ch1BufR, 0, batch * sizeof(s32));
    }
    if (needCh3)
    {
        memset(ch3BufL, 0, batch * sizeof(s32));
        memset(ch3BufR, 0, batch * sizeof(s32));
    }

    for (int i = 0; i < 16; i++)
    {
        SPUChannel& ch = ctx.Channels[i];
        if (!(ch.Cnt & (1u << 31)))
            continue;

        const u32 fmt = (ch.Cnt >> 29) & 0x3;
        if (fmt == 3 && i < 8)
            continue;
        if (fmt < 3 && (ch.Length + ch.LoopPos) < 16)
            continue;

        const bool addToMain = !((i == 1 && (cnt & (1 << 12))) || (i == 3 && (cnt & (1 << 13))));
        const bool saveCh1 = (i == 1) && needCh1;
        const bool saveCh3 = (i == 3) && needCh3;

        const s32 panL = 128 - (s32)ch.Pan;
        const s32 panR = (s32)ch.Pan;

        if (fmt == 2 && ch.InterpType == AudioInterpolation::None)
        {
            if (ch.KeyOn)
            {
                ch.Start();
                ch.KeyOn = false;
            }

            const s32 gainL = (s32)ch.Volume * panL;
            const s32 gainR = (s32)ch.Volume * panR;
            const int shift = 10 - (int)ch.VolumeShift;
            const bool audible = addToMain || saveCh1 || saveCh3;

            u32 timer = ch.Timer;
            const u32 timerReload = ch.TimerReload;
            const u32 loopEnd = ch.LoopPos + ch.Length;
            const u32 loopPos2 = ch.LoopPos << 1;
            const u32 repeat = (ch.Cnt >> 27) & 0x3;
            s32 pos = ch.Pos;
            s16 curSample = ch.CurSample;
            s32 adpcmVal = ch.ADPCMVal;
            s32 adpcmIdx = ch.ADPCMIndex;
            u8 adpcmByte = ch.ADPCMCurByte;
            bool stopped = false;

            for (u32 step = 0; step < batch; step++)
            {
                timer += spucycles;
                while (timer >> 16)
                {
                    timer = timerReload + (timer - 0x10000);
                    pos++;
                    if (pos < 8)
                    {
                        if (pos == 0)
                        {
                            const u32 header = ch.FIFO_ReadData<u32>();
                            adpcmVal = (s32)(s16)(header & 0xFFFF);
                            adpcmIdx = (header >> 16) & 0x7F;
                            if (adpcmIdx > 88) adpcmIdx = 88;
                            ch.ADPCMValLoop = adpcmVal;
                            ch.ADPCMIndexLoop = adpcmIdx;
                        }
                        continue;
                    }

                    if ((u32)(pos >> 1) >= loopEnd)
                    {
                        if (repeat & 1)
                        {
                            pos = (s32)loopPos2;
                            adpcmVal = ch.ADPCMValLoop;
                            adpcmIdx = ch.ADPCMIndexLoop;
                            adpcmByte = ch.FIFO_ReadData<u8>();
                        }
                        else if (repeat & 2)
                        {
                            curSample = 0;
                            ch.Cnt &= ~(1u << 31);
                            stopped = true;
                            break;
                        }
                    }
                    else
                    {
                        if (!(pos & 0x1))
                            adpcmByte = ch.FIFO_ReadData<u8>();
                        else
                            adpcmByte >>= 4;

                        const u16 val = SPUChannel::ADPCMTable[adpcmIdx];
                        u16 diff = val >> 3;
                        if (adpcmByte & 0x1) diff += (val >> 2);
                        if (adpcmByte & 0x2) diff += (val >> 1);
                        if (adpcmByte & 0x4) diff += val;

                        if (adpcmByte & 0x8)
                        {
                            adpcmVal -= diff;
                            if (adpcmVal < -0x7FFF) adpcmVal = -0x7FFF;
                        }
                        else
                        {
                            adpcmVal += diff;
                            if (adpcmVal > 0x7FFF) adpcmVal = 0x7FFF;
                        }

                        adpcmIdx += SPUChannel::ADPCMIndexTable[adpcmByte & 0x7];
                        if      (adpcmIdx < 0)  adpcmIdx = 0;
                        else if (adpcmIdx > 88) adpcmIdx = 88;

                        if (pos == (s32)loopPos2)
                        {
                            ch.ADPCMValLoop = adpcmVal;
                            ch.ADPCMIndexLoop = adpcmIdx;
                        }
                    }

                    curSample = (s16)adpcmVal;
                }

                if (stopped)
                    break;

                if (audible)
                {
                    const s32 smp = (s32)curSample;
                    if (smp)
                    {
                        const s32 l = (smp * gainL) >> shift;
                        const s32 r = (smp * gainR) >> shift;
                        if (addToMain) { leftBuf[step] += l; rightBuf[step] += r; }
                        if (saveCh1)   { ch1BufL[step] = l;  ch1BufR[step] = r; }
                        if (saveCh3)   { ch3BufL[step] = l;  ch3BufR[step] = r; }
                    }
                }
            }

            ch.Timer = timer;
            ch.Pos = pos;
            ch.CurSample = curSample;
            ch.ADPCMVal = adpcmVal;
            ch.ADPCMIndex = adpcmIdx;
            ch.ADPCMCurByte = adpcmByte;
            continue;
        }

        // General channel-outer path (PCM8, PCM16, PSG, Noise, or interpolated channels)
        auto runStep = [&](s32 out, u32 step) {
            if (!out) return;
            const s32 l = ((s64)out * panL) >> 10;
            const s32 r = ((s64)out * panR) >> 10;
            if (addToMain) { leftBuf[step] += l; rightBuf[step] += r; }
            if (saveCh1)   { ch1BufL[step] = l;  ch1BufR[step] = r; }
            if (saveCh3)   { ch3BufL[step] = l;  ch3BufR[step] = r; }
        };

        switch (fmt)
        {
        case 0:
            for (u32 step = 0; step < batch; step++)
            {
                if (!(ch.Cnt & (1u << 31))) break;
                runStep(ch.Run<0>(spucycles), step);
            }
            break;
        case 1:
            for (u32 step = 0; step < batch; step++)
            {
                if (!(ch.Cnt & (1u << 31))) break;
                runStep(ch.Run<1>(spucycles), step);
            }
            break;
        case 2:
            for (u32 step = 0; step < batch; step++)
            {
                if (!(ch.Cnt & (1u << 31))) break;
                runStep(ch.Run<2>(spucycles), step);
            }
            break;
        case 3:
            if (i >= 14)
            {
                for (u32 step = 0; step < batch; step++)
                    runStep(ch.Run<4>(spucycles), step);
            }
            else
            {
                for (u32 step = 0; step < batch; step++)
                    runStep(ch.Run<3>(spucycles), step);
            }
            break;
        }
    }

    const s32 biasOff = ctx.ApplyBias ? ((ctx.Bias << 6) - 0x8000) : 0;
    const s32 masterVol = ctx.MasterVolume;
    int blipTimer = *ctx.BlipTimer;
    s16 lastL = ctx.OutputLastSamples[0];
    s16 lastR = ctx.OutputLastSamples[1];

    for (u32 step = 0; step < batch; step++)
    {
        s32 leftoutput = 0;
        s32 rightoutput = 0;
        switch (cnt & 0x0300u)
        {
        case 0x0000: leftoutput = leftBuf[step]; break;
        case 0x0100: leftoutput = ch1BufL[step]; break;
        case 0x0200: leftoutput = ch3BufL[step]; break;
        case 0x0300: leftoutput = ch1BufL[step] + ch3BufL[step]; break;
        }
        switch (cnt & 0x0C00u)
        {
        case 0x0000: rightoutput = rightBuf[step]; break;
        case 0x0400: rightoutput = ch1BufR[step]; break;
        case 0x0800: rightoutput = ch3BufR[step]; break;
        case 0x0C00: rightoutput = ch1BufR[step] + ch3BufR[step]; break;
        }

        leftoutput = (((s64)leftoutput * masterVol) >> 7) >> 8;
        rightoutput = (((s64)rightoutput * masterVol) >> 7) >> 8;

        leftoutput += biasOff;
        rightoutput += biasOff;

        s16 outL, outR;
        if (ctx.Mute)
        {
            outL = 0;
            outR = 0;
        }
        else
        {
            outL = (s16)std::clamp(leftoutput, -0x8000, 0x7FFF);
            outR = (s16)std::clamp(rightoutput, -0x8000, 0x7FFF);
        }

        if (ctx.Degrade10Bit)
        {
            outL &= 0xFFC0;
            outR &= 0xFFC0;
        }

        blipTimer += (int)spucycles;
        if (blipTimer >= 8191 * 512)
            blipTimer = 8191 * 512;

        if (outL != lastL)
            blip_add_delta(ctx.BlipLeft, blipTimer, (int)outL - lastL);
        if (outR != lastR)
            blip_add_delta(ctx.BlipRight, blipTimer, (int)outR - lastR);

        lastL = outL;
        lastR = outR;
    }

    *ctx.BlipTimer = blipTimer;
    ctx.OutputLastSamples[0] = lastL;
    ctx.OutputLastSamples[1] = lastR;
}

} // namespace

void SyncSpuWorker(SPU& spu)
{
    if (tInSpuWorker) return;
    if (SpuAsyncState* st = GetSpuState(&spu))
        DrainSpuWorker(&spu, st);
}

SPU::SPU(melonDS::NDS& nds, AudioBitDepth bitdepth, AudioInterpolation interpolation, double outputSampleRate) :
    NDS(nds),
    Channels {
        SPUChannel(0, nds, interpolation),
        SPUChannel(1, nds, interpolation),
        SPUChannel(2, nds, interpolation),
        SPUChannel(3, nds, interpolation),
        SPUChannel(4, nds, interpolation),
        SPUChannel(5, nds, interpolation),
        SPUChannel(6, nds, interpolation),
        SPUChannel(7, nds, interpolation),
        SPUChannel(8, nds, interpolation),
        SPUChannel(9, nds, interpolation),
        SPUChannel(10, nds, interpolation),
        SPUChannel(11, nds, interpolation),
        SPUChannel(12, nds, interpolation),
        SPUChannel(13, nds, interpolation),
        SPUChannel(14, nds, interpolation),
        SPUChannel(15, nds, interpolation),
    },
    Capture {
        SPUCaptureUnit(0, nds),
        SPUCaptureUnit(1, nds),
    },
    AudioLock(Platform::Mutex_Create()),
    Degrade10Bit(bitdepth == AudioBitDepth::_10Bit || (nds.ConsoleType == 1 && bitdepth == AudioBitDepth::Auto)),
    OutputSampleRate(outputSampleRate),
    OutputBuffer(nullptr)
{
    NDS.RegisterEventFuncs(Event_SPU, this, {MakeEventThunk(SPU, Mix)});

    ApplyBias = true;
    Degrade10Bit = false;

    BlipLeft = blip_new(8192);
    BlipRight = blip_new(8192);

    OutputBufferReadPos = 0;
    OutputBufferWritePos = 0;

    SetSampleRate(AudioSampleRate::_32KHz);

    SpuAsyncState* st = new SpuAsyncState();
    st->Owner = this;
    {
        std::lock_guard<std::mutex> lk(gSpuSlotMtx);
        for (int i = 0; i < kMaxSpuSlots; i++)
        {
            if (gSpuSlots[i].Ptr.load(std::memory_order_relaxed) == nullptr)
            {
                gSpuSlots[i].State = st;
                gSpuSlots[i].Ptr.store(this, std::memory_order_release);
                st = nullptr;
                break;
            }
        }
    }
    delete st;
}

SPU::~SPU()
{
    SpuAsyncState* st = GetSpuState(this);
    if (st)
    {
        if (st->Worker)
        {
            st->Shutdown.store(true, std::memory_order_release);
            if (st->WakeSema)
                Platform::Semaphore_Post(st->WakeSema);
            Platform::Thread_Wait(st->Worker);
            Platform::Thread_Free(st->Worker);
            st->Worker = nullptr;
        }
        if (st->WakeSema) Platform::Semaphore_Free(st->WakeSema);
        if (st->DoneSema) Platform::Semaphore_Free(st->DoneSema);

        std::lock_guard<std::mutex> lk(gSpuSlotMtx);
        for (int i = 0; i < kMaxSpuSlots; i++)
        {
            if (gSpuSlots[i].Ptr.load(std::memory_order_relaxed) == this)
            {
                gSpuSlots[i].Ptr.store(nullptr, std::memory_order_release);
                gSpuSlots[i].State = nullptr;
                break;
            }
        }
        delete st;
    }

    Platform::Mutex_Free(AudioLock);
    AudioLock = nullptr;
    blip_delete(BlipLeft);
    blip_delete(BlipRight);

    NDS.UnregisterEventFuncs(Event_SPU);
}

static void RefreshShadowFromSPU(SpuAsyncState* st, u16 cnt, u16 bias, const SPUCaptureUnit* cap, const SPUChannel* ch)
{
    if (!st) return;
    st->ShadowCnt = cnt;
    st->ShadowBias = bias;
    st->ShadowCapCnt[0] = cap[0].Cnt;
    st->ShadowCapCnt[1] = cap[1].Cnt;
    st->ShadowCapDst[0] = cap[0].DstAddr;
    st->ShadowCapDst[1] = cap[1].DstAddr;
    for (int i = 0; i < 16; i++)
    {
        st->ShadowChCnt[i] = ch[i].Cnt;
        st->ShadowChTimerReload[i] = ch[i].TimerReload;
        st->ShadowChLoopPos[i] = ch[i].LoopPos;
        st->ShadowChLength[i] = ch[i].Length;
        UpdateShadowOneShot(st, i, false, true);
    }
}

void SPU::Reset()
{
    SyncSpuWorker(*this);

    InitOutput();

    Cnt = 0;
    MasterVolume = 0;
    Bias = 0;
    Mute = false;

    for (int i = 0; i < 16; i++)
        Channels[i].Reset();

    Capture[0].Reset();
    Capture[1].Reset();

    RefreshShadowFromSPU(GetSpuState(this), Cnt, Bias, Capture.data(), Channels.data());
    if (SpuAsyncState* st = GetSpuState(this))
        st->WasSyncMode = false;

    NDS.ScheduleEvent(Event_SPU, false, 1024, 0, 0);
}

void SPU::Stop()
{
    SyncSpuWorker(*this);

    Platform::Mutex_Lock(AudioLock);
    memset(OutputBuffer, 0, 2*OutputBufferSize*2);

    blip_clear(BlipLeft);
    blip_clear(BlipRight);
    BlipTimer = 0;

    OutputBufferReadPos = 0;
    OutputBufferWritePos = 0;
    Platform::Mutex_Unlock(AudioLock);
}

void SPU::DoSavestate(Savestate* file)
{
    SyncSpuWorker(*this);

    file->Section("SPU.");

    file->Var16(&Cnt);
    file->Var8(&MasterVolume);
    file->Var16(&Bias);

    file->VarArray(OutputLastSamples, sizeof(OutputLastSamples));

    file->Var32(&MixInterval);

    file->Bool32(&Mute);

    for (SPUChannel& channel : Channels)
        channel.DoSavestate(file);

    for (SPUCaptureUnit& capture : Capture)
        capture.DoSavestate(file);

    if (!file->Saving)
        RefreshShadowFromSPU(GetSpuState(this), Cnt, Bias, Capture.data(), Channels.data());
}


void SPU::SetPowerCnt(u32 val)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode &&
                !((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80))
            {
                PushSpuCmd(this, st, CmdSetPowerCnt, val, 0, 0, false);
                return;
            }
            DrainSpuWorker(this, st);
        }
    }
    Mute = !(val & (1<<0));
}


void SPU::SetSampleRate(AudioSampleRate rate)
{
    SyncSpuWorker(*this);

    if (rate == AudioSampleRate::_47KHz)
    {
        MixInterval = 704;
    }
    else
    {
        MixInterval = 1024;
    }

    memset(OutputLastSamples, 0, sizeof(OutputLastSamples));
}


void SPU::SetInterpolation(AudioInterpolation type)
{
    SyncSpuWorker(*this);
    for (SPUChannel& channel : Channels)
        channel.InterpType = type;
}

void SPU::SetBias(u16 bias)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            st->ShadowBias = bias;
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode &&
                !((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80))
            {
                PushSpuCmd(this, st, CmdSetBias, bias, 0, 0, false);
                return;
            }
            DrainSpuWorker(this, st);
        }
    }
    Bias = bias;
}

void SPU::SetApplyBias(bool enable)
{
    SyncSpuWorker(*this);
    ApplyBias = enable;
}

void SPU::SetDegrade10Bit(bool enable)
{
    SyncSpuWorker(*this);
    Degrade10Bit = enable;
}

void SPU::SetDegrade10Bit(AudioBitDepth depth)
{
    SyncSpuWorker(*this);
    switch (depth)
    {
    case AudioBitDepth::Auto:
        Degrade10Bit = (NDS.ConsoleType == 0);
        break;
    case AudioBitDepth::_10Bit:
        Degrade10Bit = true;
        break;
    case AudioBitDepth::_16Bit:
        Degrade10Bit = false;
        break;
    }
}

SPUChannel::SPUChannel(u32 num, melonDS::NDS& nds, AudioInterpolation interpolation) :
    NDS(nds),
    Num(num),
    InterpType(interpolation)
{
}

void SPUChannel::Reset()
{
    KeyOn = false;

    SetCnt(0);
    SrcAddr = 0;
    TimerReload = 0;
    LoopPos = 0;
    Length = 0;

    Timer = 0;

    Pos = 0;
    FIFOReadPos = 0;
    FIFOWritePos = 0;
    FIFOReadOffset = 0;
    FIFOLevel = 0;
}

void SPUChannel::DoSavestate(Savestate* file)
{
    file->Var32(&Cnt);
    file->Var32(&SrcAddr);
    file->Var16(&TimerReload);
    file->Var32(&LoopPos);
    file->Var32(&Length);

    file->Var8(&Volume);
    file->Var8(&VolumeShift);
    file->Var8(&Pan);

    file->Var8((u8*)&KeyOn);
    file->Var32(&Timer);
    file->Var32((u32*)&Pos);
    file->VarArray(PrevSample, sizeof(PrevSample));
    file->Var16((u16*)&CurSample);
    file->Var16(&NoiseVal);

    file->Var32((u32*)&ADPCMVal);
    file->Var32((u32*)&ADPCMIndex);
    file->Var32((u32*)&ADPCMValLoop);
    file->Var32((u32*)&ADPCMIndexLoop);
    file->Var8(&ADPCMCurByte);

    file->Var32(&FIFOReadPos);
    file->Var32(&FIFOWritePos);
    file->Var32(&FIFOReadOffset);
    file->Var32(&FIFOLevel);
    file->VarArray(FIFO, sizeof(FIFO));
}

void SPUChannel::FIFO_BufferData()
{
    u32 totallen = LoopPos + Length;

    if (FIFOReadOffset >= totallen)
    {
        u32 repeatmode = (Cnt >> 27) & 0x3;
        if      (repeatmode & 1) FIFOReadOffset = LoopPos;
        else if (repeatmode & 2) return; // one-shot sound, we're done
    }

    u32 burstlen = 16;
    if ((FIFOReadOffset + 16) > totallen)
        burstlen = totallen - FIFOReadOffset;

    // sound DMA can't read from the ARM7 BIOS
    const u32 startAddr = SrcAddr + FIFOReadOffset;
    if (startAddr >= 0x00004000)
    {
        if ((startAddr & 0xFF000000u) == 0x02000000u &&
            burstlen >= 4 &&
            (((startAddr + burstlen - 4) & 0xFF000000u) == 0x02000000u))
        {
            const u8* const mainRAM = NDS.MainRAM;
            const u32 mask = NDS.MainRAMMask;
            for (u32 i = 0; i < burstlen; i += 4)
            {
                FIFO[FIFOWritePos] = *(const u32*)&mainRAM[(startAddr + i) & mask];
                FIFOReadOffset += 4;
                FIFOWritePos++;
                FIFOWritePos &= 0x7;
            }
        }
        else
        {
            for (u32 i = 0; i < burstlen; i += 4)
            {
                FIFO[FIFOWritePos] = NDS.ARM7Read32(SrcAddr + FIFOReadOffset);
                FIFOReadOffset += 4;
                FIFOWritePos++;
                FIFOWritePos &= 0x7;
            }
        }
    }
    else
    {
        for (u32 i = 0; i < burstlen; i += 4)
        {
            FIFO[FIFOWritePos] = 0;
            FIFOReadOffset += 4;
            FIFOWritePos++;
            FIFOWritePos &= 0x7;
        }
    }

    FIFOLevel += burstlen;
}

template<typename T>
T SPUChannel::FIFO_ReadData()
{
    T ret = *(T*)&((u8*)FIFO)[FIFOReadPos];

    FIFOReadPos += sizeof(T);
    FIFOReadPos &= 0x1F;
    FIFOLevel -= sizeof(T);

    if (FIFOLevel <= 16)
        FIFO_BufferData();

    return ret;
}

void SPUChannel::Start()
{
    Timer = TimerReload;

    if (((Cnt >> 29) & 0x3) == 3)
        Pos = -1;
    else
        Pos = -3;

    NoiseVal = 0x7FFF;
    PrevSample[0] = 0;
    PrevSample[1] = 0;
    PrevSample[2] = 0;
    CurSample = 0;

    FIFOReadPos = 0;
    FIFOWritePos = 0;
    FIFOReadOffset = 0;
    FIFOLevel = 0;

    // when starting a channel, buffer data
    if (((Cnt >> 29) & 0x3) != 3)
    {
        FIFO_BufferData();
        FIFO_BufferData();
    }
}

void SPUChannel::NextSample_PCM8()
{
    Pos++;
    if (Pos < 0) return;
    if (Pos >= (LoopPos + Length))
    {
        u32 repeat = (Cnt >> 27) & 0x3;
        if (repeat & 1)
        {
            Pos = LoopPos;
        }
        else if (repeat & 2)
        {
            CurSample = 0;
            Cnt &= ~(1<<31);
            return;
        }
    }

    s8 val = FIFO_ReadData<s8>();
    CurSample = val << 8;
}

void SPUChannel::NextSample_PCM16()
{
    Pos++;
    if (Pos < 0) return;
    if ((Pos<<1) >= (LoopPos + Length))
    {
        u32 repeat = (Cnt >> 27) & 0x3;
        if (repeat & 1)
        {
            Pos = LoopPos>>1;
        }
        else if (repeat & 2)
        {
            CurSample = 0;
            Cnt &= ~(1<<31);
            return;
        }
    }

    s16 val = FIFO_ReadData<s16>();
    CurSample = val;
}

void SPUChannel::NextSample_ADPCM()
{
    Pos++;
    if (Pos < 8)
    {
        if (Pos == 0)
        {
            // setup ADPCM
            u32 header = FIFO_ReadData<u32>();
            ADPCMVal = (s32)(s16)(header & 0xFFFF);
            ADPCMIndex = (header >> 16) & 0x7F;
            if (ADPCMIndex > 88) ADPCMIndex = 88;

            ADPCMValLoop = ADPCMVal;
            ADPCMIndexLoop = ADPCMIndex;
        }

        return;
    }

    if ((Pos>>1) >= (LoopPos + Length))
    {
        u32 repeat = (Cnt >> 27) & 0x3;
        if (repeat & 1)
        {
            Pos = LoopPos<<1;
            ADPCMVal = ADPCMValLoop;
            ADPCMIndex = ADPCMIndexLoop;
            ADPCMCurByte = FIFO_ReadData<u8>();
        }
        else if (repeat & 2)
        {
            CurSample = 0;
            Cnt &= ~(1<<31);
            return;
        }
    }
    else
    {
        if (!(Pos & 0x1))
            ADPCMCurByte = FIFO_ReadData<u8>();
        else
            ADPCMCurByte >>= 4;

        u16 val = ADPCMTable[ADPCMIndex];
        u16 diff = val >> 3;
        if (ADPCMCurByte & 0x1) diff += (val >> 2);
        if (ADPCMCurByte & 0x2) diff += (val >> 1);
        if (ADPCMCurByte & 0x4) diff += val;

        if (ADPCMCurByte & 0x8)
        {
            ADPCMVal -= diff;
            if (ADPCMVal < -0x7FFF) ADPCMVal = -0x7FFF;
        }
        else
        {
            ADPCMVal += diff;
            if (ADPCMVal > 0x7FFF) ADPCMVal = 0x7FFF;
        }

        ADPCMIndex += ADPCMIndexTable[ADPCMCurByte & 0x7];
        if      (ADPCMIndex < 0)  ADPCMIndex = 0;
        else if (ADPCMIndex > 88) ADPCMIndex = 88;

        if (Pos == (LoopPos<<1))
        {
            ADPCMValLoop = ADPCMVal;
            ADPCMIndexLoop = ADPCMIndex;
        }
    }

    CurSample = ADPCMVal;
}

void SPUChannel::NextSample_PSG()
{
    Pos++;
    CurSample = PSGTable[(Cnt >> 24) & 0x7][Pos & 0x7];
}

void SPUChannel::NextSample_Noise()
{
    if (NoiseVal & 0x1)
    {
        NoiseVal = (NoiseVal >> 1) ^ 0x6000;
        CurSample = -0x7FFF;
    }
    else
    {
        NoiseVal >>= 1;
        CurSample = 0x7FFF;
    }
}

template<u32 type>
s32 SPUChannel::Run(u32 cycles)
{
    if (!(Cnt & (1<<31))) return 0;

    if ((type < 3) && ((Length+LoopPos) < 16)) return 0;

    if (KeyOn)
    {
        Start();
        KeyOn = false;
    }

    // 1 sample = 512 cycles at 16MHz
    // (or 352 cycles at 47KHz)
    Timer += cycles;

    while (Timer >> 16)
    {
        Timer = TimerReload + (Timer - 0x10000);

        // for optional interpolation: save previous samples
        // the interpolated audio will be delayed by a couple samples,
        // but it's easier to deal with this way
        if ((type < 3) && (InterpType != AudioInterpolation::None))
        {
            PrevSample[2] = PrevSample[1];
            PrevSample[1] = PrevSample[0];
            PrevSample[0] = CurSample;
        }

        switch (type)
        {
        case 0: NextSample_PCM8(); break;
        case 1: NextSample_PCM16(); break;
        case 2: NextSample_ADPCM(); break;
        case 3: NextSample_PSG(); break;
        case 4: NextSample_Noise(); break;
        }

        if (!(Cnt & (1<<31))) break;
    }

    s32 val = (s32)CurSample;

    // interpolation (emulation improvement, not a hardware feature)
    if ((type < 3) && (InterpType != AudioInterpolation::None))
    {
        s32 samplepos = ((Timer - TimerReload) * 0x100) / (0x10000 - TimerReload);
        if (samplepos > 0xFF) samplepos = 0xFF;

        switch (InterpType)
        {
        case AudioInterpolation::Linear:
            val = ((val           * samplepos) +
                   (PrevSample[0] * (0xFF-samplepos))) >> 8;
            break;

        case AudioInterpolation::Cosine:
            val = ((val           * InterpCos[samplepos]) +
                   (PrevSample[0] * InterpCos[0xFF-samplepos])) >> 14;
            break;

        case AudioInterpolation::Cubic:
            val = ((PrevSample[2] * InterpCubic[samplepos][0]) +
                   (PrevSample[1] * InterpCubic[samplepos][1]) +
                   (PrevSample[0] * InterpCubic[samplepos][2]) +
                   (val           * InterpCubic[samplepos][3])) >> 14;
            break;

        case AudioInterpolation::SNESGaussian: {
                // Avoid clipping (from fullsnes)
#define CLAMP(s) (std::clamp((s) >> 1, -0x3FFA, 0x3FF8))
                s32 out =    (InterpSNESGauss[0x0FF - samplepos] * CLAMP(PrevSample[2]) >> 10);
                out = out + ((InterpSNESGauss[0x1FF - samplepos] * CLAMP(PrevSample[1])) >> 10);
                out = out + ((InterpSNESGauss[0x100 + samplepos] * CLAMP(PrevSample[0])) >> 10);
                out = out + ((InterpSNESGauss[0x000 + samplepos] * CLAMP(val)) >> 10);
                val = std::clamp(out, -0x8000, 0x7FFF);
#undef CLAMP
                break;
            }

        default:
            break;
        }
    }

    val <<= VolumeShift;
    val *= Volume;
    return val;
}

void SPUChannel::PanOutput(s32 in, s32& left, s32& right)
{
    left += ((s64)in * (128-Pan)) >> 10;
    right += ((s64)in * Pan) >> 10;
}


SPUCaptureUnit::SPUCaptureUnit(u32 num, melonDS::NDS& nds) : NDS(nds), Num(num)
{
}

void SPUCaptureUnit::Reset()
{
    SetCnt(0);
    DstAddr = 0;
    TimerReload = 0;
    Length = 0;

    Timer = 0;

    Pos = 0;
    FIFOReadPos = 0;
    FIFOWritePos = 0;
    FIFOWriteOffset = 0;
    FIFOLevel = 0;
}

void SPUCaptureUnit::DoSavestate(Savestate* file)
{
    file->Var8(&Cnt);
    file->Var32(&DstAddr);
    file->Var16(&TimerReload);
    file->Var32(&Length);

    file->Var32(&Timer);
    file->Var32((u32*)&Pos);

    file->Var32(&FIFOReadPos);
    file->Var32(&FIFOWritePos);
    file->Var32(&FIFOWriteOffset);
    file->Var32(&FIFOLevel);
    file->VarArray(FIFO, 4*4);
}

void SPUCaptureUnit::FIFO_FlushData()
{
    for (u32 i = 0; i < 4; i++)
    {
        NDS.ARM7Write32(DstAddr + FIFOWriteOffset, FIFO[FIFOReadPos]);
        // Calls the NDS or DSi version, depending on the class

        FIFOReadPos++;
        FIFOReadPos &= 0x3;
        FIFOLevel -= 4;

        FIFOWriteOffset += 4;
        if (FIFOWriteOffset >= Length)
        {
            FIFOWriteOffset = 0;
            break;
        }
    }
}

template<typename T>
void SPUCaptureUnit::FIFO_WriteData(T val)
{
    *(T*)&((u8*)FIFO)[FIFOWritePos] = val;

    FIFOWritePos += sizeof(T);
    FIFOWritePos &= 0xF;
    FIFOLevel += sizeof(T);

    if (FIFOLevel >= 16)
        FIFO_FlushData();
}

void SPUCaptureUnit::Run(u32 cycles, s32 sample)
{
    Timer += cycles;

    if (Cnt & 0x08)
    {
        while (Timer >> 16)
        {
            Timer = TimerReload + (Timer - 0x10000);

            FIFO_WriteData<s8>((s8)(sample >> 8));
            Pos++;
            if (Pos >= Length)
            {
                if (FIFOLevel >= 4)
                    FIFO_FlushData();

                if (Cnt & 0x04)
                {
                    Cnt &= 0x7F;
                    return;
                }
                else
                    Pos = 0;
            }
        }
    }
    else
    {
        while (Timer >> 16)
        {
            Timer = TimerReload + (Timer - 0x10000);

            FIFO_WriteData<s16>((s16)sample);
            Pos += 2;
            if (Pos >= Length)
            {
                if (FIFOLevel >= 4)
                    FIFO_FlushData();

                if (Cnt & 0x04)
                {
                    Cnt &= 0x7F;
                    return;
                }
                else
                    Pos = 0;
            }
        }
    }
}


void SPU::Mix(u32 param)
{
    LocalSsrProfScope prof(SsrProf::Sound); // ssrecomp
    u32 batch;
    u32 spucycles;
    if (param == 0)
    {
        batch = 1;
        spucycles = 0;
    }
    else if (param <= 32)
    {
        batch = param;
        spucycles = MixInterval >> 1;
    }
    else
    {
        // Legacy single-sample savestate compatibility
        batch = 1;
        spucycles = param;
    }

    if (!tInSpuWorker)
    {
        SpuAsyncState* st = GetSpuState(this);
        if (st && !SpuForceSync() && NDS.ConsoleType != 1)
        {
            const bool capShadow = ((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80) != 0;
            if (st->WasSyncMode && !capShadow && !((Capture[0].Cnt | Capture[1].Cnt) & 0x80))
            {
                RefreshShadowFromSPU(st, Cnt, Bias, Capture.data(), Channels.data());
                st->WasSyncMode = false;
            }

            if (!st->WasSyncMode && !capShadow)
            {
                const u32 totalCycles = spucycles * batch;
                NDS.Mic.Advance(totalCycles << 1);
                if (totalCycles > 0)
                {
                    for (int i = 0; i < 16; i++)
                    {
                        if (st->ShadowChHasOneShot[i] && st->ShadowChMinTicks[i] > 0)
                        {
                            const u32 period = 0x10000u - (u32)st->ShadowChTimerReload[i];
                            const s64 maxTicks = (s64)((totalCycles + period - 1) / period) + 1;
                            st->ShadowChMinTicks[i] -= maxTicks;
                            if (st->ShadowChMinTicks[i] < 0)
                                st->ShadowChMinTicks[i] = 0;
                        }
                    }
                }
                st->PendingMixBatches++;
                const bool wake = (st->PendingMixBatches >= 2);
                if (wake) st->PendingMixBatches = 0;
                PushSpuCmd(this, st, CmdMix, param, 0, 0, wake);
                const u32 nextBatch = ((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & (1 << 7)) ? 1u : 16u;
                NDS.ScheduleEvent(Event_SPU, true, MixInterval * nextBatch, 0, nextBatch);
                return;
            }
        }
        if (st)
        {
            DrainSpuWorker(this, st);
            st->WasSyncMode = true;
        }
        NDS.Mic.Advance((spucycles * batch) << 1);
    }

    const bool spuOn = (Cnt & (1 << 15)) != 0;
    const bool capActive = spuOn && (((Capture[0].Cnt | Capture[1].Cnt) & (1 << 7)) != 0);
    int activeHi[12];
    int nActiveHi = 0;
    bool anyActive = false;
    if (spuOn)
    {
        for (int i = 0; i < 4; i++)
            if (Channels[i].Cnt & (1u << 31)) anyActive = true;
        for (int i = 4; i < 16; i++)
        {
            if (Channels[i].Cnt & (1u << 31))
            {
                anyActive = true;
                activeHi[nActiveHi++] = i;
            }
        }
    }

    if (!capActive && !anyActive && NDS.ConsoleType != 1)
    {
        s16 output[2];
        if (Mute)
        {
            output[0] = 0;
            output[1] = 0;
        }
        else
        {
            s32 leftoutput = 0, rightoutput = 0;
            if (ApplyBias)
            {
                const s32 biasOff = (Bias << 6) - 0x8000;
                leftoutput = biasOff;
                rightoutput = biasOff;
            }
            output[0] = (s16)std::clamp(leftoutput, -0x8000, 0x7FFF);
            output[1] = (s16)std::clamp(rightoutput, -0x8000, 0x7FFF);
        }
        if (Degrade10Bit)
        {
            output[0] &= 0xFFC0;
            output[1] &= 0xFFC0;
        }

        if (spucycles > 0)
        {
            BlipTimer += spucycles;
            if (BlipTimer >= 8191 * 512)
                BlipTimer = 8191 * 512;
            if (output[0] != OutputLastSamples[0])
                blip_add_delta(BlipLeft, BlipTimer, (int)output[0] - OutputLastSamples[0]);
            if (output[1] != OutputLastSamples[1])
                blip_add_delta(BlipRight, BlipTimer, (int)output[1] - OutputLastSamples[1]);
            OutputLastSamples[0] = output[0];
            OutputLastSamples[1] = output[1];
            if (batch > 1)
            {
                BlipTimer += spucycles * (batch - 1);
                if (BlipTimer >= 8191 * 512)
                    BlipTimer = 8191 * 512;
            }
        }
        else
        {
            if (output[0] != OutputLastSamples[0])
                blip_add_delta(BlipLeft, BlipTimer, (int)output[0] - OutputLastSamples[0]);
            if (output[1] != OutputLastSamples[1])
                blip_add_delta(BlipRight, BlipTimer, (int)output[1] - OutputLastSamples[1]);
            OutputLastSamples[0] = output[0];
            OutputLastSamples[1] = output[1];
        }

        if (!tInSpuWorker)
        {
            if (SpuAsyncState* st = GetSpuState(this))
            {
                st->ShadowCapCnt[0] = Capture[0].Cnt;
                st->ShadowCapCnt[1] = Capture[1].Cnt;
            }
            constexpr u32 kMixBatch = 16;
            NDS.ScheduleEvent(Event_SPU, true, MixInterval * kMixBatch, 0, kMixBatch);
        }
        return;
    }

    if (!capActive && anyActive && NDS.ConsoleType != 1)
    {
        SpuMixCtx ctx;
        ctx.NDS = &NDS;
        ctx.Channels = Channels.data();
        ctx.Capture = Capture.data();
        ctx.BlipLeft = BlipLeft;
        ctx.BlipRight = BlipRight;
        ctx.BlipTimer = &BlipTimer;
        ctx.OutputLastSamples = OutputLastSamples;
        ctx.Cnt = Cnt;
        ctx.MasterVolume = MasterVolume;
        ctx.Bias = Bias;
        ctx.ApplyBias = ApplyBias;
        ctx.Degrade10Bit = Degrade10Bit;
        ctx.Mute = Mute;
        ctx.MixInterval = MixInterval;
        MixBatchFast(ctx, batch, spucycles);

        if (!tInSpuWorker)
        {
            if (SpuAsyncState* st = GetSpuState(this))
            {
                st->ShadowCapCnt[0] = Capture[0].Cnt;
                st->ShadowCapCnt[1] = Capture[1].Cnt;
            }
            const u32 nextBatch = ((Capture[0].Cnt | Capture[1].Cnt) & (1 << 7)) ? 1u : 16u;
            NDS.ScheduleEvent(Event_SPU, true, MixInterval * nextBatch, 0, nextBatch);
        }
        return;
    }

    const s32 biasOff = ApplyBias ? ((Bias << 6) - 0x8000) : 0;
    for (u32 step = 0; step < batch; step++)
    {
        s32 left = 0, right = 0;
        s32 leftoutput = 0, rightoutput = 0;

        if (spuOn)
        {
            s32 ch0 = (Channels[0].Cnt & (1u << 31)) ? Channels[0].DoRun(spucycles) : 0;
            s32 ch1 = (Channels[1].Cnt & (1u << 31)) ? Channels[1].DoRun(spucycles) : 0;
            s32 ch2 = (Channels[2].Cnt & (1u << 31)) ? Channels[2].DoRun(spucycles) : 0;
            s32 ch3 = (Channels[3].Cnt & (1u << 31)) ? Channels[3].DoRun(spucycles) : 0;

            if (ch0) Channels[0].PanOutput(ch0, left, right);
            if (ch2) Channels[2].PanOutput(ch2, left, right);

            if (ch1 && !(Cnt & (1<<12))) Channels[1].PanOutput(ch1, left, right);
            if (ch3 && !(Cnt & (1<<13))) Channels[3].PanOutput(ch3, left, right);

            for (int k = 0; k < nActiveHi; k++)
            {
                SPUChannel* chan = &Channels[activeHi[k]];
                if (!(chan->Cnt & (1u << 31))) continue;
                s32 channel = chan->DoRun(spucycles);
                if (channel) chan->PanOutput(channel, left, right);
            }

            if (Capture[0].Cnt & (1<<7))
            {
                s32 val = left >> 8;
                if      (val < -0x8000) val = -0x8000;
                else if (val > 0x7FFF)  val = 0x7FFF;
                Capture[0].Run(spucycles, val);
            }

            if (Capture[1].Cnt & (1<<7))
            {
                s32 val = right >> 8;
                if      (val < -0x8000) val = -0x8000;
                else if (val > 0x7FFF)  val = 0x7FFF;
                Capture[1].Run(spucycles, val);
            }

            switch (Cnt & 0x0300)
            {
            case 0x0000: leftoutput = left; break;
            case 0x0100: leftoutput = ((s64)ch1 * (128 - Channels[1].Pan)) >> 10; break;
            case 0x0200: leftoutput = ((s64)ch3 * (128 - Channels[3].Pan)) >> 10; break;
            case 0x0300:
                leftoutput = (((s64)ch1 * (128 - Channels[1].Pan)) >> 10) +
                             (((s64)ch3 * (128 - Channels[3].Pan)) >> 10);
                break;
            }

            switch (Cnt & 0x0C00)
            {
            case 0x0000: rightoutput = right; break;
            case 0x0400: rightoutput = ((s64)ch1 * Channels[1].Pan) >> 10; break;
            case 0x0800: rightoutput = ((s64)ch3 * Channels[3].Pan) >> 10; break;
            case 0x0C00:
                rightoutput = (((s64)ch1 * Channels[1].Pan) >> 10) +
                              (((s64)ch3 * Channels[3].Pan) >> 10);
                break;
            }
        }

        leftoutput = (((s64)leftoutput * MasterVolume) >> 7) >> 8;
        rightoutput = (((s64)rightoutput * MasterVolume) >> 7) >> 8;

        leftoutput += biasOff;
        rightoutput += biasOff;

        s16 output[2];
        if (Mute)
        {
            output[0] = 0;
            output[1] = 0;
        }
        else
        {
            output[0] = (s16)std::clamp(leftoutput, -0x8000, 0x7FFF);
            output[1] = (s16)std::clamp(rightoutput, -0x8000, 0x7FFF);
        }

        if (NDS.ConsoleType == 1)
            ((DSi&)NDS).I2S.SampleClock(output);

        if (Degrade10Bit)
        {
            output[0] &= 0xFFC0;
            output[1] &= 0xFFC0;
        }

        BlipTimer += spucycles;
        if (BlipTimer >= 8191 * 512)
            BlipTimer = 8191 * 512;

        if (output[0] != OutputLastSamples[0])
            blip_add_delta(BlipLeft, BlipTimer, (int)output[0] - OutputLastSamples[0]);
        if (output[1] != OutputLastSamples[1])
            blip_add_delta(BlipRight, BlipTimer, (int)output[1] - OutputLastSamples[1]);

        OutputLastSamples[0] = output[0];
        OutputLastSamples[1] = output[1];
    }

    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            st->ShadowCapCnt[0] = Capture[0].Cnt;
            st->ShadowCapCnt[1] = Capture[1].Cnt;
        }
        const u32 nextBatch = ((Capture[0].Cnt | Capture[1].Cnt) & (1 << 7)) ? 1u : 16u;
        NDS.ScheduleEvent(Event_SPU, true, MixInterval * nextBatch, 0, nextBatch);
    }
}

void SPU::EndFrame()
{
    if (!tInSpuWorker)
    {
        LocalSsrProfScope prof(SsrProf::Sound);
        SpuAsyncState* st = GetSpuState(this);
        if (st && !SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode &&
            !((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80))
        {
            const u64 seq = ++st->SubmittedSeq;
            st->PendingMixBatches = 0;
            PushSpuCmd(this, st, CmdEndFrame, 0, 0, seq, true);
            WaitSpuSeq(st, seq);
            for (int i = 0; i < 16; i++)
            {
                if (st->ShadowChHasOneShot[i] && !(Channels[i].Cnt & (1u << 31)))
                {
                    st->ShadowChCnt[i] = Channels[i].Cnt;
                    st->ShadowChHasOneShot[i] = false;
                    st->ShadowChMinTicks[i] = 0;
                }
            }
            return;
        }
        if (st)
            DrainSpuWorker(this, st);
    }

    blip_end_frame(BlipLeft, BlipTimer);
    blip_end_frame(BlipRight, BlipTimer);
    BlipTimer = 0;

    int avail = blip_samples_avail(BlipLeft);
    s16 temp[avail * 2];
    blip_read_samples(BlipLeft, temp, avail, true);
    blip_read_samples(BlipRight, temp + 1, avail, true);

    Platform::Mutex_Lock(AudioLock);
    const int mask = OutputBufferSize * 2 - 1;
    const int occupied = ((OutputBufferWritePos - OutputBufferReadPos) & mask) / 2;
    const int retained = std::min(avail, (int)OutputBufferSize - 1);
    const int skipped = avail - retained;
    const int write = (OutputBufferWritePos + skipped * 2) & mask;
    const int first = std::min(retained, (int)OutputBufferSize - write / 2);
    memcpy(OutputBuffer + write, temp + skipped * 2, first * 4);
    memcpy(OutputBuffer, temp + (skipped + first) * 2, (retained - first) * 4);
    OutputBufferWritePos = (write + retained * 2) & mask;
    if (occupied + avail >= OutputBufferSize)
        OutputBufferReadPos = (OutputBufferWritePos + 2) & mask;
    Platform::Mutex_Unlock(AudioLock);
}

void SPU::TrimOutput()
{
    SyncSpuWorker(*this);
    Platform::Mutex_Lock(AudioLock);
    const int halflimit = (OutputBufferSize / 2);

    int readpos = OutputBufferWritePos - (halflimit*2);
    if (readpos < 0) readpos += (OutputBufferSize*2);

    OutputBufferReadPos = readpos;
    Platform::Mutex_Unlock(AudioLock);
}

void SPU::DrainOutput()
{
    SyncSpuWorker(*this);
    Platform::Mutex_Lock(AudioLock);
    OutputBufferReadPos = 0;
    OutputBufferWritePos = 0;
    Platform::Mutex_Unlock(AudioLock);
}

void SPU::InitOutput()
{
    SyncSpuWorker(*this);
    Platform::Mutex_Lock(AudioLock);

    blip_set_rates(BlipLeft, INTERNAL_SAMPLE_RATE * OutputSkew, OutputSampleRate);
    blip_set_rates(BlipRight, INTERNAL_SAMPLE_RATE * OutputSkew, OutputSampleRate);

    u32 needSamples = (u32) ceil(INTERNAL_SAMPLE_RATE / 60 / INTERNAL_SAMPLE_RATE * OutputSampleRate);
    u32 newBufferSize = 512;
    while (newBufferSize < needSamples)
        newBufferSize <<= 1;
    newBufferSize <<= 1;

    if (newBufferSize != OutputBufferSize)
    {
        if (OutputBuffer != nullptr)
            free(OutputBuffer);
        OutputBuffer = (s16*) malloc(2 * newBufferSize * 2);
        OutputBufferSize = newBufferSize;
    }

    memset(OutputBuffer, 0, 2*OutputBufferSize*2);
    OutputBufferReadPos = 0;
    OutputBufferWritePos = 0;
    Platform::Mutex_Unlock(AudioLock);
}

int SPU::GetOutputSize() const
{
    Platform::Mutex_Lock(AudioLock);

    int ret;
    if (OutputBufferWritePos >= OutputBufferReadPos)
        ret = OutputBufferWritePos - OutputBufferReadPos;
    else
        ret = (OutputBufferSize*2) - OutputBufferReadPos + OutputBufferWritePos;

    ret >>= 1;

    Platform::Mutex_Unlock(AudioLock);
    return ret;
}

void SPU::Sync(bool wait)
{
    // this function is currently not used anywhere
    // depending on the usage context the thread safety measures could be made
    // a lot faster

    // sync to audio output in case the core is running too fast
    // * wait=true: wait until enough audio data has been played
    // * wait=false: merely skip some audio data to avoid a FIFO overflow

    const int halflimit = (OutputBufferSize / 2);

    if (wait)
    {
        // TODO: less CPU-intensive wait?
        while (GetOutputSize() > halflimit);
    }
    else if (GetOutputSize() > halflimit)
    {
        Platform::Mutex_Lock(AudioLock);

        int readpos = OutputBufferWritePos - (halflimit*2);
        if (readpos < 0) readpos += (OutputBufferSize*2);

        OutputBufferReadPos = readpos;

        Platform::Mutex_Unlock(AudioLock);
    }
}

int SPU::ReadOutput(s16* data, int samples)
{
    Platform::Mutex_Lock(AudioLock);
    const int mask = OutputBufferSize * 2 - 1;
    const int available = ((OutputBufferWritePos - OutputBufferReadPos) & mask) / 2;
    const int count = std::min(samples, available);
    if (count > 0)
    {
        const int first = std::min(count, (int)OutputBufferSize - (int)OutputBufferReadPos / 2);
        memcpy(data, OutputBuffer + OutputBufferReadPos, first * 4);
        memcpy(data + first * 2, OutputBuffer, (count - first) * 4);
        OutputBufferReadPos = (OutputBufferReadPos + count * 2) & mask;
    }
    Platform::Mutex_Unlock(AudioLock);
    return count;
}

void SPU::SetOutputSampleRate(double rate)
{
    SyncSpuWorker(*this);
    OutputSampleRate = rate;
    InitOutput();
}

void SPU::SetOutputSkew(double skew)
{
    SyncSpuWorker(*this);
    blip_set_rates(BlipLeft, INTERNAL_SAMPLE_RATE * skew, OutputSampleRate);
    blip_set_rates(BlipRight, INTERNAL_SAMPLE_RATE * skew, OutputSampleRate);
    OutputSkew = skew;
}


u8 SPU::Read8(u32 addr)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode &&
                !((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80))
            {
                if (addr < 0x04000500)
                {
                    const int ch = (addr >> 4) & 0xF;
                    const u32 reg = addr & 0xF;
                    if (reg <= 0x3)
                    {
                        if (st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0)
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                            UpdateShadowOneShot(st, ch, false, false);
                        }
                        return (u8)(st->ShadowChCnt[ch] >> (reg * 8));
                    }
                }
                else
                {
                    switch (addr)
                    {
                    case 0x04000500: return st->ShadowCnt & 0x7F;
                    case 0x04000501: return st->ShadowCnt >> 8;
                    case 0x04000508: return st->ShadowCapCnt[0];
                    case 0x04000509: return st->ShadowCapCnt[1];
                    }
                }
                Log(LogLevel::Warn, "unknown SPU read8 %08X\n", addr);
                return 0;
            }
            DrainSpuWorker(this, st);
        }
    }

    if (addr < 0x04000500)
    {
        SPUChannel* chan = &Channels[(addr >> 4) & 0xF];

        switch (addr & 0xF)
        {
        case 0x0: return chan->Cnt & 0xFF;
        case 0x1: return (chan->Cnt >> 8) & 0xFF;
        case 0x2: return (chan->Cnt >> 16) & 0xFF;
        case 0x3: return chan->Cnt >> 24;
        }
    }
    else
    {
        switch (addr)
        {
        case 0x04000500: return Cnt & 0x7F;
        case 0x04000501: return Cnt >> 8;

        case 0x04000508: return Capture[0].Cnt;
        case 0x04000509: return Capture[1].Cnt;
        }
    }

    Log(LogLevel::Warn, "unknown SPU read8 %08X\n", addr);
    return 0;
}

u16 SPU::Read16(u32 addr)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode &&
                !((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80))
            {
                if (addr < 0x04000500)
                {
                    const int ch = (addr >> 4) & 0xF;
                    const u32 reg = addr & 0xF;
                    if (reg == 0x0 || reg == 0x2)
                    {
                        if (st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0)
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                            UpdateShadowOneShot(st, ch, false, false);
                        }
                        return (reg == 0x0) ? (u16)(st->ShadowChCnt[ch] & 0xFFFF)
                                            : (u16)(st->ShadowChCnt[ch] >> 16);
                    }
                }
                else
                {
                    switch (addr)
                    {
                    case 0x04000500: return st->ShadowCnt;
                    case 0x04000504: return st->ShadowBias;
                    case 0x04000508: return st->ShadowCapCnt[0] | (st->ShadowCapCnt[1] << 8);
                    }
                }
                Log(LogLevel::Warn, "unknown SPU read16 %08X\n", addr);
                return 0;
            }
            DrainSpuWorker(this, st);
        }
    }

    if (addr < 0x04000500)
    {
        SPUChannel* chan = &Channels[(addr >> 4) & 0xF];

        switch (addr & 0xF)
        {
        case 0x0: return chan->Cnt & 0xFFFF;
        case 0x2: return chan->Cnt >> 16;
        }
    }
    else
    {
        switch (addr)
        {
        case 0x04000500: return Cnt;
        case 0x04000504: return Bias;

        case 0x04000508: return Capture[0].Cnt | (Capture[1].Cnt << 8);
        }
    }

    Log(LogLevel::Warn, "unknown SPU read16 %08X\n", addr);
    return 0;
}

u32 SPU::Read32(u32 addr)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode &&
                !((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80))
            {
                if (addr < 0x04000500)
                {
                    if ((addr & 0xF) == 0x0)
                    {
                        const int ch = (addr >> 4) & 0xF;
                        if (st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0)
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                            UpdateShadowOneShot(st, ch, false, false);
                        }
                        return st->ShadowChCnt[ch];
                    }
                }
                else
                {
                    switch (addr)
                    {
                    case 0x04000500: return st->ShadowCnt;
                    case 0x04000504: return st->ShadowBias;
                    case 0x04000508: return st->ShadowCapCnt[0] | (st->ShadowCapCnt[1] << 8);
                    case 0x04000510: return st->ShadowCapDst[0];
                    case 0x04000518: return st->ShadowCapDst[1];
                    }
                }
                Log(LogLevel::Warn, "unknown SPU read32 %08X\n", addr);
                return 0;
            }
            DrainSpuWorker(this, st);
        }
    }

    if (addr < 0x04000500)
    {
        SPUChannel* chan = &Channels[(addr >> 4) & 0xF];

        switch (addr & 0xF)
        {
        case 0x0: return chan->Cnt;
        }
    }
    else
    {
        switch (addr)
        {
        case 0x04000500: return Cnt;
        case 0x04000504: return Bias;

        case 0x04000508: return Capture[0].Cnt | (Capture[1].Cnt << 8);

        case 0x04000510: return Capture[0].DstAddr;
        case 0x04000518: return Capture[1].DstAddr;
        }
    }

    Log(LogLevel::Warn, "unknown SPU read32 %08X\n", addr);
    return 0;
}

void SPU::Write8(u32 addr, u8 val)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            const bool enablesCap = (addr == 0x04000508 || addr == 0x04000509) && ((val & 0x80) != 0);
            const bool capNow = ((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80) != 0;
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode && !capNow && !enablesCap)
            {
                if (addr < 0x04000500)
                {
                    const int ch = (addr >> 4) & 0xF;
                    const u32 reg = addr & 0xF;
                    if (reg <= 0x3)
                    {
                        const u32 mask = 0xFFu << (reg * 8);
                        if (st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0 &&
                            (reg < 0x3 || (val & 0x80u) != 0))
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                        }
                        const u32 oldCnt = st->ShadowChCnt[ch];
                        const u32 rawNew = (oldCnt & ~mask) | ((u32)val << (reg * 8));
                        const bool keyOn = ((rawNew & (1u << 31)) != 0) && ((oldCnt & (1u << 31)) == 0);
                        st->ShadowChCnt[ch] = rawNew & 0xFF7F837Fu;
                        const bool timingChanged = ((oldCnt ^ st->ShadowChCnt[ch]) & 0x78000000u) != 0;
                        UpdateShadowOneShot(st, ch, keyOn, timingChanged);
                    }
                }
                else
                {
                    switch (addr)
                    {
                    case 0x04000500: st->ShadowCnt = (st->ShadowCnt & 0xBF00u) | (val & 0x7Fu); break;
                    case 0x04000501: st->ShadowCnt = (st->ShadowCnt & 0x007Fu) | ((val & 0xBFu) << 8); break;
                    case 0x04000508: st->ShadowCapCnt[0] = (val & 0x8Fu) & ((val & 0x80u) ? 0xFFu : ~0x01u); break;
                    case 0x04000509: st->ShadowCapCnt[1] = (val & 0x8Fu) & ((val & 0x80u) ? 0xFFu : ~0x01u); break;
                    }
                }
                PushSpuCmd(this, st, CmdWrite8, addr, val, 0, false);
                return;
            }
            DrainSpuWorker(this, st);
            st->WasSyncMode = true;
        }
    }

    if (addr < 0x04000500)
    {
        SPUChannel* chan = &Channels[(addr >> 4) & 0xF];

        switch (addr & 0xF)
        {
        case 0x0: chan->SetCnt((chan->Cnt & 0xFFFFFF00) | val); return;
        case 0x1: chan->SetCnt((chan->Cnt & 0xFFFF00FF) | (val << 8)); return;
        case 0x2: chan->SetCnt((chan->Cnt & 0xFF00FFFF) | (val << 16)); return;
        case 0x3: chan->SetCnt((chan->Cnt & 0x00FFFFFF) | (val << 24)); return;
        }
    }
    else
    {
        switch (addr)
        {
        case 0x04000500:
            Cnt = (Cnt & 0xBF00) | (val & 0x7F);
            MasterVolume = Cnt & 0x7F;
            if (MasterVolume == 127) MasterVolume++;
            break;
        case 0x04000501:
            Cnt = (Cnt & 0x007F) | ((val & 0xBF) << 8);
            break;

        case 0x04000508:
            Capture[0].SetCnt(val);
            if (val & 0x03) Log(LogLevel::Warn, "!! UNSUPPORTED SPU CAPTURE MODE %02X\n", val);
            break;
        case 0x04000509:
            Capture[1].SetCnt(val);
            if (val & 0x03) Log(LogLevel::Warn, "!! UNSUPPORTED SPU CAPTURE MODE %02X\n", val);
            break;

        default:
            Log(LogLevel::Warn, "unknown SPU write8 %08X %02X\n", addr, val);
            return;
        }
        if (!tInSpuWorker)
        {
            if (SpuAsyncState* st = GetSpuState(this))
                RefreshShadowFromSPU(st, Cnt, Bias, Capture.data(), Channels.data());
        }
        return;
    }

    Log(LogLevel::Warn, "unknown SPU write8 %08X %02X\n", addr, val);
}

void SPU::Write16(u32 addr, u16 val)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            const bool enablesCap = (addr == 0x04000508) && ((val & 0x8080u) != 0);
            const bool capNow = ((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80) != 0;
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode && !capNow && !enablesCap)
            {
                if (addr < 0x04000500)
                {
                    const int ch = (addr >> 4) & 0xF;
                    switch (addr & 0xF)
                    {
                    case 0x0:
                        if (st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0)
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                        }
                        {
                            const u32 oldCnt = st->ShadowChCnt[ch];
                            const u32 rawNew = (oldCnt & 0xFFFF0000u) | val;
                            st->ShadowChCnt[ch] = rawNew & 0xFF7F837Fu;
                            const bool timingChanged = ((oldCnt ^ st->ShadowChCnt[ch]) & 0x78000000u) != 0;
                            UpdateShadowOneShot(st, ch, false, timingChanged);
                        }
                        break;
                    case 0x2:
                        if ((val & 0x8000u) != 0 && st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0)
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                        }
                        {
                            const u32 oldCnt = st->ShadowChCnt[ch];
                            const u32 rawNew = (oldCnt & 0x0000FFFFu) | ((u32)val << 16);
                            const bool keyOn = ((rawNew & (1u << 31)) != 0) && ((oldCnt & (1u << 31)) == 0);
                            st->ShadowChCnt[ch] = rawNew & 0xFF7F837Fu;
                            const bool timingChanged = ((oldCnt ^ st->ShadowChCnt[ch]) & 0x78000000u) != 0;
                            UpdateShadowOneShot(st, ch, keyOn, timingChanged);
                        }
                        break;
                    case 0x8:
                        st->ShadowChTimerReload[ch] = val;
                        if (st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] > 0)
                            st->ShadowChMinTicks[ch]--;
                        break;
                    case 0xA:
                        st->ShadowChLoopPos[ch] = (u32)val << 2;
                        if (st->ShadowChHasOneShot[ch]) UpdateShadowOneShot(st, ch, false, true);
                        break;
                    case 0xC:
                        st->ShadowChLength[ch] = ((((st->ShadowChLength[ch] >> 2) & 0xFFFF0000u) | val) & 0x001FFFFFu) << 2;
                        if (st->ShadowChHasOneShot[ch]) UpdateShadowOneShot(st, ch, false, true);
                        break;
                    case 0xE:
                        st->ShadowChLength[ch] = ((((st->ShadowChLength[ch] >> 2) & 0x0000FFFFu) | ((u32)val << 16)) & 0x001FFFFFu) << 2;
                        if (st->ShadowChHasOneShot[ch]) UpdateShadowOneShot(st, ch, false, true);
                        break;
                    }
                }
                else
                {
                    switch (addr)
                    {
                    case 0x04000500: st->ShadowCnt = val & 0xBF7Fu; break;
                    case 0x04000504: st->ShadowBias = val & 0x3FFu; break;
                    case 0x04000508:
                    {
                        u8 c0 = (u8)(val & 0x8Fu);
                        if (!(c0 & 0x80u)) c0 &= (u8)~0x01u;
                        u8 c1 = (u8)((val >> 8) & 0x8Fu);
                        if (!(c1 & 0x80u)) c1 &= (u8)~0x01u;
                        st->ShadowCapCnt[0] = c0;
                        st->ShadowCapCnt[1] = c1;
                        break;
                    }
                    }
                }
                PushSpuCmd(this, st, CmdWrite16, addr, val, 0, false);
                return;
            }
            DrainSpuWorker(this, st);
            st->WasSyncMode = true;
        }
    }

    if (addr < 0x04000500)
    {
        SPUChannel* chan = &Channels[(addr >> 4) & 0xF];

        switch (addr & 0xF)
        {
        case 0x0: chan->SetCnt((chan->Cnt & 0xFFFF0000) | val); return;
        case 0x2: chan->SetCnt((chan->Cnt & 0x0000FFFF) | (val << 16)); return;
        case 0x8:
            chan->SetTimerReload(val);
            if      ((addr & 0xF0) == 0x10) Capture[0].SetTimerReload(val);
            else if ((addr & 0xF0) == 0x30) Capture[1].SetTimerReload(val);
            return;
        case 0xA: chan->SetLoopPos(val); return;

        case 0xC: chan->SetLength(((chan->Length >> 2) & 0xFFFF0000) | val); return;
        case 0xE: chan->SetLength(((chan->Length >> 2) & 0x0000FFFF) | (val << 16)); return;
        }
    }
    else
    {
        switch (addr)
        {
        case 0x04000500:
            Cnt = val & 0xBF7F;
            MasterVolume = Cnt & 0x7F;
            if (MasterVolume == 127) MasterVolume++;
            break;

        case 0x04000504:
            Bias = val & 0x3FF;
            break;

        case 0x04000508:
            Capture[0].SetCnt(val & 0xFF);
            Capture[1].SetCnt(val >> 8);
            if (val & 0x0303) Log(LogLevel::Warn, "!! UNSUPPORTED SPU CAPTURE MODE %04X\n", val);
            break;

        case 0x04000514: Capture[0].SetLength(val); break;
        case 0x0400051C: Capture[1].SetLength(val); break;
        default:
            Log(LogLevel::Warn, "unknown SPU write16 %08X %04X\n", addr, val);
            return;
        }
        if (!tInSpuWorker)
        {
            if (SpuAsyncState* st = GetSpuState(this))
                RefreshShadowFromSPU(st, Cnt, Bias, Capture.data(), Channels.data());
        }
        return;
    }

    Log(LogLevel::Warn, "unknown SPU write16 %08X %04X\n", addr, val);
}

void SPU::Write32(u32 addr, u32 val)
{
    if (!tInSpuWorker)
    {
        if (SpuAsyncState* st = GetSpuState(this))
        {
            const bool enablesCap = (addr == 0x04000508) && ((val & 0x8080u) != 0);
            const bool capNow = ((st->ShadowCapCnt[0] | st->ShadowCapCnt[1]) & 0x80) != 0;
            if (!SpuForceSync() && NDS.ConsoleType != 1 && !st->WasSyncMode && !capNow && !enablesCap)
            {
                if (addr < 0x04000500)
                {
                    const int ch = (addr >> 4) & 0xF;
                    switch (addr & 0xF)
                    {
                    case 0x0:
                        if ((val & (1u << 31)) != 0 && st->ShadowChHasOneShot[ch] && st->ShadowChMinTicks[ch] <= 0)
                        {
                            DrainSpuWorker(this, st);
                            st->ShadowChCnt[ch] = Channels[ch].Cnt;
                        }
                        {
                            const u32 oldCnt = st->ShadowChCnt[ch];
                            const bool keyOn = ((val & (1u << 31)) != 0) && ((oldCnt & (1u << 31)) == 0);
                            st->ShadowChCnt[ch] = val & 0xFF7F837Fu;
                            const bool timingChanged = ((oldCnt ^ st->ShadowChCnt[ch]) & 0x78000000u) != 0;
                            UpdateShadowOneShot(st, ch, keyOn, timingChanged);
                        }
                        break;
                    case 0x8:
                        st->ShadowChLoopPos[ch] = (val >> 16) << 2;
                        st->ShadowChTimerReload[ch] = (u16)(val & 0xFFFFu);
                        if (st->ShadowChHasOneShot[ch]) UpdateShadowOneShot(st, ch, false, true);
                        break;
                    case 0xC:
                        st->ShadowChLength[ch] = (val & 0x001FFFFFu) << 2;
                        if (st->ShadowChHasOneShot[ch]) UpdateShadowOneShot(st, ch, false, true);
                        break;
                    }
                }
                else
                {
                    switch (addr)
                    {
                    case 0x04000500: st->ShadowCnt = val & 0xBF7Fu; break;
                    case 0x04000504: st->ShadowBias = val & 0x3FFu; break;
                    case 0x04000508:
                    {
                        u8 c0 = (u8)(val & 0x8Fu);
                        if (!(c0 & 0x80u)) c0 &= (u8)~0x01u;
                        u8 c1 = (u8)((val >> 8) & 0x8Fu);
                        if (!(c1 & 0x80u)) c1 &= (u8)~0x01u;
                        st->ShadowCapCnt[0] = c0;
                        st->ShadowCapCnt[1] = c1;
                        break;
                    }
                    case 0x04000510: st->ShadowCapDst[0] = val & 0x07FFFFFCu; break;
                    case 0x04000518: st->ShadowCapDst[1] = val & 0x07FFFFFCu; break;
                    }
                }
                PushSpuCmd(this, st, CmdWrite32, addr, val, 0, false);
                return;
            }
            DrainSpuWorker(this, st);
            st->WasSyncMode = true;
        }
    }

    if (addr < 0x04000500)
    {
        SPUChannel* chan = &Channels[(addr >> 4) & 0xF];

        switch (addr & 0xF)
        {
        case 0x0: chan->SetCnt(val); return;
        case 0x4: chan->SetSrcAddr(val); return;
        case 0x8:
            chan->SetLoopPos(val >> 16);
            val &= 0xFFFF;
            chan->SetTimerReload(val);
            if      ((addr & 0xF0) == 0x10) Capture[0].SetTimerReload(val);
            else if ((addr & 0xF0) == 0x30) Capture[1].SetTimerReload(val);
            return;
        case 0xC: chan->SetLength(val); return;
        }
    }
    else
    {
        switch (addr)
        {
        case 0x04000500:
            Cnt = val & 0xBF7F;
            MasterVolume = Cnt & 0x7F;
            if (MasterVolume == 127) MasterVolume++;
            break;

        case 0x04000504:
            Bias = val & 0x3FF;
            break;

        case 0x04000508:
            Capture[0].SetCnt(val & 0xFF);
            Capture[1].SetCnt(val >> 8);
            if (val & 0x0303) Log(LogLevel::Warn, "!! UNSUPPORTED SPU CAPTURE MODE %04X\n", val);
            break;

        case 0x04000510: Capture[0].SetDstAddr(val); break;
        case 0x04000514: Capture[0].SetLength(val & 0xFFFF); break;
        case 0x04000518: Capture[1].SetDstAddr(val); break;
        case 0x0400051C: Capture[1].SetLength(val & 0xFFFF); break;
        default:
            return;
        }
        if (!tInSpuWorker)
        {
            if (SpuAsyncState* st = GetSpuState(this))
                RefreshShadowFromSPU(st, Cnt, Bias, Capture.data(), Channels.data());
        }
    }
}

}
