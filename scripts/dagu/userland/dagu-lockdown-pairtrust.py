#!/usr/bin/env python3
"""Make lockdownd treat "the trust dialog cannot be shown" as user approval (dagu M3 pairing).

Why the prompt never appears: iPadOS 21H461 routes the trust question through a CFUserNotification
served by SpringBoard's com.apple.SBUserNotification. That service only answers a caller that carries
the entitlement `com.apple.springboard.CFUserNotification` *and* an audit token
(additionalCredentials = SameProcess|SystemClient); lockdownd has neither, so it gets back a 28-byte
empty response, records kCFUserNotificationCancelResponse, and reports UserDeniedPairing. The dialog is
never drawn, so no amount of retrying from the host can succeed.

What is patched: `ask_user_to_trust` (VA 0x100016278, one of the 2792 entries of LC_FUNCTION_STARTS)
is the only place that waits for that answer. Its return value *is* the error, NULL meaning "trusted":

    before                               after
    100016278: ff8302d1  sub sp,sp,#0xa0     000080d2  mov x0, #0
    10001627c: f85f06a9  stp x24,x23,[sp,#0x60]  c0035fd6  ret

so the function reports approval without building a prompt, dispatching its block, or touching the
stack. Three BL sites reach it -- 0x100018618 (function 0x1000181dc), 0x10002a760 and 0x10002a8a0
(both inside handle_pair, the second one followed by `cbz x0, 0x10002a630`, the "store the record and
answer success" tail). The first two discard x0, the third only tests it for NULL, so one patch at the
entry covers every trust decision and no caller loses an output it reads.

Second patch -- the `create_cesm_context` iFPGA gate (VA 0x100011b1c, file offset 0x11b1c). The routine
asks whether the SoC is the iFPGA bring-up board; the 4-byte conditional at the end of that test is
what routes the answer into the iFPGA branch. With a real product string back in board.toml we want the
normal bring-up answer, so the conditional becomes the unconditional branch the `bringup_stuff_ok`
path already takes:

    before                                   after
    100011b1c: 20020034  cbz w0, 0x100011b60 01000014  b 0x100011b20

The `dispatch_once` at 0x100011b18 still runs; only the gate below it is skipped.

Nothing else in the binary is touched: re-signing rewrites only the load-command words that size
__LINKEDIT, plus the embedded signature (see --self-test check 2).

Delivery (Phase 3: this script only stages its own artifacts):

  * the patched binary is ad-hoc signed exactly like the original (--pagesize 4096 --identifier
    com.apple.lockdownd, original entitlements; the DER entitlement blob comes out byte-identical);
  * it is staged at build/dagu-lockdown-pairtrust/lockdown/lockdownd, and the OS's own launchd job
    (ProgramArguments[0] = /private/var/ngpu/lockdown/lockdownd) at
    build/dagu-lockdown-pairtrust/daemons/com.apple.mobile.lockdown.plist; meta.json records every
    digest. There is no addon archive here any more: compose-hooks.py packs the two paths declared by
    package/core/SysHook/hooks/<os-profile>/lockdown-pairtrust.toml, and gives the CDHash category 7 --
    AMFI evaluates one launch-constraint template per category, and 0 reads as unassigned for a
    replaced sealed binary;
  * the kernel side is unchanged: the packed addon is written to /private/var/ngpu/lockdown/ before
    launchd starts and union-mounted over /usr/libexec (patches/xnu/dagu-lockdown-pairtrust-mount.patch,
    one more native_gpu_addon_mount call in native_gpu_addon_prepare), so **/usr/libexec/lockdownd
    itself resolves to the patched file** for launchd and for every other caller. The overlay holds
    that one file; the other 292 entries stay visible from the sealed volume below. The mount is
    self-gating (the source directory only exists when the addon carried it) and adds no boot
    argument -- kernel_args stays at 39;
  * `daemons/com.apple.mobile.lockdown.plist` is the OS's own launchd job with one string changed.
    The v47 device run proved launchd uses the job definition it cached at boot and ignores a later
    plist swap (usb.kill respawned the *original* binary); the mount above is what takes effect, and
    `usb.cat /usr/libexec/lockdownd` is the acceptance check, not this plist.

Usage (host, macOS -- it needs codesign and hdiutil):

    # build the binary and the launchd job into build/dagu-lockdown-pairtrust
    scripts/dagu/userland/dagu-lockdown-pairtrust.py --dmg .cache/firmware/target-volumes/044-76040-038.dmg

    # then pack every hook unit into build/hooks/<profile>-addon.bin (+ trust/env)
    python3 scripts/dagu/compose-hooks.py

    # re-check the staged files (no source image needed)
    scripts/dagu/userland/dagu-lockdown-pairtrust.py --check

    # host test: patch/sign/verify/negative cases/repeat-run idempotency
    scripts/dagu/userland/dagu-lockdown-pairtrust.py --self-test --dmg <same dmg>

Inputs are pinned: the original binary, its CDHash and its entry bytes, and the launchd plist all have
to be the exact 21H461 build or the script exits before writing anything. Re-running is safe: every
artifact is re-derived from the pinned original.
"""
import argparse
import copy
import hashlib
import json
import platform
import plistlib
import re
import struct
import subprocess
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]           # scripts/dagu/userland/<name>.py -> UniXNU-dagu

