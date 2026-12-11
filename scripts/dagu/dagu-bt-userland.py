#!/usr/bin/env python3
"""Build, patch, sign and package the dagu Bluetooth Phase C-2 userland set.

Phase C-2 ships three user-space pieces: two compiled here from the BSD-licensed sources in
package/Bluetooth/userland, and the 21H461 bluetoothd itself, taken from the mounted Apple image and
patched in place by the audited j716f reference patcher:

  QcaBTType0.dylib  Type0.c. A 21H461-locked Type-0 capability publisher for the stock arm64
                    bluetoothd. Its constructor refuses to load unless the main image's LC_UUID is
                    the pinned build, then publishes the controller's real extended-advertising
                    support into the native caches, the advertising model and the HCI command
                    selection, and answers the advertising-sets query asynchronously. Every address
                    it touches comes from qbt_ios17_layout.h, generated for that build and pinned
                    here byte for byte.
  BlueTool          BlueTool.c. The com.apple.BlueTool XPC bootstrap adapter. `RunBuiltinScript
                    boot|init` writes kern.qbt_power_on, `deepsleep` reads kern.qbt_boot, and the
                    reply carries kern.qbt_firmware plus manufacturer 29 (the Bluetooth SIG company
                    id of Qualcomm Technologies International). Those three oids are the ones C-1
                    registers (package/Bluetooth/DaguBtSkywalk.cpp); this script proves that the
                    strings in BlueTool.c and in DaguBtSkCore.h are the same, character for
                    character.
  bluetoothd        Stock 21H461 /usr/sbin/bluetoothd, patched in place by
                    refs/other/SM8150_UniXNU-j716f-Denis0x00/scripts/patch-j716f-bluetoothd.py:
                    vendor_routing() + volatile_root_keys() + h4_shutdown() + capability_adapter()
                    -- the kern.hv_vmm_present early-out is neutralised and LC_LOAD_DYLIB
                    /usr/lib/QcaBTType0.dylib is appended in the header slack -- then
                    resign_adhoc() rewrites only the 4 KiB page hashes, so the complete Apple
                    entitlements blob (127 keys, XML and DER slots) survives byte for byte.
                    Without the patch the dylib is never loaded and the controller never leaves
                    the VMM early-out, which is why C-2 cannot leave this binary stock.

They ride in the boot addon as ever:

  bt-lib/QcaBTType0.dylib  -> /private/var/ngpu/bt-lib/QcaBTType0.dylib, union-mounted over /usr/lib
  bt-bin/BlueTool          -> /private/var/ngpu/bt-bin/BlueTool,     union-mounted over /usr/sbin
  bt-bin/bluetoothd        -> /private/var/ngpu/bt-bin/bluetoothd,   union-mounted over /usr/sbin, shadows the sealed one

(patches/xnu/dagu-bt-addon-mount.patch; the bt-bin keeper check is /usr/sbin/notifyd, because the
union now shadows the sealed /usr/sbin/bluetoothd with the patched copy). Running from owner Data
means AMFI needs their CDHashes in the owner trust module, so this script prints the GPU_EXTRA_CDHASH
value build-boot.sh forwards to build-dagu-owner-trust.py: three hashes, one per bt-* entry. All
entries keep constraintCategory 0 -- the historic value. A 7 would be a one-entry experiment
(_work/modules/bluetooth/phase-c-design.md R1), not a default.

Usage (host, macOS: needs Xcode's iphoneos SDK, codesign, and the UniXNU checkout beside this one):

    # build both binaries, host-test them, sign, measure, merge into the newest addon chain
    scripts/dagu/dagu-bt-userland.py

    # print the merge command and the trust argument only; write no archive
    scripts/dagu/dagu-bt-userland.py --no-addon

    # re-verify what a previous run left in build/dagu-bt-userland (no compiler needed)
    scripts/dagu/dagu-bt-userland.py --check

    # merge again from the staged binaries (no compiler, but the archive is rebuilt)
    scripts/dagu/dagu-bt-userland.py --addon-only

    # host test: pins, both compiles, determinism, addon round-trip, negative cases
    scripts/dagu/dagu-bt-userland.py --self-test

What is pinned and re-checked on every run:

  * qbt_ios17_layout.h by SHA-256, by its UUID bytes, by all 39 macros and 13 static asserts it
    must define, and by the values of the addresses that decide correctness -- so the dylib cannot
    silently target a different iPadOS build;
  * the stock 21H461 /usr/sbin/bluetoothd (sha256 3f1e4493..., CDHash fe7bc182...) whenever a
    mounted 21H461 volume or --bluetoothd is available: LC_UUID == QBT_NATIVE_UUID, descriptor slot
    209 is opcode 0x203b with support bit 0x2480, all 25 opcodes the publisher requires are in the
    0x109-entry table, no support bit indexes past its 64-byte bitmap, and the CodeDirectory page
    size is the same 4096 this script signs with;
  * the patched bluetoothd it derives from that stock image: the pinned output digest and CDHash
    (189a1d1d..., f6ea2ee3...), the pinned 51-patch set in the pinned code cave, LC_LOAD_DYLIB
    /usr/lib/QcaBTType0.dylib present in the load commands and in otool -L, the same 9893760
    bytes, non-PAC arm64 and the unchanged com.apple.bluetoothd identifier, 4 KiB CodeDirectory
    pages, codesign --verify --strict clean, and every signature blob except the CodeDirectory
    byte-identical to stock -- the whole 127-key Apple entitlements blob (XML and DER) survives
    the in-place ad-hoc re-sign;
  * the Mach-O shape of both products (thin arm64, subtype 0 = non-PAC, iOS 17 platform, libSystem
    only, no rpaths) and the dylib's single __init_offsets entry -- its constructor;
  * the three kern.qbt_* names against DaguBtSkCore.h.

The signature is ad-hoc with --pagesize 4096, the exact j716f command; BlueTool also gets
BlueTool.entitlements.plist (com.apple.private.security.no-container) and the dylib gets none.
Nothing here writes outside build/dagu-bt-userland and build/dagu-plugin.
"""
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

REPO = Path(__file__).resolve().parents[2]            # UniXNU-dagu
UNIXNU = REPO.parent / 'UniXNU'                       # official checkout (read-only for us)
USERLAND = REPO / 'package/Bluetooth/userland'
SKCORE = REPO / 'package/Bluetooth/DaguBtSkCore.h'
STAGE = REPO / 'build/dagu-bt-userland'
PLUGIN = REPO / 'build/dagu-plugin'
LAYOUT = USERLAND / 'qbt_ios17_layout.h'

TARGET_MINIMUM_OS = '17.0'
PAGE_SIZE = 4096
IDENT_TYPE0 = 'org.unixnu.bluetooth.Type0'
IDENT_BLUETOOL = 'org.unixnu.bluetooth.BlueTool'
IDENT_BLUETOOTHD = 'com.apple.bluetoothd'   # unchanged: resign_adhoc rewrites page hashes only

# The addon chain, newest first: the merged archive must carry GPU + audio + lockdown + bluetooth,
# so a later phase always extends the file an earlier one produced instead of replacing it.
BASE_PREFERENCE = ('dagu-gpu-audio-lockdown-addon.bin',
                   'dagu-gpu-audio-addon.bin',
                   'agx-gpuaddon-fl42.bin',
                   'agx-gpuaddon-fl43.bin')

# The overlay this script feeds (patches/xnu/dagu-bt-addon-mount.patch): bt-lib -> /usr/lib and
# bt-bin -> /usr/sbin, files 0755 so launchd can exec bluetoothd and BlueTool from owner Data. The
# bt-bin union shadows the sealed /usr/sbin/bluetoothd with the patched copy, which is why the
# kernel-side keeper probe is /usr/sbin/notifyd -- a stock /usr/sbin entry the overlay never touches.
ADDON_ENTRIES = (('bt-lib/QcaBTType0.dylib', 'QcaBTType0.dylib'),
                 ('bt-bin/BlueTool', 'BlueTool'),
                 ('bt-bin/bluetoothd', 'bluetoothd'))
ADDON_MODES = {'bt-lib/QcaBTType0.dylib': 0o755, 'bt-bin/BlueTool': 0o755,
               'bt-bin/bluetoothd': 0o755}
PRODUCT_MODES = {artifact: ADDON_MODES[name] for name, artifact in ADDON_ENTRIES}

