/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu S3-FastRPC Wave 1B: the SLPI FastRPC engine and its reverse `apps_std` file service.
 *
 * The whole story is in DaguSlpiFastRpc.h; this file is the kernel half. One thread walks the
 * six steps and then stays in the reverse-RPC loop until it is asked to stop:
 *
 *   Step 1  apps_smmu BYPASS for the SLPI compute context banks 0x541/0x542/0x543 (mask 0).
 *   Step 2  one page-aligned, physically contiguous DMA pool below 4 GiB
 *           (metaPage / inBuf / outBuf), because every FastRPC address is a device address and
 *           the metadata block is read by the DSP through its own mapping.
 *   Step 3  the second GLINK channel on the probe's one link, "fastrpcglink-apps-dsp",
 *           64 x 100-byte intents (qcom,intents = <0x64 0x40> in fdt.dts:7147).
 *   Step 4  INIT_ATTACH_SNS -> remotectl_open("adsp_default_listener") -> register -> init2.
 *   Step 5  the next2 reverse loop, servicing apps_std out of DaguSlpiHexFs.
 *
 * Four wire-format rules are load-bearing and are the reason this file is long. All four were
 * read off the reference sources, not guessed (`/tmp/hx/` in the task brief):
 *
 *  1. The `sc` word is (attr, method, inBufs, outBufs, inHandles, outHandles) packed 31:29 /
 *     28:24 / 23:16 / 15:8 / 7:4 / 3:0 (libhexagonrpc_hexagonrpc.h, REMOTE_SCALARS_MAKEX).
 *     The metadata block then holds exactly INBUFS+OUTBUFS 16-byte remote_arg entries, in
 *     argument order: prim_in, the in-sequences, prim_out, the out-sequences
 *     (alloc_args: curr_buf.inbuf = &args[0], curr_buf.outbuf = &args[count->n_inbufs]).
 *  2. The `apps_std` method numbers are the array indices of hexagonrpcd_apps_std.c's
 *     apps_std_procs[]: 2 fflush, 3 fclose, 4 fread, 5 fwrite, 9 fseek, 11 ftell, 12 flen,
 *     13 fremove, 19 fopen_with_env, 26 opendir, 27 closedir, 28 readdir, 29 mkdir, 31 stat.
 *     Method 31 is "extended": the sc carries method 31 and the real id is the first u32 of
 *     prim_in (libhexagonrpc: `if (def->msg_id > 30) {*prim = msg_id; sc method = 31;}`,
 *     listener.c: `if (method < 31) method = ... else method = *(uint32_t*)decoded[0].p`).
 *  3. The remote-call buffer inside next2 is a flat concatenation of the previous call's output
 *     buffers, in out-buffer order (listener.c outbufs_calculate_size / outbufs_encode); the
 *     input side is prim_in followed by the in-sequence buffers back to back. A sequence's
 *     length is a u32 word inside prim_in, in argument order.
 *  4. Every returned out-buffer must be EXACTLY the size the DSP's own definition allocated,
 *     or its next2 re-decode rejects the blob: the sizes are a function of the method and of
 *     the length words we just read out of prim_in.
 *
 * Zero static constructors (every file-scope object is a zero-initialised POD, so this object
 * has no __GLOBAL__sub_I_* and adds no __mod_init_func slot), zero floating point (the kernel
 * builds -mgeneral-regs-only), one allocation (the DMA descriptor), and no busy wait: the
 * next2 wait sleeps 2 ms per round. */
#include "types.h"
#include "DaguSlpiFastRpc.h"
#include "DaguSlpiCore.h"
#include "DaguSlpiHexFs.h"
#include "DaguSlpiIoBuf.h"

/* The XNU record always carries -DKERNEL; a host check compiles only the stub half. Same
 * derived switch DaguSlpiProbe.cpp and DaguRpmhVote.h use. */
#if defined(KERNEL) && !defined(DAGU_SLPI_KERNEL)
#define DAGU_SLPI_KERNEL 1
#endif

#if !defined(DAGU_SLPI_KERNEL)

/* ---------------------------------------------------------------------------------------------
 * Host / no-hardware half: every step is IOKit, SMC, SMEM or GLINK, so a TU built without the
 * XNU record can only answer "this build has no hardware half" through the same code the
 * device path uses for "the SLPI bridge was not linked".
 * ------------------------------------------------------------------------------------------- */
INT32 dagu_slpi_fastrpc_start(VOID)
{
    return DaguSlpiNoKernel;
}

INT32 dagu_slpi_fastrpc_stop(VOID)
{
    return DaguSlpiNoKernel;
}

BOOL dagu_slpi_fastrpc_busy(VOID)
{
    return FALSE;
}

INT32 dagu_slpi_fastrpc_get_status(DaguSlpiFastRpcStatus *out)
{
    if (out == 0) return DaguSlpiArgument;
    {
        UINT8 *p = (UINT8 *)out;
        UINTN i;
        for (i = 0u; i < sizeof(*out); ++i) p[i] = 0u;
    }
    out->stage = DAGU_SLPI_FASTRPC_STAGE_IDLE;
    out->rc = DaguSlpiNoKernel;
    return DaguSlpiOk;
}

#else /* DAGU_SLPI_KERNEL */

#include "DaguSlpiProbe.h"          /* the four SLPI-side GLINK bridge entry points */
#include "QcomFastRpc.h"           /* package/soc/Qcom/ipc: the frozen 40/12/24-byte frames */
#include "QcomGlink.h"             /* the channel/client types the bridge speaks */
#include "smmu/QcomAppsSmmu.h"     /* package/soc/Qcom/smmu: the one apps_smmu writer */
#include "scm/QcomScm.h"           /* package/soc/Qcom/scm: the Hypervisor MP assign */
#include "debug/DebugUtil.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <mach/mach_time.h>

namespace {

/* ============================================================================================
 * 0. The wire constants this engine owns (everything else is QcomFastRpc.h's)
 * ============================================================================================ */

/* The three "sdsprpc-smd" compute context banks of fdt.dts:7532-7557 (DaguSmmuMap.h records the
 * same three with streamMask 0). */
constexpr UINT16 kSlpiSids[3] = {0x541u, 0x542u, 0x543u};

/* The DMA pool: one 4 KiB metadata page plus an in and an out window. The in window carries
 * prim_in (16 B) and then the flat out-buffers blob of the *previous* reverse call, so it has to
 * be as large as the biggest file chunk the DSP asks for; the out window carries prim_out (16 B)
 * and then the DSP's marshalled request. 40 KiB each is comfortably above every sns_reg read
 * (~4 KiB JSON files) and keeps the whole allocation 21 pages. */
constexpr UINT32 kMetaBytes = 4096u;
constexpr UINT32 kInBytes = 40960u;
constexpr UINT32 kOutBytes = 40960u;
constexpr UINT32 kDmaBytes = kMetaBytes + kInBytes + kOutBytes;
constexpr UINT32 kInOff = kMetaBytes;
constexpr UINT32 kOutOff = kMetaBytes + kInBytes;
constexpr UINT32 kPrimBytes = 16u;             /* next2's prim_in / prim_out: 4 u32 words each */
constexpr UINT32 kInBlobMax = kInBytes - kPrimBytes;
constexpr UINT32 kOutBlobMax = kOutBytes - kPrimBytes;

/* The client id the DSP sees in the 40-byte message and in the attach argument.
 *
 * Linux fastrpc_invoke_send() sends `msg.pid = fl->client_id; msg.tid = current->pid;` and then
 * `if (kernel) msg->client_id = 0;`. For the kernel-side INIT_ATTACH_SNS that means pid = 0 and
 * tid = the client id, while every later (user-side) invoke carries the client id in both. The
 * Sensor PD keys its listener bookkeeping off that id, so 0 everywhere is not equivalent: it is
 * "no client", and the PD never registers a listener for it. 100 is the value the reference
 * device round uses (it only has to be stable and non-zero for the lifetime of the engine). */
constexpr UINT32 kAttachClientId = 100u;

/* 64 x 100-byte intents, i.e. exactly the DT's qcom,intents = <0x64 0x40>. */
constexpr UINT32 kIntentBytes = QCOM_FASTRPC_INTENT_BYTES;
constexpr UINT32 kIntentCount = QCOM_FASTRPC_INTENT_COUNT;

/* How long each handshake step may take, and how often the link is polled while waiting. */
constexpr UINT32 kStepWaitMs = 3000u;
constexpr UINT32 kGlinkUpWaitMs = 3000u;
constexpr UINT32 kPollSleepMs = 2u;

/* The first N file operations are logged unconditionally (the point of the exercise is to watch
 * the DSP pull its registry off the serial console); after that only the failures are. */
constexpr UINT32 kLogBudget = 40u;

/* Engine-local failures (the transport codes come from DaguSlpiCore.h's DaguSlpi* family; these
 * are the four conditions that only the FastRPC bring-up can be in). */
constexpr INT32 kFrNoMemory = -21;   /* the DMA pool or a window could not be allocated */
constexpr INT32 kFrNoSmmu = -22;     /* not one compute context bank could be bypassed */
constexpr INT32 kFrAttach = -23;     /* the DSP refused the sensor PD attach itself */
constexpr INT32 kFrBadFrame = -24;   /* a reply shorter than the 12-byte smq_invoke_rsp */
constexpr INT32 kFrNoAssign = -25;   /* the Hypervisor refused to share the DMA pool with the SSC */

/* ============================================================================================
 * 1. State: all POD, all zero-initialised, no constructor
 * ============================================================================================ */

/* The 128 KiB RAM registry layer plus its tables; ~150 KiB of .bss, and the only file system the
 * sensor PD can see. */
DaguHexFs gHexFs = {};

/* The engine's published record (single writer: the worker thread; readers copy it). */
DaguSlpiFastRpcStatus gStatus = {};

volatile UINT32 gRunning = 0u;   /* a worker thread exists */
volatile UINT32 gStop = 0u;      /* ... and has been asked to leave */
volatile UINT32 gDead = 0u;      /* an invoke was left unanswered: no restart without a reboot */
/* The pool was handed to the SSC: it must never flow back into the OS page allocator (the
 * Hypervisor still has stage-2 mappings into it), so teardown completes the descriptor and
 * deliberately does not release it. */
volatile UINT32 gDmaAssigned = 0u;
thread_t gThread = THREAD_NULL;

/* The fastrpc channel's own latches. The receive callback may run on any thread that polls the
 * link (the FastRPC worker, or a `sensor.slpi see` round sharing it), so everything it touches
 * is atomic and monotone. */
volatile UINT32 gChannelUp = 0u;
volatile UINT32 gRspWait = 0u;     /* an invoke is outstanding */
volatile UINT32 gRspSeen = 0u;     /* ... and its reply landed */
volatile UINT32 gRspLen = 0u;
UINT8 gRsp[QCOM_FASTRPC_RSP_V2_BYTES] = {};

/* 40-byte invocation frame we hand to the bridge (QcomGlink.h copies it into a remote intent). */
UINT8 gTxFrame[QCOM_FASTRPC_MSG_BYTES] = {};
/* The DSP's marshalled request for the current reverse call, and the flat out-buffers blob we
 * answer the next round with. Both live in the DMA windows; these are only aliases. */
UINT8 *gMetaVa = nullptr;
UINT8 *gInVa = nullptr;
UINT8 *gOutVa = nullptr;
UINT64 gMetaPa = 0u;
UINT64 gInPa = 0u;
UINT64 gOutPa = 0u;
IOBufferMemoryDescriptor *gDma = nullptr;

/* The DSP's unclaimed-channel list, as printed by the post-claim log line. .bss on purpose:
 * QCOM_GLINK_UNKNOWN_NAMES is 96 bytes and this runs on the engine's 16 KiB thread stack. */
CHAR8 gGlinkUnkNames[QCOM_GLINK_UNKNOWN_NAMES] = {};

/* The second GLINK channel and its intent pool (64 x 100 B of .bss, per the DT). */
UINT8 gFastRpcIntents[kIntentBytes * kIntentCount] = {};
QcomGlinkChannel *gFastRpcChannel = nullptr;

/* One scratch arena for the decoded wire strings, the resolved path and the stat record.
 *
 * These used to be per-call locals (env/name/path = 256 B each), which put ~900 B of path
 * buffers on the kernel stack of every reverse call. On a 16 KiB XNU thread stack -- the same
 * budget that the PAS/FAT chain already squeezed -- that is exactly the kind of frame this wave
 * exists to remove. There is exactly ONE worker thread (dagu_slpi_fastrpc_start() is
 * single-entry and gRunning rejects a second one), every handler runs on it, and the handlers
 * never nest into each other, so one file-scope arena is strictly equivalent to the locals. */
typedef struct FrScratch {
    CHAR8 env[DAGU_HEXFS_PATH_MAX];
    CHAR8 name[DAGU_HEXFS_PATH_MAX];
    CHAR8 mode[8];
    CHAR8 delim[8];
    CHAR8 path[DAGU_HEXFS_PATH_MAX];
    CHAR8 entry[DAGU_HEXFS_NAME_MAX];
    DaguHexFsStat st;
} FrScratch;

FrScratch gScratch = {};

/* next2's rolling state: the context it handed us and the result we owe it. */
UINT32 gRevCtx = 0u;
UINT32 gRevResult = 0xFFFFFFFFu;   /* run_fastrpc_listener's initial `result = 0xffffffff` */
UINT32 gCtxSeq = 1u;               /* the ctx word's sequence nibble, bumped per invoke */
UINT32 gLogBudget = kLogBudget;

/* ============================================================================================
 * 2. Small helpers (no libc string calls: the kernel's memcpy is fine but strlen/strcmp via
 *    <string.h> in a driver is a needless dependency)
 * ============================================================================================ */

VOID frZero(VOID *dst, UINTN bytes)
{
    UINT8 *p = (UINT8 *)dst;
    UINTN i;
    for (i = 0u; i < bytes; ++i) p[i] = 0u;
}

VOID frCopy(VOID *dst, const VOID *src, UINTN bytes)
{
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    UINTN i;
    for (i = 0u; i < bytes; ++i) d[i] = s[i];
}

UINTN frStrLen(const CHAR8 *s)
{
    UINTN n = 0u;
    if (s == nullptr) return 0u;
    while (s[n] != '\0') n++;
    return n;
}

BOOL frStrEq(const CHAR8 *a, const CHAR8 *b)
{
    UINTN i = 0u;
    if (a == nullptr || b == nullptr) return FALSE;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) return FALSE;
        i++;
    }
    return (a[i] == b[i]) ? TRUE : FALSE;
}

