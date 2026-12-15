/* test_vtparavirt_core.cpp —— VtParavirtCore 宿主单测（M5.1 Wave 2）
 *
 * 用一个假的 host 回调表（记录 + 回放）模拟 21H461 guest 的完整生命周期，
 * 覆盖 _work/modules/video/m51-vtparavirt-ver3-spec.md §4–§8 的全部编码消息：
 *   1. `encs`（`,ver=3`、avc1/hvc1、enable_hevc=0 只列 avc1）
 *   2. `decs`（空 `,dec` + `,ver=3`，绝不沉默）
 *   3. `+enc`（`,cod` 与 `,cid` 两条识别路径、未知 codec/关掉 HEVC 的 -12908、满槽 -12904）
 *   4. `eset`（码率/帧率/关键帧间隔/AllowFrameReordering=true → -12900/陌生属性 → 0）
 *   5. `ecop` / `esup`（硬件属性真值；未知属性 -12900；支持属性字典形状）
 *   6. `esta`（`,vdi` → enc_open 参数 → **Epba 先于 esta 应答**）
 *   7. `efrm` H.264 IDR（Efds 的 avcC 合法 + Eemt 的 sdat 是纯 AVCC、关键帧无 NotSync）
 *   8. `efrm` P 帧（不重发 Efds + NotSync=true）
 *   9. `efrm` >25 KiB 帧（Eemt flags 0x10 多片 + 重组逐字节一致）
 *  10. HEVC 会话（VPS/SPS/PPS → hvcC + 关键帧）
 *  11. `ecfr`（enc_flush）/ `einv`（enc_close）/ `-enc`（释放槽位）
 *  12. 并发双会话 + 满槽拒绝 + `Bye!` 强制清理（enc_close 计数 = 打开次数）
 *  13. 未知消息（TEem）回 -12908、坏头/guest 应答不炸不回声
 *
 * 不依赖测试框架：失败打印 [FAIL]，全部通过时退出码 0。
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "VtParavirtCore.h"

/* 单测自带被测 TU（tests/run-host-tests.sh 对每个 test_*.cpp 独立编译 + 独立链接）。 */
#include "VtParavirtWire.cpp"
#include "VtParavirtCore.cpp"

using namespace dagu_video::vtpv;

static UINT32 g_pass = 0;
static UINT32 g_fail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            (void)printf("[FAIL] %s:%d  %s\n", __FILE__, __LINE__, #cond);     \
            ++g_fail;                                                          \
        } else {                                                               \
            ++g_pass;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_EQ_INT(a, b)                                                                \
    do {                                                                                  \
        const long long va = (long long)(a);                                              \
        const long long vb = (long long)(b);                                              \
        if (va != vb) {                                                                   \
            (void)printf("[FAIL] %s:%d  %s == %s  (%lld != %lld)\n", __FILE__, __LINE__,   \
                         #a, #b, va, vb);                                                 \
            ++g_fail;                                                                     \
        } else {                                                                          \
            ++g_pass;                                                                     \
        }                                                                                 \
    } while (0)

/* ============================== 假 host ================================= */
static const UINT32 kMaxSent = 48;
static const UINT32 kMaxSentBytes = kMaxSingleMsgBytes;

struct Sent {
    UINT8  data[kMaxSentBytes];
    UINT32 len;
};

struct FakeHost {
    Sent   sent[kMaxSent];
    UINT32 sentCount;

    UINT32 encOpenCalls;
    UINT32 encCloseCalls;
    UINT32 encFlushCalls;
    UINT32 encodeCalls;
    UINT32 mapCalls;
    UINT32 unmapCalls;

    UINT32 openCodec;
    UINT32 openWidth;
    UINT32 openHeight;
    UINT32 openFps;
    UINT32 openBitrate;
    UINT32 openIdrPeriod;
    UINT32 openPframes;
    UINT32 openProfile;
    UINT32 openSlot;

    const UINT8 *feedAnnexB;
    UINT32       feedLen;
    BOOL         feedIdr;
    INT32        encodeStatus;

    UINT32 lastHwSlot;
    UINT32 lastTs;
    BOOL   lastForceKey;
    UINT32 lastSurfaceId;
    UINT32 lastSurfaceWidth;
    UINT32 lastSurfaceHeight;

    /* v157: ops_.log 捕获（诊断断言用）。 */
    UINT32 logCount;
    CHAR8  lastLog[256];
};

static FakeHost g_host;

static BOOL HostSend(VOID *, const UINT8 *msg, UINT32 len) {
    if (g_host.sentCount >= kMaxSent || len > kMaxSentBytes) return false;
    Sent &slot = g_host.sent[g_host.sentCount++];
    memcpy(slot.data, msg, len);
    slot.len = len;
    return true;
}

static INT32 HostOpen(VOID *, UINT32 codec, UINT32 width, UINT32 height, UINT32 fps, UINT32 bitrate,
                      UINT32 idrPeriod, UINT32 pframes, UINT32 h264Profile, UINT32 *outSlot) {
    ++g_host.encOpenCalls;
    g_host.openCodec = codec;
    g_host.openWidth = width;
    g_host.openHeight = height;
    g_host.openFps = fps;
    g_host.openBitrate = bitrate;
    g_host.openIdrPeriod = idrPeriod;
    g_host.openPframes = pframes;
    g_host.openProfile = h264Profile;
    g_host.openSlot = 7;
    if (outSlot) *outSlot = 7;
    return 0;
}

static INT32 HostEncode(VOID *, UINT32 hwSlot, const VtSurfaceView *surf, UINT32 tsLo,
                        BOOL forceKey, UINT8 *out, UINT32 outCap, VtEncodeFrameOut *info) {
    ++g_host.encodeCalls;
    g_host.lastHwSlot = hwSlot;
    g_host.lastTs = tsLo;
    g_host.lastForceKey = forceKey;
    if (surf) {
        g_host.lastSurfaceWidth = surf->width;
        g_host.lastSurfaceHeight = surf->height;
    }
    if (g_host.encodeStatus != 0) return g_host.encodeStatus;
    if (!out || !info || !g_host.feedAnnexB || g_host.feedLen > outCap) return -12911;
    memcpy(out, g_host.feedAnnexB, g_host.feedLen);
    info->filled_len = g_host.feedLen;
    info->is_idr = g_host.feedIdr;
    info->picture_type = g_host.feedIdr ? 0 : 1;
    return 0;
}

static INT32 HostFlush(VOID *, UINT32) {
    ++g_host.encFlushCalls;
    return 0;
}

static VOID HostClose(VOID *, UINT32) { ++g_host.encCloseCalls; }

static BOOL HostMap(VOID *, UINT32 surfaceId, UINT32 width, UINT32 height, VtSurfaceView *view) {
    ++g_host.mapCalls;
    g_host.lastSurfaceId = surfaceId;
    if (!view) return false;
    memset(view, 0, sizeof *view);
    view->y_plane = reinterpret_cast<const UINT8 *>(&g_host);
    view->uv_plane = view->y_plane;
    view->y_stride = width;
    view->uv_stride = width;
    view->width = width;
    view->height = height;
    return true;
}

static VOID HostUnmap(VOID *, VtSurfaceView *) { ++g_host.unmapCalls; }

static VOID HostLog(VOID *, const CHAR8 *fmt, ...) {
    ++g_host.logCount;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g_host.lastLog, sizeof g_host.lastLog, fmt, ap);
    va_end(ap);
}

static VtParavirtHostOps MakeOps() {
    VtParavirtHostOps ops;
    memset(&ops, 0, sizeof ops);
    ops.send_to_guest = HostSend;
    ops.enc_open = HostOpen;
    ops.enc_encode = HostEncode;
    ops.enc_flush = HostFlush;
    ops.enc_close = HostClose;
    ops.map_surface_nv12 = HostMap;
    ops.unmap_surface_nv12 = HostUnmap;
    ops.log = HostLog;
    return ops;
}

/* 已消费到的消息下标（NextSent 的游标，ResetSent 时归零）。 */
static UINT32 g_cursor = 0;
static Sent   g_dummySent;

/* 每轮测试重置“假 host”的发送记录（回调计数/配置保留由调用方决定）。 */
static void ResetSent() {
    g_host.sentCount = 0;
    g_cursor = 0;
}

/* ============================== 打包工具 =============================== */
static const UINT8 kUuidA[16] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
                                 0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF};
static const UINT8 kUuidB[16] = {0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7,
                                 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF};
static const UINT8 kUuidC[16] = {0xC0, 0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7,
                                 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF};
static const UINT8 kUuidD[16] = {0xD0, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7,
                                 0xD8, 0xD9, 0xDA, 0xDB, 0xDC, 0xDD, 0xDE, 0xDF};
static const UINT8 kUuidE[16] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7,
                                 0xE8, 0xE9, 0xEA, 0xEB, 0xEC, 0xED, 0xEE, 0xEF};
static const UINT8 kUuidF[16] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7,
                                 0xF8, 0xF9, 0xFA, 0xFB, 0xFC, 0xFD, 0xFE, 0xFF};

/* 一条 `encs`/`decs` 请求（`,ver`=3）。 */
static UINTN MakeCapabilityRequest(UINT8 *out, UINTN cap, UINT32 type, const UINT8 uuid[16],
                                   UINT64 requestId) {
    AtomWriter writer(out, cap);
    if (!writer.Header(type, kFlagRequest, uuid, requestId)) return 0;
    if (!writer.ParaU32(kCCVer, kProtocolVersion)) return 0;
    return writer.Size();
}

static UINTN MakeUUIDRequest(UINT8 *out, UINTN cap, UINT32 type, const UINT8 uuid[16],
                             UINT64 requestId) {
    AtomWriter writer(out, cap);
    if (!writer.Header(type, kFlagRequest, uuid, requestId)) return 0;
    return writer.Size();
}

