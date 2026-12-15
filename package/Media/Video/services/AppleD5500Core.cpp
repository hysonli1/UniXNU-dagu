/* AppleD5500Core.cpp —— `AppleD5500` UserClient 纯 C++ 核实现（M2 Wave 2）
 *
 * 设计要点：
 *   - 0 IOKit / 0 硬件依赖：所有副作用都经 D5500BackendOps 与 SurfaceBridge 注入，
 *     因此同一份代码在 host（假 ops）与内核（IOMalloc/IOFree + 真 IOSurface）都能跑；
 *   - 状态机严格照抄 kext ctx+0x148：0 kOpen →(sel7)→ 1 kCallbackSet →(sel0)→
 *     2 kDeviceCreated →(sel1)→ 3 kDestroyed；越态 kIOReturnNotReady (0xE00002CD)；
 *   - ring 几何只有一处公式（ComputeRingSize），记录位置只有一处算术
 *     （RingRecordOffset = ringSize + 0x410*(frame % record_count_)；v151 起
 *     记录槽数按尾部预留动态取 min(63, tail/0x410)，真机恒 63），测试与实现共用；
 *   - 零 STL / 零异常 / 零静态构造器：所有命名空间作用域对象都是整型常量或
 *     函数，不含需要动态初始化的对象。
 */
#include "AppleD5500Core.h"

/* v149：大块字节搬运改走 memcpy。本 TU 是 freestanding 双端可编（内核侧
 * <string.h> 就是 libkern 的 memcpy），与 services/DaguVideoSurface.cpp v148
 * 的写法保持一致：不引入任何 STL/异常/RTTI。 */
#include <string.h>

