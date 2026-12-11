/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 ("kona") SPMI PMIC arbiter v5: window layout, command encoding, and one
 * callback-backed byte read/write path. Header-only and kernel-free so the same copy
 * is compiled into the kernel drivers and into the host unit test.
 *
 * Why it exists: Buttons (PON/GPIO), Sensors (smb5 charger) and Power/charging each
 * hand-rolled the same arbiter constants and the same poll loop, in three headers that
 * drifted apart (0x1000 vs 0x26000 cnfg sizes, 0x80-byte observer channels repeated
 * three times). This is the one copy; a module that needs a PMIC byte calls it instead
 * of re-deriving the addresses.
 *
 * Where every number comes from -- two independent sources, cross-checked:
 *
 *   this board's device tree, .cache/device-dump-20261201/fdt.dts:4143-4145
 *     spmi_bus: qcom,spmi@c440000 {
 *         reg = <0xc440000 0x1100 0xc600000 0x2000000 0xe600000 0x100000
 *                0xe700000 0xa0000 0xc40a000 0x26000>;
 *         reg-names = "core", "chnls", "obsrvr", "intr", "cnfg";
 *
 *   the kernel driver, refs/dagu/Xiaomi_Kernel_OpenSource/drivers/spmi/spmi-pmic-arb.c
 *     :20-34   PMIC_ARB_VERSION 0x00, and the per-channel registers CMD 0x00,
 *              CONFIG 0x04, STATUS 0x08, WDATA0 0x10, WDATA1 0x14, RDATA0 0x18,
 *              RDATA1 0x1C
 *     :50-59   SPMI_OWNERSHIP_TABLE_REG(n) = 0x700 + 4*n, the EE in bits 2:0, and the
 *              four STATUS bits DONE/FAILURE/DENIED/DROPPED
 *     :66-76   opcodes EXT_WRITEL 0, EXT_READL 1
 *     :990-1016 pmic_arb_offset_v5: observer channel = 0x10000 * ee + 0x80 * apid,
 *              read/write channel = 0x10000 * apid -- and the write is refused unless
 *              apid_data[apid].write_ee == this EE
 *     :1025-1028 pmic_arb_fmt_cmd_v2: (opc << 27) | ((addr & 0xff) << 4) | (bc & 0x7)
 *     :1108-1116 pmic_arb_apid_map_offset_v5(n) = 0x900 + 4*n
 *     :869-900 the map entry holds the PPID in bits 19:8 and bit 24 marks the IRQ owner
 *     :1210-1240 probe: "obsrvr" is the read base, "chnls" the write base, "core" carries
 *              the version and the PPID->APID table
 *
 * Two consequences of the tree line above are load-bearing and are asserted in the host
 * test rather than trusted:
 *   - the write channels are the whole 32 MiB "chnls" window at 0x0C600000, because one
 *     channel costs 0x10000 and the arbiter has 512 APIDs (0x10000 * 512 = 0x2000000);
 *   - "core" is only 0x1100 bytes, exactly enough for the map at 0x900 plus 512 four-byte
 *     entries (0x900 + 0x800 = 0x1100) -- so a PPID search that walks the full APID range
 *     stays inside the window it was given.
 *
 * The byte count is the number of bytes (1..8); the register field stores count-1, and
 * more than eight bytes is not a SPMI transfer, so the field saturates.
 *
 * THE WRITE GATE. writeByte() refuses every write unless the caller says the APID is
 * owned by EE 0 (DAGU_SPMI_V5_OWNER_AP). This is deliberate: the arbiter's own check is
 * the same one (write_ee == ee), and an AP that writes a PMIC register it does not own
 * either gets DENIED back or, worse, races the EE that does own it. Nothing in this tree
 * has ever needed a write as a non-EE0 execution environment, so the gate is a hard one:
 * a board that genuinely needs another EE must extend this gate, not bypass it. */
#ifndef DAGU_SPMI_V5_H
#define DAGU_SPMI_V5_H

#include "types.h"

/* types.h defines BOOL but deliberately not TRUE/FALSE, because EDK2 and IOKit both bring
 * their own. A host test includes neither, so fill them in only when nothing else has -- the
 * guards mean an EDK2 unit keeps EDK2's definitions and a kernel unit keeps IOKit's. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* ---- the four windows this board's device tree declares ----------------------------
 * Physical bases. Callers map them uncached themselves; this header only does address
 * arithmetic, so it stays usable from a host test with a fake register file. */
#define DAGU_SPMI_V5_CORE_BASE   0x0C440000ULL /* "core":   version, APID count, PPID->APID map */
#define DAGU_SPMI_V5_CORE_BYTES  0x00001100ULL /* 0x900 + 4*512 */
#define DAGU_SPMI_V5_CHNLS_BASE  0x0C600000ULL /* "chnls":  write/read-write channels, one per APID */
#define DAGU_SPMI_V5_CHNLS_BYTES 0x02000000ULL /* 0x10000 * 512 */
#define DAGU_SPMI_V5_OBSRVR_BASE 0x0E600000ULL /* "obsrvr": read-only observer channels */
/* One EE's observer block is 0x10000 bytes (0x80 per channel, 512 channels); the window
 * declares sixteen of them, so EE 0 lives in the first one. */
#define DAGU_SPMI_V5_OBSRVR_BYTES 0x00100000ULL
#define DAGU_SPMI_V5_CNFG_BASE   0x0C40A000ULL /* "cnfg":   per-APID ownership table (optional) */
#define DAGU_SPMI_V5_CNFG_BYTES  0x00026000ULL /* the ownership table itself is 0xF00 of it */

/* ---- execution environments ------------------------------------------------------- */
/* The EE XNU/this tree runs as, and the EE value the ownership table must return before
 * a write is legal. Both are 0 on this board (fdt.dts qcom,ee = <0>). */
#define DAGU_SPMI_V5_EE_AP        0U
#define DAGU_SPMI_V5_OWNER_AP     0U
/* INVALID_EE in the kernel: what to report when cnfg is absent or the APID never
 * resolved, so "owned by somebody else" is never confused with "cannot say". */
#define DAGU_SPMI_V5_OWNER_UNKNOWN 0xFFU

/* ---- "core" window (PMIC_ARB_VERSION, the APID count, the map) --------------------- */
#define DAGU_SPMI_V5_REG_VERSION  0x0000U /* PMIC_ARB_VERSION */
#define DAGU_SPMI_V5_REG_APID_CNT 0x0004U /* low 11 bits are the mapped-APID count */
/* v5 is [0x50000000, 0x70000000): the observer layout and the 27-bit command below
 * only hold for it, so a caller must check before trusting any offset in this header. */
#define DAGU_SPMI_V5_VERSION_V5_MIN 0x50000000U
#define DAGU_SPMI_V5_VERSION_V6_MIN 0x70000000U
/* PMIC_ARB_REG_CHNLn: 0x900 + 4*n (pmic_arb_apid_map_offset_v5). An entry of 0 means the
 * APID is unmapped; otherwise the PPID sits in bits 19:8 and BIT(24) marks the IRQ owner. */
#define DAGU_SPMI_V5_APID_MAP_BASE   0x0900U
#define DAGU_SPMI_V5_APID_MAP_STRIDE 0x0004U
#define DAGU_SPMI_V5_MAX_APIDS       512U  /* PMIC_ARB_MAX_PERIPHS */
#define DAGU_SPMI_V5_APID_COUNT_MASK 0x07FFU
/* 512 channels need nine address bits -- an eight-bit mask here would send APIDs 256..511
 * to the wrong channel. The stride helpers use this; it is not the kernel's APID register
 * field, which really is eight bits (PMIC_ARB_APID_MASK). */
#define DAGU_SPMI_V5_APID_STRIDE_MASK 0x000001FFU
/* The high byte of a peripheral's 16-bit address, i.e. the part a PPID carries. */
#define DAGU_SPMI_V5_PERIPH_HI_MASK 0x000000FFU
#define DAGU_SPMI_V5_APID_VALID      BIT(15) /* PMIC_ARB_APID_VALID, for callers keeping a cache */
#define DAGU_SPMI_V5_PPID_MASK       0x0FFFU /* PPID is 12 bits */
#define DAGU_SPMI_V5_PPID_SHIFT      8U
#define DAGU_SPMI_V5_PPID_IRQ_OWNER  BIT(24) /* PMIC_ARB_CHAN_IS_IRQ_OWNER */

/* ---- "cnfg" window: one ownership word per APID, and only bits 2:0 matter --------- */
#define DAGU_SPMI_V5_OWNERSHIP_BASE 0x0700U /* SPMI_OWNERSHIP_TABLE_REG(n) = 0x700 + 4*n */
#define DAGU_SPMI_V5_OWNER_EE_MASK  0x0007U /* SPMI_OWNERSHIP_PERIPH2OWNER(x) = x & 0x7 */

/* ---- channel geometry (pmic_arb_offset_v5) ---------------------------------------- */
/* Read/write channel of one APID inside "chnls". */
#define DAGU_SPMI_V5_CHNL_STRIDE    0x00010000U
/* Observer channel of one APID inside "obsrvr", per EE. */
#define DAGU_SPMI_V5_OBS_STRIDE     0x00000080U
#define DAGU_SPMI_V5_OBS_EE_STRIDE  0x00010000U

/* ---- per-channel registers (PMIC_ARB_*, identical in both windows) ---------------- */
#define DAGU_SPMI_V5_REG_CMD    0x00U
#define DAGU_SPMI_V5_REG_CONFIG 0x04U
#define DAGU_SPMI_V5_REG_STATUS 0x08U
#define DAGU_SPMI_V5_REG_WDATA0 0x10U
#define DAGU_SPMI_V5_REG_WDATA1 0x14U
#define DAGU_SPMI_V5_REG_RDATA0 0x18U
#define DAGU_SPMI_V5_REG_RDATA1 0x1CU

/* ---- command opcodes (enum pmic_arb_cmd_op_code) --------------------------------- */
/* Long transfers carry the register offset inside the command; the peripheral is
 * already selected by the channel, which is why fmt_cmd_v2 dropped the SID. */
#define DAGU_SPMI_V5_OP_EXT_WRITEL 0U
#define DAGU_SPMI_V5_OP_EXT_READL  1U

/* ---- command register layout (pmic_arb_fmt_cmd_v2) ------------------------------- */
#define DAGU_SPMI_V5_CMD_OPCODE_SHIFT 27U
#define DAGU_SPMI_V5_CMD_OPCODE_MASK  0x001FU
/* The register offset is eight bits: a PMIC peripheral has a 256-byte register space. */
#define DAGU_SPMI_V5_CMD_ADDR_SHIFT 4U
#define DAGU_SPMI_V5_CMD_ADDR_MASK  0x00FFU
/* Bits 2:0 hold byte count - 1. */
#define DAGU_SPMI_V5_CMD_BC_MASK    0x0007U
#define DAGU_SPMI_V5_MAX_TRANS_BYTES 8U /* PMIC_ARB_MAX_TRANS_BYTES */

/* ---- transaction status (enum pmic_arb_chnl_status) ------------------------------- */
#define DAGU_SPMI_V5_STATUS_DONE    BIT(0)
#define DAGU_SPMI_V5_STATUS_FAILURE BIT(1)
#define DAGU_SPMI_V5_STATUS_DENIED  BIT(2)
#define DAGU_SPMI_V5_STATUS_DROPPED BIT(3)
/* Any of the three error bits: DONE is still set, the transaction just did not happen. */
#define DAGU_SPMI_V5_STATUS_ERROR_MASK 0x0000000EU

/* PMIC_ARB_TIMEOUT_US, and the one-microsecond delay between polls. */
#define DAGU_SPMI_V5_MAX_POLLS  1000U
#define DAGU_SPMI_V5_POLL_DELAY 1U

/* Outcome of one byte transfer. The three bus errors keep the kernel's meanings
 * (DENIED -> -EPERM, FAILURE/DROPPED -> -EIO, TIMEOUT -> -ETIMEDOUT) because the bring-up
 * notes and the kernel log say "denied" and "dropped" for those two hardware answers. */
typedef enum DaguSpmiV5Status {
    DAGU_SPMI_V5_OK            = 0,
    DAGU_SPMI_V5_ERR_ARGUMENT  = -1, /* bad bus/pointer/APID: the caller's bug */
    DAGU_SPMI_V5_ERR_NO_APID   = -2, /* the PPID has no entry in this arbiter's map */
    DAGU_SPMI_V5_ERR_DENIED    = -3, /* STATUS bit 2: this EE may not touch that APID */
    DAGU_SPMI_V5_ERR_FAILURE   = -4, /* STATUS bit 1 */
    DAGU_SPMI_V5_ERR_DROPPED   = -5, /* STATUS bit 3 */
    DAGU_SPMI_V5_ERR_TIMEOUT   = -6, /* DONE never came */
    DAGU_SPMI_V5_ERR_NOT_OWNER = -7  /* refused by the write gate, no bus access made */
} DaguSpmiV5Status;

/* ---- pure encoders and decoders (no bus, no state) -------------------------------- */

/* Command word for one transaction: opcode in bits 31:27, register offset in 11:4, byte
 * count - 1 in bits 2:0. byteCount is the number of bytes (1..8); 0 is treated as one
 * byte because a zero-byte SPMI transfer does not exist, and anything past eight
 * saturates at the widest transfer the field can express.
 * The offset is masked to eight bits, exactly as pmic_arb_fmt_cmd_v2 does, so a caller
 * that passes a full 16-bit PMIC address still gets the register the peripheral sees. */
static inline UINT32 daguSpmiV5Cmd(UINT32 opcode, UINT32 regOffset, UINT32 byteCount)
{
    UINT32 bytes = byteCount;

    if (bytes == 0U) {
        bytes = 1U;
    }
    if (bytes > DAGU_SPMI_V5_MAX_TRANS_BYTES) {
        bytes = DAGU_SPMI_V5_MAX_TRANS_BYTES;
    }

    return ((opcode & DAGU_SPMI_V5_CMD_OPCODE_MASK) << DAGU_SPMI_V5_CMD_OPCODE_SHIFT) |
           ((regOffset & DAGU_SPMI_V5_CMD_ADDR_MASK) << DAGU_SPMI_V5_CMD_ADDR_SHIFT) |
           ((bytes - 1U) & DAGU_SPMI_V5_CMD_BC_MASK);
}

/* Read/write channel of one APID inside "chnls": 0x10000 * apid. */
static inline UINT32 daguSpmiV5ChannelOffset(UINT32 apid)
{
    return (apid & DAGU_SPMI_V5_APID_STRIDE_MASK) * DAGU_SPMI_V5_CHNL_STRIDE;
}

/* Observer channel of one APID inside "obsrvr": 0x10000 * ee + 0x80 * apid. Kept separate
 * from the write channel because v5 is exactly where the two layouts diverge. */
static inline UINT32 daguSpmiV5ObserverOffsetForEe(UINT32 apid, UINT32 ee)
{
    return (ee * DAGU_SPMI_V5_OBS_EE_STRIDE) +
           ((apid & DAGU_SPMI_V5_APID_STRIDE_MASK) * DAGU_SPMI_V5_OBS_STRIDE);
}

/* Observer channel of one APID inside "obsrvr", for EE 0 (the AP). */
static inline UINT32 daguSpmiV5ObserverOffset(UINT32 apid)
{
    return daguSpmiV5ObserverOffsetForEe(apid, DAGU_SPMI_V5_EE_AP);
}


/* Owning EE out of one cnfg ownership word: the low three bits, nothing else. */
static inline UINT32 daguSpmiV5DecodeOwnerEe(UINT32 cnfgValue)
{
    return cnfgValue & DAGU_SPMI_V5_OWNER_EE_MASK;
}

/* PPID of a peripheral: (sid << 8) | (peripheral address >> 8). This is the key every
 * caller searches the arbiter's map with -- smb5's CHGR at SID 2 / 0x1000 is PPID 0x210,
 * the PM8150 PON block at SID 0 / 0x800 is PPID 0x008. */
static inline UINT32 daguSpmiV5Ppid(UINT32 sid, UINT32 peripheralAddress)
{
    const UINT32 sidBits = (sid & 0x0FU) << DAGU_SPMI_V5_PPID_SHIFT;
    const UINT32 periphBits =
        (peripheralAddress >> DAGU_SPMI_V5_PPID_SHIFT) & DAGU_SPMI_V5_PERIPH_HI_MASK;

    return (sidBits | periphBits) & DAGU_SPMI_V5_PPID_MASK;
}

/* STATUS word -> outcome. Only a word with DONE set means the arbiter finished; a word
 * without DONE is "not finished yet", which for a caller that already stopped polling is
 * a timeout. The three error bits are ranked the way pmic_arb_wait_for_done ranks them,
 * so a log line names the same failure the kernel would.
 * Hot path: this is called once per transaction, after the poll loop, never inside it. */
static inline DaguSpmiV5Status daguSpmiV5DecodeStatus(UINT32 status)
{
    if ((status & DAGU_SPMI_V5_STATUS_DONE) == 0U) {
        return DAGU_SPMI_V5_ERR_TIMEOUT;
    }
    if ((status & DAGU_SPMI_V5_STATUS_DENIED) != 0U) {
        return DAGU_SPMI_V5_ERR_DENIED;
    }
    if ((status & DAGU_SPMI_V5_STATUS_FAILURE) != 0U) {
        return DAGU_SPMI_V5_ERR_FAILURE;
    }
    if ((status & DAGU_SPMI_V5_STATUS_DROPPED) != 0U) {
        return DAGU_SPMI_V5_ERR_DROPPED;
    }
    return DAGU_SPMI_V5_OK;
}

/* The 27-bit command and the 0x80-byte observer channel only hold for v5. */
static inline BOOL daguSpmiV5VersionSupported(UINT32 arbiterVersion)
{
    return ((arbiterVersion >= DAGU_SPMI_V5_VERSION_V5_MIN) &&
            (arbiterVersion < DAGU_SPMI_V5_VERSION_V6_MIN))
               ? TRUE
               : FALSE;
}

/* ---- the bus: four window bases plus the caller's MMIO primitives ---------------- */

/* read32/write32 reach one 32-bit register; udelay is how a poll waits; fence is called
 * after the command write (and, for a write, after the data hits the FIFO) so the posted
 * register write is visible to the arbiter before the first status poll -- the reference
 * board does OSSynchronizeIO() at exactly that point. Every callback takes the opaque
 * context so a caller can expose a window struct instead of a global. */
typedef UINT32 (*DaguSpmiV5Read32Fn)(VOID *context, ADDRESS address);
typedef VOID (*DaguSpmiV5Write32Fn)(VOID *context, ADDRESS address, UINT32 value);
typedef VOID (*DaguSpmiV5UDelayFn)(VOID *context, UINT32 microseconds);
typedef VOID (*DaguSpmiV5FenceFn)(VOID *context);

/* POD on purpose: the kernel archives must carry no static C++ constructor, so this is
 * an aggregate that is zeroed and then filled in place, never a class with an
 * initialiser. */
typedef struct DaguSpmiV5Bus {
    ADDRESS core;   /* "core"   window base */
    ADDRESS chnls;  /* "chnls"  window base; required for a write */
    ADDRESS obsrvr; /* "obsrvr" window base; required for a read */
    ADDRESS cnfg;   /* "cnfg"   window base, or 0 when the board did not declare one */

    DaguSpmiV5Read32Fn read32;
    DaguSpmiV5Write32Fn write32;
    DaguSpmiV5UDelayFn udelay; /* may be NULL: poll back to back */
    DaguSpmiV5FenceFn fence;   /* may be NULL on a coherent host test */
    VOID *context;

    /* The EE this caller runs as. 0 on this board; the write gate insists on it. */
    UINT32 ee;
    /* Mapped-APID count, from "core"+0x04. 0 means "not probed yet" and is read as
     * DAGU_SPMI_V5_MAX_APIDS, so an APID bound check never silently rejects everything. */
    UINT32 apidCount;
    /* Poll budget per transaction; 0 means DAGU_SPMI_V5_MAX_POLLS. */
    UINT32 maxPolls;

    /* Evidence from the last transfer. lastStatus is the raw STATUS word the poll loop
     * ended on, kept because "denied" and "timeout" look identical in a return value but
     * not in a log line. */
    DaguSpmiV5Status lastError;
    UINT32 lastStatus;
} DaguSpmiV5Bus;

/* Zero every field and give the defaults a fresh bus needs. Callers then set the four
 * window bases and the callbacks; nothing here allocates or touches hardware. */
static inline VOID daguSpmiV5BusReset(DaguSpmiV5Bus *bus)
{
    if (bus == NULL) {
        return;
    }
    bus->core = (ADDRESS)0;
    bus->chnls = (ADDRESS)0;
    bus->obsrvr = (ADDRESS)0;
    bus->cnfg = (ADDRESS)0;
    bus->read32 = NULL;
    bus->write32 = NULL;
    bus->udelay = NULL;
    bus->fence = NULL;
    bus->context = NULL;
    bus->ee = DAGU_SPMI_V5_EE_AP;
    bus->apidCount = 0U;
    bus->maxPolls = 0U;
    bus->lastError = DAGU_SPMI_V5_OK;
    bus->lastStatus = 0U;
}

/* How many APID entries a search may walk. */
static inline UINT32 daguSpmiV5ApidLimit(const DaguSpmiV5Bus *bus)
{
    if ((bus == NULL) || (bus->apidCount == 0U) || (bus->apidCount > DAGU_SPMI_V5_MAX_APIDS)) {
        return DAGU_SPMI_V5_MAX_APIDS;
    }
    return bus->apidCount;
}

/* A bus is usable for reads only when it has the window and both halves of the MMIO
 * pair: the read path writes the command and reads the status. */
static inline BOOL daguSpmiV5BusReady(const DaguSpmiV5Bus *bus, ADDRESS window)
{
    return ((bus != NULL) && (bus->read32 != NULL) && (bus->write32 != NULL) && (window != (ADDRESS)0))
               ? TRUE
               : FALSE;
}

/* Read arbiter version out of "core"+0x00 and report whether it is the v5 this header
 * describes. A caller that only wants the number can ignore the result. */
static inline BOOL daguSpmiV5ReadVersion(DaguSpmiV5Bus *bus, UINT32 *version)
{
    UINT32 value;

    if (version != NULL) {
        *version = 0U;
    }
    if ((bus == NULL) || (bus->read32 == NULL) || (bus->core == (ADDRESS)0)) {
        if (bus != NULL) {
            bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        }
        return FALSE;
    }

    value = bus->read32(bus->context, bus->core + (ADDRESS)DAGU_SPMI_V5_REG_VERSION);
    if (version != NULL) {
        *version = value;
    }
    if (!daguSpmiV5VersionSupported(value)) {
        bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        return FALSE;
    }
    bus->lastError = DAGU_SPMI_V5_OK;
    return TRUE;
}

/* Read and validate the mapped-APID count into the bus, so later APID bound checks use
 * the arbiter's own number instead of the 512-entry maximum. Refuses a count of 0 (no
 * peripheral mapped: nothing can resolve) or one past PMIC_ARB_MAX_PERIPHS (which would
 * walk past the "core" window). */
static inline BOOL daguSpmiV5RefreshApidCount(DaguSpmiV5Bus *bus)
{
    UINT32 count;

    if ((bus == NULL) || (bus->read32 == NULL) || (bus->core == (ADDRESS)0)) {
        if (bus != NULL) {
            bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        }
        return FALSE;
    }

    count = bus->read32(bus->context, bus->core + (ADDRESS)DAGU_SPMI_V5_REG_APID_CNT) &
            DAGU_SPMI_V5_APID_COUNT_MASK;
    if ((count == 0U) || (count > DAGU_SPMI_V5_MAX_APIDS)) {
        bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        return FALSE;
    }
    bus->apidCount = count;
    bus->lastError = DAGU_SPMI_V5_OK;
    return TRUE;
}

/* Resolve one PPID to an APID through the core's PPID->APID table, and report which EE the
 * cnfg ownership table says may write it (0 = this AP, 0xFF = cannot say).
 *
 * A PPID may be mapped to several APIDs, one per EE that may write it: the kernel's
 * pmic_arb_read_apid_map_v5 keeps the APID whose write_ee is its own. Same rule here -- the
 * first match is remembered, and a later entry owned by this EE wins immediately. Without
 * a cnfg window the first match is used, which is what the reference board does. */
static inline BOOL daguSpmiV5FindApid(DaguSpmiV5Bus *bus, UINT32 ppid, UINT32 *apid,
                                      UINT32 *ownerEe)
{
    UINT32 limit;
    UINT32 index;
    UINT32 firstApid = 0U;
    UINT32 firstOwner = DAGU_SPMI_V5_OWNER_UNKNOWN;
    BOOL have = FALSE;

    if (apid != NULL) {
        *apid = 0U;
    }
    if (ownerEe != NULL) {
        *ownerEe = DAGU_SPMI_V5_OWNER_UNKNOWN;
    }
    if ((bus == NULL) || (bus->read32 == NULL) || (bus->core == (ADDRESS)0) || (apid == NULL)) {
        if (bus != NULL) {
            bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        }
        return FALSE;
    }

    limit = daguSpmiV5ApidLimit(bus);
    for (index = 0U; index < limit; index++) {
        const ADDRESS mapAddress = bus->core + (ADDRESS)DAGU_SPMI_V5_APID_MAP_BASE +
                                   (ADDRESS)(DAGU_SPMI_V5_APID_MAP_STRIDE * index);
        const UINT32 entry = bus->read32(bus->context, mapAddress);
        UINT32 owner;

        if (entry == 0U) {
            continue; /* channel not mapped to any peripheral */
        }
        if (((entry >> DAGU_SPMI_V5_PPID_SHIFT) & DAGU_SPMI_V5_PPID_MASK) !=
            (ppid & DAGU_SPMI_V5_PPID_MASK)) {
            continue;
        }

        owner = (bus->cnfg != (ADDRESS)0)
                    ? daguSpmiV5DecodeOwnerEe(bus->read32(bus->context,
                                                         bus->cnfg +
                                                             (ADDRESS)(DAGU_SPMI_V5_OWNERSHIP_BASE +
                                                                       (DAGU_SPMI_V5_APID_MAP_STRIDE * index))))
                    : DAGU_SPMI_V5_OWNER_UNKNOWN;

        if (owner == bus->ee) {
            /* This EE owns the APID: the arbiter will serve reads, and a write is legal. */
            *apid = index;
            if (ownerEe != NULL) {
                *ownerEe = owner;
            }
            bus->lastError = DAGU_SPMI_V5_OK;
            return TRUE;
        }
        if (!have) {
            firstApid = index;
            firstOwner = owner;
            have = TRUE;
        }
    }

    if (!have) {
        bus->lastError = DAGU_SPMI_V5_ERR_NO_APID;
        return FALSE;
    }

    *apid = firstApid;
    if (ownerEe != NULL) {
        *ownerEe = firstOwner;
    }
    bus->lastError = DAGU_SPMI_V5_OK;
    return TRUE;
}

/* Poll STATUS until DONE, then rank the result. On failure lastError and lastStatus carry
 * why. Callers must not use this on a channel they have not just armed. */
static inline BOOL daguSpmiV5WaitDone(DaguSpmiV5Bus *bus, ADDRESS channel)
{
    const UINT32 polls =
        (bus->maxPolls != 0U) ? bus->maxPolls : (UINT32)DAGU_SPMI_V5_MAX_POLLS;
    UINT32 status = 0U;
    UINT32 poll;

    for (poll = 0U; poll < polls; poll++) {
        status = bus->read32(bus->context, channel + (ADDRESS)DAGU_SPMI_V5_REG_STATUS);
        if ((status & DAGU_SPMI_V5_STATUS_DONE) != 0U) {
            break;
        }
        if (bus->udelay != NULL) {
            bus->udelay(bus->context, DAGU_SPMI_V5_POLL_DELAY);
        }
    }

    bus->lastStatus = status;
    bus->lastError = daguSpmiV5DecodeStatus(status);
    return (bus->lastError == DAGU_SPMI_V5_OK) ? TRUE : FALSE;
}

/* One byte out of a PMIC register, through the APID's observer channel:
 *   obsrvr + 0x10000 * ee + 0x80 * apid
 * Sequence is the kernel's: arm the command, then poll STATUS for DONE, then take RDATA0.
 * Read-only, so there is no ownership gate -- an EE that does not own an APID can still
 * observe it, and that is exactly what the charger and PON readers rely on. */
static inline BOOL daguSpmiV5ReadByte(DaguSpmiV5Bus *bus, UINT32 apid, UINT32 regOffset,
                                      UINT8 *value)
{
    ADDRESS channel;

    if (value != NULL) {
        *value = 0U;
    }
    if (!daguSpmiV5BusReady(bus, (bus != NULL) ? bus->obsrvr : (ADDRESS)0) || (value == NULL)) {
        if (bus != NULL) {
            bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        }
        return FALSE;
    }
    if (apid >= daguSpmiV5ApidLimit(bus)) {
        bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        return FALSE;
    }

    channel = bus->obsrvr + (ADDRESS)daguSpmiV5ObserverOffsetForEe(apid, bus->ee);
    bus->write32(bus->context, channel + (ADDRESS)DAGU_SPMI_V5_REG_CMD,
                 daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, regOffset, 1U));
    if (bus->fence != NULL) {
        bus->fence(bus->context);
    }
    if (!daguSpmiV5WaitDone(bus, channel)) {
        return FALSE;
    }

    /* One byte lives in the low eight bits of RDATA0; the upper bits belong to the next
     * three bytes of a longer transfer and must not leak into the answer. */
    *value = (UINT8)(bus->read32(bus->context, channel + (ADDRESS)DAGU_SPMI_V5_REG_RDATA0) & 0xFFU);
    bus->lastError = DAGU_SPMI_V5_OK;
    return TRUE;
}

