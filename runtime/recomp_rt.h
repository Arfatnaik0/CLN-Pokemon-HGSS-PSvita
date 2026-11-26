// Runtime side of the static recompiler: chunk tables and dispatch.
#pragma once
#include "types.h"

namespace melonDS { class ARMv5; }

struct RcRange
{
    melonDS::u32 start, end;
};

struct RcChunk
{
    melonDS::u32 start, end;
    melonDS::u8 thumb;
    melonDS::u16 section;
    void (*fn)(melonDS::ARMv5*, melonDS::u32);
};

struct RcSection
{
    const char* name;
    melonDS::u32 base;
    melonDS::u32 size;
    const unsigned char* image;
    const RcRange* ranges;
    melonDS::u32 numRanges;
    melonDS::u32 firstChunk;
    melonDS::u32 numChunks;
    // runtime state
    bool stamped = false;
    melonDS::u32 missesSinceCheck = 0;
    melonDS::u32 timesStamped = 0;
    melonDS::u32 timesEvicted = 0;
};

extern const RcChunk rc_chunks[];
extern const melonDS::u32 rc_num_chunks;
extern RcSection rc_sections[];
extern const melonDS::u32 rc_num_sections;

// When set, chunks return to the dispatcher after every instruction (used for tracing).
extern bool rc_single;

struct RcStats
{
    melonDS::u64 dispatches = 0;      // chunk entries
    melonDS::u64 interpreted = 0;     // instructions that fell back to the interpreter loop
    melonDS::u64 guardFails = 0;      // opcode in memory differed from the recompiled one
};
extern RcStats rc_stats;

// Frame counter maintained by the frontend, and the last frame in which each section ran code.
// Lets the frontend tell which overlays (bag, battle, ...) are currently active.
extern melonDS::u32 rc_frame;
extern melonDS::u32 rc_section_last_frame[];

void rc_reset();
void rc_print_stats();

// Fast indirect jump cache entry shared between recomp_rt.cpp, recomp_mem.cpp, and rc_vita_fast.S.
// key layout: bit 31 = valid, bits 30..29 = c (0/1/3), bits 28..26 = jump_cyc (1..6),
//             bits 25..0 = target_addr | thumb (ITCM/MainRAM < 0x04000000).
using RcChunkFn = void (*)(melonDS::ARMv5*, melonDS::u32);
struct RcFastCacheEntry
{
    melonDS::u32 key;
    RcChunkFn fn;
};
static constexpr melonDS::u32 kRcFastCacheBits = 12;
static constexpr melonDS::u32 kRcFastCacheSize = 1u << kRcFastCacheBits;
static constexpr melonDS::u32 kRcFastCacheMask = kRcFastCacheSize - 1u;

static constexpr melonDS::u32 kRcAsmFastCacheBits = 13;
static constexpr melonDS::u32 kRcAsmFastCacheSize = 1u << kRcAsmFastCacheBits;
static constexpr melonDS::u32 kRcAsmFastCacheMask = kRcAsmFastCacheSize - 1u;

// Verified BIOS9 IRQ wrapper chunk (0xFFFF06DC..0xFFFF06FC) for direct IRQ tail-chaining.
extern RcChunkFn rc_bios_irq_fn;

// Track A ARMv7 native assembly runtime status & diagnostics
extern "C" melonDS::u32 rc_asm_flat_ok;
extern "C" melonDS::u64 rc_asm_slow_op_count;
extern "C" melonDS::u64 rc_asm_ind_miss_count;
extern "C" melonDS::u64 rc_diag_slow_r;
extern "C" melonDS::u64 rc_diag_slow_w;
extern "C" melonDS::u64 rc_diag_slow_gxfifo;
extern "C" melonDS::u64 rc_diag_slow_ldm;
extern "C" melonDS::u64 rc_diag_slow_stm;
extern "C" melonDS::u64 rc_diag_sync_loop;
extern "C" melonDS::u32 rc_diag_sync_loop_last_pc;

// Guard failure paths: run the real instruction through the interpreter and drop the stale section.
void rc_bail_arm(melonDS::ARMv5* cpu, melonDS::u32 section);
void rc_bail_thumb(melonDS::ARMv5* cpu, melonDS::u32 section);
