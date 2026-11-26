// Accelerate complete iterations of the SDK's ARM halfword-copy loop.
// Keep the same guest timestamps, registers, flags and memory bus operations.
#include "recomp_gen.h"
#include "recomp_loops.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace melonDS
{
namespace
{
constexpr u32 Copy16Loop[] = {
    0xE15C0002, 0xBA000000, 0xEA000000, 0xE19030BC,
    0xBA000000, 0xEA000000, 0xE18130BC, 0xBA000000,
    0xEA000000, 0xE28CC002, 0xBAFFFFF4, 0xE12FFF1E
};

template<size_t N>
bool MatchLoop(ARMv5& cpu, u32 pc, u32 chunkEnd, const u32 (&pattern)[N])
{
    const u32 stop = cpu.StopExecution;
    if (cpu.TraceHook || rc_single || (stop & ~0xFF00u) || (stop && !(cpu.CPSR & 0x80u)) || cpu.Cycles || (cpu.CPSR & 0x20))
        return false;
    // All internal branches must keep the same permissions and fetch timing.
    if (pc < 0x02000000 || pc >= chunkEnd || chunkEnd - pc < sizeof(pattern) ||
        (pc & 0xFFF) + sizeof(pattern) > 0x1000 || pc < cpu.ITCMSize)
        return false;
    if (cpu.RegionCodeCycles != 0xFF || (cpu.PU_Map[pc >> 12] & 0x44) != 0x44 ||
        cpu.CodeMem.Mem != cpu.NDS.MainRAM || cpu.CodeMem.Mask != cpu.NDS.MainRAMMask)
        return false;
    if (cpu.NextInstr[0] != pattern[0] || cpu.NextInstr[1] != pattern[1]) return false;
    return memcmp(cpu.NDS.MainRAM + (pc & cpu.NDS.MainRAMMask), pattern, sizeof(pattern)) == 0;
}

u32 CachedFetchCycles(u32 address)
{
    return (address & 31) ? 1 : 3;
}

// I/O accesses can reschedule the CPU or raise an interrupt during an iteration.
// Use ordinary memory and video RAM only, with permissions checked before access.
bool CopyAddress(ARMv5& cpu, u32 address, bool write)
{
    if (!(cpu.PU_Map[address >> 12] & (write ? 2 : 1))) return false;
    if (address < cpu.ITCMSize || (address & cpu.DTCMMask) == cpu.DTCMBase) return true;
    const u32 region = address >> 24;
    return region == 2 || region == 5 || region == 6 || region == 7;
}

u32 DataCycles16(ARMv5& cpu, u32 address)
{
    if (address < cpu.ITCMSize || (address & cpu.DTCMMask) == cpu.DTCMBase) return 1;
    return cpu.MemTimings[address >> 12][1];
}

u32 AccessCycles(u32 code, u32 data)
{
    return std::max(code + data > 6 ? code + data - 6 : 0u, std::max(code, data));
}

u32 DataCycles32(ARMv5& cpu, u32 address)
{
    if (address < cpu.ITCMSize || (address & cpu.DTCMMask) == cpu.DTCMBase) return 1;
    return cpu.MemTimings[address >> 12][2];
}

u32 DataCycles32S(ARMv5& cpu, u32 address)
{
    if (address < cpu.ITCMSize || (address & cpu.DTCMMask) == cpu.DTCMBase) return 1;
    return cpu.MemTimings[address >> 12][3];
}

u32 DataCycles32Burst8(ARMv5& cpu, u32 address)
{
    u32 d = DataCycles32(cpu, address);
    for (u32 w = 1; w < 8; ++w)
        d += DataCycles32S(cpu, address + w * 4u);
    return d;
}

template<class Word>
u32 FillMainRam(ARMv5& cpu, u32 pc, u32 codeBytes, u32 destination, Word fillValue,
                u32 maxWords, u32 instructionCycles, u32 writeFetch)
{
    constexpr u32 width = sizeof(Word);
    if (maxWords < 2 || cpu.NDS.ConsoleType != 0 ||
        (destination & (width - 1)) ||
        (destination >> 24) != 2 ||
        destination < cpu.ITCMSize ||
        (destination & cpu.DTCMMask) == cpu.DTCMBase)
        return 0;
    if (!(cpu.PU_Map[destination >> 12] & 2))
        return 0;

    const auto& nds = cpu.NDS;
    if (nds.ARM9Timestamp >= nds.ARM9Target) return 0;
    const u32 destOffset = destination & nds.MainRAMMask;
    const u32 codeOffset = pc & nds.MainRAMMask;
    const u32 timing = width == 2 ? 1 : 2;
    const u32 writeCycles = cpu.MemTimings[destination >> 12][timing];
    const u32 cycles = instructionCycles + AccessCycles(writeFetch, writeCycles);
    const u32 remaining = static_cast<u32>(std::min<u64>(nds.ARM9Target - nds.ARM9Timestamp, 0xFFFFFFFFu));
    const u32 count = std::min({maxWords, remaining / cycles, (0x1000u - (destination & 0xFFFu)) / width});
    const u32 bytes = count * width;
    if (count < 2 || (destOffset < codeOffset + codeBytes && codeOffset < destOffset + bytes))
        return 0;

    u8* const dst = nds.MainRAM + destOffset;
    const u8 lo = static_cast<u8>(fillValue & 0xFFu);
    bool byteRepeat;
    if constexpr (width == 2)
        byteRepeat = (fillValue == static_cast<u16>((static_cast<u16>(lo) << 8) | lo));
    else
        byteRepeat = (fillValue == static_cast<u32>(lo) * 0x01010101u);
    if (byteRepeat)
    {
        memset(dst, lo, bytes);
    }
    else
    {
        Word* wdst = reinterpret_cast<Word*>(dst);
        for (u32 i = 0; i < count; ++i)
            wdst[i] = fillValue;
    }
    rc_mark_ram_write(&cpu, destination);
    cpu.DataRegion = destination + bytes - width;
    cpu.DataCycles = writeCycles;
    cpu.NDS.ARM9Timestamp += static_cast<u64>(count) * cycles;
    return count;
}

u32 FillMainRam32B(ARMv5& cpu, u32 pc, u32 codeBytes, u32 destination, const u32 vals[8],
                   u32 maxBlocks, u32 instructionCycles, u32 writeFetch)
{
    if (maxBlocks == 0 || cpu.NDS.ConsoleType != 0 ||
        (destination & 3u) ||
        (destination >> 24) != 2 ||
        destination < cpu.ITCMSize ||
        (destination & cpu.DTCMMask) == cpu.DTCMBase)
        return 0;
    if (!(cpu.PU_Map[destination >> 12] & 2))
        return 0;

    const auto& nds = cpu.NDS;
    if (nds.ARM9Timestamp >= nds.ARM9Target) return 0;
    const u32 destOffset = destination & nds.MainRAMMask;
    const u32 codeOffset = pc & nds.MainRAMMask;
    const u32 writeCycles = static_cast<u32>(cpu.MemTimings[destination >> 12][2]) +
        7u * static_cast<u32>(cpu.MemTimings[destination >> 12][3]);
    const u32 cycles = instructionCycles + AccessCycles(writeFetch, writeCycles);
    const u32 remaining = static_cast<u32>(std::min<u64>(nds.ARM9Target - nds.ARM9Timestamp, 0xFFFFFFFFu));
    const u32 count = std::min({maxBlocks, remaining / cycles, (0x1000u - (destination & 0xFFFu)) >> 5});
    const u32 bytes = count << 5;
    if (count == 0 || (destOffset < codeOffset + codeBytes && codeOffset < destOffset + bytes))
        return 0;

    u8* const dst = nds.MainRAM + destOffset;
    const u32 v0 = vals[0];
    const u8 lo = static_cast<u8>(v0 & 0xFFu);
    if (v0 == static_cast<u32>(lo) * 0x01010101u &&
        vals[1] == v0 && vals[2] == v0 && vals[3] == v0 &&
        vals[4] == v0 && vals[5] == v0 && vals[6] == v0 && vals[7] == v0)
    {
        memset(dst, lo, bytes);
    }
    else
    {
        for (u32 b = 0; b < count; ++b)
            memcpy(dst + (b << 5), vals, 32u);
    }
    rc_mark_ram_write(&cpu, destination);
    cpu.DataRegion = destination + bytes - 32u;
    cpu.DataCycles = writeCycles;
    cpu.NDS.ARM9Timestamp += static_cast<u64>(count) * cycles;
    return count;
}

u32 CopyMainRam32B(ARMv5& cpu, u32 pc, u32 codeBytes, u32 source, u32 destination,
                   u32 maxBlocks, u32 instructionCycles, u32 readFetch, u32 writeFetch,
                   u32* dstRegs2to9)
{
    if (maxBlocks == 0 || cpu.NDS.ConsoleType != 0 ||
        ((source | destination) & 3u) ||
        (source >> 24) != 2 || (destination >> 24) != 2 ||
        source < cpu.ITCMSize || destination < cpu.ITCMSize ||
        (source & cpu.DTCMMask) == cpu.DTCMBase ||
        (destination & cpu.DTCMMask) == cpu.DTCMBase)
        return 0;
    if (!(cpu.PU_Map[source >> 12] & 1) || !(cpu.PU_Map[destination >> 12] & 2))
        return 0;

    const auto& nds = cpu.NDS;
    if (nds.ARM9Timestamp >= nds.ARM9Target) return 0;
    const u32 sourceOffset = source & nds.MainRAMMask;
    const u32 destOffset = destination & nds.MainRAMMask;
    const u32 codeOffset = pc & nds.MainRAMMask;
    const u32 readCycles = static_cast<u32>(cpu.MemTimings[source >> 12][2]) +
        7u * static_cast<u32>(cpu.MemTimings[source >> 12][3]);
    const u32 writeCycles = static_cast<u32>(cpu.MemTimings[destination >> 12][2]) +
        7u * static_cast<u32>(cpu.MemTimings[destination >> 12][3]);
    const u32 cycles = instructionCycles + AccessCycles(readFetch, readCycles) +
        AccessCycles(writeFetch, writeCycles);
    const u32 remaining = static_cast<u32>(std::min<u64>(nds.ARM9Target - nds.ARM9Timestamp, 0xFFFFFFFFu));
    const u32 count = std::min({maxBlocks, remaining / cycles,
        (0x1000u - (source & 0xFFFu)) >> 5, (0x1000u - (destination & 0xFFFu)) >> 5});
    const u32 bytes = count << 5;
    if (count == 0 || (sourceOffset < destOffset + bytes && destOffset < sourceOffset + bytes) ||
        (destOffset < codeOffset + codeBytes && codeOffset < destOffset + bytes))
        return 0;

    const u8* const read = nds.MainRAM + sourceOffset;
    memcpy(dstRegs2to9, read + bytes - 32u, 32u);
    memcpy(nds.MainRAM + destOffset, read, bytes);
    rc_mark_ram_write(&cpu, destination);
    cpu.DataRegion = destination + bytes - 32u;
    cpu.DataCycles = writeCycles;
    cpu.NDS.ARM9Timestamp += static_cast<u64>(count) * cycles;
    return count;
}

// Copy complete iterations in one host operation when both operands stay
// within ordinary RAM pages. Keep the per-access path for TCM, VRAM, MMIO,
// overlapping copies and transfers whose permissions or timing may vary.
template<class Word>
u32 CopyMainRam(ARMv5& cpu, u32 pc, u32 codeBytes, u32 source, u32 destination,
                u32 maxWords, u32 instructionCycles, u32 readFetch, u32 writeFetch,
                u32& lastWord)
{
    constexpr u32 width = sizeof(Word);
    if (maxWords < 2 || cpu.NDS.ConsoleType != 0 ||
        ((source | destination) & (width - 1)) ||
        (source >> 24) != 2 || (destination >> 24) != 2 ||
        source < cpu.ITCMSize || destination < cpu.ITCMSize ||
        (source & cpu.DTCMMask) == cpu.DTCMBase ||
        (destination & cpu.DTCMMask) == cpu.DTCMBase)
        return 0;
    if (!(cpu.PU_Map[source >> 12] & 1) || !(cpu.PU_Map[destination >> 12] & 2))
        return 0;

    const auto& nds = cpu.NDS;
    if (nds.ARM9Timestamp >= nds.ARM9Target) return 0;
    const u32 sourceOffset = source & nds.MainRAMMask, destOffset = destination & nds.MainRAMMask;
    const u32 codeOffset = pc & nds.MainRAMMask;
    const u32 timing = width == 2 ? 1 : 2;
    const u32 readCycles = cpu.MemTimings[source >> 12][timing];
    const u32 writeCycles = cpu.MemTimings[destination >> 12][timing];
    const u32 cycles = instructionCycles + AccessCycles(readFetch, readCycles) +
        AccessCycles(writeFetch, writeCycles);
    const u32 remaining = static_cast<u32>(std::min<u64>(nds.ARM9Target - nds.ARM9Timestamp, 0xFFFFFFFFu));
    const u32 count = std::min({maxWords, remaining / cycles,
        (0x1000 - (source & 0xFFF)) / width, (0x1000 - (destination & 0xFFF)) / width});
    const u32 bytes = count * width;
    if (count < 2 || (sourceOffset < destOffset + bytes && destOffset < sourceOffset + bytes) ||
        (destOffset < codeOffset + codeBytes && codeOffset < destOffset + bytes))
        return 0;

    const auto* read = nds.MainRAM + sourceOffset;
    Word value;
    memcpy(&value, read + bytes - width, width);
    memcpy(nds.MainRAM + destOffset, read, bytes);
    rc_mark_ram_write(&cpu, destination);
    lastWord = value;
    cpu.DataRegion = destination + bytes - width;
    cpu.DataCycles = writeCycles;
    cpu.NDS.ARM9Timestamp += count * cycles;
    return count;
}

template<bool FixedDestination>
bool Copy32Loop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {
        FixedDestination ? 0xE150000Cu : 0xE151000Cu,
        0xBA000000, 0xEA000000, 0xE8B00004, 0xBA000000, 0xEA000000,
        FixedDestination ? 0xE5812000u : 0xE8A10004u, 0xBAFFFFF7, 0xE12FFF1E
    };
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 compareCycles = CachedFetchCycles(pc + 8);
    const u32 firstBranch = 3 + CachedFetchCycles(pc + 16);
    const u32 secondBranch = 3 + CachedFetchCycles(pc + 28);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    unsigned iterations = 0;
    const unsigned comparisonRegister = FixedDestination ? 0 : 1;
    while (static_cast<s32>(cpu->R[comparisonRegister]) < static_cast<s32>(cpu->R[12]))
    {
        const u32 source = cpu->R[0], destination = cpu->R[1];
        if constexpr (FixedDestination)
        {
            if (destination == 0x04000400u && cpu->NDS.ConsoleType == 0 &&
                (source & 3u) == 0 && (source >> 24) == 2 &&
                source >= cpu->ITCMSize && (source & cpu->DTCMMask) != cpu->DTCMBase &&
                (cpu->PU_Map[source >> 12] & 1) && (cpu->PU_Map[destination >> 12] & 2) &&
                cpu->NDS.ARM9Timestamp < cpu->NDS.ARM9Target)
            {
                auto& gpu3d = cpu->NDS.GPU.GPU3D;
                const bool asyncG3D = gpu3d.IsAsyncGeomActive();
                const u32 fifoLevel = asyncG3D ? 0u : gpu3d.CmdFIFO.Level();
                if (gpu3d.GeometryEnabled && fifoLevel < 244u)
                {
                    const u32 readCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles32(*cpu, source));
                    const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 32), DataCycles32(*cpu, destination));
                    const u32 cycles = compareCycles + firstBranch + readCycles + secondBranch + writeCycles + backBranch;
                    const u32 maxWords = ((cpu->R[12] - source - 1u) >> 2) + 1u;
                    const u32 fifoRoom = asyncG3D ? maxWords : ((252u - fifoLevel) >> 2);
                    const u32 pageWords = (0x1000u - (source & 0xFFFu)) >> 2;
                    const u32 remaining = static_cast<u32>(std::min<u64>(cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp, 0xFFFFFFFFu));
                    const u32 words = std::min({maxWords, fifoRoom, pageWords, remaining / cycles});
                    if (words >= 2u)
                    {
                        const u32* ptr = reinterpret_cast<const u32*>(cpu->NDS.MainRAM + (source & cpu->NDS.MainRAMMask));
                        gpu3d.WriteToGXFIFO_Burst(ptr, words);
                        const u32 last = source + (words - 1u) * 4u;
                        const u32 limit = cpu->R[12];
                        rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
                        cpu->R[0] = source + words * 4u;
                        cpu->R[2] = ptr[words - 1u];
                        cpu->DataRegion = destination;
                        cpu->DataCycles = DataCycles32(*cpu, destination);
                        cpu->NDS.ARM9Timestamp += static_cast<u64>(words) * cycles;
                        cpu->R[15] = pc + 4;
                        cpu->CurInstr = pattern[7];
                        cpu->NextInstr[0] = pattern[0];
                        cpu->NextInstr[1] = pattern[1];
                        cpu->CodeCycles = CachedFetchCycles(pc + 4);
                        iterations += words;
                        const u32 stop = cpu->StopExecution;
                        if ((stop & ~0xFF00u) || (stop && !(cpu->CPSR & 0x80u)) || cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target)
                            break;
                        continue;
                    }
                }
            }
        }
        else
        {
            const u32 maxWords = ((cpu->R[12] - destination - 1) >> 2) + 1;
            const u32 words = CopyMainRam<u32>(*cpu, pc, sizeof(pattern), source, destination,
                maxWords, compareCycles + firstBranch + secondBranch + backBranch,
                CachedFetchCycles(pc + 20), CachedFetchCycles(pc + 32), cpu->R[2]);
            if (words)
            {
                const u32 last = destination + (words - 1) * 4;
                const u32 limit = cpu->R[12];
                rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
                cpu->R[0] += words * 4;
                cpu->R[1] += words * 4;
                cpu->R[15] = pc + 4;
                cpu->CurInstr = pattern[7];
                cpu->NextInstr[0] = pattern[0];
                cpu->NextInstr[1] = pattern[1];
                cpu->CodeCycles = CachedFetchCycles(pc + 4);
                iterations += words;
                continue;
            }
        }
        if ((source | destination) & 3 || source > 0xFFFFFFFBu || destination > 0xFFFFFFFBu) break;
        if (!CopyAddress(*cpu, source, false)) break;
        const bool geometryFifo = FixedDestination && destination == 0x04000400 &&
            (cpu->PU_Map[destination >> 12] & 2);
        if (!geometryFifo && !CopyAddress(*cpu, destination, true)) break;
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(pattern)) break;
        const u32 readCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles32(*cpu, source));
        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 32), DataCycles32(*cpu, destination));
        const u32 cycles = compareCycles + firstBranch + readCycles + secondBranch + writeCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        const u32 left = cpu->R[comparisonRegister], right = cpu->R[12];
        rc_nzcv(cpu, left - right, rc_carry_sub(left, right), rc_overflow_sub(left, right));
        cpu->NDS.ARM9Timestamp += compareCycles + firstBranch;
        cpu->R[15] = pc + 20;
        cpu->DataRead32(source, &cpu->R[2]);
        cpu->R[0] += 4;
        cpu->NDS.ARM9Timestamp += readCycles + secondBranch;
        // A FIFO write may stall or reschedule the CPU. Publish the exact state at
        // this instruction before calling the bus and honor its new time target.
        cpu->R[15] = pc + 32;
        cpu->CurInstr = pattern[6];
        cpu->NextInstr[0] = pattern[7];
        cpu->NextInstr[1] = pattern[8];
        cpu->CodeCycles = CachedFetchCycles(pc + 32);
        cpu->DataWrite32(destination, cpu->R[2]);
        if (!FixedDestination) cpu->R[1] += 4;
        cpu->NDS.ARM9Timestamp += writeCycles;
        ++iterations;
        {
            const u32 stop = cpu->StopExecution;
            if ((stop & ~0xFF00u) || (stop && !(cpu->CPSR & 0x80u)) || cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target) break;
        }

        cpu->NDS.ARM9Timestamp += backBranch;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[7];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
    }
    return iterations != 0;
}
}

