#!/usr/bin/env bash
# Build multi-language (EN/ES/FR) PS Vita .self binaries and single-VPK-per-game packages
# for Pokemon HeartGold (PKMNHG001) and Pokemon SoulSilver (PKMNSS001).
set -euo pipefail

export VITASDK="${VITASDK:-/home/arfat00/vitasdk}"
export PATH="$VITASDK/bin:$PATH"

VERSION="${VITA_RELEASE_VERSION:-v0.9.3}"
VITA_SFO_VER="${VITA_SFO_VER:-00.93}"
JOBS="${JOBS:-$(nproc)}"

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

  if [[ ! -f "${gen_dir}/rc_images.S" ]]; then
    echo "[multilang] Running recomp.py --tables-only -> ${gen_dir}"
    python3 tools/recomp.py melonDS/src "${gen_dir}" --rom "${rom}" --layout "${layout}" --tables-only
  fi

  if [[ ! -f "${gen_dir}/apps_table.cpp" ]]; then
    echo "[multilang] Running apps.py -> ${gen_dir}/apps_table.cpp"
    python3 tools/apps.py --layout "${layout}" "${gen_dir}"
  fi

  if [[ ! -f "${arm7_dir}/sources_arm7.cmake" ]]; then
    echo "[multilang] Running recomp_arm7.py -> ${arm7_dir}"
    python3 tools/recomp_arm7.py melonDS/src "${arm7_dir}" --rom "${rom}" --layout "${layout}"
  fi

  cmake -B "${build_dir}" -GNinja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DVITA_GAME="${game}" \
    -DVITA_LANG="${lang}" \
    -DVITA_MAIN_SHIFT="${main_shift}" \
    -DVITA_FIELD_SHIFT="${field_shift}" \
    -DVITA_BUILD_SELF_ONLY=ON \
    -DSSR_GENERATED_DIR="${PWD}/${gen_dir}" \
    -DSSR_ARM7_DIR="${PWD}/${arm7_dir}"

  ninja -C "${build_dir}" -j"${JOBS}" eboot.bin

  local elf="${build_dir}/pokeheartgold_vita"
  if [[ "$game" == "SS" ]]; then
    elf="${build_dir}/pokesoulsilver_vita"
  fi
  local veneers
  veneers=$(arm-vita-eabi-nm "${elf}" | grep __veneer | grep -E "rc_asm|rc_s[0-9]|rc_vita|rc_hle|rc_dr|rc_dw|rc_ldm|rc_stm|rc_chain" | wc -l || true)
  echo "[multilang] ${game}_${lang}: ELF size & HOT_VENEERS=${veneers}"
  arm-vita-eabi-size "${elf}"
  if [[ "${veneers}" -ne 0 ]]; then
    echo "ERROR: HOT_VENEERS=${veneers} for ${game}_${lang}!" >&2
    exit 1
  fi
}

build_launcher() {
  local game="$1" # HG or SS
  local gl="${game,,}"
  mkdir -p build-vita-launcher
  arm-vita-eabi-gcc -O2 -Wall -Wextra "-DVITA_GAME_${game}=1" vita/vita_launcher.c \
    -o "build-vita-launcher/launcher_${gl}.elf" -lSceAppMgr_stub
  vita-elf-create "build-vita-launcher/launcher_${gl}.elf" "build-vita-launcher/launcher_${gl}.velf"
  vita-make-fself -a 0x2800000000000001 "build-vita-launcher/launcher_${gl}.velf" "build-vita-launcher/eboot_${gl}.bin"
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

  local stage="build-vita-launcher/stage_${gl}"
  rm -rf "${stage}"
  mkdir -p "${stage}/bin" "${stage}/sce_sys/livearea/contents" "${stage}/licenses"

  cp "build-vita-launcher/eboot_${gl}.bin" "${stage}/eboot.bin"
  vita-mksfoex -s TITLE_ID="${titleid}" -s APP_VER="${VITA_SFO_VER}" -d ATTRIBUTE2=12 "${appname}" "${stage}/sce_sys/param.sfo"

  cp "build-vita-${gl}/eboot.bin"     "${stage}/bin/${gl}_en.self"
  cp "build-vita-${gl}-es/eboot.bin"  "${stage}/bin/${gl}_es.self"
  cp "build-vita-${gl}-fr/eboot.bin"  "${stage}/bin/${gl}_fr.self"

  cp LICENSE NOTICE CREDITS_REPOS.md "${stage}/"
  cp frontend/thirdparty/rcheevos/LICENSE   "${stage}/licenses/rcheevos.txt"
  cp frontend/LICENSE-Nunito.txt            "${stage}/licenses/Nunito.txt"
  cp LICENSE-Noto.txt                       "${stage}/licenses/Noto.txt"
  cp frontend/fonts/FONT-LICENSES.txt       "${stage}/licenses/fonts.txt"
  cp docs/DejaVu-font-copyright.txt         "${stage}/licenses/DejaVu.txt"
  cp docs/FreeBIOS-license.txt              "${stage}/licenses/FreeBIOS.txt"
  cp docs/xxHash-license.txt                "${stage}/licenses/xxHash.txt"
  cp docs/stb-license.txt                   "${stage}/licenses/stb.txt"
  cp docs/SDL2-license.txt                  "${stage}/licenses/SDL2.txt"
  cp melonDS/src/fatfs/LICENSE.txt          "${stage}/licenses/FatFs.txt"
  cp melonDS/src/blip-buf/license.txt       "${stage}/licenses/blip-buf.txt"
  cp melonDS/src/teakra/LICENSE             "${stage}/licenses/teakra.txt"
  cp melonDS/src/tiny-AES-c/unlicense.txt   "${stage}/licenses/tiny-AES-c.txt"
  cp melonDS/src/net/libslirp/COPYRIGHT     "${stage}/licenses/libslirp.txt"
  cp frontend/pokedaisy/NOTICE              "${stage}/licenses/PokeDaisy.txt"

  cp "${scesys}/icon0.png"                         "${stage}/sce_sys/icon0.png"
  cp "${scesys}/livearea/contents/bg.png"          "${stage}/sce_sys/livearea/contents/bg.png"
  cp "${scesys}/livearea/contents/startup.png"     "${stage}/sce_sys/livearea/contents/startup.png"
  cp "${scesys}/livearea/contents/template.xml"    "${stage}/sce_sys/livearea/contents/template.xml"

  mkdir -p vpk
  rm -f "${vpk_out}"
  local root="${PWD}"
  (cd "${stage}" && zip -r -9 "${root}/${vpk_out}" .)
  unzip -tq "${vpk_out}"
  ls -lh "${vpk_out}"
}

# 1. Build all 6 language .self binaries
build_lang_self HG EN "ROM/Pokemon - HeartGold Version (Europe).nds"                        layouts/heartgold-eu.json    0   0
build_lang_self HG ES "ROM/4832 - Pokemon - Edicion Oro HeartGold (Spain) [b].nds"          layouts/heartgold-es.json   -8  32
build_lang_self HG FR "ROM/Pokemon - Version Or HeartGold (France).nds"                     layouts/heartgold-fr.json    0  32

build_lang_self SS EN "ROM/Pokemon - SoulSilver Version (Europe).nds"                       layouts/soulsilver-eu.json   0   0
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
