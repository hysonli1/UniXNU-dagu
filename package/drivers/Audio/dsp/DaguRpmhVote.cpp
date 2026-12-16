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
 *   dagu_audio_smmu_bypass_adsp()   stream 0x1801 (exact mask 0) via QcomAppsSmmu::AttachBypass
 *
 * Logging is DebugUtil v2 only (TAG_AUDIO / AUDIO_ADSP); all file-scope objects are POD and
 * zero-initialised, so this unit has no static constructor. */
#include "types.h"
#include "DaguRpmhVote.h"
/* The shared RPMh layer: the AOP database parser, the leased Active TCS slots of APPS RSC DRV-2
 * and the per-client ARC level aggregation. UsbDagu, Media/Audio and Media/Video all vote
 * through this one module; the include resolves as "_Qcom/rpmh/DaguRpmh.h" in both builds because
 * scripts/dagu/dagu-media-audio.py and tests/run-host-tests.sh both put package/ on -I. */
#include "soc/Qcom/rpmh/DaguRpmh.h"
#include "../board/DaguAudioBoard.h"

#include <string.h>

#if defined(DAGU_AUDIO_KERNEL)
#include "debug/DebugUtil.h"
#include "soc/Qcom/smmu/QcomAppsSmmu.h"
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
 * (dagu_qcom::ParseCmdDbEntry, package/_Qcom/rpmh/DaguRpmh.cpp), so Audio, UsbDagu and Video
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

INT32 mapSmmuStatus(dagu_qcom::QcomSmmuStatus st)
{
    switch (st) {
    case dagu_qcom::QcomSmmuStatus::Ok:
        return DaguAudioSmmuOk;
    case dagu_qcom::QcomSmmuStatus::Argument:
    case dagu_qcom::QcomSmmuStatus::InvalidHandle:
        return DaguAudioSmmuArgument;
    case dagu_qcom::QcomSmmuStatus::NoWindow:
        return DaguAudioSmmuNoWindow;
    case dagu_qcom::QcomSmmuStatus::UnsupportedGeom:
    case dagu_qcom::QcomSmmuStatus::ClientPd:
    case dagu_qcom::QcomSmmuStatus::CacheLock:
    case dagu_qcom::QcomSmmuStatus::AddressWidth:
        return DaguAudioSmmuGeometry;
    case dagu_qcom::QcomSmmuStatus::NoFreeSmr:
    case dagu_qcom::QcomSmmuStatus::NoFreeBank:
    case dagu_qcom::QcomSmmuStatus::NotFound:
        return DaguAudioSmmuNoSlot;
    case dagu_qcom::QcomSmmuStatus::BusyBank:
    case dagu_qcom::QcomSmmuStatus::StreamConflict:
    case dagu_qcom::QcomSmmuStatus::ImmutableProtected:
        return DaguAudioSmmuBusyBank;
    case dagu_qcom::QcomSmmuStatus::ReadbackMismatch:
    case dagu_qcom::QcomSmmuStatus::TlbSyncTimeout:
        return DaguAudioSmmuReadback;
    }
    return DaguAudioSmmuGeometry;
}

} /* namespace */

