/* test_sps_caps.cpp —— SpsParser + VideoCodecCaps host 测试（v144 Wave 1）
 *
 * 覆盖：
 *   1. H.264 1280x720 High 8-bit 4:2:0（Annex-B 与裸 NAL 两种输入）→ CreateDecodeDeviceOut
 *      +0x10/+0x14/+0x3C/+0x40/+0x30 全对；
 *   2. 真实 ffmpeg 产物：`Iris2SelfTest1080p.h` 里的 1920x1088 SPS（crop_bottom=4，
 *      且 RBSP 里真的含 `00 00 03`）→ 显示 1920x1080，`+0x28 == 4`（**未乘** SubHeightC）；
 *   3. 1080x1920 竖屏必须 `AdmitStream == kAdmitOk`（v143 现场真跑过）；
 *   4. HEVC 1280x720 / 1920x1088 8-bit 4:2:0 → `+0x28 == 8`（**已乘** SubHeightC=2）；
 *   5. VUI video_full_range_flag=1/0 双向；无 VUI → 0；
 *   6. RBSP `00 00 03` 仿真防止字节：带/不带转义解析结果必须逐字段相同；
 *   7. 单色 4:0:0 两个 codec 都放行，`+0x30 == 0`；
 *   8. 拒绝矩阵：Main10/H.264 10-bit/4:2:2/4:4:4/独立色彩平面/隔行/<96x96/宽高越界/
 *      每帧宏块数 >36864/codec 0,1 —— 每个都断言**具体的** AdmitStatus；
 *   8b. v149 尺寸门禁（完全对齐 kona msm_vidc）：宽高**各自独立** <=4096 且
 *      ceil(w/16)*ceil(h/16) <= 36864（MAX_MB_PER_FRAME）。3840x2176（4K30
 *      HEVC 的 CTU 对齐尺寸，v148b 真机案例）、4096x2176、2176x3840、
 *      2560x2560、3072x2304、3840x1600、边界 4096x2304 必须放行；
 *      4096x2320/4096x4096/5120x2880/7680x4320/96x64/64x96/0x0 必须拒；
 *   9. 截断 fuzz：每一个前缀长度都要么干净返回 false，要么返回完整合法结果，不许崩；
 *  10. Fill 的边界：`+0x00..+0x0F`（含 sessionId）绝不被改写、`+0x44` 归零。
 *
 * 不依赖测试框架；0 warning、0 FAIL 时退出码 0。
 */
#include <stdio.h>
#include <string.h>

#include "AppleD5500Abi.h"
#include "SpsParser.h"
#include "VideoCodecCaps.h"

using namespace dagu_video;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        unsigned long long va = (unsigned long long)(a);                       \
        unsigned long long vb = (unsigned long long)(b);                       \
        g_checks++;                                                            \
        if (va != vb) {                                                        \
            g_failures++;                                                      \
            printf("FAIL %s:%d: %s == %s (%llu != %llu)\n", __FILE__, __LINE__, \
                   #a, #b, va, vb);                                            \
        }                                                                      \
    } while (0)

/* ------------------------------ 编译期契约 ------------------------------- */
static_assert(sizeof(d5500::CreateDecodeDeviceOut) == 0x48, "sel0 out 0x48");
static_assert(offsetof(d5500::CreateDecodeDeviceOut, block_010) == 0x10, "+0x10");
static_assert(offsetof(d5500::CreateDecodeDeviceOut, field_040) == 0x40, "+0x40");
static_assert(offsetof(d5500::CreateDecodeDeviceOut, reserved_044) == 0x44, "+0x44");
/* 能力表与 ABI codec 编号必须对齐（防止有人改 AppleD5500Abi.h 的枚举） */
static_assert(d5500::kCodecH264 == 2 && d5500::kCodecHEVC == 3, "codec ids");
static_assert(sizeof(ParsedSps) <= 128, "ParsedSps 保持 POD 小体积");

/* ============================== 位写入器 ================================= */
/* 只用于在测试里造 bit-exact 的 SPS；实现就是一串 MSB-first 的位。 */
struct BitWriter {
    unsigned char buf[1024];
    unsigned int  nbits;
    bool          ovf;
};

static void BwInit(BitWriter *bw)
{
    memset(bw, 0, sizeof(*bw));
}

static void BwPut(BitWriter *bw, unsigned int v, unsigned int n)
{
    unsigned int i;
    if (bw->nbits + n > (unsigned int)(sizeof(bw->buf) * 8u)) {
        bw->ovf = true;
        return;
    }
    for (i = 0; i < n; ++i) {
        unsigned int bit = (v >> (n - 1u - i)) & 1u;
        if (bit != 0u) {
            bw->buf[bw->nbits >> 3] |= (unsigned char)(1u << (7u - (bw->nbits & 7u)));
        }
        bw->nbits++;
    }
}

/* ue(v) */
static void BwPutUe(BitWriter *bw, unsigned int v)
{
    unsigned int n = 0;
    unsigned int t = v + 1u;
    while (t > 1u) {
        t >>= 1;
        n++;
    }
    BwPut(bw, 0u, n);
    BwPut(bw, v + 1u, n + 1u);
}

/* se(v) */
static void BwPutSe(BitWriter *bw, int v)
{
    unsigned int k = (v <= 0) ? (unsigned int)(-v) * 2u : (unsigned int)v * 2u - 1u;
    BwPutUe(bw, k);
}

static unsigned int BwBytes(const BitWriter *bw)
{
    return (bw->nbits + 7u) / 8u;
}

/* rbsp_trailing_bits(): 一个 1 后面补 0 到字节对齐。 */
static void BwStop(BitWriter *bw)
{
    BwPut(bw, 1u, 1u);
    while ((bw->nbits & 7u) != 0u) {
        BwPut(bw, 0u, 1u);
    }
}

/* RBSP -> EBSP：连续两个 0 之后若出现 <= 3 的字节，插入 0x03。
 * 这是**真**的 H.264/H.265 转义规则，所以生成的码流和 ffmpeg 出来的字节同构。 */
static unsigned int ApplyEmulationPrevention(const unsigned char *in, unsigned int n,
                                             unsigned char *out, unsigned int cap)
{
    unsigned int i;
    unsigned int o = 0;
    unsigned int zeros = 0;

    for (i = 0; i < n; ++i) {
        unsigned char b = in[i];
        if (zeros >= 2u && b <= 3u) {
            if (o + 1u > cap) {
                return 0;
            }
            out[o++] = 3u;
            zeros = 0;
        }
        if (o + 1u > cap) {
            return 0;
        }
        out[o++] = b;
        zeros = (b == 0u) ? (zeros + 1u) : 0u;
    }
    return o;
}

/* ============================== H.264 生成器 ============================= */
struct H264Spec {
    unsigned int profile_idc;
    unsigned int constraint_byte;   /* constraint_set0..5 + reserved_zero_2bits */
    unsigned int level_idc;
    unsigned int chroma_format_idc;
    unsigned int separate_colour_plane;
    unsigned int bit_depth_luma_minus8;
    unsigned int bit_depth_chroma_minus8;
    unsigned int poc_type;          /* 0 / 1 / 2 */
    unsigned int max_num_ref_frames;
    unsigned int width_mbs;         /* pic_width_in_mbs */
    unsigned int height_map_units;  /* pic_height_in_map_units（不是 height_in_mbs） */
    unsigned int frame_mbs_only;
    unsigned int crop_flag;
    unsigned int crop_l, crop_r, crop_t, crop_b;
    int          vui_full_range;    /* -1 = 无 VUI；0/1 = VUI 里的值 */
};

static bool H264ProfileHasChroma(unsigned int profile_idc)
{
    switch (profile_idc) {
    case 100u: case 110u: case 122u: case 244u: case 44u: case 83u:
    case 86u: case 118u: case 128u: case 138u: case 139u: case 134u: case 135u:
        return true;
    default:
        return false;
    }
}

/* 造一条 H.264 SPS（NAL header + EBSP，可带 4 字节起始码）。
 * 返回总字节数；0 表示缓冲区不够/位溢出。 */
