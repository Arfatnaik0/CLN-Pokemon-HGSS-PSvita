#!/usr/bin/env python3
"""Generate static-recompiler layout JSONs for Pokemon Platinum (CPUE and EU regions
CPUD/CPUF/CPUS/CPUI) from tools/platinum/CPUE.txt and the player's own ROMs.

Contains only addresses, ARM/Thumb code ranges, SHA-1 section hashes, and watched
symbol addresses (zero copyrighted game code or data).

Usage:
  # Canonical US Rev 1 (CPUE):
  python3 tools/make_platinum_layout.py \\
      --rom "Platinum/Pokemon - Platinum Version (USA) (Rev 1).nds" \\
      --funcs tools/platinum/CPUE.txt \\
      --out layouts/platinum-us.json

  # Regional EU ROM (CPUD/CPUF/CPUS/CPUI) matched from CPUE:
  python3 tools/make_platinum_layout.py \\
      --rom "Platinum/3784 - Pokemon - Version Platine (FR)(EXiMiUS).nds" \\
      --base-rom "Platinum/Pokemon - Platinum Version (USA) (Rev 1).nds" \\
      --funcs tools/platinum/CPUE.txt \\
      --out layouts/platinum-fr.json
"""
import argparse
import bisect
import collections
import hashlib
import json
import os
import re
import struct
import sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)
from ndsrom import read_rom
from recomp import autoload_image, parse_instr_tables, sext


# The 49 functions watched by frontend/platinum.h (PtFuncs) for single-screen layouts.
PT_FOCUS_SYMS = [
    "FieldMap_Main",
    "StartMenu_Main",
    "PokedexMain_Main",
    "PartyMenu_Main",
    "BagApplication_Main",
    "TrainerCaseApp_Main",
    "OptionsMenu_Main",
    "PokemonSummaryScreen_Main",
    "TownMap_Main",
    "BoxAppMan_Main",
    "NamingScreen_Main",
    "TitleScreen_Main",
    "MainMenu_Main",
    "RowanIntro_Main",
    "ChooseStarter_Main",
    "JournalController_Main",
    "MoveReminder_Main",
    "Evolution_Main",
    "EggHatch_Main",
    "HallOfFameManager_Main",
    "EndCreditsApp_Main",
    "Battle_Main",
    "BattleSystem_MenuInput",
    "BattleBagTask_Tick",
    "BattlePartyTask_Tick",
    "BattleSubscreen_DrawActionMenu",
    "BattleSubscreen_DrawFirstBattleMenu",
    "BattleSubscreen_DrawMoveSelectMenu",
    "BattleSubscreen_DrawPalParkMenu",
    "BattleSubscreen_DrawYesNoMenu",
    "BattleSubscreen_DrawForgetMoveMenu",
    "BattleSubscreen_DrawGiveUpMoveMenu",
    "BattleSubscreen_DrawStopMenu",
    "BattleSubscreen_DrawUseNextMonMenu",
    "BattleSubscreen_DrawSwitchMonMenu",
    "BattleSubscreen_DrawTargetSelectMenu",
    "SaveData_CardSave_Main",
    "ov5_021D7658",
    "ov5_021D9FF8",
    "ov5_021D9F0C",
    "ov5_021D79F0",
    "ov5_021D7E54",
    "ov5_021D8FF8",
    "ov5_021DA244",
    "ov5_021D8D08",
    "ov5_021D9464",
    "ov5_021DA8A0",
    "ov5_021D823C",
    "ov5_021D8948",
]

GAME_NAMES = {
    "CPUE": "Pokemon Platinum (USA)",
    "CPUP": "Pokemon Platinum (Europe)",
    "CPUD": "Pokemon Platinum (Germany)",
    "CPUF": "Pokemon Platinum (France)",
    "CPUS": "Pokemon Platinum (Spain)",
    "CPUI": "Pokemon Platinum (Italy)",
}


def load_funcs_txt(path):
    """Return {mod: [(addr, thumb_bool, name), ...]} sorted by addr."""
    by_mod = collections.defaultdict(list)
    with open(path) as f:
        for line in f:
            p = line.strip().split()
            if len(p) < 5 or line.lstrip().startswith("#"):
                continue
            addr = int(p[0], 16)
            thumb = (p[1] == "t")
            mod = p[2]
            name = p[4]
            by_mod[mod].append((addr, thumb, name))
    for mod in by_mod:
        by_mod[mod].sort(key=lambda x: x[0])
    return by_mod


