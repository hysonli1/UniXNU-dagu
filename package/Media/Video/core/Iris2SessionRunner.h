// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2SessionRunner.h - one reusable, dynamic IRIS2 decode session on top of Iris2Device.
 *
 * WHY THIS EXISTS
 * ---------------
 * Iris2SelfTest.cpp owns the *proven* IRIS2 decode ordering (v137 on real SM8250-AC
 * silicon: 1080p H.264 bit-exact), but it is welded to the built-in stream: it opens a
 * session, submits one access unit with HFI_BUFFERFLAG_EOS, measures one frame and tears
 * everything down.  AppleD5500 needs that same ordering driven by arbitrary Annex-B
 * access units, frame after frame, with the decoded OPB buffer handed to the caller and
 * only re-queued once its pixels have been copied out.  This class is exactly that
 * controller and nothing else: it allocates nothing of its own, keeps no packet state,
 * and its command order is v137's, step for step:
 *
 *   OpenSession(codec) -> ConfigureDecode() -> PrepareBuffers() -> LoadResources() ->
 *   Start() -> SubmitAllOutputs()    [runtime]    SubmitInput -> PollOnce* -> FBD(OPB)
 *   teardown: Stop() -> ReleaseResources() -> CloseSession()
 *
 * The self-test's EOS flag is NOT sent here.  HFI_BUFFERFLAG_EOS ends a *stream*; the
 * self-test can set it because its stream is one access unit long, while a runner that
 * marks every frame EOS asks the firmware to finish the stream after each frame.
 *
 * OWNERSHIP HANDSHAKE (the part worth reading twice)
 * --------------------------------------------------
 * When FBD(OPB) arrives, Iris2Device::Dispatch() clears `opb_in_flight_mask` for that
 * slot and bumps `stats.fbd_frames`; from that moment the slot belongs to the caller and
 * the driver will not hand it to the firmware again until somebody calls
 * SubmitOutput(slot).  So DecodeFrame() does three things and only three things:
 *
 *   a) CacheMaintainRange() the slot, for exactly the bytes the picture occupies
 *      (Y = stride * scanlines, then (height + 1) / 2 chroma rows at the same stride -
 *      NOT the whole 4K-sized allocation).  The FBD path does not do this -
 *      CacheMaintain() is called from SubmitInput() and Iris2SelfTest.cpp, nowhere
 *      else - and a pageable (scatter-gather) OPB still holds the CPU's zero-fill lines
 *      from PrepareBuffers() over memory the firmware just DMA'd a frame into.  For a
 *      contiguous OPB the call is a documented no-op (mapped uncached).
 *   b) report `va` / `size` / `y_stride` / `y_scanlines` / `width` / `height` /
 *      `opb_slot` in RunnerDecodedFrame.
 *   c) NOT re-submit the slot.
 *
 * OUT-OF-ORDER FBDs (why every wait is tag-checked)
 * -------------------------------------------------
 * A B-frame stream returns pictures in display order, not submission order, and the OPB
 * pool is only 4..24 buffers deep, so a late FBD for an older picture can land while
 * DecodeFrame() waits for a newer one.  SubmitInput() stamps the caller's frame_index
 * into frame.timestamp, the firmware echoes it into the FBD, and DecodeFrame() accepts
 * only the FBD whose stamp matches (0 means "unstamped" and is accepted).  A mismatched
 * FBD is handed straight back to the firmware - the slot is neither lost nor given to
 * the caller as the wrong frame - and the wait continues inside the same timeout budget.
 * Any slot that ends up owned by neither the caller (held_mask_) nor the firmware
 * (opb_in_flight_mask) after a decode is re-presented, so the pool cannot drain.
 *
 * ReleaseFrame(opb_slot) is the only re-submission point, and it refuses silently for a
 * slot the runner is not currently holding, so a double release presents nothing twice
 * (a duplicate in-flight FTB is the fatal SYS_ERROR v132 hit on hardware).
 *
 * The OPB pool is small (4..24 buffers, `Iris2Device::out_count`) and the firmware stalls
 * when it runs dry, so a caller that never releases decodes one frame and then times out.
 * A SEQ_CHANGED_INSUFFICIENT absorbed by PollOnce()/RecomputeOutputSize() frees and
 * re-allocates that whole pool, so a frame held across such an event stops being valid:
 * the runner notices the pool change, drops the held bits and logs it.  Release before
 * the next DecodeFrame() and this never matters.
 *
 * ZERO-COPY DECODE (external OPB)
 * -------------------------------
 * IRIS2 decodes in dynamic buffer mode and never receives SET_BUFFERS(OUTPUT2), so one
 * FTB(stream_id 1) may name any legal IOVA.  Open(..., external_opb = true) uses that:
 * the device declares its usual OPB count to the firmware but allocates a single
 * internal slot, and DecodeFrameIntoExternal() presents the CALLER's IOVA per frame.  The
 * firmware fills the caller's surface directly, so the runner does no CacheMaintainRange,
 * holds no slot and owns nothing to release - the FBD is matched on packet_buffer.
 * That single internal slot stays behind as the copy path for a frame whose geometry does
 * not fit an SMMU-mapped surface (portrait/odd sizes after a sequence change):
 * DecodeFrame() presents it on demand, and neither it nor ReleaseFrame() ever puts it
 * back in the queue - a pre-queued internal OPB would be the buffer the firmware fills
 * next, silently swallowing the following zero-copy frame.
 *
 * Freestanding C++17: package/common/types.h only (UINT8..UINT64, INT32, BOOL, VOID,
 * CHAR8), no STL, no exceptions, no RTTI, no user-declared constructors and no default
 * member initialisers - so a file-scope instance is entirely .bss and adds no
 * _GLOBAL__sub_I_ / __mod_init_func entry to the kext.  Init() establishes every field,
 * so a zeroed object is always safe to call.
 */
