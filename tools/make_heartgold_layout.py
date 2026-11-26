#!/usr/bin/env python3
"""Generate a HeartGold layout JSON from layouts/soulsilver-us.json,
tools/soulsilver/heartgold-us.json, and a verified HeartGold (IPKE) ROM.

Contains addresses, code/thumb ranges, and SHA-1 section hashes only
(no game code or copyrighted assets).
"""
import argparse
import hashlib
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ndsrom import read_rom
from recomp import autoload_image


def shift_addr(shifts_for_sec, addr):
    """Apply HeartGold-from-SoulSilver shift rules for one address."""
    for a, b, delta in shifts_for_sec:
        if a <= addr < b:
            return addr + delta
    if shifts_for_sec and addr >= shifts_for_sec[-1][1]:
        return addr + shifts_for_sec[-1][2]
    return addr


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("rom", help="Path to HeartGold (IPKE) .nds ROM")
    ap.add_argument("out_layout", help="Output layout JSON path (e.g. layouts/heartgold-eu.json)")
    ap.add_argument("--base-layout", default="layouts/soulsilver-us.json")
    ap.add_argument("--shifts", default="tools/soulsilver/heartgold-us.json")
    args = ap.parse_args()

    with open(args.rom, "rb") as f:
        header = f.read(0x20)
    code = header[0x0C:0x10].decode("ascii", "replace")
    if code != "IPKE":
        raise SystemExit(f"Expected gamecode IPKE, got {code!r}")

    with open(args.rom, "rb") as f:
        rom_sha1 = hashlib.sha1(f.read()).hexdigest()

    base_layout = json.load(open(args.base_layout))
    hg_shifts = json.load(open(args.shifts))["shifts"]
    main_image, overlays = read_rom(args.rom)

    sections = []
    sec_by_name = {}
    for entry in base_layout["sections"]:
        src = entry["source"]
        if src == "main":
            image = main_image
        elif src == "itcm":
            image = autoload_image(main_image, entry["base"])
        else:
            if src not in overlays:
                raise SystemExit(f"Overlay {src} missing in ROM")
            image = overlays[src][1]

        sec_shifts = hg_shifts.get(entry["name"], [])
        base = entry["base"]
        end_limit = base + len(image)

        new_ranges = []
        for s, e, thumb in entry["ranges"]:
            ns = shift_addr(sec_shifts, s)
            ne = s + (e - s) + (ns - s) if not sec_shifts else shift_addr(sec_shifts, e - 1) + 1
            step = 2 if thumb else 4
            if ns < base or ne > end_limit or ns >= ne or (ns & (step - 1)) or (ne & (step - 1)):
                raise SystemExit(
                    f"Invalid shifted range in {entry['name']}: "
                    f"[{s:#x},{e:#x}) -> [{ns:#x},{ne:#x}) vs limit {end_limit:#x}"
                )
            new_ranges.append([ns, ne, thumb])

        new_named = sorted({shift_addr(sec_shifts, a) for a in entry["named"]})
        new_entry = {
            "name": entry["name"],
            "base": base,
            "source": src,
            "size": len(image),
            "sha1": hashlib.sha1(image).hexdigest(),
            "ranges": new_ranges,
            "named": new_named,
        }
        sections.append(new_entry)
        sec_by_name[new_entry["name"]] = new_entry

    def shift_in(sec_name, addr):
        if not addr or not sec_name:
            return addr
        return shift_addr(hg_shifts.get(sec_name, []), addr)

    new_apps = []
    for name, sec, exec_addr, init_addr, init_sec, exit_addr, exit_sec in base_layout["apps"]:
        new_apps.append([
            name,
            sec,
            shift_in(sec, exec_addr),
            shift_in(init_sec, init_addr),
            init_sec,
            shift_in(exit_sec, exit_addr),
            exit_sec,
        ])

    new_focus = []
    for name, sec, addr in base_layout["focus"]:
        new_focus.append([name, sec, shift_in(sec, addr)])

    out = {
        "game": "Pokemon HeartGold (Europe)" if header[0x1E] == 10 else "Pokemon HeartGold (USA)",
        "rom_sha1": rom_sha1,
        "sections": sections,
        "apps": new_apps,
        "focus": new_focus,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.out_layout)), exist_ok=True)
    with open(args.out_layout, "w", newline="\n") as f:
        json.dump(out, f, separators=(",", ":"))
    print(f"Wrote {len(sections)} sections, {len(new_apps)} apps, {len(new_focus)} focus -> {args.out_layout}")


if __name__ == "__main__":
    main()
