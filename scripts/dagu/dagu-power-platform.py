#!/usr/bin/env python3
"""Build the board PMGR shim that libShengPlatformPower.a is expected to be.

build-xnu-4k-baseline.sh links $ROOT/build/sheng-platform-power/libShengPlatformPower.a
when XNU_SHENG_PMGR=1 and fails with a bare "test -f" otherwise. Nothing in this checkout
produces it, so the board supplies its own: an IOService published as ApplePMGRNub, which
is the service the target AMFI waits for before it reads the power-manager register.

Archive scripts run with the build tree as cwd, which has no package/ directory, so the
checkout is found through the drivers/ShengUfs symlink as the UFS script does.
"""
import argparse
import os
import json
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkout", type=Path)
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")
    # The shim is board code and lives in the device repository. The build exports
    # UNIXNU_DEVICE for exactly this; the tree package/ symlink points at the main
    # repository, so it is not the right base.
    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                                if os.environ.get("UNIXNU_DEVICE") else None)

    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate the shim source")
    source = device / "package/Power/PlatformPower.cpp"
    reset_source = device / "package/Power/DaguPlatformReset.cpp"
    if not source.is_file():
        raise SystemExit(f"shim source missing at {source}")
    if not reset_source.is_file():
        raise SystemExit(f"reset source missing at {reset_source}")

    out = tree / "build/sheng-platform-power"
    out.mkdir(parents=True, exist_ok=True)
    obj = out / "ShengPlatformPower.o"
    reset_obj = out / "DaguPlatformReset.o"

    record = json.loads((tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit"
                                "/DEVELOPMENT/IOPlatformExpert.cpo.json")
                       .read_text().strip().rstrip(","))
    values = record["arguments"]

    def build_one(src, dst, log_name):
        command, index = [], 0
        while index < len(values):
            value = values[index]
            if value == record["file"]:
                command.append(str(src))
            elif value == "-o":
                command += ["-o", str(dst)]
                index += 1
            elif value in ("-MF", "-MJ"):
                index += 1
            elif value == "-Xclang" and values[index + 1].startswith("-W"):
                index += 1
            elif not value.startswith("-W") and value not in ("-MD", "-MP"):
                command.append(value)
            index += 1
        command += ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-Wno-c99-designator", "-Wno-reorder-init-list",
                    "-Wno-deprecated-declarations",
                    "-fno-sanitize=signed-integer-overflow",
                    "-I", str(tree / ".cache/xnu-work/osfmk"),
                    "-I", str(device / "package/common"),
                    "-I", str(device / "package/Power"),
                    "-mgeneral-regs-only"]
        result = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
        (out / log_name).write_text((result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit((result.stdout or "") + (result.stderr or ""))

    build_one(source, obj, "compile.log")
    build_one(reset_source, reset_obj, "DaguPlatformReset-compile.log")

    archive = out / "libShengPlatformPower.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", archive, str(obj)], check=True)

    reset_archive = out / "libDaguPowerReset.a"
    reset_archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", reset_archive, str(reset_obj)], check=True)
    print(f"PMGR shim: {archive} ; Platform reset: {reset_archive}")


if __name__ == "__main__":
    main()