#ifndef DAGU_VIDEO_IRIS2SESSIONRUNNER_H
#define DAGU_VIDEO_IRIS2SESSIONRUNNER_H

#include "types.h"

#include "Iris2Device.h"

namespace dagu_video {

// ---------------------------------------------------------------------------
// Status codes.  Negative and disjoint from both iris2::kHfiErr* and kDevErr*, so a
// caller can tell "the ring was full" (M0) from "the firmware never answered"
// (Iris2Device) from "the runner refused" (this layer).  kRunnerOk == kDevOk == 0:
// every step that forwards an Iris2Device verdict returns it in the same numeric space.
// ---------------------------------------------------------------------------
constexpr INT32 kRunnerOk = 0;
constexpr INT32 kRunnerErrClosed = -40;     // Open() not called / Close() already ran
constexpr INT32 kRunnerErrBadArg = -41;     // null pointer, zero length, no device
constexpr INT32 kRunnerErrUnsupported = -42;  // codec id the firmware does not decode
constexpr INT32 kRunnerErrInputTooLarge = -43;  // access unit > the ETB buffer
constexpr INT32 kRunnerErrTimeout = -44;    // no FBD(OPB) inside the budget
constexpr INT32 kRunnerErrFirmware = -45;   // SYS_ERROR / SESSION_ERROR while decoding
constexpr INT32 kRunnerErrNoFrame = -46;    // FBD arrived but matched no OPB slot
constexpr INT32 kRunnerErrState = -47;      // already open / session not running
// The caller's external surface is too small for the geometry the firmware now wants
// (a SEQ_CHANGED grew it under us).  The caller must re-plan the surface; the runner
// never copies into a smaller buffer.
constexpr INT32 kRunnerErrSizeMismatch = -48;

// ---------------------------------------------------------------------------
// Geometry limits.  Iris2Device::ConfigureDecode() sends FRAME_SIZE(INPUT) and the
// SM8250-AC IRIS2 decoder rejects anything under 96x96 with SESSION_ERROR 0x1008 (the
// v129 64x64 self-test died there), so the runner's floor is one macroblock row above
// that.  1920x1080 is the M2 target resolution and the size a caller that passes 0/0
// gets; 8192 is only a sanity ceiling (4K is 3840).
// ---------------------------------------------------------------------------
constexpr UINT32 kRunnerMinDimension = 128u;
constexpr UINT32 kRunnerMaxDimension = 8192u;
constexpr UINT32 kRunnerDefaultWidth = 1920u;
constexpr UINT32 kRunnerDefaultHeight = 1080u;

// One ETB buffer's size.  Iris2Device::PrepareBuffers() floors the input allocation at
// 64 KiB and allocates `in_count` (2) of them; 1 MiB covers an IDR access unit at
// 1080p.  An access unit larger than this is REFUSED (kRunnerErrInputTooLarge), never
// truncated: SubmitInput() would otherwise answer kDevErrNoSpace and silently drop the
// frame.  SetInputFloor() before Open() raises it for 4K or all-intra streams.
constexpr UINT32 kRunnerMinInputFloor = 65536u;
constexpr UINT32 kRunnerDefaultInputFloor = 1u << 20;

// Decode budget.  timeout_ms == 0 means kRunnerDefaultTimeoutMs; the wait is sliced so
// a firmware error is reported within one slice instead of after the whole budget.
constexpr UINT32 kRunnerDefaultTimeoutMs = 5000u;
constexpr UINT32 kRunnerPollSliceUs = 10000u;
constexpr UINT32 kRunnerMaxSlices = 100000u;  // hard stop even with no clock hooks

// VENUS plane granularity for the linear NV12 OPB.  The official 4xx format is
// COLOR_FMT_NV12_128: stride aligns to 128, Y scanlines to 32, UV scanlines to 16
// (msm_media_info.h:100-107).  The UV plane starts at y_stride * y_scanlines - NOT at
// y_stride * height - so decoded 128x128 comes back as 128x128 luma plus 128x64 chroma.
// These two are only a FALLBACK: after ConfigureDecode() the device always reports the
// real values (out_stride / out_scanlines), which is what DecodeFrame() prefers.
constexpr UINT32 kRunnerPlaneAlign = 128u;
constexpr UINT32 kRunnerScanlineAlign = 32u;

// ---------------------------------------------------------------------------
// One decoded frame, valid from the DecodeFrame() that returned it until the matching
// ReleaseFrame(opb_slot) - and never across a Close() or a reconfiguration.
//
// Plain aggregate: no constructor, so a caller can memset() it and a .bss table of them
// is free.
// ---------------------------------------------------------------------------
struct RunnerDecodedFrame {
  const UINT8* va;    // CPU VA of the linear NV12 OPB buffer in Iris2Device
  UINT32 size;        // total buffer bytes (y_stride*y_scanlines + UV, page aligned)
  UINT32 y_stride;    // linear Y/UV stride, 128-aligned
  UINT32 y_scanlines; // linear Y scanlines, 32-aligned; UV starts at y_stride*this
  UINT32 width;       // decoded visible width  (from the FBD)
  UINT32 height;      // decoded visible height (from the FBD)
  UINT32 opb_slot;    // pass this back to ReleaseFrame() to re-queue the FTB
  UINT32 frame_index; // echo of the caller's frame_index
};

/*
 * The runner.  Deliberately a trivial aggregate: no constructor, no member
 * initialisers, no virtuals - a file-scope instance contributes no static-constructor
 * entry to the kext.  Init() writes every field, so a zeroed object is always safe.
 */
class Iris2SessionRunner {
 public:
  // Bind to a device.  Does not touch the device (no boot, no session).  Calling this
  // on an open runner drops the handle without unwinding it: Close() first.
  VOID Init(Iris2Device* device);

