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

/* 单地址空间契约：只拦插件类型 0x4147 的第二个客户端。 */
extern volatile int gPluginClientsLive;

/* 队列：官方语义是每客户端可开多个队列；我们只有一条 ring，所以只记账。 */
extern UINT64 gQueues[abi::kMaxQueues];
extern UINT32 gNextQueue;

GpuCp *ServiceCp();

} // namespace dagu_gpu
#endif
#endif
