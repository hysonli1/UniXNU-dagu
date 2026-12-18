/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0/S3-1/S3-2: the SLPI/SSC public entry points.
 *
 * DaguSlpiProbe.h is the contract and DaguSlpiCore.h the frozen facts. This translation unit is
 * the *surface*: the four asynchronous starters the console and the boot path call, the state
 * getter, the host (no XNU record) half, and dagu_slpi_emit_status() -- the whole `sensor.slpi`
 * text. The work lives next door:
 *
 *   DaguSlpiTransport.cpp   hardware: windows, SMEM/TCSR/IPCC, FAT/MDT/PAS, SMP2P, AOSS QMP,
 *                           the one QcomGlink and its gate, QRTR answers, pump(), the FastRPC
 *                           bridge.
 *   DaguSlpiBoot.cpp        the RPMh vote and the S3-0 round, one helper per stage.
 *   DaguSlpiSee.cpp         the SEE/QMI client, the one-shot round and the resident live stream.
 *
 * Why the `sensor.slpi` text lives here and not in the hub: the command prints a record this
 * module owns (DaguSlpiProbeState) plus the FastRPC engine's snapshot, so the printer belongs
 * next to the record. The hub keeps only the dispatch and calls dagu_slpi_emit_status() with its
 * own emitter -- the interface inversion that keeps the console text byte-for-byte identical
 * while removing the hub's dependency on this module's internals.
 *
 * Zero static constructors: every file-scope object is a zero-initialised POD (the two published
 * snapshots, the one line buffer, the record and the latches), so this object has no
 * __GLOBAL__sub_I_* and adds nothing to __DATA,__mod_init_func. No floating point (the module
 * compiles with -mgeneral-regs-only), no allocation, no IOKit class -- which is exactly why the
 * host half can answer "this build has no hardware half" for every entry point. */
#include "types.h"
#include "DaguSlpiCore.h"
#include "DaguSlpiProbe.h"
/* The status POD and the engine's accessor. The header is types.h-only on purpose, so the
 * console text can be built (and host-compiled) without linking the engine. */
#include "fastrpc/DaguSlpiFastRpc.h"

/* The XNU record always carries -DKERNEL; a host check compiles only the pure half. One derived
 * switch, the same one DaguRpmhVote.h and DaguAdspLoad.cpp use, keeps the .cpp readable. */
#if defined(KERNEL) && !defined(DAGU_SLPI_KERNEL)
#define DAGU_SLPI_KERNEL 1
#endif

#include "DaguSlpiInternal.h"

/* types.h defines BOOL but deliberately not TRUE/FALSE (EDK2 and IOKit both bring their own). The
 * kernel half gets them from DaguMmio.h; the host half needs the same spelling for the four
 * "no hardware half" answers below, so the guard is the one DaguMmio.h itself uses. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#if !defined(DAGU_SLPI_KERNEL)

/* ---------------------------------------------------------------------------------------------
 * Host / no-hardware half.
 *
 * Everything interesting in this module is MMIO, UFS, SMC and IOKit, so a TU built without the
 * XNU record can only answer "this build has no hardware half" -- loudly, through the same
 * result code the device path uses for "the UFS reader was not linked". The state is still a
 * well-formed record, so a caller that only reads it never trips over a half-made struct.
 *
 * The FastRPC engine's status accessor is a weak definition here for the same reason it is one
 * in the hub: a host build that links this TU without qcom/slpi/fastrpc must still answer
 * "fastrpc not loaded" instead of failing to link.
 * ------------------------------------------------------------------------------------------- */
