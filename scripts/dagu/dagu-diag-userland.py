#!/usr/bin/env python3
"""Build, sign and package `dagu-diagd` (manual start/stop in-board diagnostic daemon) as an addon.

Three things come out of this script, all under build/:

  build/dagu-diag/dagu-diagd              package/common/monitor/diagd/{diagd_core.c,dagu_diagd.mm}
                                          compiled for arm64-apple-ios17.0 and signed ad-hoc with
                                          4 KiB pages, identifier org.unixnu.dagu-diagd and
                                          dagu-diagd-entitlements.plist (three private logging
                                          entitlements + no-container, so OSLogStore and
                                          CrashReporter both open);
  build/dagu-plugin/…-wifi-diag-addon.bin the Wi-Fi addon plus the daemon and one new launchd job.
                                          Every entry this script does not own stays byte-identical;
  build/dagu-diag/diag-overlay-meta.json  the CDHashes (daemon + new launchd cache), the job counts
                                          and the addon identity.

The launchd side is the same mechanism the Wi-Fi work proved: launchd loads every system job from
/System/Library/xpc/launchd.plist, so the job is added to that cache (one key, nothing else moves),
signed with the very same 4 KiB detached CodeDirectory builder this tree already uses --
`build_detached_codesig()` is imported from scripts/dagu/dagu-wifi-userland.py rather than copied, so
the two caches can never drift apart. The job is **manual start/stop only**:

    KeepAlive = { PathState = { /var/mobile/Media/diag/enable = true } }
    RunAtLoad = false

so nothing starts at boot; `_work/tools/monitor/dagu-diagctl start` creates the flag over AFC and
launchd spawns the daemon, `dagu-diagctl stop` (or POST /api/stop, which unlinks the flag itself)
removes it and launchd lets the process go for good.

The addon inherits the Wi-Fi addon (GPU + audio + lockdownd + Bluetooth + Wi-Fi + wallpaper). Whenever
that one moves, re-run `dagu-wifi-userland.py` first: this script keeps every entry it does not own
byte for byte -- a stale base would ship the previous launchd cache without a word.

Both new binaries/data files run from owner Data, so AMFI needs their CDHashes in the owner trust
module: `scripts/dagu/build-dagu-owner-trust.py --extra-cdhash <diagd> --extra-cdhash <cache>`. Both
keep the historic constraintCategory 0 (no GPU_TC_CATEGORY): the daemon is a fresh ad-hoc binary and
the cache is a data file.

Usage (host, macOS: needs Xcode's iphoneos SDK, codesign, and the UniXNU checkout beside this one):

    # compile, sign, merge the launchd job, write the addon + meta.json
    scripts/dagu/dagu-diag-userland.py

    # re-verify what a previous run left behind (no compiler, no addon rewrite)
    scripts/dagu/dagu-diag-userland.py --check

    # host test: pinned CDHashes, job merge, signature, addon round-trip, refusals
    scripts/dagu/dagu-diag-userland.py --self-test

Nothing here writes outside build/dagu-diag and build/dagu-plugin.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import plistlib
import re
import struct
import subprocess
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]                 # UniXNU-dagu
UNIXNU = REPO.parent / 'UniXNU'                            # official checkout (read-only for us)
DIAGD_DIR = REPO / 'package/common/monitor/diagd'
BUILD = REPO / 'build/dagu-diag'
PLUGIN = REPO / 'build/dagu-plugin'
DIAGD = BUILD / 'dagu-diagd'
META = BUILD / 'diag-overlay-meta.json'
ENTITLEMENTS = DIAGD_DIR / 'dagu-diagd-entitlements.plist'
CORE_C = DIAGD_DIR / 'diagd_core.c'
CORE_H = DIAGD_DIR / 'diagd_core.h'
DAEMON_MM = DIAGD_DIR / 'dagu_diagd.mm'
WIFI_SCRIPT = REPO / 'scripts/dagu/dagu-wifi-userland.py'
WIFI_META = REPO / 'build/dagu-wifi/wifi-overlay-meta.json'

DEFAULT_BASE = PLUGIN / 'dagu-gpu-audio-lockdown-bt-wifi-addon.bin'
DEFAULT_ADDON = PLUGIN / 'dagu-gpu-audio-lockdown-bt-wifi-diag-addon.bin'

TARGET_TRIPLE = 'arm64-apple-ios17.0'
PAGE_SIZE = 4096
IDENT_DAEMON = 'org.unixnu.dagu-diagd'
# The launchd cache keeps the identifier the Wi-Fi work shipped, so the CDHash changes only because
# the plist bytes changed -- one variable at a time when reading a device-side trust log.
CACHE_IDENT = 'org.unixnu.wifi.launchd-cache'

ENABLE_FLAG = '/var/mobile/Media/diag/enable'
# Installed into wifi-bin/ so the existing wifi-bin -> /usr/libexec union-mount exposes the binary
# at /usr/libexec/dagu-diagd (iPadOS 21H461 xpcproxy System Policy denies process-exec* under
# /private/var/).
DAEMON_BIN = '/usr/libexec/dagu-diagd'
DAEMON_JOB_KEY = '/System/Library/LaunchDaemons/org.unixnu.dagu-diagd.plist'
DAEMON_JOB = {
    'Label': 'org.unixnu.dagu-diagd',
    'UserName': 'root',
    'ProgramArguments': [DAEMON_BIN],
    'RunAtLoad': False,
    'KeepAlive': {
        'PathState': {
            ENABLE_FLAG: True,
        },
    },
    'ProcessType': 'Interactive',
}
# The three entries this script owns. Everything else in the addon must come out byte-identical.
DAEMON_ENTRY = ('wifi-bin/dagu-diagd', 0o755)
PLIST_ENTRY = ('xpc/launchd.plist', 0o644)
SIG_ENTRY = ('xpc/launchd.plist.sig', 0o644)
OWNED_ENTRIES = (DAEMON_ENTRY, PLIST_ENTRY, SIG_ENTRY)
# Jobs that have to survive the merge untouched, named for the summary (the merge proves every one).
WIFI_JOBS = ('/System/Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist',
             '/System/Library/LaunchDaemons/com.apple.BlueTool.plist',
             '/System/Library/LaunchDaemons/com.apple.fairplayd.A2.plist')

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
# Shared with the Wi-Fi work: the 4 KiB detached CodeDirectory builder.
# --------------------------------------------------------------------------------------------------
def wifi_module():
    if not WIFI_SCRIPT.is_file():
        die('missing %s (the detached CodeDirectory builder lives there)' % rel(WIFI_SCRIPT))
    spec = importlib.util.spec_from_file_location('dagu_wifi_userland', WIFI_SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def addon_module():
    path = UNIXNU / 'scripts/addon-add-dir.py'
    if not path.is_file():
        die('missing %s (keep the official checkout beside this one)' % path)
    spec = importlib.util.spec_from_file_location('addon_add_dir', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def launchd_signature(plist_bytes):
    """The same builder the Wi-Fi cache is signed with: identical ident/version/flags/page shift."""
    return wifi_module().build_detached_codesig(plist_bytes, CACHE_IDENT)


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
               '-framework', 'Foundation', '-framework', 'CoreFoundation',
               '-Wl,-needed_framework,OSLog']
    run(command)
    return sdk_path


def measure_daemon():
    """Sign with the entitlements, verify, and return the numbers the trust module needs."""
    if not DIAGD.is_file():
        die('missing %s; run the script without --check first' % rel(DIAGD))
    run(['codesign', '--force', '--sign', '-', '--pagesize', str(PAGE_SIZE),
         '--identifier', IDENT_DAEMON, '--entitlements', str(ENTITLEMENTS), str(DIAGD)])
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
    return {'path': rel(DIAGD), 'bytes': len(data), 'sha256': sha256(data),
            'cdhash': info['cdhash'], 'identifier': info['identifier'],
            'page_size': info['page_size'], 'executable_limit': info['executable_limit'],
            'entitlements': sorted(entitlements), 'codesign': display.stderr}


def read_entitlements():
    try:
        return plistlib.loads(ENTITLEMENTS.read_bytes())
    except (OSError, plistlib.InvalidFileException) as error:
        die('cannot read %s: %s' % (rel(ENTITLEMENTS), error))


# --------------------------------------------------------------------------------------------------
# launchd cache merge: exactly one new job, every other byte of every job identical.
# --------------------------------------------------------------------------------------------------
def merge_launchd_job(plist_bytes):
    original = plistlib.loads(plist_bytes)
    if original.get('VersionNumber') != 7 or 'LaunchDaemons' not in original:
        die('unexpected launchd.plist schema (expected VersionNumber=7 with LaunchDaemons)')
    jobs = dict(original['LaunchDaemons'])
    if DAEMON_JOB_KEY in jobs:
        die('the cache already contains %s' % DAEMON_JOB_KEY)
    jobs[DAEMON_JOB_KEY] = dict(DAEMON_JOB)
    merged = dict(original)
    merged['LaunchDaemons'] = jobs
    data = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
    verify = plistlib.loads(data)
    if len(verify['LaunchDaemons']) != len(original['LaunchDaemons']) + 1:
        die('merged cache job count is %d, expected %d'
            % (len(verify['LaunchDaemons']), len(original['LaunchDaemons']) + 1))
    if verify['LaunchDaemons'][DAEMON_JOB_KEY] != DAEMON_JOB:
        die('merged cache lost the daemon job')
    for key, value in original['LaunchDaemons'].items():
        if verify['LaunchDaemons'][key] != value:
            die('merged cache changed the unrelated job %s' % key)
    for key in original:
        if key != 'LaunchDaemons' and verify[key] != original[key]:
            die('merged cache changed the top-level key %s' % key)
    return data, len(original['LaunchDaemons'])


def verify_launchd_merge(original_bytes, merged_bytes):
    """Prove the daemon job is in and every pre-existing job came through verbatim."""
    original = plistlib.loads(original_bytes)
    merged = plistlib.loads(merged_bytes)
    if DAEMON_JOB_KEY in original['LaunchDaemons']:
        die('the base cache already ships %s' % DAEMON_JOB_KEY)
    if merged.get('VersionNumber') != original.get('VersionNumber'):
        die('merged cache VersionNumber changed')
    if len(merged['LaunchDaemons']) != len(original['LaunchDaemons']) + 1:
        die('merged cache has %d jobs, expected %d'
            % (len(merged['LaunchDaemons']), len(original['LaunchDaemons']) + 1))
    if merged['LaunchDaemons'].get(DAEMON_JOB_KEY) != DAEMON_JOB:
        die('merged cache does not carry the pinned daemon job')
    for key, job in original['LaunchDaemons'].items():
        if merged['LaunchDaemons'][key] != job:
            die('the merge changed %s' % key)
    missing = [key for key in merged['LaunchDaemons'] if key not in original['LaunchDaemons']
               and key != DAEMON_JOB_KEY]
    if missing:
        die('the merge invented %s' % ', '.join(missing))
    for key in WIFI_JOBS:
        if key not in merged['LaunchDaemons']:
            die('the merged cache lost %s' % key)
    return len(original['LaunchDaemons']), len(merged['LaunchDaemons'])


# --------------------------------------------------------------------------------------------------
# Addon merge
# --------------------------------------------------------------------------------------------------
def pick_base(explicit):
    path = Path(explicit) if explicit is not None else DEFAULT_BASE
    if not path.is_file():
        die('base addon %s does not exist; build the Wi-Fi addon with '
            'scripts/dagu/dagu-wifi-userland.py first, or pass --base-addon' % rel(path))
    return path


def archive_entries(path):
    files = addon_module().read(path)
    return files, {name: (mode, body) for name, mode, body in files}


def merge_addon(base, output, bodies):
    module = addon_module()
    files = module.read(base)
    before = {name for name, _mode, _body in files}
    for name, mode in OWNED_ENTRIES:
        if name not in bodies:
            die('no staged body for the owned entry %s' % name)
        files = [item for item in files if item[0] != name] + [(name, mode, bodies[name])]
    output.parent.mkdir(parents=True, exist_ok=True)
    module.write(output, files)
    expected = before | {name for name, _mode in OWNED_ENTRIES}
    if {name for name, _mode, _body in module.read(output)} != expected:
        die('%s does not carry the expected %d entries' % (rel(output), len(expected)))
    return verify_addon(output, base, bodies)


def verify_addon(path, base, bodies):
    """Owned entries equal the staged bodies; every other entry equal to the base addon's."""
    module = addon_module()
    files, archive = archive_entries(path)
    for name, mode in OWNED_ENTRIES:
        if name not in bodies:
            die('%s: no staged body for %s' % (rel(path), name))
        if name not in archive:
            die('%s: missing entry %s' % (rel(path), name))
        got_mode, got_body = archive[name]
        if got_mode != mode or got_body != bodies[name]:
            die('%s: entry %s is not the staged file (mode %o vs %o)'
                % (rel(path), name, got_mode, mode))
    _base_files, base_archive = archive_entries(base)
    for name, _mode in OWNED_ENTRIES:
        base_archive.pop(name, None)
        archive.pop(name, None)
    if archive != base_archive:
        changed = sorted(name for name in set(archive) | set(base_archive)
                         if archive.get(name) != base_archive.get(name))
        die('%s: rebuilding changed entries that are not ours (%s)'
            % (rel(path), ', '.join(changed[:5])))
    expected = len(base_archive) + len(OWNED_ENTRIES)
    if len(files) != expected:
        die('%s: %d entries, expected %d' % (rel(path), len(files), expected))
    return {name: {'mode': mode, 'bytes': len(bodies[name]), 'sha256': sha256(bodies[name])}
            for name, mode in OWNED_ENTRIES}


