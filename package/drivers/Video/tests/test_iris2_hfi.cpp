// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_iris2_hfi.cpp - host-side tests for the kona IRIS2 HFI packet layer and the
 * shared-queue ring.
 *
 * Built and run with a plain clang++ (no EDK2, no kernel headers), which is exactly
 * what makes these tests meaningful: the code under test is the same freestanding
 * C++17 that the driver compiles, and every wire byte is checked against a value
 * derived from techpack/video/msm/vidc/{vidc_hfi_helper.h,vidc_hfi.h}.
 *
 * Coverage:
 *   - byte-level encoding of every command this slice emits, including the
 *     property packets and both HFI_CMD_SESSION_SET_BUFFERS wire shapes;
 *   - response parsing for every message kind, plus the rejection paths
 *     (truncated, size mismatch, unknown type, bad error code, bad flush type);
 *   - a never-over-read sweep that truncates a valid packet at every length;
 *   - the queue ring: init fields, single write/read, wrap-around, full rejection,
 *     corrupt cursor rejection and malformed in-ring headers;
 *   - one end-to-end H.264 decode session driven through CMDQ -> MSGQ;
 *   - the M5.0 encoder contract (section 20): SESSION_INIT with domain 1, every VENC
 *     SET_PROPERTY packet, the 64-byte uncompressed-plane0 ETB and the 76-byte
 *     compressed FBD, kept distinct from the 60-byte ETB / 104-byte plane0 FBD the
 *     decoder uses.
 *
 * This file may use <stdio.h>; the code under test may not.
 */
#include <stdio.h>
#include <string.h>

#include "Iris2HfiPacket.h"
#include "Iris2HfiQueue.h"
#include "Iris2HfiTypes.h"

using namespace iris2;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char* expression, const char* file, int line) {
  g_checks += 1;
  if (!condition) {
    g_failures += 1;
    printf("FAIL %s:%d  %s\n", file, line, expression);
  }
}

#define CHECK(cond) Check((cond), #cond, __FILE__, __LINE__)

// ---------------------------------------------------------------------------
// Byte helpers: the tests must not assume the buffers are more aligned than the
// production code does.
// ---------------------------------------------------------------------------

uint32_t GetU32(const uint8_t* base, uint32_t offset) {
  uint32_t value = 0;
  memcpy(&value, base + offset, sizeof(value));
  return value;
}

// ---------------------------------------------------------------------------
// Response builders (firmware side).
// ---------------------------------------------------------------------------

uint32_t BuildSessionCmdDone(uint8_t* out, uint32_t packet_type, uint32_t sid,
                             uint32_t error) {
  memset(out, 0, 16);
  uint32_t values[4] = {16u, packet_type, sid, error};
  memcpy(out, values, sizeof(values));
  return 16;
}

uint32_t BuildSysInitDone(uint8_t* out, uint32_t error, uint32_t num_properties) {
  uint32_t values[5] = {20u, msg::kSysInitDone, error, num_properties, 0u};
  memcpy(out, values, sizeof(values));
  return 20;
}

uint32_t BuildSessionInitDone(uint8_t* out, uint32_t sid, uint32_t error) {
  uint32_t values[6] = {24u, msg::kSysSessionInitDone, sid, error, 0u, 0u};
  memcpy(out, values, sizeof(values));
  return 24;
}

uint32_t BuildFlushDone(uint8_t* out, uint32_t sid, uint32_t error, uint32_t flush_type) {
  uint32_t values[5] = {20u, msg::kSessionFlushDone, sid, error, flush_type};
  memcpy(out, values, sizeof(values));
  return 20;
}

uint32_t BuildEmptyBufferDone(uint8_t* out, uint32_t sid, uint32_t error,
                              uint32_t input_tag, uint32_t buffer_addr,
                              uint32_t filled_len) {
  memset(out, 0, sizeof(HfiMsgEmptyBufferDone));
  HfiMsgEmptyBufferDone packet;
  memset(&packet, 0, sizeof(packet));
  packet.size = static_cast<uint32_t>(sizeof(HfiMsgEmptyBufferDone));
  packet.packet_type = msg::kSessionEmptyBufferDone;
  packet.sid = sid;
  packet.error_type = error;
  packet.offset = 0u;
  packet.filled_len = filled_len;
  packet.input_tag = input_tag;
  packet.packet_buffer = buffer_addr;
  memcpy(out, &packet, sizeof(packet));
  return static_cast<uint32_t>(sizeof(packet));
}

// Decoder FTB-done: sizeof(HfiMsgFbdUncompressedPlane0) + 4 = 104 bytes.
uint32_t BuildFillBufferDoneDecoder(uint8_t* out, uint32_t sid, uint32_t error,
                                    uint32_t output_tag, uint32_t buffer_addr,
                                    uint32_t width, uint32_t height,
                                    uint64_t timestamp, uint32_t filled_len) {
  memset(out, 0, 104u);
  HfiMsgFbdUncompressedPlane0 packet;
  memset(&packet, 0, sizeof(packet));
  packet.size = 104u;
  packet.packet_type = msg::kSessionFillBufferDone;
  packet.sid = sid;
  packet.stream_id = 0u;
  packet.error_type = error;
  packet.time_stamp_hi = static_cast<uint32_t>(timestamp >> 32);
  packet.time_stamp_lo = static_cast<uint32_t>(timestamp & 0xFFFFFFFFu);
  packet.flags = flags::kEndOfFrame | flags::kSyncFrame;
  packet.alloc_len = 1024u;
  packet.filled_len = filled_len;
  packet.frame_width = width;
  packet.frame_height = height;
  packet.output_tag = output_tag;
  packet.picture_type = picture::kIdr;
  packet.packet_buffer = buffer_addr;
  memcpy(out, &packet, sizeof(packet));
  return 104u;
}

// Encoder FTB-done: sizeof(HfiMsgFillBufferDoneCompressed) + 4 = 76 bytes.
uint32_t BuildFillBufferDoneEncoder(uint8_t* out, uint32_t sid, uint32_t error,
                                    uint32_t output_tag, uint32_t buffer_addr) {
  memset(out, 0, 76u);
  HfiMsgFillBufferDoneCompressed packet;
  memset(&packet, 0, sizeof(packet));
  packet.size = 76u;
  packet.packet_type = msg::kSessionFillBufferDone;
  packet.sid = sid;
  packet.error_type = error;
  packet.alloc_len = 4096u;
  packet.filled_len = 1000u;
  packet.output_tag = output_tag;
  packet.packet_buffer = buffer_addr;
  memcpy(out, &packet, sizeof(packet));
  return 76u;
}

// EVENT_NOTIFY with |prop_bytes| of property tail already written at out+24.
uint32_t BuildEventNotify(uint8_t* out, uint32_t sid, uint32_t event_id, uint32_t data1,
                          uint32_t data2, const uint8_t* properties,
                          uint32_t prop_bytes) {
  // sizeof(HfiMsgEventNotify) is 28 because of rg_ext_event_data[1], so an event with
  // no properties still carries four tail bytes.
  const uint32_t tail = (prop_bytes < 4u) ? 4u : prop_bytes;
  memset(out, 0, 24u + tail);
  uint32_t values[6] = {24u + tail, msg::kEventNotify, sid, event_id, data1, data2};
  memcpy(out, values, sizeof(values));
  if (properties != nullptr && prop_bytes != 0u) {
    memcpy(out + 24u, properties, prop_bytes);
  }
  return 24u + tail;
}

// Image-version reply: [size][type][num=1][prop_id][size][128 bytes of string].
uint32_t BuildImageVersionInfo(uint8_t* out, const char* version) {
  memset(out, 0, 16u + 4u + 128u);
  uint32_t head[4] = {16u + 4u + 128u, msg::kSysPropertyInfo, 1u, prop::kSysImageVersion};
  memcpy(out, head, sizeof(head));
  uint32_t string_size = 128u;
  memcpy(out + 16u, &string_size, sizeof(string_size));
  uint32_t length = 0;
  while (version[length] != '\0' && length < 128u) {
    out[20u + length] = static_cast<uint8_t>(version[length]);
    length += 1u;
  }
  return 16u + 4u + 128u;
}

// ---------------------------------------------------------------------------
// Static storage: .bss only, so the test binary itself has no static ctor.
// ---------------------------------------------------------------------------

constexpr uint32_t kQueueWords = 256u;          // 1 KiB per queue
constexpr uint64_t kDeviceBase = 0x10000000ull;
constexpr uint32_t kFakeSid = 0x0000BEEFu;

alignas(8) uint8_t g_queue_memory[8192];
uint8_t g_packet[512];
uint8_t g_response[512];
uint8_t g_second[512];

// ===========================================================================
// 1. Constants and layout
// ===========================================================================

void TestLayoutConstants() {
  // vidc_hfi_helper.h / vidc_hfi.h arithmetic, transcribed.
  CHECK(cmd::kSysInit == 0x00010001u);
  CHECK(cmd::kSysSessionInit == 0x00010007u);
  CHECK(cmd::kSessionSetProperty == 0x00011001u);
  CHECK(cmd::kSessionStart == 0x00211002u);
  CHECK(cmd::kSessionEmptyBuffer == 0x00211004u);
  CHECK(cmd::kSessionFillBuffer == 0x00211005u);
  CHECK(msg::kSysInitDone == 0x00020001u);
  CHECK(msg::kEventNotify == 0x00021001u);
  CHECK(msg::kSessionFillBufferDone == 0x00221008u);
  CHECK(prop::kParamFrameSize == 0x00001001u);
  CHECK(prop::kParamUncompressedFormatSelect == 0x00001003u);
  CHECK(prop::kParamBufferCountActual == 0x00201001u);
  CHECK(prop::kParamBufferSizeMinimum == 0x0020100Cu);
  CHECK(prop::kParamVdecOutputOrder == 0x01203005u);
  CHECK(prop::kParamVdecDpbCounts == 0x0120300Eu);
  CHECK(prop::kConfigVdecEntropy == 0x01204004u);
  CHECK(codec::kH264 == 0x2u);
  CHECK(codec::kHevc == 0x2000u);
  CHECK(domain::kDecoder == 0x2u);
  CHECK(flush::kOutput == 0x01000002u);
  CHECK(outputorder::kDecode == 0x01000002u);
  CHECK(event::kSessionSequenceChanged == 0x01000003u);
  CHECK(hfierr::IsSuccess(hfierr::kNone));
  CHECK(hfierr::IsSuccess(hfierr::kSessionSameStateOperation));
  CHECK(!hfierr::IsSuccess(hfierr::kSessionFatal));

  // Queue geometry from hfi_common.h.
  CHECK(kQueueTableBytes == 456u);
  CHECK(kQueueSizeBytes == 819200u);
  CHECK(kQueueSizeWords == 204800u);
  CHECK(kQueueTotalBytes == 2458056u);
  CHECK(kSharedQSizeBytes == 3145728u);
  CHECK(kUcRegionSize == 3145728u);
  CHECK(sizeof(HfiQueueTableHeader) == 288u);
  CHECK(sizeof(HfiQueueHeader) == 56u);
  CHECK(Iris2QueueTable::QueueAreaOffset() == 4096u);
  CHECK(Iris2QueueTable::RequiredBytes(256u) == 4096u + 3u * 1024u);
  CHECK(Iris2QueueTable::RequiredBytes(kQueueSizeWords + 1u) == 0u);
}

// ===========================================================================
// 2. System command encoding
// ===========================================================================

void TestEncodeSysCommands() {
  memset(g_packet, 0xAA, sizeof(g_packet));

  int32_t written = EncodeSysInit(g_packet, sizeof(g_packet));
  CHECK(written == 12);
  CHECK(GetU32(g_packet, 0) == 12u);
  CHECK(GetU32(g_packet, 4) == cmd::kSysInit);
  CHECK(GetU32(g_packet, 8) == kHfiArchOx);

  // Short buffer must be refused and must not touch the buffer.
  uint8_t scratch[32];
  memset(scratch, 0x5A, sizeof(scratch));
  CHECK(EncodeSysInit(scratch, 8) == kHfiErrNoSpace);
  CHECK(scratch[0] == 0x5A);
  CHECK(EncodeSysInit(nullptr, 64) == kHfiErrInvalid);

  written = EncodeSysImageVersion(g_packet, sizeof(g_packet));
  CHECK(written == 16);
  CHECK(GetU32(g_packet, 0) == 16u);
  CHECK(GetU32(g_packet, 4) == cmd::kSysGetProperty);
  CHECK(GetU32(g_packet, 8) == 1u);
  CHECK(GetU32(g_packet, 12) == prop::kSysImageVersion);

  written = EncodeSysPcPrep(g_packet, sizeof(g_packet));
  CHECK(written == 8);
  CHECK(GetU32(g_packet, 0) == 8u);
  CHECK(GetU32(g_packet, 4) == cmd::kSysPcPrep);
}

// ===========================================================================
// 3. Session lifecycle encoding
// ===========================================================================

void TestEncodeSessionCommands() {
  int32_t written =
      EncodeSessionInitDecode(g_packet, sizeof(g_packet), kFakeSid, codec::kH264);
  CHECK(written == 20);
  CHECK(GetU32(g_packet, 0) == 20u);
  CHECK(GetU32(g_packet, 4) == cmd::kSysSessionInit);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == domain::kDecoder);
  CHECK(GetU32(g_packet, 16) == codec::kH264);

  CHECK(EncodeSessionInitDecode(g_packet, sizeof(g_packet), kFakeSid, codec::kHevc) == 20);
  CHECK(GetU32(g_packet, 16) == codec::kHevc);
  // A zero codec is what hfi_packetization.c rejects.
  CHECK(EncodeSessionInitDecode(g_packet, sizeof(g_packet), kFakeSid, 0u) ==
        kHfiErrBadValue);
  CHECK(EncodeSessionInit(g_packet, sizeof(g_packet), kFakeSid, 0xDEADu, codec::kH264) ==
        kHfiErrUnsupported);

  const uint32_t cases[][2] = {
      {cmd::kSessionLoadResources, 0x00211001u},
      {cmd::kSessionStart, 0x00211002u},
      {cmd::kSessionStop, 0x00211003u},
      {cmd::kSessionReleaseResources, 0x0021100Cu},
      {cmd::kSysSessionEnd, 0x00010008u},
  };
  for (const auto& item : cases) {
    const int32_t size = EncodeSessionCmd(g_packet, sizeof(g_packet), kFakeSid, item[0]);
    CHECK(size == 12);
    CHECK(GetU32(g_packet, 4) == item[1]);
    CHECK(GetU32(g_packet, 8) == kFakeSid);
  }
  CHECK(EncodeSessionCmd(g_packet, sizeof(g_packet), kFakeSid, 0x1234u) ==
        kHfiErrUnsupported);

  CHECK(EncodeSessionLoadResources(g_packet, sizeof(g_packet), kFakeSid) == 12);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionLoadResources);
  CHECK(EncodeSessionStart(g_packet, sizeof(g_packet), kFakeSid) == 12);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionStart);
  CHECK(EncodeSessionStop(g_packet, sizeof(g_packet), kFakeSid) == 12);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionStop);
  CHECK(EncodeSessionReleaseResources(g_packet, sizeof(g_packet), kFakeSid) == 12);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionReleaseResources);
  CHECK(EncodeSessionEnd(g_packet, sizeof(g_packet), kFakeSid) == 12);
  CHECK(GetU32(g_packet, 4) == cmd::kSysSessionEnd);

  written = EncodeSessionFlush(g_packet, sizeof(g_packet), kFakeSid, flush::kOutput);
  CHECK(written == 16);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionFlush);
  CHECK(GetU32(g_packet, 12) == flush::kOutput);
  CHECK(EncodeSessionFlush(g_packet, sizeof(g_packet), kFakeSid, flush::kInput) == 16);
  CHECK(EncodeSessionFlush(g_packet, sizeof(g_packet), kFakeSid, flush::kAll) == 16);
  CHECK(EncodeSessionFlush(g_packet, sizeof(g_packet), kFakeSid, 0x99u) ==
        kHfiErrUnsupported);
}

