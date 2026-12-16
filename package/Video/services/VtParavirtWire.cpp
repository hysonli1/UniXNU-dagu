/* VtParavirtWire.cpp —— 线协议 + 码流转换层的实现（freestanding C++17，零静态构造器）
 *
 * 只依赖 <string.h>（memcpy/memcmp/memset/strlen）与 "VtParavirtWire.h"。
 * 没有堆分配、没有函数内 static 对象、没有全局对象：所有状态都在调用方栈上或缓冲区里。
 */
#include "VtParavirtWire.h"

#include <string.h>

namespace dagu_video::vtpv {

namespace {

/* bplist marker 的字节数：count<15 → 1；<256 → 0x?F 0x10 n（3）；否则 0x?F 0x11 n16（4）。 */
UINTN BplistMarkerBytes(UINTN count) {
    if (count < 15) return 1;
    if (count < 256) return 3;
    return 4;
}

UINTN StrLength(const CHAR8 *s) {
    if (!s) return 0;
    UINTN n = 0;
    while (s[n]) ++n;
    return n;
}

}  // namespace

/* ============================== CMTime ================================= */
BOOL ReadCMTimeBE(const UINT8 *p, UINTN size, CMTimeValue &out) {
    if (!p || size < kCMTimeBytes) return false;
    out.value = INT64(LoadBE64(p));
    out.timescale = INT32(LoadBE32(p + 8));
    out.flags = LoadBE32(p + 12);
    out.epoch = INT64(LoadBE64(p + 16));
    return true;
}

UINTN WriteCMTimeBE(UINT8 *out, UINTN capacity, const CMTimeValue &t) {
    if (!out || capacity < kCMTimeBytes) return 0;
    StoreBE64(out, UINT64(t.value));
    StoreBE32(out + 8, UINT32(t.timescale));
    StoreBE32(out + 12, t.flags);
    StoreBE64(out + 16, UINT64(t.epoch));
    return kCMTimeBytes;
}

UINTN WriteCMTimeLE(UINT8 *out, UINTN capacity, const CMTimeValue &t) {
    if (!out || capacity < kCMTimeBytes) return 0;
    StoreLE64(out, UINT64(t.value));
    StoreLE32(out + 8, UINT32(t.timescale));
    StoreLE32(out + 12, t.flags);
    StoreLE64(out + 16, UINT64(t.epoch));
    return kCMTimeBytes;
}

/* ============================ AtomReader =============================== */
AtomReader::AtomReader() : at_(nullptr), end_(nullptr), ok_(true), atEnd_(true) {}

AtomReader::AtomReader(const UINT8 *data, UINTN size) { Reset(data, size); }
AtomReader::AtomReader(ByteSpan span) { Reset(span.data, span.size); }

void AtomReader::Reset(const UINT8 *data, UINTN size) {
    at_ = data;
    end_ = data ? data + size : nullptr;
    ok_ = (data != nullptr) || (size == 0);
    atEnd_ = (size == 0);
}

void AtomReader::Reset(ByteSpan span) { Reset(span.data, span.size); }

BOOL AtomReader::Ok() const { return ok_; }

BOOL AtomReader::Next(Atom &out) {
    if (!ok_ || atEnd_ || !at_) return false;
    const UINTN avail = UINTN(end_ - at_);
    if (avail < kAtomHeaderBytes) {
        ok_ = false;
        return false;
    }
    UINT64 size = LoadBE32(at_);
    const UINT32 type = LoadBE32(at_ + 4);
    UINTN header = kAtomHeaderBytes;
    if (size == 1) { /* 64 位扩展长度 */
        if (avail < kAtomExtHeaderBytes) {
            ok_ = false;
            return false;
        }
        size = LoadBE64(at_ + 8);
        header = kAtomExtHeaderBytes;
    }
    if (size < UINT64(header) || size > UINT64(avail)) {
        ok_ = false;
        return false;
    }
    out.type = type;
    out.body.data = at_ + header;
    out.body.size = UINTN(size - UINT64(header));
    at_ += UINTN(size);
    if (at_ >= end_) atEnd_ = true;
    return true;
}

BOOL AtomReader::Find(UINT32 type, Atom &out) const {
    if (!ok_ || !at_) return false;
    const UINT8 *at = at_;
    const UINT8 *end = end_;
    while (UINTN(end - at) >= kAtomHeaderBytes) {
        UINT64 size = LoadBE32(at);
        const UINT32 t = LoadBE32(at + 4);
        UINTN header = kAtomHeaderBytes;
        if (size == 1) {
            if (UINTN(end - at) < kAtomExtHeaderBytes) return false;
            size = LoadBE64(at + 8);
            header = kAtomExtHeaderBytes;
        }
        if (size < UINT64(header) || size > UINT64(UINTN(end - at))) return false;
        if (t == type) {
            out.type = t;
            out.body.data = at + header;
            out.body.size = UINTN(size - UINT64(header));
            return true;
        }
        at += UINTN(size);
    }
    return false;
}

ByteSpan AtomReader::Remaining() const {
    ByteSpan span;
    span.data = nullptr;
    span.size = 0;
    if (!ok_ || !at_) return span;
    span.data = at_;
    span.size = UINTN(end_ - at_);
    return span;
}

BOOL AtomReader::Skip(UINTN bytes) {
    if (!ok_ || !at_) return false;
    if (bytes > UINTN(end_ - at_)) {
        ok_ = false;
        return false;
    }
    at_ += bytes;
    if (at_ >= end_) atEnd_ = true;
    return true;
}

/* ============================== para ================================== */
BOOL FindPara(const UINT8 *message, UINTN size, UINT32 key, Para &out) {
    if (!message || size < kAtomHeaderBytes) return false;
    AtomReader reader(message, size);
    Atom atom;
    while (reader.Next(atom)) {
        /* `para` 原子的 body = key(4) + type(4) + value：原子头那 8 B 已被 AtomReader 剥掉。 */
        if (atom.type != kCCPara || atom.body.size < 8) continue;
        if (LoadBE32(atom.body.data) != key) continue;
        out.key = key;
        out.type = LoadBE32(atom.body.data + 4);
        out.value.data = atom.body.data + 8;
        out.value.size = atom.body.size - 8;
        return true;
    }
    return false;
}

BOOL FindPara(ByteSpan message, UINT32 key, Para &out) {
    return FindPara(message.data, message.size, key, out);
}

BOOL ParaS32(const UINT8 *message, UINTN size, UINT32 key, INT32 &value) {
    Para p;
    if (!FindPara(message, size, key, p) || p.value.size < 4) return false;
    if (p.type != kTypeS32 && p.type != kTypeU32) return false;
    value = INT32(LoadBE32(p.value.data));
    return true;
}

BOOL ParaU32(const UINT8 *message, UINTN size, UINT32 key, UINT32 &value) {
    Para p;
    if (!FindPara(message, size, key, p) || p.value.size < 4) return false;
    if (p.type != kTypeU32 && p.type != kTypeS32) return false;
    value = LoadBE32(p.value.data);
    return true;
}

BOOL ParaS64(const UINT8 *message, UINTN size, UINT32 key, INT64 &value) {
    Para p;
    if (!FindPara(message, size, key, p) || p.type != kTypeS64 || p.value.size < 8) return false;
    value = INT64(LoadBE64(p.value.data));
    return true;
}

BOOL ParaUUID(const UINT8 *message, UINTN size, UINT32 key, UINT8 out[16]) {
    Para p;
    if (!out || !FindPara(message, size, key, p) || p.type != kTypeUui || p.value.size < 16) return false;
    memcpy(out, p.value.data, 16);
    return true;
}

BOOL ParaBytes(const UINT8 *message, UINTN size, UINT32 key, UINT32 expectedType, ByteSpan &out) {
    out.data = nullptr;
    out.size = 0;
    Para p;
    if (!FindPara(message, size, key, p) || p.type != expectedType) return false;
    out = p.value;
    return true;
}

BOOL ParaPlist(const UINT8 *message, UINTN size, UINT32 key, ByteSpan &out) {
    return ParaBytes(message, size, key, kTypePls, out);
}

/* ============================== vtpv 头 =============================== */
UINTN WriteVtpvHeader(UINT8 *out, UINTN capacity, const UINT8 uuid[16], UINT32 type,
                      UINT32 flags, UINT64 requestId) {
    if (!out || !uuid || capacity < kVtpvHeaderSize) return 0;
    memset(out, 0, kVtpvHeaderSize);
    StoreBE32(out, kVtpvHeaderSize);
    StoreBE32(out + 4, kCCVtpv);
    StoreBE32(out + 8, type);
    StoreBE32(out + 12, flags);
    memcpy(out + 16, uuid, 16);
    StoreBE64(out + 32, requestId);
    return kVtpvHeaderSize;
}

BOOL ParseVtpvHeader(const UINT8 *message, UINTN size, VtpvHeader &out) {
    if (!message || size < kVtpvHeaderSize) return false;
    if (LoadBE32(message) != kVtpvHeaderSize) return false;
    if (LoadBE32(message + 4) != kCCVtpv) return false;
    out.size = kVtpvHeaderSize;
    out.type = LoadBE32(message + 8);
    out.flags = LoadBE32(message + 12);
    memcpy(out.uuid, message + 16, 16);
    out.requestId = LoadBE64(message + 32);
    out.reserved = LoadBE64(message + 40);
    return true;
}

/* ============================ AtomWriter ============================== */
AtomWriter::AtomWriter()
    : out_(nullptr), cap_(0), len_(0), good_(false), depth_(0), paraDepth_(0) {
    for (UINTN i = 0; i < kAtomMaxDepth; ++i) {
        stack_[i] = 0;
        paraStart_[i] = 0;
    }
}

AtomWriter::AtomWriter(UINT8 *buffer, UINTN capacity) {
    for (UINTN i = 0; i < kAtomMaxDepth; ++i) {
        stack_[i] = 0;
        paraStart_[i] = 0;
    }
    out_ = buffer;
    cap_ = capacity;
    len_ = 0;
    good_ = (buffer != nullptr) && (capacity >= kAtomHeaderBytes);
    depth_ = 0;
    paraDepth_ = 0;
}

void AtomWriter::Reset(UINT8 *buffer, UINTN capacity) {
    out_ = buffer;
    cap_ = capacity;
    len_ = 0;
    good_ = (buffer != nullptr) && (capacity >= kAtomHeaderBytes);
    depth_ = 0;
    paraDepth_ = 0;
}

BOOL AtomWriter::Ok() const { return good_; }
UINTN AtomWriter::Size() const { return len_; }
UINTN AtomWriter::Depth() const { return depth_; }

BOOL AtomWriter::Append(const void *data, UINTN size) {
    if (!good_) return false;
    if (size > cap_ - len_ || (size && !data)) {
        good_ = false;
        return false;
    }
    if (size) memcpy(out_ + len_, data, size);
    len_ += size;
    return true;
}

BOOL AtomWriter::Pad(UINTN size) {
    if (!good_) return false;
    if (size > cap_ - len_) {
        good_ = false;
        return false;
    }
    memset(out_ + len_, 0, size);
    len_ += size;
    return true;
}

BOOL AtomWriter::Patch32(UINTN at, UINT32 value) {
    if (!good_ || at + 4 > len_) {
        good_ = false;
        return false;
    }
    StoreBE32(out_ + at, value);
    return true;
}

BOOL AtomWriter::Header(UINT32 type, UINT32 flags, const UINT8 uuid[16], UINT64 requestId) {
    if (!good_ || !uuid || len_ != 0 || depth_ != 0) {
        good_ = false;
        return false;
    }
    if (!Pad(kVtpvHeaderSize)) return false;
    StoreBE32(out_, kVtpvHeaderSize);
    StoreBE32(out_ + 4, kCCVtpv);
    StoreBE32(out_ + 8, type);
    StoreBE32(out_ + 12, flags);
    memcpy(out_ + 16, uuid, 16);
    StoreBE64(out_ + 32, requestId);
    return true;
}

BOOL AtomWriter::BeginAtom(UINT32 type) {
    if (!good_ || depth_ >= kAtomMaxDepth) {
        good_ = false;
        return false;
    }
    const UINTN at = len_;
    if (!Pad(kAtomHeaderBytes)) return false;
    StoreBE32(out_ + at + 4, type);
    stack_[depth_++] = at;
    return true;
}

BOOL AtomWriter::EndAtom() {
    if (!good_ || depth_ == 0 || paraDepth_ != 0) {
        good_ = false;
        return false;
    }
    --depth_;
    return Patch32(stack_[depth_], UINT32(len_ - stack_[depth_]));
}

BOOL AtomWriter::Bytes(const void *data, UINTN size) { return Append(data, size); }

BOOL AtomWriter::Leaf(UINT32 type, const void *data, UINTN size) {
    if (!BeginAtom(type)) return false;
    if (!Append(data, size)) return false;
    return EndAtom();
}

BOOL AtomWriter::U32(UINT32 v) {
    UINT8 b[4];
    StoreBE32(b, v);
    return Append(b, 4);
}

BOOL AtomWriter::U32LE(UINT32 v) {
    UINT8 b[4];
    StoreLE32(b, v);
    return Append(b, 4);
}

BOOL AtomWriter::I32(INT32 v) { return U32(UINT32(v)); }

BOOL AtomWriter::I64(INT64 v) {
    UINT8 b[8];
    StoreBE64(b, UINT64(v));
    return Append(b, 8);
}

BOOL AtomWriter::U64(UINT64 v) {
    UINT8 b[8];
    StoreBE64(b, v);
    return Append(b, 8);
}

BOOL AtomWriter::CMTimeBE(const CMTimeValue &t) {
    UINT8 b[kCMTimeBytes];
    if (!WriteCMTimeBE(b, sizeof b, t)) return false;
    return Append(b, kCMTimeBytes);
}

BOOL AtomWriter::CMTimeLE(const CMTimeValue &t) {
    UINT8 b[kCMTimeBytes];
    if (!WriteCMTimeLE(b, sizeof b, t)) return false;
    return Append(b, kCMTimeBytes);
}

BOOL AtomWriter::UUID(const UINT8 u[16]) {
    if (!u) {
        good_ = false;
        return false;
    }
    return Append(u, 16);
}

BOOL AtomWriter::ParaBegin(UINT32 key, UINT32 type) {
    if (!good_ || paraDepth_ != 0) {
        good_ = false;
        return false;
    }
    const UINTN at = len_;
    if (!Pad(kParaHeaderBytes)) return false;
    StoreBE32(out_ + at + 4, kCCPara);
    StoreBE32(out_ + at + 8, key);
    StoreBE32(out_ + at + 12, type);
    paraStart_[0] = at;
    paraDepth_ = 1;
    return true;
}

BOOL AtomWriter::ParaEnd() {
    if (!good_ || paraDepth_ != 1) {
        good_ = false;
        return false;
    }
    paraDepth_ = 0;
    const UINTN at = paraStart_[0];
    return Patch32(at, UINT32(len_ - at));
}

BOOL AtomWriter::ParaBytes(UINT32 key, UINT32 valueType, const void *data, UINTN size) {
    if (!ParaBegin(key, valueType)) return false;
    if (!Append(data, size)) return false;
    return ParaEnd();
}

BOOL AtomWriter::ParaPlist(UINT32 key, const UINT8 *plist, UINTN size) {
    return ParaBytes(key, kTypePls, plist, size);
}

BOOL AtomWriter::ParaS32(UINT32 key, INT32 v) {
    UINT8 b[4];
    StoreBE32(b, UINT32(v));
    return ParaBytes(key, kTypeS32, b, 4);
}

BOOL AtomWriter::ParaU32(UINT32 key, UINT32 v) {
    UINT8 b[4];
    StoreBE32(b, v);
    return ParaBytes(key, kTypeU32, b, 4);
}

BOOL AtomWriter::ParaS64(UINT32 key, INT64 v) {
    UINT8 b[8];
    StoreBE64(b, UINT64(v));
    return ParaBytes(key, kTypeS64, b, 8);
}

BOOL AtomWriter::ParaUUID(UINT32 key, const UINT8 u[16]) {
    if (!u) {
        good_ = false;
        return false;
    }
    return ParaBytes(key, kTypeUui, u, 16);
}

/* `,ui+` 的 UUID 数组（21H461 `_VTParavirtualizationMessageCopyCFUUIDArray`）：payload 是
 * count 段 16 B 裸 UUID 首尾相接，盒长 16 + 16*count。count == 0 或 uuids 为空视为
 * 参数错误（不写空数组——guest 侧会把它当成“无 UUID”与“有 0 个”混淆）。 */
BOOL AtomWriter::ParaUUIDArray(UINT32 key, const UINT8 *uuids, UINT32 count) {
    if (!uuids || !count) {
        good_ = false;
        return false;
    }
    if (!ParaBegin(key, kTypeUiPlus)) return false;
    if (!Append(uuids, UINTN(count) * 16u)) return false;
    return ParaEnd();
}

/* ============================ BplistReader ============================ */
BplistReader::BplistReader()
    : data_(nullptr), size_(0), ok_(false), offsetSize_(0), refSize_(0),
      objects_(0), top_(0), table_(0) {}

BplistReader::BplistReader(const UINT8 *data, UINTN size) {
    data_ = nullptr;
    size_ = 0;
    ok_ = false;
    offsetSize_ = 0;
    refSize_ = 0;
    objects_ = 0;
    top_ = 0;
    table_ = 0;
    Reset(data, size);
}

void BplistReader::Reset(const UINT8 *data, UINTN size) {
    data_ = data;
    size_ = size;
    ok_ = false;
    offsetSize_ = 0;
    refSize_ = 0;
    objects_ = 0;
    top_ = 0;
    table_ = 0;
    if (!data_ || size_ < 8 + 32) return;
    if (memcmp(data_, "bplist00", 8) != 0) return;
    const UINT8 *trailer = data_ + size_ - 32;
    offsetSize_ = trailer[6];
    refSize_ = trailer[7];
    objects_ = LoadBE64(trailer + 8);
    top_ = LoadBE64(trailer + 16);
    table_ = LoadBE64(trailer + 24);
    if (offsetSize_ == 0 || offsetSize_ > 8 || refSize_ == 0 || refSize_ > 8) return;
    if (objects_ == 0 || objects_ > 0x10000u) return;
    if (top_ >= objects_) return;
    if (table_ < 8) return;
    if (table_ + objects_ * UINT64(offsetSize_) > UINT64(size_ - 32)) return;
    ok_ = true;
}

BOOL BplistReader::Ok() const { return ok_; }

BOOL BplistReader::OffsetOf(UINT32 index, UINT32 &out) const {
    if (!ok_ || UINT64(index) >= objects_) return false;
    const UINT64 at = table_ + UINT64(index) * UINT64(offsetSize_);
    if (at + UINT64(offsetSize_) > UINT64(size_ - 32)) return false;
    UINT64 v = 0;
    for (UINT32 i = 0; i < offsetSize_; ++i) v = (v << 8) | UINT64(data_[at + i]);
    if (v >= UINT64(size_ - 32)) return false;
    out = UINT32(v);
    return true;
}

BOOL BplistReader::RefAt(UINTN at, UINT32 &out) const {
    if (!ok_ || at + UINTN(refSize_) > size_ - 32) return false;
    UINT32 v = 0;
    for (UINT32 i = 0; i < refSize_; ++i) v = (v << 8) | UINT32(data_[at + i]);
    out = v;
    return true;
}

BOOL BplistReader::ObjectAt(UINT32 offset, BplistRef &out) const {
    if (!ok_ || UINTN(offset) >= size_ - 32) return false;
    const UINT8 marker = data_[offset];
    BplistKind kind = kBplistUnknown;
    switch (marker >> 4) {
    case 0x0:
        if (marker == 0x08) kind = kBplistFalse;
        else if (marker == 0x09) kind = kBplistTrue;
        else if (marker == 0x00) kind = kBplistNull;
        else kind = kBplistUnknown;
        break;
    case 0x1: kind = kBplistInt; break;
    case 0x2: kind = kBplistReal; break;
    case 0x3: kind = kBplistDate; break;
    case 0x4: kind = kBplistData; break;
    case 0x5: kind = kBplistString; break;
    case 0x6: kind = kBplistString; break;  /* UTF-16：解不了，但种类对 */
    case 0x8: kind = kBplistUid; break;
    case 0xa: kind = kBplistArray; break;
    case 0xc: kind = kBplistSet; break;
    case 0xd: kind = kBplistDict; break;
    default: kind = kBplistUnknown; break;
    }
    out.offset = offset;
    out.kind = kind;
    return kind != kBplistUnknown;
}

BOOL BplistReader::Payload(BplistRef ref, UINT8 &marker, UINT32 &payloadAt, UINT64 &count) const {
    if (!ok_ || UINTN(ref.offset) >= size_ - 32) return false;
    marker = data_[ref.offset];
    const UINT8 high = UINT8(marker >> 4);
    const UINT8 low = UINT8(marker & 0x0f);
    UINTN at = UINTN(ref.offset) + 1;
    count = 0;
    switch (high) {
    case 0x0:
        count = 1;
        break;
    case 0x1:
    case 0x2:
    case 0x3:
        count = UINT64(1) << low;
        break;
    case 0x4:
    case 0x5:
    case 0x6:
    case 0x8:
    case 0xa:
    case 0xc:
    case 0xd:
        if (low == 0x0f) {
            if (at + 1 > size_ - 32) return false;
            const UINT8 intMarker = data_[at];
            if ((intMarker & 0xf0) != 0x10) return false;
            const UINT32 intBytes = UINT32(1) << (intMarker & 0x0f);
            if (intBytes > 8 || at + 1 + intBytes > size_ - 32) return false;
            UINT64 v = 0;
            for (UINT32 i = 0; i < intBytes; ++i) v = (v << 8) | UINT64(data_[at + 1 + i]);
            count = v;
            at += 1 + intBytes;
        } else {
            count = low;
        }
        break;
    default:
        return false;
    }
    if (at > size_ - 32) return false;
    payloadAt = UINT32(at);
    return true;
}

BOOL BplistReader::Root(BplistRef &out) const {
    if (!ok_) return false;
    UINT32 offset = 0;
    if (!OffsetOf(UINT32(top_), offset)) return false;
    return ObjectAt(offset, out);
}

BOOL BplistReader::Kind(BplistRef ref, BplistKind &out) const {
    BplistRef fresh;
    if (!ObjectAt(ref.offset, fresh)) return false;
    out = fresh.kind;
    return true;
}

BOOL BplistReader::GetBool(BplistRef ref, BOOL &out) const {
    BplistRef fresh;
    if (!ObjectAt(ref.offset, fresh)) return false;
    if (fresh.kind == kBplistFalse) {
        out = false;
        return true;
    }
    if (fresh.kind == kBplistTrue) {
        out = true;
        return true;
    }
    return false;
}

BOOL BplistReader::GetInt(BplistRef ref, INT64 &out) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 bytes = 0;
    if (!Payload(ref, marker, payloadAt, bytes)) return false;
    if ((marker >> 4) != 0x1) return false;
    if (bytes == 0 || bytes > 8) return false;
    if (UINT64(payloadAt) + bytes > UINT64(size_ - 32)) return false;
    UINT64 v = 0;
    for (UINT64 i = 0; i < bytes; ++i) v = (v << 8) | UINT64(data_[payloadAt + i]);
    if (bytes < 8) {
        const UINT64 bits = bytes * 8;
        const UINT64 mask = (UINT64(1) << bits) - 1;
        if (v & (UINT64(1) << (bits - 1))) v |= ~mask;
    }
    out = INT64(v);
    return true;
}

