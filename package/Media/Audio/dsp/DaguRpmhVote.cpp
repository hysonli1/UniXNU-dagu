/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Implemented in DaguRpmhVote.h (why the database has this shape, how the shared RPMh module
 * owns DRV-2's Active TCS slots, and which stream-match slots must never be written). This file
 * is the code:
 *
 *   dagu_audio_cmddb_parse()        pure, no IOKit; each entry's address and ARC level table
 *                                   come from dagu_qcom::ParseCmdDbEntry
 *   dagu_audio_cmddb_level_index()  the RPMh index of a level (dagu_qcom::LookupLevelIndex)
 *   dagu_audio_cmddb_survey()       the same parse over the shared cmd-db image
 *                                   (dagu_qcom::CmdDbImage: one mapping, no per-call map/unmap)
 *   dagu_audio_rpmh_vote_adsp()     the ADSP's two proxy corners through the shared RPMh
 *                                   aggregator -- no private TCS, no private slot
 *   dagu_audio_smmu_bypass_adsp()   stream 0x1801 into the shared bypass bank
 *
 * Logging is DebugUtil v2 only (TAG_AUDIO / AUDIO_ADSP); all file-scope objects are POD and
 * zero-initialised, so this unit has no static constructor. */
#include "types.h"
#include "DaguRpmhVote.h"
/* The shared RPMh layer: the AOP database parser, the leased Active TCS slots of APPS RSC DRV-2
 * and the per-client ARC level aggregation. UsbDagu, Media/Audio and Media/Video all vote
 * through this one module; the include resolves as "qcom/DaguRpmh.h" in both builds because
 * scripts/dagu/dagu-media-audio.py and tests/run-host-tests.sh both put package/common on -I. */
#include "qcom/DaguRpmh.h"
#include "../board/DaguAudioBoard.h"

#include <string.h>

#if defined(DAGU_AUDIO_KERNEL)
#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#endif

/* ============================================================================================
 * Pure half: the AOP command database
 * ============================================================================================ */

static UINT16 daguLe16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static UINT32 daguLe32(const UINT8 *p)
{
    return (UINT32)daguLe16(p) | ((UINT32)daguLe16(p + 2) << 16);
}

/* at + length must lie inside size, without wrapping. */
static BOOL daguFits(UINTN at, UINTN length, UINTN size)
{
    return (at <= size) && (length <= size - at);
}

/* An entry id is 8 bytes, NUL padded: equal to `name` when every byte matches up to the name's
 * NUL and the rest of the field is NUL. ("lcx.lvl" is 7 bytes, so byte 7 must be 0.) */
static BOOL daguIdEquals(const UINT8 *id, const CHAR8 *name)
{
    UINTN i = 0u;
    for (; i < DAGU_AUDIO_CMDDB_NAME && name[i] != 0; ++i) {
        if (id[i] != (UINT8)name[i]) return false;
    }
    if (name[i] != 0) return false; /* longer than the field */
    for (; i < DAGU_AUDIO_CMDDB_NAME; ++i) {
        if (id[i] != 0u) return false;
    }
    return true;
}

/* One entry into *res. The database geometry, the entry field offsets, the zero-padded level
 * table and the "an address of 0 is not a resource" rule now live in the shared parser
 * (dagu_qcom::ParseCmdDbEntry, package/common/qcom/DaguRpmh.cpp), so Audio, UsbDagu and Video
 * cannot drift apart on what the AOP published.
 *
 * What stays local is the survey bookkeeping this contract has always reported -- the slave that
 * carried the entry, the two priorities, and the absolute offset of the aux table in the image --
 * because a console prints exactly those when a table looks wrong. */
static INT32 daguFillResource(const UINT8 *db, UINTN bytes, const CHAR8 *name, UINT32 slaveId,
                              UINTN data, const UINT8 *entry, DaguAudioCmdDbResource *res)
{
    dagu_qcom::RpmhResource parsed;
    const INT32 shared = dagu_qcom::ParseCmdDbEntry(db, bytes, name, &parsed);
    if (shared != dagu_qcom::kRpmhOk) {
        /* The walk below matched this entry by name, so it exists; the only failure the shared
         * parser can still report here is the entry's own data (a null address, or an aux range
         * that leaves the image), which is the code this contract has always used for that. */
        return DaguAudioCmdDbCorrupt;
    }

    res->address = parsed.addr;
    res->slave = slaveId;
    res->priority0 = daguLe32(entry + 8u);
    res->priority1 = daguLe32(entry + 12u);
    res->auxOffset = (UINT32)(data + (UINTN)daguLe16(entry + 22u));
    res->auxBytes = (UINT32)daguLe16(entry + 20u);
    res->levelCount = parsed.level_count;
    for (UINT32 i = 0; i < DAGU_AUDIO_MAX_LEVELS; ++i) {
        res->levels[i] = (i < parsed.level_count) ? parsed.levels[i] : 0u;
    }
    return DaguAudioCmdDbOk;
}

INT32 dagu_audio_cmddb_level_index(const DaguAudioCmdDbResource *resource, UINT32 level,
                                   UINT32 *index)
{
    if (!resource || !index) return DaguAudioCmdDbArgument;
    if (resource->levelCount == 0u) return DaguAudioCmdDbNoLevels;

    /* The rule itself is dagu_qcom::LookupLevelIndex. The one thing this wrapper keeps is the
     * historic, published answer for a request above the whole table: the highest index instead
     * of a refusal. That clamp is why DaguAudioCmdDbInfo carries turboExact -- the index is
     * legal, the level there may not be the corner that was asked for. */
    dagu_qcom::RpmhResource parsed = {};
    parsed.valid = TRUE;
    parsed.level_count = resource->levelCount;
    for (UINT32 i = 0; i < DAGU_AUDIO_MAX_LEVELS; ++i) parsed.levels[i] = resource->levels[i];

    UINT32 found = 0u;
    const INT32 shared = dagu_qcom::LookupLevelIndex(parsed, level, &found, nullptr);
    if (shared == dagu_qcom::kRpmhOk) {
        *index = found;
        return DaguAudioCmdDbOk;
    }
    if (shared == dagu_qcom::kRpmhLevelUnsupported) {
        *index = resource->levelCount - 1u; /* above the whole table: the highest corner */
        return DaguAudioCmdDbOk;
    }
    if (shared == dagu_qcom::kRpmhNoLevels) return DaguAudioCmdDbNoLevels;
    return DaguAudioCmdDbArgument;
}

INT32 dagu_audio_cmddb_parse(const UINT8 *db, UINTN bytes, DaguAudioCmdDbInfo *out)
{
    if (!db || !out) return DaguAudioCmdDbArgument;
    memset(out, 0, sizeof(*out));
    out->turboLevel = DAGU_AUDIO_TURBO_LEVEL;

    if (bytes < (UINTN)DAGU_AUDIO_CMDDB_HEADER || daguLe32(db + 4u) != DAGU_AUDIO_CMDDB_MAGIC) {
        out->rc = DaguAudioCmdDbNoMagic;
        return out->rc;
    }
    out->headerOk = true;
    out->version = daguLe32(db);
    out->magic = daguLe32(db + 4u);
    out->checksum = daguLe32(db + DAGU_AUDIO_CMDDB_CHECKSUM);

    for (UINT32 s = 0; s < DAGU_AUDIO_CMDDB_SLAVES; ++s) {
        const UINT8 *slave = db + 8u + (UINTN)DAGU_AUDIO_CMDDB_SLAVE_BYTES * s;
        const UINT32 slaveId = daguLe16(slave);
        if (slaveId == 0u) break; /* a zero id ends the slave list */
        out->slavesSeen++;

        const UINTN heads = (UINTN)DAGU_AUDIO_CMDDB_HEADER + daguLe16(slave + 2u);
        const UINTN data = (UINTN)DAGU_AUDIO_CMDDB_HEADER + daguLe16(slave + 4u);
        const UINTN count = daguLe16(slave + 6u);
        if (!daguFits(heads, count * (UINTN)DAGU_AUDIO_CMDDB_ENTRY, bytes)) {
            out->rc = DaguAudioCmdDbCorrupt;
            return out->rc;
        }

        for (UINTN e = 0; e < count; ++e) {
            const UINT8 *entry = db + heads + (UINTN)DAGU_AUDIO_CMDDB_ENTRY * e;
            INT32 rc;
            out->entriesSeen++;
            if (daguIdEquals(entry, "lcx.lvl")) {
                rc = daguFillResource(db, bytes, "lcx.lvl", slaveId, data, entry,
                                      &out->lcx);
                if (rc != DaguAudioCmdDbOk) {
                    out->rc = rc;
                    return rc;
                }
                out->lcxFound = true;
            } else if (daguIdEquals(entry, "lmx.lvl")) {
                rc = daguFillResource(db, bytes, "lmx.lvl", slaveId, data, entry,
                                      &out->lmx);
                if (rc != DaguAudioCmdDbOk) {
                    out->rc = rc;
                    return rc;
                }
                out->lmxFound = true;
            }
        }
    }

    if (out->lcxFound && dagu_audio_cmddb_level_index(&out->lcx, DAGU_AUDIO_TURBO_LEVEL,
                                                      &out->turboLcxIndex) == DaguAudioCmdDbOk) {
        out->turboLcx = true;
        out->turboLcxLevel = out->lcx.levels[out->turboLcxIndex];
    }
    if (out->lmxFound && dagu_audio_cmddb_level_index(&out->lmx, DAGU_AUDIO_TURBO_LEVEL,
                                                      &out->turboLmxIndex) == DaguAudioCmdDbOk) {
        out->turboLmx = true;
        out->turboLmxLevel = out->lmx.levels[out->turboLmxIndex];
    }
    out->turboExact = out->turboLcx && out->turboLmx &&
                      out->turboLcxLevel == DAGU_AUDIO_TURBO_LEVEL &&
                      out->turboLmxLevel == DAGU_AUDIO_TURBO_LEVEL;
    out->ready = out->lcxFound && out->lmxFound && out->turboLcx && out->turboLmx;
    out->rc = DaguAudioCmdDbOk;
    return out->rc;
}

/* ============================================================================================
 * Hardware half
 * ============================================================================================ */
#if defined(DAGU_AUDIO_KERNEL)

namespace {

/* -------------------------------------------------------------------------------------------
 * One uncached physical window. The two pointers are POD, so the file-scope instances below are
 * zero-initialised and contribute no static constructor.
 * ----------------------------------------------------------------------------------------- */
struct DaguAudioWindow {
    IOMemoryMap *map;
    volatile UINT8 *va;
};

BOOL mapWindow(DaguAudioWindow *window, UINT64 base, UINT64 bytes, IOOptionBits options)
{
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

VOID unmapWindow(DaguAudioWindow *window)
{
    if (window->map) window->map->release();
    window->map = nullptr;
    window->va = nullptr;
}

UINT32 windowRd32(volatile UINT8 *base, UINT32 offset)
{
    return *reinterpret_cast<volatile UINT32 *>(base + offset);
}

VOID windowWr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *reinterpret_cast<volatile UINT32 *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* -------------------------------------------------------------------------------------------
 * apps-SMMU register map (arm-smmu-v2): IDR0/IDR1 give the stream-match count and the context
 * bank geometry, SMRs live at 0x800, S2CRs at 0xC00, CBAR at 0x1000, CBA2R at 0x1800 and each
 * context bank's SCTLR at (pages + bank) * 4096.
 * ----------------------------------------------------------------------------------------- */
/* The firmware's apps SMMU, the same window the USB bring-up maps
 * (package/UsbDagu/DaguUsbHw.h:49-50, reserved-memory apps_smmu@15000000). */
constexpr UINT64 kAppsSmmuBase = 0x15000000ull;
constexpr UINT64 kAppsSmmuBytes = 0x00100000ull;
constexpr UINT32 kSmmuIdr0 = 0x20u;
constexpr UINT32 kSmmuIdr1 = 0x24u;
constexpr UINT32 kSmmuSmr = 0x800u;
constexpr UINT32 kSmmuS2cr = 0xC00u;
constexpr UINT32 kSmmuCbar = 0x1000u;
constexpr UINT32 kSmmuCba2r = 0x1800u;
constexpr UINT32 kSmmuSmrEnable = 0x80000000u;
constexpr UINT32 kSmmuCbarS1TransS2Bypass = 0x10000u;
constexpr UINT32 kSmmuMaxStreams = 128u;
constexpr UINT32 kSmmuSidBits = 0x7FFFu;
constexpr UINT32 kSmmuCbNumber = 0xFFu;
constexpr UINT32 kSmmuS2crTypeShift = 16u;
constexpr UINT32 kSmmuS2crTypeMask = 0x3u;
/* Slot numbers this console must never write even when its SID test would allow it: UFS (2, 3)
 * and display (4) carry masks that make the SID comparison unreliable in a partial boot. */
constexpr UINT32 kSmmuReservedSlot0 = 2u;
constexpr UINT32 kSmmuReservedSlot1 = 4u;

/* Streams that belong to another device on this board. Losing the UFS group loses the boot
 * device, the QUP group loses touch, the MDP group loses the panel. 0x05a3 is the QUP wrapper
 * stream the touch/backlight path owns. */
constexpr UINT16 kSmmuProtectedSids[] = {
    0x0060u, 0x00E0u, 0x04E0u,                          /* UFS */
    0x00C0u, 0x04A0u,                                   /* SDC1 */
    0x0043u, 0x0056u, 0x0076u, 0x05A3u, 0x05B6u,        /* QUP / touch */
    0x0800u, 0x0820u, 0x0821u, 0x0822u, 0x0C20u, 0x0C21u, 0x0C22u, /* MDP / display */
};

BOOL smmuSlotReserved(UINT32 slot)
{
    return slot >= kSmmuReservedSlot0 && slot <= kSmmuReservedSlot1;
}

/* true when this stream-match slot names a stream of the protected set (the SMR's mask bits are
 * the don't-care bits, so the comparison has to ignore them too). */
BOOL smmuProtectedStream(UINT32 smr)
{
    const UINT32 mask = (smr >> 16u) & kSmmuSidBits;
    for (UINT32 p = 0; p < ARRAY_SIZE(kSmmuProtectedSids); ++p) {
        if (((smr ^ (UINT32)kSmmuProtectedSids[p]) & kSmmuSidBits & ~mask) == 0u) return true;
    }
    return false;
}

/* Leaves the shared bypass bank in bypass state (SCTLR = 0, CBAR.S1_TRANS_S2_BYPASS, CBA2R.VA64
 * = 1) and reports whether it already was. A bank that is translating is never rewritten. */
INT32 smmuReadyBypassBank(volatile UINT8 *smmu, UINT32 pages, UINT32 bank, BOOL *already)
{
    const UINT32 cb = (pages + bank) * 4096u;
    const UINT32 sctlr = windowRd32(smmu, cb);
    const UINT32 cbar = windowRd32(smmu, kSmmuCbar + 4u * bank);
    const UINT32 cba2r = windowRd32(smmu, kSmmuCba2r + 4u * bank);

    *already = (sctlr == 0u) && (cbar == kSmmuCbarS1TransS2Bypass) && (cba2r & 1u) != 0u;
    if (*already) return DaguAudioSmmuOk;
    if ((sctlr & 1u) != 0u) return DaguAudioSmmuBusyBank; /* someone is translating here */

    windowWr32(smmu, cb, 0u);
    windowWr32(smmu, kSmmuCba2r + 4u * bank, 1u);
    windowWr32(smmu, kSmmuCbar + 4u * bank, kSmmuCbarS1TransS2Bypass);
    if (windowRd32(smmu, cb) != 0u ||
        windowRd32(smmu, kSmmuCba2r + 4u * bank) != 1u ||
        windowRd32(smmu, kSmmuCbar + 4u * bank) != kSmmuCbarS1TransS2Bypass) {
        return DaguAudioSmmuReadback;
    }
    return DaguAudioSmmuOk;
}

} /* namespace */

INT32 dagu_audio_cmddb_survey(DaguAudioCmdDbInfo *out)
{
    if (!out) return DaguAudioCmdDbArgument;

    /* The database is not this driver's window any more. package/qcom/rpmh maps
     * reserved-memory@80860000 once (best effort, on the first caller) and hands the bytes out, so
     * this survey -- and the rail vote that follows it -- read the same image, and a console command
     * run twice does not map, parse and unmap a private copy each time. What stays local is the
     * parse: its report (version, checksum, slave id, the two priorities, the absolute aux offset)
     * is the console's, not the shared module's.
     */
    const UINT8 *db = nullptr;
    UINTN bytes = 0u;
    const INT32 windowRc = dagu_qcom::CmdDbImage(&db, &bytes);
    if (windowRc != dagu_qcom::kRpmhOk || db == nullptr || bytes == 0u) {
        memset(out, 0, sizeof(*out));
        out->rc = -12; /* no window: not a parse result at all */
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "cmd-db window unavailable (rc=%d), no survey\n",
                 (int)windowRc);
        return out->rc;
    }
    /* The database is ordinary reserved RAM, not a register block, and the shared module hands it
     * out as a plain byte image: the parser has no MMIO side effects to preserve. */
    const INT32 rc = dagu_audio_cmddb_parse(db, bytes, out);

    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
              "cmd-db rc=%d ver=%u slaves=%u entries=%u lcx=%u/0x%x lmx=%u/0x%x turbo=%u/%u\n",
              (int)rc, (unsigned)out->version, (unsigned)out->slavesSeen,
              (unsigned)out->entriesSeen, out->lcxFound ? 1u : 0u, (unsigned)out->lcx.address,
              out->lmxFound ? 1u : 0u, (unsigned)out->lmx.address,
              (unsigned)out->turboLcxIndex, (unsigned)out->turboLmxIndex);
    return rc;
}

