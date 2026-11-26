#pragma once
#include "types.h"

namespace melonDS
{
class ARMv5;
enum class RcLoop { Copy16, Copy32, Send32, PollRAM, SpinWait, Fill16, Fill32, FillFast32B, CopyFast32B, Fill8Word, Copy8Word, Copy8Half, Copy8Unaligned };
bool RecompLoop(ARMv5* cpu, u32 pc, u32 end, RcLoop kind);
}
