/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M2 Audio Phase A: the read-only ADSP + CS35L41 survey on dagu (Xiaomi Pad 6, SM8250-AC).
 *
 * Phase A answers two questions without disturbing anything: "is the firmware the boot loader
 * left behind still readable, and is the secure world willing to boot the ADSP?" and "are the
 * four CS35L41 powered and answering?". It is therefore built out of reads only:
 *
 *   - SMEM (0x80900000 + 2 MiB) is mapped read-only in effect (the window is uncached and the
 *     code only ever loads from it), walked under the TCSR SMEM hardware mutex (index 3, the
 *     one the DT gives the smem node), and released again;
 *   - the AOSS QMP mailbox is handed to qcom_qmp_probe(), which reads ram[0] and the geometry
 *     without writing a single word: no link/channel handshake, no RPMh vote;
 *   - the RPMh command DB (0x80860000 + 0x40000) is parsed for lcx.lvl / lmx.lvl and the TURBO
 *     level value 384 -- computed, never voted;
 *   - PAS_IS_SUPPORTED(1) is an SMC that only asks the secure world a yes/no question; the
 *     ADSP carveout (0x8BB00000) is neither mapped nor touched and the ADSP is never started;
 *   - the firmware is read through package/NativeUfs-dagu's partition reader and the FAT32
 *     volume (package/Audio/storage) and then only *parsed* (ELF32 program headers).
 *
 * D-019: only the "types.h" spellings (the fixed-width UINT/INT families, UINTN, BOOL, CHAR8,
 * VOID, BYTES); the two IOKit/XNU declarations that cannot avoid a foreign type are the
 * memory-descriptor mapping and the SMC interrupt mask, both marked below. All logging goes
 * through DebugUtil v2 with TAG_AUDIO
 * and the AUDIO_ADSP / AUDIO_AMP sub-tags. There is no static constructor: gSurvey is
 * zero-initialised BSS, the MDT image/buffer are plain BSS arrays, everything else is
 * constexpr, so this object has no __GLOBAL__sub_I_* and no __DATA,__mod_init_func entry
 * (scripts/dagu/dagu-audio.py asserts both).
 *
 * Threading: `dagu_audio_probe` starts exactly one background thread that runs the survey and
 * exits -- the boot path only pays for the thread start. `gSurveyBusy` serialises it against
 * the console's `audio.survey run`, which executes the same body on the USB thread. */
#include "types.h"
#include "DaguAudioProbe.h"
#include "../board/DaguAudioBoard.h"
#include "../ipc/QcomScm.h"
#include "../ipc/QcomSmem.h"
#include "../ipc/QcomSmp2p.h"
#include "../ipc/QcomQmp.h"
#include "../ipc/QcomMdt.h"
#include "../storage/DaguFatFs.h"
#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

/* XNU prototypes whose declared type is XNU's own (boolean_t): the SMC section masks
 * interrupts across the call exactly as package/Adreno650/zap/A650Zap.cpp does, so it needs
 * the same prototype. This is the one "extern C XNU signature" exception in this file. */
extern "C" boolean_t ml_set_interrupts_enabled(boolean_t);

/* package/NativeUfs-dagu/NativeUfs.cpp:1750 and :1790 spell these `int`; INT32 is the same
 * arm64 type and the linkage is C, so the declaration is the same ABI (D-019: no bare int).
 * Weak: a kernel built without the UFS carrier still links and the survey reports ufsSymbols
 * = FALSE instead of stealing the boot. */
extern "C" INT32 native_ufs_part_find(const CHAR8 *name, UINT32 *lun, UINT64 *first,
                                      UINT64 *blocks) __attribute__((weak_import));
extern "C" INT32 native_ufs_part_read(UINT32 lun, UINT64 lba, UINT32 blocks, VOID *dst)
    __attribute__((weak_import));