# The ABI header, pinned. Regenerating it for a different bluetoothd is a deliberate act: bump this
# digest together with the UUID below and re-run --self-test.
LAYOUT_SHA256 = 'e05dbe40ceb8cbd92b33d57438a007a571ee098d9c7d8644efdc8b7f01510395'
NATIVE_UUID = bytes.fromhex('0f836381d07b36e49dbb8a44782b9c14')   # 0F836381-D07B-36E4-9DBB-8A44782B9C14
LAYOUT_MACROS = (
    'NATIVE_UUID', 'STATE', 'STATE_BYTES', 'DESCRIPTORS', 'DESCRIPTOR_COUNT', 'SUPPORT_TABLE',
    'SUPPORT_BYTES', 'LE_FEATURES', 'SUBMIT', 'ADVANCE', 'CHAIN_FAIL', 'CHAIN_CONTEXT',
    'INIT_SUBMIT_FLAG', 'MODEL', 'SET_EXT_ADV', 'SET_SPEC_ADV', 'SET_ADV_HANDLES',
    'SET_ENH_CONNECTION', 'SET_EXT_SCAN', 'SET_EXT_SCAN_HCI', 'SET_CODED_SCAN', 'SET_PERIODIC_ADV',
    'SET_PERIODIC_SYNC', 'CACHE_EXT_ADV', 'CACHE_EXT_SCAN', 'CACHE_SPEC_ADV', 'CACHE_ENH_CONNECTION',
    'CACHE_PERIODIC_ADV', 'CACHE_PERIODIC_SYNC', 'CACHE_PAST_SEND', 'CACHE_PAST_RECV',
    'CACHE_CODED_PHY', 'CACHE_PHY_2M', 'LEGACY_STEP', 'ALL_STEP', 'MODEL_MULTIPLE_ADV', 'ADV_MODE',
    'ADV_CAPACITY', 'ID_ADV_SETS')
# The values that decide whether the addresses land on the right structures of the 21H461 build
# (verified against the real binary: see the stock checks below).
LAYOUT_VALUES = {
    'STATE': 0x100947f00, 'STATE_BYTES': 0x80, 'DESCRIPTORS': 0x100925dc0,
    'DESCRIPTOR_COUNT': 0x109, 'SUPPORT_TABLE': 0x100945820, 'SUPPORT_BYTES': 0x40,
    'LE_FEATURES': 0x1009457b4, 'INIT_SUBMIT_FLAG': 0x100945804, 'CHAIN_CONTEXT': 0x100930de8,
    'MODEL': 0x10004681c, 'MODEL_MULTIPLE_ADV': 0xa0, 'ADV_MODE': 0x88, 'ADV_CAPACITY': 0x5,
    'ID_ADV_SETS': 0xd1, 'LEGACY_STEP': 0x1007a7deb, 'ALL_STEP': 0x1007a7deb,
}
LAYOUT_ASSERTS = (('ext_adv', 16), ('periodic_adv', 17), ('periodic_sync', 18),
                  ('past_sender', 19), ('past_recipient', 20), ('ext_scan', 21),
                  ('enhanced_connection', 22), ('spec_adv', 23), ('coded_phy', 24),
                  ('phy_2m', 25), ('adv_sets', 28), ('status', 64), ('parameters', 72))

# The stock 21H461 /usr/sbin/bluetoothd these offsets were derived from. Identical bytes to the
# j716f reference target, which is why its layout generator applies unchanged.
STOCK_BLUETOOTHD_SHA256 = '3f1e4493ea6a76976625f7af58a8f330c0c90d82d9020b11110b4f3f5b758df4'
STOCK_BLUETOOTHD_CDHASH = 'fe7bc182386a2766c7574f8b48412ff9df113564'
STOCK_BLUETOOTHD_BYTES = 9893760
STOCK_DESCRIPTOR_TABLE = 0x100925dc0
STOCK_DESCRIPTOR_COUNT = 0x109
STOCK_DESCRIPTOR_ENTRY = 24
STOCK_ADV_SETS_SLOT = 209          # QBT_ID_ADV_SETS, the validator's 0x203b slot
STOCK_ADV_SETS_BIT = 0x2480
STOCK_REQUIRED_OPCODES = (0x2035, 0x2036, 0x2037, 0x2038, 0x2039, 0x203a, 0x203b, 0x203c, 0x203d,
                          0x2041, 0x2042, 0x2043, 0x203e, 0x203f, 0x2040, 0x2044, 0x2045, 0x2046,
                          0x205a, 0x205b, 0x2059, 0x205c, 0x205d, 0x2030, 0x2032)

# The patched image, pinned. The j716f reference patcher is deterministic (fixed code cave, no
# timestamp), so the whole file can be pinned: a different digest means the reference under refs/
# changed, which is a deliberate act -- re-audit it and bump these numbers together.
REFERENCE_SCRIPTS = Path(os.environ.get('UNIXNU_BT_REFERENCE')
                         or REPO.parents[1] / 'refs/other/SM8150_UniXNU-j716f-Denis0x00/scripts')
REFERENCE_PATCHER = 'patch-j716f-bluetoothd.py'
PATCHED_BLUETOOTHD_SHA256 = '189a1d1d2c1ce140d1d905e183e8bce24c0e82357d77102b82493a13429159c7'
PATCHED_BLUETOOTHD_CDHASH = 'f6ea2ee37a1b850f7d05c72730d03196f6e2cbaa'
PATCHED_BLUETOOTHD_PATCHES = 51
PATCHED_BLUETOOTHD_ENTITLEMENTS = 127   # keys of the Apple entitlements blob the re-sign keeps
NATIVE_DYLIB = '/usr/lib/QcaBTType0.dylib'   # the LC_LOAD_DYLIB capability_adapter() appends

# The three oids BlueTool looks up by name (bt/BlueTool.c) and DaguBtSkCore.h reserves.
SYSCTLS = {'kern.qbt_power_on': 'DAGU_BT_SK_SYSCTL_POWER_ON',
           'kern.qbt_boot': 'DAGU_BT_SK_SYSCTL_BOOT',
           'kern.qbt_firmware': 'DAGU_BT_SK_SYSCTL_FIRMWARE'}

BLUETOOL_ENTITLEMENTS = {'com.apple.private.security.no-container': True}

# Mach-O constants used by the shape gates.
MH_MAGIC_64 = 0xFEEDFACF
MH_EXECUTE, MH_DYLIB = 2, 6
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_MASK = 0x00FFFFFF
PLC_IOS = 2
LC_SEGMENT_64, LC_LOAD_DYLIB, LC_ID_DYLIB, LC_UUID, LC_BUILD_VERSION = 0x19, 0xC, 0xD, 0x1B, 0x32
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CS_SLOT_CODE_DIRECTORY = 0
CS_SLOT_ENTITLEMENTS = 5
CS_SLOT_DER_ENTITLEMENTS = 7

HOST_TEST_MINIMUM_CASES = 62    # the ported suite reports 62; this is a floor, not the exact count


def die(message):
    raise SystemExit('dagu-bt-userland: ' + message)


def rel(path):
    try:
        return str(Path(path).resolve().relative_to(REPO))
    except ValueError:
        return str(path)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True,
                            **kwargs)
    if result.returncode:
        die('command failed (%d): %s\n%s%s'
            % (result.returncode, ' '.join(str(part) for part in command),
               result.stdout or '', result.stderr or ''))
    return result


# --------------------------------------------------------------------------------------------------
# Mach-O and code signature readers: the shape gates and the CDHash come out of the bytes, not out
# of a tool's prose. codesign's own view is compared against these in measure().
# --------------------------------------------------------------------------------------------------
def macho(path):
    data = Path(path).read_bytes()
    if len(data) < 32 or struct.unpack_from('<I', data, 0)[0] != MH_MAGIC_64:
        die('%s is not a thin 64-bit Mach-O' % rel(path))
    cputype, cpusubtype, filetype, ncmds, sizeofcmds = struct.unpack_from('<iiIII', data, 4)
    info = {'path': str(path), 'bytes': len(data), 'cputype': cputype,
            'cpusubtype': cpusubtype & CPU_SUBTYPE_MASK, 'filetype': filetype, 'uuid': None,
            'platform': None, 'minos': None, 'sdk': None, 'segments': {}, 'sections': {},
            'dylibs': [], 'id_dylib': None, 'data': data}
    at, end = 32, 32 + sizeofcmds
    if end > len(data):
        die('%s: load commands run past the file' % rel(path))
    for _ in range(ncmds):
        if at + 8 > end:
            die('%s: truncated load commands' % rel(path))
        cmd, size = struct.unpack_from('<II', data, at)
        if size < 8 or at + size > end:
            die('%s: load command %#x has size %d' % (rel(path), cmd, size))
        if cmd == LC_SEGMENT_64:
            name = data[at + 8:at + 24].rstrip(b'\0').decode('ascii', 'replace')
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, at + 24)
            nsects = struct.unpack_from('<I', data, at + 64)[0]
            info['segments'][name] = (vmaddr, vmsize, fileoff, filesize)
            sect_at = at + 72
            for _ in range(nsects):
                sectname = data[sect_at:sect_at + 16].rstrip(b'\0').decode('ascii', 'replace')
                segname = data[sect_at + 16:sect_at + 32].rstrip(b'\0').decode('ascii', 'replace')
                ssize = struct.unpack_from('<Q', data, sect_at + 40)[0]
                info['sections'][(segname, sectname)] = ssize
                sect_at += 80
        elif cmd == LC_UUID:
            info['uuid'] = data[at + 8:at + 24]
        elif cmd == LC_BUILD_VERSION:
            platform, minos, sdk = struct.unpack_from('<III', data, at + 8)
            info['platform'] = platform
            info['minos'] = decode_version(minos)
            info['sdk'] = decode_version(sdk)
        elif cmd in (LC_LOAD_DYLIB, LC_ID_DYLIB):
            name_offset = struct.unpack_from('<I', data, at + 8)[0]
            name = data[at + name_offset:data.index(b'\0', at + name_offset)].decode('utf-8',
                                                                                    'replace')
            if cmd == LC_ID_DYLIB:
                info['id_dylib'] = name
            else:
                info['dylibs'].append(name)
        at += size
    return info