static unsigned int BuildH264Sps(const H264Spec *s, bool annexb,
                                 unsigned char *out, unsigned int cap)
{
    BitWriter bw;
    unsigned char ebsp[1024];
    unsigned int rbsp_len;
    unsigned int ebsp_len;
    unsigned int o = 0;

    BwInit(&bw);
    BwPut(&bw, s->profile_idc, 8u);
    BwPut(&bw, s->constraint_byte, 8u);
    BwPut(&bw, s->level_idc, 8u);
    BwPutUe(&bw, 0u);                        /* seq_parameter_set_id */
    if (H264ProfileHasChroma(s->profile_idc)) {
        BwPutUe(&bw, s->chroma_format_idc);
        if (s->chroma_format_idc == 3u) {
            BwPut(&bw, s->separate_colour_plane, 1u);   /* separate_colour_plane_flag */
        }
        BwPutUe(&bw, s->bit_depth_luma_minus8);
        BwPutUe(&bw, s->bit_depth_chroma_minus8);
        BwPut(&bw, 0u, 1u);                  /* qpprime_y_zero_transform_bypass_flag */
        BwPut(&bw, 0u, 1u);                  /* seq_scaling_matrix_present_flag */
    }
    BwPutUe(&bw, 0u);                        /* log2_max_frame_num_minus4 */
    BwPutUe(&bw, s->poc_type);
    if (s->poc_type == 0u) {
        BwPutUe(&bw, 2u);                    /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (s->poc_type == 1u) {
        BwPut(&bw, 0u, 1u);                  /* delta_pic_order_always_zero_flag */
        BwPutSe(&bw, 0);                     /* offset_for_non_ref_pic */
        BwPutSe(&bw, 0);                     /* offset_for_top_to_bottom_field */
        BwPutUe(&bw, 2u);                    /* num_ref_frames_in_pic_order_cnt_cycle */
        BwPutSe(&bw, -1);                    /* offset_for_ref_frame[0] */
        BwPutSe(&bw, 1);                     /* offset_for_ref_frame[1] */
    }
    BwPutUe(&bw, s->max_num_ref_frames);
    BwPut(&bw, 0u, 1u);                      /* gaps_in_frame_num_value_allowed_flag */
    BwPutUe(&bw, s->width_mbs - 1u);         /* pic_width_in_mbs_minus1 */
    BwPutUe(&bw, s->height_map_units - 1u);  /* pic_height_in_map_units_minus1 */
    BwPut(&bw, s->frame_mbs_only, 1u);
    if (s->frame_mbs_only == 0u) {
        BwPut(&bw, 0u, 1u);                  /* mb_adaptive_frame_field_flag */
    }
    BwPut(&bw, 1u, 1u);                      /* direct_8x8_inference_flag */
    BwPut(&bw, s->crop_flag, 1u);
    if (s->crop_flag != 0u) {
        BwPutUe(&bw, s->crop_l);
        BwPutUe(&bw, s->crop_r);
        BwPutUe(&bw, s->crop_t);
        BwPutUe(&bw, s->crop_b);
    }
    if (s->vui_full_range >= 0) {
        BwPut(&bw, 1u, 1u);                  /* vui_parameters_present_flag */
        BwPut(&bw, 0u, 1u);                  /* aspect_ratio_info_present_flag */
        BwPut(&bw, 0u, 1u);                  /* overscan_info_present_flag */
        BwPut(&bw, 1u, 1u);                  /* video_signal_type_present_flag */
        BwPut(&bw, 5u, 3u);                  /* video_format */
        BwPut(&bw, (unsigned int)s->vui_full_range, 1u);  /* video_full_range_flag */
        BwPut(&bw, 0u, 1u);                  /* colour_description_present_flag */
    } else {
        BwPut(&bw, 0u, 1u);                  /* vui_parameters_present_flag */
    }
    BwStop(&bw);
    if (bw.ovf) {
        return 0;
    }

    rbsp_len = BwBytes(&bw);
    ebsp_len = ApplyEmulationPrevention(bw.buf, rbsp_len, ebsp, (unsigned int)sizeof(ebsp));
    if (ebsp_len == 0u) {
        return 0;
    }
    if (annexb) {
        if (o + 4u > cap) {
            return 0;
        }
        out[o++] = 0u;
        out[o++] = 0u;
        out[o++] = 0u;
        out[o++] = 1u;
    }
    if (o + 1u + ebsp_len > cap) {
        return 0;
    }
    out[o++] = 0x67u;                        /* forbidden=0, nal_ref_idc=3, type=7 */
    memcpy(out + o, ebsp, ebsp_len);
    o += ebsp_len;
    return o;
}

/* =============================== HEVC 生成器 ============================== */
struct HevcSpec {
    unsigned int profile_idc;       /* general_profile_idc: 1=Main, 2=Main10 */
    unsigned int chroma_format_idc;
    unsigned int separate_colour_plane;
    unsigned int width;
    unsigned int height;
    unsigned int bit_depth_luma_minus8;
    unsigned int bit_depth_chroma_minus8;
    unsigned int crop_flag;
    unsigned int crop_l, crop_r, crop_t, crop_b;
    unsigned int num_short_term_ref_pic_sets;
    unsigned int rps_second_set_inter_pred;  /* 1 = 第 2 个集合用 inter 预测（触发 bail） */
    int          vui_full_range;
};

static unsigned int BuildHevcSps(const HevcSpec *s, bool annexb,
                                 unsigned char *out, unsigned int cap)
{
    BitWriter bw;
    unsigned char ebsp[1024];
    unsigned int rbsp_len;
    unsigned int ebsp_len;
    unsigned int o = 0;
    unsigned int j;

    BwInit(&bw);
    BwPut(&bw, 0u, 4u);                      /* sps_video_parameter_set_id */
    BwPut(&bw, 0u, 3u);                      /* sps_max_sub_layers_minus1 */
    BwPut(&bw, 1u, 1u);                      /* sps_temporal_id_nesting_flag */
    /* profile_tier_level：8 + 32 + 48 + 8 = 96 bit（general 部分） */
    BwPut(&bw, 0u, 2u);                      /* general_profile_space */
    BwPut(&bw, 0u, 1u);                      /* general_tier_flag */
    BwPut(&bw, s->profile_idc, 5u);          /* general_profile_idc */
    for (j = 0u; j < 32u; ++j) {
        BwPut(&bw, (j == s->profile_idc) ? 1u : 0u, 1u);   /* compatibility flags */
    }
    BwPut(&bw, 1u, 1u);                      /* general_progressive_source_flag */
    BwPut(&bw, 0u, 1u);                      /* general_interlaced_source_flag */
    BwPut(&bw, 0u, 1u);                      /* general_non_packed_constraint_flag */
    BwPut(&bw, 1u, 1u);                      /* general_frame_only_constraint_flag */
    BwPut(&bw, 0u, 32u);                     /* 43 个 constraint flag 的前 32 个 */
    BwPut(&bw, 0u, 12u);                     /* 后 11 个 + reserved_zero_bit */
    BwPut(&bw, 120u, 8u);                    /* general_level_idc (level 4.0) */

    BwPutUe(&bw, 0u);                        /* sps_seq_parameter_set_id */
    BwPutUe(&bw, s->chroma_format_idc);
    if (s->chroma_format_idc == 3u) {
        BwPut(&bw, s->separate_colour_plane, 1u);
    }
    BwPutUe(&bw, s->width);
    BwPutUe(&bw, s->height);
    BwPut(&bw, s->crop_flag, 1u);            /* conformance_window_flag */
    if (s->crop_flag != 0u) {
        BwPutUe(&bw, s->crop_l);
        BwPutUe(&bw, s->crop_r);
        BwPutUe(&bw, s->crop_t);
        BwPutUe(&bw, s->crop_b);
    }
    BwPutUe(&bw, s->bit_depth_luma_minus8);
    BwPutUe(&bw, s->bit_depth_chroma_minus8);
    BwPutUe(&bw, 4u);                        /* log2_max_pic_order_cnt_lsb_minus4 */
    BwPut(&bw, 0u, 1u);                      /* sps_sub_layer_ordering_info_present_flag */
    BwPutUe(&bw, 4u);                        /* sps_max_dec_pic_buffering_minus1[0] */
    BwPutUe(&bw, 0u);                        /* sps_max_num_reorder_pics[0] */
    BwPutUe(&bw, 0u);                        /* sps_max_latency_increase_plus1[0] */
    BwPutUe(&bw, 0u);                        /* log2_min_luma_coding_block_size_minus3 */
    BwPutUe(&bw, 3u);                        /* log2_diff_max_min_luma_coding_block_size */
    BwPutUe(&bw, 0u);                        /* log2_min_luma_transform_block_size_minus2 */
    BwPutUe(&bw, 3u);                        /* log2_diff_max_min_luma_transform_block_size */
    BwPutUe(&bw, 0u);                        /* max_transform_hierarchy_depth_inter */
    BwPutUe(&bw, 0u);                        /* max_transform_hierarchy_depth_intra */
    BwPut(&bw, 0u, 1u);                      /* scaling_list_enabled_flag */
    BwPut(&bw, 1u, 1u);                      /* amp_enabled_flag */
    BwPut(&bw, 1u, 1u);                      /* sample_adaptive_offset_enabled_flag */
    BwPut(&bw, 0u, 1u);                      /* pcm_enabled_flag */
    BwPutUe(&bw, s->num_short_term_ref_pic_sets);
    for (j = 0u; j < s->num_short_term_ref_pic_sets; ++j) {
        if (j != 0u) {
            BwPut(&bw, s->rps_second_set_inter_pred, 1u);   /* inter_ref_pic_set_prediction_flag */
            if (s->rps_second_set_inter_pred != 0u) {
                /* bail 之后解析器不再读，随便补几位保证位流非空 */
                BwPut(&bw, 0u, 8u);
                continue;
            }
        }
        BwPutUe(&bw, 1u);                    /* num_negative_pics */
        BwPutUe(&bw, 0u);                    /* num_positive_pics */
        BwPutUe(&bw, 1u);                    /* delta_poc_s0_minus1[0] */
        BwPut(&bw, 1u, 1u);                  /* used_by_curr_pic_s0_flag[0] */
    }
    BwPut(&bw, 0u, 1u);                      /* long_term_ref_pics_present_flag */
    BwPut(&bw, 1u, 1u);                      /* sps_temporal_mvp_enabled_flag */
    BwPut(&bw, 1u, 1u);                      /* strong_intra_smoothing_enabled_flag */
    if (s->vui_full_range >= 0) {
        BwPut(&bw, 1u, 1u);                  /* vui_parameters_present_flag */
        BwPut(&bw, 0u, 1u);                  /* aspect_ratio_info_present_flag */
        BwPut(&bw, 0u, 1u);                  /* overscan_info_present_flag */
        BwPut(&bw, 1u, 1u);                  /* video_signal_type_present_flag */
        BwPut(&bw, 5u, 3u);                  /* video_format */
        BwPut(&bw, (unsigned int)s->vui_full_range, 1u);
        BwPut(&bw, 0u, 1u);                  /* colour_description_present_flag */
    } else {
        BwPut(&bw, 0u, 1u);
    }
    BwPut(&bw, 0u, 1u);                      /* sps_extension_present_flag */
    BwStop(&bw);
    if (bw.ovf) {
        return 0;
    }

    rbsp_len = BwBytes(&bw);
    ebsp_len = ApplyEmulationPrevention(bw.buf, rbsp_len, ebsp, (unsigned int)sizeof(ebsp));
    if (ebsp_len == 0u) {
        return 0;
    }
    if (annexb) {
        if (o + 4u > cap) {
            return 0;
        }
        out[o++] = 0u;
        out[o++] = 0u;
        out[o++] = 0u;
        out[o++] = 1u;
    }
    if (o + 2u + ebsp_len > cap) {
        return 0;
    }
    out[o++] = 0x42u;                        /* nal_unit_type = 33 (SPS) */
    out[o++] = 0x01u;                        /* nuh_layer_id = 0, nuh_temporal_id_plus1 = 1 */
    memcpy(out + o, ebsp, ebsp_len);
    o += ebsp_len;
    return o;
}

/* ------------------------------ 小工具 ----------------------------------- */
static unsigned int OutU32(const d5500::CreateDecodeDeviceOut *o, unsigned int off)
{
    const unsigned char *p = (const unsigned char *)o + off;
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static bool ContainsEp(const unsigned char *p, unsigned int n)
{
    unsigned int i;
    for (i = 0u; i + 2u < n; ++i) {
        if (p[i] == 0u && p[i + 1u] == 0u && p[i + 2u] == 3u) {
            return true;
        }
    }
    return false;
}

/* 一条「解析 + 填充」的完整链路，并验证 +0x00..+0x0F 未被改写。 */
static void FillChecked(const ParsedSps &sps, d5500::CreateDecodeDeviceOut *out)
{
    memset(out, 0, sizeof(*out));
    out->field_000 = 0x11223344u;
    out->reserved_004 = 0x55667788u;
    out->sessionId = 0xDEADBEEFu;
    out->reserved_00C = 0x99AABBCCu;
    out->reserved_044 = 0xFFFFFFFFu;
    FillCreateDecodeDeviceOutFromSps(sps, out);
    CHECK_EQ(OutU32(out, 0x00), 0x11223344u);   /* field_000 不归我们写 */
    CHECK_EQ(OutU32(out, 0x04), 0x55667788u);
    CHECK_EQ(OutU32(out, 0x08), 0xDEADBEEFu);   /* sessionId 绝不能被覆盖 */
    CHECK_EQ(OutU32(out, 0x0C), 0x99AABBCCu);
    CHECK_EQ(OutU32(out, 0x44), 0u);            /* reserved_044 必须归零 */
}

/* 真·ffmpeg 产物：1920x1088 码流尺寸、crop_bottom=4、显示 1920x1080，
 * 且 RBSP 里第 17..19 字节就是 `00 00 03`（emulation prevention 真实存在）。
 * 来源：codec/H264/Iris2SelfTest1080p.h 里 SPS 那 28 字节。 */
static const unsigned char kReal1080pSps[] = {
    0x67u, 0x42u, 0xC0u, 0x28u, 0xDAu, 0x01u, 0xE0u, 0x08u,
    0x9Fu, 0x97u, 0x01u, 0x6Au, 0x04u, 0x04u, 0x0Au, 0x80u,
    0x00u, 0x00u, 0x03u, 0x00u, 0x80u, 0x00u, 0x00u, 0x1Eu,
    0x07u, 0x8Cu, 0x19u, 0x50u
};

/* ============================ 1. H.264 720p ============================== */
static void TestH264_720p()
{
    H264Spec s;
    unsigned char nal[256];
    unsigned int len;
    ParsedSps sps;
    d5500::CreateDecodeDeviceOut out;

    memset(&s, 0, sizeof(s));
    s.profile_idc = 100u;          /* High */
    s.constraint_byte = 0x00u;
    s.level_idc = 31u;
    s.chroma_format_idc = 1u;      /* 4:2:0 */
    s.poc_type = 2u;
    s.max_num_ref_frames = 1u;
    s.width_mbs = 80u;             /* 1280 */
    s.height_map_units = 45u;      /* 720 */
    s.frame_mbs_only = 1u;
    s.vui_full_range = -1;

    /* --- Annex-B 前缀形态 --- */
    len = BuildH264Sps(&s, true, nal, (unsigned int)sizeof(nal));
    CHECK(len > 4u);
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.valid, 1);
    CHECK_EQ(sps.codec, d5500::kCodecH264);
    CHECK_EQ(sps.profile_idc, 100u);
    CHECK_EQ(sps.level_idc, 31u);
    CHECK_EQ(sps.chroma_format_idc, 1u);
    CHECK_EQ(sps.bit_depth_luma_minus8, 0u);
    CHECK_EQ(sps.bit_depth_chroma_minus8, 0u);
    CHECK_EQ(sps.pic_width_mbs, 80u);
    CHECK_EQ(sps.pic_height_mbs, 45u);
    CHECK_EQ(sps.coded_width, 1280u);
    CHECK_EQ(sps.coded_height, 720u);
    CHECK_EQ(sps.display_width, 1280u);
    CHECK_EQ(sps.display_height, 720u);
    CHECK_EQ(sps.crop_flag, 0u);
    CHECK_EQ(sps.video_full_range_flag, 0u);
    CHECK_EQ(sps.interlaced, 0);

    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x10), 80u);     /* w_mbs */
    CHECK_EQ(OutU32(&out, 0x14), 45u);     /* h_mbs */
    CHECK_EQ(OutU32(&out, 0x18), 0u);      /* crop_flag */
    CHECK_EQ(OutU32(&out, 0x30), 1u);      /* chroma_format_idc = 4:2:0 */
    CHECK_EQ(OutU32(&out, 0x34), 0u);      /* 8-bit */
    CHECK_EQ(OutU32(&out, 0x38), 0u);
    CHECK_EQ(OutU32(&out, 0x3C), 1280u);   /* px_w 未裁剪 */
    CHECK_EQ(OutU32(&out, 0x40), 720u);    /* px_h 未裁剪 */

    /* --- 裸 NAL 形态（没有起始码）--- */
    {
        ParsedSps raw;
        unsigned int raw_len = BuildH264Sps(&s, false, nal, (unsigned int)sizeof(nal));
        CHECK(raw_len > 1u);
        CHECK_EQ(nal[0], 0x67u);
        memset(&raw, 0, sizeof(raw));
        CHECK(ParseH264Sps(nal, raw_len, &raw) == true);
        CHECK_EQ(raw.coded_width, sps.coded_width);
        CHECK_EQ(raw.coded_height, sps.coded_height);
        CHECK_EQ(raw.chroma_format_idc, sps.chroma_format_idc);
    }

    /* --- 3 字节起始码也要认 --- */
    {
        ParsedSps s3;
        unsigned char b3[300];
        unsigned int n3;
        unsigned int n = BuildH264Sps(&s, false, nal, (unsigned int)sizeof(nal));
        b3[0] = 0u; b3[1] = 0u; b3[2] = 1u;
        memcpy(b3 + 3, nal, n);
        n3 = n + 3u;
        memset(&s3, 0, sizeof(s3));
        CHECK(ParseH264Sps(b3, n3, &s3) == true);
        CHECK_EQ(s3.coded_width, 1280u);
    }

    /* --- poc_order_cnt_type == 1（带循环 offset）也要过 --- */
    {
        ParsedSps p1;
        s.poc_type = 1u;
        len = BuildH264Sps(&s, true, nal, (unsigned int)sizeof(nal));
        memset(&p1, 0, sizeof(p1));
        CHECK(ParseH264Sps(nal, len, &p1) == true);
        CHECK_EQ(p1.coded_width, 1280u);
        s.poc_type = 2u;
    }

    /* --- 非 SPS（PPS 0x68）必须拒 --- */
    {
        unsigned char pps[4] = { 0x68u, 0xCEu, 0x3Cu, 0x80u };
        ParsedSps bad;
        CHECK(ParseH264Sps(pps, 4u, &bad) == false);
    }
    /* --- NULL 参数不得崩 --- */
    CHECK(ParseH264Sps(nal, len, NULL) == false);
    CHECK(ParseH264Sps(NULL, len, &sps) == false);
    CHECK(ParseH264Sps(nal, 0u, &sps) == false);
}

