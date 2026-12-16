/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内核日志环的多实例只读游标（HWMonitor core）。
 *
 * 为什么需要"多实例"：XNU 的 msgbuf 只暴露一个写指针 msg_bufx，把"总写入字节数"这种跨回绕
 * 游标重建出来需要记住 (bufx, size, head) 三个量。早先的实现把这三个量放进一个文件级单例，
 * 于是第二个消费者（sysctl）会污染第一个（USB 控制台的 `hwmon.log` / `replay`）：首读的
 * NUL 空洞跳过只能发生一次，抢先的那个读者会把另一个的开头变成一屏空白。
 *
 * 现在拆成 **值类型 reader**：每个消费者自己持有一份，互不可见；被读的环是同一个，但游标
 * 空间各自独立。全部只读，绝不写 msgbuf，也不碰内核自己的 msg_bufr 消费指针。
 */
#ifndef HW_MON_KLOG_RING_H
#define HW_MON_KLOG_RING_H

#include "types.h"

/* bsd/sys/msgbuf.h 的前五个字段（只读镜像）。只读这五个，所以不需要把 BSD 头拖进来；
 * MSG_MAGIC 用于证明指针确实指向内核日志环，而不是一个碰巧可读的陈旧地址。 */
#define HW_MON_KLOG_MSG_MAGIC 0x063061
typedef struct HwMonKlogMsgbuf {
    INT32 msg_magic;
    INT32 msg_size;
    INT32 msg_bufx;
    INT32 msg_bufr;
    CHAR8 *msg_bufc;
} HwMonKlogMsgbuf;

/* 一个消费者的私有游标状态。POD，零初始化即可用；跨重启/换环用 init 重来。 */
typedef struct HwMonKlogReader {
    INT32 last_bufx;        /* 上次看到的 msg_bufx */
    INT32 last_size;        /* 上次看到的 msg_size（变了就重新对齐） */
    UINT64 last_head;       /* 上次推算出的"总写入字节数" */
    UINT32 have_state;      /* 0 = 还没建立 head 基准 */
    UINT32 first_read_done; /* 首读的 NUL 空洞跳过只做一次（每个 reader 各一次） */
} HwMonKlogReader;

#ifdef __cplusplus
extern "C" {
#endif

VOID hw_mon_klog_reader_init(HwMonKlogReader *reader);

/* 当前 head（总写入字节数）。dst==NULL 的 seek 语义也走 hw_mon_klog_read。 */
INT32 hw_mon_klog_head(HwMonKlogReader *reader, UINT64 *out_head);

/* 增量读：cursor 可以是绝对游标，也可以是 HW_MON_LOG_CURSOR_TAIL（读尾部最后 cap 字节）。
 * dst==NULL || cap==0 时只回报 out_next（seek）。返回 HW_MON_* 错误码。 */
INT32 hw_mon_klog_read(HwMonKlogReader *reader, UINT64 cursor, CHAR8 *dst, UINTN cap,
                       UINT64 *out_next, UINT64 *out_lost, UINTN *out_len);

#if defined(HW_MONITOR_HOST_TEST)
/* host 单测专用：注入一个假的 msgbuf（内核里环就是 msgbufp，没有注入点）。 */
INT32 hw_mon_klog_set_msgbuf(HwMonKlogMsgbuf *src);
#endif

#ifdef __cplusplus
}
#endif

#endif /* HW_MON_KLOG_RING_H */