INT32 dagu_audio_cmddb_survey(DaguAudioCmdDbInfo *out)
{
    if (!out) return DaguAudioCmdDbArgument;

    /* The database is not this driver's window any more. package/_Qcom/rpmh maps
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
    /* Exact mask 0: SM8250 TZ-virtualised apps_smmu silently drops SMR writes with non-zero MASK. */
    info.sidMask = 0u;
    info.slot = dagu_qcom::kSmmuInvalidSlot;

    dagu_qcom::QcomSmmuBypassReq req{};
    req.owner = dagu_qcom::QcomSmmuOwner::Audio;
    req.streamId = DAGU_ADSP_SMMU_SID;
    /* MUST stay exact mask 0 (not DAGU_ADSP_SMMU_SID_MASK=0x0f): SM8250 TZ apps_smmu drops
     * non-zero SMR MASK bits. */
    req.streamMask = 0u;
    req.keepIfTranslating = FALSE;
    req.allowReleaseFirmwareExact = FALSE;

    dagu_qcom::QcomSmmuBypassHandle handle{};
    const dagu_qcom::QcomSmmuStatus st = dagu_qcom::QcomAppsSmmu::AttachBypass(req, &handle);

    info.rc = mapSmmuStatus(st);
    info.mapped = (st != dagu_qcom::QcomSmmuStatus::NoWindow);

    dagu_qcom::QcomSmmuGeometry geom{};
    const dagu_qcom::QcomSmmuStatus geomSt = dagu_qcom::QcomAppsSmmu::GetGeometry(&geom);
    if (geomSt == dagu_qcom::QcomSmmuStatus::Ok) {
        info.mapped = true;
        info.streams = geom.numSmr;
        info.banks = geom.numCb;
        info.pages = geom.pages;
        if (geom.bypassBank != dagu_qcom::kSmmuInvalidBank) {
            info.bank = geom.bypassBank;
        }
    }

    if (st == dagu_qcom::QcomSmmuStatus::Ok) {
        info.bypassed = true;
        info.reused = handle.reused ? true : false;
        info.foreign = handle.keptFirmware ? true : false;
        info.bankReady = handle.bankWasReady ? true : false;
        info.sidMask = handle.streamMask;
        info.bank = handle.bank;
        info.slot = handle.slot;
        info.smr = handle.smr;
        info.s2cr = handle.s2cr;
    } else if (handle.conflictSlot != dagu_qcom::kSmmuInvalidSlot) {
        info.slot = handle.conflictSlot;
        info.smr = handle.conflictSmr;
        info.s2cr = handle.conflictS2cr;
        info.foreign = true;
    } else {
        if (handle.slot != dagu_qcom::kSmmuInvalidSlot) info.slot = handle.slot;
        if (handle.bank != dagu_qcom::kSmmuInvalidBank) info.bank = handle.bank;
        if (handle.failReg == dagu_qcom::QcomSmmuCbReg::Smr) {
            info.smr = handle.readVal;
        } else if (handle.failReg == dagu_qcom::QcomSmmuCbReg::S2cr) {
            info.s2cr = handle.readVal;
        }
    }

    if (geomSt == dagu_qcom::QcomSmmuStatus::Ok) {
        for (UINT32 i = 0u; i < geom.numSmr; ++i) {
            dagu_qcom::QcomSmmuSmrInfo smrInfo{};
            if (dagu_qcom::QcomAppsSmmu::ReadSmrInfo(i, &smrInfo) !=
                dagu_qcom::QcomSmmuStatus::Ok) {
                continue;
            }
            if (smrInfo.valid && smrInfo.slot != info.slot &&
                (smrInfo.immutable || (smrInfo.owner != dagu_qcom::QcomSmmuOwner::Free &&
                                       smrInfo.owner != dagu_qcom::QcomSmmuOwner::Audio))) {
                info.protectedStreams++;
            }
        }
    }

    if (out) *out = info;
    if (info.rc == DaguAudioSmmuOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP,
                  "apps_smmu sid=0x%x mask=0x%x slot=%u bank=%u bypassed=%u reused=%u "
                  "foreign=%u smr=0x%x s2cr=0x%x\n",
                  (unsigned)info.sid, (unsigned)info.sidMask, (unsigned)info.slot,
                  (unsigned)info.bank, info.bypassed ? 1u : 0u, info.reused ? 1u : 0u,
                  info.foreign ? 1u : 0u, (unsigned)info.smr, (unsigned)info.s2cr);
    } else {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP,
                 "apps_smmu sid=0x%x rc=%d status=%s slot=%u bank=%u smr=0x%x s2cr=0x%x\n",
                 (unsigned)info.sid, (int)info.rc, dagu_qcom::QcomSmmuStatusName(st),
                 (unsigned)info.slot, (unsigned)info.bank, (unsigned)info.smr,
                 (unsigned)info.s2cr);
    }
    return info.rc;
}

#endif /* DAGU_AUDIO_KERNEL */