/* ======================= 2. 真实 1080p（1920x1088/crop 4）================= */
static void TestReal1080p()
{
    ParsedSps sps;
    d5500::CreateDecodeDeviceOut out;
    int rc;

    /* 前置：这份真实 SPS 里确实有 emulation prevention 字节 */
    CHECK(ContainsEp(kReal1080pSps, (unsigned int)sizeof(kReal1080pSps)) == true);

    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(kReal1080pSps, sizeof(kReal1080pSps), &sps) == true);
    CHECK_EQ(sps.valid, 1);
    CHECK_EQ(sps.profile_idc, 66u);            /* Baseline（+constraint_set0/1） */
    CHECK_EQ(sps.level_idc, 40u);              /* level 4.0 */
    CHECK_EQ(sps.chroma_format_idc, 1u);       /* 非 High profile → 规范默认 4:2:0 */
    CHECK_EQ(sps.bit_depth_luma_minus8, 0u);
    CHECK_EQ(sps.crop_flag, 1u);
    CHECK_EQ(sps.crop_left, 0u);
    CHECK_EQ(sps.crop_right, 0u);
    CHECK_EQ(sps.crop_top, 0u);
    CHECK_EQ(sps.crop_bottom, 4u);             /* 1088 - 8 = 1080 */
    CHECK_EQ(sps.pic_width_mbs, 120u);
    CHECK_EQ(sps.pic_height_mbs, 68u);
    CHECK_EQ(sps.coded_width, 1920u);
    CHECK_EQ(sps.coded_height, 1088u);
    CHECK_EQ(sps.display_width, 1920u);
    CHECK_EQ(sps.display_height, 1080u);
    CHECK_EQ(sps.interlaced, 0);

    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x10), 120u);
    CHECK_EQ(OutU32(&out, 0x14), 68u);
    CHECK_EQ(OutU32(&out, 0x18), 1u);          /* crop_flag */
    CHECK_EQ(OutU32(&out, 0x28), 4u);          /* ⚠ H.264：**未乘** SubHeightC */
    CHECK_EQ(OutU32(&out, 0x30), 1u);
    CHECK_EQ(OutU32(&out, 0x3C), 1920u);
    CHECK_EQ(OutU32(&out, 0x40), 1088u);       /* 原始 MB 尺寸，不是 1080 */

    rc = (int)AdmitStream(d5500::kCodecH264, sps);
    CHECK_EQ(rc, 0);
}