/* Bounded copy of a NUL-terminated string out of a wire buffer: the DSP's strings are only
 * guaranteed NUL-terminated when hexagonrpcd's own check passes, so never trust the length. */
BOOL frWireStr(const UINT8 *p, UINT32 len, CHAR8 *out, UINTN cap)
{
    UINT32 i;
    if (p == nullptr || out == nullptr || cap == 0u) return FALSE;
    if (len == 0u) {
        out[0] = '\0';
        return TRUE;
    }
    for (i = 0u; i < len; ++i) {
        if (p[i] == 0u) break;
        if (i + 1u < cap) out[i] = (CHAR8)p[i];
    }
    if (i == len) return FALSE;   /* unterminated: AEE_EBADPARM, exactly like the reference */
    out[(i + 1u < cap) ? i : (cap - 1u)] = '\0';
    return TRUE;
}

VOID frRemember(const CHAR8 *what)
{
    if (what == nullptr) return;
    (VOID)frWireStr((const UINT8 *)what, (UINT32)(frStrLen(what) + 1u), gStatus.last,
                    sizeof(gStatus.last));
}

UINT32 frNowMs(VOID)
{
    UINT64 nanoseconds = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
    return (UINT32)(nanoseconds / 1000000ull);
}

/* Clean and invalidate [p, p + bytes) to the point of coherency, then a full barrier. The DSP
 * reads/writes the DMA windows through its own mapping, so every send starts with a clean and
 * every reply with an invalidate (line size from CTR_EL0, as DaguSlpiProbe.cpp does). */
VOID frSync(const VOID *p, UINTN bytes, BOOL invalidateOnly)
{
    UINT64 ctr = 0u;
    UINTN line;
    ADDRESS start;
    ADDRESS end;
    ADDRESS at;

    if (p == nullptr || bytes == 0u) return;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line = (UINTN)(4u) << ((UINT32)(ctr >> 16) & 15u);
    start = PTR_TO_ADDR(p) & ~(ADDRESS)(line - 1u);
    end = PTR_TO_ADDR(p) + bytes;
    for (at = start; at < end; at += line) {
        if (invalidateOnly) {
            __asm__ volatile("dc ivac, %0" ::"r"(at) : "memory");
        } else {
            __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ============================================================================================
 * 3. The FastRPC invocation: metadata block, one 40-byte frame, one reply
 * ============================================================================================ */

/* One line about the channel, for every failure path in this file: up/tx/rx and both intent
 * counts. `rint=0` means the DSP never gave us a remote intent to send into (so the frame left
 * nothing), while `tx>0 && rint>0` means it went out and the answer never came -- two completely
 * different bring-up bugs that used to look identical on the serial console. */
VOID FrLinkDiag(const CHAR8 *what)
{
    QcomGlinkStats stats = {};
    UINT32 lcid = 0u;
    UINT32 rcid = 0u;
    UINT32 unk = 0u;

    gGlinkUnkNames[0] = '\0';
    dagu_slpi_glink_fastrpc_diag(&stats, &lcid, &rcid, &unk, gGlinkUnkNames,
                                 (UINTN)sizeof(gGlinkUnkNames));
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "fastrpc: %s link up=%u tx=%u rx=%u rint=%u lint=%u drop=%u unk=%u lcid=%u "
             "rcid=%u names=\"%s\"\n",
             what, (unsigned)stats.up, (unsigned)stats.tx_packets, (unsigned)stats.rx_packets,
             (unsigned)stats.remote_intents, (unsigned)stats.local_intents,
             (unsigned)stats.dropped, (unsigned)unk, (unsigned)lcid, (unsigned)rcid,
             gGlinkUnkNames);
}

/* Builds the metadata block for `args` in the metadata page and sends one invocation.
 *
 * waitMs == 0 means "until the reply, the stop flag, or a link that went down"; the next2 loop
 * uses that because the DSP legitimately parks in next2 while no sensor wants a file, and a
 * timeout there would be indistinguishable from a corrupt exchange. A bounded wait is only right
 * for the four handshake invokes, which the DSP answers immediately.
 *
 * Returns DaguSlpiOk when a reply was decoded (retvalOut carries the DSP's retval, which is a
 * *result*, not a transport error), DaguSlpiTimeout when no reply arrived, or the send error. */
INT32 FrInvoke(UINT32 handle, UINT32 sc, QcomFastRpcArg *args, UINT32 nargs, UINT32 waitMs,
               BOOL isKernel, INT32 *retvalOut, UINT32 *flagsOut)
{
    QcomFastRpcInvokeSpec spec = {};
    QcomFastRpcMsg msg = {};
    QcomFastRpcRsp rsp = {};
    UINT64 metaSize = 0u;
    UINT32 i;

    if (retvalOut != nullptr) *retvalOut = -1;
    if (flagsOut != nullptr) *flagsOut = 0u;
    if (gMetaVa == nullptr || gInVa == nullptr || gOutVa == nullptr) return kFrNoMemory;

    /* fastrpc_invoke_send(): pid is the client id, tid the calling pid; the kernel-side attach
     * zeroes the client id instead. The PD's listener registers the client id it is told about,
     * so this split is protocol, not cosmetics. */
    spec.pid = isKernel ? 0u : kAttachClientId;
    spec.tid = kAttachClientId;
    spec.ctx = QCOM_FASTRPC_CTX(gCtxSeq, QCOM_FASTRPC_PD_SENSORS);
    spec.handle = handle;
    spec.sc = sc;
    if (nargs > QCOM_FASTRPC_MAX_ARGS) return DaguSlpiArgument;
    spec.nargs = nargs;
    for (i = 0u; i < nargs; ++i) spec.args[i] = args[i];

    {
        const INT32 built = qcom_fastrpc_build_meta(gMetaVa, kMetaBytes, spec.args, spec.nargs,
                                                    &metaSize);
        if (built < 0) {
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: meta build rc=%d nargs=%u\n", (int)built,
                      (unsigned)nargs);
            return DaguSlpiArgument;
        }
        if (qcom_fastrpc_spec_msg(&spec, gMetaPa, metaSize, &msg) != QcomFastRpcOk) {
            /* qcom_fastrpc_spec_msg() also refuses a metadata address outside the compute
             * context's iommu-dma-addr-pool. That window only describes what a *translating*
             * SID can reach: with 0x541/0x542/0x543 attached BYPASS the DSP uses the physical
             * address as-is, so an out-of-pool page is addressable. Fall back to filling the
             * same 40-byte message from the (already validated) spec and say so once. */
            if (gStatus.dmaInPool != 0u || qcom_fastrpc_spec_valid(&spec) == FALSE ||
                metaSize == 0ull ||
                (metaSize & (UINT64)(QCOM_FASTRPC_PAGE_BYTES - 1u)) != 0ull) {
                LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: spec rejected sc=0x%x\n",
                          (unsigned)sc);
                return DaguSlpiArgument;
            }
            msg.pid = spec.pid;
            msg.tid = spec.tid;
            msg.ctx = spec.ctx;
            msg.handle = spec.handle;
            msg.sc = spec.sc;
            msg.addr = gMetaPa;
            msg.size = metaSize;
        }
    }
    if (qcom_fastrpc_encode_msg(gTxFrame, sizeof(gTxFrame), &msg) !=
        (INT32)QCOM_FASTRPC_MSG_BYTES) {
        return DaguSlpiArgument;
    }

    /* Everything the DSP will read must be out of this core's caches first: the metadata block
     * and both windows (the in window carries the previous call's out-buffers blob). */
    frSync(gMetaVa, kMetaBytes, FALSE);
    frSync(gInVa, kInBytes, FALSE);
    /* Invalidate (not clean) the output window: the DSP is about to write prim_out and the
     * request into it, and a stale dirty line of ours left over from the previous round would
     * be written back over that answer during the transfer. There is nothing of ours in it to
     * keep, so dropping the lines is exactly right. */
    frSync(gOutVa, kOutBytes, TRUE);

    __atomic_store_n(&gRspSeen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRspLen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRspWait, 1u, __ATOMIC_RELEASE);

    {
        UINT32 tries;
        INT32 sent = QcomGlinkAgain;
        for (tries = 0u; tries < 200u; ++tries) {
            sent = dagu_slpi_glink_send_fastrpc(gTxFrame, QCOM_FASTRPC_MSG_BYTES);
            if (sent == QcomGlinkOk) break;
            if (sent != QcomGlinkAgain) break;
            (VOID)dagu_slpi_glink_poll();
            IOSleep(kPollSleepMs);
        }
        if (sent != QcomGlinkOk) {
            __atomic_store_n(&gRspWait, 0u, __ATOMIC_RELEASE);
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: invoke sc=0x%x handle=%u send rc=%d\n",
                      (unsigned)sc, (unsigned)handle, (int)sent);
            FrLinkDiag("send failed");
            return (sent == QcomGlinkAgain) ? DaguSlpiTimeout : sent;
        }
    }

    {
        const UINT32 started = frNowMs();
        UINT32 slept = 0u;
        for (;;) {
            (VOID)dagu_slpi_glink_poll();
            if (__atomic_load_n(&gRspSeen, __ATOMIC_ACQUIRE) != 0u) break;
            /* A link that went down will never answer: stop instead of spinning to the deadline. */
            if (slept > 50u && __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE) == 0u) {
                __atomic_store_n(&gRspWait, 0u, __ATOMIC_RELEASE);
                LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: link down inside sc=0x%x\n",
                          (unsigned)sc);
                return DaguSlpiNoGlink;
            }
            if (waitMs != 0u && (UINT32)(frNowMs() - started) >= waitMs) {
                __atomic_store_n(&gRspWait, 0u, __ATOMIC_RELEASE);
                /* Loud on purpose: the field failure that cost a boot was this timeout hiding
                 * behind a LOG_WARN that the default mask never printed. The diag line right
                 * after it says whether the frame even went out (tx) and whether we ever had a
                 * remote intent to put it in (rint=0 is the tell). */
                LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                          "fastrpc: sc=0x%x handle=%u timeout after %ums\n", (unsigned)sc,
                          (unsigned)handle, (unsigned)waitMs);
                FrLinkDiag("invoke timeout");
                return DaguSlpiTimeout;
            }
            if (waitMs == 0u && __atomic_load_n(&gStop, __ATOMIC_ACQUIRE) != 0u && slept >= 2000u) {
                __atomic_store_n(&gRspWait, 0u, __ATOMIC_RELEASE);
                return DaguSlpiTimeout;
            }
            IOSleep(kPollSleepMs);
            slept += kPollSleepMs;
        }
    }

    /* gRsp is our own .bss copy of the reply (the GLINK intent it came from is mapped
     * uncached), so it must NOT be invalidated here -- `dc ivac` over freshly written dirty
     * lines would throw the copy away. The DSP's out window is the opposite case: it was
     * written through the DSP's mapping, so drop our stale lines before anyone reads it. */
    if (qcom_fastrpc_decode_rsp(gRsp, __atomic_load_n(&gRspLen, __ATOMIC_ACQUIRE), &rsp) < 0) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: reply decode rc<0 len=%u\n",
                  (unsigned)gRspLen);
        return kFrBadFrame;
    }
    __atomic_store_n(&gRspWait, 0u, __ATOMIC_RELEASE);
    frSync(gOutVa, kOutBytes, TRUE);
    gCtxSeq = (gCtxSeq + 1u) & 0xFFu;
    if (gCtxSeq == 0u) gCtxSeq = 1u;

    if (retvalOut != nullptr) *retvalOut = rsp.retval;
    if (flagsOut != nullptr) *flagsOut = rsp.isV2 ? 1u : 0u;
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
              "fastrpc: sc=0x%x handle=%u retval=%d v2=%u size=%llu\n", (unsigned)sc,
              (unsigned)handle, (int)rsp.retval, rsp.isV2 ? 1u : 0u,
              (unsigned long long)metaSize);
    return DaguSlpiOk;
}

