#!/usr/bin/env python3
"""Build the device-common module: the Layer 0 shared services every other module links.

Layer 0 means "owns no hardware engine": the logger (package/Common/DebugUtil), the MMIO
window authority (package/Common/mmio) and the HWMonitor family (package/Common/hwmonitor).  The
SoC-wide register authorities are *Layer 1* and live in their own archive,
build/dagu-qcom/libDaguQcom.a (scripts/dagu/dagu-qcom.py): RPMh, the SPMI v5 bus, GCC, TLMM,
the three GENI blocks, and Wave 2's SCM/PAS/MDT plus the SMEM/SMP2P/GLINK/QMP IPC quartet.
Each of those owns a register block, a lock or a software bitmap over
shared hardware, so each has to exist exactly once in the kernel -- which is now expressed as
an archive boundary instead of as a comment.

Every translation unit is compiled separately -- the console command parser, the trace ring and
each HWMonitor unit stay independent objects so a target only pulls in what it calls -- and all of
them go into one archive:

    build/dagu-common/DebugUtil.o
    build/dagu-common/DebugTrace.o
    build/dagu-common/DebugConsole.o
    build/dagu-common/DaguCmdRegistry.o          (package/Common/DebugUtil)
    build/dagu-common/DaguMmio.o                 (package/Common/mmio)
    build/dagu-common/DaguInitTable.o            (package/Common/init)
    build/dagu-common/HwMonRegistry.o           (package/Common/hwmonitor/core)
    build/dagu-common/KlogRing.o                (package/Common/hwmonitor/core)
    build/dagu-common/HwMonLogHub.o             (package/Common/hwmonitor/core)
    build/dagu-common/HwMonSysctl.o             (package/Common/hwmonitor/export)
    build/dagu-common/HwMonConsole.o            (package/Common/hwmonitor/export)
    build/dagu-common/HwMonSysProviders.o       (package/Common/hwmonitor/providers)
    build/dagu-common/DaguHud.o                 (package/Common/hwmonitor/hud)
    build/dagu-common/DaguFatFs.o               (package/Common/fs, plain C)
    build/dagu-common/libDaguCommon.a   (ar rcs over all fourteen)

DaguFatFs is the read-only FAT16/FAT32 reader the ADSP and GPU loaders use to find their
firmware on the boot volume.  It is the only C (not C++) unit here, so it compiles with the
osfmk record (startup.o.json) instead of the iokit one.  That record puts
`.cache/xnu-work/osfmk/libsa` on `-I`, and libsa carries its own `types.h` -- the same trap
scripts/dagu/dagu-qcom.py documents at length.  The FAT unit therefore takes its include
roots as `-iquote`, and the C record is run over a one-line `#include "types.h"` probe with
`-M` first (`assert_types_h_is_ours`, imported from dagu-qcom.py so there is exactly one
copy of that check): a shadowed types.h still compiles, so the dependency list is the only
cheap place to catch it.

This archive is a first-class bottom library, not a passenger in the GPU one.  It is listed
first in configs/dagu_defconfig CONFIG_XNU_EXTRA_LD_ARCHIVES
(-Wl,-force_load,{tree}/build/dagu-common/libDaguCommon.a), immediately followed by
libDaguQcom.a, so the kernel gets exactly one copy of the logger, one copy of the HWMonitor family
and one copy of each register authority.  It used to be expanded member-by-member into
libDaguA650Gmu.a, which made every new TU here ride inside the GPU archive;
scripts/dagu/dagu-gpu-a650-gmu.py no longer merges it, and a new Layer 0 file under
package/Common/ only needs this script.  Other modules can opt in later -- by force-loading,
never by absorbing members.

DaguRpmh, QcomClk and QcomTlmm used to ride here.  Wave 1 split them out into
package/_Qcom/{rpmh,clk,pinctrl} and build/dagu-qcom/libDaguQcom.a, and they are gone from this
list on purpose: compiling any of them here as well would put a second owner of the RPMh TCS
bitmap, the GCC vote register or the TLMM pad table in the same kernel.  Two guards keep that
from creeping back -- dagu-qcom.py refuses to build when a strong symbol it defines is also
defined here (it may only run after this script, which board.toml orders), and
check-modules.py checks the whole force-load set for duplicate strong definitions.

The kernel compile records are the same ones every component uses, so flags, defines and
include paths stay identical to the kernel build.

HWMonitor v3 (package/Common/hwmonitor) rides here too: the registry, the klog
reader, the log hub, the `hwmon.*` console family, the three runtime sysctls, the
built-in sys/cpu/mem providers and the GOP HUD. Drivers register their own nodes
by calling `hw_mon_register*()`; no script change is needed to add one, which
is the whole point of the registry. The HWMonitor TUs keep the console's relaxed
warning set (they write MMIO through volatile pointers and the kernel record
defines `volatile=__volatile`), and every one of them is gated for "0 static
constructors" below.

The gate at the end is package/Common/gate/macho_gate.py, the same module every other dagu
script and check-modules.py use: 0 __mod_init_func slots and no __GLOBAL__sub_I_* on every
object, checked before `ar` hides the members.  A load-time initializer here would run before
the window it needs is mapped, and the archive is force-loaded, so the whole log path would
break at once rather than silently.
"""
import argparse
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
# The FAT reader is plain C, so it follows the osfmk record the kernel uses for its own .c TUs.
C_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]
C_FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]