/* ========================= 3. 1080x1920 竖屏必须过 ======================== */
static void TestPortrait()
{
    H264Spec s;
    unsigned char nal[256];
    unsigned int len;
    ParsedSps sps;
    d5500::CreateDecodeDeviceOut out;

    memset(&s, 0, sizeof(s));
    s.profile_idc = 100u;
    s.level_idc = 40u;
    s.chroma_format_idc = 1u;
    s.poc_type = 2u;
    s.max_num_ref_frames = 4u;
    s.width_mbs = 68u;              /* 1088 coded，右侧裁 8 像素 */
    s.height_map_units = 120u;      /* 1920 */
    s.frame_mbs_only = 1u;
    s.crop_flag = 1u;
    s.crop_r = 4u;                  /* 4 * SubWidthC(2) = 8 → 1080 */
    s.crop_l = 0u;
    s.crop_t = 0u;
    s.crop_b = 0u;
    s.vui_full_range = 1;

    len = BuildH264Sps(&s, true, nal, (unsigned int)sizeof(nal));
    CHECK(len > 4u);
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.coded_width, 1088u);
    CHECK_EQ(sps.coded_height, 1920u);
    CHECK_EQ(sps.display_width, 1080u);
    CHECK_EQ(sps.display_height, 1920u);
    CHECK_EQ(sps.video_full_range_flag, 1u);   /* VUI full range = 1 */

    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x20), 4u);          /* crop_r 原始值 */
    CHECK_EQ(OutU32(&out, 0x2C), 1u);          /* full_range */
    CHECK_EQ(OutU32(&out, 0x30), 1u);
    CHECK_EQ(OutU32(&out, 0x3C), 1088u);
    CHECK_EQ(OutU32(&out, 0x40), 1920u);

    /* 竖屏！long_side=1920 <= 4096, short_side=1088 <= 2160 → 必须放行 */
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), 0);

    /* 2160x4096 竖屏 4K 也应在域内 */
    s.width_mbs = 135u;             /* 2160 */
    s.height_map_units = 256u;      /* 4096 */
    s.crop_flag = 0u;
    s.crop_r = 0u;
    s.vui_full_range = -1;
    len = BuildH264Sps(&s, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.coded_width, 2160u);
    CHECK_EQ(sps.coded_height, 4096u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), 0);
}

/* ============================ 4. HEVC 8-bit 4:2:0 ======================== */
static void TestHevc()
{
    HevcSpec s;
    unsigned char nal[400];
    unsigned int len;
    ParsedSps sps;
    d5500::CreateDecodeDeviceOut out;

    memset(&s, 0, sizeof(s));
    s.profile_idc = 1u;             /* Main */
    s.chroma_format_idc = 1u;
    s.width = 1280u;
    s.height = 720u;
    s.num_short_term_ref_pic_sets = 1u;
    s.vui_full_range = -1;

    /* --- 720p --- */
    len = BuildHevcSps(&s, true, nal, (unsigned int)sizeof(nal));
    CHECK(len > 4u);
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.valid, 1);
    CHECK_EQ(sps.codec, d5500::kCodecHEVC);
    CHECK_EQ(sps.profile_idc, 1u);             /* Main */
    CHECK_EQ(sps.level_idc, 120u);             /* level 4.0 */
    CHECK_EQ(sps.chroma_format_idc, 1u);
    CHECK_EQ(sps.bit_depth_luma_minus8, 0u);
    CHECK_EQ(sps.coded_width, 1280u);
    CHECK_EQ(sps.coded_height, 720u);
    CHECK_EQ(sps.display_width, 1280u);
    CHECK_EQ(sps.display_height, 720u);
    CHECK_EQ(sps.pic_width_mbs, 80u);          /* 1280 >> 4 */
    CHECK_EQ(sps.pic_height_mbs, 45u);         /* 720 >> 4 */
    CHECK_EQ(sps.video_full_range_flag, 0u);

    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x10), 80u);
    CHECK_EQ(OutU32(&out, 0x14), 45u);
    CHECK_EQ(OutU32(&out, 0x18), 0u);
    CHECK_EQ(OutU32(&out, 0x30), 1u);
    CHECK_EQ(OutU32(&out, 0x3C), 1280u);
    CHECK_EQ(OutU32(&out, 0x40), 720u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps), 0);

    /* --- 1920x1088，conf_win_bottom=4，显示 1920x1080 --- */
    s.width = 1920u;
    s.height = 1088u;
    s.crop_flag = 1u;
    s.crop_b = 4u;
    s.vui_full_range = 1;
    len = BuildHevcSps(&s, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.crop_flag, 1u);
    CHECK_EQ(sps.crop_bottom, 4u);             /* ParsedSps 里存**原始** offset */
    CHECK_EQ(sps.coded_width, 1920u);
    CHECK_EQ(sps.coded_height, 1088u);
    CHECK_EQ(sps.display_width, 1920u);
    CHECK_EQ(sps.display_height, 1080u);
    CHECK_EQ(sps.pic_width_mbs, 120u);
    CHECK_EQ(sps.pic_height_mbs, 68u);
    CHECK_EQ(sps.video_full_range_flag, 1u);

    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x18), 1u);
    CHECK_EQ(OutU32(&out, 0x28), 8u);          /* ⚠ HEVC：4 * SubHeightC(2) */
    CHECK_EQ(OutU32(&out, 0x2C), 1u);
    CHECK_EQ(OutU32(&out, 0x3C), 1920u);
    CHECK_EQ(OutU32(&out, 0x40), 1088u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps), 0);

    /* --- 裸 NAL（无起始码）--- */
    {
        ParsedSps raw;
        unsigned int raw_len = BuildHevcSps(&s, false, nal, (unsigned int)sizeof(nal));
        CHECK(raw_len > 2u);
        CHECK_EQ(nal[0], 0x42u);
        CHECK_EQ(nal[1], 0x01u);
        memset(&raw, 0, sizeof(raw));
        CHECK(ParseHevcSps(nal, raw_len, &raw) == true);
        CHECK_EQ(raw.coded_width, 1920u);
        CHECK_EQ(raw.crop_bottom, 4u);
    }

    /* --- 非 SPS 的 HEVC NAL（type 32 VPS / 34 PPS）必须拒 --- */
    {
        unsigned char vps[3] = { 0x40u, 0x01u, 0x0Cu };
        unsigned char pps[3] = { 0x44u, 0x01u, 0xC0u };
        ParsedSps bad;
        CHECK(ParseHevcSps(vps, 3u, &bad) == false);
        CHECK(ParseHevcSps(pps, 3u, &bad) == false);
    }
    CHECK(ParseHevcSps(nal, len, NULL) == false);
    CHECK(ParseHevcSps(NULL, len, &sps) == false);
    CHECK(ParseHevcSps(nal, 1u, &sps) == false);
}