INT32 dagu_audio_rpmh_vote_adsp(const DaguAudioCmdDbInfo *db, BOOL enable)
{
    if (!db || !db->lcxFound || !db->lmxFound) return DaguAudioCmdDbArgument;

    if (!enable) {
        /* Dropping the corners is the aggregator's job as well: ClearClientVotes lowers this
         * client's request to 0 and leaves any other client's vote on the same rail standing,
         * which a raw "write index 0 to lcx.lvl" (what v150 did on its private slot) cannot
         * promise. */
        const INT32 released = dagu_qcom::ClearClientVotes(dagu_qcom::RpmhClient::kAudio);
        if (released == dagu_qcom::kRpmhOk) {
            LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "rpmh: lcx.lvl/lmx.lvl released\n");
        } else {
            LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "rpmh release lcx/lmx rc=%d\n", (int)released);
        }
        return released;
    }

    if (!db->turboLcx || !db->turboLmx) return DaguAudioCmdDbNoLevels;

    /* One batch, one Active TCS transaction, both rails. The level asked for is the corner the
     * survey found at each rail's TURBO index: 384 (DAGU_AUDIO_TURBO_LEVEL) on this board's real
     * tables, which is what turboExact reports. A table whose
     * top corner sits below 384 still votes that top corner rather than being refused, because
     * that is the word v150 put on the wire -- and votable is exactly what `ready` promised. */
    dagu_qcom::RpmhArcVote votes[2];
    votes[0].name = "lcx.lvl";
    votes[0].vlvl = db->turboLcxLevel;
    votes[1].name = "lmx.lvl";
    votes[1].vlvl = db->turboLmxLevel;

    /* The slot is not this driver's to name any more: the shared module leases one of DRV-2's
     * two Active TCS under its lock, keeps every client's request per rail, and writes
     * max(all clients) only when the hardware does not already hold it. */
    const INT32 rc = dagu_qcom::VoteArcBatch(dagu_qcom::RpmhClient::kAudio, votes, 2u);
    if (rc == dagu_qcom::kRpmhOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
                  "rpmh: lcx.lvl@0x%x=%u lmx.lvl@0x%x=%u exact=%u\n",
                  (unsigned)db->lcx.address, (unsigned)db->turboLcxLevel,
                  (unsigned)db->lmx.address, (unsigned)db->turboLmxLevel,
                  db->turboExact ? 1u : 0u);
    } else {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "rpmh vote lcx=%u lmx=%u rc=%d\n",
                 (unsigned)db->turboLcxLevel, (unsigned)db->turboLmxLevel, (int)rc);
    }
    return rc;
}

