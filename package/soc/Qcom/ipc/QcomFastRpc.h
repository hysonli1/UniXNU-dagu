/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* FastRPC over GLINK: the remote-invocation wire format the SLPI sensor DSP's FastRPC sink
 * speaks on the "fastrpcglink-apps-dsp" channel (S3-FastRPC Wave 1A).
 *
 * Why this file exists: the sensor DSP's Sensors protection domain is not reachable through
 * the SEE/QRTR path alone. Bringing a sensor PD up needs FastRPC's own control traffic --
 * INIT_ATTACH_SNS to the sensor PD, a REMOTECTL_OPEN handshake, and the reverse-RPC
 * listener that lets the DSP call *back* into apps_std for its configuration files
 * (/vendor/etc/sensors/config/, /mnt/vendor/persist/sensors/registry/). Every one of those
 * is a 40-byte `smq_msg` written into a 100-byte GLINK intent; the reply is a 12-byte
 * `smq_invoke_rsp`, extended to 24 bytes (`rspv2`) once the DSP is v2-capable. Getting one
 * byte offset wrong does not fail loudly -- the DSP answers with a bare EINVAL, or nothing.
 *
 * So this header is only the wire format, frozen byte for byte from the S3-FastRPC research
 * and pinned by a golden frame in the host test:
 *
 *   struct smq_msg (QCOM_FASTRPC_MSG_BYTES = 40), little-endian, NO compiler padding relied
 *   on -- every field is written and read bytewise so an arm64 build, a packed struct and a
 *   C11 host test all agree:
 *
 *      +0   u32  pid           host pid the DSP reports/logs
 *      +4   u32  tid           host tid (same role)
 *      +8   u64  ctx           the 36-bit user context: QCOM_FASTRPC_CTX(pdIndex, pd)
 *     +16   u32  handle        our static/local handle (REMOTECTL, PROCESS_GROUP, ...)
 *     +20   u32  sc            the packed "sc" word: method + buffer/handle counts
 *     +24   u64  addr          device (IOVA) address of the metadata block
 *     +32   u64  size          bytes of metadata (page-aligned, see build_meta)
 *
 *   struct smq_invoke_rsp (QCOM_FASTRPC_RSP_V1_BYTES = 12; 16 when padded):
 *      +0   u64  ctx
 *      +8   i32  retval        0 = success; negative DSP errno otherwise
 *
 *   struct rspv2 (QCOM_FASTRPC_RSP_V2_BYTES = 24): the same two fields, then
 *     +12   u32  flags
 *     +16   u32  early_wake_time
 *     +20   u32  version       == 2 for a real v2 reply
 *   The version word doubles as the discriminator: a 24-byte reply whose +20 is not 2 is a
 *   v1 reply that merely got padded, so the decoder falls back instead of inventing flags.
 *
 * The metadata block (qcom_fastrpc_build_meta) is three consecutive arrays, frozen from the
 * DSP sink's own `struct fastrpc_invoke_args` walk (fastrpc.c:1055-1090):
 *
 *   remote_arg[nscalars]   16 B each: { u64 pv = device address, u64 len = bytes }
 *   invoke_buf[nscalars]    8 B each: { u32 num = 1 if len != 0 else 0, u32 pgidx }
 *   phy_page[npages]       16 B each: { u64 addr page-aligned, u64 size page-rounded }
 *
 *   npages counts only the buffers with len != 0, in argument order, and pgidx is that
 *   buffer's index -- a zero-length argument consumes a remote_arg and an invoke_buf entry
 *   with num = 0, pgidx = 0, and contributes no phy_page entry at all. A buffer that is not
 *   page aligned gets ONE entry covering every page it touches:
 *   addr = pv & ~0xFFF, size = ((pv & 0xFFF) + len + 0xFFF) & ~0xFFF. Bytes past the
 *   returned used count are left untouched, so a caller may pool the block across sends.
 *
 * Channel geometry is the device tree's, not a guess: fdt.dts:7117-7121 (adsp) /
 * 7147-7151 (slpi) / 7176-7180 (cdsp) declare qcom,intents = <0x64 0x40> for
 * "fastrpcglink-apps-dsp" -- 64 receive intents of 100 bytes. That is why QcomGlink.h's
 * local intent ceiling is 72 (see QCOM_FASTRPC_INTENT_COUNT below), and why a message that
 * does not fit 100 bytes must be sent as the metadata *pointer* it is, not inline.
 *
 * The SLPI compute context banks are fdt.dts:7532-7557: compute-cb13/cb14/cb15 with
 * label "sdsprpc-smd" at stream IDs 0x541/0x542/0x543 (mask 0, bypass). They are declared
 * in package/core/Board/DaguSmmuMap.h so QcomAppsSmmu can install them.
 *
 * Only types.h is included: no IOKit, no libc, no floating point (the kernel builds with
 * -mgeneral-regs-only), no allocation, no globals, no static constructors. Every entry
 * point is `static inline` and C99/C++11 clean, so the same header compiles into a kernel C
 * unit and drives the host test unchanged. */
