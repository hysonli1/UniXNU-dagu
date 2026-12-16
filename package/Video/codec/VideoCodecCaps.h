/* VideoCodecCaps.h —— SM8250-AC (dagu) IRIS2 解码能力表 + 准入判定
 *
 * 目标平台：SM8250-AC (dagu)，AppleD5500 (IRIS2) 视频解码驱动，v144 Wave 1。
 *
 * ============================ 为什么需要这张表 ============================
 * 21H461 的 `AppleD5500.kext` 在 `sel0` 里只把 codec 分成三类（见
 * AppleD5500Abi.h 的 CodecType）：2 = CH264Decoder、3 = CHEVCDecoder、
 * 1 = CMPEG4Decoder（我们不走）。除此之外**没有任何**「这条流能不能解」的
 * 判定：几何/chroma/位深全部由 `CreateDecodeDeviceOut` 的 +0x10..+0x43 带下去
 * （见 SpsParser.h 的逐字节布局）。所以「能力门禁」必须在**我们**这一层做完，
 * 否则越界的 SPS 会一路走到固件里，轻则黑屏重则 DMA 到大缓冲之外。
 *
 * ============================ 表数据来源 ==================================
 * 尺寸域（v149 起完全对齐 kona msm_vidc 的硬件能力判定，宽高比无关）：
 *   - 下界 96x96 有本仓自证：IRIS2 固件对 < 96x96 直接回 SESSION_ERROR 0x1008
 *     （见 core/Iris2SessionRunner.h、codec/H264/Iris2SelfTest.h 的 v129 记录）；
 *   - 上界宽、高**各自独立** <= 4096（kona 平台表的 max W / max H）。
 *     v148b 现场踩过：旧判据「长边 <= 4096 且 短边 <= 2160」把 4K30 HEVC
 *     3840x2176 拒成 `d5500 sel0 reject codec=3 admit=-6 ... 3840x2176`——
 *     2160 只是 16:9 的显示高度，不是硬件上限；HEVC 的 32/64-CTU 对齐会把
 *     2160p 编码成 coded_height=2176（crop_bottom=16），所以短边 2160 的
 *     钳制必须去掉，否则 4K HEVC 与 1:1 / 4:3 / 21:9 等非 16:9 全被误拒；
 *   - 真正的面积约束是**每帧宏块数**：`mbs = ceil(w/16) * ceil(h/16)` 必须
 *     <= `max_mbs_per_frame`（36864 = 256*144 = 4096/16 * 2304/16，即 kona 的
 *     MAX_MB_PER_FRAME / NUM_MBS_4k，与 core/Iris2BufferCalc.h 的 `kNumMbs4k`
 *     同值）。于是 3840x2176(240*136=32640) / 4096x2176(256*136=34816) /
 *     2560x2560(160*160=25600) / 3072x2304(192*144=27648) 全过，而
 *     4096x2320(256*145=37120) / 4096x4096(65536) 被拒。
 * 本仓 v143 现场测试已经跑过 **1080x1920 竖屏** 视频；v149 之后判据与方向
 * 完全无关（逐边独立区间 + 宏块面积），竖屏 / 方形 / 4:3 / 21:9 一视同仁，
 * 见 `AdmitStream`。
 *
 * ============================ 设计要点 ====================================
 * 1) 表驱动：`CodecCap` 是一行 POD，加 codec 只加一行 + switch 一个 case；
 * 2) O(1)：`LookupCodecCap` 是 2-case 的 switch，编译成 cmp/b.cc 两条指令，
 *    没有数组遍历、没有字符串比较；
 * 3) 零静态构造器：全部 `static constexpr` POD（常量初始化，不产生
 *    `__GLOBAL__sub_I_*`），inline 函数无状态；
 * 4) 位深**故意**只开 8-bit：HEVC Main10 的 P010 输出面（M3）还没落地，
 *    到时候只改 `kCapHevc.bit_depth_mask` 一个 bit（`| kBitDepth10`）即可，
 *    不需要动 AdmitStream 的逻辑。H.264 侧同理（High10 需要 10-bit 面）。
 */
