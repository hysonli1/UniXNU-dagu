// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2HfiPacket.cpp - HFI 4xx/OX encoder + parser for the kona IRIS2 core.
 *
 * Design rules that the whole file follows:
 *
 *  - No typed pointer casts over the wire.  Every field is stored and loaded with
 *    memcpy on a byte base, so the caller's packet buffer may be arbitrarily
 *    aligned (the shared queue only guarantees 4-byte packet starts, and an
 *    unaligned UINT32* load is undefined behaviour even when the CPU tolerates
 *    it).  The kernel gets away with cast-and-deref because its queues are
 *    page-aligned; this code does not depend on that.
 *
 *  - Every write is preceded by a capacity check for the *whole* packet, so a
 *    failed encoder leaves the buffer untouched.
 *
 *  - Every read is bounds-checked against the length the caller passed in, which
 *    is itself checked against the packet's own `size` word.
 *
 * Freestanding: types.h (<stdint.h>/<stddef.h>) + <string.h> for memcpy.  No STL.
 */
#include "Iris2HfiPacket.h"

#include <string.h>

#include "Iris2HfiTypes.h"
#include "types.h"

namespace iris2 {

namespace {

// ---------------------------------------------------------------------------
// Bounded writer / reader over a byte buffer.
// ---------------------------------------------------------------------------

struct Writer {
  UINT8* base;
  UINT32 capacity;
  UINT32 used;

  BOOL PutU32(UINT32 value) {
    if (base == nullptr || used + 4u > capacity) return false;
    memcpy(base + used, &value, sizeof(value));
    used += 4u;
    return true;
  }

  BOOL PutBytes(const VOID* source, UINT32 length) {
    if (base == nullptr || used + length > capacity) return false;
    if (length != 0u && source == nullptr) return false;
    if (length != 0u) memcpy(base + used, source, length);
    used += length;
    return true;
  }
};

struct Reader {
  const UINT8* base;
  UINT32 length;

  BOOL Has(UINT32 offset, UINT32 bytes) const {
    if (base == nullptr) return false;
    // Written as subtraction so a huge offset cannot wrap the comparison.
    return offset <= length && bytes <= length - offset;
  }

  BOOL U32(UINT32 offset, UINT32* value) const {
    if (value == nullptr || !Has(offset, 4u)) return false;
    memcpy(value, base + offset, sizeof(*value));
    return true;
  }
};

// Shared prologue: validate the two-word header and the claimed size.
INT32 ReadHeader(const Reader& reader, UINT32* size, UINT32* packet_type) {
  UINT32 raw_size = 0u;
  if (!reader.U32(0, &raw_size) || !reader.U32(4, packet_type)) return kHfiErrTruncated;
  const UINT32 aligned_size = raw_size & ~3u;
  if (aligned_size < kMinPacketSize) return kHfiErrBadPacket;
  if (aligned_size > reader.length) return kHfiErrTruncated;
  *size = aligned_size;
  return kHfiOk;
}

// Require that the packet claims at least |minimum| bytes.
INT32 RequireSize(UINT32 size, UINT32 minimum) {
  return size < minimum ? kHfiErrTruncated : kHfiOk;
}

// ---------------------------------------------------------------------------
// Encoder plumbing
// ---------------------------------------------------------------------------

// Common shape of a session command that carries nothing but the session id:
// HFI_CMD_SESSION_{LOAD_RESOURCES,START,STOP,RELEASE_RESOURCES} and friends.
INT32 EncodeSessionCmdImpl(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 packet_type) {
  if (out == nullptr) return kHfiErrInvalid;
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSessionCmd));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(packet_type) || !w.PutU32(sid)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

// Every property packet has this prologue: size / packet type / sid / one property.
INT32 EncodeSessionProperty(UINT8* out, UINT32 capacity, UINT32 sid,
                            UINT32 prop_id, const VOID* payload,
                            UINT32 payload_len) {
  if (out == nullptr) return kHfiErrInvalid;
  if (payload_len != 0u && payload == nullptr) return kHfiErrInvalid;
  if ((payload_len & 3u) != 0u) return kHfiErrBadValue;  // FW walks u32 words
  // 20 bytes of header+property id (sizeof HfiCmdSessionSetProperty) + payload.
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSessionSetProperty)) + payload_len;
  if (need > kVarHugePacketSize) return kHfiErrBadValue;
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionSetProperty) || !w.PutU32(sid) ||
      !w.PutU32(1u) || !w.PutU32(prop_id)) {
    return kHfiErrNoSpace;
  }
  if (!w.PutBytes(payload, payload_len)) return kHfiErrNoSpace;
  return static_cast<INT32>(w.used);
}

// ---------------------------------------------------------------------------
// Property payloads are written field by field through Writer, so each typed
// helper below builds the struct in a local and hands it over as bytes.
// ---------------------------------------------------------------------------

template <typename T>
INT32 SetPropertyStruct(UINT8* out, UINT32 capacity, UINT32 sid, UINT32 prop_id,
                        const T& value) {
  return EncodeSessionProperty(out, capacity, sid, prop_id, &value,
                               static_cast<UINT32>(sizeof(T)));
}

// Same for a bare u32 property payload (entropy mode, output order, ...).
INT32 SetPropertyU32(UINT8* out, UINT32 capacity, UINT32 sid, UINT32 prop_id,
                     UINT32 value) {
  return EncodeSessionProperty(out, capacity, sid, prop_id, &value, sizeof(value));
}

}  // namespace

// ===========================================================================
// System commands
// ===========================================================================

INT32 EncodeSysInit(UINT8* out, UINT32 capacity) {
  if (out == nullptr) return kHfiErrInvalid;
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSysInit));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  // hfi_common.c:2067 passes HFI_VIDEO_ARCH_OX here; nothing else is valid on kona.
  if (!w.PutU32(need) || !w.PutU32(cmd::kSysInit) || !w.PutU32(kHfiArchOx)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

INT32 EncodeSysImageVersion(UINT8* out, UINT32 capacity) {
  if (out == nullptr) return kHfiErrInvalid;
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSysGetProperty));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSysGetProperty) || !w.PutU32(1u) ||
      !w.PutU32(prop::kSysImageVersion)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

INT32 EncodeSysPcPrep(UINT8* out, UINT32 capacity) {
  if (out == nullptr) return kHfiErrInvalid;
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSysPcPrep));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSysPcPrep)) return kHfiErrNoSpace;
  return static_cast<INT32>(w.used);
}

INT32 EncodeSysDebugConfig(UINT8* out, UINT32 capacity, UINT32 msg_mask,
                           UINT32 mode) {
  if (out == nullptr) return kHfiErrInvalid;
  if ((mode & ~(dbgmode::kQueue | dbgmode::kQdss)) != 0u) {
    return kHfiErrUnsupported;
  }
  // hfi_packetization.c:107-108 & venus/hfi_cmds.c:51:
  //   pkt->size = sizeof(hfi_cmd_sys_set_property_packet) (16)
  //             + sizeof(hfi_debug_config) (8)
  //             + sizeof(u32) (4) = 28 bytes (trailing u32 zero-padded).
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSysSetProperty)) +
                      static_cast<UINT32>(sizeof(HfiDebugConfig)) + 4u;
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSysSetProperty) || !w.PutU32(1u) ||
      !w.PutU32(prop::kSysDebugConfig) || !w.PutU32(msg_mask) || !w.PutU32(mode) ||
      !w.PutU32(0u)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

// ===========================================================================
// Session lifecycle
// ===========================================================================

INT32 EncodeSessionInit(UINT8* out, UINT32 capacity, UINT32 sid, UINT32 domain,
                        UINT32 codec) {
  if (out == nullptr) return kHfiErrInvalid;
  // hfi_packetization.c:237-249 fails the packet when the codec maps to 0.
  if (codec == 0u) return kHfiErrBadValue;
  if (domain != domain::kEncoder && domain != domain::kDecoder && domain != domain::kVpe &&
      domain != domain::kCvp) {
    return kHfiErrUnsupported;
  }
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSysSessionInit));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSysSessionInit) || !w.PutU32(sid) ||
      !w.PutU32(domain) || !w.PutU32(codec)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

