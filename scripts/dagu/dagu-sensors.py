#!/usr/bin/env python3
"""Build the M1 Sensors Hub P0 stack for dagu (package/Sensors) into build/dagu-sensors/libDaguSensors.a.

P0 is three layers; exactly two of its objects own an IOKit class:

    hub/       DaguSensorHub.cpp        the merged snapshot (seqlock) and the `sensor.*` console family;
               DaguLidClamshell.cpp     lid policy: the published cell, the clamshell notification;
               DaguPowerSource.cpp      the IOPMPowerSource the UI reads (early-boot metaclass);
               DaguSensorHid.cpp        the synthetic motion HID: three owned IOHIDDevice instances
                                        (late/staged metaclass, the only object that does that);
               DaguSensorHubProbe.cpp   the boot-arg gate `dagu-sensors=<mask>` and the single poll thread;
    dagu/      DaguHall.cpp             the two TLMM hall pads (GPIO 110/121), debounced;
               DaguFuelGauge.cpp        the BQ27Z561 pair over two GENI I2C engines;
    qcom/      DaguPmicPower.cpp        the qpnp-smb5 charger over the SPMI observer channels.

Three staging rules, all inherited from the modules that proved them:

1. DaguPowerSource.cpp is the one TU here with an OSMetaClass whose parent is in __kernel__, and it
   keeps its own
   __DATA,__mod_init_func entry. IOPMPowerSource is built into __kernel__, and this class is
   registered during XNU's single-threaded early boot, right after it -- the exact path
   DaguGpuBringUpService uses (a __mod_init_func slot next to a kmod, no preModLoad anywhere).
   v11 instead stripped the slot, globalized the initializer and called OSMetaClass::preModLoad()
   from a runtime kernel thread; that is an AB-BA deadlock against OSKext::load()
   (sStalledClassesLock vs sKextLock: preModLoad/postModLoad hold sStalledClassesLock and reach
   for sKextLock through OSKext::lookupKextWithIdentifier(), while the loader does the reverse).
   So the object is compiled normally, archived normally, and the slot is *required* (1 entry).

2. Every other object must carry neither a __mod_init_func section entry nor a
   __GLOBAL__sub_I_* symbol. They are plain drivers: a lingering initializer would mean a
   static object gets constructed at kext load, before anything has had a chance to set up
   the memory those objects might touch. None of them may reference OSMetaClass::preModLoad or
   postModLoad either -- that path is what deadlocked v11 and it belongs to exactly one object.

3. DaguSensorHid.cpp owns an IOHIDDevice subclass, whose parent (IOHIDDevice) lives in
   com.apple.iokit.IOHIDFamily -- an external kext -- so its metaclass must *not* register during
   early boot: it is registered between OSMetaClass::preModLoad() and postModLoad() by its own
   start() path. So this object is the archive's one "late" object, exactly like
   package/Touch/DaguHidInput.cpp and package/Backlight/DaguBacklight.cpp: __DATA,__mod_init_func is
   removed with llvm-objcopy, __GLOBAL__sub_I_DaguSensorHid.cpp is globalized, and the driver calls
   it by hand. Remove either half of that staging and the class registers too early.

The archive is not folded into libShengUfs.a: the sensors are independent of the storage stack, and
an archive whose only entry point is called from the board glue (next to dagu_buttons_probe() in
DaguDisplayGlue.cpp) must be force-loaded or its members are never pulled in:
    KERNEL_EXTRA_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-sensors/libDaguSensors.a
which this board expresses as CONFIG_XNU_EXTRA_LD_ARCHIVES, like the buttons and accelerator archives.

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is
found through UNIXNU_DEVICE -- the variable the build exports for exactly this -- as dagu-buttons.py
and dagu-power-platform.py do. The compile flags, defines and include paths come from one XNU compile
record, so the objects are compiled exactly as the kernel would compile them.
"""
import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguSensors.a"
OUTPUT_DIR = "build/dagu-sensors"

# (package/Sensors subdirectory, file) -- compiled in place, staged never. The probe is a plain TU:
# it owns no OSMetaClass, and its file-scope objects are two zero-initialised scalars
# (gProbeStarted, gMotionOk) -- no constructor, no __GLOBAL__sub_I_*.
PLAIN_SOURCES = [
    ("hub", "DaguSensorHub.cpp"),
    ("hub", "DaguLidClamshell.cpp"),
    ("hub", "DaguSensorHubProbe.cpp"),
    ("dagu", "DaguHall.cpp"),
    ("dagu", "DaguFuelGauge.cpp"),
    ("qcom", "DaguPmicPower.cpp"),
]

# The one class-bearing TU whose parent is in __kernel__: keeps its __mod_init_func entry so early
# boot registers it (docstring rule 1).
POWER_SOURCE = ("hub", "DaguPowerSource.cpp")
POWER_INITIALIZER = "__GLOBAL__sub_I_DaguPowerSource.cpp"
# One function pointer, 8 bytes on arm64: exactly one entry = exactly one metaclass registration.
MOD_INIT_SECTION = "__mod_init_func"
MOD_INIT_ENTRY = 8

