/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 内建基础 providers 实现：sys.uptime_ms / cpu.<N>.mhz（逐核）/ cpu.count / mem.*。
 *
 * 全部是 Pull 节点（read_u64_fn）：HUD 每帧只问自己需要的几个数值，不格式化任何字符串；
 * 控制台/sysctl 走同一批回调，因此两条路永远看到同一个数。
 *
 * 100% 只读：EPSS 三域 LAZY mmap（三态原子守卫 + IRQ 屏蔽时拒绝 map），内存读 XNU 计数器，
 * 任何一个子系统没起来都安全地报 0。
 */
#include "DaguSysProviders.h"

#include "../DaguMonitor.h"
#include "../core/DaguNodeRegistry.h"

#if defined(DAGU_MONITOR_HOST_TEST)

/* host 单测没有 XNU：providers 不注册任何节点（测试自己造需要的节点）。 */
extern "C" VOID dagu_sys_providers_register(VOID) {}

#else /* 内核 */

#include <kern/clock.h>
#include <mach/vm_types.h>

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern UINT32 vm_page_free_count;
extern UINT32 vm_page_active_count;
extern UINT32 vm_page_inactive_count;
extern UINT32 vm_page_wire_count;
extern UINT32 vm_page_speculative_count;
}

namespace {

/* SM8250 EPSS 频率域（kona.dtsi:322-325）。 */
constexpr UINT64 kEpssBasePhys[3] = {0x18591000ULL, 0x18592000ULL, 0x18593000ULL};
constexpr UINT32 kEpssWindowBytes = 0x1000u;
constexpr UINT32 kEpssRegDomainState = 0x020u;  /* bits[7:0] = LVAL（x 19.2 MHz） */
constexpr UINT32 kEpssRegFreqLutTable = 0x100u; /* qcom,lut-row-size = 4 */
constexpr UINT32 kEpssRegPerfState = 0x320u;
constexpr UINT32 kEpssLutRowBytes = 4u;
constexpr UINT32 kEpssLutMaxEntries = 40u;
constexpr UINT32 kEpssAltClkMhz = 300u;

UINT32 gEpssState; /* 0=未映射 1=映射中 2=完成 */
volatile UINT32 *gEpssVirt[3];
UINT32 gProvidersInited;

/* 对外契约是 **per-core**：`cpu.<N>.mhz`，与 Linux/Android 的
 * /sys/devices/system/cpu/cpuN/cpufreq/scaling_cur_freq 一一对应。SM8250 的 EPSS 只有 3 个
 * 频率域（0..3 -> 域 0、4..6 -> 域 1、7 -> 域 2），那是**本 provider 的内部映射细节**：
 * 未来换成逐核独立调频的 SoC 时，只要改这张表，上层消费者（HUD / 控制台 / sysctl / 前端）
 * 一个字节都不用动。 */
constexpr UINT32 kCpuCount = 8u;
UINT32 gCoreIndex[kCpuCount] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u};
UINT32 gCpuCountValue = kCpuCount;

/* 对外契约是 per-core（与 Linux/Android 的 cpuN/cpufreq 一一对应）；3 域只是本 SoC 的
 * 内部映射。换 SoC 只改这张表，上层消费者一个字节都不用动。 */
const UINT8 kEpssDomainOfCore[kCpuCount] = {0u, 0u, 0u, 0u, 1u, 1u, 1u, 2u};

const CHAR8 *const kCoreFreqPaths[kCpuCount] = {
    "cpu.0.freq_mhz", "cpu.1.freq_mhz", "cpu.2.freq_mhz", "cpu.3.freq_mhz",
    "cpu.4.freq_mhz", "cpu.5.freq_mhz", "cpu.6.freq_mhz", "cpu.7.freq_mhz",
};
const CHAR8 *const kCoreDomainPaths[kCpuCount] = {
    "cpu.0.domain", "cpu.1.domain", "cpu.2.domain", "cpu.3.domain",
    "cpu.4.domain", "cpu.5.domain", "cpu.6.domain", "cpu.7.domain",
};

BOOL IrqsMasked(VOID)
{
    UINT64 daif = 0;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    return (daif & (1ULL << 7)) != 0ULL;
}

VOID EnsureEpssMapped(VOID)
{
    const UINT32 state = __atomic_load_n(&gEpssState, __ATOMIC_ACQUIRE);
    if (state == 2u || state == 1u) return;
    /* 中断关闭时绝不调 ml_io_map()。 */
    if (IrqsMasked()) return;

    UINT32 expected = 0u;
    if (!__atomic_compare_exchange_n(&gEpssState, &expected, 1u, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return;
    }
    for (UINT32 i = 0; i < 3u; ++i) {
        const vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kEpssBasePhys[i]),
                                         static_cast<vm_size_t>(kEpssWindowBytes));
        gEpssVirt[i] = va ? reinterpret_cast<volatile UINT32 *>(va) : nullptr;
    }
    __atomic_store_n(&gEpssState, 2u, __ATOMIC_RELEASE);
}

