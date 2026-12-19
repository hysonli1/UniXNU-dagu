#!/usr/bin/env python3
"""Build the GopFramebuffer display stack for dagu (SM8250-AC / iPadOS 17.7.11-21H461).

Board-specific because the catalog recipe has `build = []` and
`build_stage = "embedded"` (UniXNU/components.toml:223-224): a board script owns the
ABI binding and the archive, and `[kernel.embedded_components]` names that script
(UniXNU/scripts/unixnu/kernel.py:119-128).

Three departures from the catalog component, all forced by this board:

1. The `IOMobileFramebufferLegacy` C++ symbols are in no symbol table this board can
   read: Apple exports 6056 symbols from the original kernelcache and the built
   candidate exports 23044, and none of them is this class. The prelink record
   carries extents and relocations, not names. The class is therefore located by
   *content* in this board's own candidate:

     constructor header  ADRP x8,page / ADD x8,x8,#lo / ADD x8,x8,#16
     constructor chain   C2 -> Service C2 -> generic Framebuffer C2 (direct BL)
     vtable              358 non-null entries, followed by 24 zero bytes
     abstract slots      entries equal to ___cxa_pure_virtual

   Every check runs before a byte is bound; a mismatch stops the build instead of
   binding a stale address. The per-method addresses then come from that vtable and
   the object's own vtable relocations, so no method address is hardcoded and no
   method list is copied from another board.

2. `OriginalLegacyFramebufferABI.h` is not part of the component checkout: the
   reference board generates it from its own audit
   (UniXNU-sheng/scripts/build-gop-legacy-display.py:24-104), so it is generated here.

3. Objects are staged "late": `__DATA,__mod_init_func` is dropped and
   `__GLOBAL__sub_I_*` is globalized, so the class registers between preModLoad and
   postModLoad instead of as a module initializer (same reference, :200-204).

4. The same script also carries the touch digitizer's original base class:
   iPadOS 17 / 21H461 `IOHIDDevice` (207 vtable slots, abstract slot 180, instance
   0xd0). `IOHIDDevice` is not in any header this board's kernel compiles against,
   so `out/IOKit/hid/IOHIDDevice.h` is generated from the audit in this board's
   own candidate and `package/drivers/Touch/DaguHidInput.cpp` finds it through `-I out`:
   no macOS/iPhoneOS SDK header is involved. The header declares the original
   class as the reference board's roster does, so the compiler reproduces the
   prelinked layout; `hid_bindings()` proves that on the compiled object (its own
   entries land on the original's slots, the 149 slots it inherits are checked
   against the candidate's own symbol table) and binds only what it defines.

Output paths are the kernel build's hard convention: with
`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y` it force-loads
`build/native-legacy-display/libNativeLegacyDisplay.late.a` and refuses to link unless
`build-report.json` matches the archive and every listed source
(UniXNU/scripts/build-xnu-4k-baseline.sh:681-696).

Read-only with respect to the UniXNU checkout; it writes only under the build tree.
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

THIN_MAGIC = 0xfeedfacf
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2

# Qualified anchors of the exact iPadOS 17 / 21H461 IOMobileGraphicsFamily, as the
# prelink places it. They are inputs; verify() proves them in this board's candidate
# on every run.
LEGACY_CTOR = 0xfffffff0057865cc
LEGACY_DTOR = 0xfffffff005786618
LEGACY_GLOBAL = 0xfffffff006b35940
LEGACY_INSTANCE_BYTES = 0x18a0
LEGACY_SLOTS = 358
SERVICE_CTOR = 0xfffffff00577b510
SERVICE_DTOR = 0xfffffff00577b55c
# Original non-virtual IOMobileFramebufferLegacy helpers verified by instruction bytes in verify():
#   VSYNC_NOTIFY      : swap_notify_dispatch_gated(self, ts, cont, interval) -> sends type-5 vsync
#   SET_REFRESH_PROPS : setDisplayRefreshProperties(self) -> publishes IOMFBDisplayRefresh
VSYNC_NOTIFY = 0xfffffff005796720
SET_REFRESH_PROPS = 0xfffffff00579ebb8

# The exact iPadOS 17 / 21H461 IOHIDDevice, as the prelink places it (same qualified anchors the
# reference touch stack audits, SM8150_UniXNU-j716f build-j716f-display-keystore.py). Unlike the
# Framebuffer, this class is NOT located by content: its vtable is a fixed qualified address that
# verify_hid() proves, slot by slot, in this board's candidate on every run.
HID_VTABLE_PTR = 0xfffffff005d045c0
HID_SLOTS = 207
HID_INSTANCE_BYTES = 0xd0
HID_CTOR = 0xfffffff004ad94f8     # C2: vptr store + OSMetaClass init, returns kIOReturnSuccess
HID_DTOR = 0xfffffff004ad9518     # D2: vptr -> OSMetaClass base, tail-calls Service D2
HID_METACLASS = 0xfffffff006ae6fa0  # zero-filled in the image: filled when IOHIDFamily loads
HID_ABSTRACT_SLOTS = [180]        # newReportDescriptor: ___cxa_pure_virtual, never bound

# The exact iPadOS 17 / 21H461 IOHIDFamily ambient-light dispatcher, in the *factory kernelcache*
# address space: IOHIDEventService::dispatchAmbientLightSensorEvent. One call does the whole job --
# it builds the kIOHIDEventTypeAmbientLightSensor (type 12) event, dispatches it through
# IOHIDEventService slot 198 (dispatchEvent) and releases it through OSObject slot 5 (release).
#
#   ALS_DISPATCH + 0x2c  bl  ALS_EVENT_CREATE       (0x5b036f4: builds the type-12 event)
#   ALS_DISPATCH + 0x3c  ldr x8, [x8, #0x630]       (0x5b03704: slot 198 = dispatchEvent)
#   ALS_DISPATCH + 0x54  ldr x1, [x8, #0x28]        (0x5b0371c: slot 5 = release)
#
# The value the archive binds is NOT this one: the built kernel links its prelinked kexts at a
# different base than the factory cache, so verify_als() proves this function here *and* proves the
# rebased copy in this board's own candidate before binding anything. The w2 argument is an integer
# lux (the original stores it straight into event->_data+0x10, 0x5b006bc): never shifted, see
# package/drivers/Sensors/sink/DaguSensorHidCore.h.
ALS_DISPATCH = 0xfffffff005b036c8
ALS_DISPATCH_BINDING = '_dagu_iokit_dispatch_als_event'
ALS_EVENT_CREATE = 0xfffffff005afba78
ALS_PROLOGUE = (0xa9be4ff4, 0xa9017bfd, 0x910043fd)
ALS_DISPATCH_CALL = 0x2c           # bl <event constructor>
ALS_DISPATCH_SLOT = 0x3c           # ldr x8, [x8, #0x630]
ALS_RELEASE_SLOT = 0x54            # ldr x1, [x8, #0x28]
ALS_DISPATCH_CALL_WORD = 0x97ffe0e1
ALS_DISPATCH_SLOT_WORD = 0xf9431908
ALS_RELEASE_SLOT_WORD = 0xf9401501

# What the compiled subclass must produce: its own vtable entries are exactly these slots, each
# shifted entry is bound to the audited original, and the 149 slots it inherits are checked against
# this candidate's own symbol table (the reference EXPECTED_HID_OWNED_SLOTS minus the vtable and
# typeinfo pair, 17: this build has no pointer authentication, so the digitizer is an ordinary
# OSObject subclass and the pair never appears).
HID_SUBCLASS = 'DaguHidProbe'
HID_EXPECTED_OWNED_SLOTS = [0, 1, 7, 180]
HID_PROBE_SOURCE = '''#include <IOKit/hid/IOHIDDevice.h>
class DaguHidProbe : public IOHIDDevice {
    OSDeclareDefaultStructors(DaguHidProbe);
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **) const override { return kIOReturnUnsupported; }
};
OSDefineMetaClassAndStructors(DaguHidProbe, IOHIDDevice);
'''

# This board's patches against the GopFramebuffer sources, applied to a copy of the
# component before it is compiled (apply_board_patches). Keep them in the device
# repository: the official checkout is never edited.
# 2026-11-22 A/B: the soft-guard patch cannot be removed either. It is not a hook: the kernel
# carries no IOMobileFramebufferLegacy::opaque211/306 at all, only three symbols of that
# class are bound (ctor, dtor, gMetaClass), and the class has 300+ virtual slots. The patch
# supplies the two entries the IOKit object walk reaches (e5.toml:592/596: both soft-guarded,
# answer success once each, walk completes). Without it those slots cannot be resolved and
# the build refuses with "original-family imports without a verified slot".
# Both patches are REQUIRED, proven by A/B on 2026-11-22. Without the frame-info one,
# supportedFrameInfo answers count=0 + kIOReturnUnsupported again; the UI session stalls
# (exactly what the e5 record R388-R390 describes), the watchdog fires a stackshot, and
# stackshot_thread_wait_owner_info data-aborts at 93 seconds. Without the soft-guard one
# the vtable cannot resolve slots 211 and 306 and the build refuses to link.
# 2026-12-10 M4-A1: this board boots vsync=60, the panel's own rate, and both refresh-property sites excluded exactly 60
# (registerService published IOMFBDisplayRefresh only for hz>60; getRefreshAttributes filled its words only for hz>60), so the
# render server kept its own 1/60 s heartbeat and no vsync client was ever armed from the idle state. The patch treats 60 Hz like
# any other rate and keeps a 250 ms idle watch on the existing vsync timer, so a client that registers after the last swap is served.
# 2026-12-10 M4-A2: dpu-scanout=2 (zero-copy scanout) puts the compositor's IOSurface on the panel directly, so the MDP block
# offsets are dagu's own: CTL 0 at 0x1000 (flush 0x1018, not the reference board's 0x15018), the boot loader's splash at
# 0x9c000000, a 6400-byte (1600 px) line, and the two pipes' source addresses carry the right half's 3200-byte offset that
# startDirect() reads back once from the state the boot loader left. It also logs one DAGU-DPU line per case (skipped state,
# or the geometry it found) and is the only place the display driver's two source addresses are written.
BOARD_PATCHES = ['dagu-display-frameinfo.patch', 'dagu-display-softguard.patch', 'dagu-display-writecombine.patch',
                 'dagu-display-vsync60.patch', 'dagu-display-scanout-kona.patch']

# The upstream display driver calls the Adreno probe/display-watch hooks through
# __attribute__((weak_import)). A GPU build links package/drivers/Adreno650's real definitions
# (service/A650Publish.cpp: native_adreno_fences, _fences_detail and _surface_fence, which
# answer from gFenceSeq without blocking); these weak ones keep the static kernel link
# complete when no Adreno component is linked, and the strong definitions win when one is.
# The fence queries answer true with zeros on purpose: the display's gpuWrote() polls until
# the provider reports the frame retired, so a weak stub answering false would spin every
# 200 us until the 5 s swap timeout on each frame (a dead panel, not a missing GPU).
ADRENO_STUBS_SOURCE = r"""
#include <stdint.h>
struct NativeAdrenoSurfaceFenceInfo {
    uint32_t global_submitted;
    uint32_t global_retired;
    uint32_t ring_done[2];
    uint32_t surf_target[2];
    uint32_t recovery_epoch;
    uint32_t detail_state;
    uint32_t flags;
};
extern "C" {
__attribute__((weak)) bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) {
    if (submitted) *submitted = 0;
    if (retired) *retired = 0;
    return true;
}
__attribute__((weak)) bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail) {
    if (submitted) *submitted = 0;
    if (retired) *retired = 0;
    if (detail) { detail[0] = 0; detail[1] = 0; detail[2] = 0; }
    return true;
}
__attribute__((weak)) bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t,
                                                        NativeAdrenoSurfaceFenceInfo *info) {
    if (!info) return false;
    info->global_submitted = 0;
    info->global_retired = 0;
    info->ring_done[0] = 0;
    info->ring_done[1] = 0;
    info->surf_target[0] = 0;
    info->surf_target[1] = 0;
    info->recovery_epoch = 0;
    info->detail_state = 0;
    info->flags = 0;
    return true;
}
__attribute__((weak)) void native_adreno_register_display_wake(void (*)(void*), void*) {}
__attribute__((weak)) void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
__attribute__((weak)) void native_adreno_disarm_display_watch(void) {}
__attribute__((weak)) uint32_t native_ufs_dpu_map(unsigned, const uint64_t*, unsigned) { return 0; }
__attribute__((weak)) volatile uint32_t native_ufs_dpu_state = 0;
}
"""

FIXED_BINDINGS = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': LEGACY_CTOR,
    '__ZN25IOMobileFramebufferLegacyD2Ev': LEGACY_DTOR,
    '__ZN25IOMobileFramebufferLegacy10gMetaClassE': LEGACY_GLOBAL,
    '_native_legacy_vsync_notify': VSYNC_NOTIFY,
    '_native_legacy_set_refresh_properties': SET_REFRESH_PROPS,
}


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(command, **kwargs):
    return subprocess.run([str(x) for x in command], check=True, **kwargs)


class MachO:
    """Just enough Mach-O to read backed bytes, symbols and section relocations."""

    def __init__(self, path):
        self.path = Path(path)
        self.blob = data = self.path.read_bytes()
        magic, _, _, _, count, _ = struct.unpack_from('<6I', data, 0)
        if magic != THIN_MAGIC:
            raise SystemExit(f'{self.path}: not a thin little-endian ARM64 Mach-O')
        self.commands, self.segments = [], []
        offset = 32
        for _ in range(count):
            command, length = struct.unpack_from('<II', data, offset)
            self.commands.append((command, offset, length))
            if command == LC_SEGMENT_64:
                name, va, vsize, fileoff, filesize, _, _, nsects, _ = \
                    struct.unpack_from('<16s4Q4I', data, offset + 8)
                sections = []
                for index in range(nsects):
                    at = offset + 72 + index * 80
                    section, _, address, extent = struct.unpack_from('<16s16sQQ', data, at)
                    reloff, nreloc = struct.unpack_from('<2I', data, at + 56)
                    sections.append({'name': section.rstrip(b'\0').decode(), 'va': address,
                                     'size': extent, 'reloff': reloff, 'nreloc': nreloc})
                self.segments.append({'name': name.rstrip(b'\0').decode(), 'va': va, 'size': vsize,
                                      'fileoff': fileoff, 'filesize': filesize, 'sections': sections})
            offset += length

    def offset(self, va, size):
        matches = [s['fileoff'] + va - s['va'] for s in self.segments
                   if s['va'] <= va and va + size <= s['va'] + s['filesize']]
        if len(matches) != 1:
            raise SystemExit(f'{self.path}: address {va:#x}+{size:#x} is not uniquely backed')
        return matches[0]

    def read(self, va, size):
        return self.blob[self.offset(va, size):][:size]

    def word(self, va):
        return struct.unpack('<Q', self.read(va, 8))[0]

    def table(self):
        """(name, kind, value) in symbol order, because relocations index this table."""
        at = next(offset for command, offset, _ in self.commands if command == LC_SYMTAB)
        symoff, nsyms, stroff, _ = struct.unpack_from('<4I', self.blob, at + 8)
        out = []
        for index in range(nsyms):
            strx, kind, _, _, value = struct.unpack_from('<IBBHQ', self.blob, symoff + index * 16)
            start = stroff + strx
            out.append((self.blob[start:self.blob.index(b'\0', start)].decode('utf-8', 'replace'),
                        kind, value))
        return out

    def symbols(self):
        return {name: value for name, kind, value in self.table() if kind & 0x0e == 0x0e}

    def vtable_names(self, vtable, entries):
        """Symbol of every vtable entry, from the section's UNSIGNED relocations."""
        section = next((s for s in (sec for seg in self.segments for sec in seg['sections'])
                        if s['va'] <= vtable < s['va'] + s['size']), None)
        if section is None:
            raise SystemExit(f'{self.path}: no section holds the vtable at {vtable:#x}')
        table, names = self.table(), {}
        for index in range(section['nreloc']):
            address, info = struct.unpack_from('<2I', self.blob, section['reloff'] + index * 8)
            # r_info: symbolnum:24, pcrel:1, length:2, extern:1, type:4 -> UNSIGNED, 8 bytes
            if info >> 27 & 1 and info >> 28 == 0 and info >> 25 & 3 == 3:
                names[section['va'] + address] = table[info & 0xffffff][0]
        compiled = [names.get(vtable + 16 + index * 8, '') for index in range(entries)]
        missing = [index for index, name in enumerate(compiled) if not name]
        if missing:
            raise SystemExit(f'{self.path}: vtable entries without a relocation: {missing[:8]}')
        return compiled


