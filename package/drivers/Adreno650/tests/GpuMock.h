/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: host mocks. Not compiled into the kernel component. */
#ifndef DAGU_GPU_MOCK_H
#define DAGU_GPU_MOCK_H
#include "GpuBoard.h"
#include "A650SmmuPageTable.h"   /* GAP-10：LeafUnprivFor 的契约用例 */
#include <cstring>
#include <vector>

namespace dagu_gpu {

/* 跨 mock 的调用顺序戳：StartEngine 的契约是"cp SelfTest() 之后才 irq Start()"。
 * 每个有意义的调用取一个单调递增号，测试直接比较两个号，不需要额外的钩子。
 * 函数内 static：即使以后多个 TU include 本头也只有一个计数器。 */
inline UINT32 MockCallTick()
{
    static UINT32 tick = 0;
    return ++tick;
}

/* Stop() 会把 irq 对象 delete（core/GpuDevice.cpp），所以"Release 被调过"不能
 * 通过 board.irq 读（那是悬空指针）。用全局计数代替：Stop() 之后仍然可读。 */
inline UINT32 gMockIrqReleases = 0;

class MockIo final : public GpuIo {
public:
    Result Map(const GpuPlatformData &) override { mapped = true; return map_result; }
    VOID Unmap() override { mapped = false; }
    UINT32 Read(Window, UINT32) override { return 0; }
    VOID Write(Window w, UINT32 off, UINT32 v) override { writes.push_back({w, off, v}); }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}

    BOOL mapped = false;
    Result map_result = Result::Ok;
    struct WriteRec { Window w; UINT32 off; UINT32 value; };
    std::vector<WriteRec> writes;
};

/* 寄存器文件型 IO mock：GAP-22 Phase 1 的 SMMU 单测需要“写进去的能读回来”，
 * （旧 MockIo 的 Read 恒 0 做不到这一点）。这里按 (窗口, 字节偏移) 存寄存器值，并支持
 * 两种测试钩子：
 *   - Preset()  预置一个寄存器（ID0/ID1、故障状态等）；
 *   - Override() 让某个偏移**回读**恒定值（模拟“CB1 寄存器块写不进”）。
 * 另外记录每条读/写，用来断言“某段代码真的读了 CB1 的 FSR/FAR/FSYNR0”。 */
class MockRegIo final : public GpuIo {
public:
    Result Map(const GpuPlatformData &) override { mapped = true; return Result::Ok; }
    VOID Unmap() override { mapped = false; }

    UINT32 Read(Window w, UINT32 off) override
    {
        reads.push_back({w, off, 0u});
        for (const auto &o : overrides) {
            if (o.w == w && o.off == off) return o.value;
        }
        for (const auto &r : regs) {
            if (r.w == w && r.off == off) return r.value;
        }
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        writes.push_back({w, off, v});
        for (auto &r : regs) {
            if (r.w == w && r.off == off) { r.value = v; return; }
        }
        regs.push_back({w, off, v});
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}

    VOID Preset(Window w, UINT32 off, UINT32 v) { Write(w, off, v); }
    /* 回读覆盖优先于寄存器文件：模拟硬件不保存该寄存器（读回 0/截断值）。 */
    VOID Override(Window w, UINT32 off, UINT32 v)
    {
        for (auto &o : overrides) {
            if (o.w == w && o.off == off) { o.value = v; return; }
        }
        overrides.push_back({w, off, v});
    }
    /* 直接取寄存器文件里的值（不产生读记录、不受 Override 影响）。 */
    UINT32 Value(Window w, UINT32 off) const
    {
        for (const auto &r : regs) {
            if (r.w == w && r.off == off) return r.value;
        }
        return 0;
    }
    BOOL WasRead(Window w, UINT32 off) const
    {
        for (const auto &r : reads) {
            if (r.w == w && r.off == off) return true;
        }
        return false;
    }
    BOOL WasWritten(Window w, UINT32 off, UINT32 v) const
    {
        for (const auto &r : writes) {
            if (r.w == w && r.off == off && r.value == v) return true;
        }
        return false;
    }

    BOOL mapped = false;
    struct Rec { Window w; UINT32 off; UINT32 value; };
    std::vector<Rec> regs;
    std::vector<Rec> overrides;
    std::vector<Rec> reads;
    std::vector<Rec> writes;
};

class RecordingTrace final : public GpuTrace {
public:
    VOID Report(const CHAR8 *tag, Result r) override { nodes.push_back({tag, r}); }
    VOID Breakpoint(const CHAR8 *) override {}
    BOOL DiagEnabled() const override { return true; }
    struct Entry { const CHAR8 *tag; Result result; };
    std::vector<Entry> nodes;
};

class MockPower final : public GpuPower {
public:
    Result CxGdscOn() override { cx_gdsc = true; return CxOn(); }
    Result GmuClocksOn() override { gmu_clocks = true; return ClocksOn(); }
    Result CxOn() override { cx = true; return cx_result; }
    Result ClocksOn() override { clocks = true; return clock_result; }
    Result RscInit() override { return rsc_result; }
    Result GxOn(UINT32) override { gx = true; return gx_result; }
    VOID GxOff() override { gx = false; }
    VOID CxOff() override { cx = false; }
    BOOL cx = false, gx = false, clocks = false, cx_gdsc = false, gmu_clocks = false;
    Result cx_result = Result::Ok, clock_result = Result::Ok, rsc_result = Result::Ok, gx_result = Result::Ok;
};

