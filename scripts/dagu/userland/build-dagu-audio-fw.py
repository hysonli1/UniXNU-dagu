#!/usr/bin/env python3
"""Build the dagu audio firmware packs consumed by the kernel audio HAL.

Invoked via `compose-hooks.py` (which runs `python3 scripts/dagu/userland/build-dagu-audio-fw.py`)
and writes ONLY into `build/hooks/stage/audio-hal/`:

  cs35l41-fw.bin  magic "CSFW": pack header (64 B) + 4-entry calibration table (64 B) + 4-byte
                  aligned raw CS35L41 speaker-protection WMFW / WMDR blobs.
  acdb-fw.bin     magic "ACFP": pack header (64 B) + 4-byte aligned raw Qualcomm ACDB blobs.

Neither pack embeds a proprietary byte in git. The vendor files live under
`package/drivers/Audio/firmware/` (gitignored) and their SHA-256 digests are pinned in
`proprietary-files.txt`. When the local vendor files are absent (a clean checkout) the builder
still succeeds and writes valid zero-length placeholders (CSFW: 128 B, ACFP: 64 B, flags = 0),
so a clean tree always builds and the kernel can report "firmware not installed".

Usage:
    python3 scripts/dagu/userland/build-dagu-audio-fw.py
    python3 scripts/dagu/userland/build-dagu-audio-fw.py --self-test
"""
from __future__ import annotations

import hashlib
import os
import shutil
import struct
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve()
REPO = HERE.parents[3]  # scripts/dagu/userland/<name>.py -> device repository
if not (REPO / "proprietary-files.txt").is_file():
    # Invoked from an exported build tree: fall back to the working directory.
    if (Path.cwd() / "proprietary-files.txt").is_file():
        REPO = Path.cwd()
    else:
        device = os.environ.get("UNIXNU_DEVICE")
        if device:
            REPO = Path(device).resolve()

FW_ROOT = REPO / "package/drivers/Audio/firmware"
MANIFEST = REPO / "proprietary-files.txt"
OUT_DIR = REPO / "build/hooks/stage/audio-hal"

CSFW_MAGIC = b"CSFW"
ACFP_MAGIC = b"ACFP"
PACK_VERSION = 1
CSFW_HEADER_SIZE = 64
CSFW_CAL_OFFSET = 64
CSFW_CAL_SIZE = 64
CSFW_DATA_OFFSET = 128
ACFP_HEADER_SIZE = 64
ACFP_DATA_OFFSET = 64
CSFW_OUT = "cs35l41-fw.bin"
ACFP_OUT = "acdb-fw.bin"

# Kernel gSurvey amp index order: 0 = BR, 1 = BL, 2 = TL, 3 = TR.
CSFW_WMFW = "cs35l41-dsp1-spk-prot.wmfw"
CSFW_PROT = [
    ("BR", "BR-cs35l41-dsp1-spk-prot.bin"),
    ("BL", "BL-cs35l41-dsp1-spk-prot.bin"),
    ("TL", "TL-cs35l41-dsp1-spk-prot.bin"),
    ("TR", "TR-cs35l41-dsp1-spk-prot.bin"),
]
# Per-unit impedance calibration files from /mnt/vendor/persist/audio. The factory mapping is
# cross-wired relative to the amp names: BR <- spk3, BL <- spk4, TL <- spk1, TR <- spk2.
CSFW_CAL = [
    ("BR", "cs35l41_cal_spk3.bin"),
    ("BL", "cs35l41_cal_spk4.bin"),
    ("TL", "cs35l41_cal_spk1.bin"),
    ("TR", "cs35l41_cal_spk2.bin"),
]
CAL_MIN = 4000
CAL_MAX = 20000
CAL_AMBIENT = 23
CAL_STATUS = 1

# ACFP blob bitmask: bit0 speaker, bit1 handset, bit2 global, bit3 amdb.
# (name, path under acdbdata/, flag bit, check QCMSNDDB magic instead of a SHA-256 pin)
ACDB_BLOBS = [
    ("speaker", "Forte/Forte_Speaker_cal.acdb", 1 << 0, False),
    ("handset", "Forte/Forte_Handset_cal.acdb", 1 << 1, False),
    ("global", "Forte/Forte_Global_cal.acdb", 1 << 2, True),
    ("amdb", "adsp_avs_config.acdb", 1 << 3, False),
]
ACDB_MAGIC = b"QCMSNDDB"


