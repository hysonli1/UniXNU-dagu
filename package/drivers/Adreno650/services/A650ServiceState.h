/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 服务层共享状态（A650Publish 与 A650UserClient 两个 TU 之间）。
 * SK-02 从 service/A650Accelerator.cpp 原样搬移的声明，未改任何行为。 */
#ifndef DAGU_GPU_A650_SERVICE_STATE_H
#define DAGU_GPU_A650_SERVICE_STATE_H
#include "GpuTypes.h"

#ifdef DAGU_GPU_KERNEL
#include "A650Abi.h"
#include "A650BoArena.h"

namespace dagu_gpu {

/* kern_exec.c 里的 GPU addon 全局计数器（非 static）。用来判断 addon 的写入与两处挂载
 * 到底成不成——这是"daemon 为什么没起来"唯一现成的内核侧证据。 */
extern "C" {
extern volatile int native_gpu_addon_stage;
extern volatile int native_gpu_addon_status;
extern volatile int native_gpu_addon2_stage;
extern volatile int native_gpu_addon2_status;
extern volatile int native_gpu_addon_files;
extern volatile int native_gpu_addon_written;
extern volatile int native_gpu_addon_failed;
extern volatile int native_gpu_addon_error;
}

class GpuDevice;
class GpuCp;

/* 发布时确定、之后只读的设备信息；Query/GetDeviceInfo 从这里回。 */
struct PublishedInfo {
    abi::Params params{};
    abi::DeviceInfo info{};
};

extern PublishedInfo gInfo;
extern A650BoArena gArena;
extern GpuDevice *gDevice;
extern UINT32 gFenceSeq;

/* 多客户端并发槽位。GAP-22 Phase 2 起**彻底拆除 13 槽切窗限制**：每个插件连接
 * 拿到的是一个独立的 SMMU 地址空间（A650Smmu::CreateVm），所以不再需要按 VA
 * 划窗 —— 每个连接都可以用**完整 2 GiB** 的 0x80000000..0x1_0000_0000
 * （旧单槽是 128 MiB，16 倍），并且连接之间在页表层面天然隔离（重叠检查按 VM
 * 分别做）。槽位现在只用来记账（谁打开了、VA 峰值多少），不参与地址分配。
 *
 * 上限 64 = A650Smmu::kMaxProcVms：一个槽位对应一个 VM，两者必须同步。
 * 超 64 并发仍返回 kIOReturnBusy 并打印持有者清单（与旧行为一致）。 */
static constexpr UINT32 kMaxGpuClients = 64u;
/* 平滑过渡：旧的 kMaxPluginClients 保留为别名（槽位表大小 == VM 上限）。 */
static constexpr UINT32 kMaxPluginClients = kMaxGpuClients;
static constexpr UINT32 kNoPluginSlot     = 0xffffffffu;
/* 每个连接独享的 GPU VA 窗（完整 2 GiB）：落在页表 L1[2]/L1[3]，避开内核子树 L1[1]。 */
static constexpr UINT64 kClientVaStart = 0x80000000ull;
static constexpr UINT64 kClientVaSize  = 0x80000000ull;
/* 槽位上限必须与 SMMU 的进程 VM 上限一致：一个槽位 = 一个 VM = 一张页表。
 * 任何一侧单独改动都会在这里断掉，而不是真机上跑到"槽位拿到了但 VM 建不出来"。 */
static_assert(kMaxGpuClients <= kMaxProcVms,
              "A650ServiceState: more client slots than SMMU process VMs");
/* pid 仅用于占槽诊断（PluginSlotRelease / 爆槽快照会把持有者打出来）；
 * 默认 0 保持旧调用点的两/四参调用形态不变。 */
bool PluginSlotAcquire(const CHAR8 *comm, UINT32 *outSlot, UINT64 *outVaStart, UINT64 *outVaSize,
                       INT32 pid = 0);
void PluginSlotRelease(UINT32 slot);
/* 本槽位映射过的 VA 高水位（BoMap 后由 A650UserClient 上报）：
 * 锁保护下取 max()，槽释放时随持有者快照一起打印，用于区分“真并发爆槽”与“槽位泄漏”。 */
void PluginSlotNoteVaPeak(UINT32 slot, UINT64 peakBytes);

/* 队列：多客户端共享全局表，每条记录带 owner 连接校验，关闭连接时按 owner 回收。 */
static constexpr UINT32 kTotalQueues = abi::kMaxQueues * kMaxPluginClients;
extern UINT64 gQueues[kTotalQueues];
extern UINT32 gNextQueue;

GpuCp *ServiceCp();

} // namespace dagu_gpu
#endif
#endif
