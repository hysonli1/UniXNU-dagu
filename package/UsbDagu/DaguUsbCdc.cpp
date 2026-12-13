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
// The usbmux wire core. Its version-frame codec (parse + build) and its device-side TCP state
// machine are both pinned byte for byte by package/UsbDagu/tests, which is why this file only
// decides *when* to feed them and *what* to do with the action they report.
#include "DaguUsbMux.h"
#include "DaguUsbHostMarker.h"
#include "DaguUsbWire.h"

// DebugUtil v2: the module's log masks default to all-zero, so this driver opens its own
// I/W/E bits for every USB sub-module at the probe entry (dagu_usb_debug_probe) and then
// lets dagu-log-usb-{v,d,i,w,e} override them.
#include "DebugUtil/DebugUtil.h"
// The trace ring (v2): `trace.dump <first> <count>` pages out fixed-width E lines straight
// into the reply ring, so this console needs DumpPage() and the page-size contract by name.
#include "DebugUtil/DebugTrace.h"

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

// XNU's in-kernel socket KPI (bsd/sys/kpi_socket.h, implemented in bsd/kern/kpi_socket.c): the
// interface Apple's own device-side usbmux kext forwards lockdown connections through, and the
// only way this driver may open a socket at all -- a kernel socket needs no file descriptor, no
// process and no userland. The prototypes are spelled out here rather than included for exactly
// the reason the msgbuf layout below is: kpi_socket.h drags in the whole bsd socket header stack
// (sys/socket.h, sys/mbuf.h, sys/uio.h, ...) which collides with the libkern declarations above.
// Types are ABI-compatible: daguSocketRef is socket_t, INT32 is errno_t, UINTN is size_t, and the
// two structs passed by pointer are defined (byte for byte) next to the usbmux glue below.
typedef void *daguSocketRef;
INT32 sock_socket(INT32 domain, INT32 type, INT32 protocol, void *callback, void *cookie,
                  daguSocketRef *newSo);
INT32 sock_connect(daguSocketRef so, const void *to, INT32 flags);
INT32 sock_send(daguSocketRef so, const void *msg, INT32 flags, UINTN *sentLen);
INT32 sock_receive(daguSocketRef so, void *msg, INT32 flags, UINTN *recvLen);
INT32 sock_ioctl(daguSocketRef so, UINTN request, void *argp);
/* bsd/kern/kpi_socket.c: shutdown(2) equivalent; used for the graceful half-close on a host
 * FIN (v39). Exported (`nm`: S _sock_shutdown). */
INT32 sock_shutdown(daguSocketRef so, INT32 how);
INT32 sock_isconnected(daguSocketRef so);
VOID sock_close(daguSocketRef so);

// XNU's process-name KPI (bsd/sys/proc.h: `void proc_name(int pid, char *buf, int size)`), used by
// `usb.procs` to prove whether launchd/lockdownd exist without walking `struct proc` (whose layout
// this file must not depend on). Note the return type: it is void, not int -- a pid that names no
// process leaves the buffer empty because proc_name() bzero()s it first and proc_find() returns
// PROC_NULL. proc_find() is a pidhash lookup, so a 1..2048 scan is a diagnostic cost, not a per-event
// one; `usb.procs` is the only caller and it is a manual console command.
VOID proc_name(INT32 pid, CHAR8 *buf, INT32 size);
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

// XNU's global TCP counters (bsd/netinet/tcp_var.h:1047 `struct tcpstat { ... }`, definition
// `extern struct tcpstat tcpstat;` at :1614). Read-only, and spelled out rather than included for
// exactly the reason the msgbuf layout above is: tcp_var.h drags in the whole BSD header stack that
// collides with the libkern declarations this translation unit already has to work around (see the
// kpi_socket note next to the socket prototypes).
//
// The mirror is the header's field order verbatim, up to and including tcps_listendrop (+240).
// Every field in that range is u_int32_t at 4-byte alignment, so no padding can appear between them
// and the offsets are exactly the header's order -- the comment on each line is that order, not a
// private assumption. A partial struct with hand-counted skips is how a counter silently becomes a
// different counter, so the whole prefix is written out. Pinned to out/feeds/xnu-b7545ced.
//
// What `usb.tcpstat` / `usb.accepttest` read out of it: tcps_accepts (+4, incremented when a child
// moves from so_incomp to so_comp), tcps_connattempt/tcps_connects/tcps_closed (the handshake's own
// story), tcps_drops/tcps_conndrops (an embryonic child dropped -- the other shape of H2),
// tcps_listendrop (accept-queue overflow), tcps_rcvtotal/tcps_sndtotal/tcps_rcvbadsum (are packets
// really moving at all).
struct DaguTcpStatMirror {
    UINT32 tcps_connattempt;      /* +0   connections initiated */
    UINT32 tcps_accepts;          /* +4   children created from a listener <- the discriminator */
    UINT32 tcps_connects;         /* +8   connections established */
    UINT32 tcps_drops;            /* +12  connections dropped */
    UINT32 tcps_conndrops;        /* +16  embryonic connections dropped */
    UINT32 tcps_closed;           /* +20  conn. closed (includes drops) */
    UINT32 tcps_segstimed;        /* +24 */
    UINT32 tcps_rttupdated;       /* +28 */
    UINT32 tcps_delack;           /* +32 */
    UINT32 tcps_timeoutdrop;      /* +36 */
    UINT32 tcps_rexmttimeo;       /* +40 */
    UINT32 tcps_persisttimeo;     /* +44 */
    UINT32 tcps_keeptimeo;        /* +48 */
    UINT32 tcps_keepprobe;        /* +52 */
    UINT32 tcps_keepdrops;        /* +56 */
    UINT32 tcps_sndtotal;         /* +60  total packets sent */
    UINT32 tcps_sndpack;          /* +64 */
    UINT32 tcps_sndbyte;          /* +68 */
    UINT32 tcps_sndrexmitpack;    /* +72 */
    UINT32 tcps_sndrexmitbyte;    /* +76 */
    UINT32 tcps_sndacks;          /* +80 */
    UINT32 tcps_sndprobe;         /* +84 */
    UINT32 tcps_sndurg;           /* +88 */
    UINT32 tcps_sndwinup;         /* +92 */
    UINT32 tcps_sndctrl;          /* +96 */
    UINT32 tcps_rcvtotal;         /* +100 total packets received */
    UINT32 tcps_rcvpack;          /* +104 */
    UINT32 tcps_rcvbyte;          /* +108 */
    UINT32 tcps_rcvbadsum;        /* +112 packets received with ccksum errs */
    UINT32 tcps_rcvbadoff;        /* +116 */
    UINT32 tcps_rcvmemdrop;       /* +120 */
    UINT32 tcps_rcvshort;         /* +124 */
    UINT32 tcps_rcvduppack;       /* +128 */
    UINT32 tcps_rcvdupbyte;       /* +132 */
    UINT32 tcps_rcvpartduppack;   /* +136 */
    UINT32 tcps_rcvpartdupbyte;   /* +140 */
    UINT32 tcps_rcvoopack;        /* +144 */
    UINT32 tcps_rcvoobyte;        /* +148 */
    UINT32 tcps_rcvpackafterwin;  /* +152 */
    UINT32 tcps_rcvbyteafterwin;  /* +156 */
    UINT32 tcps_rcvafterclose;    /* +160 */
    UINT32 tcps_rcvwinprobe;      /* +164 */
    UINT32 tcps_rcvdupack;        /* +168 */
    UINT32 tcps_rcvacktoomuch;    /* +172 */
    UINT32 tcps_rcvackpack;       /* +176 */
    UINT32 tcps_rcvackbyte;       /* +180 */
    UINT32 tcps_rcvwinupd;        /* +184 */
    UINT32 tcps_pawsdrop;         /* +188 */
    UINT32 tcps_predack;          /* +192 */
    UINT32 tcps_preddat;          /* +196 */
    UINT32 tcps_pcbcachemiss;     /* +200 */
    UINT32 tcps_cachedrtt;        /* +204 */
    UINT32 tcps_cachedrttvar;     /* +208 */
    UINT32 tcps_cachedssthresh;   /* +212 */
    UINT32 tcps_usedrtt;          /* +216 */
    UINT32 tcps_usedrttvar;       /* +220 */
    UINT32 tcps_usedssthresh;     /* +224 */
    UINT32 tcps_persistdrop;      /* +228 */
    UINT32 tcps_badsyn;           /* +232 */
    UINT32 tcps_mturesent;        /* +236 */
    UINT32 tcps_listendrop;       /* +240 listen queue overflows */
};
extern "C" struct DaguTcpStatMirror tcpstat;

// ---------------------------------------------------------------------------------------------
// The three read-only process queries behind `usb.procs` (ppid/status) and `usb.fd`.
//
// bsd/kern/proc_info.c keeps proc_pidinfo()/proc_pidfdinfo() to itself -- the protos at :148-149
// are `static int __attribute__((noinline))` and nm shows them as local symbols -- and they
// copyout() into user space, so neither an in-kernel caller nor this file can use them.
// patches/xnu/dagu-procdiag-export.patch therefore adds these three wrappers *inside* that file:
// they call the very fillers those two use (proc_pidbsdinfo, proc_fdlist_internal,
// fp_get_ftype+fill_socketinfo) and write the flat structs below into kernel memory. That is why
// this driver never has to know struct proc / struct socket / struct proc_bsdinfo layouts -- the
// ABI is these four scalars and three small PODs, mirrored verbatim in the patch
// (grep DAGU_PROCDIAG_VERSION on both sides; change both or neither).
#define DAGU_PROCDIAG_VERSION 5

struct DaguProcSummary {
    UINT32 pid;
    UINT32 ppid;
    UINT32 status; /* pbi_status: 5 = SZOMB, i.e. the pid is a zombie */
    UINT32 nfiles; /* 0 for a zombie: its p_fd is already gone */
    UINT32 threadnum; /* v33: task thread count, 0 when the task is gone */
    UINT32 rsvd;      /* keeps the two UINT64 below 8-byte aligned */
    UINT64 userNs;    /* v33: total user time, converted for us by the kernel helper */
    UINT64 systemNs;  /* v33: total system time */
};

struct DaguFdEntry {
    INT32 fd;
    UINT32 type; /* proc_fdtype (DTYPE_*) */
};

struct DaguFdSocket {
    INT32 fd;
    INT32 family;
    INT32 type;
    INT32 protocol;
    INT32 state;
    INT32 qlen;
    INT32 incqlen;
    INT32 kind; /* SOCKINFO_GENERIC(0)/IN(1)/TCP(2)/UN(3) */
    UINT32 lport; /* host order */
    UINT32 fport; /* host order */
    UINT64 so;    /* opaque handle = VM_KERNEL_ADDRHASH(socket), comparable across pids */
};

// v35: one thread's machine state, as the kernel helper fills it from ARM_THREAD_STATE64.
// v36: plus the raw state block it came from -- 34 UINT64 words (68 UINT32 = 272 B, the whole
// arm_thread_state64: x[29], fp, lr, sp, pc, then cpsr|flags<<32) and the word count the kernel
// reported back. `usb.thr <pid> raw` prints it so the named pc/lr/sp can be checked against the
// bytes instead of trusted (word index 30 = lr, 31 = sp, 32 = pc for this flavor).
struct DaguThrRec {
    UINT64 tid;
    UINT64 pc;
    UINT64 lr;
    UINT64 sp;
    UINT32 cpsr;
    UINT32 pad;
    UINT64 raw[34];
    UINT32 rawCount;
    UINT32 rsvd;
};

extern "C" {
INT32 dagu_proc_summary(INT32 pid, struct DaguProcSummary *out);
INT32 dagu_proc_fdlist(INT32 pid, struct DaguFdEntry *out, INT32 maxfds, INT32 *count);
INT32 dagu_proc_fd_vnode(INT32 pid, INT32 fd, CHAR8 *out, INT32 outlen);
INT32 dagu_proc_fd_socket(INT32 pid, INT32 fd, struct DaguFdSocket *out);
INT32 dagu_proc_thread_state(INT32 pid, struct DaguThrRec *out, INT32 max, INT32 *count);
INT32 dagu_read_user(INT32 pid, UINT64 addr, VOID *buf, UINTN len, UINTN *outlen);
/* v46: process signalling for the pairing retry (`usb.kill`). All three are exported by this kernel
 * (`nm -g kernel.macho`: S _proc_find, S _proc_rele, S _psignal, S _proc_name); they are declared
 * with an opaque struct because <sys/proc_internal.h> is kernel-private and the console only ever
 * passes the pointer straight back. proc_find() takes a reference that proc_rele() drops. */
struct proc;
struct proc *proc_find(INT32 pid);
void proc_rele(struct proc *p);
void psignal(struct proc *p, INT32 sig);
/* proc_name() is already declared by the XNU headers this file includes (`void proc_name(int, char *,
 * int)`), so it is only used here, never redeclared. */
}

// The other half of the v34 diagnostics: one read-only in-kernel file read, for files that describe
// what a stuck daemon was doing (lockdownd's own log first of all). The console has no fd to read a
// path with, so patches/xnu/dagu-filecat-export.patch adds this in bsd/vfs/vfs_syscalls.c: the open
// is FREAD|O_NOFOLLOW, the close carries the same flag and the only I/O request it can build is
// vn_rdwr(UIO_READ, ...). There is no write path in it to misuse. Returns 0 and fills *outlen bytes
// + the whole file's size, or an errno with both cleared.
extern "C" INT32 dagu_cat(const CHAR8 *path, CHAR8 *buf, UINTN buflen, UINTN *outlen,
                          UINT64 *filesize, UINT64 offset);

namespace {

// ---------------------------------------------------------------------------------------------
// Small utilities.

static const CHAR8 *const kUsbStrings[4] = {
    nullptr,
    "Xiaomi",
    "dagu Debug CDC",
    "DAGUDBG01",
};

// `dagu-usb` boot argument, three levels (M3 groundwork):
//   1 = CDC console only — the historic behaviour and the value board.toml ships with, so a boot
//       without any change here behaves exactly as before;
//   2 = handover-ready — still CDC only, still no hardware difference of its own: the level is
//       recorded (log line, `usb` status, BootLog-visible) so the step that will actually arm the
//       native-stack handover can be recognised from a log after the fact;
//   0/absent = the console does not start.
#define DAGU_USB_MODE_OFF 0u
#define DAGU_USB_MODE_CDC 1u
#define DAGU_USB_MODE_HANDOVER 2u
static UINT32 gDaguUsbMode = DAGU_USB_MODE_OFF;

// `dagu-usb-id` picks *which descriptors* the console presents. It is orthogonal to the level
// above: the level decides whether the console runs at all, this one only decides what the host
// sees on the wire.
//   legacy (default, and the only value board.toml uses) = VID 0x1209/0x0001, the 67-byte
//          CDC-only configuration with 2 interfaces. Byte for byte what this console has always
//          put on the wire, so a boot that does not name this key behaves exactly as before;
//   apple  = VID 0x05AC/0x8600, the 98-byte IAD composite configuration with 3 interfaces
//          (CDC control + CDC data + a vendor bulk pair), which is the shape usbmuxd looks for.
#define DAGU_USB_ID_LEGACY 0u
#define DAGU_USB_ID_APPLE 1u
static UINT32 gDaguUsbIdMode = DAGU_USB_ID_LEGACY;

// The one place the mode is spelled as text, so the `usb` status line, `usb.desc` and the log line
// can never disagree about what "1" or "2" means.
static const CHAR8 *daguUsbIdName(UINT32 id)
{
    return (id == DAGU_USB_ID_APPLE) ? "apple" : "legacy";
}

// Re-bring-up watchdog knobs (M3 scaffold, see daguUsbRebringupDue further down). Defined here
// because the `usb.selftest` parser clamps its window against the same budget.
#define DAGU_USB_REBRINGUP_LIMIT_MS 4000u  // hard stop -> re-bring-up budget (the PHY fallback's 4 s)
#define DAGU_USB_HOST_QUIET_MS 2000u       // no host event for this long => treat it as a re-plug
#define DAGU_USB_REINIT_TRY_MAX 3u         // bring-up retries, each one already a full reset
#define DAGU_USB_ENUM_WAIT_MS 3000u        // bounded wait for SET_CONFIGURATION after a re-bring-up
#define DAGU_USB_REINIT_DEFER_MS 100u      // usb.reinit: let the ack drain before the port drops
#define DAGU_USB_REINIT_FLAG_BRINGUP (1u << 0)
#define DAGU_USB_REINIT_FLAG_ENUMERATED (1u << 1)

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
// BootLog durable record (package/common/bootlog/BootLog.cpp).
//
// A teardown takes the only console with it, so both the intent and the outcome have to be on
// media *before* the port goes away. BootLog keeps two independent records and this file uses
// both:
//   * the message area, which every LOG_* line below lands in like any other kernel line, and
//     which boot_log_flush_now() forces out immediately instead of waiting for the writer's
//     400 ms round (BootLog.cpp:577-587);
//   * the 4 KiB state block, where boot_log_step() stores {step_seq, step_id, arg} and syncs
//     *before* the dangerous action (BootLog.cpp:551-565) — the only record left if the box dies
//     mid-sequence.
// Both are weak so the console still links and runs on a build without BootLog.
extern "C" INT32 boot_log_step(UINT32 id, UINT64 arg) __attribute__((weak_import));
extern "C" INT32 boot_log_flush_now(VOID) __attribute__((weak_import));

// Zero-copy scanout (dpu-scanout=2, package/NativeUfs-dagu + patches/dagu-display-scanout-kona.patch):
// the DPU then fetches the compositor's IOSurface instead of this framebuffer, so a screenshot has to
// bring that surface back into the framebuffer first. Weak: a build without the direct-scanout
// display has nothing to copy, and the firmware framebuffer is still the live picture.
extern "C" void native_legacy_direct_snapshot(void) __attribute__((weak_import));
// `stats`' direct-scanout fields, read-only: the display's stage 1 state (bit 31 on = active, low
// bits the context bank, 0xdead000n = the step that refused it) and the frames the display's own
// pipes fetched (native_legacy_formats[5]).
extern "C" volatile UINT32 native_ufs_dpu_state __attribute__((weak_import));
extern "C" volatile UINT32 native_legacy_formats[10] __attribute__((weak_import));

// GPU interrupt state (M6, package/Adreno650/service/A650Publish.cpp): the GIC SPI 300 wiring
// (attached/masked), the fence traffic the ISR served (count/wakes) and the sleeps the submit path
// took (sleeps), plus the hardware faults it latched (errs/hangs) and the OR of every acknowledged
// RBBM_INT_0_STATUS (seen). Weak for the same reason as the two lines above: a board built without
// the Adreno component must still link, and then `stats` simply has no GPU-IRQ line.
extern "C" void dagu_gpu_get_irq_stats(UINT32 *attached, UINT32 *masked, UINT32 *count,
                                      UINT32 *wakes, UINT32 *sleeps, UINT32 *errs,
                                      UINT32 *hangs, UINT32 *seen) __attribute__((weak_import));

// GPU 异步提交遥测（M5，package/Adreno650/service/A650Publish.cpp）：async 开关、已入环水位
// (iss) 和 CP 已写回的 fence (ret)。弱引用理由同上：没链 Adreno 组件时 `stats` 只是少一段尾巴。
extern "C" void dagu_gpu_get_async_stats(UINT32 *async_on, UINT32 *issued,
                                    UINT32 *retired) __attribute__((weak_import));

// v2 GPU 性能计数（package/Adreno650/cp/A650Submit.cpp + A650Ring.cpp）：VM 切换次数、
// 排空耗时（总/峰值，微秒）、wptr 重写与重试/失败次数。全部是 ME 侧累计值，读它们不碰硬件，
// 所以 `stats` 在引擎空闲或挂死时都能打。弱引用理由同上面两组：没链 Adreno 组件时本行不出现。
extern "C" void dagu_gpu_get_perf_stats(uint64_t *vm_switches, uint64_t *vm_drain_us_total,
                                        uint64_t *vm_drain_us_max, uint64_t *wptr_writes,
                                        uint64_t *wptr_retries,
                                        uint64_t *wptr_fails) __attribute__((weak_import));

// v116 遥测（package/Adreno650，v116 新增的可选符号）：环内切表、缓存维护的"做/省"、
// 退休 pass 与 SharedStatus 发布各多少次。返回 true 才表示这份快照有效（provider 在引擎
// 未起来时会返回 false，那时整行不出现）。弱引用理由同上：没链 Adreno 组件时 `stats`
// 只是少这一行，其余输出与行序完全不变。
extern "C" BOOL dagu_gpu_get_v116_stats(UINT64 *cp_sw, UINT64 *cache_flushes,
                                        UINT64 *cache_skips, UINT64 *retire_jobs,
                                        UINT64 *status_pub, UINT32 *flags)
    __attribute__((weak_import));

// step_id is (category << 16) | index. 0x01 and 0x02 belong to the Adreno user client
// (package/Adreno650/service/A650UserClient.cpp:640,1036) and 0x03 to the display glue
// (package/Display/DaguDisplayGlue.cpp:272), so USB takes 0x04.
#define DAGU_BOOTLOG_CAT_USB (0x04u << 16)
#define DAGU_BOOTLOG_STEP_TEARDOWN_BEGIN 1u   // arg = scheduled re-bring-up delay (ms)
#define DAGU_BOOTLOG_STEP_TEARDOWN_DONE 2u    // arg = per-step return-code bitmask
#define DAGU_BOOTLOG_STEP_REINIT_BEGIN 3u     // arg = 0
#define DAGU_BOOTLOG_STEP_REINIT_DONE 4u      // arg = (elapsed_ms << 16) | DAGU_USB_REINIT_* flags
#define DAGU_BOOTLOG_STEP_SELFTEST_DONE 5u    // arg = (elapsed_ms << 16) | DAGU_USB_REINIT_* flags

static VOID daguUsbBootStep(UINT32 step, UINT64 arg)
{
    if (boot_log_step) {
        (void)boot_log_step(DAGU_BOOTLOG_CAT_USB | (step & 0xFFFFu), arg);
    }
}

// Push the message ring out now. Called after the intent line and after the readback lines, so
// the persistent text channel does not depend on the next 400 ms round happening at all.
static VOID daguUsbBootFlush(VOID)
{
    if (boot_log_flush_now) {
        (void)boot_log_flush_now();
    }
}

// ---------------------------------------------------------------------------------------------
// Controller + DMA state.

// One apps_smmu register this console rewrote, with the value it found there. See
// DaguUsbHw::smmuUndo below for why the restore is a journal replay and not a hard-coded list.
struct DaguSmmuUndo {
    UINT32 off;
    UINT32 val;
};
// A bring-up touches at most 8 addresses (3 for the shared bypass bank, 3 for a context bank,
// 2 for the stream slot); 16 leaves room for a bring-up that has to fix both banks.
#define DAGU_SMMU_UNDO_MAX 16u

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

    // Undo journal for apps_smmu. Every SMR/S2CR/CBAR/CBA2R/SCTLR write the bring-up makes is
    // recorded here *once* per address, with the value that was there before it. Restoring means
    // replaying the journal backwards, so the only addresses that can ever be put back are the
    // ones this driver itself changed: a UFS, SDC, QUP or display stream cannot appear here
    // because daguUsbConfigureSmmuBypass already refuses to write those (its whitelist runs
    // first). That is what makes `usb.teardown` safe to hand to a native stack later.
    DaguSmmuUndo smmuUndo[DAGU_SMMU_UNDO_MAX];
    UINT32 smmuUndoCount = 0;
    bool smmuRestored = false;

