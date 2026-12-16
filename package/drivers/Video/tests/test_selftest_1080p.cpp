/* test_selftest_1080p.cpp —— Iris2SelfTest1080p.h 的 host 侧回归测试
 *
 * 这个头文件里放的是一个**真实的** 1920x1080 H.264 Constrained Baseline 码流
 * （libx264 编出来的 smptebars，剥掉 SEI 后只剩 SPS+PPS+IDR），以及它解码成 NV12
 * 后必须得到的 CRC32。头文件本身不可能在 host 上被“解码验证”，所以这里验证的是
 * 它的三个可证伪面：
 *
 *   1) 字节面：stream 长度就是 kSelfTest1080pSize，整个字节流的 CRC-32/ISO-HDLC
 *      == kSelfTest1080pStreamCrc32（CRC 实现在本文件里按位重写一遍，且先用
 *      标准向量 "123456789" -> 0xCBF43926 自检，保证不是把错的值抄了两遍）；
 *   2) 语法面：Annex-B 恰好 3 个 NAL（7/8/5），起始码合法，EBSP 里没有残留的
 *      00 00 00/01/02（即转义正确、没有 SEI/AUD/filler 夹带）；SPS 现场解析出
 *      profile 66 + constraint_set0|set1、level 4.0、裁剪后 1920x1080、max_num_ref
 *      _frames 1；PPS 是 CAVLC；IDR 是 I 片 —— 也就是说“1920x1080 Constrained
 *      Baseline”这句话是被解析出来的，不是注释里写死的；
 *   3) 期望值面：Y/UV 的 CRC 非零且互不相同，non-zero 计数等于平面字节数且都
 *      > 90%，两张平面加起来正好 3110400 字节（1920*1080*3/2）。
 *
 * 真正的解码正确性只能上设备验证（RunH264SelfTest 用这些常量比对 FBD 帧），本文件
 * 保证的是“拿去做比对的那些常量本身没写错、码流本身是它声称的那个东西”。
 *
 * 编译契约：-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror，且零静态构造器。
 */
#include <cstdio>

#include "Iris2SelfTest1080p.h"

using namespace dagu_video;

namespace {

int g_failures = 0;
int g_checks = 0;

void CheckU32(const char* label, UINT32 got, UINT32 want) {
  ++g_checks;
  if (got != want) {
    ++g_failures;
    std::printf("FAIL %s: got 0x%08x (%u), want 0x%08x (%u)\n", label, got, got, want, want);
  }
}

void CheckTrue(const char* label, BOOL cond) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL %s\n", label);
  }
}

// ---------------------------------------------------------------------------
// CRC-32/ISO-HDLC，按位实现，与 Iris2SelfTest.cpp 的 Crc32Update/Crc32 逐位一致
// （poly 0xEDB88320u、init 0xFFFFFFFF、final xor 0xFFFFFFFF = zlib.crc32）。
// 单独再写一遍，是为了让“头文件里的常量”和“独立实现算出来的值”互相对账：任何一边
// 写错都会被抓到，而不是两边抄同一个错数。
// ---------------------------------------------------------------------------
constexpr UINT32 kCrc32Poly = 0xEDB88320u;

