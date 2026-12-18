/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* scm_test.cpp - host tests for package/soc/Qcom/scm (QcomScm + QcomMdt + QcomPas).
 *
 * Everything is exercised through the injection hooks, so this runs with no device and no IOKit
 * and still proves the things that matter:
 *
 *   SCM    one `smc #0` per call with interrupts MASKED, the V2_EBUSY backoff with interrupts
 *          ENABLED (the 600 ms interrupt-off window the old copies had), INTERRUPTED resumed with
 *          x0 = 1 and the returned x6, one serialised controller (a second caller waits and then
 *          fails with -EBUSY without emitting an SMC), and the exact PAS argument words.
 *   MDT    ELF32 and ELF64 headers, split .mdt + provider, monolithic .elf, the metadata blob both
 *          ways, and every malformed header the parser has to refuse.
 *   PAS    the full sequence for the three measured configurations (GPU ZAP / IRIS2 / ADSP) plus
 *          the caller-buffer and whole-span variants: one carveout mapping, block memcpy, the
 *          PoC clean, and the mapping released strictly BEFORE PAS_AUTH_AND_RESET.
 *
 * The suite may use <stdio.h>/<thread>; the units under test may not. */
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "QcomMdt.h"
#include "QcomPas.h"
#include "QcomScm.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char *expression, const char *file, int line)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        printf("FAIL %s:%d  %s\n", file, line, expression);
    }
}

#define CHECK(condition) Check((condition), #condition, __FILE__, __LINE__)

void CheckEqU64(unsigned long long want, unsigned long long got, const char *what)
{
    ++g_checks;
    if (want != got) {
        ++g_failures;
        printf("FAIL %s: want 0x%llx got 0x%llx\n", what, want, got);
    }
}

void CheckEqI64(long long want, long long got, const char *what)
{
    ++g_checks;
    if (want != got) {
        ++g_failures;
        printf("FAIL %s: want %lld got %lld\n", what, want, got);
    }
}

#define CHECK_EQ(want, got) CheckEqU64((unsigned long long)(want), (unsigned long long)(got), #got)
#define CHECK_EQI(want, got) CheckEqI64((long long)(want), (long long)(got), #got)

/* ============================================================================================
 * 1. QcomScm
 * ========================================================================================== */

/* Byte-wise little-endian readers: the descriptor arrays are defined in bytes, so the test
 * reads them in bytes and cannot accidentally agree with a struct padding the unit got wrong. */
UINT32 Read32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

UINT64 Read64(const UINT8 *p)
{
    return (UINT64)Read32(p) | ((UINT64)Read32(p + 4) << 32);
}

struct ScmFake {
    /* Scripted x0 replies; the last entry repeats. */
    INT64 status[8];
    UINT64 value[8];
    UINT32 scriptCount;
    UINT32 scriptIndex;

    UINT32 rawCalls;
    UINT64 lastFn;
    UINT64 lastArginfo;
    UINT64 lastArgs[3];
    UINT64 lastX6;

    bool irqDisabled;      /* global view seen by rawSmc/sleepMs */
    bool rawSawIrqOff;
    bool rawSawIrqOn;
    UINT32 sleeps;
    UINT32 irqOnSleeps;
    UINT32 irqOffSleeps;
    UINT32 lastSleepMs;

    /* Re-entrancy probe: when set, rawSmc calls qcomScmCall once (a competing caller). */
    bool nest;
    INT32 nestedRc;
    UINT32 rawAtNest;
    UINT32 sleepsAtNest;

    void Reset()
    {
        memset(this, 0, sizeof(*this));
        status[0] = 0;
        scriptCount = 1;
        nestedRc = 12345;
    }

    INT64 Next(UINT64 *outValue)
    {
        const UINT32 at = scriptIndex < scriptCount ? scriptIndex : scriptCount - 1;
        if (scriptIndex < scriptCount) {
            ++scriptIndex;
        }
        *outValue = value[at];
        return status[at];
    }
};

INT64 FakeRaw(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1, UINT64 a2, UINT64 x6,
              UINT64 *x1Out, UINT64 *x6Out)
{
    ScmFake *fake = static_cast<ScmFake *>(context);
    UINT64 value = 0;
    const INT64 status = fake->Next(&value);

    ++fake->rawCalls;
    fake->lastFn = fn;
    fake->lastArginfo = arginfo;
    fake->lastArgs[0] = a0;
    fake->lastArgs[1] = a1;
    fake->lastArgs[2] = a2;
    fake->lastX6 = x6;
    if (fake->irqDisabled) {
        fake->rawSawIrqOff = true;
    } else {
        fake->rawSawIrqOn = true;
    }
    if (x1Out) {
        *x1Out = value;
    }
    if (x6Out) {
        *x6Out = 0x6000u + fake->rawCalls; /* so a resume can be seen to reuse it */
    }
    if (fake->nest) {
        QcomScmResult nested;
        fake->rawAtNest = fake->rawCalls;
        fake->sleepsAtNest = fake->sleeps;
        fake->nestedRc = qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 0x01u, nullptr, 1u,
                                     &nested);
    }
    return status;
}

void FakeSleep(void *context, UINT32 ms)
{
    ScmFake *fake = static_cast<ScmFake *>(context);
    ++fake->sleeps;
    fake->lastSleepMs = ms;
    if (fake->irqDisabled) {
        ++fake->irqOffSleeps;
    } else {
        ++fake->irqOnSleeps;
    }
}

BOOL FakeIrqDisable(void *context)
{
    ScmFake *fake = static_cast<ScmFake *>(context);
    const BOOL previous = fake->irqDisabled ? 1 : 0;
    fake->irqDisabled = true;
    return previous;
}

void FakeIrqRestore(void *context, BOOL previous)
{
    ScmFake *fake = static_cast<ScmFake *>(context);
    fake->irqDisabled = previous ? true : false;
}

/* ---- the x5-carrying MP-assign backend ------------------------------------------------ */
struct ScmX5Fake {
    INT64 status[4];
    UINT64 value[4];
    UINT32 scriptCount;
    UINT32 scriptIndex;

    UINT32 calls;
    ScmFake *ops;        /* the table in force: shares its irq bookkeeping */
    UINT64 firstFn;
    UINT64 lastFn;
    UINT64 lastArginfo;
    UINT64 lastA0;
    UINT64 lastA1;
    UINT64 lastA2;
    UINT64 lastA3X5;
    UINT64 lastX6;
    UINT64 lastX6Seen;
    bool irqDisabled;
    bool rawSawIrqOff;

    void Reset()
    {
        memset(this, 0, sizeof(*this));
        status[0] = 0;
        scriptCount = 1;
    }

    INT64 Next(UINT64 *outValue)
    {
        const UINT32 at = scriptIndex < scriptCount ? scriptIndex : scriptCount - 1;
        if (scriptIndex < scriptCount) {
            ++scriptIndex;
        }
        *outValue = value[at];
        return status[at];
    }
};

INT64 FakeRawX5(void *context, UINT64 fn, UINT64 arginfo, UINT64 a0, UINT64 a1, UINT64 a2,
                UINT64 a3_x5, UINT64 x6, UINT64 *x1Out, UINT64 *x6Out)
{
    ScmX5Fake *fake = static_cast<ScmX5Fake *>(context);
    UINT64 value = 0;
    const INT64 status = fake->Next(&value);

    if (fake->calls == 0u) {
        fake->firstFn = fn;
    }
    ++fake->calls;
    fake->lastFn = fn;
    fake->lastArginfo = arginfo;
    fake->lastA0 = a0;
    fake->lastA1 = a1;
    fake->lastA2 = a2;
    fake->lastA3X5 = a3_x5;
    fake->lastX6 = x6;
    fake->rawSawIrqOff = fake->ops ? fake->ops->irqDisabled : false;
    if (x1Out) {
        *x1Out = value;
    }
    if (x6Out) {
        *x6Out = 0x7700u + fake->calls;
    }
    return status;
}

void InstallFakeScm(ScmFake *fake)
{
    fake->Reset();
    QcomScmOps ops = {};
    ops.rawSmc = &FakeRaw;
    ops.sleepMs = &FakeSleep;
    ops.irqDisable = &FakeIrqDisable;
    ops.irqRestore = &FakeIrqRestore;
    ops.context = fake;
    CHECK_EQ(0, qcomScmSetOpsForTest(&ops));
}

void TestScmEncoding()
{
    CHECK_EQ(0x42000201u, QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE));
    CHECK_EQ(0x42000202u, QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP));
    CHECK_EQ(0x42000205u, QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_RESET));
    CHECK_EQ(0x42000206u, QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN));
    CHECK_EQ(0x42000207u, QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED));
    CHECK_EQ(0x82u, QcomScmArgs(2u, QCOM_SCM_VAL, QCOM_SCM_RW, 0u));
    CHECK_EQ(0x03u, QcomScmArgs(3u, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL));
    CHECK_EQ(0x01u, QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u));
    CHECK_EQ(0x30002u, QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P));
    /* A table with a missing member has to be refused, not discovered mid-call. */
    QcomScmOps broken = {};
    broken.rawSmc = &FakeRaw;
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmSetOpsForTest(&broken));
    CHECK(qcomScmOps() != nullptr);
}

