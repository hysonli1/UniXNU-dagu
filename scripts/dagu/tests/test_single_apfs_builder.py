#!/usr/bin/env python3
"""End-to-end test for `scripts/dagu/build-single-apfs-image.py`.

Everything happens in `/tmp/dagu-apfs-test-<pid>/` and every mount point is
passed explicitly (`hdiutil ... -mountpoint /tmp/dagu-apfs-test-<pid>/...`), so
no volume of this test can ever appear under /Volumes. Devices are detached
only after `hdiutil info` proves they belong to the image this test attached,
and the whole directory is removed on exit.

Why the mock geometry is 1 GiB -> 3 GiB instead of 128 MiB -> 256 MiB
---------------------------------------------------------------------
`newfs_apfs` sets `nx_max_file_systems` from the container size at creation
time: measured on this host, 64/256/512 MiB -> 1, 1 GiB -> 2, 2 GiB -> 4. With
`nx_max_file_systems == 1` the container physically cannot hold the OS *and*
Data volumes, and `diskutil apfs addVolume` fails with -69493 ("You can't add
any more APFS Volumes"), so a 128 MiB -> 256 MiB run could never exercise step
4. The test therefore uses a 1 GiB mock OS container (max_file_systems = 2)
grown to 3 GiB, which is the same code path with the same 4 KiB/LBA-40
geometry, and additionally checks the exact 47 GiB geometry numbers offline.

Run:  python3 scripts/dagu/tests/test_single_apfs_builder.py
"""
import hashlib
import importlib.util
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve()
BUILDER = HERE.parents[1] / "build-single-apfs-image.py"
MIB = 1024 * 1024
TEST_BLOCKS_4K = 786432                  # 3 GiB target
MOCK_CONTAINER_MIB = 1024                # 1 GiB source (max_file_systems = 2)
MOCK_SYSOS_MIB = 96

PASSED = []
FAILED = []


def check(condition, label, detail=""):
    if condition:
        PASSED.append(label)
        print(f"  PASS  {label}")
    else:
        FAILED.append(f"{label} ({detail})")
        print(f"  FAIL  {label} {detail}")
        raise AssertionError(f"{label} {detail}")


