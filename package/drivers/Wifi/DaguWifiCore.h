// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Phase A decision core: decoders, records, iATU layout and the text formatters.
//
// Everything here is a pure transformation of its arguments -- no MMIO, no IOKit, no libc, no
// allocation, no global state -- so the host test can pin the exact meaning of every register
// the probe reads without a kernel or a device. DaguWifiPhaseA.cpp is the other half: it owns
// the mappings and the sleeps, calls daguWifiPhaseARun() below through a DaguWifiHal, and prints
// what the result struct says.
//
// The three decoders that matter, and why they are not guesses:
//
//   LTSSM         DBI 0x728 (PORT_DEBUG0) bits[5:0] carry Synopsys's `smlh_ltssm_state`, whose
//                 encoding is *not* the PCIe spec's state numbering: on this IP 0x11 is L0 (the
//                 spec's own table would read 0x11 as Loopback). The table below is the
//                 CoreConsultant encoding, and 0x11 == L0 is the pass condition Phase A uses.
//   Link status   DBI 0x80 read as one 32-bit word is Link Control (low half) + Link Status
//                 (high half), because Link Status lives at config 0x82. Speed = status[3:0]
//                 (2 = 5.0 GT/s = Gen2), negotiated width = status[9:4] encoded as the lane
//                 count itself (1 = x1). Reading it as a 16-bit register at 0x80 would decode
//                 the *link control* word and always answer "Gen1 x1".
//   Endpoint ID   config dword 0 is little-endian vendor[15:0] + device[31:16], so the QCA6390
//                 answers 0x110117CB -- vendor 0x17CB, device 0x1101.
//
// The iATU builders are here rather than in the .cpp for the same reason: the register values
// phase A writes to region 0 (base/limit/target/type/enable, and the 0x200 stride to region 1)
// are exactly the kind of off-by-one that a host test catches and a device turn only reports as
// "the link trained but config space reads 0xFFFFFFFF".
#ifndef DAGU_WIFI_CORE_H
#define DAGU_WIFI_CORE_H

#include "types.h"

#include "DaguWifiBoard.h"

// ---------------------------------------------------------------------------------------------
// Stages and error codes. A result records the stage it was in when it stopped, so a failure
// line says *where* the probe stopped without the reader having to match log lines up.
#define DAGU_WIFI_STAGE_IDLE        0u   // never ran (boot arg 0)
#define DAGU_WIFI_STAGE_PINS        1u   // WLAN_EN / PERST# / CLKREQ# / WAKE# muxed
#define DAGU_WIFI_STAGE_POWER       2u   // GPLL0, pcie_0_gdsc, ten branches, two BCR pulses
#define DAGU_WIFI_STAGE_PARF        3u   // PARF init + DBI/ATU base pointers
#define DAGU_WIFI_STAGE_PHY         4u   // 99-step QMP sequence + ready poll
#define DAGU_WIFI_STAGE_DBI         5u   // RC bus numbers, command register, root-port ID
#define DAGU_WIFI_STAGE_LINK        6u   // PERST# release, LTSSM enable, L0 wait
#define DAGU_WIFI_STAGE_IATU        7u   // outbound region 0 -> bus 1 / dev 0 / fn 0
#define DAGU_WIFI_STAGE_CFG         8u   // endpoint config-space reads
#define DAGU_WIFI_STAGE_DONE        9u   // all of the above succeeded

