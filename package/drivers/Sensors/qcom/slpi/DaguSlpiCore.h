/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0: the frozen SLPI/SSC hardware facts and the six
 * instruments a single cease-loss probe round records.
 *
 * Every constant below is from the S0-D FDT walk (_work/modules/sensors/design.md §1.2), not
 * from a guess, and they are the only place they are written down for this driver:
 *
 *   PAS          id 12, carveout 0x88c00000 + 0x02f00000 (47 MiB), firmware "slpi" on the UFS
 *                "modem" FAT32 volume (image/slpi.mdt + image/slpi.b00..slpi.bNN).
 *   SMEM         the APPS <-> SSC partition is host 0 <-> host 3 (QCOM_SMEM_HOST_DSPS); the
 *                crash-reason item is 424 in the global partition. The GLINK items keep the
 *                numbers the ADSP uses -- 478 descriptor, 479 our FIFO, 480 the remote's --
 *                because the numbering is per *partition*, not per remote: host 3 has its own
 *                478/479/480.
 *   SMP2P        in = 481 (0x1e1) "slave-kernel": bit0 err-fatal, bit1 err-ready,
 *                bit2 proxy-unvote, bit3 stop-ack; out = 430 (0x1ae) "master-kernel", which is
 *                the one item this driver has to allocate in the host-3 partition.
 *   IPCC         block 0x00408000, client 4 (CLIENT_SSC), GLINK signal 0, SMP2P signal 2 --
 *                send only. The line is shared with the ADSP (DaguAdspLoad already attached it
 *                and drains RECV_ID in its handler), so this driver rings and then polls SMEM:
 *                it never reads RECV_ID, never writes RECV_CLEAR and never enables a receive
 *                interrupt of its own.
 *   GLINK        channel "IPCRTR" on the six-intent DT list 0x800x5 / 0x2000x3 / 0x4400x2.
 *   QRTR         v1 (package/soc/Qcom/ipc/QcomQrtr.h); the AP takes local node 1, the control
 *                port is the name service, and the one service this probe asks about is 400
 *                (0x190), the SEE registry service SNS_REG_SVC.
 *
 * The state struct is filled in step order by qcom/slpi's four translation units
 * (DaguSlpiTransport.cpp = the hardware half, DaguSlpiBoot.cpp = the round's staging,
 * DaguSlpiSee.cpp = the SEE client and the live stream, DaguSlpiProbe.cpp = the entry points
 * and the `sensor.slpi` text). Two rules make the report honest rather than pretty: a step that
 * could not run leaves its group zero and its flag false, and `rc`/`stage` are the single
 * summary (a negative stage means "got this far, then stopped here"). The verdict is derived
 * from the instruments by dagu_slpi_verdict() below, so the A/B/C branch is testable on the host
 * with a synthetic state -- exactly the branches the host suite pins.
 *
 * Pure C/C++: no IOKit, no MMIO, no globals, no allocation. */
#ifndef DAGU_SLPI_CORE_H
#define DAGU_SLPI_CORE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 1. PAS / firmware (S0-D: qcom,pas-id = <12>, TZ-allocated carveout) ------------------- */
#define DAGU_SLPI_PAS_ID              12u
#define DAGU_SLPI_CARVEOUT_PHYS       0x88C00000ULL
#define DAGU_SLPI_CARVEOUT_SIZE       0x02F00000ULL /* 47 MiB */
#define DAGU_SLPI_FIRMWARE_NAME       "slpi"
#define DAGU_SLPI_MDT_PATH            "image/slpi.mdt"
/* image/slpi.bNN, decimal program-header index, NUL terminated: 16 characters + NUL. */
#define DAGU_SLPI_SEGMENT_PATH        "image/slpi.b00"
#define DAGU_SLPI_SEGMENT_PATH_BYTES  16u
/* The SLPI firmware's .mdt is the same shape as the ADSP's; 64 KiB is generous for a hash
 * table that runs to a few hundred bytes on this SoC. */
#define DAGU_SLPI_MDT_BYTES           0x10000u
/* One .bNN piece is copied through one 64 KiB bounce buffer. */
#define DAGU_SLPI_CHUNK_BYTES         0x10000u
/* The metadata blob handed to PAS_INIT_IMAGE (ELF header + program headers + hash). */
#define DAGU_SLPI_META_MAX            0x10000u
/* Partition name field ("modem_a" / "modem" / "modem_b" and a NUL). */
#define DAGU_SLPI_PART_NAME           16u

/* ---- 2. SMEM (host 3 = DSPS/SSC) ---------------------------------------------------------- */
#define DAGU_SLPI_SMEM_PHYS           0x80900000ULL
#define DAGU_SLPI_SMEM_SIZE           0x00200000ULL /* 2 MiB, the window the ADSP also uses */
#define DAGU_SLPI_SMEM_HOST_APPS      0u
#define DAGU_SLPI_SMEM_HOST_REMOTE    3u            /* QCOM_SMEM_HOST_DSPS: the SLPI/SSC */
#define DAGU_SLPI_ITEM_CRASH          424u          /* global partition, 48 printable bytes */
#define DAGU_SLPI_CRASH_TEXT          48u
#define DAGU_SLPI_SMP2P_ITEM_OUT      430u          /* APPS -> SSC state bits ("master-kernel") */
#define DAGU_SLPI_SMP2P_ITEM_IN       481u          /* SSC -> APPS state bits ("slave-kernel") */
#define DAGU_SLPI_GLINK_ITEM_DESC     478u          /* four-word FIFO descriptor */
#define DAGU_SLPI_GLINK_ITEM_TX       479u          /* our FIFO (APPS -> SSC) */
#define DAGU_SLPI_GLINK_ITEM_RX       480u          /* the SSC's FIFO (SSC -> APPS) */

