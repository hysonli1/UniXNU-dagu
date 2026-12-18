/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu S3-FastRPC: the `iobuffer` codec the reverse-RPC listener speaks.
 *
 * This is the byte layout hexagonrpcd's iobuffer.c uses on both sides of every reverse call, and
 * getting it wrong is silent: the DSP just answers AEE_EBADPARM from a handler that never saw
 * the shape it expected (that is exactly what the first device round reported for
 * `remotectl_open`). The two directions are not symmetric and neither is "concatenate the
 * buffers", which is why they are pinned here as pure functions a host test can drive:
 *
 *   decode (nested inbufs -> slices), i = 0 .. count-1:
 *       u32 len at off; off += 4
 *       len == 0  ->  slice = { null, 0 }            (NO padding is skipped)
 *       len  > 0  ->  off = align8(off); slice = { base + off, len }; off += len
 *
 *   encode (slices -> nested outbufs), j = 0 .. count-1:
 *       u32 len at pos; pos += 4
 *       len  > 0  ->  pos = align8(pos); data; pos += len
 *
 * So a 4-byte length word for a 4-byte buffer is followed by four bytes of padding before the
 * payload, while a zero-length buffer is just its word. The FastRPC metadata block packs
 * `remote_arg` entries with 8-byte {u64,u64} pairs, and the listener's TLV stream mirrors that
 * alignment -- which is why the rule is "align before the payload", not "pad the payload".
 *
 * Everything is byte-wise little-endian and bounded: a slice whose length would run past the
 * blob fails the whole decode instead of being clamped, and a reserve/put that would overflow
 * the output marks `over` and writes nothing. No allocation, no logging, no globals. */
#ifndef DAGU_SLPI_IOBUF_H
#define DAGU_SLPI_IOBUF_H

#include "types.h"

/* types.h deliberately does not define TRUE/FALSE (EDK2 and IOKit both bring their own); the
 * guards let this header sit next to either, exactly as QcomFastRpc.h does. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The listener's own ceiling: apps_std's widest method is fopen_with_env with five buffers, and
 * a remotectl open/close needs two. Eight covers every method on this DSP with room to spare. */
#define DAGU_IOBUF_MAX_SLICES 8u

typedef struct DaguIoBufSlice {
    const UINT8 *p;
    UINT32 s;
} DaguIoBufSlice;

typedef struct DaguIoBufOut {
    UINT8 *base;
    UINT32 cap;
    UINT32 pos;
    BOOL   over;   /* something did not fit: nothing more is written */
} DaguIoBufOut;

static inline UINT32 dagu_iobuf_align8(UINT32 v)
{
    return (v + 7u) & ~7u;
}

/* Decodes `count` length-prefixed slices out of [base, base + len). Returns TRUE when every
 * one of them fit; on FALSE nothing may be relied on beyond the slices decoded so far. */
static inline BOOL dagu_iobuf_decode(const UINT8 *base, UINT32 len, UINT32 count,
                                     DaguIoBufSlice *out)
{
    UINT32 off = 0u;
    UINT32 i;

    if (out == 0 || (base == 0 && len != 0u)) return FALSE;
    if (count > DAGU_IOBUF_MAX_SLICES) return FALSE;

    for (i = 0u; i < count; ++i) {
        UINT32 s;
        if (off + 4u > len) return FALSE;
        s = (UINT32)base[off] | ((UINT32)base[off + 1u] << 8) | ((UINT32)base[off + 2u] << 16) |
            ((UINT32)base[off + 3u] << 24);
        off += 4u;
        if (s == 0u) {
            out[i].p = 0;
            out[i].s = 0u;
            continue;
        }
        if ((off & 7u) != 0u) off += 8u - (off & 7u);
        if (off > len || s > len - off) return FALSE;
        out[i].p = base + off;
        out[i].s = s;
        off += s;
    }
    return TRUE;
}

static inline VOID dagu_iobuf_out_init(DaguIoBufOut *o, UINT8 *base, UINT32 cap)
{
    o->base = base;
    o->cap = cap;
    o->pos = 0u;
    o->over = FALSE;
}

/* Reserves one slice of `len` bytes: writes its word, aligns, zero-fills the payload and hands
 * the caller the pointer to write into. Returns 0 (and marks over) when it does not fit. */
static inline UINT8 *dagu_iobuf_out_reserve(DaguIoBufOut *o, UINT32 len)
{
    UINT8 *dst;
    UINT32 i;

    if (o->over) return 0;
    if (o->pos + 4u > o->cap) {
        o->over = TRUE;
        return 0;
    }
    o->base[o->pos + 0u] = (UINT8)(len & 0xffu);
    o->base[o->pos + 1u] = (UINT8)((len >> 8) & 0xffu);
    o->base[o->pos + 2u] = (UINT8)((len >> 16) & 0xffu);
    o->base[o->pos + 3u] = (UINT8)((len >> 24) & 0xffu);
    o->pos += 4u;
    if (len == 0u) return o->base + o->pos;   /* no payload, no padding */
    if ((o->pos & 7u) != 0u) {
        const UINT32 pad = 8u - (o->pos & 7u);
        if (o->pos + pad > o->cap) {
            o->over = TRUE;
            return 0;
        }
        for (i = 0u; i < pad; ++i) o->base[o->pos + i] = 0u;
        o->pos += pad;
    }
    if (len > o->cap - o->pos) {
        o->over = TRUE;
        return 0;
    }
    dst = o->base + o->pos;
    for (i = 0u; i < len; ++i) dst[i] = 0u;
    o->pos += len;
    return dst;
}

/* Reserves and copies in one step. */
static inline BOOL dagu_iobuf_out_put(DaguIoBufOut *o, const UINT8 *src, UINT32 len)
{
    UINT8 *dst = dagu_iobuf_out_reserve(o, len);
    UINT32 i;

    if (dst == 0) return FALSE;
    if (src != 0) {
        for (i = 0u; i < len; ++i) dst[i] = src[i];
    }
    return TRUE;
}

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SLPI_IOBUF_H */
