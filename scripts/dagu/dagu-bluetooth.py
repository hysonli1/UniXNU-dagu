#!/usr/bin/env python3
"""Build the M5 Bluetooth archive for dagu (package/Bluetooth) into build/dagu-bluetooth/libDaguBluetooth.a.

M5 Bluetooth is the SE6 UART bring-up for the QCA6390 controller: three compilation units (the
probe, the interrupt engine, the Skywalk transport and the generated firmware blob) and six
headers.

    DaguBtCore.h      the Phase A engine: the H4 frames it puts on the wire (`01 03 0c 00` and
                      `01 00 fc 01 19`), the Command Complete and QCA vendor-event parsers with every
                      truncation/wrong-opcode/wrong-sub-event/non-zero-status refusal, the 115200
                      divider against the gcc-kona.c FTBL row, the six TLMM pad addresses and the
                      QUPv3 wrap0 vote mask. No IOKit, no kernel, no state: package/Bluetooth/tests
                      drives it on the host.
    DaguBtPhaseB.h    the Phase B engine: the 0xFC48 rate switch and its 51.2 MHz RCG row, the TLV
                      header/segmenter/ack for EDL_PATCH_TLV_REQ, the NVM tag walk and both
                      patches, the post-reset command table and the two read-backs, the LE
                      advertising report and its de-duplicating table, SHA-256, and `bt.phaseb`.
                      Pure for the same reason as DaguBtCore.h.
    DaguBtProbe.cpp   the board half: maps the three windows (GCC, SE6, one 0x1000 TLMM block per
                      pad), votes the wrap0 fabric and SE6's clock, proves the GENI firmware is the
                      UART image, pulses `bt-reset` (TLMM GPIO 21), reads the SW_CTRL strap
                      (GPIO 124), programs SE6 for 115200 8N1, sends HCI_Reset and parses the answer;
                      then, only for `bt.phaseb`, the rate switch, the two firmware downloads and the
                      post-patch version read + BLE scan.
    DaguBtTransportCore.h
                      the Phase C-1 pure half: SPI 607 -> INTID 639, the three GENI interrupt bits,
                      the H4 byte-stream reassembler (Event/ACL/SCO, declared-length refusal and
                      resync), the SPSC byte ring with its frame framing, the counters behind
                      `bt.irqtest`, and the one predicate that decides `ok=1`. Includes only
                      "types.h"; package/Bluetooth/tests drives it on the host.
    DaguBtIrqTransport.cpp
                      the Phase C-1 kernel half: `armcpu_spi_attach(639, level, ...)`, the RX-FIFO
                      drain + parser + ring ISR, the read-command re-arm, the storm guard, and the
                      blocking frame wait `bt.irqtest` uses. Compiled by the same record as the
                      probe, so it sees exactly the kernel's flags and headers.

    DaguBtSkCore.h    the Phase C-1 pure half: the `kern_ctl` / `kern_ctl_reg` ABI (the five option
                      numbers with their `_IOW`/`_IOR` field split, the 8N1 + RTS/CTS predicate at
                      3.2 Mbit/s), the four-state power machine, the single client slot, the
                      counters and the `bt.sk` line. Includes only "types.h"; the host suite pins
                      every one of those numbers.
    DaguBtSkywalk.cpp
                      the Phase C-1 kernel half: registers `com.apple.uart.sk.bluetooth`, creates
                      the kernel-pipe provider `com.apple.kpipe.uart.bluetooth` on
                      SETCHANNELSPEC, registers the three `kern.qbt_*` oids dynamically (never a
                      file-scope SYSCTL_PROC), and bridges the rings to `dagu_bt_irq_send()` /
                      `dagu_bt_irq_wait_frame()`. Bridges to `dagu_bt_sk_backend_power()`, which
                      DaguBtProbe.cpp implements on the proven Phase A/B path.

    DaguBtFirmware.h  the symbols the generated blob TU defines. Nothing here is checked in: the
                      script reads package/Bluetooth/firmware/{htbtfw20.tlv,htnv20.bin}, verifies
                      both SHA-256 digests against the constants below, and writes
                      DaguBtFirmwareBlob.cpp (const arrays + lengths + digests + a present flag).
                      A build with neither file gets the same symbols with bytes = 0, so the archive
                      always links and `bt.status` says firmware=present=0 instead of the kernel
                      build failing on a machine that never extracted the blobs. A build with
                      exactly one of the two is an error: half a patch is worse than none.

The zero-lock HCI capture ring lives in DaguBtHciTrace.h and is read back by `bt.trace`, so a session
can see the exact bytes that crossed the wire without a second driver.

Two entry points, both plain C so the archive links without C++ mangling:

    dagu_bt_probe_init()       boot init; idempotent, reads `dagu-bt` (absent or 0 = the board
                               default: the probe never touches the hardware) and `dagu-bt-reset`
                               (absent or 1 = assert the reset pulse when the probe does run)
    dagu_bt_handle_command()   the `bt.*` console family (bt.status / bt.probe [noreset|loopback] /
                               bt.phaseb [slow] / bt.irqtest [slow] / bt.trace [all|clear] /
                               bt.help). `bt.probe` initialises lazily, so the probe is reachable
                               from the console on a build whose boot argument still leaves it
                               inert; `bt.phaseb` runs phase A first if it has not happened yet,
                               and is never started from the boot call site; `bt.irqtest` attaches
                               SE6's GIC SPI 607 and is likewise console-only.

Staging rule (the same one DaguPmicPower.cpp and DaguCharging.cpp have to keep): every object in
this archive -- the probe, the interrupt engine and the generated firmware blob alike -- must
carry neither a __DATA,__mod_init_func entry nor a __GLOBAL__sub_I_* symbol. The archive is
force-loaded into the kernel, and a C++ static initializer there would run before anything has set up
the memory it touches. The gates at the bottom fail the build rather than the boot.

Nothing in the kernel refers to the entry points except two weak imports -- dagu_bt_probe_init() from
package/Display/DaguDisplayGlue.cpp next to dagu_charging_init(), and dagu_bt_handle_command() from
package/UsbDagu/DaguUsbCdc.cpp -- so without -force_load its members are never pulled in. That is the
hook configs/dagu_defconfig expresses as CONFIG_XNU_EXTRA_LD_ARCHIVES:

    CONFIG_XNU_EXTRA_LD_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-bluetooth/libDaguBluetooth.a

The logger is package/Common/DebugUtil (v2): TAG_BLUETOOTH / BT_CORE are registered in
DebugTags.def, and the symbols live in the always force-loaded libDaguCommon.a, so this archive only
imports them and never carries a second copy.

Archive scripts run with the build tree as cwd, which has no package/ directory, so the checkout is
found through UNIXNU_DEVICE -- the variable the build exports for exactly this -- as dagu-charging.py
and dagu-sensors.py do. The compile flags, defines and include paths come from one XNU compile record,
so the object is compiled exactly as the kernel would compile it.
"""
import argparse
import hashlib
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti"]

