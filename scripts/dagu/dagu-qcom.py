#!/usr/bin/env python3
"""Build the board's SoC-wide Qcom layer as a first-class bottom library.

Seventeen translation units, one archive, one copy of every shared register authority and
every shared firmware/IPC/SMMU service:

    build/dagu-qcom/DaguRpmh.o          package/_Qcom/rpmh/DaguRpmh.cpp      RPMh / cmd-db / Active TCS
    build/dagu-qcom/DaguSpmiV5.o        package/_Qcom/spmi/DaguSpmiV5.cpp    the shared SPMI v5 arbiter bus
    build/dagu-qcom/QcomClk.o           package/_Qcom/clk/QcomClk.cpp        the GCC vote/window owner
    build/dagu-qcom/QcomTlmm.o          package/_Qcom/pinctrl/QcomTlmm.cpp   the TLMM pad owner
    build/dagu-qcom/QcomGeniI2cBus.o    package/_Qcom/geni/QcomGeniI2cBus.cpp the I2C transaction layer
    build/dagu-qcom/QcomGeniSe.o        package/_Qcom/geni/QcomGeniSe.c      the GENI serial-engine core
    build/dagu-qcom/QcomGeniI2c.o       package/_Qcom/geni/QcomGeniI2c.c     the GENI I2C protocol core
    build/dagu-qcom/QcomGeniSpi.o       package/_Qcom/geni/QcomGeniSpi.c     the GENI SPI master
    build/dagu-qcom/QcomScm.o           package/_Qcom/scm/QcomScm.cpp        the one serialised `smc #0` window + PAS calls
    build/dagu-qcom/QcomPas.o           package/_Qcom/scm/QcomPas.cpp        the parameterised PAS/PIL loader
    build/dagu-qcom/QcomMdt.o           package/_Qcom/scm/QcomMdt.c          the ELF phdr/metadata reader
    build/dagu-qcom/QcomSmem.o          package/_Qcom/ipc/QcomSmem.c         the shared-memory partition walk
    build/dagu-qcom/QcomSmp2p.o         package/_Qcom/ipc/QcomSmp2p.c        the SMP2P mailbox pair
    build/dagu-qcom/QcomGlink.o         package/_Qcom/ipc/QcomGlink.c        the GLINK FIFO/channel layer
    build/dagu-qcom/QcomQmp.o           package/_Qcom/ipc/QcomQmp.c          the QMP mailbox/queue
    build/dagu-qcom/IoSmmuPgtable.o     package/_Qcom/smmu/IoSmmuPgtable.cpp ARMv8 4K LPAE stage-1 page-table engine & auditor
    build/dagu-qcom/QcomAppsSmmu.o      package/_Qcom/smmu/QcomAppsSmmu.cpp  single-authority SM8250 Apps SMMU (0x15000000) controller
    build/dagu-qcom/libDaguQcom.a       (ar rcs over all seventeen)

The last seven arrived with Wave 2 and belong here for the same reason the register owners
do.  QcomScm serialises every SIP/PAS caller in the kernel behind one lock and one
`smc #0` window -- two copies would mean two locks, which is the exact failure the unit was
written to end (A650Zap.cpp, Iris2Pas.cpp and the ADSP loader used to interleave).  QcomPas
is the single loader those three now call.  QcomSmem, QcomSmp2p, QcomGlink and QcomQmp each
own a shared descriptor/TOC/mailbox region in the SMEM and IPC RAM windows, so a second
copy would be a second view of one FIFO pair.  QcomMdt is pure (no state at all) but is the
parser the other three call, so it ships with them.  QcomScm/QcomPas are C++, the other five
are plain C11 with `extern "C"` entry points, which is why both records below are probed.

Why a separate archive instead of more members in libDaguCommon.a
----------------------------------------------------------------
`libDaguCommon.a` is *Layer 0*: the logger (DebugUtil/DebugTrace/DebugConsole), the MMIO window
authority (DaguMmio) and the monitor family.  It has no hardware engine in it, and every
module in the tree links it.  The seventeen TUs here are *Layer 1*: each one owns a register block
or an engine -- the RPMh cmd-db and the leased Active TCS slots, the SPMI arbiter, the GCC vote
register, the TLMM pad table, and the three GENI blocks.  They are exactly the files that must
exist once per kernel, because each holds a lock or a software bitmap over shared hardware.
Mixing them into the logger archive made the layer boundary invisible: a new console TU and a
new shared-bus TU arrived through the same script and the same force-load row, so nothing
stopped a consumer from compiling its own copy of QcomClk.cpp and producing two owners of
0x52008.

The split is now the archive boundary.  Both archives are force-loaded by configs/dagu_defconfig
CONFIG_XNU_EXTRA_LD_ARCHIVES, and this script refuses to build if any strong symbol it defines
is also defined by libDaguCommon.a -- the "two copies of one authority" failure caught at build
time instead of at link time (or, for a weak import, at runtime).

The kernel compile records are the same ones every component uses
---------------------------------------------------------------
C++ TUs compile with the iokit record (IOPlatformExpert.cpo.json), the eight `.c` TUs with the
osfmk C record (startup.o.json), so `-mkernel`, `-nostdlibinc`, the sanitizer set, the defines
and the arch match the kernel build byte for byte.  DEFINES AND INCLUDES are the record's; the
only thing this script adds is the device include roots below.

`-iquote`, not `-I`, on purpose
-------------------------------
The records put the XNU header roots on `-I` (`.`, `EXPORT_HDRS/{iokit,osfmk,bsd,...}`), and the
osfmk C record additionally puts `.cache/xnu-work/osfmk/libsa` on `-I` -- a directory that
carries its own `types.h`.  Every Layer 1 header includes `"types.h"` and means *ours*
(`package/Common/types.h`), not `bsd/sys/types.h` and not libsa's: a quoted include searches
`-iquote` roots before `-I` roots, so naming the device roots that way makes `"types.h"` resolve to
the right file no matter where the record puts its own.  This is not theoretical -- with plain
`-I` the GENI C units get libsa's types -- so `assert_types_h_is_ours()` runs the record's real
command line over a one-line probe and fails unless the dependency list says the winning header
is ours.

The gate at the end
-------------------
Every object is checked through package/Common/gate/macho_gate.py, not through a fourth private
copy of the nm/otool parsing: **0** `__mod_init_func` slots and **no** `__GLOBAL__sub_I_*`
(local symbol, hence `nm -a`).  These seventeen TUs are called from probe threads that run before
IOKit exists, so a load-time initializer is a boot-order bug, not a style issue.  The archive is
then checked for the entry points the rest of the tree links by name, so an upstream rename
fails here instead of at the kernel link.

Nothing is merged into another archive: configs/dagu_defconfig force-loads this one directly.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

C_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"
CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

# Layer 1, C++ half: the register authorities (RPMh, SPMI, GCC, TLMM) plus the GENI transaction
# layer, which is C++ because it deliberately reuses the C protocol cores through their headers,
# and the SCM/PAS pair (SCM keeps the one `smc #0` lock as a class-free C++ TU over the ops table).
CXX_SOURCES = (
    "rpmh/DaguRpmh.cpp",
    "spmi/DaguSpmiV5.cpp",
    "clk/QcomClk.cpp",
    "pinctrl/QcomTlmm.cpp",
    "geni/QcomGeniI2cBus.cpp",
    "scm/QcomScm.cpp",
    "scm/QcomPas.cpp",
    "smmu/IoSmmuPgtable.cpp",
    "smmu/QcomAppsSmmu.cpp",
)

# Layer 1, C half: the GENI serial-engine core and the two protocol cores, the MDT header reader
# and the four IPC units (SMEM, SMP2P, GLINK, QMP). They are plain C11 with extern "C" entry
# points because the kernel C++ and a host test both compile them.
C_SOURCES = (
    "geni/QcomGeniSe.c",
    "geni/QcomGeniI2c.c",
    "geni/QcomGeniSpi.c",
    "scm/QcomMdt.c",
    "ipc/QcomSmem.c",
    "ipc/QcomSmp2p.c",
    "ipc/QcomGlink.c",
    "ipc/QcomQmp.c",
)

CXX_FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-fno-exceptions", "-fno-rtti"]
C_FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]

# The entry points the rest of the tree links by name. A rename upstream has to fail here, not at
# the kernel link: the archive is force-loaded, so a missing entry point would otherwise link and
# only misbehave at runtime. C++ names are matched as substrings -- an Itanium mangling keeps the
# identifier in the clear (`__Z15qcomTlmmConfigjjjjjb`), and every C surface here is extern "C".
REQUIRED = (
    "daguSpmiV5SharedBus",
    "daguSpmiV5SharedFindApid",
    "qcomGccVoteSet",
    "qcomGccWindow",
    "qcomTlmmConfig",
    "qcomTlmmSetOut",
    "qcom_geni_se_io_init",
    "qcom_geni_i2c_prepare",
    "qcom_geni_spi_init",
    "qcom_i2c_bus_xfer",
    "qcom_i2c_bus_init",
    # Wave 2: SCM/PAS/MDT (package/_Qcom/scm) and the IPC quartet (package/_Qcom/ipc).
    # The exact spellings are the C ABI in those headers -- e.g. there is no
    # qcom_smp2p_init() and no qcom_qmp_open(), the entry points are qcom_smp2p_init_out()
    # and qcom_qmp_init() -- so a rename now fails here instead of at the kernel link.
    "qcomScmCall",
    "qcomScmPasIsSupported",
    "qcomScmPasInitImage",
    "qcomPasLoad",
    "qcomPasShutdown",
    "qcom_mdt_parse",
    "qcom_mdt_parse_buffer",
    "qcom_smem_partition",
    "qcom_smp2p_init_out",
    "qcom_glink_init",
    "qcom_qmp_init",
)

# The RPMh module lives in namespace dagu_qcom, so the namespace itself is part of the promise:
# "one RPMh in the kernel" means exactly one definition of these names in that namespace.
RPMH_REQUIRED = ("dagu_qcom", "ParseCmdDbEntry", "SendActive", "VoteArcLevel")

# Wave 3 W3-1 + W3-2: ARMv8 4K LPAE stage-1 page-table engine/auditor + single-authority Apps SMMU.
SMMU_REQUIRED = (
    "IoSmmuPgtable",
    "IoSmmuAudit",
    "IoSmmuStatusName",
    "QcomAppsSmmu",
    "AttachBypass",
    "DetachBypass",
    "CreateTranslateDomain",
    "DestroyTranslateDomain",
    "InvalidateDomainTlb",
    "InvalidateDomainIova",
    "ReadFaultDiag",
    "ClearFault",
    "GetGeometry",
    "ReadSnapshot",
    "ReadReg32",
    "QcomSmmuStatusName",
)


def command_for(record, source, destination, extra):
    """The record's compile line, retargeted at one of our sources."""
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


