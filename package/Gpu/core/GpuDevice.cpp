/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "GpuDevice.h"
#include "A650Accelerator.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_gpu {

GpuDevice::GpuDevice(GpuBoard &board, GpuTrace &trace) : board_(board), trace_(trace) {}

GpuDevice::~GpuDevice() { Stop(); }

Result GpuDevice::Probe()
{
    Result r = board_.Load(&data_);
    if (r != Result::Ok) {
        LOG_S_ERROR(TAG_GPU, "probe", "board load failed: result=%u\n", (UINT32)r);
        return r;
    }

    io_ = board_.MakeIo();
    if (!io_) {
        LOG_S_ERROR(TAG_GPU, "probe", "board has no kernel IO\n");
        return Result::Unsupported;
    }

    /* 只做映射，不读 GPU/SMMU 寄存器：时钟未开时读寄存器会挂总线。 */
    r = io_->Map(data_);
    LOG_S_INFO(TAG_GPU, "probe", "windows mapped: result=%u\n", (UINT32)r);
    return r;
}

Result GpuDevice::ProbeDevices()
{
    Result r = board_.Load(&data_);
    if (r != Result::Ok) {
        LOG_S_ERROR(TAG_GPU, "probe", "board load failed: result=%u\n", (UINT32)r);
        return r;
    }
    io_ = board_.MakeIo();
    if (!io_) return Result::Unsupported;
    r = io_->Map(data_);
    if (r != Result::Ok) {
        LOG_S_ERROR(TAG_GPU, "probe", "map failed: result=%u\n", (UINT32)r);
        return r;
    }
    smmu_ = board_.MakeSmmu(*io_, data_);
    gmu_ = board_.MakeGmu(*io_, data_);
    irq_ = board_.MakeIrq(*io_);
    cp_ = nullptr;   /* created in StartEngine, once the SMMU exists */
    zap_ = board_.MakeZap();
    if (!smmu_ || !gmu_) {
        LOG_S_ERROR(TAG_GPU, "probe", "board has no SMMU/GMU backend\n");
        return Result::Unsupported;
    }
    r = smmu_->Probe(data_);
    LOG_S_INFO(TAG_GPU, "probe", "smmu probe: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = gmu_->Probe(data_);
    LOG_S_INFO(TAG_GPU, "probe", "gmu probe: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    if (irq_) {
        r = irq_->Configure(data_, true);   /* request but disabled */
        LOG_S_INFO(TAG_GPU, "probe", "irq request(disabled): result=%s\n", ResultName(r));
        if (r != Result::Ok) return r;
    } else {
        LOG_S_INFO(TAG_GPU, "probe", "irq backend not present yet (M4)\n");
    }
    probed_ = true;
    return Result::Ok;
    trace_.Report("probe", Result::Ok);
}

Result GpuDevice::Init()
{
    if (!probed_ || !io_ || !smmu_ || !gmu_) return Result::Argument;
    if (!memory_) {
        memory_ = board_.MakeMemory(*io_, data_);
        if (!memory_) return Result::Unsupported;
    }

    Result r = gmu_->LoadFirmwarePrealloc();
    LOG_S_INFO(TAG_GPU, "init", "firmware prealloc: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    r = memory_->GmuDomainAlloc(data_);
    LOG_S_INFO(TAG_GPU, "init", "gmu domain alloc: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    gmu_->AttachMemory(memory_);

    r = gmu_->HfiInit();
    LOG_S_INFO(TAG_GPU, "init", "hfi init: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    if (irq_) {
        r = irq_->FaultDetectInit();
        LOG_S_INFO(TAG_GPU, "init", "fault detect init: result=%s\n", ResultName(r));
        return r;
    }
    LOG_S_INFO(TAG_GPU, "init", "fault detect skipped (no IRQ backend yet)\n");
    return Result::Ok;
    trace_.Report("init", Result::Ok);
}

Result GpuDevice::ProbePower()
{
    Result r = board_.Load(&data_);
    if (r != Result::Ok) {
        LOG_S_ERROR(TAG_GPU, "m2", "board load failed: result=%u\n", (UINT32)r);
        return r;
    }

    io_ = board_.MakeIo();
    if (!io_) {
        LOG_S_ERROR(TAG_GPU, "m2", "board has no kernel IO\n");
        return Result::Unsupported;
    }
    r = io_->Map(data_);
    if (r != Result::Ok) {
        LOG_S_ERROR(TAG_GPU, "m2", "map failed: result=%u\n", (UINT32)r);
        return r;
    }

    power_ = board_.MakePower(*io_);
    if (!power_) {
        LOG_S_ERROR(TAG_GPU, "m2", "board has no power backend\n");
        return Result::Unsupported;
    }

    r = power_->CxOn();
    LOG_S_INFO(TAG_GPU, "m2", "CxOn: result=%u\n", (UINT32)r);
    if (r != Result::Ok) return r;

    r = power_->ClocksOn();
    LOG_S_INFO(TAG_GPU, "m2", "ClocksOn: result=%u\n", (UINT32)r);
    return r;
}

Result GpuDevice::StartGmu()
{
    LOG_S_INFO(TAG_GPU, "start", "=== StartGmu enter (perf=%u) ===\n", (UINT32)data_.perf_index);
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
    LOG_S_INFO(TAG_GPU, "start", "cx gdsc: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = power_->GmuClocksOn();
    LOG_S_INFO(TAG_GPU, "start", "gmu clocks: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    if (!smmu_) return Result::Unsupported;
    r = smmu_->Start();
    LOG_S_INFO(TAG_GPU, "start", "smmu start: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    const GpuRegion regions[4] = {memory_->Icache(), memory_->Dummy(), memory_->Log(), memory_->Hfi()};
    for (UINT32 i = 0; i < 4; i++) {
        const GpuRegion &region = regions[i];
        if (!region.cpu || !region.bytes) return Result::Unsupported;
        /* 104=icache, 105=dummy, 106=log, 107=hfi */
        r = smmu_->Map(region.iova, region.pa, region.bytes);
        LOG_S_INFO(TAG_GPU, "start", "smmu map iova=0x%llx: result=%s\n",
                   (unsigned long long)region.iova, ResultName(r));
        if (r != Result::Ok) return r;
    }
    r = smmu_->InitContext();
    LOG_S_INFO(TAG_GPU, "start", "smmu context: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    if (!gmu_) return Result::Unsupported;
    /* kit exposes one monolithic cold start (RSC/PDC → TCM → CM3 → HFI ctrl). */
    r = gmu_->StartColdBoot();
    LOG_S_INFO(TAG_GPU, "start", "gmu cold boot: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = gmu_->OobSet(true);
    LOG_S_INFO(TAG_GPU, "start", "oob set: result=%s\n", ResultName(r));
    LOG_S_INFO(TAG_GPU, "start", "=== StartGmu done: %s ===\n", ResultName(r));
    return r;
    trace_.Report("start-gmu", Result::Ok);
}

Result GpuDevice::StartEngine()
{
    /* 中断与 ZAP 都是可选的：M4 阶段先不接 IRQ（用轮询验证），ZAP 在非安全
     * 模式下可以跳过。只有 CP 是必需的。 */
    LOG_S_INFO(TAG_GPU, "start", "=== StartEngine enter ===\n");
    if (!probed_ || !smmu_ || !gmu_) return Result::Argument;
    cp_ = cp_ ? cp_ : board_.MakeCp(*io_, *smmu_, data_);
    if (!cp_) {
        LOG_S_ERROR(TAG_GPU, "start", "no CP backend\n");
        return Result::Unsupported;
    }

    Result r = smmu_->Start();
    LOG_S_INFO(TAG_GPU, "start", "smmu start: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;

    if (!irq_) irq_ = board_.MakeIrq(*io_);
    if (irq_) {
        r = irq_->Enable();
        LOG_S_INFO(TAG_GPU, "start", "irq enable: result=%s\n", ResultName(r));
        if (r != Result::Ok) return r;
    } else {
        LOG_S_INFO(TAG_GPU, "start", "irq: no backend, polling only\n");
    }

    r = cp_->Init();
    LOG_S_INFO(TAG_GPU, "start", "cp init: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    r = cp_->RingStart();
    LOG_S_INFO(TAG_GPU, "start", "ring start: result=%s\n", ResultName(r));
    if (r != Result::Ok) return r;
    /* CP 自检：让 CP 真的写一块内存（CP_MEM_WRITE），证明"取指+解码+访存"闭环。 */
    r = cp_->SelfTest();
    LOG_S_INFO(TAG_GPU, "start", "cp self-test: result=%s\n", ResultName(r));
    if (r == Result::Unsupported) {
        LOG_S_INFO(TAG_GPU, "start", "cp self-test: backend does not support it, skip\n");
    } else if (r != Result::Ok) {
        return r;
    }

    /* 状态轮询：有故障位就报 Fault（GIC 未就位前的唯一手段）。 */
    if (irq_) {
        UINT32 st = 0;
        r = irq_->Poll(&st);
        LOG_S_INFO(TAG_GPU, "start", "irq poll: result=%s status=0x%x\n",
                   ResultName(r), st);
        if (r == Result::Fault) return r;
        if (r != Result::Ok && r != Result::Unsupported) return r;
    }

    zap_ = zap_ ? zap_ : board_.MakeZap();
    if (zap_) {
        r = zap_->Load();
        LOG_S_INFO(TAG_GPU, "start", "zap load: result=%s\n", ResultName(r));
        if (r == Result::Unsupported) {
            LOG_S_INFO(TAG_GPU, "start", "zap: not available, continuing non-secure\n");
            r = Result::Ok;
        }
        if (r != Result::Ok) return r;
    } else {
        LOG_S_INFO(TAG_GPU, "start", "zap: no backend, non-secure mode\n");
    }
    /* IOKit 发布（第 1 步：服务可见；user client 在第 2 步接）。
     * 失败不致命：引擎已经可用，发布失败只影响 userland 能否找到我们。 */
    r = PublishAccelerator(this);
    LOG_S_INFO(TAG_GPU, "start", "publish: result=%s\n", ResultName(r));

    /* IOKit 提交链路的自测（BoAlloc → Submit → WaitFence）。失败不影响引擎可用性。 */
    const Result st = SelfTestSubmitPath();
    LOG_S_INFO(TAG_GPU, "start", "iokit submit self-test: result=%s\n", ResultName(st));

    LOG_S_INFO(TAG_GPU, "start", "=== StartEngine done: Ok ===\n");
    return Result::Ok;
    trace_.Report("start-engine", Result::Ok);
}

VOID GpuDevice::Stop()
{
    published_ = false;
    probed_ = false;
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
