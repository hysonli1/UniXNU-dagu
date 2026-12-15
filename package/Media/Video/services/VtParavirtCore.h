/* VtParavirtCore.h —— `AppleVideoToolboxParavirtualizationDriver` 的纯 C++ 协议状态机（M5.1 Wave 2）
 *
 * 目标：把 21H461 (iPadOS 17.7.11) guest 侧 `VideoToolbox` 发来的**全部** `,ver=3` 消息
 * （`encs` / `decs` / `+enc` / `eset` / `ecop` / `esup` / `esta` / `efrm` / `ecfr` / `einv` /
 * `-enc` / `Bye!`）收敛成一个 **host 可单测、零 IOKit 依赖、零静态构造器** 的类；
 * 硬件编码与 IOSurface 映射通过一张纯 POD 函数指针表（VtParavirtHostOps）注入。
 *
 * 契约来源（逐条可复核）：
 *   - _work/modules/video/m51-vtparavirt-ver3-spec.md §4–§9  —— 生命周期表、Efds/Eemt、Epba、,ver=3
 *   - services/VtParavirtWire.h                                —— vtpv 头 / para / bplist / AVCC / 分片
 *   - refs/.../QcomIris/kernel/VtHost.cpp                       —— 实际路由顺序与错误码（,ver=6，差异以 spec 为准）
 *
 * 编码约束（AGENTS.md §3.1）：只依赖 package/common/types.h 的宽度类型；无 STL、无异常、无 RTTI、
 * 无堆分配、无静态构造器（全类 POD 成员 + Init() 显式初始化）。缓冲一律由调用方提供
 * （VtParavirtScratch），因此 sizeof(VtParavirtCore) ≈ 25 KiB；对象由 IOMalloc() 承载
 * （VtParavirtService.cpp），不占 XNU 的 16 KiB 类体/内核栈预算。
 *
 * ── 并发 ────────────────────────────────────────────────────────────────────
 * 本类**不加锁**：调用方（Wave 3 的 UserClient）必须在 `client lock_` 下串行调用
 * HandleGuestMessage()/Reset()。锁序固定为 `client lock_ → g_hw_lock`，本层不接触后者
 * （硬件串行化在 ops.enc_* 的实现里完成）。
 *
 * ── 会话参数集（相对 spec 字段表的一处优化）────────────────────────────────
 * 每个会话持有自己的 `ParamSets ps`（Wire 层的固定槽位，跨帧累积，与 sheng 一致），
 * 但**不再保存 1 KiB 的 `config_record[]`**：`avcC`/`hvcC` 由 ps 现场重建（纯函数、几百字节），
 * 去重靠 `ParamSets` 的 FNV-1a 摘要 + 长度。v157 把每种参数集从 2 槽提到 4 槽（多 SPS 的
 * 真实码流不再被 kErrTooManyParams 打死），4 个会话 × (ps + 计数) ≈ 24.8 KiB；
 * 对象由 IOMalloc() 承载，不在内核栈上（保留 config_record 反而没必要，avcC 现场重建即可）。
 */
#ifndef DAGU_VT_PARAVIRT_CORE_H
#define DAGU_VT_PARAVIRT_CORE_H

#include "types.h"

#include "VtParavirtWire.h"

