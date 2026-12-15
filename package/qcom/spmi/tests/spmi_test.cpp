/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for the one shared SPMI v5 arbiter: package/qcom/spmi/DaguSpmiV5.h/.cpp.
 *
 * No device, no IOKit, no kernel. The suite links the REAL DaguSpmiV5.cpp (so the shared-bus
 * bring-up object is what runs, not a re-implementation of it) against a fake register file that
 * answers the four windows this board's device tree declares and models one arbiter channel the
 * way spmi-pmic-arb.c drives it: writing CMD starts a transaction, STATUS then reports
 * DONE|FAILURE|DENIED|DROPPED, and the answer lands in RDATA0/RDATA1.
 *
 * What it pins, in the order the file runs:
 *
 *   1. the constants -- in particular that the "cnfg" window is 0x26000 (the device tree's
 *      reg[4], and the number the per-module copies had drifted away from) and that the
 *      multi-byte / stable limits line up with what the command field can encode;
 *   2. the transaction lock: every command path takes lock/unlock exactly once and the lock is
 *      held across the WHOLE transaction, command through STATUS to RDATA -- that is the
 *      property that stops a second reader of the same observer channel (Buttons and the smb5
 *      mirror on this board) consuming somebody else's answer, the board's `perr=4`;
 *   3. daguSpmiV5ReadBytes for 1..8 bytes in one transaction (including the RDATA1 half), the
 *      chunked path above eight bytes, and every argument/geometry refusal;
 *   4. daguSpmiV5ReadStable: converges when a jittering channel settles, refuses when it never
 *      does, holds the lock across every attempt, and reports UNSTABLE;
 *   5. the R6 write gate, unchanged and not weakened by the locking above: a write is refused
 *      unless BOTH ownerEe and bus->ee are the AP's EE 0, and a refused write makes no bus
 *      access at all;
 *   6. the shared singleton: not ready before the bring-up, a host-injected bus visible through
 *      daguSpmiV5SharedBus()/Ready()/Version()/ApidCount()/FindApid(), a second bind refused,
 *      and the reset that drops it again.
 *
 * Everything is built with -Wall -Wextra -Werror -fsanitize=address,undefined: a warning or an
 * out-of-bounds index here is one in the kernel build, and the suite prints the number of checks
 * it ran so the banner in run-host-tests.sh can never drift from what actually executed. */
#include "DaguSpmiV5.h"

#include <cstdio>
#include <vector>

namespace {

UINTN g_checks = 0;
UINTN g_failures = 0;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        g_checks++;                                                                        \
        if (!(cond)) {                                                                     \
            g_failures++;                                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
        }                                                                                  \
    } while (0)

