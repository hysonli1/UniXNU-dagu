/* VtParavirtCore.cpp —— 21H461 `,ver=3` 协议状态机的实现（freestanding C++17，零静态构造器）
 *
 * 只依赖 <string.h> 与 "VtParavirtCore.h"（+ Wire 层）。没有堆分配、没有函数内 static 对象、
 * 没有全局对象：全部状态在 Init() 里显式初始化。
 *
 * 消息路由与顺序逐条对照 _work/modules/video/m51-vtparavirt-ver3-spec.md §4 与
 * refs/.../VtHost.cpp 的实现（后者是 ,ver=6，凡有差异处以 spec 为准，差异见各 handler 注释）。
 */
#include "VtParavirtCore.h"

#include <string.h>

namespace dagu_video::vtpv {

namespace {

/* ---- 小工具（全部无静态状态） ---- */

BOOL StrEqN(const CHAR8 *text, UINTN length, const CHAR8 *literal) {
    if (!text || !literal) return false;
    UINTN n = 0;
    while (literal[n]) ++n;
    if (n != length) return false;
    for (UINTN i = 0; i < n; ++i) {
        if (text[i] != literal[i]) return false;
    }
    return true;
}

/* ASCII 子串（用于 `,cid` 里辨认 "hvc1"/"hevc"/"avc"）。 */
BOOL StrContains(const CHAR8 *text, UINTN length, const CHAR8 *needle) {
    if (!text || !needle) return false;
    UINTN m = 0;
    while (needle[m]) ++m;
    if (!m || length < m) return false;
    for (UINTN i = 0; i + m <= length; ++i) {
        UINTN j = 0;
        while (j < m && text[i + j] == needle[j]) ++j;
        if (j == m) return true;
    }
    return false;
}

/* 从 `=pls` 参数里取根对象（调用方保证 plist 已经过 BplistReader 校验）。 */
BOOL PlistRoot(ByteSpan span, BplistReader &reader, BplistRef &root) {
    if (!span.data || !span.size) return false;
    reader.Reset(span.data, span.size);
    if (!reader.Ok()) return false;
    return reader.Root(root);
}

/* `,key` / `,val` 里的 ASCII 字符串视图（不拷贝、不要求 NUL 结尾）。 */
BOOL PlistStringAt(ByteSpan span, const CHAR8 *&text, UINTN &length) {
    BplistReader reader;
    BplistRef root;
    if (!PlistRoot(span, reader, root)) return false;
    BplistKind kind = kBplistUnknown;
    if (!reader.Kind(root, kind) || kind != kBplistString) return false;
    return reader.GetString(root, text, length);
}

/* 属性值 → 整数：接受 int / bool / real（VT 的 ExpectedFrameRate 是 CFNumber real）。 */
BOOL PlistNumberAt(ByteSpan span, INT64 &out) {
    BplistReader reader;
    BplistRef root;
    if (!PlistRoot(span, reader, root)) return false;
    BplistKind kind = kBplistUnknown;
    if (!reader.Kind(root, kind)) return false;
    if (kind == kBplistInt) return reader.GetInt(root, out);
    if (kind == kBplistTrue || kind == kBplistFalse) {
        BOOL value = false;
        if (!reader.GetBool(root, value)) return false;
        out = value ? 1 : 0;
        return true;
    }
    if (kind == kBplistReal) {
        UINT64 bits = 0;
        UINT32 byteCount = 0;
        if (!reader.GetRealBits(root, bits, byteCount)) return false;
        return BplistRealToInt(bits, byteCount, out);
    }
    return false;
}

/* 属性值 → bool：接受 bool / int / real。 */
BOOL PlistBoolAt(ByteSpan span, BOOL &out) {
    INT64 value = 0;
    if (!PlistNumberAt(span, value)) return false;
    out = value != 0;
    return true;
}

/* ---- 诊断文本（v157）：只做字符/十进制拼接，不引入 stdio，零静态状态 ---- */

UINTN TextAppend(CHAR8 *out, UINTN cap, UINTN at, const CHAR8 *text, UINTN length) {
    if (!out || !text) return at;
    for (UINTN i = 0; i < length && at + 1 < cap; ++i) {
        const UINT8 c = UINT8(text[i]);
        out[at++] = (c >= 0x20 && c < 0x7F) ? text[i] : '?';
    }
    out[at] = 0;
    return at;
}

UINTN TextAppendInt(CHAR8 *out, UINTN cap, UINTN at, INT64 value) {
    if (!out || cap < 2) return at;
    CHAR8 digits[24];
    UINTN count = 0;
    UINT64 magnitude = (value < 0) ? (UINT64(0) - UINT64(value)) : UINT64(value);
    if (value < 0 && at + 1 < cap) {
        out[at++] = '-';
        out[at] = 0;
    }
    do {
        digits[count++] = CHAR8('0' + CHAR8(magnitude % 10u));
        magnitude /= 10u;
    } while (magnitude && count < sizeof digits);
    while (count && at + 1 < cap) out[at++] = digits[--count];
    out[at] = 0;
    return at;
}

/* 属性 key → 可打印、NUL 结尾的短串（最多 cap-1 字节；不可打印字符转 '?'）。 */
VOID SafeKeyText(const CHAR8 *key, UINTN keyLen, CHAR8 *out, UINTN cap) {
    if (!out || cap < 2) return;
    out[0] = 0;
    const UINTN n = keyLen < cap - 1 ? keyLen : cap - 1;
    (void)TextAppend(out, cap, 0, key, n);
}

/* 属性值 → 一个短摘要："b=1" / "i=0" / "s=H264_Main_4_0"；解析不了就留空串。
 * 下一轮真机日志里一眼就能看出 guest 到底 eset 了什么。 */
VOID ValueSummary(ByteSpan value, CHAR8 *out, UINTN cap) {
    if (!out || cap < 2) return;
    out[0] = 0;
    BplistReader reader;
    BplistRef root;
    if (!PlistRoot(value, reader, root)) return;
    BplistKind kind = kBplistUnknown;
    if (!reader.Kind(root, kind)) return;
    UINTN at = 0;
    if (kind == kBplistTrue || kind == kBplistFalse) {
        BOOL flag = false;
        if (!reader.GetBool(root, flag)) return;
        at = TextAppend(out, cap, at, "b=", 2);
        (void)TextAppendInt(out, cap, at, flag ? 1 : 0);
        return;
    }
    if (kind == kBplistInt) {
        INT64 number = 0;
        if (!reader.GetInt(root, number)) return;
        at = TextAppend(out, cap, at, "i=", 2);
        (void)TextAppendInt(out, cap, at, number);
        return;
    }
    if (kind == kBplistReal) {
        UINT64 bits = 0;
        UINT32 byteCount = 0;
        INT64 number = 0;
        if (!reader.GetRealBits(root, bits, byteCount) ||
            !BplistRealToInt(bits, byteCount, number)) {
            return;
        }
        at = TextAppend(out, cap, at, "i=", 2);
        (void)TextAppendInt(out, cap, at, number);
        return;
    }
    if (kind == kBplistString) {
        const CHAR8 *text = nullptr;
        UINTN length = 0;
        if (!reader.GetString(root, text, length)) return;
        at = TextAppend(out, cap, at, "s=", 2);
        (void)TextAppend(out, cap, at, text, length);
    }
}

/* `,cod` 归一化：avc3→avc1、hev1→hvc1；其余原样返回（调用方判非法）。 */
UINT32 NormalizeCodec(UINT32 codec) {
    if (codec == kCCAvc3) return kCCAvc1;
    if (codec == kCCHev1) return kCCHvc1;
    return codec;
}

}  // namespace

/* ============================== 纯函数 ================================= */
UINT32 DefaultBitrateForSize(UINT32 width, UINT32 height) {
    const UINT32 longSide = width > height ? width : height;
    const UINT32 shortSide = width > height ? height : width;
    if (longSide <= 128 && shortSide <= 128) return 500u * 1000u;
    if (longSide <= 1280 && shortSide <= 720) return 2500u * 1000u;
    if (longSide <= 1920 && shortSide <= 1080) return 5000u * 1000u;
    return 12000u * 1000u;
}

UINT32 ParamSetsHash(const ParamSets &ps) {
    UINT32 hash = 2166136261u;   /* FNV-1a 32 */
    const UINT8 head[4] = {UINT8(ps.isHevc ? 1 : 0), ps.vpsCount, ps.spsCount, ps.ppsCount};
    for (UINT32 i = 0; i < 4; ++i) {
        hash = (hash ^ head[i]) * 16777619u;
    }
    struct Group {
        const NalUnit *units;
        UINT32         count;
    };
    const Group groups[3] = {
        {ps.vps, ps.vpsCount},
        {ps.sps, ps.spsCount},
        {ps.pps, ps.ppsCount},
    };
    for (UINT32 g = 0; g < 3; ++g) {
        const UINT32 count = groups[g].count < kMaxParamSetCount ? groups[g].count : kMaxParamSetCount;
        for (UINT32 i = 0; i < count; ++i) {
            const NalUnit &unit = groups[g].units[i];
            const UINT32 size = unit.size < kMaxParamSetBytes ? unit.size : kMaxParamSetBytes;
            hash = (hash ^ size) * 16777619u;
            for (UINT32 b = 0; b < size; ++b) {
                hash = (hash ^ unit.bytes[b]) * 16777619u;
            }
        }
    }
    return hash;
}

BOOL BplistRealToInt(UINT64 bits, UINT32 byteCount, INT64 &out) {
    out = 0;
    UINT64 exponent = 0;
    UINT64 mantissa = 0;
    UINT32 mantissaBits = 0;
    UINT32 exponentBits = 0;
    INT32 bias = 0;
    if (byteCount == 8) {
        if (bits >> 63) return false;              /* 负值无意义（帧率/码率） */
        exponentBits = 11;
        mantissaBits = 52;
        bias = 1023;
    } else if (byteCount == 4) {
        const UINT64 word = bits & 0xFFFFFFFFu;
        if (word >> 31) return false;
        bits = word;
        exponentBits = 8;
        mantissaBits = 23;
        bias = 127;
    } else if (byteCount == 0) {
        out = 0;                                   /* bplist 的 0 字节 real 就是 0 */
        return true;
    } else {
        return false;
    }
    mantissa = bits & ((UINT64(1) << mantissaBits) - 1u);
    exponent = (bits >> mantissaBits) & ((UINT64(1) << exponentBits) - 1u);
    if (exponent == ((UINT64(1) << exponentBits) - 1u)) return false;   /* inf / NaN */
    if (exponent == 0) {                           /* 非规格化：|v| < 1 → 0 */
        out = 0;
        return true;
    }
    const INT32 effective = INT32(exponent) - bias;
    if (effective < 0) {
        out = 0;
        return true;
    }
    const UINT64 full = (UINT64(1) << mantissaBits) | mantissa;
    if (effective >= 62) {                         /* 饱和，避免移位 UB */
        out = 0x7FFFFFFFFFFFFFFFll;
        return true;
    }
    UINT64 value = 0;
    if (UINT32(effective) >= mantissaBits) {
        value = full << (UINT32(effective) - mantissaBits);
    } else {
        value = full >> (mantissaBits - UINT32(effective));
    }
    if (value > 0x7FFFFFFFFFFFFFFFull) {
        out = 0x7FFFFFFFFFFFFFFFll;
    } else {
        out = INT64(value);
    }
    return true;
}

UINT32 CMTimeToMicros(const CMTimeValue &t) {
    if (t.value <= 0) return 0;
    if (t.timescale <= 0) return UINT32(t.value);
    const INT64 scale = INT64(t.timescale);
    const INT64 whole = t.value / scale;
    const INT64 rest = t.value % scale;
    if (whole > 0x7FFFFFFFFFFFll) return 0xFFFFFFFFu;   /* 饱和，避免有符号溢出 UB */
    const INT64 micros = whole * 1000000 + (rest * 1000000) / scale;
    if (micros < 0) return 0;
    if (micros > 0x7FFFFFFFll) return UINT32(micros & 0xFFFFFFFFu);
    return UINT32(micros);
}

/* ============================== 构造/初始化 ============================= */
VtParavirtCore::VtParavirtCore() {
    memset(this, 0, sizeof *this);
    max_sessions_ = kDefaultMaxSessions;
}

VOID VtParavirtCore::Init(const VtParavirtConfig &cfg, const VtParavirtHostOps &ops, VOID *ops_ctx,
                          const VtParavirtScratch &scratch) {
    /* 先关掉可能残留的硬件会话（Init 允许重复调用）。 */
    Reset();

    cfg_.enable_hevc = cfg.enable_hevc;
    cfg_.max_sessions = cfg.max_sessions;
    UINT32 maxSessions = cfg.max_sessions ? cfg.max_sessions : kDefaultMaxSessions;
    if (maxSessions < 1) maxSessions = 1;
    if (maxSessions > kMaxEncSessions) maxSessions = kMaxEncSessions;
    max_sessions_ = maxSessions;

    ops_ = ops;
    ops_ctx_ = ops_ctx;
    scratch_ = scratch;

    memset(&stats_, 0, sizeof stats_);
    ready_ = (scratch_.tx_msg != nullptr && scratch_.tx_msg_cap >= kMinTxMsgCapacity) ? true : false;
}

VOID VtParavirtCore::Reset() {
    for (UINT32 i = 0; i < kMaxEncSessions; ++i) {
        CloseHw(&sessions_[i]);
    }
    memset(sessions_, 0, sizeof sessions_);
    diag_unknown_msg_ = 0;   /* v159：未知 fourcc 诊断限频随 Reset 归零 */
    SyncActive();
}

UINT32 VtParavirtCore::ActiveSessions() const { return ActiveCount(); }

VOID VtParavirtCore::SyncActive() {
    stats_.sessions_active = ActiveCount();
}

UINT32 VtParavirtCore::ActiveCount() const {
    UINT32 count = 0;
    for (UINT32 i = 0; i < kMaxEncSessions; ++i) {
        if (sessions_[i].in_use && sessions_[i].started) ++count;
    }
    return count;
}

/* ============================== 会话管理 =============================== */
VtEncSession *VtParavirtCore::FindSession(const UINT8 uuid[16]) {
    if (!uuid) return nullptr;
    for (UINT32 i = 0; i < kMaxEncSessions; ++i) {
        if (sessions_[i].in_use && memcmp(sessions_[i].uuid, uuid, 16) == 0) return &sessions_[i];
    }
    return nullptr;
}

VtEncSession *VtParavirtCore::AllocSession(const UINT8 uuid[16], UINT32 codec) {
    UINT32 used = 0;
    VtEncSession *slot = nullptr;
    for (UINT32 i = 0; i < kMaxEncSessions; ++i) {
        if (sessions_[i].in_use) {
            ++used;
        } else if (!slot) {
            slot = &sessions_[i];
        }
    }
    if (!slot || used >= max_sessions_) return nullptr;

    memset(slot, 0, sizeof *slot);
    memcpy(slot->uuid, uuid, 16);
    slot->in_use = true;
    slot->codec = codec;
    slot->hw_slot = kNoHwSlot;
    slot->fps = kDefaultFps;
    slot->idr_period = kDefaultIdrPeriod;
    slot->pframes = kDefaultPframes;
    slot->next_host_req_id = 1;
    ParamSetsClear(slot->ps);
    return slot;
}

INT32 VtParavirtCore::OpenHw(VtEncSession *sess) {
    if (!sess) return kVTInvalidSessionErr;
    if (!ops_.enc_open) {
        if (ops_.log) ops_.log(ops_ctx_, "enc_open callback missing");
        return kVTDeviceFailedErr;
    }
    const UINT32 bitrate = sess->bitrate ? sess->bitrate : DefaultBitrateForSize(sess->width, sess->height);
    UINT32 slot = kNoHwSlot;
    const INT32 status = ops_.enc_open(ops_ctx_, sess->codec, sess->width, sess->height,
                                       sess->fps ? sess->fps : kDefaultFps, bitrate,
                                       sess->idr_period ? sess->idr_period : kDefaultIdrPeriod,
                                       sess->pframes, sess->h264_profile, &slot);
    if (status != kOk) {
        /* 负值按 VT 错误码透传；正值（IOReturn）统一折成 kVTDeviceFailedErr。 */
        const INT32 mapped = status < 0 ? status : kVTDeviceFailedErr;
        if (ops_.log) ops_.log(ops_ctx_, "enc_open failed err=%d", mapped);
        return mapped;
    }
    sess->hw_slot = slot;
    sess->has_hw = true;
    sess->bitrate = bitrate;
    return kOk;
}

VOID VtParavirtCore::CloseHw(VtEncSession *sess) {
    if (!sess) return;
    if (sess->has_hw && ops_.enc_close) {
        ops_.enc_close(ops_ctx_, sess->hw_slot);
    }
    sess->has_hw = false;
    sess->hw_slot = kNoHwSlot;
    sess->started = false;
}

VOID VtParavirtCore::ReleaseSession(VtEncSession *sess) {
    if (!sess) return;
    CloseHw(sess);
    memset(sess, 0, sizeof *sess);
    sess->hw_slot = kNoHwSlot;
    SyncActive();
}

/* ============================== 发送 ================================== */
BOOL VtParavirtCore::SendMessage(const UINT8 *msg, UINTN len) {
    if (!ready_ || !msg || !len) {
        ++stats_.errors;
        return false;
    }
    if (!ops_.send_to_guest) {
        ++stats_.errors;
        return false;
    }
    if (!ops_.send_to_guest(ops_ctx_, msg, UINT32(len))) {
        ++stats_.errors;
        return false;
    }
    return true;
}

BOOL VtParavirtCore::SendStatus(UINT32 type, UINT32 flags, const UINT8 uuid[16], UINT64 requestId,
                                INT32 error) {
    const UINTN written = BuildStatusReply(type, flags, uuid, requestId, error,
                                           scratch_.tx_msg, scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return false;
    }
    return SendMessage(scratch_.tx_msg, written);
}

BOOL VtParavirtCore::SendPlusEncReply(const UINT8 uuid[16], UINT64 requestId, INT32 error) {
    const UINTN written = BuildPlusEncReply(uuid, requestId, error, scratch_.tx_msg,
                                            scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return false;
    }
    return SendMessage(scratch_.tx_msg, written);
}

BOOL VtParavirtCore::SendEfrmReply(const UINT8 uuid[16], UINT64 requestId, INT32 error) {
    const UINTN written = BuildEfrmReply(uuid, requestId, error, scratch_.tx_msg,
                                         scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return false;
    }
    return SendMessage(scratch_.tx_msg, written);
}

BOOL VtParavirtCore::SendEpba(VtEncSession *sess) {
    if (!sess) return false;
    const UINT64 requestId = sess->next_host_req_id++;
    const UINTN written = BuildEpbaMessage(sess->uuid, requestId, sess->width, sess->height,
                                           scratch_.tx_msg, scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return false;
    }
    return SendMessage(scratch_.tx_msg, written);
}

BOOL VtParavirtCore::SendEfds(VtEncSession *sess, const UINT8 *record, UINTN recordLen) {
    if (!sess || !record || !recordLen) return false;
    const UINT64 requestId = sess->next_host_req_id++;
    const UINTN written = BuildEfdsMessage(sess->uuid, requestId, sess->codec, sess->width,
                                           sess->height, record, recordLen, scratch_.tx_msg,
                                           scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return false;
    }
    if (!SendMessage(scratch_.tx_msg, written)) return false;
    ++stats_.efds_sent;
    return true;
}

BOOL VtParavirtCore::EmitSample(VtEncSession *sess, INT64 frame, const UINT8 pixelBufferUUID[16],
                                const UINT8 *sbuf, UINTN sbufLen, INT32 error) {
    if (!sess) return false;
    const UINT64 requestId = sess->next_host_req_id++;
    const UINT32 flags = (error != 0) ? kEncodeInfoDropped : kEncodeInfoAsynchronous;
    EmtFragmenter fragments;
    fragments.Reset(sess->uuid, frame, error, flags, pixelBufferUUID, requestId, sbuf, sbufLen);
    BOOL ok = true;
    UINT32 fragmentIndex = 0;
    while (!fragments.Done()) {
        UINTN written = 0;
        BOOL last = false;
        if (!fragments.Next(scratch_.tx_msg, scratch_.tx_msg_cap, written, last) || !written) {
            ++stats_.errors;
            if (ops_.log && sess->diag_emit_fail < 32) {
                ++sess->diag_emit_fail;
                ops_.log(ops_ctx_, "eemt fragment failed frag=%u err=%d frame=%lld",
                         fragmentIndex, error, frame);
            }
            ok = false;
            break;
        }
        if (!SendMessage(scratch_.tx_msg, written)) {
            if (ops_.log && sess->diag_emit_fail < 32) {
                ++sess->diag_emit_fail;
                ops_.log(ops_ctx_, "eemt send failed frag=%u err=%d frame=%lld", fragmentIndex,
                         error, frame);
            }
            ok = false;
            break;
        }
        ++stats_.fragments_sent;
        ++fragmentIndex;
    }
    if (ok && error == 0) ++stats_.frames_emitted;
    return ok;
}

BOOL VtParavirtCore::EmitDropped(VtEncSession *sess, INT64 frame, const UINT8 pixelBufferUUID[16],
                                 INT32 error, const CHAR8 *stage) {
    if (error == 0) error = kVTDeviceFailedErr;
    /* 丢弃绝不静默：真机上“有画面但没帧”最难查的就是这里（阶段 + 错误码 + 帧号）。 */
    if (ops_.log && sess && sess->diag_drop < 32) {
        ++sess->diag_drop;
        ops_.log(ops_ctx_, "efrm drop stage=%s err=%d frame=%lld",
                 stage ? stage : "?", error, frame);
    }
    return EmitSample(sess, frame, pixelBufferUUID, nullptr, 0, error);
}

/* ============================== 属性 ================================== */
INT32 VtParavirtCore::ApplyProperty(VtEncSession *sess, const CHAR8 *key, UINTN keyLen,
                                    const UINT8 *valData, UINTN valSize) {
    if (!sess || !key) return kVTParameterErr;
    const ByteSpan value = {valData, valSize};

    if (StrEqN(key, keyLen, "AverageBitRate")) {
        INT64 number = 0;
        if (!PlistNumberAt(value, number)) return kVTParameterErr;
        INT64 bitrate = number;
        if (bitrate < INT64(kMinBitrateBps)) bitrate = kMinBitrateBps;
        if (bitrate > INT64(kMaxBitrateBps)) bitrate = kMaxBitrateBps;
        sess->bitrate = UINT32(bitrate);
        return kOk;
    }
    if (StrEqN(key, keyLen, "ExpectedFrameRate")) {
        INT64 number = 0;
        if (!PlistNumberAt(value, number)) return kVTParameterErr;
        INT64 fps = number;
        if (fps < INT64(kMinFps)) fps = kMinFps;
        if (fps > INT64(kMaxFps)) fps = kMaxFps;
        sess->fps = UINT32(fps);
        return kOk;
    }
    if (StrEqN(key, keyLen, "RealTime")) {
        /* 21H461 `_vtCompressionSessionIsPropertyHandledByVideoEncoder` 只做
         * CFDictionaryContainsKey(esup_dict, key)：esup 里列了 RealTime，VT 就会真的下发
         * eset RealTime。我们只记录（不改变编码参数），但必须**显式**回 kOk 并存值——
         * 落进 catch-all 会让后续 ecop RealTime 读回 false，与 guest 的期望不一致。 */
        BOOL enabled = false;
        if (!PlistBoolAt(value, enabled)) return kVTParameterErr;
        sess->realtime = enabled;
        return kOk;
    }
    if (StrEqN(key, keyLen, "MaxKeyFrameInterval")) {
        INT64 number = 0;
        if (!PlistNumberAt(value, number)) return kVTParameterErr;
        if (number <= 1) {
            /* 0 或 1 → 每帧 IDR：IRIS2 侧 pframes = 0。 */
            sess->idr_period = 1;
            sess->pframes = 0;
        } else {
            if (number > 1000000) number = 1000000;
            sess->idr_period = UINT32(number);
            sess->pframes = UINT32(number - 1);
        }
        return kOk;
    }
    if (StrEqN(key, keyLen, "MaxKeyFrameIntervalDuration")) {
        /* CFNumber（秒）。VT 多数时候发整数秒，也可能发 real；我们以 MaxKeyFrameInterval
         * （帧数）为准，这里只做“能解析成非负数值”的合法性校验后按记录型接受 ——
         * 在 esup 里列出它之后它一定会来，拒绝会拦断整条 eset 链。 */
        INT64 number = 0;
        if (!PlistNumberAt(value, number)) return kVTParameterErr;
        /* 只校验“能解析成数值”，不校验符号：负值/0 由 VT 自己语义化，我们不用这个值，
         * 多拒一次只会白白拦断 eset 链。 */
        return kOk;
    }
    if (StrEqN(key, keyLen, "BaseLayerFrameRateFraction")) {
        /* CFNumber real，典型值 0.5。PlistNumberAt 对 |v| < 1 的 real 解出 0 且返回 true
         * （BplistRealToInt 的 effective<0 分支），所以 0.5 绝不能被判成 kVTParameterErr。 */
        INT64 number = 0;
        if (!PlistNumberAt(value, number)) return kVTParameterErr;
        return kOk;
    }
    if (StrEqN(key, keyLen, "AllowFrameReordering")) {
        /* 我们不做 B 帧重排序（stia 的 dts 恒 invalid）⇒ 必须让 VT 维持零 B 帧。
         * spec U7：true → kVTPropertyNotSupportedErr，VT 回落无重排。 */
        BOOL enabled = false;
        if (!PlistBoolAt(value, enabled)) return kVTParameterErr;
        if (enabled) return kVTPropertyNotSupportedErr;
        return kOk;
    }
    if (StrEqN(key, keyLen, "UsingHardwareAcceleratedVideoEncoder")) {
        return kOk;   /* 只读探测属性；VT 一般不 eset，来了就接受 */
    }

    if (StrEqN(key, keyLen, "MaxFrameDelayCount")) {
        INT64 number = 0;
        if (!PlistNumberAt(value, number)) return kVTParameterErr;
        /* 本编码器是零延迟、显示序输出（stia 的 dts 恒 invalid），不接受 >0 帧延迟，
         * 避免 VT/WebCodecs 建立错位的延迟窗口。0 或 -1 (kVTUnlimitedFrameDelayCount) 接受。 */
        if (number > 0) return kVTPropertyNotSupportedErr;
        return kOk;
    }

    if (StrEqN(key, keyLen, "ProfileLevel")) {
        /* guest 发的是 CFString，例如 "H264_Baseline_4_0" / "H264_Main_4_0" / "H264_High_4_2"。
         * 解析成 iris2::h264profile 的值（1/2/4）；认不出的字符串按默认 Main（0）处理，
         * 不拦会话——ProfileLevel 只是编码器调参，不该成为编码链的阻断点。 */
        const CHAR8 *text = nullptr;
        UINTN textLen = 0;
        /* 不是 CFString 的值（历史日志里出现过整数形态）按记录型接受，不拦会话。 */
        if (!PlistStringAt(value, text, textLen)) return kOk;
        UINT32 profile = 0;
        if (StrContains(text, textLen, "Baseline")) {
            profile = 1;   /* iris2::h264profile::kBaseline */
        } else if (StrContains(text, textLen, "High")) {
            profile = 4;   /* iris2::h264profile::kHigh */
        } else if (StrContains(text, textLen, "Main")) {
            profile = 2;   /* iris2::h264profile::kMain */
        }
        sess->h264_profile = profile;
        return kOk;
    }

    /* 其余常见合法属性一律接受（记录型）：RealTime / ColorPrimaries / TransferFunction /
     * YCbCrMatrix / DataRateLimits / ConstantBitRate / Quality /
     * PrioritizeEncodingSpeedOverQuality / RequireHardwareAcceleratedVideoEncoder /
     * TemporalScalabilityProperties / MVHEVCVideoLayerIDs / HDRMetadataInsertionMode / …
     * 不认识的键也回 0：ReplayKit / AVAssetExportSession 会下发一堆我们没实现的键，
     * 回 -12900 会把整条编码链拦死（sheng 的 eset 无脑回 0 就是这个原因）。 */
    return kOk;
}

/* ============================== 消息处理 =============================== */
VOID VtParavirtCore::HandleEncs(const VtpvHeader &h) {
    ++stats_.encs_reqs;
    const UINTN written = BuildEncsReply(h.uuid, h.requestId, cfg_.enable_hevc, scratch_.tx_msg,
                                         scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return;
    }
    SendMessage(scratch_.tx_msg, written);
}

VOID VtParavirtCore::HandleDecs(const VtpvHeader &h) {
    ++stats_.decs_reqs;
    /* 必须回空数组：VT 的 decoder loader 同步等待。沉默或 ,err≠0 都会挂住 videocodecd。 */
    const UINTN written = BuildDecsEmptyReply(h.uuid, h.requestId, scratch_.tx_msg,
                                              scratch_.tx_msg_cap);
    if (!written) {
        ++stats_.errors;
        return;
    }
    SendMessage(scratch_.tx_msg, written);
}

VOID VtParavirtCore::HandlePlusEnc(const VtpvHeader &h, const UINT8 *msg, UINTN len) {
    /* `,cod` 是编解码器 FourCC（=s32）；缺省时从 `,cid`（VTHostEncoderID 字符串）猜。 */
    UINT32 codec = 0;
    Para par;
    if (FindPara(msg, len, kCCCod, par) && par.value.size >= 4) {
        codec = NormalizeCodec(LoadBE32(par.value.data));
    }
    if (codec != kCCAvc1 && codec != kCCHvc1) {
        ByteSpan cid;
        const CHAR8 *text = nullptr;
        UINTN textLen = 0;
        if (ParaPlist(msg, len, kCCCid, cid) && PlistStringAt(cid, text, textLen)) {
            if (StrContains(text, textLen, "hvc1") || StrContains(text, textLen, "hevc")) {
                codec = kCCHvc1;
            } else if (StrContains(text, textLen, "avc")) {
                codec = kCCAvc1;
            }
        }
    }
    if (codec != kCCAvc1 && codec != kCCHvc1) {
        SendPlusEncReply(h.uuid, h.requestId, kVTCouldNotFindVideoEncoderErr);
        return;
    }
    if (codec == kCCHvc1 && !cfg_.enable_hevc) {
        SendPlusEncReply(h.uuid, h.requestId, kVTCouldNotFindVideoEncoderErr);
        return;
    }

    VtEncSession *sess = FindSession(h.uuid);
    if (sess) {
        /* 同一 UUID 重复 +enc：沿用槽位但重置运行态（sheng 同语义）。 */
        CloseHw(sess);
        sess->codec = codec;
        sess->h264_profile = 0;
        sess->invalidated = false;
        sess->efds_sent = false;
        sess->config_hash = 0;
        sess->config_len = 0;
        sess->frame_count = 0;
        ParamSetsClear(sess->ps);
    } else {
        sess = AllocSession(h.uuid, codec);
    }
    if (!sess) {
        SendPlusEncReply(h.uuid, h.requestId, kVTAllocationFailedErr);
        return;
    }
    ++stats_.sessions_opened;
    SyncActive();
    SendPlusEncReply(h.uuid, h.requestId, kOk);
}

VOID VtParavirtCore::HandleEset(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg,
                                UINTN len) {
    ByteSpan keySpan;
    ByteSpan valSpan;
    if (!ParaPlist(msg, len, kCCKey, keySpan) || !ParaPlist(msg, len, kCCVal, valSpan)) {
        SendStatus(kCCEset, kFlagReply, h.uuid, h.requestId, kVTParameterErr);
        return;
    }
    const CHAR8 *key = nullptr;
    UINTN keyLen = 0;
    if (!PlistStringAt(keySpan, key, keyLen)) {
        SendStatus(kCCEset, kFlagReply, h.uuid, h.requestId, kVTParameterErr);
        return;
    }
    const INT32 status = ApplyProperty(sess, key, keyLen, valSpan.data, valSpan.size);
    if (status != kOk) ++stats_.errors;
    /* v157 诊断：每会话前 32 条 eset（key + 状态 + 值摘要）。真机上“VT 设了但我们没接住”
     * 的键第一次就能在 dmesg 里看到，不靠猜。 */
    if (ops_.log) {
        UINT16 &counter = sess ? sess->diag_eset : diag_eset_orphan_;
        if (counter < 32) {
            ++counter;
            CHAR8 keyText[48];
            SafeKeyText(key, keyLen, keyText, sizeof keyText);
            CHAR8 summary[48];
            ValueSummary(valSpan, summary, sizeof summary);
            if (summary[0]) {
                ops_.log(ops_ctx_, "eset key=%s st=%d %s", keyText, status, summary);
            } else {
                ops_.log(ops_ctx_, "eset key=%s st=%d", keyText, status);
            }
        }
    }
    SendStatus(kCCEset, kFlagReply, h.uuid, h.requestId, status);
}

VOID VtParavirtCore::HandleEcoP(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg,
                                UINTN len) {
    ByteSpan keySpan;
    const CHAR8 *key = nullptr;
    UINTN keyLen = 0;
    if (!ParaPlist(msg, len, kCCKey, keySpan) || !PlistStringAt(keySpan, key, keyLen)) {
        SendStatus(kCCEcoP, kFlagReply, h.uuid, h.requestId, kVTParameterErr);
        return;
    }

    /* 只答我们真有的属性；其余按 macOS host codec 的行为回 kVTPropertyNotSupportedErr
     * （VT 自己会兜住，不会因为缺属性挂住）。 */
    UINT8 plist[96];
    BplistWriter writer;
    INT32 root = -1;
    INT32 status = kOk;
    if (StrEqN(key, keyLen, "UsingHardwareAcceleratedVideoEncoder")) {
        root = writer.AddBool(true);
    } else if (StrEqN(key, keyLen, "RealTime")) {
        root = writer.AddBool(sess ? sess->realtime : false);
    } else if (StrEqN(key, keyLen, "AverageBitRate") && sess) {
        root = writer.AddInt(INT64(sess->bitrate));
    } else if (StrEqN(key, keyLen, "ExpectedFrameRate") && sess) {
        root = writer.AddInt(INT64(sess->fps));
    } else if (StrEqN(key, keyLen, "MaxKeyFrameInterval") && sess) {
        root = writer.AddInt(INT64(sess->idr_period));
    } else if (StrEqN(key, keyLen, "AllowFrameReordering")) {
        root = writer.AddBool(false);
    } else if (StrEqN(key, keyLen, "RequireHardwareAcceleratedVideoEncoder")) {
        root = writer.AddBool(true);
    } else if (StrEqN(key, keyLen, "MaxFrameDelayCount")) {
        root = writer.AddInt(0);   /* 与 AllowFrameReordering=false 自洽：零帧延迟 */
    } else {
        status = kVTPropertyNotSupportedErr;
    }
    UINTN plistSize = 0;
    if (status == kOk) {
        plistSize = root < 0 ? 0 : writer.Serialize(root, plist, sizeof plist);
        if (!plistSize) status = kVTPropertyNotSupportedErr;
    }
    /* v157 诊断：每会话前 32 条 ecop（含不支持的键——guest 到底探测了什么）。 */
    if (ops_.log) {
        UINT16 &counter = sess ? sess->diag_ecop : diag_ecop_orphan_;
        if (counter < 32) {
            ++counter;
            CHAR8 keyText[48];
            SafeKeyText(key, keyLen, keyText, sizeof keyText);
            ops_.log(ops_ctx_, "ecop key=%s st=%d", keyText, status);
        }
    }
    if (status != kOk) {
        SendStatus(kCCEcoP, kFlagReply, h.uuid, h.requestId, status);
        return;
    }
    AtomWriter message(scratch_.tx_msg, scratch_.tx_msg_cap);
    if (!message.Header(kCCEcoP, kFlagReply, h.uuid, h.requestId) ||
        !message.ParaS32(kCCErr, kOk) || !message.ParaPlist(kCCVal, plist, plistSize) ||
        !message.Ok()) {
        ++stats_.errors;
        return;
    }
    SendMessage(scratch_.tx_msg, message.Size());
}

VOID VtParavirtCore::HandleEsup(const VtpvHeader &h) {
    /* `,sup` = { key: { PropertyType, ReadWriteStatus } }。
     *
     * 21H461 `VideoToolbox` 的 `_vtCompressionSessionIsPropertyHandledByVideoEncoder` 只做
     * CFDictionaryContainsKey(esup_dict, key)：**没在 esup 里列出的键会被客户端直接拦回
     * -12900，根本不会发 eset 到 host**。所以必须把要接的属性全部列出（v158：10 个）。
     *
     * 子字典按类型复用 4 份（Boolean/ReadOnly、Boolean/ReadWrite、Number/ReadWrite、
     * String/ReadWrite），避免撞 BplistWriter::kMaxNodes = 64：
     * 7 个类型/状态串 + 4 子字典 + 10 个键 + 1 顶层 dict = 22 节点。 */
    UINT8 plist[1024];
    BplistWriter writer;
    const INT32 typeKey = writer.AddString("PropertyType");
    const INT32 statusKey = writer.AddString("ReadWriteStatus");
    const INT32 typeKeys[2] = {typeKey, statusKey};
    const INT32 boolText = writer.AddString("Boolean");
    const INT32 numberText = writer.AddString("Number");
    const INT32 stringText = writer.AddString("String");
    const INT32 readOnlyText = writer.AddString("ReadOnly");
    const INT32 readWriteText = writer.AddString("ReadWrite");
    const INT32 boolROValues[2] = {boolText, readOnlyText};
    const INT32 boolRWValues[2] = {boolText, readWriteText};
    const INT32 numRWValues[2] = {numberText, readWriteText};
    const INT32 strRWValues[2] = {stringText, readWriteText};
    const INT32 boolRO = writer.AddDict(typeKeys, boolROValues, 2);
    const INT32 boolRW = writer.AddDict(typeKeys, boolRWValues, 2);
    const INT32 numRW = writer.AddDict(typeKeys, numRWValues, 2);
    const INT32 strRW = writer.AddDict(typeKeys, strRWValues, 2);
    const INT32 names[10] = {
        writer.AddString("UsingHardwareAcceleratedVideoEncoder"),
        writer.AddString("RealTime"),
        writer.AddString("ProfileLevel"),
        writer.AddString("AllowFrameReordering"),
        writer.AddString("BaseLayerFrameRateFraction"),
        writer.AddString("AverageBitRate"),
        writer.AddString("ExpectedFrameRate"),
        writer.AddString("MaxKeyFrameInterval"),
        writer.AddString("MaxKeyFrameIntervalDuration"),
        writer.AddString("MaxFrameDelayCount"),
    };
    const INT32 values[10] = {
        boolRO,   /* UsingHardwareAcceleratedVideoEncoder ：只读探测 */
        boolRW,   /* RealTime                                   */
        strRW,    /* ProfileLevel                               */
        boolRW,   /* AllowFrameReordering                       */
        numRW,    /* BaseLayerFrameRateFraction (real 0.5)      */
        numRW,    /* AverageBitRate                             */
        numRW,    /* ExpectedFrameRate                          */
        numRW,    /* MaxKeyFrameInterval                        */
        numRW,    /* MaxKeyFrameIntervalDuration                */
        numRW,    /* MaxFrameDelayCount                         */
    };
    const INT32 supported = writer.AddDict(names, values, 10);
    const UINTN plistSize = (writer.Ok() && supported >= 0)
                                ? writer.Serialize(supported, plist, sizeof plist)
                                : 0;
    if (!plistSize) {
        SendStatus(kCCEsup, kFlagReply, h.uuid, h.requestId, kVTPropertyNotSupportedErr);
        return;
    }
    AtomWriter message(scratch_.tx_msg, scratch_.tx_msg_cap);
    if (!message.Header(kCCEsup, kFlagReply, h.uuid, h.requestId) ||
        !message.ParaS32(kCCErr, kOk) || !message.ParaPlist(kCCSup, plist, plistSize) ||
        !message.Ok()) {
        ++stats_.errors;
        return;
    }
    SendMessage(scratch_.tx_msg, message.Size());
}

VOID VtParavirtCore::HandleEsta(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg,
                                UINTN len) {
    /* `,vdi` = CMVideoDimensions：2 × s32 大端（sheng 用 `size.size < 8` 校验）。 */
    Para par;
    if (!FindPara(msg, len, kCCVdi, par) || par.value.size < 8) {
        SendStatus(kCCEsta, kFlagReply, h.uuid, h.requestId, kVTParameterErr);
        return;
    }
    const UINT32 width = LoadBE32(par.value.data);
    const UINT32 height = LoadBE32(par.value.data + 4);
    if (!width || !height || (width & 1u) || (height & 1u) || width > kMaxFrameDimension ||
        height > kMaxFrameDimension) {
        SendStatus(kCCEsta, kFlagReply, h.uuid, h.requestId, kVTParameterErr);
        return;
    }
    if (!sess) {
        SendStatus(kCCEsta, kFlagReply, h.uuid, h.requestId, kVTInvalidSessionErr);
        return;
    }

    CloseHw(sess);   /* 重复 esta（分辨率变化）先回收旧硬件会话 */
    sess->width = width;
    sess->height = height;
    if (!sess->bitrate) sess->bitrate = DefaultBitrateForSize(width, height);
    sess->started = false;
    sess->invalidated = false;
    sess->efds_sent = false;
    sess->config_hash = 0;
    sess->config_len = 0;
    sess->frame_count = 0;
    ParamSetsClear(sess->ps);

    const INT32 status = OpenHw(sess);
    if (status != kOk) {
        SendStatus(kCCEsta, kFlagReply, h.uuid, h.requestId, status);
        return;
    }
    sess->started = true;
    SyncActive();

    /* 顺序（VtHost.cpp startEncoder 末尾 → dispatch 的 replyStatus）：Epba 先，esta 应答后。 */
    SendEpba(sess);
    SendStatus(kCCEsta, kFlagReply, h.uuid, h.requestId, kOk);
}

VOID VtParavirtCore::HandleEfrm(VtEncSession *sess, const VtpvHeader &h, const UINT8 *msg,
                                UINTN len, const UINT32 *surface_ids, UINT32 surface_count) {
    ++stats_.frames_received;
    /* 诊断：每会话前 8 帧 + 之后每 30 帧打一条完整输入摘要（序号取本会话已收到的 efrm 数）。
     * v158 把窗口从“只前 8 帧”放宽到周期性采样：`pts=0` 这类问题往往从第 N 帧才开始出现，
     * 只打前 8 帧会漏掉。 */
    const UINT32 diagFrame = sess ? UINT32(sess->diag_efrm) : 0u;
    const BOOL diagFrameOn = (diagFrame < 8u) || ((diagFrame % 30u) == 0u);
    if (sess && sess->diag_efrm < 0xFFFFu) ++sess->diag_efrm;

    INT64 frameId = 0;
    CMTimeValue pts = CMTimeZero();
    CMTimeValue duration = CMTimeInvalid();
    UINT8 pixelBufferUUID[16];
    memset(pixelBufferUUID, 0, sizeof pixelBufferUUID);
    BOOL forceKeyframe = false;

    INT32 error = kOk;
    if (!sess) {
        error = kVTInvalidSessionErr;
    } else if (!ParaS64(msg, len, kCCFrm, frameId)) {
        error = kVTParameterErr;
    } else {
        Para par;
        if (!FindPara(msg, len, kCCPts, par) || par.value.size < kCMTimeBytes ||
            !ReadCMTimeBE(par.value.data, par.value.size, pts)) {
            error = kVTParameterErr;
        } else {
            if (FindPara(msg, len, kCCDur, par) && par.value.size >= kCMTimeBytes) {
                (void)ReadCMTimeBE(par.value.data, par.value.size, duration);
            }
            if (FindPara(msg, len, kCCUui, par) && par.value.size >= 16) {
                memcpy(pixelBufferUUID, par.value.data, 16);
            }
            ByteSpan fpr;
            if (ParaPlist(msg, len, kCCFpr, fpr)) {
                BplistReader reader;
                BplistRef root;
                BOOL flag = false;
                if (PlistRoot(fpr, reader, root) && reader.GetBoolKey(root, "ForceKeyFrame", flag)) {
                    forceKeyframe = flag;
                }
            }
        }
    }
    if (error == kOk && (!surface_ids || surface_count == 0)) error = kVTParameterErr;
    if (error == kOk && sess->invalidated) {
        /* einv 之后必须等 +enc/esta 才能复活（sheng 也是 teardown 后回 -12903）。 */
        error = kVTInvalidSessionErr;
    }
    if (error == kOk && !sess->started) {
        /* 未 esta 但有分辨率：临时开一次硬件会话（guest 偶发先导帧）。 */
        if (!sess->width || !sess->height) {
            error = kVTInvalidSessionErr;
        } else {
            const INT32 status = OpenHw(sess);
            if (status != kOk) {
                error = status;
            } else {
                sess->started = true;
                SyncActive();
                SendEpba(sess);
            }
        }
    }

    /* 同步映射（surface 非法必须在 ,err 里如实回给 guest；编码结果异步走 Eemt）。 */
    VtSurfaceView view;
    memset(&view, 0, sizeof view);
    BOOL mapped = false;
    if (error == kOk) {
        if (!ops_.map_surface_nv12 || !ops_.enc_encode) {
            error = kVTDeviceFailedErr;
        } else if (!ops_.map_surface_nv12(ops_ctx_, surface_ids[0], sess->width, sess->height, &view)) {
            error = kVTParameterErr;
        } else {
            mapped = true;
        }
    }

    /* spec §4：efrm 立即回 `,err` + `,inf`=1，编码结果之后异步走 Eemt。 */
    SendEfrmReply(h.uuid, h.requestId, error);
    if (error != kOk) {
        ++stats_.errors;
        if (ops_.log && sess && diagFrameOn) {
            ops_.log(ops_ctx_,
                     "efrm #%u frm=%lld pts=%lld raw_pts=%lld/%d(0x%x) force=%u surf=%u err=%d "
                     "fill=0 avcc=0 rec=0 sbuf=0 key=0",
                     diagFrame, frameId, INT64(CMTimeToMicros(pts)), INT64(pts.value),
                     INT32(pts.timescale), UINT32(pts.flags), forceKeyframe ? 1 : 0,
                     (surface_ids && surface_count) ? surface_ids[0] : 0u, error);
        }
        if (mapped && ops_.unmap_surface_nv12) ops_.unmap_surface_nv12(ops_ctx_, &view);
        return;
    }

    if (forceKeyframe || sess->pframes == 0 || sess->frame_count == 0) forceKeyframe = true;
    ++sess->frame_count;

    VtEncodeFrameOut info;
    memset(&info, 0, sizeof info);
    const INT32 encoded = ops_.enc_encode(ops_ctx_, sess->hw_slot, &view, CMTimeToMicros(pts),
                                          forceKeyframe, scratch_.annexb, scratch_.annexb_cap,
                                          &info);
    if (ops_.unmap_surface_nv12) ops_.unmap_surface_nv12(ops_ctx_, &view);
    if (encoded != kOk || !info.filled_len || !scratch_.annexb || !scratch_.avcc) {
        ++stats_.errors;
        /* 负值按 VT 错误码透传；正值（IOReturn）折成 kVTDeviceFailedErr。 */
        const INT32 vt_err = (encoded != kOk && encoded < 0) ? encoded : kVTDeviceFailedErr;
        EmitDropped(sess, frameId, pixelBufferUUID, vt_err, "enc-encode");
        return;
    }

    /* 设备输出是 Annex-B（可能还带 AUD/起始码）：必须转 4 字节长度前缀的 AVCC/HVCC，
     * 同时把 SPS/PPS/VPS 抽进会话参数集（spec §6.1/§6.2）。 */
    UINTN avccLen = 0;
    BOOL keyframe = false;
    const INT32 converted = ConvertAnnexBToAvcc(sess->codec, scratch_.annexb, info.filled_len,
                                                scratch_.avcc, scratch_.avcc_cap, &avccLen,
                                                &sess->ps, &keyframe);
    if (converted != kOk || !avccLen) {
        ++stats_.errors;
        EmitDropped(sess, frameId, pixelBufferUUID,
                    converted != kOk ? converted : kVTDeviceFailedErr, "annexb-avcc");
        return;
    }
    if (info.is_idr) keyframe = true;

    /* avcC/hvcC 由参数集现场重建（不占 1 KiB/会话的常驻缓冲）。 */
    UINT8 record[kMaxConfigRecord];
    UINTN recordLen = 0;
    if (FirstSps(sess->ps) && FirstPps(sess->ps)) {
        recordLen = BuildConfigurationRecord(sess->ps, record, sizeof record);
    }
    if (!recordLen) {
        ++stats_.errors;
        EmitDropped(sess, frameId, pixelBufferUUID, kVTDeviceFailedErr, "config-record");
        return;
    }

    /* 参数集新/变化 → 先 Efds（guest 用它建 CMFormatDescription），再发帧。 */
    const UINT32 hash = ParamSetsHash(sess->ps);
    if (!sess->efds_sent || hash != sess->config_hash) {
        if (SendEfds(sess, record, recordLen)) {
            sess->efds_sent = true;
            sess->config_hash = hash;
            sess->config_len = UINT32(recordLen);
        }
    }

    SampleBufferParams sample;
    memset(&sample, 0, sizeof sample);
    sample.codec = sess->codec;
    sample.width = sess->width;
    sample.height = sess->height;
    sample.pts = pts;
    sample.duration = duration;
    sample.avcc = scratch_.avcc;
    sample.avccSize = avccLen;
    sample.configRecord = record;
    sample.configSize = recordLen;
    sample.keyframe = keyframe;

    const UINTN sbufLen = BuildSampleBuffer(sample, scratch_.sbuf, scratch_.sbuf_cap);
    if (!sbufLen) {
        ++stats_.errors;
        EmitDropped(sess, frameId, pixelBufferUUID, kVTDeviceFailedErr, "sample-buffer");
        return;
    }
    if (ops_.log && diagFrameOn) {
        ops_.log(ops_ctx_,
                 "efrm #%u frm=%lld pts=%lld raw_pts=%lld/%d(0x%x) force=%u surf=%u err=%d "
                 "fill=%u avcc=%u rec=%u sbuf=%u key=%u",
                 diagFrame, frameId, INT64(CMTimeToMicros(pts)), INT64(pts.value),
                 INT32(pts.timescale), UINT32(pts.flags), forceKeyframe ? 1 : 0,
                 surface_ids[0], error, info.filled_len, UINT32(avccLen), UINT32(recordLen),
                 UINT32(sbufLen), keyframe ? 1u : 0u);
    }
    EmitSample(sess, frameId, pixelBufferUUID, scratch_.sbuf, sbufLen, kOk);
}

/* `epfr`：21H461 `_ParavirtualizedVideoEncoder_PrepareToEncodeFrames`（0x197ae5a78）在首帧
 * 编码前发的同步请求：flags=kFlagRequest、带会话 uuid、空负载，并强制读回 `,err`。
 * H.264 的 configureCompressionSession 不预先调它，于是首帧 efrm 前懒触发；此时若回非 0，
 * guest 侧的 [session+0x60] 就留成 0，首帧直接 -12908（"Encoding task failed"）。
 * HEVC 侧 0x1e1177050 显式调用并忽略返回值，所以 10/10 一直正常 —— 这里必须回 ,err=0。 */
VOID VtParavirtCore::HandleEpfr(VtEncSession *sess, const VtpvHeader &h) {
    /* 两个 enum（VtError / Status）不能在三目里混用（-Werror,-Wdeprecated-enum-compare-conditional）。 */
    const INT32 status = (!sess || sess->invalidated) ? INT32(kVTInvalidSessionErr) : INT32(kOk);
    if (ops_.log) {
        ops_.log(ops_ctx_, "epfr st=%d", status);
    }
    SendStatus(kCCEpfr, kFlagReply, h.uuid, h.requestId, status);
}

VOID VtParavirtCore::HandleEcfr(VtEncSession *sess, const VtpvHeader &h) {
    if (ops_.log) {
        ops_.log(ops_ctx_, "ecfr frames=%u recv=%u emit=%u errs=%u eemt_rep=%u",
                 sess ? sess->frame_count : 0u, stats_.frames_received, stats_.frames_emitted,
                 stats_.errors, stats_.eemt_replies);
    }
    if (sess && sess->has_hw && ops_.enc_flush) {
        (void)ops_.enc_flush(ops_ctx_, sess->hw_slot);
    }
    SendStatus(kCCEcfr, kFlagReply, h.uuid, h.requestId, kOk);
}

VOID VtParavirtCore::HandleEinv(VtEncSession *sess, const VtpvHeader &h) {
    if (ops_.log) {
        ops_.log(ops_ctx_, "einv frames=%u recv=%u emit=%u errs=%u eemt_rep=%u",
                 sess ? sess->frame_count : 0u, stats_.frames_received, stats_.frames_emitted,
                 stats_.errors, stats_.eemt_replies);
    }
    if (sess) {
        CloseHw(sess);
        sess->invalidated = true;
        sess->efds_sent = false;
        SyncActive();
    }
    SendStatus(kCCEinv, kFlagReply, h.uuid, h.requestId, kOk);
}

VOID VtParavirtCore::HandleMinusEnc(VtEncSession *sess) {
    /* `-enc` 不等应答（VtHost.cpp:2893 只 teardown + 删会话）。 */
    if (!sess) return;
    if (ops_.log) {
        ops_.log(ops_ctx_, "-enc frames=%u recv=%u emit=%u errs=%u eemt_rep=%u", sess->frame_count,
                 stats_.frames_received, stats_.frames_emitted, stats_.errors,
                 stats_.eemt_replies);
    }
    CloseHw(sess);
    memset(sess, 0, sizeof *sess);
    sess->hw_slot = kNoHwSlot;
    SyncActive();
}

/* ============================== 入口 ================================== */
VOID VtParavirtCore::HandleGuestMessage(const UINT8 *data, UINT32 len, const UINT32 *surface_ids,
                                        UINT32 surface_count) {
    if (!ready_ || !data || len < kVtpvHeaderSize) {
        ++stats_.errors;
        return;
    }
    VtpvHeader header;
    if (!ParseVtpvHeader(data, len, header)) {
        ++stats_.errors;
        return;
    }
    /* flags bit3 == guest 的应答（对我们 Epba/Efds/Eemt 的 ,err）：不回包，但**不再静默**。
     * 非零 ,err 是 guest 侧拒绝我们消息的直接证据；限频（前 4 条任意应答 + 前 16 条非零）。 */
    if (header.flags & kFlagGuestReply) {
        INT32 replyError = -1;
        (void)ParaS32(data, len, kCCErr, replyError);
        /* v158：单独数 Eemt 的应答。Eemt 是 host→guest 的**唯一**异步数据通道，
         * 它有没有被 guest 接住（且 ,err==0）是“码流到底进没进解码器”的直接证据。 */
        if (header.type == kCCEemt) ++stats_.eemt_replies;
        if (ops_.log) {
            const BOOL logIt = (replyError != 0 && diag_guest_reply_nonzero_ < 16) ||
                               diag_guest_reply_total_ < 4;
            if (logIt) {
                if (replyError != 0) ++diag_guest_reply_nonzero_;
                ++diag_guest_reply_total_;
                ops_.log(ops_ctx_, "guest-reply %c%c%c%c err=%d req=%llu eemt_rep=%u",
                         UINT8(header.type >> 24), UINT8(header.type >> 16),
                         UINT8(header.type >> 8), UINT8(header.type), replyError,
                         (unsigned long long)header.requestId, stats_.eemt_replies);
            }
        }
        return;
    }

    VtEncSession *sess = FindSession(header.uuid);
    switch (header.type) {
    case kCCEncs:
        HandleEncs(header);
        break;
    case kCCDecs:
        HandleDecs(header);
        break;
    case kCCPlusEnc:
        HandlePlusEnc(header, data, len);
        break;
    case kCCEset:
        HandleEset(sess, header, data, len);
        break;
    case kCCEcoP:
        HandleEcoP(sess, header, data, len);
        break;
    case kCCEsup:
        HandleEsup(header);
        break;
    case kCCEsta:
        HandleEsta(sess, header, data, len);
        break;
    case kCCEfrm:
        HandleEfrm(sess, header, data, len, surface_ids, surface_count);
        break;
    case kCCEpfr:
        HandleEpfr(sess, header);
        break;
    case kCCEcfr:
        HandleEcfr(sess, header);
        break;
    case kCCEinv:
        HandleEinv(sess, header);
        break;
    case kCCMinusEnc:
        HandleMinusEnc(sess);
        break;
    case kCCBye:
        /* host→guest 的 Bye! 是单向的；guest 发来只表示会话失效 → 清理全部。 */
        Reset();
        break;
    default:
        /* TEcc / TEem / TEsc / TEdc / TE / Efdr 等不进主路径（spec §8 D14）：
         * 必须回一条 ,err 而不是挂着 guest 的同步等待。 */
        if (header.flags & kFlagRequest) {
            SendStatus(header.type, kFlagReply, header.uuid, header.requestId,
                       kVTCouldNotFindVideoEncoderErr);
        }
        /* v159 根因：未知 fourcc（`epfr`）静默落进 default: 变成 -12908，让首帧 efrm 被跳过。
         * 以后任何未知类型都留一条证据，限频前 16 条（不影响协议行为）。 */
        if (ops_.log && diag_unknown_msg_ < 16) {
            ++diag_unknown_msg_;
            ops_.log(ops_ctx_, "unknown %c%c%c%c flags=0x%x req=%llu", UINT8(header.type >> 24),
                     UINT8(header.type >> 16), UINT8(header.type >> 8), UINT8(header.type),
                     header.flags, (unsigned long long)header.requestId);
        }
        break;
    }
}

}  // namespace dagu_video::vtpv
