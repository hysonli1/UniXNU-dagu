/* test_d5500_annexb.cpp —— AppleD5500 ABI 契约 + Annex-B 转换器 host 测试
 *
 * 覆盖：
 *   1. AppleD5500Abi.h 全部结构体 sizeof / offsetof（编译期断言之外再来一遍运行期，
 *      并核对 kDispatchTable 与内存布局一致）；
 *   2. avcC / hvcC 解析：合法、多 SPS/PPS、截断、非法 version / lengthSize；
 *   3. AVCC/HVCC → Annex-B：1/2/4 字节长度前缀、IDR 自动前置、非 IDR 不重复前置、
 *      已含起始码直通、缓冲区刚好够 / 差 1 字节、损坏长度越界拒绝。
 *
 * 不依赖任何测试框架：0 warning、0 FAIL 时退出码 0。
 */
#include <stdio.h>
#include <string.h>

#include "AppleD5500Abi.h"
#include "AnnexBConverter.h"

/* ------------------------------- 迷你测试框架 ------------------------------ */

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
        }                                                                      \
    } while (0)

#define CHECK_EQ_U(a, b) CHECK(static_cast<unsigned long long>(a) ==            \
                               static_cast<unsigned long long>(b))

/* ------------------------------- 构造工具 -------------------------------- */

struct Buf {
    uint8_t *d;
    size_t   cap;
    size_t   n;
    bool     ovf;
};

static void BufInit(Buf *b, uint8_t *d, size_t cap)
{
    b->d = d;
    b->cap = cap;
    b->n = 0;
    b->ovf = false;
}

static void Put8(Buf *b, uint8_t v)
{
    if (b->n + 1 > b->cap) { b->ovf = true; return; }
    b->d[b->n++] = v;
}

static void Put16(Buf *b, uint16_t v)
{
    Put8(b, static_cast<uint8_t>((v >> 8) & 0xFF));
    Put8(b, static_cast<uint8_t>(v & 0xFF));
}

static void PutBytes(Buf *b, const uint8_t *p, size_t n)
{
    if (b->n + n > b->cap) { b->ovf = true; return; }
    memcpy(b->d + b->n, p, n);
    b->n += n;
}

static bool BytesEqual(const uint8_t *a, const uint8_t *b, size_t n)
{
    return memcmp(a, b, n) == 0;
}

/* 简单 NAL 载荷：首字节是 header，其余是填充。 */
static const uint8_t kSpsH264[] = { 0x67, 0x42, 0x00, 0x1F };            /* SPS=7 */
static const uint8_t kPpsH264[] = { 0x68, 0xCE, 0x3C, 0x80 };            /* PPS=8 */
static const uint8_t kIdrH264[] = { 0x65, 0x88, 0x84, 0x00, 0x33 };      /* IDR=5 */
static const uint8_t kNonIdrH264[] = { 0x41, 0x9A, 0x02, 0x0A };         /* non-IDR=1 */
static const uint8_t kSeiH264[] = { 0x06, 0x05, 0x01 };                  /* SEI=6 */

static const uint8_t kVpsHevc[] = { 0x40, 0x01, 0x0C };      /* VPS=32 → 0x40 */
static const uint8_t kSpsHevc[] = { 0x42, 0x01, 0x01, 0x60 };/* SPS=33 → 0x42 */
static const uint8_t kPpsHevc[] = { 0x44, 0x01, 0xC0 };      /* PPS=34 → 0x44 */
static const uint8_t kIdrHevc[] = { 0x26, 0x01, 0xAF };      /* IDR_W_RADL=19 → 0x26 */
static const uint8_t kTrailHevc[] = { 0x02, 0x01, 0xD0 };    /* TRAIL_R=1 → 0x02 */
static const uint8_t kSeiHevc[] = { 0x4E, 0x01, 0x05 };      /* SEI=39 → 0x4E */

/* 造一条 avcC 记录。lsm1 = lengthSizeMinusOne。 */
static size_t BuildAvcC(uint8_t *buf, size_t cap, uint8_t lsm1,
                        const uint8_t *const *sps, const size_t *spsLen, size_t spsCount,
                        const uint8_t *const *pps, const size_t *ppsLen, size_t ppsCount)
{
    Buf b;
    BufInit(&b, buf, cap);
    Put8(&b, 1);                                  /* configurationVersion */
    Put8(&b, 0x64);                               /* profile */
    Put8(&b, 0x00);                               /* compat */
    Put8(&b, 0x1F);                               /* level */
    Put8(&b, static_cast<uint8_t>(0xFC | lsm1));  /* 6 位保留 1 + lsm1 */
    Put8(&b, static_cast<uint8_t>(0xE0 | spsCount));
    for (size_t i = 0; i < spsCount; ++i) {
        Put16(&b, static_cast<uint16_t>(spsLen[i]));
        PutBytes(&b, sps[i], spsLen[i]);
    }
    Put8(&b, static_cast<uint8_t>(ppsCount));
    for (size_t i = 0; i < ppsCount; ++i) {
        Put16(&b, static_cast<uint16_t>(ppsLen[i]));
        PutBytes(&b, pps[i], ppsLen[i]);
    }
    return b.ovf ? 0 : b.n;
}