#define DAGU_WIFI_ERR_NONE          0
#define DAGU_WIFI_ERR_ARG           (-1) // null HAL/result or an incomplete HAL
#define DAGU_WIFI_ERR_MAP           (-2) // a window could not be mapped
#define DAGU_WIFI_ERR_PIN           (-3) // TLMM refused a pin write (window missing)
#define DAGU_WIFI_ERR_GDSC          (-4) // pcie_0_gdsc never reported PWR_ON
#define DAGU_WIFI_ERR_CLOCK         (-5) // a required PCIe0 branch stayed off
#define DAGU_WIFI_ERR_GDSC_BASE     (-6) // GDSC absolute and GCC-relative addresses disagree
#define DAGU_WIFI_ERR_PHY           (-7) // PHY stayed busy for the whole poll budget
#define DAGU_WIFI_ERR_LINK          (-8) // LTSSM never reached L0
#define DAGU_WIFI_ERR_ENDPOINT      (-9) // config dword 0 is not the QCA6390
#define DAGU_WIFI_ERR_IATU          (-10) // iATU region 0 never reported its enable bit
// The root port's own command register did not read back MEM_SPACE | BUS_MASTER. It is judged *after*
// L0 (F2) because a command register written before the link trains is not the value the endpoint sees,
// and because the chip's own global reset in C1-0 clears it again -- so a readback that does not stick
// here means either a mapping fault or a core that is still in reset, and both must stop before any
// config-space access is trusted.
#define DAGU_WIFI_ERR_CMD           (-11)

// ---------------------------------------------------------------------------------------------
// What the probe measured. One struct, every field Phase A can observe; the formatter prints it
// as one line and the console (`wifi.status`) hands that line to the caller's emit callback.
typedef struct DaguWifiPhaseAResult {
    UINT32 stage;           // DAGU_WIFI_STAGE_*
    INT32  error;           // DAGU_WIFI_ERR_*
    BOOL   enabled;         // the `dagu-wifi` boot arg asked for Phase A
    BOOL   attempted;       // daguWifiPhaseARun() actually executed
    BOOL   phyReady;        // PHY status bit 6 cleared inside the poll budget
    BOOL   linkUp;          // PORT_DEBUG1 bit 4 set AND LTSSM == 0x11
    BOOL   epFound;         // config dword 0 == 0x110117CB
    UINT32 gdsc;            // last read of pcie_0_gdsc
    UINT32 clocksOffMask;   // bit n set = kDaguWifiClockBranches[n] was still off
    UINT32 phyStatus;       // last read of PHY + 0x814
    UINT32 phyPolls;        // polls spent before the PHY answered
    UINT32 pipeCbcr;        // pcie_0_pipe_clk CBCR read after the PHY came up
    UINT32 parfLtssm;       // PARF LTSSM register as read back
    UINT32 portDebug0;      // DBI 0x728 final value (LTSSM in bits[5:0])
    UINT32 portDebug1;      // DBI 0x72C final value (link up in bit 4)
    UINT32 linkMs;          // milliseconds spent in the L0 wait loop
    UINT32 rpId;            // DBI 0x00 as read (root port vendor/device)
    UINT32 linkCtrlStatus;  // DBI 0x80 as read (link control low, link status high)
    UINT32 epId;            // endpoint config dword 0
    UINT32 epClass;         // endpoint config dword 2 (class/revision)
    UINT32 epSubsys;        // endpoint config dword 11 (subsystem vendor/device)
} DaguWifiPhaseAResult;

static inline VOID daguWifiPhaseAResultReset(DaguWifiPhaseAResult *out)
{
    if (out == nullptr) {
        return;
    }
    out->stage = DAGU_WIFI_STAGE_IDLE;
    out->error = DAGU_WIFI_ERR_NONE;
    out->enabled = false;
    out->attempted = false;
    out->phyReady = false;
    out->linkUp = false;
    out->epFound = false;
    out->gdsc = 0u;
    out->clocksOffMask = 0u;
    out->phyStatus = 0u;
    out->phyPolls = 0u;
    out->pipeCbcr = 0u;
    out->parfLtssm = 0u;
    out->portDebug0 = 0u;
    out->portDebug1 = 0u;
    out->linkMs = 0u;
    out->rpId = 0u;
    out->linkCtrlStatus = 0u;
    out->epId = 0u;
    out->epClass = 0u;
    out->epSubsys = 0u;
}

