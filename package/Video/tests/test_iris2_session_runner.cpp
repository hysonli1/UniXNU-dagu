// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_iris2_session_runner.cpp - host-side tests for Iris2SessionRunner.
 *
 * WHAT THIS IS
 * ------------
 * A self-contained host test (picked up by tests/run-host-tests.sh like every other
 * test_*.cpp).  Iris2Device.cpp and Iris2SessionRunner.cpp are #included, not linked, so
 * the bytes under test are exactly the kernel TU (the script only compiles codec/ and
 * hfi/ into .o files; core/ is test-local).  A mock IRIS2 firmware sits behind the
 * HwTransport vtable and speaks the real wire format through the same
 * iris2::Iris2QueueTable the device writes.
 *
 * The mock is a *firmware*, not a stub: it enforces the three protocol rules that
 * actually killed the driver on silicon, so a runner regression fails here instead of on
 * the dagu:
 *   * an FTB whose IOVA the firmware already owns is a fatal SYS_ERROR (v132);
 *   * FRAME_SIZE(INPUT) has to be >= 96x96 (v129 died at 64x64);
 *   * LOAD_RESOURCES only answers after PERSIST_1 + SCRATCH + SCRATCH_1 were presented.
 *
 * Scenarios
 *   lazy boot -> Open(H.264) -> DecodeFrame #1 (SEQ_CHANGED_INSUFFICIENT mid-frame,
 *     OPB pool 8 -> 10) -> ownership handshake -> ReleaseFrame -> DecodeFrame #2 ->
 *     Flush -> DecodeFrame #3 (FTBs re-presented after the flush) -> Close
 *     (STOP -> RELEASE_RESOURCES -> SESSION_END order, idempotent)
 *   a frame held across a pool reallocation is dropped, and its stale ReleaseFrame is a
 *     no-op instead of a duplicate FTB
 *   0/0 -> 1920x1080 defaults, 64x64 -> 128x128 clamp, HEVC open + decode
 *   error paths: DecodeFrame when closed, unsupported codec, no transport, oversized
 *     access unit, SESSION_ERROR aborts instead of hanging, Close idempotent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DAGU_VIDEO_HOST_TEST 1

#include "../core/Iris2Device.h"
#include "../core/Iris2SessionRunner.h"

// The two core TUs, compiled into this one object (see the note above).
#include "../core/Iris2Device.cpp"
#include "../core/Iris2SessionRunner.cpp"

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
// Log capture (the device sink), so assertions can be about printed text.
// ---------------------------------------------------------------------------
constexpr UINT32 kMockMaxLogLines = 256u;
struct LogCap {
  char lines[kMockMaxLogLines][200];
  UINT32 count;
};

void MockCaptureLog(void* ctx, const char* line) {
  LogCap* cap = static_cast<LogCap*>(ctx);
  if (cap == nullptr || line == nullptr || cap->count >= kMockMaxLogLines) return;
  snprintf(cap->lines[cap->count], sizeof(cap->lines[0]), "%s", line);
  cap->count++;
}

BOOL LogContains(const LogCap& cap, const char* needle) {
  for (UINT32 i = 0; i < cap.count; ++i) {
    if (strstr(cap.lines[i], needle) != nullptr) return true;
  }
  return false;
}

void LogReset(LogCap* cap) {
  if (cap == nullptr) return;
  cap->count = 0;
  memset(cap->lines, 0, sizeof(cap->lines));
}

// ---------------------------------------------------------------------------
// Mock IRIS2 firmware
// ---------------------------------------------------------------------------
constexpr UINT32 kMockWindowBytes = 0x100000u;  // vidc@aa00000, 1 MiB
constexpr UINT32 kMockMaxAllocs = 256u;
constexpr UINT32 kMockMaxInflight = 256u;
constexpr UINT32 kMockMaxOpbFifo = 96u;
constexpr UINT32 kMockMaxSessions = 16u;
constexpr UINT32 kMockTraceMax = 256u;
constexpr UINT32 kMockNever = 0xFFFFFFFFu;

struct MockMode {
  UINT32 ignore_sys_init;       // never answer SYS_INIT -> bounded timeout
  UINT32 session_error_on_etb;  // HFI_EVENT_SESSION_ERROR instead of a decoded frame
  UINT32 resize_at_frame;       // emit SEQ_CHANGED_INSUFFICIENT when frames_done == this
  UINT32 resize_width;
  UINT32 resize_height;
  UINT32 resize_fw_min;         // DPB_COUNTS.fw_min_cnt; > 8 grows the OPB pool
  UINT32 stale_fbd_tag;         // one-shot: answer the next ETB with a LATE FBD first,
                                // stamped with this tag (an older picture's timestamp)
  UINT32 fbd_delay_us;          // > 0: park the FBD and release it from MockDelay() once
                                // the mock clock passes this many us (a 4K frame takes
                                // 13-14 ms, i.e. two 10 ms poll slices, on hardware)
  UINT32 drop_frames;           // 1: never answer an ETB with an FBD (a real timeout)
  // v154: fail the Nth mem_commit_sg call (1 = the first), simulating an SMMU page-table
  // failure half way through a staged open.  0 never fails.
  UINT32 fail_commit_at;
};

struct MockAlloc {
  VOID* va;
  UINT64 dma;
  UINT32 size;
};

struct Mock {
  UINT32* regs;
  UINT8* uc;
  UINT64 uc_dma;
  UINT32 uc_size;
  iris2::Iris2QueueTable queue;
  UINT32 queue_ready;
  MockAlloc allocs[kMockMaxAllocs];
  UINT32 alloc_count;
  UINT32 next_dma;
  MockMode mode;
  LogCap* log;

  // Firmware-side ownership.  An FTB IOVA stays here until its FBD (or a FLUSH)
  // returns it; presenting the same IOVA twice is the fatal error v132 hit.
  struct InFlight {
    UINT32 sid;
    UINT32 iova;
    UINT32 slot;
    UINT32 stream_id;
  };
  InFlight inflight[kMockMaxInflight];
  UINT32 inflight_count;
  // OPB return order: the oldest presented OPB FTB is the one the decoder fills next.
  struct OpbEntry {
    UINT32 sid;
    UINT32 iova;
    UINT32 slot;
  };
  OpbEntry opb_fifo[kMockMaxOpbFifo];
  UINT32 opb_fifo_len;
  struct SidState {
    UINT32 sid;
    UINT32 internal_mask;
    UINT32 scratch_registered;
    UINT32 scratch1_registered;
    UINT32 opb_w;
    UINT32 opb_h;
  };
  SidState sid_state[kMockMaxSessions];

  // Negotiated properties.
  UINT32 opb_w, opb_h;      // FRAME_SIZE(HFI_BUFFER_OUTPUT2)
  UINT32 opb_min;           // BUFFER_SIZE_MINIMUM(OUTPUT2) = VENUS_BUFFER_SIZE(NV12)
  UINT32 dpb_min;
  UINT32 count_opb, count_dpb;
  // PLANE_ACTUAL_CONSTRAINTS(OUTPUT2): the 1x1 multiples the driver negotiates.  The
  // firmware derives every plane offset from THESE, so the mock must too - the old
  // hard-coded 512 would write the chroma plane outside a 128x128 buffer.
  UINT32 plane_y_stride, plane_y_scan, plane_uv_stride, plane_uv_scan;
  UINT32 internal_mask;     // bit0 PERSIST_1(5), bit1 SCRATCH(6), bit2 SCRATCH_1(7)
  UINT32 scratch_registered;
  UINT32 scratch1_registered;
  UINT32 frame_size_input_w, frame_size_input_h;
  UINT32 small_input_rejected;
  UINT32 violations;
  UINT32 dup_ftb;

  // Counters / trace.
  UINT32 ftb_opb;      // every OPB FTB the firmware accepted
  UINT32 ftb_dpb;
  UINT32 etb_count;
  UINT32 frames_done;
  UINT32 flush_count;
  UINT32 continue_count;
  UINT32 stop_count;
  UINT32 release_count;
  UINT32 end_count;
  UINT32 release_buffers_count;
  UINT32 reconfig_pending;
  UINT32 pending_frame;
  UINT32 sg_allocs;
  UINT32 sg_frees;
  // v154: two-phase allocation counters.  prep = off-lock page work (descriptor, zero-fill,
  // PA list), commit = the SMMU-map half, abort = an unconsumed prep given back.  The test
  // asserts that every prep ends in exactly one commit or one abort.
  UINT32 prep_allocs;
  UINT32 prep_commits;
  UINT32 prep_aborts;
  UINT64 prep_bytes;
  UINT32 cache_maints;
  UINT32 last_cm_bytes;   // byte count of the most recent cache_maint call
  UINT64 last_cm_va;
  UINT32 pending_tag;     // timestamp the ETB carried; the FBD echoes it back
  UINT32 trace_cmd[kMockTraceMax];
  UINT32 trace_aux[kMockTraceMax];
  UINT32 trace_len;
  UINT64 clock_us;
  // Deferred FBD (mode.fbd_delay_us): the ETB parks the picture here and MockDelay()
  // releases it once clock_us passes deliver_at_us.
  UINT32 pending_deliver;
  UINT32 deliver_at_us;
  UINT32 deliver_sid;
  UINT32 deliver_iova;
  UINT32 deliver_slot;
};

inline UINT32 MockRegGet(Mock* m, UINT32 offset) { return m->regs[offset >> 2]; }
inline VOID MockRegSet(Mock* m, UINT32 offset, UINT32 value) {
  m->regs[offset >> 2] = value;
}

// IOVA -> VA through the allocation table (bypass mode: iova == low 32 bits of the
// fake physical address the allocator handed out).
UINT8* MockVaFor(Mock* m, UINT32 iova) {
  for (UINT32 i = 0; i < m->alloc_count; ++i) {
    const MockAlloc& a = m->allocs[i];
    if (iova >= static_cast<UINT32>(a.dma) &&
        iova < static_cast<UINT32>(a.dma) + a.size) {
      return static_cast<UINT8*>(a.va) + (iova - static_cast<UINT32>(a.dma));
    }
  }
  return nullptr;
}

inline UINT32 MockPktU32(const UINT8* p, UINT32 offset) {
  UINT32 v = 0u;
  memcpy(&v, p + offset, 4u);
  return v;
}
inline VOID MockPktPutU32(UINT8* p, UINT32 offset, UINT32 value) {
  memcpy(p + offset, &value, 4u);
}

VOID MockTrace(Mock* m, UINT32 cmd, UINT32 aux) {
  if (m->trace_len >= kMockTraceMax) return;
  m->trace_cmd[m->trace_len] = cmd;
  m->trace_aux[m->trace_len] = aux;
  m->trace_len++;
}

// First trace index at/after `from` for `cmd` (aux == kMockNever matches anything).
INT32 MockTraceFind(const Mock& m, UINT32 cmd, UINT32 aux, UINT32 from) {
  for (UINT32 i = from; i < m.trace_len; ++i) {
    if (m.trace_cmd[i] != cmd) continue;
    if (aux != kMockNever && m.trace_aux[i] != aux) continue;
    return static_cast<INT32>(i);
  }
  return -1;
}

UINT32 MockTraceCount(const Mock& m, UINT32 cmd, UINT32 from) {
  UINT32 n = 0u;
  for (UINT32 i = from; i < m.trace_len; ++i) {
    if (m.trace_cmd[i] == cmd) n++;
  }
  return n;
}

BOOL MockInflightHas(const Mock& m, UINT32 iova) {
  for (UINT32 i = 0; i < m.inflight_count; ++i) {
    if (m.inflight[i].iova == iova) return true;
  }
  return false;
}

Mock::SidState* MockSid(Mock* m, UINT32 sid) {
  for (UINT32 i = 0; i < kMockMaxSessions; ++i) {
    if (m->sid_state[i].sid == sid) return &m->sid_state[i];
  }
  for (UINT32 i = 0; i < kMockMaxSessions; ++i) {
    if (m->sid_state[i].sid == 0u) {
      memset(&m->sid_state[i], 0, sizeof(m->sid_state[i]));
      m->sid_state[i].sid = sid;
      return &m->sid_state[i];
    }
  }
  return &m->sid_state[0];
}

VOID MockSidClear(Mock* m, UINT32 sid) {
  for (UINT32 i = 0; i < kMockMaxSessions; ++i) {
    if (m->sid_state[i].sid == sid) {
      memset(&m->sid_state[i], 0, sizeof(m->sid_state[i]));
    }
  }
}

BOOL MockPopOpbForSid(Mock* m, UINT32 sid, Mock::OpbEntry* out) {
  for (UINT32 i = 0; i < m->opb_fifo_len; ++i) {
    if (m->opb_fifo[i].sid != sid) continue;
    *out = m->opb_fifo[i];
    for (UINT32 j = i + 1u; j < m->opb_fifo_len; ++j) m->opb_fifo[j - 1u] = m->opb_fifo[j];
    m->opb_fifo_len--;
    return true;
  }
  return false;
}

