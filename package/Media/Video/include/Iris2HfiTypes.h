// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2HfiTypes.h - SM8250-AC ("kona") IRIS2 HFI 4xx/OX protocol types.
 *
 * PROTOCOL VERSION CONFIRMED FROM SOURCE, NOT ASSUMED
 * ---------------------------------------------------
 * kona does **not** use the 6xx ("gen2") packet format that SM8550/IRIS3 uses.
 * hfi_common.c:2067 calls the packetizer as
 *
 *     call_hfi_pkt_op(dev, sys_init, &pkt, HFI_VIDEO_ARCH_OX);
 *
 * and hfi_packetization.h:17 lists exactly one enum member,
 * `HFI_PACKETIZATION_4XX`.  HFI_VIDEO_ARCH_OX is 1 (vidc_hfi_helper.h:26) and the OX
 * archive shifts every command/property id by HFI_ARCH_OX_OFFSET = 0x00200000
 * (vidc_hfi_helper.h:29).  So this header encodes the 4xx/OX id space, which is what
 * the kona firmware actually parses.  The SM8550 QcomIris reference in
 * refs/other/SM8550_UniXNU-sheng-UniXNU uses gen2 ids (uint32 size/session/header_id
 * packing, HFI_PAYLOAD_* descriptors); none of that applies here and none of it was
 * copied.
 *
 * Every numeric id below is derived from the macro arithmetic in
 *   techpack/video/msm/vidc/vidc_hfi_helper.h   (common + OX bases, property tables)
 *   techpack/video/msm/vidc/vidc_hfi.h          (OX command/message ids)
 * and the literal value is written out so a reader can diff it against the header
 * without re-doing the arithmetic.  The comment on each line names the macro.
 *
 * TYPE POLICY (AGENTS.md §3.1)
 * ----------------------------
 * Follows `package/Common/types.h` (pure freestanding <stddef.h>/<stdint.h>, zero
 * EDK2 dependency).  Every type is a plain aggregate: no user-declared constructors,
 * so no __GLOBAL__sub_I_* and no __mod_init_func is emitted for any translation unit
 * that includes this header.
 *
 * Wire structures are laid out exactly like the kernel's, including the variable
 * `rg_*[1]` tail element.  `static_assert`s pin every size so a future edit to one
 * field cannot silently change the packet the firmware sees.
 */
#ifndef UNIXNU_VIDEO_IRIS2HFITYPES_H
#define UNIXNU_VIDEO_IRIS2HFITYPES_H

#include "types.h"

