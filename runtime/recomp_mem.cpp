// The memory accesses and jumps of the recompiled code (declared in recomp_gen.h).
// Each is the ARMv5 function of the core (CP15.cpp, ARM.cpp) with the cases that
// almost all accesses are, the TCMs and main RAM, done here; everything else, and a
// protection fault, goes to the function itself, so the result is always the same.
#include "recomp_gen.h"
#include "recomp_loops.h"

using namespace melonDS;

static melonDS::u32 s_arm9EntryAddr = 0xFFFFFFFFu;

void rc_mem_reset()
{
    s_arm9EntryAddr = 0xFFFFFFFFu;
}

// ARMv5::JumpTo(addr), without restorecpsr. Identical to the function in ARM.cpp.
void rc_jump(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    const melonDS::u32 oldregion = cpu->R[15] >> 24;
    const melonDS::u32 newregion = addr >> 24;
    const melonDS::u8 pu = cpu->PU_Map[addr >> 12];
    const bool cached = (pu & 0x40u) != 0;
    cpu->RegionCodeCycles = cached ? 0xFF : cpu->MemTimings[addr >> 12][0];
    if (addr & 0x1)
    {
        addr &= ~0x1u;
        cpu->R[15] = addr + 2;
        if (RC_UNLIKELY(newregion != oldregion)) cpu->SetupCodeMem(addr);
        if (__builtin_expect(cached && addr >= cpu->ITCMSize && cpu->CodeMem.Mem != nullptr, 1))
        {
            const melonDS::u8* const mem = cpu->CodeMem.Mem;
            const melonDS::u32 mask = cpu->CodeMem.Mask;
            if (addr & 0x2)
            {
                cpu->NextInstr[0] = *(const melonDS::u32*)&mem[(addr - 2) & mask] >> 16;
                const melonDS::u32 a2 = addr + 2;
                cpu->NextInstr[1] = *(const melonDS::u32*)&mem[a2 & mask];
                cpu->CodeCycles = (a2 & 0x1F) ? 1 : 3;
                cpu->Cycles += 3 + cpu->CodeCycles;
            }
            else
            {
                cpu->NextInstr[0] = *(const melonDS::u32*)&mem[addr & mask];
                cpu->NextInstr[1] = cpu->NextInstr[0] >> 16;
                cpu->CodeCycles = 3;
                cpu->Cycles += cpu->CodeCycles;
            }
        }
        else if (addr & 0x2)
        {
            cpu->NextInstr[0] = rc_code_read32(cpu, addr - 2, true) >> 16;
            cpu->Cycles += cpu->CodeCycles;
            cpu->NextInstr[1] = rc_code_read32(cpu, addr + 2, false);
            cpu->Cycles += cpu->CodeCycles;
        }
        else
        {
            cpu->NextInstr[0] = rc_code_read32(cpu, addr, true);
            cpu->NextInstr[1] = cpu->NextInstr[0] >> 16;
            cpu->Cycles += cpu->CodeCycles;
        }
        cpu->CPSR |= 0x20;
    }
    else
    {
        addr &= ~0x3u;
        cpu->R[15] = addr + 4;
        if (RC_UNLIKELY(newregion != oldregion)) cpu->SetupCodeMem(addr);
        if (__builtin_expect(cached && addr >= cpu->ITCMSize && cpu->CodeMem.Mem != nullptr, 1))
        {
            const melonDS::u8* const mem = cpu->CodeMem.Mem;
            const melonDS::u32 mask = cpu->CodeMem.Mask;
            cpu->NextInstr[0] = *(const melonDS::u32*)&mem[addr & mask];
            const melonDS::u32 a4 = addr + 4;
            cpu->NextInstr[1] = *(const melonDS::u32*)&mem[a4 & mask];
            cpu->CodeCycles = (a4 & 0x1F) ? 1 : 3;
            cpu->Cycles += 3 + cpu->CodeCycles;
        }
        else
        {
            cpu->NextInstr[0] = rc_code_read32(cpu, addr, true);
            cpu->Cycles += cpu->CodeCycles;
            cpu->NextInstr[1] = rc_code_read32(cpu, addr + 4, false);
            cpu->Cycles += cpu->CodeCycles;
        }
        cpu->CPSR &= ~0x20u;
    }
    if (RC_UNLIKELY(!(pu & 0x04)))
    {
        cpu->PrefetchAbort();
        return;
    }
    // MonitorARM9Jump only acts once per reset/boot when addr == header.ARM9EntryAddress.
    if (RC_UNLIKELY(addr == s_arm9EntryAddr || s_arm9EntryAddr == 0xFFFFFFFFu))
    {
        if (s_arm9EntryAddr == 0xFFFFFFFFu)
        {
            if (const auto* cart = cpu->NDS.GetNDSCart())
                s_arm9EntryAddr = cart->GetHeader().ARM9EntryAddress;
        }
        cpu->NDS.MonitorARM9Jump(addr);
    }
}

namespace
{
inline void rc_commit_left(melonDS::ARMv5* cpu)
{
    const melonDS::s32 spent = cpu->RcBudget - cpu->RcLeft;
    if (spent > 0) cpu->NDS.ARM9Timestamp += (melonDS::u32)spent;
    cpu->RcBudget = 0;
    cpu->RcLeft = 0;
}

inline void rc_resync_left(melonDS::ARMv5* cpu)
{
    const melonDS::u32 stop = cpu->StopExecution;
    const melonDS::s64 rem = (melonDS::s64)cpu->NDS.ARM9Target - (melonDS::s64)cpu->NDS.ARM9Timestamp;
    if (cpu->RcExit || (stop & ~0xFF00u) || (stop && !(cpu->CPSR & 0x80u)) || rem <= 0)
    {
        cpu->RcExit = 0;
        cpu->RcBudget = 0;
        cpu->RcLeft = 0;
        return;
    }
    const melonDS::s32 nb = (rem > 0x3FFFFFFF) ? 0x3FFFFFFF : (melonDS::s32)rem;
    cpu->RcBudget = nb;
    cpu->RcLeft = nb;
}

inline melonDS::u32 rc_read_code32_exit(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    if (addr < cpu->ITCMSize)
        return *(const melonDS::u32*)&cpu->ITCM[addr & (melonDS::ITCMPhysicalSize - 1)];
    if (__builtin_expect(cpu->CodeMem.Mem != nullptr, 1))
        return *(const melonDS::u32*)&cpu->CodeMem.Mem[addr & cpu->CodeMem.Mask];
    const melonDS::s32 saved = cpu->CodeCycles;
    const melonDS::u32 v = cpu->CodeRead32(addr, false);
    cpu->CodeCycles = saved;
    return v;
}
inline void rc_sync_curr_pipeline(melonDS::ARMv5* cpu, melonDS::u32 addr, bool thumb)
{
    const melonDS::u32 newr = addr >> 24;
    if (RC_UNLIKELY((cpu->R[15] >> 24) != newr)) cpu->SetupCodeMem(addr);
    const melonDS::u8 pu = cpu->PU_Map[addr >> 12];
    cpu->RegionCodeCycles = (pu & 0x40u) ? 0xFF : cpu->MemTimings[addr >> 12][0];
    if (thumb)
    {
        addr &= ~1u;
        cpu->R[15] = addr + 4u;
        if (addr & 2u)
        {
            cpu->CurInstr = rc_read_code32_exit(cpu, addr - 2u) >> 16;
            const melonDS::u32 w = rc_read_code32_exit(cpu, addr + 2u);
            cpu->NextInstr[0] = w;
            cpu->NextInstr[1] = w >> 16;
            cpu->CodeCycles = 0;
        }
        else
        {
            const melonDS::u32 w = rc_read_code32_exit(cpu, addr);
            cpu->CurInstr = w;
            cpu->NextInstr[0] = w >> 16;
            cpu->NextInstr[1] = rc_code_read32(cpu, addr + 4u, false);
        }
    }
    else
    {
        addr &= ~3u;
        cpu->R[15] = addr + 8u;
        cpu->CurInstr = rc_read_code32_exit(cpu, addr);
        cpu->NextInstr[0] = rc_read_code32_exit(cpu, addr + 4u);
        cpu->NextInstr[1] = rc_code_read32(cpu, addr + 8u, false);
    }
}
}

void rc_jump_fast(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    const melonDS::s32 saved = cpu->Cycles;
    cpu->Cycles = 0;
    rc_jump(cpu, addr);
    cpu->RcLeft -= cpu->Cycles;
    cpu->Cycles = saved;
}

void rc_jump_fast_extra(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 extra_cyc)
{
    cpu->RcLeft -= (melonDS::s32)extra_cyc;
    rc_jump_fast(cpu, addr);
}

void rc_jump_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    const melonDS::s32 saved = cpu->Cycles;
    cpu->Cycles = 0;
    rc_jump(cpu, addr);
    cpu->ARMv5::AddCycles_CDI();
    cpu->RcLeft -= cpu->Cycles;
    cpu->Cycles = saved;
}

void rc_sync_enter_slow(melonDS::ARMv5* cpu, melonDS::u32 addr, bool thumb)
{
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    rc_sync_curr_pipeline(cpu, addr, thumb);
}

void rc_exit_slow_call(melonDS::ARMv5* cpu)
{
    if (cpu->Cycles)
    {
        cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
        cpu->Cycles = 0;
    }
}

void rc_sync_skipcard(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_sync_curr_pipeline(cpu, addr, false);
}

void rc_sync_loop(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    rc_exit_at(cpu, addr, false);
}