VOID MockInflightAdd(Mock* m, UINT32 sid, UINT32 iova, UINT32 slot, UINT32 stream_id) {
  if (m->inflight_count >= kMockMaxInflight) return;
  m->inflight[m->inflight_count].sid = sid;
  m->inflight[m->inflight_count].iova = iova;
  m->inflight[m->inflight_count].slot = slot;
  m->inflight[m->inflight_count].stream_id = stream_id;
  m->inflight_count++;
}

VOID MockInflightRemove(Mock* m, UINT32 iova) {
  for (UINT32 i = 0; i < m->inflight_count; ++i) {
    if (m->inflight[i].iova != iova) continue;
    m->inflight[i] = m->inflight[m->inflight_count - 1u];
    m->inflight_count--;
    return;
  }
}

VOID MockPush(Mock* m, const UINT8* packet, UINT32 length) {
  if (m->queue_ready == 0u) return;
  if (m->queue.WriteQueue(iris2::kMsgQIndex, packet, length) < 0) {
    printf("mock: MSGQ write failed len=%u\n", (unsigned)length);
  }
}

// --- firmware responses ----------------------------------------------------
VOID MockSendSysInitDone(Mock* m, UINT32 error) {
  UINT8 pkt[40];
  memset(pkt, 0, sizeof(pkt));
  UINT32 tail = 0u;
  UINT32 num = 0u;
  if (error == 0u) {
    // HFI_PROPERTY_PARAM_CODEC_SUPPORTED + ..._MAX_SESSIONS_SUPPORTED: what
    // ParseSysInitCapabilities extracts. bits 0x2 | 0x2000 => H.264 + HEVC decode.
    tail = 20u;
    num = 2u;
    MockPktPutU32(pkt, 16u, iris2::prop::kParamCodecSupported);
    MockPktPutU32(pkt, 20u, 0x00030001u);
    MockPktPutU32(pkt, 24u, 0x00010001u);
    MockPktPutU32(pkt, 28u, iris2::prop::kParamMaxSessionsSupported);
    MockPktPutU32(pkt, 32u, 16u);
  }
  const UINT32 size = 16u + tail;
  MockPktPutU32(pkt, 0u, size);
  MockPktPutU32(pkt, 4u, iris2::msg::kSysInitDone);
  MockPktPutU32(pkt, 8u, error);
  MockPktPutU32(pkt, 12u, num);
  MockPush(m, pkt, size);
}

VOID MockSendImageVersion(Mock* m) {
  char padded[32];
  memset(padded, 0, sizeof(padded));
  const char* version = "VIDEO-1.0.0-dagu";
  UINT32 n = 0;
  while (version[n] != '\0' && n < sizeof(padded) - 1u) {
    padded[n] = version[n];
    n++;
  }
  UINT8 pkt[16 + 8 + 32];
  memset(pkt, 0, sizeof(pkt));
  const UINT32 size = static_cast<UINT32>(sizeof(pkt));
  MockPktPutU32(pkt, 0u, size);
  MockPktPutU32(pkt, 4u, iris2::msg::kSysPropertyInfo);
  MockPktPutU32(pkt, 8u, 1u);
  MockPktPutU32(pkt, 12u, iris2::prop::kSysImageVersion);
  MockPktPutU32(pkt, 16u, static_cast<UINT32>(sizeof(padded)));
  memcpy(pkt + 20, padded, sizeof(padded));
  MockPush(m, pkt, size);
}

VOID MockSendSessionInitDone(Mock* m, UINT32 sid, UINT32 error) {
  UINT8 pkt[24];
  memset(pkt, 0, sizeof(pkt));
  MockPktPutU32(pkt, 0u, 24u);
  MockPktPutU32(pkt, 4u, iris2::msg::kSysSessionInitDone);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, error);
  MockPktPutU32(pkt, 16u, 0u);  // num_properties
  MockPush(m, pkt, 24u);
}

VOID MockSendCmdDone(Mock* m, UINT32 sid, UINT32 type) {
  UINT8 pkt[16];
  MockPktPutU32(pkt, 0u, 16u);
  MockPktPutU32(pkt, 4u, type);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, 0u);
  MockPush(m, pkt, 16u);
}

VOID MockSendFlushDone(Mock* m, UINT32 sid, UINT32 flush_type) {
  UINT8 pkt[20];
  MockPktPutU32(pkt, 0u, 20u);
  MockPktPutU32(pkt, 4u, iris2::msg::kSessionFlushDone);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, 0u);
  MockPktPutU32(pkt, 16u, flush_type);
  MockPush(m, pkt, 20u);
}

VOID MockSendReleaseBuffersDone(Mock* m, UINT32 sid) {
  UINT8 pkt[20];
  MockPktPutU32(pkt, 0u, 20u);
  MockPktPutU32(pkt, 4u, iris2::msg::kSessionReleaseBuffersDone);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, 0u);
  MockPktPutU32(pkt, 16u, 0u);
  MockPush(m, pkt, 20u);
}

VOID MockSendSessionEndDone(Mock* m, UINT32 sid) {
  UINT8 pkt[16];
  MockPktPutU32(pkt, 0u, 16u);
  MockPktPutU32(pkt, 4u, iris2::msg::kSysSessionEndDone);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, 0u);
  MockPush(m, pkt, 16u);
}

VOID MockSendEbd(Mock* m, UINT32 sid, UINT32 tag, UINT32 buffer) {
  UINT8 pkt[84];
  memset(pkt, 0, sizeof(pkt));
  MockPktPutU32(pkt, 0u, 84u);
  MockPktPutU32(pkt, 4u, iris2::msg::kSessionEmptyBufferDone);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 24u, tag);
  MockPktPutU32(pkt, 28u, buffer);
  MockPush(m, pkt, 84u);
}

// 104-byte decoder FBD.  `slot` goes out as output_tag so the driver routes it even
// after the pool was reallocated (that is what the firmware echoes).
VOID MockSendFbd(Mock* m, UINT32 sid, UINT32 stream_id, UINT32 width, UINT32 height,
                 UINT32 tag, UINT32 slot, UINT32 buffer, UINT32 filled) {
  UINT8 pkt[104];
  memset(pkt, 0, sizeof(pkt));
  MockPktPutU32(pkt, 0u, 104u);
  MockPktPutU32(pkt, 4u, iris2::msg::kSessionFillBufferDone);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, stream_id);
  MockPktPutU32(pkt, 20u, 0u);   // error_type
  MockPktPutU32(pkt, 28u, tag);
  MockPktPutU32(pkt, 32u, iris2::flags::kEndOfFrame);
  MockPktPutU32(pkt, 48u, filled);
  MockPktPutU32(pkt, 52u, filled);
  MockPktPutU32(pkt, 60u, width);
  MockPktPutU32(pkt, 64u, height);
  MockPktPutU32(pkt, 76u, tag);
  MockPktPutU32(pkt, 84u, slot);    // output_tag
  MockPktPutU32(pkt, 88u, iris2::picture::kIdr);
  MockPktPutU32(pkt, 92u, buffer);  // packet_buffer
  MockPush(m, pkt, 104u);
}

VOID MockSendSequenceChanged(Mock* m, UINT32 sid, UINT32 width, UINT32 height,
                             UINT32 fw_min) {
  UINT8 pkt[28 + 96];
  memset(pkt, 0, sizeof(pkt));
  UINT32 tail = 0u;
  UINT32 num = 0u;
  // [HFI_PROPERTY_PARAM_FRAME_SIZE][buffer_type = OUTPUT][w][h]
  MockPktPutU32(pkt + 24 + tail, 0u, iris2::prop::kParamFrameSize);
  MockPktPutU32(pkt + 24 + tail, 4u, iris2::buffer::kOutput);
  MockPktPutU32(pkt + 24 + tail, 8u, width);
  MockPktPutU32(pkt + 24 + tail, 12u, height);
  tail += 16u;
  num++;
  // [HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS][max_dpb][ref][dec_buf][reorder][fw_min]
  MockPktPutU32(pkt + 24 + tail, 0u, iris2::prop::kParamVdecDpbCounts);
  MockPktPutU32(pkt + 24 + tail, 4u, fw_min);
  MockPktPutU32(pkt + 24 + tail, 8u, fw_min > 1u ? fw_min - 1u : 1u);
  MockPktPutU32(pkt + 24 + tail, 12u, fw_min);
  MockPktPutU32(pkt + 24 + tail, 16u, 0u);
  MockPktPutU32(pkt + 24 + tail, 20u, fw_min);
  tail += 24u;
  num++;
  const UINT32 size = 24u + tail;
  MockPktPutU32(pkt, 0u, size);
  MockPktPutU32(pkt, 4u, iris2::msg::kEventNotify);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, iris2::event::kSessionSequenceChanged);
  MockPktPutU32(pkt, 16u, iris2::eventdata::kSequenceChangedInsufficient);
  MockPktPutU32(pkt, 20u, num);
  MockPush(m, pkt, size);
}

VOID MockSendSessionError(Mock* m, UINT32 sid, UINT32 error) {
  UINT8 pkt[28];
  MockPktPutU32(pkt, 0u, 28u);
  MockPktPutU32(pkt, 4u, iris2::msg::kEventNotify);
  MockPktPutU32(pkt, 8u, sid);
  MockPktPutU32(pkt, 12u, iris2::event::kSessionError);
  MockPktPutU32(pkt, 16u, error);
  MockPktPutU32(pkt, 20u, 0u);
  MockPktPutU32(pkt, 24u, 0u);
  MockPush(m, pkt, 28u);
}

VOID MockSendSysError(Mock* m, UINT32 code) {
  UINT8 pkt[28];
  MockPktPutU32(pkt, 0u, 28u);
  MockPktPutU32(pkt, 4u, iris2::msg::kEventNotify);
  MockPktPutU32(pkt, 8u, 0u);
  MockPktPutU32(pkt, 12u, iris2::event::kSysError);
  MockPktPutU32(pkt, 16u, code);
  MockPktPutU32(pkt, 20u, 0u);
  MockPktPutU32(pkt, 24u, 0u);
  MockPush(m, pkt, 28u);
}

// The decoded picture the "decoder" leaves in the OPB: a luma ramp at the NEGOTIATED
// VENUS geometry (stride = ALIGN(w, plane_y_stride), UV at stride*ALIGN(h, plane_y_scan)),
// Cb 0x40 / Cr 0x80.  The multiples come from the 1x1 COLOR_FMT_NV12_128 request the
// driver sends on PLANE_ACTUAL_CONSTRAINTS (128 / 32 / 16).
VOID MockFillOpb(Mock* m, UINT32 iova, UINT32 width, UINT32 height) {
  UINT8* base = MockVaFor(m, iova);
  if (base == nullptr || width == 0u || height == 0u) return;
  const UINT32 stride_align = (m->plane_y_stride != 0u) ? m->plane_y_stride : 128u;
  const UINT32 scan_align = (m->plane_y_scan != 0u) ? m->plane_y_scan : 32u;
  const UINT32 uv_align = (m->plane_uv_scan != 0u) ? m->plane_uv_scan : 16u;
  const UINT32 stride = (width + stride_align - 1u) & ~(stride_align - 1u);
  const UINT32 scanlines = (height + scan_align - 1u) & ~(scan_align - 1u);
  const UINT32 uv_scanlines = (((height + 1u) / 2u) + uv_align - 1u) & ~(uv_align - 1u);
  const UINT32 y_bytes = stride * scanlines;
  const UINT32 uv_bytes = stride * uv_scanlines;
  if (m->opb_min != 0u && y_bytes + uv_bytes > m->opb_min) return;
  for (UINT32 y = 0; y < height; ++y) {
    for (UINT32 x = 0; x < width; ++x) {
      base[y * stride + x] = static_cast<UINT8>(1u + ((y + x) & 0x7Fu));
    }
  }
  UINT8* uv = base + y_bytes;
  for (UINT32 row = 0; row < (height / 2u); ++row) {
    for (UINT32 x = 0; x < width; ++x) {
      uv[row * stride + x] = ((x & 1u) == 0u) ? 0x40u : 0x80u;
    }
  }
}

VOID MockDeliverFrame(Mock* m, UINT32 sid, UINT32 iova, UINT32 slot, UINT32 width,
                      UINT32 height) {
  MockFillOpb(m, iova, width, height);
  MockInflightRemove(m, iova);
  m->frames_done++;
  // The firmware echoes the timestamp the ETB carried into the FBD (wire offsets 24/28).
  // Iris2SessionRunner::DecodeFrame() stamps frame_index there, so this is what lets it
  // tell its own picture from a late one.
  MockSendFbd(m, sid, iris2::stream_id::kOutput2, width, height, m->pending_tag, slot,
              iova, width * height * 3u / 2u);
  // Split mode: one decoded frame also returns a DPB buffer.  The driver must demux on
  // stream_id and must not count this as a decoded frame.
  for (UINT32 i = 0; i < m->inflight_count; ++i) {
    if (m->inflight[i].stream_id != iris2::stream_id::kOutput) continue;
    const UINT32 dpb = m->inflight[i].iova;
    const UINT32 dpb_slot = m->inflight[i].slot;
    MockInflightRemove(m, dpb);
    MockSendFbd(m, sid, iris2::stream_id::kOutput, 0u, 0u, 0u, dpb_slot, dpb, 0u);
    break;
  }
}

