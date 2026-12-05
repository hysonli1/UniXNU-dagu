#!/usr/bin/env python3
"""Build the device-common module (package/common): DebugUtil today.

Produces build/dagu-common/libDaguCommon.a and DebugUtil.o. The A650 component
links this archive into its own carrier (libDaguA650Gmu.a -> libShengUfs.a) so
the kernel gets one copy of DebugUtil; other modules can opt in later.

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

    source = device / "package/common/DebugUtil/DebugUtil.cpp"
    if not source.is_file():
        raise SystemExit(f"DebugUtil source missing: {source}")

    out = (args.directory or tree / "build/dagu-common").resolve()
    out.mkdir(parents=True, exist_ok=True)
    includes = ["-I", str(device / "package"), "-I", str(device / "package/common")]
    obj = out / "DebugUtil.o"
    result = run(command_for(record, source, obj, FLAGS + includes),
                 cwd=record["directory"], log_path=out / "DebugUtil-compile.log")
    if result.returncode:
        raise SystemExit("DebugUtil compile failed:\n" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])

    archive = out / "libDaguCommon.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), str(obj)], check=True)
    print(f"DaguCommon: {archive} (DebugUtil.o)")


if __name__ == "__main__":
    main()
