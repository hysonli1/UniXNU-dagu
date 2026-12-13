/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Implemented in DaguRpmhVote.h (why the database has this shape, what Active TCS 1 is for,
 * and which stream-match slots must never be written). This file is the code:
 *
 *   dagu_audio_cmddb_parse()        pure, no IOKit, used by the host test directly
 *   dagu_audio_cmddb_level_index()  the RPMh index of a level
 *   dagu_audio_cmddb_survey()       the same parse over the mapped 0x80860000 window
 *   dagu_audio_rpmh_vote_adsp()     one active-only request in DRV-2's TCS 1
 *   dagu_audio_smmu_bypass_adsp()   stream 0x1801 into the shared bypass bank
 *
 * Logging is DebugUtil v2 only (TAG_AUDIO / AUDIO_ADSP); all file-scope objects are POD and
 * zero-initialised, so this unit has no static constructor. */
#include "types.h"
#include "DaguRpmhVote.h"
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

/* One entry into *res: the RPMh address, the priorities, and the ARC level table its aux data
 * carries. DaguAudioCmdDbCorrupt when the entry or its aux data leaves the image. */
static INT32 daguFillResource(const UINT8 *db, UINTN bytes, UINT32 slaveId, UINTN data,
                              const UINT8 *entry, DaguAudioCmdDbResource *res)
{
    const UINT32 address = daguLe32(entry + 16);
    const UINTN length = daguLe16(entry + 20);
    const UINTN at = data + daguLe16(entry + 22);

    if (!address || !daguFits(at, length, bytes)) return DaguAudioCmdDbCorrupt;
    res->address = address;
    res->slave = slaveId;
    res->priority0 = daguLe32(entry + 8);
    res->priority1 = daguLe32(entry + 12);
    res->auxOffset = (UINT32)at;
    res->auxBytes = (UINT32)length;
    res->levelCount = 0u;
    for (UINTN l = 0; (l + 1u) < length && res->levelCount < DAGU_AUDIO_MAX_LEVELS; l += 2u) {
        const UINT16 level = daguLe16(db + at + l);
        /* The table is zero padded: a zero behind the first entry ends it. The first entry may
         * legitimately be 0 (the RET level), so only a later zero stops the walk. */
        if (res->levelCount != 0u && level == 0u) break;
        res->levels[res->levelCount] = level;
        res->levelCount++;
    }
    return DaguAudioCmdDbOk;
}

INT32 dagu_audio_cmddb_level_index(const DaguAudioCmdDbResource *resource, UINT32 level,
                                   UINT32 *index)
{
    if (!resource || !index) return DaguAudioCmdDbArgument;
    if (resource->levelCount == 0u) return DaguAudioCmdDbNoLevels;
    if (level == 0u) {
        *index = 0u; /* index 0 is "off" for every ARC resource */
        return DaguAudioCmdDbOk;
    }
    for (UINT32 i = 0; i < resource->levelCount; ++i) {
        if ((UINT32)resource->levels[i] >= level) {
            *index = i;
            return DaguAudioCmdDbOk;
        }
    }
    *index = resource->levelCount - 1u; /* above the whole table: the highest corner */
    return DaguAudioCmdDbOk;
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
                rc = daguFillResource(db, bytes, slaveId, data, entry, &out->lcx);
                if (rc != DaguAudioCmdDbOk) {
                    out->rc = rc;
                    return rc;
                }
                out->lcxFound = true;
            } else if (daguIdEquals(entry, "lmx.lvl")) {
                rc = daguFillResource(db, bytes, slaveId, data, entry, &out->lmx);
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
 * RPMh: one active-only request in a TCS of RSC DRV-2.
 *
 * The register map is this kernel's (drivers/soc/qcom/rpmh-rsc.c on dagu: TCS stride 672, command
 * stride 20, no DRV-version switch) and mirrors package/UsbDagu/DaguUsbCdc.cpp:459-540, which
 * votes USB's rails on TCS 0. The order is the kernel's __tcs_buffer_write + rpmh_rsc_send_data:
 * program the commands and their wait mask, enable them, clear the TCS's completion latch, then
 * raise AMC mode and trigger. The three IRQ registers live INSIDE the TCS block (rsc base +
 * qcom,tcs-offset, i.e. 0x0D00/0x0D04/0x0D08 on dagu - see J716fAdspProbe.cpp:453-482 and
 * package/input/J716fQcomRpmh.c:63-98, where irq_clear/irq_status are added to tcsOff). Reading
 * offset 0x04 of the RSC base instead returns a constant 0 and the poll times out with -110.
 * IRQ_ENABLE is read-modify-written, only setting this TCS's bit: this console polls but the DRV
 * raises IRQ_STATUS only for an armed TCS, and clearing the other bits would disarm the kernel.
 * ----------------------------------------------------------------------------------------- */
