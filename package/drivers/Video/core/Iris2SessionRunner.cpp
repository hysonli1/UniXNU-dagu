// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2SessionRunner.cpp - a dynamic IRIS2 decode session over Iris2Device (v153 multi-session).
 *
 * Each runner owns one dedicated Iris2Session* slot inside the shared Iris2Device so multiple
 * callers (e.g. Photos main 4K stream + concurrent thumbnail decoders) run on the same IRIS2
 * hardware HFI queues without cross-talk or rc=-47 rejections.
 *
 * Nothing here allocates, throws, or runs a static initialiser: the runner is .bss and
 * its buffers belong to its Iris2Session inside Iris2Device.
 */
#include "Iris2SessionRunner.h"

#include <string.h>

namespace dagu_video {

using namespace iris2;

namespace {

inline UINT32 AlignPlane(UINT32 value) {
  return (value + kRunnerPlaneAlign - 1u) & ~(kRunnerPlaneAlign - 1u);
}

inline UINT32 AlignScanlines(UINT32 value) {
  return (value + kRunnerScanlineAlign - 1u) & ~(kRunnerScanlineAlign - 1u);
}

UINT32 ClampDimension(UINT32 value, UINT32 fallback) {
  UINT32 v = (value == 0u) ? fallback : value;
  if (v < kRunnerMinDimension) v = kRunnerMinDimension;
  if (v > kRunnerMaxDimension) v = kRunnerMaxDimension;
  return v;
}

UINT32 FindOpbSlot(const Iris2Session& sess, UINT32 iova) {
  for (UINT32 i = 0; i < sess.out_count && i < kDevMaxOutputBuffers; ++i) {
    if (sess.out_bufs[i].valid != 0u && sess.out_bufs[i].iova == iova) return i;
  }
  return kDevMaxOutputBuffers;
}

}  // namespace

VOID Iris2SessionRunner::Init(Iris2Device* device) {
  device_ = device;
  session_ = nullptr;
  // v154: a zeroed stage is the "nothing staged" state, so a .bss runner needs no
  // constructor and Close() can always discard it.
  memset(&stage_, 0, sizeof(stage_));
  begin_ = 0u;
  begin_codec_ = 0u;
  begin_width_ = 0u;
  begin_height_ = 0u;
  begin_floor_ = 0u;
  begin_ext_ = 0u;
  open_ = 0u;
  codec_ = 0u;
  width_ = 0u;
  height_ = 0u;
  frames_decoded_ = 0u;
  in_size_ = 0u;
  opb_count_ = 0u;
  held_mask_ = 0u;
  held_count_ = 0u;
  input_floor_ = kRunnerDefaultInputFloor;
  external_opb_ = 0u;
}

VOID Iris2SessionRunner::SetInputFloor(UINT32 bytes) {
  if (bytes != 0u) input_floor_ = bytes;
}

VOID Iris2SessionRunner::DropHeld(const char* why) {
  if (held_count_ != 0u && device_ != nullptr) {
    device_->Log("runner: dropping %u held frame(s): %s", (unsigned)held_count_,
                 (why != nullptr) ? why : "output pool reset");
  }
  held_mask_ = 0u;
  held_count_ = 0u;
}

INT32 Iris2SessionRunner::AbortOpen(INT32 rc, const char* step) {
  if (device_ != nullptr) {
    device_->Log("runner: open step %s failed rc=%d; unwinding", (step != nullptr) ? step : "?",
                 (int)rc);
  }
  Close();
  return rc;
}

INT32 Iris2SessionRunner::OpenBegin(UINT32 codec_hfi, UINT32 initial_width,
                                    UINT32 initial_height, BOOL external_opb) {
  if (device_ == nullptr) return kRunnerErrBadArg;
  if (open_ != 0u || begin_ != 0u) {
    device_->Log("runner: Open on an already open session");
    return kRunnerErrState;
  }
  if (codec_hfi != codec::kH264 && codec_hfi != codec::kHevc) {
    device_->Log("runner: codec 0x%x is neither H.264 nor HEVC", (unsigned)codec_hfi);
    return kRunnerErrUnsupported;
  }
  if (!device_->hw_present()) {
    device_->Log("runner: no hardware transport installed");
    return kDevErrNoTransport;
  }
  device_->DiscardSessionBuffers(&stage_);
  const UINT32 w = ClampDimension(initial_width, kRunnerDefaultWidth);
  const UINT32 h = ClampDimension(initial_height, kRunnerDefaultHeight);
  begin_codec_ = codec_hfi;
  begin_width_ = w;
  begin_height_ = h;
  begin_ext_ = external_opb ? 1u : 0u;
  begin_floor_ = (input_floor_ > kRunnerMinInputFloor) ? input_floor_ : kRunnerMinInputFloor;
  begin_ = 1u;
  /* v154: the slow half.  Nothing here touches Iris2Smmu, the HFI queues or the session
   * table, so it runs with no hardware lock held and cannot disturb a sibling stream. */
  if (!device_->CanStageSessionBuffers()) {
    return kRunnerOk;  // transport cannot split: OpenFinish() uses PrepareBuffers()
  }
  SessionBufferPlan plan;
  ComputeSessionPlan(codec_hfi, w, h, external_opb, begin_floor_, &plan);
  const INT32 src = device_->StageSessionBuffers(plan, &stage_);
  if (src != kDevOk) {
    begin_ = 0u;
    device_->DiscardSessionBuffers(&stage_);
    device_->Log("runner: staging %ux%u session buffers failed rc=%d", (unsigned)w,
                 (unsigned)h, (int)src);
    return src;
  }
  return kRunnerOk;
}

INT32 Iris2SessionRunner::OpenFinish() {
  if (device_ == nullptr) return kRunnerErrBadArg;
  if (begin_ == 0u) {
    device_->Log("runner: OpenFinish without OpenBegin");
    return kRunnerErrState;
  }
  if (open_ != 0u) {
    device_->Log("runner: OpenFinish on an already open session");
    return kRunnerErrState;
  }
  if (!device_->booted()) {
    const INT32 brc = device_->Boot();
    if (brc != kDevOk) {
      device_->Log("runner: lazy boot failed rc=%d", (int)brc);
      return AbortOpen(brc, "Boot");
    }
  }
  // If this runner still held a half-dead session handle from an earlier failure, unwind it first.
  if (session_ != nullptr) {
    (VOID)device_->CloseSession(session_);
    session_ = nullptr;
  }

  const UINT32 codec_hfi = begin_codec_;
  const UINT32 w = begin_width_;
  const UINT32 h = begin_height_;
  const BOOL external_opb = (begin_ext_ != 0u);
  const UINT32 floor_bytes = begin_floor_;

  // v153: OpenSessionOn claims a free slot in device_->sessions[] with a unique monotonic sid.
  // Sibling sessions already running on the device stay untouched.
  INT32 rc = device_->OpenSessionOn(codec_hfi, w, h, external_opb, &session_);
  if (rc != kDevOk) return AbortOpen(rc, "OpenSession");
  rc = device_->ConfigureDecode(session_);
  if (rc != kDevOk) return AbortOpen(rc, "ConfigureDecode");
  /* v154: with pages already prepared outside the lock, only the SMMU page-table writes and
   * the slot registration happen here - microseconds to a millisecond instead of 0.7-1.0 s.
   * The transport that cannot split falls back to the v153 all-in-one call. */
  if (stage_.staged != 0u) {
    rc = device_->CommitSessionBuffers(session_, &stage_);
    if (rc != kDevOk) return AbortOpen(rc, "CommitBuffers");
  } else {
    rc = device_->PrepareBuffers(session_, floor_bytes);
    if (rc != kDevOk) return AbortOpen(rc, "PrepareBuffers");
  }
  rc = device_->LoadResources(session_);
  if (rc != kDevOk) return AbortOpen(rc, "LoadResources");
  rc = device_->Start(session_);
  if (rc != kDevOk) return AbortOpen(rc, "Start");
  rc = device_->SubmitAllOutputs(session_);
  if (rc != kDevOk) return AbortOpen(rc, "SubmitAllOutputs");

  open_ = 1u;
  begin_ = 0u;
  device_->DiscardSessionBuffers(&stage_);  // empty after a successful commit
  codec_ = codec_hfi;
  external_opb_ = external_opb ? 1u : 0u;
  width_ = (session_->frame_width != 0u) ? session_->frame_width : w;
  height_ = (session_->frame_height != 0u) ? session_->frame_height : h;
  frames_decoded_ = 0u;
  held_mask_ = 0u;
  held_count_ = 0u;
  opb_count_ = session_->out_count;
  in_size_ = 0u;
  if (session_->in_count != 0u && session_->in_bufs[0].valid != 0u) {
    in_size_ = session_->in_bufs[0].size;
  }
  device_->Log("runner: open codec=0x%x %ux%u opb=%u x %u (declared %u, ext=%u) in=%u x %u "
               "stride=%u scanlines=%u y_bytes=%u sid=%u",
               (unsigned)codec_, (unsigned)width_, (unsigned)height_,
               (unsigned)session_->out_count, (unsigned)session_->out_size,
               (unsigned)session_->opb_declared_count, (unsigned)external_opb_,
               (unsigned)session_->in_count, (unsigned)in_size_,
               (unsigned)session_->out_stride, (unsigned)session_->out_scanlines,
               (unsigned)session_->out_y_bytes, (unsigned)session_->sid);
  if (in_size_ == 0u) {
    device_->Log("runner: no input buffer after PrepareBuffers(); every frame will be "
                 "refused as too large");
  }
  return kRunnerOk;
}

INT32 Iris2SessionRunner::Open(UINT32 codec_hfi, UINT32 initial_width,
                               UINT32 initial_height, BOOL external_opb) {
  const INT32 brc = OpenBegin(codec_hfi, initial_width, initial_height, external_opb);
  if (brc != kRunnerOk) return brc;
  return OpenFinish();
}

INT32 Iris2SessionRunner::DecodeFrame(const UINT8* annexb, UINT32 annexb_len,
                                      UINT32 frame_index, UINT32 timeout_ms,
                                      RunnerDecodedFrame* out) {
  if (out == nullptr) return kRunnerErrBadArg;
  memset(out, 0, sizeof(*out));
  if (device_ == nullptr) return kRunnerErrBadArg;
  if (open_ == 0u || session_ == nullptr) return kRunnerErrClosed;
  if (annexb == nullptr || annexb_len == 0u) return kRunnerErrBadArg;
  if (annexb_len > in_size_) {
    device_->Log("runner: frame %u is %u bytes but the ETB buffer is %u; refusing",
                 (unsigned)frame_index, (unsigned)annexb_len, (unsigned)in_size_);
    return kRunnerErrInputTooLarge;
  }
  if (session_->session_state != state::kRunning) {
    device_->Log("runner: sid=%u decode with the session in state %u",
                 (unsigned)session_->sid, (unsigned)session_->session_state);
    return kRunnerErrState;
  }

  UINT32 fbd_before = session_->fbd_frames;
  const UINT32 ebd_before = session_->ebd;
  const UINT32 sys_err_before = device_->stats.sys_error;
  const UINT32 sess_err_before = session_->session_error;
  const UINT32 out_count_before = session_->out_count;

  if (external_opb_ != 0u && session_->out_count != 0u &&
      (session_->opb_in_flight_mask & 1u) == 0u) {
    const INT32 orc = device_->SubmitOutput(session_, 0u);
    if (orc != kDevOk) {
      device_->Log("runner: presenting the internal fallback OPB failed rc=%d", (int)orc);
      return orc;
    }
  }

  INT32 rc = device_->SubmitInput(session_, annexb, annexb_len, 0u, frame_index);
  if (rc != kDevOk) {
    if (rc == kDevErrNoSpace) return kRunnerErrInputTooLarge;
    device_->Log("runner: ETB submit failed rc=%d", (int)rc);
    return rc;
  }

  if (timeout_ms == 0u) timeout_ms = kRunnerDefaultTimeoutMs;
  UINT64 remaining_us = static_cast<UINT64>(timeout_ms) * 1000ull;
  UINT32 slices = 0u;
  BOOL got = false;
  UINT32 stale = 0u;
  while (remaining_us > 0u && slices < kRunnerMaxSlices) {
    const UINT64 slice =
        (remaining_us < kRunnerPollSliceUs) ? remaining_us : kRunnerPollSliceUs;
    (VOID)device_->PumpUntil(&session_->fbd_frames, fbd_before + 1u,
                             static_cast<UINT32>(slice), false);
    slices++;
    if (session_->fbd_frames > fbd_before) {
      const UINT32 fbd_tag = session_->fbd_timestamp_lo;
      if (fbd_tag == 0u || fbd_tag == frame_index) {
        got = true;
        break;
      }
      const UINT32 stale_slot = FindOpbSlot(*session_, session_->fbd_packet_buffer);
      stale++;
      if (stale <= 4u) {
        device_->Log("runner: late FBD tag=0x%08x while waiting for frame %u; returning "
                     "slot %d sid=%u",
                     (unsigned)fbd_tag, (unsigned)frame_index,
                     (stale_slot < kDevMaxOutputBuffers) ? (int)stale_slot : -1,
                     (unsigned)session_->sid);
      }
      if (stale_slot < kDevMaxOutputBuffers &&
          (held_mask_ & (1u << stale_slot)) == 0u) {
        const INT32 orc = device_->SubmitOutput(session_, stale_slot);
        if (orc != kDevOk && stale <= 4u) {
          device_->Log("runner: re-presenting late OPB slot %u failed rc=%d",
                       (unsigned)stale_slot, (int)orc);
        }
      }
      fbd_before = session_->fbd_frames;
    }
    if (session_->session_state == state::kError || device_->stats.sys_error != sys_err_before ||
        session_->session_error != sess_err_before) {
      device_->Log("runner: sid=%u firmware error while decoding frame %u (session_error=%u "
                   "sys_error=%u last_error=0x%08x)",
                   (unsigned)session_->sid, (unsigned)frame_index,
                   (unsigned)(session_->session_error - sess_err_before),
                   (unsigned)(device_->stats.sys_error - sys_err_before),
                   (unsigned)session_->last_error);
      return kRunnerErrFirmware;
    }
    remaining_us -= slice;
  }
  if (!got) {
    device_->Log("runner: no FBD(OPB) for frame %u within %u ms (slices=%u) "
                 "stale=%u ebd_delta=%u fbd_frames=%u seq_changed=%u last_error=0x%08x sid=%u",
                 (unsigned)frame_index, (unsigned)timeout_ms,
                 (unsigned)slices, (unsigned)stale,
                 (unsigned)(session_->ebd - ebd_before),
                 (unsigned)session_->fbd_frames,
                 (unsigned)session_->seq_changed,
                 (unsigned)session_->last_error, (unsigned)session_->sid);
    device_->stats.queue_timeouts++;
    return kRunnerErrTimeout;
  }

  if (session_->out_count != out_count_before) {
    device_->Log("runner: opb pool resized %u -> %u; dropping %u held frame(s) sid=%u",
                 (unsigned)out_count_before,
                 (unsigned)session_->out_count, (unsigned)held_count_,
                 (unsigned)session_->sid);
    held_mask_ = 0u;
    held_count_ = 0u;
    opb_count_ = session_->out_count;
  }

  const UINT32 slot = FindOpbSlot(*session_, session_->fbd_packet_buffer);
  if (slot >= kDevMaxOutputBuffers) {
    device_->Log("runner: sid=%u FBD iova=0x%08x matched no OPB slot (out_count=%u)",
                 (unsigned)session_->sid, (unsigned)session_->fbd_packet_buffer,
                 (unsigned)session_->out_count);
    return kRunnerErrNoFrame;
  }
  const DmaBuffer& buf = session_->out_bufs[slot];
  if (buf.valid == 0u || buf.va == nullptr) {
    device_->Log("runner: OPB slot %u has no mapped host VA", (unsigned)slot);
    return kRunnerErrNoFrame;
  }

  const UINT32 w = (session_->fbd_width != 0u)
                       ? session_->fbd_width
                       : ((width_ != 0u) ? width_ : session_->width);
  const UINT32 h = (session_->fbd_height != 0u)
                       ? session_->fbd_height
                       : ((height_ != 0u) ? height_ : session_->height);
  const UINT32 stride =
      (session_->out_stride >= w) ? session_->out_stride : AlignPlane(w);
  const UINT32 scanlines =
      (session_->out_scanlines >= h) ? session_->out_scanlines : AlignScanlines(h);

  {
    UINT32 used_bytes = stride * scanlines + ((h + 1u) / 2u) * stride;
    if (used_bytes > buf.size) used_bytes = buf.size;
    device_->CacheMaintainRange(&buf, used_bytes);
  }

  out->va = static_cast<const UINT8*>(buf.va);
  out->size = buf.size;
  out->y_stride = stride;
  out->y_scanlines = scanlines;
  out->width = w;
  out->height = h;
  out->opb_slot = slot;
  out->frame_index = frame_index;

  held_mask_ |= (1u << slot);
  held_count_++;
  frames_decoded_++;
  if (external_opb_ == 0u) {
    for (UINT32 i = 0; i < session_->out_count && i < kDevMaxOutputBuffers; ++i) {
      if ((held_mask_ & (1u << i)) != 0u) continue;
      if ((session_->opb_in_flight_mask & (1u << i)) != 0u) continue;
      if (session_->out_bufs[i].valid == 0u) continue;
      (VOID)device_->SubmitOutput(session_, i);
    }
  }
  width_ = (session_->frame_width != 0u) ? session_->frame_width : w;
  height_ = (session_->frame_height != 0u) ? session_->frame_height : h;
  opb_count_ = session_->out_count;
  if (frames_decoded_ <= 4u) {
    device_->Log("runner: sid=%u frame %u opb slot=%u %ux%u stride=%u scanlines=%u size=%u va=%p "
                 "held=%u",
                 (unsigned)session_->sid, (unsigned)frame_index, (unsigned)slot,
                 (unsigned)w, (unsigned)h, (unsigned)stride, (unsigned)scanlines,
                 (unsigned)buf.size, out->va, (unsigned)held_count_);
  }
  return kRunnerOk;
}

INT32 Iris2SessionRunner::DecodeFrameIntoExternal(const UINT8* annexb, UINT32 annexb_len,
                                                  UINT32 frame_index, UINT32 ext_iova,
                                                  UINT32 ext_size, UINT32* out_width,
                                                  UINT32* out_height) {
  if (out_width != nullptr) *out_width = 0u;
  if (out_height != nullptr) *out_height = 0u;
  if (device_ == nullptr) return kRunnerErrBadArg;
  if (open_ == 0u || session_ == nullptr) return kRunnerErrClosed;
  if (external_opb_ == 0u) {
    device_->Log("runner: zero-copy decode on a session opened without external OPB");
    return kRunnerErrState;
  }
  if (annexb == nullptr || annexb_len == 0u || ext_iova == 0u) return kRunnerErrBadArg;
  if (ext_size < session_->out_size || session_->out_size == 0u) {
    device_->Log("runner: external surface %u bytes < %u required; refusing",
                 (unsigned)ext_size, (unsigned)session_->out_size);
    return kRunnerErrSizeMismatch;
  }
  if (annexb_len > in_size_) {
    device_->Log("runner: frame %u is %u bytes but the ETB buffer is %u; refusing",
                 (unsigned)frame_index, (unsigned)annexb_len, (unsigned)in_size_);
    return kRunnerErrInputTooLarge;
  }
  if (session_->session_state != state::kRunning) {
    device_->Log("runner: sid=%u zero-copy decode with the session in state %u",
                 (unsigned)session_->sid, (unsigned)session_->session_state);
    return kRunnerErrState;
  }

  UINT32 fbd_watch = session_->fbd_frames;
  const UINT32 ebd_before = session_->ebd;
  const UINT32 sys_err_before = device_->stats.sys_error;
  const UINT32 sess_err_before = session_->session_error;
  UINT32 insuff_seen = session_->seq_changed_insufficient;
  UINT32 resubmits = 0u;
  UINT32 strays = 0u;

  INT32 rc = device_->SubmitExternalOutput(session_, ext_iova, ext_size, frame_index);
  if (rc != kDevOk) {
    device_->Log("runner: external FTB(OPB) iova=0x%08x failed rc=%d", (unsigned)ext_iova,
                 (int)rc);
    return rc;
  }
  rc = device_->SubmitInput(session_, annexb, annexb_len, 0u, frame_index);
  if (rc != kDevOk) {
    if (rc == kDevErrNoSpace) return kRunnerErrInputTooLarge;
    device_->Log("runner: ETB submit failed rc=%d", (int)rc);
    return rc;
  }

  UINT64 remaining_us = static_cast<UINT64>(kRunnerDefaultTimeoutMs) * 1000ull;
  {
    UINT32 slices = 0u;
    BOOL got = false;
    while (remaining_us > 0u && slices < kRunnerMaxSlices) {
      const UINT64 slice =
          (remaining_us < kRunnerPollSliceUs) ? remaining_us : kRunnerPollSliceUs;
      (VOID)device_->PumpUntil(&session_->fbd_frames, fbd_watch + 1u,
                               static_cast<UINT32>(slice), false);
      slices++;
      if (session_->fbd_frames > fbd_watch) {
        const UINT32 fbd_tag = session_->fbd_timestamp_lo;
        if ((fbd_tag == 0u || fbd_tag == frame_index) &&
            session_->fbd_packet_buffer == ext_iova) {
          got = true;
          break;
        }
        strays++;
        fbd_watch = session_->fbd_frames;
        if (strays <= 4u) {
          device_->Log("runner: sid=%u ext: stray FBD tag=0x%08x iova=0x%08x while waiting for "
                       "frame %u (ours 0x%08x)",
                       (unsigned)session_->sid, (unsigned)fbd_tag,
                       (unsigned)session_->fbd_packet_buffer, (unsigned)frame_index,
                       (unsigned)ext_iova);
        }
      }
      if (!got && session_->seq_changed_insufficient != insuff_seen) {
        insuff_seen = session_->seq_changed_insufficient;
        if (ext_size < session_->out_size) {
          device_->Log("runner: ext: geometry grew to %u bytes during frame %u; surface is "
                       "%u - caller must fall back",
                       (unsigned)session_->out_size, (unsigned)frame_index,
                       (unsigned)ext_size);
          return kRunnerErrSizeMismatch;
        }
        if (resubmits >= 4u) {
          device_->Log("runner: ext: %u re-submissions of the external FTB for frame %u; "
                       "giving up", (unsigned)resubmits, (unsigned)frame_index);
          return kRunnerErrState;
        }
        rc = device_->SubmitExternalOutput(session_, ext_iova, ext_size, frame_index);
        if (rc != kDevOk) {
          device_->Log("runner: ext: re-submitting the external FTB failed rc=%d", (int)rc);
          return rc;
        }
        resubmits++;
      }
      if (session_->session_state == state::kError ||
          device_->stats.sys_error != sys_err_before ||
          session_->session_error != sess_err_before) {
        device_->Log("runner: sid=%u firmware error while zero-copy decoding frame %u "
                     "(session_error=%u sys_error=%u last_error=0x%08x)",
                     (unsigned)session_->sid, (unsigned)frame_index,
                     (unsigned)(session_->session_error - sess_err_before),
                     (unsigned)(device_->stats.sys_error - sys_err_before),
                     (unsigned)session_->last_error);
        return kRunnerErrFirmware;
      }
      remaining_us -= slice;
    }
    if (!got) {
      device_->Log("runner: sid=%u no FBD(OPB) for external frame %u within %u ms (slices=%u "
                   "strays=%u ebd_delta=%u resubmits=%u last_error=0x%08x)",
                   (unsigned)session_->sid, (unsigned)frame_index,
                   (unsigned)kRunnerDefaultTimeoutMs, (unsigned)slices, (unsigned)strays,
                   (unsigned)(session_->ebd - ebd_before), (unsigned)resubmits,
                   (unsigned)session_->last_error);
      device_->stats.queue_timeouts++;
      return kRunnerErrTimeout;
    }
  }

  const UINT32 w = (session_->fbd_width != 0u)
                       ? session_->fbd_width
                       : ((width_ != 0u) ? width_ : session_->width);
  const UINT32 h = (session_->fbd_height != 0u)
                       ? session_->fbd_height
                       : ((height_ != 0u) ? height_ : session_->height);
  if (out_width != nullptr) *out_width = w;
  if (out_height != nullptr) *out_height = h;
  frames_decoded_++;
  width_ = (session_->frame_width != 0u) ? session_->frame_width : w;
  height_ = (session_->frame_height != 0u) ? session_->frame_height : h;
  opb_count_ = session_->out_count;
  if (frames_decoded_ <= 4u) {
    device_->Log("runner: ext frame %u iova=0x%08x %ux%u filled=%u resubmits=%u sid=%u",
                 (unsigned)frame_index,
                 (unsigned)session_->fbd_packet_buffer, (unsigned)w, (unsigned)h,
                 (unsigned)session_->fbd_filled, (unsigned)resubmits,
                 (unsigned)session_->sid);
  }
  return kRunnerOk;
}

VOID Iris2SessionRunner::ReleaseFrame(UINT32 opb_slot) {
  if (device_ == nullptr || open_ == 0u || session_ == nullptr) return;
  if (opb_slot >= kDevMaxOutputBuffers) return;
  const UINT32 bit = 1u << opb_slot;
  if ((held_mask_ & bit) == 0u) return;
  held_mask_ &= ~bit;
  if (held_count_ != 0u) held_count_--;
  if (external_opb_ != 0u) {
    device_->Log("runner: ext session: fallback slot %u returned to the pool (not "
                 "re-queued)", (unsigned)opb_slot);
    return;
  }
  if (opb_slot >= session_->out_count) {
    device_->Log("runner: release slot %u outside the %u-slot pool",
                 (unsigned)opb_slot, (unsigned)session_->out_count);
    return;
  }
  const INT32 rc = device_->SubmitOutput(session_, opb_slot);
  if (rc != kDevOk) {
    device_->Log("runner: re-queue FTB(OPB) slot=%u failed rc=%d", (unsigned)opb_slot, (int)rc);
    return;
  }
  if (frames_decoded_ <= 4u) {
    device_->Log("runner: re-queued FTB(OPB) slot=%u held=%u", (unsigned)opb_slot,
                 (unsigned)held_count_);
  }
}

INT32 Iris2SessionRunner::Flush() {
  if (device_ == nullptr) return kRunnerErrBadArg;
  if (open_ == 0u || session_ == nullptr) return kRunnerErrClosed;
  DropHeld("FLUSH_ALL returned every in-flight FTB");
  const INT32 rc = device_->Flush(session_, flush::kAll);
  if (rc != kDevOk) {
    device_->Log("runner: FLUSH_ALL failed rc=%d", (int)rc);
    return rc;
  }
  opb_count_ = session_->out_count;
  if (session_->session_state == state::kRunning) {
    const INT32 orc = device_->SubmitAllOutputs(session_);
    if (orc != kDevOk) {
      device_->Log("runner: re-presenting outputs after flush failed rc=%d", (int)orc);
      return orc;
    }
  }
  device_->Log("runner: sid=%u flushed; opb=%u dpb=%u slots re-presented as FTB",
               (unsigned)session_->sid, (unsigned)session_->out_count,
               (unsigned)session_->dpb_count);
  return kRunnerOk;
}

VOID Iris2SessionRunner::Close() {
  /* v154: a stage that never reached OpenFinish() owns IOKit pages, not SMMU mappings, so
   * it is released here - no lock needed and no mapping to tear down - and a failed open
   * therefore leaks neither a descriptor nor a page. */
  if (device_ != nullptr) {
    device_->DiscardSessionBuffers(&stage_);
  } else {
    memset(&stage_, 0, sizeof(stage_));
  }
  begin_ = 0u;
  begin_codec_ = 0u;
  begin_width_ = 0u;
  begin_height_ = 0u;
  begin_floor_ = 0u;
  begin_ext_ = 0u;
  if (device_ != nullptr && session_ != nullptr) {
    const BOOL live = (session_->sid != 0u) || (session_->session_state != state::kIdle) ||
                      (open_ != 0u);
    if (live) {
      const UINT32 closing_sid = session_->sid;
      (VOID)device_->Stop(session_);
      (VOID)device_->ReleaseResources(session_);
      (VOID)device_->CloseSession(session_);
      device_->Log("runner: closed sid=%u", (unsigned)closing_sid);
    }
  }
  session_ = nullptr;
  open_ = 0u;
  codec_ = 0u;
  width_ = 0u;
  height_ = 0u;
  frames_decoded_ = 0u;
  in_size_ = 0u;
  opb_count_ = 0u;
  held_mask_ = 0u;
  held_count_ = 0u;
  external_opb_ = 0u;
}

}  // namespace dagu_video
