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

/* The MP-assign register move: identical to ScmKernelRawSmc except that x5 carries the extended
 * argument page instead of zero (qcom_scm-smc.c: x2..x4 = args[0..2], x5 = ext_args_pa). One
 * `smc #0`, same clobber list, same one-instruction interrupt window. */
static INT64 ScmKernelRawSmcX5(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1,
                               UINT64 a2, UINT64 a3_x5, UINT64 x6, UINT64 *x1Out, UINT64 *x6Out)
{
    register UINT64 r0 __asm__("x0") = fn;
    register UINT64 r1 __asm__("x1") = arginfo;
    register UINT64 r2 __asm__("x2") = a0;
    register UINT64 r3 __asm__("x3") = a1;
    register UINT64 r4 __asm__("x4") = a2;
    register UINT64 r5 __asm__("x5") = a3_x5;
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

static const QcomScmOps kScmDefaultOps = {&ScmKernelRawSmc, &ScmKernelSleep, &ScmKernelIrqDisable,
                                          &ScmKernelIrqRestore, nullptr};
static const QcomScmRawX5Fn kScmDefaultRawX5 = &ScmKernelRawSmcX5;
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

static INT64 ScmHostRawSmcX5(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1,
                             UINT64 a2, UINT64 a3_x5, UINT64 x6, UINT64 *x1Out, UINT64 *x6Out)
{
    (void)context;
    (void)fn;
    (void)arginfo;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3_x5;
    (void)x6;
    if (x1Out) {
        *x1Out = 0u;
    }
    if (x6Out) {
        *x6Out = 0u;
    }
    return (INT64)QCOM_SCM_ENODEV;
}

static const QcomScmOps kScmDefaultOps = {&ScmHostRawSmc, &ScmHostSleep, &ScmHostIrqDisable,
                                          &ScmHostIrqRestore, nullptr};
static const QcomScmRawX5Fn kScmDefaultRawX5 = &ScmHostRawSmcX5;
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

/* ---- the x5 transport and the MP assign ---------------------------------------------------- */

/* Injected backend for qcomScmCallX5() (test only; NULL means the build's default). */
static QcomScmRawX5Fn g_scmRawX5;
static void *g_scmRawX5Context;
static volatile UINT32 g_scmRawX5Set;

VOID qcomScmSetRawX5ForTest(QcomScmRawX5Fn fn, void *context)
{
    __atomic_store_n(&g_scmRawX5, fn, __ATOMIC_RELEASE);
    __atomic_store_n(&g_scmRawX5Context, context, __ATOMIC_RELEASE);
    __atomic_store_n(&g_scmRawX5Set, fn ? 1u : 0u, __ATOMIC_RELEASE);
}

static QcomScmRawX5Fn ScmRawX5(void **contextOut)
{
    if (__atomic_load_n(&g_scmRawX5Set, __ATOMIC_ACQUIRE) != 0u) {
        *contextOut = __atomic_load_n(&g_scmRawX5Context, __ATOMIC_ACQUIRE);
        return __atomic_load_n(&g_scmRawX5, __ATOMIC_ACQUIRE);
    }
    *contextOut = nullptr;
    return kScmDefaultRawX5;
}

/* Byte-wise little-endian stores: the monitor reads these arrays through its own mapping on a
 * little-endian ARM part, and writing them field by field keeps the layout independent of any
 * struct padding this compiler might choose. */
static void ScmPut32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
    p[2] = (UINT8)((v >> 16) & 0xffu);
    p[3] = (UINT8)((v >> 24) & 0xffu);
}

static void ScmPut64(UINT8 *p, UINT64 v)
{
    ScmPut32(p, (UINT32)(v & 0xffffffffull));
    ScmPut32(p + 4, (UINT32)((v >> 32) & 0xffffffffull));
}