#ifndef QCOM_FASTRPC_H
#define QCOM_FASTRPC_H

#include "types.h"

/* types.h deliberately does not define TRUE/FALSE (EDK2 and IOKit both bring their own). The
 * guards below let this header sit next to either without a redefinition, exactly as
 * QcomTlmm.h / QcomClk.h / DaguSmmuMap.h do. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. Channel geometry (fdt.dts:7117-7121, 7147-7151, 7176-7180)
 * ============================================================================================ */

/* The GLINK channel every FastRPC client opens; the name is identical on ADSP, SLPI and CDSP. */
#define QCOM_FASTRPC_GLINK_CHANNEL "fastrpcglink-apps-dsp"

/* qcom,intents = <0x64 0x40>: 64 intents of 100 bytes each. One smq_msg (40 B) + its 12/24 B
 * reply both fit; anything larger travels as metadata behind a device address. */
#define QCOM_FASTRPC_INTENT_BYTES      0x64u
#define QCOM_FASTRPC_INTENT_COUNT      0x40u

/* FastRPC domain IDs (the `domain` cell of the DT compute context). SLPI is SDSP (2) and its
 * GLINK node is remote-pid 3 (fdt.dts:7135-7137, label "slpi"); CDSP is 3. */
#define QCOM_FASTRPC_DOMAIN_ADSP       0u
#define QCOM_FASTRPC_DOMAIN_SDSP       2u
#define QCOM_FASTRPC_DOMAIN_CDSP       3u

/* The Sensors protection domain inside the SLPI image ("sensorspd"): the PD index the ctx
 * word packs, and the PD whose INIT_ATTACH_SNS brings the sensor services up. */
#define QCOM_FASTRPC_PD_SENSORS        2u

/* Statically assigned local handles. 0..3 are the four every FastRPC client creates before
 * the DSP reports anything back; user handles start above them. */
#define QCOM_FASTRPC_HANDLE_REMOTECTL     0u
#define QCOM_FASTRPC_HANDLE_PROCESS_GROUP 1u
#define QCOM_FASTRPC_HANDLE_DSP_UTILS     2u
#define QCOM_FASTRPC_HANDLE_LISTENER      3u

/* Reverse-RPC handles: the DSP calls back into us on these, so they live in the disjoint
 * reverse namespace rather than continuing the local numbering. */
#define QCOM_FASTRPC_REV_REMOTECTL       0u
#define QCOM_FASTRPC_REV_APPS_STD        1u
#define QCOM_FASTRPC_REV_APPS_MEM        2u

/* ============================================================================================
 * 2. The packed "sc" word
 *
 * sc is one 32-bit word carrying everything the DSP needs to unmarshal the call:
 *
 *   [31:29] attr        0 for a normal invocation
 *   [28:24] method      the method index inside the handle
 *   [23:16] inBufs      number of input buffers (remote_arg entries)
 *   [15:8]  outBufs     number of output buffers
 *   [7:4]   inHandles   number of input handles
 *   [3:0]   outHandles  number of output handles
 *
 * inBufs/outBufs are counts, not sizes: the DSP walks that many 16-byte remote_arg entries in
 * the metadata block, which is why nscalars MUST equal SC_INBUFS + SC_OUTBUFS.
 * ============================================================================================ */

#define QCOM_FASTRPC_SC_MAKEX(attr, method, in, out, oin, oout)                       \
    (((((UINT32)(attr)) & 0x7u) << 29) | ((((UINT32)(method)) & 0x1Fu) << 24) |       \
     ((((UINT32)(in)) & 0xFFu) << 16) | ((((UINT32)(out)) & 0xFFu) << 8) |            \
     ((((UINT32)(oin)) & 0xFu) << 4) | (((UINT32)(oout)) & 0xFu))

