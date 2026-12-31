# Pokémon HeartGold & SoulSilver: PS Vita Port — Technical & Build Details

This document contains the full technical architecture, native-vs-emulated breakdown, measured PS Vita performance notes, local build instructions, repository layout, and legal/licensing details for the **Pokémon HeartGold (`PKMNHG001`)** and **Pokémon SoulSilver (`PKMNSS001`)** PS Vita single-screen widescreen ports.

> **Data-free repository:** Contains no Nintendo DS ROMs, NitroSDK binaries, pre-generated ROM translation units (`gen/`, `gen_ss/`, `gen_vita_arm7/`, `gen_vita_arm7_ss/`), LiveArea artwork, saves, or compiled ELFs/VPKs. You must supply your own legally dumped Pokémon HeartGold / SoulSilver `.nds` ROM and generate/build locally with VitaSDK.

---

## How Native Is This Port?

Unlike a pure C decompilation build (such as `pokeemerald` on Vita), this project is a **static Ahead-of-Time (AOT) ARM9-to-ARMv7-A native recompiler paired with a hybrid `melonDS` peripheral runtime**:

| Subsystem | Native vs. Emulated Breakdown | Implementation Details |
| :--- | :---: | :--- |
| **ARM9 Main CPU (Game Logic)** | **~99.80% Native ARMv7-A AOT** | All `1,685,113` guest ARM9 instructions (`122` sections, `25,120` chunks) are statically compiled ahead of time by `tools/recomp_arm7.py` into native Cortex-A9 `.arm` assembly (`gen_vita_arm7/` & `gen_vita_arm7_ss/`) with dedicated register allocation (`r0–r7`), live `APSR` flags, 5-cycle inline MainRAM fastmem, 4-way 128 KB indirect-branch cache, Thumb leaf inlining, and pure-ASM SDK/kernel HLEs (`OS_IrqHandler`, `BIOS_IrqHandler`, `MI_CpuCopy/Fill`, `MIi_DmaSetParams`, `DMA3`, `GXi_DmaCopy32Async_ISR`, `SWP`, `NNS_G3dGeBufferData_N`, `uldiv`/`ulmod`, `s32_div`/`u32_div`, `CalcMonChecksum`, `CryptMonData`, `LCRNG_Next`). Only **~0.20%** of rare edge instructions call C++ runtime fallbacks (**0%** runtime JIT/interpreter in gameplay). |
| **ARM7 Sub-CPU & Sound Driver** | **100% Native C++ HLE** | `ARM7.Execute()` is completely eliminated. All ARM7 subsystems (NVRAM, RTC, Touchscreen, PowerManager, Cart Save IPC, Mic, Wireless stub, and Nitro `SDAT`/`SSEQ` sound playback) run as native C++ HLE adapted from [`Grarak/DSVita`](https://github.com/Grarak/DSVita) (`melonDS/src/ARM7HLE.{h,cpp}`). |
| **3D Graphics (Overworld / Title / Intro / Battles / Bag)** | **100% Native SGX543MP4+ GPU** | Overworld, Title Screen, Intro Movie, Battle, and Bag 3D scenes render directly to the `960×544` PS Vita backbuffer via **`vitaGL` (OpenGL ES 2.0)** (`GPU3D_WideGpu_VitaGL.{h,cpp}`), while Core 1 executes GX geometry asynchronously (`AsyncGeomState`) and Core 3 prepares widescreen scene lists (`WideLists`). Rare unsupported 3D fallback screens use a multi-core ARM NEON `SoftRenderer`. |
| **2D PPU, Widescreen UI & Audio** | **100% Native C++ / ARM NEON** | Single-screen 16:9 compositing (`BattleWide`, `GpuCompositor`, `Merged`), 2D scanline rendering (`GPU2D_Soft.cpp`), callback-driven SDL2 SPU mixing (`vita_audio_queue.h`), `sceCtrl`/`sceTouch` input, and `96 MB` 4-way LRU ROM demand paging run natively on Cortex-A9 + NEON. |
| **DS Hardware Registers & Bus** | **Hybrid Peripheral Model (`melonDS`)** | Nintendo DS MMIO registers, DMA timing, GXFIFO state, PPU registers, SPI/Flash, and RTC hardware interfaces are modeled in C++ by `melonDS/src/` rather than rewritten into native Vita engine APIs. |

In short: **zero runtime CPU interpretation or JIT**, **~99.8% native ARMv7-A game execution**, **100% native ARM7 HLE**, and **hardware `vitaGL` 3D** on top of a lightweight `melonDS` DS hardware peripheral layer.

---

## Measured Performance (PS Vita @ `444 MHz`)

Measured on physical PS Vita hardware (`444 MHz ARM / 222 MHz BUS / 222 MHz GPU / 166 MHz XBAR`, CapUnlocker Core 3 enabled, `0` audio underruns):

- **Title Screen, Intro & Indoors:** Locked **60.0 FPS** (`~16.68–16.72 ms` frame interval, `0` drops).
- **Overworld (`ws=1` Direct Raw-to-`vitaGL`):** **~59.8 FPS** locked (`16.71–16.72 ms`, `0/120` drops in New Bark Town, routes, Goldenrod City, and steady Ilex Forest at `60.1 FPS` with hardware 2D-over-3D canopy blending).
- **Battles (Single & Double — `vitaGL` 3D + `BattleWide` + NEON):** **~58–60 FPS** (`16.71–17.4 ms`, 19+ consecutive double-battle windows at `59.8 FPS` locked, `0` audio underruns), with `BattleWide` side-strip rendering offloaded asynchronously off Core 2.

---

## Technical Architecture

- **Track A Direct AOT ARMv7-A Recompiler (`tools/recomp_arm7.py`, `runtime/rc_arm7_rt.S`):** Emits `.arm` Cortex-A9 assembly into `gen_vita_arm7/` (HeartGold) and `gen_vita_arm7_ss/` (SoulSilver) with backward flag liveness, dedicated register mapping (`r0–r7` = Guest `R0–R7`, `r8` = `RcLeft`, `r9` = `ARMv5*`, `r10` = `MainRAM`), 4-way 128 KB indirect-branch cache, direct overlay chaining (`HOT_VENEERS=0`), address-independent signature HLE matching, Thumb leaf-function inlining, and pure-ASM fast paths for IRQs, DMA3, `DISPSTAT`/`VCOUNT`, `SWP/SWPB`, and `MI_Cpu*`.
- **4-Core PS Vita Threading & CapUnlocker Core 3 (`vita/vita_threads.cpp`):**
  - **Core 0 (`USER_0`):** `ARM9` emulation thread (`NDS::RunFrame`, ARM7 HLE, DMA, 2D register latch, GXFIFO SPSC producer).
  - **Core 1 (`USER_1`):** Asynchronous `GPU3D` GX geometry worker (`AsyncGeomState`), async `BattleWide` renderer, and `SoftRenderer` primary fallback.
  - **Core 2 (`USER_2`):** Main UI thread (`BattleWide` join, `GpuCompositor`, `VitaGLWide::RenderScene`, VSync-native 2-slot `ahead` presentation, callback audio queue, watchdog).
  - **Core 3 (`SYSTEM`, via CapUnlocker `0x80000`):** 2D Engine A/B PPU scanline workers (with 64-slot HBlank snapshot rings and register-sequence dirty-skip), `WideLists` builder, `SPU` async mixer, and `SoftRenderer` strip worker.
- **Hardware `vitaGL` 3D & Single-Screen UI (`melonDS/src/GPU3D_WideGpu_VitaGL.{h,cpp}`, `frontend/gpucompose.h`, `frontend/battlewide.h`, `frontend/merged.h`):** Renders batched widescreen 3D geometry directly on SGX543MP4+ using a 6-slot LRU scene ring and a 512 B dirty-tracked texture atlas, paired with `vita/vita_sdl_gles2_fix.c` (`--wrap=GLES2_GetShader`), multi-band NEON layered foreground overlays, NEON battle frame memoization, and in-memory PlayStation button prompts (`frontend/vita_button_prompts.h`).
- **`96 MB` Demand-Paged ROM Cache & Storage (`vita/vita_main.cpp`):** Uses `112 MB` Newlib heap plus an OS-reserved `sceKernelAllocMemBlock` (`96/64/32/16 MB` fallback) 4-way LRU ROM cache (`64 KB` pages + async speculative read-ahead) reducing steady-state SD reads to `0/frame`, with a non-blocking dirty-range background save writer and async ring-buffered `game.log` writer under `ux0:data/PKMNHG/` and `ux0:data/PKMNSS/`.

---

## Building Locally

### Prerequisites

1. **ROMs:** Legally dumped **Pokémon HeartGold (Europe)** and/or **Pokémon SoulSilver (Europe)** `.nds` ROMs placed in `./ROM/`:
   - `ROM/Pokemon - HeartGold Version (Europe).nds`
   - `ROM/Pokemon - SoulSilver Version (Europe).nds`
2. **Toolchain & Libraries:**
   - [VitaSDK](https://vitasdk.org/) (`arm-vita-eabi-gcc`/`g++`, `vita.toolchain.cmake`, `vita-make-fself`, `vita-pack-vpk`).
   - VitaSDK `SDL2` (`opengles2` enabled) and [`vitaGL`](https://github.com/Rinnegatamante/vitaGL).
   - Host tools: `cmake >= 3.20`, `ninja`, `python3`.
3. **LiveArea Assets (User-Supplied):**
   - HeartGold: `vita/sce_sys/hg/` (`icon0.png`, `livearea/contents/bg.png`, `livearea/contents/startup.png`) — or fallback `vita/sce_sys/`.
   - SoulSilver: `vita/sce_sys/ss/` (`icon0.png`, `livearea/contents/bg.png`, `livearea/contents/startup.png`).

### Quick Dual-Version Build (Recommended)

Builds, verifies (`< 120 MB` static footprint, `HOT_VENEERS=0`, VPK CRC + license payload check), and stages both **HeartGold (`PKMNHG001`)** and **SoulSilver (`PKMNSS001`)** `.vpk` packages into `./vpk/`:

```sh
export VITASDK=/path/to/vitasdk
export PATH="$VITASDK/bin:$PATH"

bash tools/build_vita_both.sh --regen
```

*(Pass `VITA_CPU_MHZ=333` in the environment to build `333 MHz` packages instead of the default `444 MHz`.)*

### Manual Single-Game Build

1. **Generate ARM9 tables & Track A native ARMv7-A assembly chunks** (example for HeartGold; swap paths and `layouts/soulsilver-us.json` / `gen_ss` / `gen_vita_arm7_ss` for SoulSilver):
   ```sh
   python3 tools/apps.py --layout layouts/heartgold-eu.json gen
   python3 tools/recomp.py --tables-only --rom "ROM/Pokemon - HeartGold Version (Europe).nds" \
     --layout layouts/heartgold-eu.json melonDS/src gen
   python3 tools/recomp_arm7.py melonDS/src gen_vita_arm7 \
     --rom "ROM/Pokemon - HeartGold Version (Europe).nds" \
     --layout layouts/heartgold-eu.json --apps-table gen/apps_table.cpp
   ```

2. **Configure and build the PS Vita `.vpk`** (`-DVITA_GAME=HG` or `-DVITA_GAME=SS`):
   ```sh
   export VITASDK=/path/to/vitasdk
   export PATH="$VITASDK/bin:$PATH"

   cmake -B build-vita-hg -GNinja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
     -DVITA_GAME=HG -DVITA_CPU_MHZ=444 -DSSR_VITA_ARM7_ASM=ON
   ninja -C build-vita-hg -j"$(nproc)"
   ```

3. **Install on PS Vita:**
   - Ensure `libshacccg.suprx` is installed and install [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) for Core 3 unlocking.
   - Copy the resulting `.vpk` (`vpk/Pokemon-HeartGold-444MHz-*.vpk` / `vpk/Pokemon-SoulSilver-444MHz-*.vpk`) to `ux0:downloads/` and install via **VitaShell**.
   - Place your legal `.nds` ROM on the Vita:
     - **HeartGold (`PKMNHG001`):** `ux0:data/PKMNHG/heartgold.nds` (or `ux0:data/PKMNHG/roms/heartgold.nds`)
     - **SoulSilver (`PKMNSS001`):** `ux0:data/PKMNSS/soulsilver.nds` (or `ux0:data/PKMNSS/roms/soulsilver.nds`)
   - Saves, config, and logs are stored in `ux0:data/PKMNHG/` (HeartGold) and `ux0:data/PKMNSS/` (SoulSilver).

### Optional: Standalone Sacred Gold Plus (EN) Build

To build a separate, self-contained PS Vita `.vpk` (`PKMNSGP01`, `ux0:data/PKMNSGP/`) for **Pokémon Sacred Gold Plus (EN)** locally from source (not bundled in official releases), see [`docs/SACRED_GOLD_PLUS.md`](docs/SACRED_GOLD_PLUS.md).

---

## Repository Structure

```text
.
├── README.md                        # Concise overview, screenshots, controls & quick install
├── DETAILS.md                       # Technical architecture, benchmarks & full build guide
├── CMakeLists.txt                   # VitaSDK build (VITA_GAME=HG|SS, Track A ASM, ATTRIBUTE2=12)
├── CREDITS_REPOS.md                 # Detailed open-source repository attributions
├── LICENSE / NOTICE                 # GPLv3 & upstream attribution notices
├── images/                          # README gameplay & LiveArea screenshots
├── layouts/                         # Single-screen 16:9 UI & overlay layout definitions
├── tools/
│   ├── build_vita_both.sh           # End-to-end dual HeartGold + SoulSilver codegen & VPK builder
│   ├── recomp.py / recomp_inline.py # ARM9 analyzer, HLE/loop matcher, table/C++ emitter
│   └── recomp_arm7.py               # Track A direct ARMv5->ARMv7-A .S generator
├── runtime/
│   ├── rc_arm7_rt.S                 # Track A ARMv7 dispatch, fastmem, 4-way cache, ASM HLEs
│   ├── rc_vita_fast.S               # C++ recomp v2 register-preserving fastmem stubs
│   └── recomp_*.{h,cpp}             # Dispatcher, MMIO/Math fast paths, C++ HLE fallbacks
├── melonDS/src/
│   ├── ARM7HLE.{h,cpp}              # DSVita-derived ARM7 HLE & Nitro Sound driver
│   ├── GPU3D_WideGpu_VitaGL.{h,cpp} # SGX543MP4+ vitaGL GLES2 widescreen 3D backend
│   ├── GPU3D_Wide.{h,cpp}           # Widescreen polygon capture & Core 3 async list builder
│   ├── GPU2D_Soft.cpp / GPU3D*.cpp  # Multi-core NEON 2D PPU, AsyncGeom & SoftRenderer
│   └── NDS.cpp / DMA.cpp / RTC.cpp / SPU.cpp
├── frontend/
│   ├── main.cpp                     # SDL2 opengles2 loop, 2-slot ahead queue & scene switching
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

## Legal & Open-Source Credits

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