def decode_version(value):
    return '%d.%d.%d' % (value >> 16, (value >> 8) & 0xFF, value & 0xFF)


def vm_to_offset(info, address):
    """File offset of a virtual address, or None when it is zero-fill (no bytes in the file)."""
    for vmaddr, _vmsize, fileoff, filesize in info['segments'].values():
        if vmaddr <= address < vmaddr + filesize:
            return fileoff + (address - vmaddr)
    return None


def signature_blobs(path):
    """The embedded signature as {type: full blob bytes} (8-byte big-endian header included)."""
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
    version = struct.unpack_from('>I', cd, 8)[0]
    ident_offset = struct.unpack_from('>I', cd, 20)[0]
    limit = struct.unpack_from('>I', cd, 32)[0]     # codeLimit, the bytes the hashes cover
    hash_size, hash_type, page_shift = cd[36], cd[37], cd[39]
    identifier = cd[ident_offset:cd.index(b'\0', ident_offset)].decode()
    if hash_type != 2:
        die('%s: CodeDirectory hash type %d is not SHA-256' % (rel(path), hash_type))
    return {'version': version, 'identifier': identifier, 'page_size': 1 << page_shift,
            'executable_limit': limit, 'hash_size': hash_size,
            'cdhash': hashlib.sha256(cd).digest()[:20].hex()}


def codesign_display(path):
    result = subprocess.run(['codesign', '--display', '--verbose=4', str(path)],
                            capture_output=True, text=True)
    if result.returncode:
        die('%s: codesign --display failed\n%s' % (rel(path), result.stderr))
    return result.stderr


def codesign_entitlements(path):
    result = subprocess.run(['codesign', '-d', '--entitlements', ':-', str(path)],
                            capture_output=True)
    if result.returncode or not result.stdout.startswith(b'<?xml'):
        return None
    return plistlib.loads(result.stdout)


# --------------------------------------------------------------------------------------------------
# Source pins: the layout header, the sysctl names, the licences.
# --------------------------------------------------------------------------------------------------
def check_layout(path=LAYOUT):
    data = Path(path).read_bytes()
    got = sha256(data)
    if got != LAYOUT_SHA256:
        die('%s is not the pinned ABI header (sha256 %s != %s); regenerating it for another iPadOS '
            'build also means re-verifying the dylib against that build' % (rel(path), got,
                                                                            LAYOUT_SHA256))
    text = data.decode()
    uuid_match = re.search(r'#define QBT_NATIVE_UUID \{([^}]*)\}', text)
    if not uuid_match:
        die('%s: QBT_NATIVE_UUID is missing' % rel(path))
    uuid_bytes = bytes(int(value, 16) for value in
                       re.findall(r'0x([0-9a-fA-F]{2})', uuid_match.group(1)))
    if uuid_bytes != NATIVE_UUID:
        die('%s: QBT_NATIVE_UUID %s != pinned %s' % (rel(path), uuid_bytes.hex(), NATIVE_UUID.hex()))
    values = {name: int(value, 16) for name, value in
              re.findall(r'^#define QBT_(\w+)\s+(0x[0-9a-fA-F]+)ULL$', text, re.M)}
    missing = [name for name in LAYOUT_MACROS
               if name != 'NATIVE_UUID' and name not in values]
    if missing:
        die('%s: missing macros %s' % (rel(path), ', '.join(missing)))
    for name, expected in LAYOUT_VALUES.items():
        if values[name] != expected:
            die('%s: QBT_%s is %#x, not the pinned %#x' % (rel(path), name, values[name], expected))
    asserts = re.findall(r'_Static_assert\(offsetof\(struct qbt_native_state, (\w+)\) == (\d+),',
                         text)
    if [(name, int(offset)) for name, offset in asserts] != list(LAYOUT_ASSERTS):
        die('%s: the struct ABI asserts changed (%s)' % (rel(path), asserts))
    return summary_layout(text)


def summary_layout(text):
    values = {name: int(value, 16) for name, value in
              re.findall(r'^#define QBT_(\w+)\s+(0x[0-9a-fA-F]+)ULL$', text, re.M)}
    return {'path': rel(LAYOUT), 'sha256': LAYOUT_SHA256, 'uuid': NATIVE_UUID.hex(),
            'descriptor_count': values['DESCRIPTOR_COUNT'], 'state_bytes': values['STATE_BYTES']}


def check_sysctl(bluetool=USERLAND / 'BlueTool.c', skcore=SKCORE):
    """BlueTool looks the three oids up by string; DaguBtSkCore.h owns the same strings."""
    bluetool_text = Path(bluetool).read_text()
    skcore_text = Path(skcore).read_text()
    for sysctl, define in SYSCTLS.items():
        if not re.search(r'#define\s+%s\s+"%s"' % (define, re.escape(sysctl)), skcore_text):
            die('%s: %s is not "%s"' % (rel(skcore), define, sysctl))
        leaf = sysctl.rsplit('.', 1)[1]
        if not re.search(r'#define\s+%s_LEAF\s+"%s"' % (define, re.escape(leaf)), skcore_text):
            die('%s: %s_LEAF is not "%s"' % (rel(skcore), define, leaf))
        count = bluetool_text.count('"%s"' % sysctl)
        if count != 1:
            die('%s: %s appears %d times (want exactly 1)' % (rel(bluetool), sysctl, count))
    stray = sorted(set(re.findall(r'"(kern\.qbt_[a-z_]+)"', bluetool_text)) - set(SYSCTLS))
    if stray:
        die('%s reads %s, which C-1 does not register' % (rel(bluetool), ', '.join(stray)))


def check_sources():
    for name in ('Type0.c', 'BlueTool.c', 'qbt_ios17_layout.h', 'BlueTool.entitlements.plist'):
        if not (USERLAND / name).is_file():
            die('missing source %s' % rel(USERLAND / name))
    type0 = (USERLAND / 'Type0.c').read_text()
    bluetool = (USERLAND / 'BlueTool.c').read_text()
    test = (USERLAND / 'tests/Type0HostTest.c').read_text()
    for text, licence, name in ((type0, 'BSD-3-Clause', 'Type0.c'),
                                (bluetool, 'BSD-2-Clause-Patent', 'BlueTool.c'),
                                (test, 'BSD-2-Clause-Patent', 'tests/Type0HostTest.c')):
        if 'SPDX-License-Identifier: %s' % licence not in text:
            die('%s: the %s SPDX line is gone' % (name, licence))
    for needle, why in (('QBT_NATIVE_UUID', 'the UUID check'), ('QBT_TYPE0_TEST', 'the host test hook'),
                        ('qbt_ios17_layout.h', 'the pinned layout header')):
        if needle not in type0:
            die('Type0.c: %s is gone' % why)
    if 'kern.qbt_firmware' not in bluetool:
        die('BlueTool.c no longer reads kern.qbt_firmware')
    if '#include "../Type0.c"' not in test:
        die('tests/Type0HostTest.c must include ../Type0.c (the source under test)')
    check_layout()
    check_sysctl()
    if not (Path(USERLAND / 'BlueTool.entitlements.plist').read_bytes()
            and plistlib.loads(Path(USERLAND / 'BlueTool.entitlements.plist').read_bytes())
            == BLUETOOL_ENTITLEMENTS):
        die('BlueTool.entitlements.plist is not the pinned %r' % BLUETOOL_ENTITLEMENTS)


# --------------------------------------------------------------------------------------------------
# The stock 21H461 bluetoothd: proof that the pinned layout really belongs to the binary this device
# runs. Optional -- a machine without the mounted OS volume still builds; it just cannot re-derive
# the pins, and says so.
# --------------------------------------------------------------------------------------------------
def stock_candidates(explicit):
    if explicit is not None:
        return [Path(explicit)]
    found = []
    if os.environ.get('UNIXNU_BT_BLUETOOTHD'):
        found.append(Path(os.environ['UNIXNU_BT_BLUETOOTHD']))
    found += sorted(REPO.glob('.cache/firmware/target-volumes/*/usr/sbin/bluetoothd'))
    volumes = Path('/Volumes')
    if volumes.is_dir():
        found += sorted(volumes.glob('*/usr/sbin/bluetoothd'))
    return found