namespace {

/* ---- windows ------------------------------------------------------------------ */

constexpr UINT64 kTcsrWindow = 0x4000ull;   /* 0x1F40000 + 0x4000 (s0-facts.md 3.2) */
constexpr UINT32 kSmemHostApps = DAGU_SMEM_HOST_APPS; /* 0 */
constexpr UINT32 kSmemHostAdsp = DAGU_SMEM_HOST_ADSP; /* 2 */

/* TCSR mutex geometry: register = base + 0x1000 * index, bit 0 = owned. Index 3 is the
 * SMEM lock of the DT (hwlock id 3); we take it, read, and release it. */
constexpr UINT32 kMutexBit = 1u;
constexpr UINT32 kMutexTries = 200u;
constexpr UINT32 kMutexDelayUs = 20u;

/* SMC retry budget, mirroring A650Zap.cpp:89-101: INTERRUPTED resumes with x0 = 1 and x6;
 * V2_EBUSY (-12) backs off 30 ms up to 20 times. */
constexpr UINT32 kScmResumeMax = 64u;
constexpr UINT32 kScmBusyMax = 20u;
constexpr UINT32 kScmBusyDelayUs = 30000u;

/* RPMh command DB (drivers/soc/qcom/cmd-db.c): 28-byte header, then num_entries 20-byte
 * entries at header->offset: id[8], priority[2], addr. The resource data section follows the
 * entry table and is where the level values (TURBO = 384) live. */
constexpr UINT32 kCmdDbMagic = 0x0c4f4d5au;
constexpr UINT32 kCmdDbHeaderBytes = 28u;
constexpr UINT32 kCmdDbEntryBytes = 20u;
constexpr UINT32 kCmdDbMaxEntries = 1024u;
constexpr UINT32 kCmdDbTurboLevel = 384u;

/* image/adsp.mdt is 8220 B on this board (s0-facts.md 1.3); 32 KiB covers the headers plus a
 * much larger hash table without a runtime allocation. BSS, not stack. */
constexpr UINT32 kMdtBufferBytes = 0x8000u;
constexpr UINT32 kSegmentFilesMax = 0x30u;   /* adsp.b00 .. adsp.b2F is more than b00..b18 */
constexpr UINT32 kCrashReadBytes = DAGU_AUDIO_CRASH_TEXT;

struct Window {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

/* One physical window, uncached: the survey reads device registers and SMEM directly. */
BOOL mapWindow(Window *window, UINT64 base, UINT64 size)
{
    /* IOKit signature: IOPhysicalAddress / IOByteCount are iokit types, not project ones. */
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)size, kIODirectionNone);
    if (!memory) return false;
    window->map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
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
    return *(volatile UINT32 *)(base + offset);
}

/* ---- SMEM hardware mutex ------------------------------------------------------- */

/* Takes the TCSR mutex of `index`, polled with a bounded budget: Phase A must never hang on a
 * lock another processor forgot to release, so a failure is reported and the walk continues
 * (the ADSP may not even be running). */
BOOL mutexAcquire(volatile UINT8 *tcsr, UINT32 *waits)
{
    volatile UINT32 *reg = (volatile UINT32 *)(tcsr + DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX);
    for (UINT32 spin = 0; spin < kMutexTries; ++spin) {
        if ((*reg & kMutexBit) == 0u) {
            *reg = *reg | kMutexBit;
            __asm__ volatile("dsb sy" ::: "memory");
            if ((*reg & kMutexBit) != 0u) {
                *waits = spin;
                return true;
            }
        }
        IODelay(kMutexDelayUs);
    }
    return false;
}