void TestScmSingleInstructionAndIrqPolicy()
{
    ScmFake fake;
    InstallFakeScm(&fake);
    const UINT64 args[2] = {13u, 0xdead0000u};
    QcomScmResult result;

    CHECK_EQ(0, qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE, 0x82u, args, 2u, &result));
    CHECK_EQI(0, result.status);
    CHECK_EQ(1u, fake.rawCalls);
    CHECK(fake.rawSawIrqOff);
    CHECK(!fake.rawSawIrqOn);
    CHECK(!fake.irqDisabled); /* restored, not left masked */
    CHECK_EQ(0x42000201u, fake.lastFn);
    CHECK_EQ(0x82u, fake.lastArginfo);
    CHECK_EQ(13u, fake.lastArgs[0]);
    CHECK_EQ(0xdead0000u, fake.lastArgs[1]);
    CHECK_EQ(0u, fake.lastX6);
    CHECK_EQ(0u, qcomScmBusyState());

    /* INTERRUPTED (1) resumes with x0 = 1 and the x6 the monitor returned, inside the same
     * interrupt-off window; the count lands in the result. */
    fake.Reset();
    fake.scriptCount = 3;
    fake.status[0] = QCOM_SCM_INTERRUPTED;
    fake.status[1] = QCOM_SCM_INTERRUPTED;
    fake.status[2] = 0;
    fake.irqDisabled = false;
    CHECK_EQ(0, qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_RESET, 0x01u, args, 1u, &result));
    CHECK_EQ(3u, fake.rawCalls);
    CHECK_EQ(2u, result.resumes);
    CHECK(!fake.irqDisabled);
    CHECK(fake.rawSawIrqOff && !fake.rawSawIrqOn);

    /* A runaway resume loop is bounded, not infinite. */
    fake.Reset();
    fake.scriptCount = 1;
    fake.status[0] = QCOM_SCM_INTERRUPTED;
    CHECK_EQ(0, qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_RESET, 0x01u, args, 1u, &result));
    CHECK_EQI(QCOM_SCM_ETIMEDOUT, result.status);
    CHECK_EQ(QCOM_SCM_RESUME_LIMIT + 1u, fake.rawCalls);
    CHECK(!fake.irqDisabled);
    CHECK_EQ(0, qcomScmSetOpsForTest(nullptr));
}

void TestScmBusyBackoffKeepsInterruptsOn()
{
    ScmFake fake;
    InstallFakeScm(&fake);
    const UINT64 args[1] = {13u};
    QcomScmResult result;

    /* Three V2_EBUSY (-12) replies, then success: 4 SMC emissions, 3 x 30 ms backoffs, and every
     * one of those sleeps must run with interrupts ENABLED. This is D4-2 as an assertion. */
    fake.scriptCount = 4;
    fake.status[0] = QCOM_SCM_V2_EBUSY;
    fake.status[1] = QCOM_SCM_V2_EBUSY;
    fake.status[2] = QCOM_SCM_V2_EBUSY;
    fake.status[3] = 0;
    CHECK_EQ(0, qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_RESET, 0x01u, args, 1u, &result));
    CHECK_EQI(0, result.status);
    CHECK_EQ(4u, fake.rawCalls);
    CHECK_EQ(3u, result.busyRetries);
    CHECK_EQ(3u, fake.sleeps);
    CHECK_EQ(0u, fake.irqOffSleeps); /* interrupt-off backoff: zero */
    CHECK_EQ(3u, fake.irqOnSleeps);
    CHECK_EQ(30u, fake.lastSleepMs);
    CHECK(fake.rawSawIrqOff);
    CHECK(!fake.irqDisabled);
    CHECK_EQ(0u, qcomScmBusyState());

    /* The retry budget is bounded and reported: 20 backoffs, then the -12 becomes the result. */
    fake.Reset();
    fake.scriptCount = 1;
    fake.status[0] = QCOM_SCM_V2_EBUSY;
    CHECK_EQ(0, qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_RESET, 0x01u, args, 1u, &result));
    CHECK_EQI(QCOM_SCM_V2_EBUSY, result.status);
    CHECK_EQ(1u + QCOM_SCM_BUSY_LIMIT, fake.rawCalls);
    CHECK_EQ(QCOM_SCM_BUSY_LIMIT, result.busyRetries);
    CHECK_EQ(0u, fake.irqOffSleeps);
    CHECK_EQ(0, qcomScmSetOpsForTest(nullptr));
}

struct ScmShared {
    std::atomic<UINT32> active;
    std::atomic<UINT32> peak;
    std::atomic<UINT32> calls;
};

void TestScmSerialisesCallers()
{
    ScmFake fake;
    InstallFakeScm(&fake);

    /* A competitor arriving while the controller is owned waits (sleepMs) and then fails with
     * -EBUSY having emitted no SMC at all; the owner completes normally. */
    fake.nest = true;
    QcomScmResult outer;
    CHECK_EQ(0, qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 0x01u, nullptr, 1u, &outer));
    CHECK_EQI(0, outer.status);
    CHECK_EQI(QCOM_SCM_EBUSY, fake.nestedRc);
    CHECK_EQ(1u, fake.rawAtNest);        /* only the owner's instruction */
    CHECK_EQ(1u, fake.rawCalls);         /* the competitor emitted nothing */
    CHECK(fake.sleepsAtNest > 0 || fake.sleeps > 0);
    CHECK(!fake.irqDisabled);
    CHECK_EQ(0u, qcomScmBusyState());
    CHECK(qcomScmBusyState() == 0u);

    /* Two real threads: the lock admits one `smc #0` at a time. */
    ScmShared shared;
    shared.active = 0;
    shared.peak = 0;
    shared.calls = 0;

    QcomScmOps ops = {};
    ops.context = &shared;
    ops.rawSmc = [](void *context, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64 *x1,
                    UINT64 *) -> INT64 {
        ScmShared *state = static_cast<ScmShared *>(context);
        const UINT32 now = ++state->active;
        UINT32 peak = state->peak.load();
        while (now > peak && !state->peak.compare_exchange_weak(peak, now)) {
        }
        std::this_thread::sleep_for(std::chrono::microseconds(20));
        --state->active;
        ++state->calls;
        if (x1) {
            *x1 = 0;
        }
        return 0;
    };
    /* A real wait, so a waiter does not exhaust its 1000 spins while the owner is mid-call. */
    ops.sleepMs = [](void *, UINT32) { std::this_thread::sleep_for(std::chrono::microseconds(20)); };
    ops.irqDisable = [](void *) -> BOOL { return 1; };
    ops.irqRestore = [](void *, BOOL) {};
    CHECK_EQ(0, qcomScmSetOpsForTest(&ops));

    std::thread first([] {
        for (UINT32 i = 0; i < 100; ++i) {
            (void)qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 0x01u, nullptr, 1u, nullptr);
        }
    });
    std::thread second([] {
        for (UINT32 i = 0; i < 100; ++i) {
            (void)qcomScmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 0x01u, nullptr, 1u, nullptr);
        }
    });
    first.join();
    second.join();
    CHECK_EQ(200u, shared.calls.load());
    CHECK_EQ(1u, shared.peak.load()); /* never two instructions in flight */
    CHECK_EQ(0u, qcomScmBusyState());
    CHECK_EQ(0, qcomScmSetOpsForTest(nullptr));
}

void TestScmPasWrappers()
{
    ScmFake fake;
    InstallFakeScm(&fake);
    QcomScmResult result;
    UINT64 supported = 0;

    CHECK_EQ(0, qcomScmPasInitImage(13u, 0x12345000u, &result));
    CHECK_EQI(0, result.status);
    CHECK_EQ(0x42000201u, fake.lastFn);
    CHECK_EQ(0x82u, fake.lastArginfo);
    CHECK_EQ(13u, fake.lastArgs[0]);
    CHECK_EQ(0x12345000u, fake.lastArgs[1]);

    CHECK_EQ(0, qcomScmPasMemSetup(9u, 0x86e00000u, 0x500000u, &result));
    CHECK_EQ(0x42000202u, fake.lastFn);
    CHECK_EQ(0x03u, fake.lastArginfo);
    CHECK_EQ(0x500000u, fake.lastArgs[2]);

    CHECK_EQ(0, qcomScmPasAuthAndReset(9u, &result));
    CHECK_EQ(0x42000205u, fake.lastFn);
    CHECK_EQ(0x01u, fake.lastArginfo);

    CHECK_EQ(0, qcomScmPasShutdown(1u, &result));
    CHECK_EQ(0x42000206u, fake.lastFn);

    /* IS_SUPPORTED answers through x1, so 1 there is success, not failure. */
    fake.Reset();
    fake.value[0] = 1u;
    CHECK_EQ(0, qcomScmPasIsSupported(1u, &supported, &result));
    CHECK_EQ(1u, supported);
    CHECK_EQ(0x42000207u, fake.lastFn);
    CHECK_EQ(0x01u, fake.lastArginfo);

    /* qcom_scm-64.c: `return ret ?: res.a1` - a non-zero x1 is a failure too. */
    fake.Reset();
    fake.status[0] = 0;
    fake.value[0] = 7u;
    CHECK_EQI(QCOM_SCM_EFAIL, qcomScmPasAuthAndReset(9u, &result));
    fake.Reset();
    fake.status[0] = -22;
    CHECK_EQI(QCOM_SCM_EFAIL, qcomScmPasInitImage(9u, 0x1000u, &result));
    CHECK_EQ(0u, qcomScmBusyState());
    CHECK_EQ(0, qcomScmSetOpsForTest(nullptr));
}

/* ============================================================================================
 * 2. QcomMdt
 * ========================================================================================== */

void Put16(UINT8 *p, UINT32 v)
{
    p[0] = UINT8(v);
    p[1] = UINT8(v >> 8);
}

