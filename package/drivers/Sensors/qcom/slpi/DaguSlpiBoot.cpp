/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0: the SLPI boot round -- RPMh, the eight stages, the thread.
 *
 * DaguSlpiProbe.h is the contract, DaguSlpiCore.h the frozen facts, DaguSlpiInternal.h the
 * split's internal surface and DaguSlpiTransport.cpp the hardware half. This file is the *order*
 * the hardware half is driven in: the two ARC rails the SSC rides on, the S3-0 round decomposed
 * into one helper per DaguSlpiStage* seam, the gBusy latch (probeRun) and the async entry point
 * the console uses (probeThread).
 *
 * Why the RPMh vote, and why it has a column of its own. The ADSP path votes lcx.lvl/lmx.lvl
 * TURBO through package/soc/Qcom/rpmh's per-client aggregate while it loads (DaguAdspLoad.cpp
 * :963-996), and the SSC rides the same two rails. That aggregate's table now carries
 * RpmhClient::kSlpi as its own column (DaguRpmh.h, kMaxClients 7), so this vote is cast *and
 * dropped* on the SSC's column alone: ClearClientVotes(kSlpi) lowers only the SSC's request
 * and leaves kAudio's corner standing. A borrowed column would be exactly the cross-client
 * brown-out that module exists to remove, which is why S3-0 voted nothing at all.
 *
 * Why probeLocked() is eight small helpers instead of one 350-line function. The stages are the
 * seams the record's `stage`/`rc` pair already names (DaguSlpiStage*), and each one owns its own
 * log line, so "where did it stop" is answerable from the last line on the USB console without
 * reading a control-flow graph. The decomposition is a pure refactor: every LOG_*, every
 * out->stage assignment, every recorded rc and the order they happen in are the originals.
 *
 * Stack discipline (the 16 KiB XNU thread-stack rule this driver already tripped): the
 * 1,808-byte DaguSlpiProbeState lives in .bss (gWorkState while a round runs, gState once it is
 * published), and no function here copies it. `noinline` on probeRun() is load-bearing, not
 * cosmetic: inlined into probeThread() the record came with it and the thread frame became
 * 2,240 B on a 16 KiB stack.
 *
 * Zero static constructors, no floating point (the module compiles with -mgeneral-regs-only),
 * no allocation. */
#include "types.h"
#include "DaguSlpiInternal.h"
#include "DaguSlpiProbe.h"

#if defined(DAGU_SLPI_KERNEL)

#include "scm/QcomMdt.h"     /* qcom_mdt_piece_count/layout: the dryrun's segment check */
#include "rpmh/DaguRpmh.h"   /* the ARC rail survey + the per-client vote aggregate */
#include "debug/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h> /* kernel_thread_start / thread_terminate */

namespace dagu_slpi_internal {

/* ---------------------------------------------------------------------------------------------
 * RPMh: the two ARC rails the SSC rides on.
 *
 * The corner is the same TURBO the ADSP proxy vote asks for (DaguAdspLoad.cpp:963-996, 384 on
 * this board), mapped onto whatever table the AOP published by dagu_slpi_vote_level(). The vote
 * travels through RpmhClient::kSlpi and is dropped again before the round ends, so the rail
 * falls back to whatever other clients hold -- never to off.
 * ------------------------------------------------------------------------------------------- */
static VOID surveyRpmh(DaguSlpiProbeState *out)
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
static INT32 voteRpmh(DaguSlpiProbeState *out)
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
static VOID releaseRpmh(DaguSlpiProbeState *out)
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
static INT32 rpmhRoundTrip(DaguSlpiProbeState *out)
{
    /* The vote needs the two corners, so the read-only query has to come first: without it
     * every dryrun answered kRpmhNoLevels (-4) and never proved the vote path at all. */
    surveyRpmh(out);
    const INT32 rc = voteRpmh(out);
    releaseRpmh(out);
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * The dryrun's preconditions: every slpi.bNN the .mdt names, then the SMEM items.
 * ------------------------------------------------------------------------------------------- */
/* Every PT_LOAD piece the .mdt names has to exist as image/slpi.bNN and be long enough; the
 * PAS copy would otherwise fail piece by piece halfway through a load. Read-only. */
static VOID checkSegments(DaguSlpiProbeState *out)
{
    const UINT32 pieces = qcom_mdt_piece_count(&gMdt);

    for (UINT32 i = 0u; i < pieces; ++i) {
        QcomMdtPiece piece = {};
        DaguFatFile segment = {};
        CHAR8 path[DAGU_SLPI_SEGMENT_PATH_BYTES + 4u] = {};

        if (qcom_mdt_piece_layout(&gMdt, i, &piece) != QcomMdtOk || piece.file_size == 0u) {
            continue;
        }
        if (!segmentPath(i, path, (UINT32)sizeof(path)) ||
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
static VOID checkSmemItems(DaguSlpiProbeState *out)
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
 * The record's summary pair, and the one wait that decides verdict C.
 * ------------------------------------------------------------------------------------------- */
static INT32 failAt(DaguSlpiProbeState *out, INT32 stage, INT32 rc)
{
    out->stage = -stage;
    out->rc = rc;
    out->verdict = dagu_slpi_verdict(out);
    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "slpi probe failed at step %d rc=%d verdict=%s\n",
              (int)stage, (int)rc, dagu_slpi_verdict_name(out->verdict));
    return rc;
}

/* Waits for "slave-kernel" READY (bit1) with FATAL (bit0) short-circuiting the wait. */
static INT32 waitForSlave(DaguSlpiProbeState *out, UINT32 startedMs)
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
                    out->readyMs = (UINT32)(daguMs() - startedMs);
                }
                return 0;
            }
        }
        /* A crash reason can be published before any bit this poll watches for. */
        if (readCrashReason(out) && out->crashReason[0] != 0) {
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "slpi crash reason \"%s\"\n", out->crashReason);
            return DaguSlpiNoSmp2p;
        }
        if ((UINT32)(daguMs() - startedMs) >= DAGU_SLPI_BOOT_TIMEOUT_MS) break;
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