// ---------------------------------------------------------------------------------------------
// HAL. The kernel binding fills this with IOMemoryDescriptor mappings, IODelay/IOSleep and its
// wrappers; the host test fills it with a fake device model. The run function below is written
// once and exercised both ways.
//
//   map()      window is one of DAGU_WIFI_WIN_*; returns FALSE when the window is unavailable.
//   unmap()    must tolerate a window that was never mapped (the run function calls it in a loop).
//   read32()   base is the pointer map() returned, offset is window-relative and 4-byte aligned.
//   write32()  must be ordered: the run function relies on the sequence, not on the compiler.
//   delayUs()  busy-wait/stall, at least the requested microseconds.
//   sleepMs()  schedulable sleep, at least the requested milliseconds.
//
// Phase B adds four more, appended after the Phase A six so a Phase-A-only HAL (and every existing
// caller) keeps compiling and running unchanged:
//
//   flush()    clean+invalidate [pa, pa+bytes) to the point of coherency. The SMMU walks the
//              stage-1 tables as Normal-Non-Cacheable; the tables themselves are written through a
//              cached mapping, so they must be cleaned before SCTLR.M is set or the walk reads
//              zeroes (A650SmmuPageTable::Flush documents the same failure on this board).
//   allocDma() physically contiguous memory, one block per call: a 4 KiB page of the stage-1 table
//              pool, one arena segment (8 MiB or 512 KiB), or the 4 KiB MSI sink. The block's
//              physical address must satisfy (pa & ~physMask) == 0. `physMask` is an address *mask*
//              in XNU's own sense (IOBufferMemoryDescriptor::inTaskWithPhysicalMask), not a size:
//              0x00000000FFFFF000 means "strictly below 4 GiB" -- the stage-1 VA limit of T0SZ=32 --
//              and 0x0000000FFFFFF000 means "inside the SMMU's 36-bit IAS/OAS". `align` is a floor,
//              not a promise: the kernel implementation returns page-aligned memory and refuses a
//              request for more than a page, so a caller that needs a tighter bound asks for a
//              narrower mask instead of retrying and hoping. Nothing larger than a BHI segment is
//              ever requested, because on a booted 6 GiB machine "one contiguous 8 MiB block" is not
//              a property the caller can rely on (DaguWifiBoard.h: DAGU_WIFI_ARENA_SEG_*). Phase B
//              owns these for the life of the boot once it succeeds.
//   freeDma()  undoes one allocDma(); the run function only calls it on a rollback path.
//   mapWc()    like map() but write-combining; used for BAR0 only. A HAL without it falls back to
//              map() -- correctness does not depend on the attribute, only throughput.
typedef struct DaguWifiHal {
    VOID    *ctx;
    BOOL   (*map)(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va);
    VOID   (*unmap)(VOID *ctx, UINT32 window);
    UINT32 (*read32)(VOID *ctx, volatile UINT32 *base, UINT32 offset);
    VOID   (*write32)(VOID *ctx, volatile UINT32 *base, UINT32 offset, UINT32 value);
    VOID   (*delayUs)(VOID *ctx, UINT32 us);
    VOID   (*sleepMs)(VOID *ctx, UINT32 ms);

    // ---- Phase B additions --------------------------------------------------------------------
    VOID   (*flush)(VOID *ctx, UINT64 pa, UINT32 bytes);
    BOOL   (*allocDma)(VOID *ctx, UINT32 bytes, UINT32 align, UINT64 physMask, UINT64 *pa,
                       volatile UINT32 **va);
    VOID   (*freeDma)(VOID *ctx, volatile UINT32 *va, UINT32 bytes);
    BOOL   (*mapWc)(VOID *ctx, UINT32 window, UINT64 phys, UINT32 size, volatile UINT32 **va);
} DaguWifiHal;

#define DAGU_WIFI_WIN_GCC     0u
#define DAGU_WIFI_WIN_TLMM    1u
#define DAGU_WIFI_WIN_PARF    2u
#define DAGU_WIFI_WIN_PHY     3u
#define DAGU_WIFI_WIN_DBI     4u
#define DAGU_WIFI_WIN_ATU     5u
#define DAGU_WIFI_WIN_CFG     6u
#define DAGU_WIFI_WIN_SMMU    7u   // Phase B: apps-SMMU GR0/GR1/context banks
#define DAGU_WIFI_WIN_TBU     8u   // Phase B: anoc_1_pcie_tbu, rollback-only fallback
#define DAGU_WIFI_WIN_BAR0    9u   // Phase B: the endpoint's own 16 MiB BAR0
#define DAGU_WIFI_WIN_COUNT   10u

