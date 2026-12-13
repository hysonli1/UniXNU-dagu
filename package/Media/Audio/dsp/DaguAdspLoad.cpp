/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The ADSP boot sequence itself. DaguAdspLoad.h carries the step list and why each step exists;
 * this file is the code, in the same order, with the one rule that is easy to lose in a
 * refactor written down where it happens:
 *
 *   the carveout is unmapped before PAS_AUTH_AND_RESET, because the secure world locks the
 *   region when it authenticates and a live CPU mapping over it is a fault waiting to happen.
 *
 * This unit is kernel-only (IOKit, XNU threads, SMC). Its globals are all zero-initialised POD -
 * the windows, the SMEM view, the FAT volume, the MDT image and the two bounce buffers - so the
 * object has no __GLOBAL__sub_I_* and no __DATA,__mod_init_func entry, which
 * scripts/dagu/dagu-audio.py asserts for every member of the archive. */
#include "types.h"
#include "DaguAdspLoad.h"
#include "../board/DaguAudioBoard.h"
#include "../ipc/QcomScm.h"
#include "../ipc/QcomSmem.h"
#include "../ipc/QcomSmp2p.h"
#include "../ipc/QcomQmp.h"
#include "../ipc/QcomMdt.h"
#include "../storage/DaguFatFs.h"
#include "DaguRpmhVote.h"
#include "DebugUtil/DebugUtil.h"

#if defined(DAGU_AUDIO_KERNEL)

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <string.h>

/* XNU prototypes whose declared type is XNU's own. This is the one "extern C XNU signature"
 * exception D-019 allows, and it is needed to mask interrupts across the SMC exactly as
 * package/Adreno650/zap/A650Zap.cpp does. */
extern "C" boolean_t ml_set_interrupts_enabled(boolean_t);

/* The GIC SPI hook the UFS driver also uses (package/NativeUfs-dagu/NativeUfs.cpp:1043). Its
 * second parameter is XNU's `bool`, which is the same arm64 type BOOL is in C++, so this
 * declaration is the same ABI. Weak: a kernel built without the armcpu carrier still links and
 * the boot polls instead of taking the interrupt. */
extern "C" IOReturn armcpu_spi_attach(UINT32 intid, bool enable, VOID (*handler)(VOID *),
                                     VOID *context, UINT32 *a, UINT64 *b)
    __attribute__((weak_import));

/* package/NativeUfs-dagu/NativeUfs.cpp:1750 and :1790 spell these `int`; INT32 is the same arm64
 * type and the linkage is C, so the declaration is the same ABI. Weak for the same reason. */
extern "C" INT32 native_ufs_part_find(const CHAR8 *name, UINT32 *lun, UINT64 *first,
                                     UINT64 *blocks) __attribute__((weak_import));
extern "C" INT32 native_ufs_part_read(UINT32 lun, UINT64 lba, UINT32 blocks, VOID *dst)
    __attribute__((weak_import));

