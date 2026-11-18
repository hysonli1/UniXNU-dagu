#!/usr/bin/env python3
"""Build the dagu GPU P0 probe and put it where the kernel link picks it up.

The probe (package/DaguGpuProbe.cpp) is a read-only GPU/GMU/SMMU/GPUCC register
inventory that runs once per boot when `dagu-gpu-probe=<level>` is on the command
line, and prints through kprintf so the persistent BootLog writer sees it.

Two artefacts come out of this script:

  build/dagu-gpu-probe/libDaguGpuProbe.a   the standalone archive, so the probe can
                                           be inspected and linked elsewhere
  build/sheng-ufs/libShengUfs.a           the probe object is *also* added to this
                                           archive, because it is the link carrier

The carrier step is not cosmetic. The kernel build script (build-xnu-4k-baseline.sh)
links a fixed list of board archives and there is no env variable that adds a new
one: libShengUfs.a is force-loaded under XNU_NATIVE_UFS=1, and BootLog.cpp,
native_source_storage_parent.cpp and NativeRamBlock.o already travel inside it for
exactly that reason. The probe object is added to the same archive so it is linked
without touching the official repository, and NativeUfs.cpp (patches/shengufs-dagu.patch)
calls dagu_gpu_probe_run() through a weak import.

The compile uses the exact clang invocation of a real kernel C++ object: the
command is rebuilt from build/xnu/ios-obj/.../IOPlatformExpert.cpo.json, the same
compile record scripts/build-sheng-ufs-dagu.py uses, so the probe is compiled with
the kernel's own flags, headers, -fapple-kext and sanitizer configuration instead of
a hand-written approximation of them.
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

# The kernel C++ compile record that carries the board's real flags (same one
# build-sheng-ufs-dagu.py uses; it is a C++ object from iokit/, so the language
# mode, -fapple-kext and the Kernel.framework include paths all apply).
RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

# Extra flags on top of the recorded command line. -fno-exceptions/-fno-rtti are the
# board convention for kernel C++ (the kernel has no unwinder); the -W set matches
# build-sheng-ufs-dagu.py so a warning is a build failure on this board.
EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
    "-fno-exceptions", "-fno-rtti",
]


def command_for(record, source, destination, extra):
    """Rewrite a recorded compile command for another source file.

    Identical transformation to scripts/build-sheng-ufs-dagu.py: the recorded input
    path is replaced by `source`, the output by `destination`, dependency-file flags
    are dropped, and the -W flags of the record are replaced by this script's set.
    """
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
    return command + EXTRA_FLAGS + extra


def run(command, cwd, log_path):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def symbol_present(archive, symbol):
    result = subprocess.run(["xcrun", "nm", "-g", str(archive)],
                            capture_output=True, text=True)
    return symbol in result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path,
                        help="output directory (default: build/dagu-gpu-probe)")
    parser.add_argument("--source", type=Path,
                        help="probe source (default: <device>/package/DaguGpuProbe.cpp)")
    parser.add_argument("--no-carrier", action="store_true",
                        help="do not add the object to build/sheng-ufs/libShengUfs.a")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    record_path = tree / RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")

    device = Path(os.environ["UNIXNU_DEVICE"]).resolve() \
        if os.environ.get("UNIXNU_DEVICE") else None
    source = args.source or ((device / "package/DaguGpuProbe.cpp") if device else None)
    if source is None or not Path(source).is_file():
        raise SystemExit(f"probe source missing: {source}")

    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-gpu-probe").resolve()
    out.mkdir(parents=True, exist_ok=True)

    obj = out / "DaguGpuProbe.o"
    result = run(command_for(record, Path(source), obj, []),
                 cwd=record["directory"], log_path=out / "DaguGpuProbe-compile.log")
    if result.returncode:
        raise SystemExit("DaguGpuProbe compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])

    archive = out / "libDaguGpuProbe.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), str(obj)], check=True)
    print(f"DaguGpuProbe: {archive}")

    if not symbol_present(archive, "dagu_gpu_probe_run"):
        raise SystemExit(f"DaguGpuProbe: dagu_gpu_probe_run missing from {archive}")

    if args.no_carrier:
        print("DaguGpuProbe: carrier step skipped (--no-carrier); the kernel will not call it")
        return

    # The carrier archive is built by build-sheng-ufs-dagu.py, which board.toml runs
    # first. Adding the object here (rather than rebuilding that archive) keeps this
    # script independent of the storage build.
    carrier = tree / "build/sheng-ufs/libShengUfs.a"
    if not carrier.is_file():
        print(f"DaguGpuProbe: warning: {carrier} missing; the probe archive was built but "
              "nothing links it. Run the build-sheng-ufs-dagu.py archive step first.")
        return
    subprocess.run(["xcrun", "ar", "r", str(carrier), str(obj)], check=True)
    if not symbol_present(carrier, "dagu_gpu_probe_run"):
        raise SystemExit(f"DaguGpuProbe: dagu_gpu_probe_run missing from {carrier}")
    print(f"DaguGpuProbe: {carrier} <- DaguGpuProbe.o (link carrier, force-loaded by the kernel build)")


if __name__ == "__main__":
    main()