    // Controller released. Set by daguTearDownController(): while it is set nothing in this file
    // may touch the core, the QSCRATCH wrapper, the SMMU or the event-ring memory.
    bool stopped = false;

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

// Big-endian writer for the one guest protocol that talks big-endian on this wire (usbmux's
// version-negotiation header). Kept beside the little-endian readers so every byte-order
// decision on this file is in one place rather than spread across shift expressions.
//
// Named ...Local, not ...Put: DaguUsbMux.h exports the same emitter as `static inline
// daguBe32Put`, so keeping the plain name here while including that header would redefine it in
// the same translation unit. The two emit identical bytes; this copy stays because the manual
// `usb.vendor ver` probe must not depend on the shared header's naming. Callers below use it.
static VOID daguBe32PutLocal(UINT8 *p, UINT32 v)
{
    p[0] = static_cast<UINT8>(v >> 24);
    p[1] = static_cast<UINT8>(v >> 16);
    p[2] = static_cast<UINT8>(v >> 8);
    p[3] = static_cast<UINT8>(v);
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

// Stream-match slots this console must never write. The UFS group first: losing it loses the
// boot device. Then SDC, the QUP/touch group and the display/MDP group. A stream matching one of
// these under its own SMR mask is skipped by every writer in this file *and* is never journaled,
// which is what keeps the teardown restore from putting a UFS or panel stream back to some
// intermediate value it never had at boot.
static const UINT16 kDaguSmmuProtectedSids[] = {
    0x0060u, 0x00E0u, 0x04E0u,                          // UFS
    0x00C0u, 0x04A0u,                                   // SDC1
    0x0043u, 0x0056u, 0x0076u, 0x05A3u, 0x05B6u,        // QUP group
    0x0800u, 0x0820u, 0x0821u, 0x0822u, 0x0C20u, 0x0C21u, 0x0C22u,  // MDP / display
};
#define DAGU_SMMU_PROTECTED_COUNT (sizeof(kDaguSmmuProtectedSids) / sizeof(kDaguSmmuProtectedSids[0]))

// Does this SMR, with its own mask applied, address one of the protected SIDs?
static bool daguSmmuIsProtected(UINT32 smr)
{
    const UINT32 mask = (smr >> 16) & DAGU_SMMU_SMR_MASK_MASK;
    for (UINT32 p = 0; p < DAGU_SMMU_PROTECTED_COUNT; ++p) {
        if (((smr ^ kDaguSmmuProtectedSids[p]) & DAGU_SMMU_SID_MASK & ~mask) == 0u) return true;
    }
    return false;
}

// Record one address's pre-write value (once) and then write it. Every apps_smmu write in this
// file goes through here, or daguUsbRestoreSmmu would not be able to undo it.
static VOID daguSmmuWrJournaled(DaguUsbHw &hw, daguSmmuIo &io, UINT32 off, UINT32 val)
{
    bool seen = false;
    for (UINT32 i = 0; i < hw.smmuUndoCount; ++i) {
        if (hw.smmuUndo[i].off == off) {
            seen = true;
            break;
        }
    }
    if (!seen && hw.smmuUndoCount < DAGU_SMMU_UNDO_MAX) {
        hw.smmuUndo[hw.smmuUndoCount].off = off;
        hw.smmuUndo[hw.smmuUndoCount].val = io.rd(io.ctx, off);
        ++hw.smmuUndoCount;
    }
    io.wr(io.ctx, off, val);
}

// Undo every apps_smmu write this console made, newest first, and empty the journal.
//
// This is the M3 handover's SMMU half: once it returns, apps_smmu holds the values the firmware
// left there, so a native driver — or the console's own re-bring-up — starts from the state the
// driver found at boot instead of the state it manufactured. Only journalled addresses are put
// back, so the whitelist protection above is inherited rather than re-implemented: a UFS or
// display stream was never written and therefore cannot appear in the journal.
// Returns the number of registers restored, or -1 when the SMMU window was never mapped.
static INT32 daguUsbRestoreSmmu(DaguUsbHw &hw)
{
    if (hw.smmuRestored) return 0;
    hw.smmuRestored = true;
    if (!hw.smmu) return -1;
    daguSmmuIo io = {const_cast<UINT32 *>(hw.smmu), daguSmmuIoRd, daguSmmuIoWr};
    INT32 restored = 0;
    while (hw.smmuUndoCount) {
        --hw.smmuUndoCount;
        io.wr(io.ctx, hw.smmuUndo[hw.smmuUndoCount].off, hw.smmuUndo[hw.smmuUndoCount].val);
        ++restored;
    }
    return restored;
}

static bool daguUsbConfigureSmmuBypass(DaguUsbHw &hw)
{
    // A bring-up after a teardown owes the SMMU its bypass mapping again; clearing the flag here
    // (not at the call site) keeps every caller correct, including the 4 s PHY fallback.
    hw.smmuRestored = false;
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

    const UINT32 idr0 = io.rd(io.ctx, DAGU_SMMU_IDR0);
    const UINT32 idr1 = io.rd(io.ctx, DAGU_SMMU_IDR1);
    UINT32 count = idr0 & 0xFFu;
    if (count > 128u) count = 128u;
    const UINT32 pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const UINT32 banks = idr1 & 0xFFu;
    const UINT32 bypassBank = (banks >= 2u) ? (banks - 1u) : 73u;
    hw.smmuBank = bypassBank;

    // Leave the shared bypass bank in bypass state (SCTLR=0, CBA2R.VA64=1, CBAR.S1_TRANS_
    // S2_BYPASS). This is the bank every bypass stream shares, so writing it is only safe
    // because it is the bank the firmware reserves for exactly this.
    const UINT32 cbOff = DAGU_SMMU_CB_PAGE(pages, bypassBank);
    if (io.rd(io.ctx, cbOff) != 0u || io.rd(io.ctx, DAGU_SMMU_CBA2R(bypassBank)) != 1u ||
        io.rd(io.ctx, DAGU_SMMU_CBAR(bypassBank)) != 0x10000u) {
        daguSmmuWrJournaled(hw, io, cbOff, 0u);
        daguSmmuWrJournaled(hw, io, DAGU_SMMU_CBA2R(bypassBank), 1u);
        daguSmmuWrJournaled(hw, io, DAGU_SMMU_CBAR(bypassBank), 0x10000u);
    }

    bool foundUsb0Smr = false;
    for (UINT32 i = 0; i < count; ++i) {
        // UFS (2, 3) and display (4) are skipped by slot as well as by SID, because their SMRs
        // carry masks that make the SID comparison below unreliable in a partial boot.
        if (i == 2u || i == 3u || i == 4u) continue;
        const UINT32 smr = io.rd(io.ctx, DAGU_SMMU_SMR(i));
        if (!(smr & DAGU_SMMU_SMR_VALID)) continue;
        const UINT32 s2cr = io.rd(io.ctx, DAGU_SMMU_S2CR(i));
        const UINT32 mask = (smr >> 16) & 0x7FFFu;

        if (daguSmmuIsProtected(smr)) continue;

        if (((smr ^ DAGU_USB0_SMMU_SID) & 0x7FFFu & ~mask) == 0u) {
            foundUsb0Smr = true;
            hw.smmuOrigSmr = smr;
            hw.smmuOrigS2cr = s2cr;
            // Already translating into a real context bank: the firmware owns this mapping, so
            // leave it alone. Only a stream pointed at a non-bypass bank is rewritten.
            if ((s2cr & 0x00030000u) == 0u) {
                const UINT32 cb = s2cr & 0xFFu;
                if (cb < banks) {
                    const UINT32 usbCbOff = DAGU_SMMU_CB_PAGE(pages, cb);
                    const UINT32 sctlr = io.rd(io.ctx, usbCbOff);
                    if ((sctlr & 1u) != 0u) {
                        daguSmmuWrJournaled(hw, io, usbCbOff, 0u);
                        daguSmmuWrJournaled(hw, io, DAGU_SMMU_CBA2R(cb), 1u);
                        daguSmmuWrJournaled(hw, io, DAGU_SMMU_CBAR(cb), 0x10000u);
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
            if (!(io.rd(io.ctx, DAGU_SMMU_SMR(i)) & DAGU_SMMU_SMR_VALID)) {
                slot = i;
                break;
            }
        }
        if (slot != 0xFFFFFFFFu) {
            hw.smmuOrigSmr = io.rd(io.ctx, DAGU_SMMU_SMR(slot));
            hw.smmuOrigS2cr = io.rd(io.ctx, DAGU_SMMU_S2CR(slot));
            // S2CR first, then SMR: writing SMR with the old S2CR would briefly point a live
            // stream at whatever context bank the slot used to reference.
            daguSmmuWrJournaled(hw, io, DAGU_SMMU_S2CR(slot), bypassBank);
            daguSmmuWrJournaled(hw, io, DAGU_SMMU_SMR(slot),
                                DAGU_SMMU_SMR_VALID | DAGU_USB0_SMMU_SID);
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
// Vendor endpoints (dep6 = bulk OUT, dep7 = bulk IN), Apple identity only.
//
// These two exist so the same cable can carry a device link (usbmuxd on the host side) beside the CDC
// console. Nothing here parses what arrives: the interface is a wire, not a protocol. An OUT packet
// is counted and dropped, or -- with `usb.echo on` -- handed straight back on dep7, which is what
// makes the pair verifiable from the host without any device-side parser.
//
// FIFO numbers 3 and 4: the bring-up already sizes every TX FIFO 1..15 (see the allocation table in
// daguBringUpController), so these two endpoints reuse an existing slice rather than taking RAM away
// from the CDC ones.
#define DAGU_USB_DEP_VENDOR_OUT 6u
#define DAGU_USB_DEP_VENDOR_IN 7u
#define DAGU_USB_FIFO_VENDOR_OUT 3u
#define DAGU_USB_FIFO_VENDOR_IN 4u

static UINT32 gVendorConfigured = 0;  // interface 2 announced by SET_CONFIGURATION
static UINT32 gVendorEcho = 0;        // usb.echo, off by default
static UINT32 gVendorMuxAuto = 1u;    // usb.muxauto, ON by default: answer usbmuxd's version frame
static UINT32 gVendorRxPackets = 0;
static UINT32 gVendorRxBytes = 0;
static UINT32 gVendorTxPackets = 0;
static UINT32 gVendorTxBytes = 0;
static UINT32 gVendorZlpCount = 0;
static bool gVendorOutArmed = false;
static UINT32 gVendorOutRsc = 0;
static bool gVendorInBusy = false;
static UINT32 gVendorInRsc = 0;

// The last packet seen on the vendor pair. usbmuxd speaks first and then waits, so without a
// snapshot of what it actually sent the device side is guessing; `usb.vendor raw` prints these two
// and that is the whole point of this round's experiment. The buffer keeps at most
// DAGU_USB_VENDOR_SNAP_BYTES bytes, while `len` always carries the real transfer length, so a
// 512-byte bulk packet still shows up as "len=512" with its first 64 bytes visible.
#define DAGU_USB_VENDOR_SNAP_BYTES 64u
#define DAGU_USB_VENDOR_PKT_BYTES 20u  // usbmux protocol 0: the fixed version-negotiation frame

struct DaguVendorSnap {
    UINT8 data[DAGU_USB_VENDOR_SNAP_BYTES];
    UINT32 len;   // real length of the transfer, never truncated
    UINT32 kept;  // how many bytes of it data[] holds
    UINT32 seq;   // bumped per capture, so two identical prints are still told apart
};

static DaguVendorSnap gVendorLastRx;
static DaguVendorSnap gVendorLastTx;

static VOID daguVendorSnapTake(DaguVendorSnap &snap, const UINT8 *src, UINT32 len)
{
    const UINT32 kept = len < DAGU_USB_VENDOR_SNAP_BYTES ? len : DAGU_USB_VENDOR_SNAP_BYTES;
    for (UINT32 i = 0; i < kept; ++i) snap.data[i] = src[i];
    snap.len = len;
    snap.kept = kept;
    ++snap.seq;
}

// Ring of the most recent vendor OUT transfers, in arrival order, printed by `usb.vendor log`.
// Eight entries of 16 bytes each: small enough to stay always-on, big enough to hold a whole
// usbmuxd opening (version frame, then the TCP SYN, plus whatever lands between two of them).
// `len` is always the real transfer length, so a 512-byte bulk packet still prints as len=512
// with only its first 16 bytes in the hex dump.
#define DAGU_USB_VENDOR_LOG_ITEMS 8u
#define DAGU_USB_VENDOR_LOG_BYTES 16u

struct DaguVendorPkt {
    UINT8 data[DAGU_USB_VENDOR_LOG_BYTES];
    UINT32 seq;   // 1-based arrival order, monotonic across the wrap
    UINT32 len;   // real transfer length, never truncated
    UINT32 kept;  // bytes of it data[] holds (<= DAGU_USB_VENDOR_LOG_BYTES)
};

static DaguVendorPkt gVendorLog[DAGU_USB_VENDOR_LOG_ITEMS];
static UINT32 gVendorLogHead = 0;   // slot the next packet overwrites
static UINT32 gVendorLogCount = 0;  // valid slots, 0..DAGU_USB_VENDOR_LOG_ITEMS
static UINT32 gVendorLogSeq = 0;    // packets recorded since boot (never wrapped)

// Record one dep6 completion. A zero-length completion is recorded too: an OUT ZLP is itself
// evidence about how the host is framing, and dropping it would leave exactly the blind spot
// this ring exists to remove. The unused tail is cleared so a short packet never prints bytes it
// did not carry from the entry it replaced.
static VOID daguVendorLogTake(const UINT8 *src, UINT32 len)
{
    DaguVendorPkt &e = gVendorLog[gVendorLogHead];
    const UINT32 kept = len < DAGU_USB_VENDOR_LOG_BYTES ? len : DAGU_USB_VENDOR_LOG_BYTES;
    for (UINT32 i = 0; i < kept; ++i) e.data[i] = src[i];
    for (UINT32 i = kept; i < DAGU_USB_VENDOR_LOG_BYTES; ++i) e.data[i] = 0u;
    e.seq = ++gVendorLogSeq;
    e.len = len;
    e.kept = kept;
    gVendorLogHead = (gVendorLogHead + 1u) % DAGU_USB_VENDOR_LOG_ITEMS;
    if (gVendorLogCount < DAGU_USB_VENDOR_LOG_ITEMS) ++gVendorLogCount;
}

// "xx xx xx" lower-case, no trailing space. `dst` must hold 3*kept+1 bytes.
static VOID daguVendorHexBytes(CHAR8 *dst, const UINT8 *src, UINT32 kept)
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    UINT32 n = 0;
    for (UINT32 i = 0; i < kept; ++i) {
        if (i) dst[n++] = ' ';
        dst[n++] = kHex[(src[i] >> 4) & 0x0Fu];
        dst[n++] = kHex[src[i] & 0x0Fu];
    }
    dst[n] = '\0';
}

// `usb.vendor raw`: the whole 64-byte snapshot, kept <= 64, so `dst` is 3*64+1 bytes.
static VOID daguVendorHex(CHAR8 *dst, const DaguVendorSnap &snap)
{
    daguVendorHexBytes(dst, snap.data, snap.kept);
}

// `usb.vendor log`: the same encoding plus a "..." marker when the packet was longer than the 16
// bytes the ring keeps. The real length is printed beside it, so nothing is lost -- only clipped.
static VOID daguVendorLogHex(CHAR8 *dst, const DaguVendorPkt &e)
{
    daguVendorHexBytes(dst, e.data, e.kept);
    if (e.len > e.kept) {
        UINT32 n = 0;
        while (dst[n]) ++n;
        dst[n + 0] = ' ';
        dst[n + 1] = '.';
        dst[n + 2] = '.';
        dst[n + 3] = '.';
        dst[n + 4] = '\0';
    }
}

// Parse "00 14 02" or "001402" into `out`. Rejects a stray character, an odd nibble count and a
// payload longer than `cap` rather than silently truncating what the operator asked to send.
static bool daguVendorParseHex(const CHAR8 *p, UINT8 *out, UINT32 cap, UINT32 *outLen)
{
    UINT32 n = 0;
    UINT32 hi = 0;
    bool haveHi = false;
    for (; *p; ++p) {
        if (*p == ' ' || *p == '\t') continue;
        UINT32 v;
        if (*p >= '0' && *p <= '9') {
            v = static_cast<UINT32>(*p - '0');
        } else if (*p >= 'a' && *p <= 'f') {
            v = static_cast<UINT32>(*p - 'a') + 10u;
        } else if (*p >= 'A' && *p <= 'F') {
            v = static_cast<UINT32>(*p - 'A') + 10u;
        } else {
            return false;
        }
        if (!haveHi) {
            hi = v;
            haveHi = true;
            continue;
        }
        if (n >= cap) return false;
        out[n++] = static_cast<UINT8>((hi << 4) | v);
        haveHi = false;
    }
    if (haveHi) return false;
    *outLen = n;
    return true;
}

static VOID daguArmVendorOut(DaguUsbHw &hw)
{
    if (!hw.configured || !gVendorConfigured || gVendorOutArmed) return;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_VOUT_BUF_OFF, hw.bulkMps, 1);
    volatile UINT32 *t =
        reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_VOUT_TRB_OFF);
    const UINT64 bufPa = hw.dmaPhys + DAGU_USB_DMA_VOUT_BUF_OFF;
    const UINT64 trbPa = hw.dmaPhys + DAGU_USB_DMA_VOUT_TRB_OFF;
    t[0] = static_cast<UINT32>(bufPa);
    t[1] = static_cast<UINT32>(bufPa >> 32);
    t[2] = hw.bulkMps;
    // CSP, like the command endpoint: the controller writes the residual length back into the size
    // field, which is how the completion path learns how many bytes really arrived.
    t[3] = DWC3_TRBCTL_NORMAL | DWC3_TRB_CTRL_CSP | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC |
           DWC3_TRB_CTRL_LST;
    __asm__ volatile("dsb sy" ::: "memory");
    t[3] |= DWC3_TRB_CTRL_HWO;
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_VOUT_TRB_OFF, 64u, 1);
    UINT32 raw = 0;
    if (daguEpCmd(hw, DAGU_USB_DEP_VENDOR_OUT, DWC3_DEPCMD_STARTTRANSFER,
                  static_cast<UINT32>(trbPa >> 32), static_cast<UINT32>(trbPa), 0, &raw) == 0) {
        gVendorOutRsc = DWC3_DEPCMD_RSC_IDX(raw);
        gVendorOutArmed = true;
    }
}

// Bulk IN on dep7. Same ZLP rule as the console's own bulk IN (see daguStartBulkIn): a transfer
// whose length is a whole number of max-size packets is terminated with a zero-length TRB, or the
// host keeps waiting for the end of the transfer. The terminator is counted, because a host that
// loses it shows up as a stalled `usb.vendor` transfer with zlp stuck at the old value.
static bool daguStartVendorIn(DaguUsbHw &hw, const UINT8 *data, UINT32 len)
{
    if (!hw.configured || !gVendorConfigured || gVendorInBusy || len == 0u ||
        len > DAGU_USB_DMA_VIN_BUF_BYTES) {
        return false;
    }
    memcpy(hw.dmaVirt + DAGU_USB_DMA_VIN_BUF_OFF, data, len);
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_VIN_BUF_OFF, len, 0);
    volatile UINT32 *t0 =
        reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_VIN_TRB_OFF);
    const UINT64 bufPa = hw.dmaPhys + DAGU_USB_DMA_VIN_BUF_OFF;
    const UINT64 trbPa = hw.dmaPhys + DAGU_USB_DMA_VIN_TRB_OFF;
    const bool needZlp = (len % hw.bulkMps) == 0u;
    if (needZlp) {
        // Write the terminator first and chain the data TRB to it (HWO last): the controller must
        // never see a head TRB pointing at a tail that is not ready yet.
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
    daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_VIN_TRB_OFF, 64u, 1);
    UINT32 raw = 0;
    if (daguEpCmd(hw, DAGU_USB_DEP_VENDOR_IN, DWC3_DEPCMD_STARTTRANSFER,
                  static_cast<UINT32>(trbPa >> 32), static_cast<UINT32>(trbPa), 0, &raw) == 0) {
        gVendorInRsc = DWC3_DEPCMD_RSC_IDX(raw);
        gVendorInBusy = true;
        if (needZlp) ++gVendorZlpCount;
        ++gVendorTxPackets;
        gVendorTxBytes += len;
        // Snapshot on the one path every dep7 send goes through (echo included), so `usb.vendor
        // raw` never disagrees with tx_packets about what the last thing on the wire was.
        daguVendorSnapTake(gVendorLastTx, data, len);
        return true;
    }
    return false;
}

// Answer usbmuxd's version frame without an operator in the loop. The bytes are parsed and rebuilt
// by DaguUsbMux.h -- the same codec the host tests pin against the real capture -- so this file
// only decides *when* to answer, never *what* the frame says.
//
// The reply echoes the host's version and answers features 0: the builder mirrors the host's
// advertised value (8), and this round answers 0 so the answer cannot be mistaken for an echo of
// the request. `usb.muxauto off` disables the whole path for A/B runs; the manual `usb.vendor
// ver <n>` stays for arbitrary versions.
static VOID daguVendorMuxAutoReply(DaguUsbHw &hw, const UINT8 *data, UINT32 len)
{
    DaguMuxVersion ver;
    if (dagu_mux_parse_version(data, len, &ver) != DaguMuxOk) {
        return;  // not the version frame (or too short): nothing to negotiate on this packet
    }
    const UINT32 features = 0u;
    UINT8 frame[DAGU_MUX_VERSION_FRAME_LEN];
    dagu_mux_build_version(ver.version, frame);
    daguBe32PutLocal(frame + 12, features);
    if (daguStartVendorIn(hw, frame, sizeof(frame))) {
        LOG_DEBUG(TAG_USB, USB_CORE, "MUX: version=%u features=0x%x -> replied\n", ver.version,
                  features);
    } else {
        // dep7 still holds the previous transfer, or interface 2 is not configured. Worth a line:
        // the host is blocked until something answers, so a silent miss would look like a hang.
        LOG_WARN(TAG_USB, USB_CORE,
                 "MUX: version=%u features=0x%x -> not replied (configured=%u busy=%u stopped=%u)\n",
                 ver.version, features, gVendorConfigured, gVendorInBusy ? 1u : 0u,
                 hw.stopped ? 1u : 0u);
    }
}

// ---------------------------------------------------------------------------------------------
// usbmux TCP sessions: the device half of an Apple usbmux link, backed by real kernel sockets.
//
// DaguUsbMux.h decodes the wire and runs the device side of TCP; this block is the only place that
// talks to XNU. Every proto=6 frame is fed to the logic core's state machine, the local action it
// reports is executed against a kernel TCP socket connected to 127.0.0.1:<host's dport> (62078 =
// lockdownd for usbmuxd), and the segments the core hands back go out on dep7 through the console's
// single bulk-IN path (daguStartVendorIn) -- so the ZLP rule is shared, never duplicated.
//
// The proto split itself lives in daguMuxHandleFrames. proto=2 is *not* a TCP stream member and must
// never reach the state machine; that is the whole point of this round.
#define DAGU_MUX_RX_FRAMES 8u       /* complete frames drained from one dep6 completion */
#define DAGU_MUX_TXQ_SLOTS 8u       /* pending dep7 frames (dep7 takes one at a time) */
#define DAGU_MUX_LOCAL_CHUNK 1024u  /* payload bytes per frame, so one frame always fits one slot */
#define DAGU_MUX_TXQ_BYTES (DAGU_MUX_V2_HDR_LEN + DAGU_TCP_HDR_LEN + DAGU_MUX_LOCAL_CHUNK)
#define DAGU_MUX_ACK_TIMEOUT_MS 3000u  /* SYN_RCVD only: our SYN-ACK -> host ACK deadline */
#define DAGU_MUX_CONNECT_RETRY_MS 250u   /* CONNECTING: rebuild throttle after a *hard* connect errno */
#define DAGU_MUX_CONNECT_BUDGET_MS 10000u /* CONNECTING: 10 s from the first SYN, then RST|ACK */
#define DAGU_MUX_CONN_PORT 62078u        /* usb.mux conn: the port a session's first connect targets */
#define DAGU_MUX_IDLE_TIMEOUT_MS 30000u /* ESTABLISHED/FIN_WAIT: no traffic at all -> release */
/* v39: after the host's FIN we send our own FIN and keep the local socket only to drain the
 * peer's remaining bytes; 2 s is the same short grace the rest of the path uses. */
#define DAGU_MUX_DRAIN_MS 2000u
#define DAGU_MUX_DRAIN_SLOTS 4u /* one per session slot: a drain can outlive its session */
/* v40: every close() drains the receive queue first. A socket closed with unread data makes the
 * kernel send an RST (RFC 2525 2.17): that is the lockdownd-side "expected 4 bytes, got -1
 * (54, ECONNRESET)" we are chasing. 8 reads of one chunk is 8 KiB -- more than any lockdown reply
 * pending at a teardown, and bounded so a peer that keeps writing cannot spin this loop. */
#define DAGU_MUX_DRAIN_READS 8u
/* v41: how much of an outbound segment's payload the trace keeps (hex). 64 bytes is enough to tell
 * a bplist ("bplist00") from an XML plist ("<?xml") from a binary/other answer. */
#define DAGU_MUX_OUT_HEAD 64u
#define DAGU_MUX_POLL_READS 4u        /* frames' worth of local data read per session per round */
#define DAGU_MUX_LOCAL_BUF (DAGU_MUX_LOCAL_CHUNK * DAGU_MUX_POLL_READS) /* 4 KiB of local data */
#define DAGU_MUX_RX_HEAD_BYTES 16u /* trace: how many bytes of a receive buffer print as hex */
#define DAGU_MUX_RX_SENTINEL 0xAAu /* trace: fill byte that proves what the kernel did *not* write */

// bsd/sys/errno.h and bsd/sys/socket.h values, spelled out for the reason the KPI prototypes are.
#define DAGU_MUX_AF_INET 2
#define DAGU_MUX_SOCK_STREAM 1
#define DAGU_MUX_FIONBIO 0x8004667eUL /* _IOW('f', 126, int): set/clear non-blocking i/o */
#define DAGU_MUX_SHUT_WR 1 /* SHUT_WR (bsd/sys/socket.h:1214): our FIN, their read side stays open */
#define DAGU_MUX_EAGAIN 35
#define DAGU_MUX_EINPROGRESS 36
#define DAGU_MUX_EALREADY 37
#define DAGU_MUX_ECONNRESET 54
#define DAGU_MUX_EISCONN 56
#define DAGU_MUX_ENOTCONN 57
#define DAGU_MUX_ECONNREFUSED 61 /* loopback connect(2) refused: nothing listens on that port */

// Byte for byte `struct sockaddr_in` (bsd/netinet/in.h): sin_len, sin_family, sin_port in network
// order, struct in_addr, sin_zero[8]. Kept as bytes so no host-order reasoning can creep in.
struct DaguMuxSockaddrIn {
    UINT8 len;
    UINT8 family;
    UINT8 port[2];
    UINT8 addr[4];
    UINT8 zero[8];
};

// Byte for byte `struct iovec` (bsd/sys/uio.h) and `struct msghdr` (bsd/sys/socket.h).
struct DaguMuxIovec {
    void *base;
    UINTN len;
};

struct DaguMuxMsghdr {
    void *name;
    UINT32 nameLen;
    DaguMuxIovec *iov;
    INT32 iovLen;
    void *control;
    UINT32 controlLen;
    INT32 flags;
};

// Per-session kernel state. DaguMuxSession (in gMuxTable) holds the TCP state and is pure logic;
// this holds what the logic core must not know about -- a socket, its buffers, its counters. Slot i
// here always pairs with gMuxTable.sessions[i], and daguMuxSlotIndex is the only mapping between them.
struct DaguMuxKernSlot {
    daguSocketRef sock; /* local TCP socket; null when this slot owns none */
    UINT64 synAckTick;  /* nowMs() when our SYN-ACK went out; 0 = not waiting for the host's ACK */
    UINT64 connectTick; /* CONNECTING only: nowMs() of the last connect(2) attempt */
    UINT64 connectStartTick; /* CONNECTING only: nowMs() of the first SYN = the 10 s budget base */
    UINT32 connectTries;/* CONNECTING only: connect(2) attempts made for this session, 1..N */
    INT32 connectLastRc;/* CONNECTING only: last sock_connect() result, for `usb.mux` and the trace */
    UINT64 lastTick;    /* nowMs() of the last step, to age out a half-closed session */
    UINT32 rxBytes;     /* host -> local socket */
    UINT32 txBytes;     /* local socket -> host */
    UINT32 dropBytes;   /* local data this link could not carry (counted, never silent) */
    UINT32 pendLen;     /* bytes held in pend[] (a short non-blocking write, to be retried) */
    UINT32 pendOff;     /* consumed prefix of pend[] */
    UINT8 pend[DAGU_MUX_LOCAL_CHUNK];
};

struct DaguMuxTxFrame {
    UINT32 len;
    UINT8 data[DAGU_MUX_TXQ_BYTES];
};

// One 64 KiB reassembler for dep6, one four-slot table, one four-slot kernel side, one dep7 queue.
// All static: this driver has no object and never allocates (see the file header).
static DaguMuxStream gMuxStream;
static DaguMuxSessionTable gMuxTable;
static DaguMuxKernSlot gMuxSlot[DAGU_MUX_MAX_SESSIONS];
static DaguMuxTxFrame gMuxTxq[DAGU_MUX_TXQ_SLOTS];
static UINT8 gMuxLocalBuf[DAGU_MUX_LOCAL_BUF];
static UINT8 gMuxFrameBuf[DAGU_MUX_TXQ_BYTES];
static UINT32 gMuxTxqHead = 0u;
static UINT32 gMuxTxqCount = 0u;
static UINT32 gMuxInited = 0u;
static UINT32 gMuxLogLevel = 0u;      /* last proto=2 payload byte (host's chosen log level) */
/* Apple's device-side mux numbers every v2 frame it builds from 0 upwards, one number per frame --
 * SYN-ACK, bare ACK, data, RST and FIN all consume one, and the hand-built 20-byte version reply
 * consumes none. `gMuxTxSeq` is that one counter: the build call uses it post-increment, so the
 * first frame carries 0. There is deliberately no second counter anywhere. */
static UINT16 gMuxTxSeq = 0u;         /* next tx_seq to write; every built frame takes one */
/* rx_seq = the last tx_seq the host sent (i.e. next-expected minus one), and 0xFFFF until the host
 * has sent anything at all -- the value Apple's device mux starts from. */
static UINT16 gMuxRxSeq = 0xFFFFu;
static UINT32 gMuxRxFrames = 0u;      /* proto=6 frames accepted from the host */
static UINT32 gMuxTxFrames = 0u;      /* proto=6 frames queued for dep7 */
static UINT32 gMuxTxDropped = 0u;     /* frames the queue had no room for */
static UINT32 gMuxBadSegs = 0u;       /* malformed stream / TCP segment / unknown proto */
static UINT32 gMuxRstReplies = 0u;    /* refusals for a port with no session */
static UINT32 gMuxTableFull = 0u;     /* SYN refused because all four slots were taken */
static UINT32 gMuxTimeouts = 0u;      /* sessions dropped for a missing host ACK */
static UINT32 gMuxConnTry = 0u;       /* sock_socket()+sock_connect() attempts actually made */
static UINT32 gMuxConnOk = 0u;        /* connections completed (rc=0 inside the call, or isconnected) */
static UINT32 gMuxConnFail = 0u;      /* attempts that failed with a hard errno other than 61 */
static UINT32 gMuxConnRefused = 0u;   /* attempts refused outright (ECONNREFUSED 61) */
static UINT32 gMuxConnRetries = 0u;   /* attempts after the first one of the same session */
static UINT32 gMuxConnTimeouts = 0u;  /* CONNECTING waits abandoned when the 10 s budget ran out */
static INT32 gMuxLastIsconnRc = 0;    /* retired in v29: always 0, kept in the usb.mux field set */
static INT32 gMuxLastConnectRc = 0;   /* last sock_connect() value, for `usb.mux` */
static UINT32 gMuxAcksSent = 0u;      /* ACK-bearing segments handed to dep7 (SYN/RST excluded) */
static UINT32 gMuxDataFrames = 0u;    /* incoming proto=6 segments that carried payload */
static UINT32 gMuxOrphanData = 0u;    /* payload for a port with no session (idle-timeout victim) */
static UINT32 gMuxIdleOuts = 0u;      /* ESTABLISHED sessions released by the idle timeout */
static UINT32 gMuxTrace = 0u;         /* usb.mux trace on/off; survives a re-configuration */
static UINT32 gVendorLogLevelPkts = 0u; /* proto=2 frames seen and dropped */
static INT32 gMuxLastRc = 0;          /* last socket return value, for `usb.mux` */
/* v39 half-close/drain bookkeeping: a host FIN must become a FIN on the local socket, never a
 * close() while the peer still has bytes queued (that close is what the kernel turns into an
 * RST, and lockdownd logged exactly that: "Could not receive size of message ... ECONNRESET"). */
static UINT32 gMuxFinIn = 0u;      /* host FINs that started a graceful close */
static UINT32 gMuxHalfClosed = 0u; /* local sockets that got SHUT_WR and were handed to drain */
static UINT32 gMuxLocalEof = 0u;   /* drains that ended with the peer's own FIN (clean) */
static UINT32 gMuxLocalErr = 0u;   /* drains that ended on an error (the peer had already reset) */
static UINT32 gMuxDrainTo = 0u;    /* drains closed by the 2 s budget without an EOF */
static UINT32 gMuxLocalWrErr = 0u; /* hard send() errors on a local socket (EPIPE/ECONNRESET/...) */
/* v40: bytes discarded by the pre-close drain, and how the *host* ended its connections -- the
 * latter exists because v39's counters came back all-zero (fin_in=0), i.e. the host never sent a
 * FIN, and the question "FIN, RST, or nothing at all" needs a number instead of a guess. */
static UINT32 gMuxDrainedBytes = 0u;
static UINT32 gMuxHostFin = 0u;     /* proto=6 segments carrying FIN */
static UINT32 gMuxHostRst = 0u;     /* ... carrying RST */
static UINT32 gMuxHostAckonly = 0u; /* ... a bare ACK, no payload, no SYN/FIN/RST */
static UINT32 gMuxHostData = 0u;    /* ... carrying payload */
static UINT32 gMuxTxPayloadBytes = 0u; /* v41: real bytes of TCP payload we put on the wire */

// [measure] Copy of the most recent host TCP payload, kept only so `usb.accepttest` can replay it
// on a path that is not the mux link (the unix socket). Nothing reads this on the forwarding path:
// the bytes are copied *beside* the send, the send itself and its arguments are untouched, and the
// copy's length is all that is recorded (no ownership, no lifetime). 1 KiB is exactly
// DAGU_MUX_LOCAL_CHUNK, i.e. one host segment's worth, which is the unit a lockdown plist starts
// with; a longer payload is deliberately truncated. Zero until the host says something.
#define DAGU_ACCEPT_PAYLOAD_BYTES 1024u
static UINT8 gAcceptPayload[DAGU_ACCEPT_PAYLOAD_BYTES];
static UINT32 gAcceptPayloadLen = 0u; /* bytes actually kept, 0 = the host never sent any */

// `usb.mux` and the trace lines print these; the names match DaguMuxState so a log line and a test
// failure read alike. Declared here because the trace of a state transition prints it.
static const CHAR8 *daguMuxStateName(DaguMuxState state)
{
    switch (state) {
    case DaguMuxClosed: return "CLOSED";
    case DaguMuxSynRcvd: return "SYN_RCVD";
    case DaguMuxEstablished: return "ESTABLISHED";
    case DaguMuxFinWait: return "FIN_WAIT";
    case DaguMuxLastAck: return "LAST_ACK";
    case DaguMuxReset: return "RESET";
    case DaguMuxConnecting: return "CONNECTING";
    default: return "?";
    }
}

static const CHAR8 *daguMuxActName(DaguMuxActKind kind)
{
    switch (kind) {
    case DaguMuxActConnect: return "connect";
    case DaguMuxActSend: return "send";
    case DaguMuxActClose: return "close";
    case DaguMuxActNone:
    default: return "none";
    }
}

// ---------------------------------------------------------------------------------------------
// usb.mux trace: three lines that turn a packet capture into a state-machine story -- every
// complete mux frame in, every step the core took, every state it entered.  Off by default, and
// deliberately never cleared by a re-configuration: an operator who turned it on is debugging
// exactly the bring-up that a re-configuration tears down.
static VOID daguMuxTraceFrame(const DaguMuxFrame &f, const DaguTcpSegment *seg)
{
    if (gMuxTrace == 0u) return;
    LOG_ALWAYS(TAG_USB, USB_CORE,
               "MUX: in proto=%u len=%u sport=0x%04x dport=%u seq=%u ack=%u flags=0x%02x plen=%u\n",
               static_cast<UINT32>(f.header.proto), static_cast<UINT32>(f.header.length),
               static_cast<UINT32>(seg != nullptr ? seg->sport : 0u),
               static_cast<UINT32>(seg != nullptr ? seg->dport : 0u),
               static_cast<UINT32>(seg != nullptr ? seg->seq : 0u),
               static_cast<UINT32>(seg != nullptr ? seg->ack : 0u),
               static_cast<UINT32>(seg != nullptr ? seg->flags : 0u),
               static_cast<UINT32>(seg != nullptr ? seg->payloadLen : f.payloadLen));
}

static VOID daguMuxTraceStep(const DaguMuxStep &step)
{
    if (gMuxTrace == 0u) return;
    LOG_ALWAYS(TAG_USB, USB_CORE,
               "MUX: step act=%s next=%s out=%u flags=0x%02x seq=%u ack=%u\n",
               daguMuxActName(step.local.kind), daguMuxStateName(step.nextState),
               static_cast<UINT32>(step.outCount),
               static_cast<UINT32>(step.outCount != 0u ? step.out[0].flags : 0u),
               static_cast<UINT32>(step.outCount != 0u ? step.out[0].seq : 0u),
               static_cast<UINT32>(step.outCount != 0u ? step.out[0].ack : 0u));
}

static VOID daguMuxTraceState(DaguMuxState before, DaguMuxState after, UINT16 hostPort)
{
    if (gMuxTrace == 0u || before == after) return;
    LOG_ALWAYS(TAG_USB, USB_CORE, "MUX: state %s -> %s (port=%u)\n", daguMuxStateName(before),
               daguMuxStateName(after), static_cast<UINT32>(hostPort));
}

// ---------------------------------------------------------------------------------------------
// [measure] The socket call under suspicion, observed rather than argued about.
//
// Both KPI prototypes this file declares by hand take a bare buffer for the payload
// (`const void *msg` on send, `void *msg` on receive), while XNU's bsd/sys/kpi_socket.h declares
// them as `struct msghdr *`. The mux state machine is already ESTABLISHED and the host is already
// sending plist bytes, yet nothing comes back out, which is consistent with the kernel reading the
// argument as a msghdr and writing something other than payload into the buffer. These two lines
// are here to turn that into a reading: the return value the KPI really produces, how many bytes it
// claims, and -- on receive -- what the first eight bytes of the buffer actually hold.
//
// Nothing below changes a prototype, a control flow or a byte: a trace is not a fix, and a
// measurement taken while fixing would be worthless.

// The first eight bytes of a receive buffer read as one 64-bit word. memcpy, not a cast: the buffer
// has no alignment the compiler may assume, and the value is evidence either way.
static UINT64 daguMuxBufWord(const UINT8 *buf)
{
    UINT64 word = 0u;
    memcpy(&word, buf, sizeof(word));
    return word;
}

// Does that word sit in the kernel half of the address space, specifically the 0xfffffff0...
// band? Only a coarse test (top 32 bits), and deliberately so: it exists to make one suspicion
// readable at a glance, not to classify pointers.
static UINT32 daguMuxLooksLikeKernelPtr(UINT64 word)
{
    return ((word >> 32) >= 0xfffffff0ULL) ? 1u : 0u;
}

// The receive half of the trace: rc, the length the KPI reported, the buffer's first bytes as hex,
// and those bytes as a word. `want` is the buffer length handed over, printed so a short write or a
// zero write can be read against what was on offer. Callers gate on gMuxTrace; the guard here keeps
// the invariant local too, so no future caller can print this by accident with the trace off.
static VOID daguMuxTraceRecv(INT32 rc, UINTN got, UINTN want, const UINT8 *buf)
{
    CHAR8 head[3u * DAGU_MUX_RX_HEAD_BYTES + 1u];
    UINT32 kept;
    UINT64 word;

    if (gMuxTrace == 0u) return;
    kept = (got < DAGU_MUX_RX_HEAD_BYTES) ? static_cast<UINT32>(got) : DAGU_MUX_RX_HEAD_BYTES;
    daguVendorHexBytes(head, buf, kept);
    word = daguMuxBufWord(buf);
    LOG_ALWAYS(TAG_USB, USB_CORE,
               "MUX: sock_receive rc=%d got=%u want=%u head=<%s> as_u64=0x%016llx "
               "looks_like_kernel_ptr=%u\n",
               rc, static_cast<UINT32>(got), static_cast<UINT32>(want), head,
               static_cast<unsigned long long>(word), daguMuxLooksLikeKernelPtr(word));
}

// i-th slot address -> index. The pointer always comes from the table itself, so the arithmetic is
// defined; a pointer from anywhere else reports "no slot" and the caller does without.
static UINT32 daguMuxSlotIndex(const DaguMuxSession *s)
{
    const UINTN base = reinterpret_cast<UINTN>(&gMuxTable.sessions[0]);
    const UINTN here = reinterpret_cast<UINTN>(s);
    UINTN off;
    UINTN index;

    if (s == nullptr || here < base) return DAGU_MUX_MAX_SESSIONS;
    off = here - base;
    if (off % sizeof(DaguMuxSession) != 0u) return DAGU_MUX_MAX_SESSIONS;
    index = off / sizeof(DaguMuxSession);
    return (index < DAGU_MUX_MAX_SESSIONS) ? static_cast<UINT32>(index) : DAGU_MUX_MAX_SESSIONS;
}

// The table is zero-initialised by the loader, which already reads as "four free slots in CLOSED",
// so this only has to happen once and only for the parts that mean something else when zero.
static VOID daguMuxEnsureInit(VOID)
{
    if (gMuxInited != 0u) return;
    dagu_mux_table_init(&gMuxTable);
    dagu_mux_stream_init(&gMuxStream);
    for (UINT32 i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        memset(&gMuxSlot[i], 0, sizeof(gMuxSlot[i]));
    }
    gMuxInited = 1u;
}

// `struct in_addr` / `struct in_port_t` are network order, so 127.0.0.1 is written as the four bytes
// 7f 00 00 01 and the port as its big-endian pair. No htons/htonl, no endian question.
static VOID daguMuxLoopbackAddr(DaguMuxSockaddrIn &sin, UINT16 port)
{
    memset(&sin, 0, sizeof(sin));
    sin.len = static_cast<UINT8>(sizeof(sin));
    sin.family = static_cast<UINT8>(DAGU_MUX_AF_INET);
    sin.port[0] = static_cast<UINT8>((port >> 8) & 0xFFu);
    sin.port[1] = static_cast<UINT8>(port & 0xFFu);
    sin.addr[0] = 127u;
    sin.addr[1] = 0u;
    sin.addr[2] = 0u;
    sin.addr[3] = 1u;
}

// One proto=6 frame around one TCP segment, queued for dep7. The header is always version 2: the
// host only starts sending TCP after it has our version answer, and every captured TCP frame carries
// the 16-byte magic+seq form.
static VOID daguMuxQueueFrame(UINT16 sport, UINT16 dport, UINT32 seq, UINT32 ack, UINT8 flags,
                              const UINT8 *payload, UINTN payloadLen)
{
    UINTN hdrLen = 0u;
    UINTN tcpLen;
    UINT32 total;
    DaguMuxTxFrame *f;

    if (payloadLen > DAGU_MUX_LOCAL_CHUNK) {
        ++gMuxTxDropped;
        return;
    }
    tcpLen = dagu_tcp_build(gMuxFrameBuf + DAGU_MUX_V2_HDR_LEN,
                            sizeof(gMuxFrameBuf) - DAGU_MUX_V2_HDR_LEN, sport, dport, seq, ack,
                            flags, static_cast<UINT16>(DAGU_MUX_TCP_WINDOW), payload, payloadLen);
    if (tcpLen == 0u) {
        ++gMuxTxDropped;
        return;
    }
    total = static_cast<UINT32>(DAGU_MUX_V2_HDR_LEN + tcpLen);
    /* The number this frame would take. It is only consumed once the frame is really queued, so a
     * frame that never leaves (build failure or a full queue) cannot open a gap in the host's
     * expected tx_seq: Apple's device mux numbers every frame it sends from 0 upwards, and a hole
     * is something the host notices (it warns and resynchronises). */
    const UINT16 txSeq = gMuxTxSeq;

    if (dagu_mux_build_header(gMuxFrameBuf, DAGU_MUX_V2_HDR_LEN, 2u, DAGU_MUX_PROTO_TCP, total,
                              txSeq, gMuxRxSeq, &hdrLen) != DaguMuxOk ||
        hdrLen != DAGU_MUX_V2_HDR_LEN) {
        ++gMuxTxDropped;
        return;
    }
    if (gMuxTxqCount >= DAGU_MUX_TXQ_SLOTS) {
        // Counted, not silent. A control or data frame lost here is retransmitted by the host's own
        // TCP timer; a local-data frame is never queued unless the poll loop saw room for it.
        ++gMuxTxDropped;
        return;
    }
    f = &gMuxTxq[(gMuxTxqHead + gMuxTxqCount) % DAGU_MUX_TXQ_SLOTS];
    memcpy(f->data, gMuxFrameBuf, total);
    f->len = total;
    ++gMuxTxqCount;
    ++gMuxTxFrames;
    gMuxTxSeq = static_cast<UINT16>(txSeq + 1u); /* one number per frame that actually goes out */
    gMuxTxPayloadBytes += static_cast<UINT32>(payloadLen);
    /* v41: every outbound segment that is really queued, payload byte for byte up to
     * DAGU_MUX_OUT_HEAD (64 B is enough to tell bplist00 from <?xml). Trace only, and placed after
     * the queue-slot check so a dropped frame never shows up as something the host saw. */
    if (gMuxTrace != 0u) {
        CHAR8 head[3u * DAGU_MUX_OUT_HEAD + 1u];
        const UINT32 kept = (payloadLen > DAGU_MUX_OUT_HEAD) ? DAGU_MUX_OUT_HEAD
                                                             : static_cast<UINT32>(payloadLen);

        if (payload != nullptr && kept != 0u) {
            daguVendorHexBytes(head, payload, kept);
        } else {
            head[0] = '\0';
        }
        LOG_ALWAYS(TAG_USB, USB_CORE,
                   "MUX: out seq=%u ack=%u flags=0x%02x plen=%u head=<%s>\n",
                   static_cast<UINT32>(seq), static_cast<UINT32>(ack), static_cast<UINT32>(flags),
                   static_cast<UINT32>(payloadLen), head);
        /* v42: the mux header itself, parsed back out of the bytes just built -- proto, the
         * declared frame length, the magic and the two sequence numbers as they sit on the wire.
         * Deliberately not a snapshot of gMuxTxSeq/gMuxRxSeq: what matters is what the host will
         * read, and a header that disagrees with the counters is exactly the bug this hunts. */
        {
            DaguMuxHeader h;

            if (dagu_mux_parse_header(gMuxFrameBuf, total, &h) == DaguMuxOk) {
                LOG_ALWAYS(TAG_USB, USB_CORE,
                           "MUX: outhdr proto=%u len=%u magic=0x%08x tx_seq=%u rx_seq=%u\n",
                           static_cast<UINT32>(h.proto), static_cast<UINT32>(h.length),
                           h.magic, static_cast<UINT32>(h.txSeq),
                           static_cast<UINT32>(h.rxSeq));
                /* The host drops any frame whose declared length is not exactly the number of bytes
                 * it received, without ACK, RST or a reply. `total` is the number of bytes this
                 * frame enqueues, so a mismatch here is fatal and must never be silent. */
                if (h.length != total) {
                    LOG_WARN(TAG_USB, USB_CORE,
                             "MUX: BAD FRAME LENGTH declared=%u enqueued=%u\n",
                             static_cast<UINT32>(h.length), total);
                }
            }
        }
    }
}

// Every segment the core hands back goes through here, so this is also the one place `acks_sent`
// is counted: ACK-bearing frames that are not the handshake (SYN-ACK) and not a refusal (RST|ACK)
// are exactly the acknowledgements whose absence made the host retransmit its payload forever.
static VOID daguMuxQueueSegment(const DaguMuxSession *s, const DaguMuxOutSegment &out)
{
    if ((out.flags & DAGU_TCP_ACK) != 0u &&
        (out.flags & static_cast<UINT8>(DAGU_TCP_SYN | DAGU_TCP_RST)) == 0u) {
        ++gMuxAcksSent;
    }
    daguMuxQueueFrame(s->localPort, s->hostPort, out.seq, out.ack, out.flags, out.payload,
                      out.payloadLen);
}

// Refuse a connection that has no session at all: answer RST|ACK so the host stops at once instead of
// retransmitting its SYN into a socket that will never exist.
static VOID daguMuxQueueRefusal(const DaguTcpSegment &seg)
{
    UINT32 consumed = static_cast<UINT32>(seg.payloadLen);

    if ((seg.flags & DAGU_TCP_SYN) != 0u) consumed += 1u;
    if ((seg.flags & DAGU_TCP_FIN) != 0u) consumed += 1u;
    daguMuxQueueFrame(seg.dport, seg.sport, 0u, seg.seq + consumed,
                      static_cast<UINT8>(DAGU_TCP_RST | DAGU_TCP_ACK), nullptr, 0u);
    ++gMuxRstReplies;
}

// Dep7 carries one transfer at a time, so this stops at the first frame it cannot start and leaves
// the rest queued: the completion event for the one in flight arrives on the next poll round.
static VOID daguMuxPumpTx(DaguUsbHw &hw)
{
    while (gMuxTxqCount > 0u) {
        DaguMuxTxFrame &f = gMuxTxq[gMuxTxqHead];
        if (!daguStartVendorIn(hw, f.data, f.len)) return;
        gMuxTxqHead = (gMuxTxqHead + 1u) % DAGU_MUX_TXQ_SLOTS;
        --gMuxTxqCount;
    }
}

// One non-blocking write. The socket is in non-blocking mode (FIONBIO right after creation), so this
// can come back short; it never waits.
static INT32 daguMuxWriteOnce(DaguMuxKernSlot &ks, const UINT8 *data, UINTN len, UINTN *sent)
{
    DaguMuxIovec iov;
    DaguMuxMsghdr msg;

    *sent = 0u;
    iov.base = const_cast<UINT8 *>(data);
    iov.len = len;
    memset(&msg, 0, sizeof(msg));
    msg.iov = &iov;
    msg.iovLen = 1;
    {
        /* [measure] Before/after around the one write call: `sent` is read *after* the call, so a
         * KPI that writes something other than a byte count shows up as that value, not as 0. */
        const INT32 rc = sock_send(ks.sock, &msg, 0, sent);
        if (gMuxTrace != 0u) {
            LOG_ALWAYS(TAG_USB, USB_CORE, "MUX: sock_send rc=%d sent=%u len=%u\n", rc,
                       static_cast<UINT32>(*sent), static_cast<UINT32>(len));
        }
        return rc;
    }
}

// A refused or short write is worth retrying only when the socket is merely full.
static bool daguMuxWriteAgain(INT32 rc)
{
    return rc == 0 || rc == DAGU_MUX_EAGAIN;
}

// The socket is non-blocking, so a write can come back short. The remainder is kept in the slot's
// pending buffer and retried from the poll loop rather than dropped: dropping TCP payload would
// corrupt the plist stream the host is in the middle of sending. Only when that buffer is already
// full -- the local peer has stopped reading for longer than this link can hold -- are bytes dropped,
// and they are counted when they are.
static VOID daguMuxLocalFlush(DaguMuxKernSlot &ks)
{
    while (ks.pendOff < ks.pendLen && ks.sock != nullptr) {
        UINTN sent = 0u;
        const INT32 rc = daguMuxWriteOnce(ks, ks.pend + ks.pendOff, ks.pendLen - ks.pendOff, &sent);
        ks.pendOff += static_cast<UINT32>(sent);
        if (ks.pendOff >= ks.pendLen) break;
        if (!daguMuxWriteAgain(rc)) {
            /* v39: a hard send error (EPIPE 32 / ECONNRESET 54 / ENOTCONN 57) means this local
             * socket is gone. It stays a per-slot event: the bytes are counted as dropped, the slot
             * is released by its own poll round (EOF/error) or the idle timeout, and no other
             * session sees anything of it. `usb.mux` reports the count as local_wr_err. */
            ++gMuxLocalWrErr;
            ks.dropBytes += ks.pendLen - ks.pendOff; /* connection gone: the tail can never land */
            ks.pendOff = ks.pendLen;
        } else if (sent == 0u) {
            break; /* still full: same bytes, next round */
        }
    }
    if (ks.pendOff >= ks.pendLen) {
        ks.pendOff = 0u;
        ks.pendLen = 0u;
    }
}

// `len` is never larger than DAGU_MUX_LOCAL_CHUNK (the poll loop reads one chunk at a time), which is
// exactly the pending buffer's size -- so a short write always fits and nothing is silently lost.
static VOID daguMuxLocalPush(DaguMuxKernSlot &ks, const UINT8 *data, UINTN len)
{
    UINTN sent = 0u;
    INT32 rc;
    UINT32 rest;

    if (len == 0u) return;
    if (ks.sock == nullptr) {
        /* the local peer already closed: the bytes are acknowledged but cannot be delivered */
        ks.dropBytes += static_cast<UINT32>(len);
        return;
    }
    daguMuxLocalFlush(ks);
    if (ks.pendOff < ks.pendLen) {
        const UINT32 room = DAGU_MUX_LOCAL_CHUNK - ks.pendLen;
        const UINT32 take = (len < room) ? static_cast<UINT32>(len) : room;
        for (UINT32 i = 0; i < take; ++i) ks.pend[ks.pendLen + i] = data[i];
        ks.pendLen += take;
        ks.dropBytes += static_cast<UINT32>(len) - take;
        return;
    }
    rc = daguMuxWriteOnce(ks, data, len, &sent);
    if (rc == 0 && sent == len) return;
    if (!daguMuxWriteAgain(rc)) {
        ++gMuxLocalWrErr; /* same hard-error classification as the flush path above */
        ks.dropBytes += static_cast<UINT32>(len - sent);
        return;
    }
    rest = static_cast<UINT32>(len - sent);
    for (UINT32 i = 0; i < rest; ++i) ks.pend[i] = data[sent + i];
    ks.pendLen = rest;
    ks.pendOff = 0u;
}

// Bytes the host sent before the local connect(2) finished.  They cannot be written yet (the socket
// is not connected, so a send would be refused and the payload lost), so they wait in the same
// pending buffer a short write uses and daguMuxLocalFlush drains them the moment the connect
// completes.  Bounded by that buffer: whatever does not fit is counted, never silently dropped.
static VOID daguMuxLocalHold(DaguMuxKernSlot &ks, const UINT8 *data, UINTN len)
{
    UINT32 room;
    UINT32 take;

    if (len == 0u) return;
    room = (ks.pendLen < DAGU_MUX_LOCAL_CHUNK) ? (DAGU_MUX_LOCAL_CHUNK - ks.pendLen) : 0u;
    take = (len < room) ? static_cast<UINT32>(len) : room;
    for (UINT32 i = 0; i < take; ++i) ks.pend[ks.pendLen + i] = data[i];
    ks.pendLen += take;
    ks.dropBytes += static_cast<UINT32>(len) - take;
}

// v40: take whatever the local peer has already queued, then forget it. Non-blocking and bounded:
// at most DAGU_MUX_DRAIN_READS chunks, stopping at EWOULDBLOCK (35), at EOF (rc==0 && got==0) or at
// any error. The bytes are discarded because the host that would have consumed them is gone; the
// only thing that matters is that close() finds an empty receive queue and sends a FIN, not an RST.
static UINT32 daguMuxDrainReceive(DaguMuxKernSlot &ks)
{
    UINT32 drained = 0u;

    for (UINT32 i = 0; i < DAGU_MUX_DRAIN_READS; ++i) {
        DaguMuxIovec iov;
        DaguMuxMsghdr msg;
        UINTN got = 0u;

        if (ks.sock == nullptr) break;
        iov.base = gMuxLocalBuf;
        iov.len = DAGU_MUX_LOCAL_CHUNK;
        memset(&msg, 0, sizeof(msg));
        msg.iov = &iov;
        msg.iovLen = 1;
        if (sock_receive(ks.sock, &msg, 0, &got) != 0 || got == 0u) {
            break; /* EWOULDBLOCK / EOF / error: the queue is as empty as we can make it */
        }
        gMuxDrainedBytes += static_cast<UINT32>(got);
        drained += static_cast<UINT32>(got);
    }
    return drained;
}

// Release the socket a slot owns and forget everything tied to its lifetime. The byte counters stay
// readable until the slot is reused, so `usb.mux` can still show what a closing session did.
static VOID daguMuxSlotClose(DaguMuxKernSlot &ks, const CHAR8 *reason)
{
    if (ks.sock != nullptr) {
        /* v40: an empty receive queue is what makes this close a FIN instead of an RST. v41: the
         * bytes that were still queued are the interesting number -- they say whether the peer had
         * already answered us before the session ended. */
        const UINT32 drained = daguMuxDrainReceive(ks);
        const UINT32 pend = ks.pendLen - ks.pendOff;

        if (gMuxTrace != 0u) {
            LOG_ALWAYS(TAG_USB, USB_CORE,
                       "MUX: slot close reason=%s rx=%u tx=%u drained=%u pend=%u\n", reason,
                       ks.rxBytes, ks.txBytes, drained, pend);
        }
        sock_close(ks.sock);
        ks.sock = nullptr;
    }
    ks.pendLen = 0u;
    ks.pendOff = 0u;
    ks.synAckTick = 0u;
    ks.connectTick = 0u;
    ks.connectStartTick = 0u;
    ks.connectTries = 0u;
    ks.connectLastRc = 0;
}

// v39: the drain pool. When the host closes its mux TCP connection gracefully it sends a FIN; the
// session is then done from our side, but the *local* socket may still hold bytes lockdownd wrote
// and lockdownd may still be reading a request it has not finished. close() on such a socket makes
// the kernel send an RST (unsent or unread data), which is exactly what lockdownd reported as
// "Could not receive size of message ... (54, Connection reset by peer)". So on a host FIN we:
//   1. flush whatever the session still owed the local socket (best effort, non-blocking),
//   2. shutdown(SHUT_WR) -- one clean FIN to lockdownd, its read side and our read side stay open,
//   3. hand the socket to this small pool, which keeps reading (and discarding: the host is gone)
//      until the peer's own FIN arrives, then close() is clean.
// A host RST still closes immediately: there is nothing graceful left to do. The pool is fixed and
// per-session bounded, uses one non-blocking recv per entry per poll round, and never sleeps.
//
// Status (v40): the pool has never been entered on this board -- `usb.mux` reports fin_in=0, so the
// host ends its mux connections some other way (see the host_* counters). It stays because it is
// the correct behaviour the day a FIN does arrive, and it costs four pointers and one branch per
// poll round; the pre-close drain in daguMuxDrainReceive() is what covers today's teardowns.
struct DaguMuxDrainSlot {
    daguSocketRef sock;
    UINT64 startTick;
    UINT32 bytes; /* discarded while draining, for `usb.mux` if it ever needs explaining */
};

static DaguMuxDrainSlot gMuxDrain[DAGU_MUX_DRAIN_SLOTS];

// Hand a socket over to the drain pool. If every slot is busy (four sessions closing at once) the
// socket is closed outright rather than left behind: a stray socket would be worse than an RST.
static VOID daguMuxDrainAdopt(DaguMuxKernSlot &ks, UINT64 now)
{
    for (UINT32 i = 0; i < DAGU_MUX_DRAIN_SLOTS; ++i) {
        if (gMuxDrain[i].sock == nullptr) {
            gMuxDrain[i].sock = ks.sock;
            gMuxDrain[i].startTick = now;
            gMuxDrain[i].bytes = 0u;
            ks.sock = nullptr;
            ks.pendLen = 0u;
            ks.pendOff = 0u;
            ++gMuxHalfClosed;
            return;
        }
    }
    daguMuxSlotClose(ks, "drain_full");
    ++gMuxLocalErr;
}

static VOID daguMuxDrainRelease(UINT32 idx)
{
    if (gMuxDrain[idx].sock != nullptr) {
        sock_close(gMuxDrain[idx].sock);
    }
    gMuxDrain[idx].sock = nullptr;
    gMuxDrain[idx].startTick = 0u;
    gMuxDrain[idx].bytes = 0u;
}

// One non-blocking read per draining socket per round. EOF is the clean end (the peer sent its
// FIN); an error means the peer had already reset, so closing is right; the 2 s budget bounds a
// peer that neither closes nor says anything.
static VOID daguMuxDrainPoll(UINT64 now)
{
    for (UINT32 i = 0; i < DAGU_MUX_DRAIN_SLOTS; ++i) {
        DaguMuxIovec iov;
        DaguMuxMsghdr msg;
        UINTN got = 0u;
        INT32 rc;

        if (gMuxDrain[i].sock == nullptr) continue;
        iov.base = gMuxLocalBuf;
        iov.len = DAGU_MUX_LOCAL_CHUNK;
        memset(&msg, 0, sizeof(msg));
        msg.iov = &iov;
        msg.iovLen = 1;
        rc = sock_receive(gMuxDrain[i].sock, &msg, 0, &got);
        if (rc == 0 && got == 0u) {
            ++gMuxLocalEof;              /* orderly EOF: the peer's FIN, close() is clean now */
            daguMuxDrainRelease(i);
            continue;
        }
        if (rc != 0 && rc != DAGU_MUX_EAGAIN) {
            ++gMuxLocalErr;
            daguMuxDrainRelease(i);
            continue;
        }
        if (rc == 0) {
            gMuxDrain[i].bytes += static_cast<UINT32>(got);
        }
        if (now > gMuxDrain[i].startTick + DAGU_MUX_DRAIN_MS) {
            ++gMuxDrainTo;
            daguMuxDrainRelease(i);
        }
    }
}

// A re-configuration/bus reset/teardown owns every socket: the drains go with the sessions.
static VOID daguMuxDrainCloseAll(VOID)
{
    for (UINT32 i = 0; i < DAGU_MUX_DRAIN_SLOTS; ++i) {
        if (gMuxDrain[i].sock != nullptr) daguMuxDrainRelease(i);
    }
}

// One blocking socket+connect(2) to 127.0.0.1:<port>, then non-blocking for the rest of the
// socket's life. Shared by a mux session and by `usb.mux conn`, so the diagnostic cannot drift
// from the path it is supposed to prove.
//
// Why blocking (v29): on this XNU build a connect(2) on a socket that already carries SS_NBIO
// returns EINPROGRESS and sock_isconnected() then never reports completion -- v28 burned the whole
// 10 s budget per session that way (conn_timeout=3, last_rc=36). The same call on a *blocking*
// socket completes inside the call and returns 0, which is what `usb.probe` has been doing since
// v26. It cannot hang the poll thread: the target is loopback, so the handshake finishes in
// microseconds and a missing listener returns ECONNREFUSED (61) immediately instead of waiting.
// Only after rc=0 does the socket go non-blocking, so a later send into a full buffer returns
// EAGAIN rather than sleeping inside the USB poll round.
//
// *socketOut is null on failure; on success it owns a connected, non-blocking socket the caller
// must close. Never sleeps, never loops.
static INT32 daguMuxBlockingConnect(UINT16 port, daguSocketRef *socketOut)
{
    DaguMuxSockaddrIn sin;
    daguSocketRef so = nullptr;
    INT32 rc;

    *socketOut = nullptr;
    daguMuxLoopbackAddr(sin, port);
    rc = sock_socket(DAGU_MUX_AF_INET, DAGU_MUX_SOCK_STREAM, 0, nullptr, nullptr, &so);
    if (rc != 0 || so == nullptr) {
        LOG_WARN(TAG_USB, USB_CORE, "MUX: sock_socket rc=%d for port %u\n", rc, port);
        return (rc != 0) ? rc : DAGU_MUX_ENOTCONN;
    }
    rc = sock_connect(so, &sin, 0);
    if (rc == DAGU_MUX_EISCONN) rc = 0; /* loopback can complete inside soconnectlock */
    if (rc != 0) {
        LOG_DEBUG(TAG_USB, USB_CORE, "MUX: connect 127.0.0.1:%u rc=%d\n", port, rc);
        sock_close(so);
        return rc;
    }
    {
        INT32 on = 1;
        const INT32 ioc = sock_ioctl(so, DAGU_MUX_FIONBIO, &on);
        if (ioc != 0) {
            /* Connected but still blocking: a full send buffer could then park the poll thread
             * inside sock_send. Refuse the connection instead and let the retry tick classify it --
             * a refused socket is a counted, recoverable state, a wedged poller is not. */
            LOG_WARN(TAG_USB, USB_CORE, "MUX: FIONBIO rc=%d after connect, socket dropped\n", ioc);
            sock_close(so);
            return ioc;
        }
    }
    LOG_DEBUG(TAG_USB, USB_CORE, "MUX: 127.0.0.1:%u connect up (non-blocking)\n", port);
    *socketOut = so;
    return 0;
}

// Open the local socket the host asked for and connect it to 127.0.0.1:<port>. The connect is the
// blocking one above, so the session either has a connected socket when this returns 0, or no
// socket at all -- there is no `in flight` state left for daguMuxPoll to poll.
static INT32 daguMuxLocalConnect(DaguMuxKernSlot &ks, UINT16 port)
{
    daguSocketRef so = nullptr;
    INT32 rc;

    if (ks.sock != nullptr) return 0; /* never a second socket for one session */
    rc = daguMuxBlockingConnect(port, &so);
    if (rc != 0 || so == nullptr) return (rc != 0) ? rc : DAGU_MUX_ENOTCONN;
    ks.sock = so;
    return 0;
}

// A session that reached RESET/CLOSED is done: release the socket and the table slot. Nothing may
// keep answering segments for a port the host has already given up on. v41: `reason` is carried
// through to the slot-close trace so every teardown names its cause (reset / timeout / aging /
// idle / budget), which is what tells an operator whether the host spoke or simply went quiet.
static VOID daguMuxFinishReset(DaguMuxSession *s, const CHAR8 *reason)
{
    const UINT32 idx = daguMuxSlotIndex(s);
    if (idx < DAGU_MUX_MAX_SESSIONS) daguMuxSlotClose(gMuxSlot[idx], reason);
    dagu_mux_session_free(&gMuxTable, s);
}

// The deferred answer, i.e. the SYN-ACK for a SYN that was admitted by dagu_mux_tcp_connect_defer.
// The core builds it as it would any other handshake segment (ack = the newest host sequence seen,
// which is why a retransmitted SYN while CONNECTING only has to update that sequence), and the ACK
// deadline starts here -- the same instant it would have started if the first connect had worked --
// so the "host never acknowledged" timeout keeps its 3 s meaning.
static VOID daguMuxConnReady(DaguMuxSession &s, DaguMuxKernSlot &ks)
{
    DaguMuxState before = s.state;
    DaguMuxStep ready;

    if (dagu_mux_tcp_local_ready(&s, &ready)) {
        for (UINT32 i = 0; i < ready.outCount; ++i) daguMuxQueueSegment(&s, ready.out[i]);
    }
    ks.connectTick = 0u;
    ks.connectStartTick = 0u;
    ks.connectTries = 0u;
    ks.connectLastRc = 0;
    if (s.state == DaguMuxSynRcvd && ks.synAckTick == 0u) ks.synAckTick = nowMs();
    daguMuxTraceState(before, s.state, s.hostPort);
}

// Milliseconds since this CONNECTING phase started, i.e. since the host's first SYN of the session.
// The 10 s budget is measured on this, not on a tick count: the retry tick only throttles rebuilds
// after a hard connect errno, so a socket that is merely in flight never has its clock reset.
static UINT32 daguMuxConnectElapsed(const DaguMuxKernSlot &ks, UINT64 now)
{
    if (ks.connectStartTick == 0u || now < ks.connectStartTick) return 0u;
    return static_cast<UINT32>(now - ks.connectStartTick);
}

// Exactly one connect(2) attempt against 127.0.0.1:<localPort>: daguMuxBlockingConnect owns the
// socket, the connect and the post-connect non-blocking switch, and its single return value is now
// the whole story -- there is nothing left in flight to poll.
//   rc=0        -> connected; hand the deferred SYN-ACK to the core now (conn_ok++).
//   rc=61       -> nothing listening yet (lockdownd still starting): the helper already closed the
//                  socket, conn_refused++, and the next retry tick rebuilds one.
//   anything else -> conn_fail++, same retry tick. EINPROGRESS/EALREADY can no longer arrive
//                  because connect(2) is called on a blocking socket; should this build ever report
//                  one anyway it lands here as a plain failure and is retried -- it can never turn
//                  back into the v28 "in flight forever" wait, because no code waits for it.
// Never sleeps, never loops.
static VOID daguMuxConnectAttempt(DaguMuxSession *s, DaguMuxKernSlot &ks, UINT64 now)
{
    INT32 rc;

    /* A CONNECTING session must not own a socket (the only way to get one is a successful connect,
     * which moves the session out of CONNECTING). Released without touching the budget clocks, so a
     * stray socket cannot reset the 10 s wall clock. */
    if (ks.sock != nullptr) {
        sock_close(ks.sock);
        ks.sock = nullptr;
    }
    if (ks.connectStartTick == 0u) ks.connectStartTick = now;
    ++ks.connectTries;
    if (ks.connectTries > 1u) ++gMuxConnRetries;
    ks.connectTick = now;
    ++gMuxConnTry; /* one real socket+connect attempt, counted here so `usb.mux conn` cannot skew it */

    rc = daguMuxLocalConnect(ks, s->localPort);
    ks.connectLastRc = rc;
    gMuxLastConnectRc = rc;
    gMuxLastRc = rc;
    if (gMuxTrace != 0u) {
        LOG_ALWAYS(TAG_USB, USB_CORE, "MUX: connect try port=%u rc=%d sock=%u\n",
                   static_cast<UINT32>(s->localPort), rc, ks.sock != nullptr ? 1u : 0u);
    }

    if (rc == 0) {
        ++gMuxConnOk;
        if (gMuxTrace != 0u) {
            LOG_ALWAYS(TAG_USB, USB_CORE, "MUX: connect ok port=%u elapsed=%ums\n",
                       static_cast<UINT32>(s->localPort), daguMuxConnectElapsed(ks, now));
        }
        daguMuxConnReady(*s, ks);
        /* localReady is true from this instant, so anything the core held while waiting (it holds
         * only when !localReady) goes out now instead of on the next ESTABLISHED poll round. */
        daguMuxLocalFlush(ks);
        return;
    }
    if (rc == DAGU_MUX_ECONNREFUSED) {
        ++gMuxConnRefused;
    } else {
        ++gMuxConnFail;
    }
}

// One CONNECTING session per poll round: the budget first, then at most one retry per
// DAGU_MUX_CONNECT_RETRY_MS. Nothing here waits or polls: the connect(2) is blocking and completes
// or fails inside daguMuxConnectAttempt, so its return value is the only completion signal there
// is. This is a state poll, not a loop and not a sleep -- the caller's USB round must go on driving
// the event ring, or the controller's events would pile up while we waited for lockdownd. Returns
// true when the session is gone (the caller must not touch it again).
static bool daguMuxConnectingPoll(DaguMuxSession *s, DaguMuxKernSlot &ks, UINT64 now)
{
    UINT32 elapsed;

    /* v29: the v28 isconnected poll is gone -- it never reported completion on this build, which is
     * why every session burned the whole budget here (conn_timeout=3, last_rc=36). A CONNECTING
     * session owns no socket between attempts; this belt only releases a stray one, without touching
     * the budget clocks. */
    if (ks.sock != nullptr) {
        sock_close(ks.sock);
        ks.sock = nullptr;
    }

    elapsed = daguMuxConnectElapsed(ks, now);
    if (elapsed >= DAGU_MUX_CONNECT_BUDGET_MS) {
        /* The local service never accepted a connection within the whole budget: give up, count it,
         * and only now tell the host -- a start-up race is a non-event, a real absence still reads
         * as a reset instead of a silent hang. */
        DaguMuxStep fail;
        const INT32 lastRc = ks.connectLastRc;

        ++gMuxConnTimeouts;
        if (gMuxTrace != 0u) {
            LOG_ALWAYS(TAG_USB, USB_CORE, "MUX: connect giveup port=%u rc=%d elapsed=%ums\n",
                       static_cast<UINT32>(s->localPort), lastRc, elapsed);
        }
        if (dagu_mux_tcp_local_failed(s, &fail)) {
            for (UINT32 i = 0; i < fail.outCount; ++i) daguMuxQueueSegment(s, fail.out[i]);
        }
        LOG_WARN(TAG_USB, USB_CORE,
                 "MUX: 127.0.0.1:%u no handshake in %ums (last rc=%d), host_port=0x%04x reset\n",
                 static_cast<UINT32>(s->localPort), DAGU_MUX_CONNECT_BUDGET_MS, lastRc, s->hostPort);
        daguMuxFinishReset(s, "budget");
        return true;
    }

    /* No socket in flight by construction: the previous attempt was refused or failed hard (or none
     * was made yet). Rebuild one per retry tick at most; the budget above is wall-clock, not a tick
     * count, so a connect that keeps being refused still ends in the RST above. */
    if (ks.connectTick != 0u && now < ks.connectTick + DAGU_MUX_CONNECT_RETRY_MS) return false;
    daguMuxConnectAttempt(s, ks, now);
    return false;
}

// Execute what one state-machine step asks for: the local action first, so a refused connect can
// replace the step's SYN-ACK with its own RST, then the segments the core built.
//
// `before` is the state the session was in before the core ran, solely so the trace can print the
// transition; it costs nothing and is what makes `usb.mux trace` tell a story instead of a dump.
static VOID daguMuxApplyStepInner(DaguMuxSession *s, DaguMuxStep step);
static VOID daguMuxApplyStep(DaguMuxSession *s, DaguMuxStep step, DaguMuxState before)
{
    daguMuxApplyStepInner(s, step);
    daguMuxTraceStep(step);
    /* Read the state from the session, not from the step: a refused connect inside the step can
     * have moved it further (and the slot is still a valid static, zeroed to CLOSED, even when the
     * step freed it). */
    daguMuxTraceState(before, s->state, s->hostPort);
}

static VOID daguMuxApplyStepInner(DaguMuxSession *s, DaguMuxStep step)
{
    const UINT32 idx = daguMuxSlotIndex(s);
    DaguMuxKernSlot *ks;
    UINT32 i;

    if (idx >= DAGU_MUX_MAX_SESSIONS) return;
    ks = &gMuxSlot[idx];
    ks->lastTick = nowMs();

    if (step.local.kind == DaguMuxActConnect) {
        /* One non-blocking attempt here, then the session simply stays in CONNECTING: a refused
         * connect(2) is not fatal.  The host's usbmuxd sends its SYN the moment the vendor
         * interface appears, which on this board is before lockdownd is listening on 62078, so
         * answering RST straight away tore the link down for good -- usbmuxd never retries.
         * daguMuxConnectAttempt owns the classification and daguMuxConnectingPoll owns the rest:
         * a socket whose connect is merely in progress is kept and only polled, a refused one is
         * rebuilt on the next retry tick, and the whole phase is capped by
         * DAGU_MUX_CONNECT_BUDGET_MS (10 s from the first SYN) before the RST|ACK goes out.
         * Nothing here sleeps: a loopback connect either completes, stays in flight, or is refused
         * within the call. */
        daguMuxConnectAttempt(s, *ks, nowMs());
    } else if (step.local.kind == DaguMuxActSend) {
        /* The wire side is ESTABLISHED from the moment the host ACKs our SYN-ACK, but the local
         * connect(2) to lockdownd is usually still in progress at that point (its ACK carries the
         * first data segment).  Writing then would fail and the bytes would be lost; they are
         * held and flushed when the connect completes. */
        if (s->localReady) {
            daguMuxLocalPush(*ks, step.local.data, step.local.len);
        } else {
            daguMuxLocalHold(*ks, step.local.data, step.local.len);
        }
        /* [measure] Keep a copy of the first 1 KiB of what the host sent, for `usb.accepttest`'s
         * unix replay only. Placed on the one branch every host payload passes through exactly once
         * -- before the push/hold split -- so the copy is independent of which of the two carried
         * the bytes. Pure memcpy into a static buffer: no call, no state and no byte of the mux path
         * depends on it. */
        if (step.local.data != nullptr && step.local.len != 0u) {
            const UINTN keep = (step.local.len < DAGU_ACCEPT_PAYLOAD_BYTES)
                                   ? step.local.len
                                   : static_cast<UINTN>(DAGU_ACCEPT_PAYLOAD_BYTES);
            memcpy(gAcceptPayload, step.local.data, keep);
            gAcceptPayloadLen = static_cast<UINT32>(keep);
        }
        ks->rxBytes += static_cast<UINT32>(step.local.len);
    } else if (step.local.kind == DaguMuxActClose) {
        /* v39: a host FIN and a host RST both arrive as ActClose, but they must not be handled the
         * same way. The core leaves the session in LAST_ACK only for the host's FIN; closing the
         * local socket there sent lockdownd an RST while it was still reading/answering (its log:
         * "Could not receive size of message ... ECONNRESET"). So on a FIN: flush what the session
         * still owed, send our own FIN with shutdown(SHUT_WR), and let the drain pool keep reading
         * until the peer closes. Any other ActClose (RST, an out-of-order segment that reset the
         * session) keeps the immediate close -- there is nothing graceful left to do. */
        if (s->state == DaguMuxLastAck && ks->sock != nullptr) {
            ++gMuxFinIn;
            daguMuxLocalFlush(*ks); /* best effort: the request tail goes out before our FIN */
            (void)sock_shutdown(ks->sock, DAGU_MUX_SHUT_WR);
            daguMuxDrainAdopt(*ks, nowMs());
        } else {
            /* v41: name the hard close so the trace says which end tore the session down. */
            const bool rstStep = (step.outCount != 0u) &&
                                 ((step.out[0].flags & DAGU_TCP_RST) != 0u);

            daguMuxSlotClose(*ks, rstStep ? "host_rst" : "reset");
        }
    }

    for (i = 0; i < step.outCount; ++i) daguMuxQueueSegment(s, step.out[i]);

    if (s->state == DaguMuxReset || s->state == DaguMuxClosed) {
        daguMuxFinishReset(s, "reset");
        return;
    }
    /* The ACK deadline starts with the first SYN-ACK and is never pushed back by a retransmitted
     * SYN: a host that keeps repeating the SYN while never acknowledging is exactly the case the
     * timeout is for. */
    if (s->state == DaguMuxSynRcvd && ks->synAckTick == 0u) ks->synAckTick = nowMs();
}

static VOID daguMuxHandleTcpFrame(const DaguMuxFrame &f)
{
    DaguTcpSegment seg;
    DaguMuxSession *s;
    DaguMuxStep step;
    bool synOnly;

    gMuxRxSeq = f.header.txSeq;
    if (dagu_tcp_parse(f.payload, f.payloadLen, &seg) != DaguMuxOk) {
        ++gMuxBadSegs;
        daguMuxTraceFrame(f, nullptr);
        return;
    }
    ++gMuxRxFrames;
    if (seg.payloadLen != 0u) ++gMuxDataFrames;
    /* v40: how the host ends its connections, counted straight off the parsed segment -- no change
     * to the state machine and no new field in the pure core. The categories are not mutually
     * exclusive on purpose (a FIN|ACK counts as host_fin, a data segment counts as host_data); what
     * the operator needs is "did the host ever send a FIN (or an RST), or did it just stop". */
    if ((seg.flags & DAGU_TCP_FIN) != 0u) ++gMuxHostFin;
    if ((seg.flags & DAGU_TCP_RST) != 0u) ++gMuxHostRst;
    if (seg.payloadLen != 0u) ++gMuxHostData;
    if ((seg.flags & (DAGU_TCP_SYN | DAGU_TCP_FIN | DAGU_TCP_RST)) == 0u &&
        seg.payloadLen == 0u) {
        ++gMuxHostAckonly;
    }
    /* v41: the host's RST, with its own sequence/acknowledgement numbers and the whole mux frame
     * length. If its ack is not the sequence we would expect next, the host decided our stream was
     * out of window rather than malformed -- that is the difference between a numbering bug and a
     * content bug, and this line is what separates them. */
    if (gMuxTrace != 0u && (seg.flags & DAGU_TCP_RST) != 0u) {
        LOG_ALWAYS(TAG_USB, USB_CORE, "MUX: HOST RST len=%u seq=%u ack=%u plen=%u\n",
                   static_cast<UINT32>(f.header.length), static_cast<UINT32>(seg.seq),
                   static_cast<UINT32>(seg.ack), static_cast<UINT32>(seg.payloadLen));
    }
    daguMuxTraceFrame(f, &seg);

    s = dagu_mux_session_find_by_port(&gMuxTable, seg.sport);
    synOnly = ((seg.flags & DAGU_TCP_SYN) != 0u) && ((seg.flags & DAGU_TCP_ACK) == 0u);
    if (s == nullptr) {
        if (!synOnly) {
            /* No session for this port and it is not a fresh SYN: refuse instead of letting the
             * core's CLOSED state drop it silently and leave the host waiting on its own timer.
             * Payload here usually means the idle timeout just released the session the host is
             * still writing to, so it is counted separately (`orphan_data`) instead of looking
             * exactly like a SYN for a closed port. */
            if (seg.payloadLen != 0u) ++gMuxOrphanData;
            if (gMuxTrace != 0u) {
                LOG_ALWAYS(TAG_USB, USB_CORE,
                           "MUX: orphan data sport=0x%04x plen=%u -> RST|ACK\n",
                           static_cast<UINT32>(seg.sport), static_cast<UINT32>(seg.payloadLen));
            }
            daguMuxQueueRefusal(seg);
            return;
        }
        s = dagu_mux_session_alloc(&gMuxTable, seg.sport, seg.dport);
        if (s == nullptr) {
            /* All four slots are in use: refuse, exactly like a listen backlog of zero. */
            ++gMuxTableFull;
            daguMuxQueueRefusal(seg);
            return;
        }
        {
            const UINT32 idx = daguMuxSlotIndex(s);
            if (idx < DAGU_MUX_MAX_SESSIONS) memset(&gMuxSlot[idx], 0, sizeof(gMuxSlot[idx]));
        }
        /* A brand-new SYN is admitted *without an answer*: the local connect(2) is attempted now and
         * the SYN-ACK waits for it (CONNECTING).  Answering here is what used to turn a start-up
         * race into a dead link -- lockdownd is not listening yet at the moment macOS sends its SYN,
         * the connect came back ECONNREFUSED, and the RST that produced is final because usbmuxd
         * does not retry.  daguMuxPoll drives the retries from the USB round. */
        {
            DaguMuxState before = s->state;
            DaguMuxStep deferred;
            if (dagu_mux_tcp_connect_defer(s, &seg, &deferred)) {
                daguMuxApplyStep(s, deferred, before);
            }
        }
        return;
    }
    /* A retransmitted SYN (the host repeats it until our SYN-ACK arrives) finds the session in
     * SYN_RCVD and the core answers with the very same SYN-ACK, without a second Connect action. */
    {
        const DaguMuxState before = s->state;
        dagu_mux_tcp_input(s, &seg, &step);
        daguMuxApplyStep(s, step, before);
    }
}

// A dep6 completion -> complete mux frames -> per-proto dispatch. This is the only proto switch on the
// wire: the version answer, the log-level drop and the TCP path all start here.
static VOID daguMuxHandleFrames(DaguUsbHw &hw, const UINT8 *data, UINT32 len)
{
    DaguMuxFrame frames[DAGU_MUX_RX_FRAMES];
    UINTN count = 0u;
    DaguMuxStatus status;

    daguMuxEnsureInit();
    status = dagu_mux_stream_push(&gMuxStream, data, len, frames, DAGU_MUX_RX_FRAMES, &count);
    if (status != DaguMuxOk) {
        /* A malformed or oversized stream is dropped whole by the core (a length-delimited stream
         * cannot be resynchronised reliably); it is counted on both sides. */
        ++gMuxBadSegs;
        LOG_DEBUG(TAG_USB, USB_CORE, "MUX: stream push status=%d\n", static_cast<INT32>(status));
        return;
    }
    for (UINTN i = 0; i < count; ++i) {
        const DaguMuxFrame &f = frames[i];
        /* v42: the host's mux header, verbatim from the parser. Compared against the `outhdr`
         * lines this answers whether the two directions keep independent, monotonic tx_seq
         * sequences -- a host that silently drops our frames because our tx_seq does not follow
         * its expectation is only visible here. */
        if (gMuxTrace != 0u) {
            LOG_ALWAYS(TAG_USB, USB_CORE,
                       "MUX: inhdr proto=%u len=%u magic=0x%08x tx_seq=%u rx_seq=%u\n",
                       static_cast<UINT32>(f.header.proto), static_cast<UINT32>(f.header.length),
                       f.header.magic, static_cast<UINT32>(f.header.txSeq),
                       static_cast<UINT32>(f.header.rxSeq));
        }
        switch (f.header.proto) {
        case DAGU_MUX_PROTO_VERSION:
            /* Version negotiation: the existing automatic answer, unchanged, and still behind
             * usb.muxauto so `usb.muxauto off` stays the A/B switch it always was. */
            gMuxRxSeq = f.header.txSeq;
            daguMuxTraceFrame(f, nullptr);
            if (gVendorMuxAuto && f.payload != nullptr) {
                daguVendorMuxAutoReply(hw, f.payload - f.header.headerLen, f.header.length);
            }
            break;
        case DAGU_MUX_PROTO_PLIST:
            /* proto 2 is the host-log-level announcement, not a member of the TCP stream: a 17-byte
             * frame (16-byte v2 header + one level byte) whose first four bytes would be read as a
             * TCP header with sport 0x0000 / dport 0x0002 if it were ever fed to the state machine.
             * Recorded and dropped. */
            ++gVendorLogLevelPkts;
            daguMuxTraceFrame(f, nullptr);
            if (f.payloadLen >= 1u && f.payload != nullptr) gMuxLogLevel = f.payload[0];
            LOG_DEBUG(TAG_USB, USB_CORE, "MUX: proto=2 log level=%u (dropped, not TCP)\n",
                      gMuxLogLevel);
            break;
        case DAGU_MUX_PROTO_TCP:
            daguMuxHandleTcpFrame(f);
            break;
        default:
            /* Unreachable: dagu_mux_parse_header only admits 0/2/6. Counted so a parser change
             * cannot turn into a silent hole here. */
            ++gMuxBadSegs;
            break;
        }
    }
}

// Everything the local sockets have to say, plus the four ways a session can end without the host
// saying anything: the local connect(2) completion (including the deferred SYN-ACK of a session
// still in CONNECTING, which is retried here rather than from a sleep), the SYN_RCVD SYN-ACK ->
// established session, and a half-closed session that is never finished. Runs once per poll round on
// the console thread and never blocks.
static VOID daguMuxPoll(VOID)
{
    const UINT64 now = nowMs();

    daguMuxEnsureInit();
    /* v39: half-closed sockets have no session left to drive them, so they are serviced here, once
     * per round, before the session table. One non-blocking read each; nothing sleeps. */
    daguMuxDrainPoll(now);
    for (UINT32 i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        DaguMuxSession *s;
        DaguMuxKernSlot *ks;

        if (gMuxTable.used[i] == 0u) continue;
        s = &gMuxTable.sessions[i];
        ks = &gMuxSlot[i];
        /* (0) CONNECTING: the SYN was admitted but not answered yet, because the local connect(2)
         * to lockdownd is still being retried.  This branch must come *before* (c) below, which
         * would otherwise treat "no socket" as a half-closed session and release it after 3 s --
         * long before the 10 s connect budget is used up.  Nothing else applies to the session
         * while the answer is outstanding: there is no connected socket to read and the wire side
         * has not seen a SYN-ACK, so any data/FIN from the host is dropped by the core. */
        if (s->state == DaguMuxConnecting) {
            (void)daguMuxConnectingPoll(s, *ks, now);
            continue;
        }

        /* (a) SYN_RCVD only: the host never acknowledged our SYN-ACK.  An ESTABLISHED session is
         * never on a fixed budget from its handshake -- a live stream must not be killed for being
         * old; it is aged out by (d) on traffic instead. */
        if (s->state == DaguMuxSynRcvd && ks->synAckTick != 0u &&
            now > ks->synAckTick + DAGU_MUX_ACK_TIMEOUT_MS) {
            DaguMuxStep fail;
            ++gMuxTimeouts;
            if (dagu_mux_tcp_local_failed(s, &fail)) {
                for (UINT32 k = 0; k < fail.outCount; ++k) daguMuxQueueSegment(s, fail.out[k]);
            }
            LOG_WARN(TAG_USB, USB_CORE, "MUX: host_port=0x%04x no ACK in %ums, session dropped\n",
                     s->hostPort, DAGU_MUX_ACK_TIMEOUT_MS);
            daguMuxFinishReset(s, "timeout");
            continue;
        }

        /* (b) is gone in v29. In v28 the local connect(2) could still be in progress when the wire
         * handshake completed (the host ACKs our SYN-ACK first), so a socket could exist while
         * localReady was still false, and sock_isconnected() was polled here to finish it. The
         * connect is blocking now: it returns 0 before the SYN-ACK is sent, so owning a socket and
         * localReady being true happen in the same call and this branch cannot fire. */
        /* (c) a half-closed session whose socket is already gone, aged out on the same 3 s budget so
         * a host that walks away cannot hold one of the four slots for ever. */
        if (ks->sock == nullptr && ks->lastTick != 0u &&
            now > ks->lastTick + DAGU_MUX_ACK_TIMEOUT_MS) {
            daguMuxFinishReset(s, "aging");
            continue;
        }

        if (ks->sock == nullptr) continue;
        if (s->state != DaguMuxEstablished && s->state != DaguMuxFinWait) continue;

        /* (d) idle: nothing in either direction for DAGU_MUX_IDLE_TIMEOUT_MS.  Every step stamps
         * lastTick (host segment or local read), so this measures activity, not the age of the
         * session.  RST|ACK releases both ends and the host reconnects instead of writing into a
         * slot that no longer exists. */
        if (ks->lastTick != 0u && now > ks->lastTick + DAGU_MUX_IDLE_TIMEOUT_MS) {
            DaguMuxStep fail;
            ++gMuxIdleOuts;
            if (dagu_mux_tcp_local_failed(s, &fail)) {
                for (UINT32 k = 0; k < fail.outCount; ++k) daguMuxQueueSegment(s, fail.out[k]);
            }
            LOG_WARN(TAG_USB, USB_CORE,
                     "MUX: host_port=0x%04x idle %ums, session released\n", s->hostPort,
                     DAGU_MUX_IDLE_TIMEOUT_MS);
            daguMuxFinishReset(s, "idle");
            continue;
        }

        /* Retry a short write before reading, so bytes inside one direction stay in order. */
        daguMuxLocalFlush(*ks);

        for (UINT32 round = 0; round < DAGU_MUX_POLL_READS; ++round) {
            DaguMuxIovec iov;
            DaguMuxMsghdr msg;
            DaguMuxStep dataStep;
            UINTN want;
            UINTN got = 0u;
            INT32 rc;

            /* Never advance our sequence number for a frame the queue cannot hold: the core consumes
             * the data the moment it builds the segment, so the room is worked out first and only that
             * much is read out of the socket (the rest keeps sitting in its receive buffer). */
            {
                const UINT32 room = DAGU_MUX_TXQ_SLOTS - gMuxTxqCount;
                UINT32 slices = room; /* one queued frame per slice, so room is the slice cap */
                if (slices > DAGU_MUX_POLL_READS) slices = DAGU_MUX_POLL_READS;
                if (slices == 0u) break;
                want = (UINTN)slices * DAGU_MUX_LOCAL_CHUNK;
            }

            iov.base = gMuxLocalBuf;
            iov.len = want; /* up to 4 KiB, one frame per 1 KiB slice below */
            memset(&msg, 0, sizeof(msg));
            msg.iov = &iov;
            msg.iovLen = 1;
            /* [measure] Sentinel the whole span this call may write, so the head printed afterwards
             * is either bytes the kernel wrote or untouched 0xAA -- never payload left over from an
             * earlier round of this same loop. Only when tracing: the mux path stays byte-identical
             * with the trace off. */
            if (gMuxTrace != 0u) memset(gMuxLocalBuf, DAGU_MUX_RX_SENTINEL, want);
            rc = sock_receive(ks->sock, &msg, 0, &got);
            gMuxLastRc = rc;
            if (gMuxTrace != 0u) daguMuxTraceRecv(rc, got, want, gMuxLocalBuf);
            if (rc != 0 || got == 0u) {
                if (rc == DAGU_MUX_ECONNRESET || rc == DAGU_MUX_ENOTCONN ||
                    rc == DAGU_MUX_ECONNREFUSED || (rc == 0 && got == 0u)) {
                    /* Hard error or orderly EOF: start our half of the close, then let go of the
                     * socket. The session itself survives until the host ACKs our FIN. */
                    DaguMuxStep closeStep;
                    {
                        const DaguMuxState before = s->state;
                        if (dagu_mux_tcp_local_close(s, &closeStep)) {
                            daguMuxApplyStep(s, closeStep, before);
                        }
                    }
                    daguMuxSlotClose(*ks, (rc == 0) ? "local_eof" : "local_err");
                }
                break; /* EAGAIN (nothing to read) also ends the round */
            }

            for (UINTN off = 0; off < got; off += DAGU_MUX_LOCAL_CHUNK) {
                const UINTN take = (got - off < DAGU_MUX_LOCAL_CHUNK) ? (got - off)
                                                                     : DAGU_MUX_LOCAL_CHUNK;
                DaguMuxState before = s->state;
                if (!dagu_mux_tcp_local_data(s, gMuxLocalBuf + off, take, &dataStep)) break;
                ks->txBytes += static_cast<UINT32>(take);
                daguMuxApplyStep(s, dataStep, before);
                if (gMuxTable.used[i] == 0u) break; /* ApplyStep can free the session */
            }
            if (gMuxTable.used[i] == 0u) break;
            if (ks->sock == nullptr) break;
        }
    }
}


// End every session and drop every queued frame. Called from daguResetVendorState, the one place a
// re-configuration, a bus reset, a disconnect and the teardown all pass through -- so a hand-back can
// never leave a TCP socket connected to lockdownd behind.
static VOID daguMuxResetAll(VOID)
{
    daguMuxDrainCloseAll(); /* sockets that outlived their session belong to this interface too */
    for (UINT32 i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        if (gMuxSlot[i].sock != nullptr) {
            const UINT32 drained = daguMuxDrainReceive(gMuxSlot[i]); /* v40 */

            if (gMuxTrace != 0u) {
                LOG_ALWAYS(TAG_USB, USB_CORE,
                           "MUX: slot close reason=teardown rx=%u tx=%u drained=%u pend=%u\n",
                           gMuxSlot[i].rxBytes, gMuxSlot[i].txBytes, drained,
                           gMuxSlot[i].pendLen - gMuxSlot[i].pendOff);
            }
            sock_close(gMuxSlot[i].sock);
            gMuxSlot[i].sock = nullptr;
        }
        memset(&gMuxSlot[i], 0, sizeof(gMuxSlot[i]));
        memset(&gMuxTable.sessions[i], 0, sizeof(gMuxTable.sessions[i]));
        gMuxTable.sessions[i].state = DaguMuxClosed;
        gMuxTable.used[i] = 0u;
    }
    gMuxTxqHead = 0u;
    gMuxTxqCount = 0u;
    gMuxStream.used = 0u;
    gMuxInited = 1u;
}

// Everything the vendor pair remembers about a live configuration, cleared in one place so the
// bring-up, a bus reset, a disconnect and the teardown cannot each forget a different field. The
// usbmux sessions go with it: their sockets belong to this interface, and a hand-back that left one
// connected to lockdownd would leak it past the point where anything could still answer for it.
// This is step 7 of `usb.teardown` (and the same call a re-configuration or a bus reset makes).
static VOID daguResetVendorState(VOID)
{
    gVendorConfigured = 0;
    dagu_usb_host_marker_withdraw(); /* v44: an unconfigured interface has no host */
    gVendorOutArmed = false;
    gVendorOutRsc = 0;
    gVendorInBusy = false;
    gVendorInRsc = 0;
    daguMuxResetAll();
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
    // A re-configuration starts the vendor pair from scratch as well: end whatever it had queued, then
    // clear its bookkeeping. Without the end-transfer a re-SET_CONFIGURATION would leave a transfer
    // pending on dep6/dep7 that no completion event can ever retire; without the reset, a stale
    // `armed` from the previous configuration would make daguArmVendorOut refuse to re-arm dep6.
    // Both calls are no-ops until the vendor pair has been armed once, so the legacy identity issues
    // exactly the same commands it always did.
    daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_OUT, gVendorOutRsc, gVendorOutArmed);
    daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_IN, gVendorInRsc, gVendorInBusy);
    daguResetVendorState();
    // DEPSTARTCFG with the starting endpoint number as its parameter, then one SETEPCONFIG per
    // endpoint. FIFO numbers are fixed and match the bring-up's allocation table:
    //   dep2=0 (EP1 OUT), dep3=1 (EP1 IN), dep5=2 (EP2 IN interrupt), dep6=3, dep7=4 (vendor pair).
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
    if (gDaguUsbIdMode == DAGU_USB_ID_APPLE) {
        // Interface 2 (the vendor pair) only exists in the Apple configuration. Both endpoints are
        // bulk with the same max packet size as the console's own, and both reuse a FIFO slice the
        // bring-up already sized, so nothing about the CDC endpoints changes when they are enabled.
        (void)daguEpCmd(hw, DAGU_USB_DEP_VENDOR_OUT, DWC3_DEPCMD_SETEPCONFIG,
                        DWC3_DEPCFG_EP_TYPE(2) | DWC3_DEPCFG_MAX_PACKET_SIZE(hw.bulkMps) |
                            DWC3_DEPCFG_FIFO_NUMBER(DAGU_USB_FIFO_VENDOR_OUT),
                        ev | DWC3_DEPCFG_EP_NUMBER(DAGU_USB_DEP_VENDOR_OUT), 0);
        (void)daguEpCmd(hw, DAGU_USB_DEP_VENDOR_OUT, DWC3_DEPCMD_SETTRANSFRESOURCE,
                        DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
        (void)daguEpCmd(hw, DAGU_USB_DEP_VENDOR_IN, DWC3_DEPCMD_SETEPCONFIG,
                        DWC3_DEPCFG_EP_TYPE(2) | DWC3_DEPCFG_MAX_PACKET_SIZE(hw.bulkMps) |
                            DWC3_DEPCFG_FIFO_NUMBER(DAGU_USB_FIFO_VENDOR_IN),
                        ev | DWC3_DEPCFG_EP_NUMBER(DAGU_USB_DEP_VENDOR_IN), 0);
        (void)daguEpCmd(hw, DAGU_USB_DEP_VENDOR_IN, DWC3_DEPCMD_SETTRANSFRESOURCE,
                        DWC3_DEPXFERCFG_NUM_XFER_RES(1), 0, 0);
        hw.wr(DWC3_DALEPENA, hw.rd(DWC3_DALEPENA) | DWC3_DALEPENA_EP(DAGU_USB_DEP_VENDOR_OUT) |
                                  DWC3_DALEPENA_EP(DAGU_USB_DEP_VENDOR_IN));
        gVendorConfigured = 1u;
    /* v44: the host can only pair while lockdownd's detect_connected_usb_host() finds a
     * service it recognises, and it only looks after our gadget has been configured -- so the
     * marker is published here, next to the interface announcement, rather than at probe
     * time. */
    (VOID)dagu_usb_host_marker_publish();
    }
    daguArmBulkOut(hw);
    daguArmVendorOut(hw);
}

// ---------------------------------------------------------------------------------------------
// Standard control requests.

// The Apple-mode string table. Only index 2 (iProduct) differs: the manufacturer and -- more
// importantly -- the serial number stay, because iSerialNumber 3 must resolve or the host will not
// finish enumeration (macOS keys its /dev entry on it).
static const CHAR8 *const kUsbStringsApple[4] = {
    nullptr,
    "Xiaomi",
    "dagu Composite",
    "DAGUDBG01",
};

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
    const CHAR8 *s = (gDaguUsbIdMode == DAGU_USB_ID_APPLE) ? kUsbStringsApple[idx] : kUsbStrings[idx];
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

// The Apple identity keeps the very same CDC-ACM console on interfaces 0/1 and adds interface 2 as
// a vendor-specific bulk pair; DaguUsbWire.h owns the 98 bytes and the four MPS offsets. Copy the
// template (it lives in read-only data, the MPS bytes differ per connect speed) and patch the four
// bulk wMaxPacketSize fields. The offsets carry a static_assert in the header, so a wrong one cannot
// compile. Returns DAGU_USB_APPLE_CFG_LEN.
static UINT32 daguUsbBuildAppleConfigDesc(UINT8 *out, UINT16 bulkMps)
{
    const UINT8 lo = static_cast<UINT8>(bulkMps & 0xFFu);
    const UINT8 hi = static_cast<UINT8>((bulkMps >> 8) & 0xFFu);
    for (UINT32 i = 0; i < DAGU_USB_APPLE_CFG_LEN; ++i) out[i] = kUsbAppleConfigTpl[i];
    const UINT32 offs[4] = {DAGU_USB_APPLE_EP1_OUT_MPS_OFF, DAGU_USB_APPLE_EP1_IN_MPS_OFF,
                            DAGU_USB_APPLE_EP3_OUT_MPS_OFF, DAGU_USB_APPLE_EP4_IN_MPS_OFF};
    for (UINT32 i = 0; i < 4u; ++i) {
        out[offs[i]] = lo;
        out[offs[i] + 1u] = hi;
    }
    return DAGU_USB_APPLE_CFG_LEN;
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
    // M3 handover selftest. `usb.selftest <ms>` arms these on the console thread (the command
    // runs on it), the thread's stopped state honours them, and the recovery is unconditional so
    // a failed step can never leave the console down.
    bool selftestArmed = false;      // a re-bring-up is scheduled
    bool selftestRunning = false;    // the current stop was requested by usb.selftest
    UINT64 selftestDueTick = 0;      // nowMs() when the re-bring-up is due
    UINT64 selftestStartTick = 0;    // nowMs() when the teardown started (for the elapsed report)
    UINT32 selftestDelayMs = 0;      // the requested stop window
    UINT32 selftestEventsAtStop = 0; // hw.usbEvents when the stop began
    UINT32 selftestStepMask = 0;     // per-step success bitmask the teardown reported
    // `usb.reinit [confirm]`: a plain re-bring-up (no teardown first) that must *not* run inside the
    // command handler, because that handler executes inside daguPollUsbEvents' event-pump frame.
    // A bring-up detaches and re-programs the event ring, so the frame that carried the command
    // would go on to write its -- now meaningless -- pending count back into the new ring and the
    // console never sees an event again. The poll thread therefore runs this at the top of its
    // loop, which is exactly where the usb.selftest recovery runs, and the delay lets the
    // acknowledgement reach the host before the port drops.
    bool reinitArmed = false;        // a plain re-bring-up is scheduled
    UINT64 reinitDueTick = 0;        // nowMs() when it may run
    bool pollActive = false;         // guards daguPollUsbEvents against re-entrant entry
    // Set by `usb.teardown`: the poll thread returns and never touches the controller again.
    // Nothing can clear it — with the CDC gone there is no channel left to ask through.
    bool threadExit = false;
    CHAR8 cmdLine[256] = {};
    UINT32 cmdLen = 0;
};

static DaguSession *gSession = nullptr;

// Implemented further down, next to the controller code they drive; the command dispatcher above
// them is where an operator reaches them.
static VOID daguUsbSmmuStatus(DaguSession &s);
static VOID daguTearDownController(DaguSession &s, bool scheduleRecovery, UINT32 recoveryDelayMs);
static bool daguReinitController(DaguSession &s, bool emit);

// `usb.smmu`: what apps_smmu holds *now*, what the bring-up backed up, what a restore would put
// back, and the state of every protected SID. Read-only — nothing here writes hardware, which is
// what makes it the safe first command to run against a live console.
static VOID daguUsbSmmuStatus(DaguSession &s)
{
    CHAR8 buf[256];
    DaguUsbHw &hw = s.hw;
    if (!hw.smmu) {
        s.reply.writeStr("[usb] SMMU: window not mapped (firmware bypass or map failure)\r\n");
        return;
    }
    daguSmmuIo io = {const_cast<UINT32 *>(hw.smmu), daguSmmuIoRd, daguSmmuIoWr};
    const UINT32 idr0 = io.rd(io.ctx, DAGU_SMMU_IDR0);
    const UINT32 idr1 = io.rd(io.ctx, DAGU_SMMU_IDR1);
    UINT32 count = idr0 & 0xFFu;
    if (count > 128u) count = 128u;
    const UINT32 pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const UINT32 banks = idr1 & 0xFFu;

    snprintf(buf, sizeof(buf),
             "[usb] SMMU: idr0=0x%08x idr1=0x%08x slots=%u banks=%u pages=%u bypass_bank=%u "
             "restored=%u journal=%u\r\n",
             idr0, idr1, count, banks, pages, hw.smmuBank, hw.smmuRestored ? 1u : 0u,
             hw.smmuUndoCount);
    s.reply.writeStr(buf);

    // Where stream 0 is mapped right now, scanned fresh instead of trusting what the bring-up
    // remembers, so a native stack's own edits show up here too.
    INT32 usbSlot = -1;
    UINT32 usbSmr = 0;
    UINT32 usbS2cr = 0;
    for (UINT32 i = 0; i < count; ++i) {
        // Same three slots the configure pass refuses to reason about (UFS 2/3, display 4):
        // their SMR masks make the SID comparison unreliable, so they must not be reported as
        // "the USB0 slot" either.
        if (i == 2u || i == 3u || i == 4u) continue;
        const UINT32 smr = io.rd(io.ctx, DAGU_SMMU_SMR(i));
        if (!(smr & DAGU_SMMU_SMR_VALID)) continue;
        if (daguSmmuIsProtected(smr)) continue;
        const UINT32 mask = (smr >> 16) & DAGU_SMMU_SMR_MASK_MASK;
        if (((smr ^ DAGU_USB0_SMMU_SID) & DAGU_SMMU_SID_MASK & ~mask) == 0u) {
            usbSlot = static_cast<INT32>(i);
            usbSmr = smr;
            usbS2cr = io.rd(io.ctx, DAGU_SMMU_S2CR(i));
            break;
        }
    }
    if (usbSlot >= 0) {
        const UINT32 cb = usbS2cr & DAGU_SMMU_S2CR_CBNDX_MASK;
        snprintf(buf, sizeof(buf),
                 "[usb] SMMU: usb0 sid=0x%04x slot=%d smr=0x%08x s2cr=0x%08x cb=%u type=%u\r\n",
                 DAGU_USB0_SMMU_SID, usbSlot, usbSmr, usbS2cr, cb,
                 (usbS2cr >> 16) & DAGU_SMMU_S2CR_TYPE_MASK);
        s.reply.writeStr(buf);
        if ((usbS2cr & DAGU_SMMU_S2CR_TYPE_MASK) == 0u && cb < banks) {
            const UINT32 cbOff = DAGU_SMMU_CB_PAGE(pages, cb);
            snprintf(buf, sizeof(buf),
                     "[usb] SMMU: usb0 cb%u sctlr=0x%08x cbar=0x%08x cba2r=0x%08x\r\n", cb,
                     io.rd(io.ctx, cbOff), io.rd(io.ctx, DAGU_SMMU_CBAR(cb)),
                     io.rd(io.ctx, DAGU_SMMU_CBA2R(cb)));
            s.reply.writeStr(buf);
        }
    } else {
        s.reply.writeStr("[usb] SMMU: usb0 sid=0x0000 not mapped by any live slot\r\n");
    }

    snprintf(buf, sizeof(buf),
             "[usb] SMMU: backup smr=0x%08x s2cr=0x%08x (as found at first bring-up)\r\n",
             hw.smmuOrigSmr, hw.smmuOrigS2cr);
    s.reply.writeStr(buf);

    // The journal is exactly the set of registers daguUsbRestoreSmmu would write back.
    for (UINT32 i = 0; i < hw.smmuUndoCount && i < 12u; ++i) {
        snprintf(buf, sizeof(buf), "[usb] SMMU: undo[%u] off=0x%05x -> 0x%08x\r\n", i,
                 hw.smmuUndo[i].off, hw.smmuUndo[i].val);
        s.reply.writeStr(buf);
    }

    UINT32 protectedMapped = 0;
    for (UINT32 p = 0; p < DAGU_SMMU_PROTECTED_COUNT; ++p) {
        UINT32 hitSmr = 0;
        UINT32 hitS2cr = 0;
        INT32 hitSlot = -1;
        for (UINT32 i = 0; i < count; ++i) {
            if (i == 2u || i == 3u || i == 4u) continue;
            const UINT32 smr = io.rd(io.ctx, DAGU_SMMU_SMR(i));
            if (!(smr & DAGU_SMMU_SMR_VALID)) continue;
            const UINT32 mask = (smr >> 16) & DAGU_SMMU_SMR_MASK_MASK;
            if (((smr ^ kDaguSmmuProtectedSids[p]) & DAGU_SMMU_SID_MASK & ~mask) == 0u) {
                hitSlot = static_cast<INT32>(i);
                hitSmr = smr;
                hitS2cr = io.rd(io.ctx, DAGU_SMMU_S2CR(i));
                break;
            }
        }
        if (hitSlot < 0) continue;
        ++protectedMapped;
        if (protectedMapped <= 6u) {
            snprintf(buf, sizeof(buf),
                     "[usb] SMMU: protect sid=0x%04x slot=%d smr=0x%08x s2cr=0x%08x (untouched)\r\n",
                     kDaguSmmuProtectedSids[p], hitSlot, hitSmr, hitS2cr);
            s.reply.writeStr(buf);
        }
    }
    snprintf(buf, sizeof(buf), "[usb] SMMU: protected mapped=%u of %u listed\r\n", protectedMapped,
             static_cast<UINT32>(DAGU_SMMU_PROTECTED_COUNT));
    s.reply.writeStr(buf);
}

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
            // The identity switch. In legacy mode both branches below are exactly what this console
            // has always sent (67-byte CDC-only configuration, VID 0x1209/0x0001); in apple mode they
            // are the IAD composite device (98-byte configuration, VID 0x05AC/0x8600).
            const bool appleId = (gDaguUsbIdMode == DAGU_USB_ID_APPLE);
            if (dtype == 1u) {
                const UINT8 *dev = appleId ? daguUsbDeviceDescApple : daguUsbDeviceDesc;
                const UINTN devLen = appleId ? sizeof(daguUsbDeviceDescApple) : sizeof(daguUsbDeviceDesc);
                memcpy(out, dev, devLen);
                resp = static_cast<UINT32>(devLen);
            } else if (dtype == 2u) {
                resp = appleId ? daguUsbBuildAppleConfigDesc(out, hw.bulkMps)
                               : daguUsbBuildConfigDesc(out, hw.bulkMps);
            } else if (dtype == 3u) {
                resp = daguBuildStringDesc(val & 0xFFu, out);
                if (!resp) stall = true;
            } else if (dtype == 6u) {
                // Device qualifier: a USB 2.0 device that is only ever high-speed still has to
                // answer this, or Windows re-enumerates it. Its class triple has to agree with the
                // device descriptor of the mode that is actually active, or a host that reads both
                // sees a composite device that claims to be a single-class one.
                static const UINT8 kQual[10] = {10, 6, 0x00, 0x02, 0x02, 0x02, 0x00, 64, 1, 0};
                memcpy(out, kQual, 10);
                if (appleId) {
                    out[4] = 0xEF;
                    out[5] = 0x02;
                    out[6] = 0x01;
                }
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

// `trace.dump <first> <count>` 是唯一一页能吐十几 KiB 的命令：160 条 × 86 B 定宽 E 行
// 加头尾约 13.6 KiB，一次写不完。usbLogCmdOut 是 all-or-nothing 逐行直写，空间不够时
// 后面的行会被**静默**丢掉 —— 读回来就是"页头 n=160、实际只有一半"，比不答更误导。
// 所以分页前先看剩余空间：不足 15360 B 直接回 busy，让操作者重试而不是拿到残缺的一页。
#define DAGU_USB_TRACE_PAGE_BYTES 15360u

// 只认 `trace.dump <a> <b>`（两个参数）这种形态：一个参数的 trace.dump [N] 是人读输出，
// 单行几十字节，不需要预留整页。命令本身大小写不敏感，和 DebugConsole 的匹配规则一致。
static bool daguUsbIsTracePageCommand(const CHAR8 *raw)
{
    static const CHAR8 kPrefix[] = "trace.dump";
    UINT32 i = 0;
    for (; kPrefix[i] != '\0'; ++i) {
        CHAR8 c = raw[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<CHAR8>(c - 'A' + 'a');
        if (c != kPrefix[i]) return false;
    }
    if (raw[i] != ' ' && raw[i] != '\t') return false;
    // 数一数后面还剩几个 token：>= 2 才是分页形态
    UINT32 tokens = 0;
    while (raw[i] != '\0') {
        while (raw[i] == ' ' || raw[i] == '\t') ++i;
        if (raw[i] == '\0') break;
        ++tokens;
        while (raw[i] != '\0' && raw[i] != ' ' && raw[i] != '\t') ++i;
    }
    return tokens >= 2u;
}

// M1 Sensors Hub P0-3: the `sensor.*` family from package/Sensors (scripts/dagu/dagu-sensors.py,
// force-loaded through CONFIG_XNU_EXTRA_LD_ARCHIVES). Weak on purpose: the sensors archive also has to
// link on a build where the boot arg leaves them inert, and this console must still answer `help` the
// same way when it is absent altogether.
extern "C" BOOL dagu_sensors_handle_command(const CHAR8 *cmd,
                                            VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                            VOID *ctx) __attribute__((weak_import));

// M2 Audio Phase A: the `audio.*` family from package/Media/Audio (scripts/dagu/dagu-media-audio.py, force-loaded
// through CONFIG_XNU_EXTRA_LD_ARCHIVES). Weak for the same reason as the sensors family above: the
// console must answer every command it already owns when the audio archive is absent, and the audio
// survey is only ever a read of what the boot loader left behind.
extern "C" BOOL dagu_audio_handle_command(const CHAR8 *cmd,
                                          VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                          VOID *ctx) __attribute__((weak_import));

// M4-B EPSS CPU frequency: the `cpu.*` family from package/Power/DaguEpss.cpp, which rides in the
// always force-loaded libDaguPowerReset.a (scripts/dagu/dagu-power-platform.py) rather than in the
// PMGR archive, because CONFIG_XNU_SHENG_PMGR=0 never puts that one on the link line. Weak like the
// two families above so the console still answers every command it already owns without it.
extern "C" BOOL dagu_epss_handle_command(const CHAR8 *cmd,
                                         VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                         VOID *ctx) __attribute__((weak_import));

// M5 charging: the `chg.*` family from package/Power/charging (scripts/dagu/dagu-charging.py, force-loaded
// through CONFIG_XNU_EXTRA_LD_ARCHIVES). Weak like the three families above -- the console must answer
// every command it already owns on a build without the charger, and this handler only claims `chg.`.
extern "C" BOOL dagu_chg_handle_command(const CHAR8 *cmd,
                                       VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                       VOID *ctx) __attribute__((weak_import));

// M5 Bluetooth Phase A: the `bt.*` family from package/Bluetooth (scripts/dagu/dagu-bluetooth.py,
// force-loaded through CONFIG_XNU_EXTRA_LD_ARCHIVES). Weak like the four families above -- the console
// must answer every command it already owns on a build without the probe, and this handler only claims
// `bt.` commands. `dagu-bt` is 0 on this board, so bt.status answers from the recorded (idle) state
// until someone types bt.probe, which initialises the probe lazily and runs Phase A on demand.
extern "C" BOOL dagu_bt_handle_command(const CHAR8 *cmd,
                                      VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                      VOID *ctx) __attribute__((weak_import));

// M5 Wi-Fi Phase A: the `wifi.*` family from package/Wifi (scripts/dagu/dagu-wifi.py, force-loaded
// through CONFIG_XNU_EXTRA_LD_ARCHIVES). Same weak shape and the same reason, and it only claims
// `wifi.` commands. `dagu-wifi` is 0 on this board, so wifi.status answers from the recorded (idle)
// record until someone types wifi.probe, which lazily initialises the archive and runs the one-shot
// PCIe0 + QMP PHY + QCA6390 probe on demand.
extern "C" BOOL dagu_wifi_handle_command(const CHAR8 *cmd,
                                        VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                        VOID *ctx) __attribute__((weak_import));

// M1 video decoder: the `video.*` family from package/Media/Video (scripts/dagu/dagu-media-video.py, force-loaded
// through CONFIG_XNU_EXTRA_LD_ARCHIVES). Same weak shape, same signature and the same reason as the
// families above -- the console must answer every command it already owns on a build without the video
// archive -- and it only claims `video.` commands. `dagu-video` is 0 on this board, so video.status
// answers from the recorded (idle) state until someone types video.probe, which initialises the driver
// on demand; the Venus power sequence and PAS 9 handshake are never run from a boot path.
extern "C" BOOL dagu_video_handle_command(const CHAR8 *cmd,
                                         VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                         VOID *ctx) __attribute__((weak_import));

// PM8150 SPMI wall clock (package/Power/rtc/DaguRtc.cpp, compiled into the always force-loaded
// libDaguPowerReset.a by scripts/dagu/dagu-power-platform.py). The console only needs two plain C
// exports rather than a whole command family, so they are weak-imported here instead of dragging a
// handler into the RTC module: on a build without that object `rtc.status` simply says so, and every
// other command this console owns is untouched. dagu_rtc_snapshot() is read-only by design (observer
// reads of PPID 0x060 plus the kernel's own counters), so it can be typed at any time.
extern "C" VOID dagu_rtc_snapshot(CHAR8 *out, UINTN cap) __attribute__((weak_import));
extern "C" INT32 dagu_rtc_set_wall(UINT64 unix_secs) __attribute__((weak_import));

// Arguments of the destructive usb.* commands: an optional millisecond count and the `confirm`
// token, in either order. A missing confirm token means the command does nothing at all — the
// point of the token is that dropping the console must be typed twice.
struct DaguUsbConfirmArgs {
    bool confirm;
    bool haveMs;
    UINT32 ms;
    bool syntaxOk;
};

static DaguUsbConfirmArgs daguUsbParseConfirmArgs(const CHAR8 *p)
{
    DaguUsbConfirmArgs a = {false, false, 0u, true};
    for (;;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (daguStrStarts(p, "confirm")) {
            a.confirm = true;
            p += 7;
            continue;
        }
        if (*p >= '0' && *p <= '9' && !a.haveMs) {
            bool ok = false;
            a.ms = daguParseUint(p, &ok);
            a.haveMs = ok;
            if (!ok) {
                a.syntaxOk = false;
                break;
            }
            continue;
        }
        a.syntaxOk = false;
        break;
    }
    return a;
}
// `usb.desc`: what the host actually reads, decoded from the very tables the GET_DESCRIPTOR path
// serves rather than from a second hand-written copy of them. It reads no controller register, so it
// keeps working after `usb.teardown` -- which is exactly when an operator wants to know what the host
// enumerated.
//
// Endpoint address -> DWC3 physical endpoint. Spelled out here because the descriptor tables only
// carry addresses, while every DEPCMD and DALEPENA bit is keyed by the physical endpoint number.
static UINT32 daguUsbEpDepNum(UINT32 epAddr)
{
    switch (epAddr) {
    case 0x01u: return 2u;   // EP1 OUT, console commands (dep2, FIFO 0)
    case 0x81u: return 3u;   // EP1 IN, everything the console sends (dep3, FIFO 1)
    case 0x82u: return 5u;   // EP2 IN, CDC notify (dep5, FIFO 2)
    case 0x03u: return 6u;   // EP3 OUT, vendor interface bulk OUT (dep6, FIFO 3)
    case 0x83u: return 7u;   // EP4 IN, vendor interface bulk IN (dep7, FIFO 4)
    default: return 0xFFFFFFFFu;
    }
}

static VOID daguUsbDescCommand(DaguSession &s)
{
    CHAR8 buf[256];
    const bool appleId = (gDaguUsbIdMode == DAGU_USB_ID_APPLE);
    const UINT8 *dev = appleId ? daguUsbDeviceDescApple : daguUsbDeviceDesc;
    // 98 bytes is the larger of the two tables, so one buffer serves both identities.
    UINT8 cfg[DAGU_USB_APPLE_CFG_LEN] = {};
    const UINT32 cfgLen = appleId ? daguUsbBuildAppleConfigDesc(cfg, s.hw.bulkMps)
                                  : daguUsbBuildConfigDesc(cfg, s.hw.bulkMps);
    snprintf(buf, sizeof(buf),
             "[usb] DESC: id=%s vid=0x%04x pid=0x%04x bcdUSB=0x%04x "
             "devclass=0x%02x/0x%02x/0x%02x ifs=%u cfglen=%u mps=%u\r\n",
             daguUsbIdName(gDaguUsbIdMode), static_cast<UINT32>(dev[8] | (dev[9] << 8)),
             static_cast<UINT32>(dev[10] | (dev[11] << 8)),
             static_cast<UINT32>(dev[2] | (dev[3] << 8)), dev[4], dev[5], dev[6], cfg[4], cfgLen,
             s.hw.bulkMps);
    s.reply.writeStr(buf);
    // Walk the descriptor chain the way a host does -- step by bLength, trust bDescriptorType -- so a
    // malformed table shows up as a truncated dump instead of a wrong line.
    for (UINT32 off = 0; off + 1u < cfgLen;) {
        const UINT32 bl = cfg[off];
        const UINT32 bt = cfg[off + 1u];
        if (bl < 2u || off + bl > cfgLen) break;
        if (bt == 4u && bl >= 9u) {
            snprintf(buf, sizeof(buf), "[usb] DESC: if%u class=0x%02x/0x%02x/0x%02x eps=%u\r\n",
                     static_cast<UINT32>(cfg[off + 2u]), cfg[off + 5u], cfg[off + 6u], cfg[off + 7u],
                     static_cast<UINT32>(cfg[off + 4u]));
            s.reply.writeStr(buf);
        } else if (bt == 5u && bl >= 7u) {
            const UINT32 addr = cfg[off + 2u];
            const UINT32 mps = static_cast<UINT32>(cfg[off + 4u] | (cfg[off + 5u] << 8));
            const UINT32 dep = daguUsbEpDepNum(addr);
            if (dep == 0xFFFFFFFFu) {
                snprintf(buf, sizeof(buf), "[usb] DESC: ep=0x%02x attr=0x%02x mps=%u dep=none\r\n",
                         addr, static_cast<UINT32>(cfg[off + 3u]), mps);
            } else {
                snprintf(buf, sizeof(buf), "[usb] DESC: ep=0x%02x attr=0x%02x mps=%u dep=%u\r\n",
                         addr, static_cast<UINT32>(cfg[off + 3u]), mps, dep);
            }
            s.reply.writeStr(buf);
        }
        off += bl;
    }
    const CHAR8 *product = appleId ? kUsbStringsApple[2] : kUsbStrings[2];
    snprintf(buf, sizeof(buf), "[usb] DESC: serial=\"%s\" product=\"%s\"\r\n", kUsbStrings[3],
             product ? product : "");
    s.reply.writeStr(buf);
}

// `usb.vendor`: the vendor pair's state. `ep6`/`ep7` are read back from DALEPENA rather than from the
// driver's own flags, so a line that says "enabled" means the controller agrees it is enabled. The
// register is only read while the controller is ours, exactly like `usb` status does it.
//
// `usb.vendor raw` dumps the last packet each direction actually carried, and `usb.vendor ver <n>`
// answers usbmux's version negotiation by echoing its 20-byte frame back with version n. That reply
// is the whole experiment: if the host moves on to a TCP frame after it, this side's reading of the
// protocol is right. Nothing here parses anything -- these are wire probes, not a state machine.
static VOID daguUsbVendorCommand(DaguSession &s, const CHAR8 *args)
{
    CHAR8 buf[320];
    const bool live = !s.hw.stopped && s.hw.core != nullptr;
    const UINT32 dalepena = live ? s.hw.rd(DWC3_DALEPENA) : 0u;
    while (*args == ' ' || *args == '\t') ++args;
    if (!*args) {
        snprintf(buf, sizeof(buf),
                 "[usb] VENDOR: if2 configured=%u ep6=%s ep7=%s rx_packets=%u rx_bytes=%u "
                 "tx_packets=%u tx_bytes=%u zlp=%u echo=%u last_rx_len=%u last_tx_len=%u "
                 "muxauto=%u pkts=%u loglevel_pkts=%u\r\n",
                 gVendorConfigured,
                 (dalepena & DWC3_DALEPENA_EP(DAGU_USB_DEP_VENDOR_OUT)) ? "enabled" : "disabled",
                 (dalepena & DWC3_DALEPENA_EP(DAGU_USB_DEP_VENDOR_IN)) ? "enabled" : "disabled",
                 gVendorRxPackets, gVendorRxBytes, gVendorTxPackets, gVendorTxBytes,
                 gVendorZlpCount, gVendorEcho, gVendorLastRx.len, gVendorLastTx.len, gVendorMuxAuto,
                 gVendorRxPackets, gVendorLogLevelPkts);
        s.reply.writeStr(buf);
        return;
    }
    if (daguStrEq(args, "raw")) {
        // Both directions always print, even when nothing has arrived yet, so the operator sees
        // len=0 rather than an absent line and cannot mistake silence for a missing feature.
        CHAR8 rxHex[3u * DAGU_USB_VENDOR_SNAP_BYTES + 1u];
        CHAR8 txHex[3u * DAGU_USB_VENDOR_SNAP_BYTES + 1u];
        daguVendorHex(rxHex, gVendorLastRx);
        daguVendorHex(txHex, gVendorLastTx);
        snprintf(buf, sizeof(buf), "[usb] VENDOR: last_rx len=%u hex=<%s>\r\n", gVendorLastRx.len,
                 rxHex);
        s.reply.writeStr(buf);
        snprintf(buf, sizeof(buf), "[usb] VENDOR: last_tx len=%u hex=<%s>\r\n", gVendorLastTx.len,
                 txHex);
        s.reply.writeStr(buf);
        return;
    }
    if (daguStrEq(args, "log")) {
        // Oldest first. The ring is a plain array with a moveable head, so the walk starts at
        // (head + items - count) % items and wraps at most once. `len` is the real transfer length
        // and the hex is clipped at 16 bytes, so the one thing this print never hides is how big
        // the packet was.
        if (gVendorLogCount == 0u) {
            s.reply.writeStr("[usb] VENDOR: log empty (no dep6 completion since boot)\r\n");
            return;
        }
        CHAR8 hex[3u * DAGU_USB_VENDOR_LOG_BYTES + 1u + 4u];
        UINT32 at = (gVendorLogHead + DAGU_USB_VENDOR_LOG_ITEMS - gVendorLogCount) %
                    DAGU_USB_VENDOR_LOG_ITEMS;
        for (UINT32 i = 0; i < gVendorLogCount; ++i) {
            const DaguVendorPkt &e = gVendorLog[at];
            daguVendorLogHex(hex, e);
            snprintf(buf, sizeof(buf), "[usb] VENDOR: pkt#%u len=%u hex=<%s>\r\n", e.seq, e.len,
                     hex);
            s.reply.writeStr(buf);
            at = (at + 1u) % DAGU_USB_VENDOR_LOG_ITEMS;
        }
        return;
    }
    if (daguStrEq(args, "ver") || daguStrStarts(args, "ver ")) {
        UINT32 ver = 2u;
        const CHAR8 *q = args + 3;
        while (*q == ' ' || *q == '\t') ++q;
        if (*q) {
            bool ok = false;
            const UINT32 parsed = daguParseUint(q, &ok);
            while (*q == ' ' || *q == '\t') ++q;
            if (!ok || *q != '\0' || parsed < 1u || parsed > 5u) {
                s.reply.writeStr("[usb] usb.vendor ver: usage: usb.vendor ver <1..5> (default 2)\r\n");
                return;
            }
            ver = parsed;
        }
        // Protocol 0's frame: proto=0, length=20, version, device-undefined=0, then one more
        // reserved word -- five big-endian words, exactly 20 bytes.
        UINT8 frame[DAGU_USB_VENDOR_PKT_BYTES];
        daguBe32PutLocal(frame + 0, 0u);
        daguBe32PutLocal(frame + 4, DAGU_USB_VENDOR_PKT_BYTES);
        daguBe32PutLocal(frame + 8, ver);
        daguBe32PutLocal(frame + 12, 0u);
        daguBe32PutLocal(frame + 16, 0u);
        if (daguStartVendorIn(s.hw, frame, sizeof(frame))) {
            snprintf(buf, sizeof(buf), "[usb] VENDOR: ver=%u sent %u bytes on ep7\r\n", ver,
                     static_cast<UINT32>(sizeof(frame)));
        } else {
            // The three reasons a send is refused: interface 2 not configured, dep7 still holding
            // the previous transfer, or the controller is not ours after a teardown.
            snprintf(buf, sizeof(buf),
                     "[usb] VENDOR: ver=%u not sent (configured=%u busy=%u stopped=%u)\r\n", ver,
                     gVendorConfigured, gVendorInBusy ? 1u : 0u, s.hw.stopped ? 1u : 0u);
        }
        s.reply.writeStr(buf);
        return;
    }
    if (daguStrEq(args, "send") || daguStrStarts(args, "send ")) {
        UINT8 payload[DAGU_USB_VENDOR_SNAP_BYTES];
        UINT32 n = 0;
        if (!daguVendorParseHex(args + 4, payload, sizeof(payload), &n) || n == 0u) {
            s.reply.writeStr("[usb] usb.vendor send: usage: usb.vendor send <hex bytes> (max 64)\r\n");
            return;
        }
        if (daguStartVendorIn(s.hw, payload, n)) {
            snprintf(buf, sizeof(buf), "[usb] VENDOR: sent %u bytes on ep7\r\n", n);
        } else {
            snprintf(buf, sizeof(buf),
                     "[usb] VENDOR: %u bytes not sent (configured=%u busy=%u stopped=%u)\r\n", n,
                     gVendorConfigured, gVendorInBusy ? 1u : 0u, s.hw.stopped ? 1u : 0u);
        }
        s.reply.writeStr(buf);
        return;
    }
    s.reply.writeStr("[usb] usb.vendor: usage: usb.vendor / usb.vendor raw / usb.vendor log / "
                     "usb.vendor ver <1..5> / usb.vendor send <hex>\r\n");
}

// `usb.mux`: the usbmux session table and the counters that say whether the TCP path is working.
// One summary line plus one line per live slot; a free slot prints nothing, because four "free"
// lines would bury the interesting one. `auto` is usb.muxauto (is a proto=0 frame answered?), the
// session pair is used/total, and the connect counters are split so no single number has to be
// read three ways: conn_try = socket+connect attempts, conn_ok = connections that completed,
// conn_refused = attempts refused (61), conn_pending = sessions waiting for a connect(2) to finish,
// conn_timeout = sessions released when the 10 s budget ran out. conn_retries counts every attempt
// after the first of a session, last_connect_rc is the last sock_connect() value, and
// last_isconnected_rc is retired in v29 (always 0): a blocking connect reports completion through
// its own return value, so nothing in the mux path calls sock_isconnected() any more.
static VOID daguUsbMuxCommand(DaguSession &s)
{
    CHAR8 buf[448];
    UINT32 used = 0u;
    /* v29: a blocking connect succeeds or fails inside the attempt, so no session can be waiting
     * for one to finish and this is structurally 0. It stays in the line because the v28 counter set
     * (and anyone's log parser) should not change shape for a fix that only removes a wait. */
    const UINT32 pending = 0u;

    for (UINT32 i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        if (gMuxTable.used[i] != 0u) {
            ++used;
            /* used only: conn_pending is structurally 0 now (see its declaration) */
        }
    }
    snprintf(buf, sizeof(buf),
             "[usb] MUX: auto=%u sessions=%u/%u conn_try=%u conn_ok=%u conn_fail=%u "
             "conn_refused=%u conn_pending=%u conn_timeout=%u tx_frames=%u rx_frames=%u "
             "last_rc=%d\r\n",
             gVendorMuxAuto, used, DAGU_MUX_MAX_SESSIONS, gMuxConnTry, gMuxConnOk, gMuxConnFail,
             gMuxConnRefused, pending, gMuxConnTimeouts, gMuxTxFrames, gMuxRxFrames, gMuxLastRc);
    s.reply.writeStr(buf);
    // Everything that is only interesting when the link is not simply working: refusals, timeouts,
    // malformed frames and the frames the dep7 queue could not take. All zero on a healthy run, and
    snprintf(buf, sizeof(buf),
             "[usb] MUX: rst=%u table_full=%u timeouts=%u idle_outs=%u bad=%u tx_dropped=%u "
             "acks_sent=%u data_frames=%u orphan_data=%u rx_seq=%u tx_seq=%u "
             "loglevel=%u trace=%u loglevel_pkts=%u conn_retries=%u last_connect_rc=%d "
             "last_isconnected_rc=%d fin_in=%u half_closed=%u local_eof=%u local_err=%u "
             "drain_to=%u local_wr_err=%u drained_bytes=%u host_fin=%u host_rst=%u "
             "host_ackonly=%u host_data=%u tx_payload=%u mux_txseq_next=%u "
             "mux_rxseq_expect=%u\r\n",
             gMuxRstReplies, gMuxTableFull, gMuxTimeouts, gMuxIdleOuts, gMuxBadSegs, gMuxTxDropped,
             gMuxAcksSent, gMuxDataFrames, gMuxOrphanData, gMuxRxSeq, gMuxTxSeq, gMuxLogLevel,
             gMuxTrace, gVendorLogLevelPkts, gMuxConnRetries, gMuxLastConnectRc,
             gMuxLastIsconnRc, gMuxFinIn, gMuxHalfClosed, gMuxLocalEof, gMuxLocalErr, gMuxDrainTo,
             gMuxLocalWrErr, gMuxDrainedBytes, gMuxHostFin, gMuxHostRst, gMuxHostAckonly,
             gMuxHostData, gMuxTxPayloadBytes,
             /* mux_txseq_next: the tx_seq the next built frame will carry (the builder uses
              * post-increment, so this is exactly the value that comes next).
              * mux_rxseq_expect: the host tx_seq we would expect next if the host increments by one
              * per frame -- the last value it sent plus one, 0 when nothing has arrived yet
              * (gMuxRxSeq is 0xFFFF then). Informational: nothing here validates it. */
             static_cast<UINT32>(gMuxTxSeq),
             static_cast<UINT32>((gMuxRxSeq == 0xFFFFu) ? 0u : (gMuxRxSeq + 1u)));
    s.reply.writeStr(buf);

    for (UINT32 i = 0; i < DAGU_MUX_MAX_SESSIONS; ++i) {
        const DaguMuxSession &m = gMuxTable.sessions[i];
        if (gMuxTable.used[i] == 0u) continue;
        snprintf(buf, sizeof(buf),
                 "[usb] MUX: s%u state=%s host_port=0x%04x dst_port=%u sock=%u ready=%u "
                 "tries=%u rx=%u tx=%u",
                 i, daguMuxStateName(m.state), m.hostPort, m.localPort,
                 gMuxSlot[i].sock != nullptr ? 1u : 0u, m.localReady ? 1u : 0u,
                 gMuxSlot[i].connectTries,
                 gMuxSlot[i].rxBytes, gMuxSlot[i].txBytes);
        s.reply.writeStr(buf);
        if (gMuxSlot[i].dropBytes != 0u || gMuxSlot[i].pendLen != gMuxSlot[i].pendOff) {
            snprintf(buf, sizeof(buf), " drop=%u pend=%u", gMuxSlot[i].dropBytes,
                     gMuxSlot[i].pendLen - gMuxSlot[i].pendOff);
            s.reply.writeStr(buf);
        }
        s.reply.writeStr("\r\n");
    }
}

// `usb.mux conn`: one connect over the *real* mux path -- daguMuxBlockingConnect, i.e. the same
// socket arguments, the same 127.0.0.1 sockaddr and the same port 62078 a live session's first
// connect(2) uses -- on its own socket, closed before the line is written. This is the companion to
// `usb.probe`, not a duplicate of it: probe is a hand-rolled blocking prototype that always worked,
// while this one runs the integrated path that v28 left stuck in EINPROGRESS. Two commands, one
// conclusion: if probe says rc=0 and this says rc=0, the mux connect path is sound and the session
// state, not the connect, is what to look at next.
//
// rcstr keeps the connect-counter vocabulary: ok (0), refused (61), pending (36/37, only possible on
// a non-blocking socket and therefore not expected here), other (any errno, printed as-is). sock=1
// means the socket existed; elapsed_us is the wall time of the whole socket+connect+FIONBIO
// sequence, so a loopback handshake reads in the tens of microseconds and a blocking-connect hazard
// would show up as milliseconds, not as a hang.
// Nothing here touches gMuxSlot[], gMuxConnTry or any session: the counters stay a record of what
// the host's sessions did, not of what an operator typed.
static VOID daguUsbMuxConnCommand(DaguSession &s)
{
    DaguMuxSockaddrIn sin;
    daguSocketRef so = nullptr;
    CHAR8 buf[256];
    const CHAR8 *rcstr;
    UINT64 startNs = 0u;
    UINT64 endNs = 0u;
    UINT32 elapsedUs;
    INT32 rc;

    /* Built here only so the line can print the exact bytes handed to the stack: the helper builds
     * its own copy through daguMuxLoopbackAddr, exactly as a session's does. */
    daguMuxLoopbackAddr(sin, DAGU_MUX_CONN_PORT);
    absolutetime_to_nanoseconds(mach_absolute_time(), &startNs);
    rc = daguMuxBlockingConnect(DAGU_MUX_CONN_PORT, &so);
    absolutetime_to_nanoseconds(mach_absolute_time(), &endNs);
    elapsedUs = (endNs > startNs) ? static_cast<UINT32>((endNs - startNs) / 1000ULL) : 0u;
    if (rc == 0) {
        rcstr = "ok";
    } else if (rc == DAGU_MUX_ECONNREFUSED) {
        rcstr = "refused";
    } else if (rc == DAGU_MUX_EINPROGRESS || rc == DAGU_MUX_EALREADY) {
        rcstr = "pending";
    } else {
        rcstr = "other";
    }
    snprintf(buf, sizeof(buf),
             "[usb] MUXCONN: rc=%d errno=%d rcstr=%s sock=%u elapsed_us=%u sockaddr=<%02x %02x "
             "%02x %02x %02x %02x %02x %02x>\r\n",
             rc, rc, rcstr, so != nullptr ? 1u : 0u, elapsedUs, sin.len, sin.family, sin.port[0],
             sin.port[1], sin.addr[0], sin.addr[1], sin.addr[2], sin.addr[3]);
    if (so != nullptr) sock_close(so); /* the diagnostic owns this socket; a session never sees it */
    s.reply.writeStr(buf);
}

// `usb.mux rxtest`: one loopback client to 127.0.0.1:62078 (blocking connect, then FIONBIO --
// exactly daguMuxBlockingConnect, the same path `usb.mux conn` proves and a live session uses),
// one sock_receive() through the same hand-written prototype the mux poll loop uses, then close.
//
// The point is the isolation: no session table, no state machine, no sequence numbers. If the
// receive KPI writes a value into the buffer that is not payload -- or reports a length that cannot
// be believed -- that is visible here even while the mux path is stuck, and conversely a clean
// rc=0/got=N/head=<plist bytes> here with a silent mux path would move the suspicion off the socket
// call and onto how the payload is folded into frames.
//
// EWOULDBLOCK (35) is a perfectly good answer: lockdownd may simply have nothing to say until asked.
// Three attempts 50 ms apart, stopping at the first byte, and the line printed is the attempt that
// decided it (or the last one, when all three came back empty). IOSleep here is fine in a way it
// never is in the poll loop: this runs once, from a console command, on the poll thread between
// event batches.
#define DAGU_MUX_RXTEST_TRIES 3u   /* attempts before giving up on an empty socket */
#define DAGU_MUX_RXTEST_GAP_MS 50u /* ... this far apart */
static VOID daguUsbMuxRxTestCommand(DaguSession &s)
{
    DaguMuxIovec iov;
    DaguMuxMsghdr msg;
    daguSocketRef so = nullptr;
    UINT8 buf[DAGU_MUX_LOCAL_CHUNK];
    CHAR8 head[3u * DAGU_MUX_RX_HEAD_BYTES + 1u];
    CHAR8 line[224];
    INT32 rc;

    rc = daguMuxBlockingConnect(DAGU_MUX_CONN_PORT, &so);
    snprintf(line, sizeof(line), "[usb] RXTEST: connect rc=%d\r\n", rc);
    s.reply.writeStr(line);
    if (rc != 0 || so == nullptr) {
        /* No socket means there is nothing to observe; say so instead of printing a recv line whose
         * rc would be a value this command never obtained. */
        snprintf(line, sizeof(line), "[usb] RXTEST: recv skipped (no socket)\r\n");
        s.reply.writeStr(line);
        return;
    }

    iov.base = buf;
    iov.len = sizeof(buf);
    memset(&msg, 0, sizeof(msg));
    msg.iov = &iov;
    msg.iovLen = 1;

    UINTN got = 0u;
    for (UINT32 tryNo = 0u; tryNo < DAGU_MUX_RXTEST_TRIES; ++tryNo) {
        got = 0u;
        /* Same sentinel as the session path: 0xAA left over means the kernel wrote nothing, so a
         * head full of AA is evidence about absence, not a stale read being mistaken for data. */
        memset(buf, DAGU_MUX_RX_SENTINEL, sizeof(buf));
        rc = sock_receive(so, &msg, 0, &got);
        if (rc == 0 && got != 0u) break; /* first byte wins; a later attempt would only overwrite it */
        if (tryNo + 1u < DAGU_MUX_RXTEST_TRIES) IOSleep(DAGU_MUX_RXTEST_GAP_MS);
    }

    {
        const UINT32 kept =
            (got < DAGU_MUX_RX_HEAD_BYTES) ? static_cast<UINT32>(got) : DAGU_MUX_RX_HEAD_BYTES;
        const UINT64 word = daguMuxBufWord(buf);
        daguVendorHexBytes(head, buf, kept);
        snprintf(line, sizeof(line),
                 "[usb] RXTEST: recv rc=%d got=%u head=<%s> as_u64=0x%016llx "
                 "looks_like_kernel_ptr=%u\r\n",
                 rc, static_cast<UINT32>(got), head,
                 static_cast<unsigned long long>(word), daguMuxLooksLikeKernelPtr(word));
        s.reply.writeStr(line);
    }
    sock_close(so); /* the diagnostic owns this socket; no session and no slot ever sees it */
}

// `usb.probe` / `usb.procs`: read-only diagnostics for the M3 local-lockdown bring-up.
//
// The mux link is up (the host's frames arrive and are answered); what fails is the device-side
// connect to the *local* service the host's payload is relayed to (last_rc=61, ECONNREFUSED on
// 127.0.0.1:62078). These two commands answer the two halves of that question without touching a
// live session: `usb.probe` asks whether anything is listening and whether the sockaddr bytes this
// driver hands the kernel are the ones a BSD stack expects; `usb.procs` asks whether the process
// that would be listening (lockdownd, under launchd) exists at all.
//
// Both are console commands, executed on the USB poll thread between event batches. The probe is
// bounded by three immediate loopback connects (500 ms wait each only if a connect reports
// EINPROGRESS), and `usb.procs` walks pids 1..2048 twice; a few hundred milliseconds worst case is
// acceptable here precisely because nothing calls them automatically. Every probe attempt owns its
// own socket and closes it before the next attempt starts, so the mux slots and their sockets are
// never referenced.
//
// A note on the two numbers each line prints: XNU's socket KPI has no "-1 and set errno" convention
// -- bsd/kern/kpi_socket.c's sock_connect() returns the errno value itself (which is why
// `usb.mux`'s last_rc reads 61 for ECONNREFUSED). `rc` is that return value and `errno` is the same
// errno_t spelled out, so the line reads unambiguously whether or not the reader assumes the
// userland convention.
#define DAGU_PROBE_AF_UNIX 1
#define DAGU_PROBE_AF_INET 2
#define DAGU_PROBE_WAIT_MS 500u      /* EINPROGRESS: how long to wait for the handshake */
#define DAGU_PROBE_WAIT_STEP_MS 10u  /* ... in these steps, through sock_isconnected */
#define DAGU_PROBE_PIDS 2048         /* `usb.procs` pid range, as specified for this diagnostic */
#define DAGU_PROBE_LINES 64u         /* maximum pid lines printed, filtered or not */
#define DAGU_PROBE_NAME 32           /* p_comm is MAXCOMLEN+1 = 17; 32 leaves margin */

// The one path a kernel-side lockdown client would use if the host's usbmuxd exposed a unix socket
// instead of (or beside) the TCP one. Same path the simulator's lockdownd uses.
static const CHAR8 kProbeUnixPath[] = "/var/run/lockdown.sock";

// Byte for byte `struct sockaddr_un` (bsd/sys/un.h): sun_len, sun_family, sun_path[104]. Kept as
// bytes for the same reason DaguMuxSockaddrIn is: no field of it may be rebuilt by the compiler
// with a different layout or alignment. Note sun_len is *not* sizeof(this): XNU's unp_connect()
// derives the path length from it (see daguProbeUnixLine), so it carries family + path + NUL.
struct DaguProbeSockaddrUn {
    UINT8 len;
    UINT8 family;
    CHAR8 path[104];
};

// One socket, one connect, one close; returns the connect result and hands back the same errno
// value in *soErrno (see the note above -- the KPI has no separate errno cell). The socket is
// always closed here, on every path, so nothing leaks when a probe fails.
static INT32 daguProbeConnect(INT32 domain, const VOID *sa, INT32 *soErrno)
{
    daguSocketRef so = nullptr;
    INT32 rc;

    *soErrno = 0;
    rc = sock_socket(domain, DAGU_MUX_SOCK_STREAM, 0, nullptr, nullptr, &so);
    if (rc != 0 || so == nullptr) {
        *soErrno = (rc != 0) ? rc : DAGU_MUX_ENOTCONN;
        return *soErrno;
    }
    rc = sock_connect(so, sa, 0);
    if (rc == DAGU_MUX_EINPROGRESS || rc == DAGU_MUX_EALREADY) {
        /* Never expected for a loopback connect on a blocking socket (the KPI only reports
         * EINPROGRESS when SS_NBIO was already set or MSG_DONTWAIT was passed, and neither happens
         * here), but a probe must not report "no listener" when it merely did not wait. */
        for (UINT32 waited = 0u; waited < DAGU_PROBE_WAIT_MS; waited += DAGU_PROBE_WAIT_STEP_MS) {
            if (sock_isconnected(so) != 0) {
                rc = 0;
                break;
            }
            IOSleep(DAGU_PROBE_WAIT_STEP_MS);
        }
    }
    if (rc == DAGU_MUX_EISCONN) rc = 0; /* loopback can complete inside soconnectlock */
    sock_close(so);
    *soErrno = rc;
    return rc;
}

// One TCP probe line. `showAddr` prints the first eight bytes of the sockaddr as they sit in memory
// -- sin_len, sin_family, sin_port[2], sin_addr[4] -- which is the whole point of the command: 62078
// is 0xF27E, so a correct network-order port reads f2 7e at offsets 2..3, and a host-order mistake
// reads 7e f2 there. This is the same DaguMuxSockaddrIn the mux path builds, so the bytes printed
// are the bytes a live session would send. BSD puts sin_len before sin_family, which is why the
// window starts with 10 (16): there is no Linux-style two-byte sa_family, so the family appears once
// (02) and the last four bytes are the address, not a pad byte plus family.
static VOID daguProbeTcpLine(DaguUsbReplyRing &reply, UINT16 port, bool showAddr, const CHAR8 *tail)
{
    DaguMuxSockaddrIn sin;
    INT32 soErrno = 0;
    INT32 rc;
    CHAR8 buf[224];

    daguMuxLoopbackAddr(sin, port);
    rc = daguProbeConnect(DAGU_PROBE_AF_INET, &sin, &soErrno);
    if (showAddr) {
        snprintf(buf, sizeof(buf),
                 "[usb] PROBE: tcp 127.0.0.1:%u rc=%d errno=%d sockaddr=<%02x %02x %02x %02x "
                 "%02x %02x %02x %02x>%s\r\n",
                 static_cast<UINT32>(port), rc, soErrno, sin.len, sin.family, sin.port[0],
                 sin.port[1], sin.addr[0], sin.addr[1], sin.addr[2], sin.addr[3], tail);
    } else {
        snprintf(buf, sizeof(buf), "[usb] PROBE: tcp 127.0.0.1:%u rc=%d errno=%d%s\r\n",
                 static_cast<UINT32>(port), rc, soErrno, tail);
    }
    reply.writeStr(buf);
}

// The AF_UNIX half. This is the path that would prove the TCP 62078 refusal is a mux/TCP issue and
// not "nothing is listening at all": a kernel lockdown client can talk to a vnode socket without a
// port. The attempt is independent of the TCP ones and closes its own socket.
static VOID daguProbeUnixLine(DaguUsbReplyRing &reply)
{
    DaguProbeSockaddrUn sun;
    INT32 soErrno = 0;
    INT32 rc;
    CHAR8 buf[160];
    UINT32 n = 0u;

    while (kProbeUnixPath[n] != '\0' && (n + 1u) < sizeof(sun.path)) ++n;

    memset(&sun, 0, sizeof(sun));
    sun.family = static_cast<UINT8>(DAGU_PROBE_AF_UNIX);
    for (UINT32 i = 0u; i <= n; ++i) sun.path[i] = kProbeUnixPath[i];
    /* XNU's unp_connect() computes len = sa_len - offsetof(sun_path) and namei()s exactly len bytes,
     * so sun_len must be family(2) + path + NUL. sizeof(this struct) would point namei() at the
     * 103 zero bytes that follow the path, and the lookup would fail for the wrong reason. */
    sun.len = static_cast<UINT8>(2u + n + 1u);

    rc = daguProbeConnect(DAGU_PROBE_AF_UNIX, &sun, &soErrno);
    snprintf(buf, sizeof(buf), "[usb] PROBE: unix %s rc=%d errno=%d\r\n", kProbeUnixPath, rc,
             soErrno);
    reply.writeStr(buf);
}

// `usb.probe`: three attempts, one line each, no arguments, no session state touched.
//
//   62078  the port the host's usbmuxd relays lockdownd to (0xF27E in network order);
// * 32530 is 0x7EF2, the byte-swapped 62078: if this one connects while 62078 is refused, the
//   sockaddr bytes this driver builds are being swapped somewhere between the struct and the
//   stack (an endian bug), not refused by a missing listener. (The original task note said 32517;
//   0x7EF2 is 32530 -- 32517 would be 0x7F05 and would prove nothing, so the byte-swapped port is
//   what is tried and printed here.)
//   unix   the vnode-socket path, which bypasses TCP's port space entirely.
static VOID daguUsbProbeCommand(DaguSession &s)
{
    daguProbeTcpLine(s.reply, 62078u, true, "");
    daguProbeTcpLine(s.reply, 0x7EF2u, false,
                     "   (0x7EF2 = byte-swapped 62078, detects endian bugs)");
    daguProbeUnixLine(s.reply);
}

// =============================================================================================
// [measure] `usb.tcpstat` / `usb.accepttest`: the one reading that separates H1 from H2.
//
// The observation to explain: this kernel client connects to 127.0.0.1:62078, sock_connect()
// returns 0, sock_send() of 288 bytes succeeds, and the peer never answers -- no payload, no FIN, no
// RST, sock_receive() forever EWOULDBLOCK (35). Two mutually exclusive explanations:
//
//   H1 the handshake completed and the child is on the listener's completed queue (so_comp), but
//      nobody ever accept(2)s it -- lockdownd came up without the launchd-passed fd
//      (launch_socket_service_check_in() got nothing, it fell back to its own bind, hit EADDRINUSE,
//      printed "Failed to create server socket" and returned), so the listener's kqueue never
//      wakes and our socket can only ever see EWOULDBLOCK;
//   H2 the child never reached so_comp -- the third ACK did not move it out of so_incomp (e.g. an
//      early return inside soisconnected), so the listener is never woken and its queue is empty.
//
// The kernel already counts the queue-side half of that transition, and this tree says exactly
// where (checked, not assumed):
//   * tcps_accepts++ is in tcp_input.c:3459, inside `case TCPS_LISTEN:` -- it counts the child
//     socket sonewconn() creates out of the listener for an incoming SYN, i.e. the child entering
//     the *incomplete* queue, before our SYN-ACK is even answered;
//   * tcps_connects++ is in tcp_input.c:4425, in `case TCPS_SYN_RECEIVED:` -- the child processing
//     the third ACK (the client's own SYN-ACK receipt is the other site, tcp_input.c:3559, so one
//     loopback connect shows up there twice);
//   * the so_incomp -> so_comp move itself is soisconnected(), uipc_socket2.c:189, and it has no
//     counter of its own. It returns early at :196 when a content filter still owes the initial
//     verdict (content_filter.c:2861, needs so->so_cfil != NULL), which is exactly the "child never
//     reaches so_comp" shape.
// So Δaccepts is the discriminator the brief fixes, and its real meaning in this tree is "one child
// was created for our SYN": Δaccepts == 0 says the listener produced no child at all, Δaccepts >= 1
// says it did. Δconnects (printed on the B line) is the companion reading -- 2 when both ends of a
// loopback connect completed. Both are read here, never written. `usb.accepttest` runs the whole
// decision, `usb.tcpstat` is the baseline an operator takes before and after it.
//
// Both are manual console commands that own their sockets; neither touches gMuxSlot[], gMuxTable,
// gMuxConnTry or any session's socket, and neither changes what the mux path does with a byte.
//
// Reading a counter that another CPU increments can tear in principle; every field here is a
// 32-bit word at a 4-byte offset, so each read is one aligned ldr and the value is a real sample of
// that counter (it may simply be one update behind -- irrelevant for a delta of 0 vs >= 1).
struct DaguTcpStatSnap {
    UINT32 accepts;
    UINT32 connattempt;
    UINT32 connects;
    UINT32 closed;
    UINT32 drops;
    UINT32 conndrops;
    UINT32 listendrop;
    UINT32 rcvtotal;
    UINT32 sndtotal;
    UINT32 rcvbadsum;
};

static VOID daguTcpStatRead(DaguTcpStatSnap &out)
{
    out.accepts = tcpstat.tcps_accepts;
    out.connattempt = tcpstat.tcps_connattempt;
    out.connects = tcpstat.tcps_connects;
    out.closed = tcpstat.tcps_closed;
    out.drops = tcpstat.tcps_drops;
    out.conndrops = tcpstat.tcps_conndrops;
    out.listendrop = tcpstat.tcps_listendrop;
    out.rcvtotal = tcpstat.tcps_rcvtotal;
    out.sndtotal = tcpstat.tcps_sndtotal;
    out.rcvbadsum = tcpstat.tcps_rcvbadsum;
}

// `usb.tcpstat`: the counter line, and nothing else. No socket, no sleep, no state -- re-running it
// twice in a row must print two samples and change nothing (that is what makes it usable as the
// baseline before and after `usb.accepttest`).
//
// The field names are the header's, except one: there is no `tcps_badsum` in this tree, the
// checksum counter is `tcps_rcvbadsum` (tcp_var.h:1076), so that is what the second line prints.
static VOID daguUsbTcpStatCommand(DaguSession &s)
{
    DaguTcpStatSnap st;
    CHAR8 buf[288];

    daguTcpStatRead(st);
    snprintf(buf, sizeof(buf),
             "[usb] TCPSTAT: accepts=%llu listendrop=%llu drops=%llu conndrops=%llu "
             "connattempt=%llu connects=%llu closed=%llu rcvtotal=%llu sndtotal=%llu\r\n",
             static_cast<unsigned long long>(st.accepts),
             static_cast<unsigned long long>(st.listendrop),
             static_cast<unsigned long long>(st.drops),
             static_cast<unsigned long long>(st.conndrops),
             static_cast<unsigned long long>(st.connattempt),
             static_cast<unsigned long long>(st.connects),
             static_cast<unsigned long long>(st.closed),
             static_cast<unsigned long long>(st.rcvtotal),
             static_cast<unsigned long long>(st.sndtotal));
    s.reply.writeStr(buf);
    snprintf(buf, sizeof(buf), "[usb] TCPSTAT: rcvbadsum=%llu\r\n",
             static_cast<unsigned long long>(st.rcvbadsum));
    s.reply.writeStr(buf);
}

// -- `usb.accepttest`: one connect over the real mux path, then the same conversation over the unix
// socket lockdownd would publish, then a verdict. The steps and the verdict rule are fixed by the
// measurement brief; nothing here is heuristic.

#define DAGU_ACCEPT_TCP_PORT DAGU_MUX_CONN_PORT /* 62078: what usbmuxd relays lockdownd to */
#define DAGU_ACCEPT_RECV_POLL_MS 50u            /* unix reply poll granularity */
#define DAGU_ACCEPT_RECV_BUDGET_MS 1500u        /* ... and its whole budget, per the brief */
#define DAGU_ACCEPT_HEX_BYTES 16u               /* bytes of a unix reply printed as hex */

// One blocking connect to the unix socket lockdownd would publish (/var/run/lockdown.sock), with
// the socket left OPEN for the caller to write on -- that is the only reason this is not
// daguProbeConnect(), which closes its socket on every path by design.
//
// The sockaddr bytes are built exactly as `usb.probe`'s unix line builds them (bsd/sys/un.h:
// sun_len must be family + path + NUL, because unp_connect() derives the namei() length from it), so
// this command cannot disagree with the probe about what a unix lockdown client looks like. The
// socket goes non-blocking right after a successful connect, so the replay's sock_receive() can be
// polled instead of blocking the console thread.
static INT32 daguAcceptUnixConnect(daguSocketRef *socketOut)
{
    DaguProbeSockaddrUn sun;
    daguSocketRef so = nullptr;
    INT32 rc;
    UINT32 n = 0u;

    *socketOut = nullptr;
    while (kProbeUnixPath[n] != '\0' && (n + 1u) < sizeof(sun.path)) ++n;
    memset(&sun, 0, sizeof(sun));
    sun.family = static_cast<UINT8>(DAGU_PROBE_AF_UNIX);
    for (UINT32 i = 0u; i <= n; ++i) sun.path[i] = kProbeUnixPath[i];
    sun.len = static_cast<UINT8>(2u + n + 1u);

    rc = sock_socket(DAGU_PROBE_AF_UNIX, DAGU_MUX_SOCK_STREAM, 0, nullptr, nullptr, &so);
    if (rc != 0 || so == nullptr) return (rc != 0) ? rc : DAGU_MUX_ENOTCONN;
    rc = sock_connect(so, &sun, 0);
    if (rc == DAGU_MUX_EISCONN) rc = 0; /* a vnode socket can complete inside the call too */
    if (rc != 0) {
        sock_close(so);
        return rc;
    }
    {
        INT32 on = 1;
        const INT32 ioc = sock_ioctl(so, DAGU_MUX_FIONBIO, &on);
        if (ioc != 0) {
            sock_close(so);
            return ioc;
        }
    }
    *socketOut = so;
    return 0;
}

// One non-blocking write on an already-connected socket. This is the same iovec/msghdr shape the
// mux path uses for sock_send(), so a kernel that accepted that call accepts this one byte for byte.
static INT32 daguAcceptWrite(daguSocketRef so, const UINT8 *data, UINTN len, UINTN *sent)
{
    DaguMuxIovec iov;
    DaguMuxMsghdr msg;

    *sent = 0u;
    iov.base = const_cast<UINT8 *>(data);
    iov.len = len;
    memset(&msg, 0, sizeof(msg));
    msg.iov = &iov;
    msg.iovLen = 1;
    return sock_send(so, &msg, 0, sent);
}

// `usb.accepttest`: the fixed experiment, one line per step, one verdict at the end.
//
//   1) tcpstat snapshot A
//   2) one blocking connect to 127.0.0.1:62078 through daguMuxBlockingConnect (the very helper a
//      live mux session uses, so the connect is the one under suspicion, not a copy of it)
//   3) tcpstat snapshot B -> Δaccepts
//   4) close that socket
//   5) blocking connect to the unix socket (daguAcceptUnixConnect), left open
//   6) replay the most recent host payload (gAcceptPayload, filled by the mux send branch) on it,
//      then poll sock_receive() for at most 1.5 s
//   7) verdict:
//        Δaccepts >= 1 and the unix side silent -> accept-queued-no-server  (H1: the child is on
//                    so_comp and nobody accepts it; lockdownd is not serving at all)
//        Δaccepts >= 1 and the unix side replied -> unix-replied (lockdownd serves; only the TCP
//                    channel lacks an accept, so the link can be moved onto unix)
//        Δaccepts == 0                          -> tcp-not-enqueued (H2: the kernel side never put
//                    the child on the completed queue)
//        connect failure or missing data         -> inconclusive
//      ("unix-also-silent" stays in the vocabulary below but is not produced by this rule: the
//      brief assigns that situation to accept-queued-no-server, which is the stronger statement.)
//
// IOSleep is acceptable here for the reason it is acceptable in `usb.mux rxtest`: this runs once,
// from a console command, on the poll thread between event batches, and the 1.5 s window is the
// measurement. Nothing in the mux path ever sleeps because of it.
static VOID daguAccepttestCommand(DaguSession &s)
{
    DaguTcpStatSnap snapA;
    DaguTcpStatSnap snapB;
    daguSocketRef tcpSo = nullptr;
    daguSocketRef unixSo = nullptr;
    const CHAR8 *verdict = "inconclusive";
    const CHAR8 *reason = nullptr;
    CHAR8 line[288];
    CHAR8 head[3u * DAGU_ACCEPT_HEX_BYTES + 1u];
    UINT8 rx[DAGU_ACCEPT_PAYLOAD_BYTES];
    INT32 tcpRc;
    INT32 unixRc = 0;
    UINT32 dAccepts;
    UINTN wrote = 0u;
    UINTN got = 0u;
    INT32 rxRc = 0;
    UINT32 waited = 0u;

    /* 1) baseline before anything is connected. */
    daguTcpStatRead(snapA);
    snprintf(line, sizeof(line),
             "[usb] ACCEPTTEST: A accepts=%u connattempt=%u connects=%u closed=%u drops=%u "
             "conndrops=%u\r\n",
             snapA.accepts, snapA.connattempt, snapA.connects, snapA.closed, snapA.drops,
             snapA.conndrops);
    s.reply.writeStr(line);

    /* 2) exactly one connect over the real mux path. */
    tcpRc = daguMuxBlockingConnect(DAGU_ACCEPT_TCP_PORT, &tcpSo);
    snprintf(line, sizeof(line), "[usb] ACCEPTTEST: connect tcp 127.0.0.1:%u rc=%d sock=%u\r\n",
             static_cast<UINT32>(DAGU_ACCEPT_TCP_PORT), tcpRc, tcpSo != nullptr ? 1u : 0u);
    s.reply.writeStr(line);

    /* 3) what that handshake did to the kernel's own counter. Printed even when the connect failed:
     * a failed connect must show Δaccepts=0 with no connattempt change, and that is evidence too. */
    daguTcpStatRead(snapB);
    dAccepts = snapB.accepts - snapA.accepts;
    snprintf(line, sizeof(line),
             "[usb] ACCEPTTEST: B accepts=%u daccepts=%u dconnattempt=%u dconnects=%u\r\n",
             snapB.accepts, dAccepts, snapB.connattempt - snapA.connattempt,
             snapB.connects - snapA.connects);
    s.reply.writeStr(line);

    /* 4) the diagnostic owns this socket; nothing else ever sees it. */
    if (tcpSo != nullptr) {
        sock_close(tcpSo);
        tcpSo = nullptr;
    }
    s.reply.writeStr("[usb] ACCEPTTEST: tcp socket closed\r\n");

    /* 5) the unix half, which is the same service reached without a port. */
    unixRc = daguAcceptUnixConnect(&unixSo);
    snprintf(line, sizeof(line), "[usb] ACCEPTTEST: connect unix %s rc=%d sock=%u\r\n",
             kProbeUnixPath, unixRc, unixSo != nullptr ? 1u : 0u);
    s.reply.writeStr(line);

    /* 6) replay the last host payload, then listen for an answer with a non-blocking socket. */
    if (gAcceptPayloadLen == 0u) {
        reason = "no host payload captured yet (the mux send path has not carried bytes)";
        s.reply.writeStr("[usb] ACCEPTTEST: replay skipped (no stored host payload)\r\n");
    } else if (unixSo == nullptr) {
        reason = "unix connect produced no socket";
        s.reply.writeStr("[usb] ACCEPTTEST: replay skipped (no unix socket)\r\n");
    } else {
        const INT32 wRc = daguAcceptWrite(unixSo, gAcceptPayload, gAcceptPayloadLen, &wrote);
        snprintf(line, sizeof(line), "[usb] ACCEPTTEST: unix write rc=%d stored=%u wrote=%u\r\n",
                 wRc, gAcceptPayloadLen, static_cast<UINT32>(wrote));
        s.reply.writeStr(line);
        if (wRc != 0 || wrote != static_cast<UINTN>(gAcceptPayloadLen)) {
            reason = "the stored payload could not be written whole";
        } else {
            DaguMuxIovec iov;
            DaguMuxMsghdr msg;

            iov.base = rx;
            iov.len = sizeof(rx);
            memset(&msg, 0, sizeof(msg));
            msg.iov = &iov;
            msg.iovLen = 1;
            for (;;) {
                got = 0u;
                /* Same sentinel as the mux path: 0xAA that survives the call means the kernel wrote
                 * nothing, so a head full of AA is evidence about absence, not stale payload. */
                memset(rx, DAGU_MUX_RX_SENTINEL, sizeof(rx));
                rxRc = sock_receive(unixSo, &msg, 0, &got);
                if (rxRc == 0 && got != 0u) break;
                if (waited >= DAGU_ACCEPT_RECV_BUDGET_MS) break;
                IOSleep(DAGU_ACCEPT_RECV_POLL_MS);
                waited += DAGU_ACCEPT_RECV_POLL_MS;
            }
            {
                const UINT32 kept =
                    (got < DAGU_ACCEPT_HEX_BYTES) ? static_cast<UINT32>(got) : DAGU_ACCEPT_HEX_BYTES;
                daguVendorHexBytes(head, rx, kept);
                snprintf(line, sizeof(line),
                         "[usb] ACCEPTTEST: unix recv rc=%d got=%u waited_ms=%u head=<%s>\r\n",
                         rxRc, static_cast<UINT32>(got), waited, head);
                s.reply.writeStr(line);
            }
        }
    }

    if (unixSo != nullptr) {
        sock_close(unixSo);
        unixSo = nullptr;
    }

    /* 7) the verdict, exactly in the order the brief fixes. */
    if (tcpRc != 0) {
        verdict = "inconclusive";
        if (reason == nullptr) reason = "the TCP connect did not complete";
    } else if (dAccepts == 0u) {
        verdict = "tcp-not-enqueued";
    } else if (unixRc != 0) {
        verdict = "inconclusive";
        reason = "the unix connect did not complete";
    } else if (reason != nullptr) {
        verdict = "inconclusive";
    } else if (got != 0u) {
        verdict = "unix-replied";
    } else {
        verdict = "accept-queued-no-server";
    }

    snprintf(line, sizeof(line), "[usb] ACCEPTTEST: verdict=%s daccepts=%u reason=%s\r\n", verdict,
             dAccepts, (reason != nullptr) ? reason : "none");
    s.reply.writeStr(line);
}

// Case-insensitive ASCII substring test for the `usb.procs` filter. Byte-wise: p_comm is ASCII, and
// a locale-aware comparison in the kernel would be a dependency this diagnostic does not need.
static bool daguProbeNameContains(const CHAR8 *name, const CHAR8 *filter)
{
    if (filter == nullptr || *filter == '\0') return true;
    for (UINT32 i = 0u; name[i] != '\0'; ++i) {
        UINT32 j = 0u;
        while (filter[j] != '\0' && name[i + j] != '\0') {
            CHAR8 a = name[i + j];
            CHAR8 b = filter[j];
            if (a >= 'A' && a <= 'Z') a = static_cast<CHAR8>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<CHAR8>(b + ('a' - 'A'));
            if (a != b) break;
            ++j;
        }
        if (filter[j] == '\0') return true;
    }
    return false;
}

// One full pid walk through the proc_name KPI. A hole costs one pidhash lookup and one bzero;
// `scanned` counts only pids that actually named a live process, so it is the number of processes
// visible to this console, not 2048.
static VOID daguProbeProcScan(const CHAR8 *filter, UINT32 *scanned, UINT32 *matched)
{
    CHAR8 name[DAGU_PROBE_NAME];

    *scanned = 0u;
    *matched = 0u;
    for (INT32 pid = 1; pid <= DAGU_PROBE_PIDS; ++pid) {
        name[0] = '\0';
        proc_name(pid, name, static_cast<INT32>(sizeof(name)));
        name[sizeof(name) - 1] = '\0'; /* proc_name strlcpy()s; belt and braces for the %s below */
        if (name[0] == '\0') continue;
        ++*scanned;
        if (daguProbeNameContains(name, filter)) ++*matched;
    }
}

// `usb.procs [filter]`: is launchd (pid 1) alive, and is lockdownd among its children? The summary
// line comes first, so the pid list is read in one pass by a human without scrolling to the bottom;
// it is therefore computed by a first walk and the window is filled by a second. A process exiting
// between the two walks can make the visible list one line shorter than `shown` -- this is a
// diagnostic snapshot, and re-reading it is cheaper than pinning the proc list.
//
// 64 lines maximum in every case (filtered or not), one `... (truncated)` marker past that. Two
// walks over 2048 pids is the cost of that ordering and is bounded: no allocation, no lock held
// across pids, nothing stored beyond the 32-byte name buffer.
static VOID daguUsbProcsCommand(DaguSession &s, const CHAR8 *args)
{
    CHAR8 name[DAGU_PROBE_NAME];
    CHAR8 buf[128];
    UINT32 scanned = 0u;
    UINT32 matched = 0u;
    UINT32 shown = 0u;
    const CHAR8 *filter = args;

    while (*filter == ' ' || *filter == '\t') ++filter;

    daguProbeProcScan(filter, &scanned, &matched);
    snprintf(buf, sizeof(buf), "[usb] PROCS: scanned=%u shown=%u\r\n", scanned,
             (matched < DAGU_PROBE_LINES) ? matched : DAGU_PROBE_LINES);
    s.reply.writeStr(buf);

    for (INT32 pid = 1; pid <= DAGU_PROBE_PIDS && shown < DAGU_PROBE_LINES; ++pid) {
        DaguProcSummary sum;
        name[0] = '\0';
        proc_name(pid, name, static_cast<INT32>(sizeof(name)));
        name[sizeof(name) - 1] = '\0';
        if (name[0] == '\0') continue;
        if (!daguProbeNameContains(name, filter)) continue;
        /* v32: ppid and pbi_status on the same line. status 5 is SZOMB -- a crashed lockdownd
         * that called _os_crash()+brk stays in allproc and proc_name() keeps naming it, so "the
         * pid is alive" was never evidence until this field said so. A pid that vanished between
         * the name walk and this query prints -1 for the two status fields, never a stale value.
         * v33: thread count and CPU time (user+system, milliseconds). Two samples of cpu_ms are the
         * cheapest "busy-spinning vs blocked" test there is: a monotonically growing value means
         * the process is running somewhere, a frozen one means it is parked in a wait. */
        {
            const INT32 prc = dagu_proc_summary(pid, &sum);
            const UINT64 cpuMs = (prc == 0) ? ((sum.userNs + sum.systemNs) / 1000000ULL) : 0ULL;

            snprintf(buf, sizeof(buf),
                     "[usb] PROCS: pid=%d ppid=%d status=%d thr=%d cpu_ms=%llu name=%s\r\n", pid,
                     (prc == 0) ? static_cast<INT32>(sum.ppid) : -1,
                     (prc == 0) ? static_cast<INT32>(sum.status) : -1,
                     (prc == 0) ? static_cast<INT32>(sum.threadnum) : -1,
                     static_cast<unsigned long long>(cpuMs), name);
        }
        s.reply.writeStr(buf);
        ++shown;
    }
    if (matched > shown) s.reply.writeStr("[usb] PROCS: ... (truncated)\r\n");
}

// `usb.fd <pid>`: the file descriptor table of one process, sockets spelled out. This is the
// companion to `usb.procs`'s status field and the decisive half of the v32 question: if pid 72 is a
// zombie, its fds are already closed and this prints nothing (which is why `usb.procs` is run
// first); if it is alive, an accepted listener shows up as a socket with lport=62078 and
// state/qlen, and the same soi handle seen in pid 1 proves the socket was inherited from launchd
// rather than bound by lockdownd itself.
//
// Read-only: proc_find/proc_rele, the fd lock, the fileproc I/O reference, the vnode reference and
// the socket lock all live in the kernel helper (patches/xnu/dagu-procdiag-export.patch); nothing
// here holds a lock across a copy or writes a kernel object. A vnode fd prints its path, any other
// non-socket fd prints only its file type.
#define DAGU_FD_MAX 64u /* fds listed per command; the kernel helper clamps to the same 64 */
#define DAGU_FD_TYPE_VNODE 1u /* PROX_FDTYPE_VNODE, the only type that has a path worth printing */
#define DAGU_FD_PATH_MAX 1024u /* MAXPATHLEN; the kernel helper NUL-terminates inside it */
static VOID daguUsbFdCommand(DaguSession &s, const CHAR8 *args)
{
    DaguFdEntry fds[DAGU_FD_MAX];
    DaguProcSummary sum;
    CHAR8 buf[DAGU_FD_PATH_MAX + 128u]; /* long enough for a full vnode path on one line */
    INT32 pid = 0;
    INT32 count = 0;
    UINT32 shown = 0u;
    INT32 rc;

    while (*args == ' ' || *args == '\t') ++args;
    {
        bool ok = false;
        const UINT32 parsed = daguParseUint(args, &ok);
        if (!ok || parsed == 0u || parsed > 0x7FFFFFFFu) {
            s.reply.writeStr("[usb] usb.fd: usage: usb.fd <pid>   (e.g. usb.fd 72, usb.fd 1)\r\n");
            return;
        }
        pid = static_cast<INT32>(parsed);
    }

    rc = dagu_proc_summary(pid, &sum);
    snprintf(buf, sizeof(buf),
             "[usb] FD: pid=%d summary_rc=%d ppid=%d status=%d nfiles=%u\r\n", pid, rc,
             (rc == 0) ? static_cast<INT32>(sum.ppid) : -1,
             (rc == 0) ? static_cast<INT32>(sum.status) : -1,
             (rc == 0) ? sum.nfiles : 0u);
    s.reply.writeStr(buf);
    if (rc != 0) {
        /* ESRCH for a pid that no longer exists: the summary line already says so. */
        return;
    }

    rc = dagu_proc_fdlist(pid, fds, static_cast<INT32>(DAGU_FD_MAX), &count);
    snprintf(buf, sizeof(buf), "[usb] FD: pid=%d fdlist_rc=%d count=%d\r\n", pid, rc, count);
    s.reply.writeStr(buf);
    if (rc != 0 || count <= 0) return;

    for (INT32 i = 0; i < count && shown < DAGU_FD_MAX; ++i) {
        DaguFdSocket si;
        const INT32 src = dagu_proc_fd_socket(pid, fds[i].fd, &si);
        if (src == 0) {
            snprintf(buf, sizeof(buf),
                     "[usb] FD: pid=%d fd=%d fam=%d type=%d proto=%d lport=%u fport=%u state=%u "
                     "qlen=%d incqlen=%d soi=0x%llx\r\n",
                     pid, si.fd, si.family, si.type, si.protocol, si.lport, si.fport,
                     static_cast<UINT32>(si.state), si.qlen, si.incqlen,
                     static_cast<unsigned long long>(si.so));
        } else if (fds[i].type == DAGU_FD_TYPE_VNODE) {
            /* v33: what that vnode actually is. A lockdownd stuck before its workers is usually
             * named by the file it was reading (or the directory it was scanning), so the path is
             * the single most informative field here. vrc != 0 (ENOENT for a vnode being
             * recycled) leaves the path empty and says why on the same line. */
            CHAR8 path[DAGU_FD_PATH_MAX];
            const INT32 vrc = dagu_proc_fd_vnode(pid, fds[i].fd, path,
                                                 static_cast<INT32>(sizeof(path)));
            if (vrc == 0) {
                snprintf(buf, sizeof(buf), "[usb] FD: pid=%d fd=%d type=%u path=%s\r\n", pid,
                         fds[i].fd, fds[i].type, path);
            } else {
                snprintf(buf, sizeof(buf), "[usb] FD: pid=%d fd=%d type=%u path= vrc=%d\r\n", pid,
                         fds[i].fd, fds[i].type, vrc);
            }
        } else {
            snprintf(buf, sizeof(buf), "[usb] FD: pid=%d fd=%d type=%u\r\n", pid, fds[i].fd,
                     fds[i].type);
        }
        s.reply.writeStr(buf);
        ++shown;
    }
    if (count > static_cast<INT32>(shown)) s.reply.writeStr("[usb] FD: ... (truncated)\r\n");
}

// `usb.thr <pid>`: one line per thread with its user-visible machine state. This is the reading
// that says *where* a stuck process waits: `mach_msg_trap`, `__psynch_cvwait`, `kevent` and a
// vnode read all sit at different PCs, and the operator resolves the bare address offline against
// the binary (lockdownd's 0x100000000 base) or the dyld shared cache. Read-only: the kernel helper
// (patches/xnu/dagu-procdiag-export.patch, dagu_proc_thread_state) walks Mach KPIs only --
// get_numthreads, fill_taskthreadlist, task_findtid, thread_get_state(ARM_THREAD_STATE64) -- and
// drops every reference it takes; no thread is stopped, poked or resumed for this.
#define DAGU_THR_MAX 16u /* the kernel helper clamps to the same 16 */
// v36: 16 records x 328 B is 5 KiB, which is too much of the console thread's 16 KiB stack; the
// command runs on that thread only, so a static array is the honest place for it.
static DaguThrRec gThrRecs[DAGU_THR_MAX];
static VOID daguUsbThrCommand(DaguSession &s, const CHAR8 *args)
{
    CHAR8 buf[224];
    INT32 pid = 0;
    INT32 count = 0;
    INT32 rc;
    bool wantRaw = false;

    while (*args == ' ' || *args == '\t') ++args;
    {
        bool ok = false;
        const UINT32 parsed = daguParseUint(args, &ok);
        if (!ok || parsed == 0u || parsed > 0x7FFFFFFFu) {
            s.reply.writeStr("[usb] usb.thr: usage: usb.thr <pid> [raw]   (e.g. usb.thr 72 raw)\r\n");
            return;
        }
        pid = static_cast<INT32>(parsed);
    }
    while (*args == ' ' || *args == '\t') ++args;
    if (*args != '\0') {
        if (daguStrEq(args, "raw")) {
            /* v36: also dump the state block the offsets came from, 34 UINT64 words per thread. */
            wantRaw = true;
        } else {
            s.reply.writeStr("[usb] usb.thr: usage: usb.thr <pid> [raw]\r\n");
            return;
        }
    }

    rc = dagu_proc_thread_state(pid, gThrRecs, static_cast<INT32>(DAGU_THR_MAX), &count);
    snprintf(buf, sizeof(buf), "[usb] THR: pid=%d count=%d rc=%d errno=%s\r\n", pid, count, rc,
             (rc == 0) ? "ok" : ((rc == 2) ? "ENOENT" : ((rc == 3) ? "ESRCH" : "errno")));
    s.reply.writeStr(buf);
    if (rc != 0) {
        return;
    }
    for (INT32 i = 0; i < count; ++i) {
        snprintf(buf, sizeof(buf),
                 "[usb] THR: tid=0x%llx pc=0x%016llx lr=0x%016llx sp=0x%016llx cpsr=0x%08x\r\n",
                 static_cast<unsigned long long>(gThrRecs[i].tid),
                 static_cast<unsigned long long>(gThrRecs[i].pc),
                 static_cast<unsigned long long>(gThrRecs[i].lr),
                 static_cast<unsigned long long>(gThrRecs[i].sp),
                 static_cast<UINT32>(gThrRecs[i].cpsr));
        s.reply.writeStr(buf);
        if (!wantRaw) continue;
        /* v36: the raw ARM_THREAD_STATE64 block, 4 words per line (9 lines: 0..33). If rawCount is
         * not 68 the flavor wrote fewer words than the struct, and the tail is the zero fill. */
        snprintf(buf, sizeof(buf), "[usb] THR: raw_count=%u\r\n",
                 static_cast<UINT32>(gThrRecs[i].rawCount));
        s.reply.writeStr(buf);
        for (UINT32 w = 0u; w < 34u; w += 4u) {
            const UINT32 last = (w + 4u <= 34u) ? (w + 3u) : 33u;

            if (last == w + 3u) {
                snprintf(buf, sizeof(buf),
                         "[usb] THR: raw[%02u..%02u]=0x%016llx 0x%016llx 0x%016llx 0x%016llx\r\n",
                         w, last, static_cast<unsigned long long>(gThrRecs[i].raw[w]),
                         static_cast<unsigned long long>(gThrRecs[i].raw[w + 1u]),
                         static_cast<unsigned long long>(gThrRecs[i].raw[w + 2u]),
                         static_cast<unsigned long long>(gThrRecs[i].raw[w + 3u]));
            } else {
                snprintf(buf, sizeof(buf),
                         "[usb] THR: raw[%02u..%02u]=0x%016llx 0x%016llx\r\n", w, last,
                         static_cast<unsigned long long>(gThrRecs[i].raw[w]),
                         static_cast<unsigned long long>(gThrRecs[i].raw[w + 1u]));
            }
            s.reply.writeStr(buf);
        }
    }
}

// `usb.mem <pid> <addr> [len]` / `usb.mach <pid>`: read a slice of a process's own address space,
// and turn the blocked-thread pointer into a MIG id.
//
// v36 closed the loop on the thread state (pc == raw[32], so the saved x0 is trustworthy), which
// makes the next question answerable: on arm64 a thread blocked in `_mach_msg2_trap` has the
// mach_msg_header_t in x0, and that header names the MIG routine (msgh_id) whose reply never came.
// Both commands go through the kernel's read-only reader (patches/xnu/dagu-procdiag-export.patch,
// dagu_read_user): it vm_map_switch()es to the target and copyin()s into our kernel buffer, so there
// is no write path, and an unmapped range comes back as EFAULT instead of a fault.
#define DAGU_MEM_MAX 4096u   /* one read; also the kernel helper's DAGU_MEM_MAX */
#define DAGU_MEM_DEF 256u    /* default slice */
#define DAGU_MEM_ROW 16u     /* bytes per hex row */
#define DAGU_MACH_HDR 24u    /* mach_msg_header_t: bits,size,remote,local,voucher,id = 6 x u32 */

// Static for the same reason gCatBuf is: 4 KiB plus this thread's frames is a lot of a 16 KiB
// kernel stack, and only the console thread runs these commands.
static UINT8 gMemBuf[DAGU_MEM_MAX];

// Parse a number that may be `0x`-prefixed hex or plain decimal, advancing the cursor. Kept local
// because `usb.mem` is the only caller that wants hex: daguParseUint is decimal-only on purpose.
static UINT64 daguParseAddr(const CHAR8 *&p, bool *ok)
{
    UINT64 v = 0u;
    bool hex = false;

    while (*p == ' ' || *p == '\t') ++p;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        hex = true;
        p += 2;
    }
    bool any = false;
    for (;;) {
        const CHAR8 c = *p;
        UINT32 d;

        if (c >= '0' && c <= '9') d = static_cast<UINT32>(c - '0');
        else if (hex && c >= 'a' && c <= 'f') d = static_cast<UINT32>(c - 'a') + 10u;
        else if (hex && c >= 'A' && c <= 'F') d = static_cast<UINT32>(c - 'A') + 10u;
        else break;
        v = v * (hex ? 16u : 10u) + d;
        any = true;
        ++p;
    }
    *ok = any;
    return any ? v : 0u;
}

// 16 bytes per row with the ASCII column, offset relative to the address the operator asked for:
// `[usb] MEM: hex 0010: <16 bytes hex>  <ascii>`.
static VOID daguMemHexRows(DaguSession &s, const UINT8 *data, UINT32 len)
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    CHAR8 hex[3u * DAGU_MEM_ROW + 1u];
    CHAR8 ascii[DAGU_MEM_ROW + 1u];
    CHAR8 line[3u * DAGU_MEM_ROW + DAGU_MEM_ROW + 48u];

    for (UINT32 off = 0; off < len; off += DAGU_MEM_ROW) {
        const UINT32 take = (len - off < DAGU_MEM_ROW) ? (len - off) : DAGU_MEM_ROW;
        UINT32 n = 0;

        for (UINT32 i = 0; i < take; ++i) {
            const UINT8 b = data[off + i];
            if (i != 0u) hex[n++] = ' ';
            hex[n++] = kHex[(b >> 4) & 0x0Fu];
            hex[n++] = kHex[b & 0x0Fu];
            ascii[i] = (b >= 0x20u && b < 0x7Fu) ? static_cast<CHAR8>(b) : '.';
        }
        hex[n] = '\0';
        ascii[take] = '\0';
        snprintf(line, sizeof(line), "[usb] MEM: hex %04x: %s  %s\r\n", off, hex, ascii);
        s.reply.writeStr(line);
    }
}

static VOID daguUsbMemCommand(DaguSession &s, const CHAR8 *args)
{
    CHAR8 buf[256];
    UINTN outLen = 0u;
    UINT64 addr = 0u;
    UINT64 len = DAGU_MEM_DEF;
    INT32 pid = 0;
    INT32 rc;

    while (*args == ' ' || *args == '\t') ++args;
    {
        bool ok = false;
        const UINT32 parsed = daguParseUint(args, &ok);
        if (!ok || parsed == 0u || parsed > 0x7FFFFFFFu) {
            s.reply.writeStr("[usb] usb.mem: usage: usb.mem <pid> <addr> [len]   "
                             "(addr 0x.., len 1..4096, default 256)\r\n");
            return;
        }
        pid = static_cast<INT32>(parsed);
    }
    {
        bool ok = false;
        addr = daguParseAddr(args, &ok);
        if (!ok || addr == 0u) {
            s.reply.writeStr("[usb] usb.mem: usage: usb.mem <pid> <addr> [len]\r\n");
            return;
        }
    }
    while (*args == ' ' || *args == '\t') ++args;
    if (*args != '\0') {
        bool ok = false;
        const UINT32 parsed = daguParseUint(args, &ok);
        if (!ok) {
            s.reply.writeStr("[usb] usb.mem: usage: usb.mem <pid> <addr> [len]\r\n");
            return;
        }
        len = parsed;
        if (len == 0u || len > DAGU_MEM_MAX) {
            len = (len > DAGU_MEM_MAX) ? DAGU_MEM_MAX : DAGU_MEM_DEF;
        }
    }

    rc = dagu_read_user(pid, addr, gMemBuf, static_cast<UINTN>(len), &outLen);
    snprintf(buf, sizeof(buf),
             "[usb] MEM: pid=%d addr=0x%llx len=%u read=%u rc=%d errno=%s\r\n", pid,
             static_cast<unsigned long long>(addr), static_cast<UINT32>(len),
             static_cast<UINT32>(outLen), rc,
             (rc == 0) ? "ok" : ((rc == 14) ? "EFAULT" : ((rc == 3) ? "ESRCH" : "errno")));
    s.reply.writeStr(buf);
    if (rc == 0 && outLen != 0u) daguMemHexRows(s, gMemBuf, static_cast<UINT32>(outLen));
}

// `usb.mach <pid>`: the first thread's saved x0 (raw[0]) is the mach_msg_header_t it is waiting on.
// Read 24 bytes of it and decode the header, so "waiting for a reply" becomes "waiting for
// <msgh_id>" -- which the operator matches against a MIG subsystem offline.
static VOID daguUsbMachCommand(DaguSession &s, const CHAR8 *args)
{
    CHAR8 buf[256];
    UINTN outLen = 0u;
    INT32 pid = 0;
    INT32 count = 0;
    INT32 rc;

    while (*args == ' ' || *args == '\t') ++args;
    {
        bool ok = false;
        const UINT32 parsed = daguParseUint(args, &ok);
        if (!ok || parsed == 0u || parsed > 0x7FFFFFFFu) {
            s.reply.writeStr("[usb] usb.mach: usage: usb.mach <pid>   (e.g. usb.mach 72)\r\n");
            return;
        }
        pid = static_cast<INT32>(parsed);
    }

    rc = dagu_proc_thread_state(pid, gThrRecs, static_cast<INT32>(DAGU_THR_MAX), &count);
    if (rc != 0 || count <= 0) {
        snprintf(buf, sizeof(buf), "[usb] MACH: pid=%d rc=%d count=%d (no thread state)\r\n", pid,
                 rc, count);
        s.reply.writeStr(buf);
        return;
    }
    {
        /* Thread 0 is the one fill_taskthreadlist returns first, which is the task's main thread
         * in practice; its x0 is what the saved state carried into the trap. */
        const UINT64 x0 = gThrRecs[0].raw[0];

        rc = dagu_read_user(pid, x0, gMemBuf, DAGU_MACH_HDR, &outLen);
        snprintf(buf, sizeof(buf),
                 "[usb] MACH: pid=%d tid=0x%llx x0=0x%llx read=%u rc=%d errno=%s\r\n", pid,
                 static_cast<unsigned long long>(gThrRecs[0].tid),
                 static_cast<unsigned long long>(x0), static_cast<UINT32>(outLen), rc,
                 (rc == 0) ? "ok" : ((rc == 14) ? "EFAULT" : ((rc == 3) ? "ESRCH" : "errno")));
        s.reply.writeStr(buf);
        if (rc != 0 || outLen < DAGU_MACH_HDR) return;
    }
    {
        /* mach_msg_header_t is six u32 in wire order: bits, size, remote, local, voucher, id. Read
         * by memcpy so no alignment or endianness assumption is baked into the cast. */
        UINT32 hdr[DAGU_MACH_HDR / 4u];

        memcpy(hdr, gMemBuf, sizeof(hdr));
        snprintf(buf, sizeof(buf),
                 "[usb] MACH: msgh_bits=0x%08x msgh_size=%u remote_port_name=%u "
                 "local_port_name=%u voucher=%u msgh_id=0x%x\r\n",
                 hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5]);
        s.reply.writeStr(buf);
    }
}

