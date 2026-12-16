/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* HWMonitor —— 通用硬件节点中心（package/core/Common/hwmonitor）。
 *
 * 设计目标：**新增任意驱动节点或日志源，不需要改本文件、不需要改核心、不需要新增 sysctl
 * OID**。驱动只做一次 `hw_mon_register_value()` 拿句柄，之后每帧 `hw_mon_publish_u64(h, v)`；
 * 消费者（USB 控制台 / 五个 runtime sysctl / HUD / diagd）永远只走这里。
 *
 * 三层：
 *   core/     HwMonRegistry（定长无堆槽表 + 句柄 + 每槽 SeqLock）+ KlogRing（多实例日志游标）
 *             + HwMonLogHub（可插拔日志源）
 *   export/   HwMonSysctl（kern.hw_mon_{list,read,write,mask,log}）+ HwMonConsole（`hwmon.*`）
 *   providers/ 内建 sys.* / cpu.* / mem.*；hud/ 是消费者而不是核心
 *
 * 三条硬约束（与全仓一致）：
 *   - 只用 package/core/Common/types.h 的宽度类型，禁止裸 uint32_t/int32_t。
 *   - 0 堆分配、0 静态构造器（__mod_init_func = 0）、C ABI；本头不向上依赖任何其它包。
 *   - 回调契约：read_fn / read_u64_fn / write_fn / 日志 read_fn 一律在核心的**锁外**被调用，
 *     因此它们可以安全地再调用本文件的任何**取值/发布** API；但**不得阻塞**、不得反手
 *     unregister 自己，也不得在回调里做结构变更（register/unregister）——结构变更会先拿
 *     独占窗口再等回调退出，回调里再申请结构变更就自己等自己。
 *
 * 并发模型（v3 的核心变化，取代 v2 的单把大锁）：
 *   - 结构变更（register/unregister/建 group）走 `gTableLock`（极低频）；
 *   - 每个槽位自带 SeqLock（`seq` 偶数=稳定、奇数=写入中）与 `generation`；
 *     句柄 = 低 12 位 (slot_index+1) | 高 20 位 generation，旧句柄在槽位复用后永不误读/误写；
 *   - **发布与读取完全无锁**：不碰 gTableLock、不查字符串、纯值拷贝，多读者零阻塞；
 *   - 回调节点（PULL/write）用 per-slot `inflight` 计数保证 unregister 不会在回调中途换人。
 *
 * 日期：2026-12 v3（取代旧 v2 实现；旧目录已删除）。
 */
#ifndef HW_MONITOR_H
#define HW_MONITOR_H

#include "types.h"

/* 错误码：全部是**负 BSD errno**（数值与 <sys/errno.h> 一致），这样 write_fn 的返回值可以
 * 原样交给 sysctl 层（`return rc < 0 ? -rc : 0;`），核心自己不必引 <sys/errno.h>。 */
#define HW_MON_OK      0
#define HW_MON_ENOENT  (-2)  /* 节点/日志源不存在 */
#define HW_MON_EIO     (-5)  /* 后端读失败 */
#define HW_MON_EACCES  (-13) /* 无权限（只读节点 / 只读掩码关闭 / 未授权） */
#define HW_MON_EBUSY   (-16) /* 槽位仍在回调中，或 SeqLock 重试耗尽 */
#define HW_MON_ENODEV  (-19) /* 日志源后端不可用（例如内核日志环未就绪） */
#define HW_MON_EINVAL  (-22) /* 参数非法 */
#define HW_MON_ENOSPC  (-28) /* 槽表满 */
#define HW_MON_ERANGE  (-34) /* 值超出范围（write_fn 用） */
#define HW_MON_ESTALE  (-70) /* 句柄/节点已失效，或读数超过新鲜度窗口 */

/* 节点权限位。perms == 0 按"只读"处理（历史调用点不写 perms 也不会变成不可读）。 */
#define HW_MON_PERM_R  (1u << 0)
#define HW_MON_PERM_W  (1u << 1)
#define HW_MON_PERM_RW (HW_MON_PERM_R | HW_MON_PERM_W)

/* 节点级别位：模块注册时自主标注，0 视为 BASIC。运行时由 group 掩码决定是否生效：
 *   BASIC  默认 ON   —— 前端/总览永远需要的型号、频率、错误数
 *   DETAIL 默认 OFF  —— 较细的计数器（fences/irq/opp/vsync/...）
 *   DEBUG  默认 OFF  —— 采样代价高或多行文本（busy_ticks/copy_us/诊断行）
 * 关闭的节点：publish 是 no-op、read/pull 回调根本不会被调用（热路径零代价）。 */
