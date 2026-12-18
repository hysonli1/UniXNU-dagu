/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0: one read-only round against the SLPI/SSC sensor DSP.
 *
 * DaguSlpiProbe.h is the contract and DaguSlpiCore.h the frozen facts. This file is the code,
 * and it deliberately follows DaguAdspLoad.cpp step for step, because that sequence is the one
 * this board's own bring-up already proved: the same windows, the same TCSR-mutex SMEM
 * allocation, the same AOSS QMP load_state mailbox, the same `qcomPasLoad()` with
 * `kQcomPasAdspPolicy`, the same "unmap the carveout before AUTH" rule that QcomPas enforces
 * from the inside, and the same GLINK binding of items 478/479/480. Only three things differ,
 * and all three are the DT's numbers, not this file's opinion:
 *
 *   PAS id 12 with 0x88c00000 + 0x02f00000 (47 MiB), firmware "slpi";
 *   SMEM host 3 for the APPS <-> SSC partition (so 478/479/480 and 481 live in *that* partition
 *   and 430 is the one item we allocate there), crash reason 424 in the global partition;
 *   IPCC client 4 with GLINK on signal 0 and SMP2P on signal 2 -- but *send only*: the receive
 *   half of 0x00408000 belongs to DaguAdspLoad.cpp, which already attached the line and drains
 *   RECV_ID in its handler. This file never reads RECV_ID, never writes RECV_CLEAR and never
 *   enables a receive interrupt of its own (doing that on a line the ADSP handler already owns
 *   is how an unhandled-interrupt storm starts); it rings the SSC's doorbell and then polls
 *   shared memory, which is the "poll memory, never a device register" discipline.
 *
 * The six instruments one round records, in order:
 *
 *   1. firmware + PAS  image/slpi.mdt and image/slpi.bNN via the UFS "modem_a"/"modem"/"modem_b"
 *                      FAT32 volume, then the four PAS steps; per-step rc is recorded.
 *   2. SMP2P           item 430 "master-kernel" published and rung, then item 481
 *                      "slave-kernel" polled every 50 ms for 5 s for READY (bit1) / FATAL (bit0).
 *   3. SMEM            item 478/479/480 offsets and sizes, allocated for 478/479 (the SSC makes
 *                      480 when its GLINK initialises) and recorded either way.
 *   4. GLINK           the "IPCRTR" channel: version acked, both OPENs, up, counters.
 *   5. QRTR            every frame decoded with package/soc/Qcom/ipc/QcomQrtr.h: the type
 *                      histogram, HELLO, and the whole NEW_SERVER directory (service/instance/
 *                      node/port), with service 400 (0x190) flagged by name.
 *   6. answer          one HELLO back and one NEW_LOOKUP(service 400), then 2 s of watching.
 *
 * S3-1 Wave 2 adds a second round on the same transport (`sensor.slpi see`, the block below): it
 * addresses the SEE endpoint out of that service directory (400 -> 9:11 on this board, never a
 * constant), sends the six sns_suid_req lookups, subscribes every data type that answered, and
 * captures 2.5 s of real samples -- all of it integer, all of it recorded in the state record's
 * SEE group. It shares the boot latch and the gRunning/gBusy pair with the round above, so the
 * two can never run at the same time.
 *
 * Why the RPMh vote, and why it has a column of its own. The ADSP path votes lcx.lvl/lmx.lvl
 * TURBO through package/soc/Qcom/rpmh's per-client aggregate while it loads (DaguAdspLoad.cpp
 * :963-996), and the SSC rides the same two rails. That aggregate's table now carries
 * RpmhClient::kSlpi as its own column (DaguRpmh.h, kMaxClients 7), so this vote is cast *and
 * dropped* on the SSC's column alone: ClearClientVotes(kSlpi) lowers only the SSC's request
 * and leaves kAudio's corner standing. A borrowed column would be exactly the cross-client
 * brown-out that module exists to remove, which is why S3-0 voted nothing at all.
 *
 * The QMP mailbox is shared with the ADSP too. DaguAdspLoad opened 0x0C300000 at boot, so a
 * second handshake would reset a live channel; this file therefore reads the descriptor
 * read-only first (qcom_qmp_probe(), which writes nothing) and skips the handshake entirely
 * when the link is already up.
 *
 * Zero static constructors: every file-scope object is a zero-initialised POD (the window
 * handles, the SMEM/GLINK/SMP2P/QMP views, the FAT volume, the MDT image, the two bounce
 * buffers, the intent storage and the state record), so this object has no __GLOBAL__sub_I_*
 * and adds nothing to __DATA,__mod_init_func. No allocation beyond the two IOKit descriptors
 * the PAS call itself owns, no floating point, and no waits outside the bounded polls the
 * header documents. */
#include "types.h"
#include "DaguSlpiCore.h"
#include "DaguSlpiProbe.h"
#include "QcomQrtr.h"

/* The XNU record always carries -DKERNEL; a host check compiles only the pure half. One derived
 * switch, the same one DaguRpmhVote.h and DaguAdspLoad.cpp use, keeps the .cpp readable. */
#if defined(KERNEL) && !defined(DAGU_SLPI_KERNEL)
#define DAGU_SLPI_KERNEL 1
#endif

#if !defined(DAGU_SLPI_KERNEL)

/* ---------------------------------------------------------------------------------------------
 * Host / no-hardware half.
 *
 * Everything interesting in this file is MMIO, UFS, SMC and IOKit, so a TU built without the
 * XNU record can only answer "this build has no hardware half" -- loudly, through the same
 * result code the device path uses for "the UFS reader was not linked". The state is still a
 * well-formed record, so a caller that only reads it never trips over a half-made struct.
 * ------------------------------------------------------------------------------------------- */
INT32 dagu_slpi_probe_run(VOID)
{
    DaguSlpiProbeState state;
    dagu_slpi_state_init(&state);
    state.rc = DaguSlpiNoKernel;
    state.verdict = DaguSlpiVerdictNone;
    return DaguSlpiNoKernel;
}

INT32 dagu_slpi_probe_run_async(BOOL dryRun)
{
    (VOID)dryRun;
    return DaguSlpiNoKernel;
}

/* S3-1 Wave 2 has no host form either: every step of it is GLINK, QRTR and QMI on the SSC. */
INT32 dagu_slpi_probe_see_async(VOID)
{
    return DaguSlpiNoKernel;
}

BOOL dagu_slpi_probe_busy(VOID)
{
    return FALSE;
}

INT32 dagu_slpi_get_state(DaguSlpiProbeState *out)
{
    if (out == 0) return DaguSlpiArgument;
    dagu_slpi_state_init(out);
    out->rc = DaguSlpiNoKernel;
    return DaguSlpiOk;
}

/* S3-FastRPC Wave 1B's four bridge entry points have no host form either: every one of them is
 * the SMEM GLINK FIFO pair. A build that links this TU on a host still answers "no hardware
 * half" instead of leaving the symbols undefined, so the FastRPC engine's own stubs and this
 * file can be linked together without a duplicate or a missing symbol. */
INT32 dagu_slpi_ensure_booted(VOID)
{
    return DaguSlpiNoKernel;
}

QcomGlinkChannel *dagu_slpi_glink_open_fastrpc(QcomGlinkClient client, UINT8 *intentBuf,
                                               UINT32 intentSize, UINT32 intentCount)
{
    (VOID)client;
    (VOID)intentBuf;
    (VOID)intentSize;
    (VOID)intentCount;
    return nullptr;
}

INT32 dagu_slpi_glink_send_fastrpc(const UINT8 *data, UINT32 len)
{
    (VOID)data;
    (VOID)len;
    return DaguSlpiNoKernel;
}

INT32 dagu_slpi_glink_poll(VOID)
{
    return DaguSlpiNoKernel;
}

VOID dagu_slpi_glink_fastrpc_diag(QcomGlinkStats *statsOut, UINT32 *lcidOut, UINT32 *rcidOut,
                                 UINT32 *unkOpensOut, CHAR8 *unkNamesOut, UINTN unkNamesCap)
{
    if (statsOut != 0) {
        UINT8 *p = (UINT8 *)statsOut;
        UINTN i;
        for (i = 0u; i < sizeof(*statsOut); ++i) p[i] = 0u;
    }
    if (lcidOut != 0) *lcidOut = 0u;
    if (rcidOut != 0) *rcidOut = 0u;
    if (unkOpensOut != 0) *unkOpensOut = 0u;
    if (unkNamesOut != 0 && unkNamesCap != 0u) unkNamesOut[0] = '\0';
}

#else /* DAGU_SLPI_KERNEL */

#include "scm/QcomScm.h"   /* package/soc/Qcom/scm: SMC ids and the IPCC doorbell registers */
#include "scm/QcomMdt.h"   /* the MDT/PIL image parser */
#include "scm/QcomPas.h"   /* the parameterised PAS loader + kQcomPasAdspPolicy */
#include "ipc/QcomSmem.h"  /* SMEM TOC/partition/item reader */
#include "ipc/QcomSmp2p.h" /* the SMP2P item layout */
#include "ipc/QcomGlink.h" /* the GLINK transport */
#include "ipc/QcomFastRpc.h" /* QCOM_FASTRPC_GLINK_CHANNEL: the second channel's name */
#include "ipc/QcomQmp.h"   /* the AOSS mailbox */
#include "ipc/QcomSee.h"   /* the pure-integer SEE/QMI codec (S3-1) */
#include "rpmh/DaguRpmh.h" /* the ARC rail survey (read-only; see the header comment) */
#include "fs/DaguFatFs.h"  /* the FAT32/FAT16 reader */
#include "debug/DebugUtil.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>   /* kernel_thread_start / thread_terminate (the async entry point) */
#include <mach/mach_time.h>
#include <string.h>

/* The UFS partition reader the boot already has (package/Drivers/UfsDisk, forced into the
 * kernel image). Weak: a kernel built without it still links and the probe reports
 * DaguSlpiNoUfs instead of pretending. Same declaration as DaguAdspLoad.cpp. */
extern "C" INT32 native_ufs_part_find(const CHAR8 *name, UINT32 *lun, UINT64 *first,
                                     UINT64 *blocks) __attribute__((weak_import));
extern "C" INT32 native_ufs_part_read(UINT32 lun, UINT64 lba, UINT32 blocks, VOID *dst)
    __attribute__((weak_import));