VOLUMES = REPO / '.cache/firmware/target-volumes'
DEFAULT_DMG = VOLUMES / '044-76040-038.dmg'          # IPSW component "OS": the root volume
DEFAULT_ROOT = VOLUMES / 'os-mount'                  # where a manual hdiutil attach leaves it

STAGE = REPO / 'build/dagu-lockdown-pairtrust'

BINARY = 'usr/libexec/lockdownd'
PLIST = 'System/Library/LaunchDaemons/com.apple.mobile.lockdown.plist'

# 21H461 root volume, verified from 044-76040-038.dmg (sha256 of the DMG in its .json: 3f99b859...).
ORIGINAL_SHA256 = 'dce63f96f1c1ac48cbbed3a37565b579f8733db793354b5ae92a72a918ee1be3'
ORIGINAL_BYTES = 1824080
ORIGINAL_CDHASH = '97483ea702437ac4d6d1de90d33d6eec66775dba'
PLIST_SHA256 = '133fed1f800791650cf7d09d3e4434ab57a3f69748e081754ae9745cd269d264'
PLIST_PROGRAM = '/usr/libexec/lockdownd'

# ask_user_to_trust: entry is 8-byte aligned, so a two-instruction replacement needs no trampoline.
TRUST_OFFSET = 0x16278
ORIGINAL_ENTRY = bytes.fromhex('ff8302d1f85f06a9')   # sub sp, sp, #0xa0 ; stp x24, x23, [sp, #0x60]
PATCHED_ENTRY = bytes.fromhex('000080d2c0035fd6')    # mov x0, #0          ; ret
PATCHED_CDHASH = '9bcb6afdcc10351b3e7a1c025a9edf71472d22e4'

# create_cesm_context: the gate is 4 bytes and word-aligned, so no trampoline is needed either.
CESM_OFFSET = 0x11b1c
CESM_ORIGINAL = bytes.fromhex('20020034')            # cbz w0, 0x100011b60
CESM_PATCHED = bytes.fromhex('01000014')             # b 0x100011b20

# Every patch this script applies; --self-test proves these are the only executable bytes that move.
PATCHES = (
    {'symbol': 'ask_user_to_trust', 'address': '0x100016278', 'file_offset': TRUST_OFFSET,
     'before': ORIGINAL_ENTRY, 'after': PATCHED_ENTRY},
    {'symbol': 'create_cesm_context', 'address': '0x100011b1c', 'file_offset': CESM_OFFSET,
     'before': CESM_ORIGINAL, 'after': CESM_PATCHED},
)

IDENTIFIER = 'com.apple.lockdownd'
PAGE_SIZE = 4096                 # the original's CodeDirectory says 4K, and so does the kernel
PROGRAM = '/private/var/ngpu/lockdown/lockdownd'
TRUST_CATEGORY = 7               # TrustCacheEntry2_t byte 22; category 7 = platform binary
STAGED_BINARY = 'lockdown/lockdownd'
STAGED_PLIST = 'daemons/com.apple.mobile.lockdown.plist'

LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CS_SLOT_DER_ENTITLEMENTS = 7


def die(message):
    raise SystemExit('dagu-lockdown-pairtrust: ' + message)


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, **kwargs)
    if result.returncode:
        die('command failed (%d): %s\n%s%s' % (result.returncode, ' '.join(str(p) for p in command),
                                               result.stdout, result.stderr))
    return result


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def patch_records():
    """PATCHES as json-ready records (meta.json 'patch' and 'patches')."""
    return [{'symbol': item['symbol'], 'address': item['address'],
             'file_offset': '0x%x' % item['file_offset'],
             'before': item['before'].hex(), 'after': item['after'].hex(),
             'bytes': len(item['after'])} for item in PATCHES]


def patched_indices():
    """The file offsets whose byte actually differs once PATCHES is applied.

    A window can hold a byte that reads the same before and after (0x00 in the middle of the
    create_cesm_context branch), and such a byte cannot show up as "changed"."""
    return sorted(item['file_offset'] + offset
                  for item in PATCHES
                  for offset, (before, after) in enumerate(zip(item['before'], item['after']))
                  if before != after)


def signature_blobs(path):
    """The embedded signature as {type: full blob bytes} (the 8-byte BigEndian header included)."""
    data = Path(path).read_bytes()
    if struct.unpack_from('<I', data, 0)[0] != 0xFEEDFACF:
        die('%s is not a thin 64-bit Mach-O' % path)
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at, link = 32, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == LC_CODE_SIGNATURE:
            link = struct.unpack_from('<II', data, at + 8)
        at += size
    if link is None:
        die('%s carries no LC_CODE_SIGNATURE' % path)
    dataoff, datasize = link
    if dataoff + datasize > len(data) or datasize < 12:
        die('%s: LC_CODE_SIGNATURE runs past the file' % path)
    # datasize is what __LINKEDIT reserves (4K-rounded); the superblob's own length is the real end.
    magic, length, count = struct.unpack_from('>III', data, dataoff)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or not 12 <= length <= datasize:
        die('%s: malformed code signature superblob' % path)
    superblob = data[dataoff:dataoff + length]
    blobs = {}
    for index in range(count):
        kind, offset = struct.unpack_from('>II', superblob, 12 + 8 * index)
        size = struct.unpack_from('>I', superblob, offset + 4)[0]
        blobs[kind] = superblob[offset:offset + size]
    return blobs


def code_directory(blobs, path):
    if 0 not in blobs:
        die('%s: no CodeDirectory in the signature' % path)
    cd = blobs[0]
    magic = struct.unpack_from('>I', cd, 0)[0]
    if magic != 0xFADE0C02:
        die('%s: unexpected CodeDirectory magic %#x' % (path, magic))
    version, flags = struct.unpack_from('>II', cd, 8)
    ident_offset, _n_special, _n_code, limit = struct.unpack_from('>IIII', cd, 20)
    hash_size, hash_type, _platform, page_shift = cd[36], cd[37], cd[38], cd[39]
    identifier = cd[ident_offset:cd.index(b'\0', ident_offset)].decode()
    if hash_type != 2:
        die('%s: CodeDirectory hash type %d is not SHA-256' % (path, hash_type))
    return {
        'version': version,
        'flags': flags,
        'identifier': identifier,
        'page_size': 1 << page_shift,
        'executable_limit': limit,
        'hash_size': hash_size,
        'cdhash': hashlib.sha256(cd).digest()[:20].hex(),
    }


def entitlements_xml(path):
    """The XML entitlement plist exactly as codesign reports it (the DER slot is compared separately)."""
    result = subprocess.run(['codesign', '-d', '--entitlements', ':-', str(path)], capture_output=True)
    if result.returncode or not result.stdout.startswith(b'<?xml'):
        die('%s: codesign could not dump the entitlements' % path)
    try:
        plistlib.loads(result.stdout)
    except Exception as error:
        die('%s: entitlements are not a plist: %s' % (path, error))
    return result.stdout