namespace dagu_video {

namespace {

/* 一次编码里每个 NAL 最多贡献的字节数（4 字节起始码 + 1 字节长度前缀的最坏比）。 */
enum : UINT32 {
    kMaxStartCode = 4u,
    /* 建议 DPB 输出数：H.264 取用户态池大小公式（width < 0x500 ? 10 : 18），
     * HEVC 取 min(20,17)+3 = 20（spec §2.1 / §5.2 第 4 步）。 */
    kDpbCountH264Small = 10u,
    kDpbCountH264Large = 18u,
    kDpbCountHevc      = 20u,
    kWidthLargeH264    = 0x500u,
    /* v141：ring 容量公式的 **下限**（不是上限）。H264H8.videodecoder 里是
     * `< 0x100000 -> 0x100000` 的抬升，因此 128x128 这类小帧也是 1 MiB。
     * avc1(2)/hvc1(3) 共用同一公式（spec §1.2 `codec & ~1 == 2`）。 */
    kD5500RingFloorBytes = 0x100000u,
    /* 只做 32 位返回值/记录区余量的溢出保险；真实帧远到不了这里。 */
    kD5500RingSanityCap  = 0x10000000u
};

/* 极小的无分配格式化：Core 同时编进 host 测试与 kext，不能用 stdio/snprintf。
 * 只服务于诊断日志（ring 几何、失败记录的前 16 字节），因此只需十进制/两位十六进制。 */
CHAR8 *AppendText(CHAR8 *p, const CHAR8 *s)
{
    while (s != nullptr && *s != 0) {
        *p = *s;
        ++p;
        ++s;
    }
    return p;
}

CHAR8 *AppendU32(CHAR8 *p, UINT32 v)
{
    CHAR8 digits[10];
    UINT32 n = 0u;
    do {
        digits[n] = static_cast<CHAR8>('0' + static_cast<CHAR8>(v % 10u));
        ++n;
        v /= 10u;
    } while (v != 0u);
    while (n != 0u) {
        --n;
        *p = digits[n];
        ++p;
    }
    return p;
}

CHAR8 *AppendHex2(CHAR8 *p, UINT32 v)
{
    const UINT32 hi = (v >> 4) & 0xFu;
    const UINT32 lo = v & 0xFu;
    *p = static_cast<CHAR8>((hi < 10u) ? ('0' + hi) : ('a' + (hi - 10u)));
    ++p;
    *p = static_cast<CHAR8>((lo < 10u) ? ('0' + lo) : ('a' + (lo - 10u)));
    ++p;
    return p;
}

/* 有符号十进制：诊断日志里一定要打出**原始**返回码，否则后端/拷贝失败会变成静默失败
 * （v140 现场：sel2 的 rc 有值而 err=0，光看错误字段无法定位是哪一层拒绝的）。 */
CHAR8 *AppendI32(CHAR8 *p, INT32 v)
{
    if (v < 0) {
        *p = '-';
        ++p;
        return AppendU32(p, 0u - static_cast<UINT32>(v));
    }
    return AppendU32(p, static_cast<UINT32>(v));
}

/* v143：两个时钟采样之差 → 32 位微秒。时钟回退（不该发生）按 0 处理而不是巨型值；
 * 单阶段超过 ~71 分钟时饱和到 UINT32_MAX，而不是截断成一个小数字。 */
UINT32 ElapsedUs(UINT64 begin, UINT64 end)
{
    const UINT64 delta = (end >= begin) ? (end - begin) : 0ull;
    return (delta > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<UINT32>(delta);
}

/* v151：给定 ring surface 与 ring 有效容量，尾部还能放几条 0x410 记录。
 * 真机 IOSurface = page_align(ringSize + 0x10000) ⇒ tail = 0x10000 ⇒ 63 槽。
 * 上限 kRingRecordCount（63），下限由调用方用 kD5500MinRecordCount 判定。 */
UINT32 RecordCountForRing(UINT32 surface_size, UINT32 ring_size)
{
    if (surface_size <= ring_size) {
        return 0u;
    }
    UINT32 n = (surface_size - ring_size) / d5500::kRingRecordStride;
    if (n > d5500::kRingRecordCount) {
        n = d5500::kRingRecordCount;
    }
    return n;
}

}  /* namespace */

/* ================================================================== *
 * 0. 小工具
 * ================================================================== */
VOID AppleD5500Session::ZeroBytes(VOID *p, UINTN n)
{
    UINT8 *b = static_cast<UINT8 *>(p);
    for (UINTN i = 0; i < n; ++i) {
        b[i] = 0u;
    }
}

VOID AppleD5500Session::CopyBytes(UINT8 *dst, const UINT8 *src, UINTN n)
{
    /* v149：v148b 真机 4K30 H.264 87Mbps 的 annexb=10.3~14.7ms，根因是这里逐字节
     * for —— 841KB 的输入帧折返拷贝被拆成 84 万次 load/store。改成 memcpy 后
     * 编译器/内核可以直接用 LDP-STP/NEON 宽搬。
     * n == 0 时 memcpy 的指针合法性是 UB，必须先跳过（调用点在 ring 折返与 0 长度
     * 参数集上确实可能出现 n == 0）。
     * 重叠性核对（全类共 4 处调用，源/目标两两不相交，故 memcpy 而非 memmove）：
     *   1) AppendParamSet: dst = param_sets_（成员数组），src = 调用方 payload
     *      （ring surface / 转换器输出），不同的分配；
     *   2) + 3) sel2 ring 折返的两连拷：dst = scratch_ / scratch_ + first（后端 Alloc
     *      的独立缓冲），src = ring_surface_.va / + ringOffset（IOSurface 映射），
     *      不同的分配；
     *   4) sel2 0x410 记录镜像：dst = ring_surface_.va + rec_off，
     *      src = &out（调用方栈上结构），不同的分配。
     * 因此这里用 memcpy；若将来出现真正的自重叠拷贝，必须换成 memmove。 */
    if (n > 0u) {
        annexb::CopyFromUncached(dst, src, n);
    }
}

VOID AppleD5500Session::Log(const CHAR8 *msg)
{
    if (backend_.log != nullptr && msg != nullptr) {
        backend_.log(backend_.ctx, msg);
    }
}

VOID AppleD5500Session::Reset()
{
    ZeroBytes(pool_, sizeof(pool_));
    ZeroMappedSurface(&ring_surface_);
    ZeroBytes(param_sets_, sizeof(param_sets_));
    ZeroBytes(&params_, sizeof(params_));
    ZeroBytes(&sps_, sizeof(sps_));

    bridge_ = nullptr;
    ZeroBytes(&backend_, sizeof(backend_));

    state_ = d5500::D5500ClientState::kOpen;
    inited_ = false;
    session_open_ = false;
    session_id_ = 0u;
    width_ = 0u;
    height_ = 0u;
    coded_width_ = 0u;
    coded_height_ = 0u;
    codec_type_ = 0u;
    is_hevc_ = false;
    nal_len_size_ = static_cast<UINT8>(kD5500NalLenDefault);
    ring_size_ = 0u;
    record_count_ = 0u;
    param_sets_len_ = 0u;

    caller_scratch_ = nullptr;
    caller_scratch_cap_ = 0u;
    owned_scratch_ = nullptr;
    owned_scratch_cap_ = 0u;
    scratch_ = nullptr;
    scratch_cap_ = 0u;

    callback_ = 0u;
    callback_refcon_ = 0u;

    frames_decoded_ = 0u;
    decode_errors_ = 0u;
    active_pool_count_ = 0u;
    record_writes_ = 0u;
    ZeroBytes(&perf_, sizeof(perf_));
}

/* ================================================================== *
 * 0b. v143 逐阶段微秒 trace
 * ================================================================== *
 * now_us 为空时 NowUs() 恒 0、RecordFramePerf() 根本不会被调用 ⇒ 采样零开销，
 * perf_ 保持 Reset() 清出来的全 0。注入时钟后每个阶段只多两次 mrs + 一次减法。 */
UINT64 AppleD5500Session::NowUs()
{
    return (backend_.now_us != nullptr) ? backend_.now_us(backend_.ctx) : 0ull;
}

VOID AppleD5500Session::RecordFramePerf(UINT32 frame_index, UINT64 t0, UINT64 t1,
                                        UINT64 t_dec_start, UINT64 t2, UINT64 t3, UINT64 t4,
                                        BOOL did_map)
{
    const UINT32 annexb_us = ElapsedUs(t0, t1);
    const UINT32 map_us    = did_map ? ElapsedUs(t1, t_dec_start) : 0u;
    const UINT32 decode_us = ElapsedUs(t_dec_start, t2);
    const UINT32 copy_us   = ElapsedUs(t2, t3);
    const UINT32 dirty_us  = ElapsedUs(t3, t4);
    const UINT32 total_us  = ElapsedUs(t0, t4);

    ++perf_.frames;
    perf_.annexb_us_sum += annexb_us;
    if (annexb_us > perf_.annexb_us_max) perf_.annexb_us_max = annexb_us;
    perf_.decode_us_sum += decode_us;
    if (decode_us > perf_.decode_us_max) perf_.decode_us_max = decode_us;
    perf_.copy_us_sum += copy_us;
    if (copy_us > perf_.copy_us_max) perf_.copy_us_max = copy_us;
    perf_.dirty_us_sum += dirty_us;
    if (dirty_us > perf_.dirty_us_max) perf_.dirty_us_max = dirty_us;
    perf_.total_us_sum += total_us;
    if (total_us > perf_.total_us_max) perf_.total_us_max = total_us;
    if (did_map) {
        ++perf_.map_count;
        perf_.map_us_sum += map_us;
        if (map_us > perf_.map_us_max) perf_.map_us_max = map_us;
    }

    perf_.last_annexb_us = annexb_us;
    perf_.last_decode_us = decode_us;
    perf_.last_copy_us   = copy_us;
    perf_.last_dirty_us  = dirty_us;
    perf_.last_total_us  = total_us;
    perf_.last_map_us    = map_us;

    if (backend_.on_frame_perf != nullptr) {
        backend_.on_frame_perf(backend_.ctx, frame_index, annexb_us, decode_us, copy_us, dirty_us,
                               total_us);
    }
}

/* ================================================================== *
 * 1. Init / Teardown / 暂存区
 * ================================================================== */
INT32 AppleD5500Session::Init(SurfaceBridge *bridge, const D5500BackendOps &ops,
                               UINT8 *scratch, UINT32 scratch_cap)
{
    if (bridge == nullptr || !bridge->IsReady()) {
        return kD5500ErrInvalidArg;
    }
    if (ops.open_session == nullptr || ops.decode_frame == nullptr ||
        ops.release_frame == nullptr || ops.flush == nullptr ||
        ops.close_session == nullptr || ops.notify_async == nullptr) {
        return kD5500ErrInvalidArg;
    }
    if ((ops.alloc_scratch == nullptr) != (ops.free_scratch == nullptr)) {
        return kD5500ErrInvalidArg;
    }

    /* 重新 Init 时先归还上一轮自己申请（caller 提供的不归我们释放）。 */
    ReleaseScratch();
    Reset();

    bridge_ = bridge;
    backend_ = ops;
    caller_scratch_ = scratch;
    caller_scratch_cap_ = (scratch != nullptr) ? scratch_cap : 0u;
    scratch_ = caller_scratch_;
    scratch_cap_ = caller_scratch_cap_;
    inited_ = true;
    state_ = d5500::D5500ClientState::kOpen;
    return kD5500Ok;
}

VOID AppleD5500Session::ReleaseScratch()
{
    if (owned_scratch_ != nullptr && backend_.free_scratch != nullptr) {
        backend_.free_scratch(backend_.ctx, owned_scratch_, owned_scratch_cap_);
    }
    owned_scratch_ = nullptr;
    owned_scratch_cap_ = 0u;
    scratch_ = caller_scratch_;
    scratch_cap_ = caller_scratch_cap_;
}

INT32 AppleD5500Session::EnsureScratch(UINT32 need)
{
    if (need == 0u) {
        return kD5500ErrInvalidArg;
    }
    if (caller_scratch_ != nullptr && caller_scratch_cap_ >= need) {
        scratch_ = caller_scratch_;
        scratch_cap_ = caller_scratch_cap_;
        return kD5500Ok;
    }
    if (owned_scratch_ != nullptr && owned_scratch_cap_ >= need) {
        scratch_ = owned_scratch_;
        scratch_cap_ = owned_scratch_cap_;
        return kD5500Ok;
    }
    if (backend_.alloc_scratch == nullptr || backend_.free_scratch == nullptr) {
        return kD5500ErrNoMemory;
    }
    if (owned_scratch_ != nullptr) {
        backend_.free_scratch(backend_.ctx, owned_scratch_, owned_scratch_cap_);
        owned_scratch_ = nullptr;
        owned_scratch_cap_ = 0u;
    }
    UINT32 want = need;
    if (want > 0xFFFFFFFFu - kD5500ScratchGrow) {
        return kD5500ErrNoMemory;
    }
    want += kD5500ScratchGrow;
    UINT8 *p = backend_.alloc_scratch(backend_.ctx, want);
    if (p == nullptr) {
        scratch_ = caller_scratch_;
        scratch_cap_ = caller_scratch_cap_;
        return kD5500ErrNoMemory;
    }
    owned_scratch_ = p;
    owned_scratch_cap_ = want;
    scratch_ = p;
    scratch_cap_ = want;
    return kD5500Ok;
}

/* v152：释放一个池槽的零拷贝 SMMU 窗口。
 *
 * 铁律：**必须先于** bridge_->Unmap()（以及任何 IOSurface release）。那个窗口映射的是这块
 * IOSurface 的物理页；窗口还在时把 surface 的页还回系统，IRIS2 下一帧的 DMA 就会写进一块
 * 已经属于别人的内存 —— TLB 命中时不会有任何报错，只有随机花屏或别人的数据被改。
 *
 * 所有字段为 0（没映射过 / 已经解过）都是安全 no-op；unmap 钩子为空时同样 no-op
 * （只有 map 成功过的后端才可能留下 smmu_iova != 0）。smmu_tried 一并清零：这个槽下一次被
 * 重新规划时应当重新试一次，而不是继承上一次"试过但失败"的记忆。 */
VOID AppleD5500Session::UnmapPoolSlotSmmu(UINT32 slot)
{
    if (slot >= d5500::kMaxPoolSlots) {
        return;
    }
    MappedSurface &s = pool_[slot];
    if (s.smmu_iova != 0u && backend_.unmap_surface_iova != nullptr) {
        backend_.unmap_surface_iova(backend_.ctx, s.smmu_iova, s.smmu_pages);
    }
    s.smmu_iova = 0u;
    s.smmu_pages = 0u;
    s.smmu_bytes = 0u;
    s.smmu_coded_w = 0u;
    s.smmu_coded_h = 0u;
    s.smmu_tried = false;
}

VOID AppleD5500Session::UnmapAllPoolSlots()
{
    for (UINT32 i = 0; i < d5500::kMaxPoolSlots; ++i) {
        /* SMMU first: see UnmapPoolSlotSmmu's rule (the IOSurface pages go away below). */
        UnmapPoolSlotSmmu(i);
        if (pool_[i].valid) {
            if (bridge_ != nullptr) {
                bridge_->Unmap(&pool_[i]);
            } else {
                ZeroMappedSurface(&pool_[i]);
            }
        }
    }
    active_pool_count_ = 0u;
}

VOID AppleD5500Session::CloseBackendSession()
{
    if (session_open_ && backend_.close_session != nullptr) {
        backend_.close_session(backend_.ctx);
    }
    session_open_ = false;
}

VOID AppleD5500Session::Teardown()
{
    UnmapAllPoolSlots();
    CloseBackendSession();
    if (bridge_ != nullptr) {
        bridge_->Unmap(&ring_surface_);
    } else {
        ZeroMappedSurface(&ring_surface_);
    }
    ReleaseScratch();
    ZeroBytes(param_sets_, sizeof(param_sets_));
    ZeroBytes(&params_, sizeof(params_));
    ZeroBytes(&sps_, sizeof(sps_));
    param_sets_len_ = 0u;
    ring_size_ = 0u;
    record_count_ = 0u;
    /* v152: the coded geometry belongs to the session that just closed. A later sel0 fills it
     * again from its own SPS. */
    coded_width_ = 0u;
    coded_height_ = 0u;
    /* 保留 inited_/bridge_/backend_，让 Teardown 可以安全重复调用。 */
    state_ = d5500::D5500ClientState::kDestroyed;
}

/* ================================================================== *
 * 2. ring 几何
 * ================================================================== */
UINT32 AppleD5500Session::ComputeRingSize(UINT32 codec_type, UINT32 width, UINT32 height)
{
    if (width == 0u || height == 0u) {
        return 0u;
    }
    const UINT64 pixels = static_cast<UINT64>(width) * static_cast<UINT64>(height);
    if (pixels > 0xFFFFFFFFull) {
        return 0u;
    }
    /* spec §1.2（0x201880690-0x2018806e0）的分支条件是 `codec & ~1 == 2`，
     * 即 **avc1(2) 与 hvc1(3) 两种主格式共用**同一公式：
     *   W*H < 0x1FA400 ? 4*W*H : (2*W*H & ~3)，再 **下限** 到 1 MiB。
     * 其余（legacy 'h264'(0) / 'mp4v'(1)）才是 3*W*H。 */
    if ((codec_type & ~1u) != 2u) {
        const UINT64 r = 3ull * pixels;                 /* legacy / MPEG-4: 3*W*H */
        return (r > 0xFFFFFFFFull) ? 0u : static_cast<UINT32>(r);
    }
    /* avc1 / hvc1：W*H < 0x1FA400 ? 4*W*H : (2*W*H & ~3)，再 **下限** 到 1 MiB。
     *
     * v141：0x100000 是 H264H8.videodecoder 的**最小容量**，不是上限。v140 内核侧
     * 把它当 cap 截断成 1 MiB，而用户态 in->ringSize 是真实值：
     *   720x1280  -> 4*921600        = 0x384000 (3,686,400)
     *   1080x1920 -> (2*2073600)&~3  = 0x3F4800 (4,147,200)
     * 两者都对不上 ring_size_ ⇒ sel2 逐帧 -536870206 (kD5500ErrInvalidArg)。
     * 实测 ring_surf = page_align(formula + 0x10000)，与这两个值逐字节吻合
     * （0x394000 / 0x405000）。 */
    UINT64 r = (pixels < static_cast<UINT64>(kD5500HevcRingThreshold))
                   ? (4ull * pixels)
                   : ((2ull * pixels) & ~3ull);
    if (r < static_cast<UINT64>(kD5500RingFloorBytes)) {
        r = static_cast<UINT64>(kD5500RingFloorBytes);
    }
    if (r > static_cast<UINT64>(kD5500RingSanityCap)) {
        r = static_cast<UINT64>(kD5500RingSanityCap);
    }
    return static_cast<UINT32>(r);
}

UINT32 AppleD5500Session::RingRecordOffset(UINT32 frame_index) const
{
    /* v151：记录环 63 槽，**63 不是 2 的幂**，不能再写 & (count-1)。 */
    return ring_size_ + d5500::kRingRecordStride * RecordSlotFor(frame_index);
}

UINT32 AppleD5500Session::RecordSlotFor(UINT32 frame_index) const
{
    /* 未建 ring（record_count_ == 0）时槽号 0；正常路径恒 >= 16。 */
    return (record_count_ != 0u) ? (frame_index % record_count_) : 0u;
}

BOOL AppleD5500Session::pool_slot_mapped(UINT32 slot) const
{
    if (slot >= d5500::kMaxPoolSlots) {
        return false;
    }
    return pool_[slot].valid;
}

/* ================================================================== *
 * 3. 参数集：avcC/hvcC 或已有 Annex-B → 本类缓存的 Annex-B
 * ================================================================== */
BOOL AppleD5500Session::AppendParamSet(const UINT8 *payload, UINT32 len, UINT32 *out_off)
{
    if (payload == nullptr || out_off == nullptr || len == 0u) {
        return false;
    }
    if (param_sets_len_ > kD5500ParamSetCap ||
        len > kD5500ParamSetCap - param_sets_len_ ||
        kD5500ParamSetCap - param_sets_len_ - len < kMaxStartCode) {
        return false;
    }
    const UINT32 base = param_sets_len_;
    param_sets_[base + 0u] = 0u;
    param_sets_[base + 1u] = 0u;
    param_sets_[base + 2u] = 0u;
    param_sets_[base + 3u] = 1u;
    CopyBytes(param_sets_ + base + kMaxStartCode, payload, len);
    param_sets_len_ = base + kMaxStartCode + len;
    *out_off = base + kMaxStartCode;
    return true;
}

INT32 AppleD5500Session::BuildParamSets(const UINT8 *rec, UINT32 len, BOOL is_hevc)
{
    ZeroBytes(&params_, sizeof(params_));
    param_sets_len_ = 0u;
    params_.isHevc = is_hevc;
    params_.nalLengthSize = nal_len_size_;

    if (rec == nullptr || len == 0u) {
        return kD5500Ok;   /* 没有参数集：首帧只能靠码流自带（合法场景） */
    }
    if (annexb::StartsWithAnnexB(rec, len)) {
        /* Format A：真 Annex-B。只有它成功才算数：起始码探测对
         * `[4B len=1][NAL]` 这种长度前缀记录也会命中，所以失败后仍要落到 Format C。 */
        const INT32 arc = BuildParamSetsFromAnnexB(rec, len);
        if (arc == kD5500Ok) {
            return arc;
        }
        const INT32 lrc = BuildParamSetsFromLengthPrefixed(rec, len);
        if (lrc != kD5500Ok) {
            LogParamSetsHex(rec, len);
        }
        return lrc;
    }

    annexb::Status st;
    if (is_hevc) {
        annexb::HvcCInfo info;
        ZeroBytes(&info, sizeof(info));
        st = annexb::ParseHvcC(rec, len, &params_, &info);
    } else {
        annexb::AvcCInfo info;
        ZeroBytes(&info, sizeof(info));
        st = annexb::ParseAvcC(rec, len, &params_, &info);
    }
    if (st != annexb::kOk) {
        /* Format C：ring 里也可能是**裸长度前缀**的 [len][NAL]... 序列（用户态把
         * SPS/PPS 直接 memcpy 到 ringBase[0..init_bytes)，H264H8.videodecoder 对
         * 这条路径不做 avcC 封装）。用 ABI 权威的 nal_len_size_ 逐条走，严格
         * 边界检查；只要认出至少一个 VPS/SPS/PPS 就算成功。 */
        const INT32 lrc = BuildParamSetsFromLengthPrefixed(rec, len);
        if (lrc != kD5500Ok) {
            LogParamSetsHex(rec, len);
        }
        return lrc;
    }
    /* ABI 字段（sel0 +0x0C）是权威的 NAL 长度前缀宽度；配置记录里的同名字段只作
     * 交叉校验来源。两者冲突时以 ABI 为准（用户态正是把 ctx+0xe0c 传下来的）。 */
    params_.nalLengthSize = nal_len_size_;

    /* 把 NalRef 从 ring 里的配置记录搬进本对象的稳定缓存（ring 之后会被覆盖）。 */
    if (is_hevc) {
        for (UINT32 i = 0; i < params_.vpsCount; ++i) {
            const UINT8 *p = params_.vps[i].data;
            const UINT32 n = static_cast<UINT32>(params_.vps[i].size);
            UINT32 off = 0u;
            if (!AppendParamSet(p, n, &off)) {
                return kD5500ErrInvalidArg;
            }
            params_.vps[i].data = param_sets_ + off;
            params_.vps[i].size = static_cast<UINTN>(n);
        }
    }
    for (UINT32 i = 0; i < params_.spsCount; ++i) {
        const UINT8 *p = params_.sps[i].data;
        const UINT32 n = static_cast<UINT32>(params_.sps[i].size);
        UINT32 off = 0u;
        if (!AppendParamSet(p, n, &off)) {
            return kD5500ErrInvalidArg;
        }
        params_.sps[i].data = param_sets_ + off;
        params_.sps[i].size = static_cast<UINTN>(n);
    }
    for (UINT32 i = 0; i < params_.ppsCount; ++i) {
        const UINT8 *p = params_.pps[i].data;
        const UINT32 n = static_cast<UINT32>(params_.pps[i].size);
        UINT32 off = 0u;
        if (!AppendParamSet(p, n, &off)) {
            return kD5500ErrInvalidArg;
        }
        params_.pps[i].data = param_sets_ + off;
        params_.pps[i].size = static_cast<UINTN>(n);
    }
    return kD5500Ok;
}

INT32 AppleD5500Session::BuildParamSetsFromLengthPrefixed(const UINT8 *rec, UINT32 len)
{
    ZeroBytes(&params_, sizeof(params_));
    param_sets_len_ = 0u;
    params_.isHevc = is_hevc_;
    params_.nalLengthSize = nal_len_size_;

    const UINT32 prefix = static_cast<UINT32>(nal_len_size_);
    BOOL any = false;
    UINT32 off = 0u;
    while (off + prefix <= len) {
        UINT32 nal_len = 0u;
        for (UINT32 k = 0u; k < prefix; ++k) {
            nal_len = (nal_len << 8) | static_cast<UINT32>(rec[off + k]);
        }
        off += prefix;
        if (nal_len == 0u || nal_len > len - off) {
            break;   /* 截断/损坏：已收集到的参数集仍然可用 */
        }
        const UINT8 type = annexb::NalTypeFromHeader(is_hevc_, rec[off]);
        if (annexb::NalIsParameterSet(is_hevc_, type)) {
            UINT32 dst_off = 0u;
            if (!AppendParamSet(rec + off, nal_len, &dst_off)) {
                return kD5500ErrInvalidArg;
            }
            annexb::NalRef *dst = nullptr;
            if (is_hevc_) {
                if (type == annexb::kHevcNalVps && params_.vpsCount < annexb::kMaxVps) {
                    dst = &params_.vps[params_.vpsCount++];
                } else if (type == annexb::kHevcNalSps && params_.spsCount < annexb::kMaxSps) {
                    dst = &params_.sps[params_.spsCount++];
                } else if (type == annexb::kHevcNalPps && params_.ppsCount < annexb::kMaxPps) {
                    dst = &params_.pps[params_.ppsCount++];
                }
            } else {
                if (type == annexb::kAvcNalSps && params_.spsCount < annexb::kMaxSps) {
                    dst = &params_.sps[params_.spsCount++];
                } else if (type == annexb::kAvcNalPps && params_.ppsCount < annexb::kMaxPps) {
                    dst = &params_.pps[params_.ppsCount++];
                }
            }
            if (dst != nullptr) {
                dst->data = param_sets_ + dst_off;
                dst->size = static_cast<UINTN>(nal_len);
                any = true;
            }
        }
        off += nal_len;
    }
    return any ? kD5500Ok : kD5500ErrInvalidArg;
}

VOID AppleD5500Session::LogParamSetsHex(const UINT8 *rec, UINT32 len)
{
    CHAR8 buf[160];
    CHAR8 *p = buf;
    p = AppendText(p, "AppleD5500: param parse failed len=");
    p = AppendU32(p, len);
    p = AppendText(p, " codec=");
    p = AppendU32(p, codec_type_);
    p = AppendText(p, " hex=");
    const UINT32 n = (len < 16u) ? len : 16u;
    for (UINT32 i = 0u; i < n; ++i) {
        p = AppendHex2(p, static_cast<UINT32>(rec[i]));
        if (i + 1u < n) {
            *p = ' ';
            ++p;
        }
    }
    *p = 0;
    Log(buf);
}

VOID AppleD5500Session::LogRingGeometry(UINT32 ring_id, UINT32 surf_size, UINT32 ring_size,
                                        UINT32 codec, UINT32 init_bytes, UINT32 nal_len)
{
    CHAR8 buf[192];
    CHAR8 *p = buf;
    p = AppendText(p, "AppleD5500: sel0 ring_id=");
    p = AppendU32(p, ring_id);
    p = AppendText(p, " ring_surf_size=");
    p = AppendU32(p, surf_size);
    p = AppendText(p, " ring_size=");
    p = AppendU32(p, ring_size);
    p = AppendText(p, " codec=");
    p = AppendU32(p, codec);
    p = AppendText(p, " init=");
    p = AppendU32(p, init_bytes);
    p = AppendText(p, " nal=");
    p = AppendU32(p, nal_len);
    *p = 0;
    Log(buf);
}

/* ================================================================== *
 * 5b. v144 sel0 的 SPS 诊断行 + 失败收口
 * ================================================================== *
 * 三行日志都只用本文件里 freestanding 的 AppendText/AppendU32/AppendI32 拼串：
 * sel0 在早期启动路径上，不能依赖 printf / 标准库字符串，也不能因为一条日志引入静态
 * 构造器。缓冲区是栈上的定长数组（192 B > 最长一行的 ~85 B）。 */
VOID AppleD5500Session::LogSpsParseFailed(UINT32 codec, UINT32 len)
{
    CHAR8 buf[192];
    CHAR8 *p = buf;
    p = AppendText(p, "[vid] d5500 sel0 sps parse failed codec=");
    p = AppendU32(p, codec);
    p = AppendText(p, " len=");
    p = AppendU32(p, len);
    p = AppendText(p, " -> 0x136");
    *p = 0;
    Log(buf);
}

VOID AppleD5500Session::LogSpsRejected(UINT32 codec, INT32 admit, const ParsedSps &sps)
{
    CHAR8 buf[192];
    CHAR8 *p = buf;
    p = AppendText(p, "[vid] d5500 sel0 reject codec=");
    p = AppendU32(p, codec);
    p = AppendText(p, " admit=");
    p = AppendI32(p, admit);
    p = AppendText(p, " chroma=");
    p = AppendU32(p, sps.chroma_format_idc);
    p = AppendText(p, " bd=");
    p = AppendU32(p, sps.bit_depth_luma_minus8);
    *p = '/';
    ++p;
    p = AppendU32(p, sps.bit_depth_chroma_minus8);
    *p = ' ';
    ++p;
    p = AppendU32(p, sps.coded_width);
    *p = 'x';
    ++p;
    p = AppendU32(p, sps.coded_height);
    p = AppendText(p, " intl=");
    p = AppendU32(p, (sps.interlaced != false) ? 1u : 0u);
    p = AppendText(p, " -> 0x136");
    *p = 0;
    Log(buf);
}

VOID AppleD5500Session::LogSpsAccepted(UINT32 codec, const ParsedSps &sps)
{
    CHAR8 buf[192];
    CHAR8 *p = buf;
    p = AppendText(p, "[vid] d5500 sel0 sps codec=");
    p = AppendU32(p, codec);
    p = AppendText(p, " chroma=");
    p = AppendU32(p, sps.chroma_format_idc);
    p = AppendText(p, " bd=");
    p = AppendU32(p, sps.bit_depth_luma_minus8);
    *p = ' ';
    ++p;
    p = AppendU32(p, sps.coded_width);
    *p = 'x';
    ++p;
    p = AppendU32(p, sps.coded_height);
    p = AppendText(p, "->");
    p = AppendU32(p, sps.display_width);
    *p = 'x';
    ++p;
    p = AppendU32(p, sps.display_height);
    p = AppendText(p, " crop=");
    p = AppendU32(p, sps.crop_flag);
    *p = '(';
    ++p;
    p = AppendU32(p, sps.crop_left);
    *p = ',';
    ++p;
    p = AppendU32(p, sps.crop_right);
    *p = ',';
    ++p;
    p = AppendU32(p, sps.crop_top);
    *p = ',';
    ++p;
    p = AppendU32(p, sps.crop_bottom);
    *p = ')';
    ++p;
    p = AppendText(p, " fr=");
    p = AppendU32(p, sps.video_full_range_flag);
    *p = 0;
    Log(buf);
}

INT32 AppleD5500Session::FailCreateDecodeDevice(INT32 rc)
{
    /* 一处收口，三条不变量：
     *   1) ring surface 一定解映射（Unmap 会把 ring_surface_ 整块归零，等价于
     *      曾经设想过的 ring_mapped_ = false —— 本类没有独立标志位，valid 就是它）；
     *   2) 本轮缓存的参数集/SPS/ring 尺寸全部清掉，下一次 sel0 从干净状态重来；
     *   3) 状态**保持** kCallbackSet（绝不进 kDeviceCreated），于是 iPadOS 可以
     *      用同一个连接重试，或者在 0x136 上直接退回 CPU 软解。 */
    if (bridge_ != nullptr) {
        bridge_->Unmap(&ring_surface_);
    } else {
        ZeroMappedSurface(&ring_surface_);
    }
    CloseBackendSession();
    ZeroBytes(param_sets_, sizeof(param_sets_));
    ZeroBytes(&params_, sizeof(params_));
    ZeroBytes(&sps_, sizeof(sps_));
    param_sets_len_ = 0u;
    ring_size_ = 0u;
    session_id_ = 0u;
    state_ = d5500::D5500ClientState::kCallbackSet;
    return rc;
}

INT32 AppleD5500Session::BuildParamSetsFromAnnexB(const UINT8 *data, UINT32 len)
{
    ZeroBytes(&params_, sizeof(params_));
    param_sets_len_ = 0u;
    params_.isHevc = is_hevc_;
    params_.nalLengthSize = nal_len_size_;

    UINT32 i = 0u;
    BOOL any = false;
    while (i + 3u <= len) {
        if (!(data[i] == 0u && data[i + 1u] == 0u && data[i + 2u] == 1u)) {
            ++i;
            continue;
        }
        const UINT32 payload = i + 3u;
        UINT32 j = payload;
        while (j + 3u <= len) {
            if (data[j] == 0u && data[j + 1u] == 0u && data[j + 2u] == 1u) {
                break;
            }
            ++j;
        }
        UINT32 end = (j + 3u <= len) ? j : len;
        /* 4 字节起始码的前导 0 会被算进 NAL 尾部，按 Annex-B 语义修剪。 */
        while (end > payload && data[end - 1u] == 0u) {
            --end;
        }
        if (end > payload) {
            const UINT8 type = annexb::NalTypeFromHeader(is_hevc_, data[payload]);
            if (annexb::NalIsParameterSet(is_hevc_, type)) {
                UINT32 off = 0u;
                if (!AppendParamSet(data + payload, end - payload, &off)) {
                    return kD5500ErrInvalidArg;
                }
                annexb::NalRef *dst = nullptr;
                if (is_hevc_) {
                    if (type == annexb::kHevcNalVps && params_.vpsCount < annexb::kMaxVps) {
                        dst = &params_.vps[params_.vpsCount++];
                    } else if (type == annexb::kHevcNalSps && params_.spsCount < annexb::kMaxSps) {
                        dst = &params_.sps[params_.spsCount++];
                    } else if (type == annexb::kHevcNalPps && params_.ppsCount < annexb::kMaxPps) {
                        dst = &params_.pps[params_.ppsCount++];
                    }
                } else {
                    if (type == annexb::kAvcNalSps && params_.spsCount < annexb::kMaxSps) {
                        dst = &params_.sps[params_.spsCount++];
                    } else if (type == annexb::kAvcNalPps && params_.ppsCount < annexb::kMaxPps) {
                        dst = &params_.pps[params_.ppsCount++];
                    }
                }
                if (dst != nullptr) {
                    dst->data = param_sets_ + off;
                    dst->size = static_cast<UINTN>(end - payload);
                    any = true;
                }
            }
        }
        i = (j + 3u <= len) ? j : len;
    }
    return any ? kD5500Ok : kD5500ErrInvalidArg;
}

/* ================================================================== *
 * 4. sel7 SetCallback
 * ================================================================== */
INT32 AppleD5500Session::HandleSetCallback(const d5500::SetCallbackIn *in, UINT32 in_size,
                                           d5500::SetCallbackOut *out, UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    /* kext 0x6363584：structureOutput == NULL 直接 kIOReturnError。 */
    if (out == nullptr || out_size < sizeof(d5500::SetCallbackOut)) {
        return kD5500ErrError;
    }
    if (in == nullptr || in_size < sizeof(d5500::SetCallbackIn)) {
        return kD5500ErrInvalidArg;
    }
    if (state_ != d5500::D5500ClientState::kOpen) {
        Log("AppleD5500: SetCallback state is not ready");
        return kD5500ErrNotReady;
    }
    if (in->callback == 0u || in->refCon == 0u) {
        return kD5500ErrInvalidArg;
    }
    callback_ = in->callback;
    callback_refcon_ = in->refCon;
    out->status = 0u;
    state_ = d5500::D5500ClientState::kCallbackSet;
    return kD5500Ok;
}

/* ================================================================== *
 * 5. sel0 CreateDecodeDevice
 * ================================================================== */
INT32 AppleD5500Session::HandleCreateDecodeDevice(const d5500::CreateDecodeDeviceIn *in,
                                                  UINT32 in_size,
                                                  d5500::CreateDecodeDeviceOut *out,
                                                  UINT32 out_size, VOID *client_task)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (state_ != d5500::D5500ClientState::kCallbackSet) {
        Log("AppleD5500: CreateDecodeDevice state is not ready");
        return kD5500ErrNotReady;
    }
    if (in == nullptr || in_size < sizeof(d5500::CreateDecodeDeviceIn)) {
        return kD5500ErrInvalidArg;
    }
    if (out == nullptr || out_size < sizeof(d5500::CreateDecodeDeviceOut)) {
        return kD5500ErrInvalidArg;
    }
    if (in->ringSurfaceId == 0u || in->width == 0u || in->heightAligned16 == 0u) {
        return kD5500ErrInvalidArg;
    }
    /* v140：只有 'avc1'(2) / 'hvc1'(3) 能进 kext 的 decoder switch；
     * 'h264'(0)、'mp4v'(1) 与 >= 4 全部落到 default（0x6363a6c）→ 0x136。 */
    if (!d5500::CodecIsSupported(static_cast<UINT32>(in->codecType))) {
        Log("AppleD5500: sel0 unsupported codec type (expected avc1=2 or hvc1=3)");
        return kD5500AbiUnsupportedDrm;
    }

