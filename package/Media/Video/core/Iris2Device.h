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
  // Optional: clean+invalidate the CPU cache for a pageable buffer so the CPU never
  // holds dirty/stale lines over memory the firmware DMAs into (or reads from).
  VOID (*cache_maint)(VOID* ctx, VOID* va, UINT32 bytes);
  INT32 (*irq_attach)(VOID* ctx, UINT32 intid, void (*isr)(VOID*), VOID* isr_ctx);
  INT32 (*irq_mask)(VOID* ctx, UINT32 intid, BOOL masked);
  VOID (*udelay)(VOID* ctx, UINT32 us);
  UINT64 (*now_us)(VOID* ctx);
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
  UINT32 sys_init_done;
  UINT32 sys_init_error;
  UINT32 session_init_done;
  UINT32 session_error;
  UINT32 sys_error;
  UINT32 ebd;
  UINT32 fbd;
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
constexpr UINT32 kDevUcRegionAlign = 1024u * 1024u;
constexpr UINT32 kDevSfrBytes = iris2::kSfrSize;
constexpr UINT32 kDevQdssBytes = iris2::kQdssSize;
constexpr UINT32 kDevIntid = 32u + iris2::regs::kIrqSpiId;  // GIC INTID 206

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

  // --- session ---------------------------------------------------------------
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
  UINT32 out_size;
  UINT32 out_stride;
  UINT32 out_scanlines;  // VENUS_Y_SCANLINES(NV12,h) = ALIGN(h,512)
  UINT32 out_y_bytes;    // y_stride * y_scanlines: the UV plane starts here
  UINT32 dpb_count;
  UINT32 dpb_size;
  UINT32 in_next;
  UINT32 out_next;
  // Last HFI_EVENT_SESSION_SEQUENCE_CHANGED, decoded: the driver sizes the DPB from
  // these, not from its own defaults (msm_vidc_common.c:__scale_clocks_and_bus reads
  // dpb_fw_min_cnt before it re-decides the buffer counts).
  UINT32 seq_fw_min_cnt;
  UINT32 seq_dpb_count;
  UINT32 seq_profile;
  UINT32 seq_level;
  // Firmware buffer ownership, one bit per presented FTB.  Bit i set means
  // "firmware owns buf i right now" - presenting it again before its FBD/FLUSH
  // returns is the duplicate-FTB fatal error v132 hit on hardware, so this makes it
  // structurally impossible instead of a coding rule.
  UINT32 dpb_in_flight_mask;  // dpb_bufs[i]
  UINT32 opb_in_flight_mask;  // out_bufs[i]
  UINT32 seq_continue;   // set by a SUFFICIENT sequence change, answered with
                         // HFI_CMD_SESSION_CONTINUE after the loop drains
  UINT32 seq_resize;     // set by an INSUFFICIENT_RESOURCES event, handled after
                           // the message loop drains (so the resize cannot reenter
                           // the dispatcher)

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
  BOOL running() const { return session_state == state::kRunning; }
  const char* version() const { return image_version; }
  const DeviceStats& counters() const { return stats; }
  const HwTransport* transport() const { return &hw; }
  iris2::Iris2QueueTable* QueueTable();

  // Boot: power -> SMMU -> ucregion -> registers -> PAS -> CTRL_STATUS -> SYS_INIT.
  INT32 Boot();
  INT32 Shutdown();

  // Attach (or re-attach) the GIC line.  Returns kDevOk when the line is live;
  // kDevErrHw when the hook is absent/failed, in which case polling stays in charge.
  INT32 AttachIrq();
  // Drain the MSGQ once.  Returns the number of packets consumed, or a negative code.
  INT32 PollOnce();
  // Poll (and delay) until `predicate_stop` or the timeout; returns kDevOk/kDevErrTimeout.
  // Used by every "wait for this response" step below.
  INT32 PumpUntil(const UINT32* watch, UINT32 target, UINT32 timeout_us);

  // Session lifecycle.
  INT32 OpenSession(UINT32 codec, UINT32 width, UINT32 height);
  INT32 ConfigureDecode();
  INT32 PrepareBuffers(UINT32 input_bytes);
  INT32 LoadResources();
  INT32 Start();
  INT32 SubmitInput(const UINT8* data, UINT32 len, UINT32 flags, UINT32 tag);
  INT32 SubmitDpb(UINT32 index);   // FTB stream_id 0 (DPB/UBWC)
  INT32 SubmitOutput(UINT32 index);  // FTB stream_id 1 (OPB linear NV12)
  INT32 SubmitAllOutputs();       // every DPB AND every OPB
  VOID FreeSessionBuffers();      // idempotent: every session DMA buffer
  INT32 RecomputeOutputSize();
  INT32 Flush(UINT32 flush_type);
  INT32 Stop();
  INT32 ReleaseResources();
  INT32 CloseSession();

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

  // One line, "DAGU-VIDEO: " prefixed.  Safe with no sink installed.
  VOID Log(const char* fmt, ...);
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