// `usb.cat <path> [maxlen] [offset]`: one file, read through the kernel's own read-only reader
// (patches/xnu/dagu-filecat-export.patch, dagu_cat()). Built for the file that matters at this
// stage: lockdownd keeps /private/var/logs/lockdownd.log open while it is stuck, and that log is
// where a daemon says what it was doing. Strictly read-only by construction -- the kernel helper's
// open is FREAD|O_NOFOLLOW and its only I/O request is UIO_READ, so there is no write path here to
// misuse -- and every call is bounded: maxlen defaults to 4096 and never exceeds 8192, and a bigger
// file is read slice by slice by passing offset.
#define DAGU_CAT_MAX 8192u   /* one read; also the kernel helper's DAGU_CAT_MAX */
#define DAGU_CAT_DEF 4096u   /* default slice, small enough to keep one console reply compact */
#define DAGU_CAT_ROW 32u     /* bytes per hex row */
#define DAGU_CAT_PATH 192u   /* bounded path buffer; longer than any log path this board needs */

// Static, not on the stack: 8 KiB of read buffer plus this thread's frames is more of the 16 KiB
// kernel stack than a diagnostic should spend. Only the console thread runs this command, so the
// buffer is not shared state.
static UINT8 gCatBuf[DAGU_CAT_MAX];

