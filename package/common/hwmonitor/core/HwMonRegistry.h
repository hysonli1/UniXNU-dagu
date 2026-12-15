/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* HWMonitor 槽表容量契约 + host 单测的时钟/重置入口。
 *
 * 这些常量是**编译期契约**：驱动的节点路径/组/单位超过容量时 hw_mon_register*() 直接拒绝
 * （而不是静默截断），因此这里是"新增节点不改核心"的唯一约束面。
 */
#ifndef HW_MON_REGISTRY_H
#define HW_MON_REGISTRY_H

#include "types.h"

/* 低 12 位句柄编码（slot_index + 1）允许 4095 个槽，槽表实际大小按板级需求取 128。 */
#define HW_MON_MAX_NODES        128u
#define HW_MON_MAX_LOG_SOURCES  16u
#define HW_MON_MAX_GROUPS       32u
#define HW_MON_MAX_GROUP_NAME   24u

#define HW_MON_MAX_PATH   48u
#define HW_MON_MAX_GROUP  16u
#define HW_MON_MAX_UNIT   16u
#define HW_MON_MAX_VALUE  192u /* Push 字符串值 / Pull 单次文本上限 */
#define HW_MON_MAX_NAME   16u  /* 日志源名 */

#define HW_MON_HANDLE_SLOT_BITS  12u
#define HW_MON_HANDLE_SLOT_MASK  0xFFFu
#define HW_MON_HANDLE_GEN_SHIFT  HW_MON_HANDLE_SLOT_BITS
#define HW_MON_HANDLE_GEN_MAX    0xFFFFFu

#ifdef __cplusplus
extern "C" {
#endif

/* 清空全部节点槽/掩码表/日志源（host 单测用；生产路径不调用）。 */
VOID hw_mon_registry_reset(VOID);

/* 测试时钟注入：NULL 恢复默认（host = CLOCK_MONOTONIC，内核 = mach_absolute_time）。
 * 新鲜度（HW_MON_ESTALE）与 updated_us 由此可被单测精确控制。 */
typedef UINT64 (*HwMonClockUsFn)(VOID);
VOID hw_mon_set_clock_for_test(HwMonClockUsFn fn);

#ifdef __cplusplus
}
#endif

#endif /* HW_MON_REGISTRY_H */
