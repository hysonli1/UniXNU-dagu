/* test_vtparavirt_wire.cpp —— VtParavirtWire 宿主单测
 *
 * 覆盖（全部纯内存，不需要设备/IOKit）：
 *   1. 48 B `vtpv` 头逐字节布局 + 往返 + 拒绝坏头；
 *   2. FigAtom 嵌套读写（BeginAtom/EndAtom 回填长度）、64 位扩展长度、深度上限、截断拒绝；
 *   3. CMTime 大端/小端布局、`para` 各类型读写与取值；
 *   4. bplist00 全类型往返回读（dict/array/int/bool/string/data/real/nested），
 *      并导出样本给 macOS 原生 `plutil -lint` 校验；
 *   5. `encs` / `decs` / `+enc` / `efrm` / `Epba` / `Efds` 字节级校验（含 `,ver=3` 铁律）；
 *   6. H.264 Annex-B → AVCC + SPS/PPS 抽取 + avcC 构造；
 *   7. HEVC Annex-B → HVCC + VPS/SPS/PPS 抽取 + hvcC 构造（含 RBSP 解析 10-bit 变体）；
 *   8. `Eemt` 的 `sbuf` 原子树（opts/stia/sdat/nsmp/ssiz/fdsc/sary）逐原子校验；
 *   9. >16 KiB `sbuf` 的 `flags 0x10` 分片：片数、每片 ≤16384、重组逐字节一致、flags/requestId；
 *  10. 分片迭代器 EmtFragmenter 与 BuildEmtMessage 结果一致。
 *
 * 不依赖测试框架：失败打印 [FAIL]，全部通过时退出码 0。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "VtParavirtWire.h"

/* 单测自带被测 TU：tests/run-host-tests.sh 对每个 test_*.cpp 是“独立编译 + 独立链接”，
 * 因此把 VtParavirtWire.cpp 直接包含进来，本文件不需要脚本再加任何链接项即可通过
 * （与 tests/test_iris2_session.cpp 包含 core TU 的既有做法一致）。
 * services/VtParavirtWire.cpp 的“零静态构造器”门禁由 Wave 3 加进脚本的 GATE_ONLY 列表。 */
#include "VtParavirtWire.cpp"

using namespace dagu_video::vtpv;

static unsigned g_pass = 0;
static unsigned g_fail = 0;
static char g_tmp[256];
static unsigned g_plutil_ok = 0;
static unsigned g_plutil_bad = 0;
static unsigned g_plutil_skip = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            (void)printf("[FAIL] %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++g_fail;                                                        \
        } else {                                                             \
            ++g_pass;                                                        \
        }                                                                    \
    } while (0)

#define CHECK_EQ_INT(a, b)                                                              \
    do {                                                                                \
        const long long va = (long long)(a);                                            \
        const long long vb = (long long)(b);                                            \
        if (va != vb) {                                                                 \
            (void)printf("[FAIL] %s:%d  %s == %s  (%lld != %lld)\n", __FILE__, __LINE__, \
                         #a, #b, va, vb);                                               \
            ++g_fail;                                                                   \
        } else {                                                                        \
            ++g_pass;                                                                   \
        }                                                                               \
    } while (0)

/* ============================== 小工具 ================================= */
static bool SameBytes(const void *a, const void *b, UINTN n) {
    return n == 0 || memcmp(a, b, n) == 0;
}

/* 4 字节起始码 00 00 00 01 是否出现（AVCC 输出里绝不允许）。 */
static bool HasFourByteStartCode(const unsigned char *p, UINTN n) {
    for (UINTN i = 0; i + 4 <= n; ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) return true;
    }
    return false;
}

static void TempPath(char *out, UINTN cap, const char *name) {
    (void)snprintf(out, cap, "%s/dagu-vtpv-%s", g_tmp, name);
}

static void RunPlutil(const char *path) {
    char command[512];
    (void)snprintf(command, sizeof command, "plutil -lint '%s' >/dev/null 2>&1", path);
    const int status = system(command);
    if (status == 0) {
        ++g_plutil_ok;
        (void)printf("  plutil -lint OK   %s\n", path);
    } else {
        ++g_plutil_bad;
        (void)printf("  plutil -lint FAIL %s (status %d)\n", path, status);
    }
}

/* 导出 plist 样本并做原生校验；仅当样本非空时执行。 */
static void CheckPlistSample(const char *name, const unsigned char *data, UINTN size) {
    if (!data || !size) {
        ++g_plutil_skip;
        return;
    }
    char path[320];
    TempPath(path, sizeof path, name);
    FILE *file = fopen(path, "wb");
    if (!file) {
        ++g_plutil_skip;
        return;
    }
    const UINTN written = fwrite(data, 1, size, file);
    (void)fclose(file);
    if (written != size) {
        ++g_plutil_bad;
        (void)printf("  plutil sample write truncated: %s\n", path);
        return;
    }
    RunPlutil(path);
}

/* 测试用的最小位写入器（独立实现，用来生成 HEVC SPS）。 */
struct TestBitWriter {
    unsigned char *out;
    UINTN cap;
    UINTN bits;
    bool ok;
    TestBitWriter(unsigned char *buffer, UINTN capacity)
        : out(buffer), cap(capacity), bits(0), ok(true) {}
    void Put(unsigned value, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            const unsigned bit = (value >> (count - 1u - i)) & 1u;
            const UINTN index = bits >> 3;
            if (index >= cap) {
                ok = false;
                return;
            }
            if ((bits & 7u) == 0) out[index] = 0;
            out[index] = (unsigned char)(out[index] | (bit << (7u - (bits & 7u))));
            ++bits;
        }
    }
    void PutUE(unsigned value) {
        const unsigned v = value + 1u;
        unsigned length = 0;
        for (unsigned t = v; t > 1u; t >>= 1) ++length;
        Put(0, length);
        Put(v, length + 1u);
    }
    void AlignZeros() {
        while ((bits & 7u) != 0) Put(0, 1);
    }
    UINTN Size() const { return (bits + 7u) / 8u; }
};

/* HEVC SPS（4:2:0 默认，可指定位深）：NAL 头 '42 01' + 4/3/1 bit 头 + 12 B PTL + ue 序列。 */
static UINTN MakeHevcSps(unsigned char *out, UINTN capacity, unsigned width, unsigned height,
                          unsigned bitDepthLumaMinus8, unsigned bitDepthChromaMinus8,
                          const unsigned char ptl[12]) {
    TestBitWriter writer(out, capacity);
    writer.Put(0x42, 8);   /* forbidden=0, nal_unit_type=33, layer 0, tid 1 */
    writer.Put(0x01, 8);
    writer.Put(0, 4);      /* sps_video_parameter_set_id */
    writer.Put(0, 3);      /* sps_max_sub_layers_minus1 */
    writer.Put(1, 1);      /* sps_temporal_id_nesting_flag */
    for (unsigned i = 0; i < 12; ++i) writer.Put(ptl[i], 8);
    writer.PutUE(0);       /* sps_seq_parameter_set_id */
    writer.PutUE(1);       /* chroma_format_idc = 1（4:2:0） */
    writer.PutUE(width);
    writer.PutUE(height);
    writer.Put(0, 1);      /* conformance_window_flag */
    writer.PutUE(bitDepthLumaMinus8);
    writer.PutUE(bitDepthChromaMinus8);
    writer.Put(1, 1);      /* rbsp_stop_one_bit */
    writer.AlignZeros();
    if (!writer.ok) return 0;
    return writer.Size();
}

/* ============================ 1. vtpv 头 =============================== */
static void TestHeader() {
    (void)printf("[1] vtpv 48 B header\n");
    CHECK_EQ_INT(kVtpvHeaderSize, 48);
    CHECK_EQ_INT(kProtocolVersion, 3);
    CHECK_EQ_INT(kMaxSingleMsgBytes, 16384);
    CHECK_EQ_INT(kCCVtpv, 0x76747076u);
    CHECK_EQ_INT(kCC420v, 875704438u);
    CHECK_EQ_INT(kCC420f, 875704422u);
    CHECK_EQ_INT(kCCUiPlus, 0x2c75692bu);      /* ",ui+" */
    CHECK_EQ_INT(kCCTypeUiPlus, 0x3d75692bu);  /* "=ui+" */

    unsigned char uuid[16];
    for (unsigned i = 0; i < 16; ++i) uuid[i] = (unsigned char)(0xa0u + i);

    unsigned char message[64];
    memset(message, 0xee, sizeof message);
    const unsigned written = WriteVtpvHeader(message, sizeof message, uuid, kCCEemt,
                                             kFlagHostRequest, 0x1122334455667788ull);
    CHECK_EQ_INT(written, 48);
    /* 逐字节核对 §3.1 表格的字段偏移。 */
    CHECK_EQ_INT(LoadBE32(message + 0x00), 48);
    CHECK_EQ_INT(LoadBE32(message + 0x04), 0x76747076u);
    CHECK_EQ_INT(LoadBE32(message + 0x08), kCCEemt);
    CHECK_EQ_INT(LoadBE32(message + 0x0c), kFlagHostRequest);
    CHECK(SameBytes(message + 0x10, uuid, 16));
    CHECK_EQ_INT(LoadBE64(message + 0x20), 0x1122334455667788ull);
    CHECK_EQ_INT(LoadBE64(message + 0x28), 0u);
    /* 0x10..0x1F 之外不得有残值。 */
    for (unsigned i = 48; i < 64; ++i) CHECK(message[i] == 0xee);

    VtpvHeader header;
    memset(&header, 0, sizeof header);
    CHECK(ParseVtpvHeader(message, written, header));
    CHECK_EQ_INT(header.size, 48);
    CHECK_EQ_INT(header.type, kCCEemt);
    CHECK_EQ_INT(header.flags, kFlagHostRequest);
    CHECK(SameBytes(header.uuid, uuid, 16));
    CHECK_EQ_INT(header.requestId, 0x1122334455667788ull);
    CHECK_EQ_INT(header.reserved, 0u);

    /* 拒绝：太短、size 字段不是 48、4CC 不是 vtpv。 */
    CHECK(!ParseVtpvHeader(message, 47, header));
    unsigned char broken[48];
    memcpy(broken, message, 48);
    StoreBE32(broken + 0, 40);
    CHECK(!ParseVtpvHeader(broken, 48, header));
    memcpy(broken, message, 48);
    StoreBE32(broken + 4, FourCC("xxxx"));
    CHECK(!ParseVtpvHeader(broken, 48, header));
    CHECK_EQ_INT(WriteVtpvHeader(message, 47, uuid, kCCEemt, 0, 0), 0);
    CHECK_EQ_INT(WriteVtpvHeader(nullptr, 64, uuid, kCCEemt, 0, 0), 0);
}

