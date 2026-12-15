/* VtParavirtWire.h —— AppleVideoToolboxParavirtualization 线协议 + 码流转换层
 *
 * 对端：iPadOS 17.7.11 (21H461) 的 VideoToolboxParavirtualizationSupport /
 *       VideoToolbox（`AppleVideoToolboxParavirtualizationDriver`，协议版本 `,ver=3`）。
 *
 * 本层只做"纯字节活"，刻意不依赖 IOKit / CoreFoundation / STL：
 *   1. 48 B `vtpv` 消息头（全大端）；
 *   2. FigAtom（8 B 头：u32 BE size + 4CC）嵌套读写，size==1 时支持 64 位扩展长度；
 *   3. `para` 参数原子（16 B 头：size / `para` / key 4CC / type 4CC，值按 type 解释）；
 *   4. 精简 bplist00（CFBinaryPlist v1.0）读写：dict/array/ASCII string/int64/bool/data/real；
 *   5. Annex-B → AVCC/HVCC（每 NAL 4 字节大端长度前缀）+ SPS/PPS/VPS 抽取；
 *   6. avcC / hvcC 构造（ISO/IEC 14496-15，hvcC 从 RBSP 解析 profile_tier_level）；
 *   7. 编码器高频消息构造：encs / decs / +enc / efrm / Epba / Efds / Eemt，
 *      含 `Eemt` 的 `flags 0x10` 分片迭代器（单条消息 ≤ 16384 B）。
 *
 * 编码约束：freestanding C++17 —— 零 STL、零异常、零 RTTI、零静态构造器
 * （没有函数内 static 对象、没有全局对象、没有带动态初值的变量）、零堆分配
 * （所有输出写进调用方给的固定缓冲区）。类型一律取自 package/Common/types.h。
 *
 * 字节序：消息/原子头与 `para` 值全大端；`sbuf` 内部叶子（opts/stia/vdim/codc/
 *         nsmp/ssiz）按 CoreMedia 的内存表示——小端。两套 helper 都提供。
 */
#ifndef VT_PARAVIRT_WIRE_H
#define VT_PARAVIRT_WIRE_H

#include "types.h"

