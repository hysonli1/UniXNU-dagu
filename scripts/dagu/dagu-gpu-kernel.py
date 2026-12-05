#!/usr/bin/env python3
"""Build the kernel half of the GPU rewrite (package/Gpu).

Compiles the host-testable core, the A650 board adapters, the kit-backed A650Power
and the kernel entry (DaguGpuEntry.cpp) with the kernel compile records.
Produces build/dagu-gpu-kernel/libDaguGpuKernel.a; the A650 component expands it
into its carrier archive so XNU links one copy.

Produces build/dagu-common/libDaguCommon.a and DebugUtil.o. The A650 component
links this archive into its own carrier (libDaguA650Gmu.a -> libShengUfs.a) so
the kernel gets one copy of DebugUtil; other modules can opt in later.

The kernel compile records are the same ones every component uses, so flags,
defines and include paths stay identical to the kernel build.
"""
import argparse
import importlib.util
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]


# The A650 kit path has one resolver, in dagu-gpu-a650-gmu.py: the soc feed checkout
# first, the parked refs clone second.  The tree copies scripts/dagu/ as a directory, so
# the two live side by side; load that one copy instead of keeping a second rule set here.
def a650_module():
    path = Path(__file__).resolve().with_name("dagu-gpu-a650-gmu.py")
    if not path.is_file():
        raise SystemExit(f"the A650 kit resolver is missing: {path}")
    spec = importlib.util.spec_from_file_location("build_dagu_a650_gmu", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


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

    gpu = device / "package/Gpu"
    sources = [
        gpu / "core/GpuDevice.cpp",
        gpu / "core/GpuPlatformData.cpp",
        gpu / "board/a650/A650Board.cpp",
        gpu / "board/a650/A650Io.cpp",
        gpu / "board/a650/A650PlatformData.cpp",
        gpu / "board/a650/A650KernelIo.cpp",
        gpu / "board/a650/A650Hwcg.cpp",
        gpu / "power/A650Power.cpp",
        gpu / "smmu/A650Smmu.cpp",
        gpu / "smmu/A650SmmuPageTable.cpp",
        gpu / "gmu/A650GmuAdapter.cpp",
        gpu / "gmu/A650GmuColdStart.cpp",
        gpu / "cp/A650Cp.cpp",
        gpu / "ring/A650Ring.cpp",
        gpu / "submit/A650Submit.cpp",
        gpu / "irq/A650Irq.cpp",
        gpu / "zap/A650Zap.cpp",
        gpu / "service/A650Publish.cpp",
        gpu / "service/A650UserClient.cpp",
        gpu / "diag/A650Diag.cpp",
        gpu / "service/A650BoArena.cpp",
        gpu / "memory/A650Memory.cpp",
        gpu / "diag/DaguTrace.cpp",
        gpu / "kernel/DaguGpuEntry.cpp",
        gpu / "kernel/DaguGpuBringUpService.cpp",
    ]
    for source in sources:
        if not source.is_file():
            raise SystemExit(f"GPU kernel source missing: {source}")

    # Neither kit is vendored: the A650 one comes from the soc feed (or the parked refs
    # clone) and AdrenoFirmware from the UniXNU checkout the root board.toml names.
    a650 = a650_module()
    kit = a650.a650_kit(device)
    adreno_kit = a650.unixnu_root(device) / "kits/AdrenoFirmware"
    if not (adreno_kit / "AdrenoHfiStartup.h").is_file():
        raise SystemExit(f"AdrenoFirmware kit missing: {adreno_kit}")

    out = (args.directory or tree / "build/dagu-gpu-kernel").resolve()
    out.mkdir(parents=True, exist_ok=True)
    includes = ["-I", str(gpu / "include"), "-I", str(gpu / "core"),
                "-I", str(gpu / "board/a650"), "-I", str(gpu / "power"),
                "-I", str(gpu / "diag"), "-I", str(gpu / "kernel"),
                "-I", str(gpu / "smmu"), "-I", str(gpu / "vm"), "-I", str(gpu / "memory"), "-I", str(gpu / "gmu"),
                "-I", str(gpu / "cp"), "-I", str(gpu / "irq"), "-I", str(gpu / "zap"), "-I", str(gpu / "service"),
                "-I", str(device / "package/common"),
                "-I", str(kit), "-I", str(adreno_kit)]
    flags = ["-DDAGU_GPU_KERNEL=1"] + includes
    objects = []
    for source in sources:
        obj = out / (source.stem + ".o")
        result = run(command_for(record, source, obj, FLAGS + flags),
                     cwd=record["directory"], log_path=out / (source.stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{source.name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # Embed a650_zap.elf as C-linkage byte array (matching a650_gmu.bin / a650_sqe.fw).
    zap_fw = gpu / "firmware/a650_zap.elf"
    if not zap_fw.is_file():
        raise SystemExit(f"ZAP firmware missing: {zap_fw}")
    zap_blob = zap_fw.read_bytes()
    zap_gen = out / "DaguA650ZapFirmware.cpp"
    zap_body = [
        "/* Generated by scripts/dagu/dagu-gpu-kernel.py. Do not edit. */",
        'extern "C" {',
        "extern const unsigned char dagu_a650_zap_firmware[] = {",
    ]
    for at in range(0, len(zap_blob), 12):
        zap_body.append("\t" + " ".join(f"0x{b:02x}," for b in zap_blob[at:at + 12]))
    zap_body += [
        "};",
        f"extern const unsigned long dagu_a650_zap_firmware_bytes = {len(zap_blob)}ul;",
        "}",
        "",
    ]
    zap_gen.write_text("\n".join(zap_body))
    zap_obj = out / "DaguA650ZapFirmware.o"
    result = run(command_for(record, zap_gen, zap_obj, FLAGS + flags),
                 cwd=record["directory"], log_path=out / "DaguA650ZapFirmware-compile.log")
    if result.returncode:
        raise SystemExit("DaguA650ZapFirmware.cpp compile failed:\n" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append(zap_obj)

    archive = out / "libDaguGpuKernel.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(o) for o in objects], check=True)
    print(f"DaguGpuKernel: {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
