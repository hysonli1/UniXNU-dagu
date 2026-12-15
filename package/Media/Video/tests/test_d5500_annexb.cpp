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

/* ------------- 编译期契约：M2 修正后的尺寸与字段偏移 ---------------------- */
/* 与 include/AppleD5500Abi.h 里的 static_assert 互为双保险：那边改了这边就编不过。 */
static_assert(sizeof(d5500::CreateDecodeDeviceIn)  == 0x110, "sel0 in");
static_assert(sizeof(d5500::DestroyDecodeDeviceOut) == 0x084, "sel1 out");
static_assert(sizeof(d5500::DecodeFrameIn)         == 0x858, "sel2 in");
static_assert(sizeof(d5500::DecodeFrameOut)        == 0x410, "sel2 out");
static_assert(sizeof(d5500::MapPixelBufferIn)      == 0x008, "sel3 in");
static_assert(sizeof(d5500::UnmapPixelBufferIn)    == 0x004, "sel4 in");
static_assert(sizeof(d5500::GetSessionIdIn)        == 0x004, "sel6 in");
static_assert(sizeof(d5500::GetSessionIdOut)       == 0x004, "sel6 out");
static_assert(sizeof(d5500::SetCallbackIn)         == 0x010, "sel7 in");
static_assert(sizeof(d5500::SetCallbackOut)        == 0x004, "sel7 out");
static_assert(sizeof(d5500::Reserved6In) == sizeof(d5500::GetSessionIdIn), "sel6 alias");
static_assert(sizeof(d5500::Reserved6Out) == sizeof(d5500::GetSessionIdOut), "sel6 alias");

static_assert(offsetof(d5500::CreateDecodeDeviceIn, streamInitBytesAndNalLen) == 0x008, "");
static_assert(offsetof(d5500::CreateDecodeDeviceIn, nalLengthSize) == 0x00C, "");
static_assert(offsetof(d5500::CreateDecodeDeviceIn, ringSurfaceId) == 0x0A0, "");
static_assert(offsetof(d5500::DestroyDecodeDeviceOut, secondaryBufferCount) == 0x000, "");
static_assert(offsetof(d5500::DestroyDecodeDeviceOut, primaryBufferCount) == 0x002, "");
static_assert(offsetof(d5500::DestroyDecodeDeviceOut, primarySlots) == 0x004, "");
static_assert(offsetof(d5500::DestroyDecodeDeviceOut, secondarySlots) == 0x044, "");
static_assert(offsetof(d5500::DecodeFrameIn, fps) == 0x018, "");
static_assert(offsetof(d5500::DecodeFrameIn, drmFlags) == 0x028, "");
static_assert(offsetof(d5500::DecodeFrameIn, enableIOFenceMode) == 0x850, "");
static_assert(offsetof(d5500::DecodeFrameIn, auxTable0) == 0x040, "");
static_assert(offsetof(d5500::DecodeFrameIn, auxTable1) == 0x440, "");
static_assert(offsetof(d5500::DecodeFrameOut, secondaryBufferCount) == 0x004, "");
static_assert(offsetof(d5500::DecodeFrameOut, pixelBufferCount) == 0x006, "");
static_assert(offsetof(d5500::DecodeFrameOut, frameIndexEcho) == 0x090, "");
static_assert(offsetof(d5500::DecodeFrameOut, displayBufferId) == 0x094, "");
static_assert(offsetof(d5500::DecodeFrameOut, pixelBufferId2Echo) == 0x098, "");
static_assert(offsetof(d5500::DecodeFrameOut, ringOffset) == 0x09C, "");
static_assert(offsetof(d5500::MapPixelBufferIn, slot) == 0x000, "");
static_assert(offsetof(d5500::MapPixelBufferIn, ioSurfaceId) == 0x004, "");
static_assert(offsetof(d5500::UnmapPixelBufferIn, slot) == 0x000, "");
static_assert(offsetof(d5500::GetSessionIdOut, sessionId) == 0x000, "");

