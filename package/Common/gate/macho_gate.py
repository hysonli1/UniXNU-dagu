#!/usr/bin/env python3
"""Host-side Mach-O gates shared by the dagu build scripts and the device check.

Every module in this board makes the same three promises about the objects it hands to
`ld -r`/`ar`, and until now each script re-derived them from `otool -l` and `nm` with its
own copy of the parsing code (scripts/dagu/dagu-media-audio.py,
scripts/dagu/dagu-media-video-service.py, scripts/dagu/dagu-common.py ...). This module is
that code once, so a new module can be gated without a fourth copy:

  * **__mod_init_func slots.** The section table is the only reliable statement about
    `__DATA,__mod_init_func`: `nm` prints no section names for an object, so a stray (or
    missing) initializer slot is invisible to a symbol-only check. One slot is one 8-byte
    function pointer, so the slot count is the section size divided by 8. Modules that
    must not run code before early boot are gated on **0**; a service that registers its
    metaclasses from exactly one slot is gated on **1**.
  * **static constructors.** A C++ TU with a dynamic initializer emits `__GLOBAL__sub_I_*`
    (and its slot in `__mod_init_func`, which the C++ runtime's own initializer array
    fills). A module that promises "no code runs at load time" must define neither.
  * **symbol ownership.** `defined_symbols` / `undefined_symbols` answer "who provides
    this" and "who expects it"; `assert_no_defined_prefix` is the ring fence that keeps a
    module from defining another module's entry points, `assert_required_symbols` is the
    opposite promise (a force-loaded archive really does carry the entry points the
    defconfig says it does), and `strong_defined_symbols` is what the duplicate-definition
    check between force-loaded archives needs.

It is plain Python 3 with no third-party dependency, and it is safe to import: nothing
runs at import time. The CLI is thin on purpose

    python3 package/Common/gate/macho_gate.py --self-test
    python3 package/Common/gate/macho_gate.py --slots build/dagu-video/libDaguVideo.a
    python3 package/Common/gate/macho_gate.py --ctors build/dagu-usb/libDaguUsb.a

--self-test compiles two (three, counting the C++ one) synthetic objects in a temp
directory and proves each gate both accepts a legal target and *fires* on an illegal one;
it cleans the directory up afterwards, links nothing, and therefore never touches the
taskgated/code-signing path.

All tool invocations go through `xcrun`, so the gates work with whatever Xcode is active
and need no PATH setup of their own.
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# One `__mod_init_func` entry is one function pointer: 8 bytes on every arm64e/arm64 Mach-O
# this board produces. ARCHIVE/compat layouts that widen the pointer would have to change
# this constant, which is why it is named rather than inlined.
SLOT_BYTES = 8

MOD_INIT_SECTION = "__mod_init_func"

# Both spellings of "this TU has a dynamic initializer". `__GLOBAL__sub_I_<file>` is what
# clang emits for a C++ TU; `_GLOBAL__I_<symbol>` is the older/global-I form some TUs and
# hand-written kernel code still produce. dagu-common.py gates on the same pair.
CTOR_PREFIXES = ("__GLOBAL__sub_I", "_GLOBAL__I_")

# `nm` type letters that mean "this reference is not resolved by this target". U/u are the
# ordinary undefined symbols, w/v the weak variants (a weak_import shows as `w` in some nm
# modes and `U` in others, so both spellings are excluded either way).
UNDEFINED_TYPES = frozenset({"U", "u", "w", "v"})


class GateError(RuntimeError):
    """A Mach-O promise was broken. Raised with a message that names the file and the fix."""


# --------------------------------------------------------------------------------------
# tool plumbing
# --------------------------------------------------------------------------------------

def _tool(name: str, *args: str) -> subprocess.CompletedProcess:
    """Run one Xcode tool, returning the completed process (stdout+stderr kept separate)."""
    return subprocess.run(["xcrun", name, *[str(a) for a in args]],
                          capture_output=True, text=True)


def _require(target: Path) -> Path:
    path = Path(target)
    if not path.exists():
        raise GateError(f"{path}: no such file; the archive/object was never built")
    return path


def _listing(name: str, *args: str, target: Path) -> str:
    result = _tool(name, *args, str(target))
    if result.returncode:
        raise GateError(f"xcrun {name} {' '.join(args)} {target} failed: "
                        + (result.stderr or result.stdout or "").strip()[-2000:])
    return result.stdout


# --------------------------------------------------------------------------------------
# __mod_init_func
# --------------------------------------------------------------------------------------

def mod_init_bytes(target: Path) -> int:
    """Total size in bytes of every `__mod_init_func` section `otool -l` reports.

    Summing rather than "the last one wins" is deliberate: the same parser is handed single
    objects (one section) and archives (one section per member), and an archive's contract
    is the sum of its members'. Members that carry no section contribute nothing.
    """
    output = _listing("otool", "-l", target=_require(target))
    total, current = 0, None
    for line in output.splitlines():
        fields = line.split()
        if len(fields) != 2:
            continue
        if fields[0] == "sectname":
            current = fields[1]
        elif fields[0] == "size" and current is not None:
            if current == MOD_INIT_SECTION:
                try:
                    total += int(fields[1], 16)
                except ValueError as error:  # pragma: no cover - otool prints hex
                    raise GateError(f"{target}: unparsable __mod_init_func size "
                                    f"{fields[1]!r}") from error
            current = None
    return total


def mod_init_slots(target: Path) -> int:
    """Function-pointer slots in `__mod_init_func`, i.e. "how many initializers run".

    A target without the section answers 0 -- that is the pass condition for the modules
    gated on zero, and it is also why callers must not treat 0 as "otool failed": a failure
    raises GateError from `_listing` instead.
    """
    return mod_init_bytes(target) // SLOT_BYTES


def assert_mod_init_slots(target: Path, expected: int) -> None:
    """Fail loudly unless `target` carries exactly `expected` __mod_init_func slots."""
    actual = mod_init_slots(target)
    if actual != expected:
        raise GateError(
            f"{target.name}: expected exactly {expected} __mod_init_func slot(s) "
            f"({expected * SLOT_BYTES} bytes), found {actual} ({actual * SLOT_BYTES} bytes) "
            f"in {MOD_INIT_SECTION}. Fix the TU's initializers, not this gate.")


# --------------------------------------------------------------------------------------
# static constructors
# --------------------------------------------------------------------------------------

def global_ctor_symbols(target: Path) -> list[str]:
    """Every *defined* `__GLOBAL__sub_I_*` / `_GLOBAL__I_*` symbol in `target`.

    `nm -a` includes local symbols, which is what a TU that hides its initializer behind
    `static` would need; undefined references to somebody else's initializer are filtered
    out because they are an import, not a promise this target broke.
    """
    output = _listing("nm", "-a", target=_require(target))
    found = []
    for line in output.splitlines():
        fields = line.split()
        if len(fields) < 2:
            continue
        symbol = fields[-1]
        if fields[-2] in UNDEFINED_TYPES:
            continue
        if any(prefix in symbol for prefix in CTOR_PREFIXES):
            found.append(symbol)
    return found


def assert_no_ctors(target: Path, reason: str = "") -> None:
    """Fail unless `target` defines no static constructor at all."""
    symbols = global_ctor_symbols(target)
    if symbols:
        detail = f" ({reason})" if reason else ""
        raise GateError(f"{target.name}: defines {len(symbols)} static constructor(s){detail}: "
                        + ", ".join(symbols[:8]))

    slots = mod_init_slots(target)
    if slots:
        detail = f" ({reason})" if reason else ""
        raise GateError(f"{target.name}: carries {slots} __mod_init_func slot(s){detail}; "
                        "a module that must not run at load time has to stay at 0")


# --------------------------------------------------------------------------------------
# symbols
# --------------------------------------------------------------------------------------

def _symbols(target: Path, mode: str) -> list[tuple[str, str]]:
    """(type letter, symbol name) for every line `nm <mode>` reports about `target`."""
    output = _listing("nm", mode, target=_require(target))
    pairs = []
    for line in output.splitlines():
        fields = line.split()
        if len(fields) < 2:
            continue  # blank separator, archive member header (`foo.o:`), stabs
        pairs.append((fields[-2], fields[-1]))
    return pairs


def defined_symbols(target: Path) -> set[str]:
    """External symbols `target` defines.

    Locals are excluded on purpose: a `static` symbol cannot collide at link time, so it is
    not part of any ownership promise. Weak definitions *are* included (they are still
    definitions of that name); use `strong_defined_symbols` when weak-vs-strong matters.
    """
    return {name for type_letter, name in _symbols(target, "-g")
            if type_letter not in UNDEFINED_TYPES}


def weak_defined_symbols(target: Path) -> set[str]:
    """Symbols `target` defines weakly (`nm -m` says `weak external`)."""
    output = _listing("nm", "-m", target=_require(target))
    names = set()
    for line in output.splitlines():
        fields = line.split()
        if len(fields) < 3:
            continue
        flags = " ".join(fields[1:-1])
        if "weak" in flags and "undefined" not in flags:
            names.add(fields[-1])
    return names


def strong_defined_symbols(target: Path) -> set[str]:
    """External, non-weak definitions of `target`.

    This is the set that actually collides when two archives are linked with
    `-Wl,-force_load`: `nm`'s type letters do not distinguish `T` defined normally from
    `T` defined `__attribute__((weak))`, so the weak flag has to come from `nm -m`.
    """
    return defined_symbols(target) - weak_defined_symbols(target)


def undefined_symbols(target: Path) -> set[str]:
    """Symbols `target` imports and does not define (`nm -u`, exactly)."""
    output = _listing("nm", "-u", target=_require(target))
    names = set()
    for line in output.splitlines():
        fields = line.split()
        if not fields:
            continue  # blank separator
        name = fields[-1]
        if name.endswith(":"):
            continue  # archive member header (`libFoo.a(Foo.o):`), not a symbol
        names.add(name)
    return names


def _name_forms(prefix: str) -> tuple[str, ...]:
    """The spellings a symbol may take, given a caller-written prefix.

    Mach-O C symbols carry a leading underscore in `nm` output while callers naturally type
    the C name (`dagu_video_module_init`), so both forms are matched. A prefix that already
    starts with `_` is taken literally and not doubled.
    """
    if prefix.startswith("_"):
        return (prefix,)
    return (prefix, "_" + prefix)


def assert_no_defined_prefix(target: Path, prefix: str, reason: str = "") -> None:
    """Fail if `target` defines any symbol starting with `prefix`.

    C++ mangling is not a problem here: an Itanium name still contains the identifier in
    the clear (`...10dagu_video_module_init`), and callers that need the length-prefixed
    match pass the prefix they want (`10dagu_video`).
    """
    forms = _name_forms(prefix)
    hits = sorted(name for name in defined_symbols(target)
                  if any(name.startswith(form) for form in forms))
    if hits:
        detail = f" ({reason})" if reason else ""
        raise GateError(f"{target.name}: defines {len(hits)} symbol(s) with prefix "
                        f"{prefix!r}{detail}: " + ", ".join(hits[:8]))


def assert_required_symbols(target: Path, required: list[str]) -> None:
    """Fail unless `target` defines every symbol in `required`.

    The archive is force-loaded because nothing in the kernel references its entry points
    directly; if the entry point is not actually there, the link still succeeds and the
    feature silently answers its null weak import at runtime. That is the failure this
    check exists to catch, so it lists every missing symbol at once instead of the first.
    """
    defined = defined_symbols(target)
    missing = [symbol for symbol in required
               if not any(form in defined for form in _name_forms(symbol))]
    if missing:
        raise GateError(f"{target.name}: missing {len(missing)} required symbol(s): "
                        + ", ".join(missing))


def archive_members(archive: Path) -> list[str]:
    """Member object names of a static archive, in `ar t` order.

    `ar rcs` also stores the sorted symbol table as a pseudo-member (`__.SYMDEF SORTED`,
    `__.SYMDEF_64 SORTED ...`). It is not an object, so it is dropped here: every caller
    wants "which objects are in this archive", and a caller that had to remember the
    exception would eventually forget it.
    """
    output = _listing("ar", "t", target=_require(archive))
    return [name for name in (line.strip() for line in output.splitlines())
            if name and not name.startswith("__.SYMDEF")]


# --------------------------------------------------------------------------------------
# self-test
# --------------------------------------------------------------------------------------

# Plain C object: no initializer at all, one exported function and one exported variable.
_PLAIN_C = """
int gate_plain_data = 1;
int gate_plain_fn(void) { return gate_plain_data; }
extern int gate_import_fn(void);
int gate_plain_call(void) { return gate_import_fn(); }
"""

# C `__attribute__((constructor))`: lands directly in __mod_init_func, no __GLOBAL__sub_I.
_CTOR_C = """
__attribute__((constructor)) static void gate_boot(void) { }
int gate_ctor_fn(void) { return 0; }
"""

# C++ global with a user-provided constructor: one slot *and* a __GLOBAL__sub_I_* symbol.
_CTOR_CXX = """
struct GateService {
    GateService() : ready(1) { }
    int ready;
};
GateService gate_service;
int gate_service_fn(void) { return gate_service.ready; }
"""


def _compile(temporary: Path, name: str, source: str) -> Path:
    """Compile one self-test TU for arm64-darwin (host arch fallback), no linking.

    `-c` only: the self-test must never reach the linker, because a linked host binary on
    macOS goes through taskgated and can sit in STAT=U unless it is ad-hoc signed. Nothing
    here needs to run.
    """
    source_path = temporary / (name if Path(name).suffix else name + ".c")
    source_path.write_text(source)
    object_path = temporary / f"{Path(name).stem}.o"
    compiler = "clang++" if source_path.suffix == ".cpp" else "clang"
    argv = ["-O0", "-c", str(source_path), "-o", str(object_path)]
    for target_flags in (["-target", "arm64-apple-darwin"], []):
        result = _tool(compiler, *target_flags, *argv)
        if result.returncode == 0 and object_path.is_file():
            return object_path
    raise GateError(f"self-test: could not compile {name}: "
                    + (result.stderr or result.stdout or "").strip()[-1500:])


def self_test() -> int:
    """Prove the gates both accept legal targets and fire on illegal ones."""
    temporary = Path(tempfile.mkdtemp(prefix="dagu-macho-gate-"))
    checks = 0

    def expect(condition: bool, message: str) -> None:
        nonlocal checks
        checks += 1
        if not condition:
            raise GateError(f"self-test FAILED: {message}")

    def expect_gate(violation, message: str) -> None:
        """Assert that `violation()` raises -- a gate nobody has seen fire is not a gate."""
        nonlocal checks
        checks += 1
        try:
            violation()
        except GateError:
            return
        raise GateError(f"self-test FAILED: the gate did not fire: {message}")

    try:
        plain = _compile(temporary, "plain.c", _PLAIN_C)
        ctor_c = _compile(temporary, "ctor.c", _CTOR_C)
        ctor_cxx = _compile(temporary, "service.cpp", _CTOR_CXX)

        # 1. slot counting: 0, 1 (C constructor), 1 (C++ dynamic initializer).
        expect(mod_init_slots(plain) == 0, f"plain.o reports {mod_init_slots(plain)} slots")
        expect(mod_init_slots(ctor_c) == 1, f"ctor.o reports {mod_init_slots(ctor_c)} slots")
        expect(mod_init_slots(ctor_cxx) == 1,
               f"service.o reports {mod_init_slots(ctor_cxx)} slots")
        expect(mod_init_bytes(ctor_c) == SLOT_BYTES,
               f"ctor.o __mod_init_func is {mod_init_bytes(ctor_c)} bytes")

        # 2. the assertions accept the legal targets...
        assert_mod_init_slots(plain, 0)
        assert_mod_init_slots(ctor_c, 1)
        assert_mod_init_slots(ctor_cxx, 1)
        checks += 3

        # 3. ...and fire on the illegal ones (this is the whole point of the module).
        expect_gate(lambda: assert_mod_init_slots(plain, 1), "plain.o accepted as 1 slot")
        expect_gate(lambda: assert_mod_init_slots(ctor_c, 0), "ctor.o accepted as 0 slots")
        expect_gate(lambda: assert_mod_init_slots(ctor_cxx, 2),
                    "service.o accepted as 2 slots")

        # 4. static constructors: the C++ TU has one, the C TUs do not.
        expect(global_ctor_symbols(plain) == [], "plain.o has a constructor symbol")
        expect(global_ctor_symbols(ctor_c) == [],
               f"ctor.o has {global_ctor_symbols(ctor_c)}")
        expect(any("__GLOBAL__sub_I" in symbol for symbol in global_ctor_symbols(ctor_cxx)),
               f"service.o ctor symbols: {global_ctor_symbols(ctor_cxx)}")
        assert_no_ctors(plain)
        expect_gate(lambda: assert_no_ctors(ctor_c), "ctor.o accepted as ctor-free")
        expect_gate(lambda: assert_no_ctors(ctor_cxx), "service.o accepted as ctor-free")

        # 5. symbol sets and ownership: plain.o defines gate_plain_fn, imports printf.
        expect("_gate_plain_fn" in defined_symbols(plain),
               f"plain.o definitions: {sorted(defined_symbols(plain))}")
        assert_no_defined_prefix(plain, "gate_ctor_fn")
        expect_gate(lambda: assert_no_defined_prefix(ctor_c, "gate_ctor_fn"),
                    "ctor.o defines gate_ctor_fn and the gate stayed quiet")
        expect_gate(lambda: assert_no_defined_prefix(plain, "_gate_plain_fn"),
                    "the leading-underscore spelling of a defined prefix was not caught")
        expect("_gate_import_fn" in undefined_symbols(plain),
               f"plain.o undefined symbols: {sorted(undefined_symbols(plain))}")
        expect("_gate_plain_fn" not in undefined_symbols(plain),
               "a definition was reported as an undefined import")
        checks += 7

        # 6. archives: member list, summed slots, required symbols, duplicate-definition set.
        archive = temporary / "libGateSelfTest.a"
        result = _tool("ar", "rcs", str(archive), str(plain), str(ctor_c))
        expect(result.returncode == 0, f"ar failed: {(result.stderr or '').strip()}")
        expect(archive_members(archive) == ["plain.o", "ctor.o"],
               f"archive members: {archive_members(archive)}")
        expect(mod_init_slots(archive) == 1,
               f"archive reports {mod_init_slots(archive)} slots, expected 1")
        assert_required_symbols(archive, ["gate_plain_fn", "gate_ctor_fn"])
        expect_gate(lambda: assert_required_symbols(archive, ["gate_missing_fn"]),
                    "a missing required symbol was accepted")
        expect_gate(lambda: assert_no_defined_prefix(archive, "gate_plain"),
                    "the archive-level prefix gate stayed quiet")
        expect("_gate_plain_fn" in strong_defined_symbols(archive)
               and "_gate_plain_data" in strong_defined_symbols(archive),
               f"strong definitions: {sorted(strong_defined_symbols(archive))}")
        undefined = undefined_symbols(archive)
        expect("_gate_import_fn" in undefined and "_gate_plain_fn" not in undefined,
               f"archive undefined symbols: {sorted(undefined)}")
        expect(not any(name.endswith(":") for name in undefined),
               f"an archive member header was treated as a symbol: {sorted(undefined)}")
        checks += 7

        print(f"macho_gate self-test: {checks} checks, 0 failed "
              f"(0/1/1 slots, ctor and prefix gates fired, archive gates clean)")
        return 0
    finally:
        shutil.rmtree(temporary, ignore_errors=True)


# --------------------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------------------

def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Host-side Mach-O gates: __mod_init_func slots, static constructors, "
                    "symbol ownership.")
    parser.add_argument("--self-test", action="store_true",
                        help="compile synthetic objects and prove every gate fires")
    parser.add_argument("--slots", type=Path, metavar="OBJ_OR_AR",
                        help="print the __mod_init_func slot count of an object or archive")
    parser.add_argument("--ctors", type=Path, metavar="OBJ_OR_AR",
                        help="list the static constructor symbols of an object or archive")
    parser.add_argument("--members", type=Path, metavar="AR",
                        help="list the member objects of an archive")
    args = parser.parse_args(argv)

    if not any((args.self_test, args.slots, args.ctors, args.members)):
        parser.print_help()
        return 2
    try:
        if args.self_test:
            return self_test()
        if args.slots is not None:
            print(mod_init_slots(args.slots))
        if args.ctors is not None:
            symbols = global_ctor_symbols(args.ctors)
            print("\n".join(symbols) if symbols else "no static constructors")
        if args.members is not None:
            print("\n".join(archive_members(args.members)))
    except GateError as error:
        print(f"macho_gate: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
