/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm SIP SCM (secure channel manager) transport: one serialised window around a single
 * `smc #0`, the PAS call wrappers and the constants both the GPU ZAP (PAS 13), the video core
 * (PAS 9) and the ADSP (PAS 1) use.
 *
 * Why this unit exists. The tree used to carry three private copies of the same SMC sequence
 * (Adreno650/kernel/zap/A650Zap.cpp, Media/Video/core/Iris2Pas.cpp, Media/Audio/...). All three
 * masked interrupts on the calling core for the *whole* PAS sequence, including the 600 ms of
 * IODelay() backoff after QCOM_SCM_V2_EBUSY (-12). Masking interrupts for 600 ms on a core that
 * also owns a device interrupt is how a bring-up turns into a watchdog reset, and nothing
 * serialised two PAS users against each other at all. This unit fixes both:
 *
 *   D4-1  one global lock, `g_scmBusy`, a zero-initialised `.bss` word (never an IOLockAlloc()
 *         static initialiser: this file must emit no __mod_init_func entry at all). A caller that
 *         finds it taken waits in *sleepMs(1)* slices with interrupts ENABLED and gives up with
 *         -EBUSY after QCOM_SCM_LOCK_SPINS tries, so a stuck owner cannot wedge the second caller.
 *
 *   D4-2  interrupts are masked around one `smc #0` and its INTERRUPTED (1) continuation loop
 *         only, and are restored BEFORE the V2_EBUSY backoff, which is sleepMs(30) - IOSleep, not
 *         IODelay. The 30 ms x 20 retry budget still holds the global lock, so a second PAS user
 *         cannot interleave into the middle of a retried sequence.
 *
 * The register move lives behind QcomScmOps so the whole thing is testable on a workstation:
 * `rawSmc` sees exactly the x0..x6 a real call would, `sleepMs` sees the backoff, and
 * `irqDisable`/`irqRestore` bracket the single instruction. A host test can therefore assert the
 * two properties that matter instead of trusting a comment: rawSmc runs with interrupts masked,
 * and the 30 ms EBUSY sleep runs with them enabled.
 *
 * PSCI 1.1 (Power/DaguPlatformReset.cpp, UsbDagu) is NOT part of this protocol and is untouched:
 * it shares the `smc #0` instruction, not the SIP function-id space, and it has no busy/backoff
 * contract.
 *
 * C11 and C++: the whole surface is extern "C" over plain structs, so a `.c` probe and a kernel
 * C++ TU call exactly the same functions. No allocation, no logging, no static constructors. */
#ifndef QCOM_SCM_H
#define QCOM_SCM_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- function id: SMC64 | SiP owner | service | command (ARM_SMCCC_CALL_VAL) ---- */
#define QCOM_SCM_SMC64            (1u << 30)
#define QCOM_SCM_OWNER_SIP        (2u << 24)
#define QCOM_SCM_SVC_PIL          0x02u

#define QCOM_SCM_PAS_INIT_IMAGE   0x01u
#define QCOM_SCM_PAS_MEM_SETUP    0x02u
#define QCOM_SCM_PAS_AUTH_RESET   0x05u
/* The name qcom_scm.h uses for the same command; kept so a reader of either tree compiles. */
#define QCOM_SCM_PAS_AUTH_AND_RESET QCOM_SCM_PAS_AUTH_RESET
#define QCOM_SCM_PAS_SHUTDOWN     0x06u
#define QCOM_SCM_PAS_IS_SUPPORTED 0x07u

/* ---- MP (memory protection) service: the Hypervisor assign used before a remote processor
 *      touches a physical page that belongs to HLOS ----
 *
 * The SLPI's Sensors PD has no stage-1 translation of its own for the first attach: with
 * addr[35:32] == 0 its default stream is the Hypervisor's 0x540, and SM8250's stage-2 / XPU
 * only lets that stream reach pages assigned to QCOM_SCM_VMID_SSC_Q6 through this call. Handing
 * it plain HLOS memory (VMID_HLOS only) is a stage-2 fatal fault: INIT_ATTACH_SNS never gets an
 * answer and the SoC resets. QCOM_SCM_MP_ASSIGN (SMC 0x42000C16) is the only way to say
 * "these pages are the SSC's too". */
#define QCOM_SCM_SVC_MP            0x0Cu
#define QCOM_SCM_MP_ASSIGN         0x16u

