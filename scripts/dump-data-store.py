#!/usr/bin/env python3
"""Dump the ShengUfs persistent Data store into a page bundle.

The Data volume is a 32 GiB block device whose content lives in two places: the packed seed in
the payload (unchanged pages) and the store window at the end of the unixnu partition (pages
written since the overlay existed). This script reads the store geometry, pulls the header and
bitmap, then pulls only the pages the bitmap names.

Run it on a host that has adb and a rooted device shell (TWRP recovery is enough; iOS's own
shell would need the same partition access). Reassemble the image with rebuild-data-image.py on
macOS, then read the volume read-only.

Store layout (UniXNU/drivers/RamBlock/PersistOverlay.h):

    block 0                      header   "SHNGDATA", version 1, pages, seed sha256, generation
    blocks 1 .. bitmap_blocks     bitmap   bit i of page i, little endian inside each byte
    blocks 1+bitmap_blocks .. +i  page i   4096 bytes, one block per page

    window_blocks = 1 + bitmap_blocks + pages
    store_first   = userdata_last + 1 - log_reserve - window_blocks      (ShengUfs store_open)

Usage:
    scripts/dump-data-store.py --seed UniXNU/.cache/firmware/data-21H461.dbr --out store-dump
    scripts/dump-data-store.py --dry-run            # geometry and page counts only
"""
import argparse
import hashlib
import json
import pathlib
import re
import struct
import subprocess
import sys

BLOCK = 4096
MIB = 1024 * 1024


def read_u64(b, at):
    return struct.unpack_from('<Q', b, at)[0]


def read_u32(b, at):
    return struct.unpack_from('<I', b, at)[0]


def packed_seed(path):
    """Logical size of a DBRDISK1 packed seed, and the number of bytes it carries."""
    data = path.read_bytes()
    if len(data) < 32 or data[:8] != b'DBRDISK1':
        sys.exit(f'{path}: not a packed seed (magic {data[:8]!r})')
    if read_u32(data, 8) != 1 or read_u32(data, 12) != BLOCK:
        sys.exit(f'{path}: unsupported packed seed version/page size')
    logical = read_u64(data, 16)
    count = read_u64(data, 24)
    if not logical or logical % BLOCK or len(data) < 32 + count * 16:
        sys.exit(f'{path}: malformed packed seed header')
    return data, logical, count


def board_geometry(path):
    text = path.read_text()
    section = re.search(r'^\[userdata\](.*?)(?=^\[|\Z)', text, re.S | re.M)
    if not section:
        sys.exit(f'{path}: no [userdata] section')
    body = section.group(1)

    def key(name, default=None):
        found = re.search(rf'^\s*{name}\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*$', body, re.M)
        if not found:
            if default is None:
                sys.exit(f'{path}: [userdata] has no {name}')
            return default
        return int(found.group(1), 0)

    return key('first_lba'), key('last_lba'), key('lba_bytes', BLOCK)