namespace {

/* ---------------------------------------------------------------------------------------------
 * Windows
 * ------------------------------------------------------------------------------------------- */
struct Window {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

/* SMEM and IPCC stay mapped for the life of the kernel: the console, the doorbell helper and
 * wave 2's GLINK poll all work on these two. The rest are released as soon as their step ends. */
Window gSmemWindow = {};
Window gIpccWindow = {};
Window gQmpWindow = {};
Window gTcsrWindow = {};
Window gCarveoutWindow = {};

BOOL mapWindow(Window *window, UINT64 base, UINT64 bytes, IOOptionBits options)
{
    /* A retried boot (or a second survey) must not leak the previous mapping. */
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

UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return *reinterpret_cast<volatile UINT32 *>(base + offset);
}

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

/* Clean and invalidate [p, p + bytes) to the point of coherency, then a full barrier. This is
 * what the secure world sees: it reads the metadata and the carveout through its own mapping, so
 * the bytes must have left this core's caches first. Line size comes from CTR_EL0, as in
 * A650Zap.cpp's CleanToPoc. */
VOID cleanToPoc(const VOID *p, UINTN bytes)
{
    if (!p || !bytes) return;
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)(4u) << ((UINT32)(ctr >> 16) & 15u);
    const ADDRESS start = PTR_TO_ADDR(p) & ~(ADDRESS)(line - 1u);
    const ADDRESS end = PTR_TO_ADDR(p) + bytes;
    for (ADDRESS at = start; at < end; at += line) {
        __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---------------------------------------------------------------------------------------------
 * SMEM: the APPS <-> ADSP partition (host 0 <-> host 2) under the TCSR hardware mutex.
 * ------------------------------------------------------------------------------------------- */
constexpr UINT32 kMutexBit = 1u;
constexpr UINT32 kMutexTries = 1000u;
constexpr UINT32 kMutexDelayUs = 20u;

QcomSmem gSmem = {};             /* base = the SMEM window, size = DAGU_SMEM_SIZE */
QcomSmemPartition gPart = {};    /* the APPS <-> ADSP partition */
QcomSmp2p gSmp2p = {};           /* outbound item 429 ("master-kernel") */

BOOL lockSmem(UINT32 *waits)
{
    if (!gTcsrWindow.va) return false;
    volatile UINT32 *registerValue = reinterpret_cast<volatile UINT32 *>(
        gTcsrWindow.va + DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX);
    for (UINT32 spin = 0; spin < kMutexTries; ++spin) {
        if ((*registerValue & kMutexBit) == 0u) {
            *registerValue = *registerValue | kMutexBit;
            __asm__ volatile("dsb sy" ::: "memory");
            if ((*registerValue & kMutexBit) != 0u) {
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
    if (!gTcsrWindow.va) return;
    volatile UINT32 *registerValue = reinterpret_cast<volatile UINT32 *>(
        gTcsrWindow.va + DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX);
    *registerValue = *registerValue & ~kMutexBit;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Offset and size of an SMEM item of the ADSP partition, in image bytes. Read-only: the item
 * table is walked without the mutex, which is what the reference does for its find helper. */
INT32 smemItem(UINT16 item, UINT32 *offset, UINT32 *size)
{
    return qcom_smem_find(&gSmem, &gPart, item, offset, size);
}

/* ---------------------------------------------------------------------------------------------
 * SMC: the secure-world PAS calls (qcom_scm-smc.c shape).
 *
 * x0 = function id, x1 = argument-type word, x2.. = arguments; INTERRUPTED (1) resumes with
 * x0 = 1 and the returned x6; V2_EBUSY (-12) backs off 30 ms up to 20 times. Interrupts stay
 * masked on this core across the call and its resumes, the same policy as A650Zap.cpp.
 * ------------------------------------------------------------------------------------------- */
constexpr UINT64 kScmInterrupted = 1u;
constexpr INT64 kScmV2Busy = -12;
constexpr UINT32 kScmResumeMax = 64u;
constexpr UINT32 kScmBusyMax = 20u;
constexpr UINT32 kScmBusyDelayUs = 30000u;

struct ScmResult {
    INT64 status;   /* x0 */
    UINT64 value;   /* x1 */
    UINT32 resumes;
};

ScmResult scmCall(UINT64 function, UINT64 arginfo, UINT64 a0, UINT64 a1, UINT64 a2)
{
    const boolean_t wasEnabled = ml_set_interrupts_enabled(FALSE);
    ScmResult out = {-1000, 0u, 0u};
    UINT64 first = function;
    UINT64 x6In = 0u;
    UINT32 resume = 0u;
    UINT32 busy = 0u;

    for (UINT32 guard = 0; guard < 100u; ++guard) {
        register UINT64 x0 asm("x0") = first;
        register UINT64 x1 asm("x1") = arginfo;
        register UINT64 x2 asm("x2") = a0;
        register UINT64 x3 asm("x3") = a1;
        register UINT64 x4 asm("x4") = a2;
        register UINT64 x5 asm("x5") = 0u;
        register UINT64 x6 asm("x6") = x6In;
        register UINT64 x7 asm("x7") = 0u;
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5),
                           "+r"(x6), "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
                           "x17", "memory");
        if (x0 == kScmInterrupted) {
            if (++resume > kScmResumeMax) break;
            first = kScmInterrupted;
            x6In = x6;
            continue;
        }
        if (static_cast<INT64>(x0) == kScmV2Busy && busy++ < kScmBusyMax) {
            first = function;
            x6In = 0u;
            IODelay(kScmBusyDelayUs);
            continue;
        }
        out.status = static_cast<INT64>(x0);
        out.value = x1;
        out.resumes = resume;
        break;
    }
    ml_set_interrupts_enabled(wasEnabled);
    return out;
}

/* Three PAS wrappers, each exactly the argument list qcom_scm-64.c builds:
 *   INIT_IMAGE      ARGS(2, VAL, RW)   (pas id, metadata physical address)
 *   MEM_SETUP       ARGS(3)            (pas id, base, size)
 *   AUTH_AND_RESET  ARGS(1)            (pas id)
 * A call succeeds when x0 and x1 are both 0 (`ret ?: res.a1`). */
ScmResult pasCall(UINT32 command, UINT32 arginfo, UINT64 a0, UINT64 a1, UINT64 a2)
{
    return scmCall(QcomScmFn(QCOM_SCM_SVC_PIL, command), arginfo, a0, a1, a2);
}

/* ---------------------------------------------------------------------------------------------
 * IPCC doorbells
 * ------------------------------------------------------------------------------------------- */
constexpr UINT32 kEventSmp2p = 1u << 0;
constexpr UINT32 kEventGlink = 1u << 1;
constexpr UINT32 kEventAop = 1u << 2;
constexpr UINT32 kIpccDrainGuard = 32u;

volatile UINT32 gPendingEvents = 0u;

/* Reads and acknowledges every pending IPCC doorbell, returning the event bits they stood for.
 * Called from the interrupt handler and from every polling loop, so it has to be safe either
 * way: the RECV_ID read and the RECV_CLEAR write are what acknowledge the line. */
UINT32 ipccDrain(VOID)
{
    UINT32 events = 0u;
    if (!gIpccWindow.va) return 0u;
    for (UINT32 guard = 0; guard < kIpccDrainGuard; ++guard) {
        const UINT32 id = rd32(gIpccWindow.va, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr32(gIpccWindow.va, QCOM_IPCC_RECV_CLEAR, id);
        if (id == QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) {
            events |= kEventSmp2p;
        } else if (id == QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            events |= kEventGlink;
        } else if (id == QcomIpccId(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            events |= kEventAop;
        }
    }
    if (events) __atomic_fetch_or(&gPendingEvents, events, __ATOMIC_ACQ_REL);
    return events;
}

/* The GIC handler: acknowledge the doorbells and record what they meant. The boot, the console
 * and wave 2 all poll too, so the handler never has to wake anything. */
VOID ipccInterrupt(VOID *context)
{
    (VOID)context;
    (VOID)ipccDrain();
}

/* ---------------------------------------------------------------------------------------------
 * Firmware: modem_a / modem / modem_b -> FAT32 -> image/adsp.mdt + image/adsp.bNN
 * ------------------------------------------------------------------------------------------- */
struct FatContext {
    UINT32 lun;
};

DaguFatVolume gVolume = {};
DaguFatFile gMdtFile = {};
QcomMdtImage gMdt = {};
UINT8 gMdtBuffer[DAGU_ADSP_MDT_BYTES] = {};
UINT8 gChunk[DAGU_ADSP_CHUNK_BYTES] = {};

INT32 fatReadBlocks(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    const FatContext *fat = static_cast<const FatContext *>(context);
    if (!native_ufs_part_read || !fat || !dst) return DaguFatIoError;
    return native_ufs_part_read(fat->lun, lba4k, count4k, dst) ? 0 : DaguFatIoError;
}

INT32 mdtRead(void *context, UINT64 offset, void *to, BYTES length)
{
    (VOID)context;
    if (!to || offset > (UINT64)DAGU_ADSP_MDT_BYTES) return QcomMdtReadError;
    if ((UINT64)length > (UINT64)DAGU_ADSP_MDT_BYTES - offset) return QcomMdtReadError;
    memcpy(to, gMdtBuffer + (UINTN)offset, length);
    return 0;
}

/* "image/adsp.bXY": the two digits are the DECIMAL program-header index, matching what the
 * firmware actually ships on the FAT volume (image/adsp.b00..adsp.b18 on this board) and the
 * split-image convention qcom_mdt_load uses (mdt_loader.c:174 sprintf(fw_name + len - 3,
 * "b%02d", i) - %02d, not %02x). Hex nibbles here asked for image/adsp.b0a at index 10 and the
 * read failed with "missing". */
BOOL segmentPath(UINT32 index, CHAR8 *path)
{
    const CHAR8 prefix[] = "image/adsp.b00";
    if (index >= 100u) return false; /* only two digits fit; never truncate to a wrong file */
    for (UINT32 i = 0; i < (UINT32)sizeof(prefix); ++i) path[i] = prefix[i];
    path[12] = (CHAR8)('0' + (index / 10u) % 10u);
    path[13] = (CHAR8)('0' + index % 10u);
    return true;
}

/* Mounts one candidate partition and locates image/adsp.mdt in it. */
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
    return dagu_fat_find_path(&gVolume, "image/adsp.mdt", &gMdtFile) == DaguFatOk;
}

/* Reads image/adsp.mdt and parses its ELF32 program headers. */
INT32 loadFirmwareHeaders(DaguAdspBootState *out, FatContext *context)
{
    static const CHAR8 *const kPartitions[] = {"modem_a", "modem", "modem_b"};
    BOOL mounted = false;
    const CHAR8 *chosen = nullptr;

    for (UINT32 index = 0; index < ARRAY_SIZE(kPartitions) && !mounted; ++index) {
        if (firmwareOnPartition(kPartitions[index], context)) {
            mounted = true;
            chosen = kPartitions[index];
        }
    }
    if (!mounted || !chosen) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "no FAT32 image/adsp.mdt on modem_a/modem/modem_b\n");
        return DaguFatNotFound;
    }
    out->fatMounted = true;
    for (UINT32 index = 0; chosen[index] != 0 && index + 1u < DAGU_ADSP_PART_NAME; ++index) {
        out->firmwarePart[index] = chosen[index];
    }

    out->mdtFound = true;
    out->mdtBytes = gMdtFile.size;
    if (gMdtFile.size == 0u || gMdtFile.size > DAGU_ADSP_MDT_BYTES) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt is %u bytes; buffer is %u\n",
                 (unsigned)gMdtFile.size, (unsigned)DAGU_ADSP_MDT_BYTES);
        return QcomMdtTooSmall;
    }
    if (dagu_fat_read_file(&gVolume, &gMdtFile, 0u, gMdtBuffer, gMdtFile.size) != DaguFatOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt read failed (%u bytes)\n",
                 (unsigned)gMdtFile.size);
        return DaguFatIoError;
    }