ARCHIVE_NAME = "libDaguBluetooth.a"
OUTPUT_DIR = "build/dagu-bluetooth"

# (package/Bluetooth file) -- compiled in place, staged never. Three TUs, one archive: the probe
# owns every register except SE6's interrupt line, DaguBtIrqTransport.cpp owns that line (its ISR,
# its RX drain and its ring), and DaguBtSkywalk.cpp owns the mouth `bluetoothd` opens. Splitting
# them is what lets each be reviewed and type-checked on its own without touching the Phase A/B
# path that is proven on the device.
SOURCES = ["DaguBtProbe.cpp", "DaguBtIrqTransport.cpp", "DaguBtSkywalk.cpp"]

# The pure headers the probe includes by name. They are not compiled on their own; a missing one
# only moves the failure into the C++ compiler, with worse diagnostics.
HEADERS = ["DaguBtCore.h", "DaguBtHciTrace.h", "DaguBtPhaseB.h", "DaguBtFirmware.h",
           "DaguBtTransportCore.h", "DaguBtSkCore.h"]

# The two stock firmware blobs Phase B streams into the controller's RAM. They are never checked
# into the repository (proprietary-files.txt records where they came from and what they hash to);
# this script turns them into a const array at build time and pins the digest in the generated TU
# so a wrong blob is a build error, not an `outcome=fw-not-live` on the device.
FIRMWARE_DIR = "package/Bluetooth/firmware"
FIRMWARE_TLV = "htbtfw20.tlv"
FIRMWARE_NVM = "htnv20.bin"
FIRMWARE_TLV_BYTES = 188628
FIRMWARE_NVM_BYTES = 5733
FIRMWARE_TLV_SHA256 = "37293f3583b9ebbbb6e7b5db7f3c8265bf732e4d56e10901a3ea5d93b6cb8968"
FIRMWARE_NVM_SHA256 = "7357f445b61276093820c8ec4a53e4988be286bbbc728b3e3527c5f146cfc182"
BLOB_TU = "DaguBtFirmwareBlob.cpp"

