/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CS35L41 Halo DSP firmware/tuning/calibration core: see DaguCs35l41DspCore.h.
 * Pure C, no dependencies beyond types.h, no logging, no global state. */
#include "DaguCs35l41DspCore.h"

/* ------------------------------------------------------------------------- */
/* Small endian helpers                                                      */
/* ------------------------------------------------------------------------- */
static UINT16 dsp_le16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 dsp_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT64 dsp_le64(const UINT8 *p)
{
    return (UINT64)dsp_le32(p) | ((UINT64)dsp_le32(p + 4) << 32);
}

static UINT32 dsp_be32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static BOOL dsp_magic(const UINT8 *p, const CHAR8 *magic)
{
    return (BOOL)(p[0] == (UINT8)magic[0] && p[1] == (UINT8)magic[1] &&
                  p[2] == (UINT8)magic[2] && p[3] == (UINT8)magic[3]);
}

/* ------------------------------------------------------------------------- */
/* 24-bit XM unpacker                                                        */
/* ------------------------------------------------------------------------- */
static VOID unpack24_group(const UINT8 *in, UINT32 out[4])
{
    const UINT32 r0 = dsp_be32(in);
    const UINT32 r1 = dsp_be32(in + 4);
    const UINT32 r2 = dsp_be32(in + 8);

    out[0] = r0 & 0x00FFFFFFu;
    out[1] = (r0 >> 24) | ((r1 & 0x0000FFFFu) << 8);
    out[2] = (r1 >> 16) | ((r2 & 0x000000FFu) << 16);
    out[3] = r2 >> 8;
}

UINT32 dagu_cs35l41_dsp_unpack_xm24(const UINT8 *in, UINT32 len, UINT32 *out,
                                    UINT32 out_capacity)
{
    UINT32 groups;
    UINT32 i;
    UINT32 written = 0u;

    if (!in || !out || (len % 12u) != 0u) return 0u;
    groups = len / 12u;
    if (groups > out_capacity / 4u) groups = out_capacity / 4u;
    for (i = 0u; i < groups; i++) {
        unpack24_group(in + i * 12u, out + written);
        written += 4u;
    }
    return written;
}

/* ------------------------------------------------------------------------- */
/* Region address calculation                                                */
/* ------------------------------------------------------------------------- */
UINT32 dagu_cs35l41_dsp_region_addr(UINT8 region_type, UINT32 word_off)
{
    switch (region_type) {
        case DAGU_CS35L41_WMFW_REGION_XM_PACKED:
            return (DAGU_CS35L41_DSP_XM_PACKED_BASE + word_off * 3u) & ~3u;
        case DAGU_CS35L41_WMFW_REGION_YM_PACKED:
            return (DAGU_CS35L41_DSP_YM_PACKED_BASE + word_off * 3u) & ~3u;
        case DAGU_CS35L41_WMFW_REGION_PM_PACKED:
            return DAGU_CS35L41_DSP_PM_PACKED_BASE + word_off * 5u;
        case DAGU_CS35L41_WMFW_REGION_XM_UNPACKED24:
            return DAGU_CS35L41_DSP_XM_UNPACKED24_BASE + word_off * 4u;
        case DAGU_CS35L41_WMFW_REGION_YM_UNPACKED24:
            return DAGU_CS35L41_DSP_YM_UNPACKED24_BASE + word_off * 4u;
        default:
            return 0u;
    }
}

/* ------------------------------------------------------------------------- */
/* CSFW pack header                                                          */
/* ------------------------------------------------------------------------- */
static BOOL csfw_slice_valid(UINT32 off, UINT32 len, UINT32 total)
{
    if (off < DAGU_CS35L41_CSFW_HEADER_BYTES) return 0;
    if (len == 0u) return 0;
    if (off > total) return 0;
    if (len > total - off) return 0;
    return 1;
}

DaguCsDspStatus dagu_cs35l41_dsp_parse_csfw(const UINT8 *data, UINT32 len,
                                            DaguCsDspCsfwHeader *out)
{
    UINT32 flags;
    UINT32 total_size;
    UINT32 i;

    if (!data || !out) return DaguCsDspErrNull;
    *out = (DaguCsDspCsfwHeader){0};

    if (len < DAGU_CS35L41_CSFW_HEADER_BYTES) return DaguCsDspErrTooShort;
    if (!dsp_magic(data, "CSFW")) return DaguCsDspErrMagic;
    if (dsp_le32(data + 4) != DAGU_CS35L41_CSFW_VERSION) return DaguCsDspErrVersion;

    flags = dsp_le32(data + 8);
    if (flags == 0u) return DaguCsDspEmpty; /* clean placeholder pack */
    if ((flags & ~DAGU_CS35L41_CSFW_FLAG_MASK) != 0u) return DaguCsDspErrFlags;

    total_size = dsp_le32(data + 12);
    if (total_size < DAGU_CS35L41_CSFW_HEADER_BYTES || total_size > len) {
        return DaguCsDspErrBounds;
    }

    out->flags = flags;
    out->total_size = total_size;
    out->wmfw_off = dsp_le32(data + 16);
    out->wmfw_len = dsp_le32(data + 20);
    for (i = 0u; i < DAGU_CS35L41_CSFW_AMP_COUNT; i++) {
        const UINT8 *cal = data + 64u + i * 16u;
        out->bin_off[i] = dsp_le32(data + 24u + i * 8u);
        out->bin_len[i] = dsp_le32(data + 28u + i * 8u);
        out->cal_valid[i] = (BOOL)(dsp_le32(cal) != 0u);
        out->cal_r[i] = dsp_le32(cal + 4u);
        out->cal_ambient[i] = dsp_le32(cal + 8u);
        out->cal_status[i] = dsp_le32(cal + 12u);
    }

    if ((flags & DAGU_CS35L41_CSFW_FLAG_FW_BINS) != 0u) {
        if (!csfw_slice_valid(out->wmfw_off, out->wmfw_len, total_size)) {
            return DaguCsDspErrBounds;
        }
        for (i = 0u; i < DAGU_CS35L41_CSFW_AMP_COUNT; i++) {
            if (!csfw_slice_valid(out->bin_off[i], out->bin_len[i], total_size)) {
                return DaguCsDspErrBounds;
            }
        }
    }

    return DaguCsDspOk;
}