# The one *late* object (docstring rule 3): its parent is in IOHIDFamily, so its __mod_init_func slot
# is stripped and its initializer is globalized for DaguSensorHid.cpp to call between
# OSMetaClass::preModLoad() and postModLoad(). Compiled like every other object, staged by objcopy.
LATE_SOURCES = [("hub", "DaguSensorHid.cpp")]
LATE_INITIALIZER = "__GLOBAL__sub_I_DaguSensorHid.cpp"

# The 21H461 IOHIDDevice declaration DaguSensorHid.cpp includes. dagu-gop-display.py writes it (it is
# generated from this board's own kernel audit, not from an SDK), so this archive only reads it.
HID_INCLUDE_DIR = "build/native-legacy-display"
HID_HEADER = "IOKit/hid/IOHIDDevice.h"

# What the hub, the probe, the collectors and the motion driver must export once the archive is built.
REQUIRED = ["_dagu_sensors_probe", "_dagu_sensors_handle_command", "_dagu_power_source_start",
            "_dagu_hall_init", "_dagu_fuel_gauge_init", "_dagu_pmic_power_init",
            "_dagu_sensor_hid_start", "_dagu_sensor_hid_tick", "_dagu_sensor_motion_set_orient",
            "_dagu_sensor_get_battery_temp_dc"]

# The metaclass staging API only the late object may reference (v11 deadlock, docstring rule 2).
STAGING = ("preModLoad", "postModLoad")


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


def symbol_type(listing, name):
    """The nm type letter of `name` ('' when the symbol is absent)."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-1] == name:
            return fields[-2]
    return ""


def defines_initializer(listing):
    """True when the object *defines* a __GLOBAL__sub_I_* symbol (an undefined reference does not count).

    DaguPowerSource.cpp is the one object allowed to answer True with its own slot still in place:
    its initializer is the metaclass registration early boot runs through __mod_init_func.
    DaguSensorHid.late.o also defines one, but with the slot stripped -- it is globalized and called
    by hand. Every other object must be bare.
    """
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "__GLOBAL__sub_I" in fields[-1] and fields[-2] != "U":
            return True
    return False


def defines_symbol(listing, name):
    """True when `name` is defined (not imported) by the target."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-1] == name and fields[-2] not in ("U", "u"):
            return True
    return False


def undefined_symbols(target):
    """The undefined references of one object or archive (`nm -u`).

    Per object, not per archive: the late motion object is *supposed* to reference the metaclass
    staging API, so an archive-wide "no preModLoad" test would either fail on a correct archive or
    have to be dropped. The v11 regression is ring-fenced object by object below instead.
    """
    return subprocess.run(["xcrun", "nm", "-u", str(target)], capture_output=True, text=True).stdout