def decode_vptr(image, pc):
    """The AC2 constructor header: ADRP x8,page / ADD x8,x8,#lo / ADD x8,x8,#16."""
    first, second, third = struct.unpack('<3I', image.read(pc, 12))
    if first & 0x9f00001f != 0x90000008 or second & 0xffc003ff != 0x91000108 or third != 0x91004108:
        raise SystemExit(f'{pc:#x}: not an OSMetaClass constructor header')
    immediate = ((first >> 5) & 0x7ffff) * 4 | ((first >> 29) & 3)
    if immediate & (1 << 20):
        immediate -= 1 << 21
    return (pc & ~4095) + (immediate << 12) + ((second >> 10) & 4095) + 16


def decode_branch(image, pc):
    value = struct.unpack('<I', image.read(pc, 4))[0]
    if value & 0xfc000000 != 0x94000000:
        raise SystemExit(f'{pc:#x}: not a direct BL')
    displacement = value & 0x3ffffff
    return pc + 4 * (displacement - (1 << 26) if displacement & (1 << 25) else displacement)


def verify(image, verbose=True):
    """Prove the anchors in this candidate; return (abstract slots, vtable entries)."""
    vtable = decode_vptr(image, LEGACY_CTOR + 0x0c)
    if decode_branch(image, LEGACY_CTOR + 0x30) != SERVICE_CTOR:
        raise SystemExit('the Legacy constructor does not call the qualified Service constructor')
    if decode_branch(image, LEGACY_DTOR + 0x18) != SERVICE_DTOR:
        raise SystemExit('the Legacy destructor does not call the qualified Service destructor')
    slots = struct.unpack(f'<{LEGACY_SLOTS}Q', image.read(vtable, LEGACY_SLOTS * 8))
    if not all(slots):
        raise SystemExit(f'{vtable:#x}: the 358-entry vtable has a null slot')
    if image.read(vtable + LEGACY_SLOTS * 8, 24) != bytes(24):
        raise SystemExit(f'{vtable:#x}: the vtable is not followed by 24 zero bytes')
    pure = image.symbols().get('___cxa_pure_virtual')
    abstract = [index for index, slot in enumerate(slots) if slot == pure] if pure else []
    if not abstract:
        raise SystemExit('___cxa_pure_virtual is not in the candidate symbol table: cannot '
                         'separate the abstract backend leaves from real methods')
    if (image.read(VSYNC_NOTIFY, 16) != bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8')
            or image.read(VSYNC_NOTIFY + 0x110, 4) != bytes.fromhex('08ed4af9')
            or image.read(VSYNC_NOTIFY + 0x13c, 16) != bytes.fromhex('e2230091c3008052240080521684ff97')
            or image.read(VSYNC_NOTIFY - 0x764, 4) != bytes.fromhex('0ab182d2')):
        raise SystemExit(f'{VSYNC_NOTIFY:#x}: original vsync sender signature mismatch')
    if (image.read(SET_REFRESH_PROPS, 16) != bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8')
            or image.read(SET_REFRESH_PROPS + 0x19c, 16) != bytes.fromhex('086540f90173ff90218c0c9100013fd6')):
        raise SystemExit(f'{SET_REFRESH_PROPS:#x}: original setDisplayRefreshProperties signature mismatch')
    if verbose:
        print(f'  legacy vtable: {vtable:#x} ({LEGACY_SLOTS} entries)')
        print(f'  constructor chain: {LEGACY_CTOR:#x} -> {SERVICE_CTOR:#x}')
        print(f'  destructor chain: {LEGACY_DTOR:#x} -> {SERVICE_DTOR:#x}')
        print(f'  vsync notify: {VSYNC_NOTIFY:#x}; set refresh properties: {SET_REFRESH_PROPS:#x}')
        print(f'  abstract slots: {abstract}')
    return abstract, slots