    out->mdtRc = qcom_mdt_parse(&gMdt, gMdtFile.size, mdtRead, nullptr);
    if (out->mdtRc != QcomMdtOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt parse rc=%d\n", (int)out->mdtRc);
        return out->mdtRc;
    }
    out->mdtMinPaddr = gMdt.min_paddr;
    out->mdtRelocSpan = gMdt.reloc_span;
    out->mdtPieces = qcom_mdt_piece_count(&gMdt);
    out->carveoutOk =
        qcom_mdt_check_carveout(&gMdt, DAGU_ADSP_CARVEOUT_PHYS, DAGU_ADSP_CARVEOUT_SIZE) ==
        QcomMdtOk;
    if (!out->carveoutOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                  "adsp image does not fit the carveout: min=0x%llx span=0x%llx size=0x%llx\n",
                  (unsigned long long)gMdt.min_paddr,
                  (unsigned long long)gMdt.reloc_span,
                  (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
        return QcomMdtNoSpace;
    }
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt %u B part=%s pieces=%u min=0x%llx span=0x%llx\n",
              (unsigned)out->mdtBytes, out->firmwarePart, (unsigned)out->mdtPieces,
              (unsigned long long)out->mdtMinPaddr, (unsigned long long)out->mdtRelocSpan);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * SMP2P inbound item: item 443, entry "slave-kernel", bits FATAL/READY/HANDOVER.
 * ------------------------------------------------------------------------------------------- */
UINT32 gSlaveInOffset = 0u;
UINT32 gSlaveInSize = 0u;

/* Reads the current bits of "slave-kernel". Returns 1 with *bits set when the item exists and is
 * a valid SMP2P item, 0 when the ADSP has not published it yet or has not finished writing it. */
INT32 smp2pSlaveBits(UINT32 *bits)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (smemItem((UINT16)DAGU_SMP2P_ITEM_IN, &offset, &size) != QcomSmemOk) return 0;
    if (size < QCOM_SMP2P_ITEM_BYTES) return 0;
    gSlaveInOffset = offset;
    gSlaveInSize = size;
    volatile UINT32 *in = reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + offset);
    if (qcom_smp2p_check_in(in, (UINT16)DAGU_SMEM_HOST_APPS, (UINT16)DAGU_SMEM_HOST_ADSP) !=
        QcomSmp2pOk) {
        return 0;
    }
    QcomSmp2p view = {};
    view.in = in;
    view.local_pid = (UINT16)DAGU_SMEM_HOST_APPS;
    view.remote_pid = (UINT16)DAGU_SMEM_HOST_ADSP;
    const INT32 entry = qcom_smp2p_find_in(&view, DAGU_SMP2P_ENTRY_IN);
    if (entry < 0) return 0;
    *bits = qcom_smp2p_in_value(&view, entry);
    return 1;
}