/* ============================================================================================
 * 4. Step 1: the three compute context banks
 * ============================================================================================ */

__attribute__((noinline)) INT32 FrSmmu(VOID)
{
    UINT32 ok = 0u;
    UINT32 reused = 0u;
    UINT32 i;

    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_SMMU;
    for (i = 0u; i < 3u; ++i) {
        dagu_qcom::QcomSmmuBypassReq req;
        dagu_qcom::QcomSmmuBypassHandle handle;
        dagu_qcom::QcomSmmuStatus st;

        frZero(&req, sizeof(req));
        frZero(&handle, sizeof(handle));
        req.owner = dagu_qcom::QcomSmmuOwner::Other;
        req.streamId = kSlpiSids[i];
        /* MUST stay exact mask 0: SM8250's TZ-virtualised apps_smmu silently drops SMR writes
         * with non-zero MASK bits, and the DTB declares <0x47 0x541|2|3 0x00>. */
        req.streamMask = 0u;
        req.keepIfTranslating = FALSE;
        req.allowReleaseFirmwareExact = FALSE;

        st = dagu_qcom::QcomAppsSmmu::AttachBypass(req, &handle);
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "fastrpc: smmu sid=0x%x rc=%d slot=%u bank=%u s2cr=0x%x smr=0x%x reused=%u "
                 "firmware=%u\n",
                 (unsigned)kSlpiSids[i], (int)st, (unsigned)handle.slot, (unsigned)handle.bank,
                 (unsigned)handle.s2cr, (unsigned)handle.smr, handle.reused ? 1u : 0u,
                 handle.keptFirmware ? 1u : 0u);
        if (st == dagu_qcom::QcomSmmuStatus::Ok) {
            ok++;
            if (handle.reused) reused++;
        } else {
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                      "fastrpc: smmu sid=0x%x bypass refused rc=%d conflictSlot=%u\n",
                      (unsigned)kSlpiSids[i], (int)st, (unsigned)handle.conflictSlot);
        }
    }
    gStatus.smmuSids = ok;
    gStatus.smmuReused = reused;
    gStatus.smmuOk = (ok == 3u) ? TRUE : FALSE;
    if (ok != 3u) {
        /* Not fatal: a firmware-installed bypass for one of the three is a working state for a
         * single-PD attach, and the DSP will say so itself in the attach retval. Record it and
         * carry on, because the attach retval is the authoritative answer. */
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "fastrpc: %u/3 compute SIDs bypassed, continuing\n",
                 (unsigned)ok);
    }
    return (ok != 0u) ? DaguSlpiOk : kFrNoSmmu;
}

/* ============================================================================================
 * 5. Step 2: the < 4 GiB DMA pool
 * ============================================================================================ */

__attribute__((noinline)) INT32 FrDma(VOID)
{
    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_DMA;
    /* 0xFFFFF000ULL, NOT 0xFFFFFFF000ULL: the mask has to describe a 32-bit-addressable window,
     * and every FastRPC pv on this DSP is a 32-bit device address. */
    gDma = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, kDmaBytes,
        0xFFFFF000ULL);
    if (gDma == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: dma alloc %u B failed\n",
                  (unsigned)kDmaBytes);
        return kFrNoMemory;
    }
    if (gDma->prepare() != kIOReturnSuccess) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: dma prepare failed\n");
        gDma->release();
        gDma = nullptr;
        return kFrNoMemory;
    }
    gMetaVa = (UINT8 *)gDma->getBytesNoCopy();
    if (gMetaVa == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: dma has no virtual mapping\n");
        return kFrNoMemory;
    }
    gInVa = gMetaVa + kInOff;
    gOutVa = gMetaVa + kOutOff;
    gMetaPa = (UINT64)gDma->getPhysicalAddress();
    gInPa = gMetaPa + kInOff;
    gOutPa = gMetaPa + kOutOff;

    gStatus.dmaBytes = kDmaBytes;
    gStatus.dmaInPool = (qcom_fastrpc_pa_in_iova_pool(gMetaPa, kDmaBytes) != FALSE) ? 1u : 0u;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: dma pa=0x%llx size=%u in_pool=%u\n",
             (unsigned long long)gMetaPa, (unsigned)kDmaBytes, (unsigned)gStatus.dmaInPool);
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "fastrpc: dma meta=0x%llx in=0x%llx out=0x%llx\n",
              (unsigned long long)gMetaPa, (unsigned long long)gInPa,
              (unsigned long long)gOutPa);
    /* ---- the Hypervisor share ----
     *
     * This is the step that decides whether the sensor PD can touch the pool at all. Its default
     * stream (0x540, addr[35:32] == 0) is stage-2 mapped by the Hypervisor, and SM8250's XPU only
     * lets that stream reach pages assigned to QCOM_SCM_VMID_SSC_Q6. Handing it plain HLOS
     * memory is a stage-2 fatal fault: no reply to INIT_ATTACH_SNS, then a SoC reset. So the
     * assign runs *before* the first invoke and a refusal ends the engine here. */
    {
        const QcomScmVmPerm destVms[2] = {
            {QCOM_SCM_VMID_HLOS, QCOM_SCM_PERM_RW},      /* we keep our own access */
            {QCOM_SCM_VMID_SSC_Q6, QCOM_SCM_PERM_RW},    /* and the SSC gains it        */
        };
        IOBufferMemoryDescriptor *scratch = nullptr;
        QcomScmResult scm = {0, 0u, 0u, 0u};
        INT32 rc;

        scratch = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            (IOByteCount)QCOM_FASTRPC_PAGE_BYTES, 0xFFFFF000ULL);
        if (scratch == nullptr || scratch->prepare() != kIOReturnSuccess) {
            if (scratch != nullptr) scratch->release();
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: hyp_assign scratch alloc failed\n");
            return kFrNoAssign;
        }
        {
            UINT8 *scratchVa = (UINT8 *)scratch->getBytesNoCopy();
            const UINT64 scratchPa = (UINT64)scratch->getPhysicalAddress();
            rc = qcomScmAssignMem(gMetaPa, (UINT64)kDmaBytes, scratchPa, scratchVa,
                                  QCOM_FASTRPC_PAGE_BYTES, QCOM_SCM_VMID_HLOS, destVms, 2u,
                                  &scm);
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "fastrpc: hyp_assign pa=0x%llx size=%u rc=%d status=%lld val=0x%llx\n",
                     (unsigned long long)gMetaPa, (unsigned)kDmaBytes, (int)rc,
                     (long long)scm.status, (unsigned long long)scm.value);
        }
        scratch->complete();
        scratch->release();

        if (rc != 0) {
            /* HARD GATE. Sending INIT_ATTACH_SNS with an unassigned pool is what hard-reset the
             * device; refusing here leaves the SoC alive and the console says why. */
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                      "fastrpc: hyp_assign refused, not attaching (the DMA pool is HLOS-only)\n");
            return kFrNoAssign;
        }
        gDmaAssigned = 1u;
    }

    if (gStatus.dmaInPool == 0u) {
        /* With the three SIDs in BYPASS the DSP uses these as plain physical addresses, so an
         * address outside iommu-dma-addr-pool is not fatal -- but it is exactly the kind of fact
         * that explains a later "the DSP faulted on my buffer", so it is logged, not swallowed. */
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                 "fastrpc: dma pa outside [0x%llx,0x%llx): bypass makes it addressable anyway\n",
                 (unsigned long long)QCOM_FASTRPC_IOVA_POOL_BASE,
                 (unsigned long long)QCOM_FASTRPC_IOVA_POOL_LIMIT);
    }
    return DaguSlpiOk;
}