namespace dagu_video::vtpv {

/* ============================== 状态码 ================================== */
/* 全部为负值；kOk == 0，便于 `if (st != kOk)`。 */
enum Status : INT32 {
    kOk                     = 0,
    kErrNull                = -1,   /* 指针参数为空 */
    kErrTooSmall            = -2,   /* 调用方缓冲区不够 */
    kErrTruncated           = -3,   /* 声明长度超出剩余输入 */
    kErrBadAtom             = -4,   /* 原子尺寸/嵌套非法 */
    kErrBadHeader           = -5,   /* 不是 48 B `vtpv` 头 */
    kErrBadBplist           = -6,   /* bplist00 头/trailer/偏移表非法 */
    kErrBadCodec            = -7,   /* 不认识的 codec FourCC */
    kErrBadValue            = -8,   /* 参数类型或取值非法 */
    kErrBadBitstream        = -9,   /* 输入里没有起始码 / 没有可用 NAL */
    kErrTooManyParams       = -10,  /* 参数集个数超出固定槽位 */
    kErrParamSetTooLarge    = -11,  /* 单个参数集超出固定槽位 */
    kErrDepth               = -12,  /* 原子嵌套超过 kMaxAtomDepth */
    kErrTooManyObjects      = -13,  /* bplist 对象/子对象超上限 */
    kErrNoRoom              = -14   /* 分片索引越界 */
};

/* ============================== 4CC ==================================== */
/* 4 字符常量 → 大端 u32（'vtpv' == 0x76747076）。 */
constexpr UINT32 FourCC(const char (&s)[5]) {
    return (UINT32(UINT8(s[0])) << 24) | (UINT32(UINT8(s[1])) << 16) |
           (UINT32(UINT8(s[2])) << 8) | UINT32(UINT8(s[3]));
}

/* 协议常量（21H461 铁律）。 */
constexpr UINT32 kProtocolVersion    = 3u;      /* `,ver` 必须回 3，不是 6 */
constexpr UINT32 kVtpvHeaderSize     = 48u;     /* `vtpv` 头字节数 */
constexpr UINT32 kMaxSingleMsgBytes  = 16384u;  /* 单条消息上限（IODataQueueDequeue 上限） */
constexpr UINT32 kAtomHeaderBytes    = 8u;
constexpr UINT32 kAtomExtHeaderBytes = 16u;     /* size==1 时的 64 位扩展头 */
constexpr UINT32 kParaHeaderBytes    = 16u;
constexpr UINT32 kCMTimeBytes        = 24u;     /* value i64 / timescale i32 / flags u32 / epoch i64 */
constexpr UINT32 kSampleTimingBytes  = 72u;     /* duration + presentation + decode，各 24 B */
constexpr UINT32 kAtomMaxDepth       = 8u;      /* AtomWriter 嵌套栈深度 */

/* 消息类型。 */
constexpr UINT32 kCCVtpv = FourCC("vtpv");
constexpr UINT32 kCCPara = FourCC("para");

/* guest → host */
constexpr UINT32 kCCEncs = FourCC("encs");      /* 编码器能力枚举 */
constexpr UINT32 kCCDecs = FourCC("decs");      /* 解码器能力枚举（必须回空数组） */
constexpr UINT32 kCCPlusEnc  = FourCC("+enc");  /* 建编码会话 */
constexpr UINT32 kCCMinusEnc = FourCC("-enc");  /* 释放会话（不等应答） */
constexpr UINT32 kCCEset = FourCC("eset");      /* 会话属性写 */
constexpr UINT32 kCCEcoP = FourCC("ecop");      /* 会话属性读 */
constexpr UINT32 kCCEsup = FourCC("esup");      /* 支持属性字典 */
constexpr UINT32 kCCEsta = FourCC("esta");      /* 启动会话 */
/* `epfr`：首帧前 PrepareToEncodeFrames 的同步请求（21H461 `_ParavirtualizedVideoEncoder_
 * PrepareToEncodeFrames` 0x197ae5a78，flags=1，空负载，强制读 `,err`）。H.264 路径只在
 * 这里把 [session+0x60] latch 成 1；回非 0 会让首帧 efrm 直接 -12908。 */
constexpr UINT32 kCCEpfr = FourCC("epfr");      /* 首帧前准备（必须回 ,err=0） */
constexpr UINT32 kCCEfrm = FourCC("efrm");      /* 提交输入帧 */
constexpr UINT32 kCCEcfr = FourCC("ecfr");      /* 排空 */
constexpr UINT32 kCCEinv = FourCC("einv");      /* 失效 */

/* host → guest */
constexpr UINT32 kCCEpba = FourCC("Epba");      /* 像素缓冲池属性 */
constexpr UINT32 kCCEfds = FourCC("Efds");      /* 参数集 / 格式描述 */
constexpr UINT32 kCCEemt = FourCC("Eemt");      /* 输出码流 */
constexpr UINT32 kCCBye  = FourCC("Bye!");      /* 主机消失 */

/* `sbuf` 原子树及 bplist 叶子标签。 */
constexpr UINT32 kCCSbuf = FourCC("sbuf");
constexpr UINT32 kCCOpts = FourCC("opts");
constexpr UINT32 kCCStia = FourCC("stia");
constexpr UINT32 kCCSdat = FourCC("sdat");
constexpr UINT32 kCCNsmp = FourCC("nsmp");
constexpr UINT32 kCCSsiz = FourCC("ssiz");
constexpr UINT32 kCCFdsc = FourCC("fdsc");
constexpr UINT32 kCCSary = FourCC("sary");
constexpr UINT32 kCCAray = FourCC("aray");
constexpr UINT32 kCCDict = FourCC("dict");
constexpr UINT32 kCCMdia = FourCC("mdia");
constexpr UINT32 kCCVdim = FourCC("vdim");
constexpr UINT32 kCCCodc = FourCC("codc");
constexpr UINT32 kCCExtn = FourCC("extn");
constexpr UINT32 kCCKeyv = FourCC("keyv");
constexpr UINT32 kCCStrk = FourCC("strk");
constexpr UINT32 kCCDatv = FourCC("datv");
constexpr UINT32 kCCBulv = FourCC("bulv");

/* `para` 键。 */
constexpr UINT32 kCCVer  = FourCC(",ver");
constexpr UINT32 kCCErr  = FourCC(",err");
constexpr UINT32 kCCEnc  = FourCC(",enc");
constexpr UINT32 kCCDec  = FourCC(",dec");
constexpr UINT32 kCCCid  = FourCC(",cid");
constexpr UINT32 kCCVdi  = FourCC(",vdi");
constexpr UINT32 kCCFrm  = FourCC(",frm");
constexpr UINT32 kCCPts  = FourCC(",pts");
constexpr UINT32 kCCDur  = FourCC(",dur");
constexpr UINT32 kCCFpr  = FourCC(",fpr");
constexpr UINT32 kCCUui  = FourCC(",uui");
constexpr UINT32 kCCUiPlus = FourCC(",ui+");
constexpr UINT32 kCCInf  = FourCC(",inf");
constexpr UINT32 kCCSbf  = FourCC(",sbf");
constexpr UINT32 kCCExt  = FourCC(",ext");
constexpr UINT32 kCCFlg  = FourCC(",flg");
constexpr UINT32 kCCCod  = FourCC(",cod");
constexpr UINT32 kCCKey  = FourCC(",key");
constexpr UINT32 kCCVal  = FourCC(",val");
constexpr UINT32 kCCSup  = FourCC(",sup");
constexpr UINT32 kCCWdt  = FourCC(",wdt");
constexpr UINT32 kCCHgt  = FourCC(",hgt");
constexpr UINT32 kCCEfl  = FourCC(",efl");
constexpr UINT32 kCCPba  = FourCC(",pba");

/* `para` 值类型。 */
constexpr UINT32 kTypeS32  = FourCC("=s32");
constexpr UINT32 kTypeU32  = FourCC("=u32");
constexpr UINT32 kTypeS64  = FourCC("=s64");
constexpr UINT32 kTypeUui  = FourCC("=uui");
constexpr UINT32 kTypeUuPlus = FourCC("=uu+");
/* 21H461 VideoToolbox 的 `_VTParavirtualizationMessageCopyCFUUIDArray`：param `,ui+`
 * (0x2c75692b)、value 盒类型 `=ui+` (0x3d75692b)，payload = 16*count 字节裸 UUID 拼接，
 * 总盒长 16 + 16*count —— 与 `=uui` 结构相同，只是承载 UUID 数组。 */
constexpr UINT32 kTypeUiPlus = FourCC("=ui+");
constexpr UINT32 kCCTypeUiPlus = kTypeUiPlus;
constexpr UINT32 kTypeDat  = FourCC("=dat");
constexpr UINT32 kTypePls  = FourCC("=pls");
constexpr UINT32 kTypeFds  = FourCC("=fds");
constexpr UINT32 kTypeSbf  = FourCC("=sbf");

/* codec / 像素格式。 */
constexpr UINT32 kCCAvc1 = FourCC("avc1");
constexpr UINT32 kCCHvc1 = FourCC("hvc1");
constexpr UINT32 kCCHev1 = FourCC("hev1");
constexpr UINT32 kCCAvc3 = FourCC("avc3");
constexpr UINT32 kCC420v = FourCC("420v");      /* == 875704438，NV12 biplanar */
constexpr UINT32 kCC420f = FourCC("420f");      /* == 875704422，NV12 video-range（Safari Canvas VideoFrame） */

/* 消息 flags。 */
constexpr UINT32 kFlagRequest     = 1u;     /* guest 的请求 */
constexpr UINT32 kFlagHostRequest = 2u;     /* host 的请求（guest 必须回一条 reply） */
constexpr UINT32 kFlagReply       = 4u;     /* host 的应答 */
constexpr UINT32 kFlagGuestReply  = 8u;     /* guest 的应答 */
constexpr UINT32 kFlagFragment    = 0x10u;  /* 分片未完（仅 Eemt；末片置 2） */

/* ============================ 字节序 helper ============================ */
inline UINT16 LoadBE16(const UINT8 *p) {
    return UINT16((UINT16(p[0]) << 8) | UINT16(p[1]));
}
inline UINT32 LoadBE32(const UINT8 *p) {
    return (UINT32(p[0]) << 24) | (UINT32(p[1]) << 16) | (UINT32(p[2]) << 8) | UINT32(p[3]);
}
inline UINT64 LoadBE64(const UINT8 *p) {
    return (UINT64(LoadBE32(p)) << 32) | UINT64(LoadBE32(p + 4));
}
inline void StoreBE16(UINT8 *p, UINT16 v) {
    p[0] = UINT8(v >> 8);
    p[1] = UINT8(v);
}
inline void StoreBE32(UINT8 *p, UINT32 v) {
    p[0] = UINT8(v >> 24);
    p[1] = UINT8(v >> 16);
    p[2] = UINT8(v >> 8);
    p[3] = UINT8(v);
}
inline void StoreBE64(UINT8 *p, UINT64 v) {
    StoreBE32(p, UINT32(v >> 32));
    StoreBE32(p + 4, UINT32(v));
}
inline UINT32 LoadLE32(const UINT8 *p) {
    return UINT32(p[0]) | (UINT32(p[1]) << 8) | (UINT32(p[2]) << 16) | (UINT32(p[3]) << 24);
}
inline UINT64 LoadLE64(const UINT8 *p) {
    return UINT64(LoadLE32(p)) | (UINT64(LoadLE32(p + 4)) << 32);
}
inline void StoreLE32(UINT8 *p, UINT32 v) {
    p[0] = UINT8(v);
    p[1] = UINT8(v >> 8);
    p[2] = UINT8(v >> 16);
    p[3] = UINT8(v >> 24);
}
inline void StoreLE64(UINT8 *p, UINT64 v) {
    StoreLE32(p, UINT32(v));
    StoreLE32(p + 4, UINT32(v >> 32));
}

/* ============================== CMTime ================================= */
/* CMTime 的 24 B 内存布局（Apple：value i64 / timescale i32 / flags u32 / epoch i64）。 */
struct CMTimeValue {
    INT64  value;
    INT32  timescale;
    UINT32 flags;
    INT64  epoch;
};
static_assert(sizeof(CMTimeValue) == kCMTimeBytes, "CMTime must be 24 bytes");

inline CMTimeValue MakeCMTime(INT64 value, INT32 timescale, UINT32 flags) {
    CMTimeValue t;
    t.value = value;
    t.timescale = timescale;
    t.flags = flags;
    t.epoch = 0;
    return t;
}
/* timescale == 0 即 invalid（sheng 的空 stia 第三段就长这样）。 */
inline CMTimeValue CMTimeInvalid() { return MakeCMTime(0, 0, 0); }
inline CMTimeValue CMTimeZero() { return MakeCMTime(0, 1, 1u); }

/* 大端（`para` 值）/ 小端（`sbuf` 叶子）各一套。返回写入字节数，0 表示缓冲区不够。 */
BOOL  ReadCMTimeBE(const UINT8 *p, UINTN size, CMTimeValue &out);
UINTN WriteCMTimeBE(UINT8 *out, UINTN capacity, const CMTimeValue &t);
UINTN WriteCMTimeLE(UINT8 *out, UINTN capacity, const CMTimeValue &t);

/* ============================ 原子与读取 =============================== */
struct ByteSpan {
    const UINT8 *data;
    UINTN        size;
};

/* 一个 FigAtom：type 是 4CC，body 不含 8 B 头。 */
struct Atom {
    UINT32   type;
    ByteSpan body;
};

/* 顺序遍历一段原子序列；越界/坏尺寸后 Ok() 变 false。 */
class AtomReader {
public:
    AtomReader();
    AtomReader(const UINT8 *data, UINTN size);
    AtomReader(ByteSpan span);
    void Reset(const UINT8 *data, UINTN size);
    void Reset(ByteSpan span);
    BOOL Ok() const;
    /* 取下一个原子；到末尾或出错返回 false（末尾不算错）。 */
    BOOL Next(Atom &out);
    /* 从当前游标找第一个 type（不移动游标）。 */
    BOOL Find(UINT32 type, Atom &out) const;
    /* 剩余字节。 */
    ByteSpan Remaining() const;
    BOOL Skip(UINTN bytes);

private:
    const UINT8 *at_;
    const UINT8 *end_;
    BOOL         ok_;
    BOOL         atEnd_;
};

/* 一个 `para`：key + 值类型 + 值的裸视图。 */
struct Para {
    UINT32   key;
    UINT32   type;
    ByteSpan value;
};

/* 在整条消息（含 48 B 头原子）里按 key 找 `para`。 */
BOOL FindPara(const UINT8 *message, UINTN size, UINT32 key, Para &out);
BOOL FindPara(ByteSpan message, UINT32 key, Para &out);

BOOL ParaS32(const UINT8 *message, UINTN size, UINT32 key, INT32 &value);
BOOL ParaU32(const UINT8 *message, UINTN size, UINT32 key, UINT32 &value);
BOOL ParaS64(const UINT8 *message, UINTN size, UINT32 key, INT64 &value);
BOOL ParaUUID(const UINT8 *message, UINTN size, UINT32 key, UINT8 out[16]);
/* 取任意类型的裸值（类型必须等于 expectedType）。 */
BOOL ParaBytes(const UINT8 *message, UINTN size, UINT32 key, UINT32 expectedType, ByteSpan &out);
BOOL ParaPlist(const UINT8 *message, UINTN size, UINT32 key, ByteSpan &out);

/* ============================== 原子写出 =============================== */
/* 嵌套原子写出：BeginAtom/EndAtom 组成栈（kMaxAtomDepth 层，无堆分配），
 * EndAtom 回填长度。ParaBegin/ParaEnd 流式写 `para` 值（用于 Eemt 的大块 `,sbf`）。
 * 任意一步失败后 Ok() 变 false 且后续写全部无副作用。 */
class AtomWriter {
public:
    AtomWriter();
    AtomWriter(UINT8 *buffer, UINTN capacity);
    void Reset(UINT8 *buffer, UINTN capacity);
    BOOL Ok() const;
    UINTN Size() const;
    UINTN Depth() const;