extern "C" __attribute__((weak)) INT32 dagu_slpi_fastrpc_get_status(DaguSlpiFastRpcStatus *out)
{
    (VOID)out;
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

/* S3-2 Wave 2's live stream has no host form for the same reason: it is one more QRTR/SEE session
 * on the same GLINK FIFO. These three are still defined (not weak imports) so a hosted build that
 * links this TU together with DaguSensorHub.cpp resolves the hub's weak definitions to this
 * "no hardware half" answer instead of a missing symbol. */
INT32 dagu_slpi_live_start(VOID)
{
    return DaguSlpiNoKernel;
}

INT32 dagu_slpi_live_stop(VOID)
{
    return DaguSlpiNoKernel;
}

BOOL dagu_slpi_live_running(VOID)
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

#include "debug/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h> /* kernel_thread_start / thread_deallocate */

namespace dagu_slpi_internal {

/* ---------------------------------------------------------------------------------------------
 * The record, and the latches around it.
 * ------------------------------------------------------------------------------------------- */

/* The published record `sensor.slpi` reads. */
DaguSlpiProbeState gState = {};
/* The record the round in flight is filling, in .bss instead of on a stack.
 *
 * DaguSlpiProbeState is 1,808 bytes. On the kernel stack it was the single largest contributor
 * to the 16 KiB XNU thread-stack overflow that panicked inside `step 6: qcomPasLoad()`
 * (probeThread 2,240 B + probeRun 1,888 B + FrRun 1,408 B + the FAT pair 8,592 B). It is
 * private to whichever round holds gBusy -- the two starters exchange a CAS on gBusy before
 * they touch it, and probeRun()/seeRun()/liveRun() are the only users -- so one file-scope
 * record is exactly as safe as one stack record, and the frame drops to nothing. */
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
    DaguSlpiProbeState *const active = __atomic_load_n(&gActiveState, __ATOMIC_ACQUIRE);

    return (active != nullptr) ? active : &gState;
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

} /* namespace dagu_slpi_internal */

using namespace dagu_slpi_internal;

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */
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

/* S3-2 Wave 2: the resident live stream's starter. Same shape as the two starters above -- claim
 * a latch with one atomic exchange, publish the arguments, start one kernel thread -- but its
 * latch is gLiveState rather than gRunning, because a live stream is not a round: `sensor.slpi`
 * reports the two independently (`live=1` and `running=1` mean different things), and the
 * streaming loop owns gBusy later, for the duration of the stream.
 *
 * The three-state latch is the fix for the lost-stop race the old running-flag + stop-flag pair
 * had: a `stop` landing between the starter's "clear the stop flag" and the thread's first load
 * was erased, and the thread then streamed forever. Here claiming IDLE -> RUNNING *is* the fresh
 * start (there is no separate stop word to clear), and the only two ways out of RUNNING are the
 * thread's own exit to IDLE and a stop's CAS to STOPPING. A start that finds STOPPING (the
 * previous thread is still unwinding) answers Busy, which is the truth. */
INT32 dagu_slpi_live_start(VOID)
{
    thread_t worker = THREAD_NULL;
    kern_return_t created;
    UINT32 expected = DAGU_SLPI_LIVE_IDLE;

    if (__atomic_load_n(&gLiveState, __ATOMIC_ACQUIRE) != DAGU_SLPI_LIVE_IDLE) return DaguSlpiBusy;
    if (__atomic_load_n(&gBusy, __ATOMIC_ACQUIRE) != 0u) return DaguSlpiBusy;
    if (__atomic_compare_exchange_n(&gLiveState, &expected, DAGU_SLPI_LIVE_RUNNING, FALSE,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) == FALSE) {
        return DaguSlpiBusy;
    }
    created = kernel_thread_start(liveThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gLiveState, DAGU_SLPI_LIVE_IDLE, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "live thread start failed rc=%d\n", (INT32)created);
        return (INT32)created;
    }
    thread_deallocate(worker);
    /* The caller is the sensors poll thread (6 s into the boot) or a console callback: this line
     * and the return are all it does. The thread itself logs the streaming state. */
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "slpi live: start requested\n");
    return DaguSlpiOk;
}

/* Moves the latch to STOPPING and returns at once. The thread notices it at the top of the
 * streaming loop (one kLivePollStepMs) or inside any of its bounded waits, unwinds its
 * subscriptions, clears the latch to IDLE and exits; a later start is allowed. Worth is not a
 * status: `dagu_slpi_live_running()` answers that (TRUE from RUNNING *and* STOPPING, because the
 * thread and its subscriptions still exist while it unwinds). */
