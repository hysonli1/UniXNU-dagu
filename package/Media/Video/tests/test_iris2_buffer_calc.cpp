/* test_iris2_buffer_calc.cpp —— Iris2BufferCalc.h 的数值回归测试（host 侧）
 *
 * 期望值来源：把小米 kona 内核源码中对应函数逐字抽出编译后运行所得
 * （include/uapi/media/msm_media_info.h 的 VENUS_* 与
 *   techpack/video/msm/vidc/msm_vidc_buffer_calculations.c 的 IRIS2 计算函数，
 *   num_vpp_pipes = 4、COLOR_FMT_NV12_UBWC、DPB count = 8）。
 * 线性 NV12 使用高通官方 **COLOR_FMT_NV12_128**（msm_media_info.h:100-107, 835-990）
 * 的 128 x 32 / 16 倍数 —— 这是 venus.b09 校验 FTB alloc_len 的那套几何，而不是
 * 512 x 512 / 256 的 COLOR_FMT_NV12。因此本文件里的常量是“内核算出来的数”，
 * 不是手推的数。
 *
 * 覆盖：
 *   0) NV12_128 精确契约：1x1 / 128x128 / 1280x720 / 1080p / 4K(2160 与 2176)；
 *   1) 128x128 / 640x480 / 1920x1080 / 3840x2160 的逐值比对（线性 NV12 + UBWC + 内部缓冲 + 输入）；
 *   2) 对齐不变量（%128 / %32 / %16 / %4096、total >= y+uv）在非 2 的幂尺寸上同样成立；
 *   3) 单调性（分辨率增大时各尺寸不减）；
 *   4) 交错窗口边界 1920x1088 / 1920x1089 的 ×2 行为；
 *   5) 0 尺寸退化。
 */
#include <cstdio>

#include "Iris2BufferCalc.h"

using namespace dagu_video;

namespace {

int g_failures = 0;
int g_checks = 0;

void CheckU32(const char *label, UINT32 got, UINT32 want)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s: got %u, want %u\n", label, got, want);
    }
}

void CheckTrue(const char *label, BOOL cond)
{
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::printf("FAIL %s\n", label);
    }
}

struct Case {
    UINT32 width;
    UINT32 height;
    UINT32 y_stride;
    UINT32 y_scanlines;
    UINT32 uv_stride;
    UINT32 uv_scanlines;
    UINT32 y_bytes;
    UINT32 uv_bytes;
    UINT32 total_bytes;
    UINT32 ubwc_bytes;
    UINT32 h264_scratch;
    UINT32 h264_scratch1;
    UINT32 h264_persist1;
    UINT32 hevc_scratch;
    UINT32 hevc_scratch1;
    UINT32 hevc_persist1;
};

/* 期望值 = kona 内核函数实测输出 */
const Case kCases[] = {
    /* 128x128：stride 128, scanlines 128, UV 64 -> 24576（中断逐值） */
    {128u, 128u, 128u, 128u, 128u, 64u,
     16384u, 8192u, 24576u, 40960u,
     5652480u, 411904u, 147456u,
     5652480u, 787456u, 119040u},
    /* 640x480 */
    {640u, 480u, 640u, 480u, 640u, 240u,
     307200u, 153600u, 462848u, 507904u,
     5652480u, 2276096u, 147456u,
     5652480u, 3896064u, 119040u},
    /* 1920x1080 */
    {1920u, 1080u, 1920u, 1088u, 1920u, 544u,
     2088960u, 1044480u, 3133440u, 3219456u,
     12533760u, 9041664u, 147456u,
     12533760u, 20093952u, 119040u},
    /* 3840x2160 */
    {3840u, 2160u, 3840u, 2176u, 3840u, 1088u,
     8355840u, 4177920u, 12533760u, 12591104u,
     49766400u, 27060480u, 147456u,
     49766400u, 72870912u, 119040u},
};

void PrintSize(const char *tag, UINT32 w, UINT32 h)
{
    std::printf("%s %ux%u\n", tag, w, h);
}

