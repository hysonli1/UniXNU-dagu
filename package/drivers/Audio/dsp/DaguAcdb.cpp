/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Dagu ACDB kernel calibration manager.
 *
 * Reads the ACFP pack once, lazily, through the read-only dagu_cat() helper:
 * only the 64-byte pack header is read first, then each container is pulled
 * into one transient IOMalloc buffer (at most 2 MiB), parsed, and IOFree'd.
 * The resident copy is just the compact AVCS/Q6CORE custom-topology table
 * (global property 0x132ac, {Speaker, Mic} entries only) plus the two packed
 * param_hdr_v3 calibration records.
 *
 * All state below is zero-initialised BSS (no static C++ constructors).
 */
#include "types.h"
#include "DaguAcdbParser.h"
#include "DaguAcdb.h"
#include "../ipc/DaguQ6Apr.h"
#include "debug/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>

extern "C" INT32 dagu_cat(const CHAR8 *path, CHAR8 *buf, UINTN buflen, UINTN *outlen,
                          UINT64 *filesize, UINT64 offset);

namespace {

constexpr UINT32 kCatChunkBytes = 8192u;      /* dagu_cat() per-call cap */
constexpr UINT32 kPackHeaderBytes = DAGU_ACDB_PACK_HEADER_BYTES;
constexpr UINT32 kAmdbCapBytes = 16u * 1024u;
constexpr UINT32 kGlobalCapBytes = 256u * 1024u;
constexpr UINT32 kSegmentCapBytes = 2u * 1024u * 1024u;
constexpr UINT32 kCustomToposCapBytes = 4u * 1024u;
constexpr UINT32 kSpkCalCapBytes = 4u * 1024u;
constexpr UINT32 kMicCalCapBytes = 8u * 1024u;
constexpr UINT32 kSpkParamCount = 13u;
constexpr UINT32 kSpkPackedBytes = 1012u;
constexpr UINT32 kMicParamCount = 21u;
constexpr UINT32 kMicPackedBytes = 3416u;

/* ---- resident compact buffers (BSS) --------------------------------------------------------- */
UINT8 gCustomTopos[kCustomToposCapBytes];
UINT32 gCustomToposBytes = 0u;
UINT8 gSpkCal[kSpkCalCapBytes];
UINT8 gMicCal[kMicCalCapBytes];

/* ---- load / policy state -------------------------------------------------------------------- */
volatile UINT32 gPolicyMask = 0xFFFFFFFFu; /* sentinel: boot arg not parsed yet */
volatile UINT32 gLoadDone = 0u;
IOLock *gLoadLock = nullptr;
volatile UINT32 gLoadLockState = 0u; /* 0 = not yet, 1 = allocating, 2 = ready, 3 = failed */

BOOL gPackAvailable = FALSE;
UINT32 gPackFlags = 0u;
INT32 gPackErrno = 0;
DaguAcdbDirectionStatus gSpeaker = {};
DaguAcdbDirectionStatus gMic = {};
BOOL gCustomToposRegistered = FALSE;
INT32 gCustomToposRc = 0;

/* Allocates gLoadLock exactly once (same idiom as DaguAudioLink/DaguAudioMic). */
BOOL ensureLoadLock(VOID)
{
    for (;;) {
        const UINT32 state = __atomic_load_n(&gLoadLockState, __ATOMIC_ACQUIRE);
        if (state == 2u) return TRUE;
        if (state == 3u) return FALSE;
        if (state == 0u) {
            UINT32 expected = 0u;
            if (__atomic_compare_exchange_n(&gLoadLockState, &expected, 1u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                IOLock *fresh = IOLockAlloc();
                gLoadLock = fresh;
                __atomic_store_n(&gLoadLockState, fresh ? 2u : 3u, __ATOMIC_RELEASE);
                return fresh != nullptr;
            }
            continue;
        }
        IOSleep(1u);
    }
}

/* Reads [offset, offset+len) of the pack in dagu_cat()'s 8 KiB slices. */
BOOL readPackRange(UINT64 offset, UINT8 *dst, UINT32 len)
{
    UINT32 done = 0u;
    while (done < len) {
        UINT32 want = len - done;
        if (want > kCatChunkBytes) want = kCatChunkBytes;
        UINTN got = 0u;
        UINT64 filesize = 0u;
        const INT32 rc = dagu_cat(DAGU_ACDB_PACK_PATH,
                                  reinterpret_cast<CHAR8 *>(dst + done), (UINTN)want, &got,
                                  &filesize, offset + (UINT64)done);
        if (rc != 0) {
            if (gPackErrno == 0) gPackErrno = rc;
            return FALSE;
        }
        if (got == 0u) {
            if (gPackErrno == 0) gPackErrno = EIO;
            return FALSE;
        }
        done += (UINT32)got;
    }
    return TRUE;
}

/* One transient segment: IOMalloc + read; the caller owns and IOFree()s it. */
UINT8 *loadSegment(UINT32 offset, UINT32 len, UINT32 cap)
{
    if (len == 0u || len > cap) return nullptr;
    UINT8 *buf = static_cast<UINT8 *>(IOMalloc((UINTN)len));
    if (!buf) {
        if (gPackErrno == 0) gPackErrno = ENOMEM;
        return nullptr;
    }
    if (!readPackRange((UINT64)offset, buf, len)) {
        IOFree(buf, (UINTN)len);
        return nullptr;
    }
    return buf;
}

/* Reads the 64-byte header and validates it against the file's real size.  The parser only
 * dereferences the 64 header bytes; passing the file size as its `len` lets its total_size /
 * segment-range checks work without pulling the whole 2 MiB pack into memory. */
BOOL loadPackHeader(DaguAcdbPackHeader *out)
{
    UINT8 hdrBuf[kPackHeaderBytes];
    UINTN got = 0u;
    UINT64 filesize = 0u;
    const INT32 rc = dagu_cat(DAGU_ACDB_PACK_PATH, reinterpret_cast<CHAR8 *>(hdrBuf),
                              (UINTN)kPackHeaderBytes, &got, &filesize, 0u);
    if (rc != 0) {
        gPackErrno = rc;
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "acdb: pack unavailable errno=%d\n", (int)rc);
        return FALSE;
    }
    if (got < (UINTN)kPackHeaderBytes) {
        gPackErrno = EIO;
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "acdb: short pack header (%u bytes)\n",
                  (unsigned)got);
        return FALSE;
    }

