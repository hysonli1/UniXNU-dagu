/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm MDT / PIL image parser: ELF32 and ELF64 program headers, split `.mdt` + `.bNN`
 * firmware and a single monolithic `.elf`/`.mbn`, with no allocation, no IOKit and no globals.
 *
 * A Qualcomm MDT is a little-endian ELF whose program headers describe the pieces: header 0
 * covers the ELF plus program-header table, one header carries the signature segment
 * (p_flags & QCOM_MDT_TYPE_MASK == QCOM_MDT_TYPE_HASH, whose *type* is PT_NULL because its
 * content lives in a sibling file), and the PT_LOAD ones are the loadable pieces. Only headers
 * are read here, so the same parser serves:
 *
 *   * split firmware: adsp.mdt + adsp.b00..bNN, venus.mdt + venus.bNN. The caller supplies a
 *     read callback over the `.mdt` (QcomMdtReadFn) plus, when it copies the pieces, the `.bNN`
 *     files themselves. `qcom_mdt_metadata()` reproduces the blob qcom_mdt_load hands to
 *     PAS_INIT_IMAGE: the header part (p_filesz of header 0) followed by the hash segment as it
 *     sits behind the headers in a split `.mdt`.
 *
 *   * monolithic firmware: a650_zap.elf, venus.mbn. One buffer, `qcom_mdt_parse_buffer()`, and
 *     the hash segment is at its own p_offset instead of behind the headers
 *     (`qcom_mdt_metadata_buffer()`).
 *
 * The loadable set is PT_LOAD with a non-zero p_memsz and a type field that is not the hash type.
 * For a relocatable image (any loadable p_flags bit 27) the pieces are placed at
 * p_paddr - min_paddr inside a carveout of reloc_span = max_end - min_paddr bytes;
 * `qcom_mdt_check_carveout()` enforces reloc_span <= the carveout size, and for a fixed image
 * that every piece falls inside it. All arithmetic is 64-bit with explicit wrap guards: a
 * truncated or hostile image returns QcomMdtBadHeaders instead of a wrapped span.
 *
 * Compatible with Media/Audio/ipc/QcomMdt.h on purpose (same enum values, same field names,
 * same helper set, plus qcom_mdt_parse_buffer/qcom_mdt_metadata_buffer and the ELF64 half), so
 * Batch B can drop this header in place of the private copy without touching a call site. */
#ifndef QCOM_MDT_H
#define QCOM_MDT_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_MDT_MAX_SEGMENTS 64u
#define QCOM_MDT_TYPE_MASK    (7u << 24)
#define QCOM_MDT_TYPE_HASH    (2u << 24)
#define QCOM_MDT_RELOCATABLE  (1u << 27)
#define QCOM_MDT_NO_HASH      0xffffffffu
#define QCOM_MDT_EHDR32       52u
#define QCOM_MDT_PHDR32       32u
#define QCOM_MDT_EHDR64       64u
#define QCOM_MDT_PHDR64       56u
#define QCOM_MDT_ELFCLASS32   1u
#define QCOM_MDT_ELFCLASS64   2u
#define QCOM_MDT_ELFDATA2LSB  1u
#define QCOM_MDT_PT_LOAD      1u
#define QCOM_MDT_PAGE         0x1000u

enum {
    QcomMdtOk = 0,
    QcomMdtReadError = -1,
    QcomMdtNotElf = -2,
    QcomMdtBadHeaders = -3,
    QcomMdtTooMany = -4,
    QcomMdtNoSegments = -5,
    QcomMdtTooSmall = -6,
    QcomMdtOutside = -7,
    QcomMdtNoSpace = -8,
    QcomMdtNoHash = -9,
};

/* Reads length bytes at offset of the image into to; returns 0 on success. */
typedef INT32 (*QcomMdtReadFn)(void *context, UINT64 offset, void *to, BYTES length);
/* The name the Audio tree used; kept so a replacement is a drop-in. */
typedef QcomMdtReadFn QcomMdtRead;

