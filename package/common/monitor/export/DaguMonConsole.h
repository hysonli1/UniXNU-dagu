/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `mon.*` 控制台命令族（DaguMonitor v2 export）。
 *
 * 与其它驱动的命令族同一个形状：只认领自己的前缀、逐行 out(ctx, "…\r\n")、返回 TRUE 表示
 * 已应答。核心（注册中心）不认识控制台，控制台也不认识任何驱动。
 */
#ifndef DAGU_MON_CONSOLE_H
#define DAGU_MON_CONSOLE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* `mon.log [src] [cursor|tail] [max]` 的参数解析，sysctl 的 `kern.dagu_mon_log` 共用：
 * 缺省 source="klog"、cursor=DAGU_LOG_CURSOR_TAIL、max=8192。返回 DAGU_MON_* 错误码。 */
INT32 dagu_mon_parse_log_args(const CHAR8 *args, CHAR8 *source, UINTN source_cap, UINT64 *cursor,
                              UINTN *max_len);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_MON_CONSOLE_H */
