#!/usr/bin/env python3
"""Add the owner module for our Metal plugin to the boot trust bundle.

Follows the same format and the same order as UniXNU/scripts/make-owner-trust-bundle.py:
one owner module carrying the plugin's CDHashes, followed by the original Apple modules
**byte for byte**. That script reads its originals from build/original-static-system-trust
(which a full upstream workspace produces); this device workspace builds the payload from
.cache/firmware/ipsw-21H461-trust.bundle, so this script takes that bundle as the base and
keeps every module in it unchanged.

Inputs
  --bundle   the trust bundle the payload would have carried anyway (Apple modules)
  --trust    build/adreno-metal-plugin/trust.json (cdhash, daemon_cdhash, turnip_cdhash).
             Optional: a payload that carries no GPU plugin (for example an audio-only one)
             has nothing to read from it and passes only --extra-cdhash.
  --extra-cdhash  additional CDHash, repeatable (diagnostic probes, the DaguAudio HAL driver)
Output
  the same bundle with one owner module prepended

Why the owner module exists: the plugin bundle, the probe daemon and the Turnip library run
from owner Data, so AMFI rejects them unless their CDHashes are in a trust module the kernel
loads. The reference implementation does exactly this ("appends their CDHashes to the owner
trust bundle"), and DarwinBoot hands the whole bundle to the kernel as before.
"""
import argparse
import hashlib
import json
import struct
import sys
import uuid
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--bundle', type=Path, required=True, help='base trust bundle (Apple modules)')
    parser.add_argument('--trust', type=Path,
                        help='build/adreno-metal-plugin/trust.json (omit when there is no GPU plugin)')

    parser.add_argument('--extra-cdhash', action='append', default=[],
                        help='额外的 CDHash（例如诊断探针），可重复')
    # Entry byte 22 of TrustCacheEntry2_t (EXTERNAL_HEADERS/TrustCache/RawTypes.h:94-101). It stays 0
    # (the historic value of this script, and the one every extra CDHash got until v49) unless named
    # here: AMFI evaluates a per-category launch-constraint template, and 0 reads as unassigned.
    parser.add_argument('--entry-constraint-category', action='append', default=[],
                        metavar='CDHASH:VALUE',
                        help='constraintCategory (0..255) for the entry whose CDHash starts with CDHASH; '
                             'repeatable, every entry not named here keeps 0')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    base = args.bundle.read_bytes()
    count = struct.unpack_from('<I', base)[0]
    offsets = list(struct.unpack_from('<%dI' % count, base, 4))
    modules = []
    for index in range(count):
        start = offsets[index]
        end = offsets[index + 1] if index + 1 < count else len(base)
        modules.append(base[start:end])
    if not modules:
        raise SystemExit('base bundle has no trust modules')

    wanted, names = [], []
    if args.trust is not None:
        trust = json.loads(args.trust.read_text())
        wanted += [trust['cdhash'], trust['daemon_cdhash'], trust['turnip_cdhash']]
        names += ['plugin', 'daemon', 'turnip']
    wanted += list(args.extra_cdhash)
    names += ['extra'] * len(args.extra_cdhash)
    if not wanted:
        raise SystemExit('nothing to trust: pass --trust, --extra-cdhash, or both')
    hashes = sorted({bytes.fromhex(value) for value in wanted})
    if len(hashes) != len(set(wanted)):
        raise SystemExit('duplicate CDHash in the plugin build')

    categories = {}
    for spec in args.entry_constraint_category:
        prefix, separator, value = spec.partition(':')
        if not separator:
            raise SystemExit('--entry-constraint-category wants CDHASH:VALUE, got %r' % spec)
        try:
            category = int(value, 0)
        except ValueError:
            raise SystemExit('constraintCategory %r is not a number' % value)
        if not 0 <= category <= 0xFF:
            raise SystemExit('constraintCategory %d is outside 0..255' % category)
        matches = [h for h in hashes if h.hex().startswith(prefix.lower())]
        if len(matches) != 1:
            raise SystemExit('--entry-constraint-category %s: %r matches %d CDHashes, want exactly one'
                             % (spec, prefix, len(matches)))
        categories[matches[0]] = category

    identifier = uuid.uuid5(uuid.NAMESPACE_URL,
                            'org.blu-sharky.adreno-metal:' + ''.join(h.hex() for h in hashes))
    owner = struct.pack('<I16sI', 2, identifier.bytes, len(hashes))
    owner += b''.join(h + bytes([2, 0, categories.get(h, 0), 0]) for h in hashes)

    ordered = [owner, *modules]
    # The module table is "u32 count" followed by count u32 offsets; the modules start right after
    # it (this base bundle has three modules, so the header is 4 + 3*4 = 16 bytes, but a fourth
    # module makes it 20 — DarwinBoot validates `Start >= 4 + Count*4` and 4-byte alignment only).
    header = 4 + 4 * len(ordered)
    cursor, starts = header, []
    for module in ordered:
        starts.append(cursor)
        cursor += len(module)
    table = struct.pack('<I', len(ordered)) + struct.pack('<%dI' % len(ordered), *starts)
    blob = table.ljust(header, b'\0') + b''.join(ordered)
    if len(blob) != cursor:
        raise SystemExit('bundle layout error')

    args.output.write_bytes(blob)
    print(f'owner trust bundle: {args.output} ({len(blob)} bytes, {len(ordered)} modules)')
    for name, value in zip(names, wanted):
        print(f'  {name:7s} {value}')
    for h in hashes:
        if h in categories:
            print(f'  category {h.hex()} = {categories[h]}')
    print(f'  base    {args.bundle} sha256 {hashlib.sha256(base).hexdigest()[:16]}… (modules unchanged)')


if __name__ == '__main__':
    sys.exit(main())
