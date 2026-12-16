#!/usr/bin/env python3
"""Build and sign `unixnu-wpa_supplicant`, and stage the two pinned inputs the Wi-Fi units consume.

This is a **module builder**: it produces the three build products of the Wi-Fi / wallpaper half of the
SysHook overlay and stops there. `scripts/dagu/compose-hooks.py` owns the addon, the
`xpc/launchd.plist` cache and its detached CodeDirectory signature (Phase 3 split); nothing here merges
a plist, strips a job, re-signs a cache or rewrites an archive any more.

Three things come out of this script, all under build/:

  build/dagu-wifi/unixnu-wpa_supplicant   the original wpa_supplicant 2.12 plus the workspace's native
                                          cfg80211 backend (`-Dsheng`, userspace/driver_sheng.c),
                                          compiled for arm64-apple-ios17.0 and signed ad-hoc with 4 KiB
                                          pages (-target arm64-apple-ios17.0 / --pagesize 4096);
  build/dagu-wifi/stock-launchd.plist     the **pristine** 21H461 /System/Library/xpc/launchd.plist,
                                          copied read-only out of the OS image (never committed: it is
                                          an Apple artifact);
  build/dagu-wallpaper/overlay            the five pinned wallpaper files, regenerated from --dmg when
                                          missing (never committed: they are converted Apple media).

Consumers (package/core/SysHook/hooks/ipados-17.7.11-21H461/):

  wifi-supplicant.toml  [[files]]        src = build/dagu-wifi/unixnu-wpa_supplicant
  profile.toml          [launchd_cache]  stock_plist = build/dagu-wifi/stock-launchd.plist
  wallpaper.toml        [[files]] x 5    src = build/dagu-wallpaper/overlay/J120.png, J120-Dark.png,
                                         main.caml, index.xml, assetManifest.caml

The stock cache is the only reason a launchd step still lives in this half of the tree: launchd loads
every system job from /System/Library/xpc/launchd.plist at boot, and v47 proved that replacing a
/System/Library/LaunchDaemons/*.plist after boot changes nothing. So the Wi-Fi delta -- one new
supplicant job, the com.apple.BlueTool job promoted to root without pressure exit, and the three
com.apple.fairplayd* Mach names removed from the fairplayd.A2 job while every other key of that job
(com.apple.unfreed with HostSpecialPort 17 above all) stays untouched -- has to be merged into that
cache and signed. That merge and its signature now belong to compose-hooks.py, driven by the launchd
deltas declared in wifi-supplicant.toml; this script only has to hand over the byte-exact Apple file to
merge onto.

Hence the hard rule: never stage a merged or re-signed cache here, and never edit these bytes.
profile.toml pins the stock sha256 (and the CDHash compose-hooks.py recomputes with its own
build_detached_codesig() before it writes anything), so a doctored file breaks the orchestrator's first
gate -- which is exactly the wanted behaviour.

The five wallpaper entries are what the GPU addon already mounts over the sealed 7570 animation
(dagu-audio-addon-mount.patch, native_gpu_addon_prepare): the animation's images are HEIC, which
ImageIO cannot decode without the hardware HEVC decoder, so ../UniXNU/scripts/make-wallpaper-overlay.py
converts them to PNGs. Those bytes are pinned here to the v107/v108 set. The overlay is a build product
in build/dagu-wallpaper/overlay, regenerated from --dmg when it is missing and refused -- never silently
dropped -- when neither the files nor the image are available.

Usage (host, macOS):

    # build the supplicant, stage the stock cache and the wallpaper overlay
    scripts/dagu/userland/dagu-wifi-userland.py

    # the same, regenerating a missing wallpaper overlay from the OS component (mounted read-only
    # for this run and always detached again)
    scripts/dagu/userland/dagu-wifi-userland.py --dmg .cache/firmware/target-volumes/044-76040-038.dmg

    # re-verify what a previous run left behind (no compiler, no writes)
    scripts/dagu/userland/dagu-wifi-userland.py --check

    # host test: the pins, the pristine-stock gates and the refusals (no compiler)
    scripts/dagu/userland/dagu-wifi-userland.py --self-test

    # then let the orchestrator merge launchd and write the addon:
    python3 scripts/dagu/compose-hooks.py

Nothing here writes outside build/dagu-wifi and build/dagu-wallpaper.
"""
from __future__ import annotations