/* =========================== 2. FigAtom ================================ */
static void TestAtoms() {
    (void)printf("[2] FigAtom nested read/write\n");
    unsigned char buffer[256];
    AtomWriter writer(buffer, sizeof buffer);
    CHECK(writer.Ok());
    CHECK(writer.BeginAtom(FourCC("root")));

    CHECK(writer.BeginAtom(FourCC("nest")));
    const unsigned char payload[6] = {1, 2, 3, 4, 5, 6};
    CHECK(writer.Leaf(FourCC("data"), payload, sizeof payload));
    CHECK(writer.EndAtom());
    CHECK(writer.Leaf(FourCC("tail"), payload, 2));
    CHECK(writer.EndAtom());
    CHECK(writer.Ok());
    CHECK_EQ_INT(writer.Depth(), 0);

    const unsigned total = writer.Size();
    /* root(8) + nest(8) + data(8+6) + tail(8+2) = 40 */
    CHECK_EQ_INT(total, 40);
    CHECK_EQ_INT(LoadBE32(buffer), 40);
    CHECK_EQ_INT(LoadBE32(buffer + 4), FourCC("root"));
    CHECK_EQ_INT(LoadBE32(buffer + 8), 22);   /* nest = 8 + 8+6 */
    CHECK_EQ_INT(LoadBE32(buffer + 16), 14);  /* data = 8 + 6 */
    CHECK_EQ_INT(LoadBE32(buffer + 30), 10);  /* tail = 8 + 2 */

    AtomReader reader(buffer, total);
    Atom root;
    CHECK(reader.Next(root));
    CHECK_EQ_INT(root.type, FourCC("root"));
    CHECK_EQ_INT(root.body.size, 32);
    Atom nest;
    AtomReader inner(root.body);
    CHECK(inner.Next(nest));
    CHECK_EQ_INT(nest.type, FourCC("nest"));
    Atom data;
    AtomReader nestReader(nest.body);
    CHECK(nestReader.Find(FourCC("data"), data));
    CHECK_EQ_INT(data.body.size, 6);
    CHECK(SameBytes(data.body.data, payload, 6));
    Atom tail;
    CHECK(inner.Next(tail));
    CHECK_EQ_INT(tail.type, FourCC("tail"));
    CHECK_EQ_INT(tail.body.size, 2);
    Atom missing;
    CHECK(!inner.Find(FourCC("nope"), missing));
    CHECK(inner.Ok());

    /* 64 位扩展长度（size 字段 == 1，真长度在 8..15）。 */
    unsigned char extended[40];
    memset(extended, 0, sizeof extended);
    StoreBE32(extended, 1);
    StoreBE32(extended + 4, FourCC("big "));
    StoreBE64(extended + 8, 40);
    memset(extended + 16, 0x5a, 24);
    AtomReader extendedReader(extended, sizeof extended);
    Atom big;
    CHECK(extendedReader.Next(big));
    CHECK_EQ_INT(big.type, FourCC("big "));
    CHECK_EQ_INT(big.body.size, 24);
    CHECK_EQ_INT(big.body.data[0], 0x5a);

    /* 截断的原子：尺寸超出剩余 → Ok() 变 false。 */
    unsigned char truncated[16];
    StoreBE32(truncated, 64);
    StoreBE32(truncated + 4, FourCC("bad "));
    AtomReader badReader(truncated, sizeof truncated);
    Atom bad;
    CHECK(!badReader.Next(bad));
    CHECK(!badReader.Ok());
    /* 尺寸 < 8 也是坏原子。 */
    StoreBE32(truncated, 5);
    AtomReader tinyReader(truncated, sizeof truncated);
    CHECK(!tinyReader.Next(bad));

    /* 嵌套超过 8 层：第 9 个 BeginAtom 失败并把 writer 标成坏。 */
    AtomWriter deep(buffer, sizeof buffer);
    for (unsigned i = 0; i < kAtomMaxDepth; ++i) CHECK(deep.BeginAtom(FourCC("nest")));
    CHECK(!deep.BeginAtom(FourCC("nest")));
    CHECK(!deep.Ok());
    /* 缓冲区不够：原子头写完后再写负载失败。 */
    AtomWriter tiny(buffer, 9);
    CHECK(tiny.BeginAtom(FourCC("root")));
    CHECK(!tiny.Bytes(payload, 2));
    CHECK(!tiny.Ok());
    /* EndAtom 不配对也要报错。 */
    AtomWriter unmatched(buffer, sizeof buffer);
    CHECK(!unmatched.EndAtom());
    CHECK(!unmatched.Ok());
}

/* ======================= 3. CMTime 与 para ============================ */
static void TestCMTimeAndParams() {
    (void)printf("[3] CMTime + para\n");
    const CMTimeValue time = MakeCMTime(1001, 30000, 1u);
    CHECK_EQ_INT(sizeof(CMTimeValue), 24);

    unsigned char big[24];
    CHECK_EQ_INT(WriteCMTimeBE(big, sizeof big, time), 24);
    CHECK_EQ_INT(LoadBE64(big + 0), 1001u);
    CHECK_EQ_INT(LoadBE32(big + 8), 30000u);
    CHECK_EQ_INT(LoadBE32(big + 12), 1u);
    CHECK_EQ_INT(LoadBE64(big + 16), 0u);
    CMTimeValue parsed;
    CHECK(ReadCMTimeBE(big, sizeof big, parsed));
    CHECK_EQ_INT(parsed.value, 1001);
    CHECK_EQ_INT(parsed.timescale, 30000);
    CHECK_EQ_INT(parsed.flags, 1u);
    CHECK(!ReadCMTimeBE(big, 23, parsed));

    unsigned char little[24];
    CHECK_EQ_INT(WriteCMTimeLE(little, sizeof little, time), 24);
    CHECK_EQ_INT(little[0], 0xe9);   /* 1001 = 0x3E9，小端 */
    CHECK_EQ_INT(little[1], 0x03);
    CHECK_EQ_INT(LoadLE32(little + 8), 30000u);
    CHECK_EQ_INT(WriteCMTimeLE(little, 23, time), 0);

    /* para：写 5 种类型，再按 key 取回。 */
    unsigned char buffer[256];
    AtomWriter writer(buffer, sizeof buffer);
    const unsigned char uuid[16] = {0};
    CHECK(writer.ParaS32(kCCErr, -12902));
    CHECK(writer.ParaU32(kCCVer, kProtocolVersion));
    CHECK(writer.ParaS64(kCCFrm, -9007199254740993ll));
    CHECK(writer.ParaUUID(kCCUui, uuid));
    const unsigned char plist[5] = {'h', 'e', 'l', 'l', 'o'};
    CHECK(writer.ParaPlist(kCCEnc, plist, sizeof plist));
    CHECK(writer.Ok());
    const unsigned size = writer.Size();
    /* 5 个 para：20 + 20 + 24 + 32 + 21 = 117 */
    CHECK_EQ_INT(size, 117);
    CHECK_EQ_INT(LoadBE32(buffer), 20);
    CHECK_EQ_INT(LoadBE32(buffer + 4), kCCPara);
    CHECK_EQ_INT(LoadBE32(buffer + 8), kCCErr);
    CHECK_EQ_INT(LoadBE32(buffer + 12), kTypeS32);

    INT32 err = 0;
    CHECK(ParaS32(buffer, size, kCCErr, err));
    CHECK_EQ_INT(err, -12902);
    UINT32 version = 0;
    CHECK(ParaU32(buffer, size, kCCVer, version));
    CHECK_EQ_INT(version, 3u);
    INT64 frame = 0;
    CHECK(ParaS64(buffer, size, kCCFrm, frame));
    CHECK_EQ_INT(frame, -9007199254740993ll);
    unsigned char gotUuid[16];
    memset(gotUuid, 0xff, sizeof gotUuid);
    CHECK(ParaUUID(buffer, size, kCCUui, gotUuid));
    CHECK(SameBytes(gotUuid, uuid, 16));
    ByteSpan plistSpan;
    plistSpan.data = nullptr;
    plistSpan.size = 0;
    CHECK(ParaPlist(buffer, size, kCCEnc, plistSpan));
    CHECK_EQ_INT(plistSpan.size, 5);
    CHECK(SameBytes(plistSpan.data, plist, 5));
    /* 类型不匹配要拒绝：,err 不是 plist。 */
    CHECK(!ParaPlist(buffer, size, kCCErr, plistSpan));
    CHECK(!ParaS32(buffer, size, kCCFrm, err));   /* ,frm 是 s64 */
    CHECK(!ParaU32(buffer, size, kCCPts, version));
    /* 流式 ParaBegin/ParaEnd（Eemt 的大块 ,sbf 用）。 */
    AtomWriter streamed(buffer, sizeof buffer);
    CHECK(streamed.ParaBegin(kCCSbf, kTypeSbf));
    CHECK(streamed.Bytes(plist, sizeof plist));
    CHECK(streamed.Bytes(plist, 2));
    CHECK(streamed.ParaEnd());
    CHECK_EQ_INT(streamed.Size(), 16 + 7);
    CHECK_EQ_INT(LoadBE32(buffer), 23);
    CHECK(!streamed.ParaEnd());   /* 不配对 */

    /* ParaUUIDArray（`,ui+` / `=ui+`）：16 B para 头 + 16*count B 裸 UUID 拼接。 */
    {
        unsigned char twoUuids[32];
        for (unsigned i = 0; i < 32; ++i) twoUuids[i] = (unsigned char)(0x80u + i);
        AtomWriter arrayWriter(buffer, sizeof buffer);
        CHECK(arrayWriter.ParaUUIDArray(kCCUiPlus, twoUuids, 2));
        CHECK(arrayWriter.Ok());
        const unsigned size2 = arrayWriter.Size();
        CHECK_EQ_INT(size2, 16 + 32);
        CHECK_EQ_INT(LoadBE32(buffer), 48);
        CHECK_EQ_INT(LoadBE32(buffer + 4), kCCPara);
        CHECK_EQ_INT(LoadBE32(buffer + 8), kCCUiPlus);
        CHECK_EQ_INT(LoadBE32(buffer + 12), kCCTypeUiPlus);
        ByteSpan uuidSpan = {nullptr, 0};
        CHECK(ParaBytes(buffer, size2, kCCUiPlus, kCCTypeUiPlus, uuidSpan));
        CHECK_EQ_INT(uuidSpan.size, 32);
        CHECK(SameBytes(uuidSpan.data, twoUuids, 32));
        /* count == 0 或 uuids == nullptr 视为参数错误（不写空数组）。 */
        AtomWriter badArray(buffer, sizeof buffer);
        CHECK(!badArray.ParaUUIDArray(kCCUiPlus, twoUuids, 0));
        CHECK(!badArray.Ok());
        AtomWriter nullArray(buffer, sizeof buffer);
        CHECK(!nullArray.ParaUUIDArray(kCCUiPlus, nullptr, 1));
        CHECK(!nullArray.Ok());
    }
}

