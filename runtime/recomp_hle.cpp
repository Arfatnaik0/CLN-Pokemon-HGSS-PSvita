#include "recomp_hle.h"
#include "recomp_rt.h"
#include "NDS.h"
#include "ARM.h"
#include "GPU.h"
#include "GPU3D.h"
#include <cstring>

#ifndef VITA_MAIN_SHIFT
#define VITA_MAIN_SHIFT 0
#endif
#ifndef VITA_FIELD_SHIFT
#define VITA_FIELD_SHIFT 0
#endif
#ifndef VITA_BSS_SHIFT
#define VITA_BSS_SHIFT VITA_FIELD_SHIFT
#endif

using namespace melonDS;

namespace
{

static inline const u8* FastReadPtr(const ARMv5* cpu, u32 addr, u32 len) noexcept
{
    if (!len) return cpu->RcMainRAM;
    if (!cpu->RcFastRead || !cpu->RcMainRAM) return nullptr;
    if ((addr & cpu->DTCMMask) == cpu->DTCMBase)
    {
        const u32 off = addr & (DTCMPhysicalSize - 1u);
        if (len <= DTCMPhysicalSize - off)
            return &cpu->DTCM[off];
        return nullptr;
    }
    if (addr >= 0x02000000u && addr < 0x02400000u && len <= 0x02400000u - addr)
    {
        if (cpu->ITCMSize > 0x02000000u) return nullptr;
        if (cpu->DTCMBase >= 0x02000000u && cpu->DTCMBase < 0x02400000u) return nullptr;
        return cpu->RcMainRAM + (addr - 0x02000000u);
    }
    return nullptr;
}

static inline u8* FastWritePtr(ARMv5* cpu, u32 addr, u32 len) noexcept
{
    if (!len) return cpu->RcMainRAM;
    if (!cpu->RcFastWrite || !cpu->RcMainRAM) return nullptr;
    if ((addr & cpu->DTCMMask) == cpu->DTCMBase)
    {
        const u32 off = addr & (DTCMPhysicalSize - 1u);
        if (len <= DTCMPhysicalSize - off)
            return &cpu->DTCM[off];
        return nullptr;
    }
    if (addr >= 0x02000000u && addr < 0x02400000u && len <= 0x02400000u - addr)
    {
        if (cpu->ITCMSize > 0x02000000u) return nullptr;
        if (cpu->DTCMBase >= 0x02000000u && cpu->DTCMBase < 0x02400000u) return nullptr;
        const u32 off = addr - 0x02000000u;
        const u32 p0 = off >> 12;
        const u32 p1 = (off + len - 1u) >> 12;
        for (u32 p = p0; p <= p1; p++)
            if (rc_ram_page_active[p & 2047u])
                return nullptr;
        return cpu->RcMainRAM + off;
    }
    return nullptr;
}

static inline u8* StackWordPtr(ARMv5* cpu, u32 addr) noexcept
{
    if ((addr & 3u) != 0) return nullptr;
    return FastWritePtr(cpu, addr, 4u);
}

static inline bool HleAllowed(const ARMv5* cpu) noexcept
{
    return __builtin_expect(!rc_single && !cpu->TraceHook, 1);
}

static inline bool HleStopped(const ARMv5* cpu) noexcept
{
    const u32 st = cpu->StopExecution;
    return __builtin_expect((st & ~0xFF00u) != 0 || (st != 0 && !(cpu->CPSR & 0x80u)), 0);
}

static inline void SetCPSR_CMP_Eq(ARMv5* cpu) noexcept
{
    // Result of cmp x, x: N=0, Z=1, C=1, V=0
    cpu->CPSR = (cpu->CPSR & 0x0FFFFFFFu) | 0x60000000u;
}

} // namespace

extern "C" {

u32 rc_hle_OS_EnableInterrupts(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || cpu->StopExecution || (cpu->CPSR & 0x1Fu) == 0x10u || cpu->RcLeft <= 10)
        return 0;
    const u32 old = cpu->CPSR;
    const u32 n = old & ~0x80u;
    cpu->CPSR = n;
    cpu->R[0] = old & 0x80u;
    cpu->R[1] = n;
    cpu->RcLeft -= 5;
    return cpu->R[14];
}

u32 rc_hle_OS_DisableInterrupts(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || (cpu->CPSR & 0x1Fu) == 0x10u || cpu->RcLeft <= 10)
        return 0;
    const u32 old = cpu->CPSR;
    const u32 n = old | 0x80u;
    cpu->CPSR = n;
    cpu->R[0] = old & 0x80u;
    cpu->R[1] = n;
    cpu->RcLeft -= 5;
    return cpu->R[14];
}

u32 rc_hle_OS_RestoreInterrupts(ARMv5* cpu)
{
    const u32 arg = cpu->R[0];
    if (!HleAllowed(cpu) || cpu->StopExecution || (cpu->CPSR & 0x1Fu) == 0x10u ||
        (arg & ~0x80u) != 0 || cpu->RcLeft <= 12)
        return 0;
    const u32 old = cpu->CPSR;
    const u32 n = (old & ~0x80u) | arg;
    cpu->CPSR = n;
    cpu->R[1] = old;
    cpu->R[2] = n;
    cpu->R[0] = old & 0x80u;
    cpu->RcLeft -= 6;
    return cpu->R[14];
}

