/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguMonitor v2 —— 板级只读遥测/调试节点门面（package/common/monitor）。
 *
 * 设计目标（用户拍板 v2 架构）：**新增任意驱动节点或日志源，不需要改本文件、不需要改
 * Monitor 核心、不需要新增 sysctl OID**。驱动只做一次 `dagu_mon_register*()` 或
 * `dagu_mon_update_*()`；消费者（USB 控制台 / 三个 runtime sysctl / HUD）永远只走这里。
 *
 * 三层：
 *   core/     DaguNodeRegistry（定长无堆槽表）+ KlogRing（多实例日志游标）+ DaguLogHub
 *   export/   DaguDiagSysctl（kern.dagu_mon_{list,read,log}）+ DaguMonConsole（`mon.*`）
 *   providers/ 内建 sys.* / cpu.* / mem.*；hud/ 是消费者而不是核心
 *
 * 约束（与全仓一致）：
 *   - 只用 package/common/types.h 的宽度类型，禁止裸 uint32_t/int32_t。
 *   - 0 堆分配、0 静态构造器、C ABI；本头不向上依赖任何其它包。
 *   - 回调契约：read_fn/read_u64_fn/log read_fn 一律在注册中心的锁**外**被调用，因此它们
 *     可以安全地再调用本文件的任何 API；但**不得阻塞**、不得反手 unregister 自己。
 *
 * 日期：2026-12 v2（取代 package/Monitor 的 160 B 快照 ABI）。
 */
#ifndef DAGU_MONITOR_H
#define DAGU_MONITOR_H

#include "types.h"

/* 错误码：全部是**负 BSD errno**（数值与 <sys/errno.h> 一致），这样 write_fn 的返回值可以
 * 原样交给 sysctl 层（`return rc < 0 ? -rc : 0;`），注册中心自己不必引 <sys/errno.h>。 */
#define DAGU_MON_OK      0
#define DAGU_MON_ENOENT  (-2)  /* 节点/日志源不存在 */
#define DAGU_MON_EIO     (-5)  /* 后端读失败 */
#define DAGU_MON_EACCES  (-13) /* 无权限（只读节点 / 只读掩码关闭 / 未授权） */
#define DAGU_MON_EBUSY   (-16) /* 槽位仍在回调中，不能移除/覆写 */
#define DAGU_MON_ENODEV  (-19) /* 日志源后端不可用（例如内核日志环未就绪） */
#define DAGU_MON_EINVAL  (-22) /* 参数非法 */
#define DAGU_MON_ENOSPC  (-28) /* 槽表满 */
#define DAGU_MON_ERANGE  (-34) /* 值超出范围（write_fn 用） */

/* 节点权限位。perms == 0 按"只读"处理（历史调用点不写 perms 也不会变成不可读）。 */
#define DAGU_MON_PERM_R  (1u << 0)
#define DAGU_MON_PERM_W  (1u << 1)
#define DAGU_MON_PERM_RW (DAGU_MON_PERM_R | DAGU_MON_PERM_W)

/* 节点级别位：模块注册时自主标注，0 视为 BASIC。运行时由 group 掩码决定是否生效：
 *   BASIC  默认 ON   —— 前端/总览永远需要的型号、频率、错误数
 *   DETAIL 默认 OFF  —— 较细的计数器（fences/irq/opp/vsync/...）
 *   DEBUG  默认 OFF  —— 采样代价高或多行文本（busy_ticks/copy_us/诊断行）
 * 关闭的节点：update 是 no-op、read/pull 回调根本不会被调用（热路径零代价）。 */
#define DAGU_MON_LVL_BASIC  (1u << 0)
#define DAGU_MON_LVL_DETAIL (1u << 1)
#define DAGU_MON_LVL_DEBUG  (1u << 2)
#define DAGU_MON_LVL_ALL    (DAGU_MON_LVL_BASIC | DAGU_MON_LVL_DETAIL | DAGU_MON_LVL_DEBUG)

#ifdef __cplusplus
/* 节点种类。U64/I64/STR 是 Push（驱动 update）；PULL 是 Pull（驱动给回调）。 */
enum DaguMonKind : UINT8 {
    DAGU_MON_U64  = 0u,
    DAGU_MON_I64  = 1u,
    DAGU_MON_STR  = 2u,
    DAGU_MON_PULL = 3u
};