namespace {

/* ---------------------------------------------------------------------------------------------
 * Windows and register helpers
 * ------------------------------------------------------------------------------------------- */
struct Window {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

/* SMEM, IPCC and TCSR stay mapped for the life of the kernel (the console's own GLINK poll
 * reuses them); the QMP and carveout windows are released as soon as their step is over. */
Window gSmemWindow = {};
Window gIpccWindow = {};
Window gTcsrWindow = {};
Window gQmpWindow = {};
Window gCarveoutWindow = {};

BOOL mapWindow(Window *window, UINT64 base, UINT64 bytes, IOOptionBits options)
{
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
    /* IOKit signature: IOPhysicalAddress / IOByteCount / IOOptionBits are IOKit's own types. */
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (!memory) return false;
    window->map = memory->map(options);
    memory->release();
    window->va = window->map
                     ? reinterpret_cast<volatile UINT8 *>(window->map->getVirtualAddress())
                     : nullptr;
    return window->va != nullptr;
}

VOID unmapWindow(Window *window)
{
    if (window->map) window->map->release();
    window->map = nullptr;
    window->va = nullptr;
}

/* Send-side only: after S3-1 this file writes exactly one register, IPCC's SEND. Nothing here
 * reads a device register any more -- the receive path is SMEM polling (see ipccRing). */
VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *reinterpret_cast<volatile UINT32 *>(base + offset) = value;
}

UINT32 nowMs(VOID)
{
    UINT64 nanoseconds = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return (UINT32)(nanoseconds / 1000000ull);
}

/* Clean and invalidate [p, p + bytes) to the point of coherency, then a full barrier: the
 * secure world reads the metadata through its own mapping, so the bytes must have left this
 * core's caches first. Line size from CTR_EL0, as in DaguAdspLoad.cpp's cleanToPoc(). */
VOID cleanToPoc(const VOID *p, UINTN bytes)
{
    UINT64 ctr = 0u;
    UINTN line;
    ADDRESS start;
    ADDRESS end;
    ADDRESS at;

    if (!p || !bytes) return;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line = (UINTN)(4u) << ((UINT32)(ctr >> 16) & 15u);
    start = PTR_TO_ADDR(p) & ~(ADDRESS)(line - 1u);
    end = PTR_TO_ADDR(p) + bytes;
    for (at = start; at < end; at += line) {
        __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---------------------------------------------------------------------------------------------
 * The record, and the two latches around it
 * ------------------------------------------------------------------------------------------- */
DaguSlpiProbeState gState = {};

/* The record the round in flight is filling, in .bss instead of on a stack.
 *
 * DaguSlpiProbeState is 1,808 bytes. On the kernel stack it was the single largest contributor
 * to the 16 KiB XNU thread-stack overflow that panicked inside `step 6: qcomPasLoad()`
 * (probeThread 2,240 B + probeRun 1,888 B + FrRun 1,408 B + the FAT pair 8,592 B). It is
 * private to whichever round holds gBusy -- the two starters exchange a CAS on gBusy before
 * they touch it, and probeRun()/seeRun() are the only users -- so one file-scope record is
 * exactly as safe as one stack record, and the frame drops to nothing. */
DaguSlpiProbeState gWorkState = {};
/* The record the round currently in flight is filling. probeLocked() works on a *local* copy of
 * the record and publishes it with `gState = state` when it returns, but glinkReceive() runs
 * inside qcom_glink_poll() *during* the round -- without this pointer every QRTR frame it
 * decoded (HELLO, the whole NEW_SERVER directory) would be overwritten with zeros a few lines
 * later, and sendHello()/sendNewLookup() would read remoteNode == 0 and address node 1 instead
 * of the SSC. One writer at a time: gBusy serialises rounds. */
DaguSlpiProbeState *gActiveState = nullptr;

DaguSlpiProbeState *activeState(VOID)
{
    return (gActiveState != nullptr) ? gActiveState : &gState;
}
/* The PAS half is latched: a second PAS_AUTH_AND_RESET over a running SLPI is refused by the
 * secure world, so a repeated round re-observes the live link instead of resetting it. */
volatile UINT32 gBooted = 0u;
volatile UINT32 gBusy = 0u;
/* S3-1: the async starter's own latch, distinct from gBusy. gRunning says "a probe thread
 * exists", gBusy says "a round is inside probeRun()", so a thread that failed to start never
 * looks like a round that failed and `sensor.slpi` can report either. */
volatile UINT32 gRunning = 0u;
volatile UINT32 gAsyncDryRun = 0u;
/* S3-1 Wave 2: which round the next thread runs -- the dryrun/full probe pair, or the SEE
 * client. Published before kernel_thread_start() and read once by probeThread(); the two are
 * never both set, because gRunning serialises the starters. */
volatile UINT32 gAsyncSee = 0u;

/* ---------------------------------------------------------------------------------------------
 * SMEM: the APPS <-> SSC partition (host 0 <-> host 3) under the TCSR hardware mutex.
 * ------------------------------------------------------------------------------------------- */
constexpr UINT32 kMutexBit = 1u;
constexpr UINT32 kMutexTries = 1000u;
constexpr UINT32 kMutexDelayUs = 20u;

QcomSmem gSmem = {};
QcomSmemPartition gPart = {};
QcomSmp2p gSmp2p = {};

BOOL lockSmem(UINT32 *waits)
{
    volatile UINT32 *value;
    UINT32 spin;

    if (!gTcsrWindow.va) return false;
    value = reinterpret_cast<volatile UINT32 *>(gTcsrWindow.va +
                                                DAGU_SLPI_TCSR_MUTEX_STRIDE *
                                                    DAGU_SLPI_TCSR_MUTEX_INDEX);
    for (spin = 0; spin < kMutexTries; ++spin) {
        if ((*value & kMutexBit) == 0u) {
            *value = *value | kMutexBit;
            __asm__ volatile("dsb sy" ::: "memory");
            if ((*value & kMutexBit) != 0u) {
                if (waits) *waits = spin;
                return true;
            }
        }
        IODelay(kMutexDelayUs);
    }
    return false;
}

VOID unlockSmem(VOID)
{
    volatile UINT32 *value;
    if (!gTcsrWindow.va) return;
    value = reinterpret_cast<volatile UINT32 *>(gTcsrWindow.va +
                                                DAGU_SLPI_TCSR_MUTEX_STRIDE *
                                                    DAGU_SLPI_TCSR_MUTEX_INDEX);
    *value = *value & ~kMutexBit;
    __asm__ volatile("dsb sy" ::: "memory");
}

INT32 smemItem(UINT16 item, UINT32 *offset, UINT32 *size)
{
    return qcom_smem_find(&gSmem, &gPart, item, offset, size);
}

/* Allocates (or adopts) one SMEM item of the host-3 partition. QcomSmemExists is success for
 * this driver: the bootloader or a previous round may have made it, and both are the same
 * item with the same contract. */
INT32 smemEnsure(UINT16 item, UINT32 bytes)
{
    UINT32 waits = 0u;
    INT32 rc;

    if (!lockSmem(&waits)) return -16;
    rc = qcom_smem_alloc(&gSmem, &gPart, item, bytes);
    unlockSmem();
    if (rc == QcomSmemExists) return QcomSmemOk;
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * IPCC doorbells: client 4 (SSC), GLINK on signal 0 and SMP2P on signal 2.
 * ------------------------------------------------------------------------------------------- */
/* Send only. 0x00408000 is shared with the ADSP: DaguAdspLoad.cpp already attached
 * DAGU_IPCC_INTID and its handler clears RECV_ID, so a second reader here would steal its
 * doorbells, and enabling client 4's receive interrupt would hand the SSC column to an owner
 * that never clears it -- an interrupt storm on a line this file does not own. The SSC's answer
 * is polled out of shared memory instead (SMP2P item 481 and the GLINK RX FIFO), which is also
 * the only kind of polling a shared mailbox tolerates. */
VOID ipccRing(UINT32 client, UINT32 signal)
{
    if (!gIpccWindow.va) return;
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gIpccWindow.va, QCOM_IPCC_SEND, QcomIpccId(client, signal));
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---------------------------------------------------------------------------------------------
 * Firmware: modem_a / modem / modem_b -> FAT32 -> image/slpi.mdt + image/slpi.bNN
 * ------------------------------------------------------------------------------------------- */
struct FatContext {
    UINT32 lun;
};

DaguFatVolume gVolume = {};
DaguFatFile gMdtFile = {};
QcomMdtImage gMdt = {};
UINT8 gMdtBuffer[DAGU_SLPI_MDT_BYTES] = {};
UINT8 gChunk[DAGU_SLPI_CHUNK_BYTES] = {};

INT32 fatReadBlocks(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    const FatContext *fat = static_cast<const FatContext *>(context);
    if (!native_ufs_part_read || !fat || !dst) return DaguFatIoError;
    return native_ufs_part_read(fat->lun, lba4k, count4k, dst) ? 0 : DaguFatIoError;
}

INT32 mdtRead(void *context, UINT64 offset, void *to, BYTES length)
{
    (VOID)context;
    if (!to || offset > (UINT64)DAGU_SLPI_MDT_BYTES) return QcomMdtReadError;
    if ((UINT64)length > (UINT64)DAGU_SLPI_MDT_BYTES - offset) return QcomMdtReadError;
    memcpy(to, gMdtBuffer + (UINTN)offset, length);
    return 0;
}

/* "image/slpi.bXY": the two digits are the DECIMAL program-header index, which is the name the
 * split-image convention writes (mdt_loader.c's "b%02d"), not a hex nibble pair. */
BOOL segmentPath(UINT32 index, CHAR8 *path)
{
    const CHAR8 prefix[] = DAGU_SLPI_SEGMENT_PATH;
    UINT32 i;

    if (index >= 100u) return false; /* two digits only: never truncate to a wrong file */
    for (i = 0; i < (UINT32)sizeof(prefix); ++i) path[i] = prefix[i];
    path[12] = (CHAR8)('0' + (index / 10u) % 10u);
    path[13] = (CHAR8)('0' + index % 10u);
    return true;
}

/* Mounts one candidate partition and locates image/slpi.mdt in it. */
BOOL firmwareOnPartition(const CHAR8 *name, FatContext *context)
{
    UINT32 lun = 0u;
    UINT64 first = 0u;
    UINT64 blocks = 0u;

    if (!native_ufs_part_find || !native_ufs_part_find(name, &lun, &first, &blocks) || !blocks) {
        return false;
    }
    context->lun = lun;
    if (dagu_fat_mount(&gVolume, fatReadBlocks, context, first, blocks) != DaguFatOk) {
        return false;
    }
    return dagu_fat_find_path(&gVolume, DAGU_SLPI_MDT_PATH, &gMdtFile) == DaguFatOk;
}

/* Reads image/slpi.mdt and parses its ELF program headers; the loadable set must fit the
 * 47 MiB carveout the DT reserves for PAS 12. */
INT32 loadFirmwareHeaders(DaguSlpiProbeState *out, FatContext *context)
{
    static const CHAR8 *const kPartitions[] = {"modem_a", "modem", "modem_b"};
    BOOL mounted = false;
    const CHAR8 *chosen = nullptr;
    UINT32 index;

    for (index = 0; index < ARRAY_SIZE(kPartitions) && !mounted; ++index) {
        if (firmwareOnPartition(kPartitions[index], context)) {
            mounted = true;
            chosen = kPartitions[index];
        }
    }
    if (!mounted || !chosen) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "no FAT32 %s on modem_a/modem/modem_b\n",
                 DAGU_SLPI_MDT_PATH);
        return DaguSlpiNoFirmware;
    }
    out->fatMounted = true;
    for (index = 0; chosen[index] != 0 && index + 1u < DAGU_SLPI_PART_NAME; ++index) {
        out->firmwarePart[index] = chosen[index];
    }

    out->mdtFound = true;
    out->mdtBytes = gMdtFile.size;
    if (gMdtFile.size == 0u || gMdtFile.size > DAGU_SLPI_MDT_BYTES) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi.mdt is %u bytes; buffer is %u\n",
                 (unsigned)gMdtFile.size, (unsigned)DAGU_SLPI_MDT_BYTES);
        return QcomMdtTooSmall;
    }
    if (dagu_fat_read_file(&gVolume, &gMdtFile, 0u, gMdtBuffer, gMdtFile.size) != DaguFatOk) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi.mdt read failed (%u bytes)\n",
                 (unsigned)gMdtFile.size);
        return DaguFatIoError;
    }

    out->mdtRc = qcom_mdt_parse(&gMdt, gMdtFile.size, mdtRead, nullptr);
    if (out->mdtRc != QcomMdtOk) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi.mdt parse rc=%d\n", (int)out->mdtRc);
        return out->mdtRc;
    }
    out->mdtPieces = qcom_mdt_piece_count(&gMdt);
    out->mdtRelocSpan = gMdt.reloc_span;
    out->carveoutOk = qcom_mdt_check_carveout(&gMdt, DAGU_SLPI_CARVEOUT_PHYS,
                                              DAGU_SLPI_CARVEOUT_SIZE) == QcomMdtOk;
    if (!out->carveoutOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                  "slpi image does not fit the carveout: min=0x%llx span=0x%llx size=0x%llx\n",
                  (unsigned long long)gMdt.min_paddr, (unsigned long long)gMdt.reloc_span,
                  (unsigned long long)DAGU_SLPI_CARVEOUT_SIZE);
        return QcomMdtNoSpace;
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
              "slpi.mdt %u B part=%s pieces=%u min=0x%llx span=0x%llx\n",
              (unsigned)out->mdtBytes, out->firmwarePart, (unsigned)out->mdtPieces,
              (unsigned long long)gMdt.min_paddr, (unsigned long long)out->mdtRelocSpan);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * SMP2P: item 481 "slave-kernel" (READY / FATAL / UNVOTE / STOP_ACK) and item 424 crash text.
 * ------------------------------------------------------------------------------------------- */
INT32 smp2pSlaveBits(DaguSlpiProbeState *out, UINT32 *bits)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    volatile UINT32 *in;
    QcomSmp2p view = {};
    INT32 entry;

    if (smemItem((UINT16)DAGU_SLPI_SMP2P_ITEM_IN, &offset, &size) != QcomSmemOk) return 0;
    if (size < QCOM_SMP2P_ITEM_BYTES) return 0;
    out->smp2pInOffset = offset;
    out->smp2pInSize = size;
    in = reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + offset);
    if (qcom_smp2p_check_in(in, (UINT16)DAGU_SLPI_SMEM_HOST_APPS,
                            (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE) != QcomSmp2pOk) {
        return 0;
    }
    view.in = in;
    view.local_pid = (UINT16)DAGU_SLPI_SMEM_HOST_APPS;
    view.remote_pid = (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE;
    entry = qcom_smp2p_find_in(&view, DAGU_SLPI_SMP2P_ENTRY_IN);
    if (entry < 0) return 0;
    *bits = qcom_smp2p_in_value(&view, entry);
    return 1;
}

/* Item 424 (SLPI crash reason, global partition): 48 printable bytes, NUL terminated. */
BOOL readCrashReason(DaguSlpiProbeState *out)
{
    QcomSmemPartition global = {};
    UINT32 offset = 0u;
    UINT32 size = 0u;
    UINT32 n = 0u;

    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) !=
        QcomSmemOk) {
        return false;
    }
    if (qcom_smem_find(&gSmem, &global, (UINT16)DAGU_SLPI_ITEM_CRASH, &offset, &size) !=
            QcomSmemOk ||
        size == 0u) {
        return false;
    }
    out->crashPresent = true;
    out->crashSize = size;
    for (; n < DAGU_SLPI_CRASH_TEXT && n < size; ++n) {
        const UINT8 value = gSmemWindow.va[offset + n];
        if (value == 0u) break;
        /* Printable ASCII only: an unknown build must not put control bytes on the console. */
        out->crashReason[n] = (value >= 0x20u && value <= 0x7eu) ? (CHAR8)value : '.';
    }
    out->crashReason[n] = 0;
    return n != 0u;
}

/* ---------------------------------------------------------------------------------------------
 * AOSS QMP: the load_state mailbox, best effort (the reference board treats a refusal as
 * non-fatal, and so does this probe: the PAS call is what actually starts the remote).
 * ------------------------------------------------------------------------------------------- */
VOID qmpKick(VOID *context)
{
    (VOID)context;
    /* The AOSS QMP doorbell is the AOP's: IPCC client 0 with the GLINK_QMP signal. Ringing
     * client 4 here was the wrong mailbox -- it woke the SSC column (shared with the ADSP's
     * line) for a message the AOP was supposed to receive. */
    ipccRing(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

INT32 qmpLoadState(DaguSlpiProbeState *out)
{
    QcomQmp qmp = {};
    QcomQmpProbe probe = {};
    UINT32 started;
    INT32 state;

    if (!gQmpWindow.va) return -12;

    /* Read-only before anything else. 0x0C300000 is the *shared* AOSS mailbox: DaguAdspLoad
     * opened the link at boot, and qcom_qmp_init() + the handshake would rewrite the descriptor
     * of a channel the ADSP is using. qcom_qmp_probe() only reads, so this is the one safe way
     * to ask "is somebody home". `open` means both link and both channel states are UP, i.e.
     * the channel is usable as it is -- and then this driver must not touch it. */
    if (qcom_qmp_probe(reinterpret_cast<volatile UINT32 *>(gQmpWindow.va), DAGU_SLPI_QMP_SIZE,
                       &probe) == 0 &&
        probe.open != 0u) {
        out->qmpShared = TRUE;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "AOSS QMP already open (shared with ADSP), skipping re-init\n");
        return 0;
    }

    qcom_qmp_init(&qmp, reinterpret_cast<volatile UINT32 *>(gQmpWindow.va), DAGU_SLPI_QMP_SIZE,
                  qmpKick, nullptr);
    started = nowMs();
    for (;;) {
        state = qcom_qmp_step(&qmp);
        if (state == QcomQmpOpen) break;
        if (state < 0) return state;
        if ((UINT32)(nowMs() - started) >= DAGU_SLPI_QMP_OPEN_MS) return DaguSlpiTimeout;
        IOSleep(2);
    }

    if (qcom_qmp_send(&qmp, dagu_slpi_qmp_load_state()) != QcomQmpSending) return -5;
    started = nowMs();
    for (;;) {
        state = qcom_qmp_step(&qmp);
        if (state == QcomQmpOpen) return 0;
        if (state < 0) return state;
        if ((UINT32)(nowMs() - started) >= DAGU_SLPI_QMP_SEND_MS) {
            qcom_qmp_abandon(&qmp);
            return DaguSlpiTimeout;
        }
        IOSleep(2);
    }
}

/* ---------------------------------------------------------------------------------------------
 * The four PAS steps: one qcomPasLoad() with kQcomPasAdspPolicy.
 *
 * This file supplies only what needs IOKit and this board's storage: a < 4 GiB DMA metadata
 * buffer, one write-combined mapping of the carveout (released by the loader before AUTH), the
 * per-piece copy out of image/slpi.bNN, and the two PoC cleans. The metadata descriptor is
 * retained past AUTH by the policy, so releasing it is this file's job.
 * ------------------------------------------------------------------------------------------- */
IOBufferMemoryDescriptor *gMetadata = nullptr;

VOID releaseMetadata(VOID)
{
    if (!gMetadata) return;
    gMetadata->complete();
    gMetadata->release();
    gMetadata = nullptr;
}

VOID *pasMapCarveout(VOID *context, UINT64 pa, UINT64 size)
{
    (VOID)context;
    if (!mapWindow(&gCarveoutWindow, pa, size, kIOMapAnywhere | kIOMapWriteCombineCache)) {
        return nullptr;
    }
    return const_cast<UINT8 *>(gCarveoutWindow.va);
}

VOID pasUnmapCarveout(VOID *context, VOID *va)
{
    (VOID)context;
    (VOID)va;
    unmapWindow(&gCarveoutWindow);
}

INT32 pasAllocMeta(VOID *context, UINT64 bytes, UINT64 *paOut, VOID **vaOut)
{
    IOBufferMemoryDescriptor *descriptor;
    UINT8 *va;
    UINT64 pa;

    (VOID)context;
    descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        /* 0xFFFFF000ULL, not 0xFFFFFFF000ULL: the FastRPC/DSP side addresses this buffer with a
         * 32-bit device address, and the dagu DMA rule is a strict < 4 GiB window. A 40-bit mask
         * would let the allocator hand back an address above 4 GiB that the DSP can never
         * translate or reach through the bypass SID. */
        (IOByteCount)bytes, 0xFFFFF000ULL);
    if (!descriptor || descriptor->prepare() != kIOReturnSuccess) {
        if (descriptor) descriptor->release();
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "metadata buffer %llu B alloc failed\n",
                  (unsigned long long)bytes);
        return -1;
    }
    va = static_cast<UINT8 *>(descriptor->getBytesNoCopy());
    pa = (UINT64)descriptor->getPhysicalSegment(0, nullptr);
    if (!va || !pa) {
        descriptor->complete();
        descriptor->release();
        return -1;
    }
    gMetadata = descriptor;
    if (paOut) *paOut = pa;
    if (vaOut) *vaOut = va;
    return 0;
}

VOID pasFreeMeta(VOID *context, VOID *va, UINT64 pa, UINT64 bytes)
{
    (VOID)context;
    (VOID)va;
    (VOID)pa;
    (VOID)bytes;
    releaseMetadata();
}