static inline const CHAR8 *daguWifiWindowName(UINT32 window)
{
    switch (window) {
    case DAGU_WIFI_WIN_GCC: return "gcc";
    case DAGU_WIFI_WIN_TLMM: return "tlmm";
    case DAGU_WIFI_WIN_PARF: return "parf";
    case DAGU_WIFI_WIN_PHY: return "phy";
    case DAGU_WIFI_WIN_DBI: return "dbi";
    case DAGU_WIFI_WIN_ATU: return "iatu";
    case DAGU_WIFI_WIN_CFG: return "cfg";
    case DAGU_WIFI_WIN_SMMU: return "smmu";
    case DAGU_WIFI_WIN_TBU: return "tbu";
    case DAGU_WIFI_WIN_BAR0: return "bar0";
    default: return "?";
    }
}

// The six Phase A hooks. Phase B's own completeness check (daguWifiPhaseBHalComplete in
// DaguWifiPhaseB.h) layers the four new ones on top, per mode.
static inline BOOL daguWifiHalComplete(const DaguWifiHal *hal)
{
    return (hal != nullptr) && (hal->map != nullptr) && (hal->unmap != nullptr) &&
           (hal->read32 != nullptr) && (hal->write32 != nullptr) && (hal->delayUs != nullptr) &&
           (hal->sleepMs != nullptr);
}

// ---------------------------------------------------------------------------------------------
// LTSSM decoding (Synopsys `smlh_ltssm_state`, the value DBI 0x728 carries in bits[5:0]).

#define DAGU_WIFI_LTSSM_L0              ((UINT32)0x11u)
#define DAGU_WIFI_LTSSM_NAME_COUNT      0x24u

// 0x00..0x23, in the CoreConsultant order. 0x05 and 0x06 are the pre-detect states, 0x11 is L0.
static const CHAR8 *const kDaguWifiLtssmNames[DAGU_WIFI_LTSSM_NAME_COUNT] = {
    "Detect.Quiet",           // 0x00
    "Detect.Active",          // 0x01
    "Polling.Active",         // 0x02
    "Polling.Compliance",     // 0x03
    "Polling.Configuration",  // 0x04
    "PreDetect.Quiet",        // 0x05
    "Detect.Wait",            // 0x06
    "Config.Linkwidth.Start", // 0x07
    "Config.Linkwidth.Accept",// 0x08
    "Config.Lanenum.Wait",    // 0x09
    "Config.Lanenum.Accept",  // 0x0A
    "Config.Complete",        // 0x0B
    "Config.Idle",            // 0x0C
    "Recovery.Lock",          // 0x0D
    "Recovery.Speed",         // 0x0E
    "Recovery.RcvrCfg",       // 0x0F
    "Recovery.Idle",          // 0x10
    "L0",                     // 0x11
    "L0s",                    // 0x12
    "L123.SendEIdle",         // 0x13
    "L1.Idle",                // 0x14
    "L2.Idle",                // 0x15
    "L2.Wake",                // 0x16
    "Disabled.Entry",         // 0x17
    "Disabled.Idle",          // 0x18
    "Disabled",               // 0x19
    "Loopback.Entry",         // 0x1A
    "Loopback.Active",        // 0x1B
    "Loopback.Exit",          // 0x1C
    "Loopback.ExitTimeout",   // 0x1D
    "HotReset.Entry",         // 0x1E
    "HotReset",               // 0x1F
    "Recovery.EQ0",           // 0x20
    "Recovery.EQ1",           // 0x21
    "Recovery.EQ2",           // 0x22
    "Recovery.EQ3",           // 0x23
};

// The LTSSM field out of PORT_DEBUG0, and its name. Unknown codes answer "?" instead of a
// silently wrong state name.
static inline UINT32 daguWifiLtssmState(UINT32 portDebug0)
{
    return portDebug0 & DAGU_WIFI_DBI_PORT_DEBUG0_LTSSM_MASK;
}