u32 rc_hle_OS_DisableInterrupts_IrqAndFiq(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || (cpu->CPSR & 0x1Fu) == 0x10u || cpu->RcLeft <= 10)
        return 0;
    const u32 old = cpu->CPSR;
    const u32 n = old | 0xC0u;
    cpu->CPSR = n;
    cpu->R[0] = old & 0xC0u;
    cpu->R[1] = n;
    cpu->RcLeft -= 5;
    return cpu->R[14];
}

u32 rc_hle_OS_RestoreInterrupts_IrqAndFiq(ARMv5* cpu)
{
    const u32 arg = cpu->R[0];
    if (!HleAllowed(cpu) || cpu->StopExecution || (cpu->CPSR & 0x1Fu) == 0x10u ||
        (arg & ~0xC0u) != 0 || cpu->RcLeft <= 12)
        return 0;
    const u32 old = cpu->CPSR;
    const u32 n = (old & ~0xC0u) | arg;
    cpu->CPSR = n;
    cpu->R[1] = old;
    cpu->R[2] = n;
    cpu->R[0] = old & 0xC0u;
    cpu->RcLeft -= 6;
    return cpu->R[14];
}

u32 rc_hle_OS_GetCpsrIrq(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || cpu->RcLeft <= 6)
        return 0;
    cpu->R[0] = cpu->CPSR & 0x80u;
    cpu->RcLeft -= 3;
    return cpu->R[14];
}

u32 rc_hle_OS_GetProcMode(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || cpu->RcLeft <= 6)
        return 0;
    cpu->R[0] = cpu->CPSR & 0x1Fu;
    cpu->RcLeft -= 3;
    return cpu->R[14];
}

u32 rc_hle_CP_SaveContext(ARMv5* cpu)
{
    const u32 dst = cpu->R[0];
    if (!HleAllowed(cpu) || cpu->NDS.ConsoleType != 0 || (dst & 3u) != 0 || cpu->RcLeft <= 48)
        return 0;
    u8* raw = FastWritePtr(cpu, dst, 28);
    if (!raw) return 0;
    auto& nds = cpu->NDS;
    const s32 spent = cpu->RcBudget - cpu->RcLeft;
    const u64 now9 = nds.ARM9Timestamp + (spent > 0 ? (u32)spent : 0u);
    u32* out = reinterpret_cast<u32*>(raw);
    u32 extra = 0;
    if (!nds.SaveMathContextAt(out, now9, extra))
        return 0;
    cpu->R[0] = dst + 24u;
    cpu->R[1] = 0x040002B8u;
    cpu->R[2] = out[6] >> 16;
    cpu->R[3] = out[5];
    cpu->R[12] = out[6] & 3u;
    cpu->RcLeft -= (s32)extra + 36;
    return cpu->R[14];
}

