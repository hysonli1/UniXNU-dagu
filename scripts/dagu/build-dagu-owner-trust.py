#!/usr/bin/env python3
"""Add the owner module for our Metal plugin (and any other owner CDHash) to the boot trust bundle.

Follows the same format and the same order as UniXNU/scripts/make-owner-trust-bundle.py:
one owner module carrying the plugin's CDHashes, followed by the original Apple modules
**byte for byte**. That script reads its originals from build/original-static-system-trust
(which a full upstream workspace produces); this device workspace builds the payload from
.cache/firmware/ipsw-21H461-trust.bundle, so this script takes that bundle as the base and
keeps every module in it unchanged.

Inputs
  --bundle   the trust bundle the payload would have carried anyway (Apple modules).
             Optional when --manifest names a base_bundle; the command line wins over the manifest.
  --manifest build/hooks/hooks-trust.json, written by compose-hooks.py:
             {"schema_version": 1, "os_profile": "...", "base_bundle": "...",
              "entries": [{"name": "...", "cdhash": "<40 hex>", "category": 0}]}
             Every CDHash is validated as exactly 40 hex characters (lower-cased), every
             category as an int in 0..255, and duplicate names are rejected outright so a
             stale hand-edited manifest cannot silently carry two categories for one CDHash.
  --trust    build/adreno-metal-plugin/trust.json (cdhash, daemon_cdhash, turnip_cdhash).
             Optional: a payload that carries no GPU plugin (for example an audio-only one)
             has nothing to read from it and passes only --extra-cdhash.
  --extra-cdhash  additional CDHash, repeatable (diagnostic probes, the DaguAudio HAL driver)
  --entry-constraint-category  CDHASH:VALUE override of entry byte 22 (constraintCategory);
             CDHASH may be the full 40 hex (exact match, preferred) or a unique prefix.
  --self-test  exercise every validation rule and byte-compare against the real device bundle,
             entirely inside tempfile.TemporaryDirectory (writes nothing into the workspace).
Output
  the same bundle with one owner module prepended.

Why the owner module exists: the plugin bundle, the probe daemon and the Turnip library run
from owner Data, so AMFI rejects them unless their CDHashes are in a trust module the kernel
loads. The reference implementation does exactly this ("appends their CDHashes to the owner
trust bundle"), and DarwinBoot hands the whole bundle to the kernel as before.

Layout (module 0 only; base modules are copied untouched):
  module header 24 B   u32 version(=2) + 16 B uuid + u32 count
  entry         24 B   cdhash[20] + hashType(=2) + flags(=0) + category + pad(=0)
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

HEX40 = re.compile(r'^[0-9a-f]{40}$')
HEX_PREFIX = re.compile(r'^[0-9a-f]{1,40}$')
MODULE_HEADER = 24
ENTRY_SIZE = 24
UUID_NAMESPACE = 'org.blu-sharky.adreno-metal:'


def die(message):
    raise SystemExit(message)


def normalize_cdhash(value, where):
    if not isinstance(value, str):
        die('%s: CDHash must be a string, got %r' % (where, value))
    text = value.strip().lower()
    if not HEX40.match(text):
        die('%s: CDHash %r is not 40 hexadecimal characters' % (where, value))
    return text


def normalize_category(value, where):
    if isinstance(value, bool) or not isinstance(value, int):
        die('%s: category must be an integer 0..255, got %r' % (where, value))
    if not 0 <= value <= 0xFF:
        die('%s: category %d is outside 0..255' % (where, value))
    return value


def load_manifest(path):
    """Read hooks-trust.json -> (base_bundle path or None, entries). Rejects duplicate CDHashes."""
    try:
        data = json.loads(path.read_text())
    except OSError as exc:
        die('cannot read manifest %s: %s' % (path, exc))
    except json.JSONDecodeError as exc:
        die('manifest %s is not valid JSON: %s' % (path, exc))
    if not isinstance(data, dict):
        die('manifest %s: top level must be an object' % path)
    version = data.get('schema_version', 1)
    if version != 1:
        die('manifest %s: unsupported schema_version %r (want 1)' % (path, version))
    raw_entries = data.get('entries')
    if not isinstance(raw_entries, list) or not raw_entries:
        die('manifest %s: "entries" must be a non-empty list' % path)

    entries, seen = [], {}
    for index, raw in enumerate(raw_entries):
        where = 'manifest %s entry %d' % (path, index)
        if not isinstance(raw, dict):
            die('%s: entry must be an object, got %r' % (where, raw))
        name = raw.get('name', 'entry-%02d' % index)
        if not isinstance(name, str) or not name.strip():
            die('%s: "name" must be a non-empty string, got %r' % (where, name))
        name = name.strip()
        cdhash = normalize_cdhash(raw.get('cdhash'), where)
        category = normalize_category(raw['category'], where) if 'category' in raw else 0
        if cdhash in seen:
            die('%s: duplicate CDHash %s (already listed as %r); the manifest must list each '
                'CDHash exactly once' % (where, cdhash, seen[cdhash]))
        seen[cdhash] = name
        entries.append({'cdhash': cdhash, 'name': name, 'category': category})

    base = data.get('base_bundle')
    if base is not None and (not isinstance(base, str) or not base.strip()):
        die('manifest %s: "base_bundle" must be a non-empty string or omitted' % path)
    return (Path(base.strip()) if base else None), entries


def load_trust(path):
    try:
        data = json.loads(path.read_text())
    except OSError as exc:
        die('cannot read --trust %s: %s' % (path, exc))
    except json.JSONDecodeError as exc:
        die('--trust %s is not valid JSON: %s' % (path, exc))
    entries = []
    for key, name in (('cdhash', 'plugin'), ('daemon_cdhash', 'daemon'), ('turnip_cdhash', 'turnip')):
        if key not in data:
            die('--trust %s: missing %r' % (path, key))
        entries.append({'cdhash': normalize_cdhash(data[key], '--trust %s:%s' % (path, key)),
                        'name': name, 'category': 0})
    return entries


def resolve_entries(entries, strict):
    """Deduplicate CDHashes for real (the old len(set()) check could never fire)."""
    groups, order = {}, []
    for entry in entries:
        if entry['cdhash'] not in groups:
            order.append(entry['cdhash'])
        groups.setdefault(entry['cdhash'], []).append(entry)
    resolved = []
    for cdhash in order:
        group = groups[cdhash]
        if len(group) > 1:
            names = ', '.join(e['name'] for e in group)
            categories = sorted({e['category'] for e in group})
            if strict:
                die('duplicate CDHash %s in manifest (%s); list it exactly once' % (cdhash, names))
            if len(categories) > 1:
                die('duplicate CDHash %s with conflicting categories %s (%s)'
                    % (cdhash, categories, names))
            print('note: duplicate CDHash %s (%s) with the same category %d: deduplicated'
                  % (cdhash, names, categories[0]), file=sys.stderr)
        resolved.append(dict(group[0]))
    if len(resolved) != len({e['cdhash'] for e in resolved}):
        die('internal error: duplicate CDHash survived resolution')
    return resolved


def apply_categories(entries, specs):
    """--entry-constraint-category CDHASH:VALUE; full 40 hex is an exact match, a prefix must be unique."""
    by_hash = {e['cdhash']: e for e in entries}
    known = sorted(by_hash)
    for spec in specs:
        prefix, separator, value = spec.partition(':')
        if not separator:
            die('--entry-constraint-category wants CDHASH:VALUE, got %r' % spec)
        prefix = prefix.strip().lower()
        if not HEX_PREFIX.match(prefix):
            die('--entry-constraint-category %s: %r is not a hexadecimal CDHash, 1..40 chars'
                % (spec, prefix))
        try:
            category = int(value, 0)
        except ValueError:
            die('constraintCategory %r is not a number' % value)
        category = normalize_category(category, '--entry-constraint-category %s' % spec)
        if len(prefix) == 40:
            if prefix not in by_hash:
                die('--entry-constraint-category %s: no entry has CDHash %s (exact match)'
                    % (spec, prefix))
            matches = [prefix]
        else:
            matches = [h for h in known if h.startswith(prefix)]
            if len(matches) != 1:
                die('--entry-constraint-category %s: prefix %r matches %d CDHashes, want exactly one'
                    % (spec, prefix, len(matches)))
        by_hash[matches[0]]['category'] = category


def split_modules(blob):
    if len(blob) < 4:
        die('trust bundle is too short: %d bytes' % len(blob))
    count = struct.unpack_from('<I', blob)[0]
    if not 1 <= count <= 1024 or len(blob) < 4 + 4 * count:
        die('trust bundle module table is invalid (count=%d, %d bytes)' % (count, len(blob)))
    offsets = list(struct.unpack_from('<%dI' % count, blob, 4))
    header = 4 + 4 * count
    modules = []
    for index in range(count):
        start = offsets[index]
        end = offsets[index + 1] if index + 1 < count else len(blob)
        if start % 4 or not header <= start < end <= len(blob):
            die('trust bundle module %d has an invalid offset range %d..%d' % (index, start, end))
        modules.append(blob[start:end])
    return modules


def resolve_base_path(base_path, manifest_path):
    if base_path.is_absolute() or base_path.exists():
        return base_path
    tried = [base_path]
    repo_root = Path(__file__).resolve().parents[2]
    tried.append(repo_root / base_path)
    if manifest_path is not None:
        tried.append(manifest_path.resolve().parent / base_path)
    for candidate in tried[1:]:
        if candidate.exists():
            return candidate
    die('base bundle %r not found (tried %s)' % (str(base_path), ', '.join(str(p) for p in tried)))


def build_bundle(base_bytes, base_modules, entries, out_path, base_label='bundle'):
    hashes = sorted(bytes.fromhex(e['cdhash']) for e in entries)
    if len(hashes) != len({h for h in hashes}):
        die('internal error: duplicate CDHash reached the bundle writer')
    categories = {bytes.fromhex(e['cdhash']): e['category'] for e in entries}
    names = {bytes.fromhex(e['cdhash']): e['name'] for e in entries}

    identifier = uuid.uuid5(uuid.NAMESPACE_URL, UUID_NAMESPACE + ''.join(h.hex() for h in hashes))
    owner = struct.pack('<I16sI', 2, identifier.bytes, len(hashes))
    owner += b''.join(h + bytes([2, 0, categories[h], 0]) for h in hashes)
    if len(owner) != MODULE_HEADER + ENTRY_SIZE * len(hashes):
        die('internal error: owner module layout is not 24 + 24n bytes')

    ordered = [owner, *base_modules]
    header = 4 + 4 * len(ordered)
    cursor, starts = header, []
    for module in ordered:
        starts.append(cursor)
        cursor += len(module)
    if header % 4:
        die('internal error: module table is not 4-byte aligned')
    table = struct.pack('<I', len(ordered)) + struct.pack('<%dI' % len(ordered), *starts)
    blob = table.ljust(header, b'\0') + b''.join(ordered)
    if len(blob) != cursor:
        die('bundle layout error')

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    print('owner trust bundle: %s (%d bytes, %d modules)' % (out_path, len(blob), len(ordered)))
    print('  module 0: %d B header + %d B/entry x %d, written in ascending CDHash order'
          % (MODULE_HEADER, ENTRY_SIZE, len(hashes)))
    # Printed in the exact order the module writes them (ascending), so line N is entry N.
    for h in hashes:
        print('  %s  cat=%d  %s' % (h.hex(), categories[h], names[h]))
    print('  base    %s sha256 %s (modules 1..%d byte-identical)'
          % (base_label, hashlib.sha256(base_bytes).hexdigest()[:16] + '...', len(ordered) - 1))
    return blob, owner


def run_main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--manifest', type=Path,
                        help='hooks-trust.json from compose-hooks.py (entries + optional base_bundle)')
    parser.add_argument('--bundle', type=Path,
                        help='base trust bundle (Apple modules); overrides the manifest base_bundle')
    parser.add_argument('--trust', type=Path,
                        help='build/adreno-metal-plugin/trust.json (omit when there is no GPU plugin)')
    parser.add_argument('--extra-cdhash', action='append', default=[],
                        help='额外的 CDHash（例如诊断探针），可重复')
    # Entry byte 22 of TrustCacheEntry2_t (EXTERNAL_HEADERS/TrustCache/RawTypes.h:94-101). It stays 0
    # (the historic value of this script, and the one every extra CDHash got until v49) unless named
    # here: AMFI evaluates a per-category launch-constraint template, and 0 reads as unassigned.
    parser.add_argument('--entry-constraint-category', action='append', default=[],
                        metavar='CDHASH:VALUE',
                        help='constraintCategory (0..255) for the entry whose CDHash is CDHASH (full '
                             '40 hex = exact, or a unique prefix); repeatable, every entry not named '
                             'here keeps 0')
    parser.add_argument('--self-test', action='store_true',
                        help='validate the script end to end in a temporary directory and exit')
    parser.add_argument('output', type=Path, nargs='?')
    args = parser.parse_args(argv)

    if args.self_test:
        if args.output is not None or args.manifest or args.bundle or args.trust \
                or args.extra_cdhash or args.entry_constraint_category:
            parser.error('--self-test takes no other arguments')
        return self_test()

    if args.output is None:
        parser.error('the output trust bundle path is required')

    entries, strict, manifest_base = [], False, None
    if args.manifest is not None:
        manifest_base, manifest_entries = load_manifest(args.manifest)
        entries += manifest_entries
        strict = True          # a manifest is machine written: duplicates are a configuration bug
    if args.trust is not None:
        entries += load_trust(args.trust)
    for value in args.extra_cdhash:
        entries.append({'cdhash': normalize_cdhash(value, '--extra-cdhash'),
                        'name': 'extra', 'category': 0})
    if not entries:
        die('nothing to trust: pass --manifest, --trust, --extra-cdhash, or a combination')
    entries = resolve_entries(entries, strict)
    apply_categories(entries, args.entry_constraint_category)

    base_path = args.bundle if args.bundle is not None else manifest_base
    if base_path is None:
        die('no base bundle: pass --bundle or give "base_bundle" in the manifest')
    base_path = resolve_base_path(base_path, args.manifest)
    try:
        base = base_path.read_bytes()
    except OSError as exc:
        die('cannot read base bundle %s: %s' % (base_path, exc))
    base_modules = split_modules(base)
    build_bundle(base, base_modules, entries, args.output, base_label=str(base_path))
    return 0


# ---------------------------------------------------------------- self-test

def _split(blob):
    return split_modules(blob)


def _entries_of(module):
    version, _identifier, count = struct.unpack_from('<I16sI', module)
    if len(module) != MODULE_HEADER + ENTRY_SIZE * count:
        raise AssertionError('module is %d bytes, expected %d+%d*%d'
                             % (len(module), MODULE_HEADER, ENTRY_SIZE, count))
    return [module[MODULE_HEADER + ENTRY_SIZE * i:MODULE_HEADER + ENTRY_SIZE * (i + 1)]
            for i in range(count)]


def self_test():
    repo = Path(__file__).resolve().parents[2]
    script = Path(__file__).resolve()
    base_path = repo / '.cache/firmware/ipsw-21H461-trust.bundle'
    device_path = (repo / '../UniXNU/build/adreno-metal-plugin/owner-trust.bundle').resolve()
    failures = []

    def check(name, condition, detail=''):
        if condition:
            print('PASS  %s' % name)
        else:
            print('FAIL  %s%s' % (name, (': ' + detail) if detail else ''))
            failures.append(name)

    base_bytes = base_path.read_bytes()
    base_modules = _split(base_bytes)

    def run_cli(arguments, cwd):
        proc = subprocess.run([sys.executable, str(script), *arguments],
                              cwd=str(cwd), capture_output=True, text=True)
        return proc.returncode, proc.stdout + proc.stderr

    with tempfile.TemporaryDirectory(prefix='dagu-owner-trust-selftest-') as tmp_name:
        tmp = Path(tmp_name)
        good = ('11' * 20, '22' * 20, '33' * 20)

        def write_manifest(name, entries, **extra):
            manifest = {'schema_version': 1, 'entries': entries, **extra}
            path = tmp / name
            path.write_text(json.dumps(manifest))
            return path

        # 1. a duplicate CDHash with conflicting categories must abort
        dup = write_manifest('dup.json', [
            {'name': 'a', 'cdhash': good[0], 'category': 0},
            {'name': 'b', 'cdhash': good[0].upper(), 'category': 7}])
        code, text = run_cli(['--manifest', str(dup), str(tmp / 'dup.bundle')], tmp)
        check('duplicate CDHash with conflicting categories is rejected',
              code != 0 and 'duplicate CDHash' in text, text.strip().splitlines()[-1] if text else 'no output')

        # 2. a CDHash that is not 40 hex must abort
        bad_hex = write_manifest('badhex.json', [{'name': 'x', 'cdhash': 'z' * 40, 'category': 0}])
        code, text = run_cli(['--manifest', str(bad_hex), str(tmp / 'badhex.bundle')], tmp)
        check('non 40-hex CDHash is rejected', code != 0 and '40 hexadecimal' in text)

        # 3. a category outside 0..255 must abort
        bad_cat = write_manifest('badcat.json', [{'name': 'x', 'cdhash': good[0], 'category': 256}])
        code, text = run_cli(['--manifest', str(bad_cat), str(tmp / 'badcat.bundle')], tmp)
        check('category 256 is rejected', code != 0 and 'outside 0..255' in text)

        # 4. a unique-prefix category match works; a full 40-hex match works and wins
        shared_prefix = '1a' + '22' * 19          # sorts after 11.. and shares the '1' prefix
        ambiguous = write_manifest('ambiguous.json', [
            {'name': 'a', 'cdhash': good[0], 'category': 0},
            {'name': 'b', 'cdhash': shared_prefix, 'category': 0}])
        code, text = run_cli(['--manifest', str(ambiguous), '--bundle', str(base_path),
                              '--entry-constraint-category', '1:3',
                              str(tmp / 'ambiguous.bundle')], tmp)
        check('ambiguous category prefix is rejected', code != 0 and 'matches 2 CDHashes' in text,
              text.strip().splitlines()[-1] if text else 'no output')
        code, text = run_cli(['--manifest', str(ambiguous), '--bundle', str(base_path),
                              '--entry-constraint-category', shared_prefix + ':9',
                              str(tmp / 'exact.bundle')], tmp)
        exact_modules = _split((tmp / 'exact.bundle').read_bytes()) if code == 0 else []
        check('full 40-hex category match is applied',
              code == 0 and len(exact_modules) == 4
              and exact_modules[0][MODULE_HEADER + 22] == 0
              and exact_modules[0][2 * MODULE_HEADER + 22] == 9)

        # 5. a normal manifest: 4 modules, 24 B header + 24 B/entry, strictly ascending entries,
        #    Apple modules byte-identical
        good_manifest = write_manifest('good.json', [
            {'name': 'cat7', 'cdhash': good[0], 'category': 7},
            {'name': 'cat0', 'cdhash': good[1], 'category': 0},
            {'name': 'cat3', 'cdhash': good[2], 'category': 3}])
        code, text = run_cli(['--manifest', str(good_manifest), '--bundle', str(base_path),
                              str(tmp / 'good.bundle')], tmp)
        check('manifest build succeeds', code == 0, text.strip())
        if code == 0:
            blob = (tmp / 'good.bundle').read_bytes()
            modules = _split(blob)
            entries = _entries_of(modules[0])
            hashes = [e[:20] for e in entries]
            check('4 modules in the output', len(modules) == 4)
            check('module 0 is 24 B header + 24 B/entry',
                  len(modules[0]) == MODULE_HEADER + ENTRY_SIZE * 3, '%d bytes' % len(modules[0]))
            check('entries are strictly ascending', hashes == sorted(hashes))
            check('module header version/count',
                  struct.unpack_from('<I', modules[0])[0] == 2
                  and struct.unpack_from('<I', modules[0], 20)[0] == 3)
            expected = [bytes.fromhex(h) + bytes([2, 0, cat, 0])
                        for h, cat in zip(sorted(good), (7, 0, 3))]
            check('entry tuple bytes are (cdhash, 2, 0, category, 0)',
                  entries == expected)
            check('module table header is 4 + 4*modules',
                  struct.unpack_from('<I', blob)[0] == 4
                  and struct.unpack_from('<I', blob, 4)[0] == 4 + 4 * 4)
            check('base modules 1..3 are byte-identical to the Apple base',
                  modules[1:] == base_modules)
            # printed order must equal the module order
            printed = [line.split()[0] for line in text.splitlines()
                       if re.match(r'^  [0-9a-f]{40}  cat=', line)]
            check('summary print order equals module write order',
                  printed == [h.hex() for h in hashes], '%r' % printed)

        # 6. the real device bundle: rebuild from its 11 entries and compare byte for byte
        if device_path.exists():
            device_modules = _split(device_path.read_bytes())
            device_entries = _entries_of(device_modules[0])
            device_categories = [e[22] for e in device_entries]
            device_manifest = write_manifest('device.json', [
                {'name': 'device-%02d' % i, 'cdhash': e[:20].hex(), 'category': e[22]}
                for i, e in enumerate(device_entries)], base_bundle=str(base_path))
            code, text = run_cli(['--manifest', str(device_manifest),
                                  str(tmp / 'device.bundle')], tmp)
            check('device manifest build succeeds', code == 0, text.strip())
            if code == 0:
                rebuilt = _split((tmp / 'device.bundle').read_bytes())
                rebuilt_entries = _entries_of(rebuilt[0])
                check('device: 4 modules', len(rebuilt) == 4)
                check('device: 11 entries rebuilt', len(rebuilt_entries) == 11)
                check('device: module 0 entries byte-identical to the real device bundle',
                      rebuilt_entries == device_entries)
                check('device: categories preserved (%s)' % device_categories,
                      [e[22] for e in rebuilt_entries] == device_categories)
                check('device: Apple modules 1..3 byte-identical to the Apple base',
                      rebuilt[1:] == base_modules)
                rebuilt_blob = (tmp / 'device.bundle').read_bytes()
                check('device: rebuilt bundle is byte-identical to the device bundle',
                      rebuilt_blob == device_path.read_bytes())
        else:
            check('device bundle present for the byte-for-byte test', False, str(device_path))

    print()
    if failures:
        print('self-test: %d failure(s): %s' % (len(failures), ', '.join(failures)))
        return 1
    print('self-test: all checks passed (temporary directory only, workspace untouched)')
    return 0


if __name__ == '__main__':
    sys.exit(run_main())