/* 造一条 hvcC 记录：VPS / SPS / PPS / SEI 四个 array。 */
static size_t BuildHvcC(uint8_t *buf, size_t cap, uint8_t lsm1, bool withSei)
{
    Buf b;
    BufInit(&b, buf, cap);
    Put8(&b, 1);                 /* configurationVersion */
    Put8(&b, 0x01);              /* profile_space=0 tier=0 profile_idc=1 */
    Put8(&b, 0x60); Put8(&b, 0x00); Put8(&b, 0x00); Put8(&b, 0x00); /* compat flags */
    Put8(&b, 0x90); Put8(&b, 0x00); Put8(&b, 0x00); Put8(&b, 0x00);
    Put8(&b, 0x00); Put8(&b, 0x00);                                 /* constraint[0..5] */
    Put8(&b, 0x5D);              /* general_level_idc (93) */
    Put8(&b, 0xF0); Put8(&b, 0x00);  /* min_spatial_segmentation_idc */
    Put8(&b, 0xFC);              /* parallelismType */
    Put8(&b, 0xFD);              /* chromaFormat = 1 */
    Put8(&b, 0xF8);              /* bitDepthLumaMinus8 = 0 */
    Put8(&b, 0xF8);              /* bitDepthChromaMinus8 = 0 */
    Put8(&b, 0x00); Put8(&b, 0x00);  /* avgFrameRate */
    /* bit7..2 = constantFrameRate/numTemporalLayers/temporalIdNested，bit1..0 = lsm1。
     * 注意不能写成 0x0F：那样低两位永远是 11，lsm1 参数会被吃掉（本测试早期就踩过）。 */
    Put8(&b, static_cast<uint8_t>(0xFC | lsm1));
    Put8(&b, withSei ? 4 : 3);   /* numOfArrays */

    Put8(&b, 0x80 | 32); Put16(&b, 1); Put16(&b, 3); PutBytes(&b, kVpsHevc, 3);
    Put8(&b, 0x80 | 33); Put16(&b, 1); Put16(&b, 4); PutBytes(&b, kSpsHevc, 4);
    Put8(&b, 0x80 | 34); Put16(&b, 1); Put16(&b, 3); PutBytes(&b, kPpsHevc, 3);
    if (withSei) {
        Put8(&b, 0x80 | 39); Put16(&b, 1); Put16(&b, 3); PutBytes(&b, kSeiHevc, 3);
    }
    return b.ovf ? 0 : b.n;
}

/* 用给定长度前缀宽度拼一帧 NAL 序列。 */
static size_t BuildFrame(uint8_t *buf, size_t cap, uint8_t lenSize,
                         const uint8_t *const *nals, const size_t *lens, size_t count)
{
    Buf b;
    BufInit(&b, buf, cap);
    for (size_t i = 0; i < count; ++i) {
        if (lenSize == 1) {
            Put8(&b, static_cast<uint8_t>(lens[i]));
        } else if (lenSize == 2) {
            Put16(&b, static_cast<uint16_t>(lens[i]));
        } else if (lenSize == 4) {
            Put8(&b, 0); Put8(&b, 0);
            Put16(&b, static_cast<uint16_t>(lens[i]));
        } else {
            return 0;
        }
        PutBytes(&b, nals[i], lens[i]);
    }
    return b.ovf ? 0 : b.n;
}

/* ------------------------------ 1. ABI 契约 ------------------------------ */