/* ============================ 4. bplist00 ============================== */
static void TestBplist() {
    (void)printf("[4] bplist00 read/write round trip\n");
    const unsigned char blob[8] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01, 0x02, 0x03};

    BplistWriter writer;
    const INT32 boolNode = writer.AddBool(true);
    const INT32 intNode = writer.AddInt(-1234567890123ll);
    const INT32 stringNode = writer.AddString("hello bplist");
    const INT32 dataNode = writer.AddData(blob, sizeof blob);
    const INT32 arrayItem0 = writer.AddInt(1);
    const INT32 arrayItem1 = writer.AddInt(2);
    const INT32 arrayItem2 = writer.AddString("x");
    const INT32 arrayItems[3] = {arrayItem0, arrayItem1, arrayItem2};
    const INT32 arrayNode = writer.AddArray(arrayItems, 3);
    const INT32 nestedKey = writer.AddString("flag");
    const INT32 nestedValue = writer.AddBool(false);
    const INT32 nestedNode = writer.AddDict(&nestedKey, &nestedValue, 1);
    const INT32 realNode = writer.AddRealBits(0x3ff8000000000000ull);  /* 1.5 */
    const INT32 keys[7] = {
        writer.AddString("Bool"), writer.AddString("Int"), writer.AddString("Str"),
        writer.AddString("Data"), writer.AddString("Arr"), writer.AddString("Nested"),
        writer.AddString("Real"),
    };
    const INT32 values[7] = {boolNode, intNode, stringNode, dataNode, arrayNode, nestedNode, realNode};
    const INT32 top = writer.AddDict(keys, values, 7);
    CHECK(writer.Ok());
    CHECK(top >= 0);

    unsigned char buffer[512];
    const unsigned size = writer.Serialize(top, buffer, sizeof buffer);
    CHECK(size > 0);
    CHECK(SameBytes(buffer, "bplist00", 8));
    CHECK_EQ_INT(buffer[size - 32 + 6], 1);   /* offsetSize == 1 */
    CHECK_EQ_INT(buffer[size - 32 + 7], 1);   /* refSize == 1 */
    CHECK_EQ_INT(LoadBE64(buffer + size - 32 + 8), 20u);   /* objects */
    CHECK_EQ_INT(LoadBE64(buffer + size - 32 + 16), unsigned(top));

    BplistReader reader(buffer, size);
    CHECK(reader.Ok());
    BplistRef root;
    CHECK(reader.Root(root));
    BplistKind kind = kBplistUnknown;
    CHECK(reader.Kind(root, kind));
    CHECK_EQ_INT(kind, kBplistDict);
    UINTN count = 0;
    CHECK(reader.Count(root, count));
    CHECK_EQ_INT(count, 7);

    BOOL boolValue = false;
    CHECK(reader.GetBoolKey(root, "Bool", boolValue));
    CHECK(boolValue);
    INT64 intValue = 0;
    CHECK(reader.GetIntKey(root, "Int", intValue));
    CHECK_EQ_INT(intValue, -1234567890123ll);
    const CHAR8 *text = nullptr;
    UINTN textSize = 0;
    CHECK(reader.GetStringKey(root, "Str", text, textSize));
    CHECK_EQ_INT(textSize, 12);
    CHECK(SameBytes(text, "hello bplist", 12));
    ByteSpan dataSpan;
    CHECK(reader.GetDataKey(root, "Data", dataSpan));
    CHECK_EQ_INT(dataSpan.size, 8);
    CHECK(SameBytes(dataSpan.data, blob, 8));

    BplistRef array;
    CHECK(reader.DictFind(root, "Arr", array));
    CHECK(reader.Count(array, count));
    CHECK_EQ_INT(count, 3);
    BplistRef item;
    CHECK(reader.ArrayItem(array, 0, item));
    CHECK(reader.GetInt(item, intValue));
    CHECK_EQ_INT(intValue, 1);
    CHECK(reader.ArrayItem(array, 2, item));
    CHECK(reader.GetString(item, text, textSize));
    CHECK_EQ_INT(textSize, 1);
    CHECK(SameBytes(text, "x", 1));
    CHECK(!reader.ArrayItem(array, 3, item));

    BplistRef nested;
    CHECK(reader.DictFind(root, "Nested", nested));
    CHECK(reader.GetBoolKey(nested, "flag", boolValue));
    CHECK(!boolValue);
    /* 不存在的键必须拒绝。 */
    BplistRef missing;
    CHECK(!reader.DictFind(root, "NoSuchKey", missing));
    CHECK(!reader.GetIntKey(root, "Str", intValue));

    UINT64 bits = 0;
    UINT32 bytes = 0;
    BplistRef real;
    CHECK(reader.DictFind(root, "Real", real));
    CHECK(reader.GetRealBits(real, bits, bytes));
    CHECK_EQ_INT(bytes, 8);
    CHECK_EQ_INT(bits, 0x3ff8000000000000ull);

    CheckPlistSample("full.bplist", buffer, size);

    /* 单对象 bplist（sbuf 的 strk/datv/bulv 叶子）也必须自洽并可回读。 */
    unsigned char tiny[128];
    const unsigned tinyString = BuildTinyPlist(kBplistString, "SampleDescriptionExtensionAtoms", 31,
                                               tiny, sizeof tiny);
    CHECK(tinyString > 0);
    CheckPlistSample("tiny-string.bplist", tiny, tinyString);
    BplistReader tinyReader(tiny, tinyString);
    CHECK(tinyReader.Ok());
    BplistRef tinyRoot;
    CHECK(tinyReader.Root(tinyRoot));
    CHECK(tinyReader.GetString(tinyRoot, text, textSize));
    CHECK_EQ_INT(textSize, 31);
    CHECK(SameBytes(text, "SampleDescriptionExtensionAtoms", 31));

    const unsigned tinyBool = BuildTinyPlist(kBplistTrue, nullptr, 0, tiny, sizeof tiny);
    CHECK(tinyBool > 0);
    CheckPlistSample("tiny-bool.bplist", tiny, tinyBool);
    BplistReader boolReader(tiny, tinyBool);
    CHECK(boolReader.Root(tinyRoot));
    CHECK(boolReader.GetBool(tinyRoot, boolValue));
    CHECK(boolValue);

    unsigned char record[20];
    memset(record, 0x42, sizeof record);
    const unsigned tinyData = BuildTinyPlist(kBplistData, record, sizeof record, tiny, sizeof tiny);
    CHECK(tinyData > 0);
    CheckPlistSample("tiny-data.bplist", tiny, tinyData);
    BplistReader dataReader(tiny, tinyData);
    CHECK(dataReader.Root(tinyRoot));
    CHECK(dataReader.GetData(tinyRoot, dataSpan));
    CHECK_EQ_INT(dataSpan.size, 20);
    CHECK(SameBytes(dataSpan.data, record, 20));

    /* 小数组/空数组也走一遍（decs 的空数组）。 */
    BplistWriter emptyWriter;
    const INT32 emptyArray = emptyWriter.AddArray(nullptr, 0);
    CHECK(emptyArray >= 0);
    const unsigned emptySize = emptyWriter.Serialize(emptyArray, tiny, sizeof tiny);
    CHECK(emptySize > 0);
    CheckPlistSample("empty-array.bplist", tiny, emptySize);
    BplistReader emptyReader(tiny, emptySize);
    CHECK(emptyReader.Root(tinyRoot));
    CHECK(emptyReader.Count(tinyRoot, count));
    CHECK_EQ_INT(count, 0);

    /* 容量不够返回 0；坏 bplist 必须被拒绝。 */
    CHECK_EQ_INT(writer.Serialize(top, tiny, sizeof tiny), 0);
    CHECK(!BplistReader(buffer, size - 1).Ok());
    unsigned char corrupt[512];
    memcpy(corrupt, buffer, size);
    corrupt[0] = 'X';
    CHECK(!BplistReader(corrupt, size).Ok());
}

