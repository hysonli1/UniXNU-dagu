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
BOARD_PATCHES = ['dagu-display-frameinfo.patch', 'dagu-display-softguard.patch']

# The upstream display driver calls the Adreno probe/display-watch hooks through
# __attribute__((weak_import)). This board does not select an Adreno component (the GPU
# work is frozen), so the static kernel link still needs definitions for those symbols.
# Weak definitions keep the real driver authoritative if it is ever linked again.
ADRENO_STUBS_SOURCE = r"""
#include <stdint.h>
struct NativeAdrenoSurfaceFenceInfo;
extern "C" {
__attribute__((weak)) bool native_adreno_fences(uint32_t*, uint32_t*) { return false; }
__attribute__((weak)) bool native_adreno_fences_detail(uint32_t*, uint32_t*, uint32_t*) { return false; }
__attribute__((weak)) bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t,
                                                        NativeAdrenoSurfaceFenceInfo*) { return false; }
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
    if verbose:
        print(f'  legacy vtable: {vtable:#x} ({LEGACY_SLOTS} entries)')
        print(f'  constructor chain: {LEGACY_CTOR:#x} -> {SERVICE_CTOR:#x}')
        print(f'  destructor chain: {LEGACY_DTOR:#x} -> {SERVICE_DTOR:#x}')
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
                        help='board glue translation unit (default <device>/package/Display/DaguDisplayGlue.cpp)')
    parser.add_argument('--with-presenter', action='store_true',
                        help='also build NativeGOPPresenter.cpp (frame hand-off, GPU paths off)')
    parser.add_argument('--audit', action='store_true', help='verify anchors and print them only')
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
    if args.audit:
        print(f'  metaclass object: {LEGACY_GLOBAL:#x} (zero-filled in the image: filled at boot)')
        for name, value in sorted(FIXED_BINDINGS.items()):
            print(f'    {name} = {value:#x}')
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

    # The kernel build runs this script from tree/scripts/dagu, so the device repository
    # has to come from the environment it sets (kernel.py:151) rather than from __file__.
    device = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else None
    glue = (args.glue
            or (device / 'package/Display/DaguDisplayGlue.cpp' if device else None)
            or Path(__file__).resolve().parents[2] / 'package/Display/DaguDisplayGlue.cpp')
    if not glue.is_file():
        raise SystemExit(f'{glue} missing: the board glue defines the display hooks the component declares')
    sources = [component / 'NativeLegacyDisplay.cpp']
    if args.with_presenter:
        sources.append(component / 'NativeGOPPresenter.cpp')
    extra = ['-I', str(out), '-I', str(component), '-I', str(tree / '.cache/xnu-work/osfmk')]
    objects = []
    for source in sources:
        obj = out / (source.stem + '.o')
        compile_recipe(tree, source, obj, extra)
        objects.append(obj)
    glue_object = out / (glue.stem + '.o')
    compile_recipe(tree, glue, glue_object, extra)

    keystore_source = tree / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'
    if not keystore_source.is_file():
        raise SystemExit(f'{keystore_source} missing: select AppleKeyStoreState in [components] include')
    keystore_probe = (device / 'package/KeyStore/DaguKeyStoreProbe.cpp' if device else
                      Path(__file__).resolve().parents[2] / 'package/KeyStore/DaguKeyStoreProbe.cpp')
    if not keystore_probe.is_file():
        raise SystemExit(f'{keystore_probe} missing')
    keystore_obj = out / 'NativeKeyStoreEvents.o'
    keystore_late = out / 'NativeKeyStoreEvents.late.o'
    keystore_probe_obj = out / 'DaguKeyStoreProbe.o'
    compile_recipe(tree, keystore_source, keystore_obj, extra)
    compile_recipe(tree, keystore_probe, keystore_probe_obj, extra)
    run([objcopy, '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
         keystore_obj, keystore_late])

    bl_dir = (device / 'package/Backlight' if device else
              Path(__file__).resolve().parents[2] / 'package/Backlight')
    common_dir = (device / 'package/common' if device else
                  Path(__file__).resolve().parents[2] / 'package/common')
    qcom_dir = common_dir / 'qcom'
    bl_geni = bl_dir / 'GeniI2c.c'
    bl_ktz = bl_dir / 'DualKtz8866.cpp'
    bl_svc = bl_dir / 'DaguBacklight.cpp'
    bl_probe = bl_dir / 'DaguBacklightProbe.cpp'
    for bl_src in (bl_geni, bl_ktz, bl_svc, bl_probe):
        if not bl_src.is_file():
            raise SystemExit(f'{bl_src} missing')
    # types.h and DebugUtil/DebugUtil.h are the project's shared headers (same -I
    # the DaguGpuEntry TU and dagu-common.py compile with): types.h resolves as
    # "types.h", the logger as "DebugUtil/DebugUtil.h".
    bl_extra = extra + ['-I', str(bl_dir), '-I', str(common_dir), '-I', str(qcom_dir)]
    bl_geni_obj = out / 'GeniI2c.o'
    bl_ktz_obj = out / 'DualKtz8866.o'
    bl_svc_obj = out / 'DaguBacklight.o'
    bl_svc_late = out / 'DaguBacklight.late.o'
    bl_probe_obj = out / 'DaguBacklightProbe.o'
    compile_recipe(tree, bl_geni, bl_geni_obj, bl_extra)
    compile_recipe(tree, bl_ktz, bl_ktz_obj, bl_extra)
    compile_recipe(tree, bl_svc, bl_svc_obj, bl_extra)
    compile_recipe(tree, bl_probe, bl_probe_obj, bl_extra)
    run([objcopy, '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_DaguBacklight.cpp',
         bl_svc_obj, bl_svc_late])

    stub_source = out / 'gop-adreno-stubs.cpp'
    stub_source.write_text(ADRENO_STUBS_SOURCE)
    stub_object = out / 'gop-adreno-stubs.o'
    compile_recipe(tree, stub_source, stub_object, extra)

    bindings = build_bindings(image, abstract, slots, MachO(objects[0]))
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
    run(['xcrun', 'ar', 'rcs', archive, out / 'original-bindings.o', *late, glue_object,
         keystore_late, keystore_probe_obj,
         bl_geni_obj, bl_ktz_obj, bl_svc_late, bl_probe_obj,
         stub_object])
    if not args.keep_objects:
        for path in late + [out / 'original-bindings.o', *objects, glue_object,
                            keystore_obj, keystore_late, keystore_probe_obj,
                            bl_geni_obj, bl_ktz_obj, bl_svc_obj, bl_svc_late, bl_probe_obj,
                            stub_object]:
            path.unlink(missing_ok=True)

    # The backlight objects also depend on package/common (types.h, DebugUtil.h).
    tracked = sources + [glue, keystore_source, keystore_probe,
                         bl_geni, bl_ktz, bl_svc, bl_probe,
                         common_dir / 'types.h', common_dir / 'DebugUtil/DebugUtil.h',
                         qcom_dir / 'Sm8250Qcom.h',
                         stub_source,
                         component / 'NativeLegacyRequest.h', component / 'NativeGOPWire.h',
                         component / 'NativeHalfCodes.h', component / 'NativeGpuTrace.h', header]
    report = {
        'archive_sha256': sha256(archive),
        'source_sha256': {report_key(path, tree): sha256(path) for path in tracked if path.is_file()},
        'bindings': {name: hex(value) for name, value in sorted(bindings.items())},
        'virtual_entries': LEGACY_SLOTS,
        'abstract_slots': abstract,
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
