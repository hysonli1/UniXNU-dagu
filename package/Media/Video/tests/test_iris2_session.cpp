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
#include "../core/DaguVideoEntry.h"

// The three kernel TUs, compiled into this one object (see the note above).
#include "../core/Iris2Device.cpp"
#include "../codec/H264/Iris2SelfTest.cpp"
#include "../core/DaguVideoEntry.cpp"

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
  // Command trace: lets the test assert ORDER (flush -> reconfig -> OPB -> CONTINUE ->
  // DPB), not merely that each command appeared somewhere.
  UINT32 trace_cmd[192];
  UINT32 trace_aux[192];
  UINT32 trace_len;
  UINT64 clock_us;
  UINT32 irq_armed;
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
  PktPutU32(pkt, 32u, iris2::flags::kEndOfFrame);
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
// Cr 0x80.  Written into the OPB with VENUS geometry: stride 512, 512 scanlines, so the
// chroma plane starts at byte 262144 for 128x128 (NOT at stride*height = 65536).
VOID FillNv12FromStream(Mock* m, UINT32 iova, UINT32 width, UINT32 height) {
  UINT8* base = VaFor(m, iova);
  if (base == nullptr) return;
  const UINT32 stride = (width <= 512u) ? 512u : ((width + 511u) & ~511u);
  const UINT32 scanlines = (height + 511u) & ~511u;
  const UINT32 y_bytes = stride * scanlines;
  if (m->opb_size != 0u && y_bytes + stride * (height / 2u) > m->opb_size) return;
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
      case iris2::cmd::kSysSessionInit:
        ResetInternalRegistration(m);
        ResetSessionProps(m);
        SendSessionInitDone(m, sid, 0u);
        break;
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
        HandleSetProperty(m, sid, pkt, length);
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
        if (stream_id == iris2::stream_id::kOutput) {
          m->last_dpb_iova = iova;
          break;
        }
        m->last_opb_iova = iova;
        if (m->pending_frame != 0u) {
          m->pending_frame = 0u;
          DeliverFrame(m, sid, iova, m->mode.resize_width, m->mode.resize_height);
        }
        break;
      }
      case iris2::cmd::kSessionEmptyBuffer: {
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
        SendFlushDone(m, sid, flush_type);
        break;
      }
      case iris2::cmd::kSysSessionEnd:
        ResetInternalRegistration(m);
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
// host mock's memory is coherent, so only the call is counted.
void MockCacheMaint(void* ctx, void* va, uint32_t bytes) {
  Mock* m = static_cast<Mock*>(ctx);
  (void)va;
  (void)bytes;
  if (m != nullptr) m->cache_maints++;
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
  // HFI_PROPERTY_SYS_DEBUG_CONFIG: HIGH|ERROR|FATAL into the debug queue.  Without it
  // the firmware never writes DBGQ and a fatal arrives with no explanation.
  CHECK(mock.props.sys_debug_seen == 1u);
  CHECK(mock.props.sys_debug_mask ==
        (iris2::dbgmsg::kHigh | iris2::dbgmsg::kError | iris2::dbgmsg::kFatal));
  CHECK(mock.props.sys_debug_mask == 0x1Cu);
  CHECK(mock.props.sys_debug_mode == iris2::dbgmode::kQueue);
  CHECK(LogContains(log, "boot: debug queue enabled mask=0x1c mode=1"));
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
  // Plane constraints are the 1x1 VENUS multiples: 512 / 512 / 512 / 256.
  CHECK(m->props.plane_y_stride == 512u);
  CHECK(m->props.plane_y_scanlines == 512u);
  CHECK(m->props.plane_uv_stride == 512u);
  CHECK(m->props.plane_uv_scanlines == 256u);
  // Work mode 1, work route 4 (progressive H.264/HEVC on IRIS2).
  CHECK(m->props.work_mode == 1u);
  CHECK(m->props.work_route == 4u);
  // Counts and minimum sizes: 8 DPB of NV12_UBWC, 8 OPB of linear NV12.
  CHECK(m->props.count_dpb == 8u);
  CHECK(m->props.count_opb == 8u);
  CHECK(m->props.min_dpb == 40960u);
  CHECK(m->props.min_opb == 393216u);
  // All three internal buffers presented before LOAD_RESOURCES.
  CHECK(m->props.internal_mask == 7u);
  // PROFILE_LEVEL_CURRENT: Constrained Baseline @ L2.0 (msm_vdec.c:1089-1113).
  CHECK(m->props.profile_seen == 1u);
  CHECK(m->props.profile == iris2::h264profile::kConstrainedBase);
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
  CHECK(dev.session_state == state::kIdle);  // the self-test closes its own session
  CHECK(LogContains(log, "SELFTEST PASS frames=1"));
  CHECK(LogContains(log, "sess: started sid=1"));
  CHECK(LogContains(log, "msg: EBD tag=0xda600001"));
  CHECK(LogContains(log, "msg: FBD(OPB) 128x128"));
  CHECK(LogContains(log, "msg: FBD(DPB)"));
  // Clean teardown on PASS: Stop -> ReleaseResources -> CloseSession, so the firmware's
  // decoder is not destroyed from RUNNING (the v136 `h264Dec_Destroy err=4102`).
  CHECK(LogContains(log, "sess: stopped"));
  CHECK(LogContains(log, "msg: RELEASE_RESOURCES_DONE"));
  CHECK(dev.session_state == state::kIdle);
  CHECK(dev.out_count == 0u && dev.dpb_count == 0u);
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
  printf("-- decode: RunH264SelfTest1080p (1920x1080 H.264 Baseline Level 4.0)\n");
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
  // Level follows the size: 1920x1080 is Level 4.0, not 2.0.
  CHECK(mock.props.profile_seen == 1u);
  CHECK(mock.props.profile == iris2::h264profile::kConstrainedBase);
  CHECK(mock.props.level == iris2::h264level::k4);
  // 1080p VENUS geometry, exactly as the firmware sees it.
  CHECK(LogContains(log, "sess: configure 1920x1080"));
  CHECK(dev.out_stride == 2048u);
  CHECK(dev.out_scanlines == 1536u);
  CHECK(dev.out_y_bytes == 3145728u);
  CHECK(dev.out_size == 4718592u);
  CHECK(dev.dpb_size == 3219456u);
  // Internal buffers: SCRATCH 12533760 (raw) and SCRATCH_1 9041664 (raw, aligned 9043968).
  CHECK(LogContains(log, "scratch=12533760/9043968/147456"));
  // Session DMA really went through the scatter-gather path (dma == 0, iova only).
  CHECK(mock.sg_allocs > 0u);
  CHECK(mock.cache_maints > 0u);
  CHECK(LogContains(log, "sg=1"));
  // Clean teardown, and every pageable allocation handed back.
  CHECK(LogContains(log, "sess: stopped"));
  CHECK(LogContains(log, "msg: RELEASE_RESOURCES_DONE"));
  CHECK(dev.session_state == state::kIdle);
  CHECK(dev.out_count == 0u && dev.dpb_count == 0u);
  CHECK(mock.sg_frees >= mock.sg_allocs);
  printf("   y_crc=0x%08x uv_crc=0x%08x frames=%u ms=%u\n", (unsigned)result.y_crc32,
         (unsigned)result.uv_crc32, (unsigned)result.frames, (unsigned)result.elapsed_ms);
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
  // 640x384 needs a 1024-byte stride and 512 scanlines: VENUS_BUFFER_SIZE(NV12) grows
  // from 393216 to 786432 and SCRATCH_1 grows, so this exercises the full recovery.
  mock.mode.resize_width = 640u;
  mock.mode.resize_height = 384u;

  Iris2Device dev;
  HwTransport transport;
  CHECK(BootDevice(&dev, &mock, &transport, &log) == kDevOk);
  CHECK(dev.OpenSession(iris2::codec::kH264, 128u, 128u) == kDevOk);
  CHECK(dev.ConfigureDecode() == kDevOk);
  CHECK(dev.out_size == 393216u);
  CHECK(dev.out_stride == 512u);
  CHECK(dev.out_y_bytes == 262144u);
  CHECK(dev.dpb_size == 40960u);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);
  CHECK(dev.dpb_in_flight_mask == 0xFFu);
  CHECK(dev.opb_in_flight_mask == 0xFFu);
  CHECK(mock.ftb_count == 16u);

  const uint8_t feed[16] = {0};
  CHECK(dev.SubmitInput(feed, sizeof(feed), iris2::flags::kEos, 7u) == kDevOk);
  CHECK(dev.PumpUntil(&dev.stats.fbd_frames, 1u, 2000000u) == kDevOk);
  CHECK(dev.counters().seq_changed_insufficient == 1u);
  CHECK(dev.out_size >= 786432u);
  CHECK(dev.out_stride == 1024u);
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
  CHECK(dev.dpb_count == 8u);
  CHECK(dev.out_count == 8u);
  CHECK(dev.out_size == 393216u);
  CHECK(dev.PrepareBuffers(24731u) == kDevOk);
  CHECK(dev.LoadResources() == kDevOk);
  CHECK(dev.Start() == kDevOk);
  CHECK(dev.SubmitAllOutputs() == kDevOk);

  const uint8_t feed[16] = {0};
  CHECK(dev.SubmitInput(feed, sizeof(feed), iris2::flags::kEos, 7u) == kDevOk);
  CHECK(dev.PumpUntil(&dev.stats.fbd_frames, 1u, 2000000u) == kDevOk);
  // The driver sized from the event's own values, not from its defaults.
  CHECK(dev.seq_fw_min_cnt == 18u);
  CHECK(dev.seq_dpb_count == 18u);
  CHECK(LogContains(log, "fw_min=18"));
  CHECK(dev.counters().seq_changed_insufficient == 1u);
  // fw_min = 18 must fit: the cap is 24, so nothing is clamped away (v134 clamped to 16
  // and the next event was an Err_Fatal).
  CHECK(dev.out_size == 393216u);
  CHECK(dev.dpb_size == 40960u);
  CHECK(dev.dpb_count == 18u);
  CHECK(dev.out_count == 18u);
  CHECK(dev.counters().fbd_frames == 1u);
  // Every slot in the grown range is really allocated and presentable.
  for (uint32_t i = 0; i < 18u; ++i) {
    CHECK(dev.dpb_bufs[i].valid == 1u);
    CHECK(dev.dpb_bufs[i].size == 40960u);
    CHECK(dev.out_bufs[i].valid == 1u);
    CHECK(dev.out_bufs[i].size == 393216u);
  }
  CHECK(dev.dpb_bufs[18].valid == 0u);
  CHECK(dev.out_bufs[18].valid == 0u);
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
  CHECK(dev.seq_fw_min_cnt == 18u);
  CHECK(dev.seq_dpb_count == 18u);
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
  const uint32_t out_before = dev.out_size;
  const uint32_t iova_before = dev.out_bufs[0].iova;
  // Presenting an in-flight buffer again must be a no-op: the firmware already owns
  // that IOVA and a second FTB for it is the v132 fatal.
  const uint32_t ftb_before = mock.ftb_count;
  CHECK(dev.SubmitOutput(0) == kDevOk);
  CHECK(dev.SubmitDpb(0) == kDevOk);
  CHECK(mock.ftb_count == ftb_before);
  CHECK(mock.props.dup_ftb == 0u);
  // A geometry-only event: same 128x128, nothing to re-allocate.
  SendSequenceChanged(&mock, dev.sid, 128u, 128u, 0u);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.counters().seq_changed == 1u);
  CHECK(dev.counters().seq_changed_insufficient == 0u);
  CHECK(mock.continue_count == 1u);
  CHECK(dev.out_size == out_before);
  CHECK(dev.out_bufs[0].iova == iova_before);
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
  CHECK(dev.session_state == state::kError);
  CHECK(mock.props.violations == 1u);
  CHECK(LogContains(log, "event: SESSION_ERROR"));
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
  CHECK(dev.session_state == state::kIdle);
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