    const BOOL is_hevc = d5500::CodecIsHevc(static_cast<UINT32>(in->codecType));
    UINT32 nal_len = static_cast<UINT32>(in->nalLengthSize);
    if (nal_len == 0u) {
        nal_len = (in->streamInitBytesAndNalLen >> 24) & 0xFFu;
    }
    if (nal_len == 0u) {
        nal_len = kD5500NalLenDefault;
    }
    if (nal_len != 1u && nal_len != 2u && nal_len != 4u) {
        return kD5500ErrInvalidArg;   /* 3 字节长度前缀规范不支持（与转换器一致） */
    }

    UINT32 ring_size = ComputeRingSize(static_cast<UINT32>(in->codecType),
                                       in->width, in->heightAligned16);
    if (ring_size == 0u) {
        return kD5500ErrInvalidArg;
    }

    const INT32 mrc = bridge_->MapById(in->ringSurfaceId, client_task, &ring_surface_);
    if (mrc != kSurfaceOk || !ring_surface_.valid || ring_surface_.va == nullptr) {
        ZeroMappedSurface(&ring_surface_);
        return (mrc != kSurfaceOk) ? mrc : kD5500ErrError;
    }

    /* 用户态分配 = page_align(ringSize + 0x10000)；公式值优先。装不下时回退到
     * surfaceSize - 0x10000（page 对齐带来的余量，仍保留固定 64 KiB 记录区）。 */
    if (ring_surface_.size < ring_size + kD5500RingRecordReserve) {
        if (ring_surface_.size <= kD5500RingRecordReserve) {
            return FailCreateDecodeDevice(kD5500ErrNoSpace);
        }
        ring_size = ring_surface_.size - kD5500RingRecordReserve;
    }