/* ==================== 5. encs / decs / 状态回复 ========================= */
static void TestCapabilityReplies() {
    (void)printf("[5] encs / decs / status replies\n");
    unsigned char uuid[16];
    for (unsigned i = 0; i < 16; ++i) uuid[i] = (unsigned char)i;
    const UINT64 requestId = 0x00000000deadbeefull;

    unsigned char message[1024];

    /* ---- encs（含 HEVC） ---- */
    const unsigned encsSize = BuildEncsReply(uuid, requestId, true, message, sizeof message);
    CHECK(encsSize > 0);
    VtpvHeader header;
    CHECK(ParseVtpvHeader(message, encsSize, header));
    CHECK_EQ_INT(header.type, kCCEncs);
    CHECK_EQ_INT(header.flags, kFlagReply);
    CHECK(SameBytes(header.uuid, uuid, 16));
    CHECK_EQ_INT(header.requestId, requestId);
    UINT32 version = 0;
    CHECK(ParaU32(message, encsSize, kCCVer, version));
    CHECK_EQ_INT(version, 3u);
    ByteSpan plist;
    CHECK(ParaPlist(message, encsSize, kCCEnc, plist));
    CheckPlistSample("encs.enc.bplist", plist.data, plist.size);

    BplistReader reader(plist.data, plist.size);
    CHECK(reader.Ok());
    BplistRef list;
    CHECK(reader.Root(list));
    UINTN entries = 0;
    CHECK(reader.Count(list, entries));
    CHECK_EQ_INT(entries, 2);
    {
        BplistRef entry;
        CHECK(reader.ArrayItem(list, 0, entry));
        INT64 codec = 0;
        CHECK(reader.GetIntKey(entry, "VTCodecType", codec));
        CHECK_EQ_INT(codec, (long long)kCCAvc1);
        INT64 rating = 0;
        CHECK(reader.GetIntKey(entry, "VTRating", rating));
        CHECK_EQ_INT(rating, 400);
        const CHAR8 *name = nullptr;
        UINTN nameSize = 0;
        CHECK(reader.GetStringKey(entry, "VTCodecName", name, nameSize));
        CHECK_EQ_INT(nameSize, 5);
        CHECK(SameBytes(name, "H.264", 5));
        CHECK(reader.GetStringKey(entry, "CMClassImplementationName", name, nameSize));
        CHECK(nameSize > 0);
        CHECK(reader.GetStringKey(entry, "CMClassImplementationID", name, nameSize));
        CHECK_EQ_INT(nameSize, 32);
        CHECK(SameBytes(name, "com.unixnu.videoencoder.iris.avc", 32));
        CHECK(reader.GetStringKey(entry, "VTHostEncoderID", name, nameSize));
        CHECK_EQ_INT(nameSize, 32);
        CHECK(SameBytes(name, "com.unixnu.videoencoder.iris.avc", 32));
        UINTN keys = 0;
        CHECK(reader.Count(entry, keys));
        CHECK_EQ_INT(keys, 6);
    }
    {
        BplistRef entry;
        CHECK(reader.ArrayItem(list, 1, entry));
        INT64 codec = 0;
        CHECK(reader.GetIntKey(entry, "VTCodecType", codec));
        CHECK_EQ_INT(codec, (long long)kCCHvc1);
        const CHAR8 *name = nullptr;
        UINTN nameSize = 0;
        CHECK(reader.GetStringKey(entry, "VTCodecName", name, nameSize));
        CHECK_EQ_INT(nameSize, 4);
        CHECK(SameBytes(name, "HEVC", 4));
    }

    /* ---- encs（不含 HEVC）：只有一个条目 ---- */
    const unsigned avcOnly = BuildEncsReply(uuid, requestId, false, message, sizeof message);
    CHECK(avcOnly > 0);
    CHECK(ParaPlist(message, avcOnly, kCCEnc, plist));
    BplistReader avcReader(plist.data, plist.size);
    CHECK(avcReader.Root(list));
    CHECK(avcReader.Count(list, entries));
    CHECK_EQ_INT(entries, 1);

    /* ---- decs：空数组 + ,ver=3 ---- */
    unsigned char decs[256];
    const unsigned decsSize = BuildDecsEmptyReply(uuid, requestId, decs, sizeof decs);
    CHECK(decsSize > 0);
    CHECK(ParseVtpvHeader(decs, decsSize, header));
    CHECK_EQ_INT(header.type, kCCDecs);
    CHECK_EQ_INT(header.flags, kFlagReply);
    CHECK(ParaU32(decs, decsSize, kCCVer, version));
    CHECK_EQ_INT(version, 3u);
    CHECK(ParaPlist(decs, decsSize, kCCDec, plist));
    CheckPlistSample("decs.dec.bplist", plist.data, plist.size);
    BplistReader decReader(plist.data, plist.size);
    CHECK(decReader.Root(list));
    CHECK(decReader.Count(list, entries));
    CHECK_EQ_INT(entries, 0);

    /* ---- +enc：,err + ,ver=3 ---- */
    unsigned char plus[128];
    const unsigned plusSize = BuildPlusEncReply(uuid, requestId, 0, plus, sizeof plus);
    CHECK(plusSize > 0);
    CHECK(ParseVtpvHeader(plus, plusSize, header));
    CHECK_EQ_INT(header.type, kCCPlusEnc);
    INT32 error = 1;
    CHECK(ParaS32(plus, plusSize, kCCErr, error));
    CHECK_EQ_INT(error, 0);
    CHECK(ParaU32(plus, plusSize, kCCVer, version));
    CHECK_EQ_INT(version, 3u);

    /* ---- efrm：,err + ,inf=1 ---- */
    unsigned char efrm[128];
    const unsigned efrmSize = BuildEfrmReply(uuid, requestId, -12902, efrm, sizeof efrm);
    CHECK(efrmSize > 0);
    CHECK(ParseVtpvHeader(efrm, efrmSize, header));
    CHECK_EQ_INT(header.type, kCCEfrm);
    CHECK(ParaS32(efrm, efrmSize, kCCErr, error));
    CHECK_EQ_INT(error, -12902);
    UINT32 info = 0;
    CHECK(ParaU32(efrm, efrmSize, kCCInf, info));
    CHECK_EQ_INT(info, 1u);

    /* ---- 通用 ,err ---- */
    unsigned char status[128];
    const unsigned statusSize = BuildStatusReply(kCCEsta, kFlagReply, uuid, requestId, -12911,
                                                 status, sizeof status);
    CHECK(statusSize > 0);
    CHECK(ParseVtpvHeader(status, statusSize, header));
    CHECK_EQ_INT(header.type, kCCEsta);
    CHECK(ParaS32(status, statusSize, kCCErr, error));
    CHECK_EQ_INT(error, -12911);
}

/* ============================= 6. Epba ================================= */
static void TestEpba() {
    (void)printf("[6] Epba pixel buffer attributes\n");
    unsigned char uuid[16];
    memset(uuid, 0x11, sizeof uuid);
    unsigned char message[512];
    const unsigned size = BuildEpbaMessage(uuid, 7, 1920, 1080, message, sizeof message);
    CHECK(size > 0);
    VtpvHeader header;
    CHECK(ParseVtpvHeader(message, size, header));
    CHECK_EQ_INT(header.type, kCCEpba);
    CHECK_EQ_INT(header.flags, kFlagHostRequest);   /* host 请求：guest 必须回 reply */
    CHECK_EQ_INT(header.requestId, 7u);

    ByteSpan plist;
    CHECK(ParaPlist(message, size, kCCPba, plist));
    CheckPlistSample("epba.pba.bplist", plist.data, plist.size);
    BplistReader reader(plist.data, plist.size);
    CHECK(reader.Ok());
    BplistRef root;
    CHECK(reader.Root(root));
    INT64 width = 0;
    INT64 height = 0;
    CHECK(reader.GetIntKey(root, "Width", width));
    CHECK_EQ_INT(width, 1920);
    CHECK(reader.GetIntKey(root, "Height", height));
    CHECK_EQ_INT(height, 1080);
    INT64 alignment = 0;
    CHECK(reader.GetIntKey(root, "BytesPerRowAlignment", alignment));
    CHECK_EQ_INT(alignment, 64);
    CHECK(reader.GetIntKey(root, "PlaneAlignment", alignment));
    CHECK_EQ_INT(alignment, 64);
    BplistRef formats;
    CHECK(reader.DictFind(root, "PixelFormatType", formats));
    UINTN count = 0;
    CHECK(reader.Count(formats, count));
    /* v158：必须同时声明 420v 与 420f —— 21H461 的
     * `RTCVideoEncoderH264::resetCompressionSessionIfNeededWithFrame:` 会拿帧的 pixelFormat
     * （Safari Canvas `VideoFrame` 是 '420f'）与这个数组比对，不命中就拆毁重建整个压缩会话。 */
    CHECK_EQ_INT(count, 2);
    BplistRef format;
    CHECK(reader.ArrayItem(formats, 0, format));
    INT64 formatValue = 0;
    CHECK(reader.GetInt(format, formatValue));
    CHECK_EQ_INT(formatValue, 875704438);   /* '420v' */
    CHECK(reader.ArrayItem(formats, 1, format));
    CHECK(reader.GetInt(format, formatValue));
    CHECK_EQ_INT(formatValue, 875704422);   /* '420f' */
    CHECK_EQ_INT(formatValue, kCC420f);
    BplistRef surfaceProperties;
    CHECK(reader.DictFind(root, "IOSurfaceProperties", surfaceProperties));
    CHECK(reader.Count(surfaceProperties, count));
    CHECK_EQ_INT(count, 0);
    UINTN keyCount = 0;
    CHECK(reader.Count(root, keyCount));
    CHECK_EQ_INT(keyCount, 6);
}

/* ============================= 7. Efds ================================= */
static void TestEfds() {
    (void)printf("[7] Efds format description\n");
    unsigned char uuid[16];
    memset(uuid, 0x22, sizeof uuid);
    unsigned char sps[9] = {0x67, 0x42, 0x00, 0x1f, 0xE9, 0x01, 0x40, 0x7B, 0x20};
    unsigned char pps[4] = {0x68, 0xCE, 0x3C, 0x80};
    unsigned char record[64];
    const unsigned recordSize = BuildAvcC(sps, sizeof sps, pps, sizeof pps, record, sizeof record);
    CHECK(recordSize > 0);

    unsigned char message[2048];
    const unsigned size = BuildEfdsMessage(uuid, 9, kCCAvc1, 1920, 1080, record, recordSize,
                                           message, sizeof message);
    CHECK(size > 0);
    VtpvHeader header;
    CHECK(ParseVtpvHeader(message, size, header));
    CHECK_EQ_INT(header.type, kCCEfds);
    CHECK_EQ_INT(header.flags, kFlagHostRequest);
    INT32 value = 0;
    CHECK(ParaS32(message, size, kCCCod, value));
    CHECK_EQ_INT(value, (long long)kCCAvc1);
    CHECK(ParaS32(message, size, kCCWdt, value));
    CHECK_EQ_INT(value, 1920);
    CHECK(ParaS32(message, size, kCCHgt, value));
    CHECK_EQ_INT(value, 1080);

    ByteSpan plist;
    CHECK(ParaPlist(message, size, kCCExt, plist));
    CheckPlistSample("efds.ext.bplist", plist.data, plist.size);
    BplistReader reader(plist.data, plist.size);
    BplistRef root;
    CHECK(reader.Root(root));
    const CHAR8 *name = nullptr;
    UINTN nameSize = 0;
    CHECK(reader.GetStringKey(root, "FormatName", name, nameSize));
    CHECK_EQ_INT(nameSize, 5);
    CHECK(SameBytes(name, "H.264", 5));
    BplistRef atoms;
    CHECK(reader.DictFind(root, "SampleDescriptionExtensionAtoms", atoms));
    ByteSpan atomData;
    CHECK(reader.GetDataKey(atoms, "avcC", atomData));
    CHECK_EQ_INT(atomData.size, recordSize);
    CHECK(SameBytes(atomData.data, record, recordSize));
    BplistRef unused;
    CHECK(!reader.DictFind(atoms, "hvcC", unused));

    /* HEVC 变体：键名是 hvcC、FormatName 是 HEVC。 */
    const unsigned char ptl[12] = {0x01, 0x60, 0x00, 0x00, 0x00, 0x90,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x78};
    unsigned char spsHevc[128];
    const UINTN spsHevcSize = MakeHevcSps(spsHevc, sizeof spsHevc, 3840, 2160, 0, 0, ptl);
    CHECK(spsHevcSize > 0);
    const unsigned char vps[8] = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60};
    const unsigned char ppsHevc[5] = {0x44, 0x01, 0xc1, 0x72, 0xb4};
    unsigned char recordHevc[256];
    const unsigned recordHevcSize = BuildHvcC(vps, sizeof vps, spsHevc, spsHevcSize, ppsHevc,
                                              sizeof ppsHevc, recordHevc, sizeof recordHevc);
    CHECK(recordHevcSize > 0);
    const unsigned hevcMessage = BuildEfdsMessage(uuid, 10, kCCHvc1, 3840, 2160, recordHevc,
                                                  recordHevcSize, message, sizeof message);
    CHECK(hevcMessage > 0);
    CHECK(ParaPlist(message, hevcMessage, kCCExt, plist));
    BplistReader hevcReader(plist.data, plist.size);
    CHECK(hevcReader.Root(root));
    CHECK(hevcReader.GetStringKey(root, "FormatName", name, nameSize));
    CHECK_EQ_INT(nameSize, 4);
    CHECK(SameBytes(name, "HEVC", 4));
    CHECK(hevcReader.DictFind(root, "SampleDescriptionExtensionAtoms", atoms));
    CHECK(hevcReader.GetDataKey(atoms, "hvcC", atomData));
    CHECK_EQ_INT(atomData.size, recordHevcSize);

    /* 参数非法时返回 0。 */
    CHECK_EQ_INT(BuildEfdsMessage(uuid, 9, kCCAvc1, 1920, 1080, nullptr, 4, message, sizeof message), 0);
    CHECK_EQ_INT(BuildEfdsMessage(uuid, 9, FourCC("junk"), 1920, 1080, record, recordSize,
                                  message, sizeof message), 0);
}