UINT32 Crc32(const UINT8* data, UINT32 length) {
  UINT32 crc = 0xFFFFFFFFu;
  for (UINT32 i = 0; i < length; ++i) {
    crc ^= data[i];
    for (UINT32 bit = 0; bit < 8u; ++bit) {
      crc = (crc & 1u) ? ((crc >> 1) ^ kCrc32Poly) : (crc >> 1);
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

// 文档里点名的语义：Crc32Update(0xFFFFFFFF) ^ 0xFFFFFFFF 才是 zlib.crc32。
// MeasureRows 也是这么拼的（先喂 0xFFFFFFFF，最后 xor），所以这里显式复算一次。
UINT32 Crc32Update(UINT32 seed, const UINT8* data, UINT32 length) {
  UINT32 crc = seed;
  for (UINT32 i = 0; i < length; ++i) {
    crc ^= data[i];
    for (UINT32 bit = 0; bit < 8u; ++bit) {
      crc = (crc & 1u) ? ((crc >> 1) ^ kCrc32Poly) : (crc >> 1);
    }
  }
  return crc;
}

// ---------------------------------------------------------------------------
// 极简 bit reader：只为在测试里现场解析 SPS/PPS/IDR 头，不做完整解码。
// ---------------------------------------------------------------------------
struct Bits {
  const UINT8* data;
  UINT32 length;   // 字节数
  UINT32 pos;      // bit 位置
  UINT32 overrun;
};

void BitsStart(Bits* b, const UINT8* data, UINT32 length) {
  b->data = data;
  b->length = length;
  b->pos = 0u;
  b->overrun = 0u;
}

UINT32 TakeU(Bits* b, UINT32 count) {
  UINT32 v = 0u;
  for (UINT32 i = 0; i < count; ++i) {
    if (b->pos >= b->length * 8u) {
      b->overrun = 1u;
      return v;
    }
    const UINT32 byte = b->data[b->pos >> 3];
    const UINT32 bit = (byte >> (7u - (b->pos & 7u))) & 1u;
    b->pos++;
    v = (v << 1) | bit;
  }
  return v;
}

UINT32 TakeUE(Bits* b) {
  UINT32 zeros = 0u;
  while (TakeU(b, 1u) == 0u) {
    if (b->overrun != 0u || zeros > 31u) {
      b->overrun = 1u;
      return 0u;
    }
    zeros++;
  }
  if (zeros == 0u) return 0u;
  return (1u << zeros) - 1u + TakeU(b, zeros);
}

INT32 TakeSE(Bits* b) {
  const UINT32 k = TakeUE(b);
  return (k & 1u) ? static_cast<INT32>((k + 1u) / 2u) : -static_cast<INT32>(k / 2u);
}

// ---------------------------------------------------------------------------
// Annex-B 扫描：返回 NAL 数，逐项给出起始码长度、起始偏移、NAL 头字节、载荷长度。
// 同一套扫描也用来断言“没有第 4 个 NAL”。
// ---------------------------------------------------------------------------
struct NalRef {
  UINT32 start;      // 起始码的第一个字节偏移
  UINT32 sc_len;     // 3 或 4
  UINT32 type;
  UINT32 ref_idc;
  UINT32 payload;    // 去掉起始码与 NAL 头之后的字节数
  UINT32 payload_at; // 载荷首字节偏移
};

constexpr UINT32 kMaxNal = 8u;

UINT32 ScanAnnexB(const UINT8* data, UINT32 size, NalRef* out, UINT32 capacity) {
  UINT32 count = 0u;
  UINT32 i = 0u;
  while (i + 3u <= size) {
    UINT32 sc = 0u;
    if (i + 4u <= size && data[i] == 0x00u && data[i + 1u] == 0x00u && data[i + 2u] == 0x00u &&
        data[i + 3u] == 0x01u) {
      sc = 4u;
    } else if (data[i] == 0x00u && data[i + 1u] == 0x00u && data[i + 2u] == 0x01u) {
      sc = 3u;
    }
    if (sc == 0u) {
      ++i;
      continue;
    }
    if (count < capacity) {
      NalRef* n = &out[count];
      n->start = i;
      n->sc_len = sc;
      n->type = (i + sc < size) ? (data[i + sc] & 0x1Fu) : 0xFFFFFFFFu;
      n->ref_idc = (i + sc < size) ? ((data[i + sc] >> 5) & 0x03u) : 0u;
      n->payload_at = i + sc + 1u;
    }
    count++;
    i += sc + 1u;
  }
  // 回填每个 NAL 的载荷长度：以下一个起始码（或结尾）为界。
  for (UINT32 k = 0; k + 1u < count && k + 1u < capacity; ++k) {
    out[k].payload = out[k + 1u].start - out[k].payload_at;
  }
  if (count != 0u && count <= capacity) {
    out[count - 1u].payload = size - out[count - 1u].payload_at;
  }
  return count;
}

// EBSP 合法性：载荷里不允许出现 00 00 00 / 00 00 01 / 00 00 02 —— 这些只在
// emulation_prevention_three_byte 之后才允许，泄漏即说明转义坏了。
BOOL EbspClean(const UINT8* data, const NalRef& nal) {
  UINT32 zeros = 0u;
  for (UINT32 i = 0; i < nal.payload; ++i) {
    const UINT8 byte = data[nal.payload_at + i];
    if (zeros >= 2u && byte <= 0x02u) return false;
    zeros = (byte == 0x00u) ? zeros + 1u : 0u;
  }
  return true;
}

// ---------------------------------------------------------------------------
// SPS 现场解析（ITU-T H.264 §7.3.2.1）。只解到裁剪与 VUI 存在标志为止，
// 但足以证伪“这条流不是 1920x1080 Constrained Baseline”。
// ---------------------------------------------------------------------------
struct SpsInfo {
  UINT32 profile_idc;
  UINT32 constraint_set0;
  UINT32 constraint_set1;
  UINT32 level_idc;
  UINT32 seq_parameter_set_id;
  UINT32 pic_order_cnt_type;
  UINT32 max_num_ref_frames;
  UINT32 frame_mbs_only;
  UINT32 width;
  UINT32 height;      // 裁剪后的显示尺寸
  UINT32 crop_bottom;
  UINT32 vui_present;
};

// 把 EBSP 载荷（含 NAL 头之后的字节）还原成 RBSP：删掉 00 00 03 里的 03。
UINT32 Unescape(const UINT8* src, UINT32 size, UINT8* dst, UINT32 capacity) {
  UINT32 n = 0u;
  UINT32 zeros = 0u;
  for (UINT32 i = 0; i < size; ++i) {
    if (zeros >= 2u && src[i] == 0x03u) {
      zeros = 0u;  // emulation_prevention_three_byte，丢弃
      continue;
    }
    if (n >= capacity) return n;
    dst[n++] = src[i];
    zeros = (src[i] == 0x00u) ? zeros + 1u : 0u;
  }
  return n;
}

BOOL ParseSps(const UINT8* rbsp, UINT32 size, SpsInfo* out) {
  Bits b;
  BitsStart(&b, rbsp, size);
  out->profile_idc = TakeU(&b, 8u);
  const UINT32 flags = TakeU(&b, 8u);
  out->constraint_set0 = (flags >> 7) & 1u;
  out->constraint_set1 = (flags >> 6) & 1u;
  out->level_idc = TakeU(&b, 8u);
  out->seq_parameter_set_id = TakeUE(&b);
  const UINT32 log2_max_frame_num = TakeUE(&b) + 4u;
  out->pic_order_cnt_type = TakeUE(&b);
  if (b.overrun != 0u) return false;
  if (out->pic_order_cnt_type == 0u) {
    (VOID)TakeUE(&b);  // log2_max_pic_order_cnt_lsb_minus4
  } else if (out->pic_order_cnt_type == 1u) {
    (VOID)TakeU(&b, 1u);  // delta_pic_order_always_zero_flag
    (VOID)TakeSE(&b);     // offset_for_non_ref_pic
    (VOID)TakeSE(&b);     // offset_for_top_to_bottom_field
    const UINT32 cycle = TakeUE(&b);
    for (UINT32 i = 0; i < cycle && b.overrun == 0u; ++i) (VOID)TakeSE(&b);
  }
  out->max_num_ref_frames = TakeUE(&b);
  (VOID)TakeU(&b, 1u);  // gaps_in_frame_num_value_allowed_flag
  const UINT32 width_mbs = TakeUE(&b) + 1u;
  const UINT32 height_map_units = TakeUE(&b) + 1u;
  out->frame_mbs_only = TakeU(&b, 1u);
  if (out->frame_mbs_only == 0u) (VOID)TakeU(&b, 1u);  // mb_adaptive_frame_field_flag
  (VOID)TakeU(&b, 1u);                                  // direct_8x8_inference_flag
  const UINT32 crop_flag = TakeU(&b, 1u);
  UINT32 crop_left = 0u, crop_right = 0u, crop_top = 0u, crop_bottom = 0u;
  if (crop_flag != 0u) {
    crop_left = TakeUE(&b);
    crop_right = TakeUE(&b);
    crop_top = TakeUE(&b);
    crop_bottom = TakeUE(&b);
  }
  out->vui_present = TakeU(&b, 1u);
  if (b.overrun != 0u) return false;
  // frame_mbs_only_flag == 1 时 pic_height_in_map_units == 帧高（单位 16）。
  const UINT32 coded_width = width_mbs * 16u;
  const UINT32 coded_height = height_map_units * 16u;
  // §7.4.2.1.1：FrameCroppingOffset 在 4:2:0 下以 chroma_sample 为单位(=2 行/2 列)。
  out->width = coded_width - (crop_left + crop_right) * 2u;
  out->height = coded_height - (crop_top + crop_bottom) * 2u;
  out->crop_bottom = crop_bottom;
  (VOID)log2_max_frame_num;  // 只关心它存在，不参与断言
  return true;
}

// ---------------------------------------------------------------------------
// 静态门禁：常量之间的关系（编译期就该成立的先在这里确认一遍）。
// ---------------------------------------------------------------------------
void TestConstants() {
  CheckU32("width", kSelfTest1080pWidth, 1920u);
  CheckU32("height", kSelfTest1080pHeight, 1080u);
  CheckTrue("nv12 bytes == w*h*3/2", kSelfTest1080pNv12Bytes == 3110400u);
  CheckTrue("y plane bytes == w*h", kSelfTest1080pWidth * kSelfTest1080pHeight == 2073600u);
  CheckTrue("uv plane bytes == w*h/2", kSelfTest1080pWidth * kSelfTest1080pHeight / 2u == 1036800u);
  // 2 KiB..16 KiB：塞进内核 .rodata 是可行的，而且不是“假码流”。
  CheckTrue("stream size in [2KiB,16KiB]",
            kSelfTest1080pSize >= 2048u && kSelfTest1080pSize <= 16384u);
  CheckTrue("stream size == sizeof(array)",
            static_cast<UINT32>(sizeof(kSelfTest1080pData)) == kSelfTest1080pSize);
  CheckU32("nal count", kSelfTest1080pNalCount, 3u);
  // 两个平面的期望值必须不同，否则“混淆 Cb/Cr 也照样过”。
  CheckTrue("y/uv crc differ", kSelfTest1080pExpectedYCrc32 != kSelfTest1080pExpectedUvCrc32);
  CheckTrue("y crc nonzero", kSelfTest1080pExpectedYCrc32 != 0u);
  CheckTrue("uv crc nonzero", kSelfTest1080pExpectedUvCrc32 != 0u);
  CheckTrue("stream crc differs from plane crcs",
            kSelfTest1080pStreamCrc32 != kSelfTest1080pExpectedYCrc32 &&
                kSelfTest1080pStreamCrc32 != kSelfTest1080pExpectedUvCrc32);
  // non-zero 阈值：要求 > 90% 非零，且不超过平面大小（否则常量本身矛盾）。
  const UINT32 y_bytes = kSelfTest1080pWidth * kSelfTest1080pHeight;
  const UINT32 uv_bytes = y_bytes / 2u;
  CheckTrue("y nonzero in (90%,100%]",
            kSelfTest1080pExpectedYNonzero * 10u > y_bytes * 9u &&
                kSelfTest1080pExpectedYNonzero <= y_bytes);
  CheckTrue("uv nonzero in (90%,100%]",
            kSelfTest1080pExpectedUvNonzero * 10u > uv_bytes * 9u &&
                kSelfTest1080pExpectedUvNonzero <= uv_bytes);
}

void TestCrcSelfCheck() {
  // CRC-32/ISO-HDLC 的标准检查值：ASCII "123456789" -> 0xCBF43926。
  // 这一条不过，后面所有 CRC 断言都没有意义。
  static const UINT8 kCheck[9] = {0x31u, 0x32u, 0x33u, 0x34u, 0x35u,
                                  0x36u, 0x37u, 0x38u, 0x39u};
  CheckU32("crc32 vector", Crc32(kCheck, 9u), 0xCBF43926u);
  // 空串 CRC = 0，以及 Crc32 == Crc32Update(...)^0xFFFFFFFF 的等价关系。
  CheckU32("crc32 empty", Crc32(kCheck, 0u), 0u);
  CheckU32("crc32 update equivalence",
           Crc32Update(0xFFFFFFFFu, kCheck, 9u) ^ 0xFFFFFFFFu, 0xCBF43926u);
}

void TestStreamBytes() {
  const UINT8* data = kSelfTest1080pData;
  const UINT32 size = kSelfTest1080pSize;

  CheckU32("stream crc32", Crc32(data, size), kSelfTest1080pStreamCrc32);
  // 与 Crc32Update 形式对账（MeasureRows 用的就是这一条路径）。
  CheckU32("stream crc32 (update form)", Crc32Update(0xFFFFFFFFu, data, size) ^ 0xFFFFFFFFu,
           kSelfTest1080pStreamCrc32);

  // 头必须是 4 字节起始码 + 0x67（nal_ref_idc 3, type 7）。
  CheckU32("first byte", data[0], 0x00u);
  CheckU32("second byte", data[1], 0x00u);
  CheckU32("third byte", data[2], 0x00u);
  CheckU32("fourth byte", data[3], 0x01u);
  CheckU32("sps nal header", data[4], 0x67u);

  NalRef nals[kMaxNal];
  const UINT32 count = ScanAnnexB(data, size, nals, kMaxNal);
  CheckU32("nal count found", count, kSelfTest1080pNalCount);
  if (count != kSelfTest1080pNalCount) return;

  // 顺序固定：SPS(7) -> PPS(8) -> IDR(5)，且没有 SEI(6)/AUD(9)/filler(12)。
  CheckU32("nal0 type", nals[0].type, 7u);
  CheckU32("nal1 type", nals[1].type, 8u);
  CheckU32("nal2 type", nals[2].type, 5u);
  CheckU32("nal0 start code", nals[0].sc_len, 4u);
  CheckU32("nal1 start code", nals[1].sc_len, 4u);
  CheckU32("nal2 start code", nals[2].sc_len, 3u);
  CheckU32("nal0 start offset", nals[0].start, 0u);
  CheckU32("nal0 ref_idc", nals[0].ref_idc, 3u);
  CheckU32("nal1 ref_idc", nals[1].ref_idc, 3u);
  CheckU32("nal2 ref_idc", nals[2].ref_idc, 3u);
  // 各级长度：SPS 很小、PPS 只剩几个字节、IDR 占绝大部分。
  CheckTrue("sps payload plausible", nals[0].payload >= 10u && nals[0].payload <= 64u);
  CheckTrue("pps payload plausible", nals[1].payload >= 3u && nals[1].payload <= 16u);
  CheckTrue("idr dominates the stream", nals[2].payload > size / 2u);
  // 三个 NAL 必须严丝合缝地铺满整个 buffer。
  CheckU32("nal coverage", nals[2].payload_at + nals[2].payload, size);
  // 每个载体的 EBSP 都必须干净（00 00 0x 只允许出现在转义之后）。
  for (UINT32 i = 0; i < count; ++i) {
    if (!EbspClean(data, nals[i])) {
      ++g_checks;
      ++g_failures;
      std::printf("FAIL nal%u ebsp has an unescaped 00 00 0x\n", i);
    } else {
      ++g_checks;
    }
  }
}

void TestSpsAndPps() {
  const UINT8* data = kSelfTest1080pData;
  const UINT32 size = kSelfTest1080pSize;
  NalRef nals[kMaxNal];
  const UINT32 count = ScanAnnexB(data, size, nals, kMaxNal);
  if (count != kSelfTest1080pNalCount) return;

  UINT8 rbsp[256];
  const UINT32 sps_len = Unescape(data + nals[0].payload_at, nals[0].payload, rbsp, sizeof(rbsp));
  SpsInfo sps;
  const BOOL ok = ParseSps(rbsp, sps_len, &sps);
  CheckTrue("sps parses", ok);
  if (!ok) return;

  CheckU32("sps profile_idc", sps.profile_idc, 66u);            // Baseline
  CheckU32("sps constraint_set0", sps.constraint_set0, 1u);     // Constrained Baseline
  CheckU32("sps constraint_set1", sps.constraint_set1, 1u);     // Baseline compatible
  CheckU32("sps level_idc", sps.level_idc, 40u);                // Level 4.0
  CheckU32("sps id", sps.seq_parameter_set_id, 0u);
  CheckU32("sps poc type", sps.pic_order_cnt_type, 2u);         // 片里无 POC 语法
  CheckU32("sps max_num_ref_frames", sps.max_num_ref_frames, 1u);
  CheckU32("sps frame_mbs_only", sps.frame_mbs_only, 1u);       // 逐行
  // 关键断言：裁剪后必须是 1920x1080，而不是编码网格的 1920x1088。
  CheckU32("sps width", sps.width, 1920u);
  CheckU32("sps height (after crop)", sps.height, 1080u);
  CheckU32("sps crop_bottom_offset", sps.crop_bottom, 4u);      // (1088-1080)/2
  // VUI 是存在的（aspect/timing/bitstream_restriction），但不是硬性断言项：
  // 只确认这个字段被解析到了（x264 在 level>=1 时总会写）。
  CheckU32("sps vui present", sps.vui_present, 1u);

  // PPS：CAVLC + pic_init_qp_minus26 = 2 (QP 28)，deblocking_filter_control 存在。
  UINT8 pps_rbsp[64];
  const UINT32 pps_len = Unescape(data + nals[1].payload_at, nals[1].payload, pps_rbsp,
                                  sizeof(pps_rbsp));
  Bits b;
  BitsStart(&b, pps_rbsp, pps_len);
  CheckU32("pps id", TakeUE(&b), 0u);
  CheckU32("pps sps id", TakeUE(&b), 0u);
  CheckU32("pps entropy_coding_mode (0=CAVLC)", TakeU(&b, 1u), 0u);
  CheckU32("pps bottom_field_pic_order_in_frame", TakeU(&b, 1u), 0u);
  CheckU32("pps num_slice_groups_minus1", TakeUE(&b), 0u);
  CheckU32("pps num_ref_idx_l0_minus1", TakeUE(&b), 0u);
  CheckU32("pps num_ref_idx_l1_minus1", TakeUE(&b), 0u);
  CheckU32("pps weighted_pred_flag", TakeU(&b, 1u), 0u);
  CheckU32("pps weighted_bipred_idc", TakeU(&b, 2u), 0u);
  CheckU32("pps pic_init_qp_minus26 (=QP28-26)", static_cast<UINT32>(TakeSE(&b)), 2u);
  (VOID)TakeSE(&b);  // pic_init_qs_minus26
  (VOID)TakeSE(&b);  // chroma_qp_index_offset
  CheckU32("pps deblocking_filter_control_present", TakeU(&b, 1u), 1u);
  CheckU32("pps constrained_intra_pred_flag", TakeU(&b, 1u), 0u);
  CheckU32("pps redundant_pic_cnt_present_flag", TakeU(&b, 1u), 0u);

  // IDR 片头：first_mb_in_slice 0、slice_type 2 (I)、pps 0、frame_num 0。
  UINT8 idr_rbsp[64];
  const UINT32 idr_len =
      Unescape(data + nals[2].payload_at, nals[2].payload, idr_rbsp, sizeof(idr_rbsp));
  Bits s;
  BitsStart(&s, idr_rbsp, idr_len);
  CheckU32("idr first_mb_in_slice", TakeUE(&s), 0u);
  // slice_type 7 与 2 都是 I，但 7 表示"本图像内所有 slice 都是 I"，libx264 用 7。
  CheckU32("idr slice_type (7=I, all slices I)", TakeUE(&s), 7u);
  CheckU32("idr pps id", TakeUE(&s), 0u);
  CheckU32("idr frame_num", TakeU(&s, 4u), 0u);  // log2_max_frame_num_minus4 == 0 -> 4 bit
}

}  // namespace

int main() {
  TestConstants();
  TestCrcSelfCheck();
  TestStreamBytes();
  TestSpsAndPps();

  if (g_failures != 0) {
    std::printf("test_selftest_1080p: %d/%d checks FAILED\n", g_failures, g_checks);
    return 1;
  }
  std::printf("test_selftest_1080p: ok (%d checks) stream=%u bytes nals=%u "
              "stream_crc=0x%08x y_crc=0x%08x uv_crc=0x%08x y_nz=%u uv_nz=%u\n",
              g_checks, kSelfTest1080pSize, kSelfTest1080pNalCount,
              kSelfTest1080pStreamCrc32, kSelfTest1080pExpectedYCrc32,
              kSelfTest1080pExpectedUvCrc32, kSelfTest1080pExpectedYNonzero,
              kSelfTest1080pExpectedUvNonzero);
  return 0;
}