    const UINT32 init_bytes = in->streamInitBytesAndNalLen & 0x00FFFFFFu;
    /* v151：记录槽数按尾部实际预留动态取（真机 0x10000 → 63 槽），
     * 只要还有历史下限 16 槽就接受；绝不写越 surface 尾部。 */
    const UINT32 record_slots = RecordCountForRing(ring_surface_.size, ring_size);
    if (init_bytes > ring_size || record_slots < kD5500MinRecordCount) {
        return FailCreateDecodeDevice(kD5500ErrInvalidArg);
    }

    width_ = in->width;
    height_ = in->heightAligned16;
    codec_type_ = static_cast<UINT32>(in->codecType);
    is_hevc_ = is_hevc;
    nal_len_size_ = static_cast<UINT8>(nal_len);
    ring_size_ = ring_size;
    record_count_ = record_slots;

    LogRingGeometry(in->ringSurfaceId, ring_surface_.size, ring_size,
                    static_cast<UINT32>(in->codecType), init_bytes, nal_len);

    const INT32 prc = BuildParamSets(ring_surface_.va, init_bytes, is_hevc);
    if (prc != kD5500Ok) {
        return FailCreateDecodeDevice(prc);
    }

    /* ---- v144：SPS → 能力门禁（fail-closed）--------------------------------
     * 21H461 的 kext 只按 codec 分三类（2/3），几何/chroma/位深全靠
     * `CreateDecodeDeviceOut` 的 `+0x10..+0x43` 带下去。v143 现场把这 0x34 字节
     * 全留 0，解码器就把 `chroma_format_idc` 读成 0（4:0:0），于是给 IOSurface
     * 分配 `'L008'` 而不是 `'420v'`。所以这里必须先解 SPS、再按能力表准入：
     *   - 解不出（没有参数集/截断/非法值）→ 0x136，**不填 out**；
     *   - 能力表不认（4:2:2、10-bit、场编码、超尺寸 …）→ 0x136，**不填 out**；
     * 两条都把 ring surface 干净解映射并保持 kCallbackSet，iPadOS VideoToolbox
     * 于是优雅退回 CPU 软解，而不是拿着全零的 out 分配一个单色 L008 面。 */
    const UINT32 sps_len = (params_.spsCount > 0u && params_.sps[0].data != nullptr)
                               ? static_cast<UINT32>(params_.sps[0].size)
                               : 0u;
    ParsedSps sps;
    ZeroBytes(&sps, sizeof(sps));
    if (sps_len == 0u ||
        !ParseSpsForCodec(codec_type_, params_.sps[0].data, static_cast<SIZE_T>(sps_len), &sps)) {
        LogSpsParseFailed(codec_type_, sps_len);
        return FailCreateDecodeDevice(kD5500AbiUnsupportedDrm);
    }
    const AdmitStatus admit = AdmitStream(codec_type_, sps);
    if (admit != kAdmitOk) {
        LogSpsRejected(codec_type_, static_cast<INT32>(admit), sps);
        return FailCreateDecodeDevice(kD5500AbiUnsupportedDrm);
    }
    /* 准入通过的产品线：SPS 留在 session 上（诊断/日志用），失败时由
     * FailCreateDecodeDevice 整块清零。 */
    sps_ = sps;