INT32 EncodeSessionInitDecode(UINT8* out, UINT32 capacity, UINT32 sid,
                              UINT32 codec) {
  return EncodeSessionInit(out, capacity, sid, domain::kDecoder, codec);
}

INT32 EncodeSessionInitEncode(UINT8* out, UINT32 capacity, UINT32 sid,
                              UINT32 codec) {
  // An encoder has no VP8/VP9/MPEG2 path in this slice; the OUTPUT port fourcc only
  // ever resolves to H.264 or HEVC (msm_vidc_common.c:3242-3244), and kona's encoder
  // capability mask is exactly 0x2 | 0x2000 (bit 1 and bit 13).
  if (codec != codec::kH264 && codec != codec::kHevc) return kHfiErrUnsupported;
  return EncodeSessionInit(out, capacity, sid, domain::kEncoder, codec);
}

INT32 EncodeSessionCmd(UINT8* out, UINT32 capacity, UINT32 sid,
                       UINT32 packet_type) {
  switch (packet_type) {
    case cmd::kSessionLoadResources:
    case cmd::kSessionStart:
    case cmd::kSessionStop:
    case cmd::kSessionSuspend:
    case cmd::kSessionResume:
    case cmd::kSessionReleaseResources:
    case cmd::kSessionContinue:
    case cmd::kSessionParseSequenceHeader:
    case cmd::kSysSessionAbort:
    case cmd::kSysSessionEnd:
      return EncodeSessionCmdImpl(out, capacity, sid, packet_type);
    default:
      return kHfiErrUnsupported;
  }
}

INT32 EncodeSessionLoadResources(UINT8* out, UINT32 capacity, UINT32 sid) {
  return EncodeSessionCmdImpl(out, capacity, sid, cmd::kSessionLoadResources);
}

INT32 EncodeSessionStart(UINT8* out, UINT32 capacity, UINT32 sid) {
  return EncodeSessionCmdImpl(out, capacity, sid, cmd::kSessionStart);
}

INT32 EncodeSessionStop(UINT8* out, UINT32 capacity, UINT32 sid) {
  return EncodeSessionCmdImpl(out, capacity, sid, cmd::kSessionStop);
}

INT32 EncodeSessionReleaseResources(UINT8* out, UINT32 capacity, UINT32 sid) {
  return EncodeSessionCmdImpl(out, capacity, sid, cmd::kSessionReleaseResources);
}

INT32 EncodeSessionContinue(UINT8* out, UINT32 capacity, UINT32 sid) {
  return EncodeSessionCmdImpl(out, capacity, sid, cmd::kSessionContinue);
}

INT32 EncodeSessionEnd(UINT8* out, UINT32 capacity, UINT32 sid) {
  return EncodeSessionCmdImpl(out, capacity, sid, cmd::kSysSessionEnd);
}

INT32 EncodeSessionFlush(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 flush_type) {
  if (out == nullptr) return kHfiErrInvalid;
  // hfi_packetization.c:create_pkt_cmd_session_flush rejects anything else.
  if (flush_type != flush::kInput && flush_type != flush::kOutput &&
      flush_type != flush::kAll) {
    return kHfiErrUnsupported;
  }
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSessionFlush));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionFlush) || !w.PutU32(sid) ||
      !w.PutU32(flush_type)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

// ===========================================================================
// Properties
// ===========================================================================

INT32 EncodeSessionSetProperty(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 prop_id, const VOID* payload,
                               UINT32 payload_len) {
  return EncodeSessionProperty(out, capacity, sid, prop_id, payload, payload_len);
}

INT32 EncodeSetFrameSize(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 buffer_type, UINT32 width, UINT32 height) {
  HfiFrameSize payload;
  payload.buffer_type = buffer_type;
  payload.width = width;
  payload.height = height;
  return SetPropertyStruct(out, capacity, sid, prop::kParamFrameSize, payload);
}

INT32 EncodeSetUncompressedFormat(UINT8* out, UINT32 capacity, UINT32 sid,
                                  UINT32 buffer_type, UINT32 format) {
  HfiUncompressedFormatSelect payload;
  payload.buffer_type = buffer_type;
  payload.format = format;
  return SetPropertyStruct(out, capacity, sid, prop::kParamUncompressedFormatSelect,
                           payload);
}

INT32 EncodeSetPlaneActualConstraints(UINT8* out, UINT32 capacity, UINT32 sid,
                                      UINT32 buffer_type,
                                      UINT32 y_stride_mult, UINT32 y_height_mult,
                                      UINT32 uv_stride_mult, UINT32 uv_height_mult,
                                      UINT32 y_max_stride, UINT32 y_buf_align,
                                      UINT32 uv_max_stride, UINT32 uv_buf_align) {
  if (buffer_type != buffer::kOutput && buffer_type != buffer::kOutput2) {
    return kHfiErrUnsupported;
  }
  if (y_stride_mult == 0u || y_height_mult == 0u || uv_stride_mult == 0u ||
      uv_height_mult == 0u) {
    return kHfiErrBadValue;
  }
  HfiUncompressedPlaneActualConstraints2 payload;
  payload.buffer_type = buffer_type;
  payload.num_planes = 2u;
  payload.plane[0].stride_multiples = y_stride_mult;
  payload.plane[0].max_stride = y_max_stride;
  payload.plane[0].min_plane_buffer_height_multiple = y_height_mult;
  payload.plane[0].buffer_alignment = y_buf_align;
  payload.plane[1].stride_multiples = uv_stride_mult;
  payload.plane[1].max_stride = uv_max_stride;
  payload.plane[1].min_plane_buffer_height_multiple = uv_height_mult;
  payload.plane[1].buffer_alignment = uv_buf_align;
  return SetPropertyStruct(out, capacity, sid,
                           prop::kParamUncompressedPlaneActualConstraintsInfo,
                           payload);
}

INT32 EncodeSetBufferCountActual(UINT8* out, UINT32 capacity, UINT32 sid,
                                 UINT32 buffer_type, UINT32 count_actual,
                                 UINT32 count_min_host) {
  HfiBufferCountActual payload;
  payload.buffer_type = buffer_type;
  payload.buffer_count_actual = count_actual;
  payload.buffer_count_min_host = count_min_host;
  return SetPropertyStruct(out, capacity, sid, prop::kParamBufferCountActual, payload);
}

INT32 EncodeSetInputPlaneActualConstraints(UINT8* out, UINT32 capacity, UINT32 sid,
                                           UINT32 y_stride_mult,
                                           UINT32 y_height_mult,
                                           UINT32 uv_stride_mult,
                                           UINT32 uv_height_mult,
                                           UINT32 y_max_stride, UINT32 y_buf_align,
                                           UINT32 uv_max_stride, UINT32 uv_buf_align) {
  // Same property id and same 40-byte payload as the decoder helper above; only
  // buffer_type differs (HAL_BUFFER_INPUT for the encoder - msm_venc.c:2089-2103).
  if (y_stride_mult == 0u || y_height_mult == 0u || uv_stride_mult == 0u ||
      uv_height_mult == 0u) {
    return kHfiErrBadValue;
  }
  HfiUncompressedPlaneActualConstraints2 payload;
  payload.buffer_type = buffer::kInput;
  payload.num_planes = 2u;
  payload.plane[0].stride_multiples = y_stride_mult;
  payload.plane[0].max_stride = y_max_stride;
  payload.plane[0].min_plane_buffer_height_multiple = y_height_mult;
  payload.plane[0].buffer_alignment = y_buf_align;
  payload.plane[1].stride_multiples = uv_stride_mult;
  payload.plane[1].max_stride = uv_max_stride;
  payload.plane[1].min_plane_buffer_height_multiple = uv_height_mult;
  payload.plane[1].buffer_alignment = uv_buf_align;
  return SetPropertyStruct(out, capacity, sid,
                           prop::kParamUncompressedPlaneActualConstraintsInfo,
                           payload);
}

INT32 EncodeSetBufferSizeMinimum(UINT8* out, UINT32 capacity, UINT32 sid,
                                 UINT32 buffer_type, UINT32 buffer_size) {
  HfiBufferSizeMinimum payload;
  payload.buffer_type = buffer_type;
  payload.buffer_size = buffer_size;
  return SetPropertyStruct(out, capacity, sid, prop::kParamBufferSizeMinimum, payload);
}