VOID pasCleanDcache(VOID *context, const VOID *va, UINT64 pa, UINT64 bytes)
{
    (VOID)context;
    (VOID)pa;
    if (va) {
        cleanToPoc(va, (UINTN)bytes);
    } else {
        /* dc civac needs a virtual address; never hand it a physical one. */
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

VOID pasBarrier(VOID *context)
{
    (VOID)context;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* One PT_LOAD piece, read through gChunk so no piece size can overflow the stack. */
INT32 pasCopySegment(VOID *context, UINT32 index, UINT64 offset, UINT8 *dst, UINT64 len)
{
    DaguSlpiProbeState *out = static_cast<DaguSlpiProbeState *>(context);
    QcomMdtPiece piece = {};
    CHAR8 path[DAGU_SLPI_SEGMENT_PATH_BYTES + 4u] = {};
    DaguFatFile segment = {};
    UINT64 done = 0u;

    if (!dst) return -1;
    if (qcom_mdt_piece_layout(&gMdt, index, &piece) != QcomMdtOk) return -1;
    if (piece.file_size == 0u || offset > piece.file_size || len > piece.file_size - offset) {
        return -1;
    }
    if (!segmentPath(index, path)) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "segment %u: no b%02u file name\n", (unsigned)index,
                  (unsigned)index);
        return -1;
    }
    if (dagu_fat_find_path(&gVolume, path, &segment) != DaguFatOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "segment %u: %s missing\n", (unsigned)index, path);
        return -1;
    }
    if (segment.size < piece.file_size) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "%s is %u B, the header says %u\n", path,
                  (unsigned)segment.size, (unsigned)piece.file_size);
        return -1;
    }
    while (done < len) {
        UINT32 take = (UINT32)(len - done);
        if (take > DAGU_SLPI_CHUNK_BYTES) take = DAGU_SLPI_CHUNK_BYTES;
        if (dagu_fat_read_file(&gVolume, &segment, offset + done, gChunk, take) != DaguFatOk) {
            return -1;
        }
        memcpy(dst + done, gChunk, take);
        done += take;
    }
    if (out) out->segmentBytes += len;
    return 0;
}

/* Which stage a QcomPas refusal belongs to, so `stage` keeps saying both where the round got
 * to and where it stopped. */
INT32 pasStageFor(INT32 status)
{
    switch (status) {
    case QcomPasScmMemSetup:
        return DaguSlpiStageLoaded;
    case QcomPasScmAuthAndReset:
        return DaguSlpiStageStarted;
    default:
        return DaguSlpiStageFirmware;
    }
}

INT32 loadImage(DaguSlpiProbeState *out)
{
    QcomPasMemOps ops = {};
    QcomPasSource source = {};
    QcomPasRequest request = {};
    QcomPasResult result = {};
    const UINT64 metaBlob = qcom_mdt_metadata_size(&gMdt);
    INT32 rc;

    out->metaBytes = metaBlob;
    if (metaBlob == 0u || metaBlob > DAGU_SLPI_META_MAX) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "metadata blob %llu B (max %u)\n",
                  (unsigned long long)metaBlob, (unsigned)DAGU_SLPI_META_MAX);
        return QcomPasMetaTooLarge;
    }

    ops.mapCarveout = pasMapCarveout;
    ops.unmapCarveout = pasUnmapCarveout;
    ops.allocMeta = pasAllocMeta;
    ops.freeMeta = pasFreeMeta;
    ops.cleanDcache = pasCleanDcache;
    ops.barrier = pasBarrier;

    source.read = mdtRead;
    source.readContext = nullptr;
    source.copySegment = pasCopySegment;
    source.segmentContext = out;

    request.image = &gMdt;
    request.source = &source;
    request.policy = &kQcomPasAdspPolicy;
    request.pasId = DAGU_SLPI_PAS_ID;
    request.carveoutPa = DAGU_SLPI_CARVEOUT_PHYS;
    request.carveoutSize = DAGU_SLPI_CARVEOUT_SIZE;

    rc = qcomPasLoad(&request, &ops, &result);
    releaseMetadata();

    out->metaPa = result.metaPa;
    out->pasInitRc = (result.scmRc[QCOM_PAS_SCM_INIT_IMAGE] == QCOM_PAS_STEP_UNUSED)
                         ? 0
                         : result.scmRc[QCOM_PAS_SCM_INIT_IMAGE];
    out->pasMemRc = (result.scmRc[QCOM_PAS_SCM_MEM_SETUP] == QCOM_PAS_STEP_UNUSED)
                        ? 0
                        : result.scmRc[QCOM_PAS_SCM_MEM_SETUP];
    out->pasAuthRc = (result.scmRc[QCOM_PAS_SCM_AUTH] == QCOM_PAS_STEP_UNUSED)
                         ? 0
                         : result.scmRc[QCOM_PAS_SCM_AUTH];
    out->pasMemSetupBytes = (result.scmRc[QCOM_PAS_SCM_MEM_SETUP] == QCOM_PAS_STEP_UNUSED)
                                ? 0u
                                : (UINT32)DAGU_SLPI_CARVEOUT_SIZE;
    out->segmentsLoaded = result.segments;
    out->carveoutUnmapped = (gCarveoutWindow.va == nullptr);

    if (rc != QcomPasOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "PAS load refused: %s (%d) span=0x%llx segments=%u\n",
                  qcomPasStatusName(rc), (int)rc, (unsigned long long)result.imageSpan,
                  (unsigned)result.segments);
        return rc;
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
              "PAS 12: init meta 0x%llx+%llu seg=%u/%llu B mem=0x%llx+0x%llx auth=%d unmap=%u\n",
              (unsigned long long)out->metaPa, (unsigned long long)metaBlob,
              (unsigned)out->segmentsLoaded, (unsigned long long)out->segmentBytes,
              (unsigned long long)DAGU_SLPI_CARVEOUT_PHYS,
              (unsigned long long)DAGU_SLPI_CARVEOUT_SIZE, (int)out->pasAuthRc,
              out->carveoutUnmapped ? 1u : 0u);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * GLINK: the "IPCRTR" channel on items 478/479/480 of the host-3 partition.
 * ------------------------------------------------------------------------------------------- */
QcomGlink gLink = {};
QcomGlinkChannel *gChannel = nullptr;
UINT8 gIntentStorage[DAGU_SLPI_GLINK_INTENT_TOTAL] = {};
/* fdt.dts:7144's qcom,intents list has a 0x2000 tier; a pool smaller than that refuses the
 * remote's RX_INTENT_REQ for anything above it (the "iref" counter in the status line). */
static_assert(DAGU_SLPI_GLINK_INTENT_BYTES >= 0x2000u,
              "the IPCRTR intent pool must cover the DT's 0x2000 tier");
static_assert(DAGU_SLPI_GLINK_INTENT_TOTAL >= 0x8000u,
              "the IPCRTR intent pool must hold at least 32 KiB");
volatile UINT32 gChannelUp = 0u;
volatile UINT32 gQrtrSeen = 0u;   /* a frame arrived (any type) */
volatile UINT32 gHelloSeen = 0u;  /* the remote said HELLO */
volatile UINT32 gServerSeen = 0u; /* the remote announced a NEW_SERVER */
volatile UINT32 gReplyWindow = 0u;/* frames that arrive now count as answers */

VOID glinkKick(VOID *context)
{
    (VOID)context;
    ipccRing(kDaguSlpiIpccClientSsc, DAGU_SLPI_IPCC_SIGNAL_GLINK);
}

VOID glinkState(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    (VOID)context;
    (VOID)channel;
    gChannelUp = up ? 1u : 0u;
}

/* ---- S3-FastRPC Wave 1B: the shared-link gate ---------------------------------------------
 *
 * One QcomGlink, two channels ("IPCRTR" for QRTR/SEE and "fastrpcglink-apps-dsp" for FastRPC), so
 * every open / poll / send on the link runs under this gate. It is a home-grown atomic spin lock
 * rather than an IOLock/IOSimpleLock for two reasons:
 *
 *   - it must be reentrant for the same thread, because qcom_glink_poll() calls glinkReceive(),
 *     which may answer on the spot (seeSendResumeTxOnce's one qcom_glink_send), and a
 *     non-recursive lock would deadlock against itself inside the receive callback;
 *   - it must never allocate or sleep to acquire: the FastRPC engine and a `sensor.slpi see`
 *     round both take it from kernel threads, and IOLockAlloc()/lck_mutex_alloc() would need a
 *     lazy allocation race this file does not want.
 *
 * The discipline that makes a spin lock safe here: no IOSleep, and nothing that can sleep, while
 * the gate is held. glinkSend() therefore takes it per attempt and drops it before its 1 ms
 * retry sleep, and every critical section is one bounded FIFO drain long (qcom_glink_poll never
 * waits). A nested take from the owning thread only bumps the depth, so no self-deadlock.
 * ------------------------------------------------------------------------------------------- */
volatile UINT32 gLinkGate = 0u;
void *gLinkOwner = nullptr;
UINT32 gLinkDepth = 0u;
/* Set by probeLocked() once qcom_glink_init() has bound the SMEM FIFOs, so the FastRPC side can
 * tell "the link exists" from "the SLPI is merely booted". */
volatile UINT32 gLinkReady = 0u;
QcomGlinkChannel *gFastRpcChannel = nullptr;

BOOL linkTake(VOID)
{
    void *self = (void *)current_thread();
    UINT32 spin;

    if (__atomic_load_n(&gLinkOwner, __ATOMIC_ACQUIRE) == self) {
        gLinkDepth++;
        return FALSE;
    }
    for (spin = 0u;; ++spin) {
        if (__atomic_exchange_n(&gLinkGate, 1u, __ATOMIC_ACQUIRE) == 0u) break;
        /* Bounded, sleep-free backoff: the holder is another kernel thread inside one
         * qcom_glink_poll() pass or one qcom_glink_send(). */
        __asm__ volatile("yield" ::: "memory");
        if ((spin & 0x3FFu) == 0x3FFu) IODelay(20u);
    }
    __atomic_store_n(&gLinkOwner, self, __ATOMIC_RELEASE);
    gLinkDepth = 1u;
    return TRUE;
}

VOID linkDrop(BOOL taken)
{
    if (gLinkDepth == 0u) return;
    gLinkDepth--;
    if (gLinkDepth != 0u) return;
    __atomic_store_n(&gLinkOwner, nullptr, __ATOMIC_RELEASE);
    if (taken) __atomic_store_n(&gLinkGate, 0u, __ATOMIC_RELEASE);
}

/* How many remote OPENs are parked waiting for a local qcom_glink_channel(). */
UINT32 parkedRemote(VOID)
{
    UINT32 i;
    UINT32 n = 0u;
    for (i = 0u; i < QCOM_GLINK_MAX_PENDING_REMOTE; ++i)
        if (gLink.pending_remote[i].valid) n++;
    return n;
}

/* S3-1 Wave 2: one decoded QRTR DATA body (a QMI message). Declared here because the GLINK
 * receive callback below consumes it and the body is defined further down, next to the other
 * SEE helpers that need glinkSend()/pump(). */
VOID handleSeeQmi(UINT32 dstPort, const UINT8 *payload, UINT32 size);

/* S3-1 Wave 2 flow control (DaguSlpiCore.h has the whole story). Declared here because both
 * callers -- the receive callback and the poll that retries a credit that could not go out --
 * are defined above the SEE block. */
VOID seeResumeTx(UINT32 peerNode, UINT32 clientNode, UINT32 clientPort);
VOID seeFlushResumeTx(VOID);

/* Every GLINK message on the channel is exactly one QRTR frame. The callback runs inside
 * qcom_glink_poll(), whose buffer is only valid for this call, so everything is recorded here
 * and any answer is sent by the caller once poll() has returned. */
VOID glinkReceive(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    QcomQrtrHeader hdr = {};
    QcomQrtrControl ctrl = {};
    INT32 rc;

    DaguSlpiProbeState *st = activeState();

    (VOID)context;
    (VOID)channel;
    if (!data || length == 0u) return;
    st->qrtrBytes += length;
    rc = qcom_qrtr_decode_packet(data, length, &hdr, &ctrl);
    if (rc != QcomQrtrOk) {
        st->qrtrBadFrames++;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: %u B rejected rc=%d\n", (unsigned)length,
                  (int)rc);
        return;
    }
    gQrtrSeen = 1u;
    if (gReplyWindow != 0u) st->repliesSeen++;
    dagu_slpi_note_frame(st, hdr.type);

    /* ---- S3-1 Wave 2: QRTR flow control ----
     * A confirmed DATA frame is one of the sender's in-flight messages, and only a RESUME_TX
     * credits it back. The first device round lost exactly ten frames (6 then 4) to this:
     * QRTR_FLOW_CONTROL_LIMIT is 10, and with no credit the window never reopened. The credit
     * leaves from here rather than from pump() because it has to be on the wire before the
     * peer's next frame would be refused. */
    if (hdr.type == QCOM_QRTR_TYPE_DATA && hdr.confirmRx != 0u) {
        seeResumeTx(hdr.srcNode, hdr.dstNode, hdr.dstPort);
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: RESUME_TX -> node %u for %u:%u\n",
                  (unsigned)hdr.srcNode, (unsigned)hdr.dstNode, (unsigned)hdr.dstPort);
    }

    /* S3-1 Wave 2: a DATA frame carries one QMI message for the SEE client. The header decoder
     * already refused a `size` that runs past `length`; the second half of that rule -- a QMI
     * message is at least its 7-byte header -- is checked here so a 3-byte DATA body is
     * reported by the QMI decoder instead of being read by it. */
    if (hdr.type == QCOM_QRTR_TYPE_DATA && length >= (QCOM_QRTR_HDR_BYTES + hdr.size) &&
        hdr.size >= QCOM_SEE_QMI_HDR_BYTES) {
        handleSeeQmi(hdr.dstPort, data + QCOM_QRTR_HDR_BYTES, hdr.size);
    }

    if (hdr.type == QCOM_QRTR_TYPE_HELLO) {
        gHelloSeen = 1u;
        if (st->helloNode == 0u) {
            st->helloNode = hdr.srcNode;
            st->helloPort = hdr.srcPort;
        }
        st->remoteNode = hdr.srcNode;
        st->remotePort = hdr.srcPort;
    } else if (qcom_qrtr_type_is_ctrl(hdr.type)) {
        if (hdr.srcNode != 0u) st->remoteNode = hdr.srcNode;
        if (hdr.srcPort != 0u) st->remotePort = hdr.srcPort;
        if (hdr.type == QCOM_QRTR_TYPE_NEW_SERVER) {
            gServerSeen = 1u;
            /* INFO, not DEBUG: the service directory is the answer S3-1 reads off the serial
             * console, one line per announced service. */
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "qrtr NEW_SERVER svc=%u inst=0x%x node=%u port=%u\n",
                     (unsigned)ctrl.service, (unsigned)ctrl.instance, (unsigned)ctrl.node,
                     (unsigned)ctrl.port);
            (VOID)dagu_slpi_note_service(st, ctrl.service, ctrl.instance, ctrl.node, ctrl.port);
        }
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: %s %u B src=%u/%u size=%u\n",
              qcom_qrtr_type_name(hdr.type), (unsigned)length, (unsigned)hdr.srcNode,
              (unsigned)hdr.srcPort, (unsigned)hdr.size);
}

/* One poll round: bind the SSC's FIFO as soon as it exists (it makes 480 while its own GLINK
 * initialises), then move the state machine. Never waits, never reads a doorbell register: the
 * ring buffers in SMEM are the whole receive path. */
INT32 glinkService(VOID)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;

    /* A RESUME_TX that found no free remote intent from inside the receive callback is owed to
     * the peer; this is the owner's thread trying again, never a nested poll. */
    seeFlushResumeTx();

    if (gLink.rx.data == nullptr &&
        smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk &&
        size >= DAGU_SLPI_GLINK_RX_MIN) {
        DaguSlpiProbeState *st = activeState();
        BOOL took = linkTake();
        st->smemGlinkRxOff = offset;
        st->smemGlinkRxSize = size;
        qcom_glink_set_rx(&gLink, gSmemWindow.va + offset, size);
        linkDrop(took);
    }
    {
        BOOL took = linkTake();
        const INT32 rc = qcom_glink_poll(&gLink);
        linkDrop(took);
        return rc;
    }
}

INT32 glinkSend(const UINT8 *frame, UINT32 bytes)
{
    UINT32 tries;

    if (!gChannel || gChannelUp == 0u) return QcomGlinkNotOpen;
    for (tries = 0; tries < 20u; ++tries) {
        BOOL took = linkTake();
        const INT32 rc = qcom_glink_send(&gLink, gChannel, frame, bytes);
        linkDrop(took);
        if (rc == QcomGlinkOk || rc != QcomGlinkAgain) return rc;
        (VOID)glinkService();
        IOSleep(1);
    }
    return QcomGlinkAgain;
}

/* ---------------------------------------------------------------------------------------------
 * QRTR answers: one HELLO and one NEW_LOOKUP(service 400), each in its own 52-byte frame.
 * ------------------------------------------------------------------------------------------- */
UINT8 gTxFrame[64] = {};

