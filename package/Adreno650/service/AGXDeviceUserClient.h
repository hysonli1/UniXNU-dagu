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
    /* 拆掉本连接在 arena 里所有 BO 的**用户 CPU 映射**（`removeMappingForDescriptor`）。
     * 必须在 `ReleaseAllFor()` **之前**、`waitPendingWork()` 之后调用（GPU 已停用该 BO、
     * 但用户 PTE 还活着时释放物理页就是 pmap_assert_free/UAF）。
     * 与上游 NativeAdrenoUserClient.cpp 的 view 拆除路径等价；租约计数由
     * `A650BoArena::ReleaseAllFor()` 随后清零。 */
    void dropViews();
    /* 记录"连接为什么结束"：进程是否还在、退出状态、是否正在退出。 */
    void logExitReason(const CHAR8 *how);
    /* 一次性门闩：XNU 的 `IOUserClient::clientDied()` 末尾会调 `clientClose()`，所以
     * `clientDied → clientClose → free` 是一条**连着的**销毁链。下面两个标志保证
     * 这条链上"等 GPU 静默"与"EXIT 取证"各只发生一次（幂等），见同名实现注释。 */
    INT32 quiesce_ = 0;         /* 0 = 还没等过，1 = 已静默，-1 = 2 s 内没等到 */
    bool  exitLogged_ = false;  /* EXIT 日志只打第一条（clientDied 优先于 clientClose） */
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
    /* 本连接在插件窗口内用过的最高 GPU VA 末端（相对 vaStart_ 的峰值字节数）。
     * BoMap 成功后更新，交给 A650ServiceState 的 PluginSlotNoteVaPeak 做窗口用量取证。 */
    UINT64 vaPeak_ = 0;
};
#endif

} // namespace dagu_gpu
#endif