# --------------------------------------------------------------------------------------------------
# Trust hints (read the sibling metas, so the printed command is copy-pasteable)
# --------------------------------------------------------------------------------------------------
def known_extra_cdhashes():
    found = []
    for path in (WIFI_META,
                 REPO / 'build/dagu-bt-userland/meta.json',
                 REPO / 'build/dagu-lockdown-pairtrust/meta.json'):
        try:
            payload = json.loads(Path(path).read_text())
        except (OSError, ValueError):
            continue
        trust = payload.get('trust') or {}
        for value in (trust.get('extra_cdhashes') or []):
            found.append(value)
        for value in (trust.get('cdhash') or {}).values():
            found.append(value)
        for match in re.findall(r'[0-9a-f]{40}', str(trust.get('argument') or '')):
            found.append(match)
    seen, ordered = set(), []
    for value in found:
        if re.fullmatch(r'[0-9a-f]{40}', str(value)) and value not in seen:
            seen.add(value)
            ordered.append(value)
    return ordered


def print_hints(meta, output):
    old = meta['launchd_cache']['before_cdhash']
    new = meta['launchd_cache']['cdhash']
    daemon = meta['daemon']['cdhash']
    known = known_extra_cdhashes()
    extra = [value for value in known if value not in (old, new, daemon)]
    extra = extra + [new, daemon]
    print('trust:   GPU_EXTRA_CDHASH=%s %s' % (daemon, new))
    if old in known:
        print('         drop the superseded launchd cache CDHash %s -- %s replaces it'
              % (old, new))
    print('         (every CDHash keeps constraintCategory 0, i.e. no GPU_TC_CATEGORY entry)')
    print("command: MAKEFLAGS='BUILD_DSYM=0' GPU_ADDON=%s GPU_EXTRA_CDHASH='%s' "
          '_work/tools/build/build-boot.sh kernel-boot' % (rel(output), ' '.join(extra)))
    print('enable:  %s appears -> launchd starts %s; %s disappears -> it stops for good'
          % (ENABLE_FLAG, DAEMON_BIN, ENABLE_FLAG))