VOID sendHello(UINT32 dstNode)
{
    const INT32 bytes = qcom_qrtr_encode_hello(gTxFrame, sizeof(gTxFrame),
                                               DAGU_SLPI_QRTR_LOCAL_NODE, dstNode);
    if (bytes <= 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "qrtr hello encode rc=%d\n", (int)bytes);
        return;
    }
    if (glinkSend(gTxFrame, (UINT32)bytes) == QcomGlinkOk) {
        activeState()->helloReplySent = true;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: HELLO -> node %u sent\n", (unsigned)dstNode);
    }
}

VOID sendNewLookup(UINT32 dstNode, UINT32 service)
{
    const INT32 bytes = qcom_qrtr_encode_new_lookup(gTxFrame, sizeof(gTxFrame),
                                                    DAGU_SLPI_QRTR_LOCAL_NODE, dstNode, service,
                                                    0u);
    if (bytes <= 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "qrtr lookup encode rc=%d\n", (int)bytes);
        return;
    }
    if (glinkSend(gTxFrame, (UINT32)bytes) == QcomGlinkOk) {
        DaguSlpiProbeState *st = activeState();
        st->newLookupSent = true;
        st->newLookupService = service;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: NEW_LOOKUP service %u sent\n",
                  (unsigned)service);
    }
}

/* Polls the link for up to `timeoutMs`, stopping early when `stop` says so. */
VOID pump(UINT32 timeoutMs, BOOL wantFrames)
{
    const UINT32 started = nowMs();
    for (;;) {
        (VOID)glinkService();
        if (wantFrames && gQrtrSeen != 0u) return;
        if ((UINT32)(nowMs() - started) >= timeoutMs) return;
        IOSleep(DAGU_SLPI_QRTR_POLL_MS);
    }
}

/* ---------------------------------------------------------------------------------------------
 * S3-1 Wave 2: the SEE client (`sensor.slpi see`).
 *
 * S3-0 proved the transport: PAS 12 brings the SSC up, GLINK "IPCRTR" comes up, and the name
 * service announces service 400 (SNS_REG_SVC) at a (node, port) pair -- 400:1 @ 9:11 on this
 * board. This half uses that transport to ask the sensor framework itself the one question S3
 * exists to answer: *are the physical chips behind SUIDs, and do they deliver samples?*
 *
 *   Step A  one client port (0x1001) for the whole exchange, in libssc's order:
 *           A1 polls the "registry" pseudo-sensor every 500 ms until an indication arrives;
 *           A2 then asks the "suid" self test and the six physical data types on that *same*
 *           still-open port, and waits for the 768/769 indications.
 *   Step B  for every data type that answered, one subscribe request on its own client port
 *           (10 Hz SENSOR_CONFIG for accel/gyro/mag/pressure, ON_CHANGE_CONFIG for
 *           ambient_light/proximity), a 2.5 s capture, then one DEL_CLIENT per port.
 *
 * Four details are load-bearing and are the reasons this file looks the way it does:
 *
 *   1. The client port is NEVER deleted until the round is over. qcsi purges its TX queue and
 *      tears the session down the moment a DEL_CLIENT lands, so the old "wait 1.2 s, then
 *      DEL_CLIENT 0x1001" step turned every later lookup into a write into a dead session --
 *      the transport looked up, the framework simply had nobody to answer.
 *   2. useJumbo = TRUE everywhere, like libssc: a SEE report may legitimately exceed the
 *      0x800-byte tier, and the channel now binds the 0x2000 tier of the DT's intent list
 *      (DaguSlpiCore.h, 4 x 8 KiB), so a jumbo indication has somewhere to land.
 *   3. The QRTR DATA frame is padded to the 4-byte boundary (dagu_slpi_see_wire_len). Linux'
 *      net/qrtr/qrtr.c sends `ALIGN(len, 4)` and qrtr_endpoint_post() refuses a frame whose
 *      length is not exactly that -- an unpadded frame is dropped by the remote with no error
 *      anywhere, which is the worst possible failure mode to debug from a serial console.
 *   4. Every subscription is deleted at the end of the round. A sensor streaming at 10 Hz into
 *      a channel whose reader has stopped is how the SSC's RX FIFO fills up and the whole GLINK
 *      channel wedges -- and it would keep filling it long after the probe returned.
 *
 * No floating point anywhere: the sample values stay UINT32 IEEE-754 bit patterns until
 * QcomSee.h's integer converter turns them into milli-units, and the record stores only those.
 * ------------------------------------------------------------------------------------------- */

/* Send buffer for one QRTR DATA frame: 32-byte header + a QMI request, rounded up to 4 bytes.
 * Deliberately NOT the 64-byte gTxFrame: the control frames and these never share a buffer, so a
 * HELD answer can never be overwritten by a half-written request. */
UINT8 gSeeTxFrame[DAGU_SLPI_SEE_TX_BYTES] = {};
/* The QMI request being encoded, before the QRTR header goes in front of it. */
UINT8 gSeeQmi[192] = {};
/* QcomQmiSnsInd is ~300 bytes and the decode happens inside qcom_glink_poll(); one static POD
 * keeps it off a kernel stack that also holds the caller's frames. 8-byte aligned because the
 * structure holds u64 fields. */
alignas(8) UINT8 gSeeIndPb[DAGU_SLPI_SEE_IND_BYTES] = {};
/* The 16 events one report indication may carry, and the SUID list one of them may decode to. */
QcomSeeEvent gSeeEvents[DAGU_SLPI_SEE_EVENTS] = {};
QcomSeeSuidList gSeeSuids = {};

static_assert(sizeof(QcomQmiSnsInd) <= DAGU_SLPI_SEE_IND_BYTES,
              "the SEE indicator decode buffer is smaller than the structure it holds");
static_assert(DAGU_SLPI_SEE_KINDS == (UINT32)DaguSlpiSeeKindCount,
              "the SEE channel array and the sensor kind enum have to agree");

/* ---- QRTR flow control (see DaguSlpiCore.h) ------------------------------------------------
 * One frame per confirmed DATA message. Built by hand rather than with
 * qcom_qrtr_encode_ctrl() because that helper fills the *server* arm (service/instance/node/
 * port at +4/+8/+12/+16) while RESUME_TX carries the *client* arm (node at +4, port at +8);
 * qcom_qrtr_encode_hdr() and qcom_qrtr_put_le32() are public, so the header is still the
 * tested one and only the body is written here. */
volatile UINT32 gSeeResumePending = 0u;
UINT32 gSeeResumeNode = 0u;
UINT32 gSeeResumeClient = 0u;
UINT32 gSeeResumeClientPort = 0u;

/* 52 bytes: the header plus the five words of struct qrtr_ctrl_pkt. No padding is needed (52 is
 * already a multiple of four). A single attempt and no glinkSend(): that helper may poll the
 * link, and its two callers are the receive callback and glinkService() itself. */
INT32 seeSendResumeTxOnce(UINT32 peerNode, UINT32 clientNode, UINT32 clientPort)
{
    const INT32 hdr = qcom_qrtr_encode_hdr(gSeeTxFrame, sizeof(gSeeTxFrame),
                                           QCOM_QRTR_TYPE_RESUME_TX, DAGU_SLPI_QRTR_LOCAL_NODE,
                                           QCOM_QRTR_PORT_CTRL, peerNode, QCOM_QRTR_PORT_CTRL,
                                           QCOM_QRTR_CTRL_BYTES, 0u);
    if (gChannel == nullptr || gChannelUp == 0u) return QcomGlinkNotOpen;
    if (hdr != (INT32)QCOM_QRTR_HDR_BYTES) return hdr;
    qcom_qrtr_put_le32(gSeeTxFrame + 32u, QCOM_QRTR_TYPE_RESUME_TX); /* cmd         */
    qcom_qrtr_put_le32(gSeeTxFrame + 36u, clientNode);               /* client.node */
    qcom_qrtr_put_le32(gSeeTxFrame + 40u, clientPort);               /* client.port */
    qcom_qrtr_put_le32(gSeeTxFrame + 44u, 0u);
    qcom_qrtr_put_le32(gSeeTxFrame + 48u, 0u);
    return qcom_glink_send(&gLink, gChannel, gSeeTxFrame,
                           QCOM_QRTR_HDR_BYTES + QCOM_QRTR_CTRL_BYTES);
}

/* Issues the credit, or remembers it for glinkService(). Counting a credit that never left the
 * box would be a lie, so seeResumeTx only moves on a successful send. */
VOID seeResumeTx(UINT32 peerNode, UINT32 clientNode, UINT32 clientPort)
{
    if (seeSendResumeTxOnce(peerNode, clientNode, clientPort) == QcomGlinkOk) {
        activeState()->seeResumeTx++;
        return;
    }
    gSeeResumeNode = peerNode;
    gSeeResumeClient = clientNode;
    gSeeResumeClientPort = clientPort;
    __atomic_store_n(&gSeeResumePending, 1u, __ATOMIC_RELEASE);
}

VOID seeFlushResumeTx(VOID)
{
    if (__atomic_load_n(&gSeeResumePending, __ATOMIC_ACQUIRE) == 0u) return;
    if (gChannel == nullptr || gChannelUp == 0u) return;
    if (seeSendResumeTxOnce(gSeeResumeNode, gSeeResumeClient, gSeeResumeClientPort) !=
        QcomGlinkOk) {
        return;
    }
    __atomic_store_n(&gSeeResumePending, 0u, __ATOMIC_RELEASE);
    activeState()->seeResumeTx++;
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: RESUME_TX retried for %u:%u\n",
              (unsigned)gSeeResumeClient, (unsigned)gSeeResumeClientPort);
}

/* Up to 32 bytes as hex, for the diagnostics that have to survive a serial console (a refused
 * RESP is unreadable without its sns_result/client_id TLVs). Static POD, no libc. */
const CHAR8 *seeHex32(const UINT8 *pb, UINT32 bytes)
{
    static const CHAR8 digits[] = "0123456789abcdef";
    static CHAR8 hex[3u * 32u + 2u];
    UINT32 i;
    UINTN pos = 0u;

    if (pb == nullptr) return "";
    if (bytes > 32u) bytes = 32u;
    for (i = 0u; i < bytes; ++i) {
        hex[pos++] = digits[(pb[i] >> 4) & 0x0Fu];
        hex[pos++] = digits[pb[i] & 0x0Fu];
        if (i + 1u < bytes) hex[pos++] = ' ';
    }
    hex[pos] = '\0';
    return hex;
}

/* The six sensor kinds a channel index may name, in the frozen order. */
BOOL seeKindIsOnChange(UINT32 kind)
{
    return (kind == (UINT32)DaguSlpiSeeAmbientLight || kind == (UINT32)DaguSlpiSeeProximity) ? TRUE
                                                                                            : FALSE;
}

/* Clears one record's SEE group. Called at the start of a round so a failed second attempt can
 * never be read as a continuation of the first (the S3-0 instruments are left alone: a reused
 * record keeps the boot evidence that is still true). */
VOID seeResetState(DaguSlpiProbeState *st)
{
    UINT32 kind;
    UINT32 axis;

    st->seeRan = FALSE;
    st->seeRc = 0;
    st->seeNode = 0u;
    st->seePort = 0u;
    st->seeReqSent = 0u;
    st->seeRespRx = 0u;
    st->seeRespErr = 0u;
    st->seeIndRx = 0u;
    st->seeEventRx = 0u;
    st->seeErrorEvents = 0u;
    st->seeLastSnsResult = 0u;
    st->seeResumeTx = 0u;
    st->seeClientId = 0u;
    st->seeDiscoveryDone = 0u;
    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        DaguSlpiSeeChannel *ch = &st->see[kind];
        ch->suidCount = 0u;
        ch->subscribed = 0u;
        ch->lastStatus = 0u;
        ch->lastCount = 0u;
        ch->suidLow = 0u;
        ch->suidHigh = 0u;
        ch->sampleCount = 0u;
        for (axis = 0u; axis < 3u; ++axis) ch->lastMilli[axis] = 0;
    }
}

/* One QRTR DATA frame carrying `qmi` to the SEE endpoint. srcPort is this client's own port, so
 * the answer's dstPort says which of the six conversations it belongs to. The body is padded to
 * the 4-byte boundary with zeroes (see rule 2 above) and the total length is what glinkSend()
 * hands the transport -- padding is part of the frame, not of `size`. */
INT32 seeSendQmi(DaguSlpiProbeState *st, UINT32 srcPort, const UINT8 *qmi, UINT32 qmiLen)
{
    const UINT32 wire = dagu_slpi_see_wire_len(qmiLen);
    const INT32 hdr = qcom_qrtr_encode_data_hdr(gSeeTxFrame, sizeof(gSeeTxFrame),
                                                DAGU_SLPI_QRTR_LOCAL_NODE, srcPort, st->seeNode,
                                                st->seePort, qmiLen, 0u);
    UINT32 i;

    if (qmi == nullptr || qmiLen == 0u) return DaguSlpiArgument;
    if (wire > (UINT32)sizeof(gSeeTxFrame)) return QcomGlinkTooBig;
    if (hdr != (INT32)QCOM_QRTR_HDR_BYTES) return hdr;
    for (i = 0u; i < qmiLen; ++i) gSeeTxFrame[QCOM_QRTR_HDR_BYTES + i] = qmi[i];
    for (i = QCOM_QRTR_HDR_BYTES + qmiLen; i < wire; ++i) gSeeTxFrame[i] = 0u;
    return glinkSend(gSeeTxFrame, wire);
}

/* One QRTR DEL_CLIENT for a client port this round opened. qrtr's control body repeats the type
 * in `cmd` and carries the *client's* own (node, port) in the last two fields -- that is what
 * the name service removes from its routing table, so the port is written twice on purpose.
 * 52 bytes, already a multiple of four, so no padding is involved. */
VOID seeDelClient(DaguSlpiProbeState *st, UINT32 srcPort)
{
    const INT32 bytes = qcom_qrtr_encode_ctrl(gSeeTxFrame, sizeof(gSeeTxFrame),
                                              QCOM_QRTR_TYPE_DEL_CLIENT,
                                              DAGU_SLPI_QRTR_LOCAL_NODE, srcPort, st->seeNode,
                                              st->seePort, 0u, 0u, DAGU_SLPI_QRTR_LOCAL_NODE,
                                              srcPort);
    if (bytes <= 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see: DEL_CLIENT 0x%x encode rc=%d\n",
                  (unsigned)srcPort, (int)bytes);
        return;
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see: DEL_CLIENT 0x%x -> %u:%u\n", (unsigned)srcPort,
              (unsigned)st->seeNode, (unsigned)st->seePort);
    (VOID)glinkSend(gSeeTxFrame, (UINT32)bytes);
}

/* SNS_CLIENT_REQ carrying either a sns_std_sensor_config at `rateBits` (SENSOR_CONFIG, 513) or
 * an empty sns_std_request (ON_CHANGE_CONFIG, 514), stamped with the SUID of the sensor being
 * subscribed.
 *
 * This is QcomSee.h's qcom_see_build_stream_qmi_req()/qcom_see_build_onchange_qmi_req() with
 * the discovered SUID in field 1: those two builders stamp the SUID_LOOKUP magic (0xabab...),
 * which is the "who are you" form the S3-1 golden frame pins -- a *subscription* that carries it
 * is a lookup, not a subscribe, and the DSP answers it with another SUID list. The three
 * primitives they are composed of are public, so the same bytes are produced here with the one
 * field that has to differ. */
INT32 seeBuildSubscribe(UINT8 *buf, UINTN cap, UINT16 txnId, const QcomSeeSuid *suid,
                        BOOL onchange, UINT32 rateBits)
{
    UINT8 payload[8];
    UINT8 clientReq[QCOM_SEE_CLIENT_REQ_MAX_BYTES];
    INT32 payloadLen = 0;
    INT32 reqLen;

    if (!onchange) {
        payloadLen = qcom_see_encode_sensor_config(payload, sizeof(payload), rateBits);
        if (payloadLen < 0) return payloadLen;
    }
    reqLen = qcom_see_encode_client_req(clientReq, sizeof(clientReq), suid,
                                        onchange ? QCOM_SEE_MSG_ON_CHANGE_CONFIG
                                                 : QCOM_SEE_MSG_SENSOR_CONFIG,
                                        (payloadLen > 0) ? payload : nullptr,
                                        (UINTN)payloadLen);
    if (reqLen < 0) return reqLen;
    return qcom_qmi_encode_sns_req(buf, cap, txnId, QCOM_SEE_QMI_MSG_SNS_CLIENT_REQ, clientReq,
                                   (UINTN)reqLen, FALSE);
}