VOID mutexRelease(volatile UINT8 *tcsr)
{
    volatile UINT32 *reg = (volatile UINT32 *)(tcsr + DAGU_TCSR_MUTEX_STRIDE * DAGU_TCSR_MUTEX_SMEM_INDEX);
    *reg = *reg & ~kMutexBit;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---- SMC ----------------------------------------------------------------------- */

struct ScmResult {
    INT64 status;
    UINT64 value;
    UINT32 resumes;
};

/* ARM SMCCC SIP call (qcom_scm-smc.c shape): x0 = function id, x1 = argument-type word,
 * x2.. = arguments; INTERRUPTED resumes with x0 = 1 and x6 = the previous x6; V2_EBUSY backs
 * off. Interrupts stay masked on this core across the call and its resumes. */
ScmResult scmCall(UINT64 function, UINT64 arginfo, UINT64 arg0)
{
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    ScmResult out = {-1000, 0u, 0u};
    UINT64 first = function;
    UINT64 x6_in = 0u;
    UINT32 resume = 0u;
    UINT32 busy = 0u;

    for (UINT32 guard = 0; guard < 100u; ++guard) {
        register UINT64 x0 asm("x0") = first;
        register UINT64 x1 asm("x1") = arginfo;
        register UINT64 x2 asm("x2") = arg0;
        register UINT64 x3 asm("x3") = 0u;
        register UINT64 x4 asm("x4") = 0u;
        register UINT64 x5 asm("x5") = 0u;
        register UINT64 x6 asm("x6") = x6_in;
        register UINT64 x7 asm("x7") = 0u;
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5),
                           "+r"(x6), "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
                           "x17", "memory");
        if (x0 == 1u) {
            if (++resume > kScmResumeMax) break;
            first = 1u;
            x6_in = x6;
            continue;
        }
        if (static_cast<INT64>(x0) == -12 && busy++ < kScmBusyMax) {
            first = function;
            x6_in = 0u;
            IODelay(kScmBusyDelayUs);
            continue;
        }
        out.status = static_cast<INT64>(x0);
        out.value = x1;
        out.resumes = resume;
        break;
    }
    ml_set_interrupts_enabled(was);
    return out;
}

/* ---- RPMh command DB ----------------------------------------------------------- */

/* 8-byte NUL-padded resource id comparison ("lcx.lvl"). */
BOOL idEquals(const volatile UINT8 *id, const CHAR8 *name)
{
    UINT32 index = 0u;
    for (; index < 8u && name[index] != 0; ++index) {
        if (id[index] != static_cast<UINT8>(name[index])) return false;
    }
    if (name[index] != 0) return false;      /* the name is longer than the id field */
    for (; index < 8u; ++index) {
        if (id[index] != 0u) return false;   /* trailing bytes must be the NUL padding */
    }
    return true;
}

/* Read-only parse of the command DB. lcx.lvl / lmx.lvl give the RPMh resource addresses the
 * TCS would write to; the TURBO level value 384 is looked up in the resource data section
 * behind the entry table. Nothing here writes an RSC register or casts a vote. */
VOID probeCmdDb(volatile UINT8 *db, UINT32 size, DaguAudioSurvey *survey)
{
    if (size < kCmdDbHeaderBytes) return;
    if (rd32(db, 4u) != kCmdDbMagic) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "cmd-db: no magic at 0x%llx (0x%x)\n",
                  (unsigned long long)DAGU_CMD_DB_PHYS, (unsigned)rd32(db, 4u));
        return;
    }
    const UINT32 entries = rd32(db, 12u);
    const UINT32 offset = rd32(db, 16u);
    const UINT32 length = rd32(db, 20u);
    if (entries == 0u || entries > kCmdDbMaxEntries || offset < kCmdDbHeaderBytes ||
        offset > size || length > size - offset || entries * kCmdDbEntryBytes > length) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP,
                 "cmd-db: bad geometry entries=%u offset=0x%x len=0x%x size=0x%x\n",
                 (unsigned)entries, (unsigned)offset, (unsigned)length, (unsigned)size);
        return;
    }
    survey->cmdDbOk = true;
    survey->cmdDbEntries = entries;

    for (UINT32 index = 0; index < entries; ++index) {
        volatile UINT8 *entry = db + offset + index * kCmdDbEntryBytes;
        if (idEquals(entry, "lcx.lvl")) {
            survey->lcxFound = true;
            survey->lcxAddr = rd32(entry, 16u);
        } else if (idEquals(entry, "lmx.lvl")) {
            survey->lmxFound = true;
            survey->lmxAddr = rd32(entry, 16u);
        }
    }

    /* The level values live in the data section after the entry table: a plain array of
     * 32-bit RPMh levels. Find 384 and remember its word index (the "TURBO index"), which is
     * what a Phase B vote would reference. Only arithmetic follows -- no write. */
    const UINT32 data = offset + entries * kCmdDbEntryBytes;
    const UINT32 dataBytes = (offset + length) > data ? (offset + length) - data : 0u;
    for (UINT32 word = 0; (word + 1u) * 4u <= dataBytes; ++word) {
        if (rd32(db, data + word * 4u) == kCmdDbTurboLevel) {
            survey->turboFound = true;
            survey->turboWord = word;
            break;
        }
    }
    survey->turboLevel = kCmdDbTurboLevel;
}