class MockSmmu final : public GpuSmmu {
public:
    Result Probe(const GpuPlatformData &) override { probed = true; return probe_result; }
    Result Start() override { started = true; return start_result; }
    Result InitContext() override { inited = true; return init_result; }
    Result Map(UINT64, UINT64, BYTES) override
    {
        maps++;
        return map_result;
    }
    /* GAP-10：BO 走 MapUnprivAttrs。记录最后一次请求的 (wb, share) —— 这是
     * “leaf 属性真的从 arena 透传到 SMMU”唯一能在 host 上观测到的证据。 */
    Result MapUnprivAttrs(UINT64 iova, UINT64 pa, BYTES bytes,
                          UINT32 wb, UINT32 share) override
    {
        attr_calls++;
        last_wb = wb;
        last_share = share;
        last_leaf = A650SmmuPageTable::LeafUnprivFor(wb, share);
        return MapUnpriv(iova, pa, bytes);
    }
    VOID Unmap(UINT64, BYTES) override { unmaps++; }
    VOID Reset() override { inited = false; }
    BOOL probed = false, started = false;
    UINT32 maps = 0;
    UINT32 unmaps = 0;
    UINT32 attr_calls = 0;
    UINT32 last_wb = 0, last_share = 0;
    UINT64 last_leaf = 0;
    Result map_result = Result::Ok;
    BOOL inited = false;
    Result probe_result = Result::Ok, start_result = Result::Ok, init_result = Result::Ok;
};

class MockMemory final : public GpuMemory {
public:
    Result Allocate() override
    {
        if (alloc_result != Result::Ok) return alloc_result;
        if (FillRegions() != Result::Ok) return Result::MemoryFailed;
        allocated = true;
        return alloc_result;
    }
    Result GmuDomainAlloc(const GpuPlatformData &) override
    {
        gmu_domain = true;
        return FillRegions();
    }
    Result Clean(const GpuRegion &) override { return Result::Ok; }
    VOID Free() override { allocated = false; }
    const GpuRegion &Icache() const override { return regions[0]; }
    const GpuRegion &Dummy() const override { return regions[1]; }
    const GpuRegion &Log() const override { return regions[2]; }
    const GpuRegion &Hfi() const override { return regions[3]; }
    GpuRegion regions[4]{};
    BOOL allocated = false, gmu_domain = false;
    Result alloc_result = Result::Ok, gmu_domain_result = Result::Ok;

    /* SMMU 的 Map 需要 pa/iova/bytes，所以四个区域在 Allocate 时就要填好。 */
    Result FillRegions()
    {
        const UINT64 iova[4] = {0x4000, 0x60000000, 0x60004000, 0x60008000};
        const BYTES bytes[4] = {0x10000, 0x4000, 0x4000, 0x4000};
        for (UINT32 i = 0; i < 4; i++) {
            regions[i].cpu = (VOID *)(UINTPTR)(0x100000 + i * 0x10000);
            regions[i].pa = 0x200000 + i * 0x10000;
            regions[i].iova = iova[i];
            regions[i].bytes = bytes[i];
        }
        return gmu_domain_result;
    }
};

class MockGmu final : public Gmu {
public:
    Result Probe(const GpuPlatformData &) override { probed = true; return probe_result; }
    Result RscPdcInit() override { rsc_pdc = true; return rsc_result; }
    Result DownloadTcm() override { tcm = true; return tcm_result; }
    Result BootCm3() override { cm3 = true; return cm3_result; }
    Result WaitFwInit(UINT32) override { fw_wait = true; return fw_init_result; }
    Result SptpracEnable() override { sptprac = true; return sptprac_result; }
    Result HfiCtrlInit() override { hfi_ctrl = true; return hfi_ctrl_result; }
    Result HfiProtocolStart() override { hfi_proto = true; return hfi_proto_result; }
    Result OobSet(BOOL enable) override { oob = true; oob_enable = enable; return oob_result; }
    Result StartColdBoot() override { cold_boot = true; return cold_boot_result; }
    VOID AttachMemory(GpuMemory *) override { memory_attached = true; }
    Result LoadFirmwarePrealloc() override { firmware_prealloc = true; return fw_result; }
    Result HfiInit() override { hfi_inited = true; return hfi_result; }
    Result LoadAndStartHfi() override { loaded = true; return load_result; }
    Result ColdStart() override { cold = true; return cold_result; }
    Result PowerGx(UINT32) override { powered = true; return gx_result; }
    Result SetGxPerfIndex(UINT32 perf_index) override
    {
        set_perf = true;
        last_perf = perf_index;
        return set_perf_result;
    }
    VOID Reset() override { loaded = cold = powered = false; }
    BOOL probed = false, firmware_prealloc = false, hfi_inited = false;
    BOOL cold_boot = false, memory_attached = false;
    Result cold_boot_result = Result::Ok;
    BOOL rsc_pdc = false, tcm = false, cm3 = false, fw_wait = false;
    BOOL sptprac = false, hfi_ctrl = false, hfi_proto = false, oob = false, oob_enable = false;
    BOOL loaded = false, cold = false, powered = false;
    BOOL set_perf = false;
    UINT32 last_perf = 0;
    Result probe_result = Result::Ok, fw_result = Result::Ok, hfi_result = Result::Ok;
    Result rsc_result = Result::Ok, tcm_result = Result::Ok, cm3_result = Result::Ok;
    Result fw_init_result = Result::Ok, sptprac_result = Result::Ok;
    Result hfi_ctrl_result = Result::Ok, hfi_proto_result = Result::Ok, oob_result = Result::Ok;
    Result load_result = Result::Ok, cold_result = Result::Ok, gx_result = Result::Ok;
    Result set_perf_result = Result::Ok;
};

