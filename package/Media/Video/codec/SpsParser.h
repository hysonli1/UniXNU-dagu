/* SpsParser.h —— H.264 / HEVC 序列参数集解析 + `CreateDecodeDeviceOut` 填充
 *
 * 目标平台：SM8250-AC (dagu)，AppleD5500 (IRIS2) 视频解码驱动，v144 Wave 1。
 *
 * ============================ 为什么需要这个文件 ============================
 * v143 现场测试（H264H8.videodecoder + 我们的 UserClient）证明：把
 * `CreateDecodeDeviceOut` 的 `+0x10..+0x43` 全留 0，解码器就会把
 * `chroma_format_idc` 读成 0（4:0:0 单色），于是给 IOSurface 分配 `'L008'`
 * （8bpp 单平面）而**不是** `'420v'`。也就是说 +0x10 起的这 0x34 字节是
 * 「码流参数 → 像素格式/缓冲尺寸」的唯一通道，必须由 SPS 精确填出来。
 *
 * ======================= CreateDecodeDeviceOut 布局实证 ====================
 * 来源：21H461 `kernelcache.decompressed` 反汇编（byte-verified）
 *   CH264Decoder::vtable[0x50] @ 0x638f8ec
 *   CHEVCDecoder::vtable[0x50] @ 0x6369114
 * 0x48 字节，逐字段 little-endian UINT32：
 *   +0x00 field_000          (保持 0)
 *   +0x04 reserved_004       (0)
 *   +0x08 sessionId          ⚠ 由调用方填；本文件**绝不覆写** +0x00..+0x0F
 *   +0x0C reserved_00C       (0)
 *   +0x10 w_mbs              H.264 pic_width_in_mbs；HEVC width >> 4
 *   +0x14 h_mbs              H.264 (2-frame_mbs_only)*(map_units)；HEVC height >> 4
 *   +0x18 crop_flag          H.264 frame_cropping_flag；HEVC conformance_window_flag
 *   +0x1C crop_l             H.264 **未乘**的 frame_crop_left_offset；HEVC conf_win_left*SubWidthC
 *   +0x20 crop_r             H.264 **未乘**；HEVC conf_win_right*SubWidthC
 *   +0x24 crop_t             H.264 **未乘**；HEVC conf_win_top*SubHeightC
 *   +0x28 crop_b             H.264 **未乘**；HEVC conf_win_bottom*SubHeightC
 *   +0x2C full_range         VUI video_full_range_flag（无 VUI ⇒ 0）
 *   +0x30 chroma_format_idc  0=4:0:0 1=4:2:0 2=4:2:2 3=4:4:4
 *   +0x34 bit_depth_luma_minus8
 *   +0x38 bit_depth_chroma_minus8
 *   +0x3C px_w               **未裁剪**的 luma 宽（H.264 mbs<<4；HEVC luma 采样数）
 *   +0x40 px_h               **未裁剪**的 luma 高
 *   +0x44 reserved_044       (0)
 * ⚠ 两个 codec 的 crop 单位**不同**：H.264 传原始 offset（由解码器自己乘），
 *   HEVC 传**已乘** SubWidthC/SubHeightC 的像素数。这是本文件最容易写反的一处，
 *   所以 `ParsedSps` 里统一存**原始** offset，乘不乘只在 Fill... 里做一次。
 *
 * 编码约束：纯 freestanding C++17，只依赖 package/common/types.h 与同目录
 * AppleD5500Abi.h；无 STL / 无异常 / 无 RTTI / **无静态构造器** / 无堆分配。
 * 解析全程只用调用方栈上的定长状态（没有任何 sub-layer 数组），恶意/截断输入
 * 一律返回 false 而不是越界。
 */
#ifndef DAGU_VIDEO_SPS_PARSER_H
#define DAGU_VIDEO_SPS_PARSER_H

#include "types.h"
#include "AppleD5500Abi.h"

