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
    void setPluginSlot(UINT32 slot, UINT64 vaStart, UINT64 vaSize) {
        pluginSlot_ = slot;
        vaStart_ = vaStart;
        vaSize_ = vaSize;
    }
private:
    IOReturn run(UINT32 method, IOExternalMethodArguments *args, UINT32 depth = 0);
    /* Submit 与 SubmitManifest 共用的提交核心（IB 范围校验 + 喂 CP）。 */
    IOReturn SubmitCore(IOExternalMethodArguments *args, const struct abi::Submit *in,
                        struct abi::SubmitReply *out);
    IOReturn runInner(UINT32 method, IOExternalMethodArguments *args, UINT32 depth);
    void recordMethod(UINT32 method);
    void noteClose(const CHAR8 *how);
    /* 等最后一个在途 fence。true = 无在途或等待成功；false = 超时（调用方必须
     * **跳过 BO 回收**：宁可短暂泄漏也不在 GPU 仍在访问时 unmap → SMMU fault）。 */
    BOOL waitPendingWork();
    /* 记录"连接为什么结束"：进程是否还在、退出状态、是否正在退出。 */
    void logExitReason(const CHAR8 *how);
    bool live_ = false;
    UINT32 opens_ = 0;
    task_t task_ = nullptr;
    int    pid_ = 0;
    UINT32 type_ = 0;
    UINT32 openIndex_ = 0;
    UINT64 openedAt_ = 0;
    UINT32 methods_ = 0;
    UINT32 calls_ = 0;
    bool   closed_ = false;
    UINT32 pluginSlot_ = 0xffffffffu;
    UINT64 vaStart_ = 0;
    UINT64 vaSize_ = 0;
    UINT32 lastFence_ = 0;
    UINT32 submits_ = 0;
    UINT32 imports_ = 0;
};
#endif

} // namespace dagu_gpu
#endif