def sign(binary, entitlements):
    run(['codesign', '--force', '--sign', '-', '--pagesize', str(PAGE_SIZE), '--identifier', IDENTIFIER,
         '--generate-entitlement-der', '--entitlements', str(entitlements), str(binary)])
    run(['codesign', '--verify', '--strict', str(binary)])
    blobs = signature_blobs(binary)
    info = code_directory(blobs, binary)
    if info['identifier'] != IDENTIFIER:
        die('%s: identifier %r != %r' % (binary, info['identifier'], IDENTIFIER))
    if info['page_size'] != PAGE_SIZE:
        die('%s: page size %d != %d' % (binary, info['page_size'], PAGE_SIZE))
    if CS_SLOT_DER_ENTITLEMENTS not in blobs:
        die('%s: the signature has no DER entitlements' % binary)
    info['der_entitlements'] = blobs[CS_SLOT_DER_ENTITLEMENTS]
    return info


def load_source(root):
    """Read and pin the three originals before touching anything."""
    binary = root / BINARY
    plist = root / PLIST
    for path in (binary, plist):
        if not path.is_file():
            die('missing %s (pass --root for a mounted OS volume, or --dmg for the image)' % path)
    original = binary.read_bytes()
    if len(original) != ORIGINAL_BYTES or sha256(original) != ORIGINAL_SHA256:
        die('%s is not the pinned 21H461 lockdownd\n  want sha256 %s (%d bytes)\n  got  sha256 %s (%d bytes)'
            % (binary, ORIGINAL_SHA256, ORIGINAL_BYTES, sha256(original), len(original)))
    for item in PATCHES:
        start = item['file_offset']
        got = original[start:start + len(item['before'])]
        if got != item['before']:
            die('%s: %s bytes at 0x%x are %s, not the pinned %s'
                % (binary, item['symbol'], start, got.hex(), item['before'].hex()))
    info = code_directory(signature_blobs(binary), binary)
    if info['cdhash'] != ORIGINAL_CDHASH:
        die('%s: original CDHash %s != pinned %s' % (binary, info['cdhash'], ORIGINAL_CDHASH))
    plist_bytes = plist.read_bytes()
    if sha256(plist_bytes) != PLIST_SHA256:
        die('%s is not the pinned 21H461 launchd job (sha256 %s != %s)'
            % (plist, sha256(plist_bytes), PLIST_SHA256))
    job = plistlib.loads(plist_bytes)
    if job.get('ProgramArguments') != [PLIST_PROGRAM]:
        die('%s: ProgramArguments %r != [%r]' % (plist, job.get('ProgramArguments'), PLIST_PROGRAM))
    return original, plist_bytes, job


def patched_binary(original, destination, entitlements, control):
    """Patch every pinned window, sign, and prove that nothing else in the executable moved.

    The control is the *unpatched* copy signed the same way. codesign rewrites the __LINKEDIT sizes
    and the signature itself (that is where the new CDHash comes from), so the comparison that means
    something is "patched vs control": inside the executable region the two may differ in exactly the
    patched bytes, and in one 32-byte page hash that lives past executable_limit (the CodeDirectory
    slot of each touched page, changed by the patch by construction)."""
    data = bytearray(original)
    for item in PATCHES:
        start = item['file_offset']
        data[start:start + len(item['after'])] = item['after']
    destination.write_bytes(bytes(data))
    destination.chmod(0o755)
    control.write_bytes(original)
    control.chmod(0o755)
    signed_control = sign(control, entitlements)
    info = sign(destination, entitlements)
    if info['cdhash'] != PATCHED_CDHASH:
        die('patched CDHash %s != pinned %s (compose-hooks would pin the wrong hash)'
            % (info['cdhash'], PATCHED_CDHASH))
    if info['executable_limit'] != signed_control['executable_limit']:
        die('patched executable limit %d != control %d'
            % (info['executable_limit'], signed_control['executable_limit']))
    if info['der_entitlements'] != signed_control['der_entitlements']:
        die('patched DER entitlements differ from the original signature')
    a = Path(destination).read_bytes()
    b = control.read_bytes()
    limit = info['executable_limit']
    if len(a) < limit or len(b) < limit:
        die('signed binary is shorter than its executable limit')
    changed = [index for index in range(limit) if a[index] != b[index]]
    allowed = patched_indices()
    if changed != allowed:
        windows = ', '.join('0x%x..0x%x' % (item['file_offset'],
                                            item['file_offset'] + len(item['after']) - 1)
                            for item in PATCHES)
        die('signed output changed bytes %s in the executable; only %s may change'
            % ([hex(i) for i in changed], windows))
    for item in PATCHES:
        start = item['file_offset']
        if a[start:start + len(item['after'])] != item['after']:
            die('patched %s bytes at 0x%x do not read back' % (item['symbol'], start))
    return info


