#!/usr/bin/env python3
"""Build the device-common module: DebugUtil (package/common/DebugUtil) plus the
board's shared hardware layers under package/common/qcom.

Every translation unit is compiled separately - the console command parser, the
trace ring and the RPMh layer stay independent objects so a target only pulls in
what it calls - and all of them go into one archive:

    build/dagu-common/DebugUtil.o
    build/dagu-common/DebugTrace.o
    build/dagu-common/DebugConsole.o
    build/dagu-common/DaguRpmh.o        (package/common/qcom/DaguRpmh.cpp)
    build/dagu-common/DaguNodeRegistry.o        (package/common/monitor/core)
    build/dagu-common/KlogRing.o                (package/common/monitor/core)
    build/dagu-common/DaguLogHub.o              (package/common/monitor/core)
    build/dagu-common/DaguMonConsole.o          (package/common/monitor/export)
    build/dagu-common/DaguDiagSysctl.o          (package/common/monitor/export)
    build/dagu-common/DaguSysProviders.o        (package/common/monitor/providers)
    build/dagu-common/DaguHud.o                 (package/common/monitor/hud)
    build/dagu-common/libDaguCommon.a   (ar rcs over all of them)

The A650 component expands every member of that archive into its own carrier
(libDaguA650Gmu.a -> libShengUfs.a), so the kernel gets one copy of DebugUtil and
new files under package/common/ are picked up without editing it. Other modules
can opt in later.

DaguRpmh (the RPMh / cmd-db / Active-TCS authority, package/common/qcom/DaguRpmh.h)
rides in the same archive: it is the layer UsbDagu, Media/Audio and Media/Video
vote their rails through, and it must exist exactly once in the kernel. Because the
archive is expanded member-by-member into libDaguA650Gmu.a and that archive is
force-loaded (configs/dagu_defconfig CONFIG_XNU_EXTRA_LD_ARCHIVES), DaguRpmh.o
reaches kernel.macho without a second force_load row. The gate at the end of this
script keeps its "0 static constructors" promise checkable: the module builds a
spinlock and a fixed table in .bss and must never emit __mod_init_func or
__GLOBAL__sub_I_*.

The kernel compile records are the same ones every component uses, so flags,
defines and include paths stay identical to the kernel build.

DaguMonitor v2 (package/common/monitor) rides here too: the registry, the klog
reader, the log hub, the `mon.*` console family, the three runtime sysctls, the
built-in sys/cpu/mem providers and the GOP HUD. Drivers register their own nodes
by calling `dagu_mon_register*()`; no script change is needed to add one, which
is the whole point of the registry. The monitor TUs keep the console's relaxed
warning set (they write MMIO through volatile pointers and the kernel record
defines `volatile=__volatile`), and every one of them is gated for "0 static
constructors" below.
"""
import argparse
import json
import os
import subprocess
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
    sources.append(device / "package/common/qcom" / "DaguRpmh.cpp")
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
    includes = ["-I", str(device / "package"), "-I", str(device / "package/common")]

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

    # DaguRpmh is the shared hardware layer every driver votes through; it holds a spinlock
    # and a fixed table in .bss and must not acquire a static constructor (or the kernel
    # would run it at a boot stage where the window it needs is not mapped yet). The monitor
    # TUs have the same promise: the archive is expanded into a force-loaded carrier, so a
    # load-time initializer would run before the registry's first user can exist. Checked on
    # the objects, before the archive hides them.
    gated = [out / "DaguRpmh.o"] + [out / (s.stem + ".o") for s in monitor_sources]
    for obj in gated:
        symbols = subprocess.run(["xcrun", "nm", "-a", str(obj)], capture_output=True,
                                 text=True, check=True).stdout
        bad = [line for line in symbols.splitlines()
               if "__mod_init_func" in line or "__GLOBAL__sub_I" in line or "_GLOBAL__I_" in line]
        if bad:
            raise SystemExit(f"{obj.name} has a static constructor:\n" + "\n".join(bad))

    print(f"DaguCommon: {archive} ({', '.join(obj.name for obj in objects)})")


if __name__ == "__main__":
    main()
