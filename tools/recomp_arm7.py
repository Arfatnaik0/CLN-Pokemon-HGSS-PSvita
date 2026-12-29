#!/usr/bin/env python3
"""Direct AOT ARMv5 -> ARMv7-A (.arm) native assembly recompiler for PS Vita (Track A).

Emits native Cortex-A9 ARMv7-A assembly (.S) where:
- Host r0..r7  = Guest R0..R7 (permanently live in registers!)
- Host r8      = RcLeft (live cycle budget counter)
- Host r9      = melonDS::ARMv5* cpu (R8..R14 at +64..+88, CPSR at +96)
- Host r10     = uint8_t* MainRAM (4 MB base 0x02000000)
- Host APSR    = live Guest CPSR[31:28] (N, Z, C, V)
- Inline 5-cycle MainRAM fastmem (sub + ror + cmp + bhs + ldr) & 6-cycle DTCM stack fastmem
- Back-edge & exit-only RcLeft checks (eliminates ~85% of slice checks)
- Direct 1-cycle same-section branches (zero switch/tbh, zero push/pop)
- Fast 18-cycle ASM indirect jump/return cache (rc_asm_indirect)
- Exact opcode-fingerprinted hooks for all 23 native C++ HLE routines (recomp_hle.cpp)
- Clean, 100%-exact fallback to ARMInterpreter (rc_asm_slow_op) for rare/system opcodes
"""
import argparse
import collections
import filecmp
import os
import re
import shutil
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import recomp
import recomp_inline

ARM_COND_LC = ['eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le']
INV_COND = {
    'eq': 'ne', 'ne': 'eq', 'cs': 'cc', 'cc': 'cs',
    'mi': 'pl', 'pl': 'mi', 'vs': 'vc', 'vc': 'vs',
    'hi': 'ls', 'ls': 'hi', 'ge': 'lt', 'lt': 'ge',
    'gt': 'le', 'le': 'gt',
}
ALU_OPS = ('and', 'eor', 'sub', 'rsb', 'add', 'adc', 'sbc', 'rsc',
           'tst', 'teq', 'cmp', 'cmn', 'orr', 'mov', 'bic', 'mvn')
TESTS_IDX = {8, 9, 10, 11}
MOV_IDX = {13, 15}
LOGICAL_IDX = {0, 1, 8, 9, 12, 13, 14, 15}
SHIFT_NAMES = ('lsl', 'lsr', 'asr', 'ror')
LOOP_ENUM = {
    'Copy16': 0, 'Copy32': 1, 'Send32': 2, 'PollRAM': 3, 'SpinWait': 4,
    'Fill16': 5, 'Fill32': 6, 'FillFast32B': 7, 'CopyFast32B': 8,
    'Fill8Word': 9, 'Copy8Word': 10, 'Copy8Half': 11, 'Copy8Unaligned': 12,
}
ASM_INLINE_HLES = {
    'rc_hle_OS_DisableInterrupts': 'rc_asm_hle_OS_DisableInterrupts',
    'rc_hle_OS_EnableInterrupts': 'rc_asm_hle_OS_EnableInterrupts',
    'rc_hle_OS_RestoreInterrupts': 'rc_asm_hle_OS_RestoreInterrupts',
    'rc_hle_OS_DisableInterrupts_IrqAndFiq': 'rc_asm_hle_OS_DisableInterrupts_IrqAndFiq',
    'rc_hle_OS_RestoreInterrupts_IrqAndFiq': 'rc_asm_hle_OS_RestoreInterrupts_IrqAndFiq',
    'rc_hle_OS_GetCpsrIrq': 'rc_asm_hle_OS_GetCpsrIrq',
    'rc_hle_OS_GetProcMode': 'rc_asm_hle_OS_GetProcMode',
    'rc_hle_u32_div': 'rc_asm_hle_u32_div',
    'rc_hle_MI_Copy32B': 'rc_asm_hle_MI_Copy32B',
    'rc_hle_MI_Copy36B': 'rc_asm_hle_MI_Copy36B',
    'rc_hle_MI_Copy48B': 'rc_asm_hle_MI_Copy48B',
    'rc_hle_MI_Copy64B': 'rc_asm_hle_MI_Copy64B',
    'rc_hle_MI_CpuFill16': 'rc_asm_hle_MI_CpuFill16',
    'rc_hle_MI_CpuCopy16': 'rc_asm_hle_MI_CpuCopy16',
    'rc_hle_MI_CpuFill32': 'rc_asm_hle_MI_CpuFill32',
    'rc_hle_MI_CpuCopy32': 'rc_asm_hle_MI_CpuCopy32',
    'rc_hle_MI_Send32': 'rc_asm_hle_MI_Send32',
    'rc_hle_MI_CpuFill8': 'rc_asm_hle_MI_CpuFill8',
    'rc_hle_MI_CpuCopy8': 'rc_asm_hle_MI_CpuCopy8',
    'rc_hle_MI_CpuFillFast': 'rc_asm_hle_MI_CpuFillFast',
    'rc_hle_MI_CpuCopyFast': 'rc_asm_hle_MI_CpuCopyFast',
    'rc_hle_OS_WakeupThread': 'rc_asm_hle_OS_WakeupThread',
    'rc_hle_NNS_G3dGeBufferData_N': 'rc_asm_hle_NNS_G3dGeBufferData_N',
}
# Pure-ASM inline HLEs whose callers/entries keep conservative NZCV liveness.
ASM_INLINE_HLES_KEEPF = {
    'rc_hle_OS_IrqHandler': 'rc_asm_hle_OS_IrqHandler',
    'rc_hle_OS_IrqHandler_ThreadSwitch': 'rc_asm_hle_OS_IrqHandler_ThreadSwitch',
    'rc_hle_CP_SaveContext': 'rc_asm_hle_CP_SaveContext',
    'rc_hle_CP_RestoreContext': 'rc_asm_hle_CP_RestoreContext',
}
# Track A Vita-only pure-ASM HLEs (ARM & Thumb, exact opcode-fingerprinted, HG == SS).
# Address-independent signatures (matched purely by instruction sequence, None = wildcard word):
# works automatically across HeartGold, SoulSilver, and future Gen 4 ports (Platinum)!
ARM7_SIG_HLE = {
    0xE1530002: [('rc_asm_hle_MI_CpuFill16_Loop', (0xBA000000, 0xEA000000, 0xE18100B3, 0xBA000000, 0xEA000000, 0xE2833002, 0xBAFFFFF7, 0xE12FFF1E))],
    0xE15C0002: [('rc_asm_hle_MI_CpuCopy16_Loop', (0xBA000000, 0xEA000000, 0xE19030BC, 0xBA000000, 0xEA000000, 0xE18130BC, 0xBA000000, 0xEA000000, 0xE28CC002, 0xBAFFFFF4, 0xE12FFF1E))],
    0xE151000C: [
        ('rc_asm_hle_MI_CpuFill32_Loop', (0xBA000000, 0xEA000000, 0xE8A10001, 0xBAFFFFFA, 0xE12FFF1E)),
        ('rc_asm_hle_MI_CpuCopy32_Loop', (0xBA000000, 0xEA000000, 0xE8B00004, 0xBA000000, 0xEA000000, 0xE8A10004, 0xBAFFFFF7, 0xE12FFF1E)),
    ],
    0xE92D40F8: [
        ('rc_asm_hle_NNS_G2dMtxConcat32', (0xE24DD018, 0xE5904004, 0xE5913008, 0xE1A0C002, 0xE0C56394)),
        ('rc_asm_hle_MIi_DmaSetParams', (0xE1A07000, 0xE1A06001, 0xE1A05002, 0xE1A04003, None, 0xE3A0100C, 0xE0020197, 0xE28210B0, 0xE2822301, 0xE58260B0, 0xE2811301, 0xE5815004, 0xE5814008, None, 0xE8BD80F8)),
        ('rc_asm_hle_MIi_DmaSetParams_wait', (0xE1A07000, 0xE1A06001, 0xE1A05002, 0xE1A04003, None, 0xE3A0100C, 0xE0020197, 0xE28210B0, 0xE2822301, 0xE58260B0, 0xE2813301, 0xE5835004, 0xE59F202C, 0xE5834008)),
    ],
    0xE020C001: [('rc_asm_hle_s32_div', (0xE20CC102, 0xE3500000, 0xB2600000, 0xB28CC001, 0xE3510000))],
    0xE1500001: [('rc_asm_hle_u32_div', (0x31A01000, 0x33A00000, 0x312FFF1E, 0xE3A0201C))],
    0xE92D58F0: [
        ('rc_asm_hle_uldiv', (0xE3A04000, 0xEA000001, 0xE92D58F0, 0xE3A04001, 0xE1935002, 0x1A000001)),
        ('rc_asm_hle_ulmod', (0xE3A04001, 0xE1935002, 0x1A000001, 0xE8BD58F0, 0xE12FFF1E, 0xE1915003)),
    ],
    0xE92D500F: [('rc_asm_hle_BIOS_IrqHandler', (0xEE190F11, 0xE3C000FF, 0xE2800901, 0xE1A0E00F, 0xE510F004))],
    # Pass 29: address-independent NitroSDK IRQ mask + LZ8 decompression HLEs (HG == SS == Platinum)
    0xE59F3024: [('rc_asm_hle_OS_EnableIrqMask', (0xE3A01000, 0xE1D320B0, 0xE1C310B0, 0xE5931008, 0xE1810000, 0xE5830008, 0xE1D300B0, 0xE1A00001, 0xE1C320B0, 0xE12FFF1E, 0x04000208))],
    0xE59FC024: [('rc_asm_hle_OS_DisableIrqMask', (0xE3A02000, 0xE1DC30B0, 0xE1E01000, 0xE1CC20B0, 0xE59C0008, 0xE0001001, 0xE58C1008, 0xE1DC10B0, 0xE1CC30B0, 0xE12FFF1E, 0x04000208))],
    0xE59F3020: [('rc_asm_hle_OS_ResetRequestIrqMask', (0xE3A01000, 0xE1D320B0, 0xE1C310B0, 0xE593100C, 0xE583000C, 0xE1D300B0, 0xE1A00001, 0xE1C320B0, 0xE12FFF1E, 0x04000208))],
    0xE92D40F0: [('rc_asm_hle_MI_UncompressLZ8', (0xE4905004, 0xE1A02425, 0xE3A07000, 0xE315000F, 0x1A000000, 0xEA000000, 0xE3A07001, 0xE3520000, 0xDA000033, 0xE4D0E001, 0xE3A04008))],
}
# Address-pinned pure-ASM HLEs that reference game-specific static RAM globals:
ARM7_ADDR_HLE = {
    (0x020D1004, 0xE92D43F8): ('rc_asm_hle_OS_SetIrqFunction', (0xE3A08000, 0xE3A0200C, 0xE59F406C, 0xE59F606C)),
    (0x020D108C, 0xE59F207C): ('rc_asm_hle_OS_GetIrqFunction', (0xE3A01000, 0xE3100001, 0x0A000015, 0xE3510008)),
    (0x020D45A0, 0xE92D4038): ('rc_asm_hle_GXi_DmaCopy32Async_ISR', (0xE59F0090, 0xE590500C, 0xE3550000, 0x08BD8038, 0xE59F0080, 0xE3550F76, 0xE590100C, 0x23A05F76)),
    (0x020D44A8, 0xE92D4010): ('rc_asm_hle_MI_SendGXCommandAsync', (0xE1A04000, 0xE3520000, 0x1A000004, 0xE3530000, 0x08BD8010, 0xE59D0008, 0xE12FFF33, 0xE8BD8010, 0xE59F00C0)),
    (0x020D46AC, 0xE92D4070): ('rc_asm_hle_MI_SendGXCommandAsync', (0xE1B04002, 0xE1A06000, 0xE1A05001, 0x1A000004, 0xE3530000, 0x08BD8070, 0xE59D0010, 0xE12FFF33, 0xE8BD8070, 0xE59F007C)),
    (0x020D22D8, 0xE92D4001): ('rc_asm_hle_OS_SaveContext', (0xE2800048, 0xE59F1038, 0xE12FFF31, 0xE8BD4001, 0xE2801000, 0xE10F2000, 0xE4812004, 0xE3A000D3, 0xE121F000, 0xE581D040, 0xE121F002)),
    (0x020D2324, 0xE92D4001): ('rc_asm_hle_OS_LoadContext', (0xE2800048, 0xE59F1030, 0xE12FFF31, 0xE8BD4001, 0xE10F1000, 0xE3C1101F, 0xE38110D3, 0xE121F001, 0xE4901004, 0xE16FF001, 0xE590D040)),
}
ARM7_ADDR_HLE_PT = {
    (0x020C144C, 0xE92D43F8): ('rc_asm_hle_OS_SetIrqFunction', (0xE3A08000, 0xE3A0200C, 0xE59F406C, 0xE59F606C)),
    (0x020C14D4, 0xE59F207C): ('rc_asm_hle_OS_GetIrqFunction', (0xE3A01000, 0xE3100001, 0x0A000015, 0xE3510008)),
    (0x020C4900, 0xE92D4038): ('rc_asm_hle_GXi_DmaCopy32Async_ISR', (0xE59F0090, 0xE590500C, 0xE3550000, 0x08BD8038, 0xE59F0080, 0xE3550F76, 0xE590100C, 0x23A05F76)),
    (0x020C4808, 0xE92D4010): ('rc_asm_hle_MI_SendGXCommandAsync', (0xE1A04000, 0xE3520000, 0x1A000004, 0xE3530000, 0x08BD8010, 0xE59D0008, 0xE12FFF33, 0xE8BD8010, 0xE59F00C0)),
    (0x020C4A0C, 0xE92D4070): ('rc_asm_hle_MI_SendGXCommandAsync', (0xE1B04002, 0xE1A06000, 0xE1A05001, 0x1A000004, 0xE3530000, 0x08BD8070, 0xE59D0010, 0xE12FFF33, 0xE8BD8070, 0xE59F007C)),
    (0x020C2698, 0xE92D4001): ('rc_asm_hle_OS_SaveContext', (0xE2800048, 0xE59F1038, 0xE12FFF31, 0xE8BD4001, 0xE2801000, 0xE10F2000, 0xE4812004, 0xE3A000D3, 0xE121F000, 0xE581D040, 0xE121F002)),
    (0x020C26E4, 0xE92D4001): ('rc_asm_hle_OS_LoadContext', (0xE2800048, 0xE59F1030, 0xE12FFF31, 0xE8BD4001, 0xE10F1000, 0xE3C1101F, 0xE38110D3, 0xE121F001, 0xE4901004, 0xE16FF001, 0xE590D040)),
}
# ASM HLEs that read/preserve live APSR NZCV on entry (do not wipe entry liveness in flag analysis):
ASM_EXTRA_KEEPF = {
    'rc_asm_hle_OS_SaveContext',
    'rc_asm_hle_OS_LoadContext',
}
THUMB_SIG_HLE = {
    0xB418: [
        ('rc_asm_hle_CalcMonChecksum', (0x2300, 0x1C1C, 0x2900, 0xD905, 0x7802, 0x1C64, 0x1C40, 0x189B, 0x428C, 0xD3F9, 0x1C18, 0xBC18, 0x4770)),
        ('rc_asm_hle_Sum16', (0x2300, 0x1C1A, 0x084C, 0xD007, 0x8801, 0x1C52, 0x1C80, 0x1859, 0x0409, 0x0C0B, 0x42A2, 0xD3F7, 0x1C18, 0xBC18, 0x4770)),
    ],
    0xB40F: [('rc_asm_hle_CryptMonData', (0xB5F8, 0x1C05, 0x2400, 0x084E, 0xD00A, 0xAF08, 0x1C38, 0xF000, 0xF810, 0x8829))],
    # Verify exact LCRNG polynomial literals 0x41C64E6D and 0x00006073 as well as code body!
    0x6802: [('rc_asm_hle_LCRNG_Next', (0x4905, 0x1C13, 0x434B, 0x4904, 0x1859, 0x6001, 0x0C08, 0x0400, 0x0C00, 0x4770, 0x46C0, 0x4E6D, 0x41C6, 0x6073, 0x0000))],
}


def arm7_extra_hle_match(img, off, opc, a, main_shift=0):
    # Never apply runtime ASM HLEs inside NitroStartUp / CRT0 bootstrap (< 0x02004000):
    # that code runs before decompression, and partial-slice MI_Cpu* HLEs exit to main SDK PCs.
    if 0x02000000 <= a < 0x02004000:
        return None
    addr_tbl = ARM7_ADDR_HLE_PT if recomp.HLE_GAME == 'platinum' else ARM7_ADDR_HLE
    entry = addr_tbl.get((a - main_shift, opc))
    if entry:
        name, follow = entry
        need = (len(follow) + 1) * 4
        if off + need <= len(img):
            if all(exp is None or struct.unpack_from('<I', img, off + (j + 1) * 4)[0] == exp for j, exp in enumerate(follow)):
                return name
    cands = ARM7_SIG_HLE.get(opc)
    if cands:
        for name, follow in cands:
            need = (len(follow) + 1) * 4
            if off + need <= len(img):
                if all(exp is None or struct.unpack_from('<I', img, off + (j + 1) * 4)[0] == exp for j, exp in enumerate(follow)):
                    return name
    return None


def thumb_asm_hle_match(img, off, opc, a):
    if 0x02000000 <= a < 0x02004000:
        return None
    cands = THUMB_SIG_HLE.get(opc)
    if not cands:
        return None
    for name, follow in cands:
        need = (len(follow) + 1) * 2
        if off + need <= len(img):
            if all(exp is None or struct.unpack_from('<H', img, off + (j + 1) * 2)[0] == exp for j, exp in enumerate(follow)):
                return name
    return None
# C++ HLEs that follow AAPCS (never read NZCV on entry, callers never read NZCV on return).
# Excludes CP_SaveContext/CP_RestoreContext (assembly context-switch callers) & OS_IrqHandler*.
NOF_CPP_HLES = set()

OFF_REGS = 32
OFF_R13 = 84
OFF_R14 = 88
OFF_CPSR = 96
OFF_RC_DIRECT_FN = 240
OFF_ITCM = 292


def mangle_chunk(fn):
    return f'_Z{len(fn)}{fn}PN7melonDS5ARMv5Ej'


def mangle_interp(handler):
    return f'_ZN7melonDS14ARMInterpreter{len(handler)}{handler}EPNS_3ARME'


def encode_arm_imm(val):
    """Return an ARM imm8+rot string if val is directly encodable, else None."""
    val &= 0xFFFFFFFF
    for rot in range(0, 32, 2):
        # val == imm8 ROR rot  <=>  imm8 == val ROL rot
        imm8 = ((val << rot) | (val >> (32 - rot))) & 0xFFFFFFFF if rot else val
        if imm8 <= 0xFF:
            return f'#0x{val:X}'
    return None


def emit_mov_imm(out, reg, val):
    val &= 0xFFFFFFFF
    if encode_arm_imm(val) is not None:
        out.append(f'    mov     {reg}, #0x{val:X}')
    elif encode_arm_imm(~val & 0xFFFFFFFF) is not None:
        out.append(f'    mvn     {reg}, #0x{(~val & 0xFFFFFFFF):X}')
    elif val <= 0xFFFF:
        out.append(f'    movw    {reg}, #0x{val:X}')
    else:
        out.append(f'    movw    {reg}, #0x{val & 0xFFFF:X}')
        out.append(f'    movt    {reg}, #0x{(val >> 16) & 0xFFFF:X}')