// The errno values this command can actually meet, spelled out so a line needs no lookup table:
// 2 (ENOENT) and 13 (EACCES) are the common ones, 61 is what an encrypted/unreadable Data path can
// surface, and the rest disambiguate a path that is not a file.
static const CHAR8 *daguCatErrName(INT32 rc)
{
    switch (rc) {
    case 0: return "ok";
    case 1: return "EPERM";
    case 2: return "ENOENT";
    case 5: return "EIO";
    case 13: return "EACCES";
    case 20: return "ENOTDIR";
    case 21: return "EISDIR";
    case 22: return "EINVAL";
    case 35: return "EWOULDBLOCK";
    case 61: return "ECONNREFUSED";
    case 63: return "ENAMETOOLONG";
    default: return "errno";
    }
}

// A line is printed as text when every byte is printable ASCII (tab and CR allowed); one control
// byte anywhere makes the whole line hex, which is what keeps a binary log from writing escapes
// into a terminal.
static bool daguCatLinePrintable(const UINT8 *p, UINT32 len)
{
    for (UINT32 i = 0; i < len; ++i) {
        const UINT8 b = p[i];
        if (b == '\t' || b == '\r') continue;
        if (b < 0x20u || b == 0x7Fu) return false;
    }
    return true;
}

// Hex rows of 32 bytes with the absolute file offset, so a slice read with `offset` still locates
// the bytes: `[usb] CAT: hex 000120: <32 bytes hex>  <ascii>`.
static VOID daguCatHexRows(DaguSession &s, const UINT8 *data, UINT32 len, UINT64 base)
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    CHAR8 row[3u * DAGU_CAT_ROW + 1u];
    CHAR8 ascii[DAGU_CAT_ROW + 1u];
    CHAR8 line[3u * DAGU_CAT_ROW + DAGU_CAT_ROW + 64u];

    for (UINT32 off = 0; off < len; off += DAGU_CAT_ROW) {
        const UINT32 take = (len - off < DAGU_CAT_ROW) ? (len - off) : DAGU_CAT_ROW;
        UINT32 n = 0;

        for (UINT32 i = 0; i < take; ++i) {
            const UINT8 b = data[off + i];
            if (i != 0u) row[n++] = ' ';
            row[n++] = kHex[(b >> 4) & 0x0Fu];
            row[n++] = kHex[b & 0x0Fu];
            ascii[i] = (b >= 0x20u && b < 0x7Fu) ? static_cast<CHAR8>(b) : '.';
        }
        row[n] = '\0';
        ascii[take] = '\0';
        snprintf(line, sizeof(line), "[usb] CAT: hex %06llx: %s  %s\r\n",
                 static_cast<unsigned long long>(base + off), row, ascii);
        s.reply.writeStr(line);
    }
}