namespace dagu_video::vtpv {

/* ============================== 错误码 ================================= */
/* VT 侧的负错误码（spec §2.4 / E7-E15 立即数）；0 == 成功。 */
enum VtError : INT32 {
    kVTPropertyNotSupportedErr   = -12900,  /* kVTPropertyNotSupportedErr     */
    kVTParameterErr              = -12902,  /* kVTParameterErr                */
    kVTInvalidSessionErr         = -12903,  /* kVTInvalidSessionErr           */
    kVTAllocationFailedErr       = -12904,  /* kVTAllocationFailedErr         */
    kVTCouldNotFindVideoEncoderErr = -12908,/* kVTCouldNotFindVideoEncoderErr */
    kVTDeviceFailedErr           = -12911   /* kVTDeviceFailedErr             */
};

/* ============================== 规模常量 =============================== */
constexpr UINT32 kMaxEncSessions       = 4;      /* 固定槽位数（>默认并发 2，留余量） */
constexpr UINT32 kDefaultMaxSessions   = 2;      /* cfg.max_sessions 缺省值 */
constexpr UINT32 kMaxConfigRecord      = 1024;   /* avcC/hvcC 上限（现场重建用） */
constexpr UINT32 kMaxFrameDimension    = 8192;   /* ,vdi 合理性上限 */
constexpr UINT32 kMinTxMsgCapacity     = 2048;   /* tx_msg 至少装得下 Efds/encs 应答 */
constexpr UINT32 kNoHwSlot             = 0xFFFFFFFFu;
constexpr UINT32 kDefaultFps           = 30;
constexpr UINT32 kDefaultIdrPeriod     = 1;      /* 每帧 IDR（MaxKeyFrameInterval 缺省） */
constexpr UINT32 kDefaultPframes       = 29;     /* IRIS2 的 P 帧循环长度 */
constexpr UINT32 kMinBitrateBps        = 100u * 1000u;
constexpr UINT32 kMaxBitrateBps        = 50u * 1000u * 1000u;
constexpr UINT32 kMinFps               = 1;
constexpr UINT32 kMaxFps               = 120;
constexpr UINT32 kEncodeInfoAsynchronous = 1;    /* `Eemt` 的 ,efl 恒 1（spec §6.1） */
constexpr UINT32 kEncodeInfoDropped      = 3;

/* 按分辨率给默认码率（spec §7/§9.2 的 OPP 起点）：≤128p 500k、≤720p 2.5M、≤1080p 5M、其余 12M。 */
UINT32 DefaultBitrateForSize(UINT32 width, UINT32 height);

/* ============================ 宿主回调表 =============================== */
/* 一块已映射的 NV12 帧（`420v`：plane0 = Y，plane1 = 交织 CbCr）。 */
struct VtSurfaceView {
    const UINT8 *y_plane;
    UINT32       y_stride;
    const UINT8 *uv_plane;
    UINT32       uv_stride;
    UINT32       width;
    UINT32       height;
    VOID        *handle;      /* 实现方私有（IOSurface 引用等），核心层不碰 */
};

/* 一次硬件编码的结果。out_annexb 里必须是 Annex-B（含起始码），核心层负责转 AVCC。 */
struct VtEncodeFrameOut {
    UINT32 filled_len;
    BOOL   is_idr;
    UINT32 picture_type;
};

/* 纯 POD 函数指针表（ctx 由调用方透传，核心层绝不解释）。全部可空：
 * 核心层在每个调用点都做空检查，缺回调只会走错误分支，不会崩。
 *
 * enc_open：codec_fourcc 是 'avc1' 或 'hvc1'；实现方转成 iris2::codec::kH264/kHevc 并负责
 *           OPP 升档（spec §9.2）。h264_profile 是 guest `eset ProfileLevel` 解析出的
 *           H.264 profile（0 = 用实现方默认 kMain；1/2/4 = Baseline/Main/High），对 HEVC 忽略。
 *           返回 0 成功（out_hw_slot 写硬件会话号），负值按 VT 错误码透传。
 * enc_encode：surf 已由 map_surface_nv12 映射好；ts_lo 是 pts 换算出的微秒低 32 位；
 *           force_keyframe 为 true 时必须出 IDR。out_annexb/out_cap 由核心层提供。
 * map_surface_nv12：把 guest 的 IOSurfaceID 映射成 NV12 视图，expected_w/h 来自 ,vdi。
 */
struct VtParavirtHostOps {
    BOOL  (*send_to_guest)(VOID *ctx, const UINT8 *msg, UINT32 len);
    INT32 (*enc_open)(VOID *ctx, UINT32 codec_fourcc, UINT32 width, UINT32 height, UINT32 fps,
                      UINT32 bitrate, UINT32 idr_period, UINT32 pframes, UINT32 h264_profile,
                      UINT32 *out_hw_slot);
    INT32 (*enc_encode)(VOID *ctx, UINT32 hw_slot, const VtSurfaceView *surf, UINT32 ts_lo,
                        BOOL force_keyframe, UINT8 *out_annexb, UINT32 out_cap,
                        VtEncodeFrameOut *out_info);
    INT32 (*enc_flush)(VOID *ctx, UINT32 hw_slot);
    VOID  (*enc_close)(VOID *ctx, UINT32 hw_slot);
    BOOL  (*map_surface_nv12)(VOID *ctx, UINT32 surface_id, UINT32 expected_w, UINT32 expected_h,
                              VtSurfaceView *out_view);
    VOID  (*unmap_surface_nv12)(VOID *ctx, VtSurfaceView *view);
    VOID  (*log)(VOID *ctx, const CHAR8 *fmt, ...);
};

/* 外部工作缓冲（调用方提供，核心层只借用；全部可空 → 相应消息失败而不是崩）。
 * 内核侧建议：annexb ≥ 1 MiB、avcc ≥ 1 MiB、sbuf ≥ 1 MiB、tx_msg ≥ 16 KiB。 */
struct VtParavirtScratch {
    UINT8 *annexb;
    UINT32 annexb_cap;
    UINT8 *avcc;
    UINT32 avcc_cap;
    UINT8 *sbuf;
    UINT32 sbuf_cap;
    UINT8 *tx_msg;
    UINT32 tx_msg_cap;
};

/* boot-arg 落地的配置。max_sessions 夹紧到 1..kMaxEncSessions，0 → kDefaultMaxSessions。 */
struct VtParavirtConfig {
    BOOL   enable_hevc;
    UINT32 max_sessions;
};

/* 控制台/真机取证用的计数（Init 清零；Reset 不清，便于看一轮生命周期总量）。 */
struct VtParavirtStats {
    UINT32 encs_reqs;
    UINT32 decs_reqs;
    UINT32 sessions_opened;
    UINT32 sessions_active;
    UINT32 frames_received;
    UINT32 frames_emitted;
    UINT32 efds_sent;
    UINT32 fragments_sent;
    UINT32 eemt_replies;   /* guest 对 Eemt 的应答条数（kFlagGuestReply + type==Eemt） */
    UINT32 errors;
};

/* ============================== 会话表 ================================= */
/* 一次 `+enc`～`-enc` 的全部状态。POD；in_use == false 的槽位可复用。 */
struct VtEncSession {
    BOOL   in_use;
    BOOL   started;         /* esta 成功、硬件会话已开 */
    BOOL   invalidated;     /* einv 过（等 -enc 释放槽位） */
    BOOL   efds_sent;       /* 已发过 Efds（参数集摘要一致就不再发） */
    BOOL   has_hw;          /* hw_slot 有效 */
    BOOL   realtime;        /* eset RealTime（默认 false；只记录，不改编码行为） */
    UINT8  uuid[16];        /* guest UUID == 会话 ID */
    UINT32 codec;           /* 'avc1' / 'hvc1'（已归一化：hev1→hvc1、avc3→avc1） */
    UINT32 h264_profile;    /* eset ProfileLevel 解析结果：0=默认 kMain、1=Baseline、2=Main、4=High */
    UINT32 hw_slot;         /* ops.enc_open 给的硬件会话号 */
    UINT32 width;
    UINT32 height;
    UINT32 fps;
    UINT32 bitrate;
    UINT32 idr_period;
    UINT32 pframes;
    UINT32 config_hash;     /* ParamSets 的 FNV-1a 摘要（Efds 去重） */
    UINT32 config_len;      /* 最近一次生成的 avcC/hvcC 长度 */
    UINT32 next_host_req_id;/* host→guest 请求 ID（Epba/Efds/Eemt 各取一个） */
    UINT32 frame_count;     /* 本会话收到的 efrm 数 */
    /* ---- 诊断限频计数（v157；只影响 ops_.log 的条数，不影响协议行为）---- */
    UINT16 diag_eset;       /* 已打印的 eset 行数（每会话前 32 条） */
    UINT16 diag_ecop;       /* 已打印的 ecop 行数（每会话前 32 条） */
    UINT16 diag_efrm;       /* 已收到的 efrm 序号（每会话前 8 条打印） */
    UINT16 diag_drop;       /* 已打印的丢弃诊断行数（每会话前 32 条） */
    UINT16 diag_emit_fail;  /* 已打印的 Eemt 发送失败行数（每会话前 32 条） */
    ParamSets ps;           /* 跨帧累积的参数集（Wire 层固定槽位） */
};

/* ============================== 核心类 ================================= */
class VtParavirtCore {
public:
    VtParavirtCore();

