/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QcomMdt.c - the ELF32/ELF64 program-header reader shared by every PIL/PAS user.
 *
 * Pure C11: no allocation, no logging, no file scope state. The only input is either a read
 * callback (split .mdt) or a flat buffer (monolithic .elf/.mbn), which is what lets the ADSP FAT
 * path, the embedded GPU ZAP blob and a host unit test all use the same code.
 *
 * Every offset is bounds-checked against the file size and every extent is computed in 64-bit
 * with explicit wrap rejection: a truncated or crafted header table must produce
 * QcomMdtBadHeaders, never a wrapped span that a caller then hands to TrustZone. */
#include "QcomMdt.h"

typedef struct {
    const UINT8 *data;
    UINT64 size;
} MdtBuffer;

static UINT16 MdtLe16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static UINT32 MdtLe32(const UINT8 *p)
{
    return (UINT32)MdtLe16(p) | ((UINT32)MdtLe16(p + 2) << 16);
}

static UINT64 MdtLe64(const UINT8 *p)
{
    return (UINT64)MdtLe32(p) | ((UINT64)MdtLe32(p + 4) << 32);
}

/* at + length <= size, without the wrap. */
static BOOL MdtFits(UINT64 at, UINT64 length, UINT64 size)
{
    return at <= size && length <= size - at;
}

static INT32 MdtBufferRead(void *context, UINT64 offset, void *to, BYTES length)
{
    const MdtBuffer *buffer = (const MdtBuffer *)context;
    UINT8 *bytes = (UINT8 *)to;

    if (!buffer || !to) {
        return QcomMdtReadError;
    }
    if (!MdtFits(offset, (UINT64)length, buffer->size)) {
        return QcomMdtReadError;
    }
    for (UINT64 i = 0u; i < (UINT64)length; ++i) {
        bytes[i] = buffer->data[offset + i];
    }
    return 0;
}

