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
PLATFORM = "DaguA650Platform.cpp"

# The GMU firmware, pinned the same way the retired probe pinned it (_work/archive/HW-INVENTORY.md
# section 8.1).  The generator below reads it from the UniXNU cache and refuses to emit a
# blob whose size or digest drifted.
FIRMWARE = "a650_gmu.bin"
FIRMWARE_BYTES = 41548
FIRMWARE_SHA256 = "df79fa8482fcc7587bb239b9c9e2b24bce4729893b990fe3f82b30da8175b01c"

# The kit A650Gmu.c calls into the official AdrenoFirmware kit (AdrenoFirmwarePlanGmu,
# AdrenoHfiInitializeStopped, AdrenoHfiStartupRun, AdrenoHfiArcVotes, AdrenoHfiExchange...).
# The old build-dagu-gmu-probe.py compiled them into the same carrier archive; this script
# has to do the same or the kernel link fails on those seven symbols.
ADRENO_SOURCES = ["AdrenoFirmware.c", "AdrenoHfi.c", "AdrenoHfiStartup.c",
                  "AdrenoHfiVotes.c"]

# ArmSmmu4K: the official kit. The test_*.c files are host tests and are not
# part of the kernel archive.
SMMU_SOURCES = ["ArmSmmu4K.c", "ArmSmmu4KAudit.c", "ArmSmmu4KContext.c",
                "ArmSmmu4KLive.c", "ArmSmmu4KMmio.c", "ArmSmmu4KProgram.c",
                "ArmSmmu4KStreams.c", "ArmSmmu4KTableMemory.c"]