/* One program header, verbatim plus the two derived bits. index is the program-header index,
 * which is also the `.bNN` suffix qcom_mdt_load uses (".b%02d", decimal). */
typedef struct {
    UINT32 index;
    UINT32 type;        /* p_type */
    UINT64 file_offset; /* p_offset: position inside the file that carries this piece */
    UINT64 file_size;   /* p_filesz */
    UINT64 memory_size; /* p_memsz */
    UINT64 address;     /* p_paddr */
    UINT32 flags;       /* p_flags, including the Qualcomm type bits */
    UINT8 loadable;
    UINT8 hash;
} QcomMdtSegment;

typedef struct {
    UINT32 count;       /* program headers, i.e. the .mdt and .b00..bNN pieces */
    UINT32 header_size; /* p_filesz of header 0: the ELF header plus program headers */
    UINT32 hash_index;  /* QCOM_MDT_NO_HASH when the image carries no signature */
    UINT32 hash_size;
    UINT64 min_paddr;   /* lowest loadable p_paddr */
    UINT64 max_end;     /* highest loadable p_paddr + p_memsz */
    UINT64 reloc_span;  /* max_end - min_paddr, exactly as the headers state it */
    UINT64 aligned_span;/* align_up(max_end, 4 KiB) - min_paddr (the PAS_MEM_SETUP length) */
    UINT64 phoff;       /* e_phoff */
    UINT32 phentsize;
    UINT32 elf_class;   /* QCOM_MDT_ELFCLASS32 or QCOM_MDT_ELFCLASS64 */
    UINT8 relocatable;
    QcomMdtSegment segment[QCOM_MDT_MAX_SEGMENTS];
} QcomMdtImage;

/* Placement of one piece. offset is p_paddr - min_paddr for a loadable piece (the carveout
 * offset of a relocatable image) and 0 for the header/hash pieces. */
typedef struct {
    UINT64 file_size;
    UINT64 memory_size;
    UINT64 address;
    UINT32 flags;
    UINT64 offset;
    UINT8 loadable;
    UINT8 hash;
} QcomMdtPiece;

/* Parses the ELF and program headers of an image whose .mdt file is file_size bytes. */
INT32 qcom_mdt_parse(QcomMdtImage *image, UINT64 file_size, QcomMdtReadFn read, void *context);

/* Same, for a monolithic image (a650_zap.elf, venus.mbn) already in memory. */
INT32 qcom_mdt_parse_buffer(QcomMdtImage *image, const void *data, UINT64 size);

/* Checks the loadable extent against a carveout: reloc_span must fit for a relocatable image,
 * the fixed addresses must fall inside for a non-relocatable one. */
INT32 qcom_mdt_check_carveout(const QcomMdtImage *image, UINT64 carveout_base,
                              UINT64 carveout_size);

/* Number of pieces (the .b00..bNN count, hash included) and one piece's layout. */
UINT32 qcom_mdt_piece_count(const QcomMdtImage *image);
INT32 qcom_mdt_piece_layout(const QcomMdtImage *image, UINT32 index, QcomMdtPiece *piece);

/* Page-aligned span the headers describe: align_up(max_end, 4 KiB) - min_paddr, or 0 for an
 * image without loadable pieces. */
UINT64 qcom_mdt_aligned_span(const QcomMdtImage *image);

/* Metadata handed to the authentication service: the header part followed by the hash segment
 * as stored behind the headers in a split .mdt (qcom_mdt_load semantics). */
UINT64 qcom_mdt_metadata_size(const QcomMdtImage *image);
INT32 qcom_mdt_metadata(const QcomMdtImage *image, QcomMdtReadFn read, void *context,
                        UINT8 *to, UINT64 capacity);
/* Same blob for a monolithic image: the hash segment comes from its own p_offset. */
INT32 qcom_mdt_metadata_buffer(const QcomMdtImage *image, const void *data, UINT64 size,
                               UINT8 *to, UINT64 capacity);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_MDT_H */
