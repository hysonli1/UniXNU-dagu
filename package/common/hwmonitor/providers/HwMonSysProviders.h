/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内建基础 providers（HWMonitor v3）：sys.* / cpu.* / mem.*。
 *
 * 这些是"任何板子都该有"的只读遥测，注册一次即可；GPU / 显示 / 背光 / Video 由各自驱动
 * 注册自己的节点（providers 不认识任何驱动）。
 */
#ifndef HW_MON_SYS_PROVIDERS_H
#define HW_MON_SYS_PROVIDERS_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等注册内建节点（hw_mon_init 调用）。 */
VOID hw_mon_sys_providers_register(VOID);

#ifdef __cplusplus
}
#endif

#endif /* HW_MON_SYS_PROVIDERS_H */
