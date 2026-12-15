#!/usr/bin/env python3
"""Build the SysHook kernel archive for dagu (package/_SysHook) into build/dagu-syshook/libDaguSysHook.a.

SysHook is the fixed thin hook that replaces the four stacked `dagu-*-mount.patch` XNU patches.  The
kernel side keeps only ~45 lines in `bsd/kern/kern_exec.c` (inside `native_gpu_addon_prepare()`): it
builds a `SysHookKernelOps` table over `native_gpu_addon_mount()`, `vnode_open`/`vn_rdwr`,
`PE_parse_boot_argn` and `printf`, and weak-calls `dagu_syshook_mount_all()`.  Everything else --
which hooks exist, which boot arg gates each one, where the source/target/keeper/probe paths point,
what gets published to HWMonitor -- lives in this archive:

    core/SysHookManifest.h        the no-heap, zero-trust `hooks.manifest` parser (header-only)
    core/SysHookMount.cpp         the mount loop, the `syshook=0` / `syshook-skip=` gates, the
                                  `hook.*` HWMonitor publications and the mount-status table
    core/SysHookConsole.cpp       the `syshook.*` console family
    profiles/SysHookProfile*.cpp  the OS policy tables (sandbox roles, Metal plugin names, and the
                                  builtin six-row mount table that is the safety net when
                                  /private/var/ngpu/hooks.manifest does not exist)

`profiles/SysHookProfileMacos.cpp` is deliberately NOT in SOURCES: it is a skeleton for the macOS
profile and would define a second policy table in an iPadOS image.

Nothing in the kernel refers to these entry points by a strong reference (the hook is a weak import),
so without -force_load the members are never pulled in and every hook silently disappears.  That is
why the board link line has to carry it (CONFIG_XNU_EXTRA_LD_ARCHIVES in configs/dagu_defconfig):

    -Wl,-force_load,<tree>/build/dagu-syshook/libDaguSysHook.a,

and why the gate below checks the six strong symbols by name.

Three hard promises, each a build failure rather than a boot failure:

  * **Zero XNU private headers.**  The include surface is exactly `types.h` and
    `hwmonitor/HWMonitor.h`, both from package/Common.  The archive scripts run with the build tree
    as cwd -- which has no device `package/` directory -- so the checkout is located through
    `--checkout` / `UNIXNU_DEVICE` (or by walking up to the directory that has
    package/_SysHook/SysHook.h).  A `-iquote package/Common` root plus a `-M` dependency probe proves
    `#include "types.h"` resolves to the device one and not to `xnu-work/osfmk/libsa/types.h`; a
    shadowed types.h still compiles, so the dependency list is the only cheap place to catch it.
  * **0 `__mod_init_func` slots and 0 `__GLOBAL__sub_I_*`.**  The archive is force-loaded into the
    kernel before the monitor table and the Data volume exist; a load-time initializer here would run
    before the very thing it publishes to.  Checked on every object before `ar` hides them, and again
    on the packaged archive.
  * **The six exported symbols really are there** (`macho_gate.assert_required_symbols`), and the
    archive really imports `hw_mon_register_value` / `hw_mon_publish_u64` / `hw_mon_publish_i64` --
    without them `hook.count`/`hook.failed`/`hook.<name>.stage` would silently stop updating.

Compile flags, defines and include paths come from one XNU compile record, so the object is compiled
exactly as the kernel would compile it.

Usage (from the device checkout, or from the build tree):

    python3 scripts/dagu/dagu-syshook.py --tree out/dagu/<os>/dagu/tree
    python3 scripts/dagu/dagu-syshook.py                # cwd must be the tree
"""
import argparse
import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

# The four flags the module's contract names, mirroring dagu-epss.py / dagu-common.py: this TU is
# force-loaded into the kernel, so exceptions/RTTI would drag in runtime the kernel does not have.
FLAGS = ["-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguSysHook.a"
OUTPUT_DIR = "build/dagu-syshook"

# The three TUs that make up an iPadOS kernel. SysHookProfileMacos.cpp is intentionally absent (see
# the module docstring): a second profile TU would define a second sandbox/mount policy table.
SOURCES = [
    "core/SysHookMount.cpp",
    "core/SysHookConsole.cpp",
    "profiles/SysHookProfileIpados17.cpp",
]

HEADERS = [
    "SysHook.h",
    "core/SysHookManifest.h",
    "profiles/SysHookProfile.h",
]

# What kern_exec.c, the drivers and the console refer to by name. A missing one means the archive is
# force-loaded and still dead -- the link would not report it, because every import is weak.
REQUIRED = [
    "dagu_syshook_mount_all",
    "dagu_syshook_get_mount_status",
    "dagu_syshook_sandbox_clients",
    "dagu_syshook_gpu_metal_plugin_name",
    "dagu_syshook_gpu_metal_plugin_class",
    "dagu_syshook_handle_command",
]

# The monitor publications the mount loop must import. A build that dropped them still compiles and
# links (the header is only declarations) and silently stops publishing `hook.count` / `hook.failed`
# / `hook.<name>.stage`, which is exactly the failure this gate exists for.
REQUIRED_IMPORTS = ["hw_mon_register_value", "hw_mon_publish_u64", "hw_mon_publish_i64"]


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


def load_module(path, name):
    """Import a sibling gate module without leaving __pycache__ in the checkout being built."""
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)  # neither module has import-time side effects
    return module