UINT32 ReadClusterMhz(UINT32 cluster)
{
    if (cluster >= 3u) return 0u;
    if (__atomic_load_n(&gEpssState, __ATOMIC_ACQUIRE) != 2u) return 0u;
    volatile UINT32 *base = gEpssVirt[cluster];
    if (base == nullptr) return 0u;

    /* 主路径：REG_DOMAIN_STATE bits[7:0] = 活跃硬件 LVAL（反映 DCVSH）。 */
    const UINT32 lval = base[kEpssRegDomainState / 4u] & 0xFFu;
    if (lval > 0u) return (lval * 192u + 5u) / 10u;

    /* 回退：REG_PERF_STATE -> REG_FREQ_LUT_TABLE[idx]。 */
    const UINT32 perfIdx = base[kEpssRegPerfState / 4u] & 0x3Fu;
    if (perfIdx < kEpssLutMaxEntries) {
        const UINT32 lut = base[(kEpssRegFreqLutTable + perfIdx * kEpssLutRowBytes) / 4u];
        const UINT32 src = (lut >> 30) & 3u;
        const UINT32 lutLval = lut & 0xFFu;
        if (src != 0u && lutLval != 0u) return (lutLval * 192u + 5u) / 10u;
        if (src == 0u && lut != 0u) return kEpssAltClkMhz;
    }
    return 0u;
}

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

/* 逐核频率：core -> EPSS 域是 provider 内部的一跳查表。 */
BOOL ReadCoreFreqCb(VOID *ctx, UINT64 *out)
{
    const UINT32 core = *static_cast<const UINT32 *>(ctx);
    if (core >= kCpuCount) return false;
    EnsureEpssMapped();
    *out = static_cast<UINT64>(ReadClusterMhz(kEpssDomainOfCore[core]));
    return true;
}

/* 逐核所属 EPSS 域（DETAIL：默认关闭，前端要看"谁和谁同频"时才打开）。 */
BOOL ReadCoreDomainCb(VOID *ctx, UINT64 *out)
{
    const UINT32 core = *static_cast<const UINT32 *>(ctx);
    if (core >= kCpuCount) return false;
    *out = static_cast<UINT64>(kEpssDomainOfCore[core]);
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
                  DaguMonReadU64Fn fn, VOID *ctx)
{
    DaguMonNodeDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = DAGU_MON_PULL;
    desc.level = level;
    desc.read_u64_fn = fn;
    desc.ctx = ctx;
    (VOID)dagu_mon_register(&desc);
}

} /* namespace */

extern "C" VOID dagu_sys_providers_register(VOID)
{
    if (__atomic_exchange_n(&gProvidersInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    /* ---- sys：板级身份 ---- */
    (VOID)dagu_mon_register_str("sys.board", "sys", "", DAGU_MON_LVL_BASIC, "dagu");
    (VOID)dagu_mon_register_str("sys.soc", "sys", "", DAGU_MON_LVL_BASIC, "SM8250-AC");
    (VOID)dagu_mon_register_str("sys.os", "sys", "", DAGU_MON_LVL_BASIC, "UniXNU iPadOS");
    RegisterPull("sys.uptime_ms", "sys", "ms", DAGU_MON_LVL_BASIC, &ReadUptimeMs, nullptr);

    /* ---- cpu：per-core 契约 + 型号 + 域（DETAIL） ---- */
    (VOID)dagu_mon_register_str("cpu.model", "cpu", "", DAGU_MON_LVL_BASIC, "Kryo 585");
    RegisterPull("cpu.count", "cpu", "", DAGU_MON_LVL_BASIC, &ReadCpuCount, nullptr);
    for (UINT32 core = 0; core < kCpuCount; ++core) {
        RegisterPull(kCoreFreqPaths[core], "cpu", "MHz", DAGU_MON_LVL_BASIC, &ReadCoreFreqCb,
                     &gCoreIndex[core]);
        RegisterPull(kCoreDomainPaths[core], "cpu", "", DAGU_MON_LVL_DETAIL, &ReadCoreDomainCb,
                     &gCoreIndex[core]);
    }

    /* ---- mem：BASIC 只有 free/wired（前端总览够用），其余按需 ---- */
    RegisterPull("mem.free_kb", "mem", "KB", DAGU_MON_LVL_BASIC, &ReadMemFree, nullptr);
    RegisterPull("mem.wired_kb", "mem", "KB", DAGU_MON_LVL_BASIC, &ReadMemWired, nullptr);
    RegisterPull("mem.active_kb", "mem", "KB", DAGU_MON_LVL_DETAIL, &ReadMemActive, nullptr);
    RegisterPull("mem.inactive_kb", "mem", "KB", DAGU_MON_LVL_DETAIL, &ReadMemInactive, nullptr);
    RegisterPull("mem.speculative_kb", "mem", "KB", DAGU_MON_LVL_DETAIL, &ReadMemSpeculative,
                 nullptr);
    RegisterPull("mem.page_size", "mem", "B", DAGU_MON_LVL_DEBUG, &ReadPageSize, nullptr);
}

#endif /* DAGU_MONITOR_HOST_TEST */