static VOID daguUsbCatCommand(DaguSession &s, const CHAR8 *args)
{
    CHAR8 path[DAGU_CAT_PATH];
    CHAR8 buf[3u * DAGU_CAT_PATH + 96u];
    UINTN outLen = 0u;
    UINT64 fileSize = 0u;
    UINT64 offset = 0u;
    UINT32 maxLen = DAGU_CAT_DEF;
    UINT32 n = 0u;
    INT32 rc;

    while (*args == ' ' || *args == '\t') ++args;
    while (*args != '\0' && *args != ' ' && *args != '\t') {
        if (n + 1u >= sizeof(path)) {
            s.reply.writeStr("[usb] usb.cat: path too long (max 191 bytes)\r\n");
            return;
        }
        path[n++] = *args++;
    }
    path[n] = '\0';
    if (n == 0u) {
        s.reply.writeStr("[usb] usb.cat: usage: usb.cat <path> [maxlen] [offset]   "
                         "(maxlen 1..8192, default 4096)\r\n");
        return;
    }
    while (*args == ' ' || *args == '\t') ++args;
    if (*args != '\0') {
        bool ok = false;
        const UINT32 v = daguParseUint(args, &ok);
        if (!ok) {
            s.reply.writeStr("[usb] usb.cat: usage: usb.cat <path> [maxlen] [offset]\r\n");
            return;
        }
        maxLen = (v == 0u) ? DAGU_CAT_DEF : v;
        if (maxLen > DAGU_CAT_MAX) maxLen = DAGU_CAT_MAX;
        while (*args == ' ' || *args == '\t') ++args;
        if (*args != '\0') {
            const UINT32 off = daguParseUint(args, &ok);
            if (!ok) {
                s.reply.writeStr("[usb] usb.cat: usage: usb.cat <path> [maxlen] [offset]\r\n");
                return;
            }
            offset = off;
        }
    }

    rc = dagu_cat(path, reinterpret_cast<CHAR8 *>(gCatBuf), maxLen, &outLen, &fileSize, offset);
    snprintf(buf, sizeof(buf),
             "[usb] CAT: path=%s size=%llu read=%u rc=%d errno=%s offset=%llu\r\n", path,
             static_cast<unsigned long long>(fileSize), static_cast<UINT32>(outLen), rc,
             daguCatErrName(rc), static_cast<unsigned long long>(offset));
    s.reply.writeStr(buf);
    if (rc != 0) {
        return;
    }
    if (fileSize > offset + static_cast<UINT64>(outLen)) {
        snprintf(buf, sizeof(buf), "[usb] CAT: truncated (size=%llu shown=%u)\r\n",
                 static_cast<unsigned long long>(fileSize), static_cast<UINT32>(outLen));
        s.reply.writeStr(buf);
    }

    for (UINT32 start = 0u; start < outLen;) {
        UINT32 end = start;
        while (end < outLen && gCatBuf[end] != '\n') ++end;
        UINT32 lineLen = end - start;

        if (lineLen != 0u && gCatBuf[start + lineLen - 1u] == '\r') --lineLen;
        if (!daguCatLinePrintable(gCatBuf + start, lineLen)) {
            daguCatHexRows(s, gCatBuf + start, lineLen, offset + start);
        } else {
            s.reply.writeStr("[usb] CAT: | ");
            s.reply.write(gCatBuf + start, lineLen);
            s.reply.writeStr("\r\n");
        }
        start = (end < outLen) ? (end + 1u) : outLen;
    }
}

