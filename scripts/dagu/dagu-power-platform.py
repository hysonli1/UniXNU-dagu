#!/usr/bin/env python3
"""Build the board's two power archives: the PMGR shim and the platform reset + EPSS objects.

libShengPlatformPower.a is what build-xnu-4k-baseline.sh links when XNU_SHENG_PMGR=1 and
fails with a bare "test -f" otherwise. Nothing in this checkout produces it, so the board
supplies its own: an IOService published as ApplePMGRNub, which is the service the target
AMFI waits for before it reads the power-manager register.

libDaguPowerReset.a is the archive that always links: configs/dagu_defconfig puts it in
CONFIG_XNU_EXTRA_LD_ARCHIVES with -force_load, and package/Display/DaguDisplayGlue.cpp calls
dagu_power_halt_restart_init() unconditionally. It carries three objects:

  DaguPlatformReset.cpp  the PSCI PE_halt_restart/reboot callback; the tail of its init calls
                         dagu_epss_init() and then dagu_rtc_init();
  DaguEpss.cpp           the SM8250-AC EPSS CPU-frequency driver plus the `cpu.*` console
                         family (package/Power/DaguEpss.{h,cpp}, decisions in DaguEpssCore.h);
  rtc/DaguRtc.cpp        the PM8150 (PPID 0x060) SPMI wall clock plus the `rtc.*` console data
                         (package/Power/rtc/, decisions in DaguRtcCore.h). It is the module that
                         replaces the 1969-12-31 boot: it registers with armdt_platform_clock_register
                         and writes the resolved time into XNU's calendar before userland starts.
                         It is compiled with -DDAGU_RTC_BUILD_EPOCH=<this build's UTC epoch>, the
                         last-resort anchor a dead coin cell falls back to.

DaguEpss.o rides here rather than in libShengPlatformPower.a for one concrete reason:
XNU_SHENG_PMGR is 0 on this board, so build-xnu-4k-baseline.sh never puts the PMGR archive on
the link line and code inside it is dead weight. Keeping the two archives apart also keeps the
still unverified ApplePMGRNub service out of the kernel while the EPSS driver is live and
testable from the console.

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
    source = device / "package/Power/PlatformPower.cpp"
    reset_source = device / "package/Power/DaguPlatformReset.cpp"
    epss_source = device / "package/Power/DaguEpss.cpp"
    rtc_source = device / "package/Power/rtc/DaguRtc.cpp"
    if not source.is_file():
        raise SystemExit(f"shim source missing at {source}")
    if not reset_source.is_file():
        raise SystemExit(f"reset source missing at {reset_source}")
    if not epss_source.is_file():
        raise SystemExit(f"EPSS source missing at {epss_source}")
    if not rtc_source.is_file():
        raise SystemExit(f"RTC source missing at {rtc_source}")

    out = tree / "build/sheng-platform-power"
    out.mkdir(parents=True, exist_ok=True)
    obj = out / "ShengPlatformPower.o"
    reset_obj = out / "DaguPlatformReset.o"
    epss_obj = out / "DaguEpss.o"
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
                    "-I", str(device / "package"),
                    "-I", str(device / "package/common"),
                    "-I", str(device / "package/Power"),
                    "-mgeneral-regs-only"]
        command += extra or []
        result = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
        (out / log_name).write_text((result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit((result.stdout or "") + (result.stderr or ""))

    build_one(source, obj, "compile.log")
    build_one(reset_source, reset_obj, "DaguPlatformReset-compile.log")
    build_one(epss_source, epss_obj, "DaguEpss-compile.log")
    # The RTC's build epoch is this archive build's own UTC time, in seconds: the anchor a board whose
    # PM8150 lost VCOIN falls back to instead of 1969. It is deliberately a build input (a rebuilt
    # archive moves the anchor), not a constant in the source.
    build_epoch = int(time.time())
    build_one(rtc_source, rtc_obj, "DaguRtc-compile.log",
              ["-DDAGU_RTC_BUILD_EPOCH=" + str(build_epoch)])

    archive = out / "libShengPlatformPower.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", archive, str(obj)], check=True)

    # All three objects go into the archive that is force-loaded, so dagu_epss_init()/dagu_rtc_init()
    # are reachable from dagu_power_halt_restart_init() and dagu_epss_handle_command()/the `rtc.*`
    # exports from the console's weak imports.
    reset_archive = out / "libDaguPowerReset.a"
    reset_archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", reset_archive, str(reset_obj), str(epss_obj), str(rtc_obj)],
                   check=True)

    # Gate: the exports the rest of the kernel refers to must be defined by this archive. Without
    # this, a link would silently fall back to the weak-import null and `cpu.*` would go dark.
    listing = subprocess.run(["xcrun", "nm", "-g", str(reset_archive)],
                             capture_output=True, text=True).stdout
    defined = set()
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-2] not in ("U", "u"):
            defined.add(fields[-1])
    missing = [name for name in ("_dagu_power_halt_restart_init", "_dagu_epss_init",
                                 "_dagu_epss_handle_command", "_dagu_rtc_init",
                                 "_dagu_rtc_set_wall", "_dagu_rtc_snapshot")
               if name not in defined]
    if missing:
        raise SystemExit(f"{reset_archive}: missing symbols {missing}")

    print(f"PMGR shim: {archive} ; Platform reset + EPSS + RTC (epoch {build_epoch}): "
          f"{reset_archive}")


if __name__ == "__main__":
    main()
