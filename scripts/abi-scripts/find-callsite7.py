#!/usr/bin/env python3
# The format string starts with "%s[IOBlockStorageDriver]..." (3 bytes before my needle).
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
segs = [(s['fileoff'], s['fileoff'] + s['filesize'], s['va'], s['name']) for s in native['segments']]

def va_of(off):
    for f, e, v, n in segs:
        if f <= off < e:
            return v + (off - f)
    return None

def read(va, length):
    o = np.backed_offset(native['segments'], va, length, len(kernel))
    return kernel[o:o + length]

at = kernel.find(b"%s[IOBlockStorageDriver]::checkForMedia; err")
STR_VA = va_of(at)
print('full format string %#x' % STR_VA)
STR_PAGE = STR_VA & ~0xfff
STR_LO = STR_VA & 0xfff
sites = []
for s in native['segments']:
    if s['name'] not in ('__TEXT_EXEC', '__PRELINK_TEXT', '__PLK_TEXT_EXEC'):
        continue
    blob = kernel[s['fileoff']:s['fileoff'] + s['filesize']]
    for i in range(0, len(blob) - 4, 4):
        w = struct.unpack_from('<I', blob, i)[0]
        if (w & 0xFFC00000) == 0x91000000 and ((w >> 10) & 0xfff) == STR_LO:
            sites.append((s['va'] + i, w >> 5 & 31))
print('add #%#x sites: %d' % (STR_LO, len(sites)))
for pc, rn in sites:
    base = pc - 256
    blob = read(base, 260)
    hit = None
    for j in range(1, 65):
        off = (pc - base) - 4 * j
        if off < 0:
            break
        w0 = struct.unpack_from('<I', blob, off)[0]
        if (w0 & 0x9F000000) == 0x90000000 and (w0 & 31) == rn:
            imm = ((w0 >> 5 & 0x7ffff) << 2) | (w0 >> 29 & 3)
            if imm & 0x100000:
                imm -= 0x200000
            if ((pc - 4 * j) & ~0xfff) + imm * 0x1000 == STR_PAGE:
                hit = pc - 4 * j
            break
    if hit:
        print('XREF add at %#x, adrp at %#x (x%d)' % (pc, hit, rn))
        win = read(pc - 220, 260)
        for k in range(0, 256, 4):
            w = struct.unpack_from('<I', win, k)[0]
            a = pc - 220 + k
            desc = ''
            if (w & 0xFFC00000) == 0xF9400000:
                desc = 'ldr x%d,[x%d,#%d] (slot %d)' % (w & 31, w >> 5 & 31, (w >> 10 & 0xfff) * 8, (w >> 10 & 0xfff))
            elif (w & 0xFFFFFC1F) == 0xD63F0000:
                desc = 'blr x%d' % (w >> 5 & 31)
            elif (w & 0xFC000000) == 0x94000000:
                desc = 'bl'
            if desc:
                mark = '>>' if a == pc else '  '
                print('%s %#x: %s' % (mark, a, desc))