static void TestAbi()
{
    using namespace d5500;

    CHECK_EQ_U(sizeof(CreateDecodeDeviceIn), 0x110);
    CHECK_EQ_U(sizeof(CreateDecodeDeviceOut), 0x048);
    CHECK_EQ_U(sizeof(DestroyDecodeDeviceIn), 0x004);
    CHECK_EQ_U(sizeof(DestroyDecodeDeviceOut), 0x084);
    CHECK_EQ_U(sizeof(DecodeFrameIn), 0x858);
    CHECK_EQ_U(sizeof(DecodeFrameOut), 0x410);
    CHECK_EQ_U(sizeof(MapPixelBufferIn), 0x008);
    CHECK_EQ_U(sizeof(MapPixelBufferOut), 0x004);
    CHECK_EQ_U(sizeof(UnmapPixelBufferIn), 0x004);
    CHECK_EQ_U(sizeof(UnmapPixelBufferOut), 0x004);
    CHECK_EQ_U(sizeof(SetCryptSessionIn), 0x018);
    CHECK_EQ_U(sizeof(SetCryptSessionOut), 0x004);
    CHECK_EQ_U(sizeof(Reserved6In), 0x004);
    CHECK_EQ_U(sizeof(Reserved6Out), 0x004);
    CHECK_EQ_U(sizeof(SetCallbackIn), 0x010);
    CHECK_EQ_U(sizeof(SetCallbackOut), 0x004);

    /* 派发表（来自 kext __DATA_CONST+0xfe0 的 8 条实测）与结构体必须一致。 */
    CHECK(AbiTableMatchesStructs());
    for (uint32_t i = 0; i < 8; ++i) {
        CHECK_EQ_U(kDispatchTable[i].selector, i);
        CHECK_EQ_U(kDispatchTable[i].scalarInputCount, 0);
        CHECK_EQ_U(kDispatchTable[i].scalarOutputCount, 0);
    }
    CHECK_EQ_U(kDispatchTable[0].structInputSize, 0x110);
    CHECK_EQ_U(kDispatchTable[0].structOutputSize, 0x48);
    CHECK_EQ_U(kDispatchTable[1].structInputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[1].structOutputSize, 0x84);
    CHECK_EQ_U(kDispatchTable[2].structInputSize, 0x858);
    CHECK_EQ_U(kDispatchTable[2].structOutputSize, 0x410);
    CHECK_EQ_U(kDispatchTable[3].structInputSize, 0x008);
    CHECK_EQ_U(kDispatchTable[3].structOutputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[4].structInputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[4].structOutputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[5].structInputSize, 0x018);
    CHECK_EQ_U(kDispatchTable[5].structOutputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[6].structInputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[6].structOutputSize, 0x004);
    CHECK_EQ_U(kDispatchTable[7].structInputSize, 0x010);
    CHECK_EQ_U(kDispatchTable[7].structOutputSize, 0x004);

    /* selector 编号 */
    CHECK_EQ_U(kSelCreateDecodeDevice, 0);
    CHECK_EQ_U(kSelDestroyDecodeDevice, 1);
    CHECK_EQ_U(kSelDecodeFrame, 2);
    CHECK_EQ_U(kSelMapPixelBuffer, 3);
    CHECK_EQ_U(kSelUnmapPixelBuffer, 4);
    CHECK_EQ_U(kSelSetCryptSession, 5);
    CHECK_EQ_U(kSelReserved6, 6);
    CHECK_EQ_U(kSelSetCallback, 7);

    /* 关键字段偏移 */
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, width), 0x000);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, heightAligned16), 0x004);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, surfaceRequiredSize), 0x008);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, ioSurfaceId), 0x00C);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, codecType), 0x010);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, cryptEnabled), 0x01C);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, blob_0A8), 0x0A8);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, field_108), 0x108);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceOut, sessionId), 0x008);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceOut, block_010), 0x010);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceOut, field_040), 0x040);
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, bufferCount), 0x002);
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, bufferIds), 0x004);

    CHECK_EQ_U(offsetof(DecodeFrameIn, bitstreamSize), 0x000);
    CHECK_EQ_U(offsetof(DecodeFrameIn, frameIndex), 0x004);
    CHECK_EQ_U(offsetof(DecodeFrameIn, pixelBufferId), 0x008);
    CHECK_EQ_U(offsetof(DecodeFrameIn, pixelBufferId2), 0x00C);
    CHECK_EQ_U(offsetof(DecodeFrameIn, ringOffset), 0x010);
    CHECK_EQ_U(offsetof(DecodeFrameIn, ringSize), 0x014);
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable0), 0x040);
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable1), 0x440);
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxCount), 0x840);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_844), 0x844);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_848), 0x848);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_850), 0x850);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_854), 0x854);

    /* 两张 256 项辅助表必须刚好铺满 +0x040..+0x840，且不压到 auxCount。 */
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable0) + 0x400, offsetof(DecodeFrameIn, auxTable1));
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable1) + 0x400, offsetof(DecodeFrameIn, auxCount));

    CHECK_EQ_U(offsetof(DecodeFrameOut, pixelBufferCount), 0x006);
    CHECK_EQ_U(offsetof(DecodeFrameOut, error), 0x088);
    CHECK_EQ_U(offsetof(DecodeFrameOut, decryptError), 0x08C);
    CHECK_EQ_U(offsetof(DecodeFrameOut, displayBufferId), 0x094);
    CHECK_EQ_U(offsetof(DecodeFrameOut, ringOffset), 0x09C);
    CHECK_EQ_U(offsetof(DecodeFrameOut, ringBytes), 0x0A0);
    CHECK_EQ_U(offsetof(DecodeFrameOut, pictureDescriptor), 0x0A8);
    /* 图片描述块 0x360 字节不能越过 0x410。 */
    CHECK_EQ_U(offsetof(DecodeFrameOut, pictureDescriptor) + 0x360, 0x408);

    CHECK_EQ_U(offsetof(SetCryptSessionIn, field_000), 0x000);
    CHECK_EQ_U(offsetof(SetCryptSessionIn, field_008), 0x008);
    /* +0x0C 的 8 字节在用户态是未对齐写入（stur d0），故拆成 2×u32。 */
    CHECK_EQ_U(offsetof(SetCryptSessionIn, field_00C_lo32), 0x00C);
    CHECK_EQ_U(offsetof(SetCryptSessionIn, field_00C_hi32), 0x010);
    CHECK_EQ_U(offsetof(SetCryptSessionIn, reserved_014), 0x014);
    CHECK_EQ_U(offsetof(SetCallbackIn, callback), 0x000);
    CHECK_EQ_U(offsetof(SetCallbackIn, refCon), 0x008);

    CHECK_EQ_U(kDecodeRecordSize, 0x410);
    CHECK_EQ_U(kOutOfOrderSlots, 4);

    /* codec 判定：(t & ~1u) == 2 → HEVC */
    CHECK(!CodecIsHevc(kCodecH264));
    CHECK(!CodecIsHevc(kCodecH264Alt));
    CHECK(CodecIsHevc(kCodecHEVC));
    CHECK(CodecIsHevc(kCodecHEVCAlt));

    /* 服务名/属性字符串就是 21H461 里那两个字面量 */
    CHECK(strcmp(kServiceName, "AppleD5500") == 0);
    CHECK(strcmp(kPropertyHevcSupported, "HEVCSupported") == 0);
    CHECK(strcmp(kDefaultsDomain, "com.apple.AppleD5500Framework") == 0);
}

/* --------------------------- 2. avcC 解析 -------------------------------- */

