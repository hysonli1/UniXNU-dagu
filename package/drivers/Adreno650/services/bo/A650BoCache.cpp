/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650BoCache —— A650BoArena 的 cache 维护半部（Phase 3 从原 A650BoArena.cpp 拆出）。
 *
 * 本文件：MaintainPhysicalRange（dc civac + dsb sy）、MaintainSpans /
 *         MaintainSpansRange / MaintainEntryCache、care 活跃槽位索引
 *         （CareAddLocked / CareRemoveLocked）、AcquireImportedWritesFor、
 *         manifest 作用域的 PublishImportedScoped / AcquireImportedScoped、
 *         SurfaceGen / CacheMaintStats / Seed-Skip（dagu-gpu-manifest-seed）。
 *
 * 分配 / 映射 / 查询 / 释放半部在 A650BoArena.cpp；两个 TU 共享 A650BoArena.h 的
 * 私有成员声明（这些函数本来就是 `static` 私有成员），所以拆分不引入新的跨文件
 * 契约、不新增全局对象或静态构造器。host 构建里 MaintainPhysicalRange 整段被
 * #ifdef 掉（没有 phystokv／真实段表），决策逻辑照常编译、由 host 单测直接钉住。 */
#include "A650BoArena.h"
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"   /* TRACE_SPAN_BEGIN/END：BO 热路径的机读时序 */

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <arm/caches_internal.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-volatile"
#include <kern/cpu_data.h>
#pragma clang diagnostic pop
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t gPhysBase, gPhysSize;   /* phystokv 覆盖的内核 DRAM 范围，范围外会 panic */
/* v116：`dagu-gpu-manifest-seed` 的读取入口。
 * 签名必须与 pexpert/pexpert.h:347 的官方声明**逐字同型**
 *   `boolean_t PE_parse_boot_argn(const char *, void *, int)`
 * （boolean_t 就是 int）。IOKit 头可能把 pexpert.h 拉进来，extern "C" 下
 * 参数相同、返回值不同（旧写法 BOOL=bool + UINT32 长度）会编译失败，故一律用官方类型。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {
namespace {
/* 与 A650BoArena.cpp 里的 kPageSize 必须一致：段表裁剪与 dc civac 的页粒度。 */
[[maybe_unused]] constexpr UINT64 kPageSize = 0x1000;

/* ---- v118：Trace arg0 的统一编码 -----------------------------------------
 * 定向缓存维护的两个新事件（0x17 CacheMaintPub / 0x18 CacheMaintAcq）与回退全量
 * 路径的 0x11 带同一个编码：高 48 位 = 这次真的 dc civac 过的**页数**，低 16 位 =
 * 刷的 **BO 数**。trace.db 里 `(arg0 >> 16) * 4 KiB` 直接就是刷了多少 MiB，
 * `arg0 & 0xffff` 就是碰了几个 BO —— 不用再从 1.30 ms 去猜"一个大表面还是十几个小
 * 表面"。（v117 只带了 BO 数，页数完全不可见。） */
constexpr UINT64 TraceArgPagesBos(UINT64 pages, UINT64 bos)
{
    return ((pages & 0xFFFFFFFFFFFFull) << 16) | (bos & 0xFFFFull);
}

/* ---- v118：`dagu-gpu-keep-clean-tag`（默认 1）-------------------------------
 * AcquireImportedScoped 做完 `dc civac` 之后，v117 无条件把 last_cleaned_cpu_tag
 * 清 0（旧 :574）。后果：下一帧 PublishImportedScoped 拿着**同一个、根本没变**的
 * cpu_tag 也命中不了 Seed-Skip，被迫把同一段区间再 clean 一遍。
 *
 * 语义上这条清零是多余的，而且是这个开销的唯一来源：
 *   - `dc civac` = clean + **invalidate**：执行完，该区间在 CPU cache 里既没有脏行、
 *     也没有任何残留行，所以之后**不可能**再有"脏行被逐出回 DRAM"踩坏 GPU 结果
 *     （这正是"ARM64 脏行稍后逐出会覆写 DRAM"那条红线要防的东西 —— 它只在脏行
 *     存在时成立）；
 *   - cpu_tag 没变 = 客户端断言"自上次清理以来 CPU 没改过这批字节"，与 v116 已发布
 *     并被真机验证的 Seed-Skip 用的是同一条契约（A650BoCache.cpp:436-446 区间覆盖 +
 *     同 tag）；tag 变了就一定会重刷。
 * 两者合起来就是"这段字节现在确实干净，且不会再变脏"，Publish 前再 clean 一遍是
 * 纯粹的空转。所以 v118 在开关为 1 时**保留**标签，并把这次 acquire 刷过的区间并进
 * "已清理"覆盖范围（见 AcquireImportedScoped）。
 *
 * 同一个开关还放开 Publish 侧"GPU 要写的条目绝不跳"这道保守门槛（旧 :443 的
 * `!gpu_writes`）：理由完全相同 —— 覆盖区间已被 clean+invalidate，GPU 之后怎么写都
 * 不会有 CPU 脏行被逐出后踩坏它。跳过这件事的**生效前提**仍是"区间已被覆盖 +
 * 同 tag"，cpu_tag == 0（未跟踪/多条 tag 冲突）永远不跳。
 *
 * =0 时两个行为都精确回退 v117（acquire 清零 + 只对 !gpu_writes 放行）。 */
BOOL  gKeepCleanTag      = true;
UINT8 gKeepCleanTagKnown = 0;
BOOL  gPublishDiagLogged = false;   /* v118：首刷的决策输入只打一行日志 */

