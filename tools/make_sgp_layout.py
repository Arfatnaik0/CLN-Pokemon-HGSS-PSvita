#!/usr/bin/env python3
"""Generate a static-recompiler layout JSON for Pokemon Sacred Gold Plus (EN)
from layouts/heartgold-eu.json and the player's own patched Sacred Gold Plus
.nds ROM (patched onto HeartGold USA Rev. 0 / IPKE).

Contains only addresses, ARM/Thumb code ranges, SHA-1 section hashes, and
watched application/focus symbol addresses (zero copyrighted game code or data).

Usage:
  python3 tools/make_sgp_layout.py \
      --rom "ROM/Sacred Gold Plus 1.3.6 EN.nds" \
      --out layouts/sgp-en.json

  # Optional: pass vanilla HeartGold USA (IPKE) ROM for exact byte-diff audit:
  python3 tools/make_sgp_layout.py \
      --rom "ROM/Sacred Gold Plus 1.3.6 EN.nds" \
      --base-rom "ROM/Pokemon - HeartGold Version (USA).nds" \
      --out layouts/sgp-en.json
"""
import argparse
import collections
import hashlib
import json
import os
import struct
import sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)

from ndsrom import read_rom
from recomp import autoload_image, parse_autoloads, parse_instr_tables, sext


SGP_RESERVE_BASE = 0x023C8000
SGP_RESERVE_END = 0x023E0000
SGP_RESERVE_SIZE = SGP_RESERVE_END - SGP_RESERVE_BASE

# Reference SHA-256 of published Sacred Gold Plus 1.3.6 EN (informational check).
SGP_136_EN_SHA256 = "244e574ab26055912f020af8201e28ff3f9dc10085a9e8e0e5b5b4a8d575612d"

# Structured descriptors installed by Sacred Gold Plus 1.3.x:
SGP_SETTINGS_TEMPLATE = 0x020FA354  # OverlayManagerTemplate {init, main, exit, ovl_id}
SGP_GUIDE_TEMPLATE = 0x023D7B10     # OverlayManagerTemplate {init, main, exit, ovl_id}
SGP_UI_MODULE_SEED = 0x023D7B60     # "UIM1" (0x314D4955): overlay 54 entry offsets
SGP_UI_TABLE_DESC = 0x023CB1A0      # "UIT1" (0x31544955): shiny/training UI callbacks
SGP_TRAINING_BIND_PTR = 0x023CB130  # training_ui_bind function pointer
SGP_OVERLAY54_BASE = 0x021E5900
SGP_OVERLAY18_CHART_BASE = 0x021FBE60
SGP_OVERLAY18_CHART_END = 0x021FC240

SGP_ONBOARDING_TEMPLATES = (0x023D9F40, 0x023D9F50)  # sgp.opzioni Continue / New Game templates
# 5-word literal pool fingerprint of menu_reads.S (.Lpath0, .Ltable, .Lmodels, .Lfonts, .Lcache)
SGP_MENU_READS_POOL_SIG = struct.pack("<5I", 0x0210F1F0, 0x023CE100, 0x023CE248, 0x023CE39C, 0x023CE3A4)
SGP_MENU_READS_CODE_RANGE = (0x023CDE40, 0x023CE100)
SGP_MENU_READS_DATA_RANGE = (0x023CE100, 0x023CE7F0)

# Known non-code spans inside the 0x023C8000..0x023E0000 3rd autoload reserve
# (derived from Sacred Gold Plus source/sgp131/data/reserve-map.json and
# source/docs/arm9-reserve-map.json). Pre-marking these as DATA prevents the
# CFG walker from ever decoding guards, metadata, or mutable runtime state.
SGP_RESERVE_DATA_SPANS = (
    # Lower 32 KB (0x023C8000..0x023D0000)
    (0x023C8000, 0x023C8100),  # shiny.guard.lower + shiny.header
    (0x023CB100, 0x023CB800),  # shiny.api-config (UIT1) + shiny.state
    (0x023CE7F0, 0x023CE900),  # ui.bridge.guard + plus-ui.shiny-state
    (0x023CFF00, 0x023D0000),  # shiny.guard.upper
    # Middle 32 KB (0x023D0000..0x023D8000)
    (0x023D0000, 0x023D0100),  # guard.lower + development.header
    (0x023D3000, 0x023D4000),  # training.state
    (0x023D4C00, 0x023D4C10),  # fieldbook.guard
    (0x023D6E00, 0x023D6E10),  # training.ui.guard
    (0x023D7210, 0x023D746C),  # physical.slot + narrative.spawn_table + successor.guard
    (0x023D7700, 0x023D8000),  # plus-ui.context + field-guide.config-state + guard.upper
    # Legacy 1.2 32 KB (0x023D8000..0x023E0000)
    (0x023D8000, 0x023D8040),  # canarino.basso + intestazione
    (0x023D8080, 0x023D8100),  # padding.allineamento.d1 (sgp.plus Thumb code sits at 0x023D8100..0x023D8414)
    (0x023D8500, 0x023D8900),  # sgp.plus tab_trainer/tab_wild/state/canary/free tail
    (0x023D8990, 0x023D8A00),  # sgp.npc margin + runtime state
    (0x023D8A00, 0x023D8AA8),  # canarino.npc + camera.eccezioni.1.2 + canarino.camera
    (0x023D8DF0, 0x023D8F00),  # sgp.anim canary + tab_u + par + state + fighter slots
    (0x023D8F00, 0x023D9000),  # sgp.salvataggio (save chunk buffer + canary)
    (0x023D9EC0, 0x023DA000),  # sgp.opzioni graphics/table/templates/state/canary
    (0x023DA040, 0x023DA250),  # sgp.wifi SgpW1 runtime + reserved + SgpW1Stato config
    (0x023DA7F0, 0x023DA800),  # sgp.wifi canary
    (0x023DA800, 0x023DAC00),  # sgp.opzioni.testi (onboarding text bank + canary)
    (0x023DB2E0, 0x023DB500),  # sgp.borsa original cmd pointers + relay + keys + canary
    (0x023DBB00, 0x023DBC60),  # sgp.anim2 canary + tables + stop sites + state + fighter slots (0x023DBC60 is OAM wrapper code)
    (0x023DD700, 0x023DEB00),  # sgp.capacita_borsa Borsa594 state/mirror/journal
    (0x023DEB40, 0x023DEB8C),  # canarino + padding + camera.eccezioni.dismessa
    (0x023DFDC4, 0x023E0000),  # borsa.bss + buco + camera.stato
)

