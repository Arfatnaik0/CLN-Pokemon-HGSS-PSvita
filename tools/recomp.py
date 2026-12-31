#!/usr/bin/env python3
# Modified 2026-12-22 for the PS Vita single-screen port (Pokemon Platinum HLE_GAME/ARM_HLE_PT tables).
"""Static recompiler for the pokeheartgold ARM9 build output.

Reads the linked NEF (for section addresses and $a/$t/$d mapping symbols) or
--rom + --layout, and emits validated C++ chunks with:
- Zero per-instruction fetch/guard overhead inside page-verified cached chunks
- Coalesced straight-line pure-ALU basic blocks with single head budget checks
- Backward dead-flag (NZCV) liveness elimination inside coalesced blocks
- Inline PC-relative literal pool loads (MainRAM & ITCM)
- Fused T_BL_LONG_1+2, direct & indirect tail-call chunk chaining
- Fused return-value memory/cycle helpers, burst LDM/STM, and inline system/IRQ ops
"""
import argparse
import bisect
import collections
import filecmp
import os
import re
import shutil
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import recomp_inline

try:
    from elftools.elf.elffile import ELFFile
except ImportError:
    ELFFile = None

CHUNK_MAX = 256
FILE_MAX = 24000
ARM_COND = ['EQ', 'NE', 'CS', 'CC', 'MI', 'PL', 'VS', 'VC', 'HI', 'LS', 'GE', 'LT', 'GT', 'LE']

ARM_LOOPS = {
    0xE15C0002: [('Copy16', (0xBA000000, 0xEA000000, 0xE19030BC))],
    0xE151000C: [
        ('Copy32', (0xBA000000, 0xEA000000, 0xE8B00004)),
        ('Fill32', (0xBA000000, 0xEA000000, 0xE8A10001, 0xBAFFFFFA, 0xE12FFF1E)),
        ('FillFast32B', (0xBA000000, 0xEA000000, 0xE8A101FD, 0xBAFFFFFA, 0xE1510009)),
        ('CopyFast32B', (0xBA000000, 0xEA000000, 0xE8B003FC, 0xBA000000, 0xEA000000, 0xE8A103FC, 0xBAFFFFF7, 0xE151000A)),
    ],
    0xE150000C: [('Send32', (0xBA000000, 0xEA000000, 0xE8B00004))],
    0xE1530002: [('Fill16', (0xBA000000, 0xEA000000, 0xE18100B3, 0xBA000000, 0xEA000000, 0xE2833002, 0xBAFFFFF7, 0xE12FFF1E))],
    0xE4801004: [('Fill8Word', (0xE150000C, 0x3AFFFFFC))],
    0xE4903004: [('Copy8Word', (0xE4813004, 0xE151000C, 0x3AFFFFFB))],
    0xE0D030B2: [('Copy8Half', (0xE0C130B2, 0xE151000C, 0x3AFFFFFB))],
    0xE0D0C0B2: [('Copy8Unaligned', (0xE183C40C, 0xE0C1C0B2, 0xE1A0382C, 0xE2522002, 0x2AFFFFF9))],
    0xE5901004: [('PollRAM', (0xE3510000, 0x1AFFFFFC))],
    0xE2500004: [('SpinWait', (0x2AFFFFFD,))],
}

