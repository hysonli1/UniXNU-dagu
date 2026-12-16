/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QcomPas.h - one parameterised PIL/PAS loader for every remote processor on this board.
 *
 * The GPU ZAP (PAS 13), the video core (PAS 9) and the ADSP (PAS 1) run the same five-step
 * sequence, but they do NOT agree on four details, and the three private copies that used to
 * implement it drifted apart on exactly those four. They are now explicit policy instead of
 * folklore (D4-3):
 *
 *   1. metaPolicy - where the PAS_INIT_IMAGE blob (ELF header + phdr table + hash segment) lives.
 *        ALLOC_DMA32      a < 4 GiB physically contiguous DMA buffer is allocated, filled, cleaned
 *                         to the point of coherency and handed to the monitor. GPU ZAP and ADSP.
 *        CARVEOUT_TAIL    tailMetaBytes (64 KiB) are carved out of the *tail* of the carveout and
 *                         the image must end below them, because the caller only knows physical
 *                         addresses (Iris2Pas). Requires carveoutSize >= 2 * tailMetaBytes.
 *        CALLER_BUF       the caller passes physical + virtual (or a write callback). Used for a
 *                         caller-owned metadata buffer and for pure host tests.
 *
 *   2. memSetupPolicy - what PAS_MEM_SETUP is told. This one was measured, not assumed:
 *        IF_RELOC         call only for a relocatable image, and pass the page-aligned *span*.
 *                         GPU ZAP (A650Zap.cpp) and IRIS2 (Iris2Pas.cpp) both do this.
 *        ALWAYS_SPAN      always call, pass the span.
 *        ALWAYS_CARVEOUT  always call, pass the whole carveout size. This is what the ADSP
 *                         loader (Media/Audio/dsp/DaguAdspLoad.cpp, "PAS_MEM_SETUP 0x%llx+0x%llx"
 *                         with DAGU_ADSP_CARVEOUT_SIZE) really does - it checks the span against
 *                         the carveout and then hands over the carveout, not the span.
 *
 *   3. placePolicy - where a piece lands inside the carveout.
 *        RELOC_OR_ABS     relocatable: p_paddr - min_paddr; fixed: p_paddr - carveout base. The
 *                         fixed case is rejected when it leaves the carveout (GPU ZAP).
 *        ALWAYS_RELOC     always p_paddr - min_paddr (ADSP, whose pieces are laid out relative to
 *                         min_paddr by qcom_mdt_piece_layout).
 *        ABS_IF_INSIDE_ELSE_RELOC
 *                         if every piece's p_paddr already lands inside the carveout, place at the
 *                         absolute address and keep the header's relocatable bit; otherwise pack at
 *                         the region base and force MEM_SETUP. This is exactly Iris2Pas's rule
 *                         ("a pre-linked image goes to its own addresses, anything else is
 *                         position independent"), and venus.mbn relies on it.
 *
 *   4. bssPolicy - how the zero-fill is produced.
 *        PER_SEGMENT      zero [0, p_memsz) of the piece and then copy p_filesz over it. The end
 *                         state is identical for GPU ZAP, IRIS2 and ADSP; the ADSP loader zeroes
 *                         the whole p_memsz first for the same reason.
 *        WHOLE_SPAN       zero the whole reported span before the piece loop.
 *
 * Two more knobs are policy for the same reason - measured behaviour, not preference:
 *   spanAlign   LENGTH  align_up(max_end - base, 4 KiB)   (Iris2Pas: image_span_)
 *               END     align_up(max_end, 4 KiB) - base   (A650Zap: hi - lo)
 *   cleanPolicy BARRIER barrier + dsb after the copies: correct for a write-combined (normal
 *               non-cacheable) mapping, which is what the GPU and video carveouts use.
 *               POC     also run dc cvac over the span (the ADSP loader cleans to PoC per piece).
 *   retainMeta  do not free an allocated metadata buffer after PAS_AUTH_AND_RESET; the caller
 *               owns it (A650Zap keeps its descriptor, the ADSP keeps gMetadata until release).
 *
 * The sequence itself is fixed, and it is the one all three consumers already ran:
 *   map carveout once -> fill + clean metadata -> PAS_INIT_IMAGE -> [PAS_MEM_SETUP] ->
 *   copy every PT_LOAD once through that mapping -> barrier/clean -> UNMAP -> PAS_AUTH_AND_RESET.
 * Unmapping *before* AUTH_AND_RESET is load-bearing: TrustZone locks the region at auth time, so
 * any surviving kernel mapping over it turns the next speculative access into a bus fault. Each
 * piece is copied with one memcpy and zeroed with one memset through a single
 * kIOMapWriteCombineCache mapping, instead of Iris2Pas's map/unmap + byte-at-a-time loop per
 * piece (D4-3 performance half).
 *
 * Everything the loader touches goes through QcomPasMemOps and QcomPasScmFn, so the complete
 * sequence - policy matrix, bounds refusals, map/unmap ordering - is testable on a workstation
 * with no device and no IOKit. With no QcomPasScmFn the PAS calls go through QcomScm.h.
 *
 * No allocation, no logging, no static constructors. The three exported policy tables are const
 * aggregates of integer constants (no pointers, no relocations), so they add no init function. */
#ifndef QCOM_PAS_H
#define QCOM_PAS_H

#include "types.h"
#include "QcomMdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Steps recorded in QcomPasResult: PAS_INIT_IMAGE, PAS_MEM_SETUP, PAS_AUTH_AND_RESET, PAS_SHUTDOWN. */
#define QCOM_PAS_SCM_STEPS 4u
#define QCOM_PAS_SCM_INIT_IMAGE 0u
#define QCOM_PAS_SCM_MEM_SETUP 1u
#define QCOM_PAS_SCM_AUTH 2u
#define QCOM_PAS_SCM_SHUTDOWN 3u
#define QCOM_PAS_STEP_UNUSED (-0x7fffffff)

/* Status codes. QcomPasBadElf..QcomPasNotBooted keep the values Media/Video/core/Iris2Pas.h
 * already published (kErrBadElf .. kErrNotBooted), so that consumer maps them 1:1 and its public
 * status contract does not move. */
enum {
    QcomPasOk = 0,
    QcomPasBadArgument = -1,
    QcomPasNotInitialised = -2,
    QcomPasNoFirmware = -3,
    QcomPasBadElf = -4,
    QcomPasNoHashSegment = -5,
    QcomPasSegmentMissing = -6,
    QcomPasOutOfRange = -7,
    QcomPasMetaTooLarge = -8,
    QcomPasScmInitImage = -9,
    QcomPasScmMemSetup = -10,
    QcomPasScmAuthAndReset = -11,
    QcomPasScmShutdown = -12,
    QcomPasNotBooted = -13,
    QcomPasNoMemory = -14,
    QcomPasIoError = -15,
};

typedef enum {
    QCOM_PAS_META_ALLOC_DMA32 = 0,
    QCOM_PAS_META_CARVEOUT_TAIL = 1,
    QCOM_PAS_META_CALLER_BUF = 2,
} QcomPasMetaPolicy;

typedef enum {
    QCOM_PAS_MEM_SETUP_IF_RELOC = 0,
    QCOM_PAS_MEM_SETUP_ALWAYS_SPAN = 1,
    QCOM_PAS_MEM_SETUP_ALWAYS_CARVEOUT = 2,
} QcomPasMemSetupPolicy;

typedef enum {
    QCOM_PAS_PLACE_RELOC_OR_ABS = 0,
    QCOM_PAS_PLACE_ALWAYS_RELOC = 1,
    QCOM_PAS_PLACE_ABS_IF_INSIDE_ELSE_RELOC = 2,
} QcomPasPlacePolicy;

typedef enum {
    QCOM_PAS_BSS_ZERO_PER_SEGMENT = 0,
    QCOM_PAS_BSS_ZERO_WHOLE_SPAN = 1,
} QcomPasBssPolicy;

typedef enum {
    QCOM_PAS_SPAN_ALIGN_LENGTH = 0,
    QCOM_PAS_SPAN_ALIGN_END = 1,
} QcomPasSpanAlign;

typedef enum {
    QCOM_PAS_CLEAN_BARRIER = 0,
    QCOM_PAS_CLEAN_POC = 1,
} QcomPasCleanPolicy;

typedef struct {
    QcomPasMetaPolicy metaPolicy;
    QcomPasMemSetupPolicy memSetupPolicy;
    QcomPasPlacePolicy placePolicy;
    QcomPasBssPolicy bssPolicy;
    QcomPasSpanAlign spanAlign;
    QcomPasCleanPolicy cleanPolicy;
    UINT64 tailMetaBytes; /* CARVEOUT_TAIL only */
    BOOL retainMeta;      /* ALLOC_DMA32: do not free after auth */
} QcomPasPolicy;

/* The three measured configurations. Use one of these instead of hand-building a policy: the
 * tests pin them, and a consumer that re-derives its own numbers is how the copies drifted. */
extern const QcomPasPolicy kQcomPasZapPolicy;   /* GPU, PAS 13, A650Zap.cpp */
extern const QcomPasPolicy kQcomPasVenusPolicy; /* video, PAS 9, Iris2Pas.cpp */
extern const QcomPasPolicy kQcomPasAdspPolicy;  /* ADSP, PAS 1, DaguAdspLoad.cpp (Batch B) */

/* Where the pieces' bytes come from. Exactly one mode is used:
 *   imageData != NULL : one monolithic image (a650_zap.elf, venus.mbn). Pieces are copied from
 *                       imageData + p_offset, the hash from its own p_offset, and the header part
 *                       from offset 0.
 *   read != NULL      : split firmware (.mdt + .bNN). The header part comes from `read`, the hash
 *                       and the pieces from copySegment (or, when the hash is inlined in the .mdt,
 *                       from `read` at header_size).
 * copySegment copies `len` bytes of piece `index` starting at `offset` inside that piece into
 * `dst`; it returns 0 on success. Chunked copies into a caller buffer are what makes the ADSP FAT
 * path and the video firmware table share one loader. */
typedef INT32 (*QcomPasSegmentFn)(void *context, UINT32 index, UINT64 offset, UINT8 *dst,
                                  UINT64 len);

typedef struct {
    const UINT8 *imageData;
    UINT64 imageSize;
    QcomMdtReadFn read;
    void *readContext;
    QcomPasSegmentFn copySegment;
    void *segmentContext;
} QcomPasSource;

/* The PAS calls, in the shape Media/Video's ScmOps already used: 0 on success, *ret0 = x1.
 * NULL means "use QcomScm's PAS wrappers" (the kernel default). */
typedef INT32 (*QcomPasScmFn)(void *context, UINT32 cmd, UINT32 arginfo, const UINT64 *args,
                              UINT32 nargs, UINT64 *ret0);

typedef struct {
    const QcomMdtImage *image;
    const QcomPasSource *source;
    const QcomPasPolicy *policy;
    UINT32 pasId;
    UINT64 carveoutPa;
    UINT64 carveoutSize;
    UINT64 metaPa;   /* QCOM_PAS_META_CALLER_BUF */
    UINT64 metaBytes;/* QCOM_PAS_META_CALLER_BUF */
    QcomPasScmFn scm;/* optional */
    void *scmContext;
} QcomPasRequest;

typedef struct {
    INT32 status;
    UINT32 segments;     /* loadable pieces copied */
    UINT32 maps;         /* carveout mappings taken: 0 or 1, never one per piece */
    UINT32 metaPolicy;   /* the policy actually used (ALLOC falls back only if it must not) */
    UINT8 relocatable;   /* effective, after placePolicy */
    UINT64 loadedBytes;  /* sum of p_memsz */
    UINT64 imagePa;      /* base of the region the pieces were written to */
    UINT64 imageSpan;    /* span reported to the monitor */
    UINT64 metaPa;
    UINT64 metaBytes;
    /* Per-step diagnostics, indexed by QCOM_PAS_SCM_*: rc is the transport result (0 == the call
     * reached the monitor), status is x0, value is x1, resumes the INTERRUPTED count. A step that
     * the policy skipped keeps rc == QCOM_PAS_STEP_UNUSED, so a caller can log only what ran. */
    INT32 scmRc[QCOM_PAS_SCM_STEPS];
    INT64 scmStatus[QCOM_PAS_SCM_STEPS];
    UINT64 scmValue[QCOM_PAS_SCM_STEPS];
    UINT32 scmResumes[QCOM_PAS_SCM_STEPS];
} QcomPasResult;

/* Physical-memory backend. mapCarveout may return NULL (a host test, or a caller that prefers
 * writeRange); the loader then writes through writeRange/zeroRange instead of a mapping, which is
 * the slow path and is exactly what those hooks exist for. allocMeta is required by
 * QCOM_PAS_META_ALLOC_DMA32 and ignored otherwise. cleanDcache gets both the alias and the
 * physical address so the backend can pick whichever its mapping supports. */
typedef struct {
    /* Must return the mapped virtual address (e.g. IOMemoryMap::getVirtualAddress()), NEVER an
     * opaque object handle such as IOMemoryMap *; keep any map handle inside `context`. */
    void *(*mapCarveout)(void *context, UINT64 pa, UINT64 size);
    void (*unmapCarveout)(void *context, void *va);
    INT32 (*allocMeta)(void *context, UINT64 bytes, UINT64 *paOut, void **vaOut);
    void (*freeMeta)(void *context, void *va, UINT64 pa, UINT64 bytes);
    void (*writeRange)(void *context, UINT64 pa, const UINT8 *src, UINT64 len);
    void (*zeroRange)(void *context, UINT64 pa, UINT64 len);
    void (*cleanDcache)(void *context, const void *va, UINT64 pa, UINT64 len);
    void (*barrier)(void *context);
    void *context;
} QcomPasMemOps;

/* Runs the whole sequence. The result is written on both success and failure (status explains
 * which step refused); request, ops and result may not be NULL. */
INT32 qcomPasLoad(const QcomPasRequest *request, const QcomPasMemOps *ops, QcomPasResult *result);

/* PAS_SHUTDOWN for a pas id (Iris2Pas::Shutdown keeps its own booted bookkeeping). */
INT32 qcomPasShutdown(UINT32 pasId, QcomPasScmFn scm, void *scmContext);

/* Text for a status, for a log line. Never NULL. */
const char *qcomPasStatusName(INT32 status);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_PAS_H */