/* ---------------------------------------------------------------------------------------------
 * The stages. One helper per DaguSlpiStage* seam; probeLocked() is the order and nothing else.
 * ------------------------------------------------------------------------------------------- */

/* 1. windows. A dryrun maps only SMEM and the TCSR mutex: it rings no doorbell and touches no
 * shared mailbox. */
static INT32 stageMapWindows(DaguSlpiProbeState *out, BOOL dryRun)
{
    const INT32 rc = mapWindows(dryRun);

    if (rc != 0) return failAt(out, DaguSlpiStageMapped, rc);
    out->stage = DaguSlpiStageMapped;
    return 0;
}

/* 2. firmware, and -- for a dryrun -- the whole zero-risk half, which then returns. */
static INT32 stageFirmware(DaguSlpiProbeState *out, BOOL dryRun, UINT32 startedMs)
{
    INT32 rc;

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 2: ufs %s\n", DAGU_SLPI_MDT_PATH);
    out->ufsSymbols = ufsSymbolsAvailable();
    if (!out->ufsSymbols) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "UFS partition reader not linked\n");
        return failAt(out, DaguSlpiStageFirmware, DaguSlpiNoUfs);
    }
    rc = loadFirmwareHeaders(out);
    if (rc != 0) return failAt(out, DaguSlpiStageFirmware, rc);
    out->stage = DaguSlpiStageFirmware;
    if (!dryRun) return 0;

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
    out->elapsedMs = (UINT32)(daguMs() - startedMs);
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
             out->smemPartitionOk ? 1u : 0u, (int)out->rpmhRc, (unsigned)out->elapsedMs);
    return DaguSlpiOk;
}

/* 3. SMP2P outbound item 430, the two GLINK items, then one doorbell.
 *
 * The ring is a SEND write only. Receive stays in DaguAdspLoad's handler for the shared line,
 * and this probe reads the SSC's answers out of SMEM. */
static INT32 stageSmp2pUp(DaguSlpiProbeState *out)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    INT32 rc;

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 3: smem host-3 partition + doorbell (send only)\n");
    out->smp2pRc = qcom_smem_partition(&gSmem, (UINT16)DAGU_SLPI_SMEM_HOST_APPS,
                                       (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE, &gPart);
    if (out->smp2pRc != QcomSmemOk) {
        return failAt(out, DaguSlpiStageSmp2p, DaguSlpiNoSmem);
    }
    rc = smemEnsure((UINT16)DAGU_SLPI_SMP2P_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES);
    if (rc != QcomSmemOk) return failAt(out, DaguSlpiStageSmp2p, rc);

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
    return 0;
}

/* 4. AOSS QMP load_state (best effort, and never a re-init of a live link). */
static INT32 stageQmp(DaguSlpiProbeState *out)
{
    INT32 rc;

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 4: aoss qmp load_state\n");
    rc = qmpLoadState(out);
    if (rc != 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "AOSS QMP load_state rc=%d (continuing)\n", (int)rc);
    }
    out->stage = DaguSlpiStageQmp;
    return 0;
}

/* 5. RPMh: raise lcx/lmx for the load, on the SSC's own column. */
static INT32 stageRpmhUp(DaguSlpiProbeState *out)
{
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 5: rpmh lcx.lvl/lmx.lvl TURBO (kSlpi)\n");
    surveyRpmh(out);
    (VOID)voteRpmh(out);
    return 0;
}

/* 6. PAS_INIT_IMAGE / PAS_MEM_SETUP, then 7. PAS_AUTH_AND_RESET (one call inside QcomPas). */
static INT32 stagePasLoad(DaguSlpiProbeState *out)
{
    INT32 rc;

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
    return 0;
}