void rc_exit_at(melonDS::ARMv5* cpu, melonDS::u32 next_addr, bool thumb)
{
    const melonDS::u32 newr = next_addr >> 24;
    if (RC_UNLIKELY((cpu->R[15] >> 24) != newr)) cpu->SetupCodeMem(next_addr);
    const melonDS::u8 pu = cpu->PU_Map[next_addr >> 12];
    cpu->RegionCodeCycles = (pu & 0x40u) ? 0xFF : cpu->MemTimings[next_addr >> 12][0];
    if (thumb)
    {
        next_addr &= ~1u;
        cpu->R[15] = next_addr + 2u;
        if (next_addr & 2u)
        {
            cpu->NextInstr[0] = rc_read_code32_exit(cpu, next_addr - 2u) >> 16;
            cpu->NextInstr[1] = rc_read_code32_exit(cpu, next_addr + 2u);
        }
        else
        {
            const melonDS::u32 w = rc_read_code32_exit(cpu, next_addr);
            cpu->NextInstr[0] = w;
            cpu->NextInstr[1] = w >> 16;
        }
    }
    else
    {
        next_addr &= ~3u;
        cpu->R[15] = next_addr + 4u;
        cpu->NextInstr[0] = rc_read_code32_exit(cpu, next_addr);
        cpu->NextInstr[1] = rc_read_code32_exit(cpu, next_addr + 4u);
    }
}

void rc_exit_slice(melonDS::ARMv5* cpu, melonDS::u32 next_addr, bool thumb)
{
    rc_exit_at(cpu, next_addr, thumb);
    cpu->RcExit = 2;
}

extern "C" void rc_vita_chain_slice_end(melonDS::ARMv5* cpu, melonDS::u32 target_thumb)
{
    const bool thumb = (target_thumb & 1u) != 0;
    if (thumb) cpu->CPSR |= 0x20u;
    else       cpu->CPSR &= ~0x20u;
    rc_exit_at(cpu, target_thumb & ~1u, thumb);
}

extern "C" void rc_msr_op(melonDS::ARMv5* cpu, melonDS::u32 opc, melonDS::u32 val, melonDS::u32 code_cyc)
{
    const melonDS::s32 cc = (code_cyc == 0xFFu) ? ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles) : (melonDS::s32)code_cyc;
    melonDS::u32* psr;
    if (opc & (1u << 22))
    {
        switch (cpu->CPSR & 0x1Fu)
        {
        case 0x11: psr = &cpu->R_FIQ[7]; break;
        case 0x12: psr = &cpu->R_IRQ[2]; break;
        case 0x13: psr = &cpu->R_SVC[2]; break;
        case 0x14: case 0x15: case 0x16: case 0x17: psr = &cpu->R_ABT[2]; break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: psr = &cpu->R_UND[2]; break;
        default:
            cpu->RcLeft -= cc;
            return;
        }
    }
    else
    {
        psr = &cpu->CPSR;
    }

    const melonDS::u32 oldpsr = *psr;
    melonDS::u32 mask = 0;
    if (opc & (1u << 16)) mask |= 0x000000FFu;
    if (opc & (1u << 17)) mask |= 0x0000FF00u;
    if (opc & (1u << 18)) mask |= 0x00FF0000u;
    if (opc & (1u << 19)) mask |= 0xFF000000u;
    if (!(opc & (1u << 22))) mask &= 0xFFFFFFDFu;
    if ((cpu->CPSR & 0x1Fu) == 0x10u) mask &= 0xFFFFFF00u;

    val |= 0x00000010u;
    *psr = (oldpsr & ~mask) | (val & mask);

    cpu->RcLeft -= cc;
    if (!(opc & (1u << 22)))
    {
        const melonDS::u32 old_epoch = cpu->RcMemEpoch;
        cpu->UpdateMode(oldpsr, cpu->CPSR);
        const melonDS::u32 stop = cpu->StopExecution;
        if (RC_UNLIKELY(cpu->RcMemEpoch != old_epoch || (stop & ~0xFF00u) || (stop && !(cpu->CPSR & 0x80u))))
        {
            rc_commit_left(cpu);
        }
    }
}

extern "C" void rc_mrs_op(melonDS::ARMv5* cpu, melonDS::u32 opc, melonDS::u32 code_cyc)
{
    const melonDS::s32 cc = (code_cyc == 0xFFu) ? ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles) : (melonDS::s32)code_cyc;
    melonDS::u32 psr;
    if (opc & (1u << 22))
    {
        switch (cpu->CPSR & 0x1Fu)
        {
        case 0x11: psr = cpu->R_FIQ[7]; break;
        case 0x12: psr = cpu->R_IRQ[2]; break;
        case 0x13: psr = cpu->R_SVC[2]; break;
        case 0x14: case 0x15: case 0x16: case 0x17: psr = cpu->R_ABT[2]; break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: psr = cpu->R_UND[2]; break;
        default: psr = cpu->CPSR; break;
        }
    }
    else
    {
        psr = cpu->CPSR;
    }
    cpu->R[(opc >> 12) & 0xFu] = psr;
    cpu->RcLeft -= cc;
}

extern "C" void rc_mrc_p15(melonDS::ARMv5* cpu, melonDS::u32 reg_id, melonDS::u32 rd, melonDS::u32 code_cyc)
{
    const melonDS::s32 cc = (code_cyc == 0xFFu) ? ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles) : (melonDS::s32)code_cyc;
    cpu->R[rd] = cpu->CP15Read(reg_id);
    cpu->RcLeft -= cc + 3;
}

extern "C" void rc_mcr_p15(melonDS::ARMv5* cpu, melonDS::u32 reg_id, melonDS::u32 val, melonDS::u32 code_cyc)
{
    const melonDS::s32 cc = (code_cyc == 0xFFu) ? ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles) : (melonDS::s32)code_cyc;
    const melonDS::u32 old_epoch = cpu->RcMemEpoch;
    cpu->CP15Write(reg_id, val);
    cpu->RcLeft -= cc + 2;
    const melonDS::u32 stop = cpu->StopExecution;
    if (RC_UNLIKELY(cpu->RcMemEpoch != old_epoch || (stop & ~0xFF00u) || (stop && !(cpu->CPSR & 0x80u))))
    {
        rc_commit_left(cpu);
    }
}

extern "C" void rc_stm_user(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist, melonDS::u32 code_cyc)
{
    cpu->UpdateMode(cpu->CPSR, (cpu->CPSR & ~0x1Fu) | 0x10u, true);
    if (code_cyc == 1u)      rc_stm_cd1(cpu, start_addr, rlist);
    else if (code_cyc == 3u) rc_stm_cd3(cpu, start_addr, rlist);
    else                     rc_stm_cd(cpu, start_addr, rlist);
    cpu->UpdateMode((cpu->CPSR & ~0x1Fu) | 0x10u, cpu->CPSR, true);
}

extern "C" void rc_ldm_user(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist, melonDS::u32 code_cyc)
{
    cpu->UpdateMode(cpu->CPSR, (cpu->CPSR & ~0x1Fu) | 0x10u, true);
    if (code_cyc == 1u)      rc_ldm_cdi1(cpu, start_addr, rlist);
    else if (code_cyc == 3u) rc_ldm_cdi3(cpu, start_addr, rlist);
    else                     rc_ldm_cdi(cpu, start_addr, rlist);
    cpu->UpdateMode((cpu->CPSR & ~0x1Fu) | 0x10u, cpu->CPSR, true);
}

static inline bool rc_can_chain_bios_irq(melonDS::ARMv5* cpu, melonDS::u32 target_thumb)
{
    if (__builtin_expect((target_thumb == 0xFFFF06DCu || target_thumb == 0xFFFF06F4u) &&
                         rc_bios_irq_fn != nullptr && cpu->RcFastCache != nullptr &&
                         cpu->RcLeft > 0 && cpu->R[15] == target_thumb + 4u &&
                         !(cpu->CPSR & 0x20u), 0))
    {
        const melonDS::u32 stop = cpu->StopExecution;
        if (__builtin_expect(!(stop & ~0xFF00u) && (!stop || (cpu->CPSR & 0x80u)), 1))
            return true;
    }
    return false;
}

extern "C" void rc_alu_pc_s(melonDS::ARMv5* cpu, melonDS::u32 target, melonDS::u32 code_cyc)
{
    const melonDS::s32 cc = (code_cyc == 0xFFu) ? ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles) : (melonDS::s32)code_cyc;
    cpu->RcLeft -= cc;
    cpu->RestoreCPSR();
    if (cpu->CPSR & 0x20u) target |= 1u;
    else                   target &= ~1u;
    const melonDS::u32 stop = cpu->StopExecution;
    if (RC_UNLIKELY((stop & ~0xFF00u) || (stop && !(cpu->CPSR & 0x80u))))
    {
        rc_jump_fast(cpu, target);
        return;
    }
    rc_chain_indirect(cpu, target);
}

// Main RAM is what NDS::ARM9Read32 and ARM9Write32 read and write there.
// Priority must stay ITCM -> DTCM -> MainRAM because DS maps DTCM inside 0x02xxxxxx.
#define RC_DATA_FAST(width, perm, timing, mask, ACCESS, SLOW) \
    const melonDS::u8 pu = cpu->PU_Map[addr >> 12]; \
    if (RC_UNLIKELY(!(pu & (perm)))) { SLOW; return; } \
    cpu->DataRegion = addr; \
    melonDS::u32 a = addr & ~(mask); \
    melonDS::u8* p; \
    if (RC_UNLIKELY(a < cpu->ITCMSize)) { cpu->DataCycles = 1; p = &cpu->ITCM[a & (melonDS::ITCMPhysicalSize - 1)]; } \
    else if ((a & cpu->DTCMMask) == cpu->DTCMBase) { cpu->DataCycles = 1; p = &cpu->DTCM[a & (melonDS::DTCMPhysicalSize - 1)]; } \
    else if (__builtin_expect((a >> 24) == 0x02, 1)) { p = &cpu->NDS.MainRAM[a & cpu->NDS.MainRAMMask]; cpu->DataCycles = (pu & 0x10) ? 3 : cpu->MemTimings[a >> 12][timing]; } \
    else { SLOW; return; } \
    ACCESS;

extern "C" {
melonDS::u64 rc_diag_slow_r = 0;
melonDS::u64 rc_diag_slow_w = 0;
melonDS::u64 rc_diag_slow_gxfifo = 0;
melonDS::u64 rc_diag_slow_ldm = 0;
melonDS::u64 rc_diag_slow_stm = 0;
melonDS::u64 rc_diag_sync_loop = 0;
melonDS::u32 rc_diag_sync_loop_last_pc = 0;
}