# Symbols the archive must expose; a rename upstream would fail here rather than at link.
REQUIRED = ["A650GmuColdStart", "A650GmuLoadAndStartHfi", "A650GmuBuildStartup",
            "A650GmuPowerGx", "A650GmuSetFreq", "dagu_a650_gmu_run",
            "AdrenoFirmwarePlanGmu", "AdrenoHfiStartupRun", "AdrenoHfiArcVotes",
            "dagu_a650_load_and_start_hfi", "dagu_a650_gmu_firmware",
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
    smmu_kit = unixnu_root(device) / "kits/ArmSmmu4K"
    if not (adreno_kit / "AdrenoHfiStartup.h").is_file():
        raise SystemExit(f"AdrenoFirmware kit missing: {adreno_kit}")

    entry = device / "package/A650" / ENTRY
    if not entry.is_file():
        raise SystemExit(f"entry source missing: {entry}")

    import json
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-a650-gmu").resolve()
    out.mkdir(parents=True, exist_ok=True)

    includes = ["-I", str(kit), "-I", str(adreno_kit),
                "-I", str(smmu_kit)]

    objects = []
    plan = [(kit / name, name) for name in KIT_SOURCES]
    plan.append((entry, ENTRY))
    plan += [(adreno_kit / name, name) for name in ADRENO_SOURCES]
    plan += [(smmu_kit / name, name) for name in SMMU_SOURCES]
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

    # The firmware blob, generated here rather than checked in.
    import hashlib
    # Committed on purpose as a user-authorised exception to AGENTS 2.7, so the module
    # is self-contained. See package/A650/firmware/FIRMWARE.md.
    firmware = device / "package/A650/firmware" / FIRMWARE
    if not firmware.is_file():
        raise SystemExit(f"firmware missing: {firmware}")
    blob = firmware.read_bytes()
    if len(blob) != FIRMWARE_BYTES:
        raise SystemExit(f"{FIRMWARE} is {len(blob)} bytes, pinned {FIRMWARE_BYTES}")
    digest = hashlib.sha256(blob).hexdigest()
    if digest != FIRMWARE_SHA256:
        raise SystemExit(f"{FIRMWARE} sha256 {digest} != pinned {FIRMWARE_SHA256}")
    generated = out / "DaguA650Firmware.c"
    body = ["/* Generated by scripts/build-dagu-a650-gmu.py. Do not edit. */",
            "#include <stdint.h>",
            "",
            "const unsigned char dagu_a650_gmu_firmware[] = {"]
    for at in range(0, len(blob), 12):
        body.append("\t" + " ".join(f"0x{b:02x}," for b in blob[at:at + 12]))
    body += ["};",
             f"const unsigned long dagu_a650_gmu_firmware_bytes = {len(blob)}ul;",
             f"const unsigned long dagu_a650_gmu_firmware_expected_bytes = {FIRMWARE_BYTES}ul;",
             f'const char *const dagu_a650_gmu_firmware_expected_sha = "{FIRMWARE_SHA256}";',
             ""]
    generated.write_text("\n".join(body))
    fw_obj = out / "DaguA650Firmware.o"
    result = run(command_for(record, generated, fw_obj, []),
                 cwd=record["directory"], log_path=out / "DaguA650Firmware-compile.log")
    if result.returncode:
        raise SystemExit("DaguA650Firmware compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append(fw_obj)

    # The platform glue is C++ (IOKit allocation, mach timebase): cxx record.
    cxx_record = json.loads(cxx_record_path.read_text().strip().rstrip(","))
    platform_source = kit / PLATFORM
    if not platform_source.is_file():
        raise SystemExit(f"platform glue missing: {platform_source}")
    platform_obj = out / "DaguA650Platform.o"
    result = run(command_for(cxx_record, platform_source, platform_obj,
                             ["-fno-exceptions", "-fno-rtti"] + includes),
                 cwd=cxx_record["directory"], log_path=out / "DaguA650Platform-compile.log")
    if result.returncode:
        raise SystemExit("DaguA650Platform compile failed:" + (result.stdout or "")[-6000:]
                         + (result.stderr or "")[-6000:])
    objects.append(platform_obj)

    # Adreno650 skeleton (2026-11-22). The eight files are stubs:每一 个函数只打一行
    # DAGU-ADRENO 日志并返回 kIOReturnUnsupported，没有寄存器访问、没有 DMA、不注册中断。
    # They are compiled now so the whole module is known to build together rather than
    # being a pile of files nobody has ever passed through the compiler. Nothing calls
    # them yet, so they are dead code until a later step wires one in.
    adreno_dir = device / "package/Adreno650"
    adreno_objects = []
    if adreno_dir.is_dir():
        for source in sorted(adreno_dir.glob("*.cpp")):
            obj = out / (source.stem + ".o")
            # The stubs keep their state members for the implementation that will fill
            # them in, so unused-private-field must not be an error here.
            result = run(command_for(cxx_record, source, obj,
                                     ["-fno-exceptions", "-fno-rtti",
                                      "-Wno-unused-private-field"] + includes),
                         cwd=cxx_record["directory"],
                         log_path=out / (source.stem + "-compile.log"))
            if result.returncode:
                raise SystemExit(source.name + " compile failed:" + (result.stdout or "")[-4000:]
                                 + (result.stderr or "")[-4000:])
            adreno_objects.append(obj)
        objects.extend(adreno_objects)
        print(f"DaguA650Gmu: adreno skeleton {len(adreno_objects)} objects")

    # The four NativeUfs link adapters are C++ too.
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
        # A warning plus a zero exit used to make this silent: the kernel linked fine
        # without the kit, so dagu-a650=N looked like a no-op. Fail instead; the
        # --no-carrier flag exists for the rare case where the archive alone is wanted.
        raise SystemExit(
            f"DaguA650Gmu: {carrier} is missing, so nothing would link the kit. "
            "Run the build-native-ufs-dagu.py archive step first, or pass --no-carrier.")
    subprocess.run(["xcrun", "ar", "r", str(carrier), *[str(o) for o in objects]], check=True)
    carrier_listing = symbols(carrier)
    for name in ("_A650GmuColdStart", "_dagu_a650_gmu_run"):
        if name not in carrier_listing:
            raise SystemExit(f"DaguA650Gmu: {name} missing from {carrier}")
    print(f"DaguA650Gmu: {carrier} <- " + " ".join(o.name for o in objects))


if __name__ == "__main__":
    main()