def check_stock(explicit, required):
    """Verify the layout against the real binary; returns a summary or None when unavailable."""
    candidates = [path for path in stock_candidates(explicit) if path.is_file()]
    if explicit is not None and not Path(explicit).is_file():
        die('--bluetoothd %s does not exist' % explicit)
    pinned = [path for path in candidates
              if sha256(Path(path).read_bytes()) == STOCK_BLUETOOTHD_SHA256]
    if not pinned:
        if required or explicit is not None:
            die('no pinned 21H461 bluetoothd among %s; mount the OS image or pass --bluetoothd'
                % (', '.join(rel(path) for path in candidates) or 'no candidates'))
        print('stock: no mounted 21H461 /usr/sbin/bluetoothd (the ABI pins cannot be re-derived '
              'here; pass --bluetoothd after mounting the image)')
        return None
    path = Path(pinned[0])
    info = macho(path)
    if info['bytes'] != STOCK_BLUETOOTHD_BYTES:
        die('%s: %d bytes, not the pinned %d' % (rel(path), info['bytes'], STOCK_BLUETOOTHD_BYTES))
    if (info['cputype'], info['cpusubtype'], info['filetype']) != (CPU_TYPE_ARM64, 0, MH_EXECUTE):
        die('%s is not a pure arm64 (non-PAC) executable' % rel(path))
    if info['uuid'] != NATIVE_UUID:
        die('%s: LC_UUID %s != QBT_NATIVE_UUID %s -- the layout header targets another build'
            % (rel(path), info['uuid'].hex(), NATIVE_UUID.hex()))
    cd = code_directory(signature_blobs(path), path)
    if cd['cdhash'] != STOCK_BLUETOOTHD_CDHASH:
        die('%s: CDHash %s != pinned %s' % (rel(path), cd['cdhash'], STOCK_BLUETOOTHD_CDHASH))
    if cd['page_size'] != PAGE_SIZE:
        die('%s: the stock CodeDirectory uses %d-byte pages, not the %d this script signs with'
            % (rel(path), cd['page_size'], PAGE_SIZE))
    # The descriptor table the publisher walks: slot 209 is opcode 0x203b (advertising-set count)
    # with support bit 0x2480, and every opcode it requires is present with an in-range bitmap bit.
    offset = vm_to_offset(info, STOCK_DESCRIPTOR_TABLE)
    if offset is None:
        die('%s: QBT_DESCRIPTORS %#x is zero-fill, not the descriptor table'
            % (rel(path), STOCK_DESCRIPTOR_TABLE))
    table = info['data'][offset:offset + STOCK_DESCRIPTOR_COUNT * STOCK_DESCRIPTOR_ENTRY]
    if len(table) != STOCK_DESCRIPTOR_COUNT * STOCK_DESCRIPTOR_ENTRY:
        die('%s: the descriptor table runs past the file' % rel(path))
    slot = STOCK_ADV_SETS_SLOT * STOCK_DESCRIPTOR_ENTRY
    opcode = struct.unpack_from('<H', table, slot + 2)[0]
    bit = struct.unpack_from('<H', table, slot + 4)[0]
    if (opcode, bit) != (0x203b, STOCK_ADV_SETS_BIT):
        die('%s: descriptor slot %d is %#x/%#x, not the pinned 0x203b/%#x'
            % (rel(path), STOCK_ADV_SETS_SLOT, opcode, bit, STOCK_ADV_SETS_BIT))
    for wanted in STOCK_REQUIRED_OPCODES:
        for index in range(STOCK_DESCRIPTOR_COUNT):
            entry = index * STOCK_DESCRIPTOR_ENTRY
            if struct.unpack_from('<H', table, entry + 2)[0] != wanted:
                continue
            support = struct.unpack_from('<H', table, entry + 4)[0]
            if support >> 8 >= LAYOUT_VALUES['SUPPORT_BYTES'] or not support & 0xFF:
                die('%s: opcode %#x has support bit %#x outside the %d-byte bitmap'
                    % (rel(path), wanted, support, LAYOUT_VALUES['SUPPORT_BYTES']))
            break
        else:
            die('%s: opcode %#x is not in the 0x%x-entry descriptor table'
                % (rel(path), wanted, STOCK_DESCRIPTOR_COUNT))
    return {'path': rel(path), 'sha256': STOCK_BLUETOOTHD_SHA256, 'cdhash': cd['cdhash'],
            'bytes': info['bytes'], 'uuid': info['uuid'].hex(),
            'descriptor_slot_209': [hex(opcode), hex(bit)], 'opcodes_checked':
                len(STOCK_REQUIRED_OPCODES), 'page_size': cd['page_size']}


# --------------------------------------------------------------------------------------------------
# The patched bluetoothd: the stock 21H461 daemon has two hard gates the dylib cannot pass on its own
# -- a kern.hv_vmm_present early-out (board.toml sets vmm-present=1) and no LC_LOAD_DYLIB for
# /usr/lib/QcaBTType0.dylib -- plus the vendor-routing, volatile-root-key and H4-shutdown fixes the
# audited j716f patcher makes around them. This script runs that patcher and then proves, from the
# bytes, that the result is the image the addon ships.
# --------------------------------------------------------------------------------------------------
def reference_patcher():
    """The j716f reference patcher: the audited implementation of every 21H461 bluetoothd fix."""
    directory = Path(REFERENCE_SCRIPTS)
    if not directory.is_dir():
        die('missing the j716f reference scripts %s; they live in the refs checkout beside this one '
            '(or point UNIXNU_BT_REFERENCE at that directory)' % directory)
    patcher = directory / REFERENCE_PATCHER
    if not patcher.is_file():
        die('%s is missing from the reference scripts' % patcher)
    return patcher


def patch_bluetoothd(stock_path, destination):
    """Run the reference patcher and return its report for the image it wrote."""
    destination = Path(destination)
    if destination.exists():
        destination.unlink()
    run([sys.executable, reference_patcher(), stock_path, '--output', destination])
    report_path = destination.with_suffix(destination.suffix + '.json')
    if not report_path.is_file():
        die('the reference patcher wrote no report beside %s' % rel(destination))
    report = json.loads(report_path.read_text())
    data = destination.read_bytes()
    if report.get('input_sha256') != STOCK_BLUETOOTHD_SHA256:
        die('%s: the patcher was handed %r, not the pinned stock image'
            % (rel(destination), report.get('input_sha256')))
    if report.get('output_sha256') != sha256(data):
        die('%s: the report says sha256 %r, the file is %s'
            % (rel(destination), report.get('output_sha256'), sha256(data)))
    if not report.get('adapter_ready') or report['entries'].get('library') != NATIVE_DYLIB:
        die('%s: the patcher stopped before the capability adapter' % rel(destination))
    if len(report.get('patches') or ()) != PATCHED_BLUETOOTHD_PATCHES:
        die('%s: %d patches, not the pinned %d; the reference under refs/ changed'
            % (rel(destination), len(report.get('patches') or ()), PATCHED_BLUETOOTHD_PATCHES))
    destination.chmod(0o755)
    return report


def check_signature_kept(stock_path, patched_path):
    """Every signature blob but the CodeDirectory must be byte-identical to the stock image.

    resign_adhoc() rewrites the 4 KiB page hashes only, so the requirements blob, the XML
    entitlements and the DER entitlements survive untouched -- that is what keeps the patched
    daemon's com.apple.BTServer.* / platform-application rights alive under AMFI.
    """
    stock = signature_blobs(stock_path)
    patched = signature_blobs(patched_path)
    for slot, label in ((CS_SLOT_ENTITLEMENTS, 'XML entitlements'),
                        (CS_SLOT_DER_ENTITLEMENTS, 'DER entitlements')):
        if slot not in stock:
            die('%s: carries no %s to preserve' % (rel(stock_path), label))
    for kind, blob in sorted(stock.items()):
        if kind == CS_SLOT_CODE_DIRECTORY:
            continue
        if patched.get(kind) != blob:
            die('%s: signature blob %#x is not the stock one (entitlements or requirements changed)'
                % (rel(patched_path), kind))
    extra = sorted(kind for kind in patched if kind not in stock)
    if extra:
        die('%s: the patcher added signature blobs %s' % (rel(patched_path), extra))
    wanted = codesign_entitlements(stock_path)
    got = codesign_entitlements(patched_path)
    if wanted is None or got != wanted:
        die('%s: the entitlements are not the stock ones' % rel(patched_path))
    return {'blobs': len(stock) - 1, 'entitlements': len(wanted)}