# The FAT reader's public surface (package/Common/fs/DaguFatFs.h). The ADSP and GPU loaders
# reference it through extern "C" declarations only; without this check a rename upstream
# would still link, because libDaguCommon.a is force-loaded and nothing here is called by
# name at link time.
FAT_REQUIRED = ("dagu_fat_mount", "dagu_fat_find_path", "dagu_fat_read_file")
INIT_REQUIRED = (
    "dagu_init_register",
    "dagu_init_register_table",
    "dagu_init_run_level",
    "dagu_init_run_range",
    "dagu_init_run_all",
)
CMD_REQUIRED = (
    "dagu_cmd_register",
    "dagu_cmd_unregister",
    "dagu_cmd_dispatch",
    "dagu_cmd_emit_help",
    "dagu_cmd_emit_features",
)

# HWMonitor v3's public surface (package/Common/hwmonitor): drivers hold handles and the console,
# the five sysctl OIDs, the HUD and diagd all resolve through these symbols. The archive is
# force-loaded, so an upstream rename would still link and then silently no-op at runtime.
HW_MON_REQUIRED = (
    "hw_mon_register_value",
    "hw_mon_register",
    "hw_mon_register_str",
    "hw_mon_publish_u64",
    "hw_mon_read",
    "hw_mon_list",
    "hw_mon_format_kv",
    "hw_mon_write",
    "hw_mon_set_mask",
    "hw_mon_log_register",
    "hw_mon_log_read",
    "hw_mon_init",
    "hw_mon_handle_command",
    "hw_mon_klog_reader_init",
    "hw_mon_klog_read",
)

# The HWMonitor TUs were compiled with this relaxed set inside dagu-usb.py before the move:
# MMIO reads through volatile pointers, C99 designators in the fixed tables, and the
# kernel record's `-D volatile=__volatile` make the C++20 deprecation warnings noisy.
HWMON_FLAGS = [
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
    "-Wno-deprecated-declarations",
    "-Wno-deprecated-volatile",
    "-Wno-unused-function",
    "-fno-sanitize=signed-integer-overflow",
    "-mgeneral-regs-only",
]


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