// The divider and square-root unit are on the ARM9 MMIO bus. Match the
// access permissions, TCM precedence and timing of DataRead/DataWrite.
inline bool rc_math_io(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 permission)
{
    return (addr - 0x04000280u) < 0x40u && cpu->NDS.ConsoleType == 0 &&
        addr >= cpu->ITCMSize && (addr & cpu->DTCMMask) != cpu->DTCMBase &&
        (cpu->PU_Map[addr >> 12] & permission);
}

inline bool rc_read_math(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 bytes, melonDS::u32& value)
{
    if (!rc_math_io(cpu, addr, 1)) return false;
    cpu->DataRegion = addr;
    value = cpu->NDS.ReadARM9Math(addr & ~(bytes - 1), bytes);
    cpu->DataCycles = cpu->MemTimings[addr >> 12][bytes == 4 ? 2 : 1];
    return true;
}

inline bool rc_write_math(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 bytes, melonDS::u32 value)
{
    if (!rc_math_io(cpu, addr, 2) ||
        !cpu->NDS.WriteARM9Math(addr & ~(bytes - 1), value, bytes)) return false;
    cpu->DataRegion = addr;
    cpu->DataCycles = cpu->MemTimings[addr >> 12][bytes == 4 ? 2 : 1];
    return true;
}

#ifndef __vita__
void rc_dr32(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val)
{ RC_DATA_FAST(32, 0x01, 2, 3, *val = *(melonDS::u32*)p, cpu->ARMv5::DataRead32(addr, val)) }
void rc_dr16(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val)
{ RC_DATA_FAST(16, 0x01, 1, 1, *val = *(melonDS::u16*)p, cpu->ARMv5::DataRead16(addr, val)) }
void rc_dr8(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val)
{ RC_DATA_FAST(8, 0x01, 1, 0, *val = *p, cpu->ARMv5::DataRead8(addr, val)) }
void rc_dw32(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val)
{ RC_DATA_FAST(32, 0x02, 2, 3, *(melonDS::u32*)p = val, cpu->ARMv5::DataWrite32(addr, val)) }
void rc_dw16(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val)
{ RC_DATA_FAST(16, 0x02, 1, 1, *(melonDS::u16*)p = val, cpu->ARMv5::DataWrite16(addr, val)) }
void rc_dw8(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val)
{ RC_DATA_FAST(8, 0x02, 1, 0, *p = val, cpu->ARMv5::DataWrite8(addr, val)) }

// The sequential accesses of LDM and STM after the first: no protection check, cycles added.
#define RC_DATA_FAST_S(ACCESS, SLOW) \
    melonDS::u32 a = addr & ~3u; \
    melonDS::u8* p; \
    if (RC_UNLIKELY(a < cpu->ITCMSize)) { cpu->DataCycles += 1; p = &cpu->ITCM[a & (melonDS::ITCMPhysicalSize - 1)]; } \
    else if ((a & cpu->DTCMMask) == cpu->DTCMBase) { cpu->DataCycles += 1; p = &cpu->DTCM[a & (melonDS::DTCMPhysicalSize - 1)]; } \
    else if (__builtin_expect((a >> 24) == 0x02, 1)) { p = &cpu->NDS.MainRAM[a & cpu->NDS.MainRAMMask]; cpu->DataCycles += ((cpu->PU_Map[a >> 12] & 0x10) ? 1 : cpu->MemTimings[a >> 12][3]); } \
    else { SLOW; return; } \
    ACCESS;

void rc_dr32s(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32* val)
{ RC_DATA_FAST_S(*val = *(melonDS::u32*)p, cpu->ARMv5::DataRead32S(addr, val)) }
void rc_dw32s(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val)
{ RC_DATA_FAST_S(*(melonDS::u32*)p = val, cpu->ARMv5::DataWrite32S(addr, val)) }

namespace
{
inline melonDS::u32 rc_cdi_cost(melonDS::s32 c, melonDS::s32 d)
{
    const melonDS::s32 m = (c > d) ? c : d;
    const melonDS::s32 cd6 = c + d - 6;
    return (melonDS::u32)((cd6 > m) ? cd6 : m);
}

template<int Width, bool DoRor, int StaticC>
inline melonDS::u32 rc_dr_impl(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    if constexpr (Width == 32)
    {
        const melonDS::u32 ioOff = addr - 0x04000208u;
        if (__builtin_expect(ioOff <= 12u && (ioOff & 3u) == 0 && ioOff != 4u, 0))
        {
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x01u) &&
                                 addr >= cpu->ITCMSize && (addr & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][2];
                const melonDS::u32 v = (ioOff == 0u) ? cpu->NDS.IME[0]
                    : (ioOff == 8u ? cpu->NDS.IE[0] : cpu->NDS.IF[0]);
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                return v;
            }
        }
        if (__builtin_expect((addr & ~3u) == 0x04000600u, 0))
        {
            auto& gpu3d = cpu->NDS.GPU.GPU3D;
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x01u) &&
                                 addr >= cpu->ITCMSize && (addr & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                melonDS::u32 v = 0;
                bool fast = false;
                if (gpu3d.IsAsyncGeomActive())
                {
                    if (gpu3d.TryFastReadGXStat(v))
                    {
                        if constexpr (DoRor) v = rc_ror(v, (addr & 3u) << 3);
                        const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][2];
                        const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                            : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                        cpu->RcLeft -= (melonDS::s32)cost;
                        return v;
                    }
                }
                else if (!gpu3d.GeometryEnabled || gpu3d.FlushRequest ||
                         (gpu3d.CmdPIPE.IsEmpty() && !(gpu3d.GXStat & (1u << 27))))
                {
                    rc_commit_left(cpu);
                    gpu3d.Timestamp = __builtin_expect(cpu->NDS.ARM9ClockShift == 1, 1)
                        ? (cpu->NDS.ARM9Timestamp >> 1) : (cpu->NDS.ARM9Timestamp >> cpu->NDS.ARM9ClockShift);
                    const melonDS::u32 fifolevel = gpu3d.CmdFIFO.Level();
                    v = gpu3d.GXStat |
                        ((gpu3d.PosMatrixStackPointer & 0x1Fu) << 8) |
                        ((gpu3d.ProjMatrixStackPointer & 0x1u) << 13) |
                        (fifolevel << 16) |
                        (fifolevel < 128u ? (1u << 25) : 0u) |
                        (fifolevel == 0u  ? (1u << 26) : 0u);
                    fast = true;
                }
                if (fast)
                {
                    if constexpr (DoRor) v = rc_ror(v, (addr & 3u) << 3);
                    const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][2];
                    if constexpr (StaticC >= 0) cpu->CodeCycles = StaticC;
                    cpu->DataRegion = addr;
                    cpu->DataCycles = (melonDS::s32)d;
                    const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                        : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                    cpu->NDS.ARM9Timestamp += cost;
                    rc_resync_left(cpu);
                    return v;
                }
            }
        }
    }
    else if constexpr (Width == 16)
    {
        if (__builtin_expect((addr & ~1u) == 0x04000208u, 0))
        {
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x01u) &&
                                 addr >= cpu->ITCMSize && (addr & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][1];
                const melonDS::u32 v = cpu->NDS.IME[0] & 0xFFFFu;
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                return v;
            }
        }
    }
    if (__builtin_expect((addr - 0x04000280u) < 0x40u && cpu->RcLeft > 0, 0))
    {
        const melonDS::s32 spent = cpu->RcBudget - cpu->RcLeft;
        const melonDS::u64 now9 = cpu->NDS.ARM9Timestamp + (spent > 0 ? (melonDS::u32)spent : 0u);
        melonDS::u32 v = 0, extra = 0;
        if (rc_math_io(cpu, addr, 1) &&
            cpu->NDS.TryReadARM9MathNoSync(addr & ~(Width / 8 - 1), Width / 8, now9, extra, v))
        {
            if constexpr (DoRor) v = rc_ror(v, (addr & 3u) << 3);
            const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][Width == 32 ? 2 : 1];
            const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
            cpu->RcLeft -= (melonDS::s32)(extra + cost);
            return v;
        }
    }
    rc_diag_slow_r++;
    const melonDS::u32 off2 = addr - 0x02000000u;
    if (__builtin_expect(off2 < 0x01000000u && cpu->RcFastRead != nullptr, 1))
    {
        const uintptr_t ent = cpu->RcFastRead[off2 >> 12];
        if (__builtin_expect(ent != 0, 1))
        {
            const melonDS::u32 d = (Width == 32) ? (melonDS::u32)(ent & 0x3Fu) : (melonDS::u32)((ent >> 6) & 0x1Fu);
            const melonDS::u8* const page = reinterpret_cast<const melonDS::u8*>(ent & ~uintptr_t(0xFFFu));
            const melonDS::u32 mask = (Width == 32) ? 3u : (Width == 16 ? 1u : 0u);
            const melonDS::u8* const p = page + ((addr & 0xFFFu) & ~mask);
            melonDS::u32 v = (Width == 32) ? *(const melonDS::u32*)p : (Width == 16 ? *(const melonDS::u16*)p : *p);
            if constexpr (DoRor) v = rc_ror(v, (addr & 3u) << 3);
            const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
            cpu->RcLeft -= (melonDS::s32)cost;
            return v;
        }
    }
    const melonDS::u8 pu = cpu->PU_Map[addr >> 12];
    if (RC_UNLIKELY(!(pu & 0x01u))) goto slow;
    {
        cpu->DataRegion = addr;
        const melonDS::u32 mask = (Width == 32) ? 3u : (Width == 16 ? 1u : 0u);
        const melonDS::u32 timing = (Width == 32) ? 2u : 1u;
        const melonDS::u32 a = addr & ~mask;
        melonDS::u8* p;
        melonDS::u32 d;
        if (RC_UNLIKELY(a < cpu->ITCMSize)) { d = 1; p = &cpu->ITCM[a & (melonDS::ITCMPhysicalSize - 1)]; }
        else if ((a & cpu->DTCMMask) == cpu->DTCMBase) { d = 1; p = &cpu->DTCM[a & (melonDS::DTCMPhysicalSize - 1)]; }
        else if (__builtin_expect((a >> 24) == 0x02, 1)) { p = &cpu->NDS.MainRAM[a & cpu->NDS.MainRAMMask]; d = (pu & 0x10u) ? 3u : (melonDS::u32)cpu->MemTimings[a >> 12][timing]; }
        else goto slow;
        cpu->DataCycles = (melonDS::s32)d;
        melonDS::u32 v = (Width == 32) ? *(melonDS::u32*)p : (Width == 16 ? *(melonDS::u16*)p : *p);
        if constexpr (DoRor) v = rc_ror(v, (addr & 3u) << 3);
        const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
            : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
        cpu->RcLeft -= (melonDS::s32)cost;
        return v;
    }