    /* 48 B `vtpv` 头；必须是第一次写。 */
    BOOL Header(UINT32 type, UINT32 flags, const UINT8 uuid[16], UINT64 requestId);

    BOOL BeginAtom(UINT32 type);
    BOOL EndAtom();
    BOOL Bytes(const void *data, UINTN size);
    BOOL Leaf(UINT32 type, const void *data, UINTN size);
    BOOL U32(UINT32 v);      /* 大端 */
    BOOL U32LE(UINT32 v);    /* 小端（`sbuf` 叶子） */
    BOOL I32(INT32 v);
    BOOL I64(INT64 v);
    BOOL U64(UINT64 v);
    BOOL CMTimeBE(const CMTimeValue &t);
    BOOL CMTimeLE(const CMTimeValue &t);
    BOOL UUID(const UINT8 u[16]);

    BOOL ParaBegin(UINT32 key, UINT32 type);
    BOOL ParaEnd();
    BOOL ParaS32(UINT32 key, INT32 v);
    BOOL ParaU32(UINT32 key, UINT32 v);
    BOOL ParaS64(UINT32 key, INT64 v);
    BOOL ParaUUID(UINT32 key, const UINT8 u[16]);
    /* `=ui+` 的 UUID 数组：payload 是 count 段 16 B 裸 UUID 首尾相接（count > 0 且 uuids 非空）。 */
    BOOL ParaUUIDArray(UINT32 key, const UINT8 *uuids, UINT32 count);
    BOOL ParaBytes(UINT32 key, UINT32 valueType, const void *data, UINTN size);
    BOOL ParaPlist(UINT32 key, const UINT8 *plist, UINTN size);

private:
    BOOL Append(const void *data, UINTN size);
    BOOL Pad(UINTN size);
    BOOL Patch32(UINTN at, UINT32 value);