BOOL BplistReader::GetRealBits(BplistRef ref, UINT64 &bits, UINT32 &byteCount) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(ref, marker, payloadAt, count)) return false;
    if ((marker >> 4) != 0x2) return false;
    if (count != 4 && count != 8) return false;
    if (UINT64(payloadAt) + count > UINT64(size_ - 32)) return false;
    UINT64 v = 0;
    for (UINT64 i = 0; i < count; ++i) v = (v << 8) | UINT64(data_[payloadAt + i]);
    bits = v;
    byteCount = UINT32(count);
    return true;
}

BOOL BplistReader::GetString(BplistRef ref, const CHAR8 *&text, UINTN &length) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(ref, marker, payloadAt, count)) return false;
    if ((marker >> 4) != 0x5) return false;
    if (UINT64(payloadAt) + count > UINT64(size_ - 32)) return false;
    text = reinterpret_cast<const CHAR8 *>(data_ + payloadAt);
    length = UINTN(count);
    return true;
}

BOOL BplistReader::GetData(BplistRef ref, ByteSpan &out) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(ref, marker, payloadAt, count)) return false;
    if ((marker >> 4) != 0x4) return false;
    if (UINT64(payloadAt) + count > UINT64(size_ - 32)) return false;
    out.data = data_ + payloadAt;
    out.size = UINTN(count);
    return true;
}

