/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内核 runtime sysctl 出口实现（见 HwMonSysctl.h）。 */
#include "HwMonSysctl.h"

#if !defined(KERNEL) || defined(HW_MONITOR_HOST_TEST)

/* host / 非内核构建：没有 BSD sysctl 层，入口是空实现（调用方无需分支）。 */
extern "C" VOID hw_mon_sysctl_init(VOID) {}

#else

#include <sys/errno.h>
#include <sys/sysctl.h>

#include "../HWMonitor.h"
#include "../core/HwMonRegistry.h"
#include "../core/HwMonText.h"
#include "HwMonConsole.h"

SYSCTL_DECL(_kern); /* `kern` 节点的子链表，五个 oid 挂在它下面 */

namespace {

constexpr UINTN kOutCap = 64u * 1024u; /* 单次读写上限：防大缓冲 */
constexpr UINTN kArgCap = 64u;
constexpr UINTN kOidCount = 5u;

CHAR8 gOutBuf[kOutCap];
UINT32 gBusy;
UINT32 gState; /* 0=未注册 1=注册中 2=已注册 */
struct sysctl_oid gOid[kOidCount];

BOOL Acquire(VOID)
{
    return __atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) == 0u;
}

VOID Release(VOID)
{
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
}

/* 从 newptr 拷一个字符串参数，去掉尾部 NUL/空白/换行。返回 errno（0 = OK）。 */
int ReadStringArg(struct sysctl_req *req, CHAR8 *dst, UINTN cap)
{
    if (req->newlen < req->newidx) return EINVAL;
    const UINTN len = static_cast<UINTN>(req->newlen - req->newidx);
    if (len == 0u) {
        dst[0] = '\0';
        return 0;
    }
    if (len >= cap) return EINVAL;
    const int error = SYSCTL_IN(req, dst, len);
    if (error != 0) return error;
    dst[len] = '\0';
    UINTN tail = len;
    while (tail > 0u) {
        const CHAR8 c = dst[tail - 1u];
        if (c != '\0' && c != '\n' && c != '\r' && c != ' ' && c != '\t') break;
        dst[--tail] = '\0';
    }
    return 0;
}

/* `kern.hw_mon_list`：只读节点目录。 */
int HwMonListHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;
    if (req->newptr != 0) return EPERM;
    if (!Acquire()) return EBUSY;
    const UINTN len = hw_mon_list(nullptr, gOutBuf, kOutCap);
    const int error = SYSCTL_OUT(req, gOutBuf, len);
    Release();
    return error;
}

/* `kern.hw_mon_read`：newptr 带过滤 query（"gpu." 之类），否则全量。 */
int HwMonReadHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;

    CHAR8 query[kArgCap];
    query[0] = '\0';
    if (req->newptr != 0) {
        const int error = ReadStringArg(req, query, sizeof(query));
        if (error != 0) return error;
    }

    if (!Acquire()) return EBUSY;
    const UINTN len = hw_mon_read((query[0] != '\0') ? query : nullptr, gOutBuf, kOutCap);
    const int error = SYSCTL_OUT(req, gOutBuf, len);
    Release();
    return error;
}

/* `kern.hw_mon_log`：首行 "next=… lost=… len=… source=…\n"，随后是日志正文。 */
int HwMonLogHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;

    CHAR8 args[kArgCap];
    args[0] = '\0';
    if (req->newptr != 0) {
        const int error = ReadStringArg(req, args, sizeof(args));
        if (error != 0) return error;
    }

    CHAR8 source[HW_MON_MAX_NAME];
    UINT64 cursor = HW_MON_LOG_CURSOR_TAIL;
    UINTN maxLen = 8192u;
    if (hw_mon_parse_log_args(args, source, sizeof(source), &cursor, &maxLen) != HW_MON_OK) {
        return EINVAL;
    }

    if (!Acquire()) return EBUSY;
    UINT64 next = 0u;
    UINT64 lost = 0u;
    UINTN got = 0u;
    const UINTN bodyCap = (maxLen < kOutCap - 128u) ? maxLen : (kOutCap - 128u);
    const INT32 rc = hw_mon_log_read(source, cursor, gOutBuf, bodyCap, &next, &lost, &got);
    if (rc == HW_MON_ENOENT) {
        Release();
        return ENOENT;
    }
    if (rc == HW_MON_ENODEV) {
        Release();
        return ENXIO; /* 环还没起来：与"没有这个源"区分开 */
    }
    if (rc != HW_MON_OK) {
        Release();
        return EIO;
    }

    CHAR8 header[96];
    UINTN hp = HwMonAppendText(header, sizeof(header), 0u, "next=");
    hp = HwMonAppendU64(header, sizeof(header), hp, next);
    hp = HwMonAppendText(header, sizeof(header), hp, " lost=");
    hp = HwMonAppendU64(header, sizeof(header), hp, lost);
    hp = HwMonAppendText(header, sizeof(header), hp, " len=");
    hp = HwMonAppendU64(header, sizeof(header), hp, static_cast<UINT64>(got));
    hp = HwMonAppendText(header, sizeof(header), hp, " source=");
    hp = HwMonAppendText(header, sizeof(header), hp, source);
    hp = HwMonAppendChar(header, sizeof(header), hp, '\n');

    int error = SYSCTL_OUT(req, header, hp);
    if (error == 0) error = SYSCTL_OUT(req, gOutBuf, got);
    Release();
    return error;
}

