/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QcomScm.cpp - the one place in this tree that executes `smc #0` for Qualcomm SIP calls.
 *
 * The contract is qcom_scm-smc.c's, unchanged: x0 carries the function id (or 1 to resume an
 * interrupted call), x1 the argument-type word, x2.. the arguments and x6 the resume cookie.
 * What is NOT qcom_scm-smc.c anymore is the interrupt policy around it, and that is deliberate:
 *
 *   * one global hand-off (g_scmBusy, plain .bss) so two remote processors cannot be brought up
 *     through the same controller concurrently. The waiter sleeps 1 ms at a time with interrupts
 *     ENABLED and gives up with -EBUSY; it never spins with interrupts masked.
 *
 *   * interrupts masked across ONE `smc #0` plus its INTERRUPTED continuations, restored before
 *     any backoff. The old copies wrapped the entire PAS sequence - including 20 x IODelay(30 ms)
 *     of V2_EBUSY backoff - in ml_set_interrupts_enabled(FALSE), i.e. up to 600 ms per core with
 *     local interrupts off. That is D4-2.
 *
 *   * the EBUSY backoff is sleepMs(30) (IOSleep) with interrupts armed, still holding the global
 *     lock, so a retried sequence cannot be interleaved into.
 *
 * Zero static constructors: the only file-scope objects are a zero-initialised UINT32 and a
 * pointer, both `.bss`. `nm -a QcomScm.o` must show no __GLOBAL__sub_I_* and otool no
 * __DATA,__mod_init_func slot (package/soc/Qcom/scm/tests/run-host-tests.sh gates this). */
#include "QcomScm.h"

#if defined(KERNEL) && !defined(DAGU_QCOM_SCM_HOST_TEST)
#define DAGU_QCOM_SCM_KERNEL 1
#endif

#ifdef DAGU_QCOM_SCM_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>

extern "C" {
/* kernel/arm64: returns the previous state. Not in an IOKit header. */
boolean_t ml_set_interrupts_enabled(boolean_t);
}
#endif

extern "C" {

/* ---------------------------------------------------------------------------------------------
 * Process-wide state. Both objects are zero-initialised: no constructor, no IOLockAlloc().
 * ------------------------------------------------------------------------------------------- */
static volatile UINT32 g_scmBusy;  /* 0 == free, 1 == a call owns the controller */
/* The injected table is COPIED here, so a caller may hand in a function-local struct. 0 means "use
 * the build's default table". */
static QcomScmOps g_scmOpsStorage;
static volatile UINT32 g_scmOpsSet;

#ifdef DAGU_QCOM_SCM_KERNEL
/* The one register move. Not a function the compiler may clone or inline around: it must be
 * exactly one `smc #0` per invocation so the interrupt window stays one instruction wide. */
static INT64 ScmKernelRawSmc(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1,
                            UINT64 a2, UINT64 x6, UINT64 *x1Out, UINT64 *x6Out)
{
    register UINT64 r0 __asm__("x0") = fn;
    register UINT64 r1 __asm__("x1") = arginfo;
    register UINT64 r2 __asm__("x2") = a0;
    register UINT64 r3 __asm__("x3") = a1;
    register UINT64 r4 __asm__("x4") = a2;
    register UINT64 r5 __asm__("x5") = 0u;
    register UINT64 r6 __asm__("x6") = x6;
    register UINT64 r7 __asm__("x7") = 0u;

    (void)context;
    __asm__ volatile("smc #0"
                     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6),
                       "+r"(r7)
                     :
                     : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
                       "memory");
    if (x1Out) {
        *x1Out = r1;
    }
    if (x6Out) {
        *x6Out = r6;
    }
    return (INT64)r0;
}

static void ScmKernelSleep(void *context, UINT32 ms)
{
    (void)context;
    IOSleep(ms); /* interrupts stay enabled: that is the whole point of D4-2 */
}

static BOOL ScmKernelIrqDisable(void *context)
{
    (void)context;
    return (BOOL)ml_set_interrupts_enabled(FALSE);
}

static void ScmKernelIrqRestore(void *context, BOOL previous)
{
    (void)context;
    ml_set_interrupts_enabled((boolean_t)previous);
}

static const QcomScmOps kScmDefaultOps = {&ScmKernelRawSmc, &ScmKernelSleep, &ScmKernelIrqDisable,
                                          &ScmKernelIrqRestore, nullptr};
#else
/* A host build has no secure monitor. Saying so is better than a silent zero that looks like a
 * successful call: every test injects its own table through qcomScmSetOpsForTest(). */