/* 7/8. SMP2P READY, then the boot latch. */
static INT32 stageReady(DaguSlpiProbeState *out, UINT32 startedMs)
{
    INT32 rc;

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 7: pas_auth done, step 8: smp2p ready\n");
    rc = waitForSlave(out, startedMs);
    /* The remote owns the rails now (or never woke): either way the SSC's vote goes. */
    releaseRpmh(out);
    if (rc != 0) return failAt(out, DaguSlpiStageReady, rc);
    out->stage = DaguSlpiStageReady;
    __atomic_store_n(&gBooted, 1u, __ATOMIC_RELEASE);
    return 0;
}

/* The latched half: the PAS step already ran in this boot, so this round only re-observes. */
static INT32 stageReobserve(DaguSlpiProbeState *out, UINT32 startedMs)
{
    INT32 rc;

    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 8: smp2p ready (latched boot, re-observe)\n");
    rc = waitForSlave(out, startedMs);
    if (rc != 0) return failAt(out, DaguSlpiStageReady, rc);
    out->stage = DaguSlpiStageReady;
    return 0;
}

/* The SMEM GLINK items, recorded whether or not they are complete. */
static VOID stageGlinkItems(DaguSlpiProbeState *out)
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

/* 9. GLINK "IPCRTR": the transport opens (or reuses) the channel and waits for it to come up. */
static INT32 stageGlink(DaguSlpiProbeState *out, UINT32 startedMs)
{
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 9: glink %s open\n", DAGU_SLPI_GLINK_CHANNEL);
    return glinkOpen(out, startedMs);
}

/* 10. the first QRTR frames, one HELLO back, one NEW_LOOKUP(400), then the answer window. */
static INT32 stageQrtr(DaguSlpiProbeState *out, UINT32 startedMs)
{
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 10: qrtr frames\n");
    gQrtrSeen = 0u;
    gHelloSeen = 0u;
    gServerSeen = 0u;
    pump(DAGU_SLPI_GLINK_RX_WAIT_MS, true);
    out->stage = DaguSlpiStageQrtr;

    if (out->glinkUp != 0u && (gHelloSeen != 0u || gServerSeen != 0u)) {
        const UINT32 remote =
            out->remoteNode != 0u ? out->remoteNode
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

    /* The GLINK counters last, so they cover the whole round. */
    {
        QcomGlinkStats stats = {};
        glinkStats(&stats);
        out->glinkTxPackets = stats.tx_packets;
        out->glinkRxPackets = stats.rx_packets;
        out->glinkRxBytes = stats.rx_bytes;
        out->glinkDropped = stats.dropped;
        out->glinkUp = stats.up;
    }

    out->rc = 0;
    out->elapsedMs = (UINT32)(daguMs() - startedMs);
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

/* The round itself: the order above, and nothing else. */
INT32 probeLocked(DaguSlpiProbeState *out)
{
    const BOOL dryRun = out->dryRun != 0u;
    const BOOL booted = __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
    const UINT32 startedMs = daguMs();
    INT32 rc;

    rc = stageMapWindows(out, dryRun);
    if (rc != 0) return rc;

    if (!booted || dryRun) {
        rc = stageFirmware(out, dryRun, startedMs);
        if (rc != 0) return rc;
        /* A dryrun never reaches the PAS steps: its whole half was stageFirmware(). */
        if (dryRun) return DaguSlpiOk;
        rc = stageSmp2pUp(out);
        if (rc != 0) return rc;
        rc = stageQmp(out);
        if (rc != 0) return rc;
        rc = stageRpmhUp(out);
        if (rc != 0) return rc;
        rc = stagePasLoad(out);
        if (rc != 0) return rc;
        rc = stageReady(out, startedMs);
        if (rc != 0) return rc;
    } else {
        rc = stageReobserve(out, startedMs);
        if (rc != 0) return rc;
    }

    stageGlinkItems(out);

    /* A repeat round re-records the read-only survey here (it skipped the vote entirely, because
     * the boot-latched path must not vote again); the first round already did it before the
     * load, and its vote rc must not be overwritten by a second QueryResource. */
    if (booted) surveyRpmh(out);

    rc = stageGlink(out, startedMs);
    if (rc != 0) return rc;

    return stageQrtr(out, startedMs);
}

/* One round, whichever entry point started it. The PAS half is latched: a second
 * PAS_AUTH_AND_RESET over a running SLPI is refused by the secure world, so a repeated round
 * re-observes the live link instead of resetting it. A dryrun never touches that latch and
 * never runs a PAS step.
 *
 * noinline is load-bearing, not cosmetic: when probeRun() was inlined into probeThread() the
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

/* The async round's thread. The dryrun/SEE flags are published before the thread is started, so
 * the new thread reads them after the kernel's own publication of the start. */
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

} /* namespace dagu_slpi_internal */

#endif /* DAGU_SLPI_KERNEL */