# --------------------------------------------------------------------------------------------------
# Modes
# --------------------------------------------------------------------------------------------------
def build(args):
    base = pick_base(args.base_addon)
    output = args.addon or DEFAULT_ADDON
    if Path(output).resolve() == Path(base).resolve():
        die('refusing to overwrite the base addon %s; pick another --addon' % rel(base))

    sdk_path = build_daemon()
    daemon = measure_daemon()
    print('daemon: %s (%d B, CDHash %s, %s, pages %d)'
          % (rel(DIAGD), daemon['bytes'], daemon['cdhash'], TARGET_TRIPLE, daemon['page_size']))
    print('daemon: entitlements %s' % ', '.join(daemon['entitlements']))
    print('daemon: sdk %s' % sdk_path)

    _base_files, base_archive = archive_entries(base)
    if PLIST_ENTRY[0] not in base_archive or SIG_ENTRY[0] not in base_archive:
        die('%s carries no xpc/launchd.plist(.sig); build the Wi-Fi addon first' % rel(base))
    plist_bytes = base_archive[PLIST_ENTRY[0]][1]
    sig_bytes = base_archive[SIG_ENTRY[0]][1]
    old_cdhash = launchd_signature(plist_bytes)[1]
    if launchd_signature(plist_bytes)[0] != sig_bytes:
        die('%s: the shipped launchd signature is not the one %s reproduces; the base addon was '
            'signed by another builder' % (rel(base), rel(WIFI_SCRIPT)))
    if WIFI_META.is_file():
        recorded = (json.loads(WIFI_META.read_text()).get('launchd_cache') or {}).get('merged') or {}
        if recorded.get('cdhash') and recorded['cdhash'] != old_cdhash:
            die('%s says the deployed launchd cache CDHash is %s, the addon computes %s'
                % (rel(WIFI_META), recorded['cdhash'], old_cdhash))

    merged, jobs_before = merge_launchd_job(plist_bytes)
    sig, new_cdhash = launchd_signature(merged)
    print('cache:  jobs %d -> %d, launchd cache CDHash %s (was %s)'
          % (jobs_before, jobs_before + 1, new_cdhash, old_cdhash))
    print('cache:  plist %d -> %d B, sig %d B' % (len(plist_bytes), len(merged), len(sig)))

    bodies = {DAEMON_ENTRY[0]: DIAGD.read_bytes(), PLIST_ENTRY[0]: merged, SIG_ENTRY[0]: sig}
    entries = merge_addon(base, output, bodies)
    module = addon_module()
    total = len(module.read(output))
    print('addon:  %s (%d entries = %d kept + %d owned, %d B)'
          % (rel(output), total, total - len(OWNED_ENTRIES), len(OWNED_ENTRIES),
             output.stat().st_size))

    meta = {
        'target': {'triple': TARGET_TRIPLE, 'page_size': PAGE_SIZE, 'sdk': str(sdk_path)},
        'mode': 'manual start/stop only',
        'enable_flag': ENABLE_FLAG,
        'daemon': daemon,
        'launchd_cache': {
            'identifier': CACHE_IDENT,
            'before_cdhash': old_cdhash,
            'cdhash': new_cdhash,
            'plist_bytes': len(merged),
            'plist_sha256': sha256(merged),
            'sig_bytes': len(sig),
            'sig_sha256': sha256(sig),
            'jobs_before': jobs_before,
            'jobs_after': jobs_before + 1,
            'added_job': DAEMON_JOB_KEY,
            'job': DAEMON_JOB,
        },
        'entries': entries,
        'addon': {
            'path': rel(output),
            'base': rel(base),
            'total': total,
            'base_total': total - len(OWNED_ENTRIES),
            'bytes': output.stat().st_size,
            'sha256': sha256(output.read_bytes()),
        },
        'trust': {
            'extra_cdhashes': [daemon['cdhash'], new_cdhash],
            'superseded_cdhash': old_cdhash,
            'constraint_category': 0,
            'note': 'the daemon and the launchd cache both live on owner Data, so AMFI needs both '
                    'CDHashes; category 0 is the historic value for both',
        },
    }
    write_json(META, meta)
    print('meta:   %s' % rel(META))
    print_hints(meta, output)
    return meta