namespace iris2 {

// ===========================================================================
// 1. Id-space bases (vidc_hfi_helper.h:13-33)
// ===========================================================================

// vidc_hfi_helper.h:13  HFI_COMMON_BASE
constexpr UINT32 kHfiCommonBase = 0x00000000u;
// vidc_hfi_helper.h:14  HFI_OX_BASE
constexpr UINT32 kHfiOxBase = 0x01000000u;
// vidc_hfi_helper.h:26  HFI_VIDEO_ARCH_OX - the arch_type passed to HFI_CMD_SYS_INIT
constexpr UINT32 kHfiArchOx = 0x00000001u;
// vidc_hfi_helper.h:28  HFI_ARCH_COMMON_OFFSET
constexpr UINT32 kHfiArchCommonOffset = 0x00000000u;
// vidc_hfi_helper.h:29  HFI_ARCH_OX_OFFSET
constexpr UINT32 kHfiArchOxOffset = 0x00200000u;
// vidc_hfi_helper.h:31-32  HFI_CMD_START_OFFSET / HFI_MSG_START_OFFSET
constexpr UINT32 kHfiCmdStartOffset = 0x00010000u;
constexpr UINT32 kHfiMsgStartOffset = 0x00020000u;

// vidc_hfi_helper.h:16-20  HFI_DOMAIN_BASE_*
constexpr UINT32 kHfiDomainBaseCommon = 0x00000000u;
constexpr UINT32 kHfiDomainBaseVdec = 0x01000000u;
constexpr UINT32 kHfiDomainBaseVenc = 0x02000000u;
constexpr UINT32 kHfiDomainBaseVpe = 0x03000000u;
constexpr UINT32 kHfiDomainBaseCvp = 0x04000000u;

// ===========================================================================
// 2. Command ids (vidc_hfi_helper.h:788-817, vidc_hfi.h:303-331)
// ===========================================================================

namespace cmd {

// HFI_CMD_SYS_COMMON_START = 0x00000000 + 0 + 0x10000 + 0 = 0x00010000
constexpr UINT32 kSysInit = 0x00010001u;              // HFI_CMD_SYS_INIT
constexpr UINT32 kSysPcPrep = 0x00010002u;            // HFI_CMD_SYS_PC_PREP
constexpr UINT32 kSysSetResource = 0x00010003u;       // HFI_CMD_SYS_SET_RESOURCE
constexpr UINT32 kSysReleaseResource = 0x00010004u;   // HFI_CMD_SYS_RELEASE_RESOURCE
constexpr UINT32 kSysSetProperty = 0x00010005u;       // HFI_CMD_SYS_SET_PROPERTY
constexpr UINT32 kSysGetProperty = 0x00010006u;       // HFI_CMD_SYS_GET_PROPERTY
constexpr UINT32 kSysSessionInit = 0x00010007u;       // HFI_CMD_SYS_SESSION_INIT
constexpr UINT32 kSysSessionEnd = 0x00010008u;        // HFI_CMD_SYS_SESSION_END
constexpr UINT32 kSysSetBuffers = 0x00010009u;        // HFI_CMD_SYS_SET_BUFFERS

// HFI_CMD_SYS_OX_START = 0 + 0x200000 + 0x10000 = 0x00210000
constexpr UINT32 kSysSessionAbort = 0x00210001u;      // HFI_CMD_SYS_SESSION_ABORT

// HFI_CMD_SESSION_COMMON_START = 0x00011000
constexpr UINT32 kSessionSetProperty = 0x00011001u;   // HFI_CMD_SESSION_SET_PROPERTY
constexpr UINT32 kSessionSetBuffers = 0x00011002u;    // HFI_CMD_SESSION_SET_BUFFERS

// HFI_CMD_SESSION_OX_START = 0 + 0x200000 + 0x10000 + 0x1000 = 0x00211000
constexpr UINT32 kSessionLoadResources = 0x00211001u;  // HFI_CMD_SESSION_LOAD_RESOURCES
constexpr UINT32 kSessionStart = 0x00211002u;          // HFI_CMD_SESSION_START
constexpr UINT32 kSessionStop = 0x00211003u;           // HFI_CMD_SESSION_STOP
constexpr UINT32 kSessionEmptyBuffer = 0x00211004u;    // HFI_CMD_SESSION_EMPTY_BUFFER (ETB)
constexpr UINT32 kSessionFillBuffer = 0x00211005u;     // HFI_CMD_SESSION_FILL_BUFFER (FTB)
constexpr UINT32 kSessionSuspend = 0x00211006u;        // HFI_CMD_SESSION_SUSPEND
constexpr UINT32 kSessionResume = 0x00211007u;         // HFI_CMD_SESSION_RESUME
constexpr UINT32 kSessionFlush = 0x00211008u;          // HFI_CMD_SESSION_FLUSH
constexpr UINT32 kSessionGetProperty = 0x00211009u;    // HFI_CMD_SESSION_GET_PROPERTY
constexpr UINT32 kSessionParseSequenceHeader = 0x0021100Au;
constexpr UINT32 kSessionReleaseBuffers = 0x0021100Bu;
constexpr UINT32 kSessionReleaseResources = 0x0021100Cu;
constexpr UINT32 kSessionContinue = 0x0021100Du;       // HFI_CMD_SESSION_CONTINUE

}  // namespace cmd

// ===========================================================================
// 3. Response ids (vidc_hfi_helper.h:819-856, vidc_hfi.h:333-355)
// ===========================================================================

namespace msg {

// HFI_MSG_SYS_COMMON_START = 0x00020000
constexpr UINT32 kSysInitDone = 0x00020001u;          // HFI_MSG_SYS_INIT_DONE
constexpr UINT32 kSysPcPrepDone = 0x00020002u;        // HFI_MSG_SYS_PC_PREP_DONE
constexpr UINT32 kSysReleaseResourceDone = 0x00020003u;  // HFI_MSG_SYS_RELEASE_RESOURCE
constexpr UINT32 kSysDebug = 0x00020004u;             // HFI_MSG_SYS_DEBUG
constexpr UINT32 kSysSessionInitDone = 0x00020006u;   // HFI_MSG_SYS_SESSION_INIT_DONE
constexpr UINT32 kSysSessionEndDone = 0x00020007u;    // HFI_MSG_SYS_SESSION_END_DONE
constexpr UINT32 kSysIdle = 0x00020008u;              // HFI_MSG_SYS_IDLE
constexpr UINT32 kSysPropertyInfo = 0x0002000Au;      // HFI_MSG_SYS_PROPERTY_INFO

// HFI_MSG_SYS_OX_START = 0x00220000
constexpr UINT32 kSysSessionAbortDone = 0x00220004u;  // HFI_MSG_SYS_SESSION_ABORT_DONE

// HFI_MSG_SESSION_COMMON_START = 0x00021000
constexpr UINT32 kEventNotify = 0x00021001u;          // HFI_MSG_EVENT_NOTIFY

// HFI_MSG_SESSION_OX_START = 0x00221000
constexpr UINT32 kSessionLoadResourcesDone = 0x00221001u;
constexpr UINT32 kSessionStartDone = 0x00221002u;
constexpr UINT32 kSessionStopDone = 0x00221003u;
constexpr UINT32 kSessionSuspendDone = 0x00221004u;
constexpr UINT32 kSessionResumeDone = 0x00221005u;
constexpr UINT32 kSessionFlushDone = 0x00221006u;
constexpr UINT32 kSessionEmptyBufferDone = 0x00221007u;  // ETB done
constexpr UINT32 kSessionFillBufferDone = 0x00221008u;   // FTB done
constexpr UINT32 kSessionPropertyInfo = 0x00221009u;
constexpr UINT32 kSessionReleaseResourcesDone = 0x0022100Au;
constexpr UINT32 kSessionReleaseBuffersDone = 0x0022100Cu;
constexpr UINT32 kSessionSyncDone = 0x0022100Du;

}  // namespace msg

// ===========================================================================
// 4. Property ids (vidc_hfi_helper.h:200-360, vidc_hfi.h:111-207)
// ===========================================================================

namespace prop {

// HFI_PROPERTY_SYS_COMMON_START = 0x0000
constexpr UINT32 kSysDebugConfig = 0x00000001u;        // HFI_PROPERTY_SYS_DEBUG_CONFIG
constexpr UINT32 kSysIdleIndicator = 0x00000004u;      // HFI_PROPERTY_SYS_IDLE_INDICATOR
constexpr UINT32 kSysCodecPowerPlaneCtrl = 0x00000005u;
constexpr UINT32 kSysImageVersion = 0x00000006u;       // HFI_PROPERTY_SYS_IMAGE_VERSION
constexpr UINT32 kSysConfigCoverage = 0x00000007u;
constexpr UINT32 kSysUbwcConfig = 0x00000008u;

// HFI_PROPERTY_PARAM_COMMON_START = 0x00001000
constexpr UINT32 kParamFrameSize = 0x00001001u;                 // HFI_PROPERTY_PARAM_FRAME_SIZE
constexpr UINT32 kParamUncompressedPlaneActualInfo = 0x00001002u;
constexpr UINT32 kParamUncompressedFormatSelect = 0x00001003u;  // ..._FORMAT_SELECT
constexpr UINT32 kParamUncompressedFormatSupported = 0x00001004u;
constexpr UINT32 kParamProfileLevelCurrent = 0x00001005u;
constexpr UINT32 kParamProfileLevelSupported = 0x00001006u;
constexpr UINT32 kParamCapabilitySupported = 0x00001007u;
constexpr UINT32 kParamPropertiesSupported = 0x00001008u;
constexpr UINT32 kParamCodecSupported = 0x00001009u;            // HFI_PROPERTY_PARAM_CODEC_SUPPORTED
constexpr UINT32 kParamNalStreamFormatSupported = 0x0000100Au;
constexpr UINT32 kParamNalStreamFormatSelect = 0x0000100Bu;
constexpr UINT32 kParamMultiViewFormat = 0x0000100Cu;
constexpr UINT32 kParamMaxSequenceHeaderSize = 0x0000100Du;     // HFI_PROPERTY_PARAM_MAX_SEQUENCE_HEADER_SIZE
constexpr UINT32 kParamCodecMaskSupported = 0x0000100Eu;        // HFI_PROPERTY_PARAM_CODEC_MASK_SUPPORTED
constexpr UINT32 kParamMaxSessionsSupported = 0x00001010u;      // HFI_PROPERTY_PARAM_MAX_SESSIONS_SUPPORTED
constexpr UINT32 kParamSecureSession = 0x00001011u;
constexpr UINT32 kParamWorkMode = 0x00001015u;                  // HFI_PROPERTY_PARAM_WORK_MODE
constexpr UINT32 kParamTmeVersionSupported = 0x00001016u;       // HFI_PROPERTY_TME_VERSION_SUPPORTED
constexpr UINT32 kParamWorkRoute = 0x00001017u;                 // HFI_PROPERTY_PARAM_WORK_ROUTE

// HFI_PROPERTY_CONFIG_COMMON_START = 0x00002000
constexpr UINT32 kConfigFrameRate = 0x00002001u;
constexpr UINT32 kConfigVideoCoresUsage = 0x00002002u;
constexpr UINT32 kConfigOperatingRate = 0x00002003u;

// HFI_PROPERTY_PARAM_VDEC_COMMON_START = 0x01003000
constexpr UINT32 kParamVdecMultiStream = 0x01003001u;           // HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM
constexpr UINT32 kParamVdecConcealColor = 0x01003002u;
constexpr UINT32 kParamVdecPixelBitDepth = 0x01003007u;
constexpr UINT32 kParamVdecPicStruct = 0x01003009u;
constexpr UINT32 kParamVdecColourSpace = 0x0100300Au;

// HFI_PROPERTY_CONFIG_VDEC_COMMON_START = 0x01004000.
// NOTE: this revision defines the base but no member under it.  The older
// HFI_PROPERTY_CONFIG_VDEC_POST_LOOP_DEBLOCKER exists only in the HFI 3xx
// driver (drivers/media/platform/msm/vidc_3x/vidc_hfi.h:233, value 0x01204001);
// it is absent from the IRIS2 4xx header, so this stack never emits it.

// HFI_PROPERTY_PARAM_OX_START = 0 + 0x200000 + 0x1000 = 0x00201000
constexpr UINT32 kParamBufferCountActual = 0x00201001u;         // HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL
constexpr UINT32 kParamUncompressedPlaneActualConstraintsInfo = 0x00201002u;
constexpr UINT32 kParamInterlaceFormatSupported = 0x00201003u;  // HFI_PROPERTY_PARAM_INTERLACE_FORMAT_SUPPORTED
constexpr UINT32 kParamIndexExtradata = 0x00201006u;
// HFI_PROPERTY_PARAM_BUFFER_ALLOC_MODE (HFI 4xx/OX, venus/hfi_helper.h:145).
// Note: kona techpack/video/msm/vidc keeps HFI_BUFFER_MODE_DYNAMIC and
// struct hfi_buffer_alloc_mode in vidc_hfi.h, but tracks dynamic mode host-side
// in msm_vdec.c:807 without emitting this property on the wire.
constexpr UINT32 kParamBufferAllocMode = 0x00201008u;
constexpr UINT32 kParamS3dFramePackingExtradata = 0x00201009u;
constexpr UINT32 kParamBufferAllocModeSupported = 0x0020100Bu;  // HFI_PROPERTY_PARAM_BUFFER_ALLOC_MODE_SUPPORTED
// HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM (vidc_hfi.h:131).
constexpr UINT32 kParamBufferSizeMinimum = 0x0020100Cu;
constexpr UINT32 kParamSyncBasedInterrupt = 0x0020100Eu;

// HFI_PROPERTY_CONFIG_OX_START = 0x00202000
constexpr UINT32 kConfigBufferRequirements = 0x00202001u;
constexpr UINT32 kConfigRealtime = 0x00202002u;
constexpr UINT32 kConfigPriority = 0x00202003u;

// HFI_PROPERTY_PARAM_VDEC_OX_START = 0x01000000 + 0x200000 + 0x3000 = 0x01203000
constexpr UINT32 kParamVdecContinueDataTransfer = 0x01203001u;
constexpr UINT32 kParamVdecMultiViewSelect = 0x01203003u;
constexpr UINT32 kParamVdecPictureTypeDecode = 0x01203004u;
constexpr UINT32 kParamVdecOutputOrder = 0x01203005u;           // HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER
constexpr UINT32 kParamVdecMbQuantization = 0x01203006u;
constexpr UINT32 kParamVdecNumConcealedMb = 0x01203007u;
constexpr UINT32 kParamVdecOutput2KeepAspectRatio = 0x01203009u;
constexpr UINT32 kParamVdecDpbCounts = 0x0120300Eu;             // HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS
constexpr UINT32 kIndexExtradataInputCrop = 0x0700000Eu;        // HFI_INDEX_EXTRADATA_INPUT_CROP (vidc_hfi.h:79)
constexpr UINT32 kParamVdecAvcSessionSelect = 0x01203015u;
constexpr UINT32 kParamVdecSeqChngAtSyncFrm = 0x01203025u;

// HFI_PROPERTY_CONFIG_VDEC_OX_START = 0x01204000
constexpr UINT32 kConfigVdecMbErrorMapReporting = 0x01204002u;
constexpr UINT32 kConfigVdecMbErrorMap = 0x01204003u;
constexpr UINT32 kConfigVdecEntropy = 0x01204004u;

// HFI_PROPERTY_PARAM_VENC_COMMON_START = 0x02005000
// Recorded for SYS_INIT_DONE capability walking (vidc_hfi_helper.h:299).
constexpr UINT32 kParamVencRateControl = 0x02005004u;           // HFI_PROPERTY_PARAM_VENC_RATE_CONTROL
constexpr UINT32 kParamVencIntraRefresh = 0x0200500Du;
constexpr UINT32 kParamVencGenerateAudNal = 0x02005016u;        // HFI_PROPERTY_PARAM_VENC_GENERATE_AUD_NAL (optional, keep 0)

// HFI_PROPERTY_CONFIG_VENC_COMMON_START = HFI_DOMAIN_BASE_VENC + 0x6000 = 0x02006000
// msm_venc.c:4657-4800 (msm_venc_set_properties) is the only emitter of these; each
// one is a single-property SET_PROPERTY packet with num_properties = 1.
constexpr UINT32 kConfigVencTargetBitrate = 0x02006001u;        // HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE
constexpr UINT32 kConfigVencIdrPeriod = 0x02006002u;            // HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD
constexpr UINT32 kConfigVencIntraPeriod = 0x02006003u;          // HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD
constexpr UINT32 kConfigVencRequestSyncFrame = 0x02006004u;     // HFI_PROPERTY_CONFIG_VENC_REQUEST_SYNC_FRAME
constexpr UINT32 kConfigVencSyncFrameSequenceHeader = 0x02006008u;  // ..._SYNC_FRAME_SEQUENCE_HEADER

}  // namespace prop

// ===========================================================================
// 5. Domains, codecs, profiles, levels (vidc_hfi_helper.h:16-32, 62-160)
// ===========================================================================

namespace domain {
// vidc_hfi_helper.h:16-19.  Note the HFI values are not the HAL enum values:
// HAL_VIDEO_DOMAIN_DECODER is BIT(2)=4 (vidc_hfi_api.h:92) but HFI wants 0x2.
constexpr UINT32 kEncoder = 0x00000001u;  // HFI_VIDEO_DOMAIN_ENCODER
constexpr UINT32 kDecoder = 0x00000002u;  // HFI_VIDEO_DOMAIN_DECODER
constexpr UINT32 kVpe = 0x00000004u;
constexpr UINT32 kCvp = 0x00000008u;
}  // namespace domain

namespace codec {
// vidc_hfi_helper.h:62-69
constexpr UINT32 kH264 = 0x00000002u;  // HFI_VIDEO_CODEC_H264
constexpr UINT32 kMpeg1 = 0x00000008u;
constexpr UINT32 kMpeg2 = 0x00000010u;
constexpr UINT32 kVp8 = 0x00001000u;
constexpr UINT32 kHevc = 0x00002000u;  // HFI_VIDEO_CODEC_HEVC
constexpr UINT32 kVp9 = 0x00004000u;
constexpr UINT32 kTme = 0x00008000u;
constexpr UINT32 kCvp = 0x00010000u;
}  // namespace codec

namespace h264profile {
// vidc_hfi_helper.h:75-81
constexpr UINT32 kBaseline = 0x00000001u;
constexpr UINT32 kMain = 0x00000002u;
constexpr UINT32 kHigh = 0x00000004u;
constexpr UINT32 kStereoHigh = 0x00000008u;
constexpr UINT32 kMultiviewHigh = 0x00000010u;
constexpr UINT32 kConstrainedBase = 0x00000020u;
constexpr UINT32 kConstrainedHigh = 0x00000040u;
}  // namespace h264profile

namespace h264level {
// vidc_hfi_helper.h:85-104
constexpr UINT32 k1 = 0x00000001u;
constexpr UINT32 k1b = 0x00000002u;
constexpr UINT32 k11 = 0x00000004u;
constexpr UINT32 k12 = 0x00000008u;
constexpr UINT32 k13 = 0x00000010u;
constexpr UINT32 k2 = 0x00000020u;
constexpr UINT32 k21 = 0x00000040u;
constexpr UINT32 k22 = 0x00000080u;
constexpr UINT32 k3 = 0x00000100u;
constexpr UINT32 k31 = 0x00000200u;
constexpr UINT32 k32 = 0x00000400u;
constexpr UINT32 k4 = 0x00000800u;
constexpr UINT32 k41 = 0x00001000u;
constexpr UINT32 k42 = 0x00002000u;
constexpr UINT32 k5 = 0x00004000u;
constexpr UINT32 k51 = 0x00008000u;
constexpr UINT32 k52 = 0x00010000u;
}  // namespace h264level

namespace hevcprofile {
// vidc_hfi_helper.h:145-148
constexpr UINT32 kMain = 0x00000001u;
constexpr UINT32 kMain10 = 0x00000002u;
constexpr UINT32 kMainStillPic = 0x00000004u;
}  // namespace hevcprofile

namespace hevclevel {
// vidc_hfi_helper.h:150-162
constexpr UINT32 k1 = 0x00000001u;
constexpr UINT32 k2 = 0x00000002u;
constexpr UINT32 k21 = 0x00000004u;
constexpr UINT32 k3 = 0x00000008u;
constexpr UINT32 k31 = 0x00000010u;
constexpr UINT32 k4 = 0x00000020u;
constexpr UINT32 k41 = 0x00000040u;
constexpr UINT32 k5 = 0x00000080u;
constexpr UINT32 k51 = 0x00000100u;
constexpr UINT32 k52 = 0x00000200u;
constexpr UINT32 k6 = 0x00000400u;
constexpr UINT32 kTierMain = 0x1u;  // HFI_HEVC_TIER_MAIN
constexpr UINT32 kTierHigh = 0x2u;  // HFI_HEVC_TIER_HIGH
}  // namespace hevclevel

// ===========================================================================
// 6. Buffer types, colour formats, flush modes (vidc_hfi_helper.h:170-200,
//    vidc_hfi.h:47-56, 243-262)
// ===========================================================================

namespace buffer {
constexpr UINT32 kInput = 0x00000001u;                  // HFI_BUFFER_INPUT
constexpr UINT32 kOutput = 0x00000002u;                 // HFI_BUFFER_OUTPUT
constexpr UINT32 kOutput2 = 0x00000003u;                // HFI_BUFFER_OUTPUT2
constexpr UINT32 kInternalPersist = 0x00000004u;        // HFI_BUFFER_INTERNAL_PERSIST
constexpr UINT32 kInternalPersist1 = 0x00000005u;       // HFI_BUFFER_INTERNAL_PERSIST_1
constexpr UINT32 kInternalScratch = 0x00000006u;        // HFI_BUFFER_COMMON_INTERNAL_SCRATCH
constexpr UINT32 kInternalScratch1 = 0x00000007u;       // HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1
constexpr UINT32 kInternalScratch2 = 0x00000008u;       // HFI_BUFFER_COMMON_INTERNAL_SCRATCH_2
constexpr UINT32 kInternalRecon = 0x00000009u;          // HFI_BUFFER_COMMON_INTERNAL_RECON
constexpr UINT32 kExtradataOutput = 0x0000000Au;        // HFI_BUFFER_EXTRADATA_OUTPUT
constexpr UINT32 kExtradataOutput2 = 0x0000000Bu;       // HFI_BUFFER_EXTRADATA_OUTPUT2
constexpr UINT32 kExtradataInput = 0x0000000Cu;         // HFI_BUFFER_EXTRADATA_INPUT
}  // namespace buffer

namespace stream_id {
// hfi_packetization.c:611-614 (create_pkt_cmd_session_ftb)
constexpr UINT32 kOutput = 0u;   // HFI_BUFFER_OUTPUT  (DPB UBWC)
constexpr UINT32 kOutput2 = 1u;  // HFI_BUFFER_OUTPUT2 (OPB linear NV12)
}  // namespace stream_id

namespace buffermode {
// vidc_hfi.h:53 (HFI_BUFFER_MODE_DYNAMIC) and HFI 4xx/OX (venus/hfi_helper.h:394-396)
constexpr UINT32 kStatic = kHfiOxBase + 0x1u;   // HFI_BUFFER_MODE_STATIC  (0x01000001)
constexpr UINT32 kRing = kHfiOxBase + 0x2u;     // HFI_BUFFER_MODE_RING    (0x01000002)
constexpr UINT32 kDynamic = kHfiOxBase + 0x3u;  // HFI_BUFFER_MODE_DYNAMIC (0x01000003)
}  // namespace buffermode

namespace color {
// vidc_hfi_helper.h:685-705
constexpr UINT32 kUbwcBase = 0x8000u;       // HFI_COLOR_FORMAT_UBWC_BASE
constexpr UINT32 k10BitBase = 0x4000u;      // HFI_COLOR_FORMAT_10_BIT_BASE
constexpr UINT32 kNv12 = 0x00000002u;       // HFI_COLOR_FORMAT_NV12
constexpr UINT32 kNv21 = 0x00000003u;       // HFI_COLOR_FORMAT_NV21
constexpr UINT32 kRgba8888 = 0x00000010u;   // HFI_COLOR_FORMAT_RGBA8888
// Linear NV12 is simply the absence of kUbwcBase, i.e. plain HFI_COLOR_FORMAT_NV12.
constexpr UINT32 kNv12Linear = kNv12;
constexpr UINT32 kNv12Ubwc = kUbwcBase + kNv12;  // HFI_COLOR_FORMAT_NV12_UBWC (0x8002)
}  // namespace color

// Alias so callers can use either iris2::color::* or iris2::color_format::*.
namespace color_format = color;

namespace flush {
// vidc_hfi.h:55-57
constexpr UINT32 kInput = kHfiOxBase + 0x1u;   // HFI_FLUSH_INPUT
constexpr UINT32 kOutput = kHfiOxBase + 0x2u;  // HFI_FLUSH_OUTPUT
constexpr UINT32 kAll = kHfiOxBase + 0x4u;     // HFI_FLUSH_ALL
}  // namespace flush

namespace outputorder {
// vidc_hfi.h:287-288
constexpr UINT32 kDisplay = kHfiOxBase + 0x1u;  // HFI_OUTPUT_ORDER_DISPLAY
constexpr UINT32 kDecode = kHfiOxBase + 0x2u;   // HFI_OUTPUT_ORDER_DECODE
}  // namespace outputorder

namespace workmode {
// vidc_hfi_helper.h:199-200
constexpr UINT32 k1 = 0x00000001u;  // HFI_WORKMODE_1
constexpr UINT32 k2 = 0x00000002u;  // HFI_WORKMODE_2
}  // namespace workmode

namespace ratecontrol {
// vidc_hfi_helper.h:290-297 / vidc_hfi.h:290-297 HFI_RATE_CONTROL_*.
// These are the payload values of HFI_PROPERTY_PARAM_VENC_RATE_CONTROL (a bare u32,
// no wrapper struct - msm_venc.c:2587-2588 passes sizeof(u32)).
constexpr UINT32 kOff = 0x01000001u;      // HFI_RATE_CONTROL_OFF
constexpr UINT32 kVbrVfr = 0x01000002u;   // HFI_RATE_CONTROL_VBR_VFR
constexpr UINT32 kVbrCfr = 0x01000003u;   // HFI_RATE_CONTROL_VBR_CFR
constexpr UINT32 kCbrVfr = 0x01000004u;   // HFI_RATE_CONTROL_CBR_VFR
constexpr UINT32 kCbrCfr = 0x01000005u;   // HFI_RATE_CONTROL_CBR_CFR  (MVP default)
constexpr UINT32 kMbrCfr = 0x01000006u;   // HFI_RATE_CONTROL_MBR_CFR
constexpr UINT32 kMbrVfr = 0x01000007u;   // HFI_RATE_CONTROL_MBR_VFR
constexpr UINT32 kCq = 0x01000008u;       // HFI_RATE_CONTROL_CQ (HEVC only)
}  // namespace ratecontrol

namespace nalformat {
// vidc_hfi_helper.h:570-574 HFI_NAL_STREAM_FORMAT_*
// Payload of HFI_PROPERTY_PARAM_NAL_STREAM_FORMAT_SELECT, 4 bytes (helper:576-578).
constexpr UINT32 kStartCodes = 0x00000001u;        // HFI_NAL_STREAM_FORMAT_STARTCODES (Annex-B)
constexpr UINT32 kOneNalPerBuffer = 0x00000002u;   // HFI_NAL_STREAM_FORMAT_ONE_NAL_PER_BUFFER
constexpr UINT32 kOneByteLength = 0x00000004u;     // HFI_NAL_STREAM_FORMAT_ONE_BYTE_LENGTH
constexpr UINT32 kTwoByteLength = 0x00000008u;     // HFI_NAL_STREAM_FORMAT_TWO_BYTE_LENGTH
constexpr UINT32 kFourByteLength = 0x00000010u;    // HFI_NAL_STREAM_FORMAT_FOUR_BYTE_LENGTH
}  // namespace nalformat

// HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE layer selector (struct hfi_bitrate.layer_id).
// MSM_VIDC_ALL_LAYER_ID selects "every layer" (single-layer sessions pass 0).
// [I] The macro's literal was not pinned in this revision; 0 is the only value the
// single-layer MVP may emit and is what the firmware treats as "this layer".
constexpr UINT32 kTargetBitrateLayerAll = 0u;

namespace dbgmsg {
// vidc_hfi_helper.h:456-461
constexpr UINT32 kLow = 0x00000001u;     // HFI_DEBUG_MSG_LOW
constexpr UINT32 kMedium = 0x00000002u;  // HFI_DEBUG_MSG_MEDIUM
constexpr UINT32 kHigh = 0x00000004u;    // HFI_DEBUG_MSG_HIGH
constexpr UINT32 kError = 0x00000008u;   // HFI_DEBUG_MSG_ERROR
constexpr UINT32 kFatal = 0x00000010u;   // HFI_DEBUG_MSG_FATAL
constexpr UINT32 kPerf = 0x00000020u;    // HFI_DEBUG_MSG_PERF
}  // namespace dbgmsg

namespace dbgmode {
// vidc_hfi_helper.h:463-464
constexpr UINT32 kQueue = 0x00000001u;   // HFI_DEBUG_MODE_QUEUE
constexpr UINT32 kQdss = 0x00000002u;    // HFI_DEBUG_MODE_QDSS
}  // namespace dbgmode

// ===========================================================================
// 7. Error codes (vidc_hfi_helper.h:35-60, vidc_hfi.h:41-47)
// ===========================================================================

namespace hfierr {
constexpr UINT32 kNone = 0x00000000u;                        // HFI_ERR_NONE
constexpr UINT32 kSysFatal = 0x00000001u;                    // HFI_ERR_SYS_FATAL
constexpr UINT32 kSysInvalidParameter = 0x00000002u;
constexpr UINT32 kSysVersionMismatch = 0x00000003u;
constexpr UINT32 kSysInsufficientResources = 0x00000004u;
constexpr UINT32 kSysMaxSessionsReached = 0x00000005u;
constexpr UINT32 kSysUnsupportedCodec = 0x00000006u;
constexpr UINT32 kSysSessionInUse = 0x00000007u;
constexpr UINT32 kSysSessionIdOutOfRange = 0x00000008u;
constexpr UINT32 kSysUnsupportedDomain = 0x00000009u;
constexpr UINT32 kSysNocError = 0x00000011u;
constexpr UINT32 kSessionFatal = 0x00001001u;
constexpr UINT32 kSessionInvalidParameter = 0x00001002u;
constexpr UINT32 kSessionBadPointer = 0x00001003u;
constexpr UINT32 kSessionInvalidSessionId = 0x00001004u;
constexpr UINT32 kSessionIncorrectStateOperation = 0x00001006u;
constexpr UINT32 kSessionUnsupportedProperty = 0x00001007u;
constexpr UINT32 kSessionUnsupportedSetting = 0x00001008u;
constexpr UINT32 kSessionInsufficientResources = 0x00001009u;
constexpr UINT32 kSessionStreamCorruptOutputStalled = 0x0000100Au;
constexpr UINT32 kSessionStreamCorrupt = 0x0000100Bu;
constexpr UINT32 kSessionCmdsize = 0x0000100Eu;
constexpr UINT32 kSessionUnsupportedBufferType = 0x00001010u;
constexpr UINT32 kSessionBufferCountTooSmall = 0x00001011u;
// vidc_hfi.h:41-47 (OX-space errors)
constexpr UINT32 kSessionSameStateOperation = 0x01001002u;
constexpr UINT32 kSessionEmptyBufferDoneOutputPending = 0x01001001u;
constexpr UINT32 kSessionStartCodeNotFound = 0x01001004u;

// True for the only error value that means success.  HFI_ERR_SESSION_SAME_STATE_OPERATION
// is also mapped to success by hfi_response_handler.c:16-20.
inline BOOL IsSuccess(UINT32 err) {
  return err == kNone || err == kSessionSameStateOperation;
}
}  // namespace hfierr

// ===========================================================================
// 8. Event ids (vidc_hfi_helper.h:59-60, vidc_hfi.h:12-19)
// ===========================================================================

namespace event {
// vidc_hfi_helper.h:59-60
constexpr UINT32 kSysError = 0x00000001u;       // HFI_EVENT_SYS_ERROR
constexpr UINT32 kSessionError = 0x00000002u;   // HFI_EVENT_SESSION_ERROR
// vidc_hfi.h:12-15 (OX space)
constexpr UINT32 kSessionSequenceChanged = 0x01000003u;  // settings changed
constexpr UINT32 kSessionPropertyChanged = 0x01000004u;
constexpr UINT32 kSessionLtrUseFailed = 0x01000005u;
constexpr UINT32 kReleaseBufferReference = 0x01000006u;
}  // namespace event

namespace eventdata {
// vidc_hfi.h:17-21: event_data1 of HFI_EVENT_SESSION_SEQUENCE_CHANGED.  This is the
// kona spelling of what newer generations call SETTINGS_CHANGED / and the
// "insufficient" variant is the INSUFFICIENT_RESOURCES notification.
constexpr UINT32 kSequenceChangedSufficient = 0x01000001u;
constexpr UINT32 kSequenceChangedInsufficient = 0x01000002u;
}  // namespace eventdata

namespace flags {
// vidc_hfi.h:23-40 buffer flags
constexpr UINT32 kEos = 0x00000001u;              // HFI_BUFFERFLAG_EOS
constexpr UINT32 kStartTime = 0x00000002u;
constexpr UINT32 kDecodeOnly = 0x00000004u;
constexpr UINT32 kDataCorrupt = 0x00000008u;
constexpr UINT32 kEndOfFrame = 0x00000010u;
constexpr UINT32 kSyncFrame = 0x00000020u;
constexpr UINT32 kExtradata = 0x00000040u;
constexpr UINT32 kCodecConfig = 0x00000080u;
constexpr UINT32 kTimestampInvalid = 0x00000100u;
constexpr UINT32 kEndOfSubFrame = 0x00000400u;
constexpr UINT32 kEoseq = 0x00200000u;
constexpr UINT32 kDropFrame = 0x20000000u;
}  // namespace flags

// video signal / pict types used by responses
namespace picture {
constexpr UINT32 kI = 0x01u;    // HFI_PICTURE_TYPE_I
constexpr UINT32 kP = 0x02u;    // HFI_PICTURE_TYPE_P
constexpr UINT32 kB = 0x04u;    // HFI_PICTURE_TYPE_B
constexpr UINT32 kIdr = 0x08u;  // HFI_PICTURE_TYPE_IDR
constexpr UINT32 kCra = 0x10u;  // HFI_PICTURE_TYPE_CRA
}  // namespace picture

// ===========================================================================
// 9. Shared-queue geometry (hfi_common.h:14-90, vidc_hfi.h:357-364)
// ===========================================================================

// hfi_common.h:14-21 queue header type/id masks
constexpr UINT32 kQhdrMaskTxType = 0xFF000000u;
constexpr UINT32 kQhdrMaskRxType = 0x00FF0000u;
constexpr UINT32 kQhdrMaskPriType = 0x0000FF00u;
constexpr UINT32 kQhdrMaskQIdType = 0x000000FFu;
constexpr UINT32 kQhdrMaskStatus = 0x000000FFu;
// hfi_common.h:22-24 queue ids
constexpr UINT32 kQIdHostToCtrlCmd = 0x00u;
constexpr UINT32 kQIdCtrlToHostMsg = 0x01u;
constexpr UINT32 kQIdCtrlToHostDebug = 0x02u;

// hfi_common.h:31-38
constexpr UINT32 kNumQueues = 3u;
constexpr UINT32 kCmdQIndex = 0u;
constexpr UINT32 kMsgQIndex = 1u;
constexpr UINT32 kDbgQIndex = 2u;
constexpr UINT32 kMaxBufferCount = 50u;
constexpr UINT32 kMaxParallelClients = 16u;
// hfi_common.h:37  VIDC_IFACEQ_DFLT_QHDR
constexpr UINT32 kQueueDefaultHdrType = 0x01010000u;

// vidc_hfi.h:357-364 packet size limits
constexpr UINT32 kMaxPacketSize = 1024u;              // VIDC_IFACEQ_MAX_PKT_SIZE
constexpr UINT32 kMinPacketSize = 8u;                 // VIDC_IFACEQ_MIN_PKT_SIZE
constexpr UINT32 kVarSmallPacketSize = 100u;
constexpr UINT32 kVarLargePacketSize = 512u;
constexpr UINT32 kVarHugePacketSize = 1024u * 12u;    // DWG/DBG bound, see __read_queue

// hfi_common.h:86-87  VIDC_IFACEQ_QUEUE_SIZE = 1024 * 50 * 16
constexpr UINT32 kQueueSizeBytes =
    kMaxPacketSize * kMaxBufferCount * kMaxParallelClients;
constexpr UINT32 kQueueSizeWords = kQueueSizeBytes / 4u;

// hfi_common.h:78-79  SFR_SIZE / QDSS_SIZE
constexpr UINT32 kSfrSize = 4096u;
constexpr UINT32 kQdssSize = 4096u;

constexpr UINT32 AlignUp(UINT32 value, UINT32 alignment) {
  return (value + alignment - 1u) & ~(alignment - 1u);
}

// ===========================================================================
// 10. Wire structures.  Field order and names mirror the kernel verbatim.
// ===========================================================================

// hfi_common.h:47-56.  `device_addr` is a kernel pointer, 8 bytes on arm64; the
// table's own qtbl_qhdr0_offset field tells the firmware where the headers start,
// so keeping the 8-byte member reproduces the kernel layout exactly (288 bytes).
struct HfiQueueTableHeader {
  UINT32 qtbl_version;
  UINT32 qtbl_size;
  UINT32 qtbl_qhdr0_offset;
  UINT32 qtbl_qhdr_size;
  UINT32 qtbl_num_q;
  UINT32 qtbl_num_active_q;
  UINT64 device_addr;
  CHAR8 name[256];
};
static_assert(sizeof(HfiQueueTableHeader) == 288,
              "hfi_queue_table_header must match hfi_common.h:47 on arm64");
static_assert(offsetof(HfiQueueTableHeader, qtbl_size) == 4, "table layout");
static_assert(offsetof(HfiQueueTableHeader, device_addr) == 24, "table layout");
static_assert(offsetof(HfiQueueTableHeader, name) == 32, "table layout");

// hfi_common.h:58-73 (14 u32 fields, 56 bytes)
struct HfiQueueHeader {
  UINT32 qhdr_status;
  UINT32 qhdr_start_addr;
  UINT32 qhdr_type;
  UINT32 qhdr_q_size;
  UINT32 qhdr_pkt_size;
  UINT32 qhdr_pkt_drop_cnt;
  UINT32 qhdr_rx_wm;
  UINT32 qhdr_tx_wm;
  UINT32 qhdr_rx_req;
  UINT32 qhdr_tx_req;
  UINT32 qhdr_rx_irq_status;
  UINT32 qhdr_tx_irq_status;
  UINT32 qhdr_read_idx;
  UINT32 qhdr_write_idx;
};
static_assert(sizeof(HfiQueueHeader) == 56, "hfi_queue_header must be 56 bytes");
static_assert(offsetof(HfiQueueHeader, qhdr_read_idx) == 48, "qhdr layout");
static_assert(offsetof(HfiQueueHeader, qhdr_write_idx) == 52, "qhdr layout");

// hfi_common.h:86-87  VIDC_IFACEQ_TABLE_SIZE
constexpr UINT32 kQueueTableBytes =
    static_cast<UINT32>(sizeof(HfiQueueTableHeader)) +
    static_cast<UINT32>(sizeof(HfiQueueHeader)) * kNumQueues;  // 456
static_assert(kQueueTableBytes == 456, "VIDC_IFACEQ_TABLE_SIZE");

// hfi_common.h:90-96  QUEUE_SIZE
constexpr UINT32 kQueueTotalBytes = kQueueTableBytes + kQueueSizeBytes * kNumQueues;
static_assert(kQueueTotalBytes == 2458056u, "QUEUE_SIZE");

// hfi_common.h:97-99  SHARED_QSIZE = ALIGN(SFR + QUEUE_SIZE + QDSS, 1 MiB)
constexpr UINT32 kSharedQSizeBytes =
    AlignUp(kSfrSize + kQueueTotalBytes + kQdssSize, 1024u * 1024u);
static_assert(kSharedQSizeBytes == 3145728u, "SHARED_QSIZE must be 3 MiB");

// ---- packet header -------------------------------------------------------
// vidc_hfi_helper.h:756-759 (struct vidc_hal_cmd_pkt_hdr) and :761-764
// (struct vidc_hal_msg_pkt_hdr): same first two words on both directions.
struct HfiPacketHeader {
  UINT32 size;
  UINT32 packet_type;
};
static_assert(sizeof(HfiPacketHeader) == 8, "hfi header is two u32 words");

// ---- system commands -----------------------------------------------------

// vidc_hfi_helper.h:781-785
struct HfiCmdSysInit {
  UINT32 size;
  UINT32 packet_type;
  UINT32 arch_type;
};
static_assert(sizeof(HfiCmdSysInit) == 12, "hfi_cmd_sys_init_packet");

// vidc_hfi_helper.h:787-790
struct HfiCmdSysPcPrep {
  UINT32 size;
  UINT32 packet_type;
};
static_assert(sizeof(HfiCmdSysPcPrep) == 8, "hfi_cmd_sys_pc_prep_packet");

// vidc_hfi_helper.h:866-872
struct HfiCmdSysSessionInit {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 session_domain;
  UINT32 session_codec;
};
static_assert(sizeof(HfiCmdSysSessionInit) == 20, "hfi_cmd_sys_session_init_packet");

// vidc_hfi_helper.h:803-808 (set property) / 898-903 (get property) share a layout
struct HfiCmdSysSetProperty {
  UINT32 size;
  UINT32 packet_type;
  UINT32 num_properties;
  UINT32 rg_property_data[1];
};
static_assert(sizeof(HfiCmdSysSetProperty) == 16, "hfi_cmd_sys_set_property_packet");
typedef HfiCmdSysSetProperty HfiCmdSysGetProperty;

// vidc_hfi_helper.h:777-782 (session_end) and vidc_hfi.h:400-404
// (struct vidc_hal_session_cmd_pkt): the sessionless command shape.
struct HfiCmdSessionCmd {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
};
static_assert(sizeof(HfiCmdSessionCmd) == 12, "vidc_hal_session_cmd_pkt");
typedef HfiCmdSessionCmd HfiCmdSysSessionEnd;

// ---- session commands ----------------------------------------------------

// vidc_hfi_helper.h:924-930
struct HfiCmdSessionSetProperty {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 num_properties;
  UINT32 rg_property_data[1];
};
static_assert(sizeof(HfiCmdSessionSetProperty) == 20, "hfi_cmd_session_set_property_packet");
typedef HfiCmdSessionSetProperty HfiCmdSessionGetProperty;

// vidc_hfi_helper.h:932-942
struct HfiCmdSessionSetBuffers {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 buffer_type;
  UINT32 buffer_size;
  UINT32 extra_data_size;
  UINT32 min_buffer_size;
  UINT32 num_buffers;
  UINT32 rg_buffer_info[1];
};
static_assert(sizeof(HfiCmdSessionSetBuffers) == 36, "hfi_cmd_session_set_buffers_packet");

// vidc_hfi.h:494-504 (hfi_cmd_session_release_buffer_packet).  Matches
// HfiCmdSessionSetBuffers size (36 bytes), with `response_req` at offset 24
// where SET_BUFFERS has `min_buffer_size`.
struct HfiCmdSessionReleaseBuffers {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 buffer_type;
  UINT32 buffer_size;
  UINT32 extra_data_size;
  INT32 response_req;
  UINT32 num_buffers;
  UINT32 rg_buffer_info[1];
};
static_assert(sizeof(HfiCmdSessionReleaseBuffers) == 36,
              "hfi_cmd_session_release_buffer_packet");
static_assert(offsetof(HfiCmdSessionReleaseBuffers, response_req) == 24,
              "response_req must be at offset 24");
static_assert(offsetof(HfiCmdSessionReleaseBuffers, num_buffers) == 28,
              "num_buffers must be at offset 28");
static_assert(offsetof(HfiCmdSessionReleaseBuffers, rg_buffer_info) == 32,
              "rg_buffer_info must be at offset 32");

// hfi_packetization.c:411-419 uses this pair for OUTPUT/OUTPUT2 buffers,
// plain u32 device addresses for everything else.
struct HfiBufferInfo {
  UINT32 buffer_addr;
  UINT32 extra_data_addr;
};
static_assert(sizeof(HfiBufferInfo) == 8, "hfi_buffer_info");

// vidc_hfi.h:429-434
struct HfiCmdSessionFlush {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 flush_type;
};
static_assert(sizeof(HfiCmdSessionFlush) == 16, "hfi_cmd_session_flush_packet");

// vidc_hfi.h:412-427  ETB for a compressed (decode) input buffer.
struct HfiCmdSessionEmptyBufferCompressed {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 time_stamp_hi;
  UINT32 time_stamp_lo;
  UINT32 flags;
  UINT32 mark_target;
  UINT32 mark_data;
  UINT32 offset;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 input_tag;
  UINT32 packet_buffer;
  UINT32 extra_data_buffer;
  UINT32 rgData[1];
};
static_assert(sizeof(HfiCmdSessionEmptyBufferCompressed) == 60,
              "hfi_cmd_session_empty_buffer_compressed_packet");

// vidc_hfi.h:416-432  hfi_cmd_session_empty_buffer_uncompressed_plane0_packet = 64 B.
// This is the shape an ENCODER must use for its input (ETB) -  hfi_packetization.c:565-596
// create_pkt_cmd_session_etb_encoder() picks it, not the 60-byte compressed one.
// Two structural differences from the compressed shape above, both load-bearing:
//   1. `view_id` sits at offset 12, so every later field is shifted by 4 bytes;
//   2. the alloc_len / filled_len / offset *order* is 36 / 40 / 44, whereas the
//      compressed packet has offset / alloc_len / filled_len at 32 / 36 / 40.
// Feeding the compressed packet to an encoder therefore mis-parses three fields.
constexpr UINT32 kEncEmptyBufferPlane0Size = 64u;
struct HfiCmdSessionEmptyBufferUncompressedPlane0 {
  UINT32 size;               // 0  = 64
  UINT32 packet_type;        // 4  = 0x00211004 (HFI_CMD_SESSION_EMPTY_BUFFER)
  UINT32 sid;                // 8
  UINT32 view_id;            // 12 = 0 (hfi_packetization.c:584)
  UINT32 time_stamp_hi;      // 16
  UINT32 time_stamp_lo;      // 20
  UINT32 flags;              // 24 = 0 for a normal frame (no ENDOFFRAME)
  UINT32 mark_target;        // 28
  UINT32 mark_data;          // 32
  UINT32 alloc_len;          // 36
  UINT32 filled_len;         // 40
  UINT32 offset;             // 44
  UINT32 input_tag;          // 48
  UINT32 packet_buffer;      // 52 Iova
  UINT32 extra_data_buffer;  // 56 extradata Iova, 0 when absent
  UINT32 rgData[1];          // 60 filler word
};
static_assert(sizeof(HfiCmdSessionEmptyBufferUncompressedPlane0) ==
                  kEncEmptyBufferPlane0Size,
              "hfi_cmd_session_empty_buffer_uncompressed_plane0_packet must be 64 B");
static_assert(offsetof(HfiCmdSessionEmptyBufferUncompressedPlane0, view_id) == 12,
              "plane0 ETB view_id must be at offset 12");
static_assert(offsetof(HfiCmdSessionEmptyBufferUncompressedPlane0, time_stamp_hi) == 16,
              "plane0 ETB timestamp_hi must be at offset 16");
static_assert(offsetof(HfiCmdSessionEmptyBufferUncompressedPlane0, alloc_len) == 36,
              "plane0 ETB alloc_len must be at offset 36");
static_assert(offsetof(HfiCmdSessionEmptyBufferUncompressedPlane0, filled_len) == 40,
              "plane0 ETB filled_len must be at offset 40");
static_assert(offsetof(HfiCmdSessionEmptyBufferUncompressedPlane0, offset) == 44,
              "plane0 ETB offset must be at offset 44");
static_assert(offsetof(HfiCmdSessionEmptyBufferUncompressedPlane0, packet_buffer) == 52,
              "plane0 ETB packet_buffer must be at offset 52");

// vidc_hfi.h:453-465  FTB.
struct HfiCmdSessionFillBuffer {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 stream_id;
  UINT32 offset;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 output_tag;
  UINT32 packet_buffer;
  UINT32 extra_data_buffer;
  UINT32 rgData[1];
};
static_assert(sizeof(HfiCmdSessionFillBuffer) == 44, "hfi_cmd_session_fill_buffer_packet");

// ===========================================================================
// 11. Response structures
// ===========================================================================

// vidc_hfi_helper.h:1018-1024
struct HfiMsgSysInitDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 error_type;
  UINT32 num_properties;
  UINT32 rg_property_data[1];
};
static_assert(sizeof(HfiMsgSysInitDone) == 20, "hfi_msg_sys_init_done_packet");

