/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内核 runtime sysctl 出口（DaguMonitor v2 export）。
 *
 * 只有三个**固定** OID，永不随节点数/日志源数膨胀：
 *   kern.dagu_mon_list   只读，节点目录
 *   kern.dagu_mon_read   读：newptr 传过滤 query 一次原子读取；不传 = 全量
 *   kern.dagu_mon_log    读：newptr 传 "<source> <cursor|tail> <max>"；缺省 "klog tail 8192"
 *
 * 全部 root-only（不加 CTLFLAG_ANYBODY），.bss OID、0 静态构造器，注册走运行时
 * sysctl_register_oid()（本档案是 force-load 的，链接期 oid 会依赖被禁止的静态初始化）。
 */
#ifndef DAGU_DIAG_SYSCTL_H
#define DAGU_DIAG_SYSCTL_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等注册三个 OID（kernel 实装；host 编译为空实现）。 */
VOID dagu_mon_sysctl_init(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_DIAG_SYSCTL_H */