#define DAGU_SLPI_SMP2P_ENTRY_OUT     "master-kernel"
#define DAGU_SLPI_SMP2P_ENTRY_IN      "slave-kernel"
#define DAGU_SLPI_SMP2P_BIT_FATAL     (1u << 0)     /* err-fatal */
#define DAGU_SLPI_SMP2P_BIT_READY     (1u << 1)     /* err-ready */
#define DAGU_SLPI_SMP2P_BIT_UNVOTE    (1u << 2)     /* proxy-unvote */
#define DAGU_SLPI_SMP2P_BIT_STOP_ACK  (1u << 3)     /* stop-ack */

/* ---- 3. TCSR SMEM mutex, the second window a boot has to map ------------------------------ */
#define DAGU_SLPI_TCSR_MUTEX_BASE     0x01F40000ULL
#define DAGU_SLPI_TCSR_MUTEX_STRIDE   0x00001000ULL
#define DAGU_SLPI_TCSR_MUTEX_INDEX    3u
#define DAGU_SLPI_TCSR_WINDOW_BYTES   0x00004000u

/* ---- 4. IPCC (0x00408000): client 4 is the SSC's column ----------------------------------- */
#define DAGU_SLPI_IPCC_PHYS           0x00408000ULL
#define DAGU_SLPI_IPCC_SIZE           0x00001000u
/* The SSC's IPCC client id. QcomScm.h publishes the AOP (0) and LPASS (3) clients; the SSC
 * column is this driver's own fact, so it lives here instead of editing a shared header. */
#define DAGU_SLPI_IPCC_CLIENT_SSC     4u
#define DAGU_SLPI_IPCC_SIGNAL_GLINK   0u
#define DAGU_SLPI_IPCC_SIGNAL_SMP2P   2u

/* ---- 5. AOSS QMP: the load_state mailbox the ADSP path also uses -------------------------- */
#define DAGU_SLPI_QMP_PHYS            0x0C300000ULL
#define DAGU_SLPI_QMP_SIZE            0x00001000u
#define DAGU_SLPI_QMP_LOAD_STATE \
    "{class: image, res: load_state, name: slpi, val: on}"

/* ---- 5b. RPMh ARC level the SSC needs while it loads ------------------------------------- */
/* rpmh-regulator.c RPMH_REGULATOR_LEVEL_TURBO. The ADSP path votes this corner on lcx.lvl and
 * lmx.lvl before its PAS load (DaguAdspLoad.cpp), and the SSC is on the same two rails: the
 * probe asks for the same corner through RpmhClient::kSlpi, and dagu_slpi_vote_level() below
 * maps it onto whatever corner table this board's AOP actually published. */
#define DAGU_SLPI_RPMH_TURBO_LEVEL    384u

/* ---- 6. GLINK "IPCRTR" ------------------------------------------------------------------- */
#define DAGU_SLPI_GLINK_CHANNEL       "IPCRTR"
#define DAGU_SLPI_GLINK_DESC_BYTES    32u
#define DAGU_SLPI_GLINK_FIFO_BYTES    0x4000u
#define DAGU_SLPI_GLINK_RX_MIN        256u
/* The DT list is qcom,intents = <0x800 5 0x2000 3 0x4400 2> (fdt.dts:7144). QcomGlink binds ONE
 * intent pool per channel, so the probe has to pick one tier of that list -- and it picks
 * 0x2000: the SEE indications this channel carries (sns_client_report_ind, up to a 0x0022 jumbo
 * body) do not fit in 2 KiB, and a remote RX_INTENT_REQ bigger than our pool is refused
 * outright, which is exactly the "no" that starved the S3-1 device round. 8 KiB x 4 = 32 KiB of
 * static .bss (the 0x2000 tier's own count is 3; the fourth keeps one intent free while a
 * report is being consumed). DaguSlpiProbe.cpp sizes gIntentStorage from these two macros. */
#define DAGU_SLPI_GLINK_INTENT_BYTES  0x2000u
#define DAGU_SLPI_GLINK_INTENT_COUNT  4u
#define DAGU_SLPI_GLINK_INTENT_TOTAL  (DAGU_SLPI_GLINK_INTENT_BYTES * DAGU_SLPI_GLINK_INTENT_COUNT)
#define DAGU_SLPI_GLINK_DT_INTENTS    3u

/* ---- 7. QRTR ----------------------------------------------------------------------------- */
/* qrtr_alloc_local() hands out node ids from 1; the AP is the first one in this tree. */
#define DAGU_SLPI_QRTR_LOCAL_NODE     1u
/* SNS_REG_SVC: the SEE registry service. If the SSC's NEW_SERVER list does not carry it, the
 * SUID list cannot be resolved the way S3-1 would need it. */
#define DAGU_SLPI_QRTR_SERVICE_REG    400u
#define DAGU_SLPI_QRTR_SERVICES       64u
#define DAGU_SLPI_QRTR_TYPES          12u /* QCOM_QRTR_TYPE_COUNT */

/* ---- 7b. S3-1 Wave 2: the SEE (Sensors Execution Environment) probe ---------------------- */
/* The six physical sensors this board's SSC actually carries (S0-D FDT walk, design.md §1.2):
 * LSM6DSO (accel + gyro), AK0991x (mag), TCS3701 (ambient light + proximity) and the BARO
 * pressure channel. The order is frozen because it is the order of `sensors_slpi_test.cpp`'s
 * expectations and of the SUID lookup transaction ids (txnId = 1..6 = kind + 1). */