def assert_types_h_is_ours(record, extra, label, work):
    """Prove `#include "types.h"` resolves to package/Common/types.h, not an XNU one.

    Run, not reasoned about: the record's real command line (`-I` roots, defines, arch) over a
    one-line probe, with `-M`, and the dependency list is the answer.  A shadowed types.h is not
    a build error -- it compiles, and every UINT32 in the archive quietly becomes libsa's -- so
    the only cheap moment to catch it is here.
    """
    probe = work / ("types_probe.cpp" if label == "C++" else "types_probe.c")
    probe.write_text('#include "types.h"\n\nint dagu_qcom_types_probe = 1;\n')
    dependencies = work / "types_probe.d"
    result = run(command_for(record, probe, work / "types_probe.o",
                             list(extra) + ["-M", "-MF", str(dependencies)]),
                 cwd=record["directory"], log_path=work / "types_probe.log")
    if result.returncode:
        raise SystemExit(f"DaguQcom: cannot probe types.h in the {label} record:\n"
                         + (result.stderr or result.stdout or "")[-2000:])
    paths = dependencies.read_text().replace("\\\n", " ").split()
    candidates = [path for path in paths if path.endswith("types.h")]
    expected = Path(extra[extra.index("-iquote") + 1]) / "types.h"
    if not candidates or Path(candidates[0]) != expected:
        raise SystemExit(f"DaguQcom: the {label} record resolves \"types.h\" to "
                         + (candidates[0] if candidates else "<nothing>")
                         + f", not {expected}; the include order in this script is wrong")


