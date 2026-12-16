#!/usr/bin/env python3
"""Compile and sign `dagu-diagd` (manual start/stop in-board diagnostic daemon).

This is a **module builder**: one product, build/dagu-diag/dagu-diagd. The install path, the launchd job
and the signed cache are declared in package/core/SysHook/hooks/ipados-17.7.11-21H461/diagd.toml and
produced by scripts/dagu/compose-hooks.py (Phase 3 split); this script no longer touches
launchd.plist, signs no cache and writes no addon.

  build/dagu-diag/dagu-diagd              package/core/Common/hwmonitor/diagd/{diagd_core.c,dagu_diagd.mm}
                                          compiled for arm64-apple-ios17.0 and signed ad-hoc with
                                          4 KiB pages, identifier org.unixnu.dagu-diagd and
                                          dagu-diagd-entitlements.plist (the single no-container
                                          entitlement, so CrashReporter's .ips directory opens);
  build/dagu-diag/diag-build-meta.json    the CDHash / sha256 metadata of that binary.

diagd.toml consumes exactly that file:

  [[files]]            dst = "wifi-bin/dagu-diagd"  src = build/dagu-diag/dagu-diagd  mode = 0755
  [[launchd.add_jobs]] the org.unixnu.dagu-diagd job
  [[trust_entries]]    dagu-diagd, category 7

The binary lands in wifi-bin/ because the existing wifi-bin -> /usr/libexec union mount exposes it at
/usr/libexec/dagu-diagd (iPadOS 21H461 xpcproxy System Policy denies process-exec* under
/private/var/), and reusing the mount keeps the on-device path identical to the golden baseline. The job
stays **manual start/stop only**:

    KeepAlive = { PathState = { /var/mobile/Media/diag/enable = true } }
    RunAtLoad = false

so nothing starts at boot; `_work/tools/monitor/dagu-diagctl start` creates the flag over AFC and
launchd spawns the daemon, `dagu-diagctl stop` (or POST /api/stop, which unlinks the flag itself)
removes it and launchd lets the process go for good. The job and the cache it lands in belong to
compose-hooks.py now; the unit TOML is the only copy of that declaration.

AMFI still needs the daemon's CDHash in the owner trust module, but compose-hooks.py emits it from
diagd.toml [[trust_entries]] (constraintCategory 7, the value this daemon has always shipped with), so
no hand-copied CDHash is needed here any more.

Usage (host, macOS: needs Xcode's iphoneos SDK and codesign, nothing else):

    # compile and sign
    scripts/dagu/userland/dagu-diag-userland.py

    # re-verify what a previous run left behind (no compiler, no writes)
    scripts/dagu/userland/dagu-diag-userland.py --check

    # host test: sources, entitlements, the signed product and the readers' refusals
    scripts/dagu/userland/dagu-diag-userland.py --self-test

    # then let the orchestrator compose the addon and the launchd cache:
    python3 scripts/dagu/compose-hooks.py

Nothing here writes outside build/dagu-diag.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import plistlib
import re
import struct
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]                 # scripts/dagu/userland/<name>.py -> UniXNU-dagu
DIAGD_DIR = REPO / 'package/core/Common/hwmonitor/diagd'
BUILD = REPO / 'build/dagu-diag'
DIAGD = BUILD / 'dagu-diagd'
META = BUILD / 'diag-build-meta.json'
ENTITLEMENTS = DIAGD_DIR / 'dagu-diagd-entitlements.plist'
CORE_C = DIAGD_DIR / 'diagd_core.c'
CORE_H = DIAGD_DIR / 'diagd_core.h'
DAEMON_MM = DIAGD_DIR / 'dagu_diagd.mm'

TARGET_TRIPLE = 'arm64-apple-ios17.0'
PAGE_SIZE = 4096
IDENT_DAEMON = 'org.unixnu.dagu-diagd'
# The one entitlement the daemon ships (diagd.toml names the same binary; the trust entry does not
# carry entitlements, the signed binary does, so the pin lives here beside the signature).
ENTITLEMENT_KEYS = ('com.apple.private.security.no-container',)

ENABLE_FLAG = '/var/mobile/Media/diag/enable'
# Installed into wifi-bin/ so the existing wifi-bin -> /usr/libexec union-mount exposes the binary
# at /usr/libexec/dagu-diagd (iPadOS 21H461 xpcproxy System Policy denies process-exec* under
# /private/var/). Declared by diagd.toml; kept here for the post-build hint.
DAEMON_BIN = '/usr/libexec/dagu-diagd'

MH_MAGIC_64 = 0xFEEDFACF
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CS_SLOT_CODE_DIRECTORY = 0


class DiagError(SystemExit):
    """die() raises this; --self-test catches it to prove a gate really refuses."""


def die(message):
    raise DiagError('dagu-diag-userland: ' + message)


def rel(path):
    try:
        return str(Path(path).resolve().relative_to(REPO))
    except ValueError:
        return str(path)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, **kwargs)
    if result.returncode:
        die('command failed (%d): %s\n%s%s' % (result.returncode,
                                               ' '.join(str(part) for part in command),
                                               result.stdout or '', result.stderr or ''))
    return result


def write_json(path, payload):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, indent=2) + '\n', encoding='utf-8')


# --------------------------------------------------------------------------------------------------
# Mach-O / CodeDirectory readers over bytes (the CDHash comes out of the file, not out of a tool).
# --------------------------------------------------------------------------------------------------
def signature_superblob(data):
    if len(data) < 32 or struct.unpack_from('<I', data, 0)[0] != MH_MAGIC_64:
        die('not a thin 64-bit Mach-O')
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at, link = 32, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == LC_CODE_SIGNATURE:
            link = struct.unpack_from('<II', data, at + 8)
        at += size
    if link is None:
        die('no LC_CODE_SIGNATURE')
    dataoff, datasize = link
    if dataoff + datasize > len(data) or datasize < 12:
        die('LC_CODE_SIGNATURE runs past the file')
    magic, length, count = struct.unpack_from('>III', data, dataoff)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or not 12 <= length <= datasize:
        die('malformed code signature superblob')
    superblob = data[dataoff:dataoff + length]
    blobs = {}
    for index in range(count):
        kind, offset = struct.unpack_from('>II', superblob, 12 + 8 * index)
        size = struct.unpack_from('>I', superblob, offset + 4)[0]
        blobs[kind] = superblob[offset:offset + size]
    return superblob, blobs


def code_directory_info(data):
    """Identifier, page size and CDHash of a signed Mach-O image."""
    _superblob, blobs = signature_superblob(data)
    if CS_SLOT_CODE_DIRECTORY not in blobs:
        die('no CodeDirectory in the signature')
    cd = blobs[CS_SLOT_CODE_DIRECTORY]
    if struct.unpack_from('>I', cd, 0)[0] != CSMAGIC_CODEDIRECTORY:
        die('unexpected CodeDirectory magic')
    ident_offset = struct.unpack_from('>I', cd, 20)[0]
    limit = struct.unpack_from('>I', cd, 32)[0]
    hash_size, hash_type, page_shift = cd[36], cd[37], cd[39]
    identifier = cd[ident_offset:cd.index(b'\0', ident_offset)].decode()
    if hash_type != 2:
        die('CodeDirectory hash type %d is not SHA-256' % hash_type)
    return {'version': struct.unpack_from('>I', cd, 8)[0], 'identifier': identifier,
            'page_size': 1 << page_shift, 'hash_size': hash_size, 'executable_limit': limit,
            'cdhash': hashlib.sha256(cd).digest()[:20].hex(), 'code_directory': cd}


# --------------------------------------------------------------------------------------------------
# Toolchain
# --------------------------------------------------------------------------------------------------
def sdk():
    result = subprocess.run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'],
                            capture_output=True, text=True)
    path = Path(result.stdout.strip())
    if result.returncode or not path.is_dir():
        die('no iphoneos SDK: xcrun --sdk iphoneos --show-sdk-path failed (this script needs Xcode)')
    return path


def build_daemon():
    for source in (CORE_C, CORE_H, DAEMON_MM, ENTITLEMENTS):
        if not source.is_file():
            die('missing source %s' % rel(source))
    sdk_path = sdk()
    clang = run(['xcrun', '-f', 'clang']).stdout.strip()
    BUILD.mkdir(parents=True, exist_ok=True)
    # -g0, not -g: DWARF embeds a per-TU timestamp, which would make every build a different image
    # (and so a different CDHash) although the code was identical.
    command = [clang, '-target', TARGET_TRIPLE, '-isysroot', sdk_path, '-O2', '-g0',
               '-Wno-incompatible-sysroot', '-Wall', '-Wextra', '-Werror', '-fobjc-arc',
               '-o', str(DIAGD), str(CORE_C), str(DAEMON_MM),
               # .mm is Objective-C++; clang's driver does not add libc++ for it, and the TU
               # still references the C++ exception personality, so link the runtime explicitly.
               '-framework', 'Foundation', '-framework', 'CoreFoundation', '-lc++']
    run(command)
    return sdk_path


def read_entitlements():
    try:
        return plistlib.loads(ENTITLEMENTS.read_bytes())
    except (OSError, plistlib.InvalidFileException) as error:
        die('cannot read %s: %s' % (rel(ENTITLEMENTS), error))


def inspect_daemon():
    """Verify the ad-hoc signature and return the numbers the trust module and the pins need."""
    if not DIAGD.is_file():
        die('missing %s; run the script without --check first' % rel(DIAGD))
    run(['codesign', '--verify', '--strict', str(DIAGD)])
    data = DIAGD.read_bytes()
    info = code_directory_info(data)
    display = subprocess.run(['codesign', '--display', '--verbose=4', str(DIAGD)],
                             capture_output=True, text=True)
    if display.returncode:
        die('%s: codesign --display failed\n%s' % (rel(DIAGD), display.stderr))
    match = re.search(r'^CDHash=([0-9a-f]{40})$', display.stderr, re.M)
    if not match:
        die('%s: codesign printed no CDHash\n%s' % (rel(DIAGD), display.stderr))
    if match.group(1) != info['cdhash']:
        die('%s: codesign CDHash %s != the CodeDirectory hash %s'
            % (rel(DIAGD), match.group(1), info['cdhash']))
    if info['identifier'] != IDENT_DAEMON:
        die('%s: identifier %r != %r' % (rel(DIAGD), info['identifier'], IDENT_DAEMON))
    if info['page_size'] != PAGE_SIZE:
        die('%s: CodeDirectory page size %d != %d' % (rel(DIAGD), info['page_size'], PAGE_SIZE))
    page = re.search(r'^Page size=(\d+)$', display.stderr, re.M)
    if page is not None and int(page.group(1)) != PAGE_SIZE:
        die('%s: codesign says page size %s, not %d' % (rel(DIAGD), page.group(1), PAGE_SIZE))
    entitlements = read_entitlements()
    if set(entitlements) != set(ENTITLEMENT_KEYS):
        die('%s: the signed entitlements are %s, expected exactly %s'
            % (rel(ENTITLEMENTS), sorted(entitlements), sorted(ENTITLEMENT_KEYS)))
    return {'path': rel(DIAGD), 'bytes': len(data), 'sha256': sha256(data),
            'cdhash': info['cdhash'], 'identifier': info['identifier'],
            'page_size': info['page_size'], 'executable_limit': info['executable_limit'],
            'entitlements': sorted(entitlements), 'codesign': display.stderr}


def measure_daemon():
    """Sign with the entitlements with 4 KiB pages, then verify what was written."""
    if not DIAGD.is_file():
        die('missing %s; run the script without --check first' % rel(DIAGD))
    run(['codesign', '--force', '--sign', '-', '--pagesize', str(PAGE_SIZE),
         '--identifier', IDENT_DAEMON, '--entitlements', str(ENTITLEMENTS), str(DIAGD)])
    return inspect_daemon()


# --------------------------------------------------------------------------------------------------
# Modes
# --------------------------------------------------------------------------------------------------
def build():
    sdk_path = build_daemon()
    daemon = measure_daemon()
    print('daemon: %s (%d B, CDHash %s, %s, pages %d)'
          % (rel(DIAGD), daemon['bytes'], daemon['cdhash'], TARGET_TRIPLE, daemon['page_size']))
    print('daemon: entitlements %s' % ', '.join(daemon['entitlements']))
    print('daemon: sdk %s' % sdk_path)

    meta = {
        'schema': 2,
        'stage': 'module product only; compose-hooks.py owns the addon, the launchd job and the cache '
                 'signature',
        'target': {'triple': TARGET_TRIPLE, 'page_size': PAGE_SIZE, 'sdk': str(sdk_path)},
        'mode': 'manual start/stop only',
        'enable_flag': ENABLE_FLAG,
        'daemon': daemon,
        'consumer': 'package/core/SysHook/hooks/ipados-17.7.11-21H461/diagd.toml '
                    '([[files]] wifi-bin/dagu-diagd, [[launchd.add_jobs]], [[trust_entries]])',
        'next': 'python3 scripts/dagu/compose-hooks.py',
    }
    write_json(META, meta)
    print('meta:   %s' % rel(META))
    print('enable: %s appears -> launchd starts %s; it disappears -> the daemon stops for good'
          % (ENABLE_FLAG, DAEMON_BIN))
    print('next:   python3 scripts/dagu/compose-hooks.py')
    return meta


def check():
    info = inspect_daemon()
    print('check:  %s CDHash %s, %d B, %s, pages %d, entitlements %s'
          % (rel(DIAGD), info['cdhash'], info['bytes'], info['identifier'], info['page_size'],
             ', '.join(info['entitlements'])))

    if META.is_file():
        meta = json.loads(META.read_text())
        if meta.get('schema') != 2:
            print('check:  %s predates the Phase 3 split; rerun the script to refresh it'
                  % rel(META))
        else:
            expected = meta['daemon']
            for key, value in (('sha256', info['sha256']), ('bytes', info['bytes']),
                               ('cdhash', info['cdhash'])):
                if expected.get(key) != value:
                    die('%s: %s is %r, %s says %r (was the binary rebuilt without re-signing?)'
                        % (rel(DIAGD), key, value, rel(META), expected.get(key)))
            print('check:  %s matches %s' % (rel(DIAGD), rel(META)))
    else:
        print('check:  no %s yet (a build run writes it)' % rel(META))
    print('check:  the product is ready for python3 scripts/dagu/compose-hooks.py')


def self_test():
    """Host test: the source set, the signed product (when built) and the readers' refusals."""
    checks = 0

    def check(condition, message):
        nonlocal checks
        checks += 1
        if not condition:
            die('self-test FAILED (%d checks): %s' % (checks, message))

    def refuses(action, message):
        nonlocal checks
        checks += 1
        try:
            action()
        except SystemExit:
            return
        die('self-test FAILED (%d checks): %s' % (checks, message))

    # 1. The four inputs build_daemon() needs, and the single entitlement pin.
    for source in (CORE_C, CORE_H, DAEMON_MM, ENTITLEMENTS):
        check(source.is_file(), 'missing source %s' % rel(source))
    entitlements = read_entitlements()
    check(set(entitlements) == set(ENTITLEMENT_KEYS),
          'entitlements are not the single pinned key')

    # 2. The signed product, when it has been built.
    if DIAGD.is_file():
        info = inspect_daemon()
        check(info['page_size'] == PAGE_SIZE, 'the built daemon does not use 4 KiB pages')
        check(info['identifier'] == IDENT_DAEMON, 'the built daemon identifier')
        check(len(info['cdhash']) == 40 and bytes.fromhex(info['cdhash']), 'the daemon CDHash')
        check(set(info['entitlements']) == set(ENTITLEMENT_KEYS),
              'the signed entitlements are not the pinned key')
        print('self-test: %s CDHash %s' % (rel(DIAGD), info['cdhash']))
    else:
        print('self-test: note -- %s not built yet; run the script to include it' % rel(DIAGD))

    # 3. The byte readers refuse anything that is not a signed Mach-O.
    refuses(lambda: code_directory_info(bytes(64)),
            'a file that is not a Mach-O is accepted')
    refuses(lambda: code_directory_info(struct.pack('<IIII', MH_MAGIC_64, 0, 0, 0) + bytes(64)),
            'a Mach-O without LC_CODE_SIGNATURE is accepted')

    print('self-test: %d checks passed (sources, entitlements, signed product, reader refusals)'
          % checks)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true',
                        help='verify the product of a previous run (no compiler, no writes)')
    parser.add_argument('--self-test', '--test', dest='self_test', action='store_true',
                        help='host test: sources, entitlements, the signed product, reader refusals')
    args = parser.parse_args()
    if args.check and args.self_test:
        die('--check and --self-test are mutually exclusive')
    if args.check:
        check()
    elif args.self_test:
        self_test()
    else:
        build()


if __name__ == '__main__':
    main()
