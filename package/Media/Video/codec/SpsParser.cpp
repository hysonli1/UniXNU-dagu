/* SpsParser.cpp —— H.264 / HEVC 序列参数集解析 + CreateDecodeDeviceOut 填充
 *
 * 目标平台：SM8250-AC (dagu)，AppleD5500 (IRIS2) 视频解码驱动，v144 Wave 1。
 *
 * 依据规范：
 *   H.264   ITU-T H.264 (04/2017) §7.3.2.1.1 sequence_parameter_set_rbsp()、
 *           §7.3.2.1.1.1 scaling_list()、§E.1.1 vui_parameters()
 *   HEVC    ITU-T H.265 (02/2018) §7.3.2.2.1 sps_seq_parameter_set_rbsp()、
 *           §7.3.3 profile_tier_level() / st_ref_pic_set() / scaling_list_data()、
 *           §E.2.1 vui_parameters()
 *
 * 两条硬约束：
 *   1) **零堆分配**：解析状态只有一个定长 `RbspReader` + 调用方给的 `ParsedSps`；
 *      连 HEVC 6 层的 sub-layer 标志都只是 8 元素的栈数组。
 *   2) **有界**：每一次取位都检查 pos < len，任何截断/越界立即返回 false；
 *      不存在「读完之后才发现越界」的路径（所以 fuzz 逐字节截断不会崩）。
 *
 * 关于「尽力而为」的边界（重要，别把这里的取舍当成 bug）：
 *   HEVC 的 `bit_depth_chroma_minus8` **之后**全是与本层无关的可选项
 *   （子层级 DPB 参数、PCM、RPS、long-term ref、VUI）。这些字段里唯一有用的是
 *   VUI 的 `video_full_range_flag`（填 CreateDecodeDeviceOut 的 +0x2C）。
 *   所以 core 字段（profile/level/chroma/宽高/crop/位深）一律严格解析，
 *   而 core 之后的尾部一旦碰到「需要跨集 dPoc 状态」的
 *   `inter_ref_pic_set_prediction_flag == 1` 就**干净地停下**（full_range 保持 0）
 *   并仍然算解析成功 —— 因为几何信息早就拿全了，把整条流判死会让本来能播的
 *   片子黑屏。H.264 侧没有这个问题（VUI 之前全是定长/自定界语法），所以
 *   H.264 从头到尾严格。
 */
#include "SpsParser.h"

#include "AppleD5500Abi.h"
#include "VideoCodecCaps.h"
#include "types.h"

