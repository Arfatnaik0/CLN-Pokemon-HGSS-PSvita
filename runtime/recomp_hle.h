#pragma once
#include "types.h"

namespace melonDS { class ARMv5; }

// Native C++ HLE fast-paths for verified NitroSDK / NNS_G3D / EABI hot routines.
// Every function returns 0 to fall through cleanly to original recompiled code, or
// a non-zero guest target address (addr | thumb) to chain directly to.
extern "C" {
melonDS::u32 rc_hle_OS_EnableInterrupts(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_DisableInterrupts(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_RestoreInterrupts(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_DisableInterrupts_IrqAndFiq(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_RestoreInterrupts_IrqAndFiq(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_GetCpsrIrq(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_GetProcMode(melonDS::ARMv5* cpu);

melonDS::u32 rc_hle_CP_SaveContext(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_CP_RestoreContext(melonDS::ARMv5* cpu);

melonDS::u32 rc_hle_MI_CpuFill16(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuCopy16(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuFill32(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuCopy32(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_Send32(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuFillFast(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuCopyFast(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_Copy32B(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_Copy36B(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_Copy48B(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_Copy64B(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuFill8(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_MI_CpuCopy8(melonDS::ARMv5* cpu);

melonDS::u32 rc_hle_OS_WakeupThread(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_IrqHandler(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_OS_IrqHandler_ThreadSwitch(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_NNS_G3dGeBufferData_N(melonDS::ARMv5* cpu);
melonDS::u32 rc_hle_u32_div(melonDS::ARMv5* cpu);
}