/* 日志游标哨兵：读"当前尾部最后 cap 字节"。 */
constexpr UINT64 DAGU_LOG_CURSOR_TAIL = ~static_cast<UINT64>(0);
#else
typedef UINT8 DaguMonKind;
#define DAGU_MON_U64  ((DaguMonKind)0u)
#define DAGU_MON_I64  ((DaguMonKind)1u)
#define DAGU_MON_STR  ((DaguMonKind)2u)
#define DAGU_MON_PULL ((DaguMonKind)3u)
#define DAGU_LOG_CURSOR_TAIL (~(UINT64)0)
#endif

/* Pull 节点的文本回调：写入 buf（不超过 cap，返回写入字节数，可不带 NUL）。 */
typedef UINTN (*DaguMonReadFn)(VOID *ctx, CHAR8 *buf, UINTN cap);
/* Pull 节点的数值回调：给 HUD 这类高频消费者零格式化读取。 */
typedef BOOL (*DaguMonReadU64Fn)(VOID *ctx, UINT64 *out);
/* 写回调：成功返回 0，失败返回负 errno（-DAGU_MON_EINVAL / -DAGU_MON_ERANGE / -DAGU_MON_EACCES…）。
 * `val` 以 NUL 结尾，`len` 是有效字节数（不含 NUL）。锁外被调用，不得阻塞。 */
typedef INT32 (*DaguMonWriteFn)(VOID *ctx, const CHAR8 *val, UINTN len);
/* 控制台/日志输出：一行一个 NUL 结尾字符串（含调用方要的 "\r\n"）。 */
typedef VOID (*DaguMonPrintFn)(VOID *ctx, const CHAR8 *line);
/* 日志源增量读：从 cursor 读至多 cap 字节到 dst；out_next 是下个游标，out_lost 是
 * 因落后而丢掉的字节数（可为 NULL），out_len 是实际写入字节数（可为 NULL）。
 * dst==NULL 或 cap==0 时只回报 out_next（seek），不拷贝。 */
typedef INT32 (*DaguLogReadFn)(VOID *ctx, UINT64 cursor, CHAR8 *dst, UINTN cap,
                               UINT64 *out_next, UINT64 *out_lost, UINTN *out_len);

/* 节点描述：dagu_mon_register() 的唯一入参（同 path 幂等覆盖，不重复占槽）。 */
typedef struct DaguMonNodeDesc {
    const CHAR8 *path;   /* 必填，如 "vpu.opp" */
    const CHAR8 *group;  /* 可选，如 "vpu"（注册时自动登记进 group 掩码表） */
    const CHAR8 *unit;   /* 可选，如 "MHz" */
    DaguMonKind kind;
    UINT8 perms;         /* DAGU_MON_PERM_*；0 = 只读 */
    UINT32 level;        /* DAGU_MON_LVL_*；0 = BASIC */
    DaguMonReadFn read_fn;       /* kind==PULL 时至少给一个读回调 */
    DaguMonReadU64Fn read_u64_fn;
    DaguMonWriteFn write_fn;     /* 有 PERM_W 时必填 */
    VOID *ctx;
} DaguMonNodeDesc;

typedef struct DaguLogSourceDesc {
    const CHAR8 *name; /* 必填，如 "klog" */
    DaguLogReadFn read_fn;
    VOID *ctx;
} DaguLogSourceDesc;

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ 节点 ------ */
/* 注册（或按 path 幂等覆盖）一个 Pull 节点。槽满返回 FALSE。 */
BOOL dagu_mon_register(const DaguMonNodeDesc *desc);
/* 移除节点，释放槽位供复用（槽位仍在回调中时最多自旋退避后返回 FALSE）。 */
BOOL dagu_mon_unregister(const CHAR8 *path);

/* Push 节点：不存在则自动注册，存在则覆盖（并保持 group/unit 更新）。 */
BOOL dagu_mon_update_u64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, UINT64 value);
BOOL dagu_mon_update_i64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, INT64 value);
BOOL dagu_mon_update_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                         const CHAR8 *value);

/* 零格式化数值读：U64/I64 直接给，PULL 走 read_u64_fn（没有则退回解析 read_fn 文本），
 * STR 解析十进制。节点不存在或不可读返回 FALSE。 */
BOOL dagu_mon_read_u64(const CHAR8 *path, UINT64 *out);

