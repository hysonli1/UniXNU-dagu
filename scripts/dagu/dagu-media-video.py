#!/usr/bin/env python3
"""dagu-media-video.py -- build libDaguVideo.a (package/drivers/Video) and embed the Venus firmware.

M1 (3/3): the build half of the video decoder. It compiles every kernel translation unit of
package/drivers/Video/, generates the firmware blob, and produces exactly one archive:

    build/dagu-video/libDaguVideo.a        thirteen .o files + the generated assembler object

Entry points (Video is a standalone module: bsd/kern/bsd_init.c weak-imports the single board
hook dagu_board_init_run_bsd() through patches/xnu/dagu-board-bsd-init.patch, whose L3 "video"
manifest entry then calls the init function -- package/drivers/Usb/DaguUsbCdc.cpp weak-imports the
console handler, and nothing in package/drivers/Display/ references this archive):

    dagu_video_module_init(VOID)           Board DaguBoardInit L3 "video" hook (after L3 gpu_bringup)
    dagu_video_handle_command(const CHAR8 *cmd,
                              VOID (*emit)(VOID *ctx, const CHAR8 *str),
                              VOID *ctx)   UsbDagu: the `video.*` console family, returns BOOL

Both are plain extern "C" functions. The console signature is byte-for-byte the same type as
dagu_wifi_handle_command / dagu_bt_handle_command / dagu_audio_handle_command, because they are
cast-free-compatible by construction: one callback type (VOID (*)(VOID *, const CHAR8 *)) and one
return type (BOOL). Nothing here invents a second convention.

Nothing in the kernel refers to those two symbols except the weak imports, so without -force_load
the archive links and does nothing. The board expresses the link hook as one appended value:

    CONFIG_XNU_EXTRA_LD_ARCHIVES  +=  -Wl,-force_load,{tree}/build/dagu-video/libDaguVideo.a

The line lives in configs/dagu_defconfig (next to the dagu-wifi / dagu-bluetooth / dagu-audio rows),
which is a different owner's file: this script prints the exact fragment to append and warns when it
is still absent, but never edits it. The script itself is listed under [kernel].archives in
board.toml, which is the only place a dagu archive builder is wired from.

Two archives, because one of them registers a class
---------------------------------------------------
services/AppleD5500.cpp (the IOKit AppleD5500 / AppleD5500UserClient pair) is deliberately absent from
SOURCES: an IOService metaclass registers from a single __DATA,__mod_init_func slot at early boot, so
it is built by scripts/dagu/dagu-media-video-service.py into
build/dagu-video-service/libDaguVideoService.a and force-loaded beside this archive. Folding it in
here would break gate 2 below or, worse, hide a second registration batch behind a passing build --
check_sources() therefore fails if a CHECKED_SERVICES TU ever appears in SOURCES.

Firmware embedding (the reason this is an assembler pass and not C++)
--------------------------------------------------------------------
package/drivers/Video/firmware/ holds vendor binaries that must never enter git (see its .gitignore):
either the split PAS 9 image `venus.mdt` + `venus.b0N`, or the single-file `venus.mbn`. Both shapes
collapse into one table, `struct DaguVideoFwSegment[]` (include/Iris2FirmwareBlob.h):

    { const char *name; const uint8_t *data; uint32_t size; uint32_t reserved; }

24 bytes per entry, spelled out as `.quad name, .quad data, .long size, .long 0`, so the assembler
layout and the C++ struct agree by construction (the header static_asserts the same numbers). The
bytes land in `__DATA_CONST,__const` via `.incbin`, with absolute source paths -- no vendor byte ever
enters a tracked file, and the generated file is regenerated on every build.

Three shapes are legal and one is not:

  * complete split image  -> seg[0] = venus.mdt, then venus.b00 ... venus.bNN ascending;
  * single image          -> seg[0] = venus.mbn;
  * no firmware at all    -> count = 0, an empty table (the normal case: the blobs are not
                             redistributable and most checkouts do not have them). The kernel then
                             compiles and boots exactly as before, and the driver reports
                             "firmware not compiled in" instead of dying in a PAS 9 call;
  * a *partial* split image (a .mdt with no segments, or segments with no .mdt, and no .mbn) is a
    hard error: embedding half an image can only fail later, in PAS_AUTH_AND_RESET, with a status
    that says nothing about the cause. `--require-firmware` additionally fails a tree with none.

Mach-O details that are easy to get wrong (the reason this mirrors scripts/dagu/dagu-wifi.py):
the section is `__DATA_CONST,__const`, every global carries the Mach-O `_` prefix, the blob data is
`.p2align 12` (page aligned, so a segment can be handed to PAS without a copy), and the assembler
pass takes only the target/sysroot flags of the XNU compile record -- `-std=c++11`, `-Wall` and the
`-D` soup do not belong to an assembler invocation and this repo builds with -Werror.

Gates (each one fails the build rather than the boot)
----------------------------------------------------
1. every staged TU compiles with the XNU compile record's flags, defines and include paths, so the
   objects are bit-comparable with what the kernel would produce;
2. no TU contributes a `__DATA,__mod_init_func` entry or a `__GLOBAL__sub_I_*` symbol: the archive is
   force-loaded, so a static constructor would run in memory nothing has set up yet;
3. no TU *imports* `_kprintf` (AGENTS.md 3.1: never a bare console call). An `_IOLog` import is
   reported rather than failed -- kernel/Iris2Device.cpp owns one tagged "DAGU-VIDEO: " sink, and
   replacing it needs a TAG_VIDEO row in package/core/Common/debug/DebugTags.def, which this package
   does not own;
4. the generated blob object defines the table symbols *and* the per-segment data/name symbols;
5. the archive defines dagu_video_module_init / dagu_video_handle_command as `T`; a missing one is a
   silent null weak import, which the link would never report.

Usage
-----
    python3 scripts/dagu/dagu-media-video.py                 # real build, cwd = build tree
    python3 scripts/dagu/dagu-media-video.py --check-config  # wiring report, needs no kernel tree
    python3 scripts/dagu/dagu-media-video.py --self-test     # host-only: firmware discovery, the .S in
                                                       # three shapes, arm64 + host assembly
    python3 scripts/dagu/dagu-media-video.py --require-firmware
                                                       # build an image that must talk to Venus

`--self-test` is the one mode that runs anywhere: it needs clang and nothing else. It generates the
.S in a temporary directory (never in package/drivers/Video/firmware), assembles it for the real target AND
for the host, links the host copy against a tiny driver that includes the real header, and compares
the printed names/sizes/reserved words/FNV hashes with what it staged -- i.e. it checks the table,
not just that clang accepted the text.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

# One XNU compile record, exactly as the sibling archive builders read it: this is where the flags,
# the defines and the include paths come from, so the objects match the kernel's own conventions.
CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libVideo.a"
OUTPUT_DIR = "build/dagu/obj/Video"

PACKAGE = "package/drivers/Video"

# The kernel translation units, relative to package/drivers/Video. Ordered as the layers stack:
# protocol (hfi) -> stream conversion & codec (codec) -> hardware (core) -> the services layer ->
# the entry point the board glue calls. DaguVideoEntry.cpp is last because it is the only one that
# defines the two weak-imported symbols.
#
# Two things stay out of this list on purpose:
#   * services/AppleD5500.cpp -- the IOKit IOService / IOUserClient pair owns one __mod_init_func
#     slot (its metaclasses register at early boot), so it is built by
#     scripts/dagu/dagu-media-video-service.py into build/dagu-video-service/libDaguVideoService.a.
#     Folding it in here would break gate 2 (zero __mod_init_func) or, worse, hide a second
#     registration batch behind a passing build. CHECKED_SERVICES below makes that a hard error.
#   * DaguVideoEntry.cpp stays last: nothing may precede it with an entry-point definition.
SOURCES = [
    "hfi/Iris2HfiPacket.cpp",
    "hfi/Iris2HfiQueue.cpp",
    "codec/AnnexBConverter.cpp",
    # v144: sel0 的 SPS 解析 + 能力准入（ParseSpsForCodec / AdmitStream /
    # FillCreateDecodeDeviceOutFromSps）。一行实现，被 services/AppleD5500Core.cpp 调用，
    # 所以必须进这个归档，否则内核里是未定义符号。
    "codec/SpsParser.cpp",
    "core/Iris2Power.cpp",
    "core/Iris2Pas.cpp",
    "core/Iris2Smmu.cpp",
    "core/Iris2Device.cpp",
    "codec/H264/Iris2SelfTest.cpp",
    # M5.0 Wave 2: 硬件编码自检（`video.enctest`）。Iris2Device 的编码会话 + 回环解码
    # 都通过它暴露；不把它编进归档，`video.enctest` 在真机上就是未定义符号。
    "codec/H264/Iris2EncSelfTest.cpp",
    "core/Iris2SessionRunner.cpp",
    "services/DaguVideoSurface.cpp",
    "services/AppleD5500Core.cpp",
    # M5.1 Wave 1/2: the M5.1 `,ver=3` paravirtualized-encoder protocol. VtParavirtWire.cpp is the
    # pure wire layer (vtpv header, atoms, bplist, AVCC framing); VtParavirtCore.cpp is the session
    # state machine the VtParavirt user client drives. Both are freestanding C++ with zero IOKit and
    # zero static constructors, so they belong to THIS archive (the zero `__mod_init_func` gate);
    # the IOKit classes themselves live in services/VtParavirtService.cpp, which is built by
    # scripts/dagu/dagu-media-video-service.py and listed in CHECKED_SERVICES below.
    # Codec-level, so they sit before DaguVideoEntry.cpp and after the hardware core they feed.
    "services/VtParavirtWire.cpp",
    "services/VtParavirtCore.cpp",
    "core/DaguVideoEntry.cpp",
]

# TUs whose metaclass registration lives in the IOKit service archive. Listed here so the exclusion
# is asserted instead of remembered: gate 2 below is only meaningful while this archive has none.
# Both service TUs carry one __mod_init_func slot each (they are the 2 objects / 16 bytes of
# build/dagu-video-service/libDaguVideoService.a), so neither may ever appear in SOURCES.
SERVICE_SOURCES = ["services/AppleD5500.cpp", "services/VtParavirtService.cpp"]

# Headers are part of the contract even though the compile does not emit them: a stale header next
# to a fresh .cpp is the one failure mode an object-only gate cannot see.
HEADERS = [
    "include/Iris2FirmwareBlob.h",
    "include/Iris2HfiTypes.h",
    "include/Iris2Regs.h",
    "include/AppleD5500Abi.h",
    "hfi/Iris2HfiPacket.h",
    "hfi/Iris2HfiQueue.h",
    "codec/AnnexBConverter.h",
    # v144: SPS 解析器与能力表的契约头（AppleD5500Core.h 直接 include 它们）。
    "codec/SpsParser.h",
    "codec/VideoCodecCaps.h",
    "codec/H264/Iris2SelfTest1080p.h",
    # M5.0 Wave 2: 编码自检的契约头（EncodeSessionPlan / video.enctest 的选项与结果）。
    "codec/H264/Iris2EncSelfTest.h",
    "core/Iris2BufferCalc.h",
    "core/Iris2SessionRunner.h",
    "services/DaguVideoSurface.h",
    "services/AppleD5500Core.h",
    # M5.1: the wire/state-machine contract headers the two VtParavirt TUs above implement, plus the
    # service's own C entry points (included here so a stale header next to a fresh .cpp -- the one
    # failure mode an object-only gate cannot see -- fails this archive's check too).
    "services/VtParavirtWire.h",
    "services/VtParavirtCore.h",
    "services/VtParavirtService.h",
]

# What the board glue and the console refer to by name. Missing any of these means the archive is
# force-loaded and still dead (the weak imports resolve to 0 and the link says nothing).
REQUIRED = ["_dagu_video_module_init", "_dagu_video_handle_command"]

BLOB_FILE = "DaguVideoFirmwareBlob.S"
BLOB_STEM = "DaguVideoFirmwareBlob"
TABLE_SYMBOL = "_g_dagu_video_fw_segments"
COUNT_SYMBOL = "_g_dagu_video_fw_segment_count"
# Section the .incbin data and the table must land in: read-only after link, never __text, never a
# writable or init section (an initializer there would run before memory exists).
BLOB_SECTION = "__DATA_CONST,__const"
# AGENTS.md 3.1: a module logs through package/core/Common/debug, never a bare console call. A bare
# `_kprintf` import is therefore a hard error. `_IOLog` is *not* fatal here on purpose: kernel/
# Iris2Device.cpp owns one documented sink ("DAGU-VIDEO: " prefix on every line, masks applied before
# the call), which is a tagged console line rather than an untagged kprintf, and routing it through
# DebugUtil needs a TAG_VIDEO row in package/core/Common/debug/DebugTags.def -- a different owner's
# file. The import is reported so the deviation stays visible; flip it into FORBIDDEN_IMPORTS the day
# that row exists.
FORBIDDEN_IMPORTS = ["_kprintf"]
REPORTED_IMPORTS = ["_IOLog"]
MOD_INIT_SECTION = "__mod_init_func"

# ---- firmware staging --------------------------------------------------------------------------
# package/drivers/Video/firmware/ is gitignored except for .gitignore/README.md; see its README for how the
# blobs are extracted from the tablet's own vendor partition. Do not take them from another model:
# PAS images are signed per device and PAS_AUTH_AND_RESET fails closed on a mismatch.
FIRMWARE_DIR = "firmware"
SPLIT_HEADER = "venus.mdt"
SPLIT_SEGMENT = re.compile(r"^venus\.b(\d\d)$")
SINGLE_IMAGE = "venus.mbn"
FIRMWARE_SHAPES = {"split": "venus.mdt + venus.b[0-9][0-9]",
                   "single": "venus.mbn",
                   "none": "no firmware staged (empty table)"}

# ---- the defconfig link hook (printed, not edited: configs/dagu_defconfig is not this script's) --
DEFCONFIG = "configs/dagu_defconfig"
FORCE_LOAD_FRAGMENT = "-Wl,-force_load,{tree}/build/dagu-video/libDaguVideo.a"

# Struct fact the assembler table depends on (include/Iris2FirmwareBlob.h spells them out).
SEGMENT_BYTES = 24
SEGMENT_WORDS = SEGMENT_BYTES // 4


# Imported sink already reported once per build (the note is a deviation, not a per-object error).
g_reported_imports = set()


# ---- firmware discovery ------------------------------------------------------------------------
def collect_firmware(firmware_dir, strict=False):
    """The files of the PAS 9 image in embed order, or [] when nothing is staged.

    Order is the contract: the split image is `venus.mdt` first (the container header the loader
    reads for offsets), then every `venus.bNN` ascending. A missing firmware directory and an empty
    one are the same thing -- the normal state of a clean checkout -- and yield the empty table.

    `strict` turns a *partial* split image into an error instead of silently embedding half of it:
    that combination cannot work at runtime and its PAS status is indistinguishable from a real
    register bug, which is exactly the failure that costs a day. `--require-firmware` uses the same
    switch to reject a tree with no firmware at all (an operator building a release image).
    """
    if not firmware_dir.is_dir():
        return [], "none"
    header = firmware_dir / SPLIT_HEADER
    segments = []
    for path in sorted(firmware_dir.iterdir()):
        match = SPLIT_SEGMENT.match(path.name)
        if match and path.is_file():
            segments.append((int(match.group(1)), path))
    single = firmware_dir / SINGLE_IMAGE
    have_single = single.is_file()
    segments.sort(key=lambda item: item[0])
    if header.is_file() and segments:
        # Primary shape. An .mbn lying next to a complete split image is ignored on purpose: PAS 9 on
        # this SKU consumes the split image, and picking the other one silently would make the log
        # disagree with the firmware the vendor actually ships here.
        return [header] + [path for _, path in segments], "split"
    if have_single:
        # A complete single image is usable on its own, so it wins over split-image leftovers: a
        # half-copied `venus.b0N` next to a valid `venus.mbn` is a legal tree, not a broken one.
        return [single], "single"
    if header.is_file() or segments:
        partial = ", ".join(sorted(p.name for p in [header] + [s[1] for s in segments] if p.is_file()))
        if strict:
            raise SystemExit(f"{firmware_dir}: partial split image ({partial}); stage "
                             f"{SPLIT_HEADER} together with every venus.bNN, or {SINGLE_IMAGE} alone")
        # Not fatal here: leave the empty table, so `--self-test`/`--check-config` can still describe a
        # half-extracted tree. main() re-runs this with strict=True and stops there.
        return [], "none"
    return [], "none"


# ---- the generated assembler file ---------------------------------------------------------------
def _asm_escape(text):
    return text.replace("\\", "\\\\").replace('"', '\\"')


def generate_blob(files, out_dir):
    """Write build/dagu-video/DaguVideoFirmwareBlob.S and return (path, total bytes).

    Empty `files` is not an error: the result is a legal, linkable, zero-entry table whose count is 0.
    Nothing here pins a size or a digest, unlike dagu-wifi.py -- the Venus blobs are not in the tree
    yet and their lengths are per-build vendor facts; the pin belongs in proprietary-files.txt when
    the image lands, and a length/sha256 gate can be added here at the same time.
    """
    out_dir.mkdir(parents=True, exist_ok=True)
    total = sum(path.stat().st_size for path in files) if files else 0
    lines = [
        "/* Generated by scripts/dagu/dagu-media-video.py -- do not edit. */",
        "/* Venus (IRIS2) PAS 9 firmware as __DATA_CONST,__const blobs plus the segment table the */",
        "/* C++ side reads (package/drivers/Video/include/Iris2FirmwareBlob.h). One assembler pass, no C++  */",
        "/* parser, no __DATA,__mod_init_func, and no vendor byte in a tracked file (the .incbin    */",
        "/* paths are absolute and package/drivers/Video/firmware/ is gitignored).                          */",
        "        .section %s" % BLOB_SECTION,
        "",
        "/* struct DaguVideoFwSegment[%d]: { name, data, size, reserved } -- 24 bytes each. */"
        % len(files),
        "        .globl %s" % TABLE_SYMBOL,
        "        .p2align 3",
        "%s:" % TABLE_SYMBOL,
    ]
    for index, path in enumerate(files):
        size = path.stat().st_size
        lines += [
            "        /* [%d] %s (%d bytes) */" % (index, path.name, size),
            "        .quad _dagu_video_fw_name_%d" % index,
            "        .quad _dagu_video_fw_data_%d" % index,
            "        .long %d" % size,
            "        .long 0",
        ]
    if not files:
        # A zero-entry table is a symbol with no bytes: the count follows immediately, so the array
        # is empty (size 0) and `g_dagu_video_fw_segments[0]` is never legal to touch. The header
        # declares the array without a length, so no TU can observe its size.
        lines.append("        /* no firmware staged: count = 0, the table has no entries */")
    lines += [
        "",
        "        .globl %s" % COUNT_SYMBOL,
        "        .p2align 2",
        "%s:" % COUNT_SYMBOL,
        "        .long %d" % len(files),
        "",
    ]
    for index, path in enumerate(files):
        lines += [
            "/* [%d] %s: page aligned so a segment can be handed to PAS without a copy */"
            % (index, path.name),
            "        .globl _dagu_video_fw_data_%d" % index,
            "        .p2align 12",
            "_dagu_video_fw_data_%d:" % index,
            '        .incbin "%s"' % _asm_escape(str(path.resolve())),
            "",
        ]
    for index, path in enumerate(files):
        lines += [
            "/* [%d] %s: the base name a log line prints */" % (index, path.name),
            "        .globl _dagu_video_fw_name_%d" % index,
            "        .p2align 3",
            "_dagu_video_fw_name_%d:" % index,
            '        .asciz "%s"' % _asm_escape(path.name),
            "",
        ]
    generated = out_dir / BLOB_FILE
    generated.write_text("\n".join(lines))
    return generated, total


def blob_symbols(file_count):
    """Every symbol the generated object must define, for the gate in both build and self-test."""
    names = [TABLE_SYMBOL, COUNT_SYMBOL]
    for index in range(file_count):
        names += ["_dagu_video_fw_data_%d" % index, "_dagu_video_fw_name_%d" % index]
    return names


# ---- toolchain ---------------------------------------------------------------------------------
def toolchain_flags(record):
    """The target/sysroot half of an XNU compile record, for an invocation that is not C++.

    The assembler must not inherit `-std=c++11`, `-Wall` or the `-D` soup: clang treats an unused
    `-std=` as a warning and this repository builds with -Werror, so the blob pass takes only the
    flags that describe *what* to build for. `--target=` is the one that matters most: XNU passes the
    platform as `--target=arm64-apple-ios17.0.0`, so a pass that only recognised `-target=` fell back
    to `arm64-apple-darwin` and ld then refused the object ("building for iOS, but linking in object
    file built for macOS"). Keep every spelling and fall back to the iOS triple, never to darwin.
    """
    fallback = ["-target", "arm64-apple-ios" + (os.environ.get("UNIXNU_IOS_VERSION")
                                                 or os.environ.get("IOS_VERSION") or "17.0")]
    if record is None:
        return fallback
    values = record["arguments"]
    kept = []
    index = 0
    while index < len(values):
        value = values[index]
        if value in ("-target", "--target", "-isysroot", "--sysroot", "-march", "-arch",
                     "-miphoneos-version-min"):
            if index + 1 < len(values):
                kept += [value, values[index + 1]]
            index += 2
            continue
        if value.startswith(("-target=", "--target=", "-isysroot=", "--sysroot=",
                             "-miphoneos-version-min=")):
            kept.append(value)
        index += 1
    return kept or fallback


def assemble_blob(source, destination, record=None):
    """Assemble the generated .S. One `clang -c`, which is the whole reason this is assembler.

    `-Wno-incompatible-sysroot` because a `.S` pass has no headers to resolve: when the host has an
    SDKROOT exported, clang warns that the sysroot does not match the iOS target, and that warning is
    noise about a file that does not include anything.
    """
    compiler = "clang"
    if record is not None and record["arguments"]:
        compiler = record["arguments"][0]
    command = [compiler] + toolchain_flags(record) + [
        "-Wno-incompatible-sysroot", "-c", str(source), "-o", str(destination)]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode:
        raise SystemExit("assembling " + source.name + " failed:\n"
                         + (result.stdout or "")[-2000:] + (result.stderr or "")[-2000:])
    return command


def command_for(record, source, destination, extra):
    """Reuse one XNU compile record: same flags, defines and include paths as the kernel build."""
    values = record["arguments"]
    command, index = [], 0
    while index < len(values):
        value = values[index]
        if value == record["file"]:
            command.append(str(source))
        elif value == "-o":
            command += ["-o", str(destination)]
            index += 1
        elif value in ("-MF", "-MJ"):
            index += 1
        elif value == "-Xclang" and values[index + 1].startswith("-W"):
            index += 1
        elif not value.startswith("-W") and value not in ("-MD", "-MP"):
            command.append(value)
        index += 1
    return command + list(extra)


# ---- object inspection -------------------------------------------------------------------------
def section_sizes(obj):
    """Map every section name otool reports for the object to its size in bytes.

    The section table is the only reliable statement about __DATA,__mod_init_func: nm does not print
    section names for an object, so a stray initializer slot would be invisible to a symbol-only check.
    """
    result = subprocess.run(["xcrun", "otool", "-l", str(obj)], capture_output=True, text=True)
    sizes, current = {}, None
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) == 2 and fields[0] == "sectname":
            current = fields[1]
            sizes.setdefault(current, 0)
        elif len(fields) == 2 and fields[0] == "size" and current is not None:
            sizes[current] = int(fields[1], 16)
            current = None
    return sizes


def symbols(target, global_only=True):
    command = ["xcrun", "nm"] + (["-g"] if global_only else []) + [str(target)]
    return subprocess.run(command, capture_output=True, text=True).stdout


def undefined_symbols(target):
    """The undefined references of one object (`nm -u`)."""
    return subprocess.run(["xcrun", "nm", "-u", str(target)], capture_output=True, text=True).stdout


def symbol_type(listing, name):
    """The nm type letter of `name`, preferring a definition ('') when the symbol is absent.

    A defined entry point can also appear as an archive-wide undefined reference, so the question
    this gate asks is "is it defined here as text", and any `T` wins over a `U` of the same name.
    """
    seen = ""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-1] == name:
            if fields[-2] == "T":
                return "T"
            seen = fields[-2]
    return seen


def defines_initializer(listing):
    """True when the object *defines* a __GLOBAL__sub_I_* symbol (an undefined reference does not)."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "__GLOBAL__sub_I" in fields[-1] and fields[-2] != "U":
            return True
    return False


def check_blob_gates(obj, expected):
    """The staging gates for the generated blob object: read-only section, no constructor, symbols."""
    entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
    if entries:
        raise SystemExit(f"{obj.name}: unexpected __DATA,{MOD_INIT_SECTION} ({entries} bytes)")
    listing = symbols(obj, global_only=False)
    if defines_initializer(listing):
        raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")
    missing = [name for name in expected if name not in listing]
    if missing:
        raise SystemExit(f"{obj.name} missing blob symbols: " + ", ".join(missing))


def section_words(obj, segment="__DATA_CONST", sect="__const"):
    """The section contents as little-endian 32-bit words, read out of `otool -s`.

    Used by --self-test to check the *table itself* (size field, reserved word, count) instead of
    trusting that clang accepted the text. One 24-byte entry is six 32-bit words: two 64-bit pointer
    slots (four words, zero and relocated in an object file), then `size` and `reserved`. So the
    interesting words are `entry*6 + 4` (size) and `entry*6 + 5` (reserved), and the count follows the
    table at `6 * entry_count`.
    """
    result = subprocess.run(["xcrun", "otool", "-s", segment, sect, str(obj)],
                            capture_output=True, text=True)
    if result.returncode or "Contents of" not in result.stdout:
        raise SystemExit(f"{obj.name}: no ({segment},{sect}) section: {result.stderr.strip()}")
    words = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if not fields or not fields[0].strip().isdigit():
            continue
        words += [int(field, 16) for field in fields[1:]]
    return words


# ---- build tree / prerequisites ----------------------------------------------------------------
def resolve_device(explicit):
    """The device checkout root, from --checkout or $UNIXNU_DEVICE, fatally if neither is set.

    Archive scripts run with the *build tree* as cwd, which has no package/ directory, so the checkout
    is found through UNIXNU_DEVICE -- the variable the build exports for exactly this, as
    dagu-wifi.py / dagu-charging.py / dagu-sensors.py do.
    """
    if explicit is not None:
        return explicit.resolve()
    value = os.environ.get("UNIXNU_DEVICE")
    if not value:
        raise SystemExit("UNIXNU_DEVICE is not set and --checkout was not given; cannot locate "
                         "package/drivers/Video")
    return Path(value).resolve()


def check_sources(video):
    """Fail on the first missing staged file, naming it: the compile error would be far less clear."""
    for name in SOURCES + SERVICE_SOURCES + HEADERS:
        if not (video / name).is_file():
            raise SystemExit(f"video source missing: {video / name}")
    if not (video / "firmware").is_dir():
        raise SystemExit(f"{video / 'firmware'} missing: it stages the Venus blobs (see its README)")


def force_load_state(device):
    """'present' / 'missing' / 'unknown' for the defconfig force_load row (read-only).

    Not a build gate: configs/dagu_defconfig belongs to the board wiring, and a missing row only
    costs the weak imports resolving to 0 -- a kernel that builds, boots, and has no video. Saying so
    at the end of the build is cheaper than discovering it from `video.status` on the device.
    """
    path = device / DEFCONFIG
    if not path.is_file():
        return "unknown"
    text = path.read_text(errors="replace")
    return "present" if "build/dagu/" + ARCHIVE_NAME in text else "missing"


# ---- modes -------------------------------------------------------------------------------------
def print_config(device, video, firmware):
    """The `--check-config` report: what will be compiled, embedded and linked, and with what."""
    files, shape = firmware
    print(f"DaguVideo sources ({len(SOURCES)}): " + ", ".join(SOURCES))
    print(f"DaguVideo headers ({len(HEADERS)}): " + ", ".join(HEADERS))
    print(f"include paths: {device / 'package'}, {device / 'package/core'}, "
          f"{device / 'package/soc'}, {device / 'package/drivers'}, "
          f"{device / 'package/core/Common'}, {device / 'package/soc/Qcom/smmu'}, "
          f"{video}, {video / 'include'}, {video / 'services'}")
    print(f"firmware dir: {video / FIRMWARE_DIR} ({FIRMWARE_SHAPES[shape]})")
    if files:
        for index, path in enumerate(files):
            print(f"  seg[{index}] {path.name}: {path.stat().st_size} bytes")
        print(f"firmware total: {sum(p.stat().st_size for p in files)} bytes -> {BLOB_SECTION}")
    else:
        print("firmware: none -- the table is empty (count = 0) and the driver reports "
              "'firmware not compiled in'")
    print(f"link plan: xcrun ar rcs {OUTPUT_DIR}/{ARCHIVE_NAME} <{len(SOURCES)} objects + "
          f"{BLOB_STEM}.o>")
    state = force_load_state(device)
    print(f"force_load: {state} in {DEFCONFIG}")
    if state != "present":
        print("  append inside CONFIG_XNU_EXTRA_LD_ARCHIVES: "
              + FORCE_LOAD_FRAGMENT.format(tree="{tree}"))
        print("  (configs/dagu_defconfig is board wiring, not this script's file: the row is printed, "
              "never edited)")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE)")
    parser.add_argument("--directory", type=Path, help=f"output directory (default: {OUTPUT_DIR})")
    parser.add_argument("--check-config", action="store_true",
                        help="validate the source/header/firmware wiring and print the link plan, "
                             "then exit (needs no kernel tree)")
    parser.add_argument("--require-firmware", action="store_true",
                        help="fail instead of embedding an empty table; use when building an image "
                             "that must talk to Venus")
    parser.add_argument("--self-test", action="store_true",
                        help="host-only validation of firmware discovery, the generated .S in every "
                             "shape, and the table layout (needs clang, no kernel tree)")
    args = parser.parse_args()

    if args.self_test:
        return self_test()

    tree = Path.cwd()
    if not args.check_config and not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu); --check-config and --self-test "
                         "do not need it")

    device = resolve_device(args.checkout)
    video = device / PACKAGE
    if not video.is_dir():
        raise SystemExit(f"{video} missing: is {device} the device checkout?")
    check_sources(video)

    files, shape = collect_firmware(video / FIRMWARE_DIR, strict=True)
    if args.require_firmware and not files:
        raise SystemExit(f"--require-firmware: no Venus firmware in {video / FIRMWARE_DIR} "
                         f"(stage {SPLIT_HEADER} + venus.bNN, or {SINGLE_IMAGE})")

    if args.check_config:
        print_config(device, video, (files, shape))
        return

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    archive_dir = args.directory.resolve() if args.directory else (tree / "build/dagu").resolve()
    archive_dir.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)

    # `types.h` resolves as "types.h" from package/core/Common and the logger as "debug/DebugUtil.h";
    # the module's own headers come from package/drivers/Video/include. package/ itself is on the path
    # because the board glue includes "Video/..." -- and because the TUs include siblings by package
    # path rather than by "..". `services` is here for the two services-layer TUs
    # (services/AppleD5500Core.cpp, services/DaguVideoSurface.cpp): AppleD5500Core.h reaches
    # "DaguVideoSurface.h" as a sibling, which needs that directory on the search path; the .cpp
    # files themselves sit right next to their own headers.
    # `package/soc/Qcom/scm`, `package/soc/Qcom/smmu`, and `package/core/Common/mmio` are on the path because
    # core/Iris2Pas.cpp boots through the shared PAS base (QcomMdt/QcomPas/QcomScm) and
    # core/Iris2Smmu.cpp delegates Apps SMMU / 4K LPAE page tables to QcomAppsSmmu + IoSmmuPgtable.
    # Their sources are deliberately NOT in SOURCES: dagu-qcom.py builds package/soc/Qcom/{scm,smmu}
    # into libDaguQcom.a and dagu-common.py builds DaguMmio into libDaguCommon.a (force-loaded once).
    includes = []
    # package/ is a two-level tree: the layer roots keep "core/Common/..." as well as the bare
    # "Common/...", "Qcom/..." and "Video/..." spellings resolving.
    for path in (device / "package", device / "package/core", device / "package/soc",
                 device / "package/drivers",
                 device / "package/core/Common", device / "package/soc/Qcom",
                 device / "package/core/Common/mmio", device / "package/soc/Qcom/scm",
                 device / "package/soc/Qcom/smmu",
                 video, video / "include", video / "hfi", video / "codec", video / "codec/H264", video / "codec/HEVC", video / "core", video / "services"):
        includes += ["-I", str(path)]

    # The firmware blob first: it is an assembler pass with no dependencies on the C++ objects, and
    # generating it before the compiles means a bad path or a partial image fails in the first second.
    generated, total = generate_blob(files, out)
    blob_obj = out / (BLOB_STEM + ".o")
    assemble_blob(generated, blob_obj, record)
    check_blob_gates(blob_obj, blob_symbols(len(files)))

    objects = []
    for name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, video / name, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (Path(name).stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)
    objects.append(blob_obj)

    # ---- gates ---------------------------------------------------------------------------------
    for obj in objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries:
            raise SystemExit(f"{obj.name}: unexpected __DATA,{MOD_INIT_SECTION} ({entries} bytes); "
                             "the archive is force-loaded, so a static constructor would run before "
                             "anything has set up the memory it touches")
        if defines_initializer(symbols(obj, global_only=False)):
            raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")
        imports = undefined_symbols(obj).split()
        for forbidden in FORBIDDEN_IMPORTS:
            if forbidden in imports:
                raise SystemExit(f"{obj.name} imports {forbidden}; video logging must go through a "
                                 "single sink (AGENTS.md 3.1), never a bare console call")
        for reported in REPORTED_IMPORTS:
            if reported in imports and reported not in g_reported_imports:
                g_reported_imports.add(reported)
                print(f"DaguVideo: note: {obj.stem} imports {reported} (package/drivers/Video's own tagged "
                      "'DAGU-VIDEO: ' console sink; AGENTS.md 3.1 would prefer DebugUtil once a "
                      "TAG_VIDEO row exists in package/core/Common/debug/DebugTags.def)")

    # Compile the two IOKit early-init service TUs (each gated for exactly 1 __mod_init_func slot).
    service_objects = []
    for name in SERVICE_SOURCES:
        obj = out / (Path(name).stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, video / name, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (Path(name).stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries != 8:
            raise SystemExit(f"{obj.name}: expected 8 bytes in __DATA,{MOD_INIT_SECTION} (1 slot), got {entries}")
        init_sym = f"__GLOBAL__sub_I_{Path(name).name}"
        if init_sym not in symbols(obj, global_only=False):
            raise SystemExit(f"{obj.name}: missing expected initializer {init_sym}")
        imports = undefined_symbols(obj).split()
        for bad_imp in ("preModLoad", "postModLoad"):
            if any(bad_imp in imp for imp in imports):
                raise SystemExit(f"{obj.name}: forbidden staging import matching {bad_imp}")
        service_objects.append(obj)

    all_objects = objects + service_objects
    archive = archive_dir / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in all_objects], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))
    # Both hooks are weak imports from the board glue. A copy defined here would shadow another
    # archive's, so each must be defined *once*, in this archive, as text.
    for name in REQUIRED:
        if symbol_type(listing, name) != "T":
            raise SystemExit(f"{ARCHIVE_NAME}: {name} is '{symbol_type(listing, name) or 'absent'}' "
                             "not 'T' -- the entry points must be plain extern \"C\" functions")
    blob_listing = symbols(archive)
    for name in blob_symbols(len(files)):
        if name not in blob_listing:
            raise SystemExit(f"{ARCHIVE_NAME} missing firmware symbol: {name}")

    for svc_sym in ("_dagu_video_service_publish", "_dagu_video_enc_service_publish"):
        if svc_sym not in listing:
            raise SystemExit(f"{ARCHIVE_NAME} missing service entry: {svc_sym}")
    print(f"DaguVideo: {archive} ({len(all_objects)} object(s); force-load it, entry points are "
          "reached through a weak import)")
    if files:
        detail = ", ".join(f"{p.name}={p.stat().st_size}" for p in files)
        print(f"DaguVideo firmware: {len(files)} segment(s), {total} bytes in {BLOB_SECTION} "
              f"({FIRMWARE_SHAPES[shape]}: {detail})")
        print(f"DaguVideo: kernel.macho grows by ~{total / (1024 * 1024):.1f} MiB of firmware")
    else:
        print(f"DaguVideo firmware: none staged ({FIRMWARE_SHAPES[shape]}); count = 0, the driver "
              "will report 'firmware not compiled in'")
    state = force_load_state(device)
    if state != "present":
        print("DaguVideo: " + (f"{DEFCONFIG} does not carry" if state == "missing"
                               else f"cannot read {device / DEFCONFIG} to check")
              + " the force_load row; append this inside CONFIG_XNU_EXTRA_LD_ARCHIVES:")
        print("    " + FORCE_LOAD_FRAGMENT.format(tree="{tree}"))
        print("    (board wiring: printed by this script, owned by configs/dagu_defconfig)")