BOOL KeepCleanTagEnabled()
{
#ifdef DAGU_GPU_KERNEL
    if (!gKeepCleanTagKnown) {
        /* 与 SeedSkipEnabled() 完全同型：缺省开，只有怀疑"误跳过导致画面陈旧"时才用
         * `dagu-gpu-keep-clean-tag=0` 二分回退到 v117 行为（无需重新编译）。 */
        INT32 want = 1;
        if (PE_parse_boot_argn("dagu-gpu-keep-clean-tag", &want, sizeof(want))) {
            gKeepCleanTag = (want != 0);
        }
        gKeepCleanTagKnown = 1;
    }
#else
    /* host：没有 PE（test_main.cpp 的桩恒答"不存在"）⇒ 默认开。碰一下门闩；
     * 反向路径由 KeepCleanTagSetForTest() 注入（设备构建不编译那个入口）。 */
    gKeepCleanTagKnown = 1;
#endif
    return gKeepCleanTag;
}

#ifdef DAGU_GPU_KERNEL
/* 对连续物理页区间 [physical, physical + bytes) 执行 CPU D-cache clean+invalidate
 * （dc civac via phystokv + dsb sy），对齐 SM8250_UniXNU-tb371fc/drivers/Adreno650/NativeAdrenoCpu.cpp。
 * 不走 Apple Coherent-I/O 捷径（flush_dcache64 在某些配置下可能跳过非一致 DMA）。 */
void MaintainPhysicalRange(UINT64 physical, BYTES bytes)
{
    if (!physical || !bytes || ((physical | (UINT64)bytes) & (kPageSize - 1)) ||
        physical > ~0ull - (UINT64)bytes) {
        return;
    }
    /* 每批最多 64 页关抢占一次，避免大表面（如 3048x2032 = 5952 页）长时间关闭抢占；
     * 批末 dsb sy 在发射核上完成本批全部 dc civac。 */
    for (UINT64 offset = 0; offset < (UINT64)bytes; ) {
        disable_preemption();
        uint64_t ctr = 0;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        const size_t line = (size_t)4u << ((ctr >> 16) & 15u);
        if (!line || line > kPageSize) {
            enable_preemption();
            return;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        for (unsigned run = 0; run < 64u && offset < (UINT64)bytes; ++run, offset += kPageSize) {
            const uint64_t page = (uint64_t)(physical + offset);
            /* 内核 DRAM 之外的物理页（如固件 framebuffer 设备内存）映射为 uncached，
             * 无缓存行可维护且 phystokv 会 panic。 */
            if (page < gPhysBase || page - gPhysBase >= gPhysSize) continue;
            const vm_offset_t alias = phystokv(page);
            if (!alias) {
                __asm__ volatile("dsb sy" ::: "memory");
                enable_preemption();
                return;
            }
            for (uintptr_t addr = (uintptr_t)alias, end = (uintptr_t)alias + kPageSize;
                 addr < end; addr += line) {
                __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
        enable_preemption();
    }
}
#endif
} // namespace

#ifndef DAGU_GPU_KERNEL
/* host 单测专用入口（设备构建不编译）：强制 v118 的 `dagu-gpu-keep-clean-tag` 开关。
 * 设备上它只由 boot-arg 决定、开机读一次；host 的 PE 桩恒答"不存在"，没有这个入口
 * 就没法给"=0 精确回退 v117"那一半写反向断言。产品代码不得调用。 */
VOID KeepCleanTagSetForTest(INT32 on)
{
    gKeepCleanTag = (on != 0);
    gKeepCleanTagKnown = 1;
}
#endif

VOID A650BoArena::MaintainSpans(const Extent *segs, UINT32 seg_count, UINT64 pa, BYTES bytes)
{
#ifdef DAGU_GPU_KERNEL
    if (segs && seg_count > 0) {
        for (UINT32 i = 0; i < seg_count; ++i) {
            MaintainPhysicalRange(segs[i].pa, (BYTES)segs[i].bytes);
        }
    } else if (pa && bytes) {
        MaintainPhysicalRange(pa, bytes);
    }
#else
    (void)segs;
    (void)seg_count;
    (void)pa;
    (void)bytes;
#endif
}

/* ---- v116：`dc civac` 的**子区间**版本 ----------------------------------------
 * v115b 只有一个全范围版本 `MaintainSpans`：BO 多大就刷多大。真机上一次提交
 * 只改一个 3048x2032 表面里的几百 KB，剩下几万页刷了也是白刷（Perfetto 里
 * CacheMaint 占 85%+ 的 CPU）。这里按 manifest 给的字节区间把活落到具体段上：
 *
 *   段内物理连续 ⇒ [byte_off, byte_off+byte_len) 与某段的重叠区间可以一次
 *   `MaintainPhysicalRange(seg.pa + (lo - seg_lo), hi - lo)` 刷完，段外一个
 *   字节都不碰。同时保留全范围语义（调用方传 0, total_bytes 即可），所以
 *   `MaintainSpans` 完全可以由它顶替。
 *
 * 两条硬要求：
 *   ① 边界按 4 KiB 圆整 —— `MaintainPhysicalRange` 遇到非页对齐直接返回，
 *      而 manifest 的区间本来就是页粒度，这里只是把裁剪结果重新按页对齐；
 *   ② 每段一次 `dsb sy`（由 MaintainPhysicalRange 内部负责）：不能在段之间
 *      只发一次，否则“已写完”的那一段可能在 dsb 之前被乱序重排到未完成。 */
VOID A650BoArena::MaintainSpansRange(const Extent *extents, UINT32 count, UINT64 base_pa,
                                     UINT64 total_bytes, UINT64 byte_off, UINT64 byte_len)
{
#ifdef DAGU_GPU_KERNEL
    if (!total_bytes || !byte_len || byte_off >= total_bytes) return;
    if (byte_len > total_bytes - byte_off) byte_len = total_bytes - byte_off;
    const UINT64 want_lo = byte_off;
    const UINT64 want_hi = byte_off + byte_len;
    if (extents && count) {
        UINT64 cursor = 0;
        for (UINT32 i = 0; i < count; ++i) {
            const UINT64 seg_lo = cursor;
            const UINT64 seg_hi = cursor + (UINT64)extents[i].bytes;
            cursor = seg_hi;
            if (seg_hi <= want_lo) continue;
            if (seg_lo >= want_hi) break;         /* 段表按物理顺序排好，后面的段不可能命中 */
            UINT64 lo = want_lo > seg_lo ? want_lo : seg_lo;
            UINT64 hi = want_hi < seg_hi ? want_hi : seg_hi;
            lo &= ~(UINT64)(kPageSize - 1);        /* 向小对齐：宁可多刷一页 */
            hi = (hi + (UINT64)kPageSize - 1) & ~(UINT64)(kPageSize - 1);
            if (hi > seg_hi) hi = seg_hi;
            if (hi <= lo) continue;
            MaintainPhysicalRange(extents[i].pa + (lo - seg_lo), (BYTES)(hi - lo));
        }
    } else if (base_pa) {
        UINT64 lo = want_lo & ~(UINT64)(kPageSize - 1);
        UINT64 hi = (want_hi + (UINT64)kPageSize - 1) & ~(UINT64)(kPageSize - 1);
        if (hi > total_bytes) hi = total_bytes;
        if (hi > lo) MaintainPhysicalRange(base_pa + lo, (BYTES)(hi - lo));
    }
#else
    (void)extents;
    (void)count;
    (void)base_pa;
    (void)total_bytes;
    (void)byte_off;
    (void)byte_len;
#endif
}

VOID A650BoArena::MaintainEntryCache(const Entry &e)
{
    MaintainSpans(e.extents, e.extent_count, e.pa, e.bytes);
}

/* ---- care 索引：登记 / 摘除都是 O(1)，且**不加锁**（调用点已持锁）----
 * 不变式：care_pos_[care_slots_[i]] == i；不在册的槽 care_pos_ == kNoCare。
 * 只维护"谁需要刷 cache"，不碰条目其它字段，所以和 SlotLocked/InsertEntry 的
 * 元数据区是同一把锁下的同一批数据。 */
VOID A650BoArena::CareAddLocked(UINT32 slot)
{
    if (slot >= kMaxBo) return;
    /* 已在册？不能用 `care_pos_[slot] != kNoCare` 单独判：gArena 是全局对象，care_pos_
     * 的初始状态是**零填充**（0 恰好等于"下标 0"），所以唯一可靠的判据是
     * "pos 落在 care_count_ 内 **且** care_slots_[pos] 就是它自己"。 */
    if (care_pos_[slot] < care_count_ && care_slots_[care_pos_[slot]] == (UINT16)slot) return;
    care_slots_[care_count_] = (UINT16)slot;
    care_pos_[slot] = (UINT16)care_count_;
    ++care_count_;
}

VOID A650BoArena::CareRemoveLocked(UINT32 slot)
{
    if (slot >= kMaxBo || care_count_ == 0) return;
    const UINT16 pos = care_pos_[slot];
    /* 同 CareAddLocked：零填充的初值必须被判成"不在册"，否则 last = care_count_ - 1
     * 会在 care_count_ == 0 时下溢（曾经把 care_slots_[0xFFFFFFFF] 读成野地址）。 */
    if (pos >= care_count_ || care_slots_[pos] != (UINT16)slot) return;
    const UINT32 last = care_count_ - 1u;
    const UINT16 moved = care_slots_[last];
    care_slots_[pos] = moved;          /* swap-remove：末尾元素填洞 */
    care_pos_[moved] = pos;
    care_pos_[slot] = kNoCare;
    care_count_ = last;
}

Result A650BoArena::MaintainCache(UINT64 handle, const VOID *owner)
{
    if (!handle) return Result::Argument;
    Result r = Result::Argument;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            ep->free_fence = 0u;   /* v121：显式维护/复用即 revive */
            MaintainEntryCache(*ep);
            r = Result::Ok;
        }
    }
    LockRelease();
    return r;
}