# Known Thumb/ARM entry addresses inside sgp_reserve (secondary seeds;
# validated against non-zero non-guard bytes before enqueuing).
SGP_RESERVE_KNOWN_SEEDS = (
    (0x023D8040, True),   # sgp.cascata
    (0x023D8100, True),   # sgp.plus (sgp_trainer_hook / sgp_wild_hook blob)
    (0x023D8220, True),   # sgp.plus save hooks (sgp_gancio_carica / sgp_gancio_salva)
    (0x023D8AA8, True),   # sgp.gb_sounds_evolution
    (0x023D8AC8, True),   # sgp.pokegear_autocull
    (0x023D8AEC, True),   # sgp.waterfall_facing
    (0x023DA000, False),  # sgp.wifi ARM veneer G2 (DWCi_BuildApSearchList)
    (0x023DA020, False),  # sgp.wifi ARM veneer G3 (DWC_ConnectInetAsync)
    (0x023DA250, True),   # sgp.wifi Thumb blob (wifi_slot4)
    (0x023DAC00, True),   # sgp.caramelle
    (0x023DAD00, True),   # sgp.borsa cmd 125 entry
    (0x023DAD08, True),   # sgp.borsa cmd 127 entry
    (0x023DBC60, True),   # sgp.anim2 OAM copy wrapper (1.2.4 maintenance tail)
    (0x023DBD00, True),   # sgp.borsa_lotta
    (0x023DBE00, True),   # sgp.squadra_lotta
    (0x023DCD30, True),   # bag_order compact (0x023DCD31)
    (0x023DCDA6, True),   # bag_order sort (0x023DCDA7)
    (0x023DEB00, True),   # sgp.soul_dew
    (0x023DEB20, True),   # sgp.wonder_card
    (0x023DEB8C, True),   # camera.codice
    (0x023DEBE0, True),   # repellente.corpo
    (0x023DEC80, True),   # borsa.text
)

# Valid ARM/Thumb handlers that should never appear inside uninitialized zero padding.
_ZERO_PADDING_RUN = 16


def _is_in_spans(addr, spans):
    for lo, hi in spans:
        if lo <= addr < hi:
            return True
    return False


def _looks_like_zero_or_canary(img, off):
    if off < 0 or off + 4 > len(img):
        return True
    w = struct.unpack_from("<I", img, off)[0]
    if w in (0x00000000, 0xFFFFFFFF):
        return True
    if (w & 0xFFFF0000) == 0xCA5A0000:
        return True
    return False


def _add_fn_ptr_seed(ptr, lo, hi, out_seeds, data_spans=()):
    """Interpret a 32-bit ARM/Thumb function pointer (bit 0 = Thumb) within [lo, hi)."""
    if ptr == 0 or ptr == 0xFFFFFFFF:
        return False
    thumb = bool(ptr & 1)
    addr = ptr & ~1
    if not (lo <= addr < hi):
        return False
    if not thumb and (addr & 3):
        return False
    if _is_in_spans(addr, data_spans):
        return False
    out_seeds.add((addr, thumb))
    return True