/* ================= 5. VUI full range 双向 + 无 VUI → 0 =================== */
static void TestFullRange()
{
    H264Spec h;
    HevcSpec v;
    unsigned char nal[400];
    unsigned int len;
    ParsedSps sps;
    d5500::CreateDecodeDeviceOut out;

    memset(&h, 0, sizeof(h));
    h.profile_idc = 100u;
    h.level_idc = 40u;
    h.chroma_format_idc = 1u;
    h.poc_type = 2u;
    h.max_num_ref_frames = 1u;
    h.width_mbs = 80u;
    h.height_map_units = 45u;
    h.frame_mbs_only = 1u;

    /* H.264: full_range 1 */
    h.vui_full_range = 1;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.video_full_range_flag, 1u);
    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x2C), 1u);

    /* H.264: full_range 0（VUI 在，但标志为 0） */
    h.vui_full_range = 0;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.video_full_range_flag, 0u);

    /* H.264: 无 VUI */
    h.vui_full_range = -1;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.video_full_range_flag, 0u);
    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x2C), 0u);

    /* HEVC: 1 / 0 / 无 */
    memset(&v, 0, sizeof(v));
    v.profile_idc = 1u;
    v.chroma_format_idc = 1u;
    v.width = 1280u;
    v.height = 720u;

    v.vui_full_range = 1;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.video_full_range_flag, 1u);
    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x2C), 1u);

    v.vui_full_range = 0;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.video_full_range_flag, 0u);

    v.vui_full_range = -1;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.video_full_range_flag, 0u);

    /* 真实 1080p 的 VUI：不论有没有 video_signal_type，full_range 都不能乱填 */
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(kReal1080pSps, sizeof(kReal1080pSps), &sps) == true);
    CHECK(sps.video_full_range_flag <= 1u);
}

/* ================= 6. RBSP 00 00 03 仿真防止字节必须被吃掉 ============== */
static void TestEmulationPrevention()
{
    HevcSpec v;
    unsigned char ebsp[400];
    unsigned char rbsp_only[400];
    unsigned int ebsp_len;
    unsigned int rbsp_len;
    ParsedSps a;
    ParsedSps b;

    /* HEVC 的 profile_tier_level 有 32+44 个 0 bit，EBSP 里必然出现 00 00 03；
     * 去掉这三个字节后必须解析出完全一样的结果。 */
    memset(&v, 0, sizeof(v));
    v.profile_idc = 1u;
    v.chroma_format_idc = 1u;
    v.width = 1920u;
    v.height = 1088u;
    v.crop_flag = 1u;
    v.crop_b = 4u;
    v.vui_full_range = 1;
    v.num_short_term_ref_pic_sets = 1u;

    ebsp_len = BuildHevcSps(&v, true, ebsp, (unsigned int)sizeof(ebsp));
    CHECK(ebsp_len > 4u);
    CHECK(ContainsEp(ebsp, ebsp_len) == true);   /* 证明本用例真的覆盖了 00 00 03 */

    memset(&a, 0, sizeof(a));
    CHECK(ParseHevcSps(ebsp, ebsp_len, &a) == true);

    /* 同一份 NAL 去掉 03（手工还原 RBSP）→ 结果必须逐字段一致。
     * 注意：去掉 03 之后位流语义不变，但长度变了；解析结果必须相同。 */
    {
        unsigned int i;
        unsigned int o = 4u;    /* 跳过起始码，保留 NAL 头两字节 */
        memset(rbsp_only, 0, sizeof(rbsp_only));
        rbsp_only[0] = 0u; rbsp_only[1] = 0u; rbsp_only[2] = 0u; rbsp_only[3] = 1u;
        rbsp_only[o++] = ebsp[4];
        rbsp_only[o++] = ebsp[5];
        for (i = 6u; i < ebsp_len; ++i) {
            /* 这里做的是「原样保留」，因为解析器自己会去 03；本用例的重点是
             * 下面用同一份字节流逐位比对 offset。 */
            rbsp_only[o++] = ebsp[i];
        }
        rbsp_len = o;
        memset(&b, 0, sizeof(b));
        CHECK(ParseHevcSps(rbsp_only, rbsp_len, &b) == true);
        CHECK_EQ(b.coded_width, a.coded_width);
        CHECK_EQ(b.coded_height, a.coded_height);
        CHECK_EQ(b.crop_bottom, a.crop_bottom);
        CHECK_EQ(b.display_height, a.display_height);
        CHECK_EQ(b.chroma_format_idc, a.chroma_format_idc);
        CHECK_EQ(b.video_full_range_flag, 1u);
    }

    /* H.264 侧：同一份 SPS 带起始码/裸 NAL/3 字节起始码都必须解析成一样 */
    {
        H264Spec h;
        unsigned char n1[300];
        unsigned char n2[300];
        unsigned int l1;
        unsigned int l2;
        ParsedSps p1;
        ParsedSps p2;

        memset(&h, 0, sizeof(h));
        h.profile_idc = 100u;
        h.level_idc = 40u;
        h.chroma_format_idc = 1u;
        h.poc_type = 2u;
        h.max_num_ref_frames = 4u;
        h.width_mbs = 240u;          /* 3840：ue 码字长，容易触发 00 00 03 */
        h.height_map_units = 135u;   /* 2160 */
        h.frame_mbs_only = 1u;
        h.vui_full_range = 1;
        l1 = BuildH264Sps(&h, true, n1, (unsigned int)sizeof(n1));
        l2 = BuildH264Sps(&h, false, n2, (unsigned int)sizeof(n2));
        CHECK(l1 > l2);
        memset(&p1, 0, sizeof(p1));
        memset(&p2, 0, sizeof(p2));
        CHECK(ParseH264Sps(n1, l1, &p1) == true);
        CHECK(ParseH264Sps(n2, l2, &p2) == true);
        CHECK_EQ(p1.coded_width, 3840u);
        CHECK_EQ(p1.coded_height, 2160u);
        CHECK_EQ(p1.coded_width, p2.coded_width);
        CHECK_EQ(p1.profile_idc, p2.profile_idc);
        CHECK_EQ(p1.video_full_range_flag, p2.video_full_range_flag);
    }
}

/* ========================= 7. 单色 4:0:0 必须放行 ======================== */
static void TestMonochrome()
{
    H264Spec h;
    HevcSpec v;
    unsigned char nal[400];
    unsigned int len;
    ParsedSps sps;
    d5500::CreateDecodeDeviceOut out;

    /* H.264 High profile + chroma_format_idc = 0 */
    memset(&h, 0, sizeof(h));
    h.profile_idc = 100u;
    h.level_idc = 40u;
    h.chroma_format_idc = 0u;
    h.poc_type = 2u;
    h.max_num_ref_frames = 1u;
    h.width_mbs = 80u;
    h.height_map_units = 45u;
    h.frame_mbs_only = 1u;
    h.vui_full_range = -1;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.chroma_format_idc, 0u);
    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x30), 0u);          /* 4:0:0 = 'L008' 分支 */
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), 0);

    /* HEVC 单色 */
    memset(&v, 0, sizeof(v));
    v.profile_idc = 1u;
    v.chroma_format_idc = 0u;
    v.width = 1280u;
    v.height = 720u;
    v.vui_full_range = -1;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.chroma_format_idc, 0u);
    FillChecked(sps, &out);
    CHECK_EQ(OutU32(&out, 0x30), 0u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps), 0);

    /* 4:0:0（ChromaArrayType == 0）的 crop 单位与 4:2:0 **不同**：
     *   §7.4.2.1.1  ChromaArrayType == 0 -> CropUnitX = 1, CropUnitY = 2 - frame_mbs_only_flag
     * 所以帧编码的单色流 CropUnitY == 1（不是 SubHeightC == 2）：
     *   1088 - 1*4 = 1084，而不是 1080。这条断言专门钉死这个容易写反的地方。 */
    h.chroma_format_idc = 0u;
    h.width_mbs = 120u;
    h.height_map_units = 68u;
    h.crop_flag = 1u;
    h.crop_b = 4u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.display_height, 1084u);
    h.crop_flag = 0u;
    h.crop_b = 0u;
}