/* `+enc`：`,cod`（FourCC，=s32）+ `,ver`=3；可选 `,cid` plist 字符串。 */
static UINTN MakePlusEncRequest(UINT8 *out, UINTN cap, const UINT8 uuid[16], UINT64 requestId,
                                UINT32 codec, const CHAR8 *cid) {
    UINT8 plist[128];
    UINTN plistLen = 0;
    AtomWriter writer(out, cap);
    if (!writer.Header(kCCPlusEnc, kFlagRequest, uuid, requestId)) return 0;
    if (codec) {
        if (!writer.ParaS32(kCCCod, INT32(codec))) return 0;
    }
    if (!writer.ParaU32(kCCVer, kProtocolVersion)) return 0;
    if (cid) {
        BplistWriter bw;
        const INT32 root = bw.AddString(cid);
        plistLen = (bw.Ok() && root >= 0) ? bw.Serialize(root, plist, sizeof plist) : 0;
        if (!plistLen) return 0;
        if (!writer.ParaPlist(kCCCid, plist, plistLen)) return 0;
    }
    return writer.Size();
}

/* `eset`：`,key` 字符串 plist + `,val`（int / real / bool）。 */
enum TestValueKind { kValueInt = 0, kValueReal = 1, kValueBool = 2 };

static UINTN MakeEsetRequest(UINT8 *out, UINTN cap, const UINT8 uuid[16], UINT64 requestId,
                             const CHAR8 *key, TestValueKind kind, INT64 value) {
    UINT8 keyPlist[128];
    UINT8 valPlist[64];
    BplistWriter keyWriter;
    const INT32 keyRoot = keyWriter.AddString(key);
    const UINTN keyLen =
        (keyWriter.Ok() && keyRoot >= 0) ? keyWriter.Serialize(keyRoot, keyPlist, sizeof keyPlist) : 0;
    if (!keyLen) return 0;
    BplistWriter valWriter;
    INT32 valRoot = -1;
    if (kind == kValueInt) {
        valRoot = valWriter.AddInt(value);
    } else if (kind == kValueReal) {
        valRoot = valWriter.AddRealBits(UINT64(value));
    } else {
        valRoot = valWriter.AddBool(value != 0);
    }
    const UINTN valLen =
        (valWriter.Ok() && valRoot >= 0) ? valWriter.Serialize(valRoot, valPlist, sizeof valPlist) : 0;
    if (!valLen) return 0;

    AtomWriter writer(out, cap);
    if (!writer.Header(kCCEset, kFlagRequest, uuid, requestId)) return 0;
    if (!writer.ParaPlist(kCCKey, keyPlist, keyLen)) return 0;
    if (!writer.ParaPlist(kCCVal, valPlist, valLen)) return 0;
    return writer.Size();
}

/* `eset` 的字符串值（ProfileLevel 这类 CFString 属性）。 */
static UINTN MakeEsetStringRequest(UINT8 *out, UINTN cap, const UINT8 uuid[16],
                                   UINT64 requestId, const CHAR8 *key, const CHAR8 *value) {
    UINT8 keyPlist[128];
    UINT8 valPlist[128];
    BplistWriter keyWriter;
    const INT32 keyRoot = keyWriter.AddString(key);
    const UINTN keyLen = (keyWriter.Ok() && keyRoot >= 0)
                             ? keyWriter.Serialize(keyRoot, keyPlist, sizeof keyPlist)
                             : 0;
    if (!keyLen) return 0;
    BplistWriter valWriter;
    const INT32 valRoot = valWriter.AddString(value);
    const UINTN valLen = (valWriter.Ok() && valRoot >= 0)
                             ? valWriter.Serialize(valRoot, valPlist, sizeof valPlist)
                             : 0;
    if (!valLen) return 0;
    AtomWriter writer(out, cap);
    if (!writer.Header(kCCEset, kFlagRequest, uuid, requestId)) return 0;
    if (!writer.ParaPlist(kCCKey, keyPlist, keyLen)) return 0;
    if (!writer.ParaPlist(kCCVal, valPlist, valLen)) return 0;
    return writer.Size();
}

/* `ecop`：只有 `,key`。 */
static UINTN MakeEcopRequest(UINT8 *out, UINTN cap, const UINT8 uuid[16], UINT64 requestId,
                             const CHAR8 *key) {
    UINT8 plist[128];
    BplistWriter bw;
    const INT32 root = bw.AddString(key);
    const UINTN len = (bw.Ok() && root >= 0) ? bw.Serialize(root, plist, sizeof plist) : 0;
    if (!len) return 0;
    AtomWriter writer(out, cap);
    if (!writer.Header(kCCEcoP, kFlagRequest, uuid, requestId)) return 0;
    if (!writer.ParaPlist(kCCKey, plist, len)) return 0;
    return writer.Size();
}

/* `esta`：`,vdi` = 2 × s32 大端。 */
static UINTN MakeEstaRequest(UINT8 *out, UINTN cap, const UINT8 uuid[16], UINT64 requestId,
                             UINT32 width, UINT32 height) {
    UINT8 dims[8];
    StoreBE32(dims, width);
    StoreBE32(dims + 4, height);
    AtomWriter writer(out, cap);
    if (!writer.Header(kCCEsta, kFlagRequest, uuid, requestId)) return 0;
    if (!writer.ParaBytes(kCCVdi, kTypeS32, dims, sizeof dims)) return 0;
    return writer.Size();
}

/* `efrm`：`,frm` s64 + `,pts` + `,dur` + `,uui`（+ 可选 `,fpr` ForceKeyFrame）。 */
static UINTN MakeEfrmRequest(UINT8 *out, UINTN cap, const UINT8 uuid[16], UINT64 requestId,
                             INT64 frameId, const CMTimeValue &pts, const CMTimeValue &duration,
                             const UINT8 pixelUUID[16], BOOL includeForce, BOOL forceKeyframe) {
    UINT8 ptsBuf[kCMTimeBytes];
    UINT8 durBuf[kCMTimeBytes];
    if (!WriteCMTimeBE(ptsBuf, sizeof ptsBuf, pts)) return 0;
    if (!WriteCMTimeBE(durBuf, sizeof durBuf, duration)) return 0;

    AtomWriter writer(out, cap);
    if (!writer.Header(kCCEfrm, kFlagRequest, uuid, requestId)) return 0;
    if (!writer.ParaS64(kCCFrm, frameId)) return 0;
    if (!writer.ParaBytes(kCCPts, kTypeS64, ptsBuf, sizeof ptsBuf)) return 0;
    if (!writer.ParaBytes(kCCDur, kTypeS64, durBuf, sizeof durBuf)) return 0;
    if (!writer.ParaUUID(kCCUui, pixelUUID)) return 0;
    if (includeForce) {
        UINT8 plist[64];
        BplistWriter bw;
        const INT32 key = bw.AddString("ForceKeyFrame");
        const INT32 value = bw.AddBool(forceKeyframe);
        const INT32 root = bw.AddDict(&key, &value, 1);
        const UINTN len = (bw.Ok() && root >= 0) ? bw.Serialize(root, plist, sizeof plist) : 0;
        if (!len) return 0;
        if (!writer.ParaPlist(kCCFpr, plist, len)) return 0;
    }
    return writer.Size();
}

/* ============================== 解析工具 =============================== */
static const Sent *NextSent(UINT32 expectType, UINT32 expectFlags) {
    if (g_cursor >= g_host.sentCount) {
        ++g_fail;
        (void)printf("[FAIL] 期待 type=%08x 的消息，但已经没有发出的消息了（共 %u 条）\n",
                     expectType, g_host.sentCount);
        return &g_dummySent;   /* 空消息：后续断言各自失败，不会解引用空指针 */
    }
    const Sent &slot = g_host.sent[g_cursor++];
    VtpvHeader header;
    if (!ParseVtpvHeader(slot.data, slot.len, header)) {
        ++g_fail;
        (void)printf("[FAIL] 第 %u 条消息头非法\n", g_cursor - 1);
        return &slot;
    }
    if (header.type != expectType || (expectFlags && header.flags != expectFlags)) {
        ++g_fail;
        (void)printf("[FAIL] 第 %u 条消息 type=%08x flags=%u，期待 %08x/%u\n", g_cursor - 1,
                     header.type, header.flags, expectType, expectFlags);
    }
    return &slot;
}

static BOOL SentPara(const Sent *sent, UINT32 key, Para &out) {
    out.key = 0;
    out.type = 0;
    out.value.data = nullptr;
    out.value.size = 0;
    return sent && FindPara(sent->data, sent->len, key, out);
}

static BOOL SentError(const Sent *sent, INT32 &error) {
    if (!sent) return false;
    return ParaS32(sent->data, sent->len, kCCErr, error);
}

static BOOL SentPlist(const Sent *sent, UINT32 key, ByteSpan &out) {
    out.data = nullptr;
    out.size = 0;
    return sent && ParaPlist(sent->data, sent->len, key, out);
}

/* 把 ecop 应答的 `,val`（bplist 整数/布尔/real）读成整数。 */
static BOOL SentIntValue(const Sent *sent, INT64 &value) {
    ByteSpan span;
    if (!SentPlist(sent, kCCVal, span) || !span.data || !span.size) return false;
    BplistReader reader;
    reader.Reset(span.data, span.size);
    BplistRef root;
    if (!reader.Ok() || !reader.Root(root)) return false;
    BplistKind kind = kBplistUnknown;
    if (!reader.Kind(root, kind)) return false;
    if (kind == kBplistInt) return reader.GetInt(root, value);
    if (kind == kBplistReal) {
        UINT64 bits = 0;
        UINT32 bytes = 0;
        if (!reader.GetRealBits(root, bits, bytes)) return false;
        return BplistRealToInt(bits, bytes, value);
    }
    return false;
}

/* 在原子序列里找第一个 type（同级兄弟）。 */
struct AtomSpan {
    const UINT8 *data;
    UINTN        size;
};

static BOOL AtomFind(const UINT8 *data, UINTN size, UINT32 type, AtomSpan &out) {
    UINTN at = 0;
    while (at + 8 <= size) {
        const UINT32 atomSize = LoadBE32(data + at);
        const UINT32 atomType = LoadBE32(data + at + 4);
        if (atomSize < 8 || at + atomSize > size) return false;
        if (atomType == type) {
            out.data = data + at + 8;
            out.size = atomSize - 8;
            return true;
        }
        at += atomSize;
    }
    return false;
}

/* AVCC 里是否出现 4 字节起始码（绝不允许）。 */
static BOOL HasStartCode(const UINT8 *p, UINTN n) {
    for (UINTN i = 0; i + 4 <= n; ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) return true;
    }
    return false;
}