/* Item 423 (ADSP crash reason, in the global partition): 48 printable bytes, NUL terminated.
 * Returns TRUE when the item holds something, so the poll can stop on the first crash. */
BOOL readCrashReason(DaguAdspBootState *out)
{
    QcomSmemPartition global = {};
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) !=
        QcomSmemOk) {
        return false;
    }
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (qcom_smem_find(&gSmem, &global, (UINT16)DAGU_SMEM_ITEM_ADSP_CRASH, &offset, &size) !=
            QcomSmemOk ||
        size == 0u) {
        return false;
    }
    out->crashPresent = true;
    out->crashSize = size;
    UINT32 n = 0u;
    for (; n < DAGU_ADSP_CRASH_TEXT && n < size; ++n) {
        const UINT8 value = gSmemWindow.va[offset + n];
        if (value == 0u) break;
        /* Printable ASCII only: an unknown build must not put control bytes on the console. */
        out->crashReason[n] = (value >= 0x20u && value <= 0x7eu) ? (CHAR8)value : '.';
    }
    out->crashReason[n] = 0;
    return n != 0u;
}

/* ---------------------------------------------------------------------------------------------
 * QMP kick and the SMP2P ring: both are IPCC doorbells.
 * ------------------------------------------------------------------------------------------- */
VOID qmpKick(VOID *context)
{
    (VOID)context;
    dagu_audio_ipcc_ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

VOID ringSmp2p(VOID)
{
    dagu_audio_ipcc_ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
}


/* ---------------------------------------------------------------------------------------------
 * The record of the boot and its two locks. `gBooted` makes a repeat call cheap; `gBusy` keeps a
 * second caller out while the first is inside the sequence (two POST votes on one TCS would
 * interleave badly).
 * ------------------------------------------------------------------------------------------- */
DaguAdspBootState gBootState = {};
volatile UINT32 gBooted = 0u;
volatile UINT32 gBusy = 0u;

/* The metadata descriptor lives from PAS_INIT_IMAGE until PAS_AUTH_AND_RESET, so the secure
 * world's reference to the blob cannot be freed underneath it. */
IOBufferMemoryDescriptor *gMetadata = nullptr;

VOID releaseMetadata(VOID)
{
    if (!gMetadata) return;
    gMetadata->complete();
    gMetadata->release();
    gMetadata = nullptr;
}

/* ---------------------------------------------------------------------------------------------
 * Step 5: AOSS QMP handshake and the load_state message.
 *
 * The text is the reference board's, verbatim (J716fAdspProbe.cpp:744): the AOP parses this
 * key/value form without quotes and with the resource named in `res`, so
 * "{class: image, res: load_state, name: adsp, val: on}" is the only accepted spelling - a
 * JSON-shaped variant is a different protocol and the AOP ignores it.
 * ------------------------------------------------------------------------------------------- */
constexpr CHAR8 kQmpLoadState[] = "{class: image, res: load_state, name: adsp, val: on}";

INT32 qmpLoadState(DaguAdspBootState *out)
{
    if (!gQmpWindow.va) return -12;

    QcomQmp qmp = {};
    qcom_qmp_init(&qmp, reinterpret_cast<volatile UINT32 *>(gQmpWindow.va), DAGU_AOSS_QMP_SIZE,
                  qmpKick, nullptr);

    const UINT32 openStart = nowMs();
    for (;;) {
        (VOID)ipccDrain();
        const INT32 state = qcom_qmp_step(&qmp);
        if (state == QcomQmpOpen) break;
        if (state < 0) {
            out->qmpRc = state;
            return state;
        }
        if ((UINT32)(nowMs() - openStart) >= DAGU_ADSP_QMP_OPEN_MS) {
            out->qmpRc = -110;
            return -110;
        }
        IOSleep(2);
    }
    out->qmpMagic = rd32(gQmpWindow.va, 0u);

    const INT32 sendRc = qcom_qmp_send(&qmp, kQmpLoadState);
    if (sendRc != QcomQmpSending) {
        out->qmpRc = sendRc;
        return sendRc;
    }

    const UINT32 sendStart = nowMs();
    for (;;) {
        (VOID)ipccDrain();
        const INT32 state = qcom_qmp_step(&qmp);
        if (state == QcomQmpOpen) {
            out->qmpOk = true;
            out->qmpRc = 0;
            return 0;
        }
        if (state < 0) {
            out->qmpRc = state;
            return state;
        }
        if ((UINT32)(nowMs() - sendStart) >= DAGU_ADSP_QMP_SEND_MS) {
            qcom_qmp_abandon(&qmp);
            out->qmpRc = -110;
            return -110;
        }
        IOSleep(2);
    }
}

/* ---------------------------------------------------------------------------------------------
 * Step 7: the metadata blob and PAS_INIT_IMAGE.
 *
 * The blob is NOT the whole .mdt by definition: it is the header part (p_filesz of program
 * header 0) followed by the hash segment, which on this board sits right behind the headers, so
 * the blob and the 8220-byte .mdt happen to be the same bytes. It has to be physically
 * contiguous, page aligned and uncached (memory protection is enabled for it during the SMC),
 * which is exactly what IOBufferMemoryDescriptor with kIOMemoryPhysicallyContiguous gives.
 * ------------------------------------------------------------------------------------------- */
INT32 setupMetadata(DaguAdspBootState *out)
{
    const UINT64 bytes = qcom_mdt_metadata_size(&gMdt);
    out->metaBytes = bytes;
    if (bytes == 0u || bytes > DAGU_ADSP_META_MAX) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "metadata blob %llu B (max %u)\n",
                  (unsigned long long)bytes, (unsigned)DAGU_ADSP_META_MAX);
        return QcomMdtNoHash;
    }
    const UINT64 aligned = AlignUp(bytes, 4096u);

    IOBufferMemoryDescriptor *descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        (IOByteCount)aligned, 0xFFFFFFF000ULL);
    if (!descriptor || descriptor->prepare() != kIOReturnSuccess) {
        if (descriptor) descriptor->release();
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "metadata buffer %llu B alloc failed\n",
                  (unsigned long long)aligned);
        return -12;
    }

    UINT8 *va = static_cast<UINT8 *>(descriptor->getBytesNoCopy());
    const UINT64 pa = (UINT64)descriptor->getPhysicalSegment(0, nullptr);
    if (!va || !pa) {
        descriptor->complete();
        descriptor->release();
        return -12;
    }
    memset(va, 0, (UINTN)aligned);
    INT32 rc = qcom_mdt_metadata(&gMdt, mdtRead, nullptr, va, aligned);
    if (rc != QcomMdtOk) {
        descriptor->complete();
        descriptor->release();
        return rc;
    }
    cleanToPoc(va, (UINTN)aligned);
    out->metaPa = pa;

    /* ARGS(2, VAL, RW): the PAS id by value, the blob as a read-write buffer. */
    const ScmResult result =
        pasCall(QCOM_SCM_PAS_INIT_IMAGE, QcomScmArgs(2u, QCOM_SCM_VAL, QCOM_SCM_RW, 0u),
                (UINT64)DAGU_ADSP_PAS_ID, pa, 0u);
    if (result.status != 0 || result.value != 0) {
        out->pasInitRc = (INT32)((result.status != 0) ? result.status : -1);
        descriptor->complete();
        descriptor->release();
        return out->pasInitRc;
    }
    out->pasInitRc = 0;
    gMetadata = descriptor;
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "PAS_INIT_IMAGE meta 0x%llx+0x%llx (%llu B)\n",
              (unsigned long long)out->metaPa, (unsigned long long)aligned,
              (unsigned long long)bytes);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * Step 8: PAS_MEM_SETUP. The board's carveout is handed over whole; the loadable span is checked
 * against it first and logged, because a span that does not match the carveout means the parser
 * read a different image than the one the region was sized for.
 * ------------------------------------------------------------------------------------------- */
