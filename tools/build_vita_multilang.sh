#!/usr/bin/env bash
# Build multi-language PS Vita .self binaries and single-VPK-per-game packages
# for Pokemon HeartGold (PKMNHG001, EN/DE/FR/ES), SoulSilver (PKMNSS001, EN/DE/FR/ES),
# and Platinum (PKMNPT001, EN/DE/FR/ES/IT).
set -euo pipefail

export VITASDK="${VITASDK:-$HOME/vitasdk}"
export PATH="$VITASDK/bin:$PATH"

VERSION="${VITA_RELEASE_VERSION:-v1.0.0}"
VITA_SFO_VER="${VITA_SFO_VER:-01.00}"
JOBS="${JOBS:-$(nproc)}"
MAX_PARALLEL="${MAX_PARALLEL:-4}"
REGEN=0
RECONFIGURE=0
ONLY=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --regen) REGEN=1; RECONFIGURE=1; shift ;;
    --reconfigure) RECONFIGURE=1; shift ;;
    --serial) MAX_PARALLEL=1; shift ;;
    --parallel)
      if [[ $# -lt 2 ]]; then echo "ERROR: --parallel requires a number" >&2; exit 1; fi
      MAX_PARALLEL="$2"; shift 2 ;;
    --only)
      if [[ $# -lt 2 ]]; then echo "ERROR: --only requires a target" >&2; exit 1; fi
      ONLY="$2"; shift 2 ;;
    *) echo "Usage: $0 [--regen] [--reconfigure] [--serial] [--parallel N] [--only HG|SS|PT|HG_EN|...|launchers]" >&2; exit 1 ;;
  esac
done

CCACHE_ARGS=()
if command -v ccache >/dev/null 2>&1; then
  CCACHE_ARGS=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi

build_lang_self() {
  local game="$1"      # HG, SS, or PT
  local lang="$2"      # EN, ES, FR, DE, IT
  local rom="$3"
  local layout="$4"
  local main_shift="$5"
  local field_shift="$6"
  local bss_shift="${7:-$field_shift}"
  local early_shift="${8:-0}"

  local gl="${game,,}"
  local ll="${lang,,}"
  local gen_dir="gen_${gl}_${ll}"
  local arm7_dir="gen_vita_arm7_${gl}_${ll}"
  local build_dir="build-vita-${gl}-${ll}"

  # Reuse existing default dirs for HG/SS EN to avoid redundant codegen
  if [[ "$game" == "HG" && "$lang" == "EN" ]]; then
    gen_dir="gen"
    arm7_dir="gen_vita_arm7"
    build_dir="build-vita-hg"
  elif [[ "$game" == "SS" && "$lang" == "EN" ]]; then
    gen_dir="gen_ss"
    arm7_dir="gen_vita_arm7_ss"
    build_dir="build-vita-ss"
  fi

  echo "============================================================"
  echo "[multilang] Building ${game}_${lang} (main=${main_shift}, field=${field_shift}, bss=${bss_shift}, early=${early_shift})"
  echo "============================================================"

  if [[ ! -f "${rom}" ]]; then
    echo "ERROR: Missing ROM '${rom}' for ${game}_${lang}!" >&2
    exit 1
  fi
  if [[ ! -f "${layout}" ]]; then
    echo "ERROR: Missing layout '${layout}' for ${game}_${lang}!" >&2
    exit 1
  fi

  if [[ "${REGEN}" -eq 1 || ! -f "${gen_dir}/rc_images.S" || ! -f "${gen_dir}/sources.cmake" ]]; then
    echo "[multilang] Running recomp.py --tables-only -> ${gen_dir}"
    python3 tools/recomp.py melonDS/src "${gen_dir}" --rom "${rom}" --layout "${layout}" --tables-only
  fi

  if [[ "${REGEN}" -eq 1 || ! -f "${gen_dir}/apps_table.cpp" ]]; then
    echo "[multilang] Running apps.py -> ${gen_dir}/apps_table.cpp"
    python3 tools/apps.py --layout "${layout}" "${gen_dir}"
  fi

  if [[ "${REGEN}" -eq 1 || ! -f "${arm7_dir}/sources_arm7.cmake" ]]; then
    echo "[multilang] Running recomp_arm7.py -> ${arm7_dir}"
    python3 tools/recomp_arm7.py melonDS/src "${arm7_dir}" \
      --rom "${rom}" \
      --layout "${layout}" \
      --apps-table "${gen_dir}/apps_table.cpp" \
      --main-shift="${main_shift}" \
      --field-shift="${field_shift}"
  fi

  if [[ "${REGEN}" -eq 1 ]]; then
    rm -f "${build_dir}"/libgamecode_*.a
  fi

  local need_config="${RECONFIGURE}"
  if [[ ! -f "${build_dir}/build.ninja" || CMakeLists.txt -nt "${build_dir}/build.ninja" ]]; then
    need_config=1
  elif ! grep -qx "VITA_RELEASE_VERSION:STRING=${VERSION}" "${build_dir}/CMakeCache.txt" 2>/dev/null ||
       ! grep -qx "VITA_MAIN_SHIFT:STRING=${main_shift}" "${build_dir}/CMakeCache.txt" 2>/dev/null ||
       ! grep -qx "VITA_FIELD_SHIFT:STRING=${field_shift}" "${build_dir}/CMakeCache.txt" 2>/dev/null ||
       ! grep -qx "VITA_BSS_SHIFT:STRING=${bss_shift}" "${build_dir}/CMakeCache.txt" 2>/dev/null ||
       ! grep -qx "VITA_EARLY_SHIFT:STRING=${early_shift}" "${build_dir}/CMakeCache.txt" 2>/dev/null; then
    need_config=1
  fi
  if [[ "${need_config}" -eq 1 ]]; then
    cmake -B "${build_dir}" -GNinja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
      "${CCACHE_ARGS[@]}" \
      -DVITA_GAME="${game}" \
      -DVITA_LANG="${lang}" \
      -DVITA_MAIN_SHIFT="${main_shift}" \
      -DVITA_FIELD_SHIFT="${field_shift}" \
      -DVITA_BSS_SHIFT="${bss_shift}" \
      -DVITA_EARLY_SHIFT="${early_shift}" \
      -DVITA_RELEASE_VERSION="${VERSION}" \
      -DVITA_BUILD_SELF_ONLY=ON \
      -DSSR_GENERATED_DIR="${PWD}/${gen_dir}" \
      -DSSR_ARM7_DIR="${PWD}/${arm7_dir}"
  fi

  ninja -C "${build_dir}" -j"${JOBS}" eboot.bin

  local elf="${build_dir}/pokeheartgold_vita"
  if [[ "$game" == "SS" ]]; then
    elf="${build_dir}/pokesoulsilver_vita"
  elif [[ "$game" == "PT" ]]; then
    elf="${build_dir}/pokeplatinum_vita"
  fi

  arm-vita-eabi-size "${elf}"
  local dec_bytes
  dec_bytes=$(arm-vita-eabi-size "${elf}" | awk 'NR==2 {print $4}')
  if [[ "${dec_bytes}" -ge $((120 * 1024 * 1024)) ]]; then
    echo "ERROR: ${game}_${lang} ELF static footprint ${dec_bytes} bytes >= 120 MB!" >&2
    exit 1
  fi

  local veneers
  veneers=$(arm-vita-eabi-nm "${elf}" | grep __veneer | grep -E "rc_asm|rc_s[0-9]|rc_vita|rc_hle|rc_dr|rc_dw|rc_ldm|rc_stm|rc_chain" | wc -l || true)
  echo "[multilang] ${game}_${lang}: dec=${dec_bytes}B HOT_VENEERS=${veneers}"
  if [[ "${veneers}" -ne 0 ]]; then
    echo "ERROR: HOT_VENEERS=${veneers} for ${game}_${lang}!" >&2
    exit 1
  fi

  local btag
  btag=$(strings "${elf}" | grep -m1 "vita-perf-pass-47 (${VERSION} lang=%s)" || true)
  if [[ -z "${btag}" ]]; then
    echo "ERROR: Missing expected build tag 'vita-perf-pass-47 (${VERSION} lang=%s)' in ${elf}!" >&2
    exit 1
  fi
}

build_launcher() {
  local game="$1" # HG, SS, or PT
  local gl="${game,,}"
  mkdir -p build-vita-launcher
  # -Wl,-q and -Wl,-z,nocopyreloc are MANDATORY for vita-elf-create to emit PT_SCE_RELA relocations!
  arm-vita-eabi-gcc -O2 -Wall -Wextra \
    -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard \
    -Wl,-q -Wl,-z,nocopyreloc -Wl,--defsym=__sce_headroom=0x10000 \
    "-DVITA_GAME_${game}=1" "-DVITA_RELEASE_VERSION_STR=\"${VERSION}\"" vita/vita_launcher.c \
    -o "build-vita-launcher/launcher_${gl}.elf" \
    -lSceAppMgr_stub -lSceAppUtil_stub -lSceDisplay_stub -lSceCtrl_stub -lSceTouch_stub -lSceSysmem_stub

  local rel_cnt
  rel_cnt=$(arm-vita-eabi-readelf -r "build-vita-launcher/launcher_${gl}.elf" | grep -c "R_ARM_" || true)
  echo "[multilang] launcher_${gl}.elf R_ARM_* relocations=${rel_cnt}"
  if [[ "${rel_cnt}" -le 500 ]]; then
    echo "ERROR: launcher_${gl}.elf has too few relocations (${rel_cnt}); missing -Wl,-q!" >&2
    exit 1
  fi

  vita-elf-create "build-vita-launcher/launcher_${gl}.elf" "build-vita-launcher/launcher_${gl}.velf"
  vita-make-fself -c "build-vita-launcher/launcher_${gl}.velf" "build-vita-launcher/eboot_${gl}.bin"

  python3 - "build-vita-launcher/eboot_${gl}.bin" << 'PYEOF'
import struct, sys
p = sys.argv[1]
data = open(p, "rb").read()
hdr_len, elf_fsz, self_fsz, unk, self_off, appinfo_off, elf_off, phdr_off, shdr_off, secinfo_off, scever_off, ctrlinfo_off, ctrlinfo_sz = struct.unpack_from("<13Q", data, 0x10)
authid, vendor_id, self_type, app_ver, pad = struct.unpack_from("<QIIQQ", data, appinfo_off)
e_type, _, _, _, _, _, _, _, _, e_phnum = struct.unpack_from("<HHIIIIIHHH", data, elf_off + 16)
rela_sz = 0
for i in range(e_phnum):
    p_type, _, _, _, p_fsz, _, _, _ = struct.unpack_from("<8I", data, phdr_off + i * 32)
    if p_type == 0x60000000:
        rela_sz = p_fsz
print(f"[multilang] {p}: authid={authid:#018x} e_type={e_type:#x} PT_SCE_RELA={rela_sz:#x} size={len(data)}B")
assert authid == 0x2f00000000000001, f"Unexpected authid {authid:#x}"
assert e_type == 0xfe04, f"Unexpected e_type {e_type:#x}"
assert rela_sz > 0x2000, f"PT_SCE_RELA too small ({rela_sz:#x}); relocations missing!"
PYEOF
}

package_vpk() {
  local game="$1" # HG, SS, or PT
  local gl="${game,,}"
  local titleid appname scesys vpk_out
  if [[ "$game" == "HG" ]]; then
    titleid="PKMNHG001"
    appname="Pokemon HeartGold"
    scesys="vita/sce_sys"
    vpk_out="vpk/Pokemon-HeartGold-${VERSION}.vpk"
  elif [[ "$game" == "PT" ]]; then
    titleid="PKMNPT001"
    appname="Pokemon Platinum"
    scesys="vita/sce_sys_pt"
    vpk_out="vpk/Pokemon-Platinum-${VERSION}.vpk"
  else
    titleid="PKMNSS001"
    appname="Pokemon SoulSilver"
    scesys="vita/sce_sys_ss"
    vpk_out="vpk/Pokemon-SoulSilver-${VERSION}.vpk"
  fi

  local sfo="build-vita-launcher/param_${gl}.sfo"
  vita-mksfoex -s TITLE_ID="${titleid}" -s APP_VER="${VITA_SFO_VER}" -d ATTRIBUTE2=12 "${appname}" "${sfo}"

  # Generate sleek, minimal 200x60 RGBA LiveArea pill button ("LANGUAGES"), a 2x2 transparent
  # touch-target image (hit.png), and composite the un-squashed 320x184 startup.png logo cleanly
  # onto bg.png at bottom-right so ad1 frame6+frame7 act as an invisible full-logo Play button.
  local lang_png="build-vita-launcher/lang_${gl}.png"
  local bg_png="build-vita-launcher/bg_${gl}.png"
  local hit_png="build-vita-launcher/hit.png"
  python3 - "${game}" "${lang_png}" "${scesys}/livearea/contents/bg.png" "${scesys}/livearea/contents/startup.png" "${bg_png}" "${hit_png}" << 'PYEOF'
import sys
from PIL import Image, ImageDraw, ImageFont

game, out_path, src_bg, src_logo, out_bg, out_hit = sys.argv[1:7]
# Render at 2x resolution then downsample with LANCZOS for crisp anti-aliased capsule & typography
S = 2
W, H = 200 * S, 60 * S
img = Image.new("RGBA", (W, H), (0, 0, 0, 0))
draw = ImageDraw.Draw(img)

# 14px left/bottom transparent padding so the capsule floats cleanly at bottom-left
x0, y0, x1, y1 = 14 * S, 6 * S, 186 * S, 48 * S
rad = (y1 - y0) // 2

# Soft drop shadow
draw.rounded_rectangle([x0, y0 + 3 * S, x1, y1 + 3 * S], radius=rad, fill=(0, 0, 0, 110))

# Translucent dark glass capsule matching HG warm obsidian / SS deep ocean / PT Giratina crimson-platinum
bg_fill = (24, 18, 12, 205) if game == "HG" else ((24, 12, 18, 210) if game == "PT" else (12, 20, 34, 205))
rim = (232, 186, 84, 235) if game == "HG" else ((228, 92, 108, 240) if game == "PT" else (190, 214, 238, 235))
inner_hi = (255, 240, 195, 55) if game == "HG" else ((255, 190, 205, 65) if game == "PT" else (220, 238, 255, 55))

draw.rounded_rectangle([x0, y0, x1, y1], radius=rad, fill=bg_fill, outline=rim, width=2 * S)
draw.rounded_rectangle([x0 + 2 * S, y0 + 2 * S, x1 - 2 * S, y1 - 2 * S], radius=rad - 2 * S, outline=inner_hi, width=1 * S)

def load_font(sz):
    for p in (
        "frontend/fonts/Nunito-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    ):
        try:
            return ImageFont.truetype(p, sz)
        except Exception:
            pass
    return ImageFont.load_default()

font = load_font(18 * S)
text = "LANGUAGES"
tb = draw.textbbox((0, 0), text, font=font)
tw, th = tb[2] - tb[0], tb[3] - tb[1]
tx = (x0 + x1 - tw) // 2 - tb[0]
ty = (y0 + y1 - th) // 2 - tb[1]
draw.text((tx, ty + S), text, fill=(0, 0, 0, 140), font=font)
draw.text((tx, ty), text, fill=(252, 248, 240, 255), font=font)

out = img.resize((W // S, H // S), Image.LANCZOS)
out.save(out_path, format="PNG", optimize=True)

# Composite startup.png (320x184) onto bg.png (840x500) at 100% native aspect ratio at bottom-right.
bg = Image.open(src_bg).convert("RGBA")
logo = Image.open(src_logo).convert("RGBA")
lx = bg.width - logo.width - 12
ly = bg.height - logo.height - 10
bg.alpha_composite(logo, (lx, ly))
# Quantize cleanly to 256-color palette PNG (matches Sony LiveArea bg.png spec & keeps file compact).
bg.convert("RGB").quantize(colors=256, method=Image.Quantize.MEDIANCUT).save(out_bg, format="PNG", optimize=True)

# 2x2 fully transparent PNG for invisible frame6/frame7 click hitboxes.
Image.new("RGBA", (2, 2), (0, 0, 0, 0)).save(out_hit, format="PNG")
PYEOF

  mkdir -p vpk
  rm -f "${vpk_out}"

  local self_args=()
  local req_selfs=()
  if [[ "$game" == "PT" ]]; then
    for ll in en de fr es it; do
      self_args+=(-a "build-vita-pt-${ll}/eboot.bin=pt_${ll}.self")
      req_selfs+=("pt_${ll}.self")
    done
  else
    self_args+=(
      -a "build-vita-${gl}/eboot.bin=${gl}_en.self"
      -a "build-vita-${gl}-de/eboot.bin=${gl}_de.self"
      -a "build-vita-${gl}-es/eboot.bin=${gl}_es.self"
      -a "build-vita-${gl}-fr/eboot.bin=${gl}_fr.self"
    )
    req_selfs+=("${gl}_en.self" "${gl}_de.self" "${gl}_es.self" "${gl}_fr.self")
  fi

  vita-pack-vpk \
    -s "${sfo}" \
    -b "build-vita-launcher/eboot_${gl}.bin" \
    "${self_args[@]}" \
    -a "LICENSE=LICENSE" \
    -a "NOTICE=NOTICE" \
    -a "CREDITS_REPOS.md=CREDITS_REPOS.md" \
    -a "frontend/thirdparty/rcheevos/LICENSE=licenses/rcheevos.txt" \
    -a "frontend/LICENSE-Nunito.txt=licenses/Nunito.txt" \
    -a "LICENSE-Noto.txt=licenses/Noto.txt" \
    -a "frontend/fonts/FONT-LICENSES.txt=licenses/fonts.txt" \
    -a "docs/DejaVu-font-copyright.txt=licenses/DejaVu.txt" \
    -a "docs/FreeBIOS-license.txt=licenses/FreeBIOS.txt" \
    -a "docs/xxHash-license.txt=licenses/xxHash.txt" \
    -a "docs/stb-license.txt=licenses/stb.txt" \
    -a "docs/SDL2-license.txt=licenses/SDL2.txt" \
    -a "melonDS/src/fatfs/LICENSE.txt=licenses/FatFs.txt" \
    -a "melonDS/src/blip-buf/license.txt=licenses/blip-buf.txt" \
    -a "melonDS/src/teakra/LICENSE=licenses/teakra.txt" \
    -a "melonDS/src/tiny-AES-c/unlicense.txt=licenses/tiny-AES-c.txt" \
    -a "melonDS/src/net/libslirp/COPYRIGHT=licenses/libslirp.txt" \
    -a "frontend/pokedaisy/NOTICE=licenses/PokeDaisy.txt" \
    -a "${scesys}/icon0.png=sce_sys/icon0.png" \
    -a "${bg_png}=sce_sys/livearea/contents/bg.png" \
    -a "${scesys}/livearea/contents/startup.png=sce_sys/livearea/contents/startup.png" \
    -a "${lang_png}=sce_sys/livearea/contents/lang.png" \
    -a "${hit_png}=sce_sys/livearea/contents/hit.png" \
    -a "${scesys}/livearea/contents/template_multilang.xml=sce_sys/livearea/contents/template.xml" \
    "${vpk_out}"

  unzip -tq "${vpk_out}"
  local vpk_entries
  vpk_entries=$(unzip -Z1 "${vpk_out}")
  for req in \
    eboot.bin \
    "${req_selfs[@]}" \
    sce_sys/param.sfo \
    sce_sys/icon0.png \
    sce_sys/livearea/contents/bg.png \
    sce_sys/livearea/contents/startup.png \
    sce_sys/livearea/contents/lang.png \
    sce_sys/livearea/contents/hit.png \
    sce_sys/livearea/contents/template.xml \
    LICENSE NOTICE CREDITS_REPOS.md; do
    if ! grep -qx "${req}" <<< "${vpk_entries}"; then
      echo "ERROR: ${vpk_out} missing required entry: ${req}" >&2
      exit 1
    fi
  done
  ls -lh "${vpk_out}"
}

want_target() {
  local key="$1"
  [[ -z "${ONLY}" || "${ONLY}" == "${key}" || "${ONLY}" == "${key%%_*}" ]]
}

find_rom_for_code() {
  local dir="$1"
  local want="$2"
  local want_rev="${3:-}"
  python3 - "$dir" "$want" "$want_rev" << 'PYEOF'
import os, sys
d, want, want_rev = sys.argv[1], sys.argv[2].encode("ascii"), sys.argv[3]
fallback = None
if os.path.isdir(d):
    for name in sorted(os.listdir(d)):
        if not name.lower().endswith(".nds"):
            continue
        p = os.path.join(d, name)
        if not os.path.isfile(p):
            continue
        with open(p, "rb") as f:
            hdr = f.read(0x20)
        if len(hdr) >= 0x10 and hdr[0x0C:0x10] == want:
            if want_rev:
                if len(hdr) >= 0x1F and hdr[0x1E] == int(want_rev):
                    print(p)
                    sys.exit(0)
                if fallback is None:
                    fallback = p
            else:
                print(p)
                sys.exit(0)
if fallback is not None:
    print(fallback)
    sys.exit(0)
print(os.path.join(d, f"missing_{want.decode('ascii')}.nds"))
PYEOF
}

# 1. Build language .self binaries (runs up to MAX_PARALLEL targets concurrently to saturate multi-core CPUs)
# Format: GAME|LANG|ROM|LAYOUT|MAIN_SHIFT|FIELD_SHIFT|BSS_SHIFT|EARLY_SHIFT
SELF_TARGETS=(
  "HG|EN|$(find_rom_for_code ROM IPKE)|layouts/heartgold-eu.json|0|0|0|0"
  "HG|DE|$(find_rom_for_code ROM IPKD)|layouts/heartgold-de.json|0|-32|-32|0"
  "HG|ES|$(find_rom_for_code ROM IPKS)|layouts/heartgold-es.json|-8|32|32|0"
  "HG|FR|$(find_rom_for_code ROM IPKF)|layouts/heartgold-fr.json|0|32|32|0"
  "SS|EN|$(find_rom_for_code ROM IPGE)|layouts/soulsilver-us.json|0|0|0|0"
  "SS|DE|$(find_rom_for_code ROM IPGD)|layouts/soulsilver-de.json|0|-32|-32|0"
  "SS|ES|$(find_rom_for_code ROM IPGS)|layouts/soulsilver-es.json|0|64|64|0"
  "SS|FR|$(find_rom_for_code ROM IPGF)|layouts/soulsilver-fr.json|0|32|32|0"
  "PT|EN|$(find_rom_for_code Platinum CPUE 1)|layouts/platinum-us.json|0|0|0|0"
  "PT|DE|$(find_rom_for_code Platinum CPUD)|layouts/platinum-de.json|164|444|416|112"
  "PT|FR|$(find_rom_for_code Platinum CPUF)|layouts/platinum-fr.json|164|488|480|112"
  "PT|ES|$(find_rom_for_code Platinum CPUS)|layouts/platinum-es.json|164|520|512|112"
  "PT|IT|$(find_rom_for_code Platinum CPUI)|layouts/platinum-it.json|164|368|352|112"
)

ACTIVE_SPECS=()
for spec in "${SELF_TARGETS[@]}"; do
  IFS='|' read -r g l _ _ _ _ _ _ <<< "${spec}"
  if want_target "${g}_${l}"; then
    ACTIVE_SPECS+=("${spec}")
  fi
done

if [[ "${#ACTIVE_SPECS[@]}" -gt 0 ]]; then
  # Divide ninja -j across concurrent language builds so memory stays well within 16 GB RAM.
  CONC="${MAX_PARALLEL}"
  if [[ "${CONC}" -gt "${#ACTIVE_SPECS[@]}" ]]; then CONC="${#ACTIVE_SPECS[@]}"; fi
  if [[ "${CONC}" -lt 1 ]]; then CONC=1; fi
  PER_JOB=$(( (JOBS + CONC - 1) / CONC ))
  if [[ "${PER_JOB}" -lt 2 ]]; then PER_JOB=2; fi

  if [[ "${CONC}" -eq 1 ]]; then
    for spec in "${ACTIVE_SPECS[@]}"; do
      IFS='|' read -r g l r lay ms fs bs es <<< "${spec}"
      build_lang_self "${g}" "${l}" "${r}" "${lay}" "${ms}" "${fs}" "${bs}" "${es}"
    done
  else
    echo "[multilang] Building ${#ACTIVE_SPECS[@]} language targets in parallel (concurrency=${CONC}, ninja -j${PER_JOB} each)"
    mkdir -p build-vita-launcher/logs
    PIDS=()
    LABELS=()
    FAIL=0
    reap_one() {
      local pid="${PIDS[0]}"
      local lbl="${LABELS[0]}"
      PIDS=("${PIDS[@]:1}")
      LABELS=("${LABELS[@]:1}")
      if wait "${pid}"; then
        echo "[multilang] <- finished ${lbl}"
        grep -E "^\[multilang\] (HG|SS|PT)_" "build-vita-launcher/logs/${lbl}.log" || true
      else
        echo "ERROR: ${lbl} failed! Last 40 lines of log:" >&2
        tail -n 40 "build-vita-launcher/logs/${lbl}.log" >&2
        FAIL=1
      fi
    }
    for spec in "${ACTIVE_SPECS[@]}"; do
      while [[ "${#PIDS[@]}" -ge "${CONC}" ]]; do
        reap_one
      done
      IFS='|' read -r g l r lay ms fs bs es <<< "${spec}"
      log="build-vita-launcher/logs/${g}_${l}.log"
      echo "[multilang] -> started ${g}_${l} (log: ${log})"
      ( JOBS="${PER_JOB}" build_lang_self "${g}" "${l}" "${r}" "${lay}" "${ms}" "${fs}" "${bs}" "${es}" ) > "${log}" 2>&1 &
      PIDS+=("$!")
      LABELS+=("${g}_${l}")
    done
    while [[ "${#PIDS[@]}" -gt 0 ]]; do
      reap_one
    done
    if [[ "${FAIL}" -ne 0 ]]; then exit 1; fi
  fi
fi

# 2. Build launchers
if [[ -z "${ONLY}" || "${ONLY}" == "HG" || "${ONLY}" == "launchers" ]]; then build_launcher HG; fi
if [[ -z "${ONLY}" || "${ONLY}" == "SS" || "${ONLY}" == "launchers" ]]; then build_launcher SS; fi
if [[ -z "${ONLY}" || "${ONLY}" == "PT" || "${ONLY}" == "launchers" ]]; then build_launcher PT; fi

# 3. Package multi-language VPKs
if [[ -z "${ONLY}" || "${ONLY}" == "HG" || "${ONLY}" == "launchers" ]]; then package_vpk HG; fi
if [[ -z "${ONLY}" || "${ONLY}" == "SS" || "${ONLY}" == "launchers" ]]; then package_vpk SS; fi
if [[ -z "${ONLY}" || "${ONLY}" == "PT" || "${ONLY}" == "launchers" ]]; then package_vpk PT; fi

echo "[multilang] DONE!"
ls -lh vpk/Pokemon-*-"${VERSION}".vpk 2>/dev/null || true
sha256sum vpk/Pokemon-*-"${VERSION}".vpk 2>/dev/null || true