INT32 EncodeSetMultiStream(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 buffer_type, BOOL enable) {
  // msm_vdec.c:1211-1275 only sets MULTI_STREAM on OUTPUT / OUTPUT2 using the
  // 8-byte HfiMultiStream payload (NOT 3xx's 20-byte hfi_multi_stream_3x).
  if (buffer_type != buffer::kOutput && buffer_type != buffer::kOutput2) {
    return kHfiErrUnsupported;
  }
  HfiMultiStream payload;
  payload.buffer_type = buffer_type;
  payload.enable = enable ? 1u : 0u;
  return SetPropertyStruct(out, capacity, sid, prop::kParamVdecMultiStream, payload);
}

INT32 EncodeSetBufferAllocMode(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 buffer_type, UINT32 buffer_mode) {
  if (buffer_type != buffer::kInput && buffer_type != buffer::kOutput &&
      buffer_type != buffer::kOutput2) {
    return kHfiErrUnsupported;
  }
  if (buffer_mode != buffermode::kStatic && buffer_mode != buffermode::kRing &&
      buffer_mode != buffermode::kDynamic) {
    return kHfiErrUnsupported;
  }
  HfiBufferAllocMode payload;
  payload.buffer_type = buffer_type;
  payload.buffer_mode = buffer_mode;
  return SetPropertyStruct(out, capacity, sid, prop::kParamBufferAllocMode, payload);
}

INT32 EncodeSetOutputOrder(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 order) {
  if (order != outputorder::kDisplay && order != outputorder::kDecode) {
    return kHfiErrUnsupported;
  }
  return SetPropertyU32(out, capacity, sid, prop::kParamVdecOutputOrder, order);
}

INT32 EncodeSetFrameRate(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 buffer_type, UINT32 frame_rate) {
  HfiFrameRate payload;
  payload.buffer_type = buffer_type;
  payload.frame_rate = frame_rate;
  return SetPropertyStruct(out, capacity, sid, prop::kConfigFrameRate, payload);
}

INT32 EncodeSetWorkMode(UINT8* out, UINT32 capacity, UINT32 sid,
                        UINT32 work_mode) {
  if (work_mode != workmode::k1 && work_mode != workmode::k2) {
    return kHfiErrUnsupported;
  }
  HfiVideoWorkMode payload;
  payload.video_work_mode = work_mode;
  return SetPropertyStruct(out, capacity, sid, prop::kParamWorkMode, payload);
}

INT32 EncodeSetWorkRoute(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 work_route) {
  if (work_route == 0u) return kHfiErrBadValue;
  HfiVideoWorkRoute payload;
  payload.video_work_route = work_route;
  return SetPropertyStruct(out, capacity, sid, prop::kParamWorkRoute, payload);
}

INT32 EncodeSetProfileLevel(UINT8* out, UINT32 capacity, UINT32 sid,
                            UINT32 profile, UINT32 level) {
  HfiProfileLevel payload;
  payload.profile = profile;
  payload.level = level;
  return SetPropertyStruct(out, capacity, sid, prop::kParamProfileLevelCurrent, payload);
}

INT32 EncodeSetEntropyMode(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 entropy_mode) {
  return SetPropertyU32(out, capacity, sid, prop::kConfigVdecEntropy, entropy_mode);
}

INT32 EncodeSetSyncBasedInterrupt(UINT8* out, UINT32 capacity, UINT32 sid,
                                  BOOL enable) {
  HfiEnable payload;
  payload.enable = enable ? 1u : 0u;
  return SetPropertyStruct(out, capacity, sid, prop::kParamSyncBasedInterrupt, payload);
}

INT32 EncodeSetPriority(UINT8* out, UINT32 capacity, UINT32 sid,
                        UINT32 priority) {
  return SetPropertyU32(out, capacity, sid, prop::kConfigPriority, priority);
}

INT32 EncodeGetBufferRequirements(UINT8* out, UINT32 capacity, UINT32 sid) {
  if (out == nullptr) return kHfiErrInvalid;
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSessionGetProperty));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionGetProperty) || !w.PutU32(sid) ||
      !w.PutU32(1u) || !w.PutU32(prop::kConfigBufferRequirements)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

INT32 EncodeGetSessionProperty(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 prop_id) {
  if (out == nullptr) return kHfiErrInvalid;
  if (prop_id == 0u) return kHfiErrBadValue;
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSessionGetProperty));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionGetProperty) || !w.PutU32(sid) ||
      !w.PutU32(1u) || !w.PutU32(prop_id)) {
    return kHfiErrNoSpace;
  }
  return static_cast<INT32>(w.used);
}

// ---------------------------------------------------------------------------
// Encoder (VENC) properties - msm_venc.c:4657-4800
// ---------------------------------------------------------------------------

INT32 EncodeSetRateControl(UINT8* out, UINT32 capacity, UINT32 sid, UINT32 rc) {
  // The firmware validates the value, so reject anything outside HFI_RATE_CONTROL_*.
  switch (rc) {
    case ratecontrol::kOff:
    case ratecontrol::kVbrVfr:
    case ratecontrol::kVbrCfr:
    case ratecontrol::kCbrVfr:
    case ratecontrol::kCbrCfr:
    case ratecontrol::kMbrCfr:
    case ratecontrol::kMbrVfr:
    case ratecontrol::kCq:
      break;
    default:
      return kHfiErrUnsupported;
  }
  // Bare u32 payload (no wrapper struct) - msm_venc.c:2587-2588 sends sizeof(u32).
  return SetPropertyU32(out, capacity, sid, prop::kParamVencRateControl, rc);
}

INT32 EncodeSetTargetBitrate(UINT8* out, UINT32 capacity, UINT32 sid,
                             UINT32 bit_rate, UINT32 layer_id) {
  if (bit_rate == 0u) return kHfiErrBadValue;
  HfiBitrate payload;
  payload.bit_rate = bit_rate;
  payload.layer_id = layer_id;
  return SetPropertyStruct(out, capacity, sid, prop::kConfigVencTargetBitrate, payload);
}

INT32 EncodeSetIdrPeriod(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 idr_period) {
  if (idr_period == 0u) return kHfiErrBadValue;
  HfiIdrPeriod payload;
  payload.idr_period = idr_period;
  return SetPropertyStruct(out, capacity, sid, prop::kConfigVencIdrPeriod, payload);
}

INT32 EncodeSetIntraPeriod(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 pframes, UINT32 bframes) {
  HfiIntraPeriod payload;
  payload.pframes = pframes;
  payload.bframes = bframes;
  return SetPropertyStruct(out, capacity, sid, prop::kConfigVencIntraPeriod, payload);
}

INT32 EncodeSetSyncFrameSeqHdr(UINT8* out, UINT32 capacity, UINT32 sid,
                               BOOL enable) {
  HfiEnable payload;
  payload.enable = enable ? 1u : 0u;
  return SetPropertyStruct(out, capacity, sid,
                           prop::kConfigVencSyncFrameSequenceHeader, payload);
}

INT32 EncodeRequestSyncFrame(UINT8* out, UINT32 capacity, UINT32 sid) {
  // NULL payload, length 0 (msm_venc.c:2519-2520): the packet is header + property id.
  return EncodeSessionProperty(out, capacity, sid, prop::kConfigVencRequestSyncFrame,
                               nullptr, 0u);
}

INT32 EncodeSetNalStreamFormat(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 format) {
  switch (format) {
    case nalformat::kStartCodes:
    case nalformat::kOneNalPerBuffer:
    case nalformat::kOneByteLength:
    case nalformat::kTwoByteLength:
    case nalformat::kFourByteLength:
      break;
    default:
      return kHfiErrUnsupported;
  }
  HfiNalStreamFormatSelect payload;
  payload.nal_stream_format_select = format;
  return SetPropertyStruct(out, capacity, sid, prop::kParamNalStreamFormatSelect,
                           payload);
}

// ===========================================================================
// Buffer commands
// ===========================================================================

