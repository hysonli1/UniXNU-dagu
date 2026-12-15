/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 可插拔日志中心（HWMonitor core）。
 *
 * 16 个静态槽，每个槽只存 {name, read_fn, ctx}；`hw_mon_log_*()` 是对外的全部 API。
 * 内建的 `"klog"` 源持有**自己**的 HwMonKlogReader，因此它与 USB 控制台的 `hwmon.log` /
 * `replay` 游标彻底解耦：谁先读、读多少次，都不会影响另一个人看到的字节。
 *
 * 与节点表一样的锁纪律：回调在锁外执行，inflight 计数保证 unregister 不会在回调中途把
 * 槽位交给下一个人。
 */
#ifndef HW_MON_LOG_HUB_H
#define HW_MON_LOG_HUB_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册内建 "klog" 源（幂等）。hw_mon_init() 会调用一次。 */
VOID hw_mon_log_hub_init(VOID);

/* host 单测专用：清空全部日志源槽并重新注册 "klog"。 */
VOID hw_mon_log_hub_reset(VOID);

#ifdef __cplusplus
}
#endif

#endif /* HW_MON_LOG_HUB_H */