// vidc_hfi_helper.h:1026-1030
struct HfiMsgSysPcPrepDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 error_type;
};
static_assert(sizeof(HfiMsgSysPcPrepDone) == 12, "hfi_msg_sys_pc_prep_done_packet");

// vidc_hfi_helper.h:1040-1050
struct HfiMsgSysSessionInitDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 error_type;
  UINT32 num_properties;
  UINT32 rg_property_data[1];
};
static_assert(sizeof(HfiMsgSysSessionInitDone) == 24, "hfi_msg_sys_session_init_done_packet");

// vidc_hfi_helper.h:1052-1057
struct HfiMsgSysSessionEndDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 error_type;
};
static_assert(sizeof(HfiMsgSysSessionEndDone) == 16, "hfi_msg_sys_session_end_done_packet");

// vidc_hfi.h:523-528 (load_resources) / 530-535 (start) / 537-542 (stop) /
// 544-550 (suspend) / 552-558 (resume) / 611-616 (release_resources) /
// 578-583 (abort) all share this shape.
struct HfiMsgSessionCmdDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 error_type;
};
static_assert(sizeof(HfiMsgSessionCmdDone) == 16, "hfi_msg_session_{load,start,stop,release}_done");

// vidc_hfi.h:560-566
struct HfiMsgSessionFlushDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 error_type;
  UINT32 flush_type;
};
static_assert(sizeof(HfiMsgSessionFlushDone) == 20, "hfi_msg_session_flush_done_packet");

