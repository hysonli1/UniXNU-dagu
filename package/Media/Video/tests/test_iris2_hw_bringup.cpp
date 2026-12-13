// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_iris2_hw_bringup.cpp - host-side bring-up tests for the IRIS2 hardware layer:
 * M1 (1/3) power/clock/reset sequencing, PAS 9 firmware loading and apps_smmu takeover.
 *
 * Everything here runs against injected operation tables (MmioOps / ScmOps / SmmuOps), which
 * is the whole point of those interfaces: the sequencing, the SCM argument contract, the ELF
 * loader and the stage-1 page-table walk are exercised by the same freestanding C++17 code the
 * kernel builds, with no device and no IOKit.
 *
 * Coverage:
 *   power  - exact register write order of PowerOn (GDSC mvs0c before mvs0, reset pulse, clock
 *            order, reg-preset replay, interrupt mask) and of PowerOff (HPG 6.1.2: X2RPMh=3 ->
 *            AON NOC LPI -> DBLP set/release -> clocks -> resets -> GDSC reverse);
 *            idempotence and the GDSC acknowledgement timeout.
 *   pas    - split venus.mdt + venus.bXX load (metadata = ELF header + hash segment, segments
 *            placed at the carveout, .bss tail zeroed, PAS_INIT_IMAGE -> PAS_MEM_SETUP ->
 *            PAS_AUTH_AND_RESET with PAS id 9), single-file venus.mbn load, pre-linked image
 *            (no MEM_SETUP), out-of-range ELF rejection, missing segment rejection, no-firmware
 *            rejection and PAS_SHUTDOWN;
 *   smmu   - occupied SMR / busy context bank avoidance, the reserved top bank, a translate
 *            context programmed with the board's proven CB image, a 64-bit PA (> 4 GiB) mapped
 *            into the 32-bit IOVA window with a level-by-level page-table check, Unmap, bypass
 *            mode's 4 GiB rule and the reverse-order Teardown restore.
 *   smmu/sg - v137 scatter-gather: 4000 non-contiguous 4 KiB pages behind one contiguous IOVA
 *            slice (every leaf checked, batched cache clean count, both TLB invalidates), its
 *            argument refusals, bypass-mode refusal, and 20 back-to-back large map/free cycles
 *            proving the first-fit IOVA allocator reuses the freed gap instead of leaking the
 *            3.1 GiB window.
 *
 * This file may use <stdio.h>; the code under test may not.
 */
#include <stdio.h>
#include <string.h>

#define DAGU_VIDEO_HOST_TEST 1

#include "../core/Iris2Pas.h"
#include "../core/Iris2Power.h"
#include "../core/Iris2Smmu.h"

/* The three kernel translation units are #included, not linked: tests/run-host-tests.sh only
 * builds the codec/ and hfi/ sources into its kernel-object set (no kernel/), and compiling
 * the exact bytes the kernel build compiles is the point of these tests anyway. The .o + `nm`
 * zero-static-constructor gate is run separately against the three .cpp files. */
#include "../core/Iris2Power.cpp"
#include "../core/Iris2Pas.cpp"
#include "../core/Iris2Smmu.cpp"

using namespace dagu_video;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char *expression, const char *file, int line)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        printf("FAIL %s:%d  %s\n", file, line, expression);
    }
}

#define CHECK(cond) Check((cond), #cond, __FILE__, __LINE__)

void CheckEqU64(unsigned long long want, unsigned long long got, const char *what)
{
    ++g_checks;
    if (want != got) {
        ++g_failures;
        printf("FAIL %s: want 0x%llx got 0x%llx\n", what, want, got);
    }
}

#define CHECK_EQ(want, got, what) CheckEqU64((unsigned long long)(want), (unsigned long long)(got), (what))

/* ============================================================================================
 * 1. Power / clock / reset
 * ========================================================================================== */

constexpr uint64_t kVenus = 0x0AA00000ull;
constexpr uint32_t kOffX2Rpmh = 0x000A0168u;
constexpr uint32_t kOffAonLpiControl = 0x000E0000u;
constexpr uint32_t kOffAonLpiStatus = 0x000E0004u;
constexpr uint32_t kOffDbgBridgeControl = 0x000B0054u;
constexpr uint32_t kOffDbgBridgeStatus = 0x000B0058u;
constexpr uint32_t kOffIntrMask = 0x000B0010u;
constexpr uint32_t kOffRegPreset = 0x000B0088u;

struct FakeMmio {
    struct Entry {
        uint64_t pa;
        uint32_t val;
    };
    struct Write {
        uint64_t pa;
        uint32_t val;
    };

    static constexpr uint32_t kMaxEntries = 64;
    static constexpr uint32_t kMaxWrites = 128;

    Entry regs[kMaxEntries];
    uint32_t reg_count;
    Write journal[kMaxWrites];
    uint32_t writes;
    bool gdsc_ack;
    bool overflow;

    void Reset()
    {
        reg_count = 0;
        writes = 0;
        gdsc_ack = true;
        overflow = false;
        Store(kVenus + kOffIntrMask, 0x1F6u); /* hfi_iris2.c:111-113 reset value */
    }

    void Store(uint64_t pa, uint32_t val)
    {
        for (uint32_t i = 0; i < reg_count; ++i) {
            if (regs[i].pa == pa) {
                regs[i].val = val;
                return;
            }
        }
        if (reg_count >= kMaxEntries) {
            overflow = true;
            return;
        }
        regs[reg_count].pa = pa;
        regs[reg_count].val = val;
        ++reg_count;
    }

    uint32_t Load(uint64_t pa) const
    {
        for (uint32_t i = 0; i < reg_count; ++i) {
            if (regs[i].pa == pa) {
                return regs[i].val;
            }
        }
        return 0u;
    }

    /* The three device behaviours the sequence depends on: a GDSC acknowledges SW_COLLAPSE by
     * setting PWR_ON, and the two low-power handshakes ack from a status register. */
    void Write(uint64_t pa, uint32_t val)
    {
        if (writes < kMaxWrites) {
            journal[writes].pa = pa;
            journal[writes].val = val;
            ++writes;
        } else {
            overflow = true;
        }
        Store(pa, val);
        if (pa == Iris2Power::kGdscMvs0c || pa == Iris2Power::kGdscMvs0) {
            if ((val & 1u) == 0u) {
                Store(pa, gdsc_ack ? (val | 0x80000000u) : val);
            } else {
                Store(pa, val & ~0x80000000u);
            }
        }
        if (pa == kVenus + kOffDbgBridgeControl) {
            Store(kVenus + kOffDbgBridgeStatus, val & 0x7u);
        }
        if (pa == kVenus + kOffAonLpiControl) {
            Store(kVenus + kOffAonLpiStatus, val & 0x1u);
        }
    }
};

uint32_t FakePowerRead(void *ctx, uint64_t pa)
{
    return static_cast<FakeMmio *>(ctx)->Load(pa);
}

void FakePowerWrite(void *ctx, uint64_t pa, uint32_t val)
{
    static_cast<FakeMmio *>(ctx)->Write(pa, val);
}

void FakePowerDelay(void *, uint32_t) {}

void TestPowerOnSequence()
{
    FakeMmio mmio;
    mmio.Reset();

    Iris2Power::MmioOps ops = {};
    ops.read32 = &FakePowerRead;
    ops.write32 = &FakePowerWrite;
    ops.delay_us = &FakePowerDelay;
    ops.ctx = &mmio;

    Iris2Power power;
    CHECK(power.Init(&ops));
    CHECK(!power.IsPowered());
    CHECK_EQ(Iris2Power::kOk, power.PowerOn(), "PowerOn");
    CHECK(power.IsPowered());
    CHECK(!mmio.overflow);

    /* 15 writes: 2 GCC critical + 2 videocc critical + 2 GDSC + 4 reset + 3 clocks + preset + mask. */
    CHECK_EQ(15u, mmio.writes, "PowerOn write count");
    if (mmio.writes != 15u) {
        return;
    }

    /* GCC AHB/XO gates first, then videocc XO/AHB critical branches before GDSCs. */
    CHECK_EQ(Iris2Power::kGccVideoAhb, mmio.journal[0].pa, "gcc_video_ahb");
    CHECK_EQ(Iris2Power::kGccVideoXo, mmio.journal[1].pa, "gcc_video_xo");
    CHECK_EQ(Iris2Power::kVideoCcXoClk, mmio.journal[2].pa, "xo branch");
    CHECK_EQ(Iris2Power::kVideoCcAhbClk, mmio.journal[3].pa, "ahb branch");

    /* mvs0c strictly before mvs0, and SW_COLLAPSE/HW_CONTROL deasserted on both. */
    CHECK_EQ(Iris2Power::kGdscMvs0c, mmio.journal[4].pa, "GDSC #1 is mvs0c");
    CHECK_EQ(Iris2Power::kGdscMvs0, mmio.journal[5].pa, "GDSC #2 is mvs0");
    CHECK_EQ(0u, mmio.journal[4].val & Iris2Power::kGdscSwCollapse, "mvs0c SW_COLLAPSE");
    CHECK_EQ(0u, mmio.journal[5].val & Iris2Power::kGdscSwCollapse, "mvs0 SW_COLLAPSE");
    CHECK_EQ(Iris2Power::kGdscRetainFfEn, mmio.journal[4].val & Iris2Power::kGdscRetainFfEn,
             "mvs0c RETAIN_FF");

    /* AHB->AXI reset pulse on gcc video_axi0, then the core block reset in videocc. */
    CHECK_EQ(Iris2Power::kGccVideoAxi0, mmio.journal[6].pa, "video_axi_reset assert");
    CHECK_EQ(Iris2Power::kGccVideoAxi0ResetBit, mmio.journal[6].val & 0x4u, "reset assert bit");
    CHECK_EQ(0u, mmio.journal[7].val & Iris2Power::kGccVideoAxi0ResetBit, "reset deassert");
    CHECK_EQ(Iris2Power::kVideoCcMvs0cClk, mmio.journal[8].pa, "video_core_reset assert");
    CHECK_EQ(Iris2Power::kVideoCcMvs0cResetBit, mmio.journal[8].val & 0x4u, "core reset bit");

    /* Clocks: DT order gcc -> core_clk -> vcodec_clk. */
    CHECK_EQ(Iris2Power::kGccVideoAxi0, mmio.journal[10].pa, "gcc_video_axi0 branch");
    CHECK_EQ(Iris2Power::kVideoCcMvs0cClk, mmio.journal[11].pa, "core_clk branch");
    CHECK_EQ(Iris2Power::kVideoCcMvs0Clk, mmio.journal[12].pa, "vcodec_clk branch");

    /* qcom,reg-presets = <0xB0088 0x0> replay and the interrupt unmask. */
    CHECK_EQ(kVenus + kOffRegPreset, mmio.journal[13].pa, "reg-preset address");
    CHECK_EQ(0u, mmio.journal[13].val, "reg-preset value");
    CHECK_EQ(kVenus + kOffIntrMask, mmio.journal[14].pa, "intr mask address");
    CHECK_EQ(0x1F6u & ~0x0Cu, mmio.journal[14].val, "intr mask unmask CPU+WD");

    /* Second power-on is refused, not re-run. */
    const uint32_t before = mmio.writes;
    CHECK_EQ(Iris2Power::kErrAlreadyPowered, power.PowerOn(), "PowerOn twice");
    CHECK_EQ(before, mmio.writes, "no writes on refused PowerOn");

    power.Shutdown();
    CHECK(!power.IsInitialised());
}