def roster_header(abstract):
    """The ABI roster the component expects; the reference board generates the same."""
    named = {
        184: 'virtual bool isMainDisplay();',
        188: 'virtual IOReturn getDotPitch(uint32_t *);',
        213: 'virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;',
        249: 'virtual void getDisplayDimensions(uint32_t *,uint32_t *);',
        288: 'virtual bool startHardware();',
        290: 'virtual void kickSwapQueue();',
        295: 'virtual void completeCurrentSwap();',
        296: 'virtual bool validateSwap(const OriginalLegacySwapRequest *);',
        211: 'virtual void opaque211(uint32_t,void *,uint32_t);',
        306: 'virtual IOReturn opaque306(void *,bool);',
        301: 'virtual bool getRefreshAttributes(uint64_t *,bool);',
        337: 'virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;',
        # Slot 344: (this, unsigned long powerState, IOService *), IOReturn. 21H461
        # 0xfffffff005797224 stores x1 to this+0x16dc (w9) and never reads x2's value;
        # the audit's request_power_change alias, not the IOService setPowerState slot.
        344: 'virtual IOReturn request_power_change(unsigned long,IOService *);',
        345: 'virtual bool isTimingEnabled()=0;',
        # Slot 346: void (this), no arguments, void result. 21H461 0xfffffff00578a428
        # is called from swap_wait_gated (0xfffffff00578c2b0) with x0 only.
        346: 'virtual void clearUpSwapQueueGated();',
        354: 'virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);',
    }
    text = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated by dagu-gop-display.py from the anchors verified in this board\'s',
        '// kernel candidate. Opaque storage for the exact original class: the retained',
        '// original metadata supplies its full Framebuffer/Service ancestry.',
        '#pragma once',
        '#include <IOKit/IOService.h>',
        '#include <libkern/libkern.h>',
        'struct OriginalLegacySwapRequest;',
        '// Original state request: skip/requested and skip/powered word pairs, then the flag.',
        'struct OriginalLegacyStateRequest '
        '{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};',
        '// Original field offsets, carried from the 21H461 audit (not re-derived here).',
        'static constexpr unsigned kLegacyVsyncClients=5592;',
        'static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,'
        'kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2624;',
        '#define NATIVE_LEGACY_LEAVES(LEAF) '
        + ' '.join(f'LEAF({index})' for index in abstract if index not in named),
        'class IOMobileFramebufferLegacy : public IOService {',
        ' OSDeclareAbstractStructors(IOMobileFramebufferLegacy)',
        f' unsigned char originalPrivate[0x{LEGACY_INSTANCE_BYTES:x}-sizeof(IOService)];',
        'public:',
        ' void installBootDimensions(uint32_t width,uint32_t height) {',
        '  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;',
        '  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;',
        ' }',
        ' const OriginalLegacySwapRequest *pendingSwapRequest() const {',
        '  const OriginalLegacySwapRequest *request=nullptr;',
        '  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));'
        'return request;',
        ' }',
        ' const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {',
        '  const OriginalLegacySwapRequest *next=nullptr;',
        '  if(request)memcpy(&next,reinterpret_cast<const unsigned char *>(request)+2960,sizeof(next));',
        '  return next;',
        ' }',
        ' // Base current swap (fPendingSwap, +5472) and the second TAILQ head (+5496)',
        ' // that clear_up_swap_queue_gated reads: +0x1560, +0x1568 and +0x1578 in slot 346.',
        ' const OriginalLegacySwapRequest *currentSwapRequest() const {',
        '  const OriginalLegacySwapRequest *request=nullptr;',
        '  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5472,sizeof(request));',
        '  return request;',
        ' }',
        ' const OriginalLegacySwapRequest *secondarySwapQueueHead() const {',
        '  const OriginalLegacySwapRequest *request=nullptr;',
        '  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5496,sizeof(request));',
        '  return request;',
        ' }',
        ' // The pending head moves to the current slot only when it really is the head',
        ' // (head at +5480, tail pointer at +5488, next at +2960, previous link at +2968).',
        ' bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {',
        '  auto self=reinterpret_cast<unsigned char *>(this);',
        '  auto bytes=reinterpret_cast<const unsigned char *>(request);',
        '  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;',
        '  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);',
        '  if(!request || current || head!=request)return false;',
        '  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);',
        '  if(previous!=self+5480)return false;',
        '  if(next) {',
        '   const void *link=self+5480;',
        '   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,'
        '&link,8);',
        '  } else if(tail!=bytes+2960)return false;',
        '  memcpy(self+5472,&request,8);',
        '  if(next) {memcpy(self+5480,&next,8);}',
        '  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);'
        'memcpy(self+5488,&emptyTail,8);}',
        '  return true;',
        ' }',
        ' void free() override;',
        ' bool init(OSDictionary *properties=nullptr) override;',
        ' IOReturn setProperties(OSObject *) override;',
        ' void systemWillShutdown(IOOptionBits) override;',
        ' IOService *probe(IOService *,SInt32 *) override;',
        ' bool start(IOService *) override;',
        ' void stop(IOService *) override;',
        ' IOWorkLoop *getWorkLoop() const override;',
        ' IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;',
        ' IOReturn setPowerState(unsigned long,IOService *) override;',
    ]
    for index in range(168, LEGACY_SLOTS):
        if index in named:
            text.append(' ' + named[index])
        elif index in abstract:
            text.append(f' virtual __attribute__((noreturn)) void opaque{index}()=0;')
        else:
            text.append(f' virtual __attribute__((deprecated("Unclassified ABI: never call from'
                        f' source"))) void opaque{index}();')
    text += ['};',
             f'static_assert(sizeof(IOMobileFramebufferLegacy)==0x{LEGACY_INSTANCE_BYTES:x},'
             '"Actual original instance extent");']
    return '\n'.join(text) + '\n'