    DaguAcdbPackHeader hdr = {};
    const UINTN parseLen = (filesize > (UINT64)got) ? (UINTN)filesize : (UINTN)got;
    const DaguAcdbStatus st = dagu_acdb_parse_pack_header(hdrBuf, parseLen, &hdr);
    if (st == DaguAcdbEmpty) {
        gPackFlags = 0u;
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "acdb: pack is an empty placeholder\n");
        return FALSE;
    }
    if (st != DaguAcdbOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "acdb: invalid pack header (status=%d)\n", (int)st);
        return FALSE;
    }
    gPackFlags = hdr.flags;
    *out = hdr;
    return TRUE;
}

/* Loads speaker or handset calibration into its compact resident buffer. */
VOID loadCalProfile(const UINT8 *raw, UINT32 rawLen, const UINT8 *amdb, UINT32 amdbLen,
                    UINT32 deviceId, UINT32 appType, UINT32 wantTopology,
                    UINT32 wantParams, UINT32 wantBytes, UINT8 *dst, UINT32 dstCap,
                    DaguAcdbDirectionStatus *status)
{
    DaguAcdbAdmCalInfo info = {};
    const DaguAcdbStatus st = dagu_acdb_pack_adm_cal_v3(
        raw, (UINTN)rawLen, deviceId, DAGU_ACDB_SAMPLE_RATE, appType, amdb, (UINTN)amdbLen,
        dst, (UINTN)dstCap, &info);
    if (st != DaguAcdbOk) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL,
                  "acdb: profile dev=%u app=0x%x pack failed status=%d\n",
                  (unsigned)deviceId, (unsigned)appType, (int)st);
        return;
    }
    if (info.has_dynamic_module) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL,
                  "acdb: profile dev=%u app=0x%x needs dynamic module 0x%x; rejected\n",
                  (unsigned)deviceId, (unsigned)appType,
                  (unsigned)info.first_dynamic_module_id);
        return;
    }
    if (info.topology_id != wantTopology || info.param_count != wantParams ||
        info.packed_bytes != wantBytes) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL,
                  "acdb: profile dev=%u app=0x%x unexpected topo=0x%x params=%u bytes=%u\n",
                  (unsigned)deviceId, (unsigned)appType, (unsigned)info.topology_id,
                  (unsigned)info.param_count, (unsigned)info.packed_bytes);
        return;
    }
    status->valid = TRUE;
    status->topology_id = info.topology_id;
    status->param_count = info.param_count;
    status->packed_bytes = info.packed_bytes;
}