BOOL BplistReader::Count(BplistRef ref, UINTN &out) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(ref, marker, payloadAt, count)) return false;
    const UINT8 high = UINT8(marker >> 4);
    if (high != 0x4 && high != 0x5 && high != 0x6 && high != 0xa && high != 0xc && high != 0xd) {
        return false;
    }
    out = UINTN(count);
    return true;
}

BOOL BplistReader::ArrayItem(BplistRef array, UINTN index, BplistRef &out) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(array, marker, payloadAt, count)) return false;
    const UINT8 high = UINT8(marker >> 4);
    if (high != 0xa && high != 0xc) return false;
    if (UINT64(index) >= count) return false;
    UINT32 ref = 0;
    if (!RefAt(UINTN(payloadAt) + index * UINTN(refSize_), ref)) return false;
    UINT32 offset = 0;
    if (!OffsetOf(ref, offset)) return false;
    return ObjectAt(offset, out);
}

BOOL BplistReader::DictKeyAt(BplistRef dict, UINTN index, BplistRef &out) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(dict, marker, payloadAt, count)) return false;
    if ((marker >> 4) != 0xd || UINT64(index) >= count) return false;
    UINT32 ref = 0;
    if (!RefAt(UINTN(payloadAt) + index * UINTN(refSize_), ref)) return false;
    UINT32 offset = 0;
    if (!OffsetOf(ref, offset)) return false;
    return ObjectAt(offset, out);
}

BOOL BplistReader::DictValueAt(BplistRef dict, UINTN index, BplistRef &out) const {
    UINT8 marker = 0;
    UINT32 payloadAt = 0;
    UINT64 count = 0;
    if (!Payload(dict, marker, payloadAt, count)) return false;
    if ((marker >> 4) != 0xd || UINT64(index) >= count) return false;
    UINT32 ref = 0;
    if (!RefAt(UINTN(payloadAt) + (UINTN(count) + index) * UINTN(refSize_), ref)) return false;
    UINT32 offset = 0;
    if (!OffsetOf(ref, offset)) return false;
    return ObjectAt(offset, out);
}

BOOL BplistReader::DictFind(BplistRef dict, const CHAR8 *key, BplistRef &out) const {
    if (!key) return false;
    const UINTN keyLength = StrLength(key);
    UINTN count = 0;
    if (!Count(dict, count)) return false;
    for (UINTN i = 0; i < count; ++i) {
        BplistRef keyRef;
        if (!DictKeyAt(dict, i, keyRef)) continue;
        const CHAR8 *text = nullptr;
        UINTN length = 0;
        if (!GetString(keyRef, text, length)) continue;
        if (length != keyLength || memcmp(text, key, length) != 0) continue;
        return DictValueAt(dict, i, out);
    }
    return false;
}

BOOL BplistReader::GetIntKey(BplistRef dict, const CHAR8 *key, INT64 &out) const {
    BplistRef value;
    if (!DictFind(dict, key, value)) return false;
    return GetInt(value, out);
}

BOOL BplistReader::GetBoolKey(BplistRef dict, const CHAR8 *key, BOOL &out) const {
    BplistRef value;
    if (!DictFind(dict, key, value)) return false;
    return GetBool(value, out);
}

BOOL BplistReader::GetStringKey(BplistRef dict, const CHAR8 *key, const CHAR8 *&text, UINTN &length) const {
    BplistRef value;
    if (!DictFind(dict, key, value)) return false;
    return GetString(value, text, length);
}

BOOL BplistReader::GetDataKey(BplistRef dict, const CHAR8 *key, ByteSpan &out) const {
    BplistRef value;
    if (!DictFind(dict, key, value)) return false;
    return GetData(value, out);
}

/* ============================ BplistWriter ============================ */
BplistWriter::BplistWriter() { Reset(); }

