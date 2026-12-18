/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650GmuAdapter.h"
#include "debug/DebugUtil.h"
#include "GpuMemory.h"
#include <mach/mach_time.h>
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLib.h>
#endif

namespace dagu_gpu {

namespace {

Window OurWindow(unsigned kit)
{
    switch (kit) {
    case A650GmuCore: return Window::Gmu;
    case A650GmuRscc: return Window::Rscc;
    case A650GmuPdc:  return Window::Pdc;
    default:          return Window::Count;
    }
}

int KitRead(void *cookie, unsigned window, size_t byte_offset, uint32_t *value)
{
    auto *self = static_cast<A650GmuAdapter *>(cookie);
    const Window w = OurWindow(window);
    if (w == Window::Count || !value) return -1;
    /* GpuIo::Read has no error return; the adapter checks the window through
     * the platform data before every kit call. */
    *value = static_cast<UINT32>(self->IoRead(w, (UINT32)byte_offset));
    return 0;
}

int KitWrite(void *cookie, unsigned window, size_t byte_offset, uint32_t value)
{
    auto *self = static_cast<A650GmuAdapter *>(cookie);
    const Window w = OurWindow(window);
    if (w == Window::Count) return -1;
    self->IoWrite(w, (UINT32)byte_offset, value);
    return 0;
}

int KitBarrier(void *cookie)
{
    static_cast<A650GmuAdapter *>(cookie)->IoBarrier();
    return 0;
}

int KitNowUs(void *, uint64_t *now)
{
    if (!now) return -1;
    /* Kernel build is arm64 only; on XNU/arm64 mach_absolute_time ticks are
     * nanoseconds (timebase 1:1), so divide by 1000 for microseconds. */
    *now = mach_absolute_time() / 1000u;
    return 0;
}

int KitWaitUs(void *cookie, unsigned us)
{
    static_cast<A650GmuAdapter *>(cookie)->IoDelayUs(us);
    return 0;
}

Result MapStatus(A650GmuStatus s)
{
    switch (s) {
    case A650GmuSuccess:       return Result::Ok;
    case A650GmuArgument:      return Result::Argument;
    case A650GmuFirmware:      return Result::FirmwareFailed;
    case A650GmuBusy:          return Result::Timeout;
    case A650GmuIoError:       return Result::MapFailed;
    case A650GmuStateMismatch: return Result::Argument;
    case A650GmuTimeout:       return Result::Timeout;
    case A650GmuClockError:    return Result::ClockFailed;
    case A650GmuPoisoned:      return Result::PowerFailed;
    case A650GmuFault:         return Result::GxFailed;
    case A650GmuProtocolError: return Result::HfiFailed;
    }
    return Result::Unsupported;
}

} // namespace

A650GmuAdapter::A650GmuAdapter(GpuIo &io, const GpuPlatformData &data) : io_(io), data_(data) {}

Result A650GmuAdapter::Probe(const GpuPlatformData &data)
{
    if (!data.base[(UINT32)Window::Gmu] || !data.base[(UINT32)Window::Rscc] ||
        !data.base[(UINT32)Window::Pdc]) {
        return Result::Argument;
    }
    if (!data.gmu_firmware || !data.gmu_firmware_bytes) return Result::FirmwareFailed;
    data_ = data;
    return Result::Ok;
}

Result A650GmuAdapter::LoadFirmwarePrealloc()
{
    if (!data_.gmu_firmware || !data_.gmu_firmware_bytes) return Result::FirmwareFailed;
    return Result::Ok;
}

Result A650GmuAdapter::BuildFilteredFirmware()
{
    if (!data_.gmu_firmware || data_.gmu_firmware_bytes < 16) return Result::FirmwareFailed;
    const UINT8 *src = data_.gmu_firmware;
    const BYTES bytes = data_.gmu_firmware_bytes;
    UINT32 out = 0;
    /* 4 个区域：ITCM / ICACHE / DTCM / DUMMY，尺寸与 A650Memory 的分配严格一致。
     * ICACHE 给满 0xFFC000（0x4000..0x1000000）：固件会访问高地址段，
     * 只给 2 MiB 时 far=0xa4a1e0 会触发 translation fault。 */
    const struct { UINT32 addr, bytes; } regions[4] = {
        {0x00000000u, 0x4000u},
        {0x00004000u, 0xFFC000u},
        {0x10004000u, 0x4000u},
        {0x60000000u, 0x4000u},
    };
    /* 区域声明记录（type=1，payload 为空）。 */
    for (const auto &r : regions) {
        if (out + 16 > sizeof(filtered_)) return Result::MemoryFailed;
        const UINT32 rec[4] = {r.addr, 0, 1, r.bytes};
        for (UINT32 i = 0; i < 4; i++) {
            const UINT32 w = rec[i];
            filtered_[out++] = (UINT8)(w & 0xff);
            filtered_[out++] = (UINT8)((w >> 8) & 0xff);
            filtered_[out++] = (UINT8)((w >> 16) & 0xff);
            filtered_[out++] = (UINT8)((w >> 24) & 0xff);
        }
    }
    /* 只保留落在 4 个区域内的 payload 记录。 */
    size_t off = 0;
    while (off + 16 <= bytes) {
        const UINT32 addr = (UINT32)src[off] | ((UINT32)src[off + 1] << 8) |
                            ((UINT32)src[off + 2] << 16) | ((UINT32)src[off + 3] << 24);
        const UINT32 len = (UINT32)src[off + 4] | ((UINT32)src[off + 5] << 8) |
                           ((UINT32)src[off + 6] << 16) | ((UINT32)src[off + 7] << 24);
        if (len > bytes - off - 16) return Result::FirmwareFailed;
        BOOL keep = false;
        for (const auto &r : regions) {
            if (addr >= r.addr && addr - r.addr <= r.bytes && len <= r.bytes - (addr - r.addr)) {
                keep = true;
                break;
            }
        }
        if (keep && len) {
            if (out + 16 + len > sizeof(filtered_)) return Result::MemoryFailed;
            for (UINT32 i = 0; i < 16 + len; i++) filtered_[out++] = src[off + i];
        }
        off += 16 + len;
    }
    filtered_bytes_ = out;
    LOG_DEBUG(TAG_GPU, GPU_GMU, "filtered firmware: %u bytes (raw %llu)\n",
              filtered_bytes_, (unsigned long long)bytes);
    return out ? Result::Ok : Result::FirmwareFailed;
}

Result A650GmuAdapter::BuildConfig(A650GmuConfig *cfg, AdrenoHfiStartupConfig *startup,
                                   A650GmuStartupLimits *limits)
{
    if (!cfg || !startup || !limits || !memory_) return Result::Argument;
    const GpuRegion &ic = memory_->Icache();
    const GpuRegion &dm = memory_->Dummy();
    const GpuRegion &lg = memory_->Log();
    const GpuRegion &hf = memory_->Hfi();
    if (!ic.cpu || !dm.cpu || !lg.cpu || !hf.cpu) return Result::Unsupported;

    Result fr = BuildFilteredFirmware();
    if (fr != Result::Ok) return fr;
    *cfg = {};
    cfg->chip_id = A650_GMU_CHIP_ID;
    cfg->firmware = filtered_;
    cfg->firmware_bytes = filtered_bytes_;
    cfg->icache = {reinterpret_cast<volatile UINT32 *>(ic.cpu), (size_t)ic.bytes, ic.iova};
    cfg->dummy = {reinterpret_cast<volatile UINT32 *>(dm.cpu), (size_t)dm.bytes, dm.iova};
    cfg->log = {reinterpret_cast<volatile UINT32 *>(lg.cpu), (size_t)lg.bytes, lg.iova};
    cfg->hfi = {reinterpret_cast<volatile UINT32 *>(hf.cpu), (size_t)hf.bytes, hf.iova};
    cfg->poll_budget = 1000;

    dev_.io.cookie = this;
    dev_.io.read32 = KitRead;
    dev_.io.write32 = KitWrite;
    dev_.io.barrier = KitBarrier;
    for (unsigned i = 0; i < A650GmuWindows; i++) dev_.io.bytes[i] = cfg->firmware_bytes ? 0u : 0u;
    dev_.io.bytes[A650GmuCore] = data_.bytes[(UINT32)Window::Gmu];
    dev_.io.bytes[A650GmuRscc] = data_.bytes[(UINT32)Window::Rscc];
    dev_.io.bytes[A650GmuPdc] = data_.bytes[(UINT32)Window::Pdc];
    /* kit 的 validate() 比较四个槽位 {CORE,RSCC,PDC,0}：前三个来自本仓窗口，
     * 第四个（GPU）必须保持 0。注意 A650GmuWindows == 3，循环只填前三个。 */
    dev_.services.cookie = this;
    dev_.services.now_us = KitNowUs;
    dev_.services.wait_us = KitWaitUs;

    A650GmuBuildStartup(reinterpret_cast<const uint8_t *>(data_.gfx_level),
                        data_.gfx_level_words * sizeof(UINT16),
                        reinterpret_cast<const uint8_t *>(data_.mx_level),
                        data_.mx_level_words * sizeof(UINT16),
                        reinterpret_cast<const uint8_t *>(data_.cx_level),
                        data_.cx_level_words * sizeof(UINT16),
                        data_.bcm[0], data_.bcm[1], data_.bcm[2], data_.bcm[3], startup);
    limits->polls_per_command = 100;
    limits->wait_interval_us = 10;
    limits->command_timeout_us = 100000;
    limits->total_timeout_us = 1000000;
    configured_ = true;
    return Result::Ok;
}

Result A650GmuAdapter::StartColdBoot()
{
    if (!memory_) return Result::Unsupported;

    LogPreState();

    /* 冷启动编排：严格按 kernel a6xx_gmu_fw_start 的顺序，
     * 每一步都是本类内的实现（不再调 kit 的 A650GmuColdStart）。 */
    Result r = PlanBlocks();
    if (r != Result::Ok) return r;

    r = RscPdcInit();
    LOG_DEBUG(TAG_GPU, GPU_GMU, "cold p1-p3 (rsc/pdc/wake): %s\n", ResultName(r));
    if (r != Result::Ok) { ResetAfterFailure(); return r; }

    r = DownloadTcm();
    LOG_DEBUG(TAG_GPU, GPU_GMU, "cold p4 (download+verify): %s\n", ResultName(r));
    if (r != Result::Ok) { ResetAfterFailure(); return r; }

    r = BootCm3();
    LOG_DEBUG(TAG_GPU, GPU_GMU, "cold p5 (boot regs): %s\n", ResultName(r));
    if (r != Result::Ok) { ResetAfterFailure(); return r; }

    r = WaitFwInit(100000);
    LOG_DEBUG(TAG_GPU, GPU_GMU, "cold p6 (release, fw_init=0x%x): %s\n",
              fw_init_result_, ResultName(r));
    if (r != Result::Ok) { ResetAfterFailure(); return r; }

    r = SptpracEnable();
    LOG_DEBUG(TAG_GPU, GPU_GMU, "cold sptprac: %s\n", ResultName(r));
    if (r != Result::Ok) { ResetAfterFailure(); return r; }

    r = HfiCtrlInit();
    LOG_DEBUG(TAG_GPU, GPU_GMU, "cold p7 (hfi ctrl): %s\n", ResultName(r));
    if (r != Result::Ok) { ResetAfterFailure(); return r; }

    r = HfiProtocolStart();
    if (r != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_GMU, "cold p8 (hfi protocol) failed: %s\n", ResultName(r));
        ResetAfterFailure();
        return r;
    }
    LOG_INFO(TAG_GPU, GPU_GMU, "GMU cold boot done: fw init=0x%x hfi ready (phase=%u)\n",
             fw_init_result_, (UINT32)cold_phase_);

#ifdef DAGU_GPU_KERNEL
    /* HFI 通道在冷启动后一直保留（dev_.hfi 与 hfi 内存生命周期覆盖设备存活期）；
     * 运行期换频需要一条独立串行锁，和 CP ring/dispatch 锁完全无关。 */
    if (!hfi_lock_) {
        hfi_lock_ = IOLockAlloc();
        if (!hfi_lock_) {
            LOG_ERROR(TAG_GPU, GPU_GMU,
                      "dcvs: hfi lock alloc failed; runtime freq switch disabled\n");
        }
    }
#endif
    return Result::Ok;
}

Result A650GmuAdapter::LoadAndStartHfi()
{
    if (!memory_) return Result::Unsupported;
    A650GmuConfig cfg{};
    AdrenoHfiStartupConfig startup{};
    A650GmuStartupLimits limits{};
    Result r = BuildConfig(&cfg, &startup, &limits);
    if (r != Result::Ok) return r;
    A650GmuResult out{};
    return MapStatus(A650GmuLoadAndStartHfi(&dev_, &cfg, &out));
}

Result A650GmuAdapter::PowerGx(UINT32 perf_index)
{
    if (!configured_ || !perf_index) return Result::Argument;
    A650GmuGxResult out{};
    return MapStatus(A650GmuPowerGx(&dev_, perf_index, &out));
}

} // namespace dagu_gpu