// A new session starts from a clean registry: the firmware drops the previous session's
// internal buffers with the session, so the next SET_BUFFERS(SCRATCH/SCRATCH_1) is a
// first registration, not a re-registration over a live buffer.
VOID MockResetSession(Mock* m) {
  m->opb_w = 0u;
  m->opb_h = 0u;
  m->opb_min = 0u;
  m->dpb_min = 0u;
  m->count_opb = 0u;
  m->count_dpb = 0u;
  m->plane_y_stride = 0u;
  m->plane_y_scan = 0u;
  m->plane_uv_stride = 0u;
  m->plane_uv_scan = 0u;
  m->internal_mask = 0u;
  m->scratch_registered = 0u;
  m->scratch1_registered = 0u;
  m->frame_size_input_w = 0u;
  m->frame_size_input_h = 0u;
  m->inflight_count = 0u;
  m->opb_fifo_len = 0u;
  m->reconfig_pending = 0u;
  m->pending_frame = 0u;
}

// SET_PROPERTY: only the properties this test reasons about are decoded.
VOID MockSetProperty(Mock* m, UINT32 sid, const UINT8* pkt, UINT32 length) {
  if (length < 20u) return;
  const UINT32 prop = MockPktU32(pkt, 16u);
  const UINT8* payload = pkt + 20u;
  const UINT32 plen = length - 20u;
  if (prop == iris2::prop::kParamFrameSize && plen >= 12u) {
    const UINT32 type = MockPktU32(payload, 0u);
    const UINT32 w = MockPktU32(payload, 4u);
    const UINT32 h = MockPktU32(payload, 8u);
    if (type == iris2::buffer::kInput) {
      // SM8250-AC IRIS2 decodes nothing smaller than 96x96 (v129 died at 64x64).
      if (w < 96u || h < 96u) {
        m->small_input_rejected = 1u;
        m->violations++;
        MockSendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        return;
      }
      m->frame_size_input_w = w;
      m->frame_size_input_h = h;
    } else if (type == iris2::buffer::kOutput2) {
      m->opb_w = w;
      m->opb_h = h;
    }
    return;
  }
  if (prop == iris2::prop::kParamBufferSizeMinimum && plen >= 8u) {
    const UINT32 type = MockPktU32(payload, 0u);
    if (type == iris2::buffer::kOutput2) m->opb_min = MockPktU32(payload, 4u);
    if (type == iris2::buffer::kOutput) m->dpb_min = MockPktU32(payload, 4u);
    return;
  }
  if (prop == iris2::prop::kParamBufferCountActual && plen >= 8u) {
    const UINT32 type = MockPktU32(payload, 0u);
    if (type == iris2::buffer::kOutput2) m->count_opb = MockPktU32(payload, 4u);
    if (type == iris2::buffer::kOutput) m->count_dpb = MockPktU32(payload, 4u);
    return;
  }
  // [buffer_type][num_planes][plane0: stride_mult, max_stride, height_mult, align]
  //                         [plane1: stride_mult, max_stride, height_mult, align]
  if (prop == iris2::prop::kParamUncompressedPlaneActualConstraintsInfo && plen >= 40u) {
    const UINT32 type = MockPktU32(payload, 0u);
    if (type == iris2::buffer::kOutput2) {
      m->plane_y_stride = MockPktU32(payload, 8u);
      m->plane_y_scan = MockPktU32(payload, 16u);
      m->plane_uv_stride = MockPktU32(payload, 24u);
      m->plane_uv_scan = MockPktU32(payload, 32u);
    }
    return;
  }
}

// One firmware "interrupt": drain the CMDQ and answer everything.
VOID MockStep(Mock* m, iris2::Iris2QueueTable* q) {
  UINT8 pkt[iris2::kMaxPacketSize];
  for (UINT32 guard = 0u; guard < 64u; ++guard) {
    UINT32 length = 0u;
    const INT32 rc = q->ReadQueue(iris2::kCmdQIndex, pkt, sizeof(pkt), &length);
    if (rc == iris2::kHfiErrQueueEmpty) break;
    if (rc < 0) break;
    const UINT32 type = MockPktU32(pkt, 4u);
    const UINT32 sid = (length >= 12u) ? MockPktU32(pkt, 8u) : 0u;
    UINT32 aux = 0u;
    if (type == iris2::cmd::kSessionSetProperty) {
      aux = (length >= 20u) ? MockPktU32(pkt, 16u) : 0u;
    } else if (type == iris2::cmd::kSessionFlush) {
      aux = (length >= 16u) ? MockPktU32(pkt, 12u) : 0u;
    } else if (type == iris2::cmd::kSessionFillBuffer) {
      aux = (length >= 16u) ? MockPktU32(pkt, 12u) : 0u;
    }
    MockTrace(m, type, aux);

    switch (type) {
      case iris2::cmd::kSysInit:
        if (m->mode.ignore_sys_init == 0u) MockSendSysInitDone(m, 0u);
        break;
      case iris2::cmd::kSysGetProperty:
        MockSendImageVersion(m);
        break;
      case iris2::cmd::kSysSetProperty:
        break;  // HFI debug config: no response on the wire
      case iris2::cmd::kSysSessionInit:
        MockResetSession(m);
        MockSendSessionInitDone(m, sid, 0u);
        break;
      case iris2::cmd::kSessionSetProperty:
        MockSetProperty(m, sid, pkt, length);
        break;
      case iris2::cmd::kSessionGetProperty:
        // The driver must not ask for BUFFER_REQUIREMENTS on this path (4xx firmware
        // answers it with SYS_ERROR 0xdeadbead); answer anything else benignly.
        m->violations++;
        MockSendSysError(m, 0xdeadbeadu);
        break;
      case iris2::cmd::kSessionSetBuffers: {
        const UINT32 buffer_type = (length >= 16u) ? MockPktU32(pkt, 12u) : 0u;
        Mock::SidState* ss = MockSid(m, sid);
        if (buffer_type == iris2::buffer::kInternalPersist1) {
          m->internal_mask |= 1u;
          ss->internal_mask |= 1u;
        } else if (buffer_type == iris2::buffer::kInternalScratch) {
          m->internal_mask |= 2u;
          ss->internal_mask |= 2u;
          if (ss->scratch_registered != 0u) {
            // SET_BUFFERS over a buffer the firmware still owns is an invalid-buffer
            // fault: RELEASE_BUFFERS must come first.
            m->violations++;
            MockSendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
            break;
          }
          m->scratch_registered = 1u;
          ss->scratch_registered = 1u;
        } else if (buffer_type == iris2::buffer::kInternalScratch1) {
          m->internal_mask |= 4u;
          ss->internal_mask |= 4u;
          if (ss->scratch1_registered != 0u) {
            m->violations++;
            MockSendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
            break;
          }
          m->scratch1_registered = 1u;
          ss->scratch1_registered = 1u;
        } else if (buffer_type == iris2::buffer::kInput ||
                   buffer_type == iris2::buffer::kOutput ||
                   buffer_type == iris2::buffer::kOutput2) {
          // IRIS2 decode runs dynamic buffer mode: no SET_BUFFERS on the data ports.
          m->violations++;
          MockSendSessionError(m, sid, iris2::hfierr::kSessionUnsupportedSetting);
        }
        break;
      }
      case iris2::cmd::kSessionReleaseBuffers: {
        const UINT32 buffer_type = (length >= 16u) ? MockPktU32(pkt, 12u) : 0u;
        const UINT32 response = (length >= 28u) ? MockPktU32(pkt, 24u) : 0u;
        Mock::SidState* ss = MockSid(m, sid);
        m->release_buffers_count++;
        if (buffer_type == iris2::buffer::kInternalScratch) {
          m->scratch_registered = 0u;
          ss->scratch_registered = 0u;
        }
        if (buffer_type == iris2::buffer::kInternalScratch1) {
          m->scratch1_registered = 0u;
          ss->scratch1_registered = 0u;
        }
        if (response != 0u) MockSendReleaseBuffersDone(m, sid);
        break;
      }
      case iris2::cmd::kSessionLoadResources:
        // All three internal buffers must be presented before LOAD_RESOURCES.
        if (MockSid(m, sid)->internal_mask != 7u) {
          m->violations++;
          MockSendSessionError(m, sid, iris2::hfierr::kSessionInsufficientResources);
          break;
        }
        MockSendCmdDone(m, sid, iris2::msg::kSessionLoadResourcesDone);
        break;
      case iris2::cmd::kSessionStart:
        MockSendCmdDone(m, sid, iris2::msg::kSessionStartDone);
        break;
      case iris2::cmd::kSessionStop:
        m->stop_count++;
        MockSendCmdDone(m, sid, iris2::msg::kSessionStopDone);
        break;
      case iris2::cmd::kSessionReleaseResources:
        m->release_count++;
        MockSendCmdDone(m, sid, iris2::msg::kSessionReleaseResourcesDone);
        break;
      case iris2::cmd::kSessionContinue:
        m->continue_count++;
        m->reconfig_pending = 0u;
        break;
      case iris2::cmd::kSessionFlush: {
        const UINT32 flush_type =
            (length >= 16u) ? MockPktU32(pkt, 12u) : iris2::flush::kAll;
        m->flush_count++;
        if (flush_type != iris2::flush::kInput) {
          // FLUSH_OUTPUT/ALL return every in-flight FTB for THIS sid with filled_len == 0.
          UINT32 keep = 0u;
          for (UINT32 i = 0; i < m->inflight_count; ++i) {
            if (m->inflight[i].sid == sid) {
              MockSendFbd(m, sid, m->inflight[i].stream_id, 0u, 0u, 0u, m->inflight[i].slot,
                          m->inflight[i].iova, 0u);
            } else {
              m->inflight[keep++] = m->inflight[i];
            }
          }
          m->inflight_count = keep;
          UINT32 keep_opb = 0u;
          for (UINT32 i = 0; i < m->opb_fifo_len; ++i) {
            if (m->opb_fifo[i].sid != sid) m->opb_fifo[keep_opb++] = m->opb_fifo[i];
          }
          m->opb_fifo_len = keep_opb;
        }
        MockSendFlushDone(m, sid, flush_type);
        break;
      }
      case iris2::cmd::kSysSessionEnd: {
        m->end_count++;
        MockSidClear(m, sid);
        UINT32 keep = 0u;
        for (UINT32 i = 0; i < m->inflight_count; ++i) {
          if (m->inflight[i].sid != sid) m->inflight[keep++] = m->inflight[i];
        }
        m->inflight_count = keep;
        UINT32 keep_opb = 0u;
        for (UINT32 i = 0; i < m->opb_fifo_len; ++i) {
          if (m->opb_fifo[i].sid != sid) m->opb_fifo[keep_opb++] = m->opb_fifo[i];
        }
        m->opb_fifo_len = keep_opb;
        if (m->inflight_count == 0u && m->opb_fifo_len == 0u) {
          MockResetSession(m);
        }
        MockSendSessionEndDone(m, sid);
        break;
      }
      case iris2::cmd::kSessionFillBuffer: {
        const UINT32 stream_id = (length >= 16u) ? MockPktU32(pkt, 12u) : 0u;
        const UINT32 slot = (length >= 32u) ? MockPktU32(pkt, 28u) : 0u;
        const UINT32 iova = (length >= 36u) ? MockPktU32(pkt, 32u) : 0u;
        if (MockInflightHas(*m, iova)) {
          // The exact failure v132 hit on hardware: the same IOVA presented while the
          // firmware still owns it.
          m->dup_ftb = 1u;
          m->violations++;
          MockSendSysError(m, 0xdeadbeadu);
          break;
        }
        MockInflightAdd(m, sid, iova, slot, stream_id);
        if (stream_id == iris2::stream_id::kOutput) {
          m->ftb_dpb++;
          break;
        }
        m->ftb_opb++;
        if (m->opb_fifo_len < kMockMaxOpbFifo) {
          m->opb_fifo[m->opb_fifo_len].sid = sid;
          m->opb_fifo[m->opb_fifo_len].iova = iova;
          m->opb_fifo[m->opb_fifo_len].slot = slot;
          m->opb_fifo_len++;
        }
        if (m->pending_frame != 0u) {
          Mock::OpbEntry head;
          if (MockPopOpbForSid(m, sid, &head)) {
            m->pending_frame = 0u;
            MockDeliverFrame(m, sid, head.iova, head.slot,
                             (m->opb_w != 0u) ? m->opb_w : 128u,
                             (m->opb_h != 0u) ? m->opb_h : 128u);
          }
        }
        break;
      }
      case iris2::cmd::kSessionEmptyBuffer: {
        const UINT32 tag = (length >= 48u) ? MockPktU32(pkt, 44u) : 0u;
        const UINT32 buffer = (length >= 52u) ? MockPktU32(pkt, 48u) : 0u;
        m->etb_count++;
        m->pending_tag = tag;  // the FBD of whatever this ETB decodes echoes it
        MockSendEbd(m, sid, tag, buffer);
        if (m->mode.session_error_on_etb != 0u) {
          MockSendSessionError(m, sid, iris2::hfierr::kSessionInvalidParameter);
          break;
        }
        if (m->mode.resize_at_frame != kMockNever &&
            m->frames_done == m->mode.resize_at_frame) {
          m->mode.resize_at_frame = kMockNever;  // one-shot
          MockSendSequenceChanged(m, sid, m->mode.resize_width, m->mode.resize_height,
                                  m->mode.resize_fw_min);
          m->reconfig_pending = 1u;
          m->pending_frame = 1u;
          break;
        }
        if (m->mode.stale_fbd_tag != 0u && m->opb_fifo_len > 0u) {
          // Out-of-order return (B frames): the decoder finishes an OLDER picture first
          // and stamps it with that picture's tag.  The frame this ETB asked for only
          // lands once its buffer is re-presented (that is what pending_frame means).
          const UINT32 late_tag = m->mode.stale_fbd_tag;
          const UINT32 lw = (m->opb_w != 0u) ? m->opb_w : 128u;
          const UINT32 lh = (m->opb_h != 0u) ? m->opb_h : 128u;
          m->mode.stale_fbd_tag = 0u;  // one-shot
          const Mock::OpbEntry head = m->opb_fifo[0];
          for (UINT32 i = 1u; i < m->opb_fifo_len; ++i) m->opb_fifo[i - 1u] = m->opb_fifo[i];
          m->opb_fifo_len--;
          MockFillOpb(m, head.iova, lw, lh);
          MockInflightRemove(m, head.iova);
          m->frames_done++;
          MockSendFbd(m, sid, iris2::stream_id::kOutput2, lw, lh, late_tag, head.slot,
                      head.iova, lw * lh * 3u / 2u);
          m->pending_frame = 1u;
          break;
        }
        Mock::OpbEntry head;
        if (MockPopOpbForSid(m, sid, &head)) {
          if (m->mode.drop_frames != 0u) {
            // The decoder never returns this picture: only the timeout path can end it.
            break;
          }
          if (m->mode.fbd_delay_us != 0u) {
            // A real 4K frame takes 13-14 ms, i.e. more than one 10 ms poll slice, so
            // the FBD has to land LATER than the ETB that asked for it.
            m->pending_deliver = 1u;
            m->deliver_sid = sid;
            m->deliver_iova = head.iova;
            m->deliver_slot = head.slot;
            m->deliver_at_us = static_cast<UINT32>(m->clock_us) + m->mode.fbd_delay_us;
            break;
          }
          MockDeliverFrame(m, sid, head.iova, head.slot,
                           (m->opb_w != 0u) ? m->opb_w : 128u,
                           (m->opb_h != 0u) ? m->opb_h : 128u);
        }
        break;
      }
      default:
        break;
    }
  }
}