/* 遍历 AVCC 的长度前缀，返回 NAL 个数（同时校验长度域自洽）。 */
static UINTN CountAvccNals(const UINT8 *p, UINTN n) {
    UINTN at = 0;
    UINTN count = 0;
    while (at + 4 <= n) {
        const UINT32 nalSize = LoadBE32(p + at);
        if (nalSize == 0 || at + 4 + nalSize > n) return 0;
        at += 4 + nalSize;
        ++count;
    }
    return at == n ? count : 0;
}

/* 把 `,sbf` 分片（可能多条消息）重组回完整 sbuf。返回字节数。 */
static UINTN ReassembleSbuf(UINTN firstIndex, UINTN messageCount, UINT8 *out, UINTN cap) {
    UINTN total = 0;
    for (UINTN i = 0; i < messageCount; ++i) {
        const Sent &slot = g_host.sent[firstIndex + i];
        Para par;
        if (!FindPara(slot.data, slot.len, kCCSbf, par)) continue;
        if (total + par.value.size > cap) return 0;
        memcpy(out + total, par.value.data, par.value.size);
        total += par.value.size;
    }
    return total;
}

/* ============================== 素材 ================================== */
/* H.264：SPS(7) / PPS(8) / IDR(5) / P(1)。 */
static const UINT8 kH264Sps[9] = {0x67, 0x42, 0x00, 0x1f, 0xE9, 0x01, 0x40, 0x7B, 0x20};
static const UINT8 kH264Pps[4] = {0x68, 0xCE, 0x3C, 0x80};
static const UINT8 kH264Idr[6] = {0x65, 0x88, 0x84, 0x00, 0x21, 0xFF};
static const UINT8 kH264P[5] = {0x41, 0x9A, 0x21, 0x6C, 0x80};

/* HEVC：VPS(32) / SPS(33) / PPS(34) / IDR_W_RADL(19)。 */
static const UINT8 kHevcVps[8] = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60};
static const UINT8 kHevcSps[20] = {0x42, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00,
                                   0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x5d, 0xac, 0x59, 0x80};
static const UINT8 kHevcPps[5] = {0x44, 0x01, 0xc1, 0x72, 0xb4};
static const UINT8 kHevcIdr[5] = {0x26, 0x01, 0xaf, 0x08, 0x40};

static const UINT8 kStartCode[4] = {0x00, 0x00, 0x00, 0x01};

/* 把若干 NAL（每段前加 4 字节起始码）拼成 Annex-B。 */
static UINTN AppendNal(UINT8 *out, UINTN at, UINTN cap, const UINT8 *nal, UINTN nalSize) {
    if (at + 4 + nalSize > cap) return at;
    memcpy(out + at, kStartCode, 4);
    memcpy(out + at + 4, nal, nalSize);
    return at + 4 + nalSize;
}

/* 造一段“大 IDR”（>25 KiB）：首字节 0x65，其余用非零且不含起始码的图案。 */
static UINTN MakeBigIdr(UINT8 *out, UINTN payloadSize) {
    UINTN at = 0;
    memcpy(out + at, kStartCode, 4);
    at += 4;
    out[at++] = 0x65;
    for (UINTN i = 0; i < payloadSize; ++i) out[at++] = UINT8(0x40 + (i & 0x3Fu));
    return at;
}

/* ============================== 测试主体 =============================== */
static UINT8 g_msg[65536];