/* Virtual machine ids (qcom_scm.h / SCM_VMID_*). */
#define QCOM_SCM_VMID_HLOS         0x03u
#define QCOM_SCM_VMID_SSC_Q6       0x05u
#define QCOM_SCM_VMID_ADSP_Q6      0x06u
#define QCOM_SCM_VMID_MSS_MSA      0x0Fu
#define QCOM_SCM_VMID_ADSP_HEAP    0x25u

/* Permission bits inside a QcomScmVmPerm (qcom_scm_vmperm::perm). */
#define QCOM_SCM_PERM_EXEC         0x01u
#define QCOM_SCM_PERM_WRITE        0x02u
#define QCOM_SCM_PERM_READ         0x04u
#define QCOM_SCM_PERM_RW           (QCOM_SCM_PERM_READ | QCOM_SCM_PERM_WRITE)
#define QCOM_SCM_PERM_RWX          (QCOM_SCM_PERM_RW | QCOM_SCM_PERM_EXEC)

/* The assign call reads three arrays out of one physically contiguous scratch page. 512 B is
 * the layout qcom_scm.c builds: 64 (ext) + 64 (src) + 64 (mem_map) + 192 (8 x 24 B dest). */
#define QCOM_SCM_ASSIGN_SCRATCH_BYTES 512u

/* ---- argument types packed into x1: count in bits 3:0, type i in bits 5+2i:4+2i ---- */
#define QCOM_SCM_VAL              0u  /* value argument */
#define QCOM_SCM_RO               1u  /* read-only buffer */
#define QCOM_SCM_RW               2u  /* read-write buffer */

/* ---- result codes the secure monitor returns in x0 ---- */
#define QCOM_SCM_INTERRUPTED      1    /* "call was interrupted, resume with x0 = 1 and x6" */
#define QCOM_SCM_V2_EBUSY        (-12) /* "another client owns the resource, back off and retry" */

/* Transport results this unit invents (never returned by the monitor). */
#define QCOM_SCM_EBUSY           (-16) /* the global lock timed out: no SMC was emitted */
#define QCOM_SCM_EBADARG         (-22) /* more than three arguments packed */
#define QCOM_SCM_ETIMEDOUT       (-60) /* INTERRUPTED resumed more than QCOM_SCM_RESUME_LIMIT */
#define QCOM_SCM_ENODEV          (-19) /* no backend (host build with no injected ops) */
#define QCOM_SCM_EFAIL            (-1) /* a PAS wrapper saw a non-zero status/value */

/* Bounded waits. The resume limit is a runaway guard, not a budget: a real call resumes a
 * handful of times when the monitor is preempted. */
#define QCOM_SCM_RESUME_LIMIT     1000u
#define QCOM_SCM_BUSY_LIMIT       20u   /* qcom_scm-smc.c: retry_attempts */
#define QCOM_SCM_BUSY_DELAY_MS    30u   /* qcom_scm-smc.c: 30 ms, with interrupts armed */
#define QCOM_SCM_LOCK_SPINS       1000u /* 1000 x 1 ms of lock wait, then -EBUSY */
#define QCOM_SCM_LOCK_DELAY_MS    1u

/* Pas ids this board uses (qcom,pas-id in the DT). */
#define QCOM_SCM_PAS_ID_ADSP      1u
#define QCOM_SCM_PAS_ID_VENUS     9u
#define QCOM_SCM_PAS_ID_GPU       13u

static inline UINT32 QcomScmFn(UINT32 svc, UINT32 cmd)
{
    return QCOM_SCM_SMC64 | QCOM_SCM_OWNER_SIP | ((svc & 0xffu) << 8) | (cmd & 0xffu);
}

/* Seven-slot form: QCOM_SCM_MP_ASSIGN describes seven arguments, the first six of which
 * alternate an address and its byte count. */
static inline UINT32 QcomScmArgs7(UINT32 count, UINT32 t0, UINT32 t1, UINT32 t2, UINT32 t3,
                                  UINT32 t4, UINT32 t5, UINT32 t6)
{
    return (count & 0xfu) | ((t0 & 3u) << 4) | ((t1 & 3u) << 6) | ((t2 & 3u) << 8) |
           ((t3 & 3u) << 10) | ((t4 & 3u) << 12) | ((t5 & 3u) << 14) | ((t6 & 3u) << 16);
}