void TestKnownValues()
{
    for (UINT32 i = 0; i < (sizeof(kCases) / sizeof(kCases[0])); ++i) {
        const Case &c = kCases[i];
        PrintSize("case", c.width, c.height);

        const PlaneGeometry g = ComputeLinearNv12Geometry(c.width, c.height);
        CheckU32("y_stride", g.y_stride, c.y_stride);
        CheckU32("y_scanlines", g.y_scanlines, c.y_scanlines);
        CheckU32("uv_stride", g.uv_stride, c.uv_stride);
        CheckU32("uv_scanlines", g.uv_scanlines, c.uv_scanlines);
        CheckU32("y_bytes", g.y_bytes, c.y_bytes);
        CheckU32("uv_bytes", g.uv_bytes, c.uv_bytes);
        CheckU32("total_bytes", g.total_bytes, c.total_bytes);

        CheckU32("ubwc_bytes", ComputeNv12UbwcSize(c.width, c.height), c.ubwc_bytes);

        /* kona 的 H.264 DPB 数就是 OUTPUT 端口的 count_min = 8 */
        const DecodeInternalBuffers h264 =
            ComputeH264DecodeInternalBuffers(c.width, c.height, kH264MinDpbCount);
        CheckU32("h264.scratch", h264.scratch, c.h264_scratch);
        CheckU32("h264.scratch1", h264.scratch1, c.h264_scratch1);
        CheckU32("h264.persist1", h264.persist1, c.h264_persist1);
        CheckU32("h264.min_dpb_count", h264.min_dpb_count, 8u);
        CheckU32("h264.min_opb_count", h264.min_opb_count, 8u);

        const DecodeInternalBuffers hevc =
            ComputeHevcDecodeInternalBuffers(c.width, c.height, kHevcMinDpbCount);
        CheckU32("hevc.scratch", hevc.scratch, c.hevc_scratch);
        CheckU32("hevc.scratch1", hevc.scratch1, c.hevc_scratch1);
        CheckU32("hevc.persist1", hevc.persist1, c.hevc_persist1);

        /* ≤4K 一律按 4K 的 MB 数取输入缓冲（kona 的 safe floor） */
        CheckU32("input_size", ComputeDecodeInputSize(c.width, c.height), 7077888u);
    }
}

void TestAlignmentInvariants()
{
    /* 故意取非 2 的幂、非 16 倍数、含奇数高度，覆盖对齐路径 */
    for (UINT32 w = 1u; w <= 601u; w += 37u) {
        for (UINT32 h = 1u; h <= 401u; h += 53u) {
            const PlaneGeometry g = ComputeLinearNv12Geometry(w, h);
            CheckTrue("y_stride%128", (g.y_stride % 128u) == 0u);
            CheckTrue("y_scanlines%32", (g.y_scanlines % 32u) == 0u);
            CheckTrue("uv_stride==y_stride", g.uv_stride == g.y_stride);
            CheckTrue("uv_scanlines%16", (g.uv_scanlines % 16u) == 0u);
            CheckTrue("total%4096", (g.total_bytes % 4096u) == 0u);
            CheckTrue("total>=planes", g.total_bytes >= (g.y_bytes + g.uv_bytes));

            const UINT32 ubwc = ComputeNv12UbwcSize(w, h);
            CheckTrue("ubwc%4096", (ubwc % 4096u) == 0u);
            /* 不断言 ubwc >= 线性 plane 字节数：两者的 scanline 对齐不同
             * （UBWC 32 / 线性 32，但 UBWC 还要算 metadata 并可能命中交错 ×2），
             * 小分辨率下大小关系没有单向性。 */

            const DecodeInternalBuffers b =
                ComputeH264DecodeInternalBuffers(w, h, kH264MinDpbCount);
            CheckTrue("scratch%256", (b.scratch % 256u) == 0u);
            CheckTrue("scratch1%256", (b.scratch1 % 256u) == 0u);
            CheckTrue("persist1%256", (b.persist1 % 256u) == 0u);
            CheckTrue("persist1 constant", b.persist1 == 147456u);
            CheckTrue("input%4096", (ComputeDecodeInputSize(w, h) % 4096u) == 0u);
        }
    }
}