void BplistWriter::Reset() {
    nodeCount_ = 0;
    kidCount_ = 0;
    failed_ = false;
}

BOOL BplistWriter::Ok() const { return !failed_ && nodeCount_ > 0; }

INT32 BplistWriter::Fail() {
    failed_ = true;
    return -1;
}

INT32 BplistWriter::Add(UINT8 kind) {
    if (failed_ || nodeCount_ >= kMaxNodes) return Fail();
    Node &node = nodes_[nodeCount_];
    node.kind = kind;
    node.first = 0;
    node.count = 0;
    node.length = 0;
    node.value = 0;
    node.bytes = nullptr;
    return INT32(nodeCount_++);
}

INT32 BplistWriter::AddBool(BOOL value) { return Add(value ? kBplistTrue : kBplistFalse); }

INT32 BplistWriter::AddInt(INT64 value) {
    const INT32 node = Add(kBplistInt);
    if (node >= 0) nodes_[node].value = value;
    return node;
}

INT32 BplistWriter::AddRealBits(UINT64 bits) {
    const INT32 node = Add(kBplistReal);
    if (node >= 0) nodes_[node].value = INT64(bits);
    return node;
}

INT32 BplistWriter::AddString(const CHAR8 *text) { return AddStringN(text, StrLength(text)); }

INT32 BplistWriter::AddStringN(const CHAR8 *text, UINTN length) {
    if (!text && length) return Fail();
    const INT32 node = Add(kBplistString);
    if (node < 0) return node;
    nodes_[node].bytes = reinterpret_cast<const UINT8 *>(text);
    nodes_[node].length = UINT32(length);
    return node;
}

INT32 BplistWriter::AddData(const void *data, UINTN length) {
    if (!data && length) return Fail();
    const INT32 node = Add(kBplistData);
    if (node < 0) return node;
    nodes_[node].bytes = static_cast<const UINT8 *>(data);
    nodes_[node].length = UINT32(length);
    return node;
}

INT32 BplistWriter::AddArray(const INT32 *items, UINT32 count) {
    if (count && !items) return Fail();
    const INT32 node = Add(kBplistArray);
    if (node < 0) return node;
    if (kidCount_ + count > kMaxKids) return Fail();
    for (UINT32 i = 0; i < count; ++i) {
        if (items[i] < 0 || UINT32(items[i]) >= nodeCount_) return Fail();
    }
    nodes_[node].first = UINT16(kidCount_);
    nodes_[node].count = UINT16(count);
    for (UINT32 i = 0; i < count; ++i) kids_[kidCount_++] = items[i];
    return node;
}

INT32 BplistWriter::AddDict(const INT32 *keys, const INT32 *values, UINT32 count) {
    if (count && (!keys || !values)) return Fail();
    const INT32 node = Add(kBplistDict);
    if (node < 0) return node;
    if (kidCount_ + 2u * count > kMaxKids) return Fail();
    for (UINT32 i = 0; i < count; ++i) {
        if (keys[i] < 0 || values[i] < 0) return Fail();
        if (UINT32(keys[i]) >= nodeCount_ || UINT32(values[i]) >= nodeCount_) return Fail();
    }
    nodes_[node].first = UINT16(kidCount_);
    nodes_[node].count = UINT16(count);
    for (UINT32 i = 0; i < count; ++i) kids_[kidCount_++] = keys[i];
    for (UINT32 i = 0; i < count; ++i) kids_[kidCount_++] = values[i];
    return node;
}

UINTN BplistWriter::Serialize(INT32 top, UINT8 *out, UINTN capacity) const {
    if (failed_ || !out || nodeCount_ == 0 || nodeCount_ > 255) return 0;
    if (top < 0 || UINT32(top) >= nodeCount_) return 0;

    auto markerBytes = [](UINTN count) -> UINTN {
        if (count < 15) return 1;
        if (count < 256) return 3;
        return 4;
    };
    auto objectBytes = [&](UINT32 index) -> UINTN {
        const Node &node = nodes_[index];
        switch (node.kind) {
        case kBplistFalse:
        case kBplistTrue:
            return 1;
        case kBplistInt:
        case kBplistReal:
            return 9;
        case kBplistString:
        case kBplistData:
            return markerBytes(node.length) + UINTN(node.length);
        case kBplistArray:
            return markerBytes(node.count) + UINTN(node.count);
        case kBplistDict:
            return markerBytes(node.count) + 2u * UINTN(node.count);
        default:
            return 0;
        }
    };

    UINTN offsets[kMaxNodes];
    UINTN at = 8; /* "bplist00" */
    for (UINT32 i = 0; i < nodeCount_; ++i) {
        offsets[i] = at;
        const UINTN bytes = objectBytes(i);
        if (!bytes) return 0;
        at += bytes;
    }
    const UINTN table = at;
    UINTN offsetSize = 1;
    if (table > 0x100) offsetSize = 2;
    if (table > 0x10000) offsetSize = 4;
    const UINTN total = table + UINTN(nodeCount_) * offsetSize + 32;
    if (total > capacity) return 0;

    UINTN w = 0;
    auto byte = [&](UINT8 b) {
        if (w < capacity) out[w] = b;
        ++w;
    };
    auto raw = [&](const void *src, UINTN n) {
        if (n && w + n <= capacity) memcpy(out + w, src, n);
        w += n;
    };
    auto marker = [&](UINT8 high, UINTN count) {
        if (count < 15) {
            byte(UINT8(high | UINT8(count)));
            return;
        }
        byte(UINT8(high | 0x0f));
        if (count < 256) {
            byte(0x10);
            byte(UINT8(count));
        } else {
            byte(0x11);
            byte(UINT8(count >> 8));
            byte(UINT8(count));
        }
    };

    raw("bplist00", 8);
    for (UINT32 i = 0; i < nodeCount_; ++i) {
        const Node &node = nodes_[i];
        switch (node.kind) {
        case kBplistFalse:
            byte(0x08);
            break;
        case kBplistTrue:
            byte(0x09);
            break;
        case kBplistInt: {
            UINT8 v[8];
            StoreBE64(v, UINT64(node.value));
            byte(0x13);
            raw(v, 8);
            break;
        }
        case kBplistReal: {
            UINT8 v[8];
            StoreBE64(v, UINT64(node.value));
            byte(0x23);
            raw(v, 8);
            break;
        }
        case kBplistString:
            marker(0x50, node.length);
            raw(node.bytes, node.length);
            break;
        case kBplistData:
            marker(0x40, node.length);
            raw(node.bytes, node.length);
            break;
        case kBplistArray:
            marker(0xa0, node.count);
            for (UINT32 k = 0; k < node.count; ++k) byte(UINT8(kids_[node.first + k]));
            break;
        case kBplistDict:
            marker(0xd0, node.count);
            for (UINT32 k = 0; k < 2u * node.count; ++k) byte(UINT8(kids_[node.first + k]));
            break;
        default:
            return 0;
        }
    }

    for (UINT32 i = 0; i < nodeCount_; ++i) {
        const UINTN value = offsets[i];
        for (UINTN k = offsetSize; k > 0; --k) byte(UINT8(value >> ((k - 1) * 8)));
    }

    UINT8 trailer[32];
    memset(trailer, 0, sizeof trailer);
    trailer[6] = UINT8(offsetSize);
    trailer[7] = 1;
    StoreBE64(trailer + 8, UINT64(nodeCount_));
    StoreBE64(trailer + 16, UINT64(UINT32(top)));
    StoreBE64(trailer + 24, UINT64(table));
    raw(trailer, 32);

    return (w == total) ? total : 0;
}

UINTN BuildTinyPlist(BplistKind kind, const void *data, UINTN length, UINT8 *out, UINTN capacity) {
    if (!out) return 0;
    UINTN payload = 0;
    if (kind == kBplistFalse || kind == kBplistTrue) {
        payload = 0;
    } else if (kind == kBplistString || kind == kBplistData) {
        if (!data && length) return 0;
        payload = length;
    } else {
        return 0;
    }
    const UINTN headerBytes = (kind == kBplistFalse || kind == kBplistTrue) ? 1 : BplistMarkerBytes(payload);
    const UINTN total = 8 + headerBytes + payload + 1 + 32;
    if (total > capacity) return 0;

    UINTN w = 0;
    memcpy(out + w, "bplist00", 8);
    w += 8;
    if (kind == kBplistFalse) {
        out[w++] = 0x08;
    } else if (kind == kBplistTrue) {
        out[w++] = 0x09;
    } else {
        const UINT8 high = (kind == kBplistString) ? 0x50 : 0x40;
        if (payload < 15) {
            out[w++] = UINT8(high | UINT8(payload));
        } else if (payload < 256) {
            out[w++] = UINT8(high | 0x0f);
            out[w++] = 0x10;
            out[w++] = UINT8(payload);
        } else {
            out[w++] = UINT8(high | 0x0f);
            out[w++] = 0x11;
            out[w++] = UINT8(payload >> 8);
            out[w++] = UINT8(payload);
        }
        if (payload) memcpy(out + w, data, payload);
        w += payload;
    }
    const UINTN table = w;
    out[w++] = UINT8(8); /* 唯一对象的偏移 */
    UINT8 trailer[32];
    memset(trailer, 0, sizeof trailer);
    trailer[6] = 1;
    trailer[7] = 1;
    StoreBE64(trailer + 8, 1);
    StoreBE64(trailer + 16, 0);
    StoreBE64(trailer + 24, UINT64(table));
    memcpy(out + w, trailer, 32);
    w += 32;
    return (w == total) ? total : 0;
}


