#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Deterministically generate DaguSlpiHexFsData.h from the dagu Android sensors dump.

The SLPI's sensor registry daemon (sns_reg) runs on the SSC and reaches the APPS file
system through FastRPC's reverse `apps_std` channel. It reads

    /vendor/etc/sensors/sns_reg_config
    /vendor/etc/sensors/config/*.json           (40 files on dagu)
    /sys/devices/soc0/*                         (8 nodes)

and parses/rewrites the compiled registry under

    /mnt/vendor/persist/sensors/registry/registry/

DaguSlpiHexFs is a pure in-memory virtual file system that answers those calls. This
script freezes the *read-only* half of it into one `static const` blob plus a sorted
`DaguHexFsRoFile` directory table, so the header needs no filesystem, no heap, no
initializer code and no floating point at boot.

Inputs (defaults; override with --dump / --out):
    <repo>/../refs/dagu/android-sensors-dump/
        sns_reg_config
        vendor-config/*.json          -> /vendor/etc/sensors/config/
        soc0/*                        -> /sys/devices/soc0/

Determinism: entries are sorted by virtual path, byte output is formatted with fixed
widths and the generated file carries no timestamp, host path or random seed. Running
the script twice produces byte-identical output (`--check` verifies it against the
file already on disk).
"""

import argparse
import hashlib
import os
from pathlib import Path
import sys

# Virtual mount points of the three read-only sources. Keep in sync with DaguSlpiHexFs.h.
JSON_DIR = "/vendor/etc/sensors/config"
SNS_REG_PATH = "/vendor/etc/sensors/sns_reg_config"
SOC0_DIR = "/sys/devices/soc0"

SCRIPT = Path(__file__).resolve()
_REPO = SCRIPT.parents[6]  # .../<repo>/package/drivers/Sensors/qcom/slpi/fastrpc
# The dump lives under the workspace's shared refs/ tree: try the two layouts this
# checkout has used, newest first, and fall back to the first that exists.
_DUMP_CANDIDATES = (
    _REPO.parents[1] / "refs" / "dagu" / "android-sensors-dump",
    _REPO.parent / "refs" / "dagu" / "android-sensors-dump",
)
DEFAULT_OUT = SCRIPT.parent / "DaguSlpiHexFsData.h"

JSON_COUNT = 40
SOC0_COUNT = 8
BYTES_PER_LINE = 16


def fail(message):
    sys.stderr.write("gen-hexfs-data: %s\n" % message)
    raise SystemExit(1)


def collect(dump):
    """Return [(virtual_path, bytes, source_relpath)] in deterministic order."""
    dump = Path(dump)
    if not dump.is_dir():
        fail("sensor dump not found: %s" % dump)

    entries = []

    sns = dump / "sns_reg_config"
    if not sns.is_file():
        fail("missing %s" % sns)
    entries.append((SNS_REG_PATH, sns.read_bytes(), "sns_reg_config"))

    config = dump / "vendor-config"
    if not config.is_dir():
        fail("missing %s" % config)
    json_files = sorted(p for p in config.iterdir() if p.is_file() and p.suffix == ".json")
    if len(json_files) != JSON_COUNT:
        fail("%s holds %d *.json files, expected %d" % (config, len(json_files), JSON_COUNT))
    for path in json_files:
        entries.append(("%s/%s" % (JSON_DIR, path.name), path.read_bytes(),
                        "vendor-config/%s" % path.name))

    soc0 = dump / "soc0"
    if not soc0.is_dir():
        fail("missing %s" % soc0)
    soc0_files = sorted(p for p in soc0.iterdir() if p.is_file())
    if len(soc0_files) != SOC0_COUNT:
        fail("%s holds %d files, expected %d" % (soc0, len(soc0_files), SOC0_COUNT))
    for path in soc0_files:
        entries.append(("%s/%s" % (SOC0_DIR, path.name), path.read_bytes(),
                        "soc0/%s" % path.name))

    # Stable order = the table is sorted, so a linear scan and readdir both look sane.
    entries.sort(key=lambda item: item[0])

    seen = set()
    for virtual, _data, _source in entries:
        if virtual in seen:
            fail("duplicate virtual path %s" % virtual)
        seen.add(virtual)
        # The table stores C strings; every path must fit the RAM layer's name budget too.
        if len(virtual.encode("utf-8")) >= 96:
            fail("virtual path too long for the 96-byte name budget: %s" % virtual)

    if SNS_REG_PATH not in seen:
        fail("sns_reg_config did not land at %s" % SNS_REG_PATH)
    if len(entries) != JSON_COUNT + SOC0_COUNT + 1:
        fail("expected %d read-only files, got %d"
             % (JSON_COUNT + SOC0_COUNT + 1, len(entries)))
    return entries


def c_string(text):
    """Quote an ASCII path as a C string literal (paths are validated ASCII here)."""
    out = ['"']
    for ch in text:
        code = ord(ch)
        if 0x20 <= code <= 0x7E and ch not in ('"', '\\'):
            out.append(ch)
        elif ch == '"':
            out.append('\\"')
        elif ch == '\\':
            out.append('\\\\')
        else:
            out.append('\\x%02x' % code)
    out.append('"')
    return "".join(out)


def emit(entries):
    blob = bytearray()
    placements = []
    for virtual, data, _source in entries:
        placements.append((virtual, len(blob), len(data)))
        blob.extend(data)

    lines = []
    add = lines.append

    add("/* SPDX-License-Identifier: BSD-2-Clause-Patent */")
    add("/* GENERATED by gen-hexfs-data.py from the dagu (Xiaomi Pad 6, SM8250-AC)")
    add(" * Android sensor dump -- DO NOT EDIT BY HAND.")
    add(" *")
    add(" * Read-only half of DaguSlpiHexFs: %d frozen files (%d vendor-config json,"
        % (len(entries), len(entries) - 9))
    add(" * sns_reg_config and the 8 soc0 nodes) in one %d-byte .rodata blob plus a"
        % len(blob))
    add(" * path-sorted directory table. The SLPI's sns_reg reads exactly these through")
    add(" * FastRPC's reverse `apps_std`; see DaguSlpiHexFs.h for the writable RAM layer.")
    add(" *")
    add(" * To regenerate (byte-identical):")
    add(" *   python3 package/drivers/Sensors/qcom/slpi/fastrpc/gen-hexfs-data.py")
    add(" * Every array is `static const` POD: internal linkage, no initializer code,")
    add(" * no floating point, and the bytes live in .rodata (the path table's pointers")
    add(" * are fixed by the linker).")
    add(" */")
    add("#ifndef DAGU_SLPI_HEXFS_DATA_H")
    add("#define DAGU_SLPI_HEXFS_DATA_H")
    add("")
    add('#include "types.h"')
    add("")
    add("#define DAGU_HEXFS_RO_FILE_COUNT %du" % len(entries))
    add("#define DAGU_HEXFS_RO_BLOB_BYTES %du" % len(blob))
    add("")
    add("typedef struct DaguHexFsRoFile {")
    add("    const CHAR8 *path;   /* normalized absolute path, NUL terminated */")
    add("    UINT32       offset; /* byte offset into gDaguHexFsRoBlob */")
    add("    UINT32       size;   /* exact file length in bytes */")
    add("} DaguHexFsRoFile;")
    add("")
    add("#if defined(__GNUC__) || defined(__clang__)")
    add("#define DAGU_HEXFS_DATA_MAYBE_UNUSED __attribute__((unused))")
    add("#else")
    add("#define DAGU_HEXFS_DATA_MAYBE_UNUSED")
    add("#endif")
    add("")
    add("static const UINT8 gDaguHexFsRoBlob[DAGU_HEXFS_RO_BLOB_BYTES]")
    add("    DAGU_HEXFS_DATA_MAYBE_UNUSED = {")
    for start in range(0, len(blob), BYTES_PER_LINE):
        chunk = blob[start:start + BYTES_PER_LINE]
        add("    " + " ".join("0x%02x," % byte for byte in chunk))
    add("};")
    add("")
    add("static const DaguHexFsRoFile gDaguHexFsRoFiles[DAGU_HEXFS_RO_FILE_COUNT]")
    add("    DAGU_HEXFS_DATA_MAYBE_UNUSED = {")
    for virtual, offset, size in placements:
        add("    { %s, %du, %du }," % (c_string(virtual), offset, size))
    add("};")
    add("")
    add("#endif /* DAGU_SLPI_HEXFS_DATA_H */")
    add("")
    return "\n".join(lines).encode("ascii"), bytes(blob)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    default_dump = os.environ.get("DAGU_SENSORS_DUMP")
    if not default_dump:
        default_dump = str(next((p for p in _DUMP_CANDIDATES if p.is_dir()),
                                _DUMP_CANDIDATES[0]))
    parser.add_argument("--dump", default=default_dump,
                        help="Android sensor dump root (default: %(default)s)")
    parser.add_argument("--out", default=str(DEFAULT_OUT),
                        help="generated header path (default: %(default)s)")
    parser.add_argument("--check", action="store_true",
                        help="do not write; fail if the header on disk differs")
    args = parser.parse_args()

    entries = collect(args.dump)
    text, blob = emit(entries)
    digest = hashlib.sha256(blob).hexdigest()

    if args.check:
        out = Path(args.out)
        if not out.is_file():
            fail("%s does not exist (run without --check to generate)" % out)
        if out.read_bytes() != text:
            fail("%s is stale; rerun the generator" % out)
        print("gen-hexfs-data: OK %s is current (%d files, %d bytes, sha256 %s)"
              % (out.name, len(entries), len(blob), digest))
        return

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(text)
    print("gen-hexfs-data: wrote %s" % out)
    print("  read-only files : %d (%d json + sns_reg_config + %d soc0)"
          % (len(entries), JSON_COUNT, SOC0_COUNT))
    print("  blob bytes      : %d (%.1f KiB)" % (len(blob), len(blob) / 1024.0))
    print("  header bytes    : %d" % len(text))
    print("  blob sha256     : %s" % digest)


if __name__ == "__main__":
    main()