INT32 EncodeSessionSetBuffers(UINT8* out, UINT32 capacity, UINT32 sid,
                              UINT32 buffer_type, UINT32 buffer_size,
                              UINT32 extradata_size, UINT32 num_buffers,
                              const UINT32* device_addrs,
                              const UINT32* extradata_addrs) {
  if (out == nullptr || device_addrs == nullptr) return kHfiErrInvalid;
  if (num_buffers == 0u || num_buffers > kMaxBufferCount) return kHfiErrBadValue;
  // get_hfi_buffer() returns 0 for an unknown HAL buffer type and the packetizer then
  // fails the whole command; a 0 buffer type is never valid on the wire.
  if (buffer_type == 0u) return kHfiErrBadValue;

  const BOOL pairs = (buffer_type == buffer::kOutput || buffer_type == buffer::kOutput2);
  // Kernel arithmetic, hfi_packetization.c:391-425:
  //   pairs   -> sizeof(pkt) - 4 + n * sizeof(HfiBufferInfo) = 32 + 8n
  //   singles -> sizeof(pkt) + (n - 1) * 4                   = 32 + 4n
  // Internal buffers (SCRATCH/SCRATCH_1/SCRATCH_2/PERSIST/PERSIST_1) take the
  // singles branch with extra_data_size = 0 and num_buffers = 1 (36 bytes total).
  const UINT32 tail = pairs ? num_buffers * 8u : num_buffers * 4u;
  const UINT32 need = 32u + tail;
  if (need > kVarHugePacketSize) return kHfiErrBadValue;
  if (capacity < need) return kHfiErrNoSpace;

  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionSetBuffers) || !w.PutU32(sid) ||
      !w.PutU32(buffer_type) || !w.PutU32(buffer_size) ||
      !w.PutU32(pairs ? extradata_size : 0u) || !w.PutU32(buffer_size) ||
      !w.PutU32(num_buffers)) {
    return kHfiErrNoSpace;
  }
  for (UINT32 i = 0; i < num_buffers; ++i) {
    if (!w.PutU32(device_addrs[i])) return kHfiErrNoSpace;
    if (pairs) {
      const UINT32 extra = (extradata_addrs != nullptr) ? extradata_addrs[i] : 0u;
      if (!w.PutU32(extra)) return kHfiErrNoSpace;
    }
  }
  return static_cast<INT32>(w.used);
}

INT32 EncodeSessionReleaseBuffers(UINT8* out, UINT32 capacity, UINT32 sid,
                                  UINT32 buffer_type, UINT32 buffer_size,
                                  UINT32 extra_data_size, UINT32 num_buffers,
                                  const UINT32* buffer_addrs,
                                  BOOL response_required,
                                  const UINT32* extradata_addrs) {
  if (out == nullptr || buffer_addrs == nullptr) return kHfiErrInvalid;
  if (num_buffers == 0u || num_buffers > kMaxBufferCount) return kHfiErrBadValue;
  if (buffer_type == 0u) return kHfiErrBadValue;

  const BOOL pairs = (buffer_type == buffer::kOutput || buffer_type == buffer::kOutput2);
  // hfi_packetization.c:437-460:
  //   pairs   -> sizeof(pkt) - 4 + n * sizeof(HfiBufferInfo) = 32 + 8n
  //   singles -> sizeof(pkt) + (n - 1) * 4                   = 32 + 4n
  const UINT32 tail = pairs ? num_buffers * 8u : num_buffers * 4u;
  const UINT32 need = 32u + tail;
  if (need > kVarHugePacketSize) return kHfiErrBadValue;
  if (capacity < need) return kHfiErrNoSpace;

  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionReleaseBuffers) || !w.PutU32(sid) ||
      !w.PutU32(buffer_type) || !w.PutU32(buffer_size) ||
      !w.PutU32(pairs ? extra_data_size : 0u) ||
      !w.PutU32(response_required ? 1u : 0u) || !w.PutU32(num_buffers)) {
    return kHfiErrNoSpace;
  }
  for (UINT32 i = 0; i < num_buffers; ++i) {
    if (!w.PutU32(buffer_addrs[i])) return kHfiErrNoSpace;
    if (pairs) {
      const UINT32 extra = (extradata_addrs != nullptr) ? extradata_addrs[i] : 0u;
      if (!w.PutU32(extra)) return kHfiErrNoSpace;
    }
  }
  return static_cast<INT32>(w.used);
}

INT32 EncodeSessionEmptyBuffer(UINT8* out, UINT32 capacity, UINT32 sid,
                               const FrameBufferParams& frame) {
  if (out == nullptr) return kHfiErrInvalid;
  // hfi_packetization.c:554-562 fails the packet when the buffer has no address.
  if (frame.packet_buffer == 0u) return kHfiErrBadValue;
  const UINT32 need =
      static_cast<UINT32>(sizeof(HfiCmdSessionEmptyBufferCompressed));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionEmptyBuffer) || !w.PutU32(sid) ||
      !w.PutU32(static_cast<UINT32>(frame.timestamp >> 32)) ||
      !w.PutU32(static_cast<UINT32>(frame.timestamp & 0xFFFFFFFFu)) ||
      !w.PutU32(frame.flags)) {
    return kHfiErrNoSpace;
  }
  if (!w.PutU32(0u) || !w.PutU32(0u)) return kHfiErrNoSpace;  // mark_target, mark_data
  if (!w.PutU32(frame.offset) || !w.PutU32(frame.alloc_len) || !w.PutU32(frame.filled_len) ||
      !w.PutU32(frame.input_tag) || !w.PutU32(frame.packet_buffer) ||
      !w.PutU32(frame.extra_data_buffer)) {
    return kHfiErrNoSpace;
  }
  // The kernel writes into a zeroed stack packet and never touches rgData[0]; this
  // encoder produces exactly the declared 60 bytes, so the tail word is emitted too.
  if (!w.PutU32(0u)) return kHfiErrNoSpace;
  return static_cast<INT32>(w.used);
}

INT32 EncodeSessionEmptyBufferUncompressedPlane0(UINT8* out, UINT32 capacity,
                                                 UINT32 sid,
                                                 const FrameBufferParams& frame) {
  if (out == nullptr) return kHfiErrInvalid;
  // hfi_packetization.c:565-596: the address field is mandatory, and `view_id` is
  // written as 0 (single view).  Field order below is the kernel's, not the compressed
  // packet's: view_id at 12, then alloc_len/filled_len/offset at 36/40/44.
  if (frame.packet_buffer == 0u) return kHfiErrBadValue;
  const UINT32 need = kEncEmptyBufferPlane0Size;
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionEmptyBuffer) || !w.PutU32(sid) ||
      !w.PutU32(0u)) {  // view_id = 0 (hfi_packetization.c:584)
    return kHfiErrNoSpace;
  }
  if (!w.PutU32(static_cast<UINT32>(frame.timestamp >> 32)) ||
      !w.PutU32(static_cast<UINT32>(frame.timestamp & 0xFFFFFFFFu)) ||
      !w.PutU32(frame.flags)) {
    return kHfiErrNoSpace;
  }
  if (!w.PutU32(0u) || !w.PutU32(0u)) return kHfiErrNoSpace;  // mark_target, mark_data
  if (!w.PutU32(frame.alloc_len) || !w.PutU32(frame.filled_len) ||
      !w.PutU32(frame.offset) || !w.PutU32(frame.input_tag) ||
      !w.PutU32(frame.packet_buffer) || !w.PutU32(frame.extra_data_buffer)) {
    return kHfiErrNoSpace;
  }
  // rgData[0] filler, same as the compressed encoder: it is part of the 64-byte size.
  if (!w.PutU32(0u)) return kHfiErrNoSpace;
  return static_cast<INT32>(w.used);
}

