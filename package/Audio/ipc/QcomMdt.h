/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ELF32 Hexagon MDT parser for the ADSP firmware split as adsp.mdt + adsp.b00..bNN.
 *
 * A Qualcomm MDT is a little-endian ELF32 whose program headers describe the pieces: the
 * first header covers the ELF plus program headers themselves, the hash header carries
 * the signature segment, and the PT_LOAD ones are the loadable pieces. Only the headers
 * are read here, so the parser works the same on the .mdt alone and on a joined image.
 *
 * The loadable set is PT_LOAD with the segment type bits (p_flags & 0x07000000) different
 * from the hash type; for a relocatable image (p_flags & (1 << 27)) the pieces are placed
 * at p_paddr - min_paddr inside a carveout of reloc_span = max_end - min_paddr bytes.
 * qcom_mdt_check_carveout() enforces reloc_span <= the carveout size.
 *
 * Pure parsing over a read callback: no allocation, no hardware, no logging. */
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
typedef INT32 (*QcomMdtRead)(void *context, UINT64 offset, void *to, BYTES length);

typedef struct {
    UINT32 file_offset;
    UINT32 file_size;
    UINT32 memory_size;
    UINT32 address;   /* p_paddr */
    UINT32 flags;
    UINT8 loadable;
    UINT8 hash;
} QcomMdtSegment;

typedef struct {
    UINT32 count;         /* program headers, i.e. the .mdt and .b00..bNN pieces */
    UINT32 header_size;   /* p_filesz of header 0: the ELF header plus program headers */
    UINT32 hash_index;    /* QCOM_MDT_NO_HASH when the image carries no signature */
    UINT32 hash_size;
    UINT64 min_paddr;     /* lowest loadable p_paddr */
    UINT64 max_end;       /* highest loadable p_paddr + p_memsz */
    UINT64 reloc_span;    /* max_end - min_paddr */
    UINT8 relocatable;
    QcomMdtSegment segment[QCOM_MDT_MAX_SEGMENTS];
} QcomMdtImage;

/* Placement of one piece. offset is p_paddr - min_paddr for a loadable piece (the
 * carveout offset of a relocatable image) and 0 for the header/hash pieces. */
typedef struct {
    UINT32 file_size;
    UINT32 memory_size;
    UINT32 address;
    UINT32 flags;
    UINT64 offset;
    UINT8 loadable;
    UINT8 hash;
} QcomMdtPiece;

/* Parses the ELF and program headers of an image whose .mdt file is file_size bytes. */
INT32 qcom_mdt_parse(QcomMdtImage *image, UINT64 file_size, QcomMdtRead read, void *context);

/* Checks the loadable extent against a carveout: reloc_span must fit for a relocatable
 * image, the fixed addresses must fall inside for a non-relocatable one. */
INT32 qcom_mdt_check_carveout(const QcomMdtImage *image, UINT64 carveout_base,
                              UINT64 carveout_size);

/* Number of pieces (the .b00..bNN count, hash included) and one piece's layout. */
UINT32 qcom_mdt_piece_count(const QcomMdtImage *image);
INT32 qcom_mdt_piece_layout(const QcomMdtImage *image, UINT32 index, QcomMdtPiece *piece);

/* Metadata handed to the authentication service: the header part followed by the hash
 * segment as stored behind the headers in a split .mdt. */
UINT64 qcom_mdt_metadata_size(const QcomMdtImage *image);
INT32 qcom_mdt_metadata(const QcomMdtImage *image, QcomMdtRead read, void *context,
                        UINT8 *to, UINT64 capacity);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_MDT_H */