// --- transport hooks ------------------------------------------------------
UINT32 MockRead32(void* ctx, UINT32 offset) {
  return MockRegGet(static_cast<Mock*>(ctx), offset);
}

void MockWrite32(void* ctx, UINT32 offset, UINT32 value) {
  Mock* m = static_cast<Mock*>(ctx);
  MockRegSet(m, offset, value);
  if (offset == iris2::regs::kCtrlInit) {
    MockRegSet(m, iris2::regs::kCtrlStatus, 0x100u);
  } else if (offset == iris2::regs::kCpuIcSoftInt) {
    if (m->queue_ready != 0u) MockStep(m, &m->queue);
  }
}

INT32 MockPowerOn(void*) { return 0; }
INT32 MockPowerOff(void*) { return 0; }
INT32 MockSmmuInit(void*, BOOL) { return 0; }
INT32 MockSmmuMap(void*, UINT64 pa, UINT32, UINT32* out_iova) {
  if (out_iova == nullptr) return -1;
  *out_iova = static_cast<UINT32>(pa);  // bypass: iova == pa
  return 0;
}
VOID MockSmmuUnmap(void*, UINT32, UINT32) {}
INT32 MockSmmuTeardown(void*) { return 0; }
BOOL MockPasHasFirmware(void*) { return true; }
INT32 MockPasLoad(void*, UINT64, UINT32, UINT32* out_loaded) {
  if (out_loaded != nullptr) *out_loaded = 0x00500000u;
  return 0;
}

INT32 MockMemAlloc(void* ctx, UINT32 bytes, UINT32, VOID** out_va, UINT64* out_dma) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m->alloc_count >= kMockMaxAllocs) return -1;
  VOID* va = malloc(bytes == 0u ? 1u : bytes);
  if (va == nullptr) return -1;
  memset(va, 0, bytes);
  const UINT64 dma = 0x80000000ull + (m->next_dma + 1u) * 0x01000000ull;
  m->next_dma++;
  m->allocs[m->alloc_count].va = va;
  m->allocs[m->alloc_count].dma = dma;
  m->allocs[m->alloc_count].size = bytes;
  m->alloc_count++;
  if (bytes >= iris2::kSharedQSizeBytes && m->queue_ready == 0u) {
    m->uc = static_cast<UINT8*>(va);
    m->uc_dma = dma;
    m->uc_size = bytes;
    if (m->queue.Init(m->uc, bytes, iris2::kQueueSizeWords, dma) == iris2::kHfiOk) {
      m->queue_ready = 1u;
    }
  }
  *out_va = va;
  *out_dma = dma;
  return 0;
}

// Scatter-gather session allocation: a unique IOVA, recorded in the same table
// MockVaFor() resolves, so the driver must set dma == 0 / is_sg == 1 for it.
INT32 MockMemAllocSg(void* ctx, UINT32 bytes, VOID** out_va, UINT32* out_iova) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr || out_va == nullptr || out_iova == nullptr || bytes == 0u) return -1;
  if (m->alloc_count >= kMockMaxAllocs) return -1;
  VOID* va = malloc(bytes);
  if (va == nullptr) return -1;
  memset(va, 0, bytes);
  const UINT64 dma = 0x80000000ull + (m->next_dma + 1u) * 0x01000000ull;
  m->next_dma++;
  m->allocs[m->alloc_count].va = va;
  m->allocs[m->alloc_count].dma = dma;
  m->allocs[m->alloc_count].size = bytes;
  m->alloc_count++;
  m->sg_allocs++;
  *out_va = va;
  *out_iova = static_cast<UINT32>(dma);
  return 0;
}

// v154: the split form of MockMemAllocSg.  Prep records the block exactly like the one-call
// version (so MockVaFor() and the firmware still resolve the IOVA) but hands out NO address;
// commit is the only place an IOVA becomes visible.  That is what lets the tests below prove
// the driver did the page work with no lock and only the mapping inside it.
struct MockPrep {
  VOID* va;
  UINT64 dma;
  UINT32 size;
};

INT32 MockMemPrepSg(void* ctx, UINT32 bytes, VOID** out_prep) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr || out_prep == nullptr || bytes == 0u) return -1;
  if (m->alloc_count >= kMockMaxAllocs) return -1;
  MockPrep* prep = static_cast<MockPrep*>(malloc(sizeof(MockPrep)));
  if (prep == nullptr) return -1;
  VOID* va = malloc(bytes);
  if (va == nullptr) {
    free(prep);
    return -1;
  }
  memset(va, 0, bytes);
  const UINT64 dma = 0x80000000ull + (m->next_dma + 1u) * 0x01000000ull;
  m->next_dma++;
  m->allocs[m->alloc_count].va = va;
  m->allocs[m->alloc_count].dma = dma;
  m->allocs[m->alloc_count].size = bytes;
  m->alloc_count++;
  prep->va = va;
  prep->dma = dma;
  prep->size = bytes;
  m->prep_allocs++;
  m->prep_bytes += bytes;
  *out_prep = prep;
  return 0;
}

INT32 MockMemCommitSg(void* ctx, VOID* prep_in, VOID** out_va, UINT32* out_iova) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr || prep_in == nullptr || out_va == nullptr || out_iova == nullptr) return -1;
  MockPrep* prep = static_cast<MockPrep*>(prep_in);
  if (m->mode.fail_commit_at != 0u && m->prep_commits + 1u >= m->mode.fail_commit_at) {
    return -1;  // simulated SMMU page-table failure: the prep is still the caller's
  }
  m->prep_commits++;
  *out_va = prep->va;
  *out_iova = static_cast<UINT32>(prep->dma);
  free(prep);
  return 0;
}

VOID MockMemAbortSg(void* ctx, VOID* prep_in) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr || prep_in == nullptr) return;
  MockPrep* prep = static_cast<MockPrep*>(prep_in);
  m->prep_aborts++;
  for (UINT32 i = 0; i < m->alloc_count; ++i) {
    if (m->allocs[i].va != prep->va) continue;
    free(prep->va);
    const UINT32 last = --m->alloc_count;
    m->allocs[i] = m->allocs[last];
    m->allocs[last].va = nullptr;
    break;
  }
  free(prep);
}

void MockMemFreeSg(void* ctx, VOID* va, UINT32, UINT32) {
  Mock* m = static_cast<Mock*>(ctx);
  for (UINT32 i = 0; i < m->alloc_count; ++i) {
    if (m->allocs[i].va != va) continue;
    free(va);
    const UINT32 last = --m->alloc_count;
    m->allocs[i] = m->allocs[last];
    m->allocs[last].va = nullptr;
    m->sg_frees++;
    return;
  }
}

// The CPU is coherent on the host, so only the call and its range are observed:
// DecodeFrame() is the only place that can invalidate a pageable OPB before the caller
// reads it, and the byte count is what proves it invalidates the picture, not the whole
// allocation.
void MockCacheMaint(void* ctx, void* va, UINT32 bytes) {
  Mock* m = static_cast<Mock*>(ctx);
  if (m == nullptr) return;
  m->cache_maints++;
  m->last_cm_bytes = bytes;
  m->last_cm_va = static_cast<UINT64>(reinterpret_cast<uintptr_t>(va));
}

void MockMemFree(void* ctx, VOID* va, UINT32) {
  Mock* m = static_cast<Mock*>(ctx);
  for (UINT32 i = 0; i < m->alloc_count; ++i) {
    if (m->allocs[i].va != va) continue;
    free(va);
    if (m->uc == static_cast<UINT8*>(va)) {
      m->uc = nullptr;
      m->queue_ready = 0u;
    }
    const UINT32 last = --m->alloc_count;
    m->allocs[i] = m->allocs[last];
    m->allocs[last].va = nullptr;
    return;
  }
}

INT32 MockIrqAttach(void*, UINT32, void (*)(void*), void*) { return 0; }
INT32 MockIrqMask(void*, UINT32, BOOL) { return 0; }
// Release a parked FBD once the mock clock reached its deadline.  This is the only way
// an FBD can arrive between two of the driver's slice polls, which is what makes the
// "poll slice != timeout" accounting observable.
void MockDeliverPending(Mock* m) {
  if (m->pending_deliver == 0u) return;
  if (static_cast<UINT32>(m->clock_us) < m->deliver_at_us) return;
  m->pending_deliver = 0u;
  MockDeliverFrame(m, m->deliver_sid, m->deliver_iova, m->deliver_slot,
                   (m->opb_w != 0u) ? m->opb_w : 128u,
                   (m->opb_h != 0u) ? m->opb_h : 128u);
}

void MockDelay(void* ctx, UINT32 us) {
  Mock* m = static_cast<Mock*>(ctx);
  m->clock_us += us;
  MockDeliverPending(m);
}
UINT64 MockNowUs(void* ctx) { return static_cast<Mock*>(ctx)->clock_us; }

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
  // v154: the transport CAN split the allocation, so every test below runs through the
  // two-phase path and the one-call MockMemAllocSg is only used by the explicit fallback
  // case (a transport without these three hooks).
  t->mem_prep_sg = &MockMemPrepSg;
  t->mem_commit_sg = &MockMemCommitSg;
  t->mem_abort_sg = &MockMemAbortSg;
  t->cache_maint = &MockCacheMaint;
  t->irq_attach = &MockIrqAttach;
  t->irq_mask = &MockIrqMask;
  t->udelay = &MockDelay;
  t->now_us = &MockNowUs;
}

