// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only kernel telemetry collector for Xiaomi Pad 5 Pro 12.4 (dagu, SM8250-AC).
//
// Sources:
//   * Uptime     : mach_absolute_time() + absolutetime_to_nanoseconds()
//   * CPU freq   : SM8250 EPSS domains 0/1/2 (0x18591000/2000/3000, kona.dtsi:322-325),
//                  REG_DOMAIN_STATE (0x020) * 19.2 MHz, fallback REG_PERF_STATE (0x320) +
//                  REG_FREQ_LUT_TABLE (0x100, stride 4) (qcom-cpufreq-hw.c:127-137, 468-475)
//   * GPU        : dagu_gpu_get_monitor_stats() (package/Adreno650/service/A650Publish.cpp)
//   * Display    : dagu_display_get_monitor_stats() (package/Display/DaguDisplayGlue.cpp)
//   * Backlight  : dagu_backlight_stats[8] (package/Backlight/DaguBacklightProbe.cpp)
//   * Memory     : XNU vm_page_{free,active,inactive,wire,speculative}_count + page_size
//
// Constraints:
//   * 100% read-only (never writes any hardware register).
//   * Zero dynamic allocation, zero locks, pure integer math (-mgeneral-regs-only safe).
//   * Any uninitialized subsystem or unmapped MMIO window safely reports 0.

/* A kernel TU: the XNU headers first (they define vm_offset_t/vm_size_t and page_size), then
 * the board headers. DaguMonitor.h is the one ABI both this file and package/UsbDagu consume;
 * it pulls package/common/types.h (UINT32/UINT64/UINTN/CHAR8/BOOL/VOID), so the -I list of
 * scripts/dagu/dagu-usb.py must carry package/common. */
#include "DaguMonitor.h"

#include <kern/clock.h>
#include <mach/vm_types.h>
#include <string.h>

extern "C" {
INT32 snprintf(CHAR8 *, UINTN, const CHAR8 *, ...) __printflike(3, 4);

/* XNU kernel symbols verified against kernel.macho via nm. */
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern UINT32 vm_page_free_count;
extern UINT32 vm_page_active_count;
extern UINT32 vm_page_inactive_count;
extern UINT32 vm_page_wire_count;
extern UINT32 vm_page_speculative_count;

/* Board subsystem read-only getters (weak_import so standalone archives stay safe). */
extern VOID dagu_display_get_monitor_stats(UINT64 *copy_calls,
                                           UINT64 *transfer_calls,
                                           UINT64 *retire_calls,
                                           UINT64 *vsync_events,
                                           UINT32 *vsync_hz,
                                           UINT64 *copy_us_last,
                                           UINT64 *copy_us_total) __attribute__((weak_import));

extern VOID dagu_gpu_get_monitor_stats(UINT32 *active,
                                       UINT32 *req_mhz,
                                       UINT64 *busy_ticks,
                                       UINT32 *fences) __attribute__((weak_import));

extern volatile INT32 dagu_backlight_stats[8] __attribute__((weak_import));
}