def types_h_probe():
    """dagu-qcom.py's `assert_types_h_is_ours`, imported instead of copied.

    The two scripts already share macho_gate; the include-order probe is the other piece
    that must not drift, because what it asserts is positional ("the first `-iquote` root
    is the one `"types.h"` resolves to") and a second, slightly different copy would prove
    the wrong thing. The sibling script has no import-time side effects (main() is guarded),
    and it lives next to this one in both the device checkout and the tree's scripts/.
    """
    path = Path(__file__).resolve().parent / "dagu-qcom.py"
    if not path.is_file():
        raise SystemExit(f"dagu-common: cannot find {path}, which owns assert_types_h_is_ours")
    spec = importlib.util.spec_from_file_location("dagu_qcom_types_probe", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.assert_types_h_is_ours


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--directory", type=Path)
    args = parser.parse_args()

    tree = Path.cwd()
    device_env = os.environ.get("UNIXNU_DEVICE")
    if not device_env:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Common")
    device = Path(device_env).resolve()

    records = {}
    for label, relative in (("C++", CXX_RECORD), ("C", C_RECORD)):
        record_path = tree / relative
        if not record_path.is_file():
            raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
        records[label] = json.loads(record_path.read_text().strip().rstrip(","))

    hwmonitor = device / "package/Common/hwmonitor"
    sources = [device / "package/Common/DebugUtil" / name
               for name in ("DebugUtil.cpp", "DebugTrace.cpp", "DebugConsole.cpp",
                            "DaguCmdRegistry.cpp")]
    sources.append(device / "package/Common/mmio" / "DaguMmio.cpp")
    sources.append(device / "package/Common/init" / "DaguInitTable.cpp")
    # Layer 1 is NOT here: DaguRpmh (package/_Qcom/rpmh), QcomClk (package/_Qcom/clk),
    # QcomTlmm (package/_Qcom/pinctrl), DaguSpmiV5 (package/_Qcom/spmi) and the GENI trio
    # (package/_Qcom/geni) are built into build/dagu-qcom/libDaguQcom.a by
    # scripts/dagu/dagu-qcom.py. They own register blocks, locks and software bitmaps over
    # shared hardware, so exactly one copy of each may exist; keeping them out of this archive
    # is what makes that a boundary instead of a convention. Do not add them back: a second
    # DaguRpmh.o here and in libDaguQcom.a is two owners of the RPMh TCS slots, and
    # dagu-qcom.py fails the build when the two archives define the same strong symbol.
    hwmonitor_sources = [
        hwmonitor / "core" / "HwMonRegistry.cpp",
        hwmonitor / "core" / "KlogRing.cpp",
        hwmonitor / "core" / "HwMonLogHub.cpp",
        hwmonitor / "export" / "HwMonSysctl.cpp",
        hwmonitor / "export" / "HwMonConsole.cpp",
        hwmonitor / "providers" / "HwMonSysProviders.cpp",
        hwmonitor / "hud" / "DaguHud.cpp",
    ]
    sources.extend(hwmonitor_sources)
    # The one C unit: a pure FAT16/FAT32 reader with no IOKit, no MMIO and no file-scope
    # state. It is in Layer 0 because it owns nothing -- the caller hands it a block-read
    # callback -- and every loader that needs firmware off the boot volume uses the same copy.
    fat = device / "package/Common/fs" / "DaguFatFs.c"
    sources.append(fat)
    for source in sources:
        if not source.is_file():
            raise SystemExit(f"common source missing: {source}")

    out = (args.directory or tree / "build/dagu-common").resolve()
    out.mkdir(parents=True, exist_ok=True)
    includes = [
        "-I", str(device / "package"),
        "-I", str(device / "package/Common"),
        "-I", str(device / "package/Common/mmio"),
        "-I", str(device / "package/Common/init"),
    ]
    # Only the FAT unit needs these: the osfmk C record puts libsa on `-I`, and libsa has its
    # own types.h. `-iquote` roots are searched before every `-I` root for a quoted include,
    # so naming the four device roots here keeps `"types.h"` ours wherever the record looks.
    quote_includes = [
        "-iquote", str(device / "package/Common"),
        "-iquote", str(device / "package/Common/mmio"),
        "-iquote", str(device / "package/Common/fs"),
        "-iquote", str(device / "package"),
    ]
    check_types_h = types_h_probe()
    with tempfile.TemporaryDirectory(prefix="dagu-common-probe-") as work:
        check_types_h(records["C"], C_FLAGS + includes + quote_includes, "C", Path(work))

    units = [(source, records["C++"], FLAGS + includes
              + (HWMON_FLAGS if source in hwmonitor_sources else []))
             for source in sources if source is not fat]
    units.append((fat, records["C"], C_FLAGS + includes + quote_includes))

    objects = []
    for source, record, extra in units:
        obj = out / (source.stem + ".o")
        result = run(command_for(record, source, obj, extra),
                     cwd=record["directory"],
                     log_path=out / (source.stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{source.stem} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    archive = out / "libDaguCommon.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(obj) for obj in objects]],
                   check=True)

    # Every object keeps the same promise: no code runs at load time. DaguMmio maps windows on
    # demand, the console and the HWMonitor family are called by their first user, and the archive
    # is force-loaded -- a load-time initializer would run before the registry it publishes can
    # exist, and before the window it needs is mapped. Checked on the objects, before `ar` hides
    # them inside the archive.
    #
    # The gate itself is package/Common/gate/macho_gate.py, the one module every dagu script and
    # check-modules.py share: a section-size read of __mod_init_func (`nm` prints no section
    # names, so a symbol-only check cannot see the slot) plus the two spellings of a static
    # constructor, with `nm -a` because a static initializer is a *local* symbol.
    sys.path.insert(0, str(device / "package/Common/gate"))
    import macho_gate

    for obj in objects:
        try:
            macho_gate.assert_mod_init_slots(obj, 0)
            ctors = macho_gate.global_ctor_symbols(obj)
        except macho_gate.GateError as error:
            raise SystemExit(f"DaguCommon: {error}")
        if ctors:
            raise SystemExit(f"DaguCommon: {obj.name} defines static constructor(s): "
                             + ", ".join(ctors[:8]))

    # The archive is force-loaded, so a caller's `extern "C"` reference to the FAT reader, boot
    # init table, console command registry, or HWMonitor node centre resolves whether or not an
    # upstream rename silently moved an entry point; check all required public exports by name.
    required = (list(FAT_REQUIRED) + list(INIT_REQUIRED) + list(CMD_REQUIRED)
                + list(HW_MON_REQUIRED))
    try:
        macho_gate.assert_required_symbols(archive, required)
    except macho_gate.GateError as error:
        raise SystemExit(f"DaguCommon: {error}")

    print(f"DaguCommon: {archive} ({', '.join(obj.name for obj in objects)}; "
          f"{macho_gate.mod_init_slots(archive)} __mod_init_func slots)")


if __name__ == "__main__":
    main()
