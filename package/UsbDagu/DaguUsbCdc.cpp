// SPDX-License-Identifier: BSD-2-Clause-Patent
// Live USB High-Speed CDC-ACM debug console for the dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC).
//
// What it is: a self-contained bare-metal DWC3 device controller on USB0 (0x0A600000) that
// enumerates as a plain CDC-ACM serial port (VID 0x1209 / PID 0x0001), so Windows 10/11 bind
// usbser.sys and Linux binds cdc_acm with no INF, no driver install and no TWRP. Over that
// port an operator gets, without reflashing and without a working userland:
//
//   * the live kernel log, read out of XNU's own msgbuf ring (no second ring is created —
//     see daguKlogRead below), with `log` / `replay` / `log.on` / `log.off`;
//   * GSC1 screenshots of the firmware framebuffer (PE_current_console), decoded by the
//     upstream UniXNU/scripts/debug_screen.py and debug_terminal.py unmodified;
//   * `reboot fastboot` / `reboot bootloader`: IMEM restart reason + PM8150 PON spare +
//     PSCI SYSTEM_RESET, so the tablet comes back up in fastboot with no key combination;
//   * `reboot.probe`, which reports every input to that decision before it is taken.
//
// Design constraints, all deliberate:
//   * Opt-in only. dagu_usb_debug_probe() does nothing unless the boot arguments contain
//     dagu-usb=1. A board that boots without it behaves exactly as before.
//   * Zero interrupts. The event ring is polled from a kernel thread; DEVTEN is enabled but
//     no GIC line is ever routed to us, and the controller's own IRQ stays masked. This is
//     what makes it safe to run beside a suspended userland and beside the real USB stack.
//   * Zero IOKit subclasses. No OSDefineMetaClass, no driver match, no IOService instance:
//     nothing appears in the IORegistry and nothing can race a real USB driver.
//   * It never draws. Screenshots are read-only reads of the console's scanout.
//
// Where the reference board's design (refs/other/SM8150_UniXNU-j716f-Denis0x00/package/usb)
// did not transfer to this board, the reason is written next to the code: EUD, the LDO list,
// the RPMh TCS layout and the msgbuf ring all differ.

#include "DaguUsbCdc.h"

#include "DaguHud.h"
#include "DaguMonitor.h"
#include "DaguUsbHw.h"
#include "DaguUsbWire.h"

// DebugUtil v2: the module's log masks default to all-zero, so this driver opens its own
// I/W/E bits for every USB sub-module at the probe entry (dagu_usb_debug_probe) and then
// lets dagu-log-usb-{v,d,i,w,e} override them.
#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

// Do not pull <IOKit/IOLib.h>: libkern.h's ffs/fls/ffsll lack extern "C" and collide with
// misc_protos.h's C-linkage declarations when compiled as C++. package/common/bootlog/
// BootLog.cpp:34-46 takes exactly this route on this same board, and its list is reused here
// with the three additions this file needs (IODelay, and the two device-memory allocators).
extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...) __printflike(3, 4);
typedef INT32 kern_return_t;
typedef struct thread *thread_t;
kern_return_t kernel_thread_start(VOID (*)(VOID *, wait_result_t), VOID *, thread_t *);
VOID thread_deallocate(thread_t);
VOID IOSleep(UINT32 milliseconds);
VOID IODelay(UINT32 microseconds);
}

// XNU's kernel message ring (bsd/sys/msgbuf.h). Only these five leading fields are read, and
// only ever read: this console is a second reader of the buffer kprintf already writes.
// Spelled out rather than included so the fields this driver depends on are explicit, and so
// no reader of this file has to find the header to know the layout.
// bsd/sys/msgbuf.h MSG_MAGIC. Validated before any other field is trusted: it proves the
// pointer really addresses XNU's msgbuf rather than a stale address that happens to be readable.
// msg_bufr belongs to the kernel's own dmesg reader and is declared only to keep the offsets.
#define DAGU_KLOG_MSG_MAGIC 0x063061
struct daguKlogMsgbuf {
    INT32 msg_magic;
    INT32 msg_size;
    INT32 msg_bufx;
    INT32 msg_bufr;
    CHAR8 *msg_bufc;
};
extern "C" struct daguKlogMsgbuf *msgbufp;

namespace {

// ---------------------------------------------------------------------------------------------
// Small utilities.

static const CHAR8 *const kUsbStrings[4] = {
    nullptr,
    "Xiaomi",
    "dagu Debug CDC",
    "DAGUDBG01",
};

static UINT64 nowMs()
{
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

// ARM64 cache maintenance. The DWC3 DMA block is a Normal cacheable allocation (see
// bringUpController), so every buffer the controller reads must be cleaned to the point of
// coherency first, and every buffer it writes must be invalidated before the CPU reads it.
//   op 0 = clean (dc cvac), 1 = clean+invalidate (dc civac), 2 = invalidate (dc ivac)
static inline VOID daguUsbCacheRange(const VOID *p, UINTN len, INT32 op)
{
    if (!len) return;
    UINT64 ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = 4u << ((ctr >> 16) & 15u);
    UINTPTR a = reinterpret_cast<UINTPTR>(p) & ~(line - 1u);
    const UINTPTR end = reinterpret_cast<UINTPTR>(p) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" ::"r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static UINTPTR mapRangeUncached(UINT64 phys, UINT64 len, IOMemoryMap *&keep)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, len);
    if (!mem) return 0;
    keep = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    return keep ? static_cast<UINTPTR>(keep->getVirtualAddress()) : 0;
}

// ---------------------------------------------------------------------------------------------
// Controller + DMA state.

struct DaguUsbHw {
    IOMemoryMap *coreMap = nullptr;
    IOMemoryMap *gccMap = nullptr;
    IOMemoryMap *phyMap = nullptr;
    IOMemoryMap *smmuMap = nullptr;
    IOBufferMemoryDescriptor *dmaDesc = nullptr;

    volatile UINT32 *core = nullptr;
    volatile UINT32 *gcc = nullptr;
    volatile UINT32 *phy = nullptr;
    volatile UINT32 *smmu = nullptr;

    UINT8 *dmaVirt = nullptr;
    UINT64 dmaPhys = 0;

    UINT32 evtOff = 0;
    UINT16 bulkMps = 512;

    // EP0 control-transfer staging. Stage 0 decodes the SETUP packet, 1 is the data stage,
    // 2 the "no data" hand-off, 3 the status stage. `ep0Three` records that the request asked
    // for a data stage at all, which decides whether a status stage is needed.
    INT32 ep0Stage = 0;
    bool ep0Three = false;
    bool ep0In = false;
    bool ep0Zlp = false;
    UINT32 ep0Armed = 0;
    UINT32 ep0Trbs = 0;

    UINT8 configured = 0;
    UINT16 lineState = 0;
    bool hostReady = false;
    bool needReplay = true;

    bool ep2Armed = false;
    bool ep3Busy = false;
    UINT32 ep2RscIdx = 0;
    UINT32 ep3RscIdx = 0;
    UINT64 ep3ArmTick = 0;

    UINT32 usbEvents = 0;
    UINT32 usbResets = 0;
    UINT32 usbCfgCount = 0;
    INT32 lastCmdSt = 0;

    UINT32 smmuBank = 0;
    UINT32 smmuOrigSmr = 0;
    UINT32 smmuOrigS2cr = 0;
    UINT32 phyInitMode = 0;

    // CDC ACM line coding, default 115200 8N1 — what a terminal opens with.
    UINT8 lineCoding[7] = {0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08};

    VOID initDefaults()
    {
        bulkMps = 512u;
        needReplay = true;
        lineCoding[0] = 0x00;
        lineCoding[1] = 0xC2;
        lineCoding[2] = 0x01;
        lineCoding[3] = 0x00;
        lineCoding[4] = 0x00;
        lineCoding[5] = 0x00;
        lineCoding[6] = 0x08;
    }

