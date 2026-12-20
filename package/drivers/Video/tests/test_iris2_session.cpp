// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_iris2_session.cpp - host-side tests for the IRIS2 bring-up sequence, the decode
 * session state machine, the built-in H.264 self-test and the `video.*` console family.
 *
 * WHAT MAKES THIS A REAL TEST
 * ---------------------------
 * A mock IRIS2 firmware sits behind the HwTransport vtable: it owns the vidc MMIO
 * window, answers SYS_INIT / SYS_IMAGE_VERSION / SESSION_INIT / BUFFER_REQUIREMENTS,
 * consumes the CMDQ through the *same* iris2::Iris2QueueTable the device writes, and
 * pushes HFI 4xx responses back into the MSGQ in the wire format
 * hfi_response_handler.c parses.  So the code under test is byte-for-byte the code that
 * will run on the dagu, and the assertions are about HFI packets, not about a stub.
 *
 * Aside from the source is included, not linked
 * ---------------------------------------------
 * `DAGU_VIDEO_TEST_BUNDLE` is defined unconditionally below and the three kernel
 * translation units are #included.  Two reasons: tests/run-host-tests.sh only adds
 * -Iinclude/-Icodec/-Ihfi (not -Ikernel) to its link line, and building the exact same
 * bytes the kernel build compiles is the point.  The .o + nm static-constructor gate is
 * a separate, manual step (see the report), so nothing here is taken on trust.
 *
 * Scenarios
 *   boot happy path (PAS -> CTRL_STATUS=0x100 -> SYS_INIT -> version string)
 *   CTRL_STATUS == 0xFE ("invalid setting for UC_REGION") + SFR text dump
 *   SYS_INIT never answered -> bounded timeout, not a hang
 *   full H.264 decode: Boot -> RunH264SelfTest (PASS, exact plane CRC) -> Shutdown
 *   SEQUENCE_CHANGED_INSUFFICIENT -> output buffers grow, SET_BUFFERS re-sent, FBD lands
 *   SESSION_ERROR during decode -> self-test FAILs instead of claiming success
 *   `video.status` / `video.selftest` / `video.shutdown` / unknown / non-video command
 *
 * This file may use <stdio.h>/<stdlib.h>; the code under test may not.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DAGU_VIDEO_HOST_TEST 1

#include "../core/Iris2Device.h"
#include "../codec/H264/Iris2SelfTest.h"
#include "../codec/H264/Iris2SelfTest1080p.h"
#include "../codec/H264/Iris2EncSelfTest.h"
#include "../core/DaguVideoEntry.h"

// The three kernel TUs, compiled into this one object (see the note above).
#include "../core/Iris2Device.cpp"
#include "../codec/H264/Iris2SelfTest.cpp"
// M5.0 Wave 2: the hardware-encode self-test + `video.enctest`.  Included (not linked)
// for the same reason as the two above: it must be the exact bytes the kernel builds.
#include "../codec/H264/Iris2EncSelfTest.cpp"
#include "../core/DaguVideoEntry.cpp"

// The optional IOKit-facing half (M2 Wave 2: AppleD5500) is a weak import in the module, and the
// host build links no such archive.  Defining it here both satisfies the Mach-O link and lets the
// test observe *when* the module hands over: only after a successful opt-in bring-up, never on
// the idle path.  The kernel build has no definition -- that is the whole point of the weak import.
static unsigned g_publish_calls = 0u;
extern "C" void dagu_video_service_publish(void) { g_publish_calls++; }

using namespace dagu_video;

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
// Log capture: the device's Log() sink, so assertions can be about printed text.
// ---------------------------------------------------------------------------
constexpr uint32_t kMaxLogLines = 256u;
struct LogCap {
  char lines[kMaxLogLines][200];
  uint32_t count;
};

void CaptureLog(void* ctx, const char* line) {
  LogCap* cap = static_cast<LogCap*>(ctx);
  if (cap == nullptr || line == nullptr || cap->count >= kMaxLogLines) return;
  snprintf(cap->lines[cap->count], sizeof(cap->lines[0]), "%s", line);
  cap->count++;
}

bool LogContains(const LogCap& cap, const char* needle) {
  for (uint32_t i = 0; i < cap.count; ++i) {
    if (strstr(cap.lines[i], needle) != nullptr) return true;
  }
  return false;
}

// Exact count of captured lines containing `needle`.  A throttled log needs "exactly
// N lines", not "at least one": the v148b ETB regression was a gate that never closed.
uint32_t CountLogContains(const LogCap& cap, const char* needle) {
  uint32_t hits = 0u;
  for (uint32_t i = 0; i < cap.count; ++i) {
    if (strstr(cap.lines[i], needle) != nullptr) hits++;
  }
  return hits;
}

void ResetLog(LogCap* cap) {
  if (cap == nullptr) return;
  cap->count = 0;
  memset(cap->lines, 0, sizeof(cap->lines));
}

// ---------------------------------------------------------------------------
// Mock IRIS2 firmware
// ---------------------------------------------------------------------------
constexpr uint32_t kWindowBytes = 0x100000u;  // vidc@aa00000, 1 MiB
constexpr uint32_t kMaxAllocs = 96u;
constexpr uint32_t kFwQueueWords = iris2::kQueueSizeWords;

// Behaviour switches, one per scenario.
struct MockMode {
  UINT32 boot_status;        // value firmware writes to CTRL_STATUS on CTRL_INIT
  UINT32 sfr_on_error;       // write the SFR fault text before that status
  UINT32 ignore_sys_init;    // never answer SYS_INIT -> timeout path
  UINT32 answer_version;     // 1 = answer SYS_IMAGE_VERSION
  UINT32 seq_resize;         // 1 = emit SEQ_CHANGED_INSUFFICIENT before the FBD
  UINT32 session_error;      // 1 = emit HFI_EVENT_SESSION_ERROR on the first ETB
  UINT32 sys_error;          // 1 = emit HFI_EVENT_SYS_ERROR (with SFR text) on the ETB
  UINT32 resize_width;       // sequence-change geometry
  UINT32 resize_height;
  UINT32 resize_fw_min;      // DPB_COUNTS.fw_min_cnt carried by the event
  UINT32 resize_crop;        // 1 = also carry HFI_INDEX_EXTRADATA_INPUT_CROP
  // Buffer flags the firmware stamps on its responses.  0 keeps the historical mock
  // defaults (EBD flags 0, FBD flags == HFI_BUFFERFLAG_ENDOFFRAME).  The v151 hardware
  // logs show 4K30 HEVC EBDs carrying flags=0x1 on every single frame, and a keyframe
  // FBD carrying HFI_BUFFERFLAG_SYNCFRAME (0x20), so both are scriptable here.
  UINT32 ebd_flags;
  UINT32 fbd_flags;
  // M5.0 Wave 2 encoder: the firmware answers the first encode frame with a SEPARATE
  // CODECCONFIG FBD (SPS/PPS only, flags 0x80) followed by the IDR FBD, which is one of
  // the two behaviours spec 4.5 says we must accept.  0 = the merged form (SPS/PPS in
  // the IDR buffer), which is what VENC_SYNC_FRAME_SEQUENCE_HEADER=1 normally produces.
  UINT32 enc_codecconfig_split;
};

// Everything the fake firmware captured from the ENCODER side of the wire.  One struct
// per Mock, zeroed by MockInit, so a driver that drops a property (or sends a decoder
// property on an encode session) fails an assertion instead of quietly encoding nothing.
struct MockEnc {
  UINT32 sess_domain;         // 1 = kEncoder (last ENCODER init; decode loopback ignored)
  UINT32 sess_codec;
  UINT32 init_count;          // encoder SESSION_INITs seen
  UINT32 fs_in_seen, fs_in_w, fs_in_h;
  UINT32 fs_out_seen, fs_out_w, fs_out_h;
  UINT32 frame_rate_seen, frame_rate, frame_rate_buf;
  UINT32 fmt_in_seen, fmt_in;
  UINT32 plane_seen, plane_y_stride, plane_y_scanlines, plane_uv_stride, plane_uv_scanlines;
  UINT32 work_mode_seen, work_mode;
  UINT32 work_route_seen, work_route;
  UINT32 profile_seen, profile, level;
  UINT32 rc_seen, rc;
  UINT32 bitrate_seen, bitrate, bitrate_layer;
  UINT32 nal_seen, nal;
  UINT32 idr_seen, idr_period;
  UINT32 intra_seen, pframes, bframes;
  UINT32 seq_hdr_seen, seq_hdr;
  UINT32 count_in_seen, count_in, min_in;
  UINT32 count_out_seen, count_out, min_out;
  UINT32 min_out_seen, min_out_size;
  UINT32 sync_frame_req;      // REQUEST_SYNC_FRAME (payload-less 20-byte property)
  UINT32 sync_prop_len;       // its wire size: must be 20, never 24
  UINT32 internal_mask;       // bit0 PERSIST(4), bit1 SCRATCH(6), bit2 SCRATCH1(7),
                              // bit3 SCRATCH2(8)
  UINT32 set_buffers_input;   // must stay 0: an encoder never SET_BUFFERS an input port
  UINT32 set_buffers_output;  // must stay 0: IRIS2 runs dynamic output buffers
  UINT32 etb_count;
  UINT32 etb_len;             // must be 64 (uncompressed plane0), never 60
  UINT32 etb_view_id;
  UINT32 etb_alloc, etb_filled, etb_offset, etb_tag, etb_iova;
  UINT32 ftb_count;
  UINT32 ftb_len;             // must be 44
  UINT32 ftb_stream_id;       // must be 0 (HFI_BUFFER_OUTPUT)
  UINT32 ftb_alloc, ftb_iova;
  UINT32 fbd_sent;
  UINT32 violations;
};

// Everything the fake firmware saw on the wire.  The test asserts on this, so a driver
// change that drops a property fails loudly instead of quietly decoding nothing.
struct MockProps {
  UINT32 frame_size_input_w, frame_size_input_h;
  UINT32 frame_size_opb_w, frame_size_opb_h;
  UINT32 frame_size_on_output;    // must stay 0: FRAME_SIZE(HFI_BUFFER_OUTPUT) is illegal
  UINT32 frame_rate_seen;         // must stay 0: no CONFIG_FRAME_RATE on a decoder
  UINT32 fmt_opb;                 // must be NV12
  UINT32 fmt_dpb;                 // must be NV12_UBWC
  UINT32 multistream_opb_seen, multistream_opb;
  UINT32 multistream_dpb_seen, multistream_dpb;
  UINT32 work_mode;
  UINT32 work_route;
  UINT32 sys_debug_seen;     // HFI_CMD_SYS_SET_PROPERTY(HFI_PROPERTY_SYS_DEBUG_CONFIG)
  UINT32 sys_debug_mask;
  UINT32 sys_debug_mode;
  UINT32 profile_seen;
  UINT32 profile;
  UINT32 level;
  UINT32 count_dpb, count_opb;
  UINT32 min_dpb, min_opb;
  UINT32 plane_y_stride, plane_y_scanlines, plane_uv_stride, plane_uv_scanlines;
  UINT32 set_buffers_input, set_buffers_output, set_buffers_output2;
  UINT32 internal_mask;      // bit0 PERSIST_1(5), bit1 SCRATCH(6), bit2 SCRATCH_1(7)
  UINT32 scratch1_size;      // last SET_BUFFERS(SCRATCH_1) size, for the resize check
  UINT32 get_buf_req_seen;   // must stay 0: IRIS2 answers it with SYS_ERROR 0xdeadbead
  UINT32 dup_ftb;            // duplicate in-flight FTB IOVA (the v132 fatal)
  UINT32 frame_size_input_reconfig;   // FRAME_SIZE(INPUT) during an output reconfig
  UINT32 scratch1_set_without_release;  // SET_BUFFERS(SCRATCH_1) over a live buffer
  UINT32 release_scratch1_seen;
  UINT32 scratch_set_without_release;   // SET_BUFFERS(SCRATCH) over a live buffer
  UINT32 release_scratch_seen;
  UINT32 scratch_iova_reused;           // SCRATCH re-registered with its old IOVA
  UINT32 scratch_missing_at_continue;   // CONTINUE with a detached SCRATCH/SCRATCH_1
  UINT32 violations;         // protocol violations the firmware rejected
};

struct Alloc {
  VOID* va;
  UINT64 dma;
  UINT32 size;
};

struct Mock {
  UINT32* regs;              // the MMIO window, one u32 per register
  UINT8* uc;                 // the ucregion the device asked for
  UINT64 uc_dma;
  UINT32 uc_size;
  iris2::Iris2QueueTable queue;
  UINT32 queue_ready;
  Alloc allocs[kMaxAllocs];
  UINT32 alloc_count;
  UINT32 next_dma;           // monotonic: a freed slot's address is never reused
  MockMode mode;
  MockProps props;
  MockEnc enc;
  UINT32 sess_domain;        // domain of the most recent SESSION_INIT
  // Encoder output buffers the firmware still owns (presented by FTB, not yet completed).
  UINT32 enc_out_iova[16];
  UINT32 enc_out_count;
  // The bitstream the encoder mock returns (max: the built-in H.264 IDR, ~24.7 KiB).
  UINT8 enc_bs[32768];
  UINT32 opb_size;           // VENUS_BUFFER_SIZE(NV12) the host presented
  UINT32 dpb_size;           // VENUS_BUFFER_SIZE(NV12_UBWC) the host presented
  UINT32 last_opb_iova;      // most recently presented OPB (stream_id 1) FTB
  UINT32 last_dpb_iova;      // most recently presented DPB (stream_id 0) FTB
  UINT32 in_iova[8];
  UINT32 in_count;
  UINT32 ftb_count;
  UINT32 etb_count;
  UINT32 frames_done;
  UINT32 dpb_returns;
  UINT32 continue_count;
  UINT32 pending_frame;      // deliver the next OPB FTB as the decoded frame
  // Firmware-side buffer ownership.  An FTB IOVA stays here until its FBD (or a
  // FLUSH) returns it; presenting the same IOVA twice is the fatal error v132 hit.
  struct InFlight {
    UINT32 iova;
    UINT32 stream_id;
  };
  InFlight inflight[96];
  UINT32 inflight_count;
  UINT32 scratch1_registered;  // SET_BUFFERS(SCRATCH_1) without RELEASE_BUFFERS first
  UINT32 scratch1_size;
  UINT32 scratch1_iova;
  UINT32 scratch_registered;   // same, for SCRATCH (type 6, "bin buffers")
  UINT32 scratch_size;
  UINT32 scratch_iova;
  UINT32 scratch_released_iova;
  UINT32 release_scratch_count;
  UINT32 release_buffers_count;
  UINT32 release_scratch1_count;
  UINT32 flush_count;
  UINT32 reconfig_pending;     // an insufficient SEQ_CHANGED was emitted
  UINT32 sg_allocs;            // mem_alloc_sg calls (scatter-gather session DMA)
  UINT32 sg_frees;             // mem_free_sg calls
  UINT32 cache_maints;         // cache_maint calls
  // Exact last range the driver asked the transport to clean/invalidate.  A whole-buffer
  // flush every frame is the per-frame tax CacheMaintainRange() exists to remove, so the
  // test checks the byte count, not only the call.
  UINT64 last_cm_va;
  UINT32 last_cm_bytes;
  UINT32 cm_ranges;            // calls that carried a non-zero byte count
  // Command trace: lets the test assert ORDER (flush -> reconfig -> OPB -> CONTINUE ->
  // DPB), not merely that each command appeared somewhere.
  UINT32 trace_cmd[192];
  UINT32 trace_aux[192];
  UINT32 trace_len;
  UINT64 clock_us;
  UINT32 irq_armed;
  // OPP hooks (Iris2Power::SetOppLevel / ReadClockSnapshot behind the transport vtable).
  // `opp_rc` is what a rail vote answers, so a refusal (-16: both Active TCS busy) is
  // scriptable without any RPMh backend.
  UINT32 opp_set_count;
  UINT32 opp_last_level;
  INT32 opp_rc;
  UINT32 snapshot_reads;
  BOOL snapshot_ok;            // false = "not powered", the power layer's answer
  UINT32 snapshot_opp;
  LogCap* log;
};

inline UINT32 RegGet(Mock* m, UINT32 offset) { return m->regs[offset >> 2]; }
inline VOID RegSet(Mock* m, UINT32 offset, UINT32 value) { m->regs[offset >> 2] = value; }

UINT8* VaFor(Mock* m, UINT32 iova) {
  for (UINT32 i = 0; i < m->alloc_count; ++i) {
    const Alloc& a = m->allocs[i];
    if (iova >= a.dma && iova < a.dma + a.size) {
      return static_cast<UINT8*>(a.va) + (iova - static_cast<UINT32>(a.dma));
    }
  }
  return nullptr;
}

inline UINT32 PktU32(const UINT8* p, UINT32 offset) {
  UINT32 v = 0;
  memcpy(&v, p + offset, 4u);
  return v;
}
inline VOID PktPutU32(UINT8* p, UINT32 offset, UINT32 value) {
  memcpy(p + offset, &value, 4u);
}

// --- firmware-side ownership + command trace ------------------------------
VOID TraceCmd(Mock* m, UINT32 cmd, UINT32 aux) {
  if (m->trace_len >= 192u) return;
  m->trace_cmd[m->trace_len] = cmd;
  m->trace_aux[m->trace_len] = aux;
  m->trace_len++;
}

INT32 TraceFind(const Mock& m, UINT32 cmd, UINT32 aux, UINT32 from = 0u) {
  for (UINT32 i = from; i < m.trace_len; ++i) {
    if (m.trace_cmd[i] != cmd) continue;
    if (aux != 0xFFFFFFFFu && m.trace_aux[i] != aux) continue;
    return static_cast<INT32>(i);
  }
  return -1;
}

BOOL FwInflightHas(const Mock& m, UINT32 iova) {
  for (UINT32 i = 0; i < m.inflight_count; ++i) {
    if (m.inflight[i].iova == iova) return true;
  }
  return false;
}

VOID FwInflightAdd(Mock* m, UINT32 iova, UINT32 stream_id) {
  if (m->inflight_count >= 96u) return;
  m->inflight[m->inflight_count].iova = iova;
  m->inflight[m->inflight_count].stream_id = stream_id;
  m->inflight_count++;
}

VOID FwInflightRemove(Mock* m, UINT32 iova) {
  for (UINT32 i = 0; i < m->inflight_count; ++i) {
    if (m->inflight[i].iova != iova) continue;
    m->inflight[i] = m->inflight[m->inflight_count - 1u];
    m->inflight_count--;
    return;
  }
}

// --- firmware side of the queue -------------------------------------------
VOID FwPush(Mock* m, const UINT8* packet, UINT32 length) {
  if (m->queue_ready == 0u) return;
  const INT32 rc = m->queue.WriteQueue(iris2::kMsgQIndex, packet, length);
  if (rc < 0) {
    printf("mock: MSGQ write failed rc=%d len=%u\n", (int)rc, (unsigned)length);
  }
}

// The firmware's fault dump: [u32 bufSize][char text...] at SFR_ADDR.
VOID WriteSfrText(Mock* m, const char* text) {
  const UINT32 sfr_dma = RegGet(m, iris2::regs::kSfrAddr);
  UINT8* sfr = VaFor(m, sfr_dma);
  if (sfr == nullptr) return;
  const UINT32 buf_size = kDevSfrBytes;
  memcpy(sfr, &buf_size, 4u);
  memcpy(sfr + 4, text, strlen(text) + 1u);
}

// SYS_INIT_DONE carrying HFI_PROPERTY_PARAM_CODEC_SUPPORTED and
// ..._MAX_SESSIONS_SUPPORTED - the two properties ParseSysInitCapabilities extracts.
VOID SendSysInitDone(Mock* m, UINT32 error) {
  UINT8 pkt[40];
  memset(pkt, 0, sizeof(pkt));
  UINT32 num = 0u;
  UINT32 tail = 0u;
  if (error == 0u) {
    tail = 20u;
    num = 2u;
    PktPutU32(pkt, 16u, iris2::prop::kParamCodecSupported);
    PktPutU32(pkt, 20u, 0x00030001u);  // H.264 + HEVC decode
    PktPutU32(pkt, 24u, 0x00010001u);  // H.264 encode
    PktPutU32(pkt, 28u, iris2::prop::kParamMaxSessionsSupported);
    PktPutU32(pkt, 32u, 16u);
  }
  const UINT32 size = 16u + tail;
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSysInitDone);
  PktPutU32(pkt, 8u, error);
  PktPutU32(pkt, 12u, num);
  FwPush(m, pkt, size);
}

VOID SendImageVersion(Mock* m, const char* version) {
  char padded[32];
  memset(padded, 0, sizeof(padded));
  UINT32 n = 0;
  while (version[n] != '\0' && n < sizeof(padded) - 1u) {
    padded[n] = version[n];
    n++;
  }
  UINT8 pkt[16 + 8 + 32];
  memset(pkt, 0, sizeof(pkt));
  const UINT32 size = static_cast<UINT32>(sizeof(pkt));
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSysPropertyInfo);
  PktPutU32(pkt, 8u, 1u);  // num_properties
  PktPutU32(pkt, 12u, iris2::prop::kSysImageVersion);
  PktPutU32(pkt, 16u, static_cast<UINT32>(sizeof(padded)));  // string_size
  memcpy(pkt + 20, padded, sizeof(padded));
  FwPush(m, pkt, size);
}

// One BUFFER_REQUIREMENTS property record: [id][type][size][region][min][min_host]
// [actual][contiguous][alignment] = 4 + 32 bytes.  Real kona SESSION_INIT_DONE carries
// these; the driver must IGNORE them in split/dynamic mode and use its own geometry.
UINT32 PutBufferReq(UINT8* tail, UINT32 buffer_type, UINT32 size, UINT32 count_actual) {
  PktPutU32(tail, 0u, iris2::prop::kConfigBufferRequirements);
  PktPutU32(tail, 4u, buffer_type);
  PktPutU32(tail, 8u, size);
  PktPutU32(tail, 12u, 0u);
  PktPutU32(tail, 16u, 2u);
  PktPutU32(tail, 20u, 2u);
  PktPutU32(tail, 24u, count_actual);
  PktPutU32(tail, 28u, 0u);
  PktPutU32(tail, 32u, 4096u);
  return 36u;
}