void TestMonotonicity()
{
    /* kCases 按分辨率升序排列，各尺寸必须不减 */
    for (UINT32 i = 1; i < (sizeof(kCases) / sizeof(kCases[0])); ++i) {
        const Case &p = kCases[i - 1u];
        const Case &c = kCases[i];

        PlaneGeometry gp = ComputeLinearNv12Geometry(p.width, p.height);
        PlaneGeometry gc = ComputeLinearNv12Geometry(c.width, c.height);
        CheckTrue("mono linear", gc.total_bytes >= gp.total_bytes);
        CheckTrue("mono ubwc", ComputeNv12UbwcSize(c.width, c.height) >=
                                   ComputeNv12UbwcSize(p.width, p.height));

        DecodeInternalBuffers hp =
            ComputeH264DecodeInternalBuffers(p.width, p.height, kH264MinDpbCount);
        DecodeInternalBuffers hc =
            ComputeH264DecodeInternalBuffers(c.width, c.height, kH264MinDpbCount);
        CheckTrue("mono h264 scratch", hc.scratch >= hp.scratch);
        CheckTrue("mono h264 scratch1", hc.scratch1 >= hp.scratch1);
        CheckTrue("mono h264 persist1", hc.persist1 >= hp.persist1);

        DecodeInternalBuffers ep =
            ComputeHevcDecodeInternalBuffers(p.width, p.height, kHevcMinDpbCount);
        DecodeInternalBuffers ec =
            ComputeHevcDecodeInternalBuffers(c.width, c.height, kHevcMinDpbCount);
        CheckTrue("mono hevc scratch", ec.scratch >= ep.scratch);
        CheckTrue("mono hevc scratch1", ec.scratch1 >= ep.scratch1);
    }

    /* 更多 DPB -> SCRATCH_1 单调增（CoMV 按张数计费） */
    DecodeInternalBuffers b8 = ComputeH264DecodeInternalBuffers(1920u, 1080u, 8u);
    DecodeInternalBuffers b16 = ComputeH264DecodeInternalBuffers(1920u, 1080u, 16u);
    CheckTrue("dpb grows scratch1", b16.scratch1 > b8.scratch1);
    CheckTrue("dpb keeps scratch", b16.scratch == b8.scratch);

    /* 传 0 时回落到 kona 默认 DPB 数，结果与显式 8 相同 */
    DecodeInternalBuffers b0 = ComputeH264DecodeInternalBuffers(1920u, 1080u, 0u);
    CheckU32("dpb0 == dpb8", b0.scratch1, b8.scratch1);
}

void TestInterlaceWindow()
{
    /* 1920x1088 命中 kona 的“可交错”窗口（MB/帧 = 8160 == 上限），整块 ×2 */
    CheckU32("ubwc 1920x1088", ComputeNv12UbwcSize(1920u, 1088u), 3219456u);
    /* 1920x1089 越界 -> 走逐行分支，不再 ×2 */
    CheckU32("ubwc 1920x1089", ComputeNv12UbwcSize(1920u, 1089u), 3276800u);
    CheckU32("lin 1920x1088", ComputeLinearNv12Geometry(1920u, 1088u).total_bytes,
             3133440u);
}

void TestHevcTenBitInput()
{
    /* HEVC/VP9 路径在 kona 上再加 25%（10bit 上限）：7077888 * 1.25 = 8847360 */
    CheckU32("input hevc", ComputeDecodeInputSize(1920u, 1080u, true), 8847360u);
    CheckU32("input h264", ComputeDecodeInputSize(1920u, 1080u, false), 7077888u);
    /* 8K 路径：num_mbs > NUM_MBS_4k -> base = 64800, div = 4 */
    /* raw = 64800*256*3/2/4 = 6220800，再 ALIGN(...,4096) = 6221824 */
    CheckU32("input 8k", ComputeDecodeInputSize(7680u, 4320u), 6221824u);
}

