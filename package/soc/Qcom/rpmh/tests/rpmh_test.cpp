/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for package/soc/Qcom/rpmh/DaguRpmh -- the shared RPMh layer every driver on dagu
 * now votes through (UsbDagu's VRM rails, Bluetooth's five module rails, Media/Audio's ADSP
 * proxy corners, Media/Video's IRIS2 corners).
 *
 * No IOKit, no device: a flat fake register file answers the RSC DRV-2 window (offsets are
 * relative to 0x18220000) and a synthetic command-database image answers the cmd-db window.
 * The fake scripts the three things real hardware does that matter here:
 *
 *   - a TCS raises its completion latch when CONTROL.TRIGGER is written (unless the test
 *     marks that TCS as "never completes", which is how a send timeout is simulated);
 *   - IRQ_CLEAR clears the latch bit it names (write-1-to-clear), as the DRV does;
 *   - a TCS that still has CONTROL.TRIGGER or CMD_ENABLE set is busy, so a test can pre-load
 *     one or both slots and prove a refusal writes nothing at all.
 *
 * What this suite pins that the old (v150) copy did not:
 *
 *   - the software ownership bitmap `used[kActiveTcsCount]`: a slot owned in software is never
 *     used even when it reads free in hardware (the reclaim-lag race), both slots owned means
 *     -EBUSY with not one register written, and the bitmap is clear again on the success path
 *     and on the timeout path alike (no leaked slot);
 *   - RpmhClient::kBluetooth as a first-class aggregate column (raise, then release, with another
 *     client's level surviving the release);
 *   - CmdDbImage(): one shared database image instead of a per-call map/parse/unmap.
 *
 * Build (macOS):
 *   clang++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror \
 *       -Wl,-adhoc_codesign -I package/core/Common -I package/soc/Qcom/rpmh \
 *       package/soc/Qcom/rpmh/tests/rpmh_test.cpp package/soc/Qcom/rpmh/DaguRpmh.cpp \
 *       -o /tmp/test_rpmh
 */
#include "DaguRpmh.h"

#include <cstdio>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

static void checkU32(const char* what, UINT32 got, UINT32 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got 0x%08x (%u) want 0x%08x (%u)\n", __FILE__, line, what,
                    (unsigned)got, (unsigned)got, (unsigned)want, (unsigned)want);
    }
}

static void checkI32(const char* what, INT32 got, INT32 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got %d want %d\n", __FILE__, line, what, (int)got, (int)want);
    }
}

#define CHECK_U32(got, want) checkU32(#got, (UINT32)(got), (UINT32)(want), __LINE__)
#define CHECK_I32(got, want) checkI32(#got, (INT32)(got), (INT32)(want), __LINE__)
#define SECTION(name) std::printf("== %s\n", name)

using namespace dagu_qcom;

/* ========================================================================================= */
/* fake RSC DRV-2 register file                                                               */
/* ========================================================================================= */

constexpr UINT32 kRscWords = kAppsRscSize / 4u;
constexpr UINT32 kTraceMax = 256u;

struct Trace {
    UINT32 off;
    UINT32 val;
};

struct FakeRsc {
    UINT32 regs[kRscWords];
    UINT32 writeCount;
    UINT32 traceCount;
    Trace trace[kTraceMax];
    UINT32 timeoutTcs; /* kInvalidTcs = every TCS completes */
    UINT32 triggers;
    UINT32 lastTriggerTcs;
    UINT32 delayUs;
    const UINT8* db;
    UINTN dbBytes;
};

static FakeRsc g_fake;

static void fakeReset()
{
    for (UINT32 i = 0; i < kRscWords; ++i) g_fake.regs[i] = 0u;
    g_fake.writeCount = 0u;
    g_fake.traceCount = 0u;
    g_fake.timeoutTcs = kInvalidTcs;
    g_fake.triggers = 0u;
    g_fake.lastTriggerTcs = kInvalidTcs;
    g_fake.delayUs = 0u;
}

static UINT32 fakeRead32(void* context, UINT32 offset)
{
    (void)context;
    if (offset + 3u >= kAppsRscSize) return 0u;
    return g_fake.regs[offset >> 2];
}

static void fakeWrite32(void* context, UINT32 offset, UINT32 value)
{
    (void)context;
    if (offset + 3u >= kAppsRscSize) return;
    g_fake.regs[offset >> 2] = value;
    if (g_fake.traceCount < kTraceMax) {
        g_fake.trace[g_fake.traceCount].off = offset;
        g_fake.trace[g_fake.traceCount].val = value;
        g_fake.traceCount++;
    }
    g_fake.writeCount++;

    if (offset < kTcsOffset) return;
    const UINT32 rel = offset - kTcsOffset;
    if (rel >= kTcsStride * kActiveTcsCount) return;
    const UINT32 tcs = rel / kTcsStride;
    const UINT32 within = rel % kTcsStride;

    if (within == kDrvIrqClear) {
        g_fake.regs[(kTcsOffset + kDrvIrqStatus) >> 2] &= ~value;
        return;
    }
    if (within == kTcsControl && tcs < kActiveTcsCount && (value & kTcsAmcModeTrigger) != 0u) {
        g_fake.triggers++;
        g_fake.lastTriggerTcs = tcs;
        if (tcs != g_fake.timeoutTcs) {
            g_fake.regs[(kTcsOffset + kDrvIrqStatus) >> 2] |= (1u << tcs);
        }
    }
}

static void fakeDelay(void* context, UINT32 microseconds)
{
    (void)context;
    g_fake.delayUs += microseconds;
}

static const UINT8* fakeCmdDb(void* context, UINTN* bytes)
{
    (void)context;
    if (bytes != nullptr) *bytes = g_fake.dbBytes;
    return g_fake.db;
}

static RpmhBackend fakeBackend()
{
    RpmhBackend backend;
    backend.context = nullptr;
    backend.read32 = &fakeRead32;
    backend.write32 = &fakeWrite32;
    backend.udelay = &fakeDelay;
    backend.cmd_db = &fakeCmdDb;
    return backend;
}

/* Every register write this module made, so a test can prove "nothing was written". */
static UINT32 lastWriteTo(UINT32 offset)
{
    for (UINT32 i = g_fake.traceCount; i > 0u; --i) {
        if (g_fake.trace[i - 1u].off == offset) return g_fake.trace[i - 1u].val;
    }
    return 0xFFFFFFFFu;
}

static BOOL wroteTo(UINT32 offset, UINT32 value)
{
    for (UINT32 i = 0; i < g_fake.traceCount; ++i) {
        if (g_fake.trace[i].off == offset && g_fake.trace[i].val == value) return TRUE;
    }
    return FALSE;
}

/* A transaction lands on whichever Active TCS was free (round-robin), so "the last command
 * word written" has to be searched across both slots rather than at TCS 0's absolute offset. */
/* Address of one register of command `cmd` in TCS `tcs`. */
static UINT32 tcsRegOffset(UINT32 tcs, UINT32 cmd, UINT32 regOffset)
{
    return kTcsOffset + kTcsStride * tcs + kCmdStride * cmd + regOffset;
}

/* TRUE when `offset` is this register (any TCS, any command slot). */
static BOOL isRegAnywhere(UINT32 offset, UINT32 regOffset)
{
    for (UINT32 t = 0; t < kActiveTcsCount; ++t) {
        for (UINT32 c = 0; c < kMaxCmdsPerTcs; ++c) {
            if (offset == tcsRegOffset(t, c, regOffset)) return TRUE;
        }
    }
    return FALSE;
}