# The four objects the probe refers to, plus the flag that says a real blob is behind them.
# Missing any is a link error that a weak import would hide, so they are asserted on the archive.
FIRMWARE_SYMBOLS = ["_dagu_bt_tlv_firmware", "_dagu_bt_tlv_firmware_bytes",
                    "_dagu_bt_tlv_firmware_sha", "_dagu_bt_nvm_firmware",
                    "_dagu_bt_nvm_firmware_bytes", "_dagu_bt_nvm_firmware_sha",
                    "_dagu_bt_firmware_present"]

# What the kernel and the console refer to by name. Missing any of these means the archive is
# force-loaded and still dead, which the link would not report (the imports are weak).
REQUIRED = ["_dagu_bt_probe_init", "_dagu_bt_handle_command"]

# The one-way dependency on package/Common/DebugUtil (v2). The logger must stay an *import*: if this
# archive ever defined it, the kernel would be carrying a second copy of the log ring and the boot
# ledger instead of writing to the one libDaguCommon.a publishes.
LOG_HOOK = "__ZN9DebugUtil8LogPrintEPKcz"
LOG_HOOK_TYPES = ("U", "w")
MOD_INIT_SECTION = "__mod_init_func"


def command_for(record, source, destination, extra):
    """Reuse one XNU compile record: same flags, defines and include paths as the kernel build."""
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
    return command + list(extra)


def section_sizes(obj):
    """Map every section name otool reports for the object to its size in bytes.

    The section table is the only reliable statement about __DATA,__mod_init_func: nm does not print
    section names for an object, so a stray initializer slot would be invisible to a symbol-only check.
    """
    result = subprocess.run(["xcrun", "otool", "-l", str(obj)], capture_output=True, text=True)
    sizes, current = {}, None
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) == 2 and fields[0] == "sectname":
            current = fields[1]
            sizes.setdefault(current, 0)
        elif len(fields) == 2 and fields[0] == "size" and current is not None:
            sizes[current] = int(fields[1], 16)
            current = None
    return sizes


def symbols(target, global_only=True):
    command = ["xcrun", "nm"] + (["-g"] if global_only else []) + [str(target)]
    return subprocess.run(command, capture_output=True, text=True).stdout


def symbol_type(listing, name):
    """The nm type letter of `name` ('' when the symbol is absent)."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[-1] == name:
            return fields[-2]
    return ""


def defines_initializer(listing):
    """True when the object *defines* a __GLOBAL__sub_I_* symbol (an undefined reference does not count)."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "__GLOBAL__sub_I" in fields[-1] and fields[-2] != "U":
            return True
    return False
def gate_object(obj):
    """The two staging gates: no __DATA,__mod_init_func slot and no defined static initializer.

    The archive is force-loaded into the kernel, so either one would run before anything it might
    touch exists. Shared by the probe object and the generated firmware blob so a future object
    cannot be added without the same check.
    """
    entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
    if entries:
        raise SystemExit(f"{obj.name}: unexpected __DATA,{MOD_INIT_SECTION} ({entries} bytes); "
                         "the archive is force-loaded, so a static constructor would run at "
                         "early boot in memory nothing has set up yet")
    if defines_initializer(symbols(obj, global_only=False)):
        raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")


def read_firmware(path, expected_bytes, expected_sha, first_byte, label):
    """Read one blob and pin it: exact size, exact first byte, exact SHA-256.

    A blob that is present but wrong must fail the build: streaming an unverified 188 KiB into
    the controller's RAM would show up on the device as `fw-not-live` with no way to tell a
    truncated copy from a wrong product id.
    """
    if not path.is_file():
        return None
    blob = path.read_bytes()
    if len(blob) != expected_bytes:
        raise SystemExit(f"{label}: {path} is {len(blob)} bytes, pinned {expected_bytes}")
    if blob[0] != first_byte:
        raise SystemExit(f"{label}: {path} starts with 0x{blob[0]:02x}, expect 0x{first_byte:02x}")
    digest = hashlib.sha256(blob).hexdigest()
    if digest != expected_sha:
        raise SystemExit(f"{label}: {path} sha256 {digest} != pinned {expected_sha}")
    return blob


def c_array(symbol, blob):
    """`extern const UINT8 symbol[] = { ... };` -- extern so the const array keeps external
    linkage in C++ (a plain namespace-scope const would be internal and the archive would not
    export it)."""
    body = [f"extern const UINT8 {symbol}[] = {{"]
    for at in range(0, len(blob), 12):
        body.append("    " + " ".join(f"0x{byte:02x}u," for byte in blob[at:at + 12]))
    body.append("};")
    return body