int main() {
    static UINT8 annexb[256 * 1024];
    static UINT8 avcc[256 * 1024];
    static UINT8 sbuf[512 * 1024];
    static UINT8 tx[32768];
    static UINT8 reassembled[512 * 1024];
    static const UINT8 kPixelUUID[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    memset(&g_host, 0, sizeof g_host);
    VtParavirtConfig cfg;
    cfg.enable_hevc = true;
    cfg.max_sessions = 2;
    VtParavirtScratch scratch;
    scratch.annexb = annexb;
    scratch.annexb_cap = sizeof annexb;
    scratch.avcc = avcc;
    scratch.avcc_cap = sizeof avcc;
    scratch.sbuf = sbuf;
    scratch.sbuf_cap = sizeof sbuf;
    scratch.tx_msg = tx;
    scratch.tx_msg_cap = sizeof tx;

    const VtParavirtHostOps ops = MakeOps();
    VtParavirtCore core;
    core.Init(cfg, ops, nullptr, scratch);
    CHECK(core.Stats().encs_reqs == 0);
    /* v157: 每种参数集 4 槽（≈25 KiB）。对象由 VtParavirtService 的 IOMalloc() 承载，
     * 不是 IOKit 类内联成员，所以这里守的是堆块预算而不是 kalloc 的 16 KiB 类体上限。 */
    CHECK(sizeof(VtParavirtCore) <= 32768);

    /* ============================ 1. encs ============================== */
    (void)printf("[1] encs\n");
    UINTN len = MakeCapabilityRequest(g_msg, sizeof g_msg, kCCEncs, kUuidA, 0x11);
    CHECK(len > 0);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.sentCount, 1);
    {
        const Sent *sent = NextSent(kCCEncs, kFlagReply);
        CHECK(sent != nullptr);
        CHECK(sent && memcmp(sent->data + 0x10, kUuidA, 16) == 0);
        CHECK_EQ_INT(sent ? LoadBE64(sent->data + 0x20) : 0, 0x11);
        UINT32 ver = 0;
        CHECK(ParaU32(sent->data, sent->len, kCCVer, ver) && ver == 3);
        ByteSpan enc = {nullptr, 0};
        CHECK(SentPlist(sent, kCCEnc, enc));
        BplistReader reader(enc.data, enc.size);
        BplistRef list;
        UINTN count = 0;
        CHECK(reader.Ok() && reader.Root(list) && reader.Count(list, count) && count == 2);
        BplistRef first;
        CHECK(reader.ArrayItem(list, 0, first));
        INT64 codecType = 0;
        CHECK(reader.GetIntKey(first, "VTCodecType", codecType) &&
              UINT32(codecType) == kCCAvc1);
        const CHAR8 *name = nullptr;
        UINTN nameLen = 0;
        CHECK(reader.GetStringKey(first, "CMClassImplementationID", name, nameLen) &&
              nameLen > 0);
        BplistRef second;
        CHECK(reader.ArrayItem(list, 1, second));
        CHECK(reader.GetIntKey(second, "VTCodecType", codecType) &&
              UINT32(codecType) == kCCHvc1);
        INT64 rating = 0;
        CHECK(reader.GetIntKey(second, "VTRating", rating) && rating == 400);
    }
    CHECK_EQ_INT(core.Stats().encs_reqs, 1);

    /* enable_hevc=false 时只列 avc1。 */
    {
        VtParavirtConfig noHevc = cfg;
        noHevc.enable_hevc = false;
        VtParavirtCore avcOnly;
        avcOnly.Init(noHevc, ops, nullptr, scratch);
        ResetSent();
        len = MakeCapabilityRequest(g_msg, sizeof g_msg, kCCEncs, kUuidA, 0x12);
        avcOnly.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *sent = NextSent(kCCEncs, kFlagReply);
        ByteSpan enc = {nullptr, 0};
        BplistReader reader;
        BplistRef list;
        UINTN count = 0;
        CHECK(sent && SentPlist(sent, kCCEnc, enc));
        if (sent) {
            reader.Reset(enc.data, enc.size);
            CHECK(reader.Ok() && reader.Root(list) && reader.Count(list, count) && count == 1);
        }
        ResetSent();
        g_host.sentCount = 0;
        /* 同一实例上 +enc hvc1 必须被 -12908 拒（HEVC 关掉时）。 */
        len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidA, 0x13, kCCHvc1, nullptr);
        avcOnly.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *reply = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = 0;
        CHECK(reply && SentError(reply, error) && error == -12908);
    }

    /* ============================ 2. decs ============================== */
    (void)printf("[2] decs\n");
    ResetSent();
    len = MakeCapabilityRequest(g_msg, sizeof g_msg, kCCDecs, kUuidA, 0x21);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCDecs, kFlagReply);
        CHECK(sent != nullptr);
        UINT32 ver = 0;
        CHECK(sent && ParaU32(sent->data, sent->len, kCCVer, ver) && ver == 3);
        ByteSpan dec = {nullptr, 0};
        BplistReader reader;
        BplistRef list;
        UINTN count = 99;
        CHECK(sent && SentPlist(sent, kCCDec, dec));
        if (sent) {
            reader.Reset(dec.data, dec.size);
            CHECK(reader.Ok() && reader.Root(list) && reader.Count(list, count) && count == 0);
        }
    }
    CHECK_EQ_INT(core.Stats().decs_reqs, 1);

    /* ============================ 3. +enc ============================== */
    (void)printf("[3] +enc\n");
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidA, 0x31, kCCAvc1, nullptr);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = -1;
        UINT32 ver = 0;
        CHECK(sent && SentError(sent, error) && error == 0);
        CHECK(sent && ParaU32(sent->data, sent->len, kCCVer, ver) && ver == 3);
    }
    /* 未知 codec → -12908。 */
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidB, 0x32, FourCC("junk"), nullptr);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error == -12908);
    }
    /* 只有 `,cid`（VTHostEncoderID 字符串）时也能认出 hvc1。 */
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidB, 0x33, 0,
                             "com.unixnu.videoencoder.iris.hevc");
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error == 0);
    }
    /* 释放 UuidB，避免占用并发名额（-enc 不等应答）。 */
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCMinusEnc, kUuidB, 0x34);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.sentCount, 0);   /* -enc 不等应答 */

    /* ============================ 4. eset ============================== */
    (void)printf("[4] eset\n");
    struct EsetCase {
        const CHAR8  *key;
        TestValueKind kind;
        INT64         value;
        INT32         expectError;
    };
    const EsetCase esetCases[] = {
        {"AverageBitRate", kValueInt, 8000000, 0},
        {"ExpectedFrameRate", kValueReal, INT64(0x403E000000000000ull), 0},   /* 30.0 */
        {"MaxKeyFrameInterval", kValueInt, 60, 0},
        {"AllowFrameReordering", kValueBool, 1, -12900},
        {"AllowFrameReordering", kValueBool, 0, 0},
        {"ProfileLevel", kValueInt, 0x64001F, 0},
        {"RealTime", kValueBool, 1, 0},
        /* v158：esup 里列出这 3 个键之后 VT 就会真的下发它们，必须全部回 0 ——
         * 尤其 BaseLayerFrameRateFraction 是 real 0.5（PlistNumberAt 解出 0，但不是错误）。 */
        {"MaxKeyFrameIntervalDuration", kValueInt, 2, 0},
        {"MaxKeyFrameIntervalDuration", kValueReal, INT64(0x4000000000000000ull), 0},  /* 2.0 */
        {"BaseLayerFrameRateFraction", kValueReal, INT64(0x3FE0000000000000ull), 0},   /* 0.5 */
        {"SomeFutureProperty", kValueInt, 3, 0},
    };
    UINT64 esetReq = 0x40;
    for (UINTN i = 0; i < sizeof(esetCases) / sizeof(esetCases[0]); ++i) {
        ResetSent();
        len = MakeEsetRequest(g_msg, sizeof g_msg, kUuidA, esetReq++, esetCases[i].key,
                              esetCases[i].kind, esetCases[i].value);
        CHECK(len > 0);
        core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *sent = NextSent(kCCEset, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error));
        CHECK_EQ_INT(error, esetCases[i].expectError);
    }

    /* RealTime 收到非数值（CFString）必须回 kVTParameterErr=-12902，不能当 catch-all 放行。 */
    ResetSent();
    len = MakeEsetStringRequest(g_msg, sizeof g_msg, kUuidA, 0x48, "RealTime", "yes");
    CHECK(len > 0);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCEset, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error));
        CHECK_EQ_INT(error, -12902);
    }

    /* ============================ 5. ecop/esup ========================= */
    (void)printf("[5] ecop/esup\n");
    ResetSent();
    len = MakeEcopRequest(g_msg, sizeof g_msg, kUuidA, 0x50, "UsingHardwareAcceleratedVideoEncoder");
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCEcoP, kFlagReply);
        INT32 error = -1;
        ByteSpan val = {nullptr, 0};
        BplistRef root;
        BplistReader reader;
        BOOL flag = false;
        CHECK(sent && SentError(sent, error) && error == 0);
        CHECK(sent && SentPlist(sent, kCCVal, val));
        if (sent) {
            reader.Reset(val.data, val.size);
            CHECK(reader.Ok() && reader.Root(root) && reader.GetBool(root, flag) && flag);
        }
    }
    /* v158：RealTime 走 set → ecop 往返（eset 阶段已把它置 true）。 */
    ResetSent();
    len = MakeEcopRequest(g_msg, sizeof g_msg, kUuidA, 0x53, "RealTime");
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCEcoP, kFlagReply);
        INT32 error = -1;
        ByteSpan val = {nullptr, 0};
        BplistReader reader;
        BplistRef root;
        BOOL flag = false;
        CHECK(sent && SentError(sent, error) && error == 0);
        CHECK(sent && SentPlist(sent, kCCVal, val));
        if (sent) {
            reader.Reset(val.data, val.size);
            CHECK(reader.Ok() && reader.Root(root) && reader.GetBool(root, flag) && flag);
        }
    }
    ResetSent();
    len = MakeEcopRequest(g_msg, sizeof g_msg, kUuidA, 0x51, "NoSuchProperty");
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCEcoP, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error == -12900);
        ByteSpan val = {nullptr, 0};
        CHECK(sent && !SentPlist(sent, kCCVal, val));
    }
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEsup, kUuidA, 0x52);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCEsup, kFlagReply);
        INT32 error = -1;
        ByteSpan sup = {nullptr, 0};
        BplistReader reader;
        BplistRef root;
        BplistRef attribute;
        const CHAR8 *text = nullptr;
        UINTN textLen = 0;
        CHECK(sent && SentError(sent, error) && error == 0);
        CHECK(sent && SentPlist(sent, kCCSup, sup));
        if (sent) {
            reader.Reset(sup.data, sup.size);
            CHECK(reader.Ok() && reader.Root(root));
            CHECK(reader.DictFind(root, "UsingHardwareAcceleratedVideoEncoder", attribute));
            CHECK(reader.GetStringKey(attribute, "PropertyType", text, textLen) && textLen == 7);
            CHECK(reader.GetStringKey(attribute, "ReadWriteStatus", text, textLen) && textLen == 8);
            /* v158：esup 必须**完整**列出 10 个键 —— 21H461 的
             * `_vtCompressionSessionIsPropertyHandledByVideoEncoder` 只做
             * CFDictionaryContainsKey：漏掉的键会被客户端直接拦回 -12900，
             * 根本不会发 eset 到 host（这是 RealTime/ProfileLevel 等不生效的根因）。 */
            struct SupCase {
                const CHAR8 *name;
                const CHAR8 *type;
                const CHAR8 *status;
                UINTN        typeLen;
                UINTN        statusLen;
            };
            const SupCase supCases[10] = {
                {"UsingHardwareAcceleratedVideoEncoder", "Boolean", "ReadOnly", 7, 8},
                {"RealTime", "Boolean", "ReadWrite", 7, 9},
                {"ProfileLevel", "String", "ReadWrite", 6, 9},
                {"AllowFrameReordering", "Boolean", "ReadWrite", 7, 9},
                {"BaseLayerFrameRateFraction", "Number", "ReadWrite", 6, 9},
                {"AverageBitRate", "Number", "ReadWrite", 6, 9},
                {"ExpectedFrameRate", "Number", "ReadWrite", 6, 9},
                {"MaxKeyFrameInterval", "Number", "ReadWrite", 6, 9},
                {"MaxKeyFrameIntervalDuration", "Number", "ReadWrite", 6, 9},
                {"MaxFrameDelayCount", "Number", "ReadWrite", 6, 9},
            };
            UINTN supCount = 0;
            CHECK(reader.Count(root, supCount) && supCount == 10);
            for (UINT32 i = 0; i < 10; ++i) {
                BplistRef entry;
                CHECK(reader.DictFind(root, supCases[i].name, entry));
                const CHAR8 *typeText = nullptr;
                UINTN gotTypeLen = 0;
                CHECK(reader.GetStringKey(entry, "PropertyType", typeText, gotTypeLen) &&
                      gotTypeLen == supCases[i].typeLen &&
                      memcmp(typeText, supCases[i].type, gotTypeLen) == 0);
                const CHAR8 *statusText = nullptr;
                UINTN gotStatusLen = 0;
                CHECK(reader.GetStringKey(entry, "ReadWriteStatus", statusText, gotStatusLen) &&
                      gotStatusLen == supCases[i].statusLen &&
                      memcmp(statusText, supCases[i].status, gotStatusLen) == 0);
            }
        }
    }

    /* ============================ 6. esta ============================== */
    (void)printf("[6] esta\n");
    ResetSent();
    len = MakeEstaRequest(g_msg, sizeof g_msg, kUuidA, 0x60, 1920, 1080);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.encOpenCalls, 1);
    CHECK_EQ_INT(g_host.openCodec, kCCAvc1);
    CHECK_EQ_INT(g_host.openWidth, 1920);
    CHECK_EQ_INT(g_host.openHeight, 1080);
    CHECK_EQ_INT(g_host.openFps, 30);
    CHECK_EQ_INT(g_host.openBitrate, 8000000);
    CHECK_EQ_INT(g_host.openIdrPeriod, 60);
    CHECK_EQ_INT(g_host.openPframes, 59);
    CHECK_EQ_INT(g_host.sentCount, 2);   /* Epba 先，esta 应答后 */
    {
        const Sent *epba = NextSent(kCCEpba, kFlagHostRequest);
        CHECK(epba != nullptr);
        ByteSpan pba = {nullptr, 0};
        BplistReader reader;
        BplistRef root;
        INT64 width = 0;
        CHECK(epba && SentPlist(epba, kCCPba, pba));
        if (epba) {
            reader.Reset(pba.data, pba.size);
            CHECK(reader.Ok() && reader.Root(root));
            CHECK(reader.GetIntKey(root, "Width", width) && width == 1920);
            CHECK(reader.GetIntKey(root, "Height", width) && width == 1080);
            CHECK(reader.GetIntKey(root, "BytesPerRowAlignment", width) && width == 64);
            CHECK(reader.GetIntKey(root, "PlaneAlignment", width) && width == 64);
            BplistRef formats;
            BplistRef format;
            CHECK(reader.DictFind(root, "PixelFormatType", formats));
            UINTN formatCount = 0;
            CHECK(reader.Count(formats, formatCount) && formatCount == 2);
            CHECK(reader.ArrayItem(formats, 0, format));
            INT64 fourcc = 0;
            CHECK(reader.GetInt(format, fourcc) && UINT32(fourcc) == kCC420v);
            /* v158：420f 也要声明，否则 Safari Canvas 的 VideoFrame（420f）会触发
             * RTCVideoEncoderH264 拆毁重建整个压缩会话。 */
            CHECK(reader.ArrayItem(formats, 1, format));
            CHECK(reader.GetInt(format, fourcc) && UINT32(fourcc) == kCC420f);
        }
        const Sent *status = NextSent(kCCEsta, kFlagReply);
        INT32 error = -1;
        CHECK(status && SentError(status, error) && error == 0);
    }
    CHECK_EQ_INT(core.Stats().sessions_active, 1);
    CHECK_EQ_INT(core.ActiveSessions(), 1);

    /* ============================ 7. efrm IDR ========================== */
    (void)printf("[7] efrm H.264 IDR\n");
    UINTN annexbLen = 0;
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kH264Sps, sizeof kH264Sps);
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kH264Pps, sizeof kH264Pps);
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kH264Idr, sizeof kH264Idr);
    g_host.feedAnnexB = annexb;
    g_host.feedLen = UINT32(annexbLen);
    g_host.feedIdr = true;
    g_host.encodeStatus = 0;
    ResetSent();
    const CMTimeValue pts1 = MakeCMTime(1, 30, 1);
    const CMTimeValue dur1 = MakeCMTime(1, 30, 1);
    len = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidA, 0x70, 100, pts1, dur1, kPixelUUID, false, false);
    core.HandleGuestMessage(g_msg, UINT32(len), (const UINT32[]){55}, 1);
    {
        const Sent *reply = NextSent(kCCEfrm, kFlagReply);
        INT32 error = -1;
        UINT32 inf = 0;
        CHECK(reply && SentError(reply, error) && error == 0);
        CHECK(reply && ParaU32(reply->data, reply->len, kCCInf, inf) && inf == 1);
    }
    CHECK_EQ_INT(g_host.encodeCalls, 1);
    CHECK_EQ_INT(g_host.lastHwSlot, 7);
    CHECK_EQ_INT(g_host.lastTs, 33333);   /* 1/30 s → µs */
    CHECK(g_host.lastForceKey);           /* 首帧强制 IDR */
    CHECK_EQ_INT(g_host.lastSurfaceId, 55);
    CHECK_EQ_INT(g_host.mapCalls, 1);
    CHECK_EQ_INT(g_host.unmapCalls, 1);
    {
        const Sent *efds = NextSent(kCCEfds, kFlagHostRequest);
        CHECK(efds != nullptr);
        INT32 code = 0;
        INT32 wdt = 0;
        INT32 hgt = 0;
        ByteSpan ext = {nullptr, 0};
        if (efds) {
            CHECK(ParaS32(efds->data, efds->len, kCCCod, code) && UINT32(code) == kCCAvc1);
            CHECK(ParaS32(efds->data, efds->len, kCCWdt, wdt) && wdt == 1920);
            CHECK(ParaS32(efds->data, efds->len, kCCHgt, hgt) && hgt == 1080);
            CHECK(SentPlist(efds, kCCExt, ext));
        }
        BplistReader reader;
        BplistRef root;
        BplistRef atoms;
        ByteSpan record = {nullptr, 0};
        if (efds) {
            reader.Reset(ext.data, ext.size);
            CHECK(reader.Ok() && reader.Root(root));
            CHECK(reader.DictFind(root, "SampleDescriptionExtensionAtoms", atoms));
            BplistRef recordRef;
            recordRef.offset = 0;
            recordRef.kind = kBplistUnknown;
            CHECK(reader.DictFind(atoms, "avcC", recordRef));
            CHECK(reader.GetData(recordRef, record));
            /* avcC：version / profile / compat / level / 0xFF / numSPS / len / SPS / numPPS / len / PPS */
            CHECK_EQ_INT(record.size, 11 + sizeof kH264Sps + sizeof kH264Pps);
            if (record.size == 11 + sizeof kH264Sps + sizeof kH264Pps) {
                CHECK_EQ_INT(record.data[0], 1);
                CHECK_EQ_INT(record.data[1], kH264Sps[1]);
                CHECK_EQ_INT(record.data[2], kH264Sps[2]);
                CHECK_EQ_INT(record.data[3], kH264Sps[3]);
                CHECK_EQ_INT(record.data[4], 0xFF);   /* lengthSizeMinusOne = 3 */
                CHECK_EQ_INT(record.data[5], 0xE1);
                CHECK_EQ_INT(LoadBE16(record.data + 6), sizeof kH264Sps);
                CHECK(memcmp(record.data + 8, kH264Sps, sizeof kH264Sps) == 0);
                CHECK_EQ_INT(record.data[8 + sizeof kH264Sps], 1);
                CHECK_EQ_INT(LoadBE16(record.data + 9 + sizeof kH264Sps), sizeof kH264Pps);
                CHECK(memcmp(record.data + 11 + sizeof kH264Sps, kH264Pps, sizeof kH264Pps) == 0);
            }
        }
    }
    CHECK_EQ_INT(core.Stats().efds_sent, 1);
    {
        const Sent *emt = NextSent(kCCEemt, kFlagHostRequest);
        CHECK(emt != nullptr);
        if (emt) {
            INT64 frame = 0;
            INT32 error = -1;
            UINT32 efl = 0;
            UINT8 uui[16];
            CHECK(ParaS64(emt->data, emt->len, kCCFrm, frame) && frame == 100);
            CHECK(ParaS32(emt->data, emt->len, kCCErr, error) && error == 0);
            CHECK(ParaU32(emt->data, emt->len, kCCEfl, efl) && efl == 1);
            CHECK(ParaUUID(emt->data, emt->len, kCCUui, uui));
            CHECK(memcmp(uui, kPixelUUID, 16) == 0);
            /* v158：同一 UUID 还要以 `,ui+` / `=ui+`（16*count 字节 UUID 数组）出现。 */
            ByteSpan uuidArray = {nullptr, 0};
            CHECK(ParaBytes(emt->data, emt->len, kCCUiPlus, kCCTypeUiPlus, uuidArray));
            CHECK(uuidArray.size == 16 && memcmp(uuidArray.data, kPixelUUID, 16) == 0);

            /* ,sbf 是 =sbf（不是 plist）：用 FindPara + 类型校验。 */
            Para para;
            CHECK(SentPara(emt, kCCSbf, para) && para.type == kTypeSbf);
            if (para.type == kTypeSbf) {
                AtomSpan sbufBody;
                CHECK(AtomFind(para.value.data, para.value.size, kCCSbuf, sbufBody));
                AtomSpan sdat;
                CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSdat, sdat));
                CHECK(sdat.size > 0);
                CHECK(!HasStartCode(sdat.data, sdat.size));
                CHECK_EQ_INT(CountAvccNals(sdat.data, sdat.size), 1);
                CHECK_EQ_INT(LoadBE32(sdat.data), sizeof kH264Idr);
                CHECK(memcmp(sdat.data + 4, kH264Idr, sizeof kH264Idr) == 0);
                AtomSpan ssiz;
                CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSsiz, ssiz));
                CHECK(ssiz.size == 4 && LoadLE32(ssiz.data) == sdat.size);
                /* 关键帧：sary 里不得有 NotSync，DependsOnOthers = false。 */
                AtomSpan sary;
                CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSary, sary));
                AtomSpan aray;
                CHECK(AtomFind(sary.data, sary.size, kCCAray, aray));
                AtomSpan dict;
                CHECK(AtomFind(aray.data, aray.size, kCCDict, dict));
                BOOL sawDepends = false;
                UINTN at = 0;
                BOOL sawNotSync = false;
                while (at + 8 <= dict.size) {
                    const UINT32 atomSize = LoadBE32(dict.data + at);
                    const UINT32 atomType = LoadBE32(dict.data + at + 4);
                    if (atomSize < 8 || at + atomSize > dict.size) break;
                    const AtomSpan body = {dict.data + at + 8, atomSize - 8};
                    if (atomType == kCCKeyv) {
                        AtomSpan strk;
                        if (AtomFind(body.data, body.size, kCCStrk, strk)) {
                            BplistReader nameReader;
                            BplistRef nameRoot;
                            const CHAR8 *text = nullptr;
                            UINTN textLen = 0;
                            nameReader.Reset(strk.data, strk.size);
                            if (nameReader.Ok() && nameReader.Root(nameRoot) &&
                                nameReader.GetString(nameRoot, text, textLen)) {
                                if (textLen == 7 && memcmp(text, "NotSync", 7) == 0) sawNotSync = true;
                                if (textLen == 15 && memcmp(text, "DependsOnOthers", 15) == 0) {
                                    AtomSpan bulv;
                                    BplistReader boolReader;
                                    BplistRef boolRoot;
                                    BOOL value = true;
                                    if (AtomFind(body.data, body.size, kCCBulv, bulv)) {
                                        boolReader.Reset(bulv.data, bulv.size);
                                        if (boolReader.Ok() && boolReader.Root(boolRoot) &&
                                            boolReader.GetBool(boolRoot, value) && !value) {
                                            sawDepends = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    at += atomSize;
                }
                CHECK(!sawNotSync);
                CHECK(sawDepends);
            }
        }
    }
    CHECK_EQ_INT(core.Stats().frames_emitted, 1);
    CHECK_EQ_INT(core.Stats().frames_received, 1);

    /* v158：guest 对 Eemt 的应答必须被单独计数（eemt_rep）——Eemt 是 host→guest 的唯一
     * 异步数据通道，“有没有被接住”是码流到底进没进解码器的直接证据。 */
    {
        const UINT32 before = core.Stats().eemt_replies;
        CHECK_EQ_INT(before, 0);
        AtomWriter writer(g_msg, sizeof g_msg);
        CHECK(writer.Header(kCCEemt, kFlagGuestReply, kUuidA, 0x70));
        CHECK(writer.ParaS32(kCCErr, 0));
        core.HandleGuestMessage(g_msg, UINT32(writer.Size()), nullptr, 0);
        CHECK_EQ_INT(core.Stats().eemt_replies, before + 1);
        /* 非 Eemt 的 guest 应答不计数。 */
        AtomWriter other(g_msg, sizeof g_msg);
        CHECK(other.Header(kCCEfds, kFlagGuestReply, kUuidA, 0x71));
        CHECK(other.ParaS32(kCCErr, 0));
        core.HandleGuestMessage(g_msg, UINT32(other.Size()), nullptr, 0);
        CHECK_EQ_INT(core.Stats().eemt_replies, before + 1);
        /* 非零 ,err 的 Eemt 应答同样算“应答到达”（诊断看的是到达率）。 */
        AtomWriter failed(g_msg, sizeof g_msg);
        CHECK(failed.Header(kCCEemt, kFlagGuestReply, kUuidA, 0x72));
        CHECK(failed.ParaS32(kCCErr, -12911));
        core.HandleGuestMessage(g_msg, UINT32(failed.Size()), nullptr, 0);
        CHECK_EQ_INT(core.Stats().eemt_replies, before + 2);
    }

    /* ============================ 8. efrm P 帧 ========================= */
    (void)printf("[8] efrm P frame\n");
    ResetSent();
    annexbLen = AppendNal(annexb, 0, sizeof annexb, kH264P, sizeof kH264P);
    g_host.feedLen = UINT32(annexbLen);
    g_host.feedIdr = false;
    len = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidA, 0x71, 101, MakeCMTime(2, 30, 1), dur1,
                          kPixelUUID, false, false);
    core.HandleGuestMessage(g_msg, UINT32(len), (const UINT32[]){56}, 1);
    {
        const Sent *reply = NextSent(kCCEfrm, kFlagReply);
        INT32 error = -1;
        CHECK(reply && SentError(reply, error) && error == 0);
    }
    {
        const Sent *emt = NextSent(kCCEemt, kFlagHostRequest);
        CHECK(emt != nullptr);
        if (emt) {
            Para para;
            CHECK(SentPara(emt, kCCSbf, para));
            AtomSpan sbufBody;
            AtomSpan sdat;
            if (para.type == kTypeSbf) {
                CHECK(AtomFind(para.value.data, para.value.size, kCCSbuf, sbufBody));
                CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSdat, sdat));
                CHECK(!HasStartCode(sdat.data, sdat.size));
                CHECK_EQ_INT(LoadBE32(sdat.data), sizeof kH264P);
                AtomSpan sary;
                AtomSpan aray;
                AtomSpan dict;
                CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSary, sary));
                CHECK(AtomFind(sary.data, sary.size, kCCAray, aray));
                CHECK(AtomFind(aray.data, aray.size, kCCDict, dict));
                AtomSpan strk;
                CHECK(AtomFind(dict.data, dict.size, kCCKeyv, strk));
                BOOL sawNotSync = false;
                BOOL sawNotSyncTrue = false;
                UINTN at = 0;
                while (at + 8 <= dict.size) {
                    const UINT32 atomSize = LoadBE32(dict.data + at);
                    const UINT32 atomType = LoadBE32(dict.data + at + 4);
                    if (atomSize < 8 || at + atomSize > dict.size) break;
                    const AtomSpan body = {dict.data + at + 8, atomSize - 8};
                    if (atomType == kCCKeyv) {
                        AtomSpan nameAtom;
                        if (AtomFind(body.data, body.size, kCCStrk, nameAtom)) {
                            BplistReader nameReader;
                            BplistRef nameRoot;
                            const CHAR8 *text = nullptr;
                            UINTN textLen = 0;
                            nameReader.Reset(nameAtom.data, nameAtom.size);
                            if (nameReader.Ok() && nameReader.Root(nameRoot) &&
                                nameReader.GetString(nameRoot, text, textLen) && textLen == 7 &&
                                memcmp(text, "NotSync", 7) == 0) {
                                AtomSpan bulv;
                                BplistReader boolReader;
                                BplistRef boolRoot;
                                BOOL value = false;
                                if (AtomFind(body.data, body.size, kCCBulv, bulv)) {
                                    boolReader.Reset(bulv.data, bulv.size);
                                    if (boolReader.Ok() && boolReader.Root(boolRoot) &&
                                        boolReader.GetBool(boolRoot, value) && value) {
                                        sawNotSyncTrue = true;
                                    }
                                }
                                sawNotSync = true;
                            }
                        }
                    }
                    at += atomSize;
                }
                CHECK(sawNotSync);
                CHECK(sawNotSyncTrue);
            }
        }
    }
    CHECK_EQ_INT(core.Stats().efds_sent, 1);   /* P 帧不重发 Efds */
    CHECK_EQ_INT(core.Stats().frames_emitted, 2);

    /* ==================== 9. efrm 超大帧（>25 KiB，分片） ================= */
    (void)printf("[9] efrm big frame fragmentation\n");
    ResetSent();
    g_host.feedLen = UINT32(MakeBigIdr(annexb, 30000));
    g_host.feedIdr = true;
    len = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidA, 0x72, 102, MakeCMTime(3, 30, 1), dur1,
                          kPixelUUID, true, true);
    const UINT32 fragBase = g_host.sentCount;
    core.HandleGuestMessage(g_msg, UINT32(len), (const UINT32[]){57}, 1);
    {
        const Sent *reply = NextSent(kCCEfrm, kFlagReply);
        INT32 error = -1;
        CHECK(reply && SentError(reply, error) && error == 0);
    }
    CHECK(g_host.lastForceKey);   /* ,fpr ForceKeyFrame=true */
    /* Efds：参数集没变，但本帧是 IDR 且 ps 未变 → 不重发。 */
    UINT32 emtCount = 0;
    for (UINT32 i = 0; i < g_host.sentCount; ++i) {
        VtpvHeader header;
        if (!ParseVtpvHeader(g_host.sent[i].data, g_host.sent[i].len, header)) continue;
        if (header.type == kCCEemt) ++emtCount;
    }
    CHECK(emtCount >= 2);
    {
        const Sent *first = NextSent(kCCEemt, kFlagFragment);
        CHECK(first->len <= kMaxSingleMsgBytes);
    }
    {
        /* 末片必须是 kFlagHostRequest（带 requestId），中间片都是 0x10。 */
        UINT32 lastIndex = 0;
        for (UINT32 i = 0; i < g_host.sentCount; ++i) {
            VtpvHeader header;
            if (!ParseVtpvHeader(g_host.sent[i].data, g_host.sent[i].len, header)) continue;
            if (header.type == kCCEemt) lastIndex = i;
        }
        VtpvHeader lastHeader;
        CHECK(ParseVtpvHeader(g_host.sent[lastIndex].data, g_host.sent[lastIndex].len, lastHeader));
        CHECK_EQ_INT(lastHeader.flags, kFlagHostRequest);
        VtpvHeader firstHeader;
        CHECK(ParseVtpvHeader(g_host.sent[fragBase + 1].data, g_host.sent[fragBase + 1].len,
                              firstHeader));
        CHECK_EQ_INT(firstHeader.flags, kFlagFragment);
        /* 重组并逐字节校验。 */
        UINTN messageCount = 0;
        UINT32 startIndex = 0;
        for (UINT32 i = 0; i < g_host.sentCount; ++i) {
            VtpvHeader header;
            if (!ParseVtpvHeader(g_host.sent[i].data, g_host.sent[i].len, header)) continue;
            if (header.type == kCCEemt) {
                if (messageCount == 0) startIndex = i;
                ++messageCount;
            }
        }
        const UINTN total = ReassembleSbuf(startIndex, messageCount, reassembled, sizeof reassembled);
        CHECK(total > 25000);
        AtomSpan sbufBody;
        AtomSpan sdat;
        CHECK(AtomFind(reassembled, total, kCCSbuf, sbufBody));
        CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSdat, sdat));
        CHECK(!HasStartCode(sdat.data, sdat.size));
        CHECK_EQ_INT(LoadBE32(sdat.data), 30001);
        CHECK_EQ_INT(CountAvccNals(sdat.data, sdat.size), 1);
    }
    CHECK_EQ_INT(core.Stats().frames_emitted, 3);

    /* ============================ 10. HEVC 会话 ======================== */
    (void)printf("[10] HEVC session\n");
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidC, 0xA0, kCCHvc1, nullptr);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = -1;
        CHECK(sent && SentError(sent, error) && error == 0);
    }
    len = MakeEstaRequest(g_msg, sizeof g_msg, kUuidC, 0xA1, 1280, 720);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.openCodec, kCCHvc1);
    CHECK_EQ_INT(g_host.openWidth, 1280);
    CHECK_EQ_INT(g_host.openHeight, 720);
    {
        const Sent *epba = NextSent(kCCEpba, kFlagHostRequest);
        const Sent *status = NextSent(kCCEsta, kFlagReply);
        INT32 error = -1;
        CHECK(epba != nullptr);
        CHECK(status && SentError(status, error) && error == 0);
    }
    ResetSent();
    annexbLen = 0;
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kHevcVps, sizeof kHevcVps);
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kHevcSps, sizeof kHevcSps);
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kHevcPps, sizeof kHevcPps);
    annexbLen = AppendNal(annexb, annexbLen, sizeof annexb, kHevcIdr, sizeof kHevcIdr);
    g_host.feedAnnexB = annexb;
    g_host.feedLen = UINT32(annexbLen);
    g_host.feedIdr = true;
    len = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidC, 0xA2, 1, MakeCMTime(0, 30, 1), dur1,
                          kPixelUUID, false, false);
    core.HandleGuestMessage(g_msg, UINT32(len), (const UINT32[]){77}, 1);
    {
        const Sent *reply = NextSent(kCCEfrm, kFlagReply);
        INT32 error = -1;
        CHECK(reply && SentError(reply, error) && error == 0);
    }
    {
        const Sent *efds = NextSent(kCCEfds, kFlagHostRequest);
        CHECK(efds != nullptr);
        INT32 code = 0;
        ByteSpan ext = {nullptr, 0};
        CHECK(efds && ParaS32(efds->data, efds->len, kCCCod, code) && UINT32(code) == kCCHvc1);
        CHECK(efds && SentPlist(efds, kCCExt, ext));
        BplistReader reader;
        BplistRef root;
        BplistRef atoms;
        ByteSpan record = {nullptr, 0};
        if (efds) {
            reader.Reset(ext.data, ext.size);
            CHECK(reader.Ok() && reader.Root(root));
            CHECK(reader.DictFind(root, "SampleDescriptionExtensionAtoms", atoms));
            BplistRef recordRef;
            recordRef.offset = 0;
            recordRef.kind = kBplistUnknown;
            CHECK(reader.DictFind(atoms, "hvcC", recordRef));
            CHECK(reader.GetData(recordRef, record));
            const UINTN expected = 23 + 15 + sizeof kHevcVps + sizeof kHevcSps + sizeof kHevcPps;
            CHECK_EQ_INT(record.size, expected);
            if (record.size == expected) {
                CHECK_EQ_INT(record.data[0], 1);              /* configurationVersion */
                CHECK_EQ_INT(record.data[22], 3);             /* numOfArrays */
                CHECK_EQ_INT(record.data[23], 0x80 | 32);     /* VPS */
                CHECK_EQ_INT(record.data[24], 0);
                CHECK_EQ_INT(record.data[25], 1);
                const UINTN vpsLen = LoadBE16(record.data + 26);
                CHECK_EQ_INT(vpsLen, sizeof kHevcVps);
                CHECK(memcmp(record.data + 28, kHevcVps, sizeof kHevcVps) == 0);
                const UINTN spsAt = 28 + vpsLen;
                CHECK_EQ_INT(record.data[spsAt], 0x80 | 33);
                const UINTN spsLen = LoadBE16(record.data + spsAt + 3);
                CHECK_EQ_INT(spsLen, sizeof kHevcSps);
                CHECK(memcmp(record.data + spsAt + 5, kHevcSps, sizeof kHevcSps) == 0);
                const UINTN ppsAt = spsAt + 5 + spsLen;
                CHECK_EQ_INT(record.data[ppsAt], 0x80 | 34);
                const UINTN ppsLen = LoadBE16(record.data + ppsAt + 3);
                CHECK_EQ_INT(ppsLen, sizeof kHevcPps);
                CHECK(memcmp(record.data + ppsAt + 5, kHevcPps, sizeof kHevcPps) == 0);
            }
        }
    }
    {
        const Sent *emt = NextSent(kCCEemt, kFlagHostRequest);
        CHECK(emt != nullptr);
        if (emt) {
            Para para;
            CHECK(SentPara(emt, kCCSbf, para));
            AtomSpan sbufBody;
            AtomSpan sdat;
            AtomSpan codc;
            CHECK(AtomFind(para.value.data, para.value.size, kCCSbuf, sbufBody));
            CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCSdat, sdat));
            CHECK(!HasStartCode(sdat.data, sdat.size));
            CHECK_EQ_INT(LoadBE32(sdat.data), sizeof kHevcIdr);
            CHECK(memcmp(sdat.data + 4, kHevcIdr, sizeof kHevcIdr) == 0);
            AtomSpan fdsc;
            CHECK(AtomFind(sbufBody.data, sbufBody.size, kCCFdsc, fdsc));
            CHECK(AtomFind(fdsc.data, fdsc.size, kCCCodc, codc));
            CHECK(codc.size == 4 && LoadLE32(codc.data) == kCCHvc1);
        }
    }

    /* ============================ 11. ecfr / einv ====================== */
    (void)printf("[11] ecfr/einv\n");
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEcfr, kUuidA, 0xB0);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.encFlushCalls, 1);
    {
        const Sent *sent = NextSent(kCCEcfr, kFlagReply);
        INT32 error = -1;
        CHECK(sent && SentError(sent, error) && error == 0);
    }
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEinv, kUuidA, 0xB1);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.encCloseCalls, 1);
    {
        const Sent *sent = NextSent(kCCEinv, kFlagReply);
        INT32 error = -1;
        CHECK(sent && SentError(sent, error) && error == 0);
    }
    CHECK_EQ_INT(core.Stats().sessions_active, 1);   /* 只剩 HEVC 会话 */
    /* einv 之后 efrm 必须回 -12903（会话已失效）。 */
    ResetSent();
    len = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidA, 0xB2, 200, pts1, dur1, kPixelUUID, false, false);
    core.HandleGuestMessage(g_msg, UINT32(len), (const UINT32[]){58}, 1);
    {
        const Sent *sent = NextSent(kCCEfrm, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error != 0);
        UINT32 inf = 0;
        CHECK(sent && ParaU32(sent->data, sent->len, kCCInf, inf) && inf == 1);
    }

    /* ============================ 12. -enc ============================= */
    (void)printf("[12] -enc\n");
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCMinusEnc, kUuidA, 0xC0);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.sentCount, 0);   /* 不等应答 */
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidA, 0xC1, kCCAvc1, nullptr);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = -1;
        CHECK(sent && SentError(sent, error) && error == 0);   /* 槽位可复用 */
    }

    /* ================== 13. 并发双会话 / 满槽 / Bye! 清理 ================= */
    (void)printf("[13] concurrency / full slots / Bye!\n");
    /* 当前：UuidA + UuidC 占 2 槽 = max_sessions 上限。 */
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidD, 0xD0, kCCAvc1, nullptr);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error == -12904);   /* kVTAllocationFailedErr */
    }
    /* 关掉 HEVC 会话，两个会话都应能同时 esta。 */
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCMinusEnc, kUuidC, 0xD1);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCMinusEnc, kUuidA, 0xD2);
    core.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);

    VtParavirtConfig cfg4 = cfg;
    cfg4.max_sessions = 4;
    VtParavirtCore wide;
    wide.Init(cfg4, ops, nullptr, scratch);
    const UINT8 *uuids[5] = {kUuidA, kUuidB, kUuidC, kUuidD, kUuidE};
    for (UINT32 i = 0; i < 5; ++i) {
        ResetSent();
        len = MakePlusEncRequest(g_msg, sizeof g_msg, uuids[i], 0xD3 + i, kCCAvc1, nullptr);
        wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error));
        CHECK_EQ_INT(error, i < kMaxEncSessions ? 0 : -12904);
    }
    /* 全部 esta → 4 次 enc_open、4 条 Epba + 4 条状态。 */
    const UINT32 opensBefore = g_host.encOpenCalls;
    const UINT32 closesBefore = g_host.encCloseCalls;
    for (UINT32 i = 0; i < kMaxEncSessions; ++i) {
        ResetSent();
        len = MakeEstaRequest(g_msg, sizeof g_msg, uuids[i], 0xE0 + i, 640, 480);
        wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *epba = NextSent(kCCEpba, kFlagHostRequest);
        const Sent *status = NextSent(kCCEsta, kFlagReply);
        INT32 error = -1;
        CHECK(epba != nullptr);
        CHECK(status && SentError(status, error) && error == 0);
    }
    CHECK_EQ_INT(g_host.encOpenCalls - opensBefore, kMaxEncSessions);
    CHECK_EQ_INT(wide.ActiveSessions(), kMaxEncSessions);
    /* Bye! → 强制清理全部硬件会话（enc_close 次数 == 打开次数）。 */
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCBye, kUuidA, 0xE4);
    wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    CHECK_EQ_INT(g_host.encCloseCalls - closesBefore, kMaxEncSessions);
    CHECK_EQ_INT(wide.ActiveSessions(), 0);
    CHECK_EQ_INT(wide.Stats().sessions_active, 0);
    CHECK_EQ_INT(g_host.sentCount, 0);   /* Bye! 不回包 */
    /* 清理后槽位全部可再用。 */
    ResetSent();
    len = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidE, 0xE5, kCCAvc1, nullptr);
    wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(kCCPlusEnc, kFlagReply);
        INT32 error = -1;
        CHECK(sent && SentError(sent, error) && error == 0);
    }

    /* ======================= 14. 未知消息 / 坏输入 ======================== */
    (void)printf("[14] unknown / malformed\n");
    ResetSent();
    len = MakeUUIDRequest(g_msg, sizeof g_msg, FourCC("TEem"), kUuidE, 0xF0);
    wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
    {
        const Sent *sent = NextSent(FourCC("TEem"), kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error == -12908);
    }
    /* guest 的应答（flags 8）一律不回包。 */
    ResetSent();
    {
        AtomWriter writer(g_msg, sizeof g_msg);
        CHECK(writer.Header(kCCEfds, kFlagGuestReply, kUuidE, 0x9999));
        CHECK(writer.ParaS32(kCCErr, 0));
        wide.HandleGuestMessage(g_msg, UINT32(writer.Size()), nullptr, 0);
        CHECK_EQ_INT(g_host.sentCount, 0);
    }
    /* 坏头 / 过短 / 空指针：只计数，不崩、不回。 */
    {
        const UINT32 errorsBefore = wide.Stats().errors;
        UINT8 bogus[48];
        memset(bogus, 0, sizeof bogus);
        wide.HandleGuestMessage(bogus, sizeof bogus, nullptr, 0);          /* size!=48, 无 'vtpv' */
        wide.HandleGuestMessage(nullptr, 0, nullptr, 0);
        wide.HandleGuestMessage(g_msg, 8, nullptr, 0);
        CHECK(wide.Stats().errors >= errorsBefore + 3);
    }
    /* efrm 缺 surface / 缺 ,frm：回 -12902 且不调编码。 */
    {
        ResetSent();
        const UINT32 encodeBefore = g_host.encodeCalls;
        len = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidE, 0xF1, 1, pts1, dur1, kPixelUUID, false, false);
        wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *sent = NextSent(kCCEfrm, kFlagReply);
        INT32 error = 0;
        CHECK(sent && SentError(sent, error) && error == -12902);
        CHECK_EQ_INT(g_host.encodeCalls, encodeBefore);
        ResetSent();
        len = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEcfr, kUuidE, 0xF2);
        wide.HandleGuestMessage(g_msg, UINT32(len), nullptr, 0);
        const Sent *ecfr = NextSent(kCCEcfr, kFlagReply);
        INT32 ecfrError = -1;
        CHECK(ecfr && SentError(ecfr, ecfrError) && ecfrError == 0);
    }

    /* ============ 16. v157 契约回归（帧延迟 / 诊断 / profile） ========== */
    (void)printf("[16] v157 contracts\n");
    {
        VtParavirtCore c;
        c.Init(cfg, MakeOps(), nullptr, scratch);
        g_host.openProfile = 0;
        g_host.logCount = 0;
        g_host.lastLog[0] = 0;
        ResetSent();
        UINTN mlen = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidA, 0x1601, kCCAvc1, nullptr);
        c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        CHECK_EQ_INT(g_host.sentCount, 1);

        /* MaxFrameDelayCount：0 与 -1 接受，>0 必须 -12900（零延迟契约）。 */
        struct DelayCase {
            INT64 value;
            INT32 expect;
        };
        const DelayCase delayCases[4] = {{0, 0}, {-1, 0}, {1, -12900}, {4, -12900}};
        for (UINT32 i = 0; i < 4; ++i) {
            ResetSent();
            mlen = MakeEsetRequest(g_msg, sizeof g_msg, kUuidA, 0x1610 + i, "MaxFrameDelayCount",
                                   kValueInt, delayCases[i].value);
            c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
            const Sent *sent = NextSent(kCCEset, kFlagReply);
            INT32 status = 1;
            CHECK(sent && SentError(sent, status) && status == delayCases[i].expect);
        }
        ResetSent();
        mlen = MakeEcopRequest(g_msg, sizeof g_msg, kUuidA, 0x1618, "MaxFrameDelayCount");
        c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const Sent *sent = NextSent(kCCEcoP, kFlagReply);
            INT32 status = 1;
            INT64 value = -1;
            CHECK(sent && SentError(sent, status) && status == 0);
            CHECK(sent && SentIntValue(sent, value) && value == 0);
        }

        /* ProfileLevel 字符串 → enc_open 的 h264_profile 透传（1/2/4）。 */
        struct ProfileCase {
            const CHAR8 *text;
            UINT32       expect;
        };
        const ProfileCase profiles[3] = {{"H264_Baseline_4_0", 1},
                                         {"H264_Main_4_0", 2},
                                         {"H264_High_4_2", 4}};
        for (UINT32 i = 0; i < 3; ++i) {
            ResetSent();
            mlen = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidB, 0x1620 + i, kCCAvc1, nullptr);
            c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
            g_host.openProfile = 0;
            mlen = MakeEsetStringRequest(g_msg, sizeof g_msg, kUuidB, 0x1624 + i, "ProfileLevel",
                                         profiles[i].text);
            c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
            CHECK_EQ_INT(g_host.openProfile, 0);   /* esta 之前不 open */
            mlen = MakeEstaRequest(g_msg, sizeof g_msg, kUuidB, 0x1628 + i, 640, 480);
            c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
            CHECK_EQ_INT(g_host.openProfile, profiles[i].expect);
            ResetSent();
            mlen = MakeUUIDRequest(g_msg, sizeof g_msg, kCCMinusEnc, kUuidB, 0x162c + i);
            c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        }

        /* guest 应答带非零 ,err：必须落 ops_.log（不再静默吞掉）。 */
        g_host.logCount = 0;
        g_host.lastLog[0] = 0;
        ResetSent();
        {
            AtomWriter writer(g_msg, sizeof g_msg);
            CHECK(writer.Header(kCCEfds, kFlagGuestReply, kUuidA, 0x1630));
            CHECK(writer.ParaS32(kCCErr, -12911));
            c.HandleGuestMessage(g_msg, UINT32(writer.Size()), nullptr, 0);
        }
        CHECK(g_host.logCount >= 1);
        CHECK(strstr(g_host.lastLog, "guest-reply") != nullptr);
        CHECK(strstr(g_host.lastLog, "err=-12911") != nullptr);
        CHECK_EQ_INT(g_host.sentCount, 0);

        /* 编码失败 → EmitDropped 必须落一条带阶段与错误码的日志。 */
        ResetSent();
        g_host.logCount = 0;
        g_host.lastLog[0] = 0;
        g_host.encodeStatus = -12911;
        mlen = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidC, 0x1640, kCCAvc1, nullptr);
        c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        mlen = MakeEstaRequest(g_msg, sizeof g_msg, kUuidC, 0x1641, 640, 480);
        c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const UINT32 surfaceIds[1] = {1};
            mlen = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidC, 0x1642, 1, MakeCMTime(1, 30, 1),
                                   MakeCMTime(1, 30, 1), kPixelUUID, false, false);
            c.HandleGuestMessage(g_msg, UINT32(mlen), surfaceIds, 1);
        }
        CHECK(g_host.logCount >= 1);
        CHECK(strstr(g_host.lastLog, "drop") != nullptr);
        CHECK(strstr(g_host.lastLog, "-12911") != nullptr);
        g_host.encodeStatus = 0;
        ResetSent();
        mlen = MakeUUIDRequest(g_msg, sizeof g_msg, kCCMinusEnc, kUuidC, 0x1643);
        c.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
    }

    /* ================= 17. epfr（v159 首帧前准备，回归根因） ============= */
    (void)printf("[17] epfr\n");
    {
        VtParavirtCore ep;
        ep.Init(cfg, MakeOps(), nullptr, scratch);
        UINT8 avcAnnexB[64];
        UINTN avcLen = 0;
        avcLen = AppendNal(avcAnnexB, avcLen, sizeof avcAnnexB, kH264Sps, sizeof kH264Sps);
        avcLen = AppendNal(avcAnnexB, avcLen, sizeof avcAnnexB, kH264Pps, sizeof kH264Pps);
        avcLen = AppendNal(avcAnnexB, avcLen, sizeof avcAnnexB, kH264Idr, sizeof kH264Idr);
        g_host.feedAnnexB = avcAnnexB;
        g_host.feedLen = UINT32(avcLen);
        g_host.feedIdr = true;
        g_host.encodeStatus = 0;

        /* (a) 正常会话：+enc → esta → epfr（在首帧 efrm 之前）→ 回 kCCEpfr/kFlagReply/`err=0`。 */
        UINTN mlen = MakePlusEncRequest(g_msg, sizeof g_msg, kUuidD, 0x1701, kCCAvc1, nullptr);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        mlen = MakeEstaRequest(g_msg, sizeof g_msg, kUuidD, 0x1702, 1280, 720);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        ResetSent();
        const UINT32 errorsBefore = ep.Stats().errors;
        const UINT32 encodesBefore = g_host.encodeCalls;
        g_host.logCount = 0;
        g_host.lastLog[0] = 0;
        mlen = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEpfr, kUuidD, 0x1703);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const Sent *sent = NextSent(kCCEpfr, kFlagReply);
            INT32 error = -1;
            CHECK(sent && SentError(sent, error) && error == 0);
            CHECK_EQ_INT(ep.Stats().errors, errorsBefore);
            CHECK_EQ_INT(g_host.encodeCalls, encodesBefore);   /* epfr 本身不碰编码器 */
            CHECK(strstr(g_host.lastLog, "epfr st=0") != nullptr);
        }
        /* epfr 之后的首帧 efrm 必须真的进编码器（这就是 v159 的回归点）。 */
        {
            const UINT32 surfaceIds[1] = {55};
            ResetSent();
            mlen = MakeEfrmRequest(g_msg, sizeof g_msg, kUuidD, 0x1704, 1, MakeCMTime(1, 30, 1),
                                   MakeCMTime(1, 30, 1), kPixelUUID, false, false);
            ep.HandleGuestMessage(g_msg, UINT32(mlen), surfaceIds, 1);
            CHECK_EQ_INT(g_host.encodeCalls, encodesBefore + 1);
            const Sent *sent = NextSent(kCCEfrm, kFlagReply);
            INT32 error = -1;
            CHECK(sent && SentError(sent, error) && error == 0);
        }

        /* (b) 未知 UUID / 已 einv 的会话 → ,err == kVTInvalidSessionErr(-12903)。 */
        ResetSent();
        mlen = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEpfr, kUuidF, 0x1705);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const Sent *sent = NextSent(kCCEpfr, kFlagReply);
            INT32 error = 0;
            CHECK(sent && SentError(sent, error) && error == -12903);
        }
        ResetSent();
        mlen = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEinv, kUuidD, 0x1706);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const Sent *sent = NextSent(kCCEinv, kFlagReply);
            INT32 error = -1;
            CHECK(sent && SentError(sent, error) && error == 0);
        }
        ResetSent();
        mlen = MakeUUIDRequest(g_msg, sizeof g_msg, kCCEpfr, kUuidD, 0x1707);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const Sent *sent = NextSent(kCCEpfr, kFlagReply);
            INT32 error = 0;
            CHECK(sent && SentError(sent, error) && error == -12903);
        }

        /* (c) 其他未知 fourcc 仍回 -12908，且必须留下 "unknown xxxx" 日志。 */
        ResetSent();
        g_host.logCount = 0;
        g_host.lastLog[0] = 0;
        mlen = MakeUUIDRequest(g_msg, sizeof g_msg, FourCC("xxxx"), kUuidD, 0x1708);
        ep.HandleGuestMessage(g_msg, UINT32(mlen), nullptr, 0);
        {
            const Sent *sent = NextSent(FourCC("xxxx"), kFlagReply);
            INT32 error = 0;
            CHECK(sent && SentError(sent, error) && error == -12908);
            CHECK(strstr(g_host.lastLog, "unknown xxxx") != nullptr);
        }
    }

    /* ============================ 15. 纯函数 =========================== */
    (void)printf("[15] helpers\n");
    CHECK_EQ_INT(DefaultBitrateForSize(64, 64), 500000);
    CHECK_EQ_INT(DefaultBitrateForSize(1280, 720), 2500000);
    CHECK_EQ_INT(DefaultBitrateForSize(1920, 1080), 5000000);
    CHECK_EQ_INT(DefaultBitrateForSize(3840, 2160), 12000000);
    CHECK_EQ_INT(CMTimeToMicros(MakeCMTime(1, 30, 1)), 33333);
    CHECK_EQ_INT(CMTimeToMicros(MakeCMTime(1000, 1000, 1)), 1000000);
    CHECK_EQ_INT(CMTimeToMicros(CMTimeInvalid()), 0);
    {
        INT64 value = 0;
        CHECK(BplistRealToInt(0x403E000000000000ull, 8, value) && value == 30);   /* 30.0 */
        CHECK(BplistRealToInt(0x4049000000000000ull, 8, value) && value == 50);   /* 50.0 */
        CHECK(BplistRealToInt(0x3FF8000000000000ull, 8, value) && value == 1);    /* 1.5 → 1 */
        CHECK(BplistRealToInt(0x3FE0000000000000ull, 8, value) && value == 0);    /* 0.5 → 0 */
        CHECK(!BplistRealToInt(0x7FF0000000000000ull, 8, value));                 /* inf */
        CHECK(BplistRealToInt(0x41F00000ull, 4, value) && value == 30);           /* 4 B real: 30.0f */
        ParamSets sets;
        ParamSetsClear(sets);
        CHECK_EQ_INT(ParamSetsHash(sets), ParamSetsHash(sets));
        ParamSetsClear(sets);
        sets.spsCount = 1;
        sets.sps[0].size = sizeof kH264Sps;
        memcpy(sets.sps[0].bytes, kH264Sps, sizeof kH264Sps);
        const UINT32 hashA = ParamSetsHash(sets);
        sets.sps[0].bytes[2] ^= 0xFFu;
        CHECK(ParamSetsHash(sets) != hashA);
    }

    /* 发送条数必须与记录一致（没有越界写）。 */
    (void)printf("\n[summary] pass=%u fail=%u  (sent=%u, opens=%u, closes=%u, encodes=%u)\n", g_pass,
                 g_fail, g_host.sentCount, g_host.encOpenCalls, g_host.encCloseCalls,
                 g_host.encodeCalls);
    if (g_fail != 0) {
        (void)printf("FAILED\n");
        return 1;
    }
    (void)printf("ALL PASS\n");
    return 0;
}