/* ---- firmware ------------------------------------------------------------------ */

struct FatContext {
    UINT32 lun;
};

INT32 fatReadBlocks(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    const FatContext *fat = static_cast<const FatContext *>(context);
    if (!native_ufs_part_read || !fat) return DaguFatIoError;
    return native_ufs_part_read(fat->lun, lba4k, count4k, dst) ? 0 : DaguFatIoError;
}

struct MdtContext {
    const UINT8 *data;
    UINT32 size;
};

INT32 mdtRead(void *context, UINT64 offset, void *to, BYTES length)
{
    const MdtContext *mdt = static_cast<const MdtContext *>(context);
    if (!mdt || !to) return QcomMdtReadError;
    if (offset > mdt->size) return QcomMdtReadError;
    if ((UINT64)length > (UINT64)mdt->size - offset) return QcomMdtReadError;
    memcpy(to, mdt->data + (UINT32)offset, length);
    return 0;
}

/* "image/adsp.bXY": the digits are the two hex nibbles of the segment index. */
VOID segmentPath(UINT32 index, CHAR8 *path)
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    const CHAR8 prefix[] = "image/adsp.b00";
    for (UINT32 i = 0; i < sizeof(prefix); ++i) path[i] = prefix[i];
    path[12] = kHex[(index >> 4) & 0xfu];
    path[13] = kHex[index & 0xfu];
}

/* One partition: mount it, find the index file, parse it and count the pieces next to it. */
BOOL firmwareOnPartition(const CHAR8 *name, DaguFatVolume *volume, DaguFatFile *file)
{
    UINT32 lun = 0u;
    UINT64 first = 0u;
    UINT64 blocks = 0u;
    if (!native_ufs_part_find(name, &lun, &first, &blocks) || blocks == 0u) return false;

    FatContext context = {lun};
    if (dagu_fat_mount(volume, fatReadBlocks, &context, first, blocks) != DaguFatOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "%s: not a mountable FAT volume (lun=%u first=%llu)\n",
                  name, (unsigned)lun, (unsigned long long)first);
        return false;
    }
    if (dagu_fat_find_path(volume, "image/adsp.mdt", file) != DaguFatOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "%s: image/adsp.mdt not found\n", name);
        return false;
    }
    return true;
}

/* Reads the .mdt, parses the ELF32 program headers and enumerates adsp.b00..bNN. Only reads:
 * the carveout is checked against the relocation span, never mapped. */
