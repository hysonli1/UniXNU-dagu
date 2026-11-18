#!/usr/bin/env python3
"""Build the dagu GPU P1a power probe and put it where the kernel link picks it up.

Two sources are compiled, both into build/dagu-gpu-power-probe/:

  A650GmuPower.c          the SM8250/A650 staged power-on reference, copied verbatim
                          from refs/UniXNU-sm8250-common/kits/Sm8250Platform/
                          (pure C; compiled as C, not C++).
  DaguGpuPowerProbe.cpp   the board probe: maps the seven MMIO windows read-write,
                          implements A650GpuIo, drives the reference sequence and
                          prints every write before it happens.

The objects are archived as build/dagu-gpu-power-probe/libDaguGpuPowerProbe.a and are
also added to build/sheng-ufs/libShengUfs.a, the one board archive the kernel build
force-loads under XNU_NATIVE_UFS=1 (same carrier trick as the P0 probe).  NativeUfs.cpp
calls dagu_gpu_power_probe_run() through a weak import (patches/shengufs-dagu.patch).

The compile is rebuilt from the kernel's own compile record
(build/xnu/ios-obj/.../IOPlatformExpert.cpo.json), exactly like
build-sheng-ufs-dagu.py and build-dagu-gpu-probe.py, so the probe uses the kernel's
flags, headers, -fapple-kext and sanitizer configuration instead of an approximation.
"""
import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path

# The kernel C++ compile record that carries the board's real flags.
RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

# Extra flags on top of the recorded command line.  -fno-exceptions/-fno-rtti are the
# board convention for kernel C++ (the kernel has no unwinder); the -W set matches
# build-sheng-ufs-dagu.py so a warning is a build failure on this board.
EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
    "-fno-exceptions", "-fno-rtti",
]

# Flags that only make sense for C++ and that clang warns about when compiling C.
CXX_ONLY = [
    "-xc++", "--driver-mode=g++", "-std=gnu++2b",
    "-fsized-deallocation", "-fno-c++-static-destructors",
    # C++-only too: clang accepts it for C with a warning ("ignoring -fapple-kext"),
    # which polluted A650GmuPower-compile.log since the flag was first copied from the
    # C++ record.  Stripping it keeps that log empty, so a non-empty log means a real
    # problem again.
    "-fapple-kext",
]