namespace dagu_video {

/* types.h 用的是 UINTN/BYTES，没有 SIZE_T；本层签名按接口契约需要这个名字，
 * 这里补一个同宽别名（重复 typedef 同类型在 C++ 里合法，与 EDK2 共存也安全）。 */
typedef UINTN SIZE_T;

/* ------------------------------ 解析结果 ---------------------------------- */
/* 纯 POD。两个 codec 共用同一份字段，语义按 `codec` 区分：
 *   - crop_left/right/top/bottom 一律是**SPS 里的原始 offset**（H.264 的
 *     frame_crop_*_offset / HEVC 的 conf_win_*_offset），都还没乘 SubWidthC；
 *   - coded_width/coded_height 是**未裁剪**的 luma 尺寸（H.264 mbs<<4）；
 *   - display_* 是扣掉 conformance/frame crop 之后的可见尺寸；
 *   - chroma_format_idc/bit_depth_* 对 H.264 baseline/main 按规范取默认
 *     (1 / 0 / 0)。
 * codec 用 d5500::CodecType 的数值（kCodecH264=2 / kCodecHEVC=3）。 */
struct ParsedSps {
    BOOL   valid;
    UINT32 codec;
    UINT32 profile_idc;
    UINT32 level_idc;
    UINT32 chroma_format_idc;
    UINT32 separate_colour_plane_flag;
    UINT32 bit_depth_luma_minus8;
    UINT32 bit_depth_chroma_minus8;
    UINT32 pic_width_mbs;
    UINT32 pic_height_mbs;
    UINT32 coded_width;
    UINT32 coded_height;
    UINT32 display_width;
    UINT32 display_height;
    UINT32 crop_flag;
    UINT32 crop_left;
    UINT32 crop_right;
    UINT32 crop_top;
    UINT32 crop_bottom;
    UINT32 video_full_range_flag;
    BOOL   interlaced;
};

/* ------------------------- chroma 采样比例换算表 --------------------------- */
/* ITU-T H.264 §6.2 / H.265 §6.2：SubWidthC/SubHeightC 由 chroma_format_idc 决定。
 * idc 0 (4:0:0) -> 1,1 ; idc 1 (4:2:0) -> 2,2 ; idc 2 (4:2:2) -> 2,1 ; idc 3 (4:4:4) -> 1,1。
 * idc > 3 是非法值，按 1,1 兜底（AdmitStream 会在更早一层拒掉它）。 */
static inline UINT32 ChromaSubWidthC(UINT32 chroma_format_idc)
{
    if (chroma_format_idc == 1u || chroma_format_idc == 2u) return 2u;
    return 1u;
}

static inline UINT32 ChromaSubHeightC(UINT32 chroma_format_idc)
{
    if (chroma_format_idc == 1u) return 2u;
    return 1u;
}

/* -------------------------------- 解析入口 -------------------------------- */
/* 三者都接受**两种**输入形态：
 *   - Annex-B：可带 3 字节 `00 00 01` 或 4 字节 `00 00 00 01` 起始码；
 *   - 裸 NAL：直接从 NAL 头开始（H.264 首字节 (b&0x1F)==7；HEVC 首字节
 *     ((b0>>1)&0x3F)==33 且紧跟 1 字节）。
 * 内部按需去掉 RBSP 的 emulation prevention（`00 00 03` → 丢掉 03）。
 * 成功时把结果写进 `*out`（`out->valid = true`、`out->codec` 已填）并返回 true；
 * 任何截断/非法值/不支持的语法都返回 false，且**不**修改 `*out`（`out` 为
 * NULL 时直接返回 false）。调用方负责把 `out` 清零或直接看返回值。 */
BOOL ParseH264Sps(const UINT8 *nal, SIZE_T len, ParsedSps *out);
BOOL ParseHevcSps(const UINT8 *nal, SIZE_T len, ParsedSps *out);
BOOL ParseSpsForCodec(UINT32 d5500_codec, const UINT8 *nal, SIZE_T len, ParsedSps *out);

/* ---------------------- 填 CreateDecodeDeviceOut（+0x10..0x44） ------------ */
/* 只写 `+0x10..+0x43` 这 0x34 字节，并把 `+0x44` 清零；`+0x00..+0x0F`
 * （含 `+0x08 sessionId`）**原样不动** —— 那是调用方自己填的会话句柄。
 * 用逐字节 little-endian 写（不经 UINT32* 指针、不做 union），因此既不违反
 * strict aliasing，也不受 host 字节序影响。`sps.valid == false` 时什么都不写。 */
VOID FillCreateDecodeDeviceOutFromSps(const ParsedSps &sps,
                                      d5500::CreateDecodeDeviceOut *out);

} /* namespace dagu_video */

#endif /* DAGU_VIDEO_SPS_PARSER_H */
