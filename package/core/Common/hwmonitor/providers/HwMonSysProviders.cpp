/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内建基础 providers 实现：sys.* / cpu.model / cpu.count / mem.*。
 *
 * 全部是 Pull 节点（read_u64_fn）：HUD 每帧只问自己需要的几个数值，不格式化任何字符串；
 * 控制台/sysctl 走同一批回调，因此两条路永远看到同一个数。
 *
 * 100% 只读：内存读 XNU 计数器，任何一个子系统没起来都安全地报 0。
 *
 * `cpu.<N>.freq_mhz` / `cpu.<N>.domain` **不在这里**：EPSS 三域 MMIO 的唯一映射者迁到了
 * package/drivers/Performance/epss（libDaguEpss.a），由它在初始化、切频、切模式和 reset 之后把逐核值
 * publish 进 HWMonitor（BASIC 频率 + DETAIL 域）。本 provider 因此不再持有 0x18591000.. 的
 * 第二份映射，也没有 LAZY mmap 的三态守卫和 IRQ 屏蔽判断。
 */
#include "HwMonSysProviders.h"

#include "../HWMonitor.h"
#include "../core/HwMonRegistry.h"

#if defined(HW_MONITOR_HOST_TEST)

/* host 单测没有 XNU：providers 不注册任何节点（测试自己造需要的节点）。 */
extern "C" VOID hw_mon_sys_providers_register(VOID) {}

#else /* 内核 */

#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/vm_types.h>

extern "C" {
extern UINT32 vm_page_free_count;
extern UINT32 vm_page_active_count;
extern UINT32 vm_page_inactive_count;
extern UINT32 vm_page_wire_count;
extern UINT32 vm_page_speculative_count;
}

namespace {

UINT32 gProvidersInited;

/* 对外契约是 **per-core**：`cpu.<N>`，路径与 Linux/Android 的
 * /sys/devices/system/cpu/cpuN/cpufreq/scaling_cur_freq 一一对应。逐核频率/域的节点与句柄
 * 现在归 package/drivers/Performance/epss（EPSS 唯一的 MMIO 映射者），本 provider 只留型号与核数。 */
constexpr UINT32 kCpuCount = 8u;
UINT32 gCpuCountValue = kCpuCount;

UINT64 PageSizeBytes(VOID)
{
    const vm_size_t pg = __atomic_load_n(&page_size, __ATOMIC_RELAXED);
    return pg ? static_cast<UINT64>(pg) : 4096ULL;
}

UINT64 PagesToKb(UINT32 pages)
{
    return (static_cast<UINT64>(pages) * PageSizeBytes()) / 1024ULL;
}

/* ------------------------------------------------------------------ Pull ---- */

BOOL ReadUptimeMs(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    *out = ns / 1000000ULL;
    return true;
}

BOOL ReadCpuCount(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = static_cast<UINT64>(gCpuCountValue);
    return true;
}

BOOL ReadMemFree(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = PagesToKb(__atomic_load_n(&vm_page_free_count, __ATOMIC_RELAXED));
    return true;
}

BOOL ReadMemActive(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = PagesToKb(__atomic_load_n(&vm_page_active_count, __ATOMIC_RELAXED));
    return true;
}

BOOL ReadMemInactive(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = PagesToKb(__atomic_load_n(&vm_page_inactive_count, __ATOMIC_RELAXED));
    return true;
}

BOOL ReadMemWired(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = PagesToKb(__atomic_load_n(&vm_page_wire_count, __ATOMIC_RELAXED));
    return true;
}

BOOL ReadMemSpeculative(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = PagesToKb(__atomic_load_n(&vm_page_speculative_count, __ATOMIC_RELAXED));
    return true;
}

BOOL ReadPageSize(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = PageSizeBytes();
    return true;
}

VOID RegisterPull(const CHAR8 *path, const CHAR8 *group, const CHAR8 *unit, UINT32 level,
                  HwMonReadU64Fn fn, VOID *ctx)
{
    HwMonNodeDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = HW_MON_PULL;
    desc.level = level;
    desc.read_u64_fn = fn;
    desc.ctx = ctx;
    (VOID)hw_mon_register(&desc);
}

} /* namespace */

extern "C" VOID hw_mon_sys_providers_register(VOID)
{
    if (__atomic_exchange_n(&gProvidersInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    /* ---- sys：板级身份 ---- */
    (VOID)hw_mon_register_str("sys.board", "sys", "", HW_MON_LVL_BASIC, "dagu");
    (VOID)hw_mon_register_str("sys.soc", "sys", "", HW_MON_LVL_BASIC, "SM8250-AC");
    (VOID)hw_mon_register_str("sys.os", "sys", "", HW_MON_LVL_BASIC, "UniXNU iPadOS");
    RegisterPull("sys.uptime_ms", "sys", "ms", HW_MON_LVL_BASIC, &ReadUptimeMs, nullptr);

    /* ---- cpu：型号 + 核数 ----
     * 逐核 `cpu.<N>.freq_mhz`（BASIC）/ `cpu.<N>.domain`（DETAIL）由 package/drivers/Performance/epss
     * 注册并 publish：EPSS 三域的唯一映射者在那里，本 provider 不再直读 MMIO。消费者按 path
     * 读，句柄/发布者换人不需要改一行。 */
    (VOID)hw_mon_register_str("cpu.model", "cpu", "", HW_MON_LVL_BASIC, "Kryo 585");
    RegisterPull("cpu.count", "cpu", "", HW_MON_LVL_BASIC, &ReadCpuCount, nullptr);

    /* ---- mem：BASIC 只有 free/wired（前端总览够用），其余按需 ---- */
    RegisterPull("mem.free_kb", "mem", "KB", HW_MON_LVL_BASIC, &ReadMemFree, nullptr);
    RegisterPull("mem.wired_kb", "mem", "KB", HW_MON_LVL_BASIC, &ReadMemWired, nullptr);
    RegisterPull("mem.active_kb", "mem", "KB", HW_MON_LVL_DETAIL, &ReadMemActive, nullptr);
    RegisterPull("mem.inactive_kb", "mem", "KB", HW_MON_LVL_DETAIL, &ReadMemInactive, nullptr);
    RegisterPull("mem.speculative_kb", "mem", "KB", HW_MON_LVL_DETAIL, &ReadMemSpeculative,
                 nullptr);
    RegisterPull("mem.page_size", "mem", "B", HW_MON_LVL_DEBUG, &ReadPageSize, nullptr);
}

#endif /* HW_MONITOR_HOST_TEST */