/* ============================================================================================
 * 6. Step 3: the second GLINK channel
 * ============================================================================================ */

VOID FrState(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    (VOID)context;
    (VOID)channel;
    gChannelUp = up ? 1u : 0u;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: glink %s up=%u\n",
             QCOM_FASTRPC_GLINK_CHANNEL, up ? 1u : 0u);
}

/* The reply to an invoke is one complete 12/24-byte message on this same channel. Copy it and
 * raise a flag: no decode, no logging and above all no nested link operation from here (this
 * runs inside qcom_glink_poll(), which holds the SLPI link gate). */
VOID FrReceive(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    UINT32 n;

    (VOID)context;
    (VOID)channel;
    if (data == nullptr || length == 0u) return;
    if (__atomic_load_n(&gRspWait, __ATOMIC_ACQUIRE) == 0u) return;
    if (__atomic_load_n(&gRspSeen, __ATOMIC_ACQUIRE) != 0u) return;
    n = (length > sizeof(gRsp)) ? (UINT32)sizeof(gRsp) : length;
    frCopy(gRsp, data, n);
    __atomic_store_n(&gRspLen, n, __ATOMIC_RELEASE);
    __atomic_store_n(&gRspSeen, 1u, __ATOMIC_RELEASE);
}

/* Step 1 is the SLPI itself, before this engine touches any shared resource.
 *
 * DaguAudioLink.cpp:806-812 does the same thing in the same order for the ADSP: bring the
 * remote processor up through PAS first, and only then program the SMMU / DMA / transport that
 * will talk to it. Programing a compute SID or allocating a DMA window before the SSC firmware
 * is running used to be harmless, but it also meant `FrGlink()` carried the whole 12 s S3-0
 * cold boot in the middle of the handshake, where a failure looked like a FastRPC problem
 * instead of a boot problem. Split out, the log says exactly which one failed.
 *
 * No qcom_glink_init() here: DaguSlpiProbe.cpp owns the one SMEM FIFO pair, and this call only
 * guarantees the link behind it exists and the "IPCRTR" channel is up. */
__attribute__((noinline)) INT32 FrBoot(VOID)
{
    const INT32 rc = dagu_slpi_ensure_booted();
    if (rc != DaguSlpiOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: slpi boot rc=%d\n", (int)rc);
        return rc;
    }
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: slpi booted, %s link usable\n",
             DAGU_SLPI_GLINK_CHANNEL);
    return DaguSlpiOk;
}

/* Step 4: the second channel on the already-live link. */
__attribute__((noinline)) INT32 FrGlink(VOID)
{
    QcomGlinkClient client;

    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_GLINK;

    frZero(&client, sizeof(client));
    client.state = FrState;
    client.receive = FrReceive;
    gFastRpcChannel = dagu_slpi_glink_open_fastrpc(client, gFastRpcIntents, kIntentBytes,
                                                   kIntentCount);
    if (gFastRpcChannel == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: no channel slot for %s\n",
                  QCOM_FASTRPC_GLINK_CHANNEL);
        return DaguSlpiNoGlink;
    }

    {
        const UINT32 started = frNowMs();
        for (;;) {
            (VOID)dagu_slpi_glink_poll();
            if (__atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE) != 0u) break;
            if ((UINT32)(frNowMs() - started) >= kGlinkUpWaitMs) break;
            IOSleep(kPollSleepMs);
        }
    }
    gStatus.up = __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: glink %s up=%u intents=%u x %u\n",
             QCOM_FASTRPC_GLINK_CHANNEL, (unsigned)gStatus.up, (unsigned)kIntentCount,
             (unsigned)kIntentBytes);

    /* One line with everything that decides the next step, printed whether or not the channel
     * came up: the four state flags, both ids, both intent counts, and the names the DSP
     * offered that nobody serves (a missing registration shows up exactly there -- this is how
     * the delayed-OPEN failure was found on the device). */
    {
        QcomGlinkStats stats = {};
        UINT32 lcid = 0u;
        UINT32 rcid = 0u;
        UINT32 unk = 0u;

        gGlinkUnkNames[0] = '\0';
        dagu_slpi_glink_fastrpc_diag(&stats, &lcid, &rcid, &unk, gGlinkUnkNames,
                                     (UINTN)sizeof(gGlinkUnkNames));
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "fastrpc: glink %s up=%u ver=%u loc=%u ack=%u rem=%u lcid=%u rcid=%u "
                 "lint=%u rint=%u unk=%u names=\"%s\"\n",
                 QCOM_FASTRPC_GLINK_CHANNEL, (unsigned)stats.up, (unsigned)stats.version_acked,
                 (unsigned)stats.local_open, (unsigned)stats.open_acked,
                 (unsigned)stats.remote_open, (unsigned)lcid, (unsigned)rcid,
                 (unsigned)stats.local_intents, (unsigned)stats.remote_intents, (unsigned)unk,
                 gGlinkUnkNames);
    }
    if (gStatus.up == 0u) return DaguSlpiNoGlink;
    return DaguSlpiOk;
}

/* ============================================================================================
 * 7. Step 4: the handshake
 *
 * The order and the exact scs are hexagonrpcd's (rpcd.c register_fastrpc_listener ->
 * hexagonrpc_open -> adsp_default_listener_register, then listener.c run_fastrpc_listener ->
 * adsp_listener_init2); the numbers themselves are QcomFastRpc.h's frozen constants:
 *
 *   INIT_ATTACH_SNS  handle 1 (FASTRPC_INIT_HANDLE), sc 0x00010000 = MAKE(0,1,0),
 *                    1 in-buffer: a 4-byte client id (fastrpc_init_attach: args[0] = &client_id).
 *   REMOTECTL_OPEN   handle 0 (QCOM_FASTRPC_HANDLE_REMOTECTL), sc MAKE(0,2,1) = 0x00020100,
 *                    2 in-buffers (prim_in with the name length, then the name) and
 *                    1 out-buffer (prim_out with the DSP-side handle).
 *   REGISTER         the handle remotectl_open returned, sc MAKE(0,0,0) = 0,
 *                    no buffers (adsp_default_listener_register: msg 0, n_args 0).
 *   INIT2            handle 3, sc MAKE(3,0,0) = 0x03000000, no buffers.
 * ============================================================================================ */

INT32 FrAttach(VOID)
{
    QcomFastRpcArg args[1];
    UINT8 clientId[4];
    INT32 retval = -1;
    INT32 rc;

    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_ATTACH;
    gStatus.pd = QCOM_FASTRPC_PD_SENSORS;
    qcom_fastrpc_put_le32(clientId, kAttachClientId);

    frCopy(gInVa, clientId, 4u);
    frSync(gInVa, 4u, FALSE);

    args[0].pv = gInPa;
    args[0].len = 4u;
    /* kernel-side invoke: pid = 0, tid = the client id (fastrpc_invoke_send). */
    rc = FrInvoke(QCOM_FASTRPC_HANDLE_PROCESS_GROUP, QCOM_FASTRPC_SC_INIT_ATTACH_SNS, args, 1u,
                  kStepWaitMs, TRUE, &retval, &gStatus.attachV2);
    gStatus.attachRc = rc;
    gStatus.attachRetval = retval;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: attach rc=%d retval=%d v2=%u pd=%u\n", (int)rc,
             (int)retval, (unsigned)gStatus.attachV2, (unsigned)QCOM_FASTRPC_PD_SENSORS);
    if (rc != DaguSlpiOk) return rc;
    if (retval != 0) return kFrAttach;
    return DaguSlpiOk;
}

/* remotectl_open("adsp_default_listener"). Two attempts: the frozen sc from QcomFastRpc.h
 * (2 in / 1 out, which is what this board's remotectl answers) and, if the DSP refuses it with
 * EBADPARM/EUNSUPPORTED, the 2 in / 2 out form the shipped Android IDL uses (an extra err
 * buffer). Both are logged, so a device round says which one the SLPI wanted. */
INT32 FrOpen(VOID)
{
    static const CHAR8 kName[] = "adsp_default_listener";
    constexpr UINT32 kNameLen = (UINT32)sizeof(kName);   /* 22, terminator included */
    constexpr UINT32 kErrLen = 256u;
    /* remotectl.def: HEXAGONRPC_DEFINE_REMOTE_METHOD(0, remotectl_open, 0, 1, 2, 1) -> two
     * in-buffers (the { nameLen, errLen } block and the name) and two out-buffers (the
     * { handle, dlret } block and the err string). The first device round sent the 2in/1out
     * shape and the DSP answered AEE_EBADPARM because it had nowhere to put the error word. */
    QcomFastRpcArg args[4];
    UINT8 *errtxt;
    UINT32 handle;
    INT32 dlerr = 0;
    INT32 retval = -1;
    INT32 rc;

    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_LISTENER;

    /* in window: prim_in { nameLen, errLen } then the name; out window: prim_out
     * { handle, dlret } then the 256-byte err string. */
    frZero(gInVa, 64u);
    qcom_fastrpc_put_le32(gInVa + 0u, kNameLen);
    qcom_fastrpc_put_le32(gInVa + 4u, kErrLen);
    frCopy(gInVa + 8u, kName, kNameLen);
    frSync(gInVa, 8u + kNameLen, FALSE);
    frZero(gOutVa, 64u + kErrLen);

    args[0].pv = gInPa;
    args[0].len = 8u;                     /* in[0]: { nameLen, errLen } */
    args[1].pv = gInPa + 8u;
    args[1].len = kNameLen;               /* in[1]: "adsp_default_listener\0" */
    args[2].pv = gOutPa;
    args[2].len = 8u;                     /* out[0]: { u32 handle, i32 dlret } */
    args[3].pv = gOutPa + kPrimBytes;
    args[3].len = kErrLen;                /* out[1]: char err[256] */

    rc = FrInvoke(QCOM_FASTRPC_HANDLE_REMOTECTL, QCOM_FASTRPC_SC_MAKEX(0u, 0u, 2u, 2u, 0u, 0u),
                  args, 4u, kStepWaitMs, FALSE, &retval, nullptr);
    gStatus.openRc = retval;
    handle = qcom_fastrpc_get_le32(gOutVa + 0u);
    dlerr = (INT32)qcom_fastrpc_get_le32(gOutVa + 4u);
    errtxt = gOutVa + kPrimBytes;

    if (rc == DaguSlpiOk && retval == 0 && dlerr == 0) {
        gStatus.lisHandle = handle;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "fastrpc: remotectl_open \"%s\" rc=0 retval=0 handle=%u dlret=0\n", kName,
                 (unsigned)handle);
        return DaguSlpiOk;
    }
    /* A non-zero dlret is the open's own failure, and the err string says why: print both, or
     * the next round is a guess. */
    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
              "fastrpc: remotectl_open \"%s\" rc=%d retval=%d handle=%u dlret=%d err=\"%s\"\n",
              kName, (int)rc, (int)retval, (unsigned)handle, (int)dlerr, (const CHAR8 *)errtxt);
    FrLinkDiag("remotectl_open failed");
    return (rc == DaguSlpiOk) ? kFrAttach : rc;
}

