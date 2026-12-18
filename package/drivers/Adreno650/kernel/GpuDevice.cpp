/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "GpuDevice.h"
#include "A650Accelerator.h"
#include "debug/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
/* `dagu-gpu-selftest` 的读取入口。签名按 pexpert/pexpert.h:347 的官方声明
 * （boolean_t = int / const char* / void* / int）：若 IOKit 头把 pexpert.h
 * 拉进来，旧的 extern "C" BOOL + UINT32 形式会与它冲突（只差返回值不能重载）。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {

GpuDevice::GpuDevice(GpuBoard &board, GpuTrace &trace) : board_(board), trace_(trace) {}

GpuDevice::~GpuDevice() { Stop(); }

Result GpuDevice::ProbeDevices()
{
    Result r = board_.Load(&data_);
    if (r != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_PROBE, "board load failed: result=%u\n", (UINT32)r);
        return r;
    }
    io_ = board_.MakeIo();
    if (!io_) return Result::Unsupported;
    r = io_->Map(data_);
    if (r != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_PROBE, "io map failed: result=%u\n", (UINT32)r);
        return r;
    }
    smmu_ = board_.MakeSmmu(*io_, data_);
    gmu_ = board_.MakeGmu(*io_, data_);
    irq_ = board_.MakeIrq(*io_);
    cp_ = nullptr;   /* created in StartEngine, once the SMMU exists */
    zap_ = board_.MakeZap();
    if (!smmu_ || !gmu_) {
        LOG_ERROR(TAG_GPU, GPU_PROBE, "board has no SMMU/GMU backend\n");
        return Result::Unsupported;
    }
    r = smmu_->Probe(data_);
    LOG_DEBUG(TAG_GPU, GPU_PROBE, "smmu probe: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = gmu_->Probe(data_);
    LOG_DEBUG(TAG_GPU, GPU_PROBE, "gmu probe: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    if (irq_) {
        r = irq_->Configure(data_, true);   /* request but disabled */
        LOG_DEBUG(TAG_GPU, GPU_PROBE, "irq request(disabled): result=%s\n", ResultName(r));
        if (r != Result::Ok) return r;
    } else {
        LOG_DEBUG(TAG_GPU, GPU_PROBE, "irq backend not present yet (M4)\n");
    }
    probed_ = true;
    return Result::Ok;
}

