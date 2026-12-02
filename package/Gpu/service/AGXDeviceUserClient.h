/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AGXDeviceUserClient：与 userland 的 IOKit 连接面（类名必须叫这个，沙箱只放行此名）。
 * SK-02 从 service/A650Accelerator.cpp 原样搬移的声明，未改任何行为。 */
#ifndef DAGU_GPU_AGX_DEVICE_USER_CLIENT_H
#define DAGU_GPU_AGX_DEVICE_USER_CLIENT_H
#include "GpuTypes.h"
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOUserClient.h>
#endif

namespace dagu_gpu {

#ifdef DAGU_GPU_KERNEL
class AGXDeviceUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AGXDeviceUserClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    using IOUserClient::clientMemoryForType;   /* 基类另有 OSSharedPtr 重载，勿遮蔽 */
    IOReturn clientClose() override;
    /* 进程死亡路径（iokit_remove_connect / iokit_task_terminate 调用），
     * 与 clientClose 区分开才能判断"是主动关，还是进程死了"。 */
    IOReturn clientDied() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                           IOExternalMethodDispatch *dispatch, OSObject *target,
                           void *reference) override;
    void notePluginSlot(bool holds) { holdsPluginSlot_ = holds; }   /* MakeUserClient 用 */
private:
    IOReturn run(UINT32 method, IOExternalMethodArguments *args, UINT32 depth = 0);
    /* Submit 与 SubmitManifest 共用的提交核心（IB 范围校验 + 喂 CP）。 */
    IOReturn SubmitCore(IOExternalMethodArguments *args, const struct abi::Submit *in,
                        struct abi::SubmitReply *out);
    IOReturn runInner(UINT32 method, IOExternalMethodArguments *args, UINT32 depth);
    void recordMethod(UINT32 method);
    void noteClose(const CHAR8 *how);
    /* 记录"连接为什么结束"：进程是否还在、退出状态、是否正在退出。 */
    void logExitReason(const CHAR8 *how);
    bool live_ = false;
    UINT32 opens_ = 0;
    int    pid_ = 0;
    UINT32 type_ = 0;
    UINT32 openIndex_ = 0;
    UINT64 openedAt_ = 0;
    UINT32 methods_ = 0;
    UINT32 calls_ = 0;
    bool   closed_ = false;
    bool   holdsPluginSlot_ = false;
};
#endif

} // namespace dagu_gpu
#endif
