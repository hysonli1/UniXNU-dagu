/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguTrustCache.h —— 内核动态 TrustCache sysctl 出口（package/core/SysHook/core）。
 *
 * 四个动态 OID（挂在 `sysctl__kern_children` 下，均为运行时 sysctl_register_oid() 注册）：
 *   kern.dagu_tc_add    RW root-only 写：TSV 多行，注入 loadable v2 TrustCache；读：状态
 *   kern.dagu_tc_list   RO           读：所有活跃条目 TSV
 *   kern.dagu_tc_query  RW           写：40hex，调 query_trust_cache(kTCQueryTypeAll)；读：最近结果
 *   kern.dagu_tc_del    RW root-only 写：40hex，从 loadableTCHead 摘链并标删除
 *
 * 纯算法/字节布局在 DaguTrustCacheCore.h（零内核依赖，host 单测复用）。本头只暴露唯一内核入口
 * `dagu_trust_cache_init()`；它只注册 sysctl，不触碰 trust cache 运行时，可安全由 DaguBoardInit
 * L0 调用（此时 osfmk startup 已跑过 trust_cache_runtime_init()，且 launchd 尚远未启动）。
 */
#ifndef DAGU_TRUST_CACHE_H
#define DAGU_TRUST_CACHE_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等注册四个 sysctl；host/非内核构建为空实现。 */
VOID dagu_trust_cache_init(VOID);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_TRUST_CACHE_H */
