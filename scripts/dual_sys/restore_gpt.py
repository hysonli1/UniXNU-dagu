#!/usr/bin/env python3
"""Restore the GPT that partition.py saved before a split.

The split bundle keeps gpt-primary.before and gpt-backup.before, which are exactly the
original table regions. This builds a small restore bundle next to it, pushes that to a
running TWRP, and runs restore.sh, which verifies the bundle and writes the backup region
first and then the primary, reading both back.

The F2FS resize is not undone: after a restore userdata is larger than its filesystem, which
Android boots on. Grow the filesystem separately if the capacity is wanted.
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
NEEDED = ("gpt-primary.before", "gpt-backup.before", "plan.env")


def stop(message):
    raise SystemExit(f"STOP: {message}")


def build(bundle, output, reuse=False):
    for name in NEEDED:
        if not (bundle / name).is_file():
            stop(f"bundle is missing {name}")
    if output.exists():
        # A check run leaves the bundle in place; applying must reuse it rather than refuse.
        complete = all((output / n).is_file() for n in (*NEEDED, "restore.sh", "SHA256SUMS"))
        if reuse and complete:
            return output
        stop(f"{output} already exists; choose a new --output")
    output.mkdir(parents=True)
    for name in NEEDED:
        shutil.copyfile(bundle / name, output / name)
    shutil.copyfile(HERE / "restore.sh", output / "restore.sh")
    files = sorted(p for p in output.iterdir() if p.is_file())
    (output / "SHA256SUMS").write_text(
        "".join(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n" for p in files),
        encoding="utf-8", newline="\n")
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb", help="ADB executable, including adb.exe on Windows")
    parser.add_argument("--serial", help="required when several ADB devices are connected")
    parser.add_argument("--bundle", required=True, type=Path, help="directory written by partition.py plan/apply")
    parser.add_argument("--output", type=Path, help="new directory for the restore bundle (default: <bundle>/restore)")
    parser.add_argument("--apply", action="store_true", help="write the original GPT; without this only checks")
    args = parser.parse_args()

    bundle = args.bundle.resolve()
    output = (args.output or bundle / "restore").resolve()
    if not args.apply:
        # A check run still needs the bundle on the device, so build it once and reuse it.
        if not output.is_dir():
            build(bundle, output)
            print(f"restore bundle: {output}")
    else:
        build(bundle, output, reuse=True)
        print(f"restore bundle: {output}")

    adb = [args.adb, "-s", args.serial] if args.serial else [args.adb]
    if not args.serial:
        rows = [l.split() for l in subprocess.run([args.adb, "devices"], capture_output=True, text=True,
                                                  check=True).stdout.splitlines()[1:] if l.strip()]
        serials = [r[0] for r in rows if len(r) >= 2 and r[1] in ("device", "recovery")]
        if len(serials) != 1:
            stop("connect exactly one authorized device, or pass --serial")
        adb = [args.adb, "-s", serials[0]]

    remote = "/tmp/unixnu-restore-" + uuid.uuid4().hex
    subprocess.run(adb + ["shell", f"mkdir -m 700 {remote}"], check=True)
    for path in sorted(p for p in output.iterdir() if p.is_file()):
        subprocess.run(adb + ["push", str(path), remote + "/" + path.name], check=True,
                       stdout=subprocess.DEVNULL)
    print(f"restore bundle on device: {remote}")

    subprocess.run(adb + ["shell", f"sh {remote}/restore.sh check"], check=True)
    if not args.apply:
        print("Check only. Nothing was written. Add --apply to restore the original GPT.")
        return 0

    plan_env = dict(line.split("=", 1) for line in (output / "plan.env").read_text().splitlines() if "=" in line)
    serial = plan_env["HARDWARE_SERIAL"]
    token = f"RESTORE {serial}"
    print("This rewrites the partition table. The filesystem is not resized back.")
    typed = input(f"Type exactly: {token}\n> ")
    if typed != token:
        stop("confirmation did not match; nothing written")
    subprocess.run(adb + ["shell", f'sh {remote}/restore.sh apply "{token}"'], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
