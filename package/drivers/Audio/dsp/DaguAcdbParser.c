/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * DaguAcdbParser.c -- pure-C Qualcomm QCMSNDDB ACDB parser for dagu audio.
 *
 * No IOKit, no heap allocation, no static constructors. Every read is
 * bounds-checked against the caller-supplied length before it is used.
 */
#include "DaguAcdbParser.h"

#define DAGU_ACDB_AMDB_TAG_MODULE_ID  0x131b0u
#define DAGU_ACDB_AMDB_TAG_NAMES      0x131b2u

typedef struct {
    UINTN chunk_off;    /* offset of the 12-byte chunk header */
    UINTN payload_off;  /* offset of the chunk payload */
    UINTN payload_len;  /* chunk payload length */
} DaguAcdbChunk;

/* ---------------- little-endian helpers ---------------- */


static UINT32 dagu_acdb_rd32(const UINT8 *p)
{
    return (UINT32)p[0]
         | ((UINT32)p[1] << 8)
         | ((UINT32)p[2] << 16)
         | ((UINT32)p[3] << 24);
}

static VOID dagu_acdb_wr16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static VOID dagu_acdb_wr32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
    p[2] = (UINT8)((v >> 16) & 0xFFu);
    p[3] = (UINT8)((v >> 24) & 0xFFu);
}

/* ---------------- small string / byte helpers ---------------- */

