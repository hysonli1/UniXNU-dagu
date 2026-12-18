/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) SLPI/SSC: the internal surface shared by the four SLPI TUs.
 *
 * DaguSlpiProbe.cpp used to be one 3,455-line translation unit: the whole S3-0 transport, the
 * RPMh boot staging, the S3-1 SEE client and the S3-2 live stream in one object. That is one
 * compile unit too many for a file whose stack discipline, cache modes and link gate all have
 * to be read at once, and it made every S3-2 change recompile the PAS loader. The split is by
 * *ownership*, not by line count:
 *
 *   DaguSlpiTransport.cpp   MMIO windows, SMEM/TCSR/IPCC, the UFS FAT + MDT/PAS image load,
 *                           SMP2P/crash text, the AOSS QMP mailbox, the one QcomGlink
 *                           ("IPCRTR" + FastRPC), its link gate, the QRTR HELLO/NEW_LOOKUP
 *                           answers and pump(). It is the only TU that maps a window or rings
 *                           a doorbell.
 *
 *   DaguSlpiBoot.cpp        the RPMh ARC vote and the S3-0 round: probeLocked() decomposed
 *                           into one helper per DaguSlpiStage* seam, probeRun() (the gBusy
 *                           latch) and probeThread() (the async entry the console uses).
 *
 *   DaguSlpiSee.cpp         the SEE/QMI client: the SUID sweep, the one-shot round, the
 *                           resident live stream, the unit bridge into DaguSensorHub.
 *
 *   DaguSlpiProbe.cpp       the public entry points of DaguSlpiProbe.h, the host (no XNU
 *                           record) half, and dagu_slpi_emit_status() -- the `sensor.slpi`
 *                           text, so the console command lives next to the record it prints
 *                           instead of in the hub.
 *
 * Everything below is internal to the four TUs: it is a C++ namespace, not extern "C", so the
 * module's export surface stays exactly the public header's. The kernel guard is derived once
 * here (the XNU record always carries -DKERNEL; a host TU never does), which is the same switch
 * DaguSlpiCore.h's callers already use.
 *
 * Stack discipline (the 16 KiB XNU thread-stack rule this driver already tripped): the 1,808-byte
 * DaguSlpiProbeState lives in .bss (gState published, gWorkState in flight), never in a frame,
 * and no helper here copies it. Every declaration below takes a pointer to it for that reason.
 *
 * Zero static constructors: every file-scope object in the four TUs is a zero-initialised POD,
 * so the objects contribute nothing to __DATA,__mod_init_func (the archive gate enforces
 * --allow-slots 0 per TU).
 */
#ifndef DAGU_SLPI_INTERNAL_H
#define DAGU_SLPI_INTERNAL_H

#include "types.h"
#include "DaguSlpiCore.h"

#if defined(KERNEL) && !defined(DAGU_SLPI_KERNEL)
#define DAGU_SLPI_KERNEL 1
#endif

#if defined(DAGU_SLPI_KERNEL)

#include "mmio/DaguMmio.h" /* package/core/Common/mmio: windows, barriers, cache modes */
#include "time/DaguTime.h" /* package/core/Common/time: daguMs() */
#include "QcomSmem.h"      /* package/soc/Qcom/ipc: the SMEM TOC/partition/item reader */
#include "QcomSmp2p.h"     /* ... and the SMP2P item layout */
#include "QcomGlink.h"     /* ... and the GLINK transport (one link, two channels) */
#include "scm/QcomMdt.h"   /* package/soc/Qcom/scm: QcomMdtImage, the parsed .mdt */
#include "fs/DaguFatFs.h"  /* package/core/Common/fs: DaguFatVolume/DaguFatFile */

#include <kern/thread.h> /* wait_result_t: the kernel_thread_start callback shape */

/* The live stream's three-state latch. See DaguSlpiProbe.cpp's dagu_slpi_live_*() and
 * DaguSlpiSee.cpp's slpiLiveRun(). A single word, so a start/stop pair is one CAS each and no
 * store can be lost between "the flag was raised" and "the thread cleared it". */
