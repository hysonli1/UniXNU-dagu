/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AGXDeviceUserClient：实例生命周期 + 20 方法分派（run/runInner/externalMethod）。
 * SK-02 从 service/A650Accelerator.cpp 原样搬移，未改任何行为。 */
#include "A650Accelerator.h"

#ifdef DAGU_GPU_KERNEL

#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOCatalogue.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>   /* gIOCatalogue->addDrivers：运行时登记 personality */
#include <libkern/OSKextLib.h>                  /* OSKextLoadKextWithIdentifier */
#include <libkern/c++/OSMetaClass.h>            /* getMetaClassWithName / getClassSize */   /* attach() 需要完整的 IOPlatformExpert 类型 */
#include <kern/task.h>                          /* task_pid()                    —— kern/task.h:1261 */
#include <mach/mach_time.h>                     /* mach_absolute_time()          —— mach_time.h:55 */
#include <kern/clock.h>                         /* absolutetime_to_nanoseconds() —— clock.h:242 */
#endif
#include "A650Abi.h"
#include "A650LogPolicy.h"
#include "A650BoArena.h"
#include "GpuDevice.h"
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"   /* 方法级 TRACE_SPAN（TAG_GPU/GPU_CLIENT） */
#ifdef DAGU_GPU_KERNEL
/* proc_find / proc_rele / p_stat / p_xstat / P_WEXIT：用于记录客户端"为什么退出"。
 * 这组头会带进 osfmk 的 smr.h，它在 clang-20 的 -Werror 下会报 -Wdeprecated-volatile
 * （XNU 自己用不同告警级别编译，所以不会报）。这里只对这一段包含静音该告警，
 * 不去改全局编译选项。 */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-volatile"
#include <sys/proc_internal.h>
#pragma clang diagnostic pop
extern "C" int boot_log_step(uint32_t id, uint64_t arg) __attribute__((weak_import));
#endif
#include "A650ServiceState.h"
#include "A650Diag.h"
#include "A650Layout.h"
#include "AGXDeviceUserClient.h"

namespace dagu_gpu {

namespace {
/* 方法级 Trace 跨度（RAII）：每个分发 case 一个，析构时落一条事件 —— 这样**每条**
 * return 路径（含早退/参数拒绝/异常）都恰好产生一条，不会漏、也不会重复计数。
 * 构造里的 `IsEnabled() ? NowTicks() : 0` 就是 TRACE_SPAN_BEGIN 的展开；
 * 关闭时 t0 == 0，TRACE_SPAN_END 直接跳过（零虚假耗时）。
 * `arg0` 由调用点在拿到有意义的值后补（handle / fence / 结果码）。 */
struct ClientSpan {
    UINT64 t0;
    UINT32 event;
    UINT64 arg0;
    explicit ClientSpan(UINT32 ev)
        : t0(::DebugTrace::IsEnabled() ? ::DebugTrace::NowTicks() : 0ULL), event(ev), arg0(0) {}
    VOID Arg(UINT64 a) { arg0 = a; }
    ~ClientSpan() { TRACE_SPAN_END(t0, TAG_GPU, GPU_CLIENT, event, arg0); }
};

/* dagu-gpu-step-log：硬复位现场取证开关，默认 0（关闭）。
 * boot_log_step 每次调用会同步写 4 KiB 块并触发阻塞式 UFS SYNCHRONIZE CACHE（在
 * log=1 下），放在每次 GPU ioctl 的路径上等于把热路径拖死。启动参数只解析一次并
 * 缓存；多线程首次同时调用时解析的是同一份只读启动参数，结果一致。 */
constexpr INT32 kStepLogUnset = -1;
INT32 gStepLog = kStepLogUnset;

BOOL StepLogEnabled()
{
    INT32 on = __atomic_load_n(&gStepLog, __ATOMIC_ACQUIRE);
    if (on >= 0) return on != 0;
    INT32 want = 0;
    /* 仅在显式 dagu-gpu-step-log=1 时开启；未设或其他取值都按关闭处理。 */
    on = (PE_parse_boot_argn("dagu-gpu-step-log", &want, sizeof(want)) && want == 1) ? 1 : 0;
    __atomic_store_n(&gStepLog, on, __ATOMIC_RELEASE);
    return on != 0;
}
} // namespace

/* A650LogPolicy.h 固定了 kIOReturnTimeout 的数值（host 侧没有 IOReturn.h 可引用）；
 * 这里保证它和内核真值一致，否则「纯非阻塞轮询」的分类判据整体失效。 */
static_assert(kIOReturnTimeoutValue == (UINT32)kIOReturnTimeout,
              "A650LogPolicy: kIOReturnTimeout value drifted");

/* 逐调用日志（enter/exit、每次 Submit 等）统一走 LOG_VERBOSE / LOG_DEBUG 的编译期与运行期门控；
 * 旧 `dagu-gpu-verbose` boot arg 已由 DebugUtil v2 的 `dagu-log-gpu-v|d` 取代，无需再自己解析。 */

static IOLock *QueueLock();
static UINT32 QueueReleaseAllOf(const void *owner);

OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

bool AGXDeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;

    /* 进程身份 + 本进程第几次 open + 上一次 open 调过哪些方法：
     * 这是区分"枚举探测"与"设备创建重开"的唯一可靠手段。 */
    task_ = owningTask;   /* 借用指针（不增引用计数），IOUserClient 存活期间有效 */
    pid_ = task_pid(owningTask);
    type_ = type;
    openedAt_ = mach_absolute_time();
    closed_ = false;
    methods_ = 0;
    calls_ = 0;
    imports_ = 0;
    {
        /* C2：与 recordMethod / noteClose 同一把锁，保证 prevType/prevMethods
         * 与本次 opens 递增是同一个读-改-写（否则“上一次 open 调了哪些方法”
         * 这条唯一的判据会在并发 open 时错位）。 */
        /* 先声明再取锁：prev* / prev[] 之后要在**锁外**打日志（日志会拿 console 锁，
         * 不能在临界区里调）。 */
        UINT32 prevType = 0;
        UINT32 prevMethods = 0;
        CHAR8 prev[192] = {0};
        UINT32 prevOpenIndex = 0;
        IOLock *const lock = QueueLock();
        if (lock) IOLockLock(lock);
        OpenRecord *rec = OpenRecordFor(pid_, true);
        prevType = rec ? rec->lastType : 0;
        __atomic_store_n(&openRec_, rec, __ATOMIC_RELEASE);
        if (rec) {
            /* methods/calls 由 recordMethod 无锁原子更新（同一 pid 的多条连接共享条目），
             * 这里用原子交换/清零，避免与热路径的 fetch_or/add 形成撕裂的读-改-写。 */
            prevMethods = __atomic_exchange_n(&rec->methods, 0u, __ATOMIC_RELAXED);
            openIndex_ = __atomic_add_fetch(&rec->opens, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&rec->calls, 0u, __ATOMIC_RELAXED);
            rec->lastType = type_;
            prevOpenIndex = openIndex_;
        }
        if (lock) IOLockUnlock(lock);
        if (type == abi::kPluginOpenType) {
            LOG_DEBUG(TAG_GPU, GPU_LIFE,
                "OPEN pid=%d type=0x%x plugin=1 this-pid-open#%u prevType=0x%x prevMethods=[%s]\n",
                pid_, type_, prevOpenIndex, prevType,
                BuildMethodSet(prevMethods, prev, (UINT32)sizeof prev));
        } else {
            LOG_VERBOSE(TAG_GPU, GPU_LIFE,
                "OPEN pid=%d type=0x%x plugin=0 this-pid-open#%u prevType=0x%x prevMethods=[%s]\n",
                pid_, type_, prevOpenIndex, prevType,
                BuildMethodSet(prevMethods, prev, (UINT32)sizeof prev));
        }
        /* 只对"真实插件连接"打横幅：进度打点也是 open（type 高位 0x4147xxxx），
         * 若不加这个条件，一次启动会刷出 60+ 条假"第二次 open"信号。 */
        if (prevOpenIndex >= 2 && type == abi::kPluginOpenType) {
            LOG_WARN(TAG_GPU, GPU_LIFE,
                "##### OPEN #%u pid=%d: previous type=0x%x methods=[%s]; now type=0x%x -> %s #####\n",
                prevOpenIndex, pid_, prevType, BuildMethodSet(prevMethods, prev, (UINT32)sizeof prev),
                type_, (prevType != type_) ? "DIFFERENT TYPE (device create)" : "SAME TYPE (enumeration/reopen)");
        }
    }
    if (type != abi::kPluginOpenType) {
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "user client opened with non-plugin type=0x%x (pid=%d)\n", type, pid_);
    }
    live_ = true;
    ++opens_;

#ifdef DAGU_GPU_KERNEL
    static bool loggedAddon = false;
    if (!loggedAddon) {
        loggedAddon = true;
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
            "[after mount] gpu addon: extensions stage=%d status=%d, daemons stage=%d status=%d, "
            "files=%d written=%d failed=%d error=%d\n",
            native_gpu_addon_stage, native_gpu_addon_status,
            native_gpu_addon2_stage, native_gpu_addon2_status,
            native_gpu_addon_files, native_gpu_addon_written,
            native_gpu_addon_failed, native_gpu_addon_error);
    }
#endif
    return true;
}

IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                 IOMemoryDescriptor **memory)
{
    if (!memory) return kIOReturnBadArgument;
    *memory = nullptr;

    /* ---- v116：4 KiB 只读共享状态页（'STAT'）----
     * 用户态 IOConnectMapMemory64(kStatusPageType) 拿一页只读映射，直接读
     * submitted / global_retired / flags / fault_epoch，**零陷入**。
     * 内核只在退休锁内按 seqlock 写它（见 A650Publish.cpp 的 PublishSharedStatusLocked），
     * 所以用户态永远读到自洽快照；`kIOMapReadOnly` 保证它不能反过来伪造进度
     * （否则显示端会拿一个假的"已完成"去换帧 —— 红线 #2 撕屏）。
     * 未启用（dagu-gpu-status-page=0）或分配失败时返回 Unsupported，客户端退回轮询。 */
    if (type == abi::kStatusPageType) {
        IOMemoryDescriptor *status = nullptr;
        IOOptionBits status_options = 0;
        if (!StatusPageDescriptor(&status, &status_options) || !status) {
            LOG_VERBOSE(TAG_GPU, GPU_PUBLISH,
                        "clientMemoryForType: status page requested but disabled (pid=%d)\n", pid_);
            return kIOReturnUnsupported;
        }
        if (options) *options = status_options;
        *memory = status;   /* 引用是 StatusPageDescriptor 里 retain 的那一份，交给 IOKit 消费 */
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
                  "clientMemoryForType: status page handed out (pid=%d, 4096 B RO)\n", pid_);
        return kIOReturnSuccess;
    }

    /* ---- 隧道 mailbox（0xC0DE）----
     * 客户端的 openMailbox() 用 IOConnectMapMemory64(0xC0DE) 拿一页，并要求首字是 'MAIL'
     * （NativeAdrenoUserTest.h:81-87）。这是 selector 通道被判不可用时的后备通道。 */
    constexpr UINT32 kMailboxType  = 0xC0DEu;
    constexpr UINT32 kMailboxMagic = 0x4d41494cu;   /* 'MAIL' */
    if (type == kMailboxType) {
        static IOMemoryDescriptor *mailbox = nullptr;
        if (!mailbox) {
            IOBufferMemoryDescriptor *buffer =
                IOBufferMemoryDescriptor::withCapacity(0x1000, kIODirectionOutIn);
            if (!buffer) return kIOReturnNoMemory;
            UINT32 *words = static_cast<UINT32 *>(buffer->getBytesNoCopy());
            if (words) words[0] = kMailboxMagic;
            mailbox = buffer;          /* 缓存：unmap 会再次调用本函数，必须给同一份描述符 */
        }
        if (options) *options |= kIOMapInhibitCache;
        mailbox->retain();
        *memory = mailbox;
        LOG_VERBOSE(TAG_GPU, GPU_PUBLISH, "clientMemoryForType: mailbox page handed out\n");
        return kIOReturnSuccess;
    }

    /* ---- F2 / v110：token → owning descriptor ----
     * token 就是 slot+1（1..kMaxBo 全可枚举）。旧实现 `HandleForToken(type, &handle)`
     * 不看归属，任何连接都能拿 token=1..2048 把**别人** BO 的物理页用
     * IOConnectMapMemory64 映射进自己的地址空间 —— 这是一条跨连接读内核内存
     * （GPU BO 里就是别的进程的显存内容）的通道。
     * `DescriptorForToken` 现在一次性做完三重门禁：归属、`leases > 0`（调用方必须先
     * BoCpuMap 登记）、`!unreleasable`；并且**在锁内 `retain()`** 把 descriptor 钉住
     * 后交给我们。所以：成功返回时这份引用必须原样交给 IOKit（`*memory = md`），
     * 任何失败返回路径都必须自己 `release()`，否则引用计数泄漏。 */
    IOMemoryDescriptor *md = nullptr;
    BOOL bo_wc = false;
    const Result dr = gArena.DescriptorForToken(type, &md, &bo_wc, this);
    if (dr != Result::Ok || !md) {
        LOG_ERROR(TAG_GPU, GPU_PUBLISH,
            "clientMemoryForType type=%u: no leased BO for this connection (owner=%p)\n",
            type, (const void *)this);
        return dr == Result::Busy ? kIOReturnBusy : kIOReturnBadArgument;
    }

    /* ★ 不再强行 `|= kIOMapInhibitCache`（2026-12-04，GAP-10 实验）。
     *
     * 原因：Turnip 的 darwin_bo_map 自己按能力位选缓存模式
     *   （tu_knl_darwin.cc:1319-1321）：
     *     宣告了 OwnedCoherent → kIOMapCopybackCache (0x300)
     *     否则                  → kIOMapWriteCombineCache (0x400)
     * 而我们原来 OR 上 kIOMapInhibitCache (0x100)，0x300|0x100 = 0x400，
     * **把客户端选的 Copyback 静默改成了 WriteCombine**——客户端以为拿到的是
     * 回写一致的映射，实际不是。Turnip 源码注释也明说缓存模式取自这些 flags，
     * 而不是驱动返回的 descriptor。
     *
     * 先如实把客户端的原始选择打出来，并把最终值记下来，便于下一轮判读；
     * 是否要配套"提交前 clean/invalidate"（真正兑现 OwnedCoherent）见 GAP-10。 */
    const IOOptionBits asked = options ? *options : 0;
    const IOOptionBits want = asked & (IOOptionBits)kIOMapCacheMask;
    /* C2：客户端给的缓存模式必须是 kIOMapCacheMask 里的**单个**合法取值。
     * 以前是原样回传：用户态可以塞进任意位组合（例如 0x300|0x400 = 0x700），
     * 内核随后按“两者都要”去建映射 —— 实际行为取决于 pmap 的分支顺序，
     * 等于让用户态决定内核的映射属性。这里只放行 io 使用的四种，其余拒绝。 */
    if (want != (IOOptionBits)kIOMapDefaultCache &&
        want != (IOOptionBits)kIOMapWriteCombineCache &&
        want != (IOOptionBits)kIOMapCopybackCache &&
        want != (IOOptionBits)kIOMapInhibitCache) {
        LOG_ERROR(TAG_GPU, GPU_PUBLISH,
            "clientMemoryForType: bo token=%u refused, illegal cache mode 0x%x "
            "(allowed: 0x%x/0x%x/0x%x/0x%x)\n",
            type, (UINT32)want, (UINT32)kIOMapDefaultCache,
            (UINT32)kIOMapWriteCombineCache, (UINT32)kIOMapCopybackCache,
            (UINT32)kIOMapInhibitCache);
        md->release();   /* 引用是 DescriptorForToken 锁内 retain 的，失败路径必须还 */
        return kIOReturnBadArgument;
    }
    if (options) {
        *options &= ~(IOOptionBits)kIOMapCacheMask;   /* 清掉我们不再主张的缓存位 */
        *options |= want;
    }
    if (bo_wc && options) {
        /* 背衬是 write-combined（分配时客户端没宣告 OwnedCoherent）⇒ 用户映射必须
         * 对齐到同一个缓存模式。Turnip 自己也会按 kIOMapWriteCombineCache 取映射，
         * 这里只是把"背衬属性"与"映射属性"钉死成一对，避免 CPU 写 D-cache/GPU 读
         * DRAM 之间没有一致路径。 */
        *options &= ~(IOOptionBits)kIOMapCacheMask;
        *options |= (IOOptionBits)kIOMapWriteCombineCache;
    }
    /* 引用计数：这份 retain 来自 DescriptorForToken（锁内），原样交给 IOKit 消费。 */
    *memory = md;
    LOG_VERBOSE(TAG_GPU, GPU_PUBLISH,
        "clientMemoryForType: bo token=%u asked=0x%x cacheMode=0x%x bytes=%llu\n",
        type, (UINT32)asked, (UINT32)(*options & kIOMapCacheMask),
        (unsigned long long)md->getLength());
    return kIOReturnSuccess;
}

/* 连接为什么结束：
 *   clientClose —— 用户态主动 IOServiceClose（枚举探测、正常收尾）或最后一个引用释放；
 *   clientDied  —— 任务死亡/端口销毁路径（iokit_remove_connect、iokit_task_terminate）。
 * 光看"close"无法区分"客户端放弃"与"进程崩了"，这一步把两者分开，并尽量取到退出状态。
 *
 * 这里用 proc_find() 拿**带引用的** proc，读完立刻 proc_rele，不去保存裸 proc 指针
 * （进程随时可能被收割，裸指针会变成悬垂）。proc_find 找不到 ⇒ 说明已被 reap。 */
void AGXDeviceUserClient::logExitReason(const CHAR8 *how)
{
    /* 一次性：clientDied 已经留下 EXIT how=clientDied + xstat，紧跟其后的 clientClose
     * 再打一条 how=clientClose 会让人误以为这是一次正常关闭（同一 pid 两条 EXIT）。
     * 只保留第一条，异常退出的语义不会被后续"正常关闭"的字符串盖掉。 */
    if (exitLogged_) return;
    exitLogged_ = true;
#ifdef DAGU_GPU_KERNEL
    if (pid_ <= 0) return;
    proc_t p = proc_find(pid_);
    if (p == nullptr) {
        LOG_DEBUG(TAG_GPU, GPU_LIFE, "EXIT how=%s pid=%d proc=gone (already reaped)\n", how, pid_);
        return;
    }
    const int stat = (int)p->p_stat;
    const UINT32 xstat = (UINT32)p->p_xstat;
    const bool wexit = (p->p_flag & P_WEXIT) != 0;
    CHAR8 comm[24];
    UINT32 i = 0;
    for (; i + 1 < sizeof comm && p->p_comm[i] != '\0'; ++i) comm[i] = p->p_comm[i];
    comm[i] = '\0';
    proc_rele(p);
    /* 正常收尾（clientClose/free）降为 DEBUG；异常退出（非 0 exit status 或 clientDied）留 WARN。 */
    const bool abnormal = (xstat != 0) ||
                          (how != nullptr && __builtin_strcmp(how, "clientDied") == 0);
    if (type_ == abi::kPluginOpenType && abnormal) {
        LOG_WARN(TAG_GPU, GPU_LIFE,
            "EXIT how=%s pid=%d comm=%s stat=%d xstat=0x%x wexit=%d\n",
            how, pid_, comm, stat, xstat, (int)wexit);
    } else {
        LOG_DEBUG(TAG_GPU, GPU_LIFE,
            "EXIT how=%s pid=%d comm=%s stat=%d xstat=0x%x wexit=%d\n",
            how, pid_, comm, stat, xstat, (int)wexit);
    }
#else
    (void)how;
#endif
}

/* 等最后一个在途提交真正 retire。返回 true = 无在途或等待成功；false = 2 s 内没等到
 * （异步提交后 CP 挂死就是这种形态）。**失败时不清 lastFence_**：后续路径仍然知道
 * 有在途提交，宁可短暂泄漏 BO 也不在 GPU 还可能读的时候 unmap（红线 #4）。 */
BOOL AGXDeviceUserClient::waitPendingWork()
{
    /* **一次性**：XNU 的 `IOUserClient::clientDied()` 末尾会调 `clientClose()`，
     * 于是 clientDied → clientClose → free 会连调三次。每次 2 s 的超时等待会叠成 6 s
     * 的任务终止停顿（Jetsam 打死进程正好走这条路，容易被 watchdog 记一笔），而结果
     * 三次之间不可能变好 —— 超时说明 CP 已挂死。所以首次决定后缓存，后续调用复用；
     * 回收与否因此只有一个结论（幂等）。 */
    if (quiesce_ != 0) return quiesce_ > 0;
    const UINT32 seq = lastFence_;
    if (!seq) { quiesce_ = 1; return true; }
    GpuCp *c = ServiceCp();
    if (!c) {
        lastFence_ = 0;   /* 没有 CP 实例（host 构建/未发布）：不存在在途 GPU 访问 */
        quiesce_ = 1;
        return true;
    }
    if (c->WaitFenceTimeout(seq, 2000000000ull) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_CLIENT,
                  "pending fence %u did not retire in 2s; keeping this client's BOs mapped\n", seq);
        quiesce_ = -1;
        return false;
    }
    lastFence_ = 0;
    quiesce_ = 1;
    return true;
}

/* 拆掉本连接所有 BO 的**用户 CPU 映射**（IOConnectMapMemory64 建的那些 IOMemoryMap）。
 *
 * 为什么必须显式拆（v110 panic 的直接原因）：进程被 Jetsam SIGKILL 时，Corpse 里的
 * `IOMemoryMap::taskDied()` 会**跳过** unmap —— descriptor 的引用计数回到 1，但用户
 * pmap 里留着 PTE。此时释放物理页/描述符就会在 pmap 回收时
 * `pmap_assert_free: Found at least one mapping to 0x... (User CPU mapping)` panic
 * （v109 真机 291 s）。所以关闭路径必须是：
 *     waitPendingWork() → dropViews() → ReleaseAllFor()
 * 顺带解决 fl27 的 never_unmap：租约清零后 Free 才能真的回收条目。 */
/* GAP-22 Phase 2：拆掉本连接的 SMMU 地址空间（幂等）。
 *
 * 顺序是硬铁律（见各调用点的销毁链）：
 *   ① `QuiesceAndDetachVm` —— 若 CB0.TTBR0 还指着本 VM，先 drain 在途工作再切回
 *      kernel_vm_。**必须先切开**，否则 DestroyVm 释放根表后硬件还在用它走表。
 *   ② `DestroyVm` —— 内部先 TLBIASID（页表页与 ASID 都还活着），再逐张还表，
 *      最后清槽让 ASID 可被游标重新命中。
 * `vmId_` 先摘成 kKernelVm 再动手：这样哪怕 QuiesceAndDetachVm 里 sleep 很久、
 * 期间重入 free()/clientClose()，第二次调用也直接返回（不会二次 DestroyVm，
 * 更不会去拆一个已经复用的 vm 号）。 */