void TestPowerOffSequence()
{
    FakeMmio mmio;
    mmio.Reset();

    Iris2Power::MmioOps ops = {};
    ops.read32 = &FakePowerRead;
    ops.write32 = &FakePowerWrite;
    ops.delay_us = &FakePowerDelay;
    ops.ctx = &mmio;

    Iris2Power power;
    CHECK(power.Init(&ops));
    CHECK_EQ(Iris2Power::kOk, power.PowerOn(), "PowerOn");
    mmio.writes = 0; /* inspect the power-off journal only */

    CHECK_EQ(Iris2Power::kOk, power.PowerOff(), "PowerOff");
    CHECK(!power.IsPowered());
    CHECK(!mmio.overflow);
    CHECK_EQ(13u, mmio.writes, "PowerOff write count");
    if (mmio.writes != 13u) {
        return;
    }

    /* HPG 6.1.2 step 1..4, in order and before any clock/reset/power change. */
    CHECK_EQ(kVenus + kOffX2Rpmh, mmio.journal[0].pa, "X2RPMh first");
    CHECK_EQ(3u, mmio.journal[0].val, "X2RPMh = 0x3");
    CHECK_EQ(kVenus + kOffAonLpiControl, mmio.journal[1].pa, "AON NOC LPI control");
    CHECK_EQ(1u, mmio.journal[1].val, "AON NOC LPI request");
    CHECK_EQ(kVenus + kOffDbgBridgeControl, mmio.journal[2].pa, "DBLP set");
    CHECK_EQ(7u, mmio.journal[2].val, "DBLP set value");
    CHECK_EQ(kVenus + kOffDbgBridgeControl, mmio.journal[3].pa, "DBLP release");
    CHECK_EQ(0u, mmio.journal[3].val, "DBLP release value");

    /* Clocks off in reverse enable order, then the resets, then the GDSC domains reversed. */
    CHECK_EQ(Iris2Power::kVideoCcMvs0Clk, mmio.journal[4].pa, "vcodec_clk off first");
    CHECK_EQ(Iris2Power::kVideoCcMvs0cClk, mmio.journal[5].pa, "core_clk off");
    CHECK_EQ(Iris2Power::kGccVideoAxi0, mmio.journal[6].pa, "gcc_video_axi0 off");
    CHECK_EQ(Iris2Power::kGdscMvs0, mmio.journal[11].pa, "GDSC mvs0 off before mvs0c");
    CHECK_EQ(Iris2Power::kGdscMvs0c, mmio.journal[12].pa, "GDSC mvs0c off last");
    CHECK_EQ(Iris2Power::kGdscSwCollapse, mmio.journal[11].val & Iris2Power::kGdscSwCollapse,
             "mvs0 SW_COLLAPSE set");
    CHECK_EQ(Iris2Power::kGdscSwCollapse, mmio.journal[12].val & Iris2Power::kGdscSwCollapse,
             "mvs0c SW_COLLAPSE set");

    /* Power-off when already off is a no-op, not an error. */
    const uint32_t before = mmio.writes;
    CHECK_EQ(Iris2Power::kOk, power.PowerOff(), "PowerOff twice");
    CHECK_EQ(before, mmio.writes, "no writes on idle PowerOff");
}

void TestPowerGdscTimeout()
{
    FakeMmio mmio;
    mmio.Reset();
    mmio.gdsc_ack = false; /* the domain never comes up */

    Iris2Power::MmioOps ops = {};
    ops.read32 = &FakePowerRead;
    ops.write32 = &FakePowerWrite;
    ops.delay_us = &FakePowerDelay;
    ops.ctx = &mmio;

    Iris2Power power;
    CHECK(power.Init(&ops));
    CHECK_EQ(Iris2Power::kErrGdscTimeout, power.PowerOn(), "PowerOn timeout");
    CHECK(!power.IsPowered());

    /* Only the first GDSC was enabled: mvs0 is never touched once mvs0c fails. */
    CHECK_EQ(5u, mmio.writes, "no mvs0 write after mvs0c timeout");
}

/* ============================================================================================
 * 2. PAS 9
 * ========================================================================================== */

constexpr uint32_t kCarveoutSize = Iris2Pas::kCarveoutSize;
constexpr uint64_t kCarveoutPa = Iris2Pas::kCarveoutPa;

uint8_t g_dram[kCarveoutSize];

struct FakeScm {
    struct Call {
        uint32_t svc;
        uint32_t cmd;
        uint32_t arginfo;
        uint32_t nargs;
        uint64_t args[3];
    };

    static constexpr uint32_t kMaxCalls = 8;

    Call calls[kMaxCalls];
    uint32_t count;
    uint32_t copies;
    uint32_t zeros;
    uint32_t cleans;
    bool oob;
    bool fail;

    void Reset()
    {
        count = 0;
        copies = 0;
        zeros = 0;
        cleans = 0;
        oob = false;
        fail = false;
        memset(g_dram, 0xCC, sizeof(g_dram));
    }
};

uint8_t *DramAt(FakeScm *scm, uint64_t pa, uint32_t len)
{
    if (pa < kCarveoutPa || (pa - kCarveoutPa) + len > kCarveoutSize) {
        scm->oob = true;
        return nullptr;
    }
    return &g_dram[pa - kCarveoutPa];
}

int FakeScmCall(void *ctx, uint32_t svc, uint32_t cmd, uint32_t arginfo, const uint64_t *args,
                uint32_t nargs, uint64_t *ret0)
{
    FakeScm *scm = static_cast<FakeScm *>(ctx);
    if (scm->count < FakeScm::kMaxCalls) {
        FakeScm::Call &c = scm->calls[scm->count];
        c.svc = svc;
        c.cmd = cmd;
        c.arginfo = arginfo;
        c.nargs = nargs;
        for (uint32_t i = 0; i < 3; ++i) {
            c.args[i] = (args && i < nargs) ? args[i] : 0u;
        }
        ++scm->count;
    }
    if (ret0) {
        *ret0 = 0;
    }
    return scm->fail ? -1 : 0;
}

void FakeScmCopy(void *ctx, uint64_t pa, const uint8_t *src, uint32_t len)
{
    FakeScm *scm = static_cast<FakeScm *>(ctx);
    ++scm->copies;
    uint8_t *dst = DramAt(scm, pa, len);
    if (dst && src) {
        memcpy(dst, src, len);
    }
}

void FakeScmZero(void *ctx, uint64_t pa, uint32_t len)
{
    FakeScm *scm = static_cast<FakeScm *>(ctx);
    ++scm->zeros;
    uint8_t *dst = DramAt(scm, pa, len);
    if (dst) {
        memset(dst, 0, len);
    }
}

void FakeScmClean(void *ctx, uint64_t pa, uint32_t) 
{
    FakeScm *scm = static_cast<FakeScm *>(ctx);
    ++scm->cleans;
    (void)DramAt(scm, pa, 0u);
}

/* --- synthetic firmware ------------------------------------------------------------------- */

struct PhdrSpec {
    uint32_t type;
    uint32_t flags;
    uint32_t offset;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
};

void Put32(uint8_t *p, uint32_t v)
{
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}

void Put16(uint8_t *p, uint16_t v)
{
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}

/* ELF32 little-endian, e_phoff = 52 (right after the header), 32-byte phdrs. */
uint32_t BuildElf32(uint8_t *buf, uint32_t buf_size, const PhdrSpec *phdrs, uint16_t phnum)
{
    if (buf_size < 52u) {
        return 0;
    }
    memset(buf, 0, buf_size);
    buf[0] = 0x7fu;
    buf[1] = 'E';
    buf[2] = 'L';
    buf[3] = 'F';
    buf[4] = 1u; /* ELFCLASS32 */
    buf[5] = 1u; /* little endian */
    buf[6] = 1u; /* EV_CURRENT */
    Put16(buf + 16, 2u);
    Put16(buf + 18, 40u); /* EM_ARM */
    Put32(buf + 20, 1u);
    Put32(buf + 28, 52u); /* e_phoff */
    Put16(buf + 40, 52u);
    Put16(buf + 42, 32u);
    Put16(buf + 44, phnum);
    for (uint16_t i = 0; i < phnum; ++i) {
        uint8_t *p = buf + 52u + uint32_t(i) * 32u;
        if (52u + uint32_t(i + 1) * 32u > buf_size) {
            return 0;
        }
        Put32(p + 0, phdrs[i].type);
        Put32(p + 4, phdrs[i].offset);
        Put32(p + 8, phdrs[i].paddr);
        Put32(p + 12, phdrs[i].paddr);
        Put32(p + 16, phdrs[i].filesz);
        Put32(p + 20, phdrs[i].memsz);
        Put32(p + 24, phdrs[i].flags);
        Put32(p + 28, 4u);
    }
    return 52u + uint32_t(phnum) * 32u;
}

constexpr uint32_t kHashLen = 0x20u;
constexpr uint32_t kSeg1Len = 0x100u;
constexpr uint32_t kSeg2Len = 0x80u;
constexpr uint32_t kEhdrLen = 52u + 4u * 32u; /* 4 phdrs */

