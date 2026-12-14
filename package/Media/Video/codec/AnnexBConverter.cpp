/* AnnexBConverter.cpp —— avcC/hvcC 解析 + AVCC/HVCC → Annex-B 转换
 *
 * 设计要点：
 *   - 全程零分配、零异常、零 STL；只用 types.h + <string.h>。
 *   - 解析出来的 NalRef 直接指向调用方传入的配置记录，不做拷贝。
 *   - ConvertFrame 先校验并算出总长，再一次性写；缓冲区不够时不留半截输出。
 *   - 所有长度都按“剩余输入”复核，恶意超长 NAL 一律被 kErrTruncated 挡住。
 */
#include "AnnexBConverter.h"

#include "types.h"

#include <string.h>

namespace annexb {

namespace {

/* 把 u16/u32 按大端读出来（配置记录与长度前缀都是大端）。 */
inline UINT32 ReadBe16(const UINT8 *p)
{
    return (static_cast<UINT32>(p[0]) << 8) | static_cast<UINT32>(p[1]);
}

inline UINT32 ReadBe32(const UINT8 *p)
{
    return (static_cast<UINT32>(p[0]) << 24) |
           (static_cast<UINT32>(p[1]) << 16) |
           (static_cast<UINT32>(p[2]) << 8)  |
            static_cast<UINT32>(p[3]);
}

/* lengthSizeMinusOne → 实际字节数。规范只允许 0/1/3（即 1/2/4 字节）；
 * lengthSizeMinusOne == 2（3 字节）在本实现里明确拒绝，避免静默误解码。 */
Status NalLengthSizeFromMinusOne(UINT32 minusOne, UINT8 *out)
{
    switch (minusOne) {
    case 0: *out = 1; return kOk;
    case 1: *out = 2; return kOk;
    case 3: *out = 4; return kOk;
    default: return kErrBadNalLengthSize;   /* 2 → 3 字节，不支持 */
    }
}

VOID ZeroParamSets(ParamSets *ps)
{
    memset(ps, 0, sizeof(*ps));
    ps->nalLengthSize = 4;   /* 容器默认；解析成功时会被真实值覆盖 */
}

/* 起始码字节数（3 或 4），按选项换算。 */
inline UINTN StartCodeLen(const ConvertOptions &opt)
{
    return opt.useFourByteStartCode ? 4u : 3u;
}

inline VOID WriteStartCode(UINT8 *p, UINTN len)
{
    if (len == 4) {
        p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 1;
    } else {
        p[0] = 0; p[1] = 0; p[2] = 1;
    }
}

/* 一帧长度前缀序列的遍历统计（校验 + 摘要，不写输出）。 */
struct FrameWalk {
    UINT32   nalCount;       /* 非 0 长度 NAL 个数 */
    UINT32   skipped;        /* 被跳过的 0 长度 NAL 个数 */
    BOOL     sawKeyframe;    /* 出现过 IDR/CRA */
    UINTN    payloadBytes;   /* 所有非 0 长度 NAL 的字节和（不含起始码） */
};

/* 遍历一帧 AVCC/HVCC 数据，校验每一段的长度前缀。
 * 不写任何输出，因此可安全地用于“先算尺寸”的一趟。 */
Status WalkFrame(const UINT8 *in, UINTN inSize, UINT8 lenSize, BOOL isHevc,
                 BOOL skipZeroLengthNal, FrameWalk *walk)
{
    if (lenSize != 1 && lenSize != 2 && lenSize != 4) return kErrBadNalLengthSize;

    memset(walk, 0, sizeof(*walk));

    UINTN pos = 0;
    while (pos < inSize) {
        if (inSize - pos < lenSize) return kErrTruncated;    /* 长度前缀本身残缺 */

        UINT32 nalLen = 0;
        if (lenSize == 1) {
            nalLen = in[pos];
        } else if (lenSize == 2) {
            nalLen = ReadBe16(in + pos);
        } else {
            nalLen = ReadBe32(in + pos);
        }
        pos += lenSize;

        if (nalLen == 0) {
            if (!skipZeroLengthNal) return kErrZeroLengthNal;
            walk->skipped++;
            continue;
        }
        /* UINTN 是 64 位，nalLen 最大 2^32-1，比较安全；但仍用减法判越界。 */
        if (static_cast<UINTN>(nalLen) > inSize - pos) return kErrTruncated;

        const UINT8 *nal = in + pos;
        const UINT8 nalType = NalTypeFromHeader(isHevc, nal[0]);
        if (NalIsKeyframe(isHevc, nalType)) walk->sawKeyframe = true;

        walk->nalCount++;
        walk->payloadBytes += static_cast<UINTN>(nalLen);
        pos += static_cast<UINTN>(nalLen);
    }
    return kOk;
}

/* 统计 Annex-B 直通输入里的 NAL 个数并顺带识别 IDR/CRA。
 * 只在合法码流上调用：emulation prevention 保证 NAL 载荷里不会出现 00 00 01，
 * 因此按字节扫描起始码是安全的。 */
VOID ScanAnnexB(const UINT8 *in, UINTN inSize, BOOL isHevc,
                UINT32 *nalCount, BOOL *sawKeyframe)
{
    UINT32 count = 0;
    BOOL key = false;
    UINTN i = 0;
    while (inSize >= 3 && i + 2 < inSize) {
        if (in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 1) {
            count++;
            const UINTN hdr = i + 3;
            if (hdr < inSize) {
                const UINT8 nalType = NalTypeFromHeader(isHevc, in[hdr]);
                if (NalIsKeyframe(isHevc, nalType)) key = true;
            }
            i += 3;
        } else {
            i++;
        }
    }
    *nalCount = count;
    *sawKeyframe = key;
}

/* 需要前置的参数集条数。 */
UINT32 PrefixCount(const ParamSets &ps, const ConvertOptions &opt, BOOL needPrefix)
{
    if (!needPrefix) return 0;
    UINT32 n = static_cast<UINT32>(ps.spsCount) + static_cast<UINT32>(ps.ppsCount);
    if (ps.isHevc && opt.includeVps) n += static_cast<UINT32>(ps.vpsCount);
    return n;
}

/* 把参数集按 VPS→SPS→PPS 顺序写出去，返回写出的 NAL 条数。 */
UINT32 WritePrefix(const ParamSets &ps, const ConvertOptions &opt,
                   UINT8 *out, UINTN *pos)
{
    const UINTN sc = StartCodeLen(opt);
    UINT32 written = 0;

    if (ps.isHevc && opt.includeVps) {
        for (UINTN i = 0; i < static_cast<UINTN>(ps.vpsCount); ++i) {
            WriteStartCode(out + *pos, sc);
            *pos += sc;
            memcpy(out + *pos, ps.vps[i].data, ps.vps[i].size);
            *pos += ps.vps[i].size;
            written++;
        }
    }
    for (UINTN i = 0; i < static_cast<UINTN>(ps.spsCount); ++i) {
        WriteStartCode(out + *pos, sc);
        *pos += sc;
        memcpy(out + *pos, ps.sps[i].data, ps.sps[i].size);
        *pos += ps.sps[i].size;
        written++;
    }
    for (UINTN i = 0; i < static_cast<UINTN>(ps.ppsCount); ++i) {
        WriteStartCode(out + *pos, sc);
        *pos += sc;
        memcpy(out + *pos, ps.pps[i].data, ps.pps[i].size);
        *pos += ps.pps[i].size;
        written++;
    }
    return written;
}

} /* namespace */

/* ------------------------------- 公共小工具 ------------------------------ */

UINT8 NalTypeFromHeader(BOOL isHevc, UINT8 firstByte)
{
    if (isHevc) return static_cast<UINT8>((firstByte >> 1) & 0x3Fu);
    return static_cast<UINT8>(firstByte & 0x1Fu);
}

BOOL NalIsParameterSet(BOOL isHevc, UINT8 nalType)
{
    if (isHevc) {
        return nalType == kHevcNalVps || nalType == kHevcNalSps || nalType == kHevcNalPps;
    }
    return nalType == kAvcNalSps || nalType == kAvcNalPps;
}

BOOL NalIsKeyframe(BOOL isHevc, UINT8 nalType)
{
    if (isHevc) {
        return nalType == kHevcNalIdrWRadl || nalType == kHevcNalIdrNLp ||
               nalType == kHevcNalCra;
    }
    return nalType == kAvcNalIdr;
}

BOOL StartsWithAnnexB(const UINT8 *in, UINTN size)
{
    if (in == 0 || size < 3) return false;
    if (in[0] == 0 && in[1] == 0 && in[2] == 1) return true;
    if (size >= 4 && in[0] == 0 && in[1] == 0 && in[2] == 0 && in[3] == 1) return true;
    return false;
}

const CHAR8 *StatusName(Status st)
{
    switch (st) {
    case kOk:                   return "ok";
    case kErrNull:              return "null-arg";
    case kErrTruncated:         return "truncated";
    case kErrBadConfigVersion:  return "bad-config-version";
    case kErrBadNalLengthSize:  return "bad-nal-length-size";
    case kErrTooManyParamSets:  return "too-many-param-sets";
    case kErrBadParamSetLength: return "bad-param-set-length";
    case kErrEmptyInput:        return "empty-input";
    case kErrBufferTooSmall:    return "buffer-too-small";
    case kErrZeroLengthNal:     return "zero-length-nal";
    case kErrBadRecordSize:     return "bad-record-size";
    default:                    return "unknown";
    }
}

ConvertOptions DefaultConvertOptions()
{
    ConvertOptions opt;
    opt.prependParamSets     = false;
    opt.autoPrependOnIdr     = true;
    opt.passthroughAnnexB    = true;
    opt.useFourByteStartCode = true;
    opt.skipZeroLengthNal    = true;
    opt.includeVps           = true;
    return opt;
}

/* --------------------------------- 解析 ---------------------------------- */

Status ParseAvcC(const UINT8 *rec, UINTN size, ParamSets *ps, AvcCInfo *info)
{
    if (rec == 0 || ps == 0 || info == 0) return kErrNull;
    ZeroParamSets(ps);
    memset(info, 0, sizeof(*info));

    /* 最小记录：配置头 6 字节 + numOfPictureParameterSets 1 字节。 */
    if (size < 7) return kErrBadRecordSize;
    if (rec[0] != 1) return kErrBadConfigVersion;

    info->configurationVersion  = rec[0];
    info->profileIndication     = rec[1];
    info->profileCompatibility  = rec[2];
    info->levelIndication       = rec[3];

    Status st = NalLengthSizeFromMinusOne(rec[4] & 0x03u, &ps->nalLengthSize);
    if (st != kOk) return st;

    const UINT32 numSps = rec[5] & 0x1Fu;
    if (numSps > static_cast<UINT32>(kMaxSps)) return kErrTooManyParamSets;

    UINTN pos = 6;
    for (UINT32 i = 0; i < numSps; ++i) {
        if (size - pos < 2) return kErrTruncated;
        const UINT32 len = ReadBe16(rec + pos);
        pos += 2;
        if (len == 0) return kErrBadParamSetLength;
        if (static_cast<UINTN>(len) > size - pos) return kErrTruncated;
        ps->sps[i].data = rec + pos;
        ps->sps[i].size = static_cast<UINTN>(len);
        pos += static_cast<UINTN>(len);
    }

    if (pos >= size) return kErrTruncated;
    const UINT32 numPps = rec[pos];
    pos += 1;
    if (numPps > static_cast<UINT32>(kMaxPps)) return kErrTooManyParamSets;

    for (UINT32 i = 0; i < numPps; ++i) {
        if (size - pos < 2) return kErrTruncated;
        const UINT32 len = ReadBe16(rec + pos);
        pos += 2;
        if (len == 0) return kErrBadParamSetLength;
        if (static_cast<UINTN>(len) > size - pos) return kErrTruncated;
        ps->pps[i].data = rec + pos;
        ps->pps[i].size = static_cast<UINTN>(len);
        pos += static_cast<UINTN>(len);
    }

    ps->isHevc   = false;
    ps->vpsCount = 0;
    ps->spsCount = static_cast<UINT8>(numSps);
    ps->ppsCount = static_cast<UINT8>(numPps);

    info->numOfSps = ps->spsCount;
    info->numOfPps = ps->ppsCount;
    return kOk;
}

Status ParseHvcC(const UINT8 *rec, UINTN size, ParamSets *ps, HvcCInfo *info)
{
    if (rec == 0 || ps == 0 || info == 0) return kErrNull;
    ZeroParamSets(ps);
    memset(info, 0, sizeof(*info));

    /* 固定头部到 numOfArrays 为止共 23 字节。 */
    if (size < 23) return kErrBadRecordSize;
    if (rec[0] != 1) return kErrBadConfigVersion;

    info->configurationVersion       = rec[0];
    info->generalProfileSpace        = static_cast<UINT8>((rec[1] >> 6) & 0x03u);
    info->generalTierFlag            = static_cast<UINT8>((rec[1] >> 5) & 0x01u);
    info->generalProfileIdc          = static_cast<UINT8>(rec[1] & 0x1Fu);
    info->generalProfileCompatFlags  = ReadBe32(rec + 2);
    info->generalLevelIdc            = rec[12];

    Status st = NalLengthSizeFromMinusOne(rec[21] & 0x03u, &ps->nalLengthSize);
    if (st != kOk) return st;

    const UINT32 numArrays = rec[22];
    info->numOfArrays = static_cast<UINT8>(numArrays);

    UINTN pos = 23;
    for (UINT32 a = 0; a < numArrays; ++a) {
        if (pos >= size) return kErrTruncated;
        /* bit7 array_completeness, bit6 reserved, bit5..0 NAL_unit_type */
        const UINT8 arrayNalType = static_cast<UINT8>(rec[pos] & 0x3Fu);
        pos += 1;

        if (size - pos < 2) return kErrTruncated;
        const UINT32 numNalus = ReadBe16(rec + pos);
        pos += 2;

        for (UINT32 n = 0; n < numNalus; ++n) {
            if (size - pos < 2) return kErrTruncated;
            const UINT32 len = ReadBe16(rec + pos);
            pos += 2;
            if (len == 0) return kErrBadParamSetLength;
            if (static_cast<UINTN>(len) > size - pos) return kErrTruncated;

            const UINT8 *data = rec + pos;
            pos += static_cast<UINTN>(len);

            switch (arrayNalType) {
            case kHevcNalVps:
                if (static_cast<UINT32>(ps->vpsCount) >= static_cast<UINT32>(kMaxVps)) {
                    return kErrTooManyParamSets;
                }
                ps->vps[ps->vpsCount].data = data;
                ps->vps[ps->vpsCount].size = static_cast<UINTN>(len);
                ps->vpsCount++;
                break;
            case kHevcNalSps:
                if (static_cast<UINT32>(ps->spsCount) >= static_cast<UINT32>(kMaxSps)) {
                    return kErrTooManyParamSets;
                }
                ps->sps[ps->spsCount].data = data;
                ps->sps[ps->spsCount].size = static_cast<UINTN>(len);
                ps->spsCount++;
                break;
            case kHevcNalPps:
                if (static_cast<UINT32>(ps->ppsCount) >= static_cast<UINT32>(kMaxPps)) {
                    return kErrTooManyParamSets;
                }
                ps->pps[ps->ppsCount].data = data;
                ps->pps[ps->ppsCount].size = static_cast<UINTN>(len);
                ps->ppsCount++;
                break;
            default:
                /* SEI/其他 array：跳过（数据已随 pos 前进）。 */
                break;
            }
        }
    }

    ps->isHevc = true;
    info->vpsCount = ps->vpsCount;
    info->spsCount = ps->spsCount;
    info->ppsCount = ps->ppsCount;
    return kOk;
}

/* --------------------------------- 转换 ---------------------------------- */

Status ConvertFrame(const UINT8 *in, UINTN inSize, const ParamSets &ps,
                    const ConvertOptions &opt, UINT8 *out, UINTN outCap,
                    ConvertResult *res)
{
    if (in == 0 || out == 0 || res == 0) return kErrNull;
    memset(res, 0, sizeof(*res));
    if (inSize == 0) return kErrEmptyInput;
    if (ps.nalLengthSize != 1 && ps.nalLengthSize != 2 && ps.nalLengthSize != 4) {
        return kErrBadNalLengthSize;
    }

    const UINTN sc = StartCodeLen(opt);

    /* ---- 路径 1/2 消歧（v147 实机修 bug）：
     * 4 字节大端长度前缀在单个 NAL 长度为 256..511 (0x00 0x00 0x01 xx) 或 1 (0x00 0x00 0x00 0x01)
     * 时，前 3/4 字节恰好等于 Annex-B 起始码！如果先查 StartsWithAnnexB，所有 260..515 B 的
     * AVCC/HVCC 帧都会被误判直通导致固件丢帧（v146 实机 487B/475B/314B 帧全部中招）。
     * 因此必须先按 nalLengthSize 用 WalkFrame 校验：能严丝合缝走完就按长度前缀转换；
     * 走不通且允许直通且以起始码开头时，才走 Annex-B 直通。 */
    FrameWalk walk;
    Status st = WalkFrame(in, inSize, ps.nalLengthSize, ps.isHevc,
                          opt.skipZeroLengthNal, &walk);
    if (st != kOk && opt.passthroughAnnexB && StartsWithAnnexB(in, inSize)) {
        if (outCap < inSize) return kErrBufferTooSmall;
        CopyFromUncached(out, in, inSize);
        UINT32 count = 0;
        BOOL key = false;
        ScanAnnexB(out, inSize, ps.isHevc, &count, &key);
        res->bytesWritten  = inSize;
        res->nalCount      = count;
        res->prefixCount   = 0;
        res->passthrough   = true;
        res->sawKeyframe   = key;
        return kOk;
    }
    if (st != kOk) return st;

    const BOOL needPrefix = opt.prependParamSets || (opt.autoPrependOnIdr && walk.sawKeyframe);
    const UINT32 prefixNals = PrefixCount(ps, opt, needPrefix);

    /* 先算总长，避免“写了一半才发现不够”。 */
    UINTN need = 0;
    if (prefixNals > 0) {
        UINTN prefixBytes = 0;
        if (ps.isHevc && opt.includeVps) {
            for (UINTN i = 0; i < static_cast<UINTN>(ps.vpsCount); ++i) prefixBytes += ps.vps[i].size;
        }
        for (UINTN i = 0; i < static_cast<UINTN>(ps.spsCount); ++i) prefixBytes += ps.sps[i].size;
        for (UINTN i = 0; i < static_cast<UINTN>(ps.ppsCount); ++i) prefixBytes += ps.pps[i].size;

        /* 起始码 + 参数集数据；加法前逐个判溢出。 */
        need = static_cast<UINTN>(prefixNals) * sc;
        if (prefixBytes > SIZE_MAX - need) return kErrBufferTooSmall;
        need += prefixBytes;
    }
    const UINTN bodyScBytes = static_cast<UINTN>(walk.nalCount) * sc;
    if (bodyScBytes > SIZE_MAX - need) return kErrBufferTooSmall;
    need += bodyScBytes;
    if (walk.payloadBytes > SIZE_MAX - need) return kErrBufferTooSmall;
    need += walk.payloadBytes;

    if (outCap < need) return kErrBufferTooSmall;

    /* 真正写。 */
    UINTN pos = 0;
    UINT32 writtenPrefix = 0;
    if (prefixNals > 0) writtenPrefix = WritePrefix(ps, opt, out, &pos);

    UINTN p = 0;
    UINT32 bodyNals = 0;
    while (p < inSize) {
        UINT32 nalLen = 0;
        if (ps.nalLengthSize == 1) {
            nalLen = in[p];
        } else if (ps.nalLengthSize == 2) {
            nalLen = ReadBe16(in + p);
        } else {
            nalLen = ReadBe32(in + p);
        }
        p += ps.nalLengthSize;
        if (nalLen == 0) continue;              /* WalkFrame 已确认可跳过 */

        WriteStartCode(out + pos, sc);
        pos += sc;
        CopyFromUncached(out + pos, in + p, static_cast<UINTN>(nalLen));
        pos += static_cast<UINTN>(nalLen);
        p += static_cast<UINTN>(nalLen);
        bodyNals++;
    }

    res->bytesWritten = pos;
    res->nalCount     = writtenPrefix + bodyNals;
    res->prefixCount  = writtenPrefix;
    res->passthrough  = false;
    res->sawKeyframe  = walk.sawKeyframe;
    return kOk;
}

VOID CopyFromUncached(UINT8 *dst, const UINT8 *src, UINTN len)
{
    if (len == 0u) return;
#if defined(__aarch64__)
    if (len >= 128u) {
        const UINTN mis = static_cast<UINTN>(reinterpret_cast<UINTPTR>(src) & 63u);
        if (mis != 0u) {
            const UINTN lead = 64u - mis;
            memcpy(dst, src, static_cast<size_t>(lead));
            dst += lead;
            src += lead;
            len -= lead;
        }
        while (len >= 128u) {
            __asm__ __volatile__(
                "ldp x4,  x5,  [%[s], #0]\n\t"
                "ldp x6,  x7,  [%[s], #16]\n\t"
                "ldp x8,  x9,  [%[s], #32]\n\t"
                "ldp x10, x11, [%[s], #48]\n\t"
                "ldp x12, x13, [%[s], #64]\n\t"
                "ldp x14, x15, [%[s], #80]\n\t"
                "stp x4,  x5,  [%[d], #0]\n\t"
                "stp x6,  x7,  [%[d], #16]\n\t"
                "stp x8,  x9,  [%[d], #32]\n\t"
                "stp x10, x11, [%[d], #48]\n\t"
                "ldp x4,  x5,  [%[s], #96]\n\t"
                "ldp x6,  x7,  [%[s], #112]\n\t"
                "stp x12, x13, [%[d], #64]\n\t"
                "stp x14, x15, [%[d], #80]\n\t"
                "stp x4,  x5,  [%[d], #96]\n\t"
                "stp x6,  x7,  [%[d], #112]\n\t"
                :
                : [s] "r"(src), [d] "r"(dst)
                : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                  "x12", "x13", "x14", "x15", "memory");
            src += 128u;
            dst += 128u;
            len -= 128u;
        }
        if (len >= 64u) {
            __asm__ __volatile__(
                "ldp x4,  x5,  [%[s], #0]\n\t"
                "ldp x6,  x7,  [%[s], #16]\n\t"
                "ldp x8,  x9,  [%[s], #32]\n\t"
                "ldp x10, x11, [%[s], #48]\n\t"
                "stp x4,  x5,  [%[d], #0]\n\t"
                "stp x6,  x7,  [%[d], #16]\n\t"
                "stp x8,  x9,  [%[d], #32]\n\t"
                "stp x10, x11, [%[d], #48]\n\t"
                :
                : [s] "r"(src), [d] "r"(dst)
                : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "memory");
            src += 64u;
            dst += 64u;
            len -= 64u;
        }
        if (len == 0u) return;
    }
#endif
    memcpy(dst, src, static_cast<size_t>(len));
}

} /* namespace annexb */
