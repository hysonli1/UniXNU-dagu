#!/bin/bash
# One reproducible path from a built kernel to a flashable boot image for dagu.
#
# It exists because two inputs are not produced by the stock commands and were lost
# when the chain was rebuilt by hand:
#   1. --owner-trust-cache: without it the payload carries no external trust cache and
#      AMFI rejects the adhoc-signed launchd/dyld ("unsuitable CT policy 0");
#   2. the [ui] table: `unixnu build payload` never emits it, so at the automatic
#      scale 5 the menu drops the fourth card (Tools).
#
# Usage: scripts/build-boot.sh [--skip-payload] [--skip-bootimg]
# Env:   OUT, TRUST_BUNDLE, UNIXNU_UEFI, UNIQUE_CHIP_ID, UI_SCALE, DEVICE_DIR
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"          # UniXNU-dagu
UNIXNU="${UNIXNU:-$ROOT/../UniXNU}"
OUT="${OUT:-$ROOT/out}"
UEFI="${UNIXNU_UEFI:-$ROOT/../uefi-dagu}"
BUNDLE="${TRUST_BUNDLE:-$UNIXNU/build/ipsw-21H461-trust.bundle}"
DEVICE_DIR="${DEVICE_DIR:-$OUT/dagu/ipados-17.7.11-21H461/dagu}"
UNIQUE_CHIP_ID="${UNIQUE_CHIP_ID:-ac6ddcb54ddd360b}"
UI_SCALE="${UI_SCALE:-4}"
DTB="$UEFI/Resources/DTBs/dagu.dtb"
DATA_SEED="${DATA_SEED:-$UNIXNU/.cache/firmware/data-21H461.dbr}"

skip_payload=0
skip_bootimg=0
for arg in "$@"; do
    case "$arg" in
        --skip-payload) skip_payload=1 ;;
        --skip-bootimg) skip_bootimg=1 ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

# llvm-objcopy comes from the LLVM 23 tree (MachO --globalize-symbol); the kernel
# compiler itself must be LLVM 15 (CLANGPDB requires matching clang/ld.lld).
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export CLANG_BIN="$HOME/env-llvm15/bin"
export UNIXNU_PROBE_CAVE_BASE="${UNIXNU_PROBE_CAVE_BASE:-0xFFFFFFF0073F92D8}"

[ -d "$UNIXNU" ] || { echo "missing UniXNU checkout: $UNIXNU" >&2; exit 1; }
[ -f "$DTB" ] || { echo "missing device tree: $DTB" >&2; exit 1; }

cd "$UNIXNU"

if [ "$skip_payload" -eq 0 ]; then
    [ -f "$BUNDLE" ] || {
        echo "missing owner trust bundle: $BUNDLE" >&2
        echo "rebuild it with: UniXNU-dagu/scripts/bundle-ipsw-trust.py ... (see docs/BUILD-GUIDE.md)" >&2
        exit 1
    }
    echo "== payload (owner trust cache: $(basename "$BUNDLE")) =="
    [ -f "$DATA_SEED" ] || { echo "missing Data seed: $DATA_SEED" >&2; exit 1; }
    python3 ./unixnu build payload -D "$ROOT" --config "$ROOT/unixnu.local.toml" --out "$OUT" \
        --unique-chip-id "$UNIQUE_CHIP_ID" --owner-trust-cache "$BUNDLE" \
        --data-ramdisk "$DATA_SEED" --skip-setup
fi

echo "== [ui] scale = $UI_SCALE =="
python3 "$ROOT/scripts/inject-menu-ui.py" \
    --payload "$DEVICE_DIR/payload/payload.img" --scale "$UI_SCALE"

if [ "$skip_bootimg" -eq 0 ]; then
    echo "== boot image =="
    python3 ./unixnu bootimg -D "$ROOT" --config "$ROOT/unixnu.local.toml" --out "$OUT" --uefi "$UEFI" \
        --dtb "$DTB" --target RELEASE
fi

echo "== hashes =="
shasum -a 256 "$DEVICE_DIR/kernel/kernel.macho" \
    "$DEVICE_DIR/payload/payload.img" "$DEVICE_DIR/boot/boot.img" |
    sed "s|$DEVICE_DIR/||"
python3 - "$DEVICE_DIR/payload/payload.json" <<'PY'
import json, sys
meta = json.load(open(sys.argv[1]))
print('payload.json trust_cache_sha256 =', meta.get('trust_cache_sha256'))
print('payload.json kernel_args        =', meta.get('kernel_args'))
PY
printf '%s\n' "== verify =="
if [ "$skip_bootimg" -eq 1 ]; then
    python3 "$ROOT/scripts/verify-boot-artifacts.py" --device-dir "$DEVICE_DIR" --scale "$UI_SCALE" --skip-boot
else
    python3 "$ROOT/scripts/verify-boot-artifacts.py" --device-dir "$DEVICE_DIR" --scale "$UI_SCALE"
fi
echo "== next: flash $DEVICE_DIR/boot/boot.img =="