/* ======================= Annex-B / 参数集 / 配置记录 ==================== */
namespace {

/* 单个配置记录（avcC）的上限：23 B 头 + 3 个 array 头 + 3 个参数集槽。 */
constexpr UINT32 kConfigRecordMaxBytes = 23u + 15u + 3u * kMaxParamSetBytes;

/* 去掉 H.264/HEVC 的防竞争字节（00 00 03 → 00 00），得到 RBSP。返回字节数，0 失败。 */
UINTN RemoveEmulationPrevention(const UINT8 *in, UINTN inLength, UINT8 *out, UINTN outCapacity) {
    if (!in || !out || inLength > outCapacity) return 0;
    UINTN w = 0;
    UINT32 zeros = 0;
    for (UINTN i = 0; i < inLength; ++i) {
        const UINT8 b = in[i];
        if (zeros >= 2 && b == 0x03) {
            zeros = 0;
            continue;
        }
        out[w++] = b;
        zeros = (b == 0) ? zeros + 1 : 0;
    }
    return w;
}

struct BitReader {
    const UINT8 *data;
    UINTN        bits;
    UINTN        pos;
};

BOOL BitRead(BitReader &br, UINTN count, UINT32 &value) {
    if (count > 32 || br.pos + count > br.bits) return false;
    UINT32 v = 0;
    for (UINTN i = 0; i < count; ++i) {
        const UINTN bit = br.pos + i;
        v = (v << 1) | ((UINT32(br.data[bit >> 3]) >> (7 - (bit & 7))) & 1u);
    }
    br.pos += count;
    value = v;
    return true;
}

BOOL BitSkip(BitReader &br, UINTN count) {
    if (br.pos + count > br.bits) return false;
    br.pos += count;
    return true;
}

/* ue(v)：前导 0 的个数 k，再读 k 位后缀，值 = 2^k - 1 + 后缀。 */
BOOL BitReadUE(BitReader &br, UINT32 &value) {
    UINTN zeros = 0;
    for (;;) {
        if (br.pos >= br.bits) return false;
        const UINTN bit = br.pos;
        const UINT32 b = (UINT32(br.data[bit >> 3]) >> (7 - (bit & 7))) & 1u;
        ++br.pos;
        if (b) break;
        ++zeros;
        if (zeros > 31) return false;
    }
    UINT32 suffix = 0;
    if (zeros && !BitRead(br, zeros, suffix)) return false;
    value = (UINT32(1) << zeros) - 1u + suffix;
    return true;
}

/* 把一个参数集存进定长槽位（同内容去重）。槽满时淘汰最旧的一条（slots[0] 左移），
 * 最新一条永远落在 slots[count-1]：真实码流在参数切换时可以连续给出多个 SPS/PPS/VPS，
 * 旧实现（count >= 2 就返回 kErrTooManyParams）会让第 3 个参数集把整帧打成丢弃，
 * 会话随后被 guest 判死。 */
INT32 StoreParamSet(NalUnit *slots, UINT8 &count, const UINT8 *nal, UINTN size) {
    if (!slots || !nal || !size) return kErrNull;
    if (size > kMaxParamSetBytes) return kErrParamSetTooLarge;
    for (UINT8 i = 0; i < count && i < kMaxParamSetCount; ++i) {
        if (UINTN(slots[i].size) == size && memcmp(slots[i].bytes, nal, size) == 0) return kOk;
    }
    if (count >= kMaxParamSetCount) {
        for (UINT8 i = 1; i < kMaxParamSetCount; ++i) slots[i - 1] = slots[i];
        count = kMaxParamSetCount;
        memcpy(slots[count - 1].bytes, nal, size);
        slots[count - 1].size = UINT32(size);
        return kOk;
    }
    memcpy(slots[count].bytes, nal, size);
    slots[count].size = UINT32(size);
    ++count;
    return kOk;
}

BOOL WriteStringKey(AtomWriter &writer, const CHAR8 *key, UINT8 *scratch, UINTN scratchSize) {
    const UINTN size = BuildTinyPlist(kBplistString, key, StrLength(key), scratch, scratchSize);
    if (!size) return false;
    return writer.Leaf(kCCStrk, scratch, size);
}

}  // namespace

void ParamSetsClear(ParamSets &ps) { memset(&ps, 0, sizeof(ParamSets)); }

const NalUnit *FirstVps(const ParamSets &ps) { return ps.vpsCount ? &ps.vps[0] : nullptr; }
const NalUnit *FirstSps(const ParamSets &ps) { return ps.spsCount ? &ps.sps[0] : nullptr; }
const NalUnit *FirstPps(const ParamSets &ps) { return ps.ppsCount ? &ps.pps[0] : nullptr; }

/* 真正的实现：paramSets 必须非空（两个调用入口保证）。这样 6 KiB 级的临时 ParamSets
 * 只在“调用方不需要参数集”的路径上出现；内核里 HandleEfrm 总是传会话自己的 ps，
 * 不会把这份大对象压进 16 KiB 的内核调用栈。 */
static INT32 ConvertAnnexBToAvccImpl(UINT32 codec, const UINT8 *in, UINTN inLength,
                                     UINT8 *out, UINTN outCapacity, UINTN *outLength,
                                     ParamSets *paramSets, BOOL *isKeyframe) {
    if (outLength) *outLength = 0;
    if (isKeyframe) *isKeyframe = false;
    /* paramSets 不清零：调用方 ParamSetsClear 一次后可跨帧复用（= sheng 的会话行为），
     * 本函数只增补本帧出现的参数集。 */
    ParamSets &sets = *paramSets;
    if (!in || !out) return kErrNull;
    if (inLength == 0) return kErrBadBitstream;
    if (outCapacity == 0) return kErrTooSmall;
    if (codec != kCCAvc1 && codec != kCCAvc3 && !IsHevcCodec(codec)) return kErrBadCodec;

    const BOOL hevc = IsHevcCodec(codec);
    sets.isHevc = hevc;
    UINTN pos = 0;
    UINTN written = 0;
    UINTN nalCount = 0;
    BOOL key = false;

    while (pos + 3 <= inLength) {
        if (!(in[pos] == 0 && in[pos + 1] == 0 && in[pos + 2] == 1)) {
            ++pos;
            continue;
        }
        const UINTN nalStart = pos + 3;
        UINTN next = nalStart;
        while (next + 3 <= inLength) {
            if (in[next] == 0 && in[next + 1] == 0 &&
                (in[next + 2] == 1 || (in[next + 2] == 0 && next + 4 <= inLength && in[next + 3] == 1))) {
                break;
            }
            ++next;
        }
        const UINTN nalEnd = (next + 3 <= inLength) ? next : inLength;
        pos = nalEnd;
        if (nalEnd <= nalStart) continue;   /* 连续起始码：空 NAL，跳过 */
        const UINT8 *nal = in + nalStart;
        UINTN nalSize = nalEnd - nalStart;
        /* 起始码前/流尾的 trailing_zero_8bits 不属于 NAL（RBSP 末字节必非 0）。 */
        while (nalSize && nal[nalSize - 1] == 0) --nalSize;
        if (!nalSize) continue;
        ++nalCount;

        const UINT32 type = hevc ? ((UINT32(nal[0]) >> 1) & 0x3fu) : (UINT32(nal[0]) & 0x1fu);

        INT32 status = kOk;
        if (hevc) {
            if (type == 32) {
                status = StoreParamSet(sets.vps, sets.vpsCount, nal, nalSize);
                if (status != kOk) return status;
                continue;
            }
            if (type == 33) {
                status = StoreParamSet(sets.sps, sets.spsCount, nal, nalSize);
                if (status != kOk) return status;
                continue;
            }
            if (type == 34) {
                status = StoreParamSet(sets.pps, sets.ppsCount, nal, nalSize);
                if (status != kOk) return status;
                continue;
            }
            if (type == 35 || type == 38) continue;   /* AUD / filler */
            if (type >= 19 && type <= 21) key = true;
        } else {
            if (type == 7) {
                status = StoreParamSet(sets.sps, sets.spsCount, nal, nalSize);
                if (status != kOk) return status;
                continue;
            }
            if (type == 8) {
                status = StoreParamSet(sets.pps, sets.ppsCount, nal, nalSize);
                if (status != kOk) return status;
                continue;
            }
            if (type == 9 || type == 12) continue;    /* AUD / filler */
            if (type == 5) key = true;
        }

        if (written + 4 + nalSize > outCapacity) {
            if (outLength) *outLength = 0;
            return kErrTooSmall;
        }
        StoreBE32(out + written, UINT32(nalSize));
        memcpy(out + written + 4, nal, nalSize);
        written += 4 + nalSize;
    }

    if (nalCount == 0) return kErrBadBitstream;
    if (outLength) *outLength = written;
    if (isKeyframe) *isKeyframe = key;
    return kOk;
}

/* 公开入口：paramSets 为空时用本地临时容器（仅测试/一次性转换会用，内核路径不走这里）。 */
INT32 ConvertAnnexBToAvcc(UINT32 codec, const UINT8 *in, UINTN inLength,
                          UINT8 *out, UINTN outCapacity, UINTN *outLength,
                          ParamSets *paramSets, BOOL *isKeyframe) {
    if (paramSets) {
        return ConvertAnnexBToAvccImpl(codec, in, inLength, out, outCapacity, outLength, paramSets,
                                       isKeyframe);
    }
    ParamSets local;
    ParamSetsClear(local);
    return ConvertAnnexBToAvccImpl(codec, in, inLength, out, outCapacity, outLength, &local,
                                   isKeyframe);
}

