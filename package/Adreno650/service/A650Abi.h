/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adapted from: UniXNU/drivers/Adreno740/NativeAdrenoABI.h (UniXNU, MIT).
 *
 * 这是**内核 ↔ 用户态**的线 ABI，必须与官方 Metal 插件（AdrenoMetal）用的那一份
 * **逐字节一致**：插件是现成的二进制，方法号、记录布局、版本号都不能由我们自己另定。
 * 之前我们按参考项目 tb371fc 的旧 ABI 设计（16 方法、2064 B 的 Submit、7 字段的
 * DeviceInfo），与官方不兼容 —— 官方 dlopen 我们的服务后第一次 BoMap(3) 就会失败。
 *
 * 因此本文件整体替换为官方 ABI：**20 个方法、version 仍为 2**（官方严格比较 2）、
 * Submit 3104 B（32 + 24 × 128）、DeviceInfo 64 B（12 字段）。
 *
 * 所有记录都是定长、显式对齐的；IOService 只把这些记录原样搬运。未知版本/方法/
 * 标志一律拒绝，绝不静默忽略（官方侧同样严格：长度必须 `!=` 不符才拒绝）。
 */
#ifndef DAGU_GPU_A650_ABI_H
#define DAGU_GPU_A650_ABI_H
#include "GpuTypes.h"

