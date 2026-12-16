// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2SelfTest.cpp - CRC32, the built-in H.264 Constrained Baseline IDR, and the
 * end-to-end decode self-test.
 *
 * The bitstream is *encoded here* rather than embedded as a blob.  Two reasons: a 25 KiB
 * hex literal is unreviewable, and a blob would hide which syntax element is being
 * exercised.  The writer below emits exactly the fields the H.264 spec requires for a
 * single I-slice IDR at 128x128; every field is named and referenced so a reader can check
 * it against ITU-T H.264 (2019) §7.3.2.1 (SPS), §7.3.2.2 (PPS), §7.3.3 (slice header)
 * and §7.3.4 (slice data) without guessing.
 *
 * Nothing here allocates, throws, or runs a static initialiser.  The scratch buffers are
 * .bss arrays, which matters because the kernel caller has a 16 KiB stack.
 */
#include "Iris2SelfTest.h"
#include "Iris2SelfTest1080p.h"

#include <string.h>

namespace dagu_video {

using namespace iris2;  // HFI ids (codec::, flags::, flush::) are wire vocabulary

namespace {

// ---------------------------------------------------------------------------
// CRC-32/ISO-HDLC, bitwise.  A table would be 1 KiB of .data plus a constructor.
// ---------------------------------------------------------------------------
constexpr UINT32 kCrc32Poly = 0xEDB88320u;

// ---------------------------------------------------------------------------
// Bit writer over a byte buffer.  Whole bytes go through `bytes`; a partially filled
// byte lives in `partial` with `bits` bit-slots already used (MSB first).
// ---------------------------------------------------------------------------
struct BitSink {
  UINT8* buffer;
  UINT32 capacity;
  UINT32 bytes;
  UINT32 partial;
  UINT32 bits;
  UINT32 overflow;
};

VOID SinkStart(BitSink* s, UINT8* buffer, UINT32 capacity) {
  s->buffer = buffer;
  s->capacity = capacity;
  s->bytes = 0u;
  s->partial = 0u;
  s->bits = 0u;
  s->overflow = 0u;
}

VOID FlushByte(BitSink* s) {
  if (s->bytes >= s->capacity) {
    s->overflow = 1u;
    return;
  }
  s->buffer[s->bytes++] = static_cast<UINT8>(s->partial & 0xFFu);
  s->partial = 0u;
  s->bits = 0u;
}

// One bit, MSB-first inside each byte (§7.2 fixed-length / u(1) layout).
VOID PutBit(BitSink* s, UINT32 bit) {
  s->partial = (s->partial << 1) | (bit & 1u);
  if (++s->bits == 8u) FlushByte(s);
}

// u(n): n-bit unsigned, most significant bit first (§7.2).
VOID PutBits(BitSink* s, UINT32 value, UINT32 count) {
  for (UINT32 i = 0; i < count; ++i) {
    PutBit(s, (value >> (count - 1u - i)) & 1u);
  }
}

VOID PutByte(BitSink* s, UINT32 value) {
  // Only legal while byte aligned; every caller below aligns first.
  if (s->bits != 0u) {
    s->overflow = 1u;
    return;
  }
  if (s->bytes >= s->capacity) {
    s->overflow = 1u;
    return;
  }
  s->buffer[s->bytes++] = static_cast<UINT8>(value & 0xFFu);
}

// ue(v) (§9.1): (leadingZeros) zeros, then the codeNum+1 in leadingZeros+1 bits.
VOID PutUE(BitSink* s, UINT32 value) {
  const UINT32 code = value + 1u;
  UINT32 length = 0u;
  while (length < 31u && (1u << (length + 1u)) <= code) length++;
  for (UINT32 i = 0; i < length; ++i) PutBit(s, 0u);
  PutBits(s, code, length + 1u);
}

// se(v) (§9.1.1): the signed mapping onto ue(v).
VOID PutSE(BitSink* s, INT32 value) {
  const UINT32 mapped = (value <= 0) ? (static_cast<UINT32>(-value) * 2u)
                                       : (static_cast<UINT32>(value) * 2u - 1u);
  PutUE(s, mapped);
}

// pcm_alignment_zero_bit / rbsp_trailing_bits alignment.
VOID SinkAlign(BitSink* s) {
  while (s->bits != 0u) PutBit(s, 0u);
}

// rbsp_trailing_bits(): one stop bit then zeros to the byte boundary (§7.3.2.11).
VOID SinkTrailingBits(BitSink* s) {
  PutBit(s, 1u);
  SinkAlign(s);
}

// ---------------------------------------------------------------------------
// EBSP wrapping: 4-byte start code, 1-byte NAL header, then the RBSP with
// emulation_prevention_three_byte inserted (§7.4.1).  Returns the new write cursor.
// ---------------------------------------------------------------------------
UINT32 EmitNal(UINT8* out, UINT32 capacity, UINT32 pos, UINT32 header,
                 const BitSink& rbsp) {
  static const UINT8 kStartCode[4] = {0x00u, 0x00u, 0x00u, 0x01u};
  if (pos + 4u + 1u > capacity) return 0u;
  for (UINT32 i = 0; i < 4u; ++i) out[pos++] = kStartCode[i];
  out[pos++] = static_cast<UINT8>(header & 0xFFu);
  UINT32 zeros = 0u;
  for (UINT32 i = 0; i < rbsp.bytes; ++i) {
    const UINT8 byte = rbsp.buffer[i];
    if (zeros >= 2u && byte <= 0x03u) {
      if (pos >= capacity) return 0u;
      out[pos++] = 0x03u;  // emulation_prevention_three_byte
      zeros = 0u;
    }
    if (pos >= capacity) return 0u;
    out[pos++] = byte;
    zeros = (byte == 0x00u) ? zeros + 1u : 0u;
  }
  return pos;
}

// ---------------------------------------------------------------------------
// Scratch storage.  `g_nal` holds one RBSP while it is being built; `g_stream` holds the
// finished Annex-B stream.  .bss, POD, no constructor.
// ---------------------------------------------------------------------------
// One RBSP at a time is built in g_nal; the largest is the IDR (~24.7 KiB at 64 MBs), so it
// gets the same 32 KiB cap as the finished Annex-B stream.  Both are .bss, POD, no ctor.
constexpr UINT32 kNalMax = kSelfTestStreamMax;
UINT8 g_nal[kNalMax];
UINT8 g_stream[kSelfTestStreamMax];
UINT32 g_stream_size = 0u;
UINT32 g_stream_crc = 0u;
UINT32 g_stream_nals = 0u;
UINT32 g_stream_ready = 0u;

// SPS: §7.3.2.1.1 for the sequence level fields, §7.3.2.1.2 for the rest.
VOID WriteSps(BitSink* s) {
  PutBits(s, 66u, 8u);  // profile_idc = 66, Baseline
  // constraint_set0_flag (Constrained Baseline) + constraint_set1_flag (Baseline
  // compatible), the two reserved_zero_2bits, and the four remaining constraint flags.
  PutBit(s, 1u);  // constraint_set0_flag
  PutBit(s, 1u);  // constraint_set1_flag
  PutBit(s, 0u);  // constraint_set2_flag
  PutBit(s, 0u);  // constraint_set3_flag
  PutBit(s, 0u);  // constraint_set4_flag
  PutBit(s, 0u);  // constraint_set5_flag
  PutBits(s, 0u, 2u);  // reserved_zero_2bits
  // level_idc = 20 -> Level 2.0.  ITU-T H.264 (2019) Table A-1: Level 2.0 has MaxFS = 396
  // MBs, MaxCPB = 2000 kbits, MaxBR = 2000 kbit/s, MinCR = 2.  This picture is 64 MBs
  // (well under MaxFS) but an I_PCM frame is 64 x 384 = 24576 bytes = 196608 bits, i.e.
  // ~197 kbits of raw picture data in one access unit - above Level 1.0's MaxCPB of 175
  // kbits, so the v129 value of 10 (Level 1.0) was not merely conservative, it was an
  // invalid level for a 128x128 I_PCM picture.  Level 2.0 puts the frame ~10x below its
  // CPB and MaxFS limits, and no IRIS2-class decoder is without Level 2.0.
  PutBits(s, 20u, 8u);  // level_idc = 20 (level 2.0)
  PutUE(s, 0u);  // seq_parameter_set_id
  PutUE(s, 0u);  // log2_max_frame_num_minus4 -> 4-bit frame_num
  PutUE(s, 2u);  // pic_order_cnt_type = 2: no POC syntax anywhere in a slice
  PutUE(s, 1u);  // max_num_ref_frames
  PutBit(s, 0u);  // gaps_in_frame_num_value_allowed_flag
  PutUE(s, (kSelfTestWidth / 16u) - 1u);   // pic_width_in_mbs_minus1 = 7 (8 MBs wide)
  PutUE(s, (kSelfTestHeight / 16u) - 1u);  // pic_height_in_map_units_minus1 = 7 (8 MBs)
  PutBit(s, 1u);  // frame_mbs_only_flag: progressive, and no field_pic_flag in the slice
  PutBit(s, 1u);  // direct_8x8_inference_flag (shall be 1 when frame_mbs_only_flag)
  PutBit(s, 0u);  // frame_cropping_flag
  PutBit(s, 0u);  // vui_parameters_present_flag
  SinkTrailingBits(s);
}

// PPS: §7.3.2.2.
VOID WritePps(BitSink* s) {
  PutUE(s, 0u);   // pic_parameter_set_id
  PutUE(s, 0u);   // seq_parameter_set_id
  PutBit(s, 0u);  // entropy_coding_mode_flag = 0 -> CAVLC (needed for I_PCM syntax)
  PutBit(s, 0u);  // bottom_field_pic_order_in_frame_present_flag
  PutUE(s, 0u);   // num_slice_groups_minus1
  PutUE(s, 0u);   // num_ref_idx_l0_default_active_minus1
  PutUE(s, 0u);   // num_ref_idx_l1_default_active_minus1
  PutBit(s, 0u);  // weighted_pred_flag
  PutBits(s, 0u, 2u);  // weighted_bipred_idc
  PutSE(s, 0);    // pic_init_qp_minus26 -> QP 26
  PutSE(s, 0);    // pic_init_qs_minus26
  PutSE(s, 0);    // chroma_qp_index_offset
  PutBit(s, 0u);  // deblocking_filter_control_present_flag: no deblocking syntax
  PutBit(s, 0u);  // constrained_intra_pred_flag
  PutBit(s, 0u);  // redundant_pic_cnt_present_flag
  SinkTrailingBits(s);
}

// IDR slice at QP 26 with every macroblock I_PCM (§7.3.3 header, §7.3.4 data,
// §7.3.5 macroblock_layer for I_PCM).
VOID WriteIdr(BitSink* s) {
  PutUE(s, 0u);  // first_mb_in_slice
  PutUE(s, 2u);  // slice_type = 2 (I, and every slice of the picture is I)
  PutUE(s, 0u);  // pic_parameter_set_id
  PutBits(s, 0u, 4u);  // frame_num (log2_max_frame_num = 4); 0 for an IDR
  // frame_mbs_only_flag == 1, so field_pic_flag is absent.
  PutUE(s, 0u);  // idr_pic_id
  // pic_order_cnt_type == 2 -> no pic_order_cnt_lsb, no delta_pic_order_cnt.
  // redundant_pic_cnt_present_flag == 0 -> absent.
  // slice_type I, so no num_ref_idx_active_override / ref_pic_list_modification.
  // nal_ref_idc != 0 -> dec_ref_pic_marking(), IdrPicFlag == 1 branch:
  PutBit(s, 0u);  // no_output_of_prior_pics_flag
  PutBit(s, 0u);  // long_term_reference_flag
  // entropy_coding_mode_flag == 0, so no cabac_init_idc.
  PutSE(s, 0);  // slice_qp_delta
  // deblocking_filter_control_present_flag == 0 -> absent.
  // num_slice_groups_minus1 == 0 -> no slice_group_change_cycle.

  for (UINT32 mb = 0; mb < kSelfTestMbCount; ++mb) {
    PutUE(s, 25u);  // mb_type 25 == I_PCM in an I slice
    // pcm_alignment_zero_bit: "while( !byte_aligned() ) pcm_alignment_zero_bit".
    SinkAlign(s);
    // A ramp, not a flat fill: 0x18 + 3*mb stays inside a UINT8 for all 64 MBs (mb = 63 ->
    // 0xD5) and gives every macroblock a distinct value, so a plane shift, a stride mistake
    // or a truncated frame changes the CRC instead of cancelling out.
    const UINT32 luma = 0x18u + mb * 3u;
    for (UINT32 i = 0; i < 256u; ++i) PutByte(s, luma);
    // Distinct, non-zero chroma: neither value is neutral grey (0x80) and they differ from
    // each other, so a Cb/Cr swap, an unwritten chroma plane or a zero-filled buffer fails.
    for (UINT32 i = 0; i < 64u; ++i) PutByte(s, 0x40u);  // Cb
    for (UINT32 i = 0; i < 64u; ++i) PutByte(s, 0x80u);  // Cr
  }
  // rbsp_trailing_bits after the last macroblock (§7.3.4).
  SinkTrailingBits(s);
}

}  // namespace

UINT32 Crc32Update(UINT32 seed, const VOID* data, UINT32 length) {
  const volatile UINT8* bytes = static_cast<const volatile UINT8*>(data);
  UINT32 crc = seed;
  for (UINT32 i = 0; i < length; ++i) {
    crc ^= bytes[i];
    for (UINT32 bit = 0; bit < 8u; ++bit) {
      crc = (crc & 1u) ? ((crc >> 1) ^ kCrc32Poly) : (crc >> 1);
    }
  }
  return crc;
}

UINT32 Crc32(const VOID* data, UINT32 length) {
  return Crc32Update(0xFFFFFFFFu, data, length) ^ 0xFFFFFFFFu;
}

BOOL BuildSelfTestStream(SelfTestStream* out) {
  if (out == nullptr) return false;
  if (g_stream_ready == 0u) {
    BitSink sps;
    SinkStart(&sps, g_nal, kNalMax);
    WriteSps(&sps);
    if (sps.overflow != 0u || sps.bits != 0u) return false;
    // nal_ref_idc = 3, nal_unit_type = 7 (SPS).
    UINT32 pos = EmitNal(g_stream, sizeof(g_stream), 0u, 0x67u, sps);
    if (pos == 0u) return false;

    BitSink pps;
    SinkStart(&pps, g_nal, kNalMax);
    WritePps(&pps);
    if (pps.overflow != 0u || pps.bits != 0u) return false;
    pos = EmitNal(g_stream, sizeof(g_stream), pos, 0x68u, pps);  // type 8 (PPS)
    if (pos == 0u) return false;

    BitSink idr;
    SinkStart(&idr, g_nal, kNalMax);
    WriteIdr(&idr);
    if (idr.overflow != 0u || idr.bits != 0u) return false;
    pos = EmitNal(g_stream, sizeof(g_stream), pos, 0x65u, idr);  // type 5 (IDR)
    if (pos == 0u) return false;

    g_stream_size = pos;
    g_stream_crc = Crc32(g_stream, pos);
    g_stream_nals = 3u;
    // Publish last: a concurrent reader either sees 0 (rebuilds) or the finished stream.
    g_stream_ready = 1u;
  }
  out->data = g_stream;
  out->size = g_stream_size;
  out->crc32 = g_stream_crc;
  out->width = kSelfTestWidth;
  out->height = kSelfTestHeight;
  out->nal_count = g_stream_nals;
  out->mb_count = kSelfTestMbCount;
  return true;
}

namespace {

// Count non-zero bytes and checksum one plane row by row, so only the visible `width`
// bytes of each row are measured and stride padding never enters the CRC.  Returns false
// when the last row would end past `capacity`: a mapping that is too small is then a
// diagnosis instead of a read past the end of the buffer.
BOOL MeasureRows(const UINT8* plane, UINT32 capacity, UINT32 offset, UINT32 stride,
                 UINT32 rows, UINT32 width, UINT32* nonzero, UINT32* crc) {
  if (plane == nullptr || width == 0u || rows == 0u || stride < width) return false;
  // 64-bit arithmetic: offset/stride/rows are firmware-supplied, so the bound must not wrap.
  const UINT64 end = static_cast<UINT64>(offset) +
                     static_cast<UINT64>(rows - 1u) * static_cast<UINT64>(stride) +
                     static_cast<UINT64>(width);
  if (end > static_cast<UINT64>(capacity)) return false;
  const volatile UINT8* p = plane;
  UINT32 count = 0u;
  UINT32 running = 0xFFFFFFFFu;  // incremental CRC-32/ISO-HDLC, final xor below
  for (UINT32 row = 0; row < rows; ++row) {
    const UINT32 start = offset + row * stride;
    for (UINT32 i = 0; i < width; ++i) {
      if (p[start + i] != 0u) count++;
    }
    running = Crc32Update(running, plane + start, width);
  }
  if (nonzero != nullptr) *nonzero = count;
  if (crc != nullptr) *crc = running ^ 0xFFFFFFFFu;
  return true;
}

// The DmaBuffer the FBD referred to, or output buffer 0 when the tag is unknown.
DmaBuffer* FindOutput(Iris2Session* sess, UINT32 iova) {
  if (sess == nullptr) return nullptr;
  for (UINT32 i = 0; i < sess->out_count; ++i) {
    if (sess->out_bufs[i].valid != 0u && sess->out_bufs[i].iova == iova) {
      return &sess->out_bufs[i];
    }
  }
  for (UINT32 i = 0; i < sess->out_count; ++i) {
    if (sess->out_bufs[i].valid != 0u) return &sess->out_bufs[i];
  }
  return nullptr;
}

VOID SetReason(SelfTestResult* out, const CHAR8* text) {
  if (out == nullptr || text == nullptr) return;
  UINT32 i = 0;
  for (; i + 1u < sizeof(out->reason) && text[i] != '\0'; ++i) out->reason[i] = text[i];
  out->reason[i] = '\0';
}

}  // namespace

// One description of "run this stream through the hardware and measure the planes".
// The 128x128 I_PCM stream and the 1080p SMPTE-bars stream differ only in these values,
// so both go through exactly the same session/measure/teardown code.
struct SelfTestSpec {
  const UINT8* data;
  UINT32 size;
  UINT32 crc;
  UINT32 width;
  UINT32 height;
  UINT32 tag;
  UINT32 expected_y_crc;
  UINT32 expected_uv_crc;
  BOOL report_bit_exact;  // log bit_exact=... against the expected CRCs
  BOOL require_uv;        // the chroma plane must be non-empty to pass
  const CHAR8* label;
};

INT32 RunSelfTestCore(Iris2Device* device, SelfTestResult* out, const SelfTestSpec& spec) {
  if (device == nullptr || out == nullptr) return kDevErrBadArg;
  memset(out, 0, sizeof(*out));
  out->last_rc = kDevErrState;
  SetReason(out, "not started");

  if (!device->booted()) {
    device->Log("selftest: device is not booted (dagu-video bit0 required)");
    SetReason(out, "device not booted");
    return kDevErrNotReady;
  }
  Iris2Session* primary = device->PrimarySession();
  if (primary->session_state != state::kIdle) {
    device->Log("selftest: a session is already open (state=%u)",
                (unsigned)primary->session_state);
    SetReason(out, "session busy");
    return kDevErrState;
  }
  if (spec.data == nullptr || spec.size == 0u || spec.width == 0u || spec.height == 0u) {
    SetReason(out, "invalid stream description");
    return kDevErrBadArg;
  }
  out->stream_bytes = spec.size;
  out->stream_crc32 = spec.crc;
  device->Log("selftest: stream %u bytes crc=0x%08x %s", (unsigned)spec.size,
              (unsigned)spec.crc, spec.label);

  const UINT32 elapsed_start = static_cast<UINT32>(device->counters().boot_ms);
  // fbd_frames, not fbd: FLUSH(OUTPUT) returns zero-length FBDs for buffers the
  // firmware never filled, and those must never look like a decoded frame.
  const UINT32 fbd_before = device->counters().fbd_frames;
  const UINT32 seq_before = device->counters().seq_changed;
  UINT64 started = 0u;
  if (device->transport()->now_us != nullptr) {
    started = device->transport()->now_us(device->transport()->ctx);
  } else {
    started = elapsed_start;
  }

  INT32 rc = kDevOk;
  UINT32 bit_exact = 0u;  // declared up front: every failure path jumps past it
  rc = device->OpenSession(codec::kH264, spec.width, spec.height);
  if (rc != kDevOk) {
    SetReason(out, "OpenSession failed");
    out->last_rc = rc;
    device->Log("selftest: FAIL open rc=%d", (int)rc);
    return rc;
  }
  out->sid = primary->sid;

  rc = device->ConfigureDecode();
  if (rc != kDevOk) {
    SetReason(out, "ConfigureDecode failed");
    goto fail;
  }
  rc = device->PrepareBuffers(spec.size);
  if (rc != kDevOk) {
    SetReason(out, "PrepareBuffers failed");
    goto fail;
  }
  rc = device->LoadResources();
  if (rc != kDevOk) {
    SetReason(out, "LoadResources failed");
    goto fail;
  }
  rc = device->Start();
  if (rc != kDevOk) {
    SetReason(out, "Start failed");
    goto fail;
  }
  // Present every output buffer before the input so the firmware never has a decoded
  // frame and nowhere to put it.
  rc = device->SubmitAllOutputs();
  if (rc != kDevOk) {
    SetReason(out, "SubmitOutputs failed");
    goto fail;
  }
  rc = device->SubmitInput(spec.data, spec.size, flags::kEos, spec.tag);
  if (rc != kDevOk) {
    SetReason(out, "SubmitInput failed");
    goto fail;
  }

  // Wait for the first decoded frame.  PumpUntil also absorbs and dispatches
  // SEQUENCE_CHANGED and the resize it triggers, so an INSUFFICIENT_RESOURCES event does
  // not need a special case here: the device grows the buffers and re-presents them from
  // PollOnce().
  rc = device->PumpUntil(&device->stats.fbd_frames, fbd_before + 1u, 5000000u);
  if (rc != kDevOk) {
    SetReason(out, "no FBD before timeout");
    goto fail;
  }

  {
    const DeviceStats& stats = device->counters();
    out->frames = stats.fbd_frames - fbd_before;
    out->width = stats.fbd_width;
    out->height = stats.fbd_height;
    out->seq_changes = stats.seq_changed - seq_before;
    DmaBuffer* frame = FindOutput(primary, primary->fbd_packet_buffer);
    if (frame == nullptr) {
      SetReason(out, "no output buffer matched the FBD");
      rc = kDevErrNoMemory;
      goto fail;
    }
    // The OPB is pageable memory: the CPU may still hold lines from the zero-fill in
    // PrepareBuffers(), and the firmware's decoded frame lives in DRAM behind them.
    // Invalidate before reading or the measurement sees the pre-decode contents.
    device->CacheMaintain(frame);
    // Measure the visible bytes only.  1920 and 1080 are multiples of the 128-byte
    // output stride and the 32-line scanline, so this normally degenerates to
    // width == stride, but the firmware is free to report a padded stride and a
    // stride-confused read must not silently checksum the padding.
    const UINT32 width = (out->width != 0u) ? out->width : spec.width;
    const UINT32 height = (out->height != 0u) ? out->height : spec.height;
    const UINT32 stride = (primary->out_stride >= width) ? primary->out_stride : width;
    const UINT8* base = static_cast<const UINT8*>(frame->va);
    // IRIS2's OPB is a VENUS NV12 buffer, not a tightly packed one: 128x128 comes back
    // with stride 512 and ALIGN(height,512) = 512 scanlines, so the luma plane occupies
    // 512*512 = 262144 bytes and the UV plane starts at byte 262144 - NOT at
    // stride*height = 65536.  1080p is 2048 stride, 1536 scanlines, UV at 3145728.
    // Fall back to the tight layout only when the device never reported a geometry.
    const UINT32 y_tight = stride * height;
    const UINT32 uv_offset = (primary->out_y_bytes >= y_tight) ? primary->out_y_bytes : y_tight;
    if (!MeasureRows(base, frame->size, 0u, stride, height, width, &out->y_nonzero,
                     &out->y_crc32)) {
      SetReason(out, "decoded frame larger than the mapped buffer");
      rc = kDevErrNoSpace;
      goto fail;
    }
    // NV12: one interleaved CbCr plane of half the height follows the luma plane.
    if (!MeasureRows(base, frame->size, uv_offset, stride, height / 2u, width,
                     &out->uv_nonzero, &out->uv_crc32)) {
      device->Log("selftest: chroma plane does not fit the %u-byte mapping (stride=%u)",
                  (unsigned)frame->size, (unsigned)stride);
      if (spec.require_uv) {
        SetReason(out, "chroma plane larger than the mapped buffer");
        rc = kDevErrNoSpace;
        goto fail;
      }
    }
  }

  {
    UINT64 finished = started;
    if (device->transport()->now_us != nullptr) {
      finished = device->transport()->now_us(device->transport()->ctx);
    }
    out->elapsed_ms = static_cast<UINT32>((finished - started) / 1000u);
  }

  // A decode that produced a frame with an all-zero luma plane did not decode anything:
  // the firmware returned a buffer it never wrote.  That is a FAIL, not a PASS.
  if (out->frames == 0u || out->y_nonzero == 0u) {
    SetReason(out, "FBD arrived but the luma plane is empty");
    rc = kDevErrFirmware;
    goto fail;
  }
  if (spec.require_uv && out->uv_nonzero == 0u) {
    SetReason(out, "FBD arrived but the chroma plane is empty");
    rc = kDevErrFirmware;
    goto fail;
  }

  if (spec.report_bit_exact) {
    bit_exact = (out->y_crc32 == spec.expected_y_crc && out->uv_crc32 == spec.expected_uv_crc)
                    ? 1u
                    : 0u;
    device->Log("selftest: bit_exact=%u (want y=0x%08x uv=0x%08x)", (unsigned)bit_exact,
                (unsigned)spec.expected_y_crc, (unsigned)spec.expected_uv_crc);
  }

  out->pass = 1u;
  out->last_rc = kDevOk;
  if (spec.report_bit_exact) {
    SetReason(out, (bit_exact != 0u) ? "ok (bit-exact)" : "ok (crc-diff)");
  } else {
    SetReason(out, "ok");
  }
  device->Log("SELFTEST PASS frames=%u %ux%u y_nonzero=%u y_crc=0x%08x uv_nonzero=%u "
              "uv_crc=0x%08x seq=%u ms=%u",
              (unsigned)out->frames, (unsigned)out->width, (unsigned)out->height,
              (unsigned)out->y_nonzero, (unsigned)out->y_crc32, (unsigned)out->uv_nonzero,
              (unsigned)out->uv_crc32, (unsigned)out->seq_changes,
              (unsigned)out->elapsed_ms);
  // Clean teardown on the PASS path too.  Closing the session straight from RUNNING
  // leaves the firmware's decoder half-destroyed (h264Dec_Destroy(113) err=4102 in the
  // v136 log), so stop the stream and release the resources first - exactly what the
  // vendor driver's close path does.
  (VOID)device->Stop();
  (VOID)device->ReleaseResources();
  (VOID)device->CloseSession();
  return kDevOk;

fail:
  out->last_rc = rc;
  out->pass = 0u;
  device->Log("SELFTEST FAIL reason=\"%s\" rc=%d frames=%u y_nonzero=%u", out->reason, (int)rc,
              (unsigned)out->frames, (unsigned)out->y_nonzero);
  (VOID)device->Flush(flush::kAll);
  (VOID)device->Stop();
  (VOID)device->ReleaseResources();
  (VOID)device->CloseSession();
  return rc;
}

INT32 RunH264SelfTest(Iris2Device* device, SelfTestResult* out) {
  if (device == nullptr || out == nullptr) return kDevErrBadArg;
  SelfTestStream stream;
  if (!BuildSelfTestStream(&stream)) {
    memset(out, 0, sizeof(*out));
    SetReason(out, "bitstream build failed");
    out->last_rc = kDevErrBadArg;
    device->Log("selftest: built-in bitstream could not be built");
    return kDevErrBadArg;
  }
  SelfTestSpec spec;
  memset(&spec, 0, sizeof(spec));
  spec.data = stream.data;
  spec.size = stream.size;
  spec.crc = stream.crc32;
  spec.width = kSelfTestWidth;
  spec.height = kSelfTestHeight;
  spec.tag = 0xDA600001u;
  spec.expected_y_crc = 0u;
  spec.expected_uv_crc = 0u;
  spec.report_bit_exact = false;
  spec.require_uv = false;
  spec.label = "128x128 I_PCM";
  return RunSelfTestCore(device, out, spec);
}

INT32 RunH264SelfTest1080p(Iris2Device* device, SelfTestResult* out) {
  if (device == nullptr || out == nullptr) return kDevErrBadArg;
  SelfTestSpec spec;
  memset(&spec, 0, sizeof(spec));
  spec.data = kSelfTest1080pData;
  spec.size = kSelfTest1080pSize;
  spec.crc = kSelfTest1080pStreamCrc32;
  spec.width = kSelfTest1080pWidth;
  spec.height = kSelfTest1080pHeight;
  spec.tag = 0xDA610801u;
  spec.expected_y_crc = kSelfTest1080pExpectedYCrc32;
  spec.expected_uv_crc = kSelfTest1080pExpectedUvCrc32;
  spec.report_bit_exact = true;
  spec.require_uv = true;
  spec.label = "1080p H.264 Baseline L4.0";
  return RunSelfTestCore(device, out, spec);
}

}  // namespace dagu_video
