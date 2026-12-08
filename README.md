# Pokémon HeartGold & SoulSilver: PS Vita Port

Native-speed single-screen **16:9 widescreen (`960×544`)** PlayStation Vita port of **Pokémon HeartGold** (`PKMNHG001`) and **Pokémon SoulSilver** (`PKMNSS001`), powered by static AOT ARMv5→ARMv7-A recompilation, native ARM7 HLE, and hardware-accelerated **`vitaGL` (SGX543MP4+)** 3D rendering across all 4 Vita CPU cores.

<a href="https://www.buymeacoffee.com/arfatnaik0" target="_blank">
  <img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" style="height: 45px !important;width: 162px !important;">
</a> <br><br>

| Widescreen 3D Overworld (`vitaGL`) | Single-Screen 16:9 Battle |
| :---: | :---: |
| ![HeartGold Overworld](images/HeartGold-1.png) | ![HeartGold Battle](images/HeartGold-3.png) |
| **Single-Screen Menu & PlayStation Prompts** | **SoulSilver 3D Title Screen** |
| ![HeartGold Menu](images/HeartGold-2.png) | ![SoulSilver Title](images/SoulSilver-1.png) |

## Features

- Dedicated PS Vita LiveArea builds for **Pokémon HeartGold (`PKMNHG001`)** and **Pokémon SoulSilver (`PKMNSS001`)**.
- **Multi-Language Single-VPK Support (`EN` / `ES` / `FR`):** Auto-detect launcher inspects your ROM header at boot and loads the matching English, Spanish, or French binary automatically (only one language binary is loaded into RAM at a time).
- Single-screen **`960×544` (16:9 widescreen)** rendering with a direct raw-to-`vitaGL` hardware 3D pipeline (overworld, title screen, intro, battles, bag), hardware 2D-over-3D alpha blending (Ilex Forest canopy, fog, gyms), single-pass widened battle strips, and smart HUD overlays.
- Static AOT ARMv7-A game execution (**~99.8% native ARM9**, zero runtime JIT/interpreter) paired with 100% native ARM7 HLE and Nitro Sound playback (`444 MHz` default, optional `333 MHz` build).
- Full **4-core PS Vita threading** with **CapUnlocker Core 3** support for parallel 3D geometry, widescreen scene lists, 2D PPU scanlines, and async battle widening.
- Dynamic in-memory **PlayStation button prompts** (`×`, `○`, `△`, `□`) across Menus, Battles, **Pokédex**, and **Pokégear Town Map** — overlaid at runtime without modifying your `.nds` ROM on disk.
- **`96 MB` demand-paged ROM cache** (`64 KB` pages with speculative read-ahead) to eliminate mid-gameplay SD card stutters.
- Independent saves, config, and logs stored in `ux0:data/PKMNHG/` and `ux0:data/PKMNSS/`.

## Supported Languages

Both **HeartGold** and **SoulSilver** single-VPK builds automatically detect your ROM's language from its 4-byte NDS header game code:

| Language | HeartGold Game Code | SoulSilver Game Code | Status |
| :--- | :---: | :---: | :--- |
| **English (EN)** | `IPKE` | `IPGE` | Supported |
| **Spanish (ES)** | `IPKS` | `IPGS` | Supported *(Experimental in `v0.9.5`)* |
| **French (FR)** | `IPKF` | `IPGF` | Supported *(Experimental in `v0.9.5`)* |

## Controls

- **D-Pad / Left Stick:** Move, navigate menus.
- **Cross (`×`) / Circle (`○`):** DS **A** / **B**.
- **Triangle (`△`) / Square (`□`):** DS **X** / **Y** (`□` also toggles Running Shoes in the X-Menu).
- **Start:** DS **Start**.
- **Select + Start:** Open the Pause Menu (Save States, Cheats, Playback, Controls & Settings).
- **L1 + R1:** Toggle experimental Fast-Forward.
- **L1 / Select:** Toggle collapsible bottom-screen drawer.
- **R1 (Hold):** Hold bottom-screen touch view.
- **Front Touchscreen:** Direct DS touchscreen input (`960×544` → `256×192`).

## How to Install

> This is a data-free repository and contains no Nintendo DS ROMs, NitroSDK binaries, LiveArea artwork, saves, or compiled binaries.

- Install `libshacccg.suprx`, if you don't have it already, by following [this guide](https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx).
- Install [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) *(recommended to unlock Core 3 for parallel 2D/3D workers)*.
- Download the latest `.vpk` (`Pokemon-HeartGold-*.vpk` and/or `Pokemon-SoulSilver-*.vpk`) from [GitHub Releases](https://github.com/Arfatnaik0/CLN-Pokemon-HGSS-PSvita/releases) — or build locally from source by following [DETAILS.md](DETAILS.md) — and install it via **VitaShell**.
- Copy your legal EN, ES, or FR `.nds` ROM onto your PS Vita (no ROMs are included in the `.vpk` or repository):
  - **HeartGold:** `ux0:data/PKMNHG/roms/` (or `ux0:data/PKMNHG/heartgold.nds`)
  - **SoulSilver:** `ux0:data/PKMNSS/roms/` (or `ux0:data/PKMNSS/soulsilver.nds`)

For technical architecture, native-vs-emulated breakdown, measured Vita benchmarks, full build steps, repository structure, and licensing details, see [DETAILS.md](DETAILS.md).

## Credits

- [`mamesj/pokemon-fulldex`](https://github.com/mamesj/pokemon-fulldex) — Direct upstream single-screen frontend, layout engine, `BattleWide`/`GpuCompositor`, and `melonDS` integration.
- [`ClickingMaster/ssrecomp`](https://github.com/ClickingMaster/ssrecomp) — Original ARM9 static recompiler and widescreen 3D engine.
- [`Grarak/DSVita`](https://github.com/Grarak/DSVita) — ARM7 HLE subsystems, Nitro Sound driver, and ARMv7 NEON 3D matrix/vertex math.
- [`melonDS-emu/melonDS`](https://github.com/melonDS-emu/melonDS) — Core Nintendo DS peripheral runtime (PPU, 3D GX, SPU, DMA, RTC, SPI, FreeBIOS).
- [`lidor30/pokedaisy`](https://github.com/lidor30/pokedaisy) — Companion ROM readers, text decoders, and PS Vita Gen 4 porting insights.
- [`pret/pokeheartgold`](https://github.com/pret/pokeheartgold) & [`ctrl-cheeb-del/pokeheartgold`](https://github.com/ctrl-cheeb-del/pokeheartgold) — Pokémon HeartGold/SoulSilver decompilation and symbol maps.
- [`HctrRB/pokeemerald-vita-3ds`](https://github.com/HctrRB/pokeemerald-vita-3ds) & [`arcanite24/pokeplatinum-portable`](https://github.com/arcanite24/pokeplatinum-portable) — PS Vita threading/`vitaGL` guidelines and Gen 4 `NitroSDK` references.
- [VitaSDK](https://vitasdk.org/), [vitaGL](https://github.com/Rinnegatamante/vitaGL), and [SDL2](https://www.libsdl.org/).

Distributed under the **GNU General Public License v3.0 (GPLv3)** — see [LICENSE](LICENSE), [NOTICE](NOTICE), and [CREDITS_REPOS.md](CREDITS_REPOS.md).