namespace dagu_gpu {
namespace abi {

enum : UINT32 {
    kVersion                = 2,     /* 官方 NativeAdrenoAbiVersion */
    kMaxBuffers             = 128,   /* 一次提交里的 IB 数（Turnip 会把更大的拆开） */
    kMetadataBytes          = 64,
    kMaxManifestAccesses    = 40,
    kMaxManifestLegacy      = 60,
    kNoteWords              = 30,
    kMaxQueues              = 8,     /* 我们的实现：单 ring，8 个队列槽位只记账 */
};

/* 方法编号（与官方 NativeAdrenoMethod* 一一对应，不可重排）。 */
enum : UINT32 {
    kMethodQuery           = 1,
    kMethodBoAlloc         = 2,
    kMethodBoMap           = 3,
    kMethodBoFree          = 4,
    kMethodSubmit          = 5,
    kMethodWaitFence       = 6,
    kMethodGetTimestamp    = 7,
    kMethodGetStatus       = 8,
    kMethodSetMetadata     = 9,
    kMethodGetMetadata     = 10,
    kMethodCreateQueue     = 11,
    kMethodCloseQueue      = 12,
    kMethodBoCpuMap        = 13,
    kMethodBoCpuUnmap      = 14,
    kMethodGetDeviceInfo   = 15,
    kMethodBoImport        = 16,
    kMethodSetPriority     = 17,
    kMethodNote            = 18,
    kMethodSubmitManifest  = 19,
    kMethodGetSurfaceGen   = 20,
};

/* IOServiceOpen 的 type：官方插件用 'AG'(0x4147) 打开。 */
enum : UINT32 { kPluginOpenType = 0x4147 };

/* ---- Query ---------------------------------------------------------- */
struct Params {
    UINT32 abi_version;
    UINT32 input_bits;      /* GPU VA 位宽 */
    UINT32 output_bits;     /* 物理地址位宽 */
    UINT32 flags;           /* kParams* 位或 */
    UINT64 max_bo_bytes;
};
enum : UINT32 {
    kParamsHostImport         = 1,   /* BoImport 固定调用方自己的页 */
    kParamsOwnedCoherent      = 2,   /* BO 对 CPU 可缓存、对 GPU 写回共享 */
    kParamsMemoryPressure     = 4,   /* 系统给不出上一块用户 BO：把缓存的 BO 交还 */
    kParamsSubmitManifest     = 8,   /* 接受方法 19（SubmitManifest） */
    kParamsSubmitManifestSeed = 16,  /* 方法 19 携带 24 B cpu_tag + 方法 20 */
    kParamsStatusPage         = 32,  /* 方法 21 的 4 KiB RO 状态页（我们暂不提供） */
};

/* ---- BO 分配/导入/映射/释放 ------------------------------------------ */
struct BoAlloc {
    UINT64 bytes;           /* 4 KiB 整数倍，<= max_bo_bytes */
    UINT32 align_log2;      /* 12..24 */
    UINT32 contiguous;      /* 1 = 必须一段连续物理 */
};
struct BoAllocReply {
    UINT64 handle;          /* 不透明、非零；释放时回传 */
};
struct BoImport {
    UINT64 address;         /* 调用方地址，4 KiB 对齐 */
    UINT64 bytes;           /* 4 KiB 整数倍 */
};
struct BoMap {
    UINT64 handle;
    UINT64 iova;            /* 4 KiB 对齐，必须落在挂载窗口内 */
    UINT32 permissions;     /* bit0 读（必需），bit1 写 */
    UINT32 writeback;       /* 0 普通非一致，1 写回/写分配 */
    UINT32 shareability;    /* 2 outer，3 inner */
    UINT32 reserved;        /* 必须 0 */
};
struct BoMapReply {
    UINT64 iova;
};
struct BoFree {
    UINT64 handle;
};

/* ---- 提交 ----------------------------------------------------------- */
struct SubmitBuffer {
    UINT64 handle;
    UINT64 iova;
    UINT64 bytes;           /* 4 字节整数倍；dword 数 = bytes / 4 */
};
struct Submit {
    UINT32 buffer_count;    /* 1..kMaxBuffers */
    UINT32 reserved;        /* 必须 0 */
    UINT64 queue;           /* 打开的队列；0 表示 open() 时创建的那个 */
    UINT64 wait_fence;      /* 0 或本客户端更早的 fence */
    UINT64 wait_timeout_ns; /* 仅在 wait_fence 非零时使用 */
    SubmitBuffer buffers[kMaxBuffers];
};
struct SubmitReply {
    UINT64 fence;           /* 非零 CP 时间戳值 */
};
struct WaitFence {
    UINT64 fence;
    UINT64 timeout_ns;      /* 0 = 只轮询一次 */
};

/* ---- 时间与状态 ------------------------------------------------------ */
struct Timestamp {
    UINT64 ticks;           /* GPU always-on 计数器 */
};
struct Status {
    UINT64 faults;          /* 单调递增；变化表示上下文丢失 */
    UINT64 suspends;        /* 单调递增的挂起/复位次数 */
};

/* ---- 元数据（每 BO 一段） -------------------------------------------- */
struct Metadata {
    UINT64 handle;
    UINT32 bytes;           /* set: 长度；get: 请求容量 */
    UINT32 reserved;
    char text[kMetadataBytes];
};

/* ---- CPU 映射 ------------------------------------------------------- */
struct BoCpuMap {
    UINT64 handle;
};
struct BoCpuMapReply {
    UINT32 token;           /* 交给 IOConnectMapMemory64 作为 type */
    UINT32 reserved;
    UINT64 bytes;
};
struct BoCpuUnmap {
    UINT64 handle;
    UINT32 token;           /* 与 map 返回的 token 完全一致 */
    UINT32 reserved;
};

/* ---- 队列（我们只记账，单 ring） ------------------------------------- */
struct Queue {
    UINT64 queue;           /* create 传 0；close 传已打开的 id */
};
struct QueueReply {
    UINT64 queue;
};

/* ---- 优先级与 note --------------------------------------------------- */
struct Priority {
    UINT32 foreground;      /* 0..5（3 拒绝） */
    UINT32 background;
};
struct Note {
    UINT32 kind;            /* 1 pass，2 pipeline */
    UINT32 count;           /* 使用的 word 数，<= kNoteWords */
    UINT32 words[kNoteWords];
};

/* ---- manifest（方法 19）：Submit 的精确前缀 + 访问清单 ---------------- */
enum : UINT32 {
    kManifestFlagHasManifest = 1u << 0,
    kManifestFlagComplete    = 1u << 1,
    kManifestFlagHasCpuTags  = 1u << 2,
    kManifestFlagKnownMask   = 0x0000ff07u,
    kManifestReasonShift     = 8,
    kManifestReasonMask      = 0xffu,
    kAccessFlagRead          = 1u << 30,
    kAccessFlagWrite         = 1u << 31,
    kAccessPageCountMask     = 0x3fffffffu,
};
struct SubmitAccessLegacy {
    UINT64 handle;
    UINT32 offset_pages;
    UINT32 pages_and_flags;
};
struct SubmitAccess {
    UINT64 handle;
    UINT32 offset_pages;
    UINT32 pages_and_flags;
    UINT64 cpu_tag;
};
struct SubmitManifest {
    Submit base;                                                  /* 3104 B 精确前缀 */
    UINT32 manifest_flags;
    UINT32 access_count;                                          /* 0..kMaxManifestAccesses */
    UINT64 manifest_seq;
    SubmitAccess accesses[kMaxManifestAccesses];
};

/* ---- surface 代际（方法 20） ---------------------------------------- */
struct SurfaceGenQuery {
    UINT64 handle;
};
struct SurfaceGenReply {
    UINT64 gen;
};

/* ---- 设备信息（方法 15）：64 B / 12 字段 ---------------------------- */
enum : UINT32 {
    kDeviceClientIova     = 1,   /* flags：客户端自己选 BO 地址（BoMap 的 iova） */
    kDeviceCachedCoherent = 2,   /* flags：IO 一致 BO 内存存在前不使用 */
};
struct DeviceInfo {
    UINT32 chip_id;         /* ADRENO_CHIPID */
    UINT32 gmem_bytes;
    UINT64 gmem_base;       /* UCHE GMEM 窗口起点（GPU 地址） */
    UINT64 uche_trap_base;
    UINT64 va_start;        /* 客户端可映射的第一个 GPU 地址 */
    UINT64 va_size;
    UINT32 highest_bank_bit;
    UINT32 ubwc_swizzle;    /* bit0 level1，bit1 level2，bit2 level3 */
    UINT32 macrotile_mode;  /* 0 四通道，1 八通道 */
    UINT32 ubwc_version;    /* 4 = UBWC 4.0 */
    UINT32 flags;
    UINT32 reserved;        /* 必须 0 */
};

/* ---- 共享状态页（方法 21，我们暂不实现，但保留常量以便日后对齐） ----- */
enum : UINT32 {
    kStatusPageType  = 0x53544154u,   /* 'STAT'，IOConnectMapMemory64 的 type */
    kStatusPageMagic = 0x41445253u,   /* 'ADRS' */
    kStatusPageVer   = 1u,
    kStatusIrqRetire = 1u << 0,
    kStatusPoisoned  = 1u << 1,
    kStatusPreempt   = 1u << 2,
};
struct SharedStatus {
    UINT32 magic;
    UINT32 version;
    UINT32 seq;
    UINT32 flags;
    UINT32 submitted;
    UINT32 global_retired;
    UINT32 ring_retired[2];
    UINT32 fault_epoch;
    UINT32 suspends;
    UINT32 recovery_epoch;
    UINT32 reserved[5];
};

/* ---- 布局断言：与官方 NativeAdrenoABI.h 完全一致 -------------------- */
static_assert(sizeof(Params) == 24, "ABI params layout");
static_assert(sizeof(BoAlloc) == 16, "ABI alloc layout");
static_assert(sizeof(BoAllocReply) == 8, "ABI alloc reply layout");
static_assert(sizeof(SubmitManifest) <= 65536, "manifest record fits one method call");

static_assert(sizeof(BoImport) == 16, "ABI import layout");
static_assert(sizeof(BoMap) == 32, "ABI map layout");
static_assert(sizeof(BoMapReply) == 8, "ABI map reply layout");
static_assert(sizeof(BoFree) == 8, "ABI free layout");
static_assert(sizeof(SubmitBuffer) == 24, "ABI buffer layout");
static_assert(sizeof(Submit) == 32 + 24 * kMaxBuffers, "ABI submit layout");
static_assert(sizeof(SubmitReply) == 8, "ABI submit reply layout");
static_assert(sizeof(WaitFence) == 16, "ABI wait layout");
static_assert(sizeof(Timestamp) == 8, "ABI timestamp layout");
static_assert(sizeof(Status) == 16, "ABI status layout");
static_assert(sizeof(Metadata) == 80, "ABI metadata layout");
static_assert(sizeof(BoCpuMap) == 8, "ABI cpu map layout");
static_assert(sizeof(BoCpuMapReply) == 16, "ABI cpu map reply layout");
static_assert(sizeof(BoCpuUnmap) == 16, "ABI cpu unmap layout");
static_assert(sizeof(Queue) == 8, "ABI queue layout");
static_assert(sizeof(QueueReply) == 8, "ABI queue reply layout");
static_assert(sizeof(Priority) == 8, "ABI priority layout");
static_assert(sizeof(Note) == 8 + 4 * kNoteWords, "ABI note layout");
static_assert(sizeof(SubmitAccess) == 24, "ABI manifest access layout");
static_assert(sizeof(SubmitAccessLegacy) == 16, "ABI legacy manifest access layout");
static_assert(sizeof(SubmitManifest) == 4080, "ABI submit manifest layout");
static_assert(sizeof(SurfaceGenQuery) == 8, "ABI surface gen query layout");
static_assert(sizeof(SurfaceGenReply) == 8, "ABI surface gen reply layout");
static_assert(sizeof(DeviceInfo) == 64, "ABI device info layout");
static_assert(sizeof(SharedStatus) == 64, "ABI shared status layout");

} // namespace abi
} // namespace dagu_gpu
#endif