typedef enum {
    DaguSlpiSeeAccel = 0,        /* "accel"          */
    DaguSlpiSeeGyro = 1,         /* "gyro"           */
    DaguSlpiSeeMag = 2,          /* "mag"            */
    DaguSlpiSeeAmbientLight = 3, /* "ambient_light"  */
    DaguSlpiSeeProximity = 4,    /* "proximity"      */
    DaguSlpiSeePressure = 5,     /* "pressure"       */
    /* S3-3: the rear (world-facing) ambient-light part -- the Rohm BU27030 the SSC owns behind
     * its own driver. It is NOT `ambient_light`: that name is the TCS3701 on the front, and this
     * board's SSC registers the rear one under one of several Xiaomi data types (see the alias
     * table on dagu_slpi_see_kind_of_name), which is why its lookup is a probe rather than one
     * fixed query. Appended after `pressure` so 0..5 keep their frozen numbers and their
     * txnId = kind + 1 wire order. */
    DaguSlpiSeeRearAls = 6,      /* "rear_als"       */
    DaguSlpiSeeKindCount = 7
} DaguSlpiSeeSensorKind;

/* The channel array's dimension, as a macro so a C caller needs no cast. */
#define DAGU_SLPI_SEE_KINDS           7u
/* The 5 candidate `data_type` strings the SSC may have registered the BU27030 under, and the
 * transaction-id band their lookups ride in. 20+i keeps them clear of the 1..7 physical band and
 * of the self test (100) / registry (200) bands, so one log line always names its owner. */
#define DAGU_SLPI_SEE_REAR_ALS_ALIASES 5u
#define DAGU_SLPI_SEE_REAR_ALS_TXN    20u
/* The QMI report body the decoder copies into: QcomQmiSnsInd is a little under 300 bytes and
 * a probe's indicator can arrive at 10 Hz, so the decode output lives in one static POD instead
 * of on a kernel stack (see gSeeIndPb in DaguSlpiProbe.cpp). 1200 is the frozen size. */
#define DAGU_SLPI_SEE_IND_BYTES       1200u
/* One QRTR DATA frame of ours: 32-byte header + a QMI request that never exceeds ~128 bytes,
 * rounded up to the 4-byte wire boundary. 384 is the frozen size (never the 64-byte gTxFrame,
 * which is shared with the 52-byte control frames). */
#define DAGU_SLPI_SEE_TX_BYTES        384u
/* The client port the six SUID lookups go out on: one session, six questions, one DEL_CLIENT. */
#define DAGU_SLPI_SEE_PORT_SUID       0x1001u
/* One client port per subscribed sensor: port = base + kind, so an indicator's dstPort says
 * which channel it belongs to even when the event omits its SUID. */
#define DAGU_SLPI_SEE_PORT_CLIENT_BASE 0x1010u
/* The 2.5 s trial-capture window S3-1 Wave 2 asks for: long enough for 10 Hz to deliver
 * samples, short enough that the console callback is not the thing that decides the deadline
 * (the round runs on its own kernel thread). */
#define DAGU_SLPI_SEE_COLLECT_MS      2500u
/* --- the client handshake, in libssc's order (libssc-sensor.c:606-650) --------------------
 * libssc does NOT ask for a data type right after the client is created. It asks for the
 * "registry" pseudo-sensor once per 500 ms (registry-only lookup: includeDefaultOnly = TRUE and
 * defaultOnly = TRUE, which is the form that answers with the registry's own SUID) and only
 * moves on when an indication arrives; the client port stays open across the whole exchange.
 * The port then carries the real lookups on the *same* client id. Sending DEL_CLIENT early --
 * as this probe did after a fixed 1.2 s -- makes qcsi purge its TX queue and disconnect, so
 * every later request is written into a dead session and the round logs silence. */
#define DAGU_SLPI_SEE_REG_TYPE        "registry"
#define DAGU_SLPI_SEE_REG_POLL_MS     500u
#define DAGU_SLPI_SEE_REG_POLLS       16u    /* 16 x 500 ms = the 8 s libssc allows */
#define DAGU_SLPI_SEE_QUERY_MS        150u   /* between two lookups on the same port */
#define DAGU_SLPI_SEE_IND_WAIT_MS     2000u  /* tail wait for the 768/769 indications */
/* Bounded event array: one report indication carries at most a handful of events. */
#define DAGU_SLPI_SEE_EVENTS          16u
/* --- QRTR flow control (this is the one that stopped the first device round dead) ---
 * A DATA frame with confirm_rx != 0 is one of the sender's in-flight messages; the receiver has
 * to answer it with a RESUME_TX control packet or the sender's window shrinks by one and never
 * grows back. QRTR_FLOW_CONTROL_LIMIT is 10 in the device's kernel (net/qrtr/qrtr.c), which is
 * exactly what round 1 showed: six DATA frames in round 1, four in round 2, then silence
 * forever (6 + 4 = 10).
 *
 * The type number is QCOM_QRTR_TYPE_RESUME_TX, which is 7 -- NOT 5: 5 is DEL_SERVER, so a
 * "RESUME_TX" sent as type 5 would ask the peer to remove a server entry instead of crediting
 * the flow. Its body is the `client` arm of struct qrtr_ctrl_pkt, not the server arm:
 *
 *     0   cmd = QRTR_TYPE_RESUME_TX
 *     4   client.node   the *receiving* node whose flow is being credited
 *     8   client.port   ... and its port
 *    12   zero
 *    16   zero
 *
 * (Linux qrtr_send_resume_tx() builds exactly those five words.) */
#define DAGU_SLPI_QRTR_FLOW_LIMIT     10u

