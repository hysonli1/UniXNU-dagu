#!/usr/bin/env python3
"""Build the EPSS CPU-frequency archive for dagu (package/Performance/epss) into
build/dagu-epss/libDaguEpss.a.

The module was split out of package/Power so that the one owner of the SM8250-AC EPSS register
windows is also the one owner of the per-core telemetry derived from them:

    DaguEpssCore.h   the pure decision engine: LUT decode, cap selection, the core_count reconcile,
                     vote/restore. No IOKit, no kernel, no state -- package/Performance/epss/tests
                     drives it on the host.
    DaguEpss.cpp     the board half: maps the three 4 KiB windows (0x18591000/2000/3000), decodes
                     the LUTs, reads/writes REG_PERF_STATE, verifies the readback, and answers the
                     `cpu.freq` / `cpu.lut` / `cpu.help` console family.
    DaguEpss.h       the two plain-C exports plus the sixteen HWMonitor value slots the driver
                     registers and publishes:
                         cpu.<0..7>.freq_mhz   group "cpu", unit "MHz", U64, BASIC
                         cpu.<0..7>.domain     group "cpu", unit "",    U64, DETAIL

Consumers (HUD / USB console / sysctl) read those slots by path, so moving the MMIO here retires
the second mapping that used to live in package/Common/hwmonitor/providers/HwMonSysProviders.cpp;
that provider keeps only sys.* / cpu.model / cpu.count / mem.*.

Two entry points, both plain C so the archive links without C++ mangling:

    dagu_epss_init()             boot init; idempotent, reads `dagu-epss` (absent = probe only)
    dagu_epss_handle_command()   the `cpu.*` console family

Nothing in the kernel refers to either by a strong reference: dagu_epss_init() is a weak import
from package/Power/DaguPlatformReset.cpp and dagu_epss_handle_command() a weak import from the USB
console, so without -force_load the members are never pulled in. That is why the board link line
has to carry it (CONFIG_XNU_EXTRA_LD_ARCHIVES in configs/dagu_defconfig):

    -Wl,-force_load,<tree>/build/dagu-epss/libDaguEpss.a

Staging rule (the same one package/Power/charging keeps): this object must carry neither a
__DATA,__mod_init_func entry nor a __GLOBAL__sub_I_* symbol. The archive is force-loaded into the
kernel, and a C++ static initializer there would run before the monitor table or the window it
touches exists. The gates below fail the build rather than the boot.

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is
found through UNIXNU_DEVICE -- the variable the build exports for exactly this, as dagu-charging.py
and dagu-sensors.py do. Compile flags, defines and include paths come from one XNU compile record,
so the object is compiled exactly as the kernel would compile it.
"""
import argparse
import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

# The four flags the module's contract names, mirroring dagu-charging.py: this TU is force-loaded
# into the kernel, so exceptions/RTTI would drag in runtime the kernel does not have.
FLAGS = ["-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguEpss.a"
OUTPUT_DIR = "build/dagu-epss"

# Compile in place, staged never: one TU, one object.
SOURCES = ["DaguEpss.cpp"]

# What the kernel and the console refer to by name. Missing either means the archive is force-loaded
# and still dead, which the link would not report (both imports are weak).
REQUIRED = ["dagu_epss_init", "dagu_epss_handle_command"]

# The monitor publications the driver must import. A build that dropped them compiles and links
# (the headers are inline) and silently stops updating cpu.<N>.freq_mhz, which is the failure this
# gate exists for: the archive is the only publisher of those slots.
REQUIRED_IMPORTS = ["hw_mon_register_value", "hw_mon_publish_u64"]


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


def load_gate(device):
    """Import package/Common/gate/macho_gate.py from the checkout being built.

    The late import (after --checkout/UNIXNU_DEVICE is resolved) keeps the gate that runs tied to
    the tree under test instead of to whichever copy this script sits next to.
    """
    gate_path = device / "package" / "Common" / "gate" / "macho_gate.py"
    if not gate_path.is_file():
        raise SystemExit(f"{gate_path} is missing; the device checkout is incomplete")
    # A device gate must not leave build droppings in the device repo; importing the module would
    # otherwise drop package/Common/gate/__pycache__/ next to the source (as check-modules.py notes).
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("dagu_epss_macho_gate", gate_path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)  # the gate has no import-time side effects
    return module


def names_in(listing, wanted):
    """True when `listing` (a set of nm symbol names) carries `wanted` in either underscore form."""
    return wanted in listing or "_" + wanted in listing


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
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Performance/epss")
    epss = device / "package/Performance/epss"
    for name in SOURCES:
        if not (epss / name).is_file():
            raise SystemExit(f"EPSS source missing: {epss / name}")
    for header in ("DaguEpss.h", "DaguEpssCore.h"):
        if not (epss / header).is_file():
            raise SystemExit(f"EPSS header missing: {epss / header}")
    # The module publishes through this header and nothing else; a checkout where it moved is a
    # checkout where the archive would register nothing and every reader would go blind.
    if not (device / "package/Common/hwmonitor/HWMonitor.h").is_file():
        raise SystemExit("package/Common/hwmonitor/HWMonitor.h missing; the monitor contract is shared")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # `types.h` and `hwmonitor/HWMonitor.h` resolve from package/Common, the module's own headers
    # from its directory. Those two are the whole include surface; nothing here reaches package/.
    includes = ["-I", str(device / "package/Common"), "-I", str(epss)]

    objects = []
    for name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, epss / name, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (Path(name).stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # ---- gates -----------------------------------------------------------------------------------
    gate = load_gate(device)
    try:
        for obj in objects:
            gate.assert_mod_init_slots(obj, 0)
            gate.assert_no_ctors(obj)

        archive = out / ARCHIVE_NAME
        archive.unlink(missing_ok=True)
        subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects],
                       check=True)

        members = gate.archive_members(archive)
        if members != [Path(name).stem + ".o" for name in SOURCES]:
            raise gate.GateError(f"{ARCHIVE_NAME}: unexpected members {members}")

        # The same zero-constructor promise, re-checked on the packaged archive (an archive with a
        # stray member would carry the initializer the per-object gate just rejected).
        gate.assert_mod_init_slots(archive, 0)
        gate.assert_no_ctors(archive)
        gate.assert_required_symbols(archive, REQUIRED)

        undefined = gate.undefined_symbols(archive)
        missing = [name for name in REQUIRED_IMPORTS if not names_in(undefined, name)]
        if missing:
            raise gate.GateError(
                f"{ARCHIVE_NAME} does not import " + ", ".join(missing)
                + "; the cpu.<N>.freq_mhz/domain slots would never be registered or published")
    except gate.GateError as error:
        raise SystemExit(str(error)) from error

    print(f"DaguEpss: {archive} ({len(objects)} object(s); 0 __mod_init_func slots, 0 static "
          "constructors; publishes cpu.0..7.freq_mhz + cpu.0..7.domain through HWMonitor; "
          "force-load it, every entry point is reached through a weak import)")


if __name__ == "__main__":
    main()