void Put32(UINT8 *p, UINT32 v)
{
    p[0] = UINT8(v);
    p[1] = UINT8(v >> 8);
    p[2] = UINT8(v >> 16);
    p[3] = UINT8(v >> 24);
}

void Put64(UINT8 *p, UINT64 v)
{
    Put32(p, (UINT32)v);
    Put32(p + 4, (UINT32)(v >> 32));
}

struct Phdr32 {
    UINT32 type;
    UINT32 flags;
    UINT32 offset;
    UINT32 paddr;
    UINT32 filesz;
    UINT32 memsz;
};

/* ELF32 little-endian, program headers right after the header. Returns header+phdr bytes. */
UINT32 BuildElf32(UINT8 *buffer, UINT32 size, const Phdr32 *phdrs, UINT32 phnum)
{
    const UINT32 table = 52u + phnum * 32u;

    if (size < table || phnum == 0u) {
        return 0;
    }
    memset(buffer, 0, size);
    buffer[0] = 0x7fu;
    buffer[1] = 'E';
    buffer[2] = 'L';
    buffer[3] = 'F';
    buffer[4] = 1u; /* ELFCLASS32 */
    buffer[5] = 1u; /* ELFDATA2LSB */
    buffer[6] = 1u;
    Put16(buffer + 16, 2u);
    Put16(buffer + 18, 40u);
    Put32(buffer + 20, 1u);
    Put32(buffer + 28, 52u);
    Put16(buffer + 40, 52u);
    Put16(buffer + 42, 32u);
    Put16(buffer + 44, phnum);
    for (UINT32 i = 0; i < phnum; ++i) {
        UINT8 *p = buffer + 52u + i * 32u;
        Put32(p + 0, phdrs[i].type);
        Put32(p + 4, phdrs[i].offset);
        Put32(p + 8, phdrs[i].paddr);
        Put32(p + 12, phdrs[i].paddr);
        Put32(p + 16, phdrs[i].filesz);
        Put32(p + 20, phdrs[i].memsz);
        Put32(p + 24, phdrs[i].flags);
        Put32(p + 28, 4u);
    }
    return table;
}

struct Phdr64 {
    UINT32 type;
    UINT32 flags;
    UINT64 offset;
    UINT64 paddr;
    UINT64 filesz;
    UINT64 memsz;
};

/* ELF64 little-endian (e_phoff = 64, 56-byte phdrs): the half the old parser refused outright. */
UINT32 BuildElf64(UINT8 *buffer, UINT32 size, const Phdr64 *phdrs, UINT32 phnum)
{
    const UINT32 table = 64u + phnum * 56u;

    if (size < table || phnum == 0u) {
        return 0;
    }
    memset(buffer, 0, size);
    buffer[0] = 0x7fu;
    buffer[1] = 'E';
    buffer[2] = 'L';
    buffer[3] = 'F';
    buffer[4] = 2u; /* ELFCLASS64 */
    buffer[5] = 1u; /* ELFDATA2LSB */
    buffer[6] = 1u;
    Put16(buffer + 16, 2u);
    Put16(buffer + 18, 183u);
    Put32(buffer + 20, 1u);
    Put64(buffer + 32, 64u); /* e_phoff */
    Put16(buffer + 52, 64u);
    Put16(buffer + 54, 56u);
    Put16(buffer + 56, phnum);
    for (UINT32 i = 0; i < phnum; ++i) {
        UINT8 *p = buffer + 64u + i * 56u;
        Put32(p + 0, phdrs[i].type);
        Put32(p + 4, phdrs[i].flags);
        Put64(p + 8, phdrs[i].offset);
        Put64(p + 16, phdrs[i].paddr);
        Put64(p + 24, phdrs[i].paddr);
        Put64(p + 32, phdrs[i].filesz);
        Put64(p + 40, phdrs[i].memsz);
        Put64(p + 48, 8u);
    }
    return table;
}

struct MdtBuffer {
    const UINT8 *data;
    UINT64 size;
};

INT32 BufferRead(void *context, UINT64 offset, void *to, BYTES length)
{
    const MdtBuffer *buffer = static_cast<const MdtBuffer *>(context);
    if (!buffer || offset > buffer->size || (UINT64)length > buffer->size - offset) {
        return -1;
    }
    memcpy(to, buffer->data + offset, length);
    return 0;
}

constexpr UINT32 kSeg1Len = 0x100u;
constexpr UINT32 kSeg2Len = 0x80u;
constexpr UINT32 kHashLen = 0x20u;

/* The split fixture: header at 0, two PT_LOAD pieces (relocatable or not), hash at .b03. */
void BuildSplit(UINT8 *image, UINT32 size, bool relocatable, UINT64 basePaddr)
{
    Phdr32 phdrs[4];
    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u;
    phdrs[0].filesz = 52u + 4u * 32u;
    phdrs[1].type = 1u;
    phdrs[1].flags = relocatable ? QCOM_MDT_RELOCATABLE : 0u;
    phdrs[1].paddr = (UINT32)basePaddr;
    phdrs[1].filesz = kSeg1Len;
    phdrs[1].memsz = 0x200u;
    phdrs[2].type = 1u;
    phdrs[2].flags = relocatable ? QCOM_MDT_RELOCATABLE : 0u;
    phdrs[2].paddr = (UINT32)(basePaddr + 0x400u);
    phdrs[2].filesz = kSeg2Len;
    phdrs[2].memsz = 0x100u;
    phdrs[3].type = 0u;
    phdrs[3].flags = QCOM_MDT_TYPE_HASH;
    phdrs[3].offset = 0u; /* a split .bNN carries the whole file */
    phdrs[3].filesz = kHashLen;
    BuildElf32(image, size, phdrs, 4u);
}

static UINT8 g_image[0x1000];
static UINT8 g_b01[kSeg1Len];
static UINT8 g_b02[kSeg2Len];
static UINT8 g_b03[kHashLen];

void FillPattern(UINT8 *p, UINT32 len, UINT8 seed)
{
    for (UINT32 i = 0; i < len; ++i) {
        p[i] = UINT8(seed + i);
    }
}

/* The MP assign is the call that decides whether the SLPI's Sensors PD can touch our pages at
 * all: it is pinned here byte for byte so a wrong offset cannot reach a device. */