static inline UINT32 QcomScmArgs(UINT32 count, UINT32 t0, UINT32 t1, UINT32 t2)
{
    return (count & 0xfu) | ((t0 & 3u) << 4) | ((t1 & 3u) << 6) | ((t2 & 3u) << 8);
}

/* ---- IPCC doorbell register offsets (0x1000 window) and id encoding ----
 * Kept in this header because every PAS consumer that boots a remote processor also rings its
 * doorbell, and Batch B replaces Media/Audio/ipc/QcomScm.h with this file. */
#define QCOM_IPCC_SEND            0x0cu
#define QCOM_IPCC_RECV_ID         0x10u
#define QCOM_IPCC_RECV_ENABLE     0x14u
#define QCOM_IPCC_RECV_DISABLE    0x18u
#define QCOM_IPCC_RECV_CLEAR      0x1cu
#define QCOM_IPCC_NONE            0xffffffffu

#define QCOM_IPCC_CLIENT_AOP      0u
#define QCOM_IPCC_CLIENT_LPASS    3u
#define QCOM_IPCC_CLIENT_SSC      4u
#define QCOM_IPCC_SIGNAL_GLINK_QMP 0u
#define QCOM_IPCC_SIGNAL_SMP2P    2u

/* A doorbell id is the client in the high half and the signal in the low half. */
static inline UINT32 QcomIpccId(UINT32 client, UINT32 signal)
{
    return (client << 16) | (signal & 0xffffu);
}

/* Rings an IPCC doorbell (send-side only, full barrier before and after). */
static inline VOID qcom_ipcc_ring(volatile UINT8 *ipcc_base, UINT32 client, UINT32 signal)
{
    if (!ipcc_base) return;
#if defined(KERNEL) && (defined(__aarch64__) || defined(__arm64__))
    __asm__ __volatile__("dsb sy" ::: "memory");
#endif
    *(volatile UINT32 *)(ipcc_base + QCOM_IPCC_SEND) = QcomIpccId(client, signal);
#if defined(KERNEL) && (defined(__aarch64__) || defined(__arm64__))
    __asm__ __volatile__("dsb sy" ::: "memory");
#endif
}

/* ---------------------------------------------------------------------------------------------
 * Transport injection.
 *
 * rawSmc performs ONE `smc #0` with x0 = fn, x1 = arginfo, x2..x4 = a0..a2, x6 = x6, and reports
 * x0 as its return value plus x1/x6 through the out pointers. Everything else (the lock, the
 * resume loop, the backoff) is this unit's job, which is why a fake backend is enough to test it.
 *
 *   sleepMs      - block with interrupts ENABLED (IOSleep in the kernel).
 *   irqDisable   - return the previous state, exactly like ml_set_interrupts_enabled(FALSE).
 *   irqRestore   - put the previous state back.
 *
 * A NULL ops (or NULL member) means "use the kernel default" in a kernel build and "no backend"
 * (-QCOM_SCM_ENODEV) on a host, so an un-injected host call fails loudly instead of pretending.
 * ------------------------------------------------------------------------------------------- */
typedef INT64 (*QcomScmRawFn)(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1,
                              UINT64 a2, UINT64 x6, UINT64 *x1Out, UINT64 *x6Out);

/* The MP-assign register move: identical to QcomScmRawFn except that x5 carries the extended
 * argument page instead of being zero. qcom_scm-smc.c puts x2..x4 = args[0..2] and x5 =
 * ext_args_pa for this one call, so it gets its own hook rather than widening QcomScmOps (which
 * every existing PAS caller and every host test depends on, byte for byte). */
typedef INT64 (*QcomScmRawX5Fn)(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1,
                                UINT64 a2, UINT64 a3_x5, UINT64 x6, UINT64 *x1Out,
                                UINT64 *x6Out);

/* One destination entry of the assign call: which VM the pages are shared with, and how. */
typedef struct {
    UINT32 vmid;
    UINT32 perm;
} QcomScmVmPerm;
typedef void (*QcomScmSleepFn)(void *context, UINT32 ms);
typedef BOOL (*QcomScmIrqDisableFn)(void *context);
typedef void (*QcomScmIrqRestoreFn)(void *context, BOOL previous);

typedef struct {
    QcomScmRawFn rawSmc;
    QcomScmSleepFn sleepMs;
    QcomScmIrqDisableFn irqDisable;
    QcomScmIrqRestoreFn irqRestore;
    void *context;
} QcomScmOps;