UINTN BuildAvcC(const UINT8 *sps, UINTN spsLength, const UINT8 *pps, UINTN ppsLength,
                UINT8 *out, UINTN capacity) {
    if (!sps || !pps || !out) return 0;
    if (spsLength < 4 || ppsLength == 0) return 0;
    if (spsLength > 0xffffu || ppsLength > 0xffffu) return 0;
    const UINTN total = 11 + spsLength + ppsLength;
    if (total > capacity) return 0;
    UINTN at = 0;
    out[at++] = 1;              /* configurationVersion */
    out[at++] = sps[1];         /* AVCProfileIndication */
    out[at++] = sps[2];         /* profile_compatibility */
    out[at++] = sps[3];         /* AVCLevelIndication */
    out[at++] = 0xff;           /* 6 位保留 + lengthSizeMinusOne = 3（4 字节长度） */
    out[at++] = 0xe1;           /* 3 位保留 + numOfSequenceParameterSets = 1 */
    StoreBE16(out + at, UINT16(spsLength));
    at += 2;
    memcpy(out + at, sps, spsLength);
    at += spsLength;
    out[at++] = 1;              /* numOfPictureParameterSets */
    StoreBE16(out + at, UINT16(ppsLength));
    at += 2;
    memcpy(out + at, pps, ppsLength);
    at += ppsLength;
    return at;
}

BOOL ParseHvcSpsParams(const UINT8 *sps, UINTN spsLength, HvcSpsParams &out) {
    memset(&out, 0, sizeof(HvcSpsParams));
    out.chromaFormat = 1;
    out.numTemporalLayers = 1;
    out.temporalIdNested = true;
    out.parsed = false;
    if (!sps || spsLength < 3 + 12) return false;

    UINT8 rbsp[kMaxParamSetBytes];
    const UINTN n = RemoveEmulationPrevention(sps, spsLength, rbsp, sizeof rbsp);
    if (n < 3 + 12) return false;

    BitReader br;
    br.data = rbsp;
    br.bits = n * 8;
    br.pos = 16;   /* 跳过 2 B NAL 头（forbidden/type/layer/tid） */
    UINT32 vpsId = 0;
    UINT32 maxSubLayersMinus1 = 0;
    UINT32 nesting = 0;
    if (!BitRead(br, 4, vpsId)) return false;
    if (!BitRead(br, 3, maxSubLayersMinus1)) return false;
    if (!BitRead(br, 1, nesting)) return false;
    if (maxSubLayersMinus1 > 6) return false;

    /* 通用 profile_tier_level 的 12 B 恰好从 RBSP 第 3 字节开始（此前 8 bit 已对齐）。 */
    for (UINT32 i = 0; i < 12; ++i) out.generalProfileTierLevel[i] = rbsp[3 + i];
    if (!BitSkip(br, 96)) return false;

    UINT32 profilePresent[6] = {0, 0, 0, 0, 0, 0};
    UINT32 levelPresent[6] = {0, 0, 0, 0, 0, 0};
    if (maxSubLayersMinus1 > 0) {
        for (UINT32 i = 0; i < maxSubLayersMinus1; ++i) {
            if (!BitRead(br, 1, profilePresent[i])) return false;
            if (!BitRead(br, 1, levelPresent[i])) return false;
        }
        for (UINT32 i = maxSubLayersMinus1; i < 8; ++i) {
            UINT32 reserved = 0;
            if (!BitRead(br, 2, reserved)) return false;
        }
        for (UINT32 i = 0; i < maxSubLayersMinus1; ++i) {
            if (profilePresent[i] && !BitSkip(br, 88)) return false;
            if (levelPresent[i] && !BitSkip(br, 8)) return false;
        }
    }

    UINT32 spsId = 0;
    UINT32 chroma = 0;
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 conform = 0;
    if (!BitReadUE(br, spsId)) return false;
    if (!BitReadUE(br, chroma)) return false;
    if (chroma == 3) {
        UINT32 separateColourPlane = 0;
        if (!BitRead(br, 1, separateColourPlane)) return false;
    }
    if (!BitReadUE(br, width) || !BitReadUE(br, height)) return false;
    if (!BitRead(br, 1, conform)) return false;
    if (conform) {
        UINT32 left = 0, right = 0, top = 0, bottom = 0;
        if (!BitReadUE(br, left) || !BitReadUE(br, right) || !BitReadUE(br, top) || !BitReadUE(br, bottom)) {
            return false;
        }
    }
    UINT32 depthLuma = 0;
    UINT32 depthChroma = 0;
    if (!BitReadUE(br, depthLuma) || !BitReadUE(br, depthChroma)) return false;
    if (chroma > 3 || depthLuma > 7 || depthChroma > 7) return false;

    out.chromaFormat = UINT8(chroma);
    out.bitDepthLumaMinus8 = UINT8(depthLuma);
    out.bitDepthChromaMinus8 = UINT8(depthChroma);
    out.numTemporalLayers = UINT8(maxSubLayersMinus1 + 1);
    out.temporalIdNested = nesting != 0;
    out.parsed = true;
    return true;
}

UINTN BuildHvcC(const UINT8 *vps, UINTN vpsLength, const UINT8 *sps, UINTN spsLength,
                const UINT8 *pps, UINTN ppsLength, UINT8 *out, UINTN capacity) {
    if (!vps || !sps || !pps || !out) return 0;
    if (vpsLength == 0 || spsLength < 15 || ppsLength == 0) return 0;
    if (vpsLength > 0xffffu || spsLength > 0xffffu || ppsLength > 0xffffu) return 0;

    HvcSpsParams params;
    if (!ParseHvcSpsParams(sps, spsLength, params)) {
        /* 异常码流：退化为 sheng 的固定值（4:2:0 8-bit、1 个时间层、PTL 取原始字节）。 */
        memset(&params, 0, sizeof(HvcSpsParams));
        for (UINT32 i = 0; i < 12; ++i) params.generalProfileTierLevel[i] = sps[3 + i];
        params.chromaFormat = 1;
        params.bitDepthLumaMinus8 = 0;
        params.bitDepthChromaMinus8 = 0;
        params.numTemporalLayers = 1;
        params.temporalIdNested = true;
    }

    const UINTN total = 23 + 15 + vpsLength + spsLength + ppsLength;
    if (total > capacity) return 0;

    UINTN at = 0;
    out[at++] = 1;                                    /* configurationVersion */
    memcpy(out + at, params.generalProfileTierLevel, 12);
    at += 12;
    out[at++] = 0xf0;                                 /* 4 位保留 + min_spatial_segmentation_idc 高 4 位 */
    out[at++] = 0x00;
    out[at++] = 0xfc;                                 /* 6 位保留 + parallelismType = 0 */
    out[at++] = UINT8(0xfc | (params.chromaFormat & 0x03u));  /* 6 位保留 + chromaFormat（4:2:0 = 1 → 0xFD） */
    out[at++] = UINT8(0xf8 | (params.bitDepthLumaMinus8 & 0x07u));
    out[at++] = UINT8(0xf8 | (params.bitDepthChromaMinus8 & 0x07u));
    out[at++] = 0;                                    /* avgFrameRate 16 bit */
    out[at++] = 0;
    UINT8 layers = params.numTemporalLayers;
    if (layers == 0) layers = 1;
    if (layers > 7) layers = 7;
    out[at++] = UINT8(((layers & 0x07u) << 3) | (params.temporalIdNested ? 0x04u : 0x00u) | 0x03u);
    out[at++] = 3;                                    /* numOfArrays */

    struct ArrayDesc {
        UINT8        type;
        const UINT8 *nal;
        UINTN        size;
    };
    const ArrayDesc arrays[3] = {
        {32, vps, vpsLength},
        {33, sps, spsLength},
        {34, pps, ppsLength},
    };
    for (UINT32 i = 0; i < 3; ++i) {
        out[at++] = UINT8(0x80u | arrays[i].type);    /* array_completeness = 1 + NAL_unit_type */
        out[at++] = 0;
        out[at++] = 1;                                /* numNalus */
        StoreBE16(out + at, UINT16(arrays[i].size));
        at += 2;
        memcpy(out + at, arrays[i].nal, arrays[i].size);
        at += arrays[i].size;
    }
    return at;
}

UINTN BuildConfigurationRecord(const ParamSets &paramSets, UINT8 *out, UINTN capacity) {
    /* 取**最新**的参数集（slots[count-1]）：StoreParamSet 槽满时淘汰最旧的一条，
     * 最新一条永远在末尾。只有一个参数集时与 First* 完全等价。 */
    const NalUnit *sps = paramSets.spsCount
                             ? &paramSets.sps[(paramSets.spsCount > kMaxParamSetCount)
                                                  ? kMaxParamSetCount - 1
                                                  : paramSets.spsCount - 1]
                             : nullptr;
    const NalUnit *pps = paramSets.ppsCount
                             ? &paramSets.pps[(paramSets.ppsCount > kMaxParamSetCount)
                                                  ? kMaxParamSetCount - 1
                                                  : paramSets.ppsCount - 1]
                             : nullptr;
    if (!sps || !pps) return 0;
    if (paramSets.isHevc) {
        const NalUnit *vps = paramSets.vpsCount
                                 ? &paramSets.vps[(paramSets.vpsCount > kMaxParamSetCount)
                                                      ? kMaxParamSetCount - 1
                                                      : paramSets.vpsCount - 1]
                                 : nullptr;
        if (!vps) return 0;
        return BuildHvcC(vps->bytes, vps->size, sps->bytes, sps->size, pps->bytes, pps->size, out, capacity);
    }
    return BuildAvcC(sps->bytes, sps->size, pps->bytes, pps->size, out, capacity);
}