static void TestParseAvcC()
{
    using namespace annexb;

    uint8_t rec[256];
    ParamSets ps;
    AvcCInfo info;

    /* --- 合法：1 SPS + 1 PPS，4 字节长度前缀 --- */
    {
        const uint8_t *sps[1] = { kSpsH264 };
        const uint8_t *pps[1] = { kPpsH264 };
        const size_t spsLen[1] = { sizeof(kSpsH264) };
        const size_t ppsLen[1] = { sizeof(kPpsH264) };
        const size_t n = BuildAvcC(rec, sizeof(rec), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK(n > 0);
        CHECK_EQ_U(ParseAvcC(rec, n, &ps, &info), kOk);
        CHECK(!ps.isHevc);
        CHECK_EQ_U(ps.nalLengthSize, 4);
        CHECK_EQ_U(ps.spsCount, 1);
        CHECK_EQ_U(ps.ppsCount, 1);
        CHECK_EQ_U(ps.vpsCount, 0);
        CHECK_EQ_U(ps.sps[0].size, sizeof(kSpsH264));
        CHECK(BytesEqual(ps.sps[0].data, kSpsH264, sizeof(kSpsH264)));
        CHECK(BytesEqual(ps.pps[0].data, kPpsH264, sizeof(kPpsH264)));
        CHECK_EQ_U(info.configurationVersion, 1);
        CHECK_EQ_U(info.profileIndication, 0x64);
        CHECK_EQ_U(info.numOfSps, 1);
        CHECK_EQ_U(info.numOfPps, 1);
    }

    /* --- 多 SPS / 多 PPS --- */
    {
        const uint8_t *sps[2] = { kSpsH264, kSpsH264 };
        const uint8_t *pps[2] = { kPpsH264, kPpsH264 };
        const size_t spsLen[2] = { sizeof(kSpsH264), 2 };
        const size_t ppsLen[2] = { sizeof(kPpsH264), 3 };
        const size_t n = BuildAvcC(rec, sizeof(rec), 1, sps, spsLen, 2, pps, ppsLen, 2);
        CHECK_EQ_U(ParseAvcC(rec, n, &ps, &info), kOk);
        CHECK_EQ_U(ps.spsCount, 2);
        CHECK_EQ_U(ps.ppsCount, 2);
        CHECK_EQ_U(ps.nalLengthSize, 2);
        CHECK_EQ_U(ps.sps[1].size, 2);
        CHECK_EQ_U(ps.pps[1].size, 3);
    }

    /* --- lengthSizeMinusOne: 0→1, 1→2, 3→4；2→3 字节被拒绝 --- */
    {
        const uint8_t *sps[1] = { kSpsH264 };
        const uint8_t *pps[1] = { kPpsH264 };
        const size_t spsLen[1] = { sizeof(kSpsH264) };
        const size_t ppsLen[1] = { sizeof(kPpsH264) };
        const uint8_t lsm1[4] = { 0, 1, 2, 3 };
        const uint8_t expect[4] = { 1, 2, 0, 4 };
        for (size_t i = 0; i < 4; ++i) {
            const size_t n = BuildAvcC(rec, sizeof(rec), lsm1[i], sps, spsLen, 1, pps, ppsLen, 1);
            const Status st = ParseAvcC(rec, n, &ps, &info);
            if (lsm1[i] == 2) {
                CHECK_EQ_U(st, kErrBadNalLengthSize);
            } else {
                CHECK_EQ_U(st, kOk);
                CHECK_EQ_U(ps.nalLengthSize, expect[i]);
            }
        }
    }

    /* --- 非法 version --- */
    {
        const uint8_t *sps[1] = { kSpsH264 };
        const uint8_t *pps[1] = { kPpsH264 };
        const size_t spsLen[1] = { sizeof(kSpsH264) };
        const size_t ppsLen[1] = { sizeof(kPpsH264) };
        const size_t n = BuildAvcC(rec, sizeof(rec), 3, sps, spsLen, 1, pps, ppsLen, 1);
        rec[0] = 2;
        CHECK_EQ_U(ParseAvcC(rec, n, &ps, &info), kErrBadConfigVersion);
        rec[0] = 0;
        CHECK_EQ_U(ParseAvcC(rec, n, &ps, &info), kErrBadConfigVersion);
    }

    /* --- 记录过短 --- */
    {
        memset(rec, 0, sizeof(rec));
        rec[0] = 1;
        CHECK_EQ_U(ParseAvcC(rec, 0, &ps, &info), kErrBadRecordSize);
        CHECK_EQ_U(ParseAvcC(rec, 6, &ps, &info), kErrBadRecordSize);
    }

    /* --- 空指针 --- */
    CHECK_EQ_U(ParseAvcC(0, 32, &ps, &info), kErrNull);
    CHECK_EQ_U(ParseAvcC(rec, 32, 0, &info), kErrNull);
    CHECK_EQ_U(ParseAvcC(rec, 32, &ps, 0), kErrNull);

    /* --- SPS 长度超出记录（截断）--- */
    {
        const uint8_t *sps[1] = { kSpsH264 };
        const uint8_t *pps[1] = { kPpsH264 };
        const size_t spsLen[1] = { sizeof(kSpsH264) };
        const size_t ppsLen[1] = { sizeof(kPpsH264) };
        const size_t n = BuildAvcC(rec, sizeof(rec), 3, sps, spsLen, 1, pps, ppsLen, 1);
        /* 把第一条 SPS 的长度改成 0x00FF，远超记录剩余 */
        rec[6] = 0x00;
        rec[7] = 0xFF;
        CHECK_EQ_U(ParseAvcC(rec, n, &ps, &info), kErrTruncated);
        /* 整个记录被截掉尾部 → PPS 长度越界 */
        const size_t n2 = BuildAvcC(rec, sizeof(rec), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(rec, n2 - 2, &ps, &info), kErrTruncated);
    }

    /* --- 0 长度参数集 --- */
    {
        const uint8_t *sps[1] = { kSpsH264 };
        const uint8_t *pps[1] = { kPpsH264 };
        const size_t spsLen[1] = { sizeof(kSpsH264) };
        const size_t ppsLen[1] = { sizeof(kPpsH264) };
        const size_t n = BuildAvcC(rec, sizeof(rec), 3, sps, spsLen, 1, pps, ppsLen, 1);
        rec[6] = 0x00;
        rec[7] = 0x00;
        CHECK_EQ_U(ParseAvcC(rec, n, &ps, &info), kErrBadParamSetLength);
    }
}

/* --------------------------- 3. hvcC 解析 -------------------------------- */

static void TestParseHvcC()
{
    using namespace annexb;

    uint8_t rec[256];
    ParamSets ps;
    HvcCInfo info;

    /* --- 合法：VPS/SPS/PPS + SEI array（SEI 应被跳过而不是当成参数集）--- */
    {
        const size_t n = BuildHvcC(rec, sizeof(rec), 3, true);
        CHECK(n > 0);
        CHECK_EQ_U(ParseHvcC(rec, n, &ps, &info), kOk);
        CHECK(ps.isHevc);
        CHECK_EQ_U(ps.nalLengthSize, 4);
        CHECK_EQ_U(ps.vpsCount, 1);
        CHECK_EQ_U(ps.spsCount, 1);
        CHECK_EQ_U(ps.ppsCount, 1);
        CHECK(BytesEqual(ps.vps[0].data, kVpsHevc, sizeof(kVpsHevc)));
        CHECK(BytesEqual(ps.sps[0].data, kSpsHevc, sizeof(kSpsHevc)));
        CHECK(BytesEqual(ps.pps[0].data, kPpsHevc, sizeof(kPpsHevc)));
        CHECK_EQ_U(info.numOfArrays, 4);
        CHECK_EQ_U(info.vpsCount, 1);
        CHECK_EQ_U(info.spsCount, 1);
        CHECK_EQ_U(info.ppsCount, 1);
        CHECK_EQ_U(info.configurationVersion, 1);
        CHECK_EQ_U(info.generalLevelIdc, 0x5D);
        CHECK_EQ_U(info.generalProfileIdc, 1);
    }

    /* --- 无 SEI array 时 numOfArrays == 3 --- */
    {
        const size_t n = BuildHvcC(rec, sizeof(rec), 3, false);
        CHECK_EQ_U(ParseHvcC(rec, n, &ps, &info), kOk);
        CHECK_EQ_U(info.numOfArrays, 3);
    }

    /* --- lengthSizeMinusOne 四种取值 --- */
    {
        const uint8_t lsm1[4] = { 0, 1, 2, 3 };
        const uint8_t expect[4] = { 1, 2, 0, 4 };
        for (size_t i = 0; i < 4; ++i) {
            const size_t n = BuildHvcC(rec, sizeof(rec), lsm1[i], false);
            const Status st = ParseHvcC(rec, n, &ps, &info);
            if (lsm1[i] == 2) {
                CHECK_EQ_U(st, kErrBadNalLengthSize);
            } else {
                CHECK_EQ_U(st, kOk);
                CHECK_EQ_U(ps.nalLengthSize, expect[i]);
            }
        }
    }

    /* --- 非法 version / 过短 / 空指针 --- */
    {
        const size_t n = BuildHvcC(rec, sizeof(rec), 3, false);
        rec[0] = 2;
        CHECK_EQ_U(ParseHvcC(rec, n, &ps, &info), kErrBadConfigVersion);
        rec[0] = 1;
        CHECK_EQ_U(ParseHvcC(rec, 22, &ps, &info), kErrBadRecordSize);
        CHECK_EQ_U(ParseHvcC(0, n, &ps, &info), kErrNull);
        CHECK_EQ_U(ParseHvcC(rec, n, 0, &info), kErrNull);
        CHECK_EQ_U(ParseHvcC(rec, n, &ps, 0), kErrNull);
    }

    /* --- numOfArrays 声称 4，但数据在第一个 array 前就结束 → 截断 --- */
    {
        const size_t n = BuildHvcC(rec, sizeof(rec), 3, false);
        CHECK_EQ_U(ParseHvcC(rec, 23, &ps, &info), kErrTruncated);
        /* 把第一个 array 的 numNalus 改成 0xFFFF → 载荷越界 */
        const size_t n2 = n;
        rec[23 + 1] = 0xFF;
        rec[23 + 2] = 0xFF;
        CHECK_EQ_U(ParseHvcC(rec, n2, &ps, &info), kErrTruncated);
    }

    /* --- 参数集长度 0 --- */
    {
        const size_t n = BuildHvcC(rec, sizeof(rec), 3, false);
        /* array[0] 头(1) + numNalus(2) 之后就是第一个 NAL 的 u16 长度 */
        rec[23 + 3] = 0x00;
        rec[23 + 4] = 0x00;
        CHECK_EQ_U(ParseHvcC(rec, n, &ps, &info), kErrBadParamSetLength);
    }
}

/* --------------------- 4. AVCC/HVCC → Annex-B 转换 ------------------------ */

static void TestConvertAvc()
{
    using namespace annexb;

    uint8_t cfg[256];
    uint8_t frame[256];
    uint8_t out[512];
    ParamSets ps;
    AvcCInfo info;
    ConvertOptions opt = DefaultConvertOptions();
    ConvertResult res;

    const uint8_t *sps[1] = { kSpsH264 };
    const uint8_t *pps[1] = { kPpsH264 };
    const size_t spsLen[1] = { sizeof(kSpsH264) };
    const size_t ppsLen[1] = { sizeof(kPpsH264) };

    /* --- 4 字节长度前缀 + 非 IDR：不应前置参数集 --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);

        const uint8_t *nals[1] = { kNonIdrH264 };
        const size_t lens[1] = { sizeof(kNonIdrH264) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);
        CHECK(fn > 0);

        const Status st = ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res);
        CHECK_EQ_U(st, kOk);
        CHECK(!res.passthrough);
        CHECK(!res.sawKeyframe);
        CHECK_EQ_U(res.prefixCount, 0);
        CHECK_EQ_U(res.nalCount, 1);
        const uint8_t expect[] = { 0, 0, 0, 1, 0x41, 0x9A, 0x02, 0x0A };
        CHECK_EQ_U(res.bytesWritten, sizeof(expect));
        CHECK(BytesEqual(out, expect, sizeof(expect)));
    }

    /* --- IDR：自动前置 SPS+PPS --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);

        const uint8_t *nals[1] = { kIdrH264 };
        const size_t lens[1] = { sizeof(kIdrH264) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);

        const Status st = ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res);
        CHECK_EQ_U(st, kOk);
        CHECK(res.sawKeyframe);
        CHECK_EQ_U(res.prefixCount, 2);
        CHECK_EQ_U(res.nalCount, 3);

        uint8_t expect[64];
        size_t e = 0;
        const uint8_t sc[4] = { 0, 0, 0, 1 };
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kSpsH264, sizeof(kSpsH264)); e += sizeof(kSpsH264);
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kPpsH264, sizeof(kPpsH264)); e += sizeof(kPpsH264);
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kIdrH264, sizeof(kIdrH264)); e += sizeof(kIdrH264);
        CHECK_EQ_U(res.bytesWritten, e);
        CHECK(BytesEqual(out, expect, e));
    }

    /* --- 关掉 autoPrependOnIdr：IDR 也不前置 --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);
        const uint8_t *nals[1] = { kIdrH264 };
        const size_t lens[1] = { sizeof(kIdrH264) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);

        ConvertOptions o2 = opt;
        o2.autoPrependOnIdr = false;
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, o2, out, sizeof(out), &res), kOk);
        CHECK_EQ_U(res.prefixCount, 0);
        CHECK_EQ_U(res.nalCount, 1);
        CHECK(res.sawKeyframe);   /* 仍然被识别出来 */
    }

    /* --- 显式 prependParamSets：非 IDR 也前置；3 字节起始码 --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);
        const uint8_t *nals[1] = { kNonIdrH264 };
        const size_t lens[1] = { sizeof(kNonIdrH264) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);

        ConvertOptions o2 = opt;
        o2.prependParamSets = true;
        o2.useFourByteStartCode = false;
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, o2, out, sizeof(out), &res), kOk);
        CHECK_EQ_U(res.prefixCount, 2);
        CHECK_EQ_U(res.nalCount, 3);
        const uint8_t expect3[] = { 0, 0, 1, 0x67, 0x42, 0x00, 0x1F };
        CHECK(BytesEqual(out, expect3, sizeof(expect3)));
    }

    /* --- 1 / 2 / 4 字节长度前缀都能正确切分 --- */
    {
        const uint8_t lsm1[3] = { 0, 1, 3 };
        const uint8_t expLen[3] = { 1, 2, 4 };
        const uint8_t *nals[2] = { kNonIdrH264, kSeiH264 };
        const size_t lens[2] = { sizeof(kNonIdrH264), sizeof(kSeiH264) };
        for (size_t i = 0; i < 3; ++i) {
            const size_t cn = BuildAvcC(cfg, sizeof(cfg), lsm1[i], sps, spsLen, 1, pps, ppsLen, 1);
            CHECK_EQ_U(ParseAvcC(cfg, cn, &ps, &info), kOk);
            CHECK_EQ_U(ps.nalLengthSize, expLen[i]);

            const size_t fn = BuildFrame(frame, sizeof(frame), expLen[i], nals, lens, 2);
            CHECK(fn > 0);
            CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res), kOk);
            CHECK_EQ_U(res.nalCount, 2);
            CHECK_EQ_U(res.bytesWritten,
                       2u * 4u + sizeof(kNonIdrH264) + sizeof(kSeiH264));
            CHECK(BytesEqual(out + 4, kNonIdrH264, sizeof(kNonIdrH264)));
            CHECK(BytesEqual(out + 8 + sizeof(kNonIdrH264), kSeiH264, sizeof(kSeiH264)));
        }
    }

    /* --- 缓冲区刚好够 / 差 1 字节 --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);
        const uint8_t *nals[1] = { kIdrH264 };
        const size_t lens[1] = { sizeof(kIdrH264) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);

        /* 先跑一次拿到精确需要量 */
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res), kOk);
        const size_t need = res.bytesWritten;
        CHECK(need > 0);

        CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, need, &res), kOk);
        CHECK_EQ_U(res.bytesWritten, need);

        /* 差 1 字节：必须报错，且不留半截输出（输出缓冲区保持哨兵值） */
        memset(out, 0xAA, sizeof(out));
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, need - 1, &res), kErrBufferTooSmall);
        bool untouched = true;
        for (size_t i = 0; i < sizeof(out); ++i) {
            if (out[i] != 0xAA) { untouched = false; break; }
        }
        CHECK(untouched);
    }

    /* --- 损坏长度：声明 0x1000 字节，实际只有 4 字节 → 拒绝 --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);

        const uint8_t evil[] = { 0x00, 0x00, 0x10, 0x00, 0x41, 0x9A, 0x02, 0x0A };
        CHECK_EQ_U(ConvertFrame(evil, sizeof(evil), ps, opt, out, sizeof(out), &res),
                   kErrTruncated);

        /* 长度前缀本身残缺（只剩 2 字节，但 lengthSize=4） */
        const uint8_t shortpfx[] = { 0x00, 0x00 };
        CHECK_EQ_U(ConvertFrame(shortpfx, sizeof(shortpfx), ps, opt, out, sizeof(out), &res),
                   kErrTruncated);

        /* 用 2 字节前缀去喂 lengthSize=4 的 ps：必须被当成超长 NAL 拒绝，
         * 而不是静默错位解析（早期单测自己踩过这个坑，留作回归）。 */
        const uint8_t *nals2[1] = { kNonIdrH264 };
        const size_t lens2[1] = { sizeof(kNonIdrH264) };
        const size_t fn2 = BuildFrame(frame, sizeof(frame), 2, nals2, lens2, 1);
        CHECK(fn2 > 0);
        CHECK_EQ_U(ConvertFrame(frame, fn2, ps, opt, out, sizeof(out), &res), kErrTruncated);
    }

    /* --- 0 长度 NAL：默认跳过；严格模式报错 --- */
    {
        const size_t n = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
        CHECK_EQ_U(ParseAvcC(cfg, n, &ps, &info), kOk);

        /* 4 字节长度 0，紧跟一个非 IDR */
        const uint8_t zeroNal[] = { 0, 0, 0, 0, 0, 0, 0, 4, 0x41, 0x9A, 0x02, 0x0A };
        CHECK_EQ_U(ConvertFrame(zeroNal, sizeof(zeroNal), ps, opt, out, sizeof(out), &res),
                   kOk);
        CHECK_EQ_U(res.nalCount, 1);

        ConvertOptions strict = opt;
        strict.skipZeroLengthNal = false;
        CHECK_EQ_U(ConvertFrame(zeroNal, sizeof(zeroNal), ps, strict, out, sizeof(out), &res),
                   kErrZeroLengthNal);
    }

    /* --- 空输入 / 空指针 --- */
    {
        CHECK_EQ_U(ConvertFrame(frame, 0, ps, opt, out, sizeof(out), &res), kErrEmptyInput);
        CHECK_EQ_U(ConvertFrame(0, 8, ps, opt, out, sizeof(out), &res), kErrNull);
        CHECK_EQ_U(ConvertFrame(frame, 8, ps, opt, 0, 8, &res), kErrNull);
        CHECK_EQ_U(ConvertFrame(frame, 8, ps, opt, out, sizeof(out), 0), kErrNull);
    }
}