def die(message):
    raise SystemExit("build-dagu-audio-fw: " + message)


def load_pins(path):
    """Return {relative-path: sha256} from proprietary-files.txt (`path | source | sha | consumer`)."""
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError as error:
        die(f"cannot read {path}: {error}")
    pins = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        fields = [field.strip() for field in line.split("|")]
        if len(fields) < 3:
            continue
        digest = fields[2].lower()
        if len(digest) == 64 and all(ch in "0123456789abcdef" for ch in digest):
            pins[fields[0]] = digest
    return pins


def verify_pin(pins, key, data, label):
    expected = pins.get(key)
    if expected is None:
        die(f"{label}: {key} has no SHA-256 pin in proprietary-files.txt")
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        die(f"{label}: SHA-256 mismatch\n  actual {actual}\n  pinned {expected}\n"
            "  (a different vendor build; update the pin deliberately)")


def read_cal(path):
    """Return the validated calibration u32 or None when the per-unit file is absent."""
    if not path.is_file():
        return None
    data = path.read_bytes()
    if len(data) != 4:
        die(f"{path}: calibration must be 4 bytes, got {len(data)}")
    value = struct.unpack("<I", data)[0]
    if not CAL_MIN <= value <= CAL_MAX:
        die(f"{path}: calibration {value} is outside {CAL_MIN}..{CAL_MAX}")
    return value


def build_csfw(fw_root, pins):
    """Return the CSFW pack (placeholder when no vendor protection blobs are present)."""
    cs_dir = Path(fw_root) / "cs35l41"

    cal_entries = []
    cal_all = True
    for _amp, name in CSFW_CAL:
        path = cs_dir / name
        value = read_cal(path)
        if value is None:
            cal_all = False
            cal_entries.append((0, 0, 0, 0))
        else:
            cal_entries.append((1, value, CAL_AMBIENT, CAL_STATUS))
    cal_table = b"".join(struct.pack("<IIII", *entry) for entry in cal_entries)
    assert len(cal_table) == CSFW_CAL_SIZE

    prot_names = [CSFW_WMFW] + [name for _amp, name in CSFW_PROT]
    present = [name for name in prot_names if (cs_dir / name).is_file()]
    if present and len(present) != len(prot_names):
        missing = ", ".join(name for name in prot_names if name not in present)
        die(f"{cs_dir}: incomplete CS35L41 protection firmware; missing {missing}")

    flags = 0
    if cal_all:
        flags |= 0b10
    blob = bytearray()
    wmfw_off = wmfw_len = 0
    entries = [(0, 0)] * len(CSFW_PROT)
    if present:
        prot = {}
        for name in prot_names:
            data = (cs_dir / name).read_bytes()
            verify_pin(pins, f"audio/cs35l41/{name}", data, str(cs_dir / name))
            prot[name] = data
        if not prot[CSFW_WMFW].startswith(b"WMFW"):
            die(f"{cs_dir / CSFW_WMFW}: does not start with WMFW")
        for _amp, name in CSFW_PROT:
            if not prot[name].startswith(b"WMDR"):
                die(f"{cs_dir / name}: does not start with WMDR")

        cursor = CSFW_DATA_OFFSET

        def append(data):
            nonlocal cursor
            pad = (-cursor) % 4
            if pad:
                blob.extend(b"\0" * pad)
                cursor += pad
            off = cursor
            blob.extend(data)
            cursor += len(data)
            return off, len(data)

        wmfw_off, wmfw_len = append(prot[CSFW_WMFW])
        entries = [append(prot[name]) for _amp, name in CSFW_PROT]
        flags |= 0b01

    total_size = CSFW_DATA_OFFSET + len(blob)
    header = struct.pack("<4sIIIII", CSFW_MAGIC, PACK_VERSION, flags, total_size,
                         wmfw_off, wmfw_len)
    header += b"".join(struct.pack("<II", off, size) for off, size in entries)
    header += struct.pack("<II", 0, 0)  # reserved
    assert len(header) == CSFW_HEADER_SIZE
    return header + cal_table + bytes(blob)