/* ========================= 编码器消息构造器 ============================ */
UINTN BuildEncsReply(const UINT8 uuid[16], UINT64 requestId, BOOL includeHevc,
                     UINT8 *out, UINTN capacity) {
    if (!uuid || !out) return 0;
    UINT8 plist[768];
    BplistWriter writer;
    struct Entry {
        UINT32       codec;
        const CHAR8 *name;
        const CHAR8 *identifier;
        const CHAR8 *description;
    };
    const Entry table[2] = {
        {kCCAvc1, "H.264", "com.unixnu.videoencoder.iris.avc", "UniXNU Video Encoder - AVC (iris)"},
        {kCCHvc1, "HEVC", "com.unixnu.videoencoder.iris.hevc", "UniXNU Video Encoder - HEVC (iris)"},
    };
    const UINT32 entryCount = includeHevc ? 2u : 1u;
    INT32 entries[2] = {0, 0};
    for (UINT32 i = 0; i < entryCount; ++i) {
        const INT32 keys[6] = {
            writer.AddString("VTCodecType"),
            writer.AddString("VTRating"),
            writer.AddString("VTCodecName"),
            writer.AddString("CMClassImplementationName"),
            writer.AddString("CMClassImplementationID"),
            writer.AddString("VTHostEncoderID"),
        };
        const INT32 values[6] = {
            writer.AddInt(INT64(table[i].codec)),
            writer.AddInt(400),
            writer.AddString(table[i].name),
            writer.AddString(table[i].description),
            writer.AddString(table[i].identifier),
            writer.AddString(table[i].identifier),
        };
        entries[i] = writer.AddDict(keys, values, 6);
    }
    const INT32 list = writer.AddArray(entries, entryCount);
    if (!writer.Ok() || list < 0) return 0;
    const UINTN plistSize = writer.Serialize(list, plist, sizeof plist);
    if (!plistSize) return 0;

    AtomWriter message(out, capacity);
    if (!message.Header(kCCEncs, kFlagReply, uuid, requestId)) return 0;
    if (!message.ParaPlist(kCCEnc, plist, plistSize)) return 0;
    if (!message.ParaU32(kCCVer, kProtocolVersion)) return 0;
    return message.Ok() ? message.Size() : 0;
}

UINTN BuildDecsEmptyReply(const UINT8 uuid[16], UINT64 requestId, UINT8 *out, UINTN capacity) {
    if (!uuid || !out) return 0;
    UINT8 plist[128];
    BplistWriter writer;
    const INT32 list = writer.AddArray(nullptr, 0);
    if (!writer.Ok() || list < 0) return 0;
    const UINTN plistSize = writer.Serialize(list, plist, sizeof plist);
    if (!plistSize) return 0;

    AtomWriter message(out, capacity);
    if (!message.Header(kCCDecs, kFlagReply, uuid, requestId)) return 0;
    if (!message.ParaPlist(kCCDec, plist, plistSize)) return 0;
    if (!message.ParaU32(kCCVer, kProtocolVersion)) return 0;
    return message.Ok() ? message.Size() : 0;
}

UINTN BuildStatusReply(UINT32 type, UINT32 flags, const UINT8 uuid[16], UINT64 requestId,
                       INT32 error, UINT8 *out, UINTN capacity) {
    if (!uuid || !out) return 0;
    AtomWriter message(out, capacity);
    if (!message.Header(type, flags, uuid, requestId)) return 0;
    if (!message.ParaS32(kCCErr, error)) return 0;
    return message.Ok() ? message.Size() : 0;
}

UINTN BuildPlusEncReply(const UINT8 uuid[16], UINT64 requestId, INT32 error,
                        UINT8 *out, UINTN capacity) {
    if (!uuid || !out) return 0;
    AtomWriter message(out, capacity);
    if (!message.Header(kCCPlusEnc, kFlagReply, uuid, requestId)) return 0;
    if (!message.ParaS32(kCCErr, error)) return 0;
    if (!message.ParaU32(kCCVer, kProtocolVersion)) return 0;
    return message.Ok() ? message.Size() : 0;
}

UINTN BuildEfrmReply(const UINT8 uuid[16], UINT64 requestId, INT32 error,
                     UINT8 *out, UINTN capacity) {
    if (!uuid || !out) return 0;
    AtomWriter message(out, capacity);
    if (!message.Header(kCCEfrm, kFlagReply, uuid, requestId)) return 0;
    if (!message.ParaS32(kCCErr, error)) return 0;
    if (!message.ParaU32(kCCInf, 1)) return 0;
    return message.Ok() ? message.Size() : 0;
}

UINTN BuildEpbaMessage(const UINT8 uuid[16], UINT64 requestId, UINT32 width, UINT32 height,
                       UINT8 *out, UINTN capacity) {
    if (!uuid || !out) return 0;
    UINT8 plist[512];
    BplistWriter writer;
    /* 21H461 `RTCVideoEncoderH264::resetCompressionSessionIfNeededWithFrame:` 会拿帧的
     * pixelFormat（Safari Canvas `VideoFrame` 是 `420f`，`420v` 是 AVFoundation 常见形态）
     * 与 Epba 的 PixelFormatType 数组比对，不命中就拆毁重建整个压缩会话。两者在
     * MapSurfaceThunk 里都按 plane0/plane1 几何支持，所以两个都声明。 */
    const INT32 formatList[2] = {writer.AddInt(INT64(kCC420v)),
                                 writer.AddInt(INT64(kCC420f))};
    const INT32 formats = writer.AddArray(formatList, 2);
    const INT32 emptyDict = writer.AddDict(nullptr, nullptr, 0);
    const INT32 keys[6] = {
        writer.AddString("Width"),
        writer.AddString("Height"),
        writer.AddString("PixelFormatType"),
        writer.AddString("BytesPerRowAlignment"),
        writer.AddString("PlaneAlignment"),
        writer.AddString("IOSurfaceProperties"),
    };
    const INT32 values[6] = {
        writer.AddInt(INT64(width)),
        writer.AddInt(INT64(height)),
        formats,
        writer.AddInt(64),
        writer.AddInt(64),
        emptyDict,
    };
    const INT32 attributes = writer.AddDict(keys, values, 6);
    if (!writer.Ok() || attributes < 0) return 0;
    const UINTN plistSize = writer.Serialize(attributes, plist, sizeof plist);
    if (!plistSize) return 0;

    AtomWriter message(out, capacity);
    if (!message.Header(kCCEpba, kFlagHostRequest, uuid, requestId)) return 0;
    if (!message.ParaPlist(kCCPba, plist, plistSize)) return 0;
    return message.Ok() ? message.Size() : 0;
}

UINTN BuildEfdsMessage(const UINT8 uuid[16], UINT64 requestId, UINT32 codec,
                       UINT32 width, UINT32 height, const UINT8 *configRecord,
                       UINTN configSize, UINT8 *out, UINTN capacity) {
    if (!uuid || !out || !configRecord || !configSize) return 0;
    const BOOL hevc = IsHevcCodec(codec);
    if (!hevc && codec != kCCAvc1 && codec != kCCAvc3) return 0;

    UINT8 plist[kEfdsBytes];
    BplistWriter writer;
    const INT32 atomKey = writer.AddString(hevc ? "hvcC" : "avcC");
    const INT32 atomValue = writer.AddData(configRecord, configSize);
    const INT32 atoms = writer.AddDict(&atomKey, &atomValue, 1);
    const INT32 nameKey = writer.AddString("FormatName");
    const INT32 nameValue = writer.AddString(hevc ? "HEVC" : "H.264");
    const INT32 atomsKey = writer.AddString("SampleDescriptionExtensionAtoms");
    const INT32 extKeys[2] = {nameKey, atomsKey};
    const INT32 extValues[2] = {nameValue, atoms};
    const INT32 extension = writer.AddDict(extKeys, extValues, 2);
    if (!writer.Ok() || extension < 0) return 0;
    const UINTN plistSize = writer.Serialize(extension, plist, sizeof plist);
    if (!plistSize) return 0;

    AtomWriter message(out, capacity);
    if (!message.Header(kCCEfds, kFlagHostRequest, uuid, requestId)) return 0;
    if (!message.ParaS32(kCCCod, INT32(codec))) return 0;
    if (!message.ParaS32(kCCWdt, INT32(width))) return 0;
    if (!message.ParaS32(kCCHgt, INT32(height))) return 0;
    if (!message.ParaPlist(kCCExt, plist, plistSize)) return 0;
    return message.Ok() ? message.Size() : 0;
}

