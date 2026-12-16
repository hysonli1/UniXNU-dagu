/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHook —— 系统服务 Hook 的**冻结内核侧 C ABI**（package/core/SysHook）。
 *
 * 为什么单独一层：`bsd/kern/kern_exec.c` 里原本为 audio / lockdown / bt / wifi 各叠了一条
 * `dagu-*-mount.patch`（4 条、10 个裸全局 `int dagu_*_{stage,status}`）。每加一条用户态 Hook
 * 就要改 XNU 源码、重编内核。SysHook 把这些收敛成"内核侧 ~45 行固定薄钩子 + 本归档里
 * 表/清单驱动的循环"：`native_gpu_addon_prepare()` 弱调用一次 `dagu_syshook_mount_all()`，
 * 之后新增 Hook 只需要新的 `hooks.manifest` 行（或新 OS Profile 静态表），内核不再变。
 *
 * 三层硬约束（与 package/core/Common、package/drivers/Performance/epss 同规格）：
 *   1. **零 XNU 私有头**：本头只 `#include "types.h"`。proc_t / mount_args / copyout /
 *      native_bindfs_boot_mount / vnode_open / PE_parse_boot_argn 这些内核类型与符号全部留在
 *      kern_exec.c 的补丁体里，通过下面的 `SysHookKernelOps` 回调表进来。
 *   2. **零堆分配、零静态构造器**：本归档被 `-force_load` 进内核，任何 `__mod_init_func` 槽
 *      或 `__GLOBAL__sub_I_*` 都会在内核表/窗口还不存在时运行。所有状态是 .bss 定长数组。
 *   3. **只用 types.h 的宽度类型**：不手写 `uint32_t`/`size_t`。
 *
 * 日期：2026-12（Phase 1：清单驱动 + 内置硬表兜底，与今日 6 条挂载 100% 等价）。
 */
#ifndef SYSHOOK_SYSHOOK_H
#define SYSHOOK_SYSHOOK_H

#include "types.h"

/* types.h 只给 BOOL 类型（C=_Bool / C++=bool）不给值；与 EDK2 的 TRUE/FALSE 共存，
 * 因此加 ifndef 守卫而不是重新定义。 */
#ifndef TRUE
#define TRUE  ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 容量上限 -----
 * 这几个数同时是**内核栈/静态缓冲契约**：
 *   - name  ≤ 31 B（HWMonitor 路径 "hook." + name + ".status" = 43 B < HW_MON_MAX_PATH 48 B）；
 *   - src   < 160 B（BINDFS 单条源目录，与 addon 条目同一上限）；
 *   - target< 224 B（kern_exec.c 里 path 在 scratch+0x20、data 在 +0x100，间距就是 224 B，
 *                    内核侧对 point_size 做 <= 0xE0 的防御）；
 *   - keeper/probe < 160 B；
 *   - manifest 一次读入 ≤ 8191 B + NUL（单页 + 静态缓冲安全上限，与 dagu_cat 一致）。 */
#define SYSHOOK_MAX_MOUNTS      24u
#define SYSHOOK_MAX_NAME        32u
#define SYSHOOK_MAX_PATH        160u
#define SYSHOOK_MAX_POINT       224u
#define SYSHOOK_MANIFEST_MAX    8192u
#define SYSHOOK_MANIFEST_PATH   "/private/var/ngpu/hooks.manifest"

/* 内核侧提供的最小回调表。
 *
 * 所有 XNU 私有结构（proc_t / mount_args / copyout / native_bindfs_boot_mount / vnode_open /
 * PE_parse_boot_argn）都封装在 kern_exec.c 内，本归档只认这 5 个函数指针。这样
 * package/core/SysHook 的任何 TU 都不需要内核头，host 单测也能用一个假 ops 全路径驱动。 */
typedef struct SysHookKernelOps {
    /* 执行单次 bindfs MNT_RDONLY|MNT_UNION 挂载（内核侧同步复用 scratch+0x600，并在 mount
     * 前后置位/清零 native_bindfs_boot_mount 以保留 BINDM_FORCE_ROOT 语义）。
     * stage 语义与原 native_gpu_addon_mount 逐项等价：
     *   1=源缺失(自门控跳过), 2=源就绪, 3=mount成功, 4=keeper可见, 5=probe可见。
     * source/point 的长度**含结尾 NUL**（与 patch 里的 sizeof(...) 一致），keeper/probe 传
     * NUL 结尾字符串。out_stage/out_status 必须由实现写入（失败时也不能保持未初始化）。 */
    VOID (*union_mount)(VOID *proc_ctx, UINT64 scratch,
                        const CHAR8 *source, UINTN source_size,
                        const CHAR8 *point, UINTN point_size,
                        const CHAR8 *keeper, const CHAR8 *probe,
                        INT32 *out_stage, INT32 *out_status);

    /* 读取单个只读文本文件（如 /private/var/ngpu/hooks.manifest）：最多写入 cap-1 字节并补 NUL。
     * 返回 0 表示成功，负值表示 -errno（如 -ENOENT → 回退内置挂载表）。 */
    INT32 (*read_file)(VOID *proc_ctx, const CHAR8 *path,
                       CHAR8 *buf, UINTN cap, UINTN *out_len);

    /* 读取 uint32 boot arg；存在返回 TRUE 并写入 *out_val，否则 FALSE。 */
    BOOL (*boot_arg_u32)(const CHAR8 *name, UINT32 *out_val);

    /* 读取字符串 boot arg（用于 syshook-skip=<name> 应急跳过单条 hook）。 */
    BOOL (*boot_arg_str)(const CHAR8 *name, CHAR8 *buf, UINTN cap);

    /* 内核日志回调（映射到 printf）。 */
    VOID (*log_line)(const CHAR8 *line);
} SysHookKernelOps;

