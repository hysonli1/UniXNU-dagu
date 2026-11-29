#!/usr/bin/env python3
# Wider-window enumeration of provider calls + disassembly context for slots 188 and 211.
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
pre = next(x for x in native['segments'] if x['name'] == '__PRELINK_TEXT')
KEXT = 0xfffffff005283580
kext_off = pre['fileoff'] + (KEXT - pre['va'])
kext = np.macho(kernel[kext_off:kext_off + 0x400000])
text = next(s for s in kext['segments'] if s['name'] == '__TEXT_EXEC')
text_file = kext_off + text['fileoff']
blob = kernel[text_file:text_file + text['size']]
words = [struct.unpack_from('<I', blob, k)[0] for k in range(0, len(blob) - 4, 4)]

def ldr_imm0(w):
    return (w & 0xFFC00000) == 0xF9400000 and ((w >> 10) & 0xFFF) == 0
def ldr(w):
    return (w & 0xFFC00000) == 0xF9400000
def blr(w, rt):
    return (w & 0xFFFFFC1F) == 0xD63F0000 and (w >> 5 & 31) == rt and (w & 31) == 0

found = []
for i in range(len(words) - 30):
    w = words[i]
    if not ldr_imm0(w):
        continue
    rt = w & 31
    gp_end = None
    for k in range(1, 6):
        w2 = words[i + k]
        if ldr(w2) and (w2 & 31) == rt and (w2 >> 5 & 31) == rt and (((w2 >> 10) & 0xFFF) * 8) == 0x370:
            for m in range(k + 1, min(k + 5, len(words))):
                if blr(words[i + m], rt):
                    gp_end = i + m
                    break
            break
    if gp_end is None:
        continue
    # provider in x0: find ldr Xt,[x0,#0] within 12 instructions
    for kk in range(gp_end + 1, min(gp_end + 13, len(words))):
        w3 = words[kk]
        if (w3 & 0xFFC00000) == 0xF9400000 and ((w3 >> 10) & 0xFFF) == 0 and (w3 >> 5 & 31) == 0 and (w3 & 31) != 0:
            t2 = w3 & 31
            slot = None
            slot_at = None
            for jj in range(kk + 1, min(kk + 8, len(words))):
                w4 = words[jj]
                if ldr(w4) and (w4 & 31) == t2 and (w4 >> 5 & 31) == t2:
                    slot = (w4 >> 10) & 0xFFF
                    slot_at = jj
                    break
            if slot is None:
                continue
            # blr t2 within 14 instructions after the slot load
            for q in range(slot_at + 1, min(slot_at + 15, len(words))):
                if blr(words[q], t2):
                    found.append((text['va'] + i * 4, slot, text['va'] + slot_at * 4))
                    break
            break

seen = {}
for addr, slot, sat in found:
    seen.setdefault(slot, []).append((addr, sat))
print('provider slots called by the ORIGINAL driver (wide window):')
for s in sorted(seen):
    addrs = seen[s]
    print('  slot %3d (off %#05x) x%-2d  first=%#x' % (s, s * 8, len(addrs), addrs[0][0]))
print('slots >= 191:', sorted(s for s in seen if s >= 191))
# context addresses for 188 and 211 for follow-up disassembly
for s in (188, 211):
    if s in seen:
        print('context for slot %d: %s' % (s, [hex(a) for a, _ in seen[s]]))
