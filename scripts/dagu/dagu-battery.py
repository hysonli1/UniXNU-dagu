#!/usr/bin/env python3
"""Build the dagu battery stack (package/Power/battery) into build/dagu-battery/libDaguBattery.a.

`battery/` is the self-contained power-source module of package/Power: it was carved out of
package/Sensors so the battery no longer shares a thread, a snapshot or a boot argument with the sensor
hub. Four layers, five TUs:

    fuel/DaguFuelGauge.cpp      the two TI BQ27Z561 gauges (one per half of the 1S2P pack) over two
                                QUPv3 GENI I2C engines, 0x55 on each; the register map and the combine are
                                in fuel/DaguFuelGaugeCore.h
    pmic/DaguPmicPower.cpp      the qpnp-smb5 (PM8150B) charger read through the SPMI arbiter's observer
                                channels (read-only: nothing here writes a PMIC register); the decode is in
                                pmic/DaguPmicPowerCore.h
    source/DaguPowerSource.cpp  the one IOPMPowerSource subclass the power manager / menu bar reads
    DaguBatteryHub.cpp          the 2 s collection thread, the `power.battery.*` / `power.pmic.*`
                                HWMonitor value slots and the `battery.*` console family

Staging rules -- the reason this script exists instead of a plain `ar`:

1. source/DaguPowerSource.cpp is the archive's ONLY class-bearing TU, and its parent (IOPMPowerSource)
   lives in __kernel__. It keeps its own __DATA,__mod_init_func entry so OSMetaClass registers during
   XNU's single-threaded early boot, right after it -- the DaguGpuBringUpService path. The slot must be
   exactly one 8-byte function pointer. v11 instead stripped the slot, globalized the initializer and
   called OSMetaClass::preModLoad() from a runtime kernel thread, which is an AB-BA deadlock against
   OSKext::load() (sStalledClassesLock vs sKextLock). So the slot is *required*, and no object at all may
   reference preModLoad/postModLoad.

2. Every other object (DaguBatteryHub.o, DaguFuelGauge.o, DaguPmicPower.o) must carry neither a
   __DATA,__mod_init_func entry nor a __GLOBAL__sub_I_* symbol: they are plain drivers, and a lingering
   initializer would construct something at kext load before the memory it touches exists.

3. The stack is autonomous. No object may import a package/Sensors symbol (the old
   _dagu_sensor_get_battery_temp_dc hook, the hub's update entry points): that dependency is exactly what
   the split removed, and a re-introduced weak import would compile and link silently.

What the kernel refers to by name (missing any of these means the archive is force-loaded and still dead,
because the callers reach it through weak imports):

    _dagu_battery_probe            package/Display/DaguDisplayGlue.cpp
    _dagu_battery_handle_command   package/UsbDagu/DaguUsbCdc.cpp
    _dagu_power_source_start       the hub (and, historically, package/Sensors)
    _dagu_fuel_gauge_init          the hub
    _dagu_pmic_power_init          the hub

The archive has to be force-loaded, the same way the sensors/charger archives are:

    CONFIG_XNU_EXTRA_LD_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-battery/libDaguBattery.a

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is found
through UNIXNU_DEVICE -- the variable the build exports for exactly this -- as dagu-sensors.py and
dagu-charging.py do. Compile flags, defines and include paths come from one XNU compile record, so every
object is compiled exactly as the kernel would compile it.
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguBattery.a"
OUTPUT_DIR = "build/dagu-battery"

# (package/Power/battery subdirectory, file) -- compiled in place, staged never. None of these owns an
# OSMetaClass; their file-scope state is POD, so they contribute nothing to __DATA,__mod_init_func.
PLAIN_SOURCES = [
    ("", "DaguBatteryHub.cpp"),
    ("fuel", "DaguFuelGauge.cpp"),
    ("pmic", "DaguPmicPower.cpp"),
]

# The one class-bearing TU whose parent is in __kernel__: keeps its __mod_init_func entry (rule 1).
POWER_SOURCE = ("source", "DaguPowerSource.cpp")
POWER_INITIALIZER = "__GLOBAL__sub_I_DaguPowerSource.cpp"
# One function pointer, 8 bytes on arm64: exactly one entry = exactly one metaclass registration.
MOD_INIT_SECTION = "__mod_init_func"
MOD_INIT_ENTRY = 8

# The metaclass staging API no object in this archive may reference (rule 1).
STAGING = ("preModLoad", "postModLoad")

# The exports the kernel and the console reach through weak imports.
REQUIRED = ["_dagu_battery_probe", "_dagu_battery_handle_command", "_dagu_power_source_start",
            "_dagu_fuel_gauge_init", "_dagu_pmic_power_init"]

# Symbols that would mean the stack is still wired into package/Sensors (rule 3).
SENSORS_SYMBOLS = ("_dagu_sensor_get_battery_temp_dc", "_dagu_sensor_hub_update_fuel",
                   "_dagu_sensor_hub_update_pmic", "_dagu_sensors_probe")

# The authoritative temperature slot charging reads; it has to be in the object's strings, or the read is
# aimed at a path nobody publishes (a typo compiles and links, and reports "no temperature" forever).
TEMP_NODE = "power.battery.temp_deci_c"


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

    DaguPowerSource.o is the one object allowed to answer True with its own slot still in place: its
    initializer is the metaclass registration early boot runs through __mod_init_func.
    """
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "__GLOBAL__sub_I" in fields[-1] and fields[-2] != "U":
            return True
    return False