bool RecompCopy32Loop(ARMv5* cpu, u32 pc, u32 chunkEnd, bool fixedDestination)
{
    return fixedDestination ? Copy32Loop<true>(cpu, pc, chunkEnd) : Copy32Loop<false>(cpu, pc, chunkEnd);
}

// The geometry submission code waits on a word in normal RAM. DMA and
// interrupt handlers may change it at a scheduler boundary. Charge complete
// taken iterations only, leaving the final partial iteration to the core.
bool RecompPollRAM(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {0xE5901004, 0xE3510000, 0x1AFFFFFC};
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 address = cpu->R[0] + 4;
    if ((address & 3) || address >> 24 != 2 || address < cpu->ITCMSize ||
        (address & cpu->DTCMMask) == cpu->DTCMBase || !(cpu->PU_Map[address >> 12] & 1))
        return false;
    const u32 value = *reinterpret_cast<const u32*>(cpu->NDS.MainRAM + (address & cpu->NDS.MainRAMMask));
    if (!value) return false;
    const u32 data = (cpu->PU_Map[address >> 12] & 0x10) ? 3 : cpu->MemTimings[address >> 12][2];
    const u32 iteration = AccessCycles(CachedFetchCycles(pc + 8), data) +
        CachedFetchCycles(pc + 12) + 3 + CachedFetchCycles(pc + 4);
    auto& nds = cpu->NDS;
    if (nds.ARM9Target <= nds.ARM9Timestamp) return false;
    const u32 available = static_cast<u32>(std::min<u64>(nds.ARM9Target - nds.ARM9Timestamp, 0xFFFFFFFFu));
    if (available < iteration) return false;
    nds.ARM9Timestamp += available - available % iteration;
    cpu->R[1] = value;
    rc_nzcv(cpu, value, true, false); // CMP r1, #0
    cpu->DataRegion = address;
    cpu->DataCycles = data;
    cpu->R[15] = pc + 4;
    cpu->CurInstr = pattern[2];
    cpu->NextInstr[0] = pattern[0];
    cpu->NextInstr[1] = pattern[1];
    cpu->CodeCycles = CachedFetchCycles(pc + 4);
    return true;
}

