#!/usr/bin/env python3
# Trace the detector at the known site i=4639.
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

TARGET = 4639
c_imm0 = c_gp = c_prov = 0
found = []
trace = []
for i in range(len(words) - 10):
    w = words[i]
    if not ldr_imm0(w):
        continue
    c_imm0 += 1
    rt = w & 31
    hit_k = None
    for k in range(1, 6):
        w2 = words[i + k]
        if ldr(w2) and (w2 & 31) == rt and (w2 >> 5 & 31) == rt and (((w2 >> 10) & 0xFFF) * 8) == 0x370:
            hit_k = k
            break
    if i == TARGET:
        trace.append('i=%d rt=%d hit_k=%s w2=%#x' % (i, rt, hit_k, words[i + 1]))
    if hit_k is None:
        continue
    k = hit_k
    gp_end = None
    for m in range(k + 1, min(k + 5, len(words))):
        if blr(words[i + m], rt):
            c_gp += 1
            gp_end = i + m
            break
    if gp_end is None:
        continue
    if i == TARGET:
        trace.append('  gp_end=%d' % gp_end)
    for kk in range(gp_end + 1, min(gp_end + 8, len(words))):
        w3 = words[kk]
        if (w3 & 0xFFC00000) == 0xF9400000 and ((w3 >> 10) & 0xFFF) == 0 and (w3 >> 5 & 31) == 0 and (w3 & 31) != 0:
            t2 = w3 & 31
            for jj in range(kk + 1, min(kk + 6, len(words))):
                w4 = words[jj]
                if ldr(w4) and (w4 & 31) == t2 and (w4 >> 5 & 31) == t2:
                    slot = (w4 >> 10) & 0xFFF
                    for q in range(jj + 1, min(jj + 5, len(words))):
                        if blr(words[q], t2):
                            c_prov += 1
                            found.append((text['va'] + i * 4, slot))
                            if i == TARGET:
                                trace.append('  slot=%d' % slot)
                            break
                    break
            break
print('ldr_imm0=%d getProvider=%d providerCalls=%d' % (c_imm0, c_gp, c_prov))
for t in trace:
    print(t)
seen = {}
for addr, s in found:
    seen.setdefault(s, []).append(addr)
for s in sorted(seen):
    print('  slot %3d (off %#05x) x%d  first=%#x' % (s, s * 8, len(seen[s]), seen[s][0]))