def undefined_symbols(target):
    """The undefined references of one object or archive (`nm -u`).

    Per object, not per archive: the check below is "this object must not reach back into
    package/Sensors", and a per-object listing is what pinpoints the offender.
    """
    return subprocess.run(["xcrun", "nm", "-u", str(target)], capture_output=True, text=True).stdout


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
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Power/battery")
    battery = device / "package/Power/battery"
    for subdir, name in PLAIN_SOURCES + [POWER_SOURCE]:
        source = battery / subdir / name if subdir else battery / name
        if not source.is_file():
            raise SystemExit(f"battery source missing: {source}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # "types.h" from package/Common, "DebugUtil/DebugUtil.h" likewise, "hwmonitor/HWMonitor.h" from
    # package/Common as well, the shared SoC layer (qcom/clk, qcom/geni, qcom/pinctrl, qcom/spmi) through
    # package/_Qcom, "mmio/DaguMmio.h" out of package/Common/mmio, and this module's own headers from
    # battery/ plus its three subdirectories.
    includes = []
    for path in (battery,
                 battery / "fuel",
                 battery / "pmic",
                 battery / "source",
                 device / "package",
                 device / "package/Common",
                 device / "package/Common/mmio",
                 device / "package/_Qcom"):
        includes += ["-I", str(path)]

    objects = []
    for subdir, name in PLAIN_SOURCES:
        source = battery / subdir / name if subdir else battery / name
        obj = out / (Path(name).stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, source, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (Path(name).stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append((obj, False))

    # The class-bearing object is compiled by the same command line and archived as-is: its
    # __DATA,__mod_init_func slot is what lets early boot register the metaclass next to IOPMPowerSource.
    # Nothing is stripped, nothing is called from a runtime thread.
    power_subdir, power_name = POWER_SOURCE
    power_obj = out / (Path(power_name).stem + ".o")
    result = subprocess.run(
        [str(part) for part in command_for(record, battery / power_subdir / power_name, power_obj,
                                           FLAGS + includes)],
        cwd=record["directory"], capture_output=True, text=True)
    (out / (Path(power_name).stem + "-compile.log")).write_text(
        (result.stdout or "") + (result.stderr or ""))
    if result.returncode:
        raise SystemExit(f"{power_name} compile failed:\n" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append((power_obj, True))

    # ---- gates -----------------------------------------------------------------------------------
    for obj, is_power_source in objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if is_power_source:
            if entries != MOD_INIT_ENTRY:
                raise SystemExit(f"{obj.name}: expected exactly one {MOD_INIT_ENTRY}-byte "
                                 f"__DATA,{MOD_INIT_SECTION} entry (early-boot metaclass "
                                 f"registration), found {entries} bytes")
            if not defines_initializer(symbols(obj, global_only=False)):
                raise SystemExit(f"{obj.name}: no {POWER_INITIALIZER} to run from its "
                                 f"__mod_init_func entry")
        else:
            if entries:
                raise SystemExit(f"{obj.name}: unexpected __DATA,{MOD_INIT_SECTION} ({entries} bytes); "
                                 "only DaguPowerSource.cpp has a class to register")
            if defines_initializer(symbols(obj, global_only=False)):
                raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")

        # Rule 1, second half: the v11 deadlock. No object may stage a metaclass at runtime.
        undefined = undefined_symbols(obj)
        for forbidden in STAGING:
            if forbidden in undefined:
                raise SystemExit(f"{obj.name}: references {forbidden}; DaguPowerSource.o registers "
                                 "through its own __mod_init_func slot and nothing stages at runtime")

        # Rule 3: the stack must not reach back into package/Sensors.
        for symbol in SENSORS_SYMBOLS:
            if symbol in undefined:
                raise SystemExit(f"{obj.name}: imports {symbol}; package/Power/battery must be "
                                 "independent of the sensor hub")

    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj, _ in objects],
                   check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))

    # The archive as a whole must not carry a Sensors import either (the per-object check above is the
    # precise one; this is the belt-and-braces one for a member added later without the loop).
    archive_undefined = undefined_symbols(archive)
    for symbol in SENSORS_SYMBOLS:
        if symbol in archive_undefined:
            raise SystemExit(f"{ARCHIVE_NAME} imports {symbol}; the battery stack must stay autonomous")

    # The temperature contract charging depends on has to be in the object's strings: a typo in the path
    # would compile, link, and silently publish into a slot nobody reads.
    object_text = subprocess.run(["xcrun", "strings", str(archive)], capture_output=True,
                                 text=True).stdout
    if TEMP_NODE not in object_text:
        raise SystemExit(f"{ARCHIVE_NAME} does not carry the {TEMP_NODE} path; package/Power/charging "
                         "would never read a temperature")

    print(f"DaguBattery: {archive} ({len(objects)} objects; force-load it, "
          "dagu_battery_probe is only called from the board glue)")


if __name__ == "__main__":
    main()