#define QCOM_FASTRPC_SC_MAKE(method, in, out)                                         \
    QCOM_FASTRPC_SC_MAKEX(0u, method, in, out, 0u, 0u)

#define QCOM_FASTRPC_SC_ATTR(sc)        (((UINT32)(sc) >> 29) & 0x7u)
#define QCOM_FASTRPC_SC_METHOD(sc)      (((UINT32)(sc) >> 24) & 0x1Fu)
#define QCOM_FASTRPC_SC_INBUFS(sc)      (((UINT32)(sc) >> 16) & 0xFFu)
#define QCOM_FASTRPC_SC_OUTBUFS(sc)     (((UINT32)(sc) >> 8) & 0xFFu)
#define QCOM_FASTRPC_SC_INHANDLES(sc)   (((UINT32)(sc) >> 4) & 0xFu)
#define QCOM_FASTRPC_SC_OUTHANDLES(sc)  ((UINT32)(sc) & 0xFu)
#define QCOM_FASTRPC_SC_TOTAL_BUFS(sc)                                                \
    (QCOM_FASTRPC_SC_INBUFS(sc) + QCOM_FASTRPC_SC_OUTBUFS(sc))

/* Frozen scs of the three invocations the Sensors PD handshake needs.
 *
 *   INIT_ATTACH_SNS = 0x00010000  = SC_MAKE(0, 1, 0): method 0, one in-buffer (the sensor PD
 *                     attach argument), no out-buffer. Sent on HANDLE_PROCESS_GROUP, which is
 *                     what makes the DSP bring the sensors PD up rather than a bare handle.
 *   REMOTECTL_OPEN  = SC_MAKE(0, 2, 1) = 0x00020100: method 0, two in-buffers (the remote
 *                     service name and its open argument) and one out-buffer (the DSP-side
 *                     handle the reply fills). The 1 out-buffer is load-bearing: with 0 the
 *                     DSP has nowhere to write the handle and answers with an empty reply.
 *   LISTENER_INIT2  = SC_MAKE(3, 0, 0) = 0x03000000: method 3, no buffers -- "start the
 *                     reverse-RPC listener", which is what lets the DSP call apps_std.
 *   LISTENER_NEXT2  = SC_MAKE(4, 2, 2) = 0x04020200: method 4, two in/two out buffers --
 *                     "fetch the next queued reverse-RPC request" plus its result slot.
 *
 * Nothing above is a constant to be re-derived at runtime; the host test pins the exact hex
 * so a silent edit to SC_MAKE cannot renumber them. */
#define QCOM_FASTRPC_SC_INIT_ATTACH_SNS  0x00010000u
#define QCOM_FASTRPC_SC_REMOTECTL_OPEN   QCOM_FASTRPC_SC_MAKE(0u, 2u, 1u)
#define QCOM_FASTRPC_SC_LISTENER_INIT2   QCOM_FASTRPC_SC_MAKE(3u, 0u, 0u)
#define QCOM_FASTRPC_SC_LISTENER_NEXT2   QCOM_FASTRPC_SC_MAKE(4u, 2u, 2u)

/* The user context: 8 bits of PD index above 4 bits of protection-domain number. */
#define QCOM_FASTRPC_CTX(index, pd)                                                   \
    (((((UINT64)(index)) & 0xFFULL) << 4) | (((UINT64)(pd)) & 0xFULL))

/* ============================================================================================
 * 3. Frame sizes & field offsets
 * ============================================================================================ */

#define QCOM_FASTRPC_MSG_BYTES      40u
#define QCOM_FASTRPC_RSP_V1_BYTES   12u   /* struct smq_invoke_rsp, spelled out          */
#define QCOM_FASTRPC_RSP_V2_BYTES   24u   /* + flags / early_wake_time / version           */
#define QCOM_FASTRPC_PAGE_BYTES     4096u

#define QCOM_FASTRPC_MSG_OFF_PID     0u
#define QCOM_FASTRPC_MSG_OFF_TID     4u
#define QCOM_FASTRPC_MSG_OFF_CTX     8u
#define QCOM_FASTRPC_MSG_OFF_HANDLE  16u
#define QCOM_FASTRPC_MSG_OFF_SC      20u
#define QCOM_FASTRPC_MSG_OFF_ADDR    24u
#define QCOM_FASTRPC_MSG_OFF_SIZE    32u