static inline const CHAR8 *daguWifiLtssmName(UINT32 ltssm)
{
    if (ltssm >= DAGU_WIFI_LTSSM_NAME_COUNT) {
        return "?";
    }
    return kDaguWifiLtssmNames[ltssm];
}

static inline BOOL daguWifiLtssmIsL0(UINT32 ltssm)
{
    return ltssm == DAGU_WIFI_LTSSM_L0;
}

// ---------------------------------------------------------------------------------------------
// Link speed / width.

typedef struct DaguWifiLinkStatus {
    UINT32 raw;        // the 16-bit link-status word, zero-extended
    UINT32 speedCode;  // status[3:0]
    UINT32 widthCode;  // status[9:4]
    UINT32 gen;        // 1..5, 0 when the code is reserved
    UINT32 lanes;      // 1/2/4/8/16/32, 0 when the width code is not a lane count
} DaguWifiLinkStatus;

static inline UINT32 daguWifiSpeedGen(UINT32 speedCode)
{
    // PCIe Link Status: 1 = 2.5 GT/s, 2 = 5.0 GT/s, 3 = 8.0 GT/s, 4 = 16 GT/s, 5 = 32 GT/s.
    return (speedCode >= 1u && speedCode <= 5u) ? speedCode : 0u;
}

static inline UINT32 daguWifiWidthLanes(UINT32 widthCode)
{
    // Negotiated width is the lane count itself, not a log2 index. Legal values on this IP are
    // 1, 2, 4, 8, 16 and 32; codes 0 and 3 are reserved and answer 0 ("unknown") rather than 0
    // lanes or 3 lanes.
    switch (widthCode) {
    case 1u: return 1u;
    case 2u: return 2u;
    case 4u: return 4u;
    case 8u: return 8u;
    case 16u: return 16u;
    case 32u: return 32u;
    default: return 0u;
    }
}

static inline VOID daguWifiDecodeLinkStatus16(UINT16 status, DaguWifiLinkStatus *out)
{
    if (out == nullptr) {
        return;
    }
    const UINT32 raw = (UINT32)status;
    out->raw = raw;
    out->speedCode = raw & DAGU_WIFI_PCIE_LINK_STATUS_SPEED_MASK;
    out->widthCode = (raw & DAGU_WIFI_PCIE_LINK_STATUS_WIDTH_MASK) >>
                     DAGU_WIFI_PCIE_LINK_STATUS_WIDTH_SHIFT;
    out->gen = daguWifiSpeedGen(out->speedCode);
    out->lanes = daguWifiWidthLanes(out->widthCode);
}

// DBI 0x80 as one 32-bit read: link control in [15:0], link status in [31:16].
static inline VOID daguWifiDecodeLinkCtrlStatusWord(UINT32 word, DaguWifiLinkStatus *out)
{
    daguWifiDecodeLinkStatus16((UINT16)(word >> 16), out);
}

// DBI 0x7C (link capabilities): maximum speed in [3:0], maximum width in [9:4], same encoding.
static inline VOID daguWifiDecodeLinkCapabilities(UINT32 cap, DaguWifiLinkStatus *out)
{
    daguWifiDecodeLinkStatus16((UINT16)(cap & 0xFFFFu), out);
}

// ---------------------------------------------------------------------------------------------
// QCA6390 identity.

static inline UINT16 daguWifiVendorId(UINT32 cfgVendorDevice)
{
    return (UINT16)(cfgVendorDevice & 0xFFFFu);
}

static inline UINT16 daguWifiDeviceId(UINT32 cfgVendorDevice)
{
    return (UINT16)(cfgVendorDevice >> 16);
}

static inline BOOL daguWifiIsQualcommVendor(UINT32 cfgVendorDevice)
{
    return daguWifiVendorId(cfgVendorDevice) == DAGU_WIFI_QCA_VENDOR_ID;
}