// ===========================================================================
// 4. Property encoding
// ===========================================================================

void TestEncodeProperties() {
  // Every property packet has the same prologue: 16 bytes of header + property id.
  int32_t written =
      EncodeSetFrameSize(g_packet, sizeof(g_packet), kFakeSid, buffer::kOutput, 1920u, 1080u);
  CHECK(written == 32);
  CHECK(GetU32(g_packet, 0) == 32u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);
  CHECK(GetU32(g_packet, 16) == prop::kParamFrameSize);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == 1920u);
  CHECK(GetU32(g_packet, 28) == 1080u);

  written = EncodeSetUncompressedFormat(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput2, color::kNv12Linear);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kParamUncompressedFormatSelect);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 24) == color::kNv12);  // linear NV12 == plain NV12 value

  written = EncodeSetBufferCountActual(g_packet, sizeof(g_packet), kFakeSid,
                                       buffer::kOutput, 8u, 4u);
  CHECK(written == 32);
  CHECK(GetU32(g_packet, 16) == prop::kParamBufferCountActual);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == 8u);
  CHECK(GetU32(g_packet, 28) == 4u);

  written = EncodeSetBufferSizeMinimum(g_packet, sizeof(g_packet), kFakeSid,
                                       buffer::kOutput, 0x300000u);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kParamBufferSizeMinimum);
  CHECK(GetU32(g_packet, 24) == 0x300000u);

  written = EncodeSetOutputOrder(g_packet, sizeof(g_packet), kFakeSid, outputorder::kDecode);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kParamVdecOutputOrder);
  CHECK(GetU32(g_packet, 20) == outputorder::kDecode);
  CHECK(EncodeSetOutputOrder(g_packet, sizeof(g_packet), kFakeSid, 7u) ==
        kHfiErrUnsupported);

  written = EncodeSetWorkMode(g_packet, sizeof(g_packet), kFakeSid, workmode::k1);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kParamWorkMode);

  written = EncodeSetProfileLevel(g_packet, sizeof(g_packet), kFakeSid,
                                  h264profile::kHigh, h264level::k41);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kParamProfileLevelCurrent);
  CHECK(GetU32(g_packet, 20) == h264profile::kHigh);
  CHECK(GetU32(g_packet, 24) == h264level::k41);

  written = EncodeSetEntropyMode(g_packet, sizeof(g_packet), kFakeSid, 0x2u);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kConfigVdecEntropy);

  written = EncodeSetFrameRate(g_packet, sizeof(g_packet), kFakeSid, buffer::kOutput, 30u);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kConfigFrameRate);

  written = EncodeGetBufferRequirements(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(written == 20);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionGetProperty);
  CHECK(GetU32(g_packet, 16) == prop::kConfigBufferRequirements);

  // Raw setter: a 4-byte payload is accepted, a non-word payload is not.
  const uint32_t value = 42u;
  CHECK(EncodeSessionSetProperty(g_packet, sizeof(g_packet), kFakeSid, 0x1234u, &value,
                                 4u) == 24);
  CHECK(EncodeSessionSetProperty(g_packet, sizeof(g_packet), kFakeSid, 0x1234u, &value,
                                 6u) == kHfiErrBadValue);
  CHECK(EncodeSessionSetProperty(g_packet, sizeof(g_packet), kFakeSid, 0x1234u, nullptr,
                                 4u) == kHfiErrInvalid);
}

// ===========================================================================
// 5. Buffer commands
// ===========================================================================

void TestEncodeBufferCommands() {
  // Input buffers: plain u32 device addresses, 32 + 4n bytes.
  const uint32_t input_addrs[3] = {0x1000u, 0x2000u, 0x3000u};
  int32_t written = EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                            buffer::kInput, 0x800u, 0u, 3u, input_addrs,
                                            nullptr);
  CHECK(written == 32 + 12);
  CHECK(GetU32(g_packet, 0) == static_cast<uint32_t>(written));
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetBuffers);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == buffer::kInput);
  CHECK(GetU32(g_packet, 16) == 0x800u);   // buffer_size
  CHECK(GetU32(g_packet, 20) == 0u);       // extra_data_size
  CHECK(GetU32(g_packet, 24) == 0x800u);   // min_buffer_size
  CHECK(GetU32(g_packet, 28) == 3u);       // num_buffers
  CHECK(GetU32(g_packet, 32) == 0x1000u);
  CHECK(GetU32(g_packet, 36) == 0x2000u);
  CHECK(GetU32(g_packet, 40) == 0x3000u);

  // Output buffers: (address, extradata) pairs, 32 + 8n bytes.
  const uint32_t output_addrs[2] = {0x4000u, 0x5000u};
  const uint32_t extradata_addrs[2] = {0x4400u, 0x5400u};
  written = EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid, buffer::kOutput2,
                                    0x300000u, 0x1000u, 2u, output_addrs, extradata_addrs);
  CHECK(written == 32 + 16);
  CHECK(GetU32(g_packet, 12) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 20) == 0x1000u);  // extra_data_size
  CHECK(GetU32(g_packet, 28) == 2u);
  CHECK(GetU32(g_packet, 32) == 0x4000u);
  CHECK(GetU32(g_packet, 36) == 0x4400u);
  CHECK(GetU32(g_packet, 40) == 0x5000u);
  CHECK(GetU32(g_packet, 44) == 0x5400u);

  CHECK(EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid, buffer::kInput, 0x800u,
                                0u, 0u, input_addrs, nullptr) == kHfiErrBadValue);
  CHECK(EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid, buffer::kInput, 0x800u,
                                0u, 3u, nullptr, nullptr) == kHfiErrInvalid);
  CHECK(EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid, 0u, 0x800u, 0u, 3u,
                                input_addrs, nullptr) == kHfiErrBadValue);

  // ETB.
  FrameBufferParams etb;
  etb.timestamp = 0x1122334455667788ull;
  etb.flags = flags::kCodecConfig | flags::kEndOfFrame;
  etb.offset = 0u;
  etb.alloc_len = 0x400u;
  etb.filled_len = 0x300u;
  etb.input_tag = 0xCAFEu;
  etb.packet_buffer = 0x9000u;
  etb.extra_data_buffer = 0x9800u;
  written = EncodeSessionEmptyBuffer(g_packet, sizeof(g_packet), kFakeSid, etb);
  CHECK(written == 60);
  CHECK(GetU32(g_packet, 0) == 60u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionEmptyBuffer);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 0x11223344u);  // timestamp high word first
  CHECK(GetU32(g_packet, 16) == 0x55667788u);
  CHECK(GetU32(g_packet, 20) == (flags::kCodecConfig | flags::kEndOfFrame));
  CHECK(GetU32(g_packet, 24) == 0u);  // mark_target
  CHECK(GetU32(g_packet, 28) == 0u);  // mark_data
  CHECK(GetU32(g_packet, 32) == 0u);  // offset
  CHECK(GetU32(g_packet, 36) == 0x400u);
  CHECK(GetU32(g_packet, 40) == 0x300u);
  CHECK(GetU32(g_packet, 44) == 0xCAFEu);
  CHECK(GetU32(g_packet, 48) == 0x9000u);
  CHECK(GetU32(g_packet, 52) == 0x9800u);

  FrameBufferParams bad_etb = etb;
  bad_etb.packet_buffer = 0u;
  CHECK(EncodeSessionEmptyBuffer(g_packet, sizeof(g_packet), kFakeSid, bad_etb) ==
        kHfiErrBadValue);

  // FTB.
  FillBufferParams ftb;
  ftb.stream_id = 1u;
  ftb.offset = 0u;
  ftb.alloc_len = 0x300000u;
  ftb.filled_len = 0u;
  ftb.output_tag = 0x1234u;
  ftb.packet_buffer = 0xA000u;
  ftb.extra_data_buffer = 0xA800u;
  ftb.extra_data_size = 0x1000u;
  written = EncodeSessionFillBuffer(g_packet, sizeof(g_packet), kFakeSid, ftb);
  CHECK(written == 44);
  CHECK(GetU32(g_packet, 0) == 44u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionFillBuffer);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);          // stream_id
  CHECK(GetU32(g_packet, 28) == 0x1234u);     // output_tag
  CHECK(GetU32(g_packet, 32) == 0xA000u);     // packet_buffer
  CHECK(GetU32(g_packet, 36) == 0xA800u);     // extra_data_buffer
  CHECK(GetU32(g_packet, 40) == 0x1000u);     // rgData[0] = extradata size

  FillBufferParams bad_ftb = ftb;
  bad_ftb.stream_id = 2u;
  CHECK(EncodeSessionFillBuffer(g_packet, sizeof(g_packet), kFakeSid, bad_ftb) ==
        kHfiErrUnsupported);
}

// ===========================================================================
// 6. Response parsing: system
// ===========================================================================

void TestParseSystemResponses() {
  HfiResponse response;
  memset(&response, 0, sizeof(response));

  uint32_t length = BuildSysInitDone(g_response, hfierr::kNone, 0u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysInitDone);
  CHECK(response.packet_type == msg::kSysInitDone);
  CHECK(response.size == 20u);
  CHECK(response.error == hfierr::kNone);

  // Error propagation.
  length = BuildSysInitDone(g_response, hfierr::kSysFatal, 0u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.error == hfierr::kSysFatal);
  CHECK(!hfierr::IsSuccess(response.error));

  // Session init done, including its session id.
  length = BuildSessionInitDone(g_response, kFakeSid, hfierr::kNone);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysSessionInitDone);
  CHECK(response.sid == kFakeSid);

  // Session end done shares the cmd-done shape.
  length = BuildSessionCmdDone(g_response, msg::kSysSessionEndDone, kFakeSid,
                               hfierr::kSessionIncorrectStateOperation);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysSessionEndDone);
  CHECK(response.error == hfierr::kSessionIncorrectStateOperation);

  // Image version.
  length = BuildImageVersionInfo(g_response, "IRIS2-KONA-TEST");
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysPropertyInfo);
  CHECK(response.num_properties == 1u);
  char version[160];
  const int32_t version_length = ParseImageVersion(response, version, sizeof(version));
  CHECK(version_length == 128);
  CHECK(strncmp(version, "IRIS2-KONA-TEST", 15) == 0);
  // A small destination is truncated, never overrun.
  char small[8];
  CHECK(ParseImageVersion(response, small, sizeof(small)) == 7);
  CHECK(small[7] == '\0');

  // Unknown packet type.
  uint32_t unknown[2] = {8u, 0x00DEAD00u};
  CHECK(ParseResponse(reinterpret_cast<const uint8_t*>(unknown), 8u, &response) ==
        kHfiErrUnsupported);
  CHECK(response.kind == HfiResponseKind::kUnknown);

  // Truncated header.
  CHECK(ParseResponse(g_response, 4u, &response) == kHfiErrTruncated);

  // size word larger than the bytes provided.
  length = BuildSysInitDone(g_response, hfierr::kNone, 0u);
  CHECK(ParseResponse(g_response, length - 4u, &response) == kHfiErrTruncated);

  // Real SM8250-AC Venus firmware can emit non-4-aligned size (e.g. 22 -> 20 B / 5 words).
  length = BuildSysInitDone(g_response, hfierr::kNone, 0u);
  g_response[0] = 22u;
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.size == 20u);

  // size word below the minimum packet size.
  g_response[0] = 4u;
  CHECK(ParseResponse(g_response, length, &response) == kHfiErrBadPacket);

  // System property info that carries no properties at all.
  uint32_t empty_info[4] = {16u, msg::kSysPropertyInfo, 0u, 0u};
  CHECK(ParseResponse(reinterpret_cast<const uint8_t*>(empty_info), 16u, &response) ==
        kHfiOk);
  CHECK(ParseImageVersion(response, version, sizeof(version)) == kHfiErrBadValue);

  // A version reply whose string is shorter than the 128 bytes the FW contract wants.
  length = BuildImageVersionInfo(g_response, "SHORT");
  g_response[0] = 32u;  // size = 32: header + prop id + string_size + 12 bytes
  CHECK(ParseResponse(g_response, 32u, &response) == kHfiOk);
  CHECK(ParseImageVersion(response, version, sizeof(version)) == kHfiErrTruncated);

  // A reply whose property id is not HFI_PROPERTY_SYS_IMAGE_VERSION.
  length = BuildImageVersionInfo(g_response, "IRIS2-KONA-TEST");
  uint32_t wrong_prop = prop::kSysDebugConfig;
  memcpy(g_response + 12u, &wrong_prop, sizeof(wrong_prop));
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(ParseImageVersion(response, version, sizeof(version)) == kHfiErrUnsupported);
}

// ===========================================================================
// 7. Response parsing: session
// ===========================================================================