static UINT32 lastWriteToAnyTcs(UINT32 regOffset)
{
    for (UINT32 i = g_fake.traceCount; i > 0u; --i) {
        if (isRegAnywhere(g_fake.trace[i - 1u].off, regOffset)) return g_fake.trace[i - 1u].val;
    }
    return 0xFFFFFFFFu;
}

static BOOL wroteToAnyTcs(UINT32 regOffset, UINT32 value)
{
    for (UINT32 i = 0; i < g_fake.traceCount; ++i) {
        if (g_fake.trace[i].val != value) continue;
        if (isRegAnywhere(g_fake.trace[i].off, regOffset)) return TRUE;
    }
    return FALSE;
}

/* ========================================================================================= */
/* synthetic command database                                                                 */
/* ========================================================================================= */

constexpr UINT32 kImageBytes = kCmdDbSize;
constexpr UINT32 kEntryArea = 0x40u;  /* relative to byte 144 */
constexpr UINT32 kDataArea = 0x800u;  /* relative to byte 144 */
constexpr UINT32 kAuxStride = 0x20u;  /* room for the full 16-entry table */

static UINT8 g_image[kImageBytes];

static void put16(UINTN at, UINT16 value)
{
    g_image[at] = (UINT8)(value & 0xFFu);
    g_image[at + 1u] = (UINT8)((value >> 8) & 0xFFu);
}

static void put32(UINTN at, UINT32 value)
{
    put16(at, (UINT16)(value & 0xFFFFu));
    put16(at + 2u, (UINT16)((value >> 16) & 0xFFFFu));
}

static UINT32 g_entryCount; /* entries in slave 0 */
static UINT32 g_auxNext;    /* next free aux offset inside the data area */

static void imageReset()
{
    for (UINT32 i = 0; i < kImageBytes; ++i) g_image[i] = 0u;
    put32(0u, 1u);                     /* version */
    put32(4u, kCmdDbMagic);            /* magic */
    put32(kCmdDbChecksumOffset, 0u);
    put32(kCmdDbReservedOffset, 0u);
    put16(8u, 1u);                     /* slave 0 id */
    put16(8u + 2u, (UINT16)kEntryArea);
    put16(8u + 4u, (UINT16)kDataArea);
    put16(8u + 6u, 0u);                /* entry count, fixed up per add */
    g_entryCount = 0u;
    g_auxNext = 0u;
    g_fake.db = g_image;
    g_fake.dbBytes = kImageBytes;
}

static void imageSetSlaveCount()
{
    put16(8u + 6u, (UINT16)g_entryCount);
}

/* Adds one entry with a level table. `levels` may be null for a resource with no aux data
 * (a VRM LDO), which is the "raw SendActive, never an ARC vote" case. */
static void imageAdd(const char* name, UINT32 address, const UINT16* levels, UINT32 count)
{
    const UINTN entry = kCmdDbHeaderBytes + kEntryArea + (UINTN)kCmdDbEntryBytes * g_entryCount;
    for (UINT32 i = 0; i < kCmdDbNameBytes && name[i] != 0; ++i) {
        g_image[entry + i] = (UINT8)name[i];
    }
    put32(entry + 8u, 0u);
    put32(entry + 12u, 0u);
    put32(entry + 16u, address);
    const UINT32 aux = g_auxNext;
    g_auxNext += kAuxStride;
    put16(entry + 20u, (UINT16)((levels != nullptr) ? count * 2u : 0u));
    put16(entry + 22u, (UINT16)aux);
    if (levels != nullptr) {
        const UINTN at = kCmdDbHeaderBytes + kDataArea + aux;
        for (UINT32 i = 0; i < count && i < kMaxLevels; ++i) put16(at + 2u * i, levels[i]);
    }
    g_entryCount++;
    imageSetSlaveCount();
}

/* Corruptible variant: an entry whose aux block claims to start far outside the image. */
static void imageAddRawAux(const char* name, UINT32 address, UINT16 auxBytes, UINT16 auxOffset)
{
    const UINTN entry = kCmdDbHeaderBytes + kEntryArea + (UINTN)kCmdDbEntryBytes * g_entryCount;
    for (UINT32 i = 0; i < kCmdDbNameBytes && name[i] != 0; ++i) {
        g_image[entry + i] = (UINT8)name[i];
    }
    put32(entry + 16u, address);
    put16(entry + 20u, auxBytes);
    put16(entry + 22u, auxOffset);
    g_entryCount++;
    imageSetSlaveCount();
}

/* AOSP-ish SM8250 ARC tables. The wire value is the *index*, not the level. */
static const UINT16 kMmcxLevels[] = {0u, 128u, 192u, 256u, 307u, 384u};
static const UINT16 kMxLevels[] = {0u, 128u, 200u, 256u, 300u, 384u};
static const UINT16 kLcxLevels[] = {0u, 128u, 192u, 256u, 384u};
static const UINT16 kLmxLevels[] = {0u, 128u, 192u, 256u, 384u};
static const UINT16 kCxLevels[] = {0u, 128u, 192u}; /* deliberately tops out at 192 */

constexpr UINT32 kMmcxAddr = 0x0052C040u;
constexpr UINT32 kMxAddr = 0x0052C080u;
constexpr UINT32 kLcxAddr = 0x0052C000u;
constexpr UINT32 kLmxAddr = 0x0052C020u;
constexpr UINT32 kCxAddr = 0x0052C0C0u;
constexpr UINT32 kLdoA5Addr = 0x0043C000u;

static void imageStandard()
{
    imageReset();
    imageAdd("mmcx.lvl", kMmcxAddr, kMmcxLevels, 6u);
    imageAdd("mx.lvl", kMxAddr, kMxLevels, 6u);
    imageAdd("lcx.lvl", kLcxAddr, kLcxLevels, 5u);
    imageAdd("lmx.lvl", kLmxAddr, kLmxLevels, 5u);
    imageAdd("cx.lvl", kCxAddr, kCxLevels, 3u);
    imageAdd("ldoa5", kLdoA5Addr, nullptr, 0u);
}

/* Fresh fake + standard image + backend installed + Init(). */
static void setupStandard()
{
    fakeReset();
    imageStandard();
    SetBackendForTest(fakeBackend());
    CHECK_I32(Init(), kRpmhOk);
}

/* The module's name compare is internal; the test only needs "same 9-byte field". */
static /* Compares the 9-byte name form against a caller's C string. The walk stops at the first NUL
 * on both sides: a caller string is only as long as its terminator plus one, so comparing all
 * nine bytes unconditionally would read past it (and "cx.lvl" would then never match itself). */
BOOL nameEquals(const char* a, const char* b)
{
    for (UINT32 i = 0; i < kResourceNameBytes; ++i) {
        if (a[i] != b[i]) return FALSE;
        if (a[i] == 0) return TRUE;
    }
    return TRUE;
}

static const RpmhTrackInfo* statsArc(const RpmhStats& stats, const char* name)
{
    for (UINT32 i = 0; i < stats.tracked; ++i) {
        if (nameEquals(stats.arcs[i].name, name)) return &stats.arcs[i];
    }
    return nullptr;
}

/* ========================================================================================= */
/* sections                                                                                    */
/* ========================================================================================= */