def gate_bluetoothd(path):
    """The patched daemon: same size, non-PAC arm64 execute, loads the dylib, 4 KiB pages, pinned hash."""
    info = macho(path)
    if (info['cputype'], info['cpusubtype'], info['filetype']) != (CPU_TYPE_ARM64, 0, MH_EXECUTE):
        die('%s: not a pure arm64 (non-PAC) executable' % rel(path))
    if info['bytes'] != STOCK_BLUETOOTHD_BYTES:
        die('%s: %d bytes, not the pinned %d -- the patch is in place, the file must not grow'
            % (rel(path), info['bytes'], STOCK_BLUETOOTHD_BYTES))
    if NATIVE_DYLIB not in info['dylibs']:
        die('%s: LC_LOAD_DYLIB %s is missing; the capability adapter could never load'
            % (rel(path), NATIVE_DYLIB))
    listing = run(['xcrun', 'otool', '-L', str(path)]).stdout
    if NATIVE_DYLIB not in listing:
        die('%s: otool -L does not list %s' % (rel(path), NATIVE_DYLIB))
    cd = code_directory(signature_blobs(path), path)
    if cd['page_size'] != PAGE_SIZE:
        die('%s: CodeDirectory pages are %d bytes, not the %d the stock image uses'
            % (rel(path), cd['page_size'], PAGE_SIZE))
    if cd['identifier'] != IDENT_BLUETOOTHD:
        die('%s: identifier %r is not %r' % (rel(path), cd['identifier'], IDENT_BLUETOOTHD))
    if cd['cdhash'] == STOCK_BLUETOOTHD_CDHASH:
        die('%s: still the stock CDHash; the capability adapter is not in this file' % rel(path))
    if cd['cdhash'] != PATCHED_BLUETOOTHD_CDHASH:
        die('%s: CDHash %s is not the pinned patched image %s; re-audit refs/ and bump the pin'
            % (rel(path), cd['cdhash'], PATCHED_BLUETOOTHD_CDHASH))
    return info, cd, listing


def measure_bluetoothd(stock_path, path, report):
    """Verify the patched daemon and collect every number the addon and the trust module need."""
    _info, cd, listing = gate_bluetoothd(path)
    data = Path(path).read_bytes()
    if sha256(data) != PATCHED_BLUETOOTHD_SHA256:
        die('%s: sha256 %s is not the pinned patched image %s; re-audit refs/ and bump the pin'
            % (rel(path), sha256(data), PATCHED_BLUETOOTHD_SHA256))
    run(['codesign', '--verify', '--strict', str(path)])
    display = codesign_display(path)
    match = re.search(r'^CDHash=([0-9a-f]{40})$', display, re.M)
    if not match or match.group(1) != cd['cdhash']:
        die('%s: codesign printed no CDHash matching %s\n%s' % (rel(path), cd['cdhash'], display))
    if len(bytes.fromhex(cd['cdhash'])) != 20:
        die('%s: the CDHash is not the 20-byte truncation of the CodeDirectory hash' % rel(path))
    kept = check_signature_kept(stock_path, path)
    if kept['entitlements'] != PATCHED_BLUETOOTHD_ENTITLEMENTS:
        die('%s: %d entitlement keys, not the pinned %d'
            % (rel(path), kept['entitlements'], PATCHED_BLUETOOTHD_ENTITLEMENTS))
    return {'path': rel(path), 'sha256': sha256(data), 'bytes': len(data),
            'cdhash': cd['cdhash'], 'identifier': cd['identifier'],
            'page_size': cd['page_size'], 'executable_limit': cd['executable_limit'],
            'patches': len(report['patches']),
            'cave': [report['cave_used'], report['cave_capacity']],
            'library': NATIVE_DYLIB, 'entitlements': kept['entitlements'],
            'signature_blobs': kept['blobs'], 'codesign': display,
            'otool_L': listing.strip()}


# --------------------------------------------------------------------------------------------------
# Build and sign.
# --------------------------------------------------------------------------------------------------
def sdk():
    result = subprocess.run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'],
                            capture_output=True, text=True)
    path = Path(result.stdout.strip())
    if result.returncode or not path.is_dir():
        die('no iphoneos SDK: xcrun --sdk iphoneos --show-sdk-path failed (this script needs Xcode)')
    return path


def target_flags(sdk_path):
    return ['-arch', 'arm64', '-miphoneos-version-min=' + TARGET_MINIMUM_OS,
            '-isysroot', str(sdk_path)]


def compile_type0(path, sdk_path):
    # Silent ld warning on purpose: the constructor *is* the product, and the __init_offsets gate
    # in gate_type0() counts it, so suppressing the note does not hide its loss.
    run(['xcrun', '--sdk', 'iphoneos', 'clang', *target_flags(sdk_path),
         '-dynamiclib', '-install_name', NATIVE_DYLIB,
         '-O2', '-Wall', '-Wextra', '-Werror', '-fvisibility=hidden',
         '-fstack-protector-strong', '-Wl,-no_warn_inits',
         '-I', str(USERLAND), str(USERLAND / 'Type0.c'), '-o', str(path)])


def compile_bluetool(path, sdk_path):
    run(['xcrun', '--sdk', 'iphoneos', 'clang', *target_flags(sdk_path),
         '-O2', '-Wall', '-Wextra', '-Werror', '-fblocks', '-fstack-protector-strong',
         str(USERLAND / 'BlueTool.c'), '-o', str(path)])


def sign(binary, identifier, entitlements=None):
    command = ['codesign', '--force', '--sign', '-', '--pagesize', str(PAGE_SIZE),
               '--identifier', identifier]
    if entitlements is not None:
        command += ['--entitlements', str(entitlements)]
    command.append(str(binary))
    run(command)
    run(['codesign', '--verify', '--strict', str(binary)])
    return code_directory(signature_blobs(binary), binary)


def measure(path, identifier, entitlements=None):
    """Sign, verify, and collect every number the addon and the trust module need."""
    info = sign(path, identifier, entitlements)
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
    page_line = re.search(r'^Page size=(\d+)$', display, re.M)
    if page_line and int(page_line.group(1)) != PAGE_SIZE:
        die('%s: codesign reports page size %s' % (rel(path), page_line.group(1)))
    got_entitlements = codesign_entitlements(path)
    if entitlements is None:
        if got_entitlements is not None:
            die('%s: carries entitlements that were not asked for' % rel(path))
        blobs = signature_blobs(path)
    else:
        if got_entitlements != plistlib.loads(Path(entitlements).read_bytes()):
            die('%s: entitlements %r != %r' % (rel(path), got_entitlements,
                                               plistlib.loads(Path(entitlements).read_bytes())))
        blobs = signature_blobs(path)
        if CS_SLOT_DER_ENTITLEMENTS not in blobs:
            die('%s: the signature carries no DER entitlements' % rel(path))
    data = Path(path).read_bytes()
    return {'path': rel(path), 'sha256': sha256(data), 'bytes': len(data),
            'cdhash': info['cdhash'], 'identifier': info['identifier'],
            'page_size': info['page_size'], 'executable_limit': info['executable_limit'],
            'has_der_entitlements': CS_SLOT_DER_ENTITLEMENTS in blobs,
            'has_entitlements': CS_SLOT_ENTITLEMENTS in blobs,
            'codesign': display, 'file': run(['file', str(path)]).stdout.strip(),
            'otool_L': run(['xcrun', 'otool', '-L', str(path)]).stdout.strip()}


def init_offsets(info):
    """The dyld initializer table: one 4-byte offset per constructor (0 means none)."""
    return [(key, size) for key, size in info['sections'].items() if key[1] == '__init_offsets']


def gate_common(info, path, filetype):
    if (info['cputype'], info['cpusubtype'], info['filetype']) != (CPU_TYPE_ARM64, 0, filetype):
        die('%s: cputype %#x subtype %#x filetype %d is not a pure arm64 (non-PAC) %s'
            % (rel(path), info['cputype'], info['cpusubtype'], info['filetype'],
               'executable' if filetype == MH_EXECUTE else 'dylib'))
    if info['platform'] != PLC_IOS:
        die('%s: LC_BUILD_VERSION platform %r is not iOS' % (rel(path), info['platform']))
    if not info['minos'].startswith(TARGET_MINIMUM_OS + '.'):
        die('%s: minimum OS %s is not %s' % (rel(path), info['minos'], TARGET_MINIMUM_OS))
    if info['dylibs'] != ['/usr/lib/libSystem.B.dylib']:
        die('%s: links %s; both products may link libSystem only'
            % (rel(path), ', '.join(info['dylibs'])))
    data = info['data']
    if b'@rpath' in data[:0x2000]:
        die('%s: carries an rpath; both products install at one absolute path' % rel(path))