// The one-shot `stats` answer gains two direct-scanout fields at the very end, on their own line:
//   dpu_state  native_ufs_dpu_state: bit 31 on = the display's stage 1 is active, low bits its
//              context bank, 0xdead000n = the step that refused it (package/NativeUfs-dagu);
//   disp_dir   native_legacy_formats[5]: the frames the display's own pipes fetched, the count that
//              proves dpu-scanout=2 is on screen rather than the boot framebuffer.
// Kept out of dagu_monitor_format_kv() on purpose: DaguMonitorSnapshot is a fixed 160-byte ABI and
// stats.on streams that same line, which must keep its exact shape. No symbol, no line.
static VOID daguUsbQueueDirectScanoutLine(DaguUsbReplyRing &reply)
{
    if (!&native_ufs_dpu_state) return;
    const UINT32 state = __atomic_load_n(&native_ufs_dpu_state, __ATOMIC_RELAXED);
    UINT64 direct = 0;
    if (&native_legacy_formats) {
        direct = static_cast<UINT64>(__atomic_load_n(&native_legacy_formats[5], __ATOMIC_RELAXED));
    }
    CHAR8 line[96];
    const INT32 n = snprintf(line, sizeof(line), "[usb] DPU: dpu_state=0x%x disp_dir=%llu\r\n",
                             state, static_cast<unsigned long long>(direct));
    if (n > 0) reply.writeStr(line);
}