void TestParseSessionResponses() {
  HfiResponse response;

  const uint32_t done_types[] = {
      msg::kSessionLoadResourcesDone, msg::kSessionStartDone,
      msg::kSessionStopDone,          msg::kSessionSuspendDone,
      msg::kSessionResumeDone,        msg::kSessionReleaseResourcesDone,
  };
  const HfiResponseKind expected[] = {
      HfiResponseKind::kSessionLoadResourcesDone,
      HfiResponseKind::kSessionStartDone,
      HfiResponseKind::kSessionStopDone,
      HfiResponseKind::kSessionSuspendDone,
      HfiResponseKind::kSessionResumeDone,
      HfiResponseKind::kSessionReleaseResourcesDone,
  };
  for (uint32_t i = 0; i < 6u; ++i) {
    const uint32_t length =
        BuildSessionCmdDone(g_response, done_types[i], kFakeSid, hfierr::kNone);
    CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
    CHECK(response.kind == expected[i]);
    CHECK(response.sid == kFakeSid);
    CHECK(response.error == 0u);
  }

  // Flush done, valid and invalid flush types.
  uint32_t length = BuildFlushDone(g_response, kFakeSid, hfierr::kNone, flush::kOutput);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionFlushDone);
  CHECK(response.flush_type == flush::kOutput);
  length = BuildFlushDone(g_response, kFakeSid, hfierr::kNone, 0x33u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiErrBadValue);

  // ETB done.
  length = BuildEmptyBufferDone(g_response, kFakeSid, hfierr::kNone, 0xBEEFu, 0x9000u, 0x300u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionEmptyBufferDone);
  CHECK(response.buffer.input_tag == 0xBEEFu);
  CHECK(response.buffer.packet_buffer == 0x9000u);
  CHECK(response.buffer.filled_len == 0x300u);

  // Decoder FTB done.
  length = BuildFillBufferDoneDecoder(g_response, kFakeSid, hfierr::kNone, 0x77u, 0xA000u,
                                      1920u, 1080u, 0x1122334455667788ull, 0x500u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionFillBufferDone);
  CHECK(response.buffer.output_tag == 0x77u);
  CHECK(response.buffer.packet_buffer == 0xA000u);
  CHECK(response.buffer.frame_width == 1920u);
  CHECK(response.buffer.frame_height == 1080u);
  CHECK(response.buffer.timestamp == 0x1122334455667788ull);
  CHECK(response.buffer.filled_len == 0x500u);
  CHECK(response.buffer.picture_type == picture::kIdr);
  CHECK((response.buffer.flags & flags::kEndOfFrame) != 0u);

  // Encoder FTB done (same message id, shorter packet).
  length = BuildFillBufferDoneEncoder(g_response, kFakeSid, hfierr::kNone, 0x88u, 0xB000u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionFillBufferDone);
  CHECK(response.buffer.output_tag == 0x88u);
  CHECK(response.buffer.packet_buffer == 0xB000u);

  // A packet shorter than either shape is truncated, not misparsed.
  length = BuildFillBufferDoneEncoder(g_response, kFakeSid, hfierr::kNone, 0x88u, 0xB000u);
  g_response[0] = 72u;  // claims fewer bytes than the encoder shape needs
  CHECK(ParseResponse(g_response, 72u, &response) == kHfiErrTruncated);

  // Session error carried by an FTB done.
  length = BuildFillBufferDoneDecoder(g_response, kFakeSid, hfierr::kSessionStreamCorrupt,
                                      0x77u, 0xA000u, 16u, 16u, 0u, 0u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.error == hfierr::kSessionStreamCorrupt);
}

// ===========================================================================
// 8. Events
// ===========================================================================

void TestParseEvents() {
  HfiResponse response;

  // SYS_ERROR.
  uint32_t length = BuildEventNotify(g_response, 0u, event::kSysError, hfierr::kSysFatal, 0u,
                                     nullptr, 0u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kEventNotify);
  CHECK(response.event.kind == HfiEventKind::kSysError);
  CHECK(response.event.event_data1 == hfierr::kSysFatal);

  // SESSION_ERROR.
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionError,
                            hfierr::kSessionFatal, 0u, nullptr, 0u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.event.kind == HfiEventKind::kSessionError);

  // Sequence changed with one FRAME_SIZE property and one DPB_COUNTS property.
  uint8_t properties[64];
  memset(properties, 0, sizeof(properties));
  uint32_t offset = 0u;
  {
    uint32_t head[4] = {prop::kParamFrameSize, buffer::kOutput, 3840u, 2160u};
    memcpy(properties + offset, head, sizeof(head));
    offset += sizeof(head);
  }
  {
    uint32_t dpb[6] = {prop::kParamVdecDpbCounts, 16u, 12u, 4u, 2u, 1u};
    memcpy(properties + offset, dpb, sizeof(dpb));
    offset += sizeof(dpb);
  }
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionSequenceChanged,
                            eventdata::kSequenceChangedSufficient, 2u, properties, offset);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.event.kind == HfiEventKind::kSequenceChangedSufficient);
  CHECK(response.num_properties == 2u);
  HfiSequenceChanged changed;
  int32_t parsed = ParseSequenceChanged(response.properties, response.properties_len,
                                        response.num_properties, &changed);
  CHECK(parsed == 2);
  CHECK(changed.width == 3840u);
  CHECK(changed.height == 2160u);
  CHECK(changed.dpb_max_dpb_count == 16u);
  CHECK(changed.dpb_max_reorder_frames == 2u);
  CHECK(changed.entries_parsed == 2u);
  CHECK(changed.entries_unknown == 0u);

  // Insufficient-resources variant.
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionSequenceChanged,
                            eventdata::kSequenceChangedInsufficient, 1u, properties, 16u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(response.event.kind == HfiEventKind::kSequenceChangedInsufficient);

  // Unknown property id: the walk stops instead of guessing a payload width.
  uint32_t unknown_property[2] = {0x00ABCDEFu, 0u};
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionSequenceChanged,
                            eventdata::kSequenceChangedSufficient, 1u,
                            reinterpret_cast<const uint8_t*>(unknown_property), 8u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  parsed = ParseSequenceChanged(response.properties, response.properties_len,
                                response.num_properties, &changed);
  CHECK(parsed == 0);
  CHECK(changed.entries_unknown == 1u);

  // Event property tail shorter than the property claims.
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionSequenceChanged,
                            eventdata::kSequenceChangedSufficient, 1u, properties, 8u);
  CHECK(ParseResponse(g_response, length, &response) == kHfiOk);
  CHECK(ParseSequenceChanged(response.properties, response.properties_len,
                             response.num_properties, &changed) == kHfiErrTruncated);

  // Event notify shorter than its fixed part.
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionError, 0u, 0u, nullptr, 0u);
  CHECK(ParseResponse(g_response, length - 8u, &response) == kHfiErrTruncated);
}

// ===========================================================================
// 9. The parser must never read past the buffer it was given
// ===========================================================================

void TestParseNeverOverreads() {
  const uint32_t length = BuildFillBufferDoneDecoder(
      g_response, kFakeSid, hfierr::kNone, 0x1u, 0x2u, 64u, 64u, 0u, 0u);
  HfiResponse response;
  for (uint32_t limit = 0; limit < length; ++limit) {
    const int32_t status = ParseResponse(g_response, limit, &response);
    // Whatever the parser reports, a success may only claim bytes it was given.
    if (status == kHfiOk) {
      CHECK(response.size <= limit);
    } else {
      CHECK(status < 0);
    }
  }

  // Same sweep over an event notify carrying properties.
  uint8_t properties[16];
  memset(properties, 0, sizeof(properties));
  uint32_t head[4] = {prop::kParamFrameSize, buffer::kOutput, 1280u, 720u};
  memcpy(properties, head, sizeof(head));
  const uint32_t event_length = BuildEventNotify(
      g_response, kFakeSid, event::kSessionSequenceChanged,
      eventdata::kSequenceChangedSufficient, 1u, properties, sizeof(head));
  for (uint32_t limit = 0; limit < event_length; ++limit) {
    const int32_t status = ParseResponse(g_response, limit, &response);
    if (status == kHfiOk) {
      CHECK(response.size <= limit);
    } else {
      CHECK(status < 0);
    }
  }
}

// ===========================================================================
// 10. Queue: initialisation
// ===========================================================================

void TestQueueInit() {
  Iris2QueueTable table;
  CHECK(!table.ready());
  CHECK(table.Table() == nullptr);
  CHECK(table.WriteCommand(g_packet, 12u) == kHfiErrNotReady);

  memset(g_queue_memory, 0, sizeof(g_queue_memory));
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), kQueueWords, kDeviceBase) ==
        kHfiOk);
  CHECK(table.ready());

  const HfiQueueTableHeader* header = table.Table();
  CHECK(header != nullptr);
  CHECK(header->qtbl_version == 0u);
  CHECK(header->qtbl_size == kQueueTableBytes);
  CHECK(header->qtbl_qhdr0_offset == sizeof(HfiQueueTableHeader));
  CHECK(header->qtbl_qhdr_size == sizeof(HfiQueueHeader));
  CHECK(header->qtbl_num_q == 3u);
  CHECK(header->qtbl_num_active_q == 3u);
  CHECK(header->device_addr == kDeviceBase);
  CHECK(header->name[0] == 'u');

  for (uint32_t q = 0; q < kNumQueues; ++q) {
    const HfiQueueHeader* queue = table.Header(q);
    CHECK(queue != nullptr);
    CHECK(queue->qhdr_status == 1u);
    CHECK(queue->qhdr_q_size == kQueueWords);
    CHECK((queue->qhdr_type & kQhdrMaskQIdType) == q);
    CHECK((queue->qhdr_type & kQhdrMaskRxType) == 0x010000u);
    CHECK(queue->qhdr_read_idx == 0u);
    CHECK(queue->qhdr_write_idx == 0u);
    CHECK(queue->qhdr_start_addr ==
          static_cast<uint32_t>(kDeviceBase + Iris2QueueTable::QueueAreaOffset() +
                                q * kQueueWords * 4u));
    CHECK(table.QueueDeviceAddress(q) ==
          kDeviceBase + Iris2QueueTable::QueueAreaOffset() + q * kQueueWords * 4u);
  }
  // The debug queue must not ask for an interrupt; the other two do.
  CHECK(table.Header(kCmdQIndex)->qhdr_rx_req == 1u);
  CHECK(table.Header(kMsgQIndex)->qhdr_rx_req == 1u);
  CHECK(table.Header(kDbgQIndex)->qhdr_rx_req == 0u);
  CHECK(table.IsEmpty(kCmdQIndex));
  CHECK(table.FreeWords(kCmdQIndex) == kQueueWords - 1u);

  // Rejections.
  Iris2QueueTable fresh;
  CHECK(fresh.Init(nullptr, 1024u, kQueueWords, 0u) == kHfiErrInvalid);
  CHECK(fresh.Init(g_queue_memory, sizeof(g_queue_memory), 1u, 0u) == kHfiErrBadValue);
  CHECK(fresh.Init(g_queue_memory, 512u, kQueueWords, 0u) == kHfiErrNoSpace);
  CHECK(fresh.Init(g_queue_memory + 1, sizeof(g_queue_memory) - 1u, kQueueWords, 0u) ==
        kHfiErrBadValue);
  CHECK(!fresh.ready());
}

// ===========================================================================
// 11. Queue: single write / read
// ===========================================================================

void TestQueueSinglePacket() {
  Iris2QueueTable table;
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), kQueueWords, kDeviceBase) ==
        kHfiOk);

  const int32_t length = EncodeSysInit(g_packet, sizeof(g_packet));
  CHECK(length == 12);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(length)) == kHfiOk);
  CHECK(table.ReadIndex(kCmdQIndex) == 0u);
  CHECK(table.WriteIndex(kCmdQIndex) == 3u);  // 12 bytes == 3 words
  CHECK(!table.IsEmpty(kCmdQIndex));
  CHECK(table.FreeWords(kCmdQIndex) == kQueueWords - 4u);

  uint32_t received = 0u;
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiErrQueueEmpty);
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) == kHfiOk);
  CHECK(received == 12u);
  CHECK(memcmp(g_second, g_packet, 12u) == 0);
  CHECK(table.ReadIndex(kCmdQIndex) == 3u);
  CHECK(table.IsEmpty(kCmdQIndex));
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) ==
        kHfiErrQueueEmpty);

  // A length that disagrees with the packet's size word is refused.
  CHECK(table.WriteCommand(g_packet, 8u) == kHfiErrBadPacket);
  // A length that is not word aligned is refused.
  CHECK(table.WriteCommand(g_packet, 13u) == kHfiErrBadValue);
  // Too short for any HFI packet.
  CHECK(table.WriteCommand(g_packet, 4u) == kHfiErrBadValue);
  // Capacity smaller than the queued packet is reported, not overrun.
  CHECK(table.WriteCommand(g_packet, 12u) == kHfiOk);
  CHECK(table.ReadQueue(kCmdQIndex, g_second, 8u, &received) == kHfiErrNoSpace);
  CHECK(table.ReadIndex(kCmdQIndex) == 3u);  // nothing consumed
}

// ===========================================================================
// 12. Queue: wrap-around
// ===========================================================================

void TestQueueWrap() {
  Iris2QueueTable table;
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), kQueueWords, kDeviceBase) ==
        kHfiOk);

  // Fill with 16-byte packets until the ring is nearly full, then keep going until
  // the next write has to straddle the end of the ring.
  uint8_t packet[60];
  memset(packet, 0, sizeof(packet));
  uint32_t count = 0u;
  for (;;) {
    const uint32_t size = 16u;
        uint32_t values[4] = {size, 0x00030000u + count, 0xAAAAu, count};
    memcpy(packet, values, sizeof(values));
    const int32_t status = table.WriteCommand(packet, size);
    if (status == kHfiErrQueueFull) break;
    CHECK(status == kHfiOk);
    count += 1u;
    if (count > kQueueWords) break;  // guard against a runaway loop
  }
  CHECK(count == (kQueueWords / 4u) - 1u);  // 256/4 - 1 = 63 packets of 4 words
  CHECK(table.WriteIndex(kCmdQIndex) == ((kQueueWords / 4u) - 1u) * 4u);
  // Three words are still free (a 12-byte packet would fit), but not the four a
  // 16-byte packet needs - that is what the guard word buys.
  CHECK(table.FreeWords(kCmdQIndex) == 3u);

  // Consume two so there is room for a packet that must wrap.
  uint32_t received = 0u;
  for (uint32_t i = 0; i < 2u; ++i) {
    CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) == kHfiOk);
    CHECK(received == 16u);
    CHECK(GetU32(g_second, 12) == i);
  }
  CHECK(table.ReadIndex(kCmdQIndex) == 8u);

  // A 32-byte packet now crosses the ring end (index 252 -> 252+8 = 260 -> 4).
  uint32_t wrapped[8] = {32u, 0x00FACADEu, 1u, 2u, 3u, 4u, 5u, 6u};
  CHECK(table.WriteCommand(wrapped, 32u) == kHfiOk);
  CHECK(table.WriteIndex(kCmdQIndex) == 4u);  // wrapped past the end

  // Read everything back: the straddling packet must come out byte-exact.
  bool saw_wrapped = false;
  for (;;) {
    const int32_t status = table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received);
    if (status == kHfiErrQueueEmpty) break;
    CHECK(status == kHfiOk);
    if (GetU32(g_second, 4) == 0x00FACADEu) {
      saw_wrapped = true;
      CHECK(received == 32u);
      CHECK(memcmp(g_second, wrapped, 32u) == 0);
    }
  }
  CHECK(saw_wrapped);
  CHECK(table.ReadIndex(kCmdQIndex) == 4u);
  CHECK(table.IsEmpty(kCmdQIndex));
}

// ===========================================================================
// 13. Queue: full rejection and recovery
// ===========================================================================

void TestQueueFull() {
  Iris2QueueTable table;
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), kQueueWords, kDeviceBase) ==
        kHfiOk);

  uint8_t packet[8] = {8u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};  // 8 bytes = 2 words
  uint32_t accepted = 0u;
  for (;;) {
    const int32_t status = table.WriteCommand(packet, 8u);
    if (status == kHfiErrQueueFull) break;
    CHECK(status == kHfiOk);
    accepted += 1u;
    if (accepted > kQueueWords) break;
  }
  // 256 words, 2 words per packet, one word held back: 127 packets fit.
  CHECK(accepted == (kQueueWords / 2u) - 1u);
  CHECK(table.Header(kCmdQIndex)->qhdr_tx_req == 1u);
  CHECK(table.FreeWords(kCmdQIndex) == 1u);

  // One read frees exactly one packet's worth of room.
  uint32_t received = 0u;
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) == kHfiOk);
  CHECK(table.WriteCommand(packet, 8u) == kHfiOk);
}