def adb_read(adb, device, skip, count, out, dry_run):
    """Read `count` 4096-byte blocks at partition-relative `skip` into `out`."""
    if count == 0:
        out.write_bytes(b'')
        return
    # No iflag=fullblock: the read is block aligned on a block device, and toybox (Android/TWRP)
    # does not take every GNU dd flag.
    command = [adb, 'exec-out', 'dd', f'if={device}', f'bs={BLOCK}', f'skip={skip}', f'count={count}',
               '2>/dev/null']
    if dry_run:
        print(f'dry-run: dd skip={skip} count={count} -> {out.name} ({count * BLOCK} bytes)')
        out.write_bytes(b'\0' * (count * BLOCK))
        return
    with out.open('wb') as handle:
        result = subprocess.run(command, stdout=handle)
    got = out.stat().st_size
    if result.returncode != 0 or got != count * BLOCK:
        sys.exit(f'dd skip={skip} count={count} failed (rc={result.returncode}, {got} of {count * BLOCK} bytes)')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--board', type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parents[1] / 'board.toml')
    parser.add_argument('--seed', type=pathlib.Path, required=True)
    parser.add_argument('--out', type=pathlib.Path, default=pathlib.Path('store-dump'))
    parser.add_argument('--adb', default='adb')
    parser.add_argument('--device', default='/dev/block/by-name/unixnu',
                        help='whole unixnu partition, not a by-name of something else')
    parser.add_argument('--log-reserve-mib', type=int, default=1024,
                        help='ShengUfs log-reserve, 1024 MiB unless the boot args say otherwise')
    parser.add_argument('--max-run-blocks', type=int, default=4096,
                        help='split one dd into at most this many blocks (4096 = 16 MiB)')
    parser.add_argument('--dry-run', action='store_true', help='read nothing; print the geometry')
    args = parser.parse_args()

    seed, logical, extents = packed_seed(args.seed)
    pages = logical // BLOCK
    bitmap_blocks = (pages + 8 * BLOCK - 1) // (8 * BLOCK)
    window_blocks = 1 + bitmap_blocks + pages
    first_lba, last_lba, lba_bytes = board_geometry(args.board)
    if lba_bytes != BLOCK:
        sys.exit(f'[userdata] lba_bytes {lba_bytes}: this script assumes 4096')
    partition_blocks = last_lba - first_lba + 1
    reserve = args.log_reserve_mib * MIB // BLOCK
    store_first = last_lba + 1 - reserve - window_blocks
    relative = store_first - first_lba

    print(f'seed          {args.seed} ({len(seed)} bytes, {extents} extents, {logical} logical bytes = {logical // MIB} MiB)')
    print(f'partition     {partition_blocks} blocks ({partition_blocks * BLOCK // MIB} MiB), first_lba {first_lba:#x}')
    print(f'bitmap        {bitmap_blocks} blocks, window {window_blocks} blocks')
    print(f'store_first   {store_first:#x} (relative {relative:#x}, {store_first * BLOCK // MIB} MiB into the LUN)')
    if relative < 0 or relative + window_blocks > partition_blocks:
        sys.exit('the computed store does not fit the partition: check [userdata] and --log-reserve-mib')

    args.out.mkdir(parents=True, exist_ok=True)
    header_path = args.out / 'store-header.bin'
    bitmap_path = args.out / 'store-bitmap.bin'
    adb_read(args.adb, args.device, relative, 1, header_path, args.dry_run)
    adb_read(args.adb, args.device, relative + 1, bitmap_blocks, bitmap_path, args.dry_run)

    header = header_path.read_bytes()
    bitmap = bitmap_path.read_bytes()
    if args.dry_run:
        print('dry-run: geometry only, no header or bitmap read')
        pages_present, generation, seed_hash = 0, 0, 'dry-run'
    else:
        if len(header) != BLOCK or header[:8] != b'SHNGDATA':
            sys.exit(f'{header_path}: no SHNGDATA header (the overlay was never created, or the window moved: '
                     'log-reserve / seed size changes move it)')
        version, header_bytes, header_pages, generation = read_u32(header, 8), read_u32(header, 12), read_u64(header, 16), read_u32(header, 56)
        seed_hash = header[24:56].hex()
        if version != 1 or header_pages != pages:
            sys.exit(f'{header_path}: header names {header_pages} pages, the seed has {pages} (generation {generation})')
        pages_present = sum(bin(bitmap[i >> 3] >> (i & 7) & 1).count('1') for i in range(0, pages))
        print(f'overlay       generation {generation}, seed sha256 {seed_hash}, {pages_present} of {pages} pages present')

    runs = []
    index = 0
    while index < pages and not args.dry_run:
        if not (bitmap[index >> 3] >> (index & 7) & 1):
            index += 1
            continue
        count = 0
        while index + count < pages and (bitmap[(index + count) >> 3] >> ((index + count) & 7) & 1):
            count += 1
        for at in range(0, count, args.max_run_blocks):
            runs.append([index + at, min(args.max_run_blocks, count - at)])
        index += count

    total_blocks = sum(count for _, count in runs)
    print(f'pages to pull {total_blocks} blocks ({total_blocks * BLOCK // MIB} MiB) in {len(runs)} dd run(s)')
    pages_path = args.out / 'store-pages.bin'
    if args.dry_run:
        pages_path.write_bytes(b'')
    else:
        with pages_path.open('wb') as handle:
            for done, (start, count) in enumerate(runs):
                skip = relative + 1 + bitmap_blocks + start
                part = args.out / 'store-part.bin'
                adb_read(args.adb, args.device, skip, count, part, False)
                handle.write(part.read_bytes())
                part.unlink()
                print(f'  [{done + 1}/{len(runs)}] page {start} +{count} blocks', flush=True)

    digest = hashlib.sha256(pages_path.read_bytes()).hexdigest() if not args.dry_run else 'dry-run'
    manifest = {
        'seed': str(args.seed),
        'seed_sha256': hashlib.sha256(seed).hexdigest(),
        'seed_logical_bytes': logical,
        'seed_hash_in_store': seed_hash,
        'pages': pages,
        'bitmap_blocks': bitmap_blocks,
        'window_blocks': window_blocks,
        'store_first_lba': store_first,
        'partition_first_lba': first_lba,
        'log_reserve_mib': args.log_reserve_mib,
        'pages_present': pages_present,
        'runs': runs,
        'pages_sha256': digest,
    }
    (args.out / 'store-manifest.json').write_text(json.dumps(manifest, indent=1) + '\n')
    print(f'wrote {args.out}/store-manifest.json and {pages_path.name} (sha256 {digest})')
    print('next: scripts/rebuild-data-image.py --manifest store-dump/store-manifest.json '
          '--pages store-dump/store-pages.bin --seed <seed> --out data.img')
    return 0


if __name__ == '__main__':
    sys.exit(main())
