#!/usr/bin/env python3
"""Build the M2 Audio stack for dagu (package/Media/Audio) into build/dagu-audio/libDaguAudio.a.

Phase A is the read-only survey; Phase B boots the ADSP on request and proves APR v2 is alive;
Phase C plays a tone on the tertiary TDM, Phase D streams it to CoreAudio, and Phase E captures
from the four DMICs for `audio.mic`. The archive holds all of them:

    kernel/   DaguAudioProbe.cpp      the `dagu-audio=<mask>` gate, the one survey thread, the
                                     SMEM/SMP2P/QMP/cmd-db/PAS/firmware reads (cmd-db through
                                     the same 144-byte parser Phase B votes with), and the
                                     mask-bit-2 hook that runs Phase B after the survey;
    usb/      DaguAudioCommands.cpp   the `audio.*` console family (survey/amp/boot/adsp/ping/
                                     tone/hal/mic/wcd);
    amp/      DaguAudioAmpProbe.cpp   the two GENI engines and the four CS35L41 DEVID/REVID read;
              DaguCs35l41Core.c       the pure register codec/route/patch tables;
    dsp/      DaguAdspLoad.cpp        PAS id 1: QMP load_state, RPMh TCS 1 proxy vote, metadata,
                                     carveout load, AUTH_AND_RESET, SMP2P READY/HANDOVER;
              DaguAudioLink.cpp       Phase B transport: items 478/479, GLINK VERSION/OPEN on
                                     "apr_audio_svc", 8x512 B intents, the AFE probe and the
                                     5 ms poll thread; apps-SMMU bypass for SID 0x1801; the
                                     generic send_apr/send_raw/pump API Phase C rides on;
              DaguAudioTone.cpp       Phase C: TLMM WEST 133/134/135/137, LPASS TDM clock 0x204
                                     at 6.144 MHz, the 4x32-bit TDM frame, ADM/ASM and the
                                     64 KiB DMA sine loop, with the "BCLK first, then the
                                     amplifier" callbacks;
              DaguRpmhVote.cpp        the SM8250 command-db parser and the TCS 1 vote;
              DaguAudioMic.cpp        Phase E: the WCD938x analog-mic path (LPASS votes, Bolero
                                      MCLKs, DEC0 -> SWR_MICn) and the `audio.mic` diagnostic
                                      capture that reduces its READ_DONE_V2 periods to levels;
              DaguSwrWcd.cpp          the SoundWire v1.5 master `swr2 @ 0x03230000` and the WCD938x
                                      front end (LPI GPIO 0/1/2 pads, master init, slave
                                      enumeration, chip ID, the 21-step codec init and the ADC
                                      route), which `audio.wcd` reports field by field;
    ipc/      DaguQ6Apr.c             the APR v2 / Q6AFE-Q6ADM-Q6ASM wire format (Phase B's probe
                                     packet lives here) and the "apr_audio_svc" GLINK channel,
                                     qcom_glink_open_apr(), which is a client-protocol detail of
                                     this archive's own.

Twelve objects, and no protocol core of its own: Wave 2 moved every shared unit out of
Media/Audio. The GLINK state machine, SMEM, SMP2P and QMP are package/_Qcom/ipc; the SIP SCM
transport, the MDT parser and the PAS loader are package/_Qcom/scm; the FAT32/FAT16 reader and the
firmware-name adapters are package/Common/fs; the GENI engine is package/_Qcom/geni. They build once
into libDaguQcom.a and libDaguCommon.a, the board force-loads those, and this archive only imports
them - dagu_audio_probe()/dagu_audio_adsp_boot() issue no `smc` of their own and own no SMEM/FAT/
MDT code path any more.

Three things this script decides, all of them deliberate:

1. No shared core is compiled here, and the gate below enforces it. The GENI I2C engine
   (package/_Qcom/geni, libDaguQcom.a), the GLINK engine / SMEM / SMP2P / QMP (package/_Qcom/ipc),
   the SCM transport and the MDT parser and PAS loader (package/_Qcom/scm) and the FAT reader
   (package/Common/fs, libDaguCommon.a) each have exactly ONE owner in the kernel. DaguAudioAmpProbe.o
   only imports qcom_i2c_*; DaguAudioLink.o only imports qcom_glink_*; DaguAudioProbe.o and
   DaguAdspLoad.o only import qcom_smem_* / qcom_smp2p_* / qcom_qmp_* / qcom_mdt_* / qcomScm* /
   qcomPas* / dagu_fat_*; and DaguQ6Apr.o imports qcom_glink_channel() while *defining*
   qcom_glink_open_apr(), which is its own. Two copies would be two owners of one engine - the
   exact race the shared locks remove - so a definition of any of those prefixes fails the build.

2. Every object must carry no __DATA,__mod_init_func entry and no defined
   __GLOBAL__sub_I_* symbol. This archive has no OSMetaClass and no IOKit class at all: the
   probe only runs on a kernel thread and the console commands only print, so a static
   initializer would mean a global constructor at kext load with nothing to gain.
   scripts/dagu/dagu-sensors.py's docstring explains the one object there that legitimately
   needs a slot; nothing here does.

3. The archive is force-loaded by the board. Its only callers are the board glue
   (dagu_audio_probe next to dagu_sensors_probe in Display/DaguDisplayGlue.cpp) and the USB
   console (dagu_audio_handle_command through a weak import), so without -force_load no member
   would ever be pulled in:
       CONFIG_XNU_EXTRA_LD_ARCHIVES += -Wl,-force_load,<tree>/build/dagu-audio/libDaguAudio.a

Archive scripts run with the build tree as cwd, which has no package/ directory, so the
checkout is found through UNIXNU_DEVICE -- the variable the build exports for exactly this --
as dagu-sensors.py and dagu-buttons.py do. Compile flags, defines and include paths come from
one XNU compile record, so these objects are built exactly as the kernel builds them.
"""
import argparse
import json
import os
import subprocess
from pathlib import Path

CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
FLAGS = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-fno-exceptions", "-fno-rtti",
         # The XNU record carries a C++ record's -std=gnu++2b; the two .c units left (ipc/
         # DaguQ6Apr.c, amp/DaguCs35l41Core.c) are C but compile cleanly as C++ (verified by hand and
         # by the host tests), and the record's -xc++ forces that. Keep the two C++-only diagnostics
         # the record implies.
         "-Wno-c99-designator", "-Wno-reorder-init-list"]

ARCHIVE_NAME = "libDaguAudio.a"
OUTPUT_DIR = "build/dagu-audio"

# (package/Media/Audio subdirectory, file) -- compiled in place, staged never. Every one of them is a
# plain TU: no OSMetaClass, no IOKit subclass, and all file-scope objects are constant- or
# zero-initialised.
SOURCES = [
    ("kernel", "DaguAudioProbe.cpp"),
    ("usb", "DaguAudioCommands.cpp"),
    ("amp", "DaguAudioAmpProbe.cpp"),
    ("amp", "DaguCs35l41Core.c"),
    ("dsp", "DaguAdspLoad.cpp"),
    ("dsp", "DaguAudioLink.cpp"),
    ("dsp", "DaguAudioTone.cpp"),
    ("dsp", "DaguAudioMic.cpp"),
    ("dsp", "DaguAudioStream.cpp"),
    ("dsp", "DaguSwrWcd.cpp"),
    ("dsp", "DaguRpmhVote.cpp"),
    ("ipc", "DaguQ6Apr.c"),
]

