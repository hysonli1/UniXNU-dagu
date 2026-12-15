/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A very thin firmware-file reader: two callbacks and two ready-made adapters.
 *
 * Callers that load or hand out firmware blobs by name ("app.mdt", "app.b00",
 * "modem.mbn", ...) should not care where the bytes live: a FAT volume, a carveout, a
 * static table of images built into the tree. DaguFirmwareReader is that seam and holds
 * nothing but a context pointer and two functions, so it can be passed by value, kept in
 * a driver's own state, or handed to a helper as a const pointer.
 *
 *   size(ctx, name, &size)                  how big the blob is
 *   read(ctx, name, offset, out, maxLen, &outLen)
 *                                           up to maxLen bytes at offset; *outLen is what
 *                                           the blob actually had there (a short tail is
 *                                           not an error, an offset past the end is)
 *
 * Two adapters are provided, both zero-allocation and header-only:
 *   DaguFirmwareFatCtx  looks names up in a mounted DaguFatVolume under a directory prefix
 *                       ("image" -> "image/app.mdt"), so a firmware partition reader is one
 *                       line of wiring on top of DaguFatFs.
 *   DaguFirmwareMemCtx  serves names from a static {name, data, size} table (built-in
 *                       images, and the host tests).
 *
 * Lookups are case-insensitive in both adapters (the FAT rule), names are never
 * truncated, and a path that would not fit DAGU_FW_MAX_PATH is refused with
 * DAGU_FW_ERR_RANGE instead of being silently shortened.
 *
 * Pure C: no allocation, no I/O of its own, no globals, no logging; every entry point is
 * `static inline`, so including this from a `.c` unit and from the kernel C++ adds no
 * symbol and no static constructor. */
#ifndef DAGU_FIRMWARE_H
#define DAGU_FIRMWARE_H

#include "types.h"
#include "DaguFatFs.h"

/* Status codes: 0 on success, negative otherwise. */
#define DAGU_FW_OK             0
#define DAGU_FW_ERR_ARG     (-1) /* null/bad argument, or a directory instead of a file */
#define DAGU_FW_ERR_NOT_FOUND (-2) /* no such entry */
#define DAGU_FW_ERR_IO      (-3) /* the backing store failed */
#define DAGU_FW_ERR_RANGE   (-4) /* offset past the end, or a path that does not fit */

#define DAGU_FW_MAX_NAME   DAGU_FAT_MAX_NAME
#define DAGU_FW_MAX_PATH   DAGU_FAT_MAX_PATH

/* Reads up to maxLen bytes of name at offset into out; *outLen receives the byte count
 * actually available there (0..maxLen). */
typedef INT32 (*DaguFirmwareReadFn)(VOID *context, const CHAR8 *name, UINT32 offset,
                                    VOID *out, UINT32 maxLen, UINT32 *outLen);

/* Reports the blob's size in bytes. */
typedef INT32 (*DaguFirmwareSizeFn)(VOID *context, const CHAR8 *name, UINT32 *outSize);

typedef struct {
    VOID              *context;
    DaguFirmwareReadFn read;
    DaguFirmwareSizeFn size;
} DaguFirmwareReader;

static inline INT32 daguFirmwareSize(const DaguFirmwareReader *reader, const CHAR8 *name,
                                     UINT32 *outSize)
{
    if (reader == 0 || reader->size == 0 || name == 0 || name[0] == 0 || outSize == 0) {
        return DAGU_FW_ERR_ARG;
    }
    *outSize = 0u;
    return reader->size(reader->context, name, outSize);
}

static inline INT32 daguFirmwareRead(const DaguFirmwareReader *reader, const CHAR8 *name,
                                     UINT32 offset, VOID *out, UINT32 maxLen,
                                     UINT32 *outLen)
{
    if (reader == 0 || reader->read == 0 || name == 0 || name[0] == 0 || outLen == 0) {
        return DAGU_FW_ERR_ARG;
    }
    if (out == 0 && maxLen != 0u) {
        return DAGU_FW_ERR_ARG;
    }
    *outLen = 0u;
    return reader->read(reader->context, name, offset, out, maxLen, outLen);
}