// ===========================================================================
// 14. Queue: corrupt state must be rejected, not dereferenced
// ===========================================================================

void TestQueueDefence() {
  Iris2QueueTable table;
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), kQueueWords, kDeviceBase) ==
        kHfiOk);

  // Direct access to the ring so the test can corrupt it the way a buggy firmware
  // would.  Queue 0 starts at QueueAreaOffset().
  uint8_t* cmdq = g_queue_memory + Iris2QueueTable::QueueAreaOffset();
  HfiQueueHeader* header =
      reinterpret_cast<HfiQueueHeader*>(g_queue_memory + sizeof(HfiQueueTableHeader));
  uint32_t received = 0u;

  // Out-of-range write cursor.
  header->qhdr_write_idx = kQueueWords;
  CHECK(table.Validate(kCmdQIndex) == kHfiErrBadIndex);
  CHECK(table.WriteCommand(g_packet, 12u) == kHfiErrBadIndex);
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) ==
        kHfiErrBadIndex);
  header->qhdr_write_idx = 0u;

  // Out-of-range read cursor.
  header->qhdr_read_idx = kQueueWords + 7u;
  CHECK(table.Validate(kCmdQIndex) == kHfiErrBadIndex);
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) ==
        kHfiErrBadIndex);
  header->qhdr_read_idx = 0u;
  CHECK(table.Validate(kCmdQIndex) == kHfiOk);

  // A zero size word at the head of the ring is corruption, not an empty packet.
  memset(cmdq, 0, 64u);
  header->qhdr_write_idx = 8u;
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) ==
        kHfiErrBadPacket);
  CHECK(table.ReadIndex(kCmdQIndex) == 0u);  // the ring is left untouched

  // Real Venus firmware non-word-aligned size (13 -> 13 >> 2 = 3 words = 12 bytes).
  uint32_t bad_size = 13u;
  memcpy(cmdq, &bad_size, sizeof(bad_size));
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) == kHfiOk);
  CHECK(received == 12u);
  CHECK(table.ReadIndex(kCmdQIndex) == 3u);
  header->qhdr_read_idx = 0u;

  // A size word below the minimum packet size.
  bad_size = 4u;
  memcpy(cmdq, &bad_size, sizeof(bad_size));
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) ==
        kHfiErrBadPacket);

  // A size word larger than the caller's buffer: reported, never copied.
  bad_size = kQueueWords * 4u + 4u;
  memcpy(cmdq, &bad_size, sizeof(bad_size));
  CHECK(table.ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) ==
        kHfiErrNoSpace);

  // A size word larger than the whole ring, with a buffer big enough to expose it.
  uint8_t large[2048];
  CHECK(table.ReadQueue(kCmdQIndex, large, sizeof(large), &received) == kHfiErrBadPacket);

  // Unknown queue id.
  CHECK(table.ReadQueue(7u, g_second, sizeof(g_second), &received) == kHfiErrBadIndex);
  CHECK(table.WriteQueue(7u, g_packet, 12u) == kHfiErrBadIndex);
  CHECK(table.Header(9u) == nullptr);
}

// ===========================================================================
// 15. End to end: one H.264 decode session, CMDQ -> MSGQ
// ===========================================================================

// Simulate the firmware consuming one command: pop it from CMDQ and verify its id.
void ConsumeCommand(Iris2QueueTable* table, uint32_t expected_command) {
  uint32_t received = 0u;
  CHECK(table->ReadQueue(kCmdQIndex, g_second, sizeof(g_second), &received) == kHfiOk);
  CHECK(received >= 8u);
  CHECK(GetU32(g_second, 4) == expected_command);
  CHECK(GetU32(g_second, 0) == received);  // size word agrees with the ring payload
}

// Consume one command and publish its response on MSGQ.
void ServeCommand(Iris2QueueTable* table, uint32_t expected_command,
                  const uint8_t* response, uint32_t response_length) {
  ConsumeCommand(table, expected_command);
  CHECK(table->WriteQueue(kMsgQIndex, response, response_length) == kHfiOk);
}

