// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Pas.h - Qualcomm SCM "PAS" (Peripheral Authentication Service) boot for the SM8250-AC
 * video core: PAS id 9 ("venus"), 5 MiB pil_video_region at 0x86e00000.
 *
 * The boot itself now lives in package/_Qcom/scm (QcomScm + QcomMdt + QcomPas); this class is the
 * video consumer: it owns the firmware table, the injected SCM/memory hooks and the IRIS2 policy
 * (kQcomPasVenusPolicy - 64 KiB metadata reserve at the carveout tail, the pre-linked-or-
 * relocatable placement rule, PAS_MEM_SETUP only for a relative image, write-combined flush).
 *
 * The call contract is the one package/Adreno650/kernel/zap/A650Zap.cpp already proved on this
 * SoC family (GPU = PAS 13), parameterised to PAS 9:
 *
 *   SMC function   ARM_SMCCC_CALL_VAL(STD, SMC_64, OWNER_SIP, svc << 8 | cmd)
 *                  = 0x42000000 | (2 << 8) | cmd          (qcom_scm-smc.c, SCM SIP service 2)
 *   PAS_INIT_IMAGE    cmd 0x01, arginfo 0x82 (qcom_scm_pas_init_image: pas_id, metadata PA)
 *   PAS_MEM_SETUP     cmd 0x02, arginfo 0x03 (qcom_scm_pas_mem_setup: pas_id, PA, len)
 *   PAS_AUTH_AND_RESET cmd 0x05, arginfo 0x01
 *   PAS_SHUTDOWN      cmd 0x06, arginfo 0x01
 *
 * DT facts (dagu fdt / kona-vidc.dtsi, ARCHITECTURE.md section 2.5):
 *   qcom,pas-id = <0x09>; firmware-name = "venus"; memory-region = <&pil_video_region>;
 *   pil_video_region@86e00000 + 0x500000, no-map.
 *
 * The metadata buffer PAS_INIT_IMAGE takes (ELF header + hash segment) is *not* part of the
 * artifact here: by default 64 KiB are carved out of the *tail* of the carveout and the image
 * is required to end below them (see SetMetadataBuffer to hand in a separate buffer instead).
 * Reason: Iris2Pas only knows physical addresses; the caller owns DRAM allocation, and
 * silently allocating inside TZ-protected memory is not an option.
 *
 * Encodings: freestanding C++17, <stdint.h> only, no STL, no static constructors.
 */
#ifndef UNIXNU_VIDEO_IRIS2PAS_H
#define UNIXNU_VIDEO_IRIS2PAS_H

#include "types.h"

/* ---------------------------------------------------------------------------------------------
 * Firmware segment table. The build generates Iris2FirmwareBlob.h (segment blobs embedded from
 * the venus firmware: either the split pair venus.mdt + venus.bXX or the single venus.mbn).
 * When that header is on the include path it is used as-is; when it is not (host unit tests,
 * or a tree that has not generated it yet) the identical structure is declared here so this
 * header is self-contained. Host builds must inject a table through SetFirmwareTable().
 * ------------------------------------------------------------------------------------------- */
#if defined(__has_include)
#  if __has_include("Iris2FirmwareBlob.h")
#    include "Iris2FirmwareBlob.h"
#    define DAGU_VIDEO_FW_BLOB_HEADER_PRESENT 1
#  endif
#endif

#ifndef DAGU_VIDEO_FW_BLOB_HEADER_PRESENT
#define DAGU_VIDEO_FW_BLOB_HEADER_PRESENT 0
struct DaguVideoFwSegment {
    const char *name;
    const UINT8 *data;
    UINT32 size;
    UINT32 reserved;
};
#endif

#ifndef DAGU_VIDEO_HOST_TEST
#  if !DAGU_VIDEO_FW_BLOB_HEADER_PRESENT
/* The build's DaguVideoFirmwareBlob.S provides these; declared here only for the case where the
 * generated header is missing. Host builds never reference them (weak-table tests inject). */
extern "C" {
extern const DaguVideoFwSegment g_dagu_video_fw_segments[];
extern const UINT32 g_dagu_video_fw_segment_count;
}
#  endif
#endif

namespace dagu_video {

class Iris2Pas {
public:
    static constexpr UINT32 kPasIdVenus = 9u;
    static constexpr UINT64 kCarveoutPa = 0x86e00000ULL;
    static constexpr UINT32 kCarveoutSize = 0x00500000u;

    /* SCM hooks. Every physical-memory touch goes through them, so the class stays free of
     * IOKit and stays testable. They are the QcomPas backend for this consumer:
     *   scm_call     - 0 on success, negative on transport failure; *ret0 receives SMC x1.
     *   copy_to_phys - write len bytes from src into [pa, pa+len)      (QcomPas writeRange)
     *   zero_phys    - zero [pa, pa+len)                               (QcomPas zeroRange)
     *   cache_clean  - clean [pa, pa+len) to the point of coherency    (QcomPas cleanDcache) */
    struct ScmOps {
        int (*scm_call)(void *ctx, UINT32 svc, UINT32 cmd, UINT32 arginfo,
                        const UINT64 *args, UINT32 nargs, UINT64 *ret0);
        void (*copy_to_phys)(void *ctx, UINT64 pa, const UINT8 *src, UINT32 len);
        void (*zero_phys)(void *ctx, UINT64 pa, UINT32 len);
        void (*cache_clean)(void *ctx, UINT64 pa, UINT32 len);
        void *ctx;
    };