/* What one transport call did. status is x0 as signed (so -12 and 1 compare naturally), value is
 * x1, resumes counts the INTERRUPTED continuations across the whole call, busyRetries the -12
 * backoffs. */
typedef struct {
    INT64 status;
    UINT64 value;
    UINT32 resumes;
    UINT32 busyRetries;
} QcomScmResult;

/* Installs an ops table (NULL restores the default). The table is COPIED, so a caller may hand in
 * a function-local struct. Returns 0, or -QCOM_SCM_EBADARG when a table is missing a member that
 * would only be discovered mid-call otherwise. */
INT32 qcomScmSetOpsForTest(const QcomScmOps *ops);

/* The table in force (never NULL). Read-only view. */
const QcomScmOps *qcomScmOps(void);

/* The raw word behind the global lock, for a test that wants to see it held (0 == free). */
UINT32 qcomScmBusyState(void);

/* Installs the x5-carrying raw backend used by qcomScmAssignMem() only (NULL restores the
 * kernel/host default). Kept apart from qcomScmSetOpsForTest() so the PAS tests keep exercising
 * the three-argument contract. */
VOID qcomScmSetRawX5ForTest(QcomScmRawX5Fn fn, void *context);

/* One four-register SIP call with x5 forwarding: x0 = SMC64|SiP|svc<<8|cmd, x1 = arginfo,
 * x2..x4 = a0..a2, x5 = a3_x5. Serialised, INTERRUPTED-resumed and EBUSY-retried exactly like
 * qcomScmCall(), which is what makes the MP assign safe next to a PAS load. */
INT32 qcomScmCallX5(UINT32 svc, UINT32 cmd, UINT32 arginfo, UINT64 a0, UINT64 a1, UINT64 a2,
                    UINT64 a3_x5, QcomScmResult *result);

/* Shares [memPa, memPa + memSize) with destVms (qcom_scm_assign_mem). `scratchVa`/`scratchPa`
 * are one physically contiguous page the caller owns; it holds the three descriptor arrays the
 * monitor reads (ext / src / mem_map / dest), so the caller must keep it mapped and contiguous
 * for the duration of the call. destVms must be sorted by vmid, ascending and unique, as the
 * monitor walks it as a run-length table. Returns 0 only when the monitor answered x0 == 0 and
 * x1 == 0 (the same rule the PAS wrappers use), -QCOM_SCM_EFAIL when it answered non-zero, or a
 * negative transport error from qcomScmCallX5() without an SMC having been accepted. */
INT32 qcomScmAssignMem(UINT64 memPa, UINT64 memSize, UINT64 scratchPa, VOID *scratchVa,
                       UINT32 scratchSize, UINT32 srcVmid, const QcomScmVmPerm *destVms,
                       UINT32 destCount, QcomScmResult *result);

/* One SIP call: x0 = SMC64|SiP|svc<<8|cmd, x1 = arginfo, x2.. = args[0..nargs-1] (nargs <= 3).
 * Serialised, INTERRUPTED-resumed, EBUSY-retried. Returns 0 when the call reached the monitor
 * (result carries x0/x1; x0 may still be an error), negative for a transport failure. */
INT32 qcomScmCall(UINT32 svc, UINT32 cmd, UINT32 arginfo, const UINT64 *args, UINT32 nargs,
                  QcomScmResult *result);

/* ---- PAS wrappers, one per qcom_scm-64.c entry point -------------------------------------
 * A PAS call succeeds when x0 and x1 are both zero (`ret ?: res.a1` in qcom_scm-64.c); these
 * wrappers return 0 only in that case, and -QCOM_SCM_EFAIL otherwise. `result` is optional
 * diagnostics and always filled in. PAS_IS_SUPPORTED is the exception: it answers through x1, so
 * it returns 0 for a successful call and reports the answer through *supported. */
INT32 qcomScmPasIsSupported(UINT32 pasId, UINT64 *supported, QcomScmResult *result);
INT32 qcomScmPasInitImage(UINT32 pasId, UINT64 metadataPa, QcomScmResult *result);
INT32 qcomScmPasMemSetup(UINT32 pasId, UINT64 pa, UINT64 bytes, QcomScmResult *result);
INT32 qcomScmPasAuthAndReset(UINT32 pasId, QcomScmResult *result);
INT32 qcomScmPasShutdown(UINT32 pasId, QcomScmResult *result);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SCM_H */