void MockInit(Mock* m, LogCap* log) {
  memset(m, 0, sizeof(*m));
  m->regs = static_cast<UINT32*>(malloc(kMockWindowBytes));
  memset(m->regs, 0, kMockWindowBytes);
  MockRegSet(m, iris2::regs::kWrapperIntrMask, iris2::regs::kIntrMaskResetValue);
  m->mode.resize_at_frame = kMockNever;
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

// A tiny Annex-B access unit.  The mock never parses bitstream syntax (it decides what
// to decode from MockMode), so the bytes only have to be a plausible NAL plus SPS start
// code; the length is what the runner's bounds check cares about.
const UINT8 kMockAccessUnit[] = {0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x00u};

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
void TestLazyBootDecodeReleaseFlushClose() {
  printf("-- runner: lazy boot -> Open(H.264) -> decode/resize/release -> flush -> close\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);

  // Nothing is touched before Open(): no boot, no HFI command.
  CHECK(!dev.booted());
  CHECK(!runner.is_open());
  CHECK(mock.trace_len == 0u);
  CHECK(MockTraceFind(mock, iris2::cmd::kSysInit, kMockNever, 0u) < 0);

  // The first decode needs the firmware: Open() boots lazily and runs v137's sequence.
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerOk);
  CHECK(dev.booted());
  CHECK(runner.is_open());
  CHECK(runner.codec() == iris2::codec::kH264);
  CHECK(runner.width() == 128u && runner.height() == 128u);
  CHECK(strcmp(dev.version(), "VIDEO-1.0.0-dagu") == 0);
  CHECK(LogContains(log, "boot: ready version=\"VIDEO-1.0.0-dagu\""));
  CHECK(LogContains(log, "runner: open codec=0x2 128x128"));

  // Open order: SESSION_INIT -> SET_PROPERTY* -> SET_BUFFERS(5/6/7) -> LOAD -> START ->
  // FTB(DPB)... -> FTB(OPB)...
  {
    const INT32 init_at = MockTraceFind(mock, iris2::cmd::kSysSessionInit, kMockNever, 0u);
    const INT32 prop_at = MockTraceFind(mock, iris2::cmd::kSessionSetProperty, kMockNever, 0u);
    const INT32 bufs_at = MockTraceFind(mock, iris2::cmd::kSessionSetBuffers, kMockNever, 0u);
    const INT32 load_at =
        MockTraceFind(mock, iris2::cmd::kSessionLoadResources, kMockNever, 0u);
    const INT32 start_at = MockTraceFind(mock, iris2::cmd::kSessionStart, kMockNever, 0u);
    const INT32 ftb_at = MockTraceFind(mock, iris2::cmd::kSessionFillBuffer, kMockNever, 0u);
    CHECK(init_at >= 0 && prop_at > init_at && bufs_at > prop_at && load_at > bufs_at);
    CHECK(start_at > load_at && ftb_at > start_at);
    CHECK(mock.internal_mask == 7u);
    CHECK(mock.frame_size_input_w == 128u && mock.frame_size_input_h == 128u);
    CHECK(mock.opb_w == 128u && mock.opb_h == 128u);
    CHECK(mock.count_dpb > 0u && mock.count_opb > 0u);
    CHECK(mock.ftb_dpb > 0u && mock.ftb_opb > 0u);
    CHECK(mock.violations == 0u);
  }
  // COLOR_FMT_NV12_128 at 128x128: stride 128, luma scanlines 128, chroma 64.
  CHECK(dev.sessions[0].out_stride == 128u && dev.sessions[0].out_scanlines == 128u);
  CHECK(dev.sessions[0].out_y_bytes == 16384u);
  CHECK(dev.sessions[0].out_size == 24576u);
  CHECK(mock.plane_y_stride == 128u && mock.plane_y_scan == 32u);
  CHECK(mock.plane_uv_stride == 128u && mock.plane_uv_scan == 16u);
  CHECK(runner.input_capacity() == dev.sessions[0].in_bufs[0].size);
  CHECK(runner.input_capacity() >= kRunnerMinInputFloor);
  CHECK(runner.opb_count() == dev.sessions[0].out_count);
  CHECK(runner.opb_count() >= 4u);

  // --- frame 1: the firmware asks for more resources mid-frame ------------------
  const UINT32 pool_before = dev.sessions[0].out_count;
  const UINT32 caches_before = mock.cache_maints;
  mock.mode.resize_at_frame = 0u;  // SEQ_CHANGED_INSUFFICIENT on this frame's ETB
  mock.mode.resize_width = 128u;
  mock.mode.resize_height = 128u;
  mock.mode.resize_fw_min = 10u;  // > 8 DPB buffers, so the OPB pool has to grow

  RunnerDecodedFrame f1;
  memset(&f1, 0, sizeof(f1));
  const INT32 rc1 = runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 7u, 2000u,
                                       &f1);
  CHECK(rc1 == kRunnerOk);
  CHECK(dev.counters().seq_changed_insufficient == 1u);
  CHECK(mock.continue_count == 1u);
  CHECK(dev.sessions[0].out_count > pool_before);   // RecomputeOutputSize grew the pool
  CHECK(runner.opb_count() == dev.sessions[0].out_count);
  CHECK(LogContains(log, "event: SEQ_CHANGED_INSUFFICIENT"));
  CHECK(LogContains(log, "seq: CONTINUE after resize failed") == false);

  CHECK(f1.va != nullptr);
  CHECK(f1.frame_index == 7u);
  CHECK(f1.opb_slot < dev.sessions[0].out_count);
  CHECK(f1.size == dev.sessions[0].out_bufs[f1.opb_slot].size);
  CHECK(f1.y_stride == 128u);
  CHECK(f1.y_scanlines == 128u);
  CHECK(f1.width == 128u && f1.height == 128u);
  CHECK(runner.frames_decoded() == 1u);
  CHECK(runner.held_frames() == 1u);
  // The OPB is pageable in this mock, so DecodeFrame() must have invalidated it before
  // handing the pixels out (the FBD path itself does not).
  CHECK(mock.cache_maints > caches_before);
  // ... but only the planes the picture can occupy: Y = stride * scanlines, then
  // (height + 1) / 2 chroma rows at the same stride.  Under NV12_128 a 128x128 OPB is
  // exactly 16384 + 128*64 = 24576 bytes, so the invalidation covers the whole buffer -
  // and still never more than it.
  CHECK(mock.last_cm_bytes == 128u * 128u + ((128u + 1u) / 2u) * 128u);
  CHECK(mock.last_cm_bytes == 24576u);
  CHECK(mock.last_cm_bytes <= dev.sessions[0].out_bufs[f1.opb_slot].size);
  CHECK(dev.sessions[0].out_bufs[f1.opb_slot].size == 24576u);
  // The pixels the mock wrote land where the reported stride says they do.
  CHECK(f1.va[0] == 1u);
  CHECK(f1.va[3] == 4u);
  CHECK(f1.va[f1.y_stride * 2u + 3u] == static_cast<UINT8>(1u + ((2u + 3u) & 0x7Fu)));
  CHECK(f1.va[f1.y_stride * f1.y_scanlines] == 0x40u);  // UV starts at stride*scanlines

  // Ownership: the FBD returned the slot to the driver, so the firmware does NOT own it
  // again until ReleaseFrame().
  const UINT32 f1_iova = dev.sessions[0].out_bufs[f1.opb_slot].iova;
  CHECK(!MockInflightHas(mock, f1_iova));
  const UINT32 ftb_before_release = mock.ftb_opb;
  runner.ReleaseFrame(f1.opb_slot);
  CHECK(mock.ftb_opb == ftb_before_release + 1u);
  CHECK(MockInflightHas(mock, f1_iova));
  CHECK(runner.held_frames() == 0u);
  // A second release of the same slot must present nothing (duplicate FTB == fatal).
  runner.ReleaseFrame(f1.opb_slot);
  CHECK(mock.ftb_opb == ftb_before_release + 1u);

  // --- frame 2: multi-frame streaming must not starve the OPB pool --------------
  RunnerDecodedFrame f2;
  memset(&f2, 0, sizeof(f2));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 8u, 2000u, &f2) ==
        kRunnerOk);
  CHECK(f2.frame_index == 8u);
  CHECK(f2.opb_slot != f1.opb_slot);  // the pool rotates; slot 1 is the next FTB
  CHECK(runner.frames_decoded() == 2u);
  CHECK(runner.held_frames() == 1u);
  CHECK(mock.frames_done == 2u);
  runner.ReleaseFrame(f2.opb_slot);
  CHECK(runner.held_frames() == 0u);
  CHECK(dev.counters().fbd_frames == 2u);  // the zero-length DPB FBDs were not counted
  // DPB returns are counted, never as frames: at least one per decoded frame, plus the
  // ones the resize's internal FLUSH(OUTPUT) returned.
  CHECK(dev.counters().fbd_dpb > dev.counters().fbd_frames);

  // --- Flush: every in-flight FTB comes back and the ports must be re-presented ---
  const UINT32 ftb_before_flush = mock.ftb_opb;
  const UINT32 flushes_before = mock.flush_count;  // the resize already flushed once
  CHECK(runner.Flush() == kRunnerOk);
  CHECK(mock.flush_count == flushes_before + 1u);
  CHECK(dev.counters().fbd_frames == 2u);  // the flush's zero-length FBDs are not frames
  CHECK(mock.ftb_opb == ftb_before_flush + dev.sessions[0].out_count);

  RunnerDecodedFrame f3;
  memset(&f3, 0, sizeof(f3));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 9u, 2000u, &f3) ==
        kRunnerOk);
  CHECK(f3.frame_index == 9u);
  CHECK(runner.frames_decoded() == 3u);
  runner.ReleaseFrame(f3.opb_slot);

  // --- Close: exact v137 order, then idempotent --------------------------------
  const UINT32 mark = mock.trace_len;
  runner.Close();
  CHECK(!runner.is_open());
  CHECK(runner.frames_decoded() == 0u);
  CHECK(dev.sessions[0].session_state == state::kIdle);
  CHECK(dev.sessions[0].sid == 0u);
  CHECK(dev.sessions[0].out_count == 0u && dev.sessions[0].dpb_count == 0u && dev.sessions[0].in_count == 0u);
  {
    const INT32 stop_at = MockTraceFind(mock, iris2::cmd::kSessionStop, kMockNever, mark);
    const INT32 rel_at =
        MockTraceFind(mock, iris2::cmd::kSessionReleaseResources, kMockNever, mark);
    const INT32 end_at = MockTraceFind(mock, iris2::cmd::kSysSessionEnd, kMockNever, mark);
    CHECK(stop_at >= 0 && rel_at > stop_at && end_at > rel_at);
    CHECK(mock.stop_count == 1u && mock.release_count == 1u && mock.end_count == 1u);
  }
  CHECK(LogContains(log, "sess: stopped"));
  CHECK(LogContains(log, "runner: closed"));
  // Idempotent, and a closed runner refuses to decode.
  runner.Close();
  CHECK(dev.sessions[0].session_state == state::kIdle);
  CHECK(mock.stop_count == 1u);
  RunnerDecodedFrame after;
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 1u, 10u, &after) ==
        kRunnerErrClosed);
  CHECK(runner.Flush() == kRunnerErrClosed);
  runner.ReleaseFrame(0u);  // no-op, no crash
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);

  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestHeldFrameDroppedByResize() {
  printf("-- runner: a held frame is dropped when the OPB pool is reallocated\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerOk);

  RunnerDecodedFrame f1;
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 1u, 2000u, &f1) ==
        kRunnerOk);
  CHECK(runner.held_frames() == 1u);
  const UINT32 stale_slot = f1.opb_slot;
  const UINT32 stale_iova = dev.sessions[0].out_bufs[stale_slot].iova;

  // Frame 2 arrives only after a pool-growing reconfiguration, i.e. while frame 1 is
  // still held.  Reusing frame 1 afterwards would read freed memory, so the runner must
  // drop it - and ReleaseFrame(stale) must then present nothing.
  mock.mode.resize_at_frame = 1u;
  mock.mode.resize_fw_min = 12u;
  RunnerDecodedFrame f2;
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 2u, 2000u, &f2) ==
        kRunnerOk);
  CHECK(LogContains(log, "dropping 1 held frame(s)"));
  CHECK(runner.held_frames() == 1u);  // only frame 2 is held now
  CHECK(LogContains(log, "runner: opb pool"));

  runner.ReleaseFrame(f2.opb_slot);
  CHECK(runner.held_frames() == 0u);
  // Frame 1 was dropped with the old pool, so releasing it must present NOTHING - the
  // slot number now belongs to the new pool (or to nothing at all) and a duplicate
  // in-flight FTB is the fatal v132 error.
  const UINT32 ftb_before = mock.ftb_opb;
  runner.ReleaseFrame(stale_slot);
  CHECK(mock.ftb_opb == ftb_before);
  CHECK(runner.held_frames() == 0u);
  // The stale slot's buffer really is gone from the pool (freed and re-allocated).
  if (stale_slot < dev.sessions[0].out_count) {
    CHECK(dev.sessions[0].out_bufs[stale_slot].valid != 0u);
    CHECK(dev.sessions[0].out_bufs[stale_slot].iova != stale_iova || dev.sessions[0].out_count <= stale_slot);
  }
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);
  runner.Close();
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestDimensionsAndCodecs() {
  printf("-- runner: 0/0 defaults, 64x64 clamp, HEVC\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);

  // 0/0 -> the M2 target resolution; NV12_128 gives 1920 stride / 1088 scanlines.
  CHECK(runner.Open(iris2::codec::kH264, 0u, 0u) == kRunnerOk);
  CHECK(runner.width() == 1920u && runner.height() == 1080u);
  CHECK(dev.sessions[0].out_stride == 1920u);
  CHECK(dev.sessions[0].out_scanlines == 1088u);
  CHECK(dev.sessions[0].out_y_bytes == 1920u * 1088u);
  CHECK(dev.sessions[0].out_size == 3133440u);
  CHECK(mock.frame_size_input_w == 1920u && mock.frame_size_input_h == 1080u);
  runner.Close();
  CHECK(dev.sessions[0].session_state == state::kIdle);

  // 64x64 is below the IRIS2 decoder floor: the runner must clamp, not send it.
  CHECK(runner.Open(iris2::codec::kH264, 64u, 64u) == kRunnerOk);
  CHECK(runner.width() == 128u && runner.height() == 128u);
  CHECK(mock.small_input_rejected == 0u);
  runner.Close();

  // HEVC: same session machine, different internal-buffer sizing.
  const UINT32 trace_mark = mock.trace_len;
  CHECK(runner.Open(iris2::codec::kHevc, 128u, 128u) == kRunnerOk);
  CHECK(runner.codec() == iris2::codec::kHevc);
  CHECK(MockTraceCount(mock, iris2::cmd::kSessionLoadResources, trace_mark) == 1u);
  CHECK(mock.internal_mask == 7u);
  RunnerDecodedFrame frame;
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 3u, 2000u, &frame) ==
        kRunnerOk);
  CHECK(frame.width == 128u && frame.height == 128u);
  runner.ReleaseFrame(frame.opb_slot);
  runner.Close();
  CHECK(runner.is_open() == false);

  // An encoder id (or anything else) is refused before a session exists.
  CHECK(runner.Open(0xDEADu, 128u, 128u) == kRunnerErrUnsupported);
  CHECK(MockTraceCount(mock, iris2::cmd::kSysSessionInit, trace_mark) == 1u);
  CHECK(mock.violations == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// An FBD for an OLDER picture can arrive while DecodeFrame() waits (B frames / small OPB
// pool).  Returning it to the caller would hand out the wrong frame; dropping it would
// leak the slot until the pool drains.  The runner must recognise it by the timestamp
// the firmware echoed, give the buffer back, and keep waiting inside the same budget.
void TestLateFbdIsReturnedAndWaitContinues() {
  printf("-- runner: late FBD (older tag) is returned, then the matching frame lands\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerOk);
  // Every OPB slot is with the firmware after Open().
  CHECK(mock.ftb_opb == dev.sessions[0].out_count);
  CHECK(runner.opb_count() == dev.sessions[0].out_count);

  const UINT32 ftb_before = mock.ftb_opb;
  const UINT32 frames_before = dev.counters().fbd_frames;
  // The firmware answers frame 100 with a LATE picture stamped 99 (an older frame that
  // was still in flight), and only then fills the frame it actually owes.
  mock.mode.stale_fbd_tag = 99u;

  RunnerDecodedFrame f;
  memset(&f, 0, sizeof(f));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 100u, 2000u, &f) ==
        kRunnerOk);
  // The caller got the frame it asked for, never the late one.
  CHECK(f.frame_index == 100u);
  CHECK(f.va != nullptr);
  CHECK(f.width == 128u && f.height == 128u);
  CHECK(f.opb_slot < dev.sessions[0].out_count);
  // Both FBDs arrived (late + matching), and the late slot was re-presented to the
  // firmware: exactly one extra FTB, no buffer lost.
  CHECK(mock.frames_done == 2u);
  CHECK(dev.counters().fbd_frames == frames_before + 2u);
  CHECK(mock.ftb_opb == ftb_before + 1u);
  // The retry is logged (throttled), so an out-of-order firmware is visible in the log.
  CHECK(LogContains(log, "runner: late FBD tag=0x00000063 while waiting for frame 100"));
  CHECK(runner.frames_decoded() == 1u);
  CHECK(runner.held_frames() == 1u);
  // Pool accounting: every slot is either held by the caller or owned by the firmware.
  {
    UINT32 in_flight = 0u;
    for (UINT32 i = 0; i < dev.sessions[0].out_count; ++i) {
      if ((dev.sessions[0].opb_in_flight_mask & (1u << i)) != 0u) in_flight++;
    }
    CHECK(in_flight + runner.held_frames() == dev.sessions[0].out_count);
  }
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);

  // The normal path still works afterwards: the slot is released and the pool rotates.
  runner.ReleaseFrame(f.opb_slot);
  CHECK(runner.held_frames() == 0u);
  RunnerDecodedFrame g;
  memset(&g, 0, sizeof(g));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 101u, 2000u, &g) ==
        kRunnerOk);
  CHECK(g.frame_index == 101u);
  runner.ReleaseFrame(g.opb_slot);
  CHECK(runner.held_frames() == 0u);
  CHECK(runner.frames_decoded() == 2u);
  // Both released slots are back with the firmware, and neither was presented twice.
  CHECK(MockInflightHas(mock, dev.sessions[0].out_bufs[f.opb_slot].iova));
  CHECK(MockInflightHas(mock, dev.sessions[0].out_bufs[g.opb_slot].iova));
  CHECK(LogContains(log, "runner: no FBD(OPB)") == false);

  runner.Close();
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// Poll slices are not timeouts (v151, 4K30 on hardware 9).
//
// DecodeFrame() polls in 10 ms slices, and one 4K30 frame takes 13-14 ms, so the old
// PumpUntil() booked every slice expiry as stats.queue_timeouts: 604 frames reported
// `timeouts=+427` in video.status while playback was perfectly healthy.  A slice expiry
// is now stats.poll_slices; only the whole timeout_ms budget running out increments
// queue_timeouts, exactly once.
// ---------------------------------------------------------------------------
void TestPollSlicesAreNotTimeouts() {
  printf("-- runner: 10 ms slices count as poll_slices, not as queue_timeouts\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerOk);
  CHECK(dev.stats.queue_timeouts == 0u);  // the open sequence waited on real responses
  CHECK(dev.stats.poll_slices == 0u);

  // The FBD lands after 25 ms: slice 1 expires, slice 2 expires, slice 3 finds it.
  mock.mode.fbd_delay_us = 25000u;
  const UINT32 qt_before = dev.stats.queue_timeouts;
  const UINT32 ps_before = dev.stats.poll_slices;
  RunnerDecodedFrame f;
  memset(&f, 0, sizeof(f));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 11u, 2000u, &f) ==
        kRunnerOk);
  CHECK(f.frame_index == 11u);
  CHECK(f.va != nullptr);
  // The whole point: two slice expiries, ZERO timeouts.
  CHECK(dev.stats.queue_timeouts == qt_before);
  CHECK(dev.stats.poll_slices >= ps_before + 2u);
  CHECK(LogContains(log, "runner: no FBD(OPB)") == false);
  runner.ReleaseFrame(f.opb_slot);

  // The real thing: the firmware never returns a picture, so the whole 30 ms budget
  // expires.  That is exactly ONE timeout, however many slices it took.
  mock.mode.fbd_delay_us = 0u;
  mock.mode.drop_frames = 1u;
  const UINT32 qt_real = dev.stats.queue_timeouts;
  const UINT32 ps_real = dev.stats.poll_slices;
  RunnerDecodedFrame g;
  memset(&g, 0, sizeof(g));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 12u, 30u, &g) ==
        kRunnerErrTimeout);
  CHECK(dev.stats.queue_timeouts == qt_real + 1u);
  CHECK(dev.stats.poll_slices >= ps_real + 3u);
  CHECK(LogContains(log, "runner: no FBD(OPB) for frame 12 within 30 ms"));
  mock.mode.drop_frames = 0u;

  runner.Close();
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}