def prove_layer(mangled, funcs):
    """Prove the header put DaguHidInput's own entries exactly where the original's are.

    funcs are the names vtable_names() reads out of the compiled object, so this is the compiler's
    own answer: any deviation in the declaration above (a method that is not an override, a missing
    const, the abstract slot not abstract) shows up here as a shifted or extra own entry, and the
    build stops before a single address is bound.
    """
    own = [index for index, name in enumerate(funcs)
           if name.startswith((f'__ZN{mangled}', f'__ZNK{mangled}'))]
    if own != HID_EXPECTED_OWNED_SLOTS:
        raise SystemExit(f'{HID_SUBCLASS} owns vtable slots {own}, expected '
                         f'{HID_EXPECTED_OWNED_SLOTS}: <IOKit/hid/IOHIDDevice.h> no longer matches '
                         'the 21H461 original class')
    return own


def verify_hid(image):
    """Prove the 21H461 IOHIDDevice anchors; return the vtable pointer and its (prelink-slid) slots."""
    vtable = HID_VTABLE_PTR - 16
    table = image.read(HID_VTABLE_PTR, HID_SLOTS * 8)
    slots = struct.unpack(f'<{HID_SLOTS}Q', table)
    if not all(slots):
        raise SystemExit(f'{HID_VTABLE_PTR:#x}: the {HID_SLOTS}-entry IOHIDDevice vtable has a null slot')
    if image.read(HID_VTABLE_PTR + HID_SLOTS * 8, 24) != bytes(24):
        raise SystemExit(f'{HID_VTABLE_PTR:#x}: the IOHIDDevice vtable is not followed by 24 zero bytes')
    pure = slots[HID_ABSTRACT_SLOTS[0]]
    abstract = [index for index, slot in enumerate(slots) if slot == pure]
    if abstract != HID_ABSTRACT_SLOTS:
        raise SystemExit(f'unexpected IOHIDDevice abstract slots: {abstract}')
    # The class's own constructors sit where its vtable says they do: slot 0 is the complete-object
    # C2, slot 1 the base-object C2 one entry later. The C2 publishes the vtable this audit reads
    # (ADRP its page, then the STR of vtable+16), so the slots come from the class's own code and
    # not from whatever the kernel patched afterwards.
    if slots[0] != HID_CTOR + 0x24 or slots[1] != HID_DTOR + 0x08:
        raise SystemExit(f'IOHIDDevice vtable slots 0/1 are not the C2 of {HID_CTOR:#x} and the D2 of '
                         f'{HID_DTOR:#x}')
    if image.read(HID_CTOR + 0x10, 8) != bytes.fromhex('08011791080000f9'):
        raise SystemExit(f'{HID_CTOR:#x}: the constructor does not store {HID_VTABLE_PTR:#x}')
    if image.read(HID_CTOR, 12)[:8] != bytes.fromhex('fd7bbfa9fd030091'):
        raise SystemExit(f'{HID_CTOR:#x}: not the frame-headed OSMetaClass constructor (C2)')
    if image.read(HID_DTOR + 0x18, 8) != bytes.fromhex('fd7bbfa9fd030091'):
        raise SystemExit(f'{HID_DTOR:#x}: not the frame-headed OSMetaClass destructor (D2)')
    if image.read(HID_CTOR + 0x20, 4) != struct.pack('<I', 0x1400d928):
        raise SystemExit(f'{HID_CTOR:#x}: the constructor does not tail to {SERVICE_CTOR:#x}')
    if struct.unpack('<I', image.read(HID_DTOR, 4))[0] & 0xfc000000 != 0x14000000:
        raise SystemExit(f'{HID_DTOR:#x}: the destructor does not tail to the Service destructor')
    # handleStart/handleReport carry the report-descriptor and report ABIs this binding assumes.
    report = bytes.fromhex('680240f908a142f9e00313aae10314aa00013fd6680240f9603d003608d142f9'
                           'e1630091e00313aa00013fd6a02d0035e00f40f9')
    if image.read(HID_CTOR + 0x5f4, len(report)) != report:
        raise SystemExit('IOHIDDevice handleStart / report-descriptor ABI mismatch')
    handle = bytes.fromhex('680240f9081543f9e00313aae20316aae30315aae40314aa00013fd6')
    if slots[181] != 0xfffffff004add0c4 or image.read(slots[181] + 0x4c, len(handle)) != handle:
        raise SystemExit('IOHIDDevice handleReport ABI mismatch')
    return vtable, slots


