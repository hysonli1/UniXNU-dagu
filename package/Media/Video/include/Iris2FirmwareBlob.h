/* Iris2FirmwareBlob.h -- Venus (IRIS2) PAS 9 firmware as segments, embedded by the build.
 *
 * One contract, two producers, three consumers:
 *   - producer: scripts/dagu/dagu-video.py generates build/dagu-video/DaguVideoFirmwareBlob.S, an
 *     assembler pass that `.incbin`s package/Video/firmware/ into __DATA_CONST,__const and lays
 *     out this exact table next to the bytes;
 *   - producer: this header, which is the only description of that table any C++ code may rely on;
 *   - consumers: kernel/Iris2Pas.cpp (hands the image to SCM PAS id 9), kernel/Iris2SelfTest.cpp
 *     (verifies the embed) and the console handler in kernel/DaguVideoEntry.cpp (prints the table).
 *
 * Freestanding on purpose: types.h only, no STL, no IOKit, no DebugUtil -- so package/Video/tests
 * can include it on the host and static_assert the layout the generated assembler must match.
 *
 * Layout is fixed and checked (see the static_asserts below): 24 bytes per segment, pointers first.
 * The generated .S emits, per entry, `.quad <name>`, `.quad <data>`, `.long <size>`, `.long 0`, which
 * is why `reserved` exists as an explicit trailing word instead of compiler padding: an assembler
 * table cannot express a padded struct, only a spelled-out one.
 *
 * Two shapes are described by the same table:
 *   - split image: `venus.mdt` first, then every `venus.b[0-9][0-9]` in ascending order;
 *   - single image: `venus.mbn` alone.
 * An empty table is legal and expected on a checkout with no vendor blob: the count is then 0 and
 * nothing may index the array. The driver reports "firmware not compiled in" rather than failing to
 * build, because PAS 9 is a runtime decision (and the blob is not redistributable, so most trees
 * simply do not have it).
 *
 * Red line: never make a build depend on a segment being present. `dagu-video` is 0 by default, the
 * PAS handshake is opt-in, and a tree without firmware must compile and boot exactly as before.
 */
#ifndef DAGU_VIDEO_IRIS2_FIRMWARE_BLOB_H
#define DAGU_VIDEO_IRIS2_FIRMWARE_BLOB_H
#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One file of the PAS 9 image. `name` is the file's base name as it must appear in a log
 * ("venus.mdt", "venus.b00", "venus.mbn"), `data` points into the kernel image's read-only
 * constants, `size` is that file's length in bytes, `reserved` is the assembler's alignment word
 * and must be 0. */
struct DaguVideoFwSegment {
    const CHAR8 *name;
    const UINT8 *data;
    UINT32       size;
    UINT32       reserved;
};

/* g_dagu_video_fw_segments[0 .. g_dagu_video_fw_segment_count - 1]. Both are defined by the
 * generated assembler file and exist in every build; the count is 0 when no firmware was staged.
 * Never index the array without checking the count first. */
extern const struct DaguVideoFwSegment g_dagu_video_fw_segments[];
extern const UINT32 g_dagu_video_fw_segment_count;

#ifdef __cplusplus
}  /* extern "C" */
#endif
#endif  /* DAGU_VIDEO_IRIS2_FIRMWARE_BLOB_H */