static void TestConvertHevc()
{
    using namespace annexb;

    uint8_t cfg[256];
    uint8_t frame[256];
    uint8_t out[512];
    ParamSets ps;
    HvcCInfo info;
    ConvertOptions opt = DefaultConvertOptions();
    ConvertResult res;

    const size_t cn = BuildHvcC(cfg, sizeof(cfg), 3, false);
    CHECK_EQ_U(ParseHvcC(cfg, cn, &ps, &info), kOk);

    /* --- IDR_W_RADL：前置 VPS+SPS+PPS --- */
    {
        const uint8_t *nals[1] = { kIdrHevc };
        const size_t lens[1] = { sizeof(kIdrHevc) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res), kOk);
        CHECK(res.sawKeyframe);
        CHECK_EQ_U(res.prefixCount, 3);
        CHECK_EQ_U(res.nalCount, 4);

        uint8_t expect[64];
        size_t e = 0;
        const uint8_t sc[4] = { 0, 0, 0, 1 };
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kVpsHevc, sizeof(kVpsHevc)); e += sizeof(kVpsHevc);
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kSpsHevc, sizeof(kSpsHevc)); e += sizeof(kSpsHevc);
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kPpsHevc, sizeof(kPpsHevc)); e += sizeof(kPpsHevc);
        memcpy(expect + e, sc, 4); e += 4;
        memcpy(expect + e, kIdrHevc, sizeof(kIdrHevc)); e += sizeof(kIdrHevc);
        CHECK_EQ_U(res.bytesWritten, e);
        CHECK(BytesEqual(out, expect, e));
    }

    /* --- includeVps=false：只前置 SPS+PPS --- */
    {
        const uint8_t *nals[1] = { kIdrHevc };
        const size_t lens[1] = { sizeof(kIdrHevc) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);
        ConvertOptions o2 = opt;
        o2.includeVps = false;
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, o2, out, sizeof(out), &res), kOk);
        CHECK_EQ_U(res.prefixCount, 2);
    }

    /* --- 非关键帧（TRAIL_R）不前置（长度前缀宽度必须与 ps.nalLengthSize 一致） --- */
    {
        const uint8_t *nals[1] = { kTrailHevc };
        const size_t lens[1] = { sizeof(kTrailHevc) };
        const size_t fn = BuildFrame(frame, sizeof(frame), ps.nalLengthSize, nals, lens, 1);
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res), kOk);
        CHECK(!res.sawKeyframe);
        CHECK_EQ_U(res.prefixCount, 0);
        CHECK_EQ_U(res.nalCount, 1);
        const uint8_t expect[] = { 0, 0, 0, 1, 0x02, 0x01, 0xD0 };
        CHECK_EQ_U(res.bytesWritten, sizeof(expect));
        CHECK(BytesEqual(out, expect, sizeof(expect)));
    }

    /* --- CRA (21) 也算关键帧 --- */
    {
        const uint8_t cra[] = { 0x2A, 0x01, 0xAA };   /* (21<<1) = 0x2A */
        const uint8_t *nals[1] = { cra };
        const size_t lens[1] = { sizeof(cra) };
        const size_t fn = BuildFrame(frame, sizeof(frame), 4, nals, lens, 1);
        CHECK_EQ_U(ConvertFrame(frame, fn, ps, opt, out, sizeof(out), &res), kOk);
        CHECK(res.sawKeyframe);
        CHECK_EQ_U(res.prefixCount, 3);
    }
}