def segment_va(image, name):
    """The load address of a named segment, or None when this image has no such segment."""
    for segment in image.segments:
        if segment['name'] == name:
            return segment['va']
    return None


def prelink_shift(candidate, factory):
    """How far this build moved the whole prelinked-kext block away from the factory kernelcache.

    The prelink is relocated as one rigid block: every prelinked segment keeps its offset inside
    the block, so one delta has to explain all of them at once. A build that moved only some of
    them would mean the factory anchors cannot be rebased by a single displacement, which is the
    one assumption this audit is allowed to make; anything else stops the build.
    """
    names = ('__PRELINK_TEXT', '__PLK_TEXT_EXEC', '__PRELINK_DATA', '__PLK_DATA_CONST')
    deltas = set()
    for name in names:
        candidate_va, factory_va = segment_va(candidate, name), segment_va(factory, name)
        if candidate_va is None or factory_va is None:
            raise SystemExit(f'{name}: missing from the candidate or the factory kernelcache; the '
                             'ambient-light anchor cannot be rebased onto this build')
        deltas.add(candidate_va - factory_va)
    if len(deltas) != 1:
        raise SystemExit('the prelinked kext block is not one rigid relocation: segment deltas '
                         f'{sorted(deltas)}')
    return deltas.pop()


def als_fingerprint(image, at, where, expected_target):
    """Prove the 21H461 ambient-light dispatcher at `at` in `image`, instruction by instruction.

    The three calls the original makes in order: the BL that builds the
    kIOHIDEventTypeAmbientLightSensor (12) event, the vtable load of IOHIDEventService slot 198
    (dispatchEvent) and the vtable load of OSObject slot 5 (release). Asserting the encoding rather
    than only the call target is what makes a recompiled or moved function a build error instead of
    an address that merely looks plausible.
    """
    prologue = struct.unpack('<3I', image.read(at, 12))
    if prologue != ALS_PROLOGUE:
        raise SystemExit(f'{where}: {at:#x} is not the ambient-light dispatcher prologue '
                         f'{prologue!r}, want {ALS_PROLOGUE!r}')
    call = struct.unpack('<I', image.read(at + ALS_DISPATCH_CALL, 4))[0]
    if call != ALS_DISPATCH_CALL_WORD:
        raise SystemExit(f'{where}: {at + ALS_DISPATCH_CALL:#x} is not the BL that builds the '
                         f'type-12 event (0x{call:08x}, want 0x{ALS_DISPATCH_CALL_WORD:08x})')
    slot = struct.unpack('<I', image.read(at + ALS_DISPATCH_SLOT, 4))[0]
    if slot != ALS_DISPATCH_SLOT_WORD:
        raise SystemExit(f'{where}: {at + ALS_DISPATCH_SLOT:#x} is not ldr x8,[x8,#0x630] / '
                         f'dispatchEvent slot 198 (0x{slot:08x}, '
                         f'want 0x{ALS_DISPATCH_SLOT_WORD:08x})')
    release = struct.unpack('<I', image.read(at + ALS_RELEASE_SLOT, 4))[0]
    if release != ALS_RELEASE_SLOT_WORD:
        raise SystemExit(f'{where}: {at + ALS_RELEASE_SLOT:#x} is not ldr x1,[x8,#0x28] / '
                         f'release slot 5 (0x{release:08x}, '
                         f'want 0x{ALS_RELEASE_SLOT_WORD:08x})')
    target = decode_branch(image, at + ALS_DISPATCH_CALL)
    if target != expected_target:
        raise SystemExit(f'{where}: the event constructor call at {at + ALS_DISPATCH_CALL:#x} '
                         f'lands on {target:#x}, want {expected_target:#x}')


def verify_als(candidate, kernelcache):
    """Prove the 21H461 ambient-light dispatcher; return the address this build must bind.

    Two proofs, both required before a byte is bound:

      * the factory kernelcache at the qualified anchor 0xfffffff005b036c8 -- this says *which*
        function the binding means, down to the three instructions that build, dispatch and release
        the type-12 event;
      * this board's own candidate at that anchor rebased by prelink_shift() -- this is the address
        the board actually boots, and the very same instructions are asserted there too.

    The rebase is not cosmetic: the factory cache keeps its prelinked kexts at
    0xfffffff005920000 while this build links the same block somewhere else, so the factory address
    on its own would point into __PLK_DATA_CONST on the board. Binding the rebased address without
    the candidate-side fingerprint would be the same guess with a different constant, which is
    exactly what this function exists to refuse.
    """
    factory = MachO(kernelcache)
    als_fingerprint(factory, ALS_DISPATCH, str(kernelcache), ALS_EVENT_CREATE)
    shift = prelink_shift(candidate, factory)
    bound = ALS_DISPATCH + shift
    als_fingerprint(candidate, bound, str(candidate.path), ALS_EVENT_CREATE + shift)
    print(f'  ALS dispatch: {ALS_DISPATCH:#x} (factory kernelcache) -> {bound:#x} '
          f'(this build; prelinked kext block moved by {shift:+#x})')
    return bound