def check(args):
    if not META.is_file():
        die('missing %s; run the script without --check first' % rel(META))
    meta = json.loads(META.read_text())
    expected = meta['daemon']
    data = DIAGD.read_bytes()
    info = code_directory_info(data)
    for key, value in (('sha256', sha256(data)), ('bytes', len(data)),
                       ('cdhash', info['cdhash']), ('identifier', info['identifier']),
                       ('page_size', info['page_size'])):
        if expected[key] != value:
            die('%s: %s is %r, meta.json says %r (was the binary rebuilt without re-signing?)'
                % (rel(DIAGD), key, value, expected[key]))
    run(['codesign', '--verify', '--strict', str(DIAGD)])
    if not re.search(r'^Page size=4096$', subprocess.run(
            ['codesign', '--display', '--verbose=4', str(DIAGD)],
            capture_output=True, text=True).stderr, re.M):
        die('%s: codesign does not report a 4096 page size' % rel(DIAGD))
    print('check:  %s CDHash %s, %d B, %s, pages %d'
          % (rel(DIAGD), info['cdhash'], len(data), info['identifier'], info['page_size']))

    output = REPO / meta['addon']['path']
    if not output.is_file():
        die('missing %s; re-run the script' % rel(output))
    if sha256(output.read_bytes()) != meta['addon']['sha256']:
        die('%s does not match meta.json (sha256)' % rel(output))
    if output.stat().st_size != meta['addon']['bytes']:
        die('%s does not match meta.json (size)' % rel(output))

    base = pick_base(args.base_addon)
    _files, archive = archive_entries(output)
    if len(_files) != meta['addon']['total']:
        die('%s has %d entries, meta.json says %d'
            % (rel(output), len(_files), meta['addon']['total']))
    # Re-read the three owned bodies straight out of the archive; verify_addon then proves the
    # daemon is the signed binary, the plist is our merge and the sig is the pinned builder's.
    for name, _mode in OWNED_ENTRIES:
        if name not in archive:
            die('%s does not carry %s' % (rel(output), name))
    plist_bytes = archive[PLIST_ENTRY[0]][1]
    sig_bytes = archive[SIG_ENTRY[0]][1]
    if archive[DAEMON_ENTRY[0]][1] != data:
        die('%s: %s is not the signed %s' % (rel(output), DAEMON_ENTRY[0], rel(DIAGD)))
    jobs_before, jobs_after = verify_launchd_merge(
        archive_entries(base)[1][PLIST_ENTRY[0]][1], plist_bytes)
    if jobs_before != meta['launchd_cache']['jobs_before'] or \
            jobs_after != meta['launchd_cache']['jobs_after']:
        die('the base addon has %d jobs, meta.json says %d'
            % (jobs_before, meta['launchd_cache']['jobs_before']))
    recomputed_sig, recomputed = launchd_signature(plist_bytes)
    if recomputed != meta['launchd_cache']['cdhash']:
        die('the merged cache CodeDirectory is %s, meta.json says %s'
            % (recomputed, meta['launchd_cache']['cdhash']))
    if recomputed_sig != sig_bytes:
        die('%s: the shipped launchd.plist.sig is not the pinned builder\'s output' % rel(output))
    if sha256(plist_bytes) != meta['launchd_cache']['plist_sha256']:
        die('%s: xpc/launchd.plist does not match meta.json' % rel(output))
    verify_addon(output, base, {DAEMON_ENTRY[0]: data, PLIST_ENTRY[0]: plist_bytes,
                                SIG_ENTRY[0]: sig_bytes})
    print('check:  launchd cache CDHash %s (was %s), jobs %d -> %d, daemon job pinned'
          % (recomputed, meta['launchd_cache']['before_cdhash'], jobs_before, jobs_after))
    print('check:  %s (%d entries, base %s preserved byte for byte)'
          % (rel(output), meta['addon']['total'], meta['addon']['base']))
    print('check:  %s matches %s' % (rel(output), rel(META)))