/* The channel a sensor event belongs to: its own SUID first (the event message carries one when
 * the framework has no doubt), the receiving client port as the fallback (each subscription has
 * its own port, so a SUID-less event is still attributable). -1 when neither says. */
INT32 seeChannelForEvent(const DaguSlpiProbeState *st, UINT32 dstPort, const QcomSeeSuid *suid)
{
    UINT32 kind;

    if (suid != nullptr) {
        for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
            const DaguSlpiSeeChannel *ch = &st->see[kind];
            if (ch->suidCount != 0u && ch->suidLow == suid->low && ch->suidHigh == suid->high) {
                return (INT32)kind;
            }
        }
    }
    if (dstPort >= DAGU_SLPI_SEE_PORT_CLIENT_BASE &&
        (dstPort - DAGU_SLPI_SEE_PORT_CLIENT_BASE) < DAGU_SLPI_SEE_KINDS) {
        return (INT32)(dstPort - DAGU_SLPI_SEE_PORT_CLIENT_BASE);
    }
    return -1;
}

/* sns_suid_event (msg 768 under the SUID_LOOKUP magic suid): one data type and its SUIDs. The
 * first SUID is the one Step B subscribes to; the count says whether the registry knows more
 * than one instance of that chip (an ACCEL and a GYRO usually share one SUID, so both channels
 * legitimately show the same pair). */
VOID seeHandleSuidEvent(DaguSlpiProbeState *st, const QcomSeeEvent *event)
{
    DaguSlpiSeeChannel *ch;
    INT32 kind;
    INT32 rc;

    rc = qcom_see_decode_suid_event(event->payload, event->payloadLen, &gSeeSuids);
    if (rc < 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see suid: decode rc=%d len=%u\n", (int)rc,
                  (unsigned)event->payloadLen);
        return;
    }
    kind = dagu_slpi_see_kind_of_name(gSeeSuids.dataType);
    if (kind < 0) {
        /* Not one of the six -- the framework's own "suid" self test lands here, and so do
         * legitimate virtual sensors. INFO, not DEBUG: an empty list is the answer that says
         * "the IND path works, the registry simply has nothing for that name", and that is
         * exactly the line the device round is read for. */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: count=%u (not one of the six)\n",
                 gSeeSuids.dataType, (unsigned)gSeeSuids.count);
        return;
    }
    ch = &st->see[kind];
    ch->suidCount = (UINT8)(gSeeSuids.count > 255u ? 255u : gSeeSuids.count);
    if (gSeeSuids.count > 0u) {
        ch->suidLow = gSeeSuids.suid[0].low;
        ch->suidHigh = gSeeSuids.suid[0].high;
    }
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: count=%u suid=%016llx:%016llx\n",
             dagu_slpi_see_kind_name((UINT32)kind), (unsigned)ch->suidCount,
             (unsigned long long)ch->suidLow, (unsigned long long)ch->suidHigh);
}

/* SNS_STD_SENSOR_EVENT (msg 1025): the sample. Stored as milli-units; the first two samples of
 * each channel are printed at INFO because that is the proof S3-1 Wave 2 exists to produce, and
 * a 10 Hz stream must not fill the console after that. */
VOID seeHandleSensorEvent(DaguSlpiProbeState *st, UINT32 dstPort, const QcomSeeSuid *suid,
                          const QcomSeeEvent *event)
{
    QcomSeeSensorSample sample = {};
    DaguSlpiSeeChannel *ch;
    const INT32 kind = seeChannelForEvent(st, dstPort, suid);
    UINT32 axis;

    if (kind < 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see sample: no channel for dst=0x%x suid=%016llx\n",
                  (unsigned)dstPort, (unsigned long long)(suid != nullptr ? suid->low : 0u));
        return;
    }
    if (qcom_see_decode_sensor_event(event->payload, event->payloadLen, &sample) < 0) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see sample [%s]: decode failed (len=%u)\n",
                  dagu_slpi_see_kind_name((UINT32)kind), (unsigned)event->payloadLen);
        return;
    }
    ch = &st->see[kind];
    ch->sampleCount++;
    ch->lastStatus = sample.status;
    ch->lastCount = (UINT8)(sample.count > 3u ? 3u : sample.count);
    for (axis = 0u; axis < 3u; ++axis) {
        ch->lastMilli[axis] = (axis < (UINT32)sample.count) ? sample.milli[axis] : 0;
    }
    if (ch->sampleCount <= 2u) {
        /* INFO for the first two: the whole point of the 2.5 s window is this line existing. */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see sample [%s] #%u st=%u v=(%d,%d,%d)\n",
                 dagu_slpi_see_kind_name((UINT32)kind), (unsigned)ch->sampleCount,
                 (unsigned)ch->lastStatus, (int)ch->lastMilli[0], (int)ch->lastMilli[1],
                 (int)ch->lastMilli[2]);
    } else {
        LOG_VERBOSE(TAG_SENSOR, SENSOR_SLPI, "see sample [%s] #%u v=(%d,%d,%d)\n",
                    dagu_slpi_see_kind_name((UINT32)kind), (unsigned)ch->sampleCount,
                    (int)ch->lastMilli[0], (int)ch->lastMilli[1], (int)ch->lastMilli[2]);
    }
}

/* One QMI message from the SEE endpoint. Only the three shapes this client can produce or
 * provoke are decoded; anything else is one DEBUG line, because the framework is allowed to
 * send events this revision does not know. */
VOID handleSeeQmi(UINT32 dstPort, const UINT8 *payload, UINT32 size)
{
    DaguSlpiProbeState *st = activeState();
    UINT8 flag;
    UINT16 msgId;

    if (payload == nullptr || size < QCOM_SEE_QMI_HDR_BYTES) return;
    flag = payload[0];
    msgId = qcom_see_le16(payload + 3u);

    /* Every QMI message the endpoint sends us, one line, before any decoding: the device
     * round's job is to explain a *sequence* (registry, suid, six data types), and that is
     * only possible when each arriving message names its own direction, msg id and length. */
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see qmi: dst=0x%x flag=0x%02x msg=0x%04x len=%u\n",
              (unsigned)dstPort, (unsigned)flag, (unsigned)msgId, (unsigned)size);

    /* ---- SNS_CLIENT_RESP_V01: one answer per request, with the client_id when granted ---- */
    if (flag == (UINT8)QCOM_SEE_QMI_CTRL_RESP && msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_RESP) {
        QcomQmiSnsResp resp = {};
        const INT32 rc = qcom_qmi_decode_sns_resp(payload, size, &resp);
        if (rc != QcomSeeOk) {
            /* A malformed answer on the first request is the one case where the raw bytes are
             * the only evidence: print them. */
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see resp: decode rc=%d (%u B) hex=%s\n", (int)rc,
                     (unsigned)size, seeHex32(payload, size));
            return;
        }
        st->seeRespRx++;
        if (resp.hasClientId) st->seeClientId = resp.clientId;
        if (resp.hasSnsResult) st->seeLastSnsResult = resp.snsResult;
        /* Three ways a RESP can be a refusal: the QMI result, the QMI error, and the SEE-level
         * sns_result (TLV 0x11) which the first device round never looked at. */
        if (resp.result != 0u || resp.error != 0u || resp.snsResult != 0u) st->seeRespErr++;
        if (st->seeRespRx <= 3u || resp.result != 0u || resp.error != 0u || resp.snsResult != 0u) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "see resp txn=%u qmi=%u/%u sns=%u(has=%u) cid=%llu (len=%u)\n",
                     (unsigned)resp.txnId, (unsigned)resp.result, (unsigned)resp.error,
                     (unsigned)resp.snsResult, (unsigned)resp.hasSnsResult,
                     (unsigned long long)resp.clientId, (unsigned)size);
            if (resp.result != 0u || resp.error != 0u || resp.snsResult != 0u) {
                /* 32 bytes = 7B header + 7B TLV 0x02 + 11B TLV 0x10 + 7B TLV 0x11 on this
                 * board; the hex makes the two payload TLVs readable without a second flash. */
                LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see resp hex: %s\n", seeHex32(payload, size));
            }
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see resp txn=%u ok cid=%llu\n",
                      (unsigned)resp.txnId, (unsigned long long)resp.clientId);
        }
        return;
    }

    /* ---- SNS_CLIENT_REPORT_IND_V01 / JUMBO: one protobuf of events ---- */
    if (flag == (UINT8)QCOM_SEE_QMI_CTRL_IND &&
        (msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_REPORT_IND ||
         msgId == QCOM_SEE_QMI_MSG_SNS_CLIENT_JUMBO_REPORT_IND)) {
        QcomQmiSnsInd *ind = reinterpret_cast<QcomQmiSnsInd *>(gSeeIndPb);
        QcomSeeSuid suid = {};
        UINTN events = 0u;
        UINTN i;

        if (qcom_qmi_decode_sns_ind(payload, size, ind) != QcomSeeOk) {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see ind: decode failed (%u B)\n",
                      (unsigned)size);
            return;
        }
        st->seeIndRx++;
        if (ind->hasClientId) st->seeClientId = ind->clientId;
        if (ind->truncated) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see ind: payload %u B truncated to %u\n",
                     (unsigned)ind->payloadLen, (unsigned)ind->copied);
        }
        if (qcom_see_decode_event_msg(ind->payload, ind->copied, &suid, gSeeEvents,
                                      DAGU_SLPI_SEE_EVENTS, &events) < 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see ind: event message rejected (%u B) hex=%s\n",
                     (unsigned)ind->copied, seeHex32(ind->payload, ind->copied));
            return;
        }
        if (st->seeIndRx <= 1u) {
            /* The first indication is the proof that QMI + protobuf + IND all work; the count
             * of events is what says whether the framework had anything to report. */
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see ind msg=0x%x cid=%llu pb=%uB ev=%u\n",
                     (unsigned)ind->msgId, (unsigned long long)ind->clientId,
                     (unsigned)ind->copied, (unsigned)events);
        }
        for (i = 0u; i < events; ++i) {
            const QcomSeeEvent *event = &gSeeEvents[i];
            st->seeEventRx++;
            if (event->msgId == QCOM_SEE_MSG_SUID_EVENT &&
                suid.low == QCOM_SEE_SUID_LOOKUP_LOW && suid.high == QCOM_SEE_SUID_LOOKUP_HIGH) {
                /* (suid, msg_id) is the dispatch key, not msg_id alone: 768 is also
                 * PHYS_CONFIG_EVENT when the SUID is a real sensor's. */
                seeHandleSuidEvent(st, event);
            } else if (event->msgId == QCOM_SEE_MSG_SUID_DONE) {
                /* 769: the framework's "the SUID list is complete" marker. libssc waits for
                 * exactly this before it stops polling the registry, so it is the one line
                 * that separates "discovery finished, nothing there" from "still waiting". */
                st->seeDiscoveryDone++;
                LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: SUID_DISCOVERY_DONE (769)\n");
            } else if (event->msgId == QCOM_SEE_MSG_SENSOR_EVENT) {
                seeHandleSensorEvent(st, dstPort, &suid, event);
            } else if (event->msgId == 130u) {
                /* SNS_STD_ERROR_EVENT: the framework saying it could not honour a request. */
                st->seeErrorEvents++;
                LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                         "see error event suid=%016llx:%016llx len=%u\n",
                         (unsigned long long)suid.low, (unsigned long long)suid.high,
                         (unsigned)event->payloadLen);
            } else if (st->seeEventRx <= 8u) {
                /* The first eight unknown events, then silence: this is the "the framework is
                 * alive and talking" evidence, not a per-sample log. */
                LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
                          "see event suid=%016llx:%016llx msg=%u len=%u\n",
                          (unsigned long long)suid.low, (unsigned long long)suid.high,
                          (unsigned)event->msgId, (unsigned)event->payloadLen);
            }
        }
        return;
    }

    /* The top-of-function DEBUG line already carried flag/msg/len; VERBOSE only adds that this
     * particular shape was not decoded (the framework may send events this revision ignores). */
    LOG_VERBOSE(TAG_SENSOR, SENSOR_SLPI, "see qmi: unhandled flag=0x%02x msg=0x%04x\n",
                (unsigned)flag, (unsigned)msgId);
}

/* The SEE round itself, on a live GLINK "IPCRTR" channel. `st` is the record being filled and
 * is also the one glinkReceive() writes through activeState(), so an answer that arrives inside
 * a pump() lands in the same place as one that arrives between two of them. */