  // Optional, before Open(): raise the per-frame ETB buffer floor (bytes).  0 is
  // ignored; the device clamps up to 64 KiB.  Takes effect on the next Open().
  VOID SetInputFloor(UINT32 bytes);

  // Lazy-boot the firmware when needed, then run the proven v137 open sequence.
  // initial_width/height of 0 mean 1920x1080; anything below kRunnerMinDimension is
  // clamped up.  On any step failure the session is unwound through Close() before the
  // failing step's code is returned, so the device is never left wedged.  Returns
  // kRunnerOk, the Iris2Device code of the failing step, or one of the kRunnerErr*.
  // `external_opb` selects the OPB strategy for the whole session: false (the default)
  // is the proven internal pool, true means the caller supplies an IOVA per frame via
  // DecodeFrameIntoExternal().  It is applied before OpenSession(), so ConfigureDecode()
  // can size the buffers and the declared count correctly.
  INT32 Open(UINT32 codec_hfi, UINT32 initial_width, UINT32 initial_height,
             BOOL external_opb = false);

  // v154: Open() split where the caller's global hardware lock sits.
  //
  // Open() itself is OpenBegin() + OpenFinish().  A caller that serialises the hardware
  // with a global lock (AppleD5500UserClient::OpenSessionThunk) calls OpenBegin() BEFORE
  // taking it and OpenFinish() under it: OpenBegin() allocates every session buffer -
  // ~0.7-1.0 s for a 4K session - and touches neither Iris2Smmu nor the HFI queues, so a
  // new session no longer stalls the stream that is already decoding.  On hardware whose
  // transport cannot split the allocation OpenBegin() stages nothing and OpenFinish() falls
  // back to the v153 in-lock PrepareBuffers() path.  A caller that never pairs the two must
  // still call Close(): it discards a half-prepared stage, so nothing leaks.
  //
  // OpenBegin() validates the arguments and hw presence, clamps the geometry, computes the
  // buffer plan and stages the pages.  It returns kRunnerOk, kRunnerErrBadArg,
  // kRunnerErrUnsupported, kRunnerErrState (already open / already begun) or the device's
  // allocation code.  OpenFinish() then boots (once), runs OpenSession -> ConfigureDecode ->
  // commit buffers -> LoadResources -> Start -> SubmitAllOutputs under the caller's lock and
  // returns exactly what Open() returned before v154.
  INT32 OpenBegin(UINT32 codec_hfi, UINT32 initial_width, UINT32 initial_height,
                  BOOL external_opb = false);
  INT32 OpenFinish();