void TestDegenerate()
{
    const PlaneGeometry g = ComputeLinearNv12Geometry(0u, 1080u);
    CheckU32("zero y_stride", g.y_stride, 0u);
    CheckU32("zero total", g.total_bytes, 0u);
    CheckU32("zero ubwc", ComputeNv12UbwcSize(1920u, 0u), 0u);

    const DecodeInternalBuffers b = ComputeH264DecodeInternalBuffers(0u, 0u, 8u);
    CheckU32("zero scratch", b.scratch, 0u);
    CheckU32("zero scratch1", b.scratch1, 0u);
    CheckU32("zero persist1", b.persist1, 0u);
    CheckU32("zero input", ComputeDecodeInputSize(0u, 0u), 0u);

    /* 1x1：NV12_128 的下限 = 128x32 luma + 128x16 chroma = 6144，再 ALIGN 4096 */
    CheckU32("1x1 lin", ComputeLinearNv12Geometry(1u, 1u).total_bytes, 8192u);
    CheckU32("1x1 ubwc", ComputeNv12UbwcSize(1u, 1u), 32768u);
}

/* -------------------------------------------------------------------------- *
 * NV12_128 精确契约。这是驱动与固件之间唯一的线性 NV12 几何来源：
 *   VENUS_Y_STRIDE_NV12_128(w) = ALIGN(w,128)     VENUS_Y_SCANLINES_NV12_128(h) = ALIGN(h,32)
 *   VENUS_UV_STRIDE_NV12_128   = Y stride         VENUS_UV_SCANLINES_NV12_128(h) = ALIGN((h+1)>>1,16)
 * 每个数字都逐字写死（绝不写“>=”或“约等于”）：固件的 FTB 校验是
 * alloc_len >= VENUS_BUFFER_SIZE(NV12_128)，差一个字节就是 SYS_ERROR。
 * -------------------------------------------------------------------------- */
void TestNv12_128Contract()
{
    struct Nv12Case {
        UINT32 w, h;
        UINT32 y_stride, y_scanlines, uv_stride, uv_scanlines;
        UINT32 y_bytes, uv_bytes, total_bytes;
    };
    const Nv12Case cases[] = {
        /* 1x1 是 plane constraints 的来源，也是“最小合法几何” */
        {1u, 1u, 128u, 32u, 128u, 16u, 4096u, 2048u, 8192u},
        /* 内置 self-test 的分辨率 */
        {128u, 128u, 128u, 128u, 128u, 64u, 16384u, 8192u, 24576u},
        /* 720p */
        {1280u, 720u, 1280u, 736u, 1280u, 368u, 942080u, 471040u, 1413120u},
        /* 1080p（AppleD5500 的 M2 目标） */
        {1920u, 1080u, 1920u, 1088u, 1920u, 544u,
         2088960u, 1044480u, 3133440u},
        /* 4K 与它的 16 行对齐高度：venus.b09 下同为 12,533,760 B */
        {3840u, 2160u, 3840u, 2176u, 3840u, 1088u,
         8355840u, 4177920u, 12533760u},
        {3840u, 2176u, 3840u, 2176u, 3840u, 1088u,
         8355840u, 4177920u, 12533760u},
    };
    for (UINT32 i = 0; i < (sizeof(cases) / sizeof(cases[0])); ++i) {
        const Nv12Case &c = cases[i];
        std::printf("nv12_128 %ux%u\n", c.w, c.h);
        const PlaneGeometry g = ComputeLinearNv12Geometry(c.w, c.h);
        CheckU32("128.y_stride", g.y_stride, c.y_stride);
        CheckU32("128.y_scanlines", g.y_scanlines, c.y_scanlines);
        CheckU32("128.uv_stride", g.uv_stride, c.uv_stride);
        CheckU32("128.uv_scanlines", g.uv_scanlines, c.uv_scanlines);
        CheckU32("128.y_bytes", g.y_bytes, c.y_bytes);
        CheckU32("128.uv_bytes", g.uv_bytes, c.uv_bytes);
        CheckU32("128.total_bytes", g.total_bytes, c.total_bytes);
    }
    /* 1080p/4K 的总量必须正好是 4096 的倍数（固件的 alloc_len 契约） */
    CheckTrue("1080p%4096", (ComputeLinearNv12Geometry(1920u, 1080u).total_bytes % 4096u) == 0u);
    CheckTrue("4k%4096", (ComputeLinearNv12Geometry(3840u, 2160u).total_bytes % 4096u) == 0u);
    /* 2160 与 2176 必须收敛到同一个大小，否则同一张 4K 画面会随裁剪高度变尺寸 */
    CheckTrue("4k same size", ComputeLinearNv12Geometry(3840u, 2160u).total_bytes ==
                                  ComputeLinearNv12Geometry(3840u, 2176u).total_bytes);
    /* 常量本身：这是“唯一格式码 0x02 + 唯一倍数”的另一半证据 */
    CheckU32("knv12 stride", kNv12StrideAlign, 128u);
    CheckU32("knv12 y scan", kNv12YScanlineAlign, 32u);
    CheckU32("knv12 uv scan", kNv12UvScanlineAlign, 16u);
}