UINT32 BufferReqTail(UINT8* tail) {
  UINT32 used = PutBufferReq(tail, iris2::buffer::kInput, 65536u, 2u);
  used += PutBufferReq(tail + used, iris2::buffer::kOutput, 8192u, 3u);
  return used;
}

VOID SendSessionInitDone(Mock* m, UINT32 sid, UINT32 error) {
  UINT8 pkt[24 + 128];
  memset(pkt, 0, sizeof(pkt));
  UINT32 tail = 0;
  if (error == 0u) tail = BufferReqTail(pkt + 24);
  const UINT32 size = 24u + tail;
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSysSessionInitDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, error);
  PktPutU32(pkt, 16u, (error == 0u) ? 2u : 0u);
  FwPush(m, pkt, size);
}

VOID SendPropertyInfo(Mock* m, UINT32 sid) {
  UINT8 pkt[20 + 128];
  memset(pkt, 0, sizeof(pkt));
  const UINT32 tail = BufferReqTail(pkt + 20);
  const UINT32 size = 20u + tail;
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSessionPropertyInfo);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 2u);
  FwPush(m, pkt, size);
}

// RELEASE_BUFFERS_DONE is a 20-byte packet ([size][type][sid][error][pad]); the 16-byte
// command-done shape is rejected by ParseResponse.
VOID SendReleaseBuffersDone(Mock* m, UINT32 sid) {
  UINT8 pkt[20];
  PktPutU32(pkt, 0u, 20u);
  PktPutU32(pkt, 4u, iris2::msg::kSessionReleaseBuffersDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 0u);
  PktPutU32(pkt, 16u, 0u);
  FwPush(m, pkt, 20u);
}

VOID SendSessionCmdDone(Mock* m, UINT32 sid, UINT32 type) {
  UINT8 pkt[16];
  PktPutU32(pkt, 0u, 16u);
  PktPutU32(pkt, 4u, type);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 0u);
  FwPush(m, pkt, 16u);
}

VOID SendFlushDone(Mock* m, UINT32 sid, UINT32 flush_type) {
  UINT8 pkt[20];
  PktPutU32(pkt, 0u, 20u);
  PktPutU32(pkt, 4u, iris2::msg::kSessionFlushDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 0u);
  PktPutU32(pkt, 16u, flush_type);
  FwPush(m, pkt, 20u);
}

VOID SendSessionEndDone(Mock* m, UINT32 sid) {
  UINT8 pkt[16];
  PktPutU32(pkt, 0u, 16u);
  PktPutU32(pkt, 4u, iris2::msg::kSysSessionEndDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 0u);
  FwPush(m, pkt, 16u);
}

VOID SendEbd(Mock* m, UINT32 sid, UINT32 tag, UINT32 buffer) {
  UINT8 pkt[84];
  memset(pkt, 0, sizeof(pkt));
  const UINT32 size = 84u;
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSessionEmptyBufferDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 0u);
  PktPutU32(pkt, 16u, 0u);
  PktPutU32(pkt, 20u, 0u);
  PktPutU32(pkt, 24u, tag);
  PktPutU32(pkt, 28u, buffer);
  PktPutU32(pkt, 36u, m->mode.ebd_flags);  // wire offset 36 == HfiBufferDoneView.flags
  FwPush(m, pkt, size);
}

// `stream_id` is 0 for a DPB return and 1 for the linear NV12 OPB frame.
VOID SendFbd(Mock* m, UINT32 sid, UINT32 stream_id, UINT32 width, UINT32 height,
             UINT32 tag, UINT32 buffer, UINT32 filled) {
  UINT8 pkt[104];
  memset(pkt, 0, sizeof(pkt));
  const UINT32 size = 104u;
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSessionFillBufferDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, stream_id);
  PktPutU32(pkt, 16u, 0u);   // view_id
  PktPutU32(pkt, 20u, 0u);   // error_type
  PktPutU32(pkt, 24u, 0u);   // ts hi
  PktPutU32(pkt, 28u, tag);  // ts lo
  PktPutU32(pkt, 32u, (m->mode.fbd_flags != 0u) ? m->mode.fbd_flags
                                                 : iris2::flags::kEndOfFrame);
  PktPutU32(pkt, 36u, 0u);
  PktPutU32(pkt, 40u, 0u);
  PktPutU32(pkt, 44u, 0u);
  PktPutU32(pkt, 48u, filled);
  PktPutU32(pkt, 52u, filled);
  PktPutU32(pkt, 56u, 0u);
  PktPutU32(pkt, 60u, width);
  PktPutU32(pkt, 64u, height);
  PktPutU32(pkt, 68u, 0u);
  PktPutU32(pkt, 72u, 0u);
  PktPutU32(pkt, 76u, tag);     // input_tag
  PktPutU32(pkt, 80u, tag);     // input_tag2
  PktPutU32(pkt, 84u, tag);     // output_tag
  PktPutU32(pkt, 88u, iris2::picture::kIdr);
  PktPutU32(pkt, 92u, buffer);  // packet_buffer
  PktPutU32(pkt, 96u, 0u);
  PktPutU32(pkt, 100u, 0u);
  FwPush(m, pkt, size);
}

// SEQ_CHANGED with a [FRAME_SIZE][...] tail.  `insufficient` picks the
// HFI_EVENT_SESSION_SEQUENCE_CHANGED event_data1 that means "resources too small".
VOID SendSequenceChanged(Mock* m, UINT32 sid, UINT32 width, UINT32 height,
                         UINT32 insufficient, UINT32 fw_min = 0u) {
  UINT8 pkt[28 + 96];
  memset(pkt, 0, sizeof(pkt));
  UINT32 tail = 0;
  UINT32 num = 0;
  PktPutU32(pkt + 24 + tail, 0u, iris2::prop::kParamFrameSize);
  PktPutU32(pkt + 24 + tail, 4u, iris2::buffer::kOutput);
  PktPutU32(pkt + 24 + tail, 8u, width);
  PktPutU32(pkt + 24 + tail, 12u, height);
  tail += 16u;
  num++;
  if (m->mode.resize_crop != 0u) {
    // HFI_INDEX_EXTRADATA_INPUT_CROP: 7 * u32 = 28 B (vidc_hfi.h:764).  It sits between
    // FRAME_SIZE and DPB_COUNTS in a real kona SEQ_CHANGED tail, so it proves the walker
    // still reaches dpb_fw_min_cnt instead of stopping on an unknown property.
    PktPutU32(pkt + 24 + tail, 0u, iris2::prop::kIndexExtradataInputCrop);
    PktPutU32(pkt + 24 + tail, 4u, 0u);       // left
    PktPutU32(pkt + 24 + tail, 8u, 0u);       // top
    PktPutU32(pkt + 24 + tail, 12u, width);   // right
    PktPutU32(pkt + 24 + tail, 16u, height);  // bottom
    PktPutU32(pkt + 24 + tail, 20u, width);   // width
    PktPutU32(pkt + 24 + tail, 24u, height);  // height
    tail += 32u;
    num++;
  }
  if (fw_min != 0u) {
    // HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS: [max_dpb][ref][dec_buf][reorder][fw_min]
    PktPutU32(pkt + 24 + tail, 0u, iris2::prop::kParamVdecDpbCounts);
    PktPutU32(pkt + 24 + tail, 4u, fw_min);
    PktPutU32(pkt + 24 + tail, 8u, fw_min > 1u ? fw_min - 1u : 1u);
    PktPutU32(pkt + 24 + tail, 12u, fw_min);
    PktPutU32(pkt + 24 + tail, 16u, 0u);
    PktPutU32(pkt + 24 + tail, 20u, fw_min);
    tail += 24u;
    num++;
  }
  const UINT32 size = 24u + tail;
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kEventNotify);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, iris2::event::kSessionSequenceChanged);
  PktPutU32(pkt, 16u, insufficient ? iris2::eventdata::kSequenceChangedInsufficient
                                   : iris2::eventdata::kSequenceChangedSufficient);
  PktPutU32(pkt, 20u, num);  // num_properties (event_data2)
  FwPush(m, pkt, size);
}

VOID SendSessionError(Mock* m, UINT32 sid, UINT32 error) {
  UINT8 pkt[28];
  PktPutU32(pkt, 0u, 28u);
  PktPutU32(pkt, 4u, iris2::msg::kEventNotify);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, iris2::event::kSessionError);
  PktPutU32(pkt, 16u, error);
  PktPutU32(pkt, 20u, 0u);
  PktPutU32(pkt, 24u, 0u);
  FwPush(m, pkt, 28u);
}

VOID SendSysError(Mock* m, UINT32 code) {
  UINT8 pkt[28];
  PktPutU32(pkt, 0u, 28u);
  PktPutU32(pkt, 4u, iris2::msg::kEventNotify);
  PktPutU32(pkt, 8u, 0u);
  PktPutU32(pkt, 12u, iris2::event::kSysError);
  PktPutU32(pkt, 16u, code);
  PktPutU32(pkt, 20u, 0u);
  PktPutU32(pkt, 24u, 0u);
  FwPush(m, pkt, 24u + 4u);
}

// One hfi_msg_sys_debug_packet into the DBGQ:
//   [size][type][msg_type][msg_size][ts_hi][ts_lo][rg_msg_data...]
VOID SendDebug(Mock* m, UINT32 msg_type, const char* text) {
  if (m->queue_ready == 0u || text == nullptr) return;
  UINT8 pkt[24 + 200];
  memset(pkt, 0, sizeof(pkt));
  UINT32 n = static_cast<UINT32>(strlen(text));
  if (n > 160u) n = 160u;
  // The HFI ring moves 32-bit words: the declared size must be 4-byte aligned while
  // msg_size keeps the exact text length.
  const UINT32 size = 24u + ((n + 3u) & ~3u);
  PktPutU32(pkt, 0u, size);
  PktPutU32(pkt, 4u, iris2::msg::kSysDebug);
  PktPutU32(pkt, 8u, msg_type);
  PktPutU32(pkt, 12u, n);   // msg_size
  PktPutU32(pkt, 16u, 0u);  // ts hi
  PktPutU32(pkt, 20u, 0u);  // ts lo
  memcpy(pkt + 24u, text, n);
  if (m->queue.WriteQueue(iris2::kDbgQIndex, pkt, size) < 0) {
    printf("mock: DBGQ write failed len=%u\n", (unsigned)size);
  }
}

// A new session starts from a clean internal-buffer registry.  The driver never sends
// RELEASE_BUFFERS for an orderly session end (the firmware drops them with the session),
// so without this the next session's SET_BUFFERS(SCRATCH/SCRATCH_1) would look like a
// re-registration over a live buffer and be rejected with 0x1008.
VOID ResetInternalRegistration(Mock* m) {
  m->scratch_registered = 0u;
  m->scratch1_registered = 0u;
  m->scratch_released_iova = 0u;
}

// A new session starts from a clean property slate: a previous session's FRAME_SIZE
// must not leak into the next decode (it would mis-size the FBD the mock delivers).
VOID ResetSessionProps(Mock* m) {
  m->props.internal_mask = 0u;
  m->props.frame_size_input_w = 0u;
  m->props.frame_size_input_h = 0u;
  m->props.frame_size_opb_w = 0u;
  m->props.frame_size_opb_h = 0u;
  m->props.count_dpb = 0u;
  m->props.count_opb = 0u;
  m->props.min_dpb = 0u;
  m->props.min_opb = 0u;
  m->props.profile_seen = 0u;
  m->props.profile = 0u;
  m->props.level = 0u;
  m->last_opb_iova = 0u;
  m->last_dpb_iova = 0u;
}

VOID RejectSession(Mock* m, UINT32 sid, UINT32 error) {
  m->props.violations++;
  SendSessionError(m, sid, error);
}

// The I_PCM sample the built-in stream declares: macroblock n is 0x18 + 3*n, Cb 0x40,
// Cr 0x80.  Written into the OPB with the geometry the driver NEGOTIATED (the 1x1
// COLOR_FMT_NV12_128 multiples it sent on PLANE_ACTUAL_CONSTRAINTS), so the chroma plane
// starts at y_stride * y_scanlines - for 128x128 that is 128*128 = 16384, NOT
// stride*height and not the old 512-aligned 262144.
VOID FillNv12FromStream(Mock* m, UINT32 iova, UINT32 width, UINT32 height) {
  UINT8* base = VaFor(m, iova);
  if (base == nullptr) return;
  const UINT32 stride_align = (m->props.plane_y_stride != 0u) ? m->props.plane_y_stride : 128u;
  const UINT32 scan_align =
      (m->props.plane_y_scanlines != 0u) ? m->props.plane_y_scanlines : 32u;
  const UINT32 uv_align =
      (m->props.plane_uv_scanlines != 0u) ? m->props.plane_uv_scanlines : 16u;
  const UINT32 stride = (width + stride_align - 1u) & ~(stride_align - 1u);
  const UINT32 scanlines = (height + scan_align - 1u) & ~(scan_align - 1u);
  const UINT32 uv_scanlines =
      (((height + 1u) / 2u) + uv_align - 1u) & ~(uv_align - 1u);
  const UINT32 y_bytes = stride * scanlines;
  // Never write past the buffer the driver actually presented: a mismatch here used to
  // scribble over the next heap allocation instead of failing loudly.
  if (m->opb_size == 0u || y_bytes + stride * uv_scanlines > m->opb_size) return;
  for (UINT32 y = 0; y < height; ++y) {
    for (UINT32 x = 0; x < width; ++x) {
      const UINT32 mb = (y / 16u) * (width / 16u) + (x / 16u);
      base[y * stride + x] = static_cast<UINT8>(0x18u + (mb % kSelfTestMbCount) * 3u);
    }
  }
  UINT8* uv = base + y_bytes;
  for (UINT32 row = 0; row < height / 2u; ++row) {
    for (UINT32 x = 0; x < width; ++x) {
      uv[row * stride + x] = ((x & 1u) == 0u) ? 0x40u : 0x80u;
    }
  }
}

// Full-frame delivery: the OPB frame plus one DPB return, so the driver's FBD demux is
// exercised on every single frame rather than only in a dedicated scenario.
VOID DeliverFrame(Mock* m, UINT32 sid, UINT32 opb_iova, UINT32 w, UINT32 h) {
  if (opb_iova == 0u || w == 0u || h == 0u) return;
  FillNv12FromStream(m, opb_iova, w, h);
  FwInflightRemove(m, opb_iova);
  m->frames_done++;
  SendFbd(m, sid, iris2::stream_id::kOutput2, w, h, 0xDA600001u, opb_iova,
          w * h * 3u / 2u);
  if (m->last_dpb_iova != 0u) {
    m->dpb_returns++;
    FwInflightRemove(m, m->last_dpb_iova);
    SendFbd(m, sid, iris2::stream_id::kOutput, 0u, 0u, 0u, m->last_dpb_iova, 0u);
  }
}

// ---------------------------------------------------------------------------
// M5.0 Wave 2: the encoder half of the mock firmware
// ---------------------------------------------------------------------------
//
// The bitstream the mock returns is REAL Annex-B for H.264 (the package's own built-in
// 128x128 I_PCM IDR, so the NAL scanner is exercised on genuine bytes) and a minimal but
// structurally legal VPS/SPS/PPS/IDR for HEVC (this mock has no HEVC decoder, and the
// loopback in the host test only checks that the encoded bytes reach the decoder and
// produce a non-empty frame; the real decodability of HEVC is a hardware question).
UINT32 BuildMockEncBitstream(UINT32 codec, UINT8* dst, UINT32 cap) {
  if (dst == nullptr || cap < 8u) return 0u;
  if (codec == iris2::codec::kHevc) {
    // nal_unit_type in the header's top 6 bits, layer 0, temporal_id_plus1 = 1.
    const UINT32 types[4] = {32u, 33u, 34u, 19u};  // VPS, SPS, PPS, IDR_W_RADL
    UINT32 n = 0u;
    for (UINT32 i = 0; i < 4u; ++i) {
      if (n + 24u > cap) return n;
      dst[n++] = 0x00u;
      dst[n++] = 0x00u;
      dst[n++] = 0x00u;
      dst[n++] = 0x01u;
      dst[n++] = static_cast<UINT8>((types[i] << 1) & 0x7Eu);
      dst[n++] = 0x01u;
      for (UINT32 k = 0; k < 16u; ++k) {
        dst[n++] = static_cast<UINT8>(0x40u + k + i);
      }
    }
    return n;
  }
  SelfTestStream stream;
  if (!BuildSelfTestStream(&stream)) return 0u;
  UINT32 n = stream.size;
  if (n > cap) n = cap;
  memcpy(dst, stream.data, n);
  return n;
}

// One 76-byte encoder FILL_BUFFER_DONE (hfi_msg_session_fill_buffer_done_compressed).
VOID SendEncFbd(Mock* m, UINT32 sid, UINT32 flags, UINT32 offset, UINT32 filled,
                UINT32 input_tag, UINT32 output_tag, UINT32 picture_type, UINT32 buffer,
                UINT32 error) {
  UINT8 pkt[76];
  memset(pkt, 0, sizeof(pkt));
  PktPutU32(pkt, 0u, 76u);
  PktPutU32(pkt, 4u, iris2::msg::kSessionFillBufferDone);
  PktPutU32(pkt, 8u, sid);
  PktPutU32(pkt, 12u, 0u);   // time_stamp_hi
  PktPutU32(pkt, 16u, input_tag);
  PktPutU32(pkt, 20u, error);
  PktPutU32(pkt, 24u, flags);
  PktPutU32(pkt, 28u, 0u);   // mark_target
  PktPutU32(pkt, 32u, 0u);   // mark_data
  PktPutU32(pkt, 36u, 0u);   // stats
  PktPutU32(pkt, 40u, offset);
  PktPutU32(pkt, 44u, m->enc.ftb_alloc);
  PktPutU32(pkt, 48u, filled);
  PktPutU32(pkt, 52u, input_tag);
  PktPutU32(pkt, 56u, output_tag);
  PktPutU32(pkt, 60u, picture_type);
  PktPutU32(pkt, 64u, buffer);
  PktPutU32(pkt, 68u, 0u);   // extra_data_buffer
  PktPutU32(pkt, 72u, 0u);   // rgData[0]
  m->enc.fbd_sent++;
  FwPush(m, pkt, 76u);
}

// Write `len` bytes at `offset` of an encoder output buffer and complete it.
VOID EncCompleteFrame(Mock* m, UINT32 sid, UINT32 iova, UINT32 flags, UINT32 offset,
                      UINT32 len, UINT32 picture_type) {
  UINT8* base = VaFor(m, iova);
  if (base == nullptr) return;
  if (offset + len > m->enc.ftb_alloc) return;
  memcpy(base + offset, m->enc_bs, len);
  // The FBD hands the buffer back: forget the ownership or the next FTB on the same
  // IOVA looks like the v132 duplicate-FTB fatal.
  FwInflightRemove(m, iova);
  SendEncFbd(m, sid, flags, offset, len, m->enc.etb_tag, 0u, picture_type, iova, 0u);
}

// The encoder answers one ETB with one frame.  `split codecconfig` mode answers the very
// first frame with TWO FBDs (SPS/PPS buffer, then the IDR), because the driver has to
// join them (spec 4.5 case 1).
VOID EncDeliver(Mock* m, UINT32 sid) {
  if (m->enc_out_count == 0u) return;
  const UINT32 w = (m->enc.fs_out_w != 0u) ? m->enc.fs_out_w : 128u;
  const UINT32 h = (m->enc.fs_out_h != 0u) ? m->enc.fs_out_h : 128u;
  const UINT32 out_size = m->enc.ftb_alloc;
  UINT32 bs_len = BuildMockEncBitstream(m->enc.sess_codec, m->enc_bs, sizeof(m->enc_bs));
  if (bs_len == 0u || bs_len > out_size) bs_len = (bs_len > out_size) ? out_size : 1u;

  const BOOL first = (m->enc.fbd_sent == 0u);
  if (first && m->mode.enc_codecconfig_split != 0u) {
    // A separate CODECCONFIG buffer: SPS/PPS only, flags 0x80, no picture type.
    const UINT32 cfg_len = (bs_len > 8u) ? 8u : bs_len;
    const UINT32 cfg_iova = m->enc_out_iova[0];
    UINT8* base = VaFor(m, cfg_iova);
    if (base != nullptr) {
      memcpy(base, m->enc_bs, cfg_len);
      FwInflightRemove(m, cfg_iova);
      SendEncFbd(m, sid, iris2::flags::kCodecConfig, 0u, cfg_len, m->enc.etb_tag, 0u, 0u,
                 cfg_iova, 0u);
      // That buffer is free again; the driver re-presents it.
      for (UINT32 i = 1; i < m->enc_out_count; ++i) m->enc_out_iova[i - 1u] = m->enc_out_iova[i];
      m->enc_out_count--;
      if (m->enc_out_count == 0u) return;
    }
  }
  const UINT32 iova = m->enc_out_iova[0];
  for (UINT32 i = 1; i < m->enc_out_count; ++i) m->enc_out_iova[i - 1u] = m->enc_out_iova[i];
  m->enc_out_count--;
  EncCompleteFrame(m, sid, iova, iris2::flags::kEndOfFrame | iris2::flags::kSyncFrame, 0u,
                   bs_len, iris2::picture::kIdr);
  m->frames_done++;
  (VOID)w;
  (VOID)h;
}