u32 rc_hle_CP_RestoreContext(ARMv5* cpu)
{
    const u32 src = cpu->R[0];
    if (!HleAllowed(cpu) || cpu->NDS.ConsoleType != 0 || (src & 3u) != 0 || cpu->RcLeft <= 48)
        return 0;
    const u8* raw = FastReadPtr(cpu, src, 28);
    if (!raw) return 0;
    auto& nds = cpu->NDS;
    const s32 spent = cpu->RcBudget - cpu->RcLeft;
    const u64 now9 = nds.ARM9Timestamp + (spent > 0 ? (u32)spent : 0u);
    const u32* in = reinterpret_cast<const u32*>(raw);
    nds.RestoreMathContextAt(in, now9);
    cpu->R[0] = src + 16u;
    cpu->R[1] = 0x040002B8u;
    cpu->R[2] = in[4];
    cpu->R[3] = in[5];
    cpu->R[12] = in[3];
    cpu->RcLeft -= 36;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuFill16(ARMv5* cpu)
{
    const u16 val = (u16)cpu->R[0];
    const u32 dst = cpu->R[1];
    const s32 ssize = (s32)cpu->R[2];
    if (!HleAllowed(cpu) || HleStopped(cpu) || ssize < 0 || (dst & 1u) != 0 || ((u32)ssize & 1u) != 0)
        return 0;
    const u32 size = (u32)ssize;
    const u32 n = size >> 1;
    const s32 cost = (s32)(n * 17u + 16u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    if (size > 0)
    {
        u8* draw = FastWritePtr(cpu, dst, size);
        if (!draw) return 0;
        u16* dp = reinterpret_cast<u16*>(draw);
        if ((val & 0xFFu) == (val >> 8))
            std::memset(dp, val & 0xFFu, size);
        else
            for (u32 i = 0; i < n; i++) dp[i] = val;
    }
    cpu->R[3] = size;
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuCopy16(ARMv5* cpu)
{
    const u32 src = cpu->R[0];
    const u32 dst = cpu->R[1];
    const s32 ssize = (s32)cpu->R[2];
    if (!HleAllowed(cpu) || HleStopped(cpu) || ssize < 0 || ((src | dst) & 1u) != 0 || ((u32)ssize & 1u) != 0)
        return 0;
    const u32 size = (u32)ssize;
    if (size > 0 && dst > src && dst < src + size)
        return 0;
    const u32 n = size >> 1;
    const s32 cost = (s32)(n * 24u + 18u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    if (size > 0)
    {
        const u8* sraw = FastReadPtr(cpu, src, size);
        u8* draw = FastWritePtr(cpu, dst, size);
        if (!sraw || !draw) return 0;
        std::memcpy(draw, sraw, size);
        u16 last = 0;
        std::memcpy(&last, sraw + size - 2u, 2u);
        cpu->R[3] = last;
    }
    cpu->R[12] = size;
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuFill32(ARMv5* cpu)
{
    const u32 val = cpu->R[0];
    const u32 dst = cpu->R[1];
    const s32 ssize = (s32)cpu->R[2];
    if (!HleAllowed(cpu) || HleStopped(cpu) || ssize < 0 || (dst & 3u) != 0 || ((u32)ssize & 3u) != 0)
        return 0;
    const u32 size = (u32)ssize;
    const u32 n = size >> 2;
    const s32 cost = (s32)(n * 12u + 14u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    if (size > 0)
    {
        u8* draw = FastWritePtr(cpu, dst, size);
        if (!draw) return 0;
        u32* dp = reinterpret_cast<u32*>(draw);
        if (val == 0)
            std::memset(dp, 0, size);
        else
            for (u32 i = 0; i < n; i++) dp[i] = val;
    }
    cpu->R[1] = dst + size;
    cpu->R[12] = dst + size;
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuCopy32(ARMv5* cpu)
{
    const u32 src = cpu->R[0];
    const u32 dst = cpu->R[1];
    const s32 ssize = (s32)cpu->R[2];
    if (!HleAllowed(cpu) || HleStopped(cpu) || ssize < 0 || ((src | dst) & 3u) != 0 || ((u32)ssize & 3u) != 0)
        return 0;
    const u32 size = (u32)ssize;
    if (size > 0 && dst > src && dst < src + size)
        return 0;
    const u32 n = size >> 2;
    const s32 cost = (s32)(n * 19u + 16u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    if (size > 0)
    {
        const u8* sraw = FastReadPtr(cpu, src, size);
        u8* draw = FastWritePtr(cpu, dst, size);
        if (!sraw || !draw) return 0;
        std::memcpy(draw, sraw, size);
        u32 last = 0;
        std::memcpy(&last, sraw + size - 4u, 4u);
        cpu->R[2] = last;
    }
    cpu->R[0] = src + size;
    cpu->R[1] = dst + size;
    cpu->R[12] = dst + size;
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_Send32(ARMv5* cpu)
{
    const u32 src = cpu->R[0];
    const u32 dst = cpu->R[1];
    const u32 size = cpu->R[2];
    if (!HleAllowed(cpu) || dst != 0x04000400u || (src & 3u) != 0 || (size & 3u) != 0)
        return 0;
    if (size == 0)
    {
        if (cpu->RcLeft <= 12) return 0;
        cpu->R[12] = src;
        SetCPSR_CMP_Eq(cpu);
        cpu->RcLeft -= 8;
        return cpu->R[14];
    }
    const u32 words = size >> 2;
    const s32 estCycles = (s32)(words * 14u + 12u);
    if (cpu->RcLeft <= estCycles)
        return 0;
    const u8* raw = FastReadPtr(cpu, src, size);
    if (!raw) return 0;
    auto& gpu3d = cpu->NDS.GPU.GPU3D;
    if (!gpu3d.GeometryEnabled || (!gpu3d.IsAsyncGeomActive() && gpu3d.CmdFIFO.Level() + words * 4u >= 252u))
        return 0;
    const u32* ptr = reinterpret_cast<const u32*>(raw);
    gpu3d.WriteToGXFIFO_Burst(ptr, words);
    cpu->R[0] = src + size;
    cpu->R[12] = src + size;
    cpu->R[2] = ptr[words - 1u];
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= estCycles;
    return cpu->R[14];
}

static inline u32 HleCopyFixed(ARMv5* cpu, u32 bytes, bool overwritesR0) noexcept
{
    const u32 src = cpu->R[0];
    const u32 dst = cpu->R[1];
    const s32 cost = (s32)((bytes >> 1) + 8u);
    if (!HleAllowed(cpu) || (src & 3u) != 0 || (dst & 3u) != 0 || cpu->RcLeft <= cost + 4)
        return 0;
    if (dst > src && dst < src + bytes)
        return 0;
    const u8* sraw = FastReadPtr(cpu, src, bytes);
    u8* draw = FastWritePtr(cpu, dst, bytes);
    if (!sraw || !draw) return 0;
    const u32* sp = reinterpret_cast<const u32*>(sraw);
    u32* dp = reinterpret_cast<u32*>(draw);
    std::memcpy(dp, sp, bytes);
    const u32 nwords = bytes >> 2;
    if (overwritesR0)
    {
        cpu->R[0] = sp[nwords - 4u];
        cpu->R[2] = sp[nwords - 3u];
        cpu->R[3] = sp[nwords - 2u];
        cpu->R[12] = sp[nwords - 1u];
    }
    else if (bytes == 32u)
    {
        cpu->R[0] = src + 32u;
        cpu->R[2] = sp[6];
        cpu->R[3] = sp[7];
        cpu->R[12] = sp[5];
    }
    else
    {
        cpu->R[0] = src + bytes;
        cpu->R[2] = sp[nwords - 3u];
        cpu->R[3] = sp[nwords - 2u];
        cpu->R[12] = sp[nwords - 1u];
    }
    cpu->R[1] = dst + bytes;
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_Copy32B(ARMv5* cpu) { return HleCopyFixed(cpu, 32u, false); }
u32 rc_hle_MI_Copy36B(ARMv5* cpu) { return HleCopyFixed(cpu, 36u, false); }
u32 rc_hle_MI_Copy48B(ARMv5* cpu) { return HleCopyFixed(cpu, 48u, false); }
u32 rc_hle_MI_Copy64B(ARMv5* cpu) { return HleCopyFixed(cpu, 64u, true); }

u32 rc_hle_MI_CpuFillFast(ARMv5* cpu)
{
    const u32 val = cpu->R[0];
    const u32 dst = cpu->R[1];
    const u32 size = cpu->R[2];
    if (!HleAllowed(cpu) || (dst & 3u) != 0 || (size & 3u) != 0 || size == 0)
        return 0;
    const u32 words = size >> 2;
    const s32 cost = (s32)((words >> 3) * 16u + (words & 7u) * 8u + 30u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    u8* draw = FastWritePtr(cpu, dst, size);
    if (!draw) return 0;
    u32* dp = reinterpret_cast<u32*>(draw);
    if (val == 0)
        std::memset(dp, 0, size);
    else
        for (u32 i = 0; i < words; i++) dp[i] = val;
    cpu->R[1] = dst + size;
    cpu->R[2] = val;
    cpu->R[3] = val;
    cpu->R[12] = dst + (size & ~31u);
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuCopyFast(ARMv5* cpu)
{
    const u32 src = cpu->R[0];
    const u32 dst = cpu->R[1];
    const u32 size = cpu->R[2];
    if (!HleAllowed(cpu) || (src & 3u) != 0 || (dst & 3u) != 0 || (size & 3u) != 0 || size == 0)
        return 0;
    if (dst > src && dst < src + size)
        return 0;
    const u32 words = size >> 2;
    const s32 cost = (s32)((words >> 3) * 28u + (words & 7u) * 12u + 34u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    const u8* sraw = FastReadPtr(cpu, src, size);
    u8* draw = FastWritePtr(cpu, dst, size);
    if (!sraw || !draw) return 0;
    const u32* sp = reinterpret_cast<const u32*>(sraw);
    u32* dp = reinterpret_cast<u32*>(draw);
    std::memcpy(dp, sp, size);
    cpu->R[0] = src + size;
    cpu->R[1] = dst + size;
    if (words & 7u) cpu->R[2] = sp[words - 1u];
    else if (words >= 8u) { cpu->R[2] = sp[words - 8u]; cpu->R[3] = sp[words - 7u]; }
    cpu->R[12] = dst + (size & ~31u);
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuFill8(ARMv5* cpu)
{
    const u32 dst = cpu->R[0];
    const u32 val = cpu->R[1] & 0xFFu;
    const u32 size = cpu->R[2];
    if (!HleAllowed(cpu) || size == 0)
        return 0;
    const s32 cost = (s32)((size >> 2) * 7u + 24u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    u8* draw = FastWritePtr(cpu, dst, size);
    if (!draw) return 0;
    std::memset(draw, (int)val, size);
    cpu->R[0] = dst + (size & ~1u);
    cpu->R[2] = size & 1u;
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_MI_CpuCopy8(ARMv5* cpu)
{
    const u32 src = cpu->R[0];
    const u32 dst = cpu->R[1];
    const u32 size = cpu->R[2];
    if (!HleAllowed(cpu) || size == 0)
        return 0;
    if (dst > src && dst < src + size)
        return 0;
    const s32 cost = (s32)((size >> 2) * 10u + 28u);
    if (cpu->RcLeft <= cost + 8)
        return 0;
    const u8* sraw = FastReadPtr(cpu, src, size);
    u8* draw = FastWritePtr(cpu, dst, size);
    if (!sraw || !draw) return 0;
    std::memcpy(draw, sraw, size);
    cpu->R[0] = src + size;
    cpu->R[1] = dst + size;
    cpu->R[2] = 0;
    cpu->RcLeft -= cost;
    return cpu->R[14];
}

u32 rc_hle_OS_WakeupThread(ARMv5* cpu)
{
    const u32 qAddr = cpu->R[0];
    if (!HleAllowed(cpu) || HleStopped(cpu) || (cpu->CPSR & 0x1Fu) == 0x10u ||
        (qAddr & 3u) != 0 || cpu->RcLeft <= 36)
        return 0;
    const u8* raw = FastReadPtr(cpu, qAddr, 8u);
    if (!raw) return 0;
    const u32 head = *reinterpret_cast<const u32*>(raw);
    if (head != 0)
        return 0;
    const u32 oldIrq = cpu->CPSR & 0x80u;
    cpu->R[0] = oldIrq;
    cpu->R[1] = cpu->CPSR;
    cpu->R[2] = cpu->CPSR;
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= 24;
    return cpu->R[14];
}

u32 rc_hle_OS_IrqHandler(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || cpu->RcLeft <= 40)
        return 0;
    const u8* tblRaw = FastReadPtr(cpu, 0x027E0000u, 128u);
    if (!tblRaw) return 0;
    auto& nds = cpu->NDS;
    const u32 ime = nds.IME[0];
    if (ime == 0)
    {
        cpu->R[1] = 0;
        cpu->R[12] = 0x04000210u;
        SetCPSR_CMP_Eq(cpu);
        cpu->RcLeft -= 14;
        return cpu->R[14];
    }
    const u32 pending = nds.IE[0] & nds.IF[0];
    if (pending == 0)
    {
        cpu->R[1] = 0;
        cpu->R[2] = nds.IF[0];
        cpu->R[12] = 0x04000210u;
        SetCPSR_CMP_Eq(cpu);
        cpu->RcLeft -= 18;
        return cpu->R[14];
    }
    // Disassembly loop: clz + bics until zero -> finds LOWEST set bit (LSB).
    const u32 bit = (u32)__builtin_ctz(pending);
    const u32 handler = *reinterpret_cast<const u32*>(tblRaw + (bit << 2));
    if (handler == 0)
        return 0;

    const u32 sp = cpu->R[13] - 4u;
    u8* spPtr = StackWordPtr(cpu, sp);
    if (!spPtr) return 0;
    *reinterpret_cast<u32*>(spPtr) = cpu->R[14];
    cpu->R[13] = sp;

    const u32 mask = 1u << bit;
    nds.ARM9IOWrite32(0x04000214u, mask);

    cpu->R[0] = handler;
    cpu->R[1] = 0x027E0000u;
    cpu->R[2] = nds.IF[0];
    cpu->R[3] = 0x80000000u;
    cpu->R[12] = 0x04000210u;
    cpu->R[14] = 0x01FF8058u;
    cpu->RcLeft -= 28;
    return handler;
}

u32 rc_hle_OS_IrqHandler_ThreadSwitch(ARMv5* cpu)
{
    if (!HleAllowed(cpu) || cpu->RcLeft <= 36)
        return 0;
    const u8* qRaw = FastReadPtr(cpu, 0x027E0060u, 8u);
    const u8* reschedRaw = FastReadPtr(cpu, (u32)(0x021E16A0 + (VITA_BSS_SHIFT)), 4u);
    if (!qRaw || !reschedRaw)
        return 0;
    if (*reinterpret_cast<const u32*>(qRaw) != 0)
        return 0;
    if (*reinterpret_cast<const u16*>(reschedRaw) != 0)
        return 0;

    u8* spPtr = StackWordPtr(cpu, cpu->R[13]);
    if (!spPtr) return 0;
    const u32 retPc = *reinterpret_cast<const u32*>(spPtr);
    cpu->R[13] += 4u;
    cpu->R[1] = 0;
    cpu->R[2] = 1;
    cpu->R[3] = 0;
    cpu->R[12] = (u32)(0x021E16A0 + (VITA_BSS_SHIFT));
    SetCPSR_CMP_Eq(cpu);
    cpu->RcLeft -= 16;
    return retPc;
}

u32 rc_hle_NNS_G3dGeBufferData_N(ARMv5* cpu)
{
    if (!HleAllowed(cpu))
        return 0;
    const u8* gRaw = FastReadPtr(cpu, (u32)(0x021DD404 + (VITA_BSS_SHIFT)), 8u);
    if (!gRaw) return 0;
    const u32 cmd = cpu->R[0];
    const u32 argsAddr = cpu->R[1];
    const u32 num = cpu->R[2];
    const u32* globals = reinterpret_cast<const u32*>(gRaw);
    const u32 bufPtr = globals[0];
    const u32 flag = globals[1];

    if (bufPtr != 0 && flag != 0)
    {
        if ((bufPtr & 3u) != 0) return 0;
        u8* bRaw = FastWritePtr(cpu, bufPtr, 4u + 192u * 4u);
        if (!bRaw) return 0;
        u32* buf = reinterpret_cast<u32*>(bRaw);
        const u32 idx = buf[0];
        if (idx + 1u + num > 192u)
            return 0;
        const s32 cost = (s32)(num * 5u + 28u);
        if (cpu->RcLeft <= cost + 8)
            return 0;
        if (num > 0)
        {
            if ((argsAddr & 3u) != 0) return 0;
            const u8* aRaw = FastReadPtr(cpu, argsAddr, num * 4u);
            if (!aRaw) return 0;
            std::memcpy(&buf[2u + idx], aRaw, num * 4u);
        }
        buf[1u + idx] = cmd;
        buf[0] = idx + 1u + num;
        cpu->RcLeft -= cost;
        return cpu->R[14];
    }

    if (bufPtr == 0 && flag == 0)
    {
        const s32 cost = (s32)((num + 1u) * 14u + 24u);
        if (cpu->RcLeft <= cost + 8)
            return 0;
        const u8* aRaw = nullptr;
        if (num > 0)
        {
            if ((argsAddr & 3u) != 0) return 0;
            aRaw = FastReadPtr(cpu, argsAddr, num * 4u);
            if (!aRaw) return 0;
        }
        auto& gpu3d = cpu->NDS.GPU.GPU3D;
        if (!gpu3d.GeometryEnabled || (!gpu3d.IsAsyncGeomActive() && gpu3d.CmdFIFO.Level() + (num + 1u) * 4u >= 252u))
            return 0;
        gpu3d.WriteToGXFIFO(cmd);
        if (num > 0)
            gpu3d.WriteToGXFIFO_Burst(reinterpret_cast<const u32*>(aRaw), num);
        cpu->RcLeft -= cost;
        return cpu->R[14];
    }

    return 0;
}

u32 rc_hle_u32_div(ARMv5* cpu)
{
    const u32 num = cpu->R[0];
    const u32 den = cpu->R[1];
    if (!HleAllowed(cpu) || den == 0 || cpu->RcLeft <= 44)
        return 0;
    const u32 q = num / den;
    const u32 rem = num % den;
    cpu->R[0] = q;
    cpu->R[1] = rem;
    cpu->R[2] = 0;
    cpu->R[3] = rem;
    cpu->RcLeft -= 28;
    return cpu->R[14];
}

// Pass 28: Burst-drain multi-chunk GXi_DmaCopy32Async prefix (0x020D45A0) directly into
// Core 1 AsyncGeomState ring buffer, leaving the final <= 472-byte chunk for normal guest
// DMA + completion callback (0x020D464C). Eliminates 20-60 IRQ_GXFIFO round-trips/frame!
void rc_hle_c_gxi_burst_prefix(ARMv5* cpu)
{
    auto& gpu3d = cpu->NDS.GPU.GPU3D;
    if (!gpu3d.GeometryEnabled || !gpu3d.IsAsyncGeomActive())
        return;
    u8* const ram = cpu->NDS.MainRAM;
    if (!ram || cpu->NDS.MainRAMMask != 0x3FFFFFu)
        return;
    u32* const g = reinterpret_cast<u32*>(ram + (u32)(0x1E1A20 + (VITA_BSS_SHIFT)));
    const u32 busy = g[0];
    const u32 dmaCh = g[1];
    const u32 src = g[2];
    const u32 rem = g[3];
    if (busy != 1u || dmaCh > 3u || rem <= 472u || (rem & 3u) != 0u || (src & 3u) != 0u)
        return;
    const u32 srcOff = src - 0x02000000u;
    if (srcOff >= 0x003E0000u || rem > 0x003E0000u - srcOff)
        return;
    u32 tail = rem % 472u;
    if (tail == 0u) tail = 472u;
    const u32 prefixBytes = rem - tail;
    if (prefixBytes == 0u)
        return;
    gpu3d.WriteToGXFIFO_Burst(reinterpret_cast<const u32*>(ram + srcOff), prefixBytes >> 2);
    g[2] = src + prefixBytes;
    g[3] = tail;
    const s32 cost = (s32)std::min<u32>(prefixBytes >> 4, (u32)std::max<s32>(0, cpu->RcLeft - 32));
    cpu->RcLeft -= cost;
}

void rc_hle_c_dma_set_params(ARMv5* cpu, u32 ch, u32 src, u32 dst, u32 cnt)
{
    const u32 savedI = cpu->CPSR & 0x80u;
    cpu->CPSR |= 0x80u;
    const u32 base = 0x040000B0u + ch * 12u;
    cpu->NDS.ARM9IOWrite32(base, src);
    cpu->NDS.ARM9IOWrite32(base + 4u, dst);
    cpu->NDS.ARM9IOWrite32(base + 8u, cnt);
    cpu->CPSR = (cpu->CPSR & ~0x80u) | savedI;
}

void rc_hle_c_dma_set_params_wait(ARMv5* cpu, u32 ch, u32 src, u32 dst, u32 cnt)
{
    const u32 savedI = cpu->CPSR & 0x80u;
    cpu->CPSR |= 0x80u;
    const u32 base = 0x040000B0u + ch * 12u;
    cpu->NDS.ARM9IOWrite32(base, src);
    cpu->NDS.ARM9IOWrite32(base + 4u, dst);
    cpu->NDS.ARM9IOWrite32(base + 8u, cnt);
    if (ch == 0u)
    {
        cpu->NDS.ARM9IOWrite32(0x040000B0u, 0u);
        cpu->NDS.ARM9IOWrite32(0x040000B4u, 0u);
        cpu->NDS.ARM9IOWrite32(0x040000B8u, 0x81400001u);
    }
    cpu->CPSR = (cpu->CPSR & ~0x80u) | savedI;
}

// Pass 29: Synchronously burst an entire MI_SendGXCommandAsyncFast (0x020D44A8) or
// MI_SendGXCommandAsync (0x020D46AC) display list directly into Core 1's 64K AsyncGeomState
// SPSC ring buffer when async geometry is active and no prior GX DMA is in flight.
// Returns 1 if handled (caller sets r2 = 0 and falls into the synchronous callback path),
// or 0 to fall back to the guest DMA + IRQ_GXFIFO path.
u32 rc_hle_c_send_gx_async(ARMv5* cpu, u32 dmaNo, u32 src, u32 len)
{
    auto& gpu3d = cpu->NDS.GPU.GPU3D;
    if (!gpu3d.GeometryEnabled || !gpu3d.IsAsyncGeomActive())
        return 0u;
    if (dmaNo > 3u || len == 0u || len > 0x40000u || ((src | len) & 3u) != 0u)
        return 0u;
    if ((cpu->NDS.GXFIFODMAMask & (1u << dmaNo)) != 0u || (cpu->NDS.CPUStop & (1u << dmaNo)) != 0u)
        return 0u;
    u8* const ram = cpu->NDS.MainRAM;
    if (!ram || cpu->NDS.MainRAMMask != 0x3FFFFFu)
        return 0u;
    u32 busy = 0;
    memcpy(&busy, ram + (u32)(0x1E1A20 + (VITA_BSS_SHIFT)), 4);
    if (busy != 0u)
        return 0u;
    const u32 srcOff = src - 0x02000000u;
    if (srcOff >= 0x003E0000u || len > 0x003E0000u - srcOff)
        return 0u;
    gpu3d.WriteToGXFIFO_Burst(reinterpret_cast<const u32*>(ram + srcOff), len >> 2);
    const s32 cost = (s32)std::min<u32>((len >> 4) + 24u, (u32)std::max<s32>(24, cpu->RcLeft - 32));
    cpu->RcLeft -= cost;
    return 1u;
}

// Pass 29: Fast native MI_UncompressLZ8 (0x020D4BE8, supports both LZ10 and LZ11).
// Eliminates byte-by-byte SWPB overhead during Goldenrod map/texture/NARC streaming.
// Falls back cleanly via FastWritePtr if dst overlaps any active code page (SMC-safe).
u32 rc_hle_c_uncompress_lz8(ARMv5* cpu, u32 srcAddr, u32 dstAddr)
{
    const u8* const hdrPtr = FastReadPtr(cpu, srcAddr, 4u);
    if (!hdrPtr) return 0u;
    u32 hdr = 0;
    memcpy(&hdr, hdrPtr, 4);
    const u32 outSize = hdr >> 8;
    const bool ext = (hdr & 0x0Fu) != 0u;
    if (outSize == 0u || outSize > 0x100000u)
        return 0u;

    // Require source in MainRAM (or DTCM) and destination in MainRAM/DTCM outside active code pages.
    u8* const dstBase = FastWritePtr(cpu, dstAddr, outSize);
    if (!dstBase) return 0u;

    const u8* srcBase = nullptr;
    u32 srcAvail = 0;
    if (srcAddr >= 0x02000000u && srcAddr < 0x02400000u && cpu->RcFastRead && cpu->RcMainRAM &&
        cpu->ITCMSize <= 0x02000000u && !(cpu->DTCMBase >= 0x02000000u && cpu->DTCMBase < 0x02400000u))
    {
        srcBase = cpu->RcMainRAM + (srcAddr - 0x02000000u);
        srcAvail = 0x02400000u - srcAddr;
    }
    else if ((srcAddr & cpu->DTCMMask) == cpu->DTCMBase && cpu->RcFastRead)
    {
        const u32 off = srcAddr & (DTCMPhysicalSize - 1u);
        srcBase = &cpu->DTCM[off];
        srcAvail = DTCMPhysicalSize - off;
    }
    else
    {
        return 0u;
    }

    // Refuse overlapping src/dst ranges (in-place decompression falls back to guest code).
    if (dstBase + outSize > srcBase && srcBase + srcAvail > dstBase)
    {
        // Only safe if src is strictly beyond dst + outSize (disjoint in memory)
        if (srcBase < dstBase + outSize)
            return 0u;
    }

    const u8* s = srcBase + 4;
    const u8* const sEnd = srcBase + srcAvail;
    u8* d = dstBase;
    s32 rem = (s32)outSize;

    while (rem > 0)
    {
        if (s >= sEnd) return 0u;
        u8 flags = *s++;
        for (int bit = 0; bit < 8 && rem > 0; bit++, flags <<= 1)
        {
            if ((flags & 0x80u) == 0u)
            {
                if (s >= sEnd) return 0u;
                *d++ = *s++;
                rem--;
            }
            else
            {
                if (s >= sEnd) return 0u;
                u32 b0 = *s;
                u32 len;
                if (!ext)
                {
                    len = 3u + (b0 >> 4);
                    s++;
                }
                else
                {
                    if ((b0 & 0xE0u) != 0u)
                    {
                        len = 1u + (b0 >> 4);
                        s++;
                    }
                    else
                    {
                        s++;
                        u32 base = (b0 & 0x0Fu) << 4;
                        if (b0 & 0x10u)
                        {
                            if (s >= sEnd) return 0u;
                            base = (base << 8) + ((u32)(*s++) << 4) + 0x100u;
                        }
                        base += 0x11u;
                        if (s >= sEnd) return 0u;
                        b0 = *s++;
                        len = base + (b0 >> 4);
                    }
                }
                if (s >= sEnd) return 0u;
                const u32 disp = (((b0 & 0x0Fu) << 8) | (u32)(*s++)) + 1u;
                if ((size_t)(d - dstBase) < disp || (s32)len > rem)
                    return 0u;
                rem -= (s32)len;
                const u8* ref = d - disp;
                if (disp >= len)
                {
                    memcpy(d, ref, len);
                    d += len;
                }
                else if (disp == 1u)
                {
                    memset(d, *ref, len);
                    d += len;
                }
                else
                {
                    for (u32 k = 0; k < len; k++)
                        *d++ = *ref++;
                }
            }
        }
    }

    const s32 cost = (s32)std::min<u32>(outSize * 6u + 32u, (u32)std::max<s32>(32, cpu->RcLeft - 16));
    cpu->RcLeft -= cost;
    return 1u;
}

// Pass 29: Direct OS_SaveContext (0x020D22D8) & OS_LoadContext (0x020D2324) HLEs.
// Eliminates 4x slow rc_asm_msr mode-switch exits + ldm^ + subs pc, lr, #4 per thread switch.
u32 rc_hle_c_os_save_context(ARMv5* cpu, u32 ctxAddr, u32 resumePc)
{
    if (cpu->NDS.ConsoleType != 0 || (ctxAddr & 3u) != 0u)
        return 0u;
    if ((cpu->CPSR & 0x1Fu) != 0x1Fu) // SYS mode only (99.9% of calls)
        return 0u;
    u8* const raw = FastWritePtr(cpu, ctxAddr, 0x64u);
    if (!raw) return 0u;

    u32* const ctx = reinterpret_cast<u32*>(raw);
    auto& nds = cpu->NDS;
    const s32 spent = cpu->RcBudget - cpu->RcLeft;
    const u64 now9 = nds.ARM9Timestamp + (spent > 0 ? (u32)spent : 0u);
    u32 extra = 0;
    if (!nds.SaveMathContextAt(ctx + 18, now9, extra))
        return 0u;

    const u32 origCpsr = cpu->CPSR;
    ctx[0] = origCpsr;
    ctx[1] = 1u;                 // saved r0 = 1 (returned when resumed via OS_LoadContext)
    ctx[2] = ctxAddr;            // saved r1 = ctxAddr
    ctx[3] = origCpsr;           // saved r2 = origCpsr
    memcpy(ctx + 4, &cpu->R[3], 12 * sizeof(u32)); // r3..r14
    ctx[16] = resumePc;          // pc+4 (0x020D2320 -> subs pc, lr, #4 lands at 0x020D231C bx lr)
    ctx[17] = cpu->R_SVC[0];     // sp_svc (exact since current mode is SYS)

    cpu->R[0] = 0u;
    cpu->R[1] = ctxAddr;
    cpu->R[2] = origCpsr;
    cpu->RcLeft -= (s32)(56u + extra);
    return 1u;
}

u32 rc_hle_c_os_load_context(ARMv5* cpu, u32 ctxAddr)
{
    if (cpu->NDS.ConsoleType != 0 || (ctxAddr & 3u) != 0u)
        return 0u;
    const u32 oldCpsr = cpu->CPSR;
    const u32 oldMode = oldCpsr & 0x1Fu;
    if (oldMode != 0x1Fu && oldMode != 0x12u && oldMode != 0x13u)
        return 0u;
    const u8* const raw = FastReadPtr(cpu, ctxAddr, 0x64u);
    if (!raw) return 0u;

    const u32* const ctx = reinterpret_cast<const u32*>(raw);
    const u32 newCpsr = ctx[0];
    const u32 newMode = newCpsr & 0x1Fu;
    if (newMode != 0x1Fu && newMode != 0x10u)
        return 0u;

    auto& nds = cpu->NDS;
    const s32 spent = cpu->RcBudget - cpu->RcLeft;
    const u64 now9 = nds.ARM9Timestamp + (spent > 0 ? (u32)spent : 0u);
    nds.RestoreMathContextAt(ctx + 18, now9);

    const u32 ctxPcPlus4 = ctx[16];
    const u32 newSpSvc = ctx[17];

    // Exact architectural sequence of 0x020D2338..0x020D2360:
    // Switch current mode -> SVC (0xD3), write SPSR_svc, sp_svc, lr_svc,
    // then switch SVC -> newCpsr (SYS/USR) and load user/sys R[0..14].
    const u32 svcCpsr = (oldCpsr & ~0x1Fu) | 0xD3u;
    cpu->CPSR = svcCpsr;
    cpu->UpdateMode(oldCpsr, svcCpsr);
    cpu->R_SVC[2] = newCpsr;
    cpu->R[13] = newSpSvc;
    cpu->R[14] = ctxPcPlus4;

    cpu->CPSR = newCpsr;
    cpu->UpdateMode(svcCpsr, newCpsr);
    memcpy(cpu->R, ctx + 1, 15 * sizeof(u32));

    u32 targetPc = ctxPcPlus4 - 4u;
    if (targetPc == (u32)(0x020D231C + (VITA_MAIN_SHIFT)) && (newCpsr & 0x20u) == 0u)
    {
        // Fast-forward through 0x020D231C (`bx lr`) directly to caller return address!
        const u32 lr = cpu->R[14];
        if (lr & 1u)
            cpu->CPSR |= 0x20u;
        targetPc = lr;
        cpu->RcLeft -= 60;
    }
    else
    {
        if (newCpsr & 0x20u)
            targetPc |= 1u;
        cpu->RcLeft -= 56;
    }
    return targetPc ? targetPc : 0u;
}

} // extern "C"