// One more line at the very end of the one-shot `stats` answer: the GPU's real interrupt state
// (M6). ME-side accounting only -- every value is an ISR counter in package/Adreno650/irq/
// A650Irq.cpp, so this line never touches the GPU and can run while the engine is idle/hung:
//   attached/masked  the GIC SPI 300 wiring (masked is 1 from attach until Start, and again after
//                    a storm/hang decision closed the line)
//   count/wakes      ISR entries / CP_CACHE_FLUSH_TS (fence) completions the ISR served
//   sleeps           how many times a fence wait actually blocked (vs. spun)
//   errs/hangs       bit9 CP_HW_ERROR / bit23 RBBM_HANG_DETECT events the ISR latched
//   seen             OR of every RBBM_INT_0_STATUS it acknowledged
// Same shape and the same reason as daguUsbQueueDirectScanoutLine: kept out of the streaming
// `STATS v=1 ...` line, whose shape is pinned by the monitor ABI. No symbol, no line.
static VOID daguUsbQueueGpuIrqLine(DaguUsbReplyRing &reply)
{
    if (!&dagu_gpu_get_irq_stats) return;
    UINT32 attached = 0, masked = 0, count = 0, wakes = 0, sleeps = 0, errs = 0, hangs = 0, seen = 0;
    dagu_gpu_get_irq_stats(&attached, &masked, &count, &wakes, &sleeps, &errs, &hangs, &seen);
    /* M5：尾部追加 " async=1 iss=123 ret=123"（符号不在就不追）。行缓冲给足够空间：
     * 8 个 u32 满位十进制已经是 ~120 字符，再加三项 ~30。 */
    CHAR8 tail[64];
    tail[0] = 0;
    if (&dagu_gpu_get_async_stats) {
        UINT32 async_on = 0, iss = 0, ret = 0;
        dagu_gpu_get_async_stats(&async_on, &iss, &ret);
        (void)snprintf(tail, sizeof(tail), " async=%u iss=%u ret=%u", async_on, iss, ret);
    }
    CHAR8 line[224];
    const INT32 n = snprintf(line, sizeof(line),
                             "[usb] GPU-IRQ: attached=%u masked=%u count=%u wakes=%u sleeps=%u "
                             "errs=%u hangs=%u seen=0x%x%s\r\n",
                             attached, masked, count, wakes, sleeps, errs, hangs, seen, tail);
    if (n > 0) reply.writeStr(line);
}

// v2：`stats` 的最后一行是 GPU 的性能累计值（全部 u64，ME 侧计数，读它们不碰硬件）：
//   vm_sw         VM 切换次数（每次切换都要排空 CP，这是最贵的动作）
//   drain_us/max  排空耗时累计与峰值（微秒）：累计 ÷ vm_sw 是均值，峰值单独看抖动
//   wptr_w        wptr 重写次数（ABORT/挂死恢复路径）
//   wptr_ret/fail 重写重试与最终失败次数：fail 非 0 = 这条恢复路径已经不可靠
// 和 GPU-IRQ 行同样的理由留在流式 `STATS v=1 ...` 之外：符号不在就整行不出现，
// 行数不固定，所以不进 monitor 的定长 ABI。
static VOID daguUsbQueueGpuPerfLine(DaguUsbReplyRing &reply)
{
    if (!&dagu_gpu_get_perf_stats) return;
    uint64_t vm_sw = 0, drain_us = 0, max_us = 0, wptr_w = 0, wptr_ret = 0, wptr_fail = 0;
    dagu_gpu_get_perf_stats(&vm_sw, &drain_us, &max_us, &wptr_w, &wptr_ret, &wptr_fail);
    CHAR8 line[192];
    const INT32 n = snprintf(line, sizeof(line),
                             "[usb] GPU-PERF: vm_sw=%llu drain_us=%llu max_us=%llu "
                             "wptr_w=%llu wptr_ret=%llu wptr_fail=%llu\r\n",
                             static_cast<unsigned long long>(vm_sw),
                             static_cast<unsigned long long>(drain_us),
                             static_cast<unsigned long long>(max_us),
                             static_cast<unsigned long long>(wptr_w),
                             static_cast<unsigned long long>(wptr_ret),
                             static_cast<unsigned long long>(wptr_fail));
    if (n > 0) reply.writeStr(line);
}

// v116：紧跟在 GPU-PERF 之后的一条遥测尾巴。全是从提交/退休路径累加出来的计数，
// 读它们不碰硬件，所以引擎空闲或挂死时同样能打。
//   cp_sw        环内 CP_SMMU_TABLE_UPDATE(0x53) 切表次数
//   flush/skip   实际刷 ASTC/BO 缓存的次数 / scoped+seed 判定省掉的次数
//   retire/stat  退休 pass 次数 / SharedStatus seqlock 发布次数
//   flags        提供方给出的特性开关快照
// 与 GPU-IRQ / GPU-PERF 同一约定：符号不在或快照无效就整行不出现，行数不定长，
// 因此留在流式 `STATS v=1 ...` 的定长 ABI 之外（只有一次性 `stats` 会打）。
static VOID daguUsbQueueGpuV116Line(DaguUsbReplyRing &reply)
{
    if (!&dagu_gpu_get_v116_stats) return;
    UINT64 cp_sw = 0, cache_flushes = 0, cache_skips = 0, retire_jobs = 0, status_pub = 0;
    UINT32 flags = 0;
    if (!dagu_gpu_get_v116_stats(&cp_sw, &cache_flushes, &cache_skips, &retire_jobs,
                                 &status_pub, &flags)) {
        return;
    }
    CHAR8 line[192];
    const INT32 n = snprintf(line, sizeof(line),
                             "[usb] GPU-V116: cp_sw=%llu flush=%llu skip=%llu "
                             "retire=%llu stat_pub=%llu flags=0x%x\r\n",
                             static_cast<unsigned long long>(cp_sw),
                             static_cast<unsigned long long>(cache_flushes),
                             static_cast<unsigned long long>(cache_skips),
                             static_cast<unsigned long long>(retire_jobs),
                             static_cast<unsigned long long>(status_pub),
                             static_cast<UINT32>(flags));
    if (n > 0) reply.writeStr(line);
}

// Parse a full 64-bit decimal run and require end-of-line after it. 64-bit on purpose: the whole point
// of `rtc.set` is to type a real epoch, and "2100-01-01" is past 2^31, so a 32-bit parse would quietly
// refuse the top of the range the driver accepts.
static bool daguUsbRtcParseWall(const CHAR8 *p, UINT64 *out)
{
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') return false;
    UINT64 value = 0;
    while (*p >= '0' && *p <= '9') {
        if (value > (0xFFFFFFFFFFFFFFFFULL - 9ULL) / 10ULL) return false;
        value = value * 10ULL + static_cast<UINT64>(*p - '0');
        ++p;
    }
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '\0' && *p != '\r' && *p != '\n') return false;
    *out = value;
    return true;
}

// The `rtc.*` console surface (package/Power/rtc). Two weak imports rather than a command family:
// there are exactly two things to say -- what the PM8150 counter and the learned offset currently add
// up to, and "make the system clock this" for a manual correction -- and inventing a third shape here
// would duplicate the driver's own epoch rules. The snapshot is a read-only line by design.
static BOOL daguUsbRtcCommand(const CHAR8 *raw, DaguUsbReplyRing &reply)
{
    if (daguStrEq(raw, "rtc.help")) {
        reply.writeStr("[rtc] commands: rtc.status | rtc.set <unix_secs> | rtc.help\r\n");
        reply.writeStr("[rtc] rtc.status   PM8150 counter, learned offset, computed wall time and its "
                       "source, XNU calendar, build floor, read/set counters\r\n");
        reply.writeStr("[rtc] rtc.set      set the system clock through XNU's own entry; the driver "
                       "learns the offset and never writes the PMIC\r\n");
        return true;
    }
    if (daguStrEq(raw, "rtc.status") || daguStrEq(raw, "rtc")) {
        if (!&dagu_rtc_snapshot) {
            reply.writeStr("[rtc] the RTC object is not in this kernel (package/Power/rtc)\r\n");
            return true;
        }
        CHAR8 line[384];
        line[0] = '\0';
        dagu_rtc_snapshot(line, sizeof(line));
        if (line[0]) {
            reply.writeStr(line);
        } else {
            reply.writeStr("[rtc] the driver produced no snapshot\r\n");
        }
        return true;
    }
    if (daguStrStarts(raw, "rtc.set")) {
        if (!&dagu_rtc_set_wall) {
            reply.writeStr("[rtc] the RTC object is not in this kernel (package/Power/rtc)\r\n");
            return true;
        }
        UINT64 secs = 0;
        // "rtc.set" alone (7 chars) reaches the parser with an empty tail, which is a usage error.
        if (!daguUsbRtcParseWall(raw + 7, &secs)) {
            reply.writeStr("[rtc] usage: rtc.set <unix_secs>\r\n");
            return true;
        }
        const INT32 rc = dagu_rtc_set_wall(secs);
        CHAR8 buf[192];
        if (rc == 0) {
            snprintf(buf, sizeof(buf), "[rtc] system clock set to %llu\r\n",
                     static_cast<unsigned long long>(secs));
            reply.writeStr(buf);
            CHAR8 line[384];
            line[0] = '\0';
            dagu_rtc_snapshot(line, sizeof(line));
            if (line[0]) reply.writeStr(line);
        } else {
            snprintf(buf, sizeof(buf),
                     "[rtc] refused (%d): outside 2020-01-01..2100-01-01, or dagu-rtc is 0\r\n",
                     static_cast<int>(rc));
            reply.writeStr(buf);
        }
        return true;
    }
    return false;
}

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
    // `trace.dump <first> <count>` 一页最多 ~13.6 KiB：应答环剩余空间不够时先回 busy，
    // 别让 usbLogCmdOut 把后半页静默丢掉（页头 n 与尾行 n 不一致，读的人会以为事件没了）。
    if (s.reply.freeBytes() < DAGU_USB_TRACE_PAGE_BYTES && daguUsbIsTracePageCommand(raw)) {
        s.reply.writeStr("[trace] busy: ring low, retry\r\n");
        return;
    }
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
    // M4-B EPSS CPU frequency: cpu.freq / cpu.lut / cpu.help (package/Power/DaguEpss.cpp). Same weak
    // shape and the same reason as the two families above, and it only claims `cpu.` commands.
    if (dagu_epss_handle_command && dagu_epss_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // M5 charging: chg.status / chg.limit / chg.en / chg.apply / chg.help (package/Power/charging). Same
    // weak shape and the same reason, and it only claims `chg.` commands.
    if (dagu_chg_handle_command && dagu_chg_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // M5 Bluetooth Phase A: bt.status / bt.probe / bt.trace / bt.help (package/Bluetooth). Same weak
    // shape and the same reason, and it only claims `bt.` commands. The probe is inert at boot
    // (`dagu-bt` = 0), so this family is the only way to run Phase A on v61.
    if (dagu_bt_handle_command && dagu_bt_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // M5 Wi-Fi Phase A: wifi.status / wifi.probe / wifi.help (package/Wifi). Same weak shape and the
    // same reason, and it only claims `wifi.` commands. The probe is inert at boot (`dagu-wifi` = 0),
    // so this family is the only way to run the PCIe0/PHY/L0 probe on a released build.
    if (dagu_wifi_handle_command && dagu_wifi_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // M1 video decoder: video.status / video.probe / video.help (package/Media/Video). Same weak shape and
    // the same reason, and it only claims `video.` commands. `dagu-video` is 0 on this board, so
    // video.status answers from the recorded (idle) record until someone types video.probe, which
    // initialises the archive and runs the one-shot Venus power-up on demand.
    if (dagu_video_handle_command && dagu_video_handle_command(raw, usbLogCmdOut, &s.reply)) {
        return;
    }
    // Wall clock: rtc.status / rtc.set <unix_secs> / rtc.help (package/Power/rtc). Two weak imports, not
    // a command family, because there are only two things to say: what the PM8150 counter and the
    // learned offset currently add up to, and "make the system clock this" for a manual correction.
    if (daguUsbRtcCommand(raw, s.reply)) {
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
            "cpu.freq cpu.lut cpu.help "
            "chg.status chg.limit chg.en chg.apply chg.help "
            "bt.status bt.probe bt.trace bt.help "
            "wifi.status wifi.probe wifi.help "
            "video.status video.probe video.help "
            "rtc.status rtc.set rtc.help "
            "screen.snapshot screen.start screen.stop screen.configure reboot.probe "
            "usb.smmu usb.teardown usb.reinit usb.selftest usb.desc usb.vendor(raw|log|ver|send) "
            "usb.echo usb.muxauto usb.mux usb.mux.conn usb.mux.rxtest usb.mux.trace usb.probe usb.procs "
            "usb.tcpstat usb.accepttest usb.fd usb.cat usb.thr usb.mem usb.mach "
            "reboot reboot.fastboot reboot.bootloader poweroff\r\n");
    } else if (daguStrEq(raw, "help") || daguStrEq(raw, "usb.help")) {
        s.reply.writeStr(
            "Commands: ping status info uptime usb stats stats.on [ms] stats.off "
            "log|replay log.on log.off "
            "log.help / log.level <mod> <v|d|i|w|e> <mask> / log.status / log.list / log.enable / log.screen "
            "trace.on trace.off trace.clear trace.status trace.dump [N|first count] trace.help "
            "hud.on hud.off hud.pos <tl|tr|bl|br> hud.status hud.help "
            "sensor.status sensor.lid <open|close|auto> "
            "sensor.orient <p|ll|lr|ud|raw X Y Z> sensor.motion <on|off|ts 0|1|2> sensor.help "
            "audio.survey [run] audio.amp [probe|nopulse] audio.help "
            "cpu.freq [<0|1|2> <mhz> | <0|1|2> idx <N> | mode <0|1|2|3> | reset] cpu.lut [0|1|2] cpu.help "
            "chg.status / chg.limit <mA> / chg.en <0|1> / chg.apply / chg.help "
            "bt.status / bt.probe [noreset] / bt.trace [all|clear] / bt.help "
            "wifi.status / wifi.probe / wifi.help "
            "video.status / video.probe / video.help "
            "rtc.status / rtc.set <unix_secs> / rtc.help "
            "screen.snapshot screen.start screen.stop screen.configure EDGE FPS "
            "usb.desc / usb.vendor [raw|log|ver <1..5>|send <hex>] / usb.echo <on|off> / "
            "usb.muxauto <on|off> / usb.mux (session table) / usb.mux conn (one real mux-path "
            "connect) / usb.mux rxtest (one isolated loopback recv) / usb.mux trace <on|off> / "
            "usb.probe (3 local lockdown attempts) / usb.procs [filter] (pid/ppid/status/name) / "
            "usb.tcpstat (kernel TCP counters) / usb.accepttest (Δaccepts + unix replay verdict) / "
            "usb.fd <pid> (that process's fds, sockets decoded) / "
            "usb.cat <path> [maxlen] [offset] (read a file, 8 KiB per call) / "
            "usb.thr <pid> [raw] (per-thread pc/lr/sp/cpsr; raw = state block, 16 max) / "
            "usb.mem <pid> <addr> [len] (process memory, 4 KiB max) / "
            "usb.mach <pid> (decode the msg header the main thread waits on) / "
            "usb.smmu / usb.teardown confirm / usb.reinit confirm / usb.selftest [ms] confirm "
            "reboot.probe reboot [normal|bootloader|fastboot] reboot.fastboot reboot.bootloader poweroff\r\n");
    } else if (daguStrEq(raw, "stats")) {
        daguUsbQueueStats(s.reply, true);
        daguUsbQueueDirectScanoutLine(s.reply);
        daguUsbQueueGpuIrqLine(s.reply);
        daguUsbQueueGpuPerfLine(s.reply);
        daguUsbQueueGpuV116Line(s.reply);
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
        // Never read a controller this console has handed back: after `usb.teardown` (and during
        // a selftest's stopped window) the core is not ours and its window may be repurposed.
        const bool live = !s.hw.stopped && s.hw.core != nullptr;
        const UINT32 dsts = live ? s.hw.rd(DWC3_DSTS) : 0u;
        const UINT32 gctl = live ? s.hw.rd(DWC3_GCTL) : 0u;
        const UINT32 dctl = live ? s.hw.rd(DWC3_DCTL) : 0u;
        const UINT32 qcfg = live ? s.hw.rd(QSCRATCH_GENERAL_CFG) : 0u;
        const UINT32 qhs = live ? s.hw.rd(QSCRATCH_HS_PHY_CTRL) : 0u;
        snprintf(buf, sizeof(buf),
                 "[usb] USB: mode=%u id=%s stopped=%u cfg=%u mps=%u dtr=%u phy=%u smmu_bank=%u "
                 "smr=0x%08x s2cr=0x%08x "
                 "dsts=0x%08x gctl=0x%08x dctl=0x%08x qcfg=0x%08x qhs=0x%08x ev=%u rst=%u\r\n",
                 gDaguUsbMode, daguUsbIdName(gDaguUsbIdMode), s.hw.stopped ? 1u : 0u,
                 s.hw.configured, s.hw.bulkMps, s.hw.lineState & 1u, s.hw.phyInitMode, s.hw.smmuBank,
                 s.hw.smmuOrigSmr, s.hw.smmuOrigS2cr, dsts, gctl, dctl, qcfg, qhs, s.hw.usbEvents,
                 s.hw.usbResets);
        s.reply.writeStr(buf);
    } else if (daguStrEq(raw, "usb.desc")) {
        daguUsbDescCommand(s);
    } else if (daguStrEq(raw, "usb.vendor") || daguStrStarts(raw, "usb.vendor ")) {
        // `usb.vendor` alone is the status line; the subcommands after it are wire probes
        // (`raw` / `ver <n>` / `send <hex>`) and are dispatched inside the handler.
        daguUsbVendorCommand(s, raw + 10);
    } else if (daguStrEq(raw, "usb.echo") || daguStrStarts(raw, "usb.echo ")) {
        // Turns the vendor pair into a loopback: whatever the host writes to ep3 comes back on ep4.
        // Off by default -- an echo is a wire test, not a protocol -- and it never touches the CDC
        // endpoints or the reply ring, so a host may use it while the console is streaming.
        const CHAR8 *p = raw + 8;
        while (*p == ' ') ++p;
        if (!*p) {
            snprintf(buf, sizeof(buf), "[usb] ECHO: %s (usage: usb.echo on|off)\r\n",
                     gVendorEcho ? "on" : "off");
            s.reply.writeStr(buf);
        } else if (daguStrEq(p, "on")) {
            gVendorEcho = 1u;
            s.reply.writeStr("[usb] ECHO: on (vendor bulk OUT is mirrored back on ep4)\r\n");
        } else if (daguStrEq(p, "off")) {
            gVendorEcho = 0u;
            s.reply.writeStr("[usb] ECHO: off\r\n");
        } else {
            s.reply.writeStr("[usb] usb.echo: usage: usb.echo on|off\r\n");
        }
    } else if (daguStrEq(raw, "usb.muxauto") || daguStrStarts(raw, "usb.muxauto ")) {
        // Auto-answer usbmuxd's version frame on arrival, on by default. The manual
        // `usb.vendor ver <n>` stays available; this switch only decides whether the answer
        // happens by itself, which is what makes a host boot comparable with and without it.
        const CHAR8 *p = raw + 11;
        while (*p == ' ') ++p;
        if (!*p) {
            snprintf(buf, sizeof(buf), "[usb] MUXAUTO: %s (usage: usb.muxauto on|off)\r\n",
                     gVendorMuxAuto ? "on" : "off");
            s.reply.writeStr(buf);
        } else if (daguStrEq(p, "on")) {
            gVendorMuxAuto = 1u;
            s.reply.writeStr("[usb] MUXAUTO: on (a proto=0 version frame is answered on dep7)\r\n");
        } else if (daguStrEq(p, "off")) {
            gVendorMuxAuto = 0u;
            s.reply.writeStr("[usb] MUXAUTO: off (version frames are recorded, not answered)\r\n");
        } else {
            s.reply.writeStr("[usb] usb.muxauto: usage: usb.muxauto on|off\r\n");
        }
    } else if (daguStrEq(raw, "usb.mux")) {
        // Read-only: the session table, the socket state behind it and every counter on the TCP path.
        daguUsbMuxCommand(s);
    } else if (daguStrStarts(raw, "usb.mux ")) {
        // Two subcommands: `usb.mux conn` runs one connect over the real mux path, and `usb.mux trace
        // on|off` turns per-frame, per-step and per-transition lines on the console log. The trace is
        // off by default and intentionally not part of daguResetVendorState, so a re-configuration
        // does not silently switch off the trace an operator turned on to debug that re-configuration.
        const CHAR8 *p = raw + 8;
        while (*p == ' ') ++p;
        if (daguStrEq(p, "conn")) {
            daguUsbMuxConnCommand(s);
        } else if (daguStrEq(p, "rxtest")) {
            /* [measure] One isolated loopback read through the same receive prototype: always
             * printed, since the operator asked for it by name and its output *is* the result. */
            daguUsbMuxRxTestCommand(s);
        } else if (daguStrEq(p, "trace on")) {
            gMuxTrace = 1u;
            s.reply.writeStr("[usb] MUX: trace on (in/step/state lines on the log)\r\n");
        } else if (daguStrEq(p, "trace off")) {
            gMuxTrace = 0u;
            s.reply.writeStr("[usb] MUX: trace off\r\n");
        } else if (daguStrEq(p, "trace")) {
            snprintf(buf, sizeof(buf), "[usb] MUX: trace %s (usage: usb.mux trace on|off)\r\n",
                     gMuxTrace != 0u ? "on" : "off");
            s.reply.writeStr(buf);
        } else {
            s.reply.writeStr("[usb] usb.mux: usage: usb.mux / usb.mux conn / usb.mux rxtest / "
                             "usb.mux trace on|off\r\n");
        }
    } else if (daguStrEq(raw, "usb.probe")) {
        // Read-only: three independent connects to the local lockdown endpoints (TCP 62078, its
        // byte-swapped port and a unix socket), each on its own socket, each closed before the next.
        daguUsbProbeCommand(s);
    } else if (daguStrEq(raw, "usb.tcpstat")) {
        // Read-only: the kernel's own TCP counters. No socket, no sleep, no state -- safe to run
        // twice around `usb.accepttest` to see whether tcps_accepts moved.
        daguUsbTcpStatCommand(s);
    } else if (daguStrEq(raw, "usb.accepttest")) {
        // [measure] One connect over the real mux path, one unix connect with the last host payload
        // replayed on it, one verdict (accept-queued-no-server / tcp-not-enqueued / unix-replied /
        // inconclusive). Owns its sockets and touches no session.
        daguAccepttestCommand(s);
    } else if (daguStrEq(raw, "usb.kill") || daguStrStarts(raw, "usb.kill ")) {
        /* v46 [diagnostic]: signal one process -- the pairing retry needs lockdownd restarted so it
         * re-reads the host-connection state with a fresh denied-generation. Dry run unless the
         * command line carries `confirm`: a signal cannot be taken back once it is sent. */
        const CHAR8 *p = raw + 8;
        INT32 pid = -1;
        INT32 sig = 9;
        bool confirm = false;
        bool parsed = true;
        UINT32 numbers = 0u;

        while (*p != '\0' && parsed) {
            bool ok = false;

            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '\0') break;
            if (daguStrStarts(p, "confirm") &&
                (p[7] == '\0' || p[7] == ' ' || p[7] == '\t')) {
                confirm = true;
                p += 7;
                continue;
            }
            {
                const UINT32 value = daguParseUint(p, &ok);

                if (!ok) {
                    parsed = false;
                } else if (numbers == 0u) {
                    pid = static_cast<INT32>(value);
                    ++numbers;
                } else if (numbers == 1u) {
                    sig = static_cast<INT32>(value);
                    ++numbers;
                } else {
                    parsed = false; /* more than two numbers */
                }
            }
        }
        if (!parsed || pid <= 1 || sig <= 0 || sig > 31) {
            s.reply.writeStr("[usb] usb.kill: usage: usb.kill <pid> [sig] [confirm]\r\n");
        } else {
            struct DaguProcSummary sum;
            CHAR8 comm[32] = {0};
            const INT32 prc = dagu_proc_summary(pid, &sum);

            proc_name(pid, comm, static_cast<INT32>(sizeof(comm)));
            if (prc != 0) {
                snprintf(buf, sizeof(buf), "[usb] usb.kill: pid=%d not found (rc=%d)\r\n", pid, prc);
                s.reply.writeStr(buf);
            } else if (sum.status == 5u) {
                snprintf(buf, sizeof(buf),
                         "[usb] usb.kill: pid=%d comm=%s is a zombie (status=5), no signal sent\r\n",
                         pid, comm);
                s.reply.writeStr(buf);
            } else if (!confirm) {
                snprintf(buf, sizeof(buf),
                         "[usb] usb.kill: would send sig=%d to pid=%d comm=%s (ppid=%u status=%u) -- "
                         "add confirm to do it\r\n", sig, pid, comm, sum.ppid, sum.status);
                s.reply.writeStr(buf);
            } else {
                INT32 rc = 0;
                struct proc *target = proc_find(pid);

                if (target == nullptr) {
                    rc = -3; /* ESRCH: it exited between the summary and the reference */
                } else {
                    psignal(target, sig);
                    proc_rele(target);
                }
                snprintf(buf, sizeof(buf), "[usb] usb.kill: pid=%d comm=%s sig=%d rc=%d\r\n", pid,
                         comm, sig, rc);
                s.reply.writeStr(buf);
            }
        }
    } else if (daguStrEq(raw, "usb.muxhost")) {
        s.reply.writeStr("[usb] usb.muxhost: usage: usb.muxhost resync\r\n");
    } else if (daguStrStarts(raw, "usb.muxhost ")) {
        /* v46 [diagnostic]: deliver one host-disconnect + one host-connect general-interest message
         * on the AppleUSBDeviceMux marker, which advances lockdownd's connection generation and so
         * invalidates the stale "denied at this generation" pair that silently refuses pairing. */
        const CHAR8 *p = raw + 12;

        while (*p == ' ') ++p;
        if (daguStrEq(p, "resync")) {
            struct DaguUsbHostMarkMsg msg;

            if (dagu_usb_host_marker_resync(&msg)) {
                snprintf(buf, sizeof(buf),
                         "[usb] usb.muxhost: sent disconnect=0x%x connect=0x%x rc=%d/%d "
                         "(instances=%u)\r\n", DAGU_USB_HOST_MARKER_MSG_DISCONNECTED,
                         DAGU_USB_HOST_MARKER_MSG_CONNECTED, msg.disconnectRc, msg.connectRc,
                         msg.instances);
                s.reply.writeStr(buf);
            } else {
                snprintf(buf, sizeof(buf),
                         "[usb] usb.muxhost: nothing sent (gate not published), rc=%d/%d\r\n",
                         msg.disconnectRc, msg.connectRc);
                s.reply.writeStr(buf);
            }
        } else {
            s.reply.writeStr("[usb] usb.muxhost: usage: usb.muxhost resync\r\n");
        }
    } else if (daguStrEq(raw, "usb.hostmarker")) {
        // v44 read-only: does lockdownd's own matching dictionary find our marker, and what do the
        // two properties it checks read back as? Pure enumeration; publishes nothing.
        struct DaguUsbHostMarkInfo info;

        if (dagu_usb_host_marker_read(&info)) {
            snprintf(buf, sizeof(buf),
                     "[usb] HOSTMARKER: published=%u class_instances=%u matched=%u active=%u "
                     "mux_function=%u class=%s mux_marker_instances=%u interface_instances=%u\r\n",
                     info.published, info.classCount, info.matched, info.activeCount,
                     info.muxCount, DAGU_USB_HOST_MARKER_CLASS, info.muxMarkerInstances,
                     info.interfaceInstances);
            s.reply.writeStr(buf);
            for (UINT32 i = 0; i < DAGU_USB_HOST_MARKER_MAX && i < info.matched; ++i) {
                snprintf(buf, sizeof(buf),
                         "[usb] HOSTMARKER: [%u] class=%s function=%s active=%u\r\n", i,
                         info.entries[i].className,
                         info.entries[i].hasFunction != 0u ? info.entries[i].function : "(none)",
                         info.entries[i].active);
                s.reply.writeStr(buf);
            }
            if (info.matched == 0u) {
                s.reply.writeStr("[usb] HOSTMARKER: no service matched IOUSBDeviceInterface -- the "
                                 "marker is not published\r\n");
            }
        } else {
            s.reply.writeStr("[usb] HOSTMARKER: matching failed (no dictionary)\r\n");
        }
    } else if (daguStrEq(raw, "usb.procs") || daguStrStarts(raw, "usb.procs ")) {
        // pid -> ppid/status/name through proc_name + the procdiag helper, 64 lines at most;
        // `[filter]` is a case-insensitive substring match. Nothing here is called from the USB
        // data path.
        daguUsbProcsCommand(s, raw + 9);
    } else if (daguStrEq(raw, "usb.fd") || daguStrStarts(raw, "usb.fd ")) {
        // Read-only: one pid's file descriptor table, sockets spelled out (family/type/proto/
        // ports/state/queue lengths/socket handle). 64 fd lines at most.
        daguUsbFdCommand(s, raw + 7);
    } else if (daguStrEq(raw, "usb.cat") || daguStrStarts(raw, "usb.cat ")) {
        // Read-only: one file through the kernel's own reader (FREAD|O_NOFOLLOW, UIO_READ only),
        // at most 8 KiB per call; bigger files are read with the optional offset.
        daguUsbCatCommand(s, raw + 8);
    } else if (daguStrEq(raw, "usb.thr") || daguStrStarts(raw, "usb.thr ")) {
        // Read-only: one line per thread with its ARM_THREAD_STATE64 pc/lr/sp/cpsr, so the blocking
        // point can be resolved offline. Up to 16 threads.
        daguUsbThrCommand(s, raw + 8);
    } else if (daguStrEq(raw, "usb.mem") || daguStrStarts(raw, "usb.mem ")) {
        // Read-only: a slice of the process's own address space (vm_map_read_user into a kernel
        // buffer), 16 bytes per row. Unmapped ranges come back as EFAULT.
        daguUsbMemCommand(s, raw + 8);
    } else if (daguStrEq(raw, "usb.mach") || daguStrStarts(raw, "usb.mach ")) {
        // Read-only: decode the mach_msg_header_t the first thread is blocked on (its saved x0).
        daguUsbMachCommand(s, raw + 9);
    } else if (daguStrEq(raw, "usb.smmu")) {
        daguUsbSmmuStatus(s);
    } else if (daguStrEq(raw, "usb.teardown") || daguStrStarts(raw, "usb.teardown ")) {
        // Stops the controller and leaves it stopped: the console drops here and only a reboot
        // (or usb.selftest, which schedules its own recovery) brings it back.
        const DaguUsbConfirmArgs a = daguUsbParseConfirmArgs(raw + 12);
        if (!a.syntaxOk) {
            s.reply.writeStr("[usb] usb.teardown: usage: usb.teardown confirm\r\n");
        } else if (!a.confirm) {
            s.reply.writeStr("[usb] usb.teardown: refusing without 'confirm' -- this stops the "
                             "controller and the CDC console disappears until the next boot\r\n");
        } else {
            daguTearDownController(s, false, 0u);
        }
    } else if (daguStrEq(raw, "usb.reinit") || daguStrStarts(raw, "usb.reinit ")) {
        // Full bring-up + re-enumeration on a live console (same path as usb.selftest's recovery).
        const DaguUsbConfirmArgs a = daguUsbParseConfirmArgs(raw + 10);
        if (!a.syntaxOk) {
            s.reply.writeStr("[usb] usb.reinit: usage: usb.reinit confirm\r\n");
        } else if (!a.confirm) {
            s.reply.writeStr("[usb] usb.reinit: refusing without 'confirm' -- the port drops "
                             "while the controller is reset\r\n");
        } else {
            // The bring-up itself is *not* run here. This dispatcher runs inside daguPollUsbEvents'
            // event-pump frame, and a bring-up detaches and re-programs the event ring underneath
            // it; the frame would then write its stale pending count back into the new ring and the
            // console would stop seeing events altogether (this is what made `usb.reinit` come back
            // enumerated but deaf). The poll thread runs the bring-up at the top of its loop --
            // exactly where `usb.selftest`'s recovery runs -- and the short delay lets this
            // acknowledgement reach the host before the port drops.
            if (s.hw.stopped) {
                s.reply.writeStr("[usb] usb.reinit: controller is stopped (usb.teardown); only a "
                                 "reboot or usb.selftest brings it back\r\n");
            } else {
                s.reinitArmed = true;
                s.reinitDueTick = nowMs() + DAGU_USB_REINIT_DEFER_MS;
                snprintf(buf, sizeof(buf),
                         "[usb] REINIT: scheduled in %ums (the port drops, then re-enumerates)\r\n",
                         DAGU_USB_REINIT_DEFER_MS);
                s.reply.writeStr(buf);
            }
        }
    } else if (daguStrEq(raw, "usb.selftest") || daguStrStarts(raw, "usb.selftest ")) {
        // teardown -> sleep(ms) -> reinit, with the recovery done by the poll thread so it does
        // not depend on the channel the teardown is about to remove.
        const DaguUsbConfirmArgs a = daguUsbParseConfirmArgs(raw + 12);
        if (!a.syntaxOk) {
            s.reply.writeStr("[usb] usb.selftest: usage: usb.selftest [ms] confirm\r\n");
        } else if (!a.confirm) {
            s.reply.writeStr("[usb] usb.selftest: refusing without 'confirm' -- this runs a real "
                             "teardown of the console\r\n");
        } else {
            UINT32 ms = a.haveMs ? a.ms : 2000u;
            // The floor is one complete teardown; the ceiling is the re-bring-up budget, because a
            // longer window is the "we lost the console" case the watchdog exists to prevent.
            if (ms < 100u) ms = 100u;
            if (ms > DAGU_USB_REBRINGUP_LIMIT_MS) ms = DAGU_USB_REBRINGUP_LIMIT_MS;
            snprintf(buf, sizeof(buf),
                     "[usb] SELFTEST: teardown now, re-bring-up in %ums (limit=%ums); "
                     "output resumes after re-enumeration\r\n",
                     ms, DAGU_USB_REBRINGUP_LIMIT_MS);
            s.reply.writeStr(buf);
            daguTearDownController(s, true, ms);
        }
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

    // Vendor pair (interface 2, Apple identity only). An OUT completion is the only place that sees
    // how much the host really sent: CSP made the controller write the residual length back into the
    // TRB, exactly as it does for the command endpoint above. The payload is counted and dropped --
    // nothing on this side parses it -- unless `usb.echo on` asked for it to be sent straight back.
    if (dep == DAGU_USB_DEP_VENDOR_OUT && kind == DWC3_DEPEVT_XFERCOMPLETE) {
        gVendorOutArmed = false;
        gVendorOutRsc = 0u;
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_VOUT_TRB_OFF, 64u, 2);
        daguUsbCacheRange(hw.dmaVirt + DAGU_USB_DMA_VOUT_BUF_OFF, hw.bulkMps, 2);
        volatile UINT32 *t =
            reinterpret_cast<volatile UINT32 *>(hw.dmaVirt + DAGU_USB_DMA_VOUT_TRB_OFF);
        const UINT32 rem = t[2] & DWC3_TRB_SIZE_MASK;
        const UINT32 got = (rem <= hw.bulkMps) ? (hw.bulkMps - rem) : 0u;
        const UINT8 *rx = hw.dmaVirt + DAGU_USB_DMA_VOUT_BUF_OFF;
        // Every completion lands in the ring, whatever it carries and whatever the switches say:
        // this is the record that answers "what did the host actually send, in what sizes".
        daguVendorLogTake(rx, got);
        if (got) {
            ++gVendorRxPackets;
            gVendorRxBytes += got;
            // Always keep the bytes, echo or not: usbmuxd sends first and then waits, so this
            // snapshot is the only way to see what it asked for without a host-side sniffer.
            daguVendorSnapTake(gVendorLastRx, rx, got);
            // The protocol only moves once the version frame is answered. The reassembler turns this
            // transfer into complete mux frames and dispatches them by proto: version (0) keeps its
            // automatic answer, host-log-level (2) is recorded and dropped, TCP (6) drives the socket
            // state machine. Splitting here -- and not inside the TCP path -- is what keeps a
            // 17-byte proto=2 frame from ever looking like a TCP segment.
            daguMuxHandleFrames(hw, rx, got);
            // Segments the frame above produced (SYN-ACK, ACK, ...) go out as soon as dep7 is free.
            daguMuxPumpTx(hw);
            if (gVendorEcho) (void)daguStartVendorIn(hw, rx, got);
        }
        daguArmVendorOut(hw);
        return;
    }
    if (dep == DAGU_USB_DEP_VENDOR_IN && kind == DWC3_DEPEVT_XFERCOMPLETE) {
        gVendorInBusy = false;
        gVendorInRsc = 0u;
        return;
    }
}

static VOID daguPollUsbEventsInner(DaguSession &s);

// One drain of the controller's event ring.  Deliberately not re-entrant: a bring-up re-programs
// the ring (GEVNTADR/HI, GEVNTSIZ, GEVNTCOUNT = 0, hw.evtOff = 0) and the frame that is inside this
// function still owns a pending `count` and an offset into the *old* ring, which it writes back
// when it is done -- into a ring that no longer means the same thing.  Every path that recovers the
// controller (daguReinitController's enumeration wait, usb.reinit, usb.selftest) therefore runs from
// the poll loop's top, and this guard makes that invariant mechanical rather than a comment.
static VOID daguPollUsbEvents(DaguSession &s)
{
    if (s.pollActive) return;
    s.pollActive = true;
    daguPollUsbEventsInner(s);
    s.pollActive = false;
}

static VOID daguPollUsbEventsInner(DaguSession &s)
{
    DaguUsbHw &hw = s.hw;
    // After a teardown the event ring is detached (GEVNTADR*/GEVNTSIZ cleared, GEVNTCOUNT
    // drained) and its memory is no longer the controller's: reading GEVNTCOUNT here would be
    // reading a device that has been handed back, and the DMA block may already belong to
    // someone else.
    if (hw.stopped) return;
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
                    daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_OUT, gVendorOutRsc, gVendorOutArmed);
                    daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_IN, gVendorInRsc, gVendorInBusy);
                    // The host is gone: its TCP sessions go with the bus. Leaving a socket connected
                    // to lockdownd past a reset would keep a slot and a peer alive for nobody.
                    daguMuxResetAll();
                    gVendorConfigured = 0;
                    dagu_usb_host_marker_withdraw(); /* v44: the host is gone */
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
                    daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_OUT, gVendorOutRsc, gVendorOutArmed);
                    daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_IN, gVendorInRsc, gVendorInBusy);
                    daguMuxResetAll();
                    gVendorConfigured = 0;
                    dagu_usb_host_marker_withdraw(); /* v44: the host is gone */
                    hw.configured = 0;
                    hw.hostReady = false;
                }
            } else {
                daguHandleDepEvent(s, ev);
            }
            hw.evtOff = (hw.evtOff + 4u) % DAGU_USB_DMA_EVT_BYTES;
            left -= 4u;
        }
        // The command dispatcher reached from daguHandleDepEvent above can run usb.teardown,
        // which detaches this ring. Nothing below may touch it in that case.
        if (hw.stopped) return;
        hw.wr(DWC3_GEVNTCOUNT(0), count);
    }
}