#ifndef DAGU_VIDEO_CODEC_CAPS_H
#define DAGU_VIDEO_CODEC_CAPS_H

#include "types.h"
#include "AppleD5500Abi.h"
#include "SpsParser.h"

namespace dagu_video {

/* ------------------------------ 能力位图 ---------------------------------- */
/* 下标与 H.264/H.265 的 chroma_format_idc 一一对应（0..3），
 * 所以 `(mask >> idc) & 1` 就是「支持与否」，AdmitStream 里不用再查表。 */
enum ChromaMask : UINT32 {
    kChroma400 = 1u << 0,   /* 4:0:0 单色 */
    kChroma420 = 1u << 1,   /* 4:2:0（NV12 / '420v'，本平台主力） */
    kChroma422 = 1u << 2,   /* 4:2:2（IRIS2 无对应输出面，全关） */
    kChroma444 = 1u << 3    /* 4:4:4（同上，全关） */
};

/* 位深位图：只表达「8-bit / 10-bit」两档；12-bit 等更高档位目前不支持，
 * 也没有位可表达——AdmitStream 遇到 `bit_depth_*_minus8` 不是 0/2 的一律拒。 */
enum BitDepthMask : UINT32 {
    kBitDepth8  = 1u << 0,
    kBitDepth10 = 1u << 1
};

/* ------------------------------ 单 codec 能力 ------------------------------ */
/* 纯 POD，全部字段都是常量初始化的标量，可以安全地 `static constexpr`。 */
struct CodecCap {
    UINT32 d5500_codec;    /* d5500::CodecType 的数值（2 = H.264，3 = HEVC） */
    UINT32 chroma_mask;    /* ChromaMask 的按位 or */
    UINT32 bit_depth_mask; /* BitDepthMask 的按位 or */
    UINT32 min_w;          /* 最小宽度（含） */
    UINT32 min_h;          /* 最小高度（含） */
    UINT32 max_w;          /* 宽度上限（含）：与 max_h 相互独立，宽高比无关 */
    UINT32 max_h;          /* 高度上限（含）：与 max_w 相互独立，宽高比无关 */
    UINT32 max_mbs_per_frame;  /* 每帧 16x16 宏块数上限（含）：真正的面积约束 */
    BOOL   allow_interlaced;               /* 是否允许场编码（frame_mbs_only_flag==0） */
    BOOL   allow_separate_colour_plane;    /* 是否允许 separate_colour_plane_flag==1 */
};

/* 每帧宏块数上限 —— kona `MAX_MB_PER_FRAME` / `NUM_MBS_4k`：
 * ((4096+15)>>4) * ((2304+15)>>4) = 256 * 144 = 36864。
 * 与 core/Iris2BufferCalc.h 的 `kNumMbs4k` 必须同值（那边用它算输入码流缓冲
 * 尺寸，这边用它做面积门禁）；改一处就要改另一处，故两边都写成同一表达式。 */
enum : UINT32 {
    kMaxMbsPerFrame4k = ((4096u + 15u) >> 4) * ((2304u + 15u) >> 4)
};

/* H.264：4:2:0 + 4:0:0，8-bit，96x96..4096x4096 且每帧 <= 36864 宏块；
 * 不支持场编码/独立色彩平面。
 * 现场已知：本平台只解 8-bit 4:2:0 的 'avc1'；4:0:0 保留（解码器能把
 * chroma_format_idc=0 当单色解，v143 的 bug 就出在这里，所以现在显式开）。*/
static constexpr CodecCap kCapH264 = {
    d5500::kCodecH264,
    static_cast<UINT32>(kChroma420) | static_cast<UINT32>(kChroma400),
    static_cast<UINT32>(kBitDepth8),
    96u, 96u, 4096u, 4096u,
    static_cast<UINT32>(kMaxMbsPerFrame4k),
    /* allow_interlaced            */ false,
    /* allow_separate_colour_plane */ false
};

/* HEVC：同样 4:2:0 + 4:0:0、8-bit、96x96..4096x4096 且每帧 <= 36864 宏块。
 * 4K30 的 3840x2176（CTU 对齐后 coded_height=2176）必须在这里放行——v148b
 * 真机 9 号视频就是被旧 2160 短边上限拒掉的（admit=-6）。
 *
 * ⚠ 10-bit 故意**没有**打开：HEVC Main10 需要 P010 双字节输出面（M3 才做），
 *   现在放进来只会让解码器按 8-bit 面写 10-bit 数据。M3 落地 P010 之后，
 *   这里只改一个 bit 即可启用：
 *       static_cast<UINT32>(kBitDepth8) | static_cast<UINT32>(kBitDepth10)
 *   AdmitStream 的判定逻辑一行都不用动（它已经把 minus8==2 映射到 kBitDepth10）。*/
static constexpr CodecCap kCapHevc = {
    d5500::kCodecHEVC,
    static_cast<UINT32>(kChroma420) | static_cast<UINT32>(kChroma400),
    static_cast<UINT32>(kBitDepth8),
    96u, 96u, 4096u, 4096u,
    static_cast<UINT32>(kMaxMbsPerFrame4k),
    /* allow_interlaced            */ false,
    /* allow_separate_colour_plane */ false
};

/* ------------------------------ O(1) 查表 --------------------------------- */
/* 只有两组 case，clang -O2 编成 `cmp w0,#2 / b.eq / cmp w0,#3 / csel`。
 * 返回 nullptr 表示这个 d5500 codec 我们不驱动（0/'h264'、1/'mp4v'、>=4）。 */
static inline const CodecCap *LookupCodecCap(UINT32 d5500_codec)
{
    switch (d5500_codec) {
    case d5500::kCodecH264: return &kCapH264;
    case d5500::kCodecHEVC: return &kCapHevc;
    default:                return nullptr;
    }
}

/* ------------------------------ 准入状态码 -------------------------------- */
/* 全部 <= 0，0 == 通过；负值彼此不同，日志里可以直接打出原因。
 * 顺序即判定顺序（AdmitStream 按这个顺序短路，所以同一个流永远得到同一个
 * 首个失败原因，测试可以精确断言）。 */
enum AdmitStatus : INT32 {
    kAdmitOk                      =  0,
    kAdmitUnsupportedCodec        = -1,  /* d5500 codec 不是 2/3 */
    kAdmitInvalidSps              = -2,  /* sps.valid == false，或 codec 与参数不符 */
    kAdmitUnsupportedChroma       = -3,  /* chroma_format_idc 不在 chroma_mask 里 */
    kAdmitUnsupportedBitDepth     = -4,  /* 8/10 以外，或 luma/chroma 位深不一致 */
    kAdmitUnsupportedInterlaced   = -5,  /* 场编码而 cap 不允许 */
    kAdmitOutOfRangeSize          = -6,  /* 宽/高越界，或每帧宏块数 > max_mbs_per_frame */
    kAdmitUnsupportedSeparatePlane = -7  /* separate_colour_plane_flag 而 cap 不允许 */
};

/* 判定「这条 SPS 能不能交给 IRIS2 解」。实现在 SpsParser.cpp（唯一实现，
 * 避免每个 TU 各编一份、也便于测试只链接一个 .o）。
 * 判定顺序：codec -> valid -> separate_plane -> chroma -> bitdepth -> interlace -> size。*/
AdmitStatus AdmitStream(UINT32 d5500_codec, const ParsedSps &sps);

} /* namespace dagu_video */

#endif /* DAGU_VIDEO_CODEC_CAPS_H */