/* ====================== 8. H.264 Annex-B → AVCC ======================== */
static void TestAnnexBH264() {
    (void)printf("[8] H.264 Annex-B -> AVCC + avcC\n");
    const unsigned char sps[9] = {0x67, 0x42, 0x00, 0x1f, 0xE9, 0x01, 0x40, 0x7B, 0x20};
    const unsigned char pps[4] = {0x68, 0xCE, 0x3C, 0x80};
    const unsigned char sei[5] = {0x06, 0x05, 0x01, 0x02, 0x03};
    const unsigned char idr[6] = {0x65, 0x88, 0x84, 0x00, 0x21, 0xFF};
    const unsigned char aud[2] = {0x09, 0xF0};
    const unsigned char filler[3] = {0x0C, 0xFF, 0x80};
    const unsigned char slice[3] = {0x41, 0x9A, 0x22};

    /* 拼一条真实形态的 Annex-B：AUD + SPS + PPS + SEI + filler + IDR（4 字节起始码）。 */
    unsigned char annexb[256];
    UINTN at = 0;
    const unsigned char start4[4] = {0x00, 0x00, 0x00, 0x01};
    const unsigned char start3[3] = {0x00, 0x00, 0x01};
    struct Piece {
        const unsigned char *data;
        UINTN size;
        bool start4;
    };
    const Piece pieces[6] = {
        {aud, sizeof aud, true}, {sps, sizeof sps, true}, {pps, sizeof pps, false},
        {sei, sizeof sei, true}, {filler, sizeof filler, false}, {idr, sizeof idr, true},
    };
    for (unsigned i = 0; i < 6; ++i) {
        if (pieces[i].start4) {
            memcpy(annexb + at, start4, 4);
            at += 4;
        } else {
            memcpy(annexb + at, start3, 3);
            at += 3;
        }
        memcpy(annexb + at, pieces[i].data, pieces[i].size);
        at += pieces[i].size;
    }
    /* 尾部再补一串零（trailing_zero_8bits）与一个裸起始码，确认不会带进 NAL。 */
    annexb[at++] = 0;
    annexb[at++] = 0;
    annexb[at++] = 0;

    unsigned char avcc[256];
    UINTN avccSize = 0;
    ParamSets sets;
    ParamSetsClear(sets);
    BOOL keyframe = false;
    INT32 status = ConvertAnnexBToAvcc(kCCAvc1, annexb, at, avcc, sizeof avcc, &avccSize, &sets, &keyframe);
    CHECK_EQ_INT(status, kOk);
    CHECK(keyframe);
    CHECK_EQ_INT(avccSize, 4 + sizeof sei + 4 + sizeof idr);
    CHECK(sets.isHevc == false);
    CHECK_EQ_INT(sets.spsCount, 1);
    CHECK_EQ_INT(sets.ppsCount, 1);
    CHECK_EQ_INT(sets.sps[0].size, sizeof sps);
    CHECK(SameBytes(sets.sps[0].bytes, sps, sizeof sps));
    CHECK_EQ_INT(sets.pps[0].size, sizeof pps);
    CHECK(SameBytes(sets.pps[0].bytes, pps, sizeof pps));
    CHECK_EQ_INT(sets.vpsCount, 0);
    /* sdat 里绝不能有 4 字节起始码。 */
    CHECK(!HasFourByteStartCode(avcc, avccSize));
    /* 逐段核对 4 字节大端长度前缀。 */
    CHECK_EQ_INT(LoadBE32(avcc + 0), sizeof sei);
    CHECK(SameBytes(avcc + 4, sei, sizeof sei));
    CHECK_EQ_INT(LoadBE32(avcc + 4 + sizeof sei), sizeof idr);
    CHECK(SameBytes(avcc + 8 + sizeof sei, idr, sizeof idr));

    /* 非关键帧：只有 PPS + 非 IDR slice；跨帧复用同一个 ParamSets。 */
    unsigned char annexb2[64];
    UINTN at2 = 0;
    memcpy(annexb2 + at2, start4, 4);
    at2 += 4;
    memcpy(annexb2 + at2, pps, sizeof pps);
    at2 += sizeof pps;
    memcpy(annexb2 + at2, start3, 3);
    at2 += 3;
    memcpy(annexb2 + at2, slice, sizeof slice);
    at2 += sizeof slice;
    status = ConvertAnnexBToAvcc(kCCAvc1, annexb2, at2, avcc, sizeof avcc, &avccSize, &sets, &keyframe);
    CHECK_EQ_INT(status, kOk);
    CHECK(!keyframe);
    CHECK_EQ_INT(avccSize, 4 + sizeof slice);
    CHECK_EQ_INT(LoadBE32(avcc), sizeof slice);
    CHECK(SameBytes(avcc + 4, slice, sizeof slice));
    /* 同一份 PPS 被去重，SPS 仍在（跨帧复用）。 */
    CHECK_EQ_INT(sets.ppsCount, 1);
    CHECK_EQ_INT(sets.spsCount, 1);

    /* avcC：11 + SPS + PPS，字段逐字节。 */
    unsigned char record[64];
    const unsigned recordSize = BuildAvcC(sps, sizeof sps, pps, sizeof pps, record, sizeof record);
    CHECK_EQ_INT(recordSize, 11u + sizeof sps + sizeof pps);
    CHECK_EQ_INT(record[0], 1);
    CHECK_EQ_INT(record[1], sps[1]);
    CHECK_EQ_INT(record[2], sps[2]);
    CHECK_EQ_INT(record[3], sps[3]);
    CHECK_EQ_INT(record[4], 0xFF);
    CHECK_EQ_INT(record[5], 0xE1);
    CHECK_EQ_INT(LoadBE16(record + 6), sizeof sps);
    CHECK(SameBytes(record + 8, sps, sizeof sps));
    CHECK_EQ_INT(record[8 + sizeof sps], 1);
    CHECK_EQ_INT(LoadBE16(record + 9 + sizeof sps), sizeof pps);
    CHECK(SameBytes(record + 11 + sizeof sps, pps, sizeof pps));
    /* BuildConfigurationRecord 走同一条路径。 */
    unsigned char fromSets[64];
    CHECK_EQ_INT(BuildConfigurationRecord(sets, fromSets, sizeof fromSets), recordSize);
    CHECK(SameBytes(fromSets, record, recordSize));

    /* 错误路径。 */
    UINTN failedSize = 1234;
    CHECK_EQ_INT(ConvertAnnexBToAvcc(kCCAvc1, annexb, at, avcc, 8, &failedSize, nullptr, nullptr),
                 kErrTooSmall);
    CHECK_EQ_INT(failedSize, 0u);
    CHECK_EQ_INT(ConvertAnnexBToAvcc(FourCC("junk"), annexb, at, avcc, sizeof avcc, &failedSize,
                                     nullptr, nullptr),
                 kErrBadCodec);
    const unsigned char noStartCode[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK_EQ_INT(ConvertAnnexBToAvcc(kCCAvc1, noStartCode, sizeof noStartCode, avcc, sizeof avcc,
                                     &failedSize, nullptr, nullptr),
                 kErrBadBitstream);
    CHECK_EQ_INT(ConvertAnnexBToAvcc(kCCAvc1, nullptr, 0, avcc, sizeof avcc, &failedSize, nullptr,
                                     nullptr),
                 kErrNull);
    /* avcC 参数非法。 */
    CHECK_EQ_INT(BuildAvcC(sps, 3, pps, sizeof pps, record, sizeof record), 0);
    CHECK_EQ_INT(BuildAvcC(sps, sizeof sps, pps, 0, record, sizeof record), 0);
    CHECK_EQ_INT(BuildAvcC(sps, sizeof sps, pps, sizeof pps, record, 12), 0);
}

/* ======================= 9. HEVC Annex-B → HVCC ======================== */
static void TestAnnexBHevc() {
    (void)printf("[9] HEVC Annex-B -> HVCC + hvcC\n");
    const unsigned char ptl[12] = {0x01, 0x60, 0x00, 0x00, 0x00, 0x90,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x78};
    unsigned char sps[128];
    const UINTN spsSize = MakeHevcSps(sps, sizeof sps, 1920, 1080, 0, 0, ptl);
    CHECK(spsSize > 0);
    const unsigned char vps[8] = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60};
    const unsigned char pps[5] = {0x44, 0x01, 0xc1, 0x72, 0xb4};
    const unsigned char idr[6] = {0x26, 0x01, 0xaf, 0x09, 0x40, 0x80};   /* type 19 */
    const unsigned char aud[3] = {0x46, 0x01, 0x50};                     /* type 35 */

    /* ---- SPS RBSP 解析 ---- */
    HvcSpsParams params;
    CHECK(ParseHvcSpsParams(sps, spsSize, params));
    CHECK(params.parsed);
    CHECK(SameBytes(params.generalProfileTierLevel, ptl, 12));
    CHECK_EQ_INT(params.chromaFormat, 1);
    CHECK_EQ_INT(params.bitDepthLumaMinus8, 0);
    CHECK_EQ_INT(params.bitDepthChromaMinus8, 0);
    CHECK_EQ_INT(params.numTemporalLayers, 1);
    CHECK(params.temporalIdNested);

    /* ---- hvcC：23 B 头 + VPS/SPS/PPS 三个 array ---- */
    unsigned char record[512];
    const unsigned recordSize = BuildHvcC(vps, sizeof vps, sps, spsSize, pps, sizeof pps,
                                          record, sizeof record);
    CHECK_EQ_INT(recordSize, 23u + 15u + sizeof vps + spsSize + sizeof pps);
    CHECK_EQ_INT(record[0], 1);
    CHECK(SameBytes(record + 1, ptl, 12));
    CHECK_EQ_INT(record[13], 0xF0);
    CHECK_EQ_INT(record[14], 0x00);
    CHECK_EQ_INT(record[15], 0xFC);
    CHECK_EQ_INT(record[16], 0xFD);   /* 6 位保留 + chromaFormat(1) */
    CHECK_EQ_INT(record[17], 0xF8);   /* bitDepthLumaMinus8(0) */
    CHECK_EQ_INT(record[18], 0xF8);
    CHECK_EQ_INT(record[19], 0);
    CHECK_EQ_INT(record[20], 0);
    CHECK_EQ_INT(record[21], 0x0F);   /* cfr 0 / 1 层 / nested 1 / 长度 4 */
    CHECK_EQ_INT(record[22], 3);
    CHECK_EQ_INT(record[23], 0xA0);   /* array_completeness(1) | reserved(0) | 32 */
    CHECK_EQ_INT(LoadBE16(record + 24), 1);
    CHECK_EQ_INT(LoadBE16(record + 26), sizeof vps);
    CHECK(SameBytes(record + 28, vps, sizeof vps));
    unsigned arrayAt = 28 + sizeof vps;
    CHECK_EQ_INT(record[arrayAt], 0xA1);   /* 0x80 | 33 */
    CHECK_EQ_INT(LoadBE16(record + arrayAt + 1), 1);
    CHECK_EQ_INT(LoadBE16(record + arrayAt + 3), spsSize);
    CHECK(SameBytes(record + arrayAt + 5, sps, spsSize));
    arrayAt += 5 + spsSize;
    CHECK_EQ_INT(record[arrayAt], 0xA2);   /* 0x80 | 34 */
    CHECK_EQ_INT(LoadBE16(record + arrayAt + 3), sizeof pps);
    CHECK(SameBytes(record + arrayAt + 5, pps, sizeof pps));

    /* ---- 10-bit 变体：bitDepthLumaMinus8 = 2 ---- */
    unsigned char sps10[128];
    const UINTN sps10Size = MakeHevcSps(sps10, sizeof sps10, 3840, 2160, 2, 2, ptl);
    CHECK(sps10Size > 0);
    CHECK(ParseHvcSpsParams(sps10, sps10Size, params));
    CHECK_EQ_INT(params.bitDepthLumaMinus8, 2);
    CHECK_EQ_INT(params.bitDepthChromaMinus8, 2);
    unsigned char record10[512];
    const unsigned record10Size = BuildHvcC(vps, sizeof vps, sps10, sps10Size, pps, sizeof pps,
                                            record10, sizeof record10);
    CHECK(record10Size > 0);
    CHECK_EQ_INT(record10[17], 0xFA);
    CHECK_EQ_INT(record10[18], 0xFA);

    /* ---- Annex-B → HVCC ---- */
    unsigned char annexb[256];
    UINTN at = 0;
    const unsigned char start4[4] = {0x00, 0x00, 0x00, 0x01};
    const unsigned char start3[3] = {0x00, 0x00, 0x01};
    struct Piece {
        const unsigned char *data;
        UINTN size;
        bool start4;
    };
    const Piece pieces[5] = {
        {aud, sizeof aud, true}, {vps, sizeof vps, false}, {sps, spsSize, true},
        {pps, sizeof pps, false}, {idr, sizeof idr, true},
    };
    for (unsigned i = 0; i < 5; ++i) {
        if (pieces[i].start4) {
            memcpy(annexb + at, start4, 4);
            at += 4;
        } else {
            memcpy(annexb + at, start3, 3);
            at += 3;
        }
        memcpy(annexb + at, pieces[i].data, pieces[i].size);
        at += pieces[i].size;
    }

    unsigned char avcc[512];
    UINTN avccSize = 0;
    ParamSets sets;
    ParamSetsClear(sets);
    BOOL keyframe = false;
    const INT32 status = ConvertAnnexBToAvcc(kCCHvc1, annexb, at, avcc, sizeof avcc, &avccSize,
                                             &sets, &keyframe);
    CHECK_EQ_INT(status, kOk);
    CHECK(keyframe);
    CHECK(sets.isHevc);
    CHECK_EQ_INT(sets.vpsCount, 1);
    CHECK_EQ_INT(sets.spsCount, 1);
    CHECK_EQ_INT(sets.ppsCount, 1);
    CHECK_EQ_INT(sets.vps[0].size, sizeof vps);
    CHECK(SameBytes(sets.vps[0].bytes, vps, sizeof vps));
    CHECK_EQ_INT(sets.sps[0].size, spsSize);
    CHECK(SameBytes(sets.sps[0].bytes, sps, spsSize));
    CHECK_EQ_INT(sets.pps[0].size, sizeof pps);
    CHECK(SameBytes(sets.pps[0].bytes, pps, sizeof pps));
    /* AUD 被丢掉，只有 IDR 进 sdat。 */
    CHECK_EQ_INT(avccSize, 4 + sizeof idr);
    CHECK_EQ_INT(LoadBE32(avcc), sizeof idr);
    CHECK(SameBytes(avcc + 4, idr, sizeof idr));
    CHECK(!HasFourByteStartCode(avcc, avccSize));
    /* 走 ParamSets 构造 hvcC。 */
    unsigned char fromSets[512];
    CHECK_EQ_INT(BuildConfigurationRecord(sets, fromSets, sizeof fromSets), recordSize);
    CHECK(SameBytes(fromSets, record, recordSize));

    /* 缺 VPS 时 BuildConfigurationRecord 返回 0。 */
    ParamSets noVps = sets;
    noVps.vpsCount = 0;
    CHECK_EQ_INT(BuildConfigurationRecord(noVps, fromSets, sizeof fromSets), 0);
    CHECK_EQ_INT(BuildHvcC(vps, 0, sps, spsSize, pps, sizeof pps, fromSets, sizeof fromSets), 0);

    /* 非 IDR（type 1）：isKeyframe 为 false。 */
    const unsigned char trail[5] = {0x02, 0x01, 0xd0, 0x09, 0x40};
    unsigned char annexb2[64];
    UINTN at2 = 0;
    memcpy(annexb2 + at2, start4, 4);
    at2 += 4;
    memcpy(annexb2 + at2, trail, sizeof trail);
    at2 += sizeof trail;
    CHECK_EQ_INT(ConvertAnnexBToAvcc(kCCHvc1, annexb2, at2, avcc, sizeof avcc, &avccSize, &sets,
                                     &keyframe),
                 kOk);
    CHECK(!keyframe);
    CHECK_EQ_INT(avccSize, 4 + sizeof trail);
}

