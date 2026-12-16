/* AppleD5500Abi.h —— 21H461 `AppleD5500` 用户态↔内核 ABI 精确契约
 *
 * 目标平台：SM8250-AC (dagu)
 * 服务名   ："AppleD5500"（IOServiceGetMatchingServices 匹配名，见 __cstring 实证）
 *
 * ============================ 证据来源（可复核） ============================
 * 1) 用户态：/tmp/vid-p0-ipados/dsc/H264H8.videodecoder（arm64 dylib，符号未去）
 *    每个 selector 的入参/出参字节数由 `bl _IOConnectCallStructMethod` 前
 *    紧邻的 w3(inputStructCnt) / 出参 size 存储直接读出；出参缓冲区大小还可用
 *    “调用后对返回结构体的读写偏移”交叉验证（见每处注释里的 <impl> 标记）。
 * 2) 内核侧：/tmp/vid-p0-ipados/kexts/D5500_dc.bin  __DATA_CONST+0xfe0 处
 *    8 × IOExternalMethodDispatch（每条 0x18 字节：
 *    {IOExternalMethodAction action; UINT32 checkScalarInputCount;
 *     UINT32 checkStructureInputSize; UINT32 checkScalarOutputCount;
 *     UINT32 checkStructureOutputSize;}）。实测 8 条与用户态完全一致：
 *      sel0 0x110/0x48  sel1 0x004/0x84  sel2 0x858/0x410  sel3 0x008/0x004
 *      sel4 0x004/0x004 sel5 0x018/0x004 sel6 0x004/0x004  sel7 0x010/0x004
 *
 * ============================ 诚实性约束 ====================================
 * 本头文件**只**声明反汇编实证过的偏移、大小和取值来源：
 *   - 凡语义被数据流证明的字段，用语义名（width / sessionId / ringOffset …），
 *     注释里写明它来自哪个 ctx 偏移或哪个实参；
 *   - 凡语义未被证明的字段，一律叫 `field_XXX` / `reserved_XXX`，注释里只写
 *     “由 <某处> 填入/读出”，**不猜名字、不编含义**。
 * 每个结构体都带 static_assert(sizeof) 和关键 offsetof 校验；tests/ 里还有一份
 * 独立的运行期校验（防止有人只改头文件不改断言）。
 *
 * ============================ 编码约束 ======================================
 * 纯 freestanding C++17：只依赖 package/Common/types.h（无 STL、无异常、无 RTTI）。
 * 宽度类型一律走 types.h（AGENTS.md §3.1）：UINT32/UINT8/UINT64 与反汇编里的
 * 原始宽度一一对应，结构体布局由下面的 static_assert 锁死。
 * 全文件零静态构造器：只有 enum / POD / 内联函数 / const POD 表。
 */
#ifndef APPLE_D5500_ABI_H
#define APPLE_D5500_ABI_H

#include "types.h"