void TestScmAssignMem()
{
    ScmFake fake;
    ScmX5Fake x5;
    alignas(4096) static UINT8 scratch[QCOM_SCM_ASSIGN_SCRATCH_BYTES];
    UINT8 *base = scratch;
    const UINT64 scratchPa = 0xd9000000ull;
    const UINT64 memPa = 0xd9ca8000ull;
    const UINT64 memSize = 86016ull;   /* the FastRPC DMA pool: 21 pages */
    QcomScmVmPerm dest[8];
    QcomScmResult result;
    INT32 rc;

    /* The encoding itself: seven slots, alternating address/value. */
    CHECK_EQ(0x1117u, QcomScmArgs7(7u, QCOM_SCM_RO, QCOM_SCM_VAL, QCOM_SCM_RO, QCOM_SCM_VAL,
                                   QCOM_SCM_RO, QCOM_SCM_VAL, QCOM_SCM_VAL));
    CHECK_EQ(0x42000C16u, QcomScmFn(QCOM_SCM_SVC_MP, QCOM_SCM_MP_ASSIGN));

    InstallFakeScm(&fake);
    memset(&x5, 0, sizeof(x5));
    x5.Reset();
    x5.ops = &fake;
    qcomScmSetRawX5ForTest(&FakeRawX5, &x5);

    dest[0].vmid = QCOM_SCM_VMID_HLOS;
    dest[0].perm = QCOM_SCM_PERM_RW;
    dest[1].vmid = QCOM_SCM_VMID_SSC_Q6;
    dest[1].perm = QCOM_SCM_PERM_RW;

    rc = qcomScmAssignMem(memPa, memSize, scratchPa, base, QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                          QCOM_SCM_VMID_HLOS, dest, 2u, &result);
    CHECK_EQI(0, rc);
    CHECK_EQ(512u, QCOM_SCM_ASSIGN_SCRATCH_BYTES); /* 64 + 64 + 64 + 8 x 24 = 384 <= 512 */
    CHECK_EQ(1u, x5.calls);
    CHECK_EQ(0x42000C16ull, x5.lastFn);
    CHECK_EQ(0x1117ull, x5.lastArginfo);
    CHECK_EQ(scratchPa + 0x80u, x5.lastA0);   /* mem_map array (x2) */
    CHECK_EQ(16ull, x5.lastA1);               /* its byte count (x3) */
    CHECK_EQ(scratchPa + 0x40u, x5.lastA2);   /* the source VM list (x4) */
    CHECK_EQ(scratchPa, x5.lastA3X5);         /* the extended argument block (x5) */
    CHECK_EQ(0ull, x5.lastX6);
    CHECK(x5.rawSawIrqOff);                   /* one instruction, interrupts masked */
    CHECK_EQ(0u, fake.irqOffSleeps);

    /* ext: { 4, the dest array address, dest bytes, 0 }. */
    CHECK_EQ(4ull, Read64(base + 0x00u));
    CHECK_EQ(scratchPa + 0xC0u, Read64(base + 0x08u));
    CHECK_EQ(48ull, Read64(base + 0x10u));
    CHECK_EQ(0ull, Read64(base + 0x18u));
    /* src: the owner we are handing the pages over from. */
    CHECK_EQ((unsigned long long)QCOM_SCM_VMID_HLOS, Read32(base + 0x40u));
    /* mem_map: exactly the pool the engine allocated. */
    CHECK_EQ(memPa, Read64(base + 0x80u));
    CHECK_EQ(memSize, Read64(base + 0x88u));
    /* dest[0] = HLOS RW, dest[1] = SSC_Q6 RW, both 24 bytes wide, ctx fields zero. */
    CHECK_EQ((unsigned long long)QCOM_SCM_VMID_HLOS, Read32(base + 0xC0u));
    CHECK_EQ((unsigned long long)QCOM_SCM_PERM_RW, Read32(base + 0xC4u));
    CHECK_EQ(0ull, Read64(base + 0xC8u));
    CHECK_EQ(0ull, Read32(base + 0xD0u));
    CHECK_EQ(0ull, Read32(base + 0xD4u));
    CHECK_EQ((unsigned long long)QCOM_SCM_VMID_SSC_Q6, Read32(base + 0xD8u));
    CHECK_EQ((unsigned long long)QCOM_SCM_PERM_RW, Read32(base + 0xDCu));
    CHECK_EQ(0ull, Read64(base + 0xE0u));
    CHECK_EQ(0ull, Read32(base + 0xE8u));
    CHECK_EQ(0ull, Read32(base + 0xECu));

    /* An INTERRUPTED call is resumed with x0 = 1 and the x6 the monitor handed back. */
    x5.Reset();
    x5.status[0] = QCOM_SCM_INTERRUPTED;
    x5.status[1] = 0;
    x5.value[0] = 0x1234u;
    x5.scriptCount = 2;
    rc = qcomScmAssignMem(memPa, memSize, scratchPa, base, QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                          QCOM_SCM_VMID_HLOS, dest, 2u, &result);
    CHECK_EQI(0, rc);
    CHECK_EQ(2u, x5.calls);
    CHECK_EQ(1u, result.resumes);
    CHECK_EQ(0x7700ull + 1ull, x5.lastX6);            /* resumed with the returned x6 */
    CHECK_EQ(0x1ull, x5.lastFn);                      /* ... as x0 = 1 */
    CHECK_EQ(0x42000C16ull, x5.firstFn);              /* the first call used the real fn */

    /* V2_EBUSY backs off 30 ms with interrupts ENABLED, then retries the real function id. */
    x5.Reset();
    x5.status[0] = QCOM_SCM_V2_EBUSY;
    x5.status[1] = 0;
    x5.scriptCount = 2;
    fake.Reset();
    rc = qcomScmAssignMem(memPa, memSize, scratchPa, base, QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                          QCOM_SCM_VMID_HLOS, dest, 2u, &result);
    CHECK_EQI(0, rc);
    CHECK_EQ(1u, fake.irqOnSleeps);
    CHECK_EQ(30u, fake.lastSleepMs);
    CHECK_EQI(1, static_cast<int>(result.busyRetries));
    CHECK_EQ(2u, x5.calls);

    /* A refused assign is EFAIL, and the raw status/value are kept for the log line. */
    x5.Reset();
    x5.status[0] = 2;
    rc = qcomScmAssignMem(memPa, memSize, scratchPa, base, QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                          QCOM_SCM_VMID_HLOS, dest, 2u, &result);
    CHECK_EQI(QCOM_SCM_EFAIL, rc);
    CHECK_EQI(2, static_cast<int>(result.status));
    x5.Reset();
    x5.value[0] = 0x99u;   /* x0 == 0 but a non-zero x1 is still a failure */
    rc = qcomScmAssignMem(memPa, memSize, scratchPa, base, QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                          QCOM_SCM_VMID_HLOS, dest, 2u, &result);
    CHECK_EQI(QCOM_SCM_EFAIL, rc);
    CHECK_EQ(0x99ull, result.value);

    /* Every argument rule, and none of them may reach the monitor. */
    x5.Reset();
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, 0u, scratchPa, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa + 4u, memSize, scratchPa, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize + 1u, scratchPa, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, nullptr,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, base, 256u,
                                                 QCOM_SCM_VMID_HLOS, dest, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa + 8u, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, nullptr, 2u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 0u, &result));
    CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, base,
                                                 QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                 QCOM_SCM_VMID_HLOS, dest, 9u, &result));
    {
        /* Unsorted and duplicate VM lists are argument errors, not something to sort for the
         * caller: the monitor walks the table in order. */
        QcomScmVmPerm bad[2];

        bad[0].vmid = QCOM_SCM_VMID_SSC_Q6;
        bad[0].perm = QCOM_SCM_PERM_RW;
        bad[1].vmid = QCOM_SCM_VMID_HLOS;
        bad[1].perm = QCOM_SCM_PERM_RW;
        CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, base,
                                                     QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                     QCOM_SCM_VMID_HLOS, bad, 2u, &result));
        bad[0].vmid = QCOM_SCM_VMID_HLOS;
        bad[1].vmid = QCOM_SCM_VMID_HLOS;
        CHECK_EQI(QCOM_SCM_EBADARG, qcomScmAssignMem(memPa, memSize, scratchPa, base,
                                                     QCOM_SCM_ASSIGN_SCRATCH_BYTES,
                                                     QCOM_SCM_VMID_HLOS, bad, 2u, &result));
    }
    CHECK_EQ(0u, x5.calls);   /* not one rejected argument reached the secure monitor */

    qcomScmSetRawX5ForTest(nullptr, nullptr);
    CHECK_EQ(0, qcomScmSetOpsForTest(nullptr));
}

void TestMdtElf32Split()
{
    MdtBuffer view;
    QcomMdtImage image;
    QcomMdtPiece piece;

    BuildSplit(g_image, sizeof(g_image), true, 0x4000u);
    view.data = g_image;
    view.size = sizeof(g_image);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
    CHECK_EQ(4u, image.count);
    CHECK_EQ(4u, qcom_mdt_piece_count(&image));
    CHECK_EQ(QCOM_MDT_ELFCLASS32, image.elf_class);
    CHECK_EQ(52u + 4u * 32u, image.header_size);
    CHECK_EQ(3u, image.hash_index);
    CHECK_EQ(kHashLen, image.hash_size);
    CHECK_EQ(0x4000u, image.min_paddr);
    CHECK_EQ(0x4500u, image.max_end);
    CHECK_EQ(0x500u, image.reloc_span);
    CHECK_EQ(0x1000u, image.aligned_span);
    CHECK_EQ(0x1000u, qcom_mdt_aligned_span(&image));
    CHECK_EQ(1u, image.relocatable);
    CHECK_EQ(52u + 4u * 32u + kHashLen, qcom_mdt_metadata_size(&image));

    CHECK_EQ(QcomMdtOk, qcom_mdt_piece_layout(&image, 0u, &piece));
    CHECK_EQ(0u, piece.loadable);
    CHECK_EQ(0u, piece.offset);
    CHECK_EQ(QcomMdtOk, qcom_mdt_piece_layout(&image, 1u, &piece));
    CHECK_EQ(1u, piece.loadable);
    CHECK_EQ(0u, piece.offset);
    CHECK_EQ(0x200u, piece.memory_size);
    CHECK_EQ(QcomMdtOk, qcom_mdt_piece_layout(&image, 2u, &piece));
    CHECK_EQ(0x400u, piece.offset);
    CHECK_EQ(QcomMdtOk, qcom_mdt_piece_layout(&image, 3u, &piece));
    CHECK_EQ(1u, piece.hash);
    CHECK_EQ(0u, piece.offset);
    CHECK_EQ(QcomMdtOutside, qcom_mdt_piece_layout(&image, 4u, &piece));

    CHECK_EQ(QcomMdtOk, qcom_mdt_check_carveout(&image, 0x80000000u, 0x1000u));
    CHECK_EQ(QcomMdtNoSpace, qcom_mdt_check_carveout(&image, 0x80000000u, 0x400u));

    /* Split metadata: header part then the hash as it sits behind the headers. */
    {
        UINT8 metadata[0x1000];
        memset(metadata, 0xCC, sizeof(metadata));
        CHECK_EQ(QcomMdtOk, qcom_mdt_metadata(&image, &BufferRead, &view, metadata,
                                              sizeof(metadata)));
        CHECK_EQ(0, memcmp(metadata, g_image, image.header_size));
        CHECK_EQ(QcomMdtNoSpace, qcom_mdt_metadata(&image, &BufferRead, &view, metadata, 16u));

        /* ... and the buffer variant reads the hash from its own p_offset, so an image whose hash
         * is not behind the headers still produces the same blob. */
        Put32(g_image + 52u + 3u * 32u + 4u, 0x800u); /* hash p_offset = 0x800 */
        for (UINT32 i = 0; i < kHashLen; ++i) {
            g_image[0x800u + i] = UINT8(0xA0u + i);
        }
        CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
        CHECK_EQ(0x800u, image.segment[image.hash_index].file_offset);
        memset(metadata, 0, sizeof(metadata));
        CHECK_EQ(QcomMdtOk, qcom_mdt_metadata_buffer(&image, g_image, sizeof(g_image), metadata,
                                                     sizeof(metadata)));
        CHECK_EQ(0, memcmp(metadata, g_image, image.header_size));
        CHECK_EQ(0xA0u, metadata[image.header_size]);
    }

    /* Header 0 may legitimately leave p_filesz empty (the video fixtures and the old Iris2Pas
     * parser both derive the header length from e_phoff + e_phnum * e_phentsize); the metadata
     * still has to carry the complete program-header table, so the parser takes the larger of the
     * two. */
    {
        Put32(g_image + 52u + 16u, 0u); /* phdr[0].p_filesz = 0 */
        CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
        CHECK_EQ(52u + 4u * 32u, image.header_size);
        UINT8 metadata[0x1000];
        memset(metadata, 0, sizeof(metadata));
        CHECK_EQ(QcomMdtOk, qcom_mdt_metadata_buffer(&image, g_image, sizeof(g_image), metadata,
                                                     sizeof(metadata)));
        CHECK_EQ(0, memcmp(metadata, g_image, image.header_size));
        BuildSplit(g_image, sizeof(g_image), true, 0x4000u);
        CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
    }

    /* A fixed (non-relocatable) image is checked against the carveout addresses instead. */
    BuildSplit(g_image, sizeof(g_image), false, 0x80001000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
    CHECK_EQ(0u, image.relocatable);
    CHECK_EQ(QcomMdtOk, qcom_mdt_check_carveout(&image, 0x80000000u, 0x2000u));
    CHECK_EQ(QcomMdtOutside, qcom_mdt_check_carveout(&image, 0x80000000u, 0x100u));
}

void TestMdtElf64()
{
    UINT8 image[0x800];
    Phdr64 phdrs[3];
    QcomMdtImage parsed;
    QcomMdtPiece piece;

    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u;
    phdrs[0].filesz = 64u + 3u * 56u;
    phdrs[1].type = 1u;
    phdrs[1].flags = QCOM_MDT_RELOCATABLE;
    phdrs[1].offset = 0x200u;
    phdrs[1].paddr = 0x100000000ull; /* above 4 GiB: the ELF32 field could not hold it */
    phdrs[1].filesz = 0x100u;
    phdrs[1].memsz = 0x200u;
    phdrs[2].type = 0u;
    phdrs[2].flags = QCOM_MDT_TYPE_HASH;
    phdrs[2].offset = 0x600u;
    phdrs[2].filesz = 0x40u;
    CHECK_EQ(64u + 3u * 56u, BuildElf64(image, sizeof(image), phdrs, 3u));

    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&parsed, image, sizeof(image)));
    CHECK_EQ(QCOM_MDT_ELFCLASS64, parsed.elf_class);
    CHECK_EQ(56u, parsed.phentsize);
    CHECK_EQ(64u, parsed.phoff);
    CHECK_EQ(3u, parsed.count);
    CHECK_EQ(0x100000000ull, parsed.min_paddr);
    CHECK_EQ(0x100000200ull, parsed.max_end);
    CHECK_EQ(0x200u, parsed.reloc_span);
    CHECK_EQ(0x1000u, parsed.aligned_span);
    CHECK_EQ(2u, parsed.hash_index);
    CHECK_EQ(0x40u, parsed.hash_size);
    CHECK_EQ(1u, parsed.relocatable);
    CHECK_EQ(QcomMdtOk, qcom_mdt_piece_layout(&parsed, 1u, &piece));
    CHECK_EQ(0u, piece.offset);
    CHECK_EQ(0x100u, piece.file_size);

    {
        UINT8 metadata[0x1000];
        memset(metadata, 0xCC, sizeof(metadata));
        CHECK_EQ(QcomMdtOk, qcom_mdt_metadata_buffer(&parsed, image, sizeof(image), metadata,
                                                     sizeof(metadata)));
        CHECK_EQ(0, memcmp(metadata, image, parsed.header_size));
        CHECK_EQ(0, memcmp(metadata + parsed.header_size, image + 0x600u, 0x40u));
    }

    /* A 32-bit-only class byte, a bad phdr size and a bad magic all have to be refused. */
    image[4] = 3u;
    CHECK_EQ(QcomMdtNotElf, qcom_mdt_parse_buffer(&parsed, image, sizeof(image)));
    image[4] = 2u;
    Put16(image + 54, 32u);
    CHECK_EQ(QcomMdtBadHeaders, qcom_mdt_parse_buffer(&parsed, image, sizeof(image)));
}