def command_for(record, source, destination, extra, cxx):
    """Rewrite the recorded compile command for another source file.

    The recorded input path is replaced by `source`, the output by `destination`,
    dependency-file flags are dropped, and the record's -W flags are replaced by this
    script's set.  For A650GmuPower.c the C++-only flags are removed and -xc++ becomes
    -xc, so the reference is compiled as the C it is (it uses C99 compound literals).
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
        elif not cxx and value in CXX_ONLY:
            if value == "-xc++":
                command.append("-xc")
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


def symbol_lines(archive):
    result = subprocess.run(["xcrun", "nm", "-g", str(archive)],
                            capture_output=True, text=True)
    return result.stdout


def symbol_present(archive, symbol):
    return symbol in symbol_lines(archive)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path,
                        help="output directory (default: build/dagu-gpu-power-probe)")
    parser.add_argument("--c-source", type=Path,
                        help="A650GmuPower.c (default: <device>/package/A650GmuPower.c)")
    parser.add_argument("--cpp-source", type=Path,
                        help="DaguGpuPowerProbe.cpp (default: <device>/package/DaguGpuPowerProbe.cpp)")
    parser.add_argument("--no-carrier", action="store_true",
                        help="do not add the objects to build/sheng-ufs/libShengUfs.a")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    record_path = tree / RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")

    device = Path(os.environ["UNIXNU_DEVICE"]).resolve() \
        if os.environ.get("UNIXNU_DEVICE") else None
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/A650GmuPower.c")
    c_source = args.c_source or device / "package/A650GmuPower.c"
    cpp_source = args.cpp_source or device / "package/DaguGpuPowerProbe.cpp"
    for source in (c_source, cpp_source):
        if not Path(source).is_file():
            raise SystemExit(f"source missing: {source}")

    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-gpu-power-probe").resolve()
    out.mkdir(parents=True, exist_ok=True)

    # 1) A650GmuPower.c as C.  The reference has no kernel dependencies beyond
    #    <stdint.h>/<stddef.h>/<string.h>, which the recorded include path provides.
    c_obj = out / "A650GmuPower.o"
    result = run(command_for(record, Path(c_source), c_obj, [], cxx=False),
                 cwd=record["directory"], log_path=out / "A650GmuPower-compile.log")
    if result.returncode:
        raise SystemExit("A650GmuPower compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])

    # 2) The board probe as C++.
    cpp_obj = out / "DaguGpuPowerProbe.o"
    result = run(command_for(record, Path(cpp_source), cpp_obj, [], cxx=True),
                 cwd=record["directory"], log_path=out / "DaguGpuPowerProbe-compile.log")
    if result.returncode:
        raise SystemExit("DaguGpuPowerProbe compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])

    # 3) Make the objects safe for the kernel link.  No C++ static constructor is
    #    expected here, but the same two objcopy steps as build-sheng-ufs-dagu.py are
    #    applied so a future edit cannot smuggle a __mod_init_func entry into
    #    libShengUfs.a.  Module-init entries are removed; a local __GLOBAL__sub_I_*
    #    symbol, if one appears, is globalized (the linker cannot resolve a local one
    #    across objects).
    objcopy = shutil.which("llvm-objcopy")
    if not objcopy:
        objcopy = subprocess.run(["xcrun", "-find", "llvm-objcopy"],
                                 capture_output=True, text=True).stdout.strip()
    if not objcopy:
        raise SystemExit("llvm-objcopy not found")
    for obj in (c_obj, cpp_obj):
        subprocess.run([objcopy, "--remove-section=__DATA,__mod_init_func", str(obj)],
                       check=True)
        nm = subprocess.run(["xcrun", "nm", str(obj)], capture_output=True, text=True).stdout
        for line in nm.splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[0] in ("t", "T") and \
                    parts[1].startswith("__GLOBAL__sub_I_"):
                subprocess.run([objcopy, "--globalize-symbol=" + parts[1], str(obj)],
                               check=True)
                print(f"{obj.name}: globalized {parts[1]}")

    # 4) The standalone archive, so the probe can be inspected and linked elsewhere.
    archive = out / "libDaguGpuPowerProbe.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), str(c_obj), str(cpp_obj)],
                   check=True)
    print(f"DaguGpuPowerProbe: {archive}")

    for symbol in ("dagu_gpu_power_probe_run", "A650GpuBringup", "A650GmuClocksEnable"):
        if not symbol_present(archive, symbol):
            raise SystemExit(f"DaguGpuPowerProbe: {symbol} missing from {archive}")

    if args.no_carrier:
        print("DaguGpuPowerProbe: carrier step skipped (--no-carrier); the kernel will not call it")
        return

    # 5) The carrier archive.  build-sheng-ufs-dagu.py builds it earlier in the same
    #    archives list; the P0 script adds DaguGpuProbe.o to it; this adds the two
    #    power-probe objects.  It is force-loaded, so `ar r` is enough.
    carrier = tree / "build/sheng-ufs/libShengUfs.a"
    if not carrier.is_file():
        print(f"DaguGpuPowerProbe: warning: {carrier} missing; the probe archive was built "
              "but nothing links it. Run the build-sheng-ufs-dagu.py archive step first.")
        return
    subprocess.run(["xcrun", "ar", "r", str(carrier), str(c_obj), str(cpp_obj)], check=True)
    carrier_symbols = symbol_lines(carrier)
    for symbol in ("_dagu_gpu_power_probe_run", "_A650GpuBringup", "_A650GmuClocksEnable"):
        if symbol not in carrier_symbols:
            raise SystemExit(f"DaguGpuPowerProbe: {symbol} missing from {carrier}")
    print(f"DaguGpuPowerProbe: {carrier} <- A650GmuPower.o DaguGpuPowerProbe.o "
          "(link carrier, force-loaded by the kernel build)")


if __name__ == "__main__":
    main()