def mask_thumb_words(buf, off, n_hw):
    """Return tuple of n_hw masked Thumb halfwords (branch/PC-rel offsets zeroed)."""
    end = min(len(buf), off + n_hw * 2)
    cnt = (end - off) // 2
    if cnt <= 0:
        return ()
    hws = struct.unpack_from(f"<{cnt}H", buf, off)
    out = []
    for h in hws:
        top5 = h >> 11
        if top5 in (0x1D, 0x1E, 0x1F):       # BL / BLX halves
            out.append(top5 << 11)
        elif top5 in (0x09, 0x14):           # LDR rD, [pc, #]; ADD rD, pc, #
            out.append(h & 0xFF00)
        elif (h >> 12) == 0xD and ((h >> 8) & 0xF) < 0xE:  # B<cond>
            out.append(h & 0xFF00)
        elif top5 == 0x1C:                   # B
            out.append(0xE000)
        else:
            out.append(h)
    return tuple(out)


def mask_arm_words(buf, off, n_w):
    """Return tuple of n_w masked ARM words (branch/PC-rel offsets zeroed)."""
    end = min(len(buf), off + n_w * 4)
    cnt = (end - off) // 4
    if cnt <= 0:
        return ()
    ws = struct.unpack_from(f"<{cnt}I", buf, off)
    out = []
    for w in ws:
        if (w & 0xFE000000) == 0xFA000000:   # BLX imm
            out.append(0xFA000000)
        elif (w & 0x0E000000) == 0x0A000000: # B / BL
            out.append(w & 0xFF000000)
        elif (w & 0x0D7F0000) == 0x051F0000: # LDR/STR [pc, #imm]
            out.append(w & 0xFFFFF000)
        elif (w & 0x0F5F0000) == 0x011F0000: # LDRH/LDRSB/etc [pc, #imm]
            out.append(w & 0xFFFFF0F0)
        elif (w & 0x0E0F0000) == 0x020F0000: # ADD/SUB rD, pc, #imm
            out.append(w & 0xFFFFF000)
        else:
            out.append(w)
    return tuple(out)