void TestLateStartIdle() {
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
  const uint32_t before = LateStartRuns();
  SetBootMask(0u, 0u);
  dagu_video_late_start();
  CHECK(LateStartRuns() == before + 1u);
  CHECK(!Device()->booted());
  CHECK(RegGet(&mock, iris2::regs::kCtrlInit) == 0u);
  CHECK(LogContains(log, "idle (dagu-video=0"));

  // dagu-video=1 must boot on the same device without a transport re-install.
  ResetLog(&log);
  SetBootMask(1u, 0u);
  dagu_video_late_start();
  CHECK(Device()->booted());
  CHECK(LogContains(log, "late_start mask=0x1"));
  CHECK(LogContains(log, "boot: ready"));
  (void)Device()->Shutdown();
  MockFree(&mock);
}

}  // namespace

int main() {
  printf("test_iris2_session: IRIS2 bring-up + H.264 self-test + video.* console\n");
  TestBuiltinStream();
  TestBootHappyPath();
  TestBootUcRegionError();
  TestBootSysInitTimeout();
  TestDecodeSelfTest();
  TestSelfTest1080p();
  TestSequenceChangeResize();
  TestSequenceChangeSameSize();
  TestSufficientSequenceChange();
  TestSmallResolutionRejected();
  TestSysErrorSfr();
  TestSessionError();
  TestConsoleCommands();
  TestConsoleSelfTest1080p();
  TestLateStartIdle();

  printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("FAILED\n");
    return 1;
  }
  printf("PASS\n");
  return 0;
}
