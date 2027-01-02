#!/usr/bin/env bash
# Standalone PS Vita VPK builder for Pokemon Sacred Gold Plus (EN, Title ID: PKMNSGP01).
# Kept intentionally separate from tools/build_vita_multilang.sh (official HG/SS/PT releases).
#
# Usage:
#   bash tools/build_vita_sgp.sh --rom "ROM/Sacred Gold Plus 1.3.6 EN.nds" [--base-rom "ROM/HeartGold-USA.nds"] [--regen] [--reconfigure]
#
# Environment overrides:
#   VITASDK               Path to VitaSDK (default: $HOME/vitasdk)
#   VITA_CPU_MHZ          333 or 444 (default: 444)
#   VITA_RELEASE_VERSION  Version tag embedded in logs/filename (default: sgp-1.3.6)
#   VITA_SFO_VER          PARAM.SFO APP_VER (default: 01.00)
#   JOBS                  Ninja parallelism (default: nproc)
set -euo pipefail

export VITASDK="${VITASDK:-$HOME/vitasdk}"
export PATH="$VITASDK/bin:$PATH"

VERSION="${VITA_RELEASE_VERSION:-sgp-1.3.6}"
VITA_SFO_VER="${VITA_SFO_VER:-01.00}"
VITA_CPU_MHZ="${VITA_CPU_MHZ:-444}"
JOBS="${JOBS:-$(nproc)}"
REGEN=0
RECONFIGURE=0
ROM=""
BASE_ROM=""
LAYOUT="layouts/sgp-en.json"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --rom)
      if [[ $# -lt 2 ]]; then echo "ERROR: --rom requires a path" >&2; exit 1; fi
      ROM="$2"; shift 2 ;;
    --base-rom)
      if [[ $# -lt 2 ]]; then echo "ERROR: --base-rom requires a path" >&2; exit 1; fi
      BASE_ROM="$2"; shift 2 ;;
    --layout)
      if [[ $# -lt 2 ]]; then echo "ERROR: --layout requires a path" >&2; exit 1; fi
      LAYOUT="$2"; shift 2 ;;
    --regen) REGEN=1; RECONFIGURE=1; shift ;;
    --reconfigure) RECONFIGURE=1; shift ;;
    *)
      echo "Usage: $0 --rom <path-to-sgp-en.nds> [--base-rom <vanilla-hg-usa.nds>] [--layout layouts/sgp-en.json] [--regen] [--reconfigure]" >&2
      exit 1 ;;
  esac
done

# Auto-locate a Sacred Gold Plus EN ROM if --rom was not passed explicitly.
if [[ -z "${ROM}" ]]; then
  for dir in SGP SacredGoldPlus ROM; do
    if [[ -d "${dir}" ]]; then
      while IFS= read -r -d '' cand; do
        if python3 - "${cand}" << 'PY'
import struct, sys
data = open(sys.argv[1], "rb").read(0x58)
ok = len(data) >= 0x58 and data[0x0C:0x10] == b"IPKE" and struct.unpack_from("<I", data, 0x54)[0] >= 129 * 32
sys.exit(0 if ok else 1)
PY
        then
          ROM="${cand}"
          break 2
        fi
      done < <(find "${dir}" -maxdepth 2 -type f -iname "*.nds" -print0 | sort -z)
    fi
  done
fi

if [[ -z "${ROM}" || ! -f "${ROM}" ]]; then
  echo "ERROR: Missing Sacred Gold Plus EN .nds ROM! Pass --rom <path> or place it under SGP/ or ROM/." >&2
  exit 1
fi

GEN_DIR="gen_sgp_en"
ARM7_DIR="gen_vita_arm7_sgp_en"
BUILD_DIR="build-vita-sgp-en"
VPK_OUT="vpk/Pokemon-SacredGoldPlus-EN-${VITA_CPU_MHZ}MHz-${VERSION}.vpk"

echo "============================================================"
echo "[sgp] Building Pokemon Sacred Gold Plus (EN, PKMNSGP01, ${VITA_CPU_MHZ} MHz)"
echo "[sgp] ROM: ${ROM}"
echo "============================================================"

# 1. Generate SGP layout JSON (auto-regenerates when --regen or layout missing/stale)
if [[ "${REGEN}" -eq 1 || ! -f "${LAYOUT}" ]]; then
  echo "[sgp] Running make_sgp_layout.py -> ${LAYOUT}"
  LAYOUT_ARGS=(--rom "${ROM}" --out "${LAYOUT}")
  if [[ -n "${BASE_ROM}" ]]; then
    LAYOUT_ARGS+=(--base-rom "${BASE_ROM}")
  fi
  python3 tools/make_sgp_layout.py "${LAYOUT_ARGS[@]}"
fi

# 2. Generate ARM9 tables, binary images, and apps_table.cpp
if [[ "${REGEN}" -eq 1 || ! -f "${GEN_DIR}/rc_images.S" || ! -f "${GEN_DIR}/sources.cmake" ]]; then
  echo "[sgp] Running recomp.py --tables-only -> ${GEN_DIR}"
  python3 tools/recomp.py melonDS/src "${GEN_DIR}" --rom "${ROM}" --layout "${LAYOUT}" --tables-only
fi

if [[ "${REGEN}" -eq 1 || ! -f "${GEN_DIR}/apps_table.cpp" ]]; then
  echo "[sgp] Running apps.py -> ${GEN_DIR}/apps_table.cpp"
  python3 tools/apps.py --layout "${LAYOUT}" "${GEN_DIR}"
fi

# 3. Generate Track A direct ARMv7-A native assembly chunks
if [[ "${REGEN}" -eq 1 || ! -f "${ARM7_DIR}/sources_arm7.cmake" ]]; then
  echo "[sgp] Running recomp_arm7.py -> ${ARM7_DIR}"
  python3 tools/recomp_arm7.py melonDS/src "${ARM7_DIR}" \
    --rom "${ROM}" \
    --layout "${LAYOUT}" \
    --apps-table "${GEN_DIR}/apps_table.cpp" \
    --main-shift 0 \
    --field-shift 0
fi

if [[ "${REGEN}" -eq 1 ]]; then
  rm -f "${BUILD_DIR}"/libgamecode_*.a
fi

CCACHE_ARGS=()
if command -v ccache >/dev/null 2>&1; then
  CCACHE_ARGS=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi

# 4. Configure and build standalone VPK via CMakeLists.txt (VITA_GAME=SGP)
NEED_CONFIG="${RECONFIGURE}"
if [[ ! -f "${BUILD_DIR}/build.ninja" || CMakeLists.txt -nt "${BUILD_DIR}/build.ninja" ]]; then
  NEED_CONFIG=1
elif ! grep -qx "VITA_RELEASE_VERSION:STRING=${VERSION}" "${BUILD_DIR}/CMakeCache.txt" 2>/dev/null ||
     ! grep -qx "VITA_CPU_MHZ:STRING=${VITA_CPU_MHZ}" "${BUILD_DIR}/CMakeCache.txt" 2>/dev/null ||
     ! grep -qx "VITA_VERSION:STRING=${VITA_SFO_VER}" "${BUILD_DIR}/CMakeCache.txt" 2>/dev/null; then
  NEED_CONFIG=1
fi

if [[ "${NEED_CONFIG}" -eq 1 ]]; then
  cmake -B "${BUILD_DIR}" -GNinja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    "${CCACHE_ARGS[@]}" \
    -DVITA_GAME=SGP \
    -DVITA_LANG=EN \
    -DVITA_CPU_MHZ="${VITA_CPU_MHZ}" \
    -DVITA_VERSION="${VITA_SFO_VER}" \
    -DVITA_RELEASE_VERSION="${VERSION}" \
    -DVITA_BUILD_SELF_ONLY=OFF \
    -DSSR_VITA_ARM7_ASM=ON \
    -DSSR_GENERATED_DIR="${PWD}/${GEN_DIR}" \
    -DSSR_ARM7_DIR="${PWD}/${ARM7_DIR}"
fi

ninja -C "${BUILD_DIR}" -j"${JOBS}" pokesgp_vita.vpk

# 5. Verify ELF static footprint (<120 MB), build tag, zero hot veneers, and VPK archive integrity
ELF="${BUILD_DIR}/pokesgp_vita"
arm-vita-eabi-size "${ELF}"
DEC_BYTES=$(arm-vita-eabi-size "${ELF}" | awk 'NR==2 {print $4}')
if [[ "${DEC_BYTES}" -ge $((120 * 1024 * 1024)) ]]; then
  echo "ERROR: SGP_EN ELF static footprint ${DEC_BYTES} bytes >= 120 MB!" >&2
  exit 1
fi

BTAG=$(strings "${ELF}" | grep -m1 "vita-perf-pass-48 (${VERSION} lang=%s)" || true)
if [[ -z "${BTAG}" ]]; then
  echo "ERROR: Missing expected build tag 'vita-perf-pass-48 (${VERSION} lang=%s)' in ${ELF}!" >&2
  exit 1
fi

VENEERS=$(arm-vita-eabi-nm "${ELF}" | grep __veneer | grep -E "rc_asm|rc_s[0-9]|rc_vita|rc_hle|rc_dr|rc_dw|rc_ldm|rc_stm|rc_chain" | wc -l || true)
echo "[sgp] SGP_EN: dec=${DEC_BYTES}B HOT_VENEERS=${VENEERS}"
if [[ "${VENEERS}" -ne 0 ]]; then
  echo "ERROR: HOT_VENEERS=${VENEERS} for SGP_EN!" >&2
  exit 1
fi

mkdir -p vpk
cp -f "${BUILD_DIR}/pokesgp_vita.vpk" "${VPK_OUT}"
unzip -tq "${VPK_OUT}"
VPK_ENTRIES=$(unzip -Z1 "${VPK_OUT}")
for req in eboot.bin sce_sys/param.sfo sce_sys/icon0.png sce_sys/livearea/contents/template.xml LICENSE NOTICE CREDITS_REPOS.md; do
  if ! grep -qx "${req}" <<< "${VPK_ENTRIES}"; then
    echo "ERROR: ${VPK_OUT} missing required entry: ${req}" >&2
    exit 1
  fi
done

echo "[sgp] DONE -> ${VPK_OUT}"
ls -lh "${VPK_OUT}"
sha256sum "${VPK_OUT}"