/* ------------------------------------------------------------------------- */
/* WMFW v3 Halo firmware                                                     */
/* ------------------------------------------------------------------------- */
typedef struct {
    const UINT8 *xm0;
    UINT32 xm0_len;
    BOOL have_xm0;
    UINT32 region_count;
    DaguCsDspChunkCallback emit;
    VOID *context;
    UINT32 chunk_count;
} WmfwWalk;

static DaguCsDspStatus emit_chunks(UINT32 reg, const UINT8 *data, UINT32 len,
                                   DaguCsDspChunkCallback emit, VOID *context,
                                   UINT32 *chunk_count)
{
    while (len > 0u) {
        const UINT32 chunk = (len > DAGU_CS35L41_DSP_MAX_CHUNK_BYTES)
                                 ? DAGU_CS35L41_DSP_MAX_CHUNK_BYTES
                                 : len;
        if (chunk_count) (*chunk_count)++;
        if (!emit(context, reg, data, chunk)) return DaguCsDspErrCallback;
        reg += chunk; /* Halo addresses advance by bytes == registers */
        data += chunk;
        len -= chunk;
    }
    return DaguCsDspOk;
}

static DaguCsDspStatus wmfw_walk_regions(const UINT8 *data, UINT32 len, UINT32 header_len,
                                         WmfwWalk *walk)
{
    UINT32 pos = header_len;

    while (pos < len) {
        UINT32 word;
        UINT32 type;
        UINT32 word_off;
        UINT32 rlen;
        UINT32 data_off;
        UINT32 reg;
        DaguCsDspStatus st;

        if (len - pos < 8u) return DaguCsDspErrBounds;
        word = dsp_le32(data + pos);
        type = (word >> 24) & 0xFFu;
        word_off = word & 0x00FFFFFFu;
        rlen = dsp_le32(data + pos + 4u);
        data_off = pos + 8u;
        if (rlen > len - data_off) return DaguCsDspErrBounds;

        switch (type) {
            case DAGU_CS35L41_WMFW_REGION_PM_PACKED:
                if ((rlen % 20u) != 0u) return DaguCsDspErrAlign;
                break;
            case DAGU_CS35L41_WMFW_REGION_XM_PACKED:
                if ((rlen % 12u) != 0u) return DaguCsDspErrAlign;
                if (!walk->have_xm0 && word_off == 0u) {
                    walk->xm0 = data + data_off;
                    walk->xm0_len = rlen;
                    walk->have_xm0 = 1;
                }
                break;
            case DAGU_CS35L41_WMFW_REGION_YM_PACKED:
                if ((rlen % 12u) != 0u) return DaguCsDspErrAlign;
                break;
            case DAGU_CS35L41_WMFW_REGION_XM_UNPACKED24:
            case DAGU_CS35L41_WMFW_REGION_YM_UNPACKED24:
                if ((rlen % 4u) != 0u) return DaguCsDspErrAlign;
                break;
            case DAGU_CS35L41_WMFW_REGION_ALGORITHM_DATA:
            case DAGU_CS35L41_WMFW_REGION_METADATA:
            case DAGU_CS35L41_WMFW_REGION_NAME_TEXT:
            case DAGU_CS35L41_WMFW_REGION_INFO_TEXT:
                break;
            default:
                break; /* forward-compatible: skip unknown host metadata */
        }

        if (walk->emit != NULL) {
            reg = dagu_cs35l41_dsp_region_addr((UINT8)type, word_off);
            if (reg != 0u) {
                st = emit_chunks(reg, data + data_off, rlen, walk->emit, walk->context,
                                 &walk->chunk_count);
                if (st != DaguCsDspOk) return st;
            }
        }

        walk->region_count++;
        pos = data_off + rlen;
    }
    return DaguCsDspOk;
}

static const DaguCsDspAlg *wmfw_find_alg(const DaguCsDspWmfwInfo *info, UINT32 id)
{
    UINT32 i;
    if (!info) return NULL;
    if (info->n_algs > DAGU_CS35L41_WMFW_MAX_ALGS) return NULL;
    for (i = 0u; i < info->n_algs; i++) {
        if (info->algs[i].id == id) return &info->algs[i];
    }
    return NULL;
}