void TestMdtRejects()
{
    QcomMdtImage image;
    MdtBuffer view;
    UINT8 small[64];
    Phdr32 phdrs[2];

    CHECK_EQ(QcomMdtReadError, qcom_mdt_parse(&image, 0x100u, nullptr, nullptr));

    BuildSplit(g_image, sizeof(g_image), true, 0x4000u);
    view.data = g_image;
    view.size = sizeof(g_image);
    CHECK_EQ(QcomMdtTooSmall, qcom_mdt_parse(&image, 16u, &BufferRead, &view));
    g_image[0] = 0x5Au;
    CHECK_EQ(QcomMdtNotElf, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
    BuildSplit(g_image, sizeof(g_image), true, 0x4000u);
    (void)small;

    /* A truncated header table is refused rather than read out of bounds. */
    Put32(g_image + 28u, 0xFF00u);
    CHECK_EQ(QcomMdtBadHeaders, qcom_mdt_parse(&image, view.size, &BufferRead, &view));

    /* Too many program headers. */
    BuildSplit(g_image, sizeof(g_image), true, 0x4000u);
    Put16(g_image + 44u, (UINT32)(QCOM_MDT_MAX_SEGMENTS + 1u));
    CHECK_EQ(QcomMdtTooMany, qcom_mdt_parse(&image, view.size, &BufferRead, &view));

    /* No PT_LOAD at all. */
    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u;
    phdrs[0].filesz = 52u + 2u * 32u;
    phdrs[1].type = 0u;
    phdrs[1].flags = QCOM_MDT_TYPE_HASH;
    phdrs[1].filesz = 0x20u;
    BuildElf32(g_image, sizeof(g_image), phdrs, 2u);
    CHECK_EQ(QcomMdtNoSegments, qcom_mdt_parse(&image, view.size, &BufferRead, &view));

    /* p_filesz > p_memsz is not a loadable image. */
    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u;
    phdrs[0].filesz = 52u + 2u * 32u;
    phdrs[1].type = 1u;
    phdrs[1].paddr = 0x4000u;
    phdrs[1].filesz = 0x200u;
    phdrs[1].memsz = 0x100u;
    BuildElf32(g_image, sizeof(g_image), phdrs, 2u);
    CHECK_EQ(QcomMdtBadHeaders, qcom_mdt_parse(&image, view.size, &BufferRead, &view));

    /* 32-bit p_paddr + p_memsz wrapping past 4 GiB is refused, not truncated. */
    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u;
    phdrs[0].filesz = 52u + 2u * 32u;
    phdrs[1].type = 1u;
    phdrs[1].paddr = 0xFFFFF000u;
    phdrs[1].filesz = 0x10u;
    phdrs[1].memsz = 0x2000u;
    BuildElf32(g_image, sizeof(g_image), phdrs, 2u);
    CHECK_EQ(QcomMdtBadHeaders, qcom_mdt_parse(&image, view.size, &BufferRead, &view));
}

/* ============================================================================================
 * 3. QcomPas
 * ========================================================================================== */

constexpr UINT64 kRamBase = 0x80000000ull;
constexpr UINT64 kRamBytes = 0x00800000ull; /* 8 MiB of fake DRAM */
constexpr UINT64 kMetaBase = 0x40000000ull;
constexpr UINT64 kMetaBytes = 0x00010000ull;

static UINT8 g_ram[kRamBytes];
static UINT8 g_meta[kMetaBytes];

enum {
    EV_MAP = 1,
    EV_UNMAP,
    EV_ALLOC,
    EV_FREE,
    EV_INIT,
    EV_MEMSETUP,
    EV_AUTH,
    EV_CLEAN,
    EV_BARRIER,
    EV_WRITE,
    EV_ZERO,
};

struct PasFake {
    UINT32 events[256];
    UINT32 eventCount;

    UINT32 maps;
    UINT32 unmaps;
    UINT32 allocs;
    UINT32 frees;
    UINT32 writes;
    UINT32 zeros;
    UINT32 cleans;
    UINT32 barriers;
    UINT32 scmCalls;

    bool oob;
    bool authWhileMapped;
    bool failInit;
    bool failMem;
    bool failAuth;
    bool failShutdown;
    bool failSegment;       /* the provider refuses every piece */
    bool failHash;          /* only the hash piece is refused */
    UINT64 memSetupBytes;
    UINT64 memSetupPa;
    UINT32 mapBytes;
    UINT64 metaAllocBytes;

    void Reset()
    {
        memset(this, 0, sizeof(*this));
        memset(g_ram, 0xCC, sizeof(g_ram));
        memset(g_meta, 0xEE, sizeof(g_meta));
    }

    void Push(UINT32 event)
    {
        if (eventCount < sizeof(events) / sizeof(events[0])) {
            events[eventCount++] = event;
        }
    }

    INT32 IndexOf(UINT32 event) const
    {
        for (UINT32 i = 0; i < eventCount; ++i) {
            if (events[i] == event) {
                return (INT32)i;
            }
        }
        return -1;
    }

    UINT32 Count(UINT32 event) const
    {
        UINT32 count = 0;
        for (UINT32 i = 0; i < eventCount; ++i) {
            if (events[i] == event) {
                ++count;
            }
        }
        return count;
    }
};

PasFake g_pasFake;

bool RamAt(UINT64 pa, UINT64 len, UINT8 **at)
{
    if (pa >= kRamBase && pa - kRamBase <= kRamBytes && len <= kRamBytes - (pa - kRamBase)) {
        *at = &g_ram[pa - kRamBase];
        return true;
    }
    if (pa >= kMetaBase && pa - kMetaBase <= kMetaBytes && len <= kMetaBytes - (pa - kMetaBase)) {
        *at = &g_meta[pa - kMetaBase];
        return true;
    }
    g_pasFake.oob = true;
    return false;
}

void *FakeMap(void *, UINT64 pa, UINT64 size)
{
    UINT8 *at = nullptr;
    ++g_pasFake.maps;
    g_pasFake.Push(EV_MAP);
    g_pasFake.mapBytes = (UINT32)size;
    if (!RamAt(pa, size, &at)) {
        return nullptr;
    }
    return at;
}

void FakeUnmap(void *, void *)
{
    ++g_pasFake.unmaps;
    g_pasFake.Push(EV_UNMAP);
}

INT32 FakeAllocMeta(void *, UINT64 bytes, UINT64 *paOut, void **vaOut)
{
    ++g_pasFake.allocs;
    g_pasFake.Push(EV_ALLOC);
    if (bytes > kMetaBytes) {
        return -1;
    }
    g_pasFake.metaAllocBytes = bytes;
    *paOut = kMetaBase;
    *vaOut = g_meta;
    return 0;
}

void FakeFreeMeta(void *, void *, UINT64, UINT64)
{
    ++g_pasFake.frees;
    g_pasFake.Push(EV_FREE);
}

void FakeWrite(void *, UINT64 pa, const UINT8 *src, UINT64 len)
{
    UINT8 *at = nullptr;
    ++g_pasFake.writes;
    g_pasFake.Push(EV_WRITE);
    if (RamAt(pa, len, &at) && src) {
        memcpy(at, src, (size_t)len);
    }
}

void FakeZero(void *, UINT64 pa, UINT64 len)
{
    UINT8 *at = nullptr;
    ++g_pasFake.zeros;
    g_pasFake.Push(EV_ZERO);
    if (RamAt(pa, len, &at)) {
        memset(at, 0, (size_t)len);
    }
}

void FakeClean(void *, const void *, UINT64, UINT64)
{
    ++g_pasFake.cleans;
    g_pasFake.Push(EV_CLEAN);
}

void FakeBarrier(void *)
{
    ++g_pasFake.barriers;
    g_pasFake.Push(EV_BARRIER);
}

void InstallFakePas(QcomPasMemOps *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->mapCarveout = &FakeMap;
    ops->unmapCarveout = &FakeUnmap;
    ops->allocMeta = &FakeAllocMeta;
    ops->freeMeta = &FakeFreeMeta;
    ops->writeRange = &FakeWrite;
    ops->zeroRange = &FakeZero;
    ops->cleanDcache = &FakeClean;
    ops->barrier = &FakeBarrier;
    ops->context = &g_pasFake;
}

INT32 FakePasScm(void *, UINT32 cmd, UINT32 arginfo, const UINT64 *args, UINT32, UINT64 *ret0)
{
    ++g_pasFake.scmCalls;
    switch (cmd) {
    case QCOM_SCM_PAS_INIT_IMAGE:
        g_pasFake.Push(EV_INIT);
        if (arginfo != 0x82u) {
            return -1;
        }
        return g_pasFake.failInit ? -1 : 0;
    case QCOM_SCM_PAS_MEM_SETUP:
        g_pasFake.Push(EV_MEMSETUP);
        if (arginfo != 0x03u) {
            return -1;
        }
        g_pasFake.memSetupPa = args[1];
        g_pasFake.memSetupBytes = args[2];
        return g_pasFake.failMem ? -1 : 0;
    case QCOM_SCM_PAS_AUTH_RESET:
        g_pasFake.Push(EV_AUTH);
        if (g_pasFake.maps != g_pasFake.unmaps) {
            g_pasFake.authWhileMapped = true;
        }
        if (ret0) {
            *ret0 = 0;
        }
        return g_pasFake.failAuth ? -1 : 0;
    default:
        if (ret0) {
            *ret0 = 0;
        }
        return g_pasFake.failShutdown ? -1 : 0;
    }
}

/* The split firmware the video consumer loads: venus.mdt + venus.b01/b02/b03. */
struct SplitFixture {
    const UINT8 *segments[3];
    UINT32 lengths[3];
};

SplitFixture g_split;

void BuildSplitFirmware(bool relocatable, UINT64 basePaddr)
{
    BuildSplit(g_image, sizeof(g_image), relocatable, basePaddr);
    FillPattern(g_b01, kSeg1Len, 0x10);
    FillPattern(g_b02, kSeg2Len, 0x40);
    FillPattern(g_b03, kHashLen, 0x80);
    g_split.segments[0] = g_b01;
    g_split.segments[1] = g_b02;
    g_split.segments[2] = g_b03;
    g_split.lengths[0] = kSeg1Len;
    g_split.lengths[1] = kSeg2Len;
    g_split.lengths[2] = kHashLen;
}

INT32 SplitProvider(void *, UINT32 index, UINT64 offset, UINT8 *dst, UINT64 len)
{
    if (index < 1u || index > 3u) {
        return -1;
    }
    const UINT32 logical = index - 1u;
    if (g_pasFake.failSegment) {
        return -1;
    }
    if (g_pasFake.failHash && logical == 2u) {
        return -1;
    }
    if (offset > g_split.lengths[logical] || len > g_split.lengths[logical] - offset) {
        g_pasFake.oob = true;
        return -1;
    }
    memcpy(dst, g_split.segments[logical] + offset, (size_t)len);
    return 0;
}

/* ELF header part of the .mdt for the metadata blob. */
INT32 SplitMdtRead(void *, UINT64 offset, void *to, BYTES length)
{
    if (offset > sizeof(g_image) || (UINT64)length > sizeof(g_image) - offset) {
        return -1;
    }
    memcpy(to, g_image + offset, length);
    return 0;
}

/* The monolithic a650_zap.elf shape: header, one relocatable PT_LOAD, hash at its own offset. */
void BuildZapFirmware(bool relocatable, UINT64 basePaddr)
{
    Phdr32 phdrs[3];

    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u;
    phdrs[0].filesz = 52u + 3u * 32u;
    phdrs[1].type = 1u;
    phdrs[1].flags = relocatable ? QCOM_MDT_RELOCATABLE : 0u;
    phdrs[1].offset = 0x200u;
    phdrs[1].paddr = (UINT32)basePaddr;
    phdrs[1].filesz = kSeg1Len;
    phdrs[1].memsz = 0x180u;
    phdrs[2].type = 0u;
    phdrs[2].flags = QCOM_MDT_TYPE_HASH;
    phdrs[2].offset = 0x600u;
    phdrs[2].filesz = kHashLen;
    BuildElf32(g_image, sizeof(g_image), phdrs, 3u);
    FillPattern(g_image + 0x200u, kSeg1Len, 0x30);
    FillPattern(g_image + 0x600u, kHashLen, 0x60);
}

/* Runs one configuration. Callers fill the request, then assert on g_pasFake and g_ram. */
INT32 RunPas(QcomMdtImage *image, QcomPasSource *source, const QcomPasPolicy *policy, UINT32 pasId,
              UINT64 carveoutPa, UINT64 carveoutSize, UINT64 metaPa, UINT64 metaBytes,
              QcomPasResult *result, const QcomPasMemOps *ops)
{
    QcomPasRequest request;

    memset(&request, 0, sizeof(request));
    request.image = image;
    request.source = source;
    request.policy = policy;
    request.pasId = pasId;
    request.carveoutPa = carveoutPa;
    request.carveoutSize = carveoutSize;
    request.metaPa = metaPa;
    request.metaBytes = metaBytes;
    request.scm = &FakePasScm;
    request.scmContext = &g_pasFake;
    return qcomPasLoad(&request, ops, result);
}

void TestPasZapPolicy()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase;
    const UINT64 carveoutSize = 0x2000u;

    g_pasFake.Reset();
    InstallFakePas(&ops);
    BuildZapFirmware(true, 0x1000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&image, g_image, sizeof(g_image)));
    memset(&source, 0, sizeof(source));
    source.imageData = g_image;
    source.imageSize = sizeof(g_image);

    CHECK_EQ(QcomPasOk, RunPas(&image, &source, &kQcomPasZapPolicy, QCOM_SCM_PAS_ID_GPU, carveout,
                               carveoutSize, 0u, 0u, &result, &ops));
    CHECK_EQ(QcomPasOk, result.status);
    CHECK_EQ(1u, result.segments);
    CHECK_EQ(0x180u, result.loadedBytes);
    CHECK_EQ(1u, result.maps);
    CHECK_EQ(0x1000u, result.imageSpan);
    CHECK_EQ(QCOM_PAS_META_ALLOC_DMA32, result.metaPolicy);
    CHECK_EQ(0x1000u, result.metaBytes);
    CHECK_EQ(kMetaBase, result.metaPa);
    CHECK_EQ(1u, result.relocatable);

    /* One mapping, taken once and released before auth; nothing written outside the regions. */
    CHECK_EQ(1u, g_pasFake.maps);
    CHECK_EQ(1u, g_pasFake.unmaps);
    CHECK_EQ(1u, g_pasFake.Count(EV_MAP));
    CHECK_EQ(1u, g_pasFake.Count(EV_UNMAP));
    CHECK(!g_pasFake.authWhileMapped);
    CHECK(g_pasFake.IndexOf(EV_UNMAP) >= 0);
    CHECK(g_pasFake.IndexOf(EV_UNMAP) < g_pasFake.IndexOf(EV_AUTH));
    CHECK(g_pasFake.IndexOf(EV_INIT) < g_pasFake.IndexOf(EV_MEMSETUP));
    CHECK(g_pasFake.IndexOf(EV_MEMSETUP) < g_pasFake.IndexOf(EV_MEMSETUP) + 1);
    CHECK(g_pasFake.IndexOf(EV_BARRIER) >= 0);
    CHECK(!g_pasFake.oob);
    CHECK_EQ(0u, g_pasFake.writes); /* the carveout was mapped: block memcpy, no range writes */

    /* The metadata blob is the ELF header part followed by the hash from its own p_offset. */
    CHECK_EQ(0, memcmp(g_meta, g_image, image.header_size));
    CHECK_EQ(0, memcmp(g_meta + image.header_size, g_image + 0x600u, kHashLen));
    CHECK_EQ(0u, g_meta[image.header_size + kHashLen]);

    /* MEM_SETUP: page-aligned end-of-image span, the carveout base, pas id 13. */
    CHECK_EQ(1u, g_pasFake.Count(EV_MEMSETUP));
    CHECK_EQ(carveout, g_pasFake.memSetupPa);
    CHECK_EQ(0x1000u, g_pasFake.memSetupBytes);

    /* The piece landed at the region base with its .bss tail zeroed. */
    CHECK_EQ(0x30u, g_ram[0]);
    CHECK_EQ(UINT8(0x30u + kSeg1Len - 1u), g_ram[kSeg1Len - 1u]);
    CHECK_EQ(0u, g_ram[kSeg1Len]);
    CHECK_EQ(0u, g_ram[0x17F]);

    /* retainMeta: the descriptor is the consumer's, so nothing was freed. */
    CHECK_EQ(0u, g_pasFake.frees);
    CHECK_EQ(1u, g_pasFake.allocs);
    CHECK_EQ(0x1000u, g_pasFake.metaAllocBytes);
}