static void testConstants()
{
    SECTION("hardware geometry is this board's (DaguUsbHw.h / DaguRpmhVote.cpp)");
    CHECK_U32(kCmdDbPhys, 0x80860000u);
    CHECK_U32(kCmdDbSize, 0x00020000u);
    CHECK_U32(kAppsRscDrv2Phys, 0x18220000u);
    CHECK_U32(kAppsRscSize, 0x00010000u);
    CHECK_U32(kTcsOffset, 0x0D00u);
    CHECK_U32(kTcsStride, 672u);
    CHECK_U32(kCmdStride, 20u);
    CHECK_U32(kActiveTcsCount, 2u);
    CHECK_U32(kMaxCmdsPerTcs, 16u);
    CHECK_U32(kMaxLevels, 16u);
    CHECK_U32(kTcsCmdWaitForCmpl, 0x10u);
    CHECK_U32(kTcsControl, 0x14u);
    CHECK_U32(kTcsCmdEnable, 0x1Cu);
    CHECK_U32(kTcsCmdMsgId, 0x30u);
    CHECK_U32(kTcsCmdAddr, 0x34u);
    CHECK_U32(kTcsCmdData, 0x38u);
    CHECK_U32(kDrvIrqEnable, 0x00u);
    CHECK_U32(kDrvIrqStatus, 0x04u);
    CHECK_U32(kDrvIrqClear, 0x08u);
    CHECK_U32(kTcsAmcModeEnable, 1u << 16);
    CHECK_U32(kTcsAmcModeTrigger, 1u << 24);
    CHECK_U32(kCmdMsgIdLen | kCmdMsgIdRespReq | kCmdMsgIdWrite, 0x00010108u);

    /* R1: two Active TCS is a compile-time fact in the header and a runtime one here. The leased
     * slot design, the ownership bitmap and the per-slot counters are all sized by it. */
    static_assert(kActiveTcsCount == 2u, "DRV-2 has two Active TCS (qcom,tcs-config)");
    static_assert(kMaxClients == static_cast<UINT32>(RpmhClient::kCount),
                  "the aggregate table's column count must equal kMaxClients");
    CHECK_U32(static_cast<UINT32>(RpmhClient::kCount), kMaxClients);
    CHECK_U32(static_cast<UINT32>(RpmhClient::kBluetooth), 5u);
    /* S3-1: the sensor DSP's own column, appended to the table so kAudio's vote is never shared. */
    CHECK_U32(static_cast<UINT32>(RpmhClient::kSlpi), 6u);
    static_assert(static_cast<UINT32>(RpmhClient::kSlpi) < kMaxClients,
                  "the SLPI column must fit the aggregate table");
    CHECK(kMaxClients == 7u);

    /* The completion latch lives inside the TCS region (DRV-2 + 0x0D04), not at DRV-2 + 0x04. */
    CHECK_U32(kTcsOffset + kDrvIrqStatus, 0x0D04u);

    /* Both Active TCS and all 16 command slots fit inside the 64 KiB window. */
    CHECK_U32(kTcsOffset + kTcsStride * (kActiveTcsCount - 1u), 0x0FA0u);
    CHECK(kTcsOffset + kTcsStride * (kActiveTcsCount - 1u) + kCmdStride * (kMaxCmdsPerTcs - 1u) +
              kTcsCmdData + 4u <=
          kAppsRscSize);

    SECTION("cmd-db geometry (cmd-db.c, 144-byte header, 24-byte entries)");
    CHECK_U32(kCmdDbMagic, 0x0c0330dbu);
    CHECK_U32(kCmdDbHeaderBytes, 144u);
    CHECK_U32(kCmdDbEntryBytes, 24u);
    CHECK_U32(kCmdDbSlaveBytes, 16u);
    CHECK_U32(kCmdDbSlaveCount, 8u);
    CHECK_U32(kCmdDbNameBytes, 8u);
    CHECK_U32(kResourceNameBytes, 9u);
}

static void testParse()
{
    SECTION("cmd-db parse: a valid ARC entry, its address and its index-ordered table");
    imageReset();
    imageAdd("mmcx.lvl", kMmcxAddr, kMmcxLevels, 6u);
    imageAdd("ldoa5", kLdoA5Addr, nullptr, 0u);

    RpmhResource res;
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "mmcx.lvl", &res), kRpmhOk);
    CHECK(res.valid);
    CHECK_U32(res.addr, kMmcxAddr);
    CHECK_U32(res.level_count, 6u);
    CHECK_U32(res.levels[0], 0u);
    CHECK_U32(res.levels[1], 128u);
    CHECK_U32(res.levels[2], 192u);
    CHECK_U32(res.levels[3], 256u);
    CHECK_U32(res.levels[4], 307u);
    CHECK_U32(res.levels[5], 384u);
    /* The requested name comes back NUL padded in the 9-byte form ("mmcx.lvl" is 8 bytes,
     * so only the ninth byte is the terminator). */
    CHECK(res.name[8] == 0);

    SECTION("cmd-db parse: a resource with no level table (a VRM LDO) is valid but has 0 levels");
    RpmhResource ldo;
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "ldoa5", &ldo), kRpmhOk);
    CHECK(ldo.valid);
    CHECK_U32(ldo.addr, kLdoA5Addr);
    CHECK_U32(ldo.level_count, 0u);

    SECTION("cmd-db parse: the table's leading 0 (the RET corner) does not end the walk");
    imageReset();
    const UINT16 retFirst[] = {0u, 128u, 192u};
    imageAdd("cx.lvl", kCxAddr, retFirst, 3u);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "cx.lvl", &res), kRpmhOk);
    CHECK_U32(res.level_count, 3u);
    CHECK_U32(res.levels[0], 0u);

    SECTION("cmd-db parse: rejections");
    RpmhResource bad;
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "mmcx.lvl", &bad), kRpmhNotFound);
    CHECK(!bad.valid);
    CHECK_U32(bad.addr, 0u);

    /* A name longer than the 8-byte field is an argument error, not a lookup miss: it could
     * never be represented and would otherwise alias a shorter name. */
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "mmcx.lvlx", &bad), kRpmhArgument);

    CHECK_I32(ParseCmdDbEntry(nullptr, kImageBytes, "cx.lvl", &bad), kRpmhArgument);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, nullptr, &bad), kRpmhArgument);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "cx.lvl", nullptr), kRpmhArgument);

    /* Shorter than the header, then a wrong magic. */
    CHECK_I32(ParseCmdDbEntry(g_image, 100u, "cx.lvl", &bad), kRpmhNoMagic);
    UINT8 save = g_image[4];
    g_image[4] = 0xFFu;
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "cx.lvl", &bad), kRpmhNoMagic);
    g_image[4] = save;

    SECTION("cmd-db parse: corruption is reported, never guessed around");
    imageReset();
    imageAdd("cx.lvl", 0u, retFirst, 3u); /* resource address 0 is unusable */
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "cx.lvl", &bad), kRpmhCorrupt);

    imageReset();
    /* The aux block starts inside the image but the caller's size stops before its end, so the
     * level table would be read past the buffer it was told about. */
    imageAddRawAux("cx.lvl", kCxAddr, 0x40u, 0u);
    CHECK_I32(ParseCmdDbEntry(g_image, kCmdDbHeaderBytes + kDataArea + 0x20u, "cx.lvl", &bad),
              kRpmhCorrupt);

    imageReset();
    imageAdd("cx.lvl", kCxAddr, retFirst, 3u);
    put16(8u + 6u, 6000u); /* 6000 * 24 bytes of entries run past the image */
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "cx.lvl", &bad), kRpmhCorrupt);

    SECTION("cmd-db parse: an 'lcx.lvlX' entry is not 'lcx.lvl'");
    imageReset();
    imageAdd("lcx.lvlX", kLcxAddr, kLcxLevels, 5u);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "lcx.lvl", &bad), kRpmhNotFound);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "lcx.lvlX", &bad), kRpmhOk);
    CHECK_U32(bad.addr, kLcxAddr);

    SECTION("cmd-db parse: a 16-entry table fills every slot and no more");
    imageReset();
    UINT16 full[kMaxLevels];
    for (UINT32 i = 0; i < kMaxLevels; ++i) full[i] = (UINT16)(16u * (i + 1u));
    imageAdd("mmcx.lvl", kMmcxAddr, full, kMaxLevels);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "mmcx.lvl", &res), kRpmhOk);
    CHECK_U32(res.level_count, kMaxLevels);
    CHECK_U32(res.levels[15], 256u);
}