/* One byte into a PMIC register, through the APID's read/write channel:
 *   chnls + 0x10000 * apid
 *
 * HARD GATE: refused unless ownerEe is EE 0 and this bus runs as EE 0. The arbiter applies
 * the same rule (write_ee == ee) and answers DENIED otherwise, but refusing here means a
 * caller that mis-resolved a PPID cannot even put a byte into the FIFO. No register is
 * touched before the gate passes -- a refused write leaves the bus exactly as it was.
 *
 * Order matters and is the kernel's: the data goes into WDATA0 first, and the command
 * write is what starts the transaction. */
static inline BOOL daguSpmiV5WriteByte(DaguSpmiV5Bus *bus, UINT32 apid, UINT32 ownerEe,
                                       UINT32 regOffset, UINT8 value)
{
    ADDRESS channel;

    if (!daguSpmiV5BusReady(bus, (bus != NULL) ? bus->chnls : (ADDRESS)0)) {
        if (bus != NULL) {
            bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        }
        return FALSE;
    }
    if ((ownerEe != DAGU_SPMI_V5_OWNER_AP) || (bus->ee != DAGU_SPMI_V5_EE_AP)) {
        bus->lastError = DAGU_SPMI_V5_ERR_NOT_OWNER;
        return FALSE;
    }
    if (apid >= daguSpmiV5ApidLimit(bus)) {
        bus->lastError = DAGU_SPMI_V5_ERR_ARGUMENT;
        return FALSE;
    }

    channel = bus->chnls + (ADDRESS)daguSpmiV5ChannelOffset(apid);
    bus->write32(bus->context, channel + (ADDRESS)DAGU_SPMI_V5_REG_WDATA0, (UINT32)value);
    if (bus->fence != NULL) {
        bus->fence(bus->context);
    }
    bus->write32(bus->context, channel + (ADDRESS)DAGU_SPMI_V5_REG_CMD,
                 daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_WRITEL, regOffset, 1U));
    if (bus->fence != NULL) {
        bus->fence(bus->context);
    }
    if (!daguSpmiV5WaitDone(bus, channel)) {
        return FALSE;
    }

    bus->lastError = DAGU_SPMI_V5_OK;
    return TRUE;
}

#endif /* DAGU_SPMI_V5_H */