# Every core this archive used to carry a private copy of now has one owner (docstring rule 1): the
# GENI/I2C engine in libDaguQcom.a, the GLINK/SMEM/SMP2P/QMP protocol engines in libDaguQcom.a, the
# SCM transport + MDT parser + PAS loader in libDaguQcom.a, and the FAT reader in libDaguCommon.a.
# This archive may only *import* those symbols; a definition here would be a second owner.
SHARED_GENI_PREFIXES = ("_qcom_geni_", "_qcom_i2c_")
SHARED_QCOM_PREFIXES = ("_qcom_smem_", "_qcom_smp2p_", "_qcom_glink_", "_qcom_qmp_", "_qcom_mdt_",
                        "_qcomScm", "_qcomPas", "_dagu_fat_", "__ZN9dagu_qcom12QcomAppsSmmu")
# ... with exactly one exception: the "apr_audio_svc" channel is this archive's own client
# protocol, so DaguQ6Apr.o defines qcom_glink_open_apr() (and only calls qcom_glink_channel()).
SHARED_QCOM_OWNED = ("_qcom_glink_open_apr",)

# What the board glue and the console link against once the archive is built.
# What the archive itself has to DEFINE. The shared cores are deliberately absent: they are
# libDaguQcom.a's / libDaguCommon.a's and this archive only imports them (nm would still list them
# as "U", so requiring them here would hide a missing import behind a passing check).
REQUIRED = ["_dagu_audio_probe", "_dagu_audio_run_survey", "_dagu_audio_last_survey",
            "_dagu_audio_handle_command", "_dagu_audio_amp_probe_run",
            "_dagu_audio_amp_last_survey",
            # Phase B: the boot, the GLINK/APR link and the probe the console calls.
            "_dagu_audio_adsp_boot", "_dagu_audio_adsp_booted", "_dagu_audio_adsp_last_boot",
            "_dagu_audio_ipcc_ring", "_dagu_audio_adsp_smem_window",
            "_dagu_audio_adsp_ipcc_window", "_dagu_audio_adsp_get_smem_glink",
            "_dagu_audio_boot_and_ping", "_dagu_audio_apr_ping", "_dagu_audio_last_phaseb",
            "_dagu_audio_phaseb_refresh", "_dagu_audio_link_open",
            "_dagu_audio_smmu_bypass_adsp", "_dagu_audio_rpmh_vote_adsp",
            "_dagu_audio_cmddb_parse", "_dagu_audio_cmddb_survey",
            # The APR channel this archive owns (the engine behind it is libDaguQcom.a's).
            "_qcom_glink_open_apr",
            # PAS_SHUTDOWN(1), the step D4-3 recorded as missing: the ADSP can be stopped for a
            # retry without a re-AUTH over a live remote.
            "_dagu_audio_adsp_shutdown",
            "_dagu_apr_parse", "_dagu_apr_decode_probe_rsp",
            "_dagu_q6afe_build_probe_get_param_v2",
            # Phase C: the TDM tone engine, the generic APR transport it rides on, and the two
            # pure builders its packets come from.
            "_dagu_audio_tone_play", "_dagu_audio_tone_play_with_amp",
            "_dagu_audio_tone_last_result", "_dagu_audio_tone_default_params",
            "_dagu_q6afe_build_clock_set", "_dagu_audio_gen_tone_tdm_s16le",
    # Phase C amplifier side: the console's `audio.tone` powers the four CS35L41 up through
    # the BCLK-ready callback and down through the before-stop one, and `audio.amp regs/off`
    # uses the dump and the forced power-down.
    "_dagu_audio_amp_power_up", "_dagu_audio_amp_power_down",
    "_dagu_audio_amp_dump_regs",
            "_dagu_audio_link_send_apr", "_dagu_audio_link_send_raw",
            "_dagu_audio_link_pump", "_dagu_audio_link_write_done_count",
            "_dagu_audio_link_set_event_handler",
            # Phase D: the streaming engine the DaguAudioUserClient selectors drive, plus the
            # three pure helpers its period loop calls. `__Z24dagu_audio_stream_memoryj` is
            # dagu_audio_stream_memory(UINT32) -- the one member outside extern "C" (it returns
            # an IOMemoryDescriptor* the user client hands to clientMemoryForType).
            "_dagu_audio_stream_init", "_dagu_audio_stream_request",
            "_dagu_audio_stream_client_closed", "_dagu_audio_stream_set_host_clock_diag",
            "_dagu_audio_stream_get_stats", "_dagu_audio_stream_diag",
            "__Z24dagu_audio_stream_memoryj",
            "_dagu_audio_stream_expand_stereo_to_tdm4",
            "_dagu_audio_stream_consume_ring_to_tdm4",
            "_dagu_audio_stream_ticks_per_frame_q32",
            # Phase E: the analog-mic capture the console's `audio.mic` drives (hardware setup,
            # ADC select, the diagnostic capture and the cached state), the READ_DONE_V2 queue that
            # capture drains, and the streaming engine's capture-side activity flag `audio.hal`
            # reports. DaguAudioMic.cpp is the only new object; the other two symbols are
            # exported by members already listed above.
            "_dagu_audio_mic_hw_setup", "_dagu_audio_mic_select_dmic",
            "_dagu_audio_mic_capture_test", "_dagu_audio_mic_get_hw_state",
            "_dagu_audio_link_pop_read_done", "_dagu_audio_stream_in_active",
            # Phase E: the SoundWire/WCD938x unit `audio.wcd` reports. The probe+init, the per-ADC
            # enable/disable and the command-FIFO register read are the kernel entry points; every
            # other symbol below is the pure register arithmetic audio_wcd_test.cpp pins on the
            # host, exported because it is extern "C" in DaguSwrWcd.h.
            "_dagu_wcd938x_probe_and_init", "_dagu_wcd938x_enable_mic",
            "_dagu_wcd938x_disable_mic", "_dagu_wcd938x_reg_read",
            "_dagu_wcd938x_get_state"]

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


