#!/usr/bin/env python3
"""Host-side gate for the dagu board wiring and the scripts that produce it.

`scripts/unixnu/kernel.py` validates the archives it builds, but three things it cannot see
are exactly the three things that break a boot most quietly:

  1. **`CONFIG_XNU_EXTRA_LD_ARCHIVES`.** kernel.py's archive preflight only inspects keys that
     end in `_ARCHIVE` (singular) whose value ends in `.a` (kernel.py:191-193). The board's
     force-load list is `_ARCHIVES` (plural) holding 18 `-Wl,-force_load,<path>` words inside
     one quoted string, so every path in it is unvalidated: a stale row means `ld` fails late
     (or, worse for a weak-imported module, the feature silently never appears). This script
     checks every path exists, and that no two force-loaded archives define the same strong
     symbol -- `force_load` pulls *every* member in, so a duplicate is a link error at best.
  2. **`board.toml` -> `scripts/dagu/`.** The archives list names board scripts by relative
     path (`dagu/dagu-usb.py`). A rename in one file and not the other only shows up as
     "build script missing" after a full prepare. Here it is a one-second check, plus a syntax
     compile of every board script with the stdlib compiler (in memory: no `__pycache__` in
     the repo).
  3. **The official framework checkout.** `../UniXNU/` must stay clean: the four iron rules in
     AGENTS.md put every device change in this repo. Untracked files are tolerated (feeds and
     build scratch land there), and `drivers/DarwinBoot` is a known local variant; anything
     else that is tracked and modified is a violation. Opt-in with `--check-unixnu-clean`
     because it reports on a *different* repository than the one being checked.

Nothing here builds anything or touches the network. It is safe to run on every commit and it
is step 2 of `scripts/check-device.sh`.

    python3 scripts/dagu/check-modules.py --device .
    python3 scripts/dagu/check-modules.py --device . --tree out/dagu/<profile>/dagu/tree
    python3 scripts/dagu/check-modules.py --device . --check-unixnu-clean
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent          # <device>/scripts/dagu
DEVICE_DEFAULT = SCRIPT_DIR.parent.parent             # <device>

# The one tracked file the official checkout is allowed to carry as a local variant. AGENTS.md
# §0 still forbids *new* changes; this exception predates the gate and lives in the tree the
# board builder expects (`drivers/DarwinBoot` is the fork's own driver directory).
UNIXNU_ALLOWED = {"drivers/DarwinBoot"}

FORCE_LOAD_PREFIX = "-Wl,-force_load,"
ARCHIVES_KEY = "CONFIG_XNU_EXTRA_LD_ARCHIVES"


class Failure(RuntimeError):
    """A check failed. The message is printed verbatim under the section that raised it."""


# --------------------------------------------------------------------------------------
# small helpers
# --------------------------------------------------------------------------------------

def section(title: str) -> None:
    print(f"\n== {title}")


def ok(message: str) -> None:
    print(f"   ok   {message}")


def note(message: str) -> None:
    print(f"   --   {message}")


def fail(message: str) -> None:
    print(f"   FAIL {message}")


def load_gate(device: Path):
    """Import scripts/dagu/macho_gate.py from the device checkout being checked.

    The import happens after `--device` is resolved (not at module import), so the gate that
    runs is the one belonging to the tree under test rather than to whichever checkout this
    script was copied from.
    """
    gate_dir = device / "scripts" / "dagu"
    if not (gate_dir / "macho_gate.py").is_file():
        raise Failure(f"{gate_dir}/macho_gate.py is missing; the device checkout is incomplete")
    if str(gate_dir) not in sys.path:
        sys.path.insert(0, str(gate_dir))
    # A device gate must not leave build droppings in the device repo: importing the module
    # would otherwise drop scripts/dagu/__pycache__/ next to the source.
    sys.dont_write_bytecode = True
    import macho_gate  # noqa: PLC0415 - deliberate late import, see docstring

    return macho_gate


def read_board(device: Path):
    """board.toml as a dict. tomllib is stdlib from 3.11; the fallback is an explicit error."""
    board_path = device / "board.toml"
    if not board_path.is_file():
        raise Failure(f"{board_path} is missing; --device does not look like a board repo")
    try:
        import tomllib
    except ModuleNotFoundError as error:  # pragma: no cover - 3.11+ is a repo requirement
        raise Failure("python3 is older than 3.11, so tomllib is unavailable; "
                      "install/point at 3.11+ (see AGENTS.md)") from error
    with board_path.open("rb") as handle:
        return tomllib.load(handle)


def defconfig_value(device: Path, key: str) -> str | None:
    """The unquoted value of `KEY=...` in configs/dagu_defconfig, ignoring commented rows.

    Comments matter: this file keeps removed knobs as `# CONFIG_...="..."` prose, and those
    rows still contain `-Wl,-force_load,` text. Only an uncommented assignment counts.
    """
    path = device / "configs" / "dagu_defconfig"
    if not path.is_file():
        raise Failure(f"{path} is missing")
    for raw in path.read_text().splitlines():
        line = raw.strip()
        if not line.startswith(f"{key}="):
            continue
        value = line.split("=", 1)[1].strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        return value
    return None


def force_load_paths(value: str, tree: Path | None) -> list[str]:
    """Every `-Wl,-force_load,<path>` word in a defconfig value, `{tree}` substituted."""
    paths = []
    for token in value.split():
        if not token.startswith(FORCE_LOAD_PREFIX):
            continue
        path = token[len(FORCE_LOAD_PREFIX):]
        if tree is not None:
            path = path.replace("{tree}", str(tree))
        paths.append(path)
    return paths


def find_tree(device: Path, os_profile: str, explicit: Path | None) -> tuple[Path | None, str]:
    """(tree root, how it was found). `None` means the archive-existence check cannot run."""
    if explicit is not None:
        tree = explicit if explicit.is_absolute() else (Path.cwd() / explicit)
        tree = tree.resolve()
        if not tree.is_dir():
            raise Failure(f"--tree {tree} is not a directory")
        return tree, "explicit"

    candidate = device / "out" / "dagu" / os_profile / "dagu" / "tree"
    if candidate.is_dir():
        return candidate.resolve(), "auto (out/dagu/<profile>/dagu/tree)"

    matches = sorted(device.glob("out/dagu/*/dagu/tree"))
    directories = [match for match in matches if match.is_dir()]
    if len(directories) == 1:
        return directories[0].resolve(), f"auto ({directories[0].relative_to(device)})"

    return None, "not found"


# --------------------------------------------------------------------------------------
# check a: board.toml -> scripts/dagu
# --------------------------------------------------------------------------------------

def board_script_rows(board: dict) -> list[tuple[str, str]]:
    """(label, script path) for every `dagu/*.py` the board configuration names.

    Both places that can name a board script are read: `[kernel].archives` (the ordered build
    list) and `[kernel.embedded_components]` (the components that are built as a side effect
    of another archive, e.g. GopFramebuffer -> dagu-gop-display.py).
    """
    rows = []
    kernel = board.get("kernel", {})
    for index, entry in enumerate(kernel.get("archives", [])):
        rows.append((f"archives[{index}]", entry))
    for name, entry in (kernel.get("embedded_components") or {}).items():
        rows.append((f"embedded_components.{name}", entry))
    selected = []
    for label, entry in rows:
        parts = str(entry).split()
        if not parts:
            continue
        script = parts[0]
        if script.startswith("dagu/") and script.endswith(".py"):
            selected.append((label, script))
    return selected


def check_board_scripts(device: Path, board: dict) -> list[str]:
    """Check a: every board script referenced by board.toml exists in scripts/dagu/."""
    referenced = board_script_rows(board)
    script_dir = device / "scripts" / "dagu"
    missing = []
    for label, script in referenced:
        path = device / "scripts" / script
        if not path.is_file():
            missing.append(f"{label} names scripts/{script}, which does not exist")
    if missing:
        raise Failure("board.toml names scripts that do not exist:\n      "
                      + "\n      ".join(missing))
    ok(f"board.toml references {len(referenced)} dagu script(s), all present")

    # The inverse drift is not an error (a script can be a helper only), but it is worth
    # naming: it is how a rename leaves a dead file behind.
    named = {device / "scripts" / script for _, script in referenced}
    unused = sorted(path.name for path in script_dir.glob("*.py")
                    if path not in named and path.name != Path(__file__).name)
    if unused:
        note(f"{len(unused)} script(s) under scripts/dagu/ are not named by board.toml "
             f"(helpers or stale): {', '.join(unused[:8])}"
             + (" ..." if len(unused) > 8 else ""))
    return [str(device / "scripts" / script) for _, script in referenced]


# --------------------------------------------------------------------------------------
# check b: every board script compiles
# --------------------------------------------------------------------------------------

def check_script_syntax(device: Path) -> int:
    """Check b: compile every scripts/dagu/**/*.py in memory (never writes __pycache__).

    Recursive on purpose: the hand-run userland/GPU builders live in scripts/dagu/userland/,
    and tests/ carries the host-side suites; a rename that breaks their syntax must fail here
    even though board.toml never names them.
    """
    script_dir = device / "scripts" / "dagu"
    scripts = sorted(path for path in script_dir.rglob("*.py") if "__pycache__" not in path.parts)
    if not scripts:
        raise Failure(f"no python scripts under {script_dir}")
    broken = []
    for path in scripts:
        try:
            compile(path.read_text(), str(path), "exec")
        except SyntaxError as error:
            broken.append(f"{path.name}:{error.lineno}: {error.msg}")
        except (ValueError, OSError) as error:  # NUL bytes, undecodable file, ...
            broken.append(f"{path.name}: {error}")
    if broken:
        raise Failure("scripts/dagu contains files that do not compile:\n      "
                      + "\n      ".join(broken))
    ok(f"{len(scripts)} script(s) under scripts/dagu/ compile (no __pycache__ written)")
    return len(scripts)


# --------------------------------------------------------------------------------------
# check c: force-loaded archives exist and do not collide
# --------------------------------------------------------------------------------------

def check_force_load_archives(device: Path, board: dict, tree: Path, value: str) -> dict:
    """Check c: every `-Wl,-force_load` path exists; no strong symbol is defined twice."""
    gate = load_gate(device)
    resolved = board.get("board", {}).get("os_profile", "")
    paths = force_load_paths(value, tree)
    if not paths:
        raise Failure(f"{ARCHIVES_KEY} in configs/dagu_defconfig has no {FORCE_LOAD_PREFIX} "
                      "entry; the device modules would only be linked when referenced")

    missing = [path for path in paths if not Path(path).is_file()]
    if missing:
        pretty = [str(Path(path).relative_to(tree)) if Path(path).is_relative_to(tree)
                  else path for path in missing]
        raise Failure(
            f"{len(missing)}/{len(paths)} force-loaded archive(s) do not exist under the "
            f"build tree {tree} (profile {resolved!r}):\n      " + "\n      ".join(pretty)
            + "\n      kernel.py's archive preflight never looks at _ARCHIVES, so a missing "
              "row here is only caught by the link")

    # Duplicate strong definitions: -force_load expands every member, so two archives
    # defining the same name is a multiple-definition error at link time.
    owners: dict[str, list[str]] = {}
    for path in paths:
        archive = Path(path)
        for symbol in gate.strong_defined_symbols(archive):
            owners.setdefault(symbol, []).append(archive.name)
    duplicates = {symbol: names for symbol, names in owners.items() if len(names) > 1}
    if duplicates:
        detail = [f"{symbol}: {', '.join(names)}"
                  for symbol, names in sorted(duplicates.items())[:12]]
        raise Failure(f"{len(duplicates)} symbol(s) are strongly defined by more than one "
                      "force-loaded archive (the link would fail with multiple "
                      "definitions):\n      " + "\n      ".join(detail))

    total = sum(1 for symbol in owners)
    ok(f"{len(paths)} force-loaded archive(s) exist under {tree}")
    ok(f"{total} strong symbol(s) across them, {len(duplicates)} duplicate definition(s)")
    return {"count": len(paths), "symbols": total}


# --------------------------------------------------------------------------------------
# check d: the official checkout is clean
# --------------------------------------------------------------------------------------

def check_unixnu_clean(device: Path) -> None:
    """Check d: no tracked file in ../UniXNU/ is modified (untracked scratch is ignored)."""
    framework = (device.parent / "UniXNU").resolve()
    if not (framework / ".git").exists():
        note(f"{framework} is not a git checkout; skipped")
        return
    result = subprocess.run(["git", "-C", str(framework), "status", "--porcelain"],
                            capture_output=True, text=True)
    if result.returncode:
        raise Failure(f"git status failed in {framework}: "
                      + (result.stderr or result.stdout).strip()[-1500:])

    violations, untracked, allowed = [], 0, []
    for line in result.stdout.splitlines():
        if len(line) < 4:
            continue
        code, path = line[:2], line[3:].strip()
        if path in UNIXNU_ALLOWED:
            allowed.append(path)
            continue
        if code == "??":
            untracked += 1
            continue
        violations.append(f"{code} {path}")
    if violations:
        raise Failure(
            f"{len(violations)} tracked file(s) in the official checkout {framework} are "
            "modified (AGENTS.md §0 forbids any change there):\n      "
            + "\n      ".join(violations[:12])
            + ("\n      ..." if len(violations) > 12 else ""))
    ok(f"official checkout {framework.name}/ has no tracked modifications "
       f"({untracked} untracked item(s) ignored"
       + (f", allowed: {', '.join(sorted(allowed))}" if allowed else "") + ")")


# --------------------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------------------

def check_dagu_mk(device: Path, board: dict) -> None:
    """Check dagu.mk explicit includes, package/<layer>/<Mod>/build.mk coverage, embedded_components.

    `package/` is a two-level tree: the only directories directly under it are the three layer
    directories (`core`, `soc`, `drivers`) plus `_NO_USE`; every directory under a layer is a
    module and must carry a build.mk that dagu.mk includes exactly once.
    """
    layers = ("core", "soc", "drivers")
    mk = device / "scripts" / "dagu" / "dagu.mk"
    if not mk.is_file():
        raise Failure(f"{mk} is missing")
    prefix = "include $(DEVICE)/package/"
    included: list[str] = []
    for raw in mk.read_text().splitlines():
        line = raw.strip()
        if line.startswith(prefix) and line.endswith("/build.mk"):
            parts = line.removeprefix(prefix).removesuffix("/build.mk").split("/")
            if len(parts) != 2 or parts[0] not in layers:
                raise Failure(f"{mk}: `{line}` is not package/<layer>/<Mod>/build.mk "
                              f"(layer must be one of {', '.join(layers)})")
            included.append(f"{parts[0]}/{parts[1]}")
    if not included:
        raise Failure(f"{mk} has no `include $(DEVICE)/package/<layer>/<Mod>/build.mk` lines")
    dups = [m for m in included if included.count(m) > 1]
    if dups:
        raise Failure(f"{mk} includes module(s) more than once: {', '.join(sorted(set(dups)))}")
    missing_mk = [m for m in included if not (device / "package" / m / "build.mk").is_file()]
    if missing_mk:
        raise Failure(f"dagu.mk includes missing build.mk for: {', '.join(missing_mk)}")

    # `_NO_USE` is the archive for retired implementations (e.g. the legacy NativeUfs driver);
    # it has no build.mk and must not count as a module directory.
    top_dirs = sorted(p.name for p in (device / "package").iterdir()
                      if p.is_dir() and not p.name.startswith("."))
    stray = [d for d in top_dirs if d not in (*layers, "_NO_USE")]
    if stray:
        raise Failure(f"package/ has dir(s) outside {', '.join((*layers, '_NO_USE'))}: "
                      f"{', '.join(stray)}")
    pkg_dirs: list[str] = []
    for layer in layers:
        layer_dir = device / "package" / layer
        if not layer_dir.is_dir():
            raise Failure(f"package/{layer}/ is missing; package/ is a core/soc/drivers tree")
        pkg_dirs += sorted(f"{layer}/{p.name}" for p in layer_dir.iterdir()
                           if p.is_dir() and not p.name.startswith("."))
    no_mk = [d for d in pkg_dirs if not (device / "package" / d / "build.mk").is_file()]
    if no_mk:
        raise Failure(f"package/<layer>/<Mod>/ dir(s) without build.mk: {', '.join(no_mk)}")
    disabled = [d for d in pkg_dirs if d not in included]
    ok(f"dagu.mk explicitly includes {len(included)}/{len(pkg_dirs)} "
       f"package/<layer>/<Mod>/build.mk module(s)")
    if disabled:
        note(f"disabled (commented out) in dagu.mk: {', '.join(disabled)}")

    archives = board.get("kernel", {}).get("archives", [])
    embedded = board.get("kernel", {}).get("embedded_components", {})
    for comp, row in embedded.items():
        hits = sum(1 for item in archives if item == row)
        if hits != 1:
            raise Failure(f"[kernel.embedded_components].{comp} = {row!r} matched {hits} row(s) in [kernel].archives (expected 1)")
    ok(f"[kernel.embedded_components]: {len(embedded)} value(s), one archive row each")

    ufs_arch = defconfig_value(device, "CONFIG_XNU_NATIVE_UFS_ARCHIVE")
    if ufs_arch:
        patch = device / "patches" / "scripts" / "dagu-ufs-archive-path.patch"
        if not patch.is_file():
            raise Failure(f"CONFIG_XNU_NATIVE_UFS_ARCHIVE is set, but {patch} is missing")
        ok(f"CONFIG_XNU_NATIVE_UFS_ARCHIVE wired with {patch.relative_to(device)}")


def run(args) -> int:
    device = args.device.resolve() if args.device else DEVICE_DEFAULT
    if not (device / "board.toml").is_file():
        raise Failure(f"{device}/board.toml not found; pass --device <board repo>")
    print(f"check-modules: device {device}")

    board = read_board(device)

    section("a. board.toml -> scripts/dagu")
    check_board_scripts(device, board)

    section("b. dagu.mk & package/*/build.mk")
    check_dagu_mk(device, board)

    section("c. board script syntax")
    check_script_syntax(device)

    section("d. force-loaded archives")
    value = defconfig_value(device, ARCHIVES_KEY)
    if value is None:
        raise Failure(f"{ARCHIVES_KEY} is not set in configs/dagu_defconfig")
    os_profile = board.get("board", {}).get("os_profile", "")
    tree, how = find_tree(device, os_profile, args.tree)
    paths = force_load_paths(value, tree)
    if tree is None:
        note(f"build tree not found (looked for out/dagu/{os_profile}/dagu/tree); "
             f"{len(paths)} force-loaded archive(s) not verified -- pass --tree to check")
    else:
        note(f"build tree: {tree} [{how}]")
        check_force_load_archives(device, board, tree, value)

    section("e. official framework checkout")
    if args.check_unixnu_clean:
        check_unixnu_clean(device)
    else:
        note("skipped (pass --check-unixnu-clean to verify ../UniXNU/ has no tracked edits)")

    print("\ncheck-modules: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Validate the dagu board wiring: board.toml script references, board "
                    "script syntax, the defconfig force-load list, and the official "
                    "framework checkout.")
    parser.add_argument("--device", type=Path,
                        help="device repository root (default: this script's repo, "
                             "i.e. the parent of scripts/)")
    parser.add_argument("--tree", type=Path,
                        help="build tree root that {tree} expands to (default: auto-detect "
                             "out/dagu/<os_profile>/dagu/tree)")
    parser.add_argument("--check-unixnu-clean", action="store_true",
                        help="also verify ../UniXNU/ has no tracked modifications")
    try:
        return run(parser.parse_args(argv))
    except Failure as error:
        fail(str(error))
        print("\ncheck-modules: FAIL")
        return 1


if __name__ == "__main__":
    sys.exit(main())