constexpr UINT32 kRscTcsOffset = 0x0D00u; /* qcom,tcs-offset of rsc@18200000 */
constexpr UINT32 kRscTcsStride = 672u;
constexpr UINT32 kRscCmdStride = 20u;

/* IRQ block inside the TCS region: always used as kRscTcsOffset + these. */
constexpr UINT32 kRscIrqEnable = 0x00u;
constexpr UINT32 kRscIrqStatus = 0x04u;
constexpr UINT32 kRscIrqClear = 0x08u;
constexpr UINT32 kRscCmdWaitForCmpl = 0x10u;
constexpr UINT32 kRscControl = 0x14u;
constexpr UINT32 kRscCmdEnable = 0x1Cu;
constexpr UINT32 kRscCmdMsgId = 0x30u;
constexpr UINT32 kRscCmdAddr = 0x34u;
constexpr UINT32 kRscCmdData = 0x38u;
constexpr UINT32 kTcsAmcModeEnable = 1u << 16;
constexpr UINT32 kTcsAmcModeTrigger = 1u << 24;
constexpr UINT32 kCmdMsgIdLen = 8u;
constexpr UINT32 kCmdMsgIdRespReq = 1u << 8;
constexpr UINT32 kCmdMsgIdWrite = 1u << 16;
constexpr UINT32 kRpmhMaxCommands = 4u;
constexpr UINT32 kRpmhPollTries = 10000u; /* 10 000 * 5 us = 50 ms, the reference bound */
constexpr UINT32 kRpmhPollDelayUs = 5u;

/* TCS 0 belongs to the console's own synchronous votes (package/UsbDagu/DaguUsbCdc.cpp
 * DAGU_RSC_ACTIVE_TCS). Sharing it with the ADSP proxy vote loses votes at random, so the audio
 * stack's slot is a compile-time constant that must not be 0. */
static_assert(DAGU_ADSP_RSC_TCS_INDEX != 0u,
              "the ADSP proxy vote must never share Active TCS 0 with the console");