static uint8_t g_mdt[0x400];
static uint8_t g_b01[0x100];
static uint8_t g_b02[0x80];
static uint8_t g_b03[0x20];
static uint8_t g_mbn[0x800];

void FillPattern(uint8_t *p, uint32_t len, uint8_t seed)
{
    for (uint32_t i = 0; i < len; ++i) {
        p[i] = uint8_t(seed + i);
    }
}

void BuildSplitFirmware(bool prelinked)
{
    const uint32_t base_paddr = prelinked ? uint32_t(kCarveoutPa + 0x1000u) : 0x4000u;
    PhdrSpec phdrs[4];
    memset(phdrs, 0, sizeof(phdrs));
    phdrs[0].type = 0u; /* PT_NULL: the header itself lives at file offset 0 */
    phdrs[1].type = 1u; /* PT_LOAD */
    phdrs[1].paddr = base_paddr;
    phdrs[1].filesz = kSeg1Len;
    phdrs[1].memsz = 0x200u; /* 0x100 of .bss tail */
    phdrs[2].type = 1u;
    phdrs[2].paddr = base_paddr + 0x400u;
    phdrs[2].filesz = kSeg2Len;
    phdrs[2].memsz = 0x100u;
    phdrs[3].type = 0u;                        /* not loaded */
    phdrs[3].flags = uint32_t(2u) << 24;       /* QCOM_MDT_TYPE_HASH */
    phdrs[3].filesz = kHashLen;
    phdrs[3].offset = 0u;                      /* split image: the whole .b03 is the hash */

    BuildElf32(g_mdt, sizeof(g_mdt), phdrs, 4u);
    FillPattern(g_b01, sizeof(g_b01), 0x10);
    FillPattern(g_b02, sizeof(g_b02), 0x40);
    FillPattern(g_b03, sizeof(g_b03), 0x80);
}

void BuildMbnFirmware()
{
    PhdrSpec phdrs[4];
    memset(phdrs, 0, sizeof(phdrs));
    const uint32_t data1 = 0x200u;
    const uint32_t data2 = 0x400u;
    const uint32_t hash = 0x600u;
    phdrs[0].type = 0u;
    phdrs[1].type = 1u;
    phdrs[1].offset = data1;
    phdrs[1].paddr = 0x00004000u;
    phdrs[1].filesz = kSeg1Len;
    phdrs[1].memsz = 0x180u;
    phdrs[2].type = 1u;
    phdrs[2].offset = data2;
    phdrs[2].paddr = 0x00006000u;
    phdrs[2].filesz = kSeg2Len;
    phdrs[2].memsz = 0x80u;
    phdrs[3].type = 0u;
    phdrs[3].flags = uint32_t(2u) << 24;
    phdrs[3].offset = hash;
    phdrs[3].filesz = kHashLen;

    BuildElf32(g_mbn, sizeof(g_mbn), phdrs, 4u);
    FillPattern(g_mbn + data1, kSeg1Len, 0x11);
    FillPattern(g_mbn + data2, kSeg2Len, 0x22);
    FillPattern(g_mbn + hash, kHashLen, 0x33);
}

Iris2Pas::ScmOps MakeScmOps(FakeScm *scm)
{
    Iris2Pas::ScmOps ops = {};
    ops.scm_call = &FakeScmCall;
    ops.copy_to_phys = &FakeScmCopy;
    ops.zero_phys = &FakeScmZero;
    ops.cache_clean = &FakeScmClean;
    ops.ctx = scm;
    return ops;
}

void TestPasSplitImage()
{
    FakeScm scm;
    scm.Reset();
    BuildSplitFirmware(false);

    const DaguVideoFwSegment segs[4] = {
        {"venus.mdt", g_mdt, sizeof(g_mdt), 0u},
        {"venus.b01", g_b01, sizeof(g_b01), 0u},
        {"venus.b02", g_b02, sizeof(g_b02), 0u},
        {"venus.b03", g_b03, sizeof(g_b03), 0u},
    };

    Iris2Pas::ScmOps ops = MakeScmOps(&scm);
    Iris2Pas pas;
    CHECK(pas.Init(&ops));
    pas.SetFirmwareTable(segs, 4u);
    CHECK(pas.HasFirmware());
    CHECK_EQ(4u, pas.SegmentCount(), "segment count");

    uint32_t loaded = 0;
    const int st = pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, &loaded);
    CHECK_EQ(Iris2Pas::kOk, st, "LoadAndBoot split");
    if (st != Iris2Pas::kOk) {
        printf("  status=%s\n", Iris2Pas::StatusName(st));
        return;
    }
    CHECK(pas.UsedSplitMdt());
    CHECK(pas.IsBooted());
    CHECK(!scm.oob);
    CHECK_EQ(0x300u, loaded, "loaded bytes (0x200 + 0x100 memsz)");
    CHECK_EQ(pas.LoadedBytes(), loaded, "LoadedBytes");

    /* Segment 1 at the carveout base, its .bss tail zeroed; segment 2 at +0x400. */
    CHECK_EQ(0x10u, g_dram[0], "segment 1 first byte");
    CHECK_EQ(uint8_t(0x10u + 0xFEu), g_dram[0xFE], "segment 1 last byte");
    CHECK_EQ(0u, g_dram[0x100], "segment 1 bss tail");
    CHECK_EQ(0u, g_dram[0x1FF], "segment 1 bss tail end");
    CHECK_EQ(0x40u, g_dram[0x400], "segment 2 first byte");
    CHECK_EQ(0u, g_dram[0x480], "segment 2 bss tail");

    /* SCM contract: init_image(9, meta_pa) -> mem_setup(9, carveout, span) -> auth(9). */
    CHECK_EQ(3u, scm.count, "SCM call count");
    if (scm.count != 3u) {
        return;
    }
    CHECK_EQ(Iris2Pas::kPasCmdInitImage, scm.calls[0].cmd, "PAS_INIT_IMAGE");
    CHECK_EQ(Iris2Pas::kArgInfoInitImage, scm.calls[0].arginfo, "init arginfo");
    CHECK_EQ(Iris2Pas::kScmServiceSip, scm.calls[0].svc, "SIP service");
    CHECK_EQ(9u, scm.calls[0].args[0], "PAS id 9");
    const uint64_t meta_pa = kCarveoutPa + kCarveoutSize - Iris2Pas::kMetaReserve;
    CHECK_EQ(meta_pa, scm.calls[0].args[1], "metadata PA in the carveout tail");

    CHECK_EQ(Iris2Pas::kPasCmdMemSetup, scm.calls[1].cmd, "PAS_MEM_SETUP");
    CHECK_EQ(9u, scm.calls[1].args[0], "mem_setup PAS id");
    CHECK_EQ(kCarveoutPa, scm.calls[1].args[1], "mem_setup base");
    CHECK_EQ(0x1000u, scm.calls[1].args[2], "mem_setup span (relative image, 4K aligned)");

    CHECK_EQ(Iris2Pas::kPasCmdAuthAndReset, scm.calls[2].cmd, "PAS_AUTH_AND_RESET");
    CHECK_EQ(9u, scm.calls[2].args[0], "auth PAS id");

    /* Metadata = ELF header + phdr table + hash segment, page padded and zero padded. */
    const uint8_t *meta = &g_dram[meta_pa - kCarveoutPa];
    CHECK_EQ(0, memcmp(meta, g_mdt, kEhdrLen), "metadata ELF header");
    CHECK_EQ(0, memcmp(meta + kEhdrLen, g_b03, kHashLen), "metadata hash segment");
    CHECK_EQ(0u, meta[kEhdrLen + kHashLen], "metadata zero padding");
    CHECK_EQ(0x1000u, pas.LastMetaBytes(), "metadata is page sized");
    CHECK_EQ(0x1000u, pas.LastImageSpan(), "image span (4K aligned)");

    /* Shutdown is PAS_SHUTDOWN(9). */
    CHECK_EQ(Iris2Pas::kOk, pas.Shutdown(), "Shutdown");
    CHECK(!pas.IsBooted());
    CHECK_EQ(4u, scm.count, "shutdown call");
    CHECK_EQ(Iris2Pas::kPasCmdShutdown, scm.calls[3].cmd, "PAS_SHUTDOWN");
    CHECK_EQ(9u, scm.calls[3].args[0], "shutdown PAS id");
    CHECK_EQ(Iris2Pas::kErrNotBooted, pas.Shutdown(), "Shutdown twice");
}

void TestPasSingleFileAndPrelinked()
{
    FakeScm scm;
    scm.Reset();
    BuildMbnFirmware();

    const DaguVideoFwSegment segs[1] = {{"venus.mbn", g_mbn, sizeof(g_mbn), 0u}};
    Iris2Pas::ScmOps ops = MakeScmOps(&scm);
    Iris2Pas pas;
    CHECK(pas.Init(&ops));
    pas.SetFirmwareTable(segs, 1u);

    uint32_t loaded = 0;
    CHECK_EQ(Iris2Pas::kOk, pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, &loaded), "LoadAndBoot mbn");
    CHECK(!pas.UsedSplitMdt());
    CHECK(!scm.oob);
    /* venus.mbn is the relocatable variant: it goes through PAS_MEM_SETUP too. */
    CHECK_EQ(3u, scm.count, "mbn: init + mem_setup + auth");
    CHECK_EQ(Iris2Pas::kPasCmdMemSetup, scm.calls[1].cmd, "mbn mem_setup");
    CHECK_EQ(0x3000u, scm.calls[1].args[2], "mbn image span (0x6080 - 0x4000, 4K aligned)");
    CHECK_EQ(0x200u, loaded, "mbn loaded bytes");

    /* Position-independent placement: paddr 0x4000 -> carveout base, 0x6000 -> +0x2000. */
    CHECK_EQ(0x11u, g_dram[0], "mbn segment 1 at region base");
    CHECK_EQ(0x22u, g_dram[0x2000], "mbn segment 2");
    CHECK_EQ(0u, g_dram[0x100], "mbn bss tail");
    CHECK_EQ(0u, g_dram[0x17F], "mbn bss tail end");

    const uint8_t *meta = &g_dram[(kCarveoutPa + kCarveoutSize - Iris2Pas::kMetaReserve) -
                                  kCarveoutPa];
    CHECK_EQ(0, memcmp(meta + kEhdrLen, g_mbn + 0x600, kHashLen), "mbn metadata hash");

    /* Pre-linked image: p_paddr already inside the carveout -> no PAS_MEM_SETUP. */
    scm.Reset();
    BuildSplitFirmware(true);
    const DaguVideoFwSegment pre[4] = {
        {"venus.mdt", g_mdt, sizeof(g_mdt), 0u},
        {"venus.b01", g_b01, sizeof(g_b01), 0u},
        {"venus.b02", g_b02, sizeof(g_b02), 0u},
        {"venus.b03", g_b03, sizeof(g_b03), 0u},
    };
    Iris2Pas pas2;
    CHECK(pas2.Init(&ops));
    pas2.SetFirmwareTable(pre, 4u);
    CHECK_EQ(Iris2Pas::kOk, pas2.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr),
             "LoadAndBoot pre-linked");
    CHECK_EQ(2u, scm.count, "pre-linked: init + auth only");
    CHECK_EQ(0x10u, g_dram[0x1000], "pre-linked segment at its own paddr");
    CHECK_EQ(0x40u, g_dram[0x1400], "pre-linked segment 2 at its own paddr");
}

