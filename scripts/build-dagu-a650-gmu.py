#!/usr/bin/env python3
"""Build the vendored SM8250 platform kit (Adreno 650 GMU) for dagu.

  package/A650/A650Gmu.c        GMU cold start (RSC/PDC, firmware, boot registers, HFI)
  package/A650/A650GmuPower.c   CX power, GPU clocks, AOP command DB
  package/A650/A650GmuRegions.c the a650_gmu.bin region table
  package/DaguA650GmuEntry.c                       dagu's thin entry, dagu-a650=<level>

The sources are our own copy under UniXNU-dagu/package/A650, ported from the
UniXNU-sm8250-common revision a67a9bf and NOT taken from the soc feed's checkout:
feeds.toml pins sm8250 at 166235ec, which predates 52bab45 ("the HFI 30 vote alone"), and
that commit is a fix we have already observed mattering on the device.  Each file carries
its own provenance header.  Only the device repository is touched.

The kit needs the official AdrenoFirmware headers (AdrenoHfiStartup.h, AdrenoFirmware.h,
AdrenoHfiVotes.h); they are read from the UniXNU checkout, never copied.

Like every other dagu probe this one is carried into build/sheng-ufs/libShengUfs.a, the one
board archive the kernel build already force-loads, so nothing has to be added to the
official link line.  Everything is gated by `dagu-a650`, so an image built with it present
still boots without touching the GPU.
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

C_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"
CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
]

KIT_SOURCES = ["A650Gmu.c", "A650GmuPower.c", "A650GmuRegions.c"]
ENTRY = "DaguA650GmuEntry.c"
STUBS = "DaguGpuStubs.cpp"

# The kit A650Gmu.c calls into the official AdrenoFirmware kit (AdrenoFirmwarePlanGmu,
# AdrenoHfiInitializeStopped, AdrenoHfiStartupRun, AdrenoHfiArcVotes, AdrenoHfiExchange...).
# The old build-dagu-gmu-probe.py compiled them into the same carrier archive; this script
# has to do the same or the kernel link fails on those seven symbols.
ADRENO_SOURCES = ["AdrenoFirmware.c", "AdrenoHfi.c", "AdrenoHfiStartup.c",
                  "AdrenoHfiVotes.c"]

# Symbols the archive must expose; a rename upstream would fail here rather than at link.
REQUIRED = ["A650GmuColdStart", "A650GmuLoadAndStartHfi", "A650GmuBuildStartup",
            "A650GmuPowerGx", "A650GmuSetFreq", "dagu_a650_gmu_run",
            "AdrenoFirmwarePlanGmu", "AdrenoHfiStartupRun", "AdrenoHfiArcVotes",
            "dagu_gpu_probe_run", "dagu_gpu_power_probe_run", "dagu_gmu_probe_run",
            "dagu_gpu_smmu_probe_run"]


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
    import re
    board = device / "board.toml"
    if board.is_file():
        match = re.search(r'^\s*unixnu\s*=\s*"([^"]+)"', board.read_text(), re.M)
        if match:
            return (device / match.group(1)).resolve()
    return (device.parent / "UniXNU").resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path,
                        help="output directory (default: build/dagu-a650-gmu)")
    parser.add_argument("--no-carrier", action="store_true",
                        help="do not add the objects to build/sheng-ufs/libShengUfs.a")
    args = parser.parse_args()

    tree = Path.cwd()
    record_path = tree / C_RECORD
    cxx_record_path = tree / CXX_RECORD
    for path in (record_path, cxx_record_path):
        if not path.is_file():
            raise SystemExit(f"compile record missing: {path} (build the kernel once)")

    device_env = os.environ.get("UNIXNU_DEVICE")
    if not device_env:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/A650")
    device = Path(device_env).resolve()

    kit = device / "package/A650"
    if not kit.is_dir():
        raise SystemExit(f"ported kit missing: {kit}")
    for name in KIT_SOURCES:
        if not (kit / name).is_file():
            raise SystemExit(f"kit source missing: {kit / name}")

    adreno_kit = unixnu_root(device) / "kits/AdrenoFirmware"
    if not (adreno_kit / "AdrenoHfiStartup.h").is_file():
        raise SystemExit(f"AdrenoFirmware kit missing: {adreno_kit}")

    entry = device / "package" / ENTRY
    if not entry.is_file():
        raise SystemExit(f"entry source missing: {entry}")

    import json
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-a650-gmu").resolve()
    out.mkdir(parents=True, exist_ok=True)

    includes = ["-I", str(kit), "-I", str(adreno_kit)]

    objects = []
    plan = [(kit / name, name) for name in KIT_SOURCES]
    plan.append((entry, ENTRY))
    plan += [(adreno_kit / name, name) for name in ADRENO_SOURCES]
    for source, name in plan:
        if not source.is_file():
            raise SystemExit(f"source missing: {source}")
        obj = out / (name.replace(".c", ".o"))
        result = run(command_for(record, source, obj, includes),
                     cwd=record["directory"], log_path=out / (source.stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # The four NativeUfs link adapters are C++: same kit, different compile record.
    cxx_record = json.loads(cxx_record_path.read_text().strip().rstrip(","))
    stubs_source = device / "package" / STUBS
    if not stubs_source.is_file():
        raise SystemExit(f"stub source missing: {stubs_source}")
    stubs_obj = out / "DaguGpuStubs.o"
    result = run(command_for(cxx_record, stubs_source, stubs_obj,
                             ["-fno-exceptions", "-fno-rtti"] + includes),
                 cwd=cxx_record["directory"], log_path=out / "DaguGpuStubs-compile.log")
    if result.returncode:
        raise SystemExit("DaguGpuStubs compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append(stubs_obj)

    archive = out / "libDaguA650Gmu.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]],
                   check=True)
    print(f"DaguA650Gmu: {archive} ({len(objects)} objects, kit {kit})")

    listing = symbols(archive)
    missing = [name for name in REQUIRED if f"_{name}" not in listing]
    if missing:
        raise SystemExit(f"DaguA650Gmu: missing from {archive}: " + ", ".join(missing))

    if args.no_carrier:
        print("DaguA650Gmu: carrier step skipped (--no-carrier); the kernel will not link it")
        return

    carrier = tree / "build/sheng-ufs/libShengUfs.a"
    if not carrier.is_file():
        print(f"DaguA650Gmu: warning: {carrier} missing; archive built but nothing links it. "
              "Run the build-sheng-ufs-dagu.py archive step first.")
        return
    subprocess.run(["xcrun", "ar", "r", str(carrier), *[str(o) for o in objects]], check=True)
    carrier_listing = symbols(carrier)
    for name in ("_A650GmuColdStart", "_dagu_a650_gmu_run"):
        if name not in carrier_listing:
            raise SystemExit(f"DaguA650Gmu: {name} missing from {carrier}")
    print(f"DaguA650Gmu: {carrier} <- " + " ".join(o.name for o in objects))


if __name__ == "__main__":
    main()