INT32 EncodeSessionFillBuffer(UINT8* out, UINT32 capacity, UINT32 sid,
                              const FillBufferParams& frame) {
  if (out == nullptr) return kHfiErrInvalid;
  if (frame.packet_buffer == 0u) return kHfiErrBadValue;
  // hfi_packetization.c:611-614 maps OUTPUT -> stream_id 0, OUTPUT2 -> stream_id 1.
  if (frame.stream_id != stream_id::kOutput && frame.stream_id != stream_id::kOutput2) {
    return kHfiErrUnsupported;
  }
  const UINT32 need = static_cast<UINT32>(sizeof(HfiCmdSessionFillBuffer));
  if (capacity < need) return kHfiErrNoSpace;
  Writer w{out, capacity, 0u};
  if (!w.PutU32(need) || !w.PutU32(cmd::kSessionFillBuffer) || !w.PutU32(sid) ||
      !w.PutU32(frame.stream_id) || !w.PutU32(frame.offset) || !w.PutU32(frame.alloc_len) ||
      !w.PutU32(frame.filled_len) || !w.PutU32(frame.output_tag) ||
      !w.PutU32(frame.packet_buffer) || !w.PutU32(frame.extra_data_buffer)) {
    return kHfiErrNoSpace;
  }
  // rgData[0] carries the extradata region size, exactly as the kernel does.
  if (!w.PutU32(frame.extra_data_size)) return kHfiErrNoSpace;
  return static_cast<INT32>(w.used);
}

// ===========================================================================
// Response parsing
// ===========================================================================

namespace {

VOID ResetResponse(HfiResponse* out) {
  out->kind = HfiResponseKind::kUnknown;
  out->packet_type = 0u;
  out->size = 0u;
  out->flush_type = 0u;
  out->sid = 0u;
  out->error = 0u;
  out->num_properties = 0u;
  out->properties = nullptr;
  out->properties_len = 0u;

  out->buffer.flags = 0u;
  out->buffer.input_tag = 0u;
  out->buffer.input_tag2 = 0u;
  out->buffer.output_tag = 0u;
  out->buffer.packet_buffer = 0u;
  out->buffer.extra_data_buffer = 0u;
  out->buffer.alloc_len = 0u;
  out->buffer.filled_len = 0u;
  out->buffer.offset = 0u;
  out->buffer.stats = 0u;
  out->buffer.picture_type = 0u;
  out->buffer.stream_id = 0u;
  out->buffer.view_id = 0u;
  out->buffer.frame_width = 0u;
  out->buffer.frame_height = 0u;
  out->buffer.start_x_coord = 0u;
  out->buffer.start_y_coord = 0u;
  out->buffer.is_compressed = 0u;
  out->buffer.timestamp = 0u;

  out->event.kind = HfiEventKind::kUnknown;
  out->event.event_id = 0u;
  out->event.event_data1 = 0u;
  out->event.event_data2 = 0u;
}

HfiEventKind ClassifyEvent(UINT32 event_id, UINT32 event_data1) {
  switch (event_id) {
    case event::kSysError:
      return HfiEventKind::kSysError;
    case event::kSessionError:
      return HfiEventKind::kSessionError;
    case event::kSessionSequenceChanged:
      if (event_data1 == eventdata::kSequenceChangedInsufficient) {
        return HfiEventKind::kSequenceChangedInsufficient;
      }
      if (event_data1 == eventdata::kSequenceChangedSufficient) {
        return HfiEventKind::kSequenceChangedSufficient;
      }
      return HfiEventKind::kUnknown;
    case event::kSessionPropertyChanged:
      return HfiEventKind::kPropertyChanged;
    case event::kReleaseBufferReference:
      return HfiEventKind::kReleaseBufferReference;
    default:
      return HfiEventKind::kUnknown;
  }
}

}  // namespace