#define QCOM_FASTRPC_RSP_OFF_CTX          0u
#define QCOM_FASTRPC_RSP_OFF_RETVAL       8u
#define QCOM_FASTRPC_RSP_OFF_FLAGS        12u
#define QCOM_FASTRPC_RSP_OFF_EARLY_WAKE   16u
#define QCOM_FASTRPC_RSP_OFF_VERSION      20u

/* The version word rspv2 carries at +20; any other value means "this is a padded v1 reply". */
#define QCOM_FASTRPC_RSP_V2_VERSION  2u

/* Metadata block entry widths (fastrpc.c:1055-1090). */
#define QCOM_FASTRPC_REMOTE_ARG_BYTES  16u   /* { u64 pv, u64 len }   */
#define QCOM_FASTRPC_INVOKE_BUF_BYTES   8u   /* { u32 num, u32 pgidx } */
#define QCOM_FASTRPC_PHY_PAGE_BYTES    16u   /* { u64 addr, u64 size } */

/* Every buffer address a FastRPC call carries is a device (IOVA) address below 4 GiB: the
 * DSP's 32-bit iommu-dma-addr-pool window is the only place it can translate. */
#define QCOM_FASTRPC_PV_LIMIT          0x100000000ULL

/* The pool fdt.dts:7532-7557 declares for every compute-cb: qcom,iommu-dma-addr-pool =
 * <0x80000000 0x78000000>, i.e. [0x80000000, 0xF8000000). Addresses outside it translate to
 * nothing and fault the DSP, so a caller checks before handing a buffer over. */
#define QCOM_FASTRPC_IOVA_POOL_BASE    0x80000000ULL
#define QCOM_FASTRPC_IOVA_POOL_SIZE    0x78000000ULL
#define QCOM_FASTRPC_IOVA_POOL_LIMIT   (QCOM_FASTRPC_IOVA_POOL_BASE + QCOM_FASTRPC_IOVA_POOL_SIZE)

/* ============================================================================================
 * 4. Wire helpers (bytewise little-endian; no struct padding assumption, no unaligned cast)
 * ============================================================================================ */

static inline UINT16 qcom_fastrpc_get_le16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static inline UINT32 qcom_fastrpc_get_le32(const UINT8 *p)
{
    return (UINT32)qcom_fastrpc_get_le16(p) |
           ((UINT32)qcom_fastrpc_get_le16(p + 2) << 16);
}

static inline UINT64 qcom_fastrpc_get_le64(const UINT8 *p)
{
    return (UINT64)qcom_fastrpc_get_le32(p) |
           ((UINT64)qcom_fastrpc_get_le32(p + 4) << 32);
}