static void testLevelIndex()
{
    SECTION("level index: exact, round up, off, above-the-table refusal");
    RpmhResource res;
    imageReset();
    imageAdd("cx.lvl", kCxAddr, kCxLevels, 3u);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "cx.lvl", &res), kRpmhOk);

    UINT32 index = 0xDEADBEEFu;
    BOOL exact = FALSE;

    CHECK_I32(LookupLevelIndex(res, 0u, &index, &exact), kRpmhOk);
    CHECK_U32(index, 0u);
    CHECK(exact); /* index 0 is the off vote, exact by construction */

    CHECK_I32(LookupLevelIndex(res, 128u, &index, &exact), kRpmhOk);
    CHECK_U32(index, 1u);
    CHECK(exact);

    CHECK_I32(LookupLevelIndex(res, 192u, &index, &exact), kRpmhOk);
    CHECK_U32(index, 2u);
    CHECK(exact);

    /* 200 is covered by the 192 corner at index 2? No: the table is {0,128,192}, so 200 is
     * above it. A table that has a gap is what "round up" means, see the next case. */
    CHECK_I32(LookupLevelIndex(res, 200u, &index, &exact), kRpmhLevelUnsupported);

    RpmhResource wide;
    imageReset();
    imageAdd("mmcx.lvl", kMmcxAddr, kMmcxLevels, 6u);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "mmcx.lvl", &wide), kRpmhOk);

    CHECK_I32(LookupLevelIndex(wide, 200u, &index, &exact), kRpmhOk);
    CHECK_U32(index, 3u); /* 200 rounds up to 256, never down to 192 */
    CHECK(!exact);

    CHECK_I32(LookupLevelIndex(wide, 384u, &index, &exact), kRpmhOk);
    CHECK_U32(index, 5u);
    CHECK(exact);

    /* Above the whole table: refused, and *out_idx is not even written. */
    index = 0xDEADBEEFu;
    CHECK_I32(LookupLevelIndex(wide, 512u, &index, &exact), kRpmhLevelUnsupported);
    CHECK_U32(index, 0xDEADBEEFu);

    SECTION("level index: a resource with no table, an invalid resource, a null output");
    RpmhResource ldo;
    imageReset();
    imageAdd("ldoa5", kLdoA5Addr, nullptr, 0u);
    CHECK_I32(ParseCmdDbEntry(g_image, kImageBytes, "ldoa5", &ldo), kRpmhOk);
    CHECK_I32(LookupLevelIndex(ldo, 128u, &index, nullptr), kRpmhNoLevels);

    RpmhResource blank;
    blank.valid = FALSE;
    blank.level_count = 4u;
    CHECK_I32(LookupLevelIndex(blank, 128u, &index, nullptr), kRpmhArgument);
    CHECK_I32(LookupLevelIndex(wide, 128u, nullptr, nullptr), kRpmhArgument);
}

static void testInitAndQuery()
{
    SECTION("init: no backend in a host build means Init() refuses, not crashes");
    ResetForTest();
    CHECK_I32(Init(), kRpmhArgument);

    RpmhStats stats;
    GetStats(&stats);
    CHECK(!stats.initialized);

    SECTION("init: an injected backend arms the module and maps the cmd-db");
    setupStandard();
    GetStats(&stats);
    CHECK(stats.initialized);
    CHECK(stats.backendInjected);
    CHECK(stats.rscReady);
    CHECK(stats.cmdDbReady);
    CHECK_U32(stats.sends, 0u);
    CHECK_I32(Init(), kRpmhOk); /* idempotent */

    SECTION("query: reads the database and writes no register at all");
    RpmhResource res;
    CHECK_I32(QueryResource("mmcx.lvl", &res), kRpmhOk);
    CHECK_U32(res.addr, kMmcxAddr);
    CHECK_U32(res.level_count, 6u);
    CHECK_I32(QueryResource("nope", &res), kRpmhNotFound);
    CHECK_I32(QueryResource(nullptr, &res), kRpmhArgument);
    CHECK_I32(QueryResource("mmcx.lvl", nullptr), kRpmhArgument);
    CHECK_U32(g_fake.writeCount, 0u);
    CHECK_U32(g_fake.triggers, 0u);

    SECTION("query: a cmd-db that does not parse is reported, and Init still succeeds");
    fakeReset();
    imageReset();
    put32(4u, 0u); /* no magic */
    SetBackendForTest(fakeBackend());
    CHECK_I32(Init(), kRpmhOk);
    GetStats(&stats);
    CHECK(stats.initialized);
    CHECK(!stats.cmdDbReady);
    CHECK_I32(QueryResource("mmcx.lvl", &res), kRpmhNoMagic);
    /* ... and an ARC vote then fails cleanly instead of inventing an address. */
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 192u), kRpmhNoWindow);
    CHECK_U32(g_fake.writeCount, 0u);
}

