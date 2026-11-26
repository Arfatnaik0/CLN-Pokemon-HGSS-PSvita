# Pokémon HeartGold & SoulSilver: PS Vita Single-Screen Widescreen Port

A native-speed PlayStation Vita port (`PKMNHGSS1`) of **Pokémon HeartGold** (primary target: Europe `.nds`) and **SoulSilver** rendered in **single-screen 16:9 widescreen (`960×544`)** using **Track A static AOT ARMv5→ARMv7-A recompilation**, **ARM7 High-Level Emulation (HLE)**, and hardware-accelerated **`vitaGL` (SGX543MP4+)** 3D rendering across all 4 Vita CPU cores (`444 MHz ARM / 222 MHz GPU / 166 MHz XBAR`, with `333 MHz` build support).

<a href="https://www.buymeacoffee.com/arfatnaik0" target="_blank">
  <img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" style="height: 45px !important;width: 162px !important;">
</a>

> **Data-free repository:** Contains no Nintendo DS ROMs, NitroSDK binaries, pre-generated ROM translation units (`gen/`, `gen_vita_arm7/`), LiveArea artwork, saves, or compiled ELFs/VPKs. You must supply your own legally dumped Pokémon HeartGold / SoulSilver `.nds` ROM and generate/build locally with VitaSDK.

---

## How Native Is This Port?

Unlike a pure C decompilation build (such as `pokeemerald` on Vita), this project is a **static Ahead-of-Time (AOT) ARM9-to-ARMv7 native recompiler paired with a hybrid `melonDS` peripheral runtime**:

| Subsystem | Native vs. Emulated Breakdown | Implementation Details |
| :--- | :---: | :--- |
| **ARM9 Main CPU (Game Logic)** | **~99.80% Native ARMv7-A AOT** | All `1,685,113` guest ARM9 instructions (`122` sections, `25,120` chunks) are statically compiled ahead of time by `tools/recomp_arm7.py` into native Cortex-A9 `.arm` assembly (`gen_vita_arm7/`) with direct register allocation (`r0–r7`), live `APSR` flags, 5-cycle inline MainRAM fastmem, and pure-ASM SDK/kernel HLEs (`OS_IrqHandler`, `MI_CpuCopy/Fill`, `DMA3`, `SWP`, `NNS_G3dGeBufferData_N`). Only **~0.20%** of rare edge instructions call C++ runtime fallbacks (**0%** runtime JIT/interpreter in gameplay). |
| **ARM7 Sub-CPU & Sound Driver** | **100% Native C++ HLE** | `ARM7.Execute()` is completely eliminated. All ARM7 subsystems (NVRAM, RTC, Touchscreen, PowerManager, Cart Save IPC, Mic, Wireless stub, and Nitro `SDAT`/`SSEQ` sound playback) run as native C++ HLE adapted from [`Grarak/DSVita`](https://github.com/Grarak/DSVita) (`melonDS/src/ARM7HLE.{h,cpp}`). |
| **3D Graphics (Overworld / Title / Intro)** | **100% Native SGX543MP4+ GPU** | Overworld, Title Screen, and Intro Movie 3D scenes render directly to the `960×544` PS Vita backbuffer via **`vitaGL` (OpenGL ES 2.0)** (`GPU3D_WideGpu_VitaGL.{h,cpp}`), while Core 1 executes GX geometry asynchronously (`AsyncGeomState`). Battles and unsupported 3D screens use a multi-core ARM NEON `SoftRenderer`. |
| **2D PPU, Widescreen UI & Audio** | **100% Native C++ / ARM NEON** | Single-screen 16:9 compositing (`BattleWide`, `GpuCompositor`, `Merged`), 2D scanline rendering (`GPU2D_Soft.cpp`), callback-driven SDL2 SPU mixing (`vita_audio_queue.h`), `sceCtrl`/`sceTouch` input, and `96 MB` 4-way LRU ROM demand paging run natively on Cortex-A9 + NEON. |
| **DS Hardware Registers & Bus** | **Hybrid Peripheral Model (`melonDS`)** | Nintendo DS MMIO registers, DMA timing, GXFIFO state, PPU registers, SPI/Flash, and RTC hardware interfaces are modeled in C++ by `melonDS/src/` rather than rewritten into native Vita engine APIs. |

In short: **zero runtime CPU interpretation or JIT**, **~99.8% native ARMv7-A game execution**, **100% native ARM7 HLE**, and **hardware `vitaGL` 3D** on top of a lightweight `melonDS` DS hardware peripheral layer.

---

## Measured Performance (PS Vita @ `444 MHz`)

- **Title Screen & Indoors:** Locked **60.0 FPS** (`~16.68–16.72 ms` frame interval).
- **Overworld (`ws=1` Widescreen `vitaGL`):** **~58.6–59.5 FPS** (`16.71–17.12 ms` median, multiple zero-drop windows).
- **Battles (Single-Pass `BattleWide` + NEON):** **~58.4–59.5 FPS** steady median (`16.80–17.11 ms`).

---

## Features & Controls

- **Single-Screen 16:9 Widescreen (`960×544`):** Removes the dual-screen DS split by rendering widescreen 3D overworld (`GPU3D_Wide` + `vitaGL`), single-pass widened battles (`BattleWide`), and smart HUD overlays (`layouts/heartgold-eu.json`).
- **In-Memory PlayStation Button Prompts:** Dynamically overlays `×`, `○`, `△`, `□` glyphs into DS font/NARC tables in memory (`frontend/vita_button_prompts.h`) without modifying your `.nds` file on disk.
- **4-Core Vita Threading & CapUnlocker Core 3:** Pins `ARM9` (Core 0), `3D geom` / `wide lists` / `SoftRenderer` (Core 1), `UI / vitaGL / Audio` (Core 2), and `2D PPU / 3D strip worker` (Core 3 via `0x80000` CapUnlocker).
- **`96 MB` Demand-Paged ROM Cache:** Uses OS-reserved `sceKernelAllocMemBlock` (`96/64/32/16 MB` fallback) with 4-way LRU `64 KB` pages and speculative read-ahead, reducing steady-state SD/cartridge reads to `0/frame`.
- **Storage & Non-Blocking Diagnostics:** Saves (`ux0:data/PKMNHGSS/saves/*.sav` via dirty-range background writer), config (`settings.cfg`), and async ring-buffered frame logs (`ux0:data/PKMNHGSS/game.log`).

| PS Vita Input | Action |
| :--- | :--- |
| D-Pad / Left Stick | Move, navigate menus |
| Cross (`×`) / Circle (`○`) | DS **A** / **B** |
| Triangle (`△`) / Square (`□`) | DS **X** / **Y** |
| Start | DS **Start** |
| L1 / Select | Toggle collapsible bottom-screen drawer |
| R1 (Hold) | Hold bottom-screen touch view |
| Front Touchscreen | Direct DS touchscreen input (`960×544` → `256×192`) |

---

## Technical Architecture

- **Track A Direct AOT ARMv7-A Recompiler (`tools/recomp_arm7.py`, `runtime/rc_arm7_rt.S`):** Emits `.arm` Cortex-A9 assembly into `gen_vita_arm7/` with backward flag liveness, dedicated register mapping (`r0–r7` = Guest `R0–R7`, `r8` = `RcLeft`, `r9` = `ARMv5*`, `r10` = `MainRAM`), direct chunk chaining (`HOT_VENEERS=0`), and pure-ASM fast paths for IRQs, DMA3, `SWP/SWPB`, and `MI_Cpu*`.
- **Multi-Core Async `GPU3D` + `vitaGL` (`melonDS/src/GPU3D.cpp`, `GPU3D_WideGpu_VitaGL.{h,cpp}`):** Core 0 pushes GX commands into a lock-free 64K-entry SPSC ring buffer consumed by Core 1 (`AsyncGeomState`), while Core 2 renders batched widescreen geometry on SGX543MP4+ using a 512B dirty-tracked texture atlas and `vita/vita_sdl_gles2_fix.c` (`--wrap=GLES2_GetShader`).
- **Multi-Core 2D PPU & Battle Widener (`melonDS/src/GPU2D_Soft.cpp`, `frontend/battlewide.h`):** 16-slot HBlank palette/OAM snapshot rings prevent Core 0 HBlank stalls; NEON `SameBlocks` and 8px tile-span decoders accelerate battle side-strips.

---

## Building Locally

### Prerequisites

1. **ROM:** A legally dumped **Pokémon HeartGold (Europe)** (primary target) or **Pokémon SoulSilver (USA)** `.nds` ROM placed in `./ROM/`.
2. **Toolchain & Libraries:**
   - [VitaSDK](https://vitasdk.org/) (`arm-vita-eabi-gcc`/`g++`, `vita.toolchain.cmake`, `vita-make-fself`, `vita-pack-vpk`).
   - VitaSDK `SDL2` (`opengles2` enabled) and [`vitaGL`](https://github.com/Rinnegatamante/vitaGL).
   - Host tools: `cmake >= 3.20`, `ninja`, `python3`.

### Build & Install Steps

1. **Generate ARM9 C++ tables & binary section images (`gen/`):**
   ```sh
   python3 tools/recomp.py melonDS/src gen \
     --rom "ROM/Pokemon - HeartGold Version (Europe).nds" \
     --layout layouts/heartgold-eu.json
   ```

2. **Generate Track A native ARMv7-A assembly chunks (`gen_vita_arm7/`):**
   ```sh
   python3 tools/recomp_arm7.py melonDS/src gen_vita_arm7 \
     --rom "ROM/Pokemon - HeartGold Version (Europe).nds" \
     --layout layouts/heartgold-eu.json
   ```

3. **Provide LiveArea assets** in `vita/sce_sys/` (`icon0.png`, `livearea/contents/bg.png`, `livearea/contents/startup.png`).

4. **Configure and build the PS Vita `.vpk`:**
   ```sh
   export VITASDK=/path/to/vitasdk
   export PATH="$VITASDK/bin:$PATH"

   cmake -B build-vita -GNinja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
     -DVITA_CPU_MHZ=444 -DSSR_VITA_ARM7_ASM=ON
   ninja -C build-vita -j"$(nproc)"
   ```

5. **Install on PS Vita:**
   - Copy `build-vita/pokeheartgold_vita.vpk` to `ux0:downloads/` and install via **VitaShell**.
   - Copy your legal `.nds` ROM to `ux0:data/PKMNHGSS/heartgold.nds` (or `ux0:data/PKMNHGSS/roms/`).

---

## Repository Structure

```text
.
├── README.md                        # Overview, native breakdown, controls, build guide
├── CMakeLists.txt                   # VitaSDK build (Track A ASM default ON, ATTRIBUTE2=12)
├── CREDITS_REPOS.md                 # Detailed open-source repository attributions
├── LICENSE / NOTICE                 # GPLv3 & upstream attribution notices
├── layouts/                         # Single-screen 16:9 UI & overlay layout definitions
├── tools/
│   ├── recomp.py / recomp_inline.py # ARM9 analyzer, HLE/loop matcher, table/C++ emitter
│   └── recomp_arm7.py               # Track A direct ARMv5->ARMv7-A .S generator
├── runtime/
│   ├── rc_arm7_rt.S                 # Track A ARMv7 dispatch, fastmem, LDM/STM, SWP, ASM HLEs
│   ├── rc_vita_fast.S               # C++ recomp v2 register-preserving fastmem stubs
│   └── recomp_*.{h,cpp}             # Dispatcher, MMIO/Math fast paths, C++ HLE fallbacks
├── melonDS/src/
│   ├── ARM7HLE.{h,cpp}              # DSVita-derived ARM7 HLE & Nitro Sound driver
│   ├── GPU3D_WideGpu_VitaGL.{h,cpp} # SGX543MP4+ vitaGL GLES2 widescreen 3D backend
│   ├── GPU3D_Wide.{h,cpp}           # Widescreen polygon capture & Core 1 async list builder
│   ├── GPU2D_Soft.cpp / GPU3D*.cpp  # Multi-core NEON 2D PPU & SoftRenderer
│   └── NDS.cpp / DMA.cpp / RTC.cpp / SPU.cpp
├── frontend/
│   ├── main.cpp                     # SDL2 opengles2 loop, scene switching & overlay cache
│   ├── battlewide.h / gpucompose.h / merged.h
│   ├── vita_button_prompts.h        # In-memory PS Vita button glyph ROM overlay
│   └── vita_audio_queue.h / vita_emuthread.h
└── vita/
    ├── vita_main.cpp                # 112 MB heap, 444 MHz clocks, 96 MB ROM cache, async log
    ├── vita_threads.cpp             # Core 0-3 pinning & CapUnlocker Core 3 probe
    ├── vita_input.cpp               # sceCtrl gamepad & sceTouch front touch mapping
    ├── vita_sdl_gles2_fix.c         # SDL2 GLES2 shader workaround & splash suppression
    └── sce_sys/template.xml         # LiveArea XML descriptor
```

---

## Legal & Credits

- **Disclaimer:** Unofficial fan/research port for education and preservation. Pokémon, Pokémon HeartGold, Pokémon SoulSilver, Nintendo DS, and all related trademarks and assets belong to Nintendo, Creatures Inc., and GAME FREAK inc. **No copyrighted ROMs, game assets, built-in cheat databases, or compiled binaries are distributed in this repository.**
- **License:** Distributed under the **GNU General Public License v3.0 (GPLv3)** (see [LICENSE](LICENSE), [NOTICE](NOTICE), and [CREDITS_REPOS.md](CREDITS_REPOS.md)). A `.vpk` built via `CMakeLists.txt` includes these documents and third-party notices in `licenses/`. Individual bundled components retain their own license terms; see [NOTICE](NOTICE).

### Open-Source Credits & Acknowledgements

- **[`mamesj/pokemon-fulldex`](https://github.com/mamesj/pokemon-fulldex)** (`GPLv3`) — **Direct upstream codebase foundation** (FullDex single-screen frontend, multi-screen layout engine, companion ROM readers, `BattleWide`/`GpuCompositor`, and `melonDS` GPU/widescreen integration).
- **[`ClickingMaster/ssrecomp`](https://github.com/ClickingMaster/ssrecomp)** & **`ClickingMaster/pokeheartgold-single-screen`** (`GPLv3`) — **Original upstream ARM9 static recompiler and single-screen widescreen engine** (`tools/recomp*.py`, `runtime/`, `layouts/`, `GPU3D_Wide*`) upon which FullDex and this port are built.
- **[`Grarak/DSVita`](https://github.com/Grarak/DSVita)** (`GPLv3`) — Adapted the **ARM7 High-Level Emulation (HLE)** subsystems and **Nitro Sound Driver** (`melonDS/src/ARM7HLE.{h,cpp}`), plus **ARMv7 NEON** 4×4 fixed-point (4.12) matrix/vertex multiplication in `melonDS/src/GPU3D.cpp`.
- **[`melonDS-emu/melonDS`](https://github.com/melonDS-emu/melonDS)** (`GPLv3`) — Core Nintendo DS peripheral runtime (`melonDS/src/`: PPU, 3D GX engine, SPU mixer, Cartridge/Save I/O, RTC, SPI, FreeBIOS, and scheduler).
- **[`lidor30/pokedaisy`](https://github.com/lidor30/pokedaisy)** (`GPLv3`) — Companion readers and text decoders adapted into `frontend/companion_*.h` (commit `52f959770de4085bacfda16e6d77be7e91134bc4`) and PS Vita Gen 4 porting insights.
- **[`pret/pokeheartgold`](https://github.com/pret/pokeheartgold)** & **[`ctrl-cheeb-del/pokeheartgold`](https://github.com/ctrl-cheeb-del/pokeheartgold)** — Complete Pokémon HeartGold/SoulSilver C decompilation and symbol maps referenced to build overlay layouts and analyze transitions.
- **[`HctrRB/pokeemerald-vita-3ds`](https://github.com/HctrRB/pokeemerald-vita-3ds)** (`MIT`) — Referenced for PS Vita multi-core thread pinning (`vita/vita_threads.cpp`), `vitaGL`/`sceGxm` GPU texture upload & frame-pacing guidelines, hardware clock locking, and `ux0:data/` logging patterns.
- **[`arcanite24/pokeplatinum-portable`](https://github.com/arcanite24/pokeplatinum-portable)** — Referenced for Gen 4 `NitroSDK`/`NitroSystem` symbol inventory and asset/format documentation.
- **[VitaSDK](https://vitasdk.org/)**, **[vitaGL](https://github.com/Rinnegatamante/vitaGL)**, and **[SDL2](https://www.libsdl.org/)** — PS Vita toolchain, hardware OpenGL ES 2.0 implementation, and platform/audio layer.