# Exact opcode-fingerprinted NitroSDK / NNS_G3D / EABI function entries for native C++ HLE.
# Keyed by (addr, first_opcode) -> (hle_func_name, follow_opcodes_tuple) for 100% ROM safety.
ARM_HLE = {
    (0x01FF8000, 0xE92D4000): ('rc_hle_OS_IrqHandler', (0xE3A0C301, 0xE28CCE21)),
    (0x01FF8058, 0xE59FC144): ('rc_hle_OS_IrqHandler_ThreadSwitch', (0xE3A03000, 0xE59CC000)),
    (0x020D3A24, 0xE10F0000): ('rc_hle_OS_EnableInterrupts', (0xE3C01080, 0xE121F001)),
    (0x020D3A38, 0xE10F0000): ('rc_hle_OS_DisableInterrupts', (0xE3801080, 0xE121F001)),
    (0x020D3A4C, 0xE10F1000): ('rc_hle_OS_RestoreInterrupts', (0xE3C12080, 0xE1822000)),
    (0x020D3A64, 0xE10F0000): ('rc_hle_OS_DisableInterrupts_IrqAndFiq', (0xE38010C0, 0xE121F001)),
    (0x020D3A78, 0xE10F1000): ('rc_hle_OS_RestoreInterrupts_IrqAndFiq', (0xE3C120C0, 0xE1822000)),
    (0x020D3A90, 0xE10F0000): ('rc_hle_OS_GetCpsrIrq', (0xE2000080, 0xE12FFF1E)),
    (0x020D3A9C, 0xE10F0000): ('rc_hle_OS_GetProcMode', (0xE200001F, 0xE12FFF1E)),
    (0x020D9BF4, 0xE59F1034): ('rc_hle_CP_SaveContext', (0xE92D0010, 0xE891101C)),
    (0x020D9C34, 0xE92D0010): ('rc_hle_CP_RestoreContext', (0xE59F102C, 0xE890101C)),
    (0x020D4790, 0xE3A03000): ('rc_hle_MI_CpuFill16', (0xE1530002, 0xBA000000, 0xEA000000, 0xE18100B3, 0xBA000000, 0xEA000000, 0xE2833002, 0xBAFFFFF7, 0xE12FFF1E)),
    (0x020D47B8, 0xE3A0C000): ('rc_hle_MI_CpuCopy16', (0xE15C0002, 0xBA000000, 0xEA000000, 0xE19030BC, 0xBA000000, 0xEA000000, 0xE18130BC, 0xBA000000, 0xEA000000, 0xE28CC002, 0xBAFFFFF4, 0xE12FFF1E)),
    (0x020D47EC, 0xE081C002): ('rc_hle_MI_CpuFill32', (0xE151000C, 0xBA000000, 0xEA000000, 0xE8A10001, 0xBAFFFFFA, 0xE12FFF1E)),
    (0x020D4808, 0xE081C002): ('rc_hle_MI_CpuCopy32', (0xE151000C, 0xBA000000, 0xEA000000, 0xE8B00004, 0xBA000000, 0xEA000000, 0xE8A10004, 0xBAFFFFF7, 0xE12FFF1E)),
    (0x020D4830, 0xE080C002): ('rc_hle_MI_Send32', (0xE150000C, 0xBA000000)),
    (0x020D4858, 0xE92D03F0): ('rc_hle_MI_CpuFillFast', (0xE0819002, 0xE1A0C2A2)),
    (0x020D48B4, 0xE92D07F0): ('rc_hle_MI_CpuCopyFast', (0xE081A002, 0xE1A0C2A2)),
    (0x020D490C, 0xE8B0100C): ('rc_hle_MI_Copy32B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0000C, 0xE8A1000C, 0xE12FFF1E)),
    (0x020D4928, 0xE8B0100C): ('rc_hle_MI_Copy36B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE12FFF1E)),
    (0x020D4944, 0xE8B0100C): ('rc_hle_MI_Copy48B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE12FFF1E)),
    (0x020D4968, 0xE8B0100C): ('rc_hle_MI_Copy64B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE890100D, 0xE8A1100D, 0xE12FFF1E)),
    (0x020D4994, 0xE3520000): ('rc_hle_MI_CpuFill8', (0x0A000000, 0xEA000000, 0xE12FFF1E, 0xE3100001)),
    (0x020D4A50, 0xE3520000): ('rc_hle_MI_CpuCopy8', (0x0A000000, 0xEA000000, 0xE12FFF1E, 0xE3110001)),
    (0x020D1ECC, 0xE92D40F8): ('rc_hle_OS_WakeupThread', (0xE1A07000, 0xEB0006D7, 0xE5971000)),
    (0x020C2528, 0xE92D4070): ('rc_hle_NNS_G3dGeBufferData_N', (0xE59F30D0, 0xE1A06000, 0xE593C000)),
    (0x020F2BA4, 0xE3510000): ('rc_hle_u32_div', (0x012FFF1E, 0xE1500001, 0x31A01000)),
}

# Canonical Pokemon Platinum (CPUE Rev 1) NitroSDK ARM HLE table (+main_shift for EU).
ARM_HLE_PT = {
    (0x01FF8000, 0xE92D4000): ('rc_hle_OS_IrqHandler', (0xE3A0C301, 0xE28CCE21)),
    (0x01FF8068, 0xE59FC164): ('rc_hle_OS_IrqHandler_ThreadSwitch', (0xE3A03000, 0xE59CC000)),
    (0x020C3D84, 0xE10F0000): ('rc_hle_OS_EnableInterrupts', (0xE3C01080, 0xE121F001)),
    (0x020C3D98, 0xE10F0000): ('rc_hle_OS_DisableInterrupts', (0xE3801080, 0xE121F001)),
    (0x020C3DAC, 0xE10F1000): ('rc_hle_OS_RestoreInterrupts', (0xE3C12080, 0xE1822000)),
    (0x020C3DC4, 0xE10F0000): ('rc_hle_OS_DisableInterrupts_IrqAndFiq', (0xE38010C0, 0xE121F001)),
    (0x020C3DD8, 0xE10F1000): ('rc_hle_OS_RestoreInterrupts_IrqAndFiq', (0xE3C120C0, 0xE1822000)),
    (0x020C3DF0, 0xE10F0000): ('rc_hle_OS_GetCpsrIrq', (0xE2000080, 0xE12FFF1E)),
    (0x020C3DFC, 0xE10F0000): ('rc_hle_OS_GetProcMode', (0xE200001F, 0xE12FFF1E)),
    (0x020C99FC, 0xE59F1034): ('rc_hle_CP_SaveContext', (0xE92D0010, 0xE891101C)),
    (0x020C9A3C, 0xE92D0010): ('rc_hle_CP_RestoreContext', (0xE59F102C, 0xE890101C)),
    (0x020C4AF0, 0xE3A03000): ('rc_hle_MI_CpuFill16', (0xE1530002, 0xBA000000, 0xEA000000, 0xE18100B3, 0xBA000000, 0xEA000000, 0xE2833002, 0xBAFFFFF7, 0xE12FFF1E)),
    (0x020C4B18, 0xE3A0C000): ('rc_hle_MI_CpuCopy16', (0xE15C0002, 0xBA000000, 0xEA000000, 0xE19030BC, 0xBA000000, 0xEA000000, 0xE18130BC, 0xBA000000, 0xEA000000, 0xE28CC002, 0xBAFFFFF4, 0xE12FFF1E)),
    (0x020C4B4C, 0xE081C002): ('rc_hle_MI_CpuFill32', (0xE151000C, 0xBA000000, 0xEA000000, 0xE8A10001, 0xBAFFFFFA, 0xE12FFF1E)),
    (0x020C4B68, 0xE081C002): ('rc_hle_MI_CpuCopy32', (0xE151000C, 0xBA000000, 0xEA000000, 0xE8B00004, 0xBA000000, 0xEA000000, 0xE8A10004, 0xBAFFFFF7, 0xE12FFF1E)),
    (0x020C4B90, 0xE080C002): ('rc_hle_MI_Send32', (0xE150000C, 0xBA000000)),
    (0x020C4BB8, 0xE92D03F0): ('rc_hle_MI_CpuFillFast', (0xE0819002, 0xE1A0C2A2)),
    (0x020C4C14, 0xE92D07F0): ('rc_hle_MI_CpuCopyFast', (0xE081A002, 0xE1A0C2A2)),
    (0x020C4C6C, 0xE8B0100C): ('rc_hle_MI_Copy32B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0000C, 0xE8A1000C, 0xE12FFF1E)),
    (0x020C4C88, 0xE8B0100C): ('rc_hle_MI_Copy36B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE12FFF1E)),
    (0x020C4CA4, 0xE8B0100C): ('rc_hle_MI_Copy48B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE12FFF1E)),
    (0x020C4CC8, 0xE8B0100C): ('rc_hle_MI_Copy64B', (0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE8B0100C, 0xE8A1100C, 0xE890100D, 0xE8A1100D, 0xE12FFF1E)),
    (0x020C4CF4, 0xE3520000): ('rc_hle_MI_CpuFill8', (0x0A000000, 0xEA000000, 0xE12FFF1E, 0xE3100001)),
    (0x020C4DB0, 0xE3520000): ('rc_hle_MI_CpuCopy8', (0x0A000000, 0xEA000000, 0xE12FFF1E, 0xE3110001)),
    (0x020C2268, 0xE92D40F8): ('rc_hle_OS_WakeupThread', (0xE1A07000, 0xEB0006C8, 0xE5971000)),
    (0x020B275C, 0xE92D4070): ('rc_hle_NNS_G3dGeBufferData_N', (0xE59F30D0, 0xE1A06000, 0xE593C000)),
    (0x020E2178, 0xE3510000): ('rc_hle_u32_div', (0x012FFF1E, 0xE1500001, 0x31A01000)),
}

HLE_GAME = 'hgss'


def hle_match(img, off, opc, a, main_shift=0, game=None):
    key_a = (a - main_shift) if a >= 0x02000000 else a
    tbl = ARM_HLE_PT if (game or HLE_GAME) == 'platinum' else ARM_HLE
    entry = tbl.get((key_a, opc))
    if not entry:
        return None
    name, follow = entry
    need = (len(follow) + 1) * 4
    if off + need > len(img):
        return None
    for j, exp in enumerate(follow):
        if struct.unpack_from('<I', img, off + (j + 1) * 4)[0] != exp:
            return None
    return name

CMP_COND_FMT = {
    'EQ': '({a} == {b})',
    'NE': '({a} != {b})',
    'CS': '({a} >= {b})',
    'CC': '({a} < {b})',
    'MI': '((int32_t)({a} - {b}) < 0)',
    'PL': '((int32_t)({a} - {b}) >= 0)',
    'HI': '({a} > {b})',
    'LS': '({a} <= {b})',
    'GE': '((int32_t){a} >= (int32_t){b})',
    'LT': '((int32_t){a} < (int32_t){b})',
    'GT': '((int32_t){a} > (int32_t){b})',
    'LE': '((int32_t){a} <= (int32_t){b})',
}

TST_COND_FMT = {
    'EQ': '(({a} & {b}) == 0u)',
    'NE': '(({a} & {b}) != 0u)',
    'MI': '((int32_t)({a} & {b}) < 0)',
    'PL': '((int32_t)({a} & {b}) >= 0)',
}


def _ror32(v, s):
    s &= 31
    return ((v >> s) | ((v << (32 - s)) & 0xFFFFFFFF)) if s else v


def fused_cmp_br_expr(ins, br_cc, thumb):
    h = ins.handler
    opc = ins.opc
    if thumb:
        if h == 'T_CMP_IMM':
            fmt = CMP_COND_FMT.get(br_cc)
            return fmt.format(a=f'cpu->R[{(opc >> 8) & 7}]', b=f'0x{opc & 0xFF:X}u') if fmt else None
        if h == 'T_CMP_REG':
            fmt = CMP_COND_FMT.get(br_cc)
            return fmt.format(a=f'cpu->R[{opc & 7}]', b=f'cpu->R[{(opc >> 3) & 7}]') if fmt else None
        if h == 'T_CMP_HIREG':
            fmt = CMP_COND_FMT.get(br_cc)
            rn = (opc & 7) | ((opc >> 4) & 8)
            rm = (opc >> 3) & 15
            if not fmt or rn == 15 or rm == 15:
                return None
            return fmt.format(a=f'cpu->R[{rn}]', b=f'cpu->R[{rm}]')
        if h == 'T_TST_REG':
            fmt = TST_COND_FMT.get(br_cc)
            return fmt.format(a=f'cpu->R[{opc & 7}]', b=f'cpu->R[{(opc >> 3) & 7}]') if fmt else None
        return None
    if h == 'A_CMP_IMM':
        fmt = CMP_COND_FMT.get(br_cc)
        rn = (opc >> 16) & 15
        if not fmt or rn == 15:
            return None
        imm = _ror32(opc & 0xFF, ((opc >> 8) & 15) * 2)
        return fmt.format(a=f'cpu->R[{rn}]', b=f'0x{imm:X}u')
    if h == 'A_CMP_REG_LSL_IMM':
        fmt = CMP_COND_FMT.get(br_cc)
        rn = (opc >> 16) & 15
        rm = opc & 15
        if not fmt or ((opc >> 7) & 0x1F) != 0 or rn == 15 or rm == 15:
            return None
        return fmt.format(a=f'cpu->R[{rn}]', b=f'cpu->R[{rm}]')
    if h == 'A_TST_IMM':
        fmt = TST_COND_FMT.get(br_cc)
        rn = (opc >> 16) & 15
        if not fmt or rn == 15:
            return None
        imm = _ror32(opc & 0xFF, ((opc >> 8) & 15) * 2)
        return fmt.format(a=f'cpu->R[{rn}]', b=f'0x{imm:X}u')
    if h == 'A_TST_REG_LSL_IMM':
        fmt = TST_COND_FMT.get(br_cc)
        rn = (opc >> 16) & 15
        rm = opc & 15
        if not fmt or ((opc >> 7) & 0x1F) != 0 or rn == 15 or rm == 15:
            return None
        return fmt.format(a=f'cpu->R[{rn}]', b=f'cpu->R[{rm}]')
    return None


def parse_instr_tables(path):
    text = open(path).read()
    tables = {}
    for m in re.finditer(r'INSTRFUNC_PROTO\((\w+)\[(\d+)\]\)\s*=\s*\{(.*?)\};', text, re.S):
        body = re.sub(r'//[^\n]*', '', m.group(3))
        names = [n.strip() for n in body.split(',') if n.strip()]
        assert len(names) == int(m.group(2)), (m.group(1), len(names))
        tables[m.group(1)] = names
    return tables['ARMInstrTable'], tables['THUMBInstrTable']


class Section:
    def __init__(self, name, base, image):
        self.name = name
        self.base = base
        self.image = image
        self.ranges = []
        self.named = set()


def parse_autoloads(main_image, ram_base=0x02000000):
    """Parse NitroSDK ARM9 module parameters to extract all autoload blocks.

    Returns a list of (ram_addr, size, bss_size, data_bytes). Falls back to
    the legacy 2-entry tail layout for stripped decomp .sbin images.
    """
    marker = struct.pack('<I', 0xDEC00621)
    pos = main_image.find(marker)
    while pos >= 0:
        params = pos - 0x1C
        if params >= 0 and params + 0x24 <= len(main_image):
            tab0, tab1, data0 = struct.unpack_from('<3I', main_image, params)
            span = tab1 - tab0
            if (ram_base < data0 <= tab0 <= tab1 <= ram_base + len(main_image)
                    and span > 0 and (span % 12) == 0 and (span // 12) <= 16):
                tab_off = tab0 - ram_base
                data_off = data0 - ram_base
                count = span // 12
                entries = [struct.unpack_from('<3I', main_image, tab_off + i * 12)
                           for i in range(count)]
                if sum(e[1] for e in entries) == tab_off - data_off:
                    out = []
                    cursor = data_off
                    for addr, size, bss in entries:
                        out.append((addr, size, bss, main_image[cursor:cursor + size]))
                        cursor += size
                    return out
        pos = main_image.find(marker, pos + 1)

    # Fallback for stripped decomp main.sbin without trailing footer.
    if len(main_image) >= 0x24:
        pos = len(main_image) - 0x24
        entries = [struct.unpack_from('<3I', main_image, pos + i * 12) for i in range(2)]
        data_off = len(main_image) - 0x24 - sum(e[1] for e in entries)
        if data_off >= 0:
            out = []
            cursor = data_off
            for addr, size, bss in entries:
                out.append((addr, size, bss, main_image[cursor:cursor + size]))
                cursor += size
            return out
    return []


def autoload_image(main_image, base):
    for addr, size, _, data in parse_autoloads(main_image):
        if addr == base:
            return data
    raise SystemExit(f'Autoload block at 0x{base:08X} not found')


def bios_section(melonds_src):
    src = open(os.path.join(melonds_src, 'FreeBIOS.cpp')).read()
    start = src.index('bios_arm9_bin')
    body = src[src.index('{', start):src.index('}', start)]
    image = bytes(int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{2})', body))
    assert len(image) == 0x1000, len(image)
    sec = Section('bios9', 0xFFFF0000, image)
    sec.ranges = [(0xFFFF0018, 0xFFFF001C, False), (0xFFFF06DC, 0xFFFF06FC, False)]
    sec.named = {0xFFFF0018, 0xFFFF06DC}
    return sec


def load_sections_from_layout(layout_path, rom_path):
    global HLE_GAME
    import hashlib
    import json
    from ndsrom import read_rom
    layout = json.load(open(layout_path))
    HLE_GAME = 'platinum' if 'platinum' in layout.get('game', '').lower() else 'hgss'
    main_image, overlays = read_rom(rom_path)
    sections = []
    for entry in layout['sections']:
        src = entry['source']
        if src == 'main':
            image = main_image
        elif src in ('itcm', 'autoload'):
            image = autoload_image(main_image, entry['base'])
        else:
            if src not in overlays:
                raise SystemExit(f'This ROM has no overlay {src}: it is not {layout["game"]}.')
            image = overlays[src][1]
        if hashlib.sha1(image).hexdigest() != entry['sha1']:
            raise SystemExit(f'Section {entry["name"]} of this ROM differs from {layout["game"]}: '
                             'wrong game, region or revision, or a modified ROM.')
        sec = Section(entry['name'], entry['base'], image)
        sec.named = set(entry['named'])
        sec.ranges = [tuple(r) for r in entry['ranges']]
        sections.append(sec)
    return sections


def load_sections(build_dir):
    nef = [f for f in os.listdir(build_dir) if f.endswith('.nef')]
    assert len(nef) == 1, nef
    maps = collections.defaultdict(list)
    named = collections.defaultdict(set)
    with open(os.path.join(build_dir, nef[0]), 'rb') as f:
        elf = ELFFile(f)
        secinfo = [(s.name, s['sh_addr']) for s in elf.iter_sections()]
        for sym in elf.get_section_by_name('.symtab').iter_symbols():
            if not isinstance(sym['st_shndx'], int):
                continue
            if sym.name in ('$a', '$t', '$d'):
                maps[sym['st_shndx']].append((sym['st_value'], sym.name))
            elif sym.name and not sym.name.startswith('$'):
                named[sym['st_shndx']].add(sym['st_value'] & ~1)

    main_image = open(os.path.join(build_dir, 'main.sbin'), 'rb').read()
    sections = []
    for idx in sorted(maps):
        name, base = secinfo[idx]
        if name == 'ITCM':
            image = autoload_image(main_image, base)
        else:
            path = os.path.join(build_dir, name + '.sbin')
            if not os.path.exists(path):
                print('warning: no image for section', name, file=sys.stderr)
                continue
            image = open(path, 'rb').read()
        sec = Section(name, base, image)
        sec.named = named[idx]
        syms = sorted(set(maps[idx]))
        end_of_image = base + len(image)
        for (addr, kind), nxt in zip(syms, syms[1:] + [(end_of_image, None)]):
            end = min(nxt[0], end_of_image)
            if kind == '$d' or end <= addr:
                continue
            thumb = kind == '$t'
            step = 2 if thumb else 4
            end -= (end - addr) % step
            if end <= addr:
                continue
            if sec.ranges and sec.ranges[-1][1] == addr and sec.ranges[-1][2] == thumb:
                sec.ranges[-1] = (sec.ranges[-1][0], end, thumb)
            else:
                sec.ranges.append((addr, end, thumb))
        sections.append(sec)
    return sections


def sext(value, bits):
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


def loop_match(image, offset, opc, addr, end):
    matches = ARM_LOOPS.get(opc)
    if matches:
        for kind, following in matches:
            length = 4 * len(following)
            if addr + 4 + length <= end and struct.unpack_from('<' + 'I' * len(following), image, offset + 4) == following:
                return kind
    return None


def code_cycles_at(sec_base, a, step, thumb):
    if sec_base >= 0xFFFF0000:
        return None
    if thumb and (a & 2):
        return 0
    if sec_base < 0x02000000:
        return 1
    return 3 if ((a + 2 * step) & 0x1F) == 0 else 1


def local_jump_cycles(sec_base, target, thumb):
    if sec_base < 0x02000000:
        return 2 if (not thumb or (target & 2)) else 1
    if thumb:
        if target & 2:
            return 6 if ((target + 2) & 0x1F) == 0 else 4
        return 3
    return 6 if ((target + 4) & 0x1F) == 0 else 4


class ChunkIndex:
    """Pre-computed global chunk ID map for direct tail-call chaining."""

    def __init__(self, sections):
        self.sections = sections
        self.sec_chunks = []  # per section: (starts_list, [(start, end, thumb, cid), ...])
        cid = 0
        for si, sec in enumerate(sections):
            entries = []
            for start, end, thumb in sec.ranges:
                step = 2 if thumb else 4
                addr = start
                while addr < end:
                    cend = min(end, addr + CHUNK_MAX * step)
                    entries.append((addr, cend, thumb, cid))
                    cid += 1
                    addr = cend
            entries.sort(key=lambda e: e[0])
            starts = [e[0] for e in entries]
            self.sec_chunks.append((starts, entries))

        # Fixed non-overlapping sections (main, ITCM) can be direct-chained from any section.
        self.global_fixed = []
        for a, sa in enumerate(sections):
            if sa.base >= 0xFFFF0000:
                continue
            a_end = sa.base + len(sa.image)
            overlaps = False
            for b, sb in enumerate(sections):
                if a == b:
                    continue
                b_end = sb.base + len(sb.image)
                if sa.base < b_end and sb.base < a_end:
                    overlaps = True
                    break
            if not overlaps:
                self.global_fixed.append(a)

    def lookup_in_sec(self, si, addr, thumb):
        starts, entries = self.sec_chunks[si]
        pos = bisect.bisect_right(starts, addr) - 1
        if pos < 0:
            return None
        start, end, cthumb, cid = entries[pos]
        if start <= addr < end and cthumb == thumb:
            step = 2 if thumb else 4
            if (addr - start) % step == 0:
                return (cid, self.sections[si].base, si)
        return None

    def lookup_direct(self, src_si, addr, thumb):
        hit = self.lookup_in_sec(src_si, addr, thumb)
        if hit is not None:
            return hit
        for gsi in self.global_fixed:
            if gsi == src_si:
                continue
            hit = self.lookup_in_sec(gsi, addr, thumb)
            if hit is not None:
                return hit
        return None


def collect_all_targets(sections, arm_tbl, thumb_tbl, chunk_idx):
    all_targets = [set(sec.named) for sec in sections]
    for si, sec in enumerate(sections):
        img = sec.image
        base = sec.base
        own = all_targets[si]
        for start, end, thumb in sec.ranges:
            step = 2 if thumb else 4
            a = start
            while a < end:
                off = a - base
                tgt = None
                tgt_thumb = thumb
                if thumb:
                    opc = struct.unpack_from('<H', img, off)[0]
                    h = thumb_tbl[(opc >> 6) & 0x3FF]
                    if h == 'T_B':
                        tgt = (a + 4 + (sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
                    elif h == 'T_BCOND' and ((opc >> 8) & 0xF) < 14:
                        tgt = (a + 4 + (sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF
                    elif h == 'T_BL_LONG_1' and a + 2 < end:
                        opc2 = struct.unpack_from('<H', img, off + 2)[0]
                        if thumb_tbl[(opc2 >> 6) & 0x3FF] == 'T_BL_LONG_2':
                            lr = (a + 4 + (sext(opc & 0x7FF, 11) << 12)) & 0xFFFFFFFF
                            raw_t = (lr + ((opc2 & 0x7FF) << 1)) & 0xFFFFFFFF
                            if opc2 & (1 << 12):
                                tgt = raw_t
                                tgt_thumb = True
                            elif not (opc2 & 1):
                                tgt = raw_t & ~3
                                tgt_thumb = False
                else:
                    opc = struct.unpack_from('<I', img, off)[0]
                    cond = opc >> 28
                    if cond != 0xF:
                        h = arm_tbl[((opc >> 4) & 0xF) | ((opc >> 16) & 0xFF0)]
                        if h in ('A_B', 'A_BL'):
                            tgt = (a + 8 + (sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
                    elif (opc & 0xFE000000) == 0xFA000000:
                        off24 = (sext(opc & 0xFFFFFF, 24) << 2) + (2 if (opc & 0x01000000) else 0)
                        tgt = (a + 8 + off24) & 0xFFFFFFFF
                        tgt_thumb = True
                if tgt is not None:
                    own.add(tgt)
                    hit = chunk_idx.lookup_direct(si, tgt, tgt_thumb)
                    if hit is not None:
                        all_targets[hit[2]].add(tgt)
                a += step
    return all_targets


class InsnInfo:
    __slots__ = ('a', 'opc', 'handler', 'kind', 'cond_cc', 'body', 'extra', 'code_cyc', 'tgt', 'loop_sc', 'skipcard', 'hle_fn')

    def __init__(self, a, opc, handler, kind, cond_cc, body, extra, code_cyc, tgt, loop_sc, skipcard, hle_fn=None):
        self.a = a
        self.opc = opc
        self.handler = handler
        self.kind = kind
        self.cond_cc = cond_cc
        self.body = body
        self.extra = extra
        self.code_cyc = code_cyc
        self.tgt = tgt
        self.loop_sc = loop_sc
        self.skipcard = skipcard
        self.hle_fn = hle_fn


def direct_chain_stmt(chunk_idx, src_si, tgt, thumb):
    hit = chunk_idx.lookup_direct(src_si, tgt, thumb)
    if hit is None:
        return None
    cid, tbase, _ = hit
    jcyc = local_jump_cycles(tbase, tgt, thumb)
    tgt_thumb = (tgt | 1) if thumb else tgt
    return f'rc_chain_direct(cpu, 0x{tgt_thumb:08X}u, 0x{(cid << 4) | jcyc:X}u);'


def decode_chunk(sec, addr, cend, thumb, arm_tbl, thumb_tbl, chunk_idx):
    step = 2 if thumb else 4
    n = (cend - addr) // step
    is_fixed = sec.base < 0xFFFF0000
    lit_ctx = (sec.base, addr >> 12, (cend - 1) >> 12) if is_fixed else None
    img = sec.image
    base = sec.base
    raw = []
    local = {addr + i * step: i for i in range(n) if addr + i * step not in sec.named}

    for i in range(n):
        a = addr + i * step
        off = a - base
        code_cyc = code_cycles_at(base, a, step, thumb)
        sfx = '3' if code_cyc == 3 else ('1' if is_fixed else '')
        if thumb:
            opc = struct.unpack_from('<H', img, off)[0]
            handler = thumb_tbl[(opc >> 6) & 0x3FF]
            if is_fixed and handler == 'T_BL_LONG_1' and i + 1 < n:
                opc2 = struct.unpack_from('<H', img, off + 2)[0]
                if thumb_tbl[(opc2 >> 6) & 0x3FF] == 'T_BL_LONG_2' and ((opc2 & (1 << 12)) or not (opc2 & 1)):
                    off1 = (((opc & 0x7FF) ^ 0x400) - 0x400) << 12
                    lr_hi = (a + 4 + off1) & 0xFFFFFFFF
                    tgt = (lr_hi + ((opc2 & 0x7FF) << 1)) & 0xFFFFFFFF
                    ret_lr = ((a + 4) | 1) & 0xFFFFFFFF
                    if opc2 & (1 << 12):
                        jstmt = direct_chain_stmt(chunk_idx, sec.index, tgt, True)
                        if jstmt is None:
                            jstmt = f'rc_chain_indirect(cpu, 0x{(tgt | 1):08X}u);'
                    else:
                        jstmt = f'rc_chain_indirect(cpu, 0x{(tgt & ~3):08X}u);'
                    raw.append(InsnInfo(a, opc, handler, 'T_BL_FUSED', None,
                                        f'cpu->R[14] = 0x{ret_lr:08X}u; {jstmt}', 0, code_cyc, None, None, False))
                    continue

            res = recomp_inline.thumb_op(handler, opc, a, sfx, code_cyc, lit_ctx)
            if res is None:
                raw.append(InsnInfo(a, opc, handler, 'SLOW', None, f'{handler}(cpu);', 0, code_cyc, None, None, False))
            else:
                code, rkind, meta = res
                if rkind == 'BCOND':
                    bcond_cc, btgt = code
                    if is_fixed and btgt in local:
                        raw.append(InsnInfo(a, opc, handler, 'BCOND_LOCAL', bcond_cc, '', 0, code_cyc, btgt, None, False))
                    else:
                        jstmt = direct_chain_stmt(chunk_idx, sec.index, btgt, True) if is_fixed else None
                        if jstmt is None:
                            jstmt = f'rc_chain_indirect(cpu, 0x{(btgt | 1):08X}u);'
                        raw.append(InsnInfo(a, opc, handler, 'JUMP', bcond_cc, jstmt, 0, code_cyc, None, None, False))
                elif rkind == 'JUMP' and handler == 'T_B':
                    if is_fixed and meta in local:
                        raw.append(InsnInfo(a, opc, handler, 'B_LOCAL', None, code, 0, code_cyc, meta, None, False))
                    else:
                        jstmt = direct_chain_stmt(chunk_idx, sec.index, meta, True) if is_fixed else None
                        raw.append(InsnInfo(a, opc, handler, 'JUMP', None, jstmt or code, 0, code_cyc, None, None, False))
                else:
                    extra = meta if rkind == 'PURE' else 0
                    raw.append(InsnInfo(a, opc, handler, rkind, None, code, extra, code_cyc, None, None, False))
        else:
            opc = struct.unpack_from('<I', img, off)[0]
            loop_sc = loop_match(img, off, opc, a, cend) if is_fixed else None
            hle_fn = hle_match(img, off, opc, a) if is_fixed else None
            skipcard = False
            if is_fixed and (opc & 0xFFF00FFF) == 0xE5900000 and off + 8 <= len(img):
                opc1 = struct.unpack_from('<I', img, off + 4)[0]
                if opc1 == (0xE3100502 | (((opc >> 12) & 0xF) << 16)):
                    skipcard = True
            cond = opc >> 28
            handler = arm_tbl[((opc >> 4) & 0xF) | ((opc >> 16) & 0xFF0)]
            if cond == 0xF:
                if (opc & 0xFE000000) == 0xFA000000:
                    off24 = (sext(opc & 0xFFFFFF, 24) << 2) + (2 if (opc & 0x01000000) else 0)
                    tgt = (a + 8 + off24) & 0xFFFFFFFF
                    ret_lr = (a + 4) & 0xFFFFFFFF
                    body = f'{{ cpu->R[14] = 0x{ret_lr:08X}u; rc_chain_indirect(cpu, 0x{(tgt | 1):08X}u); }}'
                    raw.append(InsnInfo(a, opc, 'A_BLX_IMM', 'JUMP', None, body, 0, code_cyc, None, loop_sc, skipcard, hle_fn))
                else:
                    raw.append(InsnInfo(a, opc, None, 'PURE', None, '', 0, code_cyc, None, loop_sc, skipcard, hle_fn))
            else:
                cond_cc = None if cond == 0xE else ARM_COND[cond]
                res = recomp_inline.arm_op(handler, opc, a, sfx, code_cyc, lit_ctx)
                if res is None:
                    raw.append(InsnInfo(a, opc, handler, 'SLOW', cond_cc, f'{handler}(cpu);', 0, code_cyc, None, loop_sc, skipcard, hle_fn))
                else:
                    code, rkind, meta = res
                    if rkind == 'JUMP' and handler == 'A_B':
                        if is_fixed and meta in local:
                            kind = 'B_LOCAL' if cond_cc is None else 'BCOND_LOCAL'
                            raw.append(InsnInfo(a, opc, handler, kind, cond_cc, code, 0, code_cyc, meta, loop_sc, skipcard, hle_fn))
                        else:
                            jstmt = direct_chain_stmt(chunk_idx, sec.index, meta, False) if is_fixed else None
                            raw.append(InsnInfo(a, opc, handler, 'JUMP', cond_cc, jstmt or code, 0, code_cyc, None, loop_sc, skipcard, hle_fn))
                    elif rkind == 'JUMP' and handler == 'A_BL' and isinstance(meta, tuple) and meta[0] == 'BL':
                        _, ret_lr, tgt = meta
                        jstmt = direct_chain_stmt(chunk_idx, sec.index, tgt, False) if is_fixed else None
                        if jstmt is not None:
                            code = f'{{ cpu->R[14] = 0x{ret_lr:08X}u; {jstmt} }}'
                        raw.append(InsnInfo(a, opc, handler, 'JUMP', cond_cc, code, 0, code_cyc, None, loop_sc, skipcard, hle_fn))
                    else:
                        extra = meta if rkind == 'PURE' else 0
                        raw.append(InsnInfo(a, opc, handler, rkind, cond_cc, code, extra, code_cyc, None, loop_sc, skipcard, hle_fn))
    return raw, local, is_fixed, lit_ctx


FLAG_BARRIER_MEM = frozenset(('A_MSR_IMM', 'A_MSR_REG', 'A_MRS', 'A_MRC', 'A_MCR'))


def optimize_chunk_flags(insns, local, thumb, lit_ctx, is_fixed):
    """Chunk-wide backward dead-flag (NZCV) liveness elimination across PURE, MEM, and local branches."""
    if not is_fixed:
        return
    n = len(insns)
    if n == 0:
        return
    FL_NONE = recomp_inline.FL_NONE
    FL_NZCV = recomp_inline.FL_NZCV
    COND_READS = recomp_inline.COND_READS
    flag_info = recomp_inline.thumb_flag_info if thumb else recomp_inline.arm_flag_info
    emit_op = recomp_inline.thumb_op if thumb else recomp_inline.arm_op

    # kind_tag: 0=PURE, 1=MEM_TRANSPARENT, 2=B_LOCAL, 3=BCOND_LOCAL, 4=BARRIER
    info = []
    for ins in insns:
        if ins.loop_sc or ins.skipcard or ins.hle_fn:
            info.append((FL_NZCV, FL_NONE, 4, -1))
        elif ins.kind == 'PURE':
            if ins.handler is None:
                info.append((FL_NONE, FL_NONE, 0, -1))
            else:
                r, k = flag_info(ins.handler, ins.opc)
                info.append((r, k, 0, -1))
        elif ins.kind == 'MEM' and ins.handler not in FLAG_BARRIER_MEM:
            info.append((FL_NONE, FL_NONE, 1, -1))
        elif ins.kind == 'B_LOCAL':
            info.append((FL_NONE, FL_NONE, 2, local[ins.tgt]))
        elif ins.kind == 'BCOND_LOCAL':
            info.append((FL_NONE, FL_NONE, 3, local[ins.tgt]))
        else:
            info.append((FL_NZCV, FL_NONE, 4, -1))

    live_in = [FL_NONE] * n
    live_out = [FL_NZCV] * n
    changed = True
    while changed:
        changed = False
        for k in range(n - 1, -1, -1):
            ins = insns[k]
            reads, kills, tag, tgt = info[k]
            if tag == 4:
                lo = FL_NZCV
                li = FL_NZCV
            elif tag == 2:
                lo = live_in[tgt]
                if ins.cond_cc is not None:
                    lo |= live_in[k + 1] if k + 1 < n else FL_NZCV
                    li = lo | COND_READS[ins.cond_cc]
                else:
                    li = lo
            elif tag == 3:
                lo = live_in[tgt] | (live_in[k + 1] if k + 1 < n else FL_NZCV)
                li = lo | COND_READS[ins.cond_cc]
            elif tag == 1:
                lo = live_in[k + 1] if k + 1 < n else FL_NZCV
                li = lo | (COND_READS[ins.cond_cc] if ins.cond_cc is not None else FL_NONE)
            else:
                lo = live_in[k + 1] if k + 1 < n else FL_NZCV
                if ins.cond_cc is not None:
                    li = lo | reads | COND_READS[ins.cond_cc]
                else:
                    li = (lo & ~kills) | reads
            if lo != live_out[k] or li != live_in[k]:
                live_out[k] = lo
                live_in[k] = li
                changed = True

    for k in range(n):
        ins = insns[k]
        _, kills, tag, _ = info[k]
        if tag == 0 and ins.handler is not None and kills != 0 and live_out[k] != FL_NZCV:
            sfx = '3' if ins.code_cyc == 3 else '1'
            res = emit_op(ins.handler, ins.opc, ins.a, sfx, ins.code_cyc, lit_ctx, live_out[k])
            if res is not None:
                ins.body = res[0]
    return live_out


def emit_chunk(sec, addr, cend, thumb, arm_tbl, thumb_tbl, sec_targets, chunk_idx):
    step = 2 if thumb else 4
    n = (cend - addr) // step
    fn = f'rc_s{sec.index}_{addr:08X}'
    insns, local, is_fixed, lit_ctx = decode_chunk(sec, addr, cend, thumb, arm_tbl, thumb_tbl, chunk_idx)
    live_out = optimize_chunk_flags(insns, local, thumb, lit_ctx, is_fixed)

    local_tgts = {local[ins.tgt] for ins in insns if ins.kind in ('B_LOCAL', 'BCOND_LOCAL')}
    ext_tgts = {i for i in range(n) if (addr + i * step) in sec_targets}

    # Fuse unconditional CMP/TST + local Bcc when flags are dead after Bcc (zero CPSR/mrs traffic).
    fused_cond = {}
    fused_skip = set()
    if is_fixed and live_out is not None:
        k = 0
        while k + 1 < n:
            ins = insns[k]
            br = insns[k + 1]
            if (ins.kind == 'PURE' and ins.cond_cc is None and ins.extra == 0 and
                not ins.loop_sc and not ins.skipcard and not ins.hle_fn and
                br.kind == 'BCOND_LOCAL' and not br.loop_sc and not br.skipcard and not br.hle_fn and
                (k + 1) not in local_tgts and (k + 1) not in ext_tgts and
                live_out[k + 1] == recomp_inline.FL_NONE):
                expr = fused_cmp_br_expr(ins, br.cond_cc, thumb)
                if expr is not None:
                    fused_cond[k] = expr
                    fused_skip.add(k + 1)
                    k += 2
                    continue
            k += 1

    can_coalesce = [
        is_fixed and ins.kind == 'PURE' and not ins.loop_sc and not ins.hle_fn and not (ins.cond_cc is not None and ins.extra > 0)
        and (idx not in fused_cond)
        for idx, ins in enumerate(insns)
    ]
    boundary = [False] * n
    for i in range(n):
        if i in fused_skip:
            continue
        if i == 0 or not can_coalesce[i] or not can_coalesce[i - 1] or i in local_tgts or i in ext_tgts:
            boundary[i] = True

    entry_cases = [i for i in range(n) if boundary[i]]
    body_lines = []
    need_exit_next = False
    need_slice_bail = False
    has_loop = any(ins.loop_sc is not None for ins in insns)
    th_arg = 'true' if thumb else 'false'

    def exit_check(next_a):
        nonlocal need_exit_next
        need_exit_next = True
        return f'if (RC_UNLIKELY(cpu->RcLeft <= 0)) {{ rc_bail = 0x{next_a:08X}u; goto rc_exit_next; }}'

    def slice_bail_check(cur_a, cost):
        nonlocal need_slice_bail
        need_slice_bail = True
        return f'if (RC_UNLIKELY(cpu->RcLeft <= {cost})) {{ rc_bail = 0x{cur_a:08X}u; goto rc_slice_bail; }} cpu->RcLeft -= {cost};'

    def cyc_expr_dyn(ins):
        cc = '0' if (thumb and (ins.a & 2)) else 'cpu->CodeCycles'
        return f'({cc} + {ins.extra})' if ins.extra else cc

    i = 0
    while i < n:
        if i in fused_cond:
            cmp_ins = insns[i]
            br_ins = insns[i + 1]
            cmp_cost = cmp_ins.code_cyc
            m_taken = local_jump_cycles(sec.base, br_ins.tgt, thumb)
            c_skip = br_ins.code_cyc
            tot_taken = cmp_cost + m_taken
            tot_skip = cmp_cost + c_skip
            need_exit_next = True
            parts = []
            if cmp_cost > 0:
                need_slice_bail = True
                parts.append(f'if (RC_UNLIKELY(cpu->RcLeft <= {cmp_cost})) {{ rc_bail = 0x{cmp_ins.a:08X}u; goto rc_slice_bail; }}')
            parts.append(f'if ({fused_cond[i]}) {{ cpu->RcLeft -= {tot_taken}; if (RC_UNLIKELY(cpu->RcLeft <= 0)) {{ rc_bail = 0x{br_ins.tgt:08X}u; goto rc_exit_next; }} goto L{local[br_ins.tgt]}; }}')
            if tot_skip > 0:
                parts.append(f'if (RC_UNLIKELY((cpu->RcLeft -= {tot_skip}) <= 0)) {{ rc_bail = 0x{br_ins.a + step:08X}u; goto rc_exit_next; }}')
            body_lines.append(f'L{i}: ' + ' '.join(parts))
            i += 2
            continue
        if can_coalesce[i]:
            s = i
            e = i
            while e + 1 < n and can_coalesce[e + 1] and not boundary[e + 1]:
                e += 1
            block_cost = sum(insns[k].code_cyc + insns[k].extra for k in range(s, e + 1))
            if s == e:
                ins = insns[s]
                stmt = ins.body
                if stmt and ins.cond_cc is not None:
                    stmt = f'if (RC_CC_{ins.cond_cc}) {stmt}'
                parts = []
                if stmt:
                    parts.append(stmt)
                if block_cost > 0:
                    parts.append(f'cpu->RcLeft -= {block_cost};')
                    if s + 1 < n:
                        parts.append(exit_check(ins.a + step))
                body_lines.append(f'L{s}: ' + (' '.join(parts) if parts else ';'))
            else:
                prefix = slice_bail_check(insns[s].a, block_cost) + ' ' if block_cost > 0 else ''
                for k in range(s, e + 1):
                    ins = insns[k]
                    stmt = ins.body
                    if stmt and ins.cond_cc is not None:
                        stmt = f'if (RC_CC_{ins.cond_cc}) {stmt}'
                    head = prefix if k == s else ''
                    body_lines.append(f'L{k}: {head}{stmt}')
            i = e + 1
            continue

        ins = insns[i]
        a = ins.a
        parts = []
        if ins.hle_fn:
            parts.append(f'if (uint32_t _ht = {ins.hle_fn}(cpu)) {{ rc_chain_indirect(cpu, _ht); return; }}')
        if ins.loop_sc:
            parts.append(f'rc_sync_loop(cpu, 0x{a:08X}u); if (melonDS::RecompLoop(cpu, 0x{a:08X}u, 0x{cend:08X}u, melonDS::RcLoop::{ins.loop_sc})) return;')
        if ins.skipcard:
            parts.append(f'rc_sync_skipcard(cpu, 0x{a:08X}u);')

        if ins.kind == 'PURE':
            if not is_fixed:
                ce = cyc_expr_dyn(ins)
                if ins.cond_cc is not None:
                    c_skip = '0' if (thumb and (a & 2)) else 'cpu->CodeCycles'
                    if ins.body:
                        parts.append(f'if (RC_CC_{ins.cond_cc}) {{ {ins.body} cpu->RcLeft -= {ce}; }} else {{ cpu->RcLeft -= {c_skip}; }}')
                    else:
                        parts.append(f'cpu->RcLeft -= {c_skip};')
                else:
                    if ins.body:
                        parts.append(ins.body)
                    parts.append(f'cpu->RcLeft -= {ce};')
                parts.append(exit_check(a + step))
            elif ins.loop_sc or ins.hle_fn:
                cost = ins.code_cyc + ins.extra
                if cost > 0:
                    parts.append(slice_bail_check(a, cost))
                stmt = f'if (RC_CC_{ins.cond_cc}) {ins.body}' if (ins.cond_cc and ins.body) else ins.body
                if stmt:
                    parts.append(stmt)
            else:
                # Conditional MUL / REG_SHIFT_REG / literal load with variable extra cycles
                c_true = ins.code_cyc + ins.extra
                c_false = ins.code_cyc
                parts.append(f'if (RC_CC_{ins.cond_cc}) {{ {ins.body} cpu->RcLeft -= {c_true}; }} else {{ cpu->RcLeft -= {c_false}; }}')
                parts.append(exit_check(a + step))
        elif ins.kind == 'MEM':
            if ins.cond_cc is not None:
                c_skip = ins.code_cyc if ins.code_cyc is not None else ('0' if (thumb and (a & 2)) else 'cpu->CodeCycles')
                parts.append(f'if (RC_CC_{ins.cond_cc}) {ins.body} else {{ cpu->RcLeft -= {c_skip}; }}')
            else:
                parts.append(ins.body)
            parts.append(exit_check(a + step))
        elif ins.kind == 'T_BL_FUSED':
            if ins.code_cyc > 0:
                parts.append(slice_bail_check(a, ins.code_cyc))
            parts.append(f'{ins.body} return;')
        elif ins.kind == 'B_LOCAL':
            m_taken = local_jump_cycles(sec.base, ins.tgt, thumb)
            need_exit_next = True
            stmt = f'cpu->RcLeft -= {m_taken}; if (RC_UNLIKELY(cpu->RcLeft <= 0)) {{ rc_bail = 0x{ins.tgt:08X}u; goto rc_exit_next; }} goto L{local[ins.tgt]};'
            if ins.cond_cc is not None:
                stmt = f'if (RC_CC_{ins.cond_cc}) {{ {stmt} }}'
            parts.append(stmt)
        elif ins.kind == 'BCOND_LOCAL':
            m_taken = local_jump_cycles(sec.base, ins.tgt, thumb)
            need_exit_next = True
            parts.append(f'if (RC_CC_{ins.cond_cc}) {{ cpu->RcLeft -= {m_taken}; if (RC_UNLIKELY(cpu->RcLeft <= 0)) {{ rc_bail = 0x{ins.tgt:08X}u; goto rc_exit_next; }} goto L{local[ins.tgt]}; }}')
            c_skip = ins.code_cyc
            if c_skip > 0:
                parts.append(f'if (RC_UNLIKELY((cpu->RcLeft -= {c_skip}) <= 0)) {{ rc_bail = 0x{a + step:08X}u; goto rc_exit_next; }}')
        elif ins.kind == 'JUMP':
            if ins.cond_cc is not None:
                parts.append(f'if (RC_CC_{ins.cond_cc}) {{ {ins.body} return; }}')
                c_skip = ins.code_cyc if ins.code_cyc is not None else ('0' if (thumb and (a & 2)) else 'cpu->CodeCycles')
                if c_skip != 0:
                    need_exit_next = True
                    parts.append(f'if (RC_UNLIKELY((cpu->RcLeft -= {c_skip}) <= 0)) {{ rc_bail = 0x{a + step:08X}u; goto rc_exit_next; }}')
            else:
                parts.append(f'{ins.body} return;')
        else:  # SLOW
            slow_call = f'rc_sync_enter_slow(cpu, 0x{a:08X}u, {th_arg}); {ins.body} rc_exit_slow_call(cpu); return;'
            if ins.cond_cc is not None:
                parts.append(f'if (RC_CC_{ins.cond_cc}) {{ {slow_call} }}')
                c_skip = ins.code_cyc if ins.code_cyc is not None else ('0' if (thumb and (a & 2)) else 'cpu->CodeCycles')
                if c_skip != 0:
                    need_exit_next = True
                    parts.append(f'if (RC_UNLIKELY((cpu->RcLeft -= {c_skip}) <= 0)) {{ rc_bail = 0x{a + step:08X}u; goto rc_exit_next; }}')
            else:
                parts.append(slow_call)

        body_lines.append(f'L{i}: ' + ' '.join(parts))
        i += 1

    # Check if control can fall off the last instruction
    last = insns[-1]
    falls_off = not (last.cond_cc is None and last.kind in ('JUMP', 'B_LOCAL', 'T_BL_FUSED', 'SLOW'))

    out = [f'void {fn}(melonDS::ARMv5* cpu, melonDS::u32 addr)', '{']
    if need_exit_next or need_slice_bail or falls_off:
        out.append('    melonDS::u32 rc_bail;')
    out += [f'    switch ((addr - 0x{addr:08X}u) >> {1 if thumb else 2})', '    {']
    out += [f'    case {k}: goto L{k};' for k in entry_cases]
    out += [f'    default: rc_exit_slice(cpu, addr, {th_arg}); return;', '    }']
    out += body_lines
    if falls_off:
        out.append(f'    rc_bail = 0x{cend:08X}u;')
    if need_exit_next or falls_off:
        if need_exit_next:
            out.append('rc_exit_next:')
        out.append(f'    rc_exit_at(cpu, rc_bail, {th_arg});')
        out.append('    return;')
    if need_slice_bail:
        out.append('rc_slice_bail:')
        out.append(f'    rc_exit_slice(cpu, rc_bail, {th_arg});')
        out.append('    return;')
    out += ['}', '']
    return out, n, has_loop


def write_images(out_dir, sections):
    with open(os.path.join(out_dir, 'rc_images.S'), 'w', newline='\n') as f:
        f.write('#if defined(__APPLE__)\n'
                '    .section __TEXT,__const\n'
                '#define RC_IMAGE(name) _##name\n'
                '#else\n'
                '    .section .rodata\n'
                '#define RC_IMAGE(name) name\n'
                '#endif\n')
        for si, sec in enumerate(sections):
            img = f'rc_image_{si}.bin'
            with open(os.path.join(out_dir, img), 'wb') as image:
                image.write(sec.image)
            f.write(f'    .global RC_IMAGE(rc_image_{si})\n    .balign 16\n'
                    f'RC_IMAGE(rc_image_{si}):\n    .incbin "{img}"\n')
        f.write('#if defined(__ELF__)\n    .section .note.GNU-stack,"",%progbits\n#endif\n')


def main():
    ap = argparse.ArgumentParser(description='Recompile from the decompilation build directory, '
                                 'or from a ROM with --rom and --layout.')
    ap.add_argument('build_dir', nargs='?', help='the decompilation build directory')
    ap.add_argument('melonds_src')
    ap.add_argument('out_dir')
    ap.add_argument('--rom', help='the player ROM')
    ap.add_argument('--layout', help='layout json file')
    ap.add_argument('--only', help='comma-separated section names to recompile (default: all)')
    ap.add_argument('--sec-image', action='append', default=[],
                    help='override section image binary: name=path (e.g. ds_protect=/tmp/rc_image_119_dec.bin)')
    ap.add_argument('--max-instrs', type=int, default=FILE_MAX,
                    help='max instructions per generated C++ file (default: %(default)s)')
    ap.add_argument('--tables-only', action='store_true',
                    help='emit rc_tables.cpp, rc_images.S, rc_image_*.bin, and sources.cmake only (skip C++ chunks)')
    args = ap.parse_args()

    arm_tbl, thumb_tbl = parse_instr_tables(os.path.join(args.melonds_src, 'ARM_InstrTable.h'))
    if args.rom:
        if not args.layout:
            ap.error('--rom needs --layout')
        sections = load_sections_from_layout(args.layout, args.rom)
    else:
        if not args.build_dir:
            ap.error('give a build directory, or --rom and --layout')
        sections = load_sections(args.build_dir)
    sections.append(bios_section(args.melonds_src))

    overrides = {}
    for spec in args.sec_image:
        name, path = spec.split('=', 1)
        overrides[name] = open(path, 'rb').read()
    for si, sec in enumerate(sections):
        sec.index = si
        if sec.name in overrides:
            data = overrides[sec.name]
            assert len(data) == len(sec.image), (sec.name, len(data), len(sec.image))
            sec.image = data

    if args.only:
        keep = set(args.only.split(','))
        sections = [s for s in sections if s.name in keep]
        for si, sec in enumerate(sections):
            sec.index = si

    chunk_idx = ChunkIndex(sections)
    all_targets = None if args.tables_only else collect_all_targets(sections, arm_tbl, thumb_tbl, chunk_idx)

    final_dir = args.out_dir
    args.out_dir = final_dir + '.new'
    shutil.rmtree(args.out_dir, ignore_errors=True)
    os.makedirs(args.out_dir)

    files = []
    cur_lines = []
    cur_count = 0
    cur_has_loop = False
    chunk_rows = []
    total = 0

    def flush():
        nonlocal cur_lines, cur_count, cur_has_loop
        if not cur_lines:
            return
        name = f'rc_{len(files):03d}.cpp'
        with open(os.path.join(args.out_dir, name), 'w', newline='\n') as f:
            f.write('// Generated by tools/recomp.py. Do not edit.\n#include "recomp_gen.h"\n\n')
            if cur_has_loop:
                f.write('#include "recomp_loops.h"\n\n')
            f.write('\n'.join(cur_lines))
            f.write('\n')
        files.append(name)
        cur_lines = []
        cur_count = 0
        cur_has_loop = False

    for si, sec in enumerate(sections):
        sec_targets = None if args.tables_only else all_targets[si]
        for start, end, thumb in sec.ranges:
            step = 2 if thumb else 4
            addr = start
            while addr < end:
                cend = min(end, addr + CHUNK_MAX * step)
                if args.tables_only:
                    total += (cend - addr) // step
                else:
                    out, n, has_loop = emit_chunk(sec, addr, cend, thumb, arm_tbl, thumb_tbl, sec_targets, chunk_idx)
                    cur_lines += out
                    cur_count += n
                    cur_has_loop = cur_has_loop or has_loop
                    total += n
                fn = f'rc_s{si}_{addr:08X}'
                chunk_rows.append((addr, cend, int(thumb), si, fn))
                addr = cend
                if not args.tables_only and cur_count >= args.max_instrs:
                    flush()
    flush()

    write_images(args.out_dir, sections)

    with open(os.path.join(args.out_dir, 'rc_tables.cpp'), 'w', newline='\n') as f:
        f.write('// Generated by tools/recomp.py. Do not edit.\n#include "recomp_rt.h"\n\n')
        f.write('namespace melonDS { class ARMv5; }\n')
        for row in chunk_rows:
            f.write(f'void {row[4]}(melonDS::ARMv5*, melonDS::u32);\n')
        f.write('extern "C" {\n')
        for si in range(len(sections)):
            f.write(f'extern const unsigned char rc_image_{si}[];\n')
        f.write('}\n\n')
        for si, sec in enumerate(sections):
            f.write(f'static const RcRange rc_ranges_{si}[] = {{')
            f.write(', '.join(f'{{0x{s:08X}u, 0x{e:08X}u}}' for s, e, _ in sec.ranges))
            f.write('};\n')
        f.write('\nconst RcChunk rc_chunks[] = {\n')
        for start, end, thumb, si, fn in chunk_rows:
            f.write(f'    {{0x{start:08X}u, 0x{end:08X}u, {thumb}, {si}, {fn}}},\n')
        f.write('};\n')
        f.write(f'const melonDS::u32 rc_num_chunks = {len(chunk_rows)};\n\n')
        f.write('RcSection rc_sections[] = {\n')
        first = 0
        for si, sec in enumerate(sections):
            count = sum(1 for r in chunk_rows if r[3] == si)
            f.write(f'    {{"{sec.name}", 0x{sec.base:08X}u, 0x{len(sec.image):X}u, rc_image_{si}, '
                    f'rc_ranges_{si}, {len(sec.ranges)}, {first}, {count}}},\n')
            first += count
        f.write('};\n')
        f.write(f'const melonDS::u32 rc_num_sections = {len(sections)};\n')

    with open(os.path.join(args.out_dir, 'sources.cmake'), 'w', newline='\n') as f:
        f.write('set(RC_GENERATED_SOURCES\n')
        for name in files + ['rc_tables.cpp', 'rc_images.S']:
            f.write(f'    "${{CMAKE_CURRENT_LIST_DIR}}/{name}"\n')
        f.write(')\n')

    changed = sync_dir(args.out_dir, final_dir)
    print(f'{len(sections)} sections, {len(chunk_rows)} chunks, {total} instructions, {len(files)} files '
          f'({changed} changed)')


def sync_dir(src, dst):
    os.makedirs(dst, exist_ok=True)
    fresh = set(os.listdir(src))
    changed = 0
    img_changed = False
    for f in os.listdir(dst):
        if (f.startswith('rc_') or f == 'sources.cmake') and f not in fresh:
            os.remove(os.path.join(dst, f))
            changed += 1
    for f in fresh:
        a, b = os.path.join(src, f), os.path.join(dst, f)
        if os.path.exists(b) and filecmp.cmp(a, b, shallow=False):
            continue
        shutil.move(a, b)
        changed += 1
        if f.startswith('rc_image_') and f.endswith('.bin'):
            img_changed = True
    if img_changed:
        imgs_s = os.path.join(dst, 'rc_images.S')
        if os.path.exists(imgs_s):
            os.utime(imgs_s, None)
    shutil.rmtree(src)
    return changed


if __name__ == '__main__':
    main()