// Encoder SET_PROPERTY.  Every case asserts what the spec's table 2 says the kernel sends;
// a decoder-only property on an encode session is a violation.
VOID HandleEncSetProperty(Mock* m, UINT32 sid, const UINT8* pkt, UINT32 length) {
  if (length < 20u) return;
  const UINT32 prop = PktU32(pkt, 16u);
  const UINT8* payload = pkt + 20u;
  const UINT32 plen = length - 20u;
  switch (prop) {
    case iris2::prop::kParamFrameSize: {
      if (plen < 12u) return;
      const UINT32 bt = PktU32(payload, 0u);
      const UINT32 w = PktU32(payload, 4u);
      const UINT32 h = PktU32(payload, 8u);
      if (w < 96u || h < 96u) {
        m->enc.violations++;
        SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        return;
      }
      if (bt == iris2::buffer::kInput) {
        m->enc.fs_in_seen = 1u;
        m->enc.fs_in_w = w;
        m->enc.fs_in_h = h;
      } else if (bt == iris2::buffer::kOutput) {
        // Required on an encoder (the DPB port does not exist), illegal on a decoder.
        m->enc.fs_out_seen = 1u;
        m->enc.fs_out_w = w;
        m->enc.fs_out_h = h;
      } else {
        m->enc.violations++;
        SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
      }
      return;
    }
    case iris2::prop::kConfigFrameRate: {
      if (plen < 8u) return;
      m->enc.frame_rate_seen = 1u;
      m->enc.frame_rate_buf = PktU32(payload, 0u);
      m->enc.frame_rate = PktU32(payload, 4u);
      return;
    }
    case iris2::prop::kParamUncompressedFormatSelect: {
      if (plen < 8u) return;
      if (PktU32(payload, 0u) == iris2::buffer::kInput) {
        m->enc.fmt_in_seen = 1u;
        m->enc.fmt_in = PktU32(payload, 4u);
      }
      return;
    }
    case iris2::prop::kParamUncompressedPlaneActualConstraintsInfo: {
      if (plen < 40u) return;
      if (PktU32(payload, 0u) != iris2::buffer::kInput) {
        m->enc.violations++;
        SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        return;
      }
      m->enc.plane_seen = 1u;
      m->enc.plane_y_stride = PktU32(payload, 8u);
      m->enc.plane_y_scanlines = PktU32(payload, 16u);
      m->enc.plane_uv_stride = PktU32(payload, 24u);
      m->enc.plane_uv_scanlines = PktU32(payload, 32u);
      return;
    }
    case iris2::prop::kParamWorkMode:
      m->enc.work_mode_seen = 1u;
      m->enc.work_mode = (plen >= 4u) ? PktU32(payload, 0u) : 0u;
      return;
    case iris2::prop::kParamWorkRoute:
      m->enc.work_route_seen = 1u;
      m->enc.work_route = (plen >= 4u) ? PktU32(payload, 0u) : 0u;
      return;
    case iris2::prop::kParamProfileLevelCurrent:
      if (plen < 8u) return;
      m->enc.profile_seen = 1u;
      m->enc.profile = PktU32(payload, 0u);
      m->enc.level = PktU32(payload, 4u);
      return;
    case iris2::prop::kParamVencRateControl:
      // Bare u32 (msm_venc.c:2587-2588 passes sizeof(u32)), not a wrapper struct.
      if (plen != 4u) {
        m->enc.violations++;
        SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        return;
      }
      m->enc.rc_seen = 1u;
      m->enc.rc = PktU32(payload, 0u);
      return;
    case iris2::prop::kConfigVencTargetBitrate:
      if (plen != 8u) {
        m->enc.violations++;
        SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        return;
      }
      m->enc.bitrate_seen = 1u;
      m->enc.bitrate = PktU32(payload, 0u);
      m->enc.bitrate_layer = PktU32(payload, 4u);
      return;
    case iris2::prop::kParamNalStreamFormatSelect:
      if (plen != 4u) return;
      m->enc.nal_seen = 1u;
      m->enc.nal = PktU32(payload, 0u);
      return;
    case iris2::prop::kConfigVencIdrPeriod:
      if (plen != 4u) return;
      m->enc.idr_seen = 1u;
      m->enc.idr_period = PktU32(payload, 0u);
      return;
    case iris2::prop::kConfigVencIntraPeriod:
      if (plen != 8u) return;
      m->enc.intra_seen = 1u;
      m->enc.pframes = PktU32(payload, 0u);
      m->enc.bframes = PktU32(payload, 4u);
      return;
    case iris2::prop::kConfigVencSyncFrameSequenceHeader:
      if (plen != 4u) return;
      m->enc.seq_hdr_seen = 1u;
      m->enc.seq_hdr = PktU32(payload, 0u);
      return;
    case iris2::prop::kConfigVencRequestSyncFrame:
      // Payload-less: 20 bytes total, the id word inside the header.  24 would be a bug.
      m->enc.sync_frame_req = 1u;
      m->enc.sync_prop_len = length;
      if (length != 20u) m->enc.violations++;
      return;
    case iris2::prop::kParamBufferCountActual: {
      if (plen < 12u) return;
      const UINT32 bt = PktU32(payload, 0u);
      if (bt == iris2::buffer::kInput) {
        m->enc.count_in_seen = 1u;
        m->enc.count_in = PktU32(payload, 4u);
        m->enc.min_in = PktU32(payload, 8u);
      } else if (bt == iris2::buffer::kOutput) {
        m->enc.count_out_seen = 1u;
        m->enc.count_out = PktU32(payload, 4u);
        m->enc.min_out = PktU32(payload, 8u);
      }
      return;
    }
    case iris2::prop::kParamBufferSizeMinimum:
      if (plen < 8u) return;
      if (PktU32(payload, 0u) == iris2::buffer::kOutput) {
        m->enc.min_out_seen = 1u;
        m->enc.min_out_size = PktU32(payload, 4u);
      }
      return;
    default:
      // A decoder-only property (multistream, output order, VDEC_*) has no business on an
      // encode session: the real firmware rejects it.
      m->enc.violations++;
      SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedProperty);
      return;
  }
}

// One property SET_PROPERTY.  Every rule below is a real SM8250-AC IRIS2 constraint.
VOID HandleSetProperty(Mock* m, UINT32 sid, const UINT8* pkt, UINT32 length) {
  if (length < 20u) return;
  const UINT32 prop = PktU32(pkt, 16u);
  const UINT8* payload = pkt + 20u;
  const UINT32 plen = length - 20u;
  switch (prop) {
    case iris2::prop::kParamFrameSize: {
      if (plen < 12u) return;
      const UINT32 bt = PktU32(payload, 0u);
      const UINT32 w = PktU32(payload, 4u);
      const UINT32 h = PktU32(payload, 8u);
      if (bt == iris2::buffer::kOutput) {
        // Not legal on IRIS2: the DPB is sized by BUFFER_SIZE_MINIMUM(NV12_UBWC).
        m->props.frame_size_on_output = 1u;
        RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        return;
      }
      if (bt == iris2::buffer::kInput) {
        // A SEQ_CHANGED_INSUFFICIENT is an *output* port reconfiguration: kona
        // suppresses FRAME_SIZE(INPUT) there (msm_vdec.c:1450-1457) and the firmware
        // treats a mid-flight input reconfig as a fatal setting error.
        if (m->reconfig_pending != 0u) {
          m->props.frame_size_input_reconfig = 1u;
          RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
          return;
        }
        // SM8250-AC IRIS2 min decode resolution is 96x96 (the v129 64x64 self-test died
        // here with SESSION_ERROR 0x1008 before any frame was decoded).
        if (w < 96u || h < 96u) {
          RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
          return;
        }
        m->props.frame_size_input_w = w;
        m->props.frame_size_input_h = h;
      } else if (bt == iris2::buffer::kOutput2) {
        m->props.frame_size_opb_w = w;
        m->props.frame_size_opb_h = h;
      }
      return;
    }
    case iris2::prop::kConfigFrameRate:
      // IRIS2 decode derives the frame rate; the property is encoder-only.
      m->props.frame_rate_seen = 1u;
      RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedProperty);
      return;
    case iris2::prop::kParamUncompressedFormatSelect: {
      if (plen < 8u) return;
      const UINT32 bt = PktU32(payload, 0u);
      const UINT32 fmt = PktU32(payload, 4u);
      if (bt == iris2::buffer::kOutput2) {
        m->props.fmt_opb = fmt;
      } else if (bt == iris2::buffer::kOutput) {
        m->props.fmt_dpb = fmt;
      }
      return;
    }
    case iris2::prop::kParamVdecMultiStream: {
      if (plen < 8u) return;
      const UINT32 bt = PktU32(payload, 0u);
      const UINT32 enable = PktU32(payload, 4u);
      if (bt == iris2::buffer::kOutput2) {
        m->props.multistream_opb_seen = 1u;
        m->props.multistream_opb = enable;
      } else if (bt == iris2::buffer::kOutput) {
        m->props.multistream_dpb_seen = 1u;
        m->props.multistream_dpb = enable;
      }
      return;
    }
    case iris2::prop::kParamProfileLevelCurrent: {
      if (plen < 8u) return;
      m->props.profile_seen = 1u;
      m->props.profile = PktU32(payload, 0u);
      m->props.level = PktU32(payload, 4u);
      return;
    }
    case iris2::prop::kParamWorkMode:
      m->props.work_mode = (plen >= 4u) ? PktU32(payload, 0u) : 0u;
      return;
    case iris2::prop::kParamWorkRoute:
      m->props.work_route = (plen >= 4u) ? PktU32(payload, 0u) : 0u;
      return;
    case iris2::prop::kParamBufferCountActual: {
      if (plen < 12u) return;
      const UINT32 bt = PktU32(payload, 0u);
      const UINT32 count = PktU32(payload, 4u);
      if (bt == iris2::buffer::kOutput) {
        m->props.count_dpb = count;
      } else if (bt == iris2::buffer::kOutput2) {
        m->props.count_opb = count;
      }
      return;
    }
    case iris2::prop::kParamBufferSizeMinimum: {
      if (plen < 8u) return;
      const UINT32 bt = PktU32(payload, 0u);
      const UINT32 size = PktU32(payload, 4u);
      if (bt == iris2::buffer::kOutput) {
        m->props.min_dpb = size;
      } else if (bt == iris2::buffer::kOutput2) {
        m->props.min_opb = size;
      }
      return;
    }
    case iris2::prop::kParamUncompressedPlaneActualConstraintsInfo: {
      // [buffer_type][num_planes][plane0: stride, max_stride, height_mult, align]
      //                          [plane1: stride, max_stride, height_mult, align]
      if (plen < 40u) return;
      const UINT32 bt = PktU32(payload, 0u);
      if (bt != iris2::buffer::kOutput2) return;
      m->props.plane_y_stride = PktU32(payload, 8u);
      m->props.plane_y_scanlines = PktU32(payload, 16u);
      m->props.plane_uv_stride = PktU32(payload, 24u);
      m->props.plane_uv_scanlines = PktU32(payload, 32u);
      return;
    }
    default:
      return;
  }
}

// One firmware "interrupt": drain CMDQ, answer everything.
VOID FwStep(Mock* m, iris2::Iris2QueueTable* q) {
  UINT8 pkt[iris2::kMaxPacketSize];
  for (UINT32 guard = 0; guard < 64u; ++guard) {
    UINT32 length = 0u;
    const INT32 rc = q->ReadQueue(iris2::kCmdQIndex, pkt, sizeof(pkt), &length);
    if (rc == iris2::kHfiErrQueueEmpty) break;
    if (rc < 0) break;
    const UINT32 type = PktU32(pkt, 4u);
    const UINT32 sid = (length >= 12u) ? PktU32(pkt, 8u) : 0u;
    {
      UINT32 aux = 0u;
      if (type == iris2::cmd::kSessionSetProperty) {
        aux = (length >= 20u) ? PktU32(pkt, 16u) : 0u;
      } else if (type == iris2::cmd::kSessionSetBuffers ||
                 type == iris2::cmd::kSessionReleaseBuffers) {
        aux = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
      } else if (type == iris2::cmd::kSessionFillBuffer) {
        aux = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
      } else if (type == iris2::cmd::kSessionFlush) {
        aux = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
      }
      TraceCmd(m, type, aux);
    }
    switch (type) {
      case iris2::cmd::kSysInit:
        if (m->mode.ignore_sys_init == 0u) SendSysInitDone(m, 0u);
        break;
      case iris2::cmd::kSysGetProperty:
        if (m->mode.answer_version != 0u) SendImageVersion(m, "VIDEO-1.0.0-dagu");
        break;
      case iris2::cmd::kSysSessionInit: {
        ResetInternalRegistration(m);
        ResetSessionProps(m);
        // M5.0 Wave 2: the ONLY difference between an encode and a decode session init
        // is the domain word at offset 12 (spec 1.4).
        m->sess_domain = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
        const UINT32 codec = (length >= 20u) ? PktU32(pkt, 16u) : 0u;
        m->enc_out_count = 0u;
        if (m->sess_domain == iris2::domain::kEncoder) {
          // Recorded only for encoder sessions: the self-test's loopback decode opens a
          // SECOND session on the same mock, and its domain must not overwrite what the
          // encode half is asserted on.
          m->enc.sess_domain = m->sess_domain;
          m->enc.sess_codec = codec;
          m->enc.init_count++;
          m->enc.internal_mask = 0u;
          if (codec != iris2::codec::kH264 && codec != iris2::codec::kHevc) {
            m->enc.violations++;
          }
        }
        SendSessionInitDone(m, sid, 0u);
        break;
      }
      case iris2::cmd::kSessionGetProperty: {
        // Only a BUFFER_REQUIREMENTS query reaches here on 4xx/OX; the firmware treats
        // it as a fatal system error instead of answering (kona never asks on this path).
        const UINT32 prop = (length >= 20u) ? PktU32(pkt, 16u) : 0u;
        if (prop == iris2::prop::kConfigBufferRequirements) {
          m->props.get_buf_req_seen = 1u;
          SendSysError(m, 0xdeadbeadu);
        } else {
          SendPropertyInfo(m, sid);
        }
        break;
      }
      case iris2::cmd::kSessionSetProperty:
        if (m->sess_domain == iris2::domain::kEncoder) {
          HandleEncSetProperty(m, sid, pkt, length);
        } else {
          HandleSetProperty(m, sid, pkt, length);
        }
        break;
      case iris2::cmd::kSysSetProperty: {
        // [size][cmd][num_props][prop_id][payload...] (no response on the wire)
        const UINT32 prop = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
        if (prop == iris2::prop::kSysDebugConfig && length >= 24u) {
          m->props.sys_debug_seen = 1u;
          m->props.sys_debug_mask = PktU32(pkt, 16u);
          m->props.sys_debug_mode = PktU32(pkt, 20u);
        }
        break;
      }
      case iris2::cmd::kSessionReleaseBuffers: {
        const UINT32 buffer_type = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
        const UINT32 response = (length >= 28u) ? PktU32(pkt, 24u) : 0u;
        m->release_buffers_count++;
        if (buffer_type == iris2::buffer::kInternalScratch) {
          m->release_scratch_count++;
          m->props.release_scratch_seen = 1u;
          m->scratch_released_iova = m->scratch_iova;
          m->scratch_registered = 0u;
        }
        if (buffer_type == iris2::buffer::kInternalScratch1) {
          m->release_scratch1_count++;
          m->props.release_scratch1_seen = 1u;
          m->scratch1_registered = 0u;
        }
        if (response != 0u) SendReleaseBuffersDone(m, sid);
        break;
      }
      case iris2::cmd::kSessionSetBuffers: {
        const UINT32 buffer_type = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
        const UINT32 buffer_size = (length >= 20u) ? PktU32(pkt, 16u) : 0u;
        const UINT32 count = (length >= 32u) ? PktU32(pkt, 28u) : 0u;
        const UINT32 pairs =
            (buffer_type == iris2::buffer::kOutput ||
             buffer_type == iris2::buffer::kOutput2) ? 1u : 0u;
        if (m->sess_domain == iris2::domain::kEncoder) {
          // An encoder SET_BUFFERSes exactly four internal buffers - PERSIST(4),
          // SCRATCH(6), SCRATCH_1(7), SCRATCH_2(8) - and never input/output.
          if (buffer_type == iris2::buffer::kInternalPersist) {
            m->enc.internal_mask |= 1u;
          } else if (buffer_type == iris2::buffer::kInternalScratch) {
            m->enc.internal_mask |= 2u;
          } else if (buffer_type == iris2::buffer::kInternalScratch1) {
            m->enc.internal_mask |= 4u;
          } else if (buffer_type == iris2::buffer::kInternalScratch2) {
            m->enc.internal_mask |= 8u;
          } else {
            if (buffer_type == iris2::buffer::kInput) m->enc.set_buffers_input = 1u;
            if (buffer_type == iris2::buffer::kOutput) m->enc.set_buffers_output = 1u;
            m->enc.violations++;
            RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
          }
          (VOID)count;
          (VOID)pairs;
          break;
        }
        if (buffer_type == iris2::buffer::kInput) {
          m->props.set_buffers_input = 1u;
          RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
          break;
        }
        if (buffer_type == iris2::buffer::kOutput) {
          m->props.set_buffers_output = 1u;
          RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
          break;
        }
        if (buffer_type == iris2::buffer::kOutput2) {
          m->props.set_buffers_output2 = 1u;
          RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
          break;
        }
        // Internal buffers: 5 = PERSIST_1, 6 = SCRATCH, 7 = SCRATCH_1.
        if (buffer_type == iris2::buffer::kInternalPersist1) {
          m->props.internal_mask |= 1u;
        } else if (buffer_type == iris2::buffer::kInternalScratch) {
          m->props.internal_mask |= 2u;
          if (m->scratch_registered != 0u) {
            m->props.scratch_set_without_release = 1u;
            RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
            break;
          }
          m->scratch_registered = 1u;
          m->scratch_size = buffer_size;
          m->scratch_iova = (length >= 36u) ? PktU32(pkt, 32u) : 0u;
          if (m->scratch_released_iova != 0u &&
              m->scratch_iova == m->scratch_released_iova) {
            m->props.scratch_iova_reused = 1u;
          }
        } else if (buffer_type == iris2::buffer::kInternalScratch1) {
          m->props.internal_mask |= 4u;
        }
        if (buffer_type == iris2::buffer::kInternalScratch1) {
          // SET_BUFFERS over a buffer the firmware still owns is an "invalid buffer"
          // fault (msm_vidc_common.c:5267-5289): RELEASE_BUFFERS must come first.
          if (m->scratch1_registered != 0u) {
            m->props.scratch1_set_without_release = 1u;
            RejectSession(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
            break;
          }
          m->scratch1_registered = 1u;
          m->props.scratch1_size = buffer_size;
          m->scratch1_size = buffer_size;
          m->scratch1_iova = (length >= 36u) ? PktU32(pkt, 32u) : 0u;
        }
        (VOID)count;
        (VOID)pairs;
        break;
      }
      case iris2::cmd::kSessionFillBuffer: {
        const UINT32 stream_id = (length >= 16u) ? PktU32(pkt, 12u) : 0u;
        // alloc_len at wire offset 20 (EncodeSessionFillBuffer order:
        // size/type/sid/stream_id/offset/alloc_len/filled/tag/buffer/...).
        const UINT32 alloc_len = (length >= 24u) ? PktU32(pkt, 20u) : 0u;
        const UINT32 iova = (length >= 36u) ? PktU32(pkt, 32u) : 0u;
        m->ftb_count++;
        if (FwInflightHas(*m, iova)) {
          // The exact failure v132 hit on hardware: the same IOVA presented while the
          // firmware still owns it.  IRIS2 answers with a fatal system error.
          m->props.dup_ftb = 1u;
          m->props.violations++;
          SendSysError(m, 0xdeadbeadu);
          break;
        }
        FwInflightAdd(m, iova, stream_id);
        // The encoder branch must come BEFORE the DPB rule: an encoder FTB is also
        // stream_id 0 (HFI_BUFFER_OUTPUT), and treating it as a DPB return would leave
        // the frame queue empty and every encode frame waiting forever.
        if (m->sess_domain == iris2::domain::kEncoder) {
          // Encoder FTB: 44 bytes, stream_id 0 (HFI_BUFFER_OUTPUT), one port only.
          m->enc.ftb_count++;
          m->enc.ftb_len = length;
          m->enc.ftb_stream_id = stream_id;
          m->enc.ftb_alloc = alloc_len;
          m->enc.ftb_iova = iova;
          if (length != 44u || stream_id != iris2::stream_id::kOutput) {
            m->enc.violations++;
            SendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
            break;
          }
          if (m->enc_out_count < 16u) m->enc_out_iova[m->enc_out_count++] = iova;
          break;
        }
        if (stream_id == iris2::stream_id::kOutput) {
          m->last_dpb_iova = iova;
          m->dpb_size = alloc_len;
          break;
        }
        m->last_opb_iova = iova;
        m->opb_size = alloc_len;  // FillNv12FromStream() bounds-checks against this
        if (m->pending_frame != 0u) {
          m->pending_frame = 0u;
          DeliverFrame(m, sid, iova, m->mode.resize_width, m->mode.resize_height);
        }
        break;
      }
      case iris2::cmd::kSessionEmptyBuffer: {
        if (length == 64u) {
          // Encoder ETB: 64-byte uncompressed plane0 (view_id at 12, alloc/filled/
          // offset at 36/40/44, input_tag at 48, packet_buffer at 52).
          m->enc.etb_count++;
          m->enc.etb_len = length;
          m->enc.etb_view_id = PktU32(pkt, 12u);
          m->enc.etb_alloc = PktU32(pkt, 36u);
          m->enc.etb_filled = PktU32(pkt, 40u);
          m->enc.etb_offset = PktU32(pkt, 44u);
          m->enc.etb_tag = PktU32(pkt, 48u);
          m->enc.etb_iova = PktU32(pkt, 52u);
          if (m->enc.etb_view_id != 0u || m->enc.etb_offset != 0u ||
              m->enc.etb_filled == 0u) {
            m->enc.violations++;
          }
          SendEbd(m, sid, m->enc.etb_tag, m->enc.etb_iova);
          EncDeliver(m, sid);
          break;
        }
        const UINT32 tag = (length >= 48u) ? PktU32(pkt, 44u) : 0u;
        const UINT32 buffer = (length >= 52u) ? PktU32(pkt, 48u) : 0u;
        m->etb_count++;
        SendEbd(m, sid, tag, buffer);
        if (m->mode.session_error != 0u) {
          SendSessionError(m, sid, iris2::hfierr::kSessionInvalidParameter);
          break;
        }
        if (m->mode.sys_error != 0u) {
          // Exactly what IRIS2 does: a human-readable DBGQ line (verbose is off) and
          // then the fatal.  Only a driver that always drains the DBGQ sees it.
          SendDebug(m, 1u, "vdec: fatal error: buffer corrupt\r\n");
          WriteSfrText(m, "FW: vdec subsystem failure reason: DPB underflow");
          SendSysError(m, 0xdeadbeadu);
          break;
        }
        if (m->mode.seq_resize != 0u && m->frames_done == 0u) {
          // The firmware needs new buffers: emit the event and wait for the host to
          // re-present its FTBs (real IRIS2 delivers the frame into that new buffer).
          SendSequenceChanged(m, sid, m->mode.resize_width, m->mode.resize_height, 1u,
                              m->mode.resize_fw_min);
          m->pending_frame = 1u;
          m->reconfig_pending = 1u;
          break;
        }
        if (m->last_opb_iova == 0u) break;  // nothing presented yet
        {
          // Deliver at the geometry the host negotiated on FRAME_SIZE(OUTPUT2), so the
          // same path serves 128x128 and 1920x1080.
          const UINT32 dw =
              (m->props.frame_size_opb_w != 0u) ? m->props.frame_size_opb_w : 128u;
          const UINT32 dh =
              (m->props.frame_size_opb_h != 0u) ? m->props.frame_size_opb_h : 128u;
          DeliverFrame(m, sid, m->last_opb_iova, dw, dh);
        }
        break;
      }
      case iris2::cmd::kSessionContinue:
        // v135 hardware: the firmware detached BOTH SCRATCH and SCRATCH_1 during the
        // reconfig, so a CONTINUE before re-registering them dies in
        // vDec_AttachInternalBuffers ("Insufficient memory for bin buffers").
        if (m->reconfig_pending != 0u &&
            (m->scratch_registered == 0u || m->scratch1_registered == 0u)) {
          m->props.scratch_missing_at_continue = 1u;
          m->props.violations++;
          SendSessionError(m, sid, iris2::hfierr::kSessionInsufficientResources);
          break;
        }
        m->continue_count++;
        m->reconfig_pending = 0u;
        break;
      case iris2::cmd::kSessionLoadResources:
        if (m->sess_domain == iris2::domain::kEncoder) {
          // Spec 3.7: every internal buffer is SET_BUFFERSed BEFORE LOAD_RESOURCES.
          if (m->enc.internal_mask != 0xFu) {
            m->enc.violations++;
            RejectSession(m, sid, iris2::hfierr::kSessionInsufficientResources);
            break;
          }
          SendSessionCmdDone(m, sid, iris2::msg::kSessionLoadResourcesDone);
          break;
        }
        // All three internal buffers must have been presented first.
        if (m->props.internal_mask != 7u) {
          RejectSession(m, sid, iris2::hfierr::kSessionInsufficientResources);
          break;
        }
        SendSessionCmdDone(m, sid, iris2::msg::kSessionLoadResourcesDone);
        break;
      case iris2::cmd::kSessionStart:
        SendSessionCmdDone(m, sid, iris2::msg::kSessionStartDone);
        break;
      case iris2::cmd::kSessionStop:
        SendSessionCmdDone(m, sid, iris2::msg::kSessionStopDone);
        break;
      case iris2::cmd::kSessionReleaseResources:
        SendSessionCmdDone(m, sid, iris2::msg::kSessionReleaseResourcesDone);
        break;
      case iris2::cmd::kSessionFlush: {
        const UINT32 flush_type =
            (length >= 16u) ? PktU32(pkt, 12u) : iris2::flush::kAll;
        m->flush_count++;
        if (flush_type != iris2::flush::kInput) {
          // FLUSH_OUTPUT/ALL return every in-flight FTB with filled_len == 0.  The
          // driver must not count those as decoded frames.
          for (UINT32 i = 0; i < m->inflight_count; ++i) {
            SendFbd(m, sid, m->inflight[i].stream_id, 0u, 0u, 0u, m->inflight[i].iova,
                    0u);
          }
          m->inflight_count = 0u;
        }
        if (flush_type != iris2::flush::kInput) m->enc_out_count = 0u;
        SendFlushDone(m, sid, flush_type);
        break;
      }
      case iris2::cmd::kSysSessionEnd:
        ResetInternalRegistration(m);
        m->enc_out_count = 0u;
        SendSessionEndDone(m, sid);
        break;
      default:
        break;
    }
  }
}

// --- transport hooks ------------------------------------------------------
uint32_t MockRead32(void* ctx, uint32_t offset) {
  Mock* m = static_cast<Mock*>(ctx);
  return RegGet(m, offset);
}

void MockWrite32(void* ctx, uint32_t offset, uint32_t value) {
  Mock* m = static_cast<Mock*>(ctx);
  RegSet(m, offset, value);
  if (offset == iris2::regs::kCtrlInit) {
    if (m->mode.sfr_on_error != 0u) {
      // The firmware's fault dump: [u32 bufSize][char text...] at SFR_ADDR.
      const uint32_t sfr_dma = RegGet(m, iris2::regs::kSfrAddr);
      uint8_t* sfr = VaFor(m, sfr_dma);
      if (sfr != nullptr) {
        const uint32_t buf_size = kDevSfrBytes;
        memcpy(sfr, &buf_size, 4u);
        const char* text = "FW: invalid UC region geometry (QTBL_INFO/base)";
        memcpy(sfr + 4, text, strlen(text) + 1u);
      }
    }
    RegSet(m, iris2::regs::kCtrlStatus, m->mode.boot_status);
  } else if (offset == iris2::regs::kCpuIcSoftInt) {
    if (m->queue_ready != 0u) FwStep(m, &m->queue);
  }
}

int32_t MockPowerOn(void*) { return 0; }
int32_t MockPowerOff(void*) { return 0; }
int32_t MockSmmuInit(void*, bool bypass) { return bypass ? 0 : 0; }
int32_t MockSmmuMap(void*, uint64_t pa, uint32_t size, uint32_t* out_iova) {
  if (out_iova == nullptr) return -1;
  *out_iova = static_cast<uint32_t>(pa);  // bypass: iova == pa
  (void)size;
  return 0;
}
void MockSmmuUnmap(void*, uint32_t, uint32_t) {}
int32_t MockSmmuTeardown(void*) { return 0; }

// The kernel transport's smmu_diag seam: the 12 words HandleEvent() prints, in the
// same order (cb_fsr, cb_far_lo, cb_far_hi, cb_fsynr0, cb_sctlr, cb_actlr, gr0_*).
// Values are recognisable on purpose so a mis-ordered pack shows up as a FAIL.
bool MockSmmuDiag(void*, uint32_t* out_words, uint32_t count) {
  if (out_words == nullptr || count < 12u) return false;
  out_words[0] = 0x00000002u;   // cb_fsr: translation fault, level 2
  out_words[1] = 0x86e00ffcu;   // cb_far low  (the faulting PA)
  out_words[2] = 0x00000000u;   // cb_far high
  out_words[3] = 0x00000001u;   // cb_fsynr0
  out_words[4] = 0x00c40000u;   // cb_sctlr: SMMU_CR0_CONFIG
  out_words[5] = 0x00000000u;   // cb_actlr
  out_words[6] = 0x00000008u;   // gr0_gfsr
  out_words[7] = 0x00000011u;   // gr0_gfsynr0
  out_words[8] = 0x00000022u;   // gr0_gfsynr1
  out_words[9] = 0x00000033u;   // gr0_gfsynr2
  out_words[10] = 0x00008000u;  // smr
  out_words[11] = 0x00000003u;  // s2cr
  return true;
}

bool MockPasHasFirmware(void*) { return true; }
int32_t MockPasLoad(void*, uint64_t, uint32_t, uint32_t* out_loaded) {
  if (out_loaded != nullptr) *out_loaded = 0x00500000u;
  return 0;
}

int32_t MockMemAlloc(void* ctx, uint32_t bytes, uint32_t align, void** out_va,
                     uint64_t* out_dma) {
  Mock* m = static_cast<Mock*>(ctx);
  (void)align;
  if (m->alloc_count >= kMaxAllocs) return -1;
  void* va = malloc(bytes == 0u ? 1u : bytes);
  if (va == nullptr) return -1;
  memset(va, 0, bytes);
  // Physical addresses are just the VA's neighbourhood: this is a bypass mode mock and
  // the only requirement is that they are unique and non-zero.
  const uint64_t dma = 0x80000000ull + (m->next_dma + 1u) * 0x01000000ull;
  m->next_dma++;
  m->allocs[m->alloc_count].va = va;
  m->allocs[m->alloc_count].dma = dma;
  m->allocs[m->alloc_count].size = bytes;
  m->alloc_count++;
  if (bytes >= iris2::kSharedQSizeBytes && m->queue_ready == 0u) {
    m->uc = static_cast<uint8_t*>(va);
    m->uc_dma = dma;
    m->uc_size = bytes;
    // Build the firmware's own view of the same ring.  Iris2Device::Boot() runs Init()
    // again with identical arguments, so both views describe the same bytes.
    if (m->queue.Init(m->uc, bytes, kFwQueueWords, dma) == iris2::kHfiOk) {
      m->queue_ready = 1u;
    }
  }
  *out_va = va;
  *out_dma = dma;
  return 0;
}

// Scatter-gather session allocation: the mock hands back a unique IOVA and records the
// allocation in the same table VaFor() uses, so iova -> va still resolves.  The driver
// must set DmaBuffer.dma = 0 and is_sg = 1 for these.
int32_t MockMemAllocSg(void* ctx, uint32_t bytes, void** out_va, uint32_t* out_iova) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr || out_va == nullptr || out_iova == nullptr || bytes == 0u) return -1;
  if (m->alloc_count >= kMaxAllocs) return -1;
  void* va = malloc(bytes);
  if (va == nullptr) return -1;
  memset(va, 0, bytes);
  const uint64_t dma = 0x80000000ull + (m->next_dma + 1u) * 0x01000000ull;
  m->next_dma++;
  m->allocs[m->alloc_count].va = va;
  m->allocs[m->alloc_count].dma = dma;
  m->allocs[m->alloc_count].size = bytes;
  m->alloc_count++;
  m->sg_allocs++;
  *out_va = va;
  *out_iova = static_cast<uint32_t>(dma);
  return 0;
}