    UINT8 *out_;
    UINTN  cap_;
    UINTN  len_;
    BOOL   good_;
    UINTN  stack_[kAtomMaxDepth];
    UINTN  paraStart_[kAtomMaxDepth];
    UINTN  depth_;
    UINTN  paraDepth_;
};

/* 独立写 48 B 头（等价于 AtomWriter::Header，供只关心头部的调用方复用）。 */
UINTN WriteVtpvHeader(UINT8 *out, UINTN capacity, const UINT8 uuid[16], UINT32 type,
                      UINT32 flags, UINT64 requestId);

/* ============================== vtpv 头 ================================ */
struct VtpvHeader {
    UINT32 size;      /* 恒 kVtpvHeaderSize */
    UINT32 type;
    UINT32 flags;
    UINT8  uuid[16];  /* guest UUID == 会话 ID */
    UINT64 requestId;
    UINT64 reserved;
};

/* 解析 48 B 头（校验 size==48 且 4CC=='vtpv'）。 */
BOOL ParseVtpvHeader(const UINT8 *message, UINTN size, VtpvHeader &out);

/* ============================== bplist00 =============================== */
/* 对象种类（CFBinaryPlist marker 的高 4 位分类后归一）。 */
enum BplistKind : UINT8 {
    kBplistNull   = 0,
    kBplistFalse  = 1,
    kBplistTrue   = 2,
    kBplistInt    = 3,
    kBplistReal   = 4,
    kBplistString = 5,   /* 仅 ASCII（0x5n），UTF-16（0x6n）不解 */
    kBplistData   = 6,
    kBplistArray  = 7,
    kBplistDict   = 8,
    kBplistDate   = 9,
    kBplistUid    = 10,
    kBplistSet    = 11,
    kBplistUnknown = 0xff
};

/* 一个对象的非拥有句柄（容器内的字节偏移 + 种类）。 */
struct BplistRef {
    UINT32     offset;
    BplistKind kind;
};

/* 只读解析器。构造时校验 header("bplist00") + 32 B trailer 并缓存
 * offsetSize/refSize/objects/top/table；之后所有访问都是按需重解析，零分配。 */
class BplistReader {
public:
    BplistReader();
    BplistReader(const UINT8 *data, UINTN size);
    void Reset(const UINT8 *data, UINTN size);
    BOOL Ok() const;

