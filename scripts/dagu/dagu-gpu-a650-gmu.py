#!/usr/bin/env python3
"""Build the SM8250 platform kit (Adreno 650 GMU) for dagu.

  A650Gmu.c        GMU cold start (RSC/PDC, firmware, boot registers, HFI)
  A650GmuPower.c   CX power, GPU clocks, AOP command DB
  A650GmuRegions.c the a650_gmu.bin region table

The A650 sources are not vendored here any more: they are the soc feed's copy of
UniXNU-sm8250-common.  The feed checkout under out/feeds is used first and the parked
clone in ../../refs/dagu second; feeds.toml pins sm8250 at 166235ec, and a missing kit
reports that commit plus every path tried.  Each kit file carries its own provenance
header.  Only the device repository is touched.

The kit needs the official AdrenoFirmware headers (AdrenoHfiStartup.h, AdrenoFirmware.h,
AdrenoHfiVotes.h); they are read from the UniXNU checkout, never copied.

The SMMU kit (UniXNU kits/ArmSmmu4K) is deliberately not compiled here any more.  The
A650 SMMU is owned by package/Adreno650/kernel/smmu/A650Smmu.cpp, which the
dagu-gpu-kernel archive already carries, and nothing in this tree includes an ArmSmmu4K
header or calls an ArmSmmu4K symbol: nm showed the archive's only undefined ArmSmmu4K*
references were between the eight ArmSmmu4K objects themselves.  The kit stays in
UniXNU because the Adreno740 driver (scripts/build-arm-driver.py) still uses it.

device-common is not merged in either.  build/dagu-common/libDaguCommon.a used to be
expanded member-by-member into this archive, which made it a parasite of the GPU one.
It is now force-loaded directly by CONFIG_XNU_EXTRA_LD_ARCHIVES in
configs/dagu_defconfig, so DebugUtil, the monitor family, DaguRpmh (and the later
DaguMmio) are first-class bottom libraries, present exactly once in the kernel.  Only
the kernel half of the GPU rewrite (dagu-gpu-kernel) is still expanded here.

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

# feeds.toml pins the sm8250 soc feed at this commit; the "kit missing" error prints it so
# the fix is "fetch the feed", not a hunt through feeds.toml.
SM8250_PIN = "166235ec2480ff0992627b7aafa15c65ce6b4efa"

# The GMU firmware lives in the device repository under package/Adreno650/firmware (kept there on
# purpose: the hardware files belong in this device's tree).  The generator below reads it
# from there and refuses to emit a blob whose size or digest drifted from these pins.
FIRMWARE = "a650_gmu.bin"
FIRMWARE_BYTES = 41548
FIRMWARE_SHA256 = "df79fa8482fcc7587bb239b9c9e2b24bce4729893b990fe3f82b30da8175b01c"

# The kit A650Gmu.c calls into the official AdrenoFirmware kit (AdrenoFirmwarePlanGmu,
# AdrenoHfiInitializeStopped, AdrenoHfiStartupRun, AdrenoHfiArcVotes, AdrenoHfiExchange...).
# The old build-dagu-gmu-probe.py (since removed) compiled them into the same carrier
# archive; this script has to do the same or the kernel link fails on those seven symbols.
ADRENO_SOURCES = ["AdrenoFirmware.c", "AdrenoHfi.c", "AdrenoHfiStartup.c",
                  "AdrenoHfiVotes.c"]

# Symbols the archive must expose; a rename upstream would fail here rather than at link.
# A650GmuSetFreq is deliberately absent: it only ever existed in the vendored fork that
# lived in package/Adreno650/kit (the feed at 166235ec does not have it) and nothing under
# package/Adreno650 calls it, so removing the fork must not require it to exist.
REQUIRED = ["A650GmuColdStart", "A650GmuLoadAndStartHfi", "A650GmuBuildStartup",
            "A650GmuPowerGx",
            "AdrenoFirmwarePlanGmu", "AdrenoHfiStartupRun", "AdrenoHfiArcVotes",
            "dagu_a650_gmu_firmware",
            "dagu_gpu_start_run",
            "dagu_gpu_late_start",
            "dagu_platform_late_init"]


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


def pinned_sm8250(device):
    """The commit feeds.toml pins, so a missing kit names the fetch it needs."""
    try:
        import tomllib
        for entry in tomllib.loads((device / "feeds.toml").read_text())["source"]:
            if entry.get("kind") == "soc" and entry.get("name") == "sm8250":
                return entry["commit"]
    except Exception:
        pass
    return SM8250_PIN


def a650_kit(device):
    """Resolve the A650 kit (Sm8250Platform): the soc feed checkout first, refs second.

    Neither copy is vendored here, so a missing kit has to say which commit to fetch and
    every path that was tried.
    """
    out_root = Path(os.environ.get("UNIXNU_OUT") or (device / "out"))
    feed_pattern = out_root / "feeds/*/kits/Sm8250Platform"
    parked = (device / "../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform").resolve()
    feeds = [path for path in sorted(out_root.glob("feeds/*/kits/Sm8250Platform"))
             if (path / "A650Gmu.h").is_file()]
    if feeds:
        if len(feeds) > 1:
            print("DaguA650Gmu: several feed checkouts carry the A650 kit; using {} "
                  "(also {})".format(feeds[0], ", ".join(str(path) for path in feeds[1:])))
        return feeds[0]
    if (parked / "A650Gmu.h").is_file():
        return parked
    raise SystemExit(
        "DaguA650Gmu: the A650 kit (Sm8250Platform) is missing. feeds.toml pins sm8250 at\n"
        + pinned_sm8250(device) + "\n"
        "Fetch the soc feed (python3 unixnu fetch) or point at a checkout. Tried:\n    "
        + "\n    ".join(str(path) for path in (feed_pattern, parked)))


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
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate the A650 kit")
    device = Path(device_env).resolve()

    kit = a650_kit(device)
    for name in KIT_SOURCES:
        if not (kit / name).is_file():
            raise SystemExit(f"kit source missing: {kit / name}")

    adreno_kit = unixnu_root(device) / "kits/AdrenoFirmware"
    if not (adreno_kit / "AdrenoHfiStartup.h").is_file():
        raise SystemExit(f"AdrenoFirmware kit missing: {adreno_kit}")

    import json
    record = json.loads(record_path.read_text().strip().rstrip(","))
    cxx_record = json.loads(cxx_record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-a650-gmu").resolve()
    out.mkdir(parents=True, exist_ok=True)

    # package/_Qcom (+ package/_Qcom/scm) and package/Common/mmio are where the shared PAS base
    # lives; kernel/zap/A650Zap.cpp boots PAS 13 through it. Its sources are not added here: they
    # belong to libDaguQcom.a (one copy in the kernel), this archive only imports _qcomPas*.
    includes = ["-I", str(kit), "-I", str(adreno_kit),
                "-I", str(device / "package"), "-I", str(device / "package/Common"),
                "-I", str(device / "package/_Qcom"), "-I", str(device / "package/_Qcom/scm"),
                "-I", str(device / "package/Common/mmio")]

    objects = []
    plan = [(kit / name, name) for name in KIT_SOURCES]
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

    # The firmware blob, generated here rather than checked in.
    import hashlib
    # The binary itself is committed on purpose as a user-authorised exception to AGENTS
    # 2.7, so the module is self-contained; only the C blob is generated.
    firmware = device / "package/Adreno650/firmware" / FIRMWARE
    if not firmware.is_file():
        raise SystemExit(f"firmware missing: {firmware}")
    blob = firmware.read_bytes()
    if len(blob) != FIRMWARE_BYTES:
        raise SystemExit(f"{FIRMWARE} is {len(blob)} bytes, pinned {FIRMWARE_BYTES}")
    digest = hashlib.sha256(blob).hexdigest()
    if digest != FIRMWARE_SHA256:
        raise SystemExit(f"{FIRMWARE} sha256 {digest} != pinned {FIRMWARE_SHA256}")
    sqe = device / "package/Adreno650/firmware" / "a650_sqe.fw"
    if not sqe.is_file():
        raise SystemExit(f"firmware missing: {sqe}")
    sqe_blob = sqe.read_bytes()
    generated = out / "DaguA650Firmware.c"
    body = ["/* Generated by scripts/dagu/dagu-gpu-a650-gmu.py. Do not edit. */",
            "#include <stdint.h>",
            "",
            "const unsigned char dagu_a650_gmu_firmware[] = {"]
    for at in range(0, len(blob), 12):
        body.append("\t" + " ".join(f"0x{b:02x}," for b in blob[at:at + 12]))
    body += ["};",
             f"const unsigned long dagu_a650_gmu_firmware_bytes = {len(blob)}ul;",
             f"const unsigned long dagu_a650_gmu_firmware_expected_bytes = {FIRMWARE_BYTES}ul;",
             f'const char *const dagu_a650_gmu_firmware_expected_sha = "{FIRMWARE_SHA256}";',
             "",
             "const unsigned char dagu_a650_sqe_firmware[] = {"]
    for at in range(0, len(sqe_blob), 12):
        body.append("\t" + " ".join(f"0x{b:02x}," for b in sqe_blob[at:at + 12]))
    body += ["};",
             f"const unsigned long dagu_a650_sqe_firmware_bytes = {len(sqe_blob)}ul;",
             ""]
    generated.write_text("\n".join(body))
    fw_obj = out / "DaguA650Firmware.o"
    result = run(command_for(record, generated, fw_obj, []),
                 cwd=record["directory"], log_path=out / "DaguA650Firmware-compile.log")
    if result.returncode:
        raise SystemExit("DaguA650Firmware compile failed:" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append(fw_obj)

    # Component archive consumed by this carrier: the kernel half of the GPU rewrite.
    # Expand every member so new files are picked up without editing this script.
    # device-common (libDaguCommon.a) is deliberately absent: it is force-loaded on
    # its own by configs/dagu_defconfig, so DebugUtil/DaguRpmh/monitor members must
    # not appear a second time here.
    for rel in ("dagu-gpu-kernel/libDaguGpuKernel.a",):
        comp_archive = tree / "build" / rel
        if not comp_archive.is_file():
            raise SystemExit(
                f"DaguA650Gmu: {comp_archive} missing; run the component script first "
                "(board.toml archives order)")
        members = out / (Path(rel).stem + "-members")
        if members.is_dir():
            shutil.rmtree(members)
        members.mkdir(parents=True)
        subprocess.run(["xcrun", "ar", "x", str(comp_archive)], cwd=members, check=True)
        found = sorted(members.glob("*.o"))
        if not found:
            raise SystemExit(f"DaguA650Gmu: {comp_archive} has no object members")
        objects.extend(found)
        print(f"DaguA650Gmu: merged {len(found)} objects from {rel}")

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
            "Run the dagu-ufs-native.py archive step first, or pass --no-carrier.")
    subprocess.run(["xcrun", "ar", "r", str(carrier), *[str(o) for o in objects]], check=True)
    carrier_listing = symbols(carrier)
    for name in ("_A650GmuColdStart",):
        if name not in carrier_listing:
            raise SystemExit(f"DaguA650Gmu: {name} missing from {carrier}")
    print(f"DaguA650Gmu: {carrier} <- " + " ".join(o.name for o in objects))


if __name__ == "__main__":
    main()