VOID probeFirmware(DaguAudioSurvey *survey)
{
    survey->ufsSymbols = (native_ufs_part_find != nullptr) && (native_ufs_part_read != nullptr);
    if (!survey->ufsSymbols) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "UFS partition reader not linked; firmware survey skipped\n");
        return;
    }

    static DaguFatVolume volume;
    static DaguFatFile file;
    static QcomMdtImage image;
    static UINT8 mdtBuffer[kMdtBufferBytes];

    /* modem_a is the A slot the boot loader uses; `modem` is the GPT name of the same region
     * on some flashes and modem_b is the fallback slot (s0-facts.md 1.1). */
    static const CHAR8 *const kPartitions[] = {"modem_a", "modem", "modem_b"};
    BOOL mounted = false;
    const CHAR8 *chosen = nullptr;
    for (UINT32 index = 0; index < 3u && !mounted; ++index) {
        if (firmwareOnPartition(kPartitions[index], &volume, &file)) {
            mounted = true;
            chosen = kPartitions[index];
        }
    }
    if (!mounted || !chosen) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "no FAT32 image/adsp.mdt on modem_a/modem/modem_b\n");
        return;
    }
    survey->fatMounted = true;
    for (UINT32 index = 0; chosen[index] != 0 && index + 1u < DAGU_AUDIO_PART_NAME; ++index) {
        survey->firmwarePart[index] = chosen[index];
    }

    survey->mdtFound = true;
    survey->mdtBytes = file.size;
    if (file.size == 0u || file.size > sizeof(mdtBuffer)) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt is %u bytes; not read (buffer %u)\n",
                 (unsigned)file.size, (unsigned)sizeof(mdtBuffer));
        return;
    }
    if (dagu_fat_read_file(&volume, &file, 0u, mdtBuffer, file.size) != DaguFatOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt read failed (%u bytes)\n", (unsigned)file.size);
        return;
    }

    MdtContext context = {mdtBuffer, file.size};
    survey->mdtRc = qcom_mdt_parse(&image, file.size, mdtRead, &context);
    if (survey->mdtRc != QcomMdtOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt parse failed rc=%d\n", (int)survey->mdtRc);
        return;
    }
    survey->mdtMinPaddr = image.min_paddr;
    survey->mdtRelocSpan = image.reloc_span;
    survey->mdtPieces = qcom_mdt_piece_count(&image);
    survey->carveoutOk = qcom_mdt_check_carveout(&image, DAGU_ADSP_CARVEOUT_PHYS,
                                                DAGU_ADSP_CARVEOUT_SIZE) == QcomMdtOk;

    /* The pieces are separate FAT files (adsp.b00..adsp.b18 on this board): count them and
     * add up their sizes so the Phase B loader knows exactly what it must read. */
    for (UINT32 index = 0; index < kSegmentFilesMax; ++index) {
        CHAR8 path[20];
        DaguFatFile segment;
        segmentPath(index, path);
        if (dagu_fat_find_path(&volume, path, &segment) == DaguFatOk) {
            survey->segmentFiles++;
            survey->segmentBytes += segment.size;
        }
    }
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
              "adsp.mdt %u B: pieces=%u min=0x%llx span=0x%llx carveout=%u "
              "segments=%u/0x%llx\n",
              (unsigned)file.size, (unsigned)survey->mdtPieces,
              (unsigned long long)survey->mdtMinPaddr,
              (unsigned long long)survey->mdtRelocSpan, survey->carveoutOk ? 1u : 0u,
              (unsigned)survey->segmentFiles,
              (unsigned long long)survey->segmentBytes);
}

/* ---- ADSP survey ---------------------------------------------------------------- */

VOID probePas(DaguAudioSurvey *survey)
{
    const UINT32 fn = QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED);
    /* One value argument (the PAS id): QCOM_SCM_ARGS(1). */
    const UINT32 arginfo = QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u);
    const ScmResult result = scmCall(fn, arginfo, DAGU_ADSP_PAS_ID);
    survey->pasCalled = true;
    survey->pasStatus = result.status;
    survey->pasSupported = result.value;
    survey->pasResumes = result.resumes;
    if (result.status != 0) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "PAS_IS_SUPPORTED(1) rc=%lld supported=0x%llx resumes=%u\n",
                 (long long)result.status, (unsigned long long)result.value,
                 (unsigned)result.resumes);
    }
}

VOID probeQmp(DaguAudioSurvey *survey)
{
    Window window = {nullptr, nullptr};
    if (!mapWindow(&window, DAGU_AOSS_QMP_PHYS, DAGU_AOSS_QMP_SIZE)) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "AOSS QMP window 0x%llx map failed\n",
                 (unsigned long long)DAGU_AOSS_QMP_PHYS);
        return;
    }
    QcomQmpProbe probe = {};
    /* Read-only: qcom_qmp_probe() loads ram[0] and the descriptor, never stores. */
    survey->qmpRc = qcom_qmp_probe((const volatile UINT32 *)window.va, DAGU_AOSS_QMP_SIZE, &probe);
    survey->qmpMagic = probe.magic;
    survey->qmpVersion = probe.version;
    survey->qmpLinkUp = probe.link_up;
    survey->qmpChannelUp = probe.channel_up;
    survey->qmpOpen = probe.open ? 1u : 0u;
    if (survey->qmpRc != 0) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "QMP descriptor not usable rc=%d magic=0x%x\n",
                  (int)survey->qmpRc, (unsigned)probe.magic);
    }
    unmapWindow(&window);
}