// vidc_hfi_helper.h:1004-1016  EVENT_NOTIFY.  The variable tail holds
// num_properties entries of the form [u32 property_id][payload], with no size word
// between them - see hfi_response_handler.c:143-300.
struct HfiMsgEventNotify {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 event_id;
  UINT32 event_data1;
  UINT32 event_data2;
  UINT32 rg_ext_event_data[1];
};
static_assert(sizeof(HfiMsgEventNotify) == 28, "hfi_msg_event_notify_packet");

// vidc_hfi.h:519-524
struct HfiMsgSysPropertyInfo {
  UINT32 size;
  UINT32 packet_type;
  UINT32 num_properties;
  UINT32 rg_property_data[1];
};
static_assert(sizeof(HfiMsgSysPropertyInfo) == 16, "hfi_msg_sys_property_info_packet");

// vidc_hfi.h:687-693
struct HfiMsgSessionPropertyInfo {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 num_properties;
  UINT32 rg_property_data[1];
};
static_assert(sizeof(HfiMsgSessionPropertyInfo) == 20, "hfi_msg_session_property_info_packet");

// vidc_hfi.h:584-591  UBWC compression-ratio stats carried by ETB-done.
struct HfiUbwcCrStatsInfo {
  UINT32 cr_stats_info0;
  UINT32 cr_stats_info1;
  UINT32 cr_stats_info2;
  UINT32 cr_stats_info3;
  UINT32 cr_stats_info4;
  UINT32 cr_stats_info5;
  UINT32 cr_stats_info6;
};
static_assert(sizeof(HfiUbwcCrStatsInfo) == 28, "hfi_ubwc_cr_stats_info_type");