bool RecompSpinWait(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {0xE2500004u, 0x2AFFFFFDu};
    const u32 r0 = cpu->R[0];
    if (r0 < 4u || !MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    auto& nds = cpu->NDS;
    if (nds.ARM9Target <= nds.ARM9Timestamp) return false;
    const u32 iterCycles = CachedFetchCycles(pc + 8) + 3u + CachedFetchCycles(pc + 4);
    const u64 remaining = nds.ARM9Target - nds.ARM9Timestamp;
    const u32 maxFromBudget = static_cast<u32>(std::min<u64>((remaining - 1u) / iterCycles, 0xFFFFFFFFu));
    const u32 k = std::min(r0 >> 2, maxFromBudget);
    if (!k) return false;
    const u32 prevR0 = r0 - (k - 1u) * 4u;
    const u32 newR0 = prevR0 - 4u;
    rc_nzcv(cpu, newR0, true, rc_overflow_sub(prevR0, 4u));
    cpu->R[0] = newR0;
    cpu->R[15] = pc + 4;
    cpu->CurInstr = pattern[1];
    cpu->NextInstr[0] = pattern[0];
    cpu->NextInstr[1] = pattern[1];
    cpu->CodeCycles = CachedFetchCycles(pc + 4);
    nds.ARM9Timestamp += static_cast<u64>(k) * iterCycles;
    return true;
}

bool RecompCopy16Loop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    if (!MatchLoop(*cpu, pc, chunkEnd, Copy16Loop)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 compareCycles = CachedFetchCycles(pc + 8);
    const u32 firstBranch = 3 + CachedFetchCycles(pc + 16);
    const u32 secondBranch = 3 + CachedFetchCycles(pc + 28);
    const u32 thirdBranch = 3 + CachedFetchCycles(pc + 40);
    const u32 addCycles = CachedFetchCycles(pc + 44);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    unsigned iterations = 0;
    while (static_cast<s32>(cpu->R[12]) >= 0 && static_cast<s32>(cpu->R[12]) < static_cast<s32>(cpu->R[2]))
    {
        const u32 offset = cpu->R[12];
        if (offset > 0x7FFFFFFD || cpu->R[0] > ~offset || cpu->R[1] > ~offset) break;
        const u32 source = cpu->R[0] + offset;
        const u32 destination = cpu->R[1] + offset;
        const u32 limit = cpu->R[2];
        const u32 maxWords = (std::min(limit - 1, 0x7FFFFFFDu) - offset) / 2 + 1;
        const u32 words = CopyMainRam<u16>(*cpu, pc, sizeof(Copy16Loop), source, destination, maxWords,
            compareCycles + firstBranch + secondBranch + thirdBranch + addCycles + backBranch,
            CachedFetchCycles(pc + 20), CachedFetchCycles(pc + 32), cpu->R[3]);
        if (words)
        {
            const u32 last = offset + (words - 1) * 2;
            rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
            cpu->R[12] += words * 2;
            cpu->R[15] = pc + 4;
            cpu->CurInstr = Copy16Loop[10];
            cpu->NextInstr[0] = Copy16Loop[0];
            cpu->NextInstr[1] = Copy16Loop[1];
            cpu->CodeCycles = CachedFetchCycles(pc + 4);
            iterations += words;
            continue;
        }
        if ((source | destination) & 1) break;
        if (!CopyAddress(*cpu, source, false) || !CopyAddress(*cpu, destination, true)) break;
        // A write to the instructions being collapsed must execute with opcode guards.
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(Copy16Loop)) break;

        const u32 readCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles16(*cpu, source));
        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 32), DataCycles16(*cpu, destination));
        const u32 cycles = compareCycles + firstBranch + readCycles + secondBranch +
            writeCycles + thirdBranch + addCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        const u32 difference = offset - cpu->R[2];
        rc_nzcv(cpu, difference, rc_carry_sub(offset, cpu->R[2]), rc_overflow_sub(offset, cpu->R[2]));
        cpu->NDS.ARM9Timestamp += compareCycles + firstBranch;
        cpu->R[15] = pc + 20;
        cpu->DataRead16(source, &cpu->R[3]);
        cpu->NDS.ARM9Timestamp += readCycles + secondBranch;
        cpu->R[15] = pc + 32;
        cpu->DataWrite16(destination, static_cast<u16>(cpu->R[3]));
        cpu->NDS.ARM9Timestamp += writeCycles + thirdBranch + addCycles + backBranch;
        cpu->R[12] = offset + 2;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = Copy16Loop[10];
        cpu->NextInstr[0] = Copy16Loop[0];
        cpu->NextInstr[1] = Copy16Loop[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompFill16Loop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {
        0xE1530002u, 0xBA000000u, 0xEA000000u, 0xE18100B3u,
        0xBA000000u, 0xEA000000u, 0xE2833002u, 0xBAFFFFF7u, 0xE12FFF1Eu
    };
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 compareCycles = CachedFetchCycles(pc + 8);
    const u32 firstBranch = 3 + CachedFetchCycles(pc + 16);
    const u32 secondBranch = 3 + CachedFetchCycles(pc + 28);
    const u32 addCycles = CachedFetchCycles(pc + 32);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    const u16 val = static_cast<u16>(cpu->R[0]);
    unsigned iterations = 0;
    while (static_cast<s32>(cpu->R[3]) >= 0 && static_cast<s32>(cpu->R[3]) < static_cast<s32>(cpu->R[2]))
    {
        const u32 offset = cpu->R[3];
        if (offset > 0x7FFFFFFDu || cpu->R[1] > ~offset) break;
        const u32 destination = cpu->R[1] + offset;
        const u32 limit = cpu->R[2];
        const u32 maxWords = (std::min(limit - 1u, 0x7FFFFFFDu) - offset) / 2u + 1u;
        const u32 words = FillMainRam<u16>(*cpu, pc, sizeof(pattern), destination, val, maxWords,
            compareCycles + firstBranch + secondBranch + addCycles + backBranch,
            CachedFetchCycles(pc + 20));
        if (words)
        {
            const u32 last = offset + (words - 1u) * 2u;
            rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
            cpu->R[3] = offset + words * 2u;
            cpu->R[15] = pc + 4;
            cpu->CurInstr = pattern[7];
            cpu->NextInstr[0] = pattern[0];
            cpu->NextInstr[1] = pattern[1];
            cpu->CodeCycles = CachedFetchCycles(pc + 4);
            iterations += words;
            continue;
        }
        if ((destination & 1u) || !CopyAddress(*cpu, destination, true)) break;
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(pattern)) break;

        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles16(*cpu, destination));
        const u32 cycles = compareCycles + firstBranch + writeCycles + secondBranch + addCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        rc_nzcv(cpu, offset - limit, rc_carry_sub(offset, limit), rc_overflow_sub(offset, limit));
        cpu->NDS.ARM9Timestamp += compareCycles + firstBranch;
        cpu->R[15] = pc + 20;
        cpu->DataWrite16(destination, val);
        cpu->NDS.ARM9Timestamp += writeCycles + secondBranch + addCycles + backBranch;
        cpu->R[3] = offset + 2u;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[7];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompFill32Loop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {
        0xE151000Cu, 0xBA000000u, 0xEA000000u, 0xE8A10001u, 0xBAFFFFFAu, 0xE12FFF1Eu
    };
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 compareCycles = CachedFetchCycles(pc + 8);
    const u32 firstBranch = 3 + CachedFetchCycles(pc + 16);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    const u32 val = cpu->R[0];
    unsigned iterations = 0;
    while (static_cast<s32>(cpu->R[1]) < static_cast<s32>(cpu->R[12]))
    {
        const u32 destination = cpu->R[1];
        const u32 limit = cpu->R[12];
        if (static_cast<s32>(destination) >= 0)
        {
            const u32 maxWords = ((limit - destination - 1u) >> 2) + 1u;
            const u32 words = FillMainRam<u32>(*cpu, pc, sizeof(pattern), destination, val, maxWords,
                compareCycles + firstBranch + backBranch, CachedFetchCycles(pc + 20));
            if (words)
            {
                const u32 last = destination + (words - 1u) * 4u;
                rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
                cpu->R[1] = destination + words * 4u;
                cpu->R[15] = pc + 4;
                cpu->CurInstr = pattern[4];
                cpu->NextInstr[0] = pattern[0];
                cpu->NextInstr[1] = pattern[1];
                cpu->CodeCycles = CachedFetchCycles(pc + 4);
                iterations += words;
                continue;
            }
        }
        if ((destination & 3u) || destination > 0xFFFFFFFBu || !CopyAddress(*cpu, destination, true)) break;
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(pattern)) break;

        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles32(*cpu, destination));
        const u32 cycles = compareCycles + firstBranch + writeCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        rc_nzcv(cpu, destination - limit, rc_carry_sub(destination, limit), rc_overflow_sub(destination, limit));
        cpu->NDS.ARM9Timestamp += compareCycles + firstBranch;
        cpu->R[15] = pc + 20;
        cpu->DataWrite32(destination, val);
        cpu->R[1] = destination + 4u;
        cpu->NDS.ARM9Timestamp += writeCycles + backBranch;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[4];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompFillFast32BLoop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {
        0xE151000Cu, 0xBA000000u, 0xEA000000u, 0xE8A101FDu, 0xBAFFFFFAu, 0xE1510009u
    };
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 compareCycles = CachedFetchCycles(pc + 8);
    const u32 firstBranch = 3 + CachedFetchCycles(pc + 16);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    const u32 vals[8] = {
        cpu->R[0], cpu->R[2], cpu->R[3], cpu->R[4],
        cpu->R[5], cpu->R[6], cpu->R[7], cpu->R[8]
    };
    unsigned iterations = 0;
    while (static_cast<s32>(cpu->R[1]) < static_cast<s32>(cpu->R[12]))
    {
        const u32 destination = cpu->R[1];
        const u32 limit = cpu->R[12];
        if (static_cast<s32>(destination) >= 0)
        {
            const u32 maxBlocks = ((limit - destination - 1u) >> 5) + 1u;
            const u32 blocks = FillMainRam32B(*cpu, pc, sizeof(pattern), destination, vals, maxBlocks,
                compareCycles + firstBranch + backBranch, CachedFetchCycles(pc + 20));
            if (blocks)
            {
                const u32 last = destination + (blocks - 1u) * 32u;
                rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
                cpu->R[1] = destination + (blocks << 5);
                cpu->R[15] = pc + 4;
                cpu->CurInstr = pattern[4];
                cpu->NextInstr[0] = pattern[0];
                cpu->NextInstr[1] = pattern[1];
                cpu->CodeCycles = CachedFetchCycles(pc + 4);
                iterations += blocks;
                continue;
            }
        }
        if ((destination & 3u) || destination > 0xFFFFFFE0u) break;
        if (!CopyAddress(*cpu, destination, true) || !CopyAddress(*cpu, destination + 28u, true)) break;
        if ((destination >> 24) == 2)
        {
            const u32 d0 = destination & cpu->NDS.MainRAMMask;
            const u32 d1 = (destination + 28u) & cpu->NDS.MainRAMMask;
            if ((d0 < codeOffset + sizeof(pattern) && codeOffset < d0 + 32u) ||
                (d1 < codeOffset + sizeof(pattern) && codeOffset < d1 + 4u))
                break;
        }
        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles32Burst8(*cpu, destination));
        const u32 cycles = compareCycles + firstBranch + writeCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        rc_nzcv(cpu, destination - limit, rc_carry_sub(destination, limit), rc_overflow_sub(destination, limit));
        cpu->NDS.ARM9Timestamp += compareCycles + firstBranch;
        cpu->R[15] = pc + 20;
        cpu->DataWrite32(destination, vals[0]);
        for (u32 w = 1; w < 8; ++w)
            cpu->DataWrite32S(destination + (w << 2), vals[w]);
        cpu->R[1] = destination + 32u;
        cpu->NDS.ARM9Timestamp += writeCycles + backBranch;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[4];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompCopyFast32BLoop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {
        0xE151000Cu, 0xBA000000u, 0xEA000000u, 0xE8B003FCu,
        0xBA000000u, 0xEA000000u, 0xE8A103FCu, 0xBAFFFFF7u, 0xE151000Au
    };
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 compareCycles = CachedFetchCycles(pc + 8);
    const u32 firstBranch = 3 + CachedFetchCycles(pc + 16);
    const u32 secondBranch = 3 + CachedFetchCycles(pc + 28);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    unsigned iterations = 0;
    while (static_cast<s32>(cpu->R[1]) < static_cast<s32>(cpu->R[12]))
    {
        const u32 source = cpu->R[0], destination = cpu->R[1], limit = cpu->R[12];
        if (static_cast<s32>(destination) >= 0)
        {
            const u32 maxBlocks = ((limit - destination - 1u) >> 5) + 1u;
            const u32 blocks = CopyMainRam32B(*cpu, pc, sizeof(pattern), source, destination, maxBlocks,
                compareCycles + firstBranch + secondBranch + backBranch,
                CachedFetchCycles(pc + 20), CachedFetchCycles(pc + 32), &cpu->R[2]);
            if (blocks)
            {
                const u32 last = destination + (blocks - 1u) * 32u;
                rc_nzcv(cpu, last - limit, rc_carry_sub(last, limit), rc_overflow_sub(last, limit));
                cpu->R[0] = source + (blocks << 5);
                cpu->R[1] = destination + (blocks << 5);
                cpu->R[15] = pc + 4;
                cpu->CurInstr = pattern[7];
                cpu->NextInstr[0] = pattern[0];
                cpu->NextInstr[1] = pattern[1];
                cpu->CodeCycles = CachedFetchCycles(pc + 4);
                iterations += blocks;
                continue;
            }
        }
        if (((source | destination) & 3u) || source > 0xFFFFFFE0u || destination > 0xFFFFFFE0u) break;
        if (!CopyAddress(*cpu, source, false) || !CopyAddress(*cpu, source + 28u, false)) break;
        if (!CopyAddress(*cpu, destination, true) || !CopyAddress(*cpu, destination + 28u, true)) break;
        if ((destination >> 24) == 2)
        {
            const u32 d0 = destination & cpu->NDS.MainRAMMask;
            const u32 d1 = (destination + 28u) & cpu->NDS.MainRAMMask;
            if ((d0 < codeOffset + sizeof(pattern) && codeOffset < d0 + 32u) ||
                (d1 < codeOffset + sizeof(pattern) && codeOffset < d1 + 4u))
                break;
        }
        const u32 readCycles = AccessCycles(CachedFetchCycles(pc + 20), DataCycles32Burst8(*cpu, source));
        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 32), DataCycles32Burst8(*cpu, destination));
        const u32 cycles = compareCycles + firstBranch + readCycles + secondBranch + writeCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        rc_nzcv(cpu, destination - limit, rc_carry_sub(destination, limit), rc_overflow_sub(destination, limit));
        cpu->NDS.ARM9Timestamp += compareCycles + firstBranch;
        cpu->R[15] = pc + 20;
        cpu->DataRead32(source, &cpu->R[2]);
        for (u32 w = 1; w < 8; ++w)
            cpu->DataRead32S(source + (w << 2), &cpu->R[2 + w]);
        cpu->R[0] = source + 32u;
        cpu->NDS.ARM9Timestamp += readCycles + secondBranch;
        cpu->R[15] = pc + 32;
        cpu->DataWrite32(destination, cpu->R[2]);
        for (u32 w = 1; w < 8; ++w)
            cpu->DataWrite32S(destination + (w << 2), cpu->R[2 + w]);
        cpu->R[1] = destination + 32u;
        cpu->NDS.ARM9Timestamp += writeCycles + backBranch;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[7];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompFill8WordLoop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {0xE4801004u, 0xE150000Cu, 0x3AFFFFFCu};
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 cmpCycles = CachedFetchCycles(pc + 12);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    const u32 val = cpu->R[1];
    unsigned iterations = 0;
    while (cpu->R[0] < cpu->R[12] && (cpu->R[12] - cpu->R[0]) > 4u)
    {
        const u32 destination = cpu->R[0];
        const u32 limit = cpu->R[12];
        const u32 maxTaken = (limit - destination - 1u) >> 2;
        const u32 words = FillMainRam<u32>(*cpu, pc, sizeof(pattern), destination, val, maxTaken,
            cmpCycles + backBranch, CachedFetchCycles(pc + 8));
        if (words)
        {
            const u32 newR0 = destination + (words << 2);
            rc_nzcv(cpu, newR0 - limit, rc_carry_sub(newR0, limit), rc_overflow_sub(newR0, limit));
            cpu->R[0] = newR0;
            cpu->R[15] = pc + 4;
            cpu->CurInstr = pattern[2];
            cpu->NextInstr[0] = pattern[0];
            cpu->NextInstr[1] = pattern[1];
            cpu->CodeCycles = CachedFetchCycles(pc + 4);
            iterations += words;
            continue;
        }
        if ((destination & 3u) || !CopyAddress(*cpu, destination, true)) break;
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(pattern)) break;

        const u32 writeCycles = AccessCycles(CachedFetchCycles(pc + 8), DataCycles32(*cpu, destination));
        const u32 cycles = writeCycles + cmpCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        cpu->R[15] = pc + 8;
        cpu->DataWrite32(destination, val);
        const u32 newR0 = destination + 4u;
        cpu->R[0] = newR0;
        rc_nzcv(cpu, newR0 - limit, rc_carry_sub(newR0, limit), rc_overflow_sub(newR0, limit));
        cpu->NDS.ARM9Timestamp += cycles;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[2];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompCopy8WordLoop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {0xE4903004u, 0xE4813004u, 0xE151000Cu, 0x3AFFFFFBu};
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 readFetch = CachedFetchCycles(pc + 8);
    const u32 writeFetch = CachedFetchCycles(pc + 12);
    const u32 cmpCycles = CachedFetchCycles(pc + 16);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    unsigned iterations = 0;
    while (cpu->R[1] < cpu->R[12] && (cpu->R[12] - cpu->R[1]) > 4u)
    {
        const u32 source = cpu->R[0], destination = cpu->R[1], limit = cpu->R[12];
        const u32 maxTaken = (limit - destination - 1u) >> 2;
        u32 lastWord = 0;
        const u32 words = CopyMainRam<u32>(*cpu, pc, sizeof(pattern), source, destination, maxTaken,
            cmpCycles + backBranch, readFetch, writeFetch, lastWord);
        if (words)
        {
            const u32 newR1 = destination + (words << 2);
            rc_nzcv(cpu, newR1 - limit, rc_carry_sub(newR1, limit), rc_overflow_sub(newR1, limit));
            cpu->R[0] = source + (words << 2);
            cpu->R[1] = newR1;
            cpu->R[3] = lastWord;
            cpu->R[15] = pc + 4;
            cpu->CurInstr = pattern[3];
            cpu->NextInstr[0] = pattern[0];
            cpu->NextInstr[1] = pattern[1];
            cpu->CodeCycles = CachedFetchCycles(pc + 4);
            iterations += words;
            continue;
        }
        if (((source | destination) & 3u) || source > 0xFFFFFFFBu || destination > 0xFFFFFFFBu) break;
        if (!CopyAddress(*cpu, source, false) || !CopyAddress(*cpu, destination, true)) break;
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(pattern)) break;

        const u32 readCycles = AccessCycles(readFetch, DataCycles32(*cpu, source));
        const u32 writeCycles = AccessCycles(writeFetch, DataCycles32(*cpu, destination));
        const u32 cycles = readCycles + writeCycles + cmpCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        cpu->R[15] = pc + 8;
        cpu->DataRead32(source, &cpu->R[3]);
        cpu->R[0] = source + 4u;
        cpu->NDS.ARM9Timestamp += readCycles;
        cpu->R[15] = pc + 12;
        cpu->DataWrite32(destination, cpu->R[3]);
        const u32 newR1 = destination + 4u;
        cpu->R[1] = newR1;
        rc_nzcv(cpu, newR1 - limit, rc_carry_sub(newR1, limit), rc_overflow_sub(newR1, limit));
        cpu->NDS.ARM9Timestamp += writeCycles + cmpCycles + backBranch;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[3];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompCopy8HalfLoop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {0xE0D030B2u, 0xE0C130B2u, 0xE151000Cu, 0x3AFFFFFBu};
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;

    const u32 readFetch = CachedFetchCycles(pc + 8);
    const u32 writeFetch = CachedFetchCycles(pc + 12);
    const u32 cmpCycles = CachedFetchCycles(pc + 16);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    unsigned iterations = 0;
    while (cpu->R[1] < cpu->R[12] && (cpu->R[12] - cpu->R[1]) > 2u)
    {
        const u32 source = cpu->R[0], destination = cpu->R[1], limit = cpu->R[12];
        const u32 maxTaken = (limit - destination - 1u) >> 1;
        u32 lastHalf = 0;
        const u32 words = CopyMainRam<u16>(*cpu, pc, sizeof(pattern), source, destination, maxTaken,
            cmpCycles + backBranch, readFetch, writeFetch, lastHalf);
        if (words)
        {
            const u32 newR1 = destination + (words << 1);
            rc_nzcv(cpu, newR1 - limit, rc_carry_sub(newR1, limit), rc_overflow_sub(newR1, limit));
            cpu->R[0] = source + (words << 1);
            cpu->R[1] = newR1;
            cpu->R[3] = lastHalf;
            cpu->R[15] = pc + 4;
            cpu->CurInstr = pattern[3];
            cpu->NextInstr[0] = pattern[0];
            cpu->NextInstr[1] = pattern[1];
            cpu->CodeCycles = CachedFetchCycles(pc + 4);
            iterations += words;
            continue;
        }
        if (((source | destination) & 1u) || source > 0xFFFFFFFDu || destination > 0xFFFFFFFDu) break;
        if (!CopyAddress(*cpu, source, false) || !CopyAddress(*cpu, destination, true)) break;
        const u32 destinationOffset = destination & cpu->NDS.MainRAMMask;
        if ((destination >> 24) == 2 && destinationOffset >= codeOffset &&
            destinationOffset < codeOffset + sizeof(pattern)) break;

        const u32 readCycles = AccessCycles(readFetch, DataCycles16(*cpu, source));
        const u32 writeCycles = AccessCycles(writeFetch, DataCycles16(*cpu, destination));
        const u32 cycles = readCycles + writeCycles + cmpCycles + backBranch;
        if (cpu->NDS.ARM9Timestamp >= cpu->NDS.ARM9Target ||
            cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp < cycles) break;

        cpu->R[15] = pc + 8;
        cpu->DataRead16(source, &cpu->R[3]);
        cpu->R[0] = source + 2u;
        cpu->NDS.ARM9Timestamp += readCycles;
        cpu->R[15] = pc + 12;
        cpu->DataWrite16(destination, static_cast<u16>(cpu->R[3]));
        const u32 newR1 = destination + 2u;
        cpu->R[1] = newR1;
        rc_nzcv(cpu, newR1 - limit, rc_carry_sub(newR1, limit), rc_overflow_sub(newR1, limit));
        cpu->NDS.ARM9Timestamp += writeCycles + cmpCycles + backBranch;
        cpu->R[15] = pc + 4;
        cpu->CurInstr = pattern[3];
        cpu->NextInstr[0] = pattern[0];
        cpu->NextInstr[1] = pattern[1];
        cpu->CodeCycles = CachedFetchCycles(pc + 4);
        ++iterations;
    }
    return iterations != 0;
}

