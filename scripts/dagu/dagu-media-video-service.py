#!/usr/bin/env python3
"""Build the M2 Video IOKit service TU (package/Media/Video/services/AppleD5500.cpp) into
build/dagu-video-service/libDaguVideoService.a.

Why this is a second archive and not part of libDaguVideo.a
----------------------------------------------------------
The video module ships as two archives because only one of them is allowed to register a class:

    build/dagu-video/libDaguVideo.a           scripts/dagu/dagu-media-video.py: twelve TUs,
                                             gated on **zero** __DATA,__mod_init_func entries
    build/dagu-video-service/libDaguVideoService.a
                                             this script: two TUs, exactly two entries
                                             (AppleD5500.cpp + VtParavirtService.cpp)

AppleD5500 / AppleD5500UserClient are OSMetaClass subclasses whose parents (IOService /
IOUserClient) are built into __kernel__, so OSMetaClass has to record them during XNU's
single-threaded early boot -- the same path DaguAudioService.cpp (scripts/dagu/
dagu-media-audio-hal.py) and DaguGpuBringUpService.cpp already take:

    __DATA,__mod_init_func holds exactly one 8-byte function pointer per TU --
    __GLOBAL__sub_I_AppleD5500.cpp and __GLOBAL__sub_I_VtParavirtService.cpp -- and the
    archive is force-loaded, so the two registration batches are exactly 16 bytes.

Nothing is stripped and nothing registers from a runtime thread: the v11 sensors deadlock is the
reason -- OSMetaClass::preModLoad() from a runtime thread is an AB-BA deadlock against
OSKext::load() (sStalledClassesLock vs sKextLock, reached through
OSKext::lookupKextWithIdentifier()), so gate 1 below keeps that API out of the object entirely.

Folding this TU into libDaguVideo.a would either break that archive's zero-entry gate or, worse,
hide a second registration object behind it. dagu-media-video.py therefore lists AppleD5500.cpp in
CHECKED_SERVICES and fails if it ever appears in its SOURCES; gate 4 here is the mirror statement,
checked from this side.

Link hook (configs/dagu_defconfig, next to libDaguVideo.a):

    CONFIG_XNU_EXTRA_LD_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-video-service/libDaguVideoService.a

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is
found through --checkout or UNIXNU_DEVICE -- the variable the build exports for exactly this, as
dagu-media-video.py and dagu-media-audio-hal.py do. The compile flags, defines and include paths come
from one XNU compile record, so the object is compiled exactly as the kernel compiles it.

`dagu-video` (the boot-arg) stays opt-in: nothing here is called from a boot path. The service is
published on demand -- `video.publish` from DaguVideoEntry.cpp -- and the classes are only
instantiated when the matching IOService would, so force-loading the archive costs one ctor slot and
no device access.

Gates (each one fails the build rather than the boot)
----------------------------------------------------
1. no object references preModLoad/postModLoad (the v11 deadlock);
2. each TU has exactly one 8-byte __DATA,__mod_init_func entry and defines the initializer that
   entry points at (__GLOBAL__sub_I_<file>.cpp);
3. the archive's members add up to exactly len(SOURCES) registration batches (2 x 8 = 16 bytes);
4. AppleD5500.o and VtParavirtService.o are absent from build/dagu-video/libDaguVideo.a (when that
   archive already exists), so the zero-entry gate of libDaguVideo.a keeps its meaning;
5. the archive defines the service entry points as text (dagu_video_service_* and, since M5.1,
   dagu_video_enc_service_*, plus the shared dagu_video_hw_lock/unlock), and carries metaclass
   symbols for all four classes -- a missing one is a silent weak import (DaguVideoEntry.cpp
   declares them __attribute__((weak_import))) and the link would never notice.

Usage
-----
    python3 scripts/dagu/dagu-media-video-service.py --checkout <tree> --check-config
                                          # wiring report, needs no kernel tree
    python3 scripts/dagu/dagu-media-video-service.py
                                          # real build, cwd = build tree ($UNIXNU_DEVICE)
    python3 scripts/dagu/dagu-media-video-service.py --self-test
                                          # host-only proof that the gates themselves fire
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguVideoService.a"
OUTPUT_DIR = "build/dagu-video-service"
PACKAGE = "package/Media/Video"

# (package/Media/Video subdirectory, file) -- the two TUs that own the four OSMetaClasses and the
# seven entry points. The list is explicit and exhaustive: every further object would bring its own
# __mod_init_func slot (a third class-registration batch at early boot), which is exactly what
# gates 2/3 exist to prevent. M5.1 Wave 3 added the second TU (spec §10.3 option B); it is a
# separate TU from AppleD5500.cpp because folding it in would put a second set of classes in the
# decoder's object and make the "one slot per TU, N slots total" statement untestable.
SOURCES = [("services", "AppleD5500.cpp"), ("services", "VtParavirtService.cpp")]

# Headers the TUs compile against. They are checked (not emitted) because a stale header next to a
# fresh .cpp is the one failure mode an object-only gate cannot see.
HEADERS = ["services/AppleD5500.h",
           "include/AppleD5500Abi.h",
           # M5.1: the paravirtualization service's C entry points plus the wire/state-machine
           # headers its user client drives (both are compiled into this object's TU).
           "services/VtParavirtService.h",
           "services/VtParavirtWire.h",
           "services/VtParavirtCore.h"]

# Each TU must define this initializer: it is what that TU's single __mod_init_func slot points at
# (the metaclass registration early boot runs). clang names it after the source file.
INITIALIZERS = {
    "AppleD5500.cpp": "__GLOBAL__sub_I_AppleD5500.cpp",
    "VtParavirtService.cpp": "__GLOBAL__sub_I_VtParavirtService.cpp",
}
# Kept as the default of check_object_gates(), which --self-test runs against host fixtures.
INITIALIZER = INITIALIZERS["AppleD5500.cpp"]

# One function pointer, 8 bytes on arm64: exactly one entry per TU, so the archive totals
# len(SOURCES) * 8 bytes of registration batch (16 today: two TUs, two batches).
MOD_INIT_SECTION = "__mod_init_func"
MOD_INIT_ENTRY = 8
MOD_INIT_ENTRIES = MOD_INIT_ENTRY * len(SOURCES)

# The staging API that deadlocked v11; no object may reference it (docstring, gate 1).
STAGING = ("preModLoad", "postModLoad")

# What the module links against by name. Every one of these is a weak import from
# core/DaguVideoEntry.cpp, so a missing definition links cleanly and the service is simply never
# published -- the failure gate 5 makes visible.
REQUIRED = ["_dagu_video_service_publish",
            "_dagu_video_service_published",
            "_dagu_video_service_stats",
            # M5.1 Wave 3: the VideoToolbox paravirtualization service, and the module's one shared
            # Iris2 hardware lock that AppleD5500.cpp exports for it (VtParavirtService.cpp's
            # encode sessions take it, so both archives must agree on the spelling).
            "_dagu_video_enc_service_config",
            "_dagu_video_enc_service_publish",
            "_dagu_video_enc_service_published",
            "_dagu_video_enc_service_stats",
            "_dagu_video_hw_lock",
            "_dagu_video_hw_unlock"]

# Metaclass evidence: OSDeclareDefaultStructors()/OSDefineMetaClassAndStructors() always emit the
# static `gMetaClass` member, so "the class name and MetaClass both appear in one symbol" is the
# mangling-independent statement that the class really registered.
METACLASSES = ["AppleD5500",
               "AppleD5500UserClient",
               # M5.1 Wave 3: the VideoToolbox paravirtualization pair (VtParavirtService.cpp).
               "AppleVideoToolboxParavirtualizationDriver",
               "AppleVideoToolboxParavirtualizationUserClient"]
METACLASS_MARKER = "MetaClass"

# The archive this one must never be folded into (scripts/dagu/dagu-media-video.py: zero entries).
VIDEO_ARCHIVE = "build/dagu-video/libDaguVideo.a"
VIDEO_ARCHIVE_MEMBERS = ["AppleD5500.o", "VtParavirtService.o"]

# The defconfig link hook and the board row this script needs; --check-config reports both, and the
# build ends by saying so instead of silently producing an archive nothing links.
DEFCONFIG = "configs/dagu_defconfig"
FORCE_LOAD_FRAGMENT = "-Wl,-force_load,{tree}/build/dagu-video-service/libDaguVideoService.a"
BOARD = "board.toml"
BOARD_ROW = "dagu/dagu-media-video-service.py"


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


def run(command, cwd=None, log_path=None):
    result = subprocess.run([str(part) for part in command], cwd=cwd, capture_output=True, text=True)
    if log_path is not None:
        log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def section_sizes(obj):
    """Map every section name otool reports for the object to its size in bytes.

    The section table is the only reliable statement about __DATA,__mod_init_func: nm does not print
    section names for an object, so a stray (or missing) initializer slot would be invisible to a
    symbol-only check. Sizes matter, not names: one slot is one 8-byte function pointer.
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


