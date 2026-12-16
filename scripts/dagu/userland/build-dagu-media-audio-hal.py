#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the dagu CoreAudio AudioServerPlugIn (hal/DaguAudioPlugIn.c) as an iPadOS arm64
driver bundle, 4 KiB-page ad-hoc signed.

Usage:
  build-dagu-media-audio-hal.py [OUTDIR] [TARGET]

Defaults: OUTDIR=<repo>/build/dagu-audio-hal, TARGET=arm64-apple-ios17.0

Writes OUTDIR/DaguAudio.driver/ (DaguAudio + Info.plist) and OUTDIR/trust-audio.json with the
CDHash, binary SHA-256 and the 4096-byte code page size. The bundle is signed with
`codesign --force --sign - --pagesize 4096 --identifier org.unixnu.dagu.audio`; a signature
whose page size is not 4096 or a binary that is not an arm64 Mach-O bundle aborts the build,
because both are load-bearing for the iOS kernel's AMFI checks.

The plug-in is one C file with no kext-style dependencies, so this script is self-contained:
it borrows CoreAudio's AudioServerPlugIn.h from the macOS SDK (the iOS SDK ships only the
types header) and compiles it for the iOS target exactly as the j716f reference does.
"""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

BUNDLE_NAME = "DaguAudio"
IDENTIFIER = "org.unixnu.dagu.audio"
FACTORY_NAME = "DaguAudio_Create"
PAGE_SIZE = 4096
DEFAULT_TARGET = "arm64-apple-ios17.0"

HERE = Path(__file__).resolve()
ROOT = HERE.parents[3]  # scripts/dagu/userland/<name>.py -> device repository
if not (ROOT / "package/drivers/Audio/board/DaguAudioAbi.h").is_file():
    # Invoked from a build tree through a symlink: the device checkout is exported there.
    device = os.environ.get("UNIXNU_DEVICE")
    if not device:
        raise SystemExit(f"cannot locate the dagu checkout from {HERE}")
    ROOT = Path(device).resolve()

# The userland HAL owns Audio/userland (the kernel service moved to Audio/kernel/).
HAL = ROOT / "package/drivers/Audio/userland/DaguAudioPlugIn.c"
PLIST = ROOT / "package/drivers/Audio/userland/Info.plist"
INCLUDES = [ROOT / "package/core/Common", ROOT / "package/drivers/Audio/board"]


def run(cmd: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, check=True, **kwargs)


def main() -> int:
    if len(sys.argv) > 3:
        sys.exit(__doc__)
    out = Path(sys.argv[1]).resolve() if len(sys.argv) >= 2 else ROOT / "build/dagu-audio-hal"
    target = sys.argv[2] if len(sys.argv) == 3 else DEFAULT_TARGET

    if not HAL.is_file() or not PLIST.is_file():
        raise SystemExit(f"missing HAL sources under {ROOT}")

    ios_sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    mac_sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    coreaudio = Path(mac_sdk) / "System/Library/Frameworks/CoreAudio.framework/Headers"

    bundle = out / f"{BUNDLE_NAME}.driver"
    executable = bundle / BUNDLE_NAME
    shutil.rmtree(bundle, ignore_errors=True)
    bundle.mkdir(parents=True)

    with tempfile.TemporaryDirectory() as tmp:
        headers = Path(tmp) / "CoreAudio"
        headers.mkdir()
        for name in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
            source = coreaudio / name
            if not source.is_file():
                raise SystemExit(f"missing CoreAudio header: {source}")
            (headers / name).symlink_to(source)
        cmd = [
            "xcrun", "clang",
            "-target", target,
            "-isysroot", ios_sdk,
            "-I", tmp,
        ]
        for include in INCLUDES:
            cmd += ["-I", str(include)]
        cmd += [
            "-O2", "-g0",
            "-Wall", "-Wextra", "-Werror",
            "-Wno-deprecated-declarations",  # iOS 18.5 SDK deprecates a few AudioServerPlugIn types
            "-bundle", "-fvisibility=hidden",
            "-framework", "CoreFoundation",
            "-framework", "IOKit",
            str(HAL),
            "-o", str(executable),
        ]
        run(cmd)

    shutil.copy(PLIST, bundle / "Info.plist")
    os.chmod(bundle / "Info.plist", 0o644)

    with (bundle / "Info.plist").open("rb") as f:
        plist = plistlib.load(f)
    if plist.get("CFBundleExecutable") != BUNDLE_NAME:
        raise SystemExit(f"Info.plist CFBundleExecutable != {BUNDLE_NAME}")
    if plist.get("CFBundleIdentifier") != IDENTIFIER:
        raise SystemExit(f"Info.plist CFBundleIdentifier != {IDENTIFIER}")
    if plist.get("CFBundleName") != BUNDLE_NAME:
        raise SystemExit(f"Info.plist CFBundleName != {BUNDLE_NAME}")
    factories = plist.get("CFPlugInFactories") or {}
    types = plist.get("CFPlugInTypes") or {}
    if len(factories) != 1:
        raise SystemExit(f"Info.plist must declare exactly one CFPlugInFactory, got {factories}")
    uuid, factory = next(iter(factories.items()))
    if factory != FACTORY_NAME:
        raise SystemExit(f"Info.plist factory {factory!r} != {FACTORY_NAME}")
    if types.get("443ABAB8-E7B3-491A-B985-BEB9187030DB") != [uuid]:
        raise SystemExit("Info.plist CFPlugInTypes does not register the factory as an AudioServerPlugIn")
    source_text = HAL.read_text(encoding="utf-8")
    if f'"{uuid}"' not in source_text:
        raise SystemExit(f"hal/DaguAudioPlugIn.c does not carry the Info.plist factory UUID {uuid}")
    if f"void *{FACTORY_NAME}" not in source_text:
        raise SystemExit(f"hal/DaguAudioPlugIn.c does not export {FACTORY_NAME}")

    run(["codesign", "--force", "--sign", "-", "--pagesize", str(PAGE_SIZE),
         "--identifier", IDENTIFIER, str(bundle)])
    run(["codesign", "--verify", "--strict", str(bundle)])
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(bundle)],
        capture_output=True, text=True, check=True,
    ).stderr
    match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not match:
        raise SystemExit(f"No CDHash in codesign output:\n{detail}")
    if not re.search(rf"^Page size={PAGE_SIZE}$", detail, re.M):
        raise SystemExit(f"Expected {PAGE_SIZE}-byte code pages:\n{detail}")
    if not re.search(rf"^Identifier={re.escape(IDENTIFIER)}$", detail, re.M):
        raise SystemExit(f"codesign identifier mismatch:\n{detail}")
    cdhash = match.group(1)

    header = executable.read_bytes()[:16]
    magic, cputype, subtype, filetype = (int.from_bytes(header[i:i + 4], "little") for i in (0, 4, 8, 12))
    if (magic, cputype, subtype & 0xFFFFFF, filetype) != (0xFEEDFACF, 0x100000C, 0, 0x8):
        raise SystemExit(
            "Bad Mach-O header (want MH_MAGIC_64/arm64/MH_BUNDLE): "
            f"{(hex(magic), hex(cputype), hex(subtype & 0xFFFFFF), hex(filetype))}"
        )

    binary = executable.read_bytes()
    meta = {
        "bundle": bundle.name,
        "target": target,
        "identifier": IDENTIFIER,
        "cdhash": cdhash,
        "page_size": PAGE_SIZE,
        "binary_sha256": hashlib.sha256(binary).hexdigest(),
        "binary_bytes": executable.stat().st_size,
        "info_plist_sha256": hashlib.sha256((bundle / "Info.plist").read_bytes()).hexdigest(),
        "audio_abi_sha256": hashlib.sha256((ROOT / "package/drivers/Audio/board/DaguAudioAbi.h").read_bytes()).hexdigest(),
        "factory_uuid": uuid,
        "factory": FACTORY_NAME,
    }
    (out / "trust-audio.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(f"{BUNDLE_NAME}.driver PASS: cdhash={cdhash} bytes={meta['binary_bytes']} page_size={PAGE_SIZE}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