void TestEndToEndH264Session() {
  Iris2QueueTable table;
  // A small ring so the session also exercises wrap-around on every queue.
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), 64u, kDeviceBase) == kHfiOk);

  HfiResponse response;
  uint32_t length = 0u;
  int32_t written = 0;

  // --- SYS_INIT / SYS_INIT_DONE -------------------------------------------
  written = EncodeSysInit(g_packet, sizeof(g_packet));
  CHECK(written == 12);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildSysInitDone(g_response, hfierr::kNone, 0u);
  ServeCommand(&table, cmd::kSysInit, g_response, length);
  uint32_t received = 0u;
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysInitDone);
  CHECK(response.error == hfierr::kNone);

  // --- SYS_GET_PROPERTY (image version) + SESSION_INIT --------------------
  written = EncodeSysImageVersion(g_packet, sizeof(g_packet));
  CHECK(written == 16);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  written = EncodeSessionInitDecode(g_packet, sizeof(g_packet), kFakeSid, codec::kH264);
  CHECK(written == 20);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);

  // The firmware consumes them in order and answers each on MSGQ.
  length = BuildImageVersionInfo(g_response, "IRIS2-KONA-E2E");
  ServeCommand(&table, cmd::kSysGetProperty, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysPropertyInfo);
  char version[160];
  CHECK(ParseImageVersion(response, version, sizeof(version)) == 128);
  CHECK(strncmp(version, "IRIS2-KONA-E2E", 14) == 0);

  length = BuildSessionInitDone(g_response, kFakeSid, hfierr::kNone);
  ServeCommand(&table, cmd::kSysSessionInit, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysSessionInitDone);
  CHECK(response.sid == kFakeSid);

  // --- SESSION_SET_PROPERTY (frame size + NV12 linear) ---------------------
  written = EncodeSetFrameSize(g_packet, sizeof(g_packet), kFakeSid, buffer::kOutput, 1920u,
                               1080u);
  CHECK(written == 32);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  // A SET_PROPERTY command is answered with nothing, so MSGQ must stay empty.
  ConsumeCommand(&table, cmd::kSessionSetProperty);
  CHECK(table.IsEmpty(kMsgQIndex));

  written = EncodeSetUncompressedFormat(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput, color::kNv12Linear);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  ConsumeCommand(&table, cmd::kSessionSetProperty);

  // --- SESSION_SET_BUFFERS (scratch) --------------------------------------
  const uint32_t scratch_addrs[2] = {0x10000u, 0x20000u};
  written = EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                    buffer::kInternalScratch, 0x8000u, 0u, 2u,
                                    scratch_addrs, nullptr);
  CHECK(written == 40);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  ConsumeCommand(&table, cmd::kSessionSetBuffers);

  // --- LOAD_RESOURCES ------------------------------------------------------
  written = EncodeSessionLoadResources(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildSessionCmdDone(g_response, msg::kSessionLoadResourcesDone, kFakeSid,
                               hfierr::kNone);
  ServeCommand(&table, cmd::kSessionLoadResources, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionLoadResourcesDone);

  // --- START ---------------------------------------------------------------
  written = EncodeSessionStart(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildSessionCmdDone(g_response, msg::kSessionStartDone, kFakeSid, hfierr::kNone);
  ServeCommand(&table, cmd::kSessionStart, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionStartDone);

  // --- ETB / ETB_DONE ------------------------------------------------------
  FrameBufferParams etb;
  etb.timestamp = 0xDEADBEEFCAFEF00Dull;
  etb.flags = flags::kCodecConfig | flags::kEndOfFrame;
  etb.offset = 0u;
  etb.alloc_len = 0x400u;
  etb.filled_len = 0x380u;
  etb.input_tag = 0x11u;
  etb.packet_buffer = 0x30000u;
  etb.extra_data_buffer = 0u;
  written = EncodeSessionEmptyBuffer(g_packet, sizeof(g_packet), kFakeSid, etb);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildEmptyBufferDone(g_response, kFakeSid, hfierr::kNone, etb.input_tag,
                                etb.packet_buffer, etb.filled_len);
  ServeCommand(&table, cmd::kSessionEmptyBuffer, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionEmptyBufferDone);
  CHECK(response.buffer.input_tag == etb.input_tag);
  CHECK(response.buffer.packet_buffer == etb.packet_buffer);

  // --- FTB / FTB_DONE ------------------------------------------------------
  FillBufferParams ftb;
  ftb.stream_id = 0u;
  ftb.offset = 0u;
  ftb.alloc_len = 0x300000u;
  ftb.filled_len = 0u;
  ftb.output_tag = 0x22u;
  ftb.packet_buffer = 0x40000u;
  ftb.extra_data_buffer = 0u;
  ftb.extra_data_size = 0u;
  written = EncodeSessionFillBuffer(g_packet, sizeof(g_packet), kFakeSid, ftb);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildFillBufferDoneDecoder(g_response, kFakeSid, hfierr::kNone, ftb.output_tag,
                                      ftb.packet_buffer, 1920u, 1080u, etb.timestamp,
                                      0x1000u);
  ServeCommand(&table, cmd::kSessionFillBuffer, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionFillBufferDone);
  CHECK(response.buffer.output_tag == ftb.output_tag);
  CHECK(response.buffer.timestamp == etb.timestamp);
  CHECK(response.buffer.frame_width == 1920u);
  CHECK(response.buffer.frame_height == 1080u);

  // --- dynamic resolution change mid-stream --------------------------------
  uint8_t properties[16];
  memset(properties, 0, sizeof(properties));
  uint32_t frame_size[4] = {prop::kParamFrameSize, buffer::kOutput, 3840u, 2160u};
  memcpy(properties, frame_size, sizeof(frame_size));
  length = BuildEventNotify(g_response, kFakeSid, event::kSessionSequenceChanged,
                            eventdata::kSequenceChangedSufficient, 1u, properties, 16u);
  CHECK(table.WriteQueue(kMsgQIndex, g_response, length) == kHfiOk);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.event.kind == HfiEventKind::kSequenceChangedSufficient);
  HfiSequenceChanged changed;
  CHECK(ParseSequenceChanged(response.properties, response.properties_len,
                             response.num_properties, &changed) >= 0);
  CHECK(changed.width == 3840u);
  CHECK(changed.height == 2160u);

  // --- FLUSH ---------------------------------------------------------------
  written = EncodeSessionFlush(g_packet, sizeof(g_packet), kFakeSid, flush::kOutput);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildFlushDone(g_response, kFakeSid, hfierr::kNone, flush::kOutput);
  ServeCommand(&table, cmd::kSessionFlush, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionFlushDone);
  CHECK(response.flush_type == flush::kOutput);

  // --- STOP ----------------------------------------------------------------
  written = EncodeSessionStop(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildSessionCmdDone(g_response, msg::kSessionStopDone, kFakeSid, hfierr::kNone);
  ServeCommand(&table, cmd::kSessionStop, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionStopDone);

  // --- RELEASE_RESOURCES + SESSION_END ------------------------------------
  written = EncodeSessionReleaseResources(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildSessionCmdDone(g_response, msg::kSessionReleaseResourcesDone, kFakeSid,
                               hfierr::kNone);
  ServeCommand(&table, cmd::kSessionReleaseResources, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionReleaseResourcesDone);

  written = EncodeSessionEnd(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(table.WriteCommand(g_packet, static_cast<uint32_t>(written)) == kHfiOk);
  length = BuildSessionCmdDone(g_response, msg::kSysSessionEndDone, kFakeSid,
                               hfierr::kNone);
  ServeCommand(&table, cmd::kSysSessionEnd, g_response, length);
  CHECK(table.ReadMessage(g_response, sizeof(g_response), &received) == kHfiOk);
  CHECK(ParseResponse(g_response, received, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSysSessionEndDone);

  // Every queue must be drained and consistent at the end of the session.
  CHECK(table.IsEmpty(kCmdQIndex));
  CHECK(table.IsEmpty(kMsgQIndex));
  CHECK(table.Validate(kCmdQIndex) == kHfiOk);
  CHECK(table.Validate(kMsgQIndex) == kHfiOk);
}

// ===========================================================================
// 16. Debug queue path
// ===========================================================================

void TestDebugQueue() {
  Iris2QueueTable table;
  CHECK(table.Init(g_queue_memory, sizeof(g_queue_memory), 64u, kDeviceBase) == kHfiOk);

  memset(g_response, 0, 32u);
  uint32_t head[6] = {32u, msg::kSysDebug, 0x1u, 8u, 0u, 0u};
  memcpy(g_response, head, sizeof(head));
  memcpy(g_response + 24, "dbg0", 4u);

  uint32_t received = 0u;
  CHECK(table.ReadDebug(g_second, sizeof(g_second), &received) == kHfiErrQueueEmpty);
  CHECK(table.WriteQueue(kDbgQIndex, g_response, 32u) == kHfiOk);
  CHECK(table.ReadDebug(g_second, sizeof(g_second), &received) == kHfiOk);
  CHECK(received == 32u);
  CHECK(memcmp(g_second, g_response, 32u) == 0);

  HfiResponse parsed;
  CHECK(ParseResponse(g_second, received, &parsed) == kHfiOk);
  CHECK(parsed.kind == HfiResponseKind::kSysDebug);
  CHECK(parsed.properties_len == 8u);
  CHECK(memcmp(parsed.properties, "dbg0", 4u) == 0);
}

// ===========================================================================
// 17. v130 SM8250-AC split-mode encoders, internal buffers, FTB OUTPUT/OUTPUT2
// ===========================================================================

void TestV130SplitModeAndEncoders() {
  // Constants & struct sizes verified against kona vidc_hfi_helper.h / vidc_hfi.h.
  CHECK(prop::kParamVdecMultiStream == 0x01003001u);
  CHECK(prop::kParamBufferAllocMode == 0x00201008u);
  CHECK(prop::kParamBufferAllocModeSupported == 0x0020100Bu);
  CHECK(prop::kParamWorkMode == 0x00001015u);
  CHECK(prop::kParamWorkRoute == 0x00001017u);
  CHECK(prop::kParamCodecSupported == 0x00001009u);
  CHECK(prop::kParamCodecMaskSupported == 0x0000100Eu);
  CHECK(prop::kParamMaxSessionsSupported == 0x00001010u);
  CHECK(prop::kParamTmeVersionSupported == 0x00001016u);
  CHECK(buffermode::kStatic == 0x01000001u);
  CHECK(buffermode::kRing == 0x01000002u);
  CHECK(buffermode::kDynamic == 0x01000003u);
  CHECK(stream_id::kOutput == 0u);
  CHECK(stream_id::kOutput2 == 1u);
  CHECK(color_format::kNv12 == 0x00000002u);
  CHECK(color_format::kNv12Linear == 0x00000002u);
  CHECK(color_format::kNv12Ubwc == 0x00008002u);
  CHECK(buffer::kInternalPersist == 0x00000004u);
  CHECK(buffer::kInternalPersist1 == 0x00000005u);
  CHECK(buffer::kInternalScratch == 0x00000006u);
  CHECK(buffer::kInternalScratch1 == 0x00000007u);
  CHECK(buffer::kInternalScratch2 == 0x00000008u);
  CHECK(sizeof(HfiMultiStream) == 8u);
  CHECK(sizeof(HfiBufferAllocMode) == 8u);
  CHECK(sizeof(HfiVideoWorkRoute) == 4u);
  CHECK(sizeof(HfiCodecSupported) == 8u);
  CHECK(sizeof(HfiMaxSessionsSupported) == 4u);
  CHECK(sizeof(HfiCodecMaskSupported) == 8u);
  CHECK(sizeof(HfiCapabilitySupported) == 16u);
  CHECK(sizeof(HfiUncompressedPlaneConstraints) == 16u);

  // EncodeSetMultiStream: kona serializes 8-byte HfiMultiStream (total 28 bytes).
  int32_t written = EncodeSetMultiStream(g_packet, sizeof(g_packet), kFakeSid,
                                         buffer::kOutput2, true);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 0) == 28u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);
  CHECK(GetU32(g_packet, 16) == prop::kParamVdecMultiStream);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 24) == 1u);

  written = EncodeSetMultiStream(g_packet, sizeof(g_packet), kFakeSid,
                                 buffer::kOutput, false);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == 0u);

  CHECK(EncodeSetMultiStream(g_packet, sizeof(g_packet), kFakeSid,
                             buffer::kInput, true) == kHfiErrUnsupported);
  CHECK(EncodeSetMultiStream(g_packet, 27u, kFakeSid,
                             buffer::kOutput2, true) == kHfiErrNoSpace);

  // EncodeSetBufferAllocMode: 8-byte HfiBufferAllocMode (total 28 bytes).
  written = EncodeSetBufferAllocMode(g_packet, sizeof(g_packet), kFakeSid,
                                     buffer::kOutput, buffermode::kDynamic);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 0) == 28u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 16) == prop::kParamBufferAllocMode);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == buffermode::kDynamic);

  written = EncodeSetBufferAllocMode(g_packet, sizeof(g_packet), kFakeSid,
                                     buffer::kInput, buffermode::kStatic);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 20) == buffer::kInput);
  CHECK(GetU32(g_packet, 24) == buffermode::kStatic);

  written = EncodeSetBufferAllocMode(g_packet, sizeof(g_packet), kFakeSid,
                                     buffer::kOutput2, buffermode::kDynamic);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 24) == buffermode::kDynamic);

  CHECK(EncodeSetBufferAllocMode(g_packet, sizeof(g_packet), kFakeSid,
                                 buffer::kInternalScratch,
                                 buffermode::kStatic) == kHfiErrUnsupported);
  CHECK(EncodeSetBufferAllocMode(g_packet, sizeof(g_packet), kFakeSid,
                                 buffer::kOutput, 0x9999u) == kHfiErrUnsupported);
  CHECK(EncodeSetBufferAllocMode(g_packet, 24u, kFakeSid,
                                 buffer::kOutput, buffermode::kDynamic) == kHfiErrNoSpace);

  // EncodeSetWorkMode validation & EncodeSetWorkRoute (IRIS2 uses 4 or 1).
  written = EncodeSetWorkMode(g_packet, sizeof(g_packet), kFakeSid, workmode::k2);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kParamWorkMode);
  CHECK(GetU32(g_packet, 20) == workmode::k2);
  CHECK(EncodeSetWorkMode(g_packet, sizeof(g_packet), kFakeSid, 0u) == kHfiErrUnsupported);
  CHECK(EncodeSetWorkMode(g_packet, sizeof(g_packet), kFakeSid, 3u) == kHfiErrUnsupported);

  written = EncodeSetWorkRoute(g_packet, sizeof(g_packet), kFakeSid, 4u);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 0) == 24u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 16) == prop::kParamWorkRoute);
  CHECK(GetU32(g_packet, 20) == 4u);
  CHECK(EncodeSetWorkRoute(g_packet, sizeof(g_packet), kFakeSid, 1u) == 24);
  CHECK(GetU32(g_packet, 20) == 1u);
  CHECK(EncodeSetWorkRoute(g_packet, sizeof(g_packet), kFakeSid, 0u) == kHfiErrBadValue);
  CHECK(EncodeSetWorkRoute(g_packet, 20u, kFakeSid, 4u) == kHfiErrNoSpace);

  // EncodeSetUncompressedFormat: DPB UBWC on OUTPUT + linear NV12 on OUTPUT2.
  written = EncodeSetUncompressedFormat(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput, color_format::kNv12Ubwc);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kParamUncompressedFormatSelect);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == 0x00008002u);

  written = EncodeSetUncompressedFormat(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput2, color_format::kNv12);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 24) == 0x00000002u);

  // EncodeSetFrameSize across INPUT, OUTPUT, OUTPUT2.
  const uint32_t fs_ports[3] = {buffer::kInput, buffer::kOutput, buffer::kOutput2};
  for (uint32_t i = 0; i < 3u; ++i) {
    written = EncodeSetFrameSize(g_packet, sizeof(g_packet), kFakeSid,
                                 fs_ports[i], 1280u, 720u);
    CHECK(written == 32);
    CHECK(GetU32(g_packet, 16) == prop::kParamFrameSize);
    CHECK(GetU32(g_packet, 20) == fs_ports[i]);
    CHECK(GetU32(g_packet, 24) == 1280u);
    CHECK(GetU32(g_packet, 28) == 720u);
  }

  // EncodeSessionSetBuffers for all 5 internal buffer types (singles layout,
  // extra_data_size forced 0, num_buffers = 1, 36 bytes total).
  const uint32_t internal_types[5] = {
      buffer::kInternalScratch,
      buffer::kInternalScratch1,
      buffer::kInternalScratch2,
      buffer::kInternalPersist,
      buffer::kInternalPersist1,
  };
  for (uint32_t i = 0; i < 5u; ++i) {
    const uint32_t addr = 0x90000000u + i * 0x100000u;
    const uint32_t sz = 0x40000u + i * 0x1000u;
    written = EncodeSessionSetBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                      internal_types[i], sz, 0x1234u, 1u,
                                      &addr, nullptr);
    CHECK(written == 36);
    CHECK(GetU32(g_packet, 0) == 36u);
    CHECK(GetU32(g_packet, 4) == cmd::kSessionSetBuffers);
    CHECK(GetU32(g_packet, 8) == kFakeSid);
    CHECK(GetU32(g_packet, 12) == internal_types[i]);
    CHECK(GetU32(g_packet, 16) == sz);
    CHECK(GetU32(g_packet, 20) == 0u);  // forced 0 for non-OUTPUT/OUTPUT2
    CHECK(GetU32(g_packet, 24) == sz);  // min_buffer_size == buffer_size
    CHECK(GetU32(g_packet, 28) == 1u);
    CHECK(GetU32(g_packet, 32) == addr);
  }

  // EncodeSessionFillBuffer for OUTPUT (DPB stream_id=0) and OUTPUT2 (OPB stream_id=1).
  FillBufferParams ftb;
  ftb.stream_id = stream_id::kOutput;
  ftb.offset = 0u;
  ftb.alloc_len = 0x320000u;
  ftb.filled_len = 0u;
  ftb.output_tag = 0x101u;
  ftb.packet_buffer = 0x80100000u;
  ftb.extra_data_buffer = 0x80500000u;
  ftb.extra_data_size = 0x2000u;
  written = EncodeSessionFillBuffer(g_packet, sizeof(g_packet), kFakeSid, ftb);
  CHECK(written == 44);
  CHECK(GetU32(g_packet, 0) == 44u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionFillBuffer);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 0u);  // OUTPUT -> stream_id 0
  CHECK(GetU32(g_packet, 16) == 0u);
  CHECK(GetU32(g_packet, 20) == 0x320000u);
  CHECK(GetU32(g_packet, 24) == 0u);
  CHECK(GetU32(g_packet, 28) == 0x101u);
  CHECK(GetU32(g_packet, 32) == 0x80100000u);
  CHECK(GetU32(g_packet, 36) == 0x80500000u);
  CHECK(GetU32(g_packet, 40) == 0x2000u);

  ftb.stream_id = stream_id::kOutput2;
  ftb.alloc_len = 0x300000u;
  ftb.output_tag = 0x202u;
  ftb.packet_buffer = 0x80900000u;
  ftb.extra_data_buffer = 0u;
  ftb.extra_data_size = 0u;
  written = EncodeSessionFillBuffer(g_packet, sizeof(g_packet), kFakeSid, ftb);
  CHECK(written == 44);
  CHECK(GetU32(g_packet, 12) == 1u);  // OUTPUT2 -> stream_id 1
  CHECK(GetU32(g_packet, 20) == 0x300000u);
  CHECK(GetU32(g_packet, 28) == 0x202u);
  CHECK(GetU32(g_packet, 32) == 0x80900000u);
  CHECK(GetU32(g_packet, 40) == 0u);

  ftb.stream_id = 2u;
  CHECK(EncodeSessionFillBuffer(g_packet, sizeof(g_packet), kFakeSid, ftb) ==
        kHfiErrUnsupported);

  // 4 follow-up kona split-mode encoders:
  // 1) EncodeSessionContinue -> HFI_CMD_SESSION_CONTINUE (0x0021100D, 12 bytes)
  CHECK(cmd::kSessionContinue == 0x0021100Du);
  written = EncodeSessionContinue(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(written == 12);
  CHECK(GetU32(g_packet, 0) == 12u);
  CHECK(GetU32(g_packet, 4) == 0x0021100Du);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(EncodeSessionCmd(g_packet, sizeof(g_packet), kFakeSid, cmd::kSessionContinue) == 12);
  CHECK(EncodeSessionContinue(g_packet, 11u, kFakeSid) == kHfiErrNoSpace);

  // 2) EncodeSetPlaneActualConstraints -> 0x00201002, 40-byte payload (60 bytes total)
  CHECK(prop::kParamUncompressedPlaneActualConstraintsInfo == 0x00201002u);
  CHECK(sizeof(HfiUncompressedPlaneActualConstraints2) == 40u);
  written = EncodeSetPlaneActualConstraints(g_packet, sizeof(g_packet), kFakeSid,
                                            buffer::kOutput2, 128u, 32u, 128u, 16u);
  CHECK(written == 60);
  CHECK(GetU32(g_packet, 0) == 60u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);
  CHECK(GetU32(g_packet, 16) == prop::kParamUncompressedPlaneActualConstraintsInfo);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 24) == 2u);      // num_planes
  CHECK(GetU32(g_packet, 28) == 128u);    // Y stride_multiples
  CHECK(GetU32(g_packet, 32) == 8192u);   // Y max_stride (kona NV12 default)
  CHECK(GetU32(g_packet, 36) == 32u);     // Y min_plane_buffer_height_multiple
  CHECK(GetU32(g_packet, 40) == 512u);    // Y buffer_alignment (kona NV12 default)
  CHECK(GetU32(g_packet, 44) == 128u);    // UV stride_multiples
  CHECK(GetU32(g_packet, 48) == 8192u);   // UV max_stride
  CHECK(GetU32(g_packet, 52) == 16u);     // UV min_plane_buffer_height_multiple
  CHECK(GetU32(g_packet, 56) == 256u);    // UV buffer_alignment (kona NV12 default)

  // Custom max_stride/alignment override on OUTPUT + rejection paths.
  written = EncodeSetPlaneActualConstraints(g_packet, sizeof(g_packet), kFakeSid,
                                            buffer::kOutput, 256u, 32u, 256u, 16u,
                                            16384u, 256u, 16384u, 256u);
  CHECK(written == 60);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 32) == 16384u);
  CHECK(GetU32(g_packet, 40) == 256u);
  CHECK(EncodeSetPlaneActualConstraints(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kInput, 128u, 32u, 128u, 16u) ==
        kHfiErrUnsupported);
  CHECK(EncodeSetPlaneActualConstraints(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput2, 0u, 32u, 128u, 16u) ==
        kHfiErrBadValue);
  CHECK(EncodeSetPlaneActualConstraints(g_packet, 59u, kFakeSid,
                                        buffer::kOutput2, 128u, 32u, 128u, 16u) ==
        kHfiErrNoSpace);

  // 3) EncodeSetSyncBasedInterrupt -> 0x0020100E, 4-byte HfiEnable (24 bytes total)
  CHECK(prop::kParamSyncBasedInterrupt == 0x0020100Eu);
  written = EncodeSetSyncBasedInterrupt(g_packet, sizeof(g_packet), kFakeSid, true);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 0) == 24u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 16) == prop::kParamSyncBasedInterrupt);
  CHECK(GetU32(g_packet, 20) == 1u);
  written = EncodeSetSyncBasedInterrupt(g_packet, sizeof(g_packet), kFakeSid, false);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 20) == 0u);
  CHECK(EncodeSetSyncBasedInterrupt(g_packet, 23u, kFakeSid, true) == kHfiErrNoSpace);

  // 4) EncodeSetPriority -> 0x00202003, 4-byte u32 (24 bytes total)
  CHECK(prop::kConfigPriority == 0x00202003u);
  written = EncodeSetPriority(g_packet, sizeof(g_packet), kFakeSid, 1u);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 0) == 24u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 16) == prop::kConfigPriority);
  CHECK(GetU32(g_packet, 20) == 1u);
  CHECK(EncodeSetPriority(g_packet, 23u, kFakeSid, 1u) == kHfiErrNoSpace);

  // 5) EncodeSessionReleaseBuffers (v133): singles (INPUT / INTERNAL_*) and
  //    pairs (OUTPUT / OUTPUT2), verifying response_req at offset 24.
  CHECK(cmd::kSessionReleaseBuffers == 0x0021100Bu);
  CHECK(sizeof(HfiCmdSessionReleaseBuffers) == 36u);
  const uint32_t rel_internal_addr = 0x91000000u;
  written = EncodeSessionReleaseBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kInternalScratch, 0x40000u, 0x100u,
                                        1u, &rel_internal_addr);
  CHECK(written == 36);
  CHECK(GetU32(g_packet, 0) == 36u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionReleaseBuffers);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == buffer::kInternalScratch);
  CHECK(GetU32(g_packet, 16) == 0x40000u);
  CHECK(GetU32(g_packet, 20) == 0u);  // forced 0 for non-OUTPUT/OUTPUT2
  CHECK(GetU32(g_packet, 24) == 1u);  // response_req = true (default)
  CHECK(GetU32(g_packet, 28) == 1u);  // num_buffers
  CHECK(GetU32(g_packet, 32) == rel_internal_addr);

  // OUTPUT2 pairs layout with response_required = false + explicit extradata.
  const uint32_t rel_out_addrs[2] = {0x81000000u, 0x82000000u};
  const uint32_t rel_ext_addrs[2] = {0x81500000u, 0x82500000u};
  written = EncodeSessionReleaseBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput2, 0x300000u, 0x2000u, 2u,
                                        rel_out_addrs, false, rel_ext_addrs);
  CHECK(written == 32 + 16);
  CHECK(GetU32(g_packet, 0) == 48u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionReleaseBuffers);
  CHECK(GetU32(g_packet, 12) == buffer::kOutput2);
  CHECK(GetU32(g_packet, 16) == 0x300000u);
  CHECK(GetU32(g_packet, 20) == 0x2000u);
  CHECK(GetU32(g_packet, 24) == 0u);  // response_req = false
  CHECK(GetU32(g_packet, 28) == 2u);
  CHECK(GetU32(g_packet, 32) == 0x81000000u);
  CHECK(GetU32(g_packet, 36) == 0x81500000u);
  CHECK(GetU32(g_packet, 40) == 0x82000000u);
  CHECK(GetU32(g_packet, 44) == 0x82500000u);

  // OUTPUT with default extradata_addrs == nullptr writes 0 for extradata_addr.
  written = EncodeSessionReleaseBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                        buffer::kOutput, 0x320000u, 0u, 1u,
                                        rel_out_addrs, true);
  CHECK(written == 40);
  CHECK(GetU32(g_packet, 24) == 1u);
  CHECK(GetU32(g_packet, 32) == 0x81000000u);
  CHECK(GetU32(g_packet, 36) == 0u);

  // Error paths.
  CHECK(EncodeSessionReleaseBuffers(nullptr, sizeof(g_packet), kFakeSid,
                                    buffer::kInput, 0x1000u, 0u, 1u,
                                    rel_out_addrs) == kHfiErrInvalid);
  CHECK(EncodeSessionReleaseBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                    buffer::kInput, 0x1000u, 0u, 1u,
                                    nullptr) == kHfiErrInvalid);
  CHECK(EncodeSessionReleaseBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                    0u, 0x1000u, 0u, 1u,
                                    rel_out_addrs) == kHfiErrBadValue);
  CHECK(EncodeSessionReleaseBuffers(g_packet, sizeof(g_packet), kFakeSid,
                                    buffer::kInput, 0x1000u, 0u, 0u,
                                    rel_out_addrs) == kHfiErrBadValue);
  CHECK(EncodeSessionReleaseBuffers(g_packet, 35u, kFakeSid,
                                    buffer::kInternalScratch, 0x40000u, 0u, 1u,
                                    &rel_internal_addr) == kHfiErrNoSpace);
  CHECK(EncodeSessionReleaseBuffers(g_packet, 39u, kFakeSid,
                                    buffer::kOutput, 0x320000u, 0u, 1u,
                                    rel_out_addrs) == kHfiErrNoSpace);

  // 6) EncodeSysDebugConfig (v135): matches kona/venus 28-byte packet layout.
  CHECK(dbgmsg::kLow == 0x00000001u);
  CHECK(dbgmsg::kMedium == 0x00000002u);
  CHECK(dbgmsg::kHigh == 0x00000004u);
  CHECK(dbgmsg::kError == 0x00000008u);
  CHECK(dbgmsg::kFatal == 0x00000010u);
  CHECK(dbgmsg::kPerf == 0x00000020u);
  CHECK(dbgmode::kQueue == 0x00000001u);
  CHECK(dbgmode::kQdss == 0x00000002u);
  CHECK(sizeof(HfiDebugConfig) == 8u);
  memset(g_packet, 0xCC, sizeof(g_packet));
  const uint32_t dbg_mask = dbgmsg::kError | dbgmsg::kFatal | dbgmsg::kHigh;
  written = EncodeSysDebugConfig(g_packet, sizeof(g_packet), dbg_mask);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 0) == 28u);
  CHECK(GetU32(g_packet, 4) == cmd::kSysSetProperty);
  CHECK(GetU32(g_packet, 8) == 1u);
  CHECK(GetU32(g_packet, 12) == prop::kSysDebugConfig);
  CHECK(GetU32(g_packet, 16) == dbg_mask);
  CHECK(GetU32(g_packet, 20) == dbgmode::kQueue);
  CHECK(GetU32(g_packet, 24) == 0u);  // trailing zero pad

  written = EncodeSysDebugConfig(g_packet, sizeof(g_packet), dbgmsg::kFatal,
                                 dbgmode::kQueue | dbgmode::kQdss);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == dbgmsg::kFatal);
  CHECK(GetU32(g_packet, 20) == (dbgmode::kQueue | dbgmode::kQdss));
  CHECK(GetU32(g_packet, 24) == 0u);

  CHECK(EncodeSysDebugConfig(nullptr, sizeof(g_packet), dbg_mask) == kHfiErrInvalid);
  CHECK(EncodeSysDebugConfig(g_packet, 27u, dbg_mask) == kHfiErrNoSpace);
  CHECK(EncodeSysDebugConfig(g_packet, sizeof(g_packet), dbg_mask, 0x4u) ==
        kHfiErrUnsupported);
}