static inline VOID qcom_fastrpc_put_le16(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static inline VOID qcom_fastrpc_put_le32(UINT8 *p, UINT32 v)
{
    qcom_fastrpc_put_le16(p, v & 0xFFFFu);
    qcom_fastrpc_put_le16(p + 2, (v >> 16) & 0xFFFFu);
}

static inline VOID qcom_fastrpc_put_le64(UINT8 *p, UINT64 v)
{
    qcom_fastrpc_put_le32(p, (UINT32)(v & 0xFFFFFFFFULL));
    qcom_fastrpc_put_le32(p + 4, (UINT32)((v >> 32) & 0xFFFFFFFFULL));
}

/* ============================================================================================
 * 5. Error codes (negative, so a successful call can return its byte count)
 * ============================================================================================ */

enum {
    QcomFastRpcOk = 0,
    QcomFastRpcArgument = -1,  /* null pointer, bad count, out-of-window address */
    QcomFastRpcNoSpace = -2,   /* the caller's buffer cannot hold the frame/block */
    QcomFastRpcBadFrame = -3,  /* fewer bytes than the frame header needs */
};

/* ============================================================================================
 * 6. struct smq_msg -- one invocation
 * ============================================================================================ */

typedef struct QcomFastRpcMsg {
    UINT32 pid;
    UINT32 tid;
    UINT64 ctx;
    UINT32 handle;
    UINT32 sc;
    UINT64 addr;   /* device address of the metadata block built by build_meta */
    UINT64 size;   /* its page-aligned size (build_meta's metaPageSizeOut)      */
} QcomFastRpcMsg;

/* Writes the 40 bytes of `msg` into out40. Returns QCOM_FASTRPC_MSG_BYTES, or a negative
 * QcomFastRpc error. */
static inline INT32 qcom_fastrpc_encode_msg(UINT8 *out40, UINTN cap, const QcomFastRpcMsg *msg)
{
    if (out40 == 0 || msg == 0) return QcomFastRpcArgument;
    if (cap < QCOM_FASTRPC_MSG_BYTES) return QcomFastRpcNoSpace;

    qcom_fastrpc_put_le32(out40 + QCOM_FASTRPC_MSG_OFF_PID, msg->pid);
    qcom_fastrpc_put_le32(out40 + QCOM_FASTRPC_MSG_OFF_TID, msg->tid);
    qcom_fastrpc_put_le64(out40 + QCOM_FASTRPC_MSG_OFF_CTX, msg->ctx);
    qcom_fastrpc_put_le32(out40 + QCOM_FASTRPC_MSG_OFF_HANDLE, msg->handle);
    qcom_fastrpc_put_le32(out40 + QCOM_FASTRPC_MSG_OFF_SC, msg->sc);
    qcom_fastrpc_put_le64(out40 + QCOM_FASTRPC_MSG_OFF_ADDR, msg->addr);
    qcom_fastrpc_put_le64(out40 + QCOM_FASTRPC_MSG_OFF_SIZE, msg->size);
    return (INT32)QCOM_FASTRPC_MSG_BYTES;
}

/* Reads one 40-byte invocation. Returns QCOM_FASTRPC_MSG_BYTES, or a negative error; `out`
 * is only written once the length has been validated. */
static inline INT32 qcom_fastrpc_decode_msg(const UINT8 *buf, UINTN len, QcomFastRpcMsg *out)
{
    if (buf == 0 || out == 0) return QcomFastRpcArgument;
    if (len < QCOM_FASTRPC_MSG_BYTES) return QcomFastRpcBadFrame;

    out->pid = qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_MSG_OFF_PID);
    out->tid = qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_MSG_OFF_TID);
    out->ctx = qcom_fastrpc_get_le64(buf + QCOM_FASTRPC_MSG_OFF_CTX);
    out->handle = qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_MSG_OFF_HANDLE);
    out->sc = qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_MSG_OFF_SC);
    out->addr = qcom_fastrpc_get_le64(buf + QCOM_FASTRPC_MSG_OFF_ADDR);
    out->size = qcom_fastrpc_get_le64(buf + QCOM_FASTRPC_MSG_OFF_SIZE);
    return (INT32)QCOM_FASTRPC_MSG_BYTES;
}

/* ============================================================================================
 * 7. smq_invoke_rsp / rspv2 -- one reply
 * ============================================================================================ */

typedef struct QcomFastRpcRsp {
    UINT64 ctx;
    INT32  retval;
    BOOL   isV2;          /* the reply carried the 24-byte v2 tail */
    UINT32 flags;         /* v2 only */
    UINT32 earlyWakeTime; /* v2 only */
    UINT32 version;       /* v2 only, 2 */
} QcomFastRpcRsp;

/* Decodes a 12-byte v1 reply, a padded 16-byte one, or a 24-byte rspv2. `out->isV2` is the
 * only thing a caller needs to branch on; the v2 fields stay 0 on a v1 reply. */
static inline INT32 qcom_fastrpc_decode_rsp(const UINT8 *buf, UINTN len, QcomFastRpcRsp *out)
{
    if (buf == 0 || out == 0) return QcomFastRpcArgument;
    if (len < QCOM_FASTRPC_RSP_V1_BYTES) return QcomFastRpcBadFrame;

    out->ctx = qcom_fastrpc_get_le64(buf + QCOM_FASTRPC_RSP_OFF_CTX);
    out->retval = (INT32)qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_RSP_OFF_RETVAL);
    out->isV2 = FALSE;
    out->flags = 0u;
    out->earlyWakeTime = 0u;
    out->version = 0u;

    /* A v1 reply padded to 12/16 bytes has nothing at +20; only read it when it is there and
     * only trust it when it says "2". Anything else is a v1 reply with padding. */
    if (len >= QCOM_FASTRPC_RSP_V2_BYTES) {
        const UINT32 version = qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_RSP_OFF_VERSION);
        if (version == QCOM_FASTRPC_RSP_V2_VERSION) {
            out->isV2 = TRUE;
            out->flags = qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_RSP_OFF_FLAGS);
            out->earlyWakeTime =
                qcom_fastrpc_get_le32(buf + QCOM_FASTRPC_RSP_OFF_EARLY_WAKE);
            out->version = version;
        }
    }
    return (INT32)QCOM_FASTRPC_RSP_V1_BYTES;
}