void TestPasRejects()
{
    Iris2Pas pas;
    FakeScm scm;
    scm.Reset();
    Iris2Pas::ScmOps ops = MakeScmOps(&scm);
    CHECK(pas.Init(&ops));

    /* No firmware table at all. */
    CHECK(!pas.HasFirmware());
    CHECK_EQ(Iris2Pas::kErrNoFirmware, pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr),
             "no firmware");

    /* Bad carveout. */
    CHECK_EQ(Iris2Pas::kErrArgument, pas.LoadAndBoot(0u, kCarveoutSize, nullptr), "null carveout");
    CHECK_EQ(Iris2Pas::kErrArgument, pas.LoadAndBoot(kCarveoutPa, 0x1000u, nullptr),
             "carveout too small");

    /* A segment larger than the carveout must be refused *before* any SCM call. */
    BuildSplitFirmware(false);
    {
        PhdrSpec phdrs[4];
        memset(phdrs, 0, sizeof(phdrs));
        phdrs[1].type = 1u;
        phdrs[1].paddr = 0x4000u;
        phdrs[1].filesz = kSeg1Len;
        phdrs[1].memsz = 0x600000u; /* 6 MiB > 5 MiB - metadata reserve */
        phdrs[3].type = 0u;
        phdrs[3].flags = uint32_t(2u) << 24;
        phdrs[3].filesz = kHashLen;
        static uint8_t bad[0x400];
        BuildElf32(bad, sizeof(bad), phdrs, 4u);
        const DaguVideoFwSegment segs[2] = {
            {"venus.mdt", bad, sizeof(bad), 0u},
            {"venus.b01", g_b01, sizeof(g_b01), 0u},
        };
        pas.SetFirmwareTable(segs, 2u);
        CHECK_EQ(Iris2Pas::kErrOutOfRange, pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr),
                 "out-of-range ELF");
        CHECK_EQ(0u, scm.count, "no SCM call for an out-of-range image");
        CHECK(!scm.oob);
    }

    /* Missing segment file. */
    {
        BuildSplitFirmware(false);
        const DaguVideoFwSegment segs[2] = {
            {"venus.mdt", g_mdt, sizeof(g_mdt), 0u},
            {"venus.b01", g_b01, sizeof(g_b01), 0u},
        };
        pas.SetFirmwareTable(segs, 2u);
        scm.Reset();
        const int st = pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr);
        CHECK_EQ(Iris2Pas::kErrSegmentMissing, st, "missing .b02/.b03");
        CHECK_EQ(0u, scm.count, "no SCM call when a segment is missing");
    }

    /* Truncated / non-ELF header. */
    {
        static uint8_t junk[0x400];
        memset(junk, 0x5A, sizeof(junk));
        const DaguVideoFwSegment segs[1] = {{"venus.mbn", junk, sizeof(junk), 0u}};
        pas.SetFirmwareTable(segs, 1u);
        CHECK_EQ(Iris2Pas::kErrBadElf, pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr),
                 "non-ELF");
    }

    /* SCM refusal propagates. */
    {
        BuildSplitFirmware(false);
        const DaguVideoFwSegment segs[4] = {
            {"venus.mdt", g_mdt, sizeof(g_mdt), 0u},
            {"venus.b01", g_b01, sizeof(g_b01), 0u},
            {"venus.b02", g_b02, sizeof(g_b02), 0u},
            {"venus.b03", g_b03, sizeof(g_b03), 0u},
        };
        pas.SetFirmwareTable(segs, 4u);
        scm.Reset();
        scm.fail = true;
        CHECK_EQ(Iris2Pas::kErrScmInitImage, pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr),
                 "SCM failure surfaces");
        CHECK(!pas.IsBooted());
    }
}

/* ============================================================================================
 * 3. apps_smmu
 * ========================================================================================== */

constexpr uint32_t kSmmuBase = 0x80000u;   /* 128 pages * 4096 from IDR1.NUMPAGENDXB = 6 */
constexpr uint64_t kFakePagePaBase = 0x20000000ull;

struct FakeSmmu {
    /* 1 root + 1 L2 + 9 L3 is what the v137 16 MiB scatter mapping needs; 40 leaves headroom for
     * the reuse test without a reallocation dance. */
    static constexpr uint32_t kMaxPages = 40;

    uint8_t regs[Iris2Smmu::kSmmuSize];
    uint8_t page_mem[kMaxPages][4096];
    uint64_t page_pa[kMaxPages];
    bool page_used[kMaxPages];
    uint32_t allocated;
    uint32_t freed;
    uint32_t cleans;
    bool tlb_active;
    bool oob;
    /* v131 diagnostics: global (GR0) invalidates and syncs are counted separately from the
     * per-bank ones, because the walk cache is only dropped by the global form. */
    UINT32 gr0_tlbi;
    UINT32 gr0_sync;
    UINT32 cb_tlbi;

    void Reset()
    {
        memset(regs, 0, sizeof(regs));
        memset(page_mem, 0, sizeof(page_mem));
        for (uint32_t i = 0; i < kMaxPages; ++i) {
            page_pa[i] = kFakePagePaBase + uint64_t(i) * 0x1000u;
            page_used[i] = false;
        }
        allocated = 0;
        freed = 0;
        cleans = 0;
        tlb_active = false;
        oob = false;
        gr0_tlbi = 0;
        gr0_sync = 0;
        cb_tlbi = 0;

        /* Board geometry: 96 SMRs, 74 context banks, 128 pages, 4 KiB tables, S1 only. */
        Put32(&regs[Iris2Smmu::kRegIdr0], 0x40000000u | 96u);
        Put32(&regs[Iris2Smmu::kRegIdr1], (6u << 28) | 74u);
        Put32(&regs[Iris2Smmu::kRegIdr2], 0x00001111u);
    }

    void InitHandoffShape()
    {
        /* XBL leaves every unowned bank in the bypass shape: CBAR = 0x00010000, SCTLR = 0xE0.
         * Refusing that shape is what made the WiFi planner fail with 74 banks scanned. */
        for (uint32_t bank = 0; bank < 74u; ++bank) {
            Put32(&regs[Iris2Smmu::kRegCbarBase + 4u * bank], 0x00010000u);
            Put32(&regs[Iris2Smmu::kCbSctlr + kSmmuBase + bank * 0x1000u], 0xE0u);
        }
    }
};

uint32_t SmmuRead32(void *ctx, uint64_t off)
{
    FakeSmmu *f = static_cast<FakeSmmu *>(ctx);
    if (off + 4u > Iris2Smmu::kSmmuSize) {
        f->oob = true;
        return 0u;
    }
    if (off >= kSmmuBase) {
        const uint64_t rel = (off - kSmmuBase) % 0x1000u;
        if (rel == Iris2Smmu::kCbTlbStatus) {
            return f->tlb_active ? 1u : 0u;
        }
    }
    uint32_t v = 0;
    memcpy(&v, &f->regs[off], 4u);
    return v;
}

void SmmuWrite32(void *ctx, uint64_t off, uint32_t val)
{
    FakeSmmu *f = static_cast<FakeSmmu *>(ctx);
    if (off + 4u > Iris2Smmu::kSmmuSize) {
        f->oob = true;
        return;
    }
    if (off == Iris2Smmu::kRegGr0TlbiAllNsnh) {
        ++f->gr0_tlbi;
    } else if (off == Iris2Smmu::kRegGr0TlbGSync) {
        ++f->gr0_sync;
    }
    if (off >= kSmmuBase) {
        const uint64_t rel = (off - kSmmuBase) % 0x1000u;
        if (rel == Iris2Smmu::kCbFsr) {
            /* CB_FSR is write-1-to-clear: the bits written as 1 are the ones that go away. */
            uint32_t old = 0;
            memcpy(&old, &f->regs[off], 4u);
            val = old & ~val;
        }
        if (rel == Iris2Smmu::kCbS1TlbiAll) {
            f->tlb_active = true;
            ++f->cb_tlbi;
        } else if (rel == Iris2Smmu::kCbTlbSync) {
            f->tlb_active = false;
        }
    }
    memcpy(&f->regs[off], &val, 4u);
}

uint64_t SmmuRead64(void *ctx, uint64_t off)
{
    const uint64_t hi = SmmuRead32(ctx, off + 4u);
    const uint64_t lo = SmmuRead32(ctx, off);
    return (hi << 32) | lo;
}

void SmmuWrite64(void *ctx, uint64_t off, uint64_t val)
{
    SmmuWrite32(ctx, off + 4u, uint32_t(val >> 32));
    SmmuWrite32(ctx, off, uint32_t(val));
}

void *SmmuAllocPage(void *ctx, uint64_t *out_pa)
{
    FakeSmmu *f = static_cast<FakeSmmu *>(ctx);
    for (uint32_t i = 0; i < FakeSmmu::kMaxPages; ++i) {
        if (!f->page_used[i]) {
            f->page_used[i] = true;
            memset(f->page_mem[i], 0, 4096u);
            ++f->allocated;
            *out_pa = f->page_pa[i];
            return f->page_mem[i];
        }
    }
    return nullptr;
}

void SmmuFreePage(void *ctx, void *va, uint64_t pa)
{
    FakeSmmu *f = static_cast<FakeSmmu *>(ctx);
    for (uint32_t i = 0; i < FakeSmmu::kMaxPages; ++i) {
        if (f->page_used[i] && f->page_pa[i] == pa &&
            reinterpret_cast<void *>(f->page_mem[i]) == va) {
            f->page_used[i] = false;
            ++f->freed;
            return;
        }
    }
    f->oob = true; /* freeing something we never handed out */
}