# ---- --self-test -------------------------------------------------------------------------------
HOST_DRIVER = r"""
#include <cstdio>
#include "Iris2FirmwareBlob.h"

static unsigned long long fnv1a(const unsigned char *data, unsigned size)
{
    unsigned long long hash = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

int main()
{
    std::printf("count %u\n", g_dagu_video_fw_segment_count);
    for (uint32_t i = 0; i < g_dagu_video_fw_segment_count; ++i) {
        const DaguVideoFwSegment &segment = g_dagu_video_fw_segments[i];
        std::printf("seg %u %s %u %u %016llx\n", i,
                    segment.name ? segment.name : "(null)",
                    segment.size, segment.reserved,
                    fnv1a(segment.data, segment.size));
    }
    return 0;
}
"""


def _fnv1a(data):
    """The host driver's hash, computed independently in Python over the staged bytes."""
    value = 0xCBF29CE484222325
    for byte in data:
        value ^= byte
        value = (value * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def _write_driver(work):
    driver = work / "blob_probe.cpp"
    driver.write_text(HOST_DRIVER)
    return driver


def host_link_flags():
    """Linker flags a *host* probe needs on the machine running --self-test.

    This host refuses to exec a freshly linked, completely *unsigned* Mach-O: the child is created
    and then never reaches dyld, so `subprocess.run` blocks forever instead of returning a status
    (first seen on m2-iris2-session-runner, reproduced with a two-line `int main(){}`). ld's ad-hoc
    signature -- `-Wl,-adhoc_codesign`, what Xcode's debug builds emit by default -- makes the probe
    executable again. It is applied only to the host binary this script links and runs; the arm64
    objects that go into the kernel archive are untouched, and a signature is a code directory over
    the same bytes, so the table read-back is unchanged.
    """
    return ["-Wl,-adhoc_codesign"] if sys.platform == "darwin" else []


def _verify_table(obj, files, label):
    """Check the assembled table's own words: per-entry size + reserved, then the count."""
    words = section_words(obj)
    expected_words = SEGMENT_WORDS * len(files) + 1
    if len(words) < expected_words:
        raise SystemExit(f"{label}: {obj.name} __const holds {len(words)} word(s), expected at "
                         f"least {expected_words}")
    for index, path in enumerate(files):
        base = SEGMENT_WORDS * index
        size_word, reserved_word = words[base + 4], words[base + 5]
        if size_word != path.stat().st_size:
            raise SystemExit(f"{label}: {obj.name} seg[{index}] size word {size_word} != "
                             f"{path.stat().st_size} ({path.name})")
        if reserved_word != 0:
            raise SystemExit(f"{label}: {obj.name} seg[{index}] reserved word {reserved_word} != 0")
    count_word = words[SEGMENT_WORDS * len(files)]
    if count_word != len(files):
        raise SystemExit(f"{label}: {obj.name} count word {count_word} != {len(files)}")
    # The data blobs are page aligned so a segment can be handed to PAS without a copy; in an object
    # file nm reports section-relative addresses, which is exactly what this checks.
    for index in range(len(files)):
        name = f"_dagu_video_fw_data_{index}"
        for line in symbols(obj).splitlines():
            fields = line.split()
            if len(fields) >= 2 and fields[-1] == name:
                address = int(fields[0], 16)
                if address % 4096:
                    raise SystemExit(f"{label}: {obj.name} {name} at 0x{address:x} is not page "
                                     "aligned")
                break
        else:
            raise SystemExit(f"{label}: {obj.name} does not define {name}")
    return words


def _round_trip(work, files, label, header, generated, root):
    """Assemble the same .S for the host, link the real header against it, and read the table back.

    This is the check that the *contract* holds, not just that clang accepted the text: the same
    directives are assembled for x86_64 (identical 24-byte layout), a driver that includes
    package/drivers/Video/include/Iris2FirmwareBlob.h walks the table at runtime, and the printed names,
    sizes, reserved words and content hashes must match what was staged.
    """
    host_source = work / f"{label}-host.S"
    host_source.write_text(generated.read_text())
    host_obj = work / f"{label}-host.o"
    result = subprocess.run(["clang", "-x", "assembler", "-c", str(host_source), "-o", str(host_obj)],
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"{label}: host assembly failed:\n" + result.stderr[-2000:])
    if not header.is_file():
        print(f"self-test: {header} missing -- skipping the runtime table check")
        return
    driver = _write_driver(work)
    binary = work / f"{label}-probe"
    build = subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(header.parent),
                            # types.h lives under package/core/Common, not next to the blob header, so the
                            # driver needs that include root or it fails for the wrong reason.
                            "-I", str(root / "package/core/Common"),
                            # An unsigned host Mach-O never execs on this host (host_link_flags()).
                            *host_link_flags(),
                            str(driver), str(host_obj), "-o", str(binary)],
                           capture_output=True, text=True)
    if build.returncode:
        raise SystemExit(f"{label}: host driver build failed:\n"
                         + (build.stdout or "")[-2000:] + (build.stderr or "")[-2000:])
    run = subprocess.run([str(binary)], capture_output=True, text=True)
    if run.returncode:
        raise SystemExit(f"{label}: host probe exited {run.returncode}:\n" + run.stderr[-2000:])
    lines = run.stdout.splitlines()
    if not lines or lines[0] != f"count {len(files)}":
        raise SystemExit(f"{label}: probe printed count line "
                         f"{lines[0] if lines else '(nothing)'!r}, expected 'count {len(files)}'")
    for index, path in enumerate(files):
        data = path.read_bytes()
        expected = (f"seg {index} {path.name} {len(data)} 0 {_fnv1a(data):016x}")
        if index + 1 >= len(lines) or lines[index + 1] != expected:
            raise SystemExit(f"{label}: probe seg[{index}] {lines[index + 1] if index + 1 < len(lines) else '(missing)'!r}"
                             f" != {expected!r}")
        if str(path.resolve()) not in generated.read_text():
            raise SystemExit(f"{label}: {generated.name} does not .incbin the absolute path of "
                             f"{path.name}")
    if len(lines) != len(files) + 1:
        raise SystemExit(f"{label}: probe printed {len(lines)} line(s), expected {len(files) + 1}")