def find_kernelcache(candidate, explicit):
    """The decompressed 21H461 kernelcache the prelinked kexts were extracted from.

    `--kernelcache` wins; otherwise the workspace's extraction output
    (out/ipsw/<build>/kernelcache.decompressed) is searched from the candidate upwards and from the
    repository root. It is a hard requirement: the ALS anchor is a factory address, and neither its
    identity nor the rebase onto this build can be proven without the factory image.
    """
    if explicit:
        path = Path(explicit).resolve()
        if not path.is_file():
            raise SystemExit(f'--kernelcache {path}: not a file')
        return path
    roots = list(candidate.path.parents)[:8] + [Path.cwd(), Path(__file__).resolve().parents[2]]
    for root in roots:
        for pattern in ('out/ipsw/*/kernelcache.decompressed',
                        'inputs/ipsw/*/kernelcache.decompressed'):
            matches = sorted(root.glob(pattern))
            if matches:
                return matches[0].resolve()
    raise SystemExit('decompressed kernelcache not found '
                     '(out/ipsw/*/kernelcache.decompressed): the 21H461 ambient-light dispatcher '
                     f'({ALS_DISPATCH:#x}) cannot be proven without it -- pass --kernelcache, or '
                     'extract the IPSW again')


def hid_roster_header():
    """The 21H461 IOHIDDevice header, as the reference board's own audit writes it.

    Faithful to the original classes' declaration rather than merely to the slot count: the
    IOService layer is declared exactly as IOService declares it (that is what makes the compiler
    put the same members in the same slots), and the class's own entries 168..206 are named from
    this audit. hid_bindings() then proves it on the compiled subclass: its own entries land on the
    original's slots and every inherited name it emits is the address this candidate exports.
    """
    text = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated by dagu-gop-display.py from the iPadOS 17 / 21H461 IOHIDDevice audited in',
        "// this board's kernel candidate: 207 vtable slots, abstract slot 180 (report descriptor),",
        '// instance extent 0xd0, own entries 168..206. Declares exactly the original class, so the',
        '// compiler reproduces the prelinked vtable layout (proved on every run).',
        '#pragma once',
        '#include <IOKit/IOService.h>',
        '#include <IOKit/IOMemoryDescriptor.h>',
        'enum IOHIDReportType : unsigned int',
        '{',
        ' kIOHIDReportTypeInput = 0, kIOHIDReportTypeOutput, kIOHIDReportTypeFeature,',
        ' kIOHIDReportTypeCount',
        '};',
        'class IOHIDDevice : public IOService',
        '{',
        ' OSDeclareAbstractStructors(IOHIDDevice);',
        ' unsigned char originalPrivate[0xd0 - sizeof(IOService)];',
        'public:',
        ' using IOService::setProperty;',
        ' IOReturn Dispatch(IORPC) override;',
        ' void free() override;',
        ' bool init(OSDictionary *properties = nullptr) override;',
        ' bool setProperty(const OSSymbol *, OSObject *) override;',
        ' bool willTerminate(IOService *, IOOptionBits) override;',
        ' IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;',
        ' IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;',
        ' bool start(IOService *) override;',
        ' void stop(IOService *) override;',
        ' bool handleOpen(IOService *, IOOptionBits, void *) override;',
        ' void handleClose(IOService *, IOOptionBits) override;',
        ' bool handleIsOpen(const IOService *) const override;',
        ' bool matchPropertyTable(OSDictionary *, SInt32 *) override;',
        ' IOReturn message(UInt32, IOService *, void *) override;',
        ' IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;',
    ]
    for index in range(168, HID_SLOTS):
        if index == 171:
            text.append(' virtual OSString *newTransportString() const;')
        elif index == 173:
            text.append(' virtual OSString *newProductString() const;')
        elif index in HID_ABSTRACT_SLOTS:
            text.append(' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const = 0;')
        elif index == 181:
            text.append(' virtual IOReturn handleReport(IOMemoryDescriptor *, unsigned, IOOptionBits);')
        else:
            text.append(f' virtual __attribute__((deprecated("Unqualified prototype: never call from'
                        f' source"))) void opaque{index}();')
    text += ['};',
             f'static_assert(sizeof(IOHIDDevice) == 0x{HID_INSTANCE_BYTES:x},'
             ' "Original device instance size");']
    return '\n'.join(text) + '\n'


def write_hid_header(out):
    """Write out/IOKit/hid/IOHIDDevice.h, the header the touch compile picks up through -I out."""
    path = out / 'IOKit/hid/IOHIDDevice.h'
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(hid_roster_header(), encoding='utf-8')
    print(f'  IOHIDDevice header: {path} (21H461 declaration, {HID_SLOTS} slots)')
    return path


def hid_bindings(image, slots, obj):
    """Bind IOHIDDevice through DaguHidInput's own vtable, exactly as build_bindings does.

    Only symbols of the retained original class are bound: the 149 entries the device inherits from
    IOService/OSObject are defined by the kernel itself, so binding them would duplicate a definition
    (the linker rejects that). Those slots are *checked* against this board's own symbol table
    instead, which is what proves the header reproduced the original's layout: every inherited name
    the compiler emitted has to be exactly the address the candidate exports for that slot.
    """
    symbols = obj.symbols()
    mangled = f'{len(HID_SUBCLASS)}{HID_SUBCLASS}'
    if not any(f'ZTV{mangled}' in name for name in symbols):
        raise SystemExit(f'{HID_SUBCLASS}: no own vtable in the object (class renamed?)')
    compiled = obj.vtable_names(symbols[f'__ZTV{mangled}'], HID_SLOTS)
    own = prove_layer(mangled, compiled)
    known = image.symbols()

    bindings = {'__ZTV11IOHIDDevice': HID_VTABLE_PTR - 16,
                '__ZN11IOHIDDeviceC2EPK11OSMetaClass': HID_CTOR,
                '__ZN11IOHIDDeviceD2Ev': HID_DTOR,
                '__ZN11IOHIDDevice10gMetaClassE': HID_METACLASS}
    inherited, bound, mismatched, unknown = 0, 0, [], []
    for index, name in enumerate(compiled):
        if index in own or index in HID_ABSTRACT_SLOTS:
            continue
        if '11IOHIDDevice' in name:
            bindings[name] = slots[index]
            bound += 1
        elif name in known:
            if known[name] != slots[index]:
                mismatched.append(f'{name} (slot {index})')
            inherited += 1
        else:
            unknown.append(f'{name} (slot {index})')
    if mismatched:
        raise SystemExit('inherited slot disagrees with the kernel: ' + ', '.join(mismatched[:4]))
    if unknown:
        raise SystemExit('vtable slots with unknown provenance: ' + ', '.join(unknown[:4]))
    undefined = {name for name, kind, _ in obj.table()
                 if not kind & 0x0e and name and '11IOHIDDevice' in name}
    unbound = sorted(undefined - set(bindings))
    if unbound:
        raise SystemExit('original-family imports without a verified slot: ' + ', '.join(unbound[:6]))
    print(f'  IOHIDDevice methods bound: {bound}; inherited native slots checked: {inherited}')
    return bindings


