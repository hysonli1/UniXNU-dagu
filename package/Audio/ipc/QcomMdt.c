/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomMdt.h"

#define QCOM_MDT_PT_LOAD 1u

static UINT16 mdt_le16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)p[1] << 8);
}

static UINT32 mdt_le32(const UINT8 *p)
{
    return (UINT32)mdt_le16(p) | (UINT32)mdt_le16(p + 2) << 16;
}

static INT32 mdt_fits(UINT64 at, UINT64 length, UINT64 size)
{
    return at <= size && length <= size - at;
}

INT32 qcom_mdt_parse(QcomMdtImage *image, UINT64 file_size, QcomMdtRead read, void *context)
{
    UINT8 ehdr[QCOM_MDT_EHDR32];
    UINT32 phoff, phnum, phentsize, i;
    UINT64 lo = 0u, hi = 0u;
    UINT32 have = 0u;
    if (!image || !read) {
        return QcomMdtReadError;
    }
    image->count = 0u;
    image->header_size = 0u;
    image->hash_index = QCOM_MDT_NO_HASH;
    image->hash_size = 0u;
    image->min_paddr = 0u;
    image->max_end = 0u;
    image->reloc_span = 0u;
    image->relocatable = 0u;
    if (file_size < QCOM_MDT_EHDR32) {
        return QcomMdtTooSmall;
    }
    if (read(context, 0u, ehdr, sizeof(ehdr)) != 0) {
        return QcomMdtReadError;
    }
    if (ehdr[0] != 0x7fu || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F' ||
        ehdr[5] != 1u) {
        return QcomMdtNotElf;
    }
    if (ehdr[4] != 1u) {
        return QcomMdtNotElf; /* ELF64 images are not used for the ADSP */
    }
    phoff = mdt_le32(ehdr + 28);
    phentsize = mdt_le16(ehdr + 42);
    phnum = mdt_le16(ehdr + 44);
    if (phentsize != QCOM_MDT_PHDR32 || !phnum) {
        return QcomMdtBadHeaders;
    }
    if (phnum > QCOM_MDT_MAX_SEGMENTS) {
        return QcomMdtTooMany;
    }
    if (!mdt_fits(phoff, (UINT64)phentsize * phnum, file_size)) {
        return QcomMdtBadHeaders;
    }
    image->count = phnum;
    for (i = 0; i < phnum; ++i) {
        UINT8 phdr[QCOM_MDT_PHDR32];
        QcomMdtSegment *segment = &image->segment[i];
        UINT32 ptype;

        if (read(context, phoff + (UINT64)i * phentsize, phdr, sizeof(phdr)) != 0) {
            return QcomMdtReadError;
        }
        ptype = mdt_le32(phdr);
        segment->file_offset = mdt_le32(phdr + 4);
        segment->file_size = mdt_le32(phdr + 16);
        segment->memory_size = mdt_le32(phdr + 20);
        segment->address = mdt_le32(phdr + 12);
        segment->flags = mdt_le32(phdr + 24);
        segment->loadable = 0u;
        segment->hash = 0u;
        if ((segment->flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH) {
            segment->hash = 1u;
            if (image->hash_index == QCOM_MDT_NO_HASH) {
                image->hash_index = i;
                image->hash_size = segment->file_size;
            }
            continue;
        }
        if (ptype != QCOM_MDT_PT_LOAD || !segment->memory_size) {
            continue;
        }
        if (segment->file_size > segment->memory_size) {
            return QcomMdtBadHeaders;
        }
        if ((UINT64)segment->address + segment->memory_size > 0xffffffffull) {
            return QcomMdtBadHeaders;
        }
        segment->loadable = 1u;
        if ((segment->flags & QCOM_MDT_RELOCATABLE) != 0u) {
            image->relocatable = 1u;
        }
        if (!have) {
            have = 1u;
            lo = segment->address;
            hi = (UINT64)segment->address + segment->memory_size;
        } else {
            if (segment->address < lo) {
                lo = segment->address;
            }
            if ((UINT64)segment->address + segment->memory_size > hi) {
                hi = (UINT64)segment->address + segment->memory_size;
            }
        }
    }
    if (!have) {
        return QcomMdtNoSegments;
    }
    image->min_paddr = lo;
    image->max_end = hi;
    image->reloc_span = hi - lo;
    image->header_size = image->segment[0].file_size;
    if (!image->header_size ||
        !mdt_fits(0u, image->header_size, file_size) ||
        image->header_size < phoff + (UINT64)phentsize * phnum) {
        return QcomMdtBadHeaders;
    }
    return QcomMdtOk;
}

INT32 qcom_mdt_check_carveout(const QcomMdtImage *image, UINT64 carveout_base,
                              UINT64 carveout_size)
{
    if (!image || !image->count) {
        return QcomMdtBadHeaders;
    }
    if (image->relocatable) {
        if (image->reloc_span > carveout_size) {
            return QcomMdtNoSpace;
        }
        return QcomMdtOk;
    }
    if (image->min_paddr < carveout_base ||
        image->max_end > carveout_base + carveout_size) {
        return QcomMdtOutside;
    }
    return QcomMdtOk;
}

UINT32 qcom_mdt_piece_count(const QcomMdtImage *image)
{
    return image ? image->count : 0u;
}

INT32 qcom_mdt_piece_layout(const QcomMdtImage *image, UINT32 index, QcomMdtPiece *piece)
{
    const QcomMdtSegment *segment;

    if (!image || !piece || index >= image->count) {
        return QcomMdtOutside;
    }
    segment = &image->segment[index];
    piece->file_size = segment->file_size;
    piece->memory_size = segment->memory_size;
    piece->address = segment->address;
    piece->flags = segment->flags;
    piece->loadable = segment->loadable;
    piece->hash = segment->hash;
    piece->offset = segment->loadable
                        ? (UINT64)segment->address - image->min_paddr
                        : 0u;
    return QcomMdtOk;
}

UINT64 qcom_mdt_metadata_size(const QcomMdtImage *image)
{
    if (!image || image->hash_index == QCOM_MDT_NO_HASH) {
        return 0u;
    }
    return (UINT64)image->header_size + image->hash_size;
}

INT32 qcom_mdt_metadata(const QcomMdtImage *image, QcomMdtRead read, void *context,
                        UINT8 *to, UINT64 capacity)
{
    UINT64 size;

    if (!image || !read || !to) {
        return QcomMdtReadError;
    }
    if (image->hash_index == QCOM_MDT_NO_HASH) {
        return QcomMdtNoHash;
    }
    size = qcom_mdt_metadata_size(image);
    if (capacity < size) {
        return QcomMdtNoSpace;
    }
    /* In the split form the hash segment sits right behind the headers. */
    if (read(context, 0u, to, image->header_size) != 0) {
        return QcomMdtReadError;
    }
    if (read(context, image->header_size, to + image->header_size, image->hash_size) != 0) {
        return QcomMdtReadError;
    }
    return QcomMdtOk;
}