import argparse
import hashlib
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

REPO = Path(__file__).resolve().parents[3]                 # scripts/dagu/userland/<name>.py -> UniXNU-dagu
UNIXNU = REPO.parent / 'UniXNU'                            # official checkout (read-only for us)
BUILD = REPO / 'build/dagu-wifi'
WALLPAPER = REPO / 'build/dagu-wallpaper/overlay'           # the five pinned wallpaper files
DEFAULT_DMG = REPO / '.cache/firmware/target-volumes/044-76040-038.dmg'   # IPSW component "OS"
WORKSPACE = BUILD / 'Ath12kWifi'                           # upstream Ath12kWifi checkout
SUPPLICANT = BUILD / 'unixnu-wpa_supplicant'
STOCK_LAUNCHD = BUILD / 'stock-launchd.plist'
META = BUILD / 'wifi-build-meta.json'

TARGET_TRIPLE = 'arm64-apple-ios17.0'
PAGE_SIZE = 4096
IDENT_SUPPLICANT = 'org.unixnu.wifi.supplicant'

# The stock 21H461 launchd cache. The digest pins the image this build product came from, and is the
# same pin profile.toml [launchd_cache] carries: compose-hooks.py refuses to merge onto anything else.
# (The CDHash/identifier/version/flags of that Apple signature live in profile.toml, where the
# orchestrator recomputes them with its own builder.)
STOCK_LAUNCHD_SHA256 = 'f1b99c4e3e738cb1c2622ad82f5e78cd2fbd1f88c8ced13c423aabf91b2b22eb'

# The jobs the orchestrator owns. A staged cache that already names one of them is a merged cache
# (or someone else's build product), and merging onto it would apply the delta twice.
OWNER_JOB_PREFIX = '/System/Library/LaunchDaemons/org.unixnu.'

# The wallpaper overlay the kernel mounts over the sealed layered animation. Pinned to the v107/v108
# bytes: the PNGs are a converted artifact, so a different image, CAML or index is a deliberate act --
# verify it on the device and bump the digests here together.
WALLPAPER_FILES = (('J120.png', '2c7ea57f0d13032d463628c99e7ee41947666fd71053f85874e6d1406e532d63'),
                   ('J120-Dark.png', '40fc2bdeae7f37656a963545a552f7d9880e7a9ce4ad6000d3c673299b319e6e'),
                   ('main.caml', '37dc1f451be2bf57f1957e906146aeb2670d5ecfff42697ad466eac539483a62'),
                   ('index.xml', '66eea29ec1de3057a0504abf5e05b90f4bf522d330de45bf2a7939a303c29b12'),
                   ('assetManifest.caml', '0b5d74fe5cf879d832fb8b29c8141954a86eb90e275dd848344c83cd952cf744'))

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


def inspect_binary(path, identifier):
    """Verify the ad-hoc signature and return the numbers the consumer units and the pins need."""
    path = Path(path)
    if not path.is_file():
        die('missing %s; run the script without --check first' % rel(path))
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
    data = path.read_bytes()
    return {'path': rel(path), 'bytes': len(data), 'sha256': sha256(data),
            'cdhash': info['cdhash'], 'identifier': info['identifier'],
            'page_size': info['page_size'], 'executable_limit': info['executable_limit'],
            'codesign': display}