def find_checkout(explicit):
    """Locate the device checkout that owns package/_SysHook.

    The archive scripts normally run with the build tree as cwd (build-boot.sh exports
    UNIXNU_DEVICE for that), but `--tree <path>` makes the script usable straight from the device
    repo, where the checkout is the script's own grandparent.  Both are tried, and the answer is
    proven by the presence of package/_SysHook/SysHook.h rather than assumed.
    """
    candidates = []
    if explicit is not None:
        candidates.append(explicit)
    if os.environ.get("UNIXNU_DEVICE"):
        candidates.append(Path(os.environ["UNIXNU_DEVICE"]))
    here = Path(__file__).resolve().parent
    candidates.append(here.parent.parent)  # <checkout>/scripts/dagu -> <checkout>
    candidates.append(Path.cwd())

    seen = set()
    for candidate in candidates:
        resolved = candidate.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)
        if (resolved / "package/_SysHook/SysHook.h").is_file():
            return resolved
    raise SystemExit(
        "cannot locate the device checkout (package/_SysHook/SysHook.h); pass --checkout or set "
        "UNIXNU_DEVICE")


def names_in(listing, wanted):
    """True when `listing` (a set of nm symbol names) carries `wanted` in either underscore form."""
    return wanted in listing or "_" + wanted in listing


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path,
                        help="build tree (default: current directory; needs build/xnu)")
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE, else the script's "
                             "own checkout, else cwd)")
    parser.add_argument("--directory", type=Path, help=f"output directory (default {OUTPUT_DIR})")
    args = parser.parse_args()

    tree = (args.tree or Path.cwd()).resolve()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit(f"not a build tree: {tree} has no build/xnu (pass --tree)")

    device = find_checkout(args.checkout)
    syshook = device / "package" / "_SysHook"
    for name in SOURCES:
        if not (syshook / name).is_file():
            raise SystemExit(f"SysHook source missing: {syshook / name}")
    for name in HEADERS:
        if not (syshook / name).is_file():
            raise SystemExit(f"SysHook header missing: {syshook / name}")
    # The archive publishes through this header and nothing else; a checkout where it moved is a
    # checkout where the hook would register no monitor nodes.
    if not (device / "package/Common/hwmonitor/HWMonitor.h").is_file():
        raise SystemExit("package/Common/hwmonitor/HWMonitor.h missing; the monitor contract is shared")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)

    # `types.h` and `hwmonitor/HWMonitor.h` resolve from package/Common, the module's own headers
    # from package/_SysHook. Those two roots are the whole include surface. `-iquote` is named first
    # so a quoted `"types.h"` from libsa's `-I` root can never win (proved by the -M probe below).
    includes = ["-iquote", str(device / "package/Common"),
                "-I", str(device / "package/Common"),
                "-I", str(syshook)]

    try:
        gate = load_module(device / "package/Common/gate/macho_gate.py", "dagu_syshook_macho_gate")
    except OSError as error:
        raise SystemExit(f"cannot load package/Common/gate/macho_gate.py: {error}") from error

    # The include-order probe is dagu-qcom.py's and must not drift (it asserts a positional fact).
    probe_owner = Path(__file__).resolve().parent / "dagu-qcom.py"
    if not probe_owner.is_file():
        probe_owner = device / "scripts" / "dagu" / "dagu-qcom.py"
    if not probe_owner.is_file():
        raise SystemExit(f"cannot find dagu-qcom.py (owns assert_types_h_is_ours): {probe_owner}")
    types_probe = load_module(probe_owner, "dagu_syshook_types_probe").assert_types_h_is_ours

    import tempfile
    with tempfile.TemporaryDirectory(prefix="dagu-syshook-probe-") as work:
        types_probe(record, includes, "C++", Path(work))

    objects = []
    for name in SOURCES:
        source = syshook / name
        obj = out / (source.stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, source, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (source.stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # ---- gates -----------------------------------------------------------------------------------
    try:
        for obj in objects:
            gate.assert_mod_init_slots(obj, 0)
            gate.assert_no_ctors(obj)

        archive = out / ARCHIVE_NAME
        archive.unlink(missing_ok=True)
        subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects],
                       check=True)

        members = gate.archive_members(archive)
        expected = [source.stem + ".o" for source in (syshook / name for name in SOURCES)]
        if members != expected:
            raise gate.GateError(f"{ARCHIVE_NAME}: unexpected members {members}")

        # The same zero-constructor promise, re-checked on the packaged archive (an archive with a
        # stray member would carry the initializer the per-object gate just rejected).
        gate.assert_mod_init_slots(archive, 0)
        gate.assert_no_ctors(archive)
        gate.assert_required_symbols(archive, REQUIRED)

        undefined = gate.undefined_symbols(archive)
        missing = [name for name in REQUIRED_IMPORTS if not names_in(undefined, name)]
        if missing:
            raise gate.GateError(
                f"{ARCHIVE_NAME} does not import " + ", ".join(missing)
                + "; the hook.count/hook.failed/hook.<name>.stage nodes would never be published")
    except gate.GateError as error:
        raise SystemExit(str(error)) from error

    print(f"DaguSysHook: {archive} ({len(objects)} object(s); 0 __mod_init_func slots, 0 static "
          "constructors; exports dagu_syshook_{mount_all,get_mount_status,sandbox_clients,"
          "gpu_metal_plugin_name,gpu_metal_plugin_class,handle_command}; publishes hook.count / "
          "hook.failed / hook.<name>.{stage,status} through HWMonitor)")
    print(f"DaguSysHook: force-load fragment -> -Wl,-force_load,{archive}, "
          "(register it right after dagu-common.py in board.toml, and as a "
          "CONFIG_XNU_EXTRA_LD_ARCHIVES row in configs/dagu_defconfig)")


if __name__ == "__main__":
    main()