namespace {

/* SM8250 EPSS frequency domains (refs/dagu/kernel_devicetree/qcom/kona.dtsi:322-325). */
constexpr UINT64 kEpssBasePhys[DAGU_MONITOR_CPU_CLUSTERS] = {
    0x18591000ULL, /* domain 0: CPU0-3 (little) */
    0x18592000ULL, /* domain 1: CPU4-6 (big) */
    0x18593000ULL, /* domain 2: CPU7   (prime) */
};
constexpr UINT32 kEpssWindowBytes     = 0x1000u;
constexpr UINT32 kEpssRegDomainState  = 0x020u; /* bits[7:0] = LVAL (x 19.2 MHz) */
constexpr UINT32 kEpssRegFreqLutTable = 0x100u; /* qcom,lut-row-size = 4 */
constexpr UINT32 kEpssRegPerfState    = 0x320u; /* current LUT index */
constexpr UINT32 kEpssLutRowBytes     = 4u;
constexpr UINT32 kEpssLutMaxEntries   = 40u;
constexpr UINT32 kEpssAltClkMhz       = 300u;   /* GPLL0 / 2 fallback */
constexpr UINT32 kBacklightMaxLevel   = 2047u;

/* Lazy one-time EPSS mapping state: 0 = unmapped, 1 = mapping in progress, 2 = done. */
static UINT32 gEpssState = 0u;
static volatile UINT32 *gEpssVirt[DAGU_MONITOR_CPU_CLUSTERS] = {nullptr, nullptr, nullptr};

static inline BOOL irqsMasked()
{
    UINT64 daif = 0;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    return (daif & (1ULL << 7)) != 0ULL;
}

static VOID ensureEpssMapped()
{
    const UINT32 state = __atomic_load_n(&gEpssState, __ATOMIC_ACQUIRE);
    if (state == 2u || state == 1u) return;
    /* Never attempt ml_io_map() with interrupts disabled. */
    if (irqsMasked()) return;

    UINT32 expected = 0u;
    if (!__atomic_compare_exchange_n(&gEpssState, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    for (UINT32 i = 0; i < DAGU_MONITOR_CPU_CLUSTERS; ++i) {
        const vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kEpssBasePhys[i]),
                                         static_cast<vm_size_t>(kEpssWindowBytes));
        gEpssVirt[i] = va ? reinterpret_cast<volatile UINT32 *>(va) : nullptr;
    }

    __atomic_store_n(&gEpssState, 2u, __ATOMIC_RELEASE);
}

static UINT32 readClusterMhz(UINT32 cluster)
{
    if (cluster >= DAGU_MONITOR_CPU_CLUSTERS) return 0u;
    if (__atomic_load_n(&gEpssState, __ATOMIC_ACQUIRE) != 2u) return 0u;
    volatile UINT32 *base = gEpssVirt[cluster];
    if (!base) return 0u;

    /* Primary: REG_DOMAIN_STATE bits[7:0] = active hardware LVAL (reflects DCVSH). */
    const UINT32 domainState = base[kEpssRegDomainState / 4u];
    const UINT32 lval = domainState & 0xFFu;
    if (lval > 0u) {
        return (lval * 192u + 5u) / 10u;
    }

    /* Fallback: REG_PERF_STATE -> REG_FREQ_LUT_TABLE[idx]. */
    const UINT32 perfIdx = base[kEpssRegPerfState / 4u] & 0x3Fu;
    if (perfIdx < kEpssLutMaxEntries) {
        const UINT32 lut = base[(kEpssRegFreqLutTable + perfIdx * kEpssLutRowBytes) / 4u];
        const UINT32 src = (lut >> 30) & 3u;
        const UINT32 lutLval = lut & 0xFFu;
        if (src != 0u && lutLval != 0u) {
            return (lutLval * 192u + 5u) / 10u;
        }
        if (src == 0u && lut != 0u) {
            return kEpssAltClkMhz;
        }
    }
    return 0u;
}

static UINT64 sampleUptimeMs()
{
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static UINTN clampSnprintfLen(INT32 rc, UINTN bufLen)
{
    if (rc <= 0 || bufLen == 0u) return 0u;
    const UINTN n = static_cast<UINTN>(rc);
    return (n >= bufLen) ? (bufLen - 1u) : n;
}

}  // namespace

extern "C" VOID dagu_monitor_sample(DaguMonitorSnapshot *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->version = DAGU_MONITOR_SNAPSHOT_VERSION;
    out->size = static_cast<UINT32>(sizeof(*out));
    out->uptime_ms = sampleUptimeMs();

    ensureEpssMapped();
    for (UINT32 i = 0; i < DAGU_MONITOR_CPU_CLUSTERS; ++i) {
        out->cpu_mhz[i] = readClusterMhz(i);
    }

    if (&dagu_gpu_get_monitor_stats) {
        dagu_gpu_get_monitor_stats(&out->gpu_active, &out->gpu_req_mhz,
                                   &out->gpu_busy_ticks, &out->gpu_fences);
    }

    if (&dagu_display_get_monitor_stats) {
        dagu_display_get_monitor_stats(&out->disp_copy, &out->disp_transfer,
                                       &out->disp_retire, &out->disp_vsync,
                                       &out->disp_vsync_hz, &out->disp_copy_us_last,
                                       &out->disp_copy_us_total);
    }

    out->bl_max = kBacklightMaxLevel;
    if (dagu_backlight_stats) {
        const INT32 stage = __atomic_load_n(&dagu_backlight_stats[0], __ATOMIC_RELAXED);
        const INT32 level = __atomic_load_n(&dagu_backlight_stats[2], __ATOMIC_RELAXED);
        out->bl_stage = static_cast<UINT32>(stage);
        out->bl_val = (level > 0) ? static_cast<UINT32>(level) : 0u;
        if (out->bl_val > kBacklightMaxLevel) out->bl_val = kBacklightMaxLevel;
    }

    out->mem_free_pages = __atomic_load_n(&vm_page_free_count, __ATOMIC_RELAXED);
    out->mem_active_pages = __atomic_load_n(&vm_page_active_count, __ATOMIC_RELAXED);
    out->mem_inactive_pages = __atomic_load_n(&vm_page_inactive_count, __ATOMIC_RELAXED);
    out->mem_wire_pages = __atomic_load_n(&vm_page_wire_count, __ATOMIC_RELAXED);
    out->mem_speculative_pages = __atomic_load_n(&vm_page_speculative_count, __ATOMIC_RELAXED);
    const vm_size_t pg = __atomic_load_n(&page_size, __ATOMIC_RELAXED);
    out->mem_page_size = pg ? static_cast<UINT32>(pg) : 4096u;
}

extern "C" UINTN dagu_monitor_format_kv(const DaguMonitorSnapshot *s, CHAR8 *buf, UINTN buf_len)
{
    if (!s || !buf || buf_len == 0u) return 0u;
    const INT32 n = snprintf(
        buf, buf_len,
        "STATS v=%u up_ms=%llu cpu0=%u cpu1=%u cpu2=%u "
        "gpu_on=%u gpu_mhz=%u gpu_busy=%llu gpu_fence=%u "
        "disp_cp=%llu disp_tx=%llu disp_ret=%llu disp_vs=%llu disp_hz=%u "
        "disp_cp_us=%llu disp_cp_tot_us=%llu "
        "bl=%u bl_max=%u "
        "mem_free=%llu mem_act=%llu mem_inact=%llu mem_wire=%llu mem_spec=%llu mem_pg=%u\r\n",
        s->version,
        static_cast<UINT64>(s->uptime_ms),
        s->cpu_mhz[0], s->cpu_mhz[1], s->cpu_mhz[2],
        s->gpu_active, s->gpu_req_mhz,
        static_cast<UINT64>(s->gpu_busy_ticks), s->gpu_fences,
        static_cast<UINT64>(s->disp_copy),
        static_cast<UINT64>(s->disp_transfer),
        static_cast<UINT64>(s->disp_retire),
        static_cast<UINT64>(s->disp_vsync),
        s->disp_vsync_hz,
        static_cast<UINT64>(s->disp_copy_us_last),
        static_cast<UINT64>(s->disp_copy_us_total),
        s->bl_val, s->bl_max,
        static_cast<UINT64>(s->mem_free_pages),
        static_cast<UINT64>(s->mem_active_pages),
        static_cast<UINT64>(s->mem_inactive_pages),
        static_cast<UINT64>(s->mem_wire_pages),
        static_cast<UINT64>(s->mem_speculative_pages),
        s->mem_page_size);
    return clampSnprintfLen(n, buf_len);
}

extern "C" UINTN dagu_monitor_format_summary(const DaguMonitorSnapshot *s, CHAR8 *buf, UINTN buf_len)
{
    if (!s || !buf || buf_len == 0u) return 0u;
    const UINT64 pg = s->mem_page_size ? static_cast<UINT64>(s->mem_page_size) : 4096ULL;
    const UINT64 freeMb = (s->mem_free_pages * pg) >> 20;
    const UINT64 actMb = (s->mem_active_pages * pg) >> 20;
    const UINT64 wireMb = (s->mem_wire_pages * pg) >> 20;
    const UINT32 blPct = s->bl_max ? ((s->bl_val * 100u) / s->bl_max) : 0u;

    const INT32 n = snprintf(
        buf, buf_len,
        "[usb] STATS: up=%llu.%01llus cpu=%u/%u/%uMHz gpu=%s(%uMHz,f=%u) "
        "disp=tx:%llu/vs:%llu@%uHz/cp:%lluus mem=free:%lluM/act:%lluM/wire:%lluM bl=%u/%u(%u%%)\r\n",
        static_cast<UINT64>(s->uptime_ms / 1000ULL),
        static_cast<UINT64>((s->uptime_ms % 1000ULL) / 100ULL),
        s->cpu_mhz[0], s->cpu_mhz[1], s->cpu_mhz[2],
        s->gpu_active ? "on" : "off", s->gpu_req_mhz, s->gpu_fences,
        static_cast<UINT64>(s->disp_transfer),
        static_cast<UINT64>(s->disp_vsync),
        s->disp_vsync_hz,
        static_cast<UINT64>(s->disp_copy_us_last),
        static_cast<UINT64>(freeMb),
        static_cast<UINT64>(actMb),
        static_cast<UINT64>(wireMb),
        s->bl_val, s->bl_max, blPct);
    return clampSnprintfLen(n, buf_len);
}