INT32 dagu_audio_smmu_bypass_adsp(DaguAudioSmmuInfo *out)
{
    DaguAudioSmmuInfo info = {};
    info.sid = DAGU_ADSP_SMMU_SID;
    info.sidMask = DAGU_ADSP_SMMU_SID_MASK;
    info.slot = 0xFFFFFFFFu;

    DaguAudioWindow window = {};
    if (!mapWindow(&window, kAppsSmmuBase, kAppsSmmuBytes,
                   kIOMapAnywhere | kIOMapInhibitCache)) {
        info.rc = DaguAudioSmmuNoWindow;
        if (out) *out = info;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "apps_smmu window 0x%llx map failed\n",
                 (unsigned long long)kAppsSmmuBase);
        return info.rc;
    }
    info.mapped = true;
    volatile UINT8 *smmu = window.va;

    const UINT32 idr0 = windowRd32(smmu, kSmmuIdr0);
    const UINT32 idr1 = windowRd32(smmu, kSmmuIdr1);
    info.streams = idr0 & 0xFFu;
    info.banks = idr1 & 0xFFu;
    info.pages = 1u << (((idr1 >> 28u) & 7u) + 1u);
    if (info.streams > kSmmuMaxStreams) info.streams = kSmmuMaxStreams;

    /* The shared bypass bank is the last context bank, which is the one the firmware reserves for
     * bypass streams (the USB and UFS drivers use the same one). Refuse a geometry this code does
     * not understand rather than guessing a bank number. */
    if (info.streams == 0u || info.banks < 2u || info.pages > 128u ||
        (info.pages + info.banks) * 4096u > 0xD0000u) {
        info.rc = DaguAudioSmmuGeometry;
        unmapWindow(&window);
        if (out) *out = info;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "apps_smmu geometry streams=%u banks=%u pages=%u\n",
                 (unsigned)info.streams, (unsigned)info.banks, (unsigned)info.pages);
        return info.rc;
    }
    info.bank = info.banks - 1u;

    /* 1. Does the ADSP's stream already have a slot? A slot matches when the SID agrees on every
     *    bit the SMR's mask does not declare don't-care (so 0x1800 with mask 0x0f matches 0x1801
     *    with mask 0x0f, and vice versa). */
    UINT32 matchSlot = 0xFFFFFFFFu;
    UINT32 freeSlot = 0xFFFFFFFFu;
    UINT32 matchSmr = 0u;
    UINT32 matchS2cr = 0u;
    for (UINT32 i = 0; i < info.streams; ++i) {
        if (smmuSlotReserved(i)) continue;
        const UINT32 smr = windowRd32(smmu, kSmmuSmr + 4u * i);
        const UINT32 mask = (smr >> 16u) & kSmmuSidBits;
        if ((smr & kSmmuSmrEnable) == 0u) {
            if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
            continue;
        }
        /* The protected check comes first: a stream that belongs to the boot device or the
         * panel is never adopted, even if a wide SMR mask would make it look like ours. */
        if (smmuProtectedStream(smr)) {
            info.protectedStreams++;
            continue;
        }
        if (((smr ^ DAGU_ADSP_SMMU_SID) & kSmmuSidBits & ~mask) == 0u) {
            if (matchSlot == 0xFFFFFFFFu) {
                matchSlot = i;
                matchSmr = smr;
                matchS2cr = windowRd32(smmu, kSmmuS2cr + 4u * i);
            }
        }
    }

    if (matchSlot != 0xFFFFFFFFu) {
        const UINT32 bank = matchS2cr & kSmmuCbNumber;
        const UINT32 type = (matchS2cr >> kSmmuS2crTypeShift) & kSmmuS2crTypeMask;
        info.slot = matchSlot;
        info.smr = matchSmr;
        info.s2cr = matchS2cr;
        if (type == 0u && bank == info.bank) {
            /* 2. Already bypassed: reuse it. Only the bank's own state is (re)checked, and a
             *    bank that is translating is left alone. */
            const INT32 rc = smmuReadyBypassBank(smmu, info.pages, info.bank, &info.bankReady);
            info.reused = true;
            info.bypassed = (rc == DaguAudioSmmuOk);
            info.rc = rc;
        } else if (type == 0u && bank < info.banks &&
                   (windowRd32(smmu, (info.pages + bank) * 4096u) & 1u) == 0u) {
            /* 3. Pointed at a context bank that is not translating: it is dead, so retarget this
             *    slot at the shared bypass bank. The bank is prepared first, then S2CR, then SMR
             *    is left as it is (it already selects this stream). */
            const INT32 rc = smmuReadyBypassBank(smmu, info.pages, info.bank, &info.bankReady);
            if (rc != DaguAudioSmmuOk) {
                info.rc = rc;
            } else {
                windowWr32(smmu, kSmmuS2cr + 4u * matchSlot, info.bank);
                if (windowRd32(smmu, kSmmuS2cr + 4u * matchSlot) != info.bank) {
                    info.rc = DaguAudioSmmuReadback;
                } else {
                    info.s2cr = windowRd32(smmu, kSmmuS2cr + 4u * matchSlot);
                    info.bypassed = true;
                    info.rc = DaguAudioSmmuOk;
                }
            }
        } else {
            /* 4. A live translation owns this stream: the firmware made it and only the firmware
             *    may change it. Report and leave every register exactly as found. */
            info.foreign = true;
            info.rc = DaguAudioSmmuOk;
        }
    } else if (freeSlot == 0xFFFFFFFFu) {
        info.rc = DaguAudioSmmuNoSlot;
    } else {
        /* 5. No slot maps the ADSP stream yet: claim the first free non-reserved slot. S2CR is
         *    written before SMR, or a live stream would briefly reference an unrelated bank. */
        const INT32 rc = smmuReadyBypassBank(smmu, info.pages, info.bank, &info.bankReady);
        if (rc != DaguAudioSmmuOk) {
            info.rc = rc;
        } else {
            /* SMR must name the exact SID with MASK = 0. The TZ-virtualised apps_smmu on
             * SM8250 silently drops any SMR write whose MASK field is non-zero (Phase C saw
             * slot=7 bank=73 smr=0x0 s2cr=0x49), so a 0x0f "don't care" group is not writable
             * here; a precise stream match is what J716fSmmuBypass.h:76 uses as well. */
            const UINT32 smr = kSmmuSmrEnable | (DAGU_ADSP_SMMU_SID & kSmmuSidBits);
            info.slot = freeSlot;
            windowWr32(smmu, kSmmuS2cr + 4u * freeSlot, info.bank);
            if (windowRd32(smmu, kSmmuS2cr + 4u * freeSlot) != info.bank) {
                info.rc = DaguAudioSmmuReadback;
            } else {
                windowWr32(smmu, kSmmuSmr + 4u * freeSlot, smr);
                info.smr = windowRd32(smmu, kSmmuSmr + 4u * freeSlot);
                info.s2cr = windowRd32(smmu, kSmmuS2cr + 4u * freeSlot);
                /* Enabled, and the SID read back equals the SID asked for (MASK is 0, so
                 * smrMask is 0 and the comparison degenerates to the exact SID). */
                const UINT32 smrMask = (info.smr >> 16u) & kSmmuSidBits;
                const BOOL smrEnabled = (info.smr & kSmmuSmrEnable) != 0u;
                const BOOL smrMatches =
                    (((info.smr ^ DAGU_ADSP_SMMU_SID) & kSmmuSidBits & ~smrMask) == 0u);
                LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
                          "apps_smmu slot=%u bank=%u smr want=0x%x got=0x%x s2cr=0x%x\n",
                          (unsigned)freeSlot, (unsigned)info.bank, (unsigned)smr,
                          (unsigned)info.smr, (unsigned)info.s2cr);
                if (!smrEnabled || !smrMatches) {
                    info.rc = DaguAudioSmmuReadback;
                } else {
                    info.bypassed = true;
                    info.rc = DaguAudioSmmuOk;
                }
            }
        }
    }

    unmapWindow(&window);
    if (out) *out = info;
    if (info.rc == DaguAudioSmmuOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
                  "apps_smmu sid=0x%x mask=0x%x slot=%u bank=%u bypassed=%u reused=%u "
                  "foreign=%u smr=0x%x s2cr=0x%x\n",
                  (unsigned)info.sid, (unsigned)info.sidMask, (unsigned)info.slot,
                  (unsigned)info.bank, info.bypassed ? 1u : 0u, info.reused ? 1u : 0u,
                  info.foreign ? 1u : 0u, (unsigned)info.smr, (unsigned)info.s2cr);
    } else {
        /* smr/s2cr are printed on the failure path too: the Phase B report of
         * "rc=-6 slot=7 bank=73 s2cr=0x49" needed the read-back SMR to see that the only
         * mismatch was the mask-cleared SID bit. */
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP,
                 "apps_smmu sid=0x%x rc=%d slot=%u bank=%u smr=0x%x s2cr=0x%x\n",
                 (unsigned)info.sid, (int)info.rc, (unsigned)info.slot, (unsigned)info.bank,
                 (unsigned)info.smr, (unsigned)info.s2cr);
    }
    return info.rc;
}

#endif /* DAGU_AUDIO_KERNEL */