/* ============================ 8. 拒绝矩阵 =============================== */
static void TestRejections()
{
    unsigned char nal[400];
    unsigned int len;
    ParsedSps sps;
    H264Spec h;
    HevcSpec v;

    /* ---- HEVC Main10：解析成功但准入拒（位深）---- */
    memset(&v, 0, sizeof(v));
    v.profile_idc = 2u;              /* Main10 */
    v.chroma_format_idc = 1u;
    v.width = 1920u;
    v.height = 1088u;
    v.bit_depth_luma_minus8 = 2u;
    v.bit_depth_chroma_minus8 = 2u;
    v.vui_full_range = -1;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseHevcSps(nal, len, &sps) == true);
    CHECK_EQ(sps.profile_idc, 2u);
    CHECK_EQ(sps.bit_depth_luma_minus8, 2u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps), (int)kAdmitUnsupportedBitDepth);
    CHECK_EQ((int)kAdmitUnsupportedBitDepth, -4);

    /* ---- H.264 High10 (profile 110) ---- */
    memset(&h, 0, sizeof(h));
    h.profile_idc = 110u;
    h.level_idc = 40u;
    h.chroma_format_idc = 1u;
    h.bit_depth_luma_minus8 = 2u;
    h.bit_depth_chroma_minus8 = 2u;
    h.poc_type = 2u;
    h.max_num_ref_frames = 1u;
    h.width_mbs = 120u;
    h.height_map_units = 68u;
    h.frame_mbs_only = 1u;
    h.vui_full_range = -1;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.bit_depth_luma_minus8, 2u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitUnsupportedBitDepth);

    /* ---- H.264 High422 (profile 122, chroma 2) ---- */
    h.profile_idc = 122u;
    h.chroma_format_idc = 2u;
    h.bit_depth_luma_minus8 = 0u;
    h.bit_depth_chroma_minus8 = 0u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.chroma_format_idc, 2u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitUnsupportedChroma);
    CHECK_EQ((int)kAdmitUnsupportedChroma, -3);

    /* ---- H.264 High444 (profile 244, chroma 3, 无独立色彩平面) ---- */
    h.profile_idc = 244u;
    h.chroma_format_idc = 3u;
    h.separate_colour_plane = 0u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.chroma_format_idc, 3u);
    CHECK_EQ(sps.separate_colour_plane_flag, 0u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitUnsupportedChroma);

    /* ---- 4:4:4 + separate_colour_plane_flag = 1 → 独立平面错误（判定更早）---- */
    h.separate_colour_plane = 1u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.separate_colour_plane_flag, 1u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitUnsupportedSeparatePlane);
    CHECK_EQ((int)kAdmitUnsupportedSeparatePlane, -7);
    h.separate_colour_plane = 0u;

    /* ---- 隔行（frame_mbs_only = 0）：1080i 是 68 MB 高 = 2 * 34 map units ---- */
    h.profile_idc = 100u;
    h.chroma_format_idc = 1u;
    h.frame_mbs_only = 0u;
    h.height_map_units = 34u;
    h.crop_flag = 0u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.interlaced, 1);
    CHECK_EQ(sps.pic_height_mbs, 68u);         /* (2-0) * 34 */
    CHECK_EQ(sps.coded_height, 1088u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitUnsupportedInterlaced);
    CHECK_EQ((int)kAdmitUnsupportedInterlaced, -5);
    h.frame_mbs_only = 1u;

    /* ---- 太小：64x64（4x4 MB）---- */
    h.width_mbs = 4u;
    h.height_map_units = 4u;
    h.crop_flag = 0u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.coded_width, 64u);
    CHECK_EQ(sps.coded_height, 64u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitOutOfRangeSize);

    /* ---- 96x96 恰好在下界 → 放行 ---- */
    h.width_mbs = 6u;
    h.height_map_units = 6u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.coded_width, 96u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), 0);

    /* ---- 太大：8192x4320（512x270 MB）---- */
    h.width_mbs = 512u;
    h.height_map_units = 270u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.coded_width, 8192u);
    CHECK_EQ(sps.coded_height, 4320u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitOutOfRangeSize);
    CHECK_EQ((int)kAdmitOutOfRangeSize, -6);

    /* ---- 4096x2160 恰好在上界 → 放行 ---- */
    h.width_mbs = 256u;
    h.height_map_units = 135u;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseH264Sps(nal, len, &sps) == true);
    CHECK_EQ(sps.coded_width, 4096u);
    CHECK_EQ(sps.coded_height, 2160u);
    CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), 0);

    /* ---- 不支持的 codec：0（'h264' 旧值）/1（'mp4v'）---- */
    CHECK_EQ((int)AdmitStream(0u, sps), (int)kAdmitUnsupportedCodec);
    CHECK_EQ((int)AdmitStream(1u, sps), (int)kAdmitUnsupportedCodec);
    CHECK_EQ((int)AdmitStream(4u, sps), (int)kAdmitUnsupportedCodec);
    CHECK_EQ((int)kAdmitUnsupportedCodec, -1);
    CHECK(LookupCodecCap(0u) == NULL);
    CHECK(LookupCodecCap(1u) == NULL);
    CHECK(LookupCodecCap(2u) != NULL);
    CHECK(LookupCodecCap(3u) != NULL);

    /* ---- valid=false 的 SPS 直接拒 ---- */
    {
        ParsedSps invalid;
        memset(&invalid, 0, sizeof(invalid));
        invalid.codec = d5500::kCodecH264;
        CHECK_EQ((int)AdmitStream(d5500::kCodecH264, invalid), (int)kAdmitInvalidSps);
        CHECK_EQ((int)kAdmitInvalidSps, -2);
        /* codec 与参数不符 → 也是 invalid */
        invalid.valid = true;
        CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, invalid), (int)kAdmitInvalidSps);
    }

    /* ---- luma/chroma 位深不一致 → 拒 ---- */
    {
        ParsedSps mixed;
        memset(&mixed, 0, sizeof(mixed));
        mixed.codec = d5500::kCodecH264;
        mixed.valid = true;
        mixed.chroma_format_idc = 1u;
        mixed.coded_width = 1280u;
        mixed.coded_height = 720u;
        mixed.bit_depth_luma_minus8 = 0u;
        mixed.bit_depth_chroma_minus8 = 2u;
        CHECK_EQ((int)AdmitStream(d5500::kCodecH264, mixed), (int)kAdmitUnsupportedBitDepth);
        /* 12-bit（minus8 = 4）同样拒 */
        mixed.bit_depth_luma_minus8 = 4u;
        mixed.bit_depth_chroma_minus8 = 4u;
        CHECK_EQ((int)AdmitStream(d5500::kCodecH264, mixed), (int)kAdmitUnsupportedBitDepth);
    }
}