namespace d5500 {

/* ------------------------------ 服务名 / 属性 ------------------------------ */

/* IOServiceGetMatchingServices(MasterPort, IOServiceMatching("AppleD5500"), &iter)
 * 实证：_AppleD5500CheckPlatform 里 adrp+add #0x11e 的 literal pool = "AppleD5500" */
static const CHAR8 kServiceName[] = "AppleD5500";

/* _AppleD5500CheckPlatform 在匹配到服务后读 IORegistryEntryCreateCFProperty，
 * 再用 CFBooleanGetValue 取布尔；属性名实证于 __cstring = "HEVCSupported"。
 * 返回：1 = 支持 HEVC，0 = 不支持，-1 = 平台不匹配/取属性失败。 */
static const CHAR8 kPropertyHevcSupported[] = "HEVCSupported";

/* _AppleD5500OpenConnection 读 defaults 域（实证 literal）：
 *   "AppleD5500: defaults read com.apple.AppleD5500Framework H3_MSVDX_UseAsyncDecode set %d"
 *   "AppleD5500: defaults read com.apple.AppleD5500Framework H3_MSVDX_PowerMode set %d" */
static const CHAR8 kDefaultsDomain[] = "com.apple.AppleD5500Framework";
static const CHAR8 kDefaultsAsyncDecode[] = "H3_MSVDX_UseAsyncDecode";
static const CHAR8 kDefaultsPowerMode[] = "H3_MSVDX_PowerMode";

/* -------------------------------- selector -------------------------------- */

/* 8 条 selector 全量；数值即 IOConnectCallStructMethod 的 w1 / 内核派发下标。 */
enum Selector : UINT32 {
    kSelCreateDecodeDevice    = 0,  /* in 0x110  out 0x48   */
    kSelDestroyDecodeDevice   = 1,  /* in 0x004  out 0x084  */
    kSelDecodeFrame           = 2,  /* in 0x858  out 0x410  */
    kSelMapPixelBuffer        = 3,  /* in 0x008  out 0x004  */
    kSelUnmapPixelBuffer      = 4,  /* in 0x004  out 0x004  */
    kSelSetCryptSession       = 5,  /* in 0x018  out 0x004  */
    kSelGetSessionId           = 6,  /* in 0x004  out 0x004  *out = sessionId */
    kSelReserved6              = kSelGetSessionId,  /* 兼容旧名（M0 文档用过）*/
    kSelSetCallback           = 7   /* async，in 0x010，见下 */
};

/* 单条 selector 的尺寸契约（与内核 __DATA_CONST+0xfe0 派发表逐条对应）。 */
struct DispatchEntry {
    UINT32 selector;
    UINT32 scalarInputCount;   /* 恒 0：全部走 structureInput */
    UINT32 structInputSize;
    UINT32 scalarOutputCount;  /* 恒 0 */
    UINT32 structOutputSize;
};

/* 顺序即内核派发表顺序；tests 里逐条比对 sizeof。 */
static const DispatchEntry kDispatchTable[8] = {
    { kSelCreateDecodeDevice,  0, 0x110, 0, 0x048 },
    { kSelDestroyDecodeDevice, 0, 0x004, 0, 0x084 },
    { kSelDecodeFrame,         0, 0x858, 0, 0x410 },
    { kSelMapPixelBuffer,      0, 0x008, 0, 0x004 },
    { kSelUnmapPixelBuffer,    0, 0x004, 0, 0x004 },
    { kSelSetCryptSession,     0, 0x018, 0, 0x004 },
    { kSelGetSessionId,         0, 0x004, 0, 0x004 },
    { kSelSetCallback,         0, 0x010, 0, 0x004 }
};

/* ---------------------- 常量 / 状态机 / 错误码 ---------------------------- */
/* 全部来自 21H461 kext `AppleD5500` + 用户态 `H264H8.videodecoder` 的逐字节
 * 比对（_work/modules/video/m2-apple-d5500-spec.md §1.4/§2/§3/§4）。
 * 统一 static const / enum class：零静态构造器、零外部链接、host 测试可直接用。 */

/* UserClient 状态机（kext ctx+0x148）。顺序**不可乱**：
 *   0 kOpen          — initWithTask 成功，**只在此态允许 sel7**；
 *   1 kCallbackSet   — sel7 成功（0xfffffff0063635e0）；**sel0 硬检查 state == 1**；
 *   2 kDeviceCreated — sel0 成功（0xfffffff006363e10）；sel1/sel2/sel3/sel4 要求 == 2；
 *   3 kDestroyed     — sel1 成功 / clientClose。
 * 越态一律 kIOReturnNotReady (0xE00002CD)，日志
 * "AppleD5500: %s state is not ready, is %d"。
 * ⇒ 用户态必须 0 →(sel7)→ 1 →(sel0)→ 2 →(sel1)→ 3；
 *   **sel7 必须先于 sel0**，否则 sel0 直接 0xE00002CD。 */
enum class D5500ClientState : UINT32 {
    kOpen           = 0,
    kCallbackSet    = 1,
    kDeviceCreated  = 2,
    kDestroyed      = 3
};

/* 像素缓冲池槽号（MapPixelBufferIn / UnmapPixelBufferIn / DecodeFrameIn 的槽号）。
 * 合法域：`slot < kMaxPoolSlots`，即 0..0x80。
 * 实证：sel3 `cmp w1,#0x81 ; b.lo ok`，越界 → "bad buffer index %d" 返回 0x134。
 * ❗方向：合法值 **< 0x81**。M0 的 ARCHITECTURE.md §1.2 曾写成 "≥ 0x81"，是反的。 */
static const UINT32 kMaxPoolSlots = 0x81u;

/* 码流环槽：`AppleD5500InitializeDecoder` 阶段用 sel3 映射 bitstream ring surface 的槽号。
 * 它属于解码器内部映射，**从不经 sel2 出帧消耗**，因此永远不会出现在
 * sel1 DestroyDecodeDevice 的宿主 BufferPool 主缓冲欠账列表里。
 * ❗0x80 恰好等于 kMaxPoolSlots - 1，扫描 pool_[] 时极易被误当成“主缓冲”。 */
static const UINT32 kBitstreamSlot = 0x80u;

/* 码流 ring 尾部完成记录区：record[n] = ringBase + ringSize + kRingRecordStride*n，
 * n = frameIndex % kRingRecordCount（**不是** 2 的幂，绝不能用 & (count-1)）。
 * v151 实证（21H461 `H264H8.videodecoder` @0x20187fc48）：
 *   `smaddl x1, w28, #0x410, x8` —— 客户端完全不读 sel2 的同步 out，而是在异步
 *   回调 / 乱序重放（ctx+0x1648）那一刻按 `base + ringSize + 0x410 * args[2]`
 *   **现读活记录**（对 args[2] 不做任何掩码）。因此环深必须按尾部预留取满：
 *   63 * 0x410 = 0xFFF0 <= 0x10000（64 槽需要 0x10100，装不下）。
 * 旧值 16（frameIndex & 0xF）在 8/9 号 4K30 90Mbps 现场环滞后 ~43 帧时，
 * 第 N+16 帧会覆写尚未读走的第 N 帧记录 → 回调拿到旧 displayBufferId → 画面真倒退。
 * 用户态 IOSurface 多分配 0x10000 B 记录区（page_align(ringSize + 0x10000)）。 */
static const UINT32 kRingRecordCount  = 63u;
static const UINT32 kRingRecordStride = 0x410u;

/* DecodeFrameIn.fps 合法域（kext 0xfffffff0063649a4 的 23..481 判定）。 */
static const UINT32 kFpsMin = 23u;
static const UINT32 kFpsMax = 481u;

/* IOServiceOpen 的 type 实参（_AppleD5500OpenConnection: IOServiceOpen(..., 1, &conn)）；
 * kext 的 newUserClient 只接受 type == 1。 */
static const UINT32 kUserClientType = 1u;

/* initWithTask 里 copyClientEntitlement 查的**内核态** entitlement（不是 sandbox）。
 * 缺失或非 true ⇒ 打 "AppleD5500: %s entitlement check failed!" 并返回 NULL，
 * 于是 IOServiceOpen 直接失败。 */
static const CHAR8 kEntitlementName[] = "com.apple.videotoolbox.hardwarevideodecoder";

/* ABI 层错误码（kext 自己返回的 u32，**不是** IOReturn 空间）： */
static const UINT32 kErrInvalidSlot    = 0x134u;  /* sel3/sel4：slot >= 0x81 */
static const UINT32 kErrUnsupportedDrm = 0x136u;  /* sel2：H.264 且 drmFlags != 0 */
static const UINT32 kErrNoDecoder      = 0x138u;  /* sel3/sel4：decoder 对象为空 */

/* 判定 helper：host 测试与 services/ 共用同一份，避免两处各写一遍写反。 */
static inline BOOL AbiSlotIsValid(UINT32 slot) { return slot < kMaxPoolSlots; }
static inline BOOL AbiFpsInRange(UINT32 fps)
{
    return fps >= kFpsMin && fps <= kFpsMax;
}

/* ------------------------------- codec 类型 -------------------------------- */

/* ❗v140 修正（byte-verified，21H461 `AppleD5500.kext`）：codecType 的真实取值
 * 既不是「0/1=H.264、2/3=HEVC」，也不是 bit0 无意义。
 *
 * 1) 用户态 FourCC 表（`_AppleD5500InitializeDecoder`，0x201880748）：
 *      0 -> 'h264' ; 1 -> 'mp4v' ; 2 -> 'avc1' ; 3 -> 'hvc1'
 * 2) kext `sel0` 的 codec switch（0xfffffff0063638a8..0636398c 反汇编 +
 *    kalloc_type_view 站点 0x6eab3e8/0x6eab3a8/0x6eab428）：
 *      1 -> site.CMPEG4Decoder  ('mp4v')
 *      2 -> site.CH264Decoder   ('avc1'，H.264)
 *      3 -> site.CHEVCDecoder   ('hvc1'，HEVC)
 *      default（0 或 >= 4）-> 返回 0x136（unsupported codec type）
 *
 * 旧头文件（v139）写的是 kCodecH264=0 / kCodecHEVC=2，于是 `CodecIsHevc(2)`
 * 把真实的 H.264 `avc1` 记录当成 HEVC 去 ParseHvcC（实测 44 字节 avc1 记录
 * 解析失败），同时把真正的 HEVC（3）拒之门外。以下取值即修正后的 ABI。 */
enum CodecType : UINT32 {
    kCodecLegacyH264 = 0u,   /* 'h264'：只在用户态 FourCC 表里；kext sel0 拒绝 */
    kCodecMPEG4      = 1u,   /* 'mp4v'：CMPEG4Decoder（本实现不驱动 IRIS2）*/
    kCodecH264       = 2u,   /* 'avc1'：CH264Decoder —— 主 H.264 */
    kCodecHEVC       = 3u    /* 'hvc1'：CHEVCDecoder —— 主 HEVC */
};

static inline BOOL CodecIsH264(UINT32 t) { return t == kCodecH264; }
static inline BOOL CodecIsHevc(UINT32 t) { return t == kCodecHEVC; }
/* sel0 能走通的只有 2/3；0/1/4+ 在 kext 里一律 default -> 0x136。 */
static inline BOOL CodecIsSupported(UINT32 t) { return CodecIsH264(t) || CodecIsHevc(t); }

/* ------------------------- sel 0: CreateDecodeDevice ----------------------- */
/* in 0x110。实证：CreateDecodeDeviceInternal 先把 [sp+0x60, sp+0x170) 全清零
 * （0x110 字节）再逐字段回填，随后
 *   IOConnectCallStructMethod(ctx->conn, 0, &in, 0x110, out, &outSize=0x48)。
 * 里面每个 `ctx+N` 是该字段在 _AppleD5500VideoContext 里的来源偏移。 */
struct CreateDecodeDeviceIn {
    UINT32 width;              /* +0x000 来自 ctx+0x10（= 初始化入参 spec+0x04）*/
    UINT32 heightAligned16;    /* +0x004 来自 ctx+0x14 = (spec+0x08 + 15) & ~15u
                                  * 依据：spec+0x04 × spec+0x08 在调用方被相乘当像素数
                                  * 与阈值比较 → 这两项是宽高；第二项被 16 对齐。 */
    UINT32 streamInitBytesAndNalLen; /* +0x008 来自调用方 spec+0x18：
                                  *   低 24 位 = ring 内**已有效字节数**（SPS/PPS 等，
                                  *             从 ring 偏移 0 起）；
                                  *   高  8 位 = NAL 长度前缀宽度（1/2/4）。
                                  * 实证：调用点用同一值的低 24 位与
                                  * IOSurfaceGetAllocSize() 比较（0xfffffff006363c20），
                                  * 并把整 u32 作为 `ldr w2,[in,#8]` 传给 decoder
                                  * （0xfffffff006363ce0）；用户态
                                  * `memcpy(ringBase, spec+0x10, 值 & 0xffffff)`
                                  * （0x201880944）。❗不是"surface 至少多大"。 */
    UINT32 nalLengthSize;      /* +0x00C 来自 ctx+0xe0c（= 上一字段 >> 24），取值 1/2/4。
                                  * kext：`ldr w4,[in,#0xc] → ctx+0x3a8`，并作为
                                  * setResolutionInfo(..., w4) 的 NAL 长度参数。
                                  * ❗这里**不是** IOSurfaceID：真正的 ring surface ID
                                  * 在 +0xA0（见 ringSurfaceId）。 */
    UINT8  codecType;          /* +0x010 (u8) 来自 spec+0x00。v140 实证取值：
                                  *   0='h264'(legacy，kext 拒)/1='mp4v'/
                                  *   2='avc1'(H.264)/3='hvc1'(HEVC)。
                                  * 见上方 CodecType 的 byte-verified 说明。 */
    UINT8  field_011;          /* +0x011 (u8) 来自 ctx+0xc50 低字节 */
    UINT16 reserved_012;       /* +0x012 */
    UINT32 field_014;          /* +0x014 来自 ctx+0xc54 */
    UINT32 field_018;          /* +0x018 来自 ctx+0xc98 */
    UINT32 cryptEnabled;       /* +0x01C 仅当 ctx+0xc9c != 0 时写 1（否则 0）。
                                  * 与 +0x20 成对写入（stp w9,w8）。 */
    UINT32 field_020;          /* +0x020 来自 ctx+0xd50（cryptEnabled 时才有值）*/
    UINT32 field_024;          /* +0x024 仅当 ctx+0x1730 == 2 时写 1 */
    UINT8  reserved_028[0x78]; /* +0x028..0x0A0 用户态整体清零，从不写 */
    UINT32 ringSurfaceId;      /* +0x0A0 来自 ctx+0xc20 = IOSurfaceGetID(码流 ring)。
                                  * kext：`ldr w9,[x21,#0xa0]` → 组 {surfaceID,1,
                                  * flags{3,3}} 描述符 → map helper
                                  * （0xfffffff0063638e8），失败串
                                  * "CreateDecoder input IOSurface map failed"。
                                  * 该 surface 的 base 就是 **ring**：有效码流是
                                  * [base, base + (streamInitBytesAndNalLen & 0xffffff))；
                                  * 完成记录区在同一 block 的
                                  * `base + ringSize + 0x410*(frameIndex & 0xF)`
                                  * （ringSize = DecodeFrameIn+0x14），不是第二块 surface。 */
    UINT32 reserved_0A4;       /* +0x0A4 */
    UINT8  blob_0A8[0x60];     /* +0x0A8..0x108 仅当 ctx+0xc9c != 0 时，
                                  * 从 ctx+0xca8 起 0x60 字节整块 memcpy 过来 */
    UINT64 field_108;          /* +0x108 来自 ctx+0xd08（同一 crypt 分支）*/
};

/* out 0x48。用户态调用后只读以下四个位置（其余字节从不读，故仅占位）。 */
struct CreateDecodeDeviceOut {
    UINT32 field_000;          /* +0x00 → 回写 ctx+0x860（仅 codec 2/3 路径）*/
    UINT32 reserved_004;
    UINT32 sessionId;          /* +0x08 → 回写 ctx+0xbd8；ctx+0xbd8 又被
                                  * AppleD5500GetParameter 当“参数值”返回，
                                  * 是全结构里唯一的单 u32 会话句柄。 */
    UINT32 reserved_00C;
    /* +0x10..0x40：0x30 字节块。HEVC 路径（ctx+0x85c & ~1 == 2）按
     * q0/q1 分三次 16 字节整块拷到 ctx+0xc60/0xc70/0xc80，再把 +0x40 的 u32
     * 拷到 ctx+0xc90；非 HEVC 路径则读 +0x1C 与 +0x24 两个 u64（经 ext #8
     * 交换顺序后 → ctx+0x1630 / ctx+0x1628）。两种解释共用这片字节，
     * 故此处只声明字节数组，不做 union（union 会掩盖“同一块内存两种视图”）。 */
    UINT8  block_010[0x30];    /* +0x010..0x040 */
    UINT32 field_040;          /* +0x040 → ctx+0xc90（HEVC 路径）*/
    UINT32 reserved_044;
};

/* ------------------------ sel 1: DestroyDecodeDevice ----------------------- */
/* in 0x4。
 * 注意（实证且重要）：DestroyDecodeDeviceInternal 只做
 *   IOConnectCallStructMethod(ctx->conn, 1, &stack4bytes, 4, out, &0x84)，
 * 且**从未给那 4 字节赋值**（sp+0x98 未被写过），调用方也不传 sessionId。
 * 说明设备生命周期完全绑定在 io_connect_t 上（每次 Create 一个连接），
 * 这 4 字节只是派发表要求的结构体尺寸占位。 */
struct DestroyDecodeDeviceIn {
    UINT32 sessionId;          /* +0x00 用户态未初始化；内核侧不应依赖其值 */
};

/* out 0x84。实证：调用后用 `ldrh [out+0x02]` 当计数，`out+0x04 + 2*i` 逐个
 * 交给 BufferPool::releaseBuffer(uint16)；副缓冲槽号数组在 +0x44。
 * kext（0xfffffff006363354–3b0）按 ctx+0x1dc / ctx+0x158 两组计数把
 * ctx+0x15c[] / ctx+0x1e0[] 抄进结构体，随后清零计数并把 state 置 3。 */
struct DestroyDecodeDeviceOut {
    UINT16 secondaryBufferCount;   /* +0x00 = ctx+0x1dc（副缓冲数）*/
    UINT16 primaryBufferCount;     /* +0x02 = ctx+0x158（主缓冲数）*/
    UINT16 primarySlots[32];       /* +0x04..0x44 = ctx+0x15c[]（主槽号，逐项 strh）*/
    UINT16 secondarySlots[32];     /* +0x44..0x84 = ctx+0x1e0[]（副槽号）*/
};

/* --------------------------- sel 3: MapPixelBuffer ------------------------- */
/* in 0x8 = {slot, ioSurfaceId}（`stp w1, w2, [sp,#0x18]` 后 inSize=8）。
 * kext（0xfffffff0063656d0）：
 *   ctx+0x148 != 2              → kIOReturnNotReady；
 *   in[0] = slot，**必须 < 0x81** → 否则 "bad buffer index %d"，返回 0x134；
 *   w2 = in[4] = IOSurfaceID    → decoder 对象 vtable+0x38(slot, ID)；
 *                                 对象为空 → 0x138（kErrNoDecoder）。
 * 出参 0x4 从不读（只看 return）。 */
struct MapPixelBufferIn {
    UINT32 slot;               /* +0x00 pool 槽号，合法 < 0x81（见 kMaxPoolSlots）；
                                * 越界返回 kErrInvalidSlot = 0x134 */
    UINT32 ioSurfaceId;        /* +0x04 该槽的 IOSurfaceID（用户态 IOSurfaceGetID
                                * 的结果，由 sel3 单独注册）。❗DecodeFrameIn 里的
                                * pixelBufferId 是**槽号**，不是这个 ID */
};
struct MapPixelBufferOut {
    UINT32 status;             /* +0x00 */
};

/* -------------------------- sel 4: UnmapPixelBuffer ------------------------ */
/* in 0x4。kext 与 sel3 同构（0xfffffff0063657c4），走 vtable+0x40(slot)；
 * slot 同样必须 < 0x81（越界 0x134），decoder 对象为空返回 0x138。 */
struct UnmapPixelBufferIn {
    UINT32 slot;               /* +0x00 pool 槽号，合法 < 0x81 */
};
struct UnmapPixelBufferOut {
    UINT32 status;
};

/* ------------------------- sel 5: SetCryptSession -------------------------- */
/* in 0x18。实证：先 stp xzr,xzr 把整块清零，再：
 *   [0x00] = ctx+0x850 的 u64
 *   [0x08] = ctx+0x848 的低字节（strb）
 *   [0x0C] = ctx+0x10 的 u64（stur d0 —— 即 width/height 两个 u32 的原始 8 字节）
 * 出参 0x4 从不读。语义未证明 → 只给 field_。 */
struct SetCryptSessionIn {
    UINT64 field_000;          /* +0x00 ← ctx+0x850 */
    UINT8  field_008;          /* +0x08 ← (u8)ctx+0x848 */
    UINT8  reserved_009[3];
    /* +0x0C..0x14：用户态用一条 `stur d0,[sp,#0x24]` 把 ctx+0x10 的 8 字节
     * 一次写到这个**未按 8 字节对齐**的偏移上。所以这里只能描述成 2×u32；
     * 写成 UINT64 会被编译器自动顶到 +0x10，整个结构体就变成 0x20 了。 */
    UINT32 field_00C_lo32;     /* +0x0C ← (u32)(ctx+0x10) */
    UINT32 field_00C_hi32;     /* +0x10 ← (u32)(ctx+0x14) */
    UINT32 reserved_014;
};
struct SetCryptSessionOut {
    UINT32 status;
};

/* --------------------------- sel 6: GetSessionId --------------------------- */
/* 入 0x4（内核不读其内容）；出 0x4。kext 0xfffffff006362b54：
 *   `str wzr,[out]` 然后 `str w9,[ctx+0x2f4]` ⇒ *out = sessionId。
 * 该值与 sel0 出参 +0x08（CreateDecodeDeviceOut.sessionId）同源（ctx+0x2f4）。
 * 用户态 H264H8.videodecoder 里**没有**调用点（8 条 selector 只出现 0..5 + async 7），
 * 但 kext 明确实现了，我们的 UserClient 必须照样实现。 */
struct GetSessionIdIn {
    UINT32 reserved_000;
};
struct GetSessionIdOut {
    UINT32 sessionId;          /* +0x00 = ctx+0x2f4（同 CreateDecodeDeviceOut.sessionId）*/
};

/* 兼容旧名（M0 文档与早期代码把它叫 Reserved6）*/
using Reserved6In  = GetSessionIdIn;
using Reserved6Out = GetSessionIdOut;

/* --------------------------- sel 7: SetCallback ---------------------------- */
/* 异步方法。实证于 D5500FrameReceiver::AddIODispatcherToRunLoop：
 *   IOConnectCallAsyncMethod(conn, 7, wakePort, reference[8], 8,
 *                            NULL, 0, &in, 0x10, &out4, &outSize4,
 *                            cb, refCon)
 * ❗出参**必须**是非 NULL 的 4 字节缓冲：用户态 `0x201882504` 传 sp+0x30、
 *   outSize 指向 4（`0x201882520`）；kext `0xfffffff006363584` 对
 *   `structureOutput == NULL` 直接返回 kIOReturnError。
 *   M0 头注释写的 "out=NULL, outSize=NULL" 是错的，已按实测修正。
 * （stub 0x20720b8ec == _IOConnectCallAsyncMethod，与 _IOConnectCallStructMethod
 *  0x20720b8f8 在 __stubs 里相邻且同序，已用 otool -Iv 核对序号 292/293。）
 * in 的 16 字节 = {D5500FrameReceiver::FrameDone 地址, receiver this}：
 *   str x8(=0x201882628), [sp,#0x38] ; stp x19, 4, [sp,#0x40]
 * 而 0x201882628 的符号正是
 *   __ZN18D5500FrameReceiver9FrameDoneEPviPyi
 * 即注册进去的就是异步回调 trampoline。
 * reference 是 8 个 u64 全 0（0x40 字节清零），wakePort = receiver+0x18。 */
struct SetCallbackIn {
    UINT64 callback;           /* +0x00 异步 trampoline 地址 */
    UINT64 refCon;             /* +0x08 receiver 指针 */
};
struct SetCallbackOut {
    UINT32 status;
};

/* 异步响应回调签名（实证 __Z29AppleD5500DecodeFrameResponsePviiii 的取值）：
 *   refcon : 注册时传入的上下文（= _AppleD5500VideoContext*），w0 = x0
 *   result : w1，回调体内**未使用**（丢弃）
 *   arg0   : w2 → 帧序号（存 ctx+0xd68 / ctx+0x1644 lastFrameEmitted，
 *            并作为 %d 出现在 "Frame# %d" 日志里）
 *   arg1   : w3 → 原样作为第 3 个实参转给 AppleD5500DisplayCallback(ctx,..,w3)
 *   arg2   : w4 → 输出记录数组下标；记录地址 = ctx+0xc30 基址 + 0x410*arg2
 *            （smaddl x1, w28, #0x410, x8） */
typedef VOID (*DecodeFrameResponseFn)(VOID *refcon, int result,
                                      int arg0, int arg1, int arg2);

/* ------------------------- sel 2: DecodeFrame（输入）----------------------- */
/* in 0x858。实证：进函数先 memset(in + 0x010, 0, 0x844)（即清零 +0x010..+0x854；
 * +0x000..0x010 与 +0x854 由显式 store 写），再逐字段回填，最后
 *   IOConnectCallStructMethod(conn, 2, &in, 0x858, out, &outSize=0x410)。
 * 字段来源（`w2/w3/w4/w5` 是内部函数实参，`ctx+N` 是上下文偏移）：
 *   调用点 = AppleD5500DecodeFrame(ctx, sample, ...) →
 *     w2 <- x24 = sample+0x08（样本字节数，另有 64→32 位溢出断言）
 *     w3 <- x22 = sample+0x10（帧序号；同值存 ctx+0x840 用于按序等待）
 *     w4 <- [sp+0x64] = GetPixelBufferFromBufferPool() 的输出（主 surface 槽，初值 -1）
 *     w5 <- [sp+0x60] = GetSecondPixelBufferFromBufferPool() 的输出（次槽，初值 -1）
 *     x1 <- sample+0x00（ring 内当前 NAL 的虚拟地址）→ 内部换算成 ringOffset
 *
 * 两个 256 项辅助表 = **加密子样本 / 切片偏移表**（u32 × 256，共两份）：
 *   auxTable0[i] / auxTable1[i] = 第 i 个子样本（subsample）或切片（slice）的字节偏移。
 *   仅当 (ctx+0x848 & ~1) == 4（加密样本）时才填充；明文播放恒 0 且 auxCount = 0
 *   （kext 只在 auxCount != 0 时 memcpy）。
 * 串证：kext 内 "BAD encryptedSliceCount %d MAX_SLICES %d" 与
 *       "subsample aux data is NULL"。
 * 两张表各 256*u32 = 0x400 字节，恰好填满 +0x040..+0x440 与 +0x440..+0x840
 * （与 0x858 的总长自洽）；auxCount 上限 256。 */
struct DecodeFrameIn {
    UINT32 bitstreamSize;      /* +0x000 本帧 NAL 字节数（w2）*/
    UINT32 frameIndex;         /* +0x004 帧序号（w3）*/
    UINT32 pixelBufferId;      /* +0x008 主解码目标槽（w4），-1 = 无 */
    UINT32 pixelBufferId2;     /* +0x00C 次槽（w5），-1 = 无 */
    UINT32 ringOffset;         /* +0x010 (u32)(ringAddr - ringBase)，内部计算 */
    UINT32 ringSize;           /* +0x014 ← ctx+0xd60（ring 容量）*/
    UINT32 fps;                /* +0x018 ← ctx+0xd14。帧率；kext 用它参与高码率/
                                * 高速解码判定（合法域 23..481，见 kFpsMin/kFpsMax，
                                * 0xfffffff0063649a4 的 cmp 范围）。越界不是硬错误，
                                * 但会走慢路径。 */
    UINT8  field_01C;          /* +0x01C ← (u8)ctx+0xc98 */
    UINT8  reserved_01D;
    UINT8  field_01E;          /* +0x01E ← (u8)ctx+0xd1c */
    UINT8  reserved_01F;
    UINT64 field_020;          /* +0x020 ← ctx+0xd20 */
    UINT32 drmFlags;           /* +0x028 ← ctx+0x844。非 0 且 codec 为 H.264 时，
                                * kext（0xfffffff006364ac0）打 "unsupported drm codec
                                * type" 并把 DecodeFrameOut.error 置 0x136
                                * （kErrUnsupportedDrm）；明文播放必须恒 0。
                                * 用户态只写低字节（strb），内核按非 0 判定，
                                * 故此处按 32 位声明（与 +0x028..+0x02C 宽度一致）。 */
    UINT32 field_02C;          /* +0x02C ← ctx+0xd10 */
    UINT64 field_030;          /* +0x030 ← ctx+0xe10 */
    UINT64 field_038;          /* +0x038 ← ctx+0xe18 */
    UINT32 auxTable0[0x100];   /* +0x040..0x440 ← ctx+0xe20 起 auxCount*4 字节：
                                * 加密子样本/切片偏移表 0（明文播放恒 0）*/
    UINT32 auxTable1[0x100];   /* +0x440..0x840 ← ctx+0x1220 起 auxCount*4 字节：
                                * 加密子样本/切片偏移表 1（明文播放恒 0）*/
    UINT32 auxCount;           /* +0x840 ← ctx+0x1620；未启用时 0，最大 256
                                * （超过由 kext 用 "BAD encryptedSliceCount" 拒）*/
    UINT8  field_844;          /* +0x844 ← (u8)ctx+0x1708 */
    UINT8  reserved_845[3];
    UINT64 field_848;          /* +0x848 ← ctx+0x170c */
    UINT32 enableIOFenceMode;  /* +0x850 ← ctx+0x172c。合法 {0, 1}：kext
                                * `cmp w2,#2` → "bad enableIOFenceMode %d"，
                                * 非 0/1 直接拒帧。
                                * 用户态只写低字节（strb），故按 32 位声明，
                                * 与 +0x850..+0x854 的实际宽度一致。 */
    UINT32 field_854;          /* +0x854 ← ctx+0x1740 */
};

/* ------------------------ sel 2: DecodeFrame（输出）----------------------- */
/* out 0x410，由内核填充；用户态只读下列偏移（其余字节从不读）。 */
struct DecodeFrameOut {
    UINT8  reserved_000[4];        /* +0x000 内核写 0x0ABCDEFF 魔数（提交中标记）*/
    UINT16 secondaryBufferCount;   /* +0x004 = ctx+0x1dc（副缓冲数），内核 `strh` */
    UINT16 pixelBufferCount;       /* +0x006 = ctx+0x158（主缓冲数），内核 `strh`；
                                    * 用户态据此把 pictureDescriptor 起始处的 u16
                                    * 槽号数组逐个 releaseBuffer。
                                    * ❗+0x004 与 +0x006 是**两个 u16**（kext 两条
                                    * strh 成对写入），不是两个 u32。 */
    UINT8  reserved_008[0x80]; /* +0x008..0x088 */
    UINT32 error;              /* +0x088 非 0 → "failed at frame %d with error" */
    UINT32 decryptError;       /* +0x08C → ctx+0xd28，并回传给调用方 struct+0x1C */
    UINT32 frameIndexEcho;     /* +0x090 = DecodeFrameIn.frameIndex（帧号回显）*/
    UINT32 displayBufferId;    /* +0x094 → BufferPool::releaseBuffer(id) 或
                                  * AppleD5500DisplayCallback(ctx, frame, id, ..) */
    UINT32 pixelBufferId2Echo; /* +0x098 = DecodeFrameIn.pixelBufferId2（次槽回显）*/
    UINT32 ringOffset;         /* +0x09C = DecodeFrameIn.ringOffset（本帧消耗的
                                  * ring 内偏移）。用户据此推进读指针：
                                  * releaseRingBuffer(size, ringBase + ringOffset)。
                                  * ⚠️ 这是 ring 偏移，**不是** IOSurface::seed！
                                  * seed 是 IOSurface 的修改计数器，与本字段无关。 */
    INT32  ringBytes;          /* +0x0A0 本帧消耗字节数；实际释放长度 = +0x10 */
    UINT32 field_0A4;          /* +0x0A4 从不读 */
    UINT8  pictureDescriptor[0x360]; /* +0x0A8..0x408 → 整块 memcpy 到 ctx+0x878
                                  * （0x360 字节）。若 field_0A4 前的
                                  * pixelBufferCount 非 0，则本块起始处的 u16 数组
                                  * 会被逐个 releaseBuffer。 */
    UINT8  reserved_408[8];    /* +0x408..0x410 */
};

/* 输出记录数组的几何：内核把每条 0x410 记录写进 sel0 传下去的 IOSurface，
 * 基址 = ctx+0xc30（= IOSurfaceGetBaseAddress(ctx+0xc28)），
 * 第 n 条的地址 = base + 0x410*n。异步回调的 arg2 就是这里的 n。
 * 同一条 0x410 记录既写在 surface 尾部（`base + ringSize + 0x410*n`，
 * n = frameIndex % kRingRecordCount，最多 63 槽，见 kRingRecordCount/kRingRecordStride），
 * 也作为 sel2 的 out 结构体返回；两者内容一致。
 * 记录区大小 = ringSize 之后多分配的 0x10000 B（63 × 0x410 = 0xFFF0，余 0x10 B）。 */
enum RecordGeometry : UINT32 {
    kDecodeRecordSize = 0x410,   /* 单条输出记录步长 */
    /* 用户态乱序回调缓存：4 个槽。实证于 DecodeFrameResponse 里的
     * `cmp x26,#0x3` / `cmp x8,#0x4` 循环与 "callBack Cache is full" 分支。 */
    kOutOfOrderSlots  = 4
};

/* =========================== 编译期契约校验 =============================== */

static_assert(sizeof(CreateDecodeDeviceIn)   == 0x110, "sel0 in 必须 0x110");
static_assert(sizeof(CreateDecodeDeviceOut)  == 0x048, "sel0 out 必须 0x48");
static_assert(sizeof(DestroyDecodeDeviceIn)  == 0x004, "sel1 in 必须 0x4");
static_assert(sizeof(DestroyDecodeDeviceOut) == 0x084, "sel1 out 必须 0x84");
static_assert(sizeof(DecodeFrameIn)          == 0x858, "sel2 in 必须 0x858");
static_assert(sizeof(DecodeFrameOut)         == 0x410, "sel2 out 必须 0x410");
static_assert(sizeof(MapPixelBufferIn)       == 0x008, "sel3 in 必须 0x8");
static_assert(sizeof(MapPixelBufferOut)      == 0x004, "sel3 out 必须 0x4");
static_assert(sizeof(UnmapPixelBufferIn)     == 0x004, "sel4 in 必须 0x4");
static_assert(sizeof(UnmapPixelBufferOut)    == 0x004, "sel4 out 必须 0x4");
static_assert(sizeof(SetCryptSessionIn)      == 0x018, "sel5 in 必须 0x18");
static_assert(sizeof(SetCryptSessionOut)     == 0x004, "sel5 out 必须 0x4");
static_assert(sizeof(GetSessionIdIn)         == 0x004, "sel6 in 必须 0x4");
static_assert(sizeof(GetSessionIdOut)        == 0x004, "sel6 out 必须 0x4");
static_assert(sizeof(Reserved6In) == sizeof(GetSessionIdIn), "sel6 旧名别名必须同尺寸");
static_assert(sizeof(Reserved6Out) == sizeof(GetSessionIdOut), "sel6 旧名别名必须同尺寸");
static_assert(sizeof(SetCallbackIn)          == 0x010, "sel7 in 必须 0x10");
static_assert(sizeof(SetCallbackOut)         == 0x004, "sel7 out 必须 0x4");

/* 关键字段偏移：每条都对应上面注释里引用的实证指令。 */
static_assert(offsetof(CreateDecodeDeviceIn, width)          == 0x000, "");
static_assert(offsetof(CreateDecodeDeviceIn, heightAligned16)== 0x004, "");
static_assert(offsetof(CreateDecodeDeviceIn, streamInitBytesAndNalLen) == 0x008, "");
static_assert(offsetof(CreateDecodeDeviceIn, nalLengthSize)  == 0x00C, "");
static_assert(offsetof(CreateDecodeDeviceIn, codecType)      == 0x010, "");
static_assert(offsetof(CreateDecodeDeviceIn, field_011)      == 0x011, "");
static_assert(offsetof(CreateDecodeDeviceIn, field_014)      == 0x014, "");
static_assert(offsetof(CreateDecodeDeviceIn, cryptEnabled)   == 0x01C, "");
static_assert(offsetof(CreateDecodeDeviceIn, field_024)      == 0x024, "");
static_assert(offsetof(CreateDecodeDeviceIn, ringSurfaceId)  == 0x0A0, "");
static_assert(offsetof(CreateDecodeDeviceIn, blob_0A8)       == 0x0A8, "");
static_assert(offsetof(CreateDecodeDeviceIn, field_108)      == 0x108, "");

static_assert(offsetof(CreateDecodeDeviceOut, sessionId)     == 0x008, "");
static_assert(offsetof(CreateDecodeDeviceOut, block_010)     == 0x010, "");
static_assert(offsetof(CreateDecodeDeviceOut, field_040)     == 0x040, "");

static_assert(offsetof(DestroyDecodeDeviceOut, secondaryBufferCount) == 0x000, "");
static_assert(offsetof(DestroyDecodeDeviceOut, primaryBufferCount)  == 0x002, "");
static_assert(offsetof(DestroyDecodeDeviceOut, primarySlots)        == 0x004, "");
static_assert(offsetof(DestroyDecodeDeviceOut, secondarySlots)      == 0x044, "");

static_assert(offsetof(DecodeFrameIn, ringOffset)            == 0x010, "");
static_assert(offsetof(DecodeFrameIn, fps)                   == 0x018, "");
static_assert(offsetof(DecodeFrameIn, drmFlags)              == 0x028, "");
static_assert(offsetof(DecodeFrameIn, auxTable0)             == 0x040, "");
static_assert(offsetof(DecodeFrameIn, auxTable1)             == 0x440, "");
static_assert(offsetof(DecodeFrameIn, auxCount)              == 0x840, "");
static_assert(offsetof(DecodeFrameIn, field_844)             == 0x844, "");
static_assert(offsetof(DecodeFrameIn, field_848)             == 0x848, "");
static_assert(offsetof(DecodeFrameIn, enableIOFenceMode)     == 0x850, "");
static_assert(offsetof(DecodeFrameIn, field_854)             == 0x854, "");

static_assert(offsetof(DecodeFrameOut, secondaryBufferCount) == 0x004, "");
static_assert(offsetof(DecodeFrameOut, pixelBufferCount)     == 0x006, "");
static_assert(offsetof(DecodeFrameOut, error)                == 0x088, "");
static_assert(offsetof(DecodeFrameOut, decryptError)         == 0x08C, "");
static_assert(offsetof(DecodeFrameOut, frameIndexEcho)       == 0x090, "");
static_assert(offsetof(DecodeFrameOut, displayBufferId)      == 0x094, "");
static_assert(offsetof(DecodeFrameOut, pixelBufferId2Echo)   == 0x098, "");
static_assert(offsetof(DecodeFrameOut, ringOffset)           == 0x09C, "");
static_assert(offsetof(DecodeFrameOut, ringBytes)            == 0x0A0, "");
static_assert(offsetof(DecodeFrameOut, pictureDescriptor)    == 0x0A8, "");

static_assert(offsetof(SetCryptSessionIn, field_008)         == 0x008, "");
static_assert(offsetof(SetCryptSessionIn, field_00C_lo32)    == 0x00C, "");
static_assert(offsetof(SetCryptSessionIn, field_00C_hi32)    == 0x010, "");
static_assert(offsetof(SetCryptSessionIn, reserved_014)      == 0x014, "");

static_assert(offsetof(MapPixelBufferIn, slot)               == 0x000, "");
static_assert(offsetof(MapPixelBufferIn, ioSurfaceId)        == 0x004, "");
static_assert(offsetof(UnmapPixelBufferIn, slot)             == 0x000, "");
static_assert(offsetof(GetSessionIdOut, sessionId)           == 0x000, "");

static_assert(offsetof(SetCallbackIn, refCon)                == 0x008, "");

/* 常量与状态机（数值本身就是 ABI，改动必须同步 tests/ 与 ARCHITECTURE.md） */
static_assert(kMaxPoolSlots == 0x81u, "池槽号上界");
static_assert(kRingRecordCount == 63u, "记录环 63 槽（0x20187fc48 对 args[2] 无掩码）");
static_assert(kRingRecordStride == 0x410u, "单条记录 0x410");
static_assert(kRingRecordCount * kRingRecordStride <= 0x10000u,
              "63 槽必须装进 64 KiB 尾部预留（63*0x410 = 0xFFF0）");
static_assert((kRingRecordCount + 1u) * kRingRecordStride > 0x10000u,
              "64 槽需要 0x10100 > 0x10000，63 就是尾部上限");
static_assert(kFpsMin == 23u && kFpsMax == 481u, "fps 合法域");
static_assert(kUserClientType == 1u, "IOServiceOpen type");
static_assert(kErrInvalidSlot == 0x134u, "");
static_assert(kErrUnsupportedDrm == 0x136u, "");
static_assert(kErrNoDecoder == 0x138u, "");
/* v140：Apple 的 codecType 枚举（kalloc_type_view 站点实证），不可再写反。 */
static_assert(kCodecLegacyH264 == 0u && kCodecMPEG4 == 1u &&
              kCodecH264 == 2u && kCodecHEVC == 3u, "AppleD5500 codecType enum");
static_assert(static_cast<UINT32>(D5500ClientState::kOpen)          == 0u, "");
static_assert(static_cast<UINT32>(D5500ClientState::kCallbackSet)   == 1u, "");
static_assert(static_cast<UINT32>(D5500ClientState::kDeviceCreated) == 2u, "");
static_assert(static_cast<UINT32>(D5500ClientState::kDestroyed)     == 3u, "");
static_assert(kDecodeRecordSize == kRingRecordStride, "记录步长与派发表一致");

/* =========================== 运行期自检 ================================== */
/* tests/ 用它把“头文件里的断言”和“内核派发表里的实测值”绑在一起：
 * 任何一边被改动都会在 host 测试里立刻失败（Web 上静态断言不会跨 TU 复发）。 */
static inline BOOL AbiTableMatchesStructs()
{
    if (kDispatchTable[0].structInputSize != sizeof(CreateDecodeDeviceIn)) return false;
    if (kDispatchTable[0].structOutputSize != sizeof(CreateDecodeDeviceOut)) return false;
    if (kDispatchTable[1].structInputSize != sizeof(DestroyDecodeDeviceIn)) return false;
    if (kDispatchTable[1].structOutputSize != sizeof(DestroyDecodeDeviceOut)) return false;
    if (kDispatchTable[2].structInputSize != sizeof(DecodeFrameIn)) return false;
    if (kDispatchTable[2].structOutputSize != sizeof(DecodeFrameOut)) return false;
    if (kDispatchTable[3].structInputSize != sizeof(MapPixelBufferIn)) return false;
    if (kDispatchTable[3].structOutputSize != sizeof(MapPixelBufferOut)) return false;
    if (kDispatchTable[4].structInputSize != sizeof(UnmapPixelBufferIn)) return false;
    if (kDispatchTable[4].structOutputSize != sizeof(UnmapPixelBufferOut)) return false;
    if (kDispatchTable[5].structInputSize != sizeof(SetCryptSessionIn)) return false;
    if (kDispatchTable[5].structOutputSize != sizeof(SetCryptSessionOut)) return false;
    if (kDispatchTable[6].structInputSize != sizeof(GetSessionIdIn)) return false;
    if (kDispatchTable[6].structOutputSize != sizeof(GetSessionIdOut)) return false;
    if (kDispatchTable[7].structInputSize != sizeof(SetCallbackIn)) return false;
    if (kDispatchTable[7].structOutputSize != sizeof(SetCallbackOut)) return false;
    return true;
}

} /* namespace d5500 */

#endif /* APPLE_D5500_ABI_H */