INT32 FrRegisterAndInit2(VOID)
{
    INT32 retval = -1;
    INT32 rc;

    /* adsp_default_listener_register: no arguments at all, so the metadata block is a single
     * page with zero remote_arg entries (build_meta's nscalars == 0 path). */
    rc = FrInvoke(gStatus.lisHandle, QCOM_FASTRPC_SC_MAKE(0u, 0u, 0u), nullptr, 0u, kStepWaitMs,
                  FALSE, &retval, nullptr);
    gStatus.registerRc = retval;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: listener register handle=%u rc=%d retval=%d\n",
             (unsigned)gStatus.lisHandle, (int)rc, (int)retval);
    if (rc != DaguSlpiOk) return rc;

    retval = -1;
    rc = FrInvoke(QCOM_FASTRPC_HANDLE_LISTENER, QCOM_FASTRPC_SC_LISTENER_INIT2, nullptr, 0u,
                  kStepWaitMs, FALSE, &retval, nullptr);
    gStatus.init2Rc = retval;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: listener init2 handle=%u rc=%d retval=%d\n",
             (unsigned)QCOM_FASTRPC_HANDLE_LISTENER, (int)rc, (int)retval);
    return (rc == DaguSlpiOk) ? DaguSlpiOk : rc;
}

/* ============================================================================================
 * 8. Step 5: the reverse-RPC service
 *
 * One received call is `(revHandle, revSc, nested inbufs)`, and that blob is NOT a concatenation
 * of the buffers: it is hexagonrpcd's `iobuffer` TLV stream (DaguSlpiIoBuf.h pins the exact
 * rules, and the host suite drives the same codec). inbufs[0] is the method's primitive block --
 * the fd/pos/length words -- and inbufs[1..] are its strings and payloads, each preceded by a
 * 4-byte length and, when non-empty, padded to the next 8-byte boundary.
 *
 * The reply is the same stream in the other direction, written into the in window because it
 * becomes the `prev outbufs` argument of the next next2: exactly `outCount` slices, in order,
 * each with the length the caller's own definition allocated. A handler that cannot produce all
 * of them reports the AEE error and writes nothing, and FrNext2 then sends a zero-length blob
 * instead of a half-formed one.
 *
 * Every method number and every shape below comes from hexagonrpcd's apps_std.def / remotectl.def
 * and their .c implementations, which is also where the AEE codes come from (AEEStdErr.h:
 * AEE_EBADPARM is 14 and AEE_EUNSUPPORTED is 20 -- not 4 and 6, which is what the first device
 * round answered with and why the DSP rejected the open as a bad parameter).
 * ============================================================================================ */

typedef DaguIoBufSlice FrSlice;

constexpr UINT32 kMaxRevBufs = DAGU_IOBUF_MAX_SLICES;

/* AEEStdErr.h, the codes the DSP's reverse-call client compares against. */
constexpr UINT32 kAeeSuccess = 0u;
constexpr UINT32 kAeeFailed = 1u;
constexpr UINT32 kAeeNoMemory = 2u;
constexpr UINT32 kAeeBadParm = 14u;
constexpr UINT32 kAeeUnsupported = 20u;

/* localctl's "no such interface" answer (hexagonrpcd/localctl.c returns -5 through the result
 * and the same value in the err word of its output block). */
constexpr UINT32 kLocalctlNoInterface = 0xFFFFFFFBu;

/* The largest err buffer we will ever copy back: the DSP declares 256, and anything above the
 * out window cannot be answered anyway. */
constexpr UINT32 kMaxErrBytes = 4096u;

UINT32 frNote(UINT32 aee)
{
    if (aee != kAeeSuccess) gStatus.errs++;
    return aee;
}

/* One line naming the shape mismatch, with every slice size: a firmware variant and our own bug
 * look identical on the wire, and this is the only thing that tells them apart on a console. */
VOID frShapeLog(const CHAR8 *name, UINT32 inCount, UINT32 outCount, const FrSlice *in)
{
    CHAR8 sizes[64];
    UINTN pos = 0u;
    UINT32 i;

    sizes[0] = '\0';
    for (i = 0u; i < inCount && i < kMaxRevBufs && pos + 8u < sizeof(sizes); ++i) {
        UINT32 v = (in != 0) ? in[i].s : 0u;
        UINT32 digits[8];
        UINT32 n = 0u;
        if (i != 0u) sizes[pos++] = ',';
        do {
            digits[n++] = v % 10u;
            v /= 10u;
        } while (v != 0u && n < 8u);
        while (n != 0u && pos + 2u < sizeof(sizes)) sizes[pos++] = (CHAR8)('0' + digits[--n]);
    }
    sizes[pos] = '\0';
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "fastrpc: %s shape in=%u[%s] out=%u -- unsupported by this engine\n", name,
             (unsigned)inCount, sizes, (unsigned)outCount);
}

/* Bounded copy of a wire string. `requireNul` mirrors the reference's own check (the last byte
 * of the declared buffer must be the terminator) for the file paths; localctl names are copied
 * leniently because a firmware variant may trim the terminator. */
BOOL frSliceStr(const FrSlice *s, CHAR8 *dst, UINTN cap, BOOL requireNul)
{
    UINTN i;

    if (dst == 0 || cap == 0u) return FALSE;
    dst[0] = '\0';
    if (s == 0 || s->p == 0 || s->s == 0u) return (!requireNul) ? TRUE : FALSE;
    if (requireNul && s->p[s->s - 1u] != 0u) return FALSE;
    for (i = 0u; i + 1u < cap && i < (UINTN)s->s; ++i) {
        dst[i] = (CHAR8)s->p[i];
        if (dst[i] == '\0') return TRUE;
    }
    dst[(i < cap) ? i : (cap - 1u)] = '\0';
    return TRUE;
}

BOOL frHas(const FrSlice *s, UINT32 bytes)
{
    return (s != 0 && s->p != 0 && s->s >= bytes) ? TRUE : FALSE;
}

UINT32 frU32(const FrSlice *s, UINT32 off)
{
    return qcom_fastrpc_get_le32(s->p + off);
}

UINT64 frU64(const FrSlice *s, UINT32 off)
{
    return qcom_fastrpc_get_le64(s->p + off);
}

/* logOpen == TRUE for the path-carrying entry points: their first kLogBudget calls are logged at
 * INFO so a device boot shows the DSP pulling sns_reg_config, the soc0 nodes, and the three dagu
 * JSONs off the serial console. */
VOID frLogOp(const CHAR8 *op, const CHAR8 *path, const CHAR8 *mode, UINT32 aee)
{
    if (gLogBudget == 0u && aee == kAeeSuccess) return;
    if (gLogBudget != 0u) gLogBudget--;
    if (aee == kAeeSuccess) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: %s \"%s\"%s%s -> ok\n", op,
                 (path != nullptr) ? path : "", (mode != nullptr) ? " mode=" : "",
                 (mode != nullptr) ? mode : "");
    } else {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: %s \"%s\"%s%s -> aee=%u\n", op,
                 (path != nullptr) ? path : "", (mode != nullptr) ? " mode=" : "",
                 (mode != nullptr) ? mode : "", (unsigned)aee);
    }
}

/* Maps a DaguSlpiHexFs rc to the AEE code the DSP compares against. */
UINT32 frAee(INT32 rc)
{
    switch (rc) {
        case DAGU_HEXFS_OK:
            return kAeeSuccess;
        case DAGU_HEXFS_ENOSPC:
        case DAGU_HEXFS_EMFILE:
            return kAeeNoMemory;
        case DAGU_HEXFS_EBADF:
        case DAGU_HEXFS_EINVAL:
        case DAGU_HEXFS_ENAMETOOLONG:
        case DAGU_HEXFS_ENOTDIR:
        case DAGU_HEXFS_EISDIR:
            return kAeeBadParm;
        default:
            return kAeeFailed;
    }
}