/* ================= 11. v157：参数集槽满淘汰（多 SPS）=================== */
static void TestParamSetEviction() {
    (void)printf("[10] parameter-set eviction (v157)\n");
    const unsigned char pps[4] = {0x68, 0xCE, 0x3C, 0x80};
    const unsigned char start4[4] = {0x00, 0x00, 0x00, 0x01};
    const unsigned char slice[3] = {0x41, 0x9A, 0x22};
    const unsigned kTotalSps = kMaxParamSetCount + 2u;   /* 6 条不同 SPS，超过 4 槽 */
    unsigned char sps[6][9];
    CHECK(kTotalSps <= 6);
    for (unsigned i = 0; i < kTotalSps; ++i) {
        sps[i][0] = 0x67;
        sps[i][1] = 0x42;
        sps[i][2] = (unsigned char)(0x10u + i);   /* profile_compatibility 不同 */
        sps[i][3] = 0x1f;
        sps[i][4] = 0xE9;
        sps[i][5] = 0x01;
        sps[i][6] = 0x40;
        sps[i][7] = 0x7B;
        sps[i][8] = 0x20;
    }
    unsigned char annexb[1024];
    UINTN at = 0;
    for (unsigned i = 0; i < kTotalSps; ++i) {
        memcpy(annexb + at, start4, 4);
        at += 4;
        memcpy(annexb + at, sps[i], sizeof sps[i]);
        at += sizeof sps[i];
        memcpy(annexb + at, start4, 4);
        at += 4;
        memcpy(annexb + at, pps, sizeof pps);
        at += sizeof pps;
    }
    memcpy(annexb + at, start4, 4);
    at += 4;
    memcpy(annexb + at, slice, sizeof slice);
    at += sizeof slice;

    unsigned char avcc[512];
    UINTN avccSize = 0;
    ParamSets sets;
    ParamSetsClear(sets);
    BOOL keyframe = false;
    CHECK_EQ_INT(ConvertAnnexBToAvcc(kCCAvc1, annexb, at, avcc, sizeof avcc, &avccSize, &sets,
                                     &keyframe),
                 kOk);
    /* 第 3 个及以后的 SPS 绝不能再把整帧打成 kErrTooManyParams。 */
    CHECK_EQ_INT(sets.spsCount, kMaxParamSetCount);
    CHECK_EQ_INT(sets.ppsCount, 1);
    /* 最新一条永远在末尾；最旧的被淘汰。 */
    CHECK_EQ_INT(sets.sps[sets.spsCount - 1].size, sizeof sps[0]);
    CHECK(SameBytes(sets.sps[sets.spsCount - 1].bytes, sps[kTotalSps - 1], sizeof sps[0]));
    CHECK(SameBytes(sets.sps[0].bytes, sps[kTotalSps - kMaxParamSetCount], sizeof sps[0]));

    /* avcC 必须取最新 SPS（profile 字节来自最后一条），不是最旧。 */
    unsigned char record[64];
    const unsigned recordSize = BuildConfigurationRecord(sets, record, sizeof record);
    CHECK_EQ_INT(recordSize, 11u + sizeof sps[0] + sizeof pps);
    CHECK_EQ_INT(record[1], sps[kTotalSps - 1][1]);
    CHECK_EQ_INT(record[2], sps[kTotalSps - 1][2]);
    CHECK_EQ_INT(record[3], sps[kTotalSps - 1][3]);

    /* 跨帧复用再加一条新 SPS：计数夹紧在 kMaxParamSetCount，末尾换成新的。 */
    unsigned char spsNew[9];
    memcpy(spsNew, sps[0], sizeof spsNew);
    spsNew[2] = 0x7E;
    unsigned char annexb2[64];
    UINTN at2 = 0;
    memcpy(annexb2 + at2, start4, 4);
    at2 += 4;
    memcpy(annexb2 + at2, spsNew, sizeof spsNew);
    at2 += sizeof spsNew;
    memcpy(annexb2 + at2, start4, 4);
    at2 += 4;
    memcpy(annexb2 + at2, slice, sizeof slice);
    at2 += sizeof slice;
    CHECK_EQ_INT(ConvertAnnexBToAvcc(kCCAvc1, annexb2, at2, avcc, sizeof avcc, &avccSize, &sets,
                                     &keyframe),
                 kOk);
    CHECK_EQ_INT(sets.spsCount, kMaxParamSetCount);
    CHECK(SameBytes(sets.sps[sets.spsCount - 1].bytes, spsNew, sizeof spsNew));
    CHECK_EQ_INT(BuildConfigurationRecord(sets, record, sizeof record),
                 11u + sizeof spsNew + sizeof pps);
    CHECK_EQ_INT(record[2], spsNew[2]);
}