def run(command, cwd, log_path):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def listing(*args):
    return subprocess.run(["xcrun", *args], capture_output=True, text=True, check=True).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path,
                        help="output directory (default: build/dagu-qcom)")
    args = parser.parse_args()

    tree = Path.cwd()
    device_env = os.environ.get("UNIXNU_DEVICE")
    if not device_env:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/_Qcom")
    device = Path(device_env).resolve()

    out = (args.directory or tree / "build/dagu-qcom").resolve()
    out.mkdir(parents=True, exist_ok=True)

    # -iquote, so this list is consulted before the record's -I roots: see the module docstring.
    includes = [
        "-iquote", str(device / "package/Common"),
        "-iquote", str(device / "package/Common/mmio"),
        "-iquote", str(device / "package/Common/fs"),
        "-iquote", str(device / "package/_Qcom"),
        "-iquote", str(device / "package/_Qcom/scm"),
        "-iquote", str(device / "package/_Qcom/ipc"),
        "-iquote", str(device / "package/_Qcom/smmu"),
        "-iquote", str(device / "package"),
    ]

    records = {}
    for label, relative, flags in (("C++", CXX_RECORD, CXX_FLAGS),
                                   ("C", C_RECORD, C_FLAGS)):
        path = tree / relative
        if not path.is_file():
            raise SystemExit(f"compile record missing: {path} (build the kernel once)")
        records[label] = json.loads(path.read_text().strip().rstrip(","))
        with tempfile.TemporaryDirectory(prefix="dagu-qcom-probe-") as work:
            assert_types_h_is_ours(records[label], flags + includes, label, Path(work))

    qcom = device / "package/_Qcom"
    plan = [(CXX_SOURCES, qcom, records["C++"], CXX_FLAGS),
            (C_SOURCES, qcom, records["C"], C_FLAGS)]
    for sources, root, _record, _flags in plan:
        for name in sources:
            if not (root / name).is_file():
                raise SystemExit(f"DaguQcom: source missing: {root / name}")

    objects = []
    for sources, root, record, flags in plan:
        for name in sources:
            source = root / name
            obj = out / (source.stem + ".o")
            result = run(command_for(record, source, obj, flags + includes),
                         cwd=record["directory"],
                         log_path=out / (source.stem + "-compile.log"))
            if result.returncode:
                raise SystemExit(f"DaguQcom: {name} compile failed:\n"
                                 + (result.stdout or "")[-4000:] + (result.stderr or "")[-4000:])
            objects.append(obj)

    archive = out / "libDaguQcom.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(obj) for obj in objects]],
                   check=True)

    # One gate module for every module in the tree: package/Common/gate/macho_gate.py. Imported
    # from the device checkout being built, after --directory is resolved, so the gate that runs
    # belongs to this tree and not to whichever checkout happens to be first on sys.path.
    sys.path.insert(0, str(device / "package/Common/gate"))
    import macho_gate

    for obj in objects:
        try:
            macho_gate.assert_mod_init_slots(obj, 0)
            ctors = macho_gate.global_ctor_symbols(obj)
        except macho_gate.GateError as error:
            raise SystemExit(f"DaguQcom: {error}")
        if ctors:
            raise SystemExit(f"DaguQcom: {obj.name} defines static constructor(s): "
                             + ", ".join(ctors[:8]))

    symbols = listing("nm", "-g", str(archive))
    missing = [name for name in REQUIRED + RPMH_REQUIRED + SMMU_REQUIRED if name not in symbols]
    if missing:
        raise SystemExit(f"DaguQcom: {archive} is missing " + ", ".join(missing))

    # The two force-loaded bottom libraries must partition the shared layer, not overlap it: a
    # strong symbol defined on both sides is two owners of whatever that symbol guards (two GCC
    # vote locks, two TLMM pad tables, two RPMh slot bitmaps). `-force_load` pulls in every
    # member, so ld would stop at the duplicate -- but only after the archive was built.
    common_archive = tree / "build/dagu-common/libDaguCommon.a"
    if common_archive.is_file():
        overlap = sorted(macho_gate.strong_defined_symbols(archive)
                         & macho_gate.strong_defined_symbols(common_archive))
        if overlap:
            raise SystemExit(f"DaguQcom: {len(overlap)} strong symbol(s) defined by both "
                             f"libDaguQcom.a and libDaguCommon.a: " + ", ".join(overlap[:8]))
    else:
        print(f"DaguQcom: {common_archive} not built yet; the overlap check needs "
              "dagu-common.py to run first (board.toml orders it)")

    print(f"DaguQcom: {archive} ({', '.join(obj.name for obj in objects)}; "
          f"{macho_gate.mod_init_slots(archive)} __mod_init_func slots)")


if __name__ == "__main__":
    main()
