/* Iris2BufferCalc.h —— Qualcomm IRIS2 (kona / SM8250) 视频解码缓冲区几何与内部缓冲计算
 *
 * 全部公式逐字对照小米 kona 内核源码（只读参考，不参与本工程编译）：
 *   - include/uapi/media/msm_media_info.h            （VENUS_* 宏族，主机的 64-bit 分支）
 *   - techpack/video/msm/vidc/msm_vidc_buffer_calculations.c （IRIS2 SCRATCH/SCRATCH_1/PERSIST_1）
 *   - techpack/video/msm/vidc/msm_vidc_platform.c    （kona_data: vpu_ver=IRIS2, num_vpp_pipes=4）
 *
 * 目标环境约束（freestanding，见 AGENTS.md §3.1）：
 *   - 只依赖 "types.h"（UINT8..UINT64/INT32/BOOL/VOID/AlignUp），不直接用裸 uint*_t；
 *   - header-only（inline/constexpr），零静态构造，可在 -fno-exceptions -fno-rtti
 *     -Wall -Wextra -Werror 下无警告编译。
 *
 * 命名：本文件的对齐助手叫 AlignUp32，刻意避开 types.h 的全局 AlignUp(UINT64,UINT64)，
 *       以免在 namespace 内遮蔽全局符号。
 */
#ifndef DAGU_VIDEO_IRIS2_BUFFER_CALC_H
#define DAGU_VIDEO_IRIS2_BUFFER_CALC_H

#include "types.h"

namespace dagu_video {

/* ------------------------------------------------------------------ *
 * 常量：全部取自 kona 内核源码，注释给出出处
 * ------------------------------------------------------------------ */
enum : UINT32 {
    /* 线性 NV12 使用高通官方 COLOR_FMT_NV12_128 几何（msm_media_info.h:100-107，
     * 835-990）——这**不是** 512 对齐的 COLOR_FMT_NV12：
     *   VENUS_Y_STRIDE_NV12_128(w)      = ALIGN(w, 128)
     *   VENUS_Y_SCANLINES_NV12_128(h)   = ALIGN(h, 32)
     *   VENUS_UV_STRIDE_NV12_128(w)     = ALIGN(w, 128)
     *   VENUS_UV_SCANLINES_NV12_128(h)  = ALIGN((h + 1) >> 1, 16)
     * 512/512/256 是 COLOR_FMT_NV12（:8-9）的倍数，只有固件按 512 对齐时才成立；
     * venus.b09 校验 FTB 的 alloc_len >= VENUS_BUFFER_SIZE(NV12_128) 实测：
     *   3840x2160 与 3840x2176 -> 12,533,760 B；1920x1080 -> 3,133,440 B；
     *   1280x720 -> 1,413,120 B；128x128 -> 24,576 B。
     * 128x32/16 也是 en / de 都认同的唯一线性 NV12 格式码（HFI_COLOR_FORMAT_NV12
     * = 0x02）下的倍数来源。 */
    kNv12StrideAlign      = 128,
    kNv12YScanlineAlign   = 32,
    kNv12UvScanlineAlign  = 16,

    /* UBWC(NV12_UBWC) 几何：msm_media_info.h:845/892/937/982/1011/1045/1079/1113
     * Y stride 对齐 128、UV stride 对齐 128、Y scanlines 对齐 32、UV scanlines 对齐 32；
     * Y/UV metadata stride 以 64 为倍数，metadata scanlines 以 16 为倍数。 */
    kUbwcStrideAlign      = 128,
    kUbwcScanlineAlign    = 32,
    kUbwcMetaStrideMult   = 64,
    kUbwcMetaScanlineMult = 16,
    kUbwcYTileWidth       = 32,   /* VENUS_Y_META_STRIDE: y_tile_width = 32 */
    kUbwcYTileHeight      = 8,    /* VENUS_Y_META_SCANLINES: y_tile_height = 8 */
    kUbwcUvTileWidth      = 16,   /* VENUS_UV_META_STRIDE: uv_tile_width = 16 */
    kUbwcUvTileHeight     = 8,    /* VENUS_UV_META_SCANLINES: uv_tile_height = 8 */

    /* 每个 UBWC plane（Y 数据 / UV 数据 / Y meta / UV meta）各自对齐 4096，
     * 且最终总大小再对齐 4096：msm_media_info.h:1288-1322、1374。 */
    kVenusPlaneAlign      = 4096,

    /* kona 的 UBWC“可交错分配”判定窗口：msm_media_info.h:23-25
     * INTERLACE_WIDTH_MAX=1920, INTERLACE_HEIGHT_MAX=1920,
     * INTERLACE_MB_PER_FRAME_MAX=(1920*1088)/256=8160。
     * 命中该窗口时 VENUS_BUFFER_SIZE(NV12_UBWC) 会把整块大小再乘 2（:1285-1306），
     * 这样同一块 DPB 既能放逐行帧也能放交错帧（两场各占一半）。 */
    kInterlaceWidthMax    = 1920,
    kInterlaceHeightMax   = 1920,
    kInterlaceMbPerFrameMax = (1920u * 1088u) / 256u,   /* = 8160 */

    /* IRIS2 内部缓冲区对齐：msm_vidc_buffer_calculations.c:77-79
     * BUFFER_ALIGNMENT_SIZE(x)=x，VENUS_DMA_ALIGNMENT=256。 */
    kVenusDmaAlign        = 256,
    kInternalBufAlign     = 256,   /* msm_vidc_buffer_calculations.c:469 buffer_alignment=256 */

    /* kona_data（msm_vidc_platform.c:1906-1923）：vpu_ver=VPU_VERSION_IRIS2,
     * num_vpp_pipes = 0x4。SCRATCH_1 的非 CoMV 部分按 pipe 数计费。 */
    kKonaNumVppPipes      = 4,

    /* msm_vidc_buffer_calculations.c:98-99
     * NUM_HW_PIC_BUF = 10, BIN_BUFFER_THRESHOLD = 1280*736 = 942080。 */
    kNumHwPicBuf          = 10,
    kBinBufferThreshold   = 1280u * 736u,
    kH264dMaxSlice        = 1800,   /* :100 */
    kSizeH264dBuftabT     = 256,    /* :101 */
    kSizeH264dHwPicT      = 1u << 11,   /* :102 = 2048 */
    kSizeH264dBsePerBuf   = 32u * 4u,   /* :103 = 128 */
    kSizeH264dVppPerBuf   = 512,    /* :104 */

    /* msm_vidc_buffer_calculations.c:144-145 CABAC 预算比例 */
    kH264CabacHdrRatioHdTot = 1,
    kH264CabacResRatioHdTot = 3,

    /* PERSIST_1（H.264 切片表缓存）：:254-255
     * NUM_SLIST_BUF_H264 = 256+32 = 288, SIZE_SLIST_BUF_H264 = 512。
     * persist1 = ALIGN(288*512, 256) = 147456（:1935-1941）。 */
    kNumSlistBufH264      = 256 + 32,
    kSizeSlistBufH264     = 512,

    /* PERSIST_1（H.265）：:258-261 —— (80+20)*1024 + (128*32+1)*4, 再 ALIGN 256。 */
    kNumSlistBufH265      = 80 + 20,
    kSizeSlistBufH265     = 1u << 10,
    kH265NumTileCol       = 32,
    kH265NumTileRow       = 128,
    kH265dMaxSlice        = 600,    /* :1263 */
    kSizeH265dBsePerBuf   = 16u * 4u,   /* :1266 (16 * sizeof(u32)) */
    kSizeH265dVppPerBuf   = 256,    /* :1267 */
    kH265CabacHdrRatioHdTot = 2,    /* :224 */
    kH265CabacResRatioHdTot = 2,    /* :225 */
    kLcuMaxSizePels       = 64,     /* :1259 */
    kLcuMinSizePels       = 16,     /* :1260 */
    kHdr10HistExtradataSize = 4096, /* :278, H.265 SCRATCH_1 额外项 */
    kMaxFeNbrCtrlLcu64LineBufSize  = 64,   /* :81-83 */
    kMaxFeNbrDataLumaLineBufSize   = 640,  /* :85 */
    kMaxSeNbrCtrlLcu16LineBufSize  = 128 / 8,  /* :88-90 = 16 */
    kMaxSeNbrCtrlLcu32LineBufSize  = 128 / 8,
    kMaxSeNbrCtrlLcu64LineBufSize  = 128 / 8,
    kMaxPeNbrDataLcu64LineBufSize  = 64 * 2 * 3,   /* :92 = 384 */
    kVpssMacrotilingSize  = 32,     /* :1155 */
    kMaxTileColumns       = 32,     /* :94 8K/256 */