/* Runs under gLoadLock: read, derive, and immediately free every raw container. */
VOID loadPackLocked(VOID)
{
    DaguAcdbPackHeader hdr = {};
    if (!loadPackHeader(&hdr)) return;
    gPackAvailable = TRUE;

    UINT8 *amdb = nullptr;
    UINT32 amdbLen = 0u;
    if ((hdr.flags & DAGU_ACDB_PACK_FLAG_AMDB) != 0u) {
        amdb = loadSegment(hdr.amdb_off, hdr.amdb_len, kAmdbCapBytes);
        if (amdb) amdbLen = hdr.amdb_len;
    }

    if ((hdr.flags & DAGU_ACDB_PACK_FLAG_GLOBAL) != 0u) {
        UINT8 *global = loadSegment(hdr.global_off, hdr.global_len, kGlobalCapBytes);
        if (global) {
            const UINT32 wantIds[2] = { DAGU_ACDB_SPEAKER_TOPOLOGY_ID,
                                        DAGU_ACDB_MIC_TOPOLOGY_ID };
            UINT32 toposBytes = 0u;
            UINT32 toposFound = 0u;
            const DaguAcdbStatus gs = dagu_acdb_extract_avcs_topologies(
                global, (UINTN)hdr.global_len, wantIds, 2u, gCustomTopos,
                (UINTN)sizeof(gCustomTopos), &toposBytes, &toposFound);
            if (gs == DaguAcdbOk && toposBytes > 0u) {
                gCustomToposBytes = toposBytes;
            }
            IOFree(global, (UINTN)hdr.global_len);
        }
    }

    if ((hdr.flags & DAGU_ACDB_PACK_FLAG_SPEAKER) != 0u) {
        UINT8 *raw = loadSegment(hdr.speaker_off, hdr.speaker_len, kSegmentCapBytes);
        if (raw) {
            loadCalProfile(raw, hdr.speaker_len, amdb, amdbLen, DAGU_ACDB_SPEAKER_DEVICE_ID,
                           DAGU_ACDB_SPEAKER_APP_TYPE, DAGU_ACDB_SPEAKER_TOPOLOGY_ID,
                           kSpkParamCount, kSpkPackedBytes, gSpkCal, sizeof(gSpkCal),
                           &gSpeaker);
            IOFree(raw, (UINTN)hdr.speaker_len);
        }
    }

    if ((hdr.flags & DAGU_ACDB_PACK_FLAG_HANDSET) != 0u) {
        UINT8 *raw = loadSegment(hdr.handset_off, hdr.handset_len, kSegmentCapBytes);
        if (raw) {
            loadCalProfile(raw, hdr.handset_len, amdb, amdbLen, DAGU_ACDB_MIC_DEVICE_ID,
                           DAGU_ACDB_MIC_APP_TYPE, DAGU_ACDB_MIC_TOPOLOGY_ID, kMicParamCount,
                           kMicPackedBytes, gMicCal, sizeof(gMicCal), &gMic);
            IOFree(raw, (UINTN)hdr.handset_len);
        }
    }

    if (amdb) IOFree(amdb, (UINTN)amdbLen);

    LOG_INFO(TAG_AUDIO, AUDIO_HAL,
             "acdb: loaded flags=0x%x custom=%u speaker=%u/%u mic=%u/%u\n",
             (unsigned)gPackFlags, (unsigned)gCustomToposBytes,
             (unsigned)gSpeaker.param_count, (unsigned)gSpeaker.packed_bytes,
             (unsigned)gMic.param_count, (unsigned)gMic.packed_bytes);
}

