#!/usr/bin/env python3
"""End-to-end synthetic-ROM verification suite for Sacred Gold Plus (EN) support.

Constructs a minimal, 100% synthetic (zero copyrighted assets) Nintendo DS ROM
matching Sacred Gold Plus 1.3.x's binary layout:
  - Game code IPKE, 129-entry ARM9 overlay table (y9)
  - 3 ARM9 autoload blocks (ITCM 0x01FF8000, DTCM 0x027E0000, sgp_reserve 0x023C8000..0x023E0000)
  - In-place ARM9 hook + literal pool branching into sgp_reserve
  - Modified overlay 1 (field) with extended tail branching into sgp_reserve
  - Overlay 18 containing SGP's dense 18x18 modern type chart (type 9 = Fairy)
  - Rewritten overlay 54 (options_app, >16 KB) referenced by UIM1 at 0x023D7B60
  - On-demand overlay 126 referenced from c8.module-stubs at 0x023D59E0
  - Structured templates at 0x020FA354 (Settings), 0x023D7B10 (Guide), 0x023CB1A0 (UIT1)
  - Guard/state canaries inside reserved non-code spans of 0x023C8000..0x023E0000

Then verifies:
  1. tools/recomp.py parse_autoloads() on both 2-autoload and 3-autoload ARM9 images
  2. tools/make_sgp_layout.py (both with and without --base-rom)
  3. tools/recomp.py --tables-only + tools/apps.py --layout + tools/recomp_arm7.py
  4. C++17 host compilation & runtime checks for:
     - CompanionTypes + LoadHgssTypeChart (overlay 18 Fairy chart + overlay 12 vanilla fallback)
     - VitaButtonPrompts a/0/2/7 member 829 (Guide CRC32) protection
"""
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)

import ndsrom
import recomp
import make_sgp_layout


def _thumb_bl(site, target):
    delta = (target & ~1) - (site + 4)
    assert -0x400000 <= delta < 0x400000 and (delta & 1) == 0
    hi = 0xF000 | ((delta >> 12) & 0x7FF)
    lo = 0xF800 | ((delta >> 1) & 0x7FF)
    return struct.pack("<HH", hi, lo)