INT32 setupMemSetup(DaguAdspBootState *out)
{
    const UINT64 span = (UINT64)gMdt.max_end - (UINT64)gMdt.min_paddr;
    const UINT64 alignedSpan = AlignUp((UINT64)gMdt.max_end, 4096u) - (UINT64)gMdt.min_paddr;
    if (alignedSpan > DAGU_ADSP_CARVEOUT_SIZE) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "span 0x%llx > carveout 0x%llx\n",
                  (unsigned long long)alignedSpan,
                  (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
        return QcomMdtNoSpace;
    }
    if (span != DAGU_ADSP_CARVEOUT_SIZE) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "image span 0x%llx, carveout 0x%llx\n",
                  (unsigned long long)span, (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
    }

    const ScmResult result =
        pasCall(QCOM_SCM_PAS_MEM_SETUP, QcomScmArgs(3u, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL),
                (UINT64)DAGU_ADSP_PAS_ID, DAGU_ADSP_CARVEOUT_PHYS, DAGU_ADSP_CARVEOUT_SIZE);
    out->pasMemSetupBytes = (UINT32)DAGU_ADSP_CARVEOUT_SIZE;
    if (result.status != 0 || result.value != 0) {
        out->pasMemRc = (INT32)((result.status != 0) ? result.status : -1);
        return out->pasMemRc;
    }
    out->pasMemRc = 0;
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "PAS_MEM_SETUP 0x%llx+0x%llx\n",
              (unsigned long long)DAGU_ADSP_CARVEOUT_PHYS,
              (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * Step 9: the carveout.
 *
 * Each loadable segment occupies [p_paddr - min_paddr, + p_memsz) in the region. The whole
 * memsz is cleared first (that IS the .bss: no extra 4 KiB padding, because the last segment of
 * this image ends exactly at the end of the 37 MiB carveout and a page of padding would write
 * past it), then p_filesz bytes of image/adsp.bNN are copied in. The mapping is released before
 * the caller authenticates, because the secure world locks the region at AUTH time.
 * ------------------------------------------------------------------------------------------- */
INT32 loadSegments(DaguAdspBootState *out)
{
    if (!mapWindow(&gCarveoutWindow, DAGU_ADSP_CARVEOUT_PHYS, DAGU_ADSP_CARVEOUT_SIZE,
                   kIOMapAnywhere | kIOMapWriteCombineCache)) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "carveout 0x%llx+0x%llx map failed\n",
                  (unsigned long long)DAGU_ADSP_CARVEOUT_PHYS,
                  (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
        return -12;
    }

    INT32 rc = 0;
    const UINT32 pieces = qcom_mdt_piece_count(&gMdt);
    for (UINT32 index = 0; index < pieces && rc == 0; ++index) {
        QcomMdtPiece piece = {};
        rc = qcom_mdt_piece_layout(&gMdt, index, &piece);
        if (rc != QcomMdtOk) break;
        if (!piece.loadable) continue;

        if (piece.offset >= DAGU_ADSP_CARVEOUT_SIZE ||
            (UINT64)piece.memory_size > DAGU_ADSP_CARVEOUT_SIZE - piece.offset) {
            LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                      "segment %u at 0x%llx+0x%x leaves the carveout\n", (unsigned)index,
                      (unsigned long long)piece.offset, (unsigned)piece.memory_size);
            rc = QcomMdtOutside;
            break;
        }
        UINT8 *destination = const_cast<UINT8 *>(gCarveoutWindow.va + (UINTN)piece.offset);

        /* The segment's .bss: everything the file does not fill, cleared in place. */
        memset(destination, 0, piece.memory_size);

        if (piece.file_size != 0u) {
            CHAR8 path[20] = {};
            if (!segmentPath(index, path)) {
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "segment %u: no b%02u file name\n",
                          (unsigned)index, (unsigned)index);
                rc = QcomMdtBadHeaders;
                break;
            }
            DaguFatFile segment = {};
            if (dagu_fat_find_path(&gVolume, path, &segment) != DaguFatOk) {
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "segment %u: %s missing\n", (unsigned)index,
                          path);
                rc = DaguFatNotFound;
                break;
            }
            /* The file must hold at least the segment; a larger one is read up to p_filesz only
             * (request_firmware_into_buf has the same rule), so nothing extra reaches the
             * carveout. */
            if (segment.size < piece.file_size) {
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "%s is %u B, the header says %u\n", path,
                          (unsigned)segment.size, (unsigned)piece.file_size);
                rc = QcomMdtBadHeaders;
                break;
            }
            UINT32 done = 0u;
            while (done < piece.file_size) {
                UINT32 take = piece.file_size - done;
                if (take > DAGU_ADSP_CHUNK_BYTES) take = DAGU_ADSP_CHUNK_BYTES;
                if (dagu_fat_read_file(&gVolume, &segment, done, gChunk, take) != DaguFatOk) {
                    rc = DaguFatIoError;
                    break;
                }
                memcpy(destination + done, gChunk, take);
                done += take;
            }
            if (rc != 0) break;
            out->segmentBytes += piece.file_size;
        }
        cleanToPoc(destination, piece.memory_size);
        out->segmentsLoaded++;
    }

    __asm__ volatile("dsb sy" ::: "memory");
    unmapWindow(&gCarveoutWindow);
    out->carveoutUnmapped = (gCarveoutWindow.va == nullptr);
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "carveout: %u segments, %llu B, unmapped=%u rc=%d\n",
              (unsigned)out->segmentsLoaded, (unsigned long long)out->segmentBytes,
              out->carveoutUnmapped ? 1u : 0u, (int)rc);
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * Step 11: the SMEM GLINK items, so wave 2 opens QcomGlink on the window already mapped here.
 * 478 is the descriptor, 479 our FIFO (APPS -> ADSP) and 480 the ADSP's (ADSP -> APPS); the two
 * FIFOs are what the transport needs, so they decide `glinkItemsFound`.
 * ------------------------------------------------------------------------------------------- */