INT32 ParseResponse(const UINT8* packet, UINT32 len, HfiResponse* out) {
  if (packet == nullptr || out == nullptr) return kHfiErrInvalid;
  if (len < kMinPacketSize) return kHfiErrTruncated;

  ResetResponse(out);
  Reader r{packet, len};
  UINT32 size = 0u;
  UINT32 type = 0u;
  const INT32 header_status = ReadHeader(r, &size, &type);
  if (header_status != kHfiOk) return header_status;
  out->size = size;
  out->packet_type = type;

  // Every packet except the system ones starts with [size][type][sid][...].  A failed
  // read here is not fatal: an unknown type has no session id at all, and a known type
  // that is too short is caught by the per-case RequireSize check below.
  const BOOL has_sid = (type != msg::kSysInitDone && type != msg::kSysPcPrepDone &&
                        type != msg::kSysPropertyInfo && type != msg::kSysDebug &&
                        type != msg::kSysReleaseResourceDone);
  if (has_sid) {
    UINT32 sid = 0u;
    if (r.U32(8, &sid)) out->sid = sid;
  }

  switch (type) {
    case msg::kSysInitDone: {
      // hfi_response_handler.c:445-475 expects at least sizeof(...) = 20.
      INT32 rc = RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSysInitDone)));
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      UINT32 count = 0u;
      if (!r.U32(8, &error) || !r.U32(12, &count)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysInitDone;
      out->error = error;
      out->num_properties = count;
      out->properties = packet + 16;
      out->properties_len = size - 16u;
      return kHfiOk;
    }

    case msg::kSysPcPrepDone: {
      INT32 rc = RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSysPcPrepDone)));
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      if (!r.U32(8, &error)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysPcPrepDone;
      out->error = error;
      return kHfiOk;
    }

    case msg::kSysPropertyInfo: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSysPropertyInfo)));
      if (rc != kHfiOk) return rc;
      UINT32 count = 0u;
      if (!r.U32(8, &count)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysPropertyInfo;
      out->num_properties = count;
      out->properties = packet + 12;
      out->properties_len = size - 12u;
      return kHfiOk;
    }

    case msg::kSysReleaseResourceDone: {
      // hfi_response_handler.c:489-510: [size][type][resource_handle][error]
      INT32 rc = RequireSize(size, 16u);
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      if (!r.U32(12, &error)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysReleaseResourceDone;
      out->error = error;
      return kHfiOk;
    }

    case msg::kSysSessionInitDone: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSysSessionInitDone)));
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      UINT32 count = 0u;
      if (!r.U32(12, &error) || !r.U32(16, &count)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysSessionInitDone;
      out->error = error;
      out->num_properties = count;
      out->properties = packet + 20;
      out->properties_len = size - 20u;
      return kHfiOk;
    }

    case msg::kSysSessionEndDone: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSysSessionEndDone)));
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      if (!r.U32(12, &error)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysSessionEndDone;
      out->error = error;
      return kHfiOk;
    }

    case msg::kSysSessionAbortDone: {
      INT32 rc = RequireSize(size, 16u);
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      if (!r.U32(12, &error)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSysSessionAbortDone;
      out->error = error;
      return kHfiOk;
    }

    case msg::kSysDebug: {
      // [size][type][msg_type][msg_size][ts_hi][ts_lo][data...]
      INT32 rc = RequireSize(size, 24u);
      if (rc != kHfiOk) return rc;
      out->kind = HfiResponseKind::kSysDebug;
      out->properties = packet + 24;
      out->properties_len = size - 24u;
      return kHfiOk;
    }

    case msg::kSessionLoadResourcesDone:
    case msg::kSessionStartDone:
    case msg::kSessionStopDone:
    case msg::kSessionSuspendDone:
    case msg::kSessionResumeDone:
    case msg::kSessionReleaseResourcesDone: {
      // hfi_process_session_load_res_done() requires an exact 16-byte packet.
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSessionCmdDone)));
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      if (!r.U32(12, &error)) return kHfiErrTruncated;
      HfiResponseKind kind = HfiResponseKind::kSessionLoadResourcesDone;
      switch (type) {
        case msg::kSessionLoadResourcesDone:
          kind = HfiResponseKind::kSessionLoadResourcesDone;
          break;
        case msg::kSessionStartDone:
          kind = HfiResponseKind::kSessionStartDone;
          break;
        case msg::kSessionStopDone:
          kind = HfiResponseKind::kSessionStopDone;
          break;
        case msg::kSessionSuspendDone:
          kind = HfiResponseKind::kSessionSuspendDone;
          break;
        case msg::kSessionResumeDone:
          kind = HfiResponseKind::kSessionResumeDone;
          break;
        default:
          kind = HfiResponseKind::kSessionReleaseResourcesDone;
          break;
      }
      out->kind = kind;
      out->error = error;
      return kHfiOk;
    }

    case msg::kSessionFlushDone: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSessionFlushDone)));
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      UINT32 flush_type = 0u;
      if (!r.U32(12, &error) || !r.U32(16, &flush_type)) return kHfiErrTruncated;
      // hfi_process_session_flush_done() rejects an unknown flush type.
      if (flush_type != flush::kInput && flush_type != flush::kOutput &&
          flush_type != flush::kAll) {
        return kHfiErrBadValue;
      }
      out->kind = HfiResponseKind::kSessionFlushDone;
      out->error = error;
      out->flush_type = flush_type;
      return kHfiOk;
    }

    case msg::kSessionEmptyBufferDone: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgEmptyBufferDone)));
      if (rc != kHfiOk) return rc;
      UINT32 v = 0u;
      if (!r.U32(12, &v)) return kHfiErrTruncated;
      out->error = v;
      if (!r.U32(16, &out->buffer.offset) || !r.U32(20, &out->buffer.filled_len) ||
          !r.U32(24, &out->buffer.input_tag) || !r.U32(28, &out->buffer.packet_buffer) ||
          !r.U32(32, &out->buffer.extra_data_buffer) || !r.U32(36, &out->buffer.flags)) {
        return kHfiErrTruncated;
      }
      out->kind = HfiResponseKind::kSessionEmptyBufferDone;
      return kHfiOk;
    }

    case msg::kSessionFillBufferDone: {
      // Two wire shapes, told apart by exact length exactly as
      // hfi_process_session_ftb_done() does (hfi_response_handler.c:794-800):
      //   is_encoder = size == sizeof(compressed) + 4        = 76
      //   is_decoder = size == sizeof(fbd_plane0) + 4        = 104
      // There is no domain field in the header, so the size word is the only key.
      // An encoder FBD is checked for equality first (76 < 104 would already fall
      // through, but stating the equality makes the intent unmissable); anything
      // between the two shapes is treated as the encoder shape, since a decoder
      // plane0 packet can never be shorter than 104.
      const UINT32 decoder_size =
          static_cast<UINT32>(sizeof(HfiMsgFbdUncompressedPlane0)) + 4u;
      const UINT32 encoder_size = kEncFbdWireSize;
      BOOL is_encoder;
      if (size == encoder_size) {
        is_encoder = true;                 // exact encoder hit, as the kernel tests it
      } else if (size >= decoder_size) {
        is_encoder = false;                // plane0 (decoder) shape, possibly padded
      } else if (size >= encoder_size) {
        is_encoder = true;                 // tolerate a slightly oversized encoder FBD
      } else {
        return kHfiErrTruncated;
      }
      if (!is_encoder) {
        out->buffer.is_compressed = 0u;
        UINT32 v = 0u;
        if (!r.U32(12, &out->buffer.stream_id) || !r.U32(16, &out->buffer.view_id) ||
            !r.U32(20, &v)) {
          return kHfiErrTruncated;
        }
        out->error = v;
        if (!r.U32(24, &v)) return kHfiErrTruncated;
        out->buffer.timestamp = (static_cast<UINT64>(v) << 32);
        if (!r.U32(28, &v)) return kHfiErrTruncated;
        out->buffer.timestamp |= v;
        if (!r.U32(32, &out->buffer.flags) || !r.U32(44, &out->buffer.stats) ||
            !r.U32(48, &out->buffer.alloc_len) || !r.U32(52, &out->buffer.filled_len) ||
            !r.U32(56, &out->buffer.offset) || !r.U32(60, &out->buffer.frame_width) ||
            !r.U32(64, &out->buffer.frame_height) ||
            !r.U32(68, &out->buffer.start_x_coord) ||
            !r.U32(72, &out->buffer.start_y_coord) ||
            !r.U32(76, &out->buffer.input_tag) || !r.U32(80, &out->buffer.input_tag2) ||
            !r.U32(84, &out->buffer.output_tag) ||
            !r.U32(88, &out->buffer.picture_type) ||
            !r.U32(92, &out->buffer.packet_buffer) ||
            !r.U32(96, &out->buffer.extra_data_buffer)) {
          return kHfiErrTruncated;
        }
      } else if (is_encoder) {
        // Encoder (compressed) FBD: no stream_id/view_id, error at 20, stats at 36,
        // bitstream = packet_buffer + offset for filled_len bytes.  The decode-side
        // members keep their zero/default values for this shape.
        if (size < encoder_size) return kHfiErrTruncated;
        out->buffer.is_compressed = 1u;
        UINT32 v = 0u;
        if (!r.U32(12, &v)) return kHfiErrTruncated;
        out->buffer.timestamp = (static_cast<UINT64>(v) << 32);
        if (!r.U32(16, &v)) return kHfiErrTruncated;
        out->buffer.timestamp |= v;
        if (!r.U32(20, &out->error) || !r.U32(24, &out->buffer.flags) ||
            !r.U32(36, &out->buffer.stats) || !r.U32(40, &out->buffer.offset) ||
            !r.U32(44, &out->buffer.alloc_len) || !r.U32(48, &out->buffer.filled_len) ||
            !r.U32(52, &out->buffer.input_tag) || !r.U32(56, &out->buffer.output_tag) ||
            !r.U32(60, &out->buffer.picture_type) ||
            !r.U32(64, &out->buffer.packet_buffer) ||
            !r.U32(68, &out->buffer.extra_data_buffer)) {
          return kHfiErrTruncated;
        }
      } else {
        return kHfiErrTruncated;
      }
      out->kind = HfiResponseKind::kSessionFillBufferDone;
      return kHfiOk;
    }

    case msg::kSessionPropertyInfo: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgSessionPropertyInfo)));
      if (rc != kHfiOk) return rc;
      UINT32 count = 0u;
      if (!r.U32(16, &count)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSessionPropertyInfo;
      out->num_properties = count;
      out->properties = packet + 16;
      out->properties_len = size - 16u;
      return kHfiOk;
    }

    case msg::kSessionReleaseBuffersDone: {
      INT32 rc = RequireSize(size, 20u);
      if (rc != kHfiOk) return rc;
      UINT32 error = 0u;
      if (!r.U32(12, &error)) return kHfiErrTruncated;
      out->kind = HfiResponseKind::kSessionReleaseBuffersDone;
      out->error = error;
      return kHfiOk;
    }

    case msg::kSysIdle:
    case msg::kSessionSyncDone: {
      INT32 rc = RequireSize(size, kMinPacketSize);
      if (rc != kHfiOk) return rc;
      out->kind = HfiResponseKind::kUnknown;  // the kernel ignores both
      return kHfiOk;
    }

    case msg::kEventNotify: {
      INT32 rc =
          RequireSize(size, static_cast<UINT32>(sizeof(HfiMsgEventNotify)));
      if (rc != kHfiOk) return rc;
      UINT32 event_id = 0u;
      UINT32 data1 = 0u;
      UINT32 data2 = 0u;
      if (!r.U32(12, &event_id) || !r.U32(16, &data1) || !r.U32(20, &data2)) {
        return kHfiErrTruncated;
      }
      out->kind = HfiResponseKind::kEventNotify;
      out->event.event_id = event_id;
      out->event.event_data1 = data1;
      out->event.event_data2 = data2;
      out->event.kind = ClassifyEvent(event_id, data1);
      // hfi_response_handler.c:143-145: num_properties is event_data2 and the
      // property list starts right after the fixed 24-byte part.
      out->num_properties = data2;
      out->properties = packet + 24;
      out->properties_len = size - 24u;
      return kHfiOk;
    }

    default:
      out->kind = HfiResponseKind::kUnknown;
      return kHfiErrUnsupported;
  }
}

