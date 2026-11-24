#!/usr/bin/env python3
"""Keep the generated .config honest.

`.config` is produced by `unixnu defconfig` from three inputs: the device
defconfig, the fragment lists in board.toml, and the profile fragments those
lists name. Nothing regenerates it automatically, and the build only *reads*
it - so editing `configs/dagu_defconfig` and rebuilding silently keeps using
the previous configuration. That happened before and cost a debugging cycle.

This records the sha256 of every input next to .config (`--write`, done by
scripts/defconfig-dagu.sh) and verifies them later (default). The build calls
it before compiling, so a stale .config stops the build instead of producing a
kernel with the old CONFIG_* set.

Exit codes: 0 fresh (or no manifest yet - first run), 1 stale, 2 usage error.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
from pathlib import Path

MANIFEST = ".config.inputs.json"


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fragment_block(board: Path) -> str:
    """The exact text of `config_fragments = [...]`, so editing that list counts."""
    text = board.read_text()
    match = re.search(r"^[ \t]*config_fragments[ \t]*=[ \t]*\[(?:[^\]]*)\]", text, re.M | re.S)
    return match.group(0) if match else ""


def inputs(device: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    configs = device / "configs"
    if configs.is_dir():
        for path in sorted(configs.rglob("*")):
            if path.is_file():
                out[str(path.relative_to(device))] = sha256(path)
    board = device / "board.toml"
    if board.is_file():
        block = fragment_block(board)
        out["board.toml#config_fragments"] = hashlib.sha256(block.encode()).hexdigest()
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Record or verify the inputs .config was generated from.")
    ap.add_argument("--device", required=True, help="UniXNU-dagu directory")
    ap.add_argument("--out", required=True, help="kernel out directory that holds .config")
    ap.add_argument("--write", action="store_true", help="record the current inputs")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    device = Path(args.device).resolve()
    out = Path(args.out).resolve()
    manifest_path = out / MANIFEST

    if args.write:
        data = {"inputs": inputs(device)}
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest_path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
        print("config-freshness: recorded %d input(s) in %s" % (len(data["inputs"]), manifest_path))
        return 0

    if not (out / ".config").is_file():
        print("config-freshness: %s has no .config yet; run scripts/defconfig-dagu.sh" % out)
        return 0

    if not manifest_path.is_file():
        if not args.quiet:
            print("config-freshness: no %s; cannot tell whether .config is current." % MANIFEST)
            print("                  run scripts/defconfig-dagu.sh once to start tracking it.")
        return 0

    recorded = json.loads(manifest_path.read_text()).get("inputs", {})
    current = inputs(device)

    changed = sorted(k for k in set(recorded) | set(current)
                     if recorded.get(k) != current.get(k))
    if not changed:
        if not args.quiet:
            print("config-freshness: .config inputs unchanged (%d files)" % len(current))
        return 0

    print("config-freshness: .config is STALE - these inputs changed since it was generated:")
    for key in changed:
        state = "added" if key not in recorded else "removed" if key not in current else "modified"
        print("  %-8s %s" % (state, key))
    print("  fix: ./scripts/defconfig-dagu.sh   (then rebuild the kernel)")
    return 1


if __name__ == "__main__":
    sys.exit(main())