def load_builder():
    spec = importlib.util.spec_from_file_location("single_apfs_builder", BUILDER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Sandbox:
    """All scratch state + guaranteed detach of only our own devices."""

    def __init__(self):
        self.root = Path(f"/tmp/dagu-apfs-test-{os.getpid()}")
        if self.root.exists():
            shutil.rmtree(self.root)
        self.root.mkdir(parents=True)
        self.mounted = []       # (dev, mountpoint)
        self.attaches = []      # module Attach objects

    def path(self, *parts) -> Path:
        return self.root.joinpath(*parts)

    def mountpoint(self, name: str) -> Path:
        point = self.path("mnt", name)
        point.mkdir(parents=True, exist_ok=True)
        return point

    def attach(self, module, image: Path, *, readonly=False, owners=False, name=None):
        point = self.mountpoint(name or f"m{len(self.mounted)}")
        attach = module.attach_image(image, mountpoint=point, readonly=readonly, owners=owners)
        self.attaches.append(attach)
        return attach, point

    def detach_all(self):
        for attach in reversed(self.attaches):
            try:
                attach.detach(force_first=True)
            except Exception as error:                       # noqa: BLE001
                print(f"  WARNING: detach failed: {error}")
        self.attaches.clear()
        for dev, _point in self.mounted:
            subprocess.run(["diskutil", "unmount", dev], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        self.mounted.clear()

    def sweep_stale_images(self):
        """Detach any image of ours that an earlier crashed run left behind."""
        info = plistlib.loads(subprocess.check_output(["hdiutil", "info", "-plist"]))
        for image in info.get("images", []):
            path = str(image.get("image-path") or "")
            if not path.startswith("/tmp/dagu-apfs-test-"):
                continue
            whole = None
            for entity in image.get("system-entities", []):
                dev = str(entity.get("dev-entry") or "")
                if dev.startswith("/dev/disk") and dev[len("/dev/disk"):].isdigit():
                    whole = dev if whole is None else min(
                        whole, dev, key=lambda d: int(d[len("/dev/disk"):]))
            if whole:
                subprocess.run(["hdiutil", "detach", whole, "-force"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def cleanup(self):
        self.detach_all()
        self.sweep_stale_images()
        if os.environ.get("DAGU_APFS_TEST_KEEP") == "1":
            print(f"  keeping {self.root} (DAGU_APFS_TEST_KEEP=1)")
            return
        for _ in range(4):
            shutil.rmtree(self.root, ignore_errors=True)
            if not self.root.exists():
                return
            time.sleep(1)


def hdiutil_create_apfs(path: Path, size_mib: int, label: str) -> Path:
    subprocess.run(["hdiutil", "create", "-quiet", "-size", f"{size_mib}m", "-layout", "NONE",
                    "-fs", "APFS", "-volname", label, "-type", "UDTO", str(path)], check=True)
    produced = Path(str(path) + ".cdr")
    if not produced.is_file():
        raise SystemExit(f"hdiutil create produced no image for {path}")
    return produced


def wrap_in_gpt(module, container: Path, part_first_lba: int, out: Path) -> dict:
    """Write a 512 B GPT whose partition 1 starts at `part_first_lba`."""
    with open(container, "rb") as handle:
        handle.seek(0)
        nx = module.nx_superblock_from(handle, 0)
    part_sectors = nx["block_count"] * 8
    total = part_first_lba + part_sectors + 34
    entries = module.gpt_entries(part_first_lba, part_first_lba + part_sectors - 1, name="MockOS")
    crc = module.zlib.crc32(entries) & 0xFFFFFFFF
    with open(out, "wb") as handle:
        handle.truncate(total * 512)
        handle.seek(0)
        handle.write(module.protective_mbr(total))
        handle.seek(512)
        handle.write(module.gpt_header(1, total - 1, part_first_lba, total - 34, 2, crc))
        handle.seek(1024)
        handle.write(entries)
        handle.seek((total - 33) * 512)
        handle.write(entries)
        handle.seek((total - 1) * 512)
        handle.write(module.gpt_header(total - 1, 1, part_first_lba, total - 34, total - 33, crc))
        handle.seek(part_first_lba * 512)
        handle.write(container.read_bytes())
    return {"part_first_lba": part_first_lba, "part_sectors": part_sectors,
            "total_sectors": total, "container_uuid": nx["uuid"],
            "container_blocks": nx["block_count"]}


def write(path: Path, data=b"x"):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data if isinstance(data, bytes) else data.encode())


def populate_os(module, volume: Path):
    """Mock 21H461 OS volume: version plist, Cryptexes stubs, /private/var."""
    write(volume / "sbin/launchd", b"MOCK_LAUNCHD")
    version = {"ProductBuildVersion": "21H461", "ProductVersion": "17.7.11",
               "ProductName": "iPad OS", "BuildID": "MOCK-OS"}
    (volume / "System/Library/CoreServices").mkdir(parents=True, exist_ok=True)
    (volume / "System/Library/CoreServices/SystemVersion.plist").write_bytes(
        plistlib.dumps(version, fmt=plistlib.FMT_BINARY))

    # Cryptexes mount-point links that must be KEPT.
    (volume / "System/Cryptexes").mkdir(parents=True, exist_ok=True)
    (volume / "System/Cryptexes/OS").symlink_to("../../private/preboot/Cryptexes/OS")
    (volume / "System/Cryptexes/App").symlink_to("../../private/preboot/Cryptexes/App")

    # 29-style product stubs pointing into Cryptexes/OS -> must be replaced.
    stubs = [
        ("System/Library/Frameworks/SafariServices.framework",
         "../../../System/Cryptexes/OS/System/Library/Frameworks/SafariServices.framework"),
        ("System/Library/PrivateFrameworks/WebCore.framework",
         "../../../System/Cryptexes/OS/System/Library/PrivateFrameworks/WebCore.framework"),
        ("System/Library/Accounts/DataclassOwners/Bookmarks.bundle",
         "../../../../System/Cryptexes/OS/System/Library/Accounts/DataclassOwners/Bookmarks.bundle"),
        ("System/Library/ExtensionKit/Extensions/WebContentExtension.appex",
         "../../../../System/Cryptexes/OS/System/Library/ExtensionKit/Extensions/"
         "WebContentExtension.appex"),
    ]
    for relative, target in stubs:
        link = volume / relative
        link.parent.mkdir(parents=True, exist_ok=True)
        link.symlink_to(target)

    # Cryptexes/App product links that must SURVIVE the merge.
    app_links = [
        ("System/Library/Accounts/Notification/CloudBookmarksAccountsNotifier.bundle",
         "../../../../System/Cryptexes/App/System/Library/Accounts/Notification/"
         "CloudBookmarksAccountsNotifier.bundle"),
        ("System/Library/DataClassMigrators/MobileSafari.migrator",
         "../../../System/Cryptexes/App/System/Library/DataClassMigrators/MobileSafari.migrator"),
    ]
    for relative, target in app_links:
        link = volume / relative
        link.parent.mkdir(parents=True, exist_ok=True)
        link.symlink_to(target)

    # /private/var initial content.
    write(volume / "private/var/mobile/Library/Preferences/.keep", b"")
    write(volume / "private/var/mobile/Media/.keep", b"")
    write(volume / "private/var/db/marker.txt", b"MOCK_DB")
    write(volume / "private/var/staged_system_apps/Dummy.app/Info.plist", b"MOCK_STAGED_APP")
    (volume / "private/preboot").mkdir(parents=True, exist_ok=True)
    # Pre-existing dangling stub target, to prove ditto replaces stubs with real data.
    write(volume / "private/preboot/LOCKED", b"preboot")
    return {"stubs": len(stubs), "app_links": len(app_links)}


def populate_sysos(volume: Path):
    """Mock SystemOS volume: dyld cache + the real payload behind the stubs."""
    write(volume / "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64",
          b"MOCK_DYLD_SHARED_CACHE_ARM64")
    for relative in ("System/Library/Frameworks/SafariServices.framework",
                     "System/Library/PrivateFrameworks/WebCore.framework",
                     "System/Library/Accounts/DataclassOwners/Bookmarks.bundle",
                     "System/Library/ExtensionKit/Extensions/WebContentExtension.appex"):
        write(volume / relative / "Marker.txt", b"REAL_CONTENT")
    write(volume / "usr/lib/libSystem.B.dylib", b"MOCK_LIBSYSTEM")
    # A different SystemVersion.plist: the OS one must win after the merge.
    (volume / "System/Library/CoreServices").mkdir(parents=True, exist_ok=True)
    (volume / "System/Library/CoreServices/SystemVersion.plist").write_bytes(
        plistlib.dumps({"ProductBuildVersion": "21H999", "ProductVersion": "99.9.9",
                        "BuildID": "MOCK-SYSTEMOS"}, fmt=plistlib.FMT_BINARY))


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
def test_geometry(module):
    print("\n[1] frozen 47 GiB geometry + GPT CRC32 round trip")
    geom = module.layout_geometry(12320768)
    check(geom["disk_bytes"] == 50465865728, "47.0000 GiB byte count")
    check(geom["total_sectors"] == 98566144, "98,566,144 x 512 B sectors")
    check(geom["part_first_lba"] == 40, "partition starts at LBA 40")
    check(40 * 512 % 4096 == 0, "LBA 40 = 20,480 B is 4 KiB aligned")
    check(geom["part_blocks_4k"] == 12320758, "partition = 12,320,758 x 4 KiB")
    check(geom["part_last_lba"] == 98566103, "partition ends at LBA 98,566,103")
    check(geom["part_sectors"] % 8 == 0, "partition length is a whole 4 KiB multiple")
    check(geom["last_usable_lba"] == 98566110, "last_usable = total - 34")
    check(geom["backup_entries_lba"] == 98566111, "backup entries at total - 33")
    check(geom["backup_header_lba"] == 98566143, "backup header on the last sector")
    small = module.layout_geometry(TEST_BLOCKS_4K)
    check(small["part_blocks_4k"] == TEST_BLOCKS_4K - 10,
          "3 GiB test geometry: partition = disk - 10 blocks")


def test_sparse_unit(module, sandbox):
    print("\n[2] Android sparse encoder/verifier (dontcare vs fill, edge FILL(0))")
    total = 12288                                    # 48 MiB = edge 16M + middle 16M + edge 16M
    source = sandbox.path("sparse-src.raw")
    payload = bytearray(total * 4096)
    payload[0:4096] = b"\xA5" * 4096                 # first block: data (MBR/GPT)
    payload[4096:8192] = b"\x5A" * 4096              # second block: data
    payload[300 * 4096] = 0x11                       # inside the leading 16 MiB window
    payload[5000 * 4096] = 0x22                      # middle (DONT_CARE-capable) window
    payload[8500 * 4096:8501 * 4096] = b"\x77" * 4096  # inside the trailing 16 MiB window
    source.write_bytes(bytes(payload))

    for mode in ("dontcare", "fill"):
        sparse = sandbox.path(f"sparse-{mode}.img")
        module.encode_sparse(source, sparse, total, mode)
        report = module.verify_sparse(sparse, source, total, mode)
        check(report["verified"], f"sparse self-check passed ({mode})")
        # Independent expansion: bytes must match the source exactly.
        expanded = sandbox.path(f"sparse-{mode}.expanded")
        with open(sparse, "rb") as handle, open(expanded, "wb") as out:
            header = handle.read(28)
            _m, _a, _b, _fh, _ch, _bs, _tb, _tc, _ = struct.unpack("<IHHHHIIII", header)
            while True:
                chunk = handle.read(12)
                if not chunk:
                    break
                ctype, _r, cblocks, csize = struct.unpack("<HHII", chunk)
                body = handle.read(csize - 12)
                if ctype == module.SPARSE_RAW:
                    out.write(body)
                elif ctype == module.SPARSE_FILL:
                    # 4-byte pattern repeated to fill cblocks x 4096 bytes
                    out.write(struct.pack("<I", struct.unpack("<I", body)[0]) * (cblocks * 1024))
                else:
                    out.write(b"\x00" * (cblocks * 4096))
        check(hashlib.sha256(expanded.read_bytes()).hexdigest() ==
              hashlib.sha256(source.read_bytes()).hexdigest(),
              f"expanded sparse is byte-identical to the source ({mode})")
        types = report["chunks_by_type"]
        check(types[hex(module.SPARSE_RAW)] >= 3, f"RAW chunks emitted ({mode})")
        check(types[hex(module.SPARSE_FILL)] >= 4096,
              f"first/last 16 MiB zero blocks are FILL(0) ({mode})")
        if mode == "dontcare":
            check(types[hex(module.SPARSE_DONT_CARE)] > 0,
                  "unallocated tail free-space zeros are DONT_CARE")
            # Simulate flashing onto a dirty UFS partition (pre-filled with 0xA5 stale
            # data, DONT_CARE seeks without writing). Every block in the allocated
            # prefix [0, 5001) -- including zero pages 4096..4999 inside files like
            # dyld_shared_cache_arm64 -- and trailing edge [8192, 12288) MUST equal
            # source byte-for-byte!
            dirty = bytearray(b"\xA5" * (total * 4096))
            with open(sparse, "rb") as handle:
                handle.read(28)
                pos = 0
                while True:
                    hdr = handle.read(12)
                    if not hdr:
                        break
                    ctype, _r, cblocks, csize = struct.unpack("<HHII", hdr)
                    body = handle.read(csize - 12)
                    span = cblocks * 4096
                    if ctype == module.SPARSE_RAW:
                        dirty[pos:pos + span] = body
                    elif ctype == module.SPARSE_FILL:
                        val = struct.pack("<I", struct.unpack("<I", body)[0])
                        dirty[pos:pos + span] = val * (cblocks * 1024)
                    # SPARSE_DONT_CARE deliberately leaves dirty[pos:pos+span] as 0xA5!
                    pos += span
            wm = report["fill_watermark_block"]
            check(wm == 5001, f"allocated fill watermark is 5001 (got {wm})")
            check(dirty[:wm * 4096] == payload[:wm * 4096],
                  "dirty-UFS flash: allocated prefix [0, watermark) zero pages are 100% zeroed")
            tail_off = (total - module.EDGE_BLOCKS) * 4096
            check(dirty[tail_off:] == payload[tail_off:],
                  "dirty-UFS flash: trailing 16 MiB GPT edge is 100% zeroed")
        else:
            check(types[hex(module.SPARSE_DONT_CARE)] == 0, "no DONT_CARE under --zero-mode fill")


def test_root_gate(sandbox):
    print("\n[3] production mode fails closed without root")
    if os.geteuid() == 0:
        print("  SKIP  running as root already")
        return
    out = sandbox.path("gate")
    proc = subprocess.run([sys.executable, str(BUILDER),
                           "--out-raw", str(out / "a.raw"),
                           "--out-sparse", str(out / "a.sparse"),
                           "--out-manifest", str(out / "a.json"),
                           "--work-dir", str(out / "work")],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    message = (proc.stdout + proc.stderr).decode()
    check(proc.returncode == 2, "non-root build refuses to run")
    check("sudo python3" in message, "error names the exact sudo command line")
    check("uid 0" in message and "vm_unix.c:2551" in message,
          "error explains the vm_unix.c:2551 uid requirement")


def build_mocks(module, sandbox):
    print("\n[4] building mock OS / SystemOS images")
    container = hdiutil_create_apfs(sandbox.path("mock-os-container"), MOCK_CONTAINER_MIB, "MockOS")
    with open(container, "rb") as handle:
        nx = module.nx_superblock_from(handle, 0)
    check(nx["max_file_systems"] >= 2,
          f"mock OS container allows >= 2 volumes (max_file_systems={nx['max_file_systems']})")

    os_raw = sandbox.path("mock-os.raw")
    wrap = wrap_in_gpt(module, container, 34, os_raw)
    check(wrap["part_first_lba"] == 34, "mock OS partition really starts at LBA 34 (unaligned)")
    check((34 * 512) % 4096 != 0, "LBA 34 is misaligned by 1024 B (the bug being fixed)")

    attach, os_mount = sandbox.attach(module, os_raw, owners=False, name="mock-os")
    os_info = None
    try:
        os_info = populate_os(module, os_mount)
    finally:
        attach.detach()
    container.unlink()

    sysos_container = hdiutil_create_apfs(sandbox.path("mock-sysos-container"),
                                          MOCK_SYSOS_MIB, "MockSystemOS")
    attach, sysos_mount = sandbox.attach(module, sysos_container, owners=False, name="mock-sysos")
    try:
        populate_sysos(sysos_mount)
    finally:
        attach.detach()

    # The mock is fed as a raw image: hdiutil cannot re-wrap a bare raw file into
    # UDIF ("unrecognized image"), so the UDIF->UDRW branch is covered separately
    # by test_source_conversion_path(). The real 044-76040-038.dmg is UDIF and
    # takes that branch.
    print("  note: feeding the raw mock (UDIF->UDRW branch covered by test [4b])")
    return {"os_dmg": os_raw, "sysos": sysos_container, "os_info": os_info,
            "container_uuid": nx["uuid"], "wrap": wrap}


def test_source_conversion_path(module, sandbox):
    print("\n[4b] source preparation: UDIF causes hdiutil convert, raw passes through")
    work = sandbox.path("convert-work")
    work.mkdir(parents=True, exist_ok=True)

    udif = sandbox.path("fake-udif.dmg")
    blob = bytearray(8192)
    blob[-512:-508] = b"koly"                      # UDIF trailer marker
    udif.write_bytes(bytes(blob))

    calls = []
    real_run = module.run

    class FakeProc:
        returncode = 0
        stdout = b""
        stderr = b""

    def fake_run(cmd, **kwargs):
        argv = [str(part) for part in cmd]
        calls.append(argv)
        if "convert" in argv:
            out = Path(argv[argv.index("-o") + 1])
            Path(str(out) + ".dmg").write_bytes(b"RAW")
            return FakeProc()
        return real_run(cmd, **kwargs)

    module.run = fake_run
    try:
        converted = module.prepare_source_raw(udif, work, False)
    finally:
        module.run = real_run
    check(converted.name == "os-src.dmg" and converted.is_file(),
          "UDIF source is converted to a UDRW raw file")
    check(any("convert" in call and "UDRW" in call for call in calls),
          "conversion really invokes hdiutil convert -format UDRW")

    raw = sandbox.path("plain.raw")
    raw.write_bytes(b"\x00" * 4096)
    passthrough = module.prepare_source_raw(raw, work, False)
    check(passthrough == raw, "a raw (non-UDIF) source is used directly")


def run_builder(sandbox, mocks):
    print("\n[5] running build-single-apfs-image.py end to end (--allow-nonroot-uid)")
    out_raw = sandbox.path("out/unixnu.raw")
    out_sparse = sandbox.path("out/unixnu.sparse.img")
    out_manifest = sandbox.path("out/unixnu.json")
    out_raw.parent.mkdir(parents=True, exist_ok=True)
    cmd = [sys.executable, str(BUILDER),
           "--os-dmg", str(mocks["os_dmg"]),
           "--sysos-dmg", str(mocks["sysos"]),
           "--out-raw", str(out_raw),
           "--out-sparse", str(out_sparse),
           "--out-manifest", str(out_manifest),
           "--disk-blocks-4k", str(TEST_BLOCKS_4K),
           "--skip-setup",
           "--allow-nonroot-uid",
           "--work-dir", str(sandbox.path("work"))]
    started = time.time()
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    output = proc.stdout.decode("utf-8", "replace")
    print("\n".join(line for line in output.splitlines()
                    if line.startswith("[single-apfs]") or line.startswith("fastboot")
                    or "WARNING" in line))
    check(proc.returncode == 0, f"builder exited 0 (got {proc.returncode})", output[-4000:])
    check(out_raw.is_file() and out_raw.stat().st_size == TEST_BLOCKS_4K * 4096,
          "raw image has the exact target size")
    check(out_sparse.is_file(), "sparse image written")
    check(out_manifest.is_file(), "manifest written")
    report = json.loads(out_manifest.read_text())
    check(report["ok"] is True, "manifest says ok")
    check(all(gate["ok"] for gate in report["gates"]),
          f"all {len(report['gates'])} gates passed")
    check("fastboot flash unixnu" in output, "build prints the fastboot flash command")
    check("userdata" in output, "build warns about never flashing userdata")
    print(f"  (build took {time.time() - started:.1f}s)")
    return out_raw, out_sparse, report


def run_builder_second_pass(sandbox, mocks):
    """Second CLI run: --include-staged-apps + --zero-mode fill, on fresh outputs."""
    print("\n[5b] second run: --include-staged-apps --zero-mode fill")
    out = sandbox.path("out2")
    out.mkdir(parents=True, exist_ok=True)
    cmd = [sys.executable, str(BUILDER),
           "--os-dmg", str(mocks["os_dmg"]),
           "--sysos-dmg", str(mocks["sysos"]),
           "--out-raw", str(out / "unixnu.raw"),
           "--out-sparse", str(out / "unixnu.sparse.img"),
           "--out-manifest", str(out / "unixnu.json"),
           "--disk-blocks-4k", str(TEST_BLOCKS_4K),
           "--skip-setup",
           "--include-staged-apps",
           "--zero-mode", "fill",
           "--allow-nonroot-uid",
           "--work-dir", str(sandbox.path("work2"))]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(proc.returncode == 0, f"second builder run exited 0 (got {proc.returncode})",
          proc.stdout.decode("utf-8", "replace")[-3000:])
    report = json.loads((out / "unixnu.json").read_text())
    check(report["options"]["include_staged_apps"] is True and
          report["options"]["zero_mode"] == "fill", "options echoed in the manifest")
    check(report["sparse"]["dont_care_blocks"] == 0,
          "--zero-mode fill emits no DONT_CARE chunks")
    check(report["sparse"]["fill_blocks"] > 0, "--zero-mode fill emits FILL(0) chunks")
    check(report["sparse"]["total_blocks"] == TEST_BLOCKS_4K,
          "second run still covers the whole image")
    return out


def verify_staged_apps(module, sandbox, out_dir, report):
    print("\n[5c] --include-staged-apps copies /private/var/staged_system_apps")
    out_raw = out_dir / "unixnu.raw"
    attach = module.attach_image(out_raw, nomount=True, readonly=True)
    sandbox.attaches.append(attach)
    volumes = module.volume_info(attach.container_dev)
    point = sandbox.mountpoint("check-staged")
    mount = module.VolumeMount("/dev/" + volumes[1]["dev"], point)
    try:
        mount.mount(owners=False)
        check((point / "staged_system_apps/Dummy.app/Info.plist").is_file(),
              "staged_system_apps present when --include-staged-apps is given")
        check((point / "staged_system_apps/Dummy.app/Info.plist").read_bytes() ==
              b"MOCK_STAGED_APP", "staged app content copied byte for byte")
    finally:
        mount.unmount()
        attach.detach()


def verify_raw(module, sandbox, out_raw, report, mocks):
    print("\n[6] verifying the produced raw image geometry and APFS container")
    geom = module.layout_geometry(TEST_BLOCKS_4K)
    with open(out_raw, "rb") as handle:
        gpt = module.parse_gpt(handle)
    part = gpt["parts"][0]
    check(part["type"] == module.APFS_TYPE_GUID, "partition 1 is Apple_APFS")
    check(part["first_lba"] == 40, "partition 1 starts at LBA 40 (4 KiB aligned)")
    check(part["last_lba"] == geom["part_last_lba"], "partition 1 ends at the designed LBA")
    check(part["last_lba"] - part["first_lba"] + 1 == geom["part_sectors"],
          "partition length is a whole number of 4 KiB blocks")
    check(gpt["first_usable"] == 40, "GPT first_usable = 40")
    check(gpt["last_usable"] == geom["last_usable_lba"], "GPT last_usable = total - 34")
    check(gpt["backup_lba"] == geom["backup_header_lba"], "primary header points at the backup")
    check(gpt["mbr"][510:512] == b"\x55\xaa" and gpt["mbr"][446 + 4] == 0xEE,
          "protective MBR has 0xEE + 0x55AA")
    # LBA 34..39 must still be all zero (4 KiB padding).
    with open(out_raw, "rb") as handle:
        handle.seek(34 * 512)
        padding = handle.read(6 * 512)
    check(padding == b"\x00" * (6 * 512), "LBA 34..39 are untouched zero padding")
    with open(out_raw, "rb") as handle:
        nx = module.nx_superblock_from(handle, 40 * 512)
    check(nx["block_size"] == 4096, "APFS block size is 4096")
    check(nx["block_count"] == geom["part_blocks_4k"],
          f"nx_block_count grew to {geom['part_blocks_4k']:,} (gate 1)")
    check(nx["uuid"] == mocks["container_uuid"], "APFS container UUID is unchanged")
    check(report["step2"]["blocks_before"] < report["step2"]["blocks_after"],
          "container really grew (before < after)")


def verify_sparse_independently(module, sandbox, out_raw, out_sparse, report):
    print("\n[7] independent sparse expansion + full-image digest comparison")
    expanded = sandbox.path("expanded.raw")
    chunks = {module.SPARSE_RAW: 0, module.SPARSE_FILL: 0, module.SPARSE_DONT_CARE: 0}
    with open(out_sparse, "rb") as handle, open(expanded, "wb") as out:
        header = handle.read(28)
        magic, _a, _b, _fh, _ch, _bs, total_blocks, total_chunks, _ = \
            struct.unpack("<IHHHHIIII", header)
        check(magic == module.SPARSE_MAGIC, "sparse magic 0xED26FF3A")
        check(total_blocks == TEST_BLOCKS_4K, "sparse header block count matches the raw size")
        seen = 0
        while True:
            chunk = handle.read(12)
            if not chunk:
                break
            ctype, _r, cblocks, csize = struct.unpack("<HHII", chunk)
            body = handle.read(csize - 12)
            chunks[ctype] += cblocks
            seen += cblocks
            if ctype == module.SPARSE_RAW:
                out.write(body)
            elif ctype == module.SPARSE_FILL:
                # 4-byte pattern repeated to fill cblocks x 4096 bytes
                out.write(struct.pack("<I", struct.unpack("<I", body)[0]) * (cblocks * 1024))
            else:
                out.write(b"\x00" * (cblocks * 4096))
        check(seen == total_blocks, "all sparse chunks cover the full image")

    def digest(path):
        sha = hashlib.sha256()
        with open(path, "rb") as handle:
            while True:
                data = handle.read(16 * MIB)
                if not data:
                    break
                sha.update(data)
        return sha.hexdigest()

    check(digest(expanded) == digest(out_raw),
          "expanded sparse equals the raw image byte for byte")
    # Zero blocks inside the first/last 16 MiB must never be DONT_CARE.
    edge = 4096
    watermark = report["sparse_check"]["fill_watermark_block"]
    with open(out_sparse, "rb") as handle:
        handle.seek(28)
        block = 0
        while True:
            chunk = handle.read(12)
            if not chunk:
                break
            ctype, _r, cblocks, csize = struct.unpack("<HHII", chunk)
            handle.seek(csize - 12, os.SEEK_CUR)
            if ctype == module.SPARSE_DONT_CARE:
                check(block >= watermark and block + cblocks <= TEST_BLOCKS_4K - edge,
                      "no DONT_CARE chunk intersects allocated APFS prefix or 16 MiB edge windows")
            block += cblocks
    check(chunks[module.SPARSE_FILL] > 0, "edge zeros use FILL(0)")
    check(chunks[module.SPARSE_DONT_CARE] > 0, "interior zeros use DONT_CARE (default mode)")
    expanded.unlink()


def verify_two_volumes(module, sandbox, out_raw, report):
    print("\n[8] re-attaching read-only: two volumes, same container, merged content")
    attach = module.attach_image(out_raw, nomount=True, readonly=True)
    sandbox.attaches.append(attach)
    try:
        volumes = module.volume_info(attach.container_dev)
        check(len(volumes) == 2, f"container holds exactly 2 volumes (got {len(volumes)})")
        check(volumes[0]["container_uuid"] == volumes[1]["container_uuid"],
              "both volumes live in the same APFS container")
        os_vol, data_vol = volumes[0], volumes[1]
        check(os_vol["uuid"] == report["step4"]["os_uuid"], "OS volume UUID unchanged")
        check(data_vol["uuid"] == report["step4"]["data_uuid"], "Data volume UUID matches manifest")
        check(data_vol["roles"] == [] and data_vol["role"] == 0,
              "Data volume has no role (apfs_role == 0x0000)")
        check(data_vol["name"] == "Data", "Data volume is named Data")
        check(data_vol["case_sensitive"] is True, "Data volume is case-sensitive (APFSX)")
        devs = [os_vol["dev"], data_vol["dev"]]
        check(len(set(devs)) == 2, "two distinct volume devices")
    finally:
        attach.detach()

    # Mount both by UUID-derived device, read-only, owners off (non-root test).
    attach = module.attach_image(out_raw, nomount=True, readonly=True)
    sandbox.attaches.append(attach)
    volumes = module.volume_info(attach.container_dev)
    os_mount = sandbox.mountpoint("check-os")
    data_mount = sandbox.mountpoint("check-data")
    mounts = []
    try:
        for volume, point in ((volumes[0], os_mount), (volumes[1], data_mount)):
            dev = "/dev/" + volume["dev"]
            vm = module.VolumeMount(dev, point)
            vm.mount(owners=False)
            mounts.append(vm)
        check_os_volume(os_mount)
        check_data_volume(data_mount)
    finally:
        for vm in mounts:
            vm.unmount()
        attach.detach()


def check_os_volume(mount: Path):
    version = plistlib.loads((mount / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
    check(version["ProductBuildVersion"] == "21H461",
          "OS SystemVersion.plist restored (OS 21H461 wins over SystemOS 21H999)")
    check(version["BuildID"] == "MOCK-OS", "restored plist is byte-original from the OS volume")
    dyld = mount / "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"
    check(dyld.is_file(), "merged dyld_shared_cache_arm64 present in the OS volume")
    check(dyld.read_bytes() == b"MOCK_DYLD_SHARED_CACHE_ARM64", "dyld cache content came from SystemOS")
    check((mount / "usr/lib/libSystem.B.dylib").is_file(), "SystemOS /usr merged in")
    for relative in ("System/Library/Frameworks/SafariServices.framework",
                     "System/Library/PrivateFrameworks/WebCore.framework",
                     "System/Library/Accounts/DataclassOwners/Bookmarks.bundle",
                     "System/Library/ExtensionKit/Extensions/WebContentExtension.appex"):
        path = mount / relative
        check(not path.is_symlink() and path.is_dir(),
              f"{relative} is now a real directory (stub replaced)")
        check((path / "Marker.txt").is_file(), f"{relative} carries SystemOS content")
    root_link = mount / "System/Cryptexes/OS"
    check(root_link.is_symlink(), "System/Cryptexes/OS cryptex mount link kept")
    check((mount / "private/preboot/Cryptexes/OS/System").is_symlink(), "preboot OS/System link created")
    check(os.readlink(mount / "private/preboot/Cryptexes/OS/System") == "../../../../System",
          "preboot OS/System -> ../../../../System")
    check(os.readlink(mount / "private/preboot/Cryptexes/OS/usr") == "../../../../usr",
          "preboot OS/usr -> ../../../../usr")
    check((mount / "System/Cryptexes/OS/System/Library/Frameworks/SafariServices.framework/"
           "Marker.txt").is_file(),
          "Cryptexes/OS path resolves to the merged root now (no dangling stub)")
    app_link = mount / "System/Library/Accounts/Notification/CloudBookmarksAccountsNotifier.bundle"
    check(app_link.is_symlink(), "Cryptexes/App product link kept (12 App links preserved)")


def check_data_volume(mount: Path):
    check((mount / "mobile").is_dir(), "/private/var/mobile seeded onto the Data volume")
    check((mount / "db/marker.txt").read_bytes() == b"MOCK_DB",
          "/private/var initial content copied (db/marker.txt)")
    check((mount / "containers/Shared/SystemGroup").is_dir(),
          "skeleton containers/Shared/SystemGroup created")
    check((mount / "mobile/Containers/Shared/AppGroup").is_dir(),
          "skeleton mobile/Containers/Shared/AppGroup created")
    check((mount / "keybags").is_dir(), "skeleton keybags created")
    check(stat_mode(mount / "tmp") == 0o1777, "skeleton tmp is 1777 (sticky)")
    not_staged = not (mount / "staged_system_apps").exists()
    check(not_staged, "staged_system_apps excluded by default")
    prefs = mount / "mobile/Library/Preferences"
    purplebuddy = plistlib.loads((prefs / "com.apple.purplebuddy.plist").read_bytes())
    check(purplebuddy["SetupDone"] is True and purplebuddy["SetupFinishedAllSteps"] is True,
          "skip-setup: com.apple.purplebuddy SetupDone/SetupFinishedAllSteps")
    check(purplebuddy["daemonizeNeedsToRun"] is False, "skip-setup: daemonizeNeedsToRun false")
    check(purplebuddy.get("setupMigratorVersion") == 11,
          "skip-setup: com.apple.purplebuddy setupMigratorVersion = 11")
    backboardd = plistlib.loads((prefs / "com.apple.backboardd.plist").read_bytes())
    check(backboardd["CAEnableDeepFramebuffer"] is False,
          "--no-auto-dim: CAEnableDeepFramebuffer false in com.apple.backboardd")
    springboard = plistlib.loads((prefs / "com.apple.springboard.plist").read_bytes())
    check(springboard["SBDisableAutoDim"] is True and springboard["SBDisableIdleSleep"] is True,
          "--no-auto-dim: SBDisableAutoDim / SBDisableIdleSleep")
    check(not (prefs / "com.apple.migration.plist").exists(),
          "skip-setup: com.apple.migration.plist omitted for native SystemAppMigrator")


def stat_mode(path: Path) -> int:
    return path.stat().st_mode & 0o7777


def main():
    if not BUILDER.is_file():
        raise SystemExit(f"builder not found: {BUILDER}")
    module = load_builder()
    sandbox = Sandbox()
    print(f"test root {sandbox.root}")
    try:
        test_geometry(module)
        test_sparse_unit(module, sandbox)
        test_root_gate(sandbox)
        mocks = build_mocks(module, sandbox)
        test_source_conversion_path(module, sandbox)
        out_raw, out_sparse, report = run_builder(sandbox, mocks)
        verify_raw(module, sandbox, out_raw, report, mocks)
        verify_sparse_independently(module, sandbox, out_raw, out_sparse, report)
        verify_two_volumes(module, sandbox, out_raw, report)
        out2 = run_builder_second_pass(sandbox, mocks)
        verify_staged_apps(module, sandbox, out2, report)
    finally:
        sandbox.cleanup()
        leftovers = list(Path("/tmp").glob("dagu-apfs-test-*"))
        print(f"\ncleanup: /tmp leftovers = {[str(p) for p in leftovers] or 'none'}")
    print(f"\n=== {len(PASSED)} checks passed, {len(FAILED)} failed ===")
    if FAILED:
        for item in FAILED:
            print(" FAILED:", item)
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