VOID probeGlinkItems(DaguAdspBootState *out)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_DESC, &offset, &size) == QcomSmemOk) {
        out->smemGlinkDescOff = offset;
        out->smemGlinkDescSize = size;
    }
    BOOL tx = false;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_TX, &offset, &size) == QcomSmemOk) {
        out->smemGlinkTxOff = offset;
        out->smemGlinkTxSize = size;
        tx = size != 0u;
    }
    BOOL rx = false;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk) {
        out->smemGlinkRxOff = offset;
        out->smemGlinkRxSize = size;
        rx = size != 0u;
    }
    out->glinkItemsFound = tx && rx;
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "glink items desc=%u/%u tx=%u/%u rx=%u/%u\n",
              (unsigned)out->smemGlinkDescOff, (unsigned)out->smemGlinkDescSize,
              (unsigned)out->smemGlinkTxOff, (unsigned)out->smemGlinkTxSize,
              (unsigned)out->smemGlinkRxOff, (unsigned)out->smemGlinkRxSize);
}

/* ---------------------------------------------------------------------------------------------
 * Step 11: wait for "slave-kernel" to go READY, and take HANDOVER when it comes.
 *
 * READY is the success condition (the ADSP is up and answering); HANDOVER only decides whether
 * the proxy votes are dropped. FATAL, or a non-empty crash reason, aborts immediately - a boot
 * that fails here would otherwise wait out the whole timeout for nothing.
 * ------------------------------------------------------------------------------------------- */
INT32 waitForSlave(DaguAdspBootState *out, UINT32 startedMs)
{
    for (;;) {
        (VOID)ipccDrain();
        out->pollRounds++;

        UINT32 bits = 0u;
        if (smp2pSlaveBits(&bits)) {
            out->smp2pBits = bits;
            if ((bits & DAGU_SMP2P_BIT_FATAL) != 0u) {
                (VOID)readCrashReason(out);
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp FATAL bit (0x%x)\n", (unsigned)bits);
                return -5;
            }
            if ((bits & DAGU_SMP2P_BIT_READY) != 0u) {
                if (!out->smp2pReady) {
                    out->smp2pReady = true;
                    out->bootMs = (UINT32)(nowMs() - startedMs);
                }
                if ((bits & DAGU_SMP2P_BIT_HANDOVER) != 0u) {
                    out->smp2pHandover = true;
                    return 0;
                }
            }
        }

        /* A crash reason can be published before any bit this poll watches for. */
        if (readCrashReason(out) && out->crashReason[0] != 0) {
            LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp crash reason \"%s\"\n", out->crashReason);
            return -5;
        }

        if ((UINT32)(nowMs() - startedMs) >= DAGU_ADSP_BOOT_TIMEOUT_MS) break;
        IOSleep(DAGU_ADSP_POLL_MS);
    }

    if (out->smp2pReady) return 0; /* READY without HANDOVER is still an ADSP that came up */
    (VOID)readCrashReason(out);
    LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp not ready in %u ms (bits=0x%x rounds=%u)\n",
              (unsigned)DAGU_ADSP_BOOT_TIMEOUT_MS, (unsigned)out->smp2pBits,
              (unsigned)out->pollRounds);
    return -110;
}