/* M2 新增常量本身就是 ABI：数值一改就编不过。 */
static_assert(d5500::kMaxPoolSlots == 0x81u, "slot < 0x81");
static_assert(d5500::kRingRecordCount == 63u, "63 条记录（64 KiB 尾部上限）");
static_assert(d5500::kRingRecordStride == 0x410u, "0x410 步长");
static_assert(d5500::kFpsMin == 23u && d5500::kFpsMax == 481u, "fps 23..481");
static_assert(d5500::kUserClientType == 1u, "IOServiceOpen type=1");
static_assert(d5500::kErrInvalidSlot == 0x134u, "");
static_assert(d5500::kErrUnsupportedDrm == 0x136u, "");
static_assert(d5500::kErrNoDecoder == 0x138u, "");
static_assert(static_cast<UINT32>(d5500::D5500ClientState::kOpen) == 0u, "");
static_assert(static_cast<UINT32>(d5500::D5500ClientState::kCallbackSet) == 1u, "");
static_assert(static_cast<UINT32>(d5500::D5500ClientState::kDeviceCreated) == 2u, "");
static_assert(static_cast<UINT32>(d5500::D5500ClientState::kDestroyed) == 3u, "");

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
    CHECK_EQ_U(sizeof(GetSessionIdIn), 0x004);
    CHECK_EQ_U(sizeof(GetSessionIdOut), 0x004);
    /* 旧名必须是同一类型（别名），不是另一个结构体 */
    CHECK_EQ_U(sizeof(Reserved6In), sizeof(GetSessionIdIn));
    CHECK_EQ_U(sizeof(Reserved6Out), sizeof(GetSessionIdOut));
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
    CHECK_EQ_U(kSelGetSessionId, 6);
    CHECK_EQ_U(kSelReserved6, kSelGetSessionId);   /* 兼容旧名 */
    CHECK_EQ_U(kSelSetCallback, 7);

    /* 关键字段偏移 */
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, width), 0x000);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, heightAligned16), 0x004);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, streamInitBytesAndNalLen), 0x008);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, nalLengthSize), 0x00C);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, ringSurfaceId), 0x0A0);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, codecType), 0x010);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, cryptEnabled), 0x01C);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, blob_0A8), 0x0A8);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceIn, field_108), 0x108);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceOut, sessionId), 0x008);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceOut, block_010), 0x010);
    CHECK_EQ_U(offsetof(CreateDecodeDeviceOut, field_040), 0x040);
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, secondaryBufferCount), 0x000);
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, primaryBufferCount), 0x002);
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, primarySlots), 0x004);
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, secondarySlots), 0x044);
    /* 两组 32 项 u16 必须刚好铺满 0x04..0x84 */
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, primarySlots) + 2 * 32,
               offsetof(DestroyDecodeDeviceOut, secondarySlots));
    CHECK_EQ_U(offsetof(DestroyDecodeDeviceOut, secondarySlots) + 2 * 32, 0x84);

    CHECK_EQ_U(offsetof(DecodeFrameIn, bitstreamSize), 0x000);
    CHECK_EQ_U(offsetof(DecodeFrameIn, frameIndex), 0x004);
    CHECK_EQ_U(offsetof(DecodeFrameIn, pixelBufferId), 0x008);
    CHECK_EQ_U(offsetof(DecodeFrameIn, pixelBufferId2), 0x00C);
    CHECK_EQ_U(offsetof(DecodeFrameIn, ringOffset), 0x010);
    CHECK_EQ_U(offsetof(DecodeFrameIn, ringSize), 0x014);
    CHECK_EQ_U(offsetof(DecodeFrameIn, fps), 0x018);
    CHECK_EQ_U(offsetof(DecodeFrameIn, drmFlags), 0x028);
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable0), 0x040);
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable1), 0x440);
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxCount), 0x840);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_844), 0x844);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_848), 0x848);
    CHECK_EQ_U(offsetof(DecodeFrameIn, enableIOFenceMode), 0x850);
    CHECK_EQ_U(offsetof(DecodeFrameIn, field_854), 0x854);

    /* 两张 256 项辅助表必须刚好铺满 +0x040..+0x840，且不压到 auxCount。 */
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable0) + 0x400, offsetof(DecodeFrameIn, auxTable1));
    CHECK_EQ_U(offsetof(DecodeFrameIn, auxTable1) + 0x400, offsetof(DecodeFrameIn, auxCount));

    CHECK_EQ_U(offsetof(DecodeFrameOut, secondaryBufferCount), 0x004);
    CHECK_EQ_U(offsetof(DecodeFrameOut, pixelBufferCount), 0x006);
    /* +0x004/+0x006 是两个相邻 u16，不是两个 u32 */
    CHECK_EQ_U(offsetof(DecodeFrameOut, secondaryBufferCount) + 2,
               offsetof(DecodeFrameOut, pixelBufferCount));
    CHECK_EQ_U(offsetof(DecodeFrameOut, error), 0x088);
    CHECK_EQ_U(offsetof(DecodeFrameOut, decryptError), 0x08C);
    CHECK_EQ_U(offsetof(DecodeFrameOut, frameIndexEcho), 0x090);
    CHECK_EQ_U(offsetof(DecodeFrameOut, displayBufferId), 0x094);
    CHECK_EQ_U(offsetof(DecodeFrameOut, pixelBufferId2Echo), 0x098);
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

    CHECK_EQ_U(offsetof(MapPixelBufferIn, slot), 0x000);
    CHECK_EQ_U(offsetof(MapPixelBufferIn, ioSurfaceId), 0x004);
    CHECK_EQ_U(offsetof(UnmapPixelBufferIn, slot), 0x000);
    CHECK_EQ_U(offsetof(GetSessionIdOut, sessionId), 0x000);

    CHECK_EQ_U(kDecodeRecordSize, 0x410);
    CHECK_EQ_U(kOutOfOrderSlots, 4);

    /* v140：Apple 的 codecType 枚举是 byte-verified 的（kext sel0 switch +
     * kalloc_type_view 站点），与旧头文件的 0/1=H.264、2/3=HEVC 完全不同。 */
    CHECK_EQ_U(kCodecLegacyH264, 0u);
    CHECK_EQ_U(kCodecMPEG4, 1u);
    CHECK_EQ_U(kCodecH264, 2u);
    CHECK_EQ_U(kCodecHEVC, 3u);
    CHECK(CodecIsH264(kCodecH264));
    CHECK(!CodecIsH264(kCodecHEVC));
    CHECK(!CodecIsH264(kCodecLegacyH264));
    CHECK(CodecIsHevc(kCodecHEVC));
    CHECK(!CodecIsHevc(kCodecH264));
    CHECK(!CodecIsHevc(kCodecMPEG4));
    CHECK(CodecIsSupported(kCodecH264));
    CHECK(CodecIsSupported(kCodecHEVC));
    CHECK(!CodecIsSupported(kCodecLegacyH264));
    CHECK(!CodecIsSupported(kCodecMPEG4));
    CHECK(!CodecIsSupported(4u));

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

    /* v147 回归：4 字节大端长度前缀在单个 NAL 为 256..511 B（例如实机 487B/475B/314B 帧，
     * 载荷 483B = 0x00 0x00 0x01 0xE3）或 1B（0x00 0x00 0x00 0x01）时，前 3/4 字节恰好是
     * 00 00 01 / 00 00 00 01！即使 opt.passthroughAnnexB=true，也绝不能误判直通，必须
     * 按长度前缀转换为 4 字节起始码 00 00 00 01。 */
    {
        const UINTN kPayloadLen = 483u; /* 总长 487B，头 00 00 01 E3 */
        uint8_t avcc487[4 + kPayloadLen];
        avcc487[0] = 0x00;
        avcc487[1] = 0x00;
        avcc487[2] = 0x01;
        avcc487[3] = 0xE3;
        avcc487[4] = 0x41; /* H.264 non-IDR slice */
        for (UINTN k = 1; k < kPayloadLen; ++k) avcc487[4 + k] = static_cast<uint8_t>(k & 0xFFu);

        uint8_t out487[1024];
        ConvertResult res487;
        CHECK(StartsWithAnnexB(avcc487, sizeof(avcc487)));
        CHECK_EQ_U(ConvertFrame(avcc487, sizeof(avcc487), ps, opt, out487, sizeof(out487), &res487),
                   kOk);
        CHECK(!res487.passthrough);
        CHECK_EQ_U(res487.nalCount, 1);
        CHECK_EQ_U(res487.bytesWritten, sizeof(avcc487));
        CHECK_EQ_U(out487[0], 0x00);
        CHECK_EQ_U(out487[1], 0x00);
        CHECK_EQ_U(out487[2], 0x00);
        CHECK_EQ_U(out487[3], 0x01);
        CHECK_EQ_U(out487[4], 0x41);
        CHECK(BytesEqual(out487 + 4, avcc487 + 4, kPayloadLen));

        /* 1 字节载荷（00 00 00 01 41）同样不能被误判为 4 字节起始码直通 */
        const uint8_t avcc5[5] = { 0x00, 0x00, 0x00, 0x01, 0x41 };
        CHECK_EQ_U(ConvertFrame(avcc5, sizeof(avcc5), ps, opt, out487, sizeof(out487), &res487),
                   kOk);
        CHECK(!res487.passthrough);
        CHECK_EQ_U(res487.nalCount, 1);
        CHECK_EQ_U(out487[4], 0x41);
    }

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

