#!/usr/bin/env python3
"""Build the board's two platform-power archives: the PMGR shim and the platform reset + RTC objects.

libShengPlatformPower.a is what build-xnu-4k-baseline.sh links when XNU_SHENG_PMGR=1 and
fails with a bare "test -f" otherwise. Nothing in this checkout produces it, so the board
supplies its own: an IOService published as ApplePMGRNub, which is the service the target
AMFI waits for before it reads the power-manager register.

libDaguPowerReset.a is the archive that always links: configs/dagu_defconfig puts it in
CONFIG_XNU_EXTRA_LD_ARCHIVES with -force_load, and package/Display/DaguDisplayGlue.cpp calls
dagu_power_halt_restart_init() unconditionally. It carries exactly two objects:

  platform/DaguPlatformReset.cpp  the PSCI PE_halt_restart/reboot callback; its tail calls the
                                  weak dagu_rtc_init() hook, so the wall clock is always reachable
                                  from the one TU that always links;
  rtc/DaguRtc.cpp                 the PM8150 (PPID 0x060) SPMI wall clock plus the `rtc.*`
                                  console data (package/Power/rtc/, decisions in DaguRtcCore.h).
                                  It is the module that replaces the 1969-12-31 boot: it registers
                                  with armdt_platform_clock_register and writes the resolved time
                                  into XNU's calendar before userland starts. It is compiled with
                                  -DDAGU_RTC_BUILD_EPOCH=<this build's UTC epoch>, the last-resort
                                  anchor a dead coin cell falls back to.

The SM8250-AC EPSS CPU-frequency driver (DaguEpss.cpp/.h/DaguEpssCore.h) used to be a third
object here. It is gone from package/Power: the module moved to package/Performance/epss with
its own archive (scripts/dagu/dagu-epss.py) and its own host suite, so this script no longer
compiles or archives it. DaguPlatformReset.cpp still carries one *weak call* to dagu_epss_init()
-- a link-time pull, not a source dependency -- so a build with the EPSS archive on the link line
still gets its boot hook, and a build without it (or one that only defines
dagu_epss_handle_command() for the console) links and skips it. The gate below therefore only
requires that this archive does not *define* the EPSS symbols; importing them weakly is the
contract.

Archive scripts run with the build tree as cwd, which has no package/ directory, so the
checkout is found through UNIXNU_DEVICE -- the variable the build exports for exactly this.
"""
import argparse
import os
import json
import subprocess
import time
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkout", type=Path)
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")
    # The shim is board code and lives in the device repository. The build exports
    # UNIXNU_DEVICE for exactly this; the tree package/ symlink points at the main
    # repository, so it is not the right base.
    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                                if os.environ.get("UNIXNU_DEVICE") else None)

    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate the shim source")
    # The three platform sources live under package/Power/platform and package/Power/rtc since the
    # platform/ split; the EPSS object is deliberately not part of this archive any more.
    source = device / "package/Power/platform/PlatformPower.cpp"
    reset_source = device / "package/Power/platform/DaguPlatformReset.cpp"
    rtc_source = device / "package/Power/rtc/DaguRtc.cpp"
    if not source.is_file():
        raise SystemExit(f"shim source missing at {source}")
    if not reset_source.is_file():
        raise SystemExit(f"reset source missing at {reset_source}")
    if not rtc_source.is_file():
        raise SystemExit(f"RTC source missing at {rtc_source}")

    out = tree / "build/sheng-platform-power"
    out.mkdir(parents=True, exist_ok=True)
    obj = out / "ShengPlatformPower.o"
    reset_obj = out / "DaguPlatformReset.o"
    rtc_obj = out / "DaguRtc.o"

    record = json.loads((tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit"
                                "/DEVELOPMENT/IOPlatformExpert.cpo.json")
                       .read_text().strip().rstrip(","))
    values = record["arguments"]

    def build_one(src, dst, log_name, extra=None):
        command, index = [], 0
        while index < len(values):
            value = values[index]
            if value == record["file"]:
                command.append(str(src))
            elif value == "-o":
                command += ["-o", str(dst)]
                index += 1
            elif value in ("-MF", "-MJ"):
                index += 1
            elif value == "-Xclang" and values[index + 1].startswith("-W"):
                index += 1
            elif not value.startswith("-W") and value not in ("-MD", "-MP"):
                command.append(value)
            index += 1
        command += ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-Wno-c99-designator", "-Wno-reorder-init-list",
                    "-Wno-deprecated-declarations",
                    "-fno-sanitize=signed-integer-overflow",
                    "-I", str(tree / ".cache/xnu-work/osfmk"),
                    # package/Power/platform holds DaguPowerDispatch.h; package/Power/rtc holds the
                    # clock's own two headers, and both TUs also see the package roots they include.
                    "-I", str(device / "package"),
                    "-I", str(device / "package/common"),
                    "-I", str(device / "package/Power"),
                    "-I", str(device / "package/Power/platform"),
                    "-I", str(device / "package/Power/rtc"),
                    "-mgeneral-regs-only"]
        command += extra or []
        result = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
        (out / log_name).write_text((result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit((result.stdout or "") + (result.stderr or ""))

    build_one(source, obj, "compile.log")
    build_one(reset_source, reset_obj, "DaguPlatformReset-compile.log")
    # The RTC's build epoch is this archive build's own UTC time, in seconds: the anchor a board whose
    # PM8150 lost VCOIN falls back to instead of 1969. It is deliberately a build input (a rebuilt
    # archive moves the anchor), not a constant in the source.
    build_epoch = int(time.time())
    build_one(rtc_source, rtc_obj, "DaguRtc-compile.log",
              ["-DDAGU_RTC_BUILD_EPOCH=" + str(build_epoch)])

    archive = out / "libShengPlatformPower.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", archive, str(obj)], check=True)

    # Both objects go into the archive that is force-loaded, so dagu_rtc_init() is reachable from
    # dagu_power_halt_restart_init() and the `rtc.*` exports from the console's weak imports.
    reset_archive = out / "libDaguPowerReset.a"
    reset_archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", reset_archive, str(reset_obj), str(rtc_obj)],
                   check=True)

    # Gate: the exports the rest of the kernel refers to must be defined by this archive. Without
    # this, a link would silently fall back to the weak-import null and the clock would go dark.
    listing = subprocess.run(["xcrun", "nm", "-g", str(reset_archive)],
                             capture_output=True, text=True).stdout
    defined = set()
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-2] not in ("U", "u"):
            defined.add(fields[-1])
    missing = [name for name in ("_dagu_power_halt_restart_init",
                                 "_dagu_rtc_init", "_dagu_rtc_set_wall", "_dagu_rtc_snapshot")
               if name not in defined]
    if missing:
        raise SystemExit(f"{reset_archive}: missing symbols {missing}")

    # The moved driver must not resurface through this archive: a *defined* dagu_epss_init() here would
    # mean an object came back that this script no longer compiles or audits. A weak *import* is expected
    # (DaguPlatformReset.cpp's boot hook) and is not in `defined`.
    for name in ("_dagu_epss_init", "_dagu_epss_handle_command"):
        if name in defined:
            raise SystemExit(f"{reset_archive}: unexpected {name}; the EPSS driver lives in "
                             "package/Performance/epss (scripts/dagu/dagu-epss.py) now")

    print(f"PMGR shim: {archive} ; Platform reset + RTC (epoch {build_epoch}): {reset_archive}")


if __name__ == "__main__":
    main()
