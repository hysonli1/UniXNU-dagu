#!/usr/bin/env python3
"""Build the physical-key driver for dagu (package/Buttons) into build/dagu-buttons/libDaguButtons.a.

The board's power and volume keys are three registers behind the SPMI PMIC arbiter's read-only observer
channels, so the driver is one poll thread and no IOKit class:

    DaguButtonsCore.h      the arbiter/PON/GPIO6 constants, the decode and the 3-sample debounce (host-tested);
    DaguButtonsRuntime.cpp the thread: map core/obsrvr, resolve PPID 0x008 and 0x0C5 to APIDs, self-test GPIO6,
                           poll both RT_STS registers and call dagu_hid_button_send() on each settled change;
    DaguButtonsProbe.cpp   the boot-arg gate, `dagu-buttons=1`.

Two departures from the other board scripts, both deliberate:

1. No object is staged "late". `late` staging exists to keep a C++ static initializer out of
   __DATA,__mod_init_func until the metaclasses it needs are registered (DaguBacklight, DaguHidInput,
   NativeKeyStoreEvents). Buttons defines no OSMetaClass and needs no preModLoad/postModLoad window, so its
   initializers -- none of which are dynamic -- may stay where the compiler puts them. The check below proves
   that: the archive must carry no __mod_init_func entry and no __GLOBAL__sub_I_*, which is also what makes the
   archive safe to force-load at any point of the boot.

2. The archive is not folded into libShengUfs.a. The keys are independent of the storage stack, and an archive
   whose only entry point is called from the board glue (next to dagu_backlight_probe/dagu_touch_probe in
   DaguDisplayGlue.cpp) must be force-loaded or its members are never pulled in:
       KERNEL_EXTRA_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-buttons/libDaguButtons.a
   which this board expresses as CONFIG_XNU_EXTRA_LD_ARCHIVES, the same generic hook the A650 carrier and the
   accelerator archive already use.

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is found
through UNIXNU_DEVICE -- the variable the build exports for exactly this -- as dagu-power-platform.py does.
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

# The two translation units, and what each must leave in the archive.
SOURCES = ["DaguButtonsRuntime.cpp", "DaguButtonsProbe.cpp"]
REQUIRED = ["_dagu_buttons_probe", "_dagu_buttons_runtime_start"]


def command_for(record, source, destination, extra):
    """Reuse one XNU compile record: same flags, defines and include paths as the kernel build."""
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


def symbols(archive):
    return subprocess.run(["xcrun", "nm", "-g", str(archive)],
                          capture_output=True, text=True).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE)")
    parser.add_argument("--directory", type=Path, help="output directory (default: build/dagu-buttons)")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                               if os.environ.get("UNIXNU_DEVICE") else None)
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Buttons")
    source_dir = device / "package/Buttons"
    for name in SOURCES:
        if not (source_dir / name).is_file():
            raise SystemExit(f"Buttons source missing: {source_dir / name}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / "build/dagu-buttons").resolve()
    out.mkdir(parents=True, exist_ok=True)
    # package/ carries types.h as "types.h" and the logger as "DebugUtil/DebugUtil.h"; package/Buttons carries
    # DaguButtonsCore.h. Same pair the backlight and touch compiles use.
    includes = ["-I", str(device / "package"),
                "-I", str(device / "package/common"),
                "-I", str(source_dir)]

    objects = []
    for name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        result = run(command_for(record, source_dir / name, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (Path(name).stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    archive = out / "libDaguButtons.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects], check=True)

    # No OSMetaClass, so no initializer may hide in the archive: a __mod_init_func entry would run before
    # whatever the first caller needs, and a __GLOBAL__sub_I_* symbol would mean some static object was
    # constructed after all. Either one is a bug in this module, not a thing to stage around.
    for obj in objects:
        listing = subprocess.run(["xcrun", "nm", str(obj)], capture_output=True, text=True).stdout
        if "__mod_init_func" in listing:
            raise SystemExit(f"{obj.name}: unexpected __mod_init_func (Buttons defines no IOKit class)")
        if "__GLOBAL__sub_I" in listing:
            raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"libDaguButtons.a missing: " + ", ".join(missing))

    print(f"DaguButtons: {archive} ({len(objects)} objects; force-load it, "
          "dagu_buttons_probe is only called from the board glue)")


if __name__ == "__main__":
    main()