/* ------------------- 4. M2 修正：常量 / 状态机 / 边界 -------------------- */

static void TestM2Constants()
{
    using namespace d5500;

    /* --- 状态机 0→1→2→3（sel7 先于 sel0）--- */
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kOpen), 0);
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kCallbackSet), 1);
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kDeviceCreated), 2);
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kDestroyed), 3);
    /* 严格单调：每一步只能 +1，不能跳态（越态 kext 返回 0xE00002CD） */
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kCallbackSet),
               static_cast<UINT32>(D5500ClientState::kOpen) + 1u);
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kDeviceCreated),
               static_cast<UINT32>(D5500ClientState::kCallbackSet) + 1u);
    CHECK_EQ_U(static_cast<UINT32>(D5500ClientState::kDestroyed),
               static_cast<UINT32>(D5500ClientState::kDeviceCreated) + 1u);

    /* --- 池槽号合法域：< 0x81，即 0..0x80（原文档写成 ≥0x81，方向是反的）--- */
    CHECK_EQ_U(kMaxPoolSlots, 0x81u);
    /* v157：码流环槽是合法池槽 0x80，但它只是解码器内部映射，永远不进 sel1 的主缓冲
     * 欠账列表（否则宿主 BufferPool::releaseBuffer(NULL, 0x80) 崩在 0x70）。 */
    CHECK_EQ_U(kBitstreamSlot, 0x80u);
    CHECK(AbiSlotIsValid(kBitstreamSlot));
    CHECK_EQ_U(kMaxPoolSlots, kBitstreamSlot + 1u);
    CHECK(AbiSlotIsValid(0));
    CHECK(AbiSlotIsValid(1));
    CHECK(AbiSlotIsValid(0x7F));
    CHECK(AbiSlotIsValid(0x80));
    CHECK(!AbiSlotIsValid(0x81));       /* 越界下界：返回 0x134 */
    CHECK(!AbiSlotIsValid(0x100));
    CHECK(!AbiSlotIsValid(0xFFFFFFFFu));
    {
        UINT32 valid = 0;
        for (UINT32 s = 0; s < 0x200; ++s) {
            if (AbiSlotIsValid(s)) { ++valid; }
        }
        CHECK_EQ_U(valid, 0x81);        /* 0..0x80 恰好 129 个合法槽 */
        CHECK_EQ_U(valid, kMaxPoolSlots);
    }

    /* --- fps 合法域 23..481 --- */
    CHECK_EQ_U(kFpsMin, 23u);
    CHECK_EQ_U(kFpsMax, 481u);
    CHECK(!AbiFpsInRange(0));
    CHECK(!AbiFpsInRange(22));
    CHECK(AbiFpsInRange(23));
    CHECK(AbiFpsInRange(24));
    CHECK(AbiFpsInRange(30));
    CHECK(AbiFpsInRange(60));
    CHECK(AbiFpsInRange(120));
    CHECK(AbiFpsInRange(240));
    CHECK(AbiFpsInRange(480));
    CHECK(AbiFpsInRange(481));
    CHECK(!AbiFpsInRange(482));
    CHECK(!AbiFpsInRange(0xFFFFFFFFu));

    /* --- ring 记录区：63 槽 × 0x410 = 0xFFF0，装满 0x10000 B 尾部预留（64 槽越界） --- */
    CHECK_EQ_U(kRingRecordCount, 63u);
    CHECK_EQ_U(kRingRecordStride, 0x410u);
    CHECK_EQ_U(kRingRecordCount * kRingRecordStride, 0xFFF0u);
    CHECK_EQ_U(kRingRecordStride, kDecodeRecordSize);
    CHECK(kRingRecordCount * kRingRecordStride <= 0x10000u);
    CHECK((kRingRecordCount + 1u) * kRingRecordStride > 0x10000u);
    /* v151：63 不是 2 的幂 ⇒ 槽号 = frameIndex % 63（位掩码 f & 62 是错的）；
     * 0..62 各自独立，第 63 帧才回绕到 0。 */
    for (UINT32 f = 0; f < 63; ++f) {
        CHECK_EQ_U(f % kRingRecordCount, f);
        /* 位掩码只会保留低 6 位：奇数帧被抹成偶数，正是 63 非 2 的幂的反例。 */
        CHECK_EQ_U(f & (kRingRecordCount - 1u), f & ~1u);
    }
    CHECK_EQ_U(63u % kRingRecordCount, 0u);
    for (UINT32 f = 64; f < 126; ++f) {
        CHECK_EQ_U(f % kRingRecordCount, f - 63u);
    }

    /* --- 打开连接：type=1 + 内核态 entitlement 名 --- */
    CHECK_EQ_U(kUserClientType, 1u);
    CHECK(strcmp(kEntitlementName, "com.apple.videotoolbox.hardwarevideodecoder") == 0);

    /* --- ABI 错误码（不是 IOReturn 空间）--- */
    CHECK_EQ_U(kErrInvalidSlot, 0x134u);
    CHECK_EQ_U(kErrUnsupportedDrm, 0x136u);
    CHECK_EQ_U(kErrNoDecoder, 0x138u);
    /* 三者互不相同，避免实现里拿错码 */
    CHECK(kErrInvalidSlot != kErrUnsupportedDrm);
    CHECK(kErrUnsupportedDrm != kErrNoDecoder);
    CHECK(kErrInvalidSlot != kErrNoDecoder);

    /* --- sel6 取 sessionId：与 sel0 出参 +0x08 同源 --- */
    GetSessionIdOut gs;
    gs.sessionId = 0x2F4u;
    CHECK_EQ_U(offsetof(GetSessionIdOut, sessionId), 0x00);
    CHECK_EQ_U(gs.sessionId, 0x2F4u);
    GetSessionIdIn gin;
    gin.reserved_000 = 0;
    CHECK_EQ_U(gin.reserved_000, 0);   /* 内核不读入参内容 */
}

