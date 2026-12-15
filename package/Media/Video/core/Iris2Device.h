// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Device.h - SM8250-AC ("dagu", VPU_VERSION_IRIS2) video core bring-up and
 * decode session driver, hardware half.
 *
 * WHAT THIS OWNS
 * --------------
 *   vidc@aa00000 MMIO window          through a HwTransport vtable, never directly
 *   ucregion (QTBL + 3 queues + SFR)  one 1 MiB-aligned, 3 MiB, SMMU-mapped block
 *   GIC INTID 206 (SPI 174)           with a timed poll fallback for M1 bring-up
 *   the HFI 4xx/OX boot handshake     SYS_INIT + SYS_IMAGE_VERSION
 *   the decode session state machine  open -> configure -> load -> start -> EOS
 *
 * WHY A TRANSPORT VTABLE
 * ----------------------
 * Every side effect (MMIO, SMMU map, PAS boot, DMA allocation, IRQ attach) goes through
 * one POD function-pointer table.  Three things fall out of that:
 *
 *   1. `tests/test_iris2_session.cpp` runs *this exact code* against a mock IRIS2
 *      firmware and never links Iris2Power.cpp / Iris2Smmu.cpp / Iris2Pas.cpp, which
 *      is what makes the boot sequence and the session state machine testable on a
 *      Mac before the hardware is available.
 *   2. The sibling agents' Iris2Power/Iris2Pas/Iris2Smmu classes are wired in exactly
 *      one place (BuildKernelTransport() in the .cpp), so the register sequence below
 *      cannot drift between "the thing under test" and "the thing that boots".
 *   3. The ISR can be attached lazily: `irq_attach` is allowed to be null, in which
 *      case every wait does the timed poll, which is how M1 gets SYS_INIT through
 *      before the GIC path is trusted.
 *
 * STATE MACHINE
 * -------------
 *   idle -> (Boot) -> booted -> (OpenSession) -> opened -> (ConfigureDecode) ->
 *   configured -> (PrepareBuffers) -> buffered -> (LoadResources) -> loaded ->
 *   (Start) -> running -> (Flush/Stop/ReleaseResources/CloseSession) -> ...
 *
 * Every transition is one HFI command plus one response wait, and a transition is
 * only taken when the firmware acknowledged it.
 *
 * SPLIT-MODE DECODE (the reason there are two output ports)
 * --------------------------------------------------------
 *   dpb_bufs[i] -> HFI_BUFFER_OUTPUT  (stream_id 0, NV12_UBWC, DPB, never read back)
 *   out_bufs[i] -> HFI_BUFFER_OUTPUT2 (stream_id 1, linear NV12, OPB, the decoded frame)
 * Both ports are presented with FTBs before LOAD_RESOURCES and neither is ever sent
 * through SET_BUFFERS: IRIS2 runs dynamic buffer mode.  A SEQ_CHANGED is answered with
 * HFI_CMD_SESSION_CONTINUE; only INSUFFICIENT_RESOURCES additionally recomputes the
 * VENUS geometry, re-sends the property set, replaces the buffers that shrank and
 * re-presents the FTBs - still without a FLUSH and without SET_BUFFERS on DPB/OPB.
 *
 * EXTERNAL (ZERO-COPY) OPB
 * ------------------------
 * IRIS2 decodes in dynamic buffer mode and never receives SET_BUFFERS(OUTPUT2), so a
 * single FTB(stream_id 1) may name ANY legal IOVA - including an SMMU mapping of foreign
 * physical pages.  SetExternalOpbMode(true) makes that the normal path:
 *   - ConfigureDecode() still DECLARES opb_declared_count buffers and
 *     VENUS_BUFFER_SIZE(NV12_128) to the firmware, but only out_bufs[0] is allocated;
 *   - SubmitAllOutputs()/RecomputeOutputSize() pre-present DPB FTBs only, so no internal
 *     OPB sits in the queue competing with the next zero-copy frame;
 *   - SubmitExternalOutput() presents the caller's IOVA per frame and the FBD is matched
 *     on packet_buffer.  out_bufs[0] stays behind as a copy fallback for a frame whose
 *     geometry cannot be decoded straight into the caller's surface.
 * The default stays false, so RunH264SelfTest() and `video.selftest` are byte-for-byte
 * unchanged.
 *
 * LAYOUT OF THE SHARED REGION (mirrors hfi_common.c:__interface_queues_init)
 * -------------------------------------------------------------------------
 *   +0x000000  HfiQueueTableHeader + 3 x HfiQueueHeader + 3 x 800 KiB rings
 *   +0x258000  SFR (4 KiB): [u32 bufSize][char text...]  - firmware fault dump
 *   +0x259000  QDSS (4 KiB): written as MMAP_ADDR when HFI debug mode == QDSS
 *   ...        rest of the 3 MiB unused (the vendor kernel allocates the same slack)
 *
 * The base is 1 MiB aligned on purpose: CTRL_STATUS[7:1] == 0x4 ("invalid setting for
 * UC_REGION") is produced by an unaligned or undersized region, not by queue content.
 *
 * Freestanding C++17: package/common/types.h only (UINT8..UINT64, INT32, BOOL, VOID,
 * CHAR8), no STL, no exceptions, no RTTI, no
 * user-declared constructors - so a file-scope instance contributes no
 * _GLOBAL__sub_I_ / __mod_init_func entry to the kext.
 */
#ifndef DAGU_VIDEO_IRIS2DEVICE_H
#define DAGU_VIDEO_IRIS2DEVICE_H

#include "types.h"

#include "Iris2HfiPacket.h"
#include "Iris2HfiQueue.h"
#include "Iris2HfiTypes.h"
#include "Iris2Regs.h"
/* For Iris2ClockSnapshot and the OPP entry shape the `video.opp` command prints. The header
 * is freestanding (types.h + Iris2Regs.h only), so including it costs the host test nothing;
 * the *class* is still only linked in the kernel transport (Iris2Power.cpp). */
#include "Iris2Power.h"

namespace dagu_video {

// ---------------------------------------------------------------------------
// Status codes.  Negative, disjoint from iris2::kHfiErr* so a caller can tell "the
// ring was full" (M0 layer) from "the firmware never answered" (this layer).
// ---------------------------------------------------------------------------
constexpr INT32 kDevOk = 0;
constexpr INT32 kDevErrNotReady = -20;    // Boot() has not completed
constexpr INT32 kDevErrNoTransport = -21; // no HwTransport installed
constexpr INT32 kDevErrNoMemory = -22;    // DMA allocation failed
constexpr INT32 kDevErrTimeout = -23;     // bounded wait expired
constexpr INT32 kDevErrState = -24;       // wrong state for this transition
constexpr INT32 kDevErrFirmware = -25;    // FW answered with an error / error status
constexpr INT32 kDevErrHw = -26;          // a transport hook failed
constexpr INT32 kDevErrNoFirmware = -27;  // PAS image absent (the M1 blocker)
constexpr INT32 kDevErrBadArg = -28;      // null / zero / out of range
constexpr INT32 kDevErrNoSpace = -29;     // caller buffer too small

// ---------------------------------------------------------------------------
// Log sink.  The kernel half formats one line and hands it to IOLog with the
// "DAGU-VIDEO: " prefix already in the string; the host half hands it to whatever the
// test installed, so the exact bytes the kernel would print are assertable.
// ---------------------------------------------------------------------------
typedef void (*LogFn)(VOID* ctx, const char* line);

// ---------------------------------------------------------------------------
// Hardware transport.  Null hooks are legal and degrade gracefully:
//   read32/write32      required for anything to happen at all
//   power_on            optional (a run where the sibling already powered up)
//   smmu_init/map/unmap optional (bypass mode: map returns pa as the iova)
//   smmu_diag           optional (SMMU fault registers on SYS_ERROR)
//   pas_has_firmware    optional (treated as "yes" when absent)
//   mem_alloc/mem_free  required for Boot(): the ucregion has to be DMA-visible
//   irq_attach          optional -> timed poll fallback
//   udelay/now_us       optional -> no delays / no timing
// ---------------------------------------------------------------------------
struct HwTransport {
  VOID* ctx;
  UINT32 (*read32)(VOID* ctx, UINT32 offset);
  VOID (*write32)(VOID* ctx, UINT32 offset, UINT32 value);
  INT32 (*power_on)(VOID* ctx);
  INT32 (*power_off)(VOID* ctx);
  INT32 (*smmu_init)(VOID* ctx, BOOL bypass);
  INT32 (*smmu_map)(VOID* ctx, UINT64 pa, UINT32 size, UINT32* out_iova);
  VOID (*smmu_unmap)(VOID* ctx, UINT32 iova, UINT32 size);
  INT32 (*smmu_teardown)(VOID* ctx);
  // Optional: populate 12 UINT32 words with SMMU fault registers on SYS_ERROR:
  // [0]=cb_fsr [1]=cb_far_lo [2]=cb_far_hi [3]=cb_fsynr0 [4]=cb_sctlr [5]=cb_actlr
  // [6]=gr0_gfsr [7]=gr0_gfsynr0 [8]=gr0_gfsynr1 [9]=gr0_gfsynr2 [10]=smr [11]=s2cr.
  // Returns true if valid.
  BOOL (*smmu_diag)(VOID* ctx, UINT32* out_words, UINT32 count);
  BOOL (*pas_has_firmware)(VOID* ctx);
  INT32 (*pas_load)(VOID* ctx, UINT64 pa, UINT32 size, UINT32* out_loaded);
  INT32 (*mem_alloc)(VOID* ctx, UINT32 bytes, UINT32 align, VOID** out_va,
                       UINT64* out_dma);
  VOID (*mem_free)(VOID* ctx, VOID* va, UINT32 bytes);
  // Optional scatter-gather pageable allocation for session buffers (1080p/4K): the
  // pages need not be physically contiguous, so the driver maps them page by page
  // through Iris2Smmu::MapScatter and hands the firmware one IOVA range.  A null hook
  // is legal - the caller falls back to mem_alloc/smmu_map (contiguous) exactly as
  // before, which is what the host tests and SMMU bypass mode do.
  INT32 (*mem_alloc_sg)(VOID* ctx, UINT32 bytes, VOID** out_va, UINT32* out_iova);
  VOID (*mem_free_sg)(VOID* ctx, VOID* va, UINT32 iova, UINT32 bytes);
  // v154: the SAME pageable allocation, split in two where the global hardware lock sits.
  // v153 hardware timing put 680-1038 ms of a new 4K session inside mem_alloc_sg while
  // the one `g_hw_lock` was held, stalling the running main stream for up to 1.05 s.  All
  // of that time is per-buffer OS work that touches neither Iris2Smmu nor the HFI queues:
  //   prep    pageable IOBufferMemoryDescriptor + prepare + zero-fill + CPU cache clean +
  //           per-page PA extraction.  Safe - and intended - to call WITHOUT the lock.
  //   commit  Iris2Smmu::MapScatter(PA list) + registering the DMA slot.  Writes the one
  //           SMMU page table and the one slot table, so it MUST run under the same lock
  //           as the HFI path.  Microseconds to about a millisecond for 12-76 MiB.
  //   abort   release a prep that was never committed (a later allocation failed).
  // All three are optional: if any is null the driver keeps its single-call mem_alloc_sg
  // path, which is what a host mock that only installs mem_alloc_sg gets.
  INT32 (*mem_prep_sg)(VOID* ctx, UINT32 bytes, VOID** out_prep);
  INT32 (*mem_commit_sg)(VOID* ctx, VOID* prep, VOID** out_va, UINT32* out_iova);
  VOID (*mem_abort_sg)(VOID* ctx, VOID* prep);
  // Optional: clean+invalidate the CPU cache for a pageable buffer so the CPU never
  // holds dirty/stale lines over memory the firmware DMAs into (or reads from).
  VOID (*cache_maint)(VOID* ctx, VOID* va, UINT32 bytes);
  // Optional external-surface hooks (zero-copy OPB, `video.surface` / AppleD5500).  All
  // three default to nullptr and every caller treats null as "this transport cannot map
  // foreign pages", so the host mocks and the SMMU-bypass path are unaffected.
  //   map_ext_pages   map `page_count` 4 KiB pages (PAs, in order) into ONE contiguous
  //                   IOVA window; the firmware only ever sees that IOVA.
  //   unmap_ext_pages release that window (page_count * 4096 bytes).
  //   dummy_page_pa   PA of one permanent 4 KiB page the driver may point a
  //                   firmware-borrowed plane at when it has nothing to hand over.
  INT32 (*map_ext_pages)(VOID* ctx, const UINT64* page_pas, UINT32 page_count,
                         UINT32* out_iova);
  VOID (*unmap_ext_pages)(VOID* ctx, UINT32 iova, UINT32 page_count);
  UINT64 (*dummy_page_pa)(VOID* ctx);
  INT32 (*irq_attach)(VOID* ctx, UINT32 intid, void (*isr)(VOID*), VOID* isr_ctx);
  INT32 (*irq_mask)(VOID* ctx, UINT32 intid, BOOL masked);
  VOID (*udelay)(VOID* ctx, UINT32 us);
  UINT64 (*now_us)(VOID* ctx);
  // Optional OPP hooks (Iris2Power::SetOppLevel / ReadClockSnapshot). Null on a host mock
  // that does not install them and in a kernel build without the sibling headers; every
  // caller treats null as "no OPP control on this build" instead of failing.
  INT32 (*set_opp)(VOID* ctx, UINT32 level);
  BOOL (*read_clock_snapshot)(VOID* ctx, Iris2Power::Iris2ClockSnapshot* out);
};

// One DMA allocation: host VA, device address handed to the firmware, size, and the
// IOVA the SMMU returned (equal to `dma` in bypass mode).
struct DmaBuffer {
  VOID* va;
  UINT64 dma;      // physical base; 0 for a scatter-gather (pageable) buffer
  UINT32 iova;
  UINT32 size;
  UINT32 valid;
  UINT32 is_sg;    // 0 = contiguous AllocDma, 1 = pageable AllocSessionDma
};

// Buffer requirement as the firmware reports it (HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS).
struct BufferReq {
  UINT32 valid;
  UINT32 buffer_type;
  UINT32 size;
  UINT32 region_size;
  UINT32 count_min;
  UINT32 count_min_host;
  UINT32 count_actual;
  UINT32 alignment;
};

// Everything the CDC commands print.  Plain counters, no dynamic state.
struct DeviceStats {
  UINT32 irq_attached;
  UINT32 irq_count;
  UINT32 irq_ack;
  UINT32 irq_spurious;
  UINT32 irq_watchdog;
  UINT32 irq_intid;
  UINT32 cmd_sent;
  UINT32 msg_read;
  UINT32 dbg_read;
  UINT32 queue_timeouts;
  // PumpUntil() slices that expired while the caller owned the budget (the session
  // runner's 10 ms slices).  Counted SEPARATELY from queue_timeouts so `timeouts=` in
  // video.status stays "a wait really ran out", not "a 4K frame took 13 ms".
  UINT32 poll_slices;
  UINT32 sys_init_done;
  UINT32 sys_init_error;
  UINT32 session_init_done;
  UINT32 session_error;
  UINT32 sys_error;
  UINT32 ebd;
  UINT32 fbd;
  // Per-session log-gate counters.  Gating the "first frames" lines on the lifetime
  // counters above printed nothing for session 2+ (they only ever grow), and gating EBD
  // on `flags != 0` printed one line per HEVC frame on silicon (flags=0x1 on every EBD).
  // OpenSession()/FreeSessionBuffers() zero these so each session logs its own first 4.
  UINT32 ebd_logged;
  UINT32 fbd_logged;
  UINT32 seq_changed;
  UINT32 seq_changed_insufficient;
  UINT32 last_error;       // last HFI error_type seen, 0 when clean
  UINT32 ctrl_status_boot; // CTRL_STATUS right after the boot poll
  UINT32 ctrl_status_error;
  UINT32 boot_ms;
  UINT32 sys_init_ms;
  UINT32 fbd_width;
  UINT32 fbd_height;
  UINT32 fbd_flags;
  UINT32 fbd_filled;
  UINT32 fbd_picture_type;
  UINT32 fbd_timestamp_lo;
  UINT32 fbd_packet_buffer;
  UINT32 fbd_frames;
  UINT32 fbd_dpb;       // FBDs on stream_id 0 (DPB/UBWC), not decode output
  // External (zero-copy) OPB FTBs handed to the firmware by SubmitExternalOutput().
  // Their FBDs carry the caller's IOVA in packet_buffer, so they move fbd_frames but
  // never touch opb_in_flight_mask - there is no internal slot to give back.
  UINT32 ext_ftb;
};

// Per-response acknowledgement counters.  Every state transition waits on one of
// these to move, so "did the firmware answer" and "what did it say" stay two
// independent facts: `acks.*` counts arrivals, `stats.last_error` carries the verdict.
struct DevAcks {
  UINT32 sys_init;      // HFI_MSG_SYS_INIT_DONE
  UINT32 sys_property;  // HFI_MSG_SYS_PROPERTY_INFO (image version)
  UINT32 session_init;  // HFI_MSG_SYS_SESSION_INIT_DONE
  UINT32 load;          // HFI_MSG_SESSION_LOAD_RESOURCES_DONE
  UINT32 start;         // HFI_MSG_SESSION_START_DONE
  UINT32 stop;          // HFI_MSG_SESSION_STOP_DONE
  UINT32 flush;         // HFI_MSG_SESSION_FLUSH_DONE
  UINT32 release_buffers;  // HFI_MSG_SESSION_RELEASE_BUFFERS_DONE
  UINT32 release;       // HFI_MSG_SESSION_RELEASE_RESOURCES_DONE
  UINT32 session_end;   // HFI_MSG_SYS_SESSION_END_DONE
  UINT32 property;      // HFI_MSG_SESSION_PROPERTY_INFO
};

// Session states.  Plain u32 constants so a switch/`==` needs no casts.
namespace state {
constexpr UINT32 kIdle = 0;      // no session
constexpr UINT32 kOpened = 1;    // SYS_SESSION_INIT acknowledged
constexpr UINT32 kConfigured = 2;  // properties sent
constexpr UINT32 kBuffered = 3;  // input+output SET_BUFFERS acknowledged
constexpr UINT32 kLoaded = 4;    // LOAD_RESOURCES acknowledged
constexpr UINT32 kRunning = 5;   // START acknowledged
constexpr UINT32 kError = 6;     // terminal until CloseSession
}  // namespace state

// Limits.  The output count comes from the firmware but is capped so the fixed
// arrays below are enough; a firmware that asks for more is clamped and logged.
constexpr UINT32 kDevMaxInputBuffers = 4;
// 24, not 16: real SM8250-AC firmware asks for fw_min_cnt = 18 DPB buffers on a
// 128x128 session (v134 hardware log).  A clamp below the demand turns the next
// SEQ_CHANGED_INSUFFICIENT into an Err_Fatal, so leave headroom; the ownership
// bitmasks are UINT32 and still address every slot.
constexpr UINT32 kDevMaxOutputBuffers = 24;
// v153: concurrent hardware decode sessions sharing one HFI queue table, one IRQ, one SMMU bank
// and one OPP domain. Photos opens 1 main 4K stream + 2-3 concurrent thumbnails/previews; 6 leaves
// headroom while keeping the whole session table ~12 KiB of zero-init .bss (no static ctors).
constexpr UINT32 kDevMaxSessions = 6;
constexpr UINT32 kDevUcRegionAlign = 1024u * 1024u;
constexpr UINT32 kDevSfrBytes = iris2::kSfrSize;
constexpr UINT32 kDevQdssBytes = iris2::kQdssSize;
constexpr UINT32 kDevIntid = 32u + iris2::regs::kIrqSpiId;  // GIC INTID 206

/*
 * M5.0 Wave 2: the encoder session, in the SAME sessions[] table as the decoder.
 *
 * Everything below is pure arithmetic or plain POD so the encoder adds no constructor,
 * no allocation policy and no second state machine: OpenEncodeSession/ConfigureEncode/
 * PrepareEncodeBuffers/LoadResources/Start/Stop/ReleaseResources/CloseSession are the
 * decoder's own transitions with encoder-specific property sets and buffer types.
 */

// One encoder FILL_BUFFER_DONE, queued per session.
//
// A single PollOnce() drain can dispatch SEVERAL FBDs (the firmware answers a frame with
// a separate CODECCONFIG buffer plus the IDR, and both can be in the MSGQ at once).  A
// "last FBD wins" pair of fields would silently drop the first one, so the encoder keeps
// an ordered ring: Dispatch() pushes, EncodeFrameOn() pops in wire order, and the output
// buffer is NOT re-presented until its entry has been consumed (otherwise the firmware
// could overwrite the bitstream before the CPU reads it).
struct EncFbd {
  UINT32 out_slot;
  UINT32 offset;
  UINT32 filled;
  UINT32 flags;
  UINT32 picture_type;
  UINT32 timestamp_lo;
  UINT32 input_tag;
  UINT32 output_tag;
};

// 8 entries: one frame's FBDs is 1, or 2 for a split CODECCONFIG, so 8 leaves room for a
// burst of P frames answered from one poll.
constexpr UINT32 kEncFbdQueueLen = 8u;

// One encode session's configuration.  No member initialisers (aggregate, .bss); the
// defaults live in DefaultEncodeConfig() and are re-applied by ConfigureEncode() for any
// field the caller left 0, so a zeroed struct never means "fps 0".
struct EncodeConfig {
  UINT32 codec;           // iris2::codec::kH264 / kHevc
  UINT32 width;
  UINT32 height;
  UINT32 fps;             // default 30
  UINT32 bitrate;         // bits/s; default 500000 @128x128, 4000000 @1080p
  UINT32 rate_control;    // iris2::ratecontrol::*; default kCbrCfr (0x01000005)
  UINT32 idr_period;      // default 1  (msm_venc.c:2287 always sends 1)
  UINT32 pframes;         // default 29 (GOP_SIZE for 30 fps)
  // H.264 profile (iris2::h264profile::kBaseline / kMain / kHigh). 0 = the default (kMain).
  // VtParavirtService fills this from the guest's `eset ProfileLevel`; ignored for HEVC.
  UINT32 h264_profile;
  UINT32 bframes;         // default 0
  UINT32 prepend_sps_pps; // default 1  -> VENC_SYNC_FRAME_SEQUENCE_HEADER
  // 0 = the kona arm64 default geometry (512/512/512/256 -> in_size 393216 @128x128,
  // 4718592 @1080p); 1 = the NV12_128 alternative (128/32/128/16 -> 24576 / 3133440).
  // This is the one hardware open question in the spec, so it stays a switch.
  UINT32 use_stride_128;
};

// Everything ConfigureEncode() tells the firmware and PrepareEncodeBuffers() allocates.
// Pure function of (codec, width, height, geometry, rate control) - no device state.
struct EncodeSessionPlan {
  UINT32 in_count;        // 4 (MIN_INPUT_BUFFERS)
  UINT32 in_size;         // linear NV12, 4096-aligned
  UINT32 in_stride;       // 512 or 128 geometry
  UINT32 in_scanlines;
  UINT32 in_y_bytes;      // UV plane offset inside the input buffer
  UINT32 in_uv_scanlines;
  UINT32 out_count;       // 4 (MIN_ENC_OUTPUT_BUFFERS)
  UINT32 out_size;        // ComputeEncodeOutputFrameSize(), 4096-aligned
  UINT32 scratch_size;    // HFI_BUFFER_COMMON_INTERNAL_SCRATCH   (0x6)
  UINT32 scratch1_size;   // HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1 (0x7)
  UINT32 scratch2_size;   // HFI_BUFFER_COMMON_INTERNAL_SCRATCH_2 (0x8)
  UINT32 persist_size;    // HFI_BUFFER_INTERNAL_PERSIST           (0x4) = 102400
  UINT32 work_mode;       // 1 (CBR/CBR_VFR/RC_OFF) or 2 (VBR/MBR/CQ)
};

// Fill `out` with the documented defaults for (codec, width, height).  A null out or a
// zero dimension leaves the struct zeroed.
VOID DefaultEncodeConfig(UINT32 codec, UINT32 width, UINT32 height, EncodeConfig* out);

// The default rate for a resolution when the caller passes bitrate == 0:
// <=128x128 -> 500 kbit/s, <=640x480 -> 1 Mbit/s, <=1280x720 -> 2 Mbit/s, else 4 Mbit/s.
UINT32 DefaultEncodeBitrate(UINT32 width, UINT32 height);

// One encoded frame handed back by EncodeFrame().  `data` points INTO out_bufs[out_slot]
// at `offset` and is only valid until EncodeFrame() re-presents that FTB to the firmware
// (which it does before returning), so a caller that wants to keep the bitstream must
// copy it out first - which is exactly what EncodeFrame(s out_bs) does.
struct EncodedFrameInfo {
  UINT32 filled_len;
  UINT32 offset;
  UINT32 flags;
  UINT32 picture_type;
  UINT32 timestamp_lo;
  UINT32 input_tag;
  UINT32 output_tag;
  UINT32 out_slot;
  const UINT8* data;
};

/*
 * Per-session hardware state (v153). Deliberately a trivial POD aggregate (no constructor, no
 * member initialisers, no virtuals) so an inline array inside Iris2Device lives in .bss with zero
 * static-constructor entries. Every HFI response carrying a session_id routes exclusively to the
 * Iris2Session whose `sid` matches; sibling sessions never cross-talk on acks, ownership bitmasks,
 * sequence changes, or SESSION_ERROR.
 */
struct Iris2Session {
  UINT32 in_use;
  UINT32 sid;
  UINT32 session_state;
  UINT32 codec;
  UINT32 width;
  UINT32 height;
  UINT32 frame_width;    // after a sequence change
  UINT32 frame_height;
  UINT32 colour_format;
  UINT32 output_order;
  UINT32 frame_rate;
  BufferReq req_input;
  BufferReq req_output;
  BufferReq req_output2;
  UINT32 input_size_hint;
  DmaBuffer in_bufs[kDevMaxInputBuffers];
  // Split-mode decode: kona presents BOTH ports before LOAD_RESOURCES.
  //   dpb_bufs -> HFI_BUFFER_OUTPUT  (stream_id 0, NV12_UBWC, DPB)
  //   out_bufs -> HFI_BUFFER_OUTPUT2 (stream_id 1, linear NV12, OPB)
  DmaBuffer dpb_bufs[kDevMaxOutputBuffers];
  DmaBuffer out_bufs[kDevMaxOutputBuffers];
  DmaBuffer scratch_buf;    // HFI_BUFFER_COMMON_INTERNAL_SCRATCH (6)
  DmaBuffer scratch1_buf;   // HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1 (7)
  DmaBuffer persist1_buf;   // HFI_BUFFER_INTERNAL_PERSIST_1 (5)
  UINT32 in_count;
  UINT32 out_count;
  UINT32 opb_declared_count;
  UINT32 external_opb_mode;  // 1 = caller supplies the OPB IOVA per frame
  UINT32 out_size;
  UINT32 out_stride;
  UINT32 out_scanlines;      // VENUS_Y_SCANLINES(NV12_128,h) = ALIGN(h,32)
  UINT32 out_y_bytes;        // y_stride * y_scanlines: the UV plane starts here
  UINT32 dpb_count;
  UINT32 dpb_size;
  UINT32 in_next;
  UINT32 out_next;
  UINT32 in_in_flight_mask;  // in_bufs[i]
  UINT32 in_busy_logged;     // throttles the "every input slot is busy" warning
  UINT32 in_submit_total;    // ETBs accepted since OpenSession(); drives the ETB log gate
  UINT32 seq_fw_min_cnt;
  UINT32 seq_dpb_count;
  UINT32 seq_profile;
  UINT32 seq_level;
  UINT32 dpb_in_flight_mask;  // dpb_bufs[i]
  UINT32 opb_in_flight_mask;  // out_bufs[i]
  UINT32 seq_continue;        // set by SUFFICIENT SEQ_CHANGED, answered after MSGQ drain
  UINT32 seq_resize;          // set by INSUFFICIENT SEQ_CHANGED, handled after MSGQ drain
  DevAcks acks;               // per-session control acks
  UINT32 ebd;
  UINT32 fbd;
  UINT32 ebd_logged;
  UINT32 fbd_logged;
  UINT32 seq_changed;
  UINT32 seq_changed_insufficient;
  UINT32 session_error;
  UINT32 last_error;
  UINT32 fbd_width;
  UINT32 fbd_height;
  UINT32 fbd_flags;
  UINT32 fbd_filled;
  UINT32 fbd_picture_type;
  UINT32 fbd_timestamp_lo;
  UINT32 fbd_packet_buffer;
  UINT32 fbd_frames;
  UINT32 fbd_dpb;
  UINT32 ext_ftb;
  // --- M5.0 Wave 2: encoder session state (all zero for a decode session) -----
  UINT32 is_encode;         // 1 = this slot was opened with domain kEncoder
  EncodeConfig enc_cfg;
  EncodeSessionPlan enc_plan;
  DmaBuffer scratch2_buf;   // HFI_BUFFER_COMMON_INTERNAL_SCRATCH_2 (8), encoder only
  // The last compressed FBD, kept apart from the decode-side `fbd_*` members so a
  // decoder reading fbd_width/frame_width is never confused by an encode FBD (which
  // carries no geometry at all).
  EncFbd enc_fbdq[kEncFbdQueueLen];
  UINT32 enc_fbd_head;      // pop index
  UINT32 enc_fbd_tail;      // push index
  UINT32 enc_fbd_queued;    // entries waiting for EncodeFrameOn()
  UINT32 enc_fbd_total;     // monotonic: every encoder FBD, queued or dropped
  UINT32 enc_fbd_dropped;   // ring overflow (bounded, logged once)
  // Telemetry copies of the newest FBD, for `video.status` and the log gate.
  UINT32 enc_fbd_offset;
  UINT32 enc_fbd_input_tag;
  UINT32 enc_fbd_output_tag;
  UINT32 enc_last_out_slot;
  UINT32 enc_sync_frames;   // REQUEST_SYNC_FRAME commands accepted
};

/*
 * v154: two-phase session-buffer preparation.
 *
 * WHY THIS EXISTS
 * ---------------
 * v153 hardware timing showed a new 4K session spending 680-1038 ms inside
 * PrepareBuffers() - pageable descriptor allocation, zero-fill, CPU cache clean and
 * per-page PA extraction for 8 x 12.6 MiB DPB + OPB plus 76 MiB of SCRATCH - while the
 * ONE global `g_hw_lock` was held.  The already-running main stream then sat in its own
 * MapSurfaceIovaThunk / DecodeFrameThunk for 620-1051 ms (`video.perf` map=1038630 us
 * max).  None of that work touches Iris2Smmu or the HFI queues; only
 * Iris2Smmu::MapScatter() (the actual page-table write) and the shared DMA-slot table do.
 * So the slow half runs BEFORE the lock, the SMMU half after it, and the lock stays
 * around HFI commands - milliseconds instead of a second.
 *
 * `SessionBufferPlan` is pure arithmetic over the geometry: no device state, no transport
 * call, so a caller can compute it (and stage pages) before the device is even booted and
 * before a session slot exists.
 */
struct SessionBufferPlan {
  UINT32 in_count;           // 2 ETB buffers
  UINT32 in_size;
  UINT32 dpb_count;          // HFI_BUFFER_OUTPUT  (stream_id 0, NV12_UBWC)
  UINT32 dpb_size;
  UINT32 out_count;          // HFI_BUFFER_OUTPUT2 (stream_id 1, linear NV12)
  UINT32 out_size;
  UINT32 opb_declared_count;
  UINT32 scratch_size;
  UINT32 scratch1_size;
  UINT32 persist1_size;
  UINT32 out_stride;
  UINT32 out_scanlines;
  UINT32 out_y_bytes;
};

// Slot map inside SessionBufferStage::bufs[].  Fixed offsets instead of per-buffer
// bookkeeping: one array, one plan, no constructor.
constexpr UINT32 kStageIn = 0u;
constexpr UINT32 kStageDpb = kStageIn + kDevMaxInputBuffers;
constexpr UINT32 kStageOpb = kStageDpb + kDevMaxOutputBuffers;
constexpr UINT32 kStageScratch = kStageOpb + kDevMaxOutputBuffers;
constexpr UINT32 kStageScratch1 = kStageScratch + 1u;
constexpr UINT32 kStagePersist1 = kStageScratch1 + 1u;
constexpr UINT32 kStageSlots = kStagePersist1 + 1u;

// One page allocation.  `prep` is the transport's opaque two-phase handle (kernel: the
// IOBufferMemoryDescriptor plus its PA list).  The stage owns it from StageSessionBuffers()
// until either CommitSessionBuffers() consumes it or DiscardSessionBuffers() releases it -
// exactly one of those always runs, so a failed open cannot leak a descriptor or pages.
struct StagedBuffer {
  VOID* prep;    // transport handle; null once committed/discarded
  VOID* va;      // CPU VA, handed to the session's DmaBuffer at commit
  UINT32 size;   // bytes, kDmaAlign aligned
  UINT32 state;  // 0 empty, 1 staged, 2 committed
};

struct SessionBufferStage {
  SessionBufferPlan plan;
  StagedBuffer bufs[kStageSlots];
  UINT32 count;   // entries this plan uses
  UINT32 staged;  // entries still waiting for commit (0 after a clean commit/discard)
};

// The exact plan for (codec, width, height, external_opb, input_bytes).  Free function,
// not a device method: the plan must be computable before a session slot or a booted
// device exists.  `codec` is an HFI codec id (iris2::codec::kH264 / kHevc).
VOID ComputeSessionPlan(UINT32 codec, UINT32 width, UINT32 height, BOOL external_opb,
                        UINT32 input_bytes, SessionBufferPlan* out);

/*
 * The device.  Deliberately an aggregate: no constructor, no member initialisers, no
 * virtuals.  A file-scope instance therefore lives entirely in .bss and adds no
 * static-constructor entry to the archive.  Init() establishes the "not ready" state
 * for every field, so a zeroed or re-Init()ed object is always safe to call.
 *
 * The data members are public because they are a record the `video.*` CDC commands
 * print and the self-test reads.  Treat them as read-only outside this translation
 * unit and Iris2SelfTest.cpp.
 */
struct Iris2Device {
  // --- transport / logging ---------------------------------------------------
  HwTransport hw;
  UINT32 hw_ready;
  UINT32 verbose;
  LogFn log_sink;
  VOID* log_ctx;
  volatile UINT32 irq_pending;  // set by the primary ISR, consumed by PollOnce()

  // --- boot state ------------------------------------------------------------
  UINT32 phase;          // 0 = idle, 1 = booted
  UINT32 pc_ready_seen;
  UINT32 ctrl_status;
  // `dagu-video-opp` corner. 0 = LOW_SVS/720 MHz (the safe default); 1..3 = SVS/SVS_L1/NOM.
  // Boot() applies it once the power/PLL step is done and NEVER fails because of it: a
  // refused vote or a PLL that will not latch leaves the block on 720 MHz with a log line.
  UINT32 target_opp;
  CHAR8 image_version[iris2::kImageVersionStringSize];
  // SYS_INIT_DONE codec capabilities (HFI_PROPERTY_PARAM_CODEC_SUPPORTED +
  // ..._MAX_SESSIONS_SUPPORTED), parsed once at boot.  Zeroed by Init().
  iris2::HfiSysCapabilities sys_caps;

  // --- shared region ---------------------------------------------------------
  DmaBuffer ucregion;
  UINT32 sfr_offset;
  UINT32 qdss_offset;
  UINT32 queue_words;
  UINT64 ucregion_dma;
  // Storage for iris2::Iris2QueueTable.  That class has member initialisers, so it has
  // a non-trivial default constructor; embedding an instance directly would drag a
  // dynamic initialiser into any static instance of Iris2Device.  The object is
  // constructed by the first QueueTable() use (Init() writes all four members, so its
  // bytes are fully defined by that call).
  alignas(8) UINT8 queue_table[sizeof(iris2::Iris2QueueTable)];
  // Receive scratch for MSGQ/DBGQ packets (hfi_common.c:3108 uses
  // VIDC_IFACEQ_VAR_HUGE_PKT_SIZE = 12 KiB; real IRIS2 SYS_INIT_DONE is ~3192 B).
  // Kept in the device struct (.bss) instead of XNU's 16 KiB kernel stack.
  alignas(8) UINT8 rx_packet[iris2::kVarHugePacketSize];
  UINT32 msg_read_err_logged;

  // --- sessions (v153 multi-session table) -----------------------------------
  Iris2Session sessions[kDevMaxSessions];
  UINT32 next_sid;                  // monotonic non-zero HFI session_id generator (skips 0 & live)
  UINT32 active_sessions;           // count of sessions[i] with in_use != 0
  UINT32 peak_sessions;             // high-water mark of active_sessions since Init()
  UINT32 pending_external_opb_mode; // legacy single-session SetExternalOpbMode() latch
  UINT32 stray_sid_msgs;            // session HFI packets whose sid matched no active slot

  // --- counters --------------------------------------------------------------
  DeviceStats stats;
  DevAcks acks;

  // --- methods ---------------------------------------------------------------
  // Idempotent.  `transport` may be null (clears hardware access).
  VOID Init(const HwTransport* transport, LogFn sink, VOID* sink_ctx);
  VOID SetLogSink(LogFn sink, VOID* sink_ctx);
  VOID SetVerbose(BOOL on);

  BOOL hw_present() const { return hw_ready != 0u; }
  BOOL booted() const { return phase != 0u; }
  BOOL running() const;
  UINT32 ActiveSessionCount() const { return active_sessions; }
  UINT32 PeakSessionCount() const { return peak_sessions; }
  UINT32 SessionCapacity() const;
  Iris2Session* FindSessionBySid(UINT32 target_sid);
  const Iris2Session* FindSessionBySid(UINT32 target_sid) const;
  Iris2Session* PrimarySession() { return &sessions[0]; }
  const Iris2Session* PrimarySession() const { return &sessions[0]; }
  const char* version() const { return image_version; }
  const DeviceStats& counters() const { return stats; }
  const HwTransport* transport() const { return &hw; }
  iris2::Iris2QueueTable* QueueTable();

  // Boot: power -> SMMU -> ucregion -> registers -> PAS -> CTRL_STATUS -> SYS_INIT.
  INT32 Boot();
  INT32 Shutdown();

  // Live OPP switch (`video.opp <0..3>`). Returns 0 or the raw negative verdict from
  // Iris2Power::SetOppLevel (a Status code or an RPMh errno), so the console can print it
  // verbatim. kDevErrNotReady before Boot(), kDevErrBadArg for a level outside the table,
  // kDevErrHw when the build has no OPP hook.
  INT32 SetOppLevel(UINT32 level);
  // Read-only videocc snapshot; false when not booted or the hook is absent.
  BOOL ReadClockSnapshot(Iris2Power::Iris2ClockSnapshot* out);
  UINT32 TargetOpp() const { return target_opp; }

  // Attach (or re-attach) the GIC line.  Returns kDevOk when the line is live;
  // kDevErrHw when the hook is absent/failed, in which case polling stays in charge.
  INT32 AttachIrq();
  // Drain the MSGQ once.  Returns the number of packets consumed, or a negative code.
  INT32 PollOnce();
  // Poll (and delay) until `*watch >= target` or the timeout; returns kDevOk/kDevErrTimeout.
  // Used by every "wait for this response" step below.
  // count_timeout == true (default, every control command) books an expired wait as
  // stats.queue_timeouts.  A caller that owns the overall budget and only asks for one
  // 10 ms slice (the session runner) passes false: the slice books stats.poll_slices
  // instead, and only the caller's real budget expiry counts as a timeout.
  INT32 PumpUntil(const UINT32* watch, UINT32 target, UINT32 timeout_us,
                  BOOL count_timeout = true);

  // Multi-session lifecycle (v153). OpenSessionOn allocates a free slot in sessions[], stamps a
  // unique non-zero sid, and hands back the slot pointer; every subsequent method operates strictly
  // on that session's state while sharing the device's HFI queues, IRQ, SMMU and OPP domain.
  INT32 OpenSessionOn(UINT32 codec, UINT32 width, UINT32 height, BOOL external_opb,
                      Iris2Session** out_sess);
  INT32 ConfigureDecode(Iris2Session* s);
  INT32 PrepareBuffers(Iris2Session* s, UINT32 input_bytes);
  // --- v154 two-phase buffer preparation (multi-session open latency) ---------
  // TRUE when the transport offers the split allocation (mem_prep_sg + mem_commit_sg +
  // mem_abort_sg).  A caller that gets FALSE keeps the older single-shot behaviour: the
  // whole allocation then happens inside PrepareBuffers(), under whatever lock its caller
  // holds (contiguous / SMMU-bypass transports and the host mocks that predate v154).
  BOOL CanStageSessionBuffers() const;
  // Slow half, NO hardware lock required: allocate every page the plan asks for and keep
  // it in `stage`.  Nothing is mapped, no session is touched and no HFI packet is sent, so
  // this is safe beside a running stream (it is ~0.7-1.0 s for a 4K session).  A stage that
  // still holds entries is discarded first, so calling this twice cannot leak.  `stage` must
  // be zeroed before its first use: a .bss member or a memset()ed local is enough, and zero
  // is the "nothing staged" state DiscardSessionBuffers() starts from.
  INT32 StageSessionBuffers(const SessionBufferPlan& plan, SessionBufferStage* stage);
  // Fast half, MUST hold the global hardware lock: MapScatter the staged pages into
  // Iris2Smmu, hand every slot to the session, SET_BUFFERS the three internal buffers and
  // move the session to kBuffered.  On failure it frees what it already committed and
  // leaves the unconsumed entries staged, so the caller only has to discard the stage.
  INT32 CommitSessionBuffers(Iris2Session* s, SessionBufferStage* stage);
  // Release every entry still staged (never mapped into the SMMU).  Safe on an empty or
  // already-committed stage, and it needs no lock: it touches neither the SMMU nor the
  // slot table.  Must always run for a stage that was handed to StageSessionBuffers().
  VOID DiscardSessionBuffers(SessionBufferStage* stage);
  INT32 LoadResources(Iris2Session* s);
  INT32 Start(Iris2Session* s);
  INT32 SubmitInput(Iris2Session* s, const UINT8* data, UINT32 len, UINT32 flags, UINT32 tag);
  INT32 SubmitDpb(Iris2Session* s, UINT32 index);
  INT32 SubmitOutput(Iris2Session* s, UINT32 index);
  INT32 SubmitAllOutputs(Iris2Session* s);
  INT32 SubmitExternalOutput(Iris2Session* s, UINT32 iova, UINT32 size, UINT32 tag);
  VOID FreeSessionBuffers(Iris2Session* s);
  INT32 RecomputeOutputSize(Iris2Session* s);
  INT32 Flush(Iris2Session* s, UINT32 flush_type);
  INT32 Stop(Iris2Session* s);
  INT32 ReleaseResources(Iris2Session* s);
  INT32 CloseSession(Iris2Session* s);

  // --- M5.0 Wave 2: encoder session (same sessions[] table, same queues) ------
  //
  // The encode path differs from the decode path in exactly four places, all of them
  // wire facts from the spec (docs: _work/modules/video/m5-iris2-encode-spec.md):
  //   SESSION_INIT      domain = 1 (kEncoder), not 2
  //   SET_PROPERTY      the VENC set (rate control, bitrate, GOP, NAL format, ...)
  //   SET_BUFFERS       4 internal buffers 0x4 / 0x6 / 0x7 / 0x8 - never INPUT/OUTPUT
  //   ETB               64-byte uncompressed-plane0 packet, FTB stream_id 0
  // Everything else (LOAD_RESOURCES, START, FLUSH, STOP, RELEASE, SESSION_END) is
  // byte-identical to the decoder's, so it reuses those methods unchanged.
  //
  // `slot` is an index into sessions[]; the caller picks a free one with
  // FindFreeSessionSlot().  The *On methods return kDevErrBadArg for an index outside
  // the table and kDevErrState when that slot is not in the expected state.
  UINT32 FindFreeSessionSlot() const;  // kDevMaxSessions when every slot is in use
  // Open+(SESSION_INIT kEncoder).  Leaves the session in state::kOpened.
  INT32 OpenEncodeSessionOn(UINT32 slot, UINT32 codec);
  // The full table-2 property sequence, in the kernel's order (msm_venc.c:4657-4800).
  // Zero fields in `cfg` fall back to DefaultEncodeConfig()'s values.
  INT32 ConfigureEncodeOn(UINT32 slot, const EncodeConfig& cfg);
  // Allocate in/out buffers + the four internal buffers and SET_BUFFERS them in the
  // kona order PERSIST -> SCRATCH -> SCRATCH_1 -> SCRATCH_2.  -> state::kBuffered.
  INT32 PrepareEncodeBuffersOn(UINT32 slot);
  // FTB (44 B, stream_id 0) for one output slot / for every output slot.
  INT32 SubmitEncodeOutputOn(UINT32 slot, UINT32 out_idx);
  INT32 SubmitAllEncodeOutputsOn(UINT32 slot);
  // 64-byte uncompressed-plane0 ETB for an input slot already filled by the caller.
  INT32 SubmitEncodeInputOn(UINT32 slot, UINT32 in_idx, UINT32 filled_len, UINT32 ts_lo,
                            UINT32 ts_hi, UINT32 flags, UINT32 input_tag);
  // 20-byte payload-less SET_PROPERTY (VENC_REQUEST_SYNC_FRAME).
  INT32 RequestSyncFrameOn(UINT32 slot);
  // Copy one NV12 frame into a free input slot, submit it, wait for its FBD, copy the
  // Annex-B out to out_bs (when non-null) and re-present the output FTB.  Assembles a
  // split CODECCONFIG FBD in front of the frame when the firmware returns them apart.
  INT32 EncodeFrameOn(UINT32 slot, const UINT8* y_plane, UINT32 y_stride_src,
                      const UINT8* uv_plane, UINT32 uv_stride_src, UINT32 ts_lo,
                      UINT32 flags, UINT8* out_bs, UINT32 out_cap,
                      EncodedFrameInfo* out_info, UINT32 timeout_ms);
  // Slot-based wrappers for the shared lifecycle, so an encoder caller never has to
  // reach into the session table.  Each returns kDevErrBadArg on a bad slot.
  INT32 LoadResourcesOn(UINT32 slot);
  INT32 StartOn(UINT32 slot);
  INT32 StopOn(UINT32 slot);
  INT32 FlushOn(UINT32 slot, UINT32 flush_type);
  INT32 ReleaseResourcesOn(UINT32 slot);
  INT32 CloseSessionOn(UINT32 slot);

  // Legacy single-session convenience wrappers (operate on sessions[0], preserving Iris2SelfTest
  // and existing single-session unit tests).
  INT32 OpenSession(UINT32 codec, UINT32 width, UINT32 height);
  INT32 ConfigureDecode();
  INT32 PrepareBuffers(UINT32 input_bytes);
  INT32 LoadResources();
  INT32 Start();
  INT32 SubmitInput(const UINT8* data, UINT32 len, UINT32 flags, UINT32 tag);
  INT32 SubmitDpb(UINT32 index);   // FTB stream_id 0 (DPB/UBWC)
  INT32 SubmitOutput(UINT32 index);  // FTB stream_id 1 (OPB linear NV12)
  INT32 SubmitAllOutputs();       // every DPB AND every OPB
  INT32 SubmitExternalOutput(UINT32 iova, UINT32 size, UINT32 tag);
  // External surface plumbing (all optional; kDevErrHw when the transport has no hook).
  INT32 MapExternalPages(const UINT64* page_pas, UINT32 page_count, UINT32* out_iova);
  VOID UnmapExternalPages(UINT32 iova, UINT32 page_count);
  UINT64 DummyPagePa();
  // Choose the OPB strategy for the NEXT legacy OpenSession() on sessions[0].
  VOID SetExternalOpbMode(BOOL enable);
  BOOL ExternalOpbMode() const {
    return sessions[0].external_opb_mode != 0u || pending_external_opb_mode != 0u;
  }
  VOID FreeSessionBuffers();      // idempotent: sessions[0] DMA buffers
  INT32 RecomputeOutputSize();
  INT32 Flush(UINT32 flush_type);
  INT32 Stop();
  INT32 ReleaseResources();
  INT32 CloseSession();
  // Encoder equivalents on sessions[0] (kDevErrState when slot 0 is busy).
  INT32 OpenEncodeSession(UINT32 codec) { return OpenEncodeSessionOn(0u, codec); }
  INT32 ConfigureEncode(const EncodeConfig& cfg) { return ConfigureEncodeOn(0u, cfg); }
  INT32 PrepareEncodeBuffers() { return PrepareEncodeBuffersOn(0u); }

  // DMA helpers (allocate -> SMMU map; free -> unmap -> release).
  INT32 AllocDma(UINT32 bytes, UINT32 align, DmaBuffer* out);
  // Session buffers: scatter-gather pageable when the transport offers mem_alloc_sg,
  // otherwise the contiguous AllocDma path (host tests / SMMU bypass).
  INT32 AllocSessionDma(UINT32 bytes, DmaBuffer* out);
  VOID FreeDma(DmaBuffer* buf);
  // Clean+invalidate CPU cache for a pageable buffer before the CPU reads what the
  // firmware wrote (or after it writes what the firmware will read).  No-op for
  // contiguous buffers, which are mapped uncached.
  VOID CacheMaintain(const DmaBuffer* buf);
  // Same, for the first `bytes` bytes only: 0 is a no-op, and `bytes` is clamped to
  // buf->size.  DecodeFrame() invalidates just the visible NV12 planes this way instead
  // of the whole 4K-sized allocation.
  VOID CacheMaintainRange(const DmaBuffer* buf, UINT32 bytes);

  // One line, "DAGU-VIDEO: " prefixed.  Safe with no sink installed.
  //
  // Log() is INFO: the boot/self-test/milestone lines PLAN.md §2.2 quotes verbatim, so it prints
  // unconditionally.  LogDebug() is DEBUG: detail that only exists for someone debugging a run
  // (per property, per frame, per protocol message), so it is compiled in but printed only when
  // `dagu-video=<mask>` sets bit 2 -- the gate Iris2Device::verbose already gives the HFI packet
  // trace.  Neither needs a VERBOSE tier; the packet-level trace is what's hot.
  VOID Log(const char* fmt, ...);
  VOID LogDebug(const char* fmt, ...);
};

// ---------------------------------------------------------------------------
// Kernel-side transport factory (defined in Iris2Device.cpp).
//
// Wires Iris2Power / Iris2Pas / Iris2Smmu (the sibling M1 half) plus an IOKit DMA
// allocator and armcpu_spi_attach() into `out`.  Compiled only when
// DAGU_VIDEO_HOST_TEST is *not* defined, which is why the host tests can build this
// whole file without those three objects.
//
// Returns false when the pieces are not available; `out` is left cleared and the caller
// reports "no hardware".  A caller must never assume it succeeded.
// ---------------------------------------------------------------------------
BOOL BuildKernelTransport(HwTransport* out, UINT32 smmu_bypass);

}  // namespace dagu_video

#endif  // DAGU_VIDEO_IRIS2DEVICE_H