INT32 dagu_slpi_live_stop(VOID)
{
    UINT32 expected = DAGU_SLPI_LIVE_RUNNING;

    (VOID)__atomic_compare_exchange_n(&gLiveState, &expected, DAGU_SLPI_LIVE_STOPPING, FALSE,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return DaguSlpiOk;
}

BOOL dagu_slpi_live_running(VOID)
{
    return (__atomic_load_n(&gLiveState, __ATOMIC_ACQUIRE) != DAGU_SLPI_LIVE_IDLE) ? TRUE : FALSE;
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

/* ============================================================================================
 * `sensor.slpi` -- the cease-loss probe's six instruments, the FastRPC engine, and the stream.
 *
 * This is DaguSensorHub.cpp's EmitSlpiStatus()/EmitSlpiFastRpc()/EmitSlpiServices() moved here
 * verbatim (the text is byte-for-byte identical) so the console command lives next to the record
 * it prints. It calls only dagu_slpi_get_state(), dagu_slpi_fastrpc_get_status(),
 * dagu_slpi_probe_busy() and dagu_slpi_live_running(), so it compiles and works in both halves
 * of this TU: the kernel one (real answers) and the host one (the stubs above plus the engine's
 * weak "not loaded" accessor). The hub keeps the dispatch and passes its own emitter.
 * ============================================================================================ */

#if defined(DAGU_SLPI_KERNEL)
/* No header the driver may include declares this entry point, so declare the one function the
 * status lines need (the same convention DaguSensorHub.cpp uses). */
extern "C" int snprintf(char *, UINTN, const char *, ...);
#else
#include <cstdio>
#endif

namespace {

/* Bounded append: never runs past `cap`, always leaves a terminator, returns the new length.
 * The service-directory dump is the one console line whose length is decided at runtime (the
 * name service can announce up to DAGU_SLPI_QRTR_SERVICES entries), so it is assembled with
 * this instead of one 1 KiB snprintf. */
UINTN AppendText(CHAR8 *buf, UINTN cap, UINTN used, const CHAR8 *str)
{
    if ((buf == nullptr) || (cap == 0u) || (used >= cap) || (str == nullptr)) {
        return used;
    }
    while ((*str != 0) && ((used + 1u) < cap)) {
        buf[used] = *str;
        used++;
        str++;
    }
    buf[used] = 0;
    return used;
}

/* The whole NEW_SERVER directory as `service:instance@node:port`, wrapped at the buffer edge,
 * so a full directory stays readable on a serial console. An empty directory says so instead
 * of printing nothing: "the router spoke but announced nothing" and "the router never spoke"
 * are different verdicts. */
VOID EmitSlpiServices(DaguSlpiEmitFn emit, VOID *ctx, const DaguSlpiProbeState *state)
{
    CHAR8 buf[112];
    CHAR8 entry[44];
    UINTN used;
    /* Two bytes stay reserved for the line's CRLF, two more so an append can never land on top
     * of the terminator: every line is assembled here, so the terminator is this code's job. */
    const UINTN cap = sizeof(buf) - 4u;

    if (state->serviceCount == 0u) {
        emit(ctx, "[sensor] slpi: new_server none (empty service directory)\r\n");
    } else {
        buf[0] = 0;
        used = AppendText(buf, cap, 0u, "[sensor] slpi: new_server");
        for (UINT32 i = 0u; i < state->serviceCount; i++) {
            const DaguSlpiService *svc = &state->service[i];
            const INT32 need = snprintf(entry, sizeof(entry), " %u:%u@%u:%u",
                                        (UINT32)svc->service, (UINT32)svc->instance,
                                        (UINT32)svc->node, (UINT32)svc->port);
            /* Wrap before the entry that would not fit, so no line is truncated mid-number. */
            if ((need > 0) && (((UINTN)need + used + 1u) > cap)) {
                (VOID)AppendText(buf, cap, used, "\r\n");
                emit(ctx, buf);
                buf[0] = 0;
                used = AppendText(buf, cap, 0u, "[sensor] slpi: new_server +");
            }
            used = AppendText(buf, cap, used, entry);
        }
        if (buf[0] != 0) {
            (VOID)AppendText(buf, cap, used, "\r\n");
            emit(ctx, buf);
        }
    }
    if (state->serviceOverflow) {
        emit(ctx, "[sensor] slpi: service table overflowed (directory truncated)\r\n");
    }
}

/* The probe record and the engine's snapshot are ~1.8 KiB and ~200 B. As locals they put the
 * whole record on the kernel stack of the caller, and `sensor.slpi` runs on the USB CDC /
 * usbmux thread -- the same 16 KiB class of stack that panicked inside the PAS load. This
 * change is why EmitSlpiStatus()'s frame drops from 2,656 B to a few hundred: the console
 * command is a single-threaded, one-at-a-time path (the hub's command dispatch is serialised),
 * so file-scope records are exact substitutes for the stack copies. */
DaguSlpiProbeState gSlpiStatusSnap = {};
DaguSlpiFastRpcStatus gSlpiFastRpcSnap = {};
/* One console line buffer, shared by the two emitters: the hub's dispatch is serialised, and a
 * 256-byte .bss buffer is 256 bytes the USB thread's stack does not have to carry. */
CHAR8 gSlpiLine[256] = {};

/* S3-FastRPC Wave 1B: the engine's one summary line. It is printed before the probe record's
 * early returns so `sensor.slpi` always answers "is the reverse file service up?" -- that question
 * is independent of whether the S3-0 instrumentation ever ran, and the FastRPC engine boots the
 * SLPI itself when it has to. */
__attribute__((noinline)) VOID EmitSlpiFastRpc(DaguSlpiEmitFn emit, VOID *ctx)
{
    DaguSlpiFastRpcStatus *const frp = &gSlpiFastRpcSnap;
    CHAR8 *const buf = gSlpiLine;

    if (dagu_slpi_fastrpc_get_status(frp) != DaguSlpiOk) {
        emit(ctx, "[sensor] slpi: fastrpc not loaded\r\n");
        return;
    }
    if (frp->stage == DAGU_SLPI_FASTRPC_STAGE_IDLE && frp->running == 0u) {
        emit(ctx, "[sensor] slpi: fastrpc idle (sensor.slpi fastrpc)\r\n");
        return;
    }
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: fastrpc up=%u attach=%d/%d lis=%u next2=%u opens=%u reads=%u"
                   " writes=%u errs=%u last=\"%s\"\r\n",
                   (UINT32)frp->up, (INT32)frp->attachRc, (INT32)frp->attachRetval,
                   (UINT32)frp->lisHandle, (UINT32)frp->next2, (UINT32)frp->opens, (UINT32)frp->reads,
                   (UINT32)frp->writes, (UINT32)frp->errs, frp->last);
    emit(ctx, buf);
    /* The rest of the snapshot only when it says something the summary cannot: a failure, or the
     * DMA/SMMU facts that explain a DSP that refuses to attach. */
    if (frp->stage == DAGU_SLPI_FASTRPC_STAGE_FAILED) {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: fastrpc failed stage=%u rc=%d running=%u\r\n",
                       (UINT32)frp->stage, (INT32)frp->rc, (UINT32)frp->running);
        emit(ctx, buf);
    } else if (frp->stage >= DAGU_SLPI_FASTRPC_STAGE_ATTACH) {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: fastrpc stage=%u smmu=%u/3(reused %u) dma=%u(in_pool %u)"
                       " pd=%u open=%d register=%d init2=%d next2err=%u seeks=%u stats=%u"
                       " dirs=%u v2=%u\r\n",
                       (UINT32)frp->stage, (UINT32)frp->smmuSids, (UINT32)frp->smmuReused,
                       (UINT32)frp->dmaBytes, (UINT32)frp->dmaInPool, (UINT32)frp->pd, (INT32)frp->openRc,
                       (INT32)frp->registerRc, (INT32)frp->init2Rc, (UINT32)frp->next2Errors,
                       (UINT32)frp->seeks, (UINT32)frp->stats, (UINT32)frp->dirs, (UINT32)frp->attachV2);
        emit(ctx, buf);
    }
}