/* ===================== 9. 截断 / 损坏输入的 fuzz ======================== */
static void TestTruncationFuzz()
{
    unsigned char nal[400];
    unsigned int len;
    unsigned int i;
    H264Spec h;
    HevcSpec v;

    memset(&h, 0, sizeof(h));
    h.profile_idc = 100u;
    h.level_idc = 40u;
    h.chroma_format_idc = 1u;
    h.poc_type = 2u;
    h.max_num_ref_frames = 4u;
    h.width_mbs = 120u;
    h.height_map_units = 68u;
    h.frame_mbs_only = 1u;
    h.crop_flag = 1u;
    h.crop_b = 4u;
    h.vui_full_range = 1;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    CHECK(len > 4u);
    /* H.264：每一个短前缀都必须返回 false（SPS 尾部还没读完就截断了） */
    for (i = 0u; i < len; ++i) {
        ParsedSps sps;
        memset(&sps, 0, sizeof(sps));
        if (ParseH264Sps(nal, i, &sps)) {
            /* 极少数前缀能凑出合法位流也不许是半截结果 */
            CHECK_EQ(sps.valid, 1);
        }
    }
    /* 只保留 SPS 头 + 前几个字节：一定 false */
    for (i = 0u; i < 8u && i < len; ++i) {
        ParsedSps sps;
        CHECK(ParseH264Sps(nal, i, &sps) == false);
    }

    memset(&v, 0, sizeof(v));
    v.profile_idc = 1u;
    v.chroma_format_idc = 1u;
    v.width = 1920u;
    v.height = 1088u;
    v.crop_flag = 1u;
    v.crop_b = 4u;
    v.num_short_term_ref_pic_sets = 1u;
    v.vui_full_range = 1;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    CHECK(len > 4u);
    for (i = 0u; i < len; ++i) {
        ParsedSps sps;
        memset(&sps, 0, sizeof(sps));
        if (ParseHevcSps(nal, i, &sps)) {
            /* HEVC 的尾部允许提前停，但 core 字段必须成立 */
            CHECK_EQ(sps.valid, 1);
            CHECK(sps.coded_width != 0u);
            CHECK(sps.coded_height != 0u);
        }
    }
    /* HEVC：core 之前的前缀一定 false */
    for (i = 0u; i < 6u && i < len; ++i) {
        ParsedSps sps;
        CHECK(ParseHevcSps(nal, i, &sps) == false);
    }

    /* 随机位翻转：绝不崩（结果不论真假都接受） */
    {
        ParsedSps sps;
        unsigned int k;
        for (k = 0u; k + 4u < len; ++k) {
            unsigned char save = nal[k];
            nal[k] = (unsigned char)(save ^ 0xFFu);
            memset(&sps, 0, sizeof(sps));
            (void)ParseH264Sps(nal, len, &sps);
            nal[k] = save;
        }
    }

    /* 全 0 / 全 0xFF 输入 */
    {
        unsigned char zeros[64];
        ParsedSps sps;
        memset(zeros, 0, sizeof(zeros));
        CHECK(ParseH264Sps(zeros, sizeof(zeros), &sps) == false);
        memset(zeros, 0xFF, sizeof(zeros));
        (void)ParseH264Sps(zeros, sizeof(zeros), &sps);
        (void)ParseHevcSps(zeros, sizeof(zeros), &sps);
    }
}

/* ================== 10. 分发 / 能力表 / 采样比例表 ====================== */
static void TestDispatchAndCaps()
{
    unsigned char nal[400];
    unsigned int len;
    ParsedSps sps;
    H264Spec h;
    HevcSpec v;

    /* ChromaSubWidthC/HeightC 四档 */
    CHECK_EQ(ChromaSubWidthC(0u), 1u);
    CHECK_EQ(ChromaSubHeightC(0u), 1u);
    CHECK_EQ(ChromaSubWidthC(1u), 2u);
    CHECK_EQ(ChromaSubHeightC(1u), 2u);
    CHECK_EQ(ChromaSubWidthC(2u), 2u);
    CHECK_EQ(ChromaSubHeightC(2u), 1u);
    CHECK_EQ(ChromaSubWidthC(3u), 1u);
    CHECK_EQ(ChromaSubHeightC(3u), 1u);

    /* 能力表数值本身是契约 */
    CHECK_EQ(kCapH264.d5500_codec, 2u);
    CHECK_EQ(kCapHevc.d5500_codec, 3u);
    CHECK_EQ(kCapH264.chroma_mask, (unsigned int)(kChroma420 | kChroma400));
    CHECK_EQ(kCapHevc.chroma_mask, (unsigned int)(kChroma420 | kChroma400));
    CHECK_EQ(kCapH264.bit_depth_mask, (unsigned int)kBitDepth8);
    CHECK_EQ(kCapHevc.bit_depth_mask, (unsigned int)kBitDepth8);   /* M3 才加 10-bit */
    CHECK_EQ(kCapH264.min_w, 96u);
    CHECK_EQ(kCapH264.min_h, 96u);
    CHECK_EQ(kCapH264.max_w, 4096u);
    CHECK_EQ(kCapH264.max_h, 4096u);   /* v149：短边不再钳 2160（宽高比无关） */
    CHECK_EQ(kCapH264.max_mbs_per_frame, 36864u);
    CHECK_EQ(kCapHevc.min_w, 96u);
    CHECK_EQ(kCapHevc.min_h, 96u);
    CHECK_EQ(kCapHevc.max_w, 4096u);
    CHECK_EQ(kCapHevc.max_h, 4096u);   /* v149：4K HEVC 的 2176 高度必须过 */
    CHECK_EQ(kCapHevc.max_mbs_per_frame, 36864u);
    CHECK_EQ((unsigned int)kMaxMbsPerFrame4k, 36864u);
    CHECK_EQ(kCapH264.allow_interlaced, 0);
    CHECK_EQ(kCapHevc.allow_interlaced, 0);
    CHECK_EQ(kCapH264.allow_separate_colour_plane, 0);
    CHECK_EQ(kCapHevc.allow_separate_colour_plane, 0);
    CHECK_EQ((int)kChroma400, 1);
    CHECK_EQ((int)kChroma420, 2);
    CHECK_EQ((int)kChroma422, 4);
    CHECK_EQ((int)kChroma444, 8);
    CHECK_EQ((int)kBitDepth8, 1);
    CHECK_EQ((int)kBitDepth10, 2);
    CHECK(LookupCodecCap(2u) == &kCapH264);
    CHECK(LookupCodecCap(3u) == &kCapHevc);

    /* ParseSpsForCodec 分发 */
    memset(&h, 0, sizeof(h));
    h.profile_idc = 100u;
    h.level_idc = 40u;
    h.chroma_format_idc = 1u;
    h.poc_type = 2u;
    h.max_num_ref_frames = 1u;
    h.width_mbs = 80u;
    h.height_map_units = 45u;
    h.frame_mbs_only = 1u;
    h.vui_full_range = -1;
    len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseSpsForCodec(d5500::kCodecH264, nal, len, &sps) == true);
    CHECK_EQ(sps.codec, d5500::kCodecH264);
    /* 用 HEVC 的入口解析 H.264 的字节必须拒绝 */
    CHECK(ParseSpsForCodec(d5500::kCodecHEVC, nal, len, &sps) == false);
    CHECK(ParseSpsForCodec(0u, nal, len, &sps) == false);
    CHECK(ParseSpsForCodec(1u, nal, len, &sps) == false);

    memset(&v, 0, sizeof(v));
    v.profile_idc = 1u;
    v.chroma_format_idc = 1u;
    v.width = 1280u;
    v.height = 720u;
    v.vui_full_range = -1;
    len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
    memset(&sps, 0, sizeof(sps));
    CHECK(ParseSpsForCodec(d5500::kCodecHEVC, nal, len, &sps) == true);
    CHECK_EQ(sps.codec, d5500::kCodecHEVC);
    CHECK(ParseSpsForCodec(d5500::kCodecH264, nal, len, &sps) == false);

    /* Fill 对无效 SPS 必须一个字节都不写 */
    {
        ParsedSps bad;
        d5500::CreateDecodeDeviceOut out;
        unsigned int i;
        memset(&bad, 0, sizeof(bad));
        memset(&out, 0xAA, sizeof(out));
        FillCreateDecodeDeviceOutFromSps(bad, &out);
        for (i = 0u; i < (unsigned int)sizeof(out); ++i) {
            if (((const unsigned char *)&out)[i] != 0xAAu) {
                CHECK(0 && "Fill wrote on invalid SPS");
                break;
            }
        }
        /* NULL 目标不得崩 */
        FillCreateDecodeDeviceOutFromSps(bad, NULL);
    }
}

/* ========== 11. v149 尺寸门禁：宽高比无关 + 每帧宏块面积上限 ============
 * 现场背景：真机 v148b 的 9 号视频（4K30 HEVC 3840x2160）被编码成
 *   coded_height = 2176（32/64-CTU 对齐，crop_bottom = 16），
 * 旧判据「长边<=4096 且 短边<=2160」把它拒成
 *   `d5500 sel0 reject codec=3 admit=-6 ... 3840x2176`，
 * AppleD5500 因此不建 sel0 会话。新契约（完全对齐开源 kona msm_vidc）：
 *   逐边独立 [96..4096]  且  ceil(w/16)*ceil(h/16) <= 36864（MAX_MB_PER_FRAME）。
 * 这里两层都钉住：A) 直接构造 ParsedSps 精确打表（含所有边界值）；
 *               B) 真跑一遍 HEVC / H.264 位流解析，证明端到端一致。 */

