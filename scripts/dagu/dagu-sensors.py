#!/usr/bin/env python3
"""Build the M1 Sensors Hub P0 stack for dagu (package/Sensors) into build/dagu-sensors/libDaguSensors.a.

P0 is three layers, none of which owns an IOKit class except the last:

    hub/       DaguSensorHub.cpp        the merged snapshot (seqlock) and the `sensor.*` console family;
               DaguLidClamshell.cpp     lid policy: the published cell, the clamshell notification;
               DaguPowerSource.cpp      the IOPMPowerSource the UI reads (the one OSMetaClass here);
               DaguSensorHubProbe.cpp   the boot-arg gate `dagu-sensors=<mask>` and the single poll thread;
    dagu/      DaguHall.cpp             the two TLMM hall pads (GPIO 110/121), debounced;
               DaguFuelGauge.cpp        the BQ27Z561 pair over two GENI I2C engines;
    qcom/      DaguPmicPower.cpp        the qpnp-smb5 charger over the SPMI observer channels.

Two staging rules, both inherited from the modules that proved them:

Registration rules, both inherited from the modules that proved them:

1. DaguPowerSource.cpp is the one TU here with an OSMetaClass, and it keeps its own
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
   the memory those objects might touch.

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
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguSensors.a"
OUTPUT_DIR = "build/dagu-sensors"

# (package/Sensors subdirectory, file) -- compiled in place, staged never. The probe is a plain TU:
# it owns no OSMetaClass, and its only file-scope object is a zero-initialised UINT32.
PLAIN_SOURCES = [
    ("hub", "DaguSensorHub.cpp"),
    ("hub", "DaguLidClamshell.cpp"),
    ("hub", "DaguSensorHubProbe.cpp"),
    ("dagu", "DaguHall.cpp"),
    ("dagu", "DaguFuelGauge.cpp"),
    ("qcom", "DaguPmicPower.cpp"),
]

# The one class-bearing TU: keeps its __mod_init_func entry so early boot registers it (docstring).
POWER_SOURCE = ("hub", "DaguPowerSource.cpp")
POWER_INITIALIZER = "__GLOBAL__sub_I_DaguPowerSource.cpp"
# One function pointer, 8 bytes on arm64: exactly one entry = exactly one metaclass registration.
MOD_INIT_SECTION = "__mod_init_func"
MOD_INIT_ENTRY = 8

# What the hub, the probe and the collectors must export once the archive is built.
REQUIRED = ["_dagu_sensors_probe", "_dagu_sensors_handle_command", "_dagu_power_source_start",
            "_dagu_hall_init", "_dagu_fuel_gauge_init", "_dagu_pmic_power_init"]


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

    DaguPowerSource.cpp is the one object allowed to answer True: its initializer is the metaclass
    registration early boot runs through the __mod_init_func slot. Every other object must be bare.
    """
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "__GLOBAL__sub_I" in fields[-1] and fields[-2] != "U":
            return True
    return False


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
    for subdir, name in PLAIN_SOURCES + [POWER_SOURCE]:
        if not (sensors / subdir / name).is_file():
            raise SystemExit(f"Sensors source missing: {sensors / subdir / name}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # types.h resolves as "types.h" from package/common, the logger as "DebugUtil/DebugUtil.h"; the
    # collectors reach Sm8250Qcom.h through package/common/qcom and GeniI2c.h through package/Backlight
    # (DaguFuelGauge.cpp's __has_include fallback), and each Sensors subdirectory supplies its own headers.
    includes = []
    for path in (device / "package",
                 device / "package/common",
                 device / "package/common/qcom",
                 device / "package/Backlight",
                 sensors / "hub",
                 sensors / "dagu",
                 sensors / "qcom"):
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

    # Gates. The plain objects must carry no initializer at all; the power source must carry exactly
    # one 8-byte slot and define the initializer that slot points at.
    for obj in plain_objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries:
            raise SystemExit(f"{obj.name}: unexpected __DATA,__mod_init_func "
                             f"({entries} bytes); only DaguPowerSource.cpp has a class to register")
        if defines_initializer(symbols(obj, global_only=False)):
            raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")
    power_mod_init = section_sizes(power_obj).get(MOD_INIT_SECTION, 0)
    if power_mod_init != MOD_INIT_ENTRY:
        raise SystemExit(f"{power_obj.name}: expected exactly one {MOD_INIT_ENTRY}-byte "
                         f"__DATA,{MOD_INIT_SECTION} entry (early-boot metaclass registration), "
                         f"found {power_mod_init} bytes")
    if not defines_initializer(symbols(power_obj, global_only=False)):
        raise SystemExit(f"{power_obj.name}: no {POWER_INITIALIZER} to run from its "
                         f"__mod_init_func entry")
    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    # One object per source, power source included: nothing replaces anything any more.
    members = plain_objects + [power_obj]
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in members], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))
    # No member may reach for the metaclass staging API: that path deadlocked against OSKext::load()
    # in v11 (sStalledClassesLock vs sKextLock), and the archive must never grow it back.
    undefined = subprocess.run(["xcrun", "nm", "-u", str(archive)], capture_output=True, text=True).stdout
    for forbidden in ("preModLoad", "postModLoad"):
        if forbidden in undefined:
            raise SystemExit(f"{ARCHIVE_NAME}: unresolved reference to {forbidden}; DaguPowerSource "
                             "must register through its own __mod_init_func slot, not at runtime")

    print(f"DaguSensors: {archive} ({len(members)} objects; force-load it, "
          "dagu_sensors_probe is only called from the board glue)")


if __name__ == "__main__":
    main()