INT32 ParseSysInitCapabilities(const HfiResponse& response, HfiSysCapabilities* out) {
  if (out == nullptr) return kHfiErrInvalid;
  out->dec_codecs = 0u;
  out->enc_codecs = 0u;
  out->max_sessions = 0u;
  out->has_codec_supported = false;
  out->has_max_sessions = false;
  out->entries_parsed = 0u;
  out->entries_unknown = 0u;

  if (response.kind != HfiResponseKind::kSysInitDone) return kHfiErrBadPacket;
  if (response.num_properties == 0u) return kHfiOk;
  if (response.properties == nullptr) return kHfiErrInvalid;
  if (response.properties_len < 4u) return kHfiErrTruncated;

  // Walk the HFI 4xx SYS_INIT_DONE property stream matching vidc_3x's
  // hfi_process_sys_init_done_prop_read() / hfi_parse_init_done_properties() and
  // mainline venus/hfi_parser.c.  Every known fixed and variable-length property is
  // skipped by its exact wire width (overflow-guarded); an unrecognized property id
  // advances by 4 bytes without consuming num_properties so the walker resyncs on
  // the next valid property id instead of stalling.
  Reader r{response.properties, response.properties_len};
  UINT32 offset = 0u;

  while (out->entries_parsed < response.num_properties && r.Has(offset, 4u)) {
    UINT32 prop_id = 0u;
    if (!r.U32(offset, &prop_id)) return kHfiErrTruncated;
    const UINT32 data = offset + 4u;

    switch (prop_id) {
      case prop::kParamCodecSupported: {
        const UINT32 payload = static_cast<UINT32>(sizeof(HfiCodecSupported));
        if (!r.Has(data, payload)) return kHfiErrTruncated;
        UINT32 dec = 0u;
        UINT32 enc = 0u;
        if (!r.U32(data, &dec) || !r.U32(data + 4u, &enc)) return kHfiErrTruncated;
        if (!out->has_codec_supported) {
          out->dec_codecs = dec;
          out->enc_codecs = enc;
          out->has_codec_supported = true;
        }
        offset = data + payload;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamMaxSessionsSupported: {
        const UINT32 payload = static_cast<UINT32>(sizeof(HfiMaxSessionsSupported));
        if (!r.Has(data, payload)) return kHfiErrTruncated;
        UINT32 max_sess = 0u;
        if (!r.U32(data, &max_sess)) return kHfiErrTruncated;
        if (!out->has_max_sessions) {
          out->max_sessions = max_sess;
          out->has_max_sessions = true;
        }
        offset = data + payload;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamCodecMaskSupported: {
        const UINT32 payload = static_cast<UINT32>(sizeof(HfiCodecMaskSupported));
        if (!r.Has(data, payload)) return kHfiErrTruncated;
        offset = data + payload;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamCapabilitySupported: {
        // [u32 num_capabilities][num_capabilities * HfiCapabilitySupported (16 B)]
        UINT32 num_caps = 0u;
        if (!r.U32(data, &num_caps)) return kHfiErrTruncated;
        const UINT32 arr_start = data + 4u;
        const UINT32 rem = response.properties_len - arr_start;
        const UINT32 entry_size = static_cast<UINT32>(sizeof(HfiCapabilitySupported));
        if (num_caps > rem / entry_size) return kHfiErrTruncated;
        offset = arr_start + num_caps * entry_size;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamUncompressedFormatSupported: {
        // [u32 buffer_type][u32 format_entries]
        //   format_entries * ([u32 format][u32 num_planes]
        //                     [num_planes * HfiUncompressedPlaneConstraints (16 B)])
        UINT32 format_entries = 0u;
        if (!r.Has(data, 8u) || !r.U32(data + 4u, &format_entries)) {
          return kHfiErrTruncated;
        }
        UINT32 cursor = data + 8u;
        // Each format entry occupies at least 8 bytes (format + num_planes).
        if (format_entries > (response.properties_len - cursor) / 8u) {
          return kHfiErrTruncated;
        }
        const UINT32 constr_size =
            static_cast<UINT32>(sizeof(HfiUncompressedPlaneConstraints));
        for (UINT32 i = 0; i < format_entries; ++i) {
          UINT32 num_planes = 0u;
          if (!r.Has(cursor, 8u) || !r.U32(cursor + 4u, &num_planes)) {
            return kHfiErrTruncated;
          }
          cursor += 8u;
          const UINT32 rem = response.properties_len - cursor;
          if (num_planes > rem / constr_size) return kHfiErrTruncated;
          cursor += num_planes * constr_size;
        }
        offset = cursor;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamPropertiesSupported: {
        // [u32 num_properties][num_properties * u32]
        UINT32 num_props = 0u;
        if (!r.U32(data, &num_props)) return kHfiErrTruncated;
        const UINT32 arr_start = data + 4u;
        const UINT32 rem = response.properties_len - arr_start;
        if (num_props > rem / 4u) return kHfiErrTruncated;
        offset = arr_start + num_props * 4u;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamProfileLevelSupported: {
        // [u32 profile_count][profile_count * HfiProfileLevel (8 B)]
        UINT32 prof_count = 0u;
        if (!r.U32(data, &prof_count)) return kHfiErrTruncated;
        const UINT32 arr_start = data + 4u;
        const UINT32 rem = response.properties_len - arr_start;
        const UINT32 entry_size = static_cast<UINT32>(sizeof(HfiProfileLevel));
        if (prof_count > rem / entry_size) return kHfiErrTruncated;
        offset = arr_start + prof_count * entry_size;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamBufferAllocModeSupported: {
        // [u32 buffer_type][u32 num_entries][num_entries * u32]
        UINT32 num_entries = 0u;
        if (!r.Has(data, 8u) || !r.U32(data + 4u, &num_entries)) {
          return kHfiErrTruncated;
        }
        const UINT32 arr_start = data + 8u;
        const UINT32 rem = response.properties_len - arr_start;
        if (num_entries > rem / 4u) return kHfiErrTruncated;
        offset = arr_start + num_entries * 4u;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamInterlaceFormatSupported: {
        const UINT32 payload = static_cast<UINT32>(sizeof(HfiInterlaceFormatSupported));
        if (!r.Has(data, payload)) return kHfiErrTruncated;
        offset = data + payload;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamVencIntraRefresh: {
        const UINT32 payload = static_cast<UINT32>(sizeof(HfiIntraRefresh));
        if (!r.Has(data, payload)) return kHfiErrTruncated;
        offset = data + payload;
        out->entries_parsed += 1u;
        break;
      }

      case prop::kParamNalStreamFormatSupported:
      case prop::kParamNalStreamFormatSelect:
      case prop::kParamMaxSequenceHeaderSize:
      case prop::kParamTmeVersionSupported: {
        if (!r.Has(data, 4u)) return kHfiErrTruncated;
        offset = data + 4u;
        out->entries_parsed += 1u;
        break;
      }

      default:
        // Unknown property id: advance one u32 word to resync on the next known id
        // (mirrors vidc_3x hfi_parse_init_done_properties() default case).
        out->entries_unknown += 1u;
        offset = data;
        break;
    }
  }

  return kHfiOk;
}

INT32 ParseSequenceChanged(const UINT8* properties, UINT32 properties_len,
                           UINT32 count, HfiSequenceChanged* out) {
  if (out == nullptr) return kHfiErrInvalid;
  out->width = 0u;
  out->height = 0u;
  out->profile = 0u;
  out->level = 0u;
  out->bit_depth = 0u;
  out->progressive_only = 0u;
  out->colour_space = 0u;
  out->entropy_mode = 0u;
  out->dpb_max_dpb_count = 0u;
  out->dpb_max_ref_frames = 0u;
  out->dpb_max_dec_buffering = 0u;
  out->dpb_max_reorder_frames = 0u;
  out->dpb_fw_min_cnt = 0u;
  out->entries_parsed = 0u;
  out->entries_unknown = 0u;
  if (properties == nullptr) {
    return (count == 0u) ? kHfiOk : kHfiErrInvalid;
  }

  Reader r{properties, properties_len};
  UINT32 offset = 0u;
  for (UINT32 i = 0; i < count; ++i) {
    UINT32 prop_id = 0u;
    if (!r.U32(offset, &prop_id)) return kHfiErrTruncated;

    // Payload width per property id, exactly the set hfi_response_handler.c:143-300
    // decodes.  There is no size word between entries, so an id outside this list
    // cannot be skipped without guessing - the walk stops instead of desyncing.
    UINT32 payload = 0u;
    switch (prop_id) {
      case prop::kParamFrameSize:
        payload = static_cast<UINT32>(sizeof(HfiFrameSize));
        break;
      case prop::kParamProfileLevelCurrent:
        payload = static_cast<UINT32>(sizeof(HfiProfileLevel));
        break;
      case prop::kParamVdecPixelBitDepth:
        payload = static_cast<UINT32>(sizeof(HfiBitDepth));
        break;
      case prop::kParamVdecPicStruct:
        payload = static_cast<UINT32>(sizeof(HfiPicStruct));
        break;
      case prop::kParamVdecColourSpace:
        payload = static_cast<UINT32>(sizeof(HfiColourSpace));
        break;
      case prop::kConfigVdecEntropy:
        payload = 4u;
        break;
      case prop::kParamVdecDpbCounts:
        payload = static_cast<UINT32>(sizeof(HfiDpbCounts));
        break;
      case prop::kConfigBufferRequirements:
        payload = static_cast<UINT32>(sizeof(HfiBufferRequirements));
        break;
      case prop::kIndexExtradataInputCrop:
        // vidc_hfi.h:764 (hfi_index_extradata_input_crop_payload): 7 * u32 = 28 B.
        payload = 28u;
        break;
      default:
        out->entries_unknown = 1u;
        return static_cast<INT32>(out->entries_parsed);
    }

    const UINT32 data = offset + 4u;
    if (!r.Has(data, payload)) return kHfiErrTruncated;

    switch (prop_id) {
      case prop::kParamFrameSize: {
        if (!r.U32(data + 4u, &out->width) || !r.U32(data + 8u, &out->height)) {
          return kHfiErrTruncated;
        }
        break;
      }
      case prop::kParamProfileLevelCurrent:
        if (!r.U32(data, &out->profile) || !r.U32(data + 4u, &out->level)) {
          return kHfiErrTruncated;
        }
        break;
      case prop::kParamVdecPixelBitDepth:
        // Luma in bits 0..15, chroma in bits 16..31 - hfi_response_handler.c:205-215.
        if (!r.U32(data + 4u, &out->bit_depth)) return kHfiErrTruncated;
        break;
      case prop::kParamVdecPicStruct:
        if (!r.U32(data, &out->progressive_only)) return kHfiErrTruncated;
        break;
      case prop::kParamVdecColourSpace:
        if (!r.U32(data, &out->colour_space)) return kHfiErrTruncated;
        break;
      case prop::kConfigVdecEntropy:
        if (!r.U32(data, &out->entropy_mode)) return kHfiErrTruncated;
        break;
      case prop::kParamVdecDpbCounts:
        if (!r.U32(data, &out->dpb_max_dpb_count) ||
            !r.U32(data + 4u, &out->dpb_max_ref_frames) ||
            !r.U32(data + 8u, &out->dpb_max_dec_buffering) ||
            !r.U32(data + 12u, &out->dpb_max_reorder_frames) ||
            !r.U32(data + 16u, &out->dpb_fw_min_cnt)) {
          return kHfiErrTruncated;
        }
        break;
      default:
        break;  // buffer requirements are validated for width only
    }

    offset = data + payload;
    out->entries_parsed += 1u;
  }
  return static_cast<INT32>(out->entries_parsed);
}

INT32 ParseImageVersion(const HfiResponse& response, CHAR8* out, UINT32 capacity) {
  if (out == nullptr || capacity == 0u) return kHfiErrInvalid;
  if (response.kind != HfiResponseKind::kSysPropertyInfo) return kHfiErrBadPacket;
  if (response.num_properties < 1u) return kHfiErrBadValue;
  if (response.properties == nullptr || response.properties_len < 12u) {
    return kHfiErrTruncated;
  }

  Reader r{response.properties, response.properties_len};
  UINT32 prop_id = 0u;
  if (!r.U32(0, &prop_id)) return kHfiErrTruncated;
  if (prop_id != prop::kSysImageVersion) return kHfiErrUnsupported;

  // The payload is hfi_property_sys_image_version_info_type (vidc_hfi_helper.h:764):
  // [u32 string_size][char str_image_version[]].  hfi_response_handler.c:1141 starts
  // its copy four bytes earlier, at string_size itself, and gets away with it because
  // it prints NULs as spaces; this implementation follows the struct instead, so the
  // caller gets the string and not its length prefix.
  UINT32 string_size = 0u;
  if (!r.U32(4, &string_size)) return kHfiErrTruncated;
  const UINT32 available = response.properties_len - 8u;
  const UINT8* src = nullptr;
  UINT32 count = 0u;
  if (string_size > 0u && string_size <= available) {
    src = response.properties + 8u;
    count = (string_size < kImageVersionStringSize) ? string_size : kImageVersionStringSize;
  } else if (response.properties_len >= 4u + kImageVersionStringSize) {
    // Real SM8250-AC Venus layout (hfi_response_handler.c:1127): 128-byte version
    // string starts directly at &rg_property_data[1] (offset 4 in properties) with
    // embedded NULs replaced by spaces.
    src = response.properties + 4u;
    count = kImageVersionStringSize;
  } else {
    return kHfiErrTruncated;
  }

  UINT32 written = 0u;
  for (UINT32 i = 0; i < count && written + 1u < capacity; ++i) {
    CHAR8 c = 0;
    memcpy(&c, src + i, 1u);
    out[written] = (c == '\0') ? ' ' : c;
    written += 1u;
  }
  out[written] = '\0';
  return static_cast<INT32>(written);
}

const CHAR8* ResponseKindName(HfiResponseKind kind) {
  switch (kind) {
    case HfiResponseKind::kUnknown:
      return "unknown";
    case HfiResponseKind::kSysInitDone:
      return "SYS_INIT_DONE";
    case HfiResponseKind::kSysPcPrepDone:
      return "SYS_PC_PREP_DONE";
    case HfiResponseKind::kSysPropertyInfo:
      return "SYS_PROPERTY_INFO";
    case HfiResponseKind::kSysReleaseResourceDone:
      return "SYS_RELEASE_RESOURCE_DONE";
    case HfiResponseKind::kSysSessionInitDone:
      return "SESSION_INIT_DONE";
    case HfiResponseKind::kSysSessionEndDone:
      return "SESSION_END_DONE";
    case HfiResponseKind::kSysSessionAbortDone:
      return "SESSION_ABORT_DONE";
    case HfiResponseKind::kSysDebug:
      return "SYS_DEBUG";
    case HfiResponseKind::kSessionLoadResourcesDone:
      return "SESSION_LOAD_RESOURCES_DONE";
    case HfiResponseKind::kSessionStartDone:
      return "SESSION_START_DONE";
    case HfiResponseKind::kSessionStopDone:
      return "SESSION_STOP_DONE";
    case HfiResponseKind::kSessionSuspendDone:
      return "SESSION_SUSPEND_DONE";
    case HfiResponseKind::kSessionResumeDone:
      return "SESSION_RESUME_DONE";
    case HfiResponseKind::kSessionFlushDone:
      return "SESSION_FLUSH_DONE";
    case HfiResponseKind::kSessionEmptyBufferDone:
      return "SESSION_EMPTY_BUFFER_DONE";
    case HfiResponseKind::kSessionFillBufferDone:
      return "SESSION_FILL_BUFFER_DONE";
    case HfiResponseKind::kSessionPropertyInfo:
      return "SESSION_PROPERTY_INFO";
    case HfiResponseKind::kSessionReleaseResourcesDone:
      return "SESSION_RELEASE_RESOURCES_DONE";
    case HfiResponseKind::kSessionReleaseBuffersDone:
      return "SESSION_RELEASE_BUFFERS_DONE";
    case HfiResponseKind::kEventNotify:
      return "EVENT_NOTIFY";
    default:
      return "unknown";
  }
}

const CHAR8* EventKindName(HfiEventKind kind) {
  switch (kind) {
    case HfiEventKind::kUnknown:
      return "unknown";
    case HfiEventKind::kSysError:
      return "SYS_ERROR";
    case HfiEventKind::kSessionError:
      return "SESSION_ERROR";
    case HfiEventKind::kSequenceChangedSufficient:
      return "SEQUENCE_CHANGED";
    case HfiEventKind::kSequenceChangedInsufficient:
      return "SEQUENCE_CHANGED_INSUFFICIENT_RESOURCES";
    case HfiEventKind::kPropertyChanged:
      return "PROPERTY_CHANGED";
    case HfiEventKind::kReleaseBufferReference:
      return "RELEASE_BUFFER_REFERENCE";
    default:
      return "unknown";
  }
}

}  // namespace iris2