    /* v152：固件会话必须按 SPS 的**未裁剪 coded 几何**开，而不是对外报的显示几何。
     * 9 号机 4K30 HEVC 的首帧 570 ms / 首帧后重建就出在这里：SPS 是 3840x2176（可见 2160，
     * 底部裁 16 行），拿 2160 开会话时固件按 2160 规划 OPB，第一帧的 SEQ_CHANGED 又把整套
     * 缓冲重排了一遍。`out` / `sps_` 仍报显示尺寸，只有 open_session 的这一对参数用 coded。 */
    coded_width_ = (sps.coded_width != 0u) ? sps.coded_width : width_;
    coded_height_ = (sps.coded_height != 0u) ? sps.coded_height : height_;

    UINT32 sid = 0u;
    const INT32 orc =
        backend_.open_session(backend_.ctx, codec_type_, coded_width_, coded_height_, &sid);
    if (orc != kD5500Ok) {
        return FailCreateDecodeDevice(orc);
    }
    session_id_ = sid;
    session_open_ = true;

    ZeroBytes(out, sizeof(*out));
    out->field_000 = !is_hevc
                         ? ((width_ < kWidthLargeH264) ? kDpbCountH264Small : kDpbCountH264Large)
                         : kDpbCountHevc;
    out->sessionId = session_id_;
    /* `+0x00/+0x04/+0x08/+0x0C` 已按 ABI 写好（sessionId 在 +0x08），这里只补真实
     * SPS 的 `+0x10..+0x44`；Fill... 明确不碰 `+0x00..+0x0F`。 */
    FillCreateDecodeDeviceOutFromSps(sps_, out);
    LogSpsAccepted(codec_type_, sps_);
    state_ = d5500::D5500ClientState::kDeviceCreated;
    return kD5500Ok;
}

/* ================================================================== *
 * 6. sel3 / sel4 像素缓冲池
 * ================================================================== */
INT32 AppleD5500Session::HandleMapPixelBuffer(const d5500::MapPixelBufferIn *in,
                                              UINT32 in_size,
                                              d5500::MapPixelBufferOut *out,
                                              UINT32 out_size, VOID *client_task)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (out == nullptr || out_size < sizeof(d5500::MapPixelBufferOut)) {
        return kD5500ErrInvalidArg;
    }
    out->status = 0u;
    if (state_ != d5500::D5500ClientState::kDeviceCreated) {
        out->status = kD5500AbiNoDecoder;
        Log("AppleD5500: MapPixelBuffer state is not ready");
        return kD5500ErrNotReady;
    }
    if (in == nullptr || in_size < sizeof(d5500::MapPixelBufferIn)) {
        return kD5500ErrInvalidArg;
    }
    if (!d5500::AbiSlotIsValid(in->slot)) {
        out->status = kD5500AbiInvalidSlot;
        return kD5500AbiInvalidSlot;
    }
    /* v149：同一 slot 重发**同一个** surface_id 必须复用已建立的内核映射。
     * v148b 真机：4K60 HEVC 前 2 秒 copy=38~40ms。用户态 BufferPool 每帧都把同一个
     * 槽重新 Map 一遍，旧逻辑"无条件先 Unmap 再 MapById"于是每帧拆掉刚刚预热好的
     * IOSurface 内核映射，下一帧首次写入又触发整段缺页（~3000 次页表异常）。
     * 复用判据只用 surface_id：IOSurface 的 id 在对象存活期内唯一，且几何
     * （width/height/pixel_format）对同一个 IOSurface 对象不可变（无法 resize，
     * 重新分配必然是新 id），所以 id 相同即"同一张 surface"，无需再比对几何 ——
     * 比对反而要重新 lock+query_geometry，等于把省下的开销又花回去。
     * 复用不动 active_pool_count_（旧路径 Unmap 一次 --、Map 一次 ++，净 0）。
     * 未映射（valid == false）或 id 变了时，照旧先 Unmap 旧映射再 MapById。 */
    if (pool_[in->slot].valid && pool_[in->slot].surface_id == in->ioSurfaceId) {
        out->status = 0u;
        return kD5500Ok;
    }
    /* 同槽换 surface：先解旧映射，避免 surface 泄漏（用户态 BufferPool 会重发同一槽）。 */
    if (pool_[in->slot].valid) {
        /* v152：旧槽的 SMMU 窗口映射的是**旧** surface 的页，必须在它解映射之前放掉。
         * 同一 surface_id 的复用走上面的短路，不会到这里，所以热 surface 的 IOVA 保持不动。 */
        UnmapPoolSlotSmmu(in->slot);
        bridge_->Unmap(&pool_[in->slot]);
        if (active_pool_count_ > 0u) {
            --active_pool_count_;
        }
    }
    const INT32 rc = bridge_->MapById(in->ioSurfaceId, client_task, &pool_[in->slot]);
    if (rc != kSurfaceOk || !pool_[in->slot].valid) {
        ZeroMappedSurface(&pool_[in->slot]);
        return (rc != kSurfaceOk) ? rc : kD5500ErrError;
    }
    ++active_pool_count_;
    out->status = 0u;
    return kD5500Ok;
}