def build_acfp(fw_root, pins):
    """Return the ACFP pack (64-byte placeholder when no ACDB files are present)."""
    acdb_dir = Path(fw_root) / "acdbdata"
    flags = 0
    blob = bytearray()
    entries = []
    cursor = ACFP_DATA_OFFSET
    for _name, rel, bit, magic_only in ACDB_BLOBS:
        path = acdb_dir / rel
        if not path.is_file():
            entries.append((0, 0))
            continue
        data = path.read_bytes()
        if magic_only:
            if not data.startswith(ACDB_MAGIC):
                die(f"{path}: does not start with {ACDB_MAGIC.decode()}")
        else:
            verify_pin(pins, f"audio/acdbdata/{rel}", data, str(path))
        flags |= bit
        pad = (-cursor) % 4
        if pad:
            blob.extend(b"\0" * pad)
            cursor += pad
        off = cursor
        blob.extend(data)
        cursor += len(data)
        entries.append((off, len(data)))

    total_size = ACFP_DATA_OFFSET + len(blob)
    header = struct.pack("<4sIII", ACFP_MAGIC, PACK_VERSION, flags, total_size)
    header += b"".join(struct.pack("<II", off, size) for off, size in entries)
    header += struct.pack("<IIII", 0, 0, 0, 0)  # reserved
    assert len(header) == ACFP_HEADER_SIZE
    return header + bytes(blob)


def write_atomic(path, data):
    tmp = path.with_name(path.name + ".tmp")
    try:
        tmp.write_bytes(data)
        os.replace(tmp, path)
    finally:
        tmp.unlink(missing_ok=True)


def build(fw_root, manifest, out_dir):
    """Build both packs into out_dir and return (csfw_bytes, acfp_bytes)."""
    pins = load_pins(manifest)
    csfw = build_csfw(fw_root, pins)
    acfp = build_acfp(fw_root, pins)
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    write_atomic(out_dir / CSFW_OUT, csfw)
    write_atomic(out_dir / ACFP_OUT, acfp)
    return csfw, acfp


def report(csfw, acfp):
    csfw_flags = struct.unpack_from("<I", csfw, 8)[0]
    acfp_flags = struct.unpack_from("<I", acfp, 8)[0]
    csfw_kind = ("placeholder" if csfw_flags == 0
                 else "pack(wmfw+wmdr=%d,cal=%d)" % (csfw_flags & 1, csfw_flags & 2))
    acfp_kind = ("placeholder" if acfp_flags == 0
                 else "pack(speaker=%d,handset=%d,global=%d,amdb=%d)"
                 % tuple((acfp_flags >> bit) & 1 for bit in range(4)))
    print(f"audio-fw: {OUT_DIR}/{CSFW_OUT} {len(csfw)} bytes flags=0x{csfw_flags:x} {csfw_kind}")
    print(f"audio-fw: {OUT_DIR}/{ACFP_OUT} {len(acfp)} bytes flags=0x{acfp_flags:x} {acfp_kind}")