// vidc_hfi.h:593-598
struct HfiFrameCrStats {
  UINT32 frame_index;
  HfiUbwcCrStatsInfo ubwc_stats_info;
  UINT32 complexity_number;
};
static_assert(sizeof(HfiFrameCrStats) == 36, "hfi_frame_cr_stats_type");

// vidc_hfi.h:600-616
struct HfiMsgEmptyBufferDone {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 error_type;
  UINT32 offset;
  UINT32 filled_len;
  UINT32 input_tag;
  UINT32 packet_buffer;
  UINT32 extra_data_buffer;
  UINT32 flags;
  HfiFrameCrStats ubwc_cr_stats;
  UINT32 rgData[1];
};
static_assert(sizeof(HfiMsgEmptyBufferDone) == 80, "hfi_msg_session_empty_buffer_done_packet");

// vidc_hfi.h:671-679  decoder FTB-done (plane 0).  The kernel declares a trailing
// `u32 rgData[0]`; a zero-length array is not standard C++, so it is omitted here and
// the size the firmware sends is sizeof(...) + 4 (hfi_response_handler.c:1279-1285).
struct HfiMsgFbdUncompressedPlane0 {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 stream_id;
  UINT32 view_id;
  UINT32 error_type;
  UINT32 time_stamp_hi;
  UINT32 time_stamp_lo;
  UINT32 flags;
  UINT32 mark_target;
  UINT32 mark_data;
  UINT32 stats;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 offset;
  UINT32 frame_width;
  UINT32 frame_height;
  UINT32 start_x_coord;
  UINT32 start_y_coord;
  UINT32 input_tag;
  UINT32 input_tag2;
  UINT32 output_tag;
  UINT32 picture_type;
  UINT32 packet_buffer;
  UINT32 extra_data_buffer;
};
static_assert(sizeof(HfiMsgFbdUncompressedPlane0) == 100,
              "hfi_msg_session_fbd_uncompressed_plane0_packet");