static INT64 ScmHostRawSmc(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1,
                           UINT64 a2, UINT64 x6, UINT64 *x1Out, UINT64 *x6Out)
{
    (void)context;
    (void)fn;
    (void)arginfo;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)x6;
    if (x1Out) {
        *x1Out = 0u;
    }
    if (x6Out) {
        *x6Out = 0u;
    }
    return (INT64)QCOM_SCM_ENODEV;
}

static void ScmHostSleep(void *context, UINT32 ms)
{
    (void)context;
    (void)ms;
}

static BOOL ScmHostIrqDisable(void *context)
{
    (void)context;
    return (BOOL)0;
}

static void ScmHostIrqRestore(void *context, BOOL previous)
{
    (void)context;
    (void)previous;
}

static const QcomScmOps kScmDefaultOps = {&ScmHostRawSmc, &ScmHostSleep, &ScmHostIrqDisable,
                                          &ScmHostIrqRestore, nullptr};
#endif

static const QcomScmOps *ScmOps(void)
{
    if (__atomic_load_n(&g_scmOpsSet, __ATOMIC_ACQUIRE) != 0u) {
        return &g_scmOpsStorage;
    }
    return &kScmDefaultOps;
}

INT32 qcomScmSetOpsForTest(const QcomScmOps *ops)
{
    if (!ops) {
        __atomic_store_n(&g_scmOpsSet, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    if (!ops->rawSmc || !ops->sleepMs || !ops->irqDisable || !ops->irqRestore) {
        return QCOM_SCM_EBADARG;
    }
    g_scmOpsStorage = *ops;
    __atomic_store_n(&g_scmOpsSet, 1u, __ATOMIC_RELEASE);
    return 0;
}

const QcomScmOps *qcomScmOps(void)
{
    return ScmOps();
}

UINT32 qcomScmBusyState(void)
{
    return __atomic_load_n(&g_scmBusy, __ATOMIC_ACQUIRE);
}

/* ---- the lock ------------------------------------------------------------------------------ */
static BOOL ScmTryLock(void)
{
    UINT32 expected = 0u;
    return __atomic_compare_exchange_n(&g_scmBusy, &expected, 1u, 0, __ATOMIC_ACQUIRE,
                                       __ATOMIC_RELAXED)
               ? true
               : false;
}

static void ScmUnlock(void)
{
    __atomic_store_n(&g_scmBusy, 0u, __ATOMIC_RELEASE);
}

/* Waits in 1 ms slices with interrupts enabled. A caller that arrives while a 600 ms EBUSY
 * backoff is in flight gets -EBUSY instead of blocking a boot thread forever. */
static INT32 ScmLockAcquire(const QcomScmOps *ops)
{
    for (UINT32 spin = 0u; spin <= QCOM_SCM_LOCK_SPINS; ++spin) {
        if (ScmTryLock()) {
            return 0;
        }
        if (spin == QCOM_SCM_LOCK_SPINS) {
            break;
        }
        ops->sleepMs(ops->context, QCOM_SCM_LOCK_DELAY_MS);
    }
    return QCOM_SCM_EBUSY;
}

/* ---- the call ------------------------------------------------------------------------------ */
INT32 qcomScmCall(UINT32 svc, UINT32 cmd, UINT32 arginfo, const UINT64 *args, UINT32 nargs,
                  QcomScmResult *result)
{
    const QcomScmOps *ops;
    QcomScmResult local = {0, 0u, 0u, 0u};
    const UINT64 fn = (UINT64)QcomScmFn(svc, cmd);
    UINT64 a0 = 0u;
    UINT64 a1 = 0u;
    UINT64 a2 = 0u;
    UINT64 first = fn;
    UINT64 x6 = 0u;
    UINT32 busy = 0u;
    INT32 rc;

    if (!result) {
        result = &local;
    }
    result->status = 0;
    result->value = 0u;
    result->resumes = 0u;
    result->busyRetries = 0u;

    if (nargs > 3u) {
        return QCOM_SCM_EBADARG;
    }
    if (nargs > 0u && args) {
        a0 = args[0];
        if (nargs > 1u) {
            a1 = args[1];
        }
        if (nargs > 2u) {
            a2 = args[2];
        }
    }

    ops = ScmOps();
    rc = ScmLockAcquire(ops);
    if (rc != 0) {
        return rc;
    }

    for (;;) {
        const BOOL wasEnabled = ops->irqDisable(ops->context);
        INT64 status = (INT64)QCOM_SCM_ENODEV;
        UINT64 value = 0u;
        UINT32 resume = 0u;

        /* One instruction, plus the INTERRUPTED continuations that belong to it. Anything
         * slower than the instruction itself - the backoff below - runs with interrupts on. */
        for (;;) {
            UINT64 x1Out = 0u;
            UINT64 x6Out = 0u;

            status = ops->rawSmc(ops->context, first, (UINT64)arginfo, a0, a1, a2, x6, &x1Out,
                                 &x6Out);
            if (status == (INT64)QCOM_SCM_INTERRUPTED) {
                if (++resume > QCOM_SCM_RESUME_LIMIT) {
                    status = (INT64)QCOM_SCM_ETIMEDOUT;
                    break;
                }
                first = (UINT64)QCOM_SCM_INTERRUPTED;
                x6 = x6Out;
                continue;
            }
            value = x1Out;
            break;
        }
        ops->irqRestore(ops->context, wasEnabled);

        result->resumes += resume;
        if (status == (INT64)QCOM_SCM_V2_EBUSY && busy < QCOM_SCM_BUSY_LIMIT) {
            ++busy;
            first = fn;
            x6 = 0u;
            ops->sleepMs(ops->context, QCOM_SCM_BUSY_DELAY_MS); /* interrupts are back on */
            continue;
        }
        result->status = status;
        result->value = value;
        result->busyRetries = busy;
        break;
    }

    ScmUnlock();
    return 0;
}

/* ---- PAS wrappers -------------------------------------------------------------------------- */
static INT32 PasCall(UINT32 cmd, UINT32 arginfo, const UINT64 *args, UINT32 nargs,
                     QcomScmResult *result)
{
    QcomScmResult local = {0, 0u, 0u, 0u};
    QcomScmResult *out = result ? result : &local;
    const INT32 rc = qcomScmCall(QCOM_SCM_SVC_PIL, cmd, arginfo, args, nargs, out);

    if (rc != 0) {
        return rc; /* the call never reached the monitor */
    }
    /* qcom_scm-64.c: `ret = qcom_scm_call(...); return ret ?: res.a1;` - both words matter. */
    return (out->status == 0 && out->value == 0u) ? 0 : QCOM_SCM_EFAIL;
}

INT32 qcomScmPasIsSupported(UINT32 pasId, UINT64 *supported, QcomScmResult *result)
{
    const UINT64 args[1] = {(UINT64)pasId};
    QcomScmResult local = {0, 0u, 0u, 0u};
    QcomScmResult *out = result ? result : &local;
    INT32 rc;

    /* Answers through x1, so a non-zero value is a normal reply, not a failure. */
    rc = qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED,
                     QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u), args, 1u, out);
    if (supported) {
        *supported = out->value;
    }
    if (rc != 0) {
        return rc;
    }
    return out->status == 0 ? 0 : QCOM_SCM_EFAIL;
}