    /* Status values. These are the QcomPas codes of the same number, so a QcomPas failure
     * passes straight through; the names stay because they are this class's published contract. */
    enum Status : INT32 {
        kOk                  = 0,
        kErrArgument         = -1,
        kErrNotInitialised   = -2,
        kErrNoFirmware       = -3,
        kErrBadElf           = -4,  /* magic, class, phdr table or e_phnum */
        kErrNoHashSegment    = -5,
        kErrSegmentMissing   = -6,  /* <.bNN> file absent from the table */
        kErrOutOfRange       = -7,  /* PT_LOAD does not fit the carveout */
        kErrMetaTooLarge     = -8,  /* metadata does not fit its buffer */
        kErrScmInitImage     = -9,
        kErrScmMemSetup      = -10,
        kErrScmAuthAndReset  = -11,
        kErrScmShutdown      = -12,
        kErrNotBooted        = -13
    };

    /* SMC command ids (qcom_scm.h) and the arginfo the verified GPU path uses. */
    static constexpr UINT32 kScmServiceSip = 0x02u;
    static constexpr UINT32 kPasCmdInitImage = 0x01u;
    static constexpr UINT32 kPasCmdMemSetup = 0x02u;
    static constexpr UINT32 kPasCmdAuthAndReset = 0x05u;
    static constexpr UINT32 kPasCmdShutdown = 0x06u;
    static constexpr UINT32 kArgInfoInitImage = 0x82u;
    static constexpr UINT32 kArgInfoMemSetup = 0x03u;
    static constexpr UINT32 kArgInfoOneArg = 0x01u;

    /* Default metadata carve-out at the tail of pil_video_region (see the header comment). */
    static constexpr UINT32 kMetaReserve = 0x00010000u; /* 64 KiB */
    static constexpr UINT32 kMaxPhdrs = 32u;            /* was this class's own parser limit */
    static constexpr UINT32 kQcomMdtTypeHash = 2u;      /* QCOM_MDT_TYPE_MASK >> 24 == 2 */
    static constexpr UINT32 kQcomMdtRelocatable = 27u;  /* p_flags bit 27 */

    bool Init(const ScmOps *ops = nullptr);
    void SetFirmwareTable(const DaguVideoFwSegment *segs, UINT32 count);
    /* Optional: a physically contiguous metadata buffer owned by the caller. When unset the
     * tail of the carveout is used (see kMetaReserve). */
    void SetMetadataBuffer(UINT64 pa, UINT32 size);
    bool HasFirmware() const;
    int LoadAndBoot(UINT64 carveout_pa, UINT32 carveout_size,
                    UINT32 *out_loaded_bytes = nullptr);
    int Shutdown();

    /* Diagnostics. */
    bool IsInitialised() const { return initialised_; }
    bool IsBooted() const { return booted_; }
    UINT32 LoadedBytes() const { return loaded_bytes_; }
    UINT32 SegmentCount() const { return table_count_; }
    UINT32 ScmCalls() const { return scm_calls_; }
    UINT64 LastImagePa() const { return image_pa_; }
    UINT32 LastImageSpan() const { return image_span_; }
    UINT32 LastMetaBytes() const { return meta_bytes_; }
    bool UsedSplitMdt() const { return split_mdt_; }
    static const char *StatusName(int st);

    /* The firmware table in one value, and the "<base>.bNN" lookup QcomPas's piece callback uses
     * (qcom_mdt_load names a split image's piece after its program-header index). */
    struct TableView {
        const DaguVideoFwSegment *segs;
        UINT32 count;
    };
    static const DaguVideoFwSegment *FindSegmentFile(const TableView &table, const char *mdt_name,
                                                     UINT32 index);

private:
    /* QcomPasScmFn context: the caller's hooks plus the object whose ScmCalls() counter the
     * thunk owns (a static member function may touch the private counter). */
    struct Thunk {
        Iris2Pas *self;
        const ScmOps *ops;
    };

    bool Valid() const;
    TableView CurrentTable() const;
    static int ScmThunk(void *context, UINT32 cmd, UINT32 arginfo, const UINT64 *args,
                        UINT32 nargs, UINT64 *ret0);

    const ScmOps *ops_ = nullptr;
    const DaguVideoFwSegment *table_ = nullptr;
    UINT32 table_count_ = 0;
    UINT64 meta_pa_override_ = 0;
    UINT32 meta_size_override_ = 0;
    bool initialised_ = false;
    bool booted_ = false;
    bool split_mdt_ = false;
    UINT32 loaded_bytes_ = 0;
    UINT32 scm_calls_ = 0;
    UINT64 image_pa_ = 0;
    UINT32 image_span_ = 0;
    UINT32 meta_bytes_ = 0;
};

}  // namespace dagu_video

#endif  // UNIXNU_VIDEO_IRIS2PAS_H