// ===========================================================================
// 18. SYS_INIT_DONE capability walker (ParseSysInitCapabilities)
// ===========================================================================

struct PropStreamBuilder {
  uint8_t buf[4096];
  uint32_t used;
  uint32_t count;

  void Reset() {
    used = 0u;
    count = 0u;
  }

  void PutU32(uint32_t v) {
    memcpy(buf + used, &v, 4u);
    used += 4u;
  }

  void AddCodecSupported(uint32_t dec, uint32_t enc) {
    PutU32(prop::kParamCodecSupported);
    PutU32(dec);
    PutU32(enc);
    count += 1u;
  }

  void AddMaxSessions(uint32_t max_sessions) {
    PutU32(prop::kParamMaxSessionsSupported);
    PutU32(max_sessions);
    count += 1u;
  }

  void AddCodecMask(uint32_t codecs, uint32_t domains) {
    PutU32(prop::kParamCodecMaskSupported);
    PutU32(codecs);
    PutU32(domains);
    count += 1u;
  }

  void AddCapabilities(uint32_t num_caps) {
    PutU32(prop::kParamCapabilitySupported);
    PutU32(num_caps);
    for (uint32_t i = 0; i < num_caps; ++i) {
      PutU32(1u + i);     // capability_type
      PutU32(64u);        // min
      PutU32(4096u);      // max
      PutU32(16u);        // step_size
    }
    count += 1u;
  }

  void AddUncompressedFormats(uint32_t buf_type, uint32_t entries, uint32_t planes) {
    PutU32(prop::kParamUncompressedFormatSupported);
    PutU32(buf_type);
    PutU32(entries);
    for (uint32_t e = 0; e < entries; ++e) {
      PutU32(e == 0u ? color::kNv12 : color::kNv12Ubwc);
      PutU32(planes);
      for (uint32_t p = 0; p < planes; ++p) {
        PutU32(128u);   // stride_multiples
        PutU32(8192u);  // max_stride
        PutU32(32u);    // min_plane_buffer_height_multiple
        PutU32(4096u);  // buffer_alignment
      }
    }
    count += 1u;
  }

  void AddProfileLevels(uint32_t num_pl) {
    PutU32(prop::kParamProfileLevelSupported);
    PutU32(num_pl);
    for (uint32_t i = 0; i < num_pl; ++i) {
      PutU32(h264profile::kHigh);
      PutU32(h264level::k51);
    }
    count += 1u;
  }

  void AddPropertiesSupported(uint32_t num_props) {
    PutU32(prop::kParamPropertiesSupported);
    PutU32(num_props);
    for (uint32_t i = 0; i < num_props; ++i) {
      PutU32(0x00001001u + i);
    }
    count += 1u;
  }

  void AddBufferAllocModeSupported(uint32_t buf_type, uint32_t mode0, uint32_t mode1) {
    PutU32(prop::kParamBufferAllocModeSupported);
    PutU32(buf_type);
    PutU32(2u);
    PutU32(mode0);
    PutU32(mode1);
    count += 1u;
  }

  void AddNalFormatSupported(uint32_t mask) {
    PutU32(prop::kParamNalStreamFormatSupported);
    PutU32(mask);
    count += 1u;
  }

  void AddInterlaceFormatSupported(uint32_t buf_type, uint32_t fmt) {
    PutU32(prop::kParamInterlaceFormatSupported);
    PutU32(buf_type);
    PutU32(fmt);
    count += 1u;
  }

  void AddTmeVersion(uint32_t version) {
    PutU32(prop::kParamTmeVersionSupported);
    PutU32(version);
    count += 1u;
  }

  uint32_t BuildPacket(uint8_t* out, uint32_t error) const {
    const uint32_t tail = (used < 4u) ? 4u : used;
    const uint32_t total = 16u + tail;
    uint32_t hdr[4] = {total, msg::kSysInitDone, error, count};
    memcpy(out, hdr, sizeof(hdr));
    if (used < 4u) {
      memset(out + 16u, 0, 4u);
    }
    if (used != 0u) {
      memcpy(out + 16u, buf, used);
    }
    return total;
  }
};

PropStreamBuilder g_prop_builder;
uint8_t g_sys_init_pkt[4112];

void TestParseSysInitCapabilities() {
  // 1. Realistic SM8250-AC 77-property SYS_INIT_DONE packet:
  //    CODEC_SUPPORTED + MAX_SESSIONS + 15 codec groups * 5 properties = 77 props.
  g_prop_builder.Reset();
  const uint32_t expected_dec = codec::kH264 | codec::kHevc | codec::kVp9 | codec::kMpeg2;
  const uint32_t expected_enc = codec::kH264 | codec::kHevc | codec::kVp8;
  g_prop_builder.AddCodecSupported(expected_dec, expected_enc);
  g_prop_builder.AddMaxSessions(16u);
  for (uint32_t grp = 0; grp < 15u; ++grp) {
    g_prop_builder.AddCodecMask(codec::kH264, domain::kDecoder);
    g_prop_builder.AddCapabilities(2u);
    g_prop_builder.AddUncompressedFormats(buffer::kOutput, 2u, 2u);
    g_prop_builder.AddProfileLevels(2u);
    if ((grp % 3u) == 0u) {
      g_prop_builder.AddBufferAllocModeSupported(buffer::kOutput, buffermode::kStatic,
                                                 buffermode::kDynamic);
    } else if ((grp % 3u) == 1u) {
      g_prop_builder.AddPropertiesSupported(3u);
    } else {
      g_prop_builder.AddNalFormatSupported(0x1u);
    }
  }
  CHECK(g_prop_builder.count == 77u);
  const uint32_t pkt_len = g_prop_builder.BuildPacket(g_sys_init_pkt, hfierr::kNone);

  HfiResponse resp;
  CHECK(ParseResponse(g_sys_init_pkt, pkt_len, &resp) == kHfiOk);
  CHECK(resp.kind == HfiResponseKind::kSysInitDone);
  CHECK(resp.num_properties == 77u);

  HfiSysCapabilities caps;
  CHECK(ParseSysInitCapabilities(resp, &caps) == kHfiOk);
  CHECK(caps.has_codec_supported);
  CHECK(caps.dec_codecs == expected_dec);
  CHECK(caps.enc_codecs == expected_enc);
  CHECK(caps.has_max_sessions);
  CHECK(caps.max_sessions == 16u);
  CHECK(caps.entries_parsed == 77u);
  CHECK(caps.entries_unknown == 0u);

  // 2. Variable-length properties AND an unknown property appearing BEFORE
  //    CODEC_SUPPORTED and MAX_SESSIONS_SUPPORTED: walker must skip cleanly
  //    and resync without getting stuck.
  g_prop_builder.Reset();
  g_prop_builder.AddCapabilities(3u);
  g_prop_builder.AddUncompressedFormats(buffer::kOutput2, 2u, 2u);
  g_prop_builder.AddPropertiesSupported(4u);
  g_prop_builder.AddProfileLevels(3u);
  g_prop_builder.AddBufferAllocModeSupported(buffer::kOutput, buffermode::kStatic,
                                             buffermode::kDynamic);
  g_prop_builder.AddInterlaceFormatSupported(buffer::kOutput, 0x1u);
  g_prop_builder.AddTmeVersion(0x2u);
  // Inject an unknown property id + 2 payload words (3 u32 words total).
  g_prop_builder.PutU32(0x00FF9999u);
  g_prop_builder.PutU32(0x11111111u);
  g_prop_builder.PutU32(0x22222222u);
  g_prop_builder.AddCodecSupported(codec::kH264 | codec::kHevc, codec::kH264);
  g_prop_builder.AddMaxSessions(8u);
  // Bump count by 1 to account for the unknown property in the firmware header.
  g_prop_builder.count += 1u;

  const uint32_t resync_len = g_prop_builder.BuildPacket(g_sys_init_pkt, hfierr::kNone);
  CHECK(ParseResponse(g_sys_init_pkt, resync_len, &resp) == kHfiOk);
  CHECK(ParseSysInitCapabilities(resp, &caps) == kHfiOk);
  CHECK(caps.has_codec_supported);
  CHECK(caps.dec_codecs == (codec::kH264 | codec::kHevc));
  CHECK(caps.enc_codecs == codec::kH264);
  CHECK(caps.has_max_sessions);
  CHECK(caps.max_sessions == 8u);
  CHECK(caps.entries_parsed == 9u);
  CHECK(caps.entries_unknown == 3u);

  // 3. Zero properties -> succeeds with has_* == false.
  uint32_t empty_len = BuildSysInitDone(g_response, hfierr::kNone, 0u);
  CHECK(ParseResponse(g_response, empty_len, &resp) == kHfiOk);
  CHECK(ParseSysInitCapabilities(resp, &caps) == kHfiOk);
  CHECK(!caps.has_codec_supported);
  CHECK(!caps.has_max_sessions);
  CHECK(caps.dec_codecs == 0u);
  CHECK(caps.enc_codecs == 0u);
  CHECK(caps.max_sessions == 0u);

  // 4. Invalid / wrong-kind inputs.
  CHECK(ParseSysInitCapabilities(resp, nullptr) == kHfiErrInvalid);
  HfiResponse bad_kind = resp;
  bad_kind.kind = HfiResponseKind::kSysPcPrepDone;
  CHECK(ParseSysInitCapabilities(bad_kind, &caps) == kHfiErrBadPacket);
  HfiResponse null_props = resp;
  null_props.num_properties = 1u;
  null_props.properties = nullptr;
  CHECK(ParseSysInitCapabilities(null_props, &caps) == kHfiErrInvalid);

  // 5. Hostile / overflow counts in variable-length properties must return kHfiErrTruncated.
  const uint32_t overflow_cases[5][3] = {
      {prop::kParamCapabilitySupported, 0xFFFFFFFFu, 0u},
      {prop::kParamPropertiesSupported, 0xFFFFFFFFu, 0u},
      {prop::kParamProfileLevelSupported, 0xFFFFFFFFu, 0u},
      {prop::kParamBufferAllocModeSupported, buffer::kOutput, 0xFFFFFFFFu},
      {prop::kParamUncompressedFormatSupported, buffer::kOutput, 0xFFFFFFFFu},
  };
  for (uint32_t i = 0; i < 5u; ++i) {
    g_prop_builder.Reset();
    g_prop_builder.PutU32(overflow_cases[i][0]);
    g_prop_builder.PutU32(overflow_cases[i][1]);
    g_prop_builder.PutU32(overflow_cases[i][2]);
    g_prop_builder.count = 1u;
    const uint32_t len = g_prop_builder.BuildPacket(g_sys_init_pkt, hfierr::kNone);
    CHECK(ParseResponse(g_sys_init_pkt, len, &resp) == kHfiOk);
    CHECK(ParseSysInitCapabilities(resp, &caps) == kHfiErrTruncated);
  }

  // Hostile num_planes overflow inside UNCOMPRESSED_FORMAT_SUPPORTED.
  g_prop_builder.Reset();
  g_prop_builder.PutU32(prop::kParamUncompressedFormatSupported);
  g_prop_builder.PutU32(buffer::kOutput);
  g_prop_builder.PutU32(1u);            // format_entries = 1
  g_prop_builder.PutU32(color::kNv12);  // format
  g_prop_builder.PutU32(0x10000001u);   // num_planes * 16 would overflow u32 if unguarded
  g_prop_builder.count = 1u;
  uint32_t ov_len = g_prop_builder.BuildPacket(g_sys_init_pkt, hfierr::kNone);
  CHECK(ParseResponse(g_sys_init_pkt, ov_len, &resp) == kHfiOk);
  CHECK(ParseSysInitCapabilities(resp, &caps) == kHfiErrTruncated);

  // 6. Truncation sweep at every byte length over a multi-property packet:
  //    never reads out of bounds and detects truncation on every partial property.
  g_prop_builder.Reset();
  g_prop_builder.AddCapabilities(1u);
  g_prop_builder.AddUncompressedFormats(buffer::kOutput, 1u, 1u);
  g_prop_builder.AddCodecSupported(codec::kH264, codec::kHevc);
  g_prop_builder.AddMaxSessions(16u);
  const uint32_t full_prop_bytes = g_prop_builder.used;
  HfiResponse synth;
  synth.kind = HfiResponseKind::kSysInitDone;
  synth.num_properties = g_prop_builder.count;
  synth.properties = g_prop_builder.buf;
  for (uint32_t cut = 0; cut < full_prop_bytes; ++cut) {
    synth.properties_len = cut;
    const int32_t rc = ParseSysInitCapabilities(synth, &caps);
    CHECK(rc == kHfiErrTruncated || rc == kHfiOk);
  }
  synth.properties_len = full_prop_bytes;
  CHECK(ParseSysInitCapabilities(synth, &caps) == kHfiOk);
  CHECK(caps.has_codec_supported && caps.dec_codecs == codec::kH264 &&
        caps.enc_codecs == codec::kHevc);
  CHECK(caps.has_max_sessions && caps.max_sessions == 16u);
}