void SmmuCacheClean(void *ctx, void *, uint32_t)
{
    ++static_cast<FakeSmmu *>(ctx)->cleans;
}

Iris2Smmu::SmmuOps MakeSmmuOps()
{
    Iris2Smmu::SmmuOps ops = {};
    ops.read32 = &SmmuRead32;
    ops.write32 = &SmmuWrite32;
    ops.read64 = &SmmuRead64;
    ops.write64 = &SmmuWrite64;
    ops.alloc_page = &SmmuAllocPage;
    ops.free_page = &SmmuFreePage;
    ops.cache_clean = &SmmuCacheClean;
    return ops;
}

/* Translate a physical address in the fake page pool to host memory (the test's own PA map). */
uint8_t *SmmuVaForPa(FakeSmmu *f, uint64_t pa)
{
    for (uint32_t i = 0; i < FakeSmmu::kMaxPages; ++i) {
        if (f->page_used[i] && pa >= f->page_pa[i] && pa < f->page_pa[i] + 0x1000u) {
            return &f->page_mem[i][pa - f->page_pa[i]];
        }
    }
    return nullptr;
}

uint64_t SmmuTableEntry(FakeSmmu *f, uint64_t pa)
{
    uint8_t *p = SmmuVaForPa(f, pa);
    if (!p) {
        return 0u;
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i) {
        v |= uint64_t(p[i]) << (8u * i);
    }
    return v;
}

struct PageWalk {
    bool valid;
    uint64_t l1;
    uint64_t l2;
    uint64_t l3;
};

/* Walk the three levels the way the SMMU would, from the root PA and the 32-bit IOVA. */
PageWalk WalkIova(FakeSmmu *f, uint64_t root_pa, uint32_t iova)
{
    PageWalk w = {};
    const uint64_t l1 = SmmuTableEntry(f, root_pa + uint64_t(iova >> 30) * 8u);
    w.l1 = l1;
    if ((l1 & 0x3u) != 0x3u) {
        return w;
    }
    const uint32_t l2i = (iova >> 21) & 0x1FFu;
    const uint64_t l2 = SmmuTableEntry(f, (l1 & Iris2Smmu::kPageMask) + uint64_t(l2i) * 8u);
    w.l2 = l2;
    if ((l2 & 0x3u) != 0x3u) {
        return w;
    }
    const uint32_t l3i = (iova >> 12) & 0x1FFu;
    const uint64_t l3 = SmmuTableEntry(f, (l2 & Iris2Smmu::kPageMask) + uint64_t(l3i) * 8u);
    w.l3 = l3;
    w.valid = (l3 & 0x3u) == 0x3u;
    return w;
}

/* An SMR/S2CR pair owned by somebody else, plus three banks in three different "busy" states
 * and the reserved top bank: exactly the state the takeover has to survive. */
void PopulateForeignState(FakeSmmu *f)
{
    f->Reset();
    f->InitHandoffShape();

    /* SMR 0 -> display stream 0x0820 on bank 40 (valid, mask 0). */
    Put32(&f->regs[Iris2Smmu::kRegSmrBase], Iris2Smmu::kSmrValid | 0x0820u);
    Put32(&f->regs[Iris2Smmu::kRegS2crBase],
          (Iris2Smmu::kS2crTypeTranslate << Iris2Smmu::kS2crTypeShift) | 40u);
    Put32(&f->regs[Iris2Smmu::kCbSctlr + kSmmuBase + 40u * 0x1000u], Iris2Smmu::kSctlrTranslate);

    /* Bank 41: a stage-1 table installed but translation off. */
    SmmuWrite64(f, Iris2Smmu::kCbTtbr0 + kSmmuBase + 41u * 0x1000u, 0x0000000123450000ull);

    /* Bank 42: CBAR says a stage-2 owner took it. */
    Put32(&f->regs[Iris2Smmu::kRegCbarBase + 42u * 4u], uint32_t(3u) << 16);

    /* Bank 73 (NUMCB-1) is the shared bypass bank: clean registers, still never ours. */
    Put32(&f->regs[Iris2Smmu::kRegCbarBase + 73u * 4u], Iris2Smmu::kCbarBypass);
    Put32(&f->regs[Iris2Smmu::kCbSctlr + kSmmuBase + 73u * 0x1000u], 0u);
}

static FakeSmmu g_smmu;

void TestSmmuTakeoverTranslate()
{
    PopulateForeignState(&g_smmu);
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    Iris2Smmu smmu;
    CHECK(smmu.Init(false, &ops));
    CHECK(smmu.IsReady());
    CHECK_EQ(0, smmu.LastInitError(), "Init error");
    CHECK(!g_smmu.oob);

    CHECK_EQ(96u, smmu.NumSmr(), "SMR count");
    CHECK_EQ(74u, smmu.NumCb(), "CB count");
    CHECK_EQ(0x80000u, smmu.CbBaseOffset(), "CB array base");
    CHECK_EQ(1, smmu.SmrIndex(), "first free SMR (slot 0 is the display's)");
    CHECK_EQ(72, smmu.ContextBankIndex(), "highest takeable bank (73 reserved, 40-42 busy)");
    CHECK(!smmu.IsBypass());

    /* The stream was installed S2CR-first, SMR-last, with TYPE=TRANSLATE. */
    const uint32_t s2cr = SmmuRead32(&g_smmu, Iris2Smmu::kRegS2crBase + 4u);
    CHECK_EQ((Iris2Smmu::kS2crTypeTranslate << Iris2Smmu::kS2crTypeShift) |
                 (Iris2Smmu::kS2crShcfgNsh << Iris2Smmu::kS2crShcfgShift) | 72u,
             s2cr, "S2CR for bank 72");
    const uint32_t smr = SmmuRead32(&g_smmu, Iris2Smmu::kRegSmrBase + 4u);
    CHECK_EQ(Iris2Smmu::kSmrValid | (Iris2Smmu::kSidMask << Iris2Smmu::kSmrMaskShift) |
                 Iris2Smmu::kSidVenusNs,
             smr, "SMR for venus_ns");
    CHECK_EQ(Iris2Smmu::kSidMask, (smr >> 16) & Iris2Smmu::kSmrSidMask, "SMR mask field");

    /* The other streams' assets are untouched. */
    CHECK_EQ(Iris2Smmu::kSmrValid | 0x0820u,
             SmmuRead32(&g_smmu, Iris2Smmu::kRegSmrBase), "display SMR intact");
    CHECK_EQ(40u, SmmuRead32(&g_smmu, Iris2Smmu::kRegS2crBase) & 0xFFu, "display CBNDX intact");
    CHECK_EQ(Iris2Smmu::kCbarBypass,
             SmmuRead32(&g_smmu, Iris2Smmu::kRegCbarBase + 73u * 4u), "bypass bank CBAR intact");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, Iris2Smmu::kCbSctlr + kSmmuBase + 73u * 0x1000u),
             "bypass bank SCTLR intact");

    /* The board's proven CB image. */
    const uint64_t cb = kSmmuBase + 72u * 0x1000u;
    CHECK_EQ(Iris2Smmu::kCbarTranslate, SmmuRead32(&g_smmu, Iris2Smmu::kRegCbarBase + 72u * 4u),
             "CBAR");
    CHECK_EQ(Iris2Smmu::kCba2rVa64, SmmuRead32(&g_smmu, Iris2Smmu::kRegCba2rBase + 72u * 4u),
             "CBA2R");
    CHECK_EQ(Iris2Smmu::kTtbcr2Value, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbTtbcr2), "TTBCR2");
    CHECK_EQ(Iris2Smmu::kTtbcrT0sz32, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbTtbcr), "TTBCR");
    CHECK_EQ(Iris2Smmu::kMair0Value, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbMair0), "MAIR0");
    CHECK_EQ(Iris2Smmu::kSctlrTranslate, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbSctlr), "SCTLR");
    CHECK_EQ(smmu.RootPa(), SmmuRead64(&g_smmu, cb + Iris2Smmu::kCbTtbr0), "TTBR0 = root");
    CHECK(smmu.RootPa() != 0u);

    /* A PA above 4 GiB maps into the 32-bit IOVA window, page table level by level. */
    const uint64_t pa = 0x0000000123456000ull; /* 4.5 GiB + offset */
    uint32_t iova = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.Map(pa, 0x2000u, &iova), "Map 2 pages above 4 GiB");
    CHECK_EQ(Iris2Smmu::kIovaBase, iova, "first IOVA is the window base");

    PageWalk w = WalkIova(&g_smmu, smmu.RootPa(), iova);
    CHECK(w.valid);
    CHECK_EQ(0x3u, w.l1 & 0x3u, "L1 table descriptor");
    CHECK_EQ(0x3u, w.l2 & 0x3u, "L2 table descriptor");
    /* v131: the leaf must be the *unprivileged* encoding 0xE43, not 0xE03. A privileged-only leaf
     * made the VCODEC DMA engine take a permission fault on first touch
     * (live: cb_fsr=0x80000408 FSR_PF, fsynr0=0x004e0003 PNU=0, cb_far=0x260ed000). */
    CHECK_EQ(0xE43ull, Iris2Smmu::kLeafUnpriv, "leaf image is 0xE43");
    CHECK_EQ(Iris2Smmu::kLeafUnpriv | pa, w.l3, "leaf 0 = attrs | PA");
    CHECK_EQ(0x1ull, (w.l3 >> 6) & 0x1ull, "leaf 0 AP[1] = unprivileged RW");
    CHECK_EQ(0x0ull, (w.l3 >> 7) & 0x1ull, "leaf 0 AP[2] = read-write");
    const PageWalk w2 = WalkIova(&g_smmu, smmu.RootPa(), iova + 0x1000u);
    CHECK(w2.valid);
    CHECK_EQ(Iris2Smmu::kLeafUnpriv | (pa + 0x1000u), w2.l3, "leaf 1 = attrs | PA+4K");
    CHECK((w2.l3 & Iris2Smmu::kLeafApUnpriv) != 0u);

    /* A second, non-contiguous PA gets the next IOVA, still 32-bit. */
    uint32_t iova2 = 0;
    const uint64_t pa2 = 0x0000000200000000ull; /* 8 GiB */
    CHECK_EQ(Iris2Smmu::kOk, smmu.Map(pa2, 0x1000u, &iova2), "Map at 8 GiB");
    CHECK_EQ(Iris2Smmu::kIovaBase + 0x2000u, iova2, "second IOVA follows the first");
    const PageWalk w3 = WalkIova(&g_smmu, smmu.RootPa(), iova2);
    CHECK(w3.valid);
    CHECK_EQ(Iris2Smmu::kLeafUnpriv | pa2, w3.l3, "second leaf");
    CHECK((w3.l3 & Iris2Smmu::kLeafApUnpriv) != 0u);
    CHECK_EQ(2u, smmu.LiveMappings(), "two live mappings");

    /* Unaligned and zero-sized requests are refused. */
    uint32_t dummy = 0;
    CHECK_EQ(Iris2Smmu::kErrUnaligned, smmu.Map(pa + 1u, 0x1000u, &dummy), "unaligned PA");
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.Map(pa, 0u, &dummy), "zero size");
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.Map(pa, 0x1000u, nullptr), "no out pointer");

    /* Unmap clears the leaves and the record. */
    CHECK_EQ(Iris2Smmu::kOk, smmu.Unmap(iova, 0x2000u), "Unmap");
    CHECK_EQ(0u, WalkIova(&g_smmu, smmu.RootPa(), iova).l3, "leaf 0 cleared");
    CHECK_EQ(0u, WalkIova(&g_smmu, smmu.RootPa(), iova + 0x1000u).l3, "leaf 1 cleared");
    CHECK_EQ(1u, smmu.LiveMappings(), "one mapping left");
    CHECK_EQ(Iris2Smmu::kErrNoMapping, smmu.Unmap(iova, 0x2000u), "double Unmap");
    CHECK_EQ(0x3u, WalkIova(&g_smmu, smmu.RootPa(), iova2).l3 & 0x3u,
             "other mapping untouched");

    /* Teardown restores every register this instance wrote, in reverse, and frees the tables. */
    const uint32_t allocated = g_smmu.allocated;
    smmu.Teardown();
    CHECK(!g_smmu.oob);
    CHECK(!smmu.IsReady());
    CHECK_EQ(allocated, g_smmu.freed, "every page table returned");
    /* The bank handed over in the XBL bypass shape: CBAR 0x00010000, SCTLR 0xE0. */
    CHECK_EQ(Iris2Smmu::kCbarBypass, SmmuRead32(&g_smmu, Iris2Smmu::kRegCbarBase + 72u * 4u),
             "CBAR restored");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, Iris2Smmu::kRegCba2rBase + 72u * 4u), "CBA2R restored");
    CHECK_EQ(0xE0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbSctlr) & 0xFFu, "SCTLR restored");
    CHECK_EQ(0u, SmmuRead64(&g_smmu, cb + Iris2Smmu::kCbTtbr0), "TTBR0 restored");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbTtbcr2), "TTBCR2 restored");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, Iris2Smmu::kRegS2crBase + 4u), "S2CR restored");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, Iris2Smmu::kRegSmrBase + 4u), "SMR restored");
    CHECK_EQ(Iris2Smmu::kCbarBypass,
             SmmuRead32(&g_smmu, Iris2Smmu::kRegCbarBase + 73u * 4u), "bypass bank unchanged");
    CHECK(smmu.TeardownComplete());
}

