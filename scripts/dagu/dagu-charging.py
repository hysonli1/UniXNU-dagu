#!/usr/bin/env python3
"""Build the M5 charging archive for dagu (package/Power/charging) into build/dagu-charging/libDaguCharging.a.

M5 is the safe-current-raise + software JEITA driver for the PM8150B (SMB5) charger. It is two files:

    DaguChargingCore.h   the pure decision engine: the 50 mA/LSB encoder, the four port rows, the SDP
                         500 mA floor, the 3000 mA hard clamp, both SW JEITA directions with their
                         hysteresis, the four-register write whitelist, the ordered plan and the plan
                         executor. No IOKit, no kernel, no state: package/Power/charging/tests drives
                         it on the host.
    DaguCharging.cpp     the board half: maps the four PMIC arbiter windows, resolves the four smb5
                         PPIDs to APIDs, proves EE0 ownership, runs one SPMI observer pass per cycle
                         and hands the plan to that same executor.

Both the SPMI constants and the byte transfer path now come from package/common/qcom/DaguSpmiV5.h --
the one shared v5 arbiter in this tree -- so this archive owns no arbiter arithmetic. That header also
enforces the write gate (`ownerEe == 0` before a byte reaches the FIFO), which is the second half of
the red line the module's own transport checks.

Three entry points, all plain C so the archive links without C++ mangling:

    dagu_charging_init()          boot init; idempotent, reads `dagu-chg` (absent = on, 0 = probe only)
    dagu_charging_tick()          the periodic pass, driven from the sensors hub's 10 ms heartbeat
    dagu_chg_handle_command()     the `chg.*` console family (chg.status / chg.limit / chg.en /
                                  chg.apply / chg.help)

Staging rule (the same one DaguPmicPower.cpp has to keep): this object must carry neither a
__DATA,__mod_init_func entry nor a __GLOBAL__sub_I_* symbol. The archive is force-loaded into the
kernel, and a C++ static initializer there would run before anything has set up the memory it touches.
The gates at the bottom fail the build rather than the boot.

Nothing in the kernel refers to the entry points except two weak imports -- dagu_charging_init() from
package/Display/DaguDisplayGlue.cpp next to dagu_buttons_probe()/dagu_sensors_probe(), and
dagu_chg_handle_command() from package/UsbDagu/DaguUsbCdc.cpp -- so without -force_load its members
are never pulled in. That is the hook configs/dagu_defconfig already expresses as
CONFIG_XNU_EXTRA_LD_ARCHIVES:

    CONFIG_XNU_EXTRA_LD_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-charging/libDaguCharging.a

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is
found through UNIXNU_DEVICE -- the variable the build exports for exactly this -- as dagu-sensors.py and
dagu-buttons.py do. The compile flags, defines and include paths come from one XNU compile record, so
the object is compiled exactly as the kernel would compile it.
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguCharging.a"
OUTPUT_DIR = "build/dagu-charging"

# (package/Power/charging file) -- compiled in place, staged never. One TU, one object, told apart from
# the module's other C++ only by its header: there is no class, no thread and no metaclass here.
SOURCES = ["DaguCharging.cpp"]

# What the kernel and the console refer to by name. Missing any of these means the archive is
# force-loaded and still dead, which the link would not report (the imports are weak).
REQUIRED = ["_dagu_charging_init", "_dagu_charging_tick", "_dagu_chg_handle_command"]

# The one-way dependency on package/Sensors (scripts/dagu/dagu-sensors.py). It must stay an *import*:
# if this archive ever defined it, the charger would be carrying a second copy of the hub's snapshot
# instead of reading the one the fuel gauge publishes.
TEMP_HOOK = "_dagu_sensor_get_battery_temp_dc"

MOD_INIT_SECTION = "__mod_init_func"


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


def symbol_type(listing, name):
    """The nm type letter of `name` ('' when the symbol is absent)."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-1] == name:
            return fields[-2]
    return ""


def defines_initializer(listing):
    """True when the object *defines* a __GLOBAL__sub_I_* symbol (an undefined reference does not count)."""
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
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Power/charging")
    charging = device / "package/Power/charging"
    for name in SOURCES:
        if not (charging / name).is_file():
            raise SystemExit(f"charging source missing: {charging / name}")
    if not (device / "package/common/qcom/DaguSpmiV5.h").is_file():
        raise SystemExit("package/common/qcom/DaguSpmiV5.h missing; the SPMI byte path is shared")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # types.h resolves as "types.h" from package/common, the logger as "DebugUtil/DebugUtil.h", and the
    # shared arbiter as "qcom/DaguSpmiV5.h" -- which is why package/common itself has to be on the
    # search path, not only package/common/qcom. The module's own two headers come from its directory.
    includes = []
    for path in (device / "package",
                 device / "package/common",
                 device / "package/common/qcom",
                 device / "package/Power/charging"):
        includes += ["-I", str(path)]

    objects = []
    for name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, charging / name, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (Path(name).stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # ---- gates -----------------------------------------------------------------------------------
    for obj in objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries:
            raise SystemExit(f"{obj.name}: unexpected __DATA,{MOD_INIT_SECTION} ({entries} bytes); "
                             "the archive is force-loaded, so a static constructor would run at "
                             "early boot in memory nothing has set up yet")
        if defines_initializer(symbols(obj, global_only=False)):
            raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")

    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))
    # The temperature hook must stay an import (package/Sensors owns the gauge). A defined copy here
    # would compile, link -- and silently read a snapshot nobody ever updates.
    if symbol_type(listing, TEMP_HOOK) not in ("U", "w"):
        raise SystemExit(f"{ARCHIVE_NAME} must only import {TEMP_HOOK} (package/Sensors owns it); "
                         f"nm says type '{symbol_type(listing, TEMP_HOOK) or 'absent'}'")

    print(f"DaguCharging: {archive} ({len(objects)} object(s); force-load it, every entry point is "
          "reached through a weak import)")


if __name__ == "__main__":
    main()