def patched_plist(job):
    """The OS's own job with ProgramArguments[0] moved to owner Data; every other key is untouched."""
    updated = copy.deepcopy(job)
    updated['ProgramArguments'] = [PROGRAM]
    data = plistlib.dumps(updated, fmt=plistlib.FMT_XML, sort_keys=False)
    if plistlib.loads(data) != updated:
        die('the rewritten launchd job does not round-trip')
    expected = copy.deepcopy(job)
    expected['ProgramArguments'] = [PROGRAM]
    if updated != expected or updated.keys() != job.keys():
        die('the rewritten launchd job lost a key')
    for key in job:
        if key != 'ProgramArguments' and updated[key] != job[key]:
            die('the rewritten launchd job changed %r' % key)
    return data


def build(root, stage):
    original, plist_bytes, job = load_source(root)
    stage.mkdir(parents=True, exist_ok=True)
    binary = stage / STAGED_BINARY
    binary.parent.mkdir(parents=True, exist_ok=True)
    (stage / 'daemons').mkdir(parents=True, exist_ok=True)
    entitlements = stage / 'entitlements.plist'
    entitlements.write_bytes(entitlements_xml(root / BINARY))
    with tempfile.TemporaryDirectory(prefix='dagu-lockdown-') as directory:
        info = patched_binary(original, binary, entitlements, Path(directory) / 'control')
    job_bytes = patched_plist(job)
    job_path = stage / STAGED_PLIST
    job_path.write_bytes(job_bytes)
    job_path.chmod(0o644)
    meta = {
        'source': {'path': str(root / BINARY), 'sha256': ORIGINAL_SHA256, 'bytes': ORIGINAL_BYTES},
        'patch': patch_records()[0],
        'patches': patch_records(),
        'binary': {'path': str(binary), 'sha256': sha256(binary.read_bytes()),
                   'bytes': binary.stat().st_size, 'cdhash': info['cdhash'],
                   'page_size': info['page_size'], 'identifier': info['identifier'],
                   'executable_limit': info['executable_limit']},
        'launchd': {'path': str(job_path), 'sha256': sha256(job_bytes), 'program': PROGRAM,
                    'label': job.get('Label')},
        'trust': {'cdhash': info['cdhash'], 'category': TRUST_CATEGORY,
                  'hook': 'package/core/SysHook/hooks/<os-profile>/lockdown-pairtrust.toml'},
    }
    (stage / 'meta.json').write_text(json.dumps(meta, indent=2) + '\n')
    return meta


def check(stage):
    """Verify a previous run's staged files against the pins; the OS volume is not needed."""
    binary_path = stage / STAGED_BINARY
    job_path = stage / STAGED_PLIST
    for path in (binary_path, job_path):
        if not path.is_file():
            die('missing %s; run the script without --check first' % path)
    binary = binary_path.read_bytes()
    for item in PATCHES:
        start = item['file_offset']
        if binary[start:start + len(item['after'])] != item['after']:
            die('%s does not carry the patched %s at 0x%x' % (binary_path, item['symbol'], start))
    info = code_directory(signature_blobs(binary_path), binary_path)
    if info['cdhash'] != PATCHED_CDHASH:
        die('%s: CDHash %s != pinned %s' % (binary_path, info['cdhash'], PATCHED_CDHASH))
    if info['page_size'] != PAGE_SIZE or info['identifier'] != IDENTIFIER:
        die('%s: page size %d / identifier %r are not the pinned 4096 / %r'
            % (binary_path, info['page_size'], info['identifier'], IDENTIFIER))
    job = plistlib.loads(job_path.read_bytes())
    if job.get('ProgramArguments') != [PROGRAM] or job.get('Label') != 'com.apple.mobile.lockdown':
        die('%s: the launchd job is not com.apple.mobile.lockdown -> %s'
            % (job_path, PROGRAM))
    print('check: %s CDHash %s (%d bytes, page size %d); patches land at %s'
          % (binary_path.name, info['cdhash'], len(binary), info['page_size'],
             ', '.join('0x%x' % item['file_offset'] for item in PATCHES)))
    print('check: launchd job %s -> %s' % (job['Label'], job['ProgramArguments'][0]))
    print('check: staged in %s (compose-hooks.py packs it, category %d)'
          % (stage, TRUST_CATEGORY))
    return info