slow:
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if constexpr (StaticC >= 0) cpu->CodeCycles = StaticC;
    melonDS::u32 v = 0;
    if (!rc_read_math(cpu, addr, Width / 8, v))
    {
        if constexpr (Width == 32) cpu->ARMv5::DataRead32(addr, &v);
        else if constexpr (Width == 16) cpu->ARMv5::DataRead16(addr, &v);
        else cpu->ARMv5::DataRead8(addr, &v);
    }
    if constexpr (DoRor) v = rc_ror(v, (addr & 3u) << 3);
    cpu->ARMv5::AddCycles_CDI();
    cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    cpu->Cycles = 0;
    rc_resync_left(cpu);
    return v;
}

template<int Width, int StaticC>
inline void rc_dw_impl(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val)
{
    if constexpr (Width == 32)
    {
        const melonDS::u32 a = addr & ~3u;
        const melonDS::u32 ioOff = addr - 0x04000208u;
        if (__builtin_expect(ioOff <= 12u && (ioOff & 3u) == 0 && ioOff != 4u &&
                             (ioOff != 12u || !(val & (1u << 21))), 0))
        {
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x02u) &&
                                 a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                auto& nds = cpu->NDS;
                if (ioOff == 0u) nds.IME[0] = val & 1u;
                else if (ioOff == 8u) nds.IE[0] = val;
                else nds.IF[0] &= ~val;
                const melonDS::u8 irq = (nds.IME[0] & 1u) ? ((nds.IE[0] & nds.IF[0]) ? 1u : 0u) : 0u;
                cpu->IRQ = irq;
                const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][2];
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                if (RC_UNLIKELY(irq != 0 && !(cpu->CPSR & 0x80u)))
                    rc_commit_left(cpu);
                return;
            }
        }
        if (__builtin_expect((a - 0x040000B0u) <= 0x28u, 0))
        {
            const melonDS::u32 dOff = a - 0x040000B0u;
            const melonDS::u32 reg = dOff % 12u;
            if ((reg == 0u || reg == 4u) &&
                __builtin_expect((cpu->PU_Map[0x04000u] & 0x02u) &&
                                 a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                const melonDS::u32 ch = dOff / 12u;
                if (reg == 0u) cpu->NDS.SetDMA9SrcAddr(ch, val);
                else           cpu->NDS.SetDMA9DstAddr(ch, val);
                const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][2];
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                return;
            }
        }
        if (__builtin_expect((a - 0x04000400u) < 0x1CCu, 0))
        {
            auto& gpu3d = cpu->NDS.GPU.GPU3D;
            if (__builtin_expect((cpu->PU_Map[0x04000] & 0x02u) &&
                                 a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase &&
                                 gpu3d.GeometryEnabled && (gpu3d.IsAsyncGeomActive() || gpu3d.CmdFIFO.Level() < 252u), 1))
            {
                rc_diag_slow_gxfifo++;
                cpu->DataRegion = addr;
                const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000][2];
                cpu->DataCycles = (melonDS::s32)d;
                if (a < 0x04000440u)
                    gpu3d.WriteToGXFIFO(val);
                else
                    gpu3d.Write32(a, val);
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                return;
            }
        }
    }
    else if constexpr (Width == 16)
    {
        if (__builtin_expect((addr & ~1u) == 0x04000208u, 0))
        {
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x02u) &&
                                 addr >= cpu->ITCMSize && (addr & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                auto& nds = cpu->NDS;
                nds.IME[0] = val & 1u;
                const melonDS::u8 irq = (nds.IME[0] & 1u) ? ((nds.IE[0] & nds.IF[0]) ? 1u : 0u) : 0u;
                cpu->IRQ = irq;
                const melonDS::u32 d = (melonDS::u32)cpu->MemTimings[0x04000u][1];
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                if (RC_UNLIKELY(irq != 0 && !(cpu->CPSR & 0x80u)))
                    rc_commit_left(cpu);
                return;
            }
        }
    }
    if (__builtin_expect((addr - 0x04000280u) < 0x40u && cpu->RcLeft > 0, 0))
    {
        const melonDS::s32 spent = cpu->RcBudget - cpu->RcLeft;
        const melonDS::u64 now9 = cpu->NDS.ARM9Timestamp + (spent > 0 ? (melonDS::u32)spent : 0u);
        if (rc_math_io(cpu, addr, 2) &&
            cpu->NDS.TryWriteARM9MathNoSync(addr & ~(Width / 8 - 1), val, Width / 8, now9))
        {
            const melonDS::s32 d = (melonDS::s32)cpu->MemTimings[0x04000u][Width == 32 ? 2 : 1];
            const melonDS::s32 c = (StaticC >= 0) ? StaticC : ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles);
            cpu->RcLeft -= (c > d) ? c : d;
            return;
        }
    }
    rc_diag_slow_w++;
    const melonDS::u32 off2 = addr - 0x02000000u;
    if (__builtin_expect(off2 < 0x01000000u && cpu->RcFastWrite != nullptr, 1))
    {
        const uintptr_t ent = cpu->RcFastWrite[off2 >> 12];
        if (__builtin_expect(ent != 0, 1))
        {
            const melonDS::u32 d = (Width == 32) ? (melonDS::u32)(ent & 0x3Fu) : (melonDS::u32)((ent >> 6) & 0x1Fu);
            melonDS::u8* const page = reinterpret_cast<melonDS::u8*>(ent & ~uintptr_t(0xFFFu));
            const melonDS::u32 mask = (Width == 32) ? 3u : (Width == 16 ? 1u : 0u);
            melonDS::u8* const p = page + ((addr & 0xFFFu) & ~mask);
            if constexpr (Width == 32) *(melonDS::u32*)p = val;
            else if constexpr (Width == 16) *(melonDS::u16*)p = (melonDS::u16)val;
            else *p = (melonDS::u8)val;
            const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
            cpu->RcLeft -= (melonDS::s32)cost;
            return;
        }
    }
    const melonDS::u8 pu = cpu->PU_Map[addr >> 12];
    if (RC_UNLIKELY(!(pu & 0x02u))) goto slow;
    {
        cpu->DataRegion = addr;
        const melonDS::u32 mask = (Width == 32) ? 3u : (Width == 16 ? 1u : 0u);
        const melonDS::u32 timing = (Width == 32) ? 2u : 1u;
        const melonDS::u32 a = addr & ~mask;
        melonDS::u8* p;
        melonDS::u32 d;
        bool isItcm = false, isRam = false;
        if (RC_UNLIKELY(a < cpu->ITCMSize)) { d = 1; p = &cpu->ITCM[a & (melonDS::ITCMPhysicalSize - 1)]; isItcm = true; }
        else if ((a & cpu->DTCMMask) == cpu->DTCMBase) { d = 1; p = &cpu->DTCM[a & (melonDS::DTCMPhysicalSize - 1)]; }
        else if (__builtin_expect((a >> 24) == 0x02, 1)) { p = &cpu->NDS.MainRAM[a & cpu->NDS.MainRAMMask]; d = (pu & 0x10u) ? 3u : (melonDS::u32)cpu->MemTimings[a >> 12][timing]; isRam = true; }
        else goto slow;
        cpu->DataCycles = (melonDS::s32)d;
        if constexpr (Width == 32) *(melonDS::u32*)p = val;
        else if constexpr (Width == 16) *(melonDS::u16*)p = (melonDS::u16)val;
        else *p = (melonDS::u8)val;
        const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
            : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
        cpu->RcLeft -= (melonDS::s32)cost;
        if (isRam) rc_mark_ram_write(cpu, a);
        else if (isItcm) rc_mark_itcm_write(cpu, a);
        if (RC_UNLIKELY(cpu->RcExit != 0))
        {
            cpu->RcExit = 0;
            rc_commit_left(cpu);
        }
        return;
    }
slow:
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if constexpr (StaticC >= 0) cpu->CodeCycles = StaticC;
    if (!rc_write_math(cpu, addr, Width / 8, val))
    {
        if constexpr (Width == 32) cpu->ARMv5::DataWrite32(addr, val);
        else if constexpr (Width == 16) cpu->ARMv5::DataWrite16(addr, (melonDS::u16)val);
        else cpu->ARMv5::DataWrite8(addr, (melonDS::u8)val);
    }
    cpu->ARMv5::AddCycles_CD();
    cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    cpu->Cycles = 0;
    rc_resync_left(cpu);
}