/* ============================ Eemt / sbuf ============================= */
UINTN BuildSampleBuffer(const SampleBufferParams &params, UINT8 *out, UINTN capacity) {
    if (!out || !params.avcc || !params.avccSize || !params.configRecord || !params.configSize) return 0;
    if (!IsHevcCodec(params.codec) && params.codec != kCCAvc1 && params.codec != kCCAvc3) return 0;

    /* strk/datv/bulv 的单对象 bplist 共用一块暂存（datv 里可能装下整个配置记录）。 */
    UINT8 scratch[kConfigRecordMaxBytes + 64];
    const CHAR8 *atomName = IsHevcCodec(params.codec) ? "hvcC" : "avcC";

    AtomWriter sbuf(out, capacity);
    if (!sbuf.BeginAtom(kCCSbuf)) return 0;

    if (!sbuf.BeginAtom(kCCOpts)) return 0;
    if (!sbuf.CMTimeLE(params.pts)) return 0;
    if (!sbuf.EndAtom()) return 0;

    if (!sbuf.BeginAtom(kCCStia)) return 0;
    if (!sbuf.CMTimeLE(params.duration)) return 0;
    if (!sbuf.CMTimeLE(params.pts)) return 0;
    if (!sbuf.CMTimeLE(CMTimeInvalid())) return 0;
    if (!sbuf.EndAtom()) return 0;

    if (!sbuf.Leaf(kCCSdat, params.avcc, params.avccSize)) return 0;

    if (!sbuf.BeginAtom(kCCNsmp)) return 0;
    if (!sbuf.U32LE(1)) return 0;
    if (!sbuf.EndAtom()) return 0;

    if (!sbuf.BeginAtom(kCCSsiz)) return 0;
    if (!sbuf.U32LE(UINT32(params.avccSize))) return 0;
    if (!sbuf.EndAtom()) return 0;

    if (!sbuf.BeginAtom(kCCFdsc)) return 0;
    if (!sbuf.BeginAtom(kCCMdia)) return 0;
    if (!sbuf.U32LE(FourCC("vide"))) return 0;
    if (!sbuf.EndAtom()) return 0;
    if (!sbuf.BeginAtom(kCCVdim)) return 0;
    if (!sbuf.U32LE(params.width)) return 0;
    if (!sbuf.U32LE(params.height)) return 0;
    if (!sbuf.EndAtom()) return 0;
    if (!sbuf.BeginAtom(kCCCodc)) return 0;
    if (!sbuf.U32LE(params.codec)) return 0;
    if (!sbuf.EndAtom()) return 0;

    if (!sbuf.BeginAtom(kCCExtn)) return 0;
    if (!sbuf.BeginAtom(kCCDict)) return 0;
    if (!sbuf.BeginAtom(kCCKeyv)) return 0;
    if (!WriteStringKey(sbuf, "SampleDescriptionExtensionAtoms", scratch, sizeof scratch)) return 0;
    if (!sbuf.BeginAtom(kCCDict)) return 0;
    if (!sbuf.BeginAtom(kCCKeyv)) return 0;
    if (!WriteStringKey(sbuf, atomName, scratch, sizeof scratch)) return 0;
    {
        const UINTN datvSize =
            BuildTinyPlist(kBplistData, params.configRecord, params.configSize, scratch, sizeof scratch);
        if (!datvSize) return 0;
        if (!sbuf.Leaf(kCCDatv, scratch, datvSize)) return 0;
    }
    if (!sbuf.EndAtom()) return 0;   /* keyv(hvcC) */
    if (!sbuf.EndAtom()) return 0;   /* dict(extn 内层) */
    if (!sbuf.EndAtom()) return 0;   /* keyv(SampleDescriptionExtensionAtoms) */
    if (!sbuf.EndAtom()) return 0;   /* dict(extn 外层) */
    if (!sbuf.EndAtom()) return 0;   /* extn */
    if (!sbuf.EndAtom()) return 0;   /* fdsc */

    if (!sbuf.BeginAtom(kCCSary)) return 0;
    if (!sbuf.BeginAtom(kCCAray)) return 0;
    if (!sbuf.BeginAtom(kCCDict)) return 0;
    if (!params.keyframe) {
        if (!sbuf.BeginAtom(kCCKeyv)) return 0;
        if (!WriteStringKey(sbuf, "NotSync", scratch, sizeof scratch)) return 0;
        const UINTN size = BuildTinyPlist(kBplistTrue, nullptr, 0, scratch, sizeof scratch);
        if (!size) return 0;
        if (!sbuf.Leaf(kCCBulv, scratch, size)) return 0;
        if (!sbuf.EndAtom()) return 0;
    }
    if (!sbuf.BeginAtom(kCCKeyv)) return 0;
    if (!WriteStringKey(sbuf, "DependsOnOthers", scratch, sizeof scratch)) return 0;
    {
        const UINTN size = BuildTinyPlist(params.keyframe ? kBplistFalse : kBplistTrue, nullptr, 0,
                                         scratch, sizeof scratch);
        if (!size) return 0;
        if (!sbuf.Leaf(kCCBulv, scratch, size)) return 0;
    }
    if (!sbuf.EndAtom()) return 0;   /* keyv(DependsOnOthers) */
    if (!sbuf.EndAtom()) return 0;   /* dict */
    if (!sbuf.EndAtom()) return 0;   /* aray */
    if (!sbuf.EndAtom()) return 0;   /* sary */

    if (!sbuf.EndAtom()) return 0;   /* sbuf */
    return sbuf.Ok() ? sbuf.Size() : 0;
}

UINTN EmtFragmentCount(UINTN sbufSize) {
    UINTN count = 0;
    UINTN offset = 0;
    for (;;) {
        const UINTN room = (count == 0) ? kEmtFirstPayload : kEmtNextPayload;
        const UINTN remaining = sbufSize - offset;
        const UINTN chunk = remaining < room ? remaining : room;
        ++count;
        offset += chunk;
        if (offset >= sbufSize) break;
    }
    return count;
}

BOOL EmtFragmentAt(UINTN sbufSize, UINTN index, UINT64 requestId, EmtFragment &out) {
    UINTN offset = 0;
    for (UINTN i = 0;; ++i) {
        const UINTN room = (i == 0) ? kEmtFirstPayload : kEmtNextPayload;
        const UINTN remaining = sbufSize - offset;
        const UINTN chunk = remaining < room ? remaining : room;
        const BOOL last = (offset + chunk >= sbufSize);
        if (i == index) {
            out.offset = offset;
            out.size = chunk;
            out.last = last;
            out.flags = last ? kFlagHostRequest : kFlagFragment;
            out.requestId = last ? requestId : 0;
            return true;
        }
        offset += chunk;
        if (last) return false;
    }
}

UINTN BuildEmtMessage(const UINT8 uuid[16], INT64 frame, INT32 error, UINT32 encodeFlags,
                      const UINT8 pixelBufferUUID[16], UINT64 requestId,
                      const UINT8 *sbuf, UINTN sbufSize, UINTN index,
                      UINT8 *out, UINTN capacity, BOOL *isLast) {
    if (isLast) *isLast = false;
    if (!uuid || !out) return 0;
    if (sbufSize && !sbuf) return 0;
    EmtFragment fragment;
    if (!EmtFragmentAt(sbufSize, index, requestId, fragment)) return 0;
    if (isLast) *isLast = fragment.last;

    AtomWriter message(out, capacity);
    if (!message.Header(kCCEemt, fragment.flags, uuid, fragment.requestId)) return 0;
    if (index == 0) {
        if (!message.ParaS64(kCCFrm, frame)) return 0;
        if (!message.ParaS32(kCCErr, error)) return 0;
        if (!message.ParaU32(kCCEfl, encodeFlags)) return 0;
        /* 21H461 的 UUID 同时通过 `,ui+`（`=ui+`，16*count 字节 UUID 数组）与
         * `,uui`（`=uui`，单个 16 B）两个 key 暴露：前者是
         * `_VTParavirtualizationMessageCopyCFUUIDArray` 的通用数组形态，后者是单值快路径。
         * 丢帧（无 pixel buffer）时不写 `,ui+`（空数组会与“有 0 个 UUID”混淆），
         * `,uui` 仍写全 0 保持既有语义。 */
        if (pixelBufferUUID) {
            if (!message.ParaUUIDArray(kCCUiPlus, pixelBufferUUID, 1)) return 0;
            if (!message.ParaUUID(kCCUui, pixelBufferUUID)) return 0;
        } else {
            UINT8 zeroUUID[16];
            memset(zeroUUID, 0, sizeof zeroUUID);
            if (!message.ParaUUID(kCCUui, zeroUUID)) return 0;
        }
    }
    if (fragment.size) {
        if (!message.ParaBegin(kCCSbf, kTypeSbf)) return 0;
        if (!message.Bytes(sbuf + fragment.offset, fragment.size)) return 0;
        if (!message.ParaEnd()) return 0;
    }
    return message.Ok() ? message.Size() : 0;
}

EmtFragmenter::EmtFragmenter() {
    for (UINTN i = 0; i < 16; ++i) {
        uuid_[i] = 0;
        pixelBufferUUID_[i] = 0;
    }
    frame_ = 0;
    error_ = 0;
    encodeFlags_ = 0;
    requestId_ = 0;
    sbuf_ = nullptr;
    sbufSize_ = 0;
    index_ = 0;
    count_ = 1;
}

void EmtFragmenter::Reset(const UINT8 uuid[16], INT64 frame, INT32 error, UINT32 encodeFlags,
                          const UINT8 pixelBufferUUID[16], UINT64 requestId,
                          const UINT8 *sbuf, UINTN sbufSize) {
    for (UINTN i = 0; i < 16; ++i) {
        uuid_[i] = uuid ? uuid[i] : 0;
        pixelBufferUUID_[i] = pixelBufferUUID ? pixelBufferUUID[i] : 0;
    }
    frame_ = frame;
    error_ = error;
    encodeFlags_ = encodeFlags;
    requestId_ = requestId;
    sbuf_ = sbuf;
    sbufSize_ = sbuf ? sbufSize : 0;
    index_ = 0;
    count_ = EmtFragmentCount(sbufSize_);
}

UINTN EmtFragmenter::Count() const { return count_; }
UINTN EmtFragmenter::Index() const { return index_; }
BOOL EmtFragmenter::Done() const { return index_ >= count_; }

BOOL EmtFragmenter::Next(UINT8 *out, UINTN capacity, UINTN &written, BOOL &isLast) {
    written = 0;
    isLast = false;
    if (Done() || !out) return false;
    const UINTN size = BuildEmtMessage(uuid_, frame_, error_, encodeFlags_, pixelBufferUUID_,
                                       requestId_, sbuf_, sbufSize_, index_, out, capacity, &isLast);
    if (!size) return false;
    ++index_;
    written = size;
    return true;
}

}  // namespace dagu_video::vtpv