VOID A650BoArena::AcquireImportedWritesFor(const VOID *owner)
{
#ifdef DAGU_GPU_KERNEL
    if (!owner) return;
    /* v115b：**锁外直刷已缓存的段表**，零 `getPhysicalSegment`、零 `IOMalloc`、
     * 零 `md->retain/release`。
     *
     * v115 的做法是“锁内 retain descriptor + 拷 8 段快照，段数更多时锁外按 descriptor
     * 逐段 getPhysicalSegment”。真机 t=197.19s 触发：
     *   `panic: IOGMD: not wired for the IODMACommand @IOMemoryDescriptor.cpp:3252`
     *   栈：`AcquireImportedWritesFor+0x2f0 → MaintainByDescriptor →
     *        md->getPhysicalSegment → dmaCommandOperation`
     * 根因：`retain()` 只保 descriptor 这个 C++ 对象不析构，**不保 `prepare()` 的钉页
     * 计数** —— 锁外那段时间里并发 `BoFree`/`ReleaseAllFor` 照样能 `complete()` 解钉，
     * 于是 16 MiB / 4000 段的 IOSurface（> 8 段 ⇒ 必然走 descriptor 分支）一取
     * physical segment 就 panic；而且重走 4000 次 `getPhysicalSegment` 比直接读
     * 已经缓存在 `e.extents` 里的段表慢得多，本来就没有存在的理由。
     *
     * 现在的契约（`Entry::maint_pins`）：
     *   锁内 —— 只做“选中目标 + `maint_pins++`”，把 `extents` 指针 / pa / bytes 拷进
     *           一个 40 B 的 `Target`（8 个 = 320 B 栈，连段表副本都不拷）；
     *   锁外 —— 对这份**仍然有效**的段表刷 dc civac + dsb sy；
     *   复锁 —— 逐条 `maint_pins--`。
     * 因为 `maint_pins > 0` 时 `Free`/`Unmap`/`ReapOrphans` 一律拒绝（不摘槽、
     * 不 `FreeExtents`、不 `complete()`），`extents` 指向的段表与它描述的已钉物理页
     * 在这段时间里绝对存活 —— 不需要 retain，也根本不必碰 descriptor。
     *
     * 分批：一次锁内最多收集 kBatch 个目标（跳过 skip 个已处理的）；典型 1–4 个条目
     * （backboardd 的 1–2 个 scanout IOSurface），只有超过 8 个才需要第二轮。 */
    constexpr UINT32 kBatch = 8;   /* 一次锁内最多收集 8 个目标 */
    struct Target {
        UINT32 slot;              /* entries_ 下标：复锁后按它 --maint_pins */
        UINT64 pa;                /* 单段目标（extents == nullptr）的物理基址 */
        BYTES  bytes;
        const Extent *extents;    /* 段表本体：maint_pins > 0 期间绝对有效 */
        UINT32 extent_count;
    };
    Target batch[kBatch];
    UINT32 flushed = 0;
    UINT32 skip = 0;
    UINT64 pages = 0;            /* v118：真的 dc civac 过的页数（0x11 的 arg0 高位） */
    TRACE_SPAN_BEGIN(tCare);
    for (;;) {
        UINT32 n = 0;
        UINT32 skipped = 0;
        LockAcquire();
        for (UINT32 i = 0; i < care_count_ && n < kBatch; ++i) {
            const UINT32 slot = care_slots_[i];
            Entry &e = entries_[slot];
            if (!e.handle || e.owner_client != owner || !e.iova || e.busy ||
                !e.needs_cache_maint) {
                continue;
            }
            if (skipped < skip) { ++skipped; continue; }   /* 上一批已经刷过 */
            ++e.maint_pins;          /* 租借：锁外期间 Free/Unmap 一律 Busy */
            batch[n].slot         = slot;
            batch[n].pa           = e.pa;
            batch[n].bytes        = e.bytes;
            batch[n].extents      = e.extents;
            batch[n].extent_count = e.extent_count;
            ++n;
        }
        LockRelease();
        if (!n) break;
        /* ---- 锁外：刷 cache（可被抢占、可睡眠），不再挡任何其它客户端 ----
         * 这里只读 `t.extents`/`t.pa`；它们在 maint_pins > 0 期间一定存活。 */
        for (UINT32 i = 0; i < n; ++i) {
            const Target &t = batch[i];
            MaintainSpans(t.extents, t.extent_count, t.pa, t.bytes);
            pages += ((UINT64)t.bytes + 4095ull) >> 12;
        }
        /* ---- 复锁：归还租借。槽位一定还是这条：pinned 期间没有任何路径能清槽 ---- */
        LockAcquire();
        for (UINT32 i = 0; i < n; ++i) {
            Entry &e = entries_[batch[i].slot];
            if (e.maint_pins) --e.maint_pins;
        }
        LockRelease();
        flushed += n;
        if (n < kBatch) break;
        skip += n;
    }
    /* 只在**真的刷了东西**时打点：绝大多数 Submit 的 care_count_ 为空（没有脏的导入
     * BO），无条件打点会和 WaitFence 的 0-timeout 轮询一样把通道冲爆。 */
    if (flushed) {
        __atomic_add_fetch(&cache_flushes_, flushed, __ATOMIC_RELAXED);
        /* v118：0x11 只留给这条**回退全量路径**（客户端不发 manifest / 自报不完整）。
         * arg0 = (页数 << 16) | BO 数，与 0x17/0x18 同口径。 */
        TRACE_SPAN_END(tCare, TAG_GPU, GPU_BO, 0x11u, TraceArgPagesBos(pages, flushed));
    }
#else
    (void)owner;
#endif
}

