#!/usr/bin/env python3
"""Build the device-common module: the Layer 0 shared services every other module links.

Layer 0 means "owns no hardware engine": the logger (package/common/DebugUtil), the MMIO
window authority (package/common/mmio) and the monitor family (package/common/monitor).  The
SoC-wide register authorities are *Layer 1* and live in their own archive,
build/dagu-qcom/libDaguQcom.a (scripts/dagu/dagu-qcom.py): RPMh, the SPMI v5 bus, GCC, TLMM and
the three GENI blocks.  Each of those owns a register block, a lock or a software bitmap over
shared hardware, so each has to exist exactly once in the kernel -- which is now expressed as
an archive boundary instead of as a comment.

Every translation unit is compiled separately -- the console command parser, the trace ring and
each monitor unit stay independent objects so a target only pulls in what it calls -- and all of
them go into one archive:

    build/dagu-common/DebugUtil.o
    build/dagu-common/DebugTrace.o
    build/dagu-common/DebugConsole.o
    build/dagu-common/DaguMmio.o                 (package/common/mmio)
    build/dagu-common/DaguNodeRegistry.o        (package/common/monitor/core)
    build/dagu-common/KlogRing.o                (package/common/monitor/core)
    build/dagu-common/DaguLogHub.o              (package/common/monitor/core)
    build/dagu-common/DaguMonConsole.o          (package/common/monitor/export)
    build/dagu-common/DaguDiagSysctl.o          (package/common/monitor/export)
    build/dagu-common/DaguSysProviders.o        (package/common/monitor/providers)
    build/dagu-common/DaguHud.o                 (package/common/monitor/hud)
    build/dagu-common/libDaguCommon.a   (ar rcs over all eleven)

This archive is a first-class bottom library, not a passenger in the GPU one.  It is listed
first in configs/dagu_defconfig CONFIG_XNU_EXTRA_LD_ARCHIVES
(-Wl,-force_load,{tree}/build/dagu-common/libDaguCommon.a), immediately followed by
libDaguQcom.a, so the kernel gets exactly one copy of the logger, one copy of the monitor family
and one copy of each register authority.  It used to be expanded member-by-member into
libDaguA650Gmu.a, which made every new TU here ride inside the GPU archive;
scripts/dagu/dagu-gpu-a650-gmu.py no longer merges it, and a new Layer 0 file under
package/common/ only needs this script.  Other modules can opt in later -- by force-loading,
never by absorbing members.

DaguRpmh, QcomClk and QcomTlmm used to ride here.  Wave 1 split them out into
package/qcom/{rpmh,clk,pinctrl} and build/dagu-qcom/libDaguQcom.a, and they are gone from this
list on purpose: compiling any of them here as well would put a second owner of the RPMh TCS
bitmap, the GCC vote register or the TLMM pad table in the same kernel.  Two guards keep that
from creeping back -- dagu-qcom.py refuses to build when a strong symbol it defines is also
defined here (it may only run after this script, which board.toml orders), and
check-modules.py checks the whole force-load set for duplicate strong definitions.

The kernel compile records are the same ones every component uses, so flags, defines and
include paths stay identical to the kernel build.

DaguMonitor v2 (package/common/monitor) rides here too: the registry, the klog
reader, the log hub, the `mon.*` console family, the three runtime sysctls, the
built-in sys/cpu/mem providers and the GOP HUD. Drivers register their own nodes
by calling `dagu_mon_register*()`; no script change is needed to add one, which
is the whole point of the registry. The monitor TUs keep the console's relaxed
warning set (they write MMIO through volatile pointers and the kernel record
defines `volatile=__volatile`), and every one of them is gated for "0 static
constructors" below.

The gate at the end is package/common/gate/macho_gate.py, the same module every other dagu
script and check-modules.py use: 0 __mod_init_func slots and no __GLOBAL__sub_I_* on every
object, checked before `ar` hides the members.  A load-time initializer here would run before
the window it needs is mapped, and the archive is force-loaded, so the whole log path would
break at once rather than silently.
"""
import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

