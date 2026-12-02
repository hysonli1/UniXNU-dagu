#!/usr/bin/env python3
"""Build NativeUfs-dagu for dagu: the vendored UFS driver plus bindings to the kernel storage class.

The driver is vendored: the sources are UniXNU-dagu/package/NativeUfs-dagu, taken from
UniXNU/ShengUfs at dc3a1d6 with the board changes applied, and recorded in
package/NativeUfs-dagu/NATIVE-UFS-DAGU.md.

Names: NativeUfs-dagu is ours (directory, this script, the doc). ShengUfs is the upstream
component identifier and still appears in `component:ShengUfs`, `drivers/ShengUfs`
and libShengUfs.a, because the official build-sheng-source-storage.py hardcodes
drivers/ShengUfs/NativeUfs.cpp and build-arm-driver.py branches on
identifier == 'ShengUfs'; under the zero-modification rule neither may change. It is not a submodule any more, so no refetch can drop a
board change, and no patch is applied at build time.

Two departures from the catalog recipe, both forced by this board:

1. `-DNATIVE_VERIFIED_BLOCK=1` is enabled since dagu now has an owner-signed root
   policy (build-owner-os-policy.py / build-owner-systemos-policy.py). The flag makes
   the driver publish a device only when a signed root policy matches the image.
   which also removes the VerifiedRoot kit and the owner key from the picture.

2. The 15 `IOBlockStorageDevice::*` symbols are bound to their addresses instead of being
   compiled a second time. IOStorageFamily arrives through the prelink, so the class is
   already in the kernel; compiling the public source alongside made OSMetaClass panic
   with "class IOBlockStorageDevice is a duplicate". The symbols are not in the export
   table, so they are bound with `.set name, address` read from the kernel this board
   builds. Those addresses come from the fixed original kernelcache plus the profile
   slide, so they are stable across builds.
"""
import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path)
    parser.add_argument("--checkout", type=Path)
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    # out/feeds belongs to the checkout the build tree was assembled from, which is no longer
    # the parent of drivers/ShengUfs: this board owns the driver, so that path resolves into
    # the device repository. Walk up from the tree instead, so the script does not care where
    # either repository lives.
    def find_feed(prefix):
        for base in (tree, *tree.parents):
            candidate = base / "feeds"
            if candidate.is_dir():
                hits = sorted(candidate.glob(prefix + "-*"))
                if hits:
                    return hits[0]
        return None

    device = Path(os.environ["UNIXNU_DEVICE"]).resolve() if os.environ.get("UNIXNU_DEVICE") else None
    feed = args.checkout / "out/feeds/IOStorageFamily-67f9003c" if args.checkout else find_feed("IOStorageFamily")
    if feed is None or not (feed / "IOBlockStorageDevice.cpp").is_file():
        raise SystemExit("IOStorageFamily feed missing; searched upwards from " + str(tree))

    # The driver is vendored in this repository now (package/NativeUfs-dagu), so there is no
    # fetch and no patch step: the board changes are already in the sources, nothing has
    # to be re-applied after an update, and a missing driver stops here instead of
    # silently compiling the reference tree. patches/shengufs-dagu.patch is kept as the
    # record of what was changed, but nothing applies it any more.
    driver_dir = device / "package/NativeUfs-dagu" if device is not None else None
    if driver_dir is None or not (driver_dir / "NativeUfs.cpp").is_file():
        raise SystemExit(f"NativeUfs-dagu: vendored driver missing: {driver_dir}")
    out = (args.directory or tree / "build/sheng-ufs").resolve()
    out.mkdir(parents=True, exist_ok=True)

    headers = tree / "build/storage-abi/include/IOKit/storage"
    headers.mkdir(parents=True, exist_ok=True)
    for header in feed.glob("*.h"):
        shutil.copyfile(header, headers / header.name)

    # The pinned storage headers gate four legacy methods behind TARGET_OS_OSX
    # (doLockUnlockMedia, reportLockability, reportPollRequirements, doDiscard).
    # The tree's TargetConditionals.h is the macOS SDK copy, and its legacy branch
    # defines TARGET_OS_OSX=1 for any Apple clang compile, so these four were being
    # built into the class: 194 slots instead of the real iOS 190. Every slot from
    # doLockUnlockMedia on shifted by one to three, putting reportMediaState at 181
    # while the stock IOBlockStorageDriver calls slot 179 (verified from the iOS
    # 17.7.11 kernelcache call site). That call lands on reportLockability's default
    # implementation, which returns kIOReturnUnsupported -- exactly the
    # "checkForMedia; err 'unsupported function' from reportMediaState" the device
    # logs, after which no IOMedia is ever created and root never mounts. Prepending
    # the iPhoneOS SDK's TargetConditionals gives TARGET_OS_OSX=0 and compiles the
    # class to the ABI the kext actually calls (measured slots: vendor 172, product
    # 173, blockSize 176, ejectability 177, maxValidBlock 178, mediaState 179,
    # removability 180, writeProtection 181, doAsyncReadWrite 184, doSynchronize 188,
    # doGetProvisionStatus 189).
    ios_tc = out / "include-ios"
    ios_tc.mkdir(parents=True, exist_ok=True)
    _sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    shutil.copyfile(Path(_sdk) / "usr/include/TargetConditionals.h", ios_tc / "TargetConditionals.h")

    record = json.loads((tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit"
                                "/DEVELOPMENT/IOPlatformExpert.cpo.json")
                       .read_text().strip().rstrip(","))

    def command_for(source, destination, extra):
        values = record["arguments"]
        command, index = [], 0
        while index < len(values):
            value = values[index]
            if value == record["file"]:
                command.append(str(source))
            elif value == "-o":
                command += ["-o", str(destination)]
                index += 1
            elif value in ("-MF", "-MJ"):
                index += 1
            elif value == "-Xclang" and values[index + 1].startswith("-W"):
                index += 1
            elif not value.startswith("-W") and value not in ("-MD", "-MP"):
                command.append(value)
            index += 1
        command += ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-Wno-c99-designator", "-Wno-reorder-init-list",
                    "-Wno-deprecated-declarations",
                    "-fno-sanitize=signed-integer-overflow",
                    "-I", str(tree / ".cache/xnu-work/osfmk"),
                    "-I", str(ios_tc),
                    "-I", str(tree / "build/storage-abi/include"),
                    "-I", str(tree / "drivers/VirtioMmioBlock"),
                    "-I", str(next((b for b in (tree, *tree.parents) if (b / "kits/VerifiedRoot/include").is_dir()), tree) / "kits/VerifiedRoot/include"),
                    "-mgeneral-regs-only"]
        return command + extra

    driver_obj = out / "NativeUfs.o"
    result = subprocess.run(command_for(driver_dir / "NativeUfs.cpp", driver_obj,
                                        ['-DNATIVE_VERIFIED_BLOCK=1']),
                            cwd=record["directory"], capture_output=True, text=True)
    (out / "NativeUfs-compile.log").write_text((result.stdout or "") + (result.stderr or ""))
    if result.returncode:
        raise SystemExit((result.stdout or "") + (result.stderr or ""))

    # Compile public IOBlockStorageDevice source into the archive.
    # The registration macro is replaced so the runtime name is
    # UniXNUBlockStorageDevice (no collision with prelinked IOStorageFamily)
    # while the C++ name stays IOBlockStorageDevice for inheritance.
    storage_feed = feed
    base_out = out / "IOBlockStorageDevice.cpp"
    original = (storage_feed / "IOBlockStorageDevice.cpp").read_text()
    macro = "OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)"
    if original.count(macro) != 1:
        raise SystemExit("Pinned IOBlockStorageDevice registration macro changed")
    replacement = (
        "extern \"C\" const OSMetaClass *native_source_storage_parent(void);" + chr(10) +
        "OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )" + chr(10) +
        "IOBlockStorageDevice::MetaClass::MetaClass()" + chr(10) +
        "    : OSMetaClass(\"UniXNUBlockStorageDevice\", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}" + chr(10) +
        "OSDefineAbstractStructors(IOBlockStorageDevice, IOService)" + chr(10) +
        "OSDefineOperatorMethods(IOBlockStorageDevice)" + chr(10)
    )
    base_out.write_text(original.replace(macro, replacement))

    base_obj = out / "IOBlockStorageDevice.o"
    result = subprocess.run(command_for(base_out, base_obj, []),
                            cwd=record["directory"], capture_output=True, text=True)
    (out / "IOBlockStorageDevice-compile.log").write_text((result.stdout or "") + (result.stderr or ""))
    if result.returncode:
        raise SystemExit("IOBlockStorageDevice compile failed:" + (result.stdout or "")[-2000:])

    parent_obj = out / "native_source_storage_parent.o"
    parent_src = Path(os.environ.get("UNIXNU_DEVICE", ".")) / "package/native_source_storage_parent.cpp"
    # package/CrashDump.cpp: the crash-report copier (boot arg dagu-dump-crashes=1) belongs to
    # the same window writer, so it rides in this archive next to BootLog.o. It is compiled
    # with -DDAGU_GPU_KERNEL=1 because that is the macro the device build uses to mean
    # "kernel-only"; the file also accepts -DKERNEL (always present on these command lines),
    # so the feature cannot silently compile away.
    # package/CrashDump.cpp is PARKED: it calls boot_log_slot_publish(), which only exists in the
    # v6 writer. The v6 writer is parked too (it panicked inside NativeUfs::startRoot). Keep the
    # source in the tree, compile it with neither.
    crashdump_obj = out / "CrashDump.o"
    crashdump_src = Path(os.environ.get("UNIXNU_DEVICE", ".")) / "package/CrashDump.cpp"
    bootlog_obj = out / "BootLog.o"
    bootlog_src = Path(os.environ.get("UNIXNU_DEVICE", ".")) / "package/common/bootlog/BootLog.cpp"
    if not parent_src.is_file():
        raise SystemExit(f"missing {parent_src}")
    result = subprocess.run(command_for(parent_src, parent_obj, []),
                            cwd=record["directory"], capture_output=True, text=True)
    (out / "parent-compile.log").write_text((result.stdout or "") + (result.stderr or ""))
    if result.returncode:
        raise SystemExit("parent compile failed:" + (result.stdout or "")[-2000:])
    result = subprocess.run(command_for(bootlog_src, bootlog_obj, []),
                            cwd=record["directory"], capture_output=True, text=True)
    (out / "bootlog-compile.log").write_text((result.stdout or "") + (result.stderr or ""))
    if result.returncode:
        raise SystemExit("bootlog compile failed:" + (result.stdout or "")[-2000:])
    if crashdump_src.is_file():
        result = subprocess.run(command_for(crashdump_src, crashdump_obj, ['-DDAGU_GPU_KERNEL=1']),
                                cwd=record["directory"], capture_output=True, text=True)
        (out / "crashdump-compile.log").write_text((result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit("crashdump compile failed:" + (result.stdout or "")[-2000:])

    # Remove static initialization from IOBlockStorageDevice.o and NativeUfs.o
    # so the metaclass constructors don't run before IOStorageFamily is loaded.
    # The sheng reference does the same (build-sheng-source-storage.py:239-243).
    import shutil as _sh
    objcopy = _sh.which('llvm-objcopy') or '/opt/local/bin/llvm-objcopy'
    for obj_name in ['IOBlockStorageDevice.o', 'NativeUfs.o']:
        obj_path = out / obj_name
        if obj_path.exists():
            subprocess.run([objcopy, '--remove-section=__DATA,__mod_init_func', str(obj_path)], check=True)
            # The compiler emits __GLOBAL__sub_I_* with internal linkage (nm shows 't'), and
            # NativeUfs.cpp's manual init references the base class's initializer across objects,
            # so the linker cannot resolve it. Globalizing just this symbol keeps the call working
            # without touching the source. Verified with llvm-nm: t -> T.
            if obj_name == 'IOBlockStorageDevice.o':
                subprocess.run([objcopy,
                                '--globalize-symbol=__GLOBAL__sub_I_IOBlockStorageDevice.cpp',
                                str(obj_path)], check=True)

    # NativeRamBlock rides in this archive too. Its class initializer is a local symbol,
    # so globalize it the same way and drop the module-init entry that the manual start
    # path replaces (native_source_storage_start calls it directly).
    ram_object = out.parent / "ram-block" / "NativeRamBlock.o"
    if os.environ.get("XNU_NATIVE_RAM_BLOCK") == "1" and ram_object.is_file():
        subprocess.run([objcopy, '--remove-section=__DATA,__mod_init_func', str(ram_object)], check=True)
        subprocess.run([objcopy,
                        '--globalize-symbol=__GLOBAL__sub_I_NativeRamBlock.cpp',
                        str(ram_object)], check=True)

    archive = out / "libShengUfs.a"
    archive.unlink(missing_ok=True)
    members = [str(parent_obj), str(base_obj), str(driver_obj), str(bootlog_obj), str(crashdump_obj)]
    # A source-storage board keeps the RAM transport inside this combined archive: when
    # XNU_SOURCE_STORAGE=1 the kernel build skips the standalone libRamBlock.a branch of
    # build-xnu-4k-baseline.sh and only links libShengUfs.a, so NativeRamBlock.o must ride
    # along or native_ram_block_volume_seed/native_ram_block_gpu_addon stay undefined.
    if os.environ.get("XNU_NATIVE_RAM_BLOCK") == "1":
        ram_object = out.parent / "ram-block" / "NativeRamBlock.o"
        if not ram_object.is_file():
            raise SystemExit(f"RamBlock object missing: {ram_object}")
        members.append(str(ram_object))
    subprocess.run(["xcrun", "ar", "rcs", archive, *members], check=True)
    print(f"NativeUfs-dagu: {archive} (source-compiled base, no address bindings)")


if __name__ == "__main__":
    main()