def defines_symbol(listing, name):
    """True when `name` is defined (not imported) by the target."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-1] == name and fields[-2] not in ("U", "u"):
            return True
    return False


def undefined_symbols(target):
    """The undefined references of one object (`nm -u`), for the staging-API ring fence."""
    return subprocess.run(["xcrun", "nm", "-u", str(target)], capture_output=True, text=True).stdout


def graph_lines(listing, name):
    """Symbols of a listing that belong to class `name`, excluding the generated initializer.

    Matching is on the Itanium mangling's length-prefixed class name (`10AppleD5500`,
    `20AppleD5500UserClient`) rather than the bare text: `AppleD5500` is a substring of
    `AppleD5500UserClient`, so a bare substring match would let the first class pass on the second
    class's evidence. The length prefix is unambiguous for exactly that reason.
    """
    prefix = f"{len(name)}{name}"
    hits = []
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and prefix in fields[-1] and "sub_I" not in fields[-1]:
            hits.append(line.strip())
    return hits


def check_object_gates(obj, initializer=INITIALIZER):
    """Gates 1 and 2 for one object: no staging API, exactly one 8-byte entry, initializer defined.

    Shared with --self-test, which runs them against synthetic host objects, so the gates are proven
    to fire instead of only being read.
    """
    # Substring, not element, matching: the reference is mangled (...10preModLoadEv), so the gate
    # looks for the method name anywhere in `nm -u`'s text -- same check dagu-media-audio-hal.py makes.
    undefined = undefined_symbols(obj)
    for forbidden in STAGING:
        if forbidden in undefined:
            raise SystemExit(f"{obj.name}: references {forbidden}; the two classes are "
                             "registered from __mod_init_func at early boot, never at runtime")
    entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
    if entries != MOD_INIT_ENTRY:
        raise SystemExit(f"{obj.name}: expected exactly one {MOD_INIT_ENTRY}-byte "
                         f"__DATA,{MOD_INIT_SECTION} entry (early-boot metaclass registration), "
                         f"found {entries} bytes")
    if not defines_symbol(symbols(obj, global_only=False), initializer):
        raise SystemExit(f"{obj.name}: {initializer} is not defined; nothing could run the "
                         f"__DATA,{MOD_INIT_SECTION} entry, so the classes would never register")


def check_archive_gates(objects, expected=MOD_INIT_ENTRIES):
    """Gate 3: the members' slots add up to exactly len(SOURCES) registration batches."""
    total = sum(section_sizes(obj).get(MOD_INIT_SECTION, 0) for obj in objects)
    if total != expected:
        batches = expected // MOD_INIT_ENTRY
        raise SystemExit(f"{ARCHIVE_NAME}: {total} bytes across all members' "
                         f"__DATA,{MOD_INIT_SECTION}; exactly {expected} "
                         f"({batches} registration batch(es) of {MOD_INIT_ENTRY}) is the contract")