    BOOL Root(BplistRef &out) const;
    BOOL Kind(BplistRef ref, BplistKind &out) const;

    BOOL GetBool(BplistRef ref, BOOL &out) const;
    /* 有符号读：marker 0x1n，2^n 字节大端，按补码符号扩展。 */
    BOOL GetInt(BplistRef ref, INT64 &out) const;
    /* IEEE754 位模式：4 字节 real 的位在低 32 位（byteCount==4），8 字节即 double（==8）。
     * 不做浮点运算，因此不需要 libm。 */
    BOOL GetRealBits(BplistRef ref, UINT64 &bits, UINT32 &byteCount) const;
    BOOL GetString(BplistRef ref, const CHAR8 *&text, UINTN &length) const;
    BOOL GetData(BplistRef ref, ByteSpan &out) const;
    BOOL Count(BplistRef ref, UINTN &out) const;
    BOOL ArrayItem(BplistRef array, UINTN index, BplistRef &out) const;
    BOOL DictKeyAt(BplistRef dict, UINTN index, BplistRef &out) const;
    BOOL DictValueAt(BplistRef dict, UINTN index, BplistRef &out) const;
    /* 按键名（ASCII）查值；未命中返回 false。 */
    BOOL DictFind(BplistRef dict, const CHAR8 *key, BplistRef &out) const;

    /* 便利组合。 */
    BOOL GetIntKey(BplistRef dict, const CHAR8 *key, INT64 &out) const;
    BOOL GetBoolKey(BplistRef dict, const CHAR8 *key, BOOL &out) const;
    BOOL GetStringKey(BplistRef dict, const CHAR8 *key, const CHAR8 *&text, UINTN &length) const;
    BOOL GetDataKey(BplistRef dict, const CHAR8 *key, ByteSpan &out) const;

private:
    BOOL OffsetOf(UINT32 index, UINT32 &out) const;
    BOOL RefAt(UINTN at, UINT32 &out) const;
    BOOL ObjectAt(UINT32 offset, BplistRef &out) const;
    /* 解析 marker 与主载荷：payloadAt 指向载荷首字节，count 为 string/data/array/dict 的元素数。 */
    BOOL Payload(BplistRef ref, UINT8 &marker, UINT32 &payloadAt, UINT64 &count) const;