/* ============================================================================================
 * 8. Metadata block: remote_arg[] + invoke_buf[] + phy_page[]
 * ============================================================================================ */

/* One argument: `pv` is the buffer's device (IOVA) address, `len` its byte count. A
 * zero-length argument is a real, addressable (possibly NULL pv) output slot the DSP may
 * fill -- it is skipped in phy_page, not dropped from remote_arg[]. */
typedef struct QcomFastRpcArg {
    UINT64 pv;
    UINT64 len;
} QcomFastRpcArg;

/* The worst-case block size: every argument non-empty, so every argument has a phy_page. */
static inline UINTN qcom_fastrpc_meta_bytes(UINT32 nscalars)
{
    return (UINTN)nscalars * (UINTN)(QCOM_FASTRPC_REMOTE_ARG_BYTES +
                                     QCOM_FASTRPC_INVOKE_BUF_BYTES +
                                     QCOM_FASTRPC_PHY_PAGE_BYTES);
}

/* Packs the three consecutive arrays for `nscalars` arguments into metaBuf.
 *
 * Returns the number of bytes actually occupied (the phy_page array only holds npages
 * entries), or a negative QcomFastRpc error. On error nothing is written, so a rejected
 * block never leaves a half-built table behind.
 *
 * metaPageSizeOut receives AlignUp(used, 4096), never 0 (a zero-argument call still needs one
 * page) -- that is the value QcomFastRpcMsg.size carries. */
static inline INT32 qcom_fastrpc_build_meta(UINT8 *metaBuf, UINTN metaCap,
                                            const QcomFastRpcArg *args, UINT32 nscalars,
                                            UINT64 *metaPageSizeOut)
{
    const UINTN remoteOff = 0u;
    const UINTN invokeOff = (UINTN)nscalars * (UINTN)QCOM_FASTRPC_REMOTE_ARG_BYTES;
    const UINTN pageOff = invokeOff + (UINTN)nscalars * (UINTN)QCOM_FASTRPC_INVOKE_BUF_BYTES;
    UINT32 i;
    UINT32 npages = 0u;
    UINTN used;

    if (metaPageSizeOut != 0) *metaPageSizeOut = 0ULL;
    if (metaBuf == 0 || metaPageSizeOut == 0) return QcomFastRpcArgument;
    if (nscalars != 0u && args == 0) return QcomFastRpcArgument;
    if (metaCap < qcom_fastrpc_meta_bytes(nscalars)) return QcomFastRpcNoSpace;

    /* Validate every non-empty buffer first: an address that cannot translate must fail the
     * whole block, and it must fail before a single byte of the caller's buffer changes. */
    for (i = 0u; i < nscalars; ++i) {
        if (args[i].len == 0ULL) continue;
        if (args[i].pv >= QCOM_FASTRPC_PV_LIMIT) return QcomFastRpcArgument;
    }

    for (i = 0u; i < nscalars; ++i) {
        const UINTN remote = remoteOff + (UINTN)i * (UINTN)QCOM_FASTRPC_REMOTE_ARG_BYTES;
        const UINTN invoke = invokeOff + (UINTN)i * (UINTN)QCOM_FASTRPC_INVOKE_BUF_BYTES;

        qcom_fastrpc_put_le64(metaBuf + remote, args[i].pv);
        qcom_fastrpc_put_le64(metaBuf + remote + 8u, args[i].len);

        if (args[i].len == 0ULL) {
            /* Empty slot: no page, and pgidx 0 rather than a stale cursor. */
            qcom_fastrpc_put_le32(metaBuf + invoke, 0u);
            qcom_fastrpc_put_le32(metaBuf + invoke + 4u, 0u);
            continue;
        }

        qcom_fastrpc_put_le32(metaBuf + invoke, 1u);
        qcom_fastrpc_put_le32(metaBuf + invoke + 4u, npages);

        {
            UINT8 *page = metaBuf + pageOff + (UINTN)npages * (UINTN)QCOM_FASTRPC_PHY_PAGE_BYTES;
            const UINT64 addr = args[i].pv & ~(UINT64)(QCOM_FASTRPC_PAGE_BYTES - 1u);
            const UINT64 span = (args[i].pv & (UINT64)(QCOM_FASTRPC_PAGE_BYTES - 1u)) +
                                args[i].len;
            const UINT64 size = AlignUp(span, (UINT64)QCOM_FASTRPC_PAGE_BYTES);
            qcom_fastrpc_put_le64(page, addr);
            qcom_fastrpc_put_le64(page + 8u, size);
        }
        npages++;
    }

    used = pageOff + (UINTN)npages * (UINTN)QCOM_FASTRPC_PHY_PAGE_BYTES;
    *metaPageSizeOut = AlignUp((UINT64)used, (UINT64)QCOM_FASTRPC_PAGE_BYTES);
    if (*metaPageSizeOut == 0ULL) *metaPageSizeOut = (UINT64)QCOM_FASTRPC_PAGE_BYTES;
    return (INT32)used;
}