#define HW_MON_LVL_BASIC  (1u << 0)
#define HW_MON_LVL_DETAIL (1u << 1)
#define HW_MON_LVL_DEBUG  (1u << 2)
#define HW_MON_LVL_ALL    (HW_MON_LVL_BASIC | HW_MON_LVL_DETAIL | HW_MON_LVL_DEBUG)

#ifdef __cplusplus
/* 节点种类。U64/I64/STR 是 Push（驱动 publish）；PULL 是 Pull（驱动给回调）。 */
enum HwMonKind : UINT8 {
    HW_MON_U64  = 0u,
    HW_MON_I64  = 1u,
    HW_MON_STR  = 2u,
    HW_MON_PULL = 3u
};

/* 日志游标哨兵：读"当前尾部最后 cap 字节"。 */
constexpr UINT64 HW_MON_LOG_CURSOR_TAIL = ~static_cast<UINT64>(0);
#else
typedef UINT8 HwMonKind;
#define HW_MON_U64  ((HwMonKind)0u)
#define HW_MON_I64  ((HwMonKind)1u)
#define HW_MON_STR  ((HwMonKind)2u)
#define HW_MON_PULL ((HwMonKind)3u)
#define HW_MON_LOG_CURSOR_TAIL (~(UINT64)0)
#endif

/* ------------------------------------------------------------------ 句柄 -----
 * typedef UINT32 HwMonHandle；编码 = (generation << 12) | (slot_index + 1)。
 *   - 低 12 位：slot_index + 1（1..4095），0 恒为非法 → HW_MON_INVALID_HANDLE；
 *   - 高 20 位：generation（1..0xFFFFF），槽位每次注册/注销都递增。
 * 因此"注销后继续 publish"与"槽位被复用后拿旧句柄读"都只会失败，绝不会误写/脏读。 */
typedef UINT32 HwMonHandle;
#define HW_MON_INVALID_HANDLE ((HwMonHandle)0u)

/* Pull 节点的文本回调：写入 buf（不超过 cap，返回写入字节数，可不带 NUL）。 */
typedef UINTN (*HwMonReadFn)(VOID *ctx, CHAR8 *buf, UINTN cap);
/* Pull 节点的数值回调：给 HUD 这类高频消费者零格式化读取。 */
typedef BOOL (*HwMonReadU64Fn)(VOID *ctx, UINT64 *out);
/* 写回调：成功返回 0，失败返回负 errno（HW_MON_EINVAL / ERANGE / EACCES…）。
 * `val` 以 NUL 结尾，`len` 是有效字节数（不含 NUL）。锁外被调用，不得阻塞。 */
typedef INT32 (*HwMonWriteFn)(VOID *ctx, const CHAR8 *val, UINTN len);
/* 控制台/日志输出：一行一个 NUL 结尾字符串（含调用方要的 "\r\n"）。 */
typedef VOID (*HwMonPrintFn)(VOID *ctx, const CHAR8 *line);
/* 日志源增量读：从 cursor 读至多 cap 字节到 dst；out_next 是下个游标，out_lost 是
 * 因落后而丢掉的字节数（可为 NULL），out_len 是实际写入字节数（可为 NULL）。
 * dst==NULL 或 cap==0 时只回报 out_next（seek），不拷贝。 */
typedef INT32 (*HwMonLogReadFn)(VOID *ctx, UINT64 cursor, CHAR8 *dst, UINTN cap,
                                UINT64 *out_next, UINT64 *out_lost, UINTN *out_len);

/* -------------------------------------------------------------- 注册描述 -----
 * `HwMonValueDesc`：值槽（Push）注册描述，`hw_mon_register_value()` 用它换一个句柄。
 * `multi_writer != 0` 表示这个槽会被多个线程同时 publish，核心会为它加 per-slot 写自旋锁；
 * 为 0 时驱动必须保证同一个槽只有一个写者（每帧一个 publish 调用点，最常见）。 */
typedef struct HwMonValueDesc {
    const CHAR8 *path;      /* 必填，如 "gpu.freq_mhz" */
    const CHAR8 *group;     /* 可选，如 "gpu"（注册时自动登记进 group 掩码表） */
    const CHAR8 *unit;      /* 可选，如 "MHz" */
    HwMonKind kind;         /* HW_MON_U64 / I64 / STR */
    UINT32 level;           /* HW_MON_LVL_*；0 = BASIC */
    UINT8 perms;            /* HW_MON_PERM_*；0 = 只读 */
    UINT8 multi_writer;     /* 非 0 = 允许多写者 */
    UINT8 pad[2];
    HwMonWriteFn write_fn;  /* 有 PERM_W 时必填（可写值槽）；否则可为 NULL */
    VOID *ctx;              /* 原样交给 write_fn */
} HwMonValueDesc;