def measure_binary(path, identifier):
    """Sign ad-hoc with 4 KiB pages, then verify what the signature on disk actually says."""
    run(['codesign', '--force', '--sign', '-', '--pagesize', str(PAGE_SIZE),
         '--identifier', identifier, str(path)])
    return inspect_binary(path, identifier)


# --------------------------------------------------------------------------------------------------
# The stock cache: found, pinned, staged read-only. The merge itself lives in compose-hooks.py.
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


def read_stock(path):
    """The staged cache has to be the byte-exact Apple file: profile.toml merges onto exactly this one."""
    data = Path(path).read_bytes()
    digest = sha256(data)
    if digest != STOCK_LAUNCHD_SHA256:
        die('%s is not the pinned 21H461 launchd cache (sha256 %s, expected %s); stage it out of the OS '
            'image instead of editing or re-signing it, because compose-hooks.py merges its launchd '
            'delta onto the pristine file and needs that baseline'
            % (rel(path), digest, STOCK_LAUNCHD_SHA256))
    return data


def launchd_jobs(data, path):
    """Parse the staged cache and prove it is pristine: a VersionNumber=7 cache with no owner job."""
    try:
        document = plistlib.loads(data)
    except plistlib.InvalidFileException:
        die('%s is not a property list' % rel(path))
    if document.get('VersionNumber') != 7 or not isinstance(document.get('LaunchDaemons'), dict):
        die('%s is not a VersionNumber=7 launchd cache with a LaunchDaemons dictionary' % rel(path))
    jobs = document['LaunchDaemons']
    owned = sorted(key for key in jobs if key.startswith(OWNER_JOB_PREFIX))
    if owned:
        die('%s already carries the owner jobs %s; the staged file has to be the pristine Apple cache '
            '(compose-hooks.py merges its delta onto stock, so a merged file would be merged twice)'
            % (rel(path), ', '.join(owned)))
    return jobs


def stage_stock_launchd(path):
    data = read_stock(path)
    STOCK_LAUNCHD.parent.mkdir(parents=True, exist_ok=True)
    if not STOCK_LAUNCHD.is_file() or STOCK_LAUNCHD.read_bytes() != data:
        STOCK_LAUNCHD.write_bytes(data)
    return data