/* The SMEM half: partition, items, SMP2P inbound bits and the crash reason. Runs under the
 * TCSR SMEM mutex; a mutex that cannot be taken downgrades to a best-effort read (reported). */
VOID probeSmem(DaguAudioSurvey *survey)
{
    Window smemWindow = {nullptr, nullptr};
    if (!mapWindow(&smemWindow, DAGU_SMEM_PHYS, DAGU_SMEM_SIZE)) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "SMEM window 0x%llx+0x%llx map failed\n",
                 (unsigned long long)DAGU_SMEM_PHYS, (unsigned long long)DAGU_SMEM_SIZE);
        return;
    }
    survey->smemMapped = true;

    Window tcsrWindow = {nullptr, nullptr};
    BOOL locked = false;
    if (mapWindow(&tcsrWindow, DAGU_TCSR_MUTEX_BASE, kTcsrWindow)) {
        locked = mutexAcquire(tcsrWindow.va, &survey->mutexWaits);
        survey->mutexTaken = locked;
    }
    if (!locked) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "SMEM mutex %u not acquired after %u spins\n",
                 (unsigned)DAGU_TCSR_MUTEX_SMEM_INDEX, (unsigned)kMutexTries);
    }

    QcomSmem view = {(volatile UINT8 *)smemWindow.va, (UINT32)DAGU_SMEM_SIZE};
    QcomSmemPartition partition = {};
    survey->partitionRc = qcom_smem_partition(&view, (UINT16)kSmemHostApps,
                                              (UINT16)kSmemHostAdsp, &partition);
    if (survey->partitionRc == QcomSmemOk) {
        survey->partitionSize = partition.size;
        static const UINT16 kItems[DAGU_AUDIO_SURVEY_ITEMS] = {
            (UINT16)DAGU_SMEM_ITEM_ADSP_CRASH, (UINT16)DAGU_SMP2P_ITEM_OUT,
            (UINT16)DAGU_SMP2P_ITEM_IN,        (UINT16)DAGU_GLINK_ITEM_DESC,
            (UINT16)DAGU_GLINK_ITEM_TX,        (UINT16)DAGU_GLINK_ITEM_RX,
        };
        UINT32 smp2pOffset = 0u;
        UINT32 smp2pSize = 0u;
        for (UINT32 index = 0; index < DAGU_AUDIO_SURVEY_ITEMS; ++index) {
            DaguAudioSmemItem *slot = &survey->item[index];
            UINT32 offset = 0u;
            UINT32 size = 0u;
            slot->item = kItems[index];
            if (qcom_smem_find(&view, &partition, kItems[index], &offset, &size) != QcomSmemOk) {
                continue;
            }
            slot->present = true;
            slot->offset = offset;
            slot->size = size;
            if (kItems[index] == (UINT16)DAGU_SMP2P_ITEM_IN) {
                smp2pOffset = offset;
                smp2pSize = size;
            }
            if (kItems[index] == (UINT16)DAGU_SMEM_ITEM_ADSP_CRASH) {
                survey->crashPresent = true;
                survey->crashSize = size;
                const UINT32 bytes = size < kCrashReadBytes ? size : kCrashReadBytes;
                for (UINT32 byte = 0; byte < bytes; ++byte) {
                    const UINT8 value = view.base[offset + byte];
                    /* Printable ASCII only: a crash reason from an unknown build must not put
                     * control bytes into the console. */
                    survey->crashText[byte] =
                        (value >= 0x20u && value <= 0x7eu) ? (CHAR8)value : '.';
                }
                survey->crashText[bytes] = 0;
            }
        }

        if (smp2pOffset != 0u && smp2pSize >= QCOM_SMP2P_ITEM_BYTES) {
            QcomSmp2p smp2p = {};
            smp2p.in = (volatile UINT32 *)(view.base + smp2pOffset);
            smp2p.local_pid = (UINT16)kSmemHostApps;
            smp2p.remote_pid = (UINT16)kSmemHostAdsp;
            survey->smp2pRc = qcom_smp2p_check_in(smp2p.in, smp2p.local_pid, smp2p.remote_pid);
            if (survey->smp2pRc == QcomSmp2pOk) {
                UINT32 bits = 0u;
                if (qcom_smp2p_in_bits(&smp2p, DAGU_SMP2P_ENTRY_IN, 0xffffffffu, &bits) ==
                    QcomSmp2pOk) {
                    survey->smp2pBits = bits;
                }
            }
        }
    } else {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "SMEM APPS<->ADSP partition rc=%d\n",
                  (int)survey->partitionRc);
    }

    if (locked) mutexRelease(tcsrWindow.va);
    unmapWindow(&tcsrWindow);
    unmapWindow(&smemWindow);
}

