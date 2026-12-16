#!/usr/bin/env python3
"""Thin Python entry point for board.toml to invoke scripts/dagu/dagu.mk.

Usage:
  python3 scripts/dagu/dagu-make.py [all | <Module> ... | list | clean] [--tree DIR] [-j N]
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path


def resolve_device(explicit: Path | None) -> Path:
    if explicit:
        return explicit.resolve()
    env = os.environ.get("UNIXNU_DEVICE")
    if env:
        return Path(env).resolve()
    return Path(__file__).resolve().parents[2]


def resolve_tree(device: Path, explicit: Path | None) -> Path:
    if explicit:
        return explicit.resolve()
    cwd = Path.cwd().resolve()
    if (cwd / "build/xnu/ios-obj").is_dir():
        return cwd
    cands = sorted(device.glob("out/dagu/*/dagu/tree"))
    if len(cands) == 1:
        return cands[0].resolve()
    raise SystemExit(
        f"dagu-make: cannot auto-detect unique tree under {device}/out/dagu/*/dagu/tree "
        f"(found {len(cands)}); pass --tree DIR"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("targets", nargs="*", default=["all"])
    parser.add_argument("--device", "--checkout", dest="device", type=Path, default=None)
    parser.add_argument("--tree", type=Path, default=None)
    parser.add_argument("-j", "--jobs", type=int, default=int(os.environ.get("JOBS", os.cpu_count() or 4)))
    args = parser.parse_args()

    device = resolve_device(args.device)
    tree = resolve_tree(device, args.tree)
    mk = device / "scripts/dagu/dagu.mk"
    if not mk.is_file():
        raise SystemExit(f"dagu-make: missing {mk}")

    cmd = [
        "make", "--no-print-directory",
        "-f", str(mk),
        f"-j{max(1, args.jobs)}",
        f"DEVICE={device}",
        f"TREE={tree}",
        *args.targets,
    ]
    env = {**os.environ, "UNIXNU_DEVICE": str(device), "ZERO_AR_DATE": os.environ.get("ZERO_AR_DATE", "1")}
    return subprocess.run(cmd, env=env).returncode


if __name__ == "__main__":
    raise SystemExit(main())