#define CHECK_EQ(actual, expected)                                                         \
    do {                                                                                   \
        g_checks++;                                                                        \
        const UINTN a_ = (UINTN)(actual);                                                   \
        const UINTN e_ = (UINTN)(expected);                                                 \
        if (a_ != e_) {                                                                     \
            g_failures++;                                                                  \
            std::printf("FAIL %s:%d: %s == %llu, expected %llu\n", __FILE__, __LINE__,      \
                        #actual, (unsigned long long)a_, (unsigned long long)e_);           \
        }                                                                                  \
    } while (0)

#define SECTION(name) std::printf("-- %s\n", name)

/* ============================================================================================
 * The fake arbiter
 *
 * Addresses: the four bases below are fake VAs, so the bus callbacks can do the same base+offset
 * arithmetic the kernel does over mapped windows. Every access is bounds-checked against the
 * window it claims to be in, and an access outside all four is recorded rather than ignored --
 * that is how "a refused write touches no register" is proved, not trusted.
 * ============================================================================================ */

/* Ordering log codes. The transaction-order check below reads these back. */
enum : int {
    kLogLock = 1,
    kLogUnlock = 2,
    kLogCmdWrite = 3,
    kLogStatusRead = 4,
    kLogRdata0Read = 5,
    kLogRdata1Read = 6,
    kLogWdata0Write = 7,
    kLogWdata1Write = 8,
};

std::vector<int> g_log;

void logPush(int code)
{
    if (g_log.size() < 64U) {
        g_log.push_back(code);
    }
}

struct Channel {
    UINT32 cmd;
    UINT32 status;
    UINT32 wdata0;
    UINT32 wdata1;
    UINT32 rdata0;
    UINT32 rdata1;
};

constexpr UINT32 kPeriphBytes = DAGU_SPMI_V5_PERIPH_BYTES;

struct Fake {
    std::vector<UINT8> core;
    std::vector<UINT8> cnfg;
    std::vector<Channel> obs;   /* observer channel per APID (EE 0) */
    std::vector<Channel> chnls; /* read/write channel per APID */
    std::vector<UINT8> regs;    /* the PMIC register file: kMaxApids * 256 bytes */

    ADDRESS coreBase;
    ADDRESS cnfgBase;
    ADDRESS obsBase;
    ADDRESS chnlsBase;

    /* Injected bus behaviour. */
    BOOL dropDone;      /* STATUS never reports DONE: a timeout */
    BOOL denyNext;      /* the next transaction reports DENIED */
    BOOL failNext;      /* the next transaction reports FAILURE */
    /* How many reads still answer a perturbed value, and the hook that does the perturbing. The
     * perturbation is applied to the DATA HANDED BACK, never to the register file: a differing
     * answer is what a second user of the channel produces, not a changed PMIC register. */
    UINT32 jitterBudget;
    VOID (*jitter)(UINT8 *data, UINT32 bytes, UINT32 budget);

    UINT32 transactions;
    UINT32 cmdWrites;
    UINT32 stray;       /* accesses outside every window */
    std::vector<UINT32> cmdAddrs;
    std::vector<UINT32> cmdCounts;

    Fake()
        : core(DAGU_SPMI_V5_CORE_BYTES, 0),
          cnfg(DAGU_SPMI_V5_CNFG_BYTES, 0),
          obs(DAGU_SPMI_V5_MAX_APIDS),
          chnls(DAGU_SPMI_V5_MAX_APIDS),
          regs((UINTN)DAGU_SPMI_V5_MAX_APIDS * kPeriphBytes, 0),
          coreBase((ADDRESS)0x10000000),
          cnfgBase((ADDRESS)0x20000000),
          obsBase((ADDRESS)0x30000000),
          chnlsBase((ADDRESS)0x40000000),
          dropDone(FALSE),
          denyNext(FALSE),
          failNext(FALSE),
          jitterBudget(0U),
          jitter(nullptr),
          transactions(0U),
          cmdWrites(0U),
          stray(0U)
    {
    }

    UINT8 &reg(UINT32 apid, UINT32 offset)
    {
        return regs[(UINTN)(apid % DAGU_SPMI_V5_MAX_APIDS) * kPeriphBytes + (offset & 0xFFU)];
    }

    void setCore32(UINT32 offset, UINT32 value)
    {
        core[offset + 0U] = (UINT8)(value & 0xFFU);
        core[offset + 1U] = (UINT8)((value >> 8) & 0xFFU);
        core[offset + 2U] = (UINT8)((value >> 16) & 0xFFU);
        core[offset + 3U] = (UINT8)((value >> 24) & 0xFFU);
    }

    void setCnfg32(UINT32 offset, UINT32 value)
    {
        cnfg[offset + 0U] = (UINT8)(value & 0xFFU);
        cnfg[offset + 1U] = (UINT8)((value >> 8) & 0xFFU);
        cnfg[offset + 2U] = (UINT8)((value >> 16) & 0xFFU);
        cnfg[offset + 3U] = (UINT8)((value >> 24) & 0xFFU);
    }

    /* Map PPID -> APID the way the arbiter's table does, and set the cnfg ownership word. */
    void mapApid(UINT32 apid, UINT32 ppid, UINT32 ownerEe)
    {
        setCore32(DAGU_SPMI_V5_APID_MAP_BASE + DAGU_SPMI_V5_APID_MAP_STRIDE * apid,
                  (ppid << DAGU_SPMI_V5_PPID_SHIFT) & 0x000FFFFFU);
        setCnfg32(DAGU_SPMI_V5_OWNERSHIP_BASE + DAGU_SPMI_V5_APID_MAP_STRIDE * apid, ownerEe);
    }

    void setVersion(UINT32 version, UINT32 apidCount)
    {
        setCore32(DAGU_SPMI_V5_REG_VERSION, version);
        setCore32(DAGU_SPMI_V5_REG_APID_CNT, apidCount);
    }
};

/* A tiny helper so the fake can answer a 32-bit read out of a byte vector. */
UINT32 load32(const std::vector<UINT8> &bytes, UINT32 offset)
{
    if ((UINTN)offset + 4U > bytes.size()) {
        return 0U;
    }
    return (UINT32)bytes[offset] | ((UINT32)bytes[offset + 1U] << 8) |
           ((UINT32)bytes[offset + 2U] << 16) | ((UINT32)bytes[offset + 3U] << 24);
}

/* One arbiter transaction. Mirrors pmic_arb_*: the command carries the opcode, the peripheral
 * register offset and byte-count-1; STATUS carries DONE and the three error bits; a read leaves
 * its bytes in RDATA0/RDATA1, a write takes them from WDATA0/WDATA1.
 *
 * An observer channel is read-only in the hardware, so a WRITEL there is DENIED -- the header
 * never does it, and the fake saying so keeps that honest. */
void transaction(Fake &fake, Channel &channel, UINT32 apid, BOOL writeChannel)
{
    const UINT32 cmd = channel.cmd;
    const UINT32 opcode = (cmd >> DAGU_SPMI_V5_CMD_OPCODE_SHIFT) & DAGU_SPMI_V5_CMD_OPCODE_MASK;
    const UINT32 address = (cmd >> DAGU_SPMI_V5_CMD_ADDR_SHIFT) & DAGU_SPMI_V5_CMD_ADDR_MASK;
    const UINT32 bytes = (cmd & DAGU_SPMI_V5_CMD_BC_MASK) + 1U;
    UINT8 data[DAGU_SPMI_V5_MAX_TRANS_BYTES];
    UINT32 index;

    fake.transactions++;

    if (fake.dropDone) {
        channel.status = 0U; /* DONE never comes */
        return;
    }
    if (fake.denyNext) {
        fake.denyNext = FALSE;
        channel.status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED;
        return;
    }
    if (fake.failNext) {
        fake.failNext = FALSE;
        channel.status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE;
        return;
    }

    if (opcode == DAGU_SPMI_V5_OP_EXT_WRITEL) {
        if (!writeChannel) {
            channel.status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED;
            return;
        }
        for (index = 0U; index < DAGU_SPMI_V5_MAX_TRANS_BYTES; index++) {
            const UINT32 word = (index < 4U) ? channel.wdata0 : channel.wdata1;
            data[index] = (UINT8)((word >> ((index & 3U) * 8U)) & 0xFFU);
        }
        for (index = 0U; index < bytes; index++) {
            fake.reg(apid, address + index) = data[index];
        }
        channel.status = DAGU_SPMI_V5_STATUS_DONE;
        return;
    }

    if (opcode != DAGU_SPMI_V5_OP_EXT_READL) {
        channel.status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE;
        return;
    }

    for (index = 0U; index < DAGU_SPMI_V5_MAX_TRANS_BYTES; index++) {
        data[index] = 0U;
    }
    for (index = 0U; index < bytes; index++) {
        data[index] = fake.reg(apid, address + index);
    }

    /* The shared-channel hazard, made reproducible: a read answers a value the next read will not
     * repeat. Applied to the answer, not to the register file, because that is what a second user
     * of the same observer channel looks like from here. */
    if ((fake.jitter != nullptr) && (fake.jitterBudget > 0U)) {
        fake.jitterBudget--;
        fake.jitter(data, bytes, fake.jitterBudget + 1U);
    }

    channel.rdata0 = (UINT32)data[0] | ((UINT32)data[1] << 8) | ((UINT32)data[2] << 16) |
                     ((UINT32)data[3] << 24);
    channel.rdata1 = (UINT32)data[4] | ((UINT32)data[5] << 8) | ((UINT32)data[6] << 16) |
                     ((UINT32)data[7] << 24);
    channel.status = DAGU_SPMI_V5_STATUS_DONE;
}

UINT32 channelRegRead(Fake &fake, Channel &channel, UINT32 reg, UINT32 apid, BOOL writeChannel)
{
    switch (reg) {
    case DAGU_SPMI_V5_REG_CMD:
        return channel.cmd;
    case DAGU_SPMI_V5_REG_STATUS:
        logPush(kLogStatusRead);
        return channel.status;
    case DAGU_SPMI_V5_REG_WDATA0:
        return channel.wdata0;
    case DAGU_SPMI_V5_REG_WDATA1:
        return channel.wdata1;
    case DAGU_SPMI_V5_REG_RDATA0:
        logPush(kLogRdata0Read);
        return channel.rdata0;
    case DAGU_SPMI_V5_REG_RDATA1:
        logPush(kLogRdata1Read);
        return channel.rdata1;
    default:
        /* Not a register this bus is allowed to touch; record it instead of returning a value
         * that could be mistaken for data. */
        (VOID)apid;
        (VOID)writeChannel;
        fake.stray++;
        return 0U;
    }
}

VOID channelRegWrite(Fake &fake, Channel &channel, UINT32 reg, UINT32 apid, BOOL writeChannel,
                     UINT32 value)
{
    switch (reg) {
    case DAGU_SPMI_V5_REG_CMD:
        channel.cmd = value;
        fake.cmdWrites++;
        logPush(kLogCmdWrite);
        if (fake.cmdAddrs.size() < 16U) {
            fake.cmdAddrs.push_back((value >> DAGU_SPMI_V5_CMD_ADDR_SHIFT) &
                                    DAGU_SPMI_V5_CMD_ADDR_MASK);
            fake.cmdCounts.push_back(value & DAGU_SPMI_V5_CMD_BC_MASK);
        }
        transaction(fake, channel, apid, writeChannel);
        return;
    case DAGU_SPMI_V5_REG_WDATA0:
        channel.wdata0 = value;
        logPush(kLogWdata0Write);
        return;
    case DAGU_SPMI_V5_REG_WDATA1:
        channel.wdata1 = value;
        logPush(kLogWdata1Write);
        return;
    default:
        (VOID)apid;
        (VOID)writeChannel;
        fake.stray++;
        return;
    }
}

UINT32 fakeRead32(VOID *context, ADDRESS address)
{
    Fake *fake = static_cast<Fake *>(context);
    UINT32 offset;

    if (fake == nullptr) {
        return 0U;
    }
    if ((address >= fake->coreBase) && (address < fake->coreBase + DAGU_SPMI_V5_CORE_BYTES)) {
        offset = (UINT32)(address - fake->coreBase);
        return load32(fake->core, offset);
    }
    if ((address >= fake->cnfgBase) && (address < fake->cnfgBase + DAGU_SPMI_V5_CNFG_BYTES)) {
        offset = (UINT32)(address - fake->cnfgBase);
        return load32(fake->cnfg, offset);
    }
    if ((address >= fake->obsBase) && (address < fake->obsBase + DAGU_SPMI_V5_OBSRVR_BYTES)) {
        offset = (UINT32)(address - fake->obsBase);
        const UINT32 apid = (offset / DAGU_SPMI_V5_OBS_STRIDE) % DAGU_SPMI_V5_MAX_APIDS;
        const UINT32 reg = offset % DAGU_SPMI_V5_OBS_STRIDE;
        return channelRegRead(*fake, fake->obs[apid], reg, apid, FALSE);
    }
    if ((address >= fake->chnlsBase) &&
        (address < fake->chnlsBase + (ADDRESS)DAGU_SPMI_V5_CHNL_STRIDE * DAGU_SPMI_V5_MAX_APIDS)) {
        offset = (UINT32)(address - fake->chnlsBase);
        const UINT32 apid = offset / DAGU_SPMI_V5_CHNL_STRIDE;
        const UINT32 reg = offset % DAGU_SPMI_V5_CHNL_STRIDE;
        return channelRegRead(*fake, fake->chnls[apid], reg, apid, TRUE);
    }
    fake->stray++;
    return 0U;
}

VOID fakeWrite32(VOID *context, ADDRESS address, UINT32 value)
{
    Fake *fake = static_cast<Fake *>(context);
    UINT32 offset;

    if (fake == nullptr) {
        return;
    }
    if ((address >= fake->obsBase) && (address < fake->obsBase + DAGU_SPMI_V5_OBSRVR_BYTES)) {
        offset = (UINT32)(address - fake->obsBase);
        const UINT32 apid = (offset / DAGU_SPMI_V5_OBS_STRIDE) % DAGU_SPMI_V5_MAX_APIDS;
        const UINT32 reg = offset % DAGU_SPMI_V5_OBS_STRIDE;
        channelRegWrite(*fake, fake->obs[apid], reg, apid, FALSE, value);
        return;
    }
    if ((address >= fake->chnlsBase) &&
        (address < fake->chnlsBase + (ADDRESS)DAGU_SPMI_V5_CHNL_STRIDE * DAGU_SPMI_V5_MAX_APIDS)) {
        offset = (UINT32)(address - fake->chnlsBase);
        const UINT32 apid = offset / DAGU_SPMI_V5_CHNL_STRIDE;
        const UINT32 reg = offset % DAGU_SPMI_V5_CHNL_STRIDE;
        channelRegWrite(*fake, fake->chnls[apid], reg, apid, TRUE, value);
        return;
    }
    fake->stray++;
}

/* Nothing polls in a test: every transaction is already DONE when the command write returns,
 * except in the deliberate-timeout case, where the poll budget (bus->maxPolls) ends it. */
VOID fakeUDelay(VOID *context, UINT32 microseconds)
{
    (VOID)context;
    (VOID)microseconds;
}

VOID fakeFence(VOID *context)
{
    (VOID)context;
}

/* A bus wired to the fake, with the lock callbacks optional so a test can prove both halves. */
DaguSpmiV5Bus makeBus(Fake &fake)
{
    DaguSpmiV5Bus bus;

    daguSpmiV5BusReset(&bus);
    bus.core = fake.coreBase;
    bus.cnfg = fake.cnfgBase;
    bus.obsrvr = fake.obsBase;
    bus.chnls = fake.chnlsBase;
    bus.read32 = fakeRead32;
    bus.write32 = fakeWrite32;
    bus.udelay = fakeUDelay;
    bus.fence = fakeFence;
    bus.context = &fake;
    bus.ee = DAGU_SPMI_V5_EE_AP;
    return bus;
}

/* The counting lock pair. Every command path must take it once and release it once, and the
 * ordering log proves the lock covers the whole transaction rather than one register access. */
struct LockCounter {
    UINT32 locks;
    UINT32 unlocks;
    BOOL lockedNow;
};

VOID countLock(VOID *context)
{
    LockCounter *counter = static_cast<LockCounter *>(context);

    counter->locks++;
    counter->lockedNow = TRUE;
    logPush(kLogLock);
}

VOID countUnlock(VOID *context)
{
    LockCounter *counter = static_cast<LockCounter *>(context);

    counter->unlocks++;
    counter->lockedNow = FALSE;
    logPush(kLogUnlock);
}

/* A bus whose MMIO context is the fake and whose lock context is the counter: DaguSpmiV5Bus has
 * one context pointer, so the counter is reached through a small composite instead. */
struct Rig {
    Fake fake;
    LockCounter lock;
    DaguSpmiV5Bus bus;

    Rig()
    {
        lock.locks = 0U;
        lock.unlocks = 0U;
        lock.lockedNow = FALSE;
        bus = makeBus(fake);
        /* No lock pair here: a bus has ONE context, and the rig's MMIO half already needs it for
         * the fake. A test that wants counted locking installs rigLock/rigUnlock below, which
         * reach the counter through g_rig. */
    }

    void reset()
    {
        lock.locks = 0U;
        lock.unlocks = 0U;
        lock.lockedNow = FALSE;
        g_log.clear();
    }
};

/* The counting pair above takes the counter as its context; with one context per bus, tests that
 * want counted locking install this pair, which reaches the rig through a file-scope pointer.
 * One rig is live at a time in this suite, which is what makes that honest. */
Rig *g_rig;
VOID rigLock(VOID *context)
{
    (VOID)context;
    countLock(&g_rig->lock);
}
VOID rigUnlock(VOID *context)
{
    (VOID)context;
    countUnlock(&g_rig->lock);
}

/* ============================================================================================
 * 1. Constants
 * ============================================================================================ */
void testConstants(void)
{
    SECTION("constants: the four windows and the unified cnfg size");

    CHECK_EQ(DAGU_SPMI_V5_CORE_BASE, 0x0C440000ULL);
    CHECK_EQ(DAGU_SPMI_V5_CHNLS_BASE, 0x0C600000ULL);
    CHECK_EQ(DAGU_SPMI_V5_OBSRVR_BASE, 0x0E600000ULL);
    CHECK_EQ(DAGU_SPMI_V5_CNFG_BASE, 0x0C40A000ULL);
    /* The number every private copy had drifted from: the device tree declares 0x26000 bytes of
     * "cnfg" (reg[4] = <0xc40a000 0x26000>), not the 0x1000 Buttons and the smb5 mirror used. */
    CHECK_EQ(DAGU_SPMI_V5_CNFG_BYTES, 0x26000ULL);
    CHECK_EQ(DAGU_SPMI_V5_CORE_BYTES, 0x1100ULL);
    CHECK_EQ(DAGU_SPMI_V5_OBSRVR_BYTES, 0x100000ULL);
    CHECK_EQ(DAGU_SPMI_V5_CHNLS_BYTES, 0x2000000ULL);

    SECTION("constants: the multi-byte and stable limits");

    CHECK_EQ(DAGU_SPMI_V5_MAX_TRANS_BYTES, 8U);
    CHECK_EQ(DAGU_SPMI_V5_PERIPH_BYTES, 0x100U);
    CHECK_EQ(DAGU_SPMI_V5_READ_TRIES, 4U);
    CHECK(DAGU_SPMI_V5_STABLE_MAX_BYTES >= DAGU_SPMI_V5_MAX_TRANS_BYTES);
    /* The command field has three bits of byte-count, so the widest single transfer is eight. */
    CHECK_EQ((1U << 3), DAGU_SPMI_V5_MAX_TRANS_BYTES);
    /* One peripheral's register space is the eight-bit address field. */
    CHECK_EQ((1U << 8), DAGU_SPMI_V5_PERIPH_BYTES);
    CHECK(DAGU_SPMI_V5_ERR_UNSTABLE != DAGU_SPMI_V5_OK);
    CHECK(DAGU_SPMI_V5_ERR_UNSTABLE != DAGU_SPMI_V5_ERR_TIMEOUT);
}

/* ============================================================================================
 * 2. The transaction lock
 * ============================================================================================ */
void testLock(void)
{
    SECTION("lock: a fresh bus has no lock, and every path balances when it has one");

    {
        DaguSpmiV5Bus bus;
        daguSpmiV5BusReset(&bus);
        CHECK(bus.lock == nullptr);
        CHECK(bus.unlock == nullptr);
    }

    {
        Rig rig;
        DaguSpmiV5Bus bus = rig.bus;
        UINT8 value = 0U;
        UINT32 apid = 0U;

        bus.lock = rigLock;
        bus.unlock = rigUnlock;
        g_rig = &rig;
        rig.fake.setVersion(0x50000000U, 3U);
        rig.fake.mapApid(1U, 0x210U, DAGU_SPMI_V5_OWNER_AP);
        rig.fake.reg(1U, 0x06U) = 0x42U;

        rig.reset();
        CHECK(daguSpmiV5ReadByte(&bus, 1U, 0x06U, &value));
        CHECK_EQ(value, 0x42U);
        CHECK_EQ(rig.lock.locks, 1U);
        CHECK_EQ(rig.lock.unlocks, 1U);

        /* The lock has to span the WHOLE transaction: command, STATUS poll, data. Otherwise a
         * second reader of the same observer channel can take the data this command produced,
         * which is the shared-channel hazard this bus exists to remove. */
        /* Exactly five events: lock, command, one STATUS poll (the fake completes immediately),
         * data, unlock. Nothing else may appear between the lock and the data. */
        CHECK_EQ(g_log.size(), (UINTN)5U);
        CHECK_EQ(g_log[0], (int)kLogLock);
        CHECK_EQ(g_log[1], (int)kLogCmdWrite);
        CHECK_EQ(g_log[2], (int)kLogStatusRead);
        CHECK_EQ(g_log[3], (int)kLogRdata0Read);
        CHECK_EQ(g_log[4], (int)kLogUnlock);
        CHECK_EQ(rig.lock.lockedNow, FALSE);

        rig.reset();
        CHECK(daguSpmiV5FindApid(&bus, 0x210U, &apid, nullptr));
        CHECK_EQ(apid, 1U);
        CHECK_EQ(rig.lock.locks, 1U);
        CHECK_EQ(rig.lock.unlocks, 1U);

        rig.reset();
        CHECK(daguSpmiV5RefreshApidCount(&bus));
        CHECK_EQ(bus.apidCount, 3U);
        CHECK_EQ(rig.lock.locks, 1U);
        CHECK_EQ(rig.lock.unlocks, 1U);

        /* A refused write still takes and releases the lock exactly once, and touches nothing. */
        rig.reset();
        const UINT32 strayBefore = rig.fake.stray;
        const UINT32 cmdBefore = rig.fake.cmdWrites;
        CHECK(!daguSpmiV5WriteByte(&bus, 1U, 7U, 0x70U, 0x10U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_NOT_OWNER);
        CHECK_EQ(rig.lock.locks, 1U);
        CHECK_EQ(rig.lock.unlocks, 1U);
        CHECK_EQ(rig.fake.cmdWrites, cmdBefore);
        CHECK_EQ(rig.fake.stray, strayBefore);

        /* A grant takes it once too. */
        rig.reset();
        CHECK(daguSpmiV5WriteByte(&bus, 1U, DAGU_SPMI_V5_OWNER_AP, 0x70U, 0x10U));
        CHECK_EQ(rig.lock.locks, 1U);
        CHECK_EQ(rig.lock.unlocks, 1U);
        CHECK_EQ(rig.fake.reg(1U, 0x70U), 0x10U);
        g_rig = nullptr;
    }

    SECTION("lock: a bus with no lock still works (the single-threaded host case)");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 value = 0U;

        fake.setVersion(0x50000000U, 2U);
        CHECK(daguSpmiV5ReadVersion(&bus, nullptr));
        fake.reg(0U, 0x10U) = 0x5AU;
        CHECK(daguSpmiV5ReadByte(&bus, 0U, 0x10U, &value));
        CHECK_EQ(value, 0x5AU);
        /* chnls is mapped on this bus and both halves of the gate are EE 0, so the write is legal:
         * it goes out on the read/write channel of the same APID (the observer channel that served
         * the read above is read-only), and the same register file answers the next read. */
        CHECK(daguSpmiV5WriteByte(&bus, 0U, DAGU_SPMI_V5_OWNER_AP, 0x10U, 0x11U));
        CHECK_EQ(fake.reg(0U, 0x10U), 0x11U);
    }
}

/* ============================================================================================
 * 3. Multi-byte reads
 * ============================================================================================ */
void testReadBytes(void)
{
    SECTION("ReadBytes: 1..8 bytes in one transaction, RDATA0 then RDATA1");
    for (UINT32 count = 1U; count <= 8U; count++) {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[DAGU_SPMI_V5_MAX_TRANS_BYTES] = {};
        UINT32 index;

        fake.setVersion(0x50000000U, 4U);
        for (index = 0U; index < 8U; index++) {
            fake.reg(2U, 0x40U + index) = (UINT8)(0xA0U + index);
        }

        CHECK(daguSpmiV5ReadBytes(&bus, 2U, 0x40U, out, count));
        CHECK_EQ(fake.transactions, 1U);
        CHECK_EQ(fake.cmdWrites, 1U);
        CHECK_EQ(fake.cmdAddrs[0], 0x40U);
        CHECK_EQ(fake.cmdCounts[0], count - 1U);
        for (index = 0U; index < count; index++) {
            CHECK_EQ(out[index], (UINT32)(0xA0U + index));
        }
        /* Bytes past the requested count must not leak from the RDATA registers. */
        for (index = count; index < 8U; index++) {
            CHECK_EQ(out[index], 0U);
        }
    }

    SECTION("ReadBytes: the four-byte RTC counter comes out of one transfer");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[4] = {};
        /* 0x6B0D4A11 little-endian, as the PM8150 counts Unix seconds. */
        fake.reg(0U, 0x48U) = 0x11U;
        fake.reg(0U, 0x49U) = 0x4AU;
        fake.reg(0U, 0x4AU) = 0x0DU;
        fake.reg(0U, 0x4BU) = 0x6BU;

        CHECK(daguSpmiV5ReadBytes(&bus, 0U, 0x48U, out, 4U));
        CHECK_EQ(fake.transactions, 1U);
        CHECK_EQ(out[0], 0x11U);
        CHECK_EQ(out[1], 0x4AU);
        CHECK_EQ(out[2], 0x0DU);
        CHECK_EQ(out[3], 0x6BU);
    }

    SECTION("ReadBytes: above eight bytes is a chunked read that advances the offset");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[12] = {};
        UINT32 index;

        for (index = 0U; index < 12U; index++) {
            fake.reg(3U, 0x80U + index) = (UINT8)(index + 1U);
        }
        CHECK(daguSpmiV5ReadBytes(&bus, 3U, 0x80U, out, 12U));
        CHECK_EQ(fake.transactions, 2U);
        CHECK_EQ(fake.cmdAddrs[0], 0x80U);
        CHECK_EQ(fake.cmdCounts[0], 7U); /* 8 bytes */
        CHECK_EQ(fake.cmdAddrs[1], 0x88U);
        CHECK_EQ(fake.cmdCounts[1], 3U); /* the remaining 4 bytes: count-1 == 3 */
        for (index = 0U; index < 12U; index++) {
            CHECK_EQ(out[index], index + 1U);
        }
    }

    SECTION("ReadBytes: argument and geometry refusals");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[16] = {};

        CHECK(!daguSpmiV5ReadBytes(&bus, 0U, 0x00U, nullptr, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);
        CHECK(!daguSpmiV5ReadBytes(&bus, 0U, 0x00U, out, 0U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);
        /* A span that leaves the peripheral's 256-byte space is refused, not wrapped. */
        CHECK(!daguSpmiV5ReadBytes(&bus, 0U, 0xF8U, out, 12U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);
        CHECK(!daguSpmiV5ReadBytes(&bus, 0U, 0x100U, out, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);
        /* The last legal byte of the space still works. */
        CHECK(daguSpmiV5ReadBytes(&bus, 0U, 0xFFU, out, 1U));

        /* No observer window: nothing to read. */
        {
            DaguSpmiV5Bus bare = bus;
            bare.obsrvr = (ADDRESS)0;
            CHECK(!daguSpmiV5ReadBytes(&bare, 0U, 0x00U, out, 1U));
            CHECK_EQ(bare.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);
        }
        /* APID past the arbiter's count. */
        bus.apidCount = 4U;
        CHECK(!daguSpmiV5ReadBytes(&bus, 4U, 0x00U, out, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);

        SECTION("ReadBytes: the arbiter's error bits surface as the status they are");
        fake.denyNext = TRUE;
        CHECK(!daguSpmiV5ReadBytes(&bus, 1U, 0x00U, out, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_DENIED);
        fake.failNext = TRUE;
        CHECK(!daguSpmiV5ReadBytes(&bus, 1U, 0x00U, out, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_FAILURE);

        /* A command that is answered but never completes is a timeout, and the poll budget is
         * the bus's, not a constant buried in the loop. */
        fake.dropDone = TRUE;
        bus.maxPolls = 8U;
        CHECK(!daguSpmiV5ReadBytes(&bus, 1U, 0x00U, out, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_TIMEOUT);
        fake.dropDone = FALSE;
    }
}

/* ============================================================================================
 * 4. Stable reads
 * ============================================================================================ */
namespace {

/* Add the remaining budget to the first byte: every perturbed read answers a different value, so a
 * channel that never settles can never produce two equal answers in a row. Offsetting by the
 * (decrementing) budget rather than flipping a bit is what makes that true for any budget. */
void jitterSkew(UINT8 *data, UINT32 bytes, UINT32 budget)
{
    if (bytes != 0U) {
        data[0] = (UINT8)(data[0] + (UINT8)(budget & 0x7FU));
    }
}

} /* namespace */

void testReadStable(void)
{
    SECTION("ReadStable: two identical answers in a row are returned");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[1] = {};

        fake.reg(1U, 0x10U) = 0x81U;
        CHECK(daguSpmiV5ReadStable(&bus, 1U, 0x10U, out, 1U, 0U));
        CHECK_EQ(out[0], 0x81U);
        CHECK_EQ(fake.transactions, 2U); /* it always reads twice: one read proves nothing */
    }

    SECTION("ReadStable: a channel that settles after one bad read still converges");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[1] = {};

        fake.reg(1U, 0x10U) = 0x40U;
        fake.jitter = jitterSkew;
        fake.jitterBudget = 1U; /* only the first read answers something else */
        CHECK(daguSpmiV5ReadStable(&bus, 1U, 0x10U, out, 1U, 0U));
        CHECK_EQ(out[0], 0x40U);
        CHECK_EQ(fake.transactions, 3U); /* read, differing read, agreeing read */
    }

    SECTION("ReadStable: a channel that never settles is refused as unstable");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[1] = {};

        fake.jitter = jitterSkew;
        fake.jitterBudget = 100U;
        CHECK(!daguSpmiV5ReadStable(&bus, 1U, 0x10U, out, 1U, 0U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_UNSTABLE);
        /* The default budget is DAGU_SPMI_V5_READ_TRIES reads, no more. */
        CHECK_EQ(fake.transactions, DAGU_SPMI_V5_READ_TRIES);
    }

    SECTION("ReadStable: an explicit try budget is honoured");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        UINT8 out[1] = {};

        fake.jitter = jitterSkew;
        fake.jitterBudget = 100U;
        CHECK(!daguSpmiV5ReadStable(&bus, 1U, 0x10U, out, 1U, 2U));
        CHECK_EQ(fake.transactions, 2U);

        /* One try can never prove stability, so it is refused rather than trusted. */
        fake.transactions = 0U;
        fake.jitterBudget = 0U;
        CHECK(!daguSpmiV5ReadStable(&bus, 1U, 0x10U, out, 1U, 1U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_UNSTABLE);
        CHECK_EQ(fake.transactions, 1U);
    }

    SECTION("ReadStable: refuses a read too wide to hold two copies of");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        std::vector<UINT8> out(DAGU_SPMI_V5_STABLE_MAX_BYTES + 1U, 0U);

        CHECK(!daguSpmiV5ReadStable(&bus, 0U, 0x00U, out.data(),
                                    (UINT32)DAGU_SPMI_V5_STABLE_MAX_BYTES + 1U, 0U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);
        CHECK_EQ(fake.transactions, 0U);
    }

    SECTION("ReadStable: the lock covers every attempt, not each read");
    {
        Rig rig;
        DaguSpmiV5Bus bus = rig.bus;
        UINT8 out[1] = {};

        bus.lock = rigLock;
        bus.unlock = rigUnlock;
        g_rig = &rig;
        rig.reset(); /* clears g_log, which the ordering assertions below read */
        rig.fake.reg(0U, 0x46U) = 0x80U;
        rig.fake.jitter = jitterSkew;
        rig.fake.jitterBudget = 1U; /* read 1 answers 0x81, read 2 answers 0x80, read 3 agrees */
        CHECK(daguSpmiV5ReadStable(&bus, 0U, 0x46U, out, 1U, 0U));
        CHECK_EQ(rig.lock.locks, 1U);
        CHECK_EQ(rig.lock.unlocks, 1U);
        CHECK_EQ(rig.lock.lockedNow, FALSE);
        /* Three attempts, and the lock is still the outermost event of the whole sequence. */
        CHECK_EQ(rig.fake.transactions, 3U);
        CHECK_EQ(g_log[0], (int)kLogLock);
        CHECK_EQ(g_log[g_log.size() - 1U], (int)kLogUnlock);
        g_rig = nullptr;
    }
}

/* ============================================================================================
 * 5. The write gate (red line R6), unchanged
 * ============================================================================================ */
void testWriteGate(void)
{
    SECTION("R6: a write is refused unless ownerEe AND bus->ee are the AP's EE 0");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);

        fake.setVersion(0x50000000U, 4U);
        fake.reg(1U, 0x70U) = 0x20U;

        const UINT32 strayBefore = fake.stray;

        /* Wrong owner: refused before the FIFO. */
        CHECK(!daguSpmiV5WriteByte(&bus, 1U, 1U, 0x70U, 0x30U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_NOT_OWNER);
        CHECK_EQ(fake.cmdWrites, 0U);
        CHECK_EQ(fake.reg(1U, 0x70U), 0x20U);
        CHECK_EQ(fake.stray, strayBefore);

        /* Right owner, wrong EE: refused, same reasoning. */
        bus.ee = 1U;
        CHECK(!daguSpmiV5WriteByte(&bus, 1U, DAGU_SPMI_V5_OWNER_AP, 0x70U, 0x30U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_NOT_OWNER);
        CHECK_EQ(fake.cmdWrites, 0U);
        CHECK_EQ(fake.reg(1U, 0x70U), 0x20U);
        bus.ee = DAGU_SPMI_V5_EE_AP;

        /* Unknown owner (0xFF) is not "owned by us" either. */
        CHECK(!daguSpmiV5WriteByte(&bus, 1U, DAGU_SPMI_V5_OWNER_UNKNOWN, 0x70U, 0x30U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_NOT_OWNER);
        CHECK_EQ(fake.cmdWrites, 0U);

        /* Both halves right: the byte lands in the peripheral. */
        CHECK(daguSpmiV5WriteByte(&bus, 1U, DAGU_SPMI_V5_OWNER_AP, 0x70U, 0x30U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_OK);
        CHECK_EQ(fake.reg(1U, 0x70U), 0x30U);
        CHECK_EQ(fake.cmdWrites, 1U);
        /* Data before command: the command write is what starts the transaction. */
        CHECK_EQ(fake.cmdAddrs[0], 0x70U);
    }

    SECTION("R6: a write needs the chnls window, and an APID inside the count");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);

        bus.chnls = (ADDRESS)0;
        CHECK(!daguSpmiV5WriteByte(&bus, 0U, DAGU_SPMI_V5_OWNER_AP, 0x10U, 0x01U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);

        bus = makeBus(fake);
        bus.apidCount = 2U;
        CHECK(!daguSpmiV5WriteByte(&bus, 2U, DAGU_SPMI_V5_OWNER_AP, 0x10U, 0x01U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_ARGUMENT);

        /* An arbiter DENIED on a legal-looking write is reported as denied, not as a success. */
        fake.denyNext = TRUE;
        CHECK(!daguSpmiV5WriteByte(&bus, 1U, DAGU_SPMI_V5_OWNER_AP, 0x10U, 0x01U));
        CHECK_EQ(bus.lastError, DAGU_SPMI_V5_ERR_DENIED);
    }
}

/* ============================================================================================
 * 6. The shared singleton
 * ============================================================================================ */
void testSharedBus(void)
{
    SECTION("shared: nothing is brought up before a caller arrives");
    {
        daguSpmiV5SharedBindHostReset();
        CHECK(!daguSpmiV5SharedReady());
        CHECK(daguSpmiV5SharedBus() == nullptr);
        CHECK_EQ(daguSpmiV5SharedVersion(), 0U);
        CHECK_EQ(daguSpmiV5SharedApidCount(), 0U);
        {
            UINT32 apid = 7U;
            UINT32 owner = 7U;
            CHECK(!daguSpmiV5SharedFindApid(0x210U, &apid, &owner));
            CHECK_EQ(apid, 0U);
            CHECK_EQ(owner, DAGU_SPMI_V5_OWNER_UNKNOWN);
        }
    }

    SECTION("shared: an injected bus is what the accessors answer with");
    {
        Fake fake;
        DaguSpmiV5Bus bus = makeBus(fake);
        DaguSpmiV5Bus *shared;
        UINT32 apid = 0U;
        UINT32 owner = 0U;

        daguSpmiV5SharedBindHostReset();
        fake.setVersion(0x50000000U, 2U);
        fake.mapApid(1U, 0x210U, DAGU_SPMI_V5_OWNER_AP);
        fake.mapApid(0U, 0x008U, 1U); /* the PON block, owned by another EE */
        CHECK(daguSpmiV5SharedBindHost(&bus));
        CHECK(daguSpmiV5SharedReady());
        CHECK_EQ(daguSpmiV5SharedVersion(), 0x50000000U);
        CHECK_EQ(daguSpmiV5SharedApidCount(), 2U);

        shared = daguSpmiV5SharedBus();
        CHECK(shared != nullptr);
        if (shared != nullptr) {
            UINT8 value = 0U;

            CHECK_EQ(shared->core, bus.core);
            CHECK_EQ(shared->obsrvr, bus.obsrvr);
            CHECK_EQ(shared->apidCount, 2U);
            /* A bus injected without a lock pair gets the board's real one: the shared bus is
             * never handed out unlocked. Exercising one read through it also proves the pair is
             * taken and released rather than left held. */
            CHECK(shared->lock != nullptr);
            CHECK(shared->unlock != nullptr);
            fake.reg(1U, 0x06U) = 0x77U;
            CHECK(daguSpmiV5ReadByte(shared, 1U, 0x06U, &value));
            CHECK_EQ(value, 0x77U);
        }

        CHECK(daguSpmiV5SharedFindApid(0x210U, &apid, &owner));
        CHECK_EQ(apid, 1U);
        CHECK_EQ(owner, DAGU_SPMI_V5_OWNER_AP);
        /* The second mapping reports its owner instead of hiding it: refusing the write is the
         * gate's job, not the search's. */
        CHECK(daguSpmiV5SharedFindApid(0x008U, &apid, &owner));
        CHECK_EQ(apid, 0U);
        CHECK_EQ(owner, 1U);
        CHECK(!daguSpmiV5SharedFindApid(0x0FFU, &apid, &owner));

        /* A second bind must not silently replace a live bus. */
        CHECK(!daguSpmiV5SharedBindHost(&bus));

        daguSpmiV5SharedBindHostReset();
        CHECK(!daguSpmiV5SharedReady());
        CHECK(daguSpmiV5SharedBus() == nullptr);
    }
}

} /* namespace */

int main(void)
{
    testConstants();
    testLock();
    testReadBytes();
    testReadStable();
    testWriteGate();
    testSharedBus();

    if (g_failures != 0U) {
        std::printf("spmi: %llu of %llu checks FAILED\n", (unsigned long long)g_failures,
                    (unsigned long long)g_checks);
        return 1;
    }
    std::printf("spmi: all %llu checks passed\n", (unsigned long long)g_checks);
    return 0;
}