def build_bindings(image, abstract, slots, obj):
    """Bind every original-family method through the compiler's own vtable.

    Only symbols of the retained original class are bound: the methods the roster
    inherits from IOService are defined by the kernel itself, so binding them would
    duplicate a definition (the linker rejects that). Those slots are *checked*
    against the candidate's own symbol table instead.
    """
    vtable = decode_vptr(image, LEGACY_CTOR + 0x0c)
    compiled = obj.vtable_names(obj.symbols()['__ZTV19NativeLegacyDisplay'], LEGACY_SLOTS)
    known = image.symbols()
    bindings = dict(FIXED_BINDINGS)
    bindings['__ZTV25IOMobileFramebufferLegacy'] = vtable - 16
    inherited, native, unknown, mismatched = 0, 0, [], []
    for index, name in enumerate(compiled):
        if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
            continue
        if index in abstract:
            continue
        if '25IOMobileFramebufferLegacy' in name:
            bindings[name] = slots[index]
            inherited += 1
        elif name in known:
            if known[name] != slots[index]:
                mismatched.append(f'{name} (slot {index})')
            native += 1
        else:
            unknown.append(f'{name} (slot {index})')
    if mismatched:
        raise SystemExit('inherited native slot disagrees with the kernel: ' + ', '.join(mismatched[:4]))
    if unknown:
        raise SystemExit('vtable slots with unknown provenance: ' + ', '.join(unknown[:4]))
    undefined = {name for name, kind, _ in obj.table() if not kind & 0x0e and name}
    unbound = sorted(name for name in undefined
                     if '25IOMobileFramebufferLegacy' in name and name not in bindings)
    if unbound:
        raise SystemExit('original-family imports without a verified slot: ' + ', '.join(unbound[:6]))
    print(f'  original methods bound: {inherited}; inherited native slots checked: {native}')
    return bindings


def bindings_assembly(bindings):
    lines = ['// Generated by dagu-gop-display.py: content-verified original addresses.',
             '.text']
    for name, value in sorted(bindings.items()):
        lines += [f'.globl {name}', f'.set {name}, {value:#x}']
    return '\n'.join(lines) + '\n'


def compile_recipe(tree, source, destination, extra):
    """Reuse one XNU compile record; the reference board does exactly this."""
    record = json.loads((tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit'
                               '/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    arguments, command, index = record['arguments'], [], 0
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(destination)]
            index += 1
        elif value in ('-MF', '-MJ'):
            index += 1
        elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
            index += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            command.append(value)
        index += 1
    command += ['-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', *extra]
    print('  compiling', Path(source).name)
    result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True)
    (Path(destination).parent / (Path(destination).stem + '-compile.log')).write_text(
        (result.stdout or '') + (result.stderr or ''))
    if result.returncode:
        raise SystemExit(f'{Path(source).name} failed:\n' + (result.stderr or '')[-4000:])


def report_key(path, tree):
    """The kernel build re-hashes `root/name` (build-xnu-4k-baseline.sh:690-692)."""
    resolved, root = Path(path).resolve(), tree.resolve()
    try:
        return str(resolved.relative_to(root))
    except ValueError:
        return str(resolved)


def find_candidate(tree, explicit):
    paths = [Path(explicit)] if explicit else [tree.parent / 'kernel/kernel.macho',
                                               Path.cwd() / 'kernel/kernel.macho']
    for path in paths:
        if path.is_file():
            return path.resolve()
    raise SystemExit('kernel candidate not found; pass --candidate '
                     'out/<device>/<os profile>/<config>/kernel/kernel.macho')