template<int StaticC, bool ReturnPC>
inline melonDS::u32 rc_ldm_impl(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist)
{
    rc_diag_slow_ldm++;
    const melonDS::u32 n = (melonDS::u32)__builtin_popcount(rlist);
    const melonDS::u32 a = start_addr & ~3u;
    const melonDS::u32 end = a + ((n - 1u) << 2);
    melonDS::u32 pc = 0;
    if (__builtin_expect((a >> 12) == (end >> 12), 1))
    {
        const melonDS::u8 pu = cpu->PU_Map[a >> 12];
        if (__builtin_expect(pu & 0x01u, 1))
        {
            const melonDS::u8* basePtr = nullptr;
            melonDS::u32 d = 0;
            if (RC_UNLIKELY(end < cpu->ITCMSize))
            {
                basePtr = &cpu->ITCM[a & (melonDS::ITCMPhysicalSize - 1)];
                d = n;
            }
            else if ((a & cpu->DTCMMask) == cpu->DTCMBase)
            {
                basePtr = &cpu->DTCM[a & (melonDS::DTCMPhysicalSize - 1)];
                d = n;
            }
            else if (__builtin_expect((a >> 24) == 0x02, 1))
            {
                basePtr = &cpu->NDS.MainRAM[a & cpu->NDS.MainRAMMask];
                if (pu & 0x10u) d = 2u + n;
                else d = (melonDS::u32)cpu->MemTimings[a >> 12][2] + (n - 1u) * (melonDS::u32)cpu->MemTimings[a >> 12][3];
            }
            if (basePtr)
            {
                cpu->DataRegion = start_addr;
                cpu->DataCycles = (melonDS::s32)d;
                const melonDS::u32* words = reinterpret_cast<const melonDS::u32*>(basePtr);
                melonDS::u32 m = rlist & 0x7FFFu;
                while (m)
                {
                    const int idx = __builtin_ctz(m);
                    cpu->R[idx] = *words++;
                    m &= m - 1u;
                }
                if (rlist & 0x8000u) pc = *words;
                if constexpr (!ReturnPC)
                {
                    const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                        : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                    cpu->RcLeft -= (melonDS::s32)cost;
                }
                return pc;
            }
        }
    }
    if constexpr (!ReturnPC) rc_commit_left(cpu);
    else rc_commit_left(cpu);
    cpu->Cycles = 0;
    if constexpr (!ReturnPC && StaticC >= 0) cpu->CodeCycles = StaticC;
    melonDS::u32 cur = start_addr;
    bool first = true;
    for (int i = 0; i < 15; i++)
    {
        if (rlist & (1u << i))
        {
            if (first) { cpu->ARMv5::DataRead32(cur, &cpu->R[i]); first = false; }
            else cpu->ARMv5::DataRead32S(cur, &cpu->R[i]);
            cur += 4u;
        }
    }
    if (rlist & 0x8000u)
    {
        if (first) cpu->ARMv5::DataRead32(cur, &pc);
        else cpu->ARMv5::DataRead32S(cur, &pc);
    }
    if constexpr (!ReturnPC)
    {
        cpu->ARMv5::AddCycles_CDI();
        cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
        cpu->Cycles = 0;
        rc_resync_left(cpu);
    }
    return pc;
}

template<int StaticC>
inline void rc_stm_impl(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist)
{
    rc_diag_slow_stm++;
    const melonDS::u32 n = (melonDS::u32)__builtin_popcount(rlist);
    const melonDS::u32 a = start_addr & ~3u;
    const melonDS::u32 end = a + ((n - 1u) << 2);
    if (__builtin_expect((a >> 12) == (end >> 12), 1))
    {
        const melonDS::u8 pu = cpu->PU_Map[a >> 12];
        if (__builtin_expect(pu & 0x02u, 1))
        {
            melonDS::u8* basePtr = nullptr;
            melonDS::u32 d = 0;
            bool isItcm = false, isRam = false;
            if (RC_UNLIKELY(end < cpu->ITCMSize))
            {
                basePtr = &cpu->ITCM[a & (melonDS::ITCMPhysicalSize - 1)];
                d = n;
                isItcm = true;
            }
            else if ((a & cpu->DTCMMask) == cpu->DTCMBase)
            {
                basePtr = &cpu->DTCM[a & (melonDS::DTCMPhysicalSize - 1)];
                d = n;
            }
            else if (__builtin_expect((a >> 24) == 0x02, 1))
            {
                basePtr = &cpu->NDS.MainRAM[a & cpu->NDS.MainRAMMask];
                if (pu & 0x10u) d = 2u + n;
                else d = (melonDS::u32)cpu->MemTimings[a >> 12][2] + (n - 1u) * (melonDS::u32)cpu->MemTimings[a >> 12][3];
                isRam = true;
            }
            if (basePtr)
            {
                cpu->DataRegion = start_addr;
                cpu->DataCycles = (melonDS::s32)d;
                melonDS::u32* words = reinterpret_cast<melonDS::u32*>(basePtr);
                melonDS::u32 m = rlist & 0xFFFFu;
                while (m)
                {
                    const int idx = __builtin_ctz(m);
                    *words++ = cpu->R[idx];
                    m &= m - 1u;
                }
                const melonDS::u32 cost = (StaticC == 3) ? (d < 3u ? 3u : d)
                    : (StaticC >= 0 ? d : rc_cdi_cost((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles, (melonDS::s32)d));
                cpu->RcLeft -= (melonDS::s32)cost;
                if (isRam) rc_mark_ram_write(cpu, a);
                else if (isItcm) rc_mark_itcm_write(cpu, a);
                if (RC_UNLIKELY(cpu->RcExit != 0))
                {
                    cpu->RcExit = 0;
                    rc_commit_left(cpu);
                }
                return;
            }
        }
    }
    // Fast GXFIFO burst path for STMIA rDst, {regs} targeting 0x04000400..0x0400043C (NNS_G3d / GX_SendFifo):
    if (__builtin_expect((start_addr & ~0x3Fu) == 0x04000400u && (start_addr & 3u) == 0 && start_addr + n * 4u <= 0x04000440u, 0))
    {
        auto& gpu3d = cpu->NDS.GPU.GPU3D;
        if (__builtin_expect(gpu3d.GeometryEnabled && (gpu3d.IsAsyncGeomActive() || gpu3d.CmdFIFO.Level() + n * 4u < 252u), 1))
        {
            melonDS::u32 tmp[16];
            melonDS::u32 m = rlist & 0xFFFFu;
            melonDS::u32 cnt = 0;
            while (m)
            {
                tmp[cnt++] = cpu->R[__builtin_ctz(m)];
                m &= m - 1u;
            }
            gpu3d.WriteToGXFIFO_Burst(tmp, cnt);
            cpu->RcLeft -= (melonDS::s32)(cnt * 2u + 2u);
            return;
        }
    }
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if constexpr (StaticC >= 0) cpu->CodeCycles = StaticC;
    melonDS::u32 cur = start_addr;
    bool first = true;
    for (int i = 0; i < 16; i++)
    {
        if (rlist & (1u << i))
        {
            if (first) { cpu->ARMv5::DataWrite32(cur, cpu->R[i]); first = false; }
            else cpu->ARMv5::DataWrite32S(cur, cpu->R[i]);
            cur += 4u;
        }
    }
    cpu->ARMv5::AddCycles_CD();
    cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    cpu->Cycles = 0;
    rc_resync_left(cpu);
}
}

extern "C" {
melonDS::u32 rc_dr32_ror_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr) { return rc_dr_impl<32, true, 1>(cpu, addr); }
melonDS::u32 rc_dr32_ror_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr) { return rc_dr_impl<32, true, 3>(cpu, addr); }
melonDS::u32 rc_dr32_ror_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr)  { return rc_dr_impl<32, true, -1>(cpu, addr); }

melonDS::u32 rc_dr32_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr)     { return rc_dr_impl<32, false, 1>(cpu, addr); }
melonDS::u32 rc_dr32_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr)     { return rc_dr_impl<32, false, 3>(cpu, addr); }
melonDS::u32 rc_dr32_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr)      { return rc_dr_impl<32, false, -1>(cpu, addr); }

melonDS::u32 rc_dr16_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr)     { return rc_dr_impl<16, false, 1>(cpu, addr); }
melonDS::u32 rc_dr16_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr)     { return rc_dr_impl<16, false, 3>(cpu, addr); }
melonDS::u32 rc_dr16_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr)      { return rc_dr_impl<16, false, -1>(cpu, addr); }

melonDS::u32 rc_dr8_cdi1(melonDS::ARMv5* cpu, melonDS::u32 addr)      { return rc_dr_impl<8, false, 1>(cpu, addr); }
melonDS::u32 rc_dr8_cdi3(melonDS::ARMv5* cpu, melonDS::u32 addr)      { return rc_dr_impl<8, false, 3>(cpu, addr); }
melonDS::u32 rc_dr8_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr)       { return rc_dr_impl<8, false, -1>(cpu, addr); }

void rc_dw32_cd1(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val) { rc_dw_impl<32, 1>(cpu, addr, val); }
void rc_dw32_cd3(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val) { rc_dw_impl<32, 3>(cpu, addr, val); }
void rc_dw32_cd(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val)  { rc_dw_impl<32, -1>(cpu, addr, val); }

void rc_dw16_cd1(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val) { rc_dw_impl<16, 1>(cpu, addr, val); }
void rc_dw16_cd3(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val) { rc_dw_impl<16, 3>(cpu, addr, val); }
void rc_dw16_cd(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u16 val)  { rc_dw_impl<16, -1>(cpu, addr, val); }

void rc_dw8_cd1(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val)   { rc_dw_impl<8, 1>(cpu, addr, val); }
void rc_dw8_cd3(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val)   { rc_dw_impl<8, 3>(cpu, addr, val); }
void rc_dw8_cd(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u8 val)    { rc_dw_impl<8, -1>(cpu, addr, val); }

void rc_stm_cd1(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist) { rc_stm_impl<1>(cpu, start_addr, rlist); }
void rc_stm_cd3(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist) { rc_stm_impl<3>(cpu, start_addr, rlist); }
void rc_stm_cd(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist)  { rc_stm_impl<-1>(cpu, start_addr, rlist); }

void rc_ldm_cdi1(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist) { (void)rc_ldm_impl<1, false>(cpu, start_addr, rlist); }
void rc_ldm_cdi3(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist) { (void)rc_ldm_impl<3, false>(cpu, start_addr, rlist); }
void rc_ldm_cdi(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist)  { (void)rc_ldm_impl<-1, false>(cpu, start_addr, rlist); }
melonDS::u32 rc_ldm_only(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist) { return rc_ldm_impl<1, true>(cpu, start_addr, rlist); }