void AGXDeviceUserClient::releaseVm()
{
    if (vmId_ < kFirstProcVm) return;
    const UINT32 vm = vmId_;
    vmId_ = kKernelVm;
    GpuCp *const cp = ServiceCp();
    GpuSmmu *const smmu = gDevice ? gDevice->Smmu() : nullptr;
    /* ---- 双 2 s 排空合一（P0，Jetsam/退出停顿）----
     * waitPendingWork() 已经是一次权威的排空：quiesce_ == 1 表示"这个连接没有在途
     * 工作"，== -1 表示"2 s 内没等到"（CP 上有一笔永不退休的提交）。
     * 下面这第二个 2 s 来自 cp->QuiesceAndDetachVm 内部的 drain（同一个 issued_seq_）：
     * 结论不可能与上一次不同，只会把进程终止的停顿从 2 s 拉成 4 s。所以：
     *   - 已知静默（quiesce_ == 1）：正常路径 —— 切离 CB0.TTBR0 → DestroyVm（顺序不可
     *     颠倒：先释放根表而硬件还在走表 = 页表级 UAF）；
     *   - 已知未静默（quiesce_ == -1）且 CP 尚未锁存中毒：**整个地址空间原地泄漏** ——
     *     CB0.TTBR0 / cp->active_vm_ / 页表三者继续彼此一致（谁都不用改），vm 槽位不复用
     *     因此 cp 里那个 active_vm_ 不会被新连接误命中。第二轮 2 s 只会在"CP 已挂死"
     *     的现场出现，此时宁可漏 1 个 root 表 + 1/64 槽位，也不拿硬件正在走表的页去
     *     还池子（leak beats SMMU fault，与红线 #4 同一取舍）；
     *     想让这条路径也回收，需要 A650Cp::QuiesceAndDetachVm 增加"drain 已做过"参数
     *     （cp/ 不在本次改动边界内）。
     *   - CP 已中毒：QuiesceAndDetachVm 内部本来就会跳过 drain（它检查 !poisoned_），
     *     所以照常走"切离 + DestroyVm"，既不卡也不漏。 */
    if (quiesce_ < 0 && cp && !cp->IsPoisoned()) {
        LOG_ERROR(TAG_GPU, GPU_LIFE,
                  "releaseVm pid=%d vm=%u: pending fence never retired; keeping the address "
                  "space (CB0 stays on a live table, no 2nd 2s drain)\n", pid_, vm);
        return;
    }
    if (cp) cp->QuiesceAndDetachVm(vm);
    if (smmu) smmu->DestroyVm(vm);
    LOG_DEBUG(TAG_GPU, GPU_LIFE, "releaseVm pid=%d vm=%u live_vms=%u\n",
              pid_, vm, smmu ? smmu->LiveProcVmCount() : 0u);
}

void AGXDeviceUserClient::dropViews()
{
    UINT32 cursor = 0;
    UINT32 forced = 0;
    UINT32 dumped = 0;
    IOMemoryDescriptor *mds[32];
    for (;;) {
        const UINT32 n = gArena.SnapshotMappedDescriptors(
            this, mds, (UINT32)(sizeof mds / sizeof mds[0]), &cursor);
        if (!n) break;
        for (UINT32 i = 0; i < n; i++) {
            /* 同一份 descriptor 可能被 IMUserClient 建过多层映射（客户端重复 map），
             * 所以一直拆到 removeMappingForDescriptor 返回 nullptr 为止。 */
            while (IOMemoryMap *m = removeMappingForDescriptor(mds[i])) {
                m->release();
                ++forced;
            }
            mds[i]->release();   /* SnapshotMappedDescriptors 锁内 retain 的那一份 */
            ++dumped;
        }
    }
    if (forced) {
        LOG_DEBUG(TAG_GPU, GPU_BO,
                  "dropViews pid=%d: removed %u user mapping(s) over %u BO descriptor(s)\n",
                  pid_, forced, dumped);
    }
}

IOReturn AGXDeviceUserClient::clientDied()
{
    /* 顺序是硬约束（GAP-22 Phase 2 的销毁链）：
     *   ① GPU 停用（waitPendingWork）— 等本连接最后一个 fence retire；
     *   ② 拆用户映射（dropViews）— Corpse 的 taskDied 可能不拆 PTE；
     *   ③ 释放 BO（ReleaseAllFor）— 用 **TLBIASID** 解映本客户端全部 BO；
     *   ④ 拆地址空间（releaseVm）— 先切离 CB0 再销毁页表；
     *   ⑤ 还插件槽（noteClose 内）。
     * 只有这一步对：BO 必须在页表还在的时候解映射；页表必须在 TTBR0 已经切走之后
     * 才能释放；槽位必须最后还（它只是记账，但早还会让槽号被复用而日志错位）。
     * Jetsam 打死进程走的就是这条路，所以这里做完整回收：free() 随后的同名调用
     * 全部幂等（quiesce_/closed_/vmId_ 三个闩）。 */
    const BOOL quiesced = waitPendingWork();
    dropViews();
    /* v116：先把退休环里属于本连接的作业作废（对象马上要销毁，环里不能留它的指针）。
     * 必须在 ReleaseAllFor **之前** —— 之后 arena 里已经没有这些 BO，作废后那几笔的
     * cache 维护也就无从谈起（而且连接已死，没人会读那些字节）。 */
    CancelOwnerRetireJobs(this);
    if (quiesced) {
        gArena.ReleaseAllFor(this, pid_);
    } else {
        LOG_ERROR(TAG_GPU, GPU_LIFE,
                  "clientDied pid=%d: GPU still owns this client's BOs; skipping release (leak beats SMMU fault)\n",
                  pid_);
    }
    releaseVm();
    noteClose("clientDied");
    logExitReason("clientDied");
    return IOUserClient::clientDied();
}

IOReturn AGXDeviceUserClient::clientClose()
{
    static UINT32 closes = 0;
    live_ = false;
    /* 红线 #4：先把在途 GPU 访问等干净，再决定要不要回收 BO。等不到就**不回收**：
     * 泄漏几页换来的是不会在 GPU 仍读该页时拆 PTE（SMMU TF 往往直接 CP hang）。 */
    const BOOL quiesced = waitPendingWork();
    /* 用户映射必须在释放 BO **之前**拆掉（见 dropViews 注释）：Corpse 的 taskDied 可能
     * 不拆 PTE，留着它去释放页就是 pmap_assert_free。顺序：wait → dropViews → release。 */
    dropViews();
    /* v116：释放 BO 之前先撤掉本连接的退休作业（否则环里留着一个即将销毁的 owner
     * 指针；虽然退休路径只做指针比较不会 UAF，但地址被新连接复用时会计错账）。 */
    CancelOwnerRetireJobs(this);
    if (quiesced) {
        gArena.ReleaseAllFor(this, pid_);
    } else {
        LOG_ERROR(TAG_GPU, GPU_LIFE,
                  "clientClose pid=%d: GPU still owns this client's BOs; skipping release (leak beats SMMU fault)\n",
                  pid_);
    }
    /* GAP-22 Phase 2：BO 全部解映射之后才拆地址空间（先切离 CB0，再销毁页表）。 */
    releaseVm();
    noteClose("clientClose");   /* 在 terminate() 之前，保证这条一定落地 */
    logExitReason("clientClose");
    task_ = nullptr;
    if (const UINT32 queues = QueueReleaseAllOf(this)) {
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "clientClose released %u queue id(s)\n", queues);
    }
    terminate();
    /* 计数器在宏外自增：LOG_DEBUG 在 Release 下会被编译掉，不能依赖宏内副作用。 */
    const UINT32 closeNo = ++closes;
    (void)closeNo;
    LOG_DEBUG(TAG_GPU, GPU_LIFE, "clientClose #%u (this object opened %u time(s))\n", closeNo, opens_);
    return kIOReturnSuccess;
}

void AGXDeviceUserClient::free()
{
    live_ = false;
    const BOOL quiesced = waitPendingWork();
    /* 同 clientClose：先拆用户映射，再撤退休作业，最后清租约/释放 BO。 */
    dropViews();
    CancelOwnerRetireJobs(this);
    if (quiesced) {
        gArena.ReleaseAllFor(this, pid_);   /* GAP-07 兜底回收；G2：按连接实例，不用 pid 门控 */
    } else {
        LOG_ERROR(TAG_GPU, GPU_LIFE,
                  "free pid=%d: GPU still owns this client's BOs; skipping release (leak beats SMMU fault)\n",
                  pid_);
    }
    /* GAP-22 Phase 2：销毁链最后两步（幂等：clientClose 通常已经做过）。
     * 覆盖**不经 clientClose** 的销毁路径（attach/start 失败后的 release 等）。 */
    releaseVm();
    noteClose("free");
    task_ = nullptr;
    (void)QueueReleaseAllOf(this);      /* C2：同上，队列 id 也要还 */
    IOUserClient::free();
}

/* 官方服务端同样严格：长度必须**等于**记录大小，不接受「够大就行」。
 * 之前我们只比 `<`，所以 2064 B 与 3104 B 的错配能静默跑过去。
 *
 * **不拷贝到栈上**：Submit 是 3104 B、SubmitManifest 是 4080 B，直接放内核栈会
 * 把 16 KiB 的内核栈顶穿（真机已复现 "Invalid kernel stack pointer (probable overflow)"
 * 的 panic）。这里只做长度校验后拿指针，记录本身就是调用方提供的连续缓冲。 */
#define DAGU_ABI_IN(size, type, var)                                            \
    const type *var = nullptr;                                                  \
    do {                                                                        \
        if (!args->structureInput || args->structureInputSize != sizeof(type))   \
            return kIOReturnBadArgument;                                        \
        var = static_cast<const type *>(args->structureInput);                   \
    } while (0)
#define DAGU_ABI_OUT(size, type, var)                                           \
    type var{};                                                                 \
    do {                                                                        \
        if (!args->structureOutput || args->structureOutputSize != sizeof(type)) \
            return kIOReturnBadArgument;                                        \
    } while (0)

/* 队列：官方语义是每客户端可开多个队列；我们只有一条 ring，所以只记账（8 槽），
 * 所有队列都落到同一个 SubmitIbs。客户端分辨不出差别，也不会因此少一次提交。
 *
 * C2：这张表是**进程全局**的，多个连接（甚至同一进程的探测连接与长连接）会并发
 * CreateQueue/CloseQueue/Submit。无锁的 `if (gQueues[i]) continue; gQueues[i] = ...`
 * 会让两个线程拿到同一个 id（后写覆盖），`++gNextQueue` 同样会重号。用一把
 * IOLock 把“扫空槽 + 分配 id”与“按 id 摘除 + 校验”变成原子操作。
 * 锁只包住这几行纯数组操作，任何日志 / 提交都在锁外。 */
UINT64 gQueues[kTotalQueues]{};
const void *gQueueOwner[kTotalQueues]{};
UINT32 gNextQueue = 1;
IOLock *gQueueLock = nullptr;