def self_test():
    """Host-only validation: discovery, generation in every shape, assembly, and the table itself."""
    here = Path(__file__).resolve()
    root = here.parents[2]          # <repo>/scripts/dagu/dagu-media-video.py -> <repo>
    header = root / PACKAGE / "include/Iris2FirmwareBlob.h"
    print(f"self-test: script={here}")
    print(f"self-test: repo root resolved to {root}")

    # 1. The script must at least be valid Python on disk, independently of this process.
    try:
        compile(here.read_bytes(), str(here), "exec")
    except SyntaxError as error:
        raise SystemExit(f"self-test: syntax check failed: {error}")
    if not header.is_file():
        raise SystemExit(f"self-test: {header} missing")
    print("self-test: syntax OK, header found")

    with tempfile.TemporaryDirectory(prefix="dagu-video-selftest-") as tmp:
        work = Path(tmp).resolve()

        # 2. Firmware discovery, including the shapes that must *not* produce a table.
        empty = work / "empty/package/drivers/Video/firmware"
        empty.mkdir(parents=True)
        if collect_firmware(empty) != ([], "none"):
            raise SystemExit("self-test: an empty firmware directory must yield no segments")
        if collect_firmware(work / "does/not/exist") != ([], "none"):
            raise SystemExit("self-test: a missing firmware directory must yield no segments")
        print("self-test: discovery -- empty dir and missing dir both yield the empty table")

        split = work / "split/package/drivers/Video/firmware"
        split.mkdir(parents=True)
        for name, size, seed in (("venus.mdt", 104, 0x11), ("venus.b01", 512, 0x22),
                                 ("venus.b00", 7, 0x33), ("venus.b02", 1, 0x44)):
            payload = bytes(((seed + i) & 0xFF) for i in range(size))
            (split / name).write_bytes(payload)
        files, shape = collect_firmware(split)
        got = [path.name for path in files]
        if shape != "split" or got != ["venus.mdt", "venus.b00", "venus.b01", "venus.b02"]:
            raise SystemExit(f"self-test: split-image discovery returned {shape} {got}")
        print("self-test: discovery -- split image ordered as " + ", ".join(got))

        single = work / "single/package/drivers/Video/firmware"
        single.mkdir(parents=True)
        (single / "venus.mbn").write_bytes(b"\xA5" * 33)
        files_single, shape_single = collect_firmware(single)
        if shape_single != "single" or [p.name for p in files_single] != ["venus.mbn"]:
            raise SystemExit(f"self-test: single-image discovery returned {shape_single}")
        print("self-test: discovery -- single image is venus.mbn")

        # A complete .mbn wins over split-image leftovers, and is not treated as a partial image even
        # in strict mode: both shapes are legal per package/drivers/Video/firmware/README.md.
        mixed = work / "mixed/package/drivers/Video/firmware"
        mixed.mkdir(parents=True)
        (mixed / "venus.mbn").write_bytes(b"\x5A" * 9)
        (mixed / "venus.b00").write_bytes(b"\x01\x02")
        files_mixed, shape_mixed = collect_firmware(mixed, strict=True)
        if shape_mixed != "single" or [p.name for p in files_mixed] != ["venus.mbn"]:
            raise SystemExit(f"self-test: a complete venus.mbn must win over split leftovers "
                             f"(got {shape_mixed} {[p.name for p in files_mixed]})")
        print("self-test: discovery -- complete venus.mbn wins over partial split leftovers")

        # A partial split image is a hard error (strict) and a silent empty table otherwise.
        partial = work / "partial/package/drivers/Video/firmware"
        partial.mkdir(parents=True)
        (partial / "venus.mdt").write_bytes(b"\x00" * 8)
        try:
            collect_firmware(partial, strict=True)
        except SystemExit as error:
            print(f"self-test: discovery -- partial split image rejected: {error}")
        else:
            raise SystemExit("self-test: a partial split image must be rejected in strict mode")
        if collect_firmware(partial) != ([], "none"):
            raise SystemExit("self-test: a partial image must not produce a table in lenient mode")

        # 3. Generate + assemble + verify, for each legal shape.
        cases = [("empty", empty, []),
                 ("split", split, [split / name for name in
                                   ["venus.mdt", "venus.b00", "venus.b01", "venus.b02"]]),
                 ("single", single, [single / "venus.mbn"])]
        for label, firmware_dir, expected_files in cases:
            out = work / f"out-{label}"
            files, shape = collect_firmware(firmware_dir)
            if [str(path) for path in files] != [str(path) for path in expected_files]:
                raise SystemExit(f"self-test: {label}: discovery disagrees with the fixture")
            generated, total = generate_blob(files, out)
            expected_symbols = blob_symbols(len(files))
            # 3a. The real target: clang must accept the directives for arm64-apple-ios.
            arm_obj = out / (BLOB_STEM + ".o")
            command = assemble_blob(generated, arm_obj, None)
            check_blob_gates(arm_obj, expected_symbols)
            _verify_table(arm_obj, files, label)
            # 3b. The host: read the table back through the real header.
            _round_trip(work, files, label, header, generated, root)
            print(f"self-test: {label}: {BLOB_FILE} ({len(files)} seg, {total} bytes) -> clang "
                  f"{' '.join(command[1:])[:60]}... symbols OK, table OK, runtime read-back OK")

        # 4. Path resolution: the firmware directory is always <device>/package/drivers/Video/firmware, and
        # an explicit --checkout wins over UNIXNU_DEVICE without any kernel tree being present.
        fake_device = work / "fake-device"
        (fake_device / PACKAGE / FIRMWARE_DIR).mkdir(parents=True)
        if resolve_device(fake_device) != fake_device.resolve():
            raise SystemExit("self-test: resolve_device() did not return the explicit checkout")
        if not (resolve_device(fake_device) / PACKAGE / FIRMWARE_DIR).is_dir():
            raise SystemExit("self-test: package/drivers/Video/firmware not reachable from the checkout")
        previous = os.environ.get("UNIXNU_DEVICE")
        os.environ["UNIXNU_DEVICE"] = str(fake_device)
        try:
            if resolve_device(None) != fake_device.resolve():
                raise SystemExit("self-test: resolve_device() ignored UNIXNU_DEVICE")
        finally:
            if previous is None:
                os.environ.pop("UNIXNU_DEVICE", None)
            else:
                os.environ["UNIXNU_DEVICE"] = previous
        print("self-test: path resolution -- --checkout and $UNIXNU_DEVICE both resolve")

        # 5. The IOKit service TU must never be absorbed into this archive: its single
        # __mod_init_func slot is the whole reason libDaguVideoService.a exists. Simulate a tree
        # where it was appended to SOURCES and check the exclusion fires *before* any file is read
        # (the path does not exist on purpose, so a wrong order would surface as "source missing").
        service_tu = "services/AppleD5500.cpp"
        original = list(SOURCES)
        SOURCES.append(service_tu)
        try:
            check_sources(work / "no-such-tree")
        except SystemExit as error:
            if service_tu not in str(error) or "must not be staged" not in str(error):
                raise SystemExit(f"self-test: the service-TU exclusion failed for the wrong reason: "
                                 f"{error}")
            print(f"self-test: {service_tu} is rejected from SOURCES (it belongs to "
                  f"{SERVICE_ARCHIVE_NAME})")
        else:
            raise SystemExit(f"self-test: {service_tu} in SOURCES was not rejected; the zero "
                             "__mod_init_func gate of this archive would silently break")
        finally:
            SOURCES[:] = original

    print("self-test: PASS (empty table, split image, single image, partial image rejection, "
          "arm64 assembly, runtime read-back, path resolution, service-TU exclusion)")
    return 0


if __name__ == "__main__":
    sys.exit(main() or 0)