/* ========================= 10. Eemt 的 sbuf ============================ */
static void TestSampleBuffer() {
    (void)printf("[11] Eemt sbuf atom tree\n");
    unsigned char sps[9] = {0x67, 0x42, 0x00, 0x1f, 0xE9, 0x01, 0x40, 0x7B, 0x20};
    unsigned char pps[4] = {0x68, 0xCE, 0x3C, 0x80};
    unsigned char record[64];
    const unsigned recordSize = BuildAvcC(sps, sizeof sps, pps, sizeof pps, record, sizeof record);
    CHECK(recordSize > 0);

    unsigned char avcc[64];
    StoreBE32(avcc, 6);
    memset(avcc + 4, 0x88, 6);
    const unsigned avccSize = 10;

    SampleBufferParams params;
    memset(&params, 0, sizeof params);
    params.codec = kCCAvc1;
    params.width = 1280;
    params.height = 720;
    params.pts = MakeCMTime(3003, 30000, 1u);
    params.duration = MakeCMTime(1001, 30000, 1u);
    params.avcc = avcc;
    params.avccSize = avccSize;
    params.configRecord = record;
    params.configSize = recordSize;
    params.keyframe = true;

    unsigned char sbuf[2048];
    const unsigned sbufSize = BuildSampleBuffer(params, sbuf, sizeof sbuf);
    CHECK(sbufSize > 0);
    CHECK_EQ_INT(LoadBE32(sbuf), sbufSize);
    CHECK_EQ_INT(LoadBE32(sbuf + 4), kCCSbuf);

    AtomReader reader(sbuf, sbufSize);
    Atom root;
    CHECK(reader.Next(root));
    CHECK_EQ_INT(root.type, kCCSbuf);
    AtomReader inner(root.body);

    /* opts：24 B 小端 CMTime。 */
    Atom atom;
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCOpts);
    CHECK_EQ_INT(atom.body.size, 24);
    CHECK_EQ_INT(LoadLE64(atom.body.data), 3003u);
    CHECK_EQ_INT(LoadLE32(atom.body.data + 8), 30000u);
    CHECK_EQ_INT(LoadLE32(atom.body.data + 12), 1u);

    /* stia：72 B = duration + presentation + decode(invalid)。 */
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCStia);
    CHECK_EQ_INT(atom.body.size, 72);
    CHECK_EQ_INT(LoadLE64(atom.body.data), 1001u);
    CHECK_EQ_INT(LoadLE32(atom.body.data + 8), 30000u);
    CHECK_EQ_INT(LoadLE64(atom.body.data + 24), 3003u);
    CHECK_EQ_INT(LoadLE32(atom.body.data + 32), 30000u);
    CHECK_EQ_INT(LoadLE64(atom.body.data + 48), 0u);
    CHECK_EQ_INT(LoadLE32(atom.body.data + 56), 0u);   /* timescale 0 = invalid */

    /* sdat：AVCC，无起始码。 */
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCSdat);
    CHECK_EQ_INT(atom.body.size, avccSize);
    CHECK(SameBytes(atom.body.data, avcc, avccSize));
    CHECK(!HasFourByteStartCode(atom.body.data, atom.body.size));

    /* nsmp = 1，ssiz = sdat 长度（小端 u32）。 */
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCNsmp);
    CHECK_EQ_INT(atom.body.size, 4);
    CHECK_EQ_INT(LoadLE32(atom.body.data), 1u);
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCSsiz);
    CHECK_EQ_INT(atom.body.size, 4);
    CHECK_EQ_INT(LoadLE32(atom.body.data), avccSize);

    /* fdsc：mdia/vdim/codc + extn{dict{keyv{strk,dict{keyv{strk,datv}}}}}。 */
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCFdsc);
    AtomReader fdsc(atom.body);
    Atom mdia;
    CHECK(fdsc.Next(mdia));
    CHECK_EQ_INT(mdia.type, kCCMdia);
    CHECK_EQ_INT(mdia.body.size, 4);
    CHECK_EQ_INT(LoadLE32(mdia.body.data), FourCC("vide"));
    Atom vdim;
    CHECK(fdsc.Next(vdim));
    CHECK_EQ_INT(vdim.type, kCCVdim);
    CHECK_EQ_INT(vdim.body.size, 8);
    CHECK_EQ_INT(LoadLE32(vdim.body.data), 1280u);
    CHECK_EQ_INT(LoadLE32(vdim.body.data + 4), 720u);
    Atom codc;
    CHECK(fdsc.Next(codc));
    CHECK_EQ_INT(codc.type, kCCCodc);
    CHECK_EQ_INT(codc.body.size, 4);
    CHECK_EQ_INT(LoadLE32(codc.body.data), kCCAvc1);
    Atom extn;
    CHECK(fdsc.Next(extn));
    CHECK_EQ_INT(extn.type, kCCExtn);

    AtomReader extnReader(extn.body);
    Atom dict;
    CHECK(extnReader.Next(dict));
    CHECK_EQ_INT(dict.type, kCCDict);
    AtomReader dictReader(dict.body);
    Atom keyv;
    CHECK(dictReader.Next(keyv));
    CHECK_EQ_INT(keyv.type, kCCKeyv);
    AtomReader keyvReader(keyv.body);
    Atom strk;
    CHECK(keyvReader.Next(strk));
    CHECK_EQ_INT(strk.type, kCCStrk);
    {
        BplistReader stringReader(strk.body.data, strk.body.size);
        BplistRef stringRoot;
        CHECK(stringReader.Root(stringRoot));
        const CHAR8 *text = nullptr;
        UINTN textSize = 0;
        CHECK(stringReader.GetString(stringRoot, text, textSize));
        CHECK_EQ_INT(textSize, 31);
        CHECK(SameBytes(text, "SampleDescriptionExtensionAtoms", 31));
    }
    Atom innerDict;
    CHECK(keyvReader.Next(innerDict));
    CHECK_EQ_INT(innerDict.type, kCCDict);
    AtomReader innerDictReader(innerDict.body);
    Atom innerKeyv;
    CHECK(innerDictReader.Next(innerKeyv));
    CHECK_EQ_INT(innerKeyv.type, kCCKeyv);
    AtomReader innerKeyvReader(innerKeyv.body);
    CHECK(innerKeyvReader.Next(strk));
    {
        BplistReader nameReader(strk.body.data, strk.body.size);
        BplistRef nameRoot;
        CHECK(nameReader.Root(nameRoot));
        const CHAR8 *text = nullptr;
        UINTN textSize = 0;
        CHECK(nameReader.GetString(nameRoot, text, textSize));
        CHECK_EQ_INT(textSize, 4);
        CHECK(SameBytes(text, "avcC", 4));
    }
    Atom datv;
    CHECK(innerKeyvReader.Next(datv));
    CHECK_EQ_INT(datv.type, kCCDatv);
    {
        BplistReader dataReader(datv.body.data, datv.body.size);
        BplistRef dataRoot;
        ByteSpan data;
        CHECK(dataReader.Root(dataRoot));
        CHECK(dataReader.GetData(dataRoot, data));
        CHECK_EQ_INT(data.size, recordSize);
        CHECK(SameBytes(data.data, record, recordSize));
    }

    /* sary{aray{dict{keyv{DependsOnOthers,bulv=false}}}}：关键帧没有 NotSync。 */
    CHECK(inner.Next(atom));
    CHECK_EQ_INT(atom.type, kCCSary);
    AtomReader sary(atom.body);
    Atom aray;
    CHECK(sary.Next(aray));
    CHECK_EQ_INT(aray.type, kCCAray);
    AtomReader arayReader(aray.body);
    Atom attachments;
    CHECK(arayReader.Next(attachments));
    CHECK_EQ_INT(attachments.type, kCCDict);
    AtomReader attachmentsReader(attachments.body);
    Atom attachment;
    CHECK(attachmentsReader.Next(attachment));
    CHECK_EQ_INT(attachment.type, kCCKeyv);
    {
        AtomReader pair(attachment.body);
        Atom strk2;
        CHECK(pair.Next(strk2));
        CHECK_EQ_INT(strk2.type, kCCStrk);
        BplistReader nameReader(strk2.body.data, strk2.body.size);
        BplistRef nameRoot;
        const CHAR8 *text = nullptr;
        UINTN textSize = 0;
        CHECK(nameReader.Root(nameRoot));
        CHECK(nameReader.GetString(nameRoot, text, textSize));
        CHECK_EQ_INT(textSize, 15);
        CHECK(SameBytes(text, "DependsOnOthers", 15));
        Atom bulv;
        CHECK(pair.Next(bulv));
        CHECK_EQ_INT(bulv.type, kCCBulv);
        BplistReader boolReader(bulv.body.data, bulv.body.size);
        BplistRef boolRoot;
        BOOL value = true;
        CHECK(boolReader.Root(boolRoot));
        CHECK(boolReader.GetBool(boolRoot, value));
        CHECK(!value);   /* 关键帧 DependsOnOthers = false */
    }
    CHECK(!attachmentsReader.Next(attachment));   /* 关键帧没有 NotSync 条目 */

    /* 非关键帧：多出 NotSync=true。 */
    params.keyframe = false;
    const unsigned deltaSize = BuildSampleBuffer(params, sbuf, sizeof sbuf);
    CHECK(deltaSize > 0);
    AtomReader deltaReader(sbuf, deltaSize);
    CHECK(deltaReader.Next(root));
    AtomReader deltaInner(root.body);
    Atom saryAtom;
    CHECK(deltaInner.Find(kCCSary, saryAtom));
    AtomReader deltaSary(saryAtom.body);
    CHECK(deltaSary.Next(aray));
    AtomReader deltaAray(aray.body);
    CHECK(deltaAray.Next(attachments));
    AtomReader deltaAttachments(attachments.body);
    CHECK(deltaAttachments.Next(attachment));
    {
        AtomReader pair(attachment.body);
        Atom strk2;
        CHECK(pair.Next(strk2));
        BplistReader nameReader(strk2.body.data, strk2.body.size);
        BplistRef nameRoot;
        const CHAR8 *text = nullptr;
        UINTN textSize = 0;
        CHECK(nameReader.Root(nameRoot));
        CHECK(nameReader.GetString(nameRoot, text, textSize));
        CHECK_EQ_INT(textSize, 7);
        CHECK(SameBytes(text, "NotSync", 7));
        Atom bulv;
        CHECK(pair.Next(bulv));
        BplistReader boolReader(bulv.body.data, bulv.body.size);
        BplistRef boolRoot;
        BOOL value = false;
        CHECK(boolReader.Root(boolRoot));
        CHECK(boolReader.GetBool(boolRoot, value));
        CHECK(value);
    }

    /* 非法参数。 */
    params.keyframe = true;
    params.avcc = nullptr;
    CHECK_EQ_INT(BuildSampleBuffer(params, sbuf, sizeof sbuf), 0);
    params.avcc = avcc;
    params.configRecord = nullptr;
    CHECK_EQ_INT(BuildSampleBuffer(params, sbuf, sizeof sbuf), 0);
    params.configRecord = record;
    params.codec = FourCC("junk");
    CHECK_EQ_INT(BuildSampleBuffer(params, sbuf, sizeof sbuf), 0);
}