void TestSmmuBypassMode()
{
    PopulateForeignState(&g_smmu);
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    Iris2Smmu smmu;
    CHECK(smmu.Init(true, &ops));
    CHECK(smmu.IsBypass());
    CHECK_EQ(72, smmu.ContextBankIndex(), "same bank choice in bypass mode");
    CHECK_EQ(0u, smmu.RootPa(), "no page table in bypass mode");

    const uint64_t cb = kSmmuBase + 72u * 0x1000u;
    CHECK_EQ(Iris2Smmu::kCbarBypass, SmmuRead32(&g_smmu, Iris2Smmu::kRegCbarBase + 72u * 4u),
             "bypass CBAR");
    CHECK_EQ(Iris2Smmu::kSctlrBypass, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbSctlr),
             "bypass SCTLR (M clear)");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbSctlr) & Iris2Smmu::kSctlrM,
             "translation off");

    /* Identity mapping below 4 GiB, refusal above it. */
    uint32_t iova = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.Map(0x0000000080000000ull, 0x2000u, &iova), "bypass map");
    CHECK_EQ(0x80000000u, iova, "identity IOVA");
    CHECK_EQ(Iris2Smmu::kErrAbove4G, smmu.Map(0x0000000100000000ull, 0x1000u, &iova),
             "bypass above 4 GiB");
    CHECK_EQ(Iris2Smmu::kErrAbove4G, smmu.Map(0x00000000FFFFF000ull, 0x2000u, &iova),
             "bypass straddling 4 GiB");
    CHECK_EQ(Iris2Smmu::kOk, smmu.Unmap(0x80000000u, 0x2000u), "bypass unmap");
    CHECK_EQ(0u, smmu.LiveMappings(), "no live mapping");

    smmu.Teardown();
    CHECK_EQ(Iris2Smmu::kCbarBypass, SmmuRead32(&g_smmu, Iris2Smmu::kRegCbarBase + 72u * 4u),
             "CBAR restored");
    CHECK_EQ(0xE0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbSctlr) & 0xFFu, "handoff SCTLR back");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, Iris2Smmu::kRegSmrBase + 4u), "SMR restored");
    CHECK_EQ(0u, g_smmu.allocated, "no page allocated in bypass mode");
}

void TestSmmuRefusals()
{
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    /* Our stream is already mapped. */
    PopulateForeignState(&g_smmu);
    Put32(&g_smmu.regs[Iris2Smmu::kRegSmrBase], Iris2Smmu::kSmrValid |
              (Iris2Smmu::kSidMask << Iris2Smmu::kSmrMaskShift) | Iris2Smmu::kSidVenusNs);
    {
        Iris2Smmu smmu;
        CHECK(!smmu.Init(false, &ops));
        CHECK_EQ(Iris2Smmu::kErrStreamInUse, smmu.LastInitError(), "stream in use");
    }

    /* Every SMR taken by foreign streams. */
    PopulateForeignState(&g_smmu);
    for (uint32_t i = 0; i < 96u; ++i) {
        Put32(&g_smmu.regs[Iris2Smmu::kRegSmrBase + 4u * i],
              Iris2Smmu::kSmrValid | (0x1000u + i));
    }
    {
        Iris2Smmu smmu;
        CHECK(!smmu.Init(false, &ops));
        CHECK_EQ(Iris2Smmu::kErrNoSmr, smmu.LastInitError(), "no free SMR");
    }

    /* Every bank referenced, including bank 0: a *bare* 0x0 S2CR is deliberately not read as
     * "routing to bank 0" (that is the value ~80 unwritten slots read on this block, and it is
     * what makes the takeover possible at all), so the entry that pins bank 0 carries SHCFG. */
    PopulateForeignState(&g_smmu);
    for (uint32_t i = 0; i < 96u; ++i) {
        Put32(&g_smmu.regs[Iris2Smmu::kRegS2crBase + 4u * i],
              (Iris2Smmu::kS2crTypeTranslate << Iris2Smmu::kS2crTypeShift) |
                  (Iris2Smmu::kS2crShcfgNsh << Iris2Smmu::kS2crShcfgShift) | (i % 74u));
    }
    {
        Iris2Smmu smmu;
        CHECK(!smmu.Init(false, &ops));
        CHECK_EQ(Iris2Smmu::kErrNoBank, smmu.LastInitError(), "no free bank");
    }

    /* Unusable geometry (no stage-1 support). */
    PopulateForeignState(&g_smmu);
    Put32(&g_smmu.regs[Iris2Smmu::kRegIdr0], 96u); /* S1TS clear */
    {
        Iris2Smmu smmu;
        CHECK(!smmu.Init(false, &ops));
        CHECK_EQ(Iris2Smmu::kErrGeometry, smmu.LastInitError(), "S1 unsupported");
    }

    /* Host builds without an injected ops table must fail closed, never touch MMIO. */
    {
        Iris2Smmu smmu;
        CHECK(!smmu.Init(false, nullptr));
    }
}

/* ============================================================================================
 * 3b. v131 fault path: PoC clean of fresh tables, CB_ACTLR, W1C CB_FSR, walk-cache invalidate
 * ========================================================================================== */

