/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * DaguAcdbParser.h -- pure-C Qualcomm QCMSNDDB ACDB parser for dagu audio.
 *
 * Parses the binary contracts used by the dagu audio firmware blobs:
 *
 *   ACFP pack (64-byte LE header):
 *     [0..4]   "ACFP"
 *     [4..8]   version (== 1)
 *     [8..12]  flags (bit0 speaker, bit1 handset, bit2 global, bit3 amdb)
 *     [12..16] total_size
 *     [16..24] {speaker_off, speaker_len}
 *     [24..32] {handset_off, handset_len}
 *     [32..40] {global_off, global_len}
 *     [40..48] {amdb_off, amdb_len}
 *
 *   QCMSNDDB container (32-byte LE header):
 *     [0..8]   "QCMSNDDB"
 *     [8..16]  reserved
 *     [16..20] category: "AVDB", "GCDB" or "AMDB"
 *     [20..24] reserved
 *     [24..28] filesize1 == len - 32
 *     [28..32] filesize2 == len - 32
 *     followed by flat chunks: 8-byte space-padded ASCII name, u32 payload_len,
 *     payload[payload_len].
 *
 *   Device properties:  DPROPLUT  = u32 count + count * {u32 dev, u32 prop, u32 datapool_off}
 *   Global properties:  GPROPLUT  = u32 count + count * {u32 prop, u32 datapool_off}
 *   DATAPOOL TLV:       u32 tlv_len + u8 data[tlv_len]
 *   AGIILUT0:           u32 count + count * 20B {dev, sample_rate, app_type, cdf_off, cdot_off}
 *   AGIICDFT:           u32 count + count * 12B {u32 module_id, u32 instance_id, u32 param_id}
 *   AGIICDOT:           u32 count + count * u32 datapool_off
 *   Property 0x113ad:   raw array of {u32 app_type, u32 topology_id} pairs (no count).
 *   Property 0x113af:   one u32 base topology id.
 *   AMDB MREGINFO:      block list; each block has a 16-byte header
 *                       {u32 count, u32 hdr_size, u32 count, u32 block_size} and
 *                       records {u32 tag, u32 version, u32 record_size, payload}.
 *                       tag 0x131b0 carries the module id at payload+4, tag 0x131b2
 *                       carries the module/file name strings.
 *
 * The parser is freestanding: no IOKit, no heap allocation, no static
 * constructors. It only reads the supplied buffers and writes caller buffers.
 */
#ifndef DAGU_ACDB_PARSER_H
#define DAGU_ACDB_PARSER_H

#include "types.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ACFP pack header ---- */
#define DAGU_ACDB_PACK_HEADER_BYTES   64u
#define DAGU_ACDB_PACK_VERSION        1u
#define DAGU_ACDB_PACK_FLAG_SPEAKER   (1u << 0)
#define DAGU_ACDB_PACK_FLAG_HANDSET   (1u << 1)
#define DAGU_ACDB_PACK_FLAG_GLOBAL    (1u << 2)
#define DAGU_ACDB_PACK_FLAG_AMDB      (1u << 3)

/* ---- QCMSNDDB container ---- */
#define DAGU_ACDB_CONTAINER_HEADER_BYTES 32u
#define DAGU_ACDB_CHUNK_HEADER_BYTES     12u
#define DAGU_ACDB_PARAM_HDR_V3_BYTES     16u

/* ---- well-known property ids ---- */
#define DAGU_ACDB_PROP_APP_TOPOLOGY_MAP       0x113adu
#define DAGU_ACDB_PROP_BASE_TOPOLOGY          0x113afu
#define DAGU_ACDB_PROP_ADM_CUSTOM_TOPOLOGIES  0x12e47u
#define DAGU_ACDB_GPROP_AVCS_TOPOLOGIES       0x000132ACu

typedef enum {
    DaguAcdbOk = 0,
    DaguAcdbEmpty = 1,      /* ACFP flags == 0: no segments present */
    DaguAcdbNotFound = -1,  /* well-formed input, requested item absent */
    DaguAcdbInvalid = -2,   /* NULL argument, short header, bad magic/version */
    DaguAcdbCorrupt = -3,   /* inconsistent sizes / out-of-bounds structure */
    DaguAcdbOverflow = -4   /* caller's output buffer is too small */
} DaguAcdbStatus;

typedef struct {
    UINT32 flags;
    UINT32 total_size;
    UINT32 speaker_off;
    UINT32 speaker_len;
    UINT32 handset_off;
    UINT32 handset_len;
    UINT32 global_off;
    UINT32 global_len;
    UINT32 amdb_off;
    UINT32 amdb_len;
} DaguAcdbPackHeader;