// vidc_hfi.h:645-668  encoder FTB-done (same rgData[0] note).
struct HfiMsgFillBufferDoneCompressed {
  UINT32 size;
  UINT32 packet_type;
  UINT32 sid;
  UINT32 time_stamp_hi;
  UINT32 time_stamp_lo;
  UINT32 error_type;
  UINT32 flags;
  UINT32 mark_target;
  UINT32 mark_data;
  UINT32 stats;
  UINT32 offset;
  UINT32 alloc_len;
  UINT32 filled_len;
  UINT32 input_tag;
  UINT32 output_tag;
  UINT32 picture_type;
  UINT32 packet_buffer;
  UINT32 extra_data_buffer;
};
static_assert(sizeof(HfiMsgFillBufferDoneCompressed) == 72,
              "hfi_msg_session_fill_buffer_done_compressed_packet");

// The *wire* packet of the encoder FBD: the kernel struct above declares
// `u32 rgData[0]`, and hfi_response_handler.c:794-800 compares msg_hdr->size against
// sizeof(...) + 4.  So the encoder FBD is 76 bytes on the queue, the decoder's
// plane0 FBD is sizeof(HfiMsgFbdUncompressedPlane0) + 4 = 104, and those two exact
// lengths are the only discriminator the parser has (there is no domain field).
// Kept separate from HfiMsgFillBufferDoneCompressed so adding the filler word here
// cannot shift or resize the 72-byte layout other code already relies on.
constexpr UINT32 kEncFbdWireSize = 76u;
constexpr UINT32 kDecFbdWireSize = 104u;
struct HfiMsgSessionFbdCompressed {
  UINT32 size;               // 0  = 76
  UINT32 packet_type;        // 4  = 0x00221008 (HFI_MSG_SESSION_FILL_BUFFER_DONE)
  UINT32 sid;                // 8
  UINT32 time_stamp_hi;      // 12
  UINT32 time_stamp_lo;      // 16
  UINT32 error_type;         // 20
  UINT32 flags;              // 24
  UINT32 mark_target;        // 28
  UINT32 mark_data;          // 32
  UINT32 stats;              // 36
  UINT32 offset;             // 40  bitstream start inside the buffer
  UINT32 alloc_len;          // 44
  UINT32 filled_len;         // 48  valid bitstream bytes
  UINT32 input_tag;          // 52  echoes the ETB input_tag
  UINT32 output_tag;         // 56  echoes the FTB output_tag
  UINT32 picture_type;       // 60  picture::k*
  UINT32 packet_buffer;      // 64  same Iova as the FTB
  UINT32 extra_data_buffer;  // 68
  UINT32 rgData[1];          // 72  filler word
};
static_assert(sizeof(HfiMsgSessionFbdCompressed) == kEncFbdWireSize,
              "encoder fill_buffer_done wire packet must be 76 B");
