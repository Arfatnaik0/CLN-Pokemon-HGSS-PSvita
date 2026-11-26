// Included by every generated source file. Each recompiled instruction reproduces
// the interpreter's per-instruction sequence exactly (prefetch, execute, cycle
// accounting), so a recompiled run is bit-identical to an interpreted one.
#pragma once
#include "NDS.h"
#include "ARM.h"
#include "ARMInterpreter.h"
#include "ARMInterpreter_ALU.h"
#include "ARMInterpreter_Branch.h"
#include "ARMInterpreter_LoadStore.h"
#include "recomp_rt.h"
#include "recomp_hle.h"

namespace melonDS::ARMInterpreter
{
void A_UNK(ARM* cpu);
void T_UNK(ARM* cpu);
}

using namespace melonDS::ARMInterpreter;

#define RC_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define RC_LIKELY(x)   __builtin_expect(!!(x), 1)

// ARMv5::CodeRead32(addr, branch), inlined: the prefetch of every recompiled instruction
// goes through it. Has to stay identical to the function in CP15.cpp.
static inline __attribute__((always_inline)) melonDS::u32 rc_code_read32(melonDS::ARMv5* cpu, melonDS::u32 addr, bool branch = false)
{
    if (addr < cpu->ITCMSize)
    {
        cpu->CodeCycles = 1;
        return *(melonDS::u32*)&cpu->ITCM[addr & (melonDS::ITCMPhysicalSize - 1)];
    }
    melonDS::s32 cycles = cpu->RegionCodeCycles;
    if (cycles == 0xFF) cycles = (branch || !(addr & 0x1F)) ? 3 /* kCodeCacheTiming in CP15.cpp */ : 1;
    cpu->CodeCycles = cycles;
    if (__builtin_expect(cpu->CodeMem.Mem != nullptr, 1)) return *(melonDS::u32*)&cpu->CodeMem.Mem[addr & cpu->CodeMem.Mask];
    return cpu->CodeRead32(addr, branch);
}

// ARMv5::JumpTo(addr) without restorecpsr, and ARMv5::DataRead32 and the others, with
// the TCMs and main RAM handled directly instead of through the core's bus functions
// (runtime/recomp_mem.cpp). Separate functions, not inlined: copied into every
// instruction they made the code bigger and slower overall.
void rc_jump(melonDS::ARMv5* cpu, melonDS::u32 addr);
void rc_dr32(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val);
void rc_dr16(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val);
void rc_dr8(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val);
void rc_dw32(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val);
void rc_dw16(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val);
void rc_dw8(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val);
void rc_dr32s(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val);
void rc_dw32s(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val);

// Fused ARMv7 leaf memory + cycle helpers (no stack pointer spills, exact AddCycles_CDI/CD algebra).
extern "C" {
melonDS::u32 rc_dr32_ror_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr32_ror_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr32_ror_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr);

melonDS::u32 rc_dr32_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr32_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr32_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr);

melonDS::u32 rc_dr16_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr16_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr16_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr);

melonDS::u32 rc_dr8_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr8_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr);
melonDS::u32 rc_dr8_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr);

void rc_dw32_cd1(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val);
void rc_dw32_cd3(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val);
void rc_dw32_cd(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val);

void rc_dw16_cd1(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val);
void rc_dw16_cd3(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val);
void rc_dw16_cd(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val);

void rc_dw8_cd1(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val);
void rc_dw8_cd3(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val);
void rc_dw8_cd(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val);

void rc_stm_cd1(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);
void rc_stm_cd3(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);
void rc_stm_cd(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);

void rc_ldm_cdi1(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);
void rc_ldm_cdi3(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);
void rc_ldm_cdi(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);
melonDS::u32 rc_ldm_only(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist);

