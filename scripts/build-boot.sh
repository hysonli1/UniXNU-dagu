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
BUNDLE="${TRUST_BUNDLE:-$ROOT/.cache/firmware/ipsw-21H461-trust.bundle}"
DEVICE_DIR="${DEVICE_DIR:-$OUT/dagu/ipados-17.7.11-21H461/dagu}"
UNIQUE_CHIP_ID="${UNIQUE_CHIP_ID:-ac6ddcb54ddd360b}"
UI_SCALE="${UI_SCALE:-4}"
DTB="$UEFI/Resources/DTBs/dagu.dtb"
DATA_SEED="${DATA_SEED:-$ROOT/.cache/firmware/data-21H461.dbr}"

skip_payload=0
skip_bootimg=0
allow_stale_kernel=0
for arg in "$@"; do
    case "$arg" in
        --skip-payload) skip_payload=1 ;;
        --skip-bootimg) skip_bootimg=1 ;;
        --allow-stale-kernel) allow_stale_kernel=1 ;;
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


KERNEL_MACHO="$DEVICE_DIR/kernel/kernel.macho"

# This script never builds the kernel: it packages whatever kernel.macho is present.
# After the 2026-11-24 incident (a driver edit plus build-boot.sh produced an image
# carrying the previous kernel while boot.img's own sha changed, so the build looked
# successful) refuse to package a kernel that is older than its inputs.
kernel_staleness() {
    [ -f "$KERNEL_MACHO" ] || { echo "missing kernel: $KERNEL_MACHO (run build-all.sh kernel)"; return 1; }
    local newer
    newer=$(find "$ROOT/package" "$ROOT/patches/xnu" "$ROOT/configs" \
                 -type f \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name '*.patch' \
                             -o -name 'series' -o -name '*defconfig' \) \
                 -newer "$KERNEL_MACHO" -print -quit 2>/dev/null || true)
    if [ -z "$newer" ]; then
        newer=$(find "$ROOT/scripts" -maxdepth 1 -type f -name 'build-*.py' \
                     -newer "$KERNEL_MACHO" -print -quit 2>/dev/null || true)
    fi
    [ -n "$newer" ] && { echo "$newer"; return 1; }
    return 0
}

if [ "$skip_payload" -eq 0 ] && [ "$allow_stale_kernel" -eq 0 ]; then
    if ! stale=$(kernel_staleness); then
        echo "== STALE KERNEL ==" >&2
        echo "  $stale is newer than $KERNEL_MACHO" >&2
        echo "  This script only packages; run ./scripts/build-all.sh kernel first," >&2
        echo "  or pass --allow-stale-kernel to package the existing kernel anyway." >&2
        exit 1
    fi
fi

cd "$UNIXNU"

if [ "$skip_payload" -eq 0 ]; then
    [ -f "$BUNDLE" ] || {
        echo "missing owner trust bundle: $BUNDLE" >&2
        echo "rebuild it with: UniXNU-dagu/scripts/bundle-ipsw-trust.py ... (see _work/archive/BUILD-GUIDE-20261121.md)" >&2
        exit 1
    }
    echo "== payload (owner trust cache: $(basename "$BUNDLE")) =="
    [ -f "$DATA_SEED" ] || { echo "missing Data seed: $DATA_SEED" >&2; exit 1; }
    python3 ./unixnu build payload -D "$ROOT" --config "$ROOT/unixnu.local.toml" --out "$OUT" \
        --unique-chip-id "$UNIQUE_CHIP_ID" --owner-trust-cache "$BUNDLE" \
        --data-ramdisk "$DATA_SEED" --skip-setup
    python3 - "$DEVICE_DIR/payload/payload.json" "$KERNEL_MACHO" <<'PYCHECK'
import hashlib, json, sys
meta = json.load(open(sys.argv[1]))
h = hashlib.sha256()
with open(sys.argv[2], "rb") as fh:
    for chunk in iter(lambda: fh.read(1 << 20), b""):
        h.update(chunk)
want = h.hexdigest()
got = meta.get("kernel_sha256")
if got != want:
    sys.exit("payload carries a DIFFERENT kernel than kernel.macho\n"
             "  payload.json kernel_sha256 = %s\n"
             "  kernel.macho        sha256 = %s\n"
             "re-run ./scripts/build-all.sh kernel" % (got, want))
print("payload kernel == kernel.macho (%s)" % want[:16])
PYCHECK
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