void TestPasZapFixedImage()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase;
    const UINT64 carveoutSize = 0x2000u;

    g_pasFake.Reset();
    InstallFakePas(&ops);
    BuildZapFirmware(false, carveout + 0x100u); /* p_paddr already inside the carveout */
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&image, g_image, sizeof(g_image)));
    memset(&source, 0, sizeof(source));
    source.imageData = g_image;
    source.imageSize = sizeof(g_image);

    CHECK_EQ(QcomPasOk, RunPas(&image, &source, &kQcomPasZapPolicy, QCOM_SCM_PAS_ID_GPU, carveout,
                               carveoutSize, 0u, 0u, &result, &ops));
    CHECK_EQ(0u, result.relocatable);
    CHECK_EQ(0u, g_pasFake.Count(EV_MEMSETUP)); /* fixed image: no PAS_MEM_SETUP */
    CHECK_EQ(1u, g_pasFake.Count(EV_INIT));
    CHECK_EQ(1u, g_pasFake.Count(EV_AUTH));
    CHECK_EQ(0x30u, g_ram[0x100u]); /* absolute placement */
    CHECK(!g_pasFake.oob);

    /* The same image, but its p_paddr falls outside the carveout: refused before any SCM call. */
    g_pasFake.Reset();
    BuildZapFirmware(false, 0x4000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&image, g_image, sizeof(g_image)));
    CHECK_EQ(QcomPasOutOfRange, RunPas(&image, &source, &kQcomPasZapPolicy,
                                       QCOM_SCM_PAS_ID_GPU, carveout, carveoutSize, 0u, 0u,
                                       &result, &ops));
    CHECK_EQ(0u, g_pasFake.scmCalls);
    CHECK_EQ(0u, g_pasFake.maps);
    CHECK_EQ(0u, g_pasFake.writes);
}