// The Phase A pass condition: the *whole* word, so a Qualcomm device that is not the QCA6390
// Wi-Fi function (a different QCA part, or a stale read of an unrelated function) fails.
static inline BOOL daguWifiIsQcaEndpoint(UINT32 cfgVendorDevice)
{
    return cfgVendorDevice == DAGU_WIFI_QCA_VENDOR_DEVICE;
}

// ---------------------------------------------------------------------------------------------
// iATU outbound region. One 0x200-byte unrolled block per region, so region 1's lower base is
// at 0x208 -- the numbers the test pins.

typedef struct DaguWifiIatuRegion {
    UINT32 index;        // region number, 0..7
    UINT32 cr1;          // region type (DAGU_WIFI_ATU_TYPE_*)
    UINT32 cr2;          // enable bit
    UINT32 lowerBase;    // CPU-side window base, low 32 bits
    UINT32 upperBase;    // CPU-side window base, high 32 bits
    UINT32 lowerLimit;   // CPU-side window limit (base + size - 1), low 32 bits
    UINT32 upperLimit;   // ... high 32 bits
    UINT32 lowerTarget;  // PCI-side target, low 32 bits (bus/dev/fn for a config region)
    UINT32 upperTarget;  // PCI-side target, high 32 bits
} DaguWifiIatuRegion;

static inline UINT32 daguWifiIatuRegOffset(UINT32 index, UINT32 reg)
{
    return index * DAGU_WIFI_ATU_REGION_STRIDE + reg;
}

static inline UINT32 daguWifiIatuTarget(UINT32 bus, UINT32 dev, UINT32 fn)
{
    return ((bus & 0xFFu) << DAGU_WIFI_ATU_TARGET_BUS_SHIFT) |
           ((dev & 0x1Fu) << DAGU_WIFI_ATU_TARGET_DEV_SHIFT) |
           ((fn & 0x07u) << DAGU_WIFI_ATU_TARGET_FN_SHIFT);
}

// Region 0 is how Phase A reaches the endpoint's config space: the CPU window at cfgBase is
// translated onto bus/dev/fn and the access at cfgBase + off becomes config[dword off/4].
static inline VOID daguWifiIatuBuildCfg0(DaguWifiIatuRegion *out, UINT64 cfgBase, UINT32 cfgSize,
                                         UINT32 bus, UINT32 dev, UINT32 fn)
{
    if (out == nullptr) {
        return;
    }
    const UINT64 limit = cfgBase + (UINT64)cfgSize - 1u;
    out->index = 0u;
    out->cr1 = DAGU_WIFI_ATU_TYPE_CFG0;
    out->cr2 = DAGU_WIFI_ATU_REGION_ENABLE;
    out->lowerBase = (UINT32)(cfgBase & 0xFFFFFFFFu);
    out->upperBase = (UINT32)(cfgBase >> 32);
    out->lowerLimit = (UINT32)(limit & 0xFFFFFFFFu);
    out->upperLimit = (UINT32)(limit >> 32);
    out->lowerTarget = daguWifiIatuTarget(bus, dev, fn);
    out->upperTarget = 0u;
}

// Phase B material, tested now so the memory window's arithmetic is never guessed: an outbound
// memory region whose CPU window at cpuBase maps 1:1 onto the same physical address on the wire.
static inline VOID daguWifiIatuBuildMem(DaguWifiIatuRegion *out, UINT32 index, UINT64 cpuBase,
                                        UINT32 cpuSize, UINT64 target)
{
    if (out == nullptr) {
        return;
    }
    const UINT64 limit = cpuBase + (UINT64)cpuSize - 1u;
    out->index = index;
    out->cr1 = DAGU_WIFI_ATU_TYPE_MEM;
    out->cr2 = DAGU_WIFI_ATU_REGION_ENABLE;
    out->lowerBase = (UINT32)(cpuBase & 0xFFFFFFFFu);
    out->upperBase = (UINT32)(cpuBase >> 32);
    out->lowerLimit = (UINT32)(limit & 0xFFFFFFFFu);
    out->upperLimit = (UINT32)(limit >> 32);
    out->lowerTarget = (UINT32)(target & 0xFFFFFFFFu);
    out->upperTarget = (UINT32)(target >> 32);
}