static_assert(offsetof(HfiMsgSessionFbdCompressed, error_type) == 20,
              "encoder FBD error_type must be at offset 20");
static_assert(offsetof(HfiMsgSessionFbdCompressed, flags) == 24,
              "encoder FBD flags must be at offset 24");
static_assert(offsetof(HfiMsgSessionFbdCompressed, stats) == 36,
              "encoder FBD stats must be at offset 36");
static_assert(offsetof(HfiMsgSessionFbdCompressed, offset) == 40,
              "encoder FBD offset must be at offset 40");
static_assert(offsetof(HfiMsgSessionFbdCompressed, alloc_len) == 44,
              "encoder FBD alloc_len must be at offset 44");
static_assert(offsetof(HfiMsgSessionFbdCompressed, filled_len) == 48,
              "encoder FBD filled_len must be at offset 48");
static_assert(offsetof(HfiMsgSessionFbdCompressed, input_tag) == 52,
              "encoder FBD input_tag must be at offset 52");
static_assert(offsetof(HfiMsgSessionFbdCompressed, output_tag) == 56,
              "encoder FBD output_tag must be at offset 56");
static_assert(offsetof(HfiMsgSessionFbdCompressed, picture_type) == 60,
              "encoder FBD picture_type must be at offset 60");
static_assert(offsetof(HfiMsgSessionFbdCompressed, packet_buffer) == 64,
              "encoder FBD packet_buffer must be at offset 64");
static_assert(offsetof(HfiMsgSessionFbdCompressed, extra_data_buffer) == 68,
              "encoder FBD extra_data_buffer must be at offset 68");

// vidc_hfi_helper.h:1059-1067 (debug queue message)
struct HfiMsgSysDebug {
  UINT32 size;
  UINT32 packet_type;
  UINT32 msg_type;
  UINT32 msg_size;
  UINT32 time_stamp_hi;
  UINT32 time_stamp_lo;
  UINT8 rg_msg_data[1];
};
static_assert(sizeof(HfiMsgSysDebug) == 28, "hfi_msg_sys_debug_packet");

// ===========================================================================
// 12. Property payload structures
// ===========================================================================

// vidc_hfi_helper.h:642-646
struct HfiFrameSize {
  UINT32 buffer_type;
  UINT32 width;
  UINT32 height;
};
static_assert(sizeof(HfiFrameSize) == 12, "hfi_frame_size");

// vidc_hfi_helper.h:712-715
struct HfiUncompressedFormatSelect {
  UINT32 buffer_type;
  UINT32 format;
};
static_assert(sizeof(HfiUncompressedFormatSelect) == 8, "hfi_uncompressed_format_select");

// vidc_hfi.h:245-249
struct HfiBufferCountActual {
  UINT32 buffer_type;
  UINT32 buffer_count_actual;
  UINT32 buffer_count_min_host;
};
static_assert(sizeof(HfiBufferCountActual) == 12, "hfi_buffer_count_actual");