INT32 AppleD5500Session::HandleUnmapPixelBuffer(const d5500::UnmapPixelBufferIn *in,
                                                UINT32 in_size,
                                                d5500::UnmapPixelBufferOut *out,
                                                UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (out == nullptr || out_size < sizeof(d5500::UnmapPixelBufferOut)) {
        return kD5500ErrInvalidArg;
    }
    out->status = 0u;
    if (state_ != d5500::D5500ClientState::kDeviceCreated) {
        out->status = kD5500AbiNoDecoder;
        return kD5500ErrNotReady;
    }
    if (in == nullptr || in_size < sizeof(d5500::UnmapPixelBufferIn)) {
        return kD5500ErrInvalidArg;
    }
    if (!d5500::AbiSlotIsValid(in->slot)) {
        out->status = kD5500AbiInvalidSlot;
        return kD5500AbiInvalidSlot;
    }
    if (pool_[in->slot].valid) {
        /* v152：SMMU 窗口先走（它映射的是这块 surface 的物理页，见 UnmapPoolSlotSmmu）。 */
        UnmapPoolSlotSmmu(in->slot);
        bridge_->Unmap(&pool_[in->slot]);
        if (active_pool_count_ > 0u) {
            --active_pool_count_;
        }
    }
    out->status = 0u;
    return kD5500Ok;
}

/* ================================================================== *
 * 7. sel2 DecodeFrame
 * ================================================================== */
VOID AppleD5500Session::FillDecodeRecord(d5500::DecodeFrameOut *out,
                                         const d5500::DecodeFrameIn *in)
{
    out->secondaryBufferCount = 0u;
    out->pixelBufferCount = 1u;
    out->error = 0u;
    out->decryptError = 0u;
    out->frameIndexEcho = in->frameIndex;
    out->displayBufferId = in->pixelBufferId;
    out->pixelBufferId2Echo = in->pixelBufferId2;
    out->ringOffset = in->ringOffset;
    out->ringBytes = static_cast<INT32>(in->bitstreamSize);
    /* kext 把 ctx+0x15c[] 的 u16 槽号数组 strh 到 +0x08（本帧主槽），
     * 副槽表在 +0x48。结构体里这块是 reserved_008[0x80]，按 u16 视图写。 */
    UINT16 *primary = reinterpret_cast<UINT16 *>(out->reserved_008);
    primary[0] = static_cast<UINT16>(in->pixelBufferId);
    /* pictureDescriptor（+0xA8..0x408）保持 0：M2 无画面描述可填（spec §6）。 */
}

BOOL AppleD5500Session::MirrorDecodeRecord(const d5500::DecodeFrameOut *out, UINT32 frame_index)
{
    if (out == nullptr || ring_surface_.va == nullptr || !ring_surface_.valid) {
        return false;
    }
    const UINT32 rec_off = RingRecordOffset(frame_index);
    if (ring_surface_.size < rec_off ||
        ring_surface_.size - rec_off < static_cast<UINT32>(sizeof(d5500::DecodeFrameOut))) {
        return false;
    }
    UINT8 *rec = ring_surface_.va + rec_off;
    CopyBytes(rec, reinterpret_cast<const UINT8 *>(out), sizeof(d5500::DecodeFrameOut));
    if (backend_.cache_clean != nullptr) {
        backend_.cache_clean(backend_.ctx, rec,
                             static_cast<UINT32>(sizeof(d5500::DecodeFrameOut)));
    }
    bridge_->MarkDirty(&ring_surface_);
    ++record_writes_;
    return true;
}

VOID AppleD5500Session::EmitDecodeErrorRecord(d5500::DecodeFrameOut *out,
                                              const d5500::DecodeFrameIn *in,
                                              UINT32 err_code)
{
    /* FillDecodeRecord 会先把 error 清 0，所以顺序必须是"先回显、再落错误码"。 */
    FillDecodeRecord(out, in);
    out->error = err_code;
    /* 失败帧同样要有 0x410 镜像 + 异步回调（args[2] = 记录槽，status = err_code）：
     * 客户端在 AppleD5500DecodeFrameResponse 里按 rec+0x88(error) /
     * rec+0x06/0x08(像素缓冲槽) / rec+0x9C/0xA0(ring) 释放这一帧，并推进
     * lastFrameEmitted。旧实现失败时只写 out->error 就返回，客户端永远收不到
     * 这一帧的回调 ⇒ ring 槽与像素缓冲都不回收，8/9 号 4K30 上就是逐步卡死。 */
    (VOID)MirrorDecodeRecord(out, in->frameIndex);
    backend_.notify_async(backend_.ctx, static_cast<UINT64>(in->frameIndex),
                          static_cast<UINT64>(err_code),
                          static_cast<UINT64>(RecordSlotFor(in->frameIndex)));
}