void MockMemFreeSg(void* ctx, void* va, uint32_t iova, uint32_t bytes) {
  Mock* m = static_cast<Mock*>(ctx);
  (void)iova;
  (void)bytes;
  for (uint32_t i = 0; i < m->alloc_count; ++i) {
    if (m->allocs[i].va != va) continue;
    free(va);
    const uint32_t last = --m->alloc_count;
    m->allocs[i] = m->allocs[last];
    m->allocs[last].va = nullptr;
    m->sg_frees++;
    return;
  }
}

// The driver must invalidate a pageable OPB before the CPU reads the decoded frame; the
// host mock's memory is coherent, so the call and its exact (va, bytes) are recorded.
void MockCacheMaint(void* ctx, void* va, uint32_t bytes) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr) return;
  m->cache_maints++;
  m->last_cm_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(va));
  m->last_cm_bytes = bytes;
  if (bytes != 0u) m->cm_ranges++;
}

void MockMemFree(void* ctx, void* va, uint32_t) {
  Mock* m = static_cast<Mock*>(ctx);
  for (uint32_t i = 0; i < m->alloc_count; ++i) {
    if (m->allocs[i].va != va) continue;
    free(va);
    if (m->uc == static_cast<uint8_t*>(va)) {
      m->uc = nullptr;
      m->queue_ready = 0u;
    }
    const uint32_t last = --m->alloc_count;
    m->allocs[i] = m->allocs[last];
    m->allocs[last].va = nullptr;
    return;
  }
}

int32_t MockIrqAttach(void* ctx, uint32_t, void (*)(void*), void*) {
  Mock* m = static_cast<Mock*>(ctx);
  m->irq_armed = 1u;
  return 0;  // claim the line so the IRQ-counter path is exercised
}
int32_t MockIrqMask(void*, uint32_t, bool masked) { return masked ? 0 : 0; }
void MockDelay(void* ctx, uint32_t us) {
  Mock* m = static_cast<Mock*>(ctx);
  m->clock_us += us;
}
uint64_t MockNowUs(void* ctx) {
  Mock* m = static_cast<Mock*>(ctx);
  return m->clock_us;
}

// The rail+PLL switch the kernel transport forwards to Iris2Power::SetOppLevel. The mock
// records the corner and answers with the scripted verdict; on success it also moves the
// snapshot's corner, so `video.opp` prints a coherent readback afterwards.
int32_t MockSetOpp(void* ctx, uint32_t level) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr) return -1;
  m->opp_set_count++;
  m->opp_last_level = level;
  if (m->opp_rc == 0) m->snapshot_opp = level;
  return m->opp_rc;
}

// Read-only videocc snapshot. Values come from the same table the driver uses, so a test
// asserting "L=0x45 alpha=0x6000 @ NOM" is checking the printed corner, not a constant.
bool MockReadClockSnapshot(void* ctx, Iris2Power::Iris2ClockSnapshot* out) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr || out == nullptr) return false;
  m->snapshot_reads++;
  if (!m->snapshot_ok) return false;
  const uint32_t opp = (m->snapshot_opp < kIris2OppCount) ? m->snapshot_opp : 0u;
  const Iris2OppEntry& e = kIris2OppTable[opp];
  memset(out, 0, sizeof(*out));
  out->opp = opp;
  out->pll_mode = Iris2Power::kPllOutCtrl | Iris2Power::kPllLockDet;
  out->pll_opmode = Iris2Power::kPllOpmodeRun;
  out->pll_l = e.pll_l;
  out->pll_alpha = e.pll_alpha;
  out->mvs0_cfg_rcgr = Iris2Power::kRcgCfgPll0Div1;
  out->mvs0_cmd_rcgr = 0u;
  out->mvs0_div = 2u;   // /3
  out->mvs0c_div = 2u;  // /3
  return true;
}

void MockInit(Mock* m, LogCap* log) {
  memset(m, 0, sizeof(*m));
  m->regs = static_cast<uint32_t*>(malloc(kWindowBytes));
  memset(m->regs, 0, kWindowBytes);
  // The wrapper's reset value, so the unmask step has something real to clear
  // (hfi_iris2.c:111-113 says the field comes up as 0x1F6).
  RegSet(m, iris2::regs::kWrapperIntrMask, iris2::regs::kIntrMaskResetValue);
  m->mode.boot_status = 0x100u;  // PC_READY
  m->mode.answer_version = 1u;
  m->mode.resize_width = 128u;
  m->mode.resize_height = 128u;
  m->log = log;
}

void MockFree(Mock* m) {
  while (m->alloc_count > 0u) {
    m->alloc_count--;
    free(m->allocs[m->alloc_count].va);
  }
  free(m->regs);
  m->regs = nullptr;
  m->queue_ready = 0u;
}

void MockTransport(Mock* m, HwTransport* t) {
  memset(t, 0, sizeof(*t));
  t->ctx = m;
  t->read32 = &MockRead32;
  t->write32 = &MockWrite32;
  t->power_on = &MockPowerOn;
  t->power_off = &MockPowerOff;
  t->smmu_init = &MockSmmuInit;
  t->smmu_map = &MockSmmuMap;
  t->smmu_unmap = &MockSmmuUnmap;
  t->smmu_teardown = &MockSmmuTeardown;
  t->pas_has_firmware = &MockPasHasFirmware;
  t->pas_load = &MockPasLoad;
  t->mem_alloc = &MockMemAlloc;
  t->mem_free = &MockMemFree;
  t->mem_alloc_sg = &MockMemAllocSg;
  t->mem_free_sg = &MockMemFreeSg;
  t->cache_maint = &MockCacheMaint;
  t->irq_attach = &MockIrqAttach;
  t->irq_mask = &MockIrqMask;
  t->udelay = &MockDelay;
  t->now_us = &MockNowUs;
  t->set_opp = &MockSetOpp;
  t->read_clock_snapshot = &MockReadClockSnapshot;
}

// ---------------------------------------------------------------------------
// The built-in bitstream, checked structurally rather than taken on faith.
// ---------------------------------------------------------------------------
struct BitReader {
  const uint8_t* data;
  uint32_t bits;
  uint32_t cursor;
  bool overrun;
};

uint32_t BrBit(BitReader* r) {
  if (r->cursor >= r->bits) {
    r->overrun = true;
    return 0u;
  }
  const uint32_t byte = r->data[r->cursor >> 3];
  const uint32_t bit = (byte >> (7u - (r->cursor & 7u))) & 1u;
  r->cursor++;
  return bit;
}

uint32_t BrBits(BitReader* r, uint32_t count) {
  uint32_t v = 0;
  for (uint32_t i = 0; i < count; ++i) v = (v << 1) | BrBit(r);
  return v;
}

uint32_t BrUE(BitReader* r) {
  uint32_t zeros = 0;
  while (BrBit(r) == 0u) {
    if (r->overrun || zeros > 31u) {
      r->overrun = true;
      return 0u;
    }
    zeros++;
  }
  const uint32_t rest = (zeros == 0u) ? 0u : BrBits(r, zeros);
  return ((1u << zeros) - 1u) + rest;
}

int32_t BrSE(BitReader* r) {
  const uint32_t k = BrUE(r);
  return (k & 1u) ? static_cast<int32_t>((k + 1u) >> 1) : -static_cast<int32_t>(k >> 1);
}

// Strip emulation prevention from one NAL payload, and hand back its RBSP.
struct Nal {
  uint32_t offset;  // start-code offset in the stream
  uint32_t header;  // NAL header byte
  uint32_t payload_offset;
  uint32_t payload_size;
  uint8_t rbsp[64];
  uint32_t rbsp_size;
};

void Descape(const uint8_t* src, uint32_t size, uint8_t* dst, uint32_t capacity,
             uint32_t* out_size) {
  uint32_t zeros = 0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < size && n < capacity; ++i) {
    if (zeros >= 2u && src[i] == 0x03u) {
      zeros = 0;
      continue;
    }
    dst[n++] = src[i];
    zeros = (src[i] == 0x00u) ? zeros + 1u : 0u;
  }
  *out_size = n;
}

// Find the n-th Annex-B NAL (0-based).  Returns false when there is none.
bool FindNal(const uint8_t* s, uint32_t size, uint32_t index, Nal* out) {
  uint32_t found = 0;
  uint32_t i = 0;
  while (i + 3u < size) {
    if (s[i] == 0x00u && s[i + 1u] == 0x00u && s[i + 2u] == 0x01u) {
      if (found == index) {
        out->offset = i;
        out->header = s[i + 3u];
        out->payload_offset = i + 4u;
        uint32_t end = size;
        for (uint32_t j = i + 4u; j + 3u < size; ++j) {
          if (s[j] == 0x00u && s[j + 1u] == 0x00u && s[j + 2u] == 0x01u) {
            end = j;
            break;
          }
        }
        if (end > size) end = size;
        out->payload_size = end - out->payload_offset;
        uint32_t n = 0;
        Descape(s + out->payload_offset, out->payload_size, out->rbsp, sizeof(out->rbsp),
                &n);
        out->rbsp_size = n;
        return true;
      }
      found++;
      i += 3u;
    } else {
      i++;
    }
  }
  return false;
}

// Luma value the built-in stream codes for macroblock `mb`.
// I_PCM luma ramp for macroblock `mb`: 0x18 + 3*mb, 64 distinct values, deliberately
// not a flat fill so a plane-shifted or stride-confused read cannot match.
uint32_t ExpectedLuma(uint32_t mb) { return 0x18u + (mb % kSelfTestMbCount) * 3u; }

uint32_t ExpectedLumaCrc(void) {
  uint8_t plane[kSelfTestWidth * kSelfTestHeight];
  for (uint32_t y = 0; y < kSelfTestHeight; ++y) {
    for (uint32_t x = 0; x < kSelfTestWidth; ++x) {
      const uint32_t mb = (y / 16u) * (kSelfTestWidth / 16u) + (x / 16u);
      plane[y * kSelfTestWidth + x] = static_cast<uint8_t>(ExpectedLuma(mb));
    }
  }
  return Crc32(plane, sizeof(plane));
}

uint32_t ExpectedChromaCrc(void) {
  // Interleaved CbCr: Cb 0x40 on even bytes, Cr 0x80 on odd bytes, so a Cb/Cr swap or an
  // all-zero chroma plane changes the CRC instead of looking like neutral grey.
  uint8_t plane[kSelfTestWidth * (kSelfTestHeight / 2u)];
  for (uint32_t i = 0; i < sizeof(plane); ++i) {
    plane[i] = ((i & 1u) == 0u) ? 0x40u : 0x80u;
  }
  return Crc32(plane, sizeof(plane));
}