typedef struct {
    UINT32 param_count;             /* number of packed params */
    UINT32 packed_bytes;            /* bytes written to out_buf (headers + padded payloads) */
    UINT32 max_param_bytes;         /* largest raw payload size */
    UINT32 topology_id;             /* COPP topology from 0x113ad (or base 0x113af for app 0) */
    BOOL   has_dynamic_module;      /* any module requires an AMDB dynamic .so */
    UINT32 first_dynamic_module_id; /* first such module id, 0 when none */
} DaguAcdbAdmCalInfo;

/* Parse and validate the 64-byte ACFP pack header. Returns DaguAcdbEmpty when
 * flags == 0. All segment ranges are bounds-checked against total_size. */
DaguAcdbStatus dagu_acdb_parse_pack_header(const UINT8 *buf, UINTN len,
                                           DaguAcdbPackHeader *out_hdr);

/* Resolve device property `prop_id` for `device_id` from DPROPLUT -> DATAPOOL.
 * On success *out_ptr points into the DATAPOOL TLV payload (not NUL-terminated)
 * and *out_len is the TLV payload length. */
DaguAcdbStatus dagu_acdb_find_device_prop(const UINT8 *buf, UINTN len,
                                          UINT32 device_id, UINT32 prop_id,
                                          const UINT8 **out_ptr, UINTN *out_len);

/* Map (device_id, app_type) -> COPP topology id using property 0x113ad.
 * Property 0x113ad is a raw array of {app_type, topology_id} u32 pairs.
 * If no entry matches and app_type == 0, fall back to property 0x113af. */
DaguAcdbStatus dagu_acdb_get_app_topology(const UINT8 *buf, UINTN len,
                                          UINT32 device_id, UINT32 app_type,
                                          UINT32 *out_topology_id);

/* Resolve global property `prop_id` from GPROPLUT -> DATAPOOL. */
DaguAcdbStatus dagu_acdb_find_global_prop(const UINT8 *global_buf, UINTN global_len,
                                          UINT32 prop_id,
                                          const UINT8 **out_ptr, UINTN *out_len);

/* Read the ADM custom topology blob (global property 0x12e47; 16,860 B on dagu). */
DaguAcdbStatus dagu_acdb_get_adm_custom_topologies(const UINT8 *global_buf,
                                                   UINTN global_len,
                                                   const UINT8 **out_ptr, UINTN *out_len);

/* Extract the AVCS/Q6CORE topology table from global property 0x132ac (5,444 B on dagu:
 * u32 total_topos followed by 97 variable-length entries). Each entry is a 16-byte header
 * {u32 version, u32 topology_id, u32 area_bit_mask, u32 num_modules} plus num_modules
 * 8-byte {module_id, cfg} pairs for version 2 (4-byte module ids for version 0).
 * Copies every entry whose topology_id is listed in want_ids[] into out_buf verbatim
 * (deduplicated), preceded by the u32 count of matched entries at out_buf[0..4).
 * On success *out_bytes is the total output size (4 + copied entries) and *out_found the
 * number of entries copied. Returns DaguAcdbNotFound when no id matches, DaguAcdbCorrupt
 * for an unknown version or a truncated/overrunning entry, and DaguAcdbOverflow when
 * out_cap cannot hold the result. */
DaguAcdbStatus dagu_acdb_extract_avcs_topologies(const UINT8 *global_buf, UINTN global_len,
                                                 const UINT32 *want_ids, UINT32 want_count,
                                                 UINT8 *out_buf, UINTN out_cap,
                                                 UINT32 *out_bytes, UINT32 *out_found);

/* TRUE when `module_id` is registered in AMDB MREGINFO with a ".so" name. */
BOOL dagu_acdb_amdb_has_dynamic_module(const UINT8 *amdb_buf, UINTN amdb_len,
                                       UINT32 module_id);

/* Pack the ADM calibration for (device_id, sample_rate, app_type) into
 * Qualcomm param_hdr_v3 records:
 *   u32 module_id, u16 instance_id, u16 reserved(=0), u32 param_id, u32 param_size
 * followed by the payload padded to a 4-byte boundary.
 * `amdb_buf` may be NULL; when supplied, every module_id is checked for a dynamic
 * .so registration and the first hit is reported in out_info.
 * Returns DaguAcdbOverflow if out_cap < required bytes, DaguAcdbNotFound if the
 * (device, sample_rate, app_type) row or topology is missing, and
 * DaguAcdbCorrupt on any out-of-bounds offset or mismatched CDFT/CDOT counts. */
DaguAcdbStatus dagu_acdb_pack_adm_cal_v3(const UINT8 *buf, UINTN len,
                                         UINT32 device_id, UINT32 sample_rate,
                                         UINT32 app_type,
                                         const UINT8 *amdb_buf, UINTN amdb_len,
                                         UINT8 *out_buf, UINTN out_cap,
                                         DaguAcdbAdmCalInfo *out_info);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_ACDB_PARSER_H */