/* 把 "path value" 拆成两段（第一段不含空白，第二段取余下并去掉首部空白）。 */
BOOL SplitPair(const CHAR8 *src, CHAR8 *first, UINTN firstCap, const CHAR8 **rest)
{
    if (src == nullptr || first == nullptr || rest == nullptr) return false;
    UINTN n = 0u;
    while (src[n] != '\0' && src[n] != ' ' && src[n] != '\t') ++n;
    if (n == 0u || n >= firstCap) return false;
    for (UINTN i = 0; i < n; ++i) first[i] = src[i];
    first[n] = '\0';
    const CHAR8 *tail = src + n;
    while (*tail == ' ' || *tail == '\t') ++tail;
    *rest = tail;
    return *tail != '\0';
}

/* `kern.hw_mon_write`：写 "<path> <value>"，失败返回对应 errno。 */
int HwMonWriteHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;
    if (req->newptr == 0) return SYSCTL_OUT(req, "", 0); /* 只写节点，读是空 */

    CHAR8 args[kArgCap];
    args[0] = '\0';
    const int error = ReadStringArg(req, args, sizeof(args));
    if (error != 0) return error;

    CHAR8 path[HW_MON_MAX_PATH + 16u];
    const CHAR8 *value = nullptr;
    if (!SplitPair(args, path, sizeof(path), &value)) return EINVAL;

    const INT32 rc = hw_mon_write(path, value, HwMonStrLen(value));
    return (rc < 0) ? -rc : 0; /* 负 errno -> 正 errno，本 XNU 的 handler 约定 */
}

/* `kern.hw_mon_mask`：读 = 全部 group 掩码；写 = "<group|all> <hex|dec>"。 */
int HwMonMaskHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (VOID)oidp;
    (VOID)arg1;
    (VOID)arg2;

    if (req->newptr != 0) {
        CHAR8 args[kArgCap];
        args[0] = '\0';
        const int error = ReadStringArg(req, args, sizeof(args));
        if (error != 0) return error;

        CHAR8 name[32];
        const CHAR8 *value = nullptr;
        if (!SplitPair(args, name, sizeof(name), &value)) return EINVAL;
        UINT64 mask = 0u;
        if (!HwMonParseU64(value, &mask)) return EINVAL;
        return hw_mon_set_mask(name, static_cast<UINT32>(mask)) ? 0 : ENOSPC;
    }

    if (!Acquire()) return EBUSY;
    const UINTN len = hw_mon_format_masks(gOutBuf, kOutCap);
    const int error = SYSCTL_OUT(req, gOutBuf, len);
    Release();
    return error;
}

VOID ZeroOid(struct sysctl_oid *o)
{
    CHAR8 *bytes = reinterpret_cast<CHAR8 *>(o);
    for (UINTN i = 0; i < sizeof(*o); ++i) bytes[i] = '\0';
}

/* 五个 oid 共用同一份字段约定：CTLFLAG_OID2 + SYSCTL_OID_VERSION 是硬要求
 * （kern_newsysctl.c:263-285 会 panic），CTLFLAG_PERMANENT 绝不能加（它表示链接期 oid）。 */
VOID FillOid(struct sysctl_oid *o, const CHAR8 *name, int kind, const CHAR8 *descr,
             int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *))
{
    ZeroOid(o);
    o->oid_parent = &sysctl__kern_children;
    o->oid_number = OID_AUTO;
    o->oid_kind = kind;
    o->oid_version = SYSCTL_OID_VERSION;
    o->oid_name = name;
    o->oid_handler = handler;
    o->oid_fmt = "A";
    o->oid_descr = descr;
}

} /* namespace */

extern "C" VOID hw_mon_sysctl_init(VOID)
{
    UINT32 expected = 0u;
    if (!__atomic_compare_exchange_n(&gState, &expected, 1u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return; /* 已经注册过，或另一个线程正在注册 */
    }

    FillOid(&gOid[0], "hw_mon_list",
            (int)(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "hardware telemetry node directory (TSV)", &HwMonListHandler);
    FillOid(&gOid[1], "hw_mon_read",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "hardware telemetry node snapshot; write a path prefix to filter", &HwMonReadHandler);
    FillOid(&gOid[2], "hw_mon_log",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "log source read; write \"<source> <cursor|tail> <max>\"", &HwMonLogHandler);
    FillOid(&gOid[3], "hw_mon_write",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "write a hardware telemetry node; write \"<path> <value>\"", &HwMonWriteHandler);
    FillOid(&gOid[4], "hw_mon_mask",
            (int)(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
            "per-group detail masks; write \"<group|all> <hex|dec>\"", &HwMonMaskHandler);

    for (UINTN i = 0; i < kOidCount; ++i) {
        /* 本 XNU 的 sysctl_register_oid() 返回 void（bsd/sys/sysctl.h:300）：注册是它唯一
         * 能报告的结果，没有错误可分支。 */
        sysctl_register_oid(&gOid[i]);
    }
    __atomic_store_n(&gState, 2u, __ATOMIC_RELEASE);
}

#endif /* KERNEL && !HW_MONITOR_HOST_TEST */
