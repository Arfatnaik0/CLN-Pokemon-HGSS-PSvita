#!/usr/bin/env bash
# Build multi-language (EN/ES/FR) PS Vita .self binaries and single-VPK-per-game packages
# for Pokemon HeartGold (PKMNHG001) and Pokemon SoulSilver (PKMNSS001).
set -euo pipefail

export VITASDK="${VITASDK:-/home/arfat00/vitasdk}"
export PATH="$VITASDK/bin:$PATH"

VERSION="${VITA_RELEASE_VERSION:-v0.9.5}"
VITA_SFO_VER="${VITA_SFO_VER:-00.95}"
JOBS="${JOBS:-$(nproc)}"
REGEN=0
if [[ "${1:-}" == "--regen" ]]; then
  REGEN=1
fi

build_lang_self() {
  local game="$1"      # HG or SS
  local lang="$2"      # EN, ES, FR
  local rom="$3"
  local layout="$4"
  local main_shift="$5"
  local field_shift="$6"

  local gl="${game,,}"
  local ll="${lang,,}"
  local gen_dir="gen_${gl}_${ll}"
  local arm7_dir="gen_vita_arm7_${gl}_${ll}"
  local build_dir="build-vita-${gl}-${ll}"

  # Reuse existing default dirs for EN to avoid redundant codegen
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
  echo "[multilang] Building ${game}_${lang} (main_shift=${main_shift}, field_shift=${field_shift})"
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
      --main-shift "${main_shift}" \
      --field-shift "${field_shift}"
  fi

  if [[ "${REGEN}" -eq 1 ]]; then
    rm -f "${build_dir}"/libgamecode_*.a
  fi

  cmake -B "${build_dir}" -GNinja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DVITA_GAME="${game}" \
    -DVITA_LANG="${lang}" \
    -DVITA_MAIN_SHIFT="${main_shift}" \
    -DVITA_FIELD_SHIFT="${field_shift}" \
    -DVITA_BSS_SHIFT="${field_shift}" \
    -DVITA_BUILD_SELF_ONLY=ON \
    -DSSR_GENERATED_DIR="${PWD}/${gen_dir}" \
    -DSSR_ARM7_DIR="${PWD}/${arm7_dir}"

  ninja -C "${build_dir}" -j"${JOBS}" eboot.bin

  local elf="${build_dir}/pokeheartgold_vita"
  if [[ "$game" == "SS" ]]; then
    elf="${build_dir}/pokesoulsilver_vita"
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
  btag=$(strings "${elf}" | grep -m1 "vita-perf-pass-40 (${VERSION} lang=%s)" || true)
  if [[ -z "${btag}" ]]; then
    echo "ERROR: Missing expected build tag 'vita-perf-pass-40 (${VERSION} lang=%s)' in ${elf}!" >&2
    exit 1
  fi
}

build_launcher() {
  local game="$1" # HG or SS
  local gl="${game,,}"
  mkdir -p build-vita-launcher
  # -Wl,-q and -Wl,-z,nocopyreloc are MANDATORY for vita-elf-create to emit PT_SCE_RELA relocations!
  arm-vita-eabi-gcc -O2 -Wall -Wextra \
    -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard \
    -Wl,-q -Wl,-z,nocopyreloc -Wl,--defsym=__sce_headroom=0x10000 \
    "-DVITA_GAME_${game}=1" vita/vita_launcher.c \
    -o "build-vita-launcher/launcher_${gl}.elf" -lSceAppMgr_stub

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
  local game="$1" # HG or SS
  local gl="${game,,}"
  local titleid appname scesys vpk_out
  if [[ "$game" == "HG" ]]; then
    titleid="PKMNHG001"
    appname="Pokemon HeartGold"
    scesys="vita/sce_sys"
    vpk_out="vpk/Pokemon-HeartGold-${VERSION}.vpk"
  else
    titleid="PKMNSS001"
    appname="Pokemon SoulSilver"
    scesys="vita/sce_sys_ss"
    vpk_out="vpk/Pokemon-SoulSilver-${VERSION}.vpk"
  fi

  local sfo="build-vita-launcher/param_${gl}.sfo"
  vita-mksfoex -s TITLE_ID="${titleid}" -s APP_VER="${VITA_SFO_VER}" -d ATTRIBUTE2=12 "${appname}" "${sfo}"

  mkdir -p vpk
  rm -f "${vpk_out}"

  vita-pack-vpk \
    -s "${sfo}" \
    -b "build-vita-launcher/eboot_${gl}.bin" \
    -a "build-vita-${gl}/eboot.bin=${gl}_en.self" \
    -a "build-vita-${gl}-es/eboot.bin=${gl}_es.self" \
    -a "build-vita-${gl}-fr/eboot.bin=${gl}_fr.self" \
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
    -a "${scesys}/livearea/contents/bg.png=sce_sys/livearea/contents/bg.png" \
    -a "${scesys}/livearea/contents/startup.png=sce_sys/livearea/contents/startup.png" \
    -a "${scesys}/livearea/contents/template.xml=sce_sys/livearea/contents/template.xml" \
    "${vpk_out}"

  unzip -tq "${vpk_out}"
  for req in \
    eboot.bin \
    "${gl}_en.self" \
    "${gl}_es.self" \
    "${gl}_fr.self" \
    sce_sys/param.sfo \
    sce_sys/icon0.png \
    sce_sys/livearea/contents/bg.png \
    sce_sys/livearea/contents/startup.png \
    sce_sys/livearea/contents/template.xml \
    LICENSE NOTICE CREDITS_REPOS.md; do
    if ! unzip -Z1 "${vpk_out}" | grep -qx "${req}"; then
      echo "ERROR: ${vpk_out} missing required entry: ${req}" >&2
      exit 1
    fi
  done
  ls -lh "${vpk_out}"
}

# 1. Build all 6 language .self binaries
build_lang_self HG EN "ROM/Pokemon - HeartGold Version (Europe).nds"                        layouts/heartgold-eu.json    0   0
build_lang_self HG ES "ROM/4832 - Pokemon - Edicion Oro HeartGold (Spain) [b].nds"          layouts/heartgold-es.json   -8  32
build_lang_self HG FR "ROM/Pokemon - Version Or HeartGold (France).nds"                     layouts/heartgold-fr.json    0  32

build_lang_self SS EN "ROM/Pokemon - SoulSilver Version (Europe).nds"                       layouts/soulsilver-us.json   0   0
build_lang_self SS ES "ROM/4833 - Pokemon - Edicion Plata SoulSilver (Spain).nds"           layouts/soulsilver-es.json   0  64
build_lang_self SS FR "ROM/Pokemon - Version Argent SoulSilver (France).nds"                layouts/soulsilver-fr.json   0  32

# 2. Build both launchers
build_launcher HG
build_launcher SS

# 3. Package both multi-language VPKs
package_vpk HG
package_vpk SS

echo "[multilang] DONE!"
sha256sum "vpk/Pokemon-HeartGold-${VERSION}.vpk" "vpk/Pokemon-SoulSilver-${VERSION}.vpk"