// Layer 3 tail-call chunk chaining & fast inline system ops
void rc_chain_direct(melonDS::ARMv5* cpu, melonDS::u32 target_thumb, melonDS::u32 cid_and_cyc);
void rc_chain_indirect(melonDS::ARMv5* cpu, melonDS::u32 target_thumb);
void rc_chain_indirect_cdi(melonDS::ARMv5* cpu, melonDS::u32 target_thumb);
void rc_chain_indirect_extra(melonDS::ARMv5* cpu, melonDS::u32 target_thumb, melonDS::u32 extra_cyc);
void rc_msr_op(melonDS::ARMv5* cpu, melonDS::u32 opc, melonDS::u32 val, melonDS::u32 code_cyc);
void rc_mrs_op(melonDS::ARMv5* cpu, melonDS::u32 opc, melonDS::u32 code_cyc);
void rc_mrc_p15(melonDS::ARMv5* cpu, melonDS::u32 reg_id, melonDS::u32 rd, melonDS::u32 code_cyc);
void rc_mcr_p15(melonDS::ARMv5* cpu, melonDS::u32 reg_id, melonDS::u32 val, melonDS::u32 code_cyc);
void rc_stm_user(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist, melonDS::u32 code_cyc);
void rc_ldm_user(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist, melonDS::u32 code_cyc);
void rc_alu_pc_s(melonDS::ARMv5* cpu, melonDS::u32 target, melonDS::u32 code_cyc);
}

void rc_jump_fast(melonDS::ARMv5* cpu, melonDS::u32 addr);
void rc_jump_fast_extra(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 extra_cyc);
void rc_jump_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr);

void rc_sync_enter_slow(melonDS::ARMv5* cpu, melonDS::u32 addr, bool thumb);
void rc_exit_slow_call(melonDS::ARMv5* cpu);
void rc_sync_skipcard(melonDS::ARMv5* cpu, melonDS::u32 addr);
void rc_sync_loop(melonDS::ARMv5* cpu, melonDS::u32 addr);
void rc_exit_at(melonDS::ARMv5* cpu, melonDS::u32 next_addr, bool thumb);
void rc_exit_slice(melonDS::ARMv5* cpu, melonDS::u32 next_addr, bool thumb);

// Chunks are entered with R15 pointing one instruction past the one to run and the
// pipeline loaded, which is the state the interpreter has at every instruction boundary.
// R15 is known at each statement: the dispatcher enters with R15 one instruction past
// it, and each way in from another statement has checked R15 or cannot have changed it.
// (Keeping the pipeline in the chunk's locals instead, written to the CPU only when
// leaving, was tried: the code was no smaller and ran about 14% slower.)
#ifdef __vita__
// PS Vita: keep fetch+guard and time-slice/branch checks out-of-line so 1.68M recompiled
// instructions keep the ELF R E code segment safely under ~125 MB for SceModuleMgr, while
// splitting MainRAM fetches, stripping unused lockstep checks, and inlining tiny ALU ops.
bool rc_vita_a_step(melonDS::ARMv5* cpu, melonDS::u32 r15, melonDS::u32 opc);
bool rc_vita_a_step_ram(melonDS::ARMv5* cpu, melonDS::u32 r15, melonDS::u32 opc);
bool rc_vita_t_read_step(melonDS::ARMv5* cpu, melonDS::u32 r15, melonDS::u16 opc);
bool rc_vita_t_read_step_ram(melonDS::ARMv5* cpu, melonDS::u32 r15, melonDS::u16 opc);
bool rc_vita_t_shift_step(melonDS::ARMv5* cpu, melonDS::u32 r15, melonDS::u16 opc);
bool rc_vita_post(melonDS::ARMv5* cpu, melonDS::u32 expected_r15);
bool rc_vita_post_pure(melonDS::ARMv5* cpu);
int  rc_vita_post_br(melonDS::ARMv5* cpu, melonDS::u32 expected_r15, melonDS::u32 target_r15);