/* The framework's own `suid` sensor: every Qualcomm SEE firmware carries it, and it answers a
 * sns_suid_req with the SUID_LOOKUP magic (0xabab...). Querying it before the six physical
 * types is the cheapest way to separate "QMI + protobuf + IND all work, the registry is just
 * empty" from "the framework refused the request with an error code". Its transaction id is
 * outside 1..6 so a log line can never be mistaken for a physical type. */
#define DAGU_SLPI_SEE_SELFTEST_TYPE   "suid"
#define DAGU_SLPI_SEE_SELFTEST_TXN    100u
/* The registry polls get their own transaction-id band (200..215), so a log line can never be
 * mistaken for the self test (100) or one of the six physical types (1..6). */
#define DAGU_SLPI_SEE_REG_TXN         200u

/* "service 400 is in the directory but was never announced" -- see dagu_slpi_find_service400().
 * Deliberately not DaguSlpiNoQrtr (-9): the router may be perfectly alive and the registry
 * still absent, and the console has to be able to tell those two apart. */
#define DAGU_SLPI_SEE_NO_SERVICE      (-2)

/* ---- 8. Waits. One round blocks its thread for up to ~12 s on a cold boot. ---------------- */
#define DAGU_SLPI_BOOT_TIMEOUT_MS     5000u /* SMP2P READY, polled every 50 ms */
#define DAGU_SLPI_POLL_MS             50u
#define DAGU_SLPI_QMP_OPEN_MS         2000u
#define DAGU_SLPI_QMP_SEND_MS         1500u
#define DAGU_SLPI_GLINK_OPEN_MS       3000u /* VERSION_ACK + both OPENs */
#define DAGU_SLPI_GLINK_RX_WAIT_MS    1000u /* first QRTR frame after the channel is up */
#define DAGU_SLPI_QRTR_REPLY_MS       2000u /* how long the NEW_LOOKUP answer is watched */
#define DAGU_SLPI_QRTR_POLL_MS        5u

/* ---- 9. Stages and result codes ---------------------------------------------------------- */
enum {
    DaguSlpiStageIdle = 0,
    DaguSlpiStageMapped = 1,
    DaguSlpiStageFirmware = 2,
    DaguSlpiStageSmp2p = 3,
    DaguSlpiStageDoorbells = 4,
    DaguSlpiStageQmp = 5,
    DaguSlpiStageLoaded = 6,
    DaguSlpiStageStarted = 7,
    DaguSlpiStageReady = 8,
    DaguSlpiStageGlink = 9,
    DaguSlpiStageQrtr = 10,
    DaguSlpiStageAnswered = 11,
    DaguSlpiStageDryRun = 12, /* `dryrun`: the preconditions only, no PAS step */
};

enum {
    DaguSlpiOk = 0,
    DaguSlpiArgument = -1, /* null output */
    DaguSlpiBusy = -2,     /* another thread is inside probeRun()/seeRun()/liveRun() */
    DaguSlpiNoKernel = -19,/* this TU was built without the XNU record: no hardware half */
    DaguSlpiNoUfs = -38,   /* native_ufs_part_find/read were not linked in */
    DaguSlpiNoFirmware = -4,
    DaguSlpiNoPas = -5,
    DaguSlpiNoSmp2p = -6,
    DaguSlpiNoSmem = -7,
    DaguSlpiNoGlink = -8,
    DaguSlpiNoQrtr = -9,   /* SSC is up but its IPC router never spoke: verdict B */
    DaguSlpiNoSegment = -10, /* dryrun: an image/slpi.bNN piece is missing or short */
    DaguSlpiTimeout = -110,
};

/* The three answers a real round can give, plus the two a `dryrun` gives. A is the only one
 * that justifies S3-1; the dry-run pair is derived from the preconditions only, because a dry
 * run never loads the image and a C verdict there would be a lie. */
enum {
    DaguSlpiVerdictNone = 0,
    DaguSlpiVerdictA = 1, /* PAS up + SMP2P READY + GLINK up + QRTR frames seen */
    DaguSlpiVerdictB = 2, /* booted but the IPC router is silent/absent: stop here */
    DaguSlpiVerdictC = 3, /* the SLPI never came up: firmware/PAS path unusable */
    DaguSlpiVerdictDryRunPass = 4, /* dryrun: every precondition was met */
    DaguSlpiVerdictDryRunFail = 5, /* dryrun: at least one precondition is missing */
};

/* One NEW_SERVER (or DEL_SERVER) record: the service directory entry as it arrived. */
typedef struct {
    UINT32 service;
    UINT32 instance;
    UINT32 node;
    UINT32 port;
} DaguSlpiService;

/* One sensor's S3-1 Wave 2 probe result, filled by the SUID lookup (Step A) and then by the
 * 2.5 s trial capture (Step B). ``suidCount == 0`` means "this data type has no registered
 * SUID", which is the honest way to say "not on this board" without inventing a channel.
 * The sample values are the pure-integer milli-units QcomSee.h's decoder produces -- no float
 * is ever stored (XNU's -mgeneral-regs-only build forbids FP registers in kernel context). */
typedef struct DaguSlpiSeeChannel {
    UINT8  suidCount;      /* 查到的 SUID 总数（0 表示该传感器不存在或未注册） */
    UINT8  subscribed;     /* 1 = 已发流/on-change 订阅请求 */
    UINT8  lastStatus;     /* 最近一次 SNS_STD_SENSOR_EVENT status (0..3) */
    UINT8  lastCount;      /* 最近样本 float 个数（最多 3 个存 milli） */
    UINT64 suidLow;        /* 第一个发现的 SUID low */
    UINT64 suidHigh;       /* 第一个发现的 SUID high */
    UINT32 sampleCount;    /* 试采窗口内收到的 1025 样本帧数 */
    INT32  lastMilli[3];   /* 最近样本的纯整数毫单位值（accel: mm/s², gyro: mrad/s, mag: mµT,
                            * als: mLux, proximity: mm, pressure: mPa） */
} DaguSlpiSeeChannel;