static void testSendActive()
{
    SECTION("SendActive: a 3-word VRM vote (mode / voltage / enable) in one TCS transaction");
    setupStandard();
    const UINT32 base = kTcsOffset; /* TCS 0 */

    RpmhCmd cmds[3];
    cmds[0] = RpmhCmd(kLdoA5Addr + 0x8u, 7u);          /* mode  = HPM */
    cmds[1] = RpmhCmd(kLdoA5Addr + 0x0u, 1800u);       /* voltage = 1800 mV */
    cmds[2] = RpmhCmd(kLdoA5Addr + 0x4u, 1u);          /* enable */
    CHECK_I32(SendActive(cmds, 3u), kRpmhOk);

    CHECK_U32(g_fake.triggers, 1u);
    CHECK_U32(g_fake.lastTriggerTcs, 0u);
    CHECK_U32(lastWriteTo(base + kTcsControl), 0u);

    /* The message id the kernel writes for a write-with-response of 8 bytes. */
    CHECK(wroteTo(base + kTcsCmdMsgId, 0x00010108u));
    CHECK(wroteTo(base + kTcsCmdAddr, kLdoA5Addr + 0x8u));
    CHECK(wroteTo(base + kTcsCmdData, 7u));
    CHECK(wroteTo(base + kCmdStride + kTcsCmdAddr, kLdoA5Addr + 0x0u));
    CHECK(wroteTo(base + kCmdStride + kTcsCmdData, 1800u));
    CHECK(wroteTo(base + 2u * kCmdStride + kTcsCmdAddr, kLdoA5Addr + 0x4u));
    CHECK(wroteTo(base + 2u * kCmdStride + kTcsCmdData, 1u));

    /* All three commands wait for completion, and the enable mask names all three. */
    CHECK(wroteTo(base + kTcsCmdWaitForCmpl, 0x7u));
    CHECK(wroteTo(base + kTcsCmdEnable, 0x7u));

    /* Reclaimed: enable/wait cleared, latch cleared. */
    CHECK_U32(lastWriteTo(base + kTcsCmdEnable), 0u);
    CHECK_U32(lastWriteTo(base + kTcsCmdWaitForCmpl), 0u);
    CHECK_U32(g_fake.regs[(kTcsOffset + kDrvIrqStatus) >> 2] & 1u, 0u);

    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.sends, 1u);
    CHECK_U32(stats.tcs_used[0], 1u);
    CHECK_U32(stats.tcs_used[1], 0u);
    CHECK_U32(stats.failures, 0u);

    SECTION("SendActive: the round-robin hint moves the next vote to TCS 1");
    RpmhCmd one = RpmhCmd(kMmcxAddr, 2u);
    CHECK_I32(SendActive(&one, 1u), kRpmhOk);
    CHECK_U32(g_fake.lastTriggerTcs, 1u);
    GetStats(&stats);
    CHECK_U32(stats.sends, 2u);
    CHECK_U32(stats.tcs_used[0], 1u);
    CHECK_U32(stats.tcs_used[1], 1u);

    SECTION("SendActive: wait_cmpl = FALSE keeps that command out of the wait mask");
    setupStandard();
    RpmhCmd mixed[2];
    mixed[0] = RpmhCmd(kLcxAddr, 1u, TRUE);
    mixed[1] = RpmhCmd(kLmxAddr, 1u, FALSE);
    CHECK_I32(SendActive(mixed, 2u), kRpmhOk);
    CHECK(wroteTo(kTcsOffset + kTcsCmdWaitForCmpl, 0x1u));
    CHECK(wroteTo(kTcsOffset + kTcsCmdEnable, 0x3u));

    SECTION("SendActive: argument and capacity refusals write nothing");
    setupStandard();
    RpmhCmd bad = RpmhCmd(0u, 1u); /* a resource with no address */
    CHECK_I32(SendActive(&bad, 1u), kRpmhArgument);
    CHECK_I32(SendActive(nullptr, 1u), kRpmhArgument);
    CHECK_I32(SendActive(&bad, 0u), kRpmhArgument);
    RpmhCmd many[kMaxCmdsPerTcs + 1u];
    for (UINT32 i = 0; i < kMaxCmdsPerTcs + 1u; ++i) many[i] = RpmhCmd(kMmcxAddr, i);
    CHECK_I32(SendActive(many, kMaxCmdsPerTcs + 1u), kRpmhTooMany);
    CHECK_U32(g_fake.writeCount, 0u);
    CHECK_U32(g_fake.triggers, 0u);
}

static void testTcsSelection()
{
    SECTION("TCS 0 busy with a foreign request: the vote moves to TCS 1");
    setupStandard();
    g_fake.regs[(kTcsOffset + kTcsControl) >> 2] = kTcsAmcModeEnable | kTcsAmcModeTrigger;

    RpmhCmd cmd = RpmhCmd(kMmcxAddr, 2u);
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk);
    CHECK_U32(g_fake.lastTriggerTcs, 1u);

    SECTION("TCS 0 busy in CMD_ENABLE alone (a request still in flight) is busy too");
    setupStandard();
    g_fake.regs[(kTcsOffset + kTcsCmdEnable) >> 2] = 0x1u;
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk);
    CHECK_U32(g_fake.lastTriggerTcs, 1u);

    SECTION("both slots busy: -EBUSY and not one register written");
    setupStandard();
    g_fake.regs[(kTcsOffset + kTcsControl) >> 2] = kTcsAmcModeEnable | kTcsAmcModeTrigger;
    g_fake.regs[(kTcsOffset + kTcsStride + kTcsCmdEnable) >> 2] = 0x1u;

    static UINT32 before[kRscWords];
    for (UINT32 i = 0; i < kRscWords; ++i) before[i] = g_fake.regs[i];

    CHECK_I32(SendActive(&cmd, 1u), kRpmhBusy);
    CHECK_U32(g_fake.writeCount, 0u);
    CHECK_U32(g_fake.triggers, 0u);

    BOOL unchanged = TRUE;
    for (UINT32 i = 0; i < kRscWords; ++i) {
        if (before[i] != g_fake.regs[i]) unchanged = FALSE;
    }
    CHECK(unchanged);

    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.busy, 1u);
    CHECK_U32(stats.failures, 1u);
    CHECK_U32(stats.sends, 0u);

    /* The refusal waited before giving up, but stayed bounded. */
    CHECK(g_fake.delayUs >= kBusyRetries * kBusyRetryUs);
}

static void testTimeout()
{
    SECTION("a send timeout: -110, the TCS is reclaimed anyway, and the next vote works");
    setupStandard();
    g_fake.timeoutTcs = 0u; /* TCS 0 never raises its latch */

    RpmhCmd cmd = RpmhCmd(kMmcxAddr, 2u);
    CHECK_I32(SendActive(&cmd, 1u), kRpmhTimeout);
    CHECK_U32(g_fake.triggers, 1u);
    CHECK_U32(g_fake.lastTriggerTcs, 0u);
    CHECK(g_fake.delayUs >= kPollTries * kPollDelayUs);

    /* Reclaimed: nothing is left set that would make the kernel's next request on this TCS
     * report "incomplete". */
    CHECK_U32(g_fake.regs[(kTcsOffset + kTcsControl) >> 2], 0u);
    CHECK_U32(g_fake.regs[(kTcsOffset + kTcsCmdEnable) >> 2], 0u);
    CHECK_U32(g_fake.regs[(kTcsOffset + kTcsCmdWaitForCmpl) >> 2], 0u);
    CHECK_U32(g_fake.regs[(kTcsOffset + kDrvIrqStatus) >> 2] & 1u, 0u);

    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.timeouts, 1u);
    CHECK_U32(stats.failures, 1u);
    CHECK_U32(stats.sends, 0u);

    g_fake.timeoutTcs = kInvalidTcs;
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk); /* proves the slot came back */
    CHECK_U32(g_fake.lastTriggerTcs, 0u);
}