def self_test(args):
    """Host test: the pinned merge, the signature, the addon round-trip and every refusal."""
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

    base = pick_base(args.base_addon)
    files, archive = archive_entries(base)
    check(PLIST_ENTRY[0] in archive and SIG_ENTRY[0] in archive,
          'the base addon carries no xpc/launchd.plist(.sig)')
    plist_bytes = archive[PLIST_ENTRY[0]][1]
    sig_bytes = archive[SIG_ENTRY[0]][1]

    # 1. The builder is the deployed one, and it is deterministic and self-consistent.
    sig, cdhash = launchd_signature(plist_bytes)
    check(sig == sig_bytes, 'the shipped launchd signature is not the pinned builder output')
    check(len(cdhash) == 40 and bytes.fromhex(cdhash), 'launchd CDHash is not 40 hex chars')
    check(struct.unpack_from('>I', sig, 0)[0] == CSMAGIC_EMBEDDED_SIGNATURE, 'signature magic')
    count = struct.unpack_from('>I', sig, 8)[0]
    check(count == 3, 'signature blob count')
    slots = sorted(struct.unpack_from('>II', sig, 12 + 8 * index)[0] for index in range(count))
    check(slots == [0x0, 0x2, 0x10000], 'signature slots')
    cd = None
    for index in range(count):
        slot, offset = struct.unpack_from('>II', sig, 12 + 8 * index)
        if slot == CS_SLOT_CODE_DIRECTORY:
            size = struct.unpack_from('>I', sig, offset + 4)[0]
            cd = sig[offset:offset + size]
    check(cd is not None, 'no CodeDirectory slot in the signature')
    check(struct.unpack_from('>I', cd, 0)[0] == CSMAGIC_CODEDIRECTORY, 'CodeDirectory magic')
    check(hashlib.sha256(cd).hexdigest()[:40] == cdhash, 'CDHash is sha256(CodeDirectory)[:20]')
    check(cd[39] == 12 and (1 << cd[39]) == PAGE_SIZE, 'CodeDirectory page size is 4 KiB')
    code_pages = struct.unpack_from('>I', cd, 28)[0]
    check(code_pages == (len(plist_bytes) + PAGE_SIZE - 1) // PAGE_SIZE, 'CodeDirectory page count')
    check(cd[37] == 2, 'CodeDirectory hash type is SHA-256')
    ident_offset = struct.unpack_from('>I', cd, 20)[0]
    check(cd[ident_offset:cd.index(b'\0', ident_offset)].decode() == CACHE_IDENT,
          'CodeDirectory identifier')

    # 2. The merge: one new job, everything else verbatim, and deterministic.
    merged, jobs_before = merge_launchd_job(plist_bytes)
    again, _jobs = merge_launchd_job(plist_bytes)
    check(merged == again, 'the merge is not deterministic')
    merged_sig, new_cdhash = launchd_signature(merged)
    check(new_cdhash != cdhash, 'the merged cache reuses the old CDHash')
    before, after = verify_launchd_merge(plist_bytes, merged)
    check(before == jobs_before and after == jobs_before + 1, 'job count contract')
    original = plistlib.loads(plist_bytes)
    verify = plistlib.loads(merged)
    for key in original:
        if key != 'LaunchDaemons':
            check(verify[key] == original[key], 'top-level key %s changed' % key)
    for key, job in original['LaunchDaemons'].items():
        check(verify['LaunchDaemons'][key] == job, '%s changed' % key)
    for key in WIFI_JOBS:
        check(verify['LaunchDaemons'].get(key) == original['LaunchDaemons'].get(key),
              '%s is not byte-identical' % key)
    job = verify['LaunchDaemons'][DAEMON_JOB_KEY]
    check(job == DAEMON_JOB, 'the daemon job is not the pinned dictionary')
    check(job['RunAtLoad'] is False, 'RunAtLoad must stay False (manual start only)')
    check(job['KeepAlive'] == {'PathState': {ENABLE_FLAG: True}}, 'PathState contract')
    check(job['UserName'] == 'root' and job['ProgramArguments'] == [DAEMON_BIN],
          'the job runs the addon binary as root')

    # 3. Refusals: the gates have to fire, not just pass.
    refuses(lambda: merge_launchd_job(merged), 'a cache that already has the daemon job is accepted')
    tampered = plistlib.loads(merged)
    target = WIFI_JOBS[0]
    tampered['LaunchDaemons'][target] = dict(tampered['LaunchDaemons'][target], RunAtLoad=False)
    refuses(lambda: verify_launchd_merge(plist_bytes, plistlib.dumps(
        tampered, fmt=plistlib.FMT_BINARY, sort_keys=False)),
        'a merge that changed an existing job is accepted')
    dropped = plistlib.loads(merged)
    dropped['LaunchDaemons'].pop(target)
    refuses(lambda: verify_launchd_merge(plist_bytes, plistlib.dumps(
        dropped, fmt=plistlib.FMT_BINARY, sort_keys=False)),
        'a merge that dropped an existing job is accepted')

    # 4. Addon round-trip and byte preservation.
    daemon_body = DIAGD.read_bytes() if DIAGD.is_file() else b'\xcf\xfa\xed\xfe' + bytes(512)
    bodies = {DAEMON_ENTRY[0]: daemon_body, PLIST_ENTRY[0]: merged, SIG_ENTRY[0]: merged_sig}
    with tempfile.TemporaryDirectory(prefix='dagu-diag-self-') as directory:
        first = Path(directory) / 'one.bin'
        second = Path(directory) / 'two.bin'
        entries = merge_addon(base, first, bodies)
        merge_addon(base, second, bodies)
        check(first.read_bytes() == second.read_bytes(), 'the second merge is not byte-identical')
        check(len(entries) == len(OWNED_ENTRIES), 'merge did not report all owned entries')
        module = addon_module()
        produced = module.read(first)
        check(len(produced) == len(files) + 1, 'merged entry count')
        got = {name: (mode, body) for name, mode, body in produced}
        for name, mode in OWNED_ENTRIES:
            check(got[name][0] == mode and got[name][1] == bodies[name],
                  '%s is not the staged body' % name)
        for name, mode, body in files:
            if name in {entry[0] for entry in OWNED_ENTRIES}:
                continue
            check(got[name] == (mode, body), '%s is not byte-identical to the base addon' % name)
        # round-trip through write/read must be stable
        roundtrip = Path(directory) / 'three.bin'
        module.write(roundtrip, produced)
        check(module.read(roundtrip) == produced, 'addon write/read round-trip')
        refuses(lambda: verify_addon(first, base, dict(bodies, **{
            PLIST_ENTRY[0]: merged + b'\x00'})), 'a tampered plist entry is accepted')
        refuses(lambda: verify_addon(first, base, {}), 'a merge without staged bodies is accepted')

    # 5. The daemon itself, when it has been built and signed.
    if DIAGD.is_file():
        info = code_directory_info(DIAGD.read_bytes())
        check(info['page_size'] == PAGE_SIZE, 'the built daemon does not use 4 KiB pages')
        check(info['identifier'] == IDENT_DAEMON, 'the built daemon identifier')
        run(['codesign', '--verify', '--strict', str(DIAGD)])
        check(set(read_entitlements()) == {'com.apple.private.logging.admin',
                                           'com.apple.private.logging.diagnostic',
                                           'com.apple.private.logging.stream',
                                           'com.apple.private.security.no-container'},
              'entitlements are not the four pinned keys')
    else:
        print('self-test: note -- %s not built yet; run the script to include it'
              % rel(DIAGD))

    print('self-test: %d checks passed (builder identity, merge, signature, addon round-trip, '
          'refusals)' % checks)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true',
                        help='verify the artifacts of a previous run (no compiler)')
    parser.add_argument('--self-test', action='store_true',
                        help='host test: builder identity, merge, signature, addon round-trip')
    parser.add_argument('--base-addon', type=Path,
                        help='addon to extend (default: %s)' % rel(DEFAULT_BASE))
    parser.add_argument('--addon', type=Path,
                        help='merged archive path (default: %s)' % rel(DEFAULT_ADDON))
    args = parser.parse_args()
    if args.check and args.self_test:
        die('--check and --self-test are mutually exclusive')
    if args.check:
        check(args)
    elif args.self_test:
        self_test(args)
    else:
        build(args)


if __name__ == '__main__':
    main()