INT32 qcom_mdt_parse(QcomMdtImage *image, UINT64 file_size, QcomMdtReadFn read, void *context)
{
    UINT8 ehdr[QCOM_MDT_EHDR64];
    UINT32 ehdr_bytes;
    UINT32 phnum;
    UINT32 phentsize;
    UINT64 phoff;
    UINT64 lo = 0u;
    UINT64 hi = 0u;
    UINT8 have = 0u;
    UINT32 index;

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
    image->aligned_span = 0u;
    image->phoff = 0u;
    image->phentsize = 0u;
    image->elf_class = 0u;
    image->relocatable = 0u;

    if (file_size < (UINT64)QCOM_MDT_EHDR32) {
        return QcomMdtTooSmall;
    }
    ehdr_bytes = file_size >= (UINT64)QCOM_MDT_EHDR64 ? QCOM_MDT_EHDR64 : QCOM_MDT_EHDR32;
    if (read(context, 0u, ehdr, ehdr_bytes) != 0) {
        return QcomMdtReadError;
    }
    if (ehdr[0] != 0x7fu || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F' ||
        ehdr[5] != QCOM_MDT_ELFDATA2LSB || ehdr[4] == 0u || ehdr[4] > QCOM_MDT_ELFCLASS64) {
        return QcomMdtNotElf;
    }
    image->elf_class = (UINT32)ehdr[4];
    if (image->elf_class == QCOM_MDT_ELFCLASS32) {
        phoff = (UINT64)MdtLe32(ehdr + 28);
        phentsize = (UINT32)MdtLe16(ehdr + 42);
        phnum = (UINT32)MdtLe16(ehdr + 44);
        if (phentsize != QCOM_MDT_PHDR32) {
            return QcomMdtBadHeaders;
        }
    } else {
        if (ehdr_bytes < QCOM_MDT_EHDR64) {
            return QcomMdtTooSmall;
        }
        phoff = MdtLe64(ehdr + 32);
        phentsize = (UINT32)MdtLe16(ehdr + 54);
        phnum = (UINT32)MdtLe16(ehdr + 56);
        if (phentsize != QCOM_MDT_PHDR64) {
            return QcomMdtBadHeaders;
        }
    }
    if (phnum == 0u) {
        return QcomMdtBadHeaders;
    }
    if (phnum > QCOM_MDT_MAX_SEGMENTS) {
        return QcomMdtTooMany;
    }
    if (!MdtFits(phoff, (UINT64)phentsize * (UINT64)phnum, file_size)) {
        return QcomMdtBadHeaders;
    }
    if (phoff < (UINT64)(image->elf_class == QCOM_MDT_ELFCLASS32 ? QCOM_MDT_EHDR32
                                                                 : QCOM_MDT_EHDR64)) {
        return QcomMdtBadHeaders;
    }
    image->phoff = phoff;
    image->phentsize = phentsize;
    image->count = phnum;

    for (index = 0u; index < phnum; ++index) {
        UINT8 phdr[QCOM_MDT_PHDR64];
        QcomMdtSegment *segment = &image->segment[index];
        UINT32 ptype;

        if (read(context, phoff + (UINT64)index * (UINT64)phentsize, phdr, phentsize) != 0) {
            return QcomMdtReadError;
        }
        segment->index = index;
        segment->loadable = 0u;
        segment->hash = 0u;
        ptype = MdtLe32(phdr);
        segment->type = ptype;
        if (image->elf_class == QCOM_MDT_ELFCLASS32) {
            segment->file_offset = (UINT64)MdtLe32(phdr + 4);
            segment->address = (UINT64)MdtLe32(phdr + 12);
            segment->file_size = (UINT64)MdtLe32(phdr + 16);
            segment->memory_size = (UINT64)MdtLe32(phdr + 20);
            segment->flags = MdtLe32(phdr + 24);
        } else {
            segment->flags = MdtLe32(phdr + 4);
            segment->file_offset = MdtLe64(phdr + 8);
            segment->address = MdtLe64(phdr + 24);
            segment->file_size = MdtLe64(phdr + 32);
            segment->memory_size = MdtLe64(phdr + 40);
        }

        if ((segment->flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH) {
            segment->hash = 1u;
            if (image->hash_index == QCOM_MDT_NO_HASH) {
                image->hash_index = index;
                image->hash_size = segment->file_size > 0xffffffffull
                                       ? 0u
                                       : (UINT32)segment->file_size;
            }
            continue;
        }
        if (ptype != QCOM_MDT_PT_LOAD || segment->memory_size == 0u) {
            continue;
        }
        if (segment->file_size > segment->memory_size) {
            return QcomMdtBadHeaders;
        }
        if (segment->address + segment->memory_size < segment->address) {
            return QcomMdtBadHeaders; /* 64-bit wrap */
        }
        if (image->elf_class == QCOM_MDT_ELFCLASS32 &&
            segment->address + segment->memory_size > 0xffffffffull) {
            return QcomMdtBadHeaders;
        }
        segment->loadable = 1u;
        if ((segment->flags & QCOM_MDT_RELOCATABLE) != 0u) {
            image->relocatable = 1u;
        }
        if (!have) {
            have = 1u;
            lo = segment->address;
            hi = segment->address + segment->memory_size;
        } else {
            if (segment->address < lo) {
                lo = segment->address;
            }
            if (segment->address + segment->memory_size > hi) {
                hi = segment->address + segment->memory_size;
            }
        }
    }
    if (!have) {
        return QcomMdtNoSegments;
    }
    image->min_paddr = lo;
    image->max_end = hi;
    image->reloc_span = hi - lo;
    /* align_up(hi, 4 KiB) with the wrap rejected rather than truncated. */
    if (hi > 0xffffffffffffffffull - (UINT64)(QCOM_MDT_PAGE - 1u)) {
        return QcomMdtBadHeaders;
    }
    image->aligned_span = ((hi + (UINT64)(QCOM_MDT_PAGE - 1u)) & ~(UINT64)(QCOM_MDT_PAGE - 1u)) -
                          lo;
    /* The header part handed to PAS_INIT_IMAGE is header 0's p_filesz, which is how the GPU ZAP
     * image is laid out - but the program-header table itself must always be covered, and a
     * hand-built or unusually linked image may leave header 0 empty (the video fixtures and the
     * old Iris2Pas parser both derive the length from e_phoff/e_phnum). Take the larger of the
     * two: real firmware is unaffected, and the metadata can never be missing a header the
     * monitor is about to parse. */
    {
        const UINT64 table_bytes = phoff + (UINT64)phentsize * (UINT64)phnum;
        UINT64 header_bytes = image->segment[0].file_size;

        if (header_bytes < table_bytes) {
            header_bytes = table_bytes;
        }
        if (header_bytes == 0u || header_bytes > 0xffffffffull ||
            !MdtFits(0u, header_bytes, file_size)) {
            return QcomMdtBadHeaders;
        }
        image->header_size = (UINT32)header_bytes;
    }
    return QcomMdtOk;
}

INT32 qcom_mdt_parse_buffer(QcomMdtImage *image, const void *data, UINT64 size)
{
    MdtBuffer buffer;

    if (!data) {
        return QcomMdtReadError;
    }
    buffer.data = (const UINT8 *)data;
    buffer.size = size;
    return qcom_mdt_parse(image, size, &MdtBufferRead, &buffer);
}

INT32 qcom_mdt_check_carveout(const QcomMdtImage *image, UINT64 carveout_base,
                              UINT64 carveout_size)
{
    if (!image || image->count == 0u) {
        return QcomMdtBadHeaders;
    }
    if (carveout_base + carveout_size < carveout_base) {
        return QcomMdtOutside;
    }
    if (image->relocatable) {
        if (image->reloc_span > carveout_size) {
            return QcomMdtNoSpace;
        }
        return QcomMdtOk;
    }
    if (image->min_paddr < carveout_base || image->max_end > carveout_base + carveout_size) {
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
    piece->offset = segment->loadable ? segment->address - image->min_paddr : 0u;
    return QcomMdtOk;
}

UINT64 qcom_mdt_aligned_span(const QcomMdtImage *image)
{
    return image ? image->aligned_span : 0u;
}

UINT64 qcom_mdt_metadata_size(const QcomMdtImage *image)
{
    if (!image || image->hash_index == QCOM_MDT_NO_HASH) {
        return 0u;
    }
    return (UINT64)image->header_size + (UINT64)image->hash_size;
}

INT32 qcom_mdt_metadata(const QcomMdtImage *image, QcomMdtReadFn read, void *context, UINT8 *to,
                        UINT64 capacity)
{
    const UINT64 size = image ? qcom_mdt_metadata_size(image) : 0u;

    if (!image || !read || !to) {
        return QcomMdtReadError;
    }
    if (image->hash_index == QCOM_MDT_NO_HASH) {
        return QcomMdtNoHash;
    }
    if (capacity < size) {
        return QcomMdtNoSpace;
    }
    /* In the split form the hash segment sits right behind the headers. */
    if (read(context, 0u, to, (BYTES)image->header_size) != 0) {
        return QcomMdtReadError;
    }
    if (read(context, (UINT64)image->header_size, to + image->header_size,
             (BYTES)image->hash_size) != 0) {
        return QcomMdtReadError;
    }
    return QcomMdtOk;
}

INT32 qcom_mdt_metadata_buffer(const QcomMdtImage *image, const void *data, UINT64 size, UINT8 *to,
                               UINT64 capacity)
{
    const UINT8 *bytes = (const UINT8 *)data;
    const QcomMdtSegment *hash;
    const UINT64 need = image ? qcom_mdt_metadata_size(image) : 0u;

    if (!image || !bytes || !to) {
        return QcomMdtReadError;
    }
    if (image->hash_index == QCOM_MDT_NO_HASH) {
        return QcomMdtNoHash;
    }
    if (capacity < need) {
        return QcomMdtNoSpace;
    }
    if (!MdtFits(0u, (UINT64)image->header_size, size)) {
        return QcomMdtReadError;
    }
    hash = &image->segment[image->hash_index];
    if (!MdtFits(hash->file_offset, (UINT64)image->hash_size, size)) {
        return QcomMdtReadError;
    }
    for (UINT64 i = 0u; i < (UINT64)image->header_size; ++i) {
        to[i] = bytes[i];
    }
    for (UINT64 i = 0u; i < (UINT64)image->hash_size; ++i) {
        to[image->header_size + i] = bytes[hash->file_offset + i];
    }
    return QcomMdtOk;
}
