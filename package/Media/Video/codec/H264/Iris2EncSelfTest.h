// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2EncSelfTest.h - an offline HARDWARE-ENCODE self-test for the IRIS2 core, plus a
 * loopback through this repo's own decoder.
 *
 * WHY IT EXISTS
 * -------------
 * `video.selftest` proves the decode path.  Nothing proved the *encode* path: the HFI
 * packet shapes, the four internal encoder buffers, the input-plane geometry and the
 * bitstream the firmware hands back were all untested on silicon.  `video.enctest`
 * (and this file) closes that gap in one run, without a container, a userspace or a
 * sample clip:
 *
 *   1. generate a deterministic NV12 pattern (8 SMPTE-like bars + a bright block that
 *      moves every frame, so two frames never encode to the same bitstream and a
 *      stride mistake shows up as a diagonal shear instead of a plausible picture),
 *   2. open a real encode session, send it through the full property set, encode N
 *      frames with the hardware,
 *   3. scan the Annex-B output for the NAL types that make a stream decodable
 *      (H.264 SPS/PPS/IDR, HEVC VPS/SPS/PPS/IDR),
 *   4. hand frame 0's IDR straight back to the DECODER and check that a frame comes
 *      out with non-empty planes and a CRC.
 *
 * Step 4 is the interesting one: an encoder that emits syntactically valid-looking bytes
 * which the same silicon cannot decode is the most common half-working state, and only
 * the loopback catches it.  It also settles the spec's one open question - whether the
 * input NV12 geometry is 512/512/512/256 (the kona arm64 default) or 128/32/128/16 -
 * because a wrong stride produces a sheared picture whose CRC differs from frame 0's.
 *
 * COST: two .bss buffers (a 1080p NV12 frame and a 256 KiB bitstream capture).  Nothing
 * is allocated on the stack beyond a few descriptors, because the kernel caller may be
 * running on a 16 KiB kernel stack.
 *
 * Freestanding C++17: "types.h" (package/common) only, no STL, no static constructors.
 */
#ifndef DAGU_VIDEO_IRIS2ENCSELFTEST_H
#define DAGU_VIDEO_IRIS2ENCSELFTEST_H

#include "types.h"

#include "Iris2Device.h"

namespace dagu_video {

// The captured IDR of frame 0.  A 1080p 4 Mbit/s CBR keyframe of a synthetic pattern is
// far below this; when a firmware does exceed it the run records `idr_truncated` and
// skips only the loopback instead of failing the encode half.
constexpr UINT32 kEncSelfTestIdrMax = 262144u;
// Largest pattern this file can build.  This is the ALIGNED geometry, not
// width*height*3/2: the kona 512 layout makes 1920x1080 occupy 2048*1536 + 2048*768 =
// 4,718,592 bytes, because the stride is padded to 2048 and the luma plane to 1536
// scanlines.  Sizing this for the tightly-packed frame would overflow by 1.6 MiB - a
// real crash, found by the host test's first 1080p run.
constexpr UINT32 kEncSelfTestFrameMax = 4718592u;

struct EncSelfTestOptions {
  UINT32 codec;              // iris2::codec::kH264 (default) / kHevc
  UINT32 width;              // default 128
  UINT32 height;             // default 128
  UINT32 frame_count;        // default 4
  UINT32 fps;                // default 30
  UINT32 bitrate;            // 0 = DefaultEncodeBitrate(width, height)
  UINT32 use_stride_128;     // 0 = 512 geometry (kona arm64), 1 = NV12_128
  UINT32 run_loopback_decode;  // default 1: feed the IDR back through the decoder
};

// Fill `out` with the documented defaults for `codec` at (width, height).
VOID DefaultEncSelfTestOptions(UINT32 codec, UINT32 width, UINT32 height,
                               EncSelfTestOptions* out);

// What one Annex-B scan found.  `codec_config_bytes` is the byte count (including start
// codes) of every parameter-set NAL, i.e. the part a decoder must see before the first
// slice.
struct EncNalStats {
  UINT32 nal_count;
  UINT32 has_sps;
  UINT32 has_pps;
  UINT32 has_vps;
  UINT32 has_idr;
  UINT32 idr_count;
  UINT32 nonidr_count;
  UINT32 codec_config_bytes;
  UINT32 first_nal_offset;  // where the first start code sits (must be 0 for a frame)
  UINT32 malformed;         // a start code with no NAL header byte after it
};

// Parse Annex-B start codes (00 00 01 and 00 00 00 01) and classify NAL types for
// `codec` (iris2::codec::*).  Returns false only for a null/empty stream.
BOOL ScanAnnexBNals(const UINT8* data, UINT32 size, UINT32 codec, EncNalStats* out);

// Deterministic NV12 test pattern.  `dst` receives a full frame with luma at 0 and the
// interleaved chroma plane at `y_bytes`, each row `stride` bytes apart, so it can be
// written straight into the firmware's layout.  Luma stays in 16..235 and chroma in
// 16..240 (TV range); every byte is non-zero and every frame_idx produces a different
// picture.
VOID FillEncodeTestPatternNv12(UINT8* dst, UINT32 width, UINT32 height, UINT32 stride,
                               UINT32 y_bytes, UINT32 frame_idx);

struct EncSelfTestResult {
  UINT32 pass;
  UINT32 sid;
  UINT32 codec;
  UINT32 width;
  UINT32 height;
  UINT32 use_stride_128;
  UINT32 frames_encoded;
  UINT32 total_bytes;
  UINT32 idr_bytes;
  UINT32 idr_crc32;
  UINT32 idr_truncated;
  UINT32 has_sps;
  UINT32 has_pps;
  UINT32 has_vps;
  UINT32 has_idr;
  UINT32 encode_ms;
  UINT32 loopback_pass;
  UINT32 loopback_y_nonzero;
  UINT32 loopback_uv_nonzero;
  UINT32 loopback_y_crc32;
  UINT32 loopback_uv_crc32;
  INT32 last_rc;
  CHAR8 reason[96];
};

// Full path: open -> configure -> buffer -> load -> start -> present FTBs -> encode
// `frame_count` frames -> stop/release/close, then (optionally) decode frame 0's IDR.
// Always leaves the device in the state it found it: booted, no session open.
// Prints exactly one "ENCTEST PASS/FAIL ..." line.
INT32 RunEncodeSelfTest(Iris2Device* device, const EncSelfTestOptions& opt,
                        EncSelfTestResult* out);

}  // namespace dagu_video

#endif  // DAGU_VIDEO_IRIS2ENCSELFTEST_H