/* 开机预 launchd 唯一入口：由 kern_exec.c 的 native_gpu_addon_prepare() 弱调用。
 * 返回实际尝试挂载的条目数（>=0；boot arg / syshook-skip / 源缺失都不计入）。 */
INT32 dagu_syshook_mount_all(VOID *proc_ctx, UINT64 scratch,
                             const SysHookKernelOps *ops);

/* 查询某条挂载结果（供驱动/控制台使用，替代散落的 extern int dagu_*_stage）。
 * 找到返回 TRUE；未找到返回 FALSE 且 *out_stage / *out_status 置 0（NULL 允许）。 */
BOOL dagu_syshook_get_mount_status(const CHAR8 *name,
                                   INT32 *out_stage, INT32 *out_status);

/* 硬件驱动角色枚举 —— 驱动只声明角色，不硬编码 OS 进程名。 */
typedef enum SysHookSandboxRole {
    SYSHOOK_ROLE_GPU       = 0,
    SYSHOOK_ROLE_BACKLIGHT = 1,
    SYSHOOK_ROLE_AUDIO     = 2,
    SYSHOOK_ROLE_VIDEO     = 3,
    SYSHOOK_ROLE_SENSORS   = 4,
    SYSHOOK_ROLE_COUNT
} SysHookSandboxRole;

/* 返回当前 OS Profile 对该角色应设置的 NativeSandboxGrantProcess 逗号分隔串；
 * 返回 NULL 表示该角色在当前 OS 无需额外沙箱放行。
 * 调用纪律（与 iokit/Kernel/IOUserClient.cpp 的 16 字符匹配实现一致）：
 *   - 只认逗号分隔、大小写敏感、无通配符；
 *   - 每项必须能放进 proc_selfname() 的 16 字符比较窗口（见 profiles/ 里的截断名注释）；
 *   - 驱动必须在 registerService() **之前**取串并 setProperty。 */
const CHAR8 *dagu_syshook_sandbox_clients(SysHookSandboxRole role);

/* 返回 OS 强耦合服务属性（GPU 的 MetalPluginName / MetalPluginClassName）。 */
const CHAR8 *dagu_syshook_gpu_metal_plugin_name(VOID);
const CHAR8 *dagu_syshook_gpu_metal_plugin_class(VOID);

/* USB 控制台命令族 `syshook.*`（syshook.status | syshook.sandbox | syshook.help）。
 * 只认领 `syshook.` 前缀：其它前缀返回 FALSE，未知子命令打印用法并返回 TRUE。 */
BOOL dagu_syshook_handle_command(const CHAR8 *cmd, CHAR8 *out, UINTN cap);

/* ------------------------------- 内部（core 之间使用，非冻结 ABI） -------------------------------
 * SysHookMount.cpp 拥有"本次挂载状态表"，SysHookConsole.cpp 的 syshook.status 读它。
 * 公开 ABI 只有上面的 dagu_syshook_*；下面这些刻意不带 dagu_ 前缀，方便一眼分清哪些是
 * 跨归档接口、哪些只是本目录两三个 TU 之间的约定。 */
#define SYSHOOK_MODE_MAX 16u

UINTN SysHookMountRecordCount(VOID);
const CHAR8 *SysHookMountMode(VOID);
/* index 越界、out_* 为 NULL 都安全；返回 FALSE 表示这一格没有记录。
 * name 是指向静态记录的借用指针（不会释放），调用方不得写它。 */
BOOL SysHookMountRecordAt(UINTN index, const CHAR8 **out_name,
                          INT32 *out_stage, INT32 *out_status, BOOL *out_skipped);

#if defined(DAGU_SYSHOOK_HOST_TEST)
/* host 单测复位：清空静态状态表 / 模式 / 缓存的 HWMonitor 句柄，让下一轮 mount_all 像首次
 * 一样登记节点。生产路径不调用（也编不进去）。 */
VOID dagu_syshook_reset_for_test(VOID);
#endif

#ifdef __cplusplus
}
#endif

#endif /* SYSHOOK_SYSHOOK_H */