// ---------------------------------------------------------------------------
// v152: zero-copy OPB ("DecodeFrameIntoExternal").
//
// IRIS2 decodes in dynamic buffer mode and never gets SET_BUFFERS(OUTPUT2), so one
// FTB(stream_id 1) may name ANY legal IOVA - including an SMMU mapping of the caller's
// own surface.  What this test pins down:
//   * NOT ONE internal OPB FTB is pre-queued (Open() presents DPBs only);
//   * exactly one FTB(stream_id 1) per frame, carrying the caller's IOVA verbatim;
//   * CacheMaintainRange() runs for the ETB only - never for the OPB, whose CPU VA the
//     runner does not even know;
//   * no internal slot is held or consumed (held_frames() stays 0, the mask stays 0).
// ---------------------------------------------------------------------------
void TestExternalZeroCopyDecode() {
  printf("-- runner: zero-copy OPB -> one external FTB, ETB-only cache maintenance\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);

  CHECK(dev.ExternalOpbMode() == 0);           // opt-in, never inherited
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(dev.ExternalOpbMode() == 1);
  // Declared to the firmware as usual, allocated once.
  CHECK(dev.sessions[0].opb_declared_count == 8u);
  CHECK(dev.sessions[0].out_count == 1u);
  CHECK(dev.sessions[0].out_size == 24576u);
  CHECK(mock.count_opb == 8u);
  CHECK(mock.opb_min == 24576u);
  // Not one internal OPB FTB in the queue: it would swallow the next frame.
  CHECK(mock.ftb_opb == 0u);
  CHECK(mock.ftb_dpb == dev.sessions[0].dpb_count);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  CHECK(runner.opb_count() == 1u);

  const UINT32 ext_iova = 0x91000000u;  // deliberately not in the mock's alloc table
  const UINT32 ftb_before = mock.ftb_opb;
  const UINT32 cm_before = mock.cache_maints;
  const UINT32 frames_before = runner.frames_decoded();

  UINT32 w = 0u, h = 0u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 21u,
                                       ext_iova, dev.sessions[0].out_size, &w, &h) == kRunnerOk);
  CHECK(w == 128u && h == 128u);
  CHECK(runner.frames_decoded() == frames_before + 1u);
  CHECK(runner.held_frames() == 0u);   // nothing to release, nothing stolen
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  // Exactly one FTB(OPB) went out for this frame, and it was the caller's IOVA.
  CHECK(mock.ftb_opb == ftb_before + 1u);
  CHECK(!MockInflightHas(mock, ext_iova));   // the FBD returned it
  CHECK(dev.counters().fbd_packet_buffer == ext_iova);
  CHECK(dev.counters().ext_ftb == 1u);
  // Cache maintenance: ONE call, for the ETB copy, with the input slot's own VA.
  CHECK(mock.cache_maints == cm_before + 1u);
  CHECK(mock.last_cm_bytes == 64u);   // AlignUp32(sizeof access unit 8, 64)
  {
    BOOL is_input = false;
    for (UINT32 i = 0; i < dev.sessions[0].in_count && i < kDevMaxInputBuffers; ++i) {
      if (dev.sessions[0].in_bufs[i].valid != 0u &&
          reinterpret_cast<UINT64>(dev.sessions[0].in_bufs[i].va) == mock.last_cm_va) {
        is_input = true;
      }
    }
    CHECK(is_input);   // never an OPB slot (and never the external surface)
  }
  for (UINT32 i = 0; i < dev.sessions[0].out_count; ++i) {
    if (dev.sessions[0].out_bufs[i].valid == 0u) continue;
    CHECK(reinterpret_cast<UINT64>(dev.sessions[0].out_bufs[i].va) != mock.last_cm_va);
  }
  // A released slot is a no-op here: the session holds nothing.
  runner.ReleaseFrame(0u);
  CHECK(mock.ftb_opb == ftb_before + 1u);

  // A surface smaller than out_size is refused BEFORE anything is presented.
  UINT32 w2 = 7u, h2 = 7u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 22u,
                                       ext_iova, dev.sessions[0].out_size - 1u, &w2, &h2) ==
        kRunnerErrSizeMismatch);
  CHECK(w2 == 0u && h2 == 0u);
  CHECK(mock.ftb_opb == ftb_before + 1u);   // nothing presented
  // A zero IOVA / a null access unit are bad arguments, not a wedge.
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 22u, 0u,
                                       dev.sessions[0].out_size, &w2, &h2) == kRunnerErrBadArg);
  CHECK(runner.DecodeFrameIntoExternal(nullptr, 4u, 22u, ext_iova, dev.sessions[0].out_size, &w2,
                                       &h2) == kRunnerErrBadArg);
  CHECK(mock.ftb_opb == ftb_before + 1u);
  // Second frame, second surface: the pool still has nothing queued.
  const UINT32 ext2 = ext_iova + 0x00200000u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 23u, ext2,
                                       dev.sessions[0].out_size, &w, &h) == kRunnerOk);
  CHECK(mock.ftb_opb == ftb_before + 2u);
  CHECK(dev.counters().fbd_packet_buffer == ext2);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);

  runner.Close();
  // CloseSession()/FreeSessionBuffers() clear the device-side mode.
  CHECK(dev.ExternalOpbMode() == 0);
  CHECK(dev.sessions[0].opb_declared_count == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// v152: the two OPB strategies must not fight over the same queue.
//
// An external session still keeps ONE internal OPB as the copy fallback for a frame that
// cannot go straight into the caller's surface (portrait geometry, a resized sequence).
// The failure this test exists for is subtle and fatal in the field: if that fallback is
// re-queued after the copy, the firmware fills IT for the next frame and the zero-copy
// decode silently lands in the wrong buffer.
// ---------------------------------------------------------------------------
void TestExternalFallbackDoesNotStealTheNextFrame() {
  printf("-- runner: zero-copy -> fallback DecodeFrame -> zero-copy (fallback never "
         "re-queued)\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(mock.ftb_opb == 0u);

  // 1) zero-copy frame into surface A.
  const UINT32 ext_a = 0x92000000u;
  UINT32 w = 0u, h = 0u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 31u, ext_a,
                                       dev.sessions[0].out_size, &w, &h) == kRunnerOk);
  CHECK(mock.ftb_opb == 1u);
  CHECK(dev.counters().fbd_packet_buffer == ext_a);

  // 2) fallback frame: the one internal slot is presented on demand, filled, and held.
  const UINT32 ftb_before_fallback = mock.ftb_opb;
  RunnerDecodedFrame fb;
  memset(&fb, 0, sizeof(fb));
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 32u, 2000u, &fb) ==
        kRunnerOk);
  CHECK(fb.opb_slot == 0u);
  CHECK(fb.y_stride == 128u && fb.y_scanlines == 128u);
  CHECK(mock.ftb_opb == ftb_before_fallback + 1u);   // exactly the fallback slot
  CHECK(runner.held_frames() == 1u);
  CHECK((dev.sessions[0].opb_in_flight_mask & 1u) == 0u);        // its FBD came back

  // 3) releasing it must NOT re-present it.
  const UINT32 ftb_before_release = mock.ftb_opb;
  runner.ReleaseFrame(fb.opb_slot);
  CHECK(runner.held_frames() == 0u);
  CHECK(mock.ftb_opb == ftb_before_release);          // <- the whole point
  CHECK(!MockInflightHas(mock, dev.sessions[0].out_bufs[0].iova));

  // 4) the next zero-copy frame lands in its own surface, not in the fallback slot.
  const UINT32 ext_b = ext_a + 0x00200000u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 33u, ext_b,
                                       dev.sessions[0].out_size, &w, &h) == kRunnerOk);
  CHECK(mock.ftb_opb == ftb_before_release + 1u);     // one FTB: the external one
  CHECK(dev.counters().fbd_packet_buffer == ext_b);
  CHECK(!MockInflightHas(mock, dev.sessions[0].out_bufs[0].iova));
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  CHECK(runner.held_frames() == 0u);
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);

  runner.Close();
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// ---------------------------------------------------------------------------
// v152: SEQ_CHANGED_INSUFFICIENT during a zero-copy wait.
//
// RecomputeOutputSize() starts with FLUSH(OUTPUT), and a flush returns every in-flight
// FTB with a zero-length FBD - including the caller's external one.  The frame is NOT
// lost: the runner re-presents it and keeps waiting inside the same budget.  (A surface
// that no longer fits reports kRunnerErrSizeMismatch instead, so the caller can fall back
// to DecodeFrame() and copy.)
// ---------------------------------------------------------------------------
void TestExternalZeroCopyResubmitsAfterResize() {
  printf("-- runner: SEQ_CHANGED_INSUFFICIENT during a zero-copy wait -> FTB re-presented\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);

  // The firmware asks for a reconfiguration on the first ETB.  Same geometry, so the
  // caller's surface stays big enough - which is exactly the "re-submit and continue"
  // branch (the mismatch branch is covered by the size assertion in the test above).
  mock.mode.resize_at_frame = 0u;
  mock.mode.resize_width = 128u;
  mock.mode.resize_height = 128u;

  const UINT32 insuff_before = dev.stats.seq_changed_insufficient;
  const UINT32 ftb_before = mock.ftb_opb;
  const UINT32 ext_iova = 0x93000000u;
  UINT32 w = 0u, h = 0u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 41u,
                                       ext_iova, dev.sessions[0].out_size, &w, &h) == kRunnerOk);
  CHECK(w == 128u && h == 128u);
  CHECK(dev.stats.seq_changed_insufficient == insuff_before + 1u);
  CHECK(mock.continue_count >= 1u);
  // Two FTBs for one frame: the original and the re-presentation after the flush.
  CHECK(mock.ftb_opb == ftb_before + 2u);
  CHECK(dev.counters().fbd_packet_buffer == ext_iova);
  CHECK(dev.counters().fbd_frames == 1u);
  CHECK(LogContains(log, "runner: ext frame 41"));
  CHECK(LogContains(log, "event: SEQ_CHANGED_INSUFFICIENT"));
  CHECK(runner.held_frames() == 0u);
  CHECK(dev.sessions[0].opb_in_flight_mask == 0u);
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);
  // A normal zero-copy frame still works afterwards.
  const UINT32 ext2 = ext_iova + 0x00200000u;
  CHECK(runner.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 42u, ext2,
                                       dev.sessions[0].out_size, &w, &h) == kRunnerOk);
  CHECK(dev.counters().fbd_packet_buffer == ext2);
  runner.Close();
  CHECK(dev.ExternalOpbMode() == 0);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

