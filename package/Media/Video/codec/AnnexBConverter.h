/* AnnexBConverter.h —— avcC/hvcC → Annex-B 转换器（纯 freestanding C++17）
 *
 * 职责：
 *   1. 解析 H.264 的 AVCDecoderConfigurationRecord（avcC）与 HEVC 的
 *      HEVCDecoderConfigurationRecord（hvcC），抽出 VPS/SPS/PPS 与 nalLengthSize；
 *   2. 把一帧「长度前缀 NAL 序列」（AVCC/HVCC）转成 Annex-B；
 *   3. 在 IDR/CRA 或调用方明确要求时前置参数集；输入已是 Annex-B 时直通；
 *   4. 所有越界/截断/恶意超长/0 长度 NAL 一律返回错误码，绝不越界写。
 *
 * 编码约束：只依赖 package/common/types.h，无 STL、无异常、无 RTTI、无静态构造器。
 * 不抛异常、不做堆分配：所有输出写进调用方给的固定缓冲区。
 *
 * 输出契约：仅当返回 kOk 时 out 缓冲区内容有效（缓冲区不够时不产生半截输出）。
 */
#ifndef ANNEX_B_CONVERTER_H
#define ANNEX_B_CONVERTER_H

#include "types.h"

namespace annexb {

/* --------------------------------- 错误码 --------------------------------- */
/* 全部为负值；kOk == 0，便于 `if (st != kOk)`。 */
enum Status : INT32 {
    kOk                     = 0,
    kErrNull                = -1,   /* 指针参数为空 */
    kErrTruncated           = -2,   /* 声明长度超出剩余输入（截断/损坏） */
    kErrBadConfigVersion    = -3,   /* avcC/hvcC configurationVersion != 1 */
    kErrBadNalLengthSize    = -4,   /* lengthSizeMinusOne+1 不是 1/2/4（3 不支持） */
    kErrTooManyParamSets    = -5,   /* 参数集个数超出本实现的槽位上限 */
    kErrBadParamSetLength   = -6,   /* 参数集长度为 0 或超出记录边界 */
    kErrEmptyInput          = -7,   /* 帧输入为空 */
    kErrBufferTooSmall      = -8,   /* 输出缓冲区不够 */
    kErrZeroLengthNal       = -9,   /* 严格模式下的 0 长度 NAL */
    kErrBadRecordSize       = -10   /* 配置记录比最小结构还短 */
};

/* ------------------------------ 容量上限 -------------------------------- */
/* 这是**本实现**的槽位上限，不是规范上限；超出返回 kErrTooManyParamSets。 */
enum Limits : UINTN {
    kMaxVps = 16,   /* HEVC VPS */
    kMaxSps = 32,   /* H.264/HEVC SPS */
    kMaxPps = 32    /* H.264/HEVC PPS */
};

/* 一个参数集在**调用方缓冲区内部**的视图（不复制数据，不拥有内存）。
 * data 指向 ParseAvcC/ParseHvcC 传入的 rec 里，rec 必须比 ParamSets 活得久。 */
struct NalRef {
    const UINT8 * data;
    UINTN         size;
};

/* 两种 codec 的统一参数集容器。 */
struct ParamSets {
    BOOL     isHevc;        /* true = HEVC（hvcC 解析出来的） */
    UINT8    nalLengthSize; /* 1 / 2 / 4：长度前缀字节数 */
    UINT8    vpsCount;      /* 仅 HEVC 非 0 */
    UINT8    spsCount;
    UINT8    ppsCount;
    NalRef   vps[kMaxVps];
    NalRef   sps[kMaxSps];
    NalRef   pps[kMaxPps];
};

/* avcC 里除参数集以外的字段（H.264，ISO/IEC 14496-15 §5.3.3.1）。 */
struct AvcCInfo {
    UINT8 configurationVersion;   /* 必须 1 */
    UINT8 profileIndication;      /* AVCProfileIndication */
    UINT8 profileCompatibility;   /* profile_compatibility */
    UINT8 levelIndication;        /* AVCLevelIndication */
    UINT8 numOfSps;               /* 记录里声明的 SPS 个数（5 bit） */
    UINT8 numOfPps;               /* 记录里声明的 PPS 个数（8 bit） */
};

/* hvcC 里除参数集以外的字段（HEVC，ISO/IEC 14496-15 §8.3.3.1）。 */
struct HvcCInfo {
    UINT8  configurationVersion;      /* 必须 1 */
    UINT8  generalProfileSpace;       /* 2 bit */
    UINT8  generalTierFlag;           /* 1 bit */
    UINT8  generalProfileIdc;         /* 5 bit */
    UINT32 generalProfileCompatFlags; /* 32 bit，按大端读成 host u32 */
    UINT8  generalLevelIdc;
    UINT8  numOfArrays;               /* 记录里声明的 array 个数 */
    UINT8  vpsCount;                  /* 实际收进 ParamSets 的个数 */
    UINT8  spsCount;
    UINT8  ppsCount;
};

/* ------------------------------- 解析入口 -------------------------------- */
/* 解析 avcC（AVCDecoderConfigurationRecord）。
 * rec/size 为完整记录；ps/info 不能为空。成功时 ps->isHevc = false。 */
Status ParseAvcC(const UINT8 *rec, UINTN size, ParamSets *ps, AvcCInfo *info);

/* 解析 hvcC（HEVCDecoderConfigurationRecord）。成功时 ps->isHevc = true。 */
Status ParseHvcC(const UINT8 *rec, UINTN size, ParamSets *ps, HvcCInfo *info);

/* ------------------------------- 转换入口 -------------------------------- */

/* Annex-B 起始码宽度。 */
enum StartCode : UINT8 {
    kStartCode3 = 3,   /* 00 00 01    */
    kStartCode4 = 4    /* 00 00 00 01 */
};

struct ConvertOptions {
    /* 无条件前置参数集（首帧/关键帧/调用方显式要求时置 true）。 */
    BOOL prependParamSets;
    /* 自动判定：本帧含 IDR/CRA 时前置参数集（默认开）。 */
    BOOL autoPrependOnIdr;
    /* 输入已带 Annex-B 起始码时整帧直通（默认开）。 */
    BOOL passthroughAnnexB;
    /* 每个 NAL 前用 4 字节起始码（false = 3 字节）。 */
    BOOL useFourByteStartCode;
    /* 0 长度 NAL：true = 跳过，false = 返回 kErrZeroLengthNal。 */
    BOOL skipZeroLengthNal;
    /* 前置参数集时也带上 HEVC 的 VPS（默认开；部分解码器只吃 SPS/PPS）。 */
    BOOL includeVps;
};

/* 保守默认：4 字节起始码 + IDR 自动前置 + Annex-B 直通 + 跳过 0 长度 NAL。 */
ConvertOptions DefaultConvertOptions();

struct ConvertResult {
    UINTN    bytesWritten;      /* 写入 out 的字节数 */
    UINT32   nalCount;          /* 输出里 Annex-B NAL 的个数（含前置参数集） */
    UINT32   prefixCount;       /* 其中作为参数集前置的 NAL 个数 */
    BOOL     passthrough;       /* true = 走了 Annex-B 直通路径 */
    BOOL     sawKeyframe;       /* 输入里出现过 IDR/CRA */
};

/* 把一帧长度前缀 NAL 序列转成 Annex-B，写进 out[0..outCap)。
 *
 * 行为：
 *   - in 以 00 00 01 / 00 00 00 01 开头且 opt.passthroughAnnexB → 整段直通；
 *   - 否则按 ps.nalLengthSize 逐个读长度前缀：
 *       长度为 0 → 按 opt.skipZeroLengthNal 跳过或报错；
 *       长度超出剩余输入 → kErrTruncated（恶意超长 NAL 在此被挡住）；
 *   - 是否前置参数集：opt.prependParamSets
 *       或 (opt.autoPrependOnIdr 且本帧出现 IDR/CRA)；
 *   - 输出不够 → kErrBufferTooSmall，out 内容不保证（先算尺寸再写）。 */
Status ConvertFrame(const UINT8 *in, UINTN inSize, const ParamSets &ps,
                    const ConvertOptions &opt, UINT8 *out, UINTN outCap,
                    ConvertResult *res);

/* ------------------------------- NAL 工具 -------------------------------- */

/* H.264 nal_unit_type（header 首字节低 5 位）。 */
enum AvcNalType : UINT8 {
    kAvcNalSliceNonIdr = 1,
    kAvcNalSliceDataA  = 2,
    kAvcNalSliceDataB  = 3,
    kAvcNalSliceDataC  = 4,
    kAvcNalIdr         = 5,
    kAvcNalSei         = 6,
    kAvcNalSps         = 7,
    kAvcNalPps         = 8,
    kAvcNalAud         = 9
};

/* HEVC nal_unit_type（header 首字节的 bit7..1，即 (b >> 1) & 0x3F）。 */
enum HevcNalType : UINT8 {
    kHevcNalTrailN     = 0,
    kHevcNalTrailR     = 1,
    kHevcNalIdrWRadl   = 19,
    kHevcNalIdrNLp     = 20,
    kHevcNalCra        = 21,
    kHevcNalVps        = 32,
    kHevcNalSps        = 33,
    kHevcNalPps        = 34,
    kHevcNalAud        = 35,
    kHevcNalSeiPrefix  = 39
};

/* 从 NAL 首字节取 nal_unit_type。H.264 与 HEVC 的位布局不同：
 *   H.264: forbidden_zero(1) nal_ref_idc(2) type(5)  → b & 0x1F
 *   HEVC : forbidden_zero(1) type(6) layer_id(6) ... → (b >> 1) & 0x3F  */
UINT8 NalTypeFromHeader(BOOL isHevc, UINT8 firstByte);

/* 是否参数集（H.264 SPS/PPS；HEVC VPS/SPS/PPS）。 */
BOOL NalIsParameterSet(BOOL isHevc, UINT8 nalType);

/* 是否随机接入点（H.264 IDR=5；HEVC IDR_W_RADL=19/IDR_N_LP=20/CRA=21）。 */
BOOL NalIsKeyframe(BOOL isHevc, UINT8 nalType);

/* in 是否以 Annex-B 起始码开头（3 或 4 字节）。 */
BOOL StartsWithAnnexB(const UINT8 *in, UINTN size);

/* 返回状态码的可读名（调试/日志用；返回静态字符串，无分配）。 */
const CHAR8 *StatusName(Status st);

/* v153：从非可缓存（Normal-NC/WC，如 videocodecd 的 ring IOSurface）源向可缓存目标
 * 做源 64B 对齐的宽读拷贝（arm64 上用纯整型 128B 软件流水 ldp/stp，避开 XNU `_memcpy`
 * 的目标对齐 + 32B 非时态 ldnp/stnp，且不碰 FP/NEON、不改任何 PTE/cache 属性）。
 * 调用方须保证 [dst, dst+len) 与 [src, src+len) 不重叠。 */
VOID CopyFromUncached(UINT8 *dst, const UINT8 *src, UINTN len);

} /* namespace annexb */

#endif /* ANNEX_B_CONVERTER_H */