def find_objcopy():
    """llvm-objcopy, the tool dagu-gop-display.py stages the touch/backlight objects with."""
    found = shutil.which("llvm-objcopy")
    if found:
        return found
    for candidate in (Path.home() / "llvm-env/bin/llvm-objcopy",
                      Path("/opt/homebrew/opt/llvm/bin/llvm-objcopy"),
                      Path("/usr/local/opt/llvm/bin/llvm-objcopy"),
                      Path("/opt/local/libexec/llvm-20/bin/llvm-objcopy")):
        if candidate.is_file():
            return str(candidate)
    raise SystemExit("llvm-objcopy not found (brew install llvm)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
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
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Sensors")
    sensors = device / "package/Sensors"
    for subdir, name in PLAIN_SOURCES + [POWER_SOURCE] + LATE_SOURCES:
        if not (sensors / subdir / name).is_file():
            raise SystemExit(f"Sensors source missing: {sensors / subdir / name}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # types.h resolves as "types.h" from package/common, the logger as "DebugUtil/DebugUtil.h"; the
    # collectors reach the shared SoC layer through package/qcom (qcom/clk, qcom/geni, qcom/pinctrl), whose
    # headers include "mmio/DaguMmio.h"/"DaguMmio.h" out of package/common and package/common/mmio, and each
    # Sensors subdirectory supplies its own headers. package/Backlight is deliberately gone: no Sensors source
    # includes package/Backlight's GENI header or the package/common/qcom transition shim any more -- the GCC vote, the
    # pads and the I2C transactions are libDaguQcom.a's (QcomClk, QcomTlmm, QcomGeniI2cBus).
    # DaguSensorHid.cpp includes <IOKit/hid/IOHIDDevice.h>, which no XNU export header provides: it is
    # the 21H461 declaration dagu-gop-display.py generates from this board's own kernel audit. It must
    # already be in the tree (the display component is built first), and it goes after the XNU headers
    # in the search order, which appending here does.
    hid_include = tree / HID_INCLUDE_DIR
    if not (hid_include / HID_HEADER).is_file():
        raise SystemExit(f"{hid_include / HID_HEADER} missing; the 21H461 IOHIDDevice header is "
                         "generated by scripts/dagu/dagu-gop-display.py -- build the display component "
                         "first")
    includes = []
    for path in (device / "package",
                 device / "package/common",
                 device / "package/common/mmio",
                 device / "package/qcom",
                 sensors / "hub",
                 sensors / "dagu",
                 sensors / "qcom",
                 hid_include):
        includes += ["-I", str(path)]

    plain_objects = []
    for subdir, name in PLAIN_SOURCES:
        obj = out / (Path(name).stem + ".o")
        source = sensors / subdir / name
        result = run(command_for(record, source, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (Path(name).stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        plain_objects.append(obj)

    # The class-bearing object is compiled by the same command line and archived as-is: its
    # __DATA,__mod_init_func slot is what lets early boot register the metaclass next to
    # IOPMPowerSource. Nothing is stripped, nothing is called from a runtime thread.
    power_subdir, power_name = POWER_SOURCE
    power_obj = out / (Path(power_name).stem + ".o")
    result = run(command_for(record, sensors / power_subdir / power_name, power_obj, FLAGS + includes),
                 cwd=record["directory"], log_path=out / (Path(power_name).stem + "-compile.log"))
    if result.returncode:
        raise SystemExit(f"{power_name} compile failed:\n" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])

    # The late object (docstring rule 3). Compiled by the same command line as everything else -- its
    # IOHIDDevice imports must be the ones the kernel resolves -- then stripped of the
    # __DATA,__mod_init_func slot that would register the metaclass at early boot, with its initializer
    # globalized so DaguSensorHid.cpp can run it between preModLoad and postModLoad.
    objcopy = find_objcopy()
    late_objects = []
    for subdir, name in LATE_SOURCES:
        stem = Path(name).stem
        obj = out / (stem + ".o")
        late = out / (stem + ".late.o")
        result = run(command_for(record, sensors / subdir / name, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        staged = subprocess.run([objcopy, f"--remove-section=__DATA,{MOD_INIT_SECTION}",
                                 f"--globalize-symbol={LATE_INITIALIZER}", str(obj), str(late)],
                                capture_output=True, text=True)
        if staged.returncode:
            raise SystemExit(f"{name} staging failed:\n" + (staged.stdout or "")[-2000:]
                             + (staged.stderr or "")[-2000:])
        late_objects.append(late)

    # ---- gates -----------------------------------------------------------------------------------
    # The v11 deadlock (OSMetaClass::preModLoad from a runtime thread against OSKext::load(),
    # sStalledClassesLock vs sKextLock) is guarded per object, because the archive now legitimately
    # contains one staged object: only DaguSensorHid.late.o may reference the staging API at all.
    for obj in plain_objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries:
            raise SystemExit(f"{obj.name}: unexpected __DATA,__mod_init_func "
                             f"({entries} bytes); only DaguPowerSource.cpp has a class to register")
        if defines_initializer(symbols(obj, global_only=False)):
            raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")
        undefined = undefined_symbols(obj)
        for forbidden in STAGING:
            if forbidden in undefined:
                raise SystemExit(f"{obj.name}: references {forbidden}; only DaguSensorHid.late.o "
                                 "stages a metaclass, everything else must stay runtime-free")

    power_mod_init = section_sizes(power_obj).get(MOD_INIT_SECTION, 0)
    if power_mod_init != MOD_INIT_ENTRY:
        raise SystemExit(f"{power_obj.name}: expected exactly one {MOD_INIT_ENTRY}-byte "
                         f"__DATA,{MOD_INIT_SECTION} entry (early-boot metaclass registration), "
                         f"found {power_mod_init} bytes")
    if not defines_initializer(symbols(power_obj, global_only=False)):
        raise SystemExit(f"{power_obj.name}: no {POWER_INITIALIZER} to run from its "
                         f"__mod_init_func entry")
    undefined = undefined_symbols(power_obj)
    for forbidden in STAGING:
        if forbidden in undefined:
            raise SystemExit(f"{power_obj.name}: references {forbidden}; its parent is in __kernel__, "
                             "so it registers through its own __mod_init_func slot and never at runtime")

    for late in late_objects:
        entries = section_sizes(late).get(MOD_INIT_SECTION, 0)
        if entries:
            raise SystemExit(f"{late.name}: __DATA,{MOD_INIT_SECTION} still holds {entries} bytes; "
                             "the slot must be stripped so the class is not registered at early boot")
        if not defines_symbol(symbols(late, global_only=False), LATE_INITIALIZER):
            raise SystemExit(f"{late.name}: {LATE_INITIALIZER} is not defined; the metaclass could "
                             "never be registered, because nothing else can run that initializer")

    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    # One object per source, power source included: nothing replaces anything any more. The late
    # object sits beside its plain sibling (both define the class; only the late one is archived).
    members = plain_objects + [power_obj] + late_objects
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in members], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))

    print(f"DaguSensors: {archive} ({len(members)} objects; force-load it, "
          "dagu_sensors_probe is only called from the board glue)")


if __name__ == "__main__":
    main()
