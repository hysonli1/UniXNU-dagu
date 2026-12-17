#!/usr/bin/env python3
"""Build the offline 47.00 GiB single-APFS-container image for UniXNU-dagu (`disk0`).

What this produces
------------------
One raw whole-disk image plus an Android sparse copy of it, laid out exactly as
`_work/modules/storage/single-apfs-design.md` §2.2 / §5.2 require:

    disk0 = 98,566,144 x 512 B sectors (12,320,768 x 4 KiB = 47.0000 GiB)
    LBA 0            Protective MBR (type 0xEE, 0x55AA)
    LBA 1            primary GPT header (first_usable=40, last_usable=total-34)
    LBA 2..33        primary GPT entries (128 x 128 B)
    LBA 34..39       4 KiB alignment padding (six all-zero sectors)
    LBA 40..         Partition 1 = Apple_APFS, start 40*512 = 20,480 B = 5*4096 B
                     (strictly 4 KiB aligned so every APFS 4 KiB block maps 1:1
                     onto a physical UFS 4 KiB LBA -- no read-modify-write)
    tail             backup GPT entries (total-33..total-2) + header (total-1)

Inside the single APFS container (nx_block_size=4096, nx_block_count=12,320,758,
reserve=0, quota=0) live exactly two volumes:

    disk0s1s1  OS    Role=SYSTEM (0x01), fs_index 0, original UUID preserved,
                     = 21H461 OS volume + offline-merged SystemOS (dyld cache, uid 0)
    disk0s1s2  Data  Role=NONE (0x0000), APFSX case-sensitive, mounted at /private/var

Pipeline (all four steps are gate-checked, never silently "succeeding"):
  1. convert the source `OS.dmg` to a temp UDRW raw, parse its GPT, copy the raw
     Apple_APFS byte stream to offset 20,480 B of a sparse 47 GiB target, and
     write both GPT copies with recomputed CRC32s;
  2. attach the target read-write (nomount) and `diskutil apfs resizeContainer`
     the partition to its final size, then prove `nx_block_count` really grew
     (the intermediate partition is 8 x 4 KiB short so the grow has room -- see
     `resize_note` in the manifest);
  3. delete the 29 `System/Cryptexes/OS/...` stub symlinks on the OS volume,
     `ditto` the whole SystemOS volume in, restore the OS `SystemVersion.plist`,
     and add `/private/preboot/Cryptexes/OS/{System,usr}` compatibility links;
  4. `diskutil apfs addVolume ... APFSX Data -nomount` (no `-role`, so
     `apfs_role == 0x0000` and `apfs_vfsops.c:2276`'s unencrypted-Data panic can
     never trigger), seed `/private/var` onto the Data volume, then export the
     Android sparse image with a full chunk-table self-check.

Ownership red line (`vm_unix.c:2551` needs `va_uid == 0` for the dyld cache)
---------------------------------------------------------------------------
Measured on this host (macOS, uid 501, no passwordless sudo):
  * `hdiutil attach` default (noowners): a file written through the mount lands
    on disk as uid=501 gid=20, and `chown 0:0` fails with EPERM;
  * `hdiutil attach -owners on`: identical result -- 501:20 on disk, EPERM on
    `chown 0:0`; re-attaching with `-owners on -readonly` reads it back as 501;
  * `ditto`, `ditto --preserve`, `cp -p` and `rsync -a` as non-root never land
    uid 0 either (and `ditto` even fails with EPERM on flagged files).
So a non-root process cannot produce uid-0 inodes on APFS, period. Therefore:
production builds (default) require uid 0 and fail closed with the exact `sudo`
command line to run; `--allow-nonroot-uid` exists only for /tmp structural
tests and records `uid_gate: "skipped_nonroot"` in the manifest.

Safety
------
* Never touches /Volumes/Data or any pre-existing mount: every attach passes
  `-nobrowse` plus an explicit `-mountpoint` under this run's /tmp work dir, and
  a device is only ever detached after `hdiutil info` confirms its `image-path`
  is this run's own image.
* Source IPSW DMGs, `package/` and `../UniXNU/` are read-only inputs.
* All temporary state lives in `<work-dir>` and is removed on exit (unless
  `--keep-work`).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib
from pathlib import Path

# ---------------------------------------------------------------------------
# Frozen geometry (must match package/drivers/UfsDisk/include/UfsDiskAbi.h)
# ---------------------------------------------------------------------------
SECTOR = 512
BLOCK4K = 4096
SECTORS_PER_BLOCK = BLOCK4K // SECTOR

DUID_DISK_BLOCKS_4K = 12_320_768            # 47.0000 GiB = 50,465,865,728 B
APFS_PART_FIRST_LBA = 40                    # 40 * 512 = 20,480 B = 5 * 4 KiB
APFS_PART_OFFSET = APFS_PART_FIRST_LBA * SECTOR
TAIL_RESERVE_SECTORS = 34                   # last_usable = total-34
BACKUP_ENTRIES_FROM_END = 33                # entries at total-33..total-2
APFS_TYPE_GUID = "7C3457EF-0000-11AA-AA11-00306543ECAC"
APFS_CONTAINER_GUID = "EF57347C-0000-11AA-AA11-00306543ECAC"
APFS_VOLUME_GUID = "41504653-0000-11AA-AA11-00306543ECAC"
GPT_ENTRY_BYTES = 128
GPT_ENTRY_COUNT = 128                       # 32 sectors

APFS_NX_MAGIC = b"NXSB"
NX_BLOCK_SIZE_OFF = 36
NX_BLOCK_COUNT_OFF = 40
NX_UUID_OFF = 72
NX_MAX_FS_OFF = 180

SPARSE_MAGIC = 0xED26FF3A
SPARSE_RAW, SPARSE_FILL, SPARSE_DONT_CARE = 0xCAC1, 0xCAC2, 0xCAC3
SPARSE_BLOCK = 4096
SPARSE_MAX_RAW_BLOCKS = 4096                # 16 MiB per RAW chunk
EDGE_BLOCKS = 4096                          # first/last 16 MiB are forced FILL(0)

OS_UUID = "04769D26-2CA0-4825-B443-E2E5F88300F2"
DYLD_CACHE_REL = "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"
SYSTEM_VERSION_REL = "System/Library/CoreServices/SystemVersion.plist"
PREBOOT_CRYPTEX_REL = "private/preboot/Cryptexes/OS"

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OS_DMG = REPO_ROOT / "out/ipsw/21H461/044-76040-038.dmg"
DEFAULT_SYSOS_DMG = REPO_ROOT / "out/ipsw/21H461/044-76034-038.dmg"
DEFAULT_SPARSE_DIR = REPO_ROOT.parent / "gen/img"

# Data-volume skeleton copied from ../UniXNU/scripts/make-data-seed.py, plus the
# AppGroup directory that the design calls out explicitly.
DATA_SKELETON_DIRS = (
    "keybags",
    "mobile/tmp",
    "mobile/Containers/Shared/AppGroup",
    "tmp",
    "run",
    "containers/Bundle",
    "containers/Data/System",
    "containers/Shared/SystemGroup",
    "containers/Temp",
)

SKIP_SETUP_PREFS = (
    # Same policy as ../UniXNU/scripts/seed-data-skip-setup.py (ios-sweet
    # tools/sweet-root-tweaks.py), plus the dagu --no-auto-dim keys.
    # Intentionally omit com.apple.migration.plist so first-boot datamigrator runs
    # SystemAppMigrator natively and installs the 29 /private/var/staged_system_apps
    # bundles into /private/var/containers/Bundle/Application/, while com.apple.purplebuddy
    # still suppresses Setup Assistant and MiniBuddy.
    ("com.apple.springboard",
     {"BKNoWatchdogs": True,
      "FBLaunchWatchdogExceptions": {"com.apple.purplebuddy": 100.0},
      "MCForceShowCloudConfigurationUI": False,
      "SBDisableAutoDim": True, "SBDontDimOrLockOnAC": True, "SBDisableIdleSleep": True}),
    ("com.apple.purplebuddy",
     {"SetupDone": True, "SetupFinishedAllSteps": True, "SetupVersion": 11,
      "setupMigratorVersion": 11, "daemonizeNeedsToRun": False}),
    ("com.apple.purplebuddy.notbackedup",
     {k: False for k in ("ShouldRunDiagnosticsMiniBuddy", "ShouldRunHSA2MiniBuddy",
                         "ShouldRunKeychainSyncMiniBuddy", "ShouldRunMesaMiniBuddy",
                         "ShouldRunPaymentMiniBuddy", "ShouldRunStandardMiniBuddy",
                         "SilentICDPUpgrade")}),
    ("com.apple.managedconfiguration.notbackedup",
     {"LockdownActivationIndicatesCloudConfigurationAvailable": False}),
    # scripts/dagu/seed-data-dagu-prefs.py: the deep-framebuffer switch this
    # board needs (quartzcore reads com.apple.backboardd, not backboardd).
    ("com.apple.backboardd",
     {"CAEnableDeepFramebuffer": False, "CAEnableFramebufferCompression": False,
      "CAEnableIOSurfaceCompression": False}),
)


class BuildError(RuntimeError):
    """Fail-closed error: nothing silently degrades."""


def log(message: str) -> None:
    print(f"[single-apfs] {message}", flush=True)


def run(cmd, *, capture=True, check=True, input_bytes=None):
    argv = [str(part) for part in cmd]
    log("run: " + " ".join(argv))
    proc = subprocess.run(argv, input=input_bytes,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.PIPE if capture else None)
    if check and proc.returncode != 0:
        detail = (proc.stderr or b"").decode("utf-8", "replace").strip()
        raise BuildError(f"command failed ({proc.returncode}): {' '.join(argv)}\n{detail}")
    return proc


# ---------------------------------------------------------------------------
# hdiutil / diskutil plumbing with hard safety rails
# ---------------------------------------------------------------------------
def hdiutil_images():
    out = subprocess.check_output(["hdiutil", "info", "-plist"])
    return plistlib.loads(out).get("images", [])


def whichever_image_owns(dev: str):
    for image in hdiutil_images():
        for entity in image.get("system-entities", []):
            if entity.get("dev-entry") == dev:
                return image.get("image-path")
    return None


ACTIVE_ATTACHES: list = []


class Attach:
    """One `hdiutil attach` handle. Detach only ever targets our own device."""

    def __init__(self, image_path: Path, entities, mountpoints):
        self.image_path = Path(image_path)
        self.entities = entities
        self.mountpoints = mountpoints
        self.whole_dev = None
        self.part_dev = None
        self.container_dev = None
        self.volumes = {}
        for entity in entities:
            dev, hint = entity.get("dev-entry"), (entity.get("content-hint") or "").upper()
            if not dev:
                continue
            if hint.startswith(APFS_VOLUME_GUID.upper()):
                self.volumes[dev] = entity
            elif hint.startswith(APFS_CONTAINER_GUID.upper()):
                self.container_dev = dev
            elif hint == "APPLE_APFS":
                self.part_dev = dev
            elif hint == "GUID_PARTITION_SCHEME":
                self.whole_dev = dev
        if not self.whole_dev:
            # A bare APFS container image (no GPT) exposes its whole-disk
            # entity without a content-hint at all; take the lowest disk node.
            plain = [str(entity.get("dev-entry")) for entity in entities
                     if str(entity.get("dev-entry", "")).startswith("/dev/disk")
                     and str(entity["dev-entry"])[len("/dev/disk"):].isdigit()]
            if plain:
                self.whole_dev = min(plain, key=lambda dev: int(dev[len("/dev/disk"):]))
        self.whole_dev = self.whole_dev or self.part_dev
        self.detached = False

    def volume_dev(self, index: int) -> str:
        """Volume dev for fs_index (diskNsK -> K-1 order of appearance)."""
        ordered = [dev for dev in self.volumes if "/dev/" in dev]
        ordered.sort(key=lambda d: int(d.rsplit("s", 1)[1]))
        if index >= len(ordered):
            raise BuildError(f"{self.image_path}: no APFS volume with fs_index {index}")
        return ordered[index]

    def detach(self, force_first=False):
        if self.detached or not self.whole_dev:
            return
        owner = whichever_image_owns(self.whole_dev)
        if owner is None or Path(owner).resolve() != self.image_path.resolve():
            # Our device is already gone (or never appeared); do not touch anything.
            self.detached = True
            return
        for attempt in range(5):
            cmd = ["hdiutil", "detach", self.whole_dev]
            if force_first and attempt >= 2:
                cmd.append("-force")
            proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if proc.returncode == 0:
                self.detached = True
                if self in ACTIVE_ATTACHES:
                    ACTIVE_ATTACHES.remove(self)
                log(f"detached {self.whole_dev} ({self.image_path.name})")
                return
            time.sleep(2 + attempt)
        raise BuildError(f"could not detach {self.whole_dev} ({self.image_path})")


def attach_image(image_path: Path, *, mountpoint: Path | None = None,
                 readonly=False, owners: bool | None = None, nomount=None) -> Attach:
    if mountpoint is not None:
        if not str(mountpoint).startswith("/tmp/") and not str(mountpoint).startswith("/private/tmp/"):
            raise BuildError(f"refusing mount point outside /tmp: {mountpoint}")
        mountpoint.mkdir(parents=True, exist_ok=True)
        if any(mountpoint.iterdir()):
            raise BuildError(f"mount point is not empty: {mountpoint}")
    want_nomount = mountpoint is None if nomount is None else nomount
    cmd = ["hdiutil", "attach", "-nobrowse", "-plist"]
    if want_nomount:
        cmd.append("-nomount")
    if readonly:
        cmd.append("-readonly")
    if image_path.suffix.lower() not in (".dmg", ".sparseimage", ".sparsebundle"):
        cmd += ["-imagekey", "diskimage-class=CRawDiskImage"]
    if owners is not None:
        cmd += ["-owners", "on" if owners else "off"]
    if mountpoint is not None:
        cmd += ["-mountpoint", str(mountpoint)]
    cmd.append(str(image_path))
    proc = None
    for attempt in range(4):
        attempt_cmd = list(cmd)
        if attempt and readonly and owners is not None:
            # DiskArbitration occasionally answers EAGAIN right after another
            # image was detached; ownership does not matter for a read-only
            # mount, so drop -owners and retry.
            index = attempt_cmd.index("-owners")
            del attempt_cmd[index:index + 2]
        proc = run(attempt_cmd, check=False)
        if proc.returncode == 0:
            break
        log(f"  hdiutil attach attempt {attempt + 1} failed: "
            f"{(proc.stderr or b'').decode('utf-8', 'replace').strip()}")
        time.sleep(2 + 2 * attempt)
    if proc is None or proc.returncode != 0:
        raise BuildError(f"hdiutil attach failed for {image_path}: "
                         f"{(proc.stderr or b'').decode('utf-8', 'replace').strip()}")
    payload = plistlib.loads(proc.stdout)
    entities = payload.get("system-entities", [])
    attach = Attach(image_path, entities, payload)
    if attach.whole_dev:
        ACTIVE_ATTACHES.append(attach)
    mounted = [(e.get("dev-entry"), e.get("mount-point")) for e in entities if e.get("mount-point")]
    for dev, point in mounted:
        if not (str(point).startswith("/tmp/") or str(point).startswith("/private/tmp/")):
            # Never allow our image to live under /Volumes (and never detach
            # anything that is not ours: this device is provably from our image).
            subprocess.run(["diskutil", "unmount", dev], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
            subprocess.run(["hdiutil", "detach", attach.whole_dev or dev],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            raise BuildError(f"image auto-mounted at {point}; unmounted {dev} and aborted "
                             "(no write happened on that path)")
    return attach


# ---------------------------------------------------------------------------
# GPT build / parse
# ---------------------------------------------------------------------------
def gpt_header(current_lba, backup_lba, first_usable, last_usable,
               entries_lba, entries_crc, disk_guid=None) -> bytes:
    header = bytearray(92)
    header[0:8] = b"EFI PART"
    struct.pack_into("<IIII", header, 8, 0x00010000, 92, 0, 0)
    struct.pack_into("<QQQQ", header, 24, current_lba, backup_lba, first_usable, last_usable)
    struct.pack_into("<16s", header, 56, (disk_guid or uuid.uuid4()).bytes_le)
    struct.pack_into("<QIII", header, 72, entries_lba, GPT_ENTRY_COUNT, GPT_ENTRY_BYTES, entries_crc)
    struct.pack_into("<I", header, 16, zlib.crc32(bytes(header)) & 0xFFFFFFFF)
    return bytes(header) + b"\x00" * (SECTOR - 92)


def gpt_entries(part_first_lba, part_last_lba, part_uuid=None, name="unixnu") -> bytes:
    entries = bytearray(GPT_ENTRY_COUNT * GPT_ENTRY_BYTES)
    entry = bytearray(GPT_ENTRY_BYTES)
    entry[0:16] = uuid.UUID(APFS_TYPE_GUID).bytes_le
    entry[16:32] = (part_uuid or uuid.uuid4()).bytes_le
    struct.pack_into("<QQQ", entry, 32, part_first_lba, part_last_lba, 0)
    encoded = name.encode("utf-16-le")
    entry[56:56 + len(encoded)] = encoded
    entries[0:GPT_ENTRY_BYTES] = entry
    return bytes(entries)


def protective_mbr(total_sectors) -> bytes:
    sector = bytearray(SECTOR)
    last = total_sectors - 1
    sector[446:462] = bytes([0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF,
                             0x01, 0x00, 0x00, 0x00,
                             last & 0xFF, (last >> 8) & 0xFF,
                             (last >> 16) & 0xFF, (last >> 24) & 0xFF])
    sector[510:512] = b"\x55\xaa"
    return bytes(sector)


def parse_gpt(handle) -> dict:
    """Parse+verify the primary GPT of an open binary file handle."""
    handle.seek(0)
    mbr = handle.read(SECTOR)
    handle.seek(SECTOR)
    raw = handle.read(92)
    if raw[0:8] != b"EFI PART":
        raise BuildError("source image has no GPT (EFI PART signature missing at LBA 1)")
    header_size = struct.unpack_from("<I", raw, 12)[0]
    header_crc = struct.unpack_from("<I", raw, 16)[0]
    if header_size < 92 or header_size > SECTOR:
        raise BuildError(f"source GPT header size {header_size} is invalid")
    handle.seek(SECTOR)
    full = bytearray(handle.read(header_size))
    struct.pack_into("<I", full, 16, 0)
    if zlib.crc32(bytes(full)) & 0xFFFFFFFF != header_crc:
        raise BuildError("source GPT header CRC32 mismatch")
    cur, bak, first_usable, last_usable = struct.unpack_from("<QQQQ", raw, 24)
    entries_lba = struct.unpack_from("<Q", raw, 72)[0]
    entry_count = struct.unpack_from("<I", raw, 80)[0]
    entry_size = struct.unpack_from("<I", raw, 84)[0]
    entries_crc = struct.unpack_from("<I", raw, 88)[0]
    if entry_count > 1024 or entry_size != GPT_ENTRY_BYTES:
        raise BuildError(f"source GPT entry geometry is unsupported "
                         f"({entry_count} x {entry_size} B)")
    handle.seek(entries_lba * SECTOR)
    table = handle.read(entry_count * entry_size)
    if zlib.crc32(table) & 0xFFFFFFFF != entries_crc:
        raise BuildError("source GPT entries CRC32 mismatch")
    parts = []
    for index in range(entry_count):
        entry = table[index * entry_size:(index + 1) * entry_size]
        if not any(entry[0:16]):
            continue
        parts.append({
            "index": index,
            "type": str(uuid.UUID(bytes_le=entry[0:16])).upper(),
            "uuid": str(uuid.UUID(bytes_le=entry[16:32])).upper(),
            "first_lba": struct.unpack_from("<Q", entry, 32)[0],
            "last_lba": struct.unpack_from("<Q", entry, 40)[0],
            "name": entry[56:56 + 72].decode("utf-16-le", "replace").rstrip("\x00"),
        })
    return {"mbr": mbr, "header": raw, "first_usable": first_usable,
            "last_usable": last_usable, "current_lba": cur, "backup_lba": bak,
            "parts": parts}


def nx_superblock_from(handle, offset: int) -> dict:
    handle.seek(offset)
    block = handle.read(BLOCK4K)
    if len(block) < BLOCK4K or block[32:36] != APFS_NX_MAGIC:
        raise BuildError(f"no APFS container (NXSB) at byte offset {offset}")
    return {
        "block_size": struct.unpack_from("<I", block, NX_BLOCK_SIZE_OFF)[0],
        "block_count": struct.unpack_from("<Q", block, NX_BLOCK_COUNT_OFF)[0],
        "uuid": str(uuid.UUID(bytes=block[NX_UUID_OFF:NX_UUID_OFF + 16])).upper(),
        "max_file_systems": struct.unpack_from("<I", block, NX_MAX_FS_OFF)[0],
    }


def sha256_of_file_slice(path: Path, offset: int, length: int, chunk=32 * 1024 * 1024) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        handle.seek(offset)
        left = length
        while left:
            data = handle.read(min(chunk, left))
            if not data:
                raise BuildError(f"short read from {path}")
            digest.update(data)
            left -= len(data)
    return digest.hexdigest()


# ---------------------------------------------------------------------------
# Step 1: LBA 34 -> LBA 40 re-layout with exact 512 B GPT
# ---------------------------------------------------------------------------
def prepare_source_raw(source: Path, work: Path, keep_scratch: bool) -> Path:
    """Return a raw (non-UDIF) file for `source`, converting it if needed."""
    with open(source, "rb") as handle:
        handle.seek(0, os.SEEK_END)
        size = handle.tell()
        handle.seek(max(0, size - 512))
        trailer = handle.read(512)
    if trailer[0:4] == b"koly":
        out = work / "os-src"
        log(f"converting {source.name} to UDRW raw (this reads ~{size / 2**30:.1f} GiB compressed)")
        run(["hdiutil", "convert", "-quiet", "-format", "UDRW", "-o", str(out), str(source)])
        raw = out.with_suffix(".dmg")
        if not raw.is_file():
            raise BuildError(f"hdiutil convert produced no output for {source}")
        return raw
    log(f"{source.name} is already a raw disk image; using it directly")
    return source


def layout_geometry(disk_blocks_4k: int) -> dict:
    total_sectors = disk_blocks_4k * SECTORS_PER_BLOCK
    first_usable = APFS_PART_FIRST_LBA
    last_usable = total_sectors - TAIL_RESERVE_SECTORS
    part_sectors = ((last_usable - APFS_PART_FIRST_LBA + 1) // SECTORS_PER_BLOCK) * SECTORS_PER_BLOCK
    part_blocks = part_sectors // SECTORS_PER_BLOCK
    return {
        "disk_blocks_4k": disk_blocks_4k,
        "disk_bytes": disk_blocks_4k * BLOCK4K,
        "total_sectors": total_sectors,
        "first_usable_lba": first_usable,
        "last_usable_lba": last_usable,
        "part_first_lba": APFS_PART_FIRST_LBA,
        "part_sectors": part_sectors,
        "part_blocks_4k": part_blocks,
        "part_last_lba": APFS_PART_FIRST_LBA + part_sectors - 1,
        "part_bytes": part_sectors * SECTOR,
        "backup_entries_lba": total_sectors - BACKUP_ENTRIES_FROM_END,
        "backup_header_lba": total_sectors - 1,
    }


def step1_relayout(source_raw: Path, target: Path, geom: dict) -> dict:
    log("step 1/5: GPT re-layout (source LBA 34 -> target LBA 40, 4 KiB aligned)")
    with open(source_raw, "rb") as handle:
        gpt = parse_gpt(handle)
    apfs = [part for part in gpt["parts"] if part["type"] == APFS_TYPE_GUID]
    if not apfs:
        raise BuildError("source GPT has no Apple_APFS partition")
    source_part = apfs[0]
    src_offset = source_part["first_lba"] * SECTOR
    src_bytes = (source_part["last_lba"] - source_part["first_lba"] + 1) * SECTOR
    with open(source_raw, "rb") as handle:
        nx = nx_superblock_from(handle, src_offset)
    if nx["block_size"] != BLOCK4K:
        raise BuildError(f"source APFS block size {nx['block_size']} != 4096")
    if nx["block_count"] * BLOCK4K != src_bytes:
        raise BuildError(f"source APFS container ({nx['block_count']} blocks) does not fill its "
                         f"partition ({src_bytes} B); unexpected OS.dmg layout")
    if nx["max_file_systems"] < 2:
        raise BuildError(f"source APFS container allows only {nx['max_file_systems']} volume(s); "
                         "the Data volume could never be added (need >= 2)")
    if source_part["first_lba"] % SECTORS_PER_BLOCK:
        log(f"note: source partition starts at LBA {source_part['first_lba']} "
            f"({source_part['first_lba'] * SECTOR} % 4096 = {source_part['first_lba'] * SECTOR % BLOCK4K} B) "
            "-> re-aligned to LBA 40")

    # Sparse target: full final size, payload copied at LBA 40 with zero skipping.
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists() and target.stat().st_size != geom["disk_bytes"]:
        raise BuildError(f"refusing to reuse {target} with unexpected size")
    with open(target, "wb") as out, open(source_raw, "rb") as src:
        out.truncate(geom["disk_bytes"])
        out.seek(APFS_PART_OFFSET)
        src.seek(src_offset)
        left = src_bytes
        chunk = 8 * 1024 * 1024
        while left:
            data = src.read(min(chunk, left))
            if not data:
                raise BuildError("short read while copying the APFS container")
            if any(data):
                out.write(data)
            else:
                out.seek(len(data), os.SEEK_CUR)
            left -= len(data)

    # Intermediate partition is 8 x 4 KiB short of final: `diskutil apfs
    # resizeContainer <part> <final bytes>` grows the partition *and* the
    # container in one verified operation (measured on macOS 25.x; asking for
    # the size the partition already has fails with err -69743).
    slack_blocks = 8
    grow_part_sectors = (geom["part_blocks_4k"] - slack_blocks) * SECTORS_PER_BLOCK
    entries = gpt_entries(APFS_PART_FIRST_LBA, APFS_PART_FIRST_LBA + grow_part_sectors - 1)
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
    with open(target, "r+b") as out:
        out.seek(0)
        out.write(protective_mbr(geom["total_sectors"]))
        out.seek(SECTOR)
        out.write(gpt_header(1, geom["backup_header_lba"], geom["first_usable_lba"],
                             geom["last_usable_lba"], 2, entries_crc))
        out.seek(2 * SECTOR)
        out.write(entries)
        out.seek(geom["backup_entries_lba"] * SECTOR)
        out.write(entries)
        out.seek(geom["backup_header_lba"] * SECTOR)
        out.write(gpt_header(geom["backup_header_lba"], 1, geom["first_usable_lba"],
                             geom["last_usable_lba"], geom["backup_entries_lba"], entries_crc))

    with open(target, "rb") as handle:
        check = parse_gpt(handle)
    entry = check["parts"][0]
    if entry["type"] != APFS_TYPE_GUID:
        raise BuildError("self-check: target partition 1 is not Apple_APFS")
    if entry["first_lba"] != APFS_PART_FIRST_LBA:
        raise BuildError("self-check: target partition does not start at LBA 40")
    if check["first_usable"] != geom["first_usable_lba"] or check["last_usable"] != geom["last_usable_lba"]:
        raise BuildError("self-check: target usable GPT bounds are wrong")
    with open(target, "rb") as handle:
        nx_target = nx_superblock_from(handle, APFS_PART_OFFSET)
    if nx_target["uuid"] != nx["uuid"] or nx_target["block_count"] != nx["block_count"]:
        raise BuildError("self-check: APFS container did not survive the LBA 40 relocation")
    log(f"  container {nx['uuid']} at LBA 40 (20,480 B = 5 x 4 KiB), "
        f"{src_bytes:,} B copied, target {geom['disk_bytes']:,} B")
    return {
        "source_part_first_lba": source_part["first_lba"],
        "source_part_bytes": src_bytes,
        "source_container_uuid": nx["uuid"],
        "source_container_blocks": nx["block_count"],
        "source_container_max_file_systems": nx["max_file_systems"],
        "source_apfs_sha256": sha256_of_file_slice(source_raw, src_offset, src_bytes),
        "intermediate_part_sectors": grow_part_sectors,
        "resize_note": (f"intermediate partition is {slack_blocks} x 4 KiB short of final; "
                        "diskutil grows partition+container to the exact final size"),
    }


# ---------------------------------------------------------------------------
# Step 2: grow the container in place, prove it really grew
# ---------------------------------------------------------------------------
def step2_resize(target: Path, geom: dict, ctx: dict) -> dict:
    log(f"step 2/5: grow APFS container to {geom['part_blocks_4k']:,} x 4 KiB blocks")
    before = nx_superblock_from(open(target, "rb"), APFS_PART_OFFSET)
    attach = attach_image(target, nomount=True)
    try:
        if not attach.part_dev:
            raise BuildError("attached target exposes no Apple_APFS partition device")
        final_bytes = geom["part_blocks_4k"] * BLOCK4K
        proc = run(["diskutil", "apfs", "resizeContainer", attach.part_dev, f"{final_bytes}b"],
                   check=False)
        output = (proc.stdout or b"").decode("utf-8", "replace") + \
                 (proc.stderr or b"").decode("utf-8", "replace")
        if proc.returncode != 0:
            raise BuildError(f"diskutil apfs resizeContainer failed:\n{output.strip()}")
        log("  diskutil: " + " | ".join(line.strip() for line in output.strip().splitlines()[-4:]))
    finally:
        attach.detach()

    after = nx_superblock_from(open(target, "rb"), APFS_PART_OFFSET)
    with open(target, "rb") as handle:
        gpt = parse_gpt(handle)
    part = gpt["parts"][0]
    part_blocks = (part["last_lba"] - part["first_lba"] + 1) // SECTORS_PER_BLOCK
    # Gate 1: real growth, not a diskutil "success" message.
    if after["block_count"] != geom["part_blocks_4k"]:
        raise BuildError(f"GATE1 failed: nx_block_count is {after['block_count']:,}, "
                         f"expected {geom['part_blocks_4k']:,} (diskutil lied)")
    if part_blocks * SECTORS_PER_BLOCK != part["last_lba"] - part["first_lba"] + 1:
        raise BuildError("GATE1 failed: partition length is not a whole number of 4 KiB blocks")
    if part_blocks != geom["part_blocks_4k"]:
        raise BuildError(f"GATE1 failed: partition is {part_blocks:,} blocks, "
                         f"expected {geom['part_blocks_4k']:,}")
    if after["uuid"] != before["uuid"]:
        raise BuildError("GATE1 failed: APFS container UUID changed during the grow")
    if part["first_lba"] != APFS_PART_FIRST_LBA:
        raise BuildError("GATE1 failed: partition start moved away from LBA 40")
    ctx["gates"].append({"id": "GATE1-container-grown", "ok": True,
                         "detail": {"blocks_before": before["block_count"],
                                    "blocks_after": after["block_count"],
                                    "part_last_lba": part["last_lba"],
                                    "container_uuid": after["uuid"]}})
    log(f"  GATE1 ok: {before['block_count']:,} -> {after['block_count']:,} blocks, "
        f"partition LBA {part['first_lba']}..{part['last_lba']}")
    return {"container_uuid": after["uuid"], "blocks_before": before["block_count"],
            "blocks_after": after["block_count"]}


# ---------------------------------------------------------------------------
# Step 3: merge SystemOS into the OS volume (pure 2-volume layout)
# ---------------------------------------------------------------------------
CRYPTEX_OS_STUB = "Cryptexes/OS"


def find_cryptex_os_stubs(mount: Path):
    """All symlinks whose target mentions Cryptexes/OS, minus the cryptex root."""
    stubs, kept = [], []
    cryptex_root = mount / "System/Cryptexes/OS"
    for dirpath, dirnames, filenames in os.walk(mount, followlinks=False):
        for name in list(dirnames) + filenames:
            path = Path(dirpath) / name
            if not path.is_symlink():
                continue
            target = os.readlink(path)
            if CRYPTEX_OS_STUB not in target:
                continue
            if path == cryptex_root:
                kept.append((str(path), target))
            else:
                stubs.append((str(path), target))
    return stubs, kept


def link_cryptex_compat(os_mount: Path) -> list:
    preboot = os_mount / PREBOOT_CRYPTEX_REL
    preboot.mkdir(parents=True, exist_ok=True)
    made = []
    for name in ("System", "usr"):
        link = preboot / name
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(f"../../../../{name}")
        made.append([str(link), os.readlink(link)])
    return made


def step3_merge(target: Path, sysos: Path, geom: dict, ctx: dict, *, owners: bool) -> dict:
    log("step 3/5: merge SystemOS into the OS volume")
    os_mount = ctx["mounts"] / "os"
    sysos_mount = ctx["mounts"] / "sysos"
    os_attach = attach_image(target, mountpoint=os_mount, owners=owners)
    sysos_attach = None
    try:
        vol = os_attach.volume_dev(0)
        log(f"  OS volume device {vol} mounted rw at {os_mount}")
        sysos_attach = attach_image(sysos, mountpoint=sysos_mount, readonly=True,
                                    owners=owners)
        if not (os_mount / "System").is_dir():
            raise BuildError(f"{os_mount} is not an OS volume (no System/)")
        if not (sysos_mount / "System").is_dir() or not (sysos_mount / "usr").is_dir():
            raise BuildError(f"{sysos_mount} is not a SystemOS volume (need System/ and usr/)")

        stubs, kept = find_cryptex_os_stubs(os_mount)
        if len(stubs) < 1:
            raise BuildError("no System/Cryptexes/OS stub symlinks found on the OS volume; "
                             "refusing to continue (would double-merge SystemOS)")
        for path, target_rel in stubs:
            Path(path).unlink()
        log(f"  removed {len(stubs)} Cryptexes/OS stub symlinks, kept {len(kept)} "
            f"cryptex-root/view links")

        version_path = os_mount / SYSTEM_VERSION_REL
        if not version_path.is_file():
            raise BuildError(f"OS volume has no {SYSTEM_VERSION_REL}")
        saved = version_path.read_bytes()
        saved_mode = stat.S_IMODE(version_path.stat().st_mode)
        (ctx["work"] / "SystemVersion.plist.os").write_bytes(saved)

        log(f"  ditto {sysos_mount} -> {os_mount}")
        proc = run(["ditto", str(sysos_mount) + "/", str(os_mount) + "/"], check=False)
        if proc.returncode != 0:
            raise BuildError("ditto SystemOS merge failed:\n"
                             + (proc.stderr or b"").decode("utf-8", "replace").strip()[:4000])

        version_path.parent.mkdir(parents=True, exist_ok=True)
        if version_path.is_symlink():
            version_path.unlink()
        version_path.write_bytes(saved)
        os.chmod(version_path, saved_mode)
        if os.geteuid() == 0:
            os.chown(version_path, 0, 0)

        compat = link_cryptex_compat(os_mount)

        # Gate 2: dyld cache present, no dangling Cryptexes/OS stubs left.
        dyld = os_mount / DYLD_CACHE_REL
        if not dyld.is_file():
            raise BuildError(f"GATE2 failed: {DYLD_CACHE_REL} missing after the merge")
        remaining, _ = find_cryptex_os_stubs(os_mount)
        if remaining:
            raise BuildError(f"GATE2 failed: {len(remaining)} Cryptexes/OS stubs still present, "
                             f"e.g. {remaining[0][0]}")
        if not (os_mount / "System/Cryptexes/OS").is_symlink():
            raise BuildError("GATE2 failed: System/Cryptexes/OS root link disappeared")
        uid = dyld.stat().st_uid
        if owners:
            if uid != 0:
                if ctx["allow_nonroot_uid"]:
                    log(f"  WARNING: dyld cache uid is {uid} (non-root build); "
                        "production image needs a root build for vm_unix.c:2551")
                else:
                    raise BuildError(f"GATE2 failed: {DYLD_CACHE_REL} has st_uid={uid}, "
                                     "vm_unix.c:2551 requires va_uid == 0 (run the builder with sudo)")
        ctx["gates"].append({"id": "GATE2-systemos-merged", "ok": True,
                             "detail": {"dyld_cache_uid": uid, "dyld_cache_gid": dyld.stat().st_gid,
                                        "stubs_removed": len(stubs), "app_links_kept": len(kept),
                                        "uid_gate": "checked" if uid == 0 else "skipped_nonroot"}})
        log(f"  GATE2 ok: dyld cache present (uid {uid}), 0 dangling stubs")
        return {"stubs_removed": len(stubs), "cryptex_links_kept": len(kept),
                "dyld_cache_uid": uid, "compat_links": compat}
    finally:
        if sysos_attach is not None:
            sysos_attach.detach()
        os_attach.detach()


# ---------------------------------------------------------------------------
# Step 4: APFSX Data volume in the same container + /private/var seed
# ---------------------------------------------------------------------------
def merge_pref(root: Path, name: str, values: dict) -> str:
    path = root / "mobile/Library/Preferences" / (name + ".plist")
    path.parent.mkdir(parents=True, exist_ok=True)
    data = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    data.update(values)
    path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY))
    os.chmod(path, 0o600)
    if os.geteuid() == 0:
        os.chown(path, 0, 0)
        os.chown(path.parent, 0, 0)
    return str(path)


def copy_tree(src: Path, dst: Path, skip_names=()):
    for child in sorted(src.iterdir()):
        if child.name in skip_names:
            continue
        target = dst / child.name
        if child.is_symlink():
            if target.is_symlink() or target.exists():
                target.unlink()
            target.symlink_to(os.readlink(child))
            continue
        if target.exists() or target.is_symlink():
            if target.is_symlink() or not target.is_dir():
                target.unlink()
        proc = run(["ditto", str(child), str(target)], check=False)
        if proc.returncode != 0:
            raise BuildError(f"ditto {child} -> {target} failed:\n"
                             + (proc.stderr or b"").decode("utf-8", "replace").strip()[:2000])


def step4_data_volume(target: Path, geom: dict, ctx: dict, args) -> dict:
    log("step 4/5: create APFSX Data volume (Role=0x0000) and seed /private/var")
    os_mount = ctx["mounts"] / "os"
    data_mount = ctx["mounts"] / "data"
    os_attach = attach_image(target, mountpoint=os_mount, owners=ctx["owners"])
    data_attach = None
    try:
        if not os_attach.container_dev:
            raise BuildError("no APFS container device on the target")
        container = os_attach.container_dev
        os_uuid_before = volume_uuid(container, 0)
        proc = run(["diskutil", "apfs", "addVolume", container, "APFSX", "Data", "-nomount"],
                   check=False)
        output = (proc.stdout or b"").decode("utf-8", "replace") + \
                 (proc.stderr or b"").decode("utf-8", "replace")
        if proc.returncode != 0:
            raise BuildError(f"diskutil apfs addVolume failed:\n{output.strip()}")
        new_dev = None
        for line in output.splitlines():
            if "Created new APFS Volume" in line:
                new_dev = line.strip().split()[-1]
        if new_dev and not new_dev.startswith("/dev/"):
            new_dev = "/dev/" + new_dev
        if not new_dev:
            # Fall back to the container's volume list: the Data volume is #2.
            volumes_now = volume_info(container)
            new_dev = "/dev/" + volumes_now[1]["dev"] if len(volumes_now) > 1 else None
        if not new_dev:
            raise BuildError("could not determine the new Data volume device")
        log(f"  created {new_dev} (APFSX, no role)")

        data_attach = VolumeMount(new_dev, data_mount)
        data_attach.mount(owners=ctx["owners"])

        volumes = volume_info(container)
        data_vol = volumes[1] if len(volumes) > 1 else None
        if data_vol is None:
            raise BuildError("GATE3 failed: Data volume not visible in the container")
        if data_vol["roles"] or data_vol["role"] != 0:
            raise BuildError(f"GATE3 failed: Data volume role is {data_vol['roles']!r}, "
                             "must stay 'No specific role' (0x0000) -- "
                             "apfs_vfsops.c:2276 unencrypted-Data panic")
        if not data_vol["case_sensitive"]:
            raise BuildError("GATE3 failed: Data volume is not case-sensitive (need APFSX)")
        if data_vol["name"] != "Data":
            raise BuildError(f"GATE3 failed: Data volume name is {data_vol['name']!r}")
        if volumes[0]["uuid"] != os_uuid_before:
            raise BuildError("GATE3 failed: OS volume UUID changed while adding Data")
        # The XNU mount patch (patches/xnu/dagu-single-apfs-mount.patch) authorises the
        # root volume by UUID, so a different source build must not slip through.
        os_uuid_matches_design = os_uuid_before == OS_UUID
        if not os_uuid_matches_design:
            message = (f"OS volume UUID is {os_uuid_before}, the design/XNU patch expects "
                       f"{OS_UUID}")
            if not args.allow_nonroot_uid:
                raise BuildError("GATE3 failed: " + message)
            log("  WARNING: " + message)

        # /private/var initial content -> Data volume root (XNU mounts it at /private/var).
        var_src = os_mount / "private/var"
        if not var_src.is_dir():
            raise BuildError(f"OS volume has no {var_src}")
        skip = () if args.include_staged_apps else ("staged_system_apps",)
        copy_tree(var_src, data_mount, skip_names=skip)
        if args.include_staged_apps:
            staged = var_src / "staged_system_apps"
            if staged.is_dir():
                log(f"  staged_system_apps included ({len(list(staged.iterdir()))} bundles)")
            staged_dst = data_mount / "staged_system_apps"
            if staged_dst.is_dir() and os.geteuid() == 0:
                for root_dir, dirs, files in os.walk(staged_dst):
                    for name in dirs + files:
                        try:
                            os.lchown(Path(root_dir) / name, 501, 501)
                        except OSError:
                            pass
                os.lchown(staged_dst, 501, 501)
                log("  staged_system_apps chowned to 501:501")
        for rel in DATA_SKELETON_DIRS:
            (data_mount / rel).mkdir(parents=True, exist_ok=True)
        (data_mount / "tmp").chmod(0o1777)
        prefs = []
        if args.skip_setup:
            for name, values in SKIP_SETUP_PREFS:
                prefs.append(merge_pref(data_mount, name, values))
            mobile = data_mount / "mobile"
            if mobile.is_dir() and os.geteuid() == 0:
                for root_dir, dirs, files in os.walk(mobile):
                    for name in dirs + files:
                        try:
                            os.lchown(Path(root_dir) / name, 501, 501)
                        except OSError:
                            pass
                os.lchown(mobile, 501, 501)
                log("  mobile tree chowned to 501:501")
            elif os.geteuid() != 0:
                log("  WARNING: non-root build; mobile tree stays uid 1000+ (production needs sudo)")

        # Gate 3 re-read straight from diskutil: role/uuid/case-sensitivity.
        volumes = volume_info(container)
        ctx["gates"].append({"id": "GATE3-data-volume", "ok": True,
                             "detail": {"container_uuid": volumes[0]["container_uuid"],
                                        "os_uuid": volumes[0]["uuid"],
                                        "os_role": volumes[0]["roles"],
                                        "os_uuid_matches_design": os_uuid_matches_design,
                                        "data_uuid": volumes[1]["uuid"],
                                        "data_role": volumes[1]["role"],
                                        "data_name": volumes[1]["name"],
                                        "data_case_sensitive": volumes[1]["case_sensitive"],
                                        "preferences": prefs}})
        log(f"  GATE3 ok: Data {volumes[1]['uuid']} role={volumes[1]['role']} "
            f"(no specific role), OS UUID unchanged")
        return {"os_uuid": volumes[0]["uuid"], "os_uuid_matches_design": os_uuid_matches_design,
                "os_role": volumes[0]["roles"], "data_uuid": volumes[1]["uuid"],
                "data_role": volumes[1]["role"], "container_uuid": volumes[1]["container_uuid"],
                "volume_devs": [volume["dev"] for volume in volumes],
                "preferences": prefs}
    finally:
        if data_attach is not None:
            data_attach.unmount()
        os_attach.detach()


class VolumeMount:
    """Mount one APFS volume at an explicit /tmp mount point."""

    def __init__(self, dev: str, mountpoint: Path):
        self.dev = dev
        self.mountpoint = mountpoint
        self.mounted = False

    def mount(self, *, owners: bool):
        if not str(self.mountpoint).startswith("/tmp/") and \
                not str(self.mountpoint).startswith("/private/tmp/"):
            raise BuildError(f"refusing mount point outside /tmp: {self.mountpoint}")
        self.mountpoint.mkdir(parents=True, exist_ok=True)
        if owners and os.geteuid() == 0:
            proc = run(["mount_apfs", "-o", "owners", self.dev, str(self.mountpoint)], check=False)
            if proc.returncode != 0:
                proc = run(["diskutil", "mount", "-mountOptions", "owners",
                            "-mountPoint", str(self.mountpoint), self.dev], check=False)
        else:
            proc = run(["diskutil", "mount", "-mountPoint", str(self.mountpoint), self.dev],
                       check=False)
        if proc.returncode != 0:
            raise BuildError(f"could not mount {self.dev} at {self.mountpoint}: "
                             + (proc.stderr or b"").decode("utf-8", "replace").strip())
        self.mounted = True
        log(f"  mounted {self.dev} at {self.mountpoint}")

    def unmount(self):
        if not self.mounted:
            return
        subprocess.run(["diskutil", "unmount", self.dev], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        self.mounted = False


def volume_info(container_dev: str) -> list:
    """Volumes of *our* container only (diskutil lists every container on the host)."""
    payload = plistlib.loads(run(["diskutil", "apfs", "list", "-plist", container_dev]).stdout)
    containers = payload.get("Containers") or []
    wanted = container_dev.split("/")[-1]
    ours = []
    for container in containers:
        reference = (container.get("ContainerReference") or "").split("/")[-1]
        stores = {str(store.get("DeviceIdentifier")).split("/")[-1]
                  for store in container.get("PhysicalStores") or []}
        if reference == wanted or wanted in stores:
            ours.append(container)
    if not ours:
        return []
    container = ours[0]
    container_uuid = str(container.get("APFSContainerUUID", "")).upper()
    volumes = []
    for volume in container.get("Volumes") or []:
        roles = volume.get("Roles") or []
        volumes.append({
            "dev": volume.get("DeviceIdentifier"),
            "uuid": str(volume.get("APFSVolumeUUID", "")).upper(),
            "name": volume.get("Name"),
            "roles": roles,
            "role": 0 if not roles else _ROLE_BITS.get(roles[0], -1),
            "case_sensitive": None,          # filled from the text listing below
            "container_uuid": container_uuid,
        })
    # The plist has no case-sensitivity field; the text listing does.
    text = run(["diskutil", "apfs", "list", container_dev], check=False).stdout.decode(
        "utf-8", "replace")
    for volume in volumes:
        marker = f"Volume {volume['dev']} "
        index = text.find(marker)
        if index < 0:
            continue
        block = text[index:index + 800]
        if "(Case-sensitive)" in block:
            volume["case_sensitive"] = True
        elif "(Case-insensitive)" in block:
            volume["case_sensitive"] = False
    return volumes


_ROLE_BITS = {"SYSTEM": 0x01, "PREBOOT": 0x02, "RECOVERY": 0x04, "VM": 0x08,
              "DATA": 0x40, "BASEBAND": 0x80, "UPDATE": 0xC0, "HARDWARE": 0x100,
              "BACKUP": 0x4000, "ENTERPRISE": 0x8000, "PRELOGIN": 0x10000}


def volume_uuid(container_dev: str, index: int) -> str:
    volumes = volume_info(container_dev)
    if index >= len(volumes):
        raise BuildError(f"no APFS volume #{index} on {container_dev}")
    return volumes[index]["uuid"]


# ---------------------------------------------------------------------------
# Step 5: Android sparse export + full self-check
# ---------------------------------------------------------------------------
def iter_source_regions(path: Path, total_blocks: int):
    """Yield ('zeros', offset, nblocks) / ('bytes', offset, data) using holes."""
    size = total_blocks * BLOCK4K
    batch_blocks = 4096
    with open(path, "rb") as handle:
        fd = handle.fileno()
        pos = 0
        while pos < size:
            # Skip an aligned sparse hole without reading it.
            try:
                data_start = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                data_start = size
            if data_start > pos:
                aligned = (min(data_start, size) // BLOCK4K) * BLOCK4K
                if aligned > pos:
                    yield ("zeros", pos, (aligned - pos) // BLOCK4K)
                    pos = aligned
                    continue
            take = min(batch_blocks, (size - pos) // BLOCK4K)
            data = os.pread(fd, take * BLOCK4K, pos)
            if len(data) != take * BLOCK4K:
                raise BuildError(f"short read at byte {pos} of {path}")
            yield ("bytes", pos, data)
            pos += take * BLOCK4K


def interior_fill_until(path: Path, total_blocks: int) -> int:
    """First block index at which DONT_CARE is safe on a dirty UFS partition.

    Every zero block inside the allocated APFS prefix -- zero-padded 4 KiB pages
    inside `dyld_shared_cache_arm64*`, Mach-O `__DATA` zero-fill pages, `xp_data`
    checkpoint ring holes, and `F_PUNCHHOLE` sparse extents -- MUST be written
    as `SPARSE_FILL(0)`. `fastboot flash` skips `SPARSE_DONT_CARE` blocks and
    leaves stale UFS bytes from prior partition layouts, breaking XNU's 16 KiB
    CodeDirectory SHA-256 check (`cs_native4k_prepare` -> EBADEXEC 85). Only the
    unallocated trailing container free space `[watermark, total_blocks - EDGE_BLOCKS)`
    may use `SPARSE_DONT_CARE`.
    """
    tail_fence = max(EDGE_BLOCKS, total_blocks - EDGE_BLOCKS)
    if tail_fence <= EDGE_BLOCKS:
        return tail_fence
    limit_bytes = tail_fence * BLOCK4K
    intervals = []
    has_hole = False
    with open(path, "rb") as handle:
        fd = handle.fileno()
        pos = 0
        while pos < limit_bytes:
            try:
                ds = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                has_hole = True
                break
            if ds >= limit_bytes:
                has_hole = True
                break
            if ds > pos:
                has_hole = True
            try:
                dh = os.lseek(fd, ds, os.SEEK_HOLE)
            except OSError:
                dh = limit_bytes
            if dh < limit_bytes:
                has_hole = True
            end = min(dh, limit_bytes)
            start_blk = ds // BLOCK4K
            end_blk = (end + BLOCK4K - 1) // BLOCK4K
            if end_blk > start_blk:
                intervals.append((start_blk, min(end_blk, tail_fence)))
            pos = dh

        if not intervals:
            return EDGE_BLOCKS
        if has_hole and intervals[-1][1] < tail_fence:
            return max(EDGE_BLOCKS, intervals[-1][1])

        batch = 1024
        for start_blk, end_blk in reversed(intervals):
            cur = end_blk
            while cur > start_blk:
                step = min(batch, cur - start_blk)
                base = cur - step
                chunk = os.pread(fd, step * BLOCK4K, base * BLOCK4K)
                for idx in range(step - 1, -1, -1):
                    if any(chunk[idx * BLOCK4K:(idx + 1) * BLOCK4K]):
                        return max(EDGE_BLOCKS, base + idx + 1)
                cur = base
    return EDGE_BLOCKS


def encode_sparse(source: Path, target: Path, total_blocks: int, zero_mode: str) -> dict:
    lead_fence = interior_fill_until(source, total_blocks)
    log(f"step 5/5: encode Android sparse image ({zero_mode}; FILL(0) forced up to block "
        f"{lead_fence:,} and last {EDGE_BLOCKS:,} blocks)")
    chunk_types = {SPARSE_RAW: 0, SPARSE_FILL: 0, SPARSE_DONT_CARE: 0}
    raw_blocks = 0
    cursor_block = 0
    chunks = 0
    pending = bytearray()
    pending_blocks = 0
    fill_run = 0
    dc_run = 0

    def flush_raw(out):
        nonlocal pending, pending_blocks, chunks
        if pending_blocks:
            out.write(struct.pack("<HHII", SPARSE_RAW, 0, pending_blocks,
                                 12 + len(pending)))
            out.write(pending)
            chunk_types[SPARSE_RAW] += pending_blocks
            chunks += 1
            pending = bytearray()
            pending_blocks = 0

    def flush_fill(out):
        nonlocal fill_run, chunks
        if fill_run:
            out.write(struct.pack("<HHII", SPARSE_FILL, 0, fill_run, 16))
            out.write(struct.pack("<I", 0))
            chunk_types[SPARSE_FILL] += fill_run
            chunks += 1
            fill_run = 0

    def flush_dc(out):
        nonlocal dc_run, chunks
        if dc_run:
            out.write(struct.pack("<HHII", SPARSE_DONT_CARE, 0, dc_run, 12))
            chunk_types[SPARSE_DONT_CARE] += dc_run
            chunks += 1
            dc_run = 0

    edge = EDGE_BLOCKS
    tail_fence = max(lead_fence, total_blocks - edge)
    target.parent.mkdir(parents=True, exist_ok=True)
    with open(target, "wb") as out:
        out.write(b"\x00" * 28)
        for kind, offset, payload in iter_source_regions(source, total_blocks):
            if kind == "zeros":
                count = payload
                start_block = offset // BLOCK4K
                # Split the hole at [0, lead_fence) (allocated prefix + leading 16 MiB)
                # and [tail_fence, total_blocks) (trailing 16 MiB), both forced FILL(0).
                left, right = start_block, start_block + count
                segments = []
                fence = min(right, lead_fence)
                if left < fence:
                    segments.append((left, fence, True))
                mid_start = max(left, lead_fence)
                mid_end = min(right, tail_fence)
                if mid_start < mid_end:
                    segments.append((mid_start, mid_end, False))
                tail_start = max(left, tail_fence)
                if tail_start < right:
                    segments.append((tail_start, right, True))
                for seg_start, seg_end, forced in segments:
                    flush_raw(out)
                    if forced or zero_mode == "fill":
                        flush_dc(out)
                        fill_run += seg_end - seg_start
                    else:
                        flush_fill(out)
                        dc_run += seg_end - seg_start
                cursor_block += count
                continue
            for index in range(0, len(payload), BLOCK4K):
                block = payload[index:index + BLOCK4K]
                block_index = cursor_block
                cursor_block += 1
                forced_fill = block_index < lead_fence or block_index >= tail_fence
                if not any(block):
                    flush_raw(out)
                    if forced_fill or zero_mode == "fill":
                        flush_dc(out)
                        fill_run += 1
                    else:
                        flush_fill(out)
                        dc_run += 1
                    continue
                flush_fill(out)
                flush_dc(out)
                pending += block
                pending_blocks += 1
                raw_blocks += 1
                if pending_blocks == SPARSE_MAX_RAW_BLOCKS:
                    flush_raw(out)
        flush_raw(out)
        flush_fill(out)
        flush_dc(out)
        if cursor_block != total_blocks:
            raise BuildError(f"sparse scan covered {cursor_block:,} blocks, "
                             f"expected {total_blocks:,}")
        out.seek(0)
        out.write(struct.pack("<IHHHHIIII", SPARSE_MAGIC, 1, 0, 28, 12,
                              SPARSE_BLOCK, total_blocks, chunks, 0))
    return {"total_blocks": total_blocks, "total_chunks": chunks,
            "fill_watermark_block": lead_fence,
            "raw_blocks": chunk_types[SPARSE_RAW],
            "fill_blocks": chunk_types[SPARSE_FILL],
            "dont_care_blocks": chunk_types[SPARSE_DONT_CARE],
            "chunks_by_type": {"raw": chunk_types[SPARSE_RAW],
                               "fill": chunk_types[SPARSE_FILL],
                               "dont_care": chunk_types[SPARSE_DONT_CARE]},
            "bytes": target.stat().st_size}


def sha256_region(path: Path, offset: int, length: int) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        handle.seek(offset)
        left = length
        while left:
            data = handle.read(min(8 * 1024 * 1024, left))
            if not data:
                raise BuildError("short read during sparse verification")
            digest.update(data)
            left -= len(data)
    return digest.hexdigest()


def region_is_zero(path: Path, offset: int, length: int) -> bool:
    with open(path, "rb") as handle:
        handle.seek(offset)
        left = length
        while left:
            data = handle.read(min(8 * 1024 * 1024, left))
            if not data:
                raise BuildError("short read during sparse verification")
            if any(data):
                return False
            left -= len(data)
    return True


def verify_sparse(sparse: Path, source: Path, total_blocks: int, zero_mode: str) -> dict:
    size = sparse.stat().st_size
    header = sparse.read_bytes()[:28] if size >= 28 else b""
    if len(header) < 28:
        raise BuildError("sparse file is smaller than its header")
    magic, major, minor, file_hdr, chunk_hdr, block_size, total_blks, total_chunks, _ = \
        struct.unpack("<IHHHHIIII", header)
    if magic != SPARSE_MAGIC or major != 1 or file_hdr != 28 or chunk_hdr != 12:
        raise BuildError("sparse header is malformed")
    if block_size != SPARSE_BLOCK:
        raise BuildError(f"sparse block size {block_size} != 4096")
    if total_blks != total_blocks:
        raise BuildError(f"GATE5 failed: sparse declares {total_blks:,} blocks, "
                         f"expected {total_blocks:,}")

    lead_fence = interior_fill_until(source, total_blocks)
    tail_fence = max(lead_fence, total_blocks - EDGE_BLOCKS)
    seen_blocks = 0
    seen_chunks = 0
    counts = {SPARSE_RAW: 0, SPARSE_FILL: 0, SPARSE_DONT_CARE: 0}
    with open(sparse, "rb") as handle:
        handle.seek(28)
        while True:
            raw = handle.read(12)
            if not raw:
                break
            if len(raw) < 12:
                raise BuildError("truncated sparse chunk header")
            ctype, _, cblocks, csize = struct.unpack("<HHII", raw)
            if ctype not in counts:
                raise BuildError(f"unexpected sparse chunk type {ctype:#x}")
            body = handle.read(csize - 12)
            if len(body) != csize - 12:
                raise BuildError("truncated sparse chunk payload")
            offset = seen_blocks * BLOCK4K
            length = cblocks * BLOCK4K
            if ctype == SPARSE_RAW:
                if csize != 12 + length or cblocks > SPARSE_MAX_RAW_BLOCKS:
                    raise BuildError("RAW chunk has a bad size")
                if sha256_region(sparse, handle.tell() - len(body), length) != \
                        sha256_region(source, offset, length):
                    raise BuildError(f"GATE5 failed: RAW chunk at block {seen_blocks:,} "
                                     "does not match the source image")
            else:
                if csize != (12 + 4 if ctype == SPARSE_FILL else 12):
                    raise BuildError("zero chunk has a bad size")
                if ctype == SPARSE_FILL and struct.unpack("<I", body)[0] != 0:
                    raise BuildError("FILL chunk does not carry the value 0")
                if not region_is_zero(source, offset, length):
                    raise BuildError(f"GATE5 failed: chunk at block {seen_blocks:,} claims zeros "
                                     "but the source image has data there")
                if zero_mode == "fill" and ctype == SPARSE_DONT_CARE:
                    raise BuildError("DONT_CARE chunk in --zero-mode fill")
                if ctype == SPARSE_DONT_CARE:
                    # Zero blocks anywhere in the allocated APFS prefix [0, lead_fence)
                    # or the trailing 16 MiB GPT edge [tail_fence, total_blocks) MUST be
                    # FILL(0): DONT_CARE leaves stale UFS bytes inside zero-padded file
                    # pages (e.g. dyld_shared_cache_arm64 -> EBADEXEC 85).
                    lead_bytes = lead_fence * BLOCK4K
                    tail_start = tail_fence * BLOCK4K
                    if offset < lead_bytes or offset + length > tail_start:
                        raise BuildError(f"DONT_CARE chunk at block {seen_blocks:,} intersects "
                                         f"allocated prefix [0, {lead_fence:,}) or trailing 16 MiB edge")
            counts[ctype] += cblocks
            seen_blocks += cblocks
            seen_chunks += 1
    if seen_blocks != total_blocks:
        raise BuildError(f"GATE5 failed: chunks cover {seen_blocks:,} blocks, "
                         f"expected {total_blocks:,}")
    if seen_chunks != total_chunks:
        raise BuildError(f"GATE5 failed: header declares {total_chunks} chunks, found {seen_chunks}")
    if counts[SPARSE_RAW] + counts[SPARSE_FILL] + counts[SPARSE_DONT_CARE] != total_blocks:
        raise BuildError("GATE5 failed: chunk block accounting does not close")
    return {"verified": True, "total_chunks": seen_chunks, "block_size": block_size,
            "fill_watermark_block": lead_fence,
            "chunks_by_type": {hex(k): v for k, v in counts.items()}}


# ---------------------------------------------------------------------------
# Orchestration
# ---------------------------------------------------------------------------
def preflight(args) -> None:
    needed = ["hdiutil", "diskutil", "ditto"]
    missing = [tool for tool in needed if shutil.which(tool) is None]
    if missing:
        raise BuildError(f"missing tools: {', '.join(missing)}")
    if not args.os_dmg.is_file():
        raise BuildError(f"--os-dmg not found: {args.os_dmg}")
    if not args.sysos_dmg.is_file():
        raise BuildError(f"--sysos-dmg not found: {args.sysos_dmg}")
    if args.disk_blocks_4k < 1024:
        raise BuildError("--disk-blocks-4k is implausibly small")
    if args.zero_mode not in ("dontcare", "fill"):
        raise BuildError("--zero-mode must be dontcare or fill")
    for path in (args.out_raw, args.out_sparse, args.out_manifest):
        if path.exists() and not args.force:
            raise BuildError(f"refusing to overwrite {path} (use --force)")
    if os.geteuid() != 0 and not args.allow_nonroot_uid:
        command = "sudo python3 " + " ".join(
            [str(Path(sys.argv[0]).resolve())] + sys.argv[1:])
        raise BuildError(
            "this builder must run as root: the merged dyld_shared_cache_arm64 must be\n"
            "  uid 0 on disk (vm_unix.c:2551 requires va_uid == 0), and a measured\n"
            "  non-root hdiutil mount can only land uid 501 (both noowners and\n"
            "  '-owners on', chown 0:0 -> EPERM). Re-run:\n\n    " + command +
            "\n\n  (or pass --allow-nonroot-uid for a throwaway /tmp structural test)")


def main(argv=None) -> int:
    stamp = time.strftime("%Y%m%d-%H%M%S")
    default_base = DEFAULT_SPARSE_DIR / f"unixnu-single-apfs-47g-{stamp}"
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--os-dmg", type=Path, default=DEFAULT_OS_DMG,
                        help="source OS disk image (default: %(default)s)")
    parser.add_argument("--sysos-dmg", type=Path, default=DEFAULT_SYSOS_DMG,
                        help="source SystemOS disk image (default: %(default)s)")
    parser.add_argument("--out-raw", type=Path,
                        default=Path(str(default_base) + ".raw"))
    parser.add_argument("--out-sparse", type=Path,
                        default=Path(str(default_base) + ".sparse.img"))
    parser.add_argument("--out-manifest", type=Path,
                        default=Path(str(default_base) + ".json"))
    parser.add_argument("--zero-mode", choices=("dontcare", "fill"), default="dontcare")
    parser.add_argument("--disk-blocks-4k", type=int, default=DUID_DISK_BLOCKS_4K)
    parser.add_argument("--skip-setup", action="store_true",
                        help="inject the skip-Setup / --no-auto-dim preferences")
    parser.add_argument("--include-staged-apps", action="store_true",
                        help="also copy /private/var/staged_system_apps onto the Data volume")
    parser.add_argument("--allow-nonroot-uid", action="store_true",
                        help="run the structural pipeline without root (tests only; the "
                             "resulting image is NOT flashable)")
    parser.add_argument("--work-dir", type=Path, default=None,
                        help="scratch directory (default: fresh /tmp/dagu-single-apfs-<pid>-*)")
    parser.add_argument("--keep-work", action="store_true")
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args(argv)

    geom = layout_geometry(args.disk_blocks_4k)
    work = args.work_dir or Path(tempfile.mkdtemp(
        prefix=f"dagu-single-apfs-{os.getpid()}-", dir="/tmp"))
    work.mkdir(parents=True, exist_ok=True)
    ctx = {"work": work, "mounts": work / "mnt", "gates": [],
           "allow_nonroot_uid": args.allow_nonroot_uid,
           "owners": os.geteuid() == 0}
    ctx["mounts"].mkdir(parents=True, exist_ok=True)
    started = time.time()

    report = {
        "generator": "scripts/dagu/build-single-apfs-image.py",
        "euid": os.geteuid(),
        "started": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "geometry": geom,
        "inputs": {"os_dmg": str(args.os_dmg), "sysos_dmg": str(args.sysos_dmg)},
        "options": {"zero_mode": args.zero_mode, "skip_setup": args.skip_setup,
                    "include_staged_apps": args.include_staged_apps,
                    "allow_nonroot_uid": args.allow_nonroot_uid},
        "gates": ctx["gates"],
        "preflight": {
            "root": os.geteuid() == 0,
            "uid_gate": "checked" if os.geteuid() == 0 else "skipped_nonroot",
        },
    }
    exit_code = 0
    try:
        preflight(args)
        log(f"work dir {work}")
        log(f"geometry: {geom['disk_blocks_4k']:,} x 4 KiB = {geom['disk_bytes']:,} B, "
            f"partition {geom['part_blocks_4k']:,} blocks "
            f"(LBA {geom['part_first_lba']}..{geom['part_last_lba']})")

        ctx["work"].mkdir(parents=True, exist_ok=True)
        source_raw = prepare_source_raw(args.os_dmg, ctx["work"], args.keep_work)
        report["step1"] = step1_relayout(source_raw, args.out_raw, geom)
        if not args.keep_work and source_raw != args.os_dmg:
            try:
                source_raw.unlink()
            except OSError:
                pass
        report["step2"] = step2_resize(args.out_raw, geom, ctx)
        report["step3"] = step3_merge(args.out_raw, args.sysos_dmg, geom, ctx,
                                      owners=ctx["owners"])
        report["step4"] = step4_data_volume(args.out_raw, geom, ctx, args)
        # Final read-only proof: exactly two volumes in one container, right roles.
        attach = attach_image(args.out_raw, nomount=True, readonly=True)
        try:
            volumes = volume_info(attach.container_dev)
        finally:
            attach.detach()
        if len(volumes) != 2:
            raise BuildError(f"GATE4 failed: container holds {len(volumes)} volumes, expected 2")
        if volumes[1]["roles"] or volumes[1]["role"] != 0 or not volumes[1]["case_sensitive"]:
            raise BuildError("GATE4 failed: Data volume role/case-sensitivity is wrong")
        if volumes[0]["uuid"] != report["step4"]["os_uuid"]:
            raise BuildError("GATE4 failed: OS volume UUID changed after the Data volume was added")
        if volumes[1]["uuid"] != report["step4"]["data_uuid"]:
            raise BuildError("GATE4 failed: Data volume UUID changed after creation")
        ctx["gates"].append({"id": "GATE4-two-volumes", "ok": True,
                             "detail": {"volumes": volumes}})
        log(f"  GATE4 ok: {len(volumes)} volumes share container {volumes[0]['container_uuid']}")

        report["sparse"] = encode_sparse(args.out_raw, args.out_sparse,
                                         args.disk_blocks_4k, args.zero_mode)
        report["sparse_check"] = verify_sparse(args.out_sparse, args.out_raw,
                                              args.disk_blocks_4k, args.zero_mode)
        ctx["gates"].append({"id": "GATE5-sparse-verified", "ok": True,
                             "detail": report["sparse_check"]})
        log("  GATE5 ok: every chunk re-read and matched against the raw image")

        report["outputs"] = {
            "raw": {"path": str(args.out_raw), "bytes": args.out_raw.stat().st_size},
            "sparse": {"path": str(args.out_sparse), "bytes": args.out_sparse.stat().st_size},
            "manifest": str(args.out_manifest),
        }
        report["duration_seconds"] = round(time.time() - started, 1)
        report["ok"] = True
        args.out_manifest.parent.mkdir(parents=True, exist_ok=True)
        args.out_manifest.write_text(json.dumps(report, indent=2) + "\n")
        sudo_uid = os.environ.get("SUDO_UID")
        sudo_gid = os.environ.get("SUDO_GID")
        for artifact in (args.out_raw, args.out_sparse, args.out_manifest):
            try:
                os.chmod(artifact, 0o644)
                if sudo_uid and sudo_gid:
                    os.chown(artifact, int(sudo_uid), int(sudo_gid))
            except OSError:
                pass
        log(f"manifest written to {args.out_manifest}")
        print()
        print("=" * 78)
        print(f"fastboot flash unixnu {args.out_sparse}")
        print("WARNING: this image is for the `unixnu` partition ONLY.")
        print("         NEVER flash it to `userdata`, `boot_*` or any Android partition.")
        print("=" * 78)
        return exit_code
    except BuildError as error:
        report["ok"] = False
        report["error"] = str(error)
        report["duration_seconds"] = round(time.time() - started, 1)
        args.out_manifest.parent.mkdir(parents=True, exist_ok=True)
        try:
            args.out_manifest.write_text(json.dumps(report, indent=2) + "\n")
        except OSError:
            pass
        print(f"[single-apfs] FAILED: {error}", file=sys.stderr)
        return 2
    finally:
        # Make sure nothing of ours stays mounted, ever: only self-registered
        # devices from this run, and only after `hdiutil info` proves ownership.
        for attach in reversed(list(ACTIVE_ATTACHES)):
            try:
                attach.detach()
            except BuildError as error:
                print(f"[single-apfs] WARNING: {error}", file=sys.stderr)
        if not args.keep_work:
            shutil.rmtree(work, ignore_errors=True)


def _sigterm(signum, frame):
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, _sigterm)
    sys.exit(main())