/* =====================================================================================
 * v116 Phase 2：manifest 作用域的定向 cache 维护
 *   PublishImportedScoped —— Submit 之前：CPU 写过的字节刷到 DRAM 给 GPU 读；
 *   AcquireImportedScoped —— GPU 写退休之后：让 CPU 看见 GPU 写进 DRAM 的字节。
 * =====================================================================================
 * 与旧 `AcquireImportedWritesFor` 的关系是**子集优化**，不是替代。三条不变式原样继承：
 *   ① 锁外刷 cache 只允许读 `e.extents`（maint_pins > 0 期间它绝对存活）；
 *   ② 绝不在锁外 `getPhysicalSegment()`，绝不 retain descriptor（v115 panic 的直接原因）；
 *   ③ 选目标与 `maint_pins++` 必须在**同一把锁**里做完（否则锁外那段的段表可能已被 Free 摘除）。
 *
 * 决策本身（命中合并 / Seed-Skip / 代际）是纯元数据，**两种构建都编译**：host 单测
 * 要直接钉住"哪些 BO 该跳过、哪些该刷、gen 何时 +1"，否则这些契约只能靠真机日志反推。
 * 真正碰物理页的只有 MaintainSpansRange()（host 是空操作）。 */
namespace {

/* 一条访问命中：把 accesses[] 里同一 handle 的多条记录合并成**一段**区间。 */
struct AccessMatch {
    BOOL   matched;
    UINT64 min_lo;    /* 字节偏移（含） */
    UINT64 max_hi;    /* 字节偏移（不含） */
    UINT8  acc;       /* bit0=READ bit1=WRITE（所有命中条目的并集） */
    UINT64 cpu_tag;   /* 多条 tag 不同 ⇒ 0（"不知道谁改的" ⇒ 必须照常刷） */
    UINT32 lo_page;   /* min_lo >> 12 */
    UINT32 hi_page;   /* ceil(max_hi / 4096)：不含的上界页号，与 cleaned_hi_page 同口径 */
};

/* `mask`：PublishImportedScoped 传 3（读写都要看），AcquireImportedScoped 传 2（只看 GPU 写）。
 * 语义逐字对齐官方 NativeAdrenoVm.cpp:694-712 的合并循环：hi 一律裁到 BO 末尾
 * （客户端可能报超过 BO 的页数），lo >= hi 的条目不参与合并。 */
AccessMatch MatchAccesses(UINT64 handle, UINT64 bo_bytes, const ScopedAccess *accesses,
                          UINT32 count, UINT8 mask)
{
    AccessMatch m{};
    m.matched = false;
    m.min_lo  = bo_bytes;
    m.max_hi  = 0;
    m.acc     = 0;
    m.cpu_tag = 0;
    m.lo_page = 0;
    m.hi_page = 0;
    for (UINT32 i = 0; i < count; ++i) {
        const ScopedAccess &a = accesses[i];
        if (a.handle != handle) continue;
        const UINT8 eacc = (UINT8)(a.access & 3u);
        if (!eacc || !(eacc & mask)) continue;
        const UINT64 lo = (UINT64)a.offset_pages << 12;
        UINT64 hi = ((UINT64)a.offset_pages + (UINT64)a.page_count) << 12;
        if (hi > bo_bytes) hi = bo_bytes;
        if (lo >= hi || lo >= bo_bytes) continue;
        if (!m.matched) {
            m.min_lo  = lo;
            m.max_hi  = hi;
            m.cpu_tag = a.cpu_tag;
        } else {
            if (lo < m.min_lo) m.min_lo = lo;
            if (hi > m.max_hi) m.max_hi = hi;
            if (m.cpu_tag != a.cpu_tag) m.cpu_tag = 0;
        }
        m.acc |= eacc;
        m.matched = true;
    }
    if (m.matched) {
        m.lo_page = (UINT32)(m.min_lo >> 12);
        m.hi_page = (UINT32)((m.max_hi + 4095u) >> 12);
    }
    return m;
}

/* 分批刷 cache 的栈内目标。字段只带"锁外刷 cache 必需 + 复锁后回写 seed 必需"的那些：
 * BO 句柄/归属不用带 —— maint_pins > 0 期间没有任何路径能换掉槽位（Free/Unmap/
 * ReapOrphans 全部返回 Busy）。BO 上限 256 MiB ⇒ 字节偏移用 32 位就够（省 8 B/项）。 */
struct MaintTarget {
    UINT64 pa;            /* 单段目标（extents == nullptr）的物理基址 */
    UINT64 bytes;         /* 该 BO 的总字节数 */
    const A650BoArena::Extent *extents;   /* 文件作用域里必须写全类名（Extent 是嵌套类型） */
    UINT64 cpu_tag;       /* 本次命中区间的 tag（0 = 未跟踪） */
    UINT32 slot;          /* entries_ 下标：复锁后按它 --maint_pins / 回写 seed */
    UINT32 extent_count;
    UINT32 byte_off;      /* 命中区间起点（BO 内字节偏移） */
    UINT32 byte_len;      /* 命中区间长度 */
    UINT32 lo_page;       /* seed 覆盖判定的起始页（含） */
    UINT32 hi_page;       /* seed 覆盖判定的上界页（不含） */
};

} // namespace

