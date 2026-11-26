#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/linux-test/pokemon-ds-wide"

if [[ "${1:-}" == "--launcher" ]]; then
  shift
  exec ./pokemon-ds-wide "$@"
fi

if [[ $# -eq 0 || "${1:-}" == -* ]]; then
  exec ./pokemon-ds-wide \
    "roms/Pokemon - HeartGold Version (Europe).nds" \
    --save "saves/heartgold.sav" \
    --config "settings.cfg" \
    "$@"
fi

exec ./pokemon-ds-wide "$@"