def check_metaclasses(listing):
    """Gate 5b: both classes carry metaclass evidence, and return the matched lines for reporting."""
    found = {}
    for name in METACLASSES:
        hits = graph_lines(listing, name)
        if not hits:
            raise SystemExit(f"{ARCHIVE_NAME} defines no symbol mentioning {name}: the class was "
                             "not compiled in, so the service would never match")
        if not any(METACLASS_MARKER in line for line in hits):
            raise SystemExit(f"{ARCHIVE_NAME} has symbols for {name} but none containing "
                             f"{METACLASS_MARKER}: OSDeclareDefaultStructors' gMetaClass member and "
                             "therefore the early-boot registration are missing")
        found[name] = hits
    return found


def check_video_archive(tree):
    """Gate 4: this object must not have leaked into libDaguVideo.a (zero-entry gate).

    Checked only when that archive already exists: archive builds are independent, and a tree that
    has not built the video archive yet is not an error.
    """
    archive = tree / VIDEO_ARCHIVE
    if not archive.is_file():
        return "not built yet"
    listing = subprocess.run(["xcrun", "ar", "t", str(archive)],
                             capture_output=True, text=True).stdout.split()
    leaked = [name for name in VIDEO_ARCHIVE_MEMBERS if name in listing]
    if leaked:
        raise SystemExit(f"{VIDEO_ARCHIVE} contains {', '.join(leaked)}; the service belongs to "
                         "its own archive -- remove it from dagu-media-video.py's SOURCES so "
                         "libDaguVideo.a keeps its zero __mod_init_func gate")
    return "clean"