def apply_board_patches(component, out):
    """Compile from this board's patched copy, never from the official tree.

    tree/drivers/GopFramebuffer is a symlink into the UniXNU checkout and that checkout
    takes no modifications, so the sources are copied into the build tree here and
    patched in place. The copy stays inside the tree, which is what report_key() needs:
    build-xnu-4k-baseline.sh:690-692 re-hashes `tree/source_sha256[name]` after linking,
    so every recorded path has to be the one that was actually compiled.
    """
    source = component.resolve()
    destination = out / 'component-src'
    if destination.resolve() == source:
        return source
    device = (Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE')
              else Path(__file__).resolve().parents[2])
    patches = [device / 'patches' / name for name in BOARD_PATCHES]
    missing = [str(patch) for patch in patches if not patch.is_file()]
    if missing:
        raise SystemExit('board display patches missing: ' + ', '.join(missing))
    tool = shutil.which('patch')
    if not tool:
        raise SystemExit("patch not found (it applies this board's display patches)")
    if destination.exists():
        shutil.rmtree(destination)
    shutil.copytree(source, destination)
    for patch in patches:
        applied = subprocess.run([tool, '-p1', '-d', str(destination), '-i', str(patch)],
                                 capture_output=True, text=True)
        if applied.returncode != 0:
            raise SystemExit(f'{patch.name} did not apply to {source}:\n'
                             f'{applied.stdout}{applied.stderr}')
    print(f'  component source: {destination} '
          f'(patched: {", ".join(patch.name for patch in patches)})')
    return destination


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--directory', type=Path, help='output (default build/native-legacy-display)')
    parser.add_argument('--candidate', type=Path, help='this board\'s kernel.macho')
    parser.add_argument('--component', type=Path,
                        help='GopFramebuffer checkout (default tree/drivers/GopFramebuffer)')
    parser.add_argument('--glue', type=Path,
                        help='board glue translation unit (default <device>/package/drivers/Display/DaguDisplayGlue.cpp)')
    parser.add_argument('--with-presenter', action='store_true',
                        help='also build NativeGOPPresenter.cpp (frame hand-off, GPU paths off)')
    parser.add_argument('--audit', action='store_true', help='verify anchors and print them only')
    parser.add_argument('--kernelcache', type=Path,
                        help='decompressed 21H461 kernelcache the prelinked kexts came from '
                             '(default: out/ipsw/*/kernelcache.decompressed)')
    parser.add_argument('--keep-objects', action='store_true')
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / 'build/xnu/ios-obj').is_dir():
        raise SystemExit('run from the build tree (out/<device>/<os>/<config>/tree)')
    candidate = find_candidate(tree, args.candidate)
    component = (args.component or tree / 'drivers/GopFramebuffer').resolve()
    print(f'dagu display: candidate {candidate}')

    image = MachO(candidate)
    abstract, slots = verify(image)
    # The original IOHIDDevice the prelinked com.apple.iokit.IOHIDFamily implements, audited in the
    # same candidate (the touch digitizer subclasses it without any macOS/iPhoneOS SDK header).
    hid_vtable, hid_slots = verify_hid(image)
    # The original ambient-light dispatcher dagu's CoreBrightness bridge calls: proven in the
    # factory kernelcache and again, rebased, in this candidate (see verify_als).
    kernelcache = find_kernelcache(image, args.kernelcache)
    als_bound = verify_als(image, kernelcache)
    if args.audit:
        print(f'  metaclass object: {LEGACY_GLOBAL:#x} (zero-filled in the image: filled at boot)')
        for name, value in sorted(FIXED_BINDINGS.items()):
            print(f'    {name} = {value:#x}')
        print(f'  IOHIDDevice vtable: {hid_vtable:#x} ({HID_SLOTS} entries, abstract '
              f'{HID_ABSTRACT_SLOTS}), instance 0x{HID_INSTANCE_BYTES:x}')
        print(f'    __ZN11IOHIDDeviceC2EPK11OSMetaClass = {HID_CTOR:#x}')
        print(f'    __ZN11IOHIDDeviceD2Ev = {HID_DTOR:#x}')
        print(f'    __ZN11IOHIDDevice10gMetaClassE = {HID_METACLASS:#x} (zero-filled, filled at load)')
        print(f'    __ZTV11IOHIDDevice = {hid_vtable:#x}')
        print(f'    {ALS_DISPATCH_BINDING} = {als_bound:#x} '
              f'(21H461 {ALS_DISPATCH:#x} rebased; proven in {kernelcache.name})')
        return

    for name in ('NativeLegacyDisplay.cpp', 'NativeLegacyRequest.h', 'NativeGOPWire.h',
                 'NativeHalfCodes.h', 'NativeGpuTrace.h'):
        if not (component / name).is_file():
            raise SystemExit(f'{component / name} missing: select GopFramebuffer in [components] include')

    out = (args.directory or tree / 'build/native-legacy-display').resolve()
    out.mkdir(parents=True, exist_ok=True)
    component = apply_board_patches(component, out)
    objcopy = shutil.which('llvm-objcopy') or next(
        (str(path) for path in (Path.home() / 'llvm-env/bin/llvm-objcopy',
                                Path('/opt/homebrew/opt/llvm/bin/llvm-objcopy'),
                                Path('/usr/local/opt/llvm/bin/llvm-objcopy')) if path.is_file()), None)
    if not objcopy:
        raise SystemExit('llvm-objcopy not found (brew install llvm)')

    header = out / 'OriginalLegacyFramebufferABI.h'
    header.write_text(roster_header(abstract))
    # <IOKit/hid/IOHIDDevice.h> for the touch digitizer, resolved through the touch compile's -I out.
    hid_header = write_hid_header(out)

    # The kernel build runs this script from tree/scripts/dagu, so the device repository
    # has to come from the environment it sets (kernel.py:151) rather than from __file__.
    device = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else None
    glue = (args.glue
            or (device / 'package/drivers/Display/DaguDisplayGlue.cpp' if device else None)
            or Path(__file__).resolve().parents[2] / 'package/drivers/Display/DaguDisplayGlue.cpp')
    if not glue.is_file():
        raise SystemExit(f'{glue} missing: the board glue defines the display hooks the component declares')
    sources = [component / 'NativeLegacyDisplay.cpp']
    if args.with_presenter:
        sources.append(component / 'NativeGOPPresenter.cpp')
    common_dir = (device / 'package/core/Common' if device else
                  Path(__file__).resolve().parents[2] / 'package/core/Common')
    # The backlight and touch drivers no longer carry their own GENI/GCC/TLMM sources or register
    # tables: they include package/soc/Qcom/{geni,clk,pinctrl} by name ("_Qcom/geni/QcomGeniSe.h"),
    # and QcomTlmm.h in turn includes DaguMmio.h as "mmio/DaguMmio.h". Those three roots are what
    # the kernel records use for the same headers, so the archive compiles against the same
    # declarations the kernel links against.
    pkg_dir = common_dir.parent
    # package/ is a two-level tree (core / soc / drivers): keep every layer root on the search path
    # so "core/Common/...", "Common/...", "Qcom/..." and "Video/..." all resolve while the per-TU
    # #include paths are still being normalised.
    package_root = common_dir.parent.parent
    layer_roots = [package_root] + [package_root / layer for layer in ('core', 'soc', 'drivers')]
    layer_extra = [flag for root in layer_roots for flag in ('-I', str(root))]
    board_dir = pkg_dir / 'Board'
    extra = ['-I', str(out), '-I', str(component), '-I', str(tree / '.cache/xnu-work/osfmk')]
    common_extra = extra + ['-I', str(common_dir)] + layer_extra
    glue_extra = common_extra + ['-I', str(pkg_dir), '-I', str(board_dir),
                                 '-I', str(common_dir / 'init')]
    objects = []
    for source in sources:
        obj = out / (source.stem + '.o')
        compile_recipe(tree, source, obj, extra)
        objects.append(obj)
    glue_object = out / (glue.stem + '.o')
    compile_recipe(tree, glue, glue_object, glue_extra)

    # Audit IOHIDDevice vtable layout through a tiny self-contained probe TU (never linked into the
    # archive) so Display stays decoupled from Touch/Sensors while still emitting verified IOHIDDevice
    # .set bindings into original-bindings.o for both Touch and Sensors to link against.
    hid_probe_src = out / 'DaguHidProbe.cpp'
    hid_probe_src.write_text(HID_PROBE_SOURCE)
    hid_probe_obj = out / 'DaguHidProbe.o'
    compile_recipe(tree, hid_probe_src, hid_probe_obj, extra)
    stub_source = out / 'gop-adreno-stubs.cpp'
    stub_source.write_text(ADRENO_STUBS_SOURCE)
    stub_object = out / 'gop-adreno-stubs.o'
    compile_recipe(tree, stub_source, stub_object, extra)

    bindings = build_bindings(image, abstract, slots, MachO(objects[0]))
    hid_bound = hid_bindings(image, hid_slots, MachO(hid_probe_obj))
    bindings.update(hid_bound)
    bindings[ALS_DISPATCH_BINDING] = als_bound
    assembly = out / 'original-bindings.S'
    assembly.write_text(bindings_assembly(bindings))
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-isysroot', sdk, '-c', assembly,
         '-o', out / 'original-bindings.o'])

    late = []
    for obj in objects:
        staged = out / (obj.stem + '.late.o')
        run([objcopy, '--remove-section=__DATA,__mod_init_func',
             f'--globalize-symbol=__GLOBAL__sub_I_{obj.stem}.cpp', obj, staged])
        late.append(staged)

    archive = out / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, out / 'original-bindings.o', *late, glue_object, stub_object])
    if not args.keep_objects:
        for path in late + [out / 'original-bindings.o', *objects, glue_object, hid_probe_obj, stub_object]:
            path.unlink(missing_ok=True)

    tracked = sources + [glue,
                         common_dir / 'types.h', common_dir / 'debug/DebugUtil.h',
                         common_dir / 'debug/DebugTags.def',
                         common_dir / 'init/DaguInitTable.h',
                         stub_source, hid_header,
                         component / 'NativeLegacyRequest.h', component / 'NativeGOPWire.h',
                         component / 'NativeHalfCodes.h', component / 'NativeGpuTrace.h', header]
    report = {
        'archive_sha256': sha256(archive),
        'source_sha256': {report_key(path, tree): sha256(path) for path in tracked if path.is_file()},
        'bindings': {name: hex(value) for name, value in sorted(bindings.items())},
        'virtual_entries': LEGACY_SLOTS,
        'abstract_slots': abstract,
        'hid_virtual_entries': HID_SLOTS,
        'hid_abstract_slots': HID_ABSTRACT_SLOTS,
        'hid_bindings': {name: hex(value) for name, value in sorted(hid_bound.items())},
        'hid_instance_size': HID_INSTANCE_BYTES,
        'als_dispatch': {'factory': hex(ALS_DISPATCH), 'bound': hex(als_bound),
                         'kernelcache': str(kernelcache)},
        'fixed_bindings': {name: hex(value) for name, value in sorted(FIXED_BINDINGS.items())},
        'candidate': str(candidate),
        'candidate_sha256': sha256(candidate),
        'original_instructions_modified': False,
        'runtime_qualified': False,
        'display_published': False,
    }
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'dagu display: {archive} sha256 {report["archive_sha256"]}')
    print('anchors verified; nothing is published and no frame is presented')


if __name__ == '__main__':
    main()