// ===========================================================================
// 19. v134 SEQ_CHANGED regression: HFI_INDEX_EXTRADATA_INPUT_CROP before DPB
// ===========================================================================

void TestParseSequenceChangedWithInputCrop() {
  // Build full 9-property SEQ_CHANGED tail with HFI_INDEX_EXTRADATA_INPUT_CROP
  // (28-byte payload) right before HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS.
  g_prop_builder.Reset();
  // 1) FRAME_SIZE (12 B)
  g_prop_builder.PutU32(prop::kParamFrameSize);
  g_prop_builder.PutU32(buffer::kOutput);
  g_prop_builder.PutU32(1920u);
  g_prop_builder.PutU32(1080u);
  // 2) PROFILE_LEVEL_CURRENT (8 B)
  g_prop_builder.PutU32(prop::kParamProfileLevelCurrent);
  g_prop_builder.PutU32(h264profile::kHigh);
  g_prop_builder.PutU32(h264level::k41);
  // 3) VDEC_PIXEL_BITDEPTH (8 B)
  g_prop_builder.PutU32(prop::kParamVdecPixelBitDepth);
  g_prop_builder.PutU32(buffer::kOutput);
  g_prop_builder.PutU32(0u);
  // 4) VDEC_PIC_STRUCT (4 B)
  g_prop_builder.PutU32(prop::kParamVdecPicStruct);
  g_prop_builder.PutU32(1u);
  // 5) VDEC_COLOUR_SPACE (4 B)
  g_prop_builder.PutU32(prop::kParamVdecColourSpace);
  g_prop_builder.PutU32(0x100u);
  // 6) CONFIG_VDEC_ENTROPY (4 B)
  g_prop_builder.PutU32(prop::kConfigVdecEntropy);
  g_prop_builder.PutU32(2u);
  // 7) CONFIG_BUFFER_REQUIREMENTS (32 B)
  g_prop_builder.PutU32(prop::kConfigBufferRequirements);
  for (uint32_t i = 0; i < 8u; ++i) g_prop_builder.PutU32(0u);
  // 8) INDEX_EXTRADATA_INPUT_CROP (28 B: size, version, port, left, top, w, h)
  CHECK(prop::kIndexExtradataInputCrop == 0x0700000Eu);
  g_prop_builder.PutU32(prop::kIndexExtradataInputCrop);
  g_prop_builder.PutU32(28u);    // size
  g_prop_builder.PutU32(0u);     // version
  g_prop_builder.PutU32(0u);     // port_index
  g_prop_builder.PutU32(0u);     // left
  g_prop_builder.PutU32(0u);     // top
  g_prop_builder.PutU32(1920u);  // width
  g_prop_builder.PutU32(1080u);  // height
  // 9) VDEC_DPB_COUNTS (20 B)
  g_prop_builder.PutU32(prop::kParamVdecDpbCounts);
  g_prop_builder.PutU32(6u);  // max_dpb_count
  g_prop_builder.PutU32(4u);  // max_ref_frames
  g_prop_builder.PutU32(6u);  // max_dec_buffering
  g_prop_builder.PutU32(2u);  // max_reorder_frames
  g_prop_builder.PutU32(8u);  // fw_min_cnt

  const uint32_t pkt_len = BuildEventNotify(
      g_sys_init_pkt, kFakeSid, event::kSessionSequenceChanged,
      eventdata::kSequenceChangedInsufficient, 9u, g_prop_builder.buf,
      g_prop_builder.used);
  HfiResponse resp;
  CHECK(ParseResponse(g_sys_init_pkt, pkt_len, &resp) == kHfiOk);
  CHECK(resp.kind == HfiResponseKind::kEventNotify);
  CHECK(resp.event.kind == HfiEventKind::kSequenceChangedInsufficient);

  HfiSequenceChanged sc;
  CHECK(ParseSequenceChanged(resp.properties, resp.properties_len,
                             resp.num_properties, &sc) == 9);
  CHECK(sc.entries_parsed == 9u);
  CHECK(sc.entries_unknown == 0u);
  CHECK(sc.width == 1920u);
  CHECK(sc.height == 1080u);
  CHECK(sc.profile == h264profile::kHigh);
  CHECK(sc.level == h264level::k41);
  CHECK(sc.progressive_only == 1u);
  CHECK(sc.colour_space == 0x100u);
  CHECK(sc.entropy_mode == 2u);
  CHECK(sc.dpb_max_dpb_count == 6u);
  CHECK(sc.dpb_max_ref_frames == 4u);
  CHECK(sc.dpb_max_dec_buffering == 6u);
  CHECK(sc.dpb_max_reorder_frames == 2u);
  CHECK(sc.dpb_fw_min_cnt == 8u);
}

// ===========================================================================
// 20. M5.0 encoder (VENC) HFI contract
//
// Everything below is the encoder half of the same id space: SESSION_INIT with
// domain = 0x1, the 17 SET_PROPERTY packets msm_venc.c emits, the 64-byte
// *uncompressed plane0* ETB (NOT the 60-byte compressed one the decoder uses -
// that is the pitfall this test exists for) and the 76-byte compressed FBD,
// which must not be confused with the 104-byte decoder plane0 FBD.
// ===========================================================================