INT32 rpmhSendActive(volatile UINT8 *rsc, UINT32 tcs, const UINT32 *addrs, const UINT32 *vals,
                     UINT32 count)
{
    if (!rsc || !addrs || !vals || count == 0u || count > kRpmhMaxCommands) return -22;

    const UINT32 tcsMask = 1u << tcs;
    volatile UINT8 *tcsVa = rsc + (UINTN)kRscTcsOffset + (UINTN)kRscTcsStride * tcs;
    volatile UINT8 *control = tcsVa + kRscControl;

    /* 1. Arm this TCS's completion IRQ, read-modify-write so no other TCS's bit is disturbed:
     *    the kernel owns TCS 0 and its DRV interrupt state must survive the audio vote. */
    windowWr32(rsc, kRscTcsOffset + kRscIrqEnable,
               windowRd32(rsc, kRscTcsOffset + kRscIrqEnable) | tcsMask);
    __asm__ volatile("dsb sy" ::: "memory");

    /* 2. Clear control and drop the stale completion latch before programming, exactly as the
     *    kernel does, or the poll below can return on a bit left over from its own request. */
    *reinterpret_cast<volatile UINT32 *>(control) = 0u;
    windowWr32(rsc, kRscTcsOffset + kRscIrqClear, tcsMask);
    __asm__ volatile("dsb sy" ::: "memory");

    UINT32 cmdEnable = 0u;
    UINT32 cmdComplete = 0u;
    const UINT32 cmdMsgId = kCmdMsgIdLen | kCmdMsgIdRespReq | kCmdMsgIdWrite;

    /* 3. Program the commands, then their wait mask and enable. */
    for (UINT32 c = 0; c < count; ++c) {
        volatile UINT8 *cmd = tcsVa + (UINTN)kRscCmdStride * c;
        *reinterpret_cast<volatile UINT32 *>(cmd + kRscCmdMsgId) = cmdMsgId;
        *reinterpret_cast<volatile UINT32 *>(cmd + kRscCmdAddr) = addrs[c];
        *reinterpret_cast<volatile UINT32 *>(cmd + kRscCmdData) = vals[c];
        cmdEnable |= 1u << c;
        cmdComplete |= 1u << c;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    *reinterpret_cast<volatile UINT32 *>(tcsVa + kRscCmdWaitForCmpl) = cmdComplete;
    *reinterpret_cast<volatile UINT32 *>(tcsVa + kRscCmdEnable) = cmdEnable;
    __asm__ volatile("dsb sy" ::: "memory");

    /* 4. AMC mode enable, then enable+trigger: the two writes must not be merged. */
    *reinterpret_cast<volatile UINT32 *>(control) = kTcsAmcModeEnable;
    __asm__ volatile("dsb sy" ::: "memory");
    *reinterpret_cast<volatile UINT32 *>(control) = kTcsAmcModeEnable | kTcsAmcModeTrigger;
    __asm__ volatile("dsb sy" ::: "memory");

    /* 5. Poll the TCS's IRQ_STATUS at rsc + 0x0D04, not rsc + 0x04 (which is not the latch). */
    BOOL done = false;
    for (UINT32 i = 0; i < kRpmhPollTries; ++i) {
        if ((windowRd32(rsc, kRscTcsOffset + kRscIrqStatus) & tcsMask) != 0u) {
            done = true;
            break;
        }
        IODelay(kRpmhPollDelayUs);
    }

    /* 6. Reclaim the TCS whether the request completed or not: leaving CMD_ENABLE set makes the
     *    kernel's next request on this TCS report "incomplete". */
    windowWr32(rsc, kRscTcsOffset + kRscIrqClear, tcsMask);
    *reinterpret_cast<volatile UINT32 *>(control) = 0u;
    *reinterpret_cast<volatile UINT32 *>(tcsVa + kRscCmdEnable) = 0u;
    *reinterpret_cast<volatile UINT32 *>(tcsVa + kRscCmdWaitForCmpl) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    return done ? 0 : -110;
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

    DaguAudioWindow window = {};
    if (!mapWindow(&window, DAGU_CMD_DB_PHYS, DAGU_CMD_DB_SIZE, kIOMapAnywhere | kIOMapInhibitCache)) {
        memset(out, 0, sizeof(*out));
        out->rc = -12; /* no window: not a parse result at all */
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "cmd-db window 0x%llx+0x%x map failed\n",
                 (unsigned long long)DAGU_CMD_DB_PHYS, (unsigned)DAGU_CMD_DB_SIZE);
        return out->rc;
    }
    /* The database is ordinary reserved RAM, not a register block, so it is read through a
     * plain (non-volatile) pointer: the parser has no MMIO side effects to preserve. */
    const INT32 rc = dagu_audio_cmddb_parse(const_cast<const UINT8 *>(window.va),
                                            (UINTN)DAGU_CMD_DB_SIZE, out);
    unmapWindow(&window);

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

    UINT32 lcxIndex = 0u;
    UINT32 lmxIndex = 0u;
    if (enable) {
        if (!db->turboLcx || !db->turboLmx) return DaguAudioCmdDbNoLevels;
        lcxIndex = db->turboLcxIndex;
        lmxIndex = db->turboLmxIndex;
    }

    DaguAudioWindow window = {};
    if (!mapWindow(&window, DAGU_RSC_DRV2_PHYS, DAGU_RSC_DRV2_SIZE,
                   kIOMapAnywhere | kIOMapInhibitCache)) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "RSC DRV-2 window 0x%llx map failed\n",
                 (unsigned long long)DAGU_RSC_DRV2_PHYS);
        return -12;
    }

    /* One request carries both rails: lcx.lvl then lmx.lvl, in that order. Inactive requests
     * (index 0) are the same write with level index 0, which is how a proxy vote is dropped. */
    const UINT32 addrs[2] = {db->lcx.address, db->lmx.address};
    const UINT32 vals[2] = {lcxIndex, lmxIndex};
    const INT32 rc = rpmhSendActive(window.va, DAGU_ADSP_RSC_TCS_INDEX, addrs, vals, 2u);
    unmapWindow(&window);

    if (rc == 0) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
                  "rpmh TCS %u: lcx.lvl@0x%x=%u lmx.lvl@0x%x=%u\n",
                  (unsigned)DAGU_ADSP_RSC_TCS_INDEX, (unsigned)db->lcx.address,
                  (unsigned)lcxIndex, (unsigned)db->lmx.address, (unsigned)lmxIndex);
    } else {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "rpmh TCS %u vote lcx=%u lmx=%u rc=%d\n",
                 (unsigned)DAGU_ADSP_RSC_TCS_INDEX, (unsigned)lcxIndex, (unsigned)lmxIndex,
                 (int)rc);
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