// Worst-case length of daguWifiFormatPhaseAResult()'s single line is ~230 bytes; 320 leaves the
// caller room for a CRLF and a prefix without ever truncating a field.
#define DAGU_WIFI_STATUS_LINE_MAX    320u

// ---------------------------------------------------------------------------------------------
// Small bounded text builder. The kernel TU has no snprintf of its own (and must not grow a
// dependency on one), and the host test wants byte-exact output, so the formatters below build
// their strings from these five primitives. Truncation is silent and always leaves the string
// NUL-terminated.

typedef struct DaguWifiText {
    CHAR8 *buf;
    UINTN  cap;
    UINTN  len;
} DaguWifiText;

static inline VOID daguWifiTextReset(DaguWifiText *t, CHAR8 *buf, UINTN cap)
{
    t->buf = buf;
    t->cap = (buf != nullptr) ? cap : 0u;
    t->len = 0u;
    if (t->cap > 0u) {
        t->buf[0] = '\0';
    }
}

static inline VOID daguWifiTextAppendChar(DaguWifiText *t, CHAR8 c)
{
    if (t->cap == 0u || t->len + 1u >= t->cap) {
        return;
    }
    t->buf[t->len++] = c;
    t->buf[t->len] = '\0';
}

static inline VOID daguWifiTextAppend(DaguWifiText *t, const CHAR8 *s)
{
    if (s == nullptr) {
        return;
    }
    while (*s != '\0') {
        daguWifiTextAppendChar(t, *s++);
    }
}

static inline VOID daguWifiTextAppendUint(DaguWifiText *t, UINT32 value, UINTN minDigits)
{
    CHAR8  digits[10];
    UINTN  n = 0u;
    UINT32 v = value;

    do {
        digits[n++] = (CHAR8)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < ARRAY_SIZE(digits));
    while (n < minDigits && n < ARRAY_SIZE(digits)) {
        digits[n++] = '0';
    }
    while (n > 0u) {
        daguWifiTextAppendChar(t, digits[--n]);
    }
}

static inline VOID daguWifiTextAppendInt(DaguWifiText *t, INT32 value)
{
    if (value < 0) {
        daguWifiTextAppendChar(t, '-');
        // Two's complement magnitude: (0u - (UINT32)value) is well defined for INT32_MIN too.
        daguWifiTextAppendUint(t, 0u - (UINT32)value, 1u);
        return;
    }
    daguWifiTextAppendUint(t, (UINT32)value, 1u);
}

static inline VOID daguWifiTextAppendHex(DaguWifiText *t, UINT32 value, UINTN minDigits)
{
    CHAR8  digits[8];
    UINTN  n = 0u;
    UINT32 v = value;

    do {
        const UINT32 nibble = v & 0xFu;
        digits[n++] = (CHAR8)((nibble < 10u) ? ('0' + nibble) : ('a' + (nibble - 10u)));
        v >>= 4;
    } while (v != 0u && n < ARRAY_SIZE(digits));
    while (n < minDigits && n < ARRAY_SIZE(digits)) {
        digits[n++] = '0';
    }
    while (n > 0u) {
        daguWifiTextAppendChar(t, digits[--n]);
    }
}

// 64-bit form, for a context bank's TTBR0 (whose [63:48] is the ASID).
static inline VOID daguWifiTextAppendHex64(DaguWifiText *t, UINT64 value, UINTN minDigits)
{
    CHAR8  digits[16];
    UINTN  n = 0u;
    UINT64 v = value;

    do {
        const UINT32 nibble = (UINT32)(v & 0xFu);
        digits[n++] = (CHAR8)((nibble < 10u) ? ('0' + nibble) : ('a' + (nibble - 10u)));
        v >>= 4;
    } while (v != 0u && n < ARRAY_SIZE(digits));
    while (n < minDigits && n < ARRAY_SIZE(digits)) {
        digits[n++] = '0';
    }
    while (n > 0u) {
        daguWifiTextAppendChar(t, digits[--n]);
    }
}

