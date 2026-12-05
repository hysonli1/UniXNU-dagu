/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Accelerator: 已运行 GPU 上下文的 IOKit 发布面（第 1 步：能被加载/可见）。
 *
 * 设计要点（依据同型机已工作实现与 XNU 的 IOKit 约定）：
 *  - 服务用 `new` + `init()` + `attach(IOService::getPlatform())` + `registerService()`
 *    发布，而不是靠 ADT 匹配——GPU 上下文是我们自己已经拉起来的，不需要 provider。
 *  - 与 userland 的线协议是我们自己的定长记录（见 service/A650Abi.h），
 *    **不是** Metal/Turnip 的 ABI。
 *  - 用户层的连接类必须叫 `AGXDeviceUserClient`、以 type `0x4147` 打开：
 *    进程沙箱只放行这个名字的 user client（Apple 的 Metal 插件走的就是这条路）。
 *    本步先占位，第 2 步再实现 16 个方法。
 */
#ifndef DAGU_GPU_A650_ACCELERATOR_H
#define DAGU_GPU_A650_ACCELERATOR_H
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuDevice;

/* 发布一次；重复调用返回 Ok（幂等）。device 必须在服务生命周期内有效。 */
Result PublishAccelerator(GpuDevice *device);
BOOL AcceleratorPublished();

/* 内核内自测：用 arena 分配一个 BO、在其中放一个空 IB（只有 fence 包）、
 * 走 userland 的那条路（SubmitIbs → WaitFence）验证整条链路。
 * 目的：在没有 userland 的情况下，把"提交路径"在真机上闭环。
 * 与 CP 自检（SelfTest）互补：那个验证 CP 能力，这个验证 IOKit 提交链路。 */
Result SelfTestSubmitPath();

} // namespace dagu_gpu
#endif
