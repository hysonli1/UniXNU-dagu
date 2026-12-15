#!/usr/bin/env python3
"""Stage the AGX accelerator class (package/Adreno650/services/AGXAccelerator.cpp) for the kernel.

Why this script exists
----------------------
`AGXAccelerator` derives from Apple's `IOAcceleratorES`, which only exists inside the
runtime-loaded ``com.apple.iokit.IOGPUFamily`` kext.  This kernel is statically linked and
cannot load native kexts (``OSKext.cpp`` refuses non-prelinked kexts without KXLD), so the
three imports the class needs are pinned at link time with ``.set`` to the audited absolute
addresses of that kext image (``package/Adreno650/docs/ioaccelerator-base-abi.json``):

    IOAcceleratorES::IOAcceleratorES(OSMetaClass const*)   ctor alias
    IOAcceleratorES::~IOAcceleratorES()                    non-deleting destructor
    IOAcceleratorES::gMetaClass                            metaclass storage

The class's static initializer must NOT run at load (the parent metaclass does not exist
before IOGPUFamily is loaded), so it is removed from ``__DATA,__mod_init_func`` and
exported for the publisher to call after loading IOGPUFamily
(``OSMetaClass::preModLoad`` -> ``dagu_accelerator_static_init()`` -> ``postModLoad``).

Adapted from UniXNU/scripts/build-adreno740-accelerator.py (same technique, our sources).
"""
import argparse
import importlib.util
import json
import subprocess
import sys
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
BASE = "IOAcceleratorES"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]


def run(command, cwd, log_path):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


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


def tool(name):
    """Prefer the CLANG_BIN toolchain (same one the kernel build uses), else xcrun."""
    import os
    prefix = os.environ.get("CLANG_BIN")
    if prefix:
        candidate = Path(prefix) / name
        if candidate.is_file():
            return str(candidate)
    return name


