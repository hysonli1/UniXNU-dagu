#!/usr/bin/env python3
"""Build the M2 Audio Phase D CoreAudio HAL kernel service (package/Media/Audio/hal) into
build/dagu-audio-hal/libDaguAudioHal.a.

Phase D adds one IOKit service to the audio stack: the kernel half of the HAL plug-in. It owns the
metaclasses `DaguAudio` and `DaguAudioUserClient`, whose parents (IOService / IOUserClient) are
built into __kernel__, so the class registration has to run during XNU's single-threaded early
boot -- the exact path DaguPowerSource.cpp and DaguGpuBringUpService.cpp already use:

    __DATA,__mod_init_func holds exactly one 8-byte function pointer,
    that pointer is __GLOBAL__sub_I_DaguAudioService.cpp, and the archive is force-loaded.

Nothing is stripped and nothing is called from a runtime thread. The v11 sensors deadlock is the
reason: OSMetaClass::preModLoad() from a runtime thread is an AB-BA deadlock against
OSKext::load() (sStalledClassesLock vs sKextLock, reached through
OSKext::lookupKextWithIdentifier()), so this archive may not reference preModLoad/postModLoad at
all -- gate 1 below enforces that on every object.

Why a separate archive and script: libDaguAudio.a (scripts/dagu/dagu-media-audio.py) is gated on **zero**
__DATA,__mod_init_func entries -- its whole point is that Phases A/B/C have no class to register.
Folding this object into it would either break that gate or, worse, hide a second registration
object behind it. So the HAL service is built, gated and force-loaded on its own:

    CONFIG_XNU_EXTRA_LD_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-audio-hal/libDaguAudioHal.a

and dagu-media-audio-hal.py asserts that libDaguAudio.a -- when it has already been built -- does not
carry DaguAudioService.o either.

The user-space half is the DaguAudio.driver AudioServerPlugIn bundle. Its driver and the 19.2 MHz
clock kernel patch ride in the boot addon (`audio-addon=1`, /private/var/ngpu/audio, union-mounted
over /System/Library/Audio/Plug-Ins/HAL by patches/xnu/dagu-audio-addon-mount.patch); because the
bundle executes from owner Data, its CDHash has to be in the owner trust module:
scripts/dagu/build-dagu-owner-trust.py --extra-cdhash <cdhash> (build-boot.sh passes
GPU_EXTRA_CDHASH through to it).

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is
found through UNIXNU_DEVICE -- the variable the build exports for exactly this -- as
dagu-sensors.py and dagu-media-audio.py do. The compile flags, defines and include paths come from one
XNU compile record, so the object is compiled exactly as the kernel compiles it.
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguAudioHal.a"
OUTPUT_DIR = "build/dagu-audio-hal"

# (package/Media/Audio subdirectory, file) -- the one TU that owns the two metaclasses and the publish
# entry. Any further TU must be appended here explicitly: a second object with its own
# __mod_init_func slot would register a second class batch at early boot, which is exactly what
# gate 2 exists to prevent.
SOURCES = [("hal", "DaguAudioService.cpp")]

# The service object must define this initializer: it is what the single __mod_init_func slot
# points at (the metaclass registration early boot runs).
INITIALIZER = "__GLOBAL__sub_I_DaguAudioService.cpp"

# One function pointer, 8 bytes on arm64: exactly one entry = exactly one registration batch.
MOD_INIT_SECTION = "__mod_init_func"
MOD_INIT_ENTRY = 8

# The staging API that deadlocked v11; no object may reference it (docstring, gate 3).
STAGING = ("preModLoad", "postModLoad")

# What package/Media/Audio/usb/DaguAudioCommands.cpp and the board glue link against once the archive is
# built. `dagu_audio_hal_stage` / `dagu_audio_hal_status` are the two kernel data symbols the XNU
# patch exports for the `audio.hal` console command (patches/xnu/dagu-audio-addon-mount.patch), so
# they are not archive symbols -- the console imports them from the kernel.
REQUIRED = ["_dagu_audio_service_publish"]

# The archive this one must never be folded into (scripts/dagu/dagu-media-audio.py: zero entries).
AUDIO_ARCHIVE = "build/dagu-audio/libDaguAudio.a"
AUDIO_ARCHIVE_MEMBER = "DaguAudioService.o"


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


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE)")
    parser.add_argument("--directory", type=Path, help=f"output directory (default: {OUTPUT_DIR})")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                               if os.environ.get("UNIXNU_DEVICE") else None)
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Media/Audio/hal")
    audio = device / "package/Media/Audio"
    for subdir, name in SOURCES:
        if not (audio / subdir / name).is_file():
            raise SystemExit(f"Audio HAL source missing: {audio / subdir / name}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # types.h resolves as "types.h" from package/common, the logger as "DebugUtil/DebugUtil.h".
    # The Audio subdirectories are added even when the service includes its neighbours relatively,
    # so the archive survives a future staging of these sources elsewhere.
    includes = []
    for path in (device / "package",
                 device / "package/common",
                 device / "package/common/qcom",
                 audio / "board",
                 audio / "hal",
                 audio / "dsp",
                 audio / "amp"):
        includes += ["-I", str(path)]

    objects = []
    for subdir, name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        source = audio / subdir / name
        result = run(command_for(record, source, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (Path(name).stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # ---- gates -----------------------------------------------------------------------------------
    # Gate 1 (per object, every member): the staging API stays out of the archive. Its parents are
    # in __kernel__, so registration goes through __mod_init_func; preModLoad/postModLoad would
    # deadlock against OSKext::load() the way v11 did.
    for obj in objects:
        undefined = undefined_symbols(obj)
        for forbidden in STAGING:
            if forbidden in undefined:
                raise SystemExit(f"{obj.name}: references {forbidden}; the two classes are "
                                 "registered from __mod_init_func at early boot, never at runtime")

    # Gate 2 (per object): exactly one 8-byte __mod_init_func entry, and it is the initializer this
    # archive documents. A second slot would register a second batch; a missing slot would leave the
    # metaclasses unregistered and IOService matching would never create the object.
    for obj in objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries != MOD_INIT_ENTRY:
            raise SystemExit(f"{obj.name}: expected exactly one {MOD_INIT_ENTRY}-byte "
                             f"__DATA,{MOD_INIT_SECTION} entry (early-boot metaclass registration), "
                             f"found {entries} bytes")
        if not defines_symbol(symbols(obj, global_only=False), INITIALIZER):
            raise SystemExit(f"{obj.name}: {INITIALIZER} is not defined; nothing could run the "
                             f"__mod_init_func entry, so the classes would never register")

    # Gate 3 (archive): the slots of the members add up to exactly one batch. With SOURCES holding
    # one TU this is the same statement as gate 2, but it is what keeps the archive honest if a
    # second TU is ever appended above without thinking about registration.
    total = sum(section_sizes(obj).get(MOD_INIT_SECTION, 0) for obj in objects)
    if total != MOD_INIT_ENTRY:
        raise SystemExit(f"{ARCHIVE_NAME}: {total} bytes across all members' "
                         f"__DATA,{MOD_INIT_SECTION}; exactly {MOD_INIT_ENTRY} (one registration "
                         "batch) is the contract")

    # Gate 4: this object must not have leaked into libDaguAudio.a, whose build (dagu-media-audio.py)
    # asserts zero entries in that archive. Checked only when that archive already exists.
    audio_archive = tree / AUDIO_ARCHIVE
    if audio_archive.is_file():
        listing = subprocess.run(["xcrun", "ar", "t", str(audio_archive)],
                                 capture_output=True, text=True).stdout.split()
        if AUDIO_ARCHIVE_MEMBER in listing:
            raise SystemExit(f"{AUDIO_ARCHIVE} contains {AUDIO_ARCHIVE_MEMBER}; the HAL service "
                             "belongs to its own archive -- remove it from dagu-media-audio.py's SOURCES "
                             "so libDaguAudio.a keeps its zero __mod_init_func gate")

    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))

    print(f"DaguAudioHal: {archive} ({len(objects)} objects, one 8-byte __mod_init_func entry; "
          "force-load it: dagu_audio_service_publish is only called from the board glue / console)")


if __name__ == "__main__":
    main()