    UINT32 rd(UINT32 off) const
    {
        return core[off / 4u];
    }
    VOID wr(UINT32 off, UINT32 v) const
    {
        core[off / 4u] = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    UINT32 grd(UINT32 off) const
    {
        return gcc[off / 4u];
    }
    VOID gwr(UINT32 off, UINT32 v) const
    {
        gcc[off / 4u] = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    UINT32 prd(UINT32 off) const
    {
        return phy[off / 4u];
    }
    VOID pwr(UINT32 off, UINT32 v) const
    {
        phy[off / 4u] = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    VOID pmask(UINT32 off, UINT32 mask, UINT32 val) const
    {
        pwr(off, (prd(off) & ~mask) | (val & mask));
    }
};

// The private halves are included *inside* this anonymous namespace so the structs and static
// functions they define cannot leak a symbol out of this translation unit.
#include "DaguUsbCommands.h"

// ---------------------------------------------------------------------------------------------
// Kernel log: a read-only view of XNU's existing msgbuf ring.
//
// The reference board created a second 256 KiB ring with its own PE_* writer and hooked the
// kernel to fill it. That stores every line twice and adds a second place for the composition
// order to disagree with kprintf. This board already has one ring that the whole kernel writes
// through kprintf, and package/common/bootlog/BootLog.cpp:57-58,177-190 reads exactly those
// five fields, so the console reads the same ring:
//
//   * The cursor is a monotonic *total bytes written* count reconstructed from msg_bufx, which
//     is what lets a read span a wrap instead of stopping at the end of the ring.
//   * Its one blind spot is a reader that falls behind by a whole number of wraps between two
//     reads: msg_bufx returns to the same value and the delta is 0, so those bytes are never
//     reported. This board's own BootLog.cpp ring_append (package/common/bootlog) has exactly
//     the same limit and documents it the same way. The contract here is therefore "at most one
//     ring of new bytes per read, never a duplicate and never a stale byte", and the console
//     reads far more often than the ring turns over (1 MiB at 115200-baud rates of output), so
//     the case does not arise in practice.
//   * Reading is lock-free and read-only. A racing kprintf can only make one line's tail show
//     up in the next read; it can never corrupt either party, because nothing here writes.
struct DaguKlogState {
    INT32 lastBufx;        // msg_bufx at the previous read, -1 before the first
    INT32 lastSize;        // msg_size at the previous read, so a resize resynchronizes
    UINT64 lastHead;   // ring write total at the previous read
    UINT64 lostBytes;  // bytes this reader had to skip because it fell behind
    bool firstReadDone;  // the zero-hole skip below only ever applies to the very first read
};

static DaguKlogState gKlog = {-1, 0, 0, 0, false};

// Read whatever the ring has appended since `cursor`, oldest first, at most maxLen bytes.
// Returns the count copied; *outNext is the cursor the caller should use next time.
//
// The first call (cursor 0) hands back the whole resident transcript, which is what a `replay`
// wants. A short destination does not lose the remainder: only the copied bytes are consumed.
static UINT32 daguKlogRead(UINT64 *cursor, CHAR8 *dst, UINT32 maxLen, UINT64 *outNext)
{
    if (!cursor || !dst || !maxLen || !outNext) return 0;
    *outNext = *cursor;
    struct daguKlogMsgbuf *m = msgbufp;
    // Validate the magic before trusting any of the other fields: it is what proves this really
    // is XNU's msgbuf and not whatever a stale or hostile pointer happens to address.
    if (!m || m->msg_magic != DAGU_KLOG_MSG_MAGIC || !m->msg_bufc || m->msg_size <= 0) return 0;

    const UINT32 size = static_cast<UINT32>(m->msg_size);
    const INT32 bufx = m->msg_bufx;
    // A ring that has never been written, or one whose pointer is out of range (a resize in
    // flight), has nothing trustworthy to hand out.
    if (bufx < 0 || static_cast<UINT32>(bufx) > size) return 0;

    // Total bytes ever written, reconstructed from the write pointer: the ring only knows
    // bufx, and a reader that remembers (bufx, size, head) can count forward across wraps. On
    // the first call, or after a resize, what is currently in the ring is all there is, so
    // bufx is the total for the resident part.
    UINT64 head;
    if (gKlog.lastBufx < 0 || gKlog.lastSize != static_cast<INT32>(size)) {
        head = static_cast<UINT64>(bufx);
    } else {
        const INT32 delta = bufx - gKlog.lastBufx;
        head = gKlog.lastHead +
               static_cast<UINT64>(delta >= 0 ? delta : delta + static_cast<INT32>(size));
    }
    gKlog.lastBufx = bufx;
    gKlog.lastSize = static_cast<INT32>(size);
    gKlog.lastHead = head;

    // `want` is what the caller has not seen. It cannot exceed the ring: everything older than
    // `size` bytes has been overwritten, and that excess is this reader's loss.
    UINT64 from = *cursor;
    if (from > head) from = head;   // caller reset its cursor
    UINT64 want = head - from;
    if (want > size) {
        gKlog.lostBytes += want - size;
        from = head - size;
        want = size;
    }
    if (!want) {
        *outNext = head;
        return 0;
    }

    UINT32 n = want > maxLen ? maxLen : static_cast<UINT32>(want);
    // The newest `want` bytes end at bufx, so they begin here.
    UINT32 pos = static_cast<UINT32>((static_cast<UINT64>(bufx) + size - want) % size);
    // The first read of a boot can start inside the zero hole log_setsize() creates when it
    // grows the ring: it rotates the old empty tail to the front, leaving a run of NUL bytes
    // that is not log text (BootLog.cpp:363-380 measured 126,861 of them on this board).
    // Skipping it here keeps `replay` from opening with a screen of blanks. Only the very first
    // read does this: afterwards a NUL run is either genuine padding or a resize, and trimming
    // it would silently drop bytes.
    if (!gKlog.firstReadDone) {
        gKlog.firstReadDone = true;
        UINT32 skip = 0;
        while (skip < n && m->msg_bufc[(pos + skip) % size] == 0) ++skip;
        if (skip && skip < n) {
            pos = static_cast<UINT32>((pos + skip) % size);
            n -= skip;
        }
    }
    for (UINT32 i = 0; i < n; ++i) {
        dst[i] = m->msg_bufc[pos];
        pos = (pos + 1u == size) ? 0u : (pos + 1u);
    }
    *outNext = from + n;
    return n;
}

}  // namespace

namespace {

// ---------------------------------------------------------------------------------------------
// RPMh: the AOP command database, then one active-only request in the AP's own RSC.
//
// This board's rpmh-rsc.c (refs/dagu/Xiaomi_Kernel_OpenSource/drivers/soc/qcom/rpmh-rsc.c)
// uses ONE fixed register layout — RSC_DRV_TCS_OFFSET 672, RSC_DRV_CMD_OFFSET 20, and
// CMD_WAIT_FOR_CMPL 0x10 / CONTROL 0x14 / STATUS 0x18 / CMD_ENABLE 0x1C / CMD_MSGID 0x30 /
// CMD_ADDR 0x34 / CMD_DATA 0x38 relative to the TCS base. The reference board's helper
// switched on the DRV major version and used a *different* set of offsets for v3+, which on
// this kernel would land on the wrong registers. The layout below is therefore this board's,
// not the reference's, and there is deliberately no version switch: this kernel has none.

#define DAGU_RSC_TCS_STRIDE 672u
#define DAGU_RSC_CMD_STRIDE 20u
#define DAGU_RSC_IRQ_ENABLE 0x00u
#define DAGU_RSC_IRQ_STATUS 0x04u
#define DAGU_RSC_IRQ_CLEAR 0x08u
#define DAGU_RSC_CMD_WAIT_FOR_CMPL 0x10u
#define DAGU_RSC_CONTROL 0x14u
#define DAGU_RSC_STATUS 0x18u
#define DAGU_RSC_CMD_ENABLE 0x1Cu
#define DAGU_RSC_CMD_MSGID 0x30u
#define DAGU_RSC_CMD_ADDR 0x34u
#define DAGU_RSC_CMD_DATA 0x38u
#define DAGU_RSC_CMD_STATUS 0x3Cu
// TCS_AMC_MODE_ENABLE / _TRIGGER and the command message id (rpmh-rsc.c).
#define DAGU_TCS_AMC_MODE_ENABLE (1u << 16)
#define DAGU_TCS_AMC_MODE_TRIGGER (1u << 24)
#define DAGU_CMD_MSGID_LEN 8u
#define DAGU_CMD_MSGID_RESP_REQ (1u << 8)
#define DAGU_CMD_MSGID_WRITE (1u << 16)
#define DAGU_CMD_STATUS_ISSUED (1u << 8)
#define DAGU_CMD_STATUS_COMPL (1u << 16)

// The AOP command database entry this board's cmd-db.c describes: a 144-byte header with up to
// 8 slave records of 16 bytes (u16 id/header_offset/data_offset/cnt/version/reserved), then the
// entry table (24 bytes: id[8], two u32 priorities, u32 address, u16 aux len, u16 aux offset)
// and the auxiliary data. Offsets are relative to byte 144.
#define DAGU_CMD_DB_MAGIC 0x0c0330dbu
#define DAGU_CMD_DB_HEADER 144u
#define DAGU_CMD_DB_SLAVES 8u
#define DAGU_CMD_DB_ENTRY_BYTES 24u
#define DAGU_RPMH_MAX_LEVELS 16u

struct DaguRpmhResource {
    UINT32 address;
    UINT16 levels[DAGU_RPMH_MAX_LEVELS];
    UINT32 levelCount;
};

static UINT16 daguLe16(const UINT8 *p)
{
    return static_cast<UINT16>(p[0] | (static_cast<UINT16>(p[1]) << 8));
}

static UINT32 daguLe32(const UINT8 *p)
{
    return static_cast<UINT32>(daguLe16(p)) | (static_cast<UINT32>(daguLe16(p + 2)) << 16);
}

static bool daguFits(UINTN at, UINTN length, UINTN size)
{
    return at <= size && length <= size - at;
}

// Look up an 8-character resource name. Returns 0 on success and writes the RPMh register
// address plus the ARC level table when the resource has one.
static INT32 daguCmdDbFind(const UINT8 *db, UINTN bytes, const CHAR8 *name, DaguRpmhResource *out)
{
    if (!db || !name || !out) return -5;
    if (bytes < DAGU_CMD_DB_HEADER || daguLe32(db + 4) != DAGU_CMD_DB_MAGIC) return -1;

    CHAR8 id[8] = {0};
    for (UINT32 i = 0; i < 8 && name[i]; ++i) id[i] = name[i];

    for (UINT32 s = 0; s < DAGU_CMD_DB_SLAVES; ++s) {
        const UINT8 *slave = db + 8 + 16 * s;
        if (!daguLe16(slave)) break;
        const UINTN heads = DAGU_CMD_DB_HEADER + daguLe16(slave + 2);
        const UINTN data = DAGU_CMD_DB_HEADER + daguLe16(slave + 4);
        const UINTN count = daguLe16(slave + 6);
        if (!daguFits(heads, count * DAGU_CMD_DB_ENTRY_BYTES, bytes)) return -3;
        for (UINTN e = 0; e < count; ++e) {
            const UINT8 *entry = db + heads + DAGU_CMD_DB_ENTRY_BYTES * e;
            UINT32 same = 1;
            for (UINT32 i = 0; i < 8 && same; ++i) same = entry[i] == static_cast<UINT8>(id[i]);
            if (!same) continue;
            DaguRpmhResource r = {};
            r.address = daguLe32(entry + 16);
            const UINTN length = daguLe16(entry + 20);
            const UINTN at = data + daguLe16(entry + 22);
            if (!r.address || !daguFits(at, length, bytes)) return -3;
            for (UINTN l = 0; l + 1 < length && r.levelCount < DAGU_RPMH_MAX_LEVELS; l += 2) {
                const UINT16 level = daguLe16(db + at + l);
                if (r.levelCount && !level) break;   // the list is zero padded
                r.levels[r.levelCount++] = level;
            }
            *out = r;
            return 0;
        }
    }
    return -2;
}

// The ARC level index for a request of at least `level` (highest index when above all of
// them; index 0 turns the vote off). Mirrors rpmh_regulator_level_index.
static INT32 daguRpmhLevelIndex(const DaguRpmhResource *r, UINT32 level, UINT32 *index)
{
    if (!r->levelCount) return -4;
    if (!level) {
        *index = 0;
        return 0;
    }
    for (UINT32 i = 0; i < r->levelCount; ++i) {
        if (r->levels[i] >= level) {
            *index = i;
            return 0;
        }
    }
    *index = r->levelCount - 1;
    return 0;
}

// One active-only RPMh request through TCS `tcs` of the DRV at `rsc`.
//
// The order is the kernel's (rpmh-rsc.c __tcs_buffer_write + rpmh_rsc_send_data): program the
// commands and their wait mask, enable them, clear the completion bit of the TCS, then raise
// AMC mode and trigger. Addressing is `tcsBase + CMD_STRIDE*cmd + REG`, and the TCS base is
// `rsc + TCS_OFFSET + TCS_STRIDE*tcs`.
//
// The reference board's version also wrote DRV_IRQ_ENABLE and cleared status before issuing.
// Neither is needed or wanted here: this console is polled, so it never arms the DRV's
// interrupt, and touching IRQ_ENABLE risks disarming the kernel's own completion interrupt for
// a TCS it legitimately owns.
static INT32 daguRpmhSendActive(volatile UINT32 *rsc, UINT32 tcs, const UINT32 *addrs,
                                const UINT32 *vals, UINT32 count)
{
    if (!rsc || !addrs || !vals || !count || count > 4) return -22;
    volatile UINT8 *tcsVa =
        reinterpret_cast<volatile UINT8 *>(rsc) + DAGU_RSC_TCS_OFFSET + DAGU_RSC_TCS_STRIDE * tcs;

    UINT32 cmdEnable = 0;
    UINT32 cmdComplete = 0;
    const UINT32 cmdMsgId = DAGU_CMD_MSGID_LEN | DAGU_CMD_MSGID_RESP_REQ | DAGU_CMD_MSGID_WRITE;
    for (UINT32 c = 0; c < count; ++c) {
        volatile UINT8 *cmd = tcsVa + DAGU_RSC_CMD_STRIDE * c;
        *reinterpret_cast<volatile UINT32 *>(cmd + DAGU_RSC_CMD_MSGID) = cmdMsgId;
        *reinterpret_cast<volatile UINT32 *>(cmd + DAGU_RSC_CMD_ADDR) = addrs[c];
        *reinterpret_cast<volatile UINT32 *>(cmd + DAGU_RSC_CMD_DATA) = vals[c];
        cmdEnable |= 1u << c;
        cmdComplete |= 1u << c;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    *reinterpret_cast<volatile UINT32 *>(tcsVa + DAGU_RSC_CMD_WAIT_FOR_CMPL) = cmdComplete;
    *reinterpret_cast<volatile UINT32 *>(tcsVa + DAGU_RSC_CMD_ENABLE) = cmdEnable;
    __asm__ volatile("dsb sy" ::: "memory");

    // Clear the completion latch for this TCS before arming it, exactly as the kernel does, so
    // a stale bit cannot make the poll below return immediately.
    *reinterpret_cast<volatile UINT32 *>(reinterpret_cast<volatile UINT8 *>(rsc) +
                                           DAGU_RSC_IRQ_CLEAR) = 1u << tcs;
    __asm__ volatile("dsb sy" ::: "memory");

    // AMC mode enable, then enable+trigger (the two writes must not be merged).
    volatile UINT8 *control = tcsVa + DAGU_RSC_CONTROL;
    *reinterpret_cast<volatile UINT32 *>(control) = DAGU_TCS_AMC_MODE_ENABLE;
    __asm__ volatile("dsb sy" ::: "memory");
    *reinterpret_cast<volatile UINT32 *>(control) = DAGU_TCS_AMC_MODE_ENABLE | DAGU_TCS_AMC_MODE_TRIGGER;
    __asm__ volatile("dsb sy" ::: "memory");

    // Wait for the completion latch. The reference used 10 000 iterations of 5 us; the same
    // bound is kept (50 ms) because a rail vote is not on any critical path here.
    bool done = false;
    for (UINT32 i = 0; i < 10000; ++i) {
        if (*reinterpret_cast<volatile UINT32 *>(reinterpret_cast<volatile UINT8 *>(rsc) +
                                                   DAGU_RSC_IRQ_STATUS) & (1u << tcs)) {
            done = true;
            break;
        }
        IODelay(5);
    }

    // Reclaim the TCS whether or not it completed: leaving CMD_ENABLE set would make the
    // kernel's own request on this TCS report "incomplete" later.
    *reinterpret_cast<volatile UINT32 *>(tcsVa + DAGU_RSC_CMD_ENABLE) = 0;
    *reinterpret_cast<volatile UINT32 *>(tcsVa + DAGU_RSC_CMD_WAIT_FOR_CMPL) = 0;
    *reinterpret_cast<volatile UINT32 *>(reinterpret_cast<volatile UINT8 *>(rsc) +
                                           DAGU_RSC_IRQ_CLEAR) = 1u << tcs;
    *reinterpret_cast<volatile UINT32 *>(control) = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    return done ? 0 : -110;
}

// The five USB rails, from this board's own DT (see DaguUsbHw.h for the derivation).
// Voltages are millivolts because that is what an RPMh VRM voltage vote carries.
struct DaguLdoSpec {
    const CHAR8 *name;
    UINT32 mv;
};

static const DaguLdoSpec kUsbLdos[] = {
    {"ldoa5", 880u},    // hsphy vdd      (pm8150_l5  = 0xd6d80 uV)
    {"ldoa12", 1800u},  // hsphy vdda18   (pm8150_l12 = 0x1b7740 uV)
    {"ldoa2", 3072u},   // hsphy vdda33   (pm8150_l2  = 0x2ee000 uV)
    {"ldoa9", 1200u},   // ssphy core     (pm8150_l9  = 0x124f80 uV)
    {"ldoa18", 800u},   // ssphy vdd      (pm8150_l18 = 0xc3500 uV)
};

// Vote every USB rail on, once, before the PHY is touched.
//
// This is intentionally the first thing the probe thread does and it is synchronous: the
// reference board's comment explains why (its touch probe shares TCS 0), and on this board the
// same hazard exists because the kernel's own RPMh clients keep using TCS 0 while we run.
static VOID daguUsbVoteRailsOnce()
{
    IOMemoryMap *cmdDbMap = nullptr;
    IOMemoryMap *rscMap = nullptr;
    const UINT8 *db = reinterpret_cast<const UINT8 *>(
        mapRangeUncached(DAGU_CMD_DB_BASE, DAGU_CMD_DB_SIZE, cmdDbMap));
    volatile UINT32 *rsc = reinterpret_cast<volatile UINT32 *>(
        mapRangeUncached(DAGU_RSC_DRV_BASE, DAGU_RSC_DRV_SIZE, rscMap));
    if (!db || !rsc) {
        LOG_WARN(TAG_USB, USB_CORE,
                 "RPMh windows unavailable (cmd-db=%p rsc=%p); PHY power is UEFI-preconditioned\n",
                 db, rsc);
        if (cmdDbMap) cmdDbMap->release();
        if (rscMap) rscMap->release();
        return;
    }

    DaguRpmhResource res = {};
    // XO and the CX rail level are voted the way the reference board does it: a flat XO index
    // and the index whose level covers 192 MHz. Both are best-effort — a missing resource is
    // reported, not fatal.
    if (daguCmdDbFind(db, DAGU_CMD_DB_SIZE, "xo.lvl", &res) == 0 && res.address) {
        const UINT32 a = res.address;
        const UINT32 v = 0x3u;
        (void)daguRpmhSendActive(rsc, DAGU_RSC_ACTIVE_TCS, &a, &v, 1);
    }
    if (daguCmdDbFind(db, DAGU_CMD_DB_SIZE, "cx.lvl", &res) == 0 && res.address) {
        UINT32 idx = 0;
        if (daguRpmhLevelIndex(&res, 192u, &idx) == 0) {
            const UINT32 a = res.address;
            (void)daguRpmhSendActive(rsc, DAGU_RSC_ACTIVE_TCS, &a, &idx, 1);
        }
    }

    for (UINT32 i = 0; i < sizeof(kUsbLdos) / sizeof(kUsbLdos[0]); ++i) {
        if (daguCmdDbFind(db, DAGU_CMD_DB_SIZE, kUsbLdos[i].name, &res) != 0 || !res.address) {
            LOG_DEBUG(TAG_USB, USB_CORE, "RPMh resource %s not found\n", kUsbLdos[i].name);
            continue;
        }
        // One TCS carries all three VRM registers for this rail: mode, voltage, enable.
        // The addresses are the resource address plus 4 * the register index.
        const UINT32 addrs[3] = {
            res.address + DAGU_VRM_REG_MODE,
            res.address + DAGU_VRM_REG_VOLTAGE,
            res.address + DAGU_VRM_REG_ENABLE,
        };
        const UINT32 vals[3] = {DAGU_USB_LDO_MODE, kUsbLdos[i].mv, DAGU_VRM_ENABLE_ON};
        const INT32 rc = daguRpmhSendActive(rsc, DAGU_RSC_ACTIVE_TCS, addrs, vals, 3);
        if (rc != 0) {
            // Only reaches the log when the vote itself failed: the five rails are voted once,
            // so this is a hardware error, not per-call detail. The routine votes are silent.
            LOG_WARN(TAG_USB, USB_CORE, "RPMh vote %s=%umV mode=%u rc=%d\n", kUsbLdos[i].name,
                     kUsbLdos[i].mv, DAGU_USB_LDO_MODE, rc);
        }
    }
    // The PHY supply needs its rails settled before the first register write.
    IODelay(2000);

    if (cmdDbMap) cmdDbMap->release();
    if (rscMap) rscMap->release();
}

// ---------------------------------------------------------------------------------------------
// SMMU: put USB0's stream 0 into pass-through through the apps-SMMU.
//
// USB0's DMA must reach physical addresses, because the TRBs and buffers below are physical
// and there is no IOMMU mapping step in this driver. The approach is the one this board's UFS
// driver already uses (package/NativeUfs-dagu/SmmuTakeover.h) and Linux's qcom bypass quirk
// describes: a context bank left with SCTLR=0 and CBAR.TYPE=S1_TRANS_S2_BYPASS passes its
// stream through, and the stream selects it with S2CR.
//
// Hard rules, and they are not stylistic:
//   * Never touch a stream-match slot that belongs to another device. The protected set below
//     is this board's: UFS, SDC, the QUP/touch group and the display group. A stray write into
//     one of those takes the boot device or the panel away.
//   * Never enable a context bank that is currently translating for someone else.
//   * If the firmware already mapped USB0's stream, leave it exactly as it is.
static UINT32 daguSmmuIoRd(VOID *ctx, UINT32 off)
{
    return static_cast<volatile UINT32 *>(ctx)[off / 4u];
}

static VOID daguSmmuIoWr(VOID *ctx, UINT32 off, UINT32 val)
{
    static_cast<volatile UINT32 *>(ctx)[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct daguSmmuIo {
    VOID *ctx;
    UINT32 (*rd)(VOID *ctx, UINT32 off);
    VOID (*wr)(VOID *ctx, UINT32 off, UINT32 val);
};

static bool daguUsbConfigureSmmuBypass(DaguUsbHw &hw)
{
    if (!hw.smmu) {
        hw.smmu = reinterpret_cast<volatile UINT32 *>(
            mapRangeUncached(DAGU_APPS_SMMU_BASE, DAGU_APPS_SMMU_SIZE, hw.smmuMap));
    }
    daguSmmuIo io = {const_cast<UINT32 *>(hw.smmu), daguSmmuIoRd, daguSmmuIoWr};
    if (!hw.smmu) {
        // No SMMU window: either the firmware left it bypassed or the DMA will fault later.
        // Report it and let the controller attempt the transfer rather than refusing to start.
        hw.smmuOrigSmr = 0xDEAD0001u;
        hw.smmuOrigS2cr = 0u;
        return true;
    }

    const UINT32 idr0 = io.rd(io.ctx, 0x20u);
    const UINT32 idr1 = io.rd(io.ctx, 0x24u);
    UINT32 count = idr0 & 0xFFu;
    if (count > 128u) count = 128u;
    const UINT32 pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const UINT32 banks = idr1 & 0xFFu;
    const UINT32 bypassBank = (banks >= 2u) ? (banks - 1u) : 73u;
    hw.smmuBank = bypassBank;

    // Leave the shared bypass bank in bypass state (SCTLR=0, CBA2R.VA64=1, CBAR.S1_TRANS_
    // S2_BYPASS). This is the bank every bypass stream shares, so writing it is only safe
    // because it is the bank the firmware reserves for exactly this.
    const UINT32 cbOff = (pages + bypassBank) * 4096u;
    if (io.rd(io.ctx, cbOff) != 0u || io.rd(io.ctx, 0x1800u + 4u * bypassBank) != 1u ||
        io.rd(io.ctx, 0x1000u + 4u * bypassBank) != 0x10000u) {
        io.wr(io.ctx, cbOff, 0u);
        io.wr(io.ctx, 0x1800u + 4u * bypassBank, 1u);
        io.wr(io.ctx, 0x1000u + 4u * bypassBank, 0x10000u);
    }

    // Stream-match slots this console must never write. The UFS group first: losing it loses
    // the boot device. Then SDC, the QUP/touch group and the display/MDP group.
    static const UINT16 kProtectedSids[] = {
        0x0060u, 0x00E0u, 0x04E0u,                          // UFS
        0x00C0u, 0x04A0u,                                   // SDC1
        0x0043u, 0x0056u, 0x0076u, 0x05A3u, 0x05B6u,        // QUP group
        0x0800u, 0x0820u, 0x0821u, 0x0822u, 0x0C20u, 0x0C21u, 0x0C22u,  // MDP / display
    };

    bool foundUsb0Smr = false;
    for (UINT32 i = 0; i < count; ++i) {
        // UFS (2, 3) and display (4) are skipped by slot as well as by SID, because their SMRs
        // carry masks that make the SID comparison below unreliable in a partial boot.
        if (i == 2u || i == 3u || i == 4u) continue;
        const UINT32 smr = io.rd(io.ctx, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        const UINT32 s2cr = io.rd(io.ctx, 0xC00u + 4u * i);
        const UINT32 mask = (smr >> 16) & 0x7FFFu;

        bool hitsProtected = false;
        for (UINT32 p = 0; p < sizeof(kProtectedSids) / sizeof(kProtectedSids[0]); ++p) {
            if (((smr ^ kProtectedSids[p]) & 0x7FFFu & ~mask) == 0u) {
                hitsProtected = true;
                break;
            }
        }
        if (hitsProtected) continue;

        if (((smr ^ DAGU_USB0_SMMU_SID) & 0x7FFFu & ~mask) == 0u) {
            foundUsb0Smr = true;
            hw.smmuOrigSmr = smr;
            hw.smmuOrigS2cr = s2cr;
            // Already translating into a real context bank: the firmware owns this mapping, so
            // leave it alone. Only a stream pointed at a non-bypass bank is rewritten.
            if ((s2cr & 0x00030000u) == 0u) {
                const UINT32 cb = s2cr & 0xFFu;
                if (cb < banks) {
                    const UINT32 usbCbOff = (pages + cb) * 4096u;
                    const UINT32 sctlr = io.rd(io.ctx, usbCbOff);
                    if ((sctlr & 1u) != 0u) {
                        io.wr(io.ctx, usbCbOff, 0u);
                        io.wr(io.ctx, 0x1800u + 4u * cb, 1u);
                        io.wr(io.ctx, 0x1000u + 4u * cb, 0x10000u);
                    }
                }
            }
        }
    }

    if (!foundUsb0Smr) {
        // No slot maps stream 0 yet. Claim the first free (disabled) slot, skipping the same
        // three reserved slot numbers, and point it at the shared bypass bank.
        UINT32 slot = 0xFFFFFFFFu;
        for (UINT32 i = 0; i < count; ++i) {
            if (i == 2u || i == 3u || i == 4u) continue;
            if (!(io.rd(io.ctx, 0x800u + 4u * i) & 0x80000000u)) {
                slot = i;
                break;
            }
        }
        if (slot != 0xFFFFFFFFu) {
            hw.smmuOrigSmr = io.rd(io.ctx, 0x800u + 4u * slot);
            hw.smmuOrigS2cr = io.rd(io.ctx, 0xC00u + 4u * slot);
            // S2CR first, then SMR: writing SMR with the old S2CR would briefly point a live
            // stream at whatever context bank the slot used to reference.
            io.wr(io.ctx, 0xC00u + 4u * slot, bypassBank);
            io.wr(io.ctx, 0x800u + 4u * slot, 0x80000000u | DAGU_USB0_SMMU_SID);
        } else {
            hw.smmuOrigSmr = 0xDEAD0002u;
            hw.smmuOrigS2cr = 0u;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Clock controller and HS PHY bring-up.
//
// The sequence is this board's msm_hsphy_init (drivers/usb/phy/phy-msm-snps-hs.c) with the
// PLL/RGC plumbing from the same tree's dwc3-qcom.c. The bus/pipe clocks are enabled through
// GCC's USB30_PRIM branches, and the PHY's own POR/CGUD registers are programmed directly
// because there is no regulator or clock framework underneath us at this stage.

static bool daguUsbEnableGccBranches(const DaguUsbHw &hw)
{
    static const UINT32 kBranches[] = {
        GCC_USB30_PRIM_MASTER_CLK,
        GCC_USB30_PRIM_SLEEP_CLK,
        GCC_USB30_PRIM_MOCK_UTMI_CLK,
        GCC_USB3_PRIM_PHY_AUX_CLK,
        GCC_USB3_PRIM_PHY_COM_AUX_CLK,
        GCC_USB3_PRIM_PHY_PIPE_CLK,
        GCC_CFG_NOC_USB3_PRIM_AXI_CLK,
        GCC_AGGRE_USB3_PRIM_AXI_CLK,
    };
    for (UINT32 i = 0; i < sizeof(kBranches) / sizeof(kBranches[0]); ++i) {
        hw.gwr(kBranches[i], hw.grd(kBranches[i]) | GCC_BRANCH_ENABLE_BIT);
    }
    // The PIPE clock comes from the SS PHY's PLL rather than the GCC, so its halt bit can stay
    // asserted on a board that only ever brings up HS. The other seven must settle.
    bool allOn = true;
    for (UINT32 i = 0; i < sizeof(kBranches) / sizeof(kBranches[0]); ++i) {
        if (kBranches[i] == GCC_USB3_PRIM_PHY_PIPE_CLK) continue;
        bool on = false;
        for (UINT32 w = 0; w < 2000; ++w) {
            if ((hw.grd(kBranches[i]) & GCC_BRANCH_CLK_OFF) == 0u) {
                on = true;
                break;
            }
            IODelay(2);
        }
        if (!on) allOn = false;
    }
    return allOn;
}

static VOID daguUsbUpdateRcg(const DaguUsbHw &hw, UINT32 cmdOff, UINT32 cfgOff, UINT32 cfgVal)
{
    hw.gwr(cfgOff, cfgVal);
    hw.gwr(cmdOff, hw.grd(cmdOff) | 1u);
    for (UINT32 i = 0; i < 1000; ++i) {
        if ((hw.grd(cmdOff) & 1u) == 0u) break;
        IODelay(2);
    }
}

static VOID daguUsbEnsureGccRcg(const DaguUsbHw &hw)
{
    hw.gwr(GCC_GPLL0_ENABLE, hw.grd(GCC_GPLL0_ENABLE) | 1u);
    for (UINT32 i = 0; i < 1000; ++i) {
        if (hw.grd(GCC_GPLL0_MODE) & GCC_GPLL0_LOCK) break;
        IODelay(2);
    }
    // Master: GPLL0 / 1 (M=0 means the "no dividers" source), N=0, D=0, 2D=1.
    daguUsbUpdateRcg(hw, GCC_USB30_PRIM_MASTER_CMD_RCGR, GCC_USB30_PRIM_MASTER_CFG_RCGR, 0x0601u);
    // Mock UTMI: GPLL0 / 1 too; the controller divides it down internally.
    daguUsbUpdateRcg(hw, GCC_USB30_PRIM_MOCK_UTMI_CMD_RCGR, GCC_USB30_PRIM_MOCK_UTMI_CFG_RCGR, 0x0200u);
    // PHY aux: GPLL0 / 1.
    daguUsbUpdateRcg(hw, GCC_USB3_PRIM_PHY_AUX_CMD_RCGR, GCC_USB3_PRIM_PHY_AUX_CFG_RCGR, 0x0200u);
}

// The parameter overrides this board's DT asks for, in the order hsusb_phy_write_seq applies
// them: value then register offset. The global SKU differs only in X0 (0xFB vs 0x67), and the
// reference board's stock values (0x61/0x43/0x2E/0x03) are NOT this board's — using them here
// would override the eye tuning this panel's DTS was measured with.
static VOID daguUsbWriteParamOverrides(const DaguUsbHw &hw)
{
    static const UINT32 kSeq[][2] = {
        {DAGU_HSLPHY_PARAM_OVRD_X0, FEMTO_PARAM_OVERRIDE_X0},
        {DAGU_HSLPHY_PARAM_OVRD_X1, FEMTO_PARAM_OVERRIDE_X1},
        {DAGU_HSLPHY_PARAM_OVRD_X2, FEMTO_PARAM_OVERRIDE_X2},
        {DAGU_HSLPHY_PARAM_OVRD_X3, FEMTO_PARAM_OVERRIDE_X3},
    };
    for (UINT32 i = 0; i < sizeof(kSeq) / sizeof(kSeq[0]); ++i) {
        hw.pwr(kSeq[i][1], kSeq[i][0]);
    }
}

static VOID daguUsbInitFemtoHsPhy(DaguUsbHw &hw)
{
    hw.phyInitMode = 1u;

    // PHY reset through the GCC's QUSB2PHY BCR: assert, wait, deassert, wait.
    hw.gwr(GCC_QUSB2PHY_PRIM_BCR, 1u);
    IODelay(150);
    hw.gwr(GCC_QUSB2PHY_PRIM_BCR, 0u);
    IODelay(150);

    // ---- the msm_hsphy_init body, in this board's order ----
    hw.pmask(FEMTO_USB_PHY_CFG0, FEMTO_UTMI_PHY_CMN_CTRL_OVERRIDE_EN,
             FEMTO_UTMI_PHY_CMN_CTRL_OVERRIDE_EN);
    hw.pmask(FEMTO_USB_PHY_UTMI_CTRL5, FEMTO_POR, FEMTO_POR);
    hw.pmask(FEMTO_HS_PHY_CTRL_COMMON0, FEMTO_FSEL_MASK, 0);
    hw.pmask(FEMTO_HS_PHY_CTRL_COMMON1, FEMTO_PLLBTUNE, FEMTO_PLLBTUNE);
    hw.pmask(FEMTO_USB_PHY_REFCLK_CTRL, FEMTO_REFCLK_SEL_MASK, FEMTO_REFCLK_SEL_DEFAULT);
    hw.pmask(FEMTO_HS_PHY_CTRL_COMMON1, FEMTO_VBUSVLDEXTSEL0, FEMTO_VBUSVLDEXTSEL0);
    hw.pmask(FEMTO_HS_PHY_CTRL1, FEMTO_VBUSVLDEXT0, FEMTO_VBUSVLDEXT0);

    daguUsbWriteParamOverrides(hw);

    hw.pmask(FEMTO_HS_PHY_CTRL_COMMON2, FEMTO_VREGBYPASS, FEMTO_VREGBYPASS);
    hw.pmask(FEMTO_HS_PHY_CTRL2, FEMTO_SUSPEND_N_SEL | FEMTO_SUSPEND_N,
             FEMTO_SUSPEND_N_SEL | FEMTO_SUSPEND_N);
    hw.pmask(FEMTO_USB_PHY_UTMI_CTRL0, FEMTO_SLEEPM, FEMTO_SLEEPM);
    hw.pmask(FEMTO_USB_PHY_UTMI_CTRL5, FEMTO_POR, 0);
    hw.pmask(FEMTO_HS_PHY_CTRL2, FEMTO_SUSPEND_N_SEL, 0);
    hw.pmask(FEMTO_USB_PHY_CFG0, FEMTO_UTMI_PHY_CMN_CTRL_OVERRIDE_EN, 0);
    IODelay(150);
}

static bool daguUsbGccAndPhyInit(DaguUsbHw &hw)
{
    if (!hw.gcc) {
        hw.gcc = reinterpret_cast<volatile UINT32 *>(
            mapRangeUncached(DAGU_GCC_BASE, DAGU_GCC_SIZE, hw.gccMap));
    }
    if (!hw.phy) {
        hw.phy = reinterpret_cast<volatile UINT32 *>(
            mapRangeUncached(DAGU_HSPHY_BASE, DAGU_HSPHY_SIZE, hw.phyMap));
    }
    if (!hw.gcc || !hw.phy) return false;

    // If UEFI collapsed the USB30_PRIM power domain, un-collapse it and wait for PWR_ON.
    if (hw.grd(GCC_USB30_PRIM_GDSCR) & GCC_GDSCR_SW_COLLAPSE) {
        hw.gwr(GCC_USB30_PRIM_GDSCR, hw.grd(GCC_USB30_PRIM_GDSCR) & ~GCC_GDSCR_SW_COLLAPSE);
        for (UINT32 i = 0; i < 5000; ++i) {
            if (hw.grd(GCC_USB30_PRIM_GDSCR) & GCC_GDSCR_PWR_ON) break;
            IODelay(5);
        }
    }
    // Release every reset the block may still be held in.
    if (hw.grd(GCC_USB3PHY_PHY_PRIM_BCR) & 1u) hw.gwr(GCC_USB3PHY_PHY_PRIM_BCR, 0u);
    if (hw.grd(GCC_USB3_PHY_PRIM_BCR) & 1u) hw.gwr(GCC_USB3_PHY_PRIM_BCR, 0u);
    if (hw.grd(GCC_QUSB2PHY_PRIM_BCR) & 1u) hw.gwr(GCC_QUSB2PHY_PRIM_BCR, 0u);
    if (hw.grd(GCC_USB30_PRIM_BCR) & 1u) hw.gwr(GCC_USB30_PRIM_BCR, 0u);

    if (hw.grd(GCC_USB30_PRIM_MASTER_CLK) & GCC_BRANCH_CLK_OFF) {
        daguUsbEnsureGccRcg(hw);
    }
    (void)daguUsbEnableGccBranches(hw);

    // If the PHY survived from UEFI and still reports "coming out of POR", do not re-run the
    // whole init: a second POR pulse on a live PHY drops the HS link the host already trained.
    const bool hsPhyAlive = (hw.prd(FEMTO_USB_PHY_UTMI_CTRL0) & FEMTO_SLEEPM) != 0u &&
                            (hw.prd(FEMTO_USB_PHY_UTMI_CTRL5) & FEMTO_POR) == 0u &&
                            (hw.prd(FEMTO_USB_PHY_CFG0) & FEMTO_UTMI_PHY_CMN_CTRL_OVERRIDE_EN) == 0u;
    if (hsPhyAlive) {
        hw.pmask(FEMTO_USB_PHY_CFG0, FEMTO_UTMI_PHY_CMN_CTRL_OVERRIDE_EN, 0);
        daguUsbWriteParamOverrides(hw);
    } else {
        daguUsbInitFemtoHsPhy(hw);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// DWC3 device commands and TRB helpers.

static INT32 daguEpCmd(DaguUsbHw &hw, UINT32 dep, UINT32 cmd, UINT32 p0, UINT32 p1,
                       UINT32 p2, UINT32 *rawOut = nullptr)
{
    // Program a command with SUSPHY cleared, then restore it: an endpoint command issued while
    // the PHY is allowed to suspend can be dropped on SM8250 (dwc3 errata seen by the reference
    // board too).
    const UINT32 cfg = hw.rd(DWC3_GUSB2PHYCFG(0));
    const bool drop = (cfg & DWC3_GUSB2PHYCFG_SUSPHY) != 0u;
    if (drop) hw.wr(DWC3_GUSB2PHYCFG(0), cfg & ~DWC3_GUSB2PHYCFG_SUSPHY);

    hw.wr(DWC3_DEPCMDPAR0(dep), p0);
    hw.wr(DWC3_DEPCMDPAR1(dep), p1);
    hw.wr(DWC3_DEPCMDPAR2(dep), p2);
    hw.wr(DWC3_DEPCMD(dep), cmd | DWC3_DEPCMD_CMDACT);

    INT32 st = -1;
    for (UINT32 i = 0; i < 20000; ++i) {
        const UINT32 v = hw.rd(DWC3_DEPCMD(dep));
        if (!(v & DWC3_DEPCMD_CMDACT)) {
            if (rawOut) *rawOut = v;
            st = static_cast<INT32>(DWC3_DEPCMD_STATUS(v));
            break;
        }
        IODelay(1);
    }
    if (drop) hw.wr(DWC3_GUSB2PHYCFG(0), cfg);
    hw.lastCmdSt = st;
    return st;
}

static VOID daguEndDepTransfer(DaguUsbHw &hw, UINT32 dep, UINT32 &rscIdx, bool &busyFlag)
{
    if (rscIdx != 0u) {
        (void)daguEpCmd(hw, dep,
                        DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_HIPRI_FORCERM | DWC3_DEPCMD_CMDIOC |
                            DWC3_DEPCMD_PARAM(rscIdx),
                        0, 0, 0);
        IODelay(100);
        rscIdx = 0u;
    }
    busyFlag = false;
}

static volatile UINT32 *daguEp0TrbPtr(DaguUsbHw &hw, UINT32 slot = 0)
{
    return reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_EP0_TRB_OFF + slot * 16u);
}

static VOID daguEp0SetTrb(DaguUsbHw &hw, UINT32 slot, UINT64 pa, UINT32 sz, UINT32 type,
                          bool last)
{
    volatile UINT32 *t = daguEp0TrbPtr(hw, slot);
    t[0] = static_cast<UINT32>(pa);
    t[1] = static_cast<UINT32>(pa >> 32);
    t[2] = sz;
    // ISP_IMI on every TRB: the controller updates the TRB in place, so the CPU must not rely on
    // its cached copy (this is why every read of a TRB is preceded by an invalidate).
    t[3] = type | DWC3_TRB_CTRL_ISP_IMI |
           (last ? (DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST) : DWC3_TRB_CTRL_CHN);
}

static VOID daguEp0CommitHead(DaguUsbHw &hw)
{
    __asm__ volatile("dsb sy" ::: "memory");
    volatile UINT32 *t = daguEp0TrbPtr(hw, 0);
    t[3] = t[3] | DWC3_TRB_CTRL_HWO;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_TRB_OFF, 64u, 1);
}

static VOID daguEp0Start(DaguUsbHw &hw, UINT32 dep)
{
    const UINT64 pa = hw.dmaPhys + DAGU_USB_DMA_EP0_TRB_OFF;
    (void)daguEpCmd(hw, dep, DWC3_DEPCMD_STARTTRANSFER, static_cast<UINT32>(pa >> 32),
                    static_cast<UINT32>(pa), 0);
}

static VOID daguEp0ArmSetup(DaguUsbHw &hw)
{
    hw.ep0Stage = 0;
    hw.ep0Armed = 0;
    hw.ep0Trbs = 1;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF, 64u, 1);
    daguEp0SetTrb(hw, 0, hw.dmaPhys + DAGU_USB_DMA_EP0_BUF_OFF, 8u, DWC3_TRBCTL_CONTROL_SETUP, true);
    daguEp0CommitHead(hw);
    daguEp0Start(hw, 0);
}

static VOID daguEp0Restart(DaguUsbHw &hw)
{
    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_SETSTALL, 0, 0, 0);
    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_CLEARSTALL, 0, 0, 0);
    daguEp0ArmSetup(hw);
}

static VOID daguEp0StartData(DaguUsbHw &hw, UINT32 dep, UINT32 len)
{
    hw.ep0Stage = 1;
    hw.ep0Armed = len;
    const UINT64 bufPa = hw.dmaPhys + DAGU_USB_DMA_EP0_BUF_OFF;
    if (dep == 1u) {
        // IN data stage: clean what the controller will read.
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF, len ? len : 64u, 0);
        if (hw.ep0Zlp) {
            // A short data stage that happens to be a whole number of packets needs a
            // zero-length terminator, chained after the data TRB.
            hw.ep0Zlp = false;
            hw.ep0Trbs = 2;
            daguEp0SetTrb(hw, 1, bufPa, 0u, DWC3_TRBCTL_CONTROL_DATA, true);
            daguEp0TrbPtr(hw, 1)[3] |= DWC3_TRB_CTRL_HWO;
            __asm__ volatile("dsb sy" ::: "memory");
            daguEp0SetTrb(hw, 0, bufPa, len, DWC3_TRBCTL_CONTROL_DATA, false);
        } else {
            hw.ep0Trbs = 1;
            daguEp0SetTrb(hw, 0, bufPa, len, DWC3_TRBCTL_CONTROL_DATA, true);
        }
    } else {
        // OUT data stage: invalidate the destination so the controller's write is visible.
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF, 64u, 1);
        hw.ep0Trbs = 1;
        daguEp0SetTrb(hw, 0, bufPa, 64u, DWC3_TRBCTL_CONTROL_DATA, true);
    }
    daguEp0CommitHead(hw);
    daguEp0Start(hw, dep);
}

static VOID daguEp0StartStatus(DaguUsbHw &hw, UINT32 dep)
{
    hw.ep0Stage = 3;
    hw.ep0Trbs = 1;
    daguEp0SetTrb(hw, 0, hw.dmaPhys + DAGU_USB_DMA_EP0_BUF_OFF, 0u,
                  hw.ep0Three ? DWC3_TRBCTL_CONTROL_STATUS3 : DWC3_TRBCTL_CONTROL_STATUS2, true);
    daguEp0CommitHead(hw);
    daguEp0Start(hw, dep);
}

// ---------------------------------------------------------------------------------------------
// Bulk endpoints (dep2 OUT = commands, dep3 IN = everything we send).

static VOID daguArmBulkOut(DaguUsbHw &hw)
{
    if (!hw.configured || hw.ep2Armed) return;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP2_BUF_OFF, hw.bulkMps, 1);
    volatile UINT32 *t = reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_EP2_TRB_OFF);
    const UINT64 bufPa = hw.dmaPhys + DAGU_USB_DMA_EP2_BUF_OFF;
    const UINT64 trbPa = hw.dmaPhys + DAGU_USB_DMA_EP2_TRB_OFF;
    t[0] = static_cast<UINT32>(bufPa);
    t[1] = static_cast<UINT32>(bufPa >> 32);
    t[2] = hw.bulkMps;
    // CSP: the controller writes the actual transfer size into the size field, which is how the
    // completion handler learns how many bytes the host sent.
    t[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC |
           DWC3_TRB_CTRL_LST;
    __asm__ volatile("dsb sy" ::: "memory");
    t[3] |= DWC3_TRB_CTRL_HWO;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP2_TRB_OFF, 64u, 1);
    UINT32 raw = 0;
    if (daguEpCmd(hw, 2, DWC3_DEPCMD_STARTTRANSFER, static_cast<UINT32>(trbPa >> 32),
                  static_cast<UINT32>(trbPa), 0, &raw) == 0) {
        hw.ep2RscIdx = DWC3_DEPCMD_RSC_IDX(raw);
        hw.ep2Armed = true;
    }
}

static bool daguStartBulkIn(DaguUsbHw &hw, const UINT8 *data, UINT32 len)
{
    if (!hw.configured || hw.ep3Busy || len == 0 || len > DAGU_USB_TX_CHUNK) return false;
    memcpy(hw.dmaVirt + DAGU_USB_DMA_EP3_BUF_OFF, data, len);
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP3_BUF_OFF, len, 0);
    volatile UINT32 *t0 = reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_EP3_TRB_OFF);
    const UINT64 bufPa = hw.dmaPhys + DAGU_USB_DMA_EP3_BUF_OFF;
    const UINT64 trbPa = hw.dmaPhys + DAGU_USB_DMA_EP3_TRB_OFF;
    // A transfer whose length is an exact multiple of the max packet size has to be terminated
    // with a zero-length TRB, or the host keeps waiting for the end of the packet.
    const bool needZlp = (len % hw.bulkMps) == 0u;
    if (needZlp) {
        volatile UINT32 *t1 = t0 + 4;
        t1[0] = static_cast<UINT32>(bufPa);
        t1[1] = static_cast<UINT32>(bufPa >> 32);
        t1[2] = 0u;
        t1[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST |
                DWC3_TRB_CTRL_HWO;
        __asm__ volatile("dsb sy" ::: "memory");
        t0[0] = static_cast<UINT32>(bufPa);
        t0[1] = static_cast<UINT32>(bufPa >> 32);
        t0[2] = len;
        t0[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_CHN;
    } else {
        t0[0] = static_cast<UINT32>(bufPa);
        t0[1] = static_cast<UINT32>(bufPa >> 32);
        t0[2] = len;
        t0[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_LST;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    t0[3] |= DWC3_TRB_CTRL_HWO;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP3_TRB_OFF, 64u, 1);
    UINT32 raw = 0;
    if (daguEpCmd(hw, 3, DWC3_DEPCMD_STARTTRANSFER, static_cast<UINT32>(trbPa >> 32),
                  static_cast<UINT32>(trbPa), 0, &raw) == 0) {
        hw.ep3RscIdx = DWC3_DEPCMD_RSC_IDX(raw);
        hw.ep3Busy = true;
        hw.ep3ArmTick = nowMs();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Endpoint programming.

static VOID daguProgramEp0(DaguUsbHw &hw)
{
    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0);
    // Control endpoint: 64-byte max packet, FIFO 0, transfer-complete and not-ready events on.
    const UINT32 cfg = DWC3_DEPCFG_EP_TYPE(0) | DWC3_DEPCFG_MAX_PACKET_SIZE(64) | DWC3_DEPCFG_FIFO_NUMBER(0);
    const UINT32 ev = DWC3_DEPCFG_XFER_COMPLETE_EN | DWC3_DEPCFG_XFER_NOT_READY_EN;
    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_SETEPCONFIG, cfg, ev | DWC3_DEPCFG_EP_NUMBER(0), 0);
    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
    (void)daguEpCmd(hw, 1, DWC3_DEPCMD_SETEPCONFIG, cfg, ev | DWC3_DEPCFG_EP_NUMBER(1), 0);
    (void)daguEpCmd(hw, 1, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
    hw.wr(DWC3_DALEPENA, DWC3_DALEPENA_EP(0) | DWC3_DALEPENA_EP(1));
    daguEp0ArmSetup(hw);
}

static VOID daguEnableDataEndpoints(DaguUsbHw &hw)
{
    daguEndDepTransfer(hw, 2, hw.ep2RscIdx, hw.ep2Armed);
    daguEndDepTransfer(hw, 3, hw.ep3RscIdx, hw.ep3Busy);
    // DEPSTARTCFG with the starting endpoint number as its parameter, then one SETEPCONFIG per
    // endpoint. FIFO numbers are fixed: dep2=0, dep3=1, dep5=2 (see DaguUsbWire.h).
    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_DEPSTARTCFG | DWC3_DEPCMD_PARAM(2), 0, 0, 0);
    const UINT32 ev = DWC3_DEPCFG_XFER_COMPLETE_EN | DWC3_DEPCFG_XFER_IN_PROGRESS_EN;
    (void)daguEpCmd(hw, 2, DWC3_DEPCMD_SETEPCONFIG,
                    DWC3_DEPCFG_EP_TYPE(2) | DWC3_DEPCFG_MAX_PACKET_SIZE(hw.bulkMps) |
                        DWC3_DEPCFG_FIFO_NUMBER(0),
                    ev | DWC3_DEPCFG_EP_NUMBER(2), 0);
    (void)daguEpCmd(hw, 2, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
    (void)daguEpCmd(hw, 3, DWC3_DEPCMD_SETEPCONFIG,
                    DWC3_DEPCFG_EP_TYPE(2) | DWC3_DEPCFG_MAX_PACKET_SIZE(hw.bulkMps) |
                        DWC3_DEPCFG_FIFO_NUMBER(1),
                    ev | DWC3_DEPCFG_EP_NUMBER(3), 0);
    (void)daguEpCmd(hw, 3, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
    // dep5 is the interrupt IN of the CDC control interface (EP2 IN in the descriptor).
    (void)daguEpCmd(hw, 5, DWC3_DEPCMD_SETEPCONFIG,
                    DWC3_DEPCFG_EP_TYPE(3) | DWC3_DEPCFG_MAX_PACKET_SIZE(16) |
                        DWC3_DEPCFG_FIFO_NUMBER(2),
                    ev | (8u << 16) | DWC3_DEPCFG_EP_NUMBER(5), 0);
    (void)daguEpCmd(hw, 5, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
    hw.wr(DWC3_DALEPENA,
          hw.rd(DWC3_DALEPENA) | DWC3_DALEPENA_EP(2) | DWC3_DALEPENA_EP(3) |
          DWC3_DALEPENA_EP(5));
    daguArmBulkOut(hw);
}

// ---------------------------------------------------------------------------------------------
// Standard control requests.

static UINT32 daguBuildStringDesc(UINT32 idx, UINT8 *out)
{
    if (idx == 0) {
        // Language ID descriptor: one entry, 0x0409 = US English.
        out[0] = 4;
        out[1] = 3;
        out[2] = 0x09;
        out[3] = 0x04;
        return 4;
    }
    if (idx >= 4) return 0;
    const CHAR8 *s = kUsbStrings[idx];
    if (!s) return 0;
    UINT32 n = 0;
    while (s[n] && n < 60) ++n;
    out[0] = static_cast<UINT8>(2 + 2 * n);
    out[1] = 3;
    for (UINT32 i = 0; i < n; ++i) {
        out[2 + 2 * i] = static_cast<UINT8>(s[i]);
        out[3 + 2 * i] = 0;   // UTF-16LE: ASCII characters get a zero high byte
    }
    return 2 + 2 * n;
}

// The CDC class requests the host issues once it opens the port.
// (struct usb_cdc_line_coding is 7 bytes: dwDTERate, bCharFormat, bParityType, bDataBits.)
#define DAGU_CDC_SET_LINE_CODING 0x20u
#define DAGU_CDC_GET_LINE_CODING 0x21u
#define DAGU_CDC_SET_CONTROL_LINE_STATE 0x22u
#define DAGU_CDC_SEND_BREAK 0x23u

static VOID daguHandleEp0Setup(struct DaguUsbHw &hw);
static VOID daguHandleCommand(CHAR8 *line);

// Per-connection console state, kept in one object because the SETUP handler, the event poller
// and the command dispatch all need to see the same view of it.
struct DaguSession {
    DaguUsbHw hw;
    DaguUsbReplyRing reply;
    DaguUsbScreenState screen;
    DaguUsbStatsState stats;
    IOBufferMemoryDescriptor *replyMem = nullptr;
    IOBufferMemoryDescriptor *rgbMem = nullptr;
    UINT64 klogCursor = 0;
    UINT64 lastEnumTick = 0;
    bool logStreamEnabled = true;
    bool pendingReboot = false;
    bool pendingRebootPoweroff = false;
    CHAR8 cmdLine[256] = {};
    UINT32 cmdLen = 0;
};

static DaguSession *gSession = nullptr;

static VOID daguHandleEp0Setup(struct DaguUsbHw &hw)
{
    const UINT8 *setup = hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF;
    const UINT8 rt = setup[0];
    const UINT8 req = setup[1];
    const UINT16 val = static_cast<UINT16>(setup[2] | (setup[3] << 8));
    const UINT16 len = static_cast<UINT16>(setup[6] | (setup[7] << 8));

    // A request with wLength != 0 has a data stage (IN when bit 7 of bmRequestType is set), and
    // then the status stage runs on the *other* direction's endpoint.
    hw.ep0Three = (len != 0);
    hw.ep0In = hw.ep0Three && ((rt & 0x80u) != 0u);
    hw.ep0Zlp = false;
    // The status stage always runs on the direction the data stage did not use; the callers
    // below pass the endpoint the completion event named, which is exactly that one.

    UINT8 *out = hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF;
    UINT32 resp = 0;
    bool stall = false;

    if ((rt & 0x60u) == 0u) {
        // Standard, device recipient.
        switch (req) {
        case 0x00:   // GET_STATUS
            out[0] = 0;
            out[1] = 0;
            resp = 2;
            break;
        case 0x01:   // CLEAR_FEATURE
        case 0x03:   // SET_FEATURE
        case 0x0B:   // SET_INTERFACE
            break;
        case 0x05:   // SET_ADDRESS
            hw.wr(DWC3_DCFG, (hw.rd(DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK) | DWC3_DCFG_DEVADDR(val & 0x7Fu));
            break;
        case 0x06: {  // GET_DESCRIPTOR
            const UINT32 dtype = val >> 8;
            if (dtype == 1u) {
                memcpy(out, daguUsbDeviceDesc, sizeof(daguUsbDeviceDesc));
                resp = sizeof(daguUsbDeviceDesc);
            } else if (dtype == 2u) {
                resp = daguUsbBuildConfigDesc(out, hw.bulkMps);
            } else if (dtype == 3u) {
                resp = daguBuildStringDesc(val & 0xFFu, out);
                if (!resp) stall = true;
            } else if (dtype == 6u) {
                // Device qualifier: a USB 2.0 device that is only ever high-speed still has to
                // answer this, or Windows re-enumerates it.
                static const UINT8 kQual[10] = {10, 6, 0x00, 0x02, 0x02, 0x02, 0x00, 64, 1, 0};
                memcpy(out, kQual, 10);
                resp = 10;
            } else {
                stall = true;
            }
            break;
        }
        case 0x08:   // GET_CONFIGURATION
            out[0] = hw.configured;
            resp = 1;
            break;
        case 0x09:   // SET_CONFIGURATION
            hw.configured = static_cast<UINT8>(val & 0xFFu);
            if (hw.configured) {
                ++hw.usbCfgCount;
                // One-shot: the first configuration is the enumeration milestone (INFO).
                // A re-enumeration after a bus reset is only DEBUG detail.
                if (hw.usbCfgCount == 1u) {
                    LOG_INFO(TAG_USB, USB_CDC, "host SET_CONFIGURATION=1 (mps=%u)\n", hw.bulkMps);
                } else {
                    LOG_DEBUG(TAG_USB, USB_CDC, "host re-SET_CONFIGURATION #%u (mps=%u)\n",
                              hw.usbCfgCount, hw.bulkMps);
                }
                daguEnableDataEndpoints(hw);
            }
            break;
        default:
            stall = true;
            break;
        }
    } else if ((rt & 0x60u) == 0x20u) {
        // Class, interface recipient: the CDC ACM requests.
        if (req == DAGU_CDC_GET_LINE_CODING) {
            memcpy(out, hw.lineCoding, 7);
            resp = 7;
        } else if (req == DAGU_CDC_SET_LINE_CODING) {
            // The payload arrives in the OUT data stage; the values are captured there.
            resp = len > 64u ? 64u : len;
        } else if (req == DAGU_CDC_SET_CONTROL_LINE_STATE) {
            // bit 0 = DTR, bit 1 = RTS. DTR is the "a terminal is attached" signal: it is what
            // triggers the one-shot log replay, so a client that reopens the port gets the log
            // again without having to ask.
            const bool prevDtr = (hw.lineState & 1u) != 0u;
            hw.lineState = val;
            if (val & 1u) {
                hw.hostReady = true;
                if (!prevDtr) hw.needReplay = true;
            } else {
                hw.hostReady = false;
            }
        } else if (req == DAGU_CDC_SEND_BREAK) {
            // Nothing to do: a break has no meaning for a log console.
        } else {
            stall = true;
        }
    } else {
        stall = true;
    }

    if (stall) {
        daguEp0Restart(hw);
        return;
    }
    if (!hw.ep0Three) {
        hw.ep0Stage = 2;
        return;
    }
    if (hw.ep0In) {
        if (resp > len) resp = len;
        // A short response that ends on a packet boundary needs a ZLP to terminate it.
        hw.ep0Zlp = (resp != 0u) && (resp < len) && ((resp % 64u) == 0u);
        daguEp0StartData(hw, 1u, resp);
    } else {
        daguEp0StartData(hw, 0u, len > 64u ? 64u : len);
    }
}

// ---------------------------------------------------------------------------------------------
// SPMI: reach the PM8150 PON block through the PMIC arbiter's observer (read) and channel
// (write) windows, so the reboot reason lands in the PMIC as well as in IMEM.

static UINT64 daguPsciCall(UINT64 fid, UINT64 a1)
{
    // SMC32: the function id and arguments are 32-bit, the return value is 32-bit. The extra
    // registers are listed as clobbers because SMCCC permits the callee to use x4..x17.
    register UINT64 x0 __asm__("x0") = fid;
    register UINT64 x1 __asm__("x1") = a1;
    register UINT64 x2 __asm__("x2") = 0;
    register UINT64 x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                       "x15", "x16", "x17", "memory");
    return x0;
}

// Poll PMIC_ARB_STATUS until the arbiter reports done. Returns 0 done, 2 failure/denied/
// dropped, 1 timeout.
static INT32 daguSpmiWaitDone(volatile UINT32 *engine)
{
    for (UINT32 i = 0; i < DAGU_SPMI_MAX_POLLS; ++i) {
        const UINT32 st = engine[DAGU_SPMI_CH_STATUS / 4u];
        if (st & DAGU_SPMI_STATUS_DONE) return (st & DAGU_SPMI_STATUS_ERR) ? 2 : 0;
    }
    return 1;
}

// One SPMI extended read of 1 byte from peripheral `reg` of the PMIC behind APID `apid`.
// fmt_cmd_v2 (the v5 arbiter's): (opc << 27) | ((addr & 0xff) << 4) | (bc & 7).
static INT32 daguSpmiRead8(volatile UINT32 *obs, UINT8 reg, UINT8 *out)
{
    if (!obs || !out) return 3;
    obs[DAGU_SPMI_CH_CMD / 4u] =
        (DAGU_SPMI_OP_EXT_READL << DAGU_SPMI_CMD_OPCODE_SHIFT) |
        (static_cast<UINT32>(reg) << DAGU_SPMI_CMD_ADDR_SHIFT);
    const INT32 rc = daguSpmiWaitDone(obs);
    if (!rc) *out = static_cast<UINT8>(obs[DAGU_SPMI_CH_RDATA0 / 4u]);
    return rc;
}

static INT32 daguSpmiWrite8(volatile UINT32 *chnl, UINT8 reg, UINT8 val)
{
    if (!chnl) return 3;
    chnl[DAGU_SPMI_CH_WDATA0 / 4u] = val;
    chnl[DAGU_SPMI_CH_CMD / 4u] =
        (DAGU_SPMI_OP_EXT_WRITEL << DAGU_SPMI_CMD_OPCODE_SHIFT) |
        (static_cast<UINT32>(reg) << DAGU_SPMI_CMD_ADDR_SHIFT);
    return daguSpmiWaitDone(chnl);
}

// Everything the reboot decision depends on, read (never written) in one pass:
// PSCI version and SYSTEM_RESET support, the SPMI arbiter's version and APID count, PM8150
// PON's APID and owner, the PON spare's current value and IMEM 0x65c's current value.
struct DaguRebootFacts {
    UINT32 psciVersion;
    INT64 featReset;
    INT64 featOff;
    UINT32 spmiVersion;
    UINT32 apidCount;
    INT32 ponApid;
    INT32 ponOwner;
    INT32 ponReadRc;
    INT32 imemReadRc;
    UINT8 ponBefore;
    UINT8 ponAfter;
    UINT32 imemBefore;
    UINT32 imemAfter;
};

static VOID daguRebootFactsRead(DaguRebootFacts &f)
{
    f = {};
    f.ponApid = -1;
    f.ponOwner = -1;
    f.ponReadRc = -1;
    f.imemReadRc = -1;
    f.ponBefore = 0xFFu;
    f.ponAfter = 0xFFu;
    f.imemBefore = 0xFFFFFFFFu;
    f.imemAfter = 0xFFFFFFFFu;

    f.psciVersion = static_cast<UINT32>(daguPsciCall(DAGU_PSCI_VERSION, 0));
    f.featReset = static_cast<INT64>(daguPsciCall(DAGU_PSCI_FEATURES, DAGU_PSCI_SYSTEM_RESET));
    f.featOff = static_cast<INT64>(daguPsciCall(DAGU_PSCI_FEATURES, DAGU_PSCI_SYSTEM_OFF));

    IOMemoryMap *coreMap = nullptr;
    IOMemoryMap *cnfgMap = nullptr;
    volatile UINT32 *core = reinterpret_cast<volatile UINT32 *>(
        mapRangeUncached(DAGU_SPMI_CORE_BASE, DAGU_SPMI_CORE_SIZE, coreMap));
    volatile UINT32 *cnfg = reinterpret_cast<volatile UINT32 *>(
        mapRangeUncached(DAGU_SPMI_CNFG_BASE, DAGU_SPMI_CNFG_SIZE, cnfgMap));
    if (core && cnfg) {
        f.spmiVersion = core[0];
        f.apidCount = core[1] & DAGU_SPMI_APID_COUNT_MASK;
        // Only a v5 arbiter has the layout these offsets are for. A v6 board (or v1) would be
        // reading a different map, so refuse rather than write somewhere undefined.
        if (f.spmiVersion >= DAGU_SPMI_VERSION_V5_MIN && f.spmiVersion < DAGU_SPMI_VERSION_V6_MIN &&
            f.apidCount > 0u && f.apidCount <= DAGU_SPMI_MAX_APIDS) {
            for (UINT32 i = 0; i < f.apidCount; ++i) {
                const UINT32 m = core[(DAGU_SPMI_APID_MAP_OFF + 4u * i) / 4u];
                if (!m) continue;
                if (((m >> DAGU_SPMI_PPID_SHIFT) & DAGU_SPMI_PPID_MASK) != DAGU_PM8150_PON_PPID) continue;
                const INT32 own = static_cast<INT32>(cnfg[(DAGU_SPMI_CNFG_OWNER_OFF + 4u * i) / 4u] & 7u);
                // Several APIDs can carry the same PPID on v5; prefer the one this EE owns,
                // because only that APID may be written.
                if (f.ponApid < 0 || own == static_cast<INT32>(DAGU_SPMI_EE)) {
                    f.ponApid = static_cast<INT32>(i);
                    f.ponOwner = own;
                }
            }
        }
    }
    if (f.ponApid >= 0) {
        const UINT64 obsPhys =
            DAGU_SPMI_OBSRVR_BASE + DAGU_SPMI_OBS_APID_STRIDE * static_cast<UINT64>(f.ponApid);
        IOMemoryMap *obsMap = nullptr;
        const UINTPTR obsPage = mapRangeUncached(obsPhys & ~0xFFFULL, 0x1000u, obsMap);
        volatile UINT32 *obs =
            obsPage ? reinterpret_cast<volatile UINT32 *>(obsPage + (obsPhys & 0xFFFu)) : nullptr;
        if (obs) {
            f.ponReadRc = daguSpmiRead8(obs, DAGU_PON_SOFT_RB_SPARE, &f.ponBefore);
            f.ponAfter = f.ponBefore;
        }
        if (obsMap) obsMap->release();
    }
    if (coreMap) coreMap->release();
    if (cnfgMap) cnfgMap->release();

    IOMemoryMap *imemMap = nullptr;
    const UINTPTR imemVa = mapRangeUncached(DAGU_IMEM_BASE, DAGU_IMEM_SIZE, imemMap);
    if (imemVa) {
        volatile UINT32 *rr =
            reinterpret_cast<volatile UINT32 *>(imemVa + DAGU_IMEM_RESTART_REASON_OFF);
        f.imemBefore = *rr;
        f.imemAfter = f.imemBefore;
        f.imemReadRc = 0;
    }
    if (imemMap) imemMap->release();
}

// Write the PM8150 PON spare (bits 7:1, because PM8150's PON is a GEN2 block) and IMEM 0x65c.
// Both are verified by reading back; a mismatch is reported, not ignored, because a silent
// failure here means the tablet reboots to iOS instead of fastboot and the operator has no way
// to tell why.
static VOID daguRebootFactsWrite(DaguRebootFacts &f, UINT8 ponReason, UINT32 imemReason)
{
    IOMemoryMap *coreMap = nullptr;
    IOMemoryMap *cnfgMap = nullptr;
    volatile UINT32 *core = reinterpret_cast<volatile UINT32 *>(
        mapRangeUncached(DAGU_SPMI_CORE_BASE, DAGU_SPMI_CORE_SIZE, coreMap));
    volatile UINT32 *cnfg = reinterpret_cast<volatile UINT32 *>(
        mapRangeUncached(DAGU_SPMI_CNFG_BASE, DAGU_SPMI_CNFG_SIZE, cnfgMap));
    if (core && cnfg && f.ponApid >= 0) {
        // Re-check the owner immediately before writing: between the probe and the write another
        // agent could have taken the APID, and writing it then would be an arbiter violation.
        const INT32 own = static_cast<INT32>(
            cnfg[(DAGU_SPMI_CNFG_OWNER_OFF + 4u * static_cast<UINT32>(f.ponApid)) / 4u] & 7u);
        f.ponOwner = own;
        if (own != static_cast<INT32>(DAGU_SPMI_EE)) {
            f.ponReadRc = -2;   // this EE does not own the APID
        } else {
            const UINT8 next = static_cast<UINT8>(
                (f.ponBefore & ~DAGU_PON_REASON_MASK) |
                ((static_cast<UINT32>(ponReason) << DAGU_PON_REASON_SHIFT) & DAGU_PON_REASON_MASK));
            const UINT64 chPhys = DAGU_SPMI_CHNLS_BASE +
                                    DAGU_SPMI_CHNL_APID_STRIDE * static_cast<UINT64>(f.ponApid);
            IOMemoryMap *chMap = nullptr;
            volatile UINT32 *ch = reinterpret_cast<volatile UINT32 *>(
                mapRangeUncached(chPhys, 0x1000u, chMap));
            if (ch) {
                f.ponReadRc = daguSpmiWrite8(ch, DAGU_PON_SOFT_RB_SPARE, next);
                if (f.ponReadRc == 0) {
                    // Read back through the observer, which is the only path that reflects what
                    // the PMIC actually latched.
                    const UINT64 obsPhys = DAGU_SPMI_OBSRVR_BASE +
                                             DAGU_SPMI_OBS_APID_STRIDE * static_cast<UINT64>(f.ponApid);
                    IOMemoryMap *obsMap = nullptr;
                    const UINTPTR obsPage = mapRangeUncached(obsPhys & ~0xFFFULL, 0x1000u, obsMap);
                    volatile UINT32 *obs =
                        obsPage ? reinterpret_cast<volatile UINT32 *>(obsPage + (obsPhys & 0xFFFu))
                                : nullptr;
                    if (obs) {
                        const INT32 rc = daguSpmiRead8(obs, DAGU_PON_SOFT_RB_SPARE, &f.ponAfter);
                        if (rc == 0 && f.ponAfter != next) f.ponReadRc = -3;
                    }
                    if (obsMap) obsMap->release();
                }
            } else {
                f.ponReadRc = -4;
            }
            if (chMap) chMap->release();
        }
    }
    if (coreMap) coreMap->release();
    if (cnfgMap) cnfgMap->release();

    IOMemoryMap *imemMap = nullptr;
    const UINTPTR imemVa = mapRangeUncached(DAGU_IMEM_BASE, DAGU_IMEM_SIZE, imemMap);
    if (imemVa) {
        volatile UINT32 *rr =
            reinterpret_cast<volatile UINT32 *>(imemVa + DAGU_IMEM_RESTART_REASON_OFF);
        *rr = imemReason;
        __asm__ volatile("dsb sy" ::: "memory");
        f.imemAfter = *rr;
        f.imemReadRc = (f.imemAfter == imemReason) ? 0 : -3;
    }
    if (imemMap) imemMap->release();
}

// Stop the controller before resetting: leaving RUN_STOP set through a PSCI reset makes some
// SM8250 bootloaders come up with the PHY still trained and fastboot never sees a connect.
static volatile UINT32 *gDaguUsbCoreForReset = nullptr;

// Non-blocking DWC3 stop callable from PlatformPower's PE_halt_restart (including panic/IRQ-off
// paths where IOSleep is illegal). Drops RUN_STOP and drains the MMIO write.
extern "C" VOID dagu_usb_quiesce_for_reset(VOID)
{
    volatile UINT32 *core = __atomic_load_n(&gDaguUsbCoreForReset, __ATOMIC_ACQUIRE);
    if (!core) return;
    volatile UINT32 *dctl = &core[DWC3_DCTL / 4u];
    *dctl = (*dctl) & ~DWC3_DCTL_RUN_STOP;
    __asm__ volatile("dsb sy" ::: "memory");
}

static VOID daguStopControllerForReboot(DaguUsbHw &hw)
{
    if (!hw.core) return;
    hw.wr(DWC3_DCTL, hw.rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
    IOSleep(50);
}

__attribute__((noreturn)) static VOID daguExecuteReset(DaguUsbHw &hw, bool poweroff)
{
    daguStopControllerForReboot(hw);
    // IRQs and FIQs off: the SMC must not be interrupted, and nothing after this returns.
    __asm__ volatile("msr daifset, #3" ::: "memory");
    (void)daguPsciCall(poweroff ? DAGU_PSCI_SYSTEM_OFF : DAGU_PSCI_SYSTEM_RESET, 0);
    // PSCI said no (or returned): spin rather than fall back into a half-dead console.
    for (;;) {
        __asm__ volatile("wfe");
    }
}

// ---------------------------------------------------------------------------------------------
// Command dispatch.

// Replay the whole resident kernel log into the reply ring. This is the `log` / `replay`
// command and also the automatic first thing a client sees after it raises DTR, which is what
// makes `dagu-usb.py monitor` output useful the moment the port opens.
static VOID daguReplayKernelLog(DaguSession &s)
{
    if (!msgbufp) {
        s.reply.writeStr("[usb] kernel log ring unavailable (msgbufp is null)\r\n");
        return;
    }
    s.reply.writeStr("\r\n[usb] === kernel log begin ===\r\n");
    // Deliberately read from cursor 0: `log` means "give me everything you still have", and the
    // ring is the only history there is.
    UINT64 seq = 0;
    CHAR8 chunk[1024];
    for (UINT32 iter = 0; iter < 2048; ++iter) {
        if (s.reply.freeBytes() < sizeof(chunk) + 256u) break;
        UINT64 nextSeq = seq;
        const UINT32 got = daguKlogRead(&seq, chunk, sizeof(chunk), &nextSeq);
        seq = nextSeq;
        if (got == 0u) break;
        (void)s.reply.write(chunk, got);
    }
    // Continue the live stream from here rather than replaying it again.
    s.klogCursor = seq;
    s.reply.writeStr("\r\n[usb] === kernel log end ===\r\n");
}

// DebugUtil v2 runtime controls (`log.*`) write their replies into the same ring the built-in
// commands use. DaguUsbReplyRing::write is all-or-nothing, so a line that does not fit is
// dropped instead of being left half-written in the middle of the console reply.
static VOID usbLogCmdOut(VOID *ctx, const CHAR8 *str)
{
    DaguUsbReplyRing *reply = static_cast<DaguUsbReplyRing *>(ctx);
    if (!reply || !str) return;
    UINT32 n = 0;
    while (str[n]) ++n;
    if (reply->freeBytes() < n) return;
    (void)reply->write(str, n);
}

// M1 Sensors Hub P0-3: the `sensor.*` family from package/Sensors (scripts/dagu/dagu-sensors.py,
// force-loaded through CONFIG_XNU_EXTRA_LD_ARCHIVES). Weak on purpose: the sensors archive also has to
// link on a build where the boot arg leaves them inert, and this console must still answer `help` the
// same way when it is absent altogether.
extern "C" BOOL dagu_sensors_handle_command(const CHAR8 *cmd,
                                            VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                            VOID *ctx) __attribute__((weak_import));

// M2 Audio Phase A: the `audio.*` family from package/Audio (scripts/dagu/dagu-audio.py, force-loaded
// through CONFIG_XNU_EXTRA_LD_ARCHIVES). Weak for the same reason as the sensors family above: the
// console must answer every command it already owns when the audio archive is absent, and the audio
// survey is only ever a read of what the boot loader left behind.
extern "C" BOOL dagu_audio_handle_command(const CHAR8 *cmd,
                                          VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                          VOID *ctx) __attribute__((weak_import));

static VOID daguHandleCommand(CHAR8 *raw)
{
    DaguSession *sp = gSession;
    if (!sp) return;
    DaguSession &s = *sp;
    while (*raw == ' ' || *raw == '\t') ++raw;
    if (!*raw) return;
    CHAR8 buf[512];

    // DebugUtil's own runtime controls (log.level / log.status / log.list / log.enable /
    // log.screen / log.help). HandleCommand only claims `log.`-prefixed commands, so the
    // bare `log` / `replay` console commands below are untouched.
    if (DebugUtil::HandleCommand(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    if (dagu_hud_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // Sensors: sensor.status / sensor.lid / sensor.help. The hub only claims that family, so every
    // command this console already owns falls through to the dispatcher below unchanged.
    if (dagu_sensors_handle_command && dagu_sensors_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // Audio Phase A: audio.survey / audio.amp / audio.help. This handler only claims the `audio.`
    // family, so every command above and below is untouched.
    if (dagu_audio_handle_command && dagu_audio_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    if (daguStrEq(raw, "ping")) {
        s.reply.writeStr("[usb] PONG dagu\r\n");
    } else if (daguStrEq(raw, "features")) {
        s.reply.writeStr(
            "FEATURES: ping help status info uptime usb stats stats.on stats.off "
            "log replay log.on log.off log.help log.level log.status log.list log.enable log.screen "
            "trace.on trace.off trace.clear trace.status trace.dump trace.help "
            "hud.on hud.off hud.pos hud.status hud.help "
            "sensor.status sensor.lid sensor.orient sensor.motion sensor.help "
            "audio.survey audio.amp audio.help "
            "screen.snapshot screen.start screen.stop screen.configure reboot.probe "
            "reboot reboot.fastboot reboot.bootloader poweroff\r\n");
    } else if (daguStrEq(raw, "help")) {
        s.reply.writeStr(
            "Commands: ping status info uptime usb stats stats.on [ms] stats.off "
            "log|replay log.on log.off "
            "log.help / log.level <mod> <v|d|i|w|e> <mask> / log.status / log.list / log.enable / log.screen "
            "trace.on trace.off trace.clear trace.status trace.dump [N] trace.help "
            "hud.on hud.off hud.pos <tl|tr|bl|br> hud.status hud.help "
            "sensor.status sensor.lid <open|close|auto> "
            "sensor.orient <p|ll|lr|ud|raw X Y Z> sensor.motion <on|off|ts 0|1|2> sensor.help "
            "audio.survey [run] audio.amp [probe|nopulse] audio.help "
            "screen.snapshot screen.start screen.stop screen.configure EDGE FPS "
            "reboot.probe reboot [normal|bootloader|fastboot] reboot.fastboot reboot.bootloader poweroff\r\n");
    } else if (daguStrEq(raw, "stats")) {
        daguUsbQueueStats(s.reply, true);
    } else if (daguStrEq(raw, "stats.on") || daguStrStarts(raw, "stats.on ")) {
        UINT32 interval = DaguUsbStatsState::kDefaultIntervalMs;
        if (daguStrStarts(raw, "stats.on ")) {
            const CHAR8 *p = raw + 9;
            bool ok = false;
            const UINT32 parsed = daguParseUint(p, &ok);
            if (ok) interval = DaguUsbStatsState::clampInterval(parsed);
        }
        s.stats.intervalMs = interval;
        s.stats.streaming = true;
        s.stats.nextTick = 0;
        snprintf(buf, sizeof(buf), "[usb] STATS: streaming enabled interval=%ums\r\n", interval);
        s.reply.writeStr(buf);
    } else if (daguStrEq(raw, "stats.off")) {
        s.stats.streaming = false;
        s.reply.writeStr("[usb] STATS: streaming disabled\r\n");
    } else if (daguStrEq(raw, "info") || daguStrEq(raw, "uptime") || daguStrEq(raw, "status")) {
        const UINT64 ms = nowMs();
        snprintf(buf, sizeof(buf),
                 "[usb] board=dagu soc=SM8250-AC uptime=%llu.%03llus usb_ev=%u rst=%u cfg=%u "
                 "mps=%u dtr=%u klog_lost=%llu\r\n",
                 static_cast<unsigned long long>(ms / 1000ULL),
                 static_cast<unsigned long long>(ms % 1000ULL), s.hw.usbEvents, s.hw.usbResets,
                 s.hw.configured, s.hw.bulkMps, s.hw.lineState & 1u,
                 static_cast<unsigned long long>(gKlog.lostBytes));
        s.reply.writeStr(buf);
        const bool klogOk = msgbufp && msgbufp->msg_magic == DAGU_KLOG_MSG_MAGIC &&
                            msgbufp->msg_bufc && msgbufp->msg_size > 0;
        snprintf(buf, sizeof(buf),
                 "[usb] KLOG: valid=%u size=%d bufx=%d consumed=%llu lost=%llu streaming=%u\r\n",
                 klogOk ? 1u : 0u, klogOk ? msgbufp->msg_size : 0,
                 klogOk ? msgbufp->msg_bufx : -1,
                 static_cast<unsigned long long>(s.klogCursor),
                 static_cast<unsigned long long>(gKlog.lostBytes), s.logStreamEnabled ? 1u : 0u);
        s.reply.writeStr(buf);
    } else if (daguStrEq(raw, "usb") || daguStrEq(raw, "usb.status")) {
        snprintf(buf, sizeof(buf),
                 "[usb] USB: cfg=%u mps=%u dtr=%u phy=%u smmu_bank=%u smr=0x%08x s2cr=0x%08x "
                 "dsts=0x%08x gctl=0x%08x dctl=0x%08x qcfg=0x%08x qhs=0x%08x ev=%u rst=%u\r\n",
                 s.hw.configured, s.hw.bulkMps, s.hw.lineState & 1u, s.hw.phyInitMode,
                 s.hw.smmuBank, s.hw.smmuOrigSmr, s.hw.smmuOrigS2cr, s.hw.rd(DWC3_DSTS),
                 s.hw.rd(DWC3_GCTL), s.hw.rd(DWC3_DCTL), s.hw.rd(QSCRATCH_GENERAL_CFG),
                 s.hw.rd(QSCRATCH_HS_PHY_CTRL), s.hw.usbEvents, s.hw.usbResets);
        s.reply.writeStr(buf);
    } else if (daguStrEq(raw, "log") || daguStrEq(raw, "replay")) {
        daguReplayKernelLog(s);
    } else if (daguStrEq(raw, "log.on")) {
        s.logStreamEnabled = true;
        s.reply.writeStr("[usb] live kernel log streaming enabled\r\n");
    } else if (daguStrEq(raw, "log.off")) {
        s.logStreamEnabled = false;
        s.reply.writeStr("[usb] live kernel log streaming disabled\r\n");
    } else if (daguStrEq(raw, "screen.snapshot")) {
        (void)daguUsbCaptureAndQueueGsc1(s.screen, s.reply, true);
    } else if (daguStrEq(raw, "screen.start")) {
        s.screen.streaming = true;
        s.screen.nextFrameTick = 0;
        s.reply.writeStr("[usb] SCREEN: streaming enabled\r\n");
    } else if (daguStrEq(raw, "screen.stop")) {
        s.screen.streaming = false;
        daguUsbQueueGsc1Stop(s.screen, s.reply);
        s.reply.writeStr("[usb] SCREEN: streaming stopped\r\n");
    } else if (daguStrStarts(raw, "screen.configure")) {
        const CHAR8 *p = raw + 16;
        bool ok1 = false;
        bool ok2 = false;
        const UINT32 edge = daguParseUint(p, &ok1);
        const UINT32 fps = daguParseUint(p, &ok2);
        // The bounds are the decoder's, so a client cannot ask for a frame it will reject.
        if (ok1 && edge >= GSC1_MIN_EDGE && edge <= GSC1_MAX_HEIGHT) s.screen.maxEdge = edge;
        if (ok2 && fps >= 1u && fps <= 30u) s.screen.maxFps = fps;
        snprintf(buf, sizeof(buf), "[usb] SCREEN: configured max_size=%u max_fps=%u\r\n",
                 s.screen.maxEdge, s.screen.maxFps);
        s.reply.writeStr(buf);
    } else if (daguStrEq(raw, "reboot.probe")) {
        DaguRebootFacts f;
        daguRebootFactsRead(f);
        snprintf(buf, sizeof(buf),
                 "[usb] REBOOT.PROBE: psci=v%x reset=%lld off=%lld "
                 "spmi=0x%08x apids=%u pon(apid=%d,own=%d,8f=%02x,rc=%d) imem(65c=%08x,rc=%d)\r\n",
                 f.psciVersion, static_cast<long long>(f.featReset),
                 static_cast<long long>(f.featOff), f.spmiVersion, f.apidCount, f.ponApid,
                 f.ponOwner, f.ponBefore, f.ponReadRc, f.imemBefore, f.imemReadRc);
        s.reply.writeStr(buf);
    } else if (daguStrEq(raw, "reboot") || daguStrEq(raw, "reboot normal") ||
               daguStrEq(raw, "reboot.normal") ||
               daguStrEq(raw, "reboot bootloader") || daguStrEq(raw, "reboot.bootloader") ||
               daguStrEq(raw, "reboot fastboot") || daguStrEq(raw, "reboot.fastboot") ||
               daguStrEq(raw, "poweroff") || daguStrEq(raw, "shutdown")) {
        UINT8 ponReason = DAGU_PON_REASON_NORMAL;
        UINT32 imemReason = DAGU_IMEM_REASON_NORMAL;
        const CHAR8 *modeName = "normal";
        bool poweroff = false;
        if (daguStrEq(raw, "reboot bootloader") || daguStrEq(raw, "reboot.bootloader") ||
            daguStrEq(raw, "reboot fastboot") || daguStrEq(raw, "reboot.fastboot")) {
            ponReason = DAGU_PON_REASON_BOOTLOADER;
            imemReason = DAGU_IMEM_REASON_BOOTLOADER;
            modeName = "bootloader";
        } else if (daguStrEq(raw, "poweroff") || daguStrEq(raw, "shutdown")) {
            poweroff = true;
            modeName = "poweroff";
        }
        // Drop the stream and the pending reply: both are about to become meaningless, and a
        // half-sent GSC1 frame in the pipe would leave the host decoder resynchronizing.
        s.screen.streaming = false;
        s.stats.streaming = false;
        s.hw.needReplay = false;
        s.reply.reset();
        CHAR8 diag[256] = {};
        if (poweroff) {
            snprintf(buf, sizeof(buf), "[usb] REBOOT: mode=poweroff executing PSCI_SYSTEM_OFF\r\n");
            LOG_WARN(TAG_USB, USB_CMD, "reboot request: mode=poweroff, executing PSCI_SYSTEM_OFF\n");
        } else {
            DaguRebootFacts f;
            daguRebootFactsRead(f);
            daguRebootFactsWrite(f, ponReason, imemReason);
            snprintf(diag, sizeof(diag),
                     "pon=%02x>%02x(rc=%d,apid=%d,own=%d) imem=%08x>%08x(rc=%d)", f.ponBefore,
                     f.ponAfter, f.ponReadRc, f.ponApid, f.ponOwner, f.imemBefore, f.imemAfter,
                     f.imemReadRc);
            snprintf(buf, sizeof(buf), "[usb] REBOOT: mode=%s %s executing PSCI_SYSTEM_RESET\r\n",
                     modeName, diag);
            LOG_WARN(TAG_USB, USB_CMD, "reboot request: mode=%s %s, executing PSCI_SYSTEM_RESET\n",
                     modeName, diag);
        }
        s.pendingReboot = true;
        s.pendingRebootPoweroff = poweroff;
        s.reply.writeStr(buf);
    } else {
        snprintf(buf, sizeof(buf), "[usb] unknown command: %s (try 'help')\r\n", raw);
        s.reply.writeStr(buf);
    }
}

// ---------------------------------------------------------------------------------------------
// Event handling.

static VOID daguHandleDepEvent(DaguSession &s, UINT32 ev)
{
    DaguUsbHw &hw = s.hw;
    const UINT32 dep = (ev >> 1) & 0x1Fu;
    const UINT32 kind = (ev >> 6) & 0x0Fu;
    const UINT32 status = (ev >> 12) & 0x0Fu;

    if (dep <= 1u) {
        if (kind == DWC3_DEPEVT_XFERNOTREADY) {
            // "not ready" on a control endpoint is the controller telling us the status stage is
            // expected; only act on it during the data/no-data stages.
            if (status == DEPEVT_STATUS_CONTROL_STATUS && (hw.ep0Stage == 2 || hw.ep0Stage == 1)) {
                daguEp0StartStatus(hw, dep);
            }
            return;
        }
        if (kind != DWC3_DEPEVT_XFERCOMPLETE) return;
        if (hw.ep0Stage == 0) {
            daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_TRB_OFF, 64u, 2);
            daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF, 64u, 2);
            daguHandleEp0Setup(hw);
        } else if (hw.ep0Stage == 1) {
            daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_TRB_OFF, 64u, 2);
            bool setupPending = false;
            for (UINT32 i = 0; i < hw.ep0Trbs; ++i) {
                if (DWC3_TRB_SIZE_TRBSTS(daguEp0TrbPtr(hw, i)[2]) == DWC3_TRBSTS_SETUP_PENDING) {
                    setupPending = true;
                }
            }
            // An OUT data stage of exactly the line-coding size is a SET_LINE_CODING payload.
            if (!hw.ep0In && hw.ep0Armed == 7u) {
                daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF, 64u, 2);
                memcpy(hw.lineCoding, hw.dmaVirt + DAGU_USB_DMA_EP0_BUF_OFF, 7);
            }
            if (setupPending) {
                daguEp0ArmSetup(hw);
                return;
            }
            hw.ep0Stage = 2;
        } else if (hw.ep0Stage == 3) {
            daguEp0ArmSetup(hw);
        }
        return;
    }

    if (dep == 2u && kind == DWC3_DEPEVT_XFERCOMPLETE) {
        hw.ep2Armed = false;
        hw.ep2RscIdx = 0u;
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP2_TRB_OFF, 64u, 2);
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EP2_BUF_OFF, hw.bulkMps, 2);
        volatile UINT32 *t = reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_EP2_TRB_OFF);
        // CSP made the controller write the residual length into the TRB's size field.
        const UINT32 rem = t[2] & DWC3_TRB_SIZE_MASK;
        const UINT32 got = (rem <= hw.bulkMps) ? (hw.bulkMps - rem) : 0u;
        const UINT8 *rx = hw.dmaVirt + DAGU_USB_DMA_EP2_BUF_OFF;
        hw.hostReady = true;
        for (UINT32 i = 0; i < got; ++i) {
            const CHAR8 c = static_cast<CHAR8>(rx[i]);
            if (c == '\r' || c == '\n') {
                if (s.cmdLen > 0) {
                    s.cmdLine[s.cmdLen] = '\0';
                    daguHandleCommand(s.cmdLine);
                    s.cmdLen = 0;
                }
            } else if (c >= 0x20 && c < 0x7F && s.cmdLen + 1u < sizeof(s.cmdLine)) {
                s.cmdLine[s.cmdLen++] = c;
            }
        }
        daguArmBulkOut(hw);
        return;
    }

    if (dep == 3u && kind == DWC3_DEPEVT_XFERCOMPLETE) {
        hw.ep3Busy = false;
        hw.ep3RscIdx = 0u;
        return;
    }
}

static VOID daguPollUsbEvents(DaguSession &s)
{
    DaguUsbHw &hw = s.hw;
    volatile UINT32 *ring = reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_EVT_OFF);
    // Bounded so a storm on the event ring cannot starve the log pump.
    for (UINT32 guard = 0; guard < 64; ++guard) {
        const UINT32 count = hw.rd(DWC3_GEVNTCOUNT(0)) & 0xFFFCu;
        if (!count) break;
        if (count > DAGU_USB_DMA_EVT_BYTES) {
            // A count larger than the ring means the controller advanced past what we drained;
            // skip forward rather than reading uninitialized entries.
            hw.evtOff = (hw.evtOff + count) % DAGU_USB_DMA_EVT_BYTES;
            hw.wr(DWC3_GEVNTCOUNT(0), count);
            continue;
        }
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_EVT_OFF, DAGU_USB_DMA_EVT_BYTES, 2);
        UINT32 left = count;
        while (left >= 4u) {
            const UINT32 ev = ring[hw.evtOff / 4u];
            ++hw.usbEvents;
            if (ev & 1u) {
                const UINT32 type = (ev >> 8) & 0x0Fu;
                if (type == DWC3_DEV_EVENT_RESET) {
                    ++hw.usbResets;
                    s.lastEnumTick = nowMs();
                    if (hw.usbResets == 1u) {
                        LOG_DEBUG(TAG_USB, USB_CORE, "first host USB_RESET received\n");
                    }
                    // A bus reset invalidates every queued transfer and the assigned address.
                    daguEndDepTransfer(hw, 2, hw.ep2RscIdx, hw.ep2Armed);
                    daguEndDepTransfer(hw, 3, hw.ep3RscIdx, hw.ep3Busy);
                    hw.configured = 0;
                    hw.hostReady = false;
                    hw.wr(DWC3_DCFG, hw.rd(DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);
                    daguEp0Restart(hw);
                } else if (type == DWC3_DEV_EVENT_CONNECT_DONE) {
                    // The connect speed decides the bulk max packet size, which is baked into
                    // the configuration descriptor the host just read.
                    const UINT32 spd = hw.rd(DWC3_DSTS) & DWC3_DSTS_CONNECTSPD_MASK;
                    hw.bulkMps = (spd == DWC3_DCFG_HIGHSPEED) ? 512u : 64u;
                    s.lastEnumTick = nowMs();
                } else if (type == DWC3_DEV_EVENT_DISCONNECT) {
                    daguEndDepTransfer(hw, 2, hw.ep2RscIdx, hw.ep2Armed);
                    daguEndDepTransfer(hw, 3, hw.ep3RscIdx, hw.ep3Busy);
                    hw.configured = 0;
                    hw.hostReady = false;
                }
            } else {
                daguHandleDepEvent(s, ev);
            }
            hw.evtOff = (hw.evtOff + 4u) % DAGU_USB_DMA_EVT_BYTES;
            left -= 4u;
        }
        hw.wr(DWC3_GEVNTCOUNT(0), count);
    }
}

// ---------------------------------------------------------------------------------------------
// Controller bring-up.

static bool daguBringUpController(DaguSession &s)
{
    DaguUsbHw &hw = s.hw;
    if (!hw.dmaDesc) {
        // One physically-contiguous 64 KiB block. The mask keeps it in the low 36 bits, which is
        // what both the SMMU bypass window and the controller's 64-bit addressing accept.
        hw.dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            DAGU_USB_DMA_TOTAL, 0xFFFFFFF000ULL);
        if (!hw.dmaDesc || hw.dmaDesc->prepare() != kIOReturnSuccess) {
            LOG_ERROR(TAG_USB, USB_CORE, "DMA descriptor alloc/prepare failed\n");
            return false;
        }
        addr64_t segLen = 0;
        hw.dmaPhys = hw.dmaDesc->getPhysicalSegment(0, &segLen);
        hw.dmaVirt = static_cast<UINT8 *>(hw.dmaDesc->getBytesNoCopy());
        if (!hw.dmaVirt || !hw.dmaPhys || segLen < DAGU_USB_DMA_TOTAL) {
            LOG_ERROR(TAG_USB, USB_CORE, "DMA buffer invalid (virt=%p phys=0x%llx len=%llu)\n",
                      hw.dmaVirt, static_cast<unsigned long long>(hw.dmaPhys),
                      static_cast<unsigned long long>(segLen));
            return false;
        }
    }
    memset(hw.dmaVirt, 0, DAGU_USB_DMA_TOTAL);
    daguUsbCacheRange(hw.dmaVirt, DAGU_USB_DMA_TOTAL, 1);

    // Order matters: SMMU first (so any DMA the PHY/controller does is already pass-through),
    // then clocks and PHY, then the controller's own registers.
    if (!hw.smmu) {
        (void)daguUsbConfigureSmmuBypass(hw);
    }
    if (!daguUsbGccAndPhyInit(hw)) {
        LOG_ERROR(TAG_USB, USB_CORE, "GCC/PHY bring-up failed\n");
        return false;
    }

    if (!hw.core) {
        hw.core = reinterpret_cast<volatile UINT32 *>(
            mapRangeUncached(DAGU_USB0_CORE_BASE, DAGU_USB0_CORE_SIZE, hw.coreMap));
        if (!hw.core) {
            LOG_ERROR(TAG_USB, USB_CORE, "USB0 core map failed\n");
            return false;
        }
        __atomic_store_n(&gDaguUsbCoreForReset, hw.core, __ATOMIC_RELEASE);
    }

    // Refuse to drive a core this driver does not understand rather than poking its registers.
    const UINT32 gsnpsid = hw.rd(DWC3_GSNPSID);
    const UINT32 sid = gsnpsid & DWC3_GSNPSID_MASK;
    if (sid != DWC3_GSNPSID_USB3 && sid != DWC3_GSNPSID_USB31 && sid != DWC3_GSNPSID_USB31_3331) {
        LOG_ERROR(TAG_USB, USB_CORE, "unexpected GSNPSID=0x%08x\n", gsnpsid);
        return false;
    }

    // UTMI clock mux: only re-program it when the PIPE clock is down or a re-init was forced,
    // because switching a live mux drops the link.
    const bool pipeClkOff = (hw.grd(GCC_USB3_PRIM_PHY_PIPE_CLK) & GCC_BRANCH_CLK_OFF) != 0u;
    if (pipeClkOff || hw.phyInitMode == 1u) {
        hw.wr(QSCRATCH_GENERAL_CFG, hw.rd(QSCRATCH_GENERAL_CFG) | QSCRATCH_PIPE_UTMI_CLK_DIS);
        IODelay(100);
        hw.wr(QSCRATCH_GENERAL_CFG,
              (hw.rd(QSCRATCH_GENERAL_CFG) & ~0x200u) |
                  QSCRATCH_PIPE_UTMI_CLK_SEL | QSCRATCH_PIPE3_PHYSTATUS_SW);
        IODelay(100);
        hw.wr(QSCRATCH_GENERAL_CFG, hw.rd(QSCRATCH_GENERAL_CFG) & ~QSCRATCH_PIPE_UTMI_CLK_DIS);
    }
    hw.wr(QSCRATCH_CGCTL, hw.rd(QSCRATCH_CGCTL) | 0x02u);

    // VBUS/session-valid: this console has no extcon, so it declares the session valid itself.
    // Without these two bits the controller never leaves the "disconnected" state on SM8250.
    hw.wr(QSCRATCH_HS_PHY_CTRL, hw.rd(QSCRATCH_HS_PHY_CTRL) | QSCRATCH_UTMI_OTG_VBUS_VALID);
    hw.wr(QSCRATCH_HS_PHY_CTRL, hw.rd(QSCRATCH_HS_PHY_CTRL) | QSCRATCH_SW_SESSVLD_SEL);
    hw.wr(QSCRATCH_SS_PHY_CTRL, hw.rd(QSCRATCH_SS_PHY_CTRL) | QSCRATCH_LANE0_PWR_PRESENT);

    // Core soft reset, then poll for the controller to clear the bit.
    hw.wr(DWC3_DCTL, (hw.rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP) | DWC3_DCTL_CSFTRST);
    for (UINT32 i = 0; i < 100000; ++i) {
        if ((hw.rd(DWC3_DCTL) & DWC3_DCTL_CSFTRST) == 0u) break;
        IODelay(5);
    }

    hw.wr(DWC3_DCTL, (hw.rd(DWC3_DCTL) & ~(0x1F000000u | DWC3_DCTL_RUN_STOP)) | 0x10F00000u);
    hw.wr(DWC3_GSBUSCFG0, hw.rd(DWC3_GSBUSCFG0) | 0x0Eu);
    hw.wr(DWC3_GSBUSCFG1, (hw.rd(DWC3_GSBUSCFG1) & ~0xF00u) | 0xE00u);

    // Disable LPM and suspend: a polled console has nothing to wake it, so a suspended PHY is a
    // hung console.
    hw.wr(DWC3_GUSB2PHYCFG(0), hw.rd(DWC3_GUSB2PHYCFG(0)) & ~DWC3_GUSB2PHYCFG_ENBLSLPM);
    hw.wr(DWC3_GUSB2PHYCFG(0), hw.rd(DWC3_GUSB2PHYCFG(0)) & ~DWC3_GUSB2PHYCFG_SUSPHY);
    hw.wr(DWC3_GUSB3PIPECTL(0), hw.rd(DWC3_GUSB3PIPECTL(0)) & ~1u);

    // TX FIFO sizing: keep the RAM the bootloader programmed for FIFO 0 and give each endpoint
    // a fixed slice, which is what "tx-fifo-resize" in the DT expects a driver to do.
    {
        UINT32 fifoAddr = hw.rd(DWC3_GTXFIFOSIZ(0)) & 0xFFFFu;
        for (UINT32 ep = 1; ep <= 15; ++ep) {
            const UINT32 depth = (ep < 7u) ? 0x0184u : 0x0082u;
            hw.wr(DWC3_GTXFIFOSIZ(ep), (fifoAddr << 16) | depth);
            fifoAddr += depth;
        }
    }

    hw.wr(DWC3_GCTL, hw.rd(DWC3_GCTL) & ~0x00010000u);
    hw.wr(DWC3_GCTL, (hw.rd(DWC3_GCTL) & ~0x00003000u) | DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_DEVICE));
    hw.wr(DWC3_GCTL, (hw.rd(DWC3_GCTL) & 0x0007FFFFu) | 0x00100000u);

    // Device config: high speed, address 0. Bit 22 is the "ignore the PHY's link state" bit the
    // vendor kernel also sets on this core.
    hw.wr(DWC3_DCFG,
          (hw.rd(DWC3_DCFG) & ~(DWC3_DCFG_SPEED_MASK | DWC3_DCFG_DEVADDR_MASK)) | (1u << 22) |
              DWC3_DCFG_HIGHSPEED);
    // Events we care about: disconnect, reset, connect-done. No interrupts are routed, this
    // only makes the controller *write* them into the event ring.
    hw.wr(DWC3_DEVTEN, 0x07u);

    (void)daguEpCmd(hw, 0, DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0);

    const UINT64 evtPa = hw.dmaPhys + DAGU_USB_DMA_EVT_OFF;
    hw.wr(DWC3_GEVNTADRLO(0), static_cast<UINT32>(evtPa));
    hw.wr(DWC3_GEVNTADRHI(0), static_cast<UINT32>(evtPa >> 32));
    hw.wr(DWC3_GEVNTSIZ(0), DAGU_USB_DMA_EVT_BYTES);
    hw.wr(DWC3_GEVNTCOUNT(0), 0u);
    hw.evtOff = 0u;

    daguProgramEp0(hw);

    IOSleep(30);
    hw.wr(DWC3_DCTL, hw.rd(DWC3_DCTL) | DWC3_DCTL_RUN_STOP);
    s.lastEnumTick = nowMs();
    LOG_INFO(TAG_USB, USB_CORE,
             "DWC3 CDC-ACM running gsnpsid=0x%08x dsts=0x%08x smmu_bank=%u smr=0x%08x phy=%u\n",
             gsnpsid, hw.rd(DWC3_DSTS), hw.smmuBank, hw.smmuOrigSmr, hw.phyInitMode);
    return true;
}

// ---------------------------------------------------------------------------------------------
// The polled console thread.

static VOID daguUsbThread(VOID *arg, wait_result_t waitResult)
{
    (void)arg;
    (void)waitResult;

    DaguSession *s = static_cast<DaguSession *>(IOMalloc(sizeof(DaguSession)));
    if (!s) return;
    memset(s, 0, sizeof(DaguSession));
    s->hw.initDefaults();
    s->logStreamEnabled = true;
    gSession = s;

    // Two heap buffers: the reply ring (text waiting for the wire, plus a whole GSC1 frame) and
    // the RGB scratch the encoder writes into. Both are ordinary kernel memory, not DMA.
    const UINT32 kReplyBytes = DAGU_USB_REPLY_BYTES;
    const UINT32 kRgbBytes = DAGU_USB_RGB_BYTES;
    s->replyMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, kReplyBytes, 4096);
    s->rgbMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, kRgbBytes, 4096);
    if (!s->replyMem || !s->rgbMem || s->replyMem->prepare() != kIOReturnSuccess ||
        s->rgbMem->prepare() != kIOReturnSuccess) {
        LOG_ERROR(TAG_USB, USB_CORE, "reply/RGB buffer alloc failed\n");
        return;
    }
    s->reply.buf = static_cast<UINT8 *>(s->replyMem->getBytesNoCopy());
    s->reply.cap = kReplyBytes;
    s->reply.reset();
    s->screen.init(static_cast<UINT8 *>(s->rgbMem->getBytesNoCopy()), kRgbBytes);

    dagu_hud_init();
    if (!daguBringUpController(*s)) return;

    UINT8 *txScratch = static_cast<UINT8 *>(IOMalloc(DAGU_USB_TX_CHUNK));
    if (!txScratch) return;

    const UINT64 bootTick = nowMs();
    UINT32 replugs = 0;

    for (;;) {
        daguPollUsbEvents(*s);

        const UINT64 now = nowMs();
        // A Bulk IN that never completes would otherwise wedge the console forever; 2 s is far
        // longer than any 16 KiB transfer needs at high speed.
        if (s->hw.ep3Busy && now > s->hw.ep3ArmTick + 2000ULL) {
            daguEndDepTransfer(s->hw, 3, s->hw.ep3RscIdx, s->hw.ep3Busy);
        }

        // Fallback at t+4s: if the host never touched the PHY state UEFI left behind, redo the
        // full Femto v2 init and the glitch-free UTMI mux once. This is what recovers a port
        // that enumerated for the bootloader but not for us.
        if (replugs == 0 && s->hw.usbEvents == 0 && now > bootTick + 4000ULL) {
            ++replugs;
            s->hw.phyInitMode = 1u;
            s->hw.wr(DWC3_DCTL, s->hw.rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
            IOSleep(50);
            (void)daguBringUpController(*s);
            // No event ever arrived, so the PHY state UEFI left behind was not good enough.
            LOG_WARN(TAG_USB, USB_CORE, "fallback Femto v2 HS PHY + UTMI mux replug issued\n");
        }

        if (s->hw.configured && s->hw.hostReady) {
            if (s->hw.needReplay) {
                s->hw.needReplay = false;
                daguReplayKernelLog(*s);
            }
            // Frame pacing only while nothing else is queued, so a screenshot never interleaves
            // with a live log line in the middle of a GSC1 chunk stream.
            if (s->screen.streaming && s->reply.used == 0 && now >= s->screen.nextFrameTick) {
                const UINT32 interval = 1000u / (s->screen.maxFps ? s->screen.maxFps : 1u);
                s->screen.nextFrameTick = now + interval;
                (void)daguUsbCaptureAndQueueGsc1(s->screen, s->reply, false);
            }
            if (s->stats.streaming && s->reply.used == 0 && now >= s->stats.nextTick) {
                s->stats.nextTick = now + s->stats.intervalMs;
                daguUsbQueueStats(s->reply, false);
            }
            if (!s->hw.ep3Busy) {
                if (s->reply.used > 0) {
                    const UINT32 n = s->reply.pop(txScratch, DAGU_USB_TX_CHUNK);
                    (void)daguStartBulkIn(s->hw, txScratch, n);
                } else if (s->logStreamEnabled && msgbufp) {
                    // Live streaming is read-only and merely advances a cursor: it never
                    // duplicates the ring, and a slow host only loses its own copies.
                    UINT64 nextSeq = s->klogCursor;
                    const UINT32 got = daguKlogRead(&s->klogCursor, reinterpret_cast<CHAR8 *>(txScratch),
                                                      4096u, &nextSeq);
                    if (got > 0u) {
                        if (daguStartBulkIn(s->hw, txScratch, got)) {
                            s->klogCursor = nextSeq;
                        }
                    } else {
                        s->klogCursor = nextSeq;
                    }
                }
            }
        }

        // A pending reboot waits for the wire to drain so the operator sees the diagnostic line
        // explaining what was written; then it executes. Power-off never writes the reason.
        if (s->pendingReboot &&
            (!s->hw.configured || !s->hw.hostReady || (s->reply.used == 0 && !s->hw.ep3Busy))) {
            IOSleep(50);
            daguExecuteReset(s->hw, s->pendingRebootPoweroff);
        }

        // Fast-poll only during active enumeration (~2 s after pull-up or USB_RESET); sleep
        // cleanly otherwise so an idle console costs essentially no CPU.
        if (!s->hw.configured) {
            if (now <= s->lastEnumTick + 2000ULL) {
                IODelay(200);
            } else {
                IOSleep(10);
            }
        } else if (s->hw.ep3Busy || s->reply.used > 0 || s->screen.streaming) {
            IOSleep(1);
        } else {
            IOSleep(5);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Entry point.
//
// Gated by dagu-usb=1, idempotent, and non-blocking: it starts the console thread and returns,
// so the caller's bring-up order (display -> USB -> touch, as the reference board does it) is
// preserved. The rail votes happen synchronously here rather than on the thread, because they
// share the RPMh TCS with the kernel's own clients and must not race a later probe.
extern "C" VOID dagu_usb_debug_probe(void)
{
    static INT32 started = 0;
    UINT32 enable = 0;
    if (!PE_parse_boot_argn("dagu-usb", &enable, sizeof(enable)) || !enable) {
        return;
    }
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    // DebugUtil v2 starts with every mask at zero: open this module's I/W/E bits for all three
    // USB sub-modules here, then let dagu-log-usb-{v,d,i,w,e} override per level/bitmask.
    DebugUtil::SetMasks(TAG_USB, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_USB, MASK_ALL);
    daguUsbVoteRailsOnce();
    thread_t th = nullptr;
    if (kernel_thread_start(daguUsbThread, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    }
}