void rc_chain_direct(melonDS::ARMv5* cpu, melonDS::u32 target_thumb, melonDS::u32 cid_and_cyc)
{
    void** const direct = cpu->RcDirectFn;
    if (__builtin_expect(direct != nullptr, 1))
    {
        const melonDS::u32 cid = cid_and_cyc >> 4;
        using Fn = void (*)(melonDS::ARMv5*, melonDS::u32);
        Fn fn = reinterpret_cast<Fn>(direct[cid]);
        if (__builtin_expect(fn != nullptr, 1))
        {
            const melonDS::s32 cyc = (melonDS::s32)(cid_and_cyc & 0xFu);
            const melonDS::s32 left = cpu->RcLeft - cyc;
            cpu->RcLeft = left;
            if (__builtin_expect(left > 0, 1))
            {
                fn(cpu, target_thumb & ~1u);
                return;
            }
            rc_vita_chain_slice_end(cpu, target_thumb);
            return;
        }
    }
    rc_jump_fast(cpu, target_thumb);
}

void rc_chain_indirect(melonDS::ARMv5* cpu, melonDS::u32 target_thumb)
{
    const auto* const cache = static_cast<const RcFastCacheEntry*>(cpu->RcFastCache);
    if (__builtin_expect(cache != nullptr && target_thumb < 0x04000000u, 1))
    {
        const melonDS::u32 idx = ((target_thumb >> 1) ^ (target_thumb >> 13)) & kRcFastCacheMask;
        const RcFastCacheEntry& ce = cache[idx];
        const melonDS::u32 key = ce.key;
        if (__builtin_expect((key & 0x83FFFFFFu) == (0x80000000u | target_thumb), 1))
        {
            const melonDS::s32 cyc = (melonDS::s32)((key >> 26) & 7u);
            const melonDS::s32 left = cpu->RcLeft - cyc;
            cpu->RcLeft = left;
            if (target_thumb & 1u) cpu->CPSR |= 0x20u;
            else                   cpu->CPSR &= ~0x20u;
            if (__builtin_expect(left > 0, 1))
            {
                ce.fn(cpu, target_thumb & ~1u);
                return;
            }
            rc_exit_at(cpu, target_thumb & ~1u, (target_thumb & 1u) != 0);
            return;
        }
    }
    rc_jump_fast(cpu, target_thumb);
    if (rc_can_chain_bios_irq(cpu, target_thumb))
    {
        rc_bios_irq_fn(cpu, target_thumb);
        return;
    }
}

void rc_chain_indirect_cdi(melonDS::ARMv5* cpu, melonDS::u32 target_thumb)
{
    const auto* const cache = static_cast<const RcFastCacheEntry*>(cpu->RcFastCache);
    if (__builtin_expect(cache != nullptr && target_thumb < 0x04000000u, 1))
    {
        const melonDS::u32 idx = ((target_thumb >> 1) ^ (target_thumb >> 13)) & kRcFastCacheMask;
        const RcFastCacheEntry& ce = cache[idx];
        const melonDS::u32 key = ce.key;
        if (__builtin_expect((key & 0x83FFFFFFu) == (0x80000000u | target_thumb), 1))
        {
            const melonDS::s32 jcyc = (melonDS::s32)((key >> 26) & 7u);
            const melonDS::s32 c = (melonDS::s32)((key >> 29) & 3u);
            const melonDS::s32 d = cpu->DataCycles;
            const melonDS::s32 cdi = (c > d) ? c : d;
            const melonDS::s32 left = cpu->RcLeft - (jcyc + cdi);
            cpu->RcLeft = left;
            if (target_thumb & 1u) cpu->CPSR |= 0x20u;
            else                   cpu->CPSR &= ~0x20u;
            if (__builtin_expect(left > 0, 1))
            {
                ce.fn(cpu, target_thumb & ~1u);
                return;
            }
            rc_exit_at(cpu, target_thumb & ~1u, (target_thumb & 1u) != 0);
            return;
        }
    }
    rc_jump_cdi(cpu, target_thumb);
    if (rc_can_chain_bios_irq(cpu, target_thumb))
    {
        rc_bios_irq_fn(cpu, target_thumb);
        return;
    }
}

void rc_chain_indirect_extra(melonDS::ARMv5* cpu, melonDS::u32 target_thumb, melonDS::u32 extra_cyc)
{
    cpu->RcLeft -= (melonDS::s32)extra_cyc;
    rc_chain_indirect(cpu, target_thumb);
}
}
#endif

#ifdef __vita__
#include <cstddef>
#include <cstdio>
#include <cstdlib>

static_assert(offsetof(melonDS::NDS, ARM9Timestamp) == 0x400240, "NDS::ARM9Timestamp offset must match rc_vita_fast.S");
static_assert(offsetof(melonDS::NDS, ARM9Target) == 0x400248, "NDS::ARM9Target offset must match rc_vita_fast.S");
static_assert(offsetof(melonDS::NDS, MainRAM) == 0x405314, "NDS::MainRAM offset must match rc_vita_fast.S");
static_assert(offsetof(melonDS::NDS, MainRAMMask) == 0x405318, "NDS::MainRAMMask offset must match rc_vita_fast.S");

extern "C" void rc_vita_jump_fast(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_jump_fast(cpu, addr);
    if (rc_can_chain_bios_irq(cpu, addr))
    {
        rc_bios_irq_fn(cpu, addr);
        return;
    }
}

extern "C" void rc_vita_jump_cdi(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_jump_cdi(cpu, addr);
    if (rc_can_chain_bios_irq(cpu, addr))
    {
        rc_bios_irq_fn(cpu, addr);
        return;
    }
}

extern "C" melonDS::u32 rc_vita_slow_coderead32(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    return cpu->CodeRead32(addr, false);
}

extern "C" void rc_vita_dirty_ram(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_handle_ram_code_write(cpu, addr);
    if (RC_UNLIKELY(cpu->RcExit != 0))
    {
        cpu->RcExit = 0;
        rc_commit_left(cpu);
    }
}

extern "C" void rc_vita_dirty_itcm(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_handle_itcm_code_write(cpu, addr);
    if (RC_UNLIKELY(cpu->RcExit != 0))
    {
        cpu->RcExit = 0;
        rc_commit_left(cpu);
    }
}

static inline melonDS::s32 rc_vita_cdi_cost(const melonDS::ARMv5* cpu, melonDS::u32 staticC, melonDS::s32 d)
{
    const melonDS::s32 c = (staticC != 0xFFu) ? (melonDS::s32)staticC : ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles);
    const melonDS::s32 m = (c > d) ? c : d;
    const melonDS::s32 cd6 = c + d - 6;
    return (cd6 > m) ? cd6 : m;
}

// kind: 0=32, 1=32+ror, 2=16, 3=8; staticC: 1, 3, or 0xFF=dyn
extern "C" melonDS::u32 rc_vita_slow_dr(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 kind, melonDS::u32 staticC)
{
    if (kind <= 1u)
    {
        const melonDS::u32 a = addr & ~3u;
        if (__builtin_expect(a == 0x04000600u, 0))
        {
            auto& gpu3d = cpu->NDS.GPU.GPU3D;
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x01u) &&
                                 a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                melonDS::u32 v = 0;
                bool fast = false;
                if (gpu3d.IsAsyncGeomActive())
                {
                    if (gpu3d.TryFastReadGXStat(v))
                    {
                        if (kind == 1u) v = rc_ror(v, (addr & 3u) << 3);
                        const melonDS::s32 d = cpu->MemTimings[0x04000u][2];
                        cpu->RcLeft -= rc_vita_cdi_cost(cpu, staticC, d);
                        return v;
                    }
                }
                else if (!gpu3d.GeometryEnabled || gpu3d.FlushRequest ||
                         (gpu3d.CmdPIPE.IsEmpty() && !(gpu3d.GXStat & (1u << 27))))
                {
                    rc_commit_left(cpu);
                    gpu3d.Timestamp = __builtin_expect(cpu->NDS.ARM9ClockShift == 1, 1)
                        ? (cpu->NDS.ARM9Timestamp >> 1) : (cpu->NDS.ARM9Timestamp >> cpu->NDS.ARM9ClockShift);
                    const melonDS::u32 fifolevel = gpu3d.CmdFIFO.Level();
                    v = gpu3d.GXStat |
                        ((gpu3d.PosMatrixStackPointer & 0x1Fu) << 8) |
                        ((gpu3d.ProjMatrixStackPointer & 0x1u) << 13) |
                        (fifolevel << 16) |
                        (fifolevel < 128u ? (1u << 25) : 0u) |
                        (fifolevel == 0u  ? (1u << 26) : 0u);
                    fast = true;
                }
                if (fast)
                {
                    if (kind == 1u) v = rc_ror(v, (addr & 3u) << 3);
                    const melonDS::s32 d = cpu->MemTimings[0x04000u][2];
                    if (staticC != 0xFFu) cpu->CodeCycles = (melonDS::s32)staticC;
                    cpu->DataRegion = addr;
                    cpu->DataCycles = d;
                    const melonDS::s32 cost = rc_vita_cdi_cost(cpu, staticC, d);
                    cpu->NDS.ARM9Timestamp += (melonDS::u32)cost;
                    rc_resync_left(cpu);
                    return v;
                }
            }
        }
    }
    if (__builtin_expect((addr - 0x04000280u) < 0x40u && cpu->RcLeft > 0, 0))
    {
        const melonDS::u32 bytes = kind <= 1u ? 4u : (kind == 2u ? 2u : 1u);
        const melonDS::s32 spent = cpu->RcBudget - cpu->RcLeft;
        const melonDS::u64 now9 = cpu->NDS.ARM9Timestamp + (spent > 0 ? (melonDS::u32)spent : 0u);
        melonDS::u32 v = 0, extra = 0;
        if (rc_math_io(cpu, addr, 1) &&
            cpu->NDS.TryReadARM9MathNoSync(addr & ~(bytes - 1u), bytes, now9, extra, v))
        {
            if (kind == 1u) v = rc_ror(v, (addr & 3u) << 3);
            const melonDS::s32 d = cpu->MemTimings[0x04000u][bytes == 4u ? 2 : 1];
            cpu->RcLeft -= (melonDS::s32)extra + rc_vita_cdi_cost(cpu, staticC, d);
            return v;
        }
    }
    rc_diag_slow_r++;
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if (staticC != 0xFFu) cpu->CodeCycles = (melonDS::s32)staticC;
    melonDS::u32 v = 0;
    if (!rc_read_math(cpu, addr, kind <= 1u ? 4 : kind == 2u ? 2 : 1, v))
    {
        if (kind <= 1u) cpu->ARMv5::DataRead32(addr, &v);
        else if (kind == 2u) cpu->ARMv5::DataRead16(addr, &v);
        else cpu->ARMv5::DataRead8(addr, &v);
    }
    if (kind == 1u) v = rc_ror(v, (addr & 3u) << 3);
    cpu->ARMv5::AddCycles_CDI();
    cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    cpu->Cycles = 0;
    rc_resync_left(cpu);
    return v;
}