static IOLock *QueueLock()
{
    if (IOLock *made = __atomic_load_n(&gQueueLock, __ATOMIC_ACQUIRE)) return made;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;          /* 分配失败：退化为无锁（与旧行为一致），不崩 */
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gQueueLock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

/* 队列 id 是否由该连接签发过（Submit 校验 in->queue）。 */
static BOOL QueueKnown(UINT64 queue, const void *owner)
{
    if (!queue) return true;             /* 0 = “不指定队列”，合法 */
    BOOL known = false;
    IOLock *const lock = QueueLock();
    if (lock) IOLockLock(lock);
    for (UINT32 i = 0; i < kTotalQueues; i++) {
        if (gQueues[i] == queue && gQueueOwner[i] == owner) {
            known = true;
            break;
        }
    }
    if (lock) IOLockUnlock(lock);
    return known;
}

/* 分配一个队列 id：0 = 槽满。`owner` 记下来，连接关闭时按它回收。 */
static UINT64 QueueAllocate(const void *owner)
{
    UINT64 id = 0;
    IOLock *const lock = QueueLock();
    if (lock) IOLockLock(lock);
    for (UINT32 i = 0; i < kTotalQueues; i++) {
        if (gQueues[i]) continue;
        gQueues[i] = gNextQueue++;
        gQueueOwner[i] = owner;
        id = gQueues[i];
        break;
    }
    if (lock) IOLockUnlock(lock);
    return id;
}

/* 关闭连接时把该连接创建的全部队列 id 还回全局表。返回释放个数。 */
static UINT32 QueueReleaseAllOf(const void *owner)
{
    if (!owner) return 0;
    UINT32 released = 0;
    IOLock *const lock = QueueLock();
    if (lock) IOLockLock(lock);
    for (UINT32 i = 0; i < kTotalQueues; i++) {
        if (!gQueues[i] || gQueueOwner[i] != owner) continue;
        gQueues[i] = 0;
        gQueueOwner[i] = nullptr;
        ++released;
    }
    if (lock) IOLockUnlock(lock);
    return released;
}

/* 释放一个队列 id；返回 true = 确实属于该连接且已摘除。 */
static BOOL QueueRelease(UINT64 queue, const void *owner)
{
    if (!queue) return false;
    BOOL found = false;
    IOLock *const lock = QueueLock();
    if (lock) IOLockLock(lock);
    for (UINT32 i = 0; i < kTotalQueues; i++) {
        if (gQueues[i] != queue || gQueueOwner[i] != owner) continue;
        gQueues[i] = 0;
        gQueueOwner[i] = nullptr;
        found = true;
        break;
    }
    if (lock) IOLockUnlock(lock);
    return found;
}

GpuCp *ServiceCp()
{
    return gDevice ? gDevice->Cp() : nullptr;
}

/* 薄包装：只负责"每个方法都留下返回码"。
 * 只在失败时打错误码会漏掉"成功但走错分支"的情况，而对接第三方时返回码本身就是判据。 */

IOReturn AGXDeviceUserClient::run(UINT32 method, IOExternalMethodArguments *args, UINT32 depth)
{
    if (!args) return kIOReturnBadArgument;
    const IOReturn r = runInner(method, args, depth);
    if (r == kIOReturnBusy) {
        static UINT32 sRunBusyLogs = 0;
        const UINT32 n = __sync_add_and_fetch(&sRunBusyLogs, 1u);
        if (n <= 3u || (n % 1024u) == 0u) {
            LOG_VERBOSE(TAG_GPU, GPU_RUN, "exit  %s depth=%u pid=%d -> 0x%x %s (busy#%u)\n",
                MethodName(method), depth, pid_, (UINT32)r, ReturnName(r), n);
        }
    } else if (r != kIOReturnSuccess) {
        /* 失败一律打印（返回码是判据）；成功路径只在 LOG_VERBOSE 下可见。
         * 唯一的例外：纯非阻塞 fence 轮询（WaitFence + timeout_ns == 0）返回 Timeout
         * 是 vkWaitForFences(0) 的正常语义——每帧都会发生，降到 DEBUG；真正的阻塞
         * 超时（timeout_ns > 0）与任何其他错误码仍然按 WARN 完整打印。 */
        if (IsPureWaitFencePoll(method, args->structureInput,
                                (UINTN)args->structureInputSize, (UINT32)r)) {
            LOG_DEBUG(TAG_GPU, GPU_RUN, "exit  %s depth=%u pid=%d -> 0x%x %s (poll)\n",
                MethodName(method), depth, pid_, (UINT32)r, ReturnName(r));
        } else {
            LOG_WARN(TAG_GPU, GPU_RUN, "exit  %s depth=%u pid=%d -> 0x%x %s\n",
                MethodName(method), depth, pid_, (UINT32)r, ReturnName(r));
        }
    }
    return r;
}

void AGXDeviceUserClient::recordMethod(UINT32 method)
{
    ++calls_;
    if (method < 32) methods_ |= (1u << method);
    /* 热路径：不再拿全局 QueueLock，也不再从 gOpenTable 线性扫 pid。
     * gOpenTable 条目永不释放/复用（见 AGXDeviceUserClient.h 的 openRec_ 注释），
     * 所以 initWithTask 缓存的指针一直有效；同一 pid 的多条连接并发写同一条目时
     * 用原子 add/or 保持计数与位图不丢更新。 */
    OpenRecord *const rec = __atomic_load_n(&openRec_, __ATOMIC_ACQUIRE);
    if (!rec) return;
    __atomic_add_fetch(&rec->calls, 1u, __ATOMIC_RELAXED);
    if (method < 32) __atomic_fetch_or(&rec->methods, 1u << method, __ATOMIC_RELAXED);
}

void AGXDeviceUserClient::noteClose(const CHAR8 *how)
{
    if (closed_ || pid_ <= 0) return;
    closed_ = true;
    const UINT32 releasedSlot = pluginSlot_;
    (void)releasedSlot;   /* 仅用于 CLOSE 日志，DEBUG 被编译掉时避免 unused */
    if (pluginSlot_ != kNoPluginSlot) {
        PluginSlotRelease(pluginSlot_);
        pluginSlot_ = kNoPluginSlot;
    }
    UINT64 nsec = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - openedAt_, &nsec);
    CHAR8 set[192];
    if (type_ == abi::kPluginOpenType) {
        LOG_DEBUG(TAG_GPU, GPU_LIFE,
            "CLOSE how=%s pid=%d type=0x%x slot=%u this-pid-open#%u life=%llu.%03llums calls=%u methods=[%s]\n",
            how, pid_, type_, releasedSlot, openIndex_,
            (unsigned long long)(nsec / 1000000ull),
            (unsigned long long)((nsec / 1000ull) % 1000ull),
            calls_, BuildMethodSet(methods_, set, (UINT32)sizeof set));
    } else {
        LOG_VERBOSE(TAG_GPU, GPU_LIFE,
            "CLOSE how=%s pid=%d type=0x%x this-pid-open#%u life=%llu.%03llums calls=%u methods=[%s]\n",
            how, pid_, type_, openIndex_,
            (unsigned long long)(nsec / 1000000ull),
            (unsigned long long)((nsec / 1000ull) % 1000ull),
            calls_, BuildMethodSet(methods_, set, (UINT32)sizeof set));
    }
    UINT32 opens = 0, closes = 0;
    /* 冷路径也用 init 缓存的条目，避免再扫表；opens/closes/calls 与热路径的原子更新
     * 同一套语义（opens 在 initWithTask 里原子递增、closes 这里原子递增）。 */
    OpenRecord *const rec = __atomic_load_n(&openRec_, __ATOMIC_ACQUIRE);
    if (rec) {
        closes = __atomic_add_fetch(&rec->closes, 1u, __ATOMIC_RELAXED);
        opens = __atomic_load_n(&rec->opens, __ATOMIC_RELAXED);
    }
    if (rec && type_ == abi::kPluginOpenType) {
        LOG_DEBUG(TAG_GPU, GPU_LIFE, "pid=%d totals: opens=%u closes=%u calls(last open)=%u\n",
            pid_, opens, closes, calls_);
    }
}

/* Submit 与 SubmitManifest 共用的核心：校验 IB 范围 → 刷 cache → 喂给 CP → 登记退休作业。
 * 参数校验（buffer_count / queue / reserved）也在这里，调用者只需提供记录。
 *
 * v116：`accesses`/`access_count`/`manifest_complete` 是**方法 19 解析出来的访问清单**
 * （普通 Submit 传 nullptr/0，于是走 v115b 的全量路径）。清单带进来的两个能力：
 *   ① 提交前只刷"这一笔真的写过"的子区间（`PublishImportedScoped`）；
 *   ② 把"这一笔写了哪些 BO 的哪些页"登记进退休环，等 GPU 真的退休了只刷那一部分
 *      （`RecordSubmittedJob` → RetireCompletedJobs）。 */