def match_section_funcs(ref_base, ref_img, tgt_base, tgt_img, ref_funcs):
    """Port a sorted list of (addr, thumb, name) from ref_img onto tgt_img using
    masked instruction keys and a running shift (like tools/port_version.py)."""
    if ref_img == tgt_img and ref_base == tgt_base:
        return list(ref_funcs), len(ref_funcs), 0

    # Precompute masked arrays for fast slicing
    ref_t = mask_thumb_words(ref_img, 0, len(ref_img) // 2)
    tgt_t = mask_thumb_words(tgt_img, 0, len(tgt_img) // 2)
    ref_a = mask_arm_words(ref_img, 0, len(ref_img) // 4)
    tgt_a = mask_arm_words(tgt_img, 0, len(tgt_img) // 4)

    # Index target by 6-unit keys for wide fallback
    t_idx = collections.defaultdict(list)
    for i in range(0, len(tgt_t) - 6):
        t_idx[tgt_t[i:i + 6]].append(i * 2)
    a_idx = collections.defaultdict(list)
    for i in range(0, len(tgt_a) - 4):
        a_idx[tgt_a[i:i + 4]].append(i * 4)

    shift = 0
    matched = []
    n_exact = 0
    n_fallback = 0
    tgt_len = len(tgt_img)

    for idx_f, (addr, thumb, name) in enumerate(ref_funcs):
        roff = addr - ref_base
        if roff < 0 or roff >= len(ref_img):
            continue
        next_addr = ref_funcs[idx_f + 1][0] if idx_f + 1 < len(ref_funcs) else ref_base + len(ref_img)
        span = max(2 if thumb else 4, min(0x60, next_addr - addr))

        step = 2 if thumb else 4
        ref_arr = ref_t if thumb else ref_a
        tgt_arr = tgt_t if thumb else tgt_a
        r_i = roff // step
        u_len = max(1, min(span // step, len(ref_arr) - r_i))
        key_len = min(u_len, 16 if thumb else 10)
        key = ref_arr[r_i:r_i + key_len]

        exp_off = roff + shift
        found_off = None

        # 1. Exact check at running shift first
        if 0 <= exp_off and (exp_off // step) + key_len <= len(tgt_arr):
            ei = exp_off // step
            if tgt_arr[ei:ei + key_len] == key:
                found_off = exp_off

        # 2. Local window search around exp_off (prefer nearest delta)
        if found_off is None:
            for klen in (key_len, min(key_len, 8 if thumb else 5), min(key_len, 4 if thumb else 3)):
                if klen < 2:
                    continue
                k = ref_arr[r_i:r_i + klen]
                best = None
                best_d = 1 << 30
                lo = max(0, (exp_off - 0x800) // step)
                hi = min(len(tgt_arr) - klen, (exp_off + 0x800) // step)
                for ti in range(lo, hi + 1):
                    if tgt_arr[ti:ti + klen] == k:
                        d = abs(ti * step - exp_off)
                        if d < best_d:
                            best_d = d
                            best = ti * step
                if best is not None:
                    found_off = best
                    break

        # 3. Global hash index search (closest to exp_off within 0x6000)
        if found_off is None:
            idx_map = t_idx if thumb else a_idx
            min_k = 6 if thumb else 4
            if u_len >= min_k:
                cands = idx_map.get(ref_arr[r_i:r_i + min_k], ())
                best = None
                best_d = 0x6000
                for c in cands:
                    d = abs(c - exp_off)
                    if d < best_d:
                        best_d = d
                        best = c
                if best is not None:
                    found_off = best

        # 4. Similarity fallback near exp_off for slightly modified functions
        if found_off is None and u_len >= 4:
            lo = max(0, (exp_off - 0x400) // step)
            hi = min(len(tgt_arr) - min(u_len, 8), (exp_off + 0x400) // step)
            cmp_len = min(u_len, 24 if thumb else 14)
            best = None
            best_score = 0.65
            for ti in range(lo, hi + 1):
                if ti + cmp_len > len(tgt_arr):
                    break
                eq = sum(1 for j in range(cmp_len) if tgt_arr[ti + j] == ref_arr[r_i + j])
                sc = eq / cmp_len
                if sc > best_score:
                    best_score = sc
                    best = ti * step
            if best is not None:
                found_off = best

        if found_off is not None and 0 <= found_off < tgt_len:
            shift = found_off - roff
            matched.append((tgt_base + found_off, thumb, name))
            n_exact += 1
        else:
            # Keep running shift if inside section bounds
            est = roff + shift
            if 0 <= est < tgt_len and (est % step) == 0:
                matched.append((tgt_base + est, thumb, name))
            n_fallback += 1

    # Deduplicate by address while keeping first name
    seen = {}
    out = []
    for a, t, nm in sorted(matched, key=lambda x: x[0]):
        if a not in seen:
            seen[a] = True
            out.append((a, t, nm))
    return out, n_exact, n_fallback


def extract_code_ranges(base, img, funcs, arm_tbl, thumb_tbl, extra_seeds=()):
    """Walk ARMv5 / Thumb control flow from all known function entry points and
    extra seeds, separating executable instructions from PC-relative literal pools
    and trailing .rodata/.data.

    Returns (ranges, named_addrs) where ranges = [[start, end, thumb_int], ...].
    """
    end_addr = base + len(img)
    n_bytes = len(img)
    # 0 = unknown, 1 = ARM code, 2 = Thumb code, 3 = DATA (literal pool / jump table)
    state = bytearray(n_bytes)
    named = set()
    queue = collections.deque()

    def enqueue(addr, thumb, is_named=False):
        if addr < base or addr >= end_addr:
            return
        step = 2 if thumb else 4
        if addr & (step - 1):
            return
        if is_named:
            named.add(addr)
        off = addr - base
        if state[off] != 0:
            return
        queue.append((addr, thumb))

    for addr, thumb, _ in funcs:
        enqueue(addr, thumb, is_named=True)
    for addr, thumb in extra_seeds:
        enqueue(addr, thumb, is_named=True)

    def mark_data(addr, size):
        if addr < base or addr + size > end_addr:
            return
        off = addr - base
        for k in range(size):
            if state[off + k] == 0:
                state[off + k] = 3

    def is_valid_thumb_jump_table(tbl_addr, max_entries=64):
        """Detect MWCCARM Thumb `add pc, rX` followed by consecutive `B target` (or jump table)."""
        targets = []
        a = tbl_addr
        for _ in range(max_entries):
            if a + 2 > end_addr:
                break
            opc = struct.unpack_from("<H", img, a - base)[0]
            h = thumb_tbl[(opc >> 6) & 0x3FF]
            if h == "T_B":
                tgt = (a + 4 + (sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
                if base <= tgt < end_addr:
                    targets.append((a, tgt))
                    a += 2
                    continue
            break
        return targets

    def decode_thumb_switch_table(a, opc):
        """Check common MWCCARM Thumb switch idioms right before `add pc, rX`:
        1) `add pc, rX` followed directly by `B case0; B case1; ...`
        2) `lsl rX, #1; ldrh/ldr rX, [pc/rY, rX]; add pc, rX`
        3) `cmp rY, #N; bhi default; ...` (scans back up to 12 halfwords for upper bound N).
        """
        # First check direct B-table immediately after `add pc, rX`
        direct_bs = is_valid_thumb_jump_table(a + 2)
        if len(direct_bs) >= 2:
            for ba, tgt in direct_bs:
                enqueue(ba, True, False)
                enqueue(tgt, True, False)
            return

        # Look back up to 16 halfwords for `cmp r, #N` and `ldr r, [pc, #imm]` or `add r, pc, #imm`
        off = a - base
        n_cases = None
        tbl_addr = None
        tbl_elem = 0  # 1=byte, 2=halfword(signed/unsigned), 4=word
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
                elif ph == "T_ADD_REG_PCREL":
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

        # Also check MWCCARM pattern: `mov rX, pc; ...; add rX, #imm` or inline halfword table right after `add pc, rX`
        if tbl_addr is None and n_cases is not None and 2 <= n_cases <= 128:
            # Check if immediately following `a + 2` (aligned to 2 or 4) holds signed halfword/word offsets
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
                    # Could be absolute address or relative offset from a+4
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

    def decode_arm_switch_table(a, opc):
        """Handle ARM `ldr[ls] pc, [pc, rX, lsl #2]` or `add[ls] pc, pc, rX, lsl #2`."""
        off = a - base
        n_cases = None
        for back in range(4, min(28, off + 1), 4):
            p = struct.unpack_from("<I", img, off - back)[0]
            # CMP rX, #imm
            if (p & 0x0FE0F000) == 0x03500000:
                rot = ((p >> 8) & 0xF) * 2
                imm8 = p & 0xFF
                imm = ((imm8 >> rot) | (imm8 << (32 - rot))) & 0xFFFFFFFF if rot else imm8
                if 1 <= imm <= 255:
                    n_cases = imm + 1
                    break
        if n_cases is None:
            return
        # ldr pc, [pc, rX, lsl #2] -> pointer table at a + 8
        if (opc & 0x0FFF0FF0) == 0x079FF100:
            tbl = a + 8
            if tbl + n_cases * 4 <= end_addr:
                mark_data(tbl, n_cases * 4)
                for i in range(n_cases):
                    w = struct.unpack_from("<I", img, tbl - base + i * 4)[0]
                    if base <= (w & ~1) < end_addr:
                        enqueue(w & ~1, bool(w & 1), False)
        # add pc, pc, rX, lsl #2 -> branch table at a + 8
        elif (opc & 0x0FFF0FF0) == 0x008FF100:
            tbl = a + 8
            if tbl + n_cases * 4 <= end_addr:
                for i in range(n_cases):
                    enqueue(tbl + i * 4, False, False)

    # Also detect function-pointer / switch targets referenced from PC-relative pools
    # inside the same function (conservative: only when aligned and strictly inside
    # the gap between consecutive functions).
    func_starts = sorted({a for a, _, _ in funcs})

    def next_func_after(addr):
        pos = bisect.bisect_right(func_starts, addr)
        return func_starts[pos] if pos < len(func_starts) else end_addr

    def prev_func_le(addr):
        pos = bisect.bisect_right(func_starts, addr) - 1
        return func_starts[pos] if pos >= 0 else base

    while queue:
        a, thumb = queue.popleft()
        step = 2 if thumb else 4
        code_tag = 2 if thumb else 1

        while base <= a <= end_addr - step:
            off = a - base
            if state[off] != 0:
                break
            # Check remaining bytes of this instruction aren't marked data
            if any(state[off + k] != 0 for k in range(step)):
                break
            for k in range(step):
                state[off + k] = code_tag

            if thumb:
                opc = struct.unpack_from("<H", img, off)[0]
                h = thumb_tbl[(opc >> 6) & 0x3FF]

                if h == "T_LDR_PCREL":
                    pool = ((a + 4) & ~3) + ((opc & 0xFF) << 2)
                    mark_data(pool, 4)
                elif h == "T_B":
                    tgt = (a + 4 + (sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF
                    enqueue(tgt, True, False)
                    break
                elif h == "T_BCOND":
                    cond = (opc >> 8) & 0xF
                    if cond < 14:
                        tgt = (a + 4 + (sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF
                        enqueue(tgt, True, False)
                    # fall through
                elif h == "T_BL_LONG_1" and a + 2 <= end_addr - 2:
                    opc2 = struct.unpack_from("<H", img, off + 2)[0]
                    h2 = thumb_tbl[(opc2 >> 6) & 0x3FF]
                    if h2 in ("T_BL_LONG_2", "T_BLX_LONG_2"):
                        # Mark second halfword as part of this Thumb instruction
                        state[off + 2] = code_tag
                        state[off + 3] = code_tag
                        lr = (a + 4 + (sext(opc & 0x7FF, 11) << 12)) & 0xFFFFFFFF
                        raw_t = (lr + ((opc2 & 0x7FF) << 1)) & 0xFFFFFFFF
                        if h2 == "T_BLX_LONG_2":
                            enqueue(raw_t & ~3, False, is_named=True)
                        else:
                            enqueue(raw_t, True, is_named=True)
                        a += 4
                        continue
                elif h == "T_POP" and (opc & 0x0100):  # POP {..., PC}
                    break
                elif h == "T_BX":
                    break
                elif h == "T_BLX_REG":
                    pass  # call, falls through
                elif h in ("T_MOV_HI", "T_ADD_HI") and (opc & 0x0087) == 0x0087:
                    # MOV PC, rX or ADD PC, rX
                    if h == "T_ADD_HI":
                        decode_thumb_switch_table(a, opc)
                    break
                a += 2
            else:
                opc = struct.unpack_from("<I", img, off)[0]
                cond = (opc >> 28) & 0xF
                if cond == 0xF:
                    if (opc & 0xFE000000) == 0xFA000000:  # BLX imm -> Thumb
                        tgt = (a + 8 + (sext(opc & 0xFFFFFF, 24) << 2) + ((opc >> 23) & 2)) & 0xFFFFFFFF
                        enqueue(tgt, True, is_named=True)
                    a += 4
                    continue

                # Literal pool load: LDR/LDRB [pc, #±imm]
                if (opc & 0x0D3F0000) == 0x051F0000:  # P=1, W=0, L=1, Rn=15
                    imm = opc & 0xFFF
                    u = (opc >> 23) & 1
                    pool = (a + 8 + imm) if u else (a + 8 - imm)
                    mark_data(pool, 4)
                elif (opc & 0x0F5F0090) == 0x011F0090 and (opc & 0x00400000):  # LDRH/LDRSH/LDRSB [pc, #±imm]
                    imm = ((opc >> 4) & 0xF0) | (opc & 0xF)
                    u = (opc >> 23) & 1
                    pool = (a + 8 + imm) if u else (a + 8 - imm)
                    mark_data(pool, 4)

                # Branch / BL
                if (opc & 0x0E000000) == 0x0A000000:
                    tgt = (a + 8 + (sext(opc & 0xFFFFFF, 24) << 2)) & 0xFFFFFFFF
                    is_bl = bool(opc & 0x01000000)
                    enqueue(tgt, False, is_named=is_bl)
                    if not is_bl and cond == 0xE:
                        break
                # BX Rm
                elif (opc & 0x0FFFFFF0) == 0x012FFF10:
                    if cond == 0xE:
                        break
                # Switch table idiom: LDR[cond] PC, [PC, rX, lsl #2] or ADD[cond] PC, PC, rX, lsl #2
                elif (opc & 0x0FFF0FF0) in (0x079FF100, 0x008FF100):
                    decode_arm_switch_table(a, opc)
                    if cond == 0xE:
                        break
                # LDM ..., {..., PC}
                elif (opc & 0x0E108000) == 0x08108000:
                    if cond == 0xE:
                        break
                # LDR PC, ...
                elif (opc & 0x0C50F000) == 0x0410F000:
                    if cond == 0xE:
                        break
                # Data processing with Rd == PC (not TST/TEQ/CMP/CMN)
                elif (opc & 0x0C000000) == 0x00000000 and ((opc >> 12) & 0xF) == 15:
                    op = (opc >> 21) & 0xF
                    if op not in (8, 9, 10, 11) and not ((opc & 0x00000090) == 0x00000090):
                        if cond == 0xE:
                            break
                a += 4

    # Pass 2: Catch MWCCARM switch tables whose case handlers live inside a known function
    # [f_i, f_{i+1}) and weren't directly decoded by pattern heuristics (e.g. jump table in .rodata).
    # For any function where we saw `add pc, rX` or `mov pc, rX`, scan remaining non-data,
    # non-zero gaps inside [f_i, f_{i+1})? No — better: check if any Thumb `ldr pc` / `add pc`
    # left unmarked code inside the same function by scanning any unmarked stretch between the
    # first and last reached instruction of the SAME function!
    for idx_f, (fa, ft, _nm) in enumerate(funcs):
        if fa < base or fa >= end_addr:
            continue
        flim = funcs[idx_f + 1][0] if idx_f + 1 < len(funcs) else end_addr
        flim = min(flim, end_addr)
        fo = fa - base
        lo = flim - base
        tag = 2 if ft else 1
        step = 2 if ft else 4
        # Find last reached instruction of this function
        last_code = -1
        for o in range(lo - step, fo - 1, -step):
            if state[o] == tag:
                last_code = o
                break
        if last_code < fo:
            continue
        # Only inspect gaps strictly BETWEEN reached instructions of this function if the
        # function contained an indirect PC jump (switch table).
        has_indirect = False
        for o in range(fo, last_code + 1, step):
            if state[o] != tag:
                continue
            if ft:
                opc = struct.unpack_from("<H", img, o)[0]
                if (opc & 0xFF87) == 0x4487 or (opc & 0xFF87) == 0x4687:
                    has_indirect = True
                    break
            else:
                opc = struct.unpack_from("<I", img, o)[0]
                if (opc & 0x0FFF0FF0) in (0x079FF100, 0x008FF100) or ((opc & 0x0E10F000) == 0x0000F000):
                    has_indirect = True
                    break
        if has_indirect:
            # Re-seed any unmarked gap that starts with valid instructions and isn't a literal pool
            o = fo
            while o < last_code:
                if state[o] == 0:
                    # Check if this looks like a switch target (not 0x0000/0x46C0 padding)
                    if ft:
                        w = struct.unpack_from("<H", img, o)[0]
                        if w not in (0x0000, 0x46C0, 0xFFFF):
                            enqueue(base + o, True, False)
                    else:
                        w = struct.unpack_from("<I", img, o)[0]
                        if (w >> 28) <= 0xE and w != 0:
                            enqueue(base + o, False, False)
                    while o < last_code and state[o] == 0:
                        o += step
                else:
                    o += step

    # Drain any newly enqueued switch cases
    while queue:
        a, thumb = queue.popleft()
        step = 2 if thumb else 4
        code_tag = 2 if thumb else 1
        while base <= a <= end_addr - step:
            off = a - base
            if any(state[off + k] != 0 for k in range(step)):
                break
            for k in range(step):
                state[off + k] = code_tag
            if thumb:
                opc = struct.unpack_from("<H", img, off)[0]
                h = thumb_tbl[(opc >> 6) & 0x3FF]
                if h == "T_LDR_PCREL":
                    mark_data(((a + 4) & ~3) + ((opc & 0xFF) << 2), 4)
                elif h == "T_B":
                    enqueue((a + 4 + (sext(opc & 0x7FF, 11) << 1)) & 0xFFFFFFFF, True, False)
                    break
                elif h == "T_BCOND" and ((opc >> 8) & 0xF) < 14:
                    enqueue((a + 4 + (sext(opc & 0xFF, 8) << 1)) & 0xFFFFFFFF, True, False)
                elif h == "T_BL_LONG_1" and a + 2 <= end_addr - 2:
                    opc2 = struct.unpack_from("<H", img, off + 2)[0]
                    h2 = thumb_tbl[(opc2 >> 6) & 0x3FF]
                    if h2 in ("T_BL_LONG_2", "T_BLX_LONG_2"):
                        state[off + 2] = code_tag
                        state[off + 3] = code_tag
                        a += 4
                        continue
                elif (h == "T_POP" and (opc & 0x0100)) or h == "T_BX" or (h in ("T_MOV_HI", "T_ADD_HI") and (opc & 0x0087) == 0x0087):
                    break
                a += 2
            else:
                opc = struct.unpack_from("<I", img, off)[0]
                cond = (opc >> 28) & 0xF
                if cond == 0xE:
                    if (opc & 0x0E000000) == 0x0A000000 and not (opc & 0x01000000):
                        break
                    if (opc & 0x0FFFFFF0) == 0x012FFF10 or (opc & 0x0E108000) == 0x08108000:
                        break
                a += 4

    # Convert state byte array into contiguous [start, end, thumb] ranges
    ranges = []
    i = 0
    while i < n_bytes:
        s = state[i]
        if s in (1, 2):
            j = i + 1
            while j < n_bytes and state[j] == s:
                j += 1
            thumb = 1 if s == 2 else 0
            step = 2 if thumb else 4
            # Trim to alignment just in case
            end_j = i + ((j - i) // step) * step
            if end_j > i:
                ranges.append([base + i, base + end_j, thumb])
            i = j
        else:
            i += 1

    # Filter named to addresses actually inside ranges
    valid_named = []
    for a in sorted(named):
        off = a - base
        if 0 <= off < n_bytes and state[off] in (1, 2):
            valid_named.append(a)
    return ranges, valid_named


def extract_sinit_seeds(rom_bytes, ov_id, base, img):
    """Extract overlay static constructor (sinit) function pointers from NDS overlay table."""
    ovt, ovs_sz = struct.unpack_from("<II", rom_bytes, 0x50)
    if ov_id * 32 >= ovs_sz:
        return []
    oid, ram, sz, bss, s0, s1, fid, flag = struct.unpack_from("<8I", rom_bytes, ovt + ov_id * 32)
    seeds = []
    if ram <= s0 < s1 <= ram + len(img):
        for a in range(s0, s1, 4):
            ptr = struct.unpack_from("<I", img, a - ram)[0]
            if ptr and base <= (ptr & ~1) < base + len(img):
                seeds.append((ptr & ~1, bool(ptr & 1)))
    return seeds


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rom", required=True, help="Target Platinum .nds ROM")
    ap.add_argument("--funcs", default="tools/platinum/CPUE.txt", help="Canonical CPUE.txt function table")
    ap.add_argument("--base-rom", default=None, help="Canonical CPUE ROM (required when target is non-CPUE)")
    ap.add_argument("--melonds", default="melonDS/src", help="Path to melonDS/src for instruction tables")
    ap.add_argument("--out", required=True, help="Output layout JSON path")
    args = ap.parse_args()

    rom_bytes = open(args.rom, "rb").read()
    code = rom_bytes[0x0C:0x10].decode("ascii", "replace")
    rom_sha1 = hashlib.sha1(rom_bytes).hexdigest()
    print(f"[platinum-layout] Target ROM: {args.rom} (code={code}, rev={rom_bytes[0x1E]}, sha1={rom_sha1[:12]})")

    arm_tbl, thumb_tbl = parse_instr_tables(os.path.join(args.melonds, "ARM_InstrTable.h"))
    ref_funcs_by_mod = load_funcs_txt(args.funcs)

    tgt_main, tgt_ovs = read_rom(args.rom)
    tgt_itcm = autoload_image(tgt_main, 0x01FF8000)
    assert tgt_itcm is not None, "Failed to extract ITCM autoload image from Platinum main binary"

    is_base = (args.base_rom is None) or (os.path.abspath(args.base_rom) == os.path.abspath(args.rom))
    if not is_base:
        ref_main, ref_ovs = read_rom(args.base_rom)
        ref_itcm = autoload_image(ref_main, 0x01FF8000)
    else:
        ref_main, ref_ovs, ref_itcm = tgt_main, tgt_ovs, tgt_itcm

    sections = []
    sym_lookup = {}  # name -> (sec_name, addr)
    total_ranges = 0
    total_code_bytes = 0
    total_named = 0
    total_matched = 0
    total_fallback = 0

    # Build ordered section list: main, ITCM, ov0..ovN
    sec_specs = [
        ("main", 0x02000000, "main", ref_main, tgt_main, "main"),
        ("ITCM", 0x01FF8000, "itcm", ref_itcm, tgt_itcm, "itcm"),
    ]
    for ov_id in sorted(tgt_ovs.keys()):
        ref_base, ref_img = ref_ovs[ov_id]
        tgt_base, tgt_img = tgt_ovs[ov_id]
        sec_specs.append((f"OVY_{ov_id}", tgt_base, ov_id, ref_img, tgt_img, f"ov{ov_id}"))

    for sec_name, tgt_base, source, ref_img, tgt_img, mod_key in sec_specs:
        ref_base = 0x02000000 if source == "main" else (0x01FF8000 if source == "itcm" else ref_ovs[source][0])
        rfuncs = ref_funcs_by_mod.get(mod_key, [])

        if is_base:
            tfuncs = rfuncs
            n_ex, n_fb = len(rfuncs), 0
        else:
            tfuncs, n_ex, n_fb = match_section_funcs(ref_base, ref_img, tgt_base, tgt_img, rfuncs)
        total_matched += n_ex
        total_fallback += n_fb

        for a, _t, nm in tfuncs:
            sym_lookup[nm] = (sec_name, a)

        extra_seeds = []
        if source == "main":
            # Entry point _start is at 0x02000800 (ARM)
            extra_seeds.append((0x02000800, False))
        elif source == "itcm":
            extra_seeds.append((0x01FF8000, False))
        elif isinstance(source, int):
            extra_seeds.extend(extract_sinit_seeds(rom_bytes, source, tgt_base, tgt_img))

        ranges, named = extract_code_ranges(tgt_base, tgt_img, tfuncs, arm_tbl, thumb_tbl, extra_seeds)
        # Skip empty 32-byte stub overlays only if they have 0 code ranges
        if isinstance(source, int) and not ranges:
            continue

        code_bytes = sum(e - s for s, e, _ in ranges)
        total_ranges += len(ranges)
        total_code_bytes += code_bytes
        total_named += len(named)

        sections.append({
            "name": sec_name,
            "base": tgt_base,
            "source": source,
            "size": len(tgt_img),
            "sha1": hashlib.sha1(tgt_img).hexdigest(),
            "ranges": ranges,
            "named": named,
        })

    # Resolve all 49 PtFuncs watched focus symbols
    focus = []
    missing_focus = []
    for sym in PT_FOCUS_SYMS:
        if sym in sym_lookup:
            sec_name, addr = sym_lookup[sym]
            focus.append([sym, sec_name, addr])
        else:
            missing_focus.append(sym)

    if missing_focus:
        raise SystemExit(f"ERROR: Missing PtFuncs focus symbols in {code}: {missing_focus}")

    layout = {
        "game": GAME_NAMES.get(code, f"Pokemon Platinum ({code})"),
        "rom_sha1": rom_sha1,
        "sections": sections,
        "apps": [],
        "focus": focus,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as f:
        json.dump(layout, f, separators=(",", ":"))

    print(
        f"[platinum-layout] Wrote {args.out}: {len(sections)} sections, "
        f"{total_ranges} ranges, {total_code_bytes/1024:.1f} KB code, "
        f"{total_named} named, {len(focus)} focus syms "
        f"(matched={total_matched}, fallback={total_fallback})"
    )


if __name__ == "__main__":
    main()