INT32 AppleD5500Session::HandleDecodeFrame(const d5500::DecodeFrameIn *in, UINT32 in_size,
                                           d5500::DecodeFrameOut *out, UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (out == nullptr || out_size < sizeof(d5500::DecodeFrameOut)) {
        return kD5500ErrInvalidArg;
    }
    ZeroBytes(out, sizeof(*out));

    if (state_ != d5500::D5500ClientState::kDeviceCreated) {
        out->error = kD5500AbiNoDecoder;
        ++decode_errors_;
        Log("AppleD5500: DecodeFrame state is not ready");
        return kD5500ErrNotReady;
    }
    if (in == nullptr || in_size < sizeof(d5500::DecodeFrameIn)) {
        return kD5500ErrInvalidArg;
    }
    /* H.264 + DRM：kext 置 0x136（"unsupported drm codec type"）。 */
    if (!is_hevc_ && in->drmFlags != 0u) {
        out->error = kD5500AbiUnsupportedDrm;
        ++decode_errors_;
        return kD5500AbiUnsupportedDrm;
    }
    if (in->enableIOFenceMode > 1u) {
        /* kext: cmp #2 / "bad enableIOFenceMode %d" → 直接拒帧。 */
        ++decode_errors_;
        return kD5500ErrInvalidArg;
    }
    if (!d5500::AbiSlotIsValid(in->pixelBufferId)) {
        out->error = kD5500AbiInvalidSlot;
        ++decode_errors_;
        return kD5500AbiInvalidSlot;
    }
    if (!pool_[in->pixelBufferId].valid) {
        out->error = kD5500AbiNoDecoder;
        ++decode_errors_;
        return kD5500AbiNoDecoder;
    }

    if (ring_surface_.va == nullptr || !ring_surface_.valid) {
        out->error = kD5500AbiNoDecoder;
        ++decode_errors_;
        return kD5500ErrNotReady;
    }
    /* v141：用户态的 in->ringSize 是**权威**容量。sel0 的公式只保证 kext 自己算出的
     * 记录区放得下；真实 v140 上用户态报 3,686,400 (720x1280) / 4,147,200 (1080x1920)。
     * 旧代码要求它逐字节等于 kext 公式值，一旦不同就逐帧拒成 -536870206。
     * 现在先验证 surface 里除 "in->ringSize" 外还装得下**历史下限** 16×0x410
     * 记录区：装得下就采纳用户态容量（记录区基址随之前移），装不下才保留 ABI 拒绝。
     * v151：采纳后记录槽数按尾部长动态重算 min(63, tail/0x410)（真机恒 63），
     * 与 sel0 用同一套边界，不再因为 63 槽而误拒既有 surface。
     * 采纳后 ring_size_ == in->ringSize，下一帧不会再进这个分支 ⇒ 日志天然只记录一次。 */
    if (in->ringSize != 0u && in->ringSize != ring_size_) {
        const UINT32 slots = RecordCountForRing(ring_surface_.size, in->ringSize);
        if (ring_surface_.size >= in->ringSize && slots >= kD5500MinRecordCount) {
            CHAR8 buf[128];
            CHAR8 *p = buf;
            p = AppendText(p, "AppleD5500: sel2 adopted userspace ringSize=");
            p = AppendU32(p, in->ringSize);
            p = AppendText(p, " (kext ring_size=");
            p = AppendU32(p, ring_size_);
            p = AppendText(p, " slots=");
            p = AppendU32(p, slots);
            p = AppendText(p, " ring_surf=");
            p = AppendU32(p, ring_surface_.size);
            p = AppendText(p, ")");
            *p = 0;
            Log(buf);
            ring_size_ = in->ringSize;
            record_count_ = slots;
        } else {
            CHAR8 buf[128];
            CHAR8 *p = buf;
            p = AppendText(p, "AppleD5500: sel2 ringSize=");
            p = AppendU32(p, in->ringSize);
            p = AppendText(p, " does not fit ring_surf=");
            p = AppendU32(p, ring_surface_.size);
            p = AppendText(p, " (needs >= 16 x 0x410 record area)");
            *p = 0;
            Log(buf);
            ++decode_errors_;
            return kD5500ErrInvalidArg;
        }
    }
    /* 采纳必须发生在容量校验**之前**：bs/ringOffset 都要按用户态报的容量判断。 */
    const UINT32 bs = in->bitstreamSize;
    if (bs == 0u || bs > ring_size_ || in->ringOffset >= ring_size_) {
        CHAR8 buf[96];
        CHAR8 *p = buf;
        p = AppendText(p, "AppleD5500: sel2 bad ring view bs=");
        p = AppendU32(p, bs);
        p = AppendText(p, " off=");
        p = AppendU32(p, in->ringOffset);
        p = AppendText(p, " ring_size=");
        p = AppendU32(p, ring_size_);
        *p = 0;
        Log(buf);
        ++decode_errors_;
        return kD5500ErrInvalidArg;
    }

    /* v143：逐阶段微秒 trace 的起点。放在所有“快速校验”之后 —— 被拒的帧不进 perf_，
     * 只有真正干活的帧才计入平均值；perf_on 为假时下面五次采样全部省掉（零开销）。 */
    /* true/false, not TRUE/FALSE: this TU is also compiled by the host gate, where types.h is the
     * only header and the SDK's boolean spellings do not exist. */
    const BOOL perf_on = (backend_.now_us != nullptr) ? true : false;
    const UINT64 t0 = perf_on ? NowUs() : 0ull;

    /* ring 是环：一帧可以跨过尾部折返。折返时先拼进暂存区。 */
    const UINT32 first = ring_size_ - in->ringOffset;
    const BOOL wraps = (bs > first);

    /* 暂存区上界：参数集前缀 + 最坏 NAL 转换膨胀（每个 NAL 最多 4 字节起始码，
     * 长度前缀最小 1 字节 ⇒ nalCount ≤ bs/2，out ≤ param + bs + 3*nalCount）。 */
    const UINT32 nal_max = bs / (1u + static_cast<UINT32>(nal_len_size_)) + 1u;
    UINT64 need64 = static_cast<UINT64>(param_sets_len_) +
                    static_cast<UINT64>(bs) +
                    3ull * static_cast<UINT64>(nal_max) + 16ull;
    if (wraps) {
        need64 += static_cast<UINT64>(bs);
    }
    if (need64 > 0x7FFFFFFFull) {
        out->error = kD5500CoreErrScratch;
        ++decode_errors_;
        return kD5500ErrNoSpace;
    }
    const INT32 src_rc = EnsureScratch(static_cast<UINT32>(need64));
    if (src_rc != kD5500Ok) {
        out->error = kD5500CoreErrScratch;
        ++decode_errors_;
        return kD5500ErrNoMemory;
    }

    const UINT8 *slice = ring_surface_.va + in->ringOffset;
    UINT8 *conv = scratch_;
    UINT32 conv_cap = scratch_cap_;
    if (wraps) {
        CopyBytes(scratch_, ring_surface_.va + in->ringOffset, first);
        CopyBytes(scratch_ + first, ring_surface_.va, bs - first);
        slice = scratch_;
        conv = scratch_ + bs;
        conv_cap = scratch_cap_ - bs;
    }

    annexb::ConvertOptions opt = annexb::DefaultConvertOptions();
    opt.prependParamSets = (frames_decoded_ == 0u);
    opt.autoPrependOnIdr = true;
    /* AppleD5500 始终通过 sel0 显式约定 AVCC/HVCC nalLengthSize (1/2/4)，绝不做 Annex-B
     * 起始码猜测直通（防止 260..515 B 帧的 00 00 01 xx 长度头被误判）。 */
    opt.passthroughAnnexB = false;
    opt.useFourByteStartCode = true;
    opt.skipZeroLengthNal = true;
    opt.includeVps = true;

    annexb::ConvertResult cres;
    ZeroBytes(&cres, sizeof(cres));
    const annexb::Status cst = annexb::ConvertFrame(slice, static_cast<UINTN>(bs), params_,
                                                   opt, conv, static_cast<UINTN>(conv_cap),
                                                   &cres);
    if (cst != annexb::kOk) {
        ++decode_errors_;
        if (perf_on) ++perf_.errors;
        Log("AppleD5500: bitstream conversion failed");
        EmitDecodeErrorRecord(out, in, kD5500CoreErrBitstream);
        return kD5500Ok;
    }
    const UINT64 t1 = perf_on ? NowUs() : 0ull;   /* annexb 阶段结束 */

    /* ---- v152：零拷贝快路径（先试，失败无缝落回下面原封不动的经典路径）----------------
     *
     * 前置条件：后端三个钩子都在（services/AppleD5500.cpp 只在 `dagu-video-zc=1` 时装它们，
     * 所以 `dagu-video-zc=0` 时这段整体不执行，行为与 v151 逐字节一致）。
     *
     * 每个 (槽, coded 尺寸) 只规划/映射一次：成功把 IOVA 缓存进 pool_[slot].smmu_*，失败也
     * 记住"试过"（smmu_tried），所以一块天生不兼容的表面（竖屏 bpr、'L008'、10bit …）不会
     * 每帧重试一次 SMMU 映射。SEQ_CHANGED 改了 coded 尺寸时缓存自动作废、重新映射。
     *
     * 成功帧：copy = 0 us，且**不调 release_frame** —— 没有任何内部 OPB 槽被借出。
     * 尺寸不匹配（kD5500ErrSizeMismatch）：先解 SMMU 窗口（顺序铁律），本帧回退 memcpy。
     * 其它解码失败：与经典路径同一个 0x13A 失败记录 + 回调，仍然 return kD5500Ok。 */
    MappedSurface &dst = pool_[in->pixelBufferId];
    UINT64 t_dec_start = t1;
    BOOL did_map = false;
    const BOOL zc_capable = (backend_.decode_frame_external != nullptr &&
                             backend_.map_surface_iova != nullptr &&
                             backend_.unmap_surface_iova != nullptr);
    if (zc_capable) {
        if (!dst.smmu_tried || dst.smmu_coded_w != coded_width_ ||
            dst.smmu_coded_h != coded_height_) {
            if (dst.smmu_iova != 0u) {
                UnmapPoolSlotSmmu(in->pixelBufferId);   /* 旧几何的窗口先走 */
            }
            dst.smmu_tried = true;
            dst.smmu_coded_w = coded_width_;
            dst.smmu_coded_h = coded_height_;
            UINT32 zc_iova = 0u;
            UINT32 zc_pages = 0u;
            UINT32 zc_bytes = 0u;
            const INT32 zmap = backend_.map_surface_iova(
                backend_.ctx, &dst, coded_width_, coded_height_, &zc_iova, &zc_pages, &zc_bytes);
            did_map = true;
            if (perf_on) {
                t_dec_start = NowUs();
            }
            if (zmap == kD5500Ok && zc_iova != 0u && zc_bytes != 0u) {
                dst.smmu_iova = zc_iova;
                dst.smmu_pages = zc_pages;
                dst.smmu_bytes = zc_bytes;
            }
        }
        if (dst.smmu_iova != 0u) {
            UINT32 zc_w = 0u;
            UINT32 zc_h = 0u;
            const INT32 zrc = backend_.decode_frame_external(
                backend_.ctx, conv, static_cast<UINT32>(cres.bytesWritten), in->frameIndex,
                dst.smmu_iova, dst.smmu_bytes, &zc_w, &zc_h);
            const UINT64 t2 = perf_on ? NowUs() : 0ull;   /* 硬件解码阶段结束 */
            if (zrc == kD5500Ok) {
                /* 零拷贝：这一帧没有 memcpy，也没有内部 OPB 被借出，所以 t3 == t2、不 release。
                 * 拍一次 MarkDirty 让 IOSurface 的 seed 递增（客户端靠它等这一帧的像素）。 */
                const UINT64 t3 = t2;
                bridge_->MarkDirty(&dst);
                FillDecodeRecord(out, in);
                const UINT32 zc_rec_slot = RecordSlotFor(in->frameIndex);
                (VOID)MirrorDecodeRecord(out, in->frameIndex);
                ++frames_decoded_;
                backend_.notify_async(backend_.ctx, static_cast<UINT64>(in->frameIndex), 0ull,
                                      static_cast<UINT64>(zc_rec_slot));
                if (perf_on) {
                    const UINT64 t4 = NowUs();
                    RecordFramePerf(in->frameIndex, t0, t1, t_dec_start, t2, t3, t4, did_map);
                }
                return kD5500Ok;
            }
            if (zrc == kD5500ErrSizeMismatch) {
                /* 固件把几何长到这块表面装不下的程度：解掉 SMMU 窗口（先于任何 IOSurface
                 * 释放），本帧立刻走下面的经典路径解码 + 拷贝。 */
                CHAR8 buf[112];
                CHAR8 *p = buf;
                p = AppendText(p, "AppleD5500: sel2 zc size mismatch frame=");
                p = AppendU32(p, in->frameIndex);
                p = AppendText(p, " -> copy fallback");
                *p = 0;
                Log(buf);
                UnmapPoolSlotSmmu(in->pixelBufferId);
            } else {
                /* 与经典路径同一个失败收口：记录里带 0x13A，回调照发，客户端照常回收这一帧。 */
                ++decode_errors_;
                if (perf_on) ++perf_.errors;
                CHAR8 buf[112];
                CHAR8 *p = buf;
                p = AppendText(p, "AppleD5500: sel2 zc backend decode failed frame=");
                p = AppendU32(p, in->frameIndex);
                p = AppendText(p, " rc=");
                p = AppendI32(p, zrc);
                *p = 0;
                Log(buf);
                EmitDecodeErrorRecord(out, in, kD5500CoreErrBackend);
                return kD5500Ok;
            }
        }
    }

    DecodedNv12View view;
    ZeroBytes(&view, sizeof(view));
    const INT32 drc = backend_.decode_frame(backend_.ctx, conv,
                                             static_cast<UINT32>(cres.bytesWritten),
                                             in->frameIndex, &view);
    if (drc != kD5500Ok) {
        ++decode_errors_;
        if (perf_on) ++perf_.errors;
        CHAR8 buf[112];
        CHAR8 *p = buf;
        p = AppendText(p, "AppleD5500: sel2 backend decode failed frame=");
        p = AppendU32(p, in->frameIndex);
        p = AppendText(p, " rc=");
        p = AppendI32(p, drc);
        *p = 0;
        Log(buf);
        EmitDecodeErrorRecord(out, in, kD5500CoreErrBackend);
        return kD5500Ok;
    }
    const UINT64 t2 = perf_on ? NowUs() : 0ull;   /* 硬件解码阶段结束 */

    const INT32 crc = CopyIris2Nv12ToSurface(view.va, view.size, view.y_stride,
                                             view.y_scanlines, view.width, view.height,
                                             &pool_[in->pixelBufferId],
                                             backend_.cache_clean, backend_.ctx);
    /* 无论拷贝成败都必须归还 backend 的帧，否则硬件缓冲池漏气。 */
    backend_.release_frame(backend_.ctx, view.cookie);
    const UINT64 t3 = perf_on ? NowUs() : 0ull;   /* 拷贝 + 归还结束 */
    if (crc != kSurfaceOk) {
        ++decode_errors_;
        if (perf_on) ++perf_.errors;
        CHAR8 buf[112];
        CHAR8 *p = buf;
        p = AppendText(p, "AppleD5500: sel2 nv12 copy failed frame=");
        p = AppendU32(p, in->frameIndex);
        p = AppendText(p, " slot=");
        p = AppendU32(p, in->pixelBufferId);
        p = AppendText(p, " rc=");
        p = AppendI32(p, crc);
        *p = 0;
        Log(buf);
        EmitDecodeErrorRecord(out, in, kD5500CoreErrCopy);
        return kD5500Ok;
    }
    bridge_->MarkDirty(&pool_[in->pixelBufferId]);

    FillDecodeRecord(out, in);

    /* 0x410 输出记录镜像：base + ringSize + 0x410*(frameIndex % record_count_)。 */
    const UINT32 rec_slot = RecordSlotFor(in->frameIndex);
    (VOID)MirrorDecodeRecord(out, in->frameIndex);

    ++frames_decoded_;
    /* kext 0x63650bc + 0x6365354：args[2] 必须是 0x410 记录槽号
     * (frameIndex % 63)，不是 pixelBufferId。v151：0x20187fc48 的
     * `smaddl x1, w28, #0x410, x8` 对 args[2] 无掩码，客户端按它现读记录。 */
    backend_.notify_async(backend_.ctx, static_cast<UINT64>(in->frameIndex), 0ull,
                          static_cast<UINT64>(rec_slot));
    if (perf_on) {
        const UINT64 t4 = NowUs();
        RecordFramePerf(in->frameIndex, t0, t1, t_dec_start, t2, t3, t4, did_map);
    }
    return kD5500Ok;
}

