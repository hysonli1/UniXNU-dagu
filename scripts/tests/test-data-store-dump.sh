#!/bin/bash
# End-to-end check for dump-data-store.py + rebuild-data-image.py.
#
# No device: a fake `adb` answers `exec-out dd ...` from a sparse local "partition" file that
# holds a synthetic store (header, bitmap, three pages at known offsets). The dump is expected to
# find exactly those pages and the rebuild to place them at their page offsets over the seed.
#
# Usage: scripts/tests/test-data-store-dump.sh        (SEED=<packed seed> to override, WORK=<dir> to keep)
set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
WORKSPACE="$(cd "$REPO/.." && pwd)"
SEED="${SEED:-$WORKSPACE/UniXNU/.cache/firmware/data-21H461.dbr}"
WORK="${WORK:-$(mktemp -d /tmp/store-e2e.XXXXXX)}"
[ -f "$SEED" ] || { echo "no packed seed at $SEED (set SEED=)"; exit 1; }
mkdir -p "$WORK"

# --- a fake adb that answers: adb exec-out dd if=DEV bs=BLOCK skip=N count=M iflag=fullblock 2>/dev/null
cat > "$WORK/adb" <<'ADB'
#!/bin/bash
shift                     # exec-out
[ "$1" = "dd" ] && shift
bs=4096; skip=0; count=0
for a in "$@"; do
  case "$a" in
    if=*) : ;;
    bs=*) bs="${a#bs=}" ;;
    skip=*) skip="${a#skip=}" ;;
    count=*) count="${a#count=}" ;;
    *) : ;;
  esac
done
dd if="$FAKE_DEV" bs="$bs" skip="$skip" count="$count" 2>/dev/null
ADB
chmod +x "$WORK/adb"

# --- the synthetic partition: geometry printed by `dump-data-store.py --dry-run`, three pages set
python3 - "$WORK" <<'PY'
import os, struct, sys
work = sys.argv[1]
block = 4096
pages = 32 * 1024 ** 3 // block
bitmap_blocks = (pages + 8 * block - 1) // (8 * block)
window = 1 + bitmap_blocks + pages
relative = 3931903                        # store_first - userdata_first, from --dry-run
present = [1000, 1001, 5000000]
device = os.path.join(work, 'partition.img')
with open(device, 'wb') as f:
    f.truncate((relative + window) * block)
    header = bytearray(block)
    header[0:8] = b'SHNGDATA'
    struct.pack_into('<I', header, 8, 1)
    struct.pack_into('<I', header, 12, 64)
    struct.pack_into('<Q', header, 16, pages)
    header[24:56] = bytes(range(32))      # opaque to the dump: it only records it
    struct.pack_into('<I', header, 56, 7) # generation
    f.seek(relative * block); f.write(header)
    bitmap = bytearray(bitmap_blocks * block)
    for page in present:
        bitmap[page >> 3] |= 1 << (page & 7)
    f.seek((relative + 1) * block); f.write(bitmap)
    for page in present:
        f.seek((relative + 1 + bitmap_blocks + page) * block)
        f.write(bytes([page % 251]) * block)
PY

export FAKE_DEV="$WORK/partition.img"
cd "$REPO"
python3 scripts/dump-data-store.py --seed "$SEED" --out "$WORK/dump" --adb "$WORK/adb"
python3 scripts/rebuild-data-image.py --manifest "$WORK/dump/store-manifest.json" \
    --pages "$WORK/dump/store-pages.bin" --seed "$SEED" --out "$WORK/data.img" --sparse-check
python3 - "$WORK/data.img" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    for page in (1000, 1001, 5000000):
        f.seek(page * 4096)
        if f.read(4096) != bytes([page % 251]) * 4096:
            sys.exit(f'page {page}: mismatch')
        print(f'page {page}: ok')
PY
[ "${KEEP:-0}" = 1 ] || rm -rf "$WORK"
echo "test-data-store-dump: pass"