    /* 解码器 DPB/OPB 最小缓冲区数：msm_vidc_buffer_calculations.c:737-743
     * default 分支（H.264/HEVC）output_min_count = 8；
     * 分裂模式（SECONDARY）下 DPB 用 min 数、OPB 用 min+extra
     * （msm_vidc_common.c:3305-3315 "For DPB buffers, Always use min count"）。 */
    kH264MinDpbCount      = 8,
    kH264MinOpbCount      = 8,
    kHevcMinDpbCount      = 8,
    kHevcMinOpbCount      = 8,

    /* 输入码流缓冲：msm_vidc_buffer_calculations.c:281-282
     * NUM_MBS_4k = ((4096+15)>>4) * ((2304+15)>>4) = 256*144 = 36864,
     * MB_SIZE_IN_PIXEL = 16*16 = 256。 */
    kNumMbs4k             = ((4096u + 15u) >> 4) * ((2304u + 15u) >> 4),
    kMbSizeInPixel        = 16u * 16u,
    kSz4k                 = 4096,        /* ALIGN 到 SZ_4K */
    /* kona DEC 的 CAP_MBS_PER_FRAME 上限（8K）：msm_vidc_platform.c:422 = 64800 */
    kKonaDecMaxMbsPerFrame = 64800,

    /* ---------------- 编码器（venc）常量 ---------------- */
    /* 线性 NV12 在 64 位内核上的默认几何：msm_media_info.h:7-9
     *   #if __BITS_PER_LONG == 64
     *   NV12_STRIDE_ALIGNMENT 512 / NV12_SCANLINE_ALIGNMENT 512
     * UV scanlines 单独走 :973-975 的 256（COLOR_FMT_NV12 分支用
     * NV12_SCANLINE_ALIGNMENT/2，COLOR_FMT_NV12_512 用 256）。
     * 这两套几何（128 与 512）是同一个 HFI 格式码 0x2 下的两种排布，
     * nv12 输入到底用哪套是 M5.0 唯一未决点，故两套都保留。 */
    kNv12Stride512Align   = 512,
    kNv12Scanline512Align = 512,
    kNv12UvScanline512Align = 256,

    /* msm_vidc_buffer_calculations.c:14 MIN_INPUT_BUFFERS / :37 MIN_ENC_OUTPUT_BUFFERS
     * —— 编码器两种外部缓冲的 min/count 都是 4（无 DCVS 时 actual = min = 4）。 */
    kMinInputBuffers      = 4,
    kMinEncOutputBuffers  = 4,

    /* :265 HFI_IRIS2_ENC_PERSIST_SIZE —— calculate_enc_persist_size() 的返回值，
     * 与分辨率无关（:1930-1933）。 */
    kEncPersistSize       = 102400,
    /* :267 HFI_MAX_COL_FRAME */
    kHfiMaxColFrame       = 6,
    /* :270 HFI_VENUS_VPPSG_MAX_REGISTERS */
    kVppsgMaxRegisters    = 2048,
    /* :271/:273 encoder DPB 几何对齐（hfi_iris2_enc_dpb_buffer_size 8bit 分支） */
    kEncDpbWidthAlign     = 128,
    kEncDpbHeightAlign    = 32,
    /* :276 NUM_MBS_480P = 40*30 = 1200；:278 NUM_MBS_4k 已在上面用 kNumMbs4k 定义。 */
    kNumMbs480P           = ((640u + 15u) >> 4) * ((480u + 15u) >> 4),

