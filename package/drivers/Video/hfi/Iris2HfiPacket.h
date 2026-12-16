// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2HfiPacket.h - HFI 4xx/OX packet encoder and response parser for the
 * SM8250-AC (kona) IRIS2 video core.
 *
 * Two directions:
 *
 *   Encode*  build one command packet into a caller-owned buffer.  The return value
 *            is the number of bytes written (which equals the `size` word written
 *            into the packet header), or a negative kHfiErr* constant.  On error the
 *            buffer is left untouched - the capacity is checked before the first
 *            store, so a short buffer can never produce a half packet.
 *
 *   ParseResponse  decode one firmware message.  Every field read goes through a
 *            bounds-checked reader, so a truncated, oversized or hostile packet
 *            yields a negative constant instead of an out-of-bounds read.  This is
 *            stricter than hfi_response_handler.c, which trusts `pkt->size` and then
 *            walks variable tails; identical layout, defensive access.
 *
 * The encoder mirrors hfi_packetization.c function-for-function, and the parser
 * mirrors hfi_response_handler.c handler-for-handler.  Each declaration names its
 * counterpart so the two can be diffed.
 *
 * Freestanding: types.h (<stdint.h>/<stddef.h>) only, no STL, no exceptions,
 * no static ctors.
 */
#ifndef UNIXNU_VIDEO_IRIS2HFIPACKET_H
#define UNIXNU_VIDEO_IRIS2HFIPACKET_H

#include "types.h"

#include "Iris2HfiTypes.h"