/* One failure bookkeeping point for the whole sequence. */
INT32 failAt(DaguAdspBootState *out, INT32 stage, INT32 rc)
{
    out->stage = -stage;
    out->rc = rc;
    LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp boot failed at step %d rc=%d\n", (int)stage, (int)rc);
    return rc;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */

VOID dagu_audio_ipcc_ring(UINT32 client, UINT32 signal)
{
    if (!gIpccWindow.va) return;
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gIpccWindow.va, QCOM_IPCC_SEND, QcomIpccId(client, signal));
    __asm__ volatile("dsb sy" ::: "memory");
}

volatile UINT8 *dagu_audio_adsp_smem_window(VOID)
{
    return gSmemWindow.va;
}

volatile UINT8 *dagu_audio_adsp_ipcc_window(VOID)
{
    return gIpccWindow.va;
}

INT32 dagu_audio_adsp_get_smem_glink(UINT32 *rx_off, UINT32 *rx_size, UINT32 *tx_off,
                                     UINT32 *tx_size)
{
    const DaguAdspBootState *state = &gBootState;
    if (!state->glinkItemsFound) return -1;
    if (rx_off) *rx_off = state->smemGlinkRxOff;
    if (rx_size) *rx_size = state->smemGlinkRxSize;
    if (tx_off) *tx_off = state->smemGlinkTxOff;
    if (tx_size) *tx_size = state->smemGlinkTxSize;
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * The boot itself, in the order DaguAdspLoad.h documents.
 * ------------------------------------------------------------------------------------------- */
namespace {

INT32 bootLocked(DaguAdspBootState *out)
{
    INT32 rc = 0;

    /* ---- 1. windows ---- */
    if (!mapWindow(&gSmemWindow, DAGU_SMEM_PHYS, DAGU_SMEM_SIZE,
                   kIOMapAnywhere | kIOMapInhibitCache)) {
        return failAt(out, DaguAdspStageMapped, -12);
    }
    out->smemMapped = true;
    gSmem.base = gSmemWindow.va;
    gSmem.size = (UINT32)DAGU_SMEM_SIZE;

    /* The TCSR mutex is required to allocate an SMEM item; without the window this cannot be
     * done safely, so it is a hard requirement here (unlike the read-only survey, which
     * downgrades to a best-effort walk). */
    out->tcsrMapped =
        mapWindow(&gTcsrWindow, DAGU_TCSR_MUTEX_BASE, 0x4000u, kIOMapAnywhere | kIOMapInhibitCache);
    if (!out->tcsrMapped) return failAt(out, DaguAdspStageMapped, -12);
    if (!mapWindow(&gIpccWindow, DAGU_IPCC_PHYS, DAGU_IPCC_SIZE,
                   kIOMapAnywhere | kIOMapInhibitCache)) {
        return failAt(out, DaguAdspStageMapped, -12);
    }
    out->ipccMapped = true;
    out->qmpMapped = mapWindow(&gQmpWindow, DAGU_AOSS_QMP_PHYS, DAGU_AOSS_QMP_SIZE,
                               kIOMapAnywhere | kIOMapInhibitCache);
    out->stage = DaguAdspStageMapped;

    /* ---- 2. firmware ---- */
    out->ufsSymbols = (native_ufs_part_find != nullptr) && (native_ufs_part_read != nullptr);
    if (!out->ufsSymbols) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "UFS partition reader not linked\n");
        return failAt(out, DaguAdspStageFirmware, -38);
    }
    FatContext fat = {};
    rc = loadFirmwareHeaders(out, &fat);
    if (rc != 0) return failAt(out, DaguAdspStageFirmware, rc);
    out->stage = DaguAdspStageFirmware;

    /* ---- 3. SMP2P outbound item 429 ---- */
    out->smp2pRc = qcom_smem_partition(&gSmem, (UINT16)DAGU_SMEM_HOST_APPS,
                                       (UINT16)DAGU_SMEM_HOST_ADSP, &gPart);
    if (out->smp2pRc != QcomSmemOk) return failAt(out, DaguAdspStageSmp2p, out->smp2pRc);

    if (!lockSmem(&out->smemMutexWaits)) return failAt(out, DaguAdspStageSmp2p, -16);
    out->smemMutexTaken = true;
    const INT32 allocRc = qcom_smem_alloc(&gSmem, &gPart, (UINT16)DAGU_SMP2P_ITEM_OUT,
                                          QCOM_SMP2P_ITEM_BYTES);
    unlockSmem();
    if (allocRc != QcomSmemOk && allocRc != QcomSmemExists) {
        return failAt(out, DaguAdspStageSmp2p, allocRc);
    }

    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (smemItem((UINT16)DAGU_SMP2P_ITEM_OUT, &offset, &size) != QcomSmemOk ||
        size < QCOM_SMP2P_ITEM_BYTES) {
        return failAt(out, DaguAdspStageSmp2p, -2);
    }
    out->smp2pOutOffset = offset;
    out->smp2pOutSize = size;
    /* The version word is written last, so the ADSP never sees a half-made item. */
    qcom_smp2p_init_out(&gSmp2p, reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + offset),
                        (UINT16)DAGU_SMEM_HOST_APPS, (UINT16)DAGU_SMEM_HOST_ADSP);
    if (qcom_smp2p_add_entry(&gSmp2p, DAGU_SMP2P_ENTRY_OUT) < 0) {
        return failAt(out, DaguAdspStageSmp2p, -28);
    }
    out->smp2pOutReady = true;
    out->stage = DaguAdspStageSmp2p;

    /* ---- 4. doorbells ---- */
    wr32(gIpccWindow.va, QCOM_IPCC_RECV_ENABLE,
         QcomIpccId(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP));
    wr32(gIpccWindow.va, QCOM_IPCC_RECV_ENABLE,
         QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P));
    wr32(gIpccWindow.va, QCOM_IPCC_RECV_ENABLE,
         QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP));
    __asm__ volatile("dsb sy" ::: "memory");
    out->ipccArmed = true;

    /* GIC SPI 229 (INTID 261). Without the armcpu carrier the boot still works: every loop here
     * polls, and the handler exists only to acknowledge the line. */
    if (armcpu_spi_attach != nullptr) {
        const IOReturn attached =
            armcpu_spi_attach(DAGU_IPCC_INTID, false, ipccInterrupt, nullptr, nullptr, nullptr);
        out->spiAttached = (attached == kIOReturnSuccess);
        if (!out->spiAttached) {
            LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "armcpu_spi_attach(%u) rc=%d; polling\n",
                      (unsigned)DAGU_IPCC_INTID, (int)attached);
        }
    }
    ringSmp2p();
    out->stage = DaguAdspStageDoorbells;

    /* ---- 5. AOSS QMP load_state (best effort, as in the reference) ---- */
    rc = qmpLoadState(out);
    if (rc != 0) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "AOSS QMP load_state rc=%d (continuing)\n", (int)rc);
    }
    out->stage = DaguAdspStageQmp;

    /* ---- 6. command database and the TCS 1 proxy vote (also best effort) ---- */
    (VOID)dagu_audio_cmddb_survey(&out->cmddb);
    if (out->cmddb.ready) {
        out->lcxIndex = out->cmddb.turboLcxIndex;
        out->lmxIndex = out->cmddb.turboLmxIndex;
        out->rpmhRc = dagu_audio_rpmh_vote_adsp(&out->cmddb, true);
        out->rpmhOk = (out->rpmhRc == 0);
        if (!out->rpmhOk) {
            LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "proxy vote lcx=%u lmx=%u rc=%d (continuing)\n",
                     (unsigned)out->lcxIndex, (unsigned)out->lmxIndex, (int)out->rpmhRc);
        }
    } else {
        out->rpmhRc = out->cmddb.rc;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "cmd-db not usable rc=%d (no proxy vote)\n",
                 (int)out->cmddb.rc);
    }
    out->stage = DaguAdspStageRails;

    /* ---- 7. metadata + PAS_INIT_IMAGE ---- */
    rc = setupMetadata(out);
    if (rc != 0) return failAt(out, DaguAdspStageMeta, rc);
    out->stage = DaguAdspStageMeta;

    /* ---- 8. PAS_MEM_SETUP ---- */
    rc = setupMemSetup(out);
    if (rc != 0) {
        releaseMetadata();
        return failAt(out, DaguAdspStageMemSetup, rc);
    }
    out->stage = DaguAdspStageMemSetup;

    /* ---- 9. carveout (unmapped again before the AUTH below) ---- */
    rc = loadSegments(out);
    if (rc != 0) {
        releaseMetadata();
        return failAt(out, DaguAdspStageLoaded, rc);
    }
    out->stage = DaguAdspStageLoaded;

    /* ---- 10. PAS_AUTH_AND_RESET ---- */
    const UINT32 startedMs = nowMs();
    const ScmResult auth =
        pasCall(QCOM_SCM_PAS_AUTH_RESET, QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u),
                (UINT64)DAGU_ADSP_PAS_ID, 0u, 0u);
    releaseMetadata();
    if (auth.status != 0 || auth.value != 0) {
        out->pasAuthRc = (INT32)((auth.status != 0) ? auth.status : -1);
        return failAt(out, DaguAdspStageStarted, out->pasAuthRc);
    }
    out->pasAuthRc = 0;
    out->stage = DaguAdspStageStarted;

    /* ---- 11. the ADSP's answer, then the GLINK items it published ---- */
    rc = waitForSlave(out, startedMs);
    probeGlinkItems(out);
    if (rc != 0) return failAt(out, DaguAdspStageUp, rc);
    out->stage = DaguAdspStageUp;

    /* ---- 12. HANDOVER: drop the two proxy votes, the ADSP owns the rails now ---- */
    if (out->smp2pHandover && out->cmddb.ready) {
        out->unvoted = dagu_audio_rpmh_vote_adsp(&out->cmddb, false) == 0;
    }

    out->rc = 0;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
             "adsp up: %u ms, %u segments/%llu B, pas=%d,%d,%d smp2p=0x%x spi=%u glink=%u "
             "desc=%u/%u rx=%u/%u tx=%u/%u\n",
             (unsigned)out->bootMs, (unsigned)out->segmentsLoaded,
             (unsigned long long)out->segmentBytes, (int)out->pasInitRc, (int)out->pasMemRc,
             (int)out->pasAuthRc, (unsigned)out->smp2pBits, out->spiAttached ? 1u : 0u,
             out->glinkItemsFound ? 1u : 0u, (unsigned)out->smemGlinkDescOff,
             (unsigned)out->smemGlinkDescSize, (unsigned)out->smemGlinkRxOff,
             (unsigned)out->smemGlinkRxSize, (unsigned)out->smemGlinkTxOff,
             (unsigned)out->smemGlinkTxSize);
    return 0;
}

} /* namespace */

INT32 dagu_audio_adsp_boot(DaguAdspBootState *out)
{
    if (!out) return DaguAdspArgument;
    memset(out, 0, sizeof(*out));
    out->stage = DaguAdspStageIdle;

    /* Idempotent: an ADSP that is already up answers from the record, without a register write
     * (a second PAS_AUTH_AND_RESET would reset a running ADSP). */
    if (__atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u) {
        *out = gBootState;
        return 0;
    }
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguAdspBusy;

    const INT32 rc = bootLocked(out);
    if (rc == 0) {
        gBootState = *out;
        __atomic_store_n(&gBooted, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    return rc;
}

BOOL dagu_audio_adsp_booted(VOID)
{
    return __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
}

const DaguAdspBootState *dagu_audio_adsp_last_boot(VOID)
{
    return &gBootState;
}

#endif /* DAGU_AUDIO_KERNEL */