/* Everything one probe round observed, in step order. */
typedef struct {
    INT32 stage;   /* DaguSlpiStage*, negated when that step failed */
    INT32 rc;      /* 0 when the round completed; otherwise the first failure */
    INT32 verdict; /* DaguSlpiVerdict*, filled at the end (dagu_slpi_verdict) */

    /* ---- 1. firmware through the UFS "modem" FAT32 volume ---- */
    BOOL ufsSymbols;                      /* native_ufs_part_find/read were linked in */
    BOOL fatMounted;
    CHAR8 firmwarePart[DAGU_SLPI_PART_NAME];
    BOOL mdtFound;
    INT32 mdtRc;                          /* qcom_mdt_parse() */
    UINT32 mdtBytes;
    UINT32 mdtPieces;
    UINT64 mdtRelocSpan;
    BOOL carveoutOk;                      /* the image fits the 47 MiB carveout */
    UINT32 segmentsPresent;               /* slpi.bNN files found and long enough */
    UINT32 segmentsMissing;               /* ... of the .mdt's PT_LOAD pieces, not found */

    /* ---- S3-1: the `dryrun` flag and the shared-mailbox findings ---- */
    BOOL dryRun;                          /* this record is a dryrun: no PAS step ran */
    BOOL smemPartitionOk;                 /* the APPS <-> SSC (host 3) partition was published */
    BOOL smemSmp2pOut;                    /* item 430 ("master-kernel") exists */
    BOOL smemGlinkDesc;                   /* item 478 (FIFO descriptor) exists */
    BOOL smemGlinkTx;                     /* item 479 (our FIFO) exists */
    BOOL smemGlinkRx;                     /* item 480 (the SSC's FIFO) exists */
    BOOL smemSmp2pIn;                     /* item 481 ("slave-kernel") exists */
    BOOL qmpShared;                       /* AOSS QMP was already open (ADSP owns it): no re-init */

    /* ---- 1. the four PAS steps ---- */
    UINT64 metaBytes;
    UINT64 metaPa;
    INT32 pasInitRc;                      /* PAS_INIT_IMAGE */
    INT32 pasMemRc;                       /* PAS_MEM_SETUP */
    INT32 pasAuthRc;                      /* PAS_AUTH_AND_RESET */
    UINT32 pasMemSetupBytes;
    UINT32 segmentsLoaded;
    UINT64 segmentBytes;
    BOOL carveoutUnmapped;                /* released before AUTH, the load-bearing rule */

    /* ---- 2. APPS <-> SSC SMP2P ---- */
    INT32 smp2pRc;
    BOOL smp2pOutReady;
    UINT32 smp2pOutOffset;
    UINT32 smp2pOutSize;
    UINT32 smp2pInOffset;
    UINT32 smp2pInSize;
    BOOL smp2pReady;                      /* "slave-kernel" READY (bit1) was seen */
    BOOL smp2pFatal;                      /* ... FATAL (bit0) */
    BOOL smp2pUnvote;                     /* ... proxy-unvote (bit2) */
    BOOL smp2pStopAck;                    /* ... stop-ack (bit3) */
    UINT32 smp2pBits;                     /* the last value read */
    UINT32 pollRounds;
    UINT32 readyMs;                       /* PAS auth -> READY */
    BOOL crashPresent;
    UINT32 crashSize;
    CHAR8 crashReason[DAGU_SLPI_CRASH_TEXT + 1u];

    /* ---- 3. the SMEM GLINK items ---- */
    BOOL glinkItemsFound;
    UINT32 smemGlinkDescOff, smemGlinkDescSize;
    UINT32 smemGlinkTxOff, smemGlinkTxSize;
    UINT32 smemGlinkRxOff, smemGlinkRxSize;

    /* ---- 4. GLINK "IPCRTR" ---- */
    BOOL glinkOpened;                     /* qcom_glink_init + the channel were accepted */
    UINT32 glinkVersionAcked;
    UINT32 glinkOpenAcked;
    UINT32 glinkRemoteOpen;
    UINT32 glinkUp;
    UINT32 glinkLcid;
    UINT32 glinkRcid;
    UINT32 glinkTxPackets;
    UINT32 glinkRxPackets;
    UINT32 glinkRxBytes;
    UINT32 glinkDropped;
    UINT32 glinkIntentRefused;            /* RX_INTENT_REQ we answered "no" to            */
    UINT32 glinkLastIntentReqSize;        /* ... and the size of the last such request    */

    /* ---- 5. the raw QRTR frames ---- */
    UINT32 qrtrFrames;                    /* frames decoded, of any type */
    UINT32 qrtrBytes;
    UINT32 qrtrBadFrames;                 /* truncated / bad version / bad length */
    UINT32 qrtrTypeCount[DAGU_SLPI_QRTR_TYPES];
    UINT32 qrtrHello;
    UINT32 qrtrNewServer;
    UINT32 qrtrDelServer;
    UINT32 qrtrDelClient;
    UINT32 qrtrResumeTx;
    UINT32 qrtrNewLookup;
    UINT32 qrtrDelLookup;
    UINT32 qrtrData;
    UINT32 helloNode;                     /* the remote node id, from its HELLO */
    UINT32 helloPort;
    UINT32 remoteNode;                    /* the node we address our answers to */
    UINT32 remotePort;
    UINT32 serviceCount;
    BOOL serviceOverflow;
    DaguSlpiService service[DAGU_SLPI_QRTR_SERVICES];
    BOOL sawService400;                   /* NEW_SERVER with service == 400 (0x190) */

    /* ---- 6. the answers we sent ---- */
    BOOL helloReplySent;
    BOOL newLookupSent;
    UINT32 newLookupService;
    UINT32 repliesSeen;                   /* frames that arrived inside the reply window */
    BOOL replyWithinWindow;
    UINT32 replyWaitMs;

    /* ---- RPMh: the two ARC rails the SSC rides on (lcx.lvl + lmx.lvl) ---- */
    INT32 rpmhRc;                         /* QueryResource / VoteArcBatch / ClearClientVotes */
    BOOL rpmhCmdDbReady;                  /* the AOP database described both rails */
    BOOL rpmhVoted;                       /* a TURBO batch landed through RpmhClient::kSlpi */
    BOOL rpmhReleased;                    /* ... and the column was dropped again */
    INT32 rpmhReleaseRc;                  /* ClearClientVotes(kSlpi) result */
    UINT32 rpmhLmxLevel;                  /* the corner the ARC table holds for lmx.lvl */
    UINT32 rpmhLcxLevel;                  /* ... for lcx.lvl */
    UINT32 rpmhLmxVote;                   /* the corner the SSC asked lmx.lvl for */
    UINT32 rpmhLcxVote;                   /* ... for lcx.lvl */

    UINT32 elapsedMs;

    /* ---- 7. S3-1 Wave 2: the SEE client (sensor.slpi see) ---- */
    BOOL   seeRan;                        /* this record went through the SEE probe */
    INT32  seeRc;                         /* 0, DAGU_SLPI_SEE_NO_SERVICE, or the failed rc */
    UINT32 seeNode;                       /* service 400's node, from service[] (9 on device)  */
    UINT32 seePort;                       /* ... and its port (11 on device)                   */
    UINT32 seeReqSent;                    /* QMI requests handed to qcom_glink_send()          */
    UINT32 seeRespRx;                     /* SNS_CLIENT_RESP_V01 (msg 0x0020, flag RESP)       */
    UINT32 seeRespErr;                    /* ... of those, result/error non-zero               */
    UINT32 seeIndRx;                      /* SNS_CLIENT_REPORT_IND_V01 (0x0021/0x0022)         */
    UINT32 seeEventRx;                    /* sns_client_event_msg entries decoded, total       */
    UINT32 seeErrorEvents;                /* SNS_STD_ERROR_EVENT (msg 130)                    */
    UINT32 seeLastSnsResult;              /* sns_result (TLV 0x11) of the last RESP carrying one */
    UINT32 seeResumeTx;                   /* RESUME_TX frames sent to credit confirm_rx flows  */
    UINT64 seeClientId;                   /* the last client_id the DSP handed back            */
    UINT32 seeDiscoveryDone;              /* SUID_DISCOVERY_DONE (event msg 769) seen          */
    DaguSlpiSeeChannel see[DAGU_SLPI_SEE_KINDS];
} DaguSlpiProbeState;