def emit_sub_r8(out, cost):
    """Subtract cycle cost from r8 without clobbering APSR."""
    if cost <= 0:
        return
    if encode_arm_imm(cost) is not None:
        out.append(f'    sub     r8, r8, #{cost}')
    else:
        while cost > 0:
            c = min(cost, 255)
            out.append(f'    sub     r8, r8, #{c}')
            cost -= c


def emit_load_reg(out, reg, scratch, pc_val):
    if reg < 8:
        return f'r{reg}'
    if reg < 15:
        out.append(f'    ldr     {scratch}, [r9, #{OFF_REGS + reg * 4}]')
        return scratch
    emit_mov_imm(out, scratch, pc_val)
    return scratch


def emit_store_reg(out, reg, src):
    if reg < 8:
        if src != f'r{reg}':
            out.append(f'    mov     r{reg}, {src}')
    elif reg < 15:
        out.append(f'    str     {src}, [r9, #{OFF_REGS + reg * 4}]')


def compute_global_flag_liveness(sections, arm_tbl, thumb_tbl, main_shift=0):
    """Exact global 4-bit (N,Z,C,V) inter-procedural flag liveness across all sections.
    Returns (entry_live, ret_live):
      - entry_live[(thumb, addr)] = bitwise OR across all sections defining (thumb, addr)
        of the NZCV flags that may be read starting there before being killed.
      - ret_live[sec_index][(thumb, addr)] = NZCV flags that may be read by a caller after
        a RET reached from (sec_index, thumb, addr).
    """
    FL_NONE = recomp_inline.FL_NONE
    FL_NZCV = recomp_inline.FL_NZCV
    COND_READS = recomp_inline.COND_READS

    sec_nodes = []
    all_bl = []  # (sec_idx, ctgt_key, ret_key)

    for sec in sections:
        img = sec.image
        base = sec.base
        nodes = {}
        for r_start, r_end, thumb in sec.ranges:
            a = r_start
            while a < r_end:
                off = a - base
                if thumb:
                    opc = struct.unpack_from('<H', img, off)[0]
                    h = thumb_tbl[(opc >> 6) & 0x3FF]
                    if h == 'T_BL_LONG_1' and a + 2 < r_end:
                        opc2 = struct.unpack_from('<H', img, off + 2)[0]
                        if thumb_tbl[(opc2 >> 6) & 0x3FF] == 'T_BL_LONG_2' and ((opc2 & (1 << 12)) or not (opc2 & 1)):
                            off1 = (((opc & 0x7FF) ^ 0x400) - 0x400) << 12
                            tgt = ((a + 4 + off1) + ((opc2 & 0x7FF) << 1)) & 0xFFFFFFFF
                            tt = bool(opc2 & (1 << 12))
                            if not tt:
                                tgt &= ~3
                            ret_k = (True, (a + 4) & 0xFFFFFFFF)
                            all_bl.append((sec.index, (tt, tgt), ret_k))
                            nodes[(True, a)] = (FL_NONE, FL_NONE, (), (tt, tgt), ret_k, 'CALL')
                            a += 4
                            continue
                    if h == 'T_BCOND':
                        cc = ARM_COND_LC[(opc >> 8) & 0xF].upper()
                        tgt = (a + 4 + (recomp.sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF
                        nodes[(True, a)] = (COND_READS[cc], FL_NONE, ((True, tgt), (True, (a + 2) & 0xFFFFFFFF)), None, None, 'BR')
                    elif h == 'T_B':
                        tgt = (a + 4 + (recomp.sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
                        nodes[(True, a)] = (FL_NONE, FL_NONE, ((True, tgt),), None, None, 'BR')
                    elif h == 'T_BX':
                        rm = (opc >> 3) & 0xF
                        nodes[(True, a)] = (FL_NONE, FL_NONE, (), None, None, 'RET' if rm == 14 else 'IND')
                    elif h == 'T_BLX_REG':
                        nodes[(True, a)] = (FL_NONE, FL_NONE, (), None, (True, (a + 2) & 0xFFFFFFFF), 'ICALL')
                    elif h == 'T_POP' and (opc & 0x100):
                        nodes[(True, a)] = (FL_NONE, FL_NONE, (), None, None, 'RET')
                    elif h in ('T_MOV_HIREG', 'T_ADD_HIREG') and ((opc & 7) | ((opc >> 4) & 8)) == 15:
                        nodes[(True, a)] = (FL_NONE, FL_NONE, (), None, None, 'IND')
                    elif h == 'T_BL_LONG_1':
                        nodes[(True, a)] = (FL_NONE, FL_NONE, ((True, (a + 2) & 0xFFFFFFFF),), None, None, 'SEQ')
                    elif h == 'T_BL_LONG_2':
                        nodes[(True, a)] = (FL_NONE, FL_NONE, (), None, (True, (a + 2) & 0xFFFFFFFF), 'IND')
                    elif h in ('T_SVC', 'T_UNK', 'T_BKPT'):
                        nodes[(True, a)] = (FL_NZCV, FL_NONE, (), None, None, 'SLOW')
                    else:
                        r, k = recomp_inline.thumb_flag_info(h, opc)
                        nodes[(True, a)] = (r, k, ((True, (a + 2) & 0xFFFFFFFF),), None, None, 'SEQ')
                    a += 2
                else:
                    opc = struct.unpack_from('<I', img, off)[0]
                    cond = opc >> 28
                    if cond == 0xF:
                        if (opc & 0xFE000000) == 0xFA000000:
                            off24 = (recomp.sext(opc & 0xFFFFFF, 24) << 2) + (2 if (opc & 0x01000000) else 0)
                            tgt = (a + 8 + off24) & 0xFFFFFFFF
                            ret_k = (False, (a + 4) & 0xFFFFFFFF)
                            all_bl.append((sec.index, (True, tgt), ret_k))
                            nodes[(False, a)] = (FL_NONE, FL_NONE, (), (True, tgt), ret_k, 'CALL')
                        else:
                            nodes[(False, a)] = (FL_NZCV, FL_NONE, (), None, None, 'SLOW')
                        a += 4
                        continue
                    h = arm_tbl[((opc >> 4) & 0xF) | ((opc >> 16) & 0xFF0)]
                    if h == 'A_MOV_REG_LSL_IMM_DBG' and opc != 0xE1A0C00C:
                        h = 'A_MOV_REG_LSL_IMM'
                    cc = None if cond == 0xE else ARM_COND_LC[cond].upper()
                    cr = COND_READS[cc] if cc else FL_NONE
                    nxt = (False, (a + 4) & 0xFFFFFFFF)
                    if h == 'A_B':
                        tgt = (a + 8 + (recomp.sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
                        succs = ((False, tgt), nxt) if cc else ((False, tgt),)
                        nodes[(False, a)] = (cr, FL_NONE, succs, None, None, 'BR')
                    elif h == 'A_BL':
                        tgt = (a + 8 + (recomp.sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
                        all_bl.append((sec.index, (False, tgt), nxt))
                        succs = (nxt,) if cc else ()
                        nodes[(False, a)] = (cr, FL_NONE, succs, (False, tgt), nxt, 'CALL')
                    elif h == 'A_BX':
                        rm = opc & 0xF
                        succs = (nxt,) if cc else ()
                        nodes[(False, a)] = (cr, FL_NONE, succs, None, None, 'RET' if rm == 14 else 'IND')
                    elif h == 'A_BLX_REG':
                        succs = (nxt,) if cc else ()
                        nodes[(False, a)] = (cr, FL_NONE, succs, None, nxt, 'ICALL')
                    elif h == 'A_LDM' and (opc & (1 << 15)):
                        succs = (nxt,) if cc else ()
                        kind = 'SLOW' if (opc & (1 << 22)) else 'RET'
                        nodes[(False, a)] = (FL_NZCV if kind == 'SLOW' else cr, FL_NONE, succs, None, None, kind)
                    elif h == 'A_MRS':
                        r = FL_NZCV if not (opc & (1 << 22)) else FL_NONE
                        nodes[(False, a)] = (r | cr, FL_NONE, (nxt,), None, None, 'SEQ')
                    elif h in ('A_MSR_REG', 'A_MSR_IMM'):
                        k = FL_NZCV if ((opc & (1 << 19)) and not (opc & (1 << 22)) and not cc) else FL_NONE
                        nodes[(False, a)] = (cr, k, (nxt,), None, None, 'SEQ')
                    elif recomp_inline.ARM_ALU.match(h) and ((opc >> 12) & 0xF) == 15 and ((opc >> 21) & 0xF) not in TESTS_IDX:
                        succs = (nxt,) if cc else ()
                        if opc & (1 << 20):
                            nodes[(False, a)] = (FL_NZCV, FL_NONE, succs, None, None, 'SLOW')
                        else:
                            nodes[(False, a)] = (cr, FL_NONE, succs, None, None, 'IND')
                    elif (recomp_inline.ARM_MEM.match(h) or recomp_inline.ARM_MEM_REG.match(h) or recomp_inline.ARM_HD.match(h)) and 'LDR' in h and ((opc >> 12) & 0xF) == 15:
                        succs = (nxt,) if cc else ()
                        nodes[(False, a)] = (cr, FL_NONE, succs, None, None, 'IND')
                    else:
                        r, k = recomp_inline.arm_flag_info(h, opc)
                        if cc:
                            nodes[(False, a)] = (r | cr, FL_NONE, (nxt,), None, None, 'SEQ')
                        else:
                            nodes[(False, a)] = (r, k, (nxt,), None, None, 'SEQ')
                    a += 4
        sec_nodes.append(nodes)

    key_secs = collections.defaultdict(list)
    for si, nodes in enumerate(sec_nodes):
        for k in nodes:
            key_secs[k].append(si)

    live_in = [{k: FL_NONE for k in nodes} for nodes in sec_nodes]
    entry_live = {k: FL_NONE for k in key_secs}
    ret_live = [{k: FL_NONE for k in nodes} for nodes in sec_nodes]

    # Paranoid safety seed: preserve NZCV on RET for ITCM, bios9, and CP_SaveContext/CP_RestoreContext
    # (which OS_SaveContext/OS_LoadContext call via BLX r1 right before MRS r2, cpsr!).
    cp_ctx_addrs = ((0x020C99FC + main_shift, 0x020C9A3C + main_shift)
                    if recomp.HLE_GAME == 'platinum'
                    else (0x020D9BF4 + main_shift, 0x020D9C34 + main_shift))
    for si, nodes in enumerate(sec_nodes):
        is_sys_sec = (sections[si].base < 0x02000000 or sections[si].base >= 0xFFFF0000)
        for k in nodes:
            if is_sys_sec or (si == 0 and k[1] in cp_ctx_addrs):
                ret_live[si][k] = FL_NZCV

    # Our pure-ASM and AAPCS C++ HLEs never read NZCV at entry and callers never read
    # NZCV after returning; clear their entry 'reads' so callers don't spuriously preserve NZCV!
    for sec in sections:
        if sec.base >= 0xFFFF0000:
            continue
        nodes = sec_nodes[sec.index]
        img, base = sec.image, sec.base
        for r_start, r_end, thumb in sec.ranges:
            if thumb:
                for a in range(r_start, r_end, 2):
                    off = a - base
                    opc = struct.unpack_from('<H', img, off)[0]
                    hfn = thumb_asm_hle_match(img, off, opc, a)
                    if hfn and (True, a) in nodes:
                        nodes[(True, a)] = (FL_NONE, FL_NZCV, (), None, None, 'RET')
                continue
            for a in range(r_start, r_end, 4):
                off = a - base
                opc = struct.unpack_from('<I', img, off)[0]
                hfn = recomp.hle_match(img, off, opc, a, main_shift) or arm7_extra_hle_match(img, off, opc, a, main_shift)
                if (hfn in ASM_INLINE_HLES or hfn in NOF_CPP_HLES or (hfn and hfn.startswith('rc_asm_hle_') and hfn not in ASM_EXTRA_KEEPF)) and (False, a) in nodes:
                    r, kill, succs, ctgt, ret_k, kind = nodes[(False, a)]
                    nodes[(False, a)] = (FL_NONE, FL_NZCV, (), None, None, 'RET')

    # Iterate backward entry-liveness & forward return-liveness to global fixed point
    for _ in range(30):
        changed = False
        for si, nodes in enumerate(sec_nodes):
            li_map = live_in[si]
            rl_map = ret_live[si]
            for k, (r, kill, succs, ctgt, ret_k, kind) in nodes.items():
                lo = FL_NONE
                if kind == 'RET':
                    lo = rl_map[k]
                    for s in succs:
                        lo |= li_map[s] if s in li_map else entry_live.get(s, FL_NZCV)
                elif kind == 'ICALL':
                    if sections[si].base < 0x02000000 or sections[si].base >= 0xFFFF0000:
                        lo = FL_NZCV
                    else:
                        lo = li_map[ret_k] if ret_k in li_map else entry_live.get(ret_k, FL_NZCV)
                        for s in succs:
                            lo |= li_map[s] if s in li_map else entry_live.get(s, FL_NZCV)
                elif kind in ('IND', 'SLOW'):
                    lo = FL_NZCV
                elif kind == 'CALL':
                    lo = entry_live.get(ctgt, FL_NZCV)
                    for s in succs:
                        lo |= li_map[s] if s in li_map else entry_live.get(s, FL_NZCV)
                else:
                    for s in succs:
                        lo |= li_map[s] if s in li_map else entry_live.get(s, FL_NZCV)
                nli = r | (lo & ~kill)
                if nli != li_map[k]:
                    li_map[k] = nli
                    changed = True
                    if (entry_live[k] | nli) != entry_live[k]:
                        entry_live[k] |= nli

        # Propagate flag-reading direct BL return sites into callee ret_live
        for si, ctgt, ret_k in all_bl:
            # Skip encrypted dsProtect boot stub (0x02000000..0x02000800) and noreturn literal pools
            if si == 0 and ret_k[1] < 0x02000800:
                continue
            if ret_k not in sec_nodes[si]:
                continue
            rf = live_in[si][ret_k]
            if rf:
                for csi in key_secs.get(ctgt, ()):
                    if (ret_live[csi][ctgt] | rf) != ret_live[csi][ctgt]:
                        ret_live[csi][ctgt] |= rf
                        changed = True

        # Propagate ret_live forward along intraprocedural control flow & cross-section tail branches
        for si, nodes in enumerate(sec_nodes):
            rl_map = ret_live[si]
            for k, (r, kill, succs, ctgt, ret_k, kind) in nodes.items():
                rl = rl_map[k]
                if not rl:
                    continue
                if kind in ('SEQ', 'BR'):
                    for s in succs:
                        if s in rl_map:
                            if (rl_map[s] | rl) != rl_map[s]:
                                rl_map[s] |= rl
                                changed = True
                        else:
                            for csi in key_secs.get(s, ()):
                                if (ret_live[csi][s] | rl) != ret_live[csi][s]:
                                    ret_live[csi][s] |= rl
                                    changed = True
                elif kind in ('CALL', 'ICALL'):
                    if ret_k in rl_map and (rl_map[ret_k] | rl) != rl_map[ret_k]:
                        rl_map[ret_k] |= rl
                        changed = True

        if not changed:
            break

    return entry_live, ret_live


def compute_flag_liveness(insns, local, thumb, cend, entry_live, ret_live_sec, is_sys_sec=False):
    """Exact per-chunk 4-bit NZCV liveness using precomputed inter-procedural summaries.
    Returns (live_out, taken_live) where:
      - live_out[i]   = NZCV bits live after instruction i (on fallthrough or taken path).
      - taken_live[i] = NZCV bits live specifically at the branch/call/return target of insn i.
    """
    n = len(insns)
    FL_NONE = recomp_inline.FL_NONE
    FL_NZCV = recomp_inline.FL_NZCV
    COND_READS = recomp_inline.COND_READS
    flag_info = recomp_inline.thumb_flag_info if thumb else recomp_inline.arm_flag_info

    reads = [FL_NZCV] * n
    kills = [FL_NONE] * n
    succs = [[] for _ in range(n)]
    taken_live = [FL_NZCV] * n

    for i, ins in enumerate(insns):
        a, opc, handler, kind, cond_cc, tgt = ins['a'], ins['opc'], ins['handler'], ins['kind'], ins['cond_cc'], ins['tgt']

        # Determine exact target flag demand for branch/call/return instructions
        t_live = FL_NZCV
        if kind == 'T_BL_FUSED':
            t_live = entry_live.get((ins['tgt_thumb'], tgt), FL_NZCV)
        elif handler == 'A_BL':
            btgt = (a + 8 + (recomp.sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
            t_live = entry_live.get((False, btgt), FL_NZCV)
        elif not thumb and (opc >> 28) == 0xF and (opc & 0xFE000000) == 0xFA000000:
            off24 = (recomp.sext(opc & 0xFFFFFF, 24) << 2) + (2 if (opc & 0x01000000) else 0)
            btgt = (a + 8 + off24) & 0xFFFFFFFF
            t_live = entry_live.get((True, btgt), FL_NZCV)
        elif kind == 'JUMP' and handler in ('A_B', 'T_B', 'T_BCOND') and tgt is not None:
            t_live = entry_live.get((thumb, tgt), FL_NZCV)
        elif (handler == 'T_POP' and (opc & 0x100)) or (handler == 'T_BX' and ((opc >> 3) & 0xF) == 14) or \
             (handler == 'A_BX' and (opc & 0xF) == 14) or (handler == 'A_LDM' and (opc & (1 << 15)) and not (opc & (1 << 22))):
            t_live = ret_live_sec.get((thumb, a), FL_NZCV)
        elif handler in ('A_BLX_REG', 'T_BLX_REG') and not is_sys_sec:
            ret_addr = (a + (2 if thumb else 4)) & 0xFFFFFFFF
            t_live = entry_live.get((thumb, ret_addr), FL_NZCV)
        taken_live[i] = t_live

        # Successors within this chunk
        is_user_ldm_stm = (
            handler in ('A_STM', 'A_LDM') and bool(opc & (1 << 22)) and
            not (opc & (1 << 15)) and (not (opc & (1 << 21)) or ((opc >> 16) & 0xF) < 8)
        )
        is_inline_sys_fallthrough = (
            kind == 'SLOW' and (
                (handler == 'A_MRS' and ((opc >> 12) & 0xF) != 15) or
                is_user_ldm_stm or
                (handler in ('A_MRC', 'A_MCR') and ((opc >> 8) & 0xF) == 15 and ((opc >> 12) & 0xF) != 15) or
                (handler in ('A_MSR_REG', 'A_MSR_IMM'))
            )
        )
        if kind == 'B_LOCAL':
            succs[i] = [local[tgt]]
        elif kind == 'BCOND_LOCAL':
            s = [local[tgt]]
            if i + 1 < n:
                s.append(i + 1)
            succs[i] = s
        elif is_inline_sys_fallthrough or (kind == 'JUMP' and handler == 'T_BL_LONG_1'):
            if i + 1 < n:
                succs[i] = [i + 1]
        elif kind == 'T_BL_FUSED' and ins.get('inline_leaf'):
            if i + 2 < n:
                succs[i] = [i + 2]
        elif kind in ('JUMP', 'T_BL_FUSED', 'SLOW'):
            if cond_cc is not None and i + 1 < n:
                succs[i] = [i + 1]
            else:
                succs[i] = []
        else:
            if i + 1 < n:
                succs[i] = [i + 1]

        # Per-instruction reads & kills
        is_nof_hle = bool(ins['hle_fn']) and (
            ins['hle_fn'] in ASM_INLINE_HLES or
            ins['hle_fn'] in NOF_CPP_HLES or
            ins['hle_fn'].startswith('rc_asm_hle_')
        )
        if ins['loop_sc'] or ins['skipcard'] or (ins['hle_fn'] and not is_nof_hle):
            reads[i] = FL_NZCV
            kills[i] = FL_NONE
        elif is_nof_hle:
            reads[i] = FL_NONE
            kills[i] = FL_NONE
        elif kind == 'B_LOCAL':
            reads[i] = FL_NONE
            kills[i] = FL_NONE
        elif kind == 'BCOND_LOCAL':
            reads[i] = COND_READS[cond_cc.upper()]
            kills[i] = FL_NONE
        elif kind == 'T_BL_FUSED':
            reads[i] = FL_NONE
            leaf = ins.get('inline_leaf')
            if leaf and leaf[0] == 'ADD_R0_IMM':
                kills[i] = FL_NZCV
            elif leaf and leaf[0] in ('MOV_R0_IMM', 'LDR_AND', 'SETBITS', 'CLRBITS'):
                kills[i] = recomp_inline.FL_N | recomp_inline.FL_Z
            else:
                kills[i] = FL_NONE
        elif kind == 'JUMP':
            reads[i] = COND_READS[cond_cc.upper()] if cond_cc else FL_NONE
            kills[i] = FL_NONE
        elif kind == 'SLOW':
            if handler == 'A_MRS' and (opc & (1 << 22)):
                reads[i] = COND_READS[cond_cc.upper()] if cond_cc else FL_NONE
                kills[i] = FL_NONE
            elif is_user_ldm_stm:
                reads[i] = COND_READS[cond_cc.upper()] if cond_cc else FL_NONE
                kills[i] = FL_NONE
            else:
                reads[i] = FL_NZCV
                kills[i] = FL_NONE
        elif kind == 'MEM':
            reads[i] = COND_READS[cond_cc.upper()] if cond_cc else FL_NONE
            kills[i] = FL_NONE
        else:
            r, k = flag_info(handler, opc) if handler else (FL_NONE, FL_NONE)
            if cond_cc is not None:
                reads[i] = r | COND_READS[cond_cc.upper()]
                kills[i] = FL_NONE
            else:
                reads[i] = r
                kills[i] = k

    falloff_live = entry_live.get((thumb, cend), FL_NZCV)
    live_in = [FL_NONE] * n
    live_out = [FL_NONE] * n
    for _ in range(16):
        changed = False
        for i in range(n - 1, -1, -1):
            ins = insns[i]
            kind = ins['kind']
            h, opc = ins['handler'], ins['opc']
            if kind == 'JUMP' and h == 'T_BL_LONG_1':
                lo = falloff_live if not succs[i] else live_in[succs[i][0]]
            elif kind == 'T_BL_FUSED' and ins.get('inline_leaf'):
                lo = falloff_live if not succs[i] else live_in[succs[i][0]]
            elif kind in ('JUMP', 'T_BL_FUSED'):
                lo = taken_live[i]
                for s in succs[i]:
                    lo |= live_in[s]
            elif kind == 'SLOW':
                if (h == 'A_MRS' and ((opc >> 12) & 0xF) != 15) or \
                   (h in ('A_STM', 'A_LDM') and (opc & (1 << 22)) and not (opc & (1 << 15)) and (not (opc & (1 << 21)) or ((opc >> 16) & 0xF) < 8)) or \
                   (h in ('A_MRC', 'A_MCR') and ((opc >> 8) & 0xF) == 15 and ((opc >> 12) & 0xF) != 15) or \
                   (h in ('A_MSR_REG', 'A_MSR_IMM')):
                    lo = falloff_live if not succs[i] else FL_NONE
                    for s in succs[i]:
                        lo |= live_in[s]
                else:
                    lo = FL_NZCV
            elif not succs[i]:
                lo = falloff_live
            else:
                lo = FL_NONE
                for s in succs[i]:
                    lo |= live_in[s]
            li = reads[i] | (lo & ~kills[i])
            if lo != live_out[i] or li != live_in[i]:
                live_out[i] = lo
                live_in[i] = li
                changed = True
        if not changed:
            break
    return live_out, taken_live, falloff_live


HOT_DIRECT_CALLERS = {0, 1, 2, 3, 4, 12, 14, 27, 29, 60, 97}
DIRECT_OVERLAYS = {"field", "OVY_1", "OVY_2", "OVY_12", "OVY_27", "pokegear"}
DIRECT_OVERLAYS_PT = {"OVY_5", "OVY_6", "OVY_7", "OVY_12", "OVY_14", "OVY_16", "OVY_19", "OVY_21", "OVY_77", "OVY_84"}


def scan_tiny_thumb_leaves(main_sec, probed_main):
    """Find ultra-hot 2-to-5-insn pure leaf Thumb helpers in permanent main RAM
    (getters/setters/bitmask ops ending in bx lr) safe to inline at BL call sites."""
    leaves = {}
    img = main_sec.image
    base = main_sec.base
    sys_sdk_min = 0x020C0000 if recomp.HLE_GAME == 'platinum' else 0x020D0000
    for r_start, r_end, th in main_sec.ranges:
        if not th:
            continue
        a = max(r_start, 0x02004000)
        while a + 4 <= r_end:
            if a not in probed_main:
                off = a - base
                h0 = struct.unpack_from('<H', img, off)[0]
                h1 = struct.unpack_from('<H', img, off + 2)[0]
                if (h0 & 0xF83F) == 0x6800 and h1 == 0x4770:
                    leaves[a] = ('LDR_R0', ((h0 >> 6) & 31) * 4)
                elif a < sys_sdk_min and (h0 & 0xF83F) == 0x6001 and h1 == 0x4770:
                    leaves[a] = ('STR_R1', ((h0 >> 6) & 31) * 4)
                elif (h0 & 0xF83F) == 0x8800 and h1 == 0x4770:
                    leaves[a] = ('LDRH_R0', ((h0 >> 6) & 31) * 2)
                elif (h0 & 0xF83F) == 0x7800 and h1 == 0x4770:
                    leaves[a] = ('LDRB_R0', ((h0 >> 6) & 31))
                elif a < sys_sdk_min and (h0 & 0xF83F) == 0x8001 and h1 == 0x4770:
                    leaves[a] = ('STRH_R1', ((h0 >> 6) & 31) * 2)
                elif a < sys_sdk_min and (h0 & 0xF83F) == 0x7001 and h1 == 0x4770:
                    leaves[a] = ('STRB_R1', ((h0 >> 6) & 31))
                elif (h0 & 0xFF00) == 0x3000 and h1 == 0x4770:
                    leaves[a] = ('ADD_R0_IMM', h0 & 0xFF)
                elif (h0 & 0xFE3F) == 0x1C00 and h1 == 0x4770:
                    leaves[a] = ('ADD_R0_IMM', (h0 >> 6) & 7)
                elif (h0 & 0xFF00) == 0x2000 and h1 == 0x4770:
                    leaves[a] = ('MOV_R0_IMM', h0 & 0xFF)
                elif h0 == 0x4770 and a in main_sec.named:
                    leaves[a] = ('BX_LR_NOP', 0)
                elif a + 6 <= r_end and (h0 & 0xF83F) == 0x6800 and h1 == 0x4008 and struct.unpack_from('<H', img, off + 4)[0] == 0x4770:
                    leaves[a] = ('LDR_AND', ((h0 >> 6) & 31) * 4)
                elif (a < sys_sdk_min and a + 8 <= r_end and (h0 & 0xF83F) == 0x6802 and h1 == 0x4311 and
                      struct.unpack_from('<H', img, off + 4)[0] == (0x6001 | (h0 & 0x07C0)) and
                      struct.unpack_from('<H', img, off + 6)[0] == 0x4770):
                    leaves[a] = ('SETBITS', ((h0 >> 6) & 31) * 4)
                elif (a < sys_sdk_min and a + 10 <= r_end and (h0 & 0xF83F) == 0x6802 and h1 == 0x43C9 and
                      struct.unpack_from('<H', img, off + 4)[0] == 0x4011 and
                      struct.unpack_from('<H', img, off + 6)[0] == (0x6001 | (h0 & 0x07C0)) and
                      struct.unpack_from('<H', img, off + 8)[0] == 0x4770):
                    leaves[a] = ('CLRBITS', ((h0 >> 6) & 31) * 4)
            a += 2
    return leaves


class Arm7Emitter:
    def __init__(self, sec, addr, cend, thumb, arm_tbl, thumb_tbl, chunk_idx, sec_targets, asm_sections, valid_direct, used_direct, probed_main, entry_live, ret_live_sec, code_limit, tiny_leaves=None, main_shift=0, field_shift=0, sgp_reserve_idx=None):
        self.sec = sec
        self.addr = addr
        self.cend = cend
        self.thumb = thumb
        self.mode_ch = 't' if thumb else 'a'
        self.step = 2 if thumb else 4
        self.arm_tbl = arm_tbl
        self.thumb_tbl = thumb_tbl
        self.chunk_idx = chunk_idx
        self.sec_targets = sec_targets
        self.asm_sections = asm_sections
        self.valid_direct = valid_direct
        self.used_direct = used_direct
        self.probed_main = probed_main
        self.code_limit = code_limit
        self.tiny_leaves = tiny_leaves or {}
        self.main_shift = main_shift
        self.field_shift = field_shift
        self.sgp_reserve_idx = sgp_reserve_idx
        self.entry_live = entry_live
        self.ret_live_sec = ret_live_sec
        self.is_fixed = True
        self.lit_ctx = (sec.base, addr >> 12, (cend - 1) >> 12) if sec.base < 0xFFFF0000 else None
        self.stubs = []
        self.stub_id = 0
        self.stats = collections.Counter()

    def new_stub(self, tag):
        self.stub_id += 1
        return f'.Ls_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tag}_{self.stub_id}'

    def direct_target_label(self, tgt, tgt_thumb):
        """Return the direct entry and its overlay chunk guard, if needed."""
        mode = 't' if tgt_thumb else 'a'
        if self.sec.index in HOT_DIRECT_CALLERS or self.sec.name in DIRECT_OVERLAYS:
            main_key = (0, tgt_thumb, tgt)
            if main_key in self.valid_direct:
                self.used_direct.add(main_key)
                return f'rc_dir_s0_{mode}_{tgt:08X}'
            if self.sgp_reserve_idx is not None:
                sgp_key = (self.sgp_reserve_idx, tgt_thumb, tgt)
                if sgp_key in self.valid_direct:
                    self.used_direct.add(sgp_key)
                    return f'rc_dir_s{self.sgp_reserve_idx}_{mode}_{tgt:08X}'
        key = (self.sec.index, tgt_thumb, tgt)
        if self.sec.name in DIRECT_OVERLAYS and tgt_thumb == self.thumb and key in self.valid_direct:
            chunk = self.chunk_idx.lookup_in_sec(self.sec.index, tgt, tgt_thumb)
            if chunk is not None:
                self.used_direct.add(key)
                return (f'rc_dir_s{self.sec.index}_{mode}_{tgt:08X}', chunk[0])
        return None

    def decode_all(self):
        n = (self.cend - self.addr) // self.step
        img = self.sec.image
        base = self.sec.base
        local_exclude = self.probed_main if self.sec.index == 0 else self.sec.named
        local = {self.addr + i * self.step: i for i in range(n) if (self.addr + i * self.step) not in local_exclude}
        insns = []
        i = 0
        while i < n:
            a = self.addr + i * self.step
            off = a - base
            cyc = recomp.code_cycles_at(base, a, self.step, self.thumb)
            if cyc is None:
                cyc = 3 if ((a + 2 * self.step) & 0x1F) == 0 else 1
            if self.thumb:
                opc = struct.unpack_from('<H', img, off)[0]
                handler = self.thumb_tbl[(opc >> 6) & 0x3FF]
                if self.is_fixed and handler == 'T_BL_LONG_1' and i + 1 < n:
                    opc2 = struct.unpack_from('<H', img, off + 2)[0]
                    if self.thumb_tbl[(opc2 >> 6) & 0x3FF] == 'T_BL_LONG_2' and ((opc2 & (1 << 12)) or not (opc2 & 1)):
                        off1 = (((opc & 0x7FF) ^ 0x400) - 0x400) << 12
                        lr_hi = (a + 4 + off1) & 0xFFFFFFFF
                        tgt = (lr_hi + ((opc2 & 0x7FF) << 1)) & 0xFFFFFFFF
                        tgt_thumb = bool(opc2 & (1 << 12))
                        if not tgt_thumb:
                            tgt &= ~3
                        inline_leaf = None
                        if (tgt_thumb and i + 2 < n and
                                (self.sec.index in HOT_DIRECT_CALLERS or self.sec.name in DIRECT_OVERLAYS)):
                            inline_leaf = self.tiny_leaves.get(tgt)
                        insns.append(dict(i=i, a=a, opc=opc, opc2=opc2, handler='T_BL_FUSED', kind='T_BL_FUSED',
                                          cond_cc=None, cyc=cyc, tgt=tgt, tgt_thumb=tgt_thumb,
                                          inline_leaf=inline_leaf, hle_fn=None, loop_sc=None, skipcard=False))
                        # Placeholder for second halfword so indices stay aligned
                        insns.append(dict(i=i + 1, a=a + 2, opc=opc2, handler='T_BL_SKIP', kind='SKIP',
                                          cond_cc=None, cyc=0, tgt=None, hle_fn=None, loop_sc=None, skipcard=False))
                        i += 2
                        continue
                kind, cond_cc, tgt = self._classify_thumb(a, opc, handler, local)
                is_game = self.sec.base < 0xFFFF0000
                thle = thumb_asm_hle_match(img, off, opc, a) if is_game else None
                insns.append(dict(i=i, a=a, opc=opc, handler=handler, kind=kind, cond_cc=cond_cc,
                                  cyc=cyc, tgt=tgt, hle_fn=thle, loop_sc=None, skipcard=False))
            else:
                opc = struct.unpack_from('<I', img, off)[0]
                is_game = self.sec.base < 0xFFFF0000
                loop_sc = recomp.loop_match(img, off, opc, a, self.cend) if is_game else None
                hle_fn = (recomp.hle_match(img, off, opc, a, self.main_shift) if is_game else None) or arm7_extra_hle_match(img, off, opc, a, self.main_shift)
                skipcard = False
                if is_game and (opc & 0xFFF00FFF) == 0xE5900000 and off + 8 <= len(img):
                    opc1 = struct.unpack_from('<I', img, off + 4)[0]
                    if opc1 == (0xE3100502 | (((opc >> 12) & 0xF) << 16)):
                        skipcard = True
                cond = opc >> 28
                handler = self.arm_tbl[((opc >> 4) & 0xF) | ((opc >> 16) & 0xFF0)]
                if handler == 'A_MOV_REG_LSL_IMM_DBG' and opc != 0xE1A0C00C:
                    handler = 'A_MOV_REG_LSL_IMM'
                kind, cond_cc, tgt = self._classify_arm(a, opc, cond, handler, local)
                insns.append(dict(i=i, a=a, opc=opc, handler=handler, kind=kind, cond_cc=cond_cc,
                                  cyc=cyc, tgt=tgt, hle_fn=hle_fn, loop_sc=loop_sc, skipcard=skipcard))
            i += 1
        return insns, local

    def _classify_thumb(self, a, opc, handler, local):
        if handler == 'T_BCOND':
            cc = ARM_COND_LC[(opc >> 8) & 0xF]
            tgt = (a + 4 + (recomp.sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF
            if self.is_fixed and tgt in local:
                return 'BCOND_LOCAL', cc, tgt
            return 'JUMP', cc, tgt
        if handler == 'T_B':
            tgt = (a + 4 + (recomp.sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
            if self.is_fixed and tgt in local:
                return 'B_LOCAL', None, tgt
            return 'JUMP', None, tgt
        if handler in ('T_BX', 'T_BLX_REG', 'T_BL_LONG_1', 'T_BL_LONG_2'):
            return 'JUMP', None, None
        if handler in ('T_MOV_HIREG', 'T_ADD_HIREG'):
            rd = (opc & 7) | ((opc >> 4) & 8)
            if rd == 15:
                return 'JUMP', None, None
            return 'PURE', None, None
        if handler == 'T_POP' and (opc & 0x100):
            return 'JUMP', None, None
        if handler in ('T_LDR_PCREL', 'T_LDR_REG', 'T_STR_REG', 'T_LDRB_REG', 'T_STRB_REG',
                       'T_LDRH_REG', 'T_STRH_REG', 'T_LDRSB_REG', 'T_LDRSH_REG',
                       'T_LDR_IMM', 'T_STR_IMM', 'T_LDRB_IMM', 'T_STRB_IMM',
                       'T_LDRH_IMM', 'T_STRH_IMM', 'T_LDR_SPREL', 'T_STR_SPREL',
                       'T_PUSH', 'T_POP', 'T_LDMIA', 'T_STMIA'):
            return 'MEM', None, None
        if handler in ('T_SVC', 'T_UNK', 'T_BKPT'):
            return 'SLOW', None, None
        return 'PURE', None, None

    def _classify_arm(self, a, opc, cond, handler, local):
        if cond == 0xF:
            if (opc & 0xFE000000) == 0xFA000000:
                return 'JUMP', None, None
            return 'SLOW', None, None
        cc = None if cond == 0xE else ARM_COND_LC[cond]
        if handler == 'A_B':
            tgt = (a + 8 + (recomp.sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
            if self.is_fixed and tgt in local:
                return ('B_LOCAL' if cc is None else 'BCOND_LOCAL'), cc, tgt
            return 'JUMP', cc, tgt
        if handler in ('A_BL', 'A_BX', 'A_BLX_REG'):
            return 'JUMP', cc, None
        if handler in ('A_LDM', 'A_STM'):
            if opc & (1 << 22):  # S bit (user bank / exception return)
                return 'SLOW', cc, None
            if handler == 'A_LDM' and (opc & (1 << 15)):
                return 'JUMP', cc, None
            return 'MEM', cc, None
        if recomp_inline.ARM_MEM.match(handler) or recomp_inline.ARM_MEM_REG.match(handler) or recomp_inline.ARM_HD.match(handler):
            rd = (opc >> 12) & 0xF
            if rd == 15 and ('LDR' in handler):
                return 'JUMP', cc, None
            return 'MEM', cc, None
        if recomp_inline.ARM_ALU.match(handler):
            rd = (opc >> 12) & 0xF
            if rd == 15 and ((opc >> 21) & 0xF) not in TESTS_IDX:
                if opc & (1 << 20):  # S=1 with Rd=15 (SPSR restore)
                    return 'SLOW', cc, None
                return 'JUMP', cc, None
            return 'PURE', cc, None
        if handler in ('A_MUL', 'A_MLA', 'A_UMULL', 'A_UMLAL', 'A_SMULL', 'A_SMLAL', 'A_CLZ',
                       'A_SMULxy', 'A_SMULWy'):
            return 'PURE', cc, None
        return 'SLOW', cc, None

    # ---- Inline MainRAM / DTCM Fastmem Emitter ----
    def emit_fast_load(self, out, a, rd_host, size_bits, is_signed, is_ror, rn_is_sp, flags_live):
        """Load from guest address in r12 into rd_host (may be r0..r7 or r11/r12).
        Clobbers r11, lr (and r12). Preserves APSR if flags_live is True."""
        slow_lbl = self.new_stub('ldr')
        done_lbl = self.new_stub('ldrdone')
        if flags_live:
            out.append('    mrs     lr, cpsr')
            out.append('    str     lr, [sp]')

        if rn_is_sp:
            # DTCM fast path first (0x027E0000..0x027E3FFF, 16 KB)
            out.append('    sub     r11, r12, #0x02000000')
            out.append('    sub     r11, r11, #0x007E0000')
            if size_bits == 32:
                out.append('    ror     r11, r11, #2')
                out.append('    cmp     r11, #0x00001000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    ldr     lr, [sp, #4]')
                out.append(f'    ldr     {rd_host}, [lr, r11, lsl #2]')
            elif size_bits == 16:
                out.append('    ror     r11, r11, #1')
                out.append('    cmp     r11, #0x00002000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    ldr     lr, [sp, #4]')
                out.append('    add     lr, lr, r11, lsl #1')
                out.append(f'    {"ldrsh" if is_signed else "ldrh"}   {rd_host}, [lr]')
            else:
                out.append('    cmp     r11, #0x00004000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    ldr     lr, [sp, #4]')
                out.append(f'    {"ldrsb" if is_signed else "ldrb"}   {rd_host}, [lr, r11]')
        else:
            # MainRAM fast path (0x02000000..0x023DFFFF, 3,968 KB — stops before ARM7 PU guard at 0x023E0000)
            out.append('    sub     r11, r12, #0x02000000')
            if size_bits == 32:
                out.append('    ror     r11, r11, #2')
                out.append('    cmp     r11, #0x000F8000')
                out.append(f'    bhs     {slow_lbl}')
                out.append(f'    ldr     {rd_host}, [r10, r11, lsl #2]')
            elif size_bits == 16:
                out.append('    ror     r11, r11, #1')
                out.append('    cmp     r11, #0x001F0000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    add     lr, r10, r11, lsl #1')
                out.append(f'    {"ldrsh" if is_signed else "ldrh"}   {rd_host}, [lr]')
            else:
                out.append('    cmp     r11, #0x003E0000')
                out.append(f'    bhs     {slow_lbl}')
                out.append(f'    {"ldrsb" if is_signed else "ldrb"}   {rd_host}, [r10, r11]')

        if flags_live:
            out.append('    ldr     lr, [sp]')
            out.append('    msr     cpsr_f, lr')
        out.append(f'{done_lbl}:')

        # Cold stub
        if size_bits == 32:
            cfn = 'rc_asm_slow_dr32_ror' if is_ror else 'rc_asm_slow_dr32'
        elif size_bits == 16:
            cfn = 'rc_asm_slow_drs16' if is_signed else 'rc_asm_slow_dr16'
        else:
            cfn = 'rc_asm_slow_drs8' if is_signed else 'rc_asm_slow_dr8'
        if not flags_live:
            cfn += '_nof'
        stub = [f'{slow_lbl}:']
        if flags_live:
            stub.append('    ldr     lr, [sp]')
            stub.append('    msr     cpsr_f, lr')
        stub.append(f'    bl      {cfn}')
        if rd_host != 'r12':
            stub.append(f'    mov     {rd_host}, r12')
        stub.append(f'    b       {done_lbl}')
        self.stubs.extend(stub)

    def emit_fast_store(self, out, ins_a, next_pc_thumb, val_reg, size_bits, rn_is_sp, flags_live):
        """Store val_reg (r0..r7, or 'r11_mem' already stored at [r9, off]) to guest addr in r12.
        val_reg MUST be r0..r7 (or if guest R8..R14, caller passes reg_num via val_guest_reg)."""
        slow_lbl = self.new_stub('str')
        done_lbl = self.new_stub('strdone')
        if flags_live:
            out.append('    mrs     lr, cpsr')
            out.append('    str     lr, [sp]')

        # If val_reg is an int >= 8, we reload from [r9, OFF_REGS + val*4] right before storing
        def load_val(dst):
            if isinstance(val_reg, int):
                return f'    ldr     {dst}, [r9, #{OFF_REGS + val_reg * 4}]'
            return None

        if rn_is_sp:
            out.append('    sub     r11, r12, #0x02000000')
            out.append('    sub     r11, r11, #0x007E0000')
            if size_bits == 32:
                out.append('    ror     r11, r11, #2')
                out.append('    cmp     r11, #0x00001000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    ldr     lr, [sp, #4]')
                if isinstance(val_reg, int):
                    out.append(f'    add     r11, lr, r11, lsl #2')
                    out.append(load_val('lr'))
                    out.append('    str     lr, [r11]')
                else:
                    out.append(f'    str     {val_reg}, [lr, r11, lsl #2]')
            elif size_bits == 16:
                out.append('    ror     r11, r11, #1')
                out.append('    cmp     r11, #0x00002000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    ldr     lr, [sp, #4]')
                out.append('    add     r11, lr, r11, lsl #1')
                if isinstance(val_reg, int):
                    out.append(load_val('lr'))
                    out.append('    strh    lr, [r11]')
                else:
                    out.append(f'    strh    {val_reg}, [r11]')
            else:
                out.append('    cmp     r11, #0x00004000')
                out.append(f'    bhs     {slow_lbl}')
                out.append('    ldr     lr, [sp, #4]')
                if isinstance(val_reg, int):
                    out.append('    add     r11, lr, r11')
                    out.append(load_val('lr'))
                    out.append('    strb    lr, [r11]')
                else:
                    out.append(f'    strb    {val_reg}, [lr, r11]')
        else:
            out.append('    sub     r11, r12, #0x02000000')
            if size_bits == 32:
                out.append('    ror     r11, r11, #2')
                out.append('    cmp     r11, #0x000F8000')
                out.append(f'    bhs     {slow_lbl}')
                page_shift = 10
            elif size_bits == 16:
                out.append('    ror     r11, r11, #1')
                out.append('    cmp     r11, #0x001F0000')
                out.append(f'    bhs     {slow_lbl}')
                page_shift = 11
            else:
                out.append('    cmp     r11, #0x003E0000')
                out.append(f'    bhs     {slow_lbl}')
                page_shift = 12
            if self._need_smc(ins_a):
                self._emit_ram_code_check(out, page_shift, slow_lbl)
            if size_bits == 32:
                if isinstance(val_reg, int):
                    out.append('    add     r11, r10, r11, lsl #2')
                    out.append(load_val('lr'))
                    out.append('    str     lr, [r11]')
                else:
                    out.append(f'    str     {val_reg}, [r10, r11, lsl #2]')
            elif size_bits == 16:
                out.append('    add     r11, r10, r11, lsl #1')
                if isinstance(val_reg, int):
                    out.append(load_val('lr'))
                    out.append('    strh    lr, [r11]')
                else:
                    out.append(f'    strh    {val_reg}, [r11]')
            else:
                if isinstance(val_reg, int):
                    out.append('    add     r11, r10, r11')
                    out.append(load_val('lr'))
                    out.append('    strb    lr, [r11]')
                else:
                    out.append(f'    strb    {val_reg}, [r10, r11]')

        if flags_live:
            out.append('    ldr     lr, [sp]')
            out.append('    msr     cpsr_f, lr')
        out.append(f'{done_lbl}:')

        cfn = {32: 'rc_asm_slow_dw32', 16: 'rc_asm_slow_dw16', 8: 'rc_asm_slow_dw8'}[size_bits]
        if not flags_live:
            cfn += '_nof'
        stub = [f'{slow_lbl}:']
        if flags_live:
            stub.append('    ldr     lr, [sp]')
            stub.append('    msr     cpsr_f, lr')
        if isinstance(val_reg, int):
            stub.append(f'    ldr     r11, [r9, #{OFF_REGS + val_reg * 4}]')
        else:
            stub.append(f'    mov     r11, {val_reg}')
        stub.append(f'    bl      {cfn}')
        stub.append(f'    .word   0x{next_pc_thumb:08X}')
        stub.append(f'    b       {done_lbl}')
        self.stubs.extend(stub)

    def emit_slow_op(self, out, a, handler):
        self.stats['slow'] += 1
        out.append('    bl      rc_asm_slow_op')
        out.append(f'    .word   0x{(a | (1 if self.thumb else 0)):08X}')
        out.append(f'    .word   {mangle_interp(handler)}')

    def emit_lit_load(self, out, ad, rd):
        """Return True if PC-relative literal pool load in chunk's MainRAM/ITCM page was emitted."""
        if self.lit_ctx is None or (ad & 3) != 0:
            return False
        sec_base, p0, p1 = self.lit_ctx
        ad_p = ad >> 12
        if ad_p != p0 and ad_p != p1:
            return False
        dst = f'r{rd}' if rd < 8 else 'r12'
        if 0x02000000 <= sec_base < 0x023E0000 and 0x02000000 <= ad < 0x023E0000:
            off = ad - 0x02000000
            if off < 4096:
                out.append(f'    ldr     {dst}, [r10, #0x{off:X}]')
            else:
                emit_mov_imm(out, 'r11', off)
                out.append(f'    ldr     {dst}, [r10, r11]')
            emit_store_reg(out, rd, dst)
            return True
        if sec_base < 0x02000000 and ad < 0x02000000:
            off = (ad & 0x7FFF) + OFF_ITCM
            if off < 4096:
                out.append(f'    ldr     {dst}, [r9, #0x{off:X}]')
            else:
                emit_mov_imm(out, 'r11', off)
                out.append(f'    ldr     {dst}, [r9, r11]')
            emit_store_reg(out, rd, dst)
            return True
        return False

    # ---- ARM Instruction Translator ----
    def emit_arm_insn(self, out, ins, live_after, taken_after, local, pending_cyc):
        """Emit one ARM instruction. Returns (new_pending_cyc, terminated_block)."""
        a = ins['a']
        opc = ins['opc']
        handler = ins['handler']
        cond_cc = ins['cond_cc']
        pc_val = (a + 8) & 0xFFFFFFFF
        next_pc = (a + 4) & 0xFFFFFFFF
        flags_live = (live_after != recomp_inline.FL_NONE)
        ind_fn = 'rc_asm_indirect' if (taken_after != recomp_inline.FL_NONE) else 'rc_asm_indirect_nof'

        # Unconditional cond == 0xF (BLX imm)
        if (opc >> 28) == 0xF:
            if (opc & 0xFE000000) == 0xFA000000:
                off24 = (recomp.sext(opc & 0xFFFFFF, 24) << 2) + (2 if (opc & 0x01000000) else 0)
                tgt = (a + 8 + off24) & 0xFFFFFFFF
                emit_mov_imm(out, 'r11', next_pc)
                out.append(f'    str     r11, [r9, #{OFF_R14}]')
                dlbl = self.direct_target_label(tgt, True)
                if dlbl:
                    out.append(f'    ldr     r11, [r9, #{OFF_CPSR}]')
                    out.append('    eor     r11, r11, #0x20')
                    out.append(f'    str     r11, [r9, #{OFF_CPSR}]')
                    self._emit_backedge_branch(out, pending_cyc + ins['cyc'] + 3, dlbl, tgt, True, taken_after != recomp_inline.FL_NONE)
                else:
                    emit_sub_r8(out, pending_cyc + ins['cyc'] + 3)
                    emit_mov_imm(out, 'r12', tgt | 1)
                    out.append(f'    b       {ind_fn}')
                return 0, True
            emit_sub_r8(out, pending_cyc)
            self.emit_slow_op(out, a, handler)
            return 0, True

        # Local / external B / Bcc
        if handler == 'A_B':
            tgt = (a + 8 + (recomp.sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
            m_taken = recomp.local_jump_cycles(self.sec.base, tgt, False)
            if ins['kind'] == 'B_LOCAL':
                tidx = local[tgt]
                tot = pending_cyc + m_taken
                if tidx <= ins['i']:  # Backward branch -> check RcLeft!
                    self._emit_backedge_branch(out, tot, f'.L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}', tgt, False, flags_live)
                else:
                    emit_sub_r8(out, tot)
                    out.append(f'    b       .L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}')
                return 0, True
            if ins['kind'] == 'BCOND_LOCAL':
                tidx = local[tgt]
                emit_sub_r8(out, pending_cyc)
                if tidx <= ins['i']:  # Conditional backward branch (loop!)
                    skip_lbl = self.new_stub('bcs')
                    out.append(f'    b{INV_COND[cond_cc]}     {skip_lbl}')
                    self._emit_backedge_branch(out, m_taken, f'.L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}', tgt, False, flags_live)
                    out.append(f'{skip_lbl}:')
                    return ins['cyc'], False
                else:
                    out.append(f'    b{cond_cc}     .L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}')
                    return ins['cyc'], False
            # External B / Bcc
            dlbl = self.direct_target_label(tgt, False)
            if cond_cc is None:
                tot = pending_cyc + m_taken
                if dlbl:
                    self._emit_backedge_branch(out, tot, dlbl, tgt, False, taken_after != recomp_inline.FL_NONE)
                else:
                    emit_sub_r8(out, tot)
                    emit_mov_imm(out, 'r12', tgt)
                    out.append(f'    b       {ind_fn}')
                return 0, True
            else:
                emit_sub_r8(out, pending_cyc)
                skip_lbl = self.new_stub('bxe')
                out.append(f'    b{INV_COND[cond_cc]}     {skip_lbl}')
                if dlbl:
                    self._emit_backedge_branch(out, m_taken, dlbl, tgt, False, taken_after != recomp_inline.FL_NONE)
                else:
                    emit_sub_r8(out, m_taken)
                    emit_mov_imm(out, 'r12', tgt)
                    out.append(f'    b       {ind_fn}')
                out.append(f'{skip_lbl}:')
                return ins['cyc'], False

        # A_BL
        if handler == 'A_BL':
            tgt = (a + 8 + (recomp.sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
            m_taken = recomp.local_jump_cycles(self.sec.base, tgt, False)
            dlbl = self.direct_target_label(tgt, False)
            if cond_cc is not None:
                emit_sub_r8(out, pending_cyc)
                skip_lbl = self.new_stub('blc')
                out.append(f'    b{INV_COND[cond_cc]}     {skip_lbl}')
                emit_mov_imm(out, 'r11', next_pc)
                out.append(f'    str     r11, [r9, #{OFF_R14}]')
                if dlbl:
                    self._emit_backedge_branch(out, m_taken, dlbl, tgt, False, taken_after != recomp_inline.FL_NONE)
                else:
                    emit_sub_r8(out, m_taken)
                    emit_mov_imm(out, 'r12', tgt)
                    out.append(f'    b       {ind_fn}')
                out.append(f'{skip_lbl}:')
                return ins['cyc'], False
            else:
                emit_mov_imm(out, 'r11', next_pc)
                out.append(f'    str     r11, [r9, #{OFF_R14}]')
                if dlbl:
                    self._emit_backedge_branch(out, pending_cyc + m_taken, dlbl, tgt, False, taken_after != recomp_inline.FL_NONE)
                else:
                    emit_sub_r8(out, pending_cyc + m_taken)
                    emit_mov_imm(out, 'r12', tgt)
                    out.append(f'    b       {ind_fn}')
                return 0, True

        # A_BX / A_BLX_REG
        if handler in ('A_BX', 'A_BLX_REG'):
            rm = opc & 0xF
            if cond_cc is not None:
                emit_sub_r8(out, pending_cyc)
                skip_lbl = self.new_stub('bxc')
                out.append(f'    b{INV_COND[cond_cc]}     {skip_lbl}')
                src = emit_load_reg(out, rm, 'r12', pc_val)
                if src != 'r12':
                    out.append(f'    mov     r12, {src}')
                if handler == 'A_BLX_REG':
                    emit_mov_imm(out, 'r11', next_pc)
                    out.append(f'    str     r11, [r9, #{OFF_R14}]')
                emit_sub_r8(out, 4)
                out.append(f'    b       {ind_fn}')
                out.append(f'{skip_lbl}:')
                return ins['cyc'], False
            else:
                src = emit_load_reg(out, rm, 'r12', pc_val)
                if src != 'r12':
                    out.append(f'    mov     r12, {src}')
                if handler == 'A_BLX_REG':
                    emit_mov_imm(out, 'r11', next_pc)
                    out.append(f'    str     r11, [r9, #{OFF_R14}]')
                emit_sub_r8(out, pending_cyc + 4)
                out.append(f'    b       {ind_fn}')
                return 0, True

        # Wrap conditional non-branch instruction cleanly if needed
        skip_lbl = None
        if cond_cc is not None:
            # Fast single-instruction conditional path for simple ALU on r0..r7!
            if self._try_emit_arm_alu_direct(out, a, opc, handler, cond_cc, pc_val):
                return pending_cyc + ins['cyc'], False
            emit_sub_r8(out, pending_cyc)
            pending_cyc = 0
            skip_lbl = self.new_stub('sk')
            out.append(f'    b{INV_COND[cond_cc]}     {skip_lbl}')

        terminated = False
        extra_cyc = ins['cyc']

        # ARM ALU
        if recomp_inline.ARM_ALU.match(handler):
            res = self._emit_arm_alu(out, a, opc, handler, pc_val, pending_cyc)
            if res is None:
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                terminated = True
                pending_cyc = 0
            else:
                pending_cyc, terminated, extra_add = res
                extra_cyc += extra_add
        # Multiply / CLZ
        elif handler in ('A_MUL', 'A_MLA', 'A_UMULL', 'A_UMLAL', 'A_SMULL', 'A_SMLAL', 'A_CLZ',
                         'A_SMULxy', 'A_SMULWy'):
            ok, m_extra = self._emit_arm_mul(out, a, opc, handler)
            if not ok:
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                terminated = True
                pending_cyc = 0
            else:
                extra_cyc += m_extra
        # Load / Store single
        elif recomp_inline.ARM_MEM.match(handler) or recomp_inline.ARM_MEM_REG.match(handler) or recomp_inline.ARM_HD.match(handler):
            ok, mem_term, m_extra = self._emit_arm_mem(out, a, opc, handler, pc_val, next_pc, flags_live, pending_cyc)
            if not ok:
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                terminated = True
                pending_cyc = 0
            else:
                if mem_term:
                    terminated = True
                    pending_cyc = 0
                else:
                    extra_cyc += m_extra
        # LDM / STM (regular + user-bank S=1 with bit15=0 and (W=0 or unbanked Rn<8)!)
        elif handler in ('A_LDM', 'A_STM') and (not (opc & (1 << 22)) or (not (opc & (1 << 15)) and (not (opc & (1 << 21)) or ((opc >> 16) & 0xF) < 8))):
            ok, ldm_term, m_extra = self._emit_arm_ldm_stm(out, a, opc, handler, next_pc, pending_cyc, flags_live, ind_fn)
            if not ok:
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                terminated = True
                pending_cyc = 0
            else:
                if ldm_term:
                    terminated = True
                    pending_cyc = 0
                else:
                    if opc & (1 << 22):
                        pending_cyc = 0
                    extra_cyc += m_extra
        # Fast CP15 MCR (DCache flush/inval/drain are pure no-ops in melonDS; other p15 ops call rc_asm_mcr_p15)
        elif handler == 'A_MCR' and ((opc >> 8) & 0xF) == 15 and ((opc >> 12) & 0xF) != 15:
            reg_id = (((opc >> 16) & 0xF) << 8) | ((opc & 0xF) << 4) | ((opc >> 5) & 7)
            if reg_id in (0x760, 0x761, 0x762, 0x7A1, 0x7A2, 0x7A4, 0x7E1, 0x7E2):
                extra_cyc += 2
            else:
                rd = (opc >> 12) & 0xF
                emit_sub_r8(out, pending_cyc)
                pending_cyc = 0
                if rd < 8:
                    out.append(f'    mov     r11, r{rd}')
                else:
                    out.append(f'    ldr     r11, [r9, #{OFF_REGS + rd * 4}]')
                out.append(f'    movw    r12, #0x{reg_id:X}')
                out.append('    bl      rc_asm_mcr_p15')
                out.append(f'    .word   0x{next_pc:08X}')
        # Fast CP15 MRC (e.g. bios9 DTCMSetting read at 0xFFFF06E0)
        elif handler == 'A_MRC' and ((opc >> 8) & 0xF) == 15 and ((opc >> 12) & 0xF) != 15:
            reg_id = (((opc >> 16) & 0xF) << 8) | ((opc & 0xF) << 4) | ((opc >> 5) & 7)
            rd = (opc >> 12) & 0xF
            out.append(f'    movw    r12, #0x{reg_id:X}')
            out.append('    bl      rc_asm_mrc_p15')
            emit_store_reg(out, rd, 'r12')
            extra_cyc += 3
        # Fast inline CPSR read (A_MRS with R=0) and fast SPSR read (A_MRS with R=1)
        elif handler == 'A_MRS' and ((opc >> 12) & 0xF) != 15:
            rd = (opc >> 12) & 0xF
            if opc & (1 << 22):
                out.append('    bl      rc_asm_mrs_spsr')
                emit_store_reg(out, rd, 'r12')
            else:
                dst = f'r{rd}' if rd < 8 else 'r11'
                out.append(f'    ldr     {dst}, [r9, #{OFF_CPSR}]')
                out.append('    mrs     lr, cpsr')
                out.append('    lsr     lr, lr, #28')
                out.append(f'    bfi     {dst}, lr, #28, #4')
                emit_store_reg(out, rd, dst)
        # Fast MSR (register or immediate) via rc_asm_msr
        elif handler == 'A_MSR_REG' and (opc & 0xF) != 15:
            rm = opc & 0xF
            emit_sub_r8(out, pending_cyc)
            pending_cyc = 0
            if rm < 8:
                out.append(f'    mov     r11, r{rm}')
            else:
                out.append(f'    ldr     r11, [r9, #{OFF_REGS + rm * 4}]')
            emit_mov_imm(out, 'r12', opc)
            out.append('    bl      rc_asm_msr')
            out.append(f'    .word   0x{next_pc:08X}')
        elif handler == 'A_MSR_IMM':
            rot = ((opc >> 8) & 0xF) * 2
            imm8 = opc & 0xFF
            val = ((imm8 >> rot) | (imm8 << (32 - rot))) & 0xFFFFFFFF if rot else imm8
            emit_sub_r8(out, pending_cyc)
            pending_cyc = 0
            emit_mov_imm(out, 'r11', val)
            emit_mov_imm(out, 'r12', opc)
            out.append('    bl      rc_asm_msr')
            out.append(f'    .word   0x{next_pc:08X}')
        elif handler in ('A_SWP', 'A_SWPB') and ((opc >> 16) & 0xF) != 15 and ((opc >> 12) & 0xF) != 15 and (opc & 0xF) != 15:
            rn = (opc >> 16) & 0xF
            rd = (opc >> 12) & 0xF
            rm = opc & 0xF
            emit_sub_r8(out, pending_cyc)
            pending_cyc = 0
            if rn < 8:
                out.append(f'    mov     r12, r{rn}')
            else:
                out.append(f'    ldr     r12, [r9, #{OFF_REGS + rn * 4}]')
            if rm < 8:
                out.append(f'    mov     r11, r{rm}')
            else:
                out.append(f'    ldr     r11, [r9, #{OFF_REGS + rm * 4}]')
            swp_fn = ('rc_asm_swp' if handler == 'A_SWP' else 'rc_asm_swpb') + ('' if flags_live else '_nof')
            out.append(f'    bl      {swp_fn}')
            out.append(f'    .word   0x{a:08X}')
            emit_store_reg(out, rd, 'r12')
        else:
            emit_sub_r8(out, pending_cyc)
            self.emit_slow_op(out, a, handler)
            terminated = True
            pending_cyc = 0

        if skip_lbl is not None:
            if not terminated and extra_cyc > ins['cyc']:
                emit_sub_r8(out, extra_cyc - ins['cyc'])
            out.append(f'{skip_lbl}:')
            # Both taken and not-taken paths now charge ins['cyc'] (1 code cycle)
            return ins['cyc'], False

        if terminated:
            return 0, True
        return pending_cyc + extra_cyc, False

    def _emit_backedge_branch(self, out, cost, target_lbl, target_guest, thumb, flags_live):
        exit_lbl = self.new_stub('ex')
        if isinstance(target_lbl, tuple):
            target_lbl, chunk_id = target_lbl
            slow_lbl = self.new_stub('overlay')
            emit_sub_r8(out, cost)
            if flags_live:
                out.append('    mrs     lr, cpsr')
            out.append('    cmp     r8, #0')
            out.append(f'    ble     {exit_lbl}')
            # The dispatcher only publishes current, probe-free chunks in RcDirectFn.
            out.append(f'    ldr     r11, [r9, #{OFF_RC_DIRECT_FN}]')
            out.append('    cmp     r11, #0')
            out.append(f'    beq     {slow_lbl}')
            emit_mov_imm(out, 'r12', chunk_id * 4)
            out.append('    ldr     r11, [r11, r12]')
            out.append('    cmp     r11, #0')
            out.append(f'    beq     {slow_lbl}')
            if flags_live:
                out.append('    msr     cpsr_f, lr')
            out.append(f'    b       {target_lbl}')
            indirect = 'rc_asm_indirect' if flags_live else 'rc_asm_indirect_nof'
            for label, helper in ((exit_lbl, 'rc_asm_exit_at'), (slow_lbl, indirect)):
                stub = [f'{label}:']
                if flags_live:
                    stub.append('    msr     cpsr_f, lr')
                emit_mov_imm(stub, 'r12', target_guest | int(thumb))
                stub.append(f'    b       {helper}')
                self.stubs.extend(stub)
            return
        if not flags_live:
            if cost > 0 and encode_arm_imm(cost) is not None:
                out.append(f'    subs    r8, r8, #{cost}')
            else:
                emit_sub_r8(out, cost)
                out.append('    cmp     r8, #0')
            out.append(f'    ble     {exit_lbl}')
            out.append(f'    b       {target_lbl}')
            stub = [f'{exit_lbl}:']
            emit_mov_imm(stub, 'r12', target_guest | (1 if thumb else 0))
            stub.append('    b       rc_asm_exit_at')
            self.stubs.extend(stub)
        else:
            emit_sub_r8(out, cost)
            out.append('    mrs     lr, cpsr')
            out.append('    cmp     r8, #0')
            out.append(f'    ble     {exit_lbl}')
            out.append('    msr     cpsr_f, lr')
            out.append(f'    b       {target_lbl}')
            stub = [f'{exit_lbl}:', '    msr     cpsr_f, lr']
            emit_mov_imm(stub, 'r12', target_guest | (1 if thumb else 0))
            stub.append('    b       rc_asm_exit_at')
            self.stubs.extend(stub)

    def _need_smc(self, ins_a):
        sys_sdk_min = 0x020C0000 if recomp.HLE_GAME == 'platinum' else 0x020D0000
        return (
            self.sec.base < 0x02000000 or
            self.sec.base >= 0xFFFF0000 or
            self.sec.name == 'ds_protect' or
            (0x0225E000 <= ins_a < 0x02262000) or
            (self.sec.index == 0 and (ins_a < 0x02004000 or ins_a >= sys_sdk_min))
        )

    def _emit_ram_code_check(self, out, page_shift, slow_lbl):
        limit = self.code_limit >> (12 - page_shift)
        heap_lbl = None
        if self.code_limit < 0x003E0000 and encode_arm_imm(limit) is not None:
            heap_lbl = self.new_stub('heap')
            out.append(f'    cmp     r11, #{limit}')
            out.append(f'    bhs     {heap_lbl}')
        out.append('    movw    lr, #:lower16:rc_ram_page_active')
        out.append('    movt    lr, #:upper16:rc_ram_page_active')
        out.append(f'    ldrb    lr, [lr, r11, lsr #{page_shift}]')
        out.append('    cmp     lr, #0')
        out.append(f'    bne     {slow_lbl}')
        if heap_lbl is not None:
            out.append(f'{heap_lbl}:')

    def _try_emit_arm_alu_direct(self, out, a, opc, handler, cond_cc, pc_val):
        """Fast 1-instruction direct conditional ARM ALU when all touched regs are in r0..r7."""
        if not recomp_inline.ARM_ALU.match(handler):
            return False
        op_idx = (opc >> 21) & 0xF
        s_bit = (opc >> 20) & 1
        rn = (opc >> 16) & 0xF
        rd = (opc >> 12) & 0xF
        is_test = op_idx in TESTS_IDX
        is_mov = op_idx in MOV_IDX
        if (not is_test and rd >= 8) or (not is_mov and rn >= 8):
            return False
        s_sfx = 's' if (s_bit and not is_test) else ''
        mnem = f'{ALU_OPS[op_idx]}{s_sfx}{cond_cc}'

        if opc & (1 << 25):  # Immediate
            imm8 = opc & 0xFF
            rot = ((opc >> 8) & 0xF) * 2
            op2 = f'#0x{imm8:X}, {rot}' if rot else f'#0x{imm8:X}'
        elif not (opc & (1 << 4)):  # Reg shifted by imm
            rm = opc & 0xF
            if rm >= 8:
                return False
            sh = (opc >> 5) & 3
            sh_n = (opc >> 7) & 0x1F
            op2 = self._fmt_shift_imm(f'r{rm}', sh, sh_n)
        else:  # Reg shifted by reg
            rm = opc & 0xF
            rs = (opc >> 8) & 0xF
            if rm >= 8 or rs >= 8:
                return False
            sh = (opc >> 5) & 3
            op2 = f'r{rm}, {SHIFT_NAMES[sh]} r{rs}'

        if is_test:
            out.append(f'    {mnem:7s} r{rn}, {op2}')
        elif is_mov:
            out.append(f'    {mnem:7s} r{rd}, {op2}')
        else:
            out.append(f'    {mnem:7s} r{rd}, r{rn}, {op2}')
        return True

    def _fmt_shift_imm(self, rm_s, sh, sh_n):
        if sh == 0:
            return rm_s if sh_n == 0 else f'{rm_s}, lsl #{sh_n}'
        if sh == 1:
            return f'{rm_s}, lsr #{32 if sh_n == 0 else sh_n}'
        if sh == 2:
            return f'{rm_s}, asr #{32 if sh_n == 0 else sh_n}'
        return f'{rm_s}, rrx' if sh_n == 0 else f'{rm_s}, ror #{sh_n}'

    def _emit_arm_alu(self, out, a, opc, handler, pc_val, pending_cyc):
        op_idx = (opc >> 21) & 0xF
        s_bit = (opc >> 20) & 1
        rn = (opc >> 16) & 0xF
        rd = (opc >> 12) & 0xF
        is_test = op_idx in TESTS_IDX
        is_mov = op_idx in MOV_IDX
        is_reg_shift = (not (opc & (1 << 25))) and bool(opc & (1 << 4))

        if is_reg_shift:
            rm = opc & 0xF
            rs = (opc >> 8) & 0xF
            if rm == 15 or rs == 15 or (not is_mov and rn == 15) or (not is_test and rd == 15):
                return None

        # Load Rn (into r11 if >= 8)
        rn_s = None if is_mov else emit_load_reg(out, rn, 'r11', pc_val)
        # Load Op2
        extra_add = 0
        if opc & (1 << 25):
            imm8 = opc & 0xFF
            rot = ((opc >> 8) & 0xF) * 2
            op2 = f'#0x{imm8:X}, {rot}' if rot else f'#0x{imm8:X}'
        elif not is_reg_shift:
            rm = opc & 0xF
            rm_s = emit_load_reg(out, rm, 'r12', pc_val)
            op2 = self._fmt_shift_imm(rm_s, (opc >> 5) & 3, (opc >> 7) & 0x1F)
        else:
            extra_add = 1
            rm = opc & 0xF
            rs = (opc >> 8) & 0xF
            rm_s = emit_load_reg(out, rm, 'r12', pc_val)
            rs_s = emit_load_reg(out, rs, 'lr', pc_val)
            op2 = f'{rm_s}, {SHIFT_NAMES[(opc >> 5) & 3]} {rs_s}'

        is_pc_s = (not is_test and rd == 15 and bool(s_bit))
        s_sfx = 's' if (s_bit and not is_test and not is_pc_s) else ''
        mnem = f'{ALU_OPS[op_idx]}{s_sfx}'
        if is_test:
            out.append(f'    {mnem:7s} {rn_s}, {op2}')
            return pending_cyc, False, extra_add

        dst = f'r{rd}' if rd < 8 else 'r12'
        if is_mov:
            out.append(f'    {mnem:7s} {dst}, {op2}')
        else:
            out.append(f'    {mnem:7s} {dst}, {rn_s}, {op2}')

        if rd == 15:
            if is_pc_s:
                # SUBS/MOVS pc, lr, #imm (SPSR -> CPSR restore + branch, e.g. bios9 IRQ & OS_LoadContext)
                emit_sub_r8(out, pending_cyc + extra_add + 4)
                out.append('    b       rc_asm_alu_pc_s')
                return 0, True, 0
            # ARM ALU write to PC (S=0): target stays in ARM mode (bic #3)
            out.append('    bic     r12, r12, #3')
            emit_sub_r8(out, pending_cyc + extra_add + 4)
            out.append('    b       rc_asm_indirect')
            return 0, True, 0

        emit_store_reg(out, rd, dst)
        return pending_cyc, False, extra_add

    def _emit_arm_mul(self, out, a, opc, handler):
        if handler == 'A_CLZ':
            rd = (opc >> 12) & 0xF
            rm = opc & 0xF
            if rd == 15 or rm == 15:
                return False, 0
            rm_s = emit_load_reg(out, rm, 'r11', 0)
            dst = f'r{rd}' if rd < 8 else 'r12'
            out.append(f'    clz     {dst}, {rm_s}')
            emit_store_reg(out, rd, dst)
            return True, 0

        if handler == 'A_MUL':
            rd = (opc >> 16) & 0xF
            rs = (opc >> 8) & 0xF
            rm = opc & 0xF
            s = 's' if (opc & (1 << 20)) else ''
            if rd == 15 or rs == 15 or rm == 15:
                return False, 0
            rm_s = emit_load_reg(out, rm, 'r11', 0)
            rs_s = emit_load_reg(out, rs, 'r12', 0)
            dst = f'r{rd}' if rd < 8 else 'lr'
            out.append(f'    mul{s:4s} {dst}, {rm_s}, {rs_s}')
            emit_store_reg(out, rd, dst)
            return True, 2

        if handler == 'A_MLA':
            rd = (opc >> 16) & 0xF
            rn = (opc >> 12) & 0xF
            rs = (opc >> 8) & 0xF
            rm = opc & 0xF
            s = 's' if (opc & (1 << 20)) else ''
            if rd == 15 or rn == 15 or rs == 15 or rm == 15:
                return False, 0
            sc = ['r11', 'r12', 'lr']
            si = 0
            def ld(r):
                nonlocal si
                if r < 8:
                    return f'r{r}'
                reg = sc[si]; si += 1
                out.append(f'    ldr     {reg}, [r9, #{OFF_REGS + r * 4}]')
                return reg
            rm_s, rs_s, rn_s = ld(rm), ld(rs), ld(rn)
            dst = f'r{rd}' if rd < 8 else 'r11'
            out.append(f'    mla{s:4s} {dst}, {rm_s}, {rs_s}, {rn_s}')
            emit_store_reg(out, rd, dst)
            return True, 3

        if handler in ('A_UMULL', 'A_UMLAL', 'A_SMULL', 'A_SMLAL'):
            rdhi = (opc >> 16) & 0xF
            rdlo = (opc >> 12) & 0xF
            rs = (opc >> 8) & 0xF
            rm = opc & 0xF
            if rdhi == 15 or rdlo == 15 or rs == 15 or rm == 15 or rdhi == rdlo:
                return False, 0
            s = 's' if (opc & (1 << 20)) else ''
            mnem = handler[2:].lower() + s
            is_acc = handler in ('A_UMLAL', 'A_SMLAL')
            if rdlo < 8 and rdhi < 8:
                rm_s = emit_load_reg(out, rm, 'r11', 0)
                rs_s = emit_load_reg(out, rs, 'r12', 0)
                out.append(f'    {mnem:7s} r{rdlo}, r{rdhi}, {rm_s}, {rs_s}')
            elif rdlo < 8 and rdhi >= 8:
                rm_s = emit_load_reg(out, rm, 'r11', 0)
                rs_s = emit_load_reg(out, rs, 'r12', 0)
                if is_acc:
                    out.append(f'    ldr     lr, [r9, #{OFF_REGS + rdhi * 4}]')
                out.append(f'    {mnem:7s} r{rdlo}, lr, {rm_s}, {rs_s}')
                out.append(f'    str     lr, [r9, #{OFF_REGS + rdhi * 4}]')
            elif rdlo >= 8 and rdhi < 8:
                rm_s = emit_load_reg(out, rm, 'r11', 0)
                rs_s = emit_load_reg(out, rs, 'r12', 0)
                if is_acc:
                    out.append(f'    ldr     lr, [r9, #{OFF_REGS + rdlo * 4}]')
                out.append(f'    {mnem:7s} lr, r{rdhi}, {rm_s}, {rs_s}')
                out.append(f'    str     lr, [r9, #{OFF_REGS + rdlo * 4}]')
            else:
                if rm < 8:
                    out.append(f'    mov     r11, r{rm}')
                else:
                    out.append(f'    ldr     r11, [r9, #{OFF_REGS + rm * 4}]')
                if rs < 8:
                    out.append(f'    mov     r12, r{rs}')
                else:
                    out.append(f'    ldr     r12, [r9, #{OFF_REGS + rs * 4}]')
                out.append('    push    {r0, r1}')
                if is_acc:
                    out.append(f'    ldr     r0, [r9, #{OFF_REGS + rdlo * 4}]')
                    out.append(f'    ldr     r1, [r9, #{OFF_REGS + rdhi * 4}]')
                out.append(f'    {mnem:7s} r0, r1, r11, r12')
                out.append(f'    str     r0, [r9, #{OFF_REGS + rdlo * 4}]')
                out.append(f'    str     r1, [r9, #{OFF_REGS + rdhi * 4}]')
                out.append('    pop     {r0, r1}')
            return True, 3

        if handler in ('A_SMULxy', 'A_SMULWy'):
            rd = (opc >> 16) & 0xF
            rs = (opc >> 8) & 0xF
            rm = opc & 0xF
            if rd == 15 or rs == 15 or rm == 15:
                return False, 0
            x = 't' if (opc & (1 << 5)) else 'b'
            y = 't' if (opc & (1 << 6)) else 'b'
            mnem = f'smul{x}{y}' if handler == 'A_SMULxy' else f'smulw{y}'
            rm_s = emit_load_reg(out, rm, 'r11', 0)
            rs_s = emit_load_reg(out, rs, 'r12', 0)
            dst = f'r{rd}' if rd < 8 else 'lr'
            out.append(f'    {mnem:7s} {dst}, {rm_s}, {rs_s}')
            emit_store_reg(out, rd, dst)
            return True, 1

        return False, 0

    def _emit_arm_mem(self, out, a, opc, handler, pc_val, next_pc, flags_live, pending_cyc):
        rn = (opc >> 16) & 0xF
        rd = (opc >> 12) & 0xF
        is_load = 'LDR' in handler
        if not is_load and rd == 15:
            return False, False, 0  # STR PC stores PC+12 -> slow_op

        mhd = recomp_inline.ARM_HD.match(handler)
        m = recomp_inline.ARM_MEM.match(handler) if not mhd else None
        mreg = recomp_inline.ARM_MEM_REG.match(handler) if (not mhd and not m) else None
        if not (m or mreg or mhd):
            return False, False, 0

        if m:
            op = m.group(1)
            post = bool(m.group(2))
            wb = post or bool(opc & (1 << 21))
            if post and (opc & (1 << 21)):
                return False, False, 0  # LDRT/STRT user-mode privilege -> slow_op
            up = bool(opc & (1 << 23))
            imm = opc & 0xFFF
            if wb and rn == 15:
                return False, False, 0
            if not is_load and wb and rd == rn:
                return False, False, 0
            # Literal pool fastpath!
            if op == 'LDR' and rn == 15 and not post and not wb:
                ad = (pc_val + (imm if up else -imm)) & 0xFFFFFFFF
                if rd != 15 and self.emit_lit_load(out, ad, rd):
                    return True, False, 2
            rn_s = emit_load_reg(out, rn, 'r12', pc_val)
            if post:
                if rn_s != 'r12':
                    out.append(f'    mov     r12, {rn_s}')
                if imm:
                    self._emit_add_imm(out, 'r11', rn_s, imm, up)
                    if not (is_load and rd == rn):
                        emit_store_reg(out, rn, 'r11')
            else:
                if imm:
                    self._emit_add_imm(out, 'r12', rn_s, imm, up)
                elif rn_s != 'r12':
                    out.append(f'    mov     r12, {rn_s}')
                if wb and not (is_load and rd == rn):
                    emit_store_reg(out, rn, 'r12')
        elif mreg:
            op = mreg.group(1)
            post = bool(mreg.group(2))
            sh_name = mreg.group(3).lower()
            wb = post or bool(opc & (1 << 21))
            if post and (opc & (1 << 21)):
                return False, False, 0
            up = bool(opc & (1 << 23))
            rm = opc & 0xF
            sh_n = (opc >> 7) & 0x1F
            if rm == 15 or (wb and rn == 15) or (not is_load and wb and rd == rn):
                return False, False, 0
            rn_s = emit_load_reg(out, rn, 'r12', pc_val)
            rm_s = emit_load_reg(out, rm, 'r11', pc_val)
            sh_idx = SHIFT_NAMES.index(sh_name)
            sh_expr = self._fmt_shift_imm(rm_s, sh_idx, sh_n)
            add_op = 'add' if up else 'sub'
            if post:
                if rn_s != 'r12':
                    out.append(f'    mov     r12, {rn_s}')
                out.append(f'    {add_op}     lr, {rn_s}, {sh_expr}')
                if not (is_load and rd == rn):
                    emit_store_reg(out, rn, 'lr')
            else:
                out.append(f'    {add_op}     r12, {rn_s}, {sh_expr}')
                if wb and not (is_load and rd == rn):
                    emit_store_reg(out, rn, 'r12')
        else:  # mhd: STRH / LDRH / LDRSB / LDRSH
            op = mhd.group(1)
            post = bool(mhd.group(2))
            is_imm = (mhd.group(3) == 'IMM')
            wb = post or bool(opc & (1 << 21))
            up = bool(opc & (1 << 23))
            if (wb and rn == 15) or (not is_load and wb and rd == rn):
                return False, False, 0
            rn_s = emit_load_reg(out, rn, 'r12', pc_val)
            if is_imm:
                imm = ((opc >> 4) & 0xF0) | (opc & 0xF)
                if post:
                    if rn_s != 'r12':
                        out.append(f'    mov     r12, {rn_s}')
                    if imm:
                        self._emit_add_imm(out, 'r11', rn_s, imm, up)
                        if not (is_load and rd == rn):
                            emit_store_reg(out, rn, 'r11')
                else:
                    if imm:
                        self._emit_add_imm(out, 'r12', rn_s, imm, up)
                    elif rn_s != 'r12':
                        out.append(f'    mov     r12, {rn_s}')
                    if wb and not (is_load and rd == rn):
                        emit_store_reg(out, rn, 'r12')
            else:
                rm = opc & 0xF
                if rm == 15:
                    return False, False, 0
                rm_s = emit_load_reg(out, rm, 'r11', pc_val)
                add_op = 'add' if up else 'sub'
                if post:
                    if rn_s != 'r12':
                        out.append(f'    mov     r12, {rn_s}')
                    out.append(f'    {add_op}     lr, {rn_s}, {rm_s}')
                    if not (is_load and rd == rn):
                        emit_store_reg(out, rn, 'lr')
                else:
                    out.append(f'    {add_op}     r12, {rn_s}, {rm_s}')
                    if wb and not (is_load and rd == rn):
                        emit_store_reg(out, rn, 'r12')

        size_bits = 32 if op in ('LDR', 'STR') else (16 if op in ('LDRH', 'STRH', 'LDRSH') else 8)
        is_signed = op in ('LDRSH', 'LDRSB')
        rn_is_sp = (rn == 13)
        if is_load:
            dst = f'r{rd}' if rd < 8 else 'r12'
            self.emit_fast_load(out, a, dst, size_bits, is_signed, op == 'LDR', rn_is_sp, flags_live)
            if rd == 15:
                emit_sub_r8(out, pending_cyc + 5)
                out.append('    b       rc_asm_indirect')
                return True, True, 0
            emit_store_reg(out, rd, dst)
            return True, False, 2
        else:
            val_arg = f'r{rd}' if rd < 8 else rd
            self.emit_fast_store(out, a, next_pc, val_arg, size_bits, rn_is_sp, flags_live)
            return True, False, 2

    def _emit_add_imm(self, out, dst, src, imm, up):
        op = 'add' if up else 'sub'
        if encode_arm_imm(imm) is not None:
            out.append(f'    {op}     {dst}, {src}, #0x{imm:X}')
        else:
            lo = imm & 0xFF
            hi = imm & ~0xFF
            out.append(f'    {op}     {dst}, {src}, #0x{hi:X}')
            if lo:
                out.append(f'    {op}     {dst}, {dst}, #0x{lo:X}')

    def _emit_dtcm_stm_burst(self, out, rlist, next_pc_thumb, flags_live):
        """Inline hardware STMIA burst into DTCM (0x027E0000..0x027E3FBF) for SP pushes."""
        slow_lbl = self.new_stub('stm')
        done_lbl = self.new_stub('stmdone')
        cnt = bin(rlist).count('1')
        lo_regs = [f'r{r}' for r in range(8) if rlist & (1 << r)]
        hi_regs = [r for r in range(8, 15) if rlist & (1 << r)]
        if flags_live:
            out.append('    mrs     lr, cpsr')
            out.append('    str     lr, [sp]')
        out.append('    sub     r11, r12, #0x02000000')
        out.append('    sub     r11, r11, #0x007E0000')
        out.append('    ror     r11, r11, #2')
        out.append(f'    movw    lr, #0x{0x1000 - cnt:X}')
        out.append('    cmp     r11, lr')
        out.append(f'    bhi     {slow_lbl}')
        out.append('    ldr     lr, [sp, #4]')
        out.append('    add     r11, lr, r11, lsl #2')
        if lo_regs:
            if len(lo_regs) == 1:
                out.append(f'    str     {lo_regs[0]}, [r11], #4')
            else:
                out.append(f'    stmia   r11!, {{{", ".join(lo_regs)}}}')
        for r in hi_regs:
            out.append(f'    ldr     lr, [r9, #{OFF_REGS + r * 4}]')
            out.append('    str     lr, [r11], #4')
        emit_sub_r8(out, cnt)
        if flags_live:
            out.append('    ldr     lr, [sp]')
            out.append('    msr     cpsr_f, lr')
        out.append(f'{done_lbl}:')

        stub = [f'{slow_lbl}:']
        if flags_live:
            stub.append('    ldr     lr, [sp]')
            stub.append('    msr     cpsr_f, lr')
        emit_mov_imm(stub, 'r11', rlist)
        stub.append(f'    bl      {"rc_asm_stm" if flags_live else "rc_asm_stm_nof"}')
        stub.append(f'    .word   0x{next_pc_thumb:08X}')
        stub.append(f'    b       {done_lbl}')
        self.stubs.extend(stub)

    def _emit_dtcm_ldm_burst(self, out, rlist, has_pc, flags_live):
        """Inline hardware LDMIA burst from DTCM (0x027E0000..0x027E3FBF) for SP pops.
        If has_pc is True, returns loaded PC in r12."""
        slow_lbl = self.new_stub('ldm')
        done_lbl = self.new_stub('ldmdone')
        cnt = bin(rlist).count('1')
        lo_regs = [f'r{r}' for r in range(8) if rlist & (1 << r)]
        hi_regs = [r for r in range(8, 15) if rlist & (1 << r)]
        if flags_live:
            out.append('    mrs     lr, cpsr')
            out.append('    str     lr, [sp]')
        out.append('    sub     r11, r12, #0x02000000')
        out.append('    sub     r11, r11, #0x007E0000')
        out.append('    ror     r11, r11, #2')
        out.append(f'    movw    lr, #0x{0x1000 - cnt:X}')
        out.append('    cmp     r11, lr')
        out.append(f'    bhi     {slow_lbl}')
        out.append('    ldr     lr, [sp, #4]')
        out.append('    add     r11, lr, r11, lsl #2')
        if lo_regs:
            if len(lo_regs) == 1:
                out.append(f'    ldr     {lo_regs[0]}, [r11], #4')
            else:
                out.append(f'    ldmia   r11!, {{{", ".join(lo_regs)}}}')
        for r in hi_regs:
            out.append('    ldr     lr, [r11], #4')
            out.append(f'    str     lr, [r9, #{OFF_REGS + r * 4}]')
        if has_pc:
            out.append('    ldr     r12, [r11]')
        emit_sub_r8(out, cnt)
        if flags_live:
            out.append('    ldr     lr, [sp]')
            out.append('    msr     cpsr_f, lr')
        out.append(f'{done_lbl}:')

        stub = [f'{slow_lbl}:']
        if flags_live:
            stub.append('    ldr     lr, [sp]')
            stub.append('    msr     cpsr_f, lr')
        emit_mov_imm(stub, 'r11', rlist)
        ldm_fn = ('rc_asm_ldm_pc' if has_pc else 'rc_asm_ldm') + ('' if flags_live else '_nof')
        stub.append(f'    bl      {ldm_fn}')
        stub.append(f'    b       {done_lbl}')
        self.stubs.extend(stub)

    def _emit_mainram_stm_burst(self, out, rlist, next_pc_thumb, flags_live, ins_a=0):
        """Inline hardware STMIA burst into MainRAM (0x02000000..0x023DFFFF) for non-SP STMs."""
        slow_lbl = self.new_stub('mstm')
        done_lbl = self.new_stub('mstmdone')
        cnt = bin(rlist).count('1')
        lo_regs = [f'r{r}' for r in range(8) if rlist & (1 << r)]
        hi_regs = [r for r in range(8, 15) if rlist & (1 << r)]
        if flags_live:
            out.append('    mrs     lr, cpsr')
            out.append('    str     lr, [sp]')
        out.append('    sub     r11, r12, #0x02000000')
        out.append('    ror     r11, r11, #2')
        emit_mov_imm(out, 'lr', 0x000F8000 - cnt)
        out.append('    cmp     r11, lr')
        out.append(f'    bhi     {slow_lbl}')
        if self._need_smc(ins_a):
            if cnt > 1:
                out.append(f'    add     lr, r11, #{cnt - 1}')
                out.append('    eor     lr, lr, r11')
                out.append('    lsrs    lr, lr, #10')
                out.append(f'    bne     {slow_lbl}')
            self._emit_ram_code_check(out, 10, slow_lbl)
        out.append('    add     r11, r10, r11, lsl #2')
        if lo_regs:
            if len(lo_regs) == 1:
                out.append(f'    str     {lo_regs[0]}, [r11], #4')
            else:
                out.append(f'    stmia   r11!, {{{", ".join(lo_regs)}}}')
        for r in hi_regs:
            out.append(f'    ldr     lr, [r9, #{OFF_REGS + r * 4}]')
            out.append('    str     lr, [r11], #4')
        emit_sub_r8(out, cnt + 2)
        if flags_live:
            out.append('    ldr     lr, [sp]')
            out.append('    msr     cpsr_f, lr')
        out.append(f'{done_lbl}:')

        stub = [f'{slow_lbl}:']
        if flags_live:
            stub.append('    ldr     lr, [sp]')
            stub.append('    msr     cpsr_f, lr')
        emit_mov_imm(stub, 'r11', rlist)
        stub.append(f'    bl      {"rc_asm_stm" if flags_live else "rc_asm_stm_nof"}')
        stub.append(f'    .word   0x{next_pc_thumb:08X}')
        stub.append(f'    b       {done_lbl}')
        self.stubs.extend(stub)

    def _emit_mainram_ldm_burst(self, out, rlist, has_pc, flags_live):
        """Inline hardware LDMIA burst from MainRAM (0x02000000..0x023DFFFF) for non-SP LDMs.
        If has_pc is True, returns loaded PC in r12."""
        slow_lbl = self.new_stub('mldm')
        done_lbl = self.new_stub('mldmdone')
        cnt = bin(rlist).count('1')
        lo_regs = [f'r{r}' for r in range(8) if rlist & (1 << r)]
        hi_regs = [r for r in range(8, 15) if rlist & (1 << r)]
        if flags_live:
            out.append('    mrs     lr, cpsr')
            out.append('    str     lr, [sp]')
        out.append('    sub     r11, r12, #0x02000000')
        out.append('    ror     r11, r11, #2')
        emit_mov_imm(out, 'lr', 0x000F8000 - cnt)
        out.append('    cmp     r11, lr')
        out.append(f'    bhi     {slow_lbl}')
        out.append('    add     r11, r10, r11, lsl #2')
        if lo_regs:
            if len(lo_regs) == 1:
                out.append(f'    ldr     {lo_regs[0]}, [r11], #4')
            else:
                out.append(f'    ldmia   r11!, {{{", ".join(lo_regs)}}}')
        for r in hi_regs:
            out.append('    ldr     lr, [r11], #4')
            out.append(f'    str     lr, [r9, #{OFF_REGS + r * 4}]')
        if has_pc:
            out.append('    ldr     r12, [r11]')
        emit_sub_r8(out, cnt + 2)
        if flags_live:
            out.append('    ldr     lr, [sp]')
            out.append('    msr     cpsr_f, lr')
        out.append(f'{done_lbl}:')

        stub = [f'{slow_lbl}:']
        if flags_live:
            stub.append('    ldr     lr, [sp]')
            stub.append('    msr     cpsr_f, lr')
        emit_mov_imm(stub, 'r11', rlist)
        ldm_fn = ('rc_asm_ldm_pc' if has_pc else 'rc_asm_ldm') + ('' if flags_live else '_nof')
        stub.append(f'    bl      {ldm_fn}')
        stub.append(f'    b       {done_lbl}')
        self.stubs.extend(stub)

    def _emit_arm_ldm_stm(self, out, a, opc, handler, next_pc, pending_cyc, flags_live, ind_fn='rc_asm_indirect'):
        rn = (opc >> 16) & 0xF
        rlist = opc & 0xFFFF
        if rn == 15 or rlist == 0:
            return False, False, 0
        p = bool(opc & (1 << 24))
        u = bool(opc & (1 << 23))
        s = bool(opc & (1 << 22))
        w = bool(opc & (1 << 21))
        cnt = bin(rlist).count('1')
        bytes_sz = cnt * 4

        # Rare ARMv5 edge cases -> slow_op for 100% atomicity
        if s and ((rlist & (1 << 15)) or (w and rn >= 8)):
            return False, False, 0
        if handler == 'A_STM' and ((rlist & (1 << 15)) or (w and (rlist & (1 << rn)))):
            return False, False, 0

        rn_s = emit_load_reg(out, rn, 'r12', 0)
        if u:
            start_off = 4 if p else 0
            wb_off = bytes_sz
        else:
            start_off = -bytes_sz if p else -(bytes_sz - 4)
            wb_off = -bytes_sz

        if start_off >= 0:
            self._emit_add_imm(out, 'r12', rn_s, start_off, True) if start_off else (out.append(f'    mov     r12, {rn_s}') if rn_s != 'r12' else None)
        else:
            self._emit_add_imm(out, 'r12', rn_s, -start_off, False)

        # Apply writeback BEFORE STM/LDM whenever rn is not in rlist (safe on early DMA/IRQ/SMC exit!)
        if w and not (rlist & (1 << rn)):
            if start_off == wb_off:
                # STMFD sp! (-bytes_sz == start_off): r12 ALREADY holds the updated base register!
                emit_store_reg(out, rn, 'r12')
            elif start_off == 0:
                # LDMFD sp! (start_off == 0): r12 holds old base register -> avoid reloading [r9, #OFF_R13]!
                self._emit_add_imm(out, 'r11', 'r12', abs(wb_off), wb_off > 0)
                emit_store_reg(out, rn, 'r11')
            else:
                rn_s2 = emit_load_reg(out, rn, 'r11', 0)
                self._emit_add_imm(out, 'r11', rn_s2, abs(wb_off), wb_off > 0)
                emit_store_reg(out, rn, 'r11')

        if s:
            # User-bank STM^ / LDM^ (e.g. OS_SwitchThread & OS_LoadContext)
            emit_sub_r8(out, pending_cyc)
            emit_mov_imm(out, 'r11', rlist)
            if handler == 'A_STM':
                out.append('    bl      rc_asm_stm_user')
                out.append(f'    .word   0x{next_pc:08X}')
            else:
                out.append('    bl      rc_asm_ldm_user')
            return True, False, 0

        if handler == 'A_STM':
            if rn == 13:
                self._emit_dtcm_stm_burst(out, rlist, next_pc, flags_live)
            else:
                self._emit_mainram_stm_burst(out, rlist, next_pc, flags_live, a)
            return True, False, 0
        else:
            has_pc = bool(rlist & (1 << 15))
            if has_pc:
                if rn == 13:
                    self._emit_dtcm_ldm_burst(out, rlist, True, flags_live)
                else:
                    self._emit_mainram_ldm_burst(out, rlist, True, flags_live)
                emit_sub_r8(out, pending_cyc + 4)
                out.append(f'    b       {ind_fn}')
                return True, True, 0
            else:
                if rn == 13:
                    self._emit_dtcm_ldm_burst(out, rlist, False, flags_live)
                else:
                    self._emit_mainram_ldm_burst(out, rlist, False, flags_live)
                return True, False, 0

    # ---- Thumb Instruction Translator ----
    def emit_thumb_insn(self, out, ins, live_after, taken_after, local, pending_cyc):
        a = ins['a']
        opc = ins['opc']
        handler = ins['handler']
        pc_val = (a + 4) & 0xFFFFFFFF
        next_pc_t = ((a + 2) | 1) & 0xFFFFFFFF
        flags_live = (live_after != recomp_inline.FL_NONE)
        ind_fn = 'rc_asm_indirect' if (taken_after != recomp_inline.FL_NONE) else 'rc_asm_indirect_nof'

        if handler == 'T_BL_SKIP':
            return pending_cyc, False

        if handler == 'T_BL_FUSED':
            ret_lr = ((a + 4) | 1) & 0xFFFFFFFF
            tgt = ins['tgt']
            tgt_thumb = ins['tgt_thumb']
            m_taken = recomp.local_jump_cycles(self.sec.base, tgt, tgt_thumb)
            emit_mov_imm(out, 'r11', ret_lr)
            out.append(f'    str     r11, [r9, #{OFF_R14}]')
            leaf = ins.get('inline_leaf')
            if leaf:
                lkind, limm = leaf
                self.stats['inlined_leaves'] += 1
                cv_live = bool(live_after & (recomp_inline.FL_C | recomp_inline.FL_V))
                if lkind == 'ADD_R0_IMM':
                    out.append(f'    adds    r0, r0, #0x{limm:X}')
                    return pending_cyc + ins['cyc'] + m_taken + 5, False
                elif lkind == 'MOV_R0_IMM':
                    out.append(f'    movs    r0, #0x{limm:X}')
                    return pending_cyc + ins['cyc'] + m_taken + 5, False
                elif lkind == 'BX_LR_NOP':
                    return pending_cyc + ins['cyc'] + m_taken + 4, False
                if limm:
                    out.append(f'    add     r12, r0, #0x{limm:X}')
                else:
                    out.append('    mov     r12, r0')
                if lkind == 'LDR_R0':
                    self.emit_fast_load(out, a, 'r0', 32, False, True, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 6, False
                elif lkind == 'LDRH_R0':
                    self.emit_fast_load(out, a, 'r0', 16, False, False, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 6, False
                elif lkind == 'LDRB_R0':
                    self.emit_fast_load(out, a, 'r0', 8, False, False, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 6, False
                elif lkind == 'STR_R1':
                    self.emit_fast_store(out, a, ret_lr, 'r1', 32, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 6, False
                elif lkind == 'STRH_R1':
                    self.emit_fast_store(out, a, ret_lr, 'r1', 16, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 6, False
                elif lkind == 'STRB_R1':
                    self.emit_fast_store(out, a, ret_lr, 'r1', 8, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 6, False
                elif lkind == 'LDR_AND':
                    self.emit_fast_load(out, a, 'r0', 32, False, True, False, cv_live)
                    out.append('    ands    r0, r0, r1')
                    return pending_cyc + ins['cyc'] + m_taken + 7, False
                elif lkind == 'SETBITS':
                    self.emit_fast_load(out, a, 'r2', 32, False, True, False, cv_live)
                    out.append('    orrs    r1, r1, r2')
                    if limm:
                        out.append(f'    add     r12, r0, #0x{limm:X}')
                    else:
                        out.append('    mov     r12, r0')
                    self.emit_fast_store(out, a, ret_lr, 'r1', 32, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 10, False
                elif lkind == 'CLRBITS':
                    self.emit_fast_load(out, a, 'r2', 32, False, True, False, cv_live)
                    out.append('    mvns    r1, r1')
                    out.append('    ands    r1, r1, r2')
                    if limm:
                        out.append(f'    add     r12, r0, #0x{limm:X}')
                    else:
                        out.append('    mov     r12, r0')
                    self.emit_fast_store(out, a, ret_lr, 'r1', 32, False, flags_live)
                    return pending_cyc + ins['cyc'] + m_taken + 11, False
            dlbl = self.direct_target_label(tgt, tgt_thumb)
            if dlbl:
                if not tgt_thumb:
                    out.append(f'    ldr     r11, [r9, #{OFF_CPSR}]')
                    out.append('    eor     r11, r11, #0x20')
                    out.append(f'    str     r11, [r9, #{OFF_CPSR}]')
                self._emit_backedge_branch(out, pending_cyc + ins['cyc'] + m_taken, dlbl, tgt, tgt_thumb, taken_after != recomp_inline.FL_NONE)
            else:
                emit_sub_r8(out, pending_cyc + ins['cyc'] + m_taken)
                emit_mov_imm(out, 'r12', tgt | (1 if tgt_thumb else 0))
                out.append(f'    b       {ind_fn}')
            return 0, True

        if handler == 'T_BL_LONG_1':
            off1 = recomp.sext(opc & 0x7FF, 11) << 12
            lr_val = (pc_val + off1) & 0xFFFFFFFF
            emit_mov_imm(out, 'r11', lr_val)
            out.append(f'    str     r11, [r9, #{OFF_R14}]')
            return pending_cyc + ins['cyc'], False

        if handler == 'T_BL_LONG_2':
            tgt_thumb = bool(opc & (1 << 12))
            if not tgt_thumb and (opc & 1):
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                return 0, True
            off2 = (opc & 0x7FF) << 1
            out.append(f'    ldr     r12, [r9, #{OFF_R14}]')
            if off2:
                self._emit_add_imm(out, 'r12', 'r12', off2, True)
            if tgt_thumb:
                out.append('    orr     r12, r12, #1')
            else:
                out.append('    bic     r12, r12, #3')
            emit_mov_imm(out, 'r11', next_pc_t)
            out.append(f'    str     r11, [r9, #{OFF_R14}]')
            emit_sub_r8(out, pending_cyc + ins['cyc'] + 3)
            out.append(f'    b       {ind_fn}')
            return 0, True

        if handler == 'T_B':
            tgt = (a + 4 + (recomp.sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
            m_taken = recomp.local_jump_cycles(self.sec.base, tgt, True)
            if ins['kind'] == 'B_LOCAL':
                tidx = local[tgt]
                tot = pending_cyc + m_taken
                if tidx <= ins['i']:
                    self._emit_backedge_branch(out, tot, f'.L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}', tgt, True, flags_live)
                else:
                    emit_sub_r8(out, tot)
                    out.append(f'    b       .L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}')
                return 0, True
            dlbl = self.direct_target_label(tgt, True)
            tot = pending_cyc + m_taken
            if dlbl:
                self._emit_backedge_branch(out, tot, dlbl, tgt, True, taken_after != recomp_inline.FL_NONE)
            else:
                emit_sub_r8(out, tot)
                emit_mov_imm(out, 'r12', tgt | 1)
                out.append(f'    b       {ind_fn}')
            return 0, True

        if handler == 'T_BCOND':
            cc = ARM_COND_LC[(opc >> 8) & 0xF]
            tgt = (a + 4 + (recomp.sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF
            m_taken = recomp.local_jump_cycles(self.sec.base, tgt, True)
            emit_sub_r8(out, pending_cyc)
            if ins['kind'] == 'BCOND_LOCAL':
                tidx = local[tgt]
                if tidx <= ins['i']:
                    skip_lbl = self.new_stub('tbcs')
                    out.append(f'    b{INV_COND[cc]}     {skip_lbl}')
                    self._emit_backedge_branch(out, m_taken, f'.L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}', tgt, True, flags_live)
                    out.append(f'{skip_lbl}:')
                else:
                    out.append(f'    b{cc}     .L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{tidx}')
                return ins['cyc'], False
            dlbl = self.direct_target_label(tgt, True)
            skip_lbl = self.new_stub('tbxe')
            out.append(f'    b{INV_COND[cc]}     {skip_lbl}')
            if dlbl:
                self._emit_backedge_branch(out, m_taken, dlbl, tgt, True, taken_after != recomp_inline.FL_NONE)
            else:
                emit_sub_r8(out, m_taken)
                emit_mov_imm(out, 'r12', tgt | 1)
                out.append(f'    b       {ind_fn}')
            out.append(f'{skip_lbl}:')
            return ins['cyc'], False

        if handler in ('T_BX', 'T_BLX_REG'):
            rm = (opc >> 3) & 0xF
            src = emit_load_reg(out, rm, 'r12', pc_val)
            if src != 'r12':
                out.append(f'    mov     r12, {src}')
            if handler == 'T_BLX_REG':
                emit_mov_imm(out, 'r11', next_pc_t)
                out.append(f'    str     r11, [r9, #{OFF_R14}]')
            emit_sub_r8(out, pending_cyc + 4)
            out.append(f'    b       {ind_fn}')
            return 0, True

        # Shift imm
        if handler in ('T_LSL_IMM', 'T_LSR_IMM', 'T_ASR_IMM'):
            rd = opc & 7
            rs = (opc >> 3) & 7
            s = (opc >> 6) & 0x1F
            sh = {'T_LSL_IMM': 0, 'T_LSR_IMM': 1, 'T_ASR_IMM': 2}[handler]
            op2 = self._fmt_shift_imm(f'r{rs}', sh, s)
            out.append(f'    movs    r{rd}, {op2}')
            return pending_cyc + ins['cyc'], False

        if handler == 'T_ADD_REG_':
            out.append(f'    adds    r{opc & 7}, r{(opc >> 3) & 7}, r{(opc >> 6) & 7}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_SUB_REG_':
            out.append(f'    subs    r{opc & 7}, r{(opc >> 3) & 7}, r{(opc >> 6) & 7}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_ADD_IMM_':
            out.append(f'    adds    r{opc & 7}, r{(opc >> 3) & 7}, #{(opc >> 6) & 7}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_SUB_IMM_':
            out.append(f'    subs    r{opc & 7}, r{(opc >> 3) & 7}, #{(opc >> 6) & 7}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_MOV_IMM':
            out.append(f'    movs    r{(opc >> 8) & 7}, #0x{opc & 0xFF:X}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_CMP_IMM':
            out.append(f'    cmp     r{(opc >> 8) & 7}, #0x{opc & 0xFF:X}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_ADD_IMM':
            r = (opc >> 8) & 7
            out.append(f'    adds    r{r}, r{r}, #0x{opc & 0xFF:X}')
            return pending_cyc + ins['cyc'], False
        if handler == 'T_SUB_IMM':
            r = (opc >> 8) & 7
            out.append(f'    subs    r{r}, r{r}, #0x{opc & 0xFF:X}')
            return pending_cyc + ins['cyc'], False

        # Thumb ALU (0x4000..0x43FF)
        rd, rs = opc & 7, (opc >> 3) & 7
        talu_map = {
            'T_AND_REG': f'    ands    r{rd}, r{rd}, r{rs}',
            'T_EOR_REG': f'    eors    r{rd}, r{rd}, r{rs}',
            'T_LSL_REG': f'    movs    r{rd}, r{rd}, lsl r{rs}',
            'T_LSR_REG': f'    movs    r{rd}, r{rd}, lsr r{rs}',
            'T_ASR_REG': f'    movs    r{rd}, r{rd}, asr r{rs}',
            'T_ADC_REG': f'    adcs    r{rd}, r{rd}, r{rs}',
            'T_SBC_REG': f'    sbcs    r{rd}, r{rd}, r{rs}',
            'T_ROR_REG': f'    movs    r{rd}, r{rd}, ror r{rs}',
            'T_TST_REG': f'    tst     r{rd}, r{rs}',
            'T_NEG_REG': f'    rsbs    r{rd}, r{rs}, #0',
            'T_CMP_REG': f'    cmp     r{rd}, r{rs}',
            'T_CMN_REG': f'    cmn     r{rd}, r{rs}',
            'T_ORR_REG': f'    orrs    r{rd}, r{rd}, r{rs}',
            'T_MUL_REG': f'    muls    r{rd}, r{rs}, r{rd}',
            'T_BIC_REG': f'    bics    r{rd}, r{rd}, r{rs}',
            'T_MVN_REG': f'    mvns    r{rd}, r{rs}',
        }
        if handler in talu_map:
            out.append(talu_map[handler])
            extra = 2 if handler == 'T_MUL_REG' else (1 if handler in ('T_LSL_REG', 'T_LSR_REG', 'T_ASR_REG', 'T_ROR_REG') else 0)
            return pending_cyc + ins['cyc'] + extra, False

        # Hi-reg ops
        if handler == 'T_ADD_HIREG':
            hrd = (opc & 7) | ((opc >> 4) & 8)
            hrs = (opc >> 3) & 0xF
            a_s = emit_load_reg(out, hrd, 'r11', pc_val)
            b_s = emit_load_reg(out, hrs, 'r12', pc_val)
            dst = f'r{hrd}' if hrd < 8 else 'r12'
            out.append(f'    add     {dst}, {a_s}, {b_s}')
            if hrd == 15:
                out.append('    orr     r12, r12, #1')
                emit_sub_r8(out, pending_cyc + 4)
                out.append('    b       rc_asm_indirect')
                return 0, True
            emit_store_reg(out, hrd, dst)
            return pending_cyc + ins['cyc'], False

        if handler == 'T_CMP_HIREG':
            hrd = (opc & 7) | ((opc >> 4) & 8)
            hrs = (opc >> 3) & 0xF
            a_s = emit_load_reg(out, hrd, 'r11', pc_val)
            b_s = emit_load_reg(out, hrs, 'r12', pc_val)
            out.append(f'    cmp     {a_s}, {b_s}')
            return pending_cyc + ins['cyc'], False

        if handler == 'T_MOV_HIREG':
            hrd = (opc & 7) | ((opc >> 4) & 8)
            hrs = (opc >> 3) & 0xF
            b_s = emit_load_reg(out, hrs, 'r12', pc_val)
            if hrd == 15:
                if b_s != 'r12':
                    out.append(f'    mov     r12, {b_s}')
                out.append('    orr     r12, r12, #1')
                emit_sub_r8(out, pending_cyc + 4)
                out.append('    b       rc_asm_indirect')
                return 0, True
            emit_store_reg(out, hrd, b_s)
            return pending_cyc + ins['cyc'], False

        # PC-relative literal pool load
        if handler == 'T_LDR_PCREL':
            trd = (opc >> 8) & 7
            ad = ((pc_val & ~3) + ((opc & 0xFF) << 2)) & 0xFFFFFFFF
            if self.emit_lit_load(out, ad, trd):
                return pending_cyc + ins['cyc'] + 2, False
            emit_mov_imm(out, 'r12', ad)
            self.emit_fast_load(out, a, f'r{trd}', 32, False, True, False, flags_live)
            return pending_cyc + ins['cyc'] + 2, False

        # Thumb reg-offset loads/stores
        t_reg_mem = {
            'T_STR_REG': (False, 32, False), 'T_STRH_REG': (False, 16, False), 'T_STRB_REG': (False, 8, False),
            'T_LDR_REG': (True, 32, False), 'T_LDRH_REG': (True, 16, False), 'T_LDRB_REG': (True, 8, False),
            'T_LDRSB_REG': (True, 8, True), 'T_LDRSH_REG': (True, 16, True),
        }
        if handler in t_reg_mem:
            is_ld, sz, sgn = t_reg_mem[handler]
            trd, trb, tro = opc & 7, (opc >> 3) & 7, (opc >> 6) & 7
            out.append(f'    add     r12, r{trb}, r{tro}')
            if is_ld:
                self.emit_fast_load(out, a, f'r{trd}', sz, sgn, sz == 32, False, flags_live)
            else:
                self.emit_fast_store(out, a, next_pc_t, f'r{trd}', sz, False, flags_live)
            return pending_cyc + ins['cyc'] + 2, False

        # Thumb imm-offset loads/stores
        t_imm_mem = {
            'T_STR_IMM': (False, 32, 2), 'T_LDR_IMM': (True, 32, 2),
            'T_STRB_IMM': (False, 8, 0), 'T_LDRB_IMM': (True, 8, 0),
            'T_STRH_IMM': (False, 16, 1), 'T_LDRH_IMM': (True, 16, 1),
        }
        if handler in t_imm_mem:
            is_ld, sz, sh = t_imm_mem[handler]
            trd, trb = opc & 7, (opc >> 3) & 7
            imm = ((opc >> 6) & 0x1F) << sh
            if imm:
                out.append(f'    add     r12, r{trb}, #{imm}')
            else:
                out.append(f'    mov     r12, r{trb}')
            if is_ld:
                self.emit_fast_load(out, a, f'r{trd}', sz, False, sz == 32, False, flags_live)
            else:
                self.emit_fast_store(out, a, next_pc_t, f'r{trd}', sz, False, flags_live)
            return pending_cyc + ins['cyc'] + 2, False

        # Thumb SP-relative load/store (DTCM fastpath!)
        if handler in ('T_STR_SPREL', 'T_LDR_SPREL'):
            trd = (opc >> 8) & 7
            imm = (opc & 0xFF) << 2
            out.append(f'    ldr     r12, [r9, #{OFF_R13}]')
            if imm:
                self._emit_add_imm(out, 'r12', 'r12', imm, True)
            if handler == 'T_LDR_SPREL':
                self.emit_fast_load(out, a, f'r{trd}', 32, False, True, True, flags_live)
            else:
                self.emit_fast_store(out, a, next_pc_t, f'r{trd}', 32, True, flags_live)
            return pending_cyc + ins['cyc'] + 2, False

        if handler == 'T_ADD_PCREL':
            trd = (opc >> 8) & 7
            imm = (opc & 0xFF) << 2
            emit_mov_imm(out, f'r{trd}', ((pc_val & ~3) + imm) & 0xFFFFFFFF)
            return pending_cyc + ins['cyc'], False

        if handler == 'T_ADD_SPREL':
            trd = (opc >> 8) & 7
            imm = (opc & 0xFF) << 2
            out.append(f'    ldr     r11, [r9, #{OFF_R13}]')
            self._emit_add_imm(out, f'r{trd}', 'r11', imm, True) if imm else out.append(f'    mov     r{trd}, r11')
            return pending_cyc + ins['cyc'], False

        if handler == 'T_ADD_SP':
            imm = (opc & 0x7F) << 2
            neg = bool(opc & 0x80)
            out.append(f'    ldr     r11, [r9, #{OFF_R13}]')
            if imm:
                self._emit_add_imm(out, 'r11', 'r11', imm, not neg)
                out.append(f'    str     r11, [r9, #{OFF_R13}]')
            return pending_cyc + ins['cyc'], False

        if handler == 'T_PUSH':
            rlist = (opc & 0xFF) | (0x4000 if (opc & 0x100) else 0)
            if rlist == 0:
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                return 0, True
            bytes_sz = bin(rlist).count('1') * 4
            out.append(f'    ldr     r12, [r9, #{OFF_R13}]')
            out.append(f'    sub     r12, r12, #{bytes_sz}')
            out.append(f'    str     r12, [r9, #{OFF_R13}]')
            self._emit_dtcm_stm_burst(out, rlist, next_pc_t, flags_live)
            return pending_cyc, False

        if handler == 'T_POP':
            rlist = (opc & 0xFF) | (0x8000 if (opc & 0x100) else 0)
            if rlist == 0:
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                return 0, True
            bytes_sz = bin(rlist).count('1') * 4
            out.append(f'    ldr     r12, [r9, #{OFF_R13}]')
            out.append(f'    add     r11, r12, #{bytes_sz}')
            out.append(f'    str     r11, [r9, #{OFF_R13}]')
            if rlist & 0x8000:
                self._emit_dtcm_ldm_burst(out, rlist, True, flags_live)
                emit_sub_r8(out, pending_cyc + 4)
                out.append(f'    b       {ind_fn}')
                return 0, True
            self._emit_dtcm_ldm_burst(out, rlist, False, flags_live)
            return pending_cyc, False

        if handler in ('T_LDMIA', 'T_STMIA'):
            rb = (opc >> 8) & 7
            rlist = opc & 0xFF
            if rlist == 0 or (handler == 'T_STMIA' and (rlist & (1 << rb))):
                emit_sub_r8(out, pending_cyc)
                self.emit_slow_op(out, a, handler)
                return 0, True
            bytes_sz = bin(rlist).count('1') * 4
            out.append(f'    mov     r12, r{rb}')
            if handler == 'T_STMIA':
                out.append(f'    add     r{rb}, r{rb}, #{bytes_sz}')
                self._emit_mainram_stm_burst(out, rlist, next_pc_t, flags_live, a)
            else:
                if not (rlist & (1 << rb)):
                    out.append(f'    add     r{rb}, r{rb}, #{bytes_sz}')
                self._emit_mainram_ldm_burst(out, rlist, False, flags_live)
            return pending_cyc, False

        # Fallback for any remaining rare Thumb opcode (T_SVC, T_BKPT, T_BL_LONG_1/2 standalone, etc.)
        emit_sub_r8(out, pending_cyc)
        self.emit_slow_op(out, a, handler)
        return 0, True

    def emit_chunk(self):
        insns, local = self.decode_all()
        n = len(insns)
        is_sys_sec = (self.sec.base < 0x02000000 or self.sec.base >= 0xFFFF0000)
        live_out, taken_live, falloff_live = compute_flag_liveness(
            insns, local, self.thumb, self.cend, self.entry_live, self.ret_live_sec, is_sys_sec
        )
        local_tgts = {local[ins['tgt']] for ins in insns if ins['kind'] in ('B_LOCAL', 'BCOND_LOCAL')}
        ext_tgts = {i for i in range(n) if (self.addr + i * self.step) in self.sec_targets}
        ext_tgts |= {i for i in range(n) if (self.sec.index, self.thumb, self.addr + i * self.step) in self.valid_direct}
        # Basic-block leaders where pending_cyc must be flushed before the instruction:
        # L0, every branch target, every HLE/loop/skipcard, and every resume PC after a
        # call / slow_op / store / STM (whose slow stub can exit to RecompRun at next_pc).
        leaders = set(ext_tgts) | set(local_tgts) | {0}
        for i, ins in enumerate(insns):
            if ins['hle_fn'] or ins['loop_sc'] or ins['skipcard']:
                leaders.add(i)
            if ins['kind'] in ('JUMP', 'SLOW'):
                if i + 1 < n:
                    leaders.add(i + 1)
            elif ins['kind'] == 'MEM' and any(k in ins['handler'] for k in ('STR', 'STM', 'PUSH')):
                if i + 1 < n:
                    leaders.add(i + 1)
            elif ins['kind'] == 'T_BL_FUSED':
                if i + 2 < n:
                    leaders.add(i + 2)
        leaders = {i for i in leaders if insns[i]['kind'] != 'SKIP'}

        fn = f'rc_s{self.sec.index}_{self.addr:08X}'
        mfn = mangle_chunk(fn)
        tbl_lbl = f'.Ltbl_{self.sec.index}_{self.mode_ch}_{self.addr:08X}'
        out = [
            f'    .global {mfn}',
            f'    .type   {mfn}, %function',
            '    .align  2',
            f'{mfn}:',
            f'    adr     r2, {tbl_lbl}',
            '    b       rc_asm_dispatch_entry',
            f'{tbl_lbl}:',
            f'    .word   0x{self.addr:08X}',
            f'    .word   {n}',
            f'    .word   {1 if self.thumb else 0}',
        ]
        # Compact 16-bit word-offset table for EVERY non-SKIP instruction (enables
        # instant entry on BL returns, slow_op/slow_dw resumes, and IRQ returns!).
        for i in range(n):
            if insns[i]['kind'] != 'SKIP':
                out.append(f'    .hword  (.L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{i} - {tbl_lbl}) >> 2')
            else:
                out.append('    .hword  0')
        out.append('    .align  2')

        pending_cyc = 0
        terminated = False
        for i, ins in enumerate(insns):
            if ins['kind'] == 'SKIP':
                continue
            is_leader = (i in leaders)
            if is_leader:
                if not terminated and pending_cyc > 0:
                    emit_sub_r8(out, pending_cyc)
                    pending_cyc = 0
                terminated = False
            if (self.sec.index, self.thumb, ins['a']) in self.valid_direct:
                out.append(f'@@DIR_{self.sec.index}_{self.mode_ch}_{ins["a"]:08X}@@')
            out.append(f'.L_s{self.sec.index}_{self.mode_ch}_{self.addr:08X}_{i}:')

            if not self.is_fixed:
                emit_sub_r8(out, pending_cyc)
                pending_cyc = 0
                self.emit_slow_op(out, ins['a'], ins['handler'])
                terminated = True
                continue

            # The field HBlank dispatcher calls two mutable function pointers.
            # Its empty callback is in this same guarded chunk. Match every
            # instruction, including the callback itself, before emitting the shortcut.
            fld_hb_addr = (0x021EF47C if recomp.HLE_GAME == 'platinum' else 0x021FB594) + self.field_shift
            fld_hb_sec = 'OVY_5' if recomp.HLE_GAME == 'platinum' else 'field'
            if (i == 0 and self.thumb and self.addr == fld_hb_addr and
                    self.cend >= fld_hb_addr + 0x1E and self.sec.name == fld_hb_sec and
                    self.sec.image[self.addr-self.sec.base:self.addr-self.sec.base+30] ==
                    bytes.fromhex('70b5051c00262c1da968ea68201c9047761c0c350c34022ef6db70bd7047')):
                chunk_id = self.chunk_idx.lookup_in_sec(self.sec.index, self.addr, True)[0]
                emit_mov_imm(out, 'r12', chunk_id)
                out.append('    bl      rc_asm_field_empty_hblank')

            if ins['hle_fn']:
                emit_sub_r8(out, pending_cyc)
                pending_cyc = 0
                asm_hle = ins['hle_fn'] if ins['hle_fn'].startswith('rc_asm_hle_') else (
                    ASM_INLINE_HLES.get(ins['hle_fn']) or ASM_INLINE_HLES_KEEPF.get(ins['hle_fn']))
                if asm_hle:
                    out.append(f'    bl      {asm_hle}')
                else:
                    out.append(f'    movw    r12, #:lower16:{ins["hle_fn"]}')
                    out.append(f'    movt    r12, #:upper16:{ins["hle_fn"]}')
                    hle_tramp = 'rc_asm_try_hle_nof' if ins['hle_fn'] in NOF_CPP_HLES else 'rc_asm_try_hle'
                    out.append(f'    bl      {hle_tramp}')
            if ins['loop_sc']:
                emit_sub_r8(out, pending_cyc)
                pending_cyc = 0
                out.append('    bl      rc_asm_try_loop')
                out.append(f'    .word   0x{ins["a"]:08X}')
                out.append(f'    .word   0x{self.cend:08X}')
                out.append(f'    .word   {LOOP_ENUM[ins["loop_sc"]]}')
            if ins['skipcard']:
                emit_sub_r8(out, pending_cyc)
                pending_cyc = 0
                out.append('    bl      rc_asm_skipcard')
                out.append(f'    .word   0x{ins["a"]:08X}')

            if self.thumb:
                pending_cyc, terminated = self.emit_thumb_insn(out, ins, live_out[i], taken_live[i], local, pending_cyc)
            else:
                pending_cyc, terminated = self.emit_arm_insn(out, ins, live_out[i], taken_live[i], local, pending_cyc)

        if not terminated:
            # Chunk falls off the end into cend
            dlbl = self.direct_target_label(self.cend, self.thumb)
            fall_ind = 'rc_asm_indirect' if (falloff_live != recomp_inline.FL_NONE) else 'rc_asm_indirect_nof'
            if dlbl:
                self._emit_backedge_branch(out, pending_cyc, dlbl, self.cend, self.thumb, falloff_live != recomp_inline.FL_NONE)
            else:
                emit_sub_r8(out, pending_cyc)
                emit_mov_imm(out, 'r12', self.cend | (1 if self.thumb else 0))
                out.append(f'    b       {fall_ind}')

        hot_txt = '\n'.join(out) + '\n'
        stub_txt = ('\n'.join(self.stubs) + '\n') if self.stubs else ''
        return hot_txt, stub_txt, n


def main():
    ap = argparse.ArgumentParser(description='Generate direct ARMv7-A .S AOT recompiled chunks for PS Vita.')
    ap.add_argument('melonds_src')
    ap.add_argument('out_dir')
    ap.add_argument('--rom', required=True)
    ap.add_argument('--layout', required=True)
    ap.add_argument('--apps-table', default='gen/apps_table.cpp')
    ap.add_argument('--main-shift', type=int, default=0)
    ap.add_argument('--field-shift', type=int, default=0)
    ap.add_argument('--max-instrs', type=int, default=12000)
    args = ap.parse_args()

    probed_main = set()
    if args.apps_table and os.path.exists(args.apps_table):
        txt = open(args.apps_table).read()
        # Exclude ALL probed MainRAM addresses (both main and DIRECT_OVERLAYS) from direct branch bypass
        probed_main = {int(x, 16) for x in re.findall(r'0x(02[0-3][0-9A-Fa-f]{5})u', txt)}

    arm_tbl, thumb_tbl = recomp.parse_instr_tables(os.path.join(args.melonds_src, 'ARM_InstrTable.h'))
    sections = recomp.load_sections_from_layout(args.layout, args.rom)
    sections.append(recomp.bios_section(args.melonds_src))
    for idx, sec in enumerate(sections):
        sec.index = idx

    global DIRECT_OVERLAYS, HOT_DIRECT_CALLERS
    if recomp.HLE_GAME == 'platinum':
        DIRECT_OVERLAYS = set(DIRECT_OVERLAYS_PT)
        HOT_DIRECT_CALLERS = {
            sec.index for sec in sections
            if sec.name in ('main', 'ITCM', 'bios9') or sec.name in DIRECT_OVERLAYS_PT
        }
    else:
        HOT_DIRECT_CALLERS = set(HOT_DIRECT_CALLERS) | {
            sec.index for sec in sections
            if sec.name in ('sgp_reserve',)
        }

    chunk_idx = recomp.ChunkIndex(sections)
    all_targets = recomp.collect_all_targets(sections, arm_tbl, thumb_tbl, chunk_idx)
    entry_live, ret_live = compute_global_flag_liveness(sections, arm_tbl, thumb_tbl, args.main_shift)
    # Compile all fixed sections (0..N-1) + bios9 cleanly into direct .arm .S!
    asm_sections = {sec.index for sec in sections if sec.base < 0xFFFF0000}
    tiny_leaves = scan_tiny_thumb_leaves(sections[0], probed_main) if sections else {}

    # Skip boot/autoload, probed addresses, and the second half of fused BLs.
    valid_direct = set()  # (section, thumb, guest_addr)
    used_direct = set()
    sgp_reserve_idx = next((sec.index for sec in sections if sec.name == 'sgp_reserve'), None)
    # Round up past every overlay/main executable range before bypassing MainRAM code-page checks.
    # Exclude permanent immutable sgp_reserve (0x023C8000..0x023E0000) so code_limit stays below
    # 0x003E0000 and preserves the fast MainRAM heap store bypass for all game stores.
    code_end = max((end for sec in sections if sec.name != 'sgp_reserve'
                    for _, end, _ in sec.ranges
                    if 0x02000000 < end <= 0x02400000), default=0x02400000)
    code_limit = ((code_end + 0xFFFF) & ~0xFFFF) - 0x02000000
    for sec in sections:
        if sec.index != 0 and sec.name not in DIRECT_OVERLAYS and sec.name != 'sgp_reserve':
            continue
        sec_tgts = all_targets[sec.index]
        for r_start, r_end, thumb in sec.ranges:
            step = 2 if thumb else 4
            a = r_start
            while a < r_end:
                cend = min(r_end, a + recomp.CHUNK_MAX * step)
                n = (cend - a) // step
                skip_set = set()
                if thumb:
                    img = sec.image
                    base = sec.base
                    k = 0
                    while k < n:
                        ak = a + k * 2
                        opc = struct.unpack_from('<H', img, ak - base)[0]
                        if thumb_tbl[(opc >> 6) & 0x3FF] == 'T_BL_LONG_1' and k + 1 < n:
                            opc2 = struct.unpack_from('<H', img, ak + 2 - base)[0]
                            if thumb_tbl[(opc2 >> 6) & 0x3FF] == 'T_BL_LONG_2' and ((opc2 & (1 << 12)) or not (opc2 & 1)):
                                skip_set.add(k + 1)
                                k += 2
                                continue
                        k += 1
                for k in range(n):
                    if k in skip_set:
                        continue
                    ak = a + k * step
                    if (sec.index == 0 and ak < 0x02004000) or ak in probed_main:
                        continue
                    if k == 0 or ak in sec_tgts or ak in sec.named:
                        valid_direct.add((sec.index, thumb, ak))
                a = cend

    final_dir = args.out_dir
    tmp_dir = final_dir + '.tmp'
    if os.path.exists(tmp_dir):
        shutil.rmtree(tmp_dir)
    os.makedirs(tmp_dir, exist_ok=True)

    header = (
        '    .syntax unified\n'
        '    .arch armv7-a\n'
        '    .fpu neon\n'
        '    .arm\n'
        '    .text\n\n'
    )

    files = []
    cur_parts = [header]
    cur_stubs = []
    cur_insns = 0
    cur_has_direct = False
    file_idx = 0
    total_insns = 0
    total_chunks = 0
    total_slow = 0
    total_inlined_leaves = 0
    sec_files = {}  # sec.index -> set of file indices
    direct_deferred = []  # (name, full_text) finalized after all callers populate used_direct

    def flush_file():
        nonlocal cur_parts, cur_stubs, cur_insns, cur_has_direct, file_idx
        if len(cur_parts) <= 1:
            return
        name = f'rc_arm7_{file_idx:03d}.S'
        body = '\n'.join(cur_parts)
        if cur_stubs:
            body += '\n@ ---- Cold slow-path stubs (packed at end of file for L1 I-cache density) ----\n' + '\n'.join(cur_stubs)
        if cur_has_direct:
            direct_deferred.append((name, body))
        else:
            with open(os.path.join(tmp_dir, name), 'w') as f:
                f.write(body)
        files.append(name)
        file_idx += 1
        cur_parts = [header]
        cur_stubs = []
        cur_insns = 0
        cur_has_direct = False

    if recomp.HLE_GAME == 'platinum':
        hot_secs = {
            sec.index for sec in sections
            if sec.name in ('main', 'ITCM', 'bios9') or sec.name in DIRECT_OVERLAYS_PT
        }
        flush_boundaries = set(hot_secs) | {si + 1 for si in hot_secs}
    else:
        bios_idx = next((sec.index for sec in sections if sec.name == 'bios9'), len(sections) - 1)
        extra_hot = {
            sec.index for sec in sections
            if sec.name == 'sgp_reserve' or (sec.name == 'options_app' and len(sec.image) > 16384)
        }
        hot_secs = {0, 1, 2, 3, 4, 12, 14, 27, 29, 60, bios_idx} | extra_hot
        flush_boundaries = {1, 2, 4, 12, 13, 14, 15, 27, 28, 29, 30, 60, 61, bios_idx} | extra_hot | {si + 1 for si in extra_hot}

    for sec in sections:
        sec_targets = all_targets[sec.index]
        # Start a fresh file on major hot/cold section boundaries for clean linker placement
        if sec.index in flush_boundaries:
            flush_file()
        for r_start, r_end, thumb in sec.ranges:
            step = 2 if thumb else 4
            a = r_start
            while a < r_end:
                cend = min(r_end, a + recomp.CHUNK_MAX * step)
                em = Arm7Emitter(sec, a, cend, thumb, arm_tbl, thumb_tbl, chunk_idx, sec_targets, asm_sections, valid_direct, used_direct, probed_main, entry_live, ret_live[sec.index], code_limit, tiny_leaves, args.main_shift, args.field_shift, sgp_reserve_idx)
                hot_txt, stub_txt, cnt = em.emit_chunk()
                total_slow += em.stats['slow']
                total_inlined_leaves += em.stats['inlined_leaves']
                if cur_insns > 0 and cur_insns + cnt > args.max_instrs:
                    flush_file()
                sec_files.setdefault(sec.index, set()).add(file_idx)
                if sec.index == 0 or sec.name in DIRECT_OVERLAYS or sec.name == 'sgp_reserve':
                    cur_has_direct = True
                cur_parts.append(hot_txt)
                if stub_txt:
                    cur_stubs.append(stub_txt)
                cur_insns += cnt
                total_insns += cnt
                total_chunks += 1
                a = cend
    flush_file()

    # Emit global symbols only for entries actually referenced by direct branches.
    dir_re = re.compile(r'^@@DIR_(\d+)_([ta])_([0-9A-F]{8})@@\n', re.MULTILINE)
    def repl_dir(m):
        sec, mc, hx = m.groups()
        if (int(sec), mc == 't', int(hx, 16)) in used_direct:
            lbl = f'rc_dir_s{sec}_{mc}_{hx}'
            return f'    .global {lbl}\n{lbl}:\n'
        return ''
    for name, body in direct_deferred:
        with open(os.path.join(tmp_dir, name), 'w') as f:
            f.write(dir_re.sub(repl_dir, body))

    # Emit sources_arm7.cmake splitting COLD_A + HOT + COLD_B so HOT & rc_arm7_rt.S sit dead-center
    # inside the ±32 MB ARM branch reach of the entire binary (zero linker veneers!).
    hot_file_idxs = set()
    for si in hot_secs:
        hot_file_idxs |= sec_files.get(si, set())
    cold_list = [name for idx, name in enumerate(files) if idx not in hot_file_idxs]
    mid = len(cold_list) // 2
    with open(os.path.join(tmp_dir, 'sources_arm7.cmake'), 'w') as f:
        f.write('set(RC_ARM7_COLD_PRE_SOURCES\n')
        for name in cold_list[:mid]:
            f.write(f'    "${{CMAKE_CURRENT_LIST_DIR}}/{name}"\n')
        f.write(')\nset(RC_ARM7_HOT_SOURCES\n')
        for idx, name in enumerate(files):
            if idx in hot_file_idxs:
                f.write(f'    "${{CMAKE_CURRENT_LIST_DIR}}/{name}"\n')
        f.write(')\nset(RC_ARM7_COLD_POST_SOURCES\n')
        for name in cold_list[mid:]:
            f.write(f'    "${{CMAKE_CURRENT_LIST_DIR}}/{name}"\n')
        f.write(')\n')

    # Sync tmp_dir -> final_dir
    os.makedirs(final_dir, exist_ok=True)
    fresh = set(os.listdir(tmp_dir))
    changed = 0
    for f in os.listdir(final_dir):
        if f not in fresh:
            os.remove(os.path.join(final_dir, f))
            changed += 1
    for f in fresh:
        a, b = os.path.join(tmp_dir, f), os.path.join(final_dir, f)
        if os.path.exists(b) and filecmp.cmp(a, b, shallow=False):
            continue
        shutil.move(a, b)
        changed += 1
    shutil.rmtree(tmp_dir)
    print(f'[recomp_arm7] {len(sections)} sections, {total_chunks} chunks, {total_insns} insns '
          f'({total_slow} slow fallbacks = {100.0 * total_slow / total_insns:.2f}%, {total_inlined_leaves} inlined leaves from {len(tiny_leaves)} helpers), '
          f'{len(files)} .S files ({len(hot_file_idxs)} hot, {len(files) - len(hot_file_idxs)} cold), {changed} changed')


if __name__ == '__main__':
    main()
