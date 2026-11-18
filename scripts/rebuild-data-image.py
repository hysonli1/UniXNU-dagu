#!/usr/bin/env python3
"""Rebuild the Data volume image from a packed seed and a dumped store.

The Data volume is the seed's 32 GiB block device with the store's written pages laid over it.
The result is a sparse file, so only the seed's extents and the dumped pages occupy space, and
macOS can attach it read-only for reading `/private/var` (crash logs, application containers).

Usage (macOS):
    scripts/rebuild-data-image.py --manifest store-dump/store-manifest.json \
        --pages store-dump/store-pages.bin --seed UniXNU/.cache/firmware/data-21H461.dbr \
        --out data-20261118.img
    hdiutil attach -readonly -noverify -nobrowse data-20261118.img
"""
import argparse
import hashlib
import json
import pathlib
import struct
import sys

BLOCK = 4096


def read_u64(b, at):
    return struct.unpack_from('<Q', b, at)[0]


def read_u32(b, at):
    return struct.unpack_from('<I', b, at)[0]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--manifest', type=pathlib.Path, required=True)
    parser.add_argument('--pages', type=pathlib.Path, required=True)
    parser.add_argument('--seed', type=pathlib.Path, required=True)
    parser.add_argument('--out', type=pathlib.Path, required=True)
    parser.add_argument('--sparse-check', action='store_true',
                        help='report the allocated size after writing (APFS keeps it sparse)')
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text())
    seed = args.seed.read_bytes()
    if hashlib.sha256(seed).hexdigest() != manifest['seed_sha256']:
        sys.exit(f'{args.seed}: sha256 does not match the manifest; the store belongs to another seed')
    if seed[:8] != b'DBRDISK1' or read_u32(seed, 8) != 1 or read_u32(seed, 12) != BLOCK:
        sys.exit(f'{args.seed}: not a version 1 packed seed')
    logical, count = read_u64(seed, 16), read_u64(seed, 24)
    if logical != manifest['seed_logical_bytes']:
        sys.exit(f'{args.seed}: {logical} logical bytes, the manifest names {manifest["seed_logical_bytes"]}')

    pages_blob = args.pages.read_bytes()
    expected = sum(c for _, c in manifest['runs']) * BLOCK
    if len(pages_blob) != expected:
        sys.exit(f'{args.pages}: {len(pages_blob)} bytes, the manifest names {expected}')
    if hashlib.sha256(pages_blob).hexdigest() != manifest['pages_sha256']:
        sys.exit(f'{args.pages}: sha256 does not match the manifest')

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open('wb') as out:
        out.truncate(logical)
        # The seed: extents in order, each written at its own offset in the logical device.
        cursor = 32 + count * 16
        for i in range(count):
            at, length = read_u64(seed, 32 + i * 16), read_u64(seed, 40 + i * 16)
            if at + length > logical or cursor + length > len(seed):
                sys.exit(f'{args.seed}: extent {i} ({at}+{length}) leaves the seed or the device')
            out.seek(at)
            out.write(seed[cursor:cursor + length])
            cursor += length
        # The store: one run after another, in the manifest order the dump wrote them.
        position = 0
        for start, length in manifest['runs']:
            if start + length > logical // BLOCK:
                sys.exit(f'run {start}+{length} leaves the {logical // BLOCK}-page device')
            out.seek(start * BLOCK)
            out.write(pages_blob[position:position + length * BLOCK])
            position += length * BLOCK

    print(f'{args.out}: {logical} bytes ({logical // (1024 ** 3)} GiB), '
          f'{manifest["pages_present"]} of {manifest["pages"]} pages from the store')
    if args.sparse_check:
        print(f'allocated blocks: {args.out.stat().st_blocks * 512} bytes')
    print('next: hdiutil attach -readonly -noverify -nobrowse '
          f'{args.out}   # then read /Volumes/<Data>/mobile/Library/Logs/CrashReporter')
    return 0


if __name__ == '__main__':
    sys.exit(main())