__attribute__((noinline)) INT32 seeLocked(DaguSlpiProbeState *st)
{
    UINT32 node = 0u;
    UINT32 port = 0u;
    UINT32 kind;
    UINT32 subscribed = 0u;
    INT32 rc;

    /* ---- 1. the SEE endpoint, out of the directory and never out of a constant ---- */
    rc = dagu_slpi_find_service400(st, &node, &port);
    if (rc != 0 && st->glinkUp != 0u) {
        /* The directory the earlier round recorded may predate the registry's announcement;
         * one more NEW_LOOKUP answers whether it is really absent. */
        const UINT32 remote = (st->remoteNode != 0u) ? st->remoteNode : DAGU_SLPI_QRTR_LOCAL_NODE;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: service %u not recorded yet, asking again\n",
                 DAGU_SLPI_QRTR_SERVICE_REG);
        sendNewLookup(remote, DAGU_SLPI_QRTR_SERVICE_REG);
        pump(DAGU_SLPI_QRTR_REPLY_MS, false);
        rc = dagu_slpi_find_service400(st, &node, &port);
    }
    if (rc != 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                 "see: service %u is not in the directory (%u entries): no SEE endpoint\n",
                 DAGU_SLPI_QRTR_SERVICE_REG, (unsigned)st->serviceCount);
        return DAGU_SLPI_SEE_NO_SERVICE;
    }
    st->seeNode = node;
    st->seePort = port;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: ep=%u:%u (service %u instance 1)\n", (unsigned)node,
             (unsigned)port, DAGU_SLPI_QRTR_SERVICE_REG);

    /* ---- 2. Step A: libssc's client handshake, on ONE port that stays open ----------------
     *
     * A1 -- the registry poll. libssc-sensor.c:606-650 asks for the "registry" pseudo-sensor
     * every 500 ms (registry-only lookup: includeDefaultOnly = TRUE, defaultOnly = TRUE) and
     * only moves on once an indication arrives. This step was missing from the first device
     * round, and it is the one the SEE framework publishes its SUID table through: the six
     * lookups that follow are answered out of that table, so skipping it asks a registry that
     * has not been built yet.
     *
     * Neither half deletes the client: qcsi purges its TX queue and drops the session the
     * moment a DEL_CLIENT lands, so the old "wait 1.2 s then DEL_CLIENT 0x1001" was writing
     * every later request into a dead session. The delete happens once, at the end of the round
     * (step 4), exactly like libssc. */
    {
        UINT32 polls = 0u;
        UINT32 ready = 0u;

        for (polls = 0u; polls < DAGU_SLPI_SEE_REG_POLLS; ++polls) {
            const INT32 qmiLen = qcom_see_build_suid_qmi_req(
                gSeeQmi, sizeof(gSeeQmi), (UINT16)(DAGU_SLPI_SEE_REG_TXN + polls),
                DAGU_SLPI_SEE_REG_TYPE, FALSE, TRUE, TRUE, TRUE);
            if (qmiLen <= 0) {
                LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: registry lookup encode rc=%d\n",
                         (int)qmiLen);
                break;
            }
            if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
                st->seeReqSent++;
            } else {
                LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see: registry poll %u send busy\n",
                          (unsigned)(polls + 1u));
            }
            pump(DAGU_SLPI_SEE_REG_POLL_MS, false);
            if (st->seeIndRx > 0u) {
                ready = 1u;
                break;
            }
        }
        if (ready != 0u) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: registry ready after %u polls (ind=%u)\n",
                     (unsigned)(polls + 1u), (unsigned)st->seeIndRx);
        } else {
            /* Not fatal: a firmware that answers the lookups without ever emitting a registry
             * indication is still worth asking. A2 runs anyway, so "no data" and "no attempt"
             * stay distinguishable in the log. */
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                     "see: registry not ready after %u polls (ind=%u), asking anyway\n",
                     (unsigned)DAGU_SLPI_SEE_REG_POLLS, (unsigned)st->seeIndRx);
        }
    }

    /* A2 -- the "suid" self test, then the six physical data types, on the port A1 opened.
     * The "suid" query is the self test: every Qualcomm SEE firmware carries that sensor and
     * answers it with the SUID_LOOKUP magic, so an IND coming back proves the QMI + protobuf +
     * report path end to end -- and then an empty list for "accel" is a registry fact, not a
     * broken client. useJumbo = TRUE on all seven is what libssc sends and what the 58-byte
     * golden frame pins; the channel's 8 KiB intents carry any of them with room to spare. */
    {
        const INT32 qmiLen = qcom_see_build_suid_qmi_req(
            gSeeQmi, sizeof(gSeeQmi), (UINT16)DAGU_SLPI_SEE_SELFTEST_TXN,
            DAGU_SLPI_SEE_SELFTEST_TYPE, FALSE, FALSE, FALSE, TRUE);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: self test \"%s\" encode rc=%d\n",
                     DAGU_SLPI_SEE_SELFTEST_TYPE, (int)qmiLen);
        } else if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) ==
                   QcomGlinkOk) {
            st->seeReqSent++;
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "see: self test \"%s\" sent (txn %u, jumbo=%u)\n",
                     DAGU_SLPI_SEE_SELFTEST_TYPE, (unsigned)DAGU_SLPI_SEE_SELFTEST_TXN, 1u);
        } else {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: self test \"%s\" send busy\n",
                     DAGU_SLPI_SEE_SELFTEST_TYPE);
        }
        pump(DAGU_SLPI_SEE_QUERY_MS, false);
    }

    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        const UINT16 txnId = (UINT16)(kind + 1u);
        const INT32 qmiLen = qcom_see_build_suid_qmi_req(gSeeQmi, sizeof(gSeeQmi), txnId,
                                                         dagu_slpi_see_kind_name(kind), FALSE,
                                                         TRUE, FALSE, TRUE);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: encode rc=%d\n",
                     dagu_slpi_see_kind_name(kind), (int)qmiLen);
            continue;
        }
        if (seeSendQmi(st, DAGU_SLPI_SEE_PORT_SUID, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
            st->seeReqSent++;
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see suid [%s]: send busy\n",
                      dagu_slpi_see_kind_name(kind));
        }
        pump(DAGU_SLPI_SEE_QUERY_MS, false);
    }
    /* The tail wait is for the 768 (SUID_EVENT) and 769 (SUID_DONE) indications of the whole
     * seven-request sequence -- the registry is only "discovered" once they have landed. */
    pump(DAGU_SLPI_SEE_IND_WAIT_MS, false);

    /* ---- 3. Step B: subscribe everything that answered, capture 2.5 s ---- */
    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        DaguSlpiSeeChannel *ch = &st->see[kind];
        QcomSeeSuid suid;
        const BOOL onchange = seeKindIsOnChange(kind);
        const UINT32 clientPort = DAGU_SLPI_SEE_PORT_CLIENT_BASE + kind;
        INT32 qmiLen;

        if (ch->suidCount == 0u) continue;
        suid.low = ch->suidLow;
        suid.high = ch->suidHigh;
        qmiLen = seeBuildSubscribe(gSeeQmi, sizeof(gSeeQmi), (UINT16)(10u + kind), &suid,
                                   onchange, QCOM_SEE_RATE_10HZ);
        if (qmiLen <= 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see [%s]: subscribe encode rc=%d\n",
                     dagu_slpi_see_kind_name(kind), (int)qmiLen);
            continue;
        }
        if (seeSendQmi(st, clientPort, gSeeQmi, (UINT32)qmiLen) == QcomGlinkOk) {
            st->seeReqSent++;
            ch->subscribed = 1u;
            subscribed++;
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: %s subscribed on 0x%x (%s)\n",
                     dagu_slpi_see_kind_name(kind), (unsigned)clientPort,
                     onchange ? "on-change" : "10 Hz");
        } else {
            LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "see [%s]: subscribe send busy\n",
                      dagu_slpi_see_kind_name(kind));
        }
        pump(120u, false);
    }
    if (subscribed != 0u) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: %u sensor(s) subscribed, capturing %u ms\n",
                 (unsigned)subscribed, (unsigned)DAGU_SLPI_SEE_COLLECT_MS);
        pump(DAGU_SLPI_SEE_COLLECT_MS, false);
    } else {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "see: nothing answered a SUID lookup\n");
    }

    /* ---- 4. every subscription is dropped before the round returns ---- */
    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        if (st->see[kind].subscribed == 0u) continue;
        seeDelClient(st, DAGU_SLPI_SEE_PORT_CLIENT_BASE + kind);
        pump(100u, false);
    }
    /* And only now the Step A port: it stayed open across the registry poll, the self test and
     * all six lookups, which is what keeps qcsi from purging the session's TX queue mid-round.
     * One DEL_CLIENT here is the whole teardown libssc performs. */
    seeDelClient(st, DAGU_SLPI_SEE_PORT_SUID);
    pump(100u, false);

    /* ---- 5. the GLINK counters last, so they cover this whole round (A1/A2 included) ----
     * The engine's counters used to be read once before Step A, so a round that refused an
     * RX_INTENT_REQ still printed drop/iref as 0 and looked like a clean transport. */
    {
        QcomGlinkStats stats = {};
        qcom_glink_stats(&gLink, gChannel, &stats);
        st->glinkTxPackets = stats.tx_packets;
        st->glinkRxPackets = stats.rx_packets;
        st->glinkRxBytes = stats.rx_bytes;
        st->glinkDropped = stats.dropped;
        st->glinkIntentRefused = stats.intent_req_refused;
        st->glinkLastIntentReqSize = stats.last_intent_req_size;
        st->glinkUp = stats.up;
    }

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see done: resp=%u err=%u ind=%u ev=%u errEv=%u\n",
             (unsigned)st->seeRespRx, (unsigned)st->seeRespErr, (unsigned)st->seeIndRx,
             (unsigned)st->seeEventRx, (unsigned)st->seeErrorEvents);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * RPMh: the two ARC rails the SSC rides on.
 *
 * The corner is the same TURBO the ADSP proxy vote asks for (DaguAdspLoad.cpp:963-996, 384 on
 * this board), mapped onto whatever table the AOP published by dagu_slpi_vote_level(). The vote
 * travels through RpmhClient::kSlpi and is dropped again before the round ends, so the rail
 * falls back to whatever other clients hold -- never to off.
 * ------------------------------------------------------------------------------------------- */
VOID surveyRpmh(DaguSlpiProbeState *out)
{
    dagu_qcom::RpmhResource lmx = {};
    dagu_qcom::RpmhResource lcx = {};

    out->rpmhRc = dagu_qcom::QueryResource("lmx.lvl", &lmx);
    if (out->rpmhRc == dagu_qcom::kRpmhOk) {
        out->rpmhLmxLevel = dagu_slpi_vote_level(lmx.levels, lmx.level_count);
    }
    if (dagu_qcom::QueryResource("lcx.lvl", &lcx) == dagu_qcom::kRpmhOk) {
        out->rpmhLcxLevel = dagu_slpi_vote_level(lcx.levels, lcx.level_count);
    }
    /* Both rails and both of their corners are what the batch needs; one missing table means
     * there is nothing to vote on this board, and the round says so instead of half-voting. */
    out->rpmhCmdDbReady =
        (out->rpmhRc == dagu_qcom::kRpmhOk) && out->rpmhLcxLevel != 0u && out->rpmhLmxLevel != 0u;
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "rpmh: cmddb rc=%d lmx=%u lcx=%u\n", (int)out->rpmhRc,
              (unsigned)out->rpmhLmxLevel, (unsigned)out->rpmhLcxLevel);
}

/* Casts the two TURBO votes in ONE Active TCS transaction through the SSC's own column. */
INT32 voteRpmh(DaguSlpiProbeState *out)
{
    dagu_qcom::RpmhArcVote votes[2];
    INT32 rc;

    if (out->rpmhCmdDbReady == 0) {
        out->rpmhRc = dagu_qcom::kRpmhNoLevels;
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "rpmh: lcx.lvl/lmx.lvl not votable rc=%d\n",
                 (int)out->rpmhRc);
        return out->rpmhRc;
    }
    votes[0].name = "lcx.lvl";
    votes[0].vlvl = out->rpmhLcxLevel;
    votes[1].name = "lmx.lvl";
    votes[1].vlvl = out->rpmhLmxLevel;
    rc = dagu_qcom::VoteArcBatch(dagu_qcom::RpmhClient::kSlpi, votes, 2u);
    out->rpmhRc = rc;
    if (rc == dagu_qcom::kRpmhOk) {
        out->rpmhVoted = TRUE;
        out->rpmhLcxVote = out->rpmhLcxLevel;
        out->rpmhLmxVote = out->rpmhLmxLevel;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "rpmh: voted lcx.lvl=%u lmx.lvl=%u (kSlpi)\n",
                 (unsigned)out->rpmhLcxVote, (unsigned)out->rpmhLmxVote);
    } else {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "rpmh vote lcx=%u lmx=%u rc=%d (continuing)\n",
                 (unsigned)out->rpmhLcxLevel, (unsigned)out->rpmhLmxLevel, (int)rc);
    }
    return rc;
}

/* Drops the SSC's column. Every other client's request on the same rails stays standing. */
VOID releaseRpmh(DaguSlpiProbeState *out)
{
    if (out->rpmhVoted == 0) return;
    out->rpmhReleaseRc = dagu_qcom::ClearClientVotes(dagu_qcom::RpmhClient::kSlpi);
    out->rpmhReleased = (out->rpmhReleaseRc == dagu_qcom::kRpmhOk) ? TRUE : FALSE;
    if (out->rpmhReleased) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "rpmh: lcx.lvl/lmx.lvl released (kSlpi)\n");
    } else {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "rpmh release rc=%d\n", (int)out->rpmhReleaseRc);
    }
}

/* The dryrun's whole RPMh instrument: query, vote, release. A failure anywhere is the round's
 * result; the release still runs so the test leaves no vote behind. */
INT32 rpmhRoundTrip(DaguSlpiProbeState *out)
{
    /* The vote needs the two corners, so the read-only query has to come first: without it
     * every dryrun answered kRpmhNoLevels (-4) and never proved the vote path at all. */
    surveyRpmh(out);
    const INT32 rc = voteRpmh(out);
    releaseRpmh(out);
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * The dryrun's preconditions: every slpi.bNN the .mdt names, then the SMEM items, then RPMh.
 * ------------------------------------------------------------------------------------------- */
/* Every PT_LOAD piece the .mdt names has to exist as image/slpi.bNN and be long enough; the
 * PAS copy would otherwise fail piece by piece halfway through a load. Read-only. */
VOID checkSegments(DaguSlpiProbeState *out)
{
    const UINT32 pieces = qcom_mdt_piece_count(&gMdt);

    for (UINT32 i = 0u; i < pieces; ++i) {
        QcomMdtPiece piece = {};
        DaguFatFile segment = {};
        CHAR8 path[DAGU_SLPI_SEGMENT_PATH_BYTES + 4u] = {};

        if (qcom_mdt_piece_layout(&gMdt, i, &piece) != QcomMdtOk || piece.file_size == 0u) {
            continue;
        }
        if (!segmentPath(i, path) ||
            dagu_fat_find_path(&gVolume, path, &segment) != DaguFatOk ||
            segment.size < piece.file_size) {
            out->segmentsMissing++;
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "segment %u: %s missing or short\n",
                     (unsigned)i, path);
        } else {
            out->segmentsPresent++;
        }
    }
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "segments: present=%u missing=%u\n",
             (unsigned)out->segmentsPresent, (unsigned)out->segmentsMissing);
}

/* The host-3 partition and the four items that prove the APPS side got published. Read-only:
 * nothing is allocated (that is the real round's job) and nothing is written. */
VOID checkSmemItems(DaguSlpiProbeState *out)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;

    out->smemPartitionOk =
        qcom_smem_partition(&gSmem, (UINT16)DAGU_SLPI_SMEM_HOST_APPS,
                            (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE, &gPart) == QcomSmemOk;
    if (!out->smemPartitionOk) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "no SMEM host-3 partition\n");
        return;
    }
    out->smemSmp2pOut = smemItem((UINT16)DAGU_SLPI_SMP2P_ITEM_OUT, &offset, &size) == QcomSmemOk;
    out->smemGlinkDesc = smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_DESC, &offset, &size) == QcomSmemOk;
    out->smemGlinkTx = smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_TX, &offset, &size) == QcomSmemOk;
    out->smemGlinkRx = smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk;
    out->smemSmp2pIn = smemItem((UINT16)DAGU_SLPI_SMP2P_ITEM_IN, &offset, &size) == QcomSmemOk;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "smem host3: 430=%u 478=%u 479=%u 480=%u 481=%u\n", out->smemSmp2pOut ? 1u : 0u,
             out->smemGlinkDesc ? 1u : 0u, out->smemGlinkTx ? 1u : 0u,
             out->smemGlinkRx ? 1u : 0u, out->smemSmp2pIn ? 1u : 0u);
}

/* ---------------------------------------------------------------------------------------------
 * The round itself
 * ------------------------------------------------------------------------------------------- */
INT32 failAt(DaguSlpiProbeState *out, INT32 stage, INT32 rc)
{
    out->stage = -stage;
    out->rc = rc;
    out->verdict = dagu_slpi_verdict(out);
    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "slpi probe failed at step %d rc=%d verdict=%s\n",
              (int)stage, (int)rc, dagu_slpi_verdict_name(out->verdict));
    return rc;
}

/* Waits for "slave-kernel" READY (bit1) with FATAL (bit0) short-circuiting the wait. */
INT32 waitForSlave(DaguSlpiProbeState *out, UINT32 startedMs)
{
    for (;;) {
        UINT32 bits = 0u;

        /* Pure SMEM polling: item 481 is shared memory, not a register. */
        out->pollRounds++;
        if (smp2pSlaveBits(out, &bits)) {
            out->smp2pBits = bits;
            out->smp2pFatal = (bits & DAGU_SLPI_SMP2P_BIT_FATAL) != 0u;
            out->smp2pUnvote = (bits & DAGU_SLPI_SMP2P_BIT_UNVOTE) != 0u;
            out->smp2pStopAck = (bits & DAGU_SLPI_SMP2P_BIT_STOP_ACK) != 0u;
            if (out->smp2pFatal) {
                (VOID)readCrashReason(out);
                LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "slpi FATAL bit (0x%x)\n", (unsigned)bits);
                return DaguSlpiNoSmp2p;
            }
            if ((bits & DAGU_SLPI_SMP2P_BIT_READY) != 0u) {
                if (!out->smp2pReady) {
                    out->smp2pReady = true;
                    out->readyMs = (UINT32)(nowMs() - startedMs);
                }
                return 0;
            }
        }
        /* A crash reason can be published before any bit this poll watches for. */
        if (readCrashReason(out) && out->crashReason[0] != 0) {
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "slpi crash reason \"%s\"\n", out->crashReason);
            return DaguSlpiNoSmp2p;
        }
        if ((UINT32)(nowMs() - startedMs) >= DAGU_SLPI_BOOT_TIMEOUT_MS) break;
        IOSleep(DAGU_SLPI_POLL_MS);
    }
    (VOID)readCrashReason(out);
    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "slpi not ready in %u ms (bits=0x%x rounds=%u)\n",
              (unsigned)DAGU_SLPI_BOOT_TIMEOUT_MS, (unsigned)out->smp2pBits,
              (unsigned)out->pollRounds);
    return DaguSlpiTimeout;
}

/* Resets the observation half so a second round re-reads the live link while keeping the boot
 * instruments the (latched) PAS step recorded. */