static void TestPassthrough()
{
    using namespace annexb;

    uint8_t cfg[256];
    uint8_t in[128];
    uint8_t out[256];
    ParamSets ps;
    AvcCInfo info;
    ConvertOptions opt = DefaultConvertOptions();
    ConvertResult res;

    const uint8_t *sps[1] = { kSpsH264 };
    const uint8_t *pps[1] = { kPpsH264 };
    const size_t spsLen[1] = { sizeof(kSpsH264) };
    const size_t ppsLen[1] = { sizeof(kPpsH264) };
    const size_t cn = BuildAvcC(cfg, sizeof(cfg), 3, sps, spsLen, 1, pps, ppsLen, 1);
    CHECK_EQ_U(ParseAvcC(cfg, cn, &ps, &info), kOk);

    /* 输入已经是 Annex-B（4 字节起始码 + IDR + 3 字节起始码 + SPS） */
    size_t n = 0;
    const uint8_t sc4[4] = { 0, 0, 0, 1 };
    const uint8_t sc3[3] = { 0, 0, 1 };
    memcpy(in + n, sc4, 4); n += 4;
    memcpy(in + n, kIdrH264, sizeof(kIdrH264)); n += sizeof(kIdrH264);
    memcpy(in + n, sc3, 3); n += 3;
    memcpy(in + n, kSpsH264, sizeof(kSpsH264)); n += sizeof(kSpsH264);

    CHECK(StartsWithAnnexB(in, n));
    CHECK_EQ_U(ConvertFrame(in, n, ps, opt, out, sizeof(out), &res), kOk);
    CHECK(res.passthrough);
    CHECK_EQ_U(res.bytesWritten, n);
    CHECK_EQ_U(res.nalCount, 2);
    CHECK(res.sawKeyframe);
    CHECK(BytesEqual(out, in, n));

    /* 直通也要能因缓冲区不够而失败 */
    CHECK_EQ_U(ConvertFrame(in, n, ps, opt, out, n - 1, &res), kErrBufferTooSmall);

    /* 关掉直通后，同一段输入会被当成长度前缀数据 → 长度越界 → 拒绝 */
    ConvertOptions strict = opt;
    strict.passthroughAnnexB = false;
    CHECK_EQ_U(ConvertFrame(in, n, ps, strict, out, sizeof(out), &res), kErrTruncated);

    /* 3 字节起始码开头的输入也要被识别 */
    uint8_t in3[64];
    memcpy(in3, sc3, 3);
    memcpy(in3 + 3, kNonIdrH264, sizeof(kNonIdrH264));
    CHECK(StartsWithAnnexB(in3, 3 + sizeof(kNonIdrH264)));
    CHECK_EQ_U(ConvertFrame(in3, 3 + sizeof(kNonIdrH264), ps, opt, out, sizeof(out), &res),
               kOk);
    CHECK(res.passthrough);

    /* 非起始码开头 → StartsWithAnnexB 为假 */
    const uint8_t plain[4] = { 0x00, 0x00, 0x02, 0x01 };
    CHECK(!StartsWithAnnexB(plain, sizeof(plain)));
    CHECK(!StartsWithAnnexB(plain, 2));
    CHECK(!StartsWithAnnexB(0, 4));
}