    /* 绑定配置/回调/工作缓冲。可重复调用（等价于 Reset 后重建配置）。 */
    VOID Init(const VtParavirtConfig &cfg, const VtParavirtHostOps &ops, VOID *ops_ctx,
              const VtParavirtScratch &scratch);

    /* 关闭全部仍活跃的 hw_slot 并清空会话表（clientClose / `Bye!` / 重启服务时调用）。幂等。 */
    VOID Reset();

    /* 处理一条 guest→host 消息（48 B `vtpv` 头 + 原子）。surface_ids/surface_count 来自
     * selector 3 的 scalar 输入（未用槽位已在调用方过滤为 0）。坏消息只计数，不崩、不回。 */
    VOID HandleGuestMessage(const UINT8 *data, UINT32 len, const UINT32 *surface_ids,
                            UINT32 surface_count);

    const VtParavirtStats &Stats() const { return stats_; }

    /* 当前活跃（started）的硬件编码会话数 —— Wave 4 的 OPP/并发策略要读它。 */
    UINT32 ActiveSessions() const;

private:
    /* --- 消息处理（各自负责回包）--- */
    VOID HandleEncs(const VtpvHeader &h);
    VOID HandleDecs(const VtpvHeader &h);
    VOID HandlePlusEnc(const VtpvHeader &h, const UINT8 *msg, UINTN len);
    VOID HandleEset(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg, UINTN len);
    VOID HandleEcoP(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg, UINTN len);
    VOID HandleEsup(const VtpvHeader &h);
    VOID HandleEsta(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg, UINTN len);
    VOID HandleEfrm(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg, UINTN len,
                    const UINT32 *surface_ids, UINT32 surface_count);
    /* `epfr`：首帧前 PrepareToEncodeFrames 的同步请求（空负载，必须回 ,err）。 */
    VOID HandleEpfr(VtEncSession *sess, const VtpvHeader &h);
    VOID HandleEcfr(VtEncSession *sess, const VtpvHeader &h);
    VOID HandleEinv(VtEncSession *sess, const VtpvHeader &h);
    VOID HandleMinusEnc(VtEncSession *sess);