    const UINT8 *data_;
    UINTN        size_;
    BOOL         ok_;
    UINT32       offsetSize_;
    UINT32       refSize_;
    UINT64       objects_;
    UINT64       top_;
    UINT64       table_;
};

/* 自底向上构造 bplist00：先建叶子，再建持有它们的 array/dict，最后一个成为 top 对象。
 * 整数一律写成 0x13 + 8 B（与 sheng/CF 的写法一致），对象引用 1 B（故 ≤255 个对象）。 */
class BplistWriter {
public:
    static constexpr UINT32 kMaxNodes = 64;
    static constexpr UINT32 kMaxKids  = 128;

    BplistWriter();
    void Reset();
    BOOL Ok() const;

    INT32 AddBool(BOOL value);
    INT32 AddInt(INT64 value);
    INT32 AddRealBits(UINT64 bits);   /* 写 8 字节 IEEE754 double */
    INT32 AddString(const CHAR8 *text);
    INT32 AddStringN(const CHAR8 *text, UINTN length);
    INT32 AddData(const void *data, UINTN length);
    INT32 AddArray(const INT32 *items, UINT32 count);
    INT32 AddDict(const INT32 *keys, const INT32 *values, UINT32 count);

    /* 从 `top` 开始序列化；返回写入字节数，0 表示失败（容量不够/参数非法）。 */
    UINTN Serialize(INT32 top, UINT8 *out, UINTN capacity) const;

private:
    struct Node {
        UINT8        kind;
        UINT16       first;    /* kids_ 里的起始下标 */
        UINT16       count;
        UINT32       length;
        INT64        value;
        const UINT8 *bytes;
    };
    INT32 Add(UINT8 kind);
    INT32 Fail();