# The monitor TUs were compiled with this relaxed set inside dagu-usb.py before the move:
# MMIO reads through volatile pointers, C99 designators in the fixed tables, and the
# kernel record's `-D volatile=__volatile` make the C++20 deprecation warnings noisy.
MONITOR_FLAGS = [
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
    "-Wno-deprecated-volatile",
    "-Wno-unused-function",
    "-fno-sanitize=signed-integer-overflow",
    "-mgeneral-regs-only",
]


def command_for(record, source, destination, extra):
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


def run(command, cwd, log_path):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--directory", type=Path)
    args = parser.parse_args()

    tree = Path.cwd()
    device_env = os.environ.get("UNIXNU_DEVICE")
    if not device_env:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/common")
    device = Path(device_env).resolve()

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    monitor = device / "package/common/monitor"
    sources = [device / "package/common/DebugUtil" / name
               for name in ("DebugUtil.cpp", "DebugTrace.cpp", "DebugConsole.cpp")]
    sources.append(device / "package/common/mmio" / "DaguMmio.cpp")
    # Layer 1 is NOT here: DaguRpmh (package/qcom/rpmh), QcomClk (package/qcom/clk),
    # QcomTlmm (package/qcom/pinctrl), DaguSpmiV5 (package/qcom/spmi) and the GENI trio
    # (package/qcom/geni) are built into build/dagu-qcom/libDaguQcom.a by
    # scripts/dagu/dagu-qcom.py. They own register blocks, locks and software bitmaps over
    # shared hardware, so exactly one copy of each may exist; keeping them out of this archive
    # is what makes that a boundary instead of a convention. Do not add them back: a second
    # DaguRpmh.o here and in libDaguQcom.a is two owners of the RPMh TCS slots, and
    # dagu-qcom.py fails the build when the two archives define the same strong symbol.
    monitor_sources = [
        monitor / "core" / "DaguNodeRegistry.cpp",
        monitor / "core" / "KlogRing.cpp",
        monitor / "core" / "DaguLogHub.cpp",
        monitor / "export" / "DaguMonConsole.cpp",
        monitor / "export" / "DaguDiagSysctl.cpp",
        monitor / "providers" / "DaguSysProviders.cpp",
        monitor / "hud" / "DaguHud.cpp",
    ]
    sources.extend(monitor_sources)
    for source in sources:
        if not source.is_file():
            raise SystemExit(f"common source missing: {source}")

    out = (args.directory or tree / "build/dagu-common").resolve()
    out.mkdir(parents=True, exist_ok=True)
    includes = [
        "-I", str(device / "package"),
        "-I", str(device / "package/common"),
        "-I", str(device / "package/common/mmio"),
    ]

    objects = []
    for source in sources:
        obj = out / (source.stem + ".o")
        extra = FLAGS + includes + (MONITOR_FLAGS if source in monitor_sources else [])
        result = run(command_for(record, source, obj, extra),
                     cwd=record["directory"],
                     log_path=out / (source.stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{source.stem} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    archive = out / "libDaguCommon.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(obj) for obj in objects]],
                   check=True)

    # Every object keeps the same promise: no code runs at load time. DaguMmio maps windows on
    # demand, the console and the monitor family are called by their first user, and the archive
    # is force-loaded -- a load-time initializer would run before the registry it publishes can
    # exist, and before the window it needs is mapped. Checked on the objects, before `ar` hides
    # them inside the archive.
    #
    # The gate itself is package/common/gate/macho_gate.py, the one module every dagu script and
    # check-modules.py share: a section-size read of __mod_init_func (`nm` prints no section
    # names, so a symbol-only check cannot see the slot) plus the two spellings of a static
    # constructor, with `nm -a` because a static initializer is a *local* symbol.
    sys.path.insert(0, str(device / "package/common/gate"))
    import macho_gate

    for obj in objects:
        try:
            macho_gate.assert_mod_init_slots(obj, 0)
            ctors = macho_gate.global_ctor_symbols(obj)
        except macho_gate.GateError as error:
            raise SystemExit(f"DaguCommon: {error}")
        if ctors:
            raise SystemExit(f"DaguCommon: {obj.name} defines static constructor(s): "
                             + ", ".join(ctors[:8]))

    print(f"DaguCommon: {archive} ({', '.join(obj.name for obj in objects)}; "
          f"{macho_gate.mod_init_slots(archive)} __mod_init_func slots)")


if __name__ == "__main__":
    main()
