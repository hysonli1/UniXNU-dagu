/* test_iris2_buffer_calc.cpp —— Iris2BufferCalc.h 的数值回归测试（host 侧）
 *
 * 期望值来源：把小米 kona 内核源码中对应函数逐字抽出编译后运行所得
 * （include/uapi/media/msm_media_info.h 的 VENUS_* 与
 *   techpack/video/msm/vidc/msm_vidc_buffer_calculations.c 的 IRIS2 计算函数，
 *   num_vpp_pipes = 4、COLOR_FMT_NV12 / COLOR_FMT_NV12_UBWC、DPB count = 8）。
 * 因此本文件里的常量是“内核算出来的数”，不是手推的数。
 *
 * 覆盖：
 *   1) 128x128 / 640x480 / 1920x1080 / 3840x2160 的逐值比对（线性 NV12 + UBWC + 内部缓冲 + 输入）；
 *   2) 对齐不变量（%512 / %256 / %4096、total >= y+uv）在非 2 的幂尺寸上同样成立；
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
    /* 128x128 */
    {128u, 128u, 512u, 512u, 512u, 256u,
     262144u, 131072u, 393216u, 40960u,
     5652480u, 411904u, 147456u,
     5652480u, 787456u, 119040u},
    /* 640x480 */
    {640u, 480u, 1024u, 512u, 1024u, 256u,
     524288u, 262144u, 786432u, 507904u,
     5652480u, 2276096u, 147456u,
     5652480u, 3896064u, 119040u},
    /* 1920x1080 */
    {1920u, 1080u, 2048u, 1536u, 2048u, 768u,
     3145728u, 1572864u, 4718592u, 3219456u,
     12533760u, 9041664u, 147456u,
     12533760u, 20093952u, 119040u},
    /* 3840x2160 */
    {3840u, 2160u, 4096u, 2560u, 4096u, 1280u,
     10485760u, 5242880u, 15728640u, 12591104u,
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
            CheckTrue("y_stride%512", (g.y_stride % 512u) == 0u);
            CheckTrue("y_scanlines%512", (g.y_scanlines % 512u) == 0u);
            CheckTrue("uv_stride==y_stride", g.uv_stride == g.y_stride);
            CheckTrue("uv_scanlines%256", (g.uv_scanlines % 256u) == 0u);
            CheckTrue("total%4096", (g.total_bytes % 4096u) == 0u);
            CheckTrue("total>=planes", g.total_bytes >= (g.y_bytes + g.uv_bytes));

            const UINT32 ubwc = ComputeNv12UbwcSize(w, h);
            CheckTrue("ubwc%4096", (ubwc % 4096u) == 0u);
            /* 不断言 ubwc >= 线性 plane 字节数：UBWC 的 stride 只对齐 128，
             * 而线性 NV12 stride 对齐 512 且带 padding，小分辨率下线性反而更大。 */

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
             4718592u);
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

    /* 1x1：线性 NV12 的下限由 512 对齐支配，等于 128x128 的 393216 */
    CheckU32("1x1 lin", ComputeLinearNv12Geometry(1u, 1u).total_bytes, 393216u);
    CheckU32("1x1 ubwc", ComputeNv12UbwcSize(1u, 1u), 32768u);
}

}  /* namespace */

int main()
{
    TestKnownValues();
    TestAlignmentInvariants();
    TestMonotonicity();
    TestInterlaceWindow();
    TestHevcTenBitInput();
    TestDegenerate();

    if (g_failures != 0) {
        std::printf("FAILED: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("OK: %d checks passed\n", g_checks);
    return 0;
}