Result GpuDevice::Init()
{
    if (!probed_ || !io_ || !smmu_ || !gmu_) return Result::Argument;
    if (!memory_) {
        memory_ = board_.MakeMemory(*io_, data_);
        if (!memory_) return Result::Unsupported;
    }

    Result r = gmu_->LoadFirmwarePrealloc();
    LOG_DEBUG(TAG_GPU, GPU_INIT, "firmware prealloc: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    r = memory_->GmuDomainAlloc(data_);
    LOG_DEBUG(TAG_GPU, GPU_INIT, "gmu domain alloc: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    gmu_->AttachMemory(memory_);

    r = gmu_->HfiInit();
    LOG_DEBUG(TAG_GPU, GPU_INIT, "hfi init: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    if (irq_) {
        r = irq_->FaultDetectInit();
        LOG_DEBUG(TAG_GPU, GPU_INIT, "fault detect init: result=%s\n", ResultName(r));
        return r;
    }
    LOG_DEBUG(TAG_GPU, GPU_INIT, "fault detect skipped (no IRQ backend yet)\n");
    return Result::Ok;
}

Result GpuDevice::StartGmu()
{
    LOG_DEBUG(TAG_GPU, GPU_START, "=== StartGmu enter (perf=%u) ===\n", (UINT32)data_.perf_index);
    if (!probed_ || !io_) return Result::Argument;
    if (!power_) {
        power_ = board_.MakePower(*io_);
        if (!power_) return Result::Unsupported;
    }
    if (!memory_) {
        memory_ = board_.MakeMemory(*io_, data_);
        if (!memory_) return Result::Unsupported;
    }
    if (!gmu_) return Result::Unsupported;
    gmu_->AttachMemory(memory_);

    /* dagu-gpu-start 走的是这条手写序列（不是阶段机），所以断点也布在这里。
     * 编号 100 起，与阶段机断点编号一致，含义见 ARCHITECTURE.md §10。 */
    Result r = power_->CxGdscOn();
    LOG_DEBUG(TAG_GPU, GPU_START, "cx gdsc: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = power_->GmuClocksOn();
    LOG_DEBUG(TAG_GPU, GPU_START, "gmu clocks: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    if (!smmu_) return Result::Unsupported;
    r = smmu_->Start();
    LOG_DEBUG(TAG_GPU, GPU_START, "smmu start: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    const GpuRegion regions[4] = {memory_->Icache(), memory_->Dummy(), memory_->Log(), memory_->Hfi()};
    for (UINT32 i = 0; i < 4; i++) {
        const GpuRegion &region = regions[i];
        if (!region.cpu || !region.bytes) return Result::Unsupported;
        /* 104=icache, 105=dummy, 106=log, 107=hfi
         * GAP-22 Phase 1：这 4 个区域属于 GMU 地址空间（CB1）。未拆分时
         * MapVm(kGmuVm) 自动回退到 kernel_vm_（CB0），与 v111 完全等价。 */
        r = smmu_->MapVm(kGmuVm, region.iova, region.pa, region.bytes);
        LOG_DEBUG(TAG_GPU, GPU_START, "smmu map iova=0x%llx bytes=0x%llx: result=%s\n",
                  (unsigned long long)region.iova, (unsigned long long)region.bytes, ResultName(r));
        if (r != Result::Ok) return r;
    }
    r = smmu_->InitContext();
    LOG_DEBUG(TAG_GPU, GPU_START, "smmu context: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    if (!gmu_) return Result::Unsupported;
    /* kit exposes one monolithic cold start (RSC/PDC → TCM → CM3 → HFI ctrl). */
    r = gmu_->StartColdBoot();
    LOG_DEBUG(TAG_GPU, GPU_START, "gmu cold boot: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = gmu_->OobSet(true);
    LOG_DEBUG(TAG_GPU, GPU_START, "oob set(result=%s): GX rail up\n", ResultName(r));
    LOG_DEBUG(TAG_GPU, GPU_START, "StartGmu done: %s\n", ResultName(r));
    trace_.Report("start-gmu", r);
    return r;
}

Result GpuDevice::StartEngine()
{
    /* 中断与 ZAP 都是可选的：M4 阶段先不接 IRQ（用轮询验证），ZAP 在非安全
     * 模式下可以跳过。只有 CP 是必需的。 */
    if (!probed_ || !smmu_ || !gmu_) return Result::Argument;
    cp_ = cp_ ? cp_ : board_.MakeCp(*io_, *smmu_, data_);
    if (!cp_) {
        LOG_ERROR(TAG_GPU, GPU_START, "no CP backend\n");
        return Result::Unsupported;
    }

    Result r = smmu_->Start();
    LOG_DEBUG(TAG_GPU, GPU_START, "smmu start: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    if (!irq_) irq_ = board_.MakeIrq(*io_);
    if (irq_) {
        r = irq_->Enable();
        LOG_DEBUG(TAG_GPU, GPU_START, "irq enable: result=%s\n", ResultName(r));
        if (r != Result::Ok) return r;
    } else {
        LOG_DEBUG(TAG_GPU, GPU_START, "irq: no backend, polling only\n");
    }

    r = cp_->Init();
    LOG_DEBUG(TAG_GPU, GPU_START, "cp init: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = cp_->RingStart();
    LOG_DEBUG(TAG_GPU, GPU_START, "ring start: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    /* CP 自检：让 CP 真的写一块内存（CP_MEM_WRITE），证明"取指+解码+访存"闭环。 */
    r = cp_->SelfTest();
    LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "cp self-test: result=%s\n", ResultName(r));
    if (r == Result::Unsupported) {
        LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "cp self-test: backend does not support it, skip\n");
    } else if (r != Result::Ok) {
        return r;
    } else {
        LOG_INFO(TAG_GPU, GPU_SELFTEST, "CP ring self-test passed: CP_MEM_WRITE + fence path verified\n");
        /* GAP-22 Phase 1 真机隔离验收：CB0.TTBR0 的 ASID 1→2→1 往返切换。
         * 这一步只改 ASID 位、不改根表，所以 CP 侧翻译结果不变；切回 ASID=1 之后
         * 现场与进入前逐位相同（非破坏）。Unsupported = 没有拆分（单 CB0 回退或
         * host mock），跳过即可。 */
        const Result verified = smmu_->VerifyCb0Ttbr0Switch();
        if (verified == Result::Ok) {
            /* 切过 ASID 之后再跑一次轻量自检：证明新 ASID 下 CP 照常访存。
             * A650Cp::SelfTest 会先清 scratch 再发新包、并清掉自检 fence，幂等。 */
            const Result again = cp_->SelfTest();
            if (again == Result::Ok) {
                LOG_INFO(TAG_GPU, GPU_SELFTEST,
                         "post-split-verify cp self-test passed (new ASID path verified)\n");
            } else {
                LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                          "post-split-verify cp self-test failed: %s (engine stays up)\n",
                          ResultName(again));
            }
        } else if (verified != Result::Unsupported) {
            /* 不影响已经跑通的开机：记一条 ERROR，让真机日志能定位到 SMMU 侧异常。 */
            LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                      "smmu split live-verify failed: %s (engine stays up)\n", ResultName(verified));
        }
    }

    /* 引擎自检已经跑过一次 CACHE_FLUSH_TS（带 IRQ 位），现在才把 SPI 的 mask 解开：
     * 时机与参考实现一致（ring 活着之后才接线，GpuProbe.cpp 的 step 140 在 publish
     * 的 step 150 之前）。接线失败时 Start() 返回 Ok 并保持轮询。 */
    if (irq_) {
        r = irq_->Start();
        LOG_INFO(TAG_GPU, GPU_IRQ, "irq start: result=%s\n", ResultName(r));
        if (r != Result::Ok) return r;
    }

    /* 状态轮询：有故障位就报 Fault（线程上下文的那一份，和 ISR 的记账互补）。 */
    if (irq_) {
        UINT32 st = 0;
        r = irq_->Poll(&st);
        LOG_DEBUG(TAG_GPU, GPU_IRQ, "irq poll: result=%s status=0x%x\n",
                  ResultName(r), st);
        if (r == Result::Fault) return r;
        if (r != Result::Ok && r != Result::Unsupported) return r;
    }

    zap_ = zap_ ? zap_ : board_.MakeZap();
    if (zap_) {
        r = zap_->Load();
        LOG_DEBUG(TAG_GPU, GPU_ZAP, "zap load: result=%s\n", ResultName(r));
        if (r == Result::Unsupported) {
            LOG_DEBUG(TAG_GPU, GPU_ZAP, "zap: not available, continuing non-secure\n");
            r = Result::Ok;
        }
        if (r != Result::Ok) return r;
    } else {
        LOG_DEBUG(TAG_GPU, GPU_ZAP, "zap: no backend, non-secure mode\n");
    }
    /* IOKit 发布（第 1 步：服务可见；user client 在第 2 步接）。
     * 失败不致命：引擎已经可用，发布失败只影响 userland 能否找到我们。 */
    r = PublishAccelerator(this);
    if (r == Result::Ok) {
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "publish: result=%s\n", ResultName(r));
    } else {
        LOG_WARN(TAG_GPU, GPU_PUBLISH, "publish failed: %s (engine stays up)\n", ResultName(r));
    }

    /* IOKit 提交链路的自测（BoAlloc → Submit → WaitFence），按 dagu-gpu-selftest=1 门控。 */
#ifdef DAGU_GPU_KERNEL
    {
        INT32 selftest = 0;
        if (PE_parse_boot_argn("dagu-gpu-selftest", &selftest, sizeof(selftest)) && selftest == 1) {
            const Result st = SelfTestSubmitPath();
            LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "iokit submit self-test: result=%s\n", ResultName(st));
        }
    }
#else
    const Result st = SelfTestSubmitPath();
    LOG_DEBUG(TAG_GPU, GPU_SELFTEST, "iokit submit self-test: result=%s\n", ResultName(st));
#endif

    LOG_INFO(TAG_GPU, GPU_START, "StartEngine Ok\n");
    return Result::Ok;
}

Result GpuDevice::SetGpuPerfIndex(UINT32 perf_index)
{
    if (!probed_ || !gmu_) return Result::Argument;
    return gmu_->SetGxPerfIndex(perf_index);
}

VOID GpuDevice::Stop()
{
    published_ = false;
    probed_ = false;
    /* 必须先断中断源再拆窗口：armcpu 的 handler 不会摘除（ArmCpu.cpp:1329-1330），
     * Release() 负责关线并把 ISR 目标置为 inactive；原先这里直接 delete irq_，
     * Release() 从来没人调过（io_ 紧随其后被删，挂着的 handler 会读已释放的窗口）。 */
    if (irq_) irq_->Release();
    delete irq_; irq_ = nullptr;
    delete zap_; zap_ = nullptr;
    delete cp_; cp_ = nullptr;
    delete gmu_; gmu_ = nullptr;
    delete memory_; memory_ = nullptr;
    delete smmu_; smmu_ = nullptr;
    delete power_; power_ = nullptr;
    delete io_; io_ = nullptr;
}

} // namespace dagu_gpu