/* 下面两个入口在 host 构建里跑**完整决策**，只有最后的 dc civac 是空操作（没有
 * phystokv、没有真实段表）。A650UserClient / 退休队列在两种构建里引用同一个符号名，
 * host 单测（tests/gpu_host_tests.cpp）直接驱动它们。 */
VOID A650BoArena::PublishImportedScoped(const VOID *owner, const ScopedAccess *accesses,
                                        UINT32 count, BOOL complete, BOOL has_cpu_tags)
{
    if (!owner) return;
    /* 回退策略：没发 manifest / 自报不完整 / 空清单 ⇒ 完全等于 v115b 的全量路径。
     * 这是"功能正确性不受新优化影响"的唯一兜底，任何异常都必须走这里。 */
    if (!complete || !accesses || !count) {
        AcquireImportedWritesFor(owner);
        return;
    }
    const BOOL seed_on = SeedSkipEnabled();
    /* v118：seed 标签是否跨 acquire 保留 + GPU 写的条目是否允许 seed-skip。
     * 读一次（首次调用解析 boot-arg，之后只是一个 BOOL 读）。 */
    const BOOL keep_clean = KeepCleanTagEnabled();
    /* kBatch = 8：一次锁内最多租借 8 个目标。8 × 64 B = 512 B，是这条路径的**全部**
     * 栈开销（XNU arm64 内核栈只有 16 KiB；Submit 那一层还有 vas/lens 1.5 KiB）。 */
    constexpr UINT32 kBatch = 8;
    MaintTarget batch[kBatch];
    static_assert(sizeof(MaintTarget) <= 64u, "v116: MaintTarget must stay 64 B");
    static_assert(sizeof(batch) <= 512u, "v116: scoped publish stack budget");
    UINT64 flushed = 0;
    UINT64 skipped = 0;
    UINT64 pages = 0;            /* v118：真的 dc civac 过的页数（0x17 的 arg0 高位） */
    /* v118：首刷的决策输入。0x17 只说"刷了多少"，说不清"为什么没跳过"；这台机器
     * 上每帧 1 个 BO × 1.30 ms 到底是 tag 缺失、tag 变了，还是 GPU 写，必须在
     * msgbuf 里能一眼看出来。只在第一次真刷时填，锁外打一行。 */
    BOOL   diag_taken = false;
    UINT8  diag_tags = 0, diag_gpu_w = 0, diag_covered = 0;
    UINT64 diag_tag = 0, diag_last = 0;
    UINT32 diag_lo = 0, diag_hi = 0;
    UINT32 base = 0;
    TRACE_SPAN_BEGIN(tScopedPub);
    for (;;) {
        UINT32 n = 0;
        UINT32 total = 0;
        UINT32 end = 0;
        LockAcquire();
        total = care_count_;
        if (base >= total) { LockRelease(); break; }
        end = (total - base > kBatch) ? (base + kBatch) : total;
        for (UINT32 i = base; i < end; ++i) {
            const UINT32 slot = care_slots_[i];
            Entry &e = entries_[slot];
            /* 与 AcquireImportedWritesFor 完全相同的入选判据：只有"已映射进 GPU 且需要
             * CPU D-cache 维护"的条目才在 care 索引里，其余状态位只是并发兜底。 */
            if (!e.handle || e.owner_client != owner || !e.iova || e.busy ||
                !e.needs_cache_maint) {
                continue;
            }
            const AccessMatch m = MatchAccesses(e.handle, (UINT64)e.bytes, accesses, count, 3u);
            if (!m.matched || m.max_hi <= m.min_lo) {
                /* 这次提交根本没碰它（壁纸/图标/纯 READ 纹理）：一个字节都不刷。 */
                ++skipped;
                continue;
            }
            /* v121：manifest 明确说这笔提交要访问该 BO ⇒ 客户端在合法复用它。
             * 撤销之前 BoFree 锁存的 free_fence；否则渲染目标（不在 IB 清单里）
             * 复用后旧 free_fence 仍可能让下一次 BoFree 过早放行。 */
            e.free_fence = 0u;
            const BOOL gpu_writes = (m.acc & 2u) != 0;
            /* Seed-Skip：同 tag + 这次要刷的页区间已被上次清理过的区间完全覆盖 ⇒
             * 这批字节自上次清完至今没人改过（cpu_tag 是"CPU 改过这批字节"的唯一
             * 信号，见 MatchAccesses 的 cpu_tag 契约），D-cache 里没有脏行，再 clean
             * 一遍纯浪费。
             *
             * v117 只对 `!gpu_writes` 放行，理由是"GPU 要写的条目绝不跳：CPU 脏行
             * 必须在 GPU 读写之前落到 DRAM"。这条保守规则只在**脏行可能存在**时
             * 必要：上次清理用的是 `dc civac`（clean+invalidate），区间里既没有脏行
             * 也没有残留行，GPU 之后怎么写都不会有脏行被逐出回 DRAM 覆盖结果。
             * v118 起（`dagu-gpu-keep-clean-tag=1`，默认）GPU 写的条目也能命中；
             * =0 精确回退 v117 的 `!gpu_writes` 门槛。cpu_tag == 0（未跟踪/多条
             * 冲突）与 has_cpu_tags=0 永远不满足 covered，绝不跳过。 */
            const BOOL covered = has_cpu_tags && m.cpu_tag != 0 &&
                                 m.cpu_tag == e.last_cleaned_cpu_tag &&
                                 m.lo_page >= e.cleaned_lo_page &&
                                 m.hi_page <= e.cleaned_hi_page;
            if (seed_on && covered && (!gpu_writes || keep_clean)) {
                ++skipped;
                continue;
            }
            if (!diag_taken) {
                diag_taken   = true;
                diag_tags    = has_cpu_tags ? 1u : 0u;
                diag_gpu_w   = gpu_writes ? 1u : 0u;
                diag_covered = covered ? 1u : 0u;
                diag_tag     = m.cpu_tag;
                diag_last    = e.last_cleaned_cpu_tag;
                diag_lo      = e.cleaned_lo_page;
                diag_hi      = e.cleaned_hi_page;
            }
            ++e.maint_pins;          /* 租借：锁外期间 Free/Unmap 一律 Busy */
            batch[n].pa           = e.pa;
            batch[n].bytes        = (UINT64)e.bytes;
            batch[n].extents      = e.extents;
            batch[n].cpu_tag      = m.cpu_tag;
            batch[n].slot         = slot;
            batch[n].extent_count = e.extent_count;
            batch[n].byte_off     = (UINT32)m.min_lo;
            batch[n].byte_len     = (UINT32)(m.max_hi - m.min_lo);
            batch[n].lo_page      = m.lo_page;
            batch[n].hi_page      = m.hi_page;
            ++n;
        }
        LockRelease();
        if (n) {
            /* ---- 锁外：逐段裁子区间刷（可被抢占、可睡眠），不再挡任何其它客户端 ---- */
            for (UINT32 i = 0; i < n; ++i) {
                const MaintTarget &t = batch[i];
                MaintainSpansRange(t.extents, t.extent_count, t.pa, t.bytes,
                                   (UINT64)t.byte_off, (UINT64)t.byte_len);
                pages += ((UINT64)t.byte_len + 4095ull) >> 12;
            }
            /* ---- 复锁：回写 seed 覆盖区间 + 归还租借。槽位一定还是这条 ---- */
            LockAcquire();
            for (UINT32 i = 0; i < n; ++i) {
                Entry &e = entries_[batch[i].slot];
                if (!has_cpu_tags || batch[i].cpu_tag == 0) {
                    /* 客户端不跟踪（或这次没带 tag）⇒ 清掉"已刷过"的历史：
                     * 下一次必须老老实实刷，绝不能拿一个来路不明的 tag 命中。 */
                    e.last_cleaned_cpu_tag = 0;
                    e.cleaned_lo_page = 0;
                    e.cleaned_hi_page = 0;
                } else if (batch[i].cpu_tag != e.last_cleaned_cpu_tag) {
                    e.last_cleaned_cpu_tag = batch[i].cpu_tag;
                    e.cleaned_lo_page = batch[i].lo_page;
                    e.cleaned_hi_page = batch[i].hi_page;
                } else if (batch[i].lo_page <= e.cleaned_hi_page &&
                           batch[i].hi_page >= e.cleaned_lo_page) {
                    /* 同 tag 且区间相交：合并（连续两次刷相邻子区间后覆盖整块）。 */
                    if (batch[i].lo_page < e.cleaned_lo_page) e.cleaned_lo_page = batch[i].lo_page;
                    if (batch[i].hi_page > e.cleaned_hi_page) e.cleaned_hi_page = batch[i].hi_page;
                } else {
                    /* 同 tag 但区间不相交：整体替换。**绝不**把中间没刷过的空洞
                     * claim 成"已刷过"——那会让下一次真的脏的区间被误跳过。 */
                    e.cleaned_lo_page = batch[i].lo_page;
                    e.cleaned_hi_page = batch[i].hi_page;
                }
                if (e.maint_pins) --e.maint_pins;
            }
            LockRelease();
            flushed += n;
        }
        if (end >= total) break;
        base = end;
    }
    if (flushed) __atomic_add_fetch(&cache_flushes_, flushed, __ATOMIC_RELAXED);
    if (skipped) __atomic_add_fetch(&cache_skips_, skipped, __ATOMIC_RELAXED);
    /* 只在真的刷了东西时打点（理由同 AcquireImportedWritesFor）。
     * v118：scoped 路径有**自己的编号** 0x17 —— v117 两条路径共用 0x11，真机 trace
     * 里根本分不出 manifest 到底有没有生效（这也正是 v116/v117 trace.db 无法定案的
     * 原因之一）。arg0 = (页数 << 16) | BO 数。 */
    if (flushed) {
        TRACE_SPAN_END(tScopedPub, TAG_GPU, GPU_BO, 0x17u, TraceArgPagesBos(pages, flushed));
    }
    /* v118：0x16 在 v117 里**从未被生产代码发射**（只累加 cache_skips_ 计数器），
     * Perfetto 上看不到"这一帧省了几个 BO"。现在真的发射：arg0 = 省掉的 BO 数。 */
    if (skipped) TRACE_MARK(TAG_GPU, GPU_BO, 0x16u, (UINT64)skipped);
    /* 一次开机只打一行，把"为什么这帧还是要刷"的三个判据钉在 msgbuf 里：
     *   tags=0        ⇒ 客户端没宣告 has_cpu_tags（kParamsSubmitManifestSeed 未协商）
     *   tag=0         ⇒ 这次的 cpu_tag 是未跟踪/多条冲突（红线：必须照刷）
     *   tag≠last      ⇒ 客户端换了 tag（CPU 改过这批字节）
     *   covered=0     ⇒ tag 相同但区间没被完整覆盖
     *   gpu_w=1       ⇒ 只有这条在 keep=1 后才不再阻止跳过
     * 锁外打印（本类纪律：LOG_* 一律不进临界区）。 */
    if (diag_taken && !gPublishDiagLogged) {
        gPublishDiagLogged = true;
        LOG_INFO(TAG_GPU, GPU_BO,
                 "v118 publish: first flush tags=%u tag=0x%llx last=0x%llx cover=[%u,%u) "
                 "covered=%u gpu_w=%u seed=%u keep=%u pages=%llu flushed=%llu skipped=%llu\n",
                 (UINT32)diag_tags, (unsigned long long)diag_tag,
                 (unsigned long long)diag_last, (UINT32)diag_lo, (UINT32)diag_hi,
                 (UINT32)diag_covered, (UINT32)diag_gpu_w, (UINT32)(seed_on ? 1u : 0u),
                 (UINT32)(keep_clean ? 1u : 0u), (unsigned long long)pages,
                 (unsigned long long)flushed, (unsigned long long)skipped);
    }
}