#define DAGU_SLPI_LIVE_IDLE     0u
#define DAGU_SLPI_LIVE_RUNNING  1u
#define DAGU_SLPI_LIVE_STOPPING 2u

namespace dagu_slpi_internal {

/* ============================================================================================
 * 1. The record and the latches (defined in DaguSlpiProbe.cpp)
 * ============================================================================================ */

/* gState is the published copy `sensor.slpi` reads, gWorkState the record a round in flight is
 * filling. They are separate on purpose: the GLINK receive callback writes through gActiveState
 * *during* a round, and publishing by assignment at the end of the round is what makes the
 * console read a whole record instead of a half-updated one. */
extern DaguSlpiProbeState gState;
extern DaguSlpiProbeState gWorkState;
extern DaguSlpiProbeState *gActiveState;

/* gBooted latches the PAS half (a second PAS_AUTH_AND_RESET over a running SLPI is refused by
 * the secure world); gBusy serialises the rounds; gRunning is the "a probe thread exists"
 * latch so a thread that failed to start never looks like a round that failed. */
extern volatile UINT32 gBooted;
extern volatile UINT32 gBusy;
extern volatile UINT32 gRunning;
extern volatile UINT32 gAsyncDryRun;
extern volatile UINT32 gAsyncSee;

/* The record the receive callback writes: the round's own record while it runs, the published
 * one otherwise. */
DaguSlpiProbeState *activeState(VOID);

/* ============================================================================================
 * 2. Transport (DaguSlpiTransport.cpp)
 * ============================================================================================ */

/* Step 1 of the round: SMEM and the TCSR mutex always, IPCC and the AOSS QMP only for a real
 * round. Returns 0 or -12; the caller owns the failAt()/stage bookkeeping. */
INT32 mapWindows(BOOL dryRun);

/* The transport's long-lived views. The boot round and the SEE client read them rather than each
 * keeping a copy: there is exactly one SMEM window, one host-3 partition view and one mounted
 * FAT volume per boot, and every item lookup goes through these. The round is their only writer
 * (the SEE client is a reader), which is what gBusy serialises. */
extern DaguMmioWindow gSmemWindow;
extern QcomSmem gSmem;
extern QcomSmemPartition gPart;
extern QcomSmp2p gSmp2p;
extern DaguFatVolume gVolume;
extern QcomMdtImage gMdt;

/* TRUE when package/drivers/UfsDisk's partition reader is in this kernel image. */
BOOL ufsSymbolsAvailable(VOID);

INT32 smemItem(UINT16 item, UINT32 *offset, UINT32 *size);
INT32 smemEnsure(UINT16 item, UINT32 bytes);

/* Send-side IPCC only: the SSC's column (client 4), GLINK on signal 0, SMP2P on signal 2. */
VOID ipccRing(UINT32 client, UINT32 signal);

/* "image/slpi.bNN" with the two DECIMAL program-header digits. FALSE when the name would not
 * fit `cap` (daguFirmwareFormatSegmentPath's rule: never truncate to a wrong file). */
BOOL segmentPath(UINT32 index, CHAR8 *path, UINT32 cap);

/* Mounts the first of modem_a/modem/modem_b that carries image/slpi.mdt and parses its program
 * headers. Fills the record's firmware/segment/PAS-precondition group. */
INT32 loadFirmwareHeaders(DaguSlpiProbeState *out);

/* The four PAS steps through qcomPasLoad() with kQcomPasAdspPolicy. */
INT32 loadImage(DaguSlpiProbeState *out);
INT32 pasStageFor(INT32 status);

/* Item 481 "slave-kernel" of the host-3 partition: 1 on a hit, 0 when it does not exist (yet). */
INT32 smp2pSlaveBits(DaguSlpiProbeState *out, UINT32 *bits);

/* Item 424 (SLPI crash reason, global partition), sanitised to printable ASCII. */
BOOL readCrashReason(DaguSlpiProbeState *out);

/* The AOSS QMP load_state mailbox: adopts a channel somebody else already opened (the ADSP
 * path), otherwise one handshake and one message. Best effort by contract. */
INT32 qmpLoadState(DaguSlpiProbeState *out);

/* One link-service pass: binds the SSC's RX FIFO as soon as it exists, then one
 * qcom_glink_poll(). Never waits -- pump() is what waits. */
INT32 glinkService(VOID);

/* One message on "IPCRTR", retrying across QcomGlinkAgain with a serviced link between tries. */
INT32 glinkSend(const UINT8 *frame, UINT32 bytes);

/* One raw send, no gate, no poll, no retry: the RESUME_TX credit path, whose two callers are
 * the receive callback (inside the gate) and glinkService() itself. */
INT32 glinkSendOnce(const UINT8 *frame, UINT32 bytes);

/* Step 9: opens/reuses "IPCRTR" on the one link, waits for it to come up and records the
 * counters. Returns 0 or DaguSlpiNoGlink (the two failure branches keep the original record
 * semantics: verdict+elapsed set, rc untouched). */
INT32 glinkOpen(DaguSlpiProbeState *out, UINT32 startedMs);

/* The link counters as one snapshot. Deliberately gate-free, like the original call sites: a
 * counter read may be one frame stale and never blocks a streaming loop. */
VOID glinkStats(QcomGlinkStats *out);

/* TRUE while the "IPCRTR" channel reports up (the live stream's link-health input). */
BOOL channelUp(VOID);

VOID sendHello(UINT32 dstNode);
VOID sendNewLookup(UINT32 dstNode, UINT32 service);

/* The one bounded wait in this driver: poll the link until `timeoutMs` expires, `stopPred`
 * says stop, or (with wantFrames) a frame arrives. `stepMs` is the poll cadence: the boot and
 * probe paths keep DAGU_SLPI_QRTR_POLL_MS (5 ms, they are bounded and short), the resident
 * live stream passes kLivePollStepMs (20 ms) so a running sensor costs 50 wakeups/s instead of
 * 200 and a stop request is noticed within one step. */
VOID pump(UINT32 timeoutMs, BOOL wantFrames, UINT32 stepMs = DAGU_SLPI_QRTR_POLL_MS,
          BOOL (*stopPred)(VOID) = nullptr);

/* Set by glinkReceive()/probeLocked(): "a frame arrived", "the remote said HELLO", "the remote
 * announced a server", and "frames arriving now count as answers to our NEW_LOOKUP". */
extern volatile UINT32 gQrtrSeen;
extern volatile UINT32 gHelloSeen;
extern volatile UINT32 gServerSeen;
extern volatile UINT32 gReplyWindow;

/* ============================================================================================
 * 3. SEE (DaguSlpiSee.cpp)
 * ============================================================================================ */

/* One decoded QRTR DATA body (a QMI message) from the receive callback. */
VOID seeHandleQmi(UINT32 dstPort, const UINT8 *payload, UINT32 size);

/* QRTR flow control: credit one confirmed DATA frame. seeResumeTx remembers the credit when
 * the FIFO had no room; seeFlushResumeTx is the owner's thread trying again. */
VOID seeResumeTx(UINT32 peerNode, UINT32 clientNode, UINT32 clientPort);
VOID seeFlushResumeTx(VOID);

/* The S3-1 one-shot round and the S3-2 resident stream, both on the record the caller owns. */
INT32 seeRun(VOID);
VOID liveThread(VOID *arg, wait_result_t waitResult);

/* The live stream's three-state latch (see DAGU_SLPI_LIVE_*). Defined in DaguSlpiSee.cpp
 * because the stream's own exit path is its last writer. */
extern volatile UINT32 gLiveState;

/* ============================================================================================
 * 4. Boot (DaguSlpiBoot.cpp)
 * ============================================================================================ */

INT32 probeLocked(DaguSlpiProbeState *out);
INT32 probeRun(BOOL dryRun);
VOID probeThread(VOID *arg, wait_result_t waitResult);

/* The observation half of the record, cleared so a re-observation does not keep claiming the
 * boot round's findings. DaguSlpiSee.cpp's seeRun() calls it before re-running the boot round
 * on a link that went away. */
VOID resetObservation(DaguSlpiProbeState *out);

} /* namespace dagu_slpi_internal */

#endif /* DAGU_SLPI_KERNEL */

#endif /* DAGU_SLPI_INTERNAL_H */