def run(command, cwd=None, log_path=None):
    result = subprocess.run([str(part) for part in command], cwd=cwd, capture_output=True, text=True)
    if log_path is not None:
        log_path.write_text((result.stdout or "") + (result.stderr or ""))
    return result


def section_sizes(obj):
    """Map every section name otool reports for the object to its size in bytes.

    The section table is the only reliable statement about __DATA,__mod_init_func: nm does not
    print section names for an object, so a stray initializer slot would be invisible to a
    symbol-only check. Sizes matter, not names: one slot is one 8-byte function pointer.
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


def defines_initializer(listing):
    """True when the object *defines* a __GLOBAL__sub_I_* symbol (an undefined reference does not
    count): every object in this archive must answer False."""
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "__GLOBAL__sub_I" in fields[-1] and fields[-2] != "U":
            return True
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkout", type=Path,
                        help="device repository root (default: $UNIXNU_DEVICE)")
    parser.add_argument("--directory", type=Path, help=f"output directory (default: {OUTPUT_DIR})")
    args = parser.parse_args()

    tree = Path.cwd()
    if not (tree / "build/xnu").is_dir():
        raise SystemExit("run from the build tree (needs build/xnu)")

    device = args.checkout or (Path(os.environ["UNIXNU_DEVICE"]).resolve()
                               if os.environ.get("UNIXNU_DEVICE") else None)
    if device is None:
        raise SystemExit("UNIXNU_DEVICE is not set; cannot locate package/Media/Audio")
    audio = device / "package/Media/Audio"
    for subdir, name in SOURCES:
        if not (audio / subdir / name).is_file():
            raise SystemExit(f"Audio source missing: {audio / subdir / name}")

    record_path = tree / CXX_RECORD
    if not record_path.is_file():
        raise SystemExit(f"compile record missing: {record_path} (build the kernel once)")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    out = (args.directory or tree / OUTPUT_DIR).resolve()
    out.mkdir(parents=True, exist_ok=True)
    # types.h resolves as "types.h" from package/Common, the logger as "DebugUtil/DebugUtil.h", the
    # shared SoC layer as "_Qcom/..." out of package/_Qcom and the FAT/firmware layer as "Common/fs/..."
    # (whose headers in turn ask for "DaguMmio.h" in package/Common/mmio). package/Backlight is gone:
    # nothing here includes its GENI header any more. The subdirectories are added even though every
    # source includes its neighbours relatively, so the archive also survives a future staging of these
    # sources elsewhere.
    includes = []
    # -iquote first: package/Common/types.h has to win over the XNU record's own -I roots (osfmk/
    # libsa/types.h has the same basename and would shadow it in the C units).
    includes += ["-iquote", str(device / "package/Common")]
    for path in (device / "package",
                 device / "package/Common",
                 device / "package/Common/mmio",
                 device / "package/Common/fs",
                 device / "package/_Qcom",
                 device / "package/_Qcom/scm",
                 device / "package/_Qcom/ipc",
                 device / "package/_Qcom/smmu",
                 audio / "board",
                 audio / "ipc",
                 audio / "amp",
                 audio / "kernel",
                 audio / "dsp",
                 audio / "usb"):
        includes += ["-I", str(path)]

    objects = []
    for subdir, name in SOURCES:
        obj = out / (Path(name).stem + ".o")
        source = audio / subdir / name
        result = run(command_for(record, source, obj, FLAGS + includes),
                     cwd=record["directory"], log_path=out / (Path(name).stem + "-compile.log"))
        if result.returncode:
            raise SystemExit(f"{name} compile failed:\n" + (result.stdout or "")[-4000:]
                             + (result.stderr or "")[-4000:])
        objects.append(obj)

    # ---- gates -----------------------------------------------------------------------------------
    # No static constructor anywhere: nothing here owns a metaclass or a C++ global with a
    # non-trivial initializer, so an initializer slot would be a bug (docstring rule 2).
    for obj in objects:
        entries = section_sizes(obj).get(MOD_INIT_SECTION, 0)
        if entries:
            raise SystemExit(f"{obj.name}: unexpected __DATA,{MOD_INIT_SECTION} ({entries} bytes); "
                             "package/Media/Audio has no class to register")
        listing = symbols(obj, global_only=False)
        if defines_initializer(listing):
            raise SystemExit(f"{obj.name}: unexpected static initializer (__GLOBAL__sub_I_*)")
        # No shared core may be duplicated (docstring rule 1): only imports are allowed, because
        # package/_Qcom/{geni,ipc,scm} is compiled once into libDaguQcom.a and package/Common/fs into
        # libDaguCommon.a, both force-loaded by the board.
        for line in listing.splitlines():
            fields = line.split()
            if len(fields) < 2 or fields[-2] in ("U", "u"):
                continue
            symbol = fields[-1]
            if symbol in SHARED_QCOM_OWNED:
                continue
            if symbol.startswith(SHARED_GENI_PREFIXES):
                raise SystemExit(f"{obj.name}: defines {symbol}; libDaguQcom.a (package/_Qcom/geni) "
                                 "is the only provider of the GENI/I2C core -- do not archive a second "
                                 "copy")
            if symbol.startswith(SHARED_QCOM_PREFIXES):
                raise SystemExit(f"{obj.name}: defines {symbol}; libDaguQcom.a (package/_Qcom/{{ipc,scm}})"
                                 " and libDaguCommon.a (package/Common/fs) are the only providers of the "
                                 "SMEM/SMP2P/GLINK/QMP/MDT/SCM/PAS/FAT cores -- do not archive a second copy")

    archive = out / ARCHIVE_NAME
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive)] + [str(obj) for obj in objects], check=True)

    listing = symbols(archive)
    missing = [name for name in REQUIRED if name not in listing]
    if missing:
        raise SystemExit(f"{ARCHIVE_NAME} missing: " + ", ".join(missing))

    print(f"DaguAudio: {archive} ({len(objects)} objects; force-load it, dagu_audio_probe is only "
          "called from the board glue and dagu_audio_handle_command through a weak import)")


if __name__ == "__main__":
    main()