VOID A650BoArena::AcquireImportedScoped(const VOID *owner, const ScopedAccess *accesses,
                                        UINT32 count, BOOL complete)
{
    if (!owner) return;
    if (!complete || !accesses || !count) {
        AcquireImportedWritesFor(owner);
        return;
    }
    constexpr UINT32 kBatch = 8;
    MaintTarget batch[kBatch];
    static_assert(sizeof(batch) <= 512u, "v116: scoped acquire stack budget");
    /* v118：见 KeepCleanTagEnabled()。1 = `dc civac` 之后保留 seed 标签与覆盖区间
     * （下一帧 Publish 才能命中 Seed-Skip）；0 = v117 的"无条件清零"。 */
    const BOOL keep_clean = KeepCleanTagEnabled();
    UINT64 flushed = 0;
    UINT64 skipped = 0;
    UINT64 pages = 0;            /* v118：真的 dc civac 过的页数（0x18 的 arg0 高位） */
    UINT32 base = 0;
    TRACE_SPAN_BEGIN(tScopedAcq);
    for (;;) {
        UINT32 n = 0;
        UINT32 total = 0;
        UINT32 end = 0;
        LockAcquire();
        total = care_count_;
        if (base >= total) { LockRelease(); break; }
        end = (total - base > kBatch) ? (base + kBatch) : total;
        for (UINT32 i = base; i < end; ++i) {
            const UINT32 slot = care_slots_[i];
            Entry &e = entries_[slot];
            if (!e.handle || e.owner_client != owner || !e.iova || e.busy ||
                !e.needs_cache_maint) {
                continue;
            }
            /* 只看 GPU **写**：纯 READ 的纹理/壁纸/图标 100% 跳过 —— 这正是
             * 退休路径上省下来的另一半（旧实现每次 WaitFence 全量刷一遍）。 */
            const AccessMatch m = MatchAccesses(e.handle, (UINT64)e.bytes, accesses, count, 2u);
            if (!m.matched || m.max_hi <= m.min_lo) {
                ++skipped;
                continue;
            }
            /* v121：退休清单命中 = 这笔 GPU 工作访问过该 BO ⇒ revive。 */
            e.free_fence = 0u;
            ++e.maint_pins;
            batch[n].pa           = e.pa;
            batch[n].bytes        = (UINT64)e.bytes;
            batch[n].extents      = e.extents;
            batch[n].cpu_tag      = 0;
            batch[n].slot         = slot;
            batch[n].extent_count = e.extent_count;
            batch[n].byte_off     = (UINT32)m.min_lo;
            batch[n].byte_len     = (UINT32)(m.max_hi - m.min_lo);
            batch[n].lo_page      = m.lo_page;
            batch[n].hi_page      = m.hi_page;
            ++n;
        }
        LockRelease();
        if (n) {
            for (UINT32 i = 0; i < n; ++i) {
                const MaintTarget &t = batch[i];
                MaintainSpansRange(t.extents, t.extent_count, t.pa, t.bytes,
                                   (UINT64)t.byte_off, (UINT64)t.byte_len);
                pages += ((UINT64)t.byte_len + 4095ull) >> 12;
            }
            LockAcquire();
            for (UINT32 i = 0; i < n; ++i) {
                Entry &e = entries_[batch[i].slot];
                if (e.maint_pins) --e.maint_pins;
                /* 代际在**刷完之后**才递增：客户端轮询到 gen 变化时，这批字节
                 * 一定已经对 CPU 可见（否则就是"看到新代却读到旧像素"）。 */
                ++e.surface_gen;
                if (keep_clean && e.last_cleaned_cpu_tag != 0) {
                    /* v118：**保留** seed 标签，并把这次 `dc civac` 过的区间并进"已
                     * 清理"覆盖范围。v117 在这里无条件清零，导致下一帧 Publish 拿着
                     * 同一个、根本没变的 cpu_tag 也命中不了 Seed-Skip —— 真机每帧
                     * 白白重刷 1 个 BO（v116/v117 trace.db：CacheMaint 紧贴 SubmitIbs、
                     * arg0=1、平均 1.25 ms）。
                     *
                     * 为什么保留是安全的：dc civac = clean + **invalidate**，这段区间
                     * 在 CPU cache 里既无脏行也无残留行 ⇒ 之后不可能有脏行被逐出回
                     * DRAM 覆盖 GPU 结果；而 cpu_tag 没变 = CPU 自上次清理以来没写过
                     * 这批字节（客户端契约，与 v116 已上线的 Seed-Skip 同一条）。
                     * 不相交时**整体替换**而不是取并集 —— 与 publish 侧同一纪律：
                     * 绝不把中间没刷过的空洞 claim 成"已清理"。 */
                    if (batch[i].lo_page <= e.cleaned_hi_page &&
                        batch[i].hi_page >= e.cleaned_lo_page) {
                        if (batch[i].lo_page < e.cleaned_lo_page) {
                            e.cleaned_lo_page = batch[i].lo_page;
                        }
                        if (batch[i].hi_page > e.cleaned_hi_page) {
                            e.cleaned_hi_page = batch[i].hi_page;
                        }
                    } else {
                        e.cleaned_lo_page = batch[i].lo_page;
                        e.cleaned_hi_page = batch[i].hi_page;
                    }
                } else {
                    /* v117 行为（`dagu-gpu-keep-clean-tag=0`，或本来就没有 seed）：
                     * GPU 覆写过这批字节 ⇒ seed 知识作废，下一次必须老老实实刷。 */
                    e.last_cleaned_cpu_tag = 0;
                    e.cleaned_lo_page = 0;
                    e.cleaned_hi_page = 0;
                }
            }
            LockRelease();
            flushed += n;
        }
        if (end >= total) break;
        base = end;
    }
    if (flushed) __atomic_add_fetch(&cache_flushes_, flushed, __ATOMIC_RELAXED);
    if (skipped) __atomic_add_fetch(&cache_skips_, skipped, __ATOMIC_RELAXED);
    /* v118：退休路径有自己的编号 0x18（v117 与 Publish 共用 0x11，真机分不出是哪
     * 一半在刷）。arg0 = (页数 << 16) | BO 数。 */
    if (flushed) {
        TRACE_SPAN_END(tScopedAcq, TAG_GPU, GPU_BO, 0x18u, TraceArgPagesBos(pages, flushed));
    }
    if (skipped) TRACE_MARK(TAG_GPU, GPU_BO, 0x16u, (UINT64)skipped);
}

