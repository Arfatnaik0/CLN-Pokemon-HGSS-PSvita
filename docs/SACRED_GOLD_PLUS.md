# Building Pokémon Sacred Gold Plus (EN) for PS Vita

This document explains how to build a **standalone PS Vita `.vpk`** for **[Pokémon Sacred Gold Plus](https://github.com/Umberto-DEV/sacred-gold-plus) (English, `v1.3.6` / `1.3.x`)** using Title ID **`PKMNSGP01`** and isolated data storage at `ux0:data/PKMNSGP/`.

> **Build-from-source only:** Sacred Gold Plus is intentionally **not** bundled into the official HeartGold (`PKMNHG001`) multi-language VPK or published on the GitHub Releases page. Because Sacred Gold Plus injects custom compiled ARM9/overlay code and updates frequently (`1.3.x`), each release requires regenerating the static AOT translation units locally from your own patched `.nds` ROM.

---

## Why Sacred Gold Plus Needs Its Own Build

Unlike data-only ROM hacks (which run out of the box on the retail HeartGold VPK), Sacred Gold Plus modifies executable ARM9 and overlay binaries:

- **3rd ARM9 Autoload (`0x023C8000–0x023E0000`, 96 KB):** Permanently resident custom C/ARM/Thumb code and state for Fairy AI, Portable Box, Training/EV-IV runtime, UI bridge, Plus Settings, Shiny logic, Fieldbook, and overworld camera/streaming fixes.
- **129 Overlays (vs. Retail's 125):** Patches retail overlays (including `overlay 1` field, `overlay 2`, battle `overlay 12`, `overlay 18` dense 18×18 Fairy type chart, `overlay 27`, `overlay 99`), replaces `overlay 54` (`options_app`, up to 64 KB) with a custom native **Plus Options & Guide** UI, and uses `overlay 126` for on-demand modules.
- **Custom Save & Guide Integrity:** Stores extra Bag / Plus settings chunks in the save file and verifies a CRC32 on its Guide payload in `a/0/2/7` member `829`.

Running Sacred Gold Plus on the retail HeartGold VPK causes direct AOT branches to bypass Sacred Gold Plus's hooks and falls back inconsistently to the interpreter. Building the dedicated **`PKMNSGP01`** VPK statically recompiles all modified overlays, `overlay 54`, and the `0x023C8000–0x023E0000` 3rd autoload into native Cortex-A9 ARMv7-A assembly (`HOT_VENEERS=0`) while enabling:

- Dynamic **Fairy type (slot 9)** names, pink type chip, move info, and 18×18 matchup chart in **Companion** (read directly from `overlay 18` and text bank `735`).
- Dedicated single-screen layouts for Sacred Gold Plus's rewritten `overlay 54` (`OptionsMenu` + `SgpSettingsInit`/`SgpGuideInit` focus probes): full-height top screen for **Plus Options** and side-by-side dual screen with bottom touch scrolling for the **Field Guide**.
- **Guide CRC32 protection** in [`frontend/vita_button_prompts.h`](../frontend/vita_button_prompts.h) so in-memory PlayStation button prompts never touch `a/0/2/7` member `829`.
- **Isolated save directory (`ux0:data/PKMNSGP/saves/sacredgoldplus.sav`)** so Sacred Gold Plus's extended save chunks never collide with vanilla HeartGold saves (`ux0:data/PKMNHG/`).

---

## Prerequisites

1. **Legal Base ROM:** Unmodified **Pokémon HeartGold Version (USA, Rev. 0 / `IPKE`)** `.nds` dump.
2. **Sacred Gold Plus Patch (English):** Download the official English `.xdelta` patch from [Umberto-DEV/sacred-gold-plus Releases](https://github.com/Umberto-DEV/sacred-gold-plus/releases) and apply it to your HeartGold USA Rev. 0 dump (leaving **Fix ROM checksum** off, as instructed in the Sacred Gold Plus README).
   - Verified reference target (`1.3.6 EN`):
     - Size: `152,786,844` bytes
     - SHA-256: `244e574ab26055912f020af8201e28ff3f9dc10085a9e8e0e5b5b4a8d575612d`
   - Place the patched ROM under `SGP/` (ignored by Git), for example:
     `SGP/Sacred Gold Plus 1.3.6 EN.nds`
3. **VitaSDK Toolchain:** Same prerequisites as [`DETAILS.md`](../DETAILS.md):
   - [VitaSDK](https://vitasdk.org/) (`arm-vita-eabi-gcc`/`g++`, `vita.toolchain.cmake`, `vita-make-fself`, `vita-pack-vpk`)
   - VitaSDK `SDL2` (`opengles2`) and [`vitaGL`](https://github.com/Rinnegatamante/vitaGL)
   - Host tools: `cmake >= 3.20`, `ninja`, `python3`
4. **LiveArea Artwork (Optional):**
   - Supply custom Sacred Gold Plus artwork under `vita/sce_sys_sgp/`:
     - `vita/sce_sys_sgp/icon0.png`
     - `vita/sce_sys_sgp/livearea/contents/bg.png`
     - `vita/sce_sys_sgp/livearea/contents/startup.png`
   - If these PNGs are omitted, `CMakeLists.txt` automatically falls back to your local HeartGold artwork in `vita/sce_sys/`.

---

## Quick Build (Recommended)

Run the standalone builder script from the repository root:

```sh
export VITASDK=/path/to/vitasdk
export PATH="$VITASDK/bin:$PATH"

# Basic build (auto-generates layouts/sgp-en.json, recompiles Track A ASM, builds & verifies VPK):
bash tools/build_vita_sgp.sh --rom "SGP/Sacred Gold Plus 1.3.6 EN.nds" --regen

# Optional: pass your vanilla HeartGold USA (IPKE) ROM for exact byte-diff layout precision:
bash tools/build_vita_sgp.sh \
  --rom "SGP/Sacred Gold Plus 1.3.6 EN.nds" \
  --base-rom "ROM/Pokemon - HeartGold Version (USA).nds" \
  --regen
```

The verified VPK is written to:
```text
vpk/Pokemon-SacredGoldPlus-EN-444MHz-sgp-1.3.6.vpk
```

Optional environment variables:
- `VITA_CPU_MHZ=333` — build a `333 MHz` VPK instead of `444 MHz`.
- `VITA_RELEASE_VERSION=sgp-1.3.6` — customize the version string in logs and the output VPK filename.

---

## Manual Step-by-Step Build

If you prefer running each stage individually:

```sh
# 1. Generate the Sacred Gold Plus EN layout JSON (addresses, code ranges & SHA-1 hashes only)
python3 tools/make_sgp_layout.py \
  --rom "SGP/Sacred Gold Plus 1.3.6 EN.nds" \
  --base-rom "ROM/Pokemon - HeartGold Version (USA).nds" \
  --out layouts/sgp-en.json

# 2. Generate ARM9 section tables, binary images, and apps_table.cpp
python3 tools/recomp.py melonDS/src gen_sgp_en \
  --rom "SGP/Sacred Gold Plus 1.3.6 EN.nds" \
  --layout layouts/sgp-en.json --tables-only
python3 tools/apps.py --layout layouts/sgp-en.json gen_sgp_en

# 3. Generate Track A direct ARMv7-A native assembly chunks
python3 tools/recomp_arm7.py melonDS/src gen_vita_arm7_sgp_en \
  --rom "SGP/Sacred Gold Plus 1.3.6 EN.nds" \
  --layout layouts/sgp-en.json \
  --apps-table gen_sgp_en/apps_table.cpp

# 4. Configure and build the standalone PS Vita VPK (Title ID: PKMNSGP01)
cmake -B build-vita-sgp-en -GNinja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DVITA_GAME=SGP -DVITA_LANG=EN -DVITA_CPU_MHZ=444 \
  -DSSR_VITA_ARM7_ASM=ON \
  -DSSR_GENERATED_DIR="$PWD/gen_sgp_en" \
  -DSSR_ARM7_DIR="$PWD/gen_vita_arm7_sgp_en"
ninja -C build-vita-sgp-en -j"$(nproc)" pokesgp_vita.vpk
```

---

## Installing on PS Vita

1. Ensure `libshacccg.suprx` and [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) are installed on your PS Vita.
2. Copy `vpk/Pokemon-SacredGoldPlus-EN-*.vpk` to `ux0:downloads/` and install via **VitaShell**.
3. Copy your patched Sacred Gold Plus EN `.nds` ROM to the Vita:
   - `ux0:data/PKMNSGP/sacredgoldplus.nds` *(or `ux0:data/PKMNSGP/roms/sacredgoldplus.nds`)*
4. Saves, settings, cheats, and logs are stored independently under `ux0:data/PKMNSGP/`:
   - Save: `ux0:data/PKMNSGP/saves/sacredgoldplus.sav`
   - Cheats: `ux0:data/PKMNSGP/cheats/IPKE.txt` *(use only Sacred Gold Plus current-revision cheats)*
   - Log: `ux0:data/PKMNSGP/game.log`

> **Save safety:** Never copy a Sacred Gold Plus `.sav` into vanilla HeartGold (`ux0:data/PKMNHG/`) or save over it with an older ROM — follow Sacred Gold Plus's backup & cold-restart update procedure when upgrading between `1.3.x` releases.

---

## Updating for Future Sacred Gold Plus `1.3.x` Releases

Whenever Sacred Gold Plus publishes a new `1.3.x` update, its ARM9 and/or overlay code changes. Rebuild cleanly with `--regen`:

```sh
bash tools/build_vita_sgp.sh --rom "SGP/Sacred Gold Plus 1.3.X EN.nds" --regen
```

Reinstall the freshly built `.vpk` and replace `ux0:data/PKMNSGP/sacredgoldplus.nds` (keeping your existing `ux0:data/PKMNSGP/saves/sacredgoldplus.sav` after backing it up).

---

## Current Scope & Notes

- **Language:** This standalone target currently supports the **English (`EN`) native core** (which is also shared by Sacred Gold Plus's `FR`/`ES`/`DE` builds, though `EN` is the primary tested layout). The Italian (`IT`) Sacred Gold Plus build uses a separate native binary core and would require its own `layouts/sgp-it.json` generation pass.
- **Hardware testing checklist:** When first testing a freshly built VPK on physical PS Vita hardware, verify:
  - Title screen, Continue, and overworld 60 FPS (`game.log` frame times & `0` audio underruns),
  - Fairy-type battle matchups and Companion Fairy type/move display,
  - **Plus Options**, **Guide**, **Portable Box**, and **EV/IV Summary** screens (use `L1` / `Select` or hold `R1` if you need to glance at the opposite DS screen during dual-screen Plus menus),
  - In-game **SAVE → exit → cold reboot → Continue** roundtrip with extra Bag items and Plus settings preserved.