// ---------------------------------------------------------------------------
// Scenario helpers
// ---------------------------------------------------------------------------
// Boots one device against one mock.  `dev` is caller-owned so each scenario is
// independent of the process-wide instance.
int32_t BootDevice(Iris2Device* dev, Mock* mock, HwTransport* transport, LogCap* log) {
  MockTransport(mock, transport);
  dev->Init(transport, &CaptureLog, log);
  return dev->Boot();
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
void TestBuiltinStream() {
  printf("-- built-in H.264 stream\n");
  SelfTestStream a;
  CHECK(BuildSelfTestStream(&a));
  CHECK(a.data != nullptr);
  CHECK(a.size > 24000u && a.size < kSelfTestStreamMax);
  CHECK(a.width == 128u && a.height == 128u);
  CHECK(a.nal_count == 3u);
  // Pinned: any change to the encoder (a field moved, the I_PCM fill changed, escaping
  // altered) moves this value, which is the whole point of building the stream here.
  CHECK(a.crc32 == 0x6F09A214u);
  CHECK(a.size == 24731u);
  // Stability: building twice must produce identical bytes (it is a cached .bss build,
  // so this also proves the cache is not corrupting anything).
  SelfTestStream b;
  CHECK(BuildSelfTestStream(&b));
  CHECK(b.crc32 == a.crc32);
  CHECK(b.size == a.size);
  // CRC32 of "123456789" is the standard 0xCBF43926 check value.
  CHECK(Crc32("123456789", 9u) == 0xCBF43926u);

  Nal sps;
  CHECK(FindNal(a.data, a.size, 0u, &sps));
  CHECK(sps.header == 0x67u);
  BitReader r{};
  r.data = sps.rbsp;
  r.bits = sps.rbsp_size * 8u;
  CHECK(BrBits(&r, 8u) == 66u);   // profile_idc Baseline
  CHECK(BrBits(&r, 8u) == 0xC0u);  // constraint_set0|set1
  CHECK(BrBits(&r, 8u) == 20u);   // level_idc 2.0
  CHECK(BrUE(&r) == 0u);          // seq_parameter_set_id
  CHECK(BrUE(&r) == 0u);          // log2_max_frame_num_minus4
  CHECK(BrUE(&r) == 2u);          // pic_order_cnt_type
  CHECK(BrUE(&r) == 1u);          // max_num_ref_frames
  CHECK(BrBit(&r) == 0u);         // gaps_in_frame_num_value_allowed_flag
  CHECK(BrUE(&r) == 7u);          // pic_width_in_mbs_minus1 -> 128
  CHECK(BrUE(&r) == 7u);          // pic_height_in_map_units_minus1 -> 128
  CHECK(BrBit(&r) == 1u);         // frame_mbs_only_flag
  CHECK(BrBit(&r) == 1u);         // direct_8x8_inference_flag
  CHECK(BrBit(&r) == 0u);         // frame_cropping_flag
  CHECK(BrBit(&r) == 0u);         // vui_parameters_present_flag
  CHECK(!r.overrun);

  Nal pps;
  CHECK(FindNal(a.data, a.size, 1u, &pps));
  CHECK(pps.header == 0x68u);
  BitReader pr{};
  pr.data = pps.rbsp;
  pr.bits = pps.rbsp_size * 8u;
  CHECK(BrUE(&pr) == 0u);   // pic_parameter_set_id
  CHECK(BrUE(&pr) == 0u);   // seq_parameter_set_id
  CHECK(BrBit(&pr) == 0u);  // entropy_coding_mode_flag = CAVLC
  CHECK(BrBit(&pr) == 0u);  // bottom_field_pic_order_in_frame_present_flag
  CHECK(BrUE(&pr) == 0u);   // num_slice_groups_minus1
  CHECK(!pr.overrun);

  Nal idr;
  CHECK(FindNal(a.data, a.size, 2u, &idr));
  CHECK(idr.header == 0x65u);
  BitReader ir{};
  ir.data = idr.rbsp;
  ir.bits = idr.rbsp_size * 8u;
  CHECK(BrUE(&ir) == 0u);   // first_mb_in_slice
  CHECK(BrUE(&ir) == 2u);   // slice_type I
  CHECK(BrUE(&ir) == 0u);   // pic_parameter_set_id
  CHECK(BrBits(&ir, 4u) == 0u);  // frame_num
  CHECK(BrUE(&ir) == 0u);   // idr_pic_id
  CHECK(BrBit(&ir) == 0u);  // no_output_of_prior_pics_flag
  CHECK(BrBit(&ir) == 0u);  // long_term_reference_flag
  CHECK(BrSE(&ir) == 0);    // slice_qp_delta
  // 64 I_PCM macroblocks: 9-bit mb_type + 7 alignment bits + 384 samples each.
  CHECK(BrUE(&ir) == 25u);
  const uint32_t expected_payload = 64u * 384u + 64u * 2u;
  CHECK(idr.payload_size + 8u >= expected_payload);
  CHECK(idr.payload_size <= expected_payload + 32u);
  printf("   stream: %u bytes crc=0x%08x sps=%uB pps=%uB idr=%uB\n", (unsigned)a.size,
         (unsigned)a.crc32, (unsigned)sps.payload_size, (unsigned)pps.payload_size,
         (unsigned)idr.payload_size);
}

void TestBootHappyPath() {
  printf("-- boot: PAS -> CTRL_STATUS -> SYS_INIT -> version\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  const int32_t rc = BootDevice(&dev, &mock, &transport, &log);
  CHECK(rc == kDevOk);
  CHECK(dev.booted());
  CHECK(dev.pc_ready_seen == 1u);
  CHECK(dev.counters().ctrl_status_boot == 0x100u);
  CHECK(dev.counters().sys_init_done == 1u);
  CHECK(dev.counters().sys_init_error == 0u);
  CHECK(strcmp(dev.version(), "VIDEO-1.0.0-dagu") == 0);
  CHECK(dev.counters().irq_attached == 1u);
  CHECK(dev.counters().irq_intid == 206u);
  CHECK(dev.queue_words == kFwQueueWords);
  CHECK(dev.ucregion.valid == 1u);
  CHECK(dev.ucregion.iova != 0u);
  // The four judgeable lines PLAN.md §2.2 asks for.
  CHECK(LogContains(log, "boot: ctrl_status=0x00000100 pc_ready=1"));
  CHECK(LogContains(log, "boot: ucregion readback=ok"));
  CHECK(LogContains(log, "boot: ready version=\"VIDEO-1.0.0-dagu\""));
  CHECK(LogContains(log, "irq: attached intid=206"));
  // The registers the firmware is supposed to see.
  CHECK(RegGet(&mock, iris2::regs::kUcRegionSize) == iris2::kSharedQSizeBytes);
  CHECK(RegGet(&mock, iris2::regs::kQtblInfo) == iris2::regs::kQtblInfoEnabled);
  CHECK(RegGet(&mock, iris2::regs::kQtblAddr) == RegGet(&mock, iris2::regs::kUcRegionAddr));
  CHECK(RegGet(&mock, iris2::regs::kSfrAddr) ==
        RegGet(&mock, iris2::regs::kUcRegionAddr) + dev.sfr_offset);
  CHECK(RegGet(&mock, iris2::regs::kCpuCsH2xSoftIntEn) == 1u);
  CHECK(RegGet(&mock, iris2::regs::kCpuCsX2Rpmh) == 0u);
  const uint32_t expected_mask =
      iris2::regs::kIntrMaskResetValue & ~iris2::regs::kIntrMaskUnmaskedHostBits;
  CHECK(RegGet(&mock, iris2::regs::kWrapperIntrMask) == expected_mask);
  // HFI_PROPERTY_SYS_DEBUG_CONFIG: ERROR|FATAL into the debug queue.  Without it the
  // firmware never writes DBGQ and a fatal arrives with no explanation; HIGH was dropped
  // because this firmware emits a per-macroblock HIGH stream (~280k DBGQ packets per
  // run) that drowns the log and costs an IRQ storm while saying nothing new.
  CHECK(mock.props.sys_debug_seen == 1u);
  CHECK(mock.props.sys_debug_mask == (iris2::dbgmsg::kError | iris2::dbgmsg::kFatal));
  CHECK(mock.props.sys_debug_mask == 0x18u);   // kError(0x08) | kFatal(0x10)
  // Every error and fatal level is still requested.
  CHECK((mock.props.sys_debug_mask & iris2::dbgmsg::kError) != 0u);
  CHECK((mock.props.sys_debug_mask & iris2::dbgmsg::kFatal) != 0u);
  CHECK((mock.props.sys_debug_mask & iris2::dbgmsg::kHigh) == 0u);
  CHECK(mock.props.sys_debug_mode == iris2::dbgmode::kQueue);
  CHECK(LogContains(log, "boot: debug queue enabled mask=0x18 mode=1"));
  {
    const int32_t sysinit_at = TraceFind(mock, iris2::cmd::kSysInit, 0xFFFFFFFFu, 0u);
    const int32_t dbgcfg_at = TraceFind(mock, iris2::cmd::kSysSetProperty, 0u);
    const int32_t version_at = TraceFind(mock, iris2::cmd::kSysGetProperty, 0u);
    CHECK(sysinit_at >= 0 && dbgcfg_at > sysinit_at);
    CHECK(version_at > dbgcfg_at);
  }
  // Boot is idempotent and Shutdown unwinds everything.
  CHECK(dev.Boot() == kDevOk);
  CHECK(dev.Shutdown() == kDevOk);
  CHECK(!dev.booted());
  CHECK(dev.ucregion.valid == 0u);
  MockFree(&mock);
}

void TestBootUcRegionError() {
  printf("-- boot: CTRL_STATUS[7:1]=0x4 -> invalid UC_REGION + SFR text\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  // 0x4 is HFI_CTRL_ERROR_STATUS's "invalid setting for UC_REGION" (hfi_iris2.c:367);
  // the 0xFE in the task brief is the *mask* that field lives behind.
  mock.mode.boot_status = 0x0004u;
  mock.mode.sfr_on_error = 1u;
  Iris2Device dev;
  HwTransport transport;
  const int32_t rc = BootDevice(&dev, &mock, &transport, &log);
  CHECK(rc == kDevErrFirmware);
  CHECK(!dev.booted());
  CHECK(dev.counters().ctrl_status_error == 0x0004u);
  CHECK(LogContains(log, "invalid setting for UC_REGION"));
  CHECK(LogContains(log, "FW: invalid UC region geometry"));

  // A different value in the same 0xFE field has no name in the vendor tree: it must be
  // reported verbatim and still dump the SFR, not be mistaken for the UC_REGION case.
  MockFree(&mock);
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.boot_status = 0x00FEu;
  mock.mode.sfr_on_error = 1u;
  HwTransport transport2;
  const int32_t rc2 = BootDevice(&dev, &mock, &transport2, &log);
  CHECK(rc2 == kDevErrFirmware);
  CHECK(LogContains(log, "error field=0xfe"));
  CHECK(LogContains(log, "invalid setting for UC_REGION") == false);
  MockFree(&mock);
}

void TestBootSysInitTimeout() {
  printf("-- boot: SYS_INIT unanswered -> bounded timeout\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.ignore_sys_init = 1u;
  Iris2Device dev;
  HwTransport transport;
  const int32_t rc = BootDevice(&dev, &mock, &transport, &log);
  CHECK(rc == kDevErrTimeout);
  CHECK(!dev.booted());
  CHECK(dev.counters().queue_timeouts >= 1u);
  CHECK(LogContains(log, "SYS_INIT_DONE timed out"));
  MockFree(&mock);
}

// The exact split-mode protocol SM8250-AC IRIS2 expects, asserted on what the mock
// firmware actually received - not on what the driver intended to send.
void CheckSplitModeProtocol(Mock* m) {
  CHECK(m->props.violations == 0u);
  // Nothing the driver may ever send on IRIS2.
  CHECK(m->props.frame_rate_seen == 0u);
  CHECK(m->props.frame_size_on_output == 0u);
  CHECK(m->props.set_buffers_input == 0u);
  CHECK(m->props.set_buffers_output == 0u);
  CHECK(m->props.set_buffers_output2 == 0u);
  CHECK(m->props.get_buf_req_seen == 0u);
  // Geometry it must send.
  CHECK(m->props.frame_size_input_w == 128u && m->props.frame_size_input_h == 128u);
  CHECK(m->props.frame_size_opb_w == 128u && m->props.frame_size_opb_h == 128u);
  // Two ports, two formats, multi-stream only on the OPB.
  CHECK(m->props.fmt_opb == iris2::color::kNv12);
  CHECK(m->props.fmt_dpb == iris2::color::kNv12Ubwc);
  CHECK(m->props.multistream_opb_seen == 1u && m->props.multistream_opb == 1u);
  CHECK(m->props.multistream_dpb_seen == 1u && m->props.multistream_dpb == 0u);
  // Plane constraints are the 1x1 COLOR_FMT_NV12_128 multiples: 128 / 32 / 128 / 16.
  CHECK(m->props.plane_y_stride == 128u);
  CHECK(m->props.plane_y_scanlines == 32u);
  CHECK(m->props.plane_uv_stride == 128u);
  CHECK(m->props.plane_uv_scanlines == 16u);
  // Work mode 1, work route 4 (progressive H.264/HEVC on IRIS2).
  CHECK(m->props.work_mode == 1u);
  CHECK(m->props.work_route == 4u);
  // Counts and minimum sizes: 8 DPB of NV12_UBWC, 8 OPB of linear NV12.
  CHECK(m->props.count_dpb == 8u);
  CHECK(m->props.count_opb == 8u);
  CHECK(m->props.min_dpb == 40960u);
  // VENUS_BUFFER_SIZE(NV12_128, 128, 128) = ALIGN(128*128 + 128*64, 4096) = 24576
  CHECK(m->props.min_opb == 24576u);
  // All three internal buffers presented before LOAD_RESOURCES.
  CHECK(m->props.internal_mask == 7u);
  // PROFILE_LEVEL_CURRENT: High @ L2.0 for 128x128 (msm_vdec.c:1089-1113).  Pinning
  // Constrained Baseline made a High-profile stream decode under the wrong syntax class,
  // so the profile must not be baked in any more.
  CHECK(m->props.profile_seen == 1u);
  CHECK(m->props.profile == iris2::h264profile::kHigh);
  CHECK(m->props.level == iris2::h264level::k2);
  // Not one duplicate IOVA ever presented while the firmware owned it.
  CHECK(m->props.dup_ftb == 0u);
}

void TestDecodeSelfTest() {
  printf("-- decode: RunH264SelfTest (split-mode DPB + OPB)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  // SYS_INIT_DONE capabilities parsed and printable.
  CHECK(dev.sys_caps.dec_codecs == 0x00030001u);
  CHECK(dev.sys_caps.enc_codecs == 0x00010001u);
  CHECK(dev.sys_caps.max_sessions == 16u);
  CHECK(dev.sys_caps.has_codec_supported != false);
  CHECK(dev.sys_caps.has_max_sessions != false);
  CHECK(LogContains(log, "msg: SYS_INIT_DONE err=0 props=2 dec_codecs=0x00030001 "
                        "enc_codecs=0x00010001 max_sess=16"));

  SelfTestResult result;
  const int32_t rc = RunH264SelfTest(&dev, &result);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  CHECK(result.frames == 1u);
  CHECK(result.width == 128u && result.height == 128u);
  CHECK(result.y_nonzero == 128u * 128u);
  CHECK(result.uv_nonzero == 128u * 64u);
  CHECK(result.y_crc32 == ExpectedLumaCrc());
  CHECK(result.uv_crc32 == ExpectedChromaCrc());
  CHECK(result.stream_bytes == 24731u);
  CHECK(result.seq_changes == 0u);
  CHECK(mock.etb_count == 1u);
  CHECK(mock.frames_done == 1u);
  CHECK(mock.dpb_returns == 1u);
  // FBD demux: the OPB frame moved the counters, the DPB return did not.
  CHECK(dev.counters().fbd == 1u);
  CHECK(dev.counters().fbd_dpb == 1u);
  CHECK(dev.counters().ebd == 1u);
  CHECK(dev.sessions[0].session_state == state::kIdle);  // the self-test closes its own session
  CHECK(LogContains(log, "SELFTEST PASS frames=1"));
  CHECK(LogContains(log, "sess: started sid=1"));
  CHECK(LogContains(log, "msg: EBD tag=0xda600001"));
  CHECK(LogContains(log, "msg: FBD(OPB) 128x128"));
  CHECK(LogContains(log, "msg: FBD(DPB)"));
  // Clean teardown on PASS: Stop -> ReleaseResources -> CloseSession, so the firmware's
  // decoder is not destroyed from RUNNING (the v136 `h264Dec_Destroy err=4102`).
  CHECK(LogContains(log, "sess: stopped"));
  CHECK(LogContains(log, "msg: RELEASE_RESOURCES_DONE"));
  CHECK(dev.sessions[0].session_state == state::kIdle);
  CHECK(dev.sessions[0].out_count == 0u && dev.sessions[0].dpb_count == 0u);
  // Session buffers are pageable (scatter-gather) in this mock.
  CHECK(mock.sg_allocs > 0u);
  CHECK(mock.cache_maints > 0u);
  // Geometry the device derived from VENUS_BUFFER_SIZE, before the session closed.
  CheckSplitModeProtocol(&mock);
  printf("   y_crc=0x%08x uv_crc=0x%08x ms=%u\n", (unsigned)result.y_crc32,
         (unsigned)result.uv_crc32, (unsigned)result.elapsed_ms);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestSelfTest1080p() {
  printf("-- decode: RunH264SelfTest1080p (1920x1080 H.264 High Level 4.2)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  SelfTestResult result;
  const int32_t rc = RunH264SelfTest1080p(&dev, &result);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  CHECK(result.frames == 1u);
  CHECK(result.width == kSelfTest1080pWidth);
  CHECK(result.height == kSelfTest1080pHeight);
  CHECK(result.y_nonzero == kSelfTest1080pExpectedYNonzero);
  CHECK(result.uv_nonzero == kSelfTest1080pExpectedUvNonzero);
  CHECK(result.stream_bytes == kSelfTest1080pSize);
  CHECK(result.stream_crc32 == kSelfTest1080pStreamCrc32);
  // The host mock is not a real decoder, so bit-exactness is REPORTED, never assumed:
  // PASS needs a non-empty frame, and the log says which one we got.
  CHECK(LogContains(log, "bit_exact=0 (want y=0xe2eeaa67 uv=0xb0d6c6a4)"));
  CHECK(strcmp(result.reason, "ok (crc-diff)") == 0);
  CHECK(LogContains(log, "SELFTEST PASS frames=1"));
  // Level follows the size: 1920x1080 is Level 4.2 (8160 MBs fits L4.2, not L4.0), and
  // the profile is High, not the old hard-coded Constrained Baseline.
  CHECK(mock.props.profile_seen == 1u);
  CHECK(mock.props.profile == iris2::h264profile::kHigh);
  CHECK(mock.props.level == iris2::h264level::k42);
  // 1080p VENUS geometry, exactly as the firmware sees it.
  CHECK(LogContains(log, "sess: configure 1920x1080"));
  // COLOR_FMT_NV12_128: 1920 stride, 1088 luma scanlines, 544 chroma scanlines.
  CHECK(dev.sessions[0].out_stride == 1920u);
  CHECK(dev.sessions[0].out_scanlines == 1088u);
  CHECK(dev.sessions[0].out_y_bytes == 2088960u);
  CHECK(dev.sessions[0].out_size == 3133440u);
  CHECK(dev.sessions[0].dpb_size == 3219456u);
  // Internal buffers: SCRATCH 12533760 (raw) and SCRATCH_1 9041664 (raw, aligned 9043968).
  CHECK(LogContains(log, "scratch=12533760/9043968/147456"));
  // Session DMA really went through the scatter-gather path (dma == 0, iova only).
  CHECK(mock.sg_allocs > 0u);
  CHECK(mock.cache_maints > 0u);
  CHECK(LogContains(log, "sg=1"));
  // Clean teardown, and every pageable allocation handed back.
  CHECK(LogContains(log, "sess: stopped"));
  CHECK(LogContains(log, "msg: RELEASE_RESOURCES_DONE"));
  CHECK(dev.sessions[0].session_state == state::kIdle);
  CHECK(dev.sessions[0].out_count == 0u && dev.sessions[0].dpb_count == 0u);
  CHECK(mock.sg_frees >= mock.sg_allocs);
  printf("   y_crc=0x%08x uv_crc=0x%08x frames=%u ms=%u\n", (unsigned)result.y_crc32,
         (unsigned)result.uv_crc32, (unsigned)result.frames, (unsigned)result.elapsed_ms);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// PROFILE_LEVEL_CURRENT used to be hard-coded to Constrained Baseline: every H.264
// stream was decoded by a decoder told the wrong syntax class, and HEVC got no
// PROFILE_LEVEL_CURRENT at all (the firmware then assumes its own default).  The
// property must now follow the codec and the resolution.
void TestProfileLevelSelection() {
  printf("-- decode: PROFILE_LEVEL_CURRENT follows codec + resolution\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  struct Case {
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t profile;
    uint32_t level;
  };
  const Case cases[] = {
      // H.264: High everywhere; the level tier follows the picture size.
      {iris2::codec::kH264, 352u, 288u, iris2::h264profile::kHigh, iris2::h264level::k2},
      {iris2::codec::kH264, 1280u, 720u, iris2::h264profile::kHigh, iris2::h264level::k42},
      {iris2::codec::kH264, 1920u, 1080u, iris2::h264profile::kHigh, iris2::h264level::k42},
      {iris2::codec::kH264, 3840u, 2160u, iris2::h264profile::kHigh, iris2::h264level::k52},
      // HEVC: Main; 8-bit Main up to 1080p is L4.1, above that L5.2.
      {iris2::codec::kHevc, 1920u, 1080u, iris2::hevcprofile::kMain, iris2::hevclevel::k41},
      {iris2::codec::kHevc, 3840u, 2160u, iris2::hevcprofile::kMain, iris2::hevclevel::k52},
  };
  for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    const Case& c = cases[i];
    CHECK(dev.OpenSession(c.codec, c.width, c.height) == kDevOk);
    CHECK(dev.ConfigureDecode() == kDevOk);
    // Exactly one PROFILE_LEVEL_CURRENT per configure, never zero (HEVC regression).
    CHECK(mock.props.profile_seen == 1u);
    CHECK(mock.props.profile == c.profile);
    CHECK(mock.props.level == c.level);
    if (mock.props.profile != c.profile || mock.props.level != c.level) {
      printf("   case %u codec=0x%x %ux%u: got profile=0x%x level=0x%x\n", (unsigned)i,
             (unsigned)c.codec, (unsigned)c.width, (unsigned)c.height,
             (unsigned)mock.props.profile, (unsigned)mock.props.level);
    }
    CHECK(dev.CloseSession() == kDevOk);
  }
  CHECK(mock.props.violations == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// `video.selftest 1080p` must reach the 1080p entry point; bare `video.selftest` must
// still run the 128x128 smoke test.
void TestConsoleSelfTest1080p() {
  printf("-- console: video.selftest 1080p / video.selftest\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  SetBootMask(0u, 0u);
  Iris2Device* dev = Device();
  CHECK(dev != nullptr);
  dev->Init(&transport, &CaptureLog, &log);

  char reply[4096];
  reply[0] = '\0';
  struct Sink {
    char* out;
    uint32_t used;
  } sink{reply, 0u};
  auto emit = [](void* ctx, const char* line) {
    Sink* s = static_cast<Sink*>(ctx);
    const uint32_t room = static_cast<uint32_t>(sizeof(reply)) - s->used;
    if (room < 2u) return;
    const int n = snprintf(s->out + s->used, room, "%s", line);
    if (n > 0) s->used += static_cast<uint32_t>(n);
  };

  CHECK(dagu_video_handle_command("video.selftest 1080p", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] selftest PASS") != nullptr);
  bool ever = false;
  const SelfTestResult* last = LastSelfTest(&ever);
  CHECK(ever);
  CHECK(last->stream_bytes == kSelfTest1080pSize);
  CHECK(last->width == kSelfTest1080pWidth && last->height == kSelfTest1080pHeight);
  CHECK(last->pass == 1u);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.selftest", emit, &sink) == true);
  last = LastSelfTest(&ever);
  CHECK(last->stream_bytes == 24731u);  // the 128x128 I_PCM stream
  CHECK(last->width == 128u && last->height == 128u);
  CHECK(strstr(reply, "[vid] selftest PASS") != nullptr);

  CHECK(dagu_video_handle_command("video.shutdown", emit, &sink) == true);
  MockFree(&mock);
}

void TestSequenceChangeResize() {
  printf("-- decode: SEQ_CHANGED_INSUFFICIENT (growing) -> FLUSH, RELEASE/SET SCRATCH + "
         "SCRATCH_1, reconfig, CONTINUE, DPB FTBs, OPB FTBs\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.seq_resize = 1u;
  // 640x384 needs a 640-byte stride and 384 scanlines under NV12_128:
  // VENUS_BUFFER_SIZE grows from 24576 to 368640 and SCRATCH_1 grows, so this exercises
  // the full recovery.
  mock.mode.resize_width = 640u;
  mock.mode.resize_height = 384u;

  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.sessions[0].out_size == 24576u);
  CHECK(dev.sessions[0].out_stride == 128u);
  CHECK(dev.sessions[0].out_y_bytes == 16384u);
  CHECK(dev.sessions[0].dpb_size == 40960u);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  CHECK(dev.sessions[0].dpb_in_flight_mask == 0xFFu);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0xFFu);
  CHECK(mock.ftb_count == 16u);

  const uint8_t feed[16] = {0};
  CHECK(dev.SubmitInput(feed, sizeof(feed), iris2::flags::kEos, 7u) == kDevOk);
  CHECK(dev.PumpUntil(&dev.stats.fbd_frames, 1u, 2000000u) == kDevOk);
  CHECK(dev.counters().seq_changed_insufficient == 1u);
  // 640x384 -> 640*384 luma + 640*192 chroma = 368640, already 4096-aligned.
  CHECK(dev.sessions[0].out_size == 368640u);
  CHECK(dev.sessions[0].out_stride == 640u);
  CHECK(dev.counters().fbd_frames == 1u);
  CHECK(LogContains(log, "event: SEQ_CHANGED_INSUFFICIENT"));
  CHECK(LogContains(log, "seq: resize 640x384"));
  CHECK(LogContains(log, "SEQ_CHANGED (sufficient)") == false);
  // The v132 fatal is impossible now.
  CHECK(mock.props.dup_ftb == 0u);
  CHECK(mock.props.violations == 0u);
  CHECK(mock.props.frame_size_input_reconfig == 0u);
  CHECK(mock.props.scratch1_set_without_release == 0u);
  // SCRATCH_1 had to grow: RELEASE_BUFFERS came before SET_BUFFERS.
  CHECK(mock.props.release_scratch1_seen == 1u);
  CHECK(mock.release_scratch1_count == 1u);
  CHECK(mock.scratch1_registered == 1u);
  CHECK(mock.props.scratch1_size > 0u);
  // SCRATCH is always released and re-registered on a reconfig, growing or not.
  CHECK(mock.props.release_scratch_seen == 1u);
  CHECK(mock.release_scratch_count == 1u);
  CHECK(mock.props.scratch_set_without_release == 0u);
  CHECK(mock.scratch_registered == 1u);
  CHECK(mock.scratch_size > 0u);
  CHECK(mock.props.scratch_missing_at_continue == 0u);
  // Ordering: FLUSH(OUTPUT) -> RELEASE(S_1) -> SET(S_1) -> OPB FTB -> CONTINUE -> DPB FTB.
  const int32_t flush_at =
      TraceFind(mock, iris2::cmd::kSessionFlush, iris2::flush::kOutput, 0u);
  CHECK(flush_at >= 0);
  const int32_t rel_scratch_at = TraceFind(mock, iris2::cmd::kSessionReleaseBuffers,
                                           iris2::buffer::kInternalScratch,
                                           (flush_at >= 0) ? static_cast<uint32_t>(flush_at)
                                                           : 0u);
  const int32_t set_scratch_at = TraceFind(mock, iris2::cmd::kSessionSetBuffers,
                                           iris2::buffer::kInternalScratch,
                                           (rel_scratch_at >= 0)
                                               ? static_cast<uint32_t>(rel_scratch_at)
                                               : 0u);
  CHECK(rel_scratch_at > flush_at);
  CHECK(set_scratch_at > rel_scratch_at);
  const int32_t rel_at = TraceFind(mock, iris2::cmd::kSessionReleaseBuffers,
                                   iris2::buffer::kInternalScratch1,
                                   (set_scratch_at >= 0)
                                       ? static_cast<uint32_t>(set_scratch_at)
                                       : 0u);
  // Search the *re-registration* after the release, not the initial one in
  // PrepareBuffers().
  const int32_t set_at = TraceFind(mock, iris2::cmd::kSessionSetBuffers,
                                   iris2::buffer::kInternalScratch1,
                                   (rel_at >= 0) ? static_cast<uint32_t>(rel_at) : 0u);
  const int32_t cont_at = TraceFind(mock, iris2::cmd::kSessionContinue, 0xFFFFFFFFu, 0u);
  const int32_t dpb_at = TraceFind(mock, iris2::cmd::kSessionFillBuffer,
                                   iris2::stream_id::kOutput,
                                   (cont_at >= 0) ? static_cast<uint32_t>(cont_at) : 0u);
  const int32_t opb_at = TraceFind(mock, iris2::cmd::kSessionFillBuffer,
                                   iris2::stream_id::kOutput2,
                                   (dpb_at >= 0) ? static_cast<uint32_t>(dpb_at) : 0u);
  CHECK(flush_at >= 0 && rel_at > flush_at && set_at > rel_at);
  // kona order: CONTINUE first, then DPB FTBs, then OPB FTBs.
  CHECK(cont_at > set_at);
  CHECK(dpb_at > cont_at);
  CHECK(opb_at > dpb_at);
  // And ZERO FTBs may be queued between FLUSH(OUTPUT) and CONTINUE: the firmware is
  // still in_reconfig there and v133's early OPB FTBs were the Err_Fatal.
  {
    uint32_t ftbs_in_reconfig = 0u;
    for (int32_t i = flush_at + 1; i >= 0 && i < cont_at; ++i) {
      if (mock.trace_cmd[i] == iris2::cmd::kSessionFillBuffer) ftbs_in_reconfig++;
    }
    CHECK(ftbs_in_reconfig == 0u);
  }
  // FRAME_SIZE was sent twice: ConfigureDecode(INPUT) + ConfigureDecode(OUTPUT2), and
  // the resize re-sent OUTPUT2 only - never the input port.
  {
    uint32_t frame_sizes = 0u;
    for (uint32_t i = 0; i < mock.trace_len; ++i) {
      if (mock.trace_cmd[i] == iris2::cmd::kSessionSetProperty &&
          mock.trace_aux[i] == iris2::prop::kParamFrameSize) {
        frame_sizes++;
      }
    }
    CHECK(frame_sizes == 3u);
  }
  // The zero-length FBDs from FLUSH are arrivals, not frames.
  CHECK(dev.counters().fbd > dev.counters().fbd_frames);
  CHECK(dev.counters().fbd_filled == 640u * 384u * 3u / 2u);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// The v132 hardware repro: the firmware asks for MORE DPB buffers at the SAME geometry.
void TestSequenceChangeSameSize() {
  printf("-- decode: SEQ_CHANGED_INSUFFICIENT same 128x128, fw_min=18 (v134 hardware)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.seq_resize = 1u;
  mock.mode.resize_width = 128u;
  mock.mode.resize_height = 128u;
  mock.mode.resize_fw_min = 18u;  // the v134 hardware value: firmware wants 18 DPBs
  mock.mode.resize_crop = 1u;    // real kona tail also carries INPUT_CROP (28 B)

  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.sessions[0].dpb_count == 8u);
  CHECK(dev.sessions[0].out_count == 8u);
  CHECK(dev.sessions[0].out_size == 24576u);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);

  const uint8_t feed[16] = {0};
  CHECK(dev.SubmitInput(feed, sizeof(feed), iris2::flags::kEos, 7u) == kDevOk);
  CHECK(dev.PumpUntil(&dev.stats.fbd_frames, 1u, 2000000u) == kDevOk);
  // The driver sized from the event's own values, not from its defaults.
  CHECK(dev.sessions[0].seq_fw_min_cnt == 18u);
  CHECK(dev.sessions[0].seq_dpb_count == 18u);
  CHECK(LogContains(log, "fw_min=18"));
  CHECK(dev.counters().seq_changed_insufficient == 1u);
  // fw_min = 18 must fit: the cap is 24, so nothing is clamped away (v134 clamped to 16
  // and the next event was an Err_Fatal).
  CHECK(dev.sessions[0].out_size == 24576u);
  CHECK(dev.sessions[0].dpb_size == 40960u);
  CHECK(dev.sessions[0].dpb_count == 18u);
  CHECK(dev.sessions[0].out_count == 18u);
  CHECK(dev.counters().fbd_frames == 1u);
  // Every slot in the grown range is really allocated and presentable.
  for (uint32_t i = 0; i < 18u; ++i) {
    CHECK(dev.sessions[0].dpb_bufs[i].valid == 1u);
    CHECK(dev.sessions[0].dpb_bufs[i].size == 40960u);
    CHECK(dev.sessions[0].out_bufs[i].valid == 1u);
    CHECK(dev.sessions[0].out_bufs[i].size == 24576u);
  }
  CHECK(dev.sessions[0].dpb_bufs[18].valid == 0u);
  CHECK(dev.sessions[0].out_bufs[18].valid == 0u);
  // SCRATCH scales with the DPB count, so 8 -> 18 has to release and re-register it.
  CHECK(mock.props.release_scratch1_seen == 1u);
  CHECK(mock.release_scratch1_count == 1u);
  CHECK(mock.props.scratch1_set_without_release == 0u);
  CHECK(mock.scratch1_registered == 1u);
  // SCRATCH ("bin buffers") is detached by the firmware too and MUST be released and
  // re-registered.  Its geometry is unchanged at the same session size, so the same DMA
  // allocation (and IOVA) is reused rather than re-allocated.
  CHECK(mock.props.release_scratch_seen == 1u);
  CHECK(mock.release_scratch_count == 1u);
  CHECK(mock.props.scratch_set_without_release == 0u);
  CHECK(mock.props.scratch_iova_reused == 1u);
  CHECK(mock.scratch_registered == 1u);
  CHECK(mock.scratch_size > 0u);
  CHECK(mock.props.scratch_missing_at_continue == 0u);
  // The recovery still flushed first, and continued in order.
  CHECK(mock.flush_count == 1u);
  CHECK(mock.continue_count == 1u);
  const int32_t flush_at =
      TraceFind(mock, iris2::cmd::kSessionFlush, iris2::flush::kOutput, 0u);
  const int32_t cont_at = TraceFind(mock, iris2::cmd::kSessionContinue, 0xFFFFFFFFu, 0u);
  const int32_t dpb_at = TraceFind(mock, iris2::cmd::kSessionFillBuffer,
                                   iris2::stream_id::kOutput,
                                   (cont_at >= 0) ? static_cast<uint32_t>(cont_at) : 0u);
  const int32_t opb_at = TraceFind(mock, iris2::cmd::kSessionFillBuffer,
                                   iris2::stream_id::kOutput2,
                                   (dpb_at >= 0) ? static_cast<uint32_t>(dpb_at) : 0u);
  CHECK(flush_at >= 0 && cont_at > flush_at);
  CHECK(dpb_at > cont_at);
  CHECK(opb_at > dpb_at);
  {
    uint32_t ftbs_in_reconfig = 0u;
    for (int32_t i = flush_at + 1; i >= 0 && i < cont_at; ++i) {
      if (mock.trace_cmd[i] == iris2::cmd::kSessionFillBuffer) ftbs_in_reconfig++;
    }
    CHECK(ftbs_in_reconfig == 0u);
  }
  // Both internal buffers: RELEASE then SET, SCRATCH first, all before CONTINUE.
  {
    const int32_t rel_s = TraceFind(mock, iris2::cmd::kSessionReleaseBuffers,
                                    iris2::buffer::kInternalScratch,
                                    static_cast<uint32_t>(flush_at));
    const int32_t set_s = TraceFind(mock, iris2::cmd::kSessionSetBuffers,
                                    iris2::buffer::kInternalScratch,
                                    (rel_s >= 0) ? static_cast<uint32_t>(rel_s) : 0u);
    const int32_t rel_s1 = TraceFind(mock, iris2::cmd::kSessionReleaseBuffers,
                                     iris2::buffer::kInternalScratch1,
                                     (set_s >= 0) ? static_cast<uint32_t>(set_s) : 0u);
    const int32_t set_s1 = TraceFind(mock, iris2::cmd::kSessionSetBuffers,
                                     iris2::buffer::kInternalScratch1,
                                     (rel_s1 >= 0) ? static_cast<uint32_t>(rel_s1) : 0u);
    CHECK(rel_s > flush_at);
    CHECK(set_s > rel_s);
    CHECK(rel_s1 > set_s);
    CHECK(set_s1 > rel_s1);
    CHECK(cont_at > set_s1);
  }
  // All 18 DPB and all 18 OPB buffers are re-presented after the CONTINUE, in kona
  // order (DPB first, then OPB).
  {
    uint32_t dpb_ftbs = 0u;
    uint32_t opb_ftbs = 0u;
    for (int32_t i = cont_at; i >= 0 && i < static_cast<int32_t>(mock.trace_len); ++i) {
      if (mock.trace_cmd[i] != iris2::cmd::kSessionFillBuffer) continue;
      if (mock.trace_aux[i] == iris2::stream_id::kOutput) {
        dpb_ftbs++;
      } else {
        opb_ftbs++;
      }
      if (opb_ftbs != 0u) CHECK(dpb_ftbs == 18u);  // no DPB after the first OPB
    }
    CHECK(dpb_ftbs == 18u);
    CHECK(opb_ftbs == 18u);
  }
  // INPUT_CROP (28 B) is skipped cleanly and DPB_COUNTS is still reached.
  CHECK(LogContains(log, "unknown=0"));
  CHECK(dev.sessions[0].seq_fw_min_cnt == 18u);
  CHECK(dev.sessions[0].seq_dpb_count == 18u);
  // No duplicate IOVA, no input reconfig, no un-released SCRATCH_1.
  CHECK(mock.props.dup_ftb == 0u);
  CHECK(mock.props.violations == 0u);
  CHECK(mock.props.frame_size_input_reconfig == 0u);
  CHECK(mock.props.scratch1_set_without_release == 0u);
  CHECK(mock.etb_count == 1u);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestSufficientSequenceChange() {
  printf("-- decode: SEQ_CHANGED sufficient -> CONTINUE, buffers untouched\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  const uint32_t out_before = dev.sessions[0].out_size;
  const uint32_t iova_before = dev.sessions[0].out_bufs[0].iova;
  // Presenting an in-flight buffer again must be a no-op: the firmware already owns
  // that IOVA and a second FTB for it is the v132 fatal.
  const uint32_t ftb_before = mock.ftb_count;
  CHECK(dev.SubmitOutput(0) == kDevOk);
  CHECK(dev.SubmitDpb(0) == kDevOk);
  CHECK(mock.ftb_count == ftb_before);
  CHECK(mock.props.dup_ftb == 0u);
  // A geometry-only event: same 128x128, nothing to re-allocate.
  SendSequenceChanged(&mock, dev.sessions[0].sid, 128u, 128u, 0u);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.counters().seq_changed == 1u);
  CHECK(dev.counters().seq_changed_insufficient == 0u);
  CHECK(mock.continue_count == 1u);
  CHECK(dev.sessions[0].out_size == out_before);
  CHECK(dev.sessions[0].out_bufs[0].iova == iova_before);
  CHECK(LogContains(log, "event: SEQ_CHANGED (sufficient)"));
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestSmallResolutionRejected() {
  printf("-- decode: 64x64 rejected by firmware (IRIS2 min 96x96)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 64u, 64u) == kDevOk);
  // The driver does not know the firmware's minimum: it sends FRAME_SIZE and the
  // firmware answers SESSION_ERROR 0x1008.
  (VOID)dev.ConfigureDecode();
  CHECK(dev.PumpUntil(&dev.stats.session_error, 1u, 200000u) == kDevOk);
  CHECK(dev.counters().session_error == 1u);
  CHECK(dev.counters().last_error == iris2::hfierr::kSessionUnsupportedSetting);
  CHECK(dev.sessions[0].session_state == state::kError);
  CHECK(mock.props.violations == 1u);
  CHECK(LogContains(log, "event: SESSION_ERROR"));
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// CacheMaintainRange(): the range-form cache maintenance.
//
// The old CacheMaintain() always cleaned the WHOLE allocation.  At 1080p the OPB is 4.5
// MiB while the decoded picture is 3.1 MiB, and the input slot is 8.8 MiB at 4K: a full
// flush every frame is a fixed per-frame tax.  This test pins the exact byte counts the
// transport sees, including the "0 bytes = no call" and "clamp to size" rules.
// ---------------------------------------------------------------------------
void TestCacheMaintainRange() {
  printf("-- cache: CacheMaintainRange() cleans exactly the bytes requested\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  MockTransport(&mock, &transport);
  dev.Init(&transport, &CaptureLog, &log);
  CHECK(dev.hw_present());

  static uint8_t pageable[8192];
  DmaBuffer sg;
  memset(&sg, 0, sizeof(sg));
  sg.va = pageable;
  sg.iova = 0x12345000u;
  sg.size = 4096u;
  sg.valid = 1u;
  sg.is_sg = 1u;

  // 0 bytes: the CPU touched nothing, so the transport must not be called at all.
  uint32_t calls = mock.cache_maints;
  dev.CacheMaintainRange(&sg, 0u);
  CHECK(mock.cache_maints == calls);

  // Exactly the range: DecodeFrame() passes the picture bytes, not the allocation size.
  dev.CacheMaintainRange(&sg, 640u);
  CHECK(mock.cache_maints == calls + 1u);
  CHECK(mock.last_cm_bytes == 640u);
  CHECK(mock.last_cm_va == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pageable)));

  // Over-size requests clamp to buf->size instead of walking past the mapping.
  calls = mock.cache_maints;
  dev.CacheMaintainRange(&sg, 1u << 20);
  CHECK(mock.cache_maints == calls + 1u);
  CHECK(mock.last_cm_bytes == sg.size);

  // CacheMaintain() is CacheMaintainRange(buf, buf->size).
  calls = mock.cache_maints;
  dev.CacheMaintain(&sg);
  CHECK(mock.cache_maints == calls + 1u);
  CHECK(mock.last_cm_bytes == sg.size);

  // A contiguous (Device-nGnRnE) buffer is mapped uncached: never touched.  Neither is a
  // freed slot or a null pointer.
  DmaBuffer contiguous = sg;
  contiguous.is_sg = 0u;
  DmaBuffer freed = sg;
  freed.valid = 0u;
  calls = mock.cache_maints;
  dev.CacheMaintain(&contiguous);
  dev.CacheMaintainRange(&contiguous, 64u);
  dev.CacheMaintain(&freed);
  dev.CacheMaintainRange(nullptr, 64u);
  CHECK(mock.cache_maints == calls);

  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// Input ETB ownership (in_in_flight_mask).
//
// The ring handed out in_bufs[in_next % in_count] unconditionally: with two input slots
// and no EBD back yet, the third frame overwrote a buffer the firmware was still reading
// (the input-side twin of the v132 duplicate-FTB fatal).  The mask makes "the firmware
// owns it" explicit; a full pool keeps the old ring order so a firmware that batches EBDs
// cannot wedge the pipeline.
// ---------------------------------------------------------------------------
void TestInputInFlightOwnership() {
  printf("-- decode: input ETB ownership mask (busy slot skipped, EBD clears)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  CHECK(dev.sessions[0].in_count == 2u);
  CHECK(dev.sessions[0].in_in_flight_mask == 0u);

  const uint8_t feed[16] = {0};
  // Slot 0 - the one the ring would pick - still belongs to the firmware.  SubmitInput()
  // must pick slot 1; the mask before the EBD is dispatched is the proof (bit0 was
  // already set by the test, so 0b11 means "slot 1 was used", 0b01 means "slot 0 was
  // overwritten anyway").
  dev.sessions[0].in_in_flight_mask = 1u;
  CHECK(dev.SubmitInput(feed, sizeof(feed), 0u, 11u) == kDevOk);
  CHECK(dev.sessions[0].in_in_flight_mask == 0b11u);
  // The EBD for that ETB is already in the MSGQ; dispatching it clears exactly the bit of
  // the slot the firmware returned (matched by IOVA, not by the caller's tag).
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.sessions[0].in_in_flight_mask == 0b01u);

  // Both slots owned by the firmware: the ring order is used again, and the warning names
  // the slot so the fallback is visible instead of silent.
  dev.sessions[0].in_in_flight_mask = 0b11u;
  CHECK(dev.SubmitInput(feed, sizeof(feed), 0u, 12u) == kDevOk);
  CHECK(LogContains(log, "all 2 input slots are in flight"));
  CHECK(dev.sessions[0].in_in_flight_mask == 0b11u);  // same slot, bit already set
  CHECK(dev.PollOnce() >= 0);
  // in_next was 2 after the first ETB, so the fallback slot was 0: bit0 cleared, bit1
  // (set by the test) survives.
  CHECK(dev.sessions[0].in_in_flight_mask == 0b10u);

  CHECK(dev.Flush(iris2::flush::kInput) == kDevOk);
  CHECK(dev.sessions[0].in_in_flight_mask == 0u);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.sessions[0].in_in_flight_mask == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// ETB log gate (v148b regression).
//
// The gate used to be `if (in_next <= 4u || flags != 0u)`, written when in_next was a
// monotonically increasing submit counter.  Once in_next became the rotation cursor over
// in_bufs[] (`in_next = idx + 1u`, in_count == 2) it is only ever 1 or 2, so the condition
// was ALWAYS true: every frame of every session printed a `sess: ETB` line (1000+ lines
// per 4K playback).  The gate now reads in_submit_total, a monotonic per-session ETB
// counter, so only the first four frames print, plus any frame that carries a flag.
// ---------------------------------------------------------------------------
void TestEtbLogGate() {
  printf("-- decode: ETB log gate prints 4 lines, not one per frame\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  CHECK(dev.sessions[0].in_count == 2u);         // the rotation modulus behind the regression
  CHECK(dev.sessions[0].in_submit_total == 0u);  // zeroed by Init()/OpenSession()

  const uint8_t feed[16] = {0};
  ResetLog(&log);
  // Ten ordinary frames (flags == 0).  Each EBD is drained so the in-flight mask frees
  // the slot and the ring really rotates 1,2,1,2,... - exactly the value the old gate
  // read, and why it never closed.
  for (uint32_t i = 0; i < 10u; ++i) {
    CHECK(dev.SubmitInput(feed, sizeof(feed), 0u, 100u + i) == kDevOk);
    CHECK(dev.PollOnce() >= 0);  // EBD for that ETB: the slot comes back
    CHECK(dev.sessions[0].in_in_flight_mask == 0u);
    CHECK(dev.sessions[0].in_next == ((i % 2u) == 0u ? 1u : 2u));  // 1..2, never > 4
  }
  CHECK(dev.sessions[0].in_submit_total == 10u);
  // The whole point: 4 lines, not 10.
  CHECK(CountLogContains(log, "sess: ETB #") == 4u);
  CHECK(LogContains(log, "sess: ETB #1 "));
  CHECK(LogContains(log, "sess: ETB #4 "));
  CHECK(!LogContains(log, "sess: ETB #5 "));
  CHECK(!LogContains(log, "sess: ETB #10 "));

  // An EOS frame still prints whatever the counter says, and the ordinal in the line is
  // the real frame number (11), not a 1/2 slot id.
  ResetLog(&log);
  CHECK(dev.SubmitInput(feed, sizeof(feed), iris2::flags::kEos, 110u) == kDevOk);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.sessions[0].in_submit_total == 11u);
  CHECK(CountLogContains(log, "sess: ETB #") == 1u);
  CHECK(LogContains(log, "sess: ETB #11 "));
  CHECK(LogContains(log, "flags=0x00000001"));  // EOS (iris2::flags::kEos): why it printed

  CHECK(dev.Flush(iris2::flush::kInput) == kDevOk);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.sessions[0].in_submit_total == 0u);  // FreeSessionBuffers() zeroes it for the next session
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// EBD per-session log gate (v151, 4K30 HEVC on hardware 9).
//
// Real IRIS2 stamps flags=0x1 on the EBD of EVERY frame of an HEVC 4K30 session.  The
// old gate was `stats.ebd <= 4 || flags != 0`, so that flag turned the first-four-frames
// throttle into "print every frame": 302 lines/s on the serial console.  The gate now
// reads stats.ebd_logged (reset by OpenSession()/FreeSessionBuffers()) and ignores the
// buffer flags entirely.
// ---------------------------------------------------------------------------
void TestEbdLogGate() {
  printf("-- decode: EBD log gate prints 4 lines even with flags=0x1 every frame\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kHevc, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  CHECK(dev.stats.ebd_logged == 0u);  // OpenSession() reset it

  // Every EBD of this session carries flags=0x1, exactly like the 9 号机 capture.
  mock.mode.ebd_flags = 0x1u;
  const uint8_t feed[16] = {0};
  ResetLog(&log);
  for (uint32_t i = 0; i < 10u; ++i) {
    CHECK(dev.SubmitInput(feed, sizeof(feed), 0u, 200u + i) == kDevOk);
    CHECK(dev.PollOnce() >= 0);  // EBD (flags=0x1) for that ETB
  }
  CHECK(dev.stats.ebd == 10u);        // ten EBDs really arrived
  CHECK(dev.stats.ebd_logged == 4u);  // ... but only four were worth a line
  CHECK(CountLogContains(log, "msg: EBD") == 4u);
  CHECK(LogContains(log, "msg: EBD tag=0x000000c8"));  // frame 0, tag 200
  CHECK(!LogContains(log, "msg: EBD tag=0x000000d1"));  // frame 9, tag 209
  CHECK(LogContains(log, "flags=0x00000001"));  // the flag itself is still printed

  // A second session re-opens the gate: four more lines, not zero (the old lifetime
  // counter gate would have stayed silent for every session after the first).
  CHECK(dev.Flush(iris2::flush::kInput) == kDevOk);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.stats.ebd_logged == 0u);  // FreeSessionBuffers() reset it

  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// FBD(OPB) per-session log gate + ts echo (v151).
//
// The old gate was `stats.fbd_frames <= 4`, and that counter only ever grows, so the
// second video session printed no FBD(OPB) header at all.  It now reads stats.fbd_logged
// (per session) and the line carries ts= (the firmware's echo of the ETB timestamp) -
// the on-wire proof that submit/reorder tagging works.
// ---------------------------------------------------------------------------
void TestPerSessionFbdLog() {
  printf("-- decode: FBD(OPB) log gate restarts per session and prints ts=\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  // A keyframe FBD carries HFI_BUFFERFLAG_SYNCFRAME (0x20), the only flag the abnormal-
  // flags branch tolerates; anything else prints on every frame by design.
  mock.mode.fbd_flags = iris2::flags::kSyncFrame;
  const uint8_t feed[16] = {0};

  // --- session 1: exhaust the gate (5 frames -> exactly 4 lines) --------------
  CHECK(dev.OpenSession(iris2::codec::kHevc, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  ResetLog(&log);
  for (uint32_t i = 0; i < 5u; ++i) {
    CHECK(dev.SubmitInput(feed, sizeof(feed), 0u, 300u + i) == kDevOk);
    CHECK(dev.PollOnce() >= 0);  // EBD + FBD(OPB) + FBD(DPB)
  }
  CHECK(dev.stats.fbd_frames == 5u);
  CHECK(dev.stats.fbd_logged == 4u);
  CHECK(CountLogContains(log, "msg: FBD(OPB)") == 4u);
  CHECK(LogContains(log, "ts=0xda600001"));  // the mock echoes the ETB tag as timestamp

  CHECK(dev.Flush(iris2::flush::kInput) == kDevOk);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.stats.fbd_logged == 0u);  // per-session, not lifetime

  // --- session 2: the same device must log its own first four frames -----------
  const uint32_t fbd_frames_before = dev.stats.fbd_frames;  // lifetime: 5
  CHECK(dev.OpenSession(iris2::codec::kHevc, 128u, 128u) == kDevOk);
  CHECK(dev.stats.fbd_logged == 0u);  // OpenSession() re-armed the gate
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  ResetLog(&log);
  for (uint32_t i = 0; i < 6u; ++i) {
    CHECK(dev.SubmitInput(feed, sizeof(feed), 0u, 400u + i) == kDevOk);
    CHECK(dev.PollOnce() >= 0);
  }
  CHECK(dev.stats.fbd_frames == fbd_frames_before + 6u);
  CHECK(dev.stats.fbd_logged == 4u);
  // The v148/lifetime bug: this used to be 0 because fbd_frames was already > 4.
  CHECK(CountLogContains(log, "msg: FBD(OPB)") == 4u);
  CHECK(LogContains(log, "msg: FBD(OPB) 128x128"));
  CHECK(LogContains(log, "ts=0xda600001"));

  CHECK(dev.Flush(iris2::flush::kInput) == kDevOk);
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestSysErrorSfr() {
  printf("-- decode: SYS_ERROR dumps the firmware SFR text\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.sys_error = 1u;
  Iris2Device dev;
  HwTransport transport;
  // Init() copies the transport, so smmu_diag is installed before the copy - exactly
  // where BuildKernelTransport() sets it, i.e. before any boot can fail.
  MockTransport(&mock, &transport);
  transport.smmu_diag = &MockSmmuDiag;
  dev.Init(&transport, &CaptureLog, &log);
  CHECK(dev.Boot() == kDevOk);
  // Mock firmware NoC error-logger registers: the fabric side of the same SYS_ERROR.
  RegSet(&mock, iris2::regs::kNocErlMainErrVldLow, 0x000000ffu);
  RegSet(&mock, iris2::regs::kNocErlMainErrLog0Low, 0x80000001u);
  RegSet(&mock, iris2::regs::kNocErlMainErrLog1Low, 0x80000002u);
  RegSet(&mock, iris2::regs::kNocErlMainErrLog2Low, 0x80000003u);
  RegSet(&mock, iris2::regs::kNocErlMainErrLog3Low, 0x80000004u);
  SelfTestResult result;
  const int32_t rc = RunH264SelfTest(&dev, &result);
  CHECK(rc != kDevOk);
  CHECK(result.pass == 0u);
  CHECK(dev.counters().sys_error == 1u);
  CHECK(dev.counters().last_error == 0xdeadbeadu);
  CHECK(LogContains(log, "event: SYS_ERROR data1=0xdeadbead"));
  CHECK(LogContains(log, "FW: vdec subsystem failure reason: DPB underflow"));
  // The ASCII DBGQ payload from byte offset 24, sanitized (CRLF stripped by the printer).
  CHECK(dev.counters().dbg_read >= 1u);
  CHECK(LogContains(log, "dbg: [0x1] \"vdec: fatal error: buffer corrupt\""));
  // Fabric + IOMMU evidence on the very same SYS_ERROR as the SFR text.
  CHECK(LogContains(log,
                    "noc-err: vld=0x000000ff log0=0x80000001 log1=0x80000002 "
                    "log2=0x80000003 log3=0x80000004"));
  CHECK(LogContains(log,
                    "smmu-fault: cb_fsr=0x00000002 cb_far=0x0000000086e00ffc "
                    "fsynr0=0x00000001 sctlr=0x00c40000 actlr=0x00000000"));
  CHECK(LogContains(log,
                    "smmu-gr0: gfsr=0x00000008 synr0=0x00000011 synr1=0x00000022 "
                    "synr2=0x00000033 smr=0x00008000 s2cr=0x00000003"));
  CHECK(LogContains(log, "SELFTEST FAIL"));
  (void)dev.Shutdown();
  MockFree(&mock);
}


// ---------------------------------------------------------------------------
// v152: external (zero-copy) OPB mode.
//
// IRIS2 decodes in dynamic buffer mode and never receives SET_BUFFERS(OUTPUT2), so an
// FTB(stream_id 1) may name ANY legal IOVA.  SetExternalOpbMode(true) therefore keeps the
// firmware-facing contract identical (it still declares the kona minimum of 8 OPB buffers
// and VENUS_BUFFER_SIZE(NV12_128)) while allocating ONE internal slot as the copy
// fallback, and presents NO internal OPB FTB at all: every frame brings its own IOVA.
// The external FBD must not disturb the internal ownership bitmask either - its
// output_tag is the caller's frame index, which can collide with a small slot index.
// ---------------------------------------------------------------------------
void TestExternalOpbMode() {
  printf("-- decode: SetExternalOpbMode(true) -> declare 8 / allocate 1, zero OPB FTBs, "
         "external FBD keeps the mask clean\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.ExternalOpbMode() == false);   // default: the proven internal pool

  dev.SetExternalOpbMode(true);
  CHECK(dev.ExternalOpbMode() == true);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  // Declared vs internal, kept apart on purpose.
  CHECK(dev.sessions[0].opb_declared_count == 8u);
  CHECK(dev.sessions[0].out_count == 1u);
  CHECK(dev.sessions[0].out_size == 24576u);           // VENUS_BUFFER_SIZE(NV12_128, 128, 128)
  CHECK(mock.props.count_opb == 8u);       // the firmware is told 8 ...
  CHECK(mock.props.min_opb == 24576u);     // ... and the NV12_128 minimum size
  CHECK(mock.props.plane_y_stride == 128u && mock.props.plane_y_scanlines == 32u);
  CHECK(mock.props.plane_uv_stride == 128u && mock.props.plane_uv_scanlines == 16u);
  CHECK(LogContains(log, "declared_opb=8 ext=1"));

  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.sessions[0].out_bufs[0].valid == 1u);      // exactly one internal fallback slot
  CHECK(dev.sessions[0].out_bufs[0].size == 24576u);
  CHECK(dev.sessions[0].out_bufs[1].valid == 0u);
  CHECK(LogContains(log, "external OPB mode: 1 internal fallback slot(s) allocated, 8 declared"));
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);

  // SubmitAllOutputs: every DPB, NOT ONE OPB.
  const uint32_t ftb_before = mock.ftb_count;
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  CHECK(mock.ftb_count == ftb_before + dev.sessions[0].dpb_count);
  CHECK(dev.sessions[0].dpb_in_flight_mask == 0xFFu);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);

  // SubmitExternalOutput carries the caller's IOVA and tag verbatim.
  const uint32_t ext_iova = 0x90000000u;  // not in the mock's allocation table on purpose
  CHECK(dev.SubmitExternalOutput(ext_iova, dev.sessions[0].out_size, 3u) == kDevOk);
  CHECK(mock.ftb_count == ftb_before + dev.sessions[0].dpb_count + 1u);
  CHECK(mock.last_opb_iova == ext_iova);
  CHECK(dev.counters().ext_ftb == 1u);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);     // no internal slot was consumed
  // An FTB smaller than VENUS_BUFFER_SIZE(NV12_128) is the firmware's fatal: refuse it.
  CHECK(dev.SubmitExternalOutput(ext_iova, dev.sessions[0].out_size - 1u, 3u) == kDevErrBadArg);
  CHECK(dev.SubmitExternalOutput(0u, dev.sessions[0].out_size, 3u) == kDevErrBadArg);
  CHECK(mock.ftb_count == ftb_before + dev.sessions[0].dpb_count + 1u);
  CHECK(mock.props.dup_ftb == 0u);

  // The external FBD: tag 3 is out of range for a 1-slot pool, and even tag 0 (which IS
  // in range) must not clear bit 0 unless the packet_buffer matches out_bufs[0].
  const uint32_t filled = 128u * 128u * 3u / 2u;
  SendFbd(&mock, dev.sessions[0].sid, iris2::stream_id::kOutput2, 128u, 128u, 3u, ext_iova, filled);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  CHECK(dev.sessions[0].out_bufs[0].valid == 1u);
  CHECK(dev.counters().fbd_frames == 1u);
  CHECK(dev.counters().fbd_packet_buffer == ext_iova);
  SendFbd(&mock, dev.sessions[0].sid, iris2::stream_id::kOutput2, 128u, 128u, 0u, ext_iova, filled);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);     // tag 0 did not clear the fallback's bit
  CHECK(dev.counters().fbd_frames == 2u);

  // The internal fallback still works the normal way when it IS presented: its own FBD
  // (packet_buffer == out_bufs[0].iova) clears its bit.
  CHECK(dev.SubmitOutput(0u) == kDevOk);
  CHECK((dev.sessions[0].opb_in_flight_mask & 1u) == 1u);
  SendFbd(&mock, dev.sessions[0].sid, iris2::stream_id::kOutput2, 128u, 128u, 0u,
          dev.sessions[0].out_bufs[0].iova, filled);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  CHECK(dev.counters().fbd_frames == 3u);

  // A session end clears the mode, so the next session is the proven internal-pool one.
  CHECK(dev.CloseSession() == kDevOk);
  CHECK(dev.ExternalOpbMode() == false);
  CHECK(dev.sessions[0].opb_declared_count == 0u);
  CHECK(mock.props.dup_ftb == 0u);
  CHECK(mock.props.violations == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestSessionError() {
  printf("-- decode: SESSION_ERROR -> FAIL, not a false PASS\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.session_error = 1u;
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  SelfTestResult result;
  const int32_t rc = RunH264SelfTest(&dev, &result);
  CHECK(rc != kDevOk);
  CHECK(result.pass == 0u);
  CHECK(result.frames == 0u);
  CHECK(dev.counters().session_error == 1u);
  CHECK(LogContains(log, "event: SESSION_ERROR"));
  CHECK(LogContains(log, "SELFTEST FAIL"));
  CHECK(dev.sessions[0].session_state == state::kIdle);
  MockFree(&mock);
}

void TestConsoleCommands() {
  printf("-- console: video.* family\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);

  // Install the mock on the process-wide device the console talks to.
  SetBootMask(0u, 0u);
  Iris2Device* dev = Device();
  CHECK(dev != nullptr);
  dev->Init(&transport, &CaptureLog, &log);

  char reply[8192];
  reply[0] = '\0';
  struct Sink {
    char* out;
    uint32_t used;
  } sink{reply, 0u};
  auto emit = [](void* ctx, const char* line) {
    Sink* s = static_cast<Sink*>(ctx);
    const uint32_t room = static_cast<uint32_t>(sizeof(reply)) - s->used;
    if (room < 2u) return;
    const int n = snprintf(s->out + s->used, room, "%s", line);
    if (n > 0) s->used += static_cast<uint32_t>(n);
  };

  // A non-video command must be declined so the USB console walks on.
  CHECK(dagu_video_handle_command("wifi.status", emit, &sink) == false);
  CHECK(dagu_video_handle_command("", emit, &sink) == false);
  CHECK(dagu_video_handle_command(nullptr, emit, &sink) == false);

  // status before anything happened: no hardware touched, no crash.
  CHECK(dagu_video_handle_command("video.status", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] bootarg dagu-video=0x0") != nullptr);
  CHECK(strstr(reply, "[vid] selftest not run") != nullptr);
  CHECK(strstr(reply, "[vid] state booted=0") != nullptr);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.bringup", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] bringup ok booted=1") != nullptr);
  CHECK(strstr(reply, "version=\"VIDEO-1.0.0-dagu\"") != nullptr);
  CHECK(dev->booted());

  // `video.status` prints the SYS_INIT_DONE capabilities the firmware reported.
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.status", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] caps valid=1 dec=0x00030001 enc=0x00010001 max_sess=16") != nullptr);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.regs", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] regs base=0x0aa00000") != nullptr);
  CHECK(strstr(reply, "CTRL_STATUS") != nullptr);
  CHECK(strstr(reply, "QTBL_INFO") != nullptr);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.selftest", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] selftest PASS") != nullptr);
  CHECK(strstr(reply, "frames=1") != nullptr);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.status", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] selftest PASS") != nullptr);
  CHECK(strstr(reply, "[vid] irq intid=206 attached=1") != nullptr);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.frobnicate", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] unknown command") != nullptr);

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.shutdown", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] shutdown rc=0 booted=0") != nullptr);
  CHECK(!dev->booted());

  // Leading whitespace is tolerated (the console trims, but be robust).
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("   video.status", emit, &sink) == true);
  MockFree(&mock);
}

// `video.opp`: the read-only report (cmd-db + counters + videocc snapshot), the live corner
// switch, and the argument refusals. Two facts matter beyond "it printed something":
//   * the no-argument form never writes a TCS and never touches videocc (read-only promise);
//   * an argument that is not exactly 0..3 is refused WITHOUT reaching SetOppLevel, so a
//     typo can never move the clock.
void TestConsoleOpp() {
  printf("-- console: video.opp (read-only / switch / argument refusal)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);

  SetBootMask(1u, 0u);
  SetTargetOpp(0u);
  Iris2Device* dev = Device();
  CHECK(dev != nullptr);
  dev->Init(&transport, &CaptureLog, &log);

  char reply[8192];
  reply[0] = '\0';
  struct Sink {
    char* out;
    uint32_t used;
  } sink{reply, 0u};
  auto emit = [](void* ctx, const char* line) {
    Sink* s = static_cast<Sink*>(ctx);
    const uint32_t room = static_cast<uint32_t>(sizeof(reply)) - s->used;
    if (room < 2u) return;
    const int n = snprintf(s->out + s->used, room, "%s", line);
    if (n > 0) s->used += static_cast<uint32_t>(n);
  };

  // --- not booted: the report answers, the switch is refused -----------------------------
  CHECK(dagu_video_handle_command("video.opp", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] opp target=0") != nullptr);
  CHECK(strstr(reply, "active=0") != nullptr);
  CHECK(strstr(reply, "booted=0") != nullptr);
  // The four corners, with the /3 VPU column the divider measurement confirms.
  CHECK(strstr(reply, "LOW_SVS rcg=720MHz vpu=240MHz L=0x25 alpha=0x8000 mmcx=64 mx=128") !=
        nullptr);
  CHECK(strstr(reply, "rcg=1014MHz vpu=338MHz L=0x34 alpha=0xd000 mmcx=128 mx=128") != nullptr);
  CHECK(strstr(reply, "rcg=1098MHz vpu=366MHz L=0x39 alpha=0x3000 mmcx=192 mx=192") != nullptr);
  CHECK(strstr(reply, "rcg=1332MHz vpu=444MHz L=0x45 alpha=0x6000 mmcx=256 mx=192") != nullptr);
  // First real look at the AOP's table; on the host the cmd-db has no backend, and saying
  // so with the errno is the correct answer rather than a fabricated table.
  CHECK(strstr(reply, "rpmh mmcx.lvl") != nullptr);
  CHECK(strstr(reply, "rpmh mx.lvl") != nullptr);
  CHECK(strstr(reply, "rpmh init=") != nullptr);
  CHECK(strstr(reply, "opp snapshot unavailable (not booted") != nullptr);
  CHECK(mock.snapshot_reads == 0u);  // no videocc read while unpowered

  const uint32_t opp_sets = mock.opp_set_count;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.opp 1", emit, &sink) == true);
  CHECK(strstr(reply, "opp refused: not booted") != nullptr);
  CHECK(mock.opp_set_count == opp_sets);  // not-booted switch never reaches SetOppLevel

  // --- argument refusals: 4, -1, "abc", "1 2" all stay away from the hardware -----------
  const char* bad[] = {"video.opp 4", "video.opp -1", "video.opp abc", "video.opp 1 2",
                       "video.opp 0x1"};
  for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
    sink.used = 0;
    reply[0] = '\0';
    CHECK(dagu_video_handle_command(bad[i], emit, &sink) == true);
    CHECK(strstr(reply, "not a corner (use video.opp 0|1|2|3)") != nullptr);
    CHECK(mock.opp_set_count == opp_sets);  // refused argument never reaches the driver
  }

  // `video.help` names the command and the boot argument.
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.help", emit, &sink) == true);
  CHECK(strstr(reply, "video.opp [0..3]") != nullptr);
  CHECK(strstr(reply, "dagu-video-opp=<0..3>") != nullptr);

  // --- booted: the switch lands and the readback is printed -----------------------------
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.bringup", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] bringup ok booted=1") != nullptr);
  CHECK(mock.opp_set_count == 0u);  // default dagu-video-opp=0 boots without a switch
  mock.snapshot_ok = true;  // the powered block now answers the read-only snapshot

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.opp", emit, &sink) == true);
  CHECK(strstr(reply, "opp=0 (LOW_SVS) mode=") != nullptr);
  CHECK(strstr(reply, "pll0 L=0x25 alpha=0x8000") != nullptr);
  CHECK(strstr(reply, "div(mvs0=2 /3, mvs0c=2 /3)") != nullptr);

  // A refused switch must leave AutoOpp unlocked: only a landed corner pins the scheduler.
  mock.opp_rc = -16;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.opp 1", emit, &sink) == true);
  CHECK(strstr(reply, "opp rc=-16 refused; corner unchanged") != nullptr);
  CHECK(!OppManualLock());
  CHECK(mock.opp_set_count == 1u);
  CHECK(mock.opp_last_level == 1u);
  mock.opp_rc = 0;

  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.opp 3", emit, &sink) == true);
  CHECK(strstr(reply, "opp switch 3 (NOM)") != nullptr);
  CHECK(strstr(reply, "opp rc=0 latched") != nullptr);
  CHECK(strstr(reply, "opp=3 (NOM)") != nullptr);
  CHECK(strstr(reply, "pll0 L=0x45 alpha=0x6000") != nullptr);
  CHECK(OppManualLock());
  CHECK(mock.opp_set_count == 2u);
  CHECK(mock.opp_last_level == 3u);

  // A refused vote is printed with its raw errno (-16: both Active TCS busy) and the corner
  // does not move.
  mock.opp_rc = -16;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.opp 1", emit, &sink) == true);
  CHECK(strstr(reply, "opp rc=-16 refused; corner unchanged") != nullptr);
  CHECK(mock.opp_set_count == 3u);
  CHECK(mock.opp_last_level == 1u);
  CHECK(strstr(reply, "opp=3 (NOM)") != nullptr);  // unchanged readback
  CHECK(OppManualLock());  // already pinned by the earlier success: refusal does not unpin

  // `video.opp auto` releases the manual pin and falls back to LOW_SVS while idle.
  mock.opp_rc = 0;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.opp auto", emit, &sink) == true);
  CHECK(!OppManualLock());
  CHECK(strstr(reply, "opp mode=auto idle -> 0 (LOW_SVS 240MHz) rc=0") != nullptr);

  // --- `dagu-video-opp` plumbing: BringUp hands the corner to Boot(), which applies it ---
  // Boot() applies the corner right after the power hook's 720 MHz boost, so a fresh boot
  // is required: shut the current session down first (the mock's queue view follows the
  // ucregion allocation).
  mock.opp_rc = 0;
  SetTargetOpp(2u);
  CHECK(dev->Shutdown() == kDevOk);
  Iris2Device* dev2 = Device();
  CHECK(dev2 != nullptr);
  dev2->Init(&transport, &CaptureLog, &log);
  mock.opp_set_count = 0u;
  mock.snapshot_opp = 0u;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.bringup", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] bringup ok booted=1") != nullptr);
  CHECK(mock.opp_set_count == 1u);  // Boot() applies dagu-video-opp
  CHECK(mock.opp_last_level == 2u);

  SetTargetOpp(0u);
  SetBootMask(0u, 0u);
  CHECK(dagu_video_handle_command("video.shutdown", emit, &sink) == true);
  MockFree(&mock);
}

void TestModuleInitIdle() {
  printf("-- boot arg: dagu-video=0 touches nothing\n");
  // mask 0 is the default and must not map a window or read a register.  A transport
  // whose hooks all count calls proves "nothing" rather than assuming it.
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Device()->Init(&transport, &CaptureLog, &log);
  const uint32_t before = ModuleInitRuns();
  const unsigned publish_before = g_publish_calls;
  SetBootMask(0u, 0u);
  dagu_video_module_init();
  CHECK(ModuleInitRuns() == before + 1u);
  CHECK(g_publish_calls == publish_before);  // idle: nothing to publish
  CHECK(!Device()->booted());
  CHECK(RegGet(&mock, iris2::regs::kCtrlInit) == 0u);
  CHECK(LogContains(log, "idle (dagu-video=0"));

  // The once-guard makes a second entry a no-op: one module init per boot, never a second
  // hardware bring-up (bsd_init calls it once; nothing else may).
  ResetLog(&log);
  SetBootMask(1u, 0u);
  dagu_video_module_init();
  CHECK(ModuleInitRuns() == before + 1u);
  CHECK(g_publish_calls == publish_before);
  CHECK(!Device()->booted());
  CHECK(!LogContains(log, "module_init mask=0x1"));

  // ...and a fresh boot (simulated by clearing the guard) with dagu-video=1 must boot on the
  // same device without a transport re-install.
  ResetModuleInitForHostTest();
  ResetLog(&log);
  SetBootMask(1u, 0u);
  dagu_video_module_init();
  CHECK(ModuleInitRuns() == before + 2u);
  CHECK(g_publish_calls == publish_before + 1u);  // handed over exactly once, after bring-up
  CHECK(Device()->booted());
  CHECK(LogContains(log, "module_init mask=0x1"));
  CHECK(LogContains(log, "boot: ready"));
  (void)Device()->Shutdown();
  MockFree(&mock);
}

}  // namespace

// ---------------------------------------------------------------------------
// M5.0 Wave 2: hardware encode self-test (encode session + HFI wire shapes + loopback)
// ---------------------------------------------------------------------------
void TestEncodeSelfTest128() {
  printf("-- encode: RunEncodeSelfTest 128x128 H.264 (+ loopback decode)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  EncSelfTestOptions opt;
  DefaultEncSelfTestOptions(iris2::codec::kH264, 128u, 128u, &opt);
  EncSelfTestResult result;
  const INT32 rc = RunEncodeSelfTest(&dev, opt, &result);
  printf("   rc=%d pass=%u frames=%u bytes=%u idr=%u y_crc=0x%08x loop=%u reason=\"%s\"\n",
         (int)rc, (unsigned)result.pass, (unsigned)result.frames_encoded,
         (unsigned)result.total_bytes, (unsigned)result.idr_bytes,
         (unsigned)result.loopback_y_crc32, (unsigned)result.loopback_pass, result.reason);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  CHECK(result.frames_encoded == 4u);
  CHECK(result.codec == iris2::codec::kH264);
  CHECK(result.width == 128u && result.height == 128u);
  CHECK(result.idr_bytes > 0u);
  CHECK(result.total_bytes >= result.idr_bytes);
  CHECK(result.idr_crc32 != 0u);
  CHECK(result.has_sps == 1u && result.has_pps == 1u && result.has_idr == 1u);
  CHECK(result.loopback_pass == 1u);
  CHECK(result.loopback_y_nonzero == 128u * 128u);
  CHECK(result.loopback_uv_nonzero == 128u * 64u);
  CHECK(strcmp(result.reason, "ok") == 0);
  CHECK(LogContains(log, "ENCTEST PASS h264 128x128 stride=512 frames=4"));

  // --- the encoder's SESSION_INIT domain is 1, not the decoder's 2 -------------
  CHECK(mock.enc.sess_domain == iris2::domain::kEncoder);
  CHECK(mock.enc.sess_codec == iris2::codec::kH264);

  // --- table 2: every property the kernel sends, with the kernel's values ------
  CHECK(mock.enc.fs_in_seen == 1u && mock.enc.fs_in_w == 128u && mock.enc.fs_in_h == 128u);
  CHECK(mock.enc.fs_out_seen == 1u && mock.enc.fs_out_w == 128u);
  CHECK(mock.enc.frame_rate_seen == 1u);
  CHECK(mock.enc.frame_rate == (30u << 16));  // Q16.16, not a bare 30
  CHECK(mock.enc.frame_rate_buf == iris2::buffer::kOutput);
  CHECK(mock.enc.fmt_in_seen == 1u && mock.enc.fmt_in == iris2::color::kNv12);
  // kona arm64 default geometry: 512 / 512 / 512 / 256.
  CHECK(mock.enc.plane_seen == 1u);
  CHECK(mock.enc.plane_y_stride == 512u);
  CHECK(mock.enc.plane_y_scanlines == 512u);
  CHECK(mock.enc.plane_uv_stride == 512u);
  CHECK(mock.enc.plane_uv_scanlines == 256u);
  // CBR -> WORKMODE_1 (a VBR session would double the SCRATCH size).
  CHECK(mock.enc.work_mode_seen == 1u && mock.enc.work_mode == iris2::workmode::k1);
  CHECK(mock.enc.work_route_seen == 1u && mock.enc.work_route == 4u);
  CHECK(mock.enc.profile_seen == 1u);
  CHECK(mock.enc.profile == iris2::h264profile::kMain);
  CHECK(mock.enc.level == iris2::h264level::k4);
  CHECK(mock.enc.rc_seen == 1u && mock.enc.rc == iris2::ratecontrol::kCbrCfr);
  CHECK(mock.enc.bitrate_seen == 1u && mock.enc.bitrate == 500000u);
  CHECK(mock.enc.bitrate_layer == iris2::kTargetBitrateLayerAll);
  CHECK(mock.enc.nal_seen == 1u && mock.enc.nal == iris2::nalformat::kStartCodes);
  CHECK(mock.enc.idr_seen == 1u && mock.enc.idr_period == 1u);
  CHECK(mock.enc.intra_seen == 1u && mock.enc.pframes == 29u && mock.enc.bframes == 0u);
  CHECK(mock.enc.seq_hdr_seen == 1u && mock.enc.seq_hdr == 1u);
  CHECK(mock.enc.count_in_seen == 1u && mock.enc.count_in == 4u && mock.enc.min_in == 4u);
  CHECK(mock.enc.count_out_seen == 1u && mock.enc.count_out == 4u &&
        mock.enc.min_out == 4u);
  CHECK(mock.enc.min_out_seen == 1u && mock.enc.min_out_size == 49152u);

  // --- the four internal buffers, with PERSIST = 0x4 (NOT the decoder's 0x5) ---
  CHECK(mock.enc.internal_mask == 0xFu);
  CHECK(mock.enc.set_buffers_input == 0u);   // an encoder never SET_BUFFERS an input
  CHECK(mock.enc.set_buffers_output == 0u);  // IRIS2 runs dynamic output buffers

  // --- ETB is the 64-byte uncompressed-plane0 shape; FTB is 44 bytes offline ----
  CHECK(mock.enc.etb_count == 4u);
  CHECK(mock.enc.etb_len == 64u);
  CHECK(mock.enc.etb_view_id == 0u);
  CHECK(mock.enc.etb_offset == 0u);
  CHECK(mock.enc.etb_alloc == 393216u);  // 512-geometry NV12 @128x128
  CHECK(mock.enc.etb_filled == 393216u);
  CHECK(mock.enc.ftb_count >= 4u);
  CHECK(mock.enc.ftb_len == 44u);
  CHECK(mock.enc.ftb_stream_id == iris2::stream_id::kOutput);
  CHECK(mock.enc.ftb_alloc == 49152u);
  CHECK(mock.enc.violations == 0u);
  CHECK(mock.props.violations == 0u);
  CHECK(mock.enc.fbd_sent == 4u);

  // Every session is gone again: the self-test tears itself down.
  CHECK(dev.ActiveSessionCount() == 0u);
}

void TestEncodeSelfTest1080p() {
  printf("-- encode: RunEncodeSelfTest 1920x1080 H.264 (stride 512)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  EncSelfTestOptions opt;
  DefaultEncSelfTestOptions(iris2::codec::kH264, 1920u, 1080u, &opt);
  opt.frame_count = 2u;
  opt.run_loopback_decode = 0u;  // the 1080p loopback is covered by the console test's L1
  EncSelfTestResult result;
  const INT32 rc = RunEncodeSelfTest(&dev, opt, &result);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  CHECK(result.frames_encoded == 2u);
  CHECK(result.width == 1920u && result.height == 1080u);
  CHECK(result.idr_bytes > 0u);
  CHECK(result.has_sps == 1u && result.has_pps == 1u);
  CHECK(LogContains(log, "ENCTEST PASS h264 1920x1080 stride=512"));

  // The spec's table 3.6 numbers, asserted end to end on the wire:
  CHECK(mock.enc.etb_alloc == 4718592u);      // 2048 * 1536 + 2048 * 768
  CHECK(mock.enc.ftb_alloc == 1568768u);      // ComputeEncodeOutputFrameSize(H264,1080p)
  CHECK(mock.enc.min_out_size == 1568768u);
  CHECK(mock.enc.bitrate == 4000000u);        // resolution-derived default
  CHECK(mock.enc.plane_y_stride == 512u);
  CHECK(mock.enc.plane_y_scanlines == 512u);
  CHECK(mock.enc.level == iris2::h264level::k4);
  CHECK(mock.enc.internal_mask == 0xFu);
  CHECK(mock.enc.violations == 0u);
  CHECK(dev.ActiveSessionCount() == 0u);
}

void TestEncodeSelfTestHevc() {
  printf("-- encode: RunEncodeSelfTest 128x128 HEVC (VPS/SPS/PPS/IDR)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  EncSelfTestOptions opt;
  DefaultEncSelfTestOptions(iris2::codec::kHevc, 128u, 128u, &opt);
  EncSelfTestResult result;
  const INT32 rc = RunEncodeSelfTest(&dev, opt, &result);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  CHECK(result.has_vps == 1u && result.has_sps == 1u && result.has_pps == 1u);
  CHECK(result.has_idr == 1u);
  CHECK(result.loopback_pass == 1u);
  CHECK(LogContains(log, "ENCTEST PASS hevc 128x128"));

  CHECK(mock.enc.sess_codec == iris2::codec::kHevc);
  CHECK(mock.enc.profile == iris2::hevcprofile::kMain);
  CHECK(mock.enc.level == iris2::hevclevel::k4);
  // HEVC's output limit carries the 1.25x: 49152 * 1.25 = 61440.
  CHECK(mock.enc.min_out_size == 61440u);
  CHECK(mock.enc.ftb_alloc == 61440u);
  CHECK(mock.enc.etb_alloc == 393216u);
  CHECK(mock.enc.violations == 0u);
}

void TestEncodeStride128() {
  printf("-- encode: use_stride_128=1 (NV12_128 geometry 128/32/128/16)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  EncSelfTestOptions opt;
  DefaultEncSelfTestOptions(iris2::codec::kH264, 128u, 128u, &opt);
  opt.use_stride_128 = 1u;
  EncSelfTestResult result;
  const INT32 rc = RunEncodeSelfTest(&dev, opt, &result);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  CHECK(result.use_stride_128 == 1u);
  CHECK(LogContains(log, "stride=128"));

  // The declaration and the allocation must agree: 128 geometry means 128/32/128/16
  // and a 24576-byte input buffer, not 393216.
  CHECK(mock.enc.plane_y_stride == 128u);
  CHECK(mock.enc.plane_y_scanlines == 32u);
  CHECK(mock.enc.plane_uv_stride == 128u);
  CHECK(mock.enc.plane_uv_scanlines == 16u);
  CHECK(mock.enc.etb_alloc == 24576u);
  CHECK(mock.enc.violations == 0u);
}

void TestEncodeCodecConfigSplit() {
  printf("-- encode: firmware returns SPS/PPS as a separate CODECCONFIG FBD\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  mock.mode.enc_codecconfig_split = 1u;
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  EncSelfTestOptions opt;
  DefaultEncSelfTestOptions(iris2::codec::kH264, 128u, 128u, &opt);
  EncSelfTestResult result;
  const INT32 rc = RunEncodeSelfTest(&dev, opt, &result);
  CHECK(rc == kDevOk);
  CHECK(result.pass == 1u);
  // Two FBDs arrived for frame 0 (config + IDR) and the driver joined them: the captured
  // keyframe still starts with the parameter sets and is longer than the IDR alone.
  CHECK(mock.enc.fbd_sent == 5u);
  CHECK(result.has_sps == 1u && result.has_pps == 1u && result.has_idr == 1u);
  CHECK(result.idr_bytes > 0u);
  CHECK(result.loopback_pass == 1u);
  CHECK(mock.enc.violations == 0u);

  // The bytes the firmware sent are the package's real H.264 stream, so the NAL scanner
  // must classify them: this is what makes "joined" meaningful rather than "non-empty".
  EncNalStats nals;
  CHECK(ScanAnnexBNals(mock.enc_bs, 4096u, iris2::codec::kH264, &nals) == true);
  CHECK(nals.has_sps == 1u && nals.has_pps == 1u && nals.has_idr == 1u);
  CHECK(nals.idr_count >= 1u);
}

// `RequestSyncFrameOn`: the payload-less SET_PROPERTY.  Its wire size is 20, not 24 -
// the property id word lives inside the 20-byte HfiCmdSessionSetProperty header, and four
// stray bytes are exactly what the firmware does not expect (spec table 2 + the Wave 1
// correction).  This pins the packet size, which no other test covers.
void TestEncodeRequestSyncFrame() {
  printf("-- encode: REQUEST_SYNC_FRAME is a 20-byte payload-less SET_PROPERTY\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);

  const UINT32 slot = dev.FindFreeSessionSlot();
  CHECK(slot < dev.SessionCapacity());
  CHECK(dev.OpenEncodeSessionOn(slot, iris2::codec::kH264) == kDevOk);
  EncodeConfig cfg;
  DefaultEncodeConfig(iris2::codec::kH264, 128u, 128u, &cfg);
  CHECK(dev.ConfigureEncodeOn(slot, cfg) == kDevOk);
  CHECK(dev.PrepareEncodeBuffersOn(slot) == kDevOk);
  CHECK(dev.LoadResourcesOn(slot) == kDevOk);
  CHECK(dev.StartOn(slot) == kDevOk);
  CHECK(dev.RequestSyncFrameOn(slot) == kDevOk);
  CHECK(mock.enc.sync_frame_req == 1u);
  CHECK(mock.enc.sync_prop_len == 20u);
  CHECK(dev.sessions[slot].enc_sync_frames == 1u);
  CHECK(mock.enc.violations == 0u);
  CHECK(dev.StopOn(slot) == kDevOk);
  CHECK(dev.ReleaseResourcesOn(slot) == kDevOk);
  CHECK(dev.CloseSessionOn(slot) == kDevOk);
  CHECK(dev.ActiveSessionCount() == 0u);

  // Slot/convenience plumbing: a bad slot index is a bad argument, not a crash.
  CHECK(dev.LoadResourcesOn(kDevMaxSessions) == kDevErrBadArg);
  CHECK(dev.CloseSessionOn(kDevMaxSessions) == kDevErrBadArg);
  CHECK(dev.ConfigureEncodeOn(kDevMaxSessions, cfg) == kDevErrBadArg);
  // An encoder refuses a codec the firmware has no encode path for.
  CHECK(dev.OpenEncodeSessionOn(slot, iris2::codec::kVp8) == kDevErrBadArg);
}

void TestConsoleEncodeTest() {
  printf("-- console: video.enctest (default / hevc / 1080p / 128s / refusals)\n");
  Mock mock;
  LogCap log;
  ResetLog(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);

  SetBootMask(0u, 0u);
  Iris2Device* dev = Device();
  CHECK(dev != nullptr);
  dev->Init(&transport, &CaptureLog, &log);

  char reply[8192];
  struct Sink {
    char* out;
    UINT32 used;
  } sink{reply, 0u};
  auto emit = [](void* ctx, const char* line) {
    Sink* s = static_cast<Sink*>(ctx);
    const UINT32 room = static_cast<UINT32>(sizeof(reply)) - s->used;
    if (room < 2u) return;
    const int n = snprintf(s->out + s->used, room, "%s", line);
    if (n > 0) s->used += static_cast<UINT32>(n);
  };

  CHECK(dagu_video_handle_command("video.bringup", emit, &sink) == true);
  CHECK(dev->booted());

  // 1. bare `video.enctest` = 128x128 H.264, 512 stride, loopback on.
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.enctest", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] enctest PASS") != nullptr);
  CHECK(strstr(reply, "h264 128x128 stride=0") != nullptr);
  CHECK(strstr(reply, "sps=1") != nullptr);
  CHECK(strstr(reply, "loop=1") != nullptr);

  // 2. `hevc 128s noloop`: HEVC, NV12_128 geometry, no loopback decode.
  const UINT32 etb_before = mock.enc.etb_count;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.enctest hevc 128s noloop", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] enctest PASS") != nullptr);
  CHECK(strstr(reply, "hevc 128x128 stride=1") != nullptr);
  CHECK(strstr(reply, "loop=0") != nullptr);
  CHECK(mock.enc.etb_count > etb_before);
  CHECK(mock.enc.etb_alloc == 24576u);
  CHECK(mock.enc.plane_y_stride == 128u);

  // 3. `1080p`: geometry parsed, no loopback needed (covered by the L1 test above).
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.enctest 1080p noloop", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] enctest PASS") != nullptr);
  CHECK(strstr(reply, "1920x1080") != nullptr);
  CHECK(mock.enc.etb_alloc == 4718592u);

  // 4. An unknown token is refused BY NAME, and no session is opened.
  const UINT32 etb_before_bad = mock.enc.etb_count;
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.enctest 4k", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] enctest refused") != nullptr);
  CHECK(strstr(reply, "4k") != nullptr);
  CHECK(mock.enc.etb_count == etb_before_bad);  // nothing was encoded
  CHECK(strstr(reply, "PASS") == nullptr);

  // 5. `video.status` reports the last encode run.
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.status", emit, &sink) == true);
  CHECK(strstr(reply, "[vid] enctest PASS") != nullptr);

  // 6. `video.help` advertises the command and keeps every pre-M5.0 line intact.
  sink.used = 0;
  reply[0] = '\0';
  CHECK(dagu_video_handle_command("video.help", emit, &sink) == true);
  CHECK(strstr(reply, "video.enctest") != nullptr);
  CHECK(strstr(reply, "video.opp [0..3]") != nullptr);
  CHECK(strstr(reply, "video.selftest[ 1080p]") != nullptr);
  CHECK(strstr(reply, "video.status") != nullptr);
  CHECK(strstr(reply, "\r\n") != nullptr);

  CHECK(dev->ActiveSessionCount() == 0u);
}

int main() {
  printf("test_iris2_session: IRIS2 bring-up + H.264 self-test + video.* console\n");
  TestBuiltinStream();
  TestBootHappyPath();
  TestBootUcRegionError();
  TestBootSysInitTimeout();
  TestDecodeSelfTest();
  TestSelfTest1080p();
  TestProfileLevelSelection();
  TestSequenceChangeResize();
  TestSequenceChangeSameSize();
  TestSufficientSequenceChange();
  TestSmallResolutionRejected();
  TestCacheMaintainRange();
  TestInputInFlightOwnership();
  TestEtbLogGate();
  TestEbdLogGate();
  TestPerSessionFbdLog();
  TestSysErrorSfr();
  TestExternalOpbMode();
  TestSessionError();
  TestConsoleCommands();
  TestConsoleOpp();
  TestConsoleSelfTest1080p();
  TestModuleInitIdle();
  TestEncodeSelfTest128();
  TestEncodeSelfTest1080p();
  TestEncodeSelfTestHevc();
  TestEncodeStride128();
  TestEncodeCodecConfigSplit();
  TestEncodeRequestSyncFrame();
  TestConsoleEncodeTest();

  printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("FAILED\n");
    return 1;
  }
  printf("PASS\n");
  return 0;
}