  // Submit one Annex-B access unit and wait for its decoded frame.  On success `out` is
  // filled and the OPB slot is held until ReleaseFrame(out->opb_slot).
  // Returns kRunnerOk, kRunnerErrClosed, kRunnerErrBadArg, kRunnerErrInputTooLarge,
  // kRunnerErrState (session no longer running), kRunnerErrFirmware, kRunnerErrTimeout,
  // kRunnerErrNoFrame, or an Iris2Device code from SubmitInput().
  INT32 DecodeFrame(const UINT8* annexb, UINT32 annexb_len, UINT32 frame_index,
                    UINT32 timeout_ms, RunnerDecodedFrame* out);

  // Zero-copy decode: the firmware writes the linear NV12 frame straight into `ext_iova`
  // (an SMMU mapping of the caller's own surface) and NOTHING is copied, no cache is
  // invalidated and no internal OPB slot is consumed.  Requires a session opened with
  // Open(..., external_opb = true) and ext_size >= the device's out_size (the firmware
  // rejects a smaller alloc_len with a fatal).  *out_width/*out_height may be null.
  //
  // A SEQ_CHANGED_INSUFFICIENT absorbed during the wait flushes the in-flight FTB, so
  // the runner re-submits it - or reports kRunnerErrSizeMismatch when the new geometry no
  // longer fits the caller's surface, which is the caller's cue to fall back to
  // DecodeFrame() and copy.
  INT32 DecodeFrameIntoExternal(const UINT8* annexb, UINT32 annexb_len,
                                UINT32 frame_index, UINT32 ext_iova, UINT32 ext_size,
                                UINT32* out_width, UINT32* out_height);

  // Re-present the OPB slot as an FTB so the pool does not drain.  Idempotent; a no-op
  // when the runner is closed, the slot is out of range, or the slot is not held.
  VOID ReleaseFrame(UINT32 opb_slot);

  // HFI_FLUSH_ALL, then re-present both output ports (a flush returns every in-flight
  // FTB with a zero-length FBD, so without the re-presentation the next DecodeFrame()
  // would find no output buffer).  Held frames are dropped: their buffers were
  // returned by the firmware.  Returns the Iris2Device code.
  INT32 Flush();

  // Exact v137 teardown: Stop() -> ReleaseResources() -> CloseSession(), then the
  // runner state is cleared.  Safe - and cheap - to call when already closed.
  VOID Close();

  BOOL is_open() const { return open_ != 0u; }
  UINT32 frames_decoded() const { return frames_decoded_; }
  // Coded session geometry (tracks a SEQ_CHANGED handled inside DecodeFrame()).
  UINT32 width() const { return width_; }
  UINT32 height() const { return height_; }
  // OPB slots handed out and not yet released.  Non-zero means "call ReleaseFrame()".
  UINT32 held_frames() const { return held_count_; }
  // ETB buffer size Open() ended up with; an access unit above this is refused.
  UINT32 input_capacity() const { return in_size_; }
  // Slots the OPB pool currently has (0 when closed).
  UINT32 opb_count() const { return opb_count_; }
  UINT32 codec() const { return codec_; }
  // v153: this runner's dedicated hardware session slot (nullptr when closed).
  Iris2Session* session() const { return session_; }
  UINT32 sid() const { return (session_ != nullptr) ? session_->sid : 0u; }

 private:
  // Log the failing step, unwind via Close(), and hand the caller the failing code.
  INT32 AbortOpen(INT32 rc, const char* step);
  // Drop every held slot (the pool was reallocated or flushed under us).
  VOID DropHeld(const char* why);

  Iris2Device* device_;
  Iris2Session* session_;
  // v154: buffers allocated by OpenBegin() and waiting for OpenFinish() to map them, plus
  // the arguments that OpenFinish() needs.  `begin_` is the "OpenBegin() ran, OpenFinish()
  // has not" flag; `stage_` is empty unless the transport could split the allocation.
  SessionBufferStage stage_;
  UINT32 begin_;
  UINT32 begin_codec_;
  UINT32 begin_width_;
  UINT32 begin_height_;
  UINT32 begin_floor_;
  UINT32 begin_ext_;
  UINT32 open_;
  UINT32 codec_;
  UINT32 width_;
  UINT32 height_;
  UINT32 frames_decoded_;
  UINT32 in_size_;      // ETB buffer size (bytes)
  UINT32 opb_count_;    // out_count snapshot: a change means the pool was reallocated
  UINT32 held_mask_;    // bit i set => out_bufs[i] handed out, not yet released
  UINT32 held_count_;   // popcount(held_mask_)
  UINT32 input_floor_;  // bytes requested for each ETB buffer on the next Open()
  // 1 = this session was opened with external_opb.  Then out_count is 1 (the copy
  // fallback), DecodeFrame() presents that slot on demand and ReleaseFrame() never
  // re-queues it - otherwise it would steal the next zero-copy frame's output.
  UINT32 external_opb_;
};

}  // namespace dagu_video

#endif  // DAGU_VIDEO_IRIS2SESSIONRUNNER_H