VOID resetObservation(DaguSlpiProbeState *out)
{
    out->stage = DaguSlpiStageIdle;
    out->rc = 0;
    out->verdict = DaguSlpiVerdictNone;
    out->smp2pReady = false;
    out->smp2pFatal = false;
    out->smp2pUnvote = false;
    out->smp2pStopAck = false;
    out->smp2pBits = 0u;
    out->pollRounds = 0u;
    out->readyMs = 0u;
    out->crashPresent = false;
    out->crashSize = 0u;
    out->crashReason[0] = 0;
    out->smp2pInOffset = 0u;
    out->smp2pInSize = 0u;
    out->glinkItemsFound = false;
    out->smemGlinkDescOff = 0u;
    out->smemGlinkDescSize = 0u;
    out->smemGlinkTxOff = 0u;
    out->smemGlinkTxSize = 0u;
    out->smemGlinkRxOff = 0u;
    out->smemGlinkRxSize = 0u;
    out->glinkOpened = false;
    out->glinkVersionAcked = 0u;
    out->glinkOpenAcked = 0u;
    out->glinkRemoteOpen = 0u;
    out->glinkUp = 0u;
    out->glinkLcid = 0u;
    out->glinkRcid = 0u;
    out->glinkTxPackets = 0u;
    out->glinkRxPackets = 0u;
    out->glinkRxBytes = 0u;
    out->glinkDropped = 0u;
    out->glinkIntentRefused = 0u;
    out->glinkLastIntentReqSize = 0u;
    out->qrtrFrames = 0u;
    out->qrtrBytes = 0u;
    out->qrtrBadFrames = 0u;
    for (UINT32 i = 0u; i < DAGU_SLPI_QRTR_TYPES; ++i) out->qrtrTypeCount[i] = 0u;
    out->qrtrHello = 0u;
    out->qrtrNewServer = 0u;
    out->qrtrDelServer = 0u;
    out->qrtrDelClient = 0u;
    out->qrtrResumeTx = 0u;
    out->qrtrNewLookup = 0u;
    out->qrtrDelLookup = 0u;
    out->qrtrData = 0u;
    out->serviceCount = 0u;
    out->serviceOverflow = false;
    out->sawService400 = false;
    out->helloReplySent = false;
    out->newLookupSent = false;
    out->newLookupService = 0u;
    out->repliesSeen = 0u;
    out->replyWithinWindow = false;
    out->replyWaitMs = 0u;
    /* The rails were released at the end of the booted round, so a re-observation must not keep
     * claiming the SSC still holds a vote. */
    out->rpmhVoted = false;
    out->rpmhReleased = false;
    out->rpmhReleaseRc = 0;
    out->rpmhLcxVote = 0u;
    out->rpmhLmxVote = 0u;
}

__attribute__((noinline)) INT32 probeLocked(DaguSlpiProbeState *out)
{
    const BOOL dryRun = out->dryRun != 0u;
    const BOOL booted = __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
    FatContext fat = {};
    const UINT32 startedMs = nowMs();
    INT32 rc;

    /* ---- 1. windows ----
     * One LOG_INFO per step is deliberate: on device a bad step here hangs a panel, so the last
     * line on the USB console is the answer to "where did it stop?". A dryrun maps only SMEM and
     * the TCSR mutex: it rings no doorbell and touches no shared mailbox. */
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 1: map windows (smem/tcsr%s)\n",
             dryRun ? "" : "/ipcc/qmp");
    if (!mapWindow(&gSmemWindow, DAGU_SLPI_SMEM_PHYS, DAGU_SLPI_SMEM_SIZE,
                   kIOMapAnywhere | kIOMapInhibitCache)) {
        return failAt(out, DaguSlpiStageMapped, -12);
    }
    gSmem.base = gSmemWindow.va;
    gSmem.size = (UINT32)DAGU_SLPI_SMEM_SIZE;

    if (!mapWindow(&gTcsrWindow, DAGU_SLPI_TCSR_MUTEX_BASE, DAGU_SLPI_TCSR_WINDOW_BYTES,
                   kIOMapAnywhere | kIOMapInhibitCache)) {
        return failAt(out, DaguSlpiStageMapped, -12);
    }
    if (!dryRun) {
        if (!mapWindow(&gIpccWindow, DAGU_SLPI_IPCC_PHYS, DAGU_SLPI_IPCC_SIZE,
                       kIOMapAnywhere | kIOMapInhibitCache)) {
            return failAt(out, DaguSlpiStageMapped, -12);
        }
        gQmpWindow.va = nullptr; /* best effort: the QMP step reports a missing window itself */
        (VOID)mapWindow(&gQmpWindow, DAGU_SLPI_QMP_PHYS, DAGU_SLPI_QMP_SIZE,
                        kIOMapAnywhere | kIOMapInhibitCache);
    }
    out->stage = DaguSlpiStageMapped;

    /* ---- 2. firmware: image/slpi.mdt off the UFS FAT volume ----
     * Also the dryrun's first real step: the header has to parse and the image has to fit the
     * 47 MiB carveout before anything else is worth checking. */
    if (!booted || dryRun) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 2: ufs %s\n", DAGU_SLPI_MDT_PATH);
        out->ufsSymbols = (native_ufs_part_find != nullptr) && (native_ufs_part_read != nullptr);
        if (!out->ufsSymbols) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "UFS partition reader not linked\n");
            return failAt(out, DaguSlpiStageFirmware, DaguSlpiNoUfs);
        }
        rc = loadFirmwareHeaders(out, &fat);
        if (rc != 0) return failAt(out, DaguSlpiStageFirmware, rc);
        out->stage = DaguSlpiStageFirmware;

        /* ---- dryrun: the whole zero-risk half, then out. No SMEM allocation, no doorbell,
         * no QMP, no PAS SMC -- so this path cannot reset the sensor DSP or the ADSP. ---- */
        if (dryRun) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 3: segment presence (slpi.bNN)\n");
            checkSegments(out);
            if (out->segmentsMissing != 0u) {
                return failAt(out, DaguSlpiStageFirmware, DaguSlpiNoSegment);
            }

            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 4: smem host-3 partition + items\n");
            checkSmemItems(out);
            if (!out->smemPartitionOk) {
                return failAt(out, DaguSlpiStageSmp2p, DaguSlpiNoSmem);
            }

            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 5: rpmh lcx.lvl/lmx.lvl query+vote+release\n");
            rc = rpmhRoundTrip(out);
            out->stage = DaguSlpiStageDryRun;
            out->rc = rc;
            out->elapsedMs = (UINT32)(nowMs() - startedMs);
            out->verdict = dagu_slpi_verdict(out);
            if (rc != DaguSlpiOk) {
                LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                          "slpi dryrun: rpmh round trip rc=%d verdict=%s\n", (int)rc,
                          dagu_slpi_verdict_name(out->verdict));
                return rc;
            }
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "slpi dryrun: verdict=%s segments=%u/%u smem=%u rpmh=%d elapsed=%u ms\n",
                     dagu_slpi_verdict_name(out->verdict), (unsigned)out->segmentsPresent,
                     (unsigned)(out->segmentsPresent + out->segmentsMissing),
                     out->smemPartitionOk ? 1u : 0u, (int)out->rpmhRc,
                     (unsigned)out->elapsedMs);
            return DaguSlpiOk;
        }

        /* ---- 3. SMP2P outbound item 430, the two GLINK items, then one doorbell ----
         * The ring is a SEND write only. Receive stays in DaguAdspLoad's handler for the shared
         * line, and this probe reads the SSC's answers out of SMEM. ---- */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 3: smem host-3 partition + doorbell (send only)\n");
        out->smp2pRc = qcom_smem_partition(&gSmem, (UINT16)DAGU_SLPI_SMEM_HOST_APPS,
                                           (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE, &gPart);
        if (out->smp2pRc != QcomSmemOk) {
            return failAt(out, DaguSlpiStageSmp2p, DaguSlpiNoSmem);
        }
        rc = smemEnsure((UINT16)DAGU_SLPI_SMP2P_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES);
        if (rc != QcomSmemOk) return failAt(out, DaguSlpiStageSmp2p, rc);

        UINT32 offset = 0u;
        UINT32 size = 0u;
        if (smemItem((UINT16)DAGU_SLPI_SMP2P_ITEM_OUT, &offset, &size) != QcomSmemOk ||
            size < QCOM_SMP2P_ITEM_BYTES) {
            return failAt(out, DaguSlpiStageSmp2p, DaguSlpiNoSmem);
        }
        out->smp2pOutOffset = offset;
        out->smp2pOutSize = size;
        qcom_smp2p_init_out(&gSmp2p, reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + offset),
                            (UINT16)DAGU_SLPI_SMEM_HOST_APPS,
                            (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE);
        if (qcom_smp2p_add_entry(&gSmp2p, DAGU_SLPI_SMP2P_ENTRY_OUT) < 0) {
            return failAt(out, DaguSlpiStageSmp2p, -28);
        }
        out->smp2pOutReady = true;

        /* 478 (descriptor) and 479 (our FIFO) have to exist before the SSC's GLINK looks for
         * them; 480 is the SSC's and appears only once its own GLINK initialises. */
        rc = smemEnsure((UINT16)DAGU_SLPI_GLINK_ITEM_DESC, DAGU_SLPI_GLINK_DESC_BYTES);
        if (rc != QcomSmemOk) return failAt(out, DaguSlpiStageSmp2p, rc);
        rc = smemEnsure((UINT16)DAGU_SLPI_GLINK_ITEM_TX, DAGU_SLPI_GLINK_FIFO_BYTES);
        if (rc != QcomSmemOk) return failAt(out, DaguSlpiStageSmp2p, rc);
        out->stage = DaguSlpiStageSmp2p;

        /* One ring, no receive enable: the SSC's SMP2P column is written in SMEM, the line
         * belongs to the ADSP handler. */
        ipccRing(kDaguSlpiIpccClientSsc, DAGU_SLPI_IPCC_SIGNAL_SMP2P);
        out->stage = DaguSlpiStageDoorbells;

        /* ---- 4. AOSS QMP load_state (best effort, and never a re-init of a live link) ---- */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 4: aoss qmp load_state\n");
        rc = qmpLoadState(out);
        if (rc != 0) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "AOSS QMP load_state rc=%d (continuing)\n",
                     (int)rc);
        }
        out->stage = DaguSlpiStageQmp;

        /* ---- 5. RPMh: raise lcx/lmx for the load, on the SSC's own column ---- */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 5: rpmh lcx.lvl/lmx.lvl TURBO (kSlpi)\n");
        surveyRpmh(out);
        (VOID)voteRpmh(out);

        /* ---- 6. PAS_INIT_IMAGE / PAS_MEM_SETUP, then 7. PAS_AUTH_AND_RESET (one call) ---- */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 6: pas_init/pas_mem (qcomPasLoad)\n");
        /* The SMC below can hang the box; give the lines above time to leave the USB FIFO. */
        IOSleep(100);
        rc = loadImage(out);
        if (rc != 0) {
            /* No AUTH happened, so the SSC never took the rails: drop the vote before reporting
             * so a refused load leaves nothing raised. */
            releaseRpmh(out);
            return failAt(out, pasStageFor(rc), rc);
        }
        out->stage = DaguSlpiStageStarted;

        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 7: pas_auth done, step 8: smp2p ready\n");
        rc = waitForSlave(out, startedMs);
        /* The remote owns the rails now (or never woke): either way the SSC's vote goes. */
        releaseRpmh(out);
        if (rc != 0) return failAt(out, DaguSlpiStageReady, rc);
        out->stage = DaguSlpiStageReady;
        __atomic_store_n(&gBooted, 1u, __ATOMIC_RELEASE);
    } else {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 8: smp2p ready (latched boot, re-observe)\n");
        rc = waitForSlave(out, startedMs);
        if (rc != 0) return failAt(out, DaguSlpiStageReady, rc);
        out->stage = DaguSlpiStageReady;
    }

    /* ---- the SMEM GLINK items, recorded whether or not they are complete ---- */
    {
        UINT32 offset = 0u;
        UINT32 size = 0u;
        BOOL tx = false;
        BOOL rx = false;
        if (smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_DESC, &offset, &size) == QcomSmemOk) {
            out->smemGlinkDescOff = offset;
            out->smemGlinkDescSize = size;
        }
        if (smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_TX, &offset, &size) == QcomSmemOk) {
            out->smemGlinkTxOff = offset;
            out->smemGlinkTxSize = size;
            tx = size >= DAGU_SLPI_GLINK_RX_MIN;
        }
        if (smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk) {
            out->smemGlinkRxOff = offset;
            out->smemGlinkRxSize = size;
            rx = size >= DAGU_SLPI_GLINK_RX_MIN;
        }
        out->glinkItemsFound = tx && rx;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "glink items desc=%u/%u tx=%u/%u rx=%u/%u\n",
                  (unsigned)out->smemGlinkDescOff, (unsigned)out->smemGlinkDescSize,
                  (unsigned)out->smemGlinkTxOff, (unsigned)out->smemGlinkTxSize,
                  (unsigned)out->smemGlinkRxOff, (unsigned)out->smemGlinkRxSize);
    }

    /* A repeat round re-records the read-only survey here (it skipped step 5 entirely, because
     * the boot-latched path must not vote again); the first round already did it before the
     * load, and its vote rc must not be overwritten by a second QueryResource. */
    if (booted) surveyRpmh(out);

    /* ---- 9. GLINK "IPCRTR": open the channel, poll SMEM FIFOs only ---- */
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 9: glink %s open\n", DAGU_SLPI_GLINK_CHANNEL);
    {
        volatile UINT32 *desc;
        QcomGlinkFifo tx;
        QcomGlinkFifo rx;
        const QcomGlinkClient client = {glinkState, glinkReceive};

        if (!out->glinkItemsFound) {
            out->verdict = dagu_slpi_verdict(out);
            out->elapsedMs = (UINT32)(nowMs() - startedMs);
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "no GLINK items in the host-3 partition\n");
            return DaguSlpiNoGlink;
        }

        /* S3-FastRPC Wave 1B: never re-init a live link. The FastRPC engine's second channel
         * rides this same QcomGlink, and zeroing the four SMEM descriptor words under it would
         * strand both channels (`qcom_glink_init` also resets our tx head). A repeated round --
         * `sensor.slpi see` while FastRPC is serving -- only re-observes. */
        if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) != 0u) && (gChannel != nullptr)) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 9: glink already live, keeping both channels\n");
            out->glinkOpened = true;
            {
                QcomGlinkStats stats = {};
                qcom_glink_stats(&gLink, gChannel, &stats);
                out->glinkVersionAcked = stats.version_acked;
                out->glinkOpenAcked = stats.open_acked;
                out->glinkRemoteOpen = stats.remote_open;
                out->glinkUp = stats.up;
                out->glinkLcid = gChannel->lcid;
                out->glinkRcid = gChannel->rcid;
                out->glinkTxPackets = stats.tx_packets;
                out->glinkRxPackets = stats.rx_packets;
            }
            out->stage = DaguSlpiStageGlink;
            goto glink_ready;
        }

        desc = reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + out->smemGlinkDescOff);
        {
            BOOL took = linkTake();
            desc[0] = 0u;
            desc[1] = 0u;
            desc[2] = 0u;
            desc[3] = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
            linkDrop(took);
        }

        tx.head = &desc[1];
        tx.tail = &desc[0];
        tx.data = gSmemWindow.va + out->smemGlinkTxOff;
        tx.length = out->smemGlinkTxSize;
        rx.head = &desc[3];
        rx.tail = &desc[2];
        rx.data = nullptr;
        rx.length = 0u;
        {
            BOOL took = linkTake();
            qcom_glink_init(&gLink, tx, rx, glinkKick, nullptr);
            gChannel = qcom_glink_channel(&gLink, DAGU_SLPI_GLINK_CHANNEL,
                                          DAGU_SLPI_GLINK_INTENT_BYTES,
                                          DAGU_SLPI_GLINK_INTENT_COUNT, gIntentStorage, &client,
                                          nullptr, 1u);
            linkDrop(took);
        }
        if (!gChannel) {
            out->verdict = dagu_slpi_verdict(out);
            out->elapsedMs = (UINT32)(nowMs() - startedMs);
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "no GLINK channel slot for %s\n",
                      DAGU_SLPI_GLINK_CHANNEL);
            return DaguSlpiNoGlink;
        }
        out->glinkOpened = true;
        __atomic_store_n(&gLinkReady, 1u, __ATOMIC_RELEASE);

    glink_ready:
        {
            const UINT32 opened = nowMs();
            for (;;) {
                QcomGlinkStats stats = {};
                (VOID)glinkService();
                qcom_glink_stats(&gLink, gChannel, &stats);
                out->glinkVersionAcked = stats.version_acked;
                out->glinkOpenAcked = stats.open_acked;
                out->glinkRemoteOpen = stats.remote_open;
                out->glinkUp = stats.up;
                out->glinkLcid = gChannel->lcid;
                out->glinkRcid = gChannel->rcid;
                if (stats.up != 0u) break;
                if ((UINT32)(nowMs() - opened) >= DAGU_SLPI_GLINK_OPEN_MS) break;
                IOSleep(DAGU_SLPI_QRTR_POLL_MS);
            }
        }
        out->stage = DaguSlpiStageGlink;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "glink %s: up=%u ver=%u open=%u/%u lcid=%u rcid=%u\n", DAGU_SLPI_GLINK_CHANNEL,
                 (unsigned)out->glinkUp, (unsigned)out->glinkVersionAcked,
                 (unsigned)out->glinkOpenAcked, (unsigned)out->glinkRemoteOpen,
                 (unsigned)out->glinkLcid, (unsigned)out->glinkRcid);
        /* The DSP opens every channel it serves in one burst right after VERSION_ACK, so this
         * line is the channel table of the whole subsystem: anything listed here was opened
         * before we registered it and is now parked in pending_remote[] until the owner claims
         * it (`unk=` is the same counter the status line prints as `iref`-style evidence). */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "glink %s: unknown_opens=%u parked=%u names=\"%s\"\n", DAGU_SLPI_GLINK_CHANNEL,
                 (unsigned)gLink.unknown_opens, (unsigned)parkedRemote(), gLink.unknown_names);
    }

    /* ---- 10. the first QRTR frames ---- */
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 10: qrtr frames\n");
    gQrtrSeen = 0u;
    gHelloSeen = 0u;
    gServerSeen = 0u;
    pump(DAGU_SLPI_GLINK_RX_WAIT_MS, true);
    out->stage = DaguSlpiStageQrtr;

    /* ---- one HELLO back and one NEW_LOOKUP(400), then watch the answer ---- */
    if (out->glinkUp != 0u && (gHelloSeen != 0u || gServerSeen != 0u)) {
        const UINT32 remote = out->remoteNode != 0u ? out->remoteNode
                                                    : (out->helloNode != 0u ? out->helloNode
                                                                            : DAGU_SLPI_QRTR_LOCAL_NODE);
        if (gHelloSeen != 0u) sendHello(remote);
        sendNewLookup(remote, DAGU_SLPI_QRTR_SERVICE_REG);
        out->remoteNode = remote;
        gReplyWindow = 1u;
        pump(DAGU_SLPI_QRTR_REPLY_MS, false);
        gReplyWindow = 0u;
        out->replyWithinWindow = (out->repliesSeen != 0u);
        out->replyWaitMs = DAGU_SLPI_QRTR_REPLY_MS;
        out->stage = DaguSlpiStageAnswered;
    }

    /* ---- the GLINK counters last, so they cover the whole round ---- */
    {
        QcomGlinkStats stats = {};
        qcom_glink_stats(&gLink, gChannel, &stats);
        out->glinkTxPackets = stats.tx_packets;
        out->glinkRxPackets = stats.rx_packets;
        out->glinkRxBytes = stats.rx_bytes;
        out->glinkDropped = stats.dropped;
        out->glinkUp = stats.up;
    }

    out->rc = 0;
    out->elapsedMs = (UINT32)(nowMs() - startedMs);
    out->verdict = dagu_slpi_verdict(out);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "slpi probe: verdict=%s frames=%u bad=%u hello=%u new_server=%u svc=%u "
             "svc400=%u lookup=%u replies=%u elapsed=%u ms\n",
             dagu_slpi_verdict_name(out->verdict), (unsigned)out->qrtrFrames,
             (unsigned)out->qrtrBadFrames, (unsigned)out->qrtrHello,
             (unsigned)out->qrtrNewServer, (unsigned)out->serviceCount,
             out->sawService400 ? 1u : 0u, out->newLookupSent ? 1u : 0u,
             (unsigned)out->repliesSeen, (unsigned)out->elapsedMs);
    return DaguSlpiOk;
}