void TestSmmuFaultPath()
{
    PopulateForeignState(&g_smmu);
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    /* Same bank choice as the takeover test: 73 is the reserved bypass bank, 40-42 are busy. */
    const uint64_t cb = kSmmuBase + 72u * 0x1000u;

    /* A CB_FSR left set by the previous owner. It is write-1-to-clear, so Init() must write those
     * bits back or the first real fault cannot be told apart from this stale one. */
    Put32(&g_smmu.regs[cb + Iris2Smmu::kCbFsr], 0x00000041u);
    g_smmu.cleans = 0;
    g_smmu.gr0_tlbi = 0;
    g_smmu.gr0_sync = 0;
    g_smmu.cb_tlbi = 0;

    Iris2Smmu smmu;
    CHECK(smmu.Init(false, &ops));
    CHECK(!g_smmu.oob);

    /* AllocTable: the freshly zeroed root page is cleaned to PoC *before* its PA is written into
     * TTBR0. Init() allocates exactly that one page, so exactly one clean is expected here. */
    CHECK_EQ(1u, g_smmu.cleans, "AllocTable cache_clean on the root page");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbFsr), "stale CB_FSR cleared (W1C)");
    CHECK_EQ(0x103u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbActlr), "CB_ACTLR = qcom,actlr 0x103");
    CHECK_EQ(Iris2Smmu::kSctlrTranslate, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbSctlr), "SCTLR");

    /* Init(): the per-bank invalidate takes the no-operand form, and the *global* one runs too --
     * a per-bank S1_TLBIALL never drops the QSMMU-v500 walk cache. */
    CHECK_EQ(0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbS1TlbiAll), "CB TLBIALL operand = 0");
    CHECK(g_smmu.cb_tlbi >= 1u);
    CHECK_EQ(0xFFFFFFFFu, SmmuRead32(&g_smmu, Iris2Smmu::kRegGr0TlbiAllNsnh),
             "GR0 TLBIALLNSNH = all");
    CHECK_EQ(1u, g_smmu.gr0_tlbi, "one global invalidate on Init");
    CHECK_EQ(1u, g_smmu.gr0_sync, "one global sTLBGSYNC on Init");

    /* Map(): the new L2/L3 only becomes visible once the walk cache is dropped as well. */
    uint32_t iova = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.Map(0x0000000123456000ull, 0x2000u, &iova), "Map 2 pages");
    CHECK_EQ(2u, g_smmu.gr0_tlbi, "global invalidate on Map");
    CHECK_EQ(2u, g_smmu.gr0_sync, "global sTLBGSYNC on Map");
    CHECK(g_smmu.cleans > 1u); /* L2/L3 allocations and every descriptor write are cleaned */

    /* Seed every fault register with a distinguishable value, then read the snapshot back. */
    const uint32_t smr_i = uint32_t(smmu.SmrIndex());
    Put32(&g_smmu.regs[cb + Iris2Smmu::kCbFsr], 0x00000025u);
    Put32(&g_smmu.regs[cb + Iris2Smmu::kCbFar], 0x23450000u);     /* FAR[31:0] */
    Put32(&g_smmu.regs[cb + Iris2Smmu::kCbFar + 4u], 0x00000001u); /* FAR[63:32] */
    Put32(&g_smmu.regs[cb + Iris2Smmu::kCbFsynr0], 0x77000000u);
    Put32(&g_smmu.regs[Iris2Smmu::kRegGr0Gfsr], 0x80000002u);
    Put32(&g_smmu.regs[Iris2Smmu::kRegGr0Gfsynr0], 0x00002100u);
    Put32(&g_smmu.regs[Iris2Smmu::kRegGr0Gfsynr1], 0x00080000u);
    Put32(&g_smmu.regs[Iris2Smmu::kRegGr0Gfsynr2], 0x00000003u);

    Iris2Smmu::FaultDiag diag;
    CHECK(smmu.ReadFaultDiag(&diag));
    CHECK_EQ(0x25u, diag.cb_fsr, "diag.cb_fsr");
    CHECK_EQ(0x0000000123450000ull, diag.cb_far, "diag.cb_far");
    CHECK_EQ(0x77000000u, diag.cb_fsynr0, "diag.cb_fsynr0");
    CHECK_EQ(Iris2Smmu::kSctlrTranslate, diag.cb_sctlr, "diag.cb_sctlr");
    CHECK_EQ(0x103u, diag.cb_actlr, "diag.cb_actlr");
    CHECK_EQ(0x80000002u, diag.gr0_gfsr, "diag.gr0_gfsr");
    CHECK_EQ(0x00002100u, diag.gr0_gfsynr0, "diag.gr0_gfsynr0");
    CHECK_EQ(0x00080000u, diag.gr0_gfsynr1, "diag.gr0_gfsynr1");
    CHECK_EQ(0x00000003u, diag.gr0_gfsynr2, "diag.gr0_gfsynr2");
    CHECK_EQ(SmmuRead32(&g_smmu, Iris2Smmu::kRegSmrBase + 4u * smr_i), diag.smr_val,
             "diag.smr_val is SMR[smr]");
    CHECK_EQ(SmmuRead32(&g_smmu, Iris2Smmu::kRegS2crBase + 4u * smr_i), diag.s2cr_val,
             "diag.s2cr_val is S2CR[smr]");
    CHECK_EQ(Iris2Smmu::kSmrValid | (Iris2Smmu::kSidMask << Iris2Smmu::kSmrMaskShift) |
                 Iris2Smmu::kSidVenusNs,
             diag.smr_val, "diag SMR is venus_ns");
    CHECK_EQ((Iris2Smmu::kS2crTypeTranslate << Iris2Smmu::kS2crTypeShift) |
                 (Iris2Smmu::kS2crShcfgNsh << Iris2Smmu::kS2crShcfgShift) | 72u,
             diag.s2cr_val, "diag S2CR routes to bank 72");
    CHECK(!smmu.ReadFaultDiag(nullptr));

    /* Teardown: global invalidate as well, CB_ACTLR restored from the journal, and the snapshot
     * refuses (and zeroes) once the instance is down. */
    smmu.Teardown();
    CHECK(!g_smmu.oob);
    CHECK_EQ(3u, g_smmu.gr0_tlbi, "global invalidate on Teardown");
    CHECK_EQ(3u, g_smmu.gr0_sync, "global sTLBGSYNC on Teardown");
    CHECK_EQ(0u, SmmuRead32(&g_smmu, cb + Iris2Smmu::kCbActlr), "CB_ACTLR restored on Teardown");

    Iris2Smmu::FaultDiag zeroed;
    zeroed.cb_fsr = 0xDEADBEEFu;
    CHECK(!smmu.ReadFaultDiag(&zeroed));
    CHECK_EQ(0u, zeroed.cb_fsr, "out zeroed when not initialised");

    /* A never-initialised instance refuses too, without touching MMIO. */
    Iris2Smmu fresh;
    Iris2Smmu::FaultDiag none;
    CHECK(!fresh.ReadFaultDiag(&none));
    CHECK_EQ(0u, none.cb_far, "fresh out zeroed");
}

/* ============================================================================================
 * 3c. v137 scatter-gather: fragmented 4 KiB pages behind one contiguous IOVA slice
 *
 * The XNU problem this fixes: 1080p H.264 needs ~150 MiB of DMA memory (SCRATCH 12 MiB,
 * SCRATCH_1 9 MiB, 4.5 MiB OPB x N, 3.1 MiB DPB x N) and 4K ~500 MiB. A physically contiguous
 * allocation of that size fragments and fails, while the Venus firmware only ever dereferences
 * the 32-bit IOVA. So the IOVA must stay contiguous and the pages behind it may be arbitrary.
 * ========================================================================================== */

constexpr uint32_t kScatterPages = 4000u;                     /* 16 MiB, 8 L3 tables wide */
constexpr uint32_t kScatterBytes = kScatterPages * 0x1000u;

/* 4,000 fragmented pages above 4 GiB: stride 0x5000 with a per-index 0..7 page jitter, so a
 * mapping that assumed pa = base + i * 4 KiB (or that the list was a contiguous run) fails on
 * nearly every page. Zero-initialised .bss: no constructor, so the `nm` gate stays clean. */
static UINT64 g_scatter_pa[kScatterPages];

void FillScatterPas()
{
    for (uint32_t i = 0; i < kScatterPages; ++i) {
        g_scatter_pa[i] = 0x0000000140000000ull + uint64_t(i) * 0x5000ull +
                          uint64_t(i % 8u) * 0x1000ull;
    }
}

void TestSmmuScatterMap()
{
    FillScatterPas();

    /* The capacity headroom 1080p/4K needs: 512 x 2 MiB = 1 GiB of coverable IOVA. */
    CHECK_EQ(512u, Iris2Smmu::kMaxL3, "kMaxL3 = 512 (1 GiB coverable)");
    CHECK_EQ(256u, Iris2Smmu::kMaxMappings, "kMaxMappings = 256");
    CHECK_EQ(4u, Iris2Smmu::kMaxL2, "kMaxL2 still covers the whole window");

    PopulateForeignState(&g_smmu);
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    Iris2Smmu smmu;
    CHECK(smmu.Init(false, &ops));
    CHECK(!g_smmu.oob);
    const uint64_t root = smmu.RootPa();

    const uint32_t cleans_before = g_smmu.cleans;
    const UINT32 gr0_before = g_smmu.gr0_tlbi;
    const UINT32 cb_before = g_smmu.cb_tlbi;

    uint32_t iova = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.MapScatter(g_scatter_pa, kScatterPages, &iova), "MapScatter");
    CHECK_EQ(Iris2Smmu::kIovaBase, iova, "scatter IOVA starts at the window base");
    CHECK_EQ(1u, smmu.LiveMappings(), "4000 pages = one mapping record");

    /* 4000 pages = 15.6 MiB = 7 full L3 tables + 416 entries, i.e. 8 L3 tables and one L2 (the
     * whole run sits inside the first 1 GiB L1 slot). L3Tables() is what the clean budget below
     * is derived from. */
    const UINT32 l3_used = smmu.L3Tables();
    CHECK(l3_used >= 8u && l3_used <= 9u);

    /* Every leaf, not a sample: exact unprivileged attrs and the exact scattered PA. */
    uint32_t bad = 0;
    for (uint32_t i = 0; i < kScatterPages; ++i) {
        const PageWalk w = WalkIova(&g_smmu, root, iova + i * 0x1000u);
        if (!w.valid || w.l3 != (Iris2Smmu::kLeafUnpriv | g_scatter_pa[i])) {
            ++bad;
        }
    }
    CHECK_EQ(0u, bad, "all 4000 leaves == 0xE43 | page_pas[i]");

    /* The leaf encoding itself: 0xE43 = AP[1] set (unprivileged RW), AP[2] clear (read-write).
     * A privileged leaf here faults the VCODEC DMA engine on first touch (v131: FSR_PF/PNU=0). */
    const PageWalk first = WalkIova(&g_smmu, root, iova);
    CHECK(first.valid);
    CHECK_EQ(0x3u, first.l1 & 0x3u, "L1 table descriptor");
    CHECK_EQ(0x3u, first.l2 & 0x3u, "L2 table descriptor");
    CHECK_EQ(0xE43ull, first.l3 & 0xFFFull, "leaf attribute bits");
    CHECK_EQ(0x1ull, (first.l3 >> 6) & 0x1ull, "AP[1] = unprivileged RW");
    CHECK_EQ(0x0ull, (first.l3 >> 7) & 0x1ull, "AP[2] = read-write");

    /* The batched PoC clean: one data-cache loop per L3 table entered, plus one at the end, so
     * 8 for the leaves instead of 4000. The rest is one-time structural work: 2 for the L2
     * (AllocTable + the root descriptor) and 2 per fresh L3 (AllocTable + the L2 descriptor) =
     * 2 + 16 + 8 = 26. Still O(L3 tables), and the point is the ratio: 26 vs 4000. */
    const uint32_t map_cleans = g_smmu.cleans - cleans_before;
    printf("  scatter: %u pages -> %u L3 tables, %u cache_clean calls (per-PTE would be %u)\n",
           (unsigned)kScatterPages, (unsigned)l3_used, (unsigned)map_cleans,
           (unsigned)kScatterPages);
    CHECK(map_cleans >= 8u);
    CHECK(map_cleans <= 32u);
    CHECK(map_cleans * 64u < kScatterPages); /* >= 64x fewer than the per-page walk */

    /* The new leaves only become visible to the walker after the invalidates. */
    CHECK_EQ(gr0_before + 1u, g_smmu.gr0_tlbi, "one global invalidate for the whole MapScatter");
    CHECK(g_smmu.cb_tlbi > cb_before);
    CHECK(!g_smmu.tlb_active);

    /* Unmap: every leaf cleared, TLB invalidated both ways, one record freed. */
    const UINT32 cb_before_unmap = g_smmu.cb_tlbi;
    const UINT32 gr0_before_unmap = g_smmu.gr0_tlbi;
    const uint32_t cleans_before_unmap = g_smmu.cleans;
    CHECK_EQ(Iris2Smmu::kOk, smmu.Unmap(iova, kScatterBytes), "Unmap scatter mapping");
    uint32_t live = 0;
    for (uint32_t i = 0; i < kScatterPages; ++i) {
        if (WalkIova(&g_smmu, root, iova + i * 0x1000u).l3 != 0u) {
            ++live;
        }
    }
    CHECK_EQ(0u, live, "every scatter leaf cleared");
    CHECK_EQ(0u, smmu.LiveMappings(), "record released");
    CHECK(g_smmu.cb_tlbi > cb_before_unmap);
    CHECK_EQ(gr0_before_unmap + 1u, g_smmu.gr0_tlbi, "global invalidate on Unmap");
    const uint32_t unmap_cleans = g_smmu.cleans - cleans_before_unmap;
    CHECK(unmap_cleans <= 9u); /* one per L3 table, not per page */
    CHECK_EQ(Iris2Smmu::kErrNoMapping, smmu.Unmap(iova, kScatterBytes), "double Unmap");

    /* Argument validation. Every refusal happens before any page-table work, so nothing is left
     * behind and the out pointer is untouched. */
    uint32_t dummy = 0xDEADBEEFu;
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.MapScatter(nullptr, 4u, &dummy), "null list");
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.MapScatter(g_scatter_pa, 0u, &dummy), "zero count");
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.MapScatter(g_scatter_pa, 2u, nullptr), "null out");
    CHECK_EQ(0xDEADBEEFu, dummy, "out untouched on refusal");

    g_scatter_pa[5] += 1u;
    CHECK_EQ(Iris2Smmu::kErrUnaligned, smmu.MapScatter(g_scatter_pa, 8u, &dummy),
             "unaligned page_pas[5]");
    g_scatter_pa[5] -= 1u;
    const UINT64 saved = g_scatter_pa[7];
    g_scatter_pa[7] = 0u;
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.MapScatter(g_scatter_pa, 8u, &dummy), "zero PA");
    g_scatter_pa[7] = saved;
    CHECK_EQ(0u, smmu.LiveMappings(), "refusals leave no mapping record");
    CHECK_EQ(0u, WalkIova(&g_smmu, root, iova).l3, "refusals leave no leaf behind");

    /* Every page table the 16 MiB run needed is returned on Teardown: growth must not leak. */
    const uint32_t allocated = g_smmu.allocated;
    CHECK_EQ(l3_used + 2u, allocated, "allocated = root + L2 + one page per L3 table");
    smmu.Teardown();
    CHECK(!g_smmu.oob);
    CHECK_EQ(allocated, g_smmu.freed, "every table returned");
}

