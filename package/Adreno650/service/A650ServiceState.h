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

/* 多客户端插件槽位（对齐 SM8250_UniXNU-tb371fc：单 CB0/TTBR0 + 驱动侧划窗隔离）。
 * 槽 0 优先给 backboardd（512 MiB @ 0x80000000），槽 1..7 给 SpringBoard/Poster 等（各 128 MiB @ 0xA0000000..）。 */
static constexpr UINT32 kMaxPluginClients = 8;
static constexpr UINT32 kNoPluginSlot     = 0xffffffffu;
bool PluginSlotAcquire(const CHAR8 *comm, UINT32 *outSlot, UINT64 *outVaStart, UINT64 *outVaSize);
void PluginSlotRelease(UINT32 slot);

/* 队列：多客户端共享全局表，每条记录带 owner 连接校验，关闭连接时按 owner 回收。 */
static constexpr UINT32 kTotalQueues = abi::kMaxQueues * kMaxPluginClients;
extern UINT64 gQueues[kTotalQueues];
extern UINT32 gNextQueue;

GpuCp *ServiceCp();

} // namespace dagu_gpu
#endif
#endif