/* The C++ spelling the .cpp uses for the SSC's IPCC client. It sits outside the extern "C"
 * block because it is a C++ constant, and next to the C macro above so the two cannot drift. */

/* ---------------------------------------------------------------------------------------------
 * Pure helpers. The host suite drives every branch of these; DaguSlpiProbe.cpp is the only
 * caller on device.
 * ------------------------------------------------------------------------------------------- */

/* The device the SEE client has to address: the first service 400 (SNS_REG_SVC) entry of the
 * directory the name service announced. Never 9:11 hard-coded -- those happens to be this
 * board's numbers (S3-0 recorded "400:1 @ node=9 port=11"), but the directory is the only
 * authority and a second board will publish different ones. Returns 0 and both outputs on a
 * hit, DAGU_SLPI_SEE_NO_SERVICE (-2) when the directory holds no usable 400 entry, or
 * DaguSlpiArgument (-1) for a null state. The outputs are written only on a hit. */
static inline INT32 dagu_slpi_find_service400(const DaguSlpiProbeState *state, UINT32 *nodeOut,
                                              UINT32 *portOut)
{
    UINT32 i;
    if (state == 0) return DaguSlpiArgument;
    for (i = 0; i < state->serviceCount && i < DAGU_SLPI_QRTR_SERVICES; ++i) {
        const DaguSlpiService *svc = &state->service[i];
        if (svc->service != DAGU_SLPI_QRTR_SERVICE_REG) continue;
        /* A node 0 / port 0 entry is a placeholder the router can announce before the service
         * binds; it is not addressable, so it is not a hit. */
        if (svc->node == 0u || svc->port == 0u) continue;
        if (nodeOut != 0) *nodeOut = svc->node;
        if (portOut != 0) *portOut = svc->port;
        return 0;
    }
    return DAGU_SLPI_SEE_NO_SERVICE;
}

/* "accel", "gyro", "mag", "ambient_light", "proximity", "pressure", "rear_als"; "?" outside the
 * seven. The first six strings are the *query* names S3-1 sends, so they must never change; the
 * seventh is a label only -- the rear part is looked up through its Xiaomi aliases below. */
static inline const CHAR8 *dagu_slpi_see_kind_name(UINT32 index)
{
    switch (index) {
    case DaguSlpiSeeAccel: return "accel";
    case DaguSlpiSeeGyro: return "gyro";
    case DaguSlpiSeeMag: return "mag";
    case DaguSlpiSeeAmbientLight: return "ambient_light";
    case DaguSlpiSeeProximity: return "proximity";
    case DaguSlpiSeePressure: return "pressure";
    case DaguSlpiSeeRearAls: return "rear_als";
    default: return "?";
    }
}