def resolve_device(explicit):
    """The device checkout root, from --checkout or $UNIXNU_DEVICE, fatally if neither is set."""
    if explicit is not None:
        return explicit.resolve()
    value = os.environ.get("UNIXNU_DEVICE")
    if not value:
        raise SystemExit("UNIXNU_DEVICE is not set and --checkout was not given; cannot locate "
                         f"{PACKAGE}/services")
    return Path(value).resolve()


def wiring(device):
    """(board row, defconfig row) as 'present' / 'missing' / 'unknown', read-only.

    Not build gates: board.toml and configs/dagu_defconfig are board wiring. A missing row only costs
    the archive never being linked (or never being built), so --check-config reports it and the build
    ends by printing the fragment instead of editing another owner's file.
    """
    board = device / BOARD
    board_state = "unknown"
    if board.is_file():
        board_state = "present" if BOARD_ROW in board.read_text(errors="replace") else "missing"
    defconfig = device / DEFCONFIG
    defconfig_state = "unknown"
    if defconfig.is_file():
        text = defconfig.read_text(errors="replace")
        defconfig_state = ("present" if f"build/dagu-video-service/{ARCHIVE_NAME}" in text
                           else "missing")
    return board_state, defconfig_state


def print_config(device):
    """The `--check-config` report: what will be compiled, linked and why it is a second archive."""
    video = device / PACKAGE
    if not video.is_dir():
        raise SystemExit(f"{video} missing: is {device} the device checkout?")
    absent = []
    print(f"DaguVideoService archive: {OUTPUT_DIR}/{ARCHIVE_NAME}")
    for subdir, name in SOURCES:
        state = "staged" if (video / subdir / name).is_file() else "MISSING"
        if state != "staged":
            absent.append(f"{subdir}/{name}")
        print(f"  source: {subdir}/{name} [{state}]")
    for name in HEADERS:
        state = "staged" if (video / name).is_file() else "MISSING"
        if state != "staged":
            absent.append(name)
        print(f"  header: {name} [{state}]")
    print(f"  includes: {device / 'package'}, {device / 'package/common'}, {video}/"
          "{include, codec, codec/H264, codec/HEVC, hfi, core, services}")
    for name in INITIALIZERS:
        print(f"  gate 2: {name}: exactly one {MOD_INIT_ENTRY}-byte __DATA,{MOD_INIT_SECTION} "
              f"entry ({INITIALIZERS[name]})")
    print(f"  gate 3: {len(SOURCES)} registration batches across all members "
          f"({len(SOURCES)} objects, {MOD_INIT_ENTRIES} bytes)")
    print(f"  gate 4: {' + '.join(VIDEO_ARCHIVE_MEMBERS)} absent from {VIDEO_ARCHIVE}")
    print(f"  gate 5: {', '.join(REQUIRED)} + metaclasses {', '.join(METACLASSES)}")
    state = check_video_archive(device) if (device / VIDEO_ARCHIVE).is_file() else "not built yet"
    print(f"  libDaguVideo.a check: {state}")
    board_state, defconfig_state = wiring(device)
    print(f"  {BOARD} row '{BOARD_ROW}': {board_state}")
    print(f"  {DEFCONFIG} force_load row: {defconfig_state}")
    if defconfig_state != "present":
        print("    append inside CONFIG_XNU_EXTRA_LD_ARCHIVES: "
              + FORCE_LOAD_FRAGMENT.format(tree="{tree}"))
    incomplete = []
    if absent:
        # A tree mid-merge: the wiring can be complete while the sibling-owned TU is not staged yet.
        incomplete.append(f"{', '.join(absent)} not staged (the archive cannot be built)")
    for name, state in ((BOARD, board_state), (DEFCONFIG, defconfig_state)):
        if state != "present":
            incomplete.append(f"{name}: no row for {BOARD_ROW if name == BOARD else ARCHIVE_NAME} "
                              f"({state})")
    if incomplete:
        for line in incomplete:
            print(f"  pending: {line}")
        print(f"  --check-config: 2 (wiring incomplete; {OUTPUT_DIR}/{ARCHIVE_NAME} would build but "
              "nothing would link or run it)")
        return 2
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE)")
    parser.add_argument("--directory", type=Path, help=f"output directory (default: {OUTPUT_DIR})")
    parser.add_argument("--check-config", action="store_true",
                        help="validate the source/header/wiring layout and print the link plan, then "
                             "exit (needs no kernel tree)")
    parser.add_argument("--self-test", action="store_true",
                        help="host-only: prove the gates fire on synthetic objects (needs clang, no "
                             "kernel tree)")
    args = parser.parse_args()

    if args.self_test:
        return self_test()

    tree = Path.cwd()
    if not args.check_config and not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu); --check-config and --self-test "
                         "do not need it")

    device = resolve_device(args.checkout)
    if args.check_config:
        return print_config(device)

    video = device / PACKAGE
    for subdir, name in SOURCES:
        if not (video / subdir / name).is_file():
            raise SystemExit(f"Video service source missing: {video / subdir / name}")
    for name in HEADERS:
        if not (video / name).is_file():
            raise SystemExit(f"Video service header missing: {video / name}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # `types.h` resolves as "types.h" from package/common and the logger as "DebugUtil/DebugUtil.h";
    # the module's own headers come from include, and services/ is where the TU's neighbours live
    # (AppleD5500.h, DaguVideoSurface.h, AppleD5500Core.h, Iris2SessionRunner.h are included by bare
    # name, exactly as the sibling archive's TUs include them).
    includes = []
    for path in (device / "package",
                 device / "package/common",
                 video / "include",
                 video / "codec",
                 video / "codec/H264",
                 video / "codec/HEVC",
                 video / "hfi",
                 video / "core",
                 video / "services"):
        includes += ["-I", str(path)]

    objects = []
    for subdir, name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        source = video / subdir / name
        result = run(command_for(record, source, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (Path(name).stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # ---- gates -----------------------------------------------------------------------------------
    for obj, (_, name) in zip(objects, SOURCES):
        check_object_gates(obj, INITIALIZERS[name])
    check_archive_gates(objects)
    check_video_archive(tree)          # gate 4, before producing anything

    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))
    found = check_metaclasses(listing)

    print(f"DaguVideoService: {archive} ({len(objects)} objects, {MOD_INIT_ENTRIES} bytes / "
          f"{len(SOURCES)} __mod_init_func entries, force-load it: the service entry points are only "
          "called from the video entry point)")
    for name, hits in found.items():
        print(f"DaguVideoService: {name} metaclass symbols: {len(hits)} "
              f"(e.g. {hits[0].split()[-1]})")
    board_state, defconfig_state = wiring(device)
    if defconfig_state != "present" or board_state != "present":
        print(f"DaguVideoService: {DEFCONFIG} {'does not carry' if defconfig_state == 'missing' else 'unreadable'} "
              "the force_load row; append this inside CONFIG_XNU_EXTRA_LD_ARCHIVES:")
        print("    " + FORCE_LOAD_FRAGMENT.format(tree="{tree}"))
        print(f"    (board wiring: printed by this script, owned by {DEFCONFIG} / {BOARD})")
    return 0


# ---- --self-test -------------------------------------------------------------------------------
# Fixtures: one TU with a dynamic initializer (the shape AppleD5500.cpp must have), one without, and
# one that references the v11 staging API. They are compiled with the host clang -- the gates only
# look at sections and symbols, so a host object is a faithful stand-in for the arm64 one.
CtorFixture = "static int g_seed = 1;\nnamespace { int g_value = g_seed + 1; }\nint FixtureValue() { return g_value; }\n"
PlainFixture = "int FixtureValue() { return 1; }\n"
# The v11 shape: a method named preModLoad referenced from the object. clang mangles it as
# ...10preModLoadEv, which is exactly the text gate 1 scans for in `nm -u`.
StagingFixture = ("static int g_seed = 2;\n"
                  "struct Stager { void preModLoad(); };\n"
                  "Stager *g_stager;\n"
                  "namespace { int g_value = g_seed + 1; }\n"
                  "int FixtureValue() { g_stager->preModLoad(); return g_value; }\n")


def _compile_fixture(work, name, text):
    source = work / name
    source.write_text(text)
    obj = work / (Path(name).stem + ".o")
    result = subprocess.run(["clang++", "-std=c++17", "-fno-exceptions", "-fno-rtti", "-O0",
                             "-c", str(source), "-o", str(obj)], capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"self-test: fixture {name} did not compile:\n{result.stderr[-2000:]}")
    return obj


def _expect_failure(label, function, *arguments, mention=None):
    try:
        function(*arguments)
    except SystemExit as error:
        if mention is not None and mention not in str(error):
            raise SystemExit(f"self-test: {label} failed for the wrong reason: {error}")
        print(f"self-test: {label} rejected as designed -- {error}")
        return
    raise SystemExit(f"self-test: {label} was NOT rejected; the gate does not fire")


def self_test():
    """Host-only proof that gates 1-3 fire, plus the --check-config wiring readers."""
    here = Path(__file__).resolve()
    root = here.parents[2]          # <repo>/scripts/dagu/dagu-media-video-service.py -> <repo>
    print(f"self-test: script={here}")
    compile(here.read_bytes(), str(here), "exec")

    with tempfile.TemporaryDirectory(prefix="dagu-video-service-selftest-") as tmp:
        work = Path(tmp).resolve()

        # The good shape: one dynamic initializer, named after the file like the real TU.
        good = _compile_fixture(work, "AppleD5500.cpp", CtorFixture)
        check_object_gates(good)
        check_archive_gates([good], MOD_INIT_ENTRY)
        if not defines_symbol(symbols(good, global_only=False), INITIALIZER):
            raise SystemExit(f"self-test: {INITIALIZER} not found in the host fixture")
        print(f"self-test: gate 2 accepts one 8-byte entry naming {INITIALIZER}")

        # The real archive shape since M5.1: two TUs, one slot each, 16 bytes total.
        second = _compile_fixture(work, "Second.cpp", CtorFixture)
        check_object_gates(second, "__GLOBAL__sub_I_Second.cpp")
        check_archive_gates([good, second], MOD_INIT_ENTRIES)
        print(f"self-test: gate 3 accepts the {len(SOURCES)}-TU archive shape "
              f"({MOD_INIT_ENTRIES} bytes / {len(SOURCES)} slots)")

        # Gate 2 must reject a missing slot and a wrong initializer.
        plain = _compile_fixture(work, "Plain.cpp", PlainFixture)
        _expect_failure("gate 2 (no initializer)", check_object_gates, plain, "Plain.cpp",
                        mention="expected exactly one")
        _expect_failure("gate 2 (wrong name)", check_object_gates, good, "Plain.cpp",
                        mention="is not defined")

        # Gate 3 must reject an archive with one member too many for its declared TU count.
        third = _compile_fixture(work, "Third.cpp", CtorFixture)
        _expect_failure("gate 3 (three members against a two-TU contract)", check_archive_gates,
                        [good, second, third], MOD_INIT_ENTRIES, mention="2 registration batch")

        # Gate 1 must reject a reference to the v11 staging API (the fixture names it by hand, so the
        # check is on the symbol text and does not need IOKit).
        staging = _compile_fixture(work, "Staging.cpp", StagingFixture)
        _expect_failure("gate 1 (preModLoad reference)", check_object_gates, staging, INITIALIZER,
                        mention="references")

        # Gate 5b: metaclass evidence. A listing without gMetaClass is not enough.
        fake = "0000000000000100 T __Z4fakdv\n0000 T _dagu_video_service_publish\n"
        _expect_failure("gate 5b (no metaclass symbols)", check_metaclasses, fake,
                        mention="defines no symbol mentioning AppleD5500")
        good_listing = (fake
                        + "0000 S __ZN10AppleD550010gMetaClassE\n"
                        + "0000 S __ZN20AppleD5500UserClient10gMetaClassE\n"
                        + "0000 S __ZN41AppleVideoToolboxParavirtualizationDriver10gMetaClassE\n"
                        + "0000 S __ZN45AppleVideoToolboxParavirtualizationUserClient"
                          "10gMetaClassE\n")
        found = check_metaclasses(good_listing)
        print(f"self-test: gate 5b accepts gMetaClass evidence for {', '.join(found)}")

        # --check-config readers: board/defconfig rows and the cross-archive member gate.
        fake_device = work / "device"
        (fake_device / PACKAGE / "services").mkdir(parents=True)
        (fake_device / PACKAGE / "include").mkdir(parents=True)
        (fake_device / "board.toml").write_text('archives = [\n  "%s",\n]\n' % BOARD_ROW)
        (fake_device / DEFCONFIG).parent.mkdir(parents=True, exist_ok=True)
        (fake_device / DEFCONFIG).write_text(
            'CONFIG_XNU_EXTRA_LD_ARCHIVES="%s"\n' % FORCE_LOAD_FRAGMENT.format(tree="{tree}"))
        if wiring(fake_device) != ("present", "present"):
            raise SystemExit(f"self-test: wiring() did not see both rows: {wiring(fake_device)}")
        (fake_device / "board.toml").write_text("archives = []\n")
        if wiring(fake_device)[0] != "missing":
            raise SystemExit("self-test: wiring() did not report a missing board row")
        print("self-test: --check-config wiring readers see present and missing rows")

        video_archive = fake_device / VIDEO_ARCHIVE
        video_archive.parent.mkdir(parents=True)
        subprocess.run(["xcrun", "ar", "rcs", str(video_archive), str(good)], check=True)
        _expect_failure("gate 4 (AppleD5500.o inside libDaguVideo.a)", check_video_archive,
                        fake_device, mention="contains AppleD5500.o")
        clean = work / "clean.a"
        subprocess.run(["xcrun", "ar", "rcs", str(clean), str(plain)], check=True)
        video_archive.unlink()
        video_archive.write_bytes(clean.read_bytes())
        if check_video_archive(fake_device) != "clean":
            raise SystemExit("self-test: gate 4 rejected an archive that carries no service member")

    print("self-test: PASS (gates 1-5b fire, wiring readers work, cross-archive gate holds)")
    return 0


if __name__ == "__main__":
    sys.exit(main() or 0)
