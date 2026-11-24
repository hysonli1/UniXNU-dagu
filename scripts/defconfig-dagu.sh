#!/bin/bash
# Regenerate .config from the dagu defconfig and record the inputs it came from.
#
# `unixnu build` only *reads* .config; nothing regenerates it. Editing
# configs/dagu_defconfig or the config_fragments list and rebuilding therefore
# kept using the previous configuration, silently. This wrapper is the only
# supported way to refresh it: it runs defconfig and then records the sha256 of
# every input next to .config, so build-all.sh can refuse to compile against a
# .config whose inputs changed.
#
# Usage: scripts/defconfig-dagu.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DEV_ROOT="$(dirname "$SCRIPT_DIR")"
PROJECT_ROOT="$(dirname "$DEV_ROOT")"
UX_ROOT="$PROJECT_ROOT/UniXNU"
OUT="$DEV_ROOT/out/dagu/ipados-17.7.11-21H461/dagu"

export UNIXNU_OUT="$DEV_ROOT/out"
export UNIXNU_PROBE_CAVE_BASE="${UNIXNU_PROBE_CAVE_BASE:-0xFFFFFFF0073F92D8}"
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"

[ -d "$UX_ROOT" ] || { echo "missing UniXNU checkout: $UX_ROOT" >&2; exit 1; }
cd "$UX_ROOT"
echo "== defconfig =="
python3 ./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu --config "$DEV_ROOT/unixnu.local.toml"
python3 "$SCRIPT_DIR/config-freshness.py" --device "$DEV_ROOT" --out "$OUT" --write