/* Case-insensitive EXACT equality over the ASCII alphabet. Exact, not prefix: the rear part's
 * aliases ("ambient_light_back", "back_lux", ...) all begin with a name that is itself a valid
 * channel ("ambient_light", ""), and a prefix match would have handed every one of them to the
 * front TCS3701 -- the two parts would then share one channel and the rear stream would be
 * discarded as a duplicate. Returns TRUE only when both strings ended together. */
static inline BOOL dagu_slpi_see_name_eq(const CHAR8 *a, const CHAR8 *b)
{
    UINTN i = 0u;
    if ((a == 0) || (b == 0)) return (BOOL)0;
    for (;;) {
        CHAR8 x = a[i];
        CHAR8 y = b[i];
        if (x >= 'A' && x <= 'Z') x = (CHAR8)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (CHAR8)(y - 'A' + 'a');
        if (x != y) return (BOOL)0;
        if (x == '\0') return (BOOL)1;
        ++i;
    }
}

/* The reverse mapping, used to turn a sns_suid_event's data_type into a channel index. The
 * comparison is case-insensitive and **exact** (see dagu_slpi_see_name_eq): -1 when the name
 * matches none of the seven data types or of the rear ALS aliases.
 *
 * The alias table is deliberately tried last, and it never contains a string that is also an
 * exact channel name, so `ambient_light` still resolves to the front part and
 * `ambient_light_back` to the rear one. A firmware that appends an instance suffix
 * ("accel_1") is no longer matched on purpose: an unreachable suffix and a *different* part
 * must not be the same answer. */
static inline INT32 dagu_slpi_see_kind_of_name(const CHAR8 *name)
{
    UINT32 kind;
    if (name == 0) return -1;
    for (kind = 0u; kind < DAGU_SLPI_SEE_KINDS; ++kind) {
        if (dagu_slpi_see_name_eq(name, dagu_slpi_see_kind_name(kind))) return (INT32)kind;
    }
    /* The Xiaomi SEE data types the BU27030 has been registered under. Constant-initialised, so
     * this table contributes no static constructor. */
    {
        static const CHAR8 *const kRearAlsAliases[DAGU_SLPI_SEE_REAR_ALS_ALIASES] = {
            "back_lux", "ambient_light_back", "bu27030_back", "rear_ambient_light", "light_back"
        };
        UINT32 i;
        for (i = 0u; i < DAGU_SLPI_SEE_REAR_ALS_ALIASES; ++i) {
            if (dagu_slpi_see_name_eq(name, kRearAlsAliases[i])) {
                return (INT32)DaguSlpiSeeRearAls;
            }
        }
    }
    return -1;
}

/* The wire length of one QRTR DATA frame carrying `qmiLen` bytes of QMI: the 32-byte header
 * plus the payload rounded UP to the 4-byte boundary, exactly what Linux' net/qrtr/qrtr.c does
 * (`len = ALIGN(len, 4)`; qrtr_endpoint_post() refuses anything else). The tail bytes are
 * zero-filled by the sender, and nothing downstream reads them as payload. */
static inline UINT32 dagu_slpi_see_wire_len(UINT32 qmiLen)
{
    return (UINT32)32u + ((qmiLen + 3u) & ~3u);
}

/* Zeroes the whole record and sets the few non-zero defaults (stage idle, rc DaguSlpiNoKernel
 * is NOT set here -- a caller that never ran must be able to tell, so rc starts at 0 and the
 * getter reports the stage). */
static inline VOID dagu_slpi_state_init(DaguSlpiProbeState *state)
{
    UINT8 *raw;
    UINTN left;
    if (state == 0) return;
    /* Byte-wise: no C++ value-initialisation in a header both languages include, and no
     * memset() dependency. Every member is an integer, so all-zero is a legal value. */
    raw = (UINT8 *)state;
    left = sizeof(*state);
    while (left-- != 0u) raw[left] = 0u;
    state->stage = DaguSlpiStageIdle;
    state->verdict = DaguSlpiVerdictNone;
}

/* Records one service directory entry. An exact duplicate is counted once (the name service
 * re-announces), a different port for the same service is a second entry (re-registration).
 * Returns 0 when recorded, 1 when it was already there, -1 when the table is full (and sets
 * serviceOverflow), -2 on a null state. */
static inline INT32 dagu_slpi_note_service(DaguSlpiProbeState *state, UINT32 service,
                                           UINT32 instance, UINT32 node, UINT32 port)
{
    UINT32 i;
    if (state == 0) return -2;
    if (service == DAGU_SLPI_QRTR_SERVICE_REG) state->sawService400 = 1;
    for (i = 0; i < state->serviceCount && i < DAGU_SLPI_QRTR_SERVICES; ++i) {
        if (state->service[i].service == service && state->service[i].instance == instance &&
            state->service[i].node == node && state->service[i].port == port) {
            return 1;
        }
    }
    if (state->serviceCount >= DAGU_SLPI_QRTR_SERVICES) {
        state->serviceOverflow = 1;
        return -1;
    }
    state->service[state->serviceCount].service = service;
    state->service[state->serviceCount].instance = instance;
    state->service[state->serviceCount].node = node;
    state->service[state->serviceCount].port = port;
    state->serviceCount++;
    return 0;
}

/* TRUE when the service directory holds `service` (any instance/port). */
static inline BOOL dagu_slpi_has_service(const DaguSlpiProbeState *state, UINT32 service)
{
    UINT32 i;
    if (state == 0) return 0;
    for (i = 0; i < state->serviceCount && i < DAGU_SLPI_QRTR_SERVICES; ++i) {
        if (state->service[i].service == service) return 1;
    }
    return 0;
}

