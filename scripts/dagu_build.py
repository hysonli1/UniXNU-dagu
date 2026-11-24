#!/usr/bin/env python3
"""Build dagu on the Mac over SSH and pull the artifacts back to Windows.

The Mac is the only place that can build (LLVM 15 + the UniXNU checkout); this
script drives it from the Windows side, streams the build output, then copies
boot.img (and optionally kernel.macho / payload.json / boot.json) into a local
folder and verifies the sha256 on both ends.

Usage
  python tools/dagu_build.py kernel  --out D:\\images
  python tools/dagu_build.py boot    --out D:\\images
  python tools/dagu_build.py all     --out D:\\images

  mode = kernel : ./scripts/build-all.sh kernel        (kernel only)
  mode = boot   : kernel, then ./scripts/build-boot.sh (kernel + payload + boot.img)
  mode = all    : ./scripts/build-all.sh all           (kernel+package+firmware+boot+verify)

Options
  --host    ssh target                (default mymac@192.168.8.34)
  --repo    UniXNU-dagu path on the Mac
  --name    local file name for boot.img (default boot-<UTC timestamp>.img)
  --with-kernel / --with-payload-json  pull those extra artifacts too
  --timeout seconds                   (default 3600)
  --dry-run                           print the remote command and exit
  --allow-stale-kernel                passed through to build-boot.sh

Requires the OpenSSH client (ssh.exe / scp.exe) on PATH; no third-party packages.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shlex
import shutil
import subprocess
import sys
import time

DEFAULT_HOST = "mymac@192.168.8.34"
DEFAULT_REPO = "/Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu"
# Both are relative to the repo; the output tree name is part of the device layout.
OUT_SUBDIR = "out/dagu/ipados-17.7.11-21H461/dagu"
VERIFIED_ROOT = ("out/dagu/ipados-17.7.11-21H461/dagu/tree/build/"
                 "verified-root-os-xnu-bundle/libVerifiedRootProbe.a")


def need(tool: str) -> str:
    path = shutil.which(tool)
    if not path:
        sys.exit("missing %s on PATH (install the Windows OpenSSH client)" % tool)
    return path


def remote_command(mode: str, repo: str, allow_stale: bool) -> str:
    stale = " --allow-stale-kernel" if allow_stale else ""
    if mode == "kernel":
        steps = "./scripts/build-all.sh kernel"
    elif mode == "boot":
        steps = "./scripts/build-all.sh kernel && ./scripts/build-boot.sh%s" % stale
    elif mode == "all":
        steps = "./scripts/build-all.sh all"
    else:
        raise SystemExit("unknown mode: %s" % mode)
    return ("cd %s && export XNU_VERIFIED_ROOT_ARCHIVE=%s && %s"
            % (shlex.quote(repo), shlex.quote(repo + "/" + VERIFIED_ROOT), steps))


def stream(host: str, command: str, timeout: int) -> int:
    ssh = need("ssh")
    print("$ ssh %s %s" % (host, command))
    print("-" * 78)
    started = time.time()
    proc = subprocess.Popen([ssh, host, command], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1,
                            encoding="utf-8", errors="replace")
    tail: list[str] = []
    try:
        assert proc.stdout is not None
        for line in proc.stdout:
            sys.stdout.write(line)
            sys.stdout.flush()
            tail.append(line)
            if len(tail) > 400:
                del tail[:200]
            if time.time() - started > timeout:
                proc.kill()
                print("\n[timeout after %ds]" % timeout, file=sys.stderr)
                return 124
        proc.wait()
    except KeyboardInterrupt:
        proc.kill()
        print("\n[interrupted]", file=sys.stderr)
        return 130
    print("-" * 78)
    if proc.returncode:
        print("remote build FAILED (exit %d); last lines:" % proc.returncode, file=sys.stderr)
        for line in tail[-25:]:
            sys.stderr.write(line)
    return proc.returncode or 0


def remote_sha(host: str, path: str) -> str:
    out = subprocess.run([need("ssh"), host, "shasum -a 256 %s" % shlex.quote(path)],
                         capture_output=True, text=True)
    if out.returncode:
        return ""
    return out.stdout.split()[0] if out.stdout else ""


def local_sha(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def pull(host: str, remote: str, local: str) -> bool:
    scp = need("scp")
    print("== scp %s:%s -> %s" % (host, remote, local))
    result = subprocess.run([scp, "-q", "%s:%s" % (host, remote), local])
    if result.returncode:
        print("scp failed", file=sys.stderr)
        return False
    want, got = remote_sha(host, remote), local_sha(local)
    size = os.path.getsize(local)
    if want and want != got:
        print("SHA MISMATCH: remote %s local %s" % (want, got), file=sys.stderr)
        return False
    print("   %s  %d bytes  sha256 %s%s" % (os.path.basename(local), size, got[:16],
                                            "" if want else "  (remote sha unavailable)"))
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description="Build dagu on the Mac and pull the artifacts.")
    ap.add_argument("mode", choices=["kernel", "boot", "all"])
    ap.add_argument("--out", required=True, help="local folder that receives the artifacts")
    ap.add_argument("--host", default=os.environ.get("DAGU_HOST", DEFAULT_HOST))
    ap.add_argument("--repo", default=os.environ.get("DAGU_REPO", DEFAULT_REPO))
    ap.add_argument("--name", default="")
    ap.add_argument("--with-kernel", action="store_true")
    ap.add_argument("--with-payload-json", action="store_true")
    ap.add_argument("--timeout", type=int, default=3600)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--allow-stale-kernel", action="store_true")
    args = ap.parse_args()

    command = remote_command(args.mode, args.repo, args.allow_stale_kernel)
    if args.dry_run:
        print("mode     :", args.mode)
        print("host     :", args.host)
        print("command  :", command)
        print("pull to  :", os.path.abspath(args.out))
        return 0

    os.makedirs(args.out, exist_ok=True)
    rc = stream(args.host, command, args.timeout)
    if rc:
        return rc

    if args.mode == "kernel":
        print("kernel built; nothing to pull (use mode boot/all for an image)")
        return 0

    stamp = time.strftime("%Y%m%d-%H%M%S", time.gmtime())
    name = args.name or ("boot-%s.img" % stamp)
    artifacts = [(OUT_SUBDIR + "/boot/boot.img", name)]
    if args.with_kernel:
        artifacts.append((OUT_SUBDIR + "/kernel/kernel.macho", "kernel-%s.macho" % stamp))
    if args.with_payload_json:
        artifacts.append((OUT_SUBDIR + "/payload/payload.json", "payload-%s.json" % stamp))
        artifacts.append((OUT_SUBDIR + "/boot/boot.json", "boot-%s.json" % stamp))

    ok = True
    for rel, local_name in artifacts:
        ok = pull(args.host, "%s/%s" % (args.repo, rel),
                  os.path.join(args.out, local_name)) and ok
    if not ok:
        return 1
    print("\n== done: %s" % os.path.abspath(os.path.join(args.out, name)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