UINT32 parseBootPolicy(VOID)
{
    UINT32 value = 0u;
    if (!PE_parse_boot_argn("dagu-audio-acdb", &value, (int)sizeof(value))) {
        return DAGU_ACDB_POLICY_DEFAULT;
    }
    return value;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public C API
 * ------------------------------------------------------------------------------------------- */
UINT32 dagu_acdb_get_policy_mask(VOID)
{
    const UINT32 mask = __atomic_load_n(&gPolicyMask, __ATOMIC_ACQUIRE);
    if (mask != 0xFFFFFFFFu) return mask;
    const UINT32 parsed = parseBootPolicy();
    UINT32 expected = 0xFFFFFFFFu;
    if (__atomic_compare_exchange_n(&gPolicyMask, &expected, parsed, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        return parsed;
    }
    return expected;
}

VOID dagu_acdb_set_policy_mask(UINT32 mask)
{
    __atomic_store_n(&gPolicyMask, mask, __ATOMIC_RELEASE);
}

VOID dagu_acdb_ensure_loaded(VOID)
{
    if (__atomic_load_n(&gLoadDone, __ATOMIC_ACQUIRE) != 0u) return;
    if (!ensureLoadLock()) {
        if (gPackErrno == 0) gPackErrno = ENOMEM;
        __atomic_store_n(&gLoadDone, 1u, __ATOMIC_RELEASE);
        return;
    }
    IOLockLock(gLoadLock);
    if (__atomic_load_n(&gLoadDone, __ATOMIC_ACQUIRE) == 0u) {
        loadPackLocked();
        __atomic_store_n(&gLoadDone, 1u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gLoadLock);
}

BOOL dagu_acdb_get_profile(BOOL is_capture, DaguAcdbProfileView *out)
{
    if (!out) return FALSE;
    *out = {};
    const UINT32 mask = dagu_acdb_get_policy_mask();
    const UINT32 bit = is_capture ? DAGU_ACDB_POLICY_MIC : DAGU_ACDB_POLICY_SPEAKER;
    if ((mask & bit) == 0u) return FALSE;

    dagu_acdb_ensure_loaded();
    if (!gPackAvailable) return FALSE;

    const DaguAcdbDirectionStatus *status = is_capture ? &gMic : &gSpeaker;
    if (!status->valid) return FALSE;

    out->topology_id = status->topology_id;
    out->cal_buf = is_capture ? gMicCal : gSpkCal;
    out->cal_bytes = status->packed_bytes;
    out->param_count = status->param_count;
    out->device_id = is_capture ? DAGU_ACDB_MIC_DEVICE_ID : DAGU_ACDB_SPEAKER_DEVICE_ID;
    out->app_type = is_capture ? DAGU_ACDB_MIC_APP_TYPE : DAGU_ACDB_SPEAKER_APP_TYPE;
    return TRUE;
}

BOOL dagu_acdb_get_custom_topologies(const UINT8 **out_ptr, UINT32 *out_bytes)
{
    if (out_ptr) *out_ptr = nullptr;
    if (out_bytes) *out_bytes = 0u;
    if (!out_ptr || !out_bytes) return FALSE;
    dagu_acdb_ensure_loaded();
    if (!gPackAvailable || gCustomToposBytes == 0u) return FALSE;
    *out_ptr = gCustomTopos;
    *out_bytes = gCustomToposBytes;
    return TRUE;
}

VOID dagu_acdb_note_apply_result(BOOL is_capture, BOOL ok, INT32 rc, BOOL used_v5)
{
    (VOID)used_v5;
    DaguAcdbDirectionStatus *status = is_capture ? &gMic : &gSpeaker;
    if (ok) {
        status->applied++;
        status->last_rc = rc;
        status->active_topology_id = status->topology_id;
    } else {
        status->fallbacks++;
        status->last_rc = rc;
        status->active_topology_id = DAGU_ADM_NULL_COPP_TOPOLOGY;
    }
}

VOID dagu_acdb_note_custom_topos_result(BOOL ok, INT32 rc)
{
    gCustomToposRegistered = ok;
    gCustomToposRc = rc;
}

VOID dagu_acdb_get_status(DaguAcdbStatusInfo *out)
{
    if (!out) return;
    dagu_acdb_ensure_loaded();
    DaguAcdbStatusInfo status = {};
    status.loaded = gPackAvailable;
    status.pack_flags = gPackFlags;
    status.pack_errno = gPackErrno;
    status.policy_mask = dagu_acdb_get_policy_mask();
    status.custom_topos_bytes = gCustomToposBytes;
    status.custom_topos_registered = gCustomToposRegistered;
    status.custom_topos_rc = gCustomToposRc;
    status.speaker = gSpeaker;
    status.mic = gMic;
    *out = status;
}