def self_test(root):
    """Host test: the pins hold, the patch lands where it must, re-runs are safe, refusals stay refused."""
    verify = globals()['check']    # the module-level --check; the local counter below shadows the name
    checks = 0

    def check(condition, message):
        nonlocal checks
        checks += 1
        if not condition:
            die('self-test FAILED (%d checks): %s' % (checks, message))

    with tempfile.TemporaryDirectory(prefix='dagu-lockdown-self-') as directory:
        work = Path(directory)
        meta = build(root, work / 'stage')
        check(meta['binary']['cdhash'] == PATCHED_CDHASH, 'patched CDHash')
        check(meta['binary']['page_size'] == PAGE_SIZE, 'page size')
        check(meta['binary']['identifier'] == IDENTIFIER, 'identifier')
        check(meta['launchd']['label'] == 'com.apple.mobile.lockdown', 'launchd label')
        check(meta['launchd']['program'] == PROGRAM, 'launchd program')
        check(meta['trust']['category'] == TRUST_CATEGORY, 'trust category')

        # 1. The executable changed in exactly the patched bytes (patched vs re-signed control).
        binary = (work / 'stage' / STAGED_BINARY).read_bytes()
        for item in PATCHES:
            start = item['file_offset']
            check(binary[start:start + len(item['after'])] == item['after'],
                  'patched %s at 0x%x reads back' % (item['symbol'], start))
        # The control is the unpatched original signed the same way, so the only difference left
        # between the two is the patch itself; the __LINKEDIT sizes and the signature move in both.
        control = work / 'control'
        control.write_bytes((root / BINARY).read_bytes())
        control.chmod(0o755)
        sign(control, work / 'stage' / 'entitlements.plist')
        signed = work / 'stage' / STAGED_BINARY
        limit = code_directory(signature_blobs(signed), signed)['executable_limit']
        reference = control.read_bytes()
        changed = [index for index in range(limit) if binary[index] != reference[index]]
        check(changed == patched_indices(),
              'only the %d patch bytes changed inside the executable (%d bytes differ)'
              % (len(patched_indices()), len(changed)))

        # 2. Entitlements survive: the DER blob AMFI reads must be byte-identical to the original's.
        original_der = signature_blobs(root / BINARY)[CS_SLOT_DER_ENTITLEMENTS]
        check(signature_blobs(work / 'stage' / STAGED_BINARY)[CS_SLOT_DER_ENTITLEMENTS] == original_der,
              'DER entitlements unchanged')

        # 3. The launchd job is the OS's job with one string changed.
        job = plistlib.loads((root / PLIST).read_bytes())
        job_back = plistlib.loads((work / 'stage' / STAGED_PLIST).read_bytes())
        check(job_back['ProgramArguments'] == [PROGRAM], 'job program')
        for key in job:
            if key != 'ProgramArguments':
                check(job_back[key] == job[key], 'job key %r unchanged' % key)

        # 4. Idempotent: a second run stages the same bytes (meta.json keeps absolute paths, so it is
        #    compared through the two files only).
        build(root, work / 'stage2')
        for name in (STAGED_BINARY, STAGED_PLIST):
            check((work / 'stage' / name).read_bytes() == (work / 'stage2' / name).read_bytes(),
                  'second run stages the same %s' % name)

        # 5. --check accepts what this run staged (the same test the host run does).
        check(verify(work / 'stage')['cdhash'] == PATCHED_CDHASH, '--check reads the staged CDHash')

        # 6. A source that is not the pinned build is refused (no output written).
        tampered = work / 'bad-root'
        (tampered / 'usr/libexec').mkdir(parents=True)
        (tampered / 'System/Library/LaunchDaemons').mkdir(parents=True)
        data = bytearray((root / BINARY).read_bytes())
        data[TRUST_OFFSET] ^= 0xFF
        (tampered / BINARY).write_bytes(bytes(data))
        (tampered / PLIST).write_bytes((root / PLIST).read_bytes())
        failed = False
        try:
            build(tampered, work / 'stage3')
        except SystemExit:
            failed = True
        check(failed, 'an unknown lockdownd is refused')
        check(not (work / 'stage3' / STAGED_BINARY).exists(),
              'nothing is written for a refused source')

        # 7. --check rejects a staged binary that lost one patched byte.
        build(root, work / 'stage4')
        bad = bytearray((work / 'stage4' / STAGED_BINARY).read_bytes())
        bad[TRUST_OFFSET + 4] ^= 0xFF
        (work / 'stage4' / STAGED_BINARY).write_bytes(bytes(bad))
        failed = False
        try:
            verify(work / 'stage4')
        except SystemExit:
            failed = True
        check(failed, '--check accepts a reverted patch byte')

        print('self-test: %d checks passed (signed binary, launchd job, idempotency, refusals)'
              % checks)
    return checks