def section_bytes(path, section=b"__text"):
    """Return the machine code of a section, for the 'only the initializer may change' check."""
    raw = path.read_bytes()
    # Minimal Mach-O 64 walk: header is 32 bytes, commands follow.
    import struct
    magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<8I", raw, 0)
    if magic != 0xFEEDFACF:
        raise SystemExit(f"{path}: not a 64-bit little-endian Mach-O")
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", raw, at)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from("<I", raw, at + 64)[0]
            section_at = at + 72
            for _ in range(nsects):
                name = raw[section_at:section_at + 16].rstrip(b"\0")
                offset, length = struct.unpack_from("<2I", raw, section_at + 40)
                if name == section:
                    return raw[offset:offset + length]
                section_at += 80
        at += size
    return b""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--directory", type=Path)
    parser.add_argument("--no-carrier", action="store_true",
                        help="do not add the objects to build/sheng-ufs/libShengUfs.a")
    args = parser.parse_args()

    tree = Path.cwd()
    device = Path(__import__("os").environ.get("UNIXNU_DEVICE", ".")).resolve()
    gpu = device / "package/Adreno650"

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    plan_path = gpu / "docs/ioaccelerator-base-abi.json"
    if not plan_path.is_file():
        raise SystemExit(f"audited ABI table missing: {plan_path}")
    plan = json.loads(plan_path.read_text())

    source = gpu / "services/AGXAccelerator.cpp"
    header = gpu / "services/IOAcceleratorESBase.h"
    if not source.is_file() or not header.is_file():
        raise SystemExit("AGXAccelerator.cpp / IOAcceleratorESBase.h missing")

    out = (args.directory or tree / "build/dagu-accelerator").resolve()
    out.mkdir(parents=True, exist_ok=True)

    obj = out / "AGXAccelerator.o"
    includes = ["-I", str(gpu / "services"), "-I", str(gpu / "services/bo"),
                "-I", str(gpu / "include"),
                "-I", str(device / "package"),
                "-I", str(device / "package/Common"),
                "-DDAGU_GPU_KERNEL=1"]
    result = run(command_for(record, source, obj, FLAGS + includes),
                 cwd=record["directory"], log_path=out / "AGXAccelerator-compile.log")
    if result.returncode:
        raise SystemExit("AGXAccelerator compile failed:\n" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])

    # Which of the audited imports does this object actually reference?
    mangled = f"{len(BASE)}{BASE}"
    bindings = {
        f"__ZN{mangled}C2EPK11OSMetaClass": int(plan["protected_compatible_constructor_aliases"][0], 16),
        f"__ZN{mangled}D2Ev": int(plan["nondeleting_destructor"], 16),
        f"__ZN{mangled}10gMetaClassE": int(plan["metaclass"], 16),
    }
    nm = run([tool("llvm-nm"), "--undefined-only", str(obj)], cwd=out,
             log_path=out / "AGXAccelerator-nm.log")
    if nm.returncode:
        raise SystemExit("llvm-nm failed:\n" + (nm.stdout or "") + (nm.stderr or ""))
    undefined = {line.split()[-1] for line in nm.stdout.splitlines() if line.strip()}
    unexpected = sorted(name for name in undefined
                        if BASE in name and name not in bindings)
    if unexpected:
        raise SystemExit(f"unexpected original-base imports: {unexpected}")
    needed = {name: address for name, address in bindings.items() if name in undefined}
    if not needed:
        raise SystemExit("the accelerator object does not reference the audited base imports; "
                         "did the header change?")

    asm = out / "accelerator-bindings.S"
    asm.write_text(".text\n" + "".join(
        f".globl {name}\n.set {name}, {address:#x}\n" for name, address in sorted(needed.items())))
    bindings_obj = out / "accelerator-bindings.o"
    # The record forces the language (`-xc++`); drop it so clang infers assembly from `.S`.
    assembly_command = command_for(record, asm, bindings_obj, [])
    language_switches = {"-x", "-xc", "-xc++", "-xobjective-c++", "-xassembler-with-cpp"}
    assembly_command = [value for value in assembly_command
                        if value not in language_switches]
    result = run(assembly_command, cwd=record["directory"],
                 log_path=out / "accelerator-bindings-compile.log")
    if result.returncode:
        raise SystemExit("binding assembly failed:\n" + (result.stdout or "")[-2000:]
                         + (result.stderr or "")[-2000:])

    # Take the initializer out of __mod_init_func and keep it reachable by name.
    late = out / "AGXAccelerator.late.o"
    initializer = "__GLOBAL__sub_I_AGXAccelerator.cpp"
    result = run([tool("llvm-objcopy"),
                  "--remove-section=__DATA,__mod_init_func",
                  f"--globalize-symbol={initializer}", str(obj), str(late)],
                 cwd=out, log_path=out / "AGXAccelerator-objcopy.log")
    if result.returncode:
        raise SystemExit("llvm-objcopy failed:\n" + (result.stdout or "") + (result.stderr or ""))

    if section_bytes(obj) != section_bytes(late):
        raise SystemExit("only the owned initializer registration may change")

    archive = out / "libDaguAccelerator.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), str(late), str(bindings_obj)],
                   check=True, cwd=out)

    if not args.no_carrier:
        carrier = tree / "build/sheng-ufs/libShengUfs.a"
        if not carrier.is_file():
            raise SystemExit(f"{carrier} is missing; run the dagu-ufs-native.py archive "
                             "step first, or pass --no-carrier")
        subprocess.run(["xcrun", "ar", "r", str(carrier), str(late), str(bindings_obj)],
                       check=True, cwd=out)
        print(f"DaguAccelerator: {carrier} <- {late.name} {bindings_obj.name}")

    report = {
        "source": str(source),
        "header": str(header),
        "abi_table": str(plan_path),
        "bindings": {name: hex(address) for name, address in needed.items()},
        "initializer": initializer,
        "archive": str(archive),
        "runtime_qualified": False,
    }
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("PASS: staged AGXAccelerator builds against the audited IOAcceleratorES imports")
    for name, address in sorted(needed.items()):
        print(f"  .set {name} = {address:#x}")


if __name__ == "__main__":
    sys.exit(main())