# --------------------------------------------------------------------------------------------------
# Self-test: everything happens under a TemporaryDirectory, never in the workspace.
# --------------------------------------------------------------------------------------------------
def self_test():
    passes = 0

    def ok(condition, label):
        nonlocal passes
        if not condition:
            die("self-test failed: " + label)
        passes += 1
        print("  ok  " + label)

    def refused(fn, needle, label):
        nonlocal passes
        try:
            fn()
        except SystemExit as error:
            text = str(error)
            if needle not in text:
                die(f"self-test: {label} raised {text!r}, expected {needle!r}")
            passes += 1
            print("  ok  %s (refused: %s)" % (label, needle))
            return
        die("self-test: " + label + " was accepted, it must be refused")

    def manifest_lines(pairs):
        lines = ["# synthetic self-test manifest\n"]
        for key, data in pairs:
            lines.append(f"{key} | self-test | {hashlib.sha256(data).hexdigest()} | synthetic\n")
        return "".join(lines)

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)

        print("self-test: placeholder generation (empty firmware dir)")
        empty_fw = tmp / "empty-fw"
        empty_fw.mkdir()
        empty_manifest = tmp / "empty-manifest.txt"
        empty_manifest.write_text("# no firmware\n", encoding="utf-8")
        out0 = tmp / "out-placeholder"
        csfw, acfp = build(empty_fw, empty_manifest, out0)
        csfw = (out0 / CSFW_OUT).read_bytes()
        acfp = (out0 / ACFP_OUT).read_bytes()
        ok(len(csfw) == 128 and csfw[:4] == b"CSFW", "CSFW placeholder is 128 bytes, magic CSFW")
        ok(struct.unpack_from("<I", csfw, 4)[0] == 1 and
           struct.unpack_from("<I", csfw, 8)[0] == 0 and
           struct.unpack_from("<I", csfw, 12)[0] == 128,
           "CSFW placeholder header: version=1 flags=0 total_size=128")
        ok(struct.unpack_from("<II", csfw, 16) == (0, 0) and
           csfw[24:56] == b"\0" * 32 and csfw[56:64] == b"\0" * 8,
           "CSFW placeholder wmfw/amp offsets and reserved are zero")
        ok(csfw[64:128] == b"\0" * 64, "CSFW placeholder calibration table is all invalid zeros")
        ok(len(acfp) == 64 and acfp[:4] == b"ACFP", "ACFP placeholder is 64 bytes, magic ACFP")
        ok(struct.unpack_from("<I", acfp, 4)[0] == 1 and
           struct.unpack_from("<I", acfp, 8)[0] == 0 and
           struct.unpack_from("<I", acfp, 12)[0] == 64,
           "ACFP placeholder header: version=1 flags=0 total_size=64")
        ok(acfp[16:48] == b"\0" * 32 and acfp[48:64] == b"\0" * 16,
           "ACFP placeholder offsets and reserved are zero")

        print("self-test: real-pack generation (synthetic vendor fixtures)")
        ok([(amp, name) for amp, name in CSFW_CAL] ==
           [("BR", "cs35l41_cal_spk3.bin"), ("BL", "cs35l41_cal_spk4.bin"),
            ("TL", "cs35l41_cal_spk1.bin"), ("TR", "cs35l41_cal_spk2.bin")],
           "factory calibration mapping is BR<-spk3, BL<-spk4, TL<-spk1, TR<-spk2")
        ok([(name, rel, bit, magic) for name, rel, bit, magic in ACDB_BLOBS] ==
           [("speaker", "Forte/Forte_Speaker_cal.acdb", 1, False),
            ("handset", "Forte/Forte_Handset_cal.acdb", 2, False),
            ("global", "Forte/Forte_Global_cal.acdb", 4, True),
            ("amdb", "adsp_avs_config.acdb", 8, False)],
           "ACFP blob paths and bitmask match the kernel pack layout")
        fw = tmp / "fw"
        (fw / "cs35l41").mkdir(parents=True)
        (fw / "acdbdata" / "Forte").mkdir(parents=True)

        wmfw = b"WMFW" + b"\x11" * 27                       # 31 B -> next blob pads to 4
        prot = {
            "BR": b"WMDR" + b"B" * 3,                       # 7 B
            "BL": b"WMDR" + b"L" * 5,                       # 9 B
            "TL": b"WMDR" + b"T" * 7,                       # 11 B
            "TR": b"WMDR" + b"R" * 9,                       # 13 B
        }
        cal_values = {"BR": 9738, "BL": 9556, "TL": 9509, "TR": 9610}  # spk3, spk4, spk1, spk2
        (fw / "cs35l41" / CSFW_WMFW).write_bytes(wmfw)
        for amp, name in CSFW_PROT:
            (fw / "cs35l41" / name).write_bytes(prot[amp])
        for amp, name in CSFW_CAL:
            (fw / "cs35l41" / name).write_bytes(struct.pack("<I", cal_values[amp]))

        acdb = {
            "speaker": b"QCMSNDDB" + b"s" * 7,              # 15 B
            "handset": b"QCMSNDDB" + b"h" * 6,              # 14 B
            "global": b"QCMSNDDB" + b"g" * 9,               # 17 B
            "amdb": b"QCMSNDDB" + b"a" * 5,                 # 13 B
        }
        for _name, rel, _bit, _magic_only in ACDB_BLOBS:
            (fw / "acdbdata" / rel).write_bytes(acdb[_name])

        pairs = [(f"audio/cs35l41/{CSFW_WMFW}", wmfw)]
        pairs += [(f"audio/cs35l41/{name}", prot[amp]) for amp, name in CSFW_PROT]
        for name, rel, _bit, magic_only in ACDB_BLOBS:
            if not magic_only:
                pairs.append((f"audio/acdbdata/{rel}", acdb[name]))
        real_manifest = tmp / "manifest.txt"
        real_manifest.write_text(manifest_lines(pairs), encoding="utf-8")

        out1 = tmp / "out-real"
        build(fw, real_manifest, out1)
        csfw = (out1 / CSFW_OUT).read_bytes()
        acfp = (out1 / ACFP_OUT).read_bytes()

        # --- CSFW header + calibration table + blobs ---
        ok(csfw[:4] == b"CSFW", "CSFW magic at offset 0")
        version, flags, total, wmfw_off, wmfw_len = struct.unpack_from("<IIIII", csfw, 4)
        ok(version == 1 and flags == 0b11, "CSFW version=1 flags=0x3 (wmfw+wmdr and 4x cal)")
        ok(total == len(csfw), "CSFW total_size equals the file length")
        ok(wmfw_off >= 128 and wmfw_off % 4 == 0 and wmfw_len == len(wmfw) and
           csfw[wmfw_off:wmfw_off + wmfw_len] == wmfw,
           "CSFW wmfw offset is 4-aligned >=128 and the bytes round-trip")
        cal_expected = [(1, cal_values[amp], 23, 1) for amp, _name in CSFW_CAL]
        for index, expected in enumerate(cal_expected):
            got = struct.unpack_from("<IIII", csfw, CSFW_CAL_OFFSET + index * 16)
            ok(got == expected,
               f"CSFW cal[{index}] in gSurvey order = {expected}")
        ok(csfw[56:64] == b"\0" * 8, "CSFW reserved bytes are zero")
        for index, (amp, name) in enumerate(CSFW_PROT):
            off, size = struct.unpack_from("<II", csfw, 24 + index * 8)
            ok(off >= 128 and off % 4 == 0 and size == len(prot[amp]) and
               csfw[off:off + size] == prot[amp],
               f"CSFW amp[{index}] {amp} ({name}) offset/length/payload in kernel order")

        # --- ACFP header + blobs ---
        ok(acfp[:4] == b"ACFP", "ACFP magic at offset 0")
        version, flags, total = struct.unpack_from("<III", acfp, 4)
        ok(version == 1 and flags == 0b1111, "ACFP version=1 flags=0xf (all four blobs present)")
        ok(total == len(acfp), "ACFP total_size equals the file length")
        ok(acfp[48:64] == b"\0" * 16, "ACFP reserved bytes are zero")
        for index, (name, rel, bit, _magic_only) in enumerate(ACDB_BLOBS):
            off, size = struct.unpack_from("<II", acfp, 16 + index * 8)
            ok(off >= 64 and off % 4 == 0 and size == len(acdb[name]) and
               acfp[off:off + size] == acdb[name],
               f"ACFP {name} ({rel}) offset/length/payload round-trip")

        print("self-test: pinned inputs fail loudly")
        bad = tmp / "bad-fw"
        shutil.copytree(fw, bad)
        (bad / "cs35l41" / "BR-cs35l41-dsp1-spk-prot.bin").write_bytes(prot["BR"] + b"X")
        refused(lambda: build(bad, real_manifest, tmp / "out-bad-sha"), "SHA-256 mismatch",
                "a tampered CS35L41 blob")

        bad_cal = tmp / "bad-cal"
        shutil.copytree(fw, bad_cal)
        (bad_cal / "cs35l41" / "cs35l41_cal_spk3.bin").write_bytes(struct.pack("<I", 3999))
        refused(lambda: build(bad_cal, real_manifest, tmp / "out-bad-cal"), "outside 4000..20000",
                "an out-of-range calibration value")

        bad_global = tmp / "bad-global"
        shutil.copytree(fw, bad_global)
        (bad_global / "acdbdata/Forte/Forte_Global_cal.acdb").write_bytes(b"NOTACDB!" + b"g" * 9)
        refused(lambda: build(bad_global, real_manifest, tmp / "out-bad-global"), "QCMSNDDB",
                "an ACDB global without the QCMSNDDB magic")

    print("self-test: PASS (%d checks)" % passes)
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv == ["--self-test"]:
        return self_test()
    if argv:
        die("usage: build-dagu-audio-fw.py [--self-test]")
    csfw, acfp = build(FW_ROOT, MANIFEST, OUT_DIR)
    report(csfw, acfp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