DaguCsDspStatus dagu_cs35l41_dsp_parse_wmfw(const UINT8 *data, UINT32 len,
                                            DaguCsDspWmfwInfo *out)
{
    UINT32 header_len;
    UINT32 i;
    UINT32 total_words;
    UINT32 nwords;
    UINT32 needed;
    WmfwWalk walk;
    DaguCsDspStatus st;
    UINT32 words[10u + DAGU_CS35L41_WMFW_MAX_ALGS * 6u + 1u];

    if (!data || !out) return DaguCsDspErrNull;
    *out = (DaguCsDspWmfwInfo){0};

    if (len < DAGU_CS35L41_WMFW_HEADER_MIN) return DaguCsDspErrTooShort;
    if (!dsp_magic(data, "WMFW")) return DaguCsDspErrMagic;
    header_len = dsp_le32(data + 4);
    if (header_len < DAGU_CS35L41_WMFW_HEADER_MIN || header_len > len) {
        return DaguCsDspErrHeader;
    }
    if (data[10] != DAGU_CS35L41_WMFW_CORE_HALO) return DaguCsDspErrCore;
    if (data[11] != DAGU_CS35L41_WMFW_VERSION) return DaguCsDspErrVersion;

    out->header_len = header_len;
    out->rev = dsp_le16(data + 8);
    out->core = data[10];
    out->ver = data[11];
    out->xm_size = dsp_le32(data + 12);
    out->ym_size = dsp_le32(data + 16);
    out->pm_size = dsp_le32(data + 20);
    out->zm_size = dsp_le32(data + 24);
    out->timestamp = dsp_le64(data + header_len - DAGU_CS35L41_WMFW_FOOTER_BYTES);
    out->checksum = dsp_le32(data + header_len - 4u);

    walk.xm0 = NULL;
    walk.xm0_len = 0u;
    walk.have_xm0 = 0;
    walk.region_count = 0u;
    walk.emit = NULL;
    walk.context = NULL;
    walk.chunk_count = 0u;
    st = wmfw_walk_regions(data, len, header_len, &walk);
    if (st != DaguCsDspOk) return st;
    if (!walk.have_xm0) return DaguCsDspErrAlg;

    /* First XM_PACKED region at word offset 0: unpack and parse the Halo ID
     * header, the per-algorithm table, and the 0xbedead terminator. */
    total_words = walk.xm0_len / 3u; /* 12 bytes -> 4 words */
    nwords = dagu_cs35l41_dsp_unpack_xm24(walk.xm0, walk.xm0_len, words,
                                           (UINT32)ARRAY_SIZE(words));
    if (total_words < 10u || nwords < 10u) return DaguCsDspErrAlg;

    out->core_id = words[0];
    out->block_rev = words[1];
    out->vendor_id = words[2];
    out->fw_id = words[3];
    out->fw_ver = words[4];
    out->fw_xm_base = words[5];
    out->fw_xm_size = words[6];
    out->fw_ym_base = words[7];
    out->fw_ym_size = words[8];
    out->n_algs = words[9];
    if (out->n_algs == 0u || out->n_algs > DAGU_CS35L41_WMFW_MAX_ALGS) {
        return DaguCsDspErrAlg;
    }
    needed = 10u + out->n_algs * 6u + 1u;
    if (total_words < needed || nwords < needed) return DaguCsDspErrAlg;

    for (i = 0u; i < out->n_algs; i++) {
        const UINT32 base = 10u + i * 6u;
        out->algs[i].id = words[base + 0u];
        out->algs[i].ver = words[base + 1u];
        out->algs[i].xm_base = words[base + 2u];
        out->algs[i].xm_size = words[base + 3u];
        out->algs[i].ym_base = words[base + 4u];
        out->algs[i].ym_size = words[base + 5u];
    }
    if (words[needed - 1u] != DAGU_CS35L41_WMFW_HALO_TERMINATOR) return DaguCsDspErrAlg;

    /* Derived runtime control addresses (not hardcoded guesses). */
    out->halo_state_addr = DAGU_CS35L41_DSP_XM_UNPACKED24_BASE + out->fw_xm_base * 4u;
    out->cspl_present = 0;
    for (i = 0u; i < out->n_algs; i++) {
        if (out->algs[i].id == DAGU_CS35L41_DSP_ALG_CSPL) {
            out->cspl_present = 1;
            out->cspl_xm_base = out->algs[i].xm_base;
            out->cal_r_addr =
                DAGU_CS35L41_DSP_XM_UNPACKED24_BASE + (out->cspl_xm_base + 6u) * 4u;
            out->cal_ambient_addr = out->cal_r_addr + 4u;
            out->cal_status_addr = out->cal_r_addr + 8u;
            out->cal_checksum_addr = out->cal_r_addr + 12u;
            out->cal_r_selected_addr = out->cal_r_addr + 16u;
            out->cal_set_status_addr = out->cal_r_addr + 20u;
            break;
        }
    }

    return DaguCsDspOk;
}

DaguCsDspStatus dagu_cs35l41_dsp_emit_wmfw_chunks(const UINT8 *wmfw, UINT32 wmfw_len,
                                                  DaguCsDspChunkCallback emit, VOID *context,
                                                  UINT32 *chunk_count)
{
    DaguCsDspWmfwInfo info;
    WmfwWalk walk;
    DaguCsDspStatus st;

    if (chunk_count) *chunk_count = 0u;
    if (!wmfw || !emit) return DaguCsDspErrNull;

    /* Fully validate (header, regions, alignment, Halo ID/algs) before emitting. */
    st = dagu_cs35l41_dsp_parse_wmfw(wmfw, wmfw_len, &info);
    if (st != DaguCsDspOk) return st;

    walk.xm0 = NULL;
    walk.xm0_len = 0u;
    walk.have_xm0 = 0;
    walk.region_count = 0u;
    walk.emit = emit;
    walk.context = context;
    walk.chunk_count = 0u;
    st = wmfw_walk_regions(wmfw, wmfw_len, info.header_len, &walk);
    if (chunk_count) *chunk_count = walk.chunk_count;
    return st;
}