    /* --- 发送 --- */
    BOOL SendMessage(const UINT8 *msg, UINTN len);
    BOOL SendStatus(UINT32 type, UINT32 flags, const UINT8 uuid[16], UINT64 requestId, INT32 error);
    BOOL SendPlusEncReply(const UINT8 uuid[16], UINT64 requestId, INT32 error);
    BOOL SendEfrmReply(const UINT8 uuid[16], UINT64 requestId, INT32 error);
    BOOL SendEpba(VtEncSession *sess);
    BOOL SendEfds(VtEncSession *sess, const UINT8 *record, UINTN recordLen);
    /* 发出一帧：`,sbf` 可能被切多片（>16 KiB 走 flags 0x10）。width 为 0 表示丢弃帧。 */
    BOOL EmitSample(VtEncSession *sess, INT64 frame, const UINT8 pixelBufferUUID[16],
                    const UINT8 *sbuf, UINTN sbufLen, INT32 error);
    /* stage 是丢弃阶段（"enc-encode" / "annexb-avcc" / "config-record" / "sample-buffer"），
     * 只用于 ops_.log 诊断（限频每会话前 32 条），不参与协议。 */
    BOOL EmitDropped(VtEncSession *sess, INT64 frame, const UINT8 pixelBufferUUID[16], INT32 error,
                     const CHAR8 *stage);

    /* --- 会话 --- */
    VtEncSession *FindSession(const UINT8 uuid[16]);
    VtEncSession *AllocSession(const UINT8 uuid[16], UINT32 codec);
    INT32 OpenHw(VtEncSession *sess);
    VOID CloseHw(VtEncSession *sess);
    VOID ReleaseSession(VtEncSession *sess);
    UINT32 ActiveCount() const;
    /* sessions_active 是派生量（started 的会话数）：每次改会话态后重算，避免重复 esta/重复 -enc 漂移。 */
    VOID SyncActive();

    /* --- 属性 --- */
    INT32 ApplyProperty(VtEncSession *sess, const CHAR8 *key, UINTN keyLen,
                        const UINT8 *valData, UINTN valSize);

    VtParavirtConfig    cfg_;
    VtParavirtHostOps   ops_;
    VOID               *ops_ctx_;
    VtParavirtScratch   scratch_;
    VtParavirtStats     stats_;
    BOOL                ready_;
    UINT32              max_sessions_;
    /* 无会话可归的诊断限频计数（eset/ecop 早于 +enc、guest 应答）。 */
    UINT16              diag_eset_orphan_;
    UINT16              diag_ecop_orphan_;
    UINT16              diag_guest_reply_total_;
    UINT16              diag_guest_reply_nonzero_;
    UINT16              diag_unknown_msg_;   /* 已打印的 default: 未知 fourcc 行数（前 16 条） */
    VtEncSession        sessions_[kMaxEncSessions];
};

/* `ParamSets` 的 FNV-1a 摘要（Efds 去重；零分配、纯函数）。 */
UINT32 ParamSetsHash(const ParamSets &ps);

/* bplist real（4/8 字节 IEEE754）→ 非负整数（不做浮点运算，全部位运算）。
 * 用于 `eset` 的 ExpectedFrameRate（VT 常发 CFNumber real）。失败返回 false。 */
BOOL BplistRealToInt(UINT64 bits, UINT32 byteCount, INT64 &out);

/* pts（CMTime，24 B）→ 微秒低 32 位（IRIS2 的输入时间戳）。timescale<=0 时原样截断。 */
UINT32 CMTimeToMicros(const CMTimeValue &t);

}  // namespace dagu_video::vtpv

#endif  // DAGU_VT_PARAVIRT_CORE_H