void TestM50EncodeContract() {
  // ---- 1) ids and wire layouts ------------------------------------------
  CHECK(domain::kEncoder == 0x1u);
  CHECK(codec::kH264 == 0x2u);
  CHECK(codec::kHevc == 0x2000u);
  CHECK(codec::kVp8 == 0x1000u);
  CHECK(codec::kTme == 0x8000u);
  CHECK(buffer::kInternalScratch2 == 0x8u);
  CHECK(prop::kConfigFrameRate == 0x00002001u);
  CHECK(prop::kParamNalStreamFormatSupported == 0x0000100Au);
  CHECK(prop::kParamNalStreamFormatSelect == 0x0000100Bu);
  CHECK(prop::kParamBufferSizeMinimum == 0x0020100Cu);
  CHECK(prop::kParamVencRateControl == 0x02005004u);
  CHECK(prop::kConfigVencTargetBitrate == 0x02006001u);
  CHECK(prop::kConfigVencIdrPeriod == 0x02006002u);
  CHECK(prop::kConfigVencIntraPeriod == 0x02006003u);
  CHECK(prop::kConfigVencRequestSyncFrame == 0x02006004u);
  CHECK(prop::kConfigVencSyncFrameSequenceHeader == 0x02006008u);
  CHECK(ratecontrol::kOff == 0x01000001u);
  CHECK(ratecontrol::kVbrCfr == 0x01000003u);
  CHECK(ratecontrol::kCbrVfr == 0x01000004u);
  CHECK(ratecontrol::kCbrCfr == 0x01000005u);
  CHECK(ratecontrol::kCq == 0x01000008u);
  CHECK(nalformat::kStartCodes == 0x1u);
  CHECK(nalformat::kFourByteLength == 0x10u);
  CHECK(kTargetBitrateLayerAll == 0u);
  CHECK(flags::kEndOfFrame == 0x10u);
  CHECK(flags::kSyncFrame == 0x20u);
  CHECK(flags::kCodecConfig == 0x80u);

  // Struct sizes / offsets are locked by static_assert in the header; re-check the
  // two the parser keys on so a header edit cannot pass silently.
  CHECK(sizeof(HfiCmdSessionEmptyBufferUncompressedPlane0) == 64u);
  CHECK(sizeof(HfiMsgSessionFbdCompressed) == 76u);
  CHECK(sizeof(HfiMsgFillBufferDoneCompressed) == 72u);
  CHECK(sizeof(HfiMsgFbdUncompressedPlane0) == 100u);
  CHECK(kEncEmptyBufferPlane0Size == 64u);
  CHECK(kEncFbdWireSize == 76u);
  CHECK(kDecFbdWireSize == 104u);
  CHECK(sizeof(HfiIntraPeriod) == 8u);
  CHECK(sizeof(HfiIdrPeriod) == 4u);
  CHECK(sizeof(HfiBitrate) == 8u);
  CHECK(sizeof(HfiNalStreamFormatSelect) == 4u);

  // ---- 2) SESSION_INIT for an encoder: domain 1, codec from OUTPUT port ----
  int32_t written =
      EncodeSessionInitEncode(g_packet, sizeof(g_packet), kFakeSid, codec::kH264);
  CHECK(written == 20);
  CHECK(GetU32(g_packet, 0) == 20u);
  CHECK(GetU32(g_packet, 4) == cmd::kSysSessionInit);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);  // HFI_VIDEO_DOMAIN_ENCODER, not 2
  CHECK(GetU32(g_packet, 16) == codec::kH264);
  CHECK(EncodeSessionInitEncode(g_packet, sizeof(g_packet), kFakeSid, codec::kHevc) ==
        20);
  CHECK(GetU32(g_packet, 16) == codec::kHevc);
  // Only H.264 / HEVC are encoder codecs on kona (enc mask 0xB002 = bit1+bit12+13+15,
  // and VP8/TME do not produce a bitstream this stack consumes).
  CHECK(EncodeSessionInitEncode(g_packet, sizeof(g_packet), kFakeSid, codec::kVp8) ==
        kHfiErrUnsupported);
  CHECK(EncodeSessionInitEncode(g_packet, sizeof(g_packet), kFakeSid, codec::kTme) ==
        kHfiErrUnsupported);
  CHECK(EncodeSessionInitEncode(g_packet, sizeof(g_packet), kFakeSid, 0u) ==
        kHfiErrUnsupported);
  CHECK(EncodeSessionInitEncode(g_packet, 19u, kFakeSid, codec::kH264) ==
        kHfiErrNoSpace);

  // ---- 3) FRAME_RATE: 8-byte HfiFrameRate{buffer_type, fps<<16}, 28 B -----
  written = EncodeSetFrameRate(g_packet, sizeof(g_packet), kFakeSid, buffer::kOutput,
                               30u << 16);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 0) == 28u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);  // num_properties
  CHECK(GetU32(g_packet, 16) == prop::kConfigFrameRate);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == 0x001E0000u);  // 30 fps Q16.16, never a bare 30

  // ---- 4) RATE_CONTROL: bare u32 payload (no wrapper struct), 24 B --------
  written = EncodeSetRateControl(g_packet, sizeof(g_packet), kFakeSid,
                                 ratecontrol::kCbrCfr);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 0) == 24u);
  CHECK(GetU32(g_packet, 16) == prop::kParamVencRateControl);
  CHECK(GetU32(g_packet, 20) == 0x01000005u);
  CHECK(EncodeSetRateControl(g_packet, sizeof(g_packet), kFakeSid, 0u) ==
        kHfiErrUnsupported);
  CHECK(EncodeSetRateControl(g_packet, sizeof(g_packet), kFakeSid, 0x12340000u) ==
        kHfiErrUnsupported);

  // ---- 5) TARGET_BITRATE: 8-byte HfiBitrate{bps, layer}, 28 B -------------
  written = EncodeSetTargetBitrate(g_packet, sizeof(g_packet), kFakeSid, 8000000u,
                                   kTargetBitrateLayerAll);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kConfigVencTargetBitrate);
  CHECK(GetU32(g_packet, 20) == 8000000u);
  CHECK(GetU32(g_packet, 24) == 0u);
  CHECK(EncodeSetTargetBitrate(g_packet, sizeof(g_packet), kFakeSid, 0u, 0u) ==
        kHfiErrBadValue);

  // ---- 6) NAL_STREAM_FORMAT_SELECT: 4-byte payload, 24 B -----------------
  written = EncodeSetNalStreamFormat(g_packet, sizeof(g_packet), kFakeSid,
                                     nalformat::kStartCodes);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kParamNalStreamFormatSelect);
  CHECK(GetU32(g_packet, 20) == 1u);
  CHECK(EncodeSetNalStreamFormat(g_packet, sizeof(g_packet), kFakeSid,
                                 nalformat::kFourByteLength) == 24);
  CHECK(GetU32(g_packet, 20) == 0x10u);
  CHECK(EncodeSetNalStreamFormat(g_packet, sizeof(g_packet), kFakeSid, 0u) ==
        kHfiErrUnsupported);
  CHECK(EncodeSetNalStreamFormat(g_packet, sizeof(g_packet), kFakeSid, 3u) ==
        kHfiErrUnsupported);

  // ---- 7) IDR_PERIOD: 4-byte payload, 24 B (kona always sends 1) ----------
  written = EncodeSetIdrPeriod(g_packet, sizeof(g_packet), kFakeSid, 1u);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kConfigVencIdrPeriod);
  CHECK(GetU32(g_packet, 20) == 1u);
  CHECK(EncodeSetIdrPeriod(g_packet, sizeof(g_packet), kFakeSid, 0u) ==
        kHfiErrBadValue);

  // ---- 8) INTRA_PERIOD: 8-byte HfiIntraPeriod{pframes, bframes}, 28 B -----
  written = EncodeSetIntraPeriod(g_packet, sizeof(g_packet), kFakeSid, 30u, 0u);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kConfigVencIntraPeriod);
  CHECK(GetU32(g_packet, 20) == 30u);  // pframes = GOP_SIZE
  CHECK(GetU32(g_packet, 24) == 0u);   // bframes = B_FRAMES
  CHECK(EncodeSetIntraPeriod(g_packet, sizeof(g_packet), kFakeSid, 0u, 0u) == 28);
  CHECK(GetU32(g_packet, 20) == 0u);   // all-intra at init time stays legal

  // ---- 9) SYNC_FRAME_SEQUENCE_HEADER: 4-byte HfiEnable, 24 B --------------
  written = EncodeSetSyncFrameSeqHdr(g_packet, sizeof(g_packet), kFakeSid, true);
  CHECK(written == 24);
  CHECK(GetU32(g_packet, 16) == prop::kConfigVencSyncFrameSequenceHeader);
  CHECK(GetU32(g_packet, 20) == 1u);
  CHECK(EncodeSetSyncFrameSeqHdr(g_packet, sizeof(g_packet), kFakeSid, false) == 24);
  CHECK(GetU32(g_packet, 20) == 0u);

  // ---- 10) REQUEST_SYNC_FRAME: NULL payload, len 0 -> exactly 20 B -------
  // hfi_packetization.c:687-692: size = sizeof(HfiCmdSessionSetProperty) + payload_len,
  // and the property-id word is already inside that 20.  For a payload-less property the
  // packet is therefore 20 bytes, not 24 - the spec table's "20+4" double-counts the id.
  memset(g_packet, 0x5A, sizeof(g_packet));
  written = EncodeRequestSyncFrame(g_packet, sizeof(g_packet), kFakeSid);
  CHECK(written == 20);
  CHECK(GetU32(g_packet, 0) == 20u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);
  CHECK(GetU32(g_packet, 16) == prop::kConfigVencRequestSyncFrame);
  CHECK(g_packet[20] == 0x5A);  // nothing written past the id word
  CHECK(EncodeRequestSyncFrame(g_packet, 19u, kFakeSid) == kHfiErrNoSpace);

  // ---- 11) BUFFER_SIZE_MINIMUM (OUTPUT): 8-byte payload, 28 B ------------
  written = EncodeSetBufferSizeMinimum(g_packet, sizeof(g_packet), kFakeSid,
                                       buffer::kOutput, 1568768u);
  CHECK(written == 28);
  CHECK(GetU32(g_packet, 16) == prop::kParamBufferSizeMinimum);
  CHECK(GetU32(g_packet, 20) == buffer::kOutput);
  CHECK(GetU32(g_packet, 24) == 1568768u);  // 1080p H.264 sizeimage

  // ---- 12) encoder INPUT plane constraints: 40-byte payload, 60 B --------
  // kona arm64 linear NV12 is 512 / 512 / 512 / 256 with max_stride 16384.
  written = EncodeSetInputPlaneActualConstraints(g_packet, sizeof(g_packet), kFakeSid,
                                                512u, 512u, 512u, 256u);
  CHECK(written == 60);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionSetProperty);
  CHECK(GetU32(g_packet, 16) == prop::kParamUncompressedPlaneActualConstraintsInfo);
  CHECK(GetU32(g_packet, 20) == buffer::kInput);  // 1, the encoder INPUT port
  CHECK(GetU32(g_packet, 24) == 2u);              // num_planes
  CHECK(GetU32(g_packet, 28) == 512u);            // Y stride_multiples
  CHECK(GetU32(g_packet, 32) == 16384u);          // Y max_stride
  CHECK(GetU32(g_packet, 36) == 512u);            // Y min_plane_buffer_height_multiple
  CHECK(GetU32(g_packet, 40) == 256u);            // Y buffer_alignment
  CHECK(GetU32(g_packet, 44) == 512u);            // UV stride_multiples
  CHECK(GetU32(g_packet, 48) == 16384u);          // UV max_stride
  CHECK(GetU32(g_packet, 52) == 256u);            // UV min_plane_buffer_height_multiple
  CHECK(GetU32(g_packet, 56) == 256u);            // UV buffer_alignment
  CHECK(EncodeSetInputPlaneActualConstraints(g_packet, sizeof(g_packet), kFakeSid,
                                             0u, 512u, 512u, 256u) == kHfiErrBadValue);
  CHECK(EncodeSetInputPlaneActualConstraints(g_packet, 59u, kFakeSid, 512u, 512u, 512u,
                                             256u) == kHfiErrNoSpace);

  // ---- 13) GET_PROPERTY for a single property: 20 B ----------------------
  // Same arithmetic as SET_PROPERTY (hfi_packetization.c:642-646): sizeof(pkt) = 20.
  written = EncodeGetSessionProperty(g_packet, sizeof(g_packet), kFakeSid,
                                     prop::kParamBufferSizeMinimum);
  CHECK(written == 20);
  CHECK(GetU32(g_packet, 0) == 20u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionGetProperty);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 1u);
  CHECK(GetU32(g_packet, 16) == prop::kParamBufferSizeMinimum);
  CHECK(EncodeGetSessionProperty(g_packet, sizeof(g_packet), kFakeSid, 0u) ==
        kHfiErrBadValue);
  CHECK(EncodeGetSessionProperty(g_packet, 19u, kFakeSid, 0x1001u) == kHfiErrNoSpace);

  // ---- 14) 64-byte uncompressed plane0 ETB ------------------------------
  FrameBufferParams frame;
  memset(&frame, 0, sizeof(frame));
  frame.timestamp = 0x1122334455667788ull;
  frame.flags = 0u;               // a normal encoder input frame: no ENDOFFRAME
  frame.offset = 32u;
  frame.alloc_len = 4718592u;     // 1080p linear NV12, 512 geometry
  frame.filled_len = 100u;
  frame.input_tag = 0x77u;
  frame.packet_buffer = 0x00900000u;
  frame.extra_data_buffer = 0u;

  memset(g_packet, 0x5A, sizeof(g_packet));
  written = EncodeSessionEmptyBufferUncompressedPlane0(g_packet, sizeof(g_packet),
                                                      kFakeSid, frame);
  CHECK(written == 64);
  CHECK(GetU32(g_packet, 0) == 64u);
  CHECK(GetU32(g_packet, 4) == cmd::kSessionEmptyBuffer);
  CHECK(GetU32(g_packet, 8) == kFakeSid);
  CHECK(GetU32(g_packet, 12) == 0u);           // view_id, NOT time_stamp_hi
  CHECK(GetU32(g_packet, 16) == 0x11223344u);  // time_stamp_hi
  CHECK(GetU32(g_packet, 20) == 0x55667788u);  // time_stamp_lo
  CHECK(GetU32(g_packet, 24) == 0u);           // flags
  CHECK(GetU32(g_packet, 28) == 0u);           // mark_target
  CHECK(GetU32(g_packet, 32) == 0u);           // mark_data
  CHECK(GetU32(g_packet, 36) == 4718592u);     // alloc_len   (before filled_len)
  CHECK(GetU32(g_packet, 40) == 100u);         // filled_len
  CHECK(GetU32(g_packet, 44) == 32u);          // offset      (after filled_len)
  CHECK(GetU32(g_packet, 48) == 0x77u);        // input_tag
  CHECK(GetU32(g_packet, 52) == 0x00900000u);  // packet_buffer
  CHECK(GetU32(g_packet, 56) == 0u);           // extra_data_buffer
  CHECK(GetU32(g_packet, 60) == 0u);           // rgData[0]

  // The decode path still produces the 60-byte compressed packet: same property ids,
  // different offsets.  Keeping both alive is the whole point of the split.
  written = EncodeSessionEmptyBuffer(g_packet, sizeof(g_packet), kFakeSid, frame);
  CHECK(written == 60);
  CHECK(GetU32(g_packet, 0) == 60u);
  CHECK(GetU32(g_packet, 12) == 0x11223344u);  // compressed: ts_hi at 12
  CHECK(GetU32(g_packet, 32) == 32u);          // ... offset at 32
  CHECK(GetU32(g_packet, 36) == 4718592u);     // ... alloc_len at 36
  CHECK(GetU32(g_packet, 40) == 100u);         // ... filled_len at 40

  // Rejections: no address, short buffer, null buffer.
  FrameBufferParams bad = frame;
  bad.packet_buffer = 0u;
  CHECK(EncodeSessionEmptyBufferUncompressedPlane0(g_packet, sizeof(g_packet), kFakeSid,
                                                   bad) == kHfiErrBadValue);
  CHECK(EncodeSessionEmptyBufferUncompressedPlane0(g_packet, 63u, kFakeSid, frame) ==
        kHfiErrNoSpace);
  CHECK(EncodeSessionEmptyBufferUncompressedPlane0(nullptr, sizeof(g_packet), kFakeSid,
                                                   frame) == kHfiErrInvalid);

  // EOS on the last frame is the only flag an encoder ETB ever carries here.
  frame.flags = flags::kEos;
  CHECK(EncodeSessionEmptyBufferUncompressedPlane0(g_packet, sizeof(g_packet), kFakeSid,
                                                   frame) == 64);
  CHECK(GetU32(g_packet, 24) == flags::kEos);

  // ---- 15) 76-byte encoder (compressed) FBD, built word by word ----------
  // The offsets below are the contract: err@20 flags@24 stats@36 offset@40
  // alloc@44 filled@48 input_tag@52 output_tag@56 picture@60 pktbuf@64 extra@68.
  uint32_t words[19];
  memset(words, 0, sizeof(words));
  words[0] = 76u;
  words[1] = msg::kSessionFillBufferDone;
  words[2] = kFakeSid;
  words[3] = 0x00000000u;  // ts_hi
  words[4] = 0xCAFEF00Du;  // ts_lo
  words[5] = 0u;           // error_type
  words[6] = flags::kEndOfFrame | flags::kSyncFrame;
  words[9] = 0xBEEFu;      // stats
  words[10] = 0x40u;       // offset
  words[11] = 1961984u;    // alloc_len (1080p HEVC sizeimage)
  words[12] = 1234u;       // filled_len
  words[13] = 0x11u;       // input_tag
  words[14] = 0x22u;       // output_tag
  words[15] = picture::kIdr;
  words[16] = 0x00C00000u;  // packet_buffer
  words[17] = 0u;           // extra_data_buffer
  words[18] = 0u;           // rgData[0]
  memcpy(g_response, words, sizeof(words));

  HfiResponse response;
  CHECK(ParseResponse(g_response, 76u, &response) == kHfiOk);
  CHECK(response.kind == HfiResponseKind::kSessionFillBufferDone);
  CHECK(response.size == 76u);
  CHECK(response.sid == kFakeSid);
  CHECK(response.buffer.is_compressed == 1u);
  CHECK(response.error == 0u);
  CHECK(response.buffer.flags == (flags::kEndOfFrame | flags::kSyncFrame));
  CHECK(response.buffer.stats == 0xBEEFu);
  CHECK(response.buffer.offset == 0x40u);
  CHECK(response.buffer.alloc_len == 1961984u);
  CHECK(response.buffer.filled_len == 1234u);
  CHECK(response.buffer.input_tag == 0x11u);
  CHECK(response.buffer.output_tag == 0x22u);
  CHECK(response.buffer.picture_type == picture::kIdr);
  CHECK(response.buffer.packet_buffer == 0x00C00000u);
  CHECK(response.buffer.extra_data_buffer == 0u);
  CHECK(response.buffer.timestamp == 0xCAFEF00Du);
  // Encoder FBD has no stream_id/view_id/frame geometry: those must stay untouched
  // instead of being read out of the timestamp words.
  CHECK(response.buffer.stream_id == 0u);
  CHECK(response.buffer.view_id == 0u);
  CHECK(response.buffer.frame_width == 0u);
  CHECK(response.buffer.frame_height == 0u);
  CHECK(response.buffer.input_tag2 == 0u);

  // Bitstream extraction = packet_buffer + offset, length filled_len.
  CHECK(response.buffer.packet_buffer + response.buffer.offset == 0x00C00040u);

  // A standalone CODECCONFIG buffer (SPS/PPS, no picture) must survive the same path.
  words[6] = flags::kCodecConfig;
  words[10] = 0u;
  words[12] = 48u;
  words[15] = 0u;
  memcpy(g_response, words, sizeof(words));
  CHECK(ParseResponse(g_response, 76u, &response) == kHfiOk);
  CHECK(response.buffer.is_compressed == 1u);
  CHECK(response.buffer.flags == flags::kCodecConfig);
  CHECK(response.buffer.filled_len == 48u);
  CHECK(response.buffer.picture_type == 0u);

  // ---- 16) the 104-byte decoder FBD must not regress --------------------
  uint32_t decoder_length = BuildFillBufferDoneDecoder(g_response, kFakeSid,
                                                       hfierr::kNone, 0x77u, 0x00A00000u,
                                                       1920u, 1080u, 0x1234ull, 350u);
  CHECK(decoder_length == 104u);
  CHECK(ParseResponse(g_response, decoder_length, &response) == kHfiOk);
  CHECK(response.buffer.is_compressed == 0u);
  CHECK(response.buffer.stream_id == 0u);
  CHECK(response.buffer.view_id == 0u);
  CHECK(response.buffer.frame_width == 1920u);
  CHECK(response.buffer.frame_height == 1080u);
  CHECK(response.buffer.alloc_len == 1024u);
  CHECK(response.buffer.filled_len == 350u);
  CHECK(response.buffer.output_tag == 0x77u);
  CHECK(response.buffer.packet_buffer == 0x00A00000u);
  CHECK(response.buffer.timestamp == 0x1234ull);
  CHECK(response.error == hfierr::kNone);

  // 76 is the encoder shape and nothing else; one word short is truncated.
  memcpy(g_response, words, sizeof(words));
  g_response[0] = 72u;
  CHECK(ParseResponse(g_response, 72u, &response) == kHfiErrTruncated);
}

}  // namespace

int main() {
  TestLayoutConstants();
  TestEncodeSysCommands();
  TestEncodeSessionCommands();
  TestEncodeProperties();
  TestEncodeBufferCommands();
  TestParseSystemResponses();
  TestParseSessionResponses();
  TestParseEvents();
  TestParseNeverOverreads();
  TestQueueInit();
  TestQueueSinglePacket();
  TestQueueWrap();
  TestQueueFull();
  TestQueueDefence();
  TestEndToEndH264Session();
  TestDebugQueue();
  TestV130SplitModeAndEncoders();
  TestParseSysInitCapabilities();
  TestParseSequenceChangedWithInputCrop();
  TestM50EncodeContract();

  if (g_failures == 0) {
    printf("PASS: %d checks\n", g_checks);
    return 0;
  }
  printf("FAILED: %d of %d checks\n", g_failures, g_checks);
  return 1;
}