    Node    nodes_[kMaxNodes];
    INT32   kids_[kMaxKids];
    UINT32  nodeCount_;
    UINT32  kidCount_;
    BOOL    failed_;
};

/* 单对象 bplist（`sbuf` 的 strk/datv/bulv 叶子都用它）。返回写入字节数，0 失败。 */
UINTN BuildTinyPlist(BplistKind kind, const void *data, UINTN length, UINT8 *out, UINTN capacity);

/* ======================= Annex-B / 参数集 / 配置记录 ==================== */
/* 每种参数集的固定槽位数。4 而不是 2：真实码流在分辨率/编码参数切换时会连续给出多个
 * SPS（以及 HEVC 的 VPS），旧实现第 3 个就直接 kErrTooManyParams 把整帧打成丢弃。
 * 槽满时 StoreParamSet 淘汰最旧的一条，最新一条永远在末尾，avcC/hvcC 取最新。 */
constexpr UINT32 kMaxParamSetCount = 4;
constexpr UINT32 kMaxParamSetBytes = 512;   /* 单个参数集（含 NAL 头）的固定容量 */

/* 一个参数集（含 1/2 字节 NAL 头的 EBSP 原样拷贝，不做 RBSP 反转义）。 */
struct NalUnit {
    UINT32 size;
    UINT8  bytes[kMaxParamSetBytes];
};

/* 从 Annex-B 抽出来的参数集；POD，零堆分配。 */
struct ParamSets {
    BOOL   isHevc;
    UINT8  vpsCount;
    UINT8  spsCount;
    UINT8  ppsCount;
    NalUnit vps[kMaxParamSetCount];
    NalUnit sps[kMaxParamSetCount];
    NalUnit pps[kMaxParamSetCount];
};

void ParamSetsClear(ParamSets &ps);
/* 槽位里的**第一条**（最旧）。槽满淘汰时旧条目左移，因此多参数集场景请用
 * BuildConfigurationRecord()（它取最新一条）而不是把 First* 直接当成当前参数集。 */
const NalUnit *FirstVps(const ParamSets &ps);
const NalUnit *FirstSps(const ParamSets &ps);
const NalUnit *FirstPps(const ParamSets &ps);

inline BOOL IsHevcCodec(UINT32 codec) {
    return codec == kCCHvc1 || codec == kCCHev1;
}

/* Annex-B → AVCC/HVCC：
 *   - 剥离 H.264 SPS(7)/PPS(8) 或 HEVC VPS(32)/SPS(33)/PPS(34) 存进 paramSets；
 *   - 丢弃 AUD（H.264 9 / HEVC 35）与 filler（H.264 12 / HEVC 38）；
 *   - 其余 NAL（含 SEI 与 VCL）一律写 4 字节大端长度前缀 + 负载，输出里不会出现起始码；
 *   - isKeyframe：H.264 nal_type == 5；HEVC 19..21。
 * 返回 kOk 时 outLength 有效；出错时 outLength 置 0、out 内容不可用。
 * paramSets **不自动清零**：调用方用 ParamSetsClear() 初始化一次后可跨帧复用（与 sheng 的
 * 会话行为一致），本函数只增补本帧出现的参数集；传 nullptr 时只用本地临时结果。 */
INT32 ConvertAnnexBToAvcc(UINT32 codec, const UINT8 *in, UINTN inLength,
                          UINT8 *out, UINTN outCapacity, UINTN *outLength,
                          ParamSets *paramSets, BOOL *isKeyframe);

/* avcC（ISO/IEC 14496-15 §5.3.3.1）：单 SPS 单 PPS，lengthSizeMinusOne=3。
 * 返回字节数，0 表示失败。 */
UINTN BuildAvcC(const UINT8 *sps, UINTN spsLength, const UINT8 *pps, UINTN ppsLength,
                UINT8 *out, UINTN capacity);

/* 从 HEVC SPS 的 RBSP（去掉 00 00 03 防竞争字节后）解析出的 hvcC 相关字段。 */
struct HvcSpsParams {
    UINT8 generalProfileTierLevel[12]; /* sps RBSP[3..15) —— 12 B 通用 profile_tier_level */
    UINT8 chromaFormat;                 /* chroma_format_idc，0..3 */
    UINT8 bitDepthLumaMinus8;           /* 0..7 */
    UINT8 bitDepthChromaMinus8;         /* 0..7 */
    UINT8 numTemporalLayers;            /* sps_max_sub_layers_minus1 + 1 */
    BOOL  temporalIdNested;
    BOOL  parsed;                       /* false = 走默认值，见 BuildHvcC 注释 */
};

BOOL ParseHvcSpsParams(const UINT8 *sps, UINTN spsLength, HvcSpsParams &out);

/* hvcC（ISO/IEC 14496-15 §8.3.3.1）：23 B 头 + VPS(32)/SPS(33)/PPS(34) 三个 array。
 * 若 SPS 的 RBSP 解析失败（异常码流），退化为 sheng 的固定值：
 * chromaFormat=1、两个 bitDepth=8（minus8=0）、numTemporalLayers=1、temporalIdNested=1，
 * profile_tier_level 直接取 sps[3..15]。返回字节数，0 表示失败。 */
UINTN BuildHvcC(const UINT8 *vps, UINTN vpsLength, const UINT8 *sps, UINTN spsLength,
                const UINT8 *pps, UINTN ppsLength, UINT8 *out, UINTN capacity);

/* 按 ParamSets 里**最新**的 VPS/SPS/PPS（槽位末尾）生成 avcC 或 hvcC。返回字节数，0 失败。
 * 只有一个参数集时与 First* 完全等价；StoreParamSet 槽满淘汰最旧，最新一条永远在末尾。 */
UINTN BuildConfigurationRecord(const ParamSets &paramSets, UINT8 *out, UINTN capacity);

/* ========================= 编码器消息构造器 ============================ */
/* 所有构造器返回消息字节数；0 表示容量不够或参数非法（此时缓冲区内容不可用）。
 * 建议容量：kEncsReplyBytes / kDecsReplyBytes / kStatusReplyBytes / kEpbaBytes / kEfdsBytes。 */
constexpr UINT32 kEncsReplyBytes   = 1024u;
constexpr UINT32 kDecsReplyBytes   = 256u;
constexpr UINT32 kStatusReplyBytes = 128u;
constexpr UINT32 kEpbaBytes        = 512u;
constexpr UINT32 kEfdsBytes        = 2048u;
constexpr UINT32 kSampleBufferSlack = 1024u;

/* `encs` 应答：`,enc` = CFArray<CFDictionary>（按 includeHevc 列 avc1 / hvc1）+ `,ver`=3。
 * 每个字典 6 个键：VTCodecType(int32)、VTRating(400)、VTCodecName、CMClassImplementationName、
 * CMClassImplementationID、VTHostEncoderID（后三者同值，guest 会用 ID 注册
 * "paravirtualized:<ID>"；多给一个键对 CFDictionary 查表无影响）。 */
UINTN BuildEncsReply(const UINT8 uuid[16], UINT64 requestId, BOOL includeHevc,
                     UINT8 *out, UINTN capacity);

/* `decs` 应答：`,dec` = 空 CFArray + `,ver`=3。必须回，否则解码器加载器同步等死。 */
UINTN BuildDecsEmptyReply(const UINT8 uuid[16], UINT64 requestId, UINT8 *out, UINTN capacity);

/* 通用 `,err` 应答。 */
UINTN BuildStatusReply(UINT32 type, UINT32 flags, const UINT8 uuid[16], UINT64 requestId,
                       INT32 error, UINT8 *out, UINTN capacity);

/* `+enc` 应答：`,err` + `,ver`=3（该 3 会进 session+0x50，必须回 3）。 */
UINTN BuildPlusEncReply(const UINT8 uuid[16], UINT64 requestId, INT32 error,
                        UINT8 *out, UINTN capacity);

/* `efrm` 应答：`,err` + `,inf`=1（异步；缺 `,inf` 会被 guest 当硬错）。 */
UINTN BuildEfrmReply(const UINT8 uuid[16], UINT64 requestId, INT32 error,
                     UINT8 *out, UINTN capacity);

/* `Epba`：`,pba` = CVPixelBuffer 属性字典（420v / 对齐 64 / 空 IOSurfaceProperties）。 */
UINTN BuildEpbaMessage(const UINT8 uuid[16], UINT64 requestId, UINT32 width, UINT32 height,
                       UINT8 *out, UINTN capacity);

/* `Efds`：`,cod` + `,wdt` + `,hgt` + `,ext`（FormatName + SampleDescriptionExtensionAtoms
 * → {"avcC"|"hvcC": <配置记录>}）。 */
UINTN BuildEfdsMessage(const UINT8 uuid[16], UINT64 requestId, UINT32 codec,
                       UINT32 width, UINT32 height, const UINT8 *configRecord,
                       UINTN configSize, UINT8 *out, UINTN capacity);

/* ---------------------------- Eemt / sbuf ----------------------------- */
/* `,sbf` 里的样本缓冲原子树，见规范 §6.4：
 *   sbuf{ opts(24) stia(72) sdat(AVCC) nsmp=1 ssiz=len
 *         fdsc{ mdia='vide' vdim=(w,h) codc extn{dict{keyv{strk,dict{keyv{strk,datv}}}}} }
 *         sary{ aray{ dict{ keyv{strk NotSync, bulv}? keyv{strk DependsOnOthers, bulv} } } } }
 * 外层原子头大端，叶子值小端；strk/datv/bulv 的值是单对象 bplist00。 */
struct SampleBufferParams {
    UINT32      codec;         /* kCCAvc1 / kCCHvc1 —— 进 codc */
    UINT32      width;
    UINT32      height;
    CMTimeValue pts;
    CMTimeValue duration;
    const UINT8 *avcc;         /* sdat：4 字节大端长度前缀的 NAL 串 */
    UINTN        avccSize;
    const UINT8 *configRecord; /* avcC / hvcC */
    UINTN        configSize;
    BOOL         keyframe;
};

/* 生成 `sbuf` 原子树。返回字节数，0 表示失败。 */
UINTN BuildSampleBuffer(const SampleBufferParams &params, UINT8 *out, UINTN capacity);

/* Eemt 分片的固定装载量（与 sheng 一致）：
 *   首片 room = 16384 - 48(头) - 24(,frm) - 20(,err) - 20(,efl) - 32(,ui+) - 32(,uui) - 16(,sbf 头)
 *             = 16192
 *   后续 room = 16384 - 48 - 16 = 16320。
 *
 * v158：首片多了一个 `,ui+`（16 B para 头 + 16 B UUID = 32 B 整），
 * 首片容量必须同步扣掉，否则 BuildEmtMessage 会因总长超过 kMaxSingleMsgBytes 返回 0
 * （表现为 EmtFragmenter::Next 恒失败、调用方死循环）。 */
constexpr UINT32 kEmtFirstPayload = kMaxSingleMsgBytes - kVtpvHeaderSize - 24u - 20u - 20u - 32u -
                                    32u - 16u;
constexpr UINT32 kEmtNextPayload  = kMaxSingleMsgBytes - kVtpvHeaderSize - 16u;

/* sbuf 被切成几片（0 字节 = 1 片：丢帧也发一条首尾合一的空消息）。 */
UINTN EmtFragmentCount(UINTN sbufSize);

struct EmtFragment {
    UINTN  offset;    /* 本片在 sbuf 里的起始偏移 */
    UINTN  size;      /* 本片负载字节数 */
    BOOL   last;      /* 末片：flags=2、带 requestId */
    UINT32 flags;
    UINT64 requestId;
};

/* 取第 index 片的跨度信息（不写缓冲区）。越界返回 false。 */
BOOL EmtFragmentAt(UINTN sbufSize, UINTN index, UINT64 requestId, EmtFragment &out);

/* 把第 index 片写进 out：48 B 头 +（首片才有的 `,frm/,err/,efl/,uui`）+ `,sbf` 切片。
 * 返回消息字节数，0 表示失败或 index 越界。 */
UINTN BuildEmtMessage(const UINT8 uuid[16], INT64 frame, INT32 error, UINT32 encodeFlags,
                      const UINT8 pixelBufferUUID[16], UINT64 requestId,
                      const UINT8 *sbuf, UINTN sbufSize, UINTN index,
                      UINT8 *out, UINTN capacity, BOOL *isLast);

/* 分片发送迭代器（薄封装，便于发送循环；各成员由 Reset 初始化，无静态对象）。 */
class EmtFragmenter {
public:
    EmtFragmenter();
    void Reset(const UINT8 uuid[16], INT64 frame, INT32 error, UINT32 encodeFlags,
               const UINT8 pixelBufferUUID[16], UINT64 requestId,
               const UINT8 *sbuf, UINTN sbufSize);
    UINTN Count() const;
    UINTN Index() const;
    BOOL Done() const;
    /* 写下一片；written 为字节数（0 表示失败，此时 Done() 仍为 false）。 */
    BOOL Next(UINT8 *out, UINTN capacity, UINTN &written, BOOL &isLast);

private:
    UINT8  uuid_[16];
    UINT8  pixelBufferUUID_[16];
    INT64  frame_;
    INT32  error_;
    UINT32 encodeFlags_;
    UINT64 requestId_;
    const UINT8 *sbuf_;
    UINTN  sbufSize_;
    UINTN  index_;
    UINTN  count_;
};

}  // namespace dagu_video::vtpv

#endif  // VT_PARAVIRT_WIRE_H
