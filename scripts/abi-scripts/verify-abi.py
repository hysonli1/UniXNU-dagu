#!/usr/bin/env python3
# Verify the rebuilt base/driver objects match the measured iOS 17.7.11 ABI.
import struct, sys
import os
from pathlib import Path as _Path
WORKSPACE = _Path(os.environ.get("UNIXNU_WORKSPACE", _Path(__file__).resolve().parents[3]))
ROOT = WORKSPACE / "UniXNU"
sys.path.insert(0, str(ROOT / "kits/XnuPrelink"))
import native_prelink as np
from pathlib import Path

BUILD = _Path(os.environ.get("UNIXNU_UFS_BUILD",
            WORKSPACE / "UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/tree/build/sheng-ufs"))

def dump(obj_path, vtable_symbol):
    obj = obj_path.read_bytes()
    om = np.macho(obj)
    symoff = count = stroff = None
    for command, at, size in om['commands']:
        if command == 2:
            symoff, count, stroff, _ = struct.unpack_from('<4I', obj, at + 8)
    symbols = []
    for i in range(count):
        ix, kind, _, _, value = struct.unpack_from('<IBBHQ', obj, symoff + i * 16)
        symbols.append(dict(name=obj[stroff + ix:obj.index(b'\0', stroff + ix)].decode(), value=value, kind=kind))
    names_at = {}
    for s in symbols:
        if s['kind'] & 0xe == 0xe and not (s['kind'] & 0xe0):
            names_at.setdefault(s['value'], s['name'])
    vtable = next(s['value'] for s in symbols if s['name'] == vtable_symbol)
    end = min((s['value'] for s in symbols if not s['kind'] & 0xe0 and s['kind'] & 0xe == 0xe and s['value'] > vtable),
              default=vtable + 0x900)
    relocations = {}
    for segment in om['segments']:
        for section in segment['sections']:
            if section['va'] <= vtable < section['va'] + section['size']:
                ro, rc = struct.unpack_from('<II', obj, section['command_offset'] + 56)
                for i in range(rc):
                    address, word = struct.unpack_from('<II', obj, ro + i * 8)
                    if word >> 27 & 1 and word >> 28 == 0 and word >> 25 & 3 == 3:
                        relocations[section['va'] + address] = symbols[word & 0xffffff]['name']
    out = []
    for at in range(vtable + 16, end, 8):
        if at not in relocations:
            break
        out.append(relocations[at])
    return out

base = dump(BUILD / "IOBlockStorageDevice.o", "__ZTV20IOBlockStorageDevice")
block = dump(BUILD / "NativeUfs.uo" if (BUILD / "NativeUfs.uo").exists() else BUILD / "NativeUfs.o",
             "__ZTV14NativeUfsBlock")
print('base slots: %d   block slots: %d' % (len(base), len(block)))

WANT = {
    168: 'doEjectMedia', 169: 'doFormatMedia', 170: 'doGetFormatCapacities',
    172: 'getVendorString', 173: 'getProductString',
    176: 'reportBlockSize', 177: 'reportEjectability', 178: 'reportMaxValidBlock',
    179: 'reportMediaState', 180: 'reportRemovability', 181: 'reportWriteProtection',
    184: 'doAsyncReadWrite', 188: 'doSynchronize', 189: 'doGetProvisionStatus',
}
print('%-4s %-10s %-62s %s' % ('slot', 'expected', 'BASE (IOBlockStorageDevice)', 'BLOCK (NativeUfsBlock)'))
ok = True
for i in range(168, min(len(base), len(block))):
    exp = WANT.get(i, '')
    b = base[i].replace('__ZN20IOBlockStorageDevice', 'IBSD').replace('___cxa_pure_virtual', 'PURE')
    u = block[i].replace('__ZN14NativeUfsBlock', 'NUB').replace('__ZN20IOBlockStorageDevice', 'IBSD').replace('___cxa_pure_virtual', 'PURE')
    mark = ''
    if exp:
        # expected name should appear in the block entry (override) or base (own impl)
        good = exp in u or exp in b
        mark = '' if good else '   <== MISMATCH'
        if not good:
            ok = False
    print('%-4d %-10s %-62s %s%s' % (i, exp, b, u, mark))

for legacy in ('doLockUnlockMedia', 'reportLockability', 'reportPollRequirements', 'doDiscard'):
    hit = any(legacy in s for s in base) or any(legacy in s for s in block)
    print('legacy %s present: %s' % (legacy, hit))
    if hit:
        ok = False
print('RESULT:', 'PASS' if (len(base) == 190 and len(block) == 190 and ok) else 'FAIL')