/* Counts one decoded frame: the type histogram first (a type outside the table is counted in
 * qrtrFrames only, never written out of bounds), then the per-type tallies. */
static inline VOID dagu_slpi_note_frame(DaguSlpiProbeState *state, UINT32 type)
{
    if (state == 0) return;
    state->qrtrFrames++;
    if (type < DAGU_SLPI_QRTR_TYPES) state->qrtrTypeCount[type]++;
    switch (type) {
    case 1u: state->qrtrData++; break;          /* QCOM_QRTR_TYPE_DATA */
    case 2u: state->qrtrHello++; break;         /* HELLO */
    case 4u: state->qrtrNewServer++; break;     /* NEW_SERVER */
    case 5u: state->qrtrDelServer++; break;     /* DEL_SERVER */
    case 6u: state->qrtrDelClient++; break;     /* DEL_CLIENT */
    case 7u: state->qrtrResumeTx++; break;      /* RESUME_TX */
    case 10u: state->qrtrNewLookup++; break;    /* NEW_LOOKUP */
    case 11u: state->qrtrDelLookup++; break;    /* DEL_LOOKUP */
    default: break;
    }
}

/* The A/B/C verdict, derived from the instruments and nothing else:
 *
 *   C  the boot path failed: a PAS step refused, the SSC never published READY, or it
 *      published FATAL. Nothing above the remote can work, so S3-1 must not start.
 *   A  PAS clean, READY seen, GLINK up, and the SSC's IPC router actually spoke: at least one
 *      QRTR frame plus a HELLO or a NEW_SERVER (the two frames that mean a live router with a
 *      service directory). This is the only case that justifies the SEE client.
 *   B  everything below QRTR worked but the router stayed silent or never opened the channel.
 *      That is the "booted, but the sensor stack is not reachable this way" answer, and it is
 *      the branch S3-0 exists to detect before S3-1 invests in a client.
 */
static inline INT32 dagu_slpi_verdict(const DaguSlpiProbeState *state)
{
    BOOL pasOk;
    if (state == 0) return DaguSlpiVerdictNone;
    /* A dry run never calls a PAS step, so its instruments are absent by construction and the
     * A/B/C rule below would always answer C. It reports its own precondition verdict instead:
     * the firmware, the segments, the SMEM items and the RPMh test all passed, or not. */
    if (state->dryRun != 0) {
        return (state->rc == 0) ? DaguSlpiVerdictDryRunPass : DaguSlpiVerdictDryRunFail;
    }
    pasOk = (state->pasInitRc == 0) && (state->pasMemRc == 0) && (state->pasAuthRc == 0) &&
            (state->segmentsLoaded > 0u);
    if (!pasOk || !state->smp2pReady || state->smp2pFatal) return DaguSlpiVerdictC;
    if (state->glinkUp != 0u && state->qrtrFrames > 0u &&
        (state->qrtrHello > 0u || state->qrtrNewServer > 0u)) {
        return DaguSlpiVerdictA;
    }
    return DaguSlpiVerdictB;
}

/* "A (qrtr alive)", "B (silent)", "C (boot failed)"; "NONE" before a round. Never null. */
static inline const CHAR8 *dagu_slpi_verdict_name(INT32 verdict)
{
    switch (verdict) {
    case DaguSlpiVerdictA: return "A (slpi up, ipcrtr alive)";
    case DaguSlpiVerdictB: return "B (slpi up, no ipcrtr)";
    case DaguSlpiVerdictC: return "C (slpi did not come up)";
    case DaguSlpiVerdictDryRunPass: return "D (dryrun preconditions met)";
    case DaguSlpiVerdictDryRunFail: return "E (dryrun preconditions missing)";
    default: return "NONE";
    }
}

/* The corner to ask lcx.lvl/lmx.lvl for, given the AOP's level table: the first entry at or
 * above DAGU_SLPI_RPMH_TURBO_LEVEL, else the table's top corner (a board whose proxy-voter
 * ceiling sits under TURBO still votes its ceiling, exactly what DaguAdspLoad.cpp does). The
 * caller hands the result to VoteArcBatch, which maps it back to the index the wire carries;
 * a level above the whole table would be refused there, so the fallback is the top, never a
 * clamp beyond it. Returns 0 for a resource with no level table: such a rail cannot be voted
 * through the ARC path at all, and 0 keeps the caller's "index 0 is the off vote" rule. */
static inline UINT32 dagu_slpi_vote_level(const UINT16 *levels, UINT32 count)
{
    UINT32 i;
    UINT32 top;
    if (levels == 0 || count == 0u) return 0u;
    top = levels[0];
    for (i = 0u; i < count; ++i) {
        if (levels[i] >= DAGU_SLPI_RPMH_TURBO_LEVEL) return levels[i];
        if (levels[i] > top) top = levels[i];
    }
    return top;
}

/* The QMP load_state text is a compile-time constant; this accessor keeps the .cpp from
 * spelling it a second time (and the host test can pin it). */
static inline const CHAR8 *dagu_slpi_qmp_load_state(VOID)
{
    return DAGU_SLPI_QMP_LOAD_STATE;
}
#ifdef __cplusplus
}

/* The SSC's IPCC client column, C++ spelling. Every engine in this tree that rings a doorbell
 * writes `client << 16 | signal`; naming the column once here is what keeps the probe from
 * borrowing QcomScm.h's AOP/LPASS ids by accident. */
constexpr UINT32 kDaguSlpiIpccClientSsc = DAGU_SLPI_IPCC_CLIENT_SSC;
#endif
#endif /* DAGU_SLPI_CORE_H */