// ---------------------------------------------------------------------------------------------
// Controller bring-up.

static bool daguBringUpController(DaguSession &s)
{
    DaguUsbHw &hw = s.hw;
    // A bring-up is also the recovery path (`usb.reinit`, `usb.selftest`, the 4 s PHY fallback),
    // so it must start from a clean software view: every endpoint transfer is being re-armed from
    // scratch once the controller has been reset below.
    hw.stopped = false;
    hw.configured = 0;
    hw.hostReady = false;
    hw.ep2Armed = false;
    hw.ep3Busy = false;
    hw.ep2RscIdx = 0;
    hw.ep3RscIdx = 0;
    hw.ep3ArmTick = 0;
    hw.evtOff = 0;
    // The vendor pair (Apple identity) is re-armed from SET_CONFIGURATION like the CDC endpoints, so
    // its bookkeeping is cleared here too -- otherwise a transfer the reset just killed would leave
    // dep6 marked armed and daguArmVendorOut would never queue another one.
    daguResetVendorState();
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
    // A teardown restores apps_smmu to its boot state, so a re-bring-up has to put the bypass
    // back: smmuRestored is the flag that says the window is no longer ours.
    if (!hw.smmu || hw.smmuRestored) {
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
    //
    // Allocation table (endpoint -> FIFO number, from the DEPCFG calls in daguEnableDataEndpoints):
    //   dep2 EP1 OUT  -> FIFO 0 (the bootloader's slice, left untouched)
    //   dep3 EP1 IN   -> FIFO 1, dep5 EP2 IN -> FIFO 2, dep6 (vendor OUT) -> FIFO 3,
    //   dep7 (vendor IN) -> FIFO 4
    // The depth is per FIFO, not per endpoint, and this loop already sizes every FIFO 1..15 -- so
    // FIFO 3 and 4 exist whether or not the Apple identity is in use and the vendor pair needs no
    // RAM taken away from anything. 0x184 words is 1552 bytes, comfortably above the 1024 bytes a
    // double-buffered 512-byte bulk endpoint needs.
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
// Stop / restore / re-bring-up (M3 handover groundwork).
//
// This is the only online control channel this board has (no UART, no reachable userland), so
// every function below is written to be safe to be wrong about: the intent and each step's
// readback go to BootLog before and after the register that could hang the box, and the recovery
// path is unconditional. None of it is armed by the automatic code paths yet — only the explicit
// `usb.teardown` / `usb.selftest` commands reach it.

// "N seconds without a host event" judgement, the scaffolded automatic-recovery condition (the
// knobs themselves live at the top of the file, next to the boot-argument levels). Deliberately
// not armed by the automatic paths in this phase: the next M3 step lets the handover call it,
// and today usb.selftest is the only trigger — which is what makes it verifiable on hardware
// before it becomes automatic.
// The hard budget wins over the quiet window: a controller that has been down for that long has
// to be put back whatever the host did, because the console's own liveness depends on it.
static bool daguUsbRebringupDue(UINT64 teardownTick, UINT32 eventsAtTeardown, UINT64 now,
                                UINT32 hostEventsNow)
{
    const UINT64 elapsed = (now > teardownTick) ? (now - teardownTick) : 0u;
    if (elapsed >= DAGU_USB_REBRINGUP_LIMIT_MS) return true;
    return (hostEventsNow == eventsAtTeardown) && (elapsed >= DAGU_USB_HOST_QUIET_MS);
}

// One line goes to two destinations: the reply ring (which the host only sees if the console
// comes back) and the kernel log (which BootLog writes to media, so it survives the teardown).
static VOID daguUsbEmitLine(DaguSession &s, const CHAR8 *text)
{
    if (!text) return;
    (void)s.reply.writeStr(text);
    (void)s.reply.writeStr("\r\n");
    LOG_INFO(TAG_USB, USB_CMD, "%s", text);
}

// M3 handover step 2: release the device controller. Order is fixed by the M3 checklist and each
// step comes from the vendor driver:
//   1. DCTL.RUN_STOP = 0                    (gadget.c:2154 dwc3_gadget_run_stop, !is_on)
//   2. ENDTRANSFER|HIPRI_FORCERM per dep    (gadget.c:3318 dwc3_stop_active_transfer)
//   3. DALEPENA = 0                         (this file only ever set bits before)
//   4. event ring detached                  (core.c:415-427 dwc3_event_buffers_cleanup)
//   5. DEVTEN = 0
//   6. apps_smmu restored                   (daguUsbRestoreSmmu)
//   7. hw.stopped, so no path touches the core again
// Note the vendor clears RUN_STOP *after* stopping the transfers ("it is must to remove any
// active transfers before trying to stop USB device controller", gadget.c:2199-2204). The
// checklist puts RUN_STOP first because that is the sequence the handover needs the controller to
// accept; the per-step rc report below is what tells us whether it did, and a re-bring-up starts
// with a CSRST reset either way.
static VOID daguTearDownController(DaguSession &s, bool scheduleRecovery, UINT32 recoveryDelayMs)
{
    DaguUsbHw &hw = s.hw;
    CHAR8 buf[256];

    // A pending `usb.reinit` must not survive this: the teardown takes the controller down, so the
    // queued bring-up would later run on top of whatever recovery this teardown scheduled.
    s.reinitArmed = false;
    if (scheduleRecovery) {
        s.selftestArmed = true;
        s.selftestRunning = true;
        s.selftestDelayMs = recoveryDelayMs;
        s.selftestStartTick = nowMs();
        s.selftestDueTick = s.selftestStartTick + recoveryDelayMs;
        s.selftestEventsAtStop = hw.usbEvents;
    }
    // The intent reaches media *before* the first register write, because the first register
    // write is the one that can take the console (and nothing here can be retried without it).
    daguUsbBootStep(DAGU_BOOTLOG_STEP_TEARDOWN_BEGIN,
                    static_cast<UINT64>(scheduleRecovery ? recoveryDelayMs : 0xFFFFFFFFu));
    LOG_WARN(TAG_USB, USB_CMD,
             "usb.teardown: starting, the CDC console drops now (recovery=%u delay=%ums)\n",
             scheduleRecovery ? 1u : 0u, scheduleRecovery ? recoveryDelayMs : 0u);
    snprintf(buf, sizeof(buf),
             "[usb] TEARDOWN: begin recovery=%u delay=%ums cached_events=%u smmu_journal=%u",
             scheduleRecovery ? 1u : 0u, scheduleRecovery ? recoveryDelayMs : 0u, hw.usbEvents,
             hw.smmuUndoCount);
    daguUsbEmitLine(s, buf);
    daguUsbBootFlush();

    UINT32 okMask = 0;

    // 1. Device side off.
    hw.wr(DWC3_DCTL, hw.rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
    UINT32 dctl = hw.rd(DWC3_DCTL);
    const bool runStopped = (dctl & DWC3_DCTL_RUN_STOP) == 0u;
    if (runStopped) okMask |= 1u << 0;
    snprintf(buf, sizeof(buf), "[usb] TEARDOWN: 1 run_stop=0 dctl=0x%08x %s", dctl,
             runStopped ? "ok" : "FAIL");
    daguUsbEmitLine(s, buf);

    // 2. Force every active transfer off the endpoints this console enabled. The resource index is
    // the one the controller handed back at STARTTRANSFER; EP0's is not tracked (daguEp0Start does
    // not read it back), so it is sent as 0, which is what the vendor's "noioc" variant does when
    // it has no resource index.
    const UINT32 dalepenaBefore = hw.rd(DWC3_DALEPENA);
    UINT32 endXferOk = 0;
    UINT32 endXferTried = 0;
    // Drive the list off DALEPENA rather than a fixed table: whatever the controller says is enabled
    // is exactly the set that can still hold a transfer, so the Apple identity's dep6/dep7 (and any
    // future endpoint) are covered without this loop having to be taught about them.
    for (UINT32 dep = 0; dep < 16u; ++dep) {
        if (!(dalepenaBefore & DWC3_DALEPENA_EP(dep))) {
            continue;
        }
        ++endXferTried;
        UINT32 rsc = 0;
        if (dep == 2u) rsc = hw.ep2RscIdx;
        else if (dep == 3u) rsc = hw.ep3RscIdx;
        else if (dep == DAGU_USB_DEP_VENDOR_OUT) rsc = gVendorOutRsc;
        else if (dep == DAGU_USB_DEP_VENDOR_IN) rsc = gVendorInRsc;
        const INT32 rc = daguEpCmd(hw, dep,
                                   DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_HIPRI_FORCERM |
                                       DWC3_DEPCMD_CMDIOC | DWC3_DEPCMD_PARAM(rsc),
                                   0, 0, 0);
        if (rc >= 0) ++endXferOk;
        snprintf(buf, sizeof(buf), "[usb] TEARDOWN: 2 dep%u endxfer rc=%d rsc=%u enabled=1",
                 dep, rc, rsc);
        daguUsbEmitLine(s, buf);
        // Vendor waits 100 us here on USB31 / pre-3.10a cores before the next command; keep the
        // same spacing so a slow command does not collide with the next one.
        IODelay(100);
    }
    if (endXferOk) okMask |= 1u << 1;
    snprintf(buf, sizeof(buf), "[usb] TEARDOWN: 2 endxfer_completed=%u of %u enabled", endXferOk,
             endXferTried);
    daguUsbEmitLine(s, buf);

    // 3. Deactivate every endpoint. Before this, DALEPENA was only ever OR-ed to.
    hw.wr(DWC3_DALEPENA, 0u);
    const UINT32 dalepena = hw.rd(DWC3_DALEPENA);
    if (dalepena == 0u) okMask |= 1u << 2;
    snprintf(buf, sizeof(buf), "[usb] TEARDOWN: 3 dalepena=0x%08x (was 0x%08x) %s", dalepena,
             dalepenaBefore, dalepena == 0u ? "ok" : "FAIL");
    daguUsbEmitLine(s, buf);

    // 4. Detach the event ring exactly the way dwc3_event_buffers_cleanup does.
    hw.wr(DWC3_GEVNTADRLO(0), 0u);
    hw.wr(DWC3_GEVNTADRHI(0), 0u);
    hw.wr(DWC3_GEVNTSIZ(0), DWC3_GEVNTSIZ_INTMASK | DWC3_GEVNTSIZ_SIZE(0));
    hw.wr(DWC3_GEVNTCOUNT(0), 0u);
    const UINT32 gevntsiz = hw.rd(DWC3_GEVNTSIZ(0));
    const bool ringDetached = (gevntsiz & DWC3_GEVNTSIZ_SIZE(0xFFFFu)) == 0u &&
                              (gevntsiz & DWC3_GEVNTSIZ_INTMASK) != 0u;
    if (ringDetached) okMask |= 1u << 3;
    snprintf(buf, sizeof(buf),
             "[usb] TEARDOWN: 4 gevntadr=0x%08x%08x gevntsiz=0x%08x gevntcount=0 %s",
             hw.rd(DWC3_GEVNTADRHI(0)), hw.rd(DWC3_GEVNTADRLO(0)), gevntsiz,
             ringDetached ? "ok" : "FAIL");
    daguUsbEmitLine(s, buf);

    // 5. No further device events.
    hw.wr(DWC3_DEVTEN, 0u);
    const UINT32 devten = hw.rd(DWC3_DEVTEN);
    if (devten == 0u) okMask |= 1u << 4;
    snprintf(buf, sizeof(buf), "[usb] TEARDOWN: 5 devten=0x%08x %s", devten,
             devten == 0u ? "ok" : "FAIL");
    daguUsbEmitLine(s, buf);

    // 6. Hand apps_smmu back in its boot state.
    const INT32 smmuRestored = daguUsbRestoreSmmu(hw);
    if (smmuRestored >= 0) okMask |= 1u << 5;
    snprintf(buf, sizeof(buf), "[usb] TEARDOWN: 6 smmu_restore rc=%d journal_left=%u", smmuRestored,
             hw.smmuUndoCount);
    daguUsbEmitLine(s, buf);

    // 7. Software view: from here nothing in this file may touch the controller. The bounded DSTS
    // poll below is the last read, and it is read-only on purpose.
    hw.configured = 0;
    hw.hostReady = false;
    hw.ep2Armed = false;
    hw.ep3Busy = false;
    hw.ep2RscIdx = 0;
    hw.ep3RscIdx = 0;
    // The vendor pair is part of this controller too: after the hand-back nothing may think dep6 or
    // dep7 is still armed or still configured.
    daguResetVendorState();
    hw.stopped = true;
    s.selftestStepMask = okMask;

    UINT32 hltPolls = 0;
    for (; hltPolls < 100u; ++hltPolls) {
        if (hw.rd(DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) break;
        IODelay(50);
    }
    if (hltPolls < 100u) okMask |= 1u << 6;
    s.selftestStepMask = okMask;

    snprintf(buf, sizeof(buf),
             "[usb] TEARDOWN: 7 stopped dctl=0x%08x dalepena=0x%08x gevntsiz=0x%08x "
             "devten=0x%08x dsts=0x%08x steps=0x%02x hlt_polls=%u",
             hw.rd(DWC3_DCTL), hw.rd(DWC3_DALEPENA), hw.rd(DWC3_GEVNTSIZ(0)), hw.rd(DWC3_DEVTEN),
             hw.rd(DWC3_DSTS), okMask, hltPolls);
    daguUsbEmitLine(s, buf);
    LOG_WARN(TAG_USB, USB_CMD, "usb.teardown: done steps=0x%02x (bit0 run_stop, 1 endxfer, "
                               "2 dalepena, 3 event ring, 4 devten, 5 smmu, 6 dsts halt)\n",
             okMask);
    daguUsbBootStep(DAGU_BOOTLOG_STEP_TEARDOWN_DONE, static_cast<UINT64>(okMask));
    daguUsbBootFlush();

    if (scheduleRecovery) {
        snprintf(buf, sizeof(buf),
                 "[usb] TEARDOWN: re-bring-up scheduled in %ums (watchdog limit=%ums quiet=%ums)",
                 recoveryDelayMs, DAGU_USB_REBRINGUP_LIMIT_MS, DAGU_USB_HOST_QUIET_MS);
        daguUsbEmitLine(s, buf);
    } else {
        // No recovery was asked for: the poll thread returns and never touches the controller
        // again. Only the key combination into fastboot brings the console back.
        s.threadExit = true;
        daguUsbEmitLine(s, "[usb] TEARDOWN: no recovery scheduled, poll thread exiting");
    }
}

// M3 handover step 3: full bring-up plus re-enumeration, in the shape of the t+4 s PHY fallback
// (the only sequence on this board that is known to recover a port the host has already seen).
// Returns true when the controller came back; "enumerated" is reported separately because it also
// needs the host to reissue SET_CONFIGURATION.
static bool daguReinitController(DaguSession &s, bool emit)
{
    DaguUsbHw &hw = s.hw;
    CHAR8 buf[256];
    const UINT64 start = nowMs();
    daguUsbBootStep(DAGU_BOOTLOG_STEP_REINIT_BEGIN, 0u);
    if (emit) daguUsbEmitLine(s, "[usb] REINIT: begin (RUN_STOP=0 -> Femto v2 init -> bring-up)");
    LOG_INFO(TAG_USB, USB_CORE, "re-bring-up starting\n");

    /* Quiesce a controller that is still live.  The `usb.selftest` start is already stopped here
     * (its teardown ran steps 1-7), but `usb.reinit` starts from a configured controller with
     * transfers still queued on the data endpoints, and the vendor's own rule is to remove those
     * before stopping the controller ("it is must to remove any active transfers before trying to
     * stop USB device controller", gadget.c:2199-2204).  Doing it here makes both starts identical
     * from the controller's side; every call is a no-op when the endpoint owns no resource index,
     * so the stopped path issues exactly the commands it always did (it is skipped there anyway:
     * a stopped controller may not be touched until the bring-up below re-arms it). */
    if (hw.core && !hw.stopped) {
        daguEndDepTransfer(hw, 2, hw.ep2RscIdx, hw.ep2Armed);
        daguEndDepTransfer(hw, 3, hw.ep3RscIdx, hw.ep3Busy);
        daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_OUT, gVendorOutRsc, gVendorOutArmed);
        daguEndDepTransfer(hw, DAGU_USB_DEP_VENDOR_IN, gVendorInRsc, gVendorInBusy);
        hw.wr(DWC3_DALEPENA, 0u);
        hw.wr(DWC3_DEVTEN, 0u);
        hw.configured = 0;
        hw.hostReady = false;
        hw.ep2Armed = false;
        hw.ep3Busy = false;
        /* The host is about to re-enumerate: its usbmux reachability, the sockets behind it and
         * the old TCP sessions all belong to the interface that is being reset. */
        daguResetVendorState();
    }

    if (hw.core) {
        hw.wr(DWC3_DCTL, hw.rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
    }
    hw.stopped = false;
    IOSleep(50);
    hw.phyInitMode = 1u;

    bool ok = false;
    for (UINT32 attempt = 1; attempt <= DAGU_USB_REINIT_TRY_MAX && !ok; ++attempt) {
        ok = daguBringUpController(s);
        if (!ok) {
            LOG_ERROR(TAG_USB, USB_CORE, "re-bring-up attempt %u failed\n", attempt);
            if (emit) {
                snprintf(buf, sizeof(buf), "[usb] REINIT: attempt %u failed", attempt);
                daguUsbEmitLine(s, buf);
            }
            IOSleep(500);
        }
    }
    if (emit) {
        snprintf(buf, sizeof(buf), "[usb] REINIT: bring-up %s after %llums", ok ? "ok" : "FAILED",
                 static_cast<unsigned long long>(nowMs() - start));
        daguUsbEmitLine(s, buf);
    }

    // Bounded wait for the host. `configured` is the only real proof it saw the device again; a
    // connect-done event alone would also be produced by a host that then failed to enumerate.
    UINT32 flags = ok ? DAGU_USB_REINIT_FLAG_BRINGUP : 0u;
    if (ok) {
        const UINT64 until = nowMs() + DAGU_USB_ENUM_WAIT_MS;
        while (nowMs() < until) {
            daguPollUsbEvents(s);
            if (hw.configured) {
                flags |= DAGU_USB_REINIT_FLAG_ENUMERATED;
                break;
            }
            if (hw.stopped || s.threadExit) break;
            IOSleep(10);
        }
    }

    const UINT64 elapsed = nowMs() - start;
    if (emit) {
        snprintf(buf, sizeof(buf),
                 "[usb] REINIT: done rc=%u elapsed=%llums enumerated=%u events=%u dsts=0x%08x",
                 ok ? 0u : 1u, static_cast<unsigned long long>(elapsed),
                 (flags & DAGU_USB_REINIT_FLAG_ENUMERATED) ? 1u : 0u, hw.usbEvents,
                 hw.core ? hw.rd(DWC3_DSTS) : 0u);
        daguUsbEmitLine(s, buf);
    }
    daguUsbBootStep(DAGU_BOOTLOG_STEP_REINIT_DONE,
                    (static_cast<UINT64>(elapsed > 0xFFFFu ? 0xFFFFu : elapsed) << 16) | flags);
    daguUsbBootFlush();
    s.lastEnumTick = nowMs();
    return ok;
}

// The selftest's second half, run from the poll thread's stopped state: nothing here depends on
// the command channel the teardown just destroyed, and nothing here gives up. A failure is
// recorded and reported, never a reason to leave the console down.
static VOID daguSelftestRecover(DaguSession &s)
{
    CHAR8 buf[256];
    const UINT64 start = s.selftestStartTick;
    const bool ok = daguReinitController(s, true);
    const UINT64 total = (nowMs() > start) ? (nowMs() - start) : 0u;
    const bool enumerated = (s.hw.configured != 0u);

    snprintf(buf, sizeof(buf),
             "[usb] SELFTEST: %s stop=%ums total=%llums enumerated=%u events=%u(+%u) dsts=0x%08x",
             (ok && enumerated) ? "PASS" : "FAIL", s.selftestDelayMs,
             static_cast<unsigned long long>(total), enumerated ? 1u : 0u, s.hw.usbEvents,
             s.hw.usbEvents - s.selftestEventsAtStop, s.hw.core ? s.hw.rd(DWC3_DSTS) : 0u);
    daguUsbEmitLine(s, buf);
    snprintf(buf, sizeof(buf),
             "[usb] SELFTEST: teardown steps=0x%02x (bit0 run_stop,1 endxfer,2 dalepena,"
             "3 evtring,4 devten,5 smmu,6 dsts_halt)",
             s.selftestStepMask);
    daguUsbEmitLine(s, buf);
    // The scaffolded automatic condition, reported for the record: no host event inside the quiet
    // window would have triggered this recovery on its own.
    snprintf(buf, sizeof(buf), "[usb] SELFTEST: watchdog would_fire=%u (limit=%ums quiet=%ums)",
             daguUsbRebringupDue(start, s.selftestEventsAtStop, nowMs(), s.hw.usbEvents) ? 1u : 0u,
             DAGU_USB_REBRINGUP_LIMIT_MS, DAGU_USB_HOST_QUIET_MS);
    daguUsbEmitLine(s, buf);
    LOG_WARN(TAG_USB, USB_CMD, "usb.selftest: done ok=%u enumerated=%u total=%llums\n",
             ok ? 1u : 0u, enumerated ? 1u : 0u, static_cast<unsigned long long>(total));
    daguUsbBootStep(DAGU_BOOTLOG_STEP_SELFTEST_DONE,
                    (static_cast<UINT64>(total > 0xFFFFu ? 0xFFFFu : total) << 16) |
                        (ok ? DAGU_USB_REINIT_FLAG_BRINGUP : 0u) |
                        (enumerated ? DAGU_USB_REINIT_FLAG_ENUMERATED : 0u));
    daguUsbBootFlush();
    s.selftestArmed = false;
    s.selftestRunning = false;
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
        // `usb.teardown` with no recovery scheduled: the controller has been handed back and the
        // thread must not touch it again, so this is the whole exit path.
        if (s->threadExit) break;
        // `usb.reinit`: the bring-up runs here and not in the command handler, so the event-pump
        // frame that carried the command has already retired (see the arming site). This is the
        // same place -- the top of the loop -- where the `usb.selftest` recovery below runs, which
        // is the path known to bring the console back. The delay lets the acknowledgement leave
        // the reply ring before the port drops.
        if (s->reinitArmed && !s->hw.stopped && nowMs() >= s->reinitDueTick) {
            s->reinitArmed = false;
            (void)daguReinitController(*s, true);
            continue;
        }
        // Stopped with a re-bring-up armed (`usb.selftest`): wait out the requested window, then
        // run the recovery unconditionally — a failed step above is never a reason to stay down.
        if (s->hw.stopped) {
            if (!s->selftestArmed) {
                // Nothing scheduled and nothing to poll: stay parked rather than spin.
                IOSleep(10);
                continue;
            }
            if (nowMs() < s->selftestDueTick) {
                IOSleep(10);
                continue;
            }
            daguSelftestRecover(*s);
            continue;
        }
        daguPollUsbEvents(*s);
        // A command can tear the controller down from inside the poll above; the rest of this
        // iteration (fallback replug, log pump, pending reboot) must not run against a controller
        // this console no longer owns.
        if (s->hw.stopped || s->threadExit) continue;

        // usbmux TCP sessions: drain whatever the local sockets have (lockdownd's replies), age out a
        // session the host walked away from, then push the frames that produced onto dep7. Both calls
        // are no-ops while no session exists, so a legacy boot pays nothing for them.
        daguMuxPoll();
        daguMuxPumpTx(s->hw);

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
        } else if (s->hw.ep3Busy || s->reply.used > 0 || s->screen.streaming ||
                   gMuxTxqCount > 0u) {
            // A queued usbmux frame means a host TCP handshake or a lockdownd reply is waiting on the
            // next dep7 slot, so the 1 ms pace applies for the same reason a busy bulk IN does.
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
    // Three levels on one key, so the existing board.toml line keeps working unchanged:
    //   dagu-usb=1 -> CDC console only (default, byte-for-byte the old behaviour)
    //   dagu-usb=2 -> handover-ready: CDC only, but the request is recorded (no hardware change)
    //   absent/0   -> the console does not start at all
    UINT32 mode = 0;
    if (!PE_parse_boot_argn("dagu-usb", &mode, sizeof(mode)) || mode == 0u) {
        return;
    }
    if (mode > DAGU_USB_MODE_HANDOVER) {
        // An out-of-range value must not be read as "turn on the handover": fall back to the
        // historic level and say so, rather than inventing a fourth meaning for the key.
        LOG_WARN(TAG_USB, USB_CORE, "dagu-usb=%u unknown, using %u (CDC only)\n", mode,
                 DAGU_USB_MODE_CDC);
        mode = DAGU_USB_MODE_CDC;
    }
    // `dagu-usb-id=apple` switches the descriptors only; anything else (including the argument
    // being absent, which is what board.toml ships) is the historic legacy identity. Parsed next
    // to the level so both keys are decided in the same place, before any descriptor can be read.
    CHAR8 idName[16] = {};
    gDaguUsbIdMode = DAGU_USB_ID_LEGACY;
    if (PE_parse_boot_argn("dagu-usb-id", idName, sizeof(idName))) {
        if (daguStrEq(idName, "apple")) {
            gDaguUsbIdMode = DAGU_USB_ID_APPLE;
        } else if (!daguStrEq(idName, "legacy")) {
            // An unrecognised value must not silently change the wire format: stay legacy and say so.
            LOG_WARN(TAG_USB, USB_CORE, "dagu-usb-id=%s unknown, using legacy\n", idName);
        }
    }
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    gDaguUsbMode = mode;
    // DebugUtil v2 starts with every mask at zero: open this module's I/W/E bits for all three
    // USB sub-modules here, then let dagu-log-usb-{v,d,i,w,e} override per level/bitmask.
    DebugUtil::SetMasks(TAG_USB, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_USB, MASK_ALL);
    if (mode == DAGU_USB_MODE_HANDOVER) {
        // M3 placeholder: nothing below this line differs from level 1. What this level buys in
        // this phase is a log record that says the boot was asked for a handover, so the native
        // stack step can be told apart from an ordinary CDC boot afterwards.
        LOG_INFO(TAG_USB, USB_CORE,
                 "handover mode requested (dagu-usb=2): CDC still owns USB0, no hardware change\n");
    }
    daguUsbVoteRailsOnce();
    thread_t th = nullptr;
    if (kernel_thread_start(daguUsbThread, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    }
}