INT32 qcomScmPasInitImage(UINT32 pasId, UINT64 metadataPa, QcomScmResult *result)
{
    /* qcom_scm_pas_init_image: ARGS(2, VAL, RW) - the pas id by value, the metadata blob as a
     * read-write buffer the monitor may verify in place. */
    const UINT64 args[2] = {(UINT64)pasId, metadataPa};
    return PasCall(QCOM_SCM_PAS_INIT_IMAGE, QcomScmArgs(2u, QCOM_SCM_VAL, QCOM_SCM_RW, 0u), args,
                   2u, result);
}

INT32 qcomScmPasMemSetup(UINT32 pasId, UINT64 pa, UINT64 bytes, QcomScmResult *result)
{
    const UINT64 args[3] = {(UINT64)pasId, pa, bytes};
    return PasCall(QCOM_SCM_PAS_MEM_SETUP,
                   QcomScmArgs(3u, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL), args, 3u, result);
}

INT32 qcomScmPasAuthAndReset(UINT32 pasId, QcomScmResult *result)
{
    const UINT64 args[1] = {(UINT64)pasId};
    return PasCall(QCOM_SCM_PAS_AUTH_RESET, QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u), args, 1u,
                   result);
}

INT32 qcomScmPasShutdown(UINT32 pasId, QcomScmResult *result)
{
    const UINT64 args[1] = {(UINT64)pasId};
    return PasCall(QCOM_SCM_PAS_SHUTDOWN, QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u), args, 1u,
                   result);
}

} /* extern "C" */