/* ================================================================== *
 * 8. sel5 SetCryptSession（+ 同布局的显式 flush 变体）
 * ================================================================== */
INT32 AppleD5500Session::HandleSetCryptSession(const d5500::SetCryptSessionIn *in,
                                               UINT32 in_size,
                                               d5500::SetCryptSessionOut *out,
                                               UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (out == nullptr || out_size < sizeof(d5500::SetCryptSessionOut)) {
        return kD5500ErrInvalidArg;
    }
    out->status = 0u;
    if (state_ != d5500::D5500ClientState::kDeviceCreated) {
        out->status = kD5500AbiNoDecoder;
        return kD5500ErrNotReady;
    }
    if (in == nullptr || in_size < sizeof(d5500::SetCryptSessionIn)) {
        return kD5500ErrInvalidArg;
    }
    /* 明文播放路径：字段不参与解码（cryptEnabled == 0 时用户态也不会调 sel5）。 */
    out->status = 0u;
    return kD5500Ok;
}

INT32 AppleD5500Session::HandleFlush(const d5500::SetCryptSessionIn *in, UINT32 in_size,
                                     d5500::SetCryptSessionOut *out, UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (out == nullptr || out_size < sizeof(d5500::SetCryptSessionOut)) {
        return kD5500ErrInvalidArg;
    }
    out->status = 0u;
    if (state_ != d5500::D5500ClientState::kDeviceCreated) {
        out->status = kD5500AbiNoDecoder;
        return kD5500ErrNotReady;
    }
    if (in == nullptr || in_size < sizeof(d5500::SetCryptSessionIn)) {
        return kD5500ErrInvalidArg;
    }
    const INT32 rc = backend_.flush(backend_.ctx);
    out->status = static_cast<UINT32>(rc);
    return rc;
}

/* ================================================================== *
 * 9. sel6 GetSessionId
 * ================================================================== */
INT32 AppleD5500Session::HandleGetSessionId(const d5500::GetSessionIdIn *in, UINT32 in_size,
                                            d5500::GetSessionIdOut *out, UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    (VOID)in;
    (VOID)in_size;
    if (out == nullptr || out_size < sizeof(d5500::GetSessionIdOut)) {
        return kD5500ErrInvalidArg;
    }
    out->sessionId = session_id_;
    return kD5500Ok;
}

/* ================================================================== *
 * 10. sel1 DestroyDecodeDevice
 * ================================================================== */
INT32 AppleD5500Session::HandleDestroyDecodeDevice(const d5500::DestroyDecodeDeviceIn *in,
                                                   UINT32 in_size,
                                                   d5500::DestroyDecodeDeviceOut *out,
                                                   UINT32 out_size)
{
    if (!inited_) {
        return kD5500ErrNotReady;
    }
    if (out == nullptr || out_size < sizeof(d5500::DestroyDecodeDeviceOut)) {
        return kD5500ErrInvalidArg;
    }
    ZeroBytes(out, sizeof(*out));
    if (state_ != d5500::D5500ClientState::kDeviceCreated) {
        Log("AppleD5500: DestroyDecodeDevice state is not ready");
        return kD5500ErrNotReady;
    }
    (VOID)in;
    (VOID)in_size;

    /* 契约（v156 实机 videocodecd / mediaplaybackd 两次 SIGSEGV 实锤）：
     * sel1 的 out->primarySlots[] 只能是**宿主 BufferPool 里被 sel2 出帧消费掉、尚未
     * 归还**的索引（真 kext 从 ctx+0x15c[] 抄到 out+0x04）。我们的 sel2 从不在
     * out+0x04/+0x06 上报主缓冲，欠账集合恒为空，所以这里必须显式报 0。
     *
     * 绝不能遍历 pool_[].valid 填充：那会把 sel0 / `AppleD5500InitializeDecoder`
     * 用 sel3 注册的**码流环槽 0x80**（见 d5500::kBitstreamSlot）也当成主缓冲。
     * 宿主收到 primaryBufferCount >= 1 后立刻 BufferPool::releaseBuffer(pool, slot)：
     *   - 0 帧解码时 H264H8.videodecoder 的池（decoder+0x830）尚未惰性创建 == NULL，
     *     `ldrb w8,[x0,#0x70]` 直接 EXC_BAD_ACCESS at 0x70；
     *   - 即使池已建，slot 128 > pool count 也会刷
     *     "BufferPool::releaseBuffer error index 128"。
     * 欠账信息的唯一来源是 sel2 的 out+0x04/+0x06；这里保持空集合。 */
    out->primaryBufferCount = 0u;
    out->secondaryBufferCount = 0u;

    UnmapAllPoolSlots();
    CloseBackendSession();
    bridge_->Unmap(&ring_surface_);
    state_ = d5500::D5500ClientState::kDestroyed;
    return kD5500Ok;
}

/* ================================================================== *
 * 11. 派发
 * ================================================================== */
INT32 AppleD5500Session::Dispatch(UINT32 selector, const VOID *in, UINT32 in_size,
                                  VOID *out, UINT32 out_size, VOID *client_task)
{
    switch (selector) {
    case d5500::kSelCreateDecodeDevice:
        return HandleCreateDecodeDevice(
            static_cast<const d5500::CreateDecodeDeviceIn *>(in), in_size,
            static_cast<d5500::CreateDecodeDeviceOut *>(out), out_size, client_task);
    case d5500::kSelDestroyDecodeDevice:
        return HandleDestroyDecodeDevice(
            static_cast<const d5500::DestroyDecodeDeviceIn *>(in), in_size,
            static_cast<d5500::DestroyDecodeDeviceOut *>(out), out_size);
    case d5500::kSelDecodeFrame:
        return HandleDecodeFrame(
            static_cast<const d5500::DecodeFrameIn *>(in), in_size,
            static_cast<d5500::DecodeFrameOut *>(out), out_size);
    case d5500::kSelMapPixelBuffer:
        return HandleMapPixelBuffer(
            static_cast<const d5500::MapPixelBufferIn *>(in), in_size,
            static_cast<d5500::MapPixelBufferOut *>(out), out_size, client_task);
    case d5500::kSelUnmapPixelBuffer:
        return HandleUnmapPixelBuffer(
            static_cast<const d5500::UnmapPixelBufferIn *>(in), in_size,
            static_cast<d5500::UnmapPixelBufferOut *>(out), out_size);
    case d5500::kSelSetCryptSession:
        return HandleSetCryptSession(
            static_cast<const d5500::SetCryptSessionIn *>(in), in_size,
            static_cast<d5500::SetCryptSessionOut *>(out), out_size);
    case d5500::kSelGetSessionId:
        return HandleGetSessionId(
            static_cast<const d5500::GetSessionIdIn *>(in), in_size,
            static_cast<d5500::GetSessionIdOut *>(out), out_size);
    case d5500::kSelSetCallback:
        return HandleSetCallback(
            static_cast<const d5500::SetCallbackIn *>(in), in_size,
            static_cast<d5500::SetCallbackOut *>(out), out_size);
    default:
        return kD5500ErrInvalidArg;
    }
}

} /* namespace dagu_video */