def generate_firmware_blob(device, out, firmware_dir=None):
    """Write the firmware blob TU and return (path, present).

    `present` is 1 when both stock blobs were read and verified, 0 when the directory holds
    neither. Half a set is an error: a build that embeds one blob and stubs the other would pass
    every gate and then download half a patch.
    """
    directory = Path(firmware_dir).resolve() if firmware_dir else device / FIRMWARE_DIR
    tlv_path = directory / FIRMWARE_TLV
    nvm_path = directory / FIRMWARE_NVM
    found = int(tlv_path.is_file()) + int(nvm_path.is_file())
    if found == 1:
        raise SystemExit(f"firmware: {directory} holds only one of {FIRMWARE_TLV}/{FIRMWARE_NVM}; "
                         "provide both (or neither, for the no-firmware stub)")

    body = ["/* Generated by scripts/dagu/dagu-bluetooth.py. Do not edit. */",
            '#include "types.h"',
            ""]
    if found == 2:
        tlv = read_firmware(tlv_path, FIRMWARE_TLV_BYTES, FIRMWARE_TLV_SHA256, 0x01, FIRMWARE_TLV)
        nvm = read_firmware(nvm_path, FIRMWARE_NVM_BYTES, FIRMWARE_NVM_SHA256, 0x02, FIRMWARE_NVM)
        body += c_array("dagu_bt_tlv_firmware", tlv)
        body += [f"extern const UINT32 dagu_bt_tlv_firmware_bytes = {len(tlv)}u;",
                 f'extern const CHAR8 *const dagu_bt_tlv_firmware_sha = "{FIRMWARE_TLV_SHA256}";',
                 ""]
        body += c_array("dagu_bt_nvm_firmware", nvm)
        body += [f"extern const UINT32 dagu_bt_nvm_firmware_bytes = {len(nvm)}u;",
                 f'extern const CHAR8 *const dagu_bt_nvm_firmware_sha = "{FIRMWARE_NVM_SHA256}";',
                 ""]
        body += ["extern const UINT32 dagu_bt_firmware_present = 1u;"]
        present = 1
    else:
        # The stub: one byte per array (a zero-length array is not standard C++) with `bytes = 0`
        # and an empty digest, so `daguBtDigestMatches` can never accept it by accident.
        body += ["extern const UINT8 dagu_bt_tlv_firmware[] = { 0x00u };",
                 "extern const UINT32 dagu_bt_tlv_firmware_bytes = 0u;",
                 'extern const CHAR8 *const dagu_bt_tlv_firmware_sha = "";',
                 "",
                 "extern const UINT8 dagu_bt_nvm_firmware[] = { 0x00u };",
                 "extern const UINT32 dagu_bt_nvm_firmware_bytes = 0u;",
                 'extern const CHAR8 *const dagu_bt_nvm_firmware_sha = "";',
                 "",
                 "extern const UINT32 dagu_bt_firmware_present = 0u;"]
        present = 0

    generated = out / BLOB_TU
    generated.write_text("\n".join(body) + "\n")
    return generated, present


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE)")
    parser.add_argument("--directory", type=Path, help=f"output directory (default: {OUTPUT_DIR})")
    parser.add_argument("--firmware-dir", type=Path,
                        help=f"directory holding {FIRMWARE_TLV}/{FIRMWARE_NVM} "
                             f"(default: <checkout>/{FIRMWARE_DIR}, or $DAGU_BT_FIRMWARE_DIR)")
    parser.add_argument("--firmware-only", type=Path, metavar="DIR",
                        help="generate and gate the firmware blob TU into DIR and stop; needs no "
                             "kernel build tree")
    args = parser.parse_args()

    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                              if os.environ.get("UNIXNU_DEVICE") else None)
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Bluetooth")
    bluetooth = device / "package/Bluetooth"
    firmware_dir = args.firmware_dir or (Path(os.environ["DAGU_BT_FIRMWARE_DIR"])
                                         if os.environ.get("DAGU_BT_FIRMWARE_DIR") else None)

    # The gate-only path: no build/xnu, no kernel record. It exists so the blob generator can be
    # proven on a machine that has never built the kernel (and in CI), with the same two staging
    # gates the archive build applies.
    if args.firmware_only is not None:
        out = args.firmware_only.resolve()
        out.mkdir(parents=True, exist_ok=True)
        generated, present = generate_firmware_blob(device, out, firmware_dir)
        obj = out / (Path(BLOB_TU).stem + ".o")
        result = subprocess.run(
            ["xcrun", "clang++", "-std=c++11", "-O2", "-Wall", "-Wextra", "-Werror",
             "-fno-exceptions", "-fno-rtti",
             "-I", str(device / "package"), "-I", str(device / "package/Common"),
             "-I", str(bluetooth), "-c", str(generated), "-o", str(obj)],
            capture_output=True, text=True)
        if result.returncode:
            raise SystemExit("firmware blob compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        gate_object(obj)
        listing = symbols(obj)
        missing = [name for name in FIRMWARE_SYMBOLS if name not in listing]
        if missing:
            raise SystemExit("firmware blob missing: " + ", ".join(missing))
        state = "embedded" if present else "stub (no blob)"
        print(f"DaguBluetoothFirmware: {generated} -> {obj} ({state}); no {MOD_INIT_SECTION}"
              " and no static initializer")
        return

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    for name in SOURCES:
        if not (bluetooth / name).is_file():
            raise SystemExit(f"bluetooth source missing: {bluetooth / name}")
    # The pure half must exist beside the probe: DaguBtProbe.cpp includes each of these by name,
    # and building without one would only move the failure into the C++ compiler.
    for name in HEADERS:
        if not (bluetooth / name).is_file():
            raise SystemExit(f"bluetooth header missing: {bluetooth / name}")
    # The shared register authorities belong to package/_Qcom; DaguBtCore.h aliases them and keeps
    # no private copy, so a missing one is a missing include, not a link error much later.
    for shared in ("package/_Qcom/geni/QcomGeniSe.h",     # the GENI serial-engine window and fields
                   "package/_Qcom/clk/KonaClkTable.h",    # GCC base, the QUP vote, SE6's bit, GPLL0
                   "package/_Qcom/pinctrl/QcomTlmm.h"):   # TLMM tiles, the ctl encoder, the pulls
        if not (device / shared).is_file():
            raise SystemExit(f"{shared} missing; the SoC map is shared")
    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # types.h resolves as "types.h" from package/Common, the logger as "DebugUtil/DebugUtil.h" and
    # the shared authorities as "_Qcom/geni/QcomGeniSe.h" / "_Qcom/clk/KonaClkTable.h" /
    # "_Qcom/pinctrl/QcomTlmm.h" from package/_Qcom, which is why both roots are on the search path
    # (package/Common/mmio is there for DaguMmio.h, which QcomTlmm.h includes as "mmio/DaguMmio.h").
    # The module's own headers come from its directory.
    includes = []
    for path in (device / "package",
                 device / "package/Common",
                 device / "package/Common/mmio",
                 device / "package/_Qcom",
                 bluetooth):
        includes += ["-I", str(path)]

    objects = []
    for name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        result = subprocess.run(
            [str(part) for part in command_for(record, bluetooth / name, obj, FLAGS + includes)],
            cwd=record["directory"], capture_output=True, text=True)
        (out / (Path(name).stem + "-compile.log")).write_text(
            (result.stdout or "") + (result.stderr or ""))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # The firmware blobs: generated here (never checked in), verified against the digests pinned
    # above, and compiled by the same record as the probe. A build with no blobs gets the stub, so
    # the archive still resolves every symbol and starts with `bt.status` saying firmware=none.
    generated, firmware_present = generate_firmware_blob(device, out, firmware_dir)
    fw_obj = out / (Path(BLOB_TU).stem + ".o")
    result = subprocess.run(
        [str(part) for part in command_for(record, generated, fw_obj, FLAGS + includes)],
        cwd=record["directory"], capture_output=True, text=True)
    (out / (Path(BLOB_TU).stem + "-compile.log")).write_text(
        (result.stdout or "") + (result.stderr or ""))
    if result.returncode:
        raise SystemExit(f"{BLOB_TU} compile failed:\n" + (result.stdout or "")[-4000:]
                         + (result.stderr or "")[-4000:])
    objects.append(fw_obj)

    # ---- gates -----------------------------------------------------------------------------------
    for obj in objects:
        gate_object(obj)
    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))
    # The probe refers to all seven firmware symbols unconditionally (the stub defines them too),
    # so a missing one is a broken archive even though the link would not say so.
    missing = [name for name in FIRMWARE_SYMBOLS if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing firmware symbols: " + ", ".join(missing))
    # The logger must stay an import (package/Common/DebugUtil owns it). A defined copy here would
    # compile, link -- and write into a second log ring nobody reads.
    hook = symbol_type(listing, LOG_HOOK)
    if hook not in LOG_HOOK_TYPES:
        raise SystemExit(f"{ARCHIVE_NAME} must only import {LOG_HOOK} (package/Common/DebugUtil "
                         f"owns it); nm says type '{hook or 'absent'}'")

    firmware_state = "embedded" if firmware_present else "none (stub)"
    print(f"DaguBluetooth: {archive} ({len(objects)} object(s), firmware {firmware_state}; "
          "force-load it, every entry point is reached through a weak import)")


if __name__ == "__main__":
    main()