def checked_stock(args):
    """The staged product -- not just some mounted copy -- has to be in place for --check/--self-test."""
    path = Path(args.stock_launchd_plist) if args.stock_launchd_plist is not None else STOCK_LAUNCHD
    if not path.is_file():
        die('missing %s (profile.toml [launchd_cache] stock_plist); run the script with --dmg or '
            '--stock-launchd-plist to stage the pristine 21H461 cache' % rel(path))
    return path, read_stock(path)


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
            die('%s is missing %s: wallpaper.toml ships all five overlay files, and compose-hooks.py '
                'refuses a unit whose source does not exist' % (rel(directory), name))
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
        die('%s, and the wallpaper unit is never composed without its five files: pass --dmg %s to '
            'regenerate them with %s, or restore the pinned files'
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
    # two runs are bit-identical, so the CDHash in the meta stays valid across rebuilds of this tree.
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
# Modes.
# --------------------------------------------------------------------------------------------------
def build(args):
    stock = find_stock(args.stock_launchd_plist)
    stock_bytes = stage_stock_launchd(stock)
    jobs = launchd_jobs(stock_bytes, STOCK_LAUNCHD)
    print('stock:  %s (%d B, sha256 %s, %d pristine jobs, no owner job)'
          % (rel(STOCK_LAUNCHD), len(stock_bytes), STOCK_LAUNCHD_SHA256[:16], len(jobs)))

    wallpaper_dir = wallpaper_overlay(args.wallpaper_dir, args.dmg)
    wallpaper = load_wallpaper(wallpaper_dir)
    print('wallpaper: %s (%d pinned files, %d B)'
          % (rel(wallpaper_dir), len(WALLPAPER_FILES),
             sum(len(body) for body in wallpaper.values())))

    native_adapter = build_supplicant(args.jobs)
    supplicant = measure_binary(SUPPLICANT, IDENT_SUPPLICANT)
    print('supplicant: %s (%d B, CDHash %s, -Dsheng, %s)'
          % (rel(SUPPLICANT), supplicant['bytes'], supplicant['cdhash'], TARGET_TRIPLE))

    meta = {
        'schema': 2,
        'stage': 'module products only; compose-hooks.py owns the addon, the launchd cache and its '
                 'signature',
        'target': {'triple': TARGET_TRIPLE, 'page_size': PAGE_SIZE},
        'supplicant': dict(supplicant, driver='sheng', native_adapter=native_adapter),
        'stock': {'path': rel(STOCK_LAUNCHD), 'bytes': len(stock_bytes),
                  'sha256': STOCK_LAUNCHD_SHA256,
                  'source': rel(stock),
                  'note': 'pristine Apple cache; profile.toml pins its sha256/CDHash and '
                          'compose-hooks.py merges the launchd delta on top of exactly these bytes'},
        'wallpaper': {'dir': rel(wallpaper_dir),
                      'files': {name: {'bytes': len(wallpaper['wallpaper/' + name]),
                                       'sha256': digest}
                                for name, digest in WALLPAPER_FILES},
                      'note': 'mounted by native_gpu_addon_prepare over the sealed 7570 Flat '
                              'animation (dagu-audio-addon-mount.patch), so the boot args keep '
                              'gpu-addon=1'},
        'consumers': {
            'supplicant': 'wifi-supplicant.toml [[files]] src = %s' % rel(SUPPLICANT),
            'stock': 'profile.toml [launchd_cache] stock_plist = %s' % rel(STOCK_LAUNCHD),
            'wallpaper': 'wallpaper.toml [[files]] src = %s/*' % rel(wallpaper_dir),
        },
        'next': 'python3 scripts/dagu/compose-hooks.py',
    }
    # Tie the supplicant to the kernel-side library it was built against, when that build is present.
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
    print('next:   python3 scripts/dagu/compose-hooks.py')
    return meta


def check(args):
    info = inspect_binary(SUPPLICANT, IDENT_SUPPLICANT)
    print('check:  %s CDHash %s, %d B, %s, pages %d'
          % (rel(SUPPLICANT), info['cdhash'], info['bytes'], info['identifier'],
             info['page_size']))

    stock_path, stock_bytes = checked_stock(args)
    jobs = launchd_jobs(stock_bytes, stock_path)
    print('check:  %s is the pristine 21H461 cache (sha256 %s, %d jobs, no owner job)'
          % (rel(stock_path), STOCK_LAUNCHD_SHA256[:16], len(jobs)))

    wallpaper_dir = Path(args.wallpaper_dir)
    wallpaper = load_wallpaper(wallpaper_dir)
    print('check:  %s carries the five pinned wallpaper files (%d B)'
          % (rel(wallpaper_dir), sum(len(body) for body in wallpaper.values())))

    if META.is_file():
        meta = json.loads(META.read_text())
        if meta.get('schema') != 2:
            print('check:  %s predates the Phase 3 split; rerun the script to refresh it'
                  % rel(META))
        else:
            expected = meta['supplicant']
            for key, value in (('sha256', info['sha256']), ('bytes', info['bytes']),
                               ('cdhash', info['cdhash'])):
                if expected.get(key) != value:
                    die('%s: %s is %r, %s says %r (was the file rebuilt?)'
                        % (rel(SUPPLICANT), key, value, rel(META), expected.get(key)))
            if meta.get('stock', {}).get('sha256') != STOCK_LAUNCHD_SHA256:
                die('%s records another stock cache than the profile pin' % rel(META))
            print('check:  %s matches %s' % (rel(SUPPLICANT), rel(META)))
    else:
        print('check:  no %s yet (a build run writes it)' % rel(META))
    print('check:  module products are ready for python3 scripts/dagu/compose-hooks.py')


def self_test(args):
    """Host test: the pins, the pristine-stock gates and the refusals -- no compiler, no addon."""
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

    # 1. The wallpaper overlay is the pinned five files.
    wallpaper_dir = wallpaper_overlay(args.wallpaper_dir, args.dmg)
    wallpaper = load_wallpaper(wallpaper_dir)
    check(len(wallpaper) == len(WALLPAPER_FILES), 'the overlay does not carry five files')
    for name, digest in WALLPAPER_FILES:
        check(sha256(wallpaper['wallpaper/' + name]) == digest,
              '%s is not the pinned wallpaper file' % name)

    # 2. The staged stock cache is the pristine Apple file -- the merge baseline, never a merged cache.
    stock_path, stock_bytes = checked_stock(args)
    jobs = launchd_jobs(stock_bytes, stock_path)
    check(sha256(stock_bytes) == STOCK_LAUNCHD_SHA256, 'the staged stock cache is not the pin')
    check(len(jobs) > 500, 'the staged stock cache carries only %d jobs' % len(jobs))
    check(not [key for key in jobs if key.startswith(OWNER_JOB_PREFIX)],
          'the staged cache already ships an owner job')

    # 3. The supplicant, when it has been built and signed.
    if SUPPLICANT.is_file():
        info = inspect_binary(SUPPLICANT, IDENT_SUPPLICANT)
        check(info['page_size'] == PAGE_SIZE, 'the built supplicant does not use 4 KiB pages')
        check(info['identifier'] == IDENT_SUPPLICANT, 'the built supplicant identifier')
        check(len(info['cdhash']) == 40 and bytes.fromhex(info['cdhash']), 'the supplicant CDHash')
        print('self-test: %s CDHash %s' % (rel(SUPPLICANT), info['cdhash']))
    else:
        print('self-test: note -- %s not built yet; run the script to include it' % rel(SUPPLICANT))

    # 4. Refusals: the gates have to fire, not just pass.
    with tempfile.TemporaryDirectory(prefix='dagu-wifi-self-') as directory:
        foreign = Path(directory) / 'foreign-wallpaper'
        foreign.mkdir()
        for name, _digest in WALLPAPER_FILES:
            (foreign / name).write_bytes(wallpaper['wallpaper/' + name])
        (foreign / 'main.caml').write_bytes(wallpaper['wallpaper/main.caml'] + b'\n')
        refuses(lambda: load_wallpaper(foreign),
                'a wallpaper overlay with a foreign main.caml is accepted')

        refused = Path(directory) / 'absent'
        refuses(lambda: wallpaper_overlay(refused, None),
                'a missing wallpaper overlay without --dmg is accepted')

        tampered = Path(directory) / 'launchd.plist'
        tampered.write_bytes(stock_bytes + b'\x00')
        refuses(lambda: read_stock(tampered), 'a stock cache with one extra byte is accepted')

        merged = plistlib.loads(stock_bytes)
        merged['LaunchDaemons'][OWNER_JOB_PREFIX + 'wifi.supplicant.plist'] = {
            'Label': 'org.unixnu.wifi.supplicant'}
        merged_bytes = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
        refuses(lambda: launchd_jobs(merged_bytes, tampered),
                'a staged cache that already ships an owner job is accepted')

        refuses(lambda: launchd_jobs(plistlib.dumps({'VersionNumber': 6}), tampered),
                'a cache that is not VersionNumber=7 with LaunchDaemons is accepted')

    print('self-test: %d checks passed (wallpaper pins, pristine stock cache, supplicant signature, '
          'refusals)' % checks)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true',
                        help='verify the products of a previous run (no compiler, no writes)')
    parser.add_argument('--self-test', action='store_true',
                        help='host test: pins, pristine-stock gates and refusals')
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