void TestPasVenusPolicy()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    /* The real pil_video_region is 0x86e00000 + 5 MiB; the fake DRAM window is 8 MiB, so the same
     * geometry is reproduced at an address the fake backend can actually serve. */
    const UINT64 carveout = kRamBase + 0x200000u;
    const UINT64 carveoutSize = 0x40000ull;

    BuildSplitFirmware(true, 0x4000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, sizeof(g_image), &SplitMdtRead, nullptr));
    memset(&source, 0, sizeof(source));
    source.read = &SplitMdtRead;
    source.copySegment = &SplitProvider;

    /* No mapping available means the range-callback path is used, which is exactly the path the
     * video consumer's own host tests take. */
    InstallFakePas(&ops);
    ops.mapCarveout = nullptr;
    g_pasFake.Reset();

    CHECK_EQ(QcomPasOk,
             RunPas(&image, &source, &kQcomPasVenusPolicy, QCOM_SCM_PAS_ID_VENUS, carveout,
                    carveoutSize, 0u, 0u, &result, &ops));
    CHECK_EQ(0x300u, result.loadedBytes);
    CHECK_EQ(0x1000u, result.imageSpan);
    CHECK_EQ(QCOM_PAS_META_CARVEOUT_TAIL, result.metaPolicy);
    CHECK_EQ(carveout + carveoutSize - 0x10000u, result.metaPa);
    CHECK_EQ(0u, g_pasFake.maps);
    CHECK(g_pasFake.writes > 0); /* range writes instead of a mapping */
    CHECK_EQ(1u, g_pasFake.Count(EV_MEMSETUP)); /* relocatable: span reported */
    CHECK_EQ(0x1000u, g_pasFake.memSetupBytes);
    CHECK(!g_pasFake.oob);
    CHECK_EQ(0x10u, g_ram[carveout - kRamBase]);
    CHECK_EQ(0x40u, g_ram[carveout - kRamBase + 0x400u]);
    CHECK_EQ(0u, g_ram[carveout - kRamBase + kSeg1Len]);
}

void TestPasVenusPrelinked()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase + 0x200000u;
    const UINT64 carveoutSize = 0x40000ull;

    BuildSplitFirmware(false, carveout + 0x1000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, sizeof(g_image), &SplitMdtRead, nullptr));
    memset(&source, 0, sizeof(source));
    source.read = &SplitMdtRead;
    source.copySegment = &SplitProvider;

    InstallFakePas(&ops);
    ops.mapCarveout = nullptr;
    g_pasFake.Reset();
    CHECK_EQ(QcomPasOk,
             RunPas(&image, &source, &kQcomPasVenusPolicy, QCOM_SCM_PAS_ID_VENUS, carveout,
                    carveoutSize, 0u, 0u, &result, &ops));
    CHECK_EQ(0u, result.relocatable);
    CHECK_EQ(0u, g_pasFake.Count(EV_MEMSETUP)); /* pre-linked: init + auth only */
    CHECK_EQ(2u, g_pasFake.scmCalls);
}

void TestPasAdspPolicy()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase;
    const UINT64 carveoutSize = 0x40000u;

    g_pasFake.Reset();
    InstallFakePas(&ops);
    BuildSplitFirmware(true, 0x4000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&image, sizeof(g_image), &SplitMdtRead, nullptr));
    memset(&source, 0, sizeof(source));
    source.read = &SplitMdtRead;
    source.copySegment = &SplitProvider;

    CHECK_EQ(QcomPasOk, RunPas(&image, &source, &kQcomPasAdspPolicy, QCOM_SCM_PAS_ID_ADSP,
                               carveout, carveoutSize, 0u, 0u, &result, &ops));
    CHECK_EQ(QCOM_PAS_META_ALLOC_DMA32, result.metaPolicy);
    CHECK_EQ(1u, result.maps);
    CHECK_EQ(1u, g_pasFake.unmaps);
    /* Measured ADSP behaviour: PAS_MEM_SETUP gets the whole carveout, not the span. */
    CHECK_EQ(1u, g_pasFake.Count(EV_MEMSETUP));
    CHECK_EQ(carveoutSize, g_pasFake.memSetupBytes);
    CHECK_EQ(carveout, g_pasFake.memSetupPa);
    /* ALWAYS_RELOC placement, PoC clean of the span, barrier, then unmap before auth. */
    CHECK_EQ(0x10u, g_ram[0]);
    CHECK_EQ(0x40u, g_ram[0x400]);
    CHECK_EQ(2u, g_pasFake.cleans); /* the metadata blob and the carveout span */
    CHECK(g_pasFake.barriers >= 1u);
    CHECK(!g_pasFake.authWhileMapped);
    CHECK_EQ(0u, g_pasFake.writes); /* the carveout was mapped */

    /* The ADSP keeps its metadata descriptor, so nothing is freed here either. */
    CHECK_EQ(0u, g_pasFake.frees);
}

void TestPasWholeSpanAndCallerBuffer()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase;
    const UINT64 carveoutSize = 0x4000u;

    g_pasFake.Reset();
    InstallFakePas(&ops);
    BuildZapFirmware(true, 0x4000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&image, g_image, sizeof(g_image)));
    memset(&source, 0, sizeof(source));
    source.imageData = g_image;
    source.imageSize = sizeof(g_image);

    /* Caller-owned metadata buffer outside the carveout + whole-span zeroing + a free after
     * auth. The buffer is written through the range callbacks because it is not part of the
     * carveout mapping. */
    QcomPasPolicy policy = kQcomPasZapPolicy;
    policy.metaPolicy = QCOM_PAS_META_CALLER_BUF;
    policy.bssPolicy = QCOM_PAS_BSS_ZERO_WHOLE_SPAN;
    policy.retainMeta = false;

    CHECK_EQ(QcomPasOk, RunPas(&image, &source, &policy, QCOM_SCM_PAS_ID_GPU, carveout, carveoutSize,
                               kMetaBase, 0x1000u, &result, &ops));
    CHECK_EQ(0u, g_pasFake.allocs); /* the caller supplied the buffer */
    CHECK_EQ(QCOM_PAS_META_CALLER_BUF, result.metaPolicy);
    CHECK_EQ(kMetaBase, result.metaPa);
    CHECK(g_pasFake.writes > 0);
    CHECK_EQ(0, memcmp(g_meta, g_image, image.header_size));
    /* WHOLE_SPAN zeroes [0, span) up front, so the piece still lands at 0 and its tails are 0. */
    CHECK_EQ(0x30u, g_ram[0]);
    CHECK_EQ(0u, g_ram[kSeg1Len]);
    CHECK(!g_pasFake.oob);

    /* A caller buffer that is too small is refused before anything is touched. */
    g_pasFake.Reset();
    CHECK_EQ(QcomPasMetaTooLarge,
             RunPas(&image, &source, &policy, QCOM_SCM_PAS_ID_GPU, carveout, carveoutSize,
                    kMetaBase, 0x100u, &result, &ops));
    CHECK_EQ(0u, g_pasFake.scmCalls);
    CHECK_EQ(0u, g_pasFake.maps);
}