/* ------------------------------------------------------------------------- */
/* WMDR v1 tuning bin                                                        */
/* ------------------------------------------------------------------------- */
static DaguCsDspStatus wmdr_walk(const UINT8 *bin, UINT32 bin_len, const DaguCsDspWmfwInfo *wmfw,
                                 DaguCsDspWmdrInfo *info, DaguCsDspChunkCallback emit,
                                 VOID *context, UINT32 *chunk_count)
{
    UINT32 header_len;
    UINT32 rev;
    UINT32 core_ver;
    UINT32 pos;
    UINT32 blocks = 0u;
    UINT32 writable = 0u;
    UINT32 writable_bytes = 0u;

    if (bin_len < DAGU_CS35L41_WMDR_HEADER_MIN) return DaguCsDspErrTooShort;
    if (!dsp_magic(bin, "WMDR")) return DaguCsDspErrMagic;
    header_len = dsp_le32(bin + 4);
    if (header_len < DAGU_CS35L41_WMDR_HEADER_MIN) return DaguCsDspErrHeader;
    if (header_len > bin_len) return DaguCsDspErrBounds;
    rev = dsp_be32(bin + 8);
    if ((rev & 0xFFu) != DAGU_CS35L41_WMDR_VERSION) return DaguCsDspErrVersion;
    core_ver = dsp_be32(bin + 12);

    pos = header_len;
    while (pos < bin_len) {
        UINT32 offset;
        UINT32 type;
        UINT32 alg_id;
        UINT32 blen;
        UINT32 data_off;
        UINT32 pad;
        UINT32 next;
        UINT32 reg = 0u;
        BOOL writable_type = 0;

        if (bin_len - pos < DAGU_CS35L41_WMDR_BLOCK_HEADER_BYTES) return DaguCsDspErrBounds;
        offset = dsp_le16(bin + pos);
        type = dsp_le16(bin + pos + 2u);
        alg_id = dsp_le32(bin + pos + 4u);
        /* ver at +8 and sr at +12 are informational for the write path. */
        blen = dsp_le32(bin + pos + 16u);
        data_off = pos + DAGU_CS35L41_WMDR_BLOCK_HEADER_BYTES;
        if (blen > bin_len - data_off) return DaguCsDspErrBounds;
        pad = (4u - (blen & 3u)) & 3u;
        if (pad > bin_len - data_off - blen) return DaguCsDspErrBounds;
        next = data_off + blen + pad;

        switch (type) {
            case DAGU_CS35L41_WMDR_BLOCK_NAME:
            case DAGU_CS35L41_WMDR_BLOCK_INFO:
            case DAGU_CS35L41_WMDR_BLOCK_META:
                break;
            case DAGU_CS35L41_WMDR_TYPE_PM_PACKED:
                /* PM is global (no per-algorithm base in the Halo map). */
                reg = DAGU_CS35L41_DSP_PM_PACKED_BASE + offset;
                writable_type = 1;
                break;
            case DAGU_CS35L41_WMDR_TYPE_XM_PACKED:
            case DAGU_CS35L41_WMDR_TYPE_YM_PACKED:
            case DAGU_CS35L41_WMDR_TYPE_XM_UNPACKED24:
            case DAGU_CS35L41_WMDR_TYPE_YM_UNPACKED24: {
                const DaguCsDspAlg *alg = wmfw_find_alg(wmfw, alg_id);
                if (!alg) return DaguCsDspErrAlg;
                if (type == DAGU_CS35L41_WMDR_TYPE_XM_PACKED) {
                    reg = ((DAGU_CS35L41_DSP_XM_PACKED_BASE + alg->xm_base * 3u) & ~3u) + offset;
                } else if (type == DAGU_CS35L41_WMDR_TYPE_YM_PACKED) {
                    reg = ((DAGU_CS35L41_DSP_YM_PACKED_BASE + alg->ym_base * 3u) & ~3u) + offset;
                } else if (type == DAGU_CS35L41_WMDR_TYPE_XM_UNPACKED24) {
                    reg = DAGU_CS35L41_DSP_XM_UNPACKED24_BASE + alg->xm_base * 4u + offset;
                } else {
                    reg = DAGU_CS35L41_DSP_YM_UNPACKED24_BASE + alg->ym_base * 4u + offset;
                }
                writable_type = 1;
                break;
            }
            default:
                break; /* forward-compatible: skip unknown metadata */
        }

        if (writable_type) {
            writable++;
            writable_bytes += blen;
            if (emit != NULL) {
                const DaguCsDspStatus st = emit_chunks(reg, bin + data_off, blen, emit, context,
                                                       chunk_count);
                if (st != DaguCsDspOk) return st;
            }
        }

        blocks++;
        pos = next;
    }

    if (info != NULL) {
        info->header_len = header_len;
        info->rev = rev;
        info->core_ver = core_ver;
        info->block_count = blocks;
        info->writable_block_count = writable;
        info->writable_bytes = writable_bytes;
    }
    return DaguCsDspOk;
}

DaguCsDspStatus dagu_cs35l41_dsp_parse_wmdr(const UINT8 *bin, UINT32 bin_len,
                                            const DaguCsDspWmfwInfo *wmfw,
                                            DaguCsDspWmdrInfo *out)
{
    if (!bin || !wmfw || !out) return DaguCsDspErrNull;
    *out = (DaguCsDspWmdrInfo){0};
    if (wmfw->n_algs > DAGU_CS35L41_WMFW_MAX_ALGS) return DaguCsDspErrAlg;
    return wmdr_walk(bin, bin_len, wmfw, out, NULL, NULL, NULL);
}

DaguCsDspStatus dagu_cs35l41_dsp_emit_chunks(const UINT8 *bin, UINT32 bin_len,
                                             const DaguCsDspWmfwInfo *wmfw,
                                             DaguCsDspChunkCallback emit, VOID *context,
                                             UINT32 *chunk_count)
{
    DaguCsDspWmdrInfo info;
    UINT32 count = 0u;
    DaguCsDspStatus st;

    if (chunk_count) *chunk_count = 0u;
    if (!bin || !wmfw || !emit) return DaguCsDspErrNull;
    if (wmfw->n_algs > DAGU_CS35L41_WMFW_MAX_ALGS) return DaguCsDspErrAlg;
    st = wmdr_walk(bin, bin_len, wmfw, &info, emit, context, &count);
    if (chunk_count) *chunk_count = count;
    return st;
}

/* ------------------------------------------------------------------------- */
/* Calibration checksum and MPU configuration                                */
/* ------------------------------------------------------------------------- */
UINT32 dagu_cs35l41_dsp_cal_checksum(UINT32 cal_r, UINT32 status)
{
    return cal_r + status;
}

static VOID append_write(DaguCsDspRegWrite *out, UINT32 capacity, UINT32 *count, UINT32 reg,
                         UINT32 value)
{
    if (!out || *count >= capacity) return;
    out[*count].reg = reg;
    out[*count].value = value;
    (*count)++;
}

