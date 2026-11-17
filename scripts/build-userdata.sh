#!/bin/bash
# Build userdata-root.img from the target IPSW and pack the Android sparse image that
# fastboot can stream (the raw image is 9.4 GB and fastboot rejects it).
#
# Usage: scripts/build-userdata.sh [--dry-run] [extra unixnu options]
# Env:   IPSW, OUT, DEVICE_DIR, UNIXNU
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"          # UniXNU-dagu
UNIXNU="${UNIXNU:-$ROOT/../UniXNU}"
OUT="${OUT:-$ROOT/out}"
IPSW="${IPSW:-$ROOT/../inputs/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw}"
DEVICE_DIR="${DEVICE_DIR:-$OUT/dagu/ipados-17.7.11-21H461/dagu}"

export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export CLANG_BIN="$HOME/env-llvm15/bin"

[ -f "$IPSW" ] || { echo "missing IPSW: $IPSW" >&2; exit 1; }
echo "== IPSW: $(basename "$IPSW") ($(stat -f%z "$IPSW") bytes) =="

cd "$UNIXNU"
python3 ./unixnu build userdata -D "$ROOT" --out "$OUT" --ipsw "$IPSW" "$@"

if printf '%s\n' "$@" | grep -qx -- '--dry-run'; then
    echo "== dry run only; no sparse image written =="
    exit 0
fi

IMG="$DEVICE_DIR/userdata/userdata-root.img"
[ -f "$IMG" ] || { echo "userdata image missing: $IMG" >&2; exit 1; }

SPARSE="${IMG%.img}.sparse.img"
python3 "$ROOT/scripts/make-sparse.py" "$IMG" -o "$SPARSE"

echo "== hashes =="
shasum -a 256 "$IMG" "$SPARSE"
echo "== next: fastboot flash userdata $(basename "$SPARSE") =="