def gate_type0(path):
    info = macho(path)
    gate_common(info, path, MH_DYLIB)
    if info['id_dylib'] != '/usr/lib/QcaBTType0.dylib':
        die('%s: install name %r is not /usr/lib/QcaBTType0.dylib' % (rel(path), info['id_dylib']))
    offsets = init_offsets(info)
    if len(offsets) != 1 or offsets[0][1] != 4:
        die('%s: expected exactly one initializer (a 4-byte __init_offsets), found %s'
            % (rel(path), offsets))
    listing = run(['xcrun', 'nm', '-m', str(path)]).stdout
    if not re.search(r'non-external _initialize$', listing, re.M):
        die('%s: the constructor symbol _initialize is gone' % rel(path))
    if NATIVE_UUID not in info['data']:
        die('%s: the pinned bluetoothd UUID is not embedded (it must be QBT_NATIVE_UUID)'
            % rel(path))
    return info


def gate_bluetool(path):
    info = macho(path)
    gate_common(info, path, MH_EXECUTE)
    if init_offsets(info):
        die('%s: carries an initializer; the adapter only has main()' % rel(path))
    data = info['data']
    for sysctl in SYSCTLS:
        if data.count(sysctl.encode()) != 1:
            die('%s: %s is not in the executable exactly once' % (rel(path), sysctl))
    return info


# --------------------------------------------------------------------------------------------------
# Host test: the ported suite drives the dylib's publication logic through package/Bluetooth/
# userland/Type0.c on this machine, with ASan/UBSan, first against a synthetic descriptor table and
# then -- when the 21H461 image is mounted -- against the real 265-entry one.
# --------------------------------------------------------------------------------------------------
def host_test(work, descriptor_table=None):
    work.mkdir(parents=True, exist_ok=True)
    binary = work / 'Type0HostTest'
    run(['xcrun', 'clang', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
         '-I', str(USERLAND), str(USERLAND / 'tests/Type0HostTest.c'), '-o', str(binary)])
    cases = {}
    for label, argument in (('synthetic', []),
                            ('21H461', [str(descriptor_table)] if descriptor_table else None)):
        if argument is None:
            continue
        result = run([str(binary), *argument])
        match = re.search(r': (\d+) cases passed', result.stdout)
        if not match:
            die('host test printed no case count:\n%s' % result.stdout)
        if int(match.group(1)) < HOST_TEST_MINIMUM_CASES:
            die('host test reported %s cases, below the %d the ported suite carries'
                % (match.group(1), HOST_TEST_MINIMUM_CASES))
        cases[label] = int(match.group(1))
    return cases


def dump_descriptor_table(stock_path, destination):
    info = macho(stock_path)
    offset = vm_to_offset(info, STOCK_DESCRIPTOR_TABLE)
    if offset is None:
        die('%s: the descriptor table is not in the file' % rel(stock_path))
    size = STOCK_DESCRIPTOR_COUNT * STOCK_DESCRIPTOR_ENTRY
    destination.write_bytes(info['data'][offset:offset + size])
    return destination


# --------------------------------------------------------------------------------------------------
# The addon.
# --------------------------------------------------------------------------------------------------
def addon_module():
    path = UNIXNU / 'scripts/addon-add-dir.py'
    if not path.is_file():
        die('missing %s (set UNIXNU or keep the official checkout next to this one)' % path)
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
    die('no base addon in %s (%s); build the GPU/audio addon first, or pass --base-addon'
        % (rel(PLUGIN), ', '.join(BASE_PREFERENCE)))


def default_addon_path(base):
    stem = base.stem[:-len('-addon')] if base.stem.endswith('-addon') else base.stem
    return base.with_name(stem + '-bt-addon' + base.suffix)


def staged_entries(stage, products):
    """The addon entries for the artifacts this run produced: three, two when no image is mounted."""
    entries = []
    for name, artifact in ADDON_ENTRIES:
        if artifact not in products:
            continue
        path = Path(stage) / artifact
        if not path.is_file():
            die('missing staged artifact %s' % rel(path))
        entries.append((name, ADDON_MODES[name], path.read_bytes()))
    return entries


def merge_addon(base, output, entries):
    module = addon_module()
    if not base.is_file():
        die('base addon %s is missing' % rel(base))
    archive = module.read(base)
    before = {name: (mode, body) for name, mode, body in archive}
    for name, mode, body in entries:
        archive = [item for item in archive if item[0] != name] + [(name, mode, body)]
    output.parent.mkdir(parents=True, exist_ok=True)
    module.write(output, archive)
    verify_addon(output, base, entries)
    after = {name: (mode, body) for name, mode, body in module.read(output)}
    for name, _mode, _body in entries:
        before.pop(name, None)
        after.pop(name, None)
    if after != before:
        die('%s: rebuilding changed entries that are not ours' % rel(output))
    return output


def verify_addon(path, base, entries):
    module = addon_module()
    if not Path(path).is_file():
        die('missing addon %s' % rel(path))
    files = module.read(path)
    archive = {name: (mode, body) for name, mode, body in files}
    wanted = {name: (mode, body) for name, mode, body in entries}
    for name in (name for name, _mode, _body in entries):
        if name not in archive:
            die('%s: missing entry %s' % (rel(path), name))
        mode, body = archive[name]
        if mode != wanted[name][0] or body != wanted[name][1]:
            die('%s: entry %s is not the staged file (mode %o vs %o)'
                % (rel(path), name, mode, wanted[name][0]))
    extra = sorted(name for name in archive if name.startswith(('bt-lib/', 'bt-bin/'))
                   and name not in wanted)
    if extra:
        die('%s: the overlay carries %s; bt-lib/ and bt-bin/ hold only the shipped products'
            % (rel(path), extra))
    if base is not None:
        base_archive = {name: (mode, body) for name, mode, body in module.read(base)}
        for name in wanted:
            base_archive.pop(name, None)
            archive.pop(name, None)
        if archive != base_archive:
            die('%s: entries other than bt-lib/ and bt-bin/ differ from %s' % (rel(path), rel(base)))
    return {name: {'bytes': len(wanted[name][1]), 'sha256': sha256(wanted[name][1]),
                   'mode': wanted[name][0]} for name in wanted}


# --------------------------------------------------------------------------------------------------
# Modes.
# --------------------------------------------------------------------------------------------------
def build_products(stage, sdk_path, stock=None):
    stage.mkdir(parents=True, exist_ok=True)
    type0 = stage / 'QcaBTType0.dylib'
    bluetool = stage / 'BlueTool'
    compile_type0(type0, sdk_path)
    compile_bluetool(bluetool, sdk_path)
    type0.chmod(0o755)
    bluetool.chmod(0o755)
    entitlements = stage / 'BlueTool.entitlements.plist'
    entitlements.write_bytes((USERLAND / 'BlueTool.entitlements.plist').read_bytes())
    products = {'QcaBTType0.dylib': measure(type0, IDENT_TYPE0),
                'BlueTool': measure(bluetool, IDENT_BLUETOOL, entitlements)}
    gate_type0(type0)
    gate_bluetool(bluetool)
    if stock is not None:
        source = REPO / stock['path']
        bluetoothd = stage / 'bluetoothd'
        report = patch_bluetoothd(source, bluetoothd)
        products['bluetoothd'] = measure_bluetoothd(source, bluetoothd, report)
    # Copy each product next to the addon-facing directory, and drop anything stale: bt-bin holds
    # the patched daemon *and* BlueTool, so the sweep is per directory, not per product.
    directories = {}
    for name, artifact in ADDON_ENTRIES:
        if artifact in products:
            directories.setdefault(Path(name).parent, set()).add(artifact)
    for directory_name, artifacts in directories.items():
        directory = stage / directory_name
        directory.mkdir(parents=True, exist_ok=True)
        for stale in sorted(directory.iterdir()):
            if stale.name not in artifacts:
                if stale.is_dir():
                    shutil.rmtree(stale)
                else:
                    stale.unlink()
        for artifact in sorted(artifacts):
            shutil.copyfile(stage / artifact, directory / artifact)
            (directory / artifact).chmod(PRODUCT_MODES[artifact])
            if (directory / artifact).read_bytes() != (stage / artifact).read_bytes():
                die('staged copy %s differs from %s'
                    % (rel(directory / artifact), rel(stage / artifact)))
    return products, entitlements


def write_meta(stage, meta):
    (stage / 'meta.json').write_text(json.dumps(meta, indent=2) + '\n')


def build(args):
    check_sources()
    stock = check_stock(args.bluetoothd, args.require_stock)
    sdk_path = sdk()
    stage = args.stage
    products, _entitlements = build_products(stage, sdk_path, stock)
    if stock is not None and 'bluetoothd' not in products:
        die('the patched bluetoothd was not staged although %s is mounted' % stock['path'])
    work = stage / 'host-test'
    work.mkdir(parents=True, exist_ok=True)
    table = dump_descriptor_table(stock['path'], work / 'descriptors-21H461.bin') \
        if stock else None
    cases = host_test(work, table)
    meta = {'target': 'arm64-apple-ios17.0', 'minimum_os': TARGET_MINIMUM_OS,
            'page_size': PAGE_SIZE, 'layout': check_layout(), 'stock_bluetoothd': stock,
            'sysctls': {sysctl: define for sysctl, define in SYSCTLS.items()},
            'host_test': cases, 'artifacts': products, 'addon': None,
            'trust': {'cdhash': {name: values['cdhash'] for name, values in products.items()},
                      'argument': trust_argument(products)}}
    if not args.no_addon:
        base = pick_base(args.base_addon)
        output = args.addon or default_addon_path(base)
        if output.resolve() == Path(base).resolve():
            die('refusing to overwrite the base addon %s; pick another --addon' % rel(base))
        entries = staged_entries(stage, products)
        merge_addon(base, output, entries)
        meta['addon'] = {'path': rel(output), 'base': rel(base),
                         'total': len(addon_module().read(output)),
                         'entries': verify_addon(output, base, entries)}
    write_meta(stage, meta)
    print_summary(meta)
    return meta