void TestErrorPaths() {
  printf("-- runner: error paths (closed, no transport, oversize, SESSION_ERROR)\n");
  // No transport at all: Open() must report it instead of half-booting a session.
  {
    Iris2Device bare;
    bare.Init(nullptr, nullptr, nullptr);
    Iris2SessionRunner runner;
    runner.Init(&bare);
    CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kDevErrNoTransport);
    CHECK(!runner.is_open());
    // A runner with no device is a bad argument, not a crash.
    Iris2SessionRunner unbound;
    unbound.Init(nullptr);
    CHECK(unbound.Open(iris2::codec::kH264, 128u, 128u) == kRunnerErrBadArg);
    RunnerDecodedFrame frame;
    CHECK(unbound.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 0u, 10u, &frame) ==
          kRunnerErrBadArg);
    unbound.Close();
    unbound.ReleaseFrame(0u);
  }

  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);

  // Closed runner: DecodeFrame refuses before submitting anything.
  RunnerDecodedFrame frame;
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 1u, 100u, &frame) ==
        kRunnerErrClosed);
  CHECK(mock.etb_count == 0u);
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerOk);
  // Already open.
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerErrState);

  // An access unit larger than the ETB buffer is refused, never truncated.
  const UINT32 capacity = runner.input_capacity();
  CHECK(runner.DecodeFrame(kMockAccessUnit, capacity + 1u, 2u, 100u, &frame) ==
        kRunnerErrInputTooLarge);
  CHECK(mock.etb_count == 0u);  // nothing reached the firmware
  CHECK(dev.sessions[0].session_state == state::kRunning);
  // Null / zero-length arguments.
  CHECK(runner.DecodeFrame(nullptr, 4u, 3u, 100u, &frame) == kRunnerErrBadArg);
  CHECK(runner.DecodeFrame(kMockAccessUnit, 0u, 3u, 100u, &frame) == kRunnerErrBadArg);
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 3u, 100u, nullptr) ==
        kRunnerErrBadArg);

  // A firmware SESSION_ERROR must abort the decode immediately and unwind cleanly.
  mock.mode.session_error_on_etb = 1u;
  const UINT32 started_us = static_cast<UINT32>(mock.clock_us);
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 4u, 5000u, &frame) ==
        kRunnerErrFirmware);
  CHECK(dev.sessions[0].session_state == state::kError);
  CHECK(LogContains(log, "event: SESSION_ERROR"));
  // Reported inside one poll slice, not after the whole 5 s budget.
  CHECK(static_cast<UINT32>(mock.clock_us) - started_us < 1000000u);
  mock.mode.session_error_on_etb = 0u;
  // A session in kError no longer accepts input.
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 5u, 100u, &frame) ==
        kRunnerErrState);

  // Close() from kError still ends the session, and stays idempotent.
  runner.Close();
  CHECK(!runner.is_open());
  CHECK(dev.sessions[0].session_state == state::kIdle);
  CHECK(dev.sessions[0].sid == 0u);
  CHECK(mock.end_count == 1u);
  runner.Close();
  CHECK(mock.end_count == 1u);
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);

  // The same device can be reused: a second Open() after Close() works.
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u) == kRunnerOk);
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 6u, 2000u, &frame) ==
        kRunnerOk);
  runner.ReleaseFrame(frame.opb_slot);
  runner.Close();
  CHECK(mock.violations == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

// 10. v153 multi-session concurrency & isolation:
//     4 concurrent Iris2SessionRunner instances sharing one Iris2Device (main external-OPB +
//     2 thumbnail external-OPB + 1 internal-OPB), interleaved decodes, isolated SESSION_ERROR on
//     one thumbnail without disturbing the main stream, monotonic sid reuse-immunity on close +
//     reopen, stray sid drop, and capacity cap at SessionCapacity().
VOID TestMultiSessionConcurrencyAndIsolation() {
  printf("-- runner: v153 multi-session concurrency, SESSION_ERROR isolation, stray sid & capacity\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);

  Iris2SessionRunner main_r;
  Iris2SessionRunner thumb1_r;
  Iris2SessionRunner thumb2_r;
  Iris2SessionRunner prev_r;
  main_r.Init(&dev);
  thumb1_r.Init(&dev);
  thumb2_r.Init(&dev);
  prev_r.Init(&dev);

  CHECK(main_r.Open(iris2::codec::kHevc, 128u, 128u, true) == kRunnerOk);
  CHECK(thumb1_r.Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(thumb2_r.Open(iris2::codec::kHevc, 128u, 128u, true) == kRunnerOk);
  CHECK(prev_r.Open(iris2::codec::kH264, 128u, 128u, false) == kRunnerOk);

  CHECK(dev.ActiveSessionCount() == 4u);
  CHECK(dev.PeakSessionCount() == 4u);
  CHECK(dev.running());

  const UINT32 sid_main = main_r.session()->sid;
  const UINT32 sid_t1 = thumb1_r.session()->sid;
  const UINT32 sid_t2 = thumb2_r.session()->sid;
  const UINT32 sid_prev = prev_r.session()->sid;
  CHECK(sid_main != 0u && sid_t1 != 0u && sid_t2 != 0u && sid_prev != 0u);
  CHECK(sid_main != sid_t1 && sid_main != sid_t2 && sid_main != sid_prev);
  CHECK(sid_t1 != sid_t2 && sid_t1 != sid_prev && sid_t2 != sid_prev);

  // Interleaved zero-copy + internal decodes across all 4 sessions.
  UINT32 ext_main = 0x51000000u;
  UINT32 ext_t1 = 0x52000000u;
  UINT32 ext_t2 = 0x53000000u;
  const UINT32 ext_bytes = main_r.session()->out_size;
  UINT32 dw = 0u, dh = 0u;

  CHECK(main_r.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 1u,
                                       ext_main, ext_bytes, &dw, &dh) == kRunnerOk);
  CHECK(thumb1_r.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 11u,
                                         ext_t1, ext_bytes, &dw, &dh) == kRunnerOk);
  RunnerDecodedFrame prev_frame;
  CHECK(prev_r.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 21u, 2000u, &prev_frame) ==
        kRunnerOk);
  CHECK(thumb2_r.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 31u,
                                         ext_t2, ext_bytes, &dw, &dh) == kRunnerOk);
  prev_r.ReleaseFrame(prev_frame.opb_slot);

  CHECK(main_r.frames_decoded() == 1u);
  CHECK(thumb1_r.frames_decoded() == 1u);
  CHECK(thumb2_r.frames_decoded() == 1u);
  CHECK(prev_r.frames_decoded() == 1u);

  // Inject SESSION_ERROR on thumb1 ONLY: thumb1 enters kError, siblings stay kRunning and decode!
  mock.mode.session_error_on_etb = 1u;
  CHECK(thumb1_r.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 12u,
                                         ext_t1, ext_bytes, &dw, &dh) == kRunnerErrFirmware);
  mock.mode.session_error_on_etb = 0u;
  CHECK(thumb1_r.session()->session_state == state::kError);
  CHECK(main_r.session()->session_state == state::kRunning);
  CHECK(thumb2_r.session()->session_state == state::kRunning);
  CHECK(prev_r.session()->session_state == state::kRunning);

  // Main and thumb2 keep decoding cleanly after sibling SESSION_ERROR.
  CHECK(main_r.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 2u,
                                       ext_main, ext_bytes, &dw, &dh) == kRunnerOk);
  CHECK(thumb2_r.DecodeFrameIntoExternal(kMockAccessUnit, sizeof(kMockAccessUnit), 32u,
                                         ext_t2, ext_bytes, &dw, &dh) == kRunnerOk);
  CHECK(main_r.frames_decoded() == 2u);
  CHECK(thumb2_r.frames_decoded() == 2u);

  // Close failed thumb1 -> active drops to 3, reopen gets a fresh monotonic sid != sid_t1.
  thumb1_r.Close();
  CHECK(dev.ActiveSessionCount() == 3u);
  CHECK(dev.FindSessionBySid(sid_t1) == nullptr);

  // Late/stray message targeting the closed sid is cleanly dropped and counted.
  const UINT32 stray_before = dev.stray_sid_msgs;
  MockSendSessionError(&mock, sid_t1, iris2::hfierr::kSessionInvalidParameter);
  CHECK(dev.PollOnce() >= 0);
  CHECK(dev.stray_sid_msgs == stray_before + 1u);
  CHECK(main_r.session()->session_state == state::kRunning);

  // Fill remaining slots up to SessionCapacity() (6), verify 7th is rejected cleanly.
  Iris2SessionRunner extra[4];
  for (UINT32 i = 0; i < 4u; ++i) extra[i].Init(&dev);
  CHECK(extra[0].Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(extra[0].session()->sid != sid_t1);
  CHECK(extra[1].Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(extra[2].Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(dev.ActiveSessionCount() == dev.SessionCapacity());
  CHECK(dev.PeakSessionCount() == dev.SessionCapacity());
  CHECK(extra[3].Open(iris2::codec::kH264, 128u, 128u, true) == kDevErrState);
  CHECK(!extra[3].is_open());

  // Clean teardown of all 6 sessions leaves zero leaks and zero violations.
  extra[2].Close();
  extra[1].Close();
  extra[0].Close();
  prev_r.Close();
  thumb2_r.Close();
  main_r.Close();
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(!dev.running());
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);
}

}  // namespace


