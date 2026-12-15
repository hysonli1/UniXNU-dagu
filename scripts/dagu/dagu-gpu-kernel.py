#!/usr/bin/env python3
"""Build the kernel half of the GPU rewrite (package/Adreno650).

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
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Common")
    device = Path(device_env).resolve()

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    gpu = device / "package/Adreno650"
    # Phase 3 五块布局：include/（跨层契约）、services/（IOKit 服务层）、
    # kernel/（硬件核心层）、diag/、docs/。kernel/ 不包含 services/ 的私有头。
    sources = [
        gpu / "kernel/GpuDevice.cpp",
        gpu / "kernel/GpuPlatformData.cpp",
        gpu / "kernel/board/A650Board.cpp",
        gpu / "kernel/board/A650Io.cpp",
        gpu / "kernel/board/A650PlatformData.cpp",
        gpu / "kernel/board/A650KernelIo.cpp",
        gpu / "kernel/board/A650Hwcg.cpp",
        gpu / "kernel/board/A650Power.cpp",
        gpu / "kernel/smmu/A650Smmu.cpp",
        gpu / "kernel/smmu/A650SmmuPageTable.cpp",
        gpu / "kernel/smmu/A650PtPool.cpp",
        gpu / "kernel/gmu/A650GmuAdapter.cpp",
        gpu / "kernel/gmu/A650GmuColdStart.cpp",
        gpu / "kernel/cp/A650Cp.cpp",
        gpu / "kernel/cp/A650Ring.cpp",
        gpu / "kernel/cp/A650Submit.cpp",
        gpu / "kernel/irq/A650Irq.cpp",
        gpu / "kernel/zap/A650Zap.cpp",
        gpu / "kernel/memory/A650Memory.cpp",
        gpu / "kernel/DaguGpuEntry.cpp",
        gpu / "kernel/DaguGpuBringUpService.cpp",
        gpu / "services/A650Publish.cpp",
        gpu / "services/A650UserClient.cpp",
        gpu / "services/bo/A650BoArena.cpp",
        gpu / "services/bo/A650BoCache.cpp",
        gpu / "diag/A650Diag.cpp",
        gpu / "diag/DaguTrace.cpp",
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
    includes = ["-I", str(gpu / "include"),
                "-I", str(gpu / "kernel"), "-I", str(gpu / "kernel/board"),
                "-I", str(gpu / "kernel/smmu"), "-I", str(gpu / "kernel/memory"),
                "-I", str(gpu / "kernel/gmu"), "-I", str(gpu / "kernel/cp"),
                "-I", str(gpu / "kernel/irq"), "-I", str(gpu / "kernel/zap"),
                "-I", str(gpu / "services"), "-I", str(gpu / "services/bo"),
                "-I", str(gpu / "diag"),
                "-I", str(device / "package"),
                "-I", str(device / "package/Common"),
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
