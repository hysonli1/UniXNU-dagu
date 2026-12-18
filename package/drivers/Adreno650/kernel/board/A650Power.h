/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GpuPower implementation backed by kits/Sm8250Platform A650GmuPower.
 *
 * Kit mapping (reference: UniXNU-sm8250-common/kits/Sm8250Platform):
 *   CxOn()      -> A650GpuBringup(mode 3): gpu_cx_gdsc + gpu_cc_ahb_clk + smmu vote
 *   ClocksOn()  -> A650GmuClocksEnable(mode 6): GPLL0 votes, gmu_clk_src 200 MHz, 5 branches
 *   RscInit()   -> 空实现：RSC/RSCC 唤醒实际在 GMU 冷启动里做（A650GmuColdStart 阶段 3）
 *   GxOn()      -> **当前恒返回 Unsupported**（GX 上电走 GMU 的 OobSet 路径）；
 *   GxOff()     -> 空实现（掉电/回滚路径尚未实现，审计 GAP-33）
 *
 * ★ 现状说明（2026-12-04 审计后订正；2026-12-18 GAP-15 更新）：上表曾被写成
 *   "全部已接线"，与实现不符——`PowerGx` 在生产代码里零调用方、`GxOn` 恒
 *   Unsupported。GAP-15 的运行期 DCVS 不经过 A650Power，而是由
 *   A650GmuAdapter::SetGxPerfIndex 走独立锁的 HFI msg 30 纯投票（A650DcvsCore.h
 *   策略 + services/A650Publish.cpp 后台线程），本类不再承载换频。留此说明避免误读。
 */
#ifndef DAGU_GPU_A650_POWER_H
#define DAGU_GPU_A650_POWER_H
#include "GpuIo.h"
#include "GpuPower.h"
#include "A650GmuPower.h"

namespace dagu_gpu {

class A650Power final : public GpuPower {
public:
    explicit A650Power(GpuIo &io);
    /* 下方四个 static 回调是 *kit ABI*（A650GpuIo 的函数指针签名），
     * 保持 int/unsigned/size_t/void 原样：函数指针类型必须与 kit 完全一致，
     * 这里是 types.h 别名的明确例外。 */

    Result CxOn() override;
    Result ClocksOn() override;
    Result RscInit() override;
    Result GxOn(UINT32 perf_index) override;
    VOID GxOff() override;
    VOID CxOff() override;

    const A650GpuResult &LastGpu() const { return gpu_; }
    const A650GmuClocksResult &LastClocks() const { return clocks_; }

private:
    /* M3 pre-step: the CB/TBU path needs gcc_gpu_memnoc_gfx + gcc_gpu_snoc_dvm_gfx. */
    Result EnableGpuMemBranches();

    static int Read32(void *cookie, unsigned window, size_t offset, uint32_t *out);
    static int Write32(void *cookie, unsigned window, size_t offset, uint32_t value);
    static int Barrier(void *cookie);
    static void DelayUs(void *cookie, unsigned microseconds);

    GpuIo &io_;
    A650GpuIo kit_{};
    A650GpuResult gpu_{};
    A650GmuClocksResult clocks_{};
    BOOL cx_on_ = false;
};

} // namespace dagu_gpu
#endif