#define RC_A_FETCH_AT(r15) \
    if (__builtin_expect(!((r15) >= 0x02000000u ? rc_vita_a_step_ram : rc_vita_a_step)(cpu, (r15),
#define RC_T_FETCH_READ_AT(r15) \
    if (__builtin_expect(!((r15) >= 0x02000000u ? rc_vita_t_read_step_ram : rc_vita_t_read_step)(cpu, (r15),
#define RC_T_FETCH_SHIFT_AT(r15) \
    if (__builtin_expect(!rc_vita_t_shift_step(cpu, (r15),
#define RC_A_GUARD(opc)          (opc)), 0)) goto rc_bail;
#define RC_T_GUARD(opc)          (opc)), 0)) goto rc_bail;

#define RC_POST(expected_r15) \
    if (RC_UNLIKELY(rc_vita_post(cpu, (expected_r15)))) return;

#define RC_POST_PURE \
    if (RC_UNLIKELY(rc_vita_post_pure(cpu))) return;

#define RC_POST_BR(expected_r15, target_r15, label) \
    switch (rc_vita_post_br(cpu, (expected_r15), (target_r15))) \
    { \
    case 1: goto label; \
    case 2: return; \
    }

#else
#define RC_A_FETCH_AT(r15) \
    cpu->R[15] = (r15); \
    cpu->CurInstr = cpu->NextInstr[0]; \
    cpu->NextInstr[0] = cpu->NextInstr[1]; \
    cpu->NextInstr[1] = rc_code_read32(cpu, (r15));

#define RC_T_FETCH_READ_AT(r15) \
    cpu->R[15] = (r15); \
    cpu->CurInstr = cpu->NextInstr[0]; \
    cpu->NextInstr[0] = cpu->NextInstr[1]; \
    cpu->NextInstr[1] = rc_code_read32(cpu, (r15));

#define RC_T_FETCH_SHIFT_AT(r15) \
    cpu->R[15] = (r15); \
    cpu->CurInstr = cpu->NextInstr[0]; \
    cpu->NextInstr[0] = cpu->NextInstr[1]; \
    cpu->NextInstr[1] >>= 16; \
    cpu->CodeCycles = 0;

// The opcode actually fetched must be the one this statement was generated from.
// It will not be when another overlay occupies the address, or before code is loaded.
// Every chunk ends in one call to rc_bail_arm or rc_bail_thumb (label rc_bail) that all
// its statements share, instead of a copy of the call in each.
#define RC_A_GUARD(opc) \
    if (RC_UNLIKELY(cpu->CurInstr != (opc))) goto rc_bail;

#define RC_T_GUARD(opc) \
    if (RC_UNLIKELY((melonDS::u16)cpu->CurInstr != (opc))) goto rc_bail;

// (rc_single_here: rc_single as it was when the chunk was entered, kept in a local by
// every chunk; it only changes between chunks, and a local need not be read again.)
// After an instruction: leave the chunk if control flow left the straight line, if the
// CPU must stop (halt or IRQ), or if the time slice is used up. The dispatcher then
// performs the interpreter's post-instruction steps, so returning early is always safe.
#define RC_POST(expected_r15) \
    if (RC_UNLIKELY((cpu->R[15] != (expected_r15)) | cpu->StopExecution | (melonDS::u32)rc_single_here)) return; \
    { \
        melonDS::u64 ts = nds.ARM9Timestamp + cpu->Cycles; \
        if (RC_UNLIKELY(ts >= nds.ARM9Target)) return; \
        nds.ARM9Timestamp = ts; \
        cpu->Cycles = 0; \
    }

// After an instruction that cannot change R15 or stop the CPU (translated arithmetic,
// which calls nothing): only the time slice is checked.
#define RC_POST_PURE \
    if (RC_UNLIKELY((melonDS::u32)rc_single_here)) return; \
    { \
        melonDS::u64 ts = nds.ARM9Timestamp + cpu->Cycles; \
        if (RC_UNLIKELY(ts >= nds.ARM9Target)) return; \
        nds.ARM9Timestamp = ts; \
        cpu->Cycles = 0; \
    }

// The same for a branch whose target is inside this chunk: when it is taken, execution
// continues at the target's statement instead of going back through the dispatcher.
#define RC_POST_BR(expected_r15, target_r15, label) \
    if (RC_UNLIKELY(cpu->StopExecution | (melonDS::u32)rc_single_here)) return; \
    if (cpu->R[15] == (target_r15)) \
    { \
        melonDS::u64 ts = nds.ARM9Timestamp + cpu->Cycles; \
        if (RC_UNLIKELY(ts >= nds.ARM9Target)) return; \
        nds.ARM9Timestamp = ts; \
        cpu->Cycles = 0; \
        goto label; \
    } \
    RC_POST(expected_r15)
#endif

// For the instructions translated to inline C++ (tools/recomp_inline.py): the flag
// updates of ARM::SetC, SetNZ and SetNZCV and the carry and overflow tests of
// ARMInterpreter_ALU.cpp, with the same results.
static inline __attribute__((always_inline)) void rc_setc(melonDS::ARMv5* cpu, bool c)
{
    cpu->CPSR = (cpu->CPSR & ~0x20000000u) | (c ? 0x20000000u : 0);
}
static inline __attribute__((always_inline)) void rc_nz(melonDS::ARMv5* cpu, uint32_t r)
{
#ifdef __vita__
    if (__builtin_constant_p(r))
    {
        cpu->CPSR = (cpu->CPSR & ~0xC0000000u) | (r & 0x80000000u) | (r ? 0u : 0x40000000u);
        return;
    }
    uint32_t cpsr = cpu->CPSR;
    uint32_t tmp;
    __asm__(
        "cmp %[r], #0\n\t"
        "mrs %[tmp], apsr\n\t"
        "lsr %[tmp], %[tmp], #30\n\t"
        "bfi %[cpsr], %[tmp], #30, #2"
        : [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [r] "r"(r)
        : "cc"
    );
    cpu->CPSR = cpsr;
#else
    cpu->CPSR = (cpu->CPSR & ~0xC0000000u) | (r & 0x80000000u) | (r ? 0 : 0x40000000u);
#endif
}
static inline __attribute__((always_inline)) void rc_nzcv(melonDS::ARMv5* cpu, uint32_t r, bool c, bool v)
{
    cpu->CPSR = (cpu->CPSR & ~0xF0000000u) | (r & 0x80000000u) | (r ? 0 : 0x40000000u) |
        (c ? 0x20000000u : 0) | (v ? 0x10000000u : 0);
}
static inline __attribute__((always_inline)) uint32_t rc_ror(uint32_t x, uint32_t n)   // ROR in ARM.h
{
    return (x >> (n & 0x1F)) | (x << ((32 - n) & 0x1F));
}
static inline __attribute__((always_inline)) bool rc_carry_add(uint32_t a, uint32_t b) { return (0xFFFFFFFFu - a) < b; }
static inline __attribute__((always_inline)) bool rc_carry_sub(uint32_t a, uint32_t b) { return a >= b; }
static inline __attribute__((always_inline)) bool rc_overflow_add(uint32_t a, uint32_t b)
{
    uint32_t r = a + b;
    return !((a ^ b) & 0x80000000u) && ((a ^ r) & 0x80000000u);
}
static inline __attribute__((always_inline)) bool rc_overflow_sub(uint32_t a, uint32_t b)
{
    uint32_t r = a - b;
    return ((a ^ b) & 0x80000000u) && ((a ^ r) & 0x80000000u);
}
static inline __attribute__((always_inline)) bool rc_overflow_adc(uint32_t a, uint32_t b, uint32_t c)
{
    int64_t full = (int64_t)(int32_t)a + (int32_t)b + c;
    return (int32_t)(a + b + c) != full;
}
static inline __attribute__((always_inline)) bool rc_overflow_sbc(uint32_t a, uint32_t b, uint32_t c)
{
    int64_t full = (int64_t)(int32_t)a - (int32_t)b - c;
    return (int32_t)(a - b - c) != full;
}
static inline __attribute__((always_inline)) uint32_t rc_add_nzcv(melonDS::ARMv5* cpu, uint32_t a, uint32_t b)
{
#ifdef __vita__
    uint32_t r, tmp;
    uint32_t cpsr = cpu->CPSR;
    __asm__(
        "adds %[r], %[a], %[b]\n\t"
        "mrs  %[tmp], apsr\n\t"
        "lsr  %[tmp], %[tmp], #28\n\t"
        "bfi  %[cpsr], %[tmp], #28, #4"
        : [r] "=r"(r), [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [a] "r"(a), [b] "r"(b)
        : "cc"
    );
    cpu->CPSR = cpsr;
    return r;
#else
    uint32_t r = a + b;
    rc_nzcv(cpu, r, rc_carry_add(a, b), rc_overflow_add(a, b));
    return r;
#endif
}
static inline __attribute__((always_inline)) uint32_t rc_sub_nzcv(melonDS::ARMv5* cpu, uint32_t a, uint32_t b)
{
#ifdef __vita__
    uint32_t r, tmp;
    uint32_t cpsr = cpu->CPSR;
    __asm__(
        "subs %[r], %[a], %[b]\n\t"
        "mrs  %[tmp], apsr\n\t"
        "lsr  %[tmp], %[tmp], #28\n\t"
        "bfi  %[cpsr], %[tmp], #28, #4"
        : [r] "=r"(r), [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [a] "r"(a), [b] "r"(b)
        : "cc"
    );
    cpu->CPSR = cpsr;
    return r;
#else
    uint32_t r = a - b;
    rc_nzcv(cpu, r, rc_carry_sub(a, b), rc_overflow_sub(a, b));
    return r;
#endif
}
static inline __attribute__((always_inline)) void rc_cmp_nzcv(melonDS::ARMv5* cpu, uint32_t a, uint32_t b)
{
#ifdef __vita__
    uint32_t cpsr = cpu->CPSR;
    uint32_t tmp;
    __asm__(
        "cmp %[a], %[b]\n\t"
        "mrs %[tmp], apsr\n\t"
        "lsr %[tmp], %[tmp], #28\n\t"
        "bfi %[cpsr], %[tmp], #28, #4"
        : [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [a] "r"(a), [b] "r"(b)
        : "cc"
    );
    cpu->CPSR = cpsr;
#else
    uint32_t r = a - b;
    rc_nzcv(cpu, r, rc_carry_sub(a, b), rc_overflow_sub(a, b));
#endif
}
static inline __attribute__((always_inline)) void rc_cmn_nzcv(melonDS::ARMv5* cpu, uint32_t a, uint32_t b)
{
#ifdef __vita__
    uint32_t cpsr = cpu->CPSR;
    uint32_t tmp;
    __asm__(
        "cmn %[a], %[b]\n\t"
        "mrs %[tmp], apsr\n\t"
        "lsr %[tmp], %[tmp], #28\n\t"
        "bfi %[cpsr], %[tmp], #28, #4"
        : [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [a] "r"(a), [b] "r"(b)
        : "cc"
    );
    cpu->CPSR = cpsr;
#else
    uint32_t r = a + b;
    rc_nzcv(cpu, r, rc_carry_add(a, b), rc_overflow_add(a, b));
#endif
}
static inline __attribute__((always_inline)) void rc_tst_nz(melonDS::ARMv5* cpu, uint32_t a, uint32_t b)
{
#ifdef __vita__
    uint32_t cpsr = cpu->CPSR;
    uint32_t tmp;
    __asm__(
        "tst %[a], %[b]\n\t"
        "mrs %[tmp], apsr\n\t"
        "lsr %[tmp], %[tmp], #30\n\t"
        "bfi %[cpsr], %[tmp], #30, #2"
        : [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [a] "r"(a), [b] "r"(b)
        : "cc"
    );
    cpu->CPSR = cpsr;
#else
    rc_nz(cpu, a & b);
#endif
}
static inline __attribute__((always_inline)) void rc_teq_nz(melonDS::ARMv5* cpu, uint32_t a, uint32_t b)
{
#ifdef __vita__
    uint32_t cpsr = cpu->CPSR;
    uint32_t tmp;
    __asm__(
        "teq %[a], %[b]\n\t"
        "mrs %[tmp], apsr\n\t"
        "lsr %[tmp], %[tmp], #30\n\t"
        "bfi %[cpsr], %[tmp], #30, #2"
        : [cpsr] "+r"(cpsr), [tmp] "=&r"(tmp)
        : [a] "r"(a), [b] "r"(b)
        : "cc"
    );
    cpu->CPSR = cpsr;
#else
    rc_nz(cpu, a ^ b);
#endif
}
static inline __attribute__((always_inline)) uint32_t rc_clz(uint32_t v)
{
#ifdef __vita__
    uint32_t r;
    __asm__("clz %0, %1" : "=r"(r) : "r"(v));
    return r;
#else
    return v ? (uint32_t)__builtin_clz(v) : 32u;
#endif
}

#define RC_N (cpu->CPSR & 0x80000000u)
#define RC_Z (cpu->CPSR & 0x40000000u)
#define RC_C (cpu->CPSR & 0x20000000u)
#define RC_V (cpu->CPSR & 0x10000000u)

#define RC_CC_EQ (RC_Z)
#define RC_CC_NE (!RC_Z)
#define RC_CC_CS (RC_C)
#define RC_CC_CC (!RC_C)
#define RC_CC_MI (RC_N)
#define RC_CC_PL (!RC_N)
#define RC_CC_VS (RC_V)
#define RC_CC_VC (!RC_V)
#define RC_CC_HI (RC_C && !RC_Z)
#define RC_CC_LS (!RC_C || RC_Z)
#define RC_CC_GE (!RC_N == !RC_V)
#define RC_CC_LT (!RC_N != !RC_V)
#define RC_CC_GT (!RC_Z && (!RC_N == !RC_V))
#define RC_CC_LE (RC_Z || (!RC_N != !RC_V))