def _build_synthetic_roms(tmpdir):
    """Build (base_hg_rom_path, sgp_rom_path, base_layout_path) using synthetic ARM/Thumb code."""
    # Static ARM9 body: 0x111860 bytes (matches HGSS static_initialized_end = 0x02111860)
    static_len = 0x111860
    base_static = bytearray(static_len)
    # Place a simple Thumb function at 0x02004100: PUSH {r4, lr}; MOV r0, #1; POP {r4, pc}
    fn1_off = 0x4100
    struct.pack_into("<HHH", base_static, fn1_off, 0xB510, 0x2001, 0xBD10)
    # Place a second Thumb function at 0x02004200: PUSH {r4, lr}; MOV r0, #2; MOV r1, #3; NOP; NOP; POP {r4, pc}
    fn2_off = 0x4200
    struct.pack_into("<HHHHHH", base_static, fn2_off, 0xB510, 0x2002, 0x2103, 0x46C0, 0x46C0, 0xBD10)
    # Place a third Thumb function at 0x02004300 (called directly from sgp_reserve, calls sgp.plus in SGP):
    fn3_off = 0x4300
    struct.pack_into("<HHHH", base_static, fn3_off, 0xB510, 0x2007, 0x46C0, 0xBD10)
    # Place an SDK-range (>=0x020D0000) Thumb store function at 0x020D5000: STR r1, [r0, #0]; BX lr
    fn_sdk_off = 0xD5000
    struct.pack_into("<HH", base_static, fn_sdk_off, 0x6001, 0x4770)

    # ITCM (1568 B at 0x01FF8000) & DTCM (96 B at 0x027E0000)
    itcm = bytearray(1568)
    struct.pack_into("<I", itcm, 0, 0xE12FFF1E)  # BX lr
    dtcm = bytearray(96)

    def pack_arm9(static_buf, autoload_list):
        body = bytearray(static_buf)
        data0 = 0x02000000 + len(body)
        for _ram, _bss, payload in autoload_list:
            body.extend(payload)
        tab0 = 0x02000000 + len(body)
        for ram, bss, payload in autoload_list:
            body.extend(struct.pack("<3I", ram, len(payload), bss))
        tab1 = 0x02000000 + len(body)
        # Write NitroSDK module parameters at 0xBA0
        struct.pack_into("<9I", body, 0xBA0,
                         tab0, tab1, data0, data0, 0x021E5900, 0, 0x04027535,
                         0xDEC00621, 0x2106C0DE)
        return bytes(body)

    # ---- Retail base ROM overlays (minimal subset matching synthetic base_layout) ----
    ov0 = bytearray(0x200)
    struct.pack_into("<HHH", ov0, 0, 0xB510, 0x2000, 0xBD10)

    ov1_base = bytearray(0x400)
    struct.pack_into("<HHHH", ov1_base, 0, 0xB510, 0x2001, 0x46C0, 0xBD10)

    ov18_base = bytearray(0x400)
    struct.pack_into("<HHH", ov18_base, 0, 0xB510, 0x2009, 0xBD10)

    ov54_base = bytearray(0x100)
    struct.pack_into("<HHH", ov54_base, 0, 0xB510, 0x2054, 0xBD10)

    base_arm9 = pack_arm9(base_static, [
        (0x01FF8000, 0, bytes(itcm)),
        (0x027E0000, 32, bytes(dtcm)),
    ])

    def build_nds(arm9_bytes, overlay_specs, ovl_table_count):
        """overlay_specs: dict ov_id -> (ram, bytes_data)"""
        hdr = bytearray(0x4000)
        hdr[0x0C:0x10] = b"IPKE"
        arm9_off = 0x4000
        out = bytearray(hdr)
        out.extend(arm9_bytes)
        out.extend(struct.pack("<3I", 0xDEC00621, 0xBA0, 0))
        while len(out) % 4:
            out.append(0)

        # Build y9 and FAT for ovl_table_count files
        y9 = bytearray(ovl_table_count * 32)
        fat = bytearray(ovl_table_count * 8)
        file_blobs = {}
        for oid in range(ovl_table_count):
            if oid in overlay_specs:
                ram, blob = overlay_specs[oid]
            else:
                ram, blob = 0x021E5900, b"\x00" * 16
            file_blobs[oid] = (ram, blob)

        y9_off = len(out)
        out.extend(y9)
        fat_off = len(out)
        out.extend(fat)

        for oid in range(ovl_table_count):
            while len(out) % 4:
                out.append(0)
            ram, blob = file_blobs[oid]
            fstart = len(out)
            out.extend(blob)
            fend = len(out)
            struct.pack_into("<2I", out, fat_off + oid * 8, fstart, fend)
            struct.pack_into("<8I", out, y9_off + oid * 32,
                             oid, ram, len(blob), 0, ram + len(blob), ram + len(blob), oid, 0)

        struct.pack_into("<4I", out, 0x20, arm9_off, 0x02000800, 0x02000000, len(arm9_bytes))
        struct.pack_into("<2I", out, 0x48, fat_off, ovl_table_count * 8)
        struct.pack_into("<2I", out, 0x50, y9_off, ovl_table_count * 32)
        struct.pack_into("<I", out, 0x80, len(out))
        return bytes(out)

    base_ovls = {
        0: (0x021E5900, bytes(ov0)),
        1: (0x021E5900, bytes(ov1_base)),
        18: (0x021E5900, bytes(ov18_base)),
        54: (0x021E5900, bytes(ov54_base)),
    }
    base_rom_path = os.path.join(tmpdir, "base_hg.nds")
    with open(base_rom_path, "wb") as f:
        f.write(build_nds(base_arm9, base_ovls, 125))

    base_layout = {
        "game": "Pokemon HeartGold (Synthetic)",
        "rom_sha1": hashlib.sha1(open(base_rom_path, "rb").read()).hexdigest(),
        "sections": [
            {
                "name": "main",
                "base": 0x02000000,
                "source": "main",
                "size": len(base_arm9) + 12,
                "sha1": hashlib.sha1(base_arm9 + struct.pack("<3I", 0xDEC00621, 0xBA0, 0)).hexdigest(),
                "ranges": [
                    [0x02004100, 0x02004106, 1],
                    [0x02004200, 0x0200420C, 1],
                    [0x02004300, 0x02004308, 1],
                    [0x020D5000, 0x020D5004, 1],
                ],
                "named": [0x02004100, 0x02004200, 0x02004300, 0x020D5000],
            },
            {
                "name": "ITCM",
                "base": 0x01FF8000,
                "source": "itcm",
                "size": len(itcm),
                "sha1": hashlib.sha1(itcm).hexdigest(),
                "ranges": [[0x01FF8000, 0x01FF8004, 0]],
                "named": [0x01FF8000],
            },
            {
                "name": "OVY_0",
                "base": 0x021E5900,
                "source": 0,
                "size": len(ov0),
                "sha1": hashlib.sha1(ov0).hexdigest(),
                "ranges": [[0x021E5900, 0x021E5906, 1]],
                "named": [0x021E5900],
            },
            {
                "name": "field",
                "base": 0x021E5900,
                "source": 1,
                "size": len(ov1_base),
                "sha1": hashlib.sha1(ov1_base).hexdigest(),
                "ranges": [[0x021E5900, 0x021E5908, 1]],
                "named": [0x021E5900],
            },
            {
                "name": "OVY_18",
                "base": 0x021E5900,
                "source": 18,
                "size": len(ov18_base),
                "sha1": hashlib.sha1(ov18_base).hexdigest(),
                "ranges": [[0x021E5900, 0x021E5906, 1]],
                "named": [0x021E5900],
            },
            {
                "name": "options_app",
                "base": 0x021E5900,
                "source": 54,
                "size": len(ov54_base),
                "sha1": hashlib.sha1(ov54_base).hexdigest(),
                "ranges": [[0x021E5900, 0x021E5906, 1]],
                "named": [0x021E5900],
            },
        ],
        "apps": [
            ["OptionsMenu", "options_app", 0x021E5900, 0x021E5900, "options_app", 0x021E5900, "options_app"],
            ["Field", "field", 0x021E5900, 0, "", 0, ""],
        ],
        "focus": [
            ["FieldSys_Dummy", "main", 0x02004100],
        ],
    }
    base_layout_path = os.path.join(tmpdir, "base_layout.json")
    with open(base_layout_path, "w") as f:
        json.dump(base_layout, f)

    # ---- Build synthetic Sacred Gold Plus 1.3.6 EN ROM ----
    sgp_static = bytearray(base_static)
    # Patch fn2 at 0x02004200 with a Thumb literal-pool jump into sgp_reserve (0x023C8101):
    #   0x02004200: LDR r3, [pc, #4]  -> pool at ((0x02004200+4)&~3)+4 = 0x02004208 -> 0x4B01
    #   0x02004202: BX r3             -> 0x4718
    #   0x02004204: NOP; NOP          -> 0x46C0, 0x46C0
    #   0x02004208: .word 0x023C8101  (literal pool inside formerly-Thumb retail range!)
    struct.pack_into("<HHHHI", sgp_static, fn2_off, 0x4B01, 0x4718, 0x46C0, 0x46C0, 0x023C8101)
    # Patch fn3 at 0x02004300 with a direct Thumb BL into sgp_reserve sgp.plus (0x023D8100):
    struct.pack_into("<H", sgp_static, fn3_off, 0xB510)
    sgp_static[fn3_off + 2:fn3_off + 6] = _thumb_bl(0x02004302, 0x023D8100)
    struct.pack_into("<H", sgp_static, fn3_off + 6, 0xBD10)
    # Write Settings OverlayManagerTemplate at 0x020FA354 pointing to ui_bridge_settings_init (0x023CB801)
    struct.pack_into("<4I", sgp_static, 0x020FA354 - 0x02000000,
                     0x023CB801, 0x023CB821, 0x023CB841, 0xFFFFFFFF)

    # 3rd autoload: sgp_reserve (96 KB at 0x023C8000..0x023E0000)
    reserve = bytearray(0x18000)
    # Guard canaries & "SGP3" magic in shiny.guard.lower / shiny.header (must NOT become code!)
    struct.pack_into("<4I", reserve, 0, 0xCA5A1900, 0xCA5A1901, 0xCA5A1902, 0xCA5A1903)
    struct.pack_into("<4I", reserve, 0x10, 0x33475053, 2, 0x023C8000, 0x023E0000)
    # Also put tempting fake PUSH {r4, lr} prologues inside mutable state/data regions to verify exclusion!
    for bad_addr in (0x023D3000, 0x023D8500, 0x023D9EC0, 0x023DA040, 0x023CE3A4):
        struct.pack_into("<HH", reserve, bad_addr - 0x023C8000, 0xB510, 0xBD10)

    # Real Thumb function at 0x023C8100 (target of fn2's literal pool jump!) that calls main's 0x02004300 via BL
    r_fn = 0x023C8100 - 0x023C8000
    struct.pack_into("<H", reserve, r_fn, 0xB510)  # PUSH {r4, lr}
    reserve[r_fn + 2:r_fn + 6] = _thumb_bl(0x023C8102, 0x02004300)
    struct.pack_into("<H", reserve, r_fn + 6, 0xBD10)  # POP {r4, pc}

    # ui.bridge functions: settings_init (0x023CB800), main (0x023CB820), exit (0x023CB840), guide_init (0x023CB860)
    for off_b in (0x023CB800, 0x023CB820, 0x023CB840, 0x023CB860):
        o = off_b - 0x023C8000
        struct.pack_into("<HHH", reserve, o, 0xB510, 0x2001, 0xBD10)

    # Guide template at 0x023D7B10 with distinct ui_bridge_guide_init (0x023CB861)
    struct.pack_into("<4I", reserve, 0x023D7B10 - 0x023C8000,
                     0x023CB861, 0x023CB821, 0x023CB841, 0xFFFFFFFF)

    # menu_reads.S at 0x023CDE40: Thumb `adr r3, .Lclaim; blx r3; bx lr` calling ARM `.Lclaim` at 0x023CDE48 + pool sig
    mr_off = 0x023CDE40 - 0x023C8000
    # 0x023CDE40: PUSH {r4, lr} (0xB510), ADR r3, 0x023CDE48 (pc=0x023CDE44 -> +4 -> imm=1 -> 0xA301), BLX r3 (0x4798), POP {r4, pc} (0xBD10)
    struct.pack_into("<HHHH", reserve, mr_off, 0xB510, 0xA301, 0x4798, 0xBD10)
    # 0x023CDE48 (ARM .Lclaim): MVN r0, #0 (0xE3E00000); BX lr (0xE12FFF1E)
    struct.pack_into("<II", reserve, mr_off + 8, 0xE3E00000, 0xE12FFF1E)
    # 0x023CDE50: 5-word menu_reads literal pool signature
    reserve[mr_off + 0x10:mr_off + 0x24] = make_sgp_layout.SGP_MENU_READS_POOL_SIG

    # sgp.plus Thumb code at 0x023D8100 & 0x023D8220
    struct.pack_into("<HHH", reserve, 0x023D8100 - 0x023C8000, 0xB510, 0x200A, 0xBD10)
    struct.pack_into("<HHH", reserve, 0x023D8220 - 0x023C8000, 0xB510, 0x200B, 0xBD10)

    # sgp.opzioni onboarding template at 0x023D9F40 pointing to 0x023D9101 (Thumb code)
    struct.pack_into("<4I", reserve, 0x023D9F40 - 0x023C8000,
                     0x023D9101, 0x023D9101, 0x023D9101, 0xFFFFFFFF)
    struct.pack_into("<HHH", reserve, 0x023D9100 - 0x023C8000, 0xB510, 0x200C, 0xBD10)

    # sgp.wifi ARM veneers at 0x023DA000 & 0x023DA020 + Thumb blob at 0x023DA250
    struct.pack_into("<II", reserve, 0x023DA000 - 0x023C8000, 0xE3A00001, 0xE12FFF1E)
    struct.pack_into("<II", reserve, 0x023DA020 - 0x023C8000, 0xE3A00002, 0xE12FFF1E)
    struct.pack_into("<HHH", reserve, 0x023DA250 - 0x023C8000, 0xB510, 0x200D, 0xBD10)

    # UIT1 descriptor at 0x023CB1A0 pointing to training UI at 0x023D6801
    uit1 = [0x31544955, (80 << 16) | 1, (52 << 16) | 152, 3,
            0x023D6801, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
    struct.pack_into("<20I", reserve, 0x023CB1A0 - 0x023C8000, *uit1)
    struct.pack_into("<HHH", reserve, 0x023D6800 - 0x023C8000, 0xB510, 0x2005, 0xBD10)

    # Rewritten overlay 54 (>16 KB at 0x021E5900) with ui_scene_init/main/exit
    ov54_sgp = bytearray(0x5000)
    struct.pack_into("<HHH", ov54_sgp, 0x100, 0xB510, 0x2001, 0xBD10)  # ui_scene_init at +0x100
    struct.pack_into("<HHH", ov54_sgp, 0x200, 0xB510, 0x2002, 0xBD10)  # ui_scene_main at +0x200
    struct.pack_into("<HHH", ov54_sgp, 0x300, 0xB510, 0x2003, 0xBD10)  # ui_scene_exit at +0x300

    # UIM1 descriptor at 0x023D7B60 pointing to overlay 54 entry offsets
    uim1 = [0x314D4955, 2, 0, 0, 54, 54, 0x021E5900, len(ov54_sgp), 0,
            0x021E5900 + len(ov54_sgp), 0x021E5900 + len(ov54_sgp), len(ov54_sgp), 0,
            0x101, 0x201, 0x301, 0, 0, 0, 0, 0, 0, 0, 129]
    struct.pack_into("<24I", reserve, 0x023D7B60 - 0x023C8000, *uim1)

    # Overlay 126 (on-demand module at 0x0226B400) seeded via c8.module-stubs at 0x023D59E0
    ov126_sgp = bytearray(0x800)
    struct.pack_into("<HHH", ov126_sgp, 0xA0, 0xB510, 0x207E, 0xBD10)
    struct.pack_into("<I", reserve, 0x023D59E0 - 0x023C8000, 0x0226B4A1)

    # Modified overlay 1 (field) with extended tail branching to new tail code at +0x420
    ov1_sgp = bytearray(0x500)
    ov1_sgp[:len(ov1_base)] = ov1_base
    # Patch 0x021E5902 with BL to 0x021E5D20 (extended tail)
    ov1_sgp[2:6] = _thumb_bl(0x021E5902, 0x021E5D20)
    struct.pack_into("<H", ov1_sgp, 6, 0xBD10)
    struct.pack_into("<HHH", ov1_sgp, 0x420, 0xB510, 0x2011, 0xBD10)

    # Modified overlay 18 with SGP's dense 18x18 Fairy chart at 0x021FBE60 (offset 0x16560)
    ov18_sgp = bytearray(0x16940)
    ov18_sgp[:len(ov18_base)] = ov18_base
    chart_off = 0x021FBE60 - 0x021E5900
    pos = chart_off
    for a in range(18):
        for d in range(18):
            if (a, d) in ((0, 7), (1, 7)):
                continue
            mult = 10
            if a == 9 and d in (1, 16, 17):
                mult = 20
            elif a == 16 and d == 9:
                mult = 0
            elif a == 8 and d == 9:
                mult = 20
            elif a == 7 and d == 17:
                mult = 5
            ov18_sgp[pos:pos + 3] = bytes([a, d, mult])
            pos += 3
    ov18_sgp[pos:pos + 12] = bytes([0xFE, 0xFE, 0, 0, 7, 0, 1, 7, 0, 0xFF, 0xFF, 0xFF])

    sgp_arm9 = pack_arm9(sgp_static, [
        (0x01FF8000, 0, bytes(itcm)),
        (0x027E0000, 32, bytes(dtcm)),
        (0x023C8000, 0, bytes(reserve)),
    ])
    sgp_ovls = {
        0: (0x021E5900, bytes(ov0)),
        1: (0x021E5900, bytes(ov1_sgp)),
        18: (0x021E5900, bytes(ov18_sgp)),
        54: (0x021E5900, bytes(ov54_sgp)),
        126: (0x0226B400, bytes(ov126_sgp)),
    }
    sgp_rom_path = os.path.join(tmpdir, "sgp_136_en.nds")
    with open(sgp_rom_path, "wb") as f:
        f.write(build_nds(sgp_arm9, sgp_ovls, 129))

    return base_rom_path, sgp_rom_path, base_layout_path


def test_python_pipeline(tmpdir):
    base_rom, sgp_rom, base_layout = _build_synthetic_roms(tmpdir)

    # 1. Verify parse_autoloads on both 2-autoload and 3-autoload ROMs
    m_base, _ = ndsrom.read_rom(base_rom)
    m_sgp, ov_sgp = ndsrom.read_rom(sgp_rom)
    al_base = recomp.parse_autoloads(m_base)
    al_sgp = recomp.parse_autoloads(m_sgp)
    assert [a[0] for a in al_base] == [0x01FF8000, 0x027E0000], al_base
    assert [a[0] for a in al_sgp] == [0x01FF8000, 0x027E0000, 0x023C8000], al_sgp
    assert len(recomp.autoload_image(m_sgp, 0x023C8000)) == 0x18000
    assert len(ov_sgp) == 129
    print("[PASS] parse_autoloads (2-autoload vanilla & 3-autoload SGP)")

    # 2. Verify make_sgp_layout.py both WITH and WITHOUT --base-rom
    for label, b_rom in (("with-base-rom", base_rom), ("no-base-rom", None)):
        lay_path = os.path.join(tmpdir, f"sgp_{label}.json")
        out, stats, n_seeds, n_ranges = make_sgp_layout.generate_sgp_layout(
            sgp_rom, base_layout, os.path.join(REPO, "melonDS", "src"), base_rom_path=b_rom
        )
        with open(lay_path, "w") as f:
            json.dump(out, f)

        by_name = {s["name"]: s for s in out["sections"]}
        assert "sgp_reserve" in by_name, "Missing sgp_reserve section"
        assert "OVY_126" in by_name, "Missing OVY_126 section"
        assert by_name["OVY_0"]["sha1"] == json.load(open(base_layout))["sections"][2]["sha1"]

        # Verify patched fn2 literal pool at 0x02004208 was split OUT of main's code ranges!
        for s, e, _ in by_name["main"]["ranges"]:
            assert not (s <= 0x02004208 < e), f"Literal pool 0x02004208 leaked into main range [{s:#x},{e:#x})"

        # Verify overlay 1 extended tail at 0x021E5D20 was discovered!
        assert any(s <= 0x021E5D20 < e for s, e, _ in by_name["field"]["ranges"]), "Missing overlay 1 extended tail"

        # Verify overlay 18 type chart (0x021FBE60..0x021FC240) was NOT decoded as code!
        for s, e, _ in by_name["OVY_18"]["ranges"]:
            assert e <= 0x021FBE60 or s >= 0x021FC240, f"Type chart leaked into OVY_18 code [{s:#x},{e:#x})"

        # Verify rewritten overlay 54 entry points were discovered from UIM1!
        for target in (0x021E5A00, 0x021E5B00, 0x021E5C00):
            assert any(s <= target < e for s, e, _ in by_name["options_app"]["ranges"]), f"Missing ov54 {target:#x}"

        # Verify sgp_reserve code discovered (Thumb & ARM) & non-code guard/state excluded!
        res_ranges = by_name["sgp_reserve"]["ranges"]
        for target in (0x023C8100, 0x023CB800, 0x023CB820, 0x023CB840, 0x023CB860,
                       0x023CDE40, 0x023D6800, 0x023D8100, 0x023D8220, 0x023D9100, 0x023DA250):
            assert any(s <= target < e and th == 1 for s, e, th in res_ranges), f"Missing sgp_reserve Thumb {target:#x}"
        for arm_target in (0x023CDE48, 0x023DA000, 0x023DA020):
            assert any(s <= arm_target < e and th == 0 for s, e, th in res_ranges), (
                f"Missing sgp_reserve ARM target {arm_target:#x} in {res_ranges}"
            )
        for bad_addr in (0x023C8000, 0x023D3000, 0x023D8500, 0x023D9EC0, 0x023DA040, 0x023CE3A4):
            for s, e, _ in res_ranges:
                assert not (s <= bad_addr < e), f"Non-code {bad_addr:#x} leaked into sgp_reserve [{s:#x},{e:#x})!"

        # Verify OptionsMenu retargeted in apps table & SgpSettingsInit/SgpGuideInit exported in focus
        opt_app = next(a for a in out["apps"] if a[0] == "OptionsMenu")
        assert opt_app[1] == "options_app" and opt_app[2] == 0x021E5B00, opt_app
        focus_map = {row[0]: row for row in out["focus"]}
        assert focus_map.get("SgpSettingsInit") == ["SgpSettingsInit", "sgp_reserve", 0x023CB800], focus_map.get("SgpSettingsInit")
        assert focus_map.get("SgpGuideInit") == ["SgpGuideInit", "sgp_reserve", 0x023CB860], focus_map.get("SgpGuideInit")
        print(f"[PASS] make_sgp_layout ({label}: {len(out['sections'])} secs, {n_seeds} reserve seeds -> {n_ranges} ranges)")

    # 2b. Verify every instruction handler string used in make_sgp_layout.py exists in ARM_InstrTable.h
    import re
    arm_tbl, thumb_tbl = recomp.parse_instr_tables(os.path.join(REPO, "melonDS", "src", "ARM_InstrTable.h"))
    valid_handlers = set(arm_tbl) | set(thumb_tbl)
    layout_src = open(os.path.join(TOOLS, "make_sgp_layout.py")).read()
    for h in sorted(set(re.findall(r'"(T_[A-Z0-9_]+|A_[A-Z0-9_]+)"', layout_src))):
        assert h in valid_handlers, f"Unknown handler name {h!r} in make_sgp_layout.py!"
    print("[PASS] make_sgp_layout.py: all ARM/Thumb handler names verified against ARM_InstrTable.h")

    # 3. Run full tools/recomp.py --tables-only + tools/apps.py + tools/recomp_arm7.py!
    lay_path = os.path.join(tmpdir, "sgp_with-base-rom.json")
    gen_dir = os.path.join(tmpdir, "gen_sgp_en")
    arm7_dir = os.path.join(tmpdir, "gen_vita_arm7_sgp_en")

    subprocess.check_call([
        sys.executable, os.path.join(TOOLS, "recomp.py"),
        os.path.join(REPO, "melonDS", "src"), gen_dir,
        "--rom", sgp_rom, "--layout", lay_path, "--tables-only",
    ])
    subprocess.check_call([
        sys.executable, os.path.join(TOOLS, "apps.py"),
        "--layout", lay_path, gen_dir,
    ])
    subprocess.check_call([
        sys.executable, os.path.join(TOOLS, "recomp_arm7.py"),
        os.path.join(REPO, "melonDS", "src"), arm7_dir,
        "--rom", sgp_rom, "--layout", lay_path,
        "--apps-table", os.path.join(gen_dir, "apps_table.cpp"),
    ])

    assert os.path.exists(os.path.join(gen_dir, "rc_images.S"))
    assert os.path.exists(os.path.join(gen_dir, "rc_tables.cpp"))
    apps_cpp = open(os.path.join(gen_dir, "apps_table.cpp")).read()
    assert '"OptionsMenu", "options_app", 0x021E5B00u' in apps_cpp
    assert '"SgpSettingsInit", "sgp_reserve", 0x023CB800u' in apps_cpp
    assert '"SgpGuideInit", "sgp_reserve", 0x023CB860u' in apps_cpp

    cmake_txt = open(os.path.join(arm7_dir, "sources_arm7.cmake")).read()
    assert "RC_ARM7_HOT_SOURCES" in cmake_txt
    asm_all = ""
    for fn in sorted(os.listdir(arm7_dir)):
        if fn.endswith(".S"):
            asm_all += open(os.path.join(arm7_dir, fn)).read()
    # Verify sgp_reserve's BL to main 0x02004300 emitted a direct branch symbol!
    assert "rc_dir_s0_t_02004300" in asm_all, "Expected direct branch from sgp_reserve -> main 0x02004300!"
    # Verify main's BL to sgp_reserve 0x023D8100 emitted a permanent direct branch into sgp_reserve!
    sgp_idx = next(i for i, s in enumerate(json.load(open(lay_path))["sections"]) if s["name"] == "sgp_reserve")
    assert f"rc_dir_s{sgp_idx}_t_023D8100" in asm_all, f"Expected direct branch main -> sgp_reserve rc_dir_s{sgp_idx}_t_023D8100!"
    # Verify probed SgpSettingsInit / SgpGuideInit were NOT bypassed with direct branch globals!
    assert f"rc_dir_s{sgp_idx}_t_023CB800" not in asm_all, "Probed SgpSettingsInit must not emit direct bypass symbol!"
    assert f"rc_dir_s{sgp_idx}_t_023CB860" not in asm_all, "Probed SgpGuideInit must not emit direct bypass symbol!"
    # Verify excluding sgp_reserve from code_limit preserved the MainRAM heap fast-path store bypass (<0x003E0000)!
    # In our synthetic ROM, max non-sgp_reserve code end is OVY_126 (<0x02270000 -> code_limit = 0x00270000 -> shift>>2 = 638976).
    assert f"cmp     r11, #{0x0009C000}" in asm_all and "_heap_" in asm_all, (
        "Expected code_limit < 0x003E0000 heap store fast-path in SDK store!"
    )
    print("[PASS] Full AOT pipeline (recomp.py -> apps.py -> recomp_arm7.py, direct sgp_reserve + code_limit fast-path)")


def test_cpp_companion_and_prompts(tmpdir):
    """Compile and execute a C++17 host test against the real frontend headers."""
    cpp_path = os.path.join(tmpdir, "test_sgp_cpp.cpp")
    bin_path = os.path.join(tmpdir, "test_sgp_cpp")
    code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "companion_rom.h"
#include "vita_button_prompts.h"

static std::vector<uint8_t> make_narc(const std::vector<std::vector<uint8_t>>& members) {
    // Minimal valid NARC: 16B header + BTAF + BTNF + GMIF
    std::vector<uint8_t> gmif_body;
    std::vector<std::pair<uint32_t, uint32_t>> spans;
    for (const auto& m : members) {
        while (gmif_body.size() % 4) gmif_body.push_back(0);
        uint32_t s = (uint32_t)gmif_body.size();
        gmif_body.insert(gmif_body.end(), m.begin(), m.end());
        spans.push_back({s, (uint32_t)gmif_body.size()});
    }
    while (gmif_body.size() % 4) gmif_body.push_back(0);
    uint32_t btaf_sz = 12 + (uint32_t)members.size() * 8;
    uint32_t btnf_sz = 16;
    uint32_t gmif_sz = 8 + (uint32_t)gmif_body.size();
    uint32_t total = 16 + btaf_sz + btnf_sz + gmif_sz;

    std::vector<uint8_t> out(total, 0);
    auto put16 = [&](size_t o, uint16_t v) { out[o]=v&255; out[o+1]=(v>>8)&255; };
    auto put32 = [&](size_t o, uint32_t v) { out[o]=v&255; out[o+1]=(v>>8)&255; out[o+2]=(v>>16)&255; out[o+3]=(v>>24)&255; };
    memcpy(&out[0], "NARC", 4); put16(4, 0xFFFE); put16(6, 0x0100); put32(8, total); put16(12, 16); put16(14, 3);
    size_t p = 16;
    memcpy(&out[p], "BTAF", 4); put32(p+4, btaf_sz); put16(p+8, (uint16_t)members.size());
    for (size_t i = 0; i < spans.size(); i++) {
        put32(p + 12 + i*8, spans[i].first);
        put32(p + 16 + i*8, spans[i].second);
    }
    p += btaf_sz;
    memcpy(&out[p], "BTNF", 4); put32(p+4, btnf_sz); put32(p+8, 4); put16(p+12, 0); put16(p+14, 1);
    p += btnf_sz;
    memcpy(&out[p], "GMIF", 4); put32(p+4, gmif_sz);
    memcpy(&out[p+8], gmif_body.data(), gmif_body.size());
    return out;
}

static std::vector<uint8_t> make_fake_rom_with_overlay(int ovl_id, const std::vector<uint8_t>& ovl_data) {
    const uint32_t n_ovl = (uint32_t)ovl_id + 1u;
    std::vector<uint8_t> rom(0x4000, 0);
    memcpy(&rom[0x0C], "IPKE", 4);
    uint32_t y9_off = (uint32_t)rom.size();
    rom.resize(rom.size() + n_ovl * 32, 0);
    uint32_t fat_off = (uint32_t)rom.size();
    rom.resize(rom.size() + n_ovl * 8, 0);
    uint32_t fstart = (uint32_t)rom.size();
    rom.insert(rom.end(), ovl_data.begin(), ovl_data.end());
    uint32_t fend = (uint32_t)rom.size();
    auto put32 = [&](size_t o, uint32_t v) { rom[o]=v&255; rom[o+1]=(v>>8)&255; rom[o+2]=(v>>16)&255; rom[o+3]=(v>>24)&255; };
    put32(0x48, fat_off); put32(0x4C, n_ovl * 8);
    put32(0x50, y9_off);  put32(0x54, n_ovl * 32);
    put32(fat_off + ovl_id * 8, fstart);
    put32(fat_off + ovl_id * 8 + 4, fend);
    put32(y9_off + ovl_id * 32 + 0, ovl_id);
    put32(y9_off + ovl_id * 32 + 4, 0x021E5900);
    put32(y9_off + ovl_id * 32 + 8, (uint32_t)ovl_data.size());
    put32(y9_off + ovl_id * 32 + 24, ovl_id);
    put32(y9_off + ovl_id * 32 + 28, 0); // uncompressed
    return rom;
}

int main() {
    // 1. Test Sacred Gold Plus dense 18x18 Fairy chart in overlay 18
    std::vector<uint8_t> ov18(0x16940, 0);
    size_t pos = 0x16560;
    for (int a = 0; a < 18; a++) {
        for (int d = 0; d < 18; d++) {
            if ((a == 0 && d == 7) || (a == 1 && d == 7)) continue;
            uint8_t m = 10;
            if (a == 9 && (d == 1 || d == 16 || d == 17)) m = 20;
            else if (a == 16 && d == 9) m = 0;
            else if (a == 8 && d == 9) m = 20;
            else if (a == 7 && d == 17) m = 5;
            ov18[pos++] = (uint8_t)a; ov18[pos++] = (uint8_t)d; ov18[pos++] = m;
        }
    }
    const uint8_t trailer[12] = {0xFE, 0xFE, 0, 0, 7, 0, 1, 7, 0, 0xFF, 0xFF, 0xFF};
    memcpy(&ov18[pos], trailer, 12);

    auto sgp_rom = make_fake_rom_with_overlay(18, ov18);
    int16_t chart[18][18];
    bool hasType9 = false;
    bool ok = Companion::LoadHgssTypeChart({sgp_rom.data(), sgp_rom.size()}, chart, &hasType9);
    assert(ok && hasType9);
    assert(chart[9][16] == 200); // Fairy -> Dragon = 2x
    assert(chart[16][9] == 0);   // Dragon -> Fairy = 0x
    assert(chart[8][9] == 200);  // Steel -> Fairy = 2x
    assert(chart[7][16] == 100); // Ghost -> Dragon = 1x
    assert(chart[7][17] == 50);  // Ghost -> Dark = 0.5x

    std::vector<std::string> names(18, "Type");
    names[9] = "Fairy";
    names[16] = "Dragon";
    CompanionTypes::LoadFromRom(names, chart, true, hasType9);
    assert(CompanionTypes::HasType9());
    assert(CompanionTypes::Valid(9));
    assert(std::string(CompanionTypes::Name(9)) == "FAIRY");
    assert(CompanionTypes::Multiplier(9, 16) == 200);
    assert(CompanionTypes::Multiplier(16, 9) == 0);
    assert(CompanionTypes::Cycle(8, +1) == 9);

    // Verify Companion::Metadata::MoveData accepts Fairy (type 9) moves when Type9 is active
    Companion::Metadata meta;
    meta.moveRecords.resize(2);
    meta.moveRecords[1] = {0, 0, 1, 95, 9, 100, 15}; // Moonblast-like Special Fairy move
    auto mv = meta.MoveData(1);
    assert(mv.ready && mv.type == 9 && mv.power == 95);

    // 2. Test vanilla HeartGold fallback (overlay 12 sparse chart -> type 9 disabled)
    std::vector<uint8_t> ov12(0x400, 0);
    size_t p12 = 0x100;
    // Generate 100 unique (atk, def) pairs (skipping 9 and (0,0) so leading zero padding stays distinct)
    static const uint8_t kTypes[17] = {0,1,2,3,4,5,6,7,8,10,11,12,13,14,15,16,17};
    for (int i = 0; i < 100; i++) {
        uint8_t a = kTypes[(i + 1) % 17];
        uint8_t d = kTypes[((i + 1) / 17) % 17];
        ov12[p12++] = a; ov12[p12++] = d; ov12[p12++] = 20;
    }
    const uint8_t tr12[12] = {0xFE, 0xFE, 0, 0, 7, 0, 1, 7, 0, 0xFF, 0xFF, 0x00};
    memcpy(&ov12[p12], tr12, 12);
    auto hg_rom = make_fake_rom_with_overlay(12, ov12);
    hasType9 = true;
    ok = Companion::LoadHgssTypeChart({hg_rom.data(), hg_rom.size()}, chart, &hasType9);
    assert(ok && !hasType9);
    assert(chart[0][0] == 100); // leading zero padding before p12 must not mark Normal->Normal = 0x!
    names[9] = "???";
    CompanionTypes::LoadFromRom(names, chart, true, hasType9);
    assert(!CompanionTypes::HasType9());
    assert(!CompanionTypes::Valid(9));
    assert(CompanionTypes::Cycle(8, +1) == 10);
    assert(!meta.MoveData(1).ready);

    // 3. Test VitaButtonPrompts::Init skips SGP Guide member 829 in a/0/2/7
    // Build a minimal ROM with FNT/FAT containing a/0/1/6 (font) and a/0/2/7 (830 members).
    std::vector<uint8_t> font0(0x8200, 0);
    auto fput32 = [&](size_t o, uint32_t v) { font0[o]=v&255; font0[o+1]=(v>>8)&255; font0[o+2]=(v>>16)&255; font0[o+3]=(v>>24)&255; };
    fput32(0, 0x10); fput32(4, 0x7F50); fput32(8, 509);
    auto narc_font = make_narc({font0});

    // Build a valid Gen4 text bank with "A Button" in member 0, and a deceptive Guide blob in member 829
    // that ALSO contains the exact encrypted "A Button" bytes!
    std::vector<uint16_t> plain = {0x012B, 0x01DE, 0x012C, 0x0159, 0x0158, 0x0158, 0x0153, 0x0152, 0xFFFF};
    std::vector<uint8_t> bank(12 + plain.size() * 2, 0);
    bank[0] = 1; bank[1] = 0; bank[2] = 0x34; bank[3] = 0x12; // nstr=1, seed=0x1234
    uint32_t k = (uint32_t)((0x1234u * 0x2FDu * 1u) & 0xFFFFu);
    uint32_t mask = k | (k << 16);
    uint32_t eoff = 12u ^ mask, elen = (uint32_t)plain.size() ^ mask;
    for (int b = 0; b < 4; b++) { bank[4+b] = (eoff >> (b*8)) & 255; bank[8+b] = (elen >> (b*8)) & 255; }
    uint16_t ck = (uint16_t)((0x91BD3u * 1u) & 0xFFFFu);
    for (size_t i = 0; i < plain.size(); i++) {
        uint16_t enc = (uint16_t)(plain[i] ^ ck);
        bank[12 + i*2] = enc & 255; bank[13 + i*2] = (enc >> 8) & 255;
        ck = (uint16_t)(ck + 0x493Du);
    }
    std::vector<std::vector<uint8_t>> msg_members(830, std::vector<uint8_t>(4, 0));
    msg_members[0] = bank;
    msg_members[829] = bank; // even if it looks like a text bank, member 829 MUST be skipped!
    auto narc_msg = make_narc(msg_members);

    // Pack FNT with root -> "a" -> "0" -> ("1" -> "6", "2" -> "7")
    // Directory IDs: 0xF000 root, 0xF001 a, 0xF002 0, 0xF003 1, 0xF004 2
    std::vector<uint8_t> fnt(5 * 8, 0);
    auto add_sub = [&](int dir_idx, uint16_t first_fid, const std::vector<std::pair<std::string, uint16_t>>& entries) {
        uint32_t off = (uint32_t)fnt.size();
        fnt[dir_idx*8+0]=off&255; fnt[dir_idx*8+1]=(off>>8)&255; fnt[dir_idx*8+2]=(off>>16)&255; fnt[dir_idx*8+3]=(off>>24)&255;
        fnt[dir_idx*8+4]=first_fid&255; fnt[dir_idx*8+5]=(first_fid>>8)&255;
        for (const auto& kv : entries) {
            if (kv.second >= 0xF000) {
                fnt.push_back((uint8_t)(0x80 | kv.first.size()));
                fnt.insert(fnt.end(), kv.first.begin(), kv.first.end());
                fnt.push_back(kv.second & 255); fnt.push_back((kv.second >> 8) & 255);
            } else {
                fnt.push_back((uint8_t)kv.first.size());
                fnt.insert(fnt.end(), kv.first.begin(), kv.first.end());
            }
        }
        fnt.push_back(0);
    };
    add_sub(0, 0, {{"a", 0xF001}});
    add_sub(1, 0, {{"0", 0xF002}});
    add_sub(2, 0, {{"1", 0xF003}, {"2", 0xF004}});
    add_sub(3, 0, {{"6", 0}});
    add_sub(4, 1, {{"7", 1}});
    fnt[6] = 5; fnt[7] = 0;

    std::vector<uint8_t> rom(0x4000, 0);
    memcpy(&rom[0x0C], "IPKE", 4);
    auto rput32 = [&](size_t o, uint32_t v) { rom[o]=v&255; rom[o+1]=(v>>8)&255; rom[o+2]=(v>>16)&255; rom[o+3]=(v>>24)&255; };
    uint32_t fnt_off = (uint32_t)rom.size(); rom.insert(rom.end(), fnt.begin(), fnt.end());
    while (rom.size() % 4) rom.push_back(0);
    uint32_t fat_off = (uint32_t)rom.size(); rom.resize(rom.size() + 16, 0);
    uint32_t f0_s = (uint32_t)rom.size(); rom.insert(rom.end(), narc_font.begin(), narc_font.end()); uint32_t f0_e = (uint32_t)rom.size();
    while (rom.size() % 4) rom.push_back(0);
    uint32_t f1_s = (uint32_t)rom.size(); rom.insert(rom.end(), narc_msg.begin(), narc_msg.end()); uint32_t f1_e = (uint32_t)rom.size();
    rput32(0x40, fnt_off); rput32(0x44, (uint32_t)fnt.size());
    rput32(0x48, fat_off); rput32(0x4C, 16);
    rput32(fat_off + 0, f0_s); rput32(fat_off + 4, f0_e);
    rput32(fat_off + 8, f1_s); rput32(fat_off + 12, f1_e);

    VitaButtonPrompts::Overlay patcher;
    auto reader = [&](size_t off, size_t len, void* dst) {
        memcpy(dst, rom.data() + off, len);
    };
    assert(patcher.Init(reader, rom.size(), true));

    // Read back member 0 (should be patched!) and member 829 (MUST remain byte-for-byte identical!)
    uint32_t gmif_off = f1_s + 16 + (12 + 830 * 8) + 16 + 8;
    uint32_t m0_s = gmif_off + (uint32_t)(rom[f1_s + 16 + 12] | (rom[f1_s + 16 + 13]<<8) | (rom[f1_s + 16 + 14]<<16) | (rom[f1_s + 16 + 15]<<24));
    uint32_t m829_rel = (uint32_t)(rom[f1_s + 16 + 12 + 829*8] | (rom[f1_s + 16 + 13 + 829*8]<<8) |
                                   (rom[f1_s + 16 + 14 + 829*8]<<16) | (rom[f1_s + 16 + 15 + 829*8]<<24));
    uint32_t m829_s = gmif_off + m829_rel;

    std::vector<uint8_t> got0(bank.size()), got829(bank.size());
    memcpy(got0.data(), rom.data() + m0_s, bank.size());
    patcher.Apply(m0_s, got0.size(), got0.data());
    assert(got0 != bank); // member 0 WAS patched with PlayStation glyph!

    memcpy(got829.data(), rom.data() + m829_s, bank.size());
    patcher.Apply(m829_s, got829.size(), got829.data());
    assert(got829 == bank); // member 829 Guide blob MUST be 100% untouched!

    // 4. Test Sacred Gold Plus (rewritten >8 KB overlay 54 in FAT[54]) leaves a/0/1/6 font untouched
    // so SGP's native Plus Options / Field Guide never aborts back to the X-Menu on font mismatch.
    std::vector<uint8_t> sgp_vbp_rom = rom;
    auto sput32 = [&](size_t o, uint32_t v) { sgp_vbp_rom[o]=v&255; sgp_vbp_rom[o+1]=(v>>8)&255; sgp_vbp_rom[o+2]=(v>>16)&255; sgp_vbp_rom[o+3]=(v>>24)&255; };
    while (sgp_vbp_rom.size() % 4) sgp_vbp_rom.push_back(0);
    uint32_t sgp_fat_off = (uint32_t)sgp_vbp_rom.size();
    sgp_vbp_rom.resize(sgp_vbp_rom.size() + 55 * 8, 0);
    sput32(sgp_fat_off + 0, f0_s); sput32(sgp_fat_off + 4, f0_e);
    sput32(sgp_fat_off + 8, f1_s); sput32(sgp_fat_off + 12, f1_e);
    uint32_t ov54_s = (uint32_t)sgp_vbp_rom.size();
    sgp_vbp_rom.resize(sgp_vbp_rom.size() + 16384, 0xCC);
    uint32_t ov54_e = (uint32_t)sgp_vbp_rom.size();
    sput32(sgp_fat_off + 54 * 8, ov54_s);
    sput32(sgp_fat_off + 54 * 8 + 4, ov54_e);
    sput32(0x48, sgp_fat_off);
    sput32(0x4C, 55 * 8);

    VitaButtonPrompts::Overlay sgp_patcher;
    auto sgp_reader = [&](size_t off, size_t len, void* dst) {
        memcpy(dst, sgp_vbp_rom.data() + off, len);
    };
    sgp_patcher.Init(sgp_reader, sgp_vbp_rom.size(), true);
    std::vector<uint8_t> got_font(f0_e - f0_s);
    memcpy(got_font.data(), sgp_vbp_rom.data() + f0_s, got_font.size());
    sgp_patcher.Apply(f0_s, got_font.size(), got_font.data());
    assert(memcmp(got_font.data(), sgp_vbp_rom.data() + f0_s, got_font.size()) == 0); // a/0/1/6 MUST be untouched!

    printf("[PASS] C++17 Companion Fairy chart + VitaButtonPrompts SGP font & Guide CRC32 protection\n");
    return 0;
}
'''
    with open(cpp_path, "w") as f:
        f.write(code)
    subprocess.check_call([
        "g++", "-std=c++17", "-O2", "-Wall", "-Wextra",
        "-I", os.path.join(REPO, "frontend"),
        cpp_path, "-o", bin_path,
    ])
    subprocess.check_call([bin_path])


def main():
    with tempfile.TemporaryDirectory(prefix="sgp_test_") as tmpdir:
        test_python_pipeline(tmpdir)
        test_cpp_companion_and_prompts(tmpdir)
    print("ALL SACRED GOLD PLUS PIPELINE TESTS PASSED!")


if __name__ == "__main__":
    main()