inline GpuPlatformData MockData()
{
    GpuPlatformData d{};
    for (UINT32 i = 0; i < (UINT32)Window::Count; i++) {
        d.base[i] = 0x1000u + i * 0x1000u;
        d.bytes[i] = 0x1000u;
    }
    static const UINT8 fw[4] = {0, 0, 0, 0};
    d.gmu_firmware = fw; d.gmu_firmware_bytes = sizeof(fw);
    d.sqe_firmware = fw; d.sqe_firmware_bytes = sizeof(fw);
    d.gfx[0] = {305000, 64}; d.gfx_count = 1;
    d.mx[0] = {305000, 64}; d.mx_count = 1;
    d.cx[0] = {200000, 48}; d.cx_count = 1;
    d.perf_index = 1;
    return d;
}

class MockIrq final : public GpuIrq {
public:
    Result Configure(const GpuPlatformData &, BOOL request_only) override
    {
        configured = true;
        requested = request_only;
        return configure_result;
    }
    Result FaultDetectInit() override { fault_inited = true; return fault_result; }
    Result Enable() override { enabled = true; return enable_result; }
    Result Start() override
    {
        started = true;
        start_order = MockCallTick();
        return start_result;
    }
    VOID Release() override
    {
        released = true;
        gMockIrqReleases++;
    }
    Result Poll(UINT32 *status_out) override { polled = true; if (status_out) *status_out = poll_status; return poll_result; }
    BOOL polled = false;
    UINT32 poll_status = 0;
    Result poll_result = Result::Ok;
    BOOL configured = false, requested = false, released = false, fault_inited = false, enabled = false;
    BOOL started = false;
    UINT32 start_order = 0;   /* MockCallTick() 戳：与 cp->self_test_order 比先后 */
    Result configure_result = Result::Ok, fault_result = Result::Ok, enable_result = Result::Ok;
    Result start_result = Result::Ok;
};

class MockCp final : public GpuCp {
public:
    Result Init() override { inited = true; return init_result; }
    Result RingStart() override { ring = true; return ring_result; }
    Result SelfTest() override
    {
        self_tested = true;
        self_test_order = MockCallTick();
        return self_test_result;
    }
    BOOL inited = false, ring = false, self_tested = false;
    UINT32 self_test_order = 0;   /* MockCallTick() 戳：必须早于 irq->start_order */
    Result init_result = Result::Ok, ring_result = Result::Ok;
    Result self_test_result = Result::Ok;
};

class MockZap final : public GpuZap {
public:
    Result Load() override { loaded = true; return load_result; }
    BOOL loaded = false;
    Result load_result = Result::Ok;
};

class MockBoard final : public GpuBoard {
public:
    Result Load(GpuPlatformData *data) override { *data = MockData(); return load_result; }
    GpuIo *MakeIo() override { auto p = new MockIo(); io = p; return p; }
    GpuPower *MakePower(GpuIo &) override { auto p = new MockPower(); power = p; return p; }
    GpuSmmu *MakeSmmu(GpuIo &, const GpuPlatformData &) override { auto p = new MockSmmu(); smmu = p; return p; }
    GpuMemory *MakeMemory(GpuIo &, const GpuPlatformData &) override { auto p = new MockMemory(); memory = p; return p; }
    Gmu *MakeGmu(GpuIo &, const GpuPlatformData &) override { auto p = new MockGmu(); gmu = p; return p; }
    GpuIrq *MakeIrq() override { auto p = new MockIrq(); irq = p; return p; }
    GpuCp *MakeCp(GpuIo &, GpuSmmu &, const GpuPlatformData &) override { auto p = new MockCp(); cp = p; return p; }
    GpuZap *MakeZap() override { auto p = new MockZap(); zap = p; return p; }

    MockIo *io = nullptr;
    MockPower *power = nullptr;
    MockSmmu *smmu = nullptr;
    MockMemory *memory = nullptr;
    MockGmu *gmu = nullptr;
    MockIrq *irq = nullptr;
    MockCp *cp = nullptr;
    MockZap *zap = nullptr;
    Result load_result = Result::Ok;
};

} // namespace dagu_gpu
#endif