/* ------------------------------------------------------------- name helpers */

static inline CHAR8 daguFirmwareLower(CHAR8 c)
{
    return (c >= 'A' && c <= 'Z') ? (CHAR8)(c + ('a' - 'A')) : c;
}

/* ASCII case-insensitive equality, the rule both adapters look names up by. */
static inline BOOL daguFirmwareNameEqual(const CHAR8 *a, const CHAR8 *b)
{
    if (a == 0 || b == 0) {
        return 0;
    }
    while (*a != 0 && *b != 0) {
        if (daguFirmwareLower(*a) != daguFirmwareLower(*b)) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

/* --------------------------------------------------------------- FAT adapter */

typedef struct {
    const DaguFatVolume *volume;
    const CHAR8         *dirPrefix; /* "image"; 0 or "" for the volume root */
} DaguFirmwareFatCtx;

/* Resolves name to a directory entry, joining dirPrefix/name without ever truncating. */
static inline INT32 daguFirmwareFatFind(const DaguFirmwareFatCtx *ctx, const CHAR8 *name,
                                        DaguFatFile *out)
{
    CHAR8  path[DAGU_FW_MAX_PATH];
    UINT32 at = 0u, i;
    INT32  rc;

    if (ctx == 0 || ctx->volume == 0 || name == 0 || name[0] == 0 || out == 0) {
        return DAGU_FW_ERR_ARG;
    }
    if (name[0] == '/') {
        return DAGU_FW_ERR_ARG; /* the prefix says where to look, not the caller */
    }
    if (ctx->dirPrefix != 0) {
        for (i = 0u; ctx->dirPrefix[i] != 0; ++i) {
            if (at + 2u >= DAGU_FW_MAX_PATH) {
                return DAGU_FW_ERR_RANGE;
            }
            path[at++] = ctx->dirPrefix[i];
        }
        if (at != 0u && path[at - 1u] != '/') {
            path[at++] = '/';
        }
    }
    for (i = 0u; name[i] != 0; ++i) {
        if (at + 1u >= DAGU_FW_MAX_PATH) {
            return DAGU_FW_ERR_RANGE;
        }
        path[at++] = name[i];
    }
    path[at] = 0;
    rc = dagu_fat_find_path(ctx->volume, path, out);
    if (rc == DaguFatOk) {
        return DAGU_FW_OK;
    }
    return (rc == DaguFatNotFound) ? DAGU_FW_ERR_NOT_FOUND : DAGU_FW_ERR_IO;
}

static inline INT32 daguFirmwareFatSize(VOID *context, const CHAR8 *name, UINT32 *outSize)
{
    DaguFatFile file;
    INT32       rc;

    if (outSize == 0) {
        return DAGU_FW_ERR_ARG;
    }
    *outSize = 0u;
    rc = daguFirmwareFatFind((const DaguFirmwareFatCtx *)context, name, &file);
    if (rc != DAGU_FW_OK) {
        return rc;
    }
    if ((file.attr & 0x10u) != 0u) {
        return DAGU_FW_ERR_ARG; /* a directory has no bytes to hand out */
    }
    *outSize = file.size;
    return DAGU_FW_OK;
}

static inline INT32 daguFirmwareFatRead(VOID *context, const CHAR8 *name, UINT32 offset,
                                        VOID *out, UINT32 maxLen, UINT32 *outLen)
{
    const DaguFirmwareFatCtx *ctx = (const DaguFirmwareFatCtx *)context;
    DaguFatFile file;
    UINT32      want;
    INT32       rc;

    if (outLen == 0) {
        return DAGU_FW_ERR_ARG;
    }
    *outLen = 0u;
    if (out == 0 && maxLen != 0u) {
        return DAGU_FW_ERR_ARG;
    }
    rc = daguFirmwareFatFind(ctx, name, &file);
    if (rc != DAGU_FW_OK) {
        return rc;
    }
    if ((file.attr & 0x10u) != 0u) {
        return DAGU_FW_ERR_ARG;
    }
    if (offset > file.size) {
        return DAGU_FW_ERR_RANGE;
    }
    want = file.size - offset;
    if (want > maxLen) {
        want = maxLen;
    }
    if (want == 0u) {
        return DAGU_FW_OK;
    }
    rc = dagu_fat_read_file(ctx->volume, &file, (UINT64)offset, out, (BYTES)want);
    if (rc != DaguFatOk) {
        return (rc == DaguFatRange) ? DAGU_FW_ERR_RANGE : DAGU_FW_ERR_IO;
    }
    *outLen = want;
    return DAGU_FW_OK;
}

static inline VOID daguFirmwareFatInit(DaguFirmwareReader *reader, DaguFirmwareFatCtx *context,
                                       const DaguFatVolume *volume, const CHAR8 *dirPrefix)
{
    if (reader == 0) {
        return;
    }
    if (context != 0) {
        context->volume = volume;
        context->dirPrefix = dirPrefix;
    }
    reader->context = context;
    reader->read = daguFirmwareFatRead;
    reader->size = daguFirmwareFatSize;
}

/* ----------------------------------------------------- in-memory table adapter */

/* One blob: a name and its bytes. The table is static storage supplied by the caller. */
typedef struct {
    const CHAR8 *name;
    const UINT8 *data;
    UINT32       size;
} DaguFirmwareMemEntry;

typedef struct {
    const DaguFirmwareMemEntry *entries;
    UINT32                      count;
} DaguFirmwareMemCtx;

static inline const DaguFirmwareMemEntry *daguFirmwareMemFind(const DaguFirmwareMemCtx *ctx,
                                                             const CHAR8 *name)
{
    UINT32 i;

    if (ctx == 0 || ctx->entries == 0 || name == 0 || name[0] == 0) {
        return 0;
    }
    for (i = 0u; i < ctx->count; ++i) {
        if (daguFirmwareNameEqual(ctx->entries[i].name, name)) {
            return &ctx->entries[i];
        }
    }
    return 0;
}

static inline INT32 daguFirmwareMemSize(VOID *context, const CHAR8 *name, UINT32 *outSize)
{
    const DaguFirmwareMemEntry *entry = daguFirmwareMemFind((const DaguFirmwareMemCtx *)context,
                                                            name);

    if (outSize == 0) {
        return DAGU_FW_ERR_ARG;
    }
    *outSize = 0u;
    if (entry == 0) {
        return DAGU_FW_ERR_NOT_FOUND;
    }
    *outSize = entry->size;
    return DAGU_FW_OK;
}

static inline INT32 daguFirmwareMemRead(VOID *context, const CHAR8 *name, UINT32 offset,
                                        VOID *out, UINT32 maxLen, UINT32 *outLen)
{
    const DaguFirmwareMemEntry *entry = daguFirmwareMemFind((const DaguFirmwareMemCtx *)context,
                                                            name);
    UINT8 *dst = (UINT8 *)out;
    UINT32 want, i;

    if (outLen == 0) {
        return DAGU_FW_ERR_ARG;
    }
    *outLen = 0u;
    if (out == 0 && maxLen != 0u) {
        return DAGU_FW_ERR_ARG;
    }
    if (entry == 0) {
        return DAGU_FW_ERR_NOT_FOUND;
    }
    if (offset > entry->size) {
        return DAGU_FW_ERR_RANGE;
    }
    want = entry->size - offset;
    if (want > maxLen) {
        want = maxLen;
    }
    for (i = 0u; i < want; ++i) {
        dst[i] = entry->data[offset + i];
    }
    *outLen = want;
    return DAGU_FW_OK;
}

static inline VOID daguFirmwareMemInit(DaguFirmwareReader *reader, DaguFirmwareMemCtx *context,
                                       const DaguFirmwareMemEntry *entries, UINT32 count)
{
    if (reader == 0) {
        return;
    }
    if (context != 0) {
        context->entries = entries;
        context->count = (entries != 0) ? count : 0u;
    }
    reader->context = context;
    reader->read = daguFirmwareMemRead;
    reader->size = daguFirmwareMemSize;
}

#endif /* DAGU_FIRMWARE_H */