/* ---- method 0 fopen: in { nameLen, modeLen }, name, mode; out { fd } --------------------- */
__attribute__((noinline)) UINT32 FrStdFopen(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                  UINT32 *written)
{
    CHAR8 *const name = gScratch.name;
    CHAR8 *const mode = gScratch.mode;
    UINT32 fd = 0u;
    UINT8 *dst;
    INT32 rc;
    UINT32 aee;

    if (inCount != 3u || outCount != 1u || !frHas(&in[0], 8u) ||
        !frSliceStr(&in[1], name, DAGU_HEXFS_PATH_MAX, TRUE) ||
        !frSliceStr(&in[2], mode, sizeof(gScratch.mode), TRUE)) {
        frShapeLog("fopen", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    dst = dagu_iobuf_out_reserve(out, 4u);
    if (dst == 0) return frNote(kAeeNoMemory);
    rc = dagu_hexfs_fopen(&gHexFs, name, mode, &fd);
    aee = frAee(rc);
    if (aee == kAeeSuccess) {
        gStatus.opens++;
        qcom_fastrpc_put_le32(dst, fd);
        *written = 1u;
        frRemember(name);
    }
    frLogOp("fopen", name, mode, aee);
    return frNote(aee);
}

/* ---- method 19 fopen_with_env: {envLen,delimLen,nameLen,modeLen} + 4 strings; out {fd} --- */
__attribute__((noinline)) UINT32 FrStdOpen(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                 UINT32 *written)
{
    CHAR8 *const env = gScratch.env;
    CHAR8 *const delim = gScratch.delim;
    CHAR8 *const name = gScratch.name;
    CHAR8 *const mode = gScratch.mode;
    UINT32 fd = 0u;
    UINT8 *dst;
    INT32 rc;
    UINT32 aee;

    if (inCount != 5u || outCount != 1u || !frHas(&in[0], 16u) ||
        !frSliceStr(&in[1], env, DAGU_HEXFS_PATH_MAX, TRUE) ||
        !frSliceStr(&in[2], delim, sizeof(gScratch.delim), TRUE) ||
        !frSliceStr(&in[3], name, DAGU_HEXFS_PATH_MAX, TRUE) ||
        !frSliceStr(&in[4], mode, sizeof(gScratch.mode), TRUE)) {
        frShapeLog("fopen_with_env", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    dst = dagu_iobuf_out_reserve(out, 4u);
    if (dst == 0) return frNote(kAeeNoMemory);
    /* The DP's env is a search list ("a:b:c"); an empty one is the layer's four default roots. */
    rc = dagu_hexfs_fopen_with_env(&gHexFs, env, (delim[0] != '\0') ? delim : ":", name, mode,
                                   &fd);
    aee = frAee(rc);
    if (aee == kAeeSuccess) {
        gStatus.opens++;
        qcom_fastrpc_put_le32(dst, fd);
        *written = 1u;
        frRemember(name);
    }
    frLogOp("fopen_with_env", name, mode, aee);
    return frNote(aee);
}

/* ---- method 4 fread: in { fd, buf_size }; out { written, is_eof }, buf_size B ------------ */
__attribute__((noinline)) UINT32 FrStdRead(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                 UINT32 *written)
{
    UINT8 *hdr;
    UINT8 *data;
    UINT32 fd;
    UINT32 want;
    UINT32 got = 0u;
    BOOL eof = FALSE;
    INT32 rc;
    UINT32 aee;

    if (inCount != 1u || outCount != 2u || !frHas(&in[0], 8u)) {
        frShapeLog("fread", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    fd = frU32(&in[0], 0u);
    want = frU32(&in[0], 4u);
    hdr = dagu_iobuf_out_reserve(out, 8u);
    if (hdr == 0) return frNote(kAeeNoMemory);
    /* The payload slice must be exactly buf_size: reserve() zero-fills it and HexFs then writes
     * the bytes it actually produced, so a short read returns zeros in the tail, never stale
     * data from the previous round. */
    data = dagu_iobuf_out_reserve(out, want);
    if (data == 0) return frNote(kAeeNoMemory);

    rc = dagu_hexfs_fread(&gHexFs, fd, data, want, &got, &eof);
    aee = frAee(rc);
    if (aee == kAeeSuccess) {
        gStatus.reads++;
        qcom_fastrpc_put_le32(hdr + 0u, got);
        qcom_fastrpc_put_le32(hdr + 4u, eof ? 1u : 0u);
        *written = 2u;
    } else {
        frLogOp("fread", "", nullptr, aee);
    }
    return frNote(aee);
}

/* ---- method 5 fwrite: in { fd, len }, data; out { written, is_eof } --------------------- */
__attribute__((noinline)) UINT32 FrStdWrite(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                  UINT32 *written)
{
    UINT8 *hdr;
    UINT32 fd;
    UINT32 len;
    UINT32 wrote = 0u;
    INT32 rc;
    UINT32 aee;

    if (inCount != 2u || outCount != 1u || !frHas(&in[0], 8u) || in[1].p == 0) {
        frShapeLog("fwrite", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    fd = frU32(&in[0], 0u);
    len = frU32(&in[0], 4u);
    if (len > in[1].s) return frNote(kAeeBadParm);

    hdr = dagu_iobuf_out_reserve(out, 8u);
    if (hdr == 0) return frNote(kAeeNoMemory);
    rc = dagu_hexfs_fwrite(&gHexFs, fd, in[1].p, len, &wrote);
    aee = frAee(rc);
    if (aee == kAeeSuccess) {
        gStatus.writes++;
        qcom_fastrpc_put_le32(hdr + 0u, wrote);
        qcom_fastrpc_put_le32(hdr + 4u, 0u);
        *written = 1u;
    }
    frLogOp("fwrite", "", nullptr, aee);
    return frNote(aee);
}

/* ---- method 9 fseek: in { fd, pos, whence } -------------------------------------------- */
__attribute__((noinline)) UINT32 FrStdSeek(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                 UINT32 *written)
{
    UINT32 fd;
    UINT32 pos;
    UINT32 whence;
    UINT32 aee;

    (VOID)out;
    (VOID)written;
    if (inCount != 1u || outCount != 0u || !frHas(&in[0], 12u)) {
        frShapeLog("fseek", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    fd = frU32(&in[0], 0u);
    pos = frU32(&in[0], 4u);
    whence = frU32(&in[0], 8u);
    if (whence > 2u) return frNote(kAeeBadParm); /* SEEK_SET / CUR / END only */
    aee = frAee(dagu_hexfs_fseek(&gHexFs, fd, (INT32)pos, whence));
    if (aee == kAeeSuccess) gStatus.seeks++;
    return frNote(aee);
}

/* ---- methods 8 ftell (u32) / 10 flen (u64) / 12 feof (u32) / 13 ferror (u32) ----------- */
__attribute__((noinline)) UINT32 FrStdTell(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                 UINT32 *written, UINT32 method)
{
    UINT32 fd;
    UINT32 value = 0u;
    UINT32 len = 0u;
    UINT8 *dst;
    INT32 rc;
    UINT32 aee;
    const CHAR8 *opName = (method == 10u) ? "flen" :
                          (method == 12u) ? "feof" :
                          (method == 13u) ? "ferror" : "ftell";

    if (inCount != 1u || outCount != 1u || !frHas(&in[0], 4u)) {
        frShapeLog(opName, inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    fd = frU32(&in[0], 0u);
    dst = dagu_iobuf_out_reserve(out, (method == 10u) ? 8u : 4u);
    if (dst == 0) return frNote(kAeeNoMemory);

    if (method == 10u) {
        rc = dagu_hexfs_flen(&gHexFs, fd, &value);
    } else if (method == 12u) {
        rc = dagu_hexfs_ftell(&gHexFs, fd, &value);
        if (rc == DAGU_HEXFS_OK) rc = dagu_hexfs_flen(&gHexFs, fd, &len);
        value = (value >= len) ? 1u : 0u;
    } else if (method == 13u) {
        rc = dagu_hexfs_ftell(&gHexFs, fd, &value);
        value = 0u;
    } else {
        rc = dagu_hexfs_ftell(&gHexFs, fd, &value);
    }
    aee = frAee(rc);
    if (aee == kAeeSuccess) {
        gStatus.seeks++;
        if (method == 10u) {
            qcom_fastrpc_put_le64(dst, (UINT64)value);   /* flen answers a u64 */
        } else {
            qcom_fastrpc_put_le32(dst, value);           /* ftell/feof/ferror answer a u32 */
        }
        *written = 1u;
    }
    return frNote(aee);
}

/* ---- methods 2 fflush / 3 fclose / 11 rewind / 14 clearerr / 23 fsync / 24 fremove / 30 rmdir */
__attribute__((noinline)) UINT32 FrStdClose(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                  UINT32 *written, UINT32 method)
{
    UINT32 aee;

    if (method == 2u) {
        /* fflush: the reference definition declares no out-buffer; tolerate one and answer it
         * with a zero-length slice so a caller that allocated one still decodes. */
        if (inCount != 1u || !frHas(&in[0], 4u) || outCount > 1u) {
            frShapeLog("fflush", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        if (outCount == 1u) {
            if (dagu_iobuf_out_reserve(out, 0u) == 0) return frNote(kAeeNoMemory);
            *written = 1u;
        }
        return frNote(kAeeSuccess);
    }
    if (method == 11u) {
        if (inCount != 1u || outCount != 0u || !frHas(&in[0], 4u)) {
            frShapeLog("rewind", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        (VOID)out;
        (VOID)written;
        aee = frAee(dagu_hexfs_fseek(&gHexFs, frU32(&in[0], 0u), 0, 0u));
        if (aee == kAeeSuccess) gStatus.seeks++;
        return frNote(aee);
    }
    if (method == 14u || method == 23u) {
        if (inCount != 1u || outCount != 0u || !frHas(&in[0], 4u)) {
            frShapeLog((method == 23u) ? "fsync" : "clearerr", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        (VOID)out;
        (VOID)written;
        return frNote(kAeeSuccess);
    }
    if (method == 24u || method == 30u) {
        CHAR8 *const path = gScratch.path;
        const CHAR8 *op = (method == 30u) ? "rmdir" : "fremove";
        if (inCount != 2u || outCount != 0u || !frHas(&in[0], 4u) ||
            !frSliceStr(&in[1], path, DAGU_HEXFS_PATH_MAX, TRUE)) {
            frShapeLog(op, inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        aee = frAee(dagu_hexfs_fremove(&gHexFs, path));
        frLogOp(op, path, nullptr, aee);
        return frNote(aee);
    }
    /* fclose */
    if (inCount != 1u || outCount != 0u || !frHas(&in[0], 4u)) {
        frShapeLog("fclose", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    (VOID)out;
    (VOID)written;
    return frNote(frAee(dagu_hexfs_fclose(&gHexFs, frU32(&in[0], 0u))));
}

/* ---- method 22 fileExists: in { pathLen }, path; out { u8 exists } ----------------------- */
__attribute__((noinline)) UINT32 FrStdFileExists(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out,
                                                 UINT32 outCount, UINT32 *written)
{
    CHAR8 *const path = gScratch.path;
    DaguHexFsStat *const st = &gScratch.st;
    UINT8 *dst;
    INT32 rc;

    if (inCount != 2u || outCount != 1u || !frHas(&in[0], 4u) || in[1].p == 0 ||
        !frSliceStr(&in[1], path, DAGU_HEXFS_PATH_MAX, TRUE)) {
        frShapeLog("fileExists", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    dst = dagu_iobuf_out_reserve(out, 1u);
    if (dst == 0) return frNote(kAeeNoMemory);
    frZero(st, sizeof(*st));
    rc = dagu_hexfs_stat(&gHexFs, path, st);
    dst[0] = (rc == DAGU_HEXFS_OK) ? 1u : 0u;
    *written = 1u;
    frLogOp("fileExists", path, (dst[0] != 0u) ? "1" : "0", kAeeSuccess);
    return frNote(kAeeSuccess);
}

/* ---- 26 opendir / 27 closedir / 28 readdir / 29 mkdir ---------------------------------- */
__attribute__((noinline)) UINT32 FrStdDir(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                UINT32 *written, UINT32 method)
{
    CHAR8 *const path = gScratch.path;
    UINT32 aee;

    if (method == 26u) {
        UINT64 dir = 0u;
        UINT8 *dst;

        if (inCount != 2u || outCount != 1u || !frHas(&in[0], 4u) ||
            !frSliceStr(&in[1], path, DAGU_HEXFS_PATH_MAX, TRUE)) {
            frShapeLog("opendir", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        dst = dagu_iobuf_out_reserve(out, 8u);   /* a dir handle is 8 bytes */
        if (dst == 0) return frNote(kAeeNoMemory);
        aee = frAee(dagu_hexfs_opendir(&gHexFs, path, &dir));
        if (aee == kAeeSuccess) {
            gStatus.dirs++;
            qcom_fastrpc_put_le64(dst, dir);
            *written = 1u;
        }
        frLogOp("opendir", path, nullptr, aee);
        return frNote(aee);
    }

    if (method == 27u) {
        if (inCount != 1u || outCount != 0u || !frHas(&in[0], 8u)) {
            frShapeLog("closedir", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        (VOID)out;
        (VOID)written;
        return frNote(frAee(dagu_hexfs_closedir(&gHexFs, frU64(&in[0], 0u))));
    }

    if (method == 28u) {
        /* out[0] is exactly 264 bytes: { u32 inode=0, char name[255], u8 pad=0, u32 is_eof }. */
        CHAR8 *const name = gScratch.entry;
        UINT32 isDir = 0u;
        BOOL eof = FALSE;
        UINT8 *dst;
        UINT32 ino = 0u;

        if (inCount != 1u || outCount != 1u || !frHas(&in[0], 8u)) {
            frShapeLog("readdir", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        dst = dagu_iobuf_out_reserve(out, 264u);
        if (dst == 0) return frNote(kAeeNoMemory);
        aee = frAee(dagu_hexfs_readdir(&gHexFs, frU64(&in[0], 0u), name, DAGU_HEXFS_NAME_MAX,
                                       &isDir, &eof));
        if (aee == kAeeSuccess) {
            gStatus.dirs++;
            qcom_fastrpc_put_le32(dst + 0u, ino);          /* inode: the DSP only compares it */
            frCopy(dst + 4u, name, frStrLen(name) + 1u);   /* name[255] + the pad stay zero    */
            qcom_fastrpc_put_le32(dst + 260u, eof ? 1u : 0u);
            *written = 1u;
        }
        return frNote(aee);
    }

    /* mkdir: in { u32 mode, u32 pathLen } (a firmware variant may swap them), path. */
    {
        UINT32 mode = 0u;
        UINT32 pathLen = 0u;

        if (inCount != 2u || outCount != 0u || !frHas(&in[0], 8u) || in[1].p == 0 ||
            !frSliceStr(&in[1], path, DAGU_HEXFS_PATH_MAX, TRUE)) {
            frShapeLog("mkdir", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        mode = frU32(&in[0], 0u);
        pathLen = frU32(&in[0], 4u);
        if (pathLen != in[1].s) {
            /* The two words are the other way round on this firmware: pathLen first. */
            const UINT32 swap = mode;
            mode = pathLen;
            pathLen = swap;
            (VOID)pathLen;
        }
        (VOID)out;
        (VOID)written;
        aee = frAee(dagu_hexfs_mkdir(&gHexFs, path, mode));
        if (aee == kAeeSuccess) gStatus.dirs++;
        frLogOp("mkdir", path, nullptr, aee);
        return frNote(aee);
    }
}

/* ---- method 31 stat: in { flags, pathLen }, path; out 96 B ----------------------------- */
__attribute__((noinline)) UINT32 FrStdStat(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                 UINT32 *written)
{
    CHAR8 *const path = gScratch.path;
    DaguHexFsStat *const st = &gScratch.st;
    UINT8 *dst;
    UINT32 ino = 0u;
    UINTN i;
    UINT32 aee;

    if (inCount != 2u || outCount != 1u || !frHas(&in[0], 8u) || in[1].p == 0 ||
        !frSliceStr(&in[1], path, DAGU_HEXFS_PATH_MAX, TRUE)) {
        frShapeLog("stat", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    dst = dagu_iobuf_out_reserve(out, 96u);   /* 24 words: tsz..ctimensec */
    if (dst == 0) return frNote(kAeeNoMemory);

    frZero(st, sizeof(*st));
    aee = frAee(dagu_hexfs_stat(&gHexFs, path, st));
    if (aee == kAeeSuccess) {
        gStatus.stats++;
        /* A stable non-zero inode: the DSP only uses it to tell two files apart. */
        for (i = 0u; path[i] != '\0'; ++i) ino = ino * 31u + (UINT32)(UINT8)path[i];
        if (ino == 0u) ino = 1u;
        qcom_fastrpc_put_le64(dst + 0u, 0ull);            /* tsz: "unknown purpose" */
        qcom_fastrpc_put_le64(dst + 8u, 0ull);            /* dev */
        qcom_fastrpc_put_le64(dst + 16u, (UINT64)ino);    /* ino */
        qcom_fastrpc_put_le32(dst + 24u, (UINT32)st->mode);
        qcom_fastrpc_put_le32(dst + 28u, st->isDir ? 2u : 1u);
        qcom_fastrpc_put_le64(dst + 32u, 0ull);           /* rdev */
        qcom_fastrpc_put_le64(dst + 40u, (UINT64)st->size); /* the field sns_reg reads */
        qcom_fastrpc_put_le64(dst + 48u, 0ull);           /* atime */
        qcom_fastrpc_put_le64(dst + 56u, 0ull);           /* atimensec */
        qcom_fastrpc_put_le64(dst + 64u, 0ull);           /* mtime */
        qcom_fastrpc_put_le64(dst + 72u, 0ull);           /* mtimensec */
        qcom_fastrpc_put_le64(dst + 80u, 0ull);           /* ctime */
        qcom_fastrpc_put_le64(dst + 88u, 0ull);           /* ctimensec */
        *written = 1u;
        frRemember(path);
    }
    frLogOp("stat", path, nullptr, aee);
    return frNote(aee);
}

/* ---- extended method 32 ftrunc: in { mid=32, fd, offset }; out 0 ------------------------ */
__attribute__((noinline)) UINT32 FrStdTrunc(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                  UINT32 *written)
{
    UINT32 fd;
    UINT32 offset;
    UINT32 aee;

    if (inCount != 1u || outCount != 0u || !frHas(&in[0], 12u)) {
        frShapeLog("ftrunc", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    (VOID)out;
    (VOID)written;
    fd = frU32(&in[0], 4u);
    offset = frU32(&in[0], 8u);
    aee = frAee(dagu_hexfs_ftrunc(&gHexFs, fd, offset));
    frLogOp("ftrunc", "", nullptr, aee);
    return frNote(aee);
}

/* ---- extended method 33 frename: in { mid=33, oldLen, newLen }, old, new; out 0 --------- */
__attribute__((noinline)) UINT32 FrStdRename(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                   UINT32 *written)
{
    CHAR8 *const oldPath = gScratch.path;
    CHAR8 *const newPath = gScratch.name;
    UINT32 aee;

    if (inCount != 3u || outCount != 0u || !frHas(&in[0], 12u) || in[1].p == 0 || in[2].p == 0 ||
        !frSliceStr(&in[1], oldPath, DAGU_HEXFS_PATH_MAX, TRUE) ||
        !frSliceStr(&in[2], newPath, DAGU_HEXFS_PATH_MAX, TRUE)) {
        frShapeLog("frename", inCount, outCount, in);
        return frNote(kAeeBadParm);
    }
    (VOID)out;
    (VOID)written;
    aee = frAee(dagu_hexfs_rename(&gHexFs, oldPath, newPath));
    if (aee == kAeeSuccess) {
        gStatus.writes++;
        frRemember(newPath);
    }
    frLogOp("frename", newPath, nullptr, aee);
    return frNote(aee);
}

/* ---- reverse remotectl (handle 0): localctl_open / localctl_close ----------------------- */
__attribute__((noinline)) UINT32 FrLocalCtl(const FrSlice *in, UINT32 inCount, DaguIoBufOut *out, UINT32 outCount,
                  UINT32 *written, UINT32 method)
{
    if (method == 0u) {
        /* localctl_open: in { nameLen, errOutLen }, name; out { handle, err }, errOutLen B. */
        CHAR8 *const name = gScratch.entry;
        UINT32 errLen = 0u;
        UINT8 *hdr;
        UINT8 *err;
        UINT32 aee = kAeeSuccess;
        UINT32 handle = 0u;

        if (inCount != 2u || outCount != 2u || !frHas(&in[0], 4u) || in[1].p == 0 ||
            !frSliceStr(&in[1], name, DAGU_HEXFS_NAME_MAX, FALSE)) {
            frShapeLog("localctl_open", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        errLen = (in[0].s >= 8u) ? frU32(&in[0], 4u) : 0u;
        if (errLen > kMaxErrBytes) return frNote(kAeeNoMemory);
        hdr = dagu_iobuf_out_reserve(out, 8u);
        if (hdr == 0) return frNote(kAeeNoMemory);
        err = dagu_iobuf_out_reserve(out, errLen);
        if (err == 0) return frNote(kAeeNoMemory);
        (VOID)err;

        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: localctl open \"%s\"\n", name);
        if (frStrEq(name, "apps_std")) {
            handle = QCOM_FASTRPC_REV_APPS_STD;
        } else if (frStrEq(name, "apps_mem")) {
            handle = QCOM_FASTRPC_REV_APPS_MEM;
        } else {
            aee = kLocalctlNoInterface;   /* -5, exactly what localctl.c answers */
        }
        qcom_fastrpc_put_le32(hdr + 0u, handle);
        qcom_fastrpc_put_le32(hdr + 4u, aee);
        *written = 2u;
        return frNote(aee);
    }

    /* localctl_close: in { handle, errOutLen }; out { 0 }, errOutLen B. */
    {
        UINT32 errLen = 0u;
        UINT8 *hdr;
        UINT8 *err;

        if (inCount != 1u || outCount != 2u || !frHas(&in[0], 8u)) {
            frShapeLog("localctl_close", inCount, outCount, in);
            return frNote(kAeeBadParm);
        }
        errLen = (in[0].s >= 8u) ? frU32(&in[0], 4u) : frU32(&in[0], 0u);
        if (errLen > kMaxErrBytes) return frNote(kAeeNoMemory);
        hdr = dagu_iobuf_out_reserve(out, 4u);
        if (hdr == 0) return frNote(kAeeNoMemory);
        err = dagu_iobuf_out_reserve(out, errLen);
        if (err == 0) return frNote(kAeeNoMemory);
        (VOID)err;
        qcom_fastrpc_put_le32(hdr, 0u);
        *written = 2u;
        return frNote(kAeeSuccess);
    }
}

/* Dispatches one decoded call. *writtenOut is the number of out-buffers produced: the caller
 * only sends a blob when it equals the sc's own outCount. */
__attribute__((noinline)) UINT32 FrServe(UINT32 handle, UINT32 method, UINT32 sc, const FrSlice *in, UINT32 inCount,
               DaguIoBufOut *out, UINT32 outCount, UINT32 *writtenOut)
{
    UINT32 written = 0u;
    UINT32 aee;

    switch (handle) {
        case QCOM_FASTRPC_REV_APPS_STD:
            switch (method) {
                case 0u:
                    aee = FrStdFopen(in, inCount, out, outCount, &written);
                    break;
                case 2u:
                case 3u:
                case 11u:
                case 14u:
                case 23u:
                case 24u:
                case 30u:
                    aee = FrStdClose(in, inCount, out, outCount, &written, method);
                    break;
                case 4u:
                    aee = FrStdRead(in, inCount, out, outCount, &written);
                    break;
                case 5u:
                    aee = FrStdWrite(in, inCount, out, outCount, &written);
                    break;
                case 8u:
                case 10u:
                case 12u:
                case 13u:
                    aee = FrStdTell(in, inCount, out, outCount, &written, method);
                    break;
                case 9u:
                    aee = FrStdSeek(in, inCount, out, outCount, &written);
                    break;
                case 19u:
                    aee = FrStdOpen(in, inCount, out, outCount, &written);
                    break;
                case 22u:
                    aee = FrStdFileExists(in, inCount, out, outCount, &written);
                    break;
                case 26u:
                case 27u:
                case 28u:
                case 29u:
                    aee = FrStdDir(in, inCount, out, outCount, &written, method);
                    break;
                case 31u:
                    aee = FrStdStat(in, inCount, out, outCount, &written);
                    break;
                case 32u:
                    aee = FrStdTrunc(in, inCount, out, outCount, &written);
                    break;
                case 33u:
                    aee = FrStdRename(in, inCount, out, outCount, &written);
                    break;
                default:
                    frShapeLog("apps_std unknown", inCount, outCount, in);
                    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                             "fastrpc: apps_std unknown method=%u sc=0x%x\n", (unsigned)method,
                             (unsigned)sc);
                    aee = frNote(kAeeUnsupported);
                    break;
            }
            break;
        case QCOM_FASTRPC_REV_REMOTECTL:
            aee = FrLocalCtl(in, inCount, out, outCount, &written, method);
            break;
        case QCOM_FASTRPC_REV_APPS_MEM:
            /* apps_mem's request_map64 needs a real ION/DMA mapping story we do not have (and
             * must not fake: a bad IOVA handed to the DSP is a fault, not an error code). */
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: apps_mem method=%u sc=0x%x unsupported\n",
                     (unsigned)method, (unsigned)sc);
            aee = frNote(kAeeUnsupported);
            break;
        default:
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "fastrpc: unknown reverse handle=%u method=%u sc=0x%x in=%u out=%u\n",
                     (unsigned)handle, (unsigned)method, (unsigned)sc, (unsigned)inCount,
                     (unsigned)outCount);
            aee = frNote(kAeeUnsupported);
            break;
    }

    if (out->over) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "fastrpc: out blob overflow handle=%u method=%u\n",
                 (unsigned)handle, (unsigned)method);
        written = 0u;
        aee = frNote(kAeeNoMemory);
    }
    *writtenOut = written;
    return aee;
}

/* One round of the reverse loop: offer last round's result, fetch the next request, service it,
 * and remember the answer for the following round. Returns DaguSlpiOk when the round completed
 * (with or without a request), or the transport error that ends the loop. */
__attribute__((noinline)) INT32 FrNext2(UINT32 *outBlobLen, BOOL *gotRequest)
{
    QcomFastRpcArg args[4];
    INT32 retval = -1;
    INT32 rc;

    *gotRequest = FALSE;

    qcom_fastrpc_put_le32(gInVa + 0u, gRevCtx);
    qcom_fastrpc_put_le32(gInVa + 4u, gRevResult);
    qcom_fastrpc_put_le32(gInVa + 8u, *outBlobLen);
    qcom_fastrpc_put_le32(gInVa + 12u, kOutBlobMax);

    args[0].pv = gInPa;
    args[0].len = kPrimBytes;
    args[1].pv = gInPa + kPrimBytes;
    args[1].len = *outBlobLen;
    args[2].pv = gOutPa;
    args[2].len = kPrimBytes;
    args[3].pv = gOutPa + kPrimBytes;
    args[3].len = kOutBlobMax;

    rc = FrInvoke(QCOM_FASTRPC_HANDLE_LISTENER, QCOM_FASTRPC_SC_LISTENER_NEXT2, args, 4u, 0u,
                  FALSE, &retval, nullptr);
    if (rc != DaguSlpiOk) return rc;

    /* FrInvoke invalidated the out window before returning, so prim_out and the request are
     * ours to read. */
    if (retval != 0) {
        /* "nothing to hand over yet" and a real decoder error are the same code here; the
         * counters show the rate, the loop keeps going because the DSP re-queues. */
        gStatus.next2Errors++;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "fastrpc: next2 retval=%d\n", (int)retval);
        /* No request was consumed, so the answer we already hold stays offered: dropping it
         * would lose a serviced call's output buffers. */
        return DaguSlpiOk;
    }

    gRevCtx = qcom_fastrpc_get_le32(gOutVa + 0u);
    {
        FrSlice in[kMaxRevBufs];
        DaguIoBufOut outs;
        UINT32 handle = qcom_fastrpc_get_le32(gOutVa + 4u);
        UINT32 sc = qcom_fastrpc_get_le32(gOutVa + 8u);
        UINT32 inLen = qcom_fastrpc_get_le32(gOutVa + 12u);
        UINT32 method = QCOM_FASTRPC_SC_METHOD(sc);
        UINT32 inCount = QCOM_FASTRPC_SC_INBUFS(sc);
        UINT32 outCount = QCOM_FASTRPC_SC_OUTBUFS(sc);
        UINT32 written = 0u;
        UINT32 result;

        frZero(in, sizeof(in));
        if (inLen > kOutBlobMax) {
            LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "fastrpc: next2 request %u B over the window\n",
                     (unsigned)inLen);
            *outBlobLen = 0u;
            return DaguSlpiOk;
        }

        dagu_iobuf_out_init(&outs, gInVa + kPrimBytes, kInBlobMax);
        gStatus.next2++;

        if (inCount > kMaxRevBufs ||
            dagu_iobuf_decode(gOutVa + kPrimBytes, inLen, inCount, in) == FALSE) {
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "fastrpc: next2 undecodable call handle=%u method=%u sc=0x%x in=%u "
                     "len=%u\n",
                     (unsigned)handle, (unsigned)method, (unsigned)sc, (unsigned)inCount,
                     (unsigned)inLen);
            result = frNote(kAeeBadParm);
            *outBlobLen = 0u;
        } else {
            /* QAIC/FastRPC encodes methods >= 31 with SC_METHOD(sc) == 31 as an escape sentinel
             * and stores the real 32-bit method ID in the first word of in[0] (apps_std_skel.c:
             * 31 stat, 32 ftrunc, 33 frename). Unpack it before dispatch, matching listener.c. */
            if (method == 31u) {
                if (inCount < 1u || !frHas(&in[0], 4u)) {
                    frShapeLog("extended_method", inCount, outCount, in);
                    result = frNote(kAeeBadParm);
                    *outBlobLen = 0u;
                } else {
                    method = frU32(&in[0], 0u);
                    result = FrServe(handle, method, sc, in, inCount, &outs, outCount, &written);
                    *outBlobLen = (written == outCount) ? outs.pos : 0u;
                }
            } else {
                result = FrServe(handle, method, sc, in, inCount, &outs, outCount, &written);
                *outBlobLen = (written == outCount) ? outs.pos : 0u;
            }
        }
        gRevResult = result;
        *gotRequest = TRUE;
    }
    return DaguSlpiOk;
}

/* ============================================================================================
 * 9. The worker thread
 * ============================================================================================ */

VOID FrFail(INT32 rc)
{
    gStatus.rc = rc;
    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_FAILED;
    LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: engine stopped rc=%d\n", (int)rc);
}

__attribute__((noinline)) VOID FrRun(VOID)
{
    UINT32 outBlobLen = 0u;
    INT32 rc;

    /* Step 1: the SLPI first (PAS 12 cold boot + the "IPCRTR" link), exactly like
     * DaguAudioLink.cpp:806-812 brings the ADSP up before it programs anything that talks to
     * it. This is the only step that can take 12 s. */
    rc = FrBoot();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }
    /* Step 2: the three compute context banks. */
    rc = FrSmmu();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }
    /* Step 3: the DMA pool. */
    rc = FrDma();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }
    /* Step 4: open "fastrpcglink-apps-dsp" on the live link (no PAS work here any more). */
    rc = FrGlink();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }
    /* Steps 5/6: attach to the sensor PD, open + register the default listener, init2. */
    rc = FrAttach();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }
    rc = FrOpen();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }
    rc = FrRegisterAndInit2();
    if (rc != DaguSlpiOk) {
        FrFail(rc);
        return;
    }

    /* Step 5: the reverse loop. Snapshot the bridge, then service one request per round. */
    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_SERVING;
    gStatus.rc = 0;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "fastrpc: listening on %s (apps_std served from DaguSlpiHexFs)\n",
             QCOM_FASTRPC_GLINK_CHANNEL);

    for (;;) {
        BOOL got = FALSE;

        if (__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) != 0u) break;
        rc = FrNext2(&outBlobLen, &got);
        if (rc != DaguSlpiOk) {
            if (__atomic_load_n(&gStop, __ATOMIC_ACQUIRE) != 0u) break;
            /* A timeout only means the DSP kept us waiting for work it never had. Any other rc
             * is the link telling us it is gone; either way the loop re-offers the same result,
             * which is exactly what the DSP's own protocol expects. */
            if (rc != DaguSlpiTimeout) {
                LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "fastrpc: next2 transport rc=%d\n", (int)rc);
                if (rc == DaguSlpiNoGlink) {
                    FrFail(rc);
                    return;
                }
            }
            IOSleep(kPollSleepMs);
            continue;
        }
        if (!got) IOSleep(kPollSleepMs);
    }

    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_STOPPED;
    /* The DSP may still owe us the reply of the next2 we walked away from, and a restarted
     * engine would read that stale reply as its own first answer. Refusing a restart for the
     * rest of the boot is the only honest option; the console line says why. */
    __atomic_store_n(&gDead, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "fastrpc: loop left (next2=%u opens=%u reads=%u writes=%u errs=%u)\n",
             (unsigned)gStatus.next2, (unsigned)gStatus.opens, (unsigned)gStatus.reads,
             (unsigned)gStatus.writes, (unsigned)gStatus.errs);
}

VOID FrThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)arg;
    (VOID)waitResult;

    (VOID)dagu_hexfs_init(&gHexFs);
    FrRun();

    if (gDma != nullptr) {
        gDma->complete();
        if (__atomic_load_n(&gDmaAssigned, __ATOMIC_ACQUIRE) == 0u) {
            gDma->release();
        } else {
            /* Leaked on purpose (see gDmaAssigned): freeing it would hand pages to the
             * allocator that the SSC's stage-2 mapping still points at. */
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "fastrpc: dma pool kept (assigned to the SSC, not returned to the OS)\n");
        }
        gDma = nullptr;
    }
    gMetaVa = nullptr;
    gInVa = nullptr;
    gOutVa = nullptr;
    gFastRpcChannel = nullptr;
    __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */
INT32 dagu_slpi_fastrpc_start(VOID)
{
    thread_t worker = THREAD_NULL;
    kern_return_t created;

    if (__atomic_load_n(&gDead, __ATOMIC_ACQUIRE) != 0u) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                  "fastrpc: a previous round left an unanswered invoke; restart needs a reboot\n");
        return DaguSlpiBusy;
    }
    if (__atomic_exchange_n(&gRunning, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguSlpiBusy;
    __atomic_store_n(&gStop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gChannelUp, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRspWait, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRspSeen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDmaAssigned, 0u, __ATOMIC_RELEASE);
    gStatus.stage = DAGU_SLPI_FASTRPC_STAGE_IDLE;
    gStatus.rc = 0;
    gStatus.up = 0u;
    gRevCtx = 0u;
    gRevResult = 0xFFFFFFFFu;
    gLogBudget = kLogBudget;

    created = kernel_thread_start(FrThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gRunning, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc: thread start failed rc=%d\n",
                  (INT32)created);
        return (INT32)created;
    }
    gThread = worker;
    thread_deallocate(worker);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: async FastRPC engine started\n");
    return DaguSlpiOk;
}

INT32 dagu_slpi_fastrpc_stop(VOID)
{
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) == 0u) return DaguSlpiOk;
    __atomic_store_n(&gStop, 1u, __ATOMIC_RELEASE);
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc: stop requested\n");
    return DaguSlpiOk;
}

BOOL dagu_slpi_fastrpc_busy(VOID)
{
    return (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE) != 0u) ? TRUE : FALSE;
}

INT32 dagu_slpi_fastrpc_get_status(DaguSlpiFastRpcStatus *out)
{
    if (out == 0) return DaguSlpiArgument;
    *out = gStatus;
    out->running = __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE);
    out->up = __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE);
    return DaguSlpiOk;
}

#endif /* DAGU_SLPI_KERNEL */
