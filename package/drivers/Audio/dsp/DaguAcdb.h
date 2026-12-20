/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Dagu ACDB kernel calibration manager for the dagu audio COPPs.
 *
 * The ACFP pack at /private/var/ngpu/audio-fw/acdb-fw.bin carries four
 * QCMSNDDB containers (speaker, handset, global, amdb).  Only the small
 * derived pieces are kept resident:
 *
 *   - gCustomTopos  (global 0x12e47, ~16.9 KiB, cap 24 KiB)
 *   - gSpkCal       (speaker 15 / 48 kHz / 0x11131, 1,012 B, cap 4 KiB)
 *   - gMicCal       (handset 15002 / 48 kHz / 0x11132, 3,416 B, cap 8 KiB)
 *
 * The raw speaker/handset/global containers (~2 MiB) are read into a
 * transient IOMalloc buffer, parsed once, and IOFree'd immediately.  The
 * pack is loaded lazily on the first stream open (never during early boot)
 * and guarded by one IOLock.
 *
 * `dagu-audio-acdb` is parsed lazily:
 *   bit0 (1) = speaker calibration, bit1 (2) = mic calibration,
 *   omitted = 3 (both enabled), 0 = disabled (NULL COPP 0x10312 for both).
 *
 * Every path is optional: when the pack is absent, an empty placeholder,
 * corrupt, or the ADSP rejects the ACDB topology/params, the caller falls
 * back to the standard NULL COPP topology 0x10312.
 *
 * No static C++ constructors: every object in DaguAcdb.cpp is a
 * zero-initialised POD.
 */
#ifndef DAGU_ACDB_H
#define DAGU_ACDB_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-arg / runtime policy bits. */
#define DAGU_ACDB_POLICY_SPEAKER 0x1u
#define DAGU_ACDB_POLICY_MIC     0x2u
#define DAGU_ACDB_POLICY_DEFAULT (DAGU_ACDB_POLICY_SPEAKER | DAGU_ACDB_POLICY_MIC)

/* The two COPP calibration rows this board uses. */
#define DAGU_ACDB_SPEAKER_DEVICE_ID 15u
#define DAGU_ACDB_MIC_DEVICE_ID     15002u
#define DAGU_ACDB_SPEAKER_APP_TYPE  0x11131u
#define DAGU_ACDB_MIC_APP_TYPE      0x11132u
#define DAGU_ACDB_SAMPLE_RATE       48000u
#define DAGU_ACDB_SPEAKER_TOPOLOGY_ID 0x10010314u
#define DAGU_ACDB_MIC_TOPOLOGY_ID     0x10010316u

/* The pack file read through the read-only in-kernel dagu_cat() helper. */
#define DAGU_ACDB_PACK_PATH "/private/var/ngpu/audio-fw/acdb-fw.bin"

typedef struct {
    UINT32 topology_id;
    const UINT8 *cal_buf;
    UINT32 cal_bytes;
    UINT32 param_count;
    UINT32 device_id;
    UINT32 app_type;
} DaguAcdbProfileView;

typedef struct {
    BOOL valid;
    UINT32 topology_id;
    UINT32 param_count;
    UINT32 packed_bytes;
    UINT32 applied;
    UINT32 fallbacks;
    INT32 last_rc;
    UINT32 active_topology_id;
} DaguAcdbDirectionStatus;

typedef struct {
    BOOL loaded;
    UINT32 pack_flags;
    INT32 pack_errno;
    UINT32 policy_mask;
    UINT32 custom_topos_bytes;
    BOOL custom_topos_registered;
    INT32 custom_topos_rc;
    DaguAcdbDirectionStatus speaker;
    DaguAcdbDirectionStatus mic;
} DaguAcdbStatusInfo;

/* Effective policy mask (boot arg parsed once on first call). */
UINT32 dagu_acdb_get_policy_mask(VOID);

/* Runtime override (also marks the boot arg as consumed). */
VOID dagu_acdb_set_policy_mask(UINT32 mask);

/* Lazy one-time pack load, serialised by an IOLock.  Never called during early
 * boot; a missing/empty/invalid pack leaves every profile invalid and returns
 * without an error. */
VOID dagu_acdb_ensure_loaded(VOID);

/* Returns TRUE when the requested direction is enabled by policy, the pack was
 * loaded, and the compact profile is valid.  The returned cal_buf points into
 * the resident compact buffer and stays valid for the life of the kernel. */
BOOL dagu_acdb_get_profile(BOOL is_capture, DaguAcdbProfileView *out);

/* Returns the compact ADM custom-topology blob (global 0x12e47) when present. */
BOOL dagu_acdb_get_custom_topologies(const UINT8 **out_ptr, UINT32 *out_bytes);

/* Record the outcome of one COPP open + SET_PP_PARAMS attempt. */
VOID dagu_acdb_note_apply_result(BOOL is_capture, BOOL ok, INT32 rc, BOOL used_v5);

/* Record the outcome of the once-per-ADSP-boot ADM_CMD_ADD_TOPOLOGIES send. */
VOID dagu_acdb_note_custom_topos_result(BOOL ok, INT32 rc);

/* Snapshot of the resident state for the USB diagnostics command. */
VOID dagu_acdb_get_status(DaguAcdbStatusInfo *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_ACDB_H */
