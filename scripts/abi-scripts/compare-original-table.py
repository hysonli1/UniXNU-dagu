#!/usr/bin/env python3
# Side-by-side: original kernelcache IOBlockStorageDevice vtable slots vs our reference order.
# Reuses the audit's table-finding logic, then prints slots 168..193 resolved by name.
import struct, sys
import os
from pathlib import Path as _Path
WORKSPACE = _Path(os.environ.get("UNIXNU_WORKSPACE", _Path(__file__).resolve().parents[3]))
ROOT = WORKSPACE / "UniXNU"
sys.path.insert(0, str(ROOT / "kits/XnuPrelink"))
import native_prelink as np
from pathlib import Path

ROOT = WORKSPACE / "UniXNU"
kernel = (ROOT / "out/ipsw/21H461/kernelcache.decompressed").read_bytes()
native = np.macho(kernel)
exports = np.exports(kernel, native)
by_name = {name: va for va, names in exports.items() for name in names}
name_of = {}
for va, names in exports.items():
    for n in names:
        name_of.setdefault(va, n)

def read(va, length):
    at = np.backed_offset(native['segments'], va, length, len(kernel))
    return kernel[at:at + length]

# Our reference slot order (from the audit's reference object vtable).
REF = ROOT / "build/storage-abi/IOBlockStorageDevice-reference.o"
obj = REF.read_bytes()
om = np.macho(obj)
symoff = count = stroff = None
for command, at, size in om['commands']:
    if command == 2:
        symoff, count, stroff, _ = struct.unpack_from('<4I', obj, at + 8)
symbols = []
for i in range(count):
    ix, kind, _, _, value = struct.unpack_from('<IBBHQ', obj, symoff + i * 16)
    symbols.append(dict(name=obj[stroff + ix:obj.index(b'\0', stroff + ix)].decode(), value=value, kind=kind))
vtable = next(s['value'] for s in symbols if s['name'] == '__ZTV20IOBlockStorageDevice')
end = min(s['value'] for s in symbols if not s['kind'] & 0xe0 and s['kind'] & 0xe == 0xe and s['value'] > vtable)
relocations = {}
for segment in om['segments']:
    for section in segment['sections']:
        if section['va'] <= vtable < section['va'] + section['size']:
            ro, rc = struct.unpack_from('<II', obj, section['command_offset'] + 56)
            for i in range(rc):
                address, word = struct.unpack_from('<II', obj, ro + i * 8)
                if word >> 27 & 1 and word >> 28 == 0 and word >> 25 & 3 == 3:
                    relocations[section['va'] + address] = symbols[word & 0xffffff]['name']
methods = []
for at in range(vtable + 16, end, 8):
    if at not in relocations:
        break
    methods.append(relocations[at])
print('reference slots: %d' % len(methods))

# Find the original table: scan IOStorageFamily __DATA_CONST for a zero header + pointer
# window matching the reference order on resolvable names.
pre = next(x for x in native['segments'] if x['name'] == '__PRELINK_TEXT')
groups = {}
for off in range(pre['fileoff'], pre['fileoff'] + pre['filesize'] - 32, 0x10):
    if struct.unpack_from('<I', kernel, off)[0] != 0xfeedfacf:
        continue
    try:
        kext = np.macho(kernel[off:off + 0x400000])
    except Exception:
        continue
    names = {s2['name'] for s2 in kext['segments']}
    if '__DATA_CONST' not in names or '__TEXT_EXEC' not in names:
        continue
    load_va = pre['va'] + (off - pre['fileoff'])
    for s2 in kext['segments']:
        if s2['name'] in ('__DATA_CONST', '__TEXT_EXEC'):
            groups.setdefault('kext@%#x' % load_va, {})[s2['name']] = s2
groups = {m: g for m, g in groups.items() if len(g) == 2}
resolvable = sum(1 for n in methods if n in by_name)
found = []
for module, g in sorted(groups.items()):
    blob = read(g['__DATA_CONST']['va'], g['__DATA_CONST']['size'])
    for at in range(0, len(blob) - (len(methods) + 2) * 8 + 1, 8):
        if blob[at:at + 16] != bytes(16):
            continue
        pointers = struct.unpack_from('<' + 'Q' * len(methods), blob, at + 16)
        if all(pointers[i] == by_name[methods[i]] for i in range(len(methods)) if methods[i] in by_name):
            found.append((module, g['__DATA_CONST']['va'] + at, pointers))
print('found: %d (resolvable %d/%d)' % (len(found), resolvable, len(methods)))
if len(found) != 1:
    raise SystemExit('table not uniquely found')
module, table, pointers = found[0]
print('original table: %s @ %#x' % (module, table))
print('%-4s %-62s %s' % ('slot', 'OUR reference order', 'ORIGINAL table resolves to'))
for i in range(160, min(194, len(methods))):
    ours = methods[i]
    orig = name_of.get(pointers[i], '<unresolvable %#x>' % pointers[i])
    # short names
    o = ours.replace('__ZN20IOBlockStorageDevice', 'IBSD').replace('__ZN9IOService', 'IOS').replace('___cxa_pure_virtual', 'PURE')
    m = orig.replace('__ZN20IOBlockStorageDevice', 'IBSD').replace('__ZN9IOService', 'IOS').replace('___cxa_pure_virtual', 'PURE')
    flag = '' if (o == m or o == 'PURE' and m == 'PURE') else '   <== DIFF'
    print('%-4d %-62s %s%s' % (i, o, m, flag))