static void ScmZero(UINT8 *p, UINT32 n)
{
    for (UINT32 i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

INT32 qcomScmCallX5(UINT32 svc, UINT32 cmd, UINT32 arginfo, UINT64 a0, UINT64 a1, UINT64 a2,
                    UINT64 a3_x5, QcomScmResult *result)
{
    const QcomScmOps *ops;
    QcomScmResult local = {0, 0u, 0u, 0u};
    const UINT64 fn = (UINT64)QcomScmFn(svc, cmd);
    QcomScmRawX5Fn raw;
    void *rawContext = nullptr;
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

    ops = ScmOps();
    rc = ScmLockAcquire(ops);
    if (rc != 0) {
        return rc;
    }
    raw = ScmRawX5(&rawContext);

    for (;;) {
        const BOOL wasEnabled = ops->irqDisable(ops->context);
        INT64 status = (INT64)QCOM_SCM_ENODEV;
        UINT64 value = 0u;
        UINT32 resume = 0u;

        for (;;) {
            UINT64 x1Out = 0u;
            UINT64 x6Out = 0u;

            status = raw(rawContext, first, (UINT64)arginfo, a0, a1, a2, a3_x5, x6, &x1Out,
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

#ifdef DAGU_QCOM_SCM_KERNEL
/* Push the scratch page to the point of coherency: EL2/EL3 read it through its physical
 * address, so a dirty line still sitting in this core's cache would be read as stale zeros and
 * the monitor would assign the wrong pages (or refuse). CTR_EL0 gives the line size. */
static void ScmCleanToPoc(const void *va, UINT32 bytes)
{
    UINT64 ctr = 0u;
    UINTN line;
    ADDRESS start;
    ADDRESS end;
    ADDRESS at;

    if (!va || bytes == 0u) {
        return;
    }
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line = (UINTN)(4u) << ((UINT32)(ctr >> 16) & 15u);
    start = PTR_TO_ADDR(va) & ~(ADDRESS)(line - 1u);
    end = PTR_TO_ADDR(va) + bytes;
    for (at = start; at < end; at += line) {
        __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

INT32 qcomScmAssignMem(UINT64 memPa, UINT64 memSize, UINT64 scratchPa, VOID *scratchVa,
                       UINT32 scratchSize, UINT32 srcVmid, const QcomScmVmPerm *destVms,
                       UINT32 destCount, QcomScmResult *result)
{
    QcomScmResult local = {0, 0u, 0u, 0u};
    UINT8 *base = (UINT8 *)scratchVa;
    const UINT64 extPa = scratchPa;
    const UINT64 srcPa = scratchPa + 0x40u;
    const UINT64 memMapPa = scratchPa + 0x80u;
    const UINT64 destPa = scratchPa + 0xC0u;
    const UINT32 kDestBytes = 24u;   /* { u32 vmid, u32 perm, u64 ctx, u32 ctxSize, u32 pad } */
    UINT32 i;

    if (!result) {
        result = &local;
    }
    result->status = 0;
    result->value = 0u;
    result->resumes = 0u;
    result->busyRetries = 0u;

    /* Everything the monitor dereferences must be a full page, page aligned, and the
     * descriptor page itself 64-byte aligned (the monitor's own cache maintenance assumes it). */
    if (memSize == 0u) return QCOM_SCM_EBADARG;
    if ((memPa & 0xfffull) != 0ull || (memSize & 0xfffull) != 0ull) return QCOM_SCM_EBADARG;
    if (scratchVa == nullptr) return QCOM_SCM_EBADARG;
    if (scratchSize < QCOM_SCM_ASSIGN_SCRATCH_BYTES) return QCOM_SCM_EBADARG;
    if ((scratchPa & 0x3full) != 0ull) return QCOM_SCM_EBADARG;
    if (destVms == nullptr || destCount == 0u || destCount > 8u) return QCOM_SCM_EBADARG;
    /* The monitor walks dest[] as a table: an unsorted or duplicate list is an argument error,
     * not something to "fix up" silently (Linux rejects it the same way). */
    for (i = 1u; i < destCount; ++i) {
        if (destVms[i - 1u].vmid >= destVms[i].vmid) return QCOM_SCM_EBADARG;
    }

    ScmZero(base, QCOM_SCM_ASSIGN_SCRATCH_BYTES);

    /* +0x000: the extended-argument block: { count, dest array address, dest array bytes, 0 } */
    ScmPut64(base + 0x00u, 4ull);
    ScmPut64(base + 0x08u, destPa);
    ScmPut64(base + 0x10u, (UINT64)destCount * (UINT64)kDestBytes);
    ScmPut64(base + 0x18u, 0ull);
    /* +0x040: the source VM list (one entry, 4 bytes). */
    ScmPut32(base + 0x40u, srcVmid);
    /* +0x080: the memory being shared: { address, size }. */
    ScmPut64(base + 0x80u, memPa);
    ScmPut64(base + 0x88u, memSize);
    /* +0x0C0: the destination table, 24 bytes per entry. */
    for (i = 0u; i < destCount; ++i) {
        UINT8 *d = base + 0xC0u + (UINTN)i * (UINTN)kDestBytes;
        ScmPut32(d + 0x00u, destVms[i].vmid);
        ScmPut32(d + 0x04u, destVms[i].perm);
        ScmPut64(d + 0x08u, 0ull); /* ctx: unused by this monitor */
        ScmPut32(d + 0x10u, 0u);   /* ctxSize */
        ScmPut32(d + 0x14u, 0u);   /* unused */
    }

#ifdef DAGU_QCOM_SCM_KERNEL
    /* One clean after the whole descriptor page is written, before the monitor reads it. */
    ScmCleanToPoc(base, QCOM_SCM_ASSIGN_SCRATCH_BYTES);
#endif

    {
        const INT32 rc = qcomScmCallX5(
            QCOM_SCM_SVC_MP, QCOM_SCM_MP_ASSIGN,
            QcomScmArgs7(7u, QCOM_SCM_RO, QCOM_SCM_VAL, QCOM_SCM_RO, QCOM_SCM_VAL, QCOM_SCM_RO,
                         QCOM_SCM_VAL, QCOM_SCM_VAL),
            memMapPa, 16ull, srcPa, extPa, result);
        if (rc != 0) {
            return rc;
        }
    }
    /* Same success rule as the PAS wrappers: x0 and x1 both zero. */
    return (result->status == 0 && result->value == 0u) ? 0 : QCOM_SCM_EFAIL;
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