bool RecompCopy8UnalignedLoop(ARMv5* cpu, u32 pc, u32 chunkEnd)
{
    constexpr u32 pattern[] = {
        0xE0D0C0B2u, 0xE183C40Cu, 0xE0C1C0B2u, 0xE1A0382Cu, 0xE2522002u, 0x2AFFFFF9u
    };
    if (!MatchLoop(*cpu, pc, chunkEnd, pattern)) return false;
    if ((cpu->R[3] & ~0xFFu) != 0) return false;

    const u32 readFetch = CachedFetchCycles(pc + 8);
    const u32 orrCycles = CachedFetchCycles(pc + 12);
    const u32 writeFetch = CachedFetchCycles(pc + 16);
    const u32 movCycles = CachedFetchCycles(pc + 20);
    const u32 subsCycles = CachedFetchCycles(pc + 24);
    const u32 backBranch = 3 + CachedFetchCycles(pc + 4);
    const u32 fixedCycles = orrCycles + movCycles + subsCycles + backBranch;
    const u32 codeOffset = pc & cpu->NDS.MainRAMMask;
    unsigned iterations = 0;

    while (cpu->R[2] >= 2u && cpu->R[2] < 0x80000000u)
    {
        const u32 source = cpu->R[0], destination = cpu->R[1], remR2 = cpu->R[2];
        const u32 maxTaken = remR2 >> 1;
        // Fast MainRAM bulk shift-copy path: writes dst[0] = R3, dst[1..bytes-1] = src[0..bytes-2], R3 = src[bytes-1].
        if (maxTaken >= 2u && cpu->NDS.ConsoleType == 0 &&
            ((source | destination) & 1u) == 0 &&
            (source >> 24) == 2 && (destination >> 24) == 2 &&
            source >= cpu->ITCMSize && destination >= cpu->ITCMSize &&
            (source & cpu->DTCMMask) != cpu->DTCMBase &&
            (destination & cpu->DTCMMask) != cpu->DTCMBase &&
            (cpu->PU_Map[source >> 12] & 1) && (cpu->PU_Map[destination >> 12] & 2) &&
            cpu->NDS.ARM9Timestamp < cpu->NDS.ARM9Target)
        {
            const u32 srcOff = source & cpu->NDS.MainRAMMask;
            const u32 dstOff = destination & cpu->NDS.MainRAMMask;
            const u32 readC = cpu->MemTimings[source >> 12][1];
            const u32 writeC = cpu->MemTimings[destination >> 12][1];
            const u32 cyc = fixedCycles + AccessCycles(readFetch, readC) + AccessCycles(writeFetch, writeC);
            const u32 remCyc = static_cast<u32>(std::min<u64>(cpu->NDS.ARM9Target - cpu->NDS.ARM9Timestamp, 0xFFFFFFFFu));
            const u32 count = std::min({maxTaken, remCyc / cyc,
                (0x1000u - (source & 0xFFFu)) >> 1, (0x1000u - (destination & 0xFFFu)) >> 1});
            const u32 bytes = count << 1;
            if (count >= 2u &&
                !(srcOff < dstOff + bytes && dstOff < srcOff + bytes) &&
                !(dstOff < codeOffset + sizeof(pattern) && codeOffset < dstOff + bytes))
            {
                const u8* const src = cpu->NDS.MainRAM + srcOff;
                u8* const dst = cpu->NDS.MainRAM + dstOff;
                const u8 initCarry = static_cast<u8>(cpu->R[3]);
                const u8 prevCarry = src[bytes - 3u];
                const u32 lastH = static_cast<u32>(src[bytes - 2u]) | (static_cast<u32>(src[bytes - 1u]) << 8);
                dst[0] = initCarry;
                memcpy(dst + 1, src, bytes - 1u);
                rc_mark_ram_write(cpu, destination);
                cpu->DataRegion = destination + bytes - 2u;
                cpu->DataCycles = writeC;
                cpu->NDS.ARM9Timestamp += static_cast<u64>(count) * cyc;
                cpu->R[0] = source + bytes;
                cpu->R[1] = destination + bytes;
                const u32 oldLastR2 = remR2 - ((count - 1u) << 1);
                const u32 newR2 = oldLastR2 - 2u;
                cpu->R[2] = newR2;
                cpu->R[12] = static_cast<u32>(prevCarry) | (lastH << 8);
                cpu->R[3] = src[bytes - 1u];
                rc_nzcv(cpu, newR2, rc_carry_sub(oldLastR2, 2u), rc_overflow_sub(oldLastR2, 2u));
                cpu->R[15] = pc + 4;
                cpu->CurInstr = pattern[5];
                cpu->NextInstr[0] = pattern[0];
                cpu->NextInstr[1] = pattern[1];
                cpu->CodeCycles = CachedFetchCycles(pc + 4);
                iterations += count;
                continue;
            }
        }
        break;
    }
    return iterations != 0;
}
}
