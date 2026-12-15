/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `hwmon.*` 控制台命令族（HWMonitor v3 export）。
 *
 * 与其它驱动的命令族同一个形状：只认领自己的前缀、逐行 out(ctx, "…\r\n")、返回 TRUE 表示
 * 已应答。核心（注册中心）不认识控制台，控制台也不认识任何驱动。
 */
#ifndef HW_MON_CONSOLE_H
#define HW_MON_CONSOLE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* `hwmon.log [src] [cursor|tail] [max]` 的参数解析，sysctl 的 `kern.hw_mon_log` 共用：
 * 缺省 source="klog"、cursor=HW_MON_LOG_CURSOR_TAIL、max=8192。返回 HW_MON_* 错误码。 */
INT32 hw_mon_parse_log_args(const CHAR8 *args, CHAR8 *source, UINTN source_cap, UINT64 *cursor,
                            UINTN *max_len);

#ifdef __cplusplus
}
#endif

#endif /* HW_MON_CONSOLE_H */