// vidc_hfi.h:251-254
struct HfiBufferSizeMinimum {
  UINT32 buffer_type;
  UINT32 buffer_size;
};
static_assert(sizeof(HfiBufferSizeMinimum) == 8, "hfi_buffer_size_minimum");

// vidc_hfi.h:256-265
struct HfiBufferRequirements {
  UINT32 buffer_type;
  UINT32 buffer_size;
  UINT32 buffer_region_size;
  UINT32 buffer_count_min;
  UINT32 buffer_count_min_host;
  UINT32 buffer_count_actual;
  UINT32 contiguous;
  UINT32 buffer_alignment;
};
static_assert(sizeof(HfiBufferRequirements) == 32, "hfi_buffer_requirements");

// vidc_hfi_helper.h:556-559  kona uses the 8-byte hfi_multi_stream (NOT 3xx's
// 20-byte hfi_multi_stream_3x); msm_vdec.c:1211-1275 serializes this struct
// directly via create_pkt_cmd_session_set_property().
struct HfiMultiStream {
  UINT32 buffer_type;
  UINT32 enable;
};
static_assert(sizeof(HfiMultiStream) == 8, "hfi_multi_stream");

// vidc_hfi.h:83-86
struct HfiBufferAllocMode {
  UINT32 buffer_type;
  UINT32 buffer_mode;
};
static_assert(sizeof(HfiBufferAllocMode) == 8, "hfi_buffer_alloc_mode");

// vidc_hfi_helper.h:586-589
struct HfiProfileLevel {
  UINT32 profile;
  UINT32 level;
};
static_assert(sizeof(HfiProfileLevel) == 8, "hfi_profile_level");

// vidc_hfi_helper.h:501-504
struct HfiFrameRate {
  UINT32 buffer_type;
  UINT32 frame_rate;
};
static_assert(sizeof(HfiFrameRate) == 8, "hfi_frame_rate");

// vidc_hfi_helper.h:471-473
struct HfiEnable {
  UINT32 enable;
};
static_assert(sizeof(HfiEnable) == 4, "hfi_enable");

// ---------------------------------------------------------------------------
// Encoder (VENC) property payloads.  Field names/order mirror the kernel verbatim;
// sizes are what msm_venc.c passes to HFI_PROPERTY_SESSION_SET_PROPERTY.
// ---------------------------------------------------------------------------

// vidc_hfi_helper.h:538-540  HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD -> 4 bytes.
// msm_venc.c:2287 always sends 1 for H.264/HEVC ("one IDR, then pframes P frames").
struct HfiIdrPeriod {
  UINT32 idr_period;
};
static_assert(sizeof(HfiIdrPeriod) == 4, "hfi_idr_period");

// vidc_hfi_helper.h:546-549  HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD -> 8 bytes.
// msm_venc.c:2462-2468: pframes = GOP_SIZE, bframes = B_FRAMES.
struct HfiIntraPeriod {
  UINT32 pframes;
  UINT32 bframes;
};
static_assert(sizeof(HfiIntraPeriod) == 8, "hfi_intra_period");

// vidc_hfi_helper.h:412-415  HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE -> 8 bytes.
struct HfiBitrate {
  UINT32 bit_rate;
  UINT32 layer_id;
};
static_assert(sizeof(HfiBitrate) == 8, "hfi_bitrate");

// vidc_hfi_helper.h:576-578  HFI_PROPERTY_PARAM_NAL_STREAM_FORMAT_SELECT -> 4 bytes.
// Value is one of iris2::nalformat::*.
struct HfiNalStreamFormatSelect {
  UINT32 nal_stream_format_select;
};
static_assert(sizeof(HfiNalStreamFormatSelect) == 4, "hfi_nal_stream_format_select");

// vidc_hfi_helper.h:466-469
struct HfiDebugConfig {
  UINT32 debug_config;
  UINT32 debug_mode;
};
static_assert(sizeof(HfiDebugConfig) == 8, "hfi_debug_config");

// vidc_hfi_helper.h:679-682
struct HfiBitDepth {
  UINT32 buffer_type;
  UINT32 bit_depth;
};
static_assert(sizeof(HfiBitDepth) == 8, "hfi_bit_depth");

// vidc_hfi_helper.h:404-406 (u32 progressive_only)
struct HfiPicStruct {
  UINT32 progressive_only;
};
static_assert(sizeof(HfiPicStruct) == 4, "hfi_pic_struct");

// vidc_hfi_helper.h:413-415
struct HfiColourSpace {
  UINT32 colour_space;
};
static_assert(sizeof(HfiColourSpace) == 4, "hfi_colour_space");

// vidc_hfi_helper.h:591-597
struct HfiDpbCounts {
  UINT32 max_dpb_count;
  UINT32 max_ref_frames;
  UINT32 max_dec_buffering;
  UINT32 max_reorder_frames;
  UINT32 fw_min_cnt;
};
static_assert(sizeof(HfiDpbCounts) == 20, "hfi_dpb_counts");

// vidc_hfi_helper.h:656-658
struct HfiVideoWorkMode {
  UINT32 video_work_mode;
};
static_assert(sizeof(HfiVideoWorkMode) == 4, "hfi_video_work_mode");

// vidc_hfi_helper.h:660-662
struct HfiVideoWorkRoute {
  UINT32 video_work_route;
};
static_assert(sizeof(HfiVideoWorkRoute) == 4, "hfi_video_work_route");

// HFI 4xx SYS_INIT_DONE capability payloads (venus/hfi_helper.h:563-962,
// vidc_hfi_helper.h:531-776).
struct HfiCodecSupported {
  UINT32 dec_codecs;
  UINT32 enc_codecs;
};
static_assert(sizeof(HfiCodecSupported) == 8, "hfi_codec_supported");

struct HfiMaxSessionsSupported {
  UINT32 max_sessions;
};
static_assert(sizeof(HfiMaxSessionsSupported) == 4, "hfi_max_sessions_supported");

struct HfiCodecMaskSupported {
  UINT32 codecs;
  UINT32 video_domains;
};
static_assert(sizeof(HfiCodecMaskSupported) == 8, "hfi_codec_mask_supported");

struct HfiCapabilitySupported {
  UINT32 capability_type;
  UINT32 min;
  UINT32 max;
  UINT32 step_size;
};
static_assert(sizeof(HfiCapabilitySupported) == 16, "hfi_capability_supported");

struct HfiUncompressedPlaneConstraints {
  UINT32 stride_multiples;
  UINT32 max_stride;
  UINT32 min_plane_buffer_height_multiple;
  UINT32 buffer_alignment;
};
static_assert(sizeof(HfiUncompressedPlaneConstraints) == 16,
              "hfi_uncompressed_plane_constraints");

// vidc_hfi.h:300-304 & msm_vidc_common.c:7393-7435 (2-plane NV12/NV21/P010 shape).
struct HfiUncompressedPlaneActualConstraints2 {
  UINT32 buffer_type;
  UINT32 num_planes;
  HfiUncompressedPlaneConstraints plane[2];
};
static_assert(sizeof(HfiUncompressedPlaneActualConstraints2) == 40,
              "hfi_uncompressed_plane_actual_constraints_info (2 planes)");

struct HfiInterlaceFormatSupported {
  UINT32 buffer_type;
  UINT32 format;
};
static_assert(sizeof(HfiInterlaceFormatSupported) == 8, "hfi_interlace_format_supported");

struct HfiIntraRefresh {
  UINT32 mode;
  UINT32 mbs;
};
static_assert(sizeof(HfiIntraRefresh) == 8, "hfi_intra_refresh");

// vidc_hfi_helper.h:764-767  SYS image version reply payload:
// [u32 string_size][char str_image_version[]].  hfi_response_handler.c:1131-1148
// requires at least 128 bytes of string after the property id.
constexpr UINT32 kImageVersionStringSize = 128u;

// ===========================================================================
// 13. Shared status codes
//
// These live here rather than in one of the implementations because both the
// packet layer and the queue layer return them; the queue layer adds a few of its
// own in Iris2HfiQueue.h.  Encoders return a byte count (>= 0) or one of these
// negative values.
// ===========================================================================

// Success.
constexpr INT32 kHfiOk = 0;
// A pointer argument was null, or a count/size argument was zero or absurd.
constexpr INT32 kHfiErrInvalid = -1;
// The caller's buffer cannot hold the packet / the response.
constexpr INT32 kHfiErrNoSpace = -2;
// The packet type / property / flush type is not part of this protocol revision.
constexpr INT32 kHfiErrUnsupported = -3;
// The wire `size` word contradicts the buffer length, or a field is inconsistent.
constexpr INT32 kHfiErrBadPacket = -4;
// The buffer ends before a field the packet claims to carry.
constexpr INT32 kHfiErrTruncated = -5;
// A field value is out of the range the protocol allows.
constexpr INT32 kHfiErrBadValue = -6;

}  // namespace iris2

#endif  // UNIXNU_VIDEO_IRIS2HFITYPES_H