static void TestNalHelpers()
{
    using namespace annexb;

    /* H.264: type = b & 0x1F */
    CHECK_EQ_U(NalTypeFromHeader(false, 0x65), kAvcNalIdr);
    CHECK_EQ_U(NalTypeFromHeader(false, 0x67), kAvcNalSps);
    CHECK_EQ_U(NalTypeFromHeader(false, 0x68), kAvcNalPps);
    CHECK_EQ_U(NalTypeFromHeader(false, 0x41), kAvcNalSliceNonIdr);
    CHECK_EQ_U(NalTypeFromHeader(false, 0x06), kAvcNalSei);
    CHECK_EQ_U(NalTypeFromHeader(false, 0x09), kAvcNalAud);

    /* HEVC: type = (b >> 1) & 0x3F */
    CHECK_EQ_U(NalTypeFromHeader(true, 0x40), kHevcNalVps);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x42), kHevcNalSps);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x44), kHevcNalPps);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x26), kHevcNalIdrWRadl);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x28), kHevcNalIdrNLp);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x2A), kHevcNalCra);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x02), kHevcNalTrailR);
    CHECK_EQ_U(NalTypeFromHeader(true, 0x4E), kHevcNalSeiPrefix);

    /* 参数集判定 */
    CHECK(NalIsParameterSet(false, kAvcNalSps));
    CHECK(NalIsParameterSet(false, kAvcNalPps));
    CHECK(!NalIsParameterSet(false, kAvcNalIdr));
    CHECK(!NalIsParameterSet(false, kAvcNalSei));
    CHECK(NalIsParameterSet(true, kHevcNalVps));
    CHECK(NalIsParameterSet(true, kHevcNalSps));
    CHECK(NalIsParameterSet(true, kHevcNalPps));
    CHECK(!NalIsParameterSet(true, kHevcNalCra));

    /* 关键帧判定 */
    CHECK(NalIsKeyframe(false, kAvcNalIdr));
    CHECK(!NalIsKeyframe(false, kAvcNalSliceNonIdr));
    CHECK(NalIsKeyframe(true, kHevcNalIdrWRadl));
    CHECK(NalIsKeyframe(true, kHevcNalIdrNLp));
    CHECK(NalIsKeyframe(true, kHevcNalCra));
    CHECK(!NalIsKeyframe(true, kHevcNalTrailR));
    CHECK(!NalIsKeyframe(true, kHevcNalVps));

    /* 状态名可用且不重复为 "unknown" */
    CHECK(strcmp(StatusName(kOk), "ok") == 0);
    CHECK(strcmp(StatusName(kErrTruncated), "truncated") == 0);
    CHECK(strcmp(StatusName(kErrBufferTooSmall), "buffer-too-small") == 0);
    CHECK(strcmp(StatusName(static_cast<Status>(-999)), "unknown") == 0);
}

int main()
{
    TestAbi();
    TestParseAvcC();
    TestParseHvcC();
    TestConvertAvc();
    TestConvertHevc();
    TestPassthrough();
    TestNalHelpers();

    if (g_failures != 0) {
        printf("video M0 host tests: FAILED (%d/%d checks)\n", g_failures, g_checks);
        return 1;
    }
    printf("video M0 host tests: ok (%d checks)\n", g_checks);
    return 0;
}