def cdhash_list(artifacts):
    """The CDHashes as build-boot.sh wants them: whitespace separated, one per shipped entry."""
    return ' '.join(artifacts[artifact]['cdhash'] for _name, artifact in ADDON_ENTRIES
                    if artifact in artifacts)


def trust_argument(artifacts):
    return 'GPU_EXTRA_CDHASH=%s' % cdhash_list(artifacts)


def print_summary(meta):
    print('layout:  %s (%s), stock bluetoothd %s'
          % (meta['layout']['path'], meta['layout']['uuid'],
             'verified ' + meta['stock_bluetoothd']['cdhash'] if meta['stock_bluetoothd']
             else 'not mounted -- pins not re-derived'))
    for _name, name in ADDON_ENTRIES:
        values = meta['artifacts'].get(name)
        if values is None:
            continue
        print('%-16s %7d bytes  sha256 %s  cdhash %s  page %d  %s'
              % (name, values['bytes'], values['sha256'], values['cdhash'],
                 values['page_size'], values['identifier']))
    if 'bluetoothd' in meta['artifacts']:
        values = meta['artifacts']['bluetoothd']
        print('patch:   %d patches, cave %d/%d B, %d entitlements kept, loads %s'
              % (values['patches'], values['cave'][0], values['cave'][1],
                 values['entitlements'], values['library']))
    else:
        print('patched: skipped -- no mounted 21H461 /usr/sbin/bluetoothd, so the addon carries the '
              'two compiled products only')
    print('host test: %s' % ', '.join('%s %d cases' % (label, count)
                                      for label, count in sorted(meta['host_test'].items())))
    print('trust:   %s' % meta['trust']['argument'])
    if meta['addon']:
        print('addon:   %s (base %s, %d entries; ours: %s)'
              % (meta['addon']['path'], meta['addon']['base'], meta['addon']['total'],
                 ', '.join(meta['addon']['entries'])))
        command = ("MAKEFLAGS='BUILD_DSYM=0' GPU_ADDON=%s GPU_EXTRA_CDHASH='%s' "
                   "_work/tools/build/build-boot.sh kernel-boot"
                   % (meta['addon']['path'], cdhash_list(meta['artifacts'])))
        print('next:    ' + command)
    else:
        print('next:    merge with\n           python3 %s %s OUT.bin bt-lib %s/bt-lib bt-bin %s/bt-bin'
              % (rel(UNIXNU / 'scripts/addon-add-dir.py'),
                 rel(pick_base(None)), rel(STAGE), rel(STAGE)))
    print('note:    the bt-* entries keep constraintCategory 0 (no GPU_TC_CATEGORY); the mount side is '
          'patches/xnu/dagu-bt-addon-mount.patch')


def verify_stage(stage, expected=None):
    """Re-derive every number from the staged files; compare against meta.json when given."""
    stage = Path(stage)
    if not stage.is_dir():
        die('missing stage %s; run the script without --check first' % rel(stage))
    names = [('QcaBTType0.dylib', IDENT_TYPE0), ('BlueTool', IDENT_BLUETOOL)]
    if expected is not None:
        patched = 'bluetoothd' in expected
    else:
        patched = (stage / 'bluetoothd').is_file()
    if patched:
        names.append(('bluetoothd', IDENT_BLUETOOTHD))
    products = {}
    for name, identifier in names:
        path = stage / name
        if not path.is_file():
            die('missing %s; run the script without --check first' % rel(path))
        info = code_directory(signature_blobs(path), path)
        data = path.read_bytes()
        products[name] = {'path': rel(path), 'sha256': sha256(data), 'bytes': len(data),
                          'cdhash': info['cdhash'], 'identifier': info['identifier'],
                          'page_size': info['page_size']}
        if info['identifier'] != identifier:
            die('%s: identifier %r != %r' % (rel(path), info['identifier'], identifier))
        if info['page_size'] != PAGE_SIZE:
            die('%s: page size %d != %d' % (rel(path), info['page_size'], PAGE_SIZE))
        if expected is not None:
            want = expected.get(name)
            if want is None:
                die('meta.json has no %s entry' % name)
            for key in ('sha256', 'bytes', 'cdhash', 'identifier', 'page_size'):
                if want.get(key) != products[name][key]:
                    die('%s: %s is %r, meta.json says %r (was the file rebuilt?)'
                        % (rel(path), key, products[name][key], want.get(key)))
    gate_type0(stage / 'QcaBTType0.dylib')
    gate_bluetool(stage / 'BlueTool')
    if patched:
        gate_bluetoothd(stage / 'bluetoothd')
    for name, _identifier in names:
        run(['codesign', '--verify', '--strict', str(stage / name)])
    for name, artifact in ADDON_ENTRIES:
        staged = stage / name
        if staged.is_file():
            if staged.read_bytes() != (stage / artifact).read_bytes():
                die('%s differs from %s' % (rel(staged), rel(stage / artifact)))
    return products


def check(args):
    stage = Path(args.stage)
    meta_path = stage / 'meta.json'
    if not meta_path.is_file():
        die('missing %s; run the script without --check first' % rel(meta_path))
    meta = json.loads(meta_path.read_text())
    check_sources()
    products = verify_stage(stage, meta['artifacts'])
    if 'bluetoothd' in products:
        stock = check_stock(args.bluetoothd, False)
        if stock is not None:
            check_signature_kept(REPO / stock['path'], stage / 'bluetoothd')
            print('check:   bluetoothd keeps the stock entitlements of %s' % stock['path'])
    base = meta['addon']['base'] if meta.get('addon') else None
    if meta.get('addon'):
        output = REPO / meta['addon']['path']
        if not output.is_file():
            die('missing %s; re-run with --addon-only' % meta['addon']['path'])
        entries = verify_addon(output, REPO / base if base else None, staged_entries(stage, products))
        print('check:   %s entries match the staged binaries, base %s'
              % (meta['addon']['path'], base))
    print('check:   %s match meta.json' % ', '.join(rel(stage / name) for name in products))
    for name in products:
        print('check:   %-16s %7d bytes  cdhash %s  sha256 %s'
              % (name, products[name]['bytes'], products[name]['cdhash'],
                 products[name]['sha256']))
    print('check:   layout %s pinned, sysctls match %s'
          % (meta['layout']['sha256'][:16], rel(SKCORE)))
    return products


def addon_only(args):
    stage = Path(args.stage)
    merged = verify_stage(stage)
    check_sources()
    base = pick_base(args.base_addon)
    output = args.addon or default_addon_path(base)
    entries = staged_entries(stage, merged)
    merge_addon(base, output, entries)
    meta_path = stage / 'meta.json'
    if meta_path.is_file():
        meta = json.loads(meta_path.read_text())
    else:
        meta = {'artifacts': merged}
    meta['addon'] = {'path': rel(output), 'base': rel(base),
                     'total': len(addon_module().read(output)),
                     'entries': verify_addon(output, base, entries)}
    meta.setdefault('trust', {})['argument'] = trust_argument(merged)
    write_meta(stage, meta)
    print('addon:   %s (base %s)' % (rel(output), rel(base)))
    print('trust:   %s' % meta['trust']['argument'])
    return meta