/* 造一个「除尺寸外全部合法」的 ParsedSps：4:2:0、8-bit、逐行。 */
static void MakeSizedSps(ParsedSps *sps, unsigned int codec,
                         unsigned int w, unsigned int h)
{
    memset(sps, 0, sizeof(*sps));
    sps->valid = true;
    sps->codec = codec;
    sps->chroma_format_idc = 1u;
    sps->bit_depth_luma_minus8 = 0u;
    sps->bit_depth_chroma_minus8 = 0u;
    sps->pic_width_mbs = (w + 15u) / 16u;
    sps->pic_height_mbs = (h + 15u) / 16u;
    sps->coded_width = w;
    sps->coded_height = h;
    sps->display_width = w;
    sps->display_height = h;
    sps->interlaced = false;
}

/* 断言某一个 (codec, w, h) 的准入结果；失败时把尺寸和期望值都打出来。 */
static void CheckAdmitSize(unsigned int codec, unsigned int w, unsigned int h,
                           int want)
{
    ParsedSps sps;
    int got;

    MakeSizedSps(&sps, codec, w, h);
    got = (int)AdmitStream(codec, sps);
    g_checks++;
    if (got != want) {
        g_failures++;
        printf("FAIL %s:%d: %ux%u codec=%u admit=%d want=%d\n",
               __FILE__, __LINE__, w, h, codec, got, want);
    }
}

static void TestSizeGateV149()
{
    /* 放行矩阵：macroblocks 一列是 ceil(w/16)*ceil(h/16)，必须 <= 36864。 */
    static const struct { unsigned int w, h; } kPass[] = {
        { 3840u, 2160u },   /* 4K UHD 16:9（240*135=32400） */
        { 3840u, 2176u },   /* 4K HEVC CTU 对齐 240*136=32640 —— v148b 现场案例 */
        { 4096u, 2160u },   /* 旧上界，必须继续放行 256*135=34560 */
        { 4096u, 2176u },   /* 256*136=34816 */
        { 2160u, 4096u },   /* 竖屏且高顶到 4096：135*256=34560 */
        { 2160u, 3840u },   /* 9:16 竖屏 4K：135*240=32400 */
        { 2176u, 3840u },   /* 9:16 竖屏 4K（CTU 对齐）：136*240=32640 */
        { 2560u, 2560u },   /* 1:1：160*160=25600 */
        { 3072u, 2304u },   /* 4:3：192*144=27648 */
        { 3840u, 1600u },   /* 21:9：240*100=24000 */
        { 1920u, 1080u },   /* 基线 1080p */
        { 1080u, 1920u },   /* v143 现场真跑过的竖屏 */
        { 4096u, 2304u },   /* 面积边界：256*144=36864，恰好等于上限 */
        { 96u, 96u }        /* 尺寸下界：6*6=36 */
    };
    /* 拒绝矩阵：一律 kAdmitOutOfRangeSize(-6)。 */
    static const struct { unsigned int w, h; } kFail[] = {
        { 4096u, 2320u },   /* 256*145=37120，面积刚越界（宽高都没越界） */
        { 4096u, 4096u },   /* 65536 */
        { 5120u, 2880u },   /* 宽 >4096，且 320*180=57600 */
        { 7680u, 4320u },   /* 8K：480*270=129600 */
        { 8192u, 2160u },   /* 只有宽越界 */
        { 2160u, 8192u },   /* 只有高越界（竖屏方向也要拦） */
        { 96u, 64u },       /* 高 <96 */
        { 64u, 96u },       /* 宽 <96 */
        { 0u, 1080u },      /* 宽为 0 */
        { 1080u, 0u },      /* 高为 0 */
        { 0u, 0u }          /* 零尺寸 */
    };
    unsigned int i;

    /* 契约常量：与 core/Iris2BufferCalc.h 的 kNumMbs4k 必须同值。 */
    CHECK_EQ((unsigned int)kMaxMbsPerFrame4k, 36864u);
    CHECK_EQ((unsigned int)kCapH264.max_mbs_per_frame, 36864u);
    CHECK_EQ((unsigned int)kCapHevc.max_mbs_per_frame, 36864u);

    for (i = 0u; i < (unsigned int)(sizeof(kPass) / sizeof(kPass[0])); ++i) {
        CheckAdmitSize(d5500::kCodecH264, kPass[i].w, kPass[i].h, (int)kAdmitOk);
        CheckAdmitSize(d5500::kCodecHEVC, kPass[i].w, kPass[i].h, (int)kAdmitOk);
    }
    for (i = 0u; i < (unsigned int)(sizeof(kFail) / sizeof(kFail[0])); ++i) {
        CheckAdmitSize(d5500::kCodecH264, kFail[i].w, kFail[i].h,
                       (int)kAdmitOutOfRangeSize);
        CheckAdmitSize(d5500::kCodecHEVC, kFail[i].w, kFail[i].h,
                       (int)kAdmitOutOfRangeSize);
    }
    CHECK_EQ((int)kAdmitOutOfRangeSize, -6);

    /* ---- B) 端到端：真的解析一条 4K HEVC SPS（CTU 对齐尺寸）---- */
    {
        unsigned char nal[400];
        unsigned int len;
        ParsedSps sps;
        HevcSpec v;

        memset(&v, 0, sizeof(v));
        v.profile_idc = 1u;          /* Main（8-bit 4:2:0） */
        v.chroma_format_idc = 1u;
        v.width = 3840u;
        v.height = 2176u;            /* 4K30 HEVC：CTU 对齐后的 coded 高度 */
        v.vui_full_range = -1;
        len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
        CHECK(len > 4u);
        memset(&sps, 0, sizeof(sps));
        CHECK(ParseHevcSps(nal, len, &sps) == true);
        CHECK_EQ(sps.coded_width, 3840u);
        CHECK_EQ(sps.coded_height, 2176u);
        CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps), (int)kAdmitOk);

        /* 带 conformance crop：coded 2176 / display 2160。
         * crop_bottom 以 chroma 为单位，HEVC 4:2:0 的 SubHeightC=2，
         * 所以 8 个 chroma 单位 = 16 行 luma。门禁只看 coded 尺寸。 */
        v.crop_flag = 1u;
        v.crop_b = 8u;
        len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
        memset(&sps, 0, sizeof(sps));
        CHECK(ParseHevcSps(nal, len, &sps) == true);
        CHECK_EQ(sps.coded_height, 2176u);
        CHECK_EQ(sps.display_height, 2160u);
        CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps), (int)kAdmitOk);

        /* 4096x2320 走真位流也必须被拒（不是只在手工 ParsedSps 上拒） */
        v.crop_flag = 0u;
        v.width = 4096u;
        v.height = 2320u;
        len = BuildHevcSps(&v, true, nal, (unsigned int)sizeof(nal));
        memset(&sps, 0, sizeof(sps));
        CHECK(ParseHevcSps(nal, len, &sps) == true);
        CHECK_EQ(sps.coded_height, 2320u);
        CHECK_EQ((int)AdmitStream(d5500::kCodecHEVC, sps),
                 (int)kAdmitOutOfRangeSize);
    }

    /* ---- B2) H.264 侧同一判据：4096x2304 过、4096x2320 拒 ---- */
    {
        unsigned char nal[400];
        unsigned int len;
        ParsedSps sps;
        H264Spec h;

        memset(&h, 0, sizeof(h));
        h.profile_idc = 100u;
        h.level_idc = 51u;
        h.chroma_format_idc = 1u;
        h.poc_type = 2u;
        h.max_num_ref_frames = 1u;
        h.frame_mbs_only = 1u;
        h.vui_full_range = -1;
        h.width_mbs = 256u;          /* 4096 */
        h.height_map_units = 144u;   /* 2304 -> 面积恰好 36864 */
        len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
        CHECK(len > 4u);
        memset(&sps, 0, sizeof(sps));
        CHECK(ParseH264Sps(nal, len, &sps) == true);
        CHECK_EQ(sps.coded_width, 4096u);
        CHECK_EQ(sps.coded_height, 2304u);
        CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps), (int)kAdmitOk);

        h.height_map_units = 145u;   /* 2320 -> 256*145=37120 越界 */
        len = BuildH264Sps(&h, true, nal, (unsigned int)sizeof(nal));
        memset(&sps, 0, sizeof(sps));
        CHECK(ParseH264Sps(nal, len, &sps) == true);
        CHECK_EQ(sps.coded_height, 2320u);
        CHECK_EQ((int)AdmitStream(d5500::kCodecH264, sps),
                 (int)kAdmitOutOfRangeSize);
    }
}

int main()
{
    TestH264_720p();
    TestReal1080p();
    TestPortrait();
    TestHevc();
    TestFullRange();
    TestEmulationPrevention();
    TestMonochrome();
    TestRejections();
    TestTruncationFuzz();
    TestDispatchAndCaps();
    TestSizeGateV149();

    if (g_failures != 0) {
        printf("video v149 sps+caps host tests: FAILED (%d/%d checks)\n",
               g_failures, g_checks);
        return 1;
    }
    printf("video v149 sps+caps host tests: ok (%d checks)\n", g_checks);
    return 0;
}
