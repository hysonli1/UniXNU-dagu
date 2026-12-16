#!/usr/bin/env python3
"""Thin compiler, generator, and Mach-O gate helper invoked by scripts/dagu/dagu.mk.

Keeps GNU Make focused on module lists, dependencies, and incremental rebuilds while Python handles:
  - XNU compile-record (.cpo.json / startup.o.json) command rewriting & clang invocation (+ .d deps)
  - objcopy staging (.late.o) / mod_init stripping & per-object slot/ctor gating
  - firmware C-array & ABI .set alias generation (Bluetooth, Adreno650)
  - archive packing + 4 core gates via scripts/dagu/macho_gate.py
  - idempotent application of device patches/scripts/*.patch to the assembled build tree
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
C_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"
DEFAULT_FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fno-exceptions", "-fno-rtti"]
DEFAULT_C_FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]
CXX_ONLY_PREFIXES = ("-fno-exceptions", "-fno-rtti", "-std=gnu++", "-std=c++", "-stdlib=")

BT_TLV_NAME, BT_TLV_BYTES, BT_TLV_SHA = (
    "htbtfw20.tlv", 188628, "37293f3583b9ebbbb6e7b5db7f3c8265bf732e4d56e10901a3ea5d93b6cb8968"
)
BT_NVM_NAME, BT_NVM_BYTES, BT_NVM_SHA = (
    "htnv20.bin", 5733, "7357f445b61276093820c8ec4a53e4988be286bbbc728b3e3527c5f146cfc182"
)
A650_GMU_NAME, A650_GMU_BYTES, A650_GMU_SHA = (
    "a650_gmu.bin", 41548, "df79fa8482fcc7587bb239b9c9e2b24bce4729893b990fe3f82b30da8175b01c"
)


def die(msg: str) -> None:
    raise SystemExit(f"dagu-cc: {msg}")


def device_root(explicit: Path | None = None) -> Path:
    if explicit:
        return explicit.resolve()
    env = os.environ.get("UNIXNU_DEVICE")
    if env:
        return Path(env).resolve()
    return Path(__file__).resolve().parents[2]


def load_macho_gate(device: Path):
    # The gate lives next to this script (scripts/dagu/macho_gate.py), independent of the device
    # checkout, so device-tree restructuring can never orphan it.
    gate_path = Path(__file__).resolve().parent / "macho_gate.py"
    if not gate_path.is_file():
        die(f"macho_gate.py missing: {gate_path}")
    spec = importlib.util.spec_from_file_location("dagu_macho_gate", gate_path)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def load_record(tree: Path, kind: str) -> dict:
    rel = CXX_RECORD if kind == "cxx" else C_RECORD
    path = tree / rel
    if not path.is_file():
        die(f"XNU compile record missing: {path} (run kernel bootstrap pass first)")
    return json.loads(path.read_text().strip().rstrip(","))


def command_for(record: dict, source: Path, dest: Path, extra: list[str],
                *, depfile: Path | None = None, dep_target: str | None = None,
                is_c: bool = False) -> list[str]:
    values = record["arguments"]
    cmd: list[str] = []
    i = 0
    while i < len(values):
        val = values[i]
        if val == record["file"]:
            cmd.append(str(source))
        elif val == "-o":
            cmd += ["-o", str(dest)]
            i += 1
        elif val in ("-MF", "-MJ"):
            i += 1
        elif val == "-Xclang" and i + 1 < len(values) and values[i + 1].startswith("-W"):
            i += 1
        elif val in ("-MD", "-MP") or val.startswith("-W"):
            pass
        else:
            cmd.append(val)
        i += 1
    filtered_extra = [f for f in extra if not (is_c and f.startswith(CXX_ONLY_PREFIXES))]
    cmd.extend(filtered_extra)
    if depfile is not None:
        cmd += ["-MMD", "-MP", "-MF", str(depfile)]
        if dep_target:
            cmd += ["-MT", dep_target]
    return cmd


def find_objcopy() -> str:
    for candidate in (
        os.environ.get("LLVM_OBJCOPY"),
        shutil.which("llvm-objcopy"),
        "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
        "/usr/local/opt/llvm/bin/llvm-objcopy",
    ):
        if candidate and Path(candidate).is_file():
            return candidate
    res = subprocess.run(["xcrun", "-f", "llvm-objcopy"], capture_output=True, text=True)
    if res.returncode == 0 and res.stdout.strip():
        return res.stdout.strip()
    die("llvm-objcopy not found (install Homebrew llvm or set LLVM_OBJCOPY)")


def section_bytes(obj: Path, seg: str, sect: str) -> bytes:
    out = subprocess.check_output(
        ["xcrun", "otool", "-s", seg, sect, str(obj)], text=True
    )
    buf = bytearray()
    for line in out.splitlines():
        if "\t" not in line:
            continue
        hex_part = line.split("\t", 1)[1].strip()
        for tok in hex_part.split():
            if len(tok) == 2:
                buf.append(int(tok, 16))
            elif len(tok) == 8:
                buf.extend(int(tok, 16).to_bytes(4, "little"))
    return bytes(buf)


def run_checked(cmd: list[str], cwd: str | Path | None = None, label: str = "") -> None:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        tail = ((res.stdout or "") + "\n" + (res.stderr or "")).strip()[-4000:]
        die(f"{label or cmd[0]} failed (exit {res.returncode}):\n{tail}")


def normalize_depfile(depfile: Path, compile_cwd: Path, target: str) -> None:
    if not depfile.is_file():
        return
    raw = depfile.read_text().replace("\\\n", " ")
    if ":" not in raw:
        return
    _, rhs = raw.split(":", 1)
    # Only take the first rule's prerequisites (before -MP phony lines)
    deps_line = rhs.splitlines()[0] if rhs else ""
    abs_deps: list[str] = []
    seen: set[str] = set()
    for tok in deps_line.split():
        p = Path(tok)
        if not p.is_absolute():
            p = (compile_cwd / p).resolve()
        s = str(p)
        if s not in seen and p.is_file():
            seen.add(s)
            abs_deps.append(s)
    lines = [f"{target}: " + " ".join(abs_deps)]
    lines += [f"{d}:" for d in abs_deps]
    depfile.write_text("\n".join(lines) + "\n")


def cmd_cc(args: argparse.Namespace) -> None:
    device = device_root(args.device)
    gate = load_macho_gate(device)
    src = Path(args.src).resolve()
    out = Path(args.out).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    is_c = args.record == "c" or (args.record == "auto" and src.suffix == ".c")
    record = load_record(Path(args.tree).resolve(), "c" if is_c else "cxx")

    extra: list[str] = []
    if not args.no_default_flags:
        extra += DEFAULT_C_FLAGS if is_c else DEFAULT_FLAGS
    extra += args.flag or []
    for d in args.define or []:
        extra.append(f"-D{d}" if not d.startswith("-D") else d)
    for q in args.iquote or []:
        extra += ["-iquote", q]
    for inc in args.inc or []:
        extra += ["-I", inc]

    depfile = Path(args.dep).resolve() if args.dep else None
    compile_target = out
    plain_tmp: Path | None = None
    if args.stage_globalize:
        plain_tmp = out.with_name(out.name.replace(".late.o", ".plain.o"))
        if plain_tmp == out:
            plain_tmp = out.with_suffix(".plain.o")
        compile_target = plain_tmp

    cmd = command_for(
        record, src, compile_target, extra,
        depfile=depfile, dep_target=args.dep_target or str(out), is_c=is_c,
    )
    run_checked(cmd, cwd=record["directory"], label=src.name)
    if depfile is not None:
        normalize_depfile(depfile, Path(record["directory"]), args.dep_target or str(out))

    try:
        if args.stage_globalize:
            assert plain_tmp is not None
            # Before objcopy --globalize-symbol, __GLOBAL__sub_I_* has local ('t') linkage.
            if args.stage_globalize not in gate.global_ctor_symbols(plain_tmp) and \
               f"_{args.stage_globalize}" not in gate.global_ctor_symbols(plain_tmp):
                die(f"{plain_tmp.name}: missing local initializer {args.stage_globalize}")
            objcopy = find_objcopy()
            run_checked(
                [objcopy, "--remove-section=__DATA,__mod_init_func",
                 f"--globalize-symbol={args.stage_globalize}", str(plain_tmp), str(out)],
                label=f"stage {src.name}",
            )
            if args.stage_check_text:
                if section_bytes(plain_tmp, "__TEXT", "__text") != section_bytes(out, "__TEXT", "__text"):
                    die(f"{out.name}: __TEXT,__text changed across llvm-objcopy staging")
            gate.assert_mod_init_slots(out, 0)
            gate.assert_required_symbols(out, [args.stage_globalize])
        elif args.strip_mod_init:
            objcopy = find_objcopy()
            tmp = out.with_suffix(".strip.o")
            run_checked(
                [objcopy, "--remove-section=__DATA,__mod_init_func", str(out), str(tmp)],
                label=f"strip {src.name}",
            )
            tmp.replace(out)
            gate.assert_mod_init_slots(out, 0)
        elif args.allow_slots >= 0:
            gate.assert_mod_init_slots(out, args.allow_slots)
            if args.allow_slots == 0:
                gate.assert_no_ctors(out)
            elif args.initializer:
                ctors = gate.global_ctor_symbols(out)
                if args.initializer not in ctors and f"_{args.initializer}" not in ctors:
                    die(f"{out.name}: missing expected initializer {args.initializer} (got {ctors})")
    except gate.GateError as exc:
        out.unlink(missing_ok=True)
        die(str(exc))


def cmd_probe_types(args: argparse.Namespace) -> None:
    tree = Path(args.tree).resolve()
    iquote = Path(args.iquote).resolve()
    expected = (iquote / "types.h").resolve()
    if not expected.is_file():
        die(f"types.h missing: {expected}")
    with tempfile.TemporaryDirectory(prefix="dagu-types-probe.") as td:
        work = Path(td)
        for kind in args.kinds.split(","):
            kind = kind.strip()
            if not kind:
                continue
            record = load_record(tree, kind)
            probe = work / ("probe.c" if kind == "c" else "probe.cpp")
            probe.write_text('#include "types.h"\nint dagu_types_probe = 1;\n')
            dep = work / f"probe-{kind}.d"
            cmd = command_for(
                record, probe, work / f"probe-{kind}.o",
                ["-iquote", str(iquote), "-M", "-MF", str(dep)],
                is_c=(kind == "c"),
            )
            run_checked(cmd, cwd=record["directory"], label=f"types.h probe ({kind})")
            tokens = dep.read_text().replace("\\\n", " ").split()
            hits = [Path(t).resolve() for t in tokens if t.endswith("types.h")]
            if not hits or hits[0] != expected:
                die(f"types.h probe ({kind}): resolved {hits or 'none'}, expected {expected}")
    if args.out:
        stamp = Path(args.out)
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text("ok\n")


def format_c_array(decl: str, data: bytes, suffix: str = "") -> list[str]:
    lines = [f"{decl} = {{"]
    for i in range(0, len(data), 12):
        lines.append("\t" + " ".join(f"0x{b:02x}{suffix}," for b in data[i:i + 12]))
    lines.append("};")
    return lines


def cmd_gen_bt_fw(args: argparse.Namespace) -> None:
    device = device_root(args.device)
    fw_dir = device / "package/drivers/Bluetooth/firmware"
    tlv_p, nvm_p = fw_dir / BT_TLV_NAME, fw_dir / BT_NVM_NAME
    found = int(tlv_p.is_file()) + int(nvm_p.is_file())
    if found == 1:
        die(f"{fw_dir}: only one of {BT_TLV_NAME}/{BT_NVM_NAME} present; provide both or neither")
    body = ['/* Generated by scripts/dagu/dagu-cc.py. Do not edit. */', '#include "types.h"', ""]
    if found == 2:
        for path, nbytes, sha, first, sym in (
            (tlv_p, BT_TLV_BYTES, BT_TLV_SHA, 0x01, "dagu_bt_tlv_firmware"),
            (nvm_p, BT_NVM_BYTES, BT_NVM_SHA, 0x02, "dagu_bt_nvm_firmware"),
        ):
            blob = path.read_bytes()
            if len(blob) != nbytes:
                die(f"{path.name}: {len(blob)} bytes != pinned {nbytes}")
            digest = hashlib.sha256(blob).hexdigest()
            if digest != sha:
                die(f"{path.name}: sha256 {digest} != pinned {sha}")
            if blob[0] != first:
                die(f"{path.name}: first byte 0x{blob[0]:02x} != 0x{first:02x}")
            body += format_c_array(f"extern const UINT8 {sym}[]", blob, "u")
            body += [
                f"extern const UINT32 {sym}_bytes = {len(blob)}u;",
                f'extern const CHAR8 *const {sym}_sha = "{sha}";',
                "",
            ]
        body.append("extern const UINT32 dagu_bt_firmware_present = 1u;")
    else:
        for sym in ("dagu_bt_tlv_firmware", "dagu_bt_nvm_firmware"):
            body += [
                f"extern const UINT8 {sym}[] = {{ 0x00u }};",
                f"extern const UINT32 {sym}_bytes = 0u;",
                f'extern const CHAR8 *const {sym}_sha = "";',
                "",
            ]
        body.append("extern const UINT32 dagu_bt_firmware_present = 0u;")
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    text = "\n".join(body) + "\n"
    if not out.is_file() or out.read_text() != text:
        out.write_text(text)


def cmd_gen_a650_fw(args: argparse.Namespace) -> None:
    device = device_root(args.device)
    fw_dir = device / "package/drivers/Adreno650/firmware"
    gmu_p, sqe_p, zap_p = fw_dir / A650_GMU_NAME, fw_dir / "a650_sqe.fw", fw_dir / "a650_zap.elf"
    for p in (gmu_p, sqe_p, zap_p):
        if not p.is_file():
            die(f"Adreno650 firmware missing: {p}")
    gmu_blob = gmu_p.read_bytes()
    if len(gmu_blob) != A650_GMU_BYTES:
        die(f"{gmu_p.name}: {len(gmu_blob)} bytes != pinned {A650_GMU_BYTES}")
    digest = hashlib.sha256(gmu_blob).hexdigest()
    if digest != A650_GMU_SHA:
        die(f"{gmu_p.name}: sha256 {digest} != pinned {A650_GMU_SHA}")
    sqe_blob = sqe_p.read_bytes()
    zap_blob = zap_p.read_bytes()

    gmu_body = ["/* Generated by scripts/dagu/dagu-cc.py. Do not edit. */", "#include <stdint.h>", ""]
    gmu_body += format_c_array("const unsigned char dagu_a650_gmu_firmware[]", gmu_blob)
    gmu_body += [
        f"const unsigned long dagu_a650_gmu_firmware_bytes = {len(gmu_blob)}ul;",
        f"const unsigned long dagu_a650_gmu_firmware_expected_bytes = {A650_GMU_BYTES}ul;",
        f'const char *const dagu_a650_gmu_firmware_expected_sha = "{A650_GMU_SHA}";',
        "",
    ]
    gmu_body += format_c_array("const unsigned char dagu_a650_sqe_firmware[]", sqe_blob)
    gmu_body += [f"const unsigned long dagu_a650_sqe_firmware_bytes = {len(sqe_blob)}ul;", ""]

    zap_body = ['/* Generated by scripts/dagu/dagu-cc.py. Do not edit. */', 'extern "C" {']
    zap_body += format_c_array("extern const unsigned char dagu_a650_zap_firmware[]", zap_blob)
    zap_body += [f"extern const unsigned long dagu_a650_zap_firmware_bytes = {len(zap_blob)}ul;", "}", ""]

    for path, content in ((Path(args.out_gmu), "\n".join(gmu_body)), (Path(args.out_zap), "\n".join(zap_body))):
        path.parent.mkdir(parents=True, exist_ok=True)
        if not path.is_file() or path.read_text() != content:
            path.write_text(content)


def lookup_json_expr(data: dict, expr: str) -> int:
    if expr.startswith("0x") or expr.startswith("0X"):
        return int(expr, 16)
    cur = data
    for part in expr.split("."):
        m = re.fullmatch(r"([^\[\]]+)(?:\[(\d+)\])?", part)
        if not m:
            die(f"bad JSON expression: {expr}")
        key, idx = m.group(1), m.group(2)
        if not isinstance(cur, dict) or key not in cur:
            die(f"missing JSON key {key!r} in {expr!r}")
        cur = cur[key]
        if idx is not None:
            cur = cur[int(idx)]
    if isinstance(cur, int):
        return cur
    if isinstance(cur, str):
        return int(cur, 16) if cur.startswith(("0x", "0X")) else int(cur)
    die(f"JSON expression {expr!r} resolved to non-address: {cur!r}")


def cmd_gen_aliases(args: argparse.Namespace) -> None:
    data = json.loads(Path(args.json).read_text())
    entries: list[tuple[str, int]] = []
    if args.map:
        for item in args.map:
            if "=" not in item:
                die(f"--map must be SYM=EXPR, got {item!r}")
            sym, expr = item.split("=", 1)
            entries.append((sym, lookup_json_expr(data, expr)))
    else:
        for sym, val in sorted(data.items()):
            entries.append((sym, int(val, 16) if isinstance(val, str) else int(val)))
    asm_lines = ["/* Generated by scripts/dagu/dagu-cc.py. Do not edit. */"]
    for sym, addr in sorted(entries):
        asm_lines.append(f".globl {sym}")
        asm_lines.append(f".set {sym}, 0x{addr:x}")
    out_obj = Path(args.out).resolve()
    out_obj.parent.mkdir(parents=True, exist_ok=True)
    asm_path = out_obj.with_suffix(".S")
    asm_text = "\n".join(asm_lines) + "\n"
    if not asm_path.is_file() or asm_path.read_text() != asm_text:
        asm_path.write_text(asm_text)
    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    run_checked(
        ["xcrun", "clang", "-target", "arm64-apple-ios17.0", "-isysroot", sdk,
         "-c", str(asm_path), "-o", str(out_obj)],
        label=asm_path.name,
    )


def check_no_imports(gate, target: Path, forbidden: list[str]) -> None:
    imports = gate.undefined_symbols(target)
    hits: list[str] = []
    for pat in forbidden:
        parts = [p for p in pat.split("::") if p]
        for sym in imports:
            if sym == pat or sym == f"_{pat}" or (len(parts) > 1 and all(p in sym for p in parts)):
                hits.append(f"{pat} ({sym})")
                break
    if hits:
        die(f"{target.name}: forbidden import(s): {', '.join(hits)}")


def cmd_archive(args: argparse.Namespace) -> None:
    device = device_root(args.device)
    gate = load_macho_gate(device)
    out = Path(args.out).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    objs = [Path(o).resolve() for o in args.objs]
    if not objs:
        die(f"{out.name}: no objects provided")
    out.unlink(missing_ok=True)
    env = {**os.environ, "ZERO_AR_DATE": os.environ.get("ZERO_AR_DATE", "1")}
    res = subprocess.run(["xcrun", "ar", "rcs", str(out), *[str(o) for o in objs]],
                         env=env, capture_output=True, text=True)
    if res.returncode != 0:
        die(f"ar rcs {out.name} failed:\n{res.stderr}")

    try:
        if args.expect_slots >= 0:
            gate.assert_mod_init_slots(out, args.expect_slots)
        if args.exports:
            gate.assert_required_symbols(out, args.exports)
        if args.forbid_defined:
            defined = gate.strong_defined_symbols(out)
            bad = [s for s in args.forbid_defined if s in defined or f"_{s}" in defined]
            if bad:
                die(f"{out.name}: forbidden definition(s): {', '.join(bad)}")
        if args.forbid_imports:
            check_no_imports(gate, out, args.forbid_imports)
        if args.forbid_imports_plain:
            for obj in objs:
                if not obj.name.endswith(".late.o"):
                    check_no_imports(gate, obj, args.forbid_imports_plain)
        if args.forbid_prefixes:
            allow = set(args.forbid_allow or [])
            for obj in objs:
                nm = subprocess.check_output(["xcrun", "nm", str(obj)], text=True)
                for line in nm.splitlines():
                    parts = line.split()
                    if len(parts) < 3 or parts[1] in ("U", "u", "w"):
                        continue
                    sym = parts[2]
                    if sym in allow or sym.lstrip("_") in allow:
                        continue
                    for pref in args.forbid_prefixes:
                        if sym.startswith(pref) or sym.lstrip("_").startswith(pref.lstrip("_")):
                            die(f"{out.name} ({obj.name}): forbidden prefix {pref!r} on {sym}")
        if args.strings:
            raw = out.read_bytes()
            missing = [s for s in args.strings if s.encode("utf-8") not in raw]
            if missing:
                die(f"{out.name}: missing required string(s): {', '.join(missing)}")
        for peer_str in args.overlap_with or []:
            peer = Path(peer_str).resolve()
            if not peer.is_file():
                die(f"{out.name}: overlap-check peer missing: {peer}")
            overlap = sorted(gate.strong_defined_symbols(out) & gate.strong_defined_symbols(peer))
            if overlap:
                die(f"{out.name}: overlaps {peer.name} on {len(overlap)} symbol(s): {', '.join(overlap[:6])}")
    except gate.GateError as exc:
        out.unlink(missing_ok=True)
        die(str(exc))

    slots = gate.mod_init_slots(out)
    print(f"  AR    {out.name} ({len(objs)} objs, {slots} init slots)")


def cmd_resolve_kit(args: argparse.Namespace) -> None:
    device = device_root(args.device)
    board = tomllib.loads((device / "board.toml").read_text())
    rel_ux = board.get("package", {}).get("unixnu", "../UniXNU")
    unixnu = (device / rel_ux).resolve()
    if args.name == "adreno":
        adreno = unixnu / "kits/AdrenoFirmware"
        if not (adreno / "AdrenoHfiStartup.h").is_file():
            die(f"AdrenoFirmware kit missing: {adreno}")
        print(adreno)
        return
    sm8250: Path | None = None
    out_env = Path(os.environ.get("UNIXNU_OUT", device / "out"))
    for base in (out_env / "feeds", device / "out/feeds"):
        if base.is_dir():
            for cand in sorted(base.glob("*/kits/Sm8250Platform")):
                if (cand / "A650Gmu.h").is_file():
                    sm8250 = cand.resolve()
                    break
        if sm8250:
            break
    if sm8250 is None:
        parked = (device / "../../refs/dagu/UniXNU-sm8250-common/kits/Sm8250Platform").resolve()
        if (parked / "A650Gmu.h").is_file():
            sm8250 = parked
    if sm8250 is None:
        die("Sm8250Platform kit missing (run unixnu fetch or check out/feeds/*/kits/Sm8250Platform)")
    print(sm8250)


def cmd_apply_patches(args: argparse.Namespace) -> None:
    device = device_root(args.device)
    tree = Path(args.tree).resolve()
    patch_dir = device / "patches/scripts"
    if not patch_dir.is_dir():
        return
    git_env = {**os.environ, "GIT_CEILING_DIRECTORIES": str(tree.parent)}
    git_env.pop("GIT_DIR", None)
    git_env.pop("GIT_WORK_TREE", None)
    for patch in sorted(patch_dir.glob("*.patch")):
        chk_rev = subprocess.run(
            ["git", "apply", "--check", "-R", str(patch)],
            cwd=tree, env=git_env, capture_output=True, text=True,
        )
        if chk_rev.returncode == 0:
            continue  # already applied
        res = subprocess.run(
            ["git", "apply", str(patch)],
            cwd=tree, env=git_env, capture_output=True, text=True,
        )
        if res.returncode != 0:
            die(f"failed to apply {patch.name} to {tree}:\n{res.stdout}\n{res.stderr}")
        print(f"  PATCH {patch.name} -> {tree.name}/scripts/")


def self_test() -> int:
    checks = 0
    # 1. command_for cleans warnings & records, injects -MMD -MF, drops C++ flags for C
    rec = {
        "directory": "/tmp",
        "file": "/xnu/orig.cpp",
        "arguments": [
            "clang", "-target", "arm64", "-include", "meta.h", "-Wall", "-Wextra",
            "-Xclang", "-Wfoo", "-MD", "-MP", "-MF", "old.d", "-MJ", "old.json",
            "-c", "/xnu/orig.cpp", "-o", "orig.o",
        ],
    }
    cxx_cmd = command_for(rec, Path("/dev/a.cpp"), Path("/out/a.o"),
                          DEFAULT_FLAGS + ["-I", "/inc"], depfile=Path("/out/a.d"), dep_target="/out/a.o")
    assert "/dev/a.cpp" in cxx_cmd and "/xnu/orig.cpp" not in cxx_cmd
    assert "-MF" in cxx_cmd and "/out/a.d" in cxx_cmd and "old.d" not in cxx_cmd
    assert "-Xclang" not in cxx_cmd and "-Wfoo" not in cxx_cmd and "-include" in cxx_cmd
    assert "-fno-rtti" in cxx_cmd
    checks += 4

    c_cmd = command_for(rec, Path("/dev/a.c"), Path("/out/a.o"),
                        DEFAULT_FLAGS, is_c=True)
    assert "-fno-rtti" not in c_cmd and "-fno-exceptions" not in c_cmd
    checks += 1

    # 2. lookup_json_expr handles literals, keys, and list indices
    sample = {"a": "0x1234", "arr": ["0xdead", "0xbeef"], "nested": {"x": 42}}
    assert lookup_json_expr(sample, "0x10") == 0x10
    assert lookup_json_expr(sample, "a") == 0x1234
    assert lookup_json_expr(sample, "arr[1]") == 0xBEEF
    assert lookup_json_expr(sample, "nested.x") == 42
    checks += 4

    # 3. format_c_array formatting
    lines = format_c_array("const unsigned char foo[]", bytes([1, 2, 255]), "u")
    assert lines[0] == "const unsigned char foo[] = {" and "0x01u, 0x02u, 0xffu," in lines[1]
    checks += 1

    # 4. apply-patches idempotence on temp tree
    with tempfile.TemporaryDirectory(prefix="dagu-cc-test.") as td:
        t = Path(td)
        (t / "scripts").mkdir()
        (t / "scripts/build-xnu-4k-baseline.sh").write_text(
            '    KERNEL_ARCHIVE_DEPENDENCIES="$KERNEL_ARCHIVE_DEPENDENCIES $ARMCPU_ARCHIVE"\n'
            '  fi\n'
            '  if [ "${XNU_NATIVE_UFS:-0}" = 1 ]; then\n'
            '    UFS_ARCHIVE=$ROOT/build/sheng-ufs/libShengUfs.a\n'
            '    test -f "$UFS_ARCHIVE"\n'
            '    KERNEL_EXTRA_ARCHIVES="$KERNEL_EXTRA_ARCHIVES -Wl,-force_load,$UFS_ARCHIVE"\n'
            '    KERNEL_ARCHIVE_DEPENDENCIES="$KERNEL_ARCHIVE_DEPENDENCIES $UFS_ARCHIVE"\n'
        )
        pdir = t / "dev/patches/scripts"
        pdir.mkdir(parents=True)
        shutil.copy2(device_root() / "patches/scripts/dagu-ufs-archive-path.patch", pdir / "dagu-ufs-archive-path.patch")
        ns = argparse.Namespace(device=t / "dev", tree=t)
        cmd_apply_patches(ns)
        first = (t / "scripts/build-xnu-4k-baseline.sh").read_text()
        assert "XNU_NATIVE_UFS_ARCHIVE" in first
        cmd_apply_patches(ns)  # second run must be a no-op
        assert (t / "scripts/build-xnu-4k-baseline.sh").read_text() == first
        checks += 2

    print(f"dagu-cc self-test: {checks}/{checks} checks passed")
    return 0


def main() -> int:
    if "--self-test" in sys.argv[1:]:
        return self_test()
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--device", type=Path, default=None)
    sub = p.add_subparsers(dest="cmd", required=True)

    c = sub.add_parser("cc")
    c.add_argument("--tree", required=True)
    c.add_argument("--record", choices=("auto", "cxx", "c"), default="auto")
    c.add_argument("--src", required=True)
    c.add_argument("--out", required=True)
    c.add_argument("--dep", default=None)
    c.add_argument("--dep-target", default=None)
    c.add_argument("--no-default-flags", action="store_true")
    c.add_argument("--flag", action="append")
    c.add_argument("--define", action="append")
    c.add_argument("--inc", action="append")
    c.add_argument("--iquote", action="append")
    c.add_argument("--allow-slots", type=int, default=0)
    c.add_argument("--initializer", default="")
    c.add_argument("--stage-globalize", default="")
    c.add_argument("--stage-check-text", action="store_true")
    c.add_argument("--strip-mod-init", action="store_true")

    pt = sub.add_parser("probe-types")
    pt.add_argument("--tree", required=True)
    pt.add_argument("--iquote", required=True)
    pt.add_argument("--kinds", default="cxx")
    pt.add_argument("--out", default="")

    bt = sub.add_parser("gen-bt-fw")
    bt.add_argument("--out", required=True)

    a6 = sub.add_parser("gen-a650-fw")
    a6.add_argument("--out-gmu", required=True)
    a6.add_argument("--out-zap", required=True)

    ga = sub.add_parser("gen-aliases")
    ga.add_argument("--json", required=True)
    ga.add_argument("--map", action="append")
    ga.add_argument("--out", required=True)

    ar = sub.add_parser("archive")
    ar.add_argument("--out", required=True)
    ar.add_argument("--objs", nargs="+", required=True)
    ar.add_argument("--expect-slots", type=int, default=-1)
    ar.add_argument("--exports", nargs="*")
    ar.add_argument("--forbid-defined", nargs="*")
    ar.add_argument("--forbid-imports", nargs="*")
    ar.add_argument("--forbid-imports-plain", nargs="*")
    ar.add_argument("--forbid-prefixes", nargs="*")
    ar.add_argument("--forbid-allow", nargs="*")
    ar.add_argument("--strings", nargs="*")
    ar.add_argument("--overlap-with", nargs="*")

    rk = sub.add_parser("resolve-kit")
    rk.add_argument("name", choices=("sm8250", "adreno"))

    ap = sub.add_parser("apply-patches")
    ap.add_argument("--tree", required=True)

    args = p.parse_args()
    dispatch = {
        "cc": cmd_cc,
        "probe-types": cmd_probe_types,
        "gen-bt-fw": cmd_gen_bt_fw,
        "gen-a650-fw": cmd_gen_a650_fw,
        "gen-aliases": cmd_gen_aliases,
        "archive": cmd_archive,
        "resolve-kit": cmd_resolve_kit,
        "apply-patches": cmd_apply_patches,
    }
    dispatch[args.cmd](args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