    /* calculate_enc_scratch1_size 里的固定项（:1755-1775，逐字取自源码常量表达式） */
    kEncBseSliceCmdSize   = ((((8192u << 2) + 7u) & (~7u)) * 6u),        /* 196608 */
    kEncBseRegSize        = ((((512u << 3) + 7u) & (~7u)) * 4u),         /* 16384  */
    kEncVppRegSize        = ((((kVppsgMaxRegisters << 3) + 31u) & (~31u)) * 10u),  /* 163840 */
    kEncLambdaLutSize     = 256u * 11u,                                  /* 2816   */
    kEncSliceCmdSize      = 20480u,
    kEncSpsPpsSliceHdrSize = 2048u + 4096u,                              /* 6144   */
    kEncScratch1Tail      = 1024u
};

/* 32 位向上对齐。align 必须是 2 的幂（调用点全是 16/32/64/128/256/4096）；
 * align==0 时原样返回，与 types.h 的 AlignUp 语义一致。 */
inline UINT32 AlignUp32(UINT32 value, UINT32 align)
{
    return align == 0u ? value : (value + align - 1u) & ~(align - 1u);
}

/* ================================================================== *
 * 1. 线性 NV12 几何（DPB 的 OPB 侧 / OUTPUT2 平面）
 *    对照 msm_media_info.h:835 VENUS_Y_STRIDE_NV12_128(w)     = ALIGN(w, 128)
 *            msm_media_info.h:927 VENUS_Y_SCANLINES_NV12_128(h) = ALIGN(h, 32)
 *            msm_media_info.h:882 VENUS_UV_STRIDE_NV12_128(w)   (= Y stride)
 *            msm_media_info.h:973 VENUS_UV_SCANLINES_NV12_128(h)= ALIGN((h+1)>>1,16)
 *            msm_media_info.h:1255 VENUS_BUFFER_SIZE(COLOR_FMT_NV12_128,w,h)
 * ================================================================== */
struct PlaneGeometry {
    UINT32 y_stride;      /* VENUS_Y_STRIDE_NV12_128(w)  = ALIGN(w, 128) */
    UINT32 y_scanlines;   /* VENUS_Y_SCANLINES_NV12_128(h) = ALIGN(h, 32) */
    UINT32 uv_stride;     /* = y_stride（NV12 的 U/V 交错，每行 2 像素一组） */
    UINT32 uv_scanlines;  /* = ALIGN((h+1)>>1, 16) */
    UINT32 y_bytes;       /* y_stride * y_scanlines（未对齐的裸 plane 大小） */
    UINT32 uv_bytes;      /* uv_stride * uv_scanlines */
    UINT32 total_bytes;   /* ALIGN(y_bytes + uv_bytes, 4096) = VENUS_BUFFER_SIZE(NV12_128) */
};

inline PlaneGeometry ComputeLinearNv12Geometry(UINT32 width, UINT32 height)
{
    PlaneGeometry g = {0u, 0u, 0u, 0u, 0u, 0u, 0u};

    /* VENUS_* 在 width/height 为 0 时返回 0，VENUS_BUFFER_SIZE 同样返回 0。 */
    if (width == 0u || height == 0u)
        return g;

    g.y_stride     = AlignUp32(width, kNv12StrideAlign);
    g.y_scanlines  = AlignUp32(height, kNv12YScanlineAlign);
    g.uv_stride    = AlignUp32(width, kNv12StrideAlign);
    g.uv_scanlines = AlignUp32((height + 1u) >> 1, kNv12UvScanlineAlign);

    g.y_bytes  = static_cast<UINT32>(static_cast<UINT64>(g.y_stride) *
                                     static_cast<UINT64>(g.y_scanlines));
    g.uv_bytes = static_cast<UINT32>(static_cast<UINT64>(g.uv_stride) *
                                     static_cast<UINT64>(g.uv_scanlines));
    g.total_bytes = AlignUp32(g.y_bytes + g.uv_bytes, kVenusPlaneAlign);
    return g;
}

/* ================================================================== *
 * 1b. 线性 NV12 的 512/512/256 几何（COLOR_FMT_NV12 / COLOR_FMT_NV12_512）
 *     对照 msm_media_info.h:7-9（64 位默认）与
 *            msm_media_info.h:835 VENUS_Y_STRIDE_NV12(w)      = ALIGN(w, 512)
 *            msm_media_info.h:942 VENUS_Y_SCANLINES_NV12(h)   = ALIGN(h, 512)
 *            msm_media_info.h:973-975 VENUS_UV_SCANLINES_NV12(h)
 *                                                          = ALIGN((h+1)>>1, 256)
 *     内核 arm64 的编码输入（及它发给固件的 plane constraints）就是这一套：
 *     1920x1080 -> 2048*1536 + 2048*768 = 4,718,592 B。
 *     保留 128 几何的 ComputeLinearNv12Geometry() 不动：解码器 OPB 实测是那一套。
 * ================================================================== */
inline PlaneGeometry ComputeLinearNv12Geometry512(UINT32 width, UINT32 height)
{
    PlaneGeometry g = {0u, 0u, 0u, 0u, 0u, 0u, 0u};

    if (width == 0u || height == 0u)
        return g;

    g.y_stride     = AlignUp32(width, kNv12Stride512Align);
    g.y_scanlines  = AlignUp32(height, kNv12Scanline512Align);
    g.uv_stride    = AlignUp32(width, kNv12Stride512Align);
    g.uv_scanlines = AlignUp32((height + 1u) >> 1, kNv12UvScanline512Align);

    g.y_bytes  = static_cast<UINT32>(static_cast<UINT64>(g.y_stride) *
                                     static_cast<UINT64>(g.y_scanlines));
    g.uv_bytes = static_cast<UINT32>(static_cast<UINT64>(g.uv_stride) *
                                     static_cast<UINT64>(g.uv_scanlines));
    /* VENUS_BUFFER_SIZE(NV12/512) 只做 y_plane + uv_plane，不再 ALIGN 4096；
     * 这里仍走 4096 对齐（与 128 几何保持同一契约，且两套几何的取值都已 4096 对齐）。 */
    g.total_bytes = AlignUp32(g.y_bytes + g.uv_bytes, kVenusPlaneAlign);
    return g;
}

/* ================================================================== *
 * 2. UBWC(NV12_UBWC) 帧大小 —— DPB（OUTPUT 端口）的 buffer_size
 *    对照 msm_media_info.h:1282-1323 VENUS_BUFFER_SIZE(COLOR_FMT_NV12_UBWC)
 *    四个 plane：Y 数据 + UV 数据 + Y metadata + UV metadata，
 *    每块各自 ALIGN(...,4096)，命中“可交错窗口”时总和再 ×2，最后再 ALIGN 4096。
 * ================================================================== */
namespace detail {

inline UINT32 RoundUpDiv(UINT32 value, UINT32 divisor)
{
    return (value + divisor - 1u) / divisor;
}

}  /* namespace detail */

inline UINT32 ComputeNv12UbwcSize(UINT32 width, UINT32 height)
{
    if (width == 0u || height == 0u)
        return 0u;

    const UINT32 y_stride  = AlignUp32(width, kUbwcStrideAlign);
    const UINT32 uv_stride = AlignUp32(width, kUbwcStrideAlign);

    /* metadata stride（msm_media_info.h:1010/1044）:
     *   y : ALIGN(ROUNDUP(w, 32), 64)
     *   uv: ALIGN(ROUNDUP((w+1)>>1, 16), 64) */
    const UINT32 y_meta_stride =
        AlignUp32(detail::RoundUpDiv(width, kUbwcYTileWidth), kUbwcMetaStrideMult);
    const UINT32 uv_meta_stride =
        AlignUp32(detail::RoundUpDiv((width + 1u) >> 1, kUbwcUvTileWidth),
                  kUbwcMetaStrideMult);

    /* 逐行（非交错）几何下所需的 scanlines；若命中交错窗口，内核改用
     * (height+1)>>1 计算后再整体 ×2（见 msm_media_info.h:1285-1306）。 */
    const BOOL interlace_capable =
        (width <= kInterlaceWidthMax) && (height <= kInterlaceHeightMax) &&
        (static_cast<UINT64>(width) * static_cast<UINT64>(height) / 256u <=
         static_cast<UINT64>(kInterlaceMbPerFrameMax));

    /* 交错分支用 (height+1)>>1 作为“每场高度”的扫描行输入。 */
    const UINT32 eff_height = interlace_capable ? ((height + 1u) >> 1) : height;

    const UINT32 y_scanlines =
        AlignUp32(eff_height, kUbwcScanlineAlign);                      /* :937 */
    const UINT32 uv_scanlines =
        AlignUp32((eff_height + 1u) >> 1, kUbwcScanlineAlign);          /* :971-990 */
    const UINT32 y_meta_scanlines =
        AlignUp32(detail::RoundUpDiv(eff_height, kUbwcYTileHeight),
                  kUbwcMetaScanlineMult);                               /* :1029-1055 */
    const UINT32 uv_meta_scanlines =
        AlignUp32(detail::RoundUpDiv((eff_height + 1u) >> 1, kUbwcUvTileHeight),
                  kUbwcMetaScanlineMult);                               /* :1078-1104 */

    UINT64 y_plane  = AlignUp32(static_cast<UINT32>(y_stride * y_scanlines),
                                kVenusPlaneAlign);
    UINT64 uv_plane = AlignUp32(static_cast<UINT32>(uv_stride * uv_scanlines),
                                kVenusPlaneAlign);
    UINT64 y_meta_plane =
        AlignUp32(static_cast<UINT32>(y_meta_stride * y_meta_scanlines),
                  kVenusPlaneAlign);
    UINT64 uv_meta_plane =
        AlignUp32(static_cast<UINT32>(uv_meta_stride * uv_meta_scanlines),
                  kVenusPlaneAlign);

    UINT64 size = y_plane + uv_plane + y_meta_plane + uv_meta_plane;
    if (interlace_capable)
        size *= 2u;   /* :1306 size = (y + uv + y_meta + uv_meta) * 2 */

    return AlignUp32(static_cast<UINT32>(size), kVenusPlaneAlign);   /* :1374 */
}

/* ================================================================== *
 * 3. 解码器内部缓冲（IRIS2：SCRATCH / SCRATCH_1 / PERSIST_1）
 *    调度入口 msm_vidc_buffer_calculations.c:390 / :614，
 *    三个 buffer 都是 1 块、256 对齐（:466-471）。
 * ================================================================== */
struct DecodeInternalBuffers {
    UINT32 scratch;        /* HAL_BUFFER_INTERNAL_SCRATCH   */
    UINT32 scratch1;       /* HAL_BUFFER_INTERNAL_SCRATCH_1 */
    UINT32 persist1;       /* HAL_BUFFER_INTERNAL_PERSIST_1 */
    UINT32 min_dpb_count;  /* DPB (OUTPUT, UBWC) 最小缓冲数 */
    UINT32 min_opb_count;  /* OPB (OUTPUT2, NV12) 最小缓冲数 */
};

namespace detail {

/* msm_vidc_buffer_calculations.c:1223-1253 hfi_iris2_h264d_non_comv_size()
 * 逐项 ALIGN(...,256)，依赖 num_vpp_pipes 的项：FE_LEFT_CTRL / SE_LEFT_CTRL。 */
inline UINT32 H264dNonComvSize(UINT32 width, UINT32 height, UINT32 num_vpp_pipes)
{
    const UINT32 aligned_height = AlignUp32(height, 32u);   /* :1207/:1216 */
    const UINT32 mb_height = (aligned_height + 15u) >> 4;
    const UINT32 mb_width  = (width + 15u) >> 4;

    /* size_h264d_bse_cmd_buf / size_h264d_vpp_cmd_buf（:1205/:1214） */
    const UINT32 slices = (mb_height * 3u * 4u) < kH264dMaxSlice
                              ? (mb_height * 3u * 4u) : static_cast<UINT32>(kH264dMaxSlice);
    const UINT32 size_bse = slices * kSizeH264dBsePerBuf;
    const UINT32 size_vpp = slices * kSizeH264dVppPerBuf;

    UINT32 size = AlignUp32(size_bse, kVenusDmaAlign) +
                  AlignUp32(size_vpp, kVenusDmaAlign) +
                  /* SIZE_HW_PIC(SIZE_H264D_HW_PIC_T) = 10 * 2048 */
                  AlignUp32(kNumHwPicBuf * kSizeH264dHwPicT, kVenusDmaAlign) +
                  /* SIZE_H264D_LB_FE_TOP_DATA = 640 * ALIGN(w,16) * 3 */
                  AlignUp32(kMaxFeNbrDataLumaLineBufSize * AlignUp32(width, 16u) * 3u,
                            kVenusDmaAlign) +
                  /* SIZE_H264D_LB_FE_TOP_CTRL = 64 * ((w+15)>>4) */
                  AlignUp32(kMaxFeNbrCtrlLcu64LineBufSize * mb_width, kVenusDmaAlign) +
                  /* SIZE_H264D_LB_FE_LEFT_CTRL = 64 * ((h+15)>>4) */
                  AlignUp32(kMaxFeNbrCtrlLcu64LineBufSize * mb_height,
                            kVenusDmaAlign) * num_vpp_pipes +
                  /* SIZE_H264D_LB_SE_TOP_CTRL = 16 * ((w+15)>>4) */
                  AlignUp32(kMaxSeNbrCtrlLcu64LineBufSize * mb_width, kVenusDmaAlign) +
                  /* SIZE_H264D_LB_SE_LEFT_CTRL = 16 * ((h+15)>>4) */
                  AlignUp32(kMaxSeNbrCtrlLcu64LineBufSize * mb_height,
                            kVenusDmaAlign) * num_vpp_pipes +
                  /* SIZE_H264D_LB_PE_TOP_DATA = 384 * ((w+15)>>4) */
                  AlignUp32(kMaxPeNbrDataLcu64LineBufSize * mb_width, kVenusDmaAlign) +
                  /* SIZE_H264D_LB_VSP_TOP = ((w+15)>>4) << 7 */
                  AlignUp32(mb_width << 7, kVenusDmaAlign) +
                  /* SIZE_H264D_LB_RECON_DMA_METADATA_WR = ALIGN(h,16)*32，×2 */
                  AlignUp32(AlignUp32(height, 16u) * 32u, kVenusDmaAlign) * 2u +
                  /* SIZE_H264D_QP = ((w+63)>>6)*((h+63)>>6)*128 */
                  AlignUp32(((width + 63u) >> 6) * ((height + 63u) >> 6) * 128u,
                            kVenusDmaAlign);
    return AlignUp32(size, kVenusDmaAlign);
}

/* msm_vidc_buffer_calculations.c:1141-1173 size_vpss_lb()
 * 仅分裂模式（split mode / SECONDARY output）需要，计入 SCRATCH_1。
 * 注意：vpss_4tap_top/left 与 vpss_div2_top/left 在源码里只被初始化为 0、从未赋值，
 *       因此它们的项恒为 0，不参与求和。
 */
inline UINT32 VpssLineBufferSize(UINT32 width, UINT32 height)
{
    /* opb_wr_top_line_luma_buf_size（:1157-1166） */
    UINT32 luma = AlignUp32(width, kVpssMacrotilingSize) / kVpssMacrotilingSize * 256u;
    luma = AlignUp32(luma, kVenusDmaAlign) + (kMaxTileColumns - 1u) * 256u;
    const UINT32 floor_size = 32u * AlignUp32(height, 16u);
    if (floor_size > luma)
        luma = floor_size;
    const UINT32 chroma = luma;   /* :1167 */

    /* opb_lb_wr_llb_y/uv（:1168-1169）= ALIGN((ALIGN(h,16)/2)*64, 32) */
    const UINT32 llb = AlignUp32((AlignUp32(height, 16u) / 2u) * 64u, 32u);

    return luma + chroma + llb + llb;   /* :1170-1174，vppp 项为 0 */
}

/* msm_vidc_buffer_calculations.c:1175-1203 hfi_iris2_h264d_comv_size()
 * CoMV 按“每张 DPB 一份”计费，末尾多给 512 字节。 */
inline UINT32 H264dComvSize(UINT32 width, UINT32 height, UINT32 yuv_buf_count)
{
    const UINT32 frame_width_in_mbs  = (width + 15u) >> 4;
    const UINT32 frame_height_in_mbs = (height + 15u) >> 4;
    const UINT32 col_mv_aligned_width   = AlignUp32(frame_width_in_mbs << 6, 16u);
    const UINT32 col_zero_aligned_width = AlignUp32(frame_width_in_mbs << 2, 16u);
    const UINT32 half_mb_height = (frame_height_in_mbs + 1u) >> 1;

    UINT32 col_zero_size = col_zero_aligned_width * half_mb_height;
    col_zero_size = AlignUp32(col_zero_size, 64u);
    col_zero_size <<= 1;
    col_zero_size = AlignUp32(col_zero_size, 512u);

    UINT32 size_colloc = col_mv_aligned_width * half_mb_height;
    size_colloc = AlignUp32(size_colloc, 64u);
    size_colloc <<= 1;
    size_colloc = AlignUp32(size_colloc, 512u);
    size_colloc += (col_zero_size + kSizeH264dBuftabT * 2u);

    return size_colloc * yuv_buf_count + 512u;
}

/* msm_vidc_buffer_calculations.c:1255-1272 size_h264d_hw_bin_buffer()
 * 阈值 1280x736 以下固定按阈值尺寸申请（“safe floor”——小分辨率也不会小于该值）。 */
inline UINT32 H264dHwBinBufferSize(UINT32 width, UINT32 height)
{
    const UINT64 product = static_cast<UINT64>(width) * static_cast<UINT64>(height);
    const UINT64 size_yuv = (product <= kBinBufferThreshold)
                                ? ((static_cast<UINT64>(kBinBufferThreshold) * 3u) >> 1)
                                : ((product * 3u) >> 1);
    const UINT32 size_bin_hdr =
        AlignUp32(static_cast<UINT32>(size_yuv * kH264CabacHdrRatioHdTot), kVenusDmaAlign);
    const UINT32 size_bin_res =
        AlignUp32(static_cast<UINT32>(size_yuv * kH264CabacResRatioHdTot), kVenusDmaAlign);
    return size_bin_hdr + size_bin_res;
}

/* msm_vidc_buffer_calculations.c:1289-1401 H.265 对应实现 */

inline UINT32 H265dCmdSliceCount(UINT32 width, UINT32 height)
{
    UINT32 count = (AlignUp32(width, kLcuMaxSizePels) / kLcuMinSizePels) *
                   (AlignUp32(height, kLcuMaxSizePels) / kLcuMinSizePels) *
                   kNumHwPicBuf;
    const UINT32 limit = kH265dMaxSlice + 1u;
    if (count > limit)
        count = limit;
    return count;
}

inline UINT32 H265dNonComvSize(UINT32 width, UINT32 height, UINT32 num_vpp_pipes)
{
    const UINT32 count = H265dCmdSliceCount(width, height);
    const UINT32 size_bse = AlignUp32(2u * count * kSizeH265dBsePerBuf, kVenusDmaAlign);
    const UINT32 size_vpp = AlignUp32(2u * AlignUp32(count, 4u) * kSizeH265dVppPerBuf,
                                      kVenusDmaAlign);

    /* SIZE_H265D_LB_SE_LEFT_CTRL：三者系数相同(16)，取 /8 的最大项 */
    const UINT32 se_left = kMaxSeNbrCtrlLcu16LineBufSize *
                           (((height + 16u - 1u) / 8u) > ((height + 64u - 1u) / 8u)
                                ? ((height + 16u - 1u) / 8u)
                                : ((height + 64u - 1u) / 8u));

    UINT32 size = size_bse + size_vpp +
                  /* NUM_HW_PIC_BUF * 20 * 22 * 4（:1341-1342） */
                  AlignUp32(kNumHwPicBuf * 20u * 22u * 4u, kVenusDmaAlign) +
                  /* 2 * sizeof(u16) * (ALIGN(w,64)/16) * (ALIGN(h,64)/16) */
                  AlignUp32(2u * 2u * (AlignUp32(width, kLcuMaxSizePels) / kLcuMinSizePels) *
                                (AlignUp32(height, kLcuMaxSizePels) / kLcuMinSizePels),
                            kVenusDmaAlign) +
                  AlignUp32(kNumHwPicBuf * kSizeH264dHwPicT, kVenusDmaAlign) +
                  /* SIZE_H265D_LB_FE_TOP_DATA = 640 * (ALIGN(w,64)+8) * 2 */
                  AlignUp32(kMaxFeNbrDataLumaLineBufSize *
                                (AlignUp32(width, kLcuMaxSizePels) + 8u) * 2u,
                            kVenusDmaAlign) +
                  /* FE_TOP_CTRL = 64 * (ALIGN(w,64)/16) */
                  AlignUp32(kMaxFeNbrCtrlLcu64LineBufSize *
                                (AlignUp32(width, kLcuMaxSizePels) / kLcuMinSizePels),
                            kVenusDmaAlign) +
                  /* FE_LEFT_CTRL = 64 * (ALIGN(h,64)/16)，×pipes */
                  AlignUp32(kMaxFeNbrCtrlLcu64LineBufSize *
                                (AlignUp32(height, kLcuMaxSizePels) / kLcuMinSizePels),
                            kVenusDmaAlign) * num_vpp_pipes +
                  /* SE_LEFT_CTRL，×pipes */
                  AlignUp32(se_left, kVenusDmaAlign) * num_vpp_pipes +
                  /* SE_TOP_CTRL = 128 * ((w+15)>>4) */
                  AlignUp32(kMaxSeNbrCtrlLcu64LineBufSize *
                                (kLcuMaxSizePels / 8u) * ((width + 15u) >> 4),
                            kVenusDmaAlign) +
                  /* PE_TOP_DATA = 384 * (ALIGN(w,16)/16) */
                  AlignUp32(kMaxPeNbrDataLcu64LineBufSize *
                                (AlignUp32(width, kLcuMinSizePels) / kLcuMinSizePels),
                            kVenusDmaAlign) +
                  AlignUp32(((width + 63u) >> 6) * 128u, kVenusDmaAlign) +
                  AlignUp32(((height + 63u) >> 6) * 128u, kVenusDmaAlign) * num_vpp_pipes +
                  /* RECON_DMA_METADATA_WR * 4 */
                  AlignUp32(AlignUp32(height, 16u) * 32u, kVenusDmaAlign) * 4u +
                  AlignUp32(((width + 63u) >> 6) * ((height + 63u) >> 6) * 128u,
                            kVenusDmaAlign);
    return AlignUp32(size, kVenusDmaAlign);
}

inline UINT32 H265dComvSize(UINT32 width, UINT32 height, UINT32 yuv_buf_count)
{
    UINT32 size = AlignUp32((((width + 15u) >> 4) * ((height + 15u) >> 4)) << 8, 512u);
    size *= yuv_buf_count;
    return size + 512u;
}

inline UINT32 H265dHwBinBufferSize(UINT32 width, UINT32 height)
{
    const UINT64 product = static_cast<UINT64>(width) * static_cast<UINT64>(height);
    const UINT64 size_yuv = (product <= kBinBufferThreshold)
                                ? ((static_cast<UINT64>(kBinBufferThreshold) * 3u) >> 1)
                                : ((product * 3u) >> 1);
    const UINT32 size_bin_hdr =
        AlignUp32(static_cast<UINT32>(size_yuv * kH265CabacHdrRatioHdTot), kVenusDmaAlign);
    const UINT32 size_bin_res =
        AlignUp32(static_cast<UINT32>(size_yuv * kH265CabacResRatioHdTot), kVenusDmaAlign);
    return size_bin_hdr + size_bin_res;
}

}  /* namespace detail */

/* H.264：msm_vidc_buffer_calculations.c:1274-1287（SCRATCH）、
 * :1503-1518（SCRATCH_1）、:1935-1941（PERSIST_1）。
 * max_dpb_count 即 kona 的 fmt[OUTPUT_PORT].count_min（CoMV 按 DPB 张数计费，
 * 见 :445-455 调用点），传 0 时回落到 kH264MinDpbCount。 */
inline DecodeInternalBuffers ComputeH264DecodeInternalBuffers(UINT32 width, UINT32 height,
                                                              UINT32 max_dpb_count)
{
    DecodeInternalBuffers out = {0u, 0u, 0u, 0u, 0u};
    if (width == 0u || height == 0u)
        return out;

    const UINT32 dpb_count = (max_dpb_count == 0u) ? static_cast<UINT32>(kH264MinDpbCount)
                                                   : max_dpb_count;

    out.scratch = detail::H264dHwBinBufferSize(AlignUp32(width, 16u), AlignUp32(height, 16u));
    out.scratch1 = detail::H264dComvSize(width, height, dpb_count) +
                   detail::H264dNonComvSize(width, height, kKonaNumVppPipes) +
                   detail::VpssLineBufferSize(width, height);
    out.persist1 = AlignUp32(kSizeSlistBufH264 * kNumSlistBufH264, kInternalBufAlign);
    out.min_dpb_count = kH264MinDpbCount;
    out.min_opb_count = kH264MinOpbCount;
    return out;
}

/* H.265：:1389-1401（SCRATCH）、:1520-1537（SCRATCH_1，额外加 HDR10 直方图 4096）、
 * :1944-1951（PERSIST_1 = ALIGN(100*1024 + (128*32+1)*4, 256) = 119040）。 */
inline DecodeInternalBuffers ComputeHevcDecodeInternalBuffers(UINT32 width, UINT32 height,
                                                              UINT32 max_dpb_count)
{
    DecodeInternalBuffers out = {0u, 0u, 0u, 0u, 0u};
    if (width == 0u || height == 0u)
        return out;

    const UINT32 dpb_count = (max_dpb_count == 0u) ? static_cast<UINT32>(kHevcMinDpbCount)
                                                   : max_dpb_count;

    out.scratch = detail::H265dHwBinBufferSize(AlignUp32(width, 16u), AlignUp32(height, 16u));
    out.scratch1 = detail::H265dComvSize(width, height, dpb_count) +
                   detail::H265dNonComvSize(width, height, kKonaNumVppPipes) +
                   detail::VpssLineBufferSize(width, height) +
                   kHdr10HistExtradataSize;
    out.persist1 = AlignUp32(kSizeSlistBufH265 * kNumSlistBufH265 +
                                 (kH265NumTileRow * kH265NumTileCol + 1u) * 4u,
                             kInternalBufAlign);
    out.min_dpb_count = kHevcMinDpbCount;
    out.min_opb_count = kHevcMinOpbCount;
    return out;
}

/* ================================================================== *
 * 4. 解码输入（码流）缓冲区大小
 *    对照 msm_vidc_buffer_calculations.c:932-990 msm_vidc_calculate_dec_input_frame_size()
 *    规则（H.264/VP8/MPEG2 路径）：
 *      num_mbs = ((w+15)>>4) * ((h+15)>>4)
 *      num_mbs <= NUM_MBS_4k(36864)  -> base = NUM_MBS_4k, div = 2
 *      num_mbs >  NUM_MBS_4k         -> base = cap.mbs_per_frame.max(64800), div = 4
 *      frame_size = base * 256 * 3 / 2 / div，最后 ALIGN(...,4096)
 *    “safe floor”：任何 ≤4K 的分辨率都按 4K 的 MB 数取尺寸（不会更小），
 *    因此 128x128 与 1920x1080 得到同一个 7077888。
 *    hevc_or_vp9 = true 时按 :975-979 再加 25%（10bit 上限）。
 * ================================================================== */
inline UINT32 ComputeDecodeInputSize(UINT32 width, UINT32 height,
                                     BOOL hevc_or_vp9 = false)
{
    if (width == 0u || height == 0u)
        return 0u;

    const UINT32 num_mbs = ((width + 15u) >> 4) * ((height + 15u) >> 4);

    UINT32 base_res_mbs;
    UINT32 div_factor;
    if (num_mbs > kNumMbs4k) {
        base_res_mbs = kKonaDecMaxMbsPerFrame;   /* :952 base = cap.max */
        div_factor = 4u;                         /* :950 */
    } else {
        base_res_mbs = kNumMbs4k;
        div_factor = 2u;                         /* :956（非 VP9） */
    }

    UINT64 frame_size = static_cast<UINT64>(base_res_mbs) * kMbSizeInPixel * 3u / 2u;
    frame_size /= div_factor;

    if (hevc_or_vp9)
        frame_size = frame_size + (frame_size >> 2);   /* :975-979 10bit 1.25x */

    return AlignUp32(static_cast<UINT32>(frame_size), kSz4k);
}

/* ================================================================== *
 * 5. Encoder (venc) internal buffers - kona IRIS2
 *
 *    对照 techpack/video/msm/vidc/msm_vidc_buffer_calculations.c：
 *      :1440-1475 calculate_enc_scratch_size()      -> SCRATCH      (HFI 0x6)
 *      :1637-1791 calculate_enc_scratch1_size()     -> SCRATCH_1    (HFI 0x7)
 *      :1856-1904 hfi_iris2_enc_dpb_buffer_size()   (8bit 分支)
 *      :1907-1934 calculate_enc_scratch2_size()     -> SCRATCH_2    (HFI 0x8)
 *      :1930-1933 calculate_enc_persist_size()      -> PERSIST      (HFI 0x4)
 *      :1024-1072 msm_vidc_calculate_enc_output_frame_size() -> sizeimage
 *    调度入口 :512-605 msm_vidc_get_encoder_internal_buffer_sizes()
 *
 *    固定假设（MVP，也是内核在无 B 帧/LTR/分层时的取值）：
 *      num_vpp_pipes = kKonaNumVppPipes (4)，8bit，无缩放/旋转/翻转，
 *      num_ref = msm_vidc_get_num_ref_frames() = 1（:471-510）。
 *
 *    两个反直觉但正确的结果（公式本身的结果，不是笔误）：
 *      1) HEVC 的 SCRATCH_1 比 H.264 小约 3 倍（1080p 6.40 MB vs 19.66 MB），
 *         因为 se_stats_bufsize 按 1024*frame_num_lcu 计，H.264 的 16x16 LCU
 *         个数是 HEVC 32x32 的 4 倍；
 *      2) 128x128 的 SCRATCH_1 也有 ~940 KB，被固定项（vpss_line_buf、
 *         bse_slice=196608、vpp_reg=163840、se=132096）撑起来，几乎与分辨率无关。
 * ================================================================== */

/* 编码 codec 值：与 iris2::codec::kH264 / kHevc 同值。本文件只依赖 types.h，
 * 刻意不引入 Iris2HfiTypes.h（解码路径也共用这个头）。 */
constexpr UINT32 kEncCodecH264 = 0x00000002u;   /* HFI_VIDEO_CODEC_H264 */
constexpr UINT32 kEncCodecHevc = 0x00002000u;   /* HFI_VIDEO_CODEC_HEVC */

/* 主机侧（V4L2 / inst->rc_type）码控取值：内核公式分支用的就是这几个数，
 * 与线上 HFI_RATE_CONTROL_*(0x0100000x) 不是同一套，勿混用。
 *   V4L2_MPEG_VIDEO_BITRATE_MODE_VBR = 0, _CBR = 1, _CQ = 5 (v4l2-controls.h:369-375)
 *   RATE_CONTROL_OFF      = CQ + 1 = 6 (msm_vidc_internal.h:63)
 *   RATE_CONTROL_LOSSLESS = CQ + 2 = 7 (:64)
 * 输出帧上限只对 CQ / OFF / LOSSLESS 敏感，SCRATCH 的 x2 项同理。
 * 发往固件的码控属性仍用 iris2::ratecontrol::*（EncodeSetRateControl）。 */
enum : UINT32 {
    kHostRcVbr      = 0u,
    kHostRcCbr      = 1u,
    kHostRcCq       = 5u,
    kHostRcOff      = 6u,
    kHostRcLossless = 7u
};

/* msm_vidc_calculate_enc_output_frame_size()（:1024-1072）逐字：
 *   w/h 先 ALIGN 32；frame_size = w*h*3；
 *   mbs <= NUM_MBS_480P(1200) 保持；<= NUM_MBS_4k(36864) 右移 2；否则右移 3；
 *   CQ（以及 image/grid）在右移之前就跳到 calc_done；
 *   OFF 左移 1；LOSSLESS = w*h*9/4；
 *   HEVC 且非 AR50_LITE 再 x1.25（kona 是 IRIS2，必乘），最后 ALIGN 4096。
 * 这就是 msm_vidc.c:838-844 发给 HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM 的 sizeimage。 */
inline UINT32 ComputeEncodeOutputFrameSize(UINT32 codec, UINT32 width, UINT32 height,
                                           UINT32 rc_type = kHostRcCbr)
{
    if (width == 0u || height == 0u)
        return 0u;

    const UINT32 aligned_width  = AlignUp32(width, 32u);
    const UINT32 aligned_height = AlignUp32(height, 32u);
    const UINT32 mbs_per_frame  = ((aligned_height + 15u) >> 4) *
                                  ((aligned_width + 15u) >> 4);
    UINT64 frame_size = static_cast<UINT64>(aligned_width) *
                        static_cast<UINT64>(aligned_height) * 3u;

    if (rc_type == kHostRcCq)
        return AlignUp32(static_cast<UINT32>(frame_size), kSz4k);

    if (mbs_per_frame <= kNumMbs480P) {
        /* 保持 w*h*3 */
    } else if (mbs_per_frame <= kNumMbs4k) {
        frame_size >>= 2;
    } else {
        frame_size >>= 3;
    }

    if (rc_type == kHostRcOff)
        frame_size <<= 1;

    if (rc_type == kHostRcLossless)
        frame_size = (static_cast<UINT64>(aligned_width) *
                      static_cast<UINT64>(aligned_height) * 9u) >> 2;

    /* :1065-1069 HEVC 的 1.25x 在 ALIGN 之前 */
    if (codec == kEncCodecHevc)
        frame_size = frame_size + (frame_size >> 2);

    return AlignUp32(static_cast<UINT32>(frame_size), kSz4k);
}

/* calculate_enc_scratch_size()（:1440-1475）逐字。
 * work_mode 只区分 ==2 与其它（:1445）；num_vpp_pipes > 2 决定 singlePipe 折半。 */
inline UINT32 ComputeEncScratch(UINT32 width, UINT32 height, UINT32 codec,
                                UINT32 work_mode, UINT32 rc_type = kHostRcCbr)
{
    if (width == 0u || height == 0u)
        return 0u;
    if (work_mode != 1u && work_mode != 2u)
        return 0u;

    const UINT32 lcu_size = (codec == kEncCodecHevc) ? 32u : 16u;
    const UINT32 aligned_width  = AlignUp32(width, lcu_size);
    const UINT32 aligned_height = AlignUp32(height, lcu_size);
    UINT32 total_bitbin_buffers;
    UINT32 bitbin_size;
    UINT32 size_single_pipe;

    UINT32 bitstream_size =
        AlignUp32(ComputeEncodeOutputFrameSize(codec, width, height, rc_type),
                  kVenusDmaAlign);
    if (work_mode == 2u) {
        total_bitbin_buffers = 3u;
        /* 源码是 u32 乘法（bitstream_size * 17 / 10）；这里用 64 位算同一个值，
         * 免掉 8K 附近的整数溢出。 */
        const UINT64 scaled = static_cast<UINT64>(bitstream_size) * 17u / 10u;
        bitbin_size = AlignUp32(static_cast<UINT32>(scaled), kVenusDmaAlign);
    } else {
        total_bitbin_buffers = 1u;
        bitstream_size = aligned_width * aligned_height * 3u;
        bitbin_size = AlignUp32(bitstream_size, kVenusDmaAlign);
    }

    if (static_cast<UINT64>(aligned_width) * aligned_height >= 7680u * 4320u)
        size_single_pipe = bitbin_size / 4u;
    else if (kKonaNumVppPipes > 2u)
        size_single_pipe = bitbin_size / 2u;
    else
        size_single_pipe = bitbin_size;

    if (rc_type == kHostRcLossless)
        size_single_pipe <<= 1;

    size_single_pipe = AlignUp32(size_single_pipe, kVenusDmaAlign);

    /* :1465-1466 SAO 项按未对齐的 w/h 计（不是 aligned_width/height） */
    const UINT32 sao_bin_buffer_size =
        (64u * (((width + 32u) * (height + 32u)) >> 10)) + 384u;
    const UINT32 padded_bin_size = AlignUp32(size_single_pipe, kVenusDmaAlign);

    size_single_pipe = sao_bin_buffer_size + padded_bin_size;
    size_single_pipe = AlignUp32(size_single_pipe, kVenusDmaAlign);

    bitbin_size = size_single_pipe * kKonaNumVppPipes;
    return AlignUp32(bitbin_size, kVenusDmaAlign) * total_bitbin_buffers + 512u;
}

namespace detail {

/* 取大。源码是内核的 max_t(u32, a, b)；types.h 没有 min/max，故本地给一个。 */
inline UINT32 MaxU32(UINT32 a, UINT32 b)
{
    return a > b ? a : b;
}

/* calculate_enc_scratch1_size()（:1637-1791）逐字，H.264/H.265 共用一份实现，
 * 差异全部来自 lcu_size(16/32) 与 is_h265 两个入参。
 * `num_ref` 是 msm_vidc_get_num_ref_frames() 的返回值（:1856 调用点）。 */
inline UINT32 EncScratch1Size(UINT32 width, UINT32 height, UINT32 lcu_size,
                              UINT32 num_ref, BOOL ten_bit, UINT32 num_vpp_pipes,
                              BOOL is_h265)
{
    const UINT32 width_lcu_num  = (width + lcu_size - 1u) / lcu_size;
    const UINT32 height_lcu_num = (height + lcu_size - 1u) / lcu_size;
    const UINT32 frame_num_lcu  = width_lcu_num * height_lcu_num;
    const UINT32 width_coded    = width_lcu_num * lcu_size;
    const UINT32 height_coded   = height_lcu_num * lcu_size;
    const UINT32 num_LCUMB = (height_coded / lcu_size) *
                             ((width_coded + lcu_size * 8u) / lcu_size);
    const UINT32 width_mb_num  = (width + 15u) >> 4;
    const UINT32 height_mb_num = (height + 15u) >> 4;
    const UINT32 bit_depth = ten_bit ? 10u : 8u;

    const UINT32 slice_info_bufsize =
        AlignUp32(256u + (frame_num_lcu << 4), kVenusDmaAlign);
    const UINT32 line_buf_ctrl_size = AlignUp32(width_coded, kVenusDmaAlign);
    const UINT32 line_buf_ctrl_size_buffid2 = AlignUp32(width_coded, kVenusDmaAlign);

    const UINT32 line_buf_data_size =
        (AlignUp32(bit_depth * width_coded + 1024u, kVenusDmaAlign) * 1u) +
        (AlignUp32((bit_depth * width_coded + 1024u) >> 1, kVenusDmaAlign) * 2u);

    UINT32 leftline_buf_ctrl_size =
        is_h265 ? ((height_coded + 32u) / 32u * 4u * 16u)
                : ((height_coded + 15u) / 16u * 5u * 16u);
    if (num_vpp_pipes > 1u) {
        leftline_buf_ctrl_size += 512u;
        leftline_buf_ctrl_size = AlignUp32(leftline_buf_ctrl_size, 512u) * num_vpp_pipes;
    }
    leftline_buf_ctrl_size = AlignUp32(leftline_buf_ctrl_size, kVenusDmaAlign);

    /* :1690-1694 源码用位掩码做「按 (256 << (pipes-1)) 对齐」 */
    const UINT32 recon_align = (kVenusDmaAlign << (num_vpp_pipes - 1u));
    const UINT32 leftline_buf_recon_pix_size =
        ((((ten_bit ? 1u : 0u) + 1u) * 2u * height_coded + kVenusDmaAlign) +
         recon_align - 1u) & (~(recon_align - 1u));

    UINT32 topline_buf_ctrl_size_FE =
        is_h265 ? (64u * (width_coded >> 5))
                : (kVenusDmaAlign + 16u * (width_coded >> 4));
    topline_buf_ctrl_size_FE = AlignUp32(topline_buf_ctrl_size_FE, kVenusDmaAlign);

    const UINT32 leftline_buf_ctrl_size_FE =
        ((((kVenusDmaAlign + 64u * (height_coded >> 4)) + recon_align - 1u) &
          (~(recon_align - 1u)))) * num_vpp_pipes;

    UINT32 leftline_buf_meta_recony =
        AlignUp32(kVenusDmaAlign + 64u * (height_coded / (8u * (ten_bit ? 4u : 8u))),
                  kVenusDmaAlign);
    leftline_buf_meta_recony *= num_vpp_pipes;

    UINT32 linebuf_meta_recon_uv =
        AlignUp32(kVenusDmaAlign + 64u * (height_coded / (4u * (ten_bit ? 4u : 8u))),
                  kVenusDmaAlign);
    linebuf_meta_recon_uv *= num_vpp_pipes;

    const UINT32 line_buf_recon_pix_size =
        AlignUp32((ten_bit ? 3u : 2u) * width_coded, kVenusDmaAlign);

    UINT32 col_mv_buf_size =
        is_h265 ? (16u * ((frame_num_lcu << 2) + 32u))
                : (3u * 16u * (width_lcu_num * height_lcu_num + 32u));
    col_mv_buf_size = AlignUp32(col_mv_buf_size, kVenusDmaAlign) * (num_ref + 1u);

    UINT32 h265e_colrcbuf_size = ((width_mb_num + 7u) >> 3) * 16u * 2u * height_mb_num;
    if (num_vpp_pipes > 1u)
        h265e_colrcbuf_size =
            AlignUp32(h265e_colrcbuf_size, kVenusDmaAlign) * num_vpp_pipes;
    h265e_colrcbuf_size = AlignUp32(h265e_colrcbuf_size, kVenusDmaAlign) *
                          kHfiMaxColFrame;

    UINT32 h265e_framerc_bufsize =
        is_h265 ? (256u + 16u * (14u + (((height_coded >> 5) + 7u) >> 3)))
                : (256u + 16u * (14u + (((height_coded >> 4) + 7u) >> 3)));
    h265e_framerc_bufsize *= 6u;   /* max numtilescol */
    if (num_vpp_pipes > 1u)
        h265e_framerc_bufsize =
            AlignUp32(h265e_framerc_bufsize, kVenusDmaAlign) * num_vpp_pipes;
    h265e_framerc_bufsize = AlignUp32(h265e_framerc_bufsize, 512u) * kHfiMaxColFrame;

    const UINT32 h265e_lcubitcnt_bufsize =
        AlignUp32(256u + 4u * frame_num_lcu, kVenusDmaAlign);
    const UINT32 h265e_lcubitmap_bufsize =
        AlignUp32(256u + (frame_num_lcu >> 3), kVenusDmaAlign);
    const UINT32 line_buf_sde_size =
        AlignUp32(256u + 16u * (width_coded >> 4), kVenusDmaAlign);

    UINT32 se_stats_bufsize;
    const UINT64 coded_area = static_cast<UINT64>(width_coded) * height_coded;
    if (coded_area > static_cast<UINT64>(4096u) * 2160u)
        se_stats_bufsize = 0u;
    else if (coded_area > static_cast<UINT64>(1920u) * 1088u)
        se_stats_bufsize = (40u * 4u * frame_num_lcu + 256u + 256u);
    else
        se_stats_bufsize = (1024u * frame_num_lcu + 256u + 256u);
    se_stats_bufsize = AlignUp32(se_stats_bufsize, kVenusDmaAlign) * 2u;

    const UINT32 override_buffer_size =
        AlignUp32(16u * ((num_LCUMB + 7u) >> 3), kVenusDmaAlign) * 2u;
    const UINT32 ir_buffer_size = (((frame_num_lcu << 1) + 7u) & (~7u)) * 3u;

    const UINT32 vpss_line_buffer_size_1 =
        ((((8192u) >> 2) << 5) * num_vpp_pipes) + 64u;
    const UINT32 vpss_line_buf =
        (((((MaxU32(width_coded, height_coded) + 3u) >> 2) << 5) + 256u) * 16u) +
        vpss_line_buffer_size_1;
    const UINT32 topline_bufsize_fe_1stg_sao =
        AlignUp32(16u * (width_coded >> 5), kVenusDmaAlign);

    /* :1777-1790 末尾一次性相加，不再整体对齐；temp_scratch_mv_bufsize 与
     * output_mv_bufsize 在源码里恒为 0，故不参与。 */
    return line_buf_ctrl_size + line_buf_data_size + line_buf_ctrl_size_buffid2 +
           leftline_buf_ctrl_size + vpss_line_buf + col_mv_buf_size +
           topline_buf_ctrl_size_FE + leftline_buf_ctrl_size_FE +
           line_buf_recon_pix_size + leftline_buf_recon_pix_size +
           leftline_buf_meta_recony + linebuf_meta_recon_uv + h265e_colrcbuf_size +
           h265e_framerc_bufsize + h265e_lcubitcnt_bufsize +
           h265e_lcubitmap_bufsize + line_buf_sde_size + topline_bufsize_fe_1stg_sao +
           override_buffer_size + kEncBseRegSize + kEncVppRegSize +
           kEncSpsPpsSliceHdrSize + kEncSliceCmdSize + kEncBseSliceCmdSize +
           ir_buffer_size + slice_info_bufsize + kEncLambdaLutSize + se_stats_bufsize +
           kEncScratch1Tail;
}

}  /* namespace detail */

/* calculate_h264e_scratch1_size()（:1793-1798）: lcu=16, is_h265=false */
inline UINT32 ComputeH264eScratch1(UINT32 width, UINT32 height, UINT32 num_ref_frames,
                                   BOOL ten_bit = false,
                                   UINT32 num_vpp_pipes = kKonaNumVppPipes)
{
    if (width == 0u || height == 0u || num_vpp_pipes == 0u)
        return 0u;
    return detail::EncScratch1Size(width, height, 16u, num_ref_frames, ten_bit,
                                   num_vpp_pipes, false);
}

/* calculate_h265e_scratch1_size()（:1800-1805）: lcu=32, is_h265=true */
inline UINT32 ComputeH265eScratch1(UINT32 width, UINT32 height, UINT32 num_ref_frames,
                                   BOOL ten_bit = false,
                                   UINT32 num_vpp_pipes = kKonaNumVppPipes)
{
    if (width == 0u || height == 0u || num_vpp_pipes == 0u)
        return 0u;
    return detail::EncScratch1Size(width, height, 32u, num_ref_frames, ten_bit,
                                   num_vpp_pipes, true);
}

/* hfi_iris2_enc_dpb_buffer_size()（:1856-1904）的 8bit 分支逐字：
 *   aligned_height = ALIGN(h, 32)      chroma_height = ALIGN(h>>1, 32)
 *   aligned_width  = ALIGN(w, 128)
 *   meta_stride    = ALIGN(ROUNDUP(w, 32), 64)
 *   meta_buf_h     = ALIGN(ROUNDUP(h, 8), 16)
 *   meta           = ALIGN(meta_stride * meta_buf_h, 4096)
 *   size           = (aligned_height + chroma_height) * aligned_width + meta + meta
 * Y 与 UV 各一份 metadata，两份大小相同；10bit 走另一套 TP10 几何（未实现）。 */
inline UINT32 ComputeEncDpb8Bit(UINT32 width, UINT32 height)
{
    if (width == 0u || height == 0u)
        return 0u;

    const UINT32 aligned_height = AlignUp32(height, kEncDpbHeightAlign);
    const UINT32 chroma_height  = AlignUp32(height >> 1, kEncDpbHeightAlign);
    const UINT32 aligned_width  = AlignUp32(width, kEncDpbWidthAlign);

    const UINT32 meta_stride = AlignUp32(detail::RoundUpDiv(width, 32u), 64u);
    const UINT32 meta_buf_h  = AlignUp32(detail::RoundUpDiv(height, 8u), 16u);
    const UINT32 meta = AlignUp32(meta_stride * meta_buf_h, kVenusPlaneAlign);

    return (aligned_height + chroma_height) * aligned_width + meta + meta;
}

/* calculate_enc_scratch2_size()（:1907-1934）逐字（MVP 无缩放/旋转，故
 * downscale && (rotation||flip) 的附加项不触发）：
 *   size = dpb8bit(w,h) * (num_ref + 1) + 4096
 * 乘的是 num_ref+1（DPB 张数），不是 num_ref。 */
inline UINT32 ComputeEncScratch2(UINT32 width, UINT32 height, UINT32 num_ref_frames)
{
    if (width == 0u || height == 0u)
        return 0u;
    return ComputeEncDpb8Bit(width, height) * (num_ref_frames + 1u) + 4096u;
}

/* msm_vidc_get_encoder_internal_buffer_sizes()（:512-605）的四个 size。
 * HFI buffer type：SCRATCH=0x6 / SCRATCH_1=0x7 / SCRATCH_2=0x8 / PERSIST=0x4，
 * 每块 count=1、256 对齐（:597-602）；PERSIST 恒为 102400。 */
struct EncodeInternalBuffers {
    UINT32 scratch;
    UINT32 scratch1;
    UINT32 scratch2;
    UINT32 persist;
};

/* H.264：work_mode 来自 msm_vidc_decide_work_mode_ar50()（msm_vidc_clocks.c:1395-1401）
 * —— CBR / CBR_VFR / RC_OFF => 1，VBR / MBR / CQ => 2。这条直接决定 SCRATCH 的 3 倍差。 */
inline EncodeInternalBuffers ComputeH264EncodeInternalBuffers(
    UINT32 width, UINT32 height, UINT32 work_mode, UINT32 num_ref_frames,
    UINT32 rc_type = kHostRcCbr)
{
    EncodeInternalBuffers out = {0u, 0u, 0u, 0u};
    if (width == 0u || height == 0u)
        return out;
    out.scratch = ComputeEncScratch(width, height, kEncCodecH264, work_mode, rc_type);
    out.scratch1 = ComputeH264eScratch1(width, height, num_ref_frames);
    out.scratch2 = ComputeEncScratch2(width, height, num_ref_frames);
    out.persist = kEncPersistSize;
    return out;
}

/* HEVC：同一套调度，只有 codec 决定 LCU(32) 与 SCRATCH_1 的 is_h265 分支。 */
inline EncodeInternalBuffers ComputeHevcEncodeInternalBuffers(
    UINT32 width, UINT32 height, UINT32 work_mode, UINT32 num_ref_frames,
    UINT32 rc_type = kHostRcCbr)
{
    EncodeInternalBuffers out = {0u, 0u, 0u, 0u};
    if (width == 0u || height == 0u)
        return out;
    out.scratch = ComputeEncScratch(width, height, kEncCodecHevc, work_mode, rc_type);
    out.scratch1 = ComputeH265eScratch1(width, height, num_ref_frames);
    out.scratch2 = ComputeEncScratch2(width, height, num_ref_frames);
    out.persist = kEncPersistSize;
    return out;
}

}  /* namespace dagu_video */

#endif /* DAGU_VIDEO_IRIS2_BUFFER_CALC_H */