void TestCopyFromUncached()
{
    static UINT8 src_buf[4096 + 128];
    static UINT8 dst_buf[4096 + 128];
    for (UINTN i = 0; i < sizeof(src_buf); ++i) {
        src_buf[i] = static_cast<UINT8>((i * 131u + 17u) & 0xFFu);
    }
    static const UINTN kLens[] = {
        0u, 1u, 7u, 15u, 16u, 63u, 64u, 65u, 127u, 128u, 129u, 191u, 192u, 255u, 256u, 513u, 4097u
    };
    static const UINTN kSrcOffs[] = { 0u, 1u, 3u, 4u, 7u, 15u, 16u, 31u, 32u, 61u, 63u };
    static const UINTN kDstOffs[] = { 0u, 1u, 4u, 7u };

    for (UINTN li = 0; li < sizeof(kLens) / sizeof(kLens[0]); ++li) {
        const UINTN len = kLens[li];
        for (UINTN si = 0; si < sizeof(kSrcOffs) / sizeof(kSrcOffs[0]); ++si) {
            const UINTN so = kSrcOffs[si];
            for (UINTN di = 0; di < sizeof(kDstOffs) / sizeof(kDstOffs[0]); ++di) {
                const UINTN dof = 16u + kDstOffs[di];
                memset(dst_buf, 0xA5, sizeof(dst_buf));
                annexb::CopyFromUncached(dst_buf + dof, src_buf + so, len);
                /* Canary before & after dst slice must be untouched. */
                BOOL ok = true;
                for (UINTN k = 0; k < dof; ++k) {
                    if (dst_buf[k] != 0xA5u) { ok = false; break; }
                }
                if (ok) {
                    for (UINTN k = 0; k < len; ++k) {
                        if (dst_buf[dof + k] != src_buf[so + k]) { ok = false; break; }
                    }
                }
                if (ok) {
                    for (UINTN k = dof + len; k < dof + len + 16u; ++k) {
                        if (dst_buf[k] != 0xA5u) { ok = false; break; }
                    }
                }
                CHECK(ok);
            }
        }
    }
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
    TestM2Constants();
    TestCopyFromUncached();

    if (g_failures != 0) {
        printf("video M0 host tests: FAILED (%d/%d checks)\n", g_failures, g_checks);
        return 1;
    }
    printf("video M0 host tests: ok (%d checks)\n", g_checks);
    return 0;
}