static void testAggregate()
{
    SECTION("max-of-clients: A=192, B=128 keeps 192; A drops to 0 -> 128; both 0 -> index 0");
    setupStandard();

    UINT32 appliedVlvl = 0u;
    UINT32 appliedIdx = 0xFFFFFFFFu;

    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 192u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 192u);
    CHECK_U32(appliedIdx, 2u);
    CHECK(wroteTo(kTcsOffset + kTcsCmdAddr, kMmcxAddr));
    CHECK(wroteTo(kTcsOffset + kTcsCmdData, 2u));

    UINT32 writesAfterFirst = g_fake.writeCount;

    /* B asks for less: the aggregate does not move, so no transaction is spent on it. */
    CHECK_I32(VoteArcLevel(RpmhClient::kVideo, "mmcx.lvl", 128u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 192u);
    CHECK_U32(appliedIdx, 2u);
    CHECK_U32(g_fake.writeCount, writesAfterFirst);

    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.sends, 1u);
    const RpmhTrackInfo* arc = statsArc(stats, "mmcx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) {
        CHECK_U32(arc->applied_vlvl, 192u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kAudio], 192u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kVideo], 128u);
    }

    /* A releases: the hardware must fall back to B's 128, not to 0 (B would brown out). */
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 0u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 128u);
    CHECK_U32(appliedIdx, 1u);
    CHECK_U32(lastWriteToAnyTcs(kTcsCmdData), 1u);

    /* B releases too: index 0, the off vote. */
    CHECK_I32(VoteArcLevel(RpmhClient::kVideo, "mmcx.lvl", 0u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 0u);
    CHECK_U32(appliedIdx, 0u);
    CHECK_U32(lastWriteToAnyTcs(kTcsCmdData), 0u);

    SECTION("a higher request from the second client does raise the rail");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mx.lvl", 128u), kRpmhOk);
    CHECK_I32(VoteArcLevel(RpmhClient::kVideo, "mx.lvl", 300u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 300u);
    CHECK_U32(appliedIdx, 4u);
    CHECK_U32(lastWriteToAnyTcs(kTcsCmdData), 4u);

    SECTION("a level above the whole table is refused: no write, no client record change");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "cx.lvl", 192u), kRpmhOk);
    const UINT32 writes = g_fake.writeCount;
    CHECK_I32(VoteArcLevel(RpmhClient::kVideo, "cx.lvl", 256u), kRpmhLevelUnsupported);
    CHECK_U32(g_fake.writeCount, writes);
    GetStats(&stats);
    arc = statsArc(stats, "cx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) {
        CHECK_U32(arc->applied_vlvl, 192u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kVideo], 0u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kAudio], 192u);
    }

    SECTION("a failed transaction rolls the aggregate back (timeout leaves no dirty state)");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 384u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 384u);
    g_fake.timeoutTcs = 0u;
    g_fake.regs[(kTcsOffset + kTcsStride + kTcsCmdEnable) >> 2] = 0x1u; /* force TCS 0 */
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 128u), kRpmhTimeout);
    GetStats(&stats);
    arc = statsArc(stats, "mmcx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) {
        CHECK_U32(arc->applied_vlvl, 384u); /* still what the hardware holds */
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kAudio], 384u);
    }

    SECTION("an unknown rail and a bad client are refused without touching the hardware");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "nope.lvl", 128u), kRpmhNotFound);
    CHECK_I32(VoteArcLevel(static_cast<RpmhClient>(9), "mmcx.lvl", 128u), kRpmhArgument);
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, nullptr, 128u), kRpmhArgument);
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "", 128u), kRpmhArgument);
    CHECK_U32(g_fake.writeCount, 0u);

    SECTION("S3-1 kSlpi: the SSC column votes and releases without lowering kAudio's rail");
    setupStandard();
    /* The ADSP proxy vote is already on the rail at 128 (what the boot holds). */
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "lcx.lvl", 128u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 128u);
    /* The SSC asks for TURBO on the same rail through its own column. */
    CHECK_I32(VoteArcLevel(RpmhClient::kSlpi, "lcx.lvl", 384u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 384u);
    CHECK_U32(appliedIdx, 4u);
    /* Dropping the SSC vote falls back to kAudio's 128 -- never to the off index 0. */
    CHECK_I32(ClearClientVotes(RpmhClient::kSlpi), kRpmhOk);
    GetStats(&stats);
    arc = statsArc(stats, "lcx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) {
        CHECK_U32(arc->applied_vlvl, 128u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kSlpi], 0u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kAudio], 128u);
    }
}

static void testBatch()
{
    SECTION("VoteArcBatch: mmcx.lvl + mx.lvl travel in ONE TCS transaction");
    setupStandard();
    RpmhArcVote votes[2];
    votes[0].name = "mmcx.lvl";
    votes[0].vlvl = 192u;
    votes[1].name = "mx.lvl";
    votes[1].vlvl = 256u;
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, votes, 2u), kRpmhOk);
    CHECK_U32(g_fake.triggers, 1u);
    CHECK_U32(g_fake.lastTriggerTcs, 0u);
    CHECK(wroteTo(kTcsOffset + kTcsCmdAddr, kMmcxAddr));
    CHECK(wroteTo(kTcsOffset + kTcsCmdData, 2u));
    CHECK(wroteTo(kTcsOffset + kCmdStride + kTcsCmdAddr, kMxAddr));
    CHECK(wroteTo(kTcsOffset + kCmdStride + kTcsCmdData, 3u));
    CHECK(wroteTo(kTcsOffset + kTcsCmdWaitForCmpl, 0x3u));

    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.sends, 1u);
    CHECK_U32(stats.tracked, 2u);

    SECTION("VoteArcBatch: one invalid entry rejects the whole batch, nothing is written");
    const UINT32 writes = g_fake.writeCount;
    RpmhArcVote partial[2];
    partial[0].name = "mmcx.lvl";
    partial[0].vlvl = 256u;
    partial[1].name = "cx.lvl"; /* tops out at 192 */
    partial[1].vlvl = 256u;
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, partial, 2u), kRpmhLevelUnsupported);
    CHECK_U32(g_fake.writeCount, writes);
    GetStats(&stats);
    const RpmhTrackInfo* arc = statsArc(stats, "mmcx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) CHECK_U32(arc->applied_vlvl, 192u); /* the first entry did not slip through */

    SECTION("VoteArcBatch: duplicates, an unknown rail, a bad count");
    RpmhArcVote dup[2];
    dup[0].name = "mmcx.lvl";
    dup[0].vlvl = 192u;
    dup[1].name = "mmcx.lvl";
    dup[1].vlvl = 256u;
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, dup, 2u), kRpmhArgument);

    RpmhArcVote unknown = {"nope.lvl", 128u};
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, &unknown, 1u), kRpmhNotFound);
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, nullptr, 1u), kRpmhArgument);
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, votes, 0u), kRpmhArgument);
    RpmhArcVote many[kMaxCmdsPerTcs + 1u];
    for (UINT32 i = 0; i < kMaxCmdsPerTcs + 1u; ++i) {
        many[i].name = "mmcx.lvl";
        many[i].vlvl = 128u;
    }
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, many, kMaxCmdsPerTcs + 1u), kRpmhTooMany);
    CHECK_U32(g_fake.writeCount, writes);

    SECTION("ClearClientVotes: Video releases, Audio's level survives");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 128u), kRpmhOk);
    RpmhArcVote video[2];
    video[0].name = "mmcx.lvl";
    video[0].vlvl = 192u;
    video[1].name = "mx.lvl";
    video[1].vlvl = 256u;
    CHECK_I32(VoteArcBatch(RpmhClient::kVideo, video, 2u), kRpmhOk);

    CHECK_I32(ClearClientVotes(RpmhClient::kVideo), kRpmhOk);
    /* mmcx.lvl falls back to Audio's 128 (index 1), mx.lvl to index 0, in one transaction. */
    CHECK(wroteToAnyTcs(kTcsCmdAddr, kMmcxAddr));
    CHECK(wroteToAnyTcs(kTcsCmdAddr, kMxAddr));
    CHECK(wroteToAnyTcs(kTcsCmdData, 1u));
    CHECK(wroteToAnyTcs(kTcsCmdData, 0u));

    GetStats(&stats);
    const RpmhTrackInfo* mmcx = statsArc(stats, "mmcx.lvl");
    const RpmhTrackInfo* mx = statsArc(stats, "mx.lvl");
    CHECK(mmcx != nullptr);
    CHECK(mx != nullptr);
    if (mmcx != nullptr) {
        CHECK_U32(mmcx->applied_vlvl, 128u);
        CHECK_U32(mmcx->client_vlvl[(UINT32)RpmhClient::kVideo], 0u);
        CHECK_U32(mmcx->client_vlvl[(UINT32)RpmhClient::kAudio], 128u);
    }
    if (mx != nullptr) {
        CHECK_U32(mx->applied_vlvl, 0u);
        CHECK_U32(mx->applied_idx, 0u);
    }
    CHECK_I32(ClearClientVotes(RpmhClient::kVideo), kRpmhOk); /* nothing left: no transaction */
    CHECK_I32(ClearClientVotes(static_cast<RpmhClient>(9)), kRpmhArgument);

    SECTION("VoteArcLevel: the same vote twice costs no second transaction");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "lcx.lvl", 256u), kRpmhOk);
    const UINT32 idempotent = g_fake.writeCount;
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "lcx.lvl", 256u), kRpmhOk);
    CHECK_U32(g_fake.writeCount, idempotent);
    GetStats(&stats);
    CHECK_U32(stats.sends, 1u);
}