/* `HwMonNodeDesc`：Pull 节点（或按路径写的兼容值节点）注册描述。 */
typedef struct HwMonNodeDesc {
    const CHAR8 *path;            /* 必填 */
    const CHAR8 *group;           /* 可选 */
    const CHAR8 *unit;            /* 可选 */
    HwMonKind kind;               /* HW_MON_PULL 为主；U64/I64/STR 等价于值槽 */
    UINT32 level;                 /* HW_MON_LVL_*；0 = BASIC */
    UINT8 perms;                  /* HW_MON_PERM_*；0 = 只读 */
    UINT8 pad[3];
    HwMonReadFn read_fn;          /* kind==PULL 时至少给一个读回调 */
    HwMonReadU64Fn read_u64_fn;
    HwMonWriteFn write_fn;        /* 有 PERM_W 时必填 */
    VOID *ctx;
} HwMonNodeDesc;

typedef struct HwMonLogSourceDesc {
    const CHAR8 *name; /* 必填，如 "klog" */
    HwMonLogReadFn read_fn;
    VOID *ctx;
} HwMonLogSourceDesc;

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ 注册 / 注销 ---- */
/* 注册（或按 path 幂等覆盖）一个值槽，返回句柄；槽表满/参数非法/类型非法返回
 * HW_MON_INVALID_HANDLE。覆盖会顺带把 generation 递增，旧句柄立刻失效。 */
HwMonHandle hw_mon_register_value(const HwMonValueDesc *desc);

/* 注册（或按 path 幂等覆盖）一个 Pull 节点（kind=U64/I64/STR 时等价于值槽）。槽满返回 FALSE。 */
BOOL hw_mon_register(const HwMonNodeDesc *desc);

/* 注册一个 Push 字符串节点的同时写入初值（型号名这类常量；注册期不受掩码限制）。 */
BOOL hw_mon_register_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, UINT32 level,
                         const CHAR8 *value);

/* 按 path / 句柄移除节点，释放槽位供复用（generation 递增，旧句柄立刻失效；
 * 槽位仍有回调在跑时最多自旋退避后返回 FALSE）。 */
BOOL hw_mon_unregister(const CHAR8 *path);
BOOL hw_mon_unregister_handle(HwMonHandle handle);

/* ------------------------------------------------ 句柄无锁发布（热路径） -----
 * 不拿全局表锁、不查字符串、不存驱动指针、纯值拷贝。返回 FALSE 表示：
 * 句柄非法/已失效、槽位未注册、当前掩码关闭、或 publish 了错误的值类型。
 * INT64/STR 分别走自己的槽值字段（kind 随发布类型更新，读者永远看到自洽的一份）。 */
BOOL hw_mon_handle_enabled(HwMonHandle handle);
BOOL hw_mon_publish_u64(HwMonHandle handle, UINT64 value);
BOOL hw_mon_publish_i64(HwMonHandle handle, INT64 value);
BOOL hw_mon_publish_str(HwMonHandle handle, const CHAR8 *value);

/* `hw_mon_handle_enabled` 只校验 generation 与 group 掩码（回答"节点还在且级别开着吗"），
 * 不看 valid —— 热路径上"该不该发布/读"与"有没有值"是两件事。 */

/* 把值标记为不可信（保留数值、清 valid）：读取立刻返回"没有可信读数"（ESTALE），
 * 直到下一次 publish。用于设备热插拔/断电这类"值不再有意义"的场合。 */
BOOL hw_mon_invalidate_handle(HwMonHandle handle);

/* -------------------------------------------------- 路径便捷更新（查槽后） ----
 * 内部先无锁查槽（不存在则按 BASIC 自动注册），之后同样走槽级 SeqLock；
 * 语义与句柄发布一致（掩码关闭时 no-op 返回 FALSE）。 */
BOOL hw_mon_update_u64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, UINT64 value);
BOOL hw_mon_update_i64(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, INT64 value);
BOOL hw_mon_update_str(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit,
                       const CHAR8 *value);

/* ---------------------------------------------------- 多读者无锁读取 ---------
 * 100% 无锁：不碰 gTableLock、不写共享缓存行。`max_age_ms == 0` 表示不检查过期，
 * 只检查 valid != 0；否则超过窗口返回 HW_MON_ESTALE。`out_age_ms` 可为 NULL。
 * 节点不存在 → ENOENT；SeqLock 重试耗尽 → EBUSY；Pull 回调失败 → EIO。
 * 注意：Pull 节点没有"发布时间"，新鲜度由回调自己负责，只要回调成功就算新鲜（age=0）。
 * 句柄版本只适用于值槽（Pull 节点不产生句柄），且不查 group 掩码 —— 句柄就是调用方
 * 注册时拿到的原始访问权。 */