UINT32 dagu_cs35l41_dsp_mpu_writes(DaguCsDspRegWrite *out, UINT32 capacity)
{
    UINT32 count = 0u;
    UINT32 bank;
    UINT32 regs[DAGU_CS35L41_MPU_REGS_PER_BANK];

    if (!out || capacity == 0u) return 0u;

    append_write(out, capacity, &count, DAGU_CS35L41_REG_HALO_MPU_LOCK_CONFIG,
                 DAGU_CS35L41_HALO_MPU_UNLOCK_KEY1);
    append_write(out, capacity, &count, DAGU_CS35L41_REG_HALO_MPU_LOCK_CONFIG,
                 DAGU_CS35L41_HALO_MPU_UNLOCK_KEY2);

    regs[0] = DAGU_CS35L41_MPU_OFF_XMEM;
    regs[1] = DAGU_CS35L41_MPU_OFF_YMEM;
    regs[2] = DAGU_CS35L41_MPU_OFF_WINDOW;
    regs[3] = DAGU_CS35L41_MPU_OFF_XREG;
    regs[4] = DAGU_CS35L41_MPU_OFF_YREG;
    for (bank = 0u; bank < DAGU_CS35L41_MPU_BANKS; bank++) {
        const UINT32 base = DAGU_CS35L41_MPU_BANK_BASE + bank * DAGU_CS35L41_MPU_BANK_STRIDE;
        UINT32 i;
        for (i = 0u; i < DAGU_CS35L41_MPU_REGS_PER_BANK; i++) {
            append_write(out, capacity, &count, base + regs[i], 0xFFFFFFFFu);
        }
    }

    append_write(out, capacity, &count, DAGU_CS35L41_REG_HALO_MPU_LOCK_CONFIG,
                 DAGU_CS35L41_HALO_MPU_LOCK_KEY);
    return count;
}

/* ------------------------------------------------------------------------- */
/* Factory OTP trim unpack (stock k81 otp_map_1 / otp_map_2)                 */
/*                                                                           */
/* The two tables and the six map entries below are transcribed verbatim     */
/* from vendor_qcom_opensource_audio-kernel cs35l41_k81/cs35l41-tables.c     */
/* (otp_map_1, otp_map_2, cs35l41_otp_map_map). Each map entry starts the    */
/* packed bit stream at (word_offset, bit_offset) inside otp_mem[32]; the    */
/* stream is LSB-first and continuous across word boundaries.                */
/* ------------------------------------------------------------------------- */
typedef struct {
    UINT32 reg;
    UINT8 shift;
    UINT8 size;
} OtpPackedElement;

typedef struct {
    UINT32 devid_otp;
    UINT32 id;
    const OtpPackedElement *map;
    UINT32 num_elements;
    UINT32 bit_offset;
    UINT32 word_offset;
} OtpMapElement;