VOID probeCmdDbWindow(DaguAudioSurvey *survey)
{
    Window window = {nullptr, nullptr};
    if (!mapWindow(&window, DAGU_CMD_DB_PHYS, DAGU_CMD_DB_SIZE)) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "cmd-db window 0x%llx map failed\n",
                 (unsigned long long)DAGU_CMD_DB_PHYS);
        return;
    }
    probeCmdDb(window.va, DAGU_CMD_DB_SIZE, survey);
    unmapWindow(&window);
}

VOID surveyAdsp(DaguAudioSurvey *survey)
{
    probeSmem(survey);
    probePas(survey);
    probeQmp(survey);
    probeCmdDbWindow(survey);
    probeFirmware(survey);
}

/* ---- survey plumbing ------------------------------------------------------------ */

/* One survey at a time: the boot thread and the console's `audio.survey run` share the same
 * buffers (the MDT image and the parsed volume are static to keep 20+ KiB off the stack). */
volatile UINT32 gSurveyBusy = 0u;
volatile UINT32 gProbeStarted = 0u;
UINT32 gRequestedMask = 0u;
DaguAudioSurvey gSurvey;

VOID resetSurvey(UINT32 mask)
{
    /* Same object, same address: only the volatile half is cleared, so a reader that holds
     * the pointer never chases a freed survey. */
    DaguAudioSurvey *survey = &gSurvey;
    const DaguAudioAmpSurvey amp = survey->amp;
    memset(survey, 0, sizeof(*survey));
    /* The amplifier identities are board constants: keep them, the run refills the state. */
    survey->amp = amp;
    survey->mask = mask;
}

VOID logSummary(const DaguAudioSurvey *survey)
{
    const DaguAudioAmpSurvey *amp = &survey->amp;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
             "survey mask=0x%x smem=%u part=%d/%u pas=%lld/0x%llx smp2p=0x%x crash=%u "
             "qmp=%d/0x%x cmd-db=%u/%u fw=%s/%u seg=%u/0x%llx amp=0x%x\n",
             (unsigned)survey->mask, survey->smemMapped ? 1u : 0u, (int)survey->partitionRc,
             (unsigned)survey->partitionSize, (long long)survey->pasStatus,
             (unsigned long long)survey->pasSupported, (unsigned)survey->smp2pBits,
             survey->crashPresent ? 1u : 0u, (int)survey->qmpRc,
             (unsigned)survey->qmpMagic, survey->cmdDbOk ? 1u : 0u,
             (unsigned)survey->cmdDbEntries, survey->firmwarePart,
             survey->mdtFound ? 1u : 0u, (unsigned)survey->segmentFiles,
             (unsigned long long)survey->segmentBytes, (unsigned)amp->present_mask);
    if (survey->mdtFound) {
        LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
                 "adsp.mdt %u B pieces=%u min=0x%llx span=0x%llx carveout=%u%s\n",
                 (unsigned)survey->mdtBytes, (unsigned)survey->mdtPieces,
                 (unsigned long long)survey->mdtMinPaddr,
                 (unsigned long long)survey->mdtRelocSpan, survey->carveoutOk ? 1u : 0u,
                 survey->crashPresent ? " (crash reason logged)" : "");
    }
    if (survey->crashPresent) {
        LOG_INFO(TAG_AUDIO, AUDIO_ADSP, "adsp crash reason: \"%s\" (%u B)\n", survey->crashText,
                 (unsigned)survey->crashSize);
    }
}