/* ==================== 11. Eemt 消息 + 分片 ============================= */
static void TestEemtMessages() {
    (void)printf("[12] Eemt messages + 0x10 fragmentation\n");
    unsigned char uuid[16];
    memset(uuid, 0x33, sizeof uuid);
    unsigned char pixelBufferUUID[16];
    memset(pixelBufferUUID, 0x44, sizeof pixelBufferUUID);

    /* 小 sbuf：一条消息，flags 2、带 requestId。 */
    unsigned char sbuf[64];
    memset(sbuf, 0xab, sizeof sbuf);
    unsigned char message[16384];
    BOOL isLast = false;
    const unsigned smallSize = BuildEmtMessage(uuid, 42, 0, 1, pixelBufferUUID, 0x99, sbuf,
                                               sizeof sbuf, 0, message, sizeof message, &isLast);
    CHECK(smallSize > 0);
    CHECK(isLast);
    CHECK(smallSize <= kMaxSingleMsgBytes);
    VtpvHeader header;
    CHECK(ParseVtpvHeader(message, smallSize, header));
    CHECK_EQ_INT(header.type, kCCEemt);
    CHECK_EQ_INT(header.flags, kFlagHostRequest);
    CHECK_EQ_INT(header.requestId, 0x99u);
    INT64 frame = 0;
    CHECK(ParaS64(message, smallSize, kCCFrm, frame));
    CHECK_EQ_INT(frame, 42);
    INT32 error = 1;
    CHECK(ParaS32(message, smallSize, kCCErr, error));
    CHECK_EQ_INT(error, 0);
    UINT32 encodeFlags = 0;
    CHECK(ParaU32(message, smallSize, kCCEfl, encodeFlags));
    CHECK_EQ_INT(encodeFlags, 1u);
    unsigned char gotUUID[16];
    CHECK(ParaUUID(message, smallSize, kCCUui, gotUUID));
    CHECK(SameBytes(gotUUID, pixelBufferUUID, 16));
    /* v158：同一 UUID 还要以 `,ui+` / `=ui+`（16*count 字节 UUID 数组）出现，
     * 对应 21H461 `_VTParavirtualizationMessageCopyCFUUIDArray` 的数组形态。 */
    ByteSpan uuidArray = {nullptr, 0};
    CHECK(ParaBytes(message, smallSize, kCCUiPlus, kCCTypeUiPlus, uuidArray));
    CHECK_EQ_INT(uuidArray.size, 16);
    CHECK(uuidArray.data && SameBytes(uuidArray.data, pixelBufferUUID, 16));
    ByteSpan sbf;
    CHECK(ParaBytes(message, smallSize, kCCSbf, kTypeSbf, sbf));
    CHECK_EQ_INT(sbf.size, sizeof sbuf);
    CHECK(SameBytes(sbf.data, sbuf, sizeof sbuf));

    /* 丢帧（sbufSize == 0）：单条消息、不带 ,sbf。 */
    const unsigned droppedSize = BuildEmtMessage(uuid, 43, -12904, 3, nullptr, 0x9a, nullptr, 0,
                                                 0, message, sizeof message, &isLast);
    CHECK(droppedSize > 0);
    CHECK(isLast);
    CHECK(!ParaBytes(message, droppedSize, kCCSbf, kTypeSbf, sbf));
    CHECK(ParaU32(message, droppedSize, kCCEfl, encodeFlags));
    CHECK_EQ_INT(encodeFlags, 3u);
    CHECK(ParaUUID(message, droppedSize, kCCUui, gotUUID));   /* nullptr → 全 0 */
    for (unsigned i = 0; i < 16; ++i) CHECK(gotUUID[i] == 0);
    /* 丢帧没有 pixel buffer：不写 `,ui+`（空数组会与“有 0 个 UUID”混淆）。 */
    {
        ByteSpan uuidArray = {nullptr, 0};
        CHECK(!ParaBytes(message, droppedSize, kCCUiPlus, kCCTypeUiPlus, uuidArray));
    }

    /* ---- >16 KiB：造一个 40000 B 的 sdat ---- */
    const unsigned bigSize = 40000;
    unsigned char big[65536];
    for (unsigned i = 0; i < bigSize; ++i) big[i] = (unsigned char)(i * 7u + (i >> 8));
    SampleBufferParams params;
    memset(&params, 0, sizeof params);
    params.codec = kCCAvc1;
    params.width = 3840;
    params.height = 2160;
    params.pts = MakeCMTime(0, 30000, 1u);
    params.duration = MakeCMTime(1001, 30000, 1u);
    params.avcc = big;
    params.avccSize = bigSize;
    const unsigned char record[8] = {1, 0x42, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x01};
    params.configRecord = record;
    params.configSize = sizeof record;
    params.keyframe = true;

    unsigned char bigSbuf[65536];
    const unsigned bigSbufSize = BuildSampleBuffer(params, bigSbuf, sizeof bigSbuf);
    CHECK(bigSbufSize > bigSize);
    CHECK(bigSbufSize > kMaxSingleMsgBytes);

    const UINTN fragmentCount = EmtFragmentCount(bigSbufSize);
    CHECK_EQ_INT(fragmentCount, 3);
    CHECK_EQ_INT(kEmtFirstPayload, 16192u);   /* v158：首片多一个 ,ui+（32 B 预算） */
    CHECK_EQ_INT(kEmtNextPayload, 16320u);

    unsigned char reassembled[65536];
    unsigned reassembledSize = 0;
    unsigned char fragment[16384];
    for (UINTN index = 0; index < fragmentCount; ++index) {
        EmtFragment info;
        CHECK(EmtFragmentAt(bigSbufSize, index, 0x1234u, info));
        CHECK_EQ_INT(info.offset, reassembledSize);
        CHECK(info.size <= (index == 0 ? kEmtFirstPayload : kEmtNextPayload));
        BOOL last = false;
        const unsigned size = BuildEmtMessage(uuid, 77, 0, 1, pixelBufferUUID, 0x1234u, bigSbuf,
                                              bigSbufSize, index, fragment, sizeof fragment, &last);
        CHECK(size > 0);
        CHECK(size <= kMaxSingleMsgBytes);
        CHECK_EQ_INT(last, info.last);
        VtpvHeader fragmentHeader;
        CHECK(ParseVtpvHeader(fragment, size, fragmentHeader));
        CHECK_EQ_INT(fragmentHeader.type, kCCEemt);
        if (info.last) {
            CHECK_EQ_INT(fragmentHeader.flags, kFlagHostRequest);
            CHECK_EQ_INT(fragmentHeader.requestId, 0x1234u);
        } else {
            CHECK_EQ_INT(fragmentHeader.flags, kFlagFragment);
            CHECK_EQ_INT(fragmentHeader.requestId, 0u);
        }
        ByteSpan chunk;
        CHECK(ParaBytes(fragment, size, kCCSbf, kTypeSbf, chunk));
        CHECK_EQ_INT(chunk.size, info.size);
        if (reassembledSize + chunk.size <= sizeof reassembled) {
            memcpy(reassembled + reassembledSize, chunk.data, chunk.size);
        }
        reassembledSize += unsigned(chunk.size);
        /* 首片必须带 ,frm/,err/,efl/,uui；后续片不带。 */
        INT64 fragmentFrame = 0;
        if (index == 0) {
            CHECK(ParaS64(fragment, size, kCCFrm, fragmentFrame));
            CHECK_EQ_INT(fragmentFrame, 77);
            ByteSpan uuidArray = {nullptr, 0};
            CHECK(ParaBytes(fragment, size, kCCUiPlus, kCCTypeUiPlus, uuidArray));
            CHECK_EQ_INT(uuidArray.size, 16);
        } else {
            CHECK(!ParaS64(fragment, size, kCCFrm, fragmentFrame));
        }
    }
    CHECK_EQ_INT(reassembledSize, bigSbufSize);
    CHECK(SameBytes(reassembled, bigSbuf, bigSbufSize));
    EmtFragment invalid;
    CHECK(!EmtFragmentAt(bigSbufSize, fragmentCount, 0, invalid));

    /* ---- EmtFragmenter 与 BuildEmtMessage 完全一致 ---- */
    EmtFragmenter fragmenter;
    fragmenter.Reset(uuid, 77, 0, 1, pixelBufferUUID, 0x1234u, bigSbuf, bigSbufSize);
    CHECK_EQ_INT(fragmenter.Count(), fragmentCount);
    CHECK_EQ_INT(fragmenter.Index(), 0u);
    CHECK(!fragmenter.Done());
    unsigned sent = 0;
    while (!fragmenter.Done()) {
        unsigned char viaIterator[16384];
        UINTN written = 0;
        BOOL last = false;
        CHECK(fragmenter.Next(viaIterator, sizeof viaIterator, written, last));
        BOOL lastDirect = false;
        const unsigned direct = BuildEmtMessage(uuid, 77, 0, 1, pixelBufferUUID, 0x1234u, bigSbuf,
                                                bigSbufSize, sent, fragment, sizeof fragment, &lastDirect);
        CHECK_EQ_INT(written, direct);
        CHECK_EQ_INT(last, lastDirect);
        CHECK(SameBytes(viaIterator, fragment, written));
        ++sent;
    }
    CHECK_EQ_INT(sent, fragmentCount);
    CHECK(fragmenter.Done());
    {
        UINTN written = 1;
        BOOL last = true;
        CHECK(!fragmenter.Next(fragment, sizeof fragment, written, last));
        CHECK_EQ_INT(written, 0u);
    }

    /* 时间戳/容量边界的负例。 */
    CHECK_EQ_INT(BuildEmtMessage(uuid, 1, 0, 1, pixelBufferUUID, 1, bigSbuf, bigSbufSize, 0,
                                 fragment, 100, &isLast),
                 0);
    CHECK_EQ_INT(BuildEmtMessage(uuid, 1, 0, 1, pixelBufferUUID, 1, nullptr, 16, 0, fragment,
                                 sizeof fragment, &isLast),
                 0);
}

/* ================================ main ================================= */
int main() {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    (void)snprintf(g_tmp, sizeof g_tmp, "%s", tmp);
    while (strlen(g_tmp) > 1 && g_tmp[strlen(g_tmp) - 1] == '/') g_tmp[strlen(g_tmp) - 1] = 0;

    (void)printf("== VtParavirtWire host tests (tmp=%s) ==\n", g_tmp);

    TestHeader();
    TestAtoms();
    TestCMTimeAndParams();
    TestBplist();
    TestCapabilityReplies();
    TestEpba();
    TestEfds();
    TestAnnexBH264();
    TestAnnexBHevc();
    TestParamSetEviction();
    TestSampleBuffer();
    TestEemtMessages();

    (void)printf("\n-- checks: %u passed, %u failed\n", g_pass, g_fail);
    (void)printf("-- plutil: %u ok, %u failed, %u skipped\n", g_plutil_ok, g_plutil_bad,
                 g_plutil_skip);
    if (g_plutil_ok == 0 && g_plutil_bad == 0) (void)printf("   (plutil unavailable?)\n");
    if (g_fail || g_plutil_bad) {
        (void)printf("FAILED\n");
        return 1;
    }
    (void)printf("ALL PASS\n");
    return 0;
}