IOReturn AGXDeviceUserClient::SubmitCore(IOExternalMethodArguments *args, const abi::Submit *in,
                                         abi::SubmitReply *out, const ScopedAccess *accesses,
                                         UINT32 access_count, BOOL manifest_complete,
                                         BOOL has_cpu_tags)
{
    (void)args;
        if (!in->buffer_count || in->buffer_count > abi::kMaxBuffers || in->reserved)
            return kIOReturnBadArgument;
        /* C2：队列表是全局的，校验与分配必须共用同一把锁（见 QueueKnown 的说明）。 */
        if (!QueueKnown(in->queue, this)) return kIOReturnBadArgument;
        GpuCp *c = ServiceCp();
        if (!c) return kIOReturnNotReady;
        if (in->wait_fence) {
            /* fence 句柄在我们实现里是 u32 序号；客户端给的是 u64。
             * 直接把 0x1_0000_0000 截断成 0 会命中 "0 号 fence 已完成" 的伪成功
             * （审计报告 §2.4 指出），所以高位非零一律拒绝，而不是截断。 */
            if (in->wait_fence > 0xffffffffull) return kIOReturnBadArgument;
            if (c->WaitFenceTimeout((UINT32)in->wait_fence, in->wait_timeout_ns) != Result::Ok)
                return kIOReturnBusy;   /* 见下方 SubmitCore 的错误码说明 */
        }
        /* P0 `LookupMany`：**一次** arena 加锁校验全部 N 个 IB —— 句柄归属、地址空间
         * （GAP-22 Phase 2）、以及"IB 区间必须落在该 BO 内"三条判据都在同一把锁里。
         * 旧路径每块 IB 3 次加锁（Lookup + VmOf + 失败日志里再 VmOf），128 块就是
         * 384 次互斥进出，且在 CP 提交热路径上与 Alloc/Free 抢同一把锁。
         *
         * 栈预算（XNU arm64 内核栈 16 KiB，红线）：
         *   v114: handles[128]×8 + vas[128]×8 + bo_bytes[128]×8 + bo_vms[128]×4
         *         + lens[128]×4 = **4096 B**
         *   v115: 区间校验挪进 LookupMany 之后只剩 vas[128]×8 + lens[128]×4
         *         = **1536 B**（省 2560 B）
         * SubmitIbs 自己还有一条 527 词的 PM4 包缓冲（2108 B），所以这一层瘦身把
         * Submit 路径的栈峰值从 ~6.1 KiB 压到 ~3.6 KiB。
         *
         * 客户端发的是 **BO 基址 + 块内偏移**（Turnip：`iova = bo->iova + offset`，
         * tu_knl_darwin.cc:1612-1617），不是 BO 基址本身 —— 早期用 `mapped != iova`
         * 严格相等，会把所有 suballoc BO 里的命令流判成 BadArgument。区间包含 +
         * 块长校验现在由 A650BoArena::LookupMany 在锁内完成（语义逐字同构）。 */
        UINT64 vas[abi::kMaxBuffers]{};
        UINT32 lens[abi::kMaxBuffers]{};
        /* 编译期栈预算锁：这两个数组加起来必须停在 1.5 KiB（见上面的账）。谁再往
         * 这里塞第三个 128 元数组，提交路径就会重新逼近 16 KiB 内核栈的一半。 */
        static_assert(sizeof(vas) + sizeof(lens) <= 1536u,
                      "SubmitCore stack budget: vas/lens must stay at 1.5 KiB total");
        if (gArena.LookupMany(in->buffers, in->buffer_count, this, vmId_, vas, lens) !=
            Result::Ok) {
            return kIOReturnBadArgument;
        }
        /* 红线 #3（Cache）：**提交之前**先把本连接可写非一致导入 BO 的 CPU 脏行
         * clean+invalidate 掉。旧的“提交后”时机在同步模式下碰巧能用（反正已经等完），
         * 但异步提交一开，GPU 可能在包入环后立刻取指/写内存，此时 CPU 的脏 cache
         * 行还没刷出 —— GPU 读到旧 IB/旧描述符是必然事件。先清后提才是正确顺序；
         * 完成后的那次 flush 交给 kMethodWaitFence / 退休线程（post-retire，第二条防线）。
         *
         * v116：manifest 完整时走**子区间**版本 —— 只刷这一笔命中（且被 CPU 改过）的
         * 页；纯 READ 的纹理/壁纸、以及 Seed-Skip 命中的表面一个字节都不碰。不完整
         * （或普通 Submit）时 `PublishImportedScoped` 内部自己退回全量，语义等价 v115b。 */
        gArena.PublishImportedScoped(this, accesses, access_count, manifest_complete, has_cpu_tags);
        /* C2/M6：传 seq=0 让 A650Cp::SubmitIbs 在 RingLock 内原子递增 gFenceSeq，
         * 保证“分配 seq 顺序”与“入环顺序”严格一致，并发多连接提交时 memptrs.fence
         * 永不倒退、且不会早醒；返回值 done 即实际签发的单调序号。 */
        UINT32 done = 0;
        /* GAP-22 Phase 2：把提交投进本连接自己的地址空间（A650Cp 在 dispatch_lock 下
         * 切 CB0.TTBR0；同一连接连发走快路径，零 MMIO）。 */
        const Result r = c->SubmitIbsVm(vmId_, vas, lens, in->buffer_count, 0u, &done);
        /* 错误码语义（`submit-audit` 报告 §2.3，带行号；fl53 事故修正）：
         * Turnip 只在 **kIOReturnBusy** 上重试；其它任何错误都会走
         * vk_device_set_lost("submit failed")（tu_knl_darwin.cc:2227-2228）。
         *   Argument        → BadArgument（参数错，重试也没用）
         *   Busy            → Busy（瞬态，允许重试；日志限频防止写爆 msgbuf）
         *   Timeout / Fault / 其它 → kIOReturnError（2s CP hang 不是瞬态忙，
         *                     返回 Busy 会让 Turnip 1150x/s 狂重试并刷爆 msgbuf）
         */
        if (r != Result::Ok) {
            if (r == Result::Argument) {
                LOG_ERROR(TAG_GPU, GPU_CLIENT, "Submit failed: %s -> BadArgument\n", ResultName(r));
                return kIOReturnBadArgument;
            }
            if (r == Result::Busy) {
                static UINT32 sSubmitBusyLogs = 0;
                const UINT32 n = __sync_add_and_fetch(&sSubmitBusyLogs, 1u);
                if (n <= 3u || (n % 1024u) == 0u) {
                    LOG_ERROR(TAG_GPU, GPU_CLIENT, "Submit failed: Busy -> Busy(retryable) (count=%u)\n", n);
                }
                return kIOReturnBusy;
            }
            LOG_ERROR(TAG_GPU, GPU_CLIENT, "Submit failed: %s -> Error\n", ResultName(r));
            return kIOReturnError;
        }
        /* 完成后的 cache 维护**不在这里**做：异步提交时此刻 GPU 还没写完，做了也是白做；
         * 它发生在 kMethodWaitFence 真正等到 fence 之后 / 退休线程被中断唤醒时
         * （post-retire，第二条防线）。
         *
         * v116：把"这一笔写了哪些 BO 的哪些页"登记进退休环。非 manifest 提交（或写条目
         * 超过环槽上限）记成 full_acquire，退休时退回全量 —— 正确性优先。 */
        RecordSubmittedJob(done, this, manifest_complete, accesses, access_count);
        __atomic_store_n(&lastFence_, done, __ATOMIC_RELEASE);
        const UINT32 sc = ++submits_;
        if (sc == 1 || sc == 2 || sc == 4 || sc == 8 || sc == 16 || sc == 32 || (sc % 64u) == 0u) {
            LOG_DEBUG(TAG_GPU, GPU_CLIENT, "Submit pid=%d slot=%u count=%u ibs=%u fence=%u\n",
                pid_, pluginSlot_, sc, in->buffer_count, done);
        }
        out->fence = done;
        return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::runInner(UINT32 method, IOExternalMethodArguments *args, UINT32 depth)
{
    /* 每次分派都留一行：真机 panic 时，日志里最后一条就是崩在哪个方法。
     * （只打方法号与长度，不打内容，够定位且不淹没日志。） */
    recordMethod(method);
    LOG_VERBOSE(TAG_GPU, GPU_RUN, "enter %s depth=%u pid=%d in=%u out=%u call#%u\n", MethodName(method),
        depth, pid_, (UINT32)args->structureInputSize, (UINT32)args->structureOutputSize, calls_);

    /* ---- 隧道协议（官方 AdrenoMetal 客户端与 Turnip 后端都用它）----
     * 每次方法调用的 structureInput 前 8 字节是 {kTunnelMagic, 方法号}，真正的方法记录
     * 跟在后面；probe 阶段发送 {kTunnelMagic, kProbe} 且**要求返回 0**，返回 0 的 selector
     * 就被客户端当作隧道 selector 长期使用。
     * 没有这段，客户端会把任何一个"无条件成功"的方法（我们原来是 SetPriority）当成隧道，
     * 于是所有真实调用都塞进那个方法里 —— 真机上表现成"每个方法都 kIOReturnBadArgument"。
     *
     * 依据：UniXNU/drivers/AdrenoMetal/NativeAdrenoUserTest.h:75-84（header）、:95-108（probe）。 */
    constexpr UINT32 kProbe       = 0xffffffffu;
    if (!depth && args->structureInput && args->structureInputSize >= 8) {
        const UINT32 *header = static_cast<const UINT32 *>(args->structureInput);
        if (header[0] == kTunnelMagic) {
            const UINT32 inner = header[1];
            if (inner == kProbe) return kIOReturnSuccess;   /* 隧道探测：必须返回成功 */
            IOExternalMethodArguments shifted = *args;
            shifted.structureInput = static_cast<const UINT8 *>(args->structureInput) + 8;
            shifted.structureInputSize = args->structureInputSize - 8;
            return run(inner, &shifted, depth + 1);
        }
    }

    /* id: 0x02<<16 | 方法号；arg: 输入长度。硬复位后状态块直接告诉我们是哪个方法。 */
    if (StepLogEnabled() && boot_log_step) {
        (void)boot_log_step((0x02u << 16) | (method & 0xffffu),
                            (uint64_t)(args->structureInput ? args->structureInputSize : 0));
    }
    switch (method) {
    case abi::kMethodQuery: {
        DAGU_ABI_OUT(0, abi::Params, out);
        out = gInfo.params;
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_DEBUG(TAG_GPU, GPU_CLIENT, "Query -> abi=%u in=%u out=%u flags=0x%x max_bo=0x%llx\n",
            out.abi_version, out.input_bits, out.output_bits, out.flags,
            (unsigned long long)out.max_bo_bytes);
        return kIOReturnSuccess;
    }
    case abi::kMethodGetDeviceInfo: {
        DAGU_ABI_OUT(0, abi::DeviceInfo, out);
        out = gInfo.info;
        if (vaSize_) {
            out.va_start = vaStart_;
            out.va_size = vaSize_;
        }
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_DEBUG(TAG_GPU, GPU_CLIENT,
            "DeviceInfo(pid=%d slot=%u) -> chip=0x%x gmem=%u va=0x%llx+0x%llx ubwc=%u flags=0x%x\n",
            pid_, pluginSlot_, out.chip_id, out.gmem_bytes, (unsigned long long)out.va_start,
            (unsigned long long)out.va_size, out.ubwc_version, out.flags);
        return kIOReturnSuccess;
    }
    case abi::kMethodBoAlloc: {
        ClientSpan spTrace(0x01u);   /* 0x01 BoAlloc：arg0 = 返回的 handle */
        DAGU_ABI_IN(0, abi::BoAlloc, in);
        DAGU_ABI_OUT(0, abi::BoAllocReply, out);
        /* 参数契约与官方 NativeAdrenoUserClient.cpp:250-252 一致：bytes 非 0 且 4 KiB 对齐、
         * contiguous 只取 0/1、align_log2 ∈ [12,24]。
         * 此前这里只查了两项，剩下的交给 A650BoArena 的 0x4000 粒度静默圆整（0x5000 → 0x8000），
         * 把一个参数错误变成了运行期的 iova 重叠（fl34 的 overlap=0x3000）。失败必须可见。 */
        if (!in->bytes || (in->bytes & 0xfffull) || in->contiguous > 1 ||
            in->align_log2 < A650BoArena::kMinAlignLog2 || in->align_log2 > A650BoArena::kMaxAlignLog2) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoAlloc refused (args): req_bytes=0x%llx align_log2=%u contiguous=%u\n",
                (unsigned long long)in->bytes, in->align_log2, in->contiguous);
            return kIOReturnBadArgument;
        }
        UINT64 handle = 0;
        /* v110：用户 BO 的**背衬缓存属性**由客户端宣告的能力反向决定 —— 没宣告
         * OwnedCoherent（backboardd / SpringBoard 的窗口分配器就是这一档）⇒
         * write-combined 背衬 + write-combined 用户映射；宣告了 ⇒ 普通回写页 +
         * 客户端自己选的 Copyback 映射（上游 NativeAdrenoMemory.cpp:220-253 同款判据）。 */
        const BOOL write_combined = (gInfo.params.flags & abi::kParamsOwnedCoherent) == 0;
        /* F2：归属在分配时就写进 arena（不留“先无主、后 SetOwner”的空窗）。 */
        const Result r = gArena.Alloc((BYTES)in->bytes, in->align_log2, in->contiguous != 0, &handle,
                                      this, pid_, write_combined);
        if (r != Result::Ok) {
            /* 分配失败也是参数/资源错误，不打印的话现场只能看到一个 NoMemory。 */
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoAlloc failed (%s): req_bytes=0x%llx align_log2=%u contiguous=%u live=%u\n",
                ResultName(r), (unsigned long long)in->bytes, in->align_log2,
                in->contiguous, gArena.Live());
            return kIOReturnNoMemory;
        }
        /* 归属已在 Alloc 里落定（Alloc(..., this, pid_, ...) 把 owner_client/owner_pid
         * 一起写进条目），这里不再补一次 SetOwner：它现在要拿 arena 锁，而在
         * Alloc 刚放锁之后又抢一次纯属多余（旧代码是"Alloc 没记归属"时代的补丁）。 */
        out.handle = handle;
        spTrace.Arg(handle);
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        return kIOReturnSuccess;
    }
    case abi::kMethodBoMap: {
        ClientSpan spTrace(0x03u);   /* 0x03 BoMap：arg0 = iova */
        /* 这里的两个长度校验以前用宏（静默返回），结果只能看到一个 BadArgument：
         * 到底是"输入长度不对"还是"输出缓冲没给"，现场分不出来。显式检查 + 日志。 */
        if (!args->structureInput || args->structureInputSize != sizeof(abi::BoMap)) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoMap refused (input): ptr=%p size=%u want=%u\n",
                args->structureInput, (UINT32)args->structureInputSize,
                (UINT32)sizeof(abi::BoMap));
            return kIOReturnBadArgument;
        }
        const abi::BoMap *in = static_cast<const abi::BoMap *>(args->structureInput);
        if (!args->structureOutput || args->structureOutputSize != sizeof(abi::BoMapReply)) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoMap refused (output): ptr=%p size=%u want=%u handle=0x%llx iova=0x%llx\n",
                args->structureOutput, (UINT32)args->structureOutputSize,
                (UINT32)sizeof(abi::BoMapReply), (unsigned long long)in->handle,
                (unsigned long long)in->iova);
            return kIOReturnBadArgument;
        }
        abi::BoMapReply out{};
        if (in->reserved) {
            /* 客户端在 reserved 里放了非零值就等于"这版 ABI 它不同意"；静默返回会让
             * 现场只剩一个 BadArgument，必须把四个属性 + reserved 打出来。 */
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoMap refused (reserved=0x%x): handle=0x%llx iova=0x%llx perms=%u wb=%u "
                "share=%u\n", in->reserved, (unsigned long long)in->handle,
                (unsigned long long)in->iova, in->permissions, in->writeback,
                in->shareability);
            return kIOReturnBadArgument;
        }
        /* F2：Map/Unmap 都带 `this`，跨连接 map 别人 BO 被拒。
         *
         * GAP-10（与 UniXNU/drivers/Adreno740/NativeAdrenoUserClient.cpp:342-344 一致）：
         * Turnip 在 tu_knl_darwin.cc:1266 永远传 writeback=0, shareability=2；但只要我们
         * 在 Query 宣告了 kParamsOwnedCoherent，Turnip 在 tu_knl_darwin.cc:1325 就会以
         * kIOMapCopybackCache（CPU 写回可缓存）映射 BO。若此处原样透传 0/2，SMMU 叶子是
         * 0xE43（Non-Cacheable），CPU 写进 D-cache 的 IB/描述符对 GPU 不可见（fl43 实测：
         * ib[0]=0x70c36000 rem=433, cp_int=0x1）。
         * 先保留原始参数的合法性检查，再在 OwnedCoherent 下把自有 BO 提升为 wb=1, share=3
         * （leaf=0xF47，WB-RWA Inner-Shareable）。 */
        if (!(in->permissions & 1u) || (in->permissions & ~3u) ||
            in->writeback > 1u || (in->shareability != 2u && in->shareability != 3u)) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoMap refused (attrs): handle=0x%llx perms=%u wb=%u share=%u\n",
                (unsigned long long)in->handle, in->permissions, in->writeback,
                in->shareability);
            return kIOReturnBadArgument;
        }
        const bool imported = gArena.IsImported(in->handle, this);
        const bool read_only = imported && gArena.IsReadOnly(in->handle, this);
        /* 只读导入 BO（如映射文件/只读常量）：剥离写权限位（SM8250 NativeAdrenoUserClient.cpp:272,
         * Adreno740 NativeAdrenoUserClient.cpp:335）。 */
        const UINT32 eff_perms = read_only ? (in->permissions & ~2u) : in->permissions;
        const bool owned_coherent = (gInfo.params.flags & abi::kParamsOwnedCoherent) != 0;
        /* 缓存/一致性策略（严格对齐 SM8250 NativeAdrenoUserClient.cpp:273-281 与
         * Adreno740 NativeAdrenoUserClient.cpp:336-344）：
         * - 自有 BO（!imported）：宣告 OwnedCoherent 时提升为 WB Inner-Shareable（wb=1, share=3）；
         * - 导入 BO（imported）：仅当 GPU 只读（!(eff_perms & 2u)）时映射为 WB Inner-Shareable；
         *   可写导入 BO（eff_perms & 2u）必须保留调用方请求的非一致属性（wb/share 原样透传），
         *   因为 sysmem pass 若通过 WB Inner-Shareable 映射写入，会在 end-of-pass cache clean
         *   卡死 GPU（BR/BV 空闲停在 clean 事件），而非一致映射不会。 */
        const bool coherent = (imported && owned_coherent && !(eff_perms & 2u)) ||
                              (!imported && owned_coherent);
        const UINT32 eff_wb    = coherent ? 1u : in->writeback;
        const UINT32 eff_share = coherent ? 3u : in->shareability;
        const UINT64 win_start = vaSize_ ? vaStart_ : A650BoArena::kBoWindowIova;
        const BYTES  win_bytes = vaSize_ ? (BYTES)vaSize_ : A650BoArena::kBoWindowBytes;
        /* eff_perms / eff_wb 原样传入 Map：当 imported && !read_only && (eff_perms & 2u) &&
         * eff_wb == 0 时，A650BoArena::Map 会标记 needs_cache_maint 并在映射前清刷 CPU D-cache。 */
        const Result r = gArena.Map(in->handle, in->iova, eff_perms, eff_wb, eff_share, this,
                                    win_start, win_bytes, vmId_);
        if (r == Result::Busy) return kIOReturnBusy;
        if (r != Result::Ok) return kIOReturnBadArgument;
        /* ---- 插件窗口用量峰值（v110）----
         * 客户端自选 iova，所以我们只能在 Map 成功后才知道它用到哪：peak =
         * (iova + bytes) - vaStart_。交给 A650ServiceState 的 PluginSlotNoteVaPeak()
         * 落进每个槽位的窗口用量表（BoardLog 里能看出"是谁把窗口吃满的"）。
         * iova 与 bytes 都已由 Map 的窗口减法校验过，这里不会回绕。 */
        if (vaSize_ && vaStart_ && in->iova >= vaStart_) {
            BYTES mapped_bytes = 0;
            if (gArena.Lookup(in->handle, nullptr, &mapped_bytes, this) == Result::Ok) {
                const UINT64 peak = (in->iova + (UINT64)mapped_bytes) - vaStart_;
                if (peak > vaPeak_) {
                    vaPeak_ = peak;
                    if (pluginSlot_ != kNoPluginSlot) PluginSlotNoteVaPeak(pluginSlot_, vaPeak_);
                }
            }
        }
        out.iova = in->iova;
        spTrace.Arg(in->iova);
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        return kIOReturnSuccess;
    }
    case abi::kMethodBoFree: {
        ClientSpan spTrace(0x04u);   /* 0x04 BoFree：arg0 = 释放结果码 */
        DAGU_ABI_IN(0, abi::BoFree, in);
        /* v120（Wave 3-T1）：**零阻塞** BoFree。
         * 旧实现每次 BoFree 都 WaitFenceTimeout(lastFence_, 100 ms)，真机 trace 里
         * BoFree 257–395 ms 的尖峰与 100 ms 超时一一对应；它阻塞 Turnip 的
         * retire->lock，连带拖慢同一把锁下的 BoAlloc。
         * 现在只用 FenceProgress 读一次进度，若 GPU 尚未退休到本 BO 所需 fence，
         * 由 CheckOrLatchFree 锁存 per-BO free_fence 并立刻返回 kIOReturnBusy；
         * Turnip 的 darwin_release_native 明确把 Busy 处理为 VK_NOT_READY，保留
         * BO 记录与 IOVA 到下一轮 sweep 重试。绝不在这里等待、绝不拆表。 */
        /* v121：Busy 只表示"这一轮围栏未退休"，BO 仍是活对象、所有权未交出。
         * Turnip 的 darwin_cache_evict 按 "VK_NOT_READY keeps it" 保留缓存项并继续
         * 复用；随后 BoCpuMap(Lease)/BoMap/Lookup(Many)/DescriptorForToken 等合法
         * 复用会在 arena 锁内 revive（清 free_fence），因此不会把复用误拒成 Busy。 */
        GpuCp *const cp = ServiceCp();
        if (cp && cp->IsPoisoned()) {
            /* 组 4：CP 已中毒（异步停滞熔断 / 环判据故障 / WPTR fenced 打不出去）
             * ⇒ fence 永远不会 retire。继续回 Busy 只会让 Turnip 无限重试、BO 与
             * wired 页一起泄漏（越跑越瘦、最后 OOM）；直接回错误让调用方走
             * vk_device_set_lost → 重建设备。 */
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "BoFree refused: CP poisoned, fence %u will never retire\n",
                      lastFence_);
            return kIOReturnError;
        }
        UINT32 issued = 0, retired = 0;
        BOOL known = false;
        if (cp) {
            /* 同时取环上最新 issued 与 retired：防止 SubmitIbsVm 已发出新 fence 但
             * lastFence_ 尚未回写时，并发 BoFree 误用旧 lastFence_ 提前拆表。 */
            known = cp->FenceProgress(&issued, &retired);
        }
        const UINT32 curLast = __atomic_load_n(&lastFence_, __ATOMIC_ACQUIRE);
        const UINT32 safeFence = (known && issued > curLast) ? issued : curLast;
        UINT32 needFence = 0;
        const Result guard = gArena.CheckOrLatchFree(in->handle, this, safeFence, known,
                                                     retired, &needFence);
        if (guard == Result::Argument) {
            spTrace.Arg((UINT64)(UINT32)guard);
            return kIOReturnBadArgument;
        }
        if (guard == Result::Busy) {
            /* 非阻塞：锁存 free_fence 后立刻返回 Busy，绝不 WaitFenceTimeout。 */
            LOG_DEBUG(TAG_GPU, GPU_BO,
                      "BoFree deferred: handle=0x%llx need=%u retired=%u known=%u\n",
                      (unsigned long long)in->handle, needFence, retired, known ? 1u : 0u);
            spTrace.Arg((UINT64)(UINT32)guard);
            return kIOReturnBusy;
        }
        const Result r = gArena.Free(in->handle, this);
        spTrace.Arg((UINT64)(UINT32)r);
        if (r == Result::Ok) return kIOReturnSuccess;
        if (r == Result::Busy) return kIOReturnBusy;
        return kIOReturnBadArgument;
    }
    case abi::kMethodSubmit: {
        ClientSpan spTrace(0x05u);   /* 0x05 Submit：arg0 = 实际签发的 fence（done） */
        DAGU_ABI_IN(0, abi::Submit, in);
        DAGU_ABI_OUT(0, abi::SubmitReply, out);
        /* 普通 Submit 没有访问清单：传 nullptr/0，SubmitCore 内部退回 v115b 的全量路径。 */
        const IOReturn sr = SubmitCore(args, in, &out, nullptr, 0, FALSE, FALSE);
        if (sr != kIOReturnSuccess) return sr;
        spTrace.Arg(out.fence);
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        return kIOReturnSuccess;
    }
    case abi::kMethodSubmitManifest: {
        /* Manifest 是 Submit 的超集：前 3104 字节必须是精确的 Submit 前缀，后面跟访问清单。
         * 语义上比 Submit 更严格：清单里每一条 (handle, offset_pages, page_count) 都必须落在
         * 我们映射过的 BO 内，否则拒绝——这样 userland 无法让 CP 去读任意内存。
         *
         * v116：这里从"就绪但未启用"变成**真正启用**。清单解析出的 `ScopedAccess[]`
         * 放在本连接的成员缓冲上（`manifestAccess_`，40×32 B = 1280 B）——
         * 不能放内核栈：这条路径已经压着 vas/lens 1.5 KiB，再加 1280 B 就会把 16 KiB
         * 内核栈顶穿（v113 真机复现过 "Invalid kernel stack pointer"）。
         * 4080 B 的 SubmitManifest 记录本身始终只取指针（`DAGU_ABI_IN`），绝不拷贝。 */
        DAGU_ABI_IN(sizeof(abi::SubmitManifest), abi::SubmitManifest, in);
        DAGU_ABI_OUT(0, abi::SubmitReply, out);
        /* 未知标志位一律拒绝（ABI 铁律）：kManifestFlagKnownMask 之外的位我们看不懂，
         * 静默忽略会让客户端以为某个语义生效了。 */
        if (in->manifest_flags & ~(UINT32)abi::kManifestFlagKnownMask) return kIOReturnBadArgument;
        if (in->access_count > abi::kMaxManifestAccesses) return kIOReturnBadArgument;
        const BOOL complete = (in->manifest_flags & abi::kManifestFlagComplete) != 0;
        const BOOL has_tags = (in->manifest_flags & abi::kManifestFlagHasCpuTags) != 0;
        for (UINT32 i = 0; i < in->access_count; i++) {
            UINT64 mapped = 0;
            BYTES bo_bytes = 0;
            if (gArena.Lookup(in->accesses[i].handle, &mapped, &bo_bytes, this) != Result::Ok)
                return kIOReturnBadArgument;
            /* 页粒度：offset_pages 是从 BO 基址起的页偏移。
             * pages_and_flags 的位布局已由 `turnip-abi` 专家报告核实（带行号）：
             *   bit[29:0] = 页数，bit30 = READ，bit31 = WRITE
             *   （NativeAdrenoABI.h:179-181、tu_knl_darwin.cc:1563-1565,1616）。 */
            const UINT64 offset_bytes = (UINT64)in->accesses[i].offset_pages * 4096ull;
            const UINT64 pages = (UINT64)(in->accesses[i].pages_and_flags & 0x3fffffffu);
            if (offset_bytes >= bo_bytes) return kIOReturnBadArgument;
            if (pages && pages * 4096ull > bo_bytes - offset_bytes) return kIOReturnBadArgument;
            /* 解析成 arena 的轻量描述：只留 cache 维护需要的 5 个字段。
             * access 的位映射：bit0 = READ（pages_and_flags 的 bit30）、
             * bit1 = WRITE（bit31）—— 高位右移 30 位后低 2 位正好是我们要的形状。 */
            ScopedAccess &a = manifestAccess_[i];
            a.handle      = in->accesses[i].handle;
            a.offset_pages = in->accesses[i].offset_pages;
            a.page_count  = (UINT32)pages;
            a.access      = (UINT8)((in->accesses[i].pages_and_flags >> 30) & 3u);
            /* 客户端不带 tag（或宣告 has_cpu_tags=0）时一律填 0 = "未跟踪"，
             * Seed-Skip 因此不会命中（保守：该刷就刷）。 */
            a.cpu_tag     = has_tags ? in->accesses[i].cpu_tag : 0;
        }
        const IOReturn sr = SubmitCore(args, &in->base, &out, manifestAccess_, in->access_count,
                                       complete, has_tags);
        if (sr != kIOReturnSuccess) return sr;
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT,
            "SubmitManifest -> fence=%llu accesses=%u flags=0x%x complete=%u tags=%u seq=%llu\n",
            (unsigned long long)out.fence, in->access_count, in->manifest_flags,
            complete ? 1u : 0u, has_tags ? 1u : 0u, (unsigned long long)in->manifest_seq);
        return kIOReturnSuccess;
    }
    case abi::kMethodWaitFence: {
        DAGU_ABI_IN(0, abi::WaitFence, in);
        /* 0x06 WaitFence：**只记有信息量的调用** —— timeout_ns != 0（真阻塞等）、
         * 失败、或实际耗时 > 50 µs。Turnip/显示端在 0-timeout 轮询下每秒能打几千次，
         * 无条件打点会把这一个通道（4096 槽）整个冲爆，反而丢掉别的证据。 */
        TRACE_SPAN_BEGIN(tWf);
        GpuCp *c = ServiceCp();
        if (!c) {
            TRACE_SPAN_END(tWf, TAG_GPU, GPU_CLIENT, 0x06u, 0u);
            return kIOReturnNotReady;
        }
        const Result wr = c->WaitFenceTimeout((UINT32)in->fence, in->timeout_ns);
        if (wr != Result::Ok) {
            /* 出口日志（run / externalMethod）把「timeout_ns == 0 的纯轮询」降到了
             * DEBUG，但 Cp 侧这一个非 Ok 返回码有三种来源，只有 Timeout 属正常现象：
             *   Timeout  → 还没轮到（正常轮询）；timeout_ns > 0 时才是真正的阻塞超时，
             *              其出口日志仍是原级别，这里不重复打；
             *   Fault    → 异步熔断（GPU 挂死；Cp 已打过一次 async stall 详情）；
             *   Argument → Cp 还没 ready（GPU 没起来时不能把 fence 等待当成功）。
             * 后两种是真错误，绝不能被降噪吃掉：在这里按原级别、按既有套路限流打印。 */
            if (wr != Result::Timeout) {
                static UINT32 sWaitFenceFaultLogs = 0;
                static UINT32 sWaitFenceUnreadyLogs = 0;
                UINT32 *const seen = (wr == Result::Fault) ? &sWaitFenceFaultLogs
                                                           : &sWaitFenceUnreadyLogs;
                const UINT32 n = __sync_add_and_fetch(seen, 1u);
                if (n <= 3u || (n % 1024u) == 0u) {
                    if (wr == Result::Fault) {
                        LOG_ERROR(TAG_GPU, GPU_RUN,
                            "WaitFence fault: fence=%u timeout_ns=%llu pid=%d (#%u)\n",
                            (UINT32)in->fence, (unsigned long long)in->timeout_ns, pid_, n);
                    } else {
                        LOG_WARN(TAG_GPU, GPU_RUN,
                            "WaitFence not ready (%s): fence=%u timeout_ns=%llu pid=%d (#%u)\n",
                            ResultName(wr), (UINT32)in->fence,
                            (unsigned long long)in->timeout_ns, pid_, n);
                    }
                }
            }
            TRACE_SPAN_END(tWf, TAG_GPU, GPU_CLIENT, 0x06u, (UINT64)(UINT32)wr);
            return kIOReturnTimeout;
        }
        /* 红线 #3（Cache，第二条防线）：fence 已 retire = GPU 真的写完了，这时必须让
         * CPU/显示端读到 DRAM 里的真实像素而非陈旧 cache 行。异步提交下这是**唯一**
         * 正确的 flush 时机。
         *
         * v116：**不再**无条件 `AcquireImportedWritesFor(this)`（那会对本连接全部导入
         * BO 做一遍全量 dc civac，而一帧里 WaitFence 会被调 3~4 次 ⇒ 同一批像素刷 4 遍，
         * Perfetto 上就是 CacheMaint 占 85%+ CPU 的那 2.63 s）。
         * 改成驱动退休队列：
         *   - 退休线程（中断唤醒）通常已经把这一笔做完 ⇒ 这里一次整数比较 0 µs 返回；
         *   - 还没做完时由当前线程推进（或等正在做的线程），**返回前一定已经可见**；
         *   - 只有 manifest 里的 GPU-WRITE 子区间会被刷，纯读纹理一个字都不碰。 */
        RetireCompletedJobs();
        if (tWf != 0ULL && (in->timeout_ns != 0ULL ||
                            ::DebugTrace::TicksToUs(::DebugTrace::NowTicks() - tWf) > 50u)) {
            TRACE_SPAN_END(tWf, TAG_GPU, GPU_CLIENT, 0x06u, (UINT64)in->timeout_ns);
        }
        return kIOReturnSuccess;
    }
    case abi::kMethodGetTimestamp: {
        DAGU_ABI_OUT(0, abi::Timestamp, out);
        GpuCp *c = ServiceCp();
        if (!c || c->Timestamp(&out.ticks) != Result::Ok) return kIOReturnNotReady;
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "GetTimestamp -> ticks=0x%llx\n",
            (unsigned long long)out.ticks);
        return kIOReturnSuccess;
    }
    case abi::kMethodGetStatus: {
        DAGU_ABI_OUT(0, abi::Status, out);
        GpuCp *c = ServiceCp();
        if (!c) return kIOReturnNotReady;
        c->Status(&out.faults, &out.suspends);
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "GetStatus -> faults=%llu suspends=%llu\n",
            (unsigned long long)out.faults, (unsigned long long)out.suspends);
        return kIOReturnSuccess;
    }
    case abi::kMethodSetMetadata: {
        DAGU_ABI_IN(0, abi::Metadata, in);
        if (in->reserved || in->bytes > abi::kMetadataBytes) return kIOReturnBadArgument;
        /* 客户端把诊断文本走这条路写进来（handle 常是伪 handle）。**先记账再校验**：
         * 官方的做法就是"驱动先记录文本，再验证 handle"，这样插件报错时我们能看到原因
         * （本次就是靠它才可能看到 "PUB no device: …" 的具体错误）。 */
        if (in->bytes) {
            char text[abi::kMetadataBytes + 1];
            const UINT32 n = in->bytes < abi::kMetadataBytes ? in->bytes : abi::kMetadataBytes;
            for (UINT32 i = 0; i < n; i++) text[i] = in->text[i];
            text[n] = 0;
            LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "text: %s\n", text);
        }
        return gArena.SetMetadata(in->handle, in->text, in->bytes, this) == Result::Ok
                   ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    case abi::kMethodGetMetadata: {
        DAGU_ABI_IN(0, abi::Metadata, in);
        DAGU_ABI_OUT(0, abi::Metadata, out);
        if (in->reserved || in->bytes > abi::kMetadataBytes) return kIOReturnBadArgument;
        UINT32 got = 0;
        if (gArena.GetMetadata(in->handle, out.text, in->bytes, &got, this) != Result::Ok)
            return kIOReturnBadArgument;
        out.handle = in->handle;
        out.bytes = got;
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        return kIOReturnSuccess;
    }
    case abi::kMethodCreateQueue: {
        DAGU_ABI_IN(0, abi::Queue, in);
        DAGU_ABI_OUT(0, abi::QueueReply, out);
        if (in->queue) return kIOReturnBadArgument;
        /* C2：“扫空槽 + 分配 id”必须原子（否则两个连接可拿到同一个 id）。 */
        const UINT64 id = QueueAllocate(this);
        if (!id) return kIOReturnNoSpace;
        out.queue = id;
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "CreateQueue -> id=%llu\n", (unsigned long long)out.queue);
        return kIOReturnSuccess;
    }
    case abi::kMethodCloseQueue: {
        DAGU_ABI_IN(0, abi::Queue, in);
        if (!QueueRelease(in->queue, this)) return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }
    case abi::kMethodBoCpuMap: {
        ClientSpan spTrace(0x07u);   /* 0x07 BoCpuMap：arg0 = CPU 映射 token */
        DAGU_ABI_IN(0, abi::BoCpuMap, in);
        DAGU_ABI_OUT(0, abi::BoCpuMapReply, out);
        /* 导入 BO 本身就是调用方地址空间的页，禁止再走 BoCpuMap
         * （参考 SM8250 NativeAdrenoUserClient.cpp:593-594，Adreno740 :809-810）。 */
        if (gArena.IsImported(in->handle, this)) return kIOReturnUnsupported;
        UINT32 token = 0;
        BYTES bytes = 0;
        /* v110：BoCpuMap 的语义就是**取一份 CPU 映射租约**（上游 NativeAdrenoUserClient.cpp
         * :802-827 的 mapping_leases）。Lease 在 arena 锁内一次做完归属 / !imported /
         * descriptor 存在 / !unreleasable / 计数上限 五道校验，并返回 token = slot + 1。
         * clientMemoryForType 只认"有租约"的 token —— 光知道 token 不再能拿到映射。 */
        const Result lease = gArena.Lease(in->handle, &token, this);
        if (lease != Result::Ok) {
            if (lease == Result::Busy) {
                /* v121：Lease 对 pending-free 的活 BO 现在会 revive，不再返回 Busy；
                 * 这个分支只作防御（当前 Lease 的失败码是 Argument/Unsupported/
                 * MemoryFailed），保留 LOG_ERROR 便于未来观测真正的并发冲突。 */
                LOG_ERROR(TAG_GPU, GPU_BO,
                    "BoCpuMap deferred (BO pending free): handle=0x%llx owner=%p\n",
                    (unsigned long long)in->handle, (const void *)this);
                return kIOReturnBusy;
            }
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoCpuMap refused (no lease): handle=0x%llx owner=%p\n",
                (unsigned long long)in->handle, (const void *)this);
            return kIOReturnBadArgument;
        }
        if (gArena.Lookup(in->handle, nullptr, &bytes, this) != Result::Ok) {
            (void)gArena.Unlease(in->handle, token, this);   /* 拿不到长度：立刻还租约，不留半份 */
            return kIOReturnBadArgument;
        }
        out.token = token;      /* IOConnectMapMemory64 的 type 就是它 */
        out.bytes = bytes;
        spTrace.Arg(token);
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_VERBOSE(TAG_GPU, GPU_BO, "BoCpuMap handle=0x%llx token=%u bytes=0x%llx\n",
            (unsigned long long)in->handle, token, (unsigned long long)bytes);
        return kIOReturnSuccess;
    }
    case abi::kMethodBoCpuUnmap: {
        /* 真正的 PTE 拆除由用户侧 IOConnectUnmapMemory64 完成（它会再次进
         * clientMemoryForType 拿到同一份 descriptor）；**描述符本体**一直缓存到 BO 释放，
         * 否则会出现"unmap 静默失效"（用户 PTE 越过 BoFree 存活）。
         * 这里只负责把映射租约还回去：token 不匹配 ⇒ 拒绝（绝不去减别人的计数）。 */
        DAGU_ABI_IN(0, abi::BoCpuUnmap, in);
        if (in->reserved) return kIOReturnBadArgument;
        const Result ur = gArena.Unlease(in->handle, in->token, this);
        if (ur != Result::Ok) {
            LOG_ERROR(TAG_GPU, GPU_BO, "BoCpuUnmap refused (%s): handle=0x%llx token=%u\n",
                ResultName(ur), (unsigned long long)in->handle, in->token);
            return (ur == Result::Busy) ? kIOReturnBusy : kIOReturnBadArgument;
        }
        LOG_VERBOSE(TAG_GPU, GPU_BO, "BoCpuUnmap handle=0x%llx token=%u\n",
            (unsigned long long)in->handle, in->token);
        return kIOReturnSuccess;
    }
    case abi::kMethodSetPriority: {
        DAGU_ABI_IN(0, abi::Priority, in);
        /* 注意：真机上**绝不能**无条件返回成功——客户端的隧道探测会把它当隧道 selector。
         * 上面的隧道分支已经在处理 probe；这里只接收真实的优先级记录（我们还没有 DVFS 投票）。 */
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "SetPriority foreground=%u background=%u\n",
            in->foreground, in->background);
        return kIOReturnSuccess;
    }
    case abi::kMethodNote: {
        DAGU_ABI_IN(0, abi::Note, in);
        if (in->count > abi::kNoteWords) return kIOReturnBadArgument;
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "Note kind=%u count=%u first=0x%x\n",
            in->kind, in->count, in->count ? in->words[0] : 0);
        return kIOReturnSuccess;
    }
    case abi::kMethodBoImport: {
        ClientSpan spTrace(0x02u);   /* 0x02 BoImport：arg0 = 返回的 handle */
        DAGU_ABI_IN(0, abi::BoImport, in);
        DAGU_ABI_OUT(0, abi::BoAllocReply, out);
        if (!task_) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoImport failed (no task): stage=1 status=0x%x pid=%d slot=%u addr=0x%llx bytes=0x%llx\n",
                (UINT32)kIOReturnNotReady, pid_, pluginSlot_,
                (unsigned long long)in->address, (unsigned long long)in->bytes);
            return kIOReturnNotReady;
        }
        if (A650BoArena::ValidateImport(in->address, (BYTES)in->bytes) != Result::Ok) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoImport failed (args): stage=1 status=0x%x pid=%d slot=%u addr=0x%llx bytes=0x%llx\n",
                (UINT32)kIOReturnBadArgument, pid_, pluginSlot_,
                (unsigned long long)in->address, (unsigned long long)in->bytes);
            return kIOReturnBadArgument;
        }
        UINT64 handle = 0;
        UINT32 stage = 0;
        INT32 ioStatus = 0;
        const Result r = gArena.ImportTask(task_, in->address, in->bytes, this, &handle,
                                           pid_, &stage, &ioStatus);
        if (r != Result::Ok) {
            const IOReturn ret = (ioStatus != 0) ? (IOReturn)ioStatus
                               : (r == Result::Argument) ? kIOReturnBadArgument
                               : (r == Result::Unsupported) ? kIOReturnUnsupported
                               : (r == Result::Busy) ? kIOReturnBusy
                               : kIOReturnNoMemory;
            LOG_ERROR(TAG_GPU, GPU_BO,
                "BoImport failed (%s): stage=%u status=0x%x pid=%d slot=%u addr=0x%llx bytes=0x%llx live=%u\n",
                ResultName(r), stage, (UINT32)ret, pid_, pluginSlot_,
                (unsigned long long)in->address, (unsigned long long)in->bytes,
                gArena.Live());
            return ret;
        }
        const bool ro = gArena.IsReadOnly(handle, this);
        (void)ro;   /* 仅用于 BoImport 日志，DEBUG 被编译掉时避免 unused */
        const UINT32 count = ++imports_;
        if (count == 1 || count == 2 || count == 4 || count == 8 ||
            count == 16 || count == 32 || (count % 64) == 0) {
            LOG_DEBUG(TAG_GPU, GPU_BO,
                "BoImport pid=%d slot=%u count=%u bytes=0x%llx ro=%u handle=0x%llx\n",
                pid_, pluginSlot_, count, (unsigned long long)in->bytes,
                ro ? 1u : 0u, (unsigned long long)handle);
        }
        out.handle = handle;
        spTrace.Arg(handle);
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        return kIOReturnSuccess;
    }
    case abi::kMethodGetSurfaceGen: {
        /* 方法 20：查本连接某笔 BO 的"表面代际"（每次 GPU 写退休 +1）。客户端用它判断
         * "GPU 到底有没有写过这块表面"，避免再为一个可能没动静的表面去 WaitFence。 */
        DAGU_ABI_IN(0, abi::SurfaceGenQuery, in);
        DAGU_ABI_OUT(0, abi::SurfaceGenReply, out);
        out.gen = 0;
        /* 未找到 / 归属不符一律回 gen=0（官方语义：允许"未知"），只有入参类型错误才拒绝。 */
        if (gArena.SurfaceGen(this, in->handle, &out.gen) != Result::Ok)
            return kIOReturnBadArgument;
        __builtin_memcpy(args->structureOutput, &out, sizeof(out));
        LOG_VERBOSE(TAG_GPU, GPU_CLIENT, "GetSurfaceGen handle=0x%llx -> gen=%llu\n",
            (unsigned long long)in->handle, (unsigned long long)out.gen);
        return kIOReturnSuccess;
    }
    default:
        LOG_ERROR(TAG_GPU, GPU_PUBLISH,
            "externalMethod %u (%s) not implemented yet\n", method, MethodName(method));
        return kIOReturnUnsupported;
    }
}

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                             IOExternalMethodDispatch *dispatch, OSObject *target,
                                             void *reference)
{
    (void)dispatch; (void)target; (void)reference;
    if (!live_) return kIOReturnNotOpen;
    /* 失败时把**原始**参数打出来：selector、长度、输入前 8 个 dword。
     * 项目里已经出现过两次"ABI 对不上于是方法被误判"的情况，没有原始字节就只能猜。 */
    const UINT32 inWords = arguments && arguments->structureInput
                         ? (UINT32)(arguments->structureInputSize / 4) : 0;
    const UINT32 *inPtr = arguments && arguments->structureInput
                        ? static_cast<const UINT32 *>(arguments->structureInput) : nullptr;
    /* dump 只在真正要打印的失败/诊断分支里格式化；成功热路径不再做 8 个 dword 的
     * snprintf（每次 ioctl 都付一次不必要的格式化开销）。 */
    char dump[96];
    auto formatDump = [&]() {
        if (inPtr) snprintf(dump, sizeof dump, "%08x %08x %08x %08x %08x %08x %08x %08x",
                            inWords > 0 ? inPtr[0] : 0, inWords > 1 ? inPtr[1] : 0,
                            inWords > 2 ? inPtr[2] : 0, inWords > 3 ? inPtr[3] : 0,
                            inWords > 4 ? inPtr[4] : 0, inWords > 5 ? inPtr[5] : 0,
                            inWords > 6 ? inPtr[6] : 0, inWords > 7 ? inPtr[7] : 0);
        else snprintf(dump, sizeof dump, "-");
    };
    /* 逐 selector 打点：真机死机时日志的**最后一行**就是嫌疑方法。
     * 硬复位/看门狗复位时 panic 钩子不会执行（state 仍是 2），只有这种"事前"日志能定位。
     * 默认关闭，避免高频写日志影响时序。 */
    /* selector 0 是复用入口：真正的"方法号"在输入的第一个 u32 里。死机点若正好在 run()
     * 内部，只有把方法号打出来才能知道是哪一个（in=8 可能是 GetTimestamp/GetStatus/Note…）。 */
    /* selector 0 走隧道协议：输入前 8 字节是 {魔数 'NTNL', 方法号}（见 runInner 的注释）。
     * 所以方法号在**第二个** u32 里，第一个是魔数；这里取错就会把 0x4e544e4c 当成方法号。 */
    UINT32 innerMethod = 0xffffffffu;
    if (selector == 0 && inPtr && inWords >= 2 && inPtr[0] == kTunnelMagic) innerMethod = inPtr[1];
    /* 逐调用轨迹（SELECTOR in/done）属于高频日志，统一由 LOG_VERBOSE 的编译期/运行期门控管理；
     * 失败路径的 ERROR 始终保留。 */
    LOG_VERBOSE(TAG_GPU, GPU_UM, "SELECTOR %u (%s) in=%u inner=%u open#%u\n", selector,
        MethodName(selector),
        (UINT32)(arguments && arguments->structureInput ? arguments->structureInputSize : 0),
        innerMethod, openIndex_);
    /* 硬复位没有"之后"：动手前先把"即将进入哪个 selector / 哪个 inner 方法"写进状态块。
     * id: 0x01<<16 | selector；arg: 低 32 位=inner，高 32 位=输入长度。 */
    if (StepLogEnabled() && boot_log_step) {
        (void)boot_log_step((0x01u << 16) | (selector & 0xffffu),
                            ((uint64_t)innerMethod & 0xffffffffu) |
                            ((uint64_t)inWords << 32));
    }
    const IOReturn r = run(selector, arguments);
    LOG_VERBOSE(TAG_GPU, GPU_UM, "SELECTOR %u done=0x%x calls=%u\n", selector, (UINT32)r, calls_);
    if (r == kIOReturnBusy) {
        static UINT32 sExtBusyLogs = 0;
        const UINT32 n = __sync_add_and_fetch(&sExtBusyLogs, 1u);
        if (n <= 3u || (n % 1024u) == 0u) {
            formatDump();
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                "raw: selector=%u in=%u out=%u words=[%s]\n",
                selector, (UINT32)(arguments ? arguments->structureInputSize : 0),
                (UINT32)(arguments ? arguments->structureOutputSize : 0), dump);
            LOG_ERROR(TAG_GPU, GPU_PUBLISH, "externalMethod %u (%s) -> 0x%x (busy#%u)\n",
                selector, MethodName(selector), (UINT32)r, n);
        }
    } else if (r != kIOReturnSuccess && r != kIOReturnUnsupported) {
        /* 同上：纯非阻塞 fence 轮询返回 Timeout 不是错误——不打 raw dump，只留一行
         * DEBUG；其余任何失败仍然 ERROR + raw dump 完整打印。 */
        if (IsPureWaitFencePoll(selector, inPtr,
                                arguments ? (UINTN)arguments->structureInputSize : 0,
                                (UINT32)r)) {
            LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "externalMethod %u (%s) -> 0x%x (poll)\n",
                selector, MethodName(selector), (UINT32)r);
        } else {
            formatDump();
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                "raw: selector=%u in=%u out=%u words=[%s]\n",
                selector, (UINT32)(arguments ? arguments->structureInputSize : 0),
                (UINT32)(arguments ? arguments->structureOutputSize : 0), dump);
            LOG_ERROR(TAG_GPU, GPU_PUBLISH, "externalMethod %u (%s) -> 0x%x\n",
                selector, MethodName(selector), (UINT32)r);
        }
    }
    return r;
}


} // namespace dagu_gpu
#endif