static void testTableLimit()
{
    SECTION("the tracked-rail table holds 16 rails and refuses the 17th");
    fakeReset();
    imageReset();
    static const char* names[17] = {"r0.lvl", "r1.lvl", "r2.lvl",  "r3.lvl",  "r4.lvl", "r5.lvl",
                                    "r6.lvl", "r7.lvl", "r8.lvl",  "r9.lvl",  "r10.lvl", "r11.lvl",
                                    "r12.lvl", "r13.lvl", "r14.lvl", "r15.lvl", "r16.lvl"};
    const UINT16 levels[] = {0u, 128u, 192u};
    for (UINT32 i = 0; i < 17u; ++i) imageAdd(names[i], 0x0052D000u + 0x40u * i, levels, 3u);
    SetBackendForTest(fakeBackend());
    CHECK_I32(Init(), kRpmhOk);

    for (UINT32 i = 0; i < kMaxArcResources; ++i) {
        CHECK_I32(VoteArcLevel(RpmhClient::kAudio, names[i], 192u), kRpmhOk);
    }
    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.tracked, kMaxArcResources);

    const UINT32 writes = g_fake.writeCount;
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, names[kMaxArcResources], 192u), kRpmhTooMany);
    CHECK_U32(g_fake.writeCount, writes);
}

static void testStatsSnapshot()
{
    SECTION("GetStats: counters, per-TCS usage and the aggregates a console would print");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kUsb, "cx.lvl", 192u), kRpmhOk);
    CHECK_I32(VoteArcLevel(RpmhClient::kVideo, "mmcx.lvl", 307u), kRpmhOk);
    CHECK_I32(VoteArcLevel(RpmhClient::kVideo, "mx.lvl", 200u), kRpmhOk);

    RpmhStats stats;
    GetStats(&stats);
    CHECK_U32(stats.sends, 3u);
    CHECK_U32(stats.failures, 0u);
    CHECK_U32(stats.timeouts, 0u);
    CHECK_U32(stats.busy, 0u);
    CHECK_U32(stats.lockTimeouts, 0u);
    CHECK_U32(stats.tcs_used[0] + stats.tcs_used[1], 3u);
    CHECK_U32(stats.tracked, 3u);

    const RpmhTrackInfo* mmcx = statsArc(stats, "mmcx.lvl");
    CHECK(mmcx != nullptr);
    if (mmcx != nullptr) {
        CHECK_U32(mmcx->addr, kMmcxAddr);
        CHECK_U32(mmcx->level_count, 6u);
        CHECK_U32(mmcx->applied_vlvl, 307u);
        CHECK_U32(mmcx->applied_idx, 4u);
    }
    CHECK(statsArc(stats, "mx.lvl") != nullptr);
    CHECK(statsArc(stats, "cx.lvl") != nullptr);
    CHECK(statsArc(stats, "nope") == nullptr);

    /* A null output is ignored, not dereferenced. */
    GetStats(nullptr);
    CHECK(TRUE);
}

/* ========================================================================================= */
/* the software ownership bitmap (rpmh-rsc.c tcs_in_use)                                      */
/* ========================================================================================= */

static void testTcsOwnership()
{
    RpmhCmd cmd = RpmhCmd(kMmcxAddr, 2u);
    RpmhStats stats;

    SECTION("ownership: a slot owned in software is skipped even when it reads free in hardware");
    setupStandard();
    /* The fake register file is all zeros, i.e. the hardware says "both slots free". The bitmap
     * says TCS 0 belongs to a transaction that has not released it yet. That is precisely the
     * reclaim-lag state (CONTROL/CMD_ENABLE writes still on their way out) the old hardware-only
     * probe mis-read, so the bitmap must win: the vote lands on TCS 1. */
    SetTcsOwnerForTest(0u, TRUE);
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk);
    CHECK_U32(g_fake.triggers, 1u);
    CHECK_U32(g_fake.lastTriggerTcs, 1u);

    /* The transaction released its own claim and left the pre-set one alone. */
    GetStats(&stats);
    CHECK(stats.tcs_owned[0]);
    CHECK(!stats.tcs_owned[1]);

    SECTION("ownership: both slots owned -> -EBUSY and not one register written");
    setupStandard();
    SetTcsOwnerForTest(0u, TRUE);
    SetTcsOwnerForTest(1u, TRUE);

    static UINT32 before[kRscWords];
    for (UINT32 i = 0; i < kRscWords; ++i) before[i] = g_fake.regs[i];

    CHECK_I32(SendActive(&cmd, 1u), kRpmhBusy);
    CHECK_U32(g_fake.writeCount, 0u);
    CHECK_U32(g_fake.triggers, 0u);

    BOOL unchanged = TRUE;
    for (UINT32 i = 0; i < kRscWords; ++i) {
        if (before[i] != g_fake.regs[i]) unchanged = FALSE;
    }
    CHECK(unchanged);

    GetStats(&stats);
    CHECK_U32(stats.busy, 1u);
    CHECK_U32(stats.sends, 0u);
    CHECK(stats.tcs_owned[0]);
    CHECK(stats.tcs_owned[1]);
    /* The refusal stayed bounded, exactly like the hardware-busy path. */
    CHECK(g_fake.delayUs >= kBusyRetries * kBusyRetryUs);

    SECTION("ownership: released on the success path and on the timeout path alike");
    setupStandard();
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk);
    GetStats(&stats);
    CHECK(!stats.tcs_owned[0]);
    CHECK(!stats.tcs_owned[1]);

    /* Force the next transaction onto TCS 0 (the round-robin next is 1), then make that slot
     * never complete: the timeout must still release the claim, or the module would lose a slot
     * for the rest of the boot. */
    g_fake.timeoutTcs = 0u;
    g_fake.regs[(kTcsOffset + kTcsStride + kTcsCmdEnable) >> 2] = 0x1u;
    CHECK_I32(SendActive(&cmd, 1u), kRpmhTimeout);
    GetStats(&stats);
    CHECK(!stats.tcs_owned[0]);
    CHECK(!stats.tcs_owned[1]);

    /* The slot really is usable again. */
    g_fake.timeoutTcs = kInvalidTcs;
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk);
    GetStats(&stats);
    CHECK(!stats.tcs_owned[0]);
    CHECK(!stats.tcs_owned[1]);

    SECTION("ownership: an out-of-range slot is ignored, never an out-of-bounds write");
    setupStandard();
    SetTcsOwnerForTest(kActiveTcsCount, TRUE);
    SetTcsOwnerForTest(0xFFFFFFFFu, TRUE);
    GetStats(&stats);
    CHECK(!stats.tcs_owned[0]);
    CHECK(!stats.tcs_owned[1]);
    CHECK_I32(SendActive(&cmd, 1u), kRpmhOk); /* the table was not corrupted */
}