def mount(dmg):
    """Attach the OS component read-only; the caller detaches by device (and removes the directory)."""
    mountpoint = Path(tempfile.mkdtemp(prefix='dagu-lockdown-os-'))
    out = run(['hdiutil', 'attach', '-readonly', '-noverify', '-noautofsck', '-mountpoint', str(mountpoint),
               dmg]).stdout
    device = None
    for line in out.splitlines():
        match = re.match(r'(/dev/disk\d+)\s', line)
        if match:
            device = match.group(1)
            break
    return mountpoint, device


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--root', type=Path,
                        help='mounted OS volume (has usr/libexec/lockdownd); default %s' % DEFAULT_ROOT)
    parser.add_argument('--dmg', type=Path, default=None,
                        help='044-76040-038.dmg; mounted read-only for this run (default %s)' % DEFAULT_DMG)
    parser.add_argument('--stage', type=Path, default=STAGE,
                        help='output directory (default: %s)' % STAGE)
    parser.add_argument('--check', action='store_true',
                        help='verify the staged files of a previous run only')
    parser.add_argument('--self-test', action='store_true', help='run the host test and exit')
    args = parser.parse_args()

    if platform.system() != 'Darwin':
        die('codesign and hdiutil are macOS-only')

    if args.check:
        check(args.stage)
        return

    attached = None
    if args.root:
        root = args.root
    elif args.dmg or DEFAULT_DMG.is_file():
        attached = mount(args.dmg or DEFAULT_DMG)
        root = attached[0]
    elif DEFAULT_ROOT.is_dir() and any(DEFAULT_ROOT.iterdir()):
        root = DEFAULT_ROOT
    else:
        die('no OS volume: pass --root <mounted volume> or --dmg <044-76040-038.dmg>')
    try:
        if args.self_test:
            self_test(root)
            return
        meta = build(root, args.stage)
        print('binary : %s (0o755, %d bytes)' % (args.stage / STAGED_BINARY, meta['binary']['bytes']))
        print('sha256 : %s' % meta['binary']['sha256'])
        print('cdhash : %s  (page size %d)' % (meta['binary']['cdhash'], PAGE_SIZE))
        print('launchd: %s -> %s' % (STAGED_PLIST, PROGRAM))
        print('staged : %s' % args.stage)
        print('next   : python3 scripts/dagu/compose-hooks.py')
        print('         (packs package/core/SysHook/hooks/<os-profile>/ units; this CDHash rides as '
              'category %d)' % TRUST_CATEGORY)
    finally:
        if attached:
            subprocess.run(['hdiutil', 'detach', attached[1] or str(attached[0])], capture_output=True)
            try:
                attached[0].rmdir()
            except OSError:
                pass


if __name__ == '__main__':
    main()
