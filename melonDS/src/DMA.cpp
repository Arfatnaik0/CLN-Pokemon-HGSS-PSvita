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
#include <algorithm>
#include <stdio.h>
#include "NDS.h"
#include "DSi.h"
#include "DMA.h"
#include "GPU.h"
#include "GPU3D.h"
#include "DMA_Timings.h"
#include "Platform.h"

namespace melonDS
{
using Platform::Log;
using Platform::LogLevel;

// DMA TIMINGS
//
// sequential timing:
// * 1 cycle per read or write
// * in 32bit mode, accessing a 16bit bus (mainRAM, palette, VRAM) incurs 1 cycle of penalty
// * in 32bit mode, transferring from mainRAM to another bank is 1 cycle faster
// * if source and destination are the same memory bank, there is a 1 cycle penalty
// * transferring from mainRAM to mainRAM is a trainwreck (all accesses are made nonsequential)
//
// nonsequential timing:
// * nonseq penalty is applied to the first read and write
// * I also figure it gets nonseq penalty again when resuming, after having been interrupted by
//   another DMA (TODO: check)
// * applied to all accesses for mainRAM->mainRAM, resulting in timings of 16-18 cycles per unit
//
// TODO: GBA slot
// TODO: re-add initial NS delay
// TODO: timings are nonseq when address is fixed/decrementing


DMA::DMA(u32 cpu, u32 num, melonDS::NDS& nds) :
    CPU(cpu),
    Num(num),
    NDS(nds)
{
    if (cpu == 0)
        CountMask = 0x001FFFFF;
    else
        CountMask = (num==3 ? 0x0000FFFF : 0x00003FFF);
}

void DMA::Reset()
{
    SrcAddr = 0;
    DstAddr = 0;
    Cnt = 0;
    if (CPU == 0) NDS.GXFIFODMAMask &= ~(1u << Num);

    StartMode = 0;
    CurSrcAddr = 0;
    CurDstAddr = 0;
    RemCount = 0;
    IterCount = 0;
    SrcAddrInc = 0;
    DstAddrInc = 0;

    Stall = false;

    Running = false;
    Executing = false;
    InProgress = false;
    MRAMBurstCount = 0;
    MRAMBurstTable = DMATiming::MRAMDummy;
}

void DMA::DoSavestate(Savestate* file)
{
    char magic[5] = "DMAx";
    magic[3] = '0' + Num + (CPU*4);
    file->Section(magic);

    file->Var32(&SrcAddr);
    file->Var32(&DstAddr);
    file->Var32(&Cnt);

    file->Var32(&StartMode);
    file->Var32(&CurSrcAddr);
    file->Var32(&CurDstAddr);
    file->Var32(&RemCount);
    file->Var32(&IterCount);
    file->Var32((u32*)&SrcAddrInc);
    file->Var32((u32*)&DstAddrInc);

    file->Var32(&Running);
    file->Bool32(&InProgress);
    file->Bool32(&IsGXFIFODMA);
    file->Var32(&MRAMBurstCount);
    file->Bool32(&Executing);
    file->Bool32(&Stall);

    file->VarArray(MRAMBurstTable.data(), sizeof(MRAMBurstTable));

    if (CPU == 0)
    {
        if ((Cnt & 0x80000000u) && StartMode == 0x07)
            NDS.GXFIFODMAMask |= (1u << Num);
        else
            NDS.GXFIFODMAMask &= ~(1u << Num);
    }
}

void DMA::WriteCnt(u32 val)
{
    u32 oldcnt = Cnt;
    Cnt = val;

    if ((!(oldcnt & 0x80000000)) && (val & 0x80000000))
    {
        CurSrcAddr = SrcAddr;
        CurDstAddr = DstAddr;

        switch (Cnt & 0x00600000)
        {
        case 0x00000000: DstAddrInc = 1; break;
        case 0x00200000: DstAddrInc = -1; break;
        case 0x00400000: DstAddrInc = 0; break;
        case 0x00600000: DstAddrInc = 1; break;
        }

        switch (Cnt & 0x01800000)
        {
        case 0x00000000: SrcAddrInc = 1; break;
        case 0x00800000: SrcAddrInc = -1; break;
        case 0x01000000: SrcAddrInc = 0; break;
        case 0x01800000: SrcAddrInc = 1; break;
        }

        if (CPU == 0)
        {
            StartMode = (Cnt >> 27) & 0x7;
            if (StartMode == 0x07) NDS.GXFIFODMAMask |= (1u << Num);
            else                   NDS.GXFIFODMAMask &= ~(1u << Num);
        }
        else
            StartMode = ((Cnt >> 28) & 0x3) | 0x10;

        if ((StartMode & 0x7) == 0)
            Start();
        else if (StartMode == 0x07)
            NDS.GPU.GPU3D.CheckFIFODMA();

        if (StartMode==0x06 || StartMode==0x13)
            Log(LogLevel::Warn, "UNIMPLEMENTED ARM%d DMA%d START MODE %02X, %08X->%08X\n", CPU?7:9, Num, StartMode, SrcAddr, DstAddr);
    }
    else if (CPU == 0 && !(val & 0x80000000))
    {
        NDS.GXFIFODMAMask &= ~(1u << Num);
    }
}

u32 DMA::TryRunImmediateGXFIFO(u32 val, s32& rcLeft) noexcept
{
    auto& gpu3d = NDS.GPU.GPU3D;
    if (__builtin_expect(
            CPU != 0 || NDS.ConsoleType != 0 || NDS.CPUStop != 0 ||
            ((NDS.ARM9.StopExecution & ~0xFF00u) != 0 ||
             (NDS.ARM9.StopExecution != 0 && !(NDS.ARM9.CPSR & 0x80u))) ||
            !gpu3d.IsAsyncGeomActive() || !gpu3d.GeometryEnabled ||
            (Cnt & 0x80000000u) != 0 || Running != 0 || InProgress ||
            DstAddr != 0x04000400u, 0))
        return 0u;

    const u32 count = val & 0x001FFFFFu;
    const u32 src = SrcAddr;
    if (__builtin_expect(count == 0u || count > 4096u || (src & 3u) != 0 || (src >> 24) != 2u, 0))
        return 0u;

    const u32 srcOff = src & NDS.MainRAMMask;
    const u32 bytes = count * 4u;
    if (__builtin_expect(srcOff + bytes > NDS.MainRAMMask + 1u, 0))
        return 0u;
    if (__builtin_expect(
            NDS.ARM9Regions[src >> 14] != Mem9_MainRAM ||
            NDS.ARM9Regions[(src + bytes - 4u) >> 14] != Mem9_MainRAM, 0))
        return 0u;

    struct BurstTiming
    {
        std::array<u16, 256> prefix {};
        u32 words = 0;
    };
    static const auto timings = [] {
        std::array<BurstTiming, 2> result {};
        for (u32 i = 0; i < result.size(); i++)
        {
            auto& timing = result[i];
            const auto& cycles = DMATiming::MRAMRead32Bursts[i];
            while (timing.words + 1 < cycles.size() && cycles[timing.words])
            {
                const u32 word = timing.words++;
                timing.prefix[word + 1] = timing.prefix[word] + cycles[word];
            }
        }
        return result;
    }();
    const u32 dst_n = NDS.ARM9MemTimings[0x04000400u >> 14][6];
    const u32 tidx = (dst_n == 2u) ? 0u : 1u;
    const auto& timing = timings[tidx];
    const u32 fullBursts = count / timing.words;
    const u32 remWords = count % timing.words;
    const u32 rawCycles = fullBursts * (u32)timing.prefix[timing.words] + (u32)timing.prefix[remWords];
    const u32 totalCycles = 8u + (rawCycles << NDS.ARM9ClockShift);
    if (__builtin_expect(rcLeft <= (s32)totalCycles, 0))
        return 0u;

    gpu3d.WriteToGXFIFO_Burst(reinterpret_cast<const u32*>(NDS.MainRAM + srcOff), count);
    CurSrcAddr = src + bytes;
    CurDstAddr = 0x04000400u;
    SrcAddrInc = 1;
    DstAddrInc = 0;
    StartMode = 0;
    IsGXFIFODMA = true;
    RemCount = 0;
    IterCount = 0;
    Running = 0;
    InProgress = false;
    Executing = false;
    Stall = false;
    Cnt = val & ~0x80000000u;
    NDS.GXFIFODMAMask &= ~(1u << Num);
    MRAMBurstTable = DMATiming::MRAMRead32Bursts[tidx];
    MRAMBurstCount = remWords ? remWords : timing.words;

    rcLeft -= (s32)totalCycles;
    if (val & 0x40000000u)
        NDS.SetIRQ(0, IRQ_DMA0 + Num);
    if ((NDS.ARM9.StopExecution & ~0xFF00u) != 0 || (NDS.ARM9.IRQ && !(NDS.ARM9.CPSR & 0x80u)))
        return 2u;
    return 1u;
}

void DMA::Start()
{
    if (Running) return;

    if (!InProgress)
    {
        u32 countmask;
        if (CPU == 0)
            countmask = 0x001FFFFF;
        else
            countmask = (Num==3 ? 0x0000FFFF : 0x00003FFF);

        RemCount = Cnt & countmask;
        if (!RemCount)
            RemCount = countmask+1;
    }

    if (StartMode == 0x07 && RemCount > 112)
        IterCount = 112;
    else
        IterCount = RemCount;

    if ((Cnt & 0x01800000) == 0x01800000)
        CurSrcAddr = SrcAddr;

    if ((Cnt & 0x00600000) == 0x00600000)
        CurDstAddr = DstAddr;

    //printf("ARM%d DMA%d %08X %02X %08X->%08X %d bytes %dbit\n", CPU?7:9, Num, Cnt, StartMode, CurSrcAddr, CurDstAddr, RemCount*((Cnt&0x04000000)?4:2), (Cnt&0x04000000)?32:16);

    IsGXFIFODMA = (CPU == 0 && (CurSrcAddr>>24) == 0x02 && CurDstAddr == 0x04000400 && DstAddrInc == 0);

    // TODO eventually: not stop if we're running code in ITCM

    Running = 2;

    // safety measure
    MRAMBurstTable = DMATiming::MRAMDummy;

    InProgress = true;
    NDS.StopCPU(CPU, 1<<Num);
}

u32 DMA::UnitTimings9_16(bool burststart)
{
    u32 src_id = CurSrcAddr >> 14;
    u32 dst_id = CurDstAddr >> 14;

    u32 src_rgn = NDS.ARM9Regions[src_id];
    u32 dst_rgn = NDS.ARM9Regions[dst_id];

    u32 src_n, src_s, dst_n, dst_s;
    src_n = NDS.ARM9MemTimings[src_id][4];
    src_s = NDS.ARM9MemTimings[src_id][5];
    dst_n = NDS.ARM9MemTimings[dst_id][4];
    dst_s = NDS.ARM9MemTimings[dst_id][5];

    if (src_rgn == Mem9_MainRAM)
    {
        if (dst_rgn == Mem9_MainRAM)
            return 16;

        if (SrcAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (dst_rgn == Mem9_GBAROM)
                {
                    if (dst_s == 4)
                        MRAMBurstTable = DMATiming::MRAMRead16Bursts[1];
                    else
                        MRAMBurstTable = DMATiming::MRAMRead16Bursts[2];
                }
                else
                    MRAMBurstTable = DMATiming::MRAMRead16Bursts[0];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            // TODO: not quite right for GBA slot
            return (((CurSrcAddr & 0x1F) == 0x1E) ? 7 : 8) +
                   (burststart ? dst_n : dst_s);
        }
    }
    else if (dst_rgn == Mem9_MainRAM)
    {
        if (DstAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (src_rgn == Mem9_GBAROM)
                {
                    if (src_s == 4)
                        MRAMBurstTable = DMATiming::MRAMWrite16Bursts[1];
                    else
                        MRAMBurstTable = DMATiming::MRAMWrite16Bursts[2];
                }
                else
                    MRAMBurstTable = DMATiming::MRAMWrite16Bursts[0];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            return (burststart ? src_n : src_s) + 7;
        }
    }
    else if (src_rgn & dst_rgn)
    {
        return src_n + dst_n + 1;
    }
    else
    {
        if (burststart)
            return src_n + dst_n;
        else
            return src_s + dst_s;
    }
}

u32 DMA::UnitTimings9_32(bool burststart)
{
    u32 src_id = CurSrcAddr >> 14;
    u32 dst_id = CurDstAddr >> 14;

    u32 src_rgn = NDS.ARM9Regions[src_id];
    u32 dst_rgn = NDS.ARM9Regions[dst_id];

    u32 src_n, src_s, dst_n, dst_s;
    src_n = NDS.ARM9MemTimings[src_id][6];
    src_s = NDS.ARM9MemTimings[src_id][7];
    dst_n = NDS.ARM9MemTimings[dst_id][6];
    dst_s = NDS.ARM9MemTimings[dst_id][7];

    if (src_rgn == Mem9_MainRAM)
    {
        if (dst_rgn == Mem9_MainRAM)
            return 18;

        if (SrcAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (dst_rgn == Mem9_GBAROM)
                {
                    if (dst_s == 8)
                        MRAMBurstTable = DMATiming::MRAMRead32Bursts[2];
                    else
                        MRAMBurstTable = DMATiming::MRAMRead32Bursts[3];
                }
                else if (dst_n == 2)
                    MRAMBurstTable = DMATiming::MRAMRead32Bursts[0];
                else
                    MRAMBurstTable = DMATiming::MRAMRead32Bursts[1];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            // TODO: not quite right for GBA slot
            return (((CurSrcAddr & 0x1F) == 0x1C) ? (dst_n==2 ? 7:8) : 9) +
                   (burststart ? dst_n : dst_s);
        }
    }
    else if (dst_rgn == Mem9_MainRAM)
    {
        if (DstAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (src_rgn == Mem9_GBAROM)
                {
                    if (src_s == 8)
                        MRAMBurstTable = DMATiming::MRAMWrite32Bursts[2];
                    else
                        MRAMBurstTable = DMATiming::MRAMWrite32Bursts[3];
                }
                else if (src_n == 2)
                    MRAMBurstTable = DMATiming::MRAMWrite32Bursts[0];
                else
                    MRAMBurstTable = DMATiming::MRAMWrite32Bursts[1];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            return (burststart ? src_n : src_s) + 8;
        }
    }
    else if (src_rgn & dst_rgn)
    {
        return src_n + dst_n + 1;
    }
    else
    {
        if (burststart)
            return src_n + dst_n;
        else
            return src_s + dst_s;
    }
}

// TODO: the ARM7 ones don't take into account that the two wifi regions have different timings

u32 DMA::UnitTimings7_16(bool burststart)
{
    u32 src_id = CurSrcAddr >> 15;
    u32 dst_id = CurDstAddr >> 15;

    u32 src_rgn = NDS.ARM7Regions[src_id];
    u32 dst_rgn = NDS.ARM7Regions[dst_id];

    u32 src_n, src_s, dst_n, dst_s;
    src_n = NDS.ARM7MemTimings[src_id][0];
    src_s = NDS.ARM7MemTimings[src_id][1];
    dst_n = NDS.ARM7MemTimings[dst_id][0];
    dst_s = NDS.ARM7MemTimings[dst_id][1];

    if (src_rgn == Mem7_MainRAM)
    {
        if (dst_rgn == Mem7_MainRAM)
            return 16;

        if (SrcAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (dst_rgn == Mem7_GBAROM || dst_rgn == Mem7_Wifi0 || dst_rgn == Mem7_Wifi1)
                {
                    if (dst_s == 4)
                        MRAMBurstTable = DMATiming::MRAMRead16Bursts[1];
                    else
                        MRAMBurstTable = DMATiming::MRAMRead16Bursts[2];
                }
                else
                    MRAMBurstTable = DMATiming::MRAMRead16Bursts[0];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            // TODO: not quite right for GBA slot
            return (((CurSrcAddr & 0x1F) == 0x1E) ? 7 : 8) +
                   (burststart ? dst_n : dst_s);
        }
    }
    else if (dst_rgn == Mem7_MainRAM)
    {
        if (DstAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (src_rgn == Mem7_GBAROM || src_rgn == Mem7_Wifi0 || src_rgn == Mem7_Wifi1)
                {
                    if (src_s == 4)
                        MRAMBurstTable = DMATiming::MRAMWrite16Bursts[1];
                    else
                        MRAMBurstTable = DMATiming::MRAMWrite16Bursts[2];
                }
                else
                    MRAMBurstTable = DMATiming::MRAMWrite16Bursts[0];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            return (burststart ? src_n : src_s) + 7;
        }
    }
    else if (src_rgn & dst_rgn)
    {
        return src_n + dst_n + 1;
    }
    else
    {
        if (burststart)
            return src_n + dst_n;
        else
            return src_s + dst_s;
    }
}

u32 DMA::UnitTimings7_32(bool burststart)
{
    u32 src_id = CurSrcAddr >> 15;
    u32 dst_id = CurDstAddr >> 15;

    u32 src_rgn = NDS.ARM7Regions[src_id];
    u32 dst_rgn = NDS.ARM7Regions[dst_id];

    u32 src_n, src_s, dst_n, dst_s;
    src_n = NDS.ARM7MemTimings[src_id][2];
    src_s = NDS.ARM7MemTimings[src_id][3];
    dst_n = NDS.ARM7MemTimings[dst_id][2];
    dst_s = NDS.ARM7MemTimings[dst_id][3];

    if (src_rgn == Mem7_MainRAM)
    {
        if (dst_rgn == Mem7_MainRAM)
            return 18;

        if (SrcAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (dst_rgn == Mem7_GBAROM || dst_rgn == Mem7_Wifi0 || dst_rgn == Mem7_Wifi1)
                {
                    if (dst_s == 8)
                        MRAMBurstTable = DMATiming::MRAMRead32Bursts[2];
                    else
                        MRAMBurstTable = DMATiming::MRAMRead32Bursts[3];
                }
                else if (dst_n == 2)
                    MRAMBurstTable = DMATiming::MRAMRead32Bursts[0];
                else
                    MRAMBurstTable = DMATiming::MRAMRead32Bursts[1];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            // TODO: not quite right for GBA slot
            return (((CurSrcAddr & 0x1F) == 0x1C) ? (dst_n==2 ? 7:8) : 9) +
                   (burststart ? dst_n : dst_s);
        }
    }
    else if (dst_rgn == Mem7_MainRAM)
    {
        if (DstAddrInc > 0)
        {
            if (burststart || MRAMBurstTable[MRAMBurstCount] == 0)
            {
                MRAMBurstCount = 0;

                if (src_rgn == Mem7_GBAROM || src_rgn == Mem7_Wifi0 || src_rgn == Mem7_Wifi1)
                {
                    if (src_s == 8)
                        MRAMBurstTable = DMATiming::MRAMWrite32Bursts[2];
                    else
                        MRAMBurstTable = DMATiming::MRAMWrite32Bursts[3];
                }
                else if (src_n == 2)
                    MRAMBurstTable = DMATiming::MRAMWrite32Bursts[0];
                else
                    MRAMBurstTable = DMATiming::MRAMWrite32Bursts[1];
            }

            u32 ret = MRAMBurstTable[MRAMBurstCount++];
            return ret;
        }
        else
        {
            return (burststart ? src_n : src_s) + 8;
        }
    }
    else if (src_rgn & dst_rgn)
    {
        return src_n + dst_n + 1;
    }
    else
    {
        if (burststart)
            return src_n + dst_n;
        else
            return src_s + dst_s;
    }
}

void DMA::Run9()
{
    if (NDS.ARM9Timestamp >= NDS.ARM9Target) return;

    Executing = true;

    // add NS penalty for first accesses in burst
    bool burststart = (Running == 2);
    Running = 1;

#ifndef JIT_ENABLED
    // Plain DS RAM has constant DMA timing. Stop each copy at a page or
    // scheduler boundary, including the last unit that reaches the deadline.
    if (NDS.ConsoleType == 0 && SrcAddrInc == 1 && DstAddrInc == 1)
    {
        const bool wide = (Cnt & (1u << 26)) != 0;
        const u32 width = wide ? 4u : 2u;
        const u32 cycles = (wide ? 18u : 16u) << NDS.ARM9ClockShift;
        while (IterCount && !Stall && NDS.ARM9Timestamp < NDS.ARM9Target &&
               (CurSrcAddr >> 24) == 2 && (CurDstAddr >> 24) == 2 &&
               !rc_ram_page_active[(CurDstAddr >> 12) & 0x7FFu])
        {
            const u32 src = CurSrcAddr & NDS.MainRAMMask & ~(width - 1);
            const u32 dst = CurDstAddr & NDS.MainRAMMask & ~(width - 1);
            u32 units = std::min(IterCount, (0x1000u - std::max(src & 0xFFFu, dst & 0xFFFu)) / width);
            if (units < 2) break;
            const u64 remaining = NDS.ARM9Target - NDS.ARM9Timestamp;
            if (units * cycles >= remaining)
                units = 1u + ((u32)remaining - 1u) / cycles;
            const u32 bytes = units * width;
            if (dst < src + bytes && src < dst + bytes) break;
            memcpy(NDS.MainRAM + dst, NDS.MainRAM + src, bytes);
            CurSrcAddr += bytes;
            CurDstAddr += bytes;
            IterCount -= units;
            RemCount -= units;
            NDS.ARM9Timestamp += units * cycles;
            burststart = false;
        }
    }
#endif

    if (!(Cnt & (1<<26)))
    {
        while (IterCount > 0 && !Stall && NDS.ARM9Timestamp < NDS.ARM9Target)
        {
            NDS.ARM9Timestamp += (UnitTimings9_16(burststart) << NDS.ARM9ClockShift);
            burststart = false;

            NDS.ARM9Write16(CurDstAddr, NDS.ARM9Read16(CurSrcAddr));

            CurSrcAddr += SrcAddrInc<<1;
            CurDstAddr += DstAddrInc<<1;
            IterCount--;
            RemCount--;

            if (NDS.ARM9Timestamp >= NDS.ARM9Target) break;
        }
    }
    else
    {
        if (IsGXFIFODMA && SrcAddrInc == 1 && !MRAMBurstTable.empty() &&
            NDS.ARM9Regions[CurSrcAddr >> 14] == Mem9_MainRAM)
        {
            const u32 dst_n = NDS.ARM9MemTimings[0x04000400 >> 14][6];
            const auto& table = DMATiming::MRAMRead32Bursts[dst_n == 2 ? 0 : 1];
            struct BurstTiming
            {
                std::array<u16, 256> prefix {};
                u32 words = 0;
            };
            static const auto timings = [] {
                std::array<BurstTiming, 2> result {};
                for (u32 i = 0; i < result.size(); i++)
                {
                    auto& timing = result[i];
                    const auto& cycles = DMATiming::MRAMRead32Bursts[i];
                    while (timing.words + 1 < cycles.size() && cycles[timing.words])
                    {
                        const u32 word = timing.words++;
                        timing.prefix[word + 1] = timing.prefix[word] + cycles[word];
                    }
                }
                return result;
            }();
            const auto& timing = timings[dst_n == 2 ? 0 : 1];
            const u8 clockShift = NDS.ARM9ClockShift;
            const u8* const mram = NDS.MainRAM;
            const u32 mramMask = NDS.MainRAMMask;
            auto& gpu3d = NDS.GPU.GPU3D;
            const bool matchingTable = MRAMBurstTable == table;
            bool replacedTable = false;
            const u8* curTable = MRAMBurstTable.data();

            while (IterCount > 0 && !Stall && (CurSrcAddr >> 24) == 2 &&
                   NDS.ARM9Regions[CurSrcAddr >> 14] == Mem9_MainRAM)
            {
                if (burststart || MRAMBurstCount >= MRAMBurstTable.size() || curTable[MRAMBurstCount] == 0)
                {
                    MRAMBurstCount = 0;
                    curTable = table.data();
                    replacedTable = true;
                }
                burststart = false;

                const u32 remInPage = (0x4000u - (CurSrcAddr & 0x3FFFu)) >> 2;
                const bool asyncG3D = gpu3d.IsAsyncGeomActive();
                const u32 fifoLevel = asyncG3D ? 0u : gpu3d.CmdFIFO.Level();
                const u32 fifoRoom = asyncG3D ? IterCount : (fifoLevel < 252 ? (252u - fifoLevel) >> 2 : 0u);
                if ((replacedTable || matchingTable) && MRAMBurstCount < timing.words)
                {
                    u32 words = std::min({IterCount, remInPage, fifoRoom, timing.words - MRAMBurstCount});
                    if (words > 1)
                    {
                        const u32 start = MRAMBurstCount;
                        const u64 remaining = NDS.ARM9Target - NDS.ARM9Timestamp;
                        const auto cycles = [&](u32 count) {
                            return (u32)(timing.prefix[start + count] - timing.prefix[start]) << clockShift;
                        };
                        // Match the scalar DMA loop: include the first word that reaches the target.
                        if (cycles(words) >= remaining)
                        {
                            u32 low = 1, high = words;
                            while (low < high)
                            {
                                const u32 mid = (low + high) / 2;
                                if (cycles(mid) < remaining) low = mid + 1;
                                else high = mid;
                            }
                            words = low;
                        }
                        MRAMBurstCount += words;
                        NDS.ARM9Timestamp += cycles(words);
                        gpu3d.WriteToGXFIFO_Burst((const u32*)&mram[CurSrcAddr & mramMask & ~3u], words);
                        CurSrcAddr += words * 4u;
                        IterCount -= words;
                        RemCount -= words;
                        if (NDS.ARM9Timestamp >= NDS.ARM9Target) break;
                        continue;
                    }
                }

                NDS.ARM9Timestamp += (curTable[MRAMBurstCount++] << clockShift);

                const u32 val = *(const u32*)&mram[CurSrcAddr & mramMask & ~3u];
                gpu3d.WriteToGXFIFO(val);

                CurSrcAddr += 4;
                IterCount--;
                RemCount--;

                if (NDS.ARM9Timestamp >= NDS.ARM9Target) break;
            }
            if (replacedTable)
                MRAMBurstTable = table;
        }
        else if (SrcAddrInc == 1 && DstAddrInc == 1 &&
                 NDS.ARM9Regions[CurSrcAddr >> 14] == Mem9_MainRAM &&
                 NDS.ARM9Regions[CurDstAddr >> 14] == Mem9_MainRAM)
        {
            const u8 clockShift = NDS.ARM9ClockShift;
            while (IterCount > 0 && !Stall && NDS.ARM9Timestamp < NDS.ARM9Target &&
                   NDS.ARM9Regions[CurSrcAddr >> 14] == Mem9_MainRAM &&
                   NDS.ARM9Regions[CurDstAddr >> 14] == Mem9_MainRAM)
            {
                burststart = false;
                NDS.ARM9Timestamp += (18u << clockShift);

                NDS.ARM9Write32(CurDstAddr, *(const u32*)&NDS.MainRAM[CurSrcAddr & NDS.MainRAMMask & ~3u]);

                CurSrcAddr += 4;
                CurDstAddr += 4;
                IterCount--;
                RemCount--;

                if (NDS.ARM9Timestamp >= NDS.ARM9Target) break;
            }
        }

        while (IterCount > 0 && !Stall && NDS.ARM9Timestamp < NDS.ARM9Target)
        {
            NDS.ARM9Timestamp += (UnitTimings9_32(burststart) << NDS.ARM9ClockShift);
            burststart = false;

            NDS.ARM9Write32(CurDstAddr, NDS.ARM9Read32(CurSrcAddr));

            CurSrcAddr += SrcAddrInc<<2;
            CurDstAddr += DstAddrInc<<2;
            IterCount--;
            RemCount--;

            if (NDS.ARM9Timestamp >= NDS.ARM9Target) break;
        }
    }

    Executing = false;
    Stall = false;

    if (RemCount)
    {
        if (IterCount == 0)
        {
            Running = 0;
            NDS.ResumeCPU(0, 1<<Num);

            if (StartMode == 0x07)
                NDS.GPU.GPU3D.CheckFIFODMA();
        }

        return;
    }

    if (!(Cnt & (1<<25)))
    {
        Cnt &= ~(1<<31);
        NDS.GXFIFODMAMask &= ~(1u << Num);
    }

    if (Cnt & (1<<30))
        NDS.SetIRQ(0, IRQ_DMA0 + Num);

    Running = 0;
    InProgress = false;
    NDS.ResumeCPU(0, 1<<Num);
}

void DMA::Run7()
{
    if (NDS.ARM7Timestamp >= NDS.ARM7Target) return;

    Executing = true;

    // add NS penalty for first accesses in burst
    bool burststart = (Running == 2);
    Running = 1;

    if (!(Cnt & (1<<26)))
    {
        while (IterCount > 0 && !Stall)
        {
            NDS.ARM7Timestamp += UnitTimings7_16(burststart);
            burststart = false;

            NDS.ARM7Write16(CurDstAddr, NDS.ARM7Read16(CurSrcAddr));

            CurSrcAddr += SrcAddrInc<<1;
            CurDstAddr += DstAddrInc<<1;
            IterCount--;
            RemCount--;

            if (NDS.ARM7Timestamp >= NDS.ARM7Target) break;
        }
    }
    else
    {
        while (IterCount > 0 && !Stall)
        {
            NDS.ARM7Timestamp += UnitTimings7_32(burststart);
            burststart = false;

            NDS.ARM7Write32(CurDstAddr, NDS.ARM7Read32(CurSrcAddr));

            CurSrcAddr += SrcAddrInc<<2;
            CurDstAddr += DstAddrInc<<2;
            IterCount--;
            RemCount--;

            if (NDS.ARM7Timestamp >= NDS.ARM7Target) break;
        }
    }

    Executing = false;
    Stall = false;

    if (RemCount)
    {
        if (IterCount == 0)
        {
            Running = 0;
            NDS.ResumeCPU(1, 1<<Num);
        }

        return;
    }

    if (!(Cnt & (1<<25)))
        Cnt &= ~(1<<31);

    if (Cnt & (1<<30))
        NDS.SetIRQ(1, IRQ_DMA0 + Num);

    Running = 0;
    InProgress = false;
    NDS.ResumeCPU(1, 1<<Num);
}

void DMA::Run()
{
    if (!Running) return;
    SsrProf::Scope prof(SsrProf::DMA); // ssrecomp
    if (CPU == 0) return Run9();
    else          return Run7();
}

}
