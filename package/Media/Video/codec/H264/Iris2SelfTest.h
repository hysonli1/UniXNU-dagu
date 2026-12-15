// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2SelfTest.h - an offline H.264 decode self-test for the IRIS2 core.
 *
 * The point of this file is to answer "does the decode path work" without needing a
 * container, a userspace, or a sample clip on the machine: the bitstream is *built
 * here*, byte for byte, from the H.264 spec, and its CRC32 is pinned by the host test.
 *
 * THE BUILT-IN STREAM
 * -------------------
 * One access unit, Annex-B, exactly three NAL units:
 *
 *   SPS  128x128, profile_idc 66 (Baseline) with constraint_set0|set1 -> Constrained
 *        Baseline, level 2.0, pic_order_cnt_type 2, max_num_ref_frames 1,
 *        frame_mbs_only 1, 16x16 macroblocks (8x8 of them = 64 MBs), no cropping, no VUI.
 *   PPS  CAVLC (entropy_coding_mode 0), one slice group, no deblocking-control syntax,
 *        no redundant_pic_cnt, no weighted prediction, QP 26.
 *   IDR  slice_type 2 (I), all 64 macroblocks coded as **I_PCM** (mb_type 25).
 *
 * I_PCM is the reason this stream is trustworthy: an I_PCM macroblock carries the raw
 * 256 luma + 64 Cb + 64 Cr samples with no prediction, no transform and no entropy
 * coding, so the correct decoded picture is known *by construction* - macroblock n has
 * luma 0x18 + n*3 (64 distinct values, 0x18..0xD5, never wrapping a UINT8), Cb 0x40 and
 * Cr 0x80.  There is nothing to get subtly wrong, and a decoder that returns those exact
 * values is decoding.  (A CAVLC-coded MB would make the stream smaller but would also
 * make "correct" a claim about my own encoder.)
 *
 * WHY 128x128 AND NOT 64x64
 * -------------------------
 * SM8250-AC IRIS2 rejects a 64x64 H.264 session at SESSION_INIT: its minimum hardware
 * decode resolution is 96x96, so the v129 64x64 self-test died with SESSION_ERROR 0x1008
 * ("unsupported resolution") before a single frame was decoded.  128x128 is the smallest
 * size that is at once >= 96x96, a whole number of macroblocks (8x8), and aligned to both
 * the 128-byte output stride and the 32-line scanline the firmware wants.
 *
 * The macroblock grid is deliberately a ramp rather than a flat fill so a
 * plane-shifted or stride-confused output produces a different CRC32 instead of the
 * same one, and the two chroma planes carry distinct non-zero values so a Cb/Cr swap or
 * a zeroed chroma plane is caught instead of looking like "neutral grey".
 *
 * COST: 64 MBs x 384 raw samples = 24 KiB of stream (Annex-B, before EBSP escaping),
 * built into a .bss scratch buffer on first use.  It never touches the stack in any
 * significant amount and allocates nothing, because the kernel-side caller may be
 * running on a 16 KiB kernel stack.
 *
 * Freestanding C++17: "types.h" (package/Common) only, no STL, no static constructors.
 */
#ifndef DAGU_VIDEO_IRIS2SELFTEST_H
#define DAGU_VIDEO_IRIS2SELFTEST_H

#include "types.h"

#include "Iris2Device.h"

namespace dagu_video {

// 128x128 = 8x8 macroblocks: the smallest size that clears the IRIS2 96x96 minimum
// resolution while staying a whole number of MBs.  Big enough that a stride mistake is
// visible in the CRC.
constexpr UINT32 kSelfTestWidth = 128u;
constexpr UINT32 kSelfTestHeight = 128u;
constexpr UINT32 kSelfTestMbCount = (kSelfTestWidth / 16u) * (kSelfTestHeight / 16u);
// 64 MBs x ~386 B (mb_type + alignment + 384 samples) = ~24.7 KiB of RBSP, plus the two
// start codes, the three NAL headers and room for emulation_prevention_three_bytes.
// 32 KiB covers it with a wide margin and still fits .bss rather than the kernel stack.
constexpr UINT32 kSelfTestStreamMax = 32768u;

// The built-in bitstream, as handed to HFI_CMD_SESSION_EMPTY_BUFFER.
struct SelfTestStream {
  const UINT8* data;
  UINT32 size;
  UINT32 crc32;
  UINT32 width;
  UINT32 height;
  UINT32 nal_count;
  UINT32 mb_count;
};

// CRC-32/ISO-HDLC (the zlib/ethernet polynomial, reflected, init 0xFFFFFFFF, final xor
// 0xFFFFFFFF).  Bitwise on purpose: a 256-entry table would be a static initialiser.
UINT32 Crc32Update(UINT32 seed, const VOID* data, UINT32 length);
UINT32 Crc32(const VOID* data, UINT32 length);

// Build (or re-use) the built-in stream.  Returns false only if the encoder would have
// overflowed its scratch buffer, which would be a bug in this file, not a runtime
// condition.
BOOL BuildSelfTestStream(SelfTestStream* out);

// Outcome of one end-to-end run.  Zeroed by RunH264SelfTest before it starts.
struct SelfTestResult {
  UINT32 pass;          // 1 = PASS
  UINT32 sid;
  UINT32 frames;        // count of FILL_BUFFER_DONE responses
  UINT32 width;         // decoded frame size reported by the FBD
  UINT32 height;
  UINT32 y_nonzero;     // non-zero bytes in the luma plane
  UINT32 uv_nonzero;    // non-zero bytes in the interleaved chroma plane
  UINT32 y_crc32;
  UINT32 uv_crc32;
  UINT32 stream_bytes;
  UINT32 stream_crc32;
  UINT32 seq_changes;   // SEQUENCE_CHANGED events seen during the run
  UINT32 elapsed_ms;
  INT32 last_rc;        // first failing step's return code
  CHAR8 reason[96];     // "ok" or a one-line diagnosis
};

// Full path: open a 128x128 H.264 session, send the built-in stream plus NV12 output
// buffers, absorb any SEQUENCE_CHANGED, wait for the first FBD, then measure the planes
// (stride-aware: only the visible `width` bytes of each row enter the CRC) and tear the
// session down.  Always leaves the device in the state it found it (booted, no session).
// Prints exactly one "SELFTEST PASS/FAIL ..." line.
INT32 RunH264SelfTest(Iris2Device* device, SelfTestResult* out);

// The same run against a real 1920x1080 H.264 Constrained Baseline L4.0 IDR (SMPTE bars,
// 7070 bytes, kSelfTest1080pStreamCrc32), i.e. the full 1080p pipeline: transform, intra
// prediction, deblocking, CAVLC.  Reports bit_exact=1 only when the decoded NV12 matches
// kSelfTest1080pExpectedYCrc32 / ...UvCrc32, and passes on a non-empty frame either way
// with reason "ok (bit-exact)" or "ok (crc-diff)".
INT32 RunH264SelfTest1080p(Iris2Device* device, SelfTestResult* out);

}  // namespace dagu_video

#endif  // DAGU_VIDEO_IRIS2SELFTEST_H