void TestPasSegmentsAndTailOverlap()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase;
    const UINT64 carveoutSize = 0x4000u;

    g_pasFake.Reset();
    InstallFakePas(&ops);
    BuildZapFirmware(true, 0x4000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&image, g_image, sizeof(g_image)));
    memset(&source, 0, sizeof(source));
    source.imageData = g_image;
    source.imageSize = sizeof(g_image);

    /* A piece bigger than the carveout is refused before any SCM call and any mapping. */
    {
        QcomMdtImage bad = image;
        bad.segment[1].memory_size = 0x8000u;
        bad.max_end = bad.segment[1].address + 0x8000u;
        CHECK_EQ(QcomPasOutOfRange, RunPas(&bad, &source, &kQcomPasZapPolicy,
                                           QCOM_SCM_PAS_ID_GPU, carveout, carveoutSize, 0u, 0u,
                                           &result, &ops));
        CHECK_EQ(0u, g_pasFake.scmCalls);
        CHECK_EQ(0u, g_pasFake.maps);
        CHECK_EQ(0u, g_pasFake.zeros);
    }

    /* No hash segment: nothing is initialised either. */
    {
        QcomMdtImage noHash = image;
        noHash.hash_index = QCOM_MDT_NO_HASH;
        CHECK_EQ(QcomPasNoHashSegment, RunPas(&noHash, &source, &kQcomPasZapPolicy,
                                              QCOM_SCM_PAS_ID_GPU, carveout, carveoutSize, 0u, 0u,
                                              &result, &ops));
        CHECK_EQ(0u, g_pasFake.scmCalls);
    }

    /* A tail reserve that would swallow the whole carveout is a bad argument. */
    {
        QcomPasPolicy policy = kQcomPasVenusPolicy;
        CHECK_EQ(QcomPasBadArgument,
                 RunPas(&image, &source, &policy, QCOM_SCM_PAS_ID_VENUS, carveout, 0x1000u, 0u, 0u,
                        &result, &ops));
        CHECK_EQ(0u, g_pasFake.scmCalls);
    }

    /* A missing .bNN piece surfaces as SegmentMissing, before PAS_INIT_IMAGE. */
    {
        BuildSplitFirmware(true, 0x4000u);
        QcomMdtImage split;
        QcomPasSource splitSource;
        CHECK_EQ(QcomMdtOk, qcom_mdt_parse(&split, sizeof(g_image), &SplitMdtRead, nullptr));
        memset(&splitSource, 0, sizeof(splitSource));
        splitSource.read = &SplitMdtRead;
        splitSource.copySegment = &SplitProvider;
        g_pasFake.Reset();
        g_pasFake.failHash = true;
        CHECK_EQ(QcomPasSegmentMissing,
                 RunPas(&split, &splitSource, &kQcomPasVenusPolicy, QCOM_SCM_PAS_ID_VENUS,
                        carveout, 0x40000u, 0u, 0u, &result, &ops));
        CHECK_EQ(0u, g_pasFake.scmCalls);
    }
}

void TestPasFailurePaths()
{
    QcomMdtImage image;
    QcomPasSource source;
    QcomPasMemOps ops;
    QcomPasResult result;
    const UINT64 carveout = kRamBase;
    const UINT64 carveoutSize = 0x2000u;

    BuildZapFirmware(true, 0x4000u);
    CHECK_EQ(QcomMdtOk, qcom_mdt_parse_buffer(&image, g_image, sizeof(g_image)));
    memset(&source, 0, sizeof(source));
    source.imageData = g_image;
    source.imageSize = sizeof(g_image);
    InstallFakePas(&ops);

    /* A refused PAS_INIT_IMAGE releases the mapping and frees a non-retained buffer. */
    g_pasFake.Reset();
    g_pasFake.failInit = true;
    {
        QcomPasPolicy policy = kQcomPasZapPolicy;
        policy.retainMeta = false;
        CHECK_EQ(QcomPasScmInitImage,
                 RunPas(&image, &source, &policy, QCOM_SCM_PAS_ID_GPU, carveout, carveoutSize, 0u,
                        0u, &result, &ops));
        CHECK_EQ(1u, g_pasFake.maps);
        CHECK_EQ(1u, g_pasFake.unmaps);
        CHECK_EQ(1u, g_pasFake.frees);
        CHECK_EQ(0u, g_pasFake.Count(EV_MEMSETUP));
    }

    /* A refused PAS_MEM_SETUP and a refused auth both unwind the same way. */
    g_pasFake.Reset();
    g_pasFake.failMem = true;
    CHECK_EQ(QcomPasScmMemSetup, RunPas(&image, &source, &kQcomPasZapPolicy, QCOM_SCM_PAS_ID_GPU,
                                        carveout, carveoutSize, 0u, 0u, &result, &ops));
    CHECK_EQ(1u, g_pasFake.unmaps);
    CHECK_EQ(0u, g_pasFake.Count(EV_AUTH));

    g_pasFake.Reset();
    g_pasFake.failAuth = true;
    CHECK_EQ(QcomPasScmAuthAndReset,
             RunPas(&image, &source, &kQcomPasZapPolicy, QCOM_SCM_PAS_ID_GPU, carveout,
                    carveoutSize, 0u, 0u, &result, &ops));
    CHECK(!g_pasFake.authWhileMapped);
    CHECK_EQ(1u, g_pasFake.unmaps);
    CHECK_EQI(QcomPasScmAuthAndReset, result.status);

    /* No way to reach the carveout at all. */
    {
        QcomPasMemOps blind;
        memset(&blind, 0, sizeof(blind));
        blind.context = &g_pasFake;
        g_pasFake.Reset();
        CHECK_EQ(QcomPasNoMemory, RunPas(&image, &source, &kQcomPasZapPolicy, QCOM_SCM_PAS_ID_GPU,
                                         carveout, carveoutSize, 0u, 0u, &result, &blind));
        CHECK_EQ(0u, g_pasFake.scmCalls);
    }

    /* Bad arguments: null request pieces and a zero carveout. */
    CHECK_EQ(QcomPasBadArgument, qcomPasLoad(nullptr, &ops, &result));
    {
        QcomPasRequest request;
        memset(&request, 0, sizeof(request));
        CHECK_EQ(QcomPasBadArgument, qcomPasLoad(&request, &ops, &result));
        request.image = &image;
        request.source = &source;
        request.policy = &kQcomPasZapPolicy;
        CHECK_EQ(QcomPasBadArgument, qcomPasLoad(&request, &ops, &result)); /* zero carveout */
    }
}

void TestPasShutdown()
{
    g_pasFake.Reset();
    CHECK_EQ(QcomPasOk, qcomPasShutdown(QCOM_SCM_PAS_ID_VENUS, &FakePasScm, &g_pasFake));
    CHECK_EQ(1u, g_pasFake.scmCalls);
    /* With no injected callback the call goes through QcomScm's PAS wrapper, which on a host has
     * no monitor: the failure is reported, not silently swallowed. */
    CHECK_EQ(QcomPasScmShutdown, qcomPasShutdown(QCOM_SCM_PAS_ID_VENUS, nullptr, nullptr));
    CHECK_EQ(0, strcmp("ok", qcomPasStatusName(QcomPasOk)));
    CHECK_EQ(0, strcmp("segment outside carveout", qcomPasStatusName(QcomPasOutOfRange)));
    CHECK(qcomPasStatusName(1234) != nullptr);

    g_pasFake.Reset();
    g_pasFake.failShutdown = true;
    CHECK_EQ(QcomPasScmShutdown, qcomPasShutdown(QCOM_SCM_PAS_ID_VENUS, &FakePasScm, &g_pasFake));
}

} /* namespace */

int main()
{
    printf("_Qcom/scm host tests\n");

    TestScmEncoding();
    TestScmSingleInstructionAndIrqPolicy();
    TestScmBusyBackoffKeepsInterruptsOn();
    TestScmSerialisesCallers();
    TestScmPasWrappers();
    TestScmAssignMem();

    TestMdtElf32Split();
    TestMdtElf64();
    TestMdtRejects();

    TestPasZapPolicy();
    TestPasZapFixedImage();
    TestPasVenusPolicy();
    TestPasVenusPrelinked();
    TestPasAdspPolicy();
    TestPasWholeSpanAndCallerBuffer();
    TestPasSegmentsAndTailOverlap();
    TestPasFailurePaths();
    TestPasShutdown();

    printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures != 0) {
        printf("_Qcom/scm: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    printf("_Qcom/scm: all PASS\n");
    return 0;
}
