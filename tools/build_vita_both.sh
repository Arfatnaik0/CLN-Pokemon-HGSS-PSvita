#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

export VITASDK="${VITASDK:-/home/arfat00/vitasdk}"
export PATH="$VITASDK/bin:$PATH"

VITA_CPU_MHZ="${VITA_CPU_MHZ:-444}"
PASS_TAG="${1:-pass25}"
REGEN=0
if [[ "${1:-}" == "--regen" ]]; then
  REGEN=1
  PASS_TAG="${2:-pass25}"
elif [[ "${2:-}" == "--regen" ]]; then
  REGEN=1
fi

HG_ROM="${HG_ROM:-ROM/Pokemon - HeartGold Version (Europe).nds}"
SS_ROM="${SS_ROM:-ROM/Pokemon - SoulSilver Version (Europe).nds}"

ensure_codegen() {
  local tag="$1" rom="$2" layout="$3" gen_dir="$4" arm7_dir="$5"
  if [[ "$REGEN" -eq 1 || ! -f "$gen_dir/sources.cmake" || ! -f "$gen_dir/apps_table.cpp" || ! -f "$arm7_dir/sources_arm7.cmake" ]]; then
    if [[ ! -f "$rom" ]]; then
      echo "ERROR: Missing $tag ROM at '$rom' needed to generate $gen_dir / $arm7_dir" >&2
      exit 1
    fi
    echo "=== [$tag] Generating $gen_dir and $arm7_dir ==="
    python3 tools/apps.py --layout "$layout" "$gen_dir"
    python3 tools/recomp.py --tables-only --rom "$rom" --layout "$layout" melonDS/src "$gen_dir"
    python3 tools/recomp_arm7.py melonDS/src "$arm7_dir" --rom "$rom" --layout "$layout" --apps-table "$gen_dir/apps_table.cpp"
  fi
}

build_one() {
  local game="$1" bdir="$2" target="$3" title="$4" out_vpk="$5"
  echo "=== [$game] Configuring & building $bdir ($target) ==="
  if [[ "$REGEN" -eq 1 ]]; then
    rm -f "$bdir"/libgamecode_*.a
  fi
  cmake -B "$bdir" -GNinja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DVITA_GAME="$game" \
    -DVITA_CPU_MHZ="$VITA_CPU_MHZ"
  ninja -C "$bdir" -j"$(nproc)"

  local elf="$bdir/$target"
  local vpk="$bdir/${target}.vpk"

  echo "--- [$game] Verification ---"
  arm-vita-eabi-size "$elf"
  local dec_bytes
  dec_bytes=$(arm-vita-eabi-size "$elf" | awk 'NR==2 {print $4}')
  if [[ "$dec_bytes" -ge $((120 * 1024 * 1024)) ]]; then
    echo "ERROR: [$game] ELF static footprint ${dec_bytes} bytes >= 120 MB!" >&2
    exit 1
  fi

  local hot_veneers
  hot_veneers=$(arm-vita-eabi-nm "$elf" | grep __veneer | grep -E "rc_asm|rc_s[0-9]|rc_vita|rc_hle|rc_dr|rc_dw|rc_ldm|rc_stm|rc_chain" | wc -l || true)
  echo "[$game] HOT_VENEERS=$hot_veneers"
  if [[ "$hot_veneers" -ne 0 ]]; then
    echo "ERROR: [$game] Expected HOT_VENEERS=0, got $hot_veneers" >&2
    exit 1
  fi

  local btag
  btag=$(strings "$elf" | grep -m1 "vita-perf-pass-" || true)
  echo "[$game] build tag: ${btag:-MISSING}"
  if [[ -z "$btag" ]]; then
    echo "ERROR: [$game] Missing vita-perf-pass- build tag in $elf" >&2
    exit 1
  fi

  unzip -tq "$vpk"
  for req in eboot.bin sce_sys/param.sfo sce_sys/icon0.png sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/template.xml LICENSE NOTICE CREDITS_REPOS.md; do
    if ! unzip -Z1 "$vpk" | grep -qx "$req"; then
      echo "ERROR: [$game] VPK missing required entry: $req" >&2
      exit 1
    fi
  done

  mkdir -p vpk
  cp -f "$vpk" "vpk/$out_vpk"
  echo "[$game] Staged -> vpk/$out_vpk ($(stat -c%s "vpk/$out_vpk") bytes)"
}

ensure_codegen "HG" "$HG_ROM" "layouts/heartgold-eu.json" "gen" "gen_vita_arm7"
ensure_codegen "SS" "$SS_ROM" "layouts/soulsilver-us.json" "gen_ss" "gen_vita_arm7_ss"

build_one "HG" "build-vita-hg" "pokeheartgold_vita" "Pokemon HeartGold" "Pokemon-HeartGold-${VITA_CPU_MHZ}MHz-${PASS_TAG}.vpk"
build_one "SS" "build-vita-ss" "pokesoulsilver_vita" "Pokemon SoulSilver" "Pokemon-SoulSilver-${VITA_CPU_MHZ}MHz-${PASS_TAG}.vpk"

echo "=== SHA-256 Checksums ==="
sha256sum \
  build-vita-hg/eboot.bin \
  build-vita-ss/eboot.bin \
  "vpk/Pokemon-HeartGold-${VITA_CPU_MHZ}MHz-${PASS_TAG}.vpk" \
  "vpk/Pokemon-SoulSilver-${VITA_CPU_MHZ}MHz-${PASS_TAG}.vpk"
