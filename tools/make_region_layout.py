#!/usr/bin/env python3
"""Generate a full layout JSON for a regional HG/SS ROM from layouts/soulsilver-us.json
and a shift profile in tools/soulsilver/<game>-<lang>.json.

Usage:
    python3 tools/make_region_layout.py \
        --base layouts/soulsilver-us.json \
        --profile tools/soulsilver/heartgold-es.json \
        --rom "ROM/4832 - Pokemon - Edicion Oro HeartGold (Spain) [b].nds" \
        --out layouts/heartgold-es.json
"""
import argparse
import hashlib
import json
import os
import struct
import sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)
import recomp
from ndsrom import read_rom


def shifted(profile, section, addr):
    if not addr:
        return addr
    for start, end, delta in profile.get("shifts", {}).get(section, []):
        if start <= addr < end:
            return addr + delta
    return addr


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", required=True, help="Canonical layout JSON (e.g. layouts/soulsilver-us.json)")
    ap.add_argument("--profile", required=True, help="Regional shift profile JSON (tools/soulsilver/*.json)")
    ap.add_argument("--rom", required=True, help="Target regional .nds ROM")
    ap.add_argument("--base-rom", default=None, help="Optional base .nds ROM to verify/snap app & focus opcodes")
    ap.add_argument("--out", required=True, help="Output layout JSON path")
    args = ap.parse_args()

    base_layout = json.load(open(args.base))
    profile = json.load(open(args.profile))

    with open(args.rom, "rb") as f:
        rom_bytes = f.read()
    rom_sha1 = hashlib.sha1(rom_bytes).hexdigest()

    main_info, overlays = read_rom(args.rom)
    base_sec_map = None
    if args.base_rom:
        b_main, b_ovs = read_rom(args.base_rom)
        base_sec_map = {}
        for bsec in base_layout["sections"]:
            bsrc = bsec["source"]
            if bsrc == "main":
                base_sec_map[bsec["name"]] = (bsec["base"], b_main)
            elif bsrc == "itcm":
                base_sec_map[bsec["name"]] = (bsec["base"], recomp.autoload_image(b_main, bsec["base"]))
            else:
                base_sec_map[bsec["name"]] = b_ovs[int(bsrc)]
    target_sec_map = {}

    out_sections = []
    for sec in base_layout["sections"]:
        name = sec["name"]
        src = sec["source"]
        if src == "main":
            sec_base = sec["base"]
            sec_bytes = main_info
        elif src == "itcm":
            sec_base = sec["base"]
            sec_bytes = recomp.autoload_image(main_info, sec_base)
        else:
            ov_id = int(src)
            sec_base, sec_bytes = overlays[ov_id]

        sec_size = len(sec_bytes) if sec_bytes is not None else sec["size"]
        sec_sha1 = hashlib.sha1(sec_bytes).hexdigest() if sec_bytes is not None else sec["sha1"]
        sec_end = sec_base + sec_size

        new_ranges = []
        for r0, r1, thumb in sec["ranges"]:
            s0 = shifted(profile, name, r0)
            s1 = shifted(profile, name, r1 - (2 if thumb else 4)) + (2 if thumb else 4)
            # Clamp to section bounds
            if s0 < sec_base:
                s0 = sec_base
            if s1 > sec_end:
                s1 = sec_end
            if s1 > s0:
                new_ranges.append([s0, s1, thumb])

        # Sort and merge/trim any overlaps caused by piecewise regional shift boundaries
        new_ranges.sort(key=lambda r: (r[0], r[1]))
        merged_ranges = []
        for s0, s1, thumb in new_ranges:
            if merged_ranges and s0 < merged_ranges[-1][1]:
                if merged_ranges[-1][2] == thumb:
                    if s1 > merged_ranges[-1][1]:
                        merged_ranges[-1][1] = s1
                    continue
                else:
                    s0 = merged_ranges[-1][1]
                    if s0 >= s1:
                        continue
            merged_ranges.append([s0, s1, thumb])
        new_ranges = merged_ranges

        new_named = sorted(set(
            sa for a in sec.get("named", [])
            for sa in (shifted(profile, name, a),)
            if sec_base <= sa < sec_end
        ))

        out_sections.append({
            "name": name,
            "base": sec_base,
            "source": src,
            "size": sec_size,
            "sha1": sec_sha1,
            "ranges": new_ranges,
            "named": new_named,
        })
        if sec_bytes is not None:
            target_sec_map[name] = (sec_base, sec_bytes)

    def verify_or_snap(label, sec_name, base_addr, cand_addr):
        if not cand_addr or not base_addr or not base_sec_map or sec_name not in base_sec_map or sec_name not in target_sec_map:
            return cand_addr
        b_base, b_img = base_sec_map[sec_name]
        t_base, t_img = target_sec_map[sec_name]
        b_off = (base_addr & ~1) - b_base
        t_off = (cand_addr & ~1) - t_base
        if b_off < 0 or b_off + 4 > len(b_img) or t_off < 0 or t_off + 4 > len(t_img):
            return cand_addr
        bw = struct.unpack_from("<I", b_img, b_off)[0]
        tw = struct.unpack_from("<I", t_img, t_off)[0]
        if bw == tw:
            return cand_addr
        thumb_bit = cand_addr & 1
        for delta in (4, -4, 2, -2, 8, -8, 12, -12, 16, -16):
            no = t_off + delta
            if 0 <= no and no + 4 <= len(t_img) and struct.unpack_from("<I", t_img, no)[0] == bw:
                snapped = (t_base + no) | thumb_bit
                print(f"[make_region_layout] snapped {label} ({sec_name}): {cand_addr:#x} -> {snapped:#x} (delta={delta:+d})")
                return snapped
        raise SystemExit(f"Opcode mismatch for {label} ({sec_name}) at {cand_addr:#x}: expected {bw:#010x}, got {tw:#010x}")

    out_apps = []
    for app in base_layout.get("apps", []):
        # [name, execSec, execAddr, initAddr, initSec, exitAddr, exitSec]
        aname, s_exec, a_exec, a_init, s_init, a_exit, s_exit = app
        out_apps.append([
            aname,
            s_exec,
            verify_or_snap(f"{aname}.exec", s_exec, a_exec, shifted(profile, s_exec, a_exec)),
            verify_or_snap(f"{aname}.init", s_init, a_init, shifted(profile, s_init, a_init)),
            s_init,
            verify_or_snap(f"{aname}.exit", s_exit, a_exit, shifted(profile, s_exit, a_exit)),
            s_exit,
        ])

    out_focus = []
    for fname, fsec, faddr in base_layout.get("focus", []):
        out_focus.append([fname, fsec, verify_or_snap(f"focus.{fname}", fsec, faddr, shifted(profile, fsec, faddr))])

    out = {
        "game": profile.get("game", base_layout["game"]),
        "rom_sha1": rom_sha1,
        "sections": out_sections,
        "apps": out_apps,
        "focus": out_focus,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as f:
        json.dump(out, f, separators=(",", ":"))
    print(f"Wrote {args.out} ({len(out_sections)} sections, {len(out_apps)} apps, {len(out_focus)} focus, rom_sha1={rom_sha1})")


if __name__ == "__main__":
    main()