/* 节点目录：每行 TSV "path\tgroup\tunit\tkind\tperms\tlevel\tenabled\n"
 * （perms=r/w/rw，level=1/2/4，enabled=0/1）。**包含被掩码关闭的节点**。prefix 为 NULL/"" 表示全部。 */
UINTN dagu_mon_list(const CHAR8 *prefix, CHAR8 *buf, UINTN cap);
/* 节点快照：每行 TSV "path\tgroup\tunit\tvalue\n"，value 内 \ \t \n \r 已转义。
 * query 为 NULL/"" 表示全量，否则按前缀匹配（"vpu." 即该族全部）。
 * **被 group 掩码关闭的节点整条跳过，pull 回调不会被调用。** */
UINTN dagu_mon_read(const CHAR8 *query, CHAR8 *buf, UINTN cap);
/* 一行紧凑 KV（USB `stats`）："STATS v=2 path=value ...\r\n"，只含数值节点。 */
UINTN dagu_mon_format_kv(CHAR8 *buf, UINTN cap);
/* 已注册节点数（诊断/单测用）。 */
UINTN dagu_mon_node_count(VOID);

/* ---------------------------------------------------------------- 权限/写入 ---- */
/* 写节点：无 PERM_W、write_fn==NULL 或当前掩码关闭 → -DAGU_MON_EACCES；
 * 节点不存在 → -DAGU_MON_ENOENT；否则返回 write_fn 的返回值（0 或负 errno）。 */
INT32 dagu_mon_write(const CHAR8 *path, const CHAR8 *val, UINTN len);

/* ------------------------------------------------------------------ 掩码 ------ */
/* "all"/NULL/"*" = 设全部已知 group + 新建 group 的默认掩码；否则只设该 group
 * （group 不存在时创建，便于驱动在注册节点之前先声明默认级别）。 */
BOOL dagu_mon_set_mask(const CHAR8 *group_or_all, UINT32 mask);
/* 未登记 group 返回默认掩码（DAGU_MON_LVL_BASIC）。 */
UINT32 dagu_mon_get_mask(const CHAR8 *group);
/* 热路径快速判断：`dagu_mon_enabled("gpu", DAGU_MON_LVL_DETAIL)` —— 一次原子读 + 名字比较。 */
BOOL dagu_mon_enabled(const CHAR8 *group, UINT32 level);
/* 每个 group 一行 "name=0x<hex>\n"，末尾 "＊=0x<hex>\n" 是默认掩码。 */
UINTN dagu_mon_format_masks(CHAR8 *buf, UINTN cap);

/* 忽略 group 掩码的强制数值读（HUD 内部/诊断用；不触发被关闭节点的回调是不可能的——
 * 它**会**调用回调，只是不受掩码限制。普通消费者请用 dagu_mon_read_u64）。 */
BOOL dagu_mon_read_u64_force(const CHAR8 *path, UINT64 *out);

/* 注册一个 Push 字符串节点的同时写入初值（型号名这类常量；注册期不受掩码限制）。 */
BOOL dagu_mon_register_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, UINT32 level,
                           const CHAR8 *value);

/* ---------------------------------------------------------------- 日志源 ------ */
BOOL dagu_mon_log_register(const DaguLogSourceDesc *desc);
BOOL dagu_mon_log_unregister(const CHAR8 *name);
/* 每行一个源名，"\n" 结尾。 */
UINTN dagu_mon_log_list(CHAR8 *buf, UINTN cap);
INT32 dagu_mon_log_read(const CHAR8 *source, UINT64 cursor, CHAR8 *dst, UINTN cap,
                        UINT64 *out_next, UINT64 *out_lost, UINTN *out_len);

/* -------------------------------------------------------- 生命周期 / 控制台 ---- */
/* 原子一次幂等：注册内建 providers + "klog" 日志源 + 三个 runtime sysctl OID。
 * 开机路径（Video 的 module_init / USB 控制台 bring-up）调用一次即可。 */
VOID dagu_mon_init(VOID);

/* `mon.*` 命令族：mon.list [prefix] | mon.read [query] | mon.logs |
 *                    mon.log [src] [cursor|tail] [max] |
 *                    mon.mask [group|all] [mask] | mon.write <path> <value> | mon.help
 * 只认领 `mon.` 前缀，返回 TRUE 表示已应答。 */
BOOL dagu_mon_handle_command(const CHAR8 *raw, DaguMonPrintFn out, VOID *ctx);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_MONITOR_H */