// "Gen2 x1" / "Gen? x?" -- the two fields the QCA6390 link is expected to negotiate.
static inline VOID daguWifiFormatLinkStatus(const DaguWifiLinkStatus *link, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (link == nullptr) {
        daguWifiTextAppend(&t, "Gen? x?");
        return;
    }
    if (link->gen == 0u) {
        daguWifiTextAppend(&t, "Gen?");
    } else {
        daguWifiTextAppend(&t, "Gen");
        daguWifiTextAppendUint(&t, link->gen, 1u);
    }
    if (link->lanes == 0u) {
        daguWifiTextAppend(&t, " x?");
    } else {
        daguWifiTextAppend(&t, " x");
        daguWifiTextAppendUint(&t, link->lanes, 1u);
    }
}

// One line, every field, fixed order:
//
//   stg=<stage> err=<err> en=<0|1> phy=<0|1> st=0x<status> polls=<n> pipe=0x<cbcr>
//   gdsc=0x<gdsc> clk=0x<offmask> ltssm=0x<state>(<name>) link=<up|down> Gen<n> x<lanes>
//   ms=<n> rp=0x<id> ep=0x<id> cls=0x<class> sub=0x<subsys>
//
// Deliberately one line: it is both the `wifi.status` answer and the single LOG_INFO the boot
// path prints, so an operator sees the same text on the console and in msgbuf.
static inline VOID daguWifiFormatPhaseAResult(const DaguWifiPhaseAResult *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;
    DaguWifiLinkStatus link;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }
    daguWifiDecodeLinkCtrlStatusWord(r->linkCtrlStatus, &link);

    daguWifiTextAppend(&t, "stg=");
    daguWifiTextAppendUint(&t, r->stage, 1u);
    daguWifiTextAppend(&t, " err=");
    daguWifiTextAppendInt(&t, r->error);
    daguWifiTextAppend(&t, " en=");
    daguWifiTextAppendUint(&t, r->enabled ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " phy=");
    daguWifiTextAppendUint(&t, r->phyReady ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " st=0x");
    daguWifiTextAppendHex(&t, r->phyStatus, 8u);
    daguWifiTextAppend(&t, " polls=");
    daguWifiTextAppendUint(&t, r->phyPolls, 1u);
    daguWifiTextAppend(&t, " pipe=0x");
    daguWifiTextAppendHex(&t, r->pipeCbcr, 8u);
    daguWifiTextAppend(&t, " gdsc=0x");
    daguWifiTextAppendHex(&t, r->gdsc, 8u);
    daguWifiTextAppend(&t, " clk=0x");
    daguWifiTextAppendHex(&t, r->clocksOffMask, 4u);
    daguWifiTextAppend(&t, " ltssm=0x");
    daguWifiTextAppendHex(&t, daguWifiLtssmState(r->portDebug0), 2u);
    daguWifiTextAppend(&t, "(");
    daguWifiTextAppend(&t, daguWifiLtssmName(daguWifiLtssmState(r->portDebug0)));
    daguWifiTextAppend(&t, ") link=");
    daguWifiTextAppend(&t, r->linkUp ? "up" : "down");
    daguWifiTextAppend(&t, " Gen");
    daguWifiTextAppendUint(&t, link.gen, 1u);
    daguWifiTextAppend(&t, " x");
    daguWifiTextAppendUint(&t, link.lanes, 1u);
    daguWifiTextAppend(&t, " ms=");
    daguWifiTextAppendUint(&t, r->linkMs, 1u);
    daguWifiTextAppend(&t, " rp=0x");
    daguWifiTextAppendHex(&t, r->rpId, 8u);
    daguWifiTextAppend(&t, " ep=0x");
    daguWifiTextAppendHex(&t, r->epId, 8u);
    daguWifiTextAppend(&t, " cls=0x");
    daguWifiTextAppendHex(&t, r->epClass, 8u);
    daguWifiTextAppend(&t, " sub=0x");
    daguWifiTextAppendHex(&t, r->epSubsys, 8u);
}

#endif /* DAGU_WIFI_CORE_H */
