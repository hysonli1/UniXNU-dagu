/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Gmu adapter over the A650 kit.
 *
 * 冷启动（RSC/PDC ucode → 固件下载 → CM3 配置 → 释放复位 → HFI）**在本类内实现**，
 * 不再调 kit 的 A650GmuColdStart：kit 是黑盒，卡在寄存器序列中间时无法打断点。
 * 序列逐条照搬 kit / 开源 kernel（adreno_a6xx_gmu.c:1048 a6xx_gmu_fw_start +
 * kgsl_gmu.c:540 load_gmu_fw），顺序与寄存器值均与两者核对过。
 * kit 仍负责：固件块表规划（AdrenoFirmwarePlanGmu）、HFI 传输（AdrenoHfi*）、
 * 启动性能表（A650GmuBuildStartup）、GX 上电（A650GmuPowerGx）。 */
#ifndef DAGU_GPU_A650_GMU_ADAPTER_H
#define DAGU_GPU_A650_GMU_ADAPTER_H
#include "A650Gmu.h"
#include "AdrenoFirmware.h"
#include "Gmu.h"
#include "GpuIo.h"

namespace dagu_gpu {

class A650GmuAdapter final : public Gmu {
public:
    A650GmuAdapter(GpuIo &io, const GpuPlatformData &data);

    Result Probe(const GpuPlatformData &data) override;
    Result LoadFirmwarePrealloc() override;
    /* kit 在 A650GmuColdStart 内部完成 HFI 队列/传输初始化；这里只检查
     * 前置（固件 + 内存）是否就绪，不伪造第二阶段初始化。 */
    Result HfiInit() override
    {
        if (!memory_) return Result::Unsupported;
        if (!data_.gmu_firmware || !data_.gmu_firmware_bytes) return Result::FirmwareFailed;
        return Result::Ok;
    }
    Result StartColdBoot() override;
    VOID AttachMemory(GpuMemory *memory) override { memory_ = memory; }

    /* 冷启动分段（每段自带断点，编号见 ARCHITECTURE.md §10）：
     *   RscPdcInit   = kernel 阶段 1–3（复位校验 → RSC/PDC ucode → FAL/GENERAL_7 → RSCC 唤醒）
     *   DownloadTcm  = 阶段 4（清内存 → HFI 队列 → 固件块写入 ITCM/DTCM/cache → 逐字读回）
     *   BootCm3      = 阶段 5 + SYSRESET=1（boot 寄存器 + power_config，全部读回）
     *   WaitFwInit   = 阶段 6（SYSRESET=0 释放 + 轮询 CM3_FW_INIT_RESULT）
     *   SptpracEnable= idle_level==ACTIVE 时 kernel 也不调，这里如实返回 Ok 并记录
     *   HfiCtrlInit  = 阶段 7（HFI_CTRL_INIT=1 + 轮询 HFI_CTRL_STATUS）
     *   HfiProtocolStart = AdrenoHfiStartupRun（版本/性能表/BW 表/CORE_FW_START）
     *   OobSet       = GX 上电（kit A650GmuPowerGx，内含 OOB 握手） */
    VOID LogPreState();   /* 冷启动前记录 GMU 既有状态（暖启动/残留判定） */
    Result RscPdcInit() override;
    Result DownloadTcm() override;
    Result BootCm3() override;
    Result WaitFwInit(UINT32 timeout_us) override;
    Result SptpracEnable() override;
    Result HfiCtrlInit() override;
    Result HfiProtocolStart() override;
    Result OobSet(BOOL enable) override;

    Result LoadAndStartHfi() override;
    Result ColdStart() override { return StartColdBoot(); }
    Result PowerGx(UINT32 perf_index) override;
    /* GAP-15：运行期换频只发 HFI msg 30 {ack=1, perf_index, ddr_vote} 并等 HFI ACK；
     * 不走 OOB 握手（GX 已上电后再等 OOB ack 永远不到，房 fix149 陷阱）。独立
     * hfi_lock_ 串行，只在 DCVS 后台线程调用，绝不在 ISR / SubmitIbs / CP 锁内调用。 */
    Result SetGxPerfIndex(UINT32 perf_index) override;
    VOID Reset() override { dev_ = {}; configured_ = false; hfi_started_ = false; }

    /* kit callback helpers */
    UINT32 IoRead(Window w, UINT32 offset) { return io_.Read(w, offset); }
    VOID IoWrite(Window w, UINT32 offset, UINT32 value) { io_.Write(w, offset, value); }
    VOID IoBarrier() { io_.Barrier(); }
    VOID IoDelayUs(UINT32 us) { io_.DelayUs(us); }

private:
    Result BuildConfig(A650GmuConfig *cfg, AdrenoHfiStartupConfig *startup,
                       A650GmuStartupLimits *limits);
    Result BuildFilteredFirmware();

    /* 冷启动原语（直接访问 io_，不经 kit 的 validate/窗口表）。 */
    UINT32 CoreRead(UINT32 dword);
    VOID   CoreWrite(UINT32 dword, UINT32 value);
    UINT32 WinRead(Window w, UINT32 dword);
    VOID   WinWrite(Window w, UINT32 dword, UINT32 value);
    Result Poll(Window w, UINT32 dword, UINT32 mask, UINT32 expected, UINT32 budget,
                BOOL faults, UINT32 *observed);
    Result CheckFaults();
    VOID   ResetAfterFailure();
    Result PlanBlocks();
    VOID   DumpSmmuFault();
    Result SendHfiMsg30(UINT32 perf_index, UINT32 *fw_error);

    /* kit 的 HFI 服务接口是 C 函数指针，cookie 一律传 this。 */
    static int HfiNow(void *cookie, uint64_t *now);
    static int HfiWait(void *cookie, unsigned us);
    static int HfiHealth(void *cookie);
    static int HfiNotify(void *cookie);
    static int HfiWaitOnce(void *cookie);   /* Exchange 用：单参数等待 100 us */
    GpuIo &io_;
    GpuPlatformData data_{};
    GpuMemory *memory_ = nullptr;
    A650GmuDevice dev_{};
    BOOL configured_ = false;
    UINT8 filtered_[0x100000]{};
    UINT32 filtered_bytes_ = 0;
    /* 冷启动运行状态（给日志/断点用） */
    AdrenoFirmwareBlock blocks_[48]{};
    UINT32 block_count_ = 0;
    UINT32 fw_version_ = 0;
    UINT32 fw_init_result_ = 0;
    UINT32 hfi_status_ = 0;
    UINT32 cold_phase_ = 0;
    BOOL   fw_ready_ = false;
    BOOL   hfi_ready_ = false;
    BOOL   hfi_started_ = false;
    AdrenoHfiStartupResult protocol_{};
    UINT32 protocol_status_ = 0;
    /* 独立于 CP ring/dispatch 锁的 HFI 串行锁（void* = IOLock*，只在 kernel 分配）。 */
    void  *hfi_lock_ = nullptr;
};

} // namespace dagu_gpu
#endif