namespace dagu_video {
namespace {

/* ============================== 小工具 ==================================== */

/* 逐字节清零：不引 <string.h>（内核侧 include 白名单只有 stdint/stddef/string，
 * 但这里连 string.h 都不需要，写死了定长结构更省事、也不会被编译器换成 memset
 * 版号依赖）。*/
VOID ZeroBytes(VOID *p, SIZE_T n)
{
    UINT8 *b = reinterpret_cast<UINT8 *>(p);
    SIZE_T i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

/* 逐字节写 little-endian u32。**不是** `*(UINT32*)p = v`：
 *   - 避免 strict-aliasing 违规（CreateDecodeDeviceOut 里那块是 UINT8 数组）；
 *   - ABI 明确是 little-endian，逐字节写在任何 host 上行为都一致，
 *     所以 host 单测得到的字节视图可以直接和 arm64 内核侧对照。 */
VOID StoreLe32(UINT8 *p, UINT32 v)
{
    p[0] = static_cast<UINT8>(v & 0xFFu);
    p[1] = static_cast<UINT8>((v >> 8) & 0xFFu);
    p[2] = static_cast<UINT8>((v >> 16) & 0xFFu);
    p[3] = static_cast<UINT8>((v >> 24) & 0xFFu);
}

/* ============================ RBSP 位读取器 =============================== */
/* 语义完全按 ITU-T H.264 §7.3.1 / H.265 §7.3.1：
 *   EBSP 里的 `00 00 03` 是 emulation_prevention_three_byte，**不进 RBSP**。
 * 本读取器在「取下一个字节」这一层就把 03 吃掉，于是上层语法解析完全不用
 * 关心字节对齐问题；顺带的好处是解析不需要预先拷贝/去转义到临时缓冲。
 *
 * 状态说明：
 *   pos      下一个**原始 EBSP** 字节下标；
 *   zero_run 已经吐出去的连续 0x00 字节数（>=2 时遇到 0x03 就丢弃该 03）；
 *   cache    已装入的位（低位有效），cache_bits = 其中还没被取走的位数。
 * 每次 RbspFill 只在 cache_bits == 0 时被调用，所以 cache 里不会有有效位被
 * 左移挤掉。 */
struct RbspReader {
    const UINT8 *data;
    UINT32       len;
    UINT32       pos;
    UINT32       zero_run;
    UINT32       cache;
    UINT32       cache_bits;
};

BOOL RbspInit(RbspReader *br, const UINT8 *data, SIZE_T len)
{
    if (br == nullptr || data == nullptr) {
        return false;
    }
    if (len == 0u || len > static_cast<SIZE_T>(0x7FFFFFFFu)) {
        return false;
    }
    br->data = data;
    br->len = static_cast<UINT32>(len);
    br->pos = 0u;
    br->zero_run = 0u;
    br->cache = 0u;
    br->cache_bits = 0u;
    return true;
}

/* 取下一个 RBSP 字节（跳过 emulation_prevention_three_byte）。 */
BOOL RbspFill(RbspReader *br)
{
    while (br->pos < br->len) {
        UINT32 b = static_cast<UINT32>(br->data[br->pos]);
        br->pos++;
        if (br->zero_run >= 2u && b == 0x03u) {
            /* 00 00 03 -> 丢掉 03，继续取真正的负载字节。
             * 计数器归零（标准解码器做法：跳过之后连续零计数重新开始，
             * 这样 00 00 03 00 00 03 这类序列不会少吃字节）。*/
            br->zero_run = 0u;
            continue;
        }
        br->zero_run = (b == 0u) ? (br->zero_run + 1u) : 0u;
        br->cache = (br->cache << 8) | b;
        br->cache_bits = 8u;
        return true;
    }
    return false;
}

BOOL RbspBit(RbspReader *br, UINT32 *bit)
{
    if (br->cache_bits == 0u) {
        if (!RbspFill(br)) {
            return false;
        }
    }
    br->cache_bits--;
    *bit = (br->cache >> br->cache_bits) & 1u;
    return true;
}

/* u(n)：n <= 32，MSB 在前。 */
BOOL RbspBits(RbspReader *br, UINT32 n, UINT32 *val)
{
    UINT32 v = 0u;
    UINT32 i;
    if (n > 32u) {
        return false;
    }
    for (i = 0u; i < n; ++i) {
        UINT32 bit = 0u;
        if (!RbspBit(br, &bit)) {
            return false;
        }
        v = (v << 1) | bit;
    }
    *val = v;
    return true;
}

BOOL RbspFlag(RbspReader *br, UINT32 *flag)
{
    return RbspBits(br, 1u, flag);
}

/* 丢弃 n 位（只做边界检查，不返回内容）。 */
BOOL RbspSkip(RbspReader *br, UINT32 n)
{
    while (n > 0u) {
        UINT32 take = (n > 32u) ? 32u : n;
        UINT32 v = 0u;
        if (!RbspBits(br, take, &v)) {
            return false;
        }
        n -= take;
    }
    return true;
}

/* ue(v)：无符号 Exp-Golomb。上限 0x7FFFFFFF —— 本层关心的所有字段都远小于它，
 * 更大的值只可能是损坏/攻击输入，直接判失败。 */
BOOL RbspUe(RbspReader *br, UINT32 *val)
{
    UINT32 zeros = 0u;
    UINT32 bit = 0u;

    for (;;) {
        if (!RbspBit(br, &bit)) {
            return false;
        }
        if (bit != 0u) {
            break;
        }
        zeros++;
        if (zeros > 31u) {
            return false;
        }
    }
    if (zeros == 0u) {
        *val = 0u;
        return true;
    }
    {
        UINT32 suffix = 0u;
        UINT64 base;
        UINT64 v;
        if (!RbspBits(br, zeros, &suffix)) {
            return false;
        }
        base = static_cast<UINT64>(1u) << zeros;   /* zeros <= 31 */
        v = base - 1u + static_cast<UINT64>(suffix);
        if (v > static_cast<UINT64>(0x7FFFFFFFu)) {
            return false;
        }
        *val = static_cast<UINT32>(v);
    }
    return true;
}

/* se(v)：有符号 Exp-Golomb，映射 0,-1,1,-2,2,... <-> 0,1,2,3,4,... */
BOOL RbspSe(RbspReader *br, INT32 *val)
{
    UINT32 k = 0u;
    if (!RbspUe(br, &k)) {
        return false;
    }
    if (k > 0x7FFFFFFEu) {
        return false;
    }
    if ((k & 1u) != 0u) {
        *val = static_cast<INT32>((k + 1u) >> 1);
    } else {
        *val = -static_cast<INT32>(k >> 1);
    }
    return true;
}

/* 把 (coef + delta + 256) 规约到 [0,255]，用 INT64 中间量防止极端 se 值溢出。
 * scaling_list / scaling_list_data 里 "nextScale = (lastScale + delta + 256) % 256"
 * 两次都要用，抽出来避免两处各写一遍。 */
UINT32 WrapCoefficient(UINT32 coef, INT32 delta)
{
    INT64 t = static_cast<INT64>(coef) + static_cast<INT64>(delta) + 256;
    t %= 256;
    if (t < 0) {
        t += 256;
    }
    return static_cast<UINT32>(t);
}

/* ---------------------------- Annex-B 定位 -------------------------------- */
/* 允许 3/4 字节起始码；没有起始码 = 裸 NAL（从 nal[0] 开始就是 NAL 头）。
 * 返回的是 NAL 头所在的偏移，由调用方按 codec 校验头字节。 */
BOOL LocateNal(const UINT8 *nal, SIZE_T len, SIZE_T *off)
{
    if (nal == nullptr || off == nullptr || len == 0u) {
        return false;
    }
    if (len >= 4u && nal[0] == 0u && nal[1] == 0u && nal[2] == 0u && nal[3] == 1u) {
        *off = 4u;
        return true;
    }
    if (len >= 3u && nal[0] == 0u && nal[1] == 0u && nal[2] == 1u) {
        *off = 3u;
        return true;
    }
    *off = 0u;
    return true;
}

/* ============================== H.264 ==================================== */

/* §7.3.2.1.1：只有这些 profile 才带 chroma_format_idc 那一组语法。 */
BOOL H264HasChromaSyntax(UINT32 profile_idc)
{
    switch (profile_idc) {
    case 100u:   /* High */
    case 110u:   /* High10 */
    case 122u:   /* High422 */
    case 244u:   /* High444 Predictive */
    case 44u:    /* CAVLC 4:4:4 Intra */
    case 83u:    /* Scalable Baseline */
    case 86u:    /* Scalable High */
    case 118u:   /* Multiview High */
    case 128u:   /* Stereo High */
    case 138u:   /* Multiview Depth High */
    case 139u:   /* Enhanced Multiview Depth High */
    case 134u:   /* MVC Depth */
    case 135u:   /* ... 与 134 同组（历史别名） */
        return true;
    default:
        return false;
    }
}

/* §7.3.2.1.1.1 scaling_list()：必须逐元素读 delta_scale（下一元素是否出现
 * 取决于 nextScale 是否为 0，所以**不能**按字节跳过）。 */
BOOL H264SkipScalingList(RbspReader *br, UINT32 size_of_list)
{
    UINT32 last_scale = 8u;
    UINT32 next_scale = 8u;
    UINT32 j;

    for (j = 0u; j < size_of_list; ++j) {
        if (next_scale != 0u) {
            INT32 delta = 0;
            if (!RbspSe(br, &delta)) {
                return false;
            }
            next_scale = WrapCoefficient(last_scale, delta);
        }
        if (next_scale != 0u) {
            last_scale = next_scale;
        }
    }
    return true;
}

/* §E.1.1 vui_parameters() 的开头三个 present 标志 + video_signal_type。
 * 只读到 video_full_range_flag 为止（后面的 timing/chroma_loc/nal_hrd 与本层无关，
 * 而且 H.264 的 VUI 是 SPS 最后一个语法元素，不读也不会错位）。 */
BOOL H264ParseVuiFullRange(RbspReader *br, UINT32 *full_range)
{
    UINT32 flag = 0u;

    *full_range = 0u;
    if (!RbspFlag(br, &flag)) {              /* aspect_ratio_info_present_flag */
        return false;
    }
    if (flag != 0u) {
        UINT32 idc = 0u;
        if (!RbspBits(br, 8u, &idc)) {       /* aspect_ratio_idc */
            return false;
        }
        if (idc == 255u) {                   /* Extended_SAR: sar_width + sar_height */
            if (!RbspSkip(br, 32u)) {
                return false;
            }
        }
    }
    if (!RbspFlag(br, &flag)) {              /* overscan_info_present_flag */
        return false;
    }
    if (flag != 0u) {
        if (!RbspSkip(br, 1u)) {             /* overscan_appropriate_flag */
            return false;
        }
    }
    if (!RbspFlag(br, &flag)) {              /* video_signal_type_present_flag */
        return false;
    }
    if (flag != 0u) {
        if (!RbspSkip(br, 3u)) {             /* video_format */
            return false;
        }
        if (!RbspFlag(br, full_range)) {     /* video_full_range_flag */
            return false;
        }
    }
    return true;
}

/* 由 mb 尺寸 + crop 算出 coded/display 尺寸。
 * crop 单位按 §7.4.2.1.1：
 *   ChromaArrayType == 0 -> CropUnitX = 1,                      CropUnitY = 2 - frame_mbs_only
 *   否则                 -> CropUnitX = SubWidthC,              CropUnitY = SubHeightC * (2 - frame_mbs_only)
 * crop 超出 coded 尺寸时**钳到 coded 尺寸**（不让 display 变 0 或下溢）。 */
VOID H264ComputeGeometry(ParsedSps *sps, UINT32 frame_mbs_only)
{
    UINT32 chroma_array_type = (sps->separate_colour_plane_flag != 0u)
                                   ? 0u
                                   : sps->chroma_format_idc;
    UINT32 crop_unit_x;
    UINT32 crop_unit_y;
    UINT32 crop_x;
    UINT32 crop_y;
    UINT32 coded_w = sps->pic_width_mbs << 4;
    UINT32 coded_h = sps->pic_height_mbs << 4;

    if (chroma_array_type == 0u) {
        crop_unit_x = 1u;
        crop_unit_y = 2u - frame_mbs_only;
    } else {
        crop_unit_x = ChromaSubWidthC(chroma_array_type);
        crop_unit_y = ChromaSubHeightC(chroma_array_type) * (2u - frame_mbs_only);
    }
    sps->coded_width = coded_w;
    sps->coded_height = coded_h;

    crop_x = crop_unit_x * (sps->crop_left + sps->crop_right);
    crop_y = crop_unit_y * (sps->crop_top + sps->crop_bottom);
    sps->display_width = (crop_x < coded_w) ? (coded_w - crop_x) : coded_w;
    sps->display_height = (crop_y < coded_h) ? (coded_h - crop_y) : coded_h;
}

} /* anonymous namespace */

/* ------------------------------ H.264 SPS -------------------------------- */
BOOL ParseH264Sps(const UINT8 *nal, SIZE_T len, ParsedSps *out)
{
    ParsedSps sps;
    RbspReader br;
    SIZE_T off = 0u;
    UINT32 v = 0u;
    UINT32 frame_mbs_only = 1u;
    UINT32 sps_id = 0u;

    if (out == nullptr) {
        return false;
    }
    if (!LocateNal(nal, len, &off)) {
        return false;
    }
    if (len - off < 1u) {
        return false;
    }
    if ((nal[off] & 0x80u) != 0u) {          /* forbidden_zero_bit */
        return false;
    }
    if ((nal[off] & 0x1Fu) != 7u) {          /* nal_unit_type == 7 (SPS) */
        return false;
    }
    ZeroBytes(&sps, sizeof(sps));
    sps.codec = d5500::kCodecH264;
    if (!RbspInit(&br, nal + off + 1u, len - off - 1u)) {
        return false;
    }

    /* profile_idc / constraint_set0..5 + reserved_zero_2bits / level_idc */
    if (!RbspBits(&br, 8u, &sps.profile_idc)) {
        return false;
    }
    if (!RbspSkip(&br, 8u)) {
        return false;
    }
    if (!RbspBits(&br, 8u, &sps.level_idc)) {
        return false;
    }
    if (!RbspUe(&br, &sps_id)) {
        return false;
    }
    if (sps_id != 0u) {
        /* sps id 合法域 0..31；本实现只接 0，多个 SPS 由上层分别调用。 */
        if (sps_id > 31u) {
            return false;
        }
    }

    if (H264HasChromaSyntax(sps.profile_idc)) {
        if (!RbspUe(&br, &v) || v > 3u) {    /* chroma_format_idc */
            return false;
        }
        sps.chroma_format_idc = v;
        if (v == 3u) {
            if (!RbspFlag(&br, &sps.separate_colour_plane_flag)) {
                return false;
            }
        }
        if (!RbspUe(&br, &v) || v > 6u) {    /* bit_depth_luma_minus8 (0..6) */
            return false;
        }
        sps.bit_depth_luma_minus8 = v;
        if (!RbspUe(&br, &v) || v > 6u) {    /* bit_depth_chroma_minus8 */
            return false;
        }
        sps.bit_depth_chroma_minus8 = v;
        if (!RbspSkip(&br, 1u)) {            /* qpprime_y_zero_transform_bypass_flag */
            return false;
        }
        if (!RbspFlag(&br, &v)) {            /* seq_scaling_matrix_present_flag */
            return false;
        }
        if (v != 0u) {
            UINT32 list_count = (sps.chroma_format_idc != 3u) ? 8u : 12u;
            UINT32 i;
            for (i = 0u; i < list_count; ++i) {
                UINT32 present = 0u;
                if (!RbspFlag(&br, &present)) {
                    return false;
                }
                if (present != 0u) {
                    /* i < 6 -> 4x4 (16 个系数)，否则 8x8 (64 个) */
                    if (!H264SkipScalingList(&br, (i < 6u) ? 16u : 64u)) {
                        return false;
                    }
                }
            }
        }
    } else {
        /* Baseline / Main / Extended：规范默认 4:2:0 8-bit。 */
        sps.chroma_format_idc = 1u;
        sps.bit_depth_luma_minus8 = 0u;
        sps.bit_depth_chroma_minus8 = 0u;
    }

    if (!RbspUe(&br, &v) || v > 12u) {       /* log2_max_frame_num_minus4 */
        return false;
    }
    if (!RbspUe(&br, &v) || v > 2u) {        /* pic_order_cnt_type */
        return false;
    }
    if (v == 0u) {
        if (!RbspUe(&br, &sps_id) || sps_id > 12u) {   /* log2_max_pic_order_cnt_lsb_minus4 */
            return false;
        }
    } else if (v == 1u) {
        UINT32 cycle = 0u;
        UINT32 i;
        INT32 se = 0;
        if (!RbspSkip(&br, 1u)) {            /* delta_pic_order_always_zero_flag */
            return false;
        }
        if (!RbspSe(&br, &se)) {             /* offset_for_non_ref_pic */
            return false;
        }
        if (!RbspSe(&br, &se)) {             /* offset_for_top_to_bottom_field */
            return false;
        }
        if (!RbspUe(&br, &cycle) || cycle > 255u) {    /* num_ref_frames_in_pic_order_cnt_cycle */
            return false;
        }
        for (i = 0u; i < cycle; ++i) {
            if (!RbspSe(&br, &se)) {         /* offset_for_ref_frame[i] */
                return false;
            }
        }
    }

    if (!RbspUe(&br, &sps_id) || sps_id > 16u) {       /* max_num_ref_frames */
        return false;
    }
    if (!RbspSkip(&br, 1u)) {                /* gaps_in_frame_num_value_allowed_flag */
        return false;
    }
    if (!RbspUe(&br, &v) || v > 0xFFFFu) {   /* pic_width_in_mbs_minus1 */
        return false;
    }
    sps.pic_width_mbs = v + 1u;
    if (!RbspUe(&br, &v) || v > 0xFFFFu) {   /* pic_height_in_map_units_minus1 */
        return false;
    }
    if (!RbspFlag(&br, &frame_mbs_only)) {   /* frame_mbs_only_flag */
        return false;
    }
    if (frame_mbs_only == 0u) {
        if (!RbspSkip(&br, 1u)) {            /* mb_adaptive_frame_field_flag */
            return false;
        }
    }
    sps.pic_height_mbs = (2u - frame_mbs_only) * (v + 1u);
    sps.interlaced = (frame_mbs_only == 0u) ? true : false;
    if (!RbspSkip(&br, 1u)) {                /* direct_8x8_inference_flag */
        return false;
    }
    if (!RbspFlag(&br, &sps.crop_flag)) {    /* frame_cropping_flag */
        return false;
    }
    if (sps.crop_flag != 0u) {
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {         /* frame_crop_left_offset */
            return false;
        }
        sps.crop_left = v;
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {         /* frame_crop_right_offset */
            return false;
        }
        sps.crop_right = v;
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {         /* frame_crop_top_offset */
            return false;
        }
        sps.crop_top = v;
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {         /* frame_crop_bottom_offset */
            return false;
        }
        sps.crop_bottom = v;
    }
    if (!RbspFlag(&br, &v)) {                /* vui_parameters_present_flag */
        return false;
    }
    if (v != 0u) {
        if (!H264ParseVuiFullRange(&br, &sps.video_full_range_flag)) {
            return false;
        }
    }

    H264ComputeGeometry(&sps, frame_mbs_only);
    if (sps.coded_width == 0u || sps.coded_height == 0u) {
        return false;
    }
    sps.valid = true;
    *out = sps;
    return true;
}

namespace {

/* =============================== HEVC ==================================== */

/* §7.3.3 profile_tier_level(profilePresentFlag=1, maxNumSubLayersMinus1)。
 * 读 88 bit 的 general 部分（8 + 32 + 48）+ 8 bit level，再按 6 层上限读
 * sub_layer 的 present 标志与数据。整个函数只用两个 8 元素栈数组。 */
BOOL HevcSkipProfileTierLevel(RbspReader *br, UINT32 max_sub_layers_minus1,
                              UINT32 *profile_idc, UINT32 *level_idc,
                              UINT32 *interlaced_src_flag)
{
    UINT32 sub_profile_present[8];
    UINT32 sub_level_present[8];
    UINT32 space_tier = 0u;
    UINT32 tier = 0u;
    UINT32 pidc = 0u;
    UINT32 flags = 0u;
    UINT32 i;

    if (max_sub_layers_minus1 > 6u) {
        return false;
    }
    for (i = 0u; i < 8u; ++i) {
        sub_profile_present[i] = 0u;
        sub_level_present[i] = 0u;
    }

    if (!RbspSkip(br, 2u)) {                     /* general_profile_space */
        return false;
    }
    if (!RbspFlag(br, &tier)) {                  /* general_tier_flag */
        return false;
    }
    if (!RbspBits(br, 5u, &pidc)) {              /* general_profile_idc */
        return false;
    }
    if (!RbspSkip(br, 32u)) {                    /* general_profile_compatibility_flag[32] */
        return false;
    }
    if (!RbspBits(br, 4u, &flags)) {             /* progressive / interlaced / non_packed / frame_only */
        return false;
    }
    if (!RbspSkip(br, 44u)) {                    /* 43 个 constraint flag + 1 个 reserved_zero_bit */
        return false;
    }
    if (!RbspBits(br, 8u, level_idc)) {          /* general_level_idc */
        return false;
    }

    for (i = 0u; i < max_sub_layers_minus1; ++i) {
        if (!RbspFlag(br, &sub_profile_present[i])) {
            return false;
        }
        if (!RbspFlag(br, &sub_level_present[i])) {
            return false;
        }
    }
    if (max_sub_layers_minus1 > 0u) {
        UINT32 reserved_count = 8u - max_sub_layers_minus1;
        if (!RbspSkip(br, 2u * reserved_count)) {  /* reserved_zero_2bits[i] */
            return false;
        }
    }
    for (i = 0u; i < max_sub_layers_minus1; ++i) {
        if (sub_profile_present[i] != 0u) {
            if (!RbspSkip(br, 88u)) {               /* 该层完整一份 profile 语法 */
                return false;
            }
        }
        if (sub_level_present[i] != 0u) {
            if (!RbspSkip(br, 8u)) {                /* sub_layer_level_idc */
                return false;
            }
        }
    }

    *profile_idc = pidc;
    /* 4 bit 顺序（MSB 先读）：progressive(3) interlaced(2) non_packed(1) frame_only(0)。
     * HEVC 没有场编码，这个标志只作为「源素材本来是隔行」的信息位，
     * 不改变 AdmitStream 的判定（HEVC 的 ParsedSps.interlaced 恒为 false）。*/
    *interlaced_src_flag = (flags >> 2) & 1u;
    (void)space_tier;
    (void)tier;
    return true;
}

/* §7.3.4 scaling_list_data()：4 个 sizeId × (sizeId==3 ? 2 : 6) 个矩阵。
 * sizeId 0/1 是 4x4(16 系数)、2/3 是 8x8(64 系数)；sizeId > 1 还要先读一个
 * dc 系数。全零场景下每个矩阵只花 1 bit（pred_mode_flag=0 走 delta 分支）。 */
BOOL HevcSkipScalingListData(RbspReader *br)
{
    UINT32 size_id;
    for (size_id = 0u; size_id < 4u; ++size_id) {
        UINT32 matrix_count = (size_id == 3u) ? 2u : 6u;
        UINT32 matrix_id;
        for (matrix_id = 0u; matrix_id < matrix_count; ++matrix_id) {
            UINT32 pred_mode = 0u;
            if (!RbspFlag(br, &pred_mode)) {          /* scaling_list_pred_mode_flag */
                return false;
            }
            if (pred_mode == 0u) {
                UINT32 delta = 0u;
                if (!RbspUe(br, &delta)) {            /* scaling_list_pred_matrix_id_delta */
                    return false;
                }
            } else {
                UINT32 coef_num = (size_id == 0u) ? 16u : 64u;
                UINT32 next_coef = 8u;
                UINT32 i;
                INT32 dc = 0;
                if (size_id > 1u) {
                    if (!RbspSe(br, &dc)) {           /* scaling_list_dc_coef_minus8 */
                        return false;
                    }
                }
                for (i = 0u; i < coef_num; ++i) {
                    INT32 delta = 0;
                    if (!RbspSe(br, &delta)) {        /* scaling_list_delta_coef */
                        return false;
                    }
                    next_coef = WrapCoefficient(next_coef, delta);
                }
            }
        }
    }
    return true;
}

/* §7.3.7 st_ref_pic_set(stRpsIdx)。
 * 只实现「显式列表」分支（inter_ref_pic_set_prediction_flag == 0）；
 * 一旦遇到 idx != 0 且 inter 预测为 1，就置 *bail 并干净退出——那个分支要维护
 * 每个已解析集合的 dPoc 具体值才能算出 NumDeltaPocs，本层不需要（RPS 与
 * 几何/chroma/位深无关，丢的只是后面的 video_full_range_flag）。 */
BOOL HevcSkipStRefPicSet(RbspReader *br, UINT32 idx, BOOL *bail)
{
    UINT32 num_neg = 0u;
    UINT32 num_pos = 0u;
    UINT32 i;

    *bail = false;
    if (idx != 0u) {
        UINT32 inter = 0u;
        if (!RbspFlag(br, &inter)) {                  /* inter_ref_pic_set_prediction_flag */
            return false;
        }
        if (inter != 0u) {
            *bail = true;
            return true;
        }
    }
    if (!RbspUe(br, &num_neg) || num_neg > 16u) {     /* num_negative_pics */
        return false;
    }
    if (!RbspUe(br, &num_pos) || num_pos > 16u) {     /* num_positive_pics */
        return false;
    }
    for (i = 0u; i < num_neg; ++i) {
        UINT32 d = 0u;
        UINT32 used = 0u;
        if (!RbspUe(br, &d)) {                        /* delta_poc_s0_minus1[i] */
            return false;
        }
        if (!RbspFlag(br, &used)) {                   /* used_by_curr_pic_s0_flag[i] */
            return false;
        }
    }
    for (i = 0u; i < num_pos; ++i) {
        UINT32 d = 0u;
        UINT32 used = 0u;
        if (!RbspUe(br, &d)) {                        /* delta_poc_s1_minus1[i] */
            return false;
        }
        if (!RbspFlag(br, &used)) {                   /* used_by_curr_pic_s1_flag[i] */
            return false;
        }
    }
    return true;
}

/* H.265 §E.2.1 vui_parameters() 开头（与 H.264 同构，后面才是 HEVC 特有的
 * timing/HRD/bitstream_restriction）。只读到 video_full_range_flag。 */
BOOL HevcParseVuiFullRange(RbspReader *br, UINT32 *full_range)
{
    UINT32 flag = 0u;

    *full_range = 0u;
    if (!RbspFlag(br, &flag)) {              /* aspect_ratio_info_present_flag */
        return false;
    }
    if (flag != 0u) {
        UINT32 idc = 0u;
        if (!RbspBits(br, 8u, &idc)) {
            return false;
        }
        if (idc == 255u) {
            if (!RbspSkip(br, 32u)) {
                return false;
            }
        }
    }
    if (!RbspFlag(br, &flag)) {              /* overscan_info_present_flag */
        return false;
    }
    if (flag != 0u) {
        if (!RbspSkip(br, 1u)) {
            return false;
        }
    }
    if (!RbspFlag(br, &flag)) {              /* video_signal_type_present_flag */
        return false;
    }
    if (flag != 0u) {
        if (!RbspSkip(br, 3u)) {             /* video_format */
            return false;
        }
        if (!RbspFlag(br, full_range)) {     /* video_full_range_flag */
            return false;
        }
    }
    return true;
}

/* bit_depth_chroma_minus8 之后的全部可选语法。
 * 返回 false 只表示「流被截断/字段非法」，此时调用方按「尽力而为」处理：
 * 几何已经拿到，仍然算解析成功。 */
BOOL HevcParseTail(RbspReader *br, UINT32 max_sub_layers_minus1,
                   UINT32 log2_max_poc_lsb_minus4, UINT32 *full_range)
{
    UINT32 v = 0u;
    UINT32 i;
    UINT32 first_layer;

    /* sps_sub_layer_ordering_info_present_flag */
    if (!RbspFlag(br, &v)) {
        return false;
    }
    first_layer = (v != 0u) ? 0u : max_sub_layers_minus1;
    for (i = first_layer; i <= max_sub_layers_minus1; ++i) {
        UINT32 a = 0u, b = 0u, c = 0u;
        if (!RbspUe(br, &a)) {       /* sps_max_dec_pic_buffering_minus1[i] */
            return false;
        }
        if (!RbspUe(br, &b)) {       /* sps_max_num_reorder_pics[i] */
            return false;
        }
        if (!RbspUe(br, &c)) {       /* sps_max_latency_increase_plus1[i] */
            return false;
        }
    }
    if (!RbspUe(br, &v)) {           /* log2_min_luma_coding_block_size_minus3 */
        return false;
    }
    if (!RbspUe(br, &v)) {           /* log2_diff_max_min_luma_coding_block_size */
        return false;
    }
    if (!RbspUe(br, &v)) {           /* log2_min_luma_transform_block_size_minus2 */
        return false;
    }
    if (!RbspUe(br, &v)) {           /* log2_diff_max_min_luma_transform_block_size */
        return false;
    }
    if (!RbspUe(br, &v)) {           /* max_transform_hierarchy_depth_inter */
        return false;
    }
    if (!RbspUe(br, &v)) {           /* max_transform_hierarchy_depth_intra */
        return false;
    }
    if (!RbspFlag(br, &v)) {         /* scaling_list_enabled_flag */
        return false;
    }
    if (v != 0u) {
        UINT32 present = 0u;
        if (!RbspFlag(br, &present)) {   /* sps_scaling_list_data_present_flag */
            return false;
        }
        if (present != 0u) {
            if (!HevcSkipScalingListData(br)) {
                return false;
            }
        }
    }
    if (!RbspSkip(br, 1u)) {         /* amp_enabled_flag */
        return false;
    }
    if (!RbspSkip(br, 1u)) {         /* sample_adaptive_offset_enabled_flag */
        return false;
    }
    if (!RbspFlag(br, &v)) {         /* pcm_enabled_flag */
        return false;
    }
    if (v != 0u) {
        if (!RbspSkip(br, 8u)) {     /* pcm_sample_bit_depth_luma/chroma_minus1 各 4 bit */
            return false;
        }
        if (!RbspUe(br, &v)) {       /* log2_min_pcm_luma_coding_block_size_minus3 */
            return false;
        }
        if (!RbspUe(br, &v)) {       /* log2_diff_max_min_pcm_luma_coding_block_size */
            return false;
        }
        if (!RbspSkip(br, 1u)) {     /* pcm_loop_filter_disabled_flag */
            return false;
        }
    }
    if (!RbspUe(br, &v) || v > 64u) {     /* num_short_term_ref_pic_sets */
        return false;
    }
    for (i = 0u; i < v; ++i) {
        BOOL bail = false;
        if (!HevcSkipStRefPicSet(br, i, &bail)) {
            return false;
        }
        if (bail) {
            /* 交叉验证集预测：放弃 full_range（保持 0），但整条 SPS 仍算成功。 */
            return true;
        }
    }
    if (!RbspFlag(br, &v)) {         /* long_term_ref_pics_present_flag */
        return false;
    }
    if (v != 0u) {
        UINT32 num_lt = 0u;
        if (!RbspUe(br, &num_lt) || num_lt > 32u) {   /* num_long_term_ref_pics_sps */
            return false;
        }
        for (i = 0u; i < num_lt; ++i) {
            /* lt_ref_pic_poc_lsb_sps: log2_max_pic_order_cnt_lsb_minus4 + 4 bit */
            if (!RbspSkip(br, log2_max_poc_lsb_minus4 + 4u)) {
                return false;
            }
            if (!RbspSkip(br, 1u)) {  /* used_by_curr_pic_lt_sps_flag */
                return false;
            }
        }
    }
    if (!RbspSkip(br, 1u)) {         /* sps_temporal_mvp_enabled_flag */
        return false;
    }
    if (!RbspSkip(br, 1u)) {         /* strong_intra_smoothing_enabled_flag */
        return false;
    }
    if (!RbspFlag(br, &v)) {         /* vui_parameters_present_flag */
        return false;
    }
    if (v != 0u) {
        if (!HevcParseVuiFullRange(br, full_range)) {
            *full_range = 0u;
            return true;             /* VUI 细节不认识就只丢 full_range */
        }
    }
    return true;
}

/* HEVC conformance window 的 CropUnit 与 H.264 同构（SubWidthC/SubHeightC），
 * 但 HEVC 没有 frame_mbs_only（恒为帧编码），所以 CropUnitY == SubHeightC。*/
VOID HevcComputeGeometry(ParsedSps *sps)
{
    UINT32 crop_unit_x = ChromaSubWidthC(sps->chroma_format_idc);
    UINT32 crop_unit_y = ChromaSubHeightC(sps->chroma_format_idc);
    UINT32 crop_x = crop_unit_x * (sps->crop_left + sps->crop_right);
    UINT32 crop_y = crop_unit_y * (sps->crop_top + sps->crop_bottom);
    UINT32 coded_w = sps->coded_width;
    UINT32 coded_h = sps->coded_height;

    sps->display_width = (crop_x < coded_w) ? (coded_w - crop_x) : coded_w;
    sps->display_height = (crop_y < coded_h) ? (coded_h - crop_y) : coded_h;
}

} /* anonymous namespace */

/* ------------------------------- HEVC SPS -------------------------------- */
BOOL ParseHevcSps(const UINT8 *nal, SIZE_T len, ParsedSps *out)
{
    ParsedSps sps;
    RbspReader br;
    SIZE_T off = 0u;
    UINT32 v = 0u;
    UINT32 max_sub_layers_minus1 = 0u;
    UINT32 interlaced_src = 0u;
    UINT32 log2_max_poc_lsb_minus4 = 0u;
    UINT32 full_range = 0u;

    if (out == nullptr) {
        return false;
    }
    if (!LocateNal(nal, len, &off)) {
        return false;
    }
    if (len - off < 2u) {
        return false;
    }
    if ((nal[off] & 0x80u) != 0u) {              /* forbidden_zero_bit */
        return false;
    }
    if (((nal[off] >> 1) & 0x3Fu) != 33u) {      /* nal_unit_type == 33 (SPS) */
        return false;
    }
    ZeroBytes(&sps, sizeof(sps));
    sps.codec = d5500::kCodecHEVC;
    if (!RbspInit(&br, nal + off + 2u, len - off - 2u)) {
        return false;
    }

    if (!RbspSkip(&br, 4u)) {                    /* sps_video_parameter_set_id */
        return false;
    }
    if (!RbspBits(&br, 3u, &max_sub_layers_minus1)) {   /* sps_max_sub_layers_minus1 */
        return false;
    }
    if (max_sub_layers_minus1 > 6u) {
        return false;
    }
    if (!RbspSkip(&br, 1u)) {                    /* sps_temporal_id_nesting_flag */
        return false;
    }
    if (!HevcSkipProfileTierLevel(&br, max_sub_layers_minus1, &sps.profile_idc,
                                  &sps.level_idc, &interlaced_src)) {
        return false;
    }
    (void)interlaced_src;   /* HEVC 无场编码：ParsedSps.interlaced 恒为 false */
    if (!RbspUe(&br, &v) || v > 15u) {           /* sps_seq_parameter_set_id */
        return false;
    }
    if (!RbspUe(&br, &v) || v > 3u) {            /* chroma_format_idc */
        return false;
    }
    sps.chroma_format_idc = v;
    if (v == 3u) {
        if (!RbspFlag(&br, &sps.separate_colour_plane_flag)) {
            return false;
        }
    }
    if (!RbspUe(&br, &sps.coded_width) || sps.coded_width > 0xFFFFu) {   /* pic_width_in_luma_samples */
        return false;
    }
    if (!RbspUe(&br, &sps.coded_height) || sps.coded_height > 0xFFFFu) { /* pic_height_in_luma_samples */
        return false;
    }
    if (sps.coded_width == 0u || sps.coded_height == 0u) {
        return false;
    }
    if (!RbspFlag(&br, &sps.crop_flag)) {        /* conformance_window_flag */
        return false;
    }
    if (sps.crop_flag != 0u) {
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {   /* conf_win_left_offset */
            return false;
        }
        sps.crop_left = v;
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {   /* conf_win_right_offset */
            return false;
        }
        sps.crop_right = v;
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {   /* conf_win_top_offset */
            return false;
        }
        sps.crop_top = v;
        if (!RbspUe(&br, &v) || v > 0xFFFFu) {   /* conf_win_bottom_offset */
            return false;
        }
        sps.crop_bottom = v;
    }
    if (!RbspUe(&br, &sps.bit_depth_luma_minus8) || sps.bit_depth_luma_minus8 > 6u) {
        return false;
    }
    if (!RbspUe(&br, &sps.bit_depth_chroma_minus8) || sps.bit_depth_chroma_minus8 > 6u) {
        return false;
    }
    /* ---- 到这里 core 字段全齐（几何/chroma/位深）；下面是尽力而为的尾部 ---- */
    if (!RbspUe(&br, &log2_max_poc_lsb_minus4) || log2_max_poc_lsb_minus4 > 12u) {
        return false;    /* 这一个字段紧跟 core，仍按严格处理 */
    }
    /* 尾部解析失败不影响成功：full_range 保持 0。 */
    (void)HevcParseTail(&br, max_sub_layers_minus1, log2_max_poc_lsb_minus4, &full_range);
    sps.video_full_range_flag = full_range;
    sps.interlaced = false;

    /* CreateDecodeDeviceOut 的 +0x10/+0x14 对 HEVC 是 luma 采样数 >> 4。 */
    sps.pic_width_mbs = sps.coded_width >> 4;
    sps.pic_height_mbs = sps.coded_height >> 4;
    HevcComputeGeometry(&sps);

    sps.valid = true;
    *out = sps;
    return true;
}

/* ------------------------------ codec 分发 ------------------------------- */
BOOL ParseSpsForCodec(UINT32 d5500_codec, const UINT8 *nal, SIZE_T len, ParsedSps *out)
{
    switch (d5500_codec) {
    case d5500::kCodecH264:
        return ParseH264Sps(nal, len, out);
    case d5500::kCodecHEVC:
        return ParseHevcSps(nal, len, out);
    default:
        return false;
    }
}

/* --------------------- 填 CreateDecodeDeviceOut +0x10..+0x44 -------------- */
VOID FillCreateDecodeDeviceOutFromSps(const ParsedSps &sps,
                                      d5500::CreateDecodeDeviceOut *out)
{
    UINT32 crop_l = sps.crop_left;
    UINT32 crop_r = sps.crop_right;
    UINT32 crop_t = sps.crop_top;
    UINT32 crop_b = sps.crop_bottom;
    UINT8 *base;

    if (out == nullptr || !sps.valid) {
        return;
    }
    if (sps.codec == d5500::kCodecHEVC) {
        /* HEVC：解码器要的是**像素数**（已乘 SubWidthC/SubHeightC）。
         * H.264 则相反，要**原始** offset（解码器自己乘）。见 SpsParser.h 的表。*/
        UINT32 sub_w = ChromaSubWidthC(sps.chroma_format_idc);
        UINT32 sub_h = ChromaSubHeightC(sps.chroma_format_idc);
        crop_l = sps.crop_left * sub_w;
        crop_r = sps.crop_right * sub_w;
        crop_t = sps.crop_top * sub_h;
        crop_b = sps.crop_bottom * sub_h;
    }

    base = reinterpret_cast<UINT8 *>(out);
    StoreLe32(base + 0x10, sps.pic_width_mbs);            /* w_mbs */
    StoreLe32(base + 0x14, sps.pic_height_mbs);           /* h_mbs */
    StoreLe32(base + 0x18, sps.crop_flag);                /* crop_flag */
    StoreLe32(base + 0x1C, crop_l);                       /* crop_l */
    StoreLe32(base + 0x20, crop_r);                       /* crop_r */
    StoreLe32(base + 0x24, crop_t);                       /* crop_t */
    StoreLe32(base + 0x28, crop_b);                       /* crop_b */
    StoreLe32(base + 0x2C, sps.video_full_range_flag);    /* full_range */
    StoreLe32(base + 0x30, sps.chroma_format_idc);        /* chroma_format_idc */
    StoreLe32(base + 0x34, sps.bit_depth_luma_minus8);    /* bit_depth_luma_minus8 */
    StoreLe32(base + 0x38, sps.bit_depth_chroma_minus8);  /* bit_depth_chroma_minus8 */
    StoreLe32(base + 0x3C, sps.coded_width);              /* px_w（未裁剪） */
    StoreLe32(base + 0x40, sps.coded_height);             /* px_h（未裁剪） */
    StoreLe32(base + 0x44, 0u);                           /* reserved_044 */
    /* +0x00..+0x0F（field_000 / reserved / sessionId / reserved）**不动**。 */
}

/* ------------------------------- 准入判定 -------------------------------- */
/* 尺寸判据（v149 起完全对齐 kona msm_vidc，宽高比无关）：
 *   (1) 逐边独立区间：`min_w <= w <= max_w` 且 `min_h <= h <= max_h`，两条边
 *       的上限都是 4096 —— **没有**「短边 <= 2160」这种 16:9 思维的钳制。
 *       v143 现场踩过只看 `w<=max_w && h<=max_h` 会把竖屏判错；v148b 现场又
 *       踩过反向的错：长边/短边判据把 4K30 HEVC 的 3840x2176（CTU 对齐后
 *       coded_height=2176、crop_bottom=16）判成 admit=-6，真机 AppleD5500
 *       直接拒开 sel0。2160 是 16:9 的显示高度，不是硬件上限。
 *   (2) 每帧宏块面积：`mbs = ceil(w/16) * ceil(h/16) <= max_mbs_per_frame`
 *       （36864 = 256*144，kona MAX_MB_PER_FRAME / NUM_MBS_4k）。这才是硬件
 *       真正约束的量：4096x2304 恰好 36864 通过，4096x2320（37120）、
 *       4096x4096（65536）、5120x2880、7680x4320 被拒。
 * 两个都按 UINT64 算，`w/h` 已经是 UINT32，所以不存在 32 位乘法溢出。 */
AdmitStatus AdmitStream(UINT32 d5500_codec, const ParsedSps &sps)
{
    const CodecCap *cap = LookupCodecCap(d5500_codec);
    UINT32 depth_bit;
    UINT32 w;
    UINT32 h;
    UINT64 mb_w;
    UINT64 mb_h;

    if (cap == nullptr) {
        return kAdmitUnsupportedCodec;
    }
    if (!sps.valid) {
        return kAdmitInvalidSps;
    }
    if (sps.codec != d5500_codec) {
        return kAdmitInvalidSps;
    }
    if (sps.separate_colour_plane_flag != 0u && !cap->allow_separate_colour_plane) {
        return kAdmitUnsupportedSeparatePlane;
    }
    if (sps.chroma_format_idc > 3u) {
        return kAdmitUnsupportedChroma;
    }
    if ((cap->chroma_mask & (static_cast<UINT32>(1u) << sps.chroma_format_idc)) == 0u) {
        return kAdmitUnsupportedChroma;
    }
    if (sps.bit_depth_luma_minus8 != sps.bit_depth_chroma_minus8) {
        return kAdmitUnsupportedBitDepth;
    }
    if (sps.bit_depth_luma_minus8 == 0u) {
        depth_bit = static_cast<UINT32>(kBitDepth8);        /* 8-bit */
    } else if (sps.bit_depth_luma_minus8 == 2u) {
        depth_bit = static_cast<UINT32>(kBitDepth10);       /* 10-bit */
    } else {
        return kAdmitUnsupportedBitDepth;                   /* 12/14-bit 不支持 */
    }
    if ((cap->bit_depth_mask & depth_bit) == 0u) {
        return kAdmitUnsupportedBitDepth;
    }
    if (sps.interlaced && !cap->allow_interlaced) {
        return kAdmitUnsupportedInterlaced;
    }
    w = sps.coded_width;
    h = sps.coded_height;
    if (w == 0u || h == 0u) {
        return kAdmitOutOfRangeSize;
    }
    if (w < cap->min_w || h < cap->min_h) {
        return kAdmitOutOfRangeSize;
    }
    /* 逐边独立上限：宽高比无关（16:9 / 9:16 / 1:1 / 4:3 / 21:9 同权）。*/
    if (w > cap->max_w || h > cap->max_h) {
        return kAdmitOutOfRangeSize;
    }
    /* 每帧宏块面积上限。UINT64 只是把「不可能溢出」写死进类型，
     * 与 Iris2BufferCalc.h 的 ComputeDecodeInputSize 同一种算法。 */
    mb_w = (static_cast<UINT64>(w) + 15u) >> 4;
    mb_h = (static_cast<UINT64>(h) + 15u) >> 4;
    if (mb_w * mb_h > static_cast<UINT64>(cap->max_mbs_per_frame)) {
        return kAdmitOutOfRangeSize;
    }
    return kAdmitOk;
}

} /* namespace dagu_video */
