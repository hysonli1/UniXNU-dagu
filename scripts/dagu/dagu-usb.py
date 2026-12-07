#!/usr/bin/env python3
"""Build libDaguUsb.a: the Phase 1 bare-metal DWC3 CDC-ACM debug console for dagu.

The console is one translation unit (package/UsbDagu/DaguUsbCdc.cpp) plus four headers, and
the archive holds exactly one object. It is compiled with the same XNU compile record every
other component on this board uses, so flags, defines and include paths stay identical to the
kernel build and there is no second opinion about the ABI.

Two things this script does that a plain `clang -c` would not:

1. It removes __DATA,__mod_init_func from the object. The console has no static constructors
   that need to run at load time (there is nothing to initialise: the controller comes up on
   the probe thread), and a module initializer in an archive that the kernel links late is a
   boot-order hazard: it would run before the code that calls dagu_usb_debug_probe() and could
   not be sequenced against IOService publication. Removing the section is asserted, not
   assumed, and the build fails if the section is still there.

2. It writes build-report.json with the archive and source hashes, because this board's other
   board-level archives do the same and the report is what a later audit compares against.

The console is gated at run time by the boot argument dagu-usb=1 (DaguUsbCdc.cpp,
dagu_usb_debug_probe), so an object built here is inert on a boot without it.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path

# The same record package/common, NativeUfs-dagu and every kit compile reuses.
CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

# Warnings-as-errors, minus the four the pinned XNU headers themselves trip (the kernel build
# disables them for the same reason). -Wno-deprecated-volatile is not cosmetic here: the driver
# writes MMIO through volatile pointers and must not take the C++20 deprecation path.
FLAGS = [
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wno-unused-parameter",
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
    "-Wno-deprecated-volatile",
    "-Wno-unused-function",
    "-fno-sanitize=signed-integer-overflow",
    "-mgeneral-regs-only",
]

SOURCES = ["DaguUsbCdc.cpp"]
HEADERS = ["DaguUsbCdc.h", "DaguUsbHw.h", "DaguUsbWire.h", "DaguUsbCommands.h"]
MONITOR_SOURCES = ["DaguMonitor.cpp", "DaguHud.cpp"]
MONITOR_HEADERS = ["DaguMonitor.h", "DaguHud.h"]


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def command_for(record, source, destination, extra):
    """Reuse one XNU compile record, exactly as the rest of the board's scripts do."""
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
    result = subprocess.run([str(x) for x in command], cwd=cwd, capture_output=True, text=True)
    log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def macho_sections(blob):
    """Section names of a thin little-endian ARM64 Mach-O, for the __mod_init_func assertion."""
    import struct

    magic, _, _, _, count, _ = struct.unpack_from("<6I", blob, 0)
    if magic != 0xFEEDFACF:
        raise SystemExit("not a thin little-endian ARM64 Mach-O object")
    names, offset = set(), 32
    for _ in range(count):
        command, length = struct.unpack_from("<II", blob, offset)
        if command == 0x19:  # LC_SEGMENT_64
            _, _, _, _, _, _, _, nsects, _ = struct.unpack_from("<16s4Q4I", blob, offset + 8)
            for index in range(nsects):
                at = offset + 72 + index * 80
                section = struct.unpack_from("<16s16s", blob, at)[0]
                names.add(section.rstrip(b"\0").decode())
        offset += length
    return names


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--directory", type=Path, help="output (default build/dagu-usb)")
    parser.add_argument("--checkout", type=Path, help="device repository root (default UNIXNU_DEVICE)")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu/ios-obj").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu/ios-obj): "
                         "out/<device>/<os profile>/<config>/tree")

    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                               if os.environ.get("UNIXNU_DEVICE") else None)
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/UsbDagu")
    usb_dir = device / "package/UsbDagu"
    monitor_dir = device / "package/Monitor"
    common_dir = device / "package/common"

    missing = [name for name in SOURCES + HEADERS if not (usb_dir / name).is_file()]
    if missing:
        raise SystemExit(f"package/UsbDagu missing: {', '.join(missing)}")
    if not (common_dir / "DebugUtil/DebugUtil.h").is_file():
        raise SystemExit(f"{common_dir / 'DebugUtil/DebugUtil.h'} missing: the console logs"
                         " through DebugUtil")
    missing_mon = [name for name in MONITOR_SOURCES + MONITOR_HEADERS
                   if not (monitor_dir / name).is_file()]
    if missing_mon:
        raise SystemExit(f"package/Monitor missing: {', '.join(missing_mon)}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-usb").resolve()
    out.mkdir(parents=True, exist_ok=True)

    objcopy = (shutil.which("llvm-objcopy")
               or next((p for p in ("/opt/local/libexec/llvm-20/bin/llvm-objcopy",
                                    "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
                                    "/usr/local/opt/llvm/bin/llvm-objcopy")
                        if Path(p).is_file()), None))
    if not objcopy:
        raise SystemExit("llvm-objcopy not found (brew install llvm / MacPorts llvm-20)")

    # -I the driver's own directory, package/Monitor for DaguMonitor.h, and package/common
    # for "DebugUtil/DebugUtil.h" (the logger lives at package/common/DebugUtil/DebugUtil.h).
    includes = ["-I", str(usb_dir), "-I", str(monitor_dir), "-I", str(common_dir)]
    compile_sources = [usb_dir / name for name in SOURCES] + [
        monitor_dir / name for name in MONITOR_SOURCES
    ]
    all_tracked = (
        [usb_dir / name for name in SOURCES + HEADERS]
        + [monitor_dir / name for name in MONITOR_SOURCES + MONITOR_HEADERS]
        # DebugUtil.h includes DebugTags.def; both are the console's log contract, so a change
        # to either must show up in the report's source hashes.
        + [common_dir / "DebugUtil/DebugUtil.h", common_dir / "DebugUtil/DebugTags.def"]
    )

    objects = []
    for src in compile_sources:
        obj = out / (src.stem + ".o")
        result = run(command_for(record, src, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (src.stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{src.name} compile failed:\n"
                             + (result.stdout or "")[-4000:] + (result.stderr or "")[-4000:])
        objects.append(obj)

    # The console must not carry a module initializer: nothing in it needs load-time
    # construction, and on this board the archive is linked into the kernel late.
    for obj in objects:
        subprocess.run([objcopy, "--remove-section=__DATA,__mod_init_func", str(obj)], check=True)
        sections = macho_sections(obj.read_bytes())
        if "__mod_init_func" in sections:
            raise SystemExit(f"__mod_init_func remained in {obj.name}")

    archive = out / "libDaguUsb.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]], check=True)

    report = {
        "component": "UsbDagu",
        "description": "Phase 1 bare-metal DWC3 CDC-ACM debug console + read-only monitor (boot-arg dagu-usb=1)",
        "archive": str(archive.relative_to(tree)) if archive.is_relative_to(tree) else str(archive),
        "archive_sha256": sha256(archive),
        "objects": [o.name for o in objects],
        "sources": [str(p) for p in compile_sources],
        "source_sha256": {str(p): sha256(p) for p in all_tracked},
        "entry_point": "dagu_usb_debug_probe",
        "boot_argument": "dagu-usb=1",
        "mod_init_func_removed": True,
    }
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"UsbDagu: {archive} sha256 {report['archive_sha256']}")


if __name__ == "__main__":
    main()