BOOL hw_mon_read_u64(const CHAR8 *path, UINT64 *out);
BOOL hw_mon_read_i64(const CHAR8 *path, INT64 *out);
BOOL hw_mon_read_u64_force(const CHAR8 *path, UINT64 *out); /* 忽略 group 掩码 */
INT32 hw_mon_read_u64_fresh(const CHAR8 *path, UINT64 max_age_ms, UINT64 *out,
                            UINT64 *out_age_ms);
INT32 hw_mon_read_i64_fresh(const CHAR8 *path, UINT64 max_age_ms, INT64 *out,
                            UINT64 *out_age_ms);
INT32 hw_mon_read_handle_u64(HwMonHandle handle, UINT64 max_age_ms, UINT64 *out,
                             UINT64 *out_age_ms);
INT32 hw_mon_read_handle_i64(HwMonHandle handle, UINT64 max_age_ms, INT64 *out,
                             UINT64 *out_age_ms);

/* ------------------------------------------------ 批量 / 控制 / 掩码 ---------- */
/* 节点目录：每行 TSV "path\tgroup\tunit\tkind\tperms\tlevel\tenabled\n"
 * （perms=r/w/rw，level=1/2/4，enabled=0/1）。**包含被掩码关闭的节点**。
 * prefix 为 NULL/"" 表示全部。返回写入字节数（不含结尾 NUL）。 */
UINTN hw_mon_list(const CHAR8 *prefix, CHAR8 *buf, UINTN cap);
/* 节点快照：每行 TSV "path\tgroup\tunit\tvalue\n"，value 内 \ \t \n \r 已转义。
 * query 为 NULL/"" 表示全量，否则按前缀匹配。**被掩码关闭的节点整条跳过。** */
UINTN hw_mon_read(const CHAR8 *query, CHAR8 *buf, UINTN cap);
/* 一行紧凑 KV（USB `stats`）："STATS v=3 path=value ...\r\n"，只含数值节点。 */
UINTN hw_mon_format_kv(CHAR8 *buf, UINTN cap);
/* 已注册节点数（诊断/单测用）。 */
UINTN hw_mon_node_count(VOID);

/* 写节点：无 PERM_W、write_fn==NULL 或当前掩码关闭 → HW_MON_EACCES；
 * 节点不存在 → HW_MON_ENOENT；否则返回 write_fn 的返回值（0 或负 errno）。 */
INT32 hw_mon_write(const CHAR8 *path, const CHAR8 *val, UINTN len);

/* "all"/NULL/"*" = 设全部已知 group + 新建 group 的默认掩码；否则只设该 group
 * （group 不存在时创建，便于驱动在注册节点之前先声明默认级别）。 */
BOOL hw_mon_set_mask(const CHAR8 *group_or_all, UINT32 mask);
/* 未登记 group 返回默认掩码（HW_MON_LVL_BASIC）。 */
UINT32 hw_mon_get_mask(const CHAR8 *group);
/* 热路径快速判断：一次原子读 + 名字比较。 */
BOOL hw_mon_enabled(const CHAR8 *group, UINT32 level);
/* 每个 group 一行 "name=0x<hex>\n"，末尾 "*=0x<hex>\n" 是默认掩码。 */
UINTN hw_mon_format_masks(CHAR8 *buf, UINTN cap);

/* ---------------------------------------------------------------- 日志源 ---- */
BOOL hw_mon_log_register(const HwMonLogSourceDesc *desc);
BOOL hw_mon_log_unregister(const CHAR8 *name);
/* 每行一个源名，"\n" 结尾。 */
UINTN hw_mon_log_list(CHAR8 *buf, UINTN cap);
INT32 hw_mon_log_read(const CHAR8 *source, UINT64 cursor, CHAR8 *dst, UINTN cap,
                      UINT64 *out_next, UINT64 *out_lost, UINTN *out_len);

/* ---------------------------------------------------- 生命周期 / 控制台 ------ */
/* 原子一次幂等：注册内建 providers + "klog" 日志源 + 五个 runtime sysctl OID。
 * 开机路径（Display 的 module_init / USB 控制台 bring-up）调用一次即可。 */
VOID hw_mon_init(VOID);

/* `hwmon.*` 命令族：hwmon.list [prefix] | hwmon.read [query] | hwmon.logs |
 *                        hwmon.log [src] [cursor|tail] [max] |
 *                        hwmon.mask [group|all] [mask] | hwmon.write <path> <value> |
 *                        hwmon.help
 * 只认领 `hwmon.` 前缀，返回 TRUE 表示已应答。 */
BOOL hw_mon_handle_command(const CHAR8 *raw, HwMonPrintFn out, VOID *ctx);

#ifdef __cplusplus
}
#endif

#endif /* HW_MONITOR_H */