/* One round, whichever entry point started it. The PAS half is latched: a second
 * PAS_AUTH_AND_RESET over a running SLPI is refused by the secure world, so a repeated round
 * re-observes the live link instead of resetting it. A dryrun never touches that latch and
 * never runs a PAS step. */
/* noinline is load-bearing, not cosmetic: when probeRun() was inlined into probeThread() the
 * 1,808-byte record came with it and the thread frame became 2,240 B on a 16 KiB stack. Kept as
 * its own function, both frames stay under a few hundred bytes and the record lives in .bss. */
__attribute__((noinline)) INT32 probeRun(BOOL dryRun)
{
    DaguSlpiProbeState *state = &gWorkState;
    const BOOL booted = __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
    INT32 rc;

    /* Take the latch BEFORE touching the record: it is file-scope now, so a caller that lost
     * the CAS must not have zeroed it first (that would erase a round in flight). */
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguSlpiBusy;
    dagu_slpi_state_init(state);
    state->dryRun = dryRun ? TRUE : FALSE;

    if (booted && !dryRun) {
        /* Keep the boot instruments of the completed round, re-observe the live link. */
        *state = gState;
        resetObservation(state);
        state->dryRun = FALSE;
    }
    /* Publish the record while the round runs: the GLINK receive callback writes through
     * activeState() and would otherwise be erased by the assignment below. */
    __atomic_store_n(&gActiveState, state, __ATOMIC_RELEASE);
    rc = probeLocked(state);
    __atomic_store_n(&gActiveState, nullptr, __ATOMIC_RELEASE);
    gState = *state;
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    return rc;
}

/* One SEE round, whichever way it is entered: boot/re-observe if there is no live channel, then
 * the SEE steps. Shares gBusy with probeRun(), so a console-typed `see` can never race a
 * boot-time round, and publishes the record through gActiveState() for glinkReceive(). */
__attribute__((noinline)) INT32 seeRun(VOID)
{
    DaguSlpiProbeState *state = &gWorkState;
    const BOOL booted = __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
    INT32 rc;

    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguSlpiBusy;

    /* A reused record keeps S3-0's boot evidence (that is still true); only the SEE group is
     * cleared. A first-ever round starts from a zeroed record. */
    if (booted) {
        *state = gState;
    } else {
        dagu_slpi_state_init(state);
    }
    state->dryRun = FALSE;
    seeResetState(state);
    __atomic_store_n(&gActiveState, state, __ATOMIC_RELEASE);

    if (!booted || __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE) == 0u) {
        /* Cold boot, or the channel that was up went away: the S3-0 round is what brings the
         * transport back, and it also re-fills the service directory Step A reads. */
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: %s, running the boot round first\n",
                 booted ? "glink is down" : "no boot yet");
        if (booted) resetObservation(state);
        rc = probeLocked(state);
    } else {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see: reusing glink %s up=%u node=%u svc=%u\n",
                 DAGU_SLPI_GLINK_CHANNEL, (unsigned)state->glinkUp,
                 (unsigned)state->remoteNode, (unsigned)state->serviceCount);
        rc = 0;
    }
    if (rc == 0) rc = seeLocked(state);

    state->seeRan = TRUE;
    state->seeRc = rc;
    __atomic_store_n(&gActiveState, nullptr, __ATOMIC_RELEASE);
    gState = *state;
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "see round finished rc=%d\n", (int)rc);
    return rc;
}

/* The async round's thread. The dryrun flag is published before the thread is started, so the
 * new thread reads it after the kernel's own publication of the start. */
VOID probeThread(VOID *arg, wait_result_t waitResult)
{
    const BOOL dryRun = __atomic_load_n(&gAsyncDryRun, __ATOMIC_ACQUIRE) != 0u;
    const BOOL see = __atomic_load_n(&gAsyncSee, __ATOMIC_ACQUIRE) != 0u;

    (VOID)arg;
    (VOID)waitResult;
    if (see) {
        (VOID)seeRun();
    } else {
        (VOID)probeRun(dryRun);
    }
    __atomic_store_n(&gAsyncSee, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * S3-FastRPC Wave 1B: the shared-GLINK bridge
 *
 * These four are the whole contract between the FastRPC engine (qcom/slpi/fastrpc) and the one
 * link this file owns. Each one is a thin, gate-wrapped call: the policy (when to boot, what to
 * open, how to retry) belongs to the engine, and the transport discipline (the gate, the SMEM
 * FIFO binding, the doorbell) belongs here.
 * ------------------------------------------------------------------------------------------- */

/* Boots the SLPI through the S3-0 round when it is not up, then answers whether a usable GLINK
 * link with the "IPCRTR" channel exists. A round already in flight (a `sensor.slpi see` on the
 * console) is waited out rather than raced: the boot latch is one-shot per boot, so the caller
 * simply arrives a few hundred milliseconds later. */
INT32 dagu_slpi_ensure_booted(VOID)
{
    UINT32 attempt;

    for (attempt = 0u; attempt < 240u; ++attempt) {
        const BOOL live = (__atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u) &&
                          (__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) != 0u) &&
                          (gChannel != nullptr);
        INT32 rc;

        if (live) return DaguSlpiOk;
        rc = probeRun(FALSE);
        if (rc == DaguSlpiBusy) {
            IOSleep(250);
            continue;
        }
        if (rc != DaguSlpiOk) {
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: boot rc=%d\n", (int)rc);
            return rc;
        }
        if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) != 0u) && (gChannel != nullptr)) {
            return DaguSlpiOk;
        }
        /* The round completed but the channel never came up: a second round would only repeat
         * the same 12 s, so say so once. */
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: no glink %s after boot\n",
                  DAGU_SLPI_GLINK_CHANNEL);
        return DaguSlpiNoGlink;
    }
    return DaguSlpiBusy;
}

QcomGlinkChannel *dagu_slpi_glink_open_fastrpc(QcomGlinkClient client, UINT8 *intentBuf,
                                               UINT32 intentSize, UINT32 intentCount)
{
    QcomGlinkChannel *channel;
    BOOL took;

    if (gFastRpcChannel != nullptr) return gFastRpcChannel;   /* idempotent */
    if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) || (gChannel == nullptr)) {
        if (dagu_slpi_ensure_booted() != DaguSlpiOk) return nullptr;
    }
    if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) || (gChannel == nullptr)) {
        return nullptr;
    }
    took = linkTake();
    channel = qcom_glink_channel(&gLink, QCOM_FASTRPC_GLINK_CHANNEL, intentSize, intentCount,
                                 intentBuf, &client, nullptr, 1u);
    linkDrop(took);
    if (channel == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: no channel slot for %s\n",
                  QCOM_FASTRPC_GLINK_CHANNEL);
        return nullptr;
    }
    gFastRpcChannel = channel;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: %s opened (%u x %u B)\n",
             QCOM_FASTRPC_GLINK_CHANNEL, (unsigned)intentCount, (unsigned)intentSize);
    return channel;
}

INT32 dagu_slpi_glink_send_fastrpc(const UINT8 *data, UINT32 len)
{
    UINT32 tries;

    if (gFastRpcChannel == nullptr) return QcomGlinkNotOpen;
    if (__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) return QcomGlinkNotOpen;
    for (tries = 0u; tries < 20u; ++tries) {
        BOOL took = linkTake();
        const INT32 rc = qcom_glink_send(&gLink, gFastRpcChannel, data, len);
        linkDrop(took);
        if (rc == QcomGlinkOk || rc != QcomGlinkAgain) return rc;
        /* Not now (no free remote intent / no FIFO room): service the link, then retry. The
         * gate is dropped across the sleep on purpose -- it is a spin lock. */
        (VOID)glinkService();
        IOSleep(1);
    }
    return QcomGlinkAgain;
}

INT32 dagu_slpi_glink_poll(VOID)
{
    if (__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) return QcomGlinkNotOpen;
    return glinkService();
}

/* One gated snapshot for the FastRPC engine's post-claim log line. Everything it returns is
 * copied out while the gate is held, so the caller never reads a half-updated channel. */
VOID dagu_slpi_glink_fastrpc_diag(QcomGlinkStats *statsOut, UINT32 *lcidOut, UINT32 *rcidOut,
                                 UINT32 *unkOpensOut, CHAR8 *unkNamesOut, UINTN unkNamesCap)
{
    BOOL took;
    UINTN i;

    if (statsOut != 0) {
        UINT8 *p = (UINT8 *)statsOut;
        for (i = 0u; i < sizeof(*statsOut); ++i) p[i] = 0u;
    }
    if (lcidOut != 0) *lcidOut = 0u;
    if (rcidOut != 0) *rcidOut = 0u;
    if (unkOpensOut != 0) *unkOpensOut = 0u;
    if (unkNamesOut != 0 && unkNamesCap != 0u) unkNamesOut[0] = '\0';

    took = linkTake();
    if (statsOut != 0) qcom_glink_stats(&gLink, gFastRpcChannel, statsOut);
    if (gFastRpcChannel != nullptr) {
        if (lcidOut != 0) *lcidOut = (UINT32)gFastRpcChannel->lcid;
        if (rcidOut != 0) *rcidOut = (UINT32)gFastRpcChannel->rcid;
    }
    if (unkOpensOut != 0) *unkOpensOut = gLink.unknown_opens;
    if (unkNamesOut != 0 && unkNamesCap != 0u) {
        for (i = 0u; i + 1u < unkNamesCap && i < (UINTN)QCOM_GLINK_UNKNOWN_NAMES; ++i) {
            unkNamesOut[i] = gLink.unknown_names[i];
            if (unkNamesOut[i] == '\0') break;
        }
        unkNamesOut[(i < unkNamesCap) ? i : (unkNamesCap - 1u)] = '\0';
    }
    linkDrop(took);
}

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */
INT32 dagu_slpi_probe_run(VOID)
{
    return probeRun(FALSE);
}

INT32 dagu_slpi_probe_run_async(BOOL dryRun)
{
    thread_t worker = THREAD_NULL;
    kern_return_t created;

    /* The exchange is the whole idempotence protocol: a second start while a thread exists is
     * refused before anything is set up, so two rounds can never interleave. */
    if (__atomic_exchange_n(&gRunning, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguSlpiBusy;
    /* A boot-time round (mask 0x400) may be inside probeRun() right now; say busy instead of
     * starting a thread that would come straight back with DaguSlpiBusy. */
    if (__atomic_load_n(&gBusy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
        return DaguSlpiBusy;
    }
    __atomic_store_n(&gAsyncDryRun, dryRun ? 1u : 0u, __ATOMIC_RELEASE);
    created = kernel_thread_start(probeThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "async probe thread start failed rc=%d\n",
                  (INT32)created);
        return (INT32)created;
    }
    thread_deallocate(worker);
    /* The caller is a console callback on the USB path: this line and the return are all it
     * does, which is what keeps a 12 s round off the CDC/usbmux thread. */
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "async probe started (dryrun=%u)\n", dryRun ? 1u : 0u);
    return DaguSlpiOk;
}

/* S3-1 Wave 2: the SEE round's async starter. Same gRunning/gBusy protocol as the probe pair
 * above, and for the same reason: the console callback runs on the USB CDC/usbmux thread, and
 * a cold SEE round is ~15 s of PAS, GLINK, six lookups and a 2.5 s capture. */
INT32 dagu_slpi_probe_see_async(VOID)
{
    thread_t worker = THREAD_NULL;
    kern_return_t created;

    if (__atomic_exchange_n(&gRunning, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguSlpiBusy;
    if (__atomic_load_n(&gBusy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
        return DaguSlpiBusy;
    }
    __atomic_store_n(&gAsyncDryRun, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAsyncSee, 1u, __ATOMIC_RELEASE);
    created = kernel_thread_start(probeThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gAsyncSee, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "async SEE thread start failed rc=%d\n",
                  (INT32)created);
        return (INT32)created;
    }
    thread_deallocate(worker);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "async SEE probe started\n");
    return DaguSlpiOk;
}

BOOL dagu_slpi_probe_busy(VOID)
{
    return (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gBusy, __ATOMIC_ACQUIRE) != 0u)
               ? TRUE
               : FALSE;
}

INT32 dagu_slpi_get_state(DaguSlpiProbeState *out)
{
    if (out == 0) return DaguSlpiArgument;
    *out = gState;
    return DaguSlpiOk;
}

#endif /* DAGU_SLPI_KERNEL */