/* ========================================================================================= */
/* RpmhClient::kBluetooth                                                                    */
/* ========================================================================================= */

static void testBluetoothClient()
{
    const UINT32 bt = static_cast<UINT32>(RpmhClient::kBluetooth);
    RpmhStats stats;

    SECTION("kBluetooth: a 256 request raises the aggregate above Audio's 192");
    setupStandard();
    CHECK_I32(VoteArcLevel(RpmhClient::kAudio, "mmcx.lvl", 192u), kRpmhOk);
    UINT32 appliedVlvl = 0u;
    UINT32 appliedIdx = 0u;
    CHECK_I32(VoteArcLevel(RpmhClient::kBluetooth, "mmcx.lvl", 256u, &appliedVlvl, &appliedIdx),
              kRpmhOk);
    CHECK_U32(appliedVlvl, 256u);
    CHECK_U32(appliedIdx, 3u);

    GetStats(&stats);
    const RpmhTrackInfo* arc = statsArc(stats, "mmcx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) {
        CHECK_U32(arc->client_vlvl[bt], 256u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kAudio], 192u);
        /* A new column, not a re-used one: nobody else's vote moved. */
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kUsb], 0u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kVideo], 0u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kDisplay], 0u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kGpu], 0u);
    }

    SECTION("kBluetooth: releasing falls back to Audio's level, and only then to the off vote");
    CHECK_I32(ClearClientVotes(RpmhClient::kBluetooth), kRpmhOk);
    GetStats(&stats);
    arc = statsArc(stats, "mmcx.lvl");
    CHECK(arc != nullptr);
    if (arc != nullptr) {
        CHECK_U32(arc->applied_vlvl, 192u);
        CHECK_U32(arc->applied_idx, 2u);
        CHECK_U32(arc->client_vlvl[bt], 0u);
        CHECK_U32(arc->client_vlvl[(UINT32)RpmhClient::kAudio], 192u);
    }

    /* Clearing a client with no votes is a no-op, not an error and not a transaction. */
    setupStandard();
    const UINT32 writes = g_fake.writeCount;
    CHECK_I32(ClearClientVotes(RpmhClient::kBluetooth), kRpmhOk);
    CHECK_U32(g_fake.writeCount, writes);

    SECTION("kBluetooth: a raw VRM vote (what the five BT rails actually send) is unaffected");
    /* Bluetooth's rails have no ARC table, so they go out through SendActive as the three
     * MODE/VOLTAGE/ENABLE words. The client id is a rail-aggregation column only; it must not
     * change the raw path in any way. */
    setupStandard();
    dagu_qcom::RpmhResource res;
    CHECK_I32(QueryResource("ldoa5", &res), kRpmhOk);
    CHECK_U32(res.level_count, 0u); /* a VRM resource: no corners to index */
    const RpmhCmd words[3] = {RpmhCmd(res.addr + 0x8u, 7u), RpmhCmd(res.addr + 0x0u, 950u),
                              RpmhCmd(res.addr + 0x4u, 1u)};
    CHECK_I32(SendActive(words, 3u), kRpmhOk);
    CHECK(wroteToAnyTcs(kTcsCmdAddr, res.addr + 0x8u));
    CHECK(wroteToAnyTcs(kTcsCmdData, 7u));
    CHECK(wroteToAnyTcs(kTcsCmdData, 950u));
    CHECK(wroteToAnyTcs(kTcsCmdData, 1u));
    GetStats(&stats);
    CHECK_U32(stats.sends, 1u);
    CHECK_U32(stats.tracked, 0u); /* a raw vote tracks no rail */
}

/* ========================================================================================= */
/* CmdDbImage: the shared database mapping                                                   */
/* ========================================================================================= */

static void testCmdDbImage()
{
    SECTION("CmdDbImage: the shared image, mapped once, no register touched");
    setupStandard();
    const UINT8* db = nullptr;
    UINTN bytes = 0u;
    /* No explicit Init(): the accessor arms the module itself, like every other entry point. */
    CHECK_I32(CmdDbImage(&db, &bytes), kRpmhOk);
    CHECK(db != nullptr);
    CHECK_U32((UINT32)bytes, kImageBytes);
    CHECK_U32(g_fake.writeCount, 0u);
    CHECK_U32(g_fake.triggers, 0u);

    /* It really is the database the parser reads, not a private copy. */
    if (db != nullptr) {
        RpmhResource res;
        CHECK_I32(ParseCmdDbEntry(db, bytes, "mmcx.lvl", &res), kRpmhOk);
        CHECK_U32(res.addr, kMmcxAddr);
    }

    /* Two calls hand out the same mapping: no second map, no leak, no copy. */
    const UINT8* again = nullptr;
    UINTN againBytes = 0u;
    CHECK_I32(CmdDbImage(&again, &againBytes), kRpmhOk);
    CHECK(again == db);
    CHECK_U32((UINT32)againBytes, (UINT32)bytes);

    SECTION("CmdDbImage: argument and no-window refusals, with the outputs cleared");
    CHECK_I32(CmdDbImage(nullptr, &bytes), kRpmhArgument);
    CHECK_I32(CmdDbImage(&db, nullptr), kRpmhArgument);
    CHECK_I32(CmdDbImage(nullptr, nullptr), kRpmhArgument);

    /* A backend with no cmd-db callback is a valid board backend (raw VRM votes still work); the
     * accessor must say "no window" rather than hand out a null pointer as success. */
    fakeReset();
    imageReset();
    RpmhBackend backend = fakeBackend();
    backend.cmd_db = nullptr;
    SetBackendForTest(backend);
    CHECK_I32(Init(), kRpmhOk);

    db = reinterpret_cast<const UINT8*>(&g_fake); /* a poisoned value the call must overwrite */
    bytes = 0xDEADu;
    CHECK_I32(CmdDbImage(&db, &bytes), kRpmhNoWindow);
    CHECK(db == nullptr);
    CHECK_U32((UINT32)bytes, 0u);
    CHECK_U32(g_fake.writeCount, 0u);
}

int main()
{
    testConstants();
    testParse();
    testLevelIndex();
    testInitAndQuery();
    testSendActive();
    testTcsSelection();
    testTcsOwnership();
    testTimeout();
    testAggregate();
    testBatch();
    testBluetoothClient();
    testCmdDbImage();
    testTableLimit();
    testStatsSnapshot();

    if (g_failures != 0) {
        std::printf("rpmh: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("rpmh: all %d checks passed\n", g_checks);
    return 0;
}