namespace iris2 {

// ===========================================================================
// Status codes.  Encoders return a byte count (>= 0) or one of these (< 0);
// parsers return kHfiOk or one of these.
//
// The codes themselves are declared in Iris2HfiTypes.h section 13, because the
// queue layer returns the same vocabulary; only the type-side of the contract is
// restated here for the reader.
// ===========================================================================

// ===========================================================================
// Encoder parameter bundles
// ===========================================================================

// Input (ETB) buffer description; hfi_packetization.c:create_pkt_cmd_session_etb_decoder
struct FrameBufferParams {
  UINT64 timestamp;
  UINT32 flags;
  UINT32 offset;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 input_tag;
  UINT32 packet_buffer;    // device address, must be non-zero
  UINT32 extra_data_buffer;
};

// Output (FTB) buffer description; hfi_packetization.c:create_pkt_cmd_session_ftb.
// kona uses the single HFI_CMD_SESSION_FILL_BUFFER (44-byte) packet for both ports,
// selecting DPB vs OPB via stream_id:
//   stream_id::kOutput  (0) = HFI_BUFFER_OUTPUT  (DPB UBWC)
//   stream_id::kOutput2 (1) = HFI_BUFFER_OUTPUT2 (OPB linear NV12)
struct FillBufferParams {
  UINT32 stream_id;        // stream_id::kOutput (0) or stream_id::kOutput2 (1)
  UINT32 offset;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 output_tag;
  UINT32 packet_buffer;    // device address, must be non-zero
  UINT32 extra_data_buffer;
  UINT32 extra_data_size;  // goes into rgData[0]
};

// ===========================================================================
// System commands
// ===========================================================================

// hfi_packetization.c:create_pkt_cmd_sys_init - the first packet after boot.
// kona passes kHfiArchOx; that value is what selects the OX id space in the FW.
INT32 EncodeSysInit(UINT8* out, UINT32 capacity);

// hfi_packetization.c:create_pkt_cmd_sys_image_version - HFI_CMD_SYS_GET_PROPERTY
// carrying HFI_PROPERTY_SYS_IMAGE_VERSION.
INT32 EncodeSysImageVersion(UINT8* out, UINT32 capacity);

// hfi_packetization.c:create_pkt_cmd_sys_pc_prep - ask the FW to arm power collapse.
INT32 EncodeSysPcPrep(UINT8* out, UINT32 capacity);

// hfi_packetization.c:98-119 (create_pkt_cmd_sys_debug_config) - HFI_CMD_SYS_SET_PROPERTY
// carrying HFI_PROPERTY_SYS_DEBUG_CONFIG.  Matches kona/venus exact packet size of
// 28 bytes (sizeof(HfiCmdSysSetProperty)=16 + sizeof(HfiDebugConfig)=8 + 4-byte zero pad).
INT32 EncodeSysDebugConfig(UINT8* out, UINT32 capacity, UINT32 msg_mask,
                           UINT32 mode = dbgmode::kQueue);

// ===========================================================================
// Session lifecycle
// ===========================================================================

// hfi_packetization.c:create_pkt_cmd_sys_session_init.  `domain` and `codec` are the
// HFI values from iris2::domain::* / iris2::codec::*, not the HAL enum values.
INT32 EncodeSessionInit(UINT8* out, UINT32 capacity, UINT32 sid,
                        UINT32 domain, UINT32 codec);

// Convenience for the decode case this subsystem needs: domain = kDecoder.
INT32 EncodeSessionInitDecode(UINT8* out, UINT32 capacity, UINT32 sid,
                              UINT32 codec);

// Convenience for the encode case: domain = kEncoder (0x1, NOT 0x2).  The codec id
// comes from the OUTPUT port fourcc for an encoder (msm_vidc_common.c:3242-3244), so
// only iris2::codec::kH264 and iris2::codec::kHevc are accepted here.
INT32 EncodeSessionInitEncode(UINT8* out, UINT32 capacity, UINT32 sid,
                              UINT32 codec);

// hfi_packetization.c:create_pkt_cmd_session_cmd - shared body of
// LOAD_RESOURCES / START / STOP / RELEASE_RESOURCES / SUSPEND / RESUME / ABORT.
INT32 EncodeSessionCmd(UINT8* out, UINT32 capacity, UINT32 sid,
                       UINT32 packet_type);

INT32 EncodeSessionLoadResources(UINT8* out, UINT32 capacity, UINT32 sid);
INT32 EncodeSessionStart(UINT8* out, UINT32 capacity, UINT32 sid);
INT32 EncodeSessionStop(UINT8* out, UINT32 capacity, UINT32 sid);
INT32 EncodeSessionReleaseResources(UINT8* out, UINT32 capacity, UINT32 sid);
// hfi_common.c:2615 -> HFI_CMD_SESSION_CONTINUE (0x0021100D).
INT32 EncodeSessionContinue(UINT8* out, UINT32 capacity, UINT32 sid);

// hfi_packetization.c:create_pkt_cmd_sys_session_init / HFI_CMD_SYS_SESSION_END
INT32 EncodeSessionEnd(UINT8* out, UINT32 capacity, UINT32 sid);

// hfi_packetization.c:create_pkt_cmd_session_flush.  `flush_type` is one of
// iris2::flush::*; anything else is rejected rather than forwarded.
INT32 EncodeSessionFlush(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 flush_type);

// ===========================================================================
// Properties
// ===========================================================================

// hfi_packetization.c:create_pkt_cmd_session_set_property.
// Wire layout: [size][HFI_CMD_SESSION_SET_PROPERTY][sid][1][prop_id][payload...]
// so the returned size is 16 + 4 + payload_len.
INT32 EncodeSessionSetProperty(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 prop_id, const VOID* payload,
                               UINT32 payload_len);

// The typed helpers below cover the properties the decoder needs.  Each one is
// exactly the payload the FW expects for that property id.
INT32 EncodeSetFrameSize(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 buffer_type, UINT32 width, UINT32 height);
INT32 EncodeSetUncompressedFormat(UINT8* out, UINT32 capacity, UINT32 sid,
                                  UINT32 buffer_type, UINT32 format);
// msm_vidc_common.c:7376-7442 -> HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_CONSTRAINTS_INFO
// (0x00201002) carrying 40-byte 2-plane HfiUncompressedPlaneActualConstraints2.
// Default max_stride/alignment match kona msm_vdec.c:482-490 NV12 constraints.
INT32 EncodeSetPlaneActualConstraints(UINT8* out, UINT32 capacity, UINT32 sid,
                                      UINT32 buffer_type,
                                      UINT32 y_stride_mult, UINT32 y_height_mult,
                                      UINT32 uv_stride_mult, UINT32 uv_height_mult,
                                      UINT32 y_max_stride = 8192u,
                                      UINT32 y_buf_align = 512u,
                                      UINT32 uv_max_stride = 8192u,
                                      UINT32 uv_buf_align = 256u);
// Encoder INPUT (HAL_BUFFER_INPUT) variant: msm_venc.c:2089-2103 calls
// msm_comm_set_color_format_constraints(inst, HAL_BUFFER_INPUT, ...), which emits the
// same 0x00201002 property with buffer_type = HFI_BUFFER_INPUT(1).  The decoder-side
// helper above deliberately rejects INPUT, so encoders go through this entry point.
// kona arm64 numbers for linear NV12 (msm_media_info.h:7-9 -> 512 / 512 / 512 / 256):
// max_stride 16384 (enc_pix_format_constraints[].y_max_stride), buffer_alignment 256.
INT32 EncodeSetInputPlaneActualConstraints(UINT8* out, UINT32 capacity, UINT32 sid,
                                           UINT32 y_stride_mult,
                                           UINT32 y_height_mult,
                                           UINT32 uv_stride_mult,
                                           UINT32 uv_height_mult,
                                           UINT32 y_max_stride = 16384u,
                                           UINT32 y_buf_align = 256u,
                                           UINT32 uv_max_stride = 16384u,
                                           UINT32 uv_buf_align = 256u);
INT32 EncodeSetBufferCountActual(UINT8* out, UINT32 capacity, UINT32 sid,
                                 UINT32 buffer_type, UINT32 count_actual,
                                 UINT32 count_min_host);
INT32 EncodeSetBufferSizeMinimum(UINT8* out, UINT32 capacity, UINT32 sid,
                                 UINT32 buffer_type, UINT32 buffer_size);
// msm_vdec.c:msm_vdec_set_output_stream_mode -> HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM
// carrying the 8-byte HfiMultiStream {buffer_type, enable}.  `buffer_type` must be
// buffer::kOutput or buffer::kOutput2.
INT32 EncodeSetMultiStream(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 buffer_type, BOOL enable);
// HFI_PROPERTY_PARAM_BUFFER_ALLOC_MODE carrying 8-byte HfiBufferAllocMode.
// `buffer_type` is kInput/kOutput/kOutput2; `buffer_mode` is iris2::buffermode::*.
// Note: kona msm_vdec.c tracks HAL_BUFFER_MODE_DYNAMIC host-side and does not emit
// this property on the wire, but the 4xx/OX wire encoder is provided for completeness.
INT32 EncodeSetBufferAllocMode(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 buffer_type, UINT32 buffer_mode);
INT32 EncodeSetOutputOrder(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 order);
INT32 EncodeSetFrameRate(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 buffer_type, UINT32 frame_rate);
INT32 EncodeSetWorkMode(UINT8* out, UINT32 capacity, UINT32 sid,
                        UINT32 work_mode);
// msm_vidc_clocks.c:msm_vidc_decide_work_route_iris2 -> HFI_PROPERTY_PARAM_WORK_ROUTE
// carrying 4-byte HfiVideoWorkRoute (IRIS2 uses 4 for progressive H.264/HEVC, 1 for
// interlaced/MPEG2).
INT32 EncodeSetWorkRoute(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 work_route);
INT32 EncodeSetProfileLevel(UINT8* out, UINT32 capacity, UINT32 sid,
                            UINT32 profile, UINT32 level);
INT32 EncodeSetEntropyMode(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 entropy_mode);
// vidc_hfi.h:125 -> HFI_PROPERTY_PARAM_SYNC_BASED_INTERRUPT (0x0020100E, HfiEnable).
INT32 EncodeSetSyncBasedInterrupt(UINT8* out, UINT32 capacity, UINT32 sid,
                                  BOOL enable);
// vidc_hfi.h:134 -> HFI_PROPERTY_CONFIG_PRIORITY (0x00202003, u32 priority).
// Note: kona msm_vdec.c:1294 (msm_vdec_set_priority) sends HFI_PROPERTY_CONFIG_REALTIME
// (0x00202002) with HfiEnable instead.
INT32 EncodeSetPriority(UINT8* out, UINT32 capacity, UINT32 sid,
                        UINT32 priority);

// hfi_packetization.c:create_pkt_cmd_session_get_buf_req
INT32 EncodeGetBufferRequirements(UINT8* out, UINT32 capacity, UINT32 sid);

// HFI_CMD_SESSION_GET_PROPERTY carrying one property id: 20 bytes, because
// hfi_packetization.c:642-644 sets size = sizeof(HfiCmdSessionGetProperty) and writes
// the id into rg_property_data[0] - the id word is inside that 20, not after it.
INT32 EncodeGetSessionProperty(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 prop_id);

// ===========================================================================
// Encoder (VENC) properties - msm_venc.c:4657-4800 (msm_venc_set_properties)
//
// Every one of these is a single-property SET_PROPERTY packet whose size word follows
// hfi_packetization.c:687-692: size = sizeof(HfiCmdSessionSetProperty) + payload_len.
// sizeof is 20 and already contains the first rg_property_data word (the property id),
// so:
//   4-byte payload (rate control / idr period / sync-frame seq header / NAL format,
//                   and the payload-less request sync frame)                  -> 24 / 20 B
//   8-byte payload (target bitrate / intra period)                            -> 28 B
// Note the payload-less SET_PROPERTY is 20 bytes, NOT 24: the [id] word is part of the
// 20-byte struct.  Emitting 24 would write four stray bytes the firmware never expects.
// ===========================================================================

// HFI_PROPERTY_PARAM_VENC_RATE_CONTROL (0x02005004).  Payload is a BARE u32, no
// wrapper struct: msm_venc.c:2587-2588 passes sizeof(u32).  `rc` is
// iris2::ratecontrol::*.
INT32 EncodeSetRateControl(UINT8* out, UINT32 capacity, UINT32 sid, UINT32 rc);

// HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE (0x02006001), 8-byte HfiBitrate.
INT32 EncodeSetTargetBitrate(UINT8* out, UINT32 capacity, UINT32 sid,
                             UINT32 bit_rate, UINT32 layer_id);

// HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD (0x02006002), 4-byte HfiIdrPeriod.
// kona sends 1 for H.264/HEVC (msm_venc.c:2287).
INT32 EncodeSetIdrPeriod(UINT8* out, UINT32 capacity, UINT32 sid,
                         UINT32 idr_period);

// HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD (0x02006003), 8-byte HfiIntraPeriod.
INT32 EncodeSetIntraPeriod(UINT8* out, UINT32 capacity, UINT32 sid,
                           UINT32 pframes, UINT32 bframes);

// HFI_PROPERTY_CONFIG_VENC_SYNC_FRAME_SEQUENCE_HEADER (0x02006008), 4-byte HfiEnable.
// This is the V4L2 "PREPEND_SPSPPS_TO_IDR" control (msm_venc.c:3482-3500): with it
// enabled the firmware prepends SPS/PPS to the IDR buffer instead of returning a
// separate CODECCONFIG buffer.
INT32 EncodeSetSyncFrameSeqHdr(UINT8* out, UINT32 capacity, UINT32 sid,
                               BOOL enable);

// HFI_PROPERTY_CONFIG_VENC_REQUEST_SYNC_FRAME (0x02006004).  NO PAYLOAD at all:
// msm_venc.c:2519-2520 calls session_set_property with (NULL, 0), so size ends up at
// sizeof(HfiCmdSessionSetProperty) = 20 - the [id] word lives in the header's
// rg_property_data[0], nothing is appended.
INT32 EncodeRequestSyncFrame(UINT8* out, UINT32 capacity, UINT32 sid);

// HFI_PROPERTY_PARAM_NAL_STREAM_FORMAT_SELECT (0x0000100B), 4-byte
// HfiNalStreamFormatSelect.  `format` is iris2::nalformat::*; STARTCODES (1) is the
// Annex-B output the decoder loopback in this repo consumes.
INT32 EncodeSetNalStreamFormat(UINT8* out, UINT32 capacity, UINT32 sid,
                               UINT32 format);

// ===========================================================================
// Buffer commands
// ===========================================================================

// HFI_CMD_SESSION_SET_BUFFERS.  Two wire shapes, exactly as
// hfi_packetization.c:create_pkt_cmd_session_set_buffers chooses them:
//   OUTPUT / OUTPUT2  -> num_buffers * HfiBufferInfo (buffer_addr + extradata)
//   everything else   -> num_buffers * u32 device addresses (extradata_size forced 0)
// `extradata_addrs` may be null, in which case the extradata field is written as 0.
INT32 EncodeSessionSetBuffers(UINT8* out, UINT32 capacity, UINT32 sid,
                              UINT32 buffer_type, UINT32 buffer_size,
                              UINT32 extradata_size, UINT32 num_buffers,
                              const UINT32* device_addrs,
                              const UINT32* extradata_addrs);

// HFI_CMD_SESSION_RELEASE_BUFFERS (hfi_packetization.c:create_pkt_cmd_session_release_buffers).
// Identical two wire shapes as SET_BUFFERS (pairs for OUTPUT/OUTPUT2 = 32 + 8n;
// singles for INPUT/INTERNAL_* = 32 + 4n with extra_data_size forced 0), with
// `response_req` (1/0) at offset 24.
INT32 EncodeSessionReleaseBuffers(UINT8* out, UINT32 capacity, UINT32 sid,
                                  UINT32 buffer_type, UINT32 buffer_size,
                                  UINT32 extra_data_size, UINT32 num_buffers,
                                  const UINT32* buffer_addrs,
                                  BOOL response_required = true,
                                  const UINT32* extradata_addrs = nullptr);

// HFI_CMD_SESSION_EMPTY_BUFFER with the compressed-input layout.
INT32 EncodeSessionEmptyBuffer(UINT8* out, UINT32 capacity, UINT32 sid,
                               const FrameBufferParams& frame);

// HFI_CMD_SESSION_EMPTY_BUFFER with the **uncompressed plane0** layout - the only
// shape an encoder accepts (hfi_packetization.c:565-596).  64 bytes: `view_id` at
// offset 12 shifts everything after it by one word, and the alloc_len / filled_len /
// offset triple sits at 36 / 40 / 44 (the compressed packet uses offset / alloc_len /
// filled_len at 32 / 36 / 40).  For a normal input frame `frame.flags` is 0 - an
// encoder ETB does NOT set HFI_BUFFERFLAG_ENDOFFRAME (msm_vidc_common.c:4416-4419).
INT32 EncodeSessionEmptyBufferUncompressedPlane0(UINT8* out, UINT32 capacity,
                                                 UINT32 sid,
                                                 const FrameBufferParams& frame);

// HFI_CMD_SESSION_FILL_BUFFER (hfi_packetization.c:create_pkt_cmd_session_ftb).
INT32 EncodeSessionFillBuffer(UINT8* out, UINT32 capacity, UINT32 sid,
                              const FillBufferParams& frame);

// ===========================================================================
// Response parsing
// ===========================================================================

enum class HfiResponseKind : UINT32 {
  kUnknown = 0,
  kSysInitDone,
  kSysPcPrepDone,
  kSysPropertyInfo,
  kSysReleaseResourceDone,
  kSysSessionInitDone,
  kSysSessionEndDone,
  kSysSessionAbortDone,
  kSysDebug,
  kSessionLoadResourcesDone,
  kSessionStartDone,
  kSessionStopDone,
  kSessionSuspendDone,
  kSessionResumeDone,
  kSessionFlushDone,
  kSessionEmptyBufferDone,
  kSessionFillBufferDone,
  kSessionPropertyInfo,
  kSessionReleaseResourcesDone,
  kSessionReleaseBuffersDone,
  kEventNotify,
};

// The kona spelling of SETTINGS_CHANGED / INSUFFICIENT_RESOURCES / SESSION_ERROR
// notifications.  HFI_EVENT_SESSION_SEQUENCE_CHANGED with
// event_data1 == kSequenceChangedInsufficient is the resource shortage; the
// "sufficient" variant is the ordinary settings change.
enum class HfiEventKind : UINT32 {
  kUnknown = 0,
  kSysError,
  kSessionError,
  kSequenceChangedSufficient,
  kSequenceChangedInsufficient,
  kPropertyChanged,
  kReleaseBufferReference,
};

// Fields shared by every *buffer_done* response.
struct HfiBufferDoneView {
  UINT32 flags;
  UINT32 input_tag;
  UINT32 input_tag2;
  UINT32 output_tag;
  UINT32 packet_buffer;
  UINT32 extra_data_buffer;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 offset;
  UINT32 stats;
  UINT32 picture_type;
  UINT32 stream_id;
  UINT32 view_id;
  UINT32 frame_width;
  UINT32 frame_height;
  UINT32 start_x_coord;
  UINT32 start_y_coord;
  // 1 when this FBD is the 76-byte encoder (compressed / bitstream) shape, 0 when it
  // is the >=104-byte decoder plane0 shape.  hfi_response_handler.c:794-800 has no
  // domain field to key on, so the wire size is the only discriminator; making it an
  // explicit field keeps the decode-side members above untouched in meaning: for the
  // encoder shape stream_id/view_id/frame_* stay 0 and stats lives at offset 36.
  UINT32 is_compressed;
  UINT64 timestamp;
};

struct HfiEventView {
  HfiEventKind kind;
  UINT32 event_id;
  UINT32 event_data1;
  UINT32 event_data2;
};

// Decoded response.  All `const UINT8*` members point into the caller's packet
// buffer and stay valid only as long as it does.
struct HfiResponse {
  HfiResponseKind kind;
  UINT32 packet_type;
  UINT32 size;        // the wire `size` word, already validated against `len`
  UINT32 sid;
  UINT32 error;       // error_type field, 0 when the packet has none
  UINT32 flush_type;  // HFI_MSG_SESSION_FLUSH_DONE only, else 0
  HfiBufferDoneView buffer;
  HfiEventView event;
  UINT32 num_properties;
  const UINT8* properties;     // first property id word, or null
  UINT32 properties_len;       // bytes available from `properties`
};

// Parse one firmware message.  `len` is how many bytes the caller may read; the
// packet's own `size` word must be <= len and >= the minimum structure size - see
// the implementation notes in Iris2HfiPacket.cpp.
INT32 ParseResponse(const UINT8* packet, UINT32 len, HfiResponse* out);

// Decoded HFI_MSG_SYS_INIT_DONE system capabilities (HFI_PROPERTY_PARAM_CODEC_SUPPORTED
// and HFI_PROPERTY_PARAM_MAX_SESSIONS_SUPPORTED).  Unset members stay 0 / false.
struct HfiSysCapabilities {
  UINT32 dec_codecs;          // bitmask of iris2::codec::* for decoder
  UINT32 enc_codecs;          // bitmask of iris2::codec::* for encoder
  UINT32 max_sessions;        // HFI_PROPERTY_PARAM_MAX_SESSIONS_SUPPORTED
  BOOL has_codec_supported;
  BOOL has_max_sessions;
  UINT32 entries_parsed;      // known properties decoded or skipped cleanly
  UINT32 entries_unknown;     // unknown 32-bit words skipped while resyncing
};

// Walk the variable-length property list carried by HFI_MSG_SYS_INIT_DONE
// (real SM8250-AC IRIS2 firmware emits ~77 properties including variable-length
// capability/format/profile arrays).  Extracts HFI_PROPERTY_PARAM_CODEC_SUPPORTED
// (0x1009) and HFI_PROPERTY_PARAM_MAX_SESSIONS_SUPPORTED (0x1010) wherever they
// appear.  Returns kHfiOk on success or a negative kHfiErr* on bad/truncated input.
INT32 ParseSysInitCapabilities(const HfiResponse& response, HfiSysCapabilities* out);

// Decoded HFI_EVENT_SESSION_SEQUENCE_CHANGED payload.  Unset members stay 0.
struct HfiSequenceChanged {
  UINT32 width;
  UINT32 height;
  UINT32 profile;
  UINT32 level;
  UINT32 bit_depth;        // luma in bits 0..15, chroma in bits 16..31
  UINT32 progressive_only;
  UINT32 colour_space;
  UINT32 entropy_mode;
  UINT32 dpb_max_dpb_count;
  UINT32 dpb_max_ref_frames;
  UINT32 dpb_max_dec_buffering;
  UINT32 dpb_max_reorder_frames;
  UINT32 dpb_fw_min_cnt;
  UINT32 entries_parsed;
  // Set when an unknown property id was met.  The property list has no per-entry
  // size, so an unknown id cannot be skipped safely; parsing stops there instead of
  // guessing a width the way hfi_response_handler.c does.
  UINT32 entries_unknown;
};

// Walk the [property_id][payload] tail of a sequence-changed event.
// `properties`/`properties_len`/`count` come from HfiResponse.  Returns the number
// of entries decoded (>= 0); an entry whose payload does not fit yields
// kHfiErrTruncated and leaves what was parsed so far.
INT32 ParseSequenceChanged(const UINT8* properties, UINT32 properties_len,
                           UINT32 count, HfiSequenceChanged* out);

// Extract the NUL-padded image version string from an HFI_MSG_SYS_PROPERTY_INFO
// reply to HFI_PROPERTY_SYS_IMAGE_VERSION.  The payload is
// hfi_property_sys_image_version_info_type: [u32 string_size][char string[]], so the
// string starts 8 bytes into the property record.  Writes at most `capacity - 1`
// characters plus a terminator; returns the string length or a negative kHfiErr*.
// (hfi_response_handler.c:1141 starts its copy at the string_size word instead; that
// four-byte skew is a kernel quirk and is deliberately not reproduced here.)
INT32 ParseImageVersion(const HfiResponse& response, CHAR8* out, UINT32 capacity);

// Human-readable name for a response kind (for logs; never null).
const CHAR8* ResponseKindName(HfiResponseKind kind);

// Human-readable name for an event kind (for logs; never null).
const CHAR8* EventKindName(HfiEventKind kind);

}  // namespace iris2

#endif  // UNIXNU_VIDEO_IRIS2HFIPACKET_H