/* The [0x80000000, 0xF8000000) window the compute-cb nodes advertise. TRUE when the whole
 * [pa, pa + len) run is inside it; a caller uses this before handing a buffer to the DSP. */
static inline BOOL qcom_fastrpc_pa_in_iova_pool(UINT64 pa, UINT64 len)
{
    if (pa < QCOM_FASTRPC_IOVA_POOL_BASE) return FALSE;
    if (pa >= QCOM_FASTRPC_IOVA_POOL_LIMIT) return FALSE;
    return (len <= (QCOM_FASTRPC_IOVA_POOL_LIMIT - pa)) ? TRUE : FALSE;
}

/* ============================================================================================
 * 9. Generic invocation spec: any (handle, sc, args) triple
 *
 * The three frozen scs above are the handshake this board needs today; a caller that wants a
 * different method (a DSP-side process spawn, a memmap, the second half of a reverse-RPC
 * exchange) builds the same 40-byte message from its own (handle, sc, args), and the spec
 * checks its own consistency rather than hardcoding one method.
 * ============================================================================================ */

#define QCOM_FASTRPC_MAX_ARGS 12u

typedef struct QcomFastRpcInvokeSpec {
    UINT32 pid;
    UINT32 tid;
    UINT64 ctx;
    UINT32 handle;
    UINT32 sc;
    UINT32 nargs;                            /* MUST equal SC_TOTAL_BUFS(sc) */
    QcomFastRpcArg args[QCOM_FASTRPC_MAX_ARGS];
} QcomFastRpcInvokeSpec;

/* TRUE when the argument count agrees with what `sc` promises the DSP it will walk. A spec
 * that fails this would make the sink read past the metadata block. */
static inline BOOL qcom_fastrpc_spec_valid(const QcomFastRpcInvokeSpec *spec)
{
    if (spec == 0) return FALSE;
    if (spec->nargs > QCOM_FASTRPC_MAX_ARGS) return FALSE;
    return (spec->nargs == QCOM_FASTRPC_SC_TOTAL_BUFS(spec->sc)) ? TRUE : FALSE;
}

/* Turns a validated spec plus the metadata block's device address/size into the 40-byte
 * message that carries it. Returns QcomFastRpcOk or a negative error. */
static inline INT32 qcom_fastrpc_spec_msg(const QcomFastRpcInvokeSpec *spec, UINT64 metaAddr,
                                          UINT64 metaSize, QcomFastRpcMsg *out)
{
    if (out == 0) return QcomFastRpcArgument;
    if (qcom_fastrpc_spec_valid(spec) == FALSE) return QcomFastRpcArgument;
    if (metaAddr >= QCOM_FASTRPC_IOVA_POOL_LIMIT) return QcomFastRpcArgument;
    if (metaSize == 0ULL ||
        (metaSize & (UINT64)(QCOM_FASTRPC_PAGE_BYTES - 1u)) != 0ULL) {
        return QcomFastRpcArgument;
    }

    out->pid = spec->pid;
    out->tid = spec->tid;
    out->ctx = spec->ctx;
    out->handle = spec->handle;
    out->sc = spec->sc;
    out->addr = metaAddr;
    out->size = metaSize;
    return QcomFastRpcOk;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* QCOM_FASTRPC_H */