static BOOL dagu_acdb_tag8_is(const UINT8 *p, const char *tag)
{
    UINTN i;
    for (i = 0; i < 8u; i++) {
        if (p[i] != (UINT8)tag[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL dagu_acdb_tag4_is(const UINT8 *p, const char *tag)
{
    UINTN i;
    for (i = 0; i < 4u; i++) {
        if (p[i] != (UINT8)tag[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

/* Chunk names are 8 bytes, space-padded on the right. */
static BOOL dagu_acdb_chunk_name_is(const UINT8 *name, const char *want)
{
    UINTN i;
    BOOL ended = FALSE;
    for (i = 0; i < 8u; i++) {
        UINT8 w;
        if (!ended) {
            if (want[i] == '\0') {
                ended = TRUE;
                w = (UINT8)' ';
            } else {
                w = (UINT8)want[i];
            }
        } else {
            w = (UINT8)' ';
        }
        if (name[i] != w) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL dagu_acdb_bytes_contain(const UINT8 *hay, UINTN hay_len,
                                    const char *needle, UINTN needle_len)
{
    UINTN i;
    UINTN j;
    if (needle_len == 0u || hay_len < needle_len) {
        return FALSE;
    }
    for (i = 0; i + needle_len <= hay_len; i++) {
        for (j = 0; j < needle_len; j++) {
            if (hay[i + j] != (UINT8)needle[j]) {
                break;
            }
        }
        if (j == needle_len) {
            return TRUE;
        }
    }
    return FALSE;
}

/* ---------------- container / chunk scanner ---------------- */

static DaguAcdbStatus dagu_acdb_validate_container(const UINT8 *buf, UINTN len)
{
    UINTN body_len;
    UINT32 fs1;
    UINT32 fs2;

    if (buf == NULL) {
        return DaguAcdbInvalid;
    }
    if (len < DAGU_ACDB_CONTAINER_HEADER_BYTES) {
        return DaguAcdbInvalid;
    }
    if (!dagu_acdb_tag8_is(buf, "QCMSNDDB")) {
        return DaguAcdbInvalid;
    }
    body_len = len - DAGU_ACDB_CONTAINER_HEADER_BYTES;
    if (body_len > (UINTN)0xFFFFFFFFu) {
        return DaguAcdbInvalid;
    }
    fs1 = dagu_acdb_rd32(buf + 24u);
    fs2 = dagu_acdb_rd32(buf + 28u);
    if (fs1 != (UINT32)body_len || fs2 != (UINT32)body_len) {
        return DaguAcdbCorrupt;
    }
    if (!dagu_acdb_tag4_is(buf + 16u, "AVDB") &&
        !dagu_acdb_tag4_is(buf + 16u, "GCDB") &&
        !dagu_acdb_tag4_is(buf + 16u, "AMDB")) {
        return DaguAcdbInvalid;
    }
    return DaguAcdbOk;
}

/* Walk the complete chunk list, validating every chunk, and return the first
 * chunk whose name matches `name`. */
static DaguAcdbStatus dagu_acdb_find_chunk(const UINT8 *buf, UINTN len,
                                           const char *name, DaguAcdbChunk *out)
{
    DaguAcdbStatus st;
    UINTN off;
    BOOL found = FALSE;
    DaguAcdbChunk hit;

    st = dagu_acdb_validate_container(buf, len);
    if (st != DaguAcdbOk) {
        return st;
    }

    hit.chunk_off = 0;
    hit.payload_off = 0;
    hit.payload_len = 0;
    off = DAGU_ACDB_CONTAINER_HEADER_BYTES;

    while (off < len) {
        UINTN plen;
        if (len - off < DAGU_ACDB_CHUNK_HEADER_BYTES) {
            return DaguAcdbCorrupt;
        }
        plen = (UINTN)dagu_acdb_rd32(buf + off + 8u);
        if (plen > len - off - DAGU_ACDB_CHUNK_HEADER_BYTES) {
            return DaguAcdbCorrupt;
        }
        if (!found && dagu_acdb_chunk_name_is(buf + off, name)) {
            hit.chunk_off = off;
            hit.payload_off = off + DAGU_ACDB_CHUNK_HEADER_BYTES;
            hit.payload_len = plen;
            found = TRUE;
        }
        off += DAGU_ACDB_CHUNK_HEADER_BYTES + plen;
    }
    if (off != len) {
        return DaguAcdbCorrupt;
    }
    if (!found) {
        return DaguAcdbNotFound;
    }
    *out = hit;
    return DaguAcdbOk;
}

/* Resolve a DATAPOOL TLV at byte offset `off` within the DATAPOOL chunk. */
static DaguAcdbStatus dagu_acdb_resolve_tlv(const UINT8 *buf,
                                            const DaguAcdbChunk *pool,
                                            UINT32 off,
                                            const UINT8 **out_ptr,
                                            UINTN *out_len)
{
    UINTN offn = (UINTN)off;
    UINTN tlv_len;

    if (offn > pool->payload_len || pool->payload_len - offn < 4u) {
        return DaguAcdbCorrupt;
    }
    tlv_len = (UINTN)dagu_acdb_rd32(buf + pool->payload_off + offn);
    if (tlv_len > pool->payload_len - offn - 4u) {
        return DaguAcdbCorrupt;
    }
    *out_ptr = buf + pool->payload_off + offn + 4u;
    *out_len = tlv_len;
    return DaguAcdbOk;
}

/* ---------------- device / global property lookups ---------------- */

DaguAcdbStatus dagu_acdb_find_device_prop(const UINT8 *buf, UINTN len,
                                          UINT32 device_id, UINT32 prop_id,
                                          const UINT8 **out_ptr, UINTN *out_len)
{
    DaguAcdbStatus st;
    DaguAcdbChunk lut;
    DaguAcdbChunk pool;
    UINT32 count;
    UINT32 i;

    if (out_ptr == NULL || out_len == NULL) {
        return DaguAcdbInvalid;
    }
    *out_ptr = NULL;
    *out_len = 0;

    st = dagu_acdb_find_chunk(buf, len, "DPROPLUT", &lut);
    if (st != DaguAcdbOk) {
        return st;
    }
    st = dagu_acdb_find_chunk(buf, len, "DATAPOOL", &pool);
    if (st != DaguAcdbOk) {
        return st;
    }
    if (lut.payload_len < 4u) {
        return DaguAcdbCorrupt;
    }
    count = dagu_acdb_rd32(buf + lut.payload_off);
    if ((UINTN)count > (lut.payload_len - 4u) / 12u) {
        return DaguAcdbCorrupt;
    }
    for (i = 0; i < count; i++) {
        const UINT8 *e = buf + lut.payload_off + 4u + (UINTN)i * 12u;
        if (dagu_acdb_rd32(e) == device_id && dagu_acdb_rd32(e + 4u) == prop_id) {
            return dagu_acdb_resolve_tlv(buf, &pool, dagu_acdb_rd32(e + 8u),
                                         out_ptr, out_len);
        }
    }
    return DaguAcdbNotFound;
}

DaguAcdbStatus dagu_acdb_get_app_topology(const UINT8 *buf, UINTN len,
                                          UINT32 device_id, UINT32 app_type,
                                          UINT32 *out_topology_id)
{
    DaguAcdbStatus st;
    const UINT8 *ptr;
    UINTN plen;
    UINTN i;

    if (out_topology_id == NULL) {
        return DaguAcdbInvalid;
    }
    *out_topology_id = 0;

    /* Property 0x113ad is a raw array of {app_type, topology_id} u32 pairs. */
    st = dagu_acdb_find_device_prop(buf, len, device_id,
                                    DAGU_ACDB_PROP_APP_TOPOLOGY_MAP, &ptr, &plen);
    if (st == DaguAcdbOk) {
        if ((plen % 8u) != 0u) {
            return DaguAcdbCorrupt;
        }
        for (i = 0; i + 8u <= plen; i += 8u) {
            if (dagu_acdb_rd32(ptr + i) == app_type) {
                *out_topology_id = dagu_acdb_rd32(ptr + i + 4u);
                return DaguAcdbOk;
            }
        }
    } else if (st != DaguAcdbNotFound) {
        return st;
    }

    if (app_type == 0u) {
        st = dagu_acdb_find_device_prop(buf, len, device_id,
                                        DAGU_ACDB_PROP_BASE_TOPOLOGY, &ptr, &plen);
        if (st != DaguAcdbOk) {
            return st;
        }
        if (plen < 4u) {
            return DaguAcdbCorrupt;
        }
        *out_topology_id = dagu_acdb_rd32(ptr);
        return DaguAcdbOk;
    }
    return DaguAcdbNotFound;
}

DaguAcdbStatus dagu_acdb_find_global_prop(const UINT8 *global_buf, UINTN global_len,
                                          UINT32 prop_id,
                                          const UINT8 **out_ptr, UINTN *out_len)
{
    DaguAcdbStatus st;
    DaguAcdbChunk lut;
    DaguAcdbChunk pool;
    UINT32 count;
    UINT32 i;

    if (out_ptr == NULL || out_len == NULL) {
        return DaguAcdbInvalid;
    }
    *out_ptr = NULL;
    *out_len = 0;

    st = dagu_acdb_find_chunk(global_buf, global_len, "GPROPLUT", &lut);
    if (st != DaguAcdbOk) {
        return st;
    }
    st = dagu_acdb_find_chunk(global_buf, global_len, "DATAPOOL", &pool);
    if (st != DaguAcdbOk) {
        return st;
    }
    if (lut.payload_len < 4u) {
        return DaguAcdbCorrupt;
    }
    count = dagu_acdb_rd32(global_buf + lut.payload_off);
    if ((UINTN)count > (lut.payload_len - 4u) / 8u) {
        return DaguAcdbCorrupt;
    }
    for (i = 0; i < count; i++) {
        const UINT8 *e = global_buf + lut.payload_off + 4u + (UINTN)i * 8u;
        if (dagu_acdb_rd32(e) == prop_id) {
            return dagu_acdb_resolve_tlv(global_buf, &pool, dagu_acdb_rd32(e + 4u),
                                         out_ptr, out_len);
        }
    }
    return DaguAcdbNotFound;
}

DaguAcdbStatus dagu_acdb_get_adm_custom_topologies(const UINT8 *global_buf,
                                                   UINTN global_len,
                                                   const UINT8 **out_ptr, UINTN *out_len)
{
    return dagu_acdb_find_global_prop(global_buf, global_len,
                                      DAGU_ACDB_PROP_ADM_CUSTOM_TOPOLOGIES,
                                      out_ptr, out_len);
}

/* ---------------- AVCS topology table (global property 0x132ac) ---------------- */

static BOOL dagu_acdb_avcs_wanted(const UINT32 *want_ids, UINT32 want_count, UINT32 topology_id)
{
    UINT32 i;
    for (i = 0; i < want_count; i++) {
        if (want_ids[i] == topology_id) {
            return TRUE;
        }
    }
    return FALSE;
}

static UINTN dagu_acdb_avcs_entry_bytes(UINT32 version, UINT32 num_modules)
{
    const UINTN per_module = (version == 2u) ? 8u : 4u;
    return 16u + (UINTN)num_modules * per_module;
}

/* TRUE when an entry with this topology id has already been copied into out_buf. */
static BOOL dagu_acdb_avcs_emitted(const UINT8 *out_buf, UINT32 emitted, UINT32 topology_id)
{
    UINTN off = 4u;
    UINT32 i;
    for (i = 0; i < emitted; i++) {
        const UINT32 version = dagu_acdb_rd32(out_buf + off);
        if (dagu_acdb_rd32(out_buf + off + 4u) == topology_id) {
            return TRUE;
        }
        off += dagu_acdb_avcs_entry_bytes(version, dagu_acdb_rd32(out_buf + off + 12u));
    }
    return FALSE;
}

DaguAcdbStatus dagu_acdb_extract_avcs_topologies(const UINT8 *global_buf, UINTN global_len,
                                                 const UINT32 *want_ids, UINT32 want_count,
                                                 UINT8 *out_buf, UINTN out_cap,
                                                 UINT32 *out_bytes, UINT32 *out_found)
{
    DaguAcdbStatus st;
    const UINT8 *blob = NULL;
    UINTN blob_len = 0;
    UINT32 total_topos;
    UINT32 i;
    UINT32 emitted = 0;
    UINTN pos = 4u;
    UINTN out_off = 4u;

    if (global_buf == NULL || want_ids == NULL || out_buf == NULL || out_bytes == NULL ||
        out_found == NULL) {
        return DaguAcdbInvalid;
    }
    *out_bytes = 0u;
    *out_found = 0u;
    if (out_cap < 4u) {
        return DaguAcdbOverflow;
    }

    st = dagu_acdb_find_global_prop(global_buf, global_len,
                                    DAGU_ACDB_GPROP_AVCS_TOPOLOGIES, &blob, &blob_len);
    if (st != DaguAcdbOk) {
        return st;
    }
    if (blob_len < 4u) {
        return DaguAcdbCorrupt;
    }
    total_topos = dagu_acdb_rd32(blob);

    for (i = 0; i < total_topos; i++) {
        UINT32 version;
        UINT32 topology_id;
        UINT32 num_modules;
        UINTN per_module;
        UINTN entry_bytes;

        if (blob_len - pos < 16u) {
            return DaguAcdbCorrupt;
        }
        version = dagu_acdb_rd32(blob + pos);
        topology_id = dagu_acdb_rd32(blob + pos + 4u);
        num_modules = dagu_acdb_rd32(blob + pos + 12u);
        if (version == 2u) {
            per_module = 8u;
        } else if (version == 0u) {
            per_module = 4u;
        } else {
            return DaguAcdbCorrupt;
        }
        if ((UINTN)num_modules > (blob_len - pos - 16u) / per_module) {
            return DaguAcdbCorrupt;
        }
        entry_bytes = 16u + (UINTN)num_modules * per_module;

        if (dagu_acdb_avcs_wanted(want_ids, want_count, topology_id) &&
            !dagu_acdb_avcs_emitted(out_buf, emitted, topology_id)) {
            UINTN k;
            if (entry_bytes > out_cap - out_off) {
                *out_bytes = 0u;
                *out_found = 0u;
                return DaguAcdbOverflow;
            }
            for (k = 0; k < entry_bytes; k++) {
                out_buf[out_off + k] = blob[pos + k];
            }
            out_off += entry_bytes;
            emitted++;
        }
        pos += entry_bytes;
    }

    if (emitted == 0u) {
        return DaguAcdbNotFound;
    }
    dagu_acdb_wr32(out_buf, emitted);
    *out_bytes = (UINT32)out_off;
    *out_found = emitted;
    return DaguAcdbOk;
}

/* ---------------- AMDB dynamic module detection ---------------- */

/* Parse the b2 (names) record payload and report whether any string names a
 * shared object (".so"). Payload layout: u32 string_count, then
 * string_count * {u32 length, u8 bytes[length]} (length is 4-byte padded). */
static BOOL dagu_acdb_amdb_record_has_so(const UINT8 *buf, UINTN rec_off,
                                         UINTN rec_end)
{
    UINT32 string_count;
    UINTN sp;
    UINT32 i;

    if (rec_end - rec_off < 16u) {
        return FALSE;
    }
    string_count = dagu_acdb_rd32(buf + rec_off + 12u);
    sp = rec_off + 16u;
    if ((UINTN)string_count > (rec_end - sp) / 8u) {
        return FALSE;
    }
    for (i = 0; i < string_count; i++) {
        UINTN slen;
        if (rec_end - sp < 4u) {
            return FALSE;
        }
        slen = (UINTN)dagu_acdb_rd32(buf + sp);
        sp += 4u;
        if (slen > rec_end - sp) {
            return FALSE;
        }
        if (dagu_acdb_bytes_contain(buf + sp, slen, ".so", 3u)) {
            return TRUE;
        }
        sp += slen;
    }
    return FALSE;
}

static BOOL dagu_acdb_amdb_block_matches(const UINT8 *buf, UINTN block_off,
                                         UINTN block_end, UINT32 module_id)
{
    UINTN pos = block_off;
    BOOL id_found = FALSE;
    BOOL so_found = FALSE;

    while (block_end - pos >= 12u) {
        UINT32 tag = dagu_acdb_rd32(buf + pos);
        UINTN rec_size = (UINTN)dagu_acdb_rd32(buf + pos + 8u);
        UINTN rec_end;

        if (rec_size < 12u || rec_size > block_end - pos) {
            return FALSE;
        }
        rec_end = pos + rec_size;
        if (tag == DAGU_ACDB_AMDB_TAG_MODULE_ID) {
            /* payload: u32 index, u32 module_id */
            if (rec_size >= 20u && dagu_acdb_rd32(buf + pos + 16u) == module_id) {
                id_found = TRUE;
            }
        } else if (tag == DAGU_ACDB_AMDB_TAG_NAMES) {
            if (dagu_acdb_amdb_record_has_so(buf, pos, rec_end)) {
                so_found = TRUE;
            }
        }
        pos = rec_end;
    }
    if (pos != block_end) {
        return FALSE;
    }
    return id_found && so_found;
}

BOOL dagu_acdb_amdb_has_dynamic_module(const UINT8 *amdb_buf, UINTN amdb_len,
                                       UINT32 module_id)
{
    DaguAcdbStatus st;
    DaguAcdbChunk chunk;
    const UINT8 *base;
    UINTN total;
    UINTN pos = 0;

    if (amdb_buf == NULL) {
        return FALSE;
    }
    st = dagu_acdb_find_chunk(amdb_buf, amdb_len, "MREGINFO", &chunk);
    if (st != DaguAcdbOk) {
        return FALSE;
    }
    base = amdb_buf + chunk.payload_off;
    total = chunk.payload_len;

    while (total - pos >= 16u) {
        UINTN hdr_size = (UINTN)dagu_acdb_rd32(base + pos + 4u);
        UINTN block_size = (UINTN)dagu_acdb_rd32(base + pos + 12u);

        if (hdr_size < 16u || block_size < hdr_size || block_size > total - pos) {
            return FALSE;
        }
        if (dagu_acdb_amdb_block_matches(base, pos + hdr_size, pos + block_size,
                                         module_id)) {
            return TRUE;
        }
        pos += block_size;
    }
    if (pos != total) {
        return FALSE;
    }
    return FALSE;
}

/* ---------------- ADM calibration param_hdr_v3 packer ---------------- */


/* Parse and validate the AGIILUT0/AGIICDFT/AGIICDOT row for the requested
 * (device, sample_rate, app_type). Returns the CDFT/CDOT block offsets and the
 * entry count through out parameters. */
static DaguAcdbStatus dagu_acdb_lookup_cal_row(const UINT8 *buf, UINTN len,
                                               UINT32 device_id, UINT32 sample_rate,
                                               UINT32 app_type,
                                               DaguAcdbChunk *out_cdf,
                                               DaguAcdbChunk *out_dot,
                                               DaguAcdbChunk *out_pool,
                                               UINTN *out_cdf_off,
                                               UINTN *out_dot_off,
                                               UINT32 *out_count)
{
    DaguAcdbStatus st;
    DaguAcdbChunk lut;
    UINT32 count;
    UINT32 i;
    BOOL found = FALSE;
    UINTN cdf_off = 0;
    UINTN dot_off = 0;

    st = dagu_acdb_find_chunk(buf, len, "AGIILUT0", &lut);
    if (st != DaguAcdbOk) {
        return st;
    }
    st = dagu_acdb_find_chunk(buf, len, "AGIICDFT", out_cdf);
    if (st != DaguAcdbOk) {
        return st;
    }
    st = dagu_acdb_find_chunk(buf, len, "AGIICDOT", out_dot);
    if (st != DaguAcdbOk) {
        return st;
    }
    st = dagu_acdb_find_chunk(buf, len, "DATAPOOL", out_pool);
    if (st != DaguAcdbOk) {
        return st;
    }
    if (lut.payload_len < 4u) {
        return DaguAcdbCorrupt;
    }
    count = dagu_acdb_rd32(buf + lut.payload_off);
    if ((UINTN)count > (lut.payload_len - 4u) / 20u) {
        return DaguAcdbCorrupt;
    }
    for (i = 0; i < count; i++) {
        const UINT8 *e = buf + lut.payload_off + 4u + (UINTN)i * 20u;
        if (dagu_acdb_rd32(e) == device_id &&
            dagu_acdb_rd32(e + 4u) == sample_rate &&
            dagu_acdb_rd32(e + 8u) == app_type) {
            cdf_off = (UINTN)dagu_acdb_rd32(e + 12u);
            dot_off = (UINTN)dagu_acdb_rd32(e + 16u);
            found = TRUE;
            break;
        }
    }
    if (!found) {
        return DaguAcdbNotFound;
    }

    /* Validate the CDFT block: u32 n, then n * 12-byte records. */
    if (cdf_off > out_cdf->payload_len || out_cdf->payload_len - cdf_off < 4u) {
        return DaguAcdbCorrupt;
    }
    count = dagu_acdb_rd32(buf + out_cdf->payload_off + cdf_off);
    if ((UINTN)count > (out_cdf->payload_len - cdf_off - 4u) / 12u) {
        return DaguAcdbCorrupt;
    }
    {
        UINT32 dot_count;
        /* Validate the CDOT block and require matching counts. */
        if (dot_off > out_dot->payload_len || out_dot->payload_len - dot_off < 4u) {
            return DaguAcdbCorrupt;
        }
        dot_count = dagu_acdb_rd32(buf + out_dot->payload_off + dot_off);
        if ((UINTN)dot_count > (out_dot->payload_len - dot_off - 4u) / 4u) {
            return DaguAcdbCorrupt;
        }
        if (dot_count != count) {
            return DaguAcdbCorrupt;
        }
    }

    *out_cdf_off = cdf_off;
    *out_dot_off = dot_off;
    *out_count = count;
    return DaguAcdbOk;
}

DaguAcdbStatus dagu_acdb_pack_adm_cal_v3(const UINT8 *buf, UINTN len,
                                         UINT32 device_id, UINT32 sample_rate,
                                         UINT32 app_type,
                                         const UINT8 *amdb_buf, UINTN amdb_len,
                                         UINT8 *out_buf, UINTN out_cap,
                                         DaguAcdbAdmCalInfo *out_info)
{
    DaguAcdbStatus st;
    DaguAcdbChunk cdf;
    DaguAcdbChunk dot;
    DaguAcdbChunk pool;
    UINTN cdf_off = 0;
    UINTN dot_off = 0;
    UINT32 count = 0;
    UINT32 i;
    UINT32 topology = 0;
    UINT64 total = 0;
    UINT32 max_param = 0;
    BOOL has_dynamic = FALSE;
    UINT32 first_dynamic = 0;
    UINTN write_off = 0;

    if (out_info == NULL) {
        return DaguAcdbInvalid;
    }
    out_info->param_count = 0;
    out_info->packed_bytes = 0;
    out_info->max_param_bytes = 0;
    out_info->topology_id = 0;
    out_info->has_dynamic_module = FALSE;
    out_info->first_dynamic_module_id = 0;

    if (buf == NULL) {
        return DaguAcdbInvalid;
    }

    st = dagu_acdb_lookup_cal_row(buf, len, device_id, sample_rate, app_type,
                                  &cdf, &dot, &pool, &cdf_off, &dot_off, &count);
    if (st != DaguAcdbOk) {
        return st;
    }

    /* Best-effort topology id; packing still succeeds if the map is absent. */
    if (dagu_acdb_get_app_topology(buf, len, device_id, app_type, &topology) ==
        DaguAcdbOk) {
        out_info->topology_id = topology;
    }

    /* Pass 1: validate every entry, size the output, detect dynamic modules. */
    for (i = 0; i < count; i++) {
        const UINT8 *rec = buf + cdf.payload_off + cdf_off + 4u + (UINTN)i * 12u;
        const UINT8 *payload;
        UINTN payload_len;
        UINTN padded_len;
        UINT32 module_id;
        UINT32 instance_id;
        UINT32 pool_off;

        module_id = dagu_acdb_rd32(rec);
        instance_id = dagu_acdb_rd32(rec + 4u);
        if (instance_id > 0xFFFFu) {
            return DaguAcdbCorrupt;
        }
        pool_off = dagu_acdb_rd32(buf + dot.payload_off + dot_off + 4u +
                                  (UINTN)i * 4u);
        st = dagu_acdb_resolve_tlv(buf, &pool, pool_off, &payload, &payload_len);
        if (st != DaguAcdbOk) {
            return st;
        }
        if (payload_len > (UINTN)0xFFFFFFFCu) {
            return DaguAcdbCorrupt;
        }
        padded_len = (payload_len + 3u) & ~(UINTN)3u;
        total += (UINT64)DAGU_ACDB_PARAM_HDR_V3_BYTES + (UINT64)padded_len;
        if (total > 0xFFFFFFFFull) {
            return DaguAcdbCorrupt;
        }
        if (payload_len > (UINTN)max_param) {
            max_param = (UINT32)payload_len;
        }
        if (!has_dynamic && amdb_buf != NULL && amdb_len != 0u &&
            dagu_acdb_amdb_has_dynamic_module(amdb_buf, amdb_len, module_id)) {
            has_dynamic = TRUE;
            first_dynamic = module_id;
        }
    }

    out_info->param_count = count;
    out_info->packed_bytes = (UINT32)total;
    out_info->max_param_bytes = max_param;
    out_info->has_dynamic_module = has_dynamic;
    out_info->first_dynamic_module_id = has_dynamic ? first_dynamic : 0;

    if (total > (UINT64)out_cap) {
        return DaguAcdbOverflow;
    }
    if (total != 0u && out_buf == NULL) {
        return DaguAcdbInvalid;
    }

    /* Pass 2: emit param_hdr_v3 records with 4-byte padded payloads. */
    for (i = 0; i < count; i++) {
        const UINT8 *rec = buf + cdf.payload_off + cdf_off + 4u + (UINTN)i * 12u;
        const UINT8 *payload;
        UINTN payload_len;
        UINTN padded_len;
        UINTN j;
        UINT32 pool_off;

        pool_off = dagu_acdb_rd32(buf + dot.payload_off + dot_off + 4u +
                                  (UINTN)i * 4u);
        st = dagu_acdb_resolve_tlv(buf, &pool, pool_off, &payload, &payload_len);
        if (st != DaguAcdbOk) {
            return st;
        }
        padded_len = (payload_len + 3u) & ~(UINTN)3u;

        dagu_acdb_wr32(out_buf + write_off, dagu_acdb_rd32(rec));
        dagu_acdb_wr16(out_buf + write_off + 4u,
                       (UINT16)dagu_acdb_rd32(rec + 4u));
        dagu_acdb_wr16(out_buf + write_off + 6u, 0u);
        dagu_acdb_wr32(out_buf + write_off + 8u, dagu_acdb_rd32(rec + 8u));
        dagu_acdb_wr32(out_buf + write_off + 12u, (UINT32)payload_len);
        for (j = 0; j < payload_len; j++) {
            out_buf[write_off + DAGU_ACDB_PARAM_HDR_V3_BYTES + j] = payload[j];
        }
        for (j = payload_len; j < padded_len; j++) {
            out_buf[write_off + DAGU_ACDB_PARAM_HDR_V3_BYTES + j] = 0u;
        }
        write_off += (UINTN)DAGU_ACDB_PARAM_HDR_V3_BYTES + padded_len;
    }

    out_info->packed_bytes = (UINT32)write_off;
    return DaguAcdbOk;
}

/* ---------------- ACFP pack header ---------------- */

DaguAcdbStatus dagu_acdb_parse_pack_header(const UINT8 *buf, UINTN len,
                                           DaguAcdbPackHeader *out_hdr)
{
    DaguAcdbPackHeader hdr;
    UINT32 seg_off[4];
    UINT32 seg_len[4];
    UINTN i;

    if (out_hdr == NULL) {
        return DaguAcdbInvalid;
    }
    if (buf == NULL || len < DAGU_ACDB_PACK_HEADER_BYTES) {
        return DaguAcdbInvalid;
    }
    if (!dagu_acdb_tag4_is(buf, "ACFP")) {
        return DaguAcdbInvalid;
    }
    if (dagu_acdb_rd32(buf + 4u) != DAGU_ACDB_PACK_VERSION) {
        return DaguAcdbInvalid;
    }

    hdr.flags = dagu_acdb_rd32(buf + 8u);
    hdr.total_size = dagu_acdb_rd32(buf + 12u);
    hdr.speaker_off = dagu_acdb_rd32(buf + 16u);
    hdr.speaker_len = dagu_acdb_rd32(buf + 20u);
    hdr.handset_off = dagu_acdb_rd32(buf + 24u);
    hdr.handset_len = dagu_acdb_rd32(buf + 28u);
    hdr.global_off = dagu_acdb_rd32(buf + 32u);
    hdr.global_len = dagu_acdb_rd32(buf + 36u);
    hdr.amdb_off = dagu_acdb_rd32(buf + 40u);
    hdr.amdb_len = dagu_acdb_rd32(buf + 44u);

    if (hdr.total_size < DAGU_ACDB_PACK_HEADER_BYTES ||
        (UINTN)hdr.total_size > len) {
        return DaguAcdbCorrupt;
    }

    seg_off[0] = hdr.speaker_off;
    seg_len[0] = hdr.speaker_len;
    seg_off[1] = hdr.handset_off;
    seg_len[1] = hdr.handset_len;
    seg_off[2] = hdr.global_off;
    seg_len[2] = hdr.global_len;
    seg_off[3] = hdr.amdb_off;
    seg_len[3] = hdr.amdb_len;

    for (i = 0; i < 4u; i++) {
        UINT64 end = (UINT64)seg_off[i] + (UINT64)seg_len[i];
        if (seg_len[i] != 0u) {
            if (seg_off[i] < DAGU_ACDB_PACK_HEADER_BYTES) {
                return DaguAcdbCorrupt;
            }
            if (end > (UINT64)hdr.total_size) {
                return DaguAcdbCorrupt;
            }
        }
    }

    if (hdr.flags == 0u) {
        return DaguAcdbEmpty;
    }

    *out_hdr = hdr;
    return DaguAcdbOk;
}