static const OtpPackedElement otp_map_1[] = {
    {0x00002030u, 0u, 4u}, /* TRIM_OSC_FREQ_TRIM */
    {0x00002030u, 7u, 1u}, /* TRIM_OSC_TRIM_DONE */
    {0x0000208Cu, 24u, 6u}, /* TST_DIGREG_VREF_TRIM */
    {0x00002090u, 14u, 4u}, /* TST_REF_TRIM */
    {0x00002090u, 10u, 4u}, /* TST_REF_TEMPCO_TRIM */
    {0x0000300Cu, 11u, 4u}, /* PLL_LDOA_TST_VREF_TRIM */
    {0x0000394Cu, 23u, 2u}, /* BST_ATEST_CM_VOFF */
    {0x00003950u, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET */
    {0x00003950u, 8u, 7u}, /* BST_ATRIM_IADC_GAIN1 */
    {0x00003950u, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET1 */
    {0x00003950u, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN1 */
    {0x00003954u, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET2 */
    {0x00003954u, 8u, 7u}, /* BST_ATRIM_IADC_GAIN2 */
    {0x00003954u, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET2 */
    {0x00003954u, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN2 */
    {0x00003958u, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET3 */
    {0x00003958u, 8u, 7u}, /* BST_ATRIM_IADC_GAIN3 */
    {0x00003958u, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET3 */
    {0x00003958u, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN3 */
    {0x0000395Cu, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET4 */
    {0x0000395Cu, 8u, 7u}, /* BST_ATRIM_IADC_GAIN4 */
    {0x0000395Cu, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET4 */
    {0x0000395Cu, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN4 */
    {0x0000416Cu, 0u, 8u}, /* VMON_GAIN_OTP_VAL */
    {0x00004160u, 0u, 7u}, /* VMON_OFFSET_OTP_VAL */
    {0x0000416Cu, 8u, 8u}, /* IMON_GAIN_OTP_VAL */
    {0x00004160u, 16u, 10u}, /* IMON_OFFSET_OTP_VAL */
    {0x0000416Cu, 16u, 12u}, /* VMON_CM_GAIN_OTP_VAL */
    {0x0000416Cu, 28u, 1u}, /* VMON_CM_GAIN_SIGN_OTP_VAL */
    {0x00004170u, 0u, 6u}, /* IMON_CAL_TEMPCO_OTP_VAL */
    {0x00004170u, 6u, 1u}, /* IMON_CAL_TEMPCO_SIGN_OTP */
    {0x00004170u, 8u, 6u}, /* IMON_CAL_TEMPCO2_OTP_VAL */
    {0x00004170u, 14u, 1u}, /* IMON_CAL_TEMPCO2_DN_UPB_OTP_VAL */
    {0x00004170u, 16u, 9u}, /* IMON_CAL_TEMPCO_TBASE_OTP_VAL */
    {0x00004360u, 0u, 5u}, /* TEMP_GAIN_OTP_VAL */
    {0x00004360u, 6u, 9u}, /* TEMP_OFFSET_OTP_VAL */
    {0x00004448u, 0u, 8u}, /* VP_SARADC_OFFSET */
    {0x00004448u, 8u, 8u}, /* VP_GAIN_INDEX */
    {0x00004448u, 16u, 8u}, /* VBST_SARADC_OFFSET */
    {0x00004448u, 24u, 8u}, /* VBST_GAIN_INDEX */
    {0x0000444Cu, 0u, 3u}, /* ANA_SELINVREF */
    {0x00006E30u, 0u, 5u}, /* GAIN_ERR_COEFF_0 */
    {0x00006E30u, 8u, 5u}, /* GAIN_ERR_COEFF_1 */
    {0x00006E30u, 16u, 5u}, /* GAIN_ERR_COEFF_2 */
    {0x00006E30u, 24u, 5u}, /* GAIN_ERR_COEFF_3 */
    {0x00006E34u, 0u, 5u}, /* GAIN_ERR_COEFF_4 */
    {0x00006E34u, 8u, 5u}, /* GAIN_ERR_COEFF_5 */
    {0x00006E34u, 16u, 5u}, /* GAIN_ERR_COEFF_6 */
    {0x00006E34u, 24u, 5u}, /* GAIN_ERR_COEFF_7 */
    {0x00006E38u, 0u, 5u}, /* GAIN_ERR_COEFF_8 */
    {0x00006E38u, 8u, 5u}, /* GAIN_ERR_COEFF_9 */
    {0x00006E38u, 16u, 5u}, /* GAIN_ERR_COEFF_10 */
    {0x00006E38u, 24u, 5u}, /* GAIN_ERR_COEFF_11 */
    {0x00006E3Cu, 0u, 5u}, /* GAIN_ERR_COEFF_12 */
    {0x00006E3Cu, 8u, 5u}, /* GAIN_ERR_COEFF_13 */
    {0x00006E3Cu, 16u, 5u}, /* GAIN_ERR_COEFF_14 */
    {0x00006E3Cu, 24u, 5u}, /* GAIN_ERR_COEFF_15 */
    {0x00006E40u, 0u, 5u}, /* GAIN_ERR_COEFF_16 */
    {0x00006E40u, 8u, 5u}, /* GAIN_ERR_COEFF_17 */
    {0x00006E40u, 16u, 5u}, /* GAIN_ERR_COEFF_18 */
    {0x00006E40u, 24u, 5u}, /* GAIN_ERR_COEFF_19 */
    {0x00006E44u, 0u, 5u}, /* GAIN_ERR_COEFF_20 */
    {0x00006E48u, 0u, 10u}, /* VOFF_GAIN_0 */
    {0x00006E48u, 10u, 10u}, /* VOFF_GAIN_1 */
    {0x00006E48u, 20u, 10u}, /* VOFF_GAIN_2 */
    {0x00006E4Cu, 0u, 10u}, /* VOFF_GAIN_3 */
    {0x00006E4Cu, 10u, 10u}, /* VOFF_GAIN_4 */
    {0x00006E4Cu, 20u, 10u}, /* VOFF_GAIN_5 */
    {0x00006E50u, 0u, 10u}, /* VOFF_GAIN_6 */
    {0x00006E50u, 10u, 10u}, /* VOFF_GAIN_7 */
    {0x00006E50u, 20u, 10u}, /* VOFF_GAIN_8 */
    {0x00006E54u, 0u, 10u}, /* VOFF_GAIN_9 */
    {0x00006E54u, 10u, 10u}, /* VOFF_GAIN_10 */
    {0x00006E54u, 20u, 10u}, /* VOFF_GAIN_11 */
    {0x00006E58u, 0u, 10u}, /* VOFF_GAIN_12 */
    {0x00006E58u, 10u, 10u}, /* VOFF_GAIN_13 */
    {0x00006E58u, 20u, 10u}, /* VOFF_GAIN_14 */
    {0x00006E5Cu, 0u, 10u}, /* VOFF_GAIN_15 */
    {0x00006E5Cu, 10u, 10u}, /* VOFF_GAIN_16 */
    {0x00006E5Cu, 20u, 10u}, /* VOFF_GAIN_17 */
    {0x00006E60u, 0u, 10u}, /* VOFF_GAIN_18 */
    {0x00006E60u, 10u, 10u}, /* VOFF_GAIN_19 */
    {0x00006E60u, 20u, 10u}, /* VOFF_GAIN_20 */
    {0x00006E64u, 0u, 10u}, /* VOFF_INT1 */
    {0x00007418u, 7u, 5u}, /* DS_SPK_INT1_CAP_TRIM */
    {0x0000741Cu, 0u, 5u}, /* DS_SPK_INT2_CAP_TRIM */
    {0x0000741Cu, 11u, 4u}, /* DS_SPK_LPF_CAP_TRIM */
    {0x0000741Cu, 19u, 4u}, /* DS_SPK_QUAN_CAP_TRIM */
    {0x00007434u, 17u, 1u}, /* FORCE_CAL */
    {0x00007434u, 18u, 7u}, /* CAL_OVERRIDE */
    {0x00007068u, 0u, 9u}, /* MODIX */
    {0x0000410Cu, 7u, 1u}, /* VIMON_DLY_NOT_COMB */
    {0x0000400Cu, 0u, 7u}, /* VIMON_DLY */
    {0x00000000u, 0u, 1u}, /* extra bit */
    {0x00017040u, 0u, 8u}, /* X_COORDINATE */
    {0x00017040u, 8u, 8u}, /* Y_COORDINATE */
    {0x00017040u, 16u, 8u}, /* WAFER_ID */
    {0x00017040u, 24u, 8u}, /* DVS */
    {0x00017044u, 0u, 24u}, /* LOT_NUMBER */
};

static const OtpPackedElement otp_map_2[] = {
    {0x00002030u, 0u, 4u}, /* TRIM_OSC_FREQ_TRIM */
    {0x00002030u, 7u, 1u}, /* TRIM_OSC_TRIM_DONE */
    {0x0000208Cu, 24u, 6u}, /* TST_DIGREG_VREF_TRIM */
    {0x00002090u, 14u, 4u}, /* TST_REF_TRIM */
    {0x00002090u, 10u, 4u}, /* TST_REF_TEMPCO_TRIM */
    {0x0000300Cu, 11u, 4u}, /* PLL_LDOA_TST_VREF_TRIM */
    {0x0000394Cu, 23u, 2u}, /* BST_ATEST_CM_VOFF */
    {0x00003950u, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET */
    {0x00003950u, 8u, 7u}, /* BST_ATRIM_IADC_GAIN1 */
    {0x00003950u, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET1 */
    {0x00003950u, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN1 */
    {0x00003954u, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET2 */
    {0x00003954u, 8u, 7u}, /* BST_ATRIM_IADC_GAIN2 */
    {0x00003954u, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET2 */
    {0x00003954u, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN2 */
    {0x00003958u, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET3 */
    {0x00003958u, 8u, 7u}, /* BST_ATRIM_IADC_GAIN3 */
    {0x00003958u, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET3 */
    {0x00003958u, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN3 */
    {0x0000395Cu, 0u, 7u}, /* BST_ATRIM_IADC_OFFSET4 */
    {0x0000395Cu, 8u, 7u}, /* BST_ATRIM_IADC_GAIN4 */
    {0x0000395Cu, 16u, 8u}, /* BST_ATRIM_IPKCOMP_OFFSET4 */
    {0x0000395Cu, 24u, 8u}, /* BST_ATRIM_IPKCOMP_GAIN4 */
    {0x0000416Cu, 0u, 8u}, /* VMON_GAIN_OTP_VAL */
    {0x00004160u, 0u, 7u}, /* VMON_OFFSET_OTP_VAL */
    {0x0000416Cu, 8u, 8u}, /* IMON_GAIN_OTP_VAL */
    {0x00004160u, 16u, 10u}, /* IMON_OFFSET_OTP_VAL */
    {0x0000416Cu, 16u, 12u}, /* VMON_CM_GAIN_OTP_VAL */
    {0x0000416Cu, 28u, 1u}, /* VMON_CM_GAIN_SIGN_OTP_VAL */
    {0x00004170u, 0u, 6u}, /* IMON_CAL_TEMPCO_OTP_VAL */
    {0x00004170u, 6u, 1u}, /* IMON_CAL_TEMPCO_SIGN_OTP */
    {0x00004170u, 8u, 6u}, /* IMON_CAL_TEMPCO2_OTP_VAL */
    {0x00004170u, 14u, 1u}, /* IMON_CAL_TEMPCO2_DN_UPB_OTP_VAL */
    {0x00004170u, 16u, 9u}, /* IMON_CAL_TEMPCO_TBASE_OTP_VAL */
    {0x00004360u, 0u, 5u}, /* TEMP_GAIN_OTP_VAL */
    {0x00004360u, 6u, 9u}, /* TEMP_OFFSET_OTP_VAL */
    {0x00004448u, 0u, 8u}, /* VP_SARADC_OFFSET */
    {0x00004448u, 8u, 8u}, /* VP_GAIN_INDEX */
    {0x00004448u, 16u, 8u}, /* VBST_SARADC_OFFSET */
    {0x00004448u, 24u, 8u}, /* VBST_GAIN_INDEX */
    {0x0000444Cu, 0u, 3u}, /* ANA_SELINVREF */
    {0x00006E30u, 0u, 5u}, /* GAIN_ERR_COEFF_0 */
    {0x00006E30u, 8u, 5u}, /* GAIN_ERR_COEFF_1 */
    {0x00006E30u, 16u, 5u}, /* GAIN_ERR_COEFF_2 */
    {0x00006E30u, 24u, 5u}, /* GAIN_ERR_COEFF_3 */
    {0x00006E34u, 0u, 5u}, /* GAIN_ERR_COEFF_4 */
    {0x00006E34u, 8u, 5u}, /* GAIN_ERR_COEFF_5 */
    {0x00006E34u, 16u, 5u}, /* GAIN_ERR_COEFF_6 */
    {0x00006E34u, 24u, 5u}, /* GAIN_ERR_COEFF_7 */
    {0x00006E38u, 0u, 5u}, /* GAIN_ERR_COEFF_8 */
    {0x00006E38u, 8u, 5u}, /* GAIN_ERR_COEFF_9 */
    {0x00006E38u, 16u, 5u}, /* GAIN_ERR_COEFF_10 */
    {0x00006E38u, 24u, 5u}, /* GAIN_ERR_COEFF_11 */
    {0x00006E3Cu, 0u, 5u}, /* GAIN_ERR_COEFF_12 */
    {0x00006E3Cu, 8u, 5u}, /* GAIN_ERR_COEFF_13 */
    {0x00006E3Cu, 16u, 5u}, /* GAIN_ERR_COEFF_14 */
    {0x00006E3Cu, 24u, 5u}, /* GAIN_ERR_COEFF_15 */
    {0x00006E40u, 0u, 5u}, /* GAIN_ERR_COEFF_16 */
    {0x00006E40u, 8u, 5u}, /* GAIN_ERR_COEFF_17 */
    {0x00006E40u, 16u, 5u}, /* GAIN_ERR_COEFF_18 */
    {0x00006E40u, 24u, 5u}, /* GAIN_ERR_COEFF_19 */
    {0x00006E44u, 0u, 5u}, /* GAIN_ERR_COEFF_20 */
    {0x00006E48u, 0u, 10u}, /* VOFF_GAIN_0 */
    {0x00006E48u, 10u, 10u}, /* VOFF_GAIN_1 */
    {0x00006E48u, 20u, 10u}, /* VOFF_GAIN_2 */
    {0x00006E4Cu, 0u, 10u}, /* VOFF_GAIN_3 */
    {0x00006E4Cu, 10u, 10u}, /* VOFF_GAIN_4 */
    {0x00006E4Cu, 20u, 10u}, /* VOFF_GAIN_5 */
    {0x00006E50u, 0u, 10u}, /* VOFF_GAIN_6 */
    {0x00006E50u, 10u, 10u}, /* VOFF_GAIN_7 */
    {0x00006E50u, 20u, 10u}, /* VOFF_GAIN_8 */
    {0x00006E54u, 0u, 10u}, /* VOFF_GAIN_9 */
    {0x00006E54u, 10u, 10u}, /* VOFF_GAIN_10 */
    {0x00006E54u, 20u, 10u}, /* VOFF_GAIN_11 */
    {0x00006E58u, 0u, 10u}, /* VOFF_GAIN_12 */
    {0x00006E58u, 10u, 10u}, /* VOFF_GAIN_13 */
    {0x00006E58u, 20u, 10u}, /* VOFF_GAIN_14 */
    {0x00006E5Cu, 0u, 10u}, /* VOFF_GAIN_15 */
    {0x00006E5Cu, 10u, 10u}, /* VOFF_GAIN_16 */
    {0x00006E5Cu, 20u, 10u}, /* VOFF_GAIN_17 */
    {0x00006E60u, 0u, 10u}, /* VOFF_GAIN_18 */
    {0x00006E60u, 10u, 10u}, /* VOFF_GAIN_19 */
    {0x00006E60u, 20u, 10u}, /* VOFF_GAIN_20 */
    {0x00006E64u, 0u, 10u}, /* VOFF_INT1 */
    {0x00007418u, 7u, 5u}, /* DS_SPK_INT1_CAP_TRIM */
    {0x0000741Cu, 0u, 5u}, /* DS_SPK_INT2_CAP_TRIM */
    {0x0000741Cu, 11u, 4u}, /* DS_SPK_LPF_CAP_TRIM */
    {0x0000741Cu, 19u, 4u}, /* DS_SPK_QUAN_CAP_TRIM */
    {0x00007434u, 17u, 1u}, /* FORCE_CAL */
    {0x00007434u, 18u, 7u}, /* CAL_OVERRIDE */
    {0x00007068u, 0u, 9u}, /* MODIX */
    {0x0000410Cu, 7u, 1u}, /* VIMON_DLY_NOT_COMB */
    {0x0000400Cu, 0u, 7u}, /* VIMON_DLY */
    {0x00004000u, 11u, 1u}, /* VMON_POL */
    {0x00017040u, 0u, 8u}, /* X_COORDINATE */
    {0x00017040u, 8u, 8u}, /* Y_COORDINATE */
    {0x00017040u, 16u, 8u}, /* WAFER_ID */
    {0x00017040u, 24u, 8u}, /* DVS */
    {0x00017044u, 0u, 24u}, /* LOT_NUMBER */
};

static const OtpMapElement otp_map_map[] = {
    /* devid_otp       id  map          num_elements                 bit_offset word_offset */
    {0x00035A40u, 0x01u, otp_map_1, ARRAY_SIZE(otp_map_1), 16u, 2u},
    {0x00035A40u, 0x02u, otp_map_2, ARRAY_SIZE(otp_map_2), 16u, 2u},
    {0x00000000u, 0x03u, otp_map_2, ARRAY_SIZE(otp_map_2), 16u, 2u},
    {0x00035A40u, 0x06u, otp_map_2, ARRAY_SIZE(otp_map_2), 16u, 2u},
    {0x00035A40u, 0x08u, otp_map_1, ARRAY_SIZE(otp_map_1), 16u, 2u},
    {0x00035A41u, 0x01u, otp_map_1, ARRAY_SIZE(otp_map_1), 16u, 4u},
};

static const OtpMapElement *otp_find_map(UINT32 otp_id, UINT32 devid_otp)
{
    UINT32 i;
    for (i = 0u; i < ARRAY_SIZE(otp_map_map); i++) {
        if (otp_map_map[i].id == otp_id && otp_map_map[i].devid_otp == devid_otp) {
            return &otp_map_map[i];
        }
    }
    return NULL;
}

/* Reads `size` bits (1..32) from the packed OTP stream, LSB first, and advances the
 * cursor past them. Bits past the end of otp_mem read as zero; shifts never exceed 31. */
static UINT32 otp_extract_bits(const UINT32 mem[DAGU_CS35L41_OTP_SIZE_WORDS],
                               UINT32 *word_offset, UINT32 *bit_offset, UINT32 size)
{
    UINT32 value = 0u;
    UINT32 got = 0u;
    if (size > 32u) size = 32u;
    while (got < size) {
        UINT32 avail;
        UINT32 take;
        UINT32 chunk_mask;
        if (*word_offset >= DAGU_CS35L41_OTP_SIZE_WORDS) break;
        avail = 32u - *bit_offset;
        take = size - got;
        if (take > avail) take = avail;
        chunk_mask = (take >= 32u) ? 0xFFFFFFFFu : (((UINT32)1u << take) - 1u);
        value |= ((mem[*word_offset] >> *bit_offset) & chunk_mask) << got;
        got += take;
        *bit_offset += take;
        if (*bit_offset == 32u) {
            *bit_offset = 0u;
            (*word_offset)++;
        }
    }
    return value;
}

/* GENMASK(shift + size - 1, shift), without a 32-bit shift UB. */
static UINT32 otp_field_mask(UINT32 shift, UINT32 size)
{
    UINT32 mask;
    if (shift >= 32u || size == 0u) return 0u;
    if (size > 32u - shift) size = 32u - shift;
    mask = (size >= 32u) ? 0xFFFFFFFFu : (((UINT32)1u << size) - 1u);
    return mask << shift;
}

UINT32 dagu_cs35l41_dsp_unpack_otp(UINT32 otp_id, UINT32 devid_otp,
                                   const UINT32 otp_mem[DAGU_CS35L41_OTP_SIZE_WORDS],
                                   DaguCsDspRegUpdate *out, UINT32 cap, BOOL *matched)
{
    const OtpMapElement *entry;
    UINT32 bit_offset;
    UINT32 word_offset;
    UINT32 count = 0u;
    UINT32 i;

    if (matched) *matched = 0;
    if (!otp_mem) return 0u;
    entry = otp_find_map(otp_id, devid_otp);
    if (!entry) return 0u;
    if (matched) *matched = 1;
    if (!out || cap == 0u) return 0u;

    bit_offset = entry->bit_offset;
    word_offset = entry->word_offset;
    for (i = 0u; i < entry->num_elements; i++) {
        const OtpPackedElement *e = &entry->map[i];
        const UINT32 otp_val = otp_extract_bits(otp_mem, &word_offset, &bit_offset, e->size);
        if (e->reg != 0u) {
            const UINT32 mask = otp_field_mask(e->shift, e->size);
            if (count < cap) {
                out[count].reg = e->reg;
                out[count].mask = mask;
                out[count].value = (e->shift < 32u) ? ((otp_val << e->shift) & mask) : 0u;
                count++;
            }
            if (count >= cap) break;
        }
    }
    return count;
}