BOOL runSurvey(UINT32 mask)
{
    if (__atomic_exchange_n(&gSurveyBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return false;
    resetSurvey(mask);
    if ((mask & DAGU_AUDIO_MASK_ADSP_SURVEY) != 0u) {
        surveyAdsp(&gSurvey);
    }
    if ((mask & DAGU_AUDIO_MASK_AMP_PROBE) != 0u) {
        /* Reset is active-high on this board (s0-facts.md 2.2): pulse it, then identify. */
        dagu_audio_amp_probe_run(TRUE, &gSurvey.amp);
    }
    gSurvey.ran = true;
    logSummary(&gSurvey);
    __atomic_store_n(&gSurveyBusy, 0u, __ATOMIC_RELEASE);
    return true;
}

VOID surveyThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)waitResult;
    const UINT32 mask = (UINT32)(UINTPTR)arg;
    /* One shot: the survey is a snapshot, and the thread exits so the boot pays nothing for it
     * being alive. A second look is an explicit `audio.survey run`. */
    (VOID)runSurvey(mask);
}

/* Opens the module's default log mask without dropping any bit an earlier module set. */
VOID openLogMask(VOID)
{
    const UINT64 ownSubs = DEBUGUTIL_SUB_BIT(AUDIO_ADSP) | DEBUGUTIL_SUB_BIT(AUDIO_AMP);
    constexpr UINT32 levels = MASK_I | MASK_W | MASK_E;
    for (UINT32 level = LVL_V; level < LVL_COUNT; ++level) {
        if ((levels & (1u << level)) == 0u) continue;
        const LevelIdx index = static_cast<LevelIdx>(level);
        DebugUtil::SetMask(TAG_AUDIO, index, DebugUtil::GetMask(TAG_AUDIO, index) | ownSubs);
    }
    DebugUtil::ApplyBootArgs(TAG_AUDIO, MASK_ALL);
}

}  // namespace

extern "C" VOID dagu_audio_probe(VOID)
{
    /* TAG_AUDIO may already carry the HAL/DMIC bits of a later phase: OR this phase's two
     * sub-bits in, then let `dagu-log-audio-*` win. */
    openLogMask();

    /* `dagu-audio=<mask>`: 1 ADSP survey, 2 amplifier probe, 3 = both (DaguAudioBoard.h).
     * Absent or zero means audio is not part of this boot; the archive is force-loaded by the
     * board, so this is the only thing that keeps it inert. */
    UINT32 mask = 0u;
    if (!PE_parse_boot_argn("dagu-audio", &mask, sizeof(mask))) return;
    if (mask == 0u) return;
    gRequestedMask = mask;

    /* Claim the entry point before anything observable: a second call (another glue path, a
     * re-parse) must not start a second thread, and a failed start releases the claim. */
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(surveyThread, (VOID *)(UINTPTR)mask, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gProbeStarted, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "kernel_thread_start failed rc=%d\n", (INT32)created);
        return;
    }
    thread_deallocate(worker);
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "survey thread started mask=0x%x\n", (unsigned)mask);
}

extern "C" VOID dagu_audio_run_survey(VOID)
{
    openLogMask();
    /* The console may ask at any time, including on a boot without `dagu-audio=`: then both
     * read-only halves are what it gets. */
    const UINT32 mask = gRequestedMask != 0u
                            ? gRequestedMask
                            : (DAGU_AUDIO_MASK_ADSP_SURVEY | DAGU_AUDIO_MASK_AMP_PROBE);
    if (!runSurvey(mask)) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "survey already running; request ignored\n");
    }
}

extern "C" const DaguAudioSurvey *dagu_audio_last_survey(VOID) { return &gSurvey; }