/* The six instrument groups, in the order the transport fills them, with the verdict first
 * because that is the answer and the rest is the evidence for it:
 *
 *   1. PAS       the four steps of the image load (init/mem/auth + segments);
 *   2. SMP2P     READY/FATAL on "slave-kernel" (item 481) and the crash reason, if any;
 *   3. SMEM      items 478/479/480 of the host-3 partition, offset/size in bytes;
 *   4. GLINK     whether "IPCRTR" opened and stayed up, plus its packet counters;
 *   5. QRTR      the frame tallies and the whole NEW_SERVER directory (400 = SNS_REG_SVC is
 *                called out because that is the service S3-1 cannot start without);
 *   6. verdict   A/B/C, with `stage`/`rc` as the one-line summary of where a failed round
 *                stopped (a negative stage means "got this far, then stopped here").
 *
 * Nothing here touches hardware: dagu_slpi_get_state() copies the last record, so the command
 * is safe to type while a round is in flight -- a group can be one step stale, never a
 * half-formed line. */
VOID EmitSlpiStatus(DaguSlpiEmitFn emit, VOID *ctx)
{
    DaguSlpiProbeState *const stp = &gSlpiStatusSnap;
    CHAR8 *const buf = gSlpiLine;

    /* S3-2 Wave 1B: the live stream is its own state. It is reported before any early return
     * because "the stream is up" stays true even on a build whose probe record was never filled
     * (the two halves boot the SLPI independently), and one line only -- `live=1` is absent when
     * the stream is down, which is exactly the pre-S3-2 text. */
    if (dagu_slpi_live_running() != FALSE) {
        emit(ctx, "[sensor] slpi: live=1\r\n");
    }

    if (dagu_slpi_get_state(stp) != DaguSlpiOk) {
        emit(ctx, "[sensor] slpi state unavailable\r\n");
        return;
    }
    if (stp->rc == DaguSlpiNoKernel) {
        emit(ctx, "[sensor] slpi: no hardware half in this build (rc=-19)\r\n");
        return;
    }
    EmitSlpiFastRpc(emit, ctx);
    /* A round in flight is a fact about the command, not about the record: the record it
     * publishes is still the previous round (or nothing, on a first-ever round) until it
     * finishes, so `running=1` comes before the "not probed yet" answer. */
    if (dagu_slpi_probe_busy() != FALSE) {
        emit(ctx, "[sensor] slpi: running=1 (the values below are the previous round)\r\n");
    }
    if (stp->stage == DaguSlpiStageIdle) {
        emit(ctx, "[sensor] slpi: not probed yet (sensor.slpi run)\r\n");
        return;
    }

    /* 6. The verdict, with the two numbers that say how the round ended. */
    (VOID)snprintf(buf, sizeof(gSlpiLine), "[sensor] slpi: verdict=%s stage=%d rc=%d t=%ums\r\n",
                   dagu_slpi_verdict_name(stp->verdict), (INT32)stp->stage, (INT32)stp->rc,
                   (UINT32)stp->elapsedMs);
    emit(ctx, buf);

    /* 1. PAS. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: pas init=%d mem=%d auth=%d segs=%u b=%uKB carveout=%u\r\n",
                   (INT32)stp->pasInitRc, (INT32)stp->pasMemRc, (INT32)stp->pasAuthRc,
                   (UINT32)stp->segmentsLoaded, (UINT32)(stp->segmentBytes / 1024u),
                   (UINT32)stp->carveoutOk);
    emit(ctx, buf);

    /* 2. SMP2P: READY and FATAL are the two bits that decide verdict C. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: smp2p rc=%d ready=%u fatal=%u bits=0x%x rdy=%ums\r\n",
                   (INT32)stp->smp2pRc, (UINT32)stp->smp2pReady, (UINT32)stp->smp2pFatal,
                   (UINT32)stp->smp2pBits, (UINT32)stp->readyMs);
    emit(ctx, buf);
    if (stp->crashPresent) {
        (VOID)snprintf(buf, sizeof(gSlpiLine), "[sensor] slpi: crash \"%s\"\r\n", stp->crashReason);
        emit(ctx, buf);
    }

    /* 3. SMEM: the three GLINK items of the host-3 partition. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: smem found=%u 478=%u/%u 479=%u/%u 480=%u/%u\r\n",
                   (UINT32)stp->glinkItemsFound, (UINT32)stp->smemGlinkDescOff,
                   (UINT32)stp->smemGlinkDescSize, (UINT32)stp->smemGlinkTxOff,
                   (UINT32)stp->smemGlinkTxSize, (UINT32)stp->smemGlinkRxOff,
                   (UINT32)stp->smemGlinkRxSize);
    emit(ctx, buf);

    /* 4. GLINK "IPCRTR": `up` is the gate the verdict uses. `iref=%u(%u)` is the receive-intent
     * count we answered "no" to and the size the last such request asked for: a non-zero iref
     * with zero rx is the transport telling us the intent pool is too small, not that the DSP
     * is silent. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: glink up=%u open=%u rx=%u tx=%u drop=%u iref=%u(%u)\r\n",
                   (UINT32)stp->glinkUp, (UINT32)stp->glinkOpened, (UINT32)stp->glinkRxPackets,
                   (UINT32)stp->glinkTxPackets, (UINT32)stp->glinkDropped,
                   (UINT32)stp->glinkIntentRefused, (UINT32)stp->glinkLastIntentReqSize);
    emit(ctx, buf);

    /* 5. QRTR: the tallies, then the whole service directory. */
    (VOID)snprintf(buf, sizeof(gSlpiLine),
                   "[sensor] slpi: qrtr frames=%u hello=%u new=%u del=%u bad=%u svc400=%u"
                   " resume=%u\r\n",
                   (UINT32)stp->qrtrFrames, (UINT32)stp->qrtrHello, (UINT32)stp->qrtrNewServer,
                   (UINT32)stp->qrtrDelServer, (UINT32)stp->qrtrBadFrames, (UINT32)stp->sawService400,
                   (UINT32)stp->seeResumeTx);
    emit(ctx, buf);
    EmitSlpiServices(emit, ctx, stp);

    /* 7. S3-1: a dryrun's preconditions, or what the real round did with the shared mailbox
     * and the SSC's RPMh column. */
    if (stp->dryRun) {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: dryrun segments=%u/%u smem part=%u 430=%u 478=%u 479=%u\r\n",
                       (UINT32)stp->segmentsPresent,
                       (UINT32)(stp->segmentsPresent + stp->segmentsMissing),
                       (UINT32)stp->smemPartitionOk, (UINT32)stp->smemSmp2pOut,
                       (UINT32)stp->smemGlinkDesc, (UINT32)stp->smemGlinkTx);
        emit(ctx, buf);
    } else {
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: qmp shared=%u rpmh voted=%u rc=%d rel=%u/%d lcx=%u lmx=%u\r\n",
                       (UINT32)stp->qmpShared, (UINT32)stp->rpmhVoted, (INT32)stp->rpmhRc,
                       (UINT32)stp->rpmhReleased, (INT32)stp->rpmhReleaseRc, (UINT32)stp->rpmhLcxVote,
                       (UINT32)stp->rpmhLmxVote);
        emit(ctx, buf);
    }

    /* 8. S3-1 Wave 2: the SEE client. The endpoint is the one the name service announced (never
     * a constant), the counters are what the round actually saw, and then one line per channel
     * that either answered a SUID lookup or produced a sample -- a channel with neither is "not
     * on this board", which needs no line. */
    if (stp->seeRan) {
        /* `sns=` is the SEE-level result TLV (0x11) of the last RESP that carried one: a QMI
         * result of 0 with a non-zero sns_result is a refusal, and the first device round could
         * not tell those apart. `cid=` is the real client_id TLV (0x10), not the has-flag.
         * `done=` counts SUID_DISCOVERY_DONE (event msg 769): the framework's own "the SUID
         * table is complete" marker, and what libssc waits for before it stops polling. */
        (VOID)snprintf(buf, sizeof(gSlpiLine),
                       "[sensor] slpi: see ep=%u:%u req=%u resp=%u err=%u ind=%u ev=%u errEv=%u"
                       " sns=%u cid=%llu done=%u\r\n",
                       (UINT32)stp->seeNode, (UINT32)stp->seePort, (UINT32)stp->seeReqSent,
                       (UINT32)stp->seeRespRx, (UINT32)stp->seeRespErr, (UINT32)stp->seeIndRx,
                       (UINT32)stp->seeEventRx, (UINT32)stp->seeErrorEvents,
                       (UINT32)stp->seeLastSnsResult, (unsigned long long)stp->seeClientId,
                       (UINT32)stp->seeDiscoveryDone);
        emit(ctx, buf);
        if (stp->seeRc != 0) {
            (VOID)snprintf(buf, sizeof(gSlpiLine), "[sensor] slpi: see rc=%d\r\n", (INT32)stp->seeRc);
            emit(ctx, buf);
        }
        for (UINT32 kind = 0u; kind < DAGU_SLPI_SEE_KINDS; kind++) {
            const DaguSlpiSeeChannel *ch = &stp->see[kind];
            if ((ch->suidCount == 0u) && (ch->sampleCount == 0u)) {
                continue;
            }
            (VOID)snprintf(buf, sizeof(gSlpiLine),
                           "[sensor] slpi: see %s suids=%u id=%08x..%08x n=%u st=%u v=(%d,%d,%d)\r\n",
                           dagu_slpi_see_kind_name(kind), (UINT32)ch->suidCount,
                           (UINT32)(ch->suidLow & 0xFFFFFFFFu),
                           (UINT32)(ch->suidHigh & 0xFFFFFFFFu), (UINT32)ch->sampleCount,
                           (UINT32)ch->lastStatus, (INT32)ch->lastMilli[0],
                           (INT32)ch->lastMilli[1], (INT32)ch->lastMilli[2]);
            emit(ctx, buf);
        }
    }
}

} /* namespace */

/* The hub's one door into the `sensor.slpi` text. `emit` is the console's bounded append, so
 * this function allocates nothing, formats everything into its own .bss buffer and never
 * touches hardware. */
VOID dagu_slpi_emit_status(DaguSlpiEmitFn emit, VOID *ctx)
{
    if (emit == nullptr) return;
    EmitSlpiStatus(emit, ctx);
}