// kind: 0=32, 2=16, 3=8
extern "C" void rc_vita_slow_dw(melonDS::ARMv5* cpu, melonDS::u32 addr, melonDS::u32 val, melonDS::u32 kind_and_c)
{
    const melonDS::u32 kind = kind_and_c & 0xFu;
    const melonDS::u32 staticC = kind_and_c >> 8;
    if (kind == 0u)
    {
        const melonDS::u32 a = addr & ~3u;
        if (__builtin_expect((a - 0x040000B0u) <= 0x28u, 0))
        {
            const melonDS::u32 dOff = a - 0x040000B0u;
            const melonDS::u32 reg = dOff % 12u;
            if ((reg == 0u || reg == 4u) &&
                __builtin_expect((cpu->PU_Map[0x04000u] & 0x02u) &&
                                 a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                const melonDS::u32 ch = dOff / 12u;
                if (reg == 0u) cpu->NDS.SetDMA9SrcAddr(ch, val);
                else           cpu->NDS.SetDMA9DstAddr(ch, val);
                const melonDS::s32 d = cpu->MemTimings[0x04000u][2];
                cpu->RcLeft -= rc_vita_cdi_cost(cpu, staticC, d);
                return;
            }
        }
        if (__builtin_expect((a - 0x04000400u) < 0x1CCu, 0))
        {
            auto& gpu3d = cpu->NDS.GPU.GPU3D;
            if (__builtin_expect((cpu->PU_Map[0x04000] & 0x02u) &&
                                 a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase &&
                                 gpu3d.GeometryEnabled && (gpu3d.IsAsyncGeomActive() || gpu3d.CmdFIFO.Level() < 252u), 1))
            {
                rc_diag_slow_gxfifo++;
                cpu->DataRegion = addr;
                const melonDS::s32 d = cpu->MemTimings[0x04000][2];
                cpu->DataCycles = d;
                if (a < 0x04000440u)
                    gpu3d.WriteToGXFIFO(val);
                else
                    gpu3d.Write32(a, val);
                const melonDS::s32 c = (staticC != 0xFFu) ? (melonDS::s32)staticC : ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles);
                const melonDS::s32 cost = (c > d) ? c : d;
                cpu->RcLeft -= cost;
                return;
            }
        }
    }
    else if (kind == 2u)
    {
        if (__builtin_expect((addr & ~1u) == 0x04000208u, 0))
        {
            if (__builtin_expect((cpu->PU_Map[0x04000u] & 0x02u) &&
                                 addr >= cpu->ITCMSize && (addr & cpu->DTCMMask) != cpu->DTCMBase, 1))
            {
                auto& nds = cpu->NDS;
                nds.IME[0] = val & 1u;
                const melonDS::u8 irq = (nds.IME[0] & 1u) ? ((nds.IE[0] & nds.IF[0]) ? 1u : 0u) : 0u;
                cpu->IRQ = irq;
                const melonDS::s32 d = cpu->MemTimings[0x04000u][1];
                cpu->RcLeft -= rc_vita_cdi_cost(cpu, staticC, d);
                if (RC_UNLIKELY(irq != 0 && !(cpu->CPSR & 0x80u)))
                    rc_commit_left(cpu);
                return;
            }
        }
    }
    if (__builtin_expect((addr - 0x04000280u) < 0x40u && cpu->RcLeft > 0, 0))
    {
        const melonDS::u32 bytes = (kind == 0u) ? 4u : (kind == 2u ? 2u : 1u);
        const melonDS::s32 spent = cpu->RcBudget - cpu->RcLeft;
        const melonDS::u64 now9 = cpu->NDS.ARM9Timestamp + (spent > 0 ? (melonDS::u32)spent : 0u);
        if (rc_math_io(cpu, addr, 2) &&
            cpu->NDS.TryWriteARM9MathNoSync(addr & ~(bytes - 1u), val, bytes, now9))
        {
            const melonDS::s32 d = cpu->MemTimings[0x04000u][bytes == 4u ? 2 : 1];
            const melonDS::s32 c = (staticC != 0xFFu) ? (melonDS::s32)staticC : ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles);
            cpu->RcLeft -= (c > d) ? c : d;
            return;
        }
    }
    rc_diag_slow_w++;
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if (staticC != 0xFFu) cpu->CodeCycles = (melonDS::s32)staticC;
    if (!rc_write_math(cpu, addr, kind == 0u ? 4 : kind == 2u ? 2 : 1, val))
    {
        if (kind == 0u) cpu->ARMv5::DataWrite32(addr, val);
        else if (kind == 2u) cpu->ARMv5::DataWrite16(addr, (melonDS::u16)val);
        else cpu->ARMv5::DataWrite8(addr, (melonDS::u8)val);
    }
    cpu->ARMv5::AddCycles_CD();
    cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    cpu->Cycles = 0;
    rc_resync_left(cpu);
}

// staticC_mode: bits 0..7 = staticC (1,3,0xFF=dyn), bit 8 = returnPC (1=rc_ldm_only)
extern "C" melonDS::u32 rc_vita_slow_ldm(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist, melonDS::u32 staticC_mode)
{
    rc_diag_slow_ldm++;
    const melonDS::u32 staticC = staticC_mode & 0xFFu;
    const bool returnPC = (staticC_mode & 0x100u) != 0;
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if (!returnPC && staticC != 0xFFu) cpu->CodeCycles = (melonDS::s32)staticC;
    melonDS::u32 cur = start_addr;
    melonDS::u32 pc = 0;
    bool first = true;
    for (int i = 0; i < 15; i++)
    {
        if (rlist & (1u << i))
        {
            if (first) { cpu->ARMv5::DataRead32(cur, &cpu->R[i]); first = false; }
            else cpu->ARMv5::DataRead32S(cur, &cpu->R[i]);
            cur += 4u;
        }
    }
    if (rlist & 0x8000u)
    {
        if (first) cpu->ARMv5::DataRead32(cur, &pc);
        else cpu->ARMv5::DataRead32S(cur, &pc);
    }
    if (!returnPC)
    {
        cpu->ARMv5::AddCycles_CDI();
        cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    }
    cpu->Cycles = 0;
    rc_resync_left(cpu);
    return pc;
}

extern "C" void rc_vita_slow_stm(melonDS::ARMv5* cpu, melonDS::u32 start_addr, melonDS::u32 rlist, melonDS::u32 staticC)
{
    const melonDS::u32 a = start_addr & ~3u;
    if (__builtin_expect((a & ~0x3Fu) == 0x04000400u && (rlist & 0xFFFFu) != 0, 0))
    {
        const melonDS::u32 nwords = (melonDS::u32)__builtin_popcount(rlist & 0xFFFFu);
        if (__builtin_expect((a & 0x3Fu) + nwords * 4u <= 0x40u &&
                             (cpu->PU_Map[0x04000] & 0x02u) &&
                             a >= cpu->ITCMSize && (a & cpu->DTCMMask) != cpu->DTCMBase, 1))
        {
            auto& gpu3d = cpu->NDS.GPU.GPU3D;
            if (__builtin_expect(gpu3d.GeometryEnabled && (gpu3d.IsAsyncGeomActive() || gpu3d.CmdFIFO.Level() + nwords * 4u < 252u), 1))
            {
                melonDS::u32 buf[16];
                melonDS::u32 n = 0;
                melonDS::u32 m = rlist & 0xFFFFu;
                while (m)
                {
                    const int reg = __builtin_ctz(m);
                    buf[n++] = cpu->R[reg];
                    m &= m - 1u;
                }
                rc_diag_slow_gxfifo += n;
                gpu3d.WriteToGXFIFO_Burst(buf, n);
                cpu->DataRegion = start_addr;
                const melonDS::s32 dTotal = cpu->MemTimings[0x04000][2] + (melonDS::s32)(n - 1u) * cpu->MemTimings[0x04000][3];
                cpu->DataCycles = dTotal;
                const melonDS::s32 c = (staticC != 0xFFu) ? (melonDS::s32)staticC : ((cpu->R[15] & 2u) ? 0 : cpu->CodeCycles);
                const melonDS::s32 cost = (c > dTotal) ? c : dTotal;
                cpu->RcLeft -= cost;
                return;
            }
        }
    }
    rc_diag_slow_stm++;
    rc_commit_left(cpu);
    cpu->Cycles = 0;
    if (staticC != 0xFFu) cpu->CodeCycles = (melonDS::s32)staticC;
    melonDS::u32 cur = start_addr;
    bool first = true;
    for (int i = 0; i < 16; i++)
    {
        if (rlist & (1u << i))
        {
            if (first) { cpu->ARMv5::DataWrite32(cur, cpu->R[i]); first = false; }
            else cpu->ARMv5::DataWrite32S(cur, cpu->R[i]);
            cur += 4u;
        }
    }
    cpu->ARMv5::AddCycles_CD();
    cpu->NDS.ARM9Timestamp += (melonDS::u32)cpu->Cycles;
    cpu->Cycles = 0;
    rc_resync_left(cpu);
}

