/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 节点注册中心的容量契约 + host 单测重置入口。
 *
 * 这些常量是**编译期契约**：驱动的节点路径/组/单位超过容量时 dagu_mon_register() 直接
 * 拒绝（而不是静默截断），因此这里是"新增节点不改核心"的唯一约束面。
 */
#ifndef DAGU_NODE_REGISTRY_H
#define DAGU_NODE_REGISTRY_H

#include "types.h"

#define DAGU_MON_MAX_NODES       128u
#define DAGU_MON_MAX_LOG_SOURCES 16u
#define DAGU_MON_MAX_GROUPS      24u  /* group -> 运行时掩码表（v2.1） */
#define DAGU_MON_MAX_GROUP_NAME  24u

#define DAGU_MON_MAX_PATH  48u
#define DAGU_MON_MAX_GROUP 16u
#define DAGU_MON_MAX_UNIT  16u
#define DAGU_MON_MAX_VALUE 192u /* Push 字符串值 / Pull 单次文本上限 */
#define DAGU_MON_MAX_NAME  16u  /* 日志源名 */

#ifdef __cplusplus
extern "C" {
#endif

/* 清空全部节点槽（host 单测用；生产路径不调用）。 */
VOID dagu_mon_registry_reset(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_NODE_REGISTRY_H */
