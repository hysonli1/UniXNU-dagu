#!/usr/bin/env python3
"""Build and sign `unixnu-wpa_supplicant`, merge the launchd cache and the wallpaper, emit the Wi-Fi addon.

Four things come out of this script, all under build/:

  build/dagu-wifi/unixnu-wpa_supplicant   the original wpa_supplicant 2.12 plus the workspace's native
                                          cfg80211 backend (`-Dsheng`, userspace/driver_sheng.c),
                                          compiled for arm64-apple-ios17.0 and signed ad-hoc with 4 KiB
                                          pages (-target arm64-apple-ios17.0 / --pagesize 4096);
  build/dagu-wifi/stock-launchd.plist     the 21H461 /System/Library/xpc/launchd.plist, copied read-only
                                          out of the OS image (never committed: it is an Apple artifact);
  build/dagu-plugin/…-wifi-addon.bin      the previous addon (GPU + audio + lockdownd + Bluetooth) plus
                                          the Wi-Fi overlay, the merged launchd cache and the five
                                          wallpaper files;
  build/dagu-wallpaper/overlay            the five pinned wallpaper files, regenerated from --dmg when
                                          missing (never committed: they are converted Apple media).

The launchd cache is the only way to give the supplicant a launchd job on iPadOS 17: launchd loads every
system job from /System/Library/xpc/launchd.plist at boot, and v47 proved that replacing a
/System/Library/LaunchDaemons/*.plist after boot changes nothing. So the stock cache is merged here
(one new job, the com.apple.BlueTool job promoted to root without pressure exit, and the three
com.apple.fairplayd* Mach names removed from the fairplayd.A2 job while every other key of that job --
com.apple.unfreed with HostSpecialPort 17 above all -- stays untouched), signed as a 4 KiB
detached CodeDirectory, and union-mounted over /System/Library/xpc by
patches/xnu/dagu-wifi-addon-mount.patch on the next boot.

The addon carries, beside the existing 18 entries:

  wifi-bin/unixnu-wpa_supplicant  -> /private/var/ngpu/wifi-bin/unixnu-wpa_supplicant (0755)
  etc/wifi/wpa_supplicant.conf    -> /private/var/ngpu/etc/wifi/wpa_supplicant.conf  (0644, ap_scan=1)
  xpc/launchd.plist               -> /private/var/ngpu/xpc/launchd.plist             (0644)
  xpc/launchd.plist.sig           -> /private/var/ngpu/xpc/launchd.plist.sig         (0644)
  wallpaper/J120.png              -> /Library/Wallpaper/.../7570...J120.png          (0644)
  wallpaper/J120-Dark.png             the other four are the same wallpaper's Dark
  wallpaper/main.caml                 image, its CAML and XML index and the asset
  wallpaper/index.xml                 manifest
  wallpaper/assetManifest.caml

The base addon is the Bluetooth one: whenever the lockdown addon moves, re-run
`dagu-bt-userland.py --addon-only` first, because this script inherits every entry it does not own
byte for byte -- a stale bt addon would ship the previous lockdownd without a word.

Both executables run from owner Data, so AMFI needs their CDHashes in the owner trust module:
`scripts/dagu/build-dagu-owner-trust.py --extra-cdhash <supplicant> --extra-cdhash <cache>`. Both keep
the historic constraintCategory 0 (no GPU_TC_CATEGORY): the supplicant is a fresh ad-hoc binary and the
cache is a data file, and neither has shown a launch constraint that category 7 would relax.

The five wallpaper entries are what the GPU addon already mounts over the sealed 7570 animation
(dagu-audio-addon-mount.patch, native_gpu_addon_prepare): the animation's images are HEIC, which
ImageIO cannot decode without the hardware HEVC decoder, so ../UniXNU/scripts/make-wallpaper-overlay.py
converts them to PNGs. Those bytes are pinned here to the v107/v108 set. The overlay is a build
product in build/dagu-wallpaper/overlay, regenerated from --dmg when it is missing and refused -- never
silently dropped -- when neither the files nor the image are available.

Usage (host, macOS):

    # build the supplicant, merge the cache and the wallpaper, write the addon + meta.json
    scripts/dagu/dagu-wifi-userland.py

    # the same, regenerating a missing wallpaper overlay from the OS component (mounted read-only
    # for this run and always detached again)
    scripts/dagu/dagu-wifi-userland.py --dmg .cache/firmware/target-volumes/044-76040-038.dmg

    # re-verify what a previous run left behind (no compiler, no addon rewrite)
    scripts/dagu/dagu-wifi-userland.py --check

    # host test: the pinned stock cache reproduces its Apple CDHash, the merge is deterministic,
    # the addon round-trips, keeps every entry it did not own and never ships without its wallpapers
    scripts/dagu/dagu-wifi-userland.py --self-test

Nothing here writes outside build/dagu-wifi, build/dagu-wallpaper and build/dagu-plugin.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]                 # UniXNU-dagu
UNIXNU = REPO.parent / 'UniXNU'                            # official checkout (read-only for us)
BUILD = REPO / 'build/dagu-wifi'
PLUGIN = REPO / 'build/dagu-plugin'
WALLPAPER = REPO / 'build/dagu-wallpaper/overlay'           # the five pinned wallpaper files
DEFAULT_DMG = REPO / '.cache/firmware/target-volumes/044-76040-038.dmg'   # IPSW component "OS"
WORKSPACE = BUILD / 'Ath12kWifi'                           # upstream Ath12kWifi checkout
SUPPLICANT = BUILD / 'unixnu-wpa_supplicant'
SUPPLICANT_REPORT = BUILD / 'supplicant-build.json'
STOCK_LAUNCHD = BUILD / 'stock-launchd.plist'
META = BUILD / 'wifi-overlay-meta.json'

DEFAULT_ADDON = PLUGIN / 'dagu-gpu-audio-lockdown-bt-wifi-addon.bin'
# The addon chain, newest first: the Wi-Fi archive extends the newest Bluetooth one so a later phase
# never drops what an earlier one shipped.
BASE_PREFERENCE = ('dagu-gpu-audio-lockdown-bt-addon.bin',
                   'dagu-gpu-audio-lockdown-addon.bin',
                   'dagu-gpu-audio-addon.bin',
                   'agx-gpuaddon-fl43.bin')

TARGET_TRIPLE = 'arm64-apple-ios17.0'
PAGE_SIZE = 4096
IDENT_SUPPLICANT = 'org.unixnu.wifi.supplicant'

# The stock 21H461 launchd cache and the signature Apple put beside it. The digest pins the image this
# merge was derived from; the CDHash is the CodeDirectory of that signature, recomputed below from the
# bytes with the same builder the merged cache is signed with, so a change on either side fails here.
STOCK_LAUNCHD_SHA256 = 'f1b99c4e3e738cb1c2622ad82f5e78cd2fbd1f88c8ced13c423aabf91b2b22eb'
STOCK_LAUNCHD_CDHASH = '1dceadc254af12d78ea5ac8e8c6458dfdae5470e'
STOCK_LAUNCHD_IDENT = 'launchd-b870d2bfc5324009c3e904a4506f78e102d89b2b'
STOCK_LAUNCHD_VERSION = 0x20500
STOCK_LAUNCHD_FLAGS = 0x10002
STOCK_LAUNCHD_RUNTIME = 0x000B0000

# The merged cache is an ordinary ad-hoc CodeDirectory over the plist bytes.
CACHE_IDENT = 'org.unixnu.wifi.launchd-cache'
CACHE_VERSION = 0x20400
CACHE_FLAGS = 0x2

SUPPLICANT_JOB_KEY = '/System/Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist'
BLUETOOL_JOB_KEY = '/System/Library/LaunchDaemons/com.apple.BlueTool.plist'
SUPPLICANT_JOB = {
    'Label': 'org.unixnu.wifi.supplicant',
    'ProgramArguments': [
        '/usr/libexec/unixnu-wpa_supplicant',
        '-Dsheng',
        '-ien0',
        '-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf',
        '-q',
        '-s',
    ],
    'RunAtLoad': True,
    'KeepAlive': True,
    'ThrottleInterval': 3,
    'UserName': 'root',
    'Umask': 0o77,
    'ProcessType': 'Interactive',
}
# Fields the stock 21H461 job leaves at `mobile` / pressure-exit true; BlueTool has to reach the BT
# sysctls C-1 registers, which needs root and a job launchd does not pressure-exit while it boots the
# controller.
BLUETOOL_OVERRIDES = {'UserName': 'root', 'EnablePressuredExit': False, 'ThrottleInterval': 3}

# v108 pinned the hang down to one job: fairplayd.A2 registers four Mach names but dies on its own, so
# launchd throttles every send to the three com.apple.fairplayd* names -- locationd's synchronous MIG
# 0x1513 on com.apple.fairplayd.versioned and the eight processes on the same ports wait forever in a
# small kalloc zone. The fix is the three Mach names, not the job: v105 deleted the whole job and lost
# com.apple.unfreed (HostSpecialPort 17) with it, and the device came up with the grey wallpaper. So
# the job keeps every key it has -- no Disabled, no KeepAlive/Program/UserName/GroupName edit -- and
# only these three names leave its MachServices dictionary.
FAIRPLAY_JOB_KEY = '/System/Library/LaunchDaemons/com.apple.fairplayd.A2.plist'
FAIRPLAY_REMOVED_SERVICES = ('com.apple.fairplayd',
                             'com.apple.fairplayd.versioned',
                             'com.apple.fairplayd.xpc')
UNFREED_SERVICE = 'com.apple.unfreed'
UNFREED_SPECIAL_PORT = {'HostSpecialPort': 17}
# The jobs the v108 stack names; they have to come out of the merge exactly as they went in.
UNTOUCHED_JOBS = ('/System/Library/LaunchDaemons/com.apple.locationd.plist',
                  '/System/Library/LaunchDaemons/com.apple.timed.plist',
                  '/System/Library/LaunchDaemons/com.apple.wifid.plist',
                  '/System/Library/LaunchDaemons/com.apple.bluetoothd.plist')

WPA_CONF = b'ap_scan=1\n'

# The entries this script owns. Everything else in the addon must come out byte-identical.
WIFI_ENTRIES = (('wifi-bin/unixnu-wpa_supplicant', 0o755),
                ('etc/wifi/wpa_supplicant.conf', 0o644),
                ('xpc/launchd.plist', 0o644),
                ('xpc/launchd.plist.sig', 0o644))

# The wallpaper overlay the kernel mounts over the sealed layered animation. Pinned to the v107/v108
# bytes: the PNGs are a converted artifact, so a different image, CAML or index is a deliberate act --
# verify it on the device and bump the digests here together.
WALLPAPER_FILES = (('J120.png', '2c7ea57f0d13032d463628c99e7ee41947666fd71053f85874e6d1406e532d63'),
                   ('J120-Dark.png', '40fc2bdeae7f37656a963545a552f7d9880e7a9ce4ad6000d3c673299b319e6e'),
                   ('main.caml', '37dc1f451be2bf57f1957e906146aeb2670d5ecfff42697ad466eac539483a62'),
                   ('index.xml', '66eea29ec1de3057a0504abf5e05b90f4bf522d330de45bf2a7939a303c29b12'),
                   ('assetManifest.caml', '0b5d74fe5cf879d832fb8b29c8141954a86eb90e275dd848344c83cd952cf744'))
WALLPAPER_MODE = 0o644
WALLPAPER_ENTRIES = tuple(('wallpaper/' + name, WALLPAPER_MODE) for name, _digest in WALLPAPER_FILES)
WALLPAPER_SHA256 = {'wallpaper/' + name: digest for name, digest in WALLPAPER_FILES}

# Every entry this script owns. The addon keeps everything else byte-identical, and --check refuses a
# total archive that lacks any of these -- above all one of the five wallpapers.
OWNED_ENTRIES = WIFI_ENTRIES + WALLPAPER_ENTRIES

MH_MAGIC_64 = 0xFEEDFACF
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CS_SLOT_CODE_DIRECTORY = 0


def die(message):
    raise SystemExit('dagu-wifi-userland: ' + message)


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


# --------------------------------------------------------------------------------------------------
# Mach-O / CodeDirectory readers: the CDHash comes out of the bytes, not out of a tool's prose.
# --------------------------------------------------------------------------------------------------
def signature_blobs(path):
    data = Path(path).read_bytes()
    if len(data) < 32 or struct.unpack_from('<I', data, 0)[0] != MH_MAGIC_64:
        die('%s is not a thin 64-bit Mach-O' % rel(path))
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at, link = 32, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == LC_CODE_SIGNATURE:
            link = struct.unpack_from('<II', data, at + 8)
        at += size
    if link is None:
        die('%s carries no LC_CODE_SIGNATURE' % rel(path))
    dataoff, datasize = link
    if dataoff + datasize > len(data) or datasize < 12:
        die('%s: LC_CODE_SIGNATURE runs past the file' % rel(path))
    magic, length, count = struct.unpack_from('>III', data, dataoff)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or not 12 <= length <= datasize:
        die('%s: malformed code signature superblob' % rel(path))
    superblob = data[dataoff:dataoff + length]
    blobs = {}
    for index in range(count):
        kind, offset = struct.unpack_from('>II', superblob, 12 + 8 * index)
        size = struct.unpack_from('>I', superblob, offset + 4)[0]
        blobs[kind] = superblob[offset:offset + size]
    return blobs


def code_directory(blobs, path):
    if CS_SLOT_CODE_DIRECTORY not in blobs:
        die('%s: no CodeDirectory in the signature' % rel(path))
    cd = blobs[CS_SLOT_CODE_DIRECTORY]
    if struct.unpack_from('>I', cd, 0)[0] != 0xFADE0C02:
        die('%s: unexpected CodeDirectory magic' % rel(path))
    ident_offset = struct.unpack_from('>I', cd, 20)[0]
    limit = struct.unpack_from('>I', cd, 32)[0]
    hash_size, hash_type, page_shift = cd[36], cd[37], cd[39]
    identifier = cd[ident_offset:cd.index(b'\0', ident_offset)].decode()
    if hash_type != 2:
        die('%s: CodeDirectory hash type %d is not SHA-256' % (rel(path), hash_type))
    return {'version': struct.unpack_from('>I', cd, 8)[0], 'identifier': identifier,
            'page_size': 1 << page_shift, 'hash_size': hash_size, 'executable_limit': limit,
            'cdhash': hashlib.sha256(cd).digest()[:20].hex()}


def codesign_display(path):
    result = subprocess.run(['codesign', '--display', '--verbose=4', str(path)],
                            capture_output=True, text=True)
    if result.returncode:
        die('%s: codesign --display failed\n%s' % (rel(path), result.stderr))
    return result.stderr


def measure_binary(path, identifier):
    """Sign, verify, and return the numbers the trust module and the addon need."""
    run(['codesign', '--force', '--sign', '-', '--pagesize', str(PAGE_SIZE),
         '--identifier', identifier, str(path)])
    run(['codesign', '--verify', '--strict', str(path)])
    info = code_directory(signature_blobs(path), path)
    display = codesign_display(path)
    match = re.search(r'^CDHash=([0-9a-f]{40})$', display, re.M)
    if not match:
        die('%s: codesign printed no CDHash\n%s' % (rel(path), display))
    if match.group(1) != info['cdhash']:
        die('%s: codesign CDHash %s != the CodeDirectory hash %s'
            % (rel(path), match.group(1), info['cdhash']))
    if info['identifier'] != identifier:
        die('%s: identifier %r != %r' % (rel(path), info['identifier'], identifier))
    if info['page_size'] != PAGE_SIZE:
        die('%s: CodeDirectory page size %d != %d' % (rel(path), info['page_size'], PAGE_SIZE))
    data = Path(path).read_bytes()
    return {'path': rel(path), 'bytes': len(data), 'sha256': sha256(data),
            'cdhash': info['cdhash'], 'identifier': info['identifier'],
            'page_size': info['page_size'], 'executable_limit': info['executable_limit'],
            'codesign': display}


# --------------------------------------------------------------------------------------------------
# The detached CodeDirectory used for the launchd cache (Apple's CS_SuperBlob with slots 0, 2, 0x10000).
# --------------------------------------------------------------------------------------------------
def build_detached_codesig(data, ident, *, version=CACHE_VERSION, flags=CACHE_FLAGS,
                           page_shift=12, runtime=0):
    req_blob = struct.pack('>III', 0xFADE0C01, 12, 0)
    req_hash = hashlib.sha256(req_blob).digest()
    cms_blob = struct.pack('>II', 0xFADE0B01, 8)

    page_size = 1 << page_shift
    n_code = (len(data) + page_size - 1) // page_size
    n_spec = 2
    ident_bytes = ident.encode('utf-8') + b'\0'
    hdr_size = 96 if version >= 0x20500 else 88
    ident_off = hdr_size
    hash_off = ident_off + len(ident_bytes) + n_spec * 32
    code_hashes = b''.join(hashlib.sha256(data[i * page_size:(i + 1) * page_size]).digest()
                           for i in range(n_code))
    special_hashes = req_hash + b'\x00' * 32
    cd_len = hash_off + len(code_hashes)
    header = struct.pack('>IIIIIIIIIBBBBIIIIQQQQ',
                         0xFADE0C02, cd_len, version, flags, hash_off, ident_off, n_spec, n_code,
                         len(data) & 0xFFFFFFFF, 32, 2, 0, page_shift, 0, 0, 0, 0, 0, 0, 0, 0)
    if version >= 0x20500:
        header += struct.pack('>II', runtime, 0)
    assert len(header) == hdr_size
    cd = header + ident_bytes + special_hashes + code_hashes
    assert len(cd) == cd_len
    cdhash = hashlib.sha256(cd).hexdigest()[:40]

    blobs = [(0x0, cd), (0x2, req_blob), (0x10000, cms_blob)]
    offset = 12 + 8 * len(blobs)
    index, body = bytearray(), bytearray()
    for slot, blob in blobs:
        index += struct.pack('>II', slot, offset)
        body += blob
        offset += len(blob)
    superblob = struct.pack('>III', 0xFADE0CC0, offset, len(blobs)) + bytes(index) + bytes(body)
    return superblob, cdhash


# --------------------------------------------------------------------------------------------------
# The stock cache: found, pinned, and (for the merge) read-only.
# --------------------------------------------------------------------------------------------------
def stock_candidates(explicit):
    if explicit is not None:
        return [Path(explicit)]
    found = []
    if os.environ.get('UNIXNU_WIFI_LAUNCHD_PLIST'):
        found.append(Path(os.environ['UNIXNU_WIFI_LAUNCHD_PLIST']))
    found.append(STOCK_LAUNCHD)
    found += sorted((REPO / '.cache/firmware/target-volumes').glob('*/System/Library/xpc/launchd.plist'))
    found += sorted(Path('/Volumes').glob('*/System/Library/xpc/launchd.plist'))
    return found


def find_stock(explicit):
    candidates = [path for path in stock_candidates(explicit) if path.is_file()]
    if explicit is not None and not Path(explicit).is_file():
        die('--stock-launchd-plist %s does not exist' % explicit)
    for path in candidates:
        if sha256(Path(path).read_bytes()) == STOCK_LAUNCHD_SHA256:
            return Path(path)
    die('no 21H461 /System/Library/xpc/launchd.plist with sha256 %s among %s; mount the 21H461 OS image '
        '(hdiutil attach -readonly out/ipsw/21H461/044-76040-038.dmg) and copy '
        'System/Library/xpc/launchd.plist to %s, or pass --stock-launchd-plist'
        % (STOCK_LAUNCHD_SHA256, ', '.join(rel(path) for path in candidates) or 'no candidates',
           rel(STOCK_LAUNCHD)))


def stage_stock_launchd(path):
    data = Path(path).read_bytes()
    if sha256(data) != STOCK_LAUNCHD_SHA256:
        die('%s is not the pinned 21H461 launchd cache' % rel(path))
    STOCK_LAUNCHD.parent.mkdir(parents=True, exist_ok=True)
    if not STOCK_LAUNCHD.is_file() or STOCK_LAUNCHD.read_bytes() != data:
        STOCK_LAUNCHD.write_bytes(data)
    return data


def check_stock_cdhash(data):
    """Recompute the signature Apple shipped and compare it with the pinned CDHash."""
    _sig, cdhash = build_detached_codesig(data, STOCK_LAUNCHD_IDENT, version=STOCK_LAUNCHD_VERSION,
                                          flags=STOCK_LAUNCHD_FLAGS, page_shift=12,
                                          runtime=STOCK_LAUNCHD_RUNTIME)
    if cdhash != STOCK_LAUNCHD_CDHASH:
        die('the stock cache CodeDirectory is %s, not the pinned %s: the merge targets another image'
            % (cdhash, STOCK_LAUNCHD_CDHASH))
    return cdhash


# --------------------------------------------------------------------------------------------------
# Wallpaper overlay: pinned inputs, generated on demand from the mounted OS image.
# --------------------------------------------------------------------------------------------------
def mount_image(dmg):
    """Attach the OS component read-only; the caller detaches by device (and removes the directory)."""
    mountpoint = Path(tempfile.mkdtemp(prefix='dagu-wallpaper-os-'))
    out = run(['hdiutil', 'attach', '-readonly', '-noverify', '-noautofsck', '-mountpoint',
               str(mountpoint), str(dmg)]).stdout
    device = None
    for line in out.splitlines():
        match = re.match(r'(/dev/disk\d+)\s', line)
        if match:
            device = match.group(1)
            break
    if device is None:
        die('hdiutil attach %s printed no device; the image may be left mounted at %s'
            % (dmg, mountpoint))
    return mountpoint, device


def detach_image(mountpoint, device):
    subprocess.run(['hdiutil', 'detach', device or str(mountpoint)], capture_output=True)
    try:
        mountpoint.rmdir()
    except OSError:
        pass


def load_wallpaper(directory):
    """Read the five overlay files and prove each one is the pinned v107/v108 image, byte for byte."""
    directory = Path(directory)
    bodies = {}
    for name, digest in WALLPAPER_FILES:
        path = directory / name
        if not path.is_file():
            die('%s is missing %s: the total addon always carries all five wallpaper entries'
                % (rel(directory), name))
        data = path.read_bytes()
        if sha256(data) != digest:
            die('%s: sha256 %s is not the pinned %s; the wallpaper overlay is a converted artifact, '
                'so replacing it is a deliberate act -- verify the image on the device and bump '
                'WALLPAPER_FILES' % (rel(path), sha256(data), digest))
        bodies['wallpaper/' + name] = data
    return bodies


def wallpaper_overlay(directory, dmg):
    """Return the overlay directory, generating it from the mounted OS image when it is incomplete."""
    directory = Path(directory)
    if directory.exists() and not directory.is_dir():
        die('%s is not a directory' % rel(directory))
    missing = [name for name, _digest in WALLPAPER_FILES if not (directory / name).is_file()]
    if not missing:
        return directory
    detail = ('%s does not exist' % rel(directory) if not directory.is_dir()
              else '%s lacks %s' % (rel(directory), ', '.join(missing)))
    if dmg is None:
        die('%s, and the total addon is never written without its five wallpaper entries: pass '
            '--dmg %s to regenerate them with %s, or restore the pinned files'
            % (detail, rel(DEFAULT_DMG), rel(UNIXNU / 'scripts/make-wallpaper-overlay.py')))
    maker = UNIXNU / 'scripts/make-wallpaper-overlay.py'
    if not maker.is_file():
        die('missing %s (keep the official checkout beside this one)' % maker)
    if not Path(dmg).is_file():
        die('--dmg %s does not exist' % dmg)
    print('wallpaper: %s; generating it from %s' % (detail, rel(dmg)))
    mountpoint, device = mount_image(dmg)
    try:
        with tempfile.TemporaryDirectory(prefix='dagu-wallpaper-') as work:
            output = Path(work) / 'overlay'
            run([sys.executable, str(maker), str(mountpoint), str(output)])
            bodies = load_wallpaper(output)
    finally:
        detach_image(mountpoint, device)
    directory.mkdir(parents=True, exist_ok=True)
    for name, _digest in WALLPAPER_FILES:
        path = directory / name
        data = bodies['wallpaper/' + name]
        if not path.is_file() or path.read_bytes() != data:
            path.write_bytes(data)
    return directory


# --------------------------------------------------------------------------------------------------
# Merge.
# --------------------------------------------------------------------------------------------------
def mach_service_providers(jobs, service):
    """Every job whose MachServices dictionary declares `service`."""
    return [key for key, job in jobs.items()
            if isinstance(job, dict) and isinstance(job.get('MachServices'), dict)
            and service in job['MachServices']]


def hosts_special_port(jobs, port):
    """Every job that hands com.apple.unfreed out as `port`."""
    return [key for key, job in jobs.items()
            if isinstance(job, dict) and isinstance(job.get('MachServices'), dict)
            and job['MachServices'].get(UNFREED_SERVICE) == port]


def strip_fairplay_services(jobs, stock_jobs):
    """Drop only the three com.apple.fairplayd* Mach names; every other key of the job stays put."""
    stock_job = stock_jobs.get(FAIRPLAY_JOB_KEY)
    if not isinstance(stock_job, dict):
        die('the stock cache has no %s job' % FAIRPLAY_JOB_KEY)
    stock_mach = stock_job.get('MachServices')
    if not isinstance(stock_mach, dict):
        die('%s: the stock job carries no MachServices dictionary' % FAIRPLAY_JOB_KEY)
    expected = set(FAIRPLAY_REMOVED_SERVICES) | {UNFREED_SERVICE}
    if len(stock_mach) != 4 or set(stock_mach) != expected:
        die('%s: the stock MachServices is %s, expected exactly the four names %s'
            % (FAIRPLAY_JOB_KEY, sorted(stock_mach), sorted(expected)))
    if stock_mach[UNFREED_SERVICE] != UNFREED_SPECIAL_PORT:
        die('%s: stock %s is %r, expected %r'
            % (FAIRPLAY_JOB_KEY, UNFREED_SERVICE, stock_mach[UNFREED_SERVICE],
               UNFREED_SPECIAL_PORT))
    job = dict(stock_job)
    job['MachServices'] = {name: value for name, value in stock_mach.items()
                           if name not in FAIRPLAY_REMOVED_SERVICES}
    if job['MachServices'] != {UNFREED_SERVICE: UNFREED_SPECIAL_PORT}:
        die('%s: stripping left %r, expected exactly %r'
            % (FAIRPLAY_JOB_KEY, job['MachServices'],
               {UNFREED_SERVICE: UNFREED_SPECIAL_PORT}))
    if set(job) != set(stock_job):
        die('%s: the strip added or dropped a job key (%s); the job itself has to survive verbatim'
            % (FAIRPLAY_JOB_KEY, sorted(set(job) ^ set(stock_job))))
    for key, value in stock_job.items():
        if key != 'MachServices' and job[key] != value:
            die('%s: %s changed; only MachServices may lose the three com.apple.fairplayd* names'
                % (FAIRPLAY_JOB_KEY, key))
    jobs[FAIRPLAY_JOB_KEY] = job
    return job


def verify_fairplay_identity(stock_jobs, jobs):
    """The v105 regression gate; merge_launchd_cache, --check and --self-test all re-run it."""
    stock_job = stock_jobs.get(FAIRPLAY_JOB_KEY)
    job = jobs.get(FAIRPLAY_JOB_KEY)
    if not isinstance(stock_job, dict) or not isinstance(job, dict):
        die('the merged cache lost the %s job; v105 proved that takes com.apple.unfreed with it'
            % FAIRPLAY_JOB_KEY)
    if set(job) != set(stock_job):
        die('%s: the merged job has keys %s, stock %s (nothing may be added or dropped)'
            % (FAIRPLAY_JOB_KEY, sorted(job), sorted(stock_job)))
    if job['MachServices'] != {UNFREED_SERVICE: UNFREED_SPECIAL_PORT}:
        die('%s: merged MachServices is %r, expected exactly %r'
            % (FAIRPLAY_JOB_KEY, job['MachServices'],
               {UNFREED_SERVICE: UNFREED_SPECIAL_PORT}))
    for key, value in stock_job.items():
        if key != 'MachServices' and job[key] != value:
            die('%s: merged %s is %r, stock %r (the job itself has to survive verbatim)'
                % (FAIRPLAY_JOB_KEY, key, job[key], value))
    for service in FAIRPLAY_REMOVED_SERVICES:
        providers = mach_service_providers(jobs, service)
        if providers:
            die('%s still has a provider (%s) in the merged cache; every synchronous send on it '
                'blocks' % (service, ', '.join(providers)))
    providers = mach_service_providers(jobs, UNFREED_SERVICE)
    if providers != [FAIRPLAY_JOB_KEY]:
        die('%s has %d providers in the merged cache (%s), expected %s only'
            % (UNFREED_SERVICE, len(providers), ', '.join(providers) or 'none', FAIRPLAY_JOB_KEY))
    ported = hosts_special_port(jobs, UNFREED_SPECIAL_PORT)
    if ported != [FAIRPLAY_JOB_KEY]:
        die('%s with HostSpecialPort 17 has %d providers (%s), expected %s only'
            % (UNFREED_SERVICE, len(ported), ', '.join(ported) or 'none', FAIRPLAY_JOB_KEY))
    for key in UNTOUCHED_JOBS:
        if key not in stock_jobs or key not in jobs:
            die('%s is missing from the %s cache'
                % (key, 'stock' if key not in stock_jobs else 'merged'))
        if jobs[key] != stock_jobs[key]:
            die('the merge changed %s, which has to stay byte-identical' % key)
    if jobs.get(SUPPLICANT_JOB_KEY) != SUPPLICANT_JOB:
        die('the merge lost %s' % SUPPLICANT_JOB_KEY)


def merge_launchd_cache(stock_bytes):
    original = plistlib.loads(stock_bytes)
    if original.get('VersionNumber') != 7 or 'LaunchDaemons' not in original:
        die('unexpected launchd.plist schema (expected VersionNumber=7 with LaunchDaemons)')
    jobs = dict(original['LaunchDaemons'])
    if SUPPLICANT_JOB_KEY in jobs:
        die('the stock cache already contains %s' % SUPPLICANT_JOB_KEY)
    if BLUETOOL_JOB_KEY not in jobs:
        die('the stock cache has no %s job to promote' % BLUETOOL_JOB_KEY)

    jobs[SUPPLICANT_JOB_KEY] = dict(SUPPLICANT_JOB)
    bluetool = dict(jobs[BLUETOOL_JOB_KEY])
    bluetool.update(BLUETOOL_OVERRIDES)
    jobs[BLUETOOL_JOB_KEY] = bluetool
    strip_fairplay_services(jobs, original['LaunchDaemons'])
    merged = dict(original)
    merged['LaunchDaemons'] = jobs

    data = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
    verify = plistlib.loads(data)
    if len(verify['LaunchDaemons']) != len(original['LaunchDaemons']) + 1:
        die('merged cache job count is %d, expected %d'
            % (len(verify['LaunchDaemons']), len(original['LaunchDaemons']) + 1))
    if verify['LaunchDaemons'][SUPPLICANT_JOB_KEY] != SUPPLICANT_JOB:
        die('merged cache lost the supplicant job')
    for key, value in BLUETOOL_OVERRIDES.items():
        if verify['LaunchDaemons'][BLUETOOL_JOB_KEY].get(key) != value:
            die('merged cache did not promote com.apple.BlueTool: %s' % key)
    # The fairplayd.A2 job survives with one Mach name; its four siblings stay byte-identical.
    verify_fairplay_identity(original['LaunchDaemons'], verify['LaunchDaemons'])
    # Everything else has to survive verbatim, key by key.
    for key, job in original['LaunchDaemons'].items():
        if key in (BLUETOOL_JOB_KEY, FAIRPLAY_JOB_KEY):
            continue
        if verify['LaunchDaemons'][key] != job:
            die('merged cache changed the unrelated job %s' % key)
    return data, len(original['LaunchDaemons'])


# --------------------------------------------------------------------------------------------------
# Supplicant build.
# --------------------------------------------------------------------------------------------------
def sdk():
    result = subprocess.run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'],
                            capture_output=True, text=True)
    path = Path(result.stdout.strip())
    if result.returncode or not path.is_dir():
        die('no iphoneos SDK: xcrun --sdk iphoneos --show-sdk-path failed (this script needs Xcode)')
    return path


def build_supplicant(jobs):
    """prepare-supplicant.py stages the native backend; make builds it for the device triple."""
    if not (WORKSPACE / 'tools/prepare-supplicant.py').is_file():
        die('missing %s; clone https://github.com/UniXNU/Ath12kWifi.git there and run '
            'tools/fetch-sources.py' % rel(WORKSPACE))
    run(['python3', 'tools/prepare-supplicant.py'], cwd=WORKSPACE)
    sdk_path = sdk()
    clang = run(['xcrun', '-f', 'clang']).stdout.strip()
    source = WORKSPACE / 'out/wpa-src/wpa_supplicant'
    builddir = WORKSPACE / 'out/wpa-ios17'
    if builddir.exists():
        shutil.rmtree(builddir)
    builddir.mkdir(parents=True)
    # -g0, not -g: clang writes a per-compilation-unit timestamp into DWARF, which made every build a
    # different image (and so a different CDHash) although the code was identical. Without debug info
    # two runs are bit-identical, so the CDHash in meta.json stays valid across rebuilds of this tree.
    flags = ['-O2', '-g0', '-Wall', '-MMD', '-Werror=implicit-function-declaration',
             '-I' + str(WORKSPACE / 'include'), '-I' + str(WORKSPACE / 'userspace'),
             '-I' + str(source), '-target', TARGET_TRIPLE, '-isysroot', str(sdk_path)]
    link = ['-target', TARGET_TRIPLE, '-isysroot', str(sdk_path)]
    (source / 'wpa_supplicant').unlink(missing_ok=True)
    command = ['make', f'-j{jobs}', 'wpa_supplicant', 'V=1', f'CC={clang}',
               f'BUILDDIR={builddir}', 'EXTRA_CFLAGS=' + ' '.join(flags),
               'LDFLAGS=' + ' '.join(link)]
    with (builddir / 'build.log').open('w') as log:
        result = subprocess.run(command, cwd=source, stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        lines = (builddir / 'build.log').read_text().splitlines()
        print('\n'.join(line for line in lines if not line.startswith(clang))[-8000:])
        die('the supplicant build failed (%d); see %s' % (result.returncode,
                                                          rel(builddir / 'build.log')))
    built = source / 'wpa_supplicant'
    if not built.is_file():
        die('make reported success but %s is missing' % rel(built))
    data = built.read_bytes()
    if len(data) < 32 or struct.unpack_from('<I', data, 0)[0] != MH_MAGIC_64:
        die('the built supplicant is not a thin 64-bit Mach-O')
    SUPPLICANT.parent.mkdir(parents=True, exist_ok=True)
    SUPPLICANT.write_bytes(data)
    SUPPLICANT.chmod(0o755)
    native_adapter = json.loads((WORKSPACE / 'out/wpa-src/native-adapter.json').read_text())
    return native_adapter


# --------------------------------------------------------------------------------------------------
# Addon merge (NGPUADD2 through the official helper, so the format lives in one place).
# --------------------------------------------------------------------------------------------------
def addon_module():
    path = UNIXNU / 'scripts/addon-add-dir.py'
    if not path.is_file():
        die('missing %s (keep the official checkout beside this one)' % path)
    spec = importlib.util.spec_from_file_location('addon_add_dir', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def pick_base(explicit):
    if explicit is not None:
        if not Path(explicit).is_file():
            die('base addon %s does not exist' % explicit)
        return Path(explicit)
    for name in BASE_PREFERENCE:
        candidate = PLUGIN / name
        if candidate.is_file():
            return candidate
    die('no base addon in %s (%s); build the GPU/audio/lockdown/Bluetooth addon first, or pass '
        '--base-addon' % (rel(PLUGIN), ', '.join(BASE_PREFERENCE)))


def owned_entry_bodies(plist_bytes, sig_bytes, wallpaper):
    return {'wifi-bin/unixnu-wpa_supplicant': SUPPLICANT.read_bytes(),
            'etc/wifi/wpa_supplicant.conf': WPA_CONF,
            'xpc/launchd.plist': plist_bytes,
            'xpc/launchd.plist.sig': sig_bytes,
            **wallpaper}


def merge_addon(base, output, bodies):
    module = addon_module()
    archive = module.read(base)
    before = {name: (mode, body) for name, mode, body in archive}
    for name, mode in OWNED_ENTRIES:
        if name not in bodies:
            die('no staged body for the owned entry %s' % name)
        archive = [item for item in archive if item[0] != name] + [(name, mode, bodies[name])]
    output.parent.mkdir(parents=True, exist_ok=True)
    module.write(output, archive)
    return verify_addon(output, base, bodies)


def verify_addon(path, base, bodies):
    module = addon_module()
    if not Path(path).is_file():
        die('missing addon %s' % rel(path))
    files = module.read(path)
    archive = {name: (mode, body) for name, mode, body in files}
    for name, mode in OWNED_ENTRIES:
        if name not in bodies:
            die('%s: no staged body for the owned entry %s' % (rel(path), name))
        if name not in archive:
            die('%s: missing entry %s' % (rel(path), name))
        got_mode, got_body = archive[name]
        if got_mode != mode or got_body != bodies[name]:
            die('%s: entry %s is not the staged file (mode %o vs %o)'
                % (rel(path), name, got_mode, mode))
    # The five wallpaper entries are the pinned bytes whatever staged them: --check reads them back
    # out of the archive, and this gate still refuses a foreign image.
    for name, digest in WALLPAPER_SHA256.items():
        if sha256(bodies[name]) != digest:
            die('%s: the wallpaper entry %s is not the pinned %s image'
                % (rel(path), name, digest[:16]))
    stray = sorted(name for name in archive if name.startswith('wallpaper/') and name not in bodies)
    if stray:
        die('%s: the wallpaper overlay carries %s; only the five pinned files ship'
            % (rel(path), stray))
    base_archive = {name: (mode, body) for name, mode, body in module.read(base)}
    for name, _mode in OWNED_ENTRIES:
        base_archive.pop(name, None)
        archive.pop(name, None)
    if archive != base_archive:
        die('%s: rebuilding changed entries that are not ours' % rel(path))
    if len(files) != len(base_archive) + len(OWNED_ENTRIES):
        die('%s: %d entries, expected %d' % (rel(path), len(files),
                                             len(base_archive) + len(OWNED_ENTRIES)))
    return {name: {'bytes': len(bodies[name]), 'sha256': sha256(bodies[name]),
                   'mode': mode} for name, mode in OWNED_ENTRIES}


# --------------------------------------------------------------------------------------------------
# Modes.
# --------------------------------------------------------------------------------------------------
def build(args):
    wallpaper_dir = wallpaper_overlay(args.wallpaper_dir, args.dmg)
    wallpaper = load_wallpaper(wallpaper_dir)
    print('wallpaper: %s (%d pinned files, %d B)'
          % (rel(wallpaper_dir), len(WALLPAPER_ENTRIES),
             sum(len(body) for body in wallpaper.values())))

    stock = find_stock(args.stock_launchd_plist)
    stock_bytes = stage_stock_launchd(stock)
    stock_cdhash = check_stock_cdhash(stock_bytes)
    print('stock:  %s (%d B, sha256 %s, Apple CDHash %s verified)'
          % (rel(stock), len(stock_bytes), STOCK_LAUNCHD_SHA256[:16], stock_cdhash))

    native_adapter = build_supplicant(args.jobs)
    supplicant = measure_binary(SUPPLICANT, IDENT_SUPPLICANT)
    print('supplicant: %s (%d B, CDHash %s, -Dsheng, %s)'
          % (rel(SUPPLICANT), supplicant['bytes'], supplicant['cdhash'], TARGET_TRIPLE))

    merged, jobs_before = merge_launchd_cache(stock_bytes)
    sig, cache_cdhash = build_detached_codesig(merged, CACHE_IDENT)
    fairplay_job = plistlib.loads(merged)['LaunchDaemons'][FAIRPLAY_JOB_KEY]
    print('cache:  jobs %d -> %d (%d B plist, %d B sig, CDHash %s)'
          % (jobs_before, jobs_before + 1, len(merged), len(sig), cache_cdhash))
    print('cache:  fairplayd.A2 kept (%d keys), MachServices -> %s'
          % (len(fairplay_job), fairplay_job['MachServices']))

    base = pick_base(args.base_addon)
    output = args.addon or DEFAULT_ADDON
    if output.resolve() == Path(base).resolve():
        die('refusing to overwrite the base addon %s; pick another --addon' % rel(base))
    bodies = owned_entry_bodies(merged, sig, wallpaper)
    entries = merge_addon(base, output, bodies)
    module = addon_module()
    total = len(module.read(output))
    print('addon:  %s (%d entries = %d kept + %d new, %d B)'
          % (rel(output), total, total - len(OWNED_ENTRIES), len(OWNED_ENTRIES),
             output.stat().st_size))

    meta = {
        'target': {'triple': TARGET_TRIPLE, 'page_size': PAGE_SIZE},
        'boot_arg': 'wifi-addon=1',
        'supplicant': dict(supplicant, driver='sheng', native_adapter=native_adapter),
        'launchd_cache': {
            'stock': {'path': rel(stock), 'bytes': len(stock_bytes),
                      'sha256': STOCK_LAUNCHD_SHA256, 'cdhash': STOCK_LAUNCHD_CDHASH,
                      'identifier': STOCK_LAUNCHD_IDENT, 'version': STOCK_LAUNCHD_VERSION,
                      'flags': STOCK_LAUNCHD_FLAGS},
            'merged': {'bytes': len(merged), 'sha256': sha256(merged),
                       'sig_bytes': len(sig), 'sig_sha256': sha256(sig),
                       'cdhash': cache_cdhash, 'identifier': CACHE_IDENT,
                       'version': CACHE_VERSION, 'flags': CACHE_FLAGS},
            'jobs_before': jobs_before, 'jobs_after': jobs_before + 1,
            'added_job': SUPPLICANT_JOB_KEY, 'promoted_job': BLUETOOL_JOB_KEY,
            'promoted_fields': BLUETOOL_OVERRIDES,
            'fairplay_job': {'path': FAIRPLAY_JOB_KEY, 'kept': True,
                             'removed_mach_services': list(FAIRPLAY_REMOVED_SERVICES),
                             'kept_mach_services': {UNFREED_SERVICE: UNFREED_SPECIAL_PORT},
                             'note': 'the job keeps every key (no Disabled); only the three '
                                     'com.apple.fairplayd* Mach names go, because v105 dropped the '
                                     'job and com.apple.unfreed/HostSpecialPort 17 with it, which '
                                     'greyed the wallpaper'}},
        'entries': {name: {'mode': mode, 'bytes': len(bodies[name]), 'sha256': sha256(bodies[name])}
                    for name, mode in WIFI_ENTRIES},
        'wallpaper': {'dir': rel(wallpaper_dir),
                      'entries': {name: {'mode': mode, 'bytes': len(bodies[name]),
                                         'sha256': sha256(bodies[name])}
                                  for name, mode in WALLPAPER_ENTRIES},
                      'note': 'mounted by native_gpu_addon_prepare over the sealed 7570 Flat '
                              'animation (dagu-audio-addon-mount.patch), so the boot args keep '
                              'gpu-addon=1'},
        'addon': {'path': rel(output), 'base': rel(base), 'total': total,
                  'base_total': total - len(OWNED_ENTRIES)},
        'overlays': {
            'wifi-bin': {'source': '/private/var/ngpu/wifi-bin', 'point': '/usr/libexec',
                         'keeper': '/usr/libexec/launchd_cache_loader',
                         'own': '/usr/libexec/unixnu-wpa_supplicant'},
            'xpc': {'source': '/private/var/ngpu/xpc', 'point': '/System/Library/xpc',
                    'keeper': '/System/Library/xpc/extensions.plist',
                    'own': '/System/Library/xpc/launchd.plist'},
        },
        'trust': {
            'extra_cdhashes': [supplicant['cdhash'], cache_cdhash],
            'constraint_category': 0,
            'note': 'category 0 for both (the historic value); AMFI loads the supplicant and the '
                    'launchd cache from owner Data through the trust module',
        },
    }
    # Tie the addon to the kernel-side library it was built against, when that build is present.
    ath11k_report = BUILD / 'ath11k-build.json'
    if ath11k_report.is_file():
        archive = json.loads(ath11k_report.read_text()).get('archive') or {}
        if archive.get('sha256'):
            meta['ath11k_archive'] = {'path': archive['path'], 'bytes': archive['bytes'],
                                      'sha256': archive['sha256'], 'objects': archive['objects'],
                                      'control_symbols': len(archive.get('control_symbols') or []),
                                      'constructors': archive.get('constructors') or []}
    META.parent.mkdir(parents=True, exist_ok=True)
    META.write_text(json.dumps(meta, indent=2) + '\n', encoding='utf-8')
    print('meta:   %s' % rel(META))
    print('trust:  GPU_EXTRA_CDHASH=%s %s' % (supplicant['cdhash'], cache_cdhash))
    return meta


def check(args):
    if not META.is_file():
        die('missing %s; run the script without --check first' % rel(META))
    meta = json.loads(META.read_text())
    expected = meta['supplicant']
    info = code_directory(signature_blobs(SUPPLICANT), SUPPLICANT)
    data = SUPPLICANT.read_bytes()
    for key, value in (('sha256', sha256(data)), ('bytes', len(data)),
                       ('cdhash', info['cdhash']), ('identifier', info['identifier']),
                       ('page_size', info['page_size'])):
        if expected[key] != value:
            die('%s: %s is %r, meta.json says %r (was the file rebuilt?)'
                % (rel(SUPPLICANT), key, value, expected[key]))
    run(['codesign', '--verify', '--strict', str(SUPPLICANT)])
    if args.stock_launchd_plist is not None or STOCK_LAUNCHD.is_file():
        stock = find_stock(args.stock_launchd_plist)
        stock_bytes = Path(stock).read_bytes()
        check_stock_cdhash(stock_bytes)
        stock_jobs = plistlib.loads(stock_bytes)['LaunchDaemons']
        merged, jobs_before = merge_launchd_cache(stock_bytes)
        _sig, cache_cdhash = build_detached_codesig(merged, CACHE_IDENT)
        merged_jobs = plistlib.loads(merged)['LaunchDaemons']
        verify_fairplay_identity(stock_jobs, merged_jobs)
        if jobs_before != meta['launchd_cache']['jobs_before']:
            die('the stock cache has %d jobs, meta.json says %d'
                % (jobs_before, meta['launchd_cache']['jobs_before']))
        if cache_cdhash != meta['launchd_cache']['merged']['cdhash']:
            die('the merged cache CodeDirectory is %s, meta.json says %s'
                % (cache_cdhash, meta['launchd_cache']['merged']['cdhash']))
        if sha256(merged) != meta['launchd_cache']['merged']['sha256']:
            die('the merged cache bytes differ from meta.json')
        print('check:  stock %s, merged cache CDHash %s (%d -> %d jobs)'
              % (STOCK_LAUNCHD_CDHASH[:12], cache_cdhash, jobs_before, jobs_before + 1))
        print('check:  fairplayd.A2 keeps its job (%d keys), MachServices %s'
              % (len(merged_jobs[FAIRPLAY_JOB_KEY]),
                 merged_jobs[FAIRPLAY_JOB_KEY]['MachServices']))
    output = REPO / meta['addon']['path'] if meta.get('addon') else None
    if output is not None:
        if not output.is_file():
            die('missing %s; re-run the script' % rel(output))
        # The nine owned entries come back out of the archive itself; verify_addon then proves the
        # five wallpapers are the pinned bytes and that every entry this script does not own still
        # equals the base addon. A total package without a wallpaper is refused here.
        module = addon_module()
        archive = {name: (mode, body) for name, mode, body in module.read(output)}
        bodies = {name: archive[name][1] for name, _mode in OWNED_ENTRIES if name in archive}
        if len(bodies) != len(OWNED_ENTRIES):
            missing = [name for name, _mode in OWNED_ENTRIES if name not in bodies]
            die('%s does not carry all %d owned entries (missing %s)'
                % (rel(output), len(OWNED_ENTRIES), ', '.join(missing)))
        verify_addon(output, REPO / meta['addon']['base'], bodies)
        print('check:  %s carries all %d wallpaper entries at the pinned digests'
              % (rel(output), len(WALLPAPER_ENTRIES)))
        print('check:  %s (%d entries, base %s preserved)'
              % (rel(output), meta['addon']['total'], meta['addon']['base']))
    print('check:  %s matches %s (CDHash %s)'
          % (rel(SUPPLICANT), rel(META), info['cdhash']))


def self_test(args):
    """Host test: the pinned cache, the merge, the signature and the addon all hold."""
    checks = 0

    def check(condition, message):
        nonlocal checks
        checks += 1
        if not condition:
            die('self-test FAILED (%d checks): %s' % (checks, message))

    wallpaper_dir = wallpaper_overlay(args.wallpaper_dir, args.dmg)
    wallpaper = load_wallpaper(wallpaper_dir)
    check(len(wallpaper) == len(WALLPAPER_ENTRIES), 'the overlay does not carry five files')
    for name, digest in WALLPAPER_SHA256.items():
        check(sha256(wallpaper[name]) == digest, '%s is not the pinned wallpaper file' % name)

    stock_path = find_stock(args.stock_launchd_plist)
    stock_bytes = Path(stock_path).read_bytes()
    check(sha256(stock_bytes) == STOCK_LAUNCHD_SHA256, 'the stock cache digest is not the pin')
    check(check_stock_cdhash(stock_bytes) == STOCK_LAUNCHD_CDHASH,
          'the stock cache CDHash is not the pin')

    merged, jobs_before = merge_launchd_cache(stock_bytes)
    again, _ = merge_launchd_cache(stock_bytes)
    check(merged == again, 'the merge is not deterministic')
    original = plistlib.loads(stock_bytes)
    verify = plistlib.loads(merged)
    check(verify['VersionNumber'] == original['VersionNumber'], 'VersionNumber changed')
    check(len(verify['LaunchDaemons']) == len(original['LaunchDaemons']) + 1, 'job count')
    check(verify['LaunchDaemons'][SUPPLICANT_JOB_KEY] == SUPPLICANT_JOB, 'supplicant job')
    for key in original:
        if key != 'LaunchDaemons':
            check(verify[key] == original[key], 'top-level key %s changed' % key)
    for key, value in BLUETOOL_OVERRIDES.items():
        check(verify['LaunchDaemons'][BLUETOOL_JOB_KEY].get(key) == value,
              'com.apple.BlueTool %s' % key)
    check(verify['LaunchDaemons'][BLUETOOL_JOB_KEY]['ProgramArguments'] ==
          original['LaunchDaemons'][BLUETOOL_JOB_KEY]['ProgramArguments'],
          'com.apple.BlueTool ProgramArguments')

    # v109: the fairplayd.A2 job keeps every key; only the three com.apple.fairplayd* Mach names go.
    stock_jobs = original['LaunchDaemons']
    merged_jobs = verify['LaunchDaemons']
    stock_fairplay = stock_jobs[FAIRPLAY_JOB_KEY]
    merged_fairplay = merged_jobs[FAIRPLAY_JOB_KEY]
    expected_mach = set(FAIRPLAY_REMOVED_SERVICES) | {UNFREED_SERVICE}
    check(len(merged_jobs) == 562, 'merged job count %d, expected 562' % len(merged_jobs))
    check(len(stock_fairplay['MachServices']) == 4 and
          set(stock_fairplay['MachServices']) == expected_mach,
          'the stock fairplayd.A2 MachServices is not the four pinned names')
    check(stock_fairplay['MachServices'][UNFREED_SERVICE] == UNFREED_SPECIAL_PORT,
          'stock com.apple.unfreed is not HostSpecialPort 17')
    check(merged_fairplay['MachServices'] == {UNFREED_SERVICE: UNFREED_SPECIAL_PORT},
          'merged fairplayd.A2 MachServices is not exactly com.apple.unfreed:HostSpecialPort 17')
    check(set(merged_fairplay) == set(stock_fairplay) and 'Disabled' not in merged_fairplay,
          'the merged fairplayd.A2 job added or dropped a key (Disabled above all)')
    for key in sorted(set(stock_fairplay) - {'MachServices'}):
        check(merged_fairplay[key] == stock_fairplay[key], 'fairplayd.A2 %s changed' % key)
    for service in FAIRPLAY_REMOVED_SERVICES:
        check(mach_service_providers(merged_jobs, service) == [],
              '%s still has a provider in the merged cache' % service)
    check(mach_service_providers(merged_jobs, UNFREED_SERVICE) == [FAIRPLAY_JOB_KEY],
          'com.apple.unfreed has %d providers, expected only fairplayd.A2'
          % len(mach_service_providers(merged_jobs, UNFREED_SERVICE)))
    check(hosts_special_port(merged_jobs, UNFREED_SPECIAL_PORT) == [FAIRPLAY_JOB_KEY],
          'HostSpecialPort 17 has %d providers, expected only fairplayd.A2'
          % len(hosts_special_port(merged_jobs, UNFREED_SPECIAL_PORT)))
    for key in UNTOUCHED_JOBS:
        check(key in merged_jobs and merged_jobs[key] == stock_jobs[key], '%s changed' % key)
    check(merged_jobs.get(SUPPLICANT_JOB_KEY) == SUPPLICANT_JOB,
          'org.unixnu.wifi.supplicant is not in place')
    verify_fairplay_identity(stock_jobs, merged_jobs)

    # ... and the gate refuses the two mistakes: dropping the job (v105) and leaving a name behind.
    lost = dict(stock_jobs)
    lost.pop(FAIRPLAY_JOB_KEY)
    failed = False
    try:
        verify_fairplay_identity(stock_jobs, lost)
    except SystemExit:
        failed = True
    check(failed, 'a merged cache without the fairplayd.A2 job is accepted')
    failed = False
    try:
        verify_fairplay_identity(stock_jobs, dict(stock_jobs))
    except SystemExit:
        failed = True
    check(failed, 'a merged cache that still declares com.apple.fairplayd* is accepted')
    disabled = dict(stock_jobs)
    disabled[FAIRPLAY_JOB_KEY] = dict(stock_fairplay, Disabled=True,
                                     MachServices={UNFREED_SERVICE: UNFREED_SPECIAL_PORT})
    failed = False
    try:
        verify_fairplay_identity(stock_jobs, disabled)
    except SystemExit:
        failed = True
    check(failed, 'a merged cache that disables the fairplayd.A2 job is accepted')

    sig, cdhash = build_detached_codesig(merged, CACHE_IDENT)
    check(len(cdhash) == 40 and bytes.fromhex(cdhash), 'cache CDHash is not 40 hex chars')
    check(struct.unpack_from('>I', sig, 0)[0] == 0xFADE0CC0, 'cache signature magic')
    count = struct.unpack_from('>I', sig, 8)[0]
    check(count == 3, 'cache signature blob count')
    slots = sorted(struct.unpack_from('>II', sig, 12 + 8 * index)[0] for index in range(count))
    check(slots == [0x0, 0x2, 0x10000], 'cache signature slots')

    base = pick_base(args.base_addon)
    bodies = {'wifi-bin/unixnu-wpa_supplicant': b'\xcf\xfa\xed\xfe' + bytes(900),
              'etc/wifi/wpa_supplicant.conf': WPA_CONF,
              'xpc/launchd.plist': merged, 'xpc/launchd.plist.sig': sig}
    bodies.update(wallpaper)
    with tempfile.TemporaryDirectory(prefix='dagu-wifi-self-') as directory:
        first = Path(directory) / 'one.bin'
        second = Path(directory) / 'two.bin'
        entries = merge_addon(base, first, bodies)
        merge_addon(base, second, bodies)
        check(first.read_bytes() == second.read_bytes(), 'the second merge is not byte-identical')
        check(len(entries) == len(OWNED_ENTRIES), 'merge did not report all owned entries')
        module = addon_module()
        merged_files = module.read(first)
        check(len(merged_files) == len(module.read(base)) + len(OWNED_ENTRIES), 'merge entry count')
        produced = {name: body for name, _mode, body in merged_files}
        for name, _mode in WALLPAPER_ENTRIES:
            check(name in produced and produced[name] == wallpaper[name],
                  'the merge did not carry %s' % name)
        for name, digest in WALLPAPER_SHA256.items():
            check(sha256(produced[name]) == digest, '%s is not the pinned wallpaper file' % name)
        tampered = dict(bodies)
        tampered['xpc/launchd.plist'] = merged + b'\x00'
        failed = False
        try:
            verify_addon(first, base, tampered)
        except SystemExit:
            failed = True
        check(failed, 'a tampered plist entry is accepted')

        tampered = dict(bodies)
        tampered['wallpaper/main.caml'] = wallpaper['wallpaper/main.caml'] + b'\n'
        failed = False
        try:
            verify_addon(first, base, tampered)
        except SystemExit:
            failed = True
        check(failed, 'a tampered wallpaper entry is accepted')

        failed = False
        try:
            wallpaper_overlay(Path(directory) / 'absent', None)
        except SystemExit:
            failed = True
        check(failed, 'a missing wallpaper overlay without --dmg is accepted')

        foreign = Path(directory) / 'foreign-wallpaper'
        foreign.mkdir()
        for name, _digest in WALLPAPER_FILES:
            (foreign / name).write_bytes(wallpaper['wallpaper/' + name])
        (foreign / 'main.caml').write_bytes(wallpaper['wallpaper/main.caml'] + b'\n')
        failed = False
        try:
            load_wallpaper(foreign)
        except SystemExit:
            failed = True
        check(failed, 'a wallpaper overlay with a foreign main.caml is accepted')

        if SUPPLICANT.is_file():
            check(code_directory(signature_blobs(SUPPLICANT), SUPPLICANT)['page_size'] == PAGE_SIZE,
                  'the built supplicant does not use 4 KiB pages')

        module.write(first, [entry for entry in merged_files if entry[0] != 'wallpaper/main.caml'])
        failed = False
        try:
            verify_addon(first, base, bodies)
        except SystemExit:
            failed = True
        check(failed, 'a total addon without wallpaper/main.caml is accepted')
    print('self-test: %d checks passed (pins, wallpaper, merge, fairplay, signature, addon round-trip, '
          'refusals)' % checks)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true',
                        help='verify the artifacts of a previous run (no compiler)')
    parser.add_argument('--self-test', action='store_true',
                        help='host test: pinned cache, merge, signature, addon round-trip')
    parser.add_argument('--base-addon', type=Path,
                        help='addon to extend (default: the newest of %s)' % ', '.join(BASE_PREFERENCE))
    parser.add_argument('--addon', type=Path,
                        help='merged archive path (default: %s)' % rel(DEFAULT_ADDON))
    parser.add_argument('--stock-launchd-plist', type=Path,
                        help='stock 21H461 /System/Library/xpc/launchd.plist (default: the pinned '
                             'copy in %s or any mounted 21H461 volume)' % rel(STOCK_LAUNCHD))
    parser.add_argument('--wallpaper-dir', type=Path, default=WALLPAPER,
                        help='the five pinned wallpaper files (default: %s); regenerated with '
                             'make-wallpaper-overlay.py when missing and --dmg is given' % rel(WALLPAPER))
    parser.add_argument('--dmg', type=Path,
                        help='OS component image (this tree keeps %s); a missing wallpaper overlay is '
                             'regenerated from it under a read-only mount' % rel(DEFAULT_DMG))
    parser.add_argument('--jobs', type=int, default=8)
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
