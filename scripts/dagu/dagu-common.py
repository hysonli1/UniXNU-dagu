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
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]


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

    sources = [device / "package/common/DebugUtil" / name
               for name in ("DebugUtil.cpp", "DebugTrace.cpp", "DebugConsole.cpp")]
    sources.append(device / "package/common/qcom" / "DaguRpmh.cpp")
    for source in sources:
        if not source.is_file():
            raise SystemExit(f"common source missing: {source}")

    out = (args.directory or tree / "build/dagu-common").resolve()
    out.mkdir(parents=True, exist_ok=True)
    includes = ["-I", str(device / "package"), "-I", str(device / "package/common")]

    objects = []
    for source in sources:
        obj = out / (source.stem + ".o")
        result = run(command_for(record, source, obj, FLAGS + includes),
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
    # would run it at a boot stage where the window it needs is not mapped yet). Checked on
    # the object, before the archive hides it.
    rpmh_obj = out / "DaguRpmh.o"
    symbols = subprocess.run(["xcrun", "nm", "-a", str(rpmh_obj)], capture_output=True,
                             text=True, check=True).stdout
    bad = [line for line in symbols.splitlines()
           if "__mod_init_func" in line or "__GLOBAL__sub_I" in line or "_GLOBAL__I_" in line]
    if bad:
        raise SystemExit("DaguRpmh.o has a static constructor:\n" + "\n".join(bad))

    print(f"DaguCommon: {archive} ({', '.join(obj.name for obj in objects)})")


if __name__ == "__main__":
    main()