void rc_vita_verify_offsets(const melonDS::ARMv5* cpu)
{
    auto chk = [](const char* name, size_t actual, size_t expected) {
        if (actual != expected)
        {
            fprintf(stderr, "[vita] FATAL offset mismatch %s: got 0x%lx expected 0x%lx\n",
                    name, (unsigned long)actual, (unsigned long)expected);
            fflush(stderr);
            abort();
        }
    };
    const char* base = (const char*)cpu;
    const char* nds = (const char*)&cpu->NDS;
    chk("Cycles", (size_t)((const char*)&cpu->Cycles - base), 8);
    chk("StopExecution", (size_t)((const char*)&cpu->StopExecution - base), 12);
    chk("IRQ", (size_t)((const char*)&cpu->IRQ - base), 13);
    chk("CodeCycles", (size_t)((const char*)&cpu->CodeCycles - base), 20);
    chk("DataRegion", (size_t)((const char*)&cpu->DataRegion - base), 24);
    chk("DataCycles", (size_t)((const char*)&cpu->DataCycles - base), 28);
    chk("R[0]", (size_t)((const char*)&cpu->R[0] - base), 32);
    chk("R[15]", (size_t)((const char*)&cpu->R[15] - base), 92);
    chk("CPSR", (size_t)((const char*)&cpu->CPSR - base), 96);
    chk("R_FIQ[7]", (size_t)((const char*)&cpu->R_FIQ[7] - base), 128);
    chk("R_SVC[2]", (size_t)((const char*)&cpu->R_SVC[2] - base), 140);
    chk("R_ABT[2]", (size_t)((const char*)&cpu->R_ABT[2] - base), 152);
    chk("R_IRQ[0]", (size_t)((const char*)&cpu->R_IRQ[0] - base), 156);
    chk("R_IRQ[1]", (size_t)((const char*)&cpu->R_IRQ[1] - base), 160);
    chk("R_IRQ[2]", (size_t)((const char*)&cpu->R_IRQ[2] - base), 164);
    chk("R_UND[2]", (size_t)((const char*)&cpu->R_UND[2] - base), 176);
    chk("CurInstr", (size_t)((const char*)&cpu->CurInstr - base), 180);
    chk("NextInstr[0]", (size_t)((const char*)&cpu->NextInstr[0] - base), 184);
    chk("NextInstr[1]", (size_t)((const char*)&cpu->NextInstr[1] - base), 188);
    chk("CodeMem.Mem", (size_t)((const char*)&cpu->CodeMem.Mem - base), 196);
    chk("CodeMem.Mask", (size_t)((const char*)&cpu->CodeMem.Mask - base), 200);
    if (*(const void* const*)(base + 204) != (const void*)nds)
    {
        fprintf(stderr, "[vita] FATAL offset mismatch NDS ref at +204: got %p expected %p\n",
                *(const void* const*)(base + 204), (const void*)nds);
        fflush(stderr);
        abort();
    }
    chk("RcLeft", (size_t)((const char*)&cpu->RcLeft - base), 220);
    chk("RcBudget", (size_t)((const char*)&cpu->RcBudget - base), 224);
    chk("RcExit", (size_t)((const char*)&cpu->RcExit - base), 228);
    chk("RcFastRead", (size_t)((const char*)&cpu->RcFastRead - base), 232);
    chk("RcFastWrite", (size_t)((const char*)&cpu->RcFastWrite - base), 236);
    chk("RcDirectFn", (size_t)((const char*)&cpu->RcDirectFn - base), 240);
    chk("RcFastCache", (size_t)((const char*)&cpu->RcFastCache - base), 244);
    chk("RcMainRAM", (size_t)((const char*)&cpu->RcMainRAM - base), 248);
    chk("RcMemEpoch", (size_t)((const char*)&cpu->RcMemEpoch - base), 252);
    chk("ITCMSize", (size_t)((const char*)&cpu->ITCMSize - base), 276);
    chk("DTCMBase", (size_t)((const char*)&cpu->DTCMBase - base), 280);
    chk("DTCMMask", (size_t)((const char*)&cpu->DTCMMask - base), 284);
    chk("RegionCodeCycles", (size_t)((const char*)&cpu->RegionCodeCycles - base), 288);
    chk("ITCM", (size_t)((const char*)&cpu->ITCM[0] - base), 292);
    chk("DTCM", (size_t)((const char*)&cpu->DTCM - base), 0x8124);
    chk("PU_Map", (size_t)((const char*)&cpu->PU_Map - base), 0x20a59c);
    chk("MemTimings", (size_t)((const char*)&cpu->MemTimings[0][0] - base), 0x20a5a0);
    chk("NDS.ARM9Timestamp", (size_t)((const char*)&cpu->NDS.ARM9Timestamp - nds), 0x400240);
    chk("NDS.ARM9Target", (size_t)((const char*)&cpu->NDS.ARM9Target - nds), 0x400248);
    chk("NDS.IME[0]", (size_t)((const char*)&cpu->NDS.IME[0] - nds), 0x400264);
    chk("NDS.IE[0]", (size_t)((const char*)&cpu->NDS.IE[0] - nds), 0x40026C);
    chk("NDS.IF[0]", (size_t)((const char*)&cpu->NDS.IF[0] - nds), 0x400274);
    chk("NDS.DMAs[3].SrcAddr", (size_t)((const char*)cpu->NDS.DMA9SrcAddrPtr(3) - nds), 0x01ED5D44);
    chk("NDS.DMAs[3].DstAddr", (size_t)((const char*)cpu->NDS.DMA9DstAddrPtr(3) - nds), 0x01ED5D48);
    chk("NDS.MainRAM", (size_t)((const char*)&cpu->NDS.MainRAM - nds), 0x405314);
    chk("NDS.MainRAMMask", (size_t)((const char*)&cpu->NDS.MainRAMMask - nds), 0x405318);
}

extern "C" void* rc_asm_resolve_pc(melonDS::ARMv5* cpu, melonDS::u32 target_thumb);

extern "C" {

void rc_asm_c_exit_at(melonDS::ARMv5* cpu, melonDS::u32 next_addr, melonDS::u32 thumb)
{
    if (thumb) cpu->CPSR |= 0x20u;
    else       cpu->CPSR &= ~0x20u;
    rc_exit_at(cpu, next_addr, thumb != 0);
}

void rc_asm_c_exit_slice(melonDS::ARMv5* cpu, melonDS::u32 next_addr, melonDS::u32 thumb)
{
    if (thumb) cpu->CPSR |= 0x20u;
    else       cpu->CPSR &= ~0x20u;
    rc_exit_slice(cpu, next_addr, thumb != 0);
}

void* rc_asm_c_slow_op(melonDS::ARMv5* cpu, melonDS::u32 addr_thumb, void (*handler)(melonDS::ARM*))
{
    rc_asm_slow_op_count++;
    const bool thumb = (addr_thumb & 1u) != 0;
    const melonDS::u32 addr = addr_thumb & ~1u;
    if (thumb) cpu->CPSR |= 0x20u;
    else       cpu->CPSR &= ~0x20u;
    rc_sync_enter_slow(cpu, addr, thumb);
    handler(cpu);
    rc_exit_slow_call(cpu);
    if (cpu->RcExit != 0)
        return nullptr;
    rc_resync_left(cpu);
    if (cpu->RcLeft <= 0)
        return nullptr;
    const bool new_thumb = (cpu->CPSR & 0x20u) != 0;
    const melonDS::u32 next_addr = cpu->R[15] - (new_thumb ? 2u : 4u);
    return rc_asm_resolve_pc(cpu, next_addr | (new_thumb ? 1u : 0u));
}

melonDS::u32 rc_asm_c_mrc_p15(melonDS::ARMv5* cpu, melonDS::u32 reg_id)
{
    return cpu->CP15Read(reg_id);
}

melonDS::u32 rc_asm_c_mrs_spsr(melonDS::ARMv5* cpu)
{
    switch (cpu->CPSR & 0x1Fu)
    {
    case 0x11: return cpu->R_FIQ[7];
    case 0x12: return cpu->R_IRQ[2];
    case 0x13: return cpu->R_SVC[2];
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17: return cpu->R_ABT[2];
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B: return cpu->R_UND[2];
    default:   return cpu->CPSR;
    }
}

void* rc_asm_c_alu_pc_s(melonDS::ARMv5* cpu, melonDS::u32 target)
{
    cpu->RestoreCPSR();
    const bool thumb = (cpu->CPSR & 0x20u) != 0;
    const melonDS::u32 addr = thumb ? (target & ~1u) : (target & ~3u);
    const melonDS::u32 key = addr | (thumb ? 1u : 0u);
    if (void* host_pc = rc_asm_resolve_pc(cpu, key))
        return host_pc;
    rc_asm_c_exit_at(cpu, addr, thumb ? 1u : 0u);
    return nullptr;
}

void* rc_asm_c_sync_loop(melonDS::ARMv5* cpu, melonDS::u32 pc, melonDS::u32 cend, melonDS::u32 kind)
{
    rc_diag_sync_loop++;
    rc_diag_sync_loop_last_pc = pc;
    rc_sync_loop(cpu, pc);
    const bool handled = melonDS::RecompLoop(cpu, pc, cend, static_cast<melonDS::RcLoop>(kind));
    if (!handled)
        return reinterpret_cast<void*>(1);
    if (cpu->RcExit != 0)
        return nullptr;
    rc_resync_left(cpu);
    if (cpu->RcLeft <= 0)
        return nullptr;
    const bool new_thumb = (cpu->CPSR & 0x20u) != 0;
    const melonDS::u32 next_addr = cpu->R[15] - (new_thumb ? 2u : 4u);
    return rc_asm_resolve_pc(cpu, next_addr | (new_thumb ? 1u : 0u));
}

void rc_asm_c_skipcard(melonDS::ARMv5* cpu, melonDS::u32 addr)
{
    rc_sync_skipcard(cpu, addr);
}

} // extern "C"
#endif