def self_test(args):
    """Host test: the pins hold, every product builds or patches and signs, the archive round-trips,
    and the
    gates refuse what they are supposed to refuse."""
    checks = 0

    def check(condition, message):
        nonlocal checks
        checks += 1
        if not condition:
            die('self-test FAILED (%d checks): %s' % (checks, message))

    check_sources()
    check_layout()
    check_sysctl()
    base = pick_base(args.base_addon)
    sdk_path = sdk()
    stock = check_stock(args.bluetoothd, False)
    with tempfile.TemporaryDirectory(prefix='dagu-bt-self-') as directory:
        work = Path(directory)
        first, _entitlements = build_products(work / 'one', sdk_path, stock)
        second, _ = build_products(work / 'two', sdk_path, stock)

        # 1. Deterministic: same sources, same SDK, same signature -> same bytes and CDHash.
        for name, artifact in ADDON_ENTRIES:
            if artifact not in first:
                continue
            check((work / 'one' / artifact).read_bytes() == (work / 'two' / artifact).read_bytes(),
                  '%s is not reproducible' % artifact)
            check(first[artifact]['cdhash'] == second[artifact]['cdhash'],
                  '%s CDHash moved between builds' % artifact)
            check(len(first[artifact]['cdhash']) == 40, '%s CDHash is not 20 bytes' % artifact)
        check(first['QcaBTType0.dylib']['page_size'] == PAGE_SIZE, 'dylib page size')
        check(set(first['BlueTool']) and first['BlueTool']['has_der_entitlements'],
              'BlueTool carries no DER entitlements')
        check(not first['QcaBTType0.dylib']['has_entitlements'], 'the dylib carries entitlements')
        if 'bluetoothd' in first:
            patched = first['bluetoothd']
            check(patched['bytes'] == STOCK_BLUETOOTHD_BYTES, 'patched bluetoothd grew')
            check(patched['page_size'] == PAGE_SIZE, 'patched bluetoothd page size')
            check(patched['identifier'] == IDENT_BLUETOOTHD, 'patched bluetoothd identity')
            check(patched['library'] == NATIVE_DYLIB and NATIVE_DYLIB in patched['otool_L'],
                  'patched bluetoothd does not load the dylib')
            check(patched['entitlements'] == PATCHED_BLUETOOTHD_ENTITLEMENTS,
                  'patched bluetoothd lost entitlements')
            check((work / 'one' / 'bt-bin' / 'bluetoothd').stat().st_mode & 0o777 == 0o755,
                  'bt-bin/bluetoothd is not 0755')
        # 2. The Mach-O gates: the constructor is there, and the adapter has none.
        type0 = macho(work / 'one' / 'QcaBTType0.dylib')
        check(len(init_offsets(type0)) == 1 and init_offsets(type0)[0][1] == 4,
              'dylib initializer section')
        check(NATIVE_UUID in type0['data'], 'pinned UUID embedded')
        bluetool = macho(work / 'one' / 'BlueTool')
        check(not init_offsets(bluetool), 'adapter initializer section')

        # 3. Host test: synthetic table, and the real one when the image is mounted.
        table = None
        if stock:
            table = dump_descriptor_table(REPO / stock['path'], work / 'descriptors-21H461.bin')
            check(table.stat().st_size == STOCK_DESCRIPTOR_COUNT * STOCK_DESCRIPTOR_ENTRY,
                  'real descriptor table size')
        cases = host_test(work / 'host', table)
        check(cases['synthetic'] >= HOST_TEST_MINIMUM_CASES, 'synthetic host test cases')
        check(not table or cases.get('21H461', 0) >= HOST_TEST_MINIMUM_CASES,
              '21H461 host test cases')

        # 4. The addon round-trips, keeps every other entry, and is reproducible.
        entries = staged_entries(work / 'one', first)
        addon = work / 'addon.bin'
        merge_addon(base, addon, entries)
        verify_addon(addon, base, entries)
        again = work / 'addon2.bin'
        merge_addon(base, again, entries)
        check(addon.read_bytes() == again.read_bytes(), 'second merge is byte-identical')
        for name, mode, _body in entries:
            check(mode == 0o755, '%s is not 0755' % name)
        hashes = trust_argument(first).split('=', 1)[1].split()
        check(len(hashes) == len(entries) and all(len(value) == 40 for value in hashes),
              'GPU_EXTRA_CDHASH does not carry one 20-byte hash per entry')
        module = addon_module()
        base_entries = {name: (mode, body) for name, mode, body in module.read(base)}
        merged = {name: (mode, body) for name, mode, body in module.read(addon)}
        for name in ADDON_ENTRIES:
            base_entries.pop(name[0], None)
            merged.pop(name[0], None)
        check(merged == base_entries, 'other addon entries untouched')

        # 5. --check refuses a tampered artifact.
        broken = work / 'broken'
        shutil.copytree(work / 'one', broken)
        data = bytearray((broken / 'QcaBTType0.dylib').read_bytes())
        data[len(data) // 2] ^= 0xFF
        (broken / 'QcaBTType0.dylib').write_bytes(bytes(data))
        failed = False
        try:
            verify_stage(broken)
        except SystemExit:
            failed = True
        check(failed, '--check accepts a tampered dylib')

        # 6. The layout pin refuses an edited header (a pinned address moved by eight bytes).
        edited = work / 'qbt_ios17_layout.h'
        edited.write_bytes(LAYOUT.read_bytes().replace(
            b'#define QBT_STATE 0x100947f00ULL', b'#define QBT_STATE 0x100947f08ULL'))
        failed = False
        try:
            check_layout(edited)
        except SystemExit:
            failed = True
        check(failed, 'a moved QBT_STATE is accepted')

        # 7. The sysctl gate refuses a renamed oid on either side of the contract.
        bluetool_copy = work / 'BlueTool.c'
        bluetool_copy.write_text((USERLAND / 'BlueTool.c').read_text().replace(
            'kern.qbt_power_on', 'kern.qbt_poweron'))
        failed = False
        try:
            check_sysctl(bluetool_copy)
        except SystemExit:
            failed = True
        check(failed, 'a renamed sysctl in BlueTool.c is accepted')
        skcore_copy = work / 'DaguBtSkCore.h'
        renamed = re.sub(r'(#define\s+DAGU_BT_SK_SYSCTL_BOOT\s+)"kern\.qbt_boot"',
                         r'\1"kern.qbt_bootstate"', SKCORE.read_text())
        if renamed == SKCORE.read_text():
            die('self-test: could not rename DAGU_BT_SK_SYSCTL_BOOT for the negative case')
        skcore_copy.write_text(renamed)
        failed = False
        try:
            check_sysctl(USERLAND / 'BlueTool.c', skcore_copy)
        except SystemExit:
            failed = True
        check(failed, 'a renamed sysctl in DaguBtSkCore.h is accepted')

        # 8. The addon gate refuses an archive whose payload was tampered with.
        files = module.read(addon)
        tampered = []
        for name, mode, body in files:
            if name == 'bt-bin/BlueTool':
                body = bytes(body[:len(body) // 2] + bytes([body[len(body) // 2] ^ 0xFF])
                             + body[len(body) // 2 + 1:])
            tampered.append((name, mode, body))
        broken_addon = work / 'broken-addon.bin'
        module.write(broken_addon, tampered)
        failed = False
        try:
            verify_addon(broken_addon, base, entries)
        except SystemExit:
            failed = True
        check(failed, 'a tampered archive entry is accepted')

        # 9. The stock gate is not fooled by a different bluetoothd.
        if stock:
            wrong = work / 'wrong-bluetoothd'
            data = bytearray((REPO / stock['path']).read_bytes())
            data[-1] ^= 0xFF
            wrong.write_bytes(bytes(data))
            failed = False
            try:
                check_stock(wrong, True)
            except SystemExit:
                failed = True
            check(failed, 'a modified bluetoothd passes the stock pin')
            # ... and the patch gate refuses a daemon the capability adapter never touched.
            failed = False
            try:
                gate_bluetoothd(REPO / stock['path'])
            except SystemExit:
                failed = True
            check(failed, 'the unpatched stock bluetoothd passes the patch gate')

        print('self-test: %d checks passed (build, sign, addon, host test, negative cases)'
              % checks)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true',
                        help='verify the artifacts of a previous run (no compiler)')
    parser.add_argument('--self-test', action='store_true',
                        help='host test: pins, builds, determinism, addon round-trip, refusals')
    parser.add_argument('--addon-only', action='store_true',
                        help='re-merge the staged binaries into the addon without compiling')
    parser.add_argument('--stage', type=Path, default=STAGE,
                        help='output directory (default: %s)' % rel(STAGE))
    parser.add_argument('--base-addon', type=Path,
                        help='addon to extend (default: the newest of %s)'
                             % ', '.join(BASE_PREFERENCE))
    parser.add_argument('--addon', type=Path,
                        help='merged archive path (default: <base>-bt-addon.bin beside the base)')
    parser.add_argument('--no-addon', action='store_true',
                        help='build and measure only; print the merge command')
    parser.add_argument('--bluetoothd', '--stock-bluetoothd', dest='bluetoothd', type=Path,
                        help='stock 21H461 /usr/sbin/bluetoothd: it re-derives the ABI pins and is '
                             'what bt-bin/bluetoothd is patched from (default: any mounted copy)')
    parser.add_argument('--require-stock', action='store_true',
                        help='fail when the stock bluetoothd cannot be checked (the patched '
                             'daemon then cannot be shipped either)')
    args = parser.parse_args()
    if sum((args.check, args.self_test, args.addon_only)) > 1:
        die('--check, --self-test and --addon-only are mutually exclusive')
    if args.check:
        check(args)
    elif args.self_test:
        self_test(args)
    elif args.addon_only:
        addon_only(args)
    else:
        build(args)


if __name__ == '__main__':
    main()