// 11. v154 two-phase open.  OpenBegin() stages every session buffer with NO hardware lock
//     and no session slot (nothing mapped, nothing handed to the firmware); OpenFinish()
//     commits the pages.  The failure paths must leak neither a page, nor a descriptor, nor
//     a session slot - and three sessions can be staged before any of them finishes, which
//     is the concurrency v153 hardware exposed as a 0.6-1.05 s stall of the main stream.
VOID TestTwoPhaseOpenAndRollback() {
  printf("-- runner: v154 two-phase open (off-lock staging, commit, rollback, no leaks)\n");
  Mock mock;
  LogCap log;
  LogReset(&log);
  MockInit(&mock, &log);
  HwTransport transport;
  MockTransport(&mock, &transport);
  Iris2Device dev;
  dev.Init(&transport, &MockCaptureLog, &log);
  Iris2SessionRunner runner;
  runner.Init(&dev);
  // Boot first: the shared ucregion is allocated once by Boot() and lives until Shutdown(),
  // so the leak baselines below are taken after it exists.
  CHECK(dev.Boot() == kDevOk);
  const UINT32 alloc_base = mock.alloc_count;

  // --- 1. OpenBegin stages, and nothing else happens -----------------------
  CHECK(runner.OpenBegin(iris2::codec::kHevc, 128u, 128u, true) == kRunnerOk);
  CHECK(mock.prep_allocs > 0u);
  CHECK(mock.prep_bytes > 0u);
  CHECK(mock.prep_commits == 0u);      // no SMMU map yet
  CHECK(mock.prep_aborts == 0u);
  CHECK(runner.session() == nullptr);  // no session slot claimed
  CHECK(!runner.is_open());
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(mock.alloc_count > alloc_base);  // pages live, waiting for the commit
  CHECK(LogContains(log, "stage: prepared"));
  // The staged bytes are the real plan for this geometry, not a token allocation:
  // 2 ETB + 8ish DPB + 1 fallback OPB + 3 internal buffers.
  CHECK(mock.prep_bytes >= 3ull * 1024ull * 1024ull);
  const UINT32 staged_allocs = mock.prep_allocs;
  const UINT32 staged_bytes = static_cast<UINT32>(mock.prep_bytes);
  CHECK(staged_allocs >= 5u);
  // A second OpenBegin is refused and leaves the staged pages alone.
  CHECK(runner.OpenBegin(iris2::codec::kH264, 128u, 128u, true) == kRunnerErrState);
  CHECK(mock.prep_allocs == staged_allocs);

  // --- 2. OpenFinish commits exactly the staged pages ---------------------
  CHECK(runner.OpenFinish() == kRunnerOk);
  CHECK(runner.is_open());
  Iris2Session* sess = runner.session();
  CHECK(sess != nullptr);
  CHECK(mock.prep_commits == staged_allocs);  // one commit per staged buffer
  CHECK(mock.prep_aborts == 0u);              // and none had to be given back
  CHECK(LogContains(log, "commit: "));
  // Every buffer the device reports is a pageable (SG) one with its own IOVA.
  CHECK(sess->in_count == 2u);
  CHECK(sess->in_bufs[0].is_sg == 1u && sess->in_bufs[0].iova != 0u);
  CHECK(sess->in_bufs[1].is_sg == 1u && sess->in_bufs[1].iova != sess->in_bufs[0].iova);
  CHECK(sess->dpb_bufs[0].is_sg == 1u && sess->dpb_bufs[0].iova != 0u);
  CHECK(sess->out_bufs[0].is_sg == 1u && sess->out_bufs[0].iova != 0u);
  CHECK(sess->scratch_buf.iova != 0u);
  CHECK(sess->scratch1_buf.iova != 0u);
  CHECK(sess->persist1_buf.iova != 0u);
  // The staged path reaches the same firmware handshake as the one-call Open().
  CHECK(mock.scratch_registered != 0u);
  CHECK(mock.scratch1_registered != 0u);
  CHECK(mock.violations == 0u);
  // And it decodes: the committed pages are the ones the firmware writes into.
  RunnerDecodedFrame frame;
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 0u, 2000u, &frame) ==
        kRunnerOk);
  CHECK(frame.va != nullptr);
  runner.ReleaseFrame(frame.opb_slot);
  runner.Close();
  CHECK(!runner.is_open());
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(mock.alloc_count == alloc_base);  // every page back

  // --- 3. OpenBegin without OpenFinish: Close() aborts every staged page ----
  const UINT32 alloc_base2 = mock.alloc_count;
  const UINT32 aborts_before = mock.prep_aborts;
  CHECK(runner.OpenBegin(iris2::codec::kH264, 128u, 128u, false) == kRunnerOk);
  const UINT32 outstanding =
      mock.prep_allocs - mock.prep_commits - mock.prep_aborts;
  CHECK(outstanding > 0u);
  CHECK(mock.prep_commits == staged_allocs);  // still nothing mapped
  runner.Close();
  CHECK(mock.prep_aborts == aborts_before + outstanding);
  CHECK(mock.alloc_count == alloc_base2);
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(runner.session() == nullptr);

  // --- 4. SMMU failure half way through the commit ------------------------
  const UINT32 alloc_base3 = mock.alloc_count;
  mock.mode.fail_commit_at = 4u;  // the 4th MapScatter fails
  CHECK(runner.OpenBegin(iris2::codec::kHevc, 128u, 128u, true) == kRunnerOk);
  const INT32 frc = runner.OpenFinish();
  mock.mode.fail_commit_at = 0u;
  CHECK(frc != kRunnerOk);
  CHECK(!runner.is_open());
  CHECK(runner.session() == nullptr);
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(dev.sessions[0].in_use == 0u);
  CHECK(dev.sessions[0].sid == 0u);
  CHECK(mock.alloc_count == alloc_base3);  // mapped ones unmapped, staged ones aborted
  // Every prep this test ever made ended in exactly one commit or one abort.
  CHECK(mock.prep_allocs == mock.prep_commits + mock.prep_aborts);
  CHECK(LogContains(log, "unmapping everything that landed"));
  // The device is still usable after that failure.
  CHECK(runner.Open(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(runner.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 1u, 2000u, &frame) ==
        kRunnerOk);
  runner.ReleaseFrame(frame.opb_slot);
  runner.Close();
  CHECK(mock.alloc_count == alloc_base3);

  // --- 5. Three sessions staged together, then committed together ----------
  Iris2SessionRunner a;
  Iris2SessionRunner b;
  Iris2SessionRunner c;
  a.Init(&dev);
  b.Init(&dev);
  c.Init(&dev);
  const UINT32 alloc_base4 = mock.alloc_count;
  const UINT32 commits_before = mock.prep_commits;
  CHECK(a.OpenBegin(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(c.OpenBegin(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(b.OpenBegin(iris2::codec::kHevc, 128u, 128u, false) == kRunnerOk);
  CHECK(mock.prep_commits == commits_before);  // the three slow halves never mapped
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(a.OpenFinish() == kRunnerOk);
  CHECK(c.OpenFinish() == kRunnerOk);
  // b last: this mock clears its device-wide OPB queue in SESSION_INIT, so the session that
  // is going to decode must be the most recently initialised one (the real firmware keeps
  // per-session queues; this is a mock limitation, not driver behaviour).
  CHECK(b.OpenFinish() == kRunnerOk);
  CHECK(dev.ActiveSessionCount() == 3u);
  Iris2Session* sa = a.session();
  Iris2Session* sb = b.session();
  Iris2Session* sc = c.session();
  CHECK(sa != nullptr && sb != nullptr && sc != nullptr);
  CHECK(sa != sb && sa != sc && sb != sc);
  CHECK(sa->sid != 0u && sb->sid != 0u && sc->sid != 0u);
  CHECK(sa->sid != sb->sid && sa->sid != sc->sid && sb->sid != sc->sid);
  // No IOVA is shared between sessions (every buffer came from its own commit).
  CHECK(sa->scratch_buf.iova != sb->scratch_buf.iova);
  CHECK(sa->dpb_bufs[0].iova != sc->dpb_bufs[0].iova);
  CHECK(sb->out_bufs[0].iova != sc->out_bufs[0].iova);
  CHECK(mock.violations == 0u);
  CHECK(mock.dup_ftb == 0u);
  // b is the internal-OPB session of the three: it decodes through the classic OPB slot
  // handshake, which proves the pages committed by OpenFinish() are the live ones.  (The
  // external zero-copy decode path is covered by the v152/v153 cases above.)
  CHECK(b.DecodeFrame(kMockAccessUnit, sizeof(kMockAccessUnit), 0u, 2000u, &frame) == kRunnerOk);
  CHECK(frame.va != nullptr);
  b.ReleaseFrame(frame.opb_slot);
  CHECK(b.frames_decoded() == 1u);
  a.Close();
  b.Close();
  c.Close();
  CHECK(dev.ActiveSessionCount() == 0u);
  CHECK(mock.alloc_count == alloc_base4);
  CHECK(mock.prep_allocs == mock.prep_commits + mock.prep_aborts);
  CHECK(dev.Shutdown() == kDevOk);
  MockFree(&mock);

  // --- 6. A transport without the split API keeps the v153 single-shot path -
  Mock legacy;
  LogCap log2;
  LogReset(&log2);
  MockInit(&legacy, &log2);
  HwTransport plain;
  MockTransport(&legacy, &plain);
  plain.mem_prep_sg = nullptr;
  plain.mem_commit_sg = nullptr;
  plain.mem_abort_sg = nullptr;
  Iris2Device dev2;
  dev2.Init(&plain, &MockCaptureLog, &log2);
  Iris2SessionRunner r2;
  r2.Init(&dev2);
  CHECK(dev2.CanStageSessionBuffers() == false);
  CHECK(r2.OpenBegin(iris2::codec::kH264, 128u, 128u, true) == kRunnerOk);
  CHECK(legacy.prep_allocs == 0u);  // nothing could be staged
  CHECK(r2.OpenFinish() == kRunnerOk);
  CHECK(legacy.sg_allocs > 0u);     // came from the one-call mem_alloc_sg instead
  CHECK(r2.session() != nullptr);
  CHECK(r2.session()->in_bufs[0].is_sg == 1u);
  CHECK(r2.session()->scratch_buf.iova != 0u);
  r2.Close();
  CHECK(legacy.alloc_count == 1u);  // only the shared ucregion is still alive
  CHECK(dev2.Shutdown() == kDevOk);
  CHECK(legacy.alloc_count == 0u);  // ... and Shutdown() gives that back too
  MockFree(&legacy);
  (VOID)staged_bytes;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0u);
  printf("test_iris2_session_runner: Iris2SessionRunner (dynamic IRIS2 decode session)\n");
  TestLazyBootDecodeReleaseFlushClose();
  TestHeldFrameDroppedByResize();
  TestDimensionsAndCodecs();
  TestLateFbdIsReturnedAndWaitContinues();
  TestPollSlicesAreNotTimeouts();
  TestExternalZeroCopyDecode();
  TestExternalFallbackDoesNotStealTheNextFrame();
  TestExternalZeroCopyResubmitsAfterResize();
  TestErrorPaths();
  TestMultiSessionConcurrencyAndIsolation();
  TestTwoPhaseOpenAndRollback();

  printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("FAILED\n");
    return 1;
  }
  printf("PASS\n");
  return 0;
}
