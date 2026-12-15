/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内核日志环的多实例只读游标实现（见 KlogRing.h 的头注释）。 */
#include "KlogRing.h"

#include "../DaguMonitor.h"

namespace {

#if defined(DAGU_MONITOR_HOST_TEST)
DaguKlogMsgbuf *gTestMsgbuf;
DaguKlogMsgbuf *Msgbuf(VOID) { return gTestMsgbuf; }
#else
/* XNU 的 `struct msgbuf *msgbufp`（bsd/kern/subr_log.c）。这里用本地镜像类型声明：C 链接
 * 不看结构体标签，只按名字取符号，因此不需要把 BSD 头（及其与 libkern 的冲突）拉进来。 */
extern "C" DaguKlogMsgbuf *msgbufp;
DaguKlogMsgbuf *Msgbuf(VOID) { return msgbufp; }
#endif

INT32 ValidRing(DaguKlogMsgbuf **out)
{
    DaguKlogMsgbuf *m = Msgbuf();
    if (m == nullptr) return DAGU_MON_ENODEV;
    if (m->msg_magic != DAGU_KLOG_MSG_MAGIC || m->msg_bufc == nullptr || m->msg_size <= 0) {
        return DAGU_MON_ENODEV;
    }
    *out = m;
    return DAGU_MON_OK;
}

/* 从 msg_bufx 的增量把"总写入字节数"重建出来（跨回绕）。 */
INT32 ComputeHead(DaguKlogReader *r, const DaguKlogMsgbuf *m, UINT64 *out_head)
{
    const UINT32 size = static_cast<UINT32>(m->msg_size);
    const INT32 bufx = m->msg_bufx;
    if (bufx < 0 || static_cast<UINT32>(bufx) > size) return DAGU_MON_ENODEV;

    UINT64 head;
    if (r->have_state == 0u || r->last_size != static_cast<INT32>(size)) {
        /* 首读或环尺寸变化：环里现存的这些就是全部历史。 */
        head = static_cast<UINT64>(bufx);
    } else {
        const INT32 delta = bufx - r->last_bufx;
        head = r->last_head +
               static_cast<UINT64>(delta >= 0 ? delta : delta + static_cast<INT32>(size));
    }
    r->last_bufx = bufx;
    r->last_size = static_cast<INT32>(size);
    r->last_head = head;
    r->have_state = 1u;
    *out_head = head;
    return DAGU_MON_OK;
}

} /* namespace */

extern "C" VOID dagu_klog_reader_init(DaguKlogReader *reader)
{
    if (reader == nullptr) return;
    reader->last_bufx = 0;
    reader->last_size = 0;
    reader->last_head = 0u;
    reader->have_state = 0u;
    reader->first_read_done = 0u;
}

#if defined(DAGU_MONITOR_HOST_TEST)
extern "C" INT32 dagu_klog_set_msgbuf(DaguKlogMsgbuf *src)
{
    gTestMsgbuf = src;
    return DAGU_MON_OK;
}
#endif

extern "C" INT32 dagu_klog_head(DaguKlogReader *reader, UINT64 *out_head)
{
    if (reader == nullptr || out_head == nullptr) return DAGU_MON_EINVAL;
    DaguKlogMsgbuf *m = nullptr;
    INT32 rc = ValidRing(&m);
    if (rc != DAGU_MON_OK) return rc;
    return ComputeHead(reader, m, out_head);
}

extern "C" INT32 dagu_klog_read(DaguKlogReader *reader, UINT64 cursor, CHAR8 *dst, UINTN cap,
                                UINT64 *out_next, UINT64 *out_lost, UINTN *out_len)
{
    if (out_next != nullptr) *out_next = cursor;
    if (out_lost != nullptr) *out_lost = 0u;
    if (out_len != nullptr) *out_len = 0u;
    if (reader == nullptr) return DAGU_MON_EINVAL;

    DaguKlogMsgbuf *m = nullptr;
    INT32 rc = ValidRing(&m);
    if (rc != DAGU_MON_OK) return rc;

    UINT64 head = 0u;
    rc = ComputeHead(reader, m, &head);
    if (rc != DAGU_MON_OK) return rc;

    /* seek-only：只回报 head，不拷贝（sysctl 用它找尾部窗口）。 */
    if (dst == nullptr || cap == 0u) {
        if (out_next != nullptr) *out_next = head;
        return DAGU_MON_OK;
    }

    const UINT32 size = static_cast<UINT32>(m->msg_size);
    UINT64 from;
    UINT64 lost = 0u;
    if (cursor == DAGU_LOG_CURSOR_TAIL) {
        /* 尾部窗口：最后至多 cap 字节。 */
        from = (head > cap) ? (head - cap) : 0u;
    } else {
        from = (cursor > head) ? head : cursor; /* 调用方重置了游标 */
    }

    UINT64 want = head - from;
    if (want > static_cast<UINT64>(size)) {
        lost = want - static_cast<UINT64>(size);
        from = head - static_cast<UINT64>(size);
        want = static_cast<UINT64>(size);
    }
    if (want == 0u) {
        if (out_next != nullptr) *out_next = head;
        if (out_lost != nullptr) *out_lost = lost;
        return DAGU_MON_OK;
    }

    UINTN n = (want > cap) ? cap : static_cast<UINTN>(want);
    UINTN skipped = 0u;
    UINT32 pos = static_cast<UINT32>((static_cast<UINT64>(m->msg_bufx) + size - want) % size);

    /* log_setsize() 扩环时会把旧空尾转到前面，留下一段不是日志文本的 NUL 空洞；只在每个
     * reader 的**第一次**读里跳过（之后一段 NUL 要么是真填充，要么是 resize，不能裁）。 */
    if (reader->first_read_done == 0u) {
        reader->first_read_done = 1u;
        UINTN skip = 0;
        while (skip < n && m->msg_bufc[(pos + skip) % size] == 0) ++skip;
        if (skip != 0u && skip < n) {
            pos = static_cast<UINT32>((pos + skip) % size);
            n -= skip;
            skipped = skip; /* 空洞不是日志文本：游标也要跨过它，否则下一读会重放 */
        }
    }

    for (UINTN i = 0; i < n; ++i) {
        dst[i] = m->msg_bufc[pos];
        pos = (pos + 1u == size) ? 0u : (pos + 1u);
    }

    if (out_next != nullptr) *out_next = from + skipped + n;
    if (out_lost != nullptr) *out_lost = lost;
    if (out_len != nullptr) *out_len = n;
    return DAGU_MON_OK;
}