void TestSmmuScatterBypassRefused()
{
    PopulateForeignState(&g_smmu);
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    Iris2Smmu smmu;
    CHECK(smmu.Init(true, &ops));
    CHECK(smmu.IsBypass());

    /* Bypass means "IOVA is the PA": a scatter list has no single PA to hand back, so it is a
     * hard argument error rather than a silently aliased first page. */
    uint32_t iova = 0;
    CHECK_EQ(Iris2Smmu::kErrArgument, smmu.MapScatter(g_scatter_pa, 4u, &iova), "bypass scatter");
    CHECK_EQ(0u, iova, "no IOVA handed back");
    CHECK_EQ(0u, smmu.LiveMappings(), "no record in bypass mode");
    smmu.Teardown();
    CHECK(!g_smmu.oob);
}

void TestSmmuScatterIovaReuse()
{
    FillScatterPas();
    PopulateForeignState(&g_smmu);
    Iris2Smmu::SmmuOps ops = MakeSmmuOps();
    ops.ctx = &g_smmu;

    Iris2Smmu smmu;
    CHECK(smmu.Init(false, &ops));
    CHECK(!g_smmu.oob);

    /* The firmware's first buffer is the ucregion; it still lands exactly on kIovaBase (first
     * fit over an empty window), and the 16 MiB scatter list then takes the lowest gap after it. */
    uint32_t uc = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.Map(0x0000000120000000ull, 0x100000u, &uc), "ucregion map");
    CHECK_EQ(Iris2Smmu::kIovaBase, uc, "ucregion at the window base");
    uint32_t sg = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.MapScatter(g_scatter_pa, kScatterPages, &sg), "scatter after it");
    CHECK_EQ(Iris2Smmu::kIovaBase + 0x100000u, sg, "first-fit gap right after the ucregion");
    CHECK_EQ(2u, smmu.LiveMappings(), "two records");
    CHECK_EQ(Iris2Smmu::kOk, smmu.Unmap(sg, kScatterBytes), "release the scatter slice");
    CHECK_EQ(1u, smmu.LiveMappings(), "scatter record gone");

    /* 20 back-to-back 16 MiB map/free cycles must all come back to the same IOVA. A monotonic
     * cursor would walk 20 x 15.6 MiB = 312 MiB away here, and the 3.1 GiB window would be gone
     * after a handful of 4K sessions even though nothing was mapped. */
    const uint64_t root = smmu.RootPa();
    for (uint32_t cycle = 0; cycle < 20u; ++cycle) {
        uint32_t again = 0;
        CHECK_EQ(Iris2Smmu::kOk, smmu.MapScatter(g_scatter_pa, kScatterPages, &again),
                 "cycle map");
        CHECK_EQ(sg, again, "cycle reuses the freed IOVA gap");
        CHECK_EQ(2u, smmu.LiveMappings(), "cycle live records");
        const PageWalk w0 = WalkIova(&g_smmu, root, again);
        CHECK_EQ(Iris2Smmu::kLeafUnpriv | g_scatter_pa[0], w0.l3, "cycle first leaf");
        const PageWalk wl = WalkIova(&g_smmu, root, again + kScatterBytes - 0x1000u);
        CHECK_EQ(Iris2Smmu::kLeafUnpriv | g_scatter_pa[kScatterPages - 1u], wl.l3,
                 "cycle last leaf");
        CHECK_EQ(Iris2Smmu::kOk, smmu.Unmap(again, kScatterBytes), "cycle unmap");
        CHECK_EQ(1u, smmu.LiveMappings(), "cycle released");
        /* The same 9 L3 tables keep being reused: the page-table budget does not grow either. */
        CHECK_EQ(9u, smmu.L3Tables(), "no page-table growth across cycles");
    }

    /* A plain Map() sees the same free gap, so both allocators stay consistent. */
    uint32_t after = 0;
    CHECK_EQ(Iris2Smmu::kOk, smmu.Map(0x0000000123456000ull, 0x1000u, &after), "small map");
    CHECK_EQ(Iris2Smmu::kIovaBase + 0x100000u, after, "lowest free gap reused by Map too");
    CHECK_EQ(Iris2Smmu::kOk, smmu.Unmap(after, 0x1000u), "small unmap");
    CHECK_EQ(1u, smmu.LiveMappings(), "only the ucregion is left");

    const uint32_t allocated = g_smmu.allocated;
    smmu.Teardown();
    CHECK(!g_smmu.oob);
    CHECK_EQ(allocated, g_smmu.freed, "every table returned");
}

/* ============================================================================================
 * 4. Host-build contract
 * ========================================================================================== */

void TestHostInjectionContract()
{
    /* With no ops supplied, every class must refuse rather than pretend. */
    Iris2Power power;
    CHECK(!power.Init(nullptr));
    CHECK_EQ(Iris2Power::kErrNotInitialised, power.PowerOn(), "power without ops");
    CHECK_EQ(Iris2Power::kErrNotInitialised, power.PowerOff(), "power off without ops");

    Iris2Pas pas;
    CHECK(!pas.Init(nullptr));
    CHECK_EQ(Iris2Pas::kErrNotInitialised, pas.LoadAndBoot(kCarveoutPa, kCarveoutSize, nullptr),
             "pas without ops");

    /* A partially filled ops table is rejected instead of dereferenced later. */
    Iris2Power::MmioOps partial = {};
    CHECK(!power.Init(&partial));
    Iris2Pas::ScmOps partial_scm = {};
    CHECK(!pas.Init(&partial_scm));

    CHECK_EQ(Iris2Pas::kPasIdVenus, 9u, "PAS id 9");
    CHECK_EQ(0x86e00000ull, Iris2Pas::kCarveoutPa, "pil_video_region base");
    CHECK_EQ(0x00500000u, Iris2Pas::kCarveoutSize, "pil_video_region size");
    CHECK_EQ(0x2100u, Iris2Smmu::kSidVenusNs, "venus_ns SID");
    CHECK_EQ(0x25800000u, Iris2Smmu::kIovaBase, "IOVA window base");
    CHECK_EQ(0xE0000000u, Iris2Smmu::kIovaLimit, "IOVA window limit");
}

}  // namespace

int main()
{
    TestPowerOnSequence();
    TestPowerOffSequence();
    TestPowerGdscTimeout();

    TestPasSplitImage();
    TestPasSingleFileAndPrelinked();
    TestPasRejects();

    TestSmmuTakeoverTranslate();
    TestSmmuBypassMode();
    TestSmmuRefusals();
    TestSmmuFaultPath();
    TestSmmuScatterMap();
    TestSmmuScatterBypassRefused();
    TestSmmuScatterIovaReuse();

    TestHostInjectionContract();

    if (g_failures == 0) {
        printf("PASS: %d checks\n", g_checks);
        return 0;
    }
    printf("FAILED: %d of %d checks\n", g_failures, g_checks);
    return 1;
}
