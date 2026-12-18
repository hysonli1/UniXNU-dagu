/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AGXDeviceUserClient：与 userland 的 IOKit 连接面（类名必须叫这个，沙箱只放行此名）。
 * SK-02 从 service/A650Accelerator.cpp 原样搬移的声明，未改任何行为。 */
#ifndef DAGU_GPU_AGX_DEVICE_USER_CLIENT_H
#define DAGU_GPU_AGX_DEVICE_USER_CLIENT_H
#include "GpuTypes.h"
#include "GpuSmmu.h"      /* GAP-22 Phase 2：vmId_ 的默认值 kKernelVm / kFirstProcVm */
/* v116：`ScopedAccess` 的完整定义（方法 19 解析出来的访问清单要放进成员缓冲，
 * 而成员数组不能是**不完整类型**）。A650BoArena.h 自己带 A650Abi.h，
 * 顺带把 `abi::kMaxManifestAccesses` 也拿进来。 */
#include "A650BoArena.h"
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOUserClient.h>
#endif
namespace dagu_gpu {

/* ---- v116 Phase 2：每作业退休队列（实现在 service/A650Publish.cpp）-----------------
 *
 * 为什么这些入口在**类外**、且不需要 IOKit：它们是“提交侧”与“退休侧”共用的
 * 发布面。SubmitCore 在拿到 fence 后把“这一笔到底写了哪些 BO 的哪些页”记下来，
 * WaitFence / 后台退休线程 / 中断唤醒者都调 RetireCompletedJobs() 去**一次且仅
 * 一次**做 scoped cache 维护。
 *
 * 三条语义约定（调用方必须遵守）：
 *   ① `owner` 就是 `AGXDeviceUserClient *this`，即 arena 的归属指针；关闭前必须先
 *      调 CancelOwnerRetireJobs(this)，否则环里会留下指向已死连接的记录；
 *   ② `accesses[]` 只**读**：函数自己把 GPU-WRITE 的条目拷进环槽位（上限 16
 *      条，超出则这一笔降级为 full_acquire），调用方的数组可以立刻回栈；
 *   ③ 全部可从 sleep 上下文调；不会在持锁状态下回调进任何外部对象。 */

/* 登记一笔已签发 fence 的作业。`manifest_complete == FALSE`（客户端没发 manifest /
 * manifest 自报不完整）一律记成 full_acquire = TRUE —— 退休时退回 v115b 的全量路径。 */
VOID RecordSubmittedJob(UINT32 fence, const VOID *owner, BOOL manifest_complete,
                        const ScopedAccess *accesses, UINT32 access_count);

/* 推进退休：把 `fence <= hw_retired` 的作业逐个做 scoped cache 维护。
 * 已追平时**立即返回**（0 µs）——这就是 v116 去掉重复 CacheMaint 的核心。 */
VOID RetireCompletedJobs();

/* 关连接（clientClose / clientDied / free）**之前**调：把这个 owner 名下还没退休的
 * 作业全部作废（它们的 cache 维护已经没有意义，而且不能拿悬空指针去匹配），
 * 并顺手推进一次退休把水位放干净。 */
VOID CancelOwnerRetireJobs(const VOID *owner);

#ifdef DAGU_GPU_KERNEL
/* 4 KiB 只读状态页（`IOConnectMapMemory64(kStatusPageType)`）的取用入口。
 * 未启用 / 未分配 / 共享页不存在时返回 false，调用方必须回一个错误码（绝不能拿
 * nullptr 描述符去 `*memory = ...`）。成功时 `*md` **已经** `retain()` 过一次，
 * 引用归 IOKit 消费；`*options` 是 kIOMapAnywhere|kIOMapReadOnly。 */
BOOL StatusPageDescriptor(IOMemoryDescriptor **md, IOOptionBits *options);
#endif

#ifdef DAGU_GPU_KERNEL
struct OpenRecord;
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
    /* GAP-22 Phase 2：open 时由 A650Publish::MakeUserClient 一次性交过来 ——
     * 插件槽（纯记账）、独享 VA 窗（完整 2 GiB）、以及这个连接的 SMMU 地址空间。 */
    void setPluginSlot(UINT32 slot, UINT64 vaStart, UINT64 vaSize, UINT32 vmId) {
        pluginSlot_ = slot;
        vaStart_ = vaStart;
        vaSize_ = vaSize;
        vmId_ = vmId;
    }
private:
    IOReturn run(UINT32 method, IOExternalMethodArguments *args, UINT32 depth = 0);
    /* Submit 与 SubmitManifest 共用的提交核心（IB 范围校验 + 喂 CP）。 */
    IOReturn SubmitCore(IOExternalMethodArguments *args, const struct abi::Submit *in,
                        struct abi::SubmitReply *out, const ScopedAccess *accesses,
                        UINT32 access_count, BOOL manifest_complete, BOOL has_cpu_tags);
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
    /* 幂等拆地址空间：先 QuiesceAndDetachVm（CB0 切回内核），再 DestroyVm（先
     * TLBIASID 再还页表）。调用点保证 BO 已经全部释放（ReleaseAllFor 走的是
     * UnmapVm，页表还在）。成功后 vmId_ 归 kKernelVm，重复调用是空操作。 */
    void releaseVm();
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
    /* 诊断表条目缓存（A650Diag.cpp 的 gOpenTable）：条目一旦按 pid 建立就**永不回收/
     * 复用**（OpenRecordFor 只写 pid，没有删除路径），所以这个指针在连接存活期间稳定。
     * recordMethod 热路径直接对 rec->calls / rec->methods 做原子更新，不再拿 QueueLock
     * 或线性扫表。initWithTask 里建立条目后缓存一次，失败（表满/pid 无效）则保持空。 */
    OpenRecord *openRec_ = nullptr;
    bool   closed_ = false;
    UINT32 pluginSlot_ = 0xffffffffu;
    UINT64 vaStart_ = 0;
    UINT64 vaSize_ = 0;
    /* GAP-22 Phase 2：本连接独享的 SMMU 地址空间（>= kFirstProcVm；默认 kKernelVm
     * = 没有独立地址空间，BoMap/Submit 走全局内核窗 —— 兼容 host 与单 CB0 回退）。 */
    UINT32 vmId_ = kKernelVm;
    UINT32 lastFence_ = 0;
    UINT32 submits_ = 0;
    UINT32 imports_ = 0;
    /* 本连接在插件窗口内用过的最高 GPU VA 末端（相对 vaStart_ 的峰值字节数）。
     * BoMap 成功后更新，交给 A650ServiceState 的 PluginSlotNoteVaPeak 做窗口用量取证。 */
    UINT64 vaPeak_ = 0;
    /* ---- v116：方法 19（SubmitManifest）解析出来的访问清单 ----
     * 4080 B 的 SubmitManifest 记录本身是**调用方的**缓冲（只取指针，绝不拷到内核栈），
     * 但解析后的 40 × 32 B = 1280 B 的 ScopedAccess 数组必须有个稳定的家：提交路径
     * 已经压着 vas/lens 1.5 KiB + SubmitIbs 的 PM4 缓冲，再往栈上加 1280 B 就会把
     * 16 KiB 内核栈顶穿（v113 已经真机复现过 "Invalid kernel stack pointer"）。
     * 挂在连接对象上还顺带保证了"同一连接的两个并发 em 提交不会互相踩"（XNU 对同一
     * 连接的外部方法调用是串行的）。 */
    ScopedAccess manifestAccess_[abi::kMaxManifestAccesses];
};
#endif

} // namespace dagu_gpu
#endif