def _extract_cfg(base, img, seeds, arm_tbl, thumb_tbl, data_spans=(),
                 collect_ptr_range=None, ext_targets=None,
                 follow_internal_pool_ptrs=False, max_addr=None):
    """Recursive-descent ARMv5 / Thumb CFG walker separating executable code
    from PC-relative literal pools, switch tables, and pre-marked data spans.

    Returns (state_bytearray, named_set) where state bytes are:
      0 = unreached, 1 = ARM code, 2 = Thumb code, 3 = DATA
    """
    n_bytes = len(img)
    end_addr = base + n_bytes if max_addr is None else min(base + n_bytes, max_addr)
    state = bytearray(n_bytes)
    named = set()
    queue = collections.deque()

    def mark_data(addr, size):
        if addr < base or addr + size > end_addr:
            return
        off = addr - base
        for k in range(size):
            if state[off + k] == 0:
                state[off + k] = 3

    for lo, hi in data_spans:
        if hi <= base or lo >= end_addr:
            continue
        cl = max(lo, base)
        ch = min(hi, end_addr)
        for off in range(cl - base, ch - base):
            state[off] = 3

    def enqueue(addr, thumb, is_named=False):
        if addr < base or addr >= end_addr:
            if ext_targets is not None and collect_ptr_range is not None:
                tlo, thi = collect_ptr_range
                if tlo <= addr < thi:
                    ext_targets.add((addr, thumb))
            return
        step = 2 if thumb else 4
        if addr & (step - 1):
            return
        off = addr - base
        if state[off] != 0:
            if is_named and state[off] in (1, 2):
                named.add(addr)
            return
        if is_named:
            named.add(addr)
        queue.append((addr, thumb))

    def inspect_literal_pool_word(pool_addr):
        if not (base <= pool_addr <= end_addr - 4):
            return
        w = struct.unpack_from("<I", img, pool_addr - base)[0]
        if ext_targets is not None and collect_ptr_range is not None:
            tlo, thi = collect_ptr_range
            if tlo <= (w & ~1) < thi:
                # Only treat Thumb pointers (odd) or 4-byte aligned ARM pointers
                # outside known data spans as external code seeds.
                if (w & 1) or (w & 3) == 0:
                    ext_targets.add((w & ~1, bool(w & 1)))
        if follow_internal_pool_ptrs and (w & 1):
            tgt = w & ~1
            if base <= tgt < end_addr and not _is_in_spans(tgt, data_spans):
                off = tgt - base
                if off + 2 <= len(img) and state[off] == 0:
                    h0 = struct.unpack_from("<H", img, off)[0]
                    # Accept Thumb function prologues (`PUSH {..., lr}` / `PUSH {...}` / `SUB sp`).
                    if (h0 & 0xFE00) == 0xB400 or (h0 & 0xFF80) == 0xB080:
                        enqueue(tgt, True, is_named=True)

    def is_valid_thumb_jump_table(tbl_addr, max_entries=64):
        targets = []
        a = tbl_addr
        for _ in range(max_entries):
            if a + 2 > end_addr:
                break
            opc = struct.unpack_from("<H", img, a - base)[0]
            if thumb_tbl[(opc >> 6) & 0x3FF] == "T_B":
                tgt = (a + 4 + (sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
                if base <= tgt < end_addr:
                    targets.append((a, tgt))
                    a += 2
                    continue
            break
        return targets

    def decode_thumb_switch_table(a):
        direct_bs = is_valid_thumb_jump_table(a + 2)
        if len(direct_bs) >= 2:
            for ba, tgt in direct_bs:
                enqueue(ba, True, False)
                enqueue(tgt, True, False)
            return

        off = a - base
        n_cases = None
        tbl_addr = None
        tbl_elem = 0
        for back in range(2, min(36, off + 1), 2):
            p = struct.unpack_from("<H", img, off - back)[0]
            ph = thumb_tbl[(p >> 6) & 0x3FF]
            if n_cases is None and ph == "T_CMP_IMM":
                n_cases = (p & 0xFF) + 1
            if tbl_addr is None:
                if ph == "T_LDR_PCREL":
                    pool = ((a - back + 4) & ~3) + ((p & 0xFF) << 2)
                    if base <= pool <= end_addr - 4:
                        val = struct.unpack_from("<I", img, pool - base)[0]
                        if base <= val < end_addr:
                            tbl_addr = val
                elif ph == "T_ADD_PCREL":
                    val = ((a - back + 4) & ~3) + ((p & 0xFF) << 2)
                    if base <= val < end_addr:
                        tbl_addr = val
            if tbl_elem == 0:
                if ph in ("T_LDRH_REG", "T_LDRSH_REG"):
                    tbl_elem = 2
                elif ph in ("T_LDRB_REG", "T_LDRSB_REG"):
                    tbl_elem = 1
                elif ph == "T_LDR_REG":
                    tbl_elem = 4

        if tbl_addr is None and n_cases is not None and 2 <= n_cases <= 128:
            for cand_base in (a + 2, (a + 4) & ~3):
                if tbl_elem == 2 and cand_base + n_cases * 2 <= end_addr:
                    ok = True
                    tgts = []
                    for i in range(n_cases):
                        delta = struct.unpack_from("<h", img, cand_base - base + i * 2)[0]
                        tgt = (a + 4 + delta) & 0xFFFFFFFF
                        if not (base <= tgt < end_addr and (tgt & 1) == 0 and tgt >= cand_base + n_cases * 2):
                            ok = False
                            break
                        tgts.append(tgt)
                    if ok:
                        mark_data(cand_base, n_cases * 2)
                        for tgt in tgts:
                            enqueue(tgt, True, False)
                        return

        if tbl_addr is not None and n_cases is not None and 2 <= n_cases <= 256:
            if tbl_elem == 4 and tbl_addr + n_cases * 4 <= end_addr:
                tgts = []
                ok = True
                for i in range(n_cases):
                    w = struct.unpack_from("<I", img, tbl_addr - base + i * 4)[0]
                    if base <= (w & ~1) < end_addr:
                        tgts.append((w & ~1, bool(w & 1)))
                    elif base <= ((a + 4 + sext(w, 32)) & ~1) < end_addr:
                        tgts.append((((a + 4 + sext(w, 32)) & ~1), True))
                    else:
                        ok = False
                        break
                if ok:
                    mark_data(tbl_addr, n_cases * 4)
                    for tgt, tm in tgts:
                        enqueue(tgt, tm, False)
            elif tbl_elem == 2 and tbl_addr + n_cases * 2 <= end_addr:
                tgts = []
                ok = True
                for i in range(n_cases):
                    d = struct.unpack_from("<h", img, tbl_addr - base + i * 2)[0]
                    tgt = (a + 4 + d) & 0xFFFFFFFF
                    if base <= tgt < end_addr and (tgt & 1) == 0:
                        tgts.append(tgt)
                    else:
                        ok = False
                        break
                if ok:
                    mark_data(tbl_addr, n_cases * 2)
                    for tgt in tgts:
                        enqueue(tgt, True, False)
            elif tbl_elem == 1 and tbl_addr + n_cases <= end_addr:
                # Clang Thumb jump tables sometimes use unsigned byte offsets (`ldrb rX, [tbl, rY]; lsl rX, #1; add pc, rX`).
                tgts = []
                ok = True
                for i in range(n_cases):
                    b = img[tbl_addr - base + i]
                    tgt = (a + 4 + b * 2) & 0xFFFFFFFF
                    if base <= tgt < end_addr and (tgt & 1) == 0:
                        tgts.append(tgt)
                    else:
                        ok = False
                        break
                if ok:
                    mark_data(tbl_addr, n_cases)
                    for tgt in tgts:
                        enqueue(tgt, True, False)

    def decode_arm_switch_table(a, opc):
        off = a - base
        n_cases = None
        for back in range(4, min(28, off + 1), 4):
            p = struct.unpack_from("<I", img, off - back)[0]
            if (p & 0x0FE0F000) == 0x03500000:
                rot = ((p >> 8) & 0xF) * 2
                imm8 = p & 0xFF
                imm = ((imm8 >> rot) | (imm8 << (32 - rot))) & 0xFFFFFFFF if rot else imm8
                if 1 <= imm <= 255:
                    n_cases = imm + 1
                    break
        if n_cases is None:
            return
        if (opc & 0x0FFF0FF0) == 0x079FF100:
            tbl = a + 8
            if tbl + n_cases * 4 <= end_addr:
                mark_data(tbl, n_cases * 4)
                for i in range(n_cases):
                    w = struct.unpack_from("<I", img, tbl - base + i * 4)[0]
                    if base <= (w & ~1) < end_addr:
                        enqueue(w & ~1, bool(w & 1), False)
        elif (opc & 0x0FFF0FF0) == 0x008FF100:
            tbl = a + 8
            if tbl + n_cases * 4 <= end_addr:
                for i in range(n_cases):
                    enqueue(tbl + i * 4, False, False)

    for addr, thumb in seeds:
        enqueue(addr, thumb, is_named=True)

    while queue:
        a, thumb = queue.popleft()
        step = 2 if thumb else 4
        code_tag = 2 if thumb else 1
        pc_reg = {}  # reg -> (target_val, set_addr) for short adr/ldr + blx/bx sequences

        while base <= a <= end_addr - step:
            off = a - base
            if state[off] != 0 or any(state[off + k] != 0 for k in range(step)):
                break
            for k in range(step):
                state[off + k] = code_tag

            if thumb:
                opc = struct.unpack_from("<H", img, off)[0]
                h = thumb_tbl[(opc >> 6) & 0x3FF]
                if h == "T_LDR_PCREL":
                    rd = (opc >> 8) & 7
                    pool = ((a + 4) & ~3) + ((opc & 0xFF) << 2)
                    mark_data(pool, 4)
                    inspect_literal_pool_word(pool)
                    if base <= pool <= end_addr - 4:
                        pc_reg[rd] = (struct.unpack_from("<I", img, pool - base)[0], a)
                elif h == "T_ADD_PCREL":
                    rd = (opc >> 8) & 7
                    val = ((a + 4) & ~3) + ((opc & 0xFF) << 2)
                    pc_reg[rd] = (val, a)
                elif h == "T_B":
                    tgt = (a + 4 + (sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
                    enqueue(tgt, True, False)
                    break
                elif h == "T_BCOND":
                    cond = (opc >> 8) & 0xF
                    if cond < 14:
                        tgt = (a + 4 + (sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF
                        enqueue(tgt, True, False)
                elif h == "T_BL_LONG_1" and a + 2 <= end_addr - 2:
                    opc2 = struct.unpack_from("<H", img, off + 2)[0]
                    h2 = thumb_tbl[(opc2 >> 6) & 0x3FF]
                    if h2 == "T_BL_LONG_2":
                        is_bl = bool(opc2 & (1 << 12))
                        if is_bl or not (opc2 & 1):
                            state[off + 2] = code_tag
                            state[off + 3] = code_tag
                            lr = (a + 4 + (sext(opc & 0x7FF, 11) << 12)) & 0xFFFFFFFF
                            raw_t = (lr + ((opc2 & 0x7FF) << 1)) & 0xFFFFFFFF
                            if not is_bl:
                                enqueue(raw_t & ~3, False, is_named=True)
                            else:
                                enqueue(raw_t, True, is_named=True)
                            pc_reg.clear()
                            a += 4
                            continue
                elif h == "T_BLX_REG":
                    rm = (opc >> 3) & 0xF
                    if rm in pc_reg and a - pc_reg[rm][1] <= 8:
                        val = pc_reg[rm][0]
                        tgt_thumb = bool(val & 1)
                        tgt_addr = val & (~1 if tgt_thumb else ~3)
                        if not _is_in_spans(tgt_addr, data_spans):
                            enqueue(tgt_addr, tgt_thumb, is_named=True)
                    pc_reg.clear()
                elif h == "T_POP" and (opc & 0x0100):
                    break
                elif h == "T_BX":
                    rm = (opc >> 3) & 0xF
                    if rm != 14 and rm in pc_reg and a - pc_reg[rm][1] <= 8:
                        val = pc_reg[rm][0]
                        tgt_thumb = bool(val & 1)
                        tgt_addr = val & (~1 if tgt_thumb else ~3)
                        if not _is_in_spans(tgt_addr, data_spans):
                            enqueue(tgt_addr, tgt_thumb, is_named=False)
                    break
                elif h in ("T_MOV_HIREG", "T_ADD_HIREG"):
                    if (opc & 0x0087) == 0x0087:
                        if h == "T_ADD_HIREG":
                            decode_thumb_switch_table(a)
                        break
                    rd = (opc & 7) | ((opc >> 4) & 8)
                    rm = (opc >> 3) & 0xF
                    if h == "T_MOV_HIREG" and rm in pc_reg and a - pc_reg[rm][1] <= 8:
                        pc_reg[rd] = (pc_reg[rm][0], a)
                    else:
                        pc_reg.pop(rd, None)
                else:
                    if h not in ("T_PUSH", "T_POP"):
                        pc_reg.pop(opc & 7, None)
                a += 2
            else:
                opc = struct.unpack_from("<I", img, off)[0]
                cond = (opc >> 28) & 0xF
                if cond == 0xF:
                    if (opc & 0xFE000000) == 0xFA000000:
                        tgt = (a + 8 + (sext(opc & 0xFFFFFF, 24) << 2) + ((opc >> 23) & 2)) & 0xFFFFFFFF
                        enqueue(tgt, True, is_named=True)
                    a += 4
                    continue

                if (opc & 0x0D3F0000) == 0x051F0000:
                    imm = opc & 0xFFF
                    u = (opc >> 23) & 1
                    pool = (a + 8 + imm) if u else (a + 8 - imm)
                    mark_data(pool, 4)
                    inspect_literal_pool_word(pool)
                elif (opc & 0x0F5F0090) == 0x011F0090 and (opc & 0x00400000):
                    imm = ((opc >> 4) & 0xF0) | (opc & 0xF)
                    u = (opc >> 23) & 1
                    pool = (a + 8 + imm) if u else (a + 8 - imm)
                    mark_data(pool, 4)

                if (opc & 0x0E000000) == 0x0A000000:
                    tgt = (a + 8 + (sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
                    is_bl = bool(opc & 0x01000000)
                    enqueue(tgt, False, is_named=is_bl)
                    if not is_bl and cond == 0xE:
                        break
                elif (opc & 0x0FFFFFF0) == 0x012FFF10:
                    if cond == 0xE:
                        break
                elif (opc & 0x0FFF0FF0) in (0x079FF100, 0x008FF100):
                    decode_arm_switch_table(a, opc)
                    if cond == 0xE:
                        break
                elif (opc & 0x0E108000) == 0x08108000:
                    if cond == 0xE:
                        break
                elif (opc & 0x0C50F000) == 0x0410F000:
                    if cond == 0xE:
                        break
                elif (opc & 0x0C000000) == 0x00000000 and ((opc >> 12) & 0xF) == 15:
                    op = (opc >> 21) & 0xF
                    if op not in (8, 9, 10, 11) and not ((opc & 0x00000090) == 0x00000090):
                        if cond == 0xE:
                            break
                a += 4

    return state, named


def _state_to_ranges(base, state, limit_bytes=None):
    """Convert a per-byte state map (1=ARM, 2=Thumb) into [[start, end, thumb], ...]."""
    n = len(state) if limit_bytes is None else min(len(state), limit_bytes)
    ranges = []
    i = 0
    while i < n:
        tag = state[i]
        if tag not in (1, 2):
            i += 1
            continue
        thumb = 1 if tag == 2 else 0
        step = 2 if thumb else 4
        if (base + i) & (step - 1):
            i += 1
            continue
        j = i + step
        while j + step <= n and all(state[j + k] == tag for k in range(step)):
            j += step
        if j > i:
            ranges.append([base + i, base + j, thumb])
        i = j
    return ranges


def _ranges_to_state(base, n_bytes, ranges):
    state = bytearray(n_bytes)
    end_addr = base + n_bytes
    for s, e, th in ranges:
        if e <= base or s >= end_addr:
            continue
        cl = max(s, base)
        ch = min(e, end_addr)
        tag = 2 if th else 1
        for off in range(cl - base, ch - base):
            state[off] = tag
    return state


def _scan_thumb_prologues(base, img, data_spans=(), existing_state=None):
    """Conservative secondary seed scan for Thumb `PUSH {..., lr}` prologues
    at 2-byte aligned offsets following a return (`POP {..., pc}`, `BX lr`, or NOP/zero pad)."""
    seeds = []
    n = len(img)
    for off in range(0, n - 4, 2):
        addr = base + off
        if _is_in_spans(addr, data_spans):
            continue
        if existing_state is not None and existing_state[off] != 0:
            continue
        h0 = struct.unpack_from("<H", img, off)[0]
        # Thumb PUSH {..., lr}: 0xB500..0xB5FF
        if (h0 & 0xFF00) != 0xB500:
            continue
        if off == 0:
            seeds.append((addr, True))
            continue
        prev = struct.unpack_from("<H", img, off - 2)[0]
        # Preceded by POP {..., pc} (0xBDxx), BX lr (0x4770), NOP (0x46C0 / 0x0000), or 4-byte align pad
        if (prev & 0xFF00) == 0xBD00 or prev in (0x4770, 0x46C0, 0x0000):
            seeds.append((addr, True))
    return seeds


def _merge_retail_and_cfg(base, img, retail_ranges, retail_named, arm_tbl, thumb_tbl,
                          base_img=None, data_spans=(), ext_targets=None, max_addr=None):
    """Preserve unchanged retail ranges while re-walking modified spans and
    extended tails so newly inserted hooks/literal pools are split accurately."""
    n = len(img)
    eff_end = base + n if max_addr is None else min(base + n, max_addr)
    retail_state = _ranges_to_state(base, n, retail_ranges)

    # Seed CFG walker from all retail named functions + range starts (within bounds)
    seeds = set()
    for a in retail_named:
        if base <= a < eff_end:
            off = a - base
            if retail_state[off] in (1, 2):
                seeds.add((a, retail_state[off] == 2))
    for s, e, th in retail_ranges:
        if base <= s < eff_end:
            seeds.add((s, bool(th)))

    # If a vanilla base image is available, identify exact modified ranges so
    # unmodified retail ranges remain untouched bit-for-bit.
    modified_mask = None
    if base_img is not None:
        modified_mask = bytearray(n)
        common = min(len(base_img), n)
        for i in range(common):
            if img[i] != base_img[i]:
                modified_mask[i] = 1
        for i in range(common, n):
            modified_mask[i] = 1

    cfg_state, cfg_named = _extract_cfg(
        base, img, seeds, arm_tbl, thumb_tbl,
        data_spans=data_spans,
        collect_ptr_range=(SGP_RESERVE_BASE, SGP_RESERVE_END),
        ext_targets=ext_targets,
        follow_internal_pool_ptrs=False,
        max_addr=eff_end,
    )

    # Merge strategy:
    # - Pre-marked data_spans always remain DATA (0/3).
    # - Any byte CFG reached as literal-pool DATA (3) inside a modified span
    #   (or anywhere when base_img is unavailable) overrides retail code.
    # - Any new code discovered by CFG (e.g., extended overlay tails) is kept.
    # - Untouched retail code (including indirect-only functions) is preserved.
    merged = bytearray(n)
    limit = eff_end - base
    for i in range(limit):
        in_data = _is_in_spans(base + i, data_spans)
        is_mod = (modified_mask is None) or bool(modified_mask[i])
        if in_data:
            merged[i] = 3
        elif not is_mod and retail_state[i] in (1, 2):
            merged[i] = retail_state[i]
        elif cfg_state[i] == 3:
            merged[i] = 3
        elif cfg_state[i] in (1, 2):
            merged[i] = cfg_state[i]
        elif retail_state[i] in (1, 2):
            merged[i] = retail_state[i]

    ranges = _state_to_ranges(base, merged, limit_bytes=limit)
    valid_named = set()
    for a in set(retail_named) | cfg_named:
        if base <= a < eff_end:
            off = a - base
            if merged[off] in (1, 2):
                valid_named.add(a)
    return ranges, sorted(valid_named)


def _read_uim1_seed(reserve_img):
    """Parse SGP's UIM1 descriptor at 0x023D7B60 inside the 0x023C8000 reserve.

    Returns dict with overlay54 init/main/exit addresses if valid, else None.
    """
    off = SGP_UI_MODULE_SEED - SGP_RESERVE_BASE
    if off < 0 or off + 24 * 4 > len(reserve_img):
        return None
    words = struct.unpack_from("<24I", reserve_img, off)
    if words[0] != 0x314D4955:  # "UIM1"
        return None
    ovl_id = words[4]
    base = words[6]
    size = words[7]
    init_off, main_off, exit_off = words[13], words[14], words[15]
    return {
        "overlay_id": ovl_id,
        "base": base,
        "size": size,
        "init": (base + init_off) & ~1,
        "main": (base + main_off) & ~1,
        "exit": (base + exit_off) & ~1,
        "init_thumb": bool((base + init_off) & 1) or True,
        "main_thumb": bool((base + main_off) & 1) or True,
        "exit_thumb": bool((base + exit_off) & 1) or True,
    }


def _collect_descriptor_seeds(main_image, reserve_img, reserve_seeds, data_spans=SGP_RESERVE_DATA_SPANS):
    """Extract guaranteed function-pointer seeds from SGP's structured tables.

    Returns (settings_init, guide_init) guest addresses (or None if absent).
    """
    settings_init = None
    guide_init = None

    # 1. Settings OverlayManagerTemplate in ARM9 at 0x020FA354
    st_off = SGP_SETTINGS_TEMPLATE - 0x02000000
    if 0 <= st_off and st_off + 16 <= len(main_image):
        ptrs = struct.unpack_from("<3I", main_image, st_off)
        for idx, ptr in enumerate(ptrs):
            if _add_fn_ptr_seed(ptr, SGP_RESERVE_BASE, SGP_RESERVE_END, reserve_seeds, data_spans) and idx == 0:
                settings_init = ptr & ~1

    # 2. Guide OverlayManagerTemplate in reserve at 0x023D7B10
    gt_off = SGP_GUIDE_TEMPLATE - SGP_RESERVE_BASE
    if 0 <= gt_off and gt_off + 16 <= len(reserve_img):
        ptrs = struct.unpack_from("<3I", reserve_img, gt_off)
        for idx, ptr in enumerate(ptrs):
            if _add_fn_ptr_seed(ptr, SGP_RESERVE_BASE, SGP_RESERVE_END, reserve_seeds, data_spans) and idx == 0:
                guide_init = ptr & ~1

    # 3. UIT1 settings/shiny/training descriptor at 0x023CB1A0
    ut_off = SGP_UI_TABLE_DESC - SGP_RESERVE_BASE
    if 0 <= ut_off and ut_off + 20 * 4 <= len(reserve_img):
        words = struct.unpack_from("<20I", reserve_img, ut_off)
        if words[0] == 0x31544955:  # "UIT1"
            for ptr in words[4:15]:
                _add_fn_ptr_seed(ptr, SGP_RESERVE_BASE, SGP_RESERVE_END, reserve_seeds, data_spans)

    # 4. training_ui_bind pointer at 0x023CB130
    tb_off = SGP_TRAINING_BIND_PTR - SGP_RESERVE_BASE
    if 0 <= tb_off and tb_off + 4 <= len(reserve_img):
        ptr = struct.unpack_from("<I", reserve_img, tb_off)[0]
        _add_fn_ptr_seed(ptr, SGP_RESERVE_BASE, SGP_RESERVE_END, reserve_seeds, data_spans)

    # 5. sgp.opzioni onboarding Continue / New Game OverlayManagerTemplates (0x023D9F40 / 0x023D9F50)
    for tmpl_addr in SGP_ONBOARDING_TEMPLATES:
        ot_off = tmpl_addr - SGP_RESERVE_BASE
        if 0 <= ot_off and ot_off + 16 <= len(reserve_img):
            for ptr in struct.unpack_from("<3I", reserve_img, ot_off):
                _add_fn_ptr_seed(ptr, SGP_RESERVE_BASE, SGP_RESERVE_END, reserve_seeds, data_spans)

    # 6. Known legacy 1.2 resident entry addresses (only if non-zero & non-canary)
    for addr, thumb in SGP_RESERVE_KNOWN_SEEDS:
        off = addr - SGP_RESERVE_BASE
        if not _is_in_spans(addr, data_spans) and not _looks_like_zero_or_canary(reserve_img, off):
            reserve_seeds.add((addr, thumb))

    return settings_init, guide_init


def _build_fresh_section_ranges(base, img, seeds, arm_tbl, thumb_tbl,
                                data_spans=(), ext_targets=None,
                                scan_prologues=True):
    """Build code ranges from scratch for a new/rewritten SGP section
    (sgp_reserve, rewritten overlay 54, or extra overlay 126)."""
    state, named = _extract_cfg(
        base, img, seeds, arm_tbl, thumb_tbl,
        data_spans=data_spans,
        collect_ptr_range=(SGP_RESERVE_BASE, SGP_RESERVE_END),
        ext_targets=ext_targets,
        follow_internal_pool_ptrs=True,
    )
    if scan_prologues:
        extra = _scan_thumb_prologues(base, img, data_spans=data_spans, existing_state=state)
        if extra:
            all_seeds = set(seeds) | set(extra)
            state, named = _extract_cfg(
                base, img, all_seeds, arm_tbl, thumb_tbl,
                data_spans=data_spans,
                collect_ptr_range=(SGP_RESERVE_BASE, SGP_RESERVE_END),
                ext_targets=ext_targets,
                follow_internal_pool_ptrs=True,
            )
    ranges = _state_to_ranges(base, state)
    valid_named = sorted(a for a in named if base <= a < base + len(img) and state[a - base] in (1, 2))
    return ranges, valid_named


def generate_sgp_layout(rom_path, base_layout_path, melonds_src, base_rom_path=None):
    with open(rom_path, "rb") as f:
        rom_bytes = f.read()
    code = rom_bytes[0x0C:0x10].decode("ascii", "replace")
    if code != "IPKE":
        raise SystemExit(f"Expected HeartGold USA/EN game code 'IPKE', got {code!r}")

    rom_sha1 = hashlib.sha1(rom_bytes).hexdigest()
    rom_sha256 = hashlib.sha256(rom_bytes).hexdigest()
    ovt_size = struct.unpack_from("<I", rom_bytes, 0x54)[0]
    ovl_count = ovt_size // 32

    main_image, overlays = read_rom(rom_path)
    autoloads = parse_autoloads(main_image)
    autoload_by_base = {addr: (size, bss, data) for addr, size, bss, data in autoloads}
    if SGP_RESERVE_BASE not in autoload_by_base:
        raise SystemExit(
            f"Missing Sacred Gold Plus 3rd autoload at 0x{SGP_RESERVE_BASE:08X} "
            f"(found autoloads: {[hex(a) for a in autoload_by_base]}). "
            "Is this a Sacred Gold Plus 1.3.x ROM?"
        )

    reserve_size, _, reserve_img = autoload_by_base[SGP_RESERVE_BASE]
    if reserve_size != SGP_RESERVE_SIZE:
        print(f"[sgp-layout] NOTE: reserve size is {reserve_size} bytes (expected {SGP_RESERVE_SIZE})", file=sys.stderr)

    # Check static ARM9 initialized end (dati0) so main ranges never spill into autoload payloads.
    static_end = 0x02111860
    marker = struct.pack("<I", 0xDEC00621)
    mpos = main_image.find(marker)
    if mpos >= 0x1C:
        _, _, dati0 = struct.unpack_from("<3I", main_image, mpos - 0x1C)
        if 0x02004000 < dati0 < 0x02200000:
            static_end = dati0

    base_main = None
    base_overlays = {}
    if base_rom_path:
        base_main, base_overlays = read_rom(base_rom_path)

    base_layout = json.load(open(base_layout_path))
    arm_tbl, thumb_tbl = parse_instr_tables(os.path.join(melonds_src, "ARM_InstrTable.h"))

    reserve_data_spans = list(SGP_RESERVE_DATA_SPANS)
    mr_lo = SGP_MENU_READS_CODE_RANGE[0] - SGP_RESERVE_BASE
    mr_hi = SGP_MENU_READS_CODE_RANGE[1] - SGP_RESERVE_BASE
    if 0 <= mr_lo < mr_hi <= len(reserve_img) and SGP_MENU_READS_POOL_SIG in reserve_img[mr_lo:mr_hi]:
        # menu_reads.S places immutable NARC tables + 1088B mutable glyph cache (.Lcache) at 0x023CE100..0x023CE7F0.
        reserve_data_spans.append(SGP_MENU_READS_DATA_RANGE)
    reserve_data_spans = tuple(reserve_data_spans)

    reserve_seeds = set()
    settings_init, guide_init = _collect_descriptor_seeds(
        main_image, reserve_img, reserve_seeds, data_spans=reserve_data_spans
    )
    uim1 = _read_uim1_seed(reserve_img)

    sections = []
    seen_overlay_ids = set()
    stats = {"unchanged": 0, "patched": 0, "rewritten": 0, "added": 0}

    for entry in base_layout["sections"]:
        src = entry["source"]
        name = entry["name"]
        base = entry["base"]

        if src == "main":
            ranges, named = _merge_retail_and_cfg(
                base, main_image, entry["ranges"], entry["named"],
                arm_tbl, thumb_tbl,
                base_img=base_main,
                ext_targets=reserve_seeds,
                max_addr=static_end,
            )
            stats["patched"] += 1
            sections.append({
                "name": name,
                "base": base,
                "source": "main",
                "size": len(main_image),
                "sha1": hashlib.sha1(main_image).hexdigest(),
                "ranges": ranges,
                "named": named,
            })
        elif src == "itcm":
            itcm_img = autoload_image(main_image, base)
            itcm_sha1 = hashlib.sha1(itcm_img).hexdigest()
            stats["unchanged" if itcm_sha1 == entry["sha1"] else "patched"] += 1
            sections.append({
                "name": name,
                "base": base,
                "source": "itcm",
                "size": len(itcm_img),
                "sha1": itcm_sha1,
                "ranges": entry["ranges"],
                "named": entry["named"],
            })
        else:
            seen_overlay_ids.add(src)
            if src not in overlays:
                raise SystemExit(f"Overlay {src} ({name}) missing in ROM")
            ov_ram, ov_img = overlays[src]
            ov_sha1 = hashlib.sha1(ov_img).hexdigest()

            if ov_sha1 == entry["sha1"] and ov_ram == base:
                stats["unchanged"] += 1
                sections.append({
                    "name": name,
                    "base": ov_ram,
                    "source": src,
                    "size": len(ov_img),
                    "sha1": ov_sha1,
                    "ranges": entry["ranges"],
                    "named": entry["named"],
                })
            elif src == 54 and uim1 is not None and len(ov_img) > 8192:
                # Rewritten Sacred Gold Plus overlay 54 (Plus Options & Guide native UI).
                ov54_seeds = {
                    (uim1["init"], True),
                    (uim1["main"], True),
                    (uim1["exit"], True),
                }
                ranges, named = _build_fresh_section_ranges(
                    ov_ram, ov_img, ov54_seeds, arm_tbl, thumb_tbl,
                    ext_targets=reserve_seeds, scan_prologues=True,
                )
                stats["rewritten"] += 1
                sections.append({
                    "name": name,
                    "base": ov_ram,
                    "source": src,
                    "size": len(ov_img),
                    "sha1": ov_sha1,
                    "ranges": ranges,
                    "named": named,
                })
            else:
                data_spans = ()
                if src == 18:
                    data_spans = ((SGP_OVERLAY18_CHART_BASE, SGP_OVERLAY18_CHART_END),)
                base_ov_img = base_overlays[src][1] if src in base_overlays else None
                ranges, named = _merge_retail_and_cfg(
                    ov_ram, ov_img, entry["ranges"], entry["named"],
                    arm_tbl, thumb_tbl,
                    base_img=base_ov_img,
                    data_spans=data_spans,
                    ext_targets=reserve_seeds,
                )
                stats["patched"] += 1
                sections.append({
                    "name": name,
                    "base": ov_ram,
                    "source": src,
                    "size": len(ov_img),
                    "sha1": ov_sha1,
                    "ranges": ranges,
                    "named": named,
                })

    # Include any non-placeholder extra overlays present in SGP (e.g., overlay 126).
    for ov_id in sorted(overlays):
        if ov_id in seen_overlay_ids:
            continue
        ov_ram, ov_img = overlays[ov_id]
        if len(ov_img) < 64 or ov_ram < 0x021E0000 or ov_ram >= SGP_RESERVE_BASE:
            continue
        # Scan c8.module-stubs (0x023D59E0..0x023D5AA0) for pointers into this overlay.
        ov_seeds = set()
        stub_lo = 0x023D59E0 - SGP_RESERVE_BASE
        stub_hi = 0x023D5AA0 - SGP_RESERVE_BASE
        for off in range(max(0, stub_lo), min(len(reserve_img) - 3, stub_hi), 4):
            ptr = struct.unpack_from("<I", reserve_img, off)[0]
            _add_fn_ptr_seed(ptr, ov_ram, ov_ram + len(ov_img), ov_seeds)
        ranges, named = _build_fresh_section_ranges(
            ov_ram, ov_img, ov_seeds, arm_tbl, thumb_tbl,
            ext_targets=reserve_seeds, scan_prologues=True,
        )
        if ranges:
            stats["added"] += 1
            sections.append({
                "name": f"OVY_{ov_id}",
                "base": ov_ram,
                "source": ov_id,
                "size": len(ov_img),
                "sha1": hashlib.sha1(ov_img).hexdigest(),
                "ranges": ranges,
                "named": named,
            })

    # Add Sacred Gold Plus 3rd autoload resident section (0x023C8000..0x023E0000).
    res_ranges, res_named = _build_fresh_section_ranges(
        SGP_RESERVE_BASE, reserve_img, reserve_seeds, arm_tbl, thumb_tbl,
        data_spans=reserve_data_spans, scan_prologues=True,
    )
    stats["added"] += 1
    sections.append({
        "name": "sgp_reserve",
        "base": SGP_RESERVE_BASE,
        "source": "autoload",
        "size": len(reserve_img),
        "sha1": hashlib.sha1(reserve_img).hexdigest(),
        "ranges": res_ranges,
        "named": res_named,
    })

    # Update apps table: keep retail HG apps, retarget OptionsMenu to SGP's overlay 54 UI.
    apps = []
    for row in base_layout["apps"]:
        if row[0] == "OptionsMenu" and uim1 is not None:
            apps.append([
                "OptionsMenu",
                "options_app",
                uim1["main"],
                uim1["init"],
                "options_app",
                uim1["exit"],
                "options_app",
            ])
        else:
            apps.append(list(row))

    def _in_ranges(addr, ranges_list):
        return any(lo <= addr < hi for lo, hi, _ in ranges_list)

    focus = [list(row) for row in base_layout["focus"]]
    if settings_init is not None and _in_ranges(settings_init, res_ranges):
        focus.append(["SgpSettingsInit", "sgp_reserve", settings_init])
    if guide_init is not None and _in_ranges(guide_init, res_ranges):
        focus.append(["SgpGuideInit", "sgp_reserve", guide_init])

    version_tag = "1.3.6" if rom_sha256 == SGP_136_EN_SHA256 else "1.3.x"
    out = {
        "game": f"Pokemon Sacred Gold Plus {version_tag} (EN)",
        "rom_sha1": rom_sha1,
        "rom_sha256": rom_sha256,
        "overlay_count": ovl_count,
        "sections": sections,
        "apps": apps,
        "focus": focus,
    }
    return out, stats, len(reserve_seeds), len(res_ranges)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rom", required=True, help="Path to patched Sacred Gold Plus EN .nds ROM")
    ap.add_argument("--base-rom", default=None, help="Optional vanilla HeartGold USA (IPKE) ROM for byte-diff precision")
    ap.add_argument("--base-layout", default=os.path.join(REPO, "layouts", "heartgold-eu.json"),
                    help="Retail HeartGold layout JSON (default: layouts/heartgold-eu.json)")
    ap.add_argument("--melonds-src", default=os.path.join(REPO, "melonDS", "src"),
                    help="Path to melonDS/src for ARM_InstrTable.h")
    ap.add_argument("--out", default=os.path.join(REPO, "layouts", "sgp-en.json"),
                    help="Output layout JSON path (default: layouts/sgp-en.json)")
    args = ap.parse_args()

    out, stats, n_res_seeds, n_res_ranges = generate_sgp_layout(
        args.rom, args.base_layout, args.melonds_src, base_rom_path=args.base_rom
    )
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", newline="\n") as f:
        json.dump(out, f, separators=(",", ":"))

    match_note = " (exact 1.3.6 EN SHA-256 match!)" if out["rom_sha256"] == SGP_136_EN_SHA256 else ""
    print(
        f"[sgp-layout] Wrote {len(out['sections'])} sections "
        f"(unchanged={stats['unchanged']}, patched={stats['patched']}, "
        f"rewritten={stats['rewritten']}, added={stats['added']}), "
        f"sgp_reserve: {n_res_seeds} seeds -> {n_res_ranges} ranges, "
        f"{len(out['apps'])} apps, {len(out['focus'])} focus -> {args.out}{match_note}"
    )


if __name__ == "__main__":
    main()