/* -------------------------------------------------------------------------- *
 * Encoder (venc) contract.
 *
 * Reference values come from the same discipline as the decoder section above:
 * techpack/video/msm/vidc/msm_vidc_buffer_calculations.c
 *   calculate_enc_scratch_size()               (:1440-1475)
 *   calculate_enc_scratch1_size()              (:1637-1791)
 *   hfi_iris2_enc_dpb_buffer_size()            (:1856-1904, 8bit)
 *   calculate_enc_scratch2_size()              (:1907-1934)
 *   msm_vidc_calculate_enc_output_frame_size() (:1024-1072)
 * was lifted verbatim, compiled and run with the kona parameters
 * (num_vpp_pipes=4, 8bit, num_ref=1, CBR => work_mode=1), then diffed against this
 * header value by value.  Every number below is pinned: these become the
 * SET_BUFFERS buffer_size words, so one byte off is a SYS_ERROR.
 * -------------------------------------------------------------------------- */
void TestEncodeContract()
{
    /* 1080p linear NV12 in the 512 geometry is exactly 4,718,592 B - the kernel's
     * arm64 encoder-input candidate (msm_media_info.h:7-9). */
    CheckU32("enc.nv12_512.1080p",
             ComputeLinearNv12Geometry512(1920u, 1080u).total_bytes, 4718592u);
    CheckU32("enc.nv12_512.128",
             ComputeLinearNv12Geometry512(128u, 128u).total_bytes, 393216u);
    CheckU32("enc.nv12_512.720p",
             ComputeLinearNv12Geometry512(1280u, 720u).total_bytes, 2359296u);
    CheckU32("enc.nv12_512.4k",
             ComputeLinearNv12Geometry512(3840u, 2160u).total_bytes, 15728640u);
    {
        const PlaneGeometry g512 = ComputeLinearNv12Geometry512(1920u, 1080u);
        CheckU32("enc.512.y_stride", g512.y_stride, 2048u);
        CheckU32("enc.512.y_scanlines", g512.y_scanlines, 1536u);
        CheckU32("enc.512.uv_scanlines", g512.uv_scanlines, 768u);
        CheckTrue("enc.512.stride%512", (g512.y_stride % 512u) == 0u);
        CheckTrue("enc.512.scanlines%512", (g512.y_scanlines % 512u) == 0u);
        CheckTrue("enc.512.uv%256", (g512.uv_scanlines % 256u) == 0u);
        CheckTrue("enc.512 > nv12_128",
                  g512.total_bytes > ComputeLinearNv12Geometry(1920u, 1080u).total_bytes);
    }

    struct EncCase {
        UINT32 width;
        UINT32 height;
        UINT32 codec;
        UINT32 scratch;    /* work_mode 1 (CBR) */
        UINT32 scratch1;
        UINT32 scratch2;
        UINT32 persist;
        UINT32 out_size;   /* sizeimage -> BUFFER_SIZE_MINIMUM (OUTPUT) */
    };
    /* CBR => work_mode 1, num_ref = 1, pipes = 4, 8bit */
    const EncCase cases[] = {
        {128u, 128u, kEncCodecH264, 107008u, 940992u, 69632u, 102400u, 49152u},
        {1920u, 1080u, kEncCodecH264, 13079040u, 19661952u, 6320128u, 102400u,
         1568768u},
        {128u, 128u, kEncCodecHevc, 107008u, 833184u, 69632u, 102400u, 61440u},
        {1920u, 1080u, kEncCodecHevc, 13079040u, 6402064u, 6320128u, 102400u,
         1961984u},
    };

    for (UINT32 i = 0; i < (sizeof(cases) / sizeof(cases[0])); ++i) {
        const EncCase &c = cases[i];
        std::printf("enc %ux%u codec=%x\n", c.width, c.height, c.codec);

        const EncodeInternalBuffers b =
            (c.codec == kEncCodecH264)
                ? ComputeH264EncodeInternalBuffers(c.width, c.height, 1u, 1u)
                : ComputeHevcEncodeInternalBuffers(c.width, c.height, 1u, 1u);
        CheckU32("enc.scratch", b.scratch, c.scratch);
        CheckU32("enc.scratch1", b.scratch1, c.scratch1);
        CheckU32("enc.scratch2", b.scratch2, c.scratch2);
        CheckU32("enc.persist", b.persist, c.persist);

        CheckU32("enc.out_size", ComputeEncodeOutputFrameSize(c.codec, c.width, c.height),
                 c.out_size);

        /* The piecewise helpers must agree with the combined entry point. */
        CheckU32("enc.scratch.direct",
                 ComputeEncScratch(c.width, c.height, c.codec, 1u), c.scratch);
        CheckU32("enc.scratch1.direct",
                 (c.codec == kEncCodecH264)
                     ? ComputeH264eScratch1(c.width, c.height, 1u)
                     : ComputeH265eScratch1(c.width, c.height, 1u),
                 c.scratch1);
        CheckU32("enc.scratch2.direct", ComputeEncScratch2(c.width, c.height, 1u),
                 c.scratch2);

        /* SCRATCH / SCRATCH_2 are whole multiples of the DMA alignment.  SCRATCH_1 is
         * deliberately NOT asserted as 256-aligned: :1777-1790 sums the terms and the
         * kernel never aligns the total (ir_buffer_size alone is a multiple of 24, e.g.
         * 1080p ends at 19661952 = 76804.5 * 256).  The 256 in the buffer requirements
         * is the *address* alignment, not a size constraint. */
        CheckTrue("enc.scratch%256", (b.scratch % 256u) == 0u);
        CheckTrue("enc.scratch2%4096", (b.scratch2 % 4096u) == 0u);
        CheckTrue("enc.scratch1.nonzero", b.scratch1 > 0u);
        CheckTrue("enc.out%4096", (c.out_size % 4096u) == 0u);
    }

    /* ---- work_mode 2 (VBR/MBR/CQ) inflates SCRATCH roughly 3x -----------------
     * msm_vidc_clocks.c:1395-1401 decides work_mode: CBR/CBR_VFR/RC_OFF => 1,
     * VBR/MBR/CQ => 2.  This is the easiest place in the whole encoder buffer set
     * to get wrong, so both modes are pinned for both codecs. */
    CheckU32("enc.h264.wm2.128", ComputeEncScratch(128u, 128u, kEncCodecH264, 2u),
             528896u);
    CheckU32("enc.h264.wm2.1080p", ComputeEncScratch(1920u, 1080u, kEncCodecH264, 2u),
             17636864u);
    CheckU32("enc.hevc.wm2.128", ComputeEncScratch(128u, 128u, kEncCodecHevc, 2u),
             651776u);
    CheckU32("enc.hevc.wm2.1080p", ComputeEncScratch(1920u, 1080u, kEncCodecHevc, 2u),
             21648896u);
    /* work_mode changes SCRATCH only: SCRATCH_1/SCRATCH_2 must not move. */
    CheckU32("enc.h264.wm2.scratch1", ComputeH264eScratch1(1920u, 1080u, 1u), 19661952u);
    CheckTrue("enc.wm2.scratch>wm1",
              ComputeEncScratch(1920u, 1080u, kEncCodecH264, 2u) >
                  ComputeEncScratch(1920u, 1080u, kEncCodecH264, 1u));
    /* Only 1 and 2 exist (HFI_WORKMODE_1/2); anything else is rejected with 0. */
    CheckU32("enc.wm0", ComputeEncScratch(1920u, 1080u, kEncCodecH264, 0u), 0u);
    CheckU32("enc.wm3", ComputeEncScratch(1920u, 1080u, kEncCodecH264, 3u), 0u);

    /* ---- num_ref=2 (one B frame) only moves SCRATCH_1 / SCRATCH_2 ------------
     *   scratch1 = ... ALIGN(col_mv,256) * (num_ref+1) ...
     *   scratch2 = dpb8bit * (num_ref+1) + 4096
     * NOTE the spec document lists SCRATCH_2 for num_ref=2 as 104448 / 9480192;
     * the verbatim kernel formula yields 102400 / 9478144 (= dpb*3+4096 with dpb
     * 32768 / 3158016).  The 2048 delta is a transcription slip in the spec, so
     * these assertions follow the source. */
    CheckU32("enc.h264.nref2.s1.128", ComputeH264eScratch1(128u, 128u, 2u), 945600u);
    CheckU32("enc.h264.nref2.s1.1080p", ComputeH264eScratch1(1920u, 1080u, 2u),
             20055168u);
    CheckU32("enc.h264.nref2.s2.128", ComputeEncScratch2(128u, 128u, 2u), 102400u);
    CheckU32("enc.h264.nref2.s2.1080p", ComputeEncScratch2(1920u, 1080u, 2u), 9478144u);
    CheckU32("enc.dpb.128", ComputeEncDpb8Bit(128u, 128u), 32768u);
    CheckU32("enc.dpb.1080p", ComputeEncDpb8Bit(1920u, 1080u), 3158016u);
    CheckTrue("enc.nref2.grows",
              ComputeH264eScratch1(1920u, 1080u, 2u) >
                  ComputeH264eScratch1(1920u, 1080u, 1u));

    /* ---- the three special rc branches of the output-frame cap --------------
     * CQ jumps out before the >>2 / HEVC x1.25 (so it keeps w*h*3), OFF doubles,
     * LOSSLESS = w*h*9/4.  CBR/VBR/MBR share one value, hence only these pinned. */
    CheckU32("enc.out.off.128",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 128u, 128u, kHostRcOff),
             98304u);
    CheckU32("enc.out.lossless.128",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 128u, 128u, kHostRcLossless),
             36864u);
    CheckU32("enc.out.cq.1080p",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 1920u, 1080u, kHostRcCq),
             6266880u);
    CheckU32("enc.out.cq.hevc.1080p",
             ComputeEncodeOutputFrameSize(kEncCodecHevc, 1920u, 1080u, kHostRcCq),
             6266880u);   /* CQ skips the HEVC 1.25x too */
    CheckU32("enc.out.off.1080p",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 1920u, 1080u, kHostRcOff),
             3133440u);
    CheckU32("enc.out.lossless.1080p",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 1920u, 1080u, kHostRcLossless),
             4702208u);
    /* HEVC's 1.25x applies only on ordinary rc: 1568768 + 25% = 1960960 -> 1961984. */
    CheckTrue("enc.out.hevc>h264",
              ComputeEncodeOutputFrameSize(kEncCodecHevc, 1920u, 1080u) >
                  ComputeEncodeOutputFrameSize(kEncCodecH264, 1920u, 1080u));

    /* ---- degenerate input ------------------------------------------------- */
    const EncodeInternalBuffers zero =
        ComputeH264EncodeInternalBuffers(0u, 1080u, 1u, 1u);
    CheckU32("enc.zero.scratch", zero.scratch, 0u);
    CheckU32("enc.zero.scratch1", zero.scratch1, 0u);
    CheckU32("enc.zero.persist", zero.persist, 0u);
    CheckU32("enc.zero.out", ComputeEncodeOutputFrameSize(kEncCodecH264, 0u, 0u), 0u);
    CheckU32("enc.zero.dpb", ComputeEncDpb8Bit(1920u, 0u), 0u);
    CheckU32("enc.zero.nv512", ComputeLinearNv12Geometry512(0u, 1080u).total_bytes, 0u);

    /* ---- monotonicity, plus the two places where the kernel is NOT monotone ---
     * SCRATCH / SCRATCH_2 / the 512 geometry only depend on the frame area, so they
     * never shrink.  Two terms genuinely do:
     *   - out_size at 480p -> 720p: <= NUM_MBS_480P keeps w*h*3 (640x480 = 921600)
     *     while 720p takes the >>2 branch (1280x736*3/4 -> 708608);
     *   - SCRATCH_1 at 1080p -> 4K: se_stats_bufsize switches from
     *     (1024*frame_num_lcu+512)*2 (1080p: 8160 LCUs -> 16.7 MB) to
     *     (40*4*frame_num_lcu+512)*2 (4K: 32640 LCUs -> 10.4 MB), so the 4K value ends
     *     up slightly SMALLER even though everything else grew.
     * Both are pinned below so a "fix" that smooths them out is caught. */
    const UINT32 widths[] = {128u, 640u, 1280u, 1920u, 3840u};
    const UINT32 heights[] = {128u, 480u, 720u, 1080u, 2160u};
    for (UINT32 i = 1; i < 5u; ++i) {
        const EncodeInternalBuffers prev =
            ComputeH264EncodeInternalBuffers(widths[i - 1u], heights[i - 1u], 1u, 1u);
        const EncodeInternalBuffers cur =
            ComputeH264EncodeInternalBuffers(widths[i], heights[i], 1u, 1u);
        CheckTrue("enc.mono.scratch", cur.scratch >= prev.scratch);
        CheckTrue("enc.mono.scratch2", cur.scratch2 >= prev.scratch2);
        CheckTrue("enc.mono.nv512",
                  ComputeLinearNv12Geometry512(widths[i], heights[i]).total_bytes >=
                      ComputeLinearNv12Geometry512(widths[i - 1u], heights[i - 1u])
                          .total_bytes);
    }
    CheckU32("enc.s1.640x480", ComputeH264eScratch1(640u, 480u, 1u), 3624032u);
    CheckU32("enc.s1.1080p", ComputeH264eScratch1(1920u, 1080u, 1u), 19661952u);
    CheckU32("enc.s1.4k", ComputeH264eScratch1(3840u, 2160u, 1u), 19066784u);
    CheckTrue("enc.s1.nonmono.4k",
              ComputeH264eScratch1(3840u, 2160u, 1u) <
                  ComputeH264eScratch1(1920u, 1080u, 1u));
    CheckU32("enc.out.640x480",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 640u, 480u), 921600u);
    CheckU32("enc.out.720p",
             ComputeEncodeOutputFrameSize(kEncCodecH264, 1280u, 720u), 708608u);
    CheckTrue("enc.out.nonmono.720p",
              ComputeEncodeOutputFrameSize(kEncCodecH264, 1280u, 720u) <
                  ComputeEncodeOutputFrameSize(kEncCodecH264, 640u, 480u));

    /* PERSIST is resolution-independent (:1930-1933 returns the constant). */
    CheckTrue("enc.persist.const",
              ComputeHevcEncodeInternalBuffers(3840u, 2160u, 1u, 1u).persist == 102400u);
    CheckU32("enc.persist.k", kEncPersistSize, 102400u);
    CheckU32("enc.min.input", kMinInputBuffers, 4u);
    CheckU32("enc.min.output", kMinEncOutputBuffers, 4u);
    CheckU32("enc.num_mbs_480p", kNumMbs480P, 1200u);
    CheckU32("enc.num_mbs_4k", kNumMbs4k, 36864u);
}

}  /* namespace */

int main()
{
    TestNv12_128Contract();
    TestKnownValues();
    TestAlignmentInvariants();
    TestMonotonicity();
    TestInterlaceWindow();
    TestHevcTenBitInput();
    TestDegenerate();
    TestEncodeContract();

    if (g_failures != 0) {
        std::printf("FAILED: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("OK: %d checks passed\n", g_checks);
    return 0;
}