Result A650BoArena::SurfaceGen(const VOID *owner, UINT64 handle, UINT64 *gen_out)
{
    if (!gen_out) return Result::Argument;
    *gen_out = 0;
    if (!handle) return Result::Ok;
    UINT64 gen = 0;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            ep->free_fence = 0u;   /* v121：客户端查询 SurfaceGen 也是合法复用 */
            gen = ep->surface_gen;
        }
    }
    LockRelease();
    *gen_out = gen;
    return Result::Ok;
}

VOID A650BoArena::CacheMaintStats(UINT64 *flushes, UINT64 *skips)
{
    if (flushes) *flushes = __atomic_load_n(&cache_flushes_, __ATOMIC_RELAXED);
    if (skips) *skips = __atomic_load_n(&cache_skips_, __ATOMIC_RELAXED);
}

BOOL A650BoArena::SeedSkipEnabled()
{
#ifdef DAGU_GPU_KERNEL
    if (!seed_skip_known_) {
        /* `dagu-gpu-manifest-seed`（默认 1）。缺省开启：这是 v116 省 CPU 的关键一击，
         * 关掉它只用于"怀疑 Seed-Skip 误跳过导致画面陈旧"时的二分回退。 */
        INT32 want = 1;
        if (PE_parse_boot_argn("dagu-gpu-manifest-seed", &want, sizeof(want))) {
            seed_skip_ = (want != 0);
        } else {
            seed_skip_ = true;
        }
        seed_skip_known_ = true;
    }
#else
    /* host 构建没有 boot-arg 可读：保持默认（开）。显式碰一下门闩，否则
     * -Wunused-private-field（host 单测构建开了 -Werror）会因为它只在该被编译掉的
     * 分支里被赋值而报错。 */
    seed_skip_known_ = true;
#endif
    return seed_skip_;
}

} // namespace dagu_gpu
