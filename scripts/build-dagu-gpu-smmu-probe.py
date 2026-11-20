#!/usr/bin/env python3
"""Build the dagu GPU P2a SMMU probe and put it where the kernel link picks it up.

Five objects are compiled into build/dagu-gpu-smmu-probe/:

  ArmSmmu4K.c, ArmSmmu4KContext.c, ArmSmmu4KProgram.c, ArmSmmu4KAudit.c
                          UniXNU/kits/ArmSmmu4K (MIT), compiled as the C it is, straight
                          from the official checkout - nothing is copied into this
                          repository and nothing in UniXNU/ is modified.  This is where
                          the SMMUv2 register formats, the context encoding, the table
                          builder and the descriptor audit live; sheng's board uses the
                          same kit the same way.
  DaguGpuSmmuProbe.cpp    the board probe: maps GPUCC + kgsl-smmu, checks the P1a
                          preconditions, inventories the context banks and the stream
                          table, then (level 2) builds and installs a stage-1 context for
                          a GMU buffer and audits the installed tables.

The objects are archived as build/dagu-gpu-smmu-probe/libDaguGpuSmmuProbe.a and are also
added to build/sheng-ufs/libShengUfs.a, the one board archive the kernel build force-loads
under XNU_NATIVE_UFS=1 (the same carrier trick P0 and P1a use).  NativeUfs.cpp calls
dagu_gpu_smmu_probe_run() through a weak import (patches/shengufs-dagu.patch).

Compilation is rebuilt from the kernel's own compile records, exactly like
build-sheng-ufs-dagu.py, build-dagu-gpu-probe.py and build-dagu-gpu-power-probe.py, so the
probe and the kit are compiled with the kernel's flags, headers and -fapple-kext rather
than an approximation of them.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
from pathlib import Path

# The kernel C++ compile record (probe) and C compile record (kit).
CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
C_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"

EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
]

# C++-only flags, stripped when the same record is reused for C.
CXX_ONLY = [
    "-xc++", "--driver-mode=g++", "-std=gnu++2b",
    "-fsized-deallocation", "-fno-c++-static-destructors", "-fapple-kext",
]

# The kit sources this probe needs (ArmSmmu4KLive/Streams/Mmio/TableMemory are not used:
# no live arena, no stream programming, no MMIO helpers beyond our own callbacks).
KIT_SOURCES = ["ArmSmmu4K.c", "ArmSmmu4KContext.c", "ArmSmmu4KProgram.c",
               "ArmSmmu4KAudit.c", "ArmSmmu4KStreams.c"]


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
    return command + EXTRA_FLAGS + extra


def run(command, cwd, log_path):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def symbols(archive):
    return subprocess.run(["xcrun", "nm", "-g", str(archive)],
                          capture_output=True, text=True).stdout


def unixnu_root(device):
    """Locate the official checkout: board.toml [package] unixnu, then the sibling."""
    board = device / "board.toml"
    if board.is_file():
        match = re.search(r'^\s*unixnu\s*=\s*"([^"]+)"', board.read_text(), re.M)
        if match:
            return (device / match.group(1)).resolve()
    return (device.parent / "UniXNU").resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path,
                        help="output directory (default: build/dagu-gpu-smmu-probe)")
    parser.add_argument("--source", type=Path,
                        help="probe source (default: <device>/package/DaguGpuSmmuProbe.cpp)")
    parser.add_argument("--kit", type=Path,
                        help="ArmSmmu4K kit directory (default: <unixnu>/kits/ArmSmmu4K)")
    parser.add_argument("--no-carrier", action="store_true",
                        help="do not add the objects to build/sheng-ufs/libShengUfs.a")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    cxx_record_path = tree / CXX_RECORD
    c_record_path = tree / C_RECORD
    for path in (cxx_record_path, c_record_path):
        if not path.is_file():
            raise SystemExit(f"compile record missing: {path} (build the kernel once)")

    device = Path(os.environ["UNIXNU_DEVICE"]).resolve() \
        if os.environ.get("UNIXNU_DEVICE") else None
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/DaguGpuSmmuProbe.cpp")
    source = args.source or device / "package/DaguGpuSmmuProbe.cpp"
    if not Path(source).is_file():
        raise SystemExit(f"probe source missing: {source}")

    kit = (args.kit or (unixnu_root(device) / "kits/ArmSmmu4K")).resolve()
    if not (kit / "ArmSmmu4KAudit.h").is_file():
        raise SystemExit(f"ArmSmmu4K kit missing: {kit} (official checkout not fetched?)")
    for name in KIT_SOURCES:
        if not (kit / name).is_file():
            raise SystemExit(f"ArmSmmu4K source missing: {kit / name}")

    cxx_record = json.loads(cxx_record_path.read_text().strip().rstrip(","))
    c_record = json.loads(c_record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-gpu-smmu-probe").resolve()
    out.mkdir(parents=True, exist_ok=True)

    objects = []
    for name in KIT_SOURCES:
        obj = out / (Path(name).stem + ".o")
        # ArmSmmu4KStreams.c carries one -Wsign-conversion warning in the official kit
        # (it is not modified here); silence that single diagnostic for this file only so
        # a non-empty compile log keeps meaning "something new".
        extra = ["-I", str(kit)]
        if name == "ArmSmmu4KStreams.c":
            extra.append("-Wno-sign-conversion")
        result = run(command_for(c_record, kit / name, obj, extra),
                     cwd=c_record["directory"], log_path=out / (Path(name).stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # The AOP command-db parser: our own copy of the Sm8250Platform algorithm
    # (kits/Sm8250Platform/A650GmuPower.c:43-121), compiled from the device package
    # because it is ours to keep, not a kit source.
    cmddb_source = device / "package/DaguA650CmdDb.c"
    if not cmddb_source.is_file():
        raise SystemExit(f"command-db parser missing: {cmddb_source}")
    cmddb_obj = out / "DaguA650CmdDb.o"
    result = run(command_for(c_record, cmddb_source, cmddb_obj,
                             ["-I", str(device / "package")]),
                 cwd=c_record["directory"],
                 log_path=out / "DaguA650CmdDb-compile.log")
    if result.returncode:
        raise SystemExit("DaguA650CmdDb compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append(cmddb_obj)

    probe = out / "DaguGpuSmmuProbe.o"
    # The probe also carries the P2b GMU entry, whose A650Gmu.h (vendored in package/)
    # includes the official AdrenoFirmware kit headers.  They are read from the official
    # checkout, never copied.
    adreno_kit = unixnu_root(device) / "kits/AdrenoFirmware"
    extra = ["-fno-exceptions", "-fno-rtti", "-I", str(kit),
             "-I", str(device / "package")]
    if adreno_kit.is_dir():
        extra += ["-I", str(adreno_kit)]
    result = run(command_for(cxx_record, Path(source), probe, extra),
                 cwd=cxx_record["directory"], log_path=out / "DaguGpuSmmuProbe-compile.log")
    if result.returncode:
        raise SystemExit("DaguGpuSmmuProbe compile failed:" + (result.stdout or "")[-6000:]
                         + (result.stderr or "")[-6000:])
    objects.append(probe)

    # Same two objcopy steps as build-sheng-ufs-dagu.py: no module-init entry may ride into
    # libShengUfs.a, and a local __GLOBAL__sub_I_* (if a future edit introduces one) is
    # globalized because the linker cannot resolve a local symbol across objects.
    objcopy = shutil.which("llvm-objcopy")
    if not objcopy:
        objcopy = subprocess.run(["xcrun", "-find", "llvm-objcopy"],
                                 capture_output=True, text=True).stdout.strip()
    if not objcopy:
        raise SystemExit("llvm-objcopy not found")
    for obj in objects:
        subprocess.run([objcopy, "--remove-section=__DATA,__mod_init_func", str(obj)],
                       check=True)
        listing = subprocess.run(["xcrun", "nm", str(obj)],
                                 capture_output=True, text=True).stdout
        for line in listing.splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[0] in ("t", "T") and \
                    parts[1].startswith("__GLOBAL__sub_I_"):
                subprocess.run([objcopy, "--globalize-symbol=" + parts[1], str(obj)],
                               check=True)
                print(f"{obj.name}: globalized {parts[1]}")

    archive = out / "libDaguGpuSmmuProbe.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]],
                   check=True)
    print(f"DaguGpuSmmuProbe: {archive} (kit: {kit})")

    for symbol in ("dagu_gpu_smmu_probe_run", "ArmSmmu4KBuild",
                   "ArmSmmu4KProgramDisabledContext", "ArmSmmu4KObserveAuditedContext",
                   "ArmSmmu4KAttachStreams", "ArmSmmu4KObserveStreams"):
        if symbol not in symbols(archive):
            raise SystemExit(f"DaguGpuSmmuProbe: {symbol} missing from {archive}")

    if args.no_carrier:
        print("DaguGpuSmmuProbe: carrier step skipped (--no-carrier); the kernel will not call it")
        return

    carrier = tree / "build/sheng-ufs/libShengUfs.a"
    if not carrier.is_file():
        print(f"DaguGpuSmmuProbe: warning: {carrier} missing; the probe archive was built but "
              "nothing links it. Run the build-sheng-ufs-dagu.py archive step first.")
        return
    subprocess.run(["xcrun", "ar", "r", str(carrier), *[str(o) for o in objects]], check=True)
    carrier_symbols = symbols(carrier)
    for symbol in ("_dagu_gpu_smmu_probe_run", "_ArmSmmu4KBuild",
                   "_ArmSmmu4KProgramDisabledContext"):
        if symbol not in carrier_symbols:
            raise SystemExit(f"DaguGpuSmmuProbe: {symbol} missing from {carrier}")
    print(f"DaguGpuSmmuProbe: {carrier} <- " + " ".join(o.name for o in objects))


if __name__ == "__main__":
    main()
