// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2EncSelfTest.cpp - NV12 test pattern, Annex-B NAL scan, and the end-to-end
 * hardware-encode (+ loopback decode) self-test.
 *
 * Everything here is a pure function or a straight sequence of device calls, so the host
 * test drives the same code that runs on the dagu.  The two scratch buffers are .bss
 * arrays, which is what keeps the kernel caller off its 16 KiB stack.
 */
#include "Iris2EncSelfTest.h"
// Crc32 / Crc32Update: one CRC implementation for every self-test in this package.
#include "Iris2SelfTest.h"
// ComputeLinearNv12Geometry512 / PlaneGeometry: the pattern buffer is bound against the
// ALIGNED geometry the session declares, which is what Iris2BufferCalc.h computes.
#include "Iris2BufferCalc.h"

#include <string.h>

namespace dagu_video {

using namespace iris2;

namespace {

// 8 vertical SMPTE-like bars, TV range.  Both planes are non-zero on purpose: a
// stride-confused or half-written frame must not be able to look like "neutral grey".
const UINT8 kBarLuma[8] = {235u, 210u, 170u, 145u, 106u, 81u, 41u, 16u};
const UINT8 kBarCb[8] = {128u, 100u, 180u, 90u, 160u, 110u, 140u, 128u};
const UINT8 kBarCr[8] = {128u, 180u, 90u, 140u, 100u, 170u, 120u, 128u};

// NV12 test pattern for one frame.  See the header for the contract.
UINT32 BarIndex(UINT32 x, UINT32 width) {
  if (width == 0u) return 0u;
  const UINT32 bar = (x * 8u) / width;
  return (bar < 8u) ? bar : 7u;
}

VOID SetReason(CHAR8* out, const CHAR8* text) {
  if (out == nullptr || text == nullptr) return;
  UINT32 i = 0u;
  while (text[i] != '\0' && i < 95u) {
    out[i] = text[i];
    ++i;
  }
  out[i] = '\0';
}

// Measure the visible bytes of one NV12 plane: `rows` rows of `width` bytes, `stride`
// apart, starting at `offset` inside `buf`.  Returns false when the plane does not fit -
// the same bound check the decode self-test makes, so a geometry mismatch fails loudly.
BOOL MeasurePlane(const DmaBuffer& buf, UINT32 offset, UINT32 stride, UINT32 rows,
                  UINT32 width, UINT32* out_nonzero, UINT32* out_crc) {
  if (buf.va == nullptr || out_nonzero == nullptr || out_crc == nullptr) return false;
  if (rows == 0u || width == 0u || stride < width) return false;
  const UINT64 need = static_cast<UINT64>(offset) +
                      static_cast<UINT64>(rows - 1u) * stride + width;
  if (need > buf.size) return false;
  const UINT8* base = static_cast<const UINT8*>(buf.va);
  UINT32 nonzero = 0u;
  UINT32 crc = 0xFFFFFFFFu;
  for (UINT32 row = 0; row < rows; ++row) {
    const UINT8* line = base + offset + static_cast<UINT64>(row) * stride;
    for (UINT32 x = 0; x < width; ++x) {
      if (line[x] != 0u) nonzero++;
    }
    crc = Crc32Update(crc, line, width);
  }
  *out_nonzero = nonzero;
  *out_crc = crc ^ 0xFFFFFFFFu;
  return true;
}

// The output buffer an FBD named, or null when no slot matches.
const DmaBuffer* FindOutBuffer(const Iris2Session* s, UINT32 iova) {
  for (UINT32 i = 0; i < s->out_count && i < kDevMaxOutputBuffers; ++i) {
    if (s->out_bufs[i].valid != 0u && s->out_bufs[i].iova == iova) return &s->out_bufs[i];
  }
  return nullptr;
}

}  // namespace

VOID DefaultEncSelfTestOptions(UINT32 codec_in, UINT32 width, UINT32 height,
                               EncSelfTestOptions* out) {
  if (out == nullptr) return;
  memset(out, 0, sizeof(*out));
  out->codec = (codec_in == codec::kHevc) ? codec::kHevc : codec::kH264;
  out->width = (width != 0u) ? width : 128u;
  out->height = (height != 0u) ? height : 128u;
  out->frame_count = 4u;
  out->fps = 30u;
  out->bitrate = 0u;  // resolved by ConfigureEncode's default (resolution based)
  out->use_stride_128 = 0u;
  out->run_loopback_decode = 1u;
}

VOID FillEncodeTestPatternNv12(UINT8* dst, UINT32 width, UINT32 height, UINT32 stride,
                               UINT32 y_bytes, UINT32 frame_idx) {
  if (dst == nullptr || width == 0u || height == 0u || stride < width) return;

  // The bright block walks 16 px right per frame and wraps; at 128 px wide that alone
  // makes four consecutive frames differ.  Its size scales with the picture so it stays
  // visible at 1080p.
  UINT32 block_w = width / 4u;
  UINT32 block_h = height / 4u;
  if (block_w < 8u) block_w = 8u;
  if (block_h < 8u) block_h = 8u;
  const UINT32 block_x = (frame_idx * 16u) % width;
  const UINT32 block_y = (frame_idx * 8u) % height;
  // A per-frame luma offset on the bars themselves: small, TV-range safe, and enough
  // that frame n and frame n+1 cannot produce identical slices anywhere.
  const UINT32 bar_delta = (frame_idx & 3u);

  for (UINT32 y = 0; y < height; ++y) {
    UINT8* row = dst + static_cast<UINT64>(y) * stride;
    for (UINT32 x = 0; x < width; ++x) {
      UINT32 luma = kBarLuma[BarIndex(x, width)] + bar_delta;
      if (luma > 235u) luma = 235u;
      const BOOL in_block = (block_y <= y && y < block_y + block_h) &&
                            (block_x <= x && x < block_x + block_w);
      if (in_block) {
        // Brighter than every bar, and modulated so the block's interior is textured
        // (a flat block would code to almost nothing and hide a truncated FBD).
        luma = 200u + ((x + y + frame_idx) & 0x1Fu);
        if (luma > 235u) luma = 235u;
      }
      row[x] = static_cast<UINT8>(luma);
    }
  }

  UINT8* uv = dst + y_bytes;
  const UINT32 uv_rows = height / 2u;
  const UINT32 uv_delta = (frame_idx & 3u);
  for (UINT32 y = 0; y < uv_rows; ++y) {
    UINT8* row = uv + static_cast<UINT64>(y) * stride;
    for (UINT32 x = 0; x < width; x += 2u) {
      const UINT32 bar = BarIndex(x, width);
      UINT32 cb = kBarCb[bar] + uv_delta;
      UINT32 cr = kBarCr[bar] + uv_delta;
      if (cb > 240u) cb = 240u;
      if (cr > 240u) cr = 240u;
      row[x] = static_cast<UINT8>(cb);  // NV12: Cb in the even byte
      if (x + 1u < width) row[x + 1u] = static_cast<UINT8>(cr);
    }
  }
}

BOOL ScanAnnexBNals(const UINT8* data, UINT32 size, UINT32 codec_in, EncNalStats* out) {
  if (out == nullptr) return false;
  memset(out, 0, sizeof(*out));
  out->first_nal_offset = 0xFFFFFFFFu;
  if (data == nullptr || size < 4u) return false;

  const BOOL hevc = (codec_in == codec::kHevc);
  UINT32 i = 0u;
  while (i + 2u < size) {
    if (data[i] == 0x00u && data[i + 1u] == 0x00u && data[i + 2u] == 0x01u) {
      const UINT32 header_at = i + 3u;
      if (out->first_nal_offset == 0xFFFFFFFFu) out->first_nal_offset = i;
      if (header_at >= size) {
        out->malformed = 1u;
        break;
      }
      const UINT32 header = data[header_at];
      const UINT32 type = hevc ? ((header >> 1) & 0x3Fu) : (header & 0x1Fu);
      out->nal_count++;
      if (hevc) {
        if (type == 32u) {
          out->has_vps = 1u;
        } else if (type == 33u) {
          out->has_sps = 1u;
        } else if (type == 34u) {
          out->has_pps = 1u;
        } else if (type == 19u || type == 20u) {
          out->has_idr = 1u;
          out->idr_count++;
        } else if (type <= 1u) {
          out->nonidr_count++;
        }
      } else {
        if (type == 7u) {
          out->has_sps = 1u;
        } else if (type == 8u) {
          out->has_pps = 1u;
        } else if (type == 5u) {
          out->has_idr = 1u;
          out->idr_count++;
        } else if (type == 1u) {
          out->nonidr_count++;
        }
      }
      // A 4-byte start code has one extra zero before the 3-byte pattern; step over
      // whatever prefix this NAL actually used.
      i = header_at + 1u;
      continue;
    }
    i++;
  }
  // Second pass, config bytes only: the span between two start codes is exactly one
  // NAL, so a parameter set's wire length is known once the next start code is found.
  out->codec_config_bytes = 0u;
  if (out->has_sps != 0u || out->has_pps != 0u || out->has_vps != 0u) {
    UINT32 j = 0u;
    UINT32 start = 0xFFFFFFFFu;
    while (j + 2u < size) {
      if (data[j] == 0x00u && data[j + 1u] == 0x00u && data[j + 2u] == 0x01u) {
        if (start != 0xFFFFFFFFu) {
          const UINT32 ht = j + 3u;
          if (ht < size) {
            const UINT32 h = data[ht];
            const UINT32 t = hevc ? ((h >> 1) & 0x3Fu) : (h & 0x1Fu);
            const BOOL cfg = hevc ? (t == 32u || t == 33u || t == 34u)
                                  : (t == 7u || t == 8u);
            if (cfg) out->codec_config_bytes += j - start;
          }
        }
        start = j;
        j += 3u;
        continue;
      }
      j++;
    }
  }
  return out->nal_count != 0u;
}

namespace {

// Present the FTBs, encode `count` frames, and keep frame 0's bitstream.
INT32 EncodeFrames(Iris2Device* device, UINT32 slot, const EncSelfTestOptions& opt,
                   const EncodeConfig& cfg, const EncodeSessionPlan& plan,
                   UINT8* pattern, UINT8* idr_buf, UINT32 idr_cap,
                   EncSelfTestResult* out) {
  const UINT32 frames = (opt.frame_count != 0u) ? opt.frame_count : 4u;
  for (UINT32 i = 0; i < frames; ++i) {
    FillEncodeTestPatternNv12(pattern, cfg.width, cfg.height, plan.in_stride,
                              plan.in_y_bytes, i);
    const UINT8* y = pattern;
    const UINT8* uv = pattern + plan.in_y_bytes;
    const BOOL capture = (i == 0u) ? true : false;
    EncodedFrameInfo info;
    memset(&info, 0, sizeof(info));
    INT32 rc = device->EncodeFrameOn(slot, y, plan.in_stride, uv, plan.in_stride,
                                     0xE0000000u + i, 0u, capture ? idr_buf : nullptr,
                                     capture ? idr_cap : 0u, &info, 2000u);
    if (rc == kDevErrNoSpace && capture) {
      // The keyframe did not fit the capture buffer.  The ENCODE still worked, so the
      // frame is re-submitted without a copy: only the loopback is lost, and the run
      // says so instead of failing.
      device->Log("enctest: frame 0 exceeds the %u-byte capture buffer; "
                  "re-encoding without a copy", (unsigned)idr_cap);
      out->idr_truncated = 1u;
      rc = device->EncodeFrameOn(slot, y, plan.in_stride, uv, plan.in_stride,
                                 0xE0000000u + i, 0u, nullptr, 0u, &info, 2000u);
    }
    if (rc != kDevOk) {
      out->last_rc = rc;
      return rc;
    }
    out->frames_encoded++;
    out->total_bytes += info.filled_len;
    if (i == 0u) {
      out->idr_bytes = info.filled_len;
      if (out->idr_truncated == 0u && info.filled_len != 0u) {
        out->idr_crc32 = Crc32(idr_buf, info.filled_len);
        EncNalStats nals;
        if (ScanAnnexBNals(idr_buf, info.filled_len, cfg.codec, &nals)) {
          out->has_sps = nals.has_sps;
          out->has_pps = nals.has_pps;
          out->has_vps = nals.has_vps;
          out->has_idr = nals.has_idr;
          device->Log("enctest: idr nals=%u sps=%u pps=%u vps=%u idr=%u cfg_bytes=%u "
                      "first_at=%d",
                      (unsigned)nals.nal_count, (unsigned)nals.has_sps,
                      (unsigned)nals.has_pps, (unsigned)nals.has_vps,
                      (unsigned)nals.has_idr, (unsigned)nals.codec_config_bytes,
                      (int)nals.first_nal_offset);
        }
      }
    }
  }
  return kDevOk;
}

// Decode `idr` on a fresh decode session and measure the frame that comes out.
INT32 LoopbackDecode(Iris2Device* device, UINT32 codec_in, UINT32 width, UINT32 height,
                     const UINT8* idr, UINT32 len, EncSelfTestResult* out) {
  Iris2Session* s = nullptr;
  const UINT32 fbd_before = device->counters().fbd_frames;
  INT32 rc = device->OpenSessionOn(codec_in, width, height, false, &s);
  if (rc != kDevOk) {
    SetReason(out->reason, "loopback OpenSession failed");
    return rc;
  }
  rc = device->ConfigureDecode(s);
  if (rc == kDevOk) rc = device->PrepareBuffers(s, len);
  if (rc == kDevOk) rc = device->LoadResources(s);
  if (rc == kDevOk) rc = device->Start(s);
  if (rc == kDevOk) rc = device->SubmitAllOutputs(s);
  if (rc == kDevOk) rc = device->SubmitInput(s, idr, len, flags::kEos, 0xE0DE0001u);
  if (rc == kDevOk) rc = device->PumpUntil(&device->stats.fbd_frames, fbd_before + 1u,
                                          5000000u);
  if (rc != kDevOk) {
    SetReason(out->reason, "loopback decode produced no FBD");
    (VOID)device->Stop(s);
    (VOID)device->ReleaseResources(s);
    (VOID)device->CloseSession(s);
    return rc;
  }
  {
    const DmaBuffer* frame = FindOutBuffer(s, s->fbd_packet_buffer);
    if (frame == nullptr) {
      SetReason(out->reason, "loopback FBD matched no output buffer");
      rc = kDevErrNoMemory;
    } else {
      // The OPB is pageable memory: invalidate before reading what the firmware wrote.
      device->CacheMaintain(frame);
      const UINT32 fw = (s->fbd_width != 0u) ? s->fbd_width : width;
      const UINT32 fh = (s->fbd_height != 0u) ? s->fbd_height : height;
      const UINT32 stride = (s->out_stride >= fw) ? s->out_stride : fw;
      const UINT32 y_tight = stride * fh;
      const UINT32 uv_offset = (s->out_y_bytes >= y_tight) ? s->out_y_bytes : y_tight;
      if (!MeasurePlane(*frame, 0u, stride, fh, fw, &out->loopback_y_nonzero,
                        &out->loopback_y_crc32)) {
        SetReason(out->reason, "loopback luma plane exceeds the mapping");
        rc = kDevErrNoSpace;
      } else if (!MeasurePlane(*frame, uv_offset, stride, fh / 2u, fw,
                               &out->loopback_uv_nonzero, &out->loopback_uv_crc32)) {
        SetReason(out->reason, "loopback chroma plane exceeds the mapping");
        rc = kDevErrNoSpace;
      } else {
        rc = kDevOk;
      }
    }
  }
  (VOID)device->Stop(s);
  (VOID)device->ReleaseResources(s);
  (VOID)device->CloseSession(s);
  return rc;
}

// Two .bss buffers: one NV12 frame and the captured keyframe.  File-scope POD arrays,
// so this TU contributes no static constructor.
UINT8 g_enc_pattern[kEncSelfTestFrameMax];
UINT8 g_enc_idr[kEncSelfTestIdrMax];

}  // namespace

INT32 RunEncodeSelfTest(Iris2Device* device, const EncSelfTestOptions& opt_in,
                        EncSelfTestResult* out) {
  if (device == nullptr || out == nullptr) return kDevErrBadArg;
  memset(out, 0, sizeof(*out));
  SetReason(out->reason, "not started");

  EncSelfTestOptions opt;
  DefaultEncSelfTestOptions(opt_in.codec, opt_in.width, opt_in.height, &opt);
  if (opt_in.frame_count != 0u) opt.frame_count = opt_in.frame_count;
  if (opt_in.fps != 0u) opt.fps = opt_in.fps;
  opt.bitrate = opt_in.bitrate;
  opt.use_stride_128 = opt_in.use_stride_128;
  opt.run_loopback_decode = opt_in.run_loopback_decode;
  out->codec = opt.codec;
  out->width = opt.width;
  out->height = opt.height;
  out->use_stride_128 = opt.use_stride_128;
  out->last_rc = kDevOk;

  if (!device->booted()) {
    device->Log("enctest: device is not booted (dagu-video bit0 or video.bringup)");
    SetReason(out->reason, "device not booted");
    out->last_rc = kDevErrNotReady;
    return kDevErrNotReady;
  }
  if (opt.width < 96u || opt.height < 96u) {
    // The same floor the decoder enforces: IRIS2 answers SESSION_ERROR 0x1008 below it.
    SetReason(out->reason, "resolution below the 96x96 hardware minimum");
    out->last_rc = kDevErrBadArg;
    device->Log("enctest: %ux%u is below the 96x96 hardware minimum", (unsigned)opt.width,
                (unsigned)opt.height);
    return kDevErrBadArg;
  }
  // Bound the pattern buffer against the ALIGNED geometry the session will actually
  // declare (512 layout, the larger of the two), not against a tightly-packed frame.
  {
    const PlaneGeometry worst = ComputeLinearNv12Geometry512(opt.width, opt.height);
    const UINT64 need = static_cast<UINT64>(worst.total_bytes);
    if (need > kEncSelfTestFrameMax) {
      SetReason(out->reason, "resolution above the build-time pattern buffer");
      out->last_rc = kDevErrBadArg;
      device->Log("enctest: %ux%u needs %llu pattern bytes (max %u)", (unsigned)opt.width,
                  (unsigned)opt.height, (unsigned long long)need,
                  (unsigned)kEncSelfTestFrameMax);
      return kDevErrBadArg;
    }
  }
  const UINT32 slot = device->FindFreeSessionSlot();
  if (slot >= device->SessionCapacity()) {
    SetReason(out->reason, "no free session slot");
    out->last_rc = kDevErrState;
    device->Log("enctest: every session slot is in use; refusing to run");
    return kDevErrState;
  }

  const UINT64 started = (device->transport()->now_us != nullptr)
                             ? device->transport()->now_us(device->transport()->ctx)
                             : 0u;
  INT32 rc = device->OpenEncodeSessionOn(slot, opt.codec);
  if (rc != kDevOk) {
    SetReason(out->reason, "OpenEncodeSession failed");
    out->last_rc = rc;
    device->Log("enctest: FAIL open rc=%d", (int)rc);
    return rc;
  }
  out->sid = device->sessions[slot].sid;

  EncodeConfig cfg;
  DefaultEncodeConfig(opt.codec, opt.width, opt.height, &cfg);
  cfg.fps = opt.fps;
  cfg.bitrate = (opt.bitrate != 0u) ? opt.bitrate : DefaultEncodeBitrate(opt.width, opt.height);
  cfg.use_stride_128 = opt.use_stride_128;
  // P frames per GOP: one IDR per second at the requested rate.
  cfg.pframes = (cfg.fps != 0u) ? (cfg.fps - 1u) : 29u;

  rc = device->ConfigureEncodeOn(slot, cfg);
  if (rc == kDevOk) rc = device->PrepareEncodeBuffersOn(slot);
  if (rc == kDevOk) rc = device->LoadResourcesOn(slot);
  if (rc == kDevOk) rc = device->StartOn(slot);
  if (rc == kDevOk) rc = device->SubmitAllEncodeOutputsOn(slot);
  if (rc != kDevOk) {
    SetReason(out->reason, "setup failed");
    out->last_rc = rc;
    device->Log("enctest: FAIL setup rc=%d", (int)rc);
    (VOID)device->FlushOn(slot, flush::kAll);
    (VOID)device->StopOn(slot);
    (VOID)device->ReleaseResourcesOn(slot);
    (VOID)device->CloseSessionOn(slot);
    return rc;
  }

  const EncodeSessionPlan& plan = device->sessions[slot].enc_plan;
  rc = EncodeFrames(device, slot, opt, cfg, plan, g_enc_pattern, g_enc_idr,
                    kEncSelfTestIdrMax, out);
  const UINT64 encoded_at = (device->transport()->now_us != nullptr)
                                ? device->transport()->now_us(device->transport()->ctx)
                                : 0u;
  out->encode_ms = static_cast<UINT32>((encoded_at - started) / 1000u);
  if (rc != kDevOk) {
    SetReason(out->reason, "EncodeFrame failed");
    out->last_rc = rc;
    device->Log("enctest: FAIL encode rc=%d after %u frame(s)", (int)rc,
                (unsigned)out->frames_encoded);
    (VOID)device->FlushOn(slot, flush::kAll);
    (VOID)device->StopOn(slot);
    (VOID)device->ReleaseResourcesOn(slot);
    (VOID)device->CloseSessionOn(slot);
    return rc;
  }

  // Orderly teardown BEFORE the loopback: the decoder needs its own session, and the
  // spec's stop sequence is FLUSH -> STOP -> RELEASE -> END.
  (VOID)device->FlushOn(slot, flush::kAll);
  (VOID)device->StopOn(slot);
  (VOID)device->ReleaseResourcesOn(slot);
  (VOID)device->CloseSessionOn(slot);

  // --- verdict of the encode half ------------------------------------------------
  if (out->frames_encoded == 0u) {
    SetReason(out->reason, "no frame was encoded");
    out->last_rc = kDevErrFirmware;
  } else if (out->idr_bytes == 0u) {
    SetReason(out->reason, "frame 0 returned an empty bitstream");
    out->last_rc = kDevErrFirmware;
  } else if (opt.codec == codec::kHevc) {
    if (out->has_vps == 0u || out->has_sps == 0u || out->has_pps == 0u ||
        out->has_idr == 0u) {
      SetReason(out->reason, "HEVC keyframe lacks VPS/SPS/PPS/IDR");
      out->last_rc = kDevErrFirmware;
    }
  } else if (out->has_sps == 0u || out->has_pps == 0u || out->has_idr == 0u) {
    SetReason(out->reason, "H.264 keyframe lacks SPS/PPS/IDR");
    out->last_rc = kDevErrFirmware;
  }

  // --- loopback through our own decoder ------------------------------------------
  if (out->last_rc == kDevOk && opt.run_loopback_decode != 0u &&
      out->idr_truncated == 0u) {
    EncSelfTestResult lb;
    memset(&lb, 0, sizeof(lb));
    SetReason(lb.reason, "loopback not attempted");
    const INT32 lrc = LoopbackDecode(device, opt.codec, opt.width, opt.height, g_enc_idr,
                                     out->idr_bytes, &lb);
    out->loopback_y_nonzero = lb.loopback_y_nonzero;
    out->loopback_uv_nonzero = lb.loopback_uv_nonzero;
    out->loopback_y_crc32 = lb.loopback_y_crc32;
    out->loopback_uv_crc32 = lb.loopback_uv_crc32;
    if (lrc == kDevOk && lb.loopback_y_nonzero != 0u) {
      out->loopback_pass = 1u;
    } else {
      out->loopback_pass = 0u;
      SetReason(out->reason, (lrc == kDevOk) ? "loopback decode returned an empty frame"
                                             : lb.reason);
      out->last_rc = (lrc != kDevOk) ? lrc : kDevErrFirmware;
    }
  } else if (out->idr_truncated != 0u) {
    SetReason(out->reason, "keyframe truncated; loopback skipped");
  }

  if (out->last_rc == kDevOk) {
    out->pass = 1u;
    SetReason(out->reason, "ok");
    device->Log("ENCTEST PASS %s %ux%u stride=%s frames=%u bytes=%u idr=%u crc=0x%08x "
                "sps=%u pps=%u vps=%u idr_nal=%u ms=%u loop=%u y_nz=%u y_crc=0x%08x",
                (opt.codec == codec::kHevc) ? "hevc" : "h264", (unsigned)opt.width,
                (unsigned)opt.height, (opt.use_stride_128 != 0u) ? "128" : "512",
                (unsigned)out->frames_encoded, (unsigned)out->total_bytes,
                (unsigned)out->idr_bytes, (unsigned)out->idr_crc32, (unsigned)out->has_sps,
                (unsigned)out->has_pps, (unsigned)out->has_vps, (unsigned)out->has_idr,
                (unsigned)out->encode_ms, (unsigned)out->loopback_pass,
                (unsigned)out->loopback_y_nonzero, (unsigned)out->loopback_y_crc32);
  } else {
    out->pass = 0u;
    device->Log("ENCTEST FAIL %s %ux%u stride=%s frames=%u bytes=%u reason=\"%s\" rc=%d",
                (opt.codec == codec::kHevc) ? "hevc" : "h264", (unsigned)opt.width,
                (unsigned)opt.height, (opt.use_stride_128 != 0u) ? "128" : "512",
                (unsigned)out->frames_encoded, (unsigned)out->total_bytes, out->reason,
                (int)out->last_rc);
  }
  return out->last_rc;
}

}  // namespace dagu_video
