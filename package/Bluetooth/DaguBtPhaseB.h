/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 Bluetooth Phase B core for dagu (Xiaomi Pad 5 Pro 12.4) -- the pure half.
 *
 * Phase A proved the wire (QCA6390 ROM answers EDL_PATCH_VER_REQ, HCI_Reset completes). Phase B
 * proves that the firmware running on the controller is *ours*: switch SE6 and the module to
 * 3.2 Mbit/s, stream htbtfw20.tlv and htnv20.bin into the controller's RAM through
 * EDL_PATCH_TLV_REQ, then check that `HCI_Read_Local_Version_Information` changed and that a
 * passive BLE scan sees real advertising reports.
 *
 * Like DaguBtCore.h, everything here is a pure transformation: no IOKit, no XNU, no libc, no
 * allocation, no global state. That is what lets package/Bluetooth/tests pin every frame, every
 * file offset, every refusal and the whole SHA-256 against the real blobs on a host with no
 * device attached. DaguBtProbe.cpp keeps the register writes, the polling and the logging.
 *
 * The five facts this header encodes, each with its source:
 *
 *   1. Baud rate -> SE sampling clock -> RCG row. The UART samples at 16x
 *      (CONFIG_SERIAL_MSM_GENI_HALF_SAMPLING, dagu_user_defconfig:373), so 3.2 Mbit/s needs
 *      51.2 MHz and the row is GPLL0_OUT_EVEN (300 MHz) * 64 / 375 with divider 1
 *      (refs/.../j716f/Sm8250GeniUart.c:25,61-88 -- the only live-backed source; kona's S6 FTBL
 *      does not even carry 51.2 MHz, which is why we program the RCG ourselves).
 *   2. The rate switch is QCA vendor command 0xFC48 with one parameter byte, the index of the
 *      rate in enum qca_bardrate (btqca.h:43-65): 115200 = 0x00, 3000000 = 0x0E, 4000000 = 0x0F,
 *      3200000 = 0x11. Hardware flow control must be off while the switch is in flight
 *      (hci_qca.c:969-974) and the controller answers at the *new* rate.
 *   3. The TLV download is EDL_PATCH_TLV_REQ (0xFC00, sub-command 0x1E): 243 payload bytes per
 *      segment, a 2-byte segment header, so 245 parameter bytes (btqca.h:27, btqca.c:220-231).
 *      `download_mode` lives at file offset 14 (4-byte type_len + total_size 4 + data_length 4 +
 *      format_version 1 + signature 1, btqca.h:103-115) and decides whether intermediate segments
 *      are acked; the *last* segment always is (btqca.c:293-295).
 *   4. The NVM blob is a tag list `{tag_id u16, tag_len u16, rsv1 u32, rsv2 u32, data[]}`. Tag 17
 *      is the HCI block whose byte +1 carries the baud code the controller uses after the patch
 *      (the j716f board header's `data[dataOff + 1]`, J716fWcnBoard.h:337 -- upstream btqca.c:190
 *      writes +2 instead; both candidates are recorded so `bt.status` can show which one ran) and
 *      tag 27 is DeepSleep bit 0. Our copy clears IBS (bit 7 of tag 17 data[0]) and DeepSleep (bit
 *      0 of tag 27 data[0]), like j716f's Phase B, because this stage only needs one scan and the
 *      IBS wake handshake would inject 0xFD/0xFC bytes into the event stream.
 *   5. Everything after the download: 0xFC17/0x14/0x00 (quiet the SoC ACL debug log), HCI_Reset,
 *      then Read_Local_Version (13), Read_BD_ADDR, the two event masks and a passive LE scan. The
 *      version tuple *after* the patch must differ from the ROM's -- the judgement is "changed",
 *      not "equals some constant", because this machine has no reference firmware to compare to
 *      (phase-b-design.md §2.2).
 *
 * Language: C++11 and later, no exceptions, no RTTI, no floating point -- the same constraints as
 * DaguBtCore.h so the probe TU builds under the kernel's -mgeneral-regs-only flags.
 */
#ifndef DAGU_BT_PHASE_B_H
#define DAGU_BT_PHASE_B_H

#include "types.h"

/* DaguBtRcgImage, the H4 frame shape, the Command Complete parser and the QCA version decoder all
 * live in the Phase A core; Phase B is strictly downstream of it. */
#include "DaguBtCore.h"

/* ---------------------------------------------------------------------------------------------
 * 1. Rates: the row the RCG has to produce and the code 0xFC48 carries.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_RATE_115200  115200u
#define DAGU_BT_RATE_3000000 3000000u
#define DAGU_BT_RATE_3200000 3200000u
#define DAGU_BT_RATE_4000000 4000000u

/* enum qca_bardrate order (btqca.h:43-65), which is what 0xFC48's parameter byte is. */
#define DAGU_BT_RATE_CODE_115200  0x00u
#define DAGU_BT_RATE_CODE_3000000 0x0Eu
#define DAGU_BT_RATE_CODE_4000000 0x0Fu
#define DAGU_BT_RATE_CODE_3200000 0x11u
#define DAGU_BT_RATE_CODE_INVALID 0xFFu

#define DAGU_BT_RATE_ROW_COUNT 4u

/* One FTBL-equivalent row: the baud, the SE sampling clock it needs, the RCG divider field and
 * the M/N ratio that produces that clock from GPLL0_OUT_EVEN (300 MHz). `code` is the byte 0xFC48
 * takes. */
struct DaguBtRateRow {
    UINT32 baud;
    UINT32 serHz;
    UINT32 div;
    UINT32 m;
    UINT32 n;
    UINT8  code;
};

/* The row for a baud, or false for any rate this probe does not have a verified row for. Indexing
 * is done with a switch instead of a file-scope table so this header adds no object to .bss. */
static inline BOOL daguBtRateRowFor(UINT32 baud, DaguBtRateRow *row)
{
    if (row == nullptr) {
        return false;
    }

    DaguBtRateRow found;
    found.baud = baud;
    found.div = 1u;

    switch (baud) {
    case DAGU_BT_RATE_115200:
        /* 300 MHz * 384 / 15625 = 7.3728 MHz = 115200 * 16 * 4 (the Phase A row). */
        found.serHz = DAGU_BT_RCG_TARGET_HZ;
        found.m = DAGU_BT_RCG_TARGET_M;
        found.n = DAGU_BT_RCG_TARGET_N;
        found.code = DAGU_BT_RATE_CODE_115200;
        break;
    case DAGU_BT_RATE_3000000:
        /* 300 MHz * 4 / 25 = 48 MHz = 3 000 000 * 16 * 1. This row *is* in kona's S6 FTBL
         * (gcc-kona.c:596), so it is the lower-risk fallback when 51.2 MHz does not take. */
        found.serHz = 48000000u;
        found.m = 4u;
        found.n = 25u;
        found.code = DAGU_BT_RATE_CODE_3000000;
        break;
    case DAGU_BT_RATE_3200000:
        /* 300 MHz * 64 / 375 = 51.2 MHz = 3 200 000 * 16 * 1 (Sm8250GeniUart.c:25). Not in the
         * FTBL: the kernel's clk framework could never select it, which is exactly why we write
         * the RCG ourselves instead of going through clk_set_rate(). */
        found.serHz = 51200000u;
        found.m = 64u;
        found.n = 375u;
        found.code = DAGU_BT_RATE_CODE_3200000;
        break;
    case DAGU_BT_RATE_4000000:
        /* 300 MHz * 16 / 75 = 64 MHz (gcc-kona.c:598). Kept for completeness; never chosen. */
        found.serHz = 64000000u;
        found.m = 16u;
        found.n = 75u;
        found.code = DAGU_BT_RATE_CODE_4000000;
        break;
    default:
        return false;
    }

    *row = found;
    return true;
}

/* The row at an index 0..DAGU_BT_RATE_ROW_COUNT-1, in ascending baud order, so the host test can
 * sweep the whole table without repeating the four constants. */
static inline BOOL daguBtRateRowAt(UINT32 index, DaguBtRateRow *row)
{
    switch (index) {
    case 0: return daguBtRateRowFor(DAGU_BT_RATE_115200, row);
    case 1: return daguBtRateRowFor(DAGU_BT_RATE_3000000, row);
    case 2: return daguBtRateRowFor(DAGU_BT_RATE_3200000, row);
    case 3: return daguBtRateRowFor(DAGU_BT_RATE_4000000, row);
    default: return false;
    }
}

/* The byte 0xFC48 takes for a baud (DAGU_BT_RATE_CODE_INVALID when there is no row). */
static inline UINT8 daguBtRateCode(UINT32 baud)
{
    DaguBtRateRow row;
    return daguBtRateRowFor(baud, &row) ? row.code : DAGU_BT_RATE_CODE_INVALID;
}

/* CFG_RCGR/M/N/D for a baud, in the same encoding daguBtRcg*Word() produces for Phase A:
 * divider field, GPLL0_OUT_EVEN as source, dual-edge MND, HW_CLK_CTRL_MODE set. Returns false for
 * a baud with no row (the caller then leaves the clock alone). */
static inline BOOL daguBtRcgImageForBaud(UINT32 baud, DaguBtRcgImage *image)
{
    if (image == nullptr) {
        return false;
    }
    DaguBtRateRow row;
    if (!daguBtRateRowFor(baud, &row)) {
        return false;
    }

    DaguBtRcgImage wanted;
    wanted.cfg = (row.div & DAGU_BT_RCG_CFG_DIV_MASK) |
                 ((DAGU_BT_RCG_SRC_GPLL0_EVEN & DAGU_BT_RCG_CFG_SRC_SEL_MASK)
                  << DAGU_BT_RCG_CFG_SRC_SEL_SHIFT) |
                 DAGU_BT_RCG_CFG_MODE_DUAL_EDGE | DAGU_BT_RCG_CFG_HW_CLK_CTRL;
    wanted.m = daguBtRcgMWord(row.m);
    wanted.n = daguBtRcgNWord(row.m, row.n);
    wanted.d = daguBtRcgDWord(row.n);
    *image = wanted;
    return true;
}

/* The baud a rate row implies for a serial sampling clock. Used by `bt.status` to show the rate
 * the hardware really runs instead of the one we asked for. */
static inline UINT32 daguBtRateForSerHz(UINT32 serHz)
{
    for (UINT32 i = 0u; i < DAGU_BT_RATE_ROW_COUNT; i++) {
        DaguBtRateRow row;
        if (daguBtRateRowAt(i, &row) && row.serHz == serHz) {
            return row.baud;
        }
    }
    return 0u;
}

/* ---------------------------------------------------------------------------------------------
 * 2. The rate switch: 0xFC48 plus the flow-control rule around it.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_HCI_OP_QCA_SET_BAUD 0xFC48u
#define DAGU_BT_QCA_SET_BAUD_FRAME_LEN 5u /* 01 48 fc 01 <code> */

/* The frame the controller takes to change its UART rate: H4 command, opcode 0xFC48, one
 * parameter, the enum qca_bardrate index. The host must have flow control off when this goes out
 * and must not wait for the Command Complete at the old rate -- the answer arrives at the new one
 * (hci_qca.c:983-988). */
static inline UINTN daguBtBuildQcaSetBaud(UINT8 *out, UINTN capacity, UINT8 rateCode)
{
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_QCA_SET_BAUD, &rateCode, 1u);
}

/* TX_TRANS_CFG bit 1 set means "ignore CTS": that is flow control *off*. The rate switch needs it
 * off (hci_qca.c:969-974) and the settled link needs it on, because a controller that stops
 * reading its UART must be able to hold us off. */
static inline UINT32 daguBtFlowControlWord(UINT32 current, BOOL enabled)
{
    return enabled ? (current & ~DAGU_BT_UART_CTS_MASK) : (current | DAGU_BT_UART_CTS_MASK);
}

/* UART_MANUAL_RFR while flow control is off: RFR de-asserted for good (the reference's
 * uart6SetFlow(false), J716fWcnProbe.cpp:610-614 / J716F_GENI_RFR_OFF). With flow control on the
 * register goes back to 0 so the hardware owns RFR through RX_RFR_WATERMARK. */
#define DAGU_BT_UART_RFR_OFF 0x80000002u

static inline UINT32 daguBtManualRfrWord(BOOL enabled)
{
    return enabled ? 0u : DAGU_BT_UART_RFR_OFF;
}

/* ---------------------------------------------------------------------------------------------
 * 3. TLV: header, segmentation, acknowledgement.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_TLV_TYPE_PATCH 0x01u /* entry 1 of enum rome_tlv_type */
#define DAGU_BT_TLV_TYPE_NVM   0x02u /* entry 2 */
#define DAGU_BT_TLV_HDR_BYTES  4u    /* {le32 type_len: 8-bit type | 24-bit length} */
#define DAGU_BT_TLV_DOWNLOAD_MODE_AT 14u
#define DAGU_BT_TLV_PATCH_FIELDS_BYTES 24u /* total_size .. entry, the fields we decode */
#define DAGU_BT_TLV_NVM_TAG_HDR_BYTES 12u  /* tag_id, tag_len, rsv1, rsv2 */
#define DAGU_BT_TLV_PATCH_MIN_BYTES   (DAGU_BT_TLV_HDR_BYTES + DAGU_BT_TLV_PATCH_FIELDS_BYTES)
#define DAGU_BT_TLV_NVM_MIN_BYTES     (DAGU_BT_TLV_HDR_BYTES + DAGU_BT_TLV_NVM_TAG_HDR_BYTES)
#define DAGU_BT_TLV_SEGMENT_MAX       243u /* MAX_SIZE_PER_TLV_SEGMENT, btqca.h:27 */
#define DAGU_BT_TLV_CMD_PARAM_MAX     (DAGU_BT_TLV_SEGMENT_MAX + 2u) /* 0x1E + length byte */
#define DAGU_BT_TLV_SEGMENT_HDR       2u
#define DAGU_BT_QCA_SUBOP_EDL_TLV     0x1Eu /* EDL_PATCH_TLV_REQ_CMD, btqca.h:24 */
#define DAGU_BT_QCA_EDL_TLV_RES       0x04u /* EDL_TVL_DNLD_RES_EVT */

/* Buffer bounds the two blobs must satisfy before anything is downloaded (phase-b-design.md
 * stage 10, taken from the j716f build script's checks). A blob outside these bounds is not the
 * file we think it is, and streaming it into the controller's RAM would be worse than not
 * downloading at all. */
#define DAGU_BT_TLV_MIN_BLOB_BYTES 64u
#define DAGU_BT_TLV_MAX_BLOB_BYTES 0x80000u
#define DAGU_BT_NVM_MIN_BLOB_BYTES 32u
#define DAGU_BT_NVM_MAX_BLOB_BYTES 0x10000u

enum DaguBtTlvStatus : UINT32 {
    DAGU_BT_TLV_OK = 0,
    DAGU_BT_TLV_SHORT = 1,          /* fewer bytes than a TLV header */
    DAGU_BT_TLV_BAD_TYPE = 2,       /* first byte is not 0x01 (patch) / 0x02 (NVM) */
    DAGU_BT_TLV_BAD_LENGTH = 3,     /* the declared 24-bit length exceeds the buffer */
    DAGU_BT_TLV_BAD_HEADER = 4,     /* too short to hold the fields this type needs */
    DAGU_BT_TLV_BAD_MODE = 5,       /* download_mode is not one of the four enum values */
};

static inline const CHAR8 *daguBtTlvStatusName(UINT32 status)
{
    switch (status) {
    case DAGU_BT_TLV_OK: return "ok";
    case DAGU_BT_TLV_SHORT: return "short";
    case DAGU_BT_TLV_BAD_TYPE: return "bad-type";
    case DAGU_BT_TLV_BAD_LENGTH: return "bad-length";
    case DAGU_BT_TLV_BAD_HEADER: return "bad-header";
    case DAGU_BT_TLV_BAD_MODE: return "bad-mode";
    default: return "unknown";
    }
}

/* Decoded `struct tlv_type_hdr` + (for a patch) `struct tlv_type_patch` + (for NVM) the tag
 * header count. `declaredBytes` is 4 + the 24-bit length, i.e. what the file says it is. */
struct DaguBtTlvHeader {
    UINT32 typeLen;
    UINT8  type;
    UINT32 payloadBytes;
    UINT32 declaredBytes;
    UINT32 totalSize;
    UINT32 dataLength;
    UINT8  formatVersion;
    UINT8  signature;
    UINT8  downloadMode;
    UINT16 productId;
    UINT16 romBuild;
    UINT16 patchVersion;
    UINT32 entry;
};

/* Parse the 4-byte TLV header and, when `expectedType` is the patch type, the 20 decoded bytes
 * behind it. A buffer whose declared length runs past what was read is refused instead of being
 * trusted -- the segmenter would otherwise stream uninitialised memory into the controller. */
static inline DaguBtTlvStatus daguBtParseTlvHeader(const UINT8 *bytes, UINTN length,
                                                   UINT8 expectedType, DaguBtTlvHeader *header)
{
    if (header == nullptr) {
        return DAGU_BT_TLV_BAD_HEADER;
    }
    if (bytes == nullptr || length < DAGU_BT_TLV_HDR_BYTES) {
        return DAGU_BT_TLV_SHORT;
    }

    DaguBtTlvHeader parsed;
    parsed.typeLen = daguBtReadLe32(bytes);
    parsed.type = (UINT8)(parsed.typeLen & 0xffu);
    parsed.payloadBytes = (parsed.typeLen >> 8) & 0x00ffffffu;
    parsed.declaredBytes = parsed.payloadBytes + DAGU_BT_TLV_HDR_BYTES;
    parsed.totalSize = 0u;
    parsed.dataLength = 0u;
    parsed.formatVersion = 0u;
    parsed.signature = 0u;
    parsed.downloadMode = 0u;
    parsed.productId = 0u;
    parsed.romBuild = 0u;
    parsed.patchVersion = 0u;
    parsed.entry = 0u;

    if (expectedType != DAGU_BT_TLV_TYPE_PATCH && expectedType != DAGU_BT_TLV_TYPE_NVM) {
        return DAGU_BT_TLV_BAD_TYPE;
    }
    if (parsed.type != expectedType) {
        return DAGU_BT_TLV_BAD_TYPE;
    }
    if (parsed.declaredBytes > length) {
        return DAGU_BT_TLV_BAD_LENGTH;
    }

    if (expectedType == DAGU_BT_TLV_TYPE_PATCH) {
        if (length < DAGU_BT_TLV_PATCH_MIN_BYTES ||
            parsed.payloadBytes < DAGU_BT_TLV_PATCH_FIELDS_BYTES) {
            return DAGU_BT_TLV_BAD_HEADER;
        }
        parsed.totalSize = daguBtReadLe32(bytes + 4);
        parsed.dataLength = daguBtReadLe32(bytes + 8);
        /* format_version(1) signature(1) download_mode(1) reserved1(1): download_mode is at 14,
         * which is the offset the Linux struct layout puts it at and the offset every reference
         * reads (btqca.c:146, J716fWcnProbe.cpp:1126). */
        parsed.formatVersion = bytes[12];
        parsed.signature = bytes[13];
        parsed.downloadMode = bytes[DAGU_BT_TLV_DOWNLOAD_MODE_AT];
        parsed.productId = daguBtReadLe16(bytes + 16);
        parsed.romBuild = daguBtReadLe16(bytes + 18);
        parsed.patchVersion = daguBtReadLe16(bytes + 20);
        parsed.entry = daguBtReadLe32(bytes + 24);
        if (parsed.downloadMode > 3u) {
            /* enum rome_tlv_dnld_mode has four values; anything else would make the "wait for
             * the ack?" decision undefined, and an undefined decision either floods the RX FIFO
             * with unread events or loses the last segment's ack. */
            return DAGU_BT_TLV_BAD_MODE;
        }
    } else if (parsed.payloadBytes < DAGU_BT_TLV_NVM_TAG_HDR_BYTES) {
        return DAGU_BT_TLV_BAD_HEADER;
    }

    *header = parsed;
    return DAGU_BT_TLV_OK;
}

/* Does a blob satisfy the type/range checks of stage 10? Pure so the build script and the probe
 * apply the same rule. */
static inline BOOL daguBtFirmwareLooksValid(UINT8 type, const UINT8 *bytes, UINT32 length)
{
    if (bytes == nullptr || length == 0u) {
        return false;
    }
    if (type == DAGU_BT_TLV_TYPE_PATCH) {
        return length >= DAGU_BT_TLV_MIN_BLOB_BYTES && length <= DAGU_BT_TLV_MAX_BLOB_BYTES &&
               bytes[0] == DAGU_BT_TLV_TYPE_PATCH;
    }
    if (type == DAGU_BT_TLV_TYPE_NVM) {
        return length >= DAGU_BT_NVM_MIN_BLOB_BYTES && length <= DAGU_BT_NVM_MAX_BLOB_BYTES &&
               bytes[0] == DAGU_BT_TLV_TYPE_NVM;
    }
    return false;
}

/* Segment count for a download of `size` bytes: ceil(size / 243), and 0 for an empty blob. */
static inline UINT32 daguBtTlvSegmentCount(UINT32 size)
{
    return (size + DAGU_BT_TLV_SEGMENT_MAX - 1u) / DAGU_BT_TLV_SEGMENT_MAX;
}

/* Whether the ack of one segment must be read before the next is sent. The last segment is always
 * acked; before that, download_mode decides (btqca.c:227-229 skips the ack for VSE and VSE_CC,
 * btqca.c:293-295 overrides that for the last segment). The blobs on this board carry mode 3, so
 * only the last segment is acked -- 777 segments of TLV and 24 of NVM. */
static inline BOOL daguBtTlvSegmentAwaitsAck(UINT8 downloadMode, BOOL isLast)
{
    if (isLast) {
        return true;
    }
    /* ROME_SKIP_EVT_NONE(0) and ROME_SKIP_EVT_CC(2) are acked, VSE(1) and VSE_CC(3) are not. */
    return downloadMode == 0u || downloadMode == 2u;
}

/* Build one EDL_PATCH_TLV_REQ segment frame for `data[offset..offset+segLen)`. The caller passes
 * `size` so the function can clamp the last segment itself; `segLen` reports what it used. The
 * frame is 01 00 FC <2+seg> 1E <seg> <seg data>, i.e. 6 + seg bytes with at most 245 parameter
 * bytes -- one byte more and the parameter length field overflows. Returns 0 for a request no
 * segment can satisfy (null data, offset past the end, capacity too small). */
static inline UINTN daguBtTlvSegmentFrame(UINT8 *out, UINTN capacity, const UINT8 *data, UINT32 size,
                                          UINT32 offset, UINT32 *segLen)
{
    if (segLen != nullptr) {
        *segLen = 0u;
    }
    if (out == nullptr || data == nullptr || offset >= size) {
        return 0u;
    }
    if (capacity < DAGU_BT_HCI_CMD_HDR_LEN + DAGU_BT_TLV_SEGMENT_HDR) {
        return 0u;
    }

    UINT32 segment = size - offset;
    if (segment > DAGU_BT_TLV_SEGMENT_MAX) {
        segment = DAGU_BT_TLV_SEGMENT_MAX;
    }
    if (capacity < DAGU_BT_HCI_CMD_HDR_LEN + DAGU_BT_TLV_SEGMENT_HDR + (UINTN)segment) {
        return 0u;
    }

    out[0] = DAGU_BT_H4_COMMAND;
    out[1] = (UINT8)(DAGU_BT_HCI_OP_QCA_EDL_VER & 0xffu);
    out[2] = (UINT8)(DAGU_BT_HCI_OP_QCA_EDL_VER >> 8);
    out[3] = (UINT8)(DAGU_BT_TLV_SEGMENT_HDR + segment);
    out[4] = DAGU_BT_QCA_SUBOP_EDL_TLV;
    out[5] = (UINT8)segment;
    for (UINT32 i = 0u; i < segment; i++) {
        out[6u + i] = data[offset + i];
    }
    if (segLen != nullptr) {
        *segLen = segment;
    }
    return DAGU_BT_HCI_CMD_HDR_LEN + DAGU_BT_TLV_SEGMENT_HDR + (UINTN)segment;
}

/* The ack of one segment. The QCA part answers with a vendor event whose payload is
 * `edl_event_hdr{cresp, rtype} + tlv_seg_resp{result}`: 04 FF 03 00 04 00 is a good one
 * (cresp 0 = EDL_CMD_REQ_RES_EVT, rtype 4 = EDL_TVL_DNLD_RES_EVT, result 0). A Command Complete
 * for 0xFC00 carrying the echoed sub-command 0x1E is accepted too, because the ROM generation
 * answers TLV commands that way; there the status byte *is* the result. */
static inline DaguBtParseStatus daguBtParseTlvAck(const UINT8 *frame, UINTN length, UINT8 *result)
{
    if (frame == nullptr || length < DAGU_BT_HCI_EVT_HDR_LEN) {
        return DAGU_BT_PARSE_SHORT;
    }
    if (frame[0] != DAGU_BT_H4_EVENT) {
        return DAGU_BT_PARSE_NOT_EVENT;
    }
    const UINT32 paramLen = frame[2];
    if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen > length) {
        return DAGU_BT_PARSE_TRUNCATED;
    }

    if (frame[1] == DAGU_BT_HCI_EVT_VENDOR) {
        if (paramLen < 3u) {
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        if (frame[3] != DAGU_BT_QCA_EDL_CMD_RES) {
            return DAGU_BT_PARSE_STATUS;
        }
        if (frame[4] != DAGU_BT_QCA_EDL_TLV_RES) {
            return DAGU_BT_PARSE_WRONG_SUBOP;
        }
        if (result != nullptr) {
            *result = frame[5];
        }
        return (frame[5] == 0u) ? DAGU_BT_PARSE_OK : DAGU_BT_PARSE_STATUS;
    }

    if (frame[1] == DAGU_BT_HCI_EVT_COMMAND_COMPLETE) {
        if (paramLen < DAGU_BT_HCI_CC_MIN_PARAMS) {
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        if (daguBtReadLe16(frame + 4) != DAGU_BT_HCI_OP_QCA_EDL_VER) {
            return DAGU_BT_PARSE_WRONG_OPCODE;
        }
        if (paramLen < 5u) {
            /* ncmd + opcode + status: no echoed sub-command means this is not a TLV ack at all. */
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        if (frame[7] != DAGU_BT_QCA_SUBOP_EDL_TLV) {
            return DAGU_BT_PARSE_WRONG_SUBOP;
        }
        const UINT8 status = frame[6];
        if (result != nullptr) {
            *result = status;
        }
        return (status == 0u) ? DAGU_BT_PARSE_OK : DAGU_BT_PARSE_STATUS;
    }

    return DAGU_BT_PARSE_WRONG_EVENT;
}

/* ---------------------------------------------------------------------------------------------
 * 4. NVM: the tag list and the three tags this stage patches.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_NVM_TAG_BD_ADDR    2u
#define DAGU_BT_NVM_TAG_HCI        17u
#define DAGU_BT_NVM_TAG_DEEP_SLEEP 27u

/* 4a. The BD_ADDR and its byte order, used by two writers: here (NVM tag 2, which survives the
 * HCI_Reset the patch ends with) and §4b (QCA 0xFC14, the runtime write the hand-off does).
 *
 * The address this board publishes (`dagu_bt_publish_identity()`, DaguBtSkCore.h §9.1) is in IEEE
 * display order -- `mac[0]` most significant, the first octet a person reads. The two writers do
 * **not** put it on the wire the same way, and that asymmetry is the v83 device finding:
 *
 *   NVM tag 2       little-endian (`ad 5a 00 00 00 00` on stock htnv20.bin reads as
 *                   00:00:00:00:5A:AD, i.e. the six bytes are LSB-first). daguBtBdAddrToWire()
 *                   reverses for this one; j716f writes the same reversal
 *                   (J716fWcnProbe.cpp:2179 `bdLe[i] = btSvcAddr[5 - i]`).
 *   QCA 0xFC14      MSB-first: the six parameter bytes are the display-order array verbatim.
 *                   j716f sends `gState.btSvcAddr` unreversed and says so
 *                   (J716fWcnProbe.cpp:2199 "QCA6390 0xFC14 (EDL_SET_BDADDR) expects MSB-first
 *                   order so HCI 0x1009 returns LSB-first"); phase-b-design.md §5.1 says the
 *                   same. Reversing here stored the mirror image, and v83 read it back exactly
 *                   so: write `53 5B 02 D3 28 A6` -> 0x1009 answered `A6 28 D3 02 5B 53` ->
 *                   `bd_addr=53:5B:02:D3:28:A6` against a published `mac=a6:28:d3:02:5b:53`.
 *   HCI 0x1009      little-endian (Core v5.2 Vol 4 Part E 7.4.6): the answer's six bytes are
 *                   LSB-first, which is why daguBtParseBdAddr() copies them through and
 *                   daguBtFormatBdAddr() walks them backwards for printing.
 *
 * So exactly one reversal exists (daguBtBdAddrToWire, tag 2 only) and one printer reversal
 * (daguBtFormatBdAddr). Nothing else may reverse: both writers take the display-order array and
 * decide for themselves, which is what the host test pins end to end. */
#define DAGU_BT_BD_ADDR_BYTES 6u

/* Display order (mac[0] = most significant) -> the little-endian order NVM tag 2 stores and HCI
 * 0x1009 answers. Used by exactly one writer (tag 2) and by nothing else: 0xFC14 takes the display
 * array verbatim (see §4b), and printing goes the other way through daguBtFormatBdAddr(). */
static inline VOID daguBtBdAddrToWire(const UINT8 mac[DAGU_BT_BD_ADDR_BYTES],
                                      UINT8 wire[DAGU_BT_BD_ADDR_BYTES])
{
    for (UINT32 i = 0u; i < (UINT32)DAGU_BT_BD_ADDR_BYTES; i++) {
        wire[i] = mac[DAGU_BT_BD_ADDR_BYTES - 1u - i];
    }
}

/* Little-endian six bytes (a 0x1009 answer, or tag 2 as stored) -> "AA:BB:CC:DD:EE:FF" in the order
 * a person reads it, i.e. wire[5] first. Uppercase and colon-separated because every console line
 * here is a value a reader compares against a phone's Settings screen.
 *
 * It lives in this header and not in DaguBtProbe.cpp so the host suite can close the byte-order loop
 * against the *real* printer instead of re-spelling the reversal in the test (the v83 bug was
 * exactly a second spelling of it). `capacity` counts the NUL: a buffer shorter than 18 gets "-" so
 * a railed line never prints half a MAC. */
#define DAGU_BT_BD_ADDR_TEXT_BYTES 18u

static inline VOID daguBtFormatBdAddr(CHAR8 *out, UINTN capacity, const UINT8 addr[6])
{
    if (out == nullptr || capacity < 2u) {
        return;
    }
    if (capacity < (UINTN)DAGU_BT_BD_ADDR_TEXT_BYTES || addr == nullptr) {
        out[0] = '-';
        out[1] = '\0';
        return;
    }
    const CHAR8 hex[] = "0123456789ABCDEF";
    UINTN at = 0u;
    for (UINT32 i = 0u; i < (UINT32)DAGU_BT_BD_ADDR_BYTES; i++) {
        const UINT8 byte = addr[DAGU_BT_BD_ADDR_BYTES - 1u - i];
        out[at++] = hex[(byte >> 4) & 0x0fu];
        out[at++] = hex[byte & 0x0fu];
        out[at++] = (i + 1u < (UINT32)DAGU_BT_BD_ADDR_BYTES) ? ':' : '\0';
    }
}

/* The two candidate byte offsets (within tag 17's data) for the baud code the controller should
 * use after the patch:
 *   1  j716f's live QCA6390 path, `data[dataOff + 1]` (J716fWcnBoard.h:337) -- the one we run;
 *   2  upstream btqca.c:190, `tlv_nvm->data[2]` -- kept as the documented one-line alternative if
 *      the link falls back to 115200 with a correct RCG readback (phase-b-design.md §5.2).
 * Both are exported so `bt.status` prints what each location holds and a run can tell "wrong
 * byte" from "controller ignored the byte". */
static inline UINT32 daguBtNvmBaudOffset(VOID)
{
    return 1u;
}

static inline UINT32 daguBtNvmBaudOffsetAlt(VOID)
{
    return 2u;
}

/* One NVM tag as found in the blob. */
struct DaguBtNvmTag {
    UINT16 id;
    UINT16 length;
    UINT32 dataOffset;
    UINT32 nextOffset; /* 0 = no further tag fits */
};

/* Walk the tag list. `offset` 0 means "start after the TLV header". Returns false when no tag
 * fits at `offset` (end of list, or a truncated one -- a truncated tag is refused rather than
 * partially trusted). */
static inline BOOL daguBtNvmTagAt(const UINT8 *bytes, UINTN length, UINT32 offset,
                                  DaguBtNvmTag *tag)
{
    if (bytes == nullptr || tag == nullptr || length < DAGU_BT_TLV_HDR_BYTES) {
        return false;
    }
    UINT32 at = (offset == 0u) ? DAGU_BT_TLV_HDR_BYTES : offset;
    /* Never walk past what the file declares, no matter how large the buffer is. */
    if (length >= DAGU_BT_TLV_HDR_BYTES) {
        const UINT32 declared = ((daguBtReadLe32(bytes) >> 8) & 0x00ffffffu) +
                                DAGU_BT_TLV_HDR_BYTES;
        if (declared < length) {
            length = declared;
        }
    }
    if (at + DAGU_BT_TLV_NVM_TAG_HDR_BYTES > length) {
        return false;
    }

    DaguBtNvmTag found;
    found.id = daguBtReadLe16(bytes + at);
    found.length = daguBtReadLe16(bytes + at + 2);
    found.dataOffset = at + DAGU_BT_TLV_NVM_TAG_HDR_BYTES;
    if (found.dataOffset + found.length > length) {
        return false;
    }
    const UINT32 next = found.dataOffset + found.length;
    found.nextOffset = (next + DAGU_BT_TLV_NVM_TAG_HDR_BYTES <= length) ? next : 0u;
    *tag = found;
    return true;
}

/* What the patch pass did. `patched` is the number of *enable/baud* tags it touched (2 on a stock
 * htnv20.bin -- tag 17 HCI and tag 27 DeepSleep); the offsets are file offsets so a log line can be
 * checked against the blob by hand. `wroteBdAddr` is separate on purpose: writing tag 2 is a value
 * replacement, not a bit flip, and it only happens when the caller passes a display-order address
 * (`bdAddrDisplay != nullptr`) and the blob actually carries a six-byte tag 2. */
struct DaguBtNvmPatch {
    UINT32 patched;
    UINT32 tagCount;
    UINT32 hciDataOffset;
    UINT32 sleepDataOffset;
    UINT32 bdAddrDataOffset;
    UINT8  baudAt1;
    UINT8  baudAt2;
    /* The two enable bytes as the blob *shipped* them, captured before the patch writes anything:
     * tag 17 data[0] bit 7 is IBS (btqca.c:188, J716fWcnBoard.h:335), tag 27 data[0] bit 0 is
     * DeepSleep (btqca.c:199, J716fWcnBoard.h:340). Stock htnv20.bin has 0x15 and 0x01, i.e. IBS
     * already off -- `bt.status` printing these is what makes the "is the NVM patch missing a bit?"
     * question answerable on the device instead of by argument. `sleepAt1` is recorded because
     * neither reference touches tag 27 data[1] (the blob ships 0x01 there): if a future blob differs
     * this shows it, and nothing here invents a meaning for the byte. */
    UINT8  hciFlags;
    UINT8  sleepAt0;
    UINT8  sleepAt1;
    /* Tag 2's data as the blob shipped it (`ad 5a 00 00 00 00` on stock htnv20.bin). Recorded even
     * when the pass overwrites it, so a log line shows both what was there and what replaced it. */
    UINT8  bdAddr[6];
    BOOL   wroteBdAddr;
};

/* Patch a *copy* of the NVM blob in place: tag 17 data[0] bit 7 (IBS) and data[+1] (baud code),
 * tag 27 data[0] bit 0 (DeepSleep), and -- when the caller has an address to publish -- tag 2, in
 * place, in wire order. `enableIbs`/`enableDeepSleep` are explicit because this stage runs both off
 * and Phase C will want both on; the baud code is the rate the link will be at when the controller
 * reboots into the patch (0x00 for the slow path).
 *
 * `bdAddrDisplay` is the address in IEEE display order, or nullptr to leave tag 2 alone. Writing it
 * here is what makes the address survive `HCI_Reset` (0xFC14 only changes the running controller;
 * a controller that reloads its NVM after the reset comes back as the Qualcomm default again --
 * which is exactly the address mismatch that breaks pairing, J716fWcnProbe.cpp:2174-2186 writes
 * tag 2 for the same reason). A blob whose tag 2 is not six bytes is left untouched and
 * `wroteBdAddr` stays false; the runtime 0xFC14 write in the hand-off is still there for it.
 *
 * Returns the number of enable/baud tags patched, and 0 on a malformed blob. */
static inline UINT32 daguBtPatchNvm(UINT8 *bytes, UINTN length, UINT8 baudCode, BOOL enableIbs,
                                    BOOL enableDeepSleep, DaguBtNvmPatch *out,
                                    const UINT8 *bdAddrDisplay = nullptr)
{
    DaguBtNvmPatch result;
    result.patched = 0u;
    result.tagCount = 0u;
    result.hciDataOffset = 0u;
    result.sleepDataOffset = 0u;
    result.bdAddrDataOffset = 0u;
    result.baudAt1 = 0u;
    result.baudAt2 = 0u;
    result.hciFlags = 0u;
    result.sleepAt0 = 0u;
    result.sleepAt1 = 0u;
    result.wroteBdAddr = false;
    for (UINT32 i = 0u; i < (UINT32)DAGU_BT_BD_ADDR_BYTES; i++) {
        result.bdAddr[i] = 0u;
    }
    if (out != nullptr) {
        *out = result;
    }
    if (bytes == nullptr || length < DAGU_BT_TLV_NVM_MIN_BYTES || bytes[0] != DAGU_BT_TLV_TYPE_NVM) {
        return 0u;
    }

    UINT32 offset = 0u;
    DaguBtNvmTag tag;
    while (daguBtNvmTagAt(bytes, length, offset, &tag)) {
        result.tagCount++;
        if (tag.id == DAGU_BT_NVM_TAG_HCI && tag.length >= 2u) {
            const UINT32 data = tag.dataOffset;
            result.hciFlags = bytes[data];
            if (enableIbs) {
                bytes[data] |= 0x80u;
            } else {
                bytes[data] &= (UINT8)~0x80u;
            }
            bytes[data + daguBtNvmBaudOffset()] = baudCode;
            result.hciDataOffset = data;
            result.baudAt1 = bytes[data + 1u];
            result.baudAt2 = bytes[data + 2u];
            result.patched++;
        } else if (tag.id == DAGU_BT_NVM_TAG_DEEP_SLEEP && tag.length >= 1u) {
            const UINT32 data = tag.dataOffset;
            result.sleepAt0 = bytes[data];
            if (tag.length >= 2u) {
                result.sleepAt1 = bytes[data + 1u];
            }
            if (enableDeepSleep) {
                bytes[data] |= 0x01u;
            } else {
                bytes[data] &= (UINT8)~0x01u;
            }
            result.sleepDataOffset = data;
            result.patched++;
        } else if (tag.id == DAGU_BT_NVM_TAG_BD_ADDR && tag.length == 6u) {
            const UINT32 data = tag.dataOffset;
            result.bdAddrDataOffset = data;
            for (UINT32 i = 0u; i < (UINT32)DAGU_BT_BD_ADDR_BYTES; i++) {
                result.bdAddr[i] = bytes[data + i];
            }
            if (bdAddrDisplay != nullptr) {
                /* In place, in wire order: the six bytes are already there, only their value moves
                 * (`ad 5a 00 00 00 00` -> the derived address, low byte first). */
                UINT8 wire[DAGU_BT_BD_ADDR_BYTES];
                daguBtBdAddrToWire(bdAddrDisplay, wire);
                for (UINT32 i = 0u; i < (UINT32)DAGU_BT_BD_ADDR_BYTES; i++) {
                    bytes[data + i] = wire[i];
                }
                result.wroteBdAddr = true;
            }
        }
        if (tag.nextOffset == 0u) {
            break;
        }
        offset = tag.nextOffset;
    }

    if (out != nullptr) {
        *out = result;
    }
    return result.patched;
}

/* ---------------------------------------------------------------------------------------------
 * 5. After the download: quiet the debug log, reset, and the three read-backs.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_HCI_OP_QCA_DEBUG_LOG      0xFC17u
#define DAGU_BT_HCI_OP_READ_LOCAL_VERSION 0x1001u
#define DAGU_BT_HCI_OP_READ_BD_ADDR       0x1009u
#define DAGU_BT_HCI_OP_SET_EVENT_MASK     0x0C01u
#define DAGU_BT_HCI_OP_LE_SET_EVENT_MASK  0x2001u
#define DAGU_BT_HCI_OP_LE_SET_SCAN_PARAMS 0x200Bu
#define DAGU_BT_HCI_OP_LE_SET_SCAN_ENABLE 0x200Cu

#define DAGU_BT_QCA_SUBOP_DEBUG_LOG 0x14u /* btqca.c's SoC ACL debug-log sub-command */
#define DAGU_BT_LOCAL_VERSION_FRAME_MIN 15u /* 3 header + ncmd + opcode(2) + status + 8 fields */
#define DAGU_BT_BD_ADDR_FRAME_LEN       13u /* 3 header + ncmd + opcode(2) + status + 6 */
#define DAGU_BT_EVENT_MASK_BYTES        8u
#define DAGU_BT_LE_EVENT_MASK_BYTES     8u
#define DAGU_BT_LE_SCAN_PARAM_BYTES     7u
#define DAGU_BT_LE_SCAN_ENABLE_BYTES    2u
#define DAGU_BT_LE_SCAN_INTERVAL        0x0030u /* 48 * 0.625 ms = 30 ms, interval == window */
#define DAGU_BT_LE_SCAN_WINDOW          0x0030u
#define DAGU_BT_MFG_QUALCOMM            29u /* Qualcomm Technologies International */
#define DAGU_BT_HCI_EVT_LE_META         0x3Eu
#define DAGU_BT_LE_SUBEVENT_ADV_REPORT  0x02u

/* The five fields `HCI_Read_Local_Version_Information` reports and Phase B compares across the
 * patch (phase-b-design.md §2.2): it is the *change* that proves the firmware took over. */
struct DaguBtLocalVersion {
    BOOL   valid;
    UINT8  status;
    UINT8  hciVersion;
    UINT16 hciRevision;
    UINT8  lmpVersion;
    UINT16 manufacturer;
    UINT16 lmpSubversion;
};

static inline VOID daguBtLocalVersionClear(DaguBtLocalVersion *version)
{
    version->valid = false;
    version->status = 0xffu;
    version->hciVersion = 0u;
    version->hciRevision = 0u;
    version->lmpVersion = 0u;
    version->manufacturer = 0u;
    version->lmpSubversion = 0u;
}

/* Command Complete for 0x1001: 04 0E 0C <ncmd> 01 10 <status> <hci_ver> <hci_rev:2> <lmp_ver>
 * <mfg:2> <lmp_subver:2>. Every boundary is checked, because a parser that reads [13] out of a
 * 12-byte frame would report a version that never arrived. */
static inline DaguBtParseStatus daguBtParseLocalVersion(const UINT8 *frame, UINTN length,
                                                        DaguBtLocalVersion *version)
{
    if (version == nullptr) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    daguBtLocalVersionClear(version);

    DaguBtHciEventView view;
    const DaguBtParseStatus parsed = daguBtParseCommandComplete(frame, length, &view);
    if (parsed != DAGU_BT_PARSE_OK) {
        return parsed;
    }
    if (view.opcode != DAGU_BT_HCI_OP_READ_LOCAL_VERSION) {
        return DAGU_BT_PARSE_WRONG_OPCODE;
    }
    version->status = view.status;
    if (view.status != 0u) {
        return DAGU_BT_PARSE_STATUS;
    }
    /* ncmd(1) + opcode(2) + status(1) + 8 version bytes = 12 parameters, i.e. 15 bytes in all. */
    if (view.paramLen < 12u || length < DAGU_BT_LOCAL_VERSION_FRAME_MIN) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }

    version->hciVersion = frame[7];
    version->hciRevision = daguBtReadLe16(frame + 8);
    version->lmpVersion = frame[10];
    version->manufacturer = daguBtReadLe16(frame + 11);
    version->lmpSubversion = daguBtReadLe16(frame + 13);
    version->valid = true;
    return DAGU_BT_PARSE_OK;
}

/* TRUE when the (hci_ver, hci_rev, lmp_ver, mfg, lmp_subver) tuple differs -- the "the patch is
 * live" judgement. Two invalid tuples are not a change, and neither is one valid against one
 * invalid; the caller reports those as "cannot prove" instead of as success. */
static inline BOOL daguBtLocalVersionChanged(const DaguBtLocalVersion &before,
                                             const DaguBtLocalVersion &after)
{
    if (!before.valid || !after.valid) {
        return false;
    }
    return before.hciVersion != after.hciVersion || before.hciRevision != after.hciRevision ||
           before.lmpVersion != after.lmpVersion ||
           before.manufacturer != after.manufacturer ||
           before.lmpSubversion != after.lmpSubversion;
}

/* Command Complete for 0x1009: 04 0E 0A <ncmd> 09 10 <status> <bd_addr[6]>, address least
 * significant byte first on the wire (i.e. the printed MAC is the reverse of these six bytes). */
static inline DaguBtParseStatus daguBtParseBdAddr(const UINT8 *frame, UINTN length, UINT8 addr[6])
{
    if (addr == nullptr) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    DaguBtHciEventView view;
    const DaguBtParseStatus parsed = daguBtParseCommandComplete(frame, length, &view);
    if (parsed != DAGU_BT_PARSE_OK) {
        return parsed;
    }
    if (view.opcode != DAGU_BT_HCI_OP_READ_BD_ADDR) {
        return DAGU_BT_PARSE_WRONG_OPCODE;
    }
    if (view.status != 0u) {
        return DAGU_BT_PARSE_STATUS;
    }
    if (view.paramLen < 10u || length < DAGU_BT_BD_ADDR_FRAME_LEN) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    for (UINT32 i = 0u; i < 6u; i++) {
        addr[i] = frame[7u + i];
    }
    return DAGU_BT_PARSE_OK;
}

/* 0xFC17 with sub-command 0x14 and one argument: "turn the SoC ACL debug log off". This is
 * optional in the sequence -- a controller that refuses it still runs the patch -- so the caller
 * logs the status and moves on (btqca.c's QCA_DEBUG_LOG path). */
static inline UINTN daguBtBuildQcaDebugLogOff(UINT8 *out, UINTN capacity)
{
    const UINT8 params[2] = {DAGU_BT_QCA_SUBOP_DEBUG_LOG, 0x00u};
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_QCA_DEBUG_LOG, params, 2u);
}

/* 04 0C 01 09 10 00 <addr 6> */
static inline UINTN daguBtBuildReadBdAddr(UINT8 *out, UINTN capacity)
{
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_READ_BD_ADDR, nullptr, 0u);
}

/* ---------------------------------------------------------------------------------------------
 * 4b. Writing the BD_ADDR back (QCA vendor 0xFC14), so `Read_BD_ADDR` agrees with the address the
 * device tree and IORegistry publish.
 *
 * After a ROM patch the controller carries whatever address its NVM image had -- on this part a
 * Qualcomm default that has nothing to do with this board -- while `bluetoothd` enumerates the
 * address this package publishes (`dagu_bt_publish_identity()`, DaguBtSkCore.h §9.1) from
 * `/chosen` + the DT node + the `bluetooth` IOService. Two different addresses is not cosmetic:
 * the stack opens the mouth and then asks the controller who it is, and a controller that answers
 * with somebody else's BD_ADDR is not the device userland just showed.
 *
 * Byte order is the whole reason §4a exists, and this command is the *other* direction from the NVM
 * writer: 0xFC14 takes the six address bytes **most significant first**, i.e. the published
 * display-order array verbatim, and the controller then answers 0x1009 in its own little-endian
 * order (daguBtParseBdAddr copies those through, daguBtFormatBdAddr reverses them for printing, so
 * the two lines that disagreed on v83 now agree byte for byte). j716f sends exactly this and its
 * comment is the source (J716fWcnProbe.cpp:2199); reverse the array here and the controller stores
 * the mirror image -- which is what v83 logged: `[bt sk] mac=a6:28:d3:02:5b:53` against
 * `[bt] bd_addr=53:5B:02:D3:28:A6`, every byte reversed.
 *
 * So this builder does *not* call daguBtBdAddrToWire(): tag 2 is little-endian (§4a), this vendor
 * command is not, and one reversal shared by both would necessarily be wrong for one of them.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_HCI_OP_QCA_WRITE_BD_ADDR 0xFC14u
#define DAGU_BT_QCA_BD_ADDR_FRAME_LEN    10u /* 01 14 fc 06 + the six address bytes */

/* 01 14 FC 06 <mac[0] mac[1] mac[2] mac[3] mac[4] mac[5]>; 0 when the buffer is too small. The six
 * parameter bytes are the display-order array as published -- MSB first, the one writer that does
 * not reverse (§4b). */
static inline UINTN daguBtBuildQcaWriteBdAddr(UINT8 *out, UINTN capacity,
                                              const UINT8 mac[DAGU_BT_BD_ADDR_BYTES])
{
    if (mac == nullptr) {
        return 0u;
    }
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_QCA_WRITE_BD_ADDR, mac,
                              (UINT8)DAGU_BT_BD_ADDR_BYTES);
}

/* 01 01 0C 08 FF FF FF FF FF FF FF 3F: bit 5 (Command Complete) and bit 6/7 left clear.
 * Without bit 5 no Command Complete is delivered -- including this command's own. */
static inline UINTN daguBtBuildSetEventMask(UINT8 *out, UINTN capacity)
{
    const UINT8 mask[DAGU_BT_EVENT_MASK_BYTES] = {0xffu, 0xffu, 0xffu, 0xffu,
                                                 0xffu, 0xffu, 0xffu, 0x3fu};
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_SET_EVENT_MASK, mask,
                              DAGU_BT_EVENT_MASK_BYTES);
}

/* 01 01 20 08 FF 07 00 00 00 00 00 00: bit 1 is the LE Meta event, without which no advertising
 * report is ever delivered no matter what the scan is doing. */
static inline UINTN daguBtBuildLeSetEventMask(UINT8 *out, UINTN capacity)
{
    const UINT8 mask[DAGU_BT_LE_EVENT_MASK_BYTES] = {0xffu, 0x07u, 0x00u, 0x00u,
                                                    0x00u, 0x00u, 0x00u, 0x00u};
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_LE_SET_EVENT_MASK, mask,
                              DAGU_BT_LE_EVENT_MASK_BYTES);
}

/* 01 0B 20 07 00 30 00 30 00 00 00: passive scan (type 0), interval == window == 48, public
 * address, no filter. Passive on purpose: an active scan would emit SCAN_REQ and turn a receive
 * test into an RF compliance question. */
static inline UINTN daguBtBuildLeSetScanParams(UINT8 *out, UINTN capacity)
{
    const UINT8 params[DAGU_BT_LE_SCAN_PARAM_BYTES] = {
        0x00u,
        (UINT8)(DAGU_BT_LE_SCAN_INTERVAL & 0xffu),
        (UINT8)(DAGU_BT_LE_SCAN_INTERVAL >> 8),
        (UINT8)(DAGU_BT_LE_SCAN_WINDOW & 0xffu),
        (UINT8)(DAGU_BT_LE_SCAN_WINDOW >> 8),
        0x00u, /* own address type: public */
        0x00u, /* filter policy: accept everything */
    };
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_LE_SET_SCAN_PARAMS, params,
                              DAGU_BT_LE_SCAN_PARAM_BYTES);
}

/* 01 0C 20 02 01 00 (enable, no filter duplicates) or ... 00 00 (disable). */
static inline UINTN daguBtBuildLeSetScanEnable(UINT8 *out, UINTN capacity, BOOL enable)
{
    const UINT8 params[DAGU_BT_LE_SCAN_ENABLE_BYTES] = {(UINT8)(enable ? 1u : 0u), 0x00u};
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_LE_SET_SCAN_ENABLE, params,
                              DAGU_BT_LE_SCAN_ENABLE_BYTES);
}

/* ---------------------------------------------------------------------------------------------
 * 6. LE Advertising Report: one report out of the LE Meta event, and the de-duplicating table.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_LE_ADV_SLOTS     8u
#define DAGU_BT_LE_ADV_NAME_MAX  25u
#define DAGU_BT_LE_ADV_FRAME_MIN 15u

/* The receive window stage 17 keeps open. Three seconds is long enough that a silent window means
 * a real RF/rail problem rather than bad luck -- a phone in an office sees tens of advertisements
 * in that time -- and short enough that `bt.phaseb` stays a console command, not a minute-long
 * boot step. */
#define DAGU_BT_SCAN_MS 3000u

struct DaguBtLeAdv {
    BOOL   valid;
    UINT8  eventType;
    UINT8  addrType;
    UINT8  addr[6]; /* as the report carries it: least significant byte first */
    INT8   rssi;    /* signed dBm, as the report carries it */
    UINT8  dataLength;
    CHAR8  name[DAGU_BT_LE_ADV_NAME_MAX];
};

/* 04 3E <plen> 02 <num_reports> <evt_type> <addr_type> <addr:6> <data_len> <data...> <rssi>.
 * Only the first report of a multi-report event is decoded: this stage's job is "did real RF show
 * up", and one report answers it. The data length is bounds-checked before the RSSI byte at
 * 14 + data_len is read, which is the only byte that can fall outside the frame. */
static inline DaguBtParseStatus daguBtParseLeAdv(const UINT8 *frame, UINTN length,
                                                 DaguBtLeAdv *adv)
{
    if (adv == nullptr) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    adv->valid = false;
    adv->eventType = 0u;
    adv->addrType = 0u;
    for (UINT32 i = 0u; i < 6u; i++) {
        adv->addr[i] = 0u;
    }
    adv->rssi = 0;
    adv->dataLength = 0u;
    adv->name[0] = '\0';

    if (frame == nullptr || length < DAGU_BT_HCI_EVT_HDR_LEN) {
        return DAGU_BT_PARSE_SHORT;
    }
    if (frame[0] != DAGU_BT_H4_EVENT) {
        return DAGU_BT_PARSE_NOT_EVENT;
    }
    const UINT32 paramLen = frame[2];
    if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen > length) {
        return DAGU_BT_PARSE_TRUNCATED;
    }
    if (frame[1] != DAGU_BT_HCI_EVT_LE_META) {
        return DAGU_BT_PARSE_WRONG_EVENT;
    }
    if (paramLen < 12u) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    if (frame[3] != DAGU_BT_LE_SUBEVENT_ADV_REPORT) {
        return DAGU_BT_PARSE_WRONG_SUBOP;
    }
    if (frame[4] < 1u) {
        return DAGU_BT_PARSE_BAD_PAYLOAD; /* the event carries no report at all */
    }

    const UINT32 dataLength = frame[13];
    /* Parameters: subevent(1) num(1) evt_type(1) addr_type(1) addr(6) data_len(1) data(rssi
     * follows) = 12 + data_len, so the frame is 15 + data_len bytes at the very least. The RSSI
     * byte sits at 14 + data_len, which is exactly the byte a short frame would lose. */
    if (dataLength + DAGU_BT_LE_ADV_FRAME_MIN > length) {
        return DAGU_BT_PARSE_TRUNCATED;
    }

    adv->eventType = frame[5];
    adv->addrType = frame[6];
    for (UINT32 i = 0u; i < 6u; i++) {
        adv->addr[i] = frame[7u + i];
    }
    adv->dataLength = (UINT8)dataLength;
    adv->rssi = (INT8)frame[14u + dataLength];

    /* Walk the AD structures for a Complete (0x09) or Shortened (0x08) Local Name. A complete
     * name always wins: it is stored when found and stops the walk. Non-printable bytes become
     * '?', so a console line can never carry a control character out of an advertisement. */
    UINT32 pos = 14u;
    const UINT32 end = 14u + dataLength;
    CHAR8 shortened[DAGU_BT_LE_ADV_NAME_MAX];
    shortened[0] = '\0';
    while (pos + 2u <= end) {
        const UINT32 fieldLength = frame[pos];
        if (fieldLength == 0u || pos + 1u + fieldLength > end) {
            break;
        }
        const UINT8 fieldType = frame[pos + 1u];
        if ((fieldType == 0x09u || fieldType == 0x08u) && fieldLength > 1u) {
            UINT32 chars = fieldLength - 1u;
            if (chars > DAGU_BT_LE_ADV_NAME_MAX - 1u) {
                chars = DAGU_BT_LE_ADV_NAME_MAX - 1u;
            }
            CHAR8 *target = (fieldType == 0x09u) ? adv->name : shortened;
            for (UINT32 k = 0u; k < chars; k++) {
                const UINT8 c = frame[pos + 2u + k];
                target[k] = (c >= 0x20u && c < 0x7fu) ? (CHAR8)c : '?';
            }
            target[chars] = '\0';
            if (fieldType == 0x09u) {
                break;
            }
        }
        pos += 1u + fieldLength;
    }
    if (adv->name[0] == '\0' && shortened[0] != '\0') {
        for (UINT32 i = 0u; i < DAGU_BT_LE_ADV_NAME_MAX; i++) {
            adv->name[i] = shortened[i];
            if (shortened[i] == '\0') {
                break;
            }
        }
    }

    adv->valid = true;
    return DAGU_BT_PARSE_OK;
}

/* The de-duplicated device list one scan fills. `reports` counts every valid advertisement
 * (duplicates included) and `count` the distinct addresses kept, so "the radio is alive" and
 * "here is who is around" are two separate numbers. */
struct DaguBtLeAdvTable {
    UINT32       reports;
    UINT32       count;
    UINT32       overflow;
    DaguBtLeAdv slots[DAGU_BT_LE_ADV_SLOTS];
};

static inline VOID daguBtLeAdvTableClear(DaguBtLeAdvTable *table)
{
    table->reports = 0u;
    table->count = 0u;
    table->overflow = 0u;
    for (UINT32 i = 0u; i < DAGU_BT_LE_ADV_SLOTS; i++) {
        table->slots[i].valid = false;
        table->slots[i].eventType = 0u;
        table->slots[i].addrType = 0u;
        for (UINT32 b = 0u; b < 6u; b++) {
            table->slots[i].addr[b] = 0u;
        }
        table->slots[i].rssi = 0;
        table->slots[i].dataLength = 0u;
        table->slots[i].name[0] = '\0';
    }
}

static inline BOOL daguBtLeAdvAddrEquals(const UINT8 *a, const UINT8 *b)
{
    for (UINT32 i = 0u; i < 6u; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

/* Fold one report into the table. Returns true only when a *new* address took a slot. A duplicate
 * refreshes the RSSI and fills in a name if the first report had none, which is why the caller
 * must keep calling this for every report instead of stopping at the first hit. */
static inline BOOL daguBtLeAdvAccept(DaguBtLeAdvTable *table, const DaguBtLeAdv &adv)
{
    if (table == nullptr || !adv.valid) {
        return false;
    }
    table->reports++;

    for (UINT32 i = 0u; i < table->count; i++) {
        if (daguBtLeAdvAddrEquals(table->slots[i].addr, adv.addr)) {
            table->slots[i].rssi = adv.rssi;
            if (table->slots[i].name[0] == '\0' && adv.name[0] != '\0') {
                for (UINT32 k = 0u; k < DAGU_BT_LE_ADV_NAME_MAX; k++) {
                    table->slots[i].name[k] = adv.name[k];
                    if (adv.name[k] == '\0') {
                        break;
                    }
                }
            }
            return false;
        }
    }

    if (table->count >= DAGU_BT_LE_ADV_SLOTS) {
        table->overflow++;
        return false;
    }
    table->slots[table->count] = adv;
    table->count++;
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * 7. Where Phase B can stop: one code per disease, so `bt.status` says which one.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtPhaseBOutcome : UINT32 {
    DAGU_BT_PHASEB_IDLE = 0,        /* never asked for on this boot (the default: nothing runs) */
    DAGU_BT_PHASEB_OK = 1,          /* patch live, version changed, BLE reports seen */
    DAGU_BT_PHASEB_NO_FIRMWARE = 2, /* blob absent, failed its range/type check or its sha256 */
    DAGU_BT_PHASEB_NO_PHASE_A = 3,  /* Phase A could not get the ROM to answer; nothing to patch */
    DAGU_BT_PHASEB_CLK_FAIL = 4,    /* the 3.2 Mbit/s RCG row did not program/latch */
    DAGU_BT_PHASEB_TX_FAIL = 5,     /* the sequencer never completed a command */
    DAGU_BT_PHASEB_RX_TIMEOUT = 6,  /* an ack/answer never came */
    DAGU_BT_PHASEB_BAD_EVENT = 7,   /* bytes came back and they frame/decode as something else */
    DAGU_BT_PHASEB_STATUS_NONZERO = 8, /* the controller answered with a non-zero status */
    DAGU_BT_PHASEB_BAUD_FELL_BACK = 9, /* switched, but the re-verify did not answer on 3.2M */
    DAGU_BT_PHASEB_TLV_FAIL = 10,   /* a TLV segment was refused or the blob is not a patch */
    DAGU_BT_PHASEB_NVM_FAIL = 11,   /* the NVM blob/tag list or one of its segments failed */
    DAGU_BT_PHASEB_FW_NOT_LIVE = 12,/* downloaded and reset, but the version tuple did not move */
    DAGU_BT_PHASEB_SCAN_FAIL = 13,  /* scan setup/enable refused */
    DAGU_BT_PHASEB_BUSY = 14,       /* another run holds the probe */
    DAGU_BT_PHASEB_OUTCOME_MAX = 14
};

static inline const CHAR8 *daguBtPhaseBOutcomeName(UINT32 outcome)
{
    switch (outcome) {
    case DAGU_BT_PHASEB_IDLE: return "idle";
    case DAGU_BT_PHASEB_OK: return "ok";
    case DAGU_BT_PHASEB_NO_FIRMWARE: return "no-firmware";
    case DAGU_BT_PHASEB_NO_PHASE_A: return "no-phase-a";
    case DAGU_BT_PHASEB_CLK_FAIL: return "clk-fail";
    case DAGU_BT_PHASEB_TX_FAIL: return "tx-fail";
    case DAGU_BT_PHASEB_RX_TIMEOUT: return "rx-timeout";
    case DAGU_BT_PHASEB_BAD_EVENT: return "bad-event";
    case DAGU_BT_PHASEB_STATUS_NONZERO: return "status-nonzero";
    case DAGU_BT_PHASEB_BAUD_FELL_BACK: return "baud-fell-back";
    case DAGU_BT_PHASEB_TLV_FAIL: return "tlv-fail";
    case DAGU_BT_PHASEB_NVM_FAIL: return "nvm-fail";
    case DAGU_BT_PHASEB_FW_NOT_LIVE: return "fw-not-live";
    case DAGU_BT_PHASEB_SCAN_FAIL: return "scan-fail";
    case DAGU_BT_PHASEB_BUSY: return "busy";
    default: return "unknown";
    }
}

/* Phase B continues Phase A's stage numbering (10..17) so one `stage=` column describes a whole
 * boot's bring-up instead of restarting at 1 halfway through. */
#define DAGU_BT_PHASEB_STAGE_FIRMWARE 10u
#define DAGU_BT_PHASEB_STAGE_SWITCH   11u
#define DAGU_BT_PHASEB_STAGE_VERIFY   12u
#define DAGU_BT_PHASEB_STAGE_TLV      13u
#define DAGU_BT_PHASEB_STAGE_NVM      14u
#define DAGU_BT_PHASEB_STAGE_RESET    15u
#define DAGU_BT_PHASEB_STAGE_VERSION  16u
#define DAGU_BT_PHASEB_STAGE_SCAN     17u

static inline const CHAR8 *daguBtPhaseBStageName(UINT32 stage)
{
    switch (stage) {
    case DAGU_BT_PHASEB_STAGE_FIRMWARE: return "firmware";
    case DAGU_BT_PHASEB_STAGE_SWITCH: return "switch";
    case DAGU_BT_PHASEB_STAGE_VERIFY: return "verify";
    case DAGU_BT_PHASEB_STAGE_TLV: return "tlv";
    case DAGU_BT_PHASEB_STAGE_NVM: return "nvm";
    case DAGU_BT_PHASEB_STAGE_RESET: return "reset";
    case DAGU_BT_PHASEB_STAGE_VERSION: return "version";
    case DAGU_BT_PHASEB_STAGE_SCAN: return "scan";
    default: return "none";
    }
}

/* ---------------------------------------------------------------------------------------------
 * 8. `bt.phaseb [slow]`: two rates, resolved by exact word so a typo can never silently pick the
 *    115200 stop-loss path (or, worse, the fast path) instead of what the reader meant.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtPhaseBArg : UINT32 {
    DAGU_BT_PHASEB_ARG_FAST = 0, /* `bt.phaseb`      -- 3.2 Mbit/s main path */
    DAGU_BT_PHASEB_ARG_SLOW = 1, /* `bt.phaseb slow` -- stay at 115200 for the download */
};

static inline UINT32 daguBtPhaseBArg(const CHAR8 *rest)
{
    if (rest == nullptr) {
        return DAGU_BT_PHASEB_ARG_FAST;
    }
    UINTN at = 0u;
    while (rest[at] == ' ' || rest[at] == '\t') {
        at++;
    }
    const CHAR8 *token = rest + at;
    UINTN length = 0u;
    while (token[length] != '\0' && token[length] != ' ' && token[length] != '\t' &&
           token[length] != '\r' && token[length] != '\n') {
        length++;
    }
    return daguBtTokenIs(token, length, "slow") ? DAGU_BT_PHASEB_ARG_SLOW
                                               : DAGU_BT_PHASEB_ARG_FAST;
}

/* The rate a run should end up at, and the rate code the NVM blob gets. The NVM byte is the rate
 * the *link* runs at when the patch takes over, so the slow path must write 0x00: leaving 0x11
 * there would make the controller come back at 3.2 Mbit/s against a 115200 UART. */
static inline UINT32 daguBtPhaseBRateForArg(UINT32 arg)
{
    return (arg == DAGU_BT_PHASEB_ARG_SLOW) ? DAGU_BT_RATE_115200 : DAGU_BT_RATE_3200000;
}

/* ---------------------------------------------------------------------------------------------
 * 9. SHA-256, so the blob in the build output can be proven to be the one whose digest is pinned
 *    in proprietary-files.txt before a byte of it goes into the controller's RAM.
 *
 *    A RAM patch is not persistent, so a wrong blob cannot brick the module -- but "accepted a
 *    patch that silently does not match the product/ROM" is the exact failure `fw-not-live`
 *    exists to report, and a digest check turns it into a build-time one. Zero allocation: the
 *    transform state is a local aggregate.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SHA256_BYTES 32u
#define DAGU_BT_SHA256_DIGEST_CHARS 64u
#define DAGU_BT_SHA256_BLOCK 64u

struct DaguBtSha256 {
    UINT32 state[8];
    UINT64 bitCount;
    UINT8  buffer[DAGU_BT_SHA256_BLOCK];
    UINT32 buffered;
};

static inline UINT32 daguBtSha256Ror(UINT32 value, UINT32 bits)
{
    return (value >> bits) | (value << (32u - bits));
}

static inline VOID daguBtSha256Block(DaguBtSha256 *ctx, const UINT8 block[DAGU_BT_SHA256_BLOCK])
{
    static const UINT32 k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

    UINT32 w[64];
    for (UINT32 i = 0u; i < 16u; i++) {
        w[i] = ((UINT32)block[i * 4u] << 24) | ((UINT32)block[i * 4u + 1u] << 16) |
               ((UINT32)block[i * 4u + 2u] << 8) | (UINT32)block[i * 4u + 3u];
    }
    for (UINT32 i = 16u; i < 64u; i++) {
        const UINT32 s0 = daguBtSha256Ror(w[i - 15u], 7u) ^ daguBtSha256Ror(w[i - 15u], 18u) ^
                          (w[i - 15u] >> 3);
        const UINT32 s1 = daguBtSha256Ror(w[i - 2u], 17u) ^ daguBtSha256Ror(w[i - 2u], 19u) ^
                          (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    UINT32 a = ctx->state[0];
    UINT32 b = ctx->state[1];
    UINT32 c = ctx->state[2];
    UINT32 d = ctx->state[3];
    UINT32 e = ctx->state[4];
    UINT32 f = ctx->state[5];
    UINT32 g = ctx->state[6];
    UINT32 h = ctx->state[7];

    for (UINT32 i = 0u; i < 64u; i++) {
        const UINT32 s1 = daguBtSha256Ror(e, 6u) ^ daguBtSha256Ror(e, 11u) ^
                          daguBtSha256Ror(e, 25u);
        const UINT32 ch = (e & f) ^ ((~e) & g);
        const UINT32 t1 = h + s1 + ch + k[i] + w[i];
        const UINT32 s0 = daguBtSha256Ror(a, 2u) ^ daguBtSha256Ror(a, 13u) ^
                          daguBtSha256Ror(a, 22u);
        const UINT32 maj = (a & b) ^ (a & c) ^ (b & c);
        const UINT32 t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static inline VOID daguBtSha256Init(DaguBtSha256 *ctx)
{
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitCount = 0u;
    ctx->buffered = 0u;
}

static inline VOID daguBtSha256Update(DaguBtSha256 *ctx, const UINT8 *bytes, UINTN length)
{
    if (bytes == nullptr) {
        return;
    }
    ctx->bitCount += (UINT64)length * 8u;
    for (UINTN i = 0u; i < length; i++) {
        ctx->buffer[ctx->buffered++] = bytes[i];
        if (ctx->buffered == DAGU_BT_SHA256_BLOCK) {
            daguBtSha256Block(ctx, ctx->buffer);
            ctx->buffered = 0u;
        }
    }
}

/* Append the 0x80 marker, pad to 56 mod 64 and write the 64-bit big-endian bit count. */
static inline VOID daguBtSha256Final(DaguBtSha256 *ctx, UINT8 out[DAGU_BT_SHA256_BYTES])
{
    const UINT64 bits = ctx->bitCount;
    UINT8 pad[DAGU_BT_SHA256_BLOCK + 8u];
    for (UINT32 i = 0u; i < sizeof(pad); i++) {
        pad[i] = 0u;
    }
    pad[0] = 0x80u;
    const UINT32 padLength = (ctx->buffered < 56u) ? (56u - ctx->buffered)
                                                   : (120u - ctx->buffered);

    /* The padding is fed through the normal path but the length must not grow the bit count --
     * so the counter is saved and restored around it. */
    const UINT64 saved = ctx->bitCount;
    daguBtSha256Update(ctx, pad, padLength);
    ctx->bitCount = saved;

    UINT8 lengthBytes[8];
    for (UINT32 i = 0u; i < 8u; i++) {
        lengthBytes[i] = (UINT8)(bits >> (56u - 8u * i));
    }
    daguBtSha256Update(ctx, lengthBytes, 8u);

    for (UINT32 i = 0u; i < 8u; i++) {
        out[i * 4u] = (UINT8)(ctx->state[i] >> 24);
        out[i * 4u + 1u] = (UINT8)(ctx->state[i] >> 16);
        out[i * 4u + 2u] = (UINT8)(ctx->state[i] >> 8);
        out[i * 4u + 3u] = (UINT8)ctx->state[i];
    }
}

static inline VOID daguBtSha256(const UINT8 *bytes, UINTN length,
                                UINT8 out[DAGU_BT_SHA256_BYTES])
{
    DaguBtSha256 ctx;
    daguBtSha256Init(&ctx);
    daguBtSha256Update(&ctx, bytes, length);
    daguBtSha256Final(&ctx, out);
}

/* Lower-case hex, so the runtime digest can be compared against the string the build script
 * pinned (`dagu_bt_tlv_firmware_sha`). Returns false when the buffer cannot hold 64 characters
 * and a terminator. */
static inline BOOL daguBtHexDigest(CHAR8 *out, UINTN capacity,
                                  const UINT8 digest[DAGU_BT_SHA256_BYTES])
{
    static const CHAR8 kHex[] = "0123456789abcdef";
    if (out == nullptr || capacity < DAGU_BT_SHA256_DIGEST_CHARS + 1u) {
        return false;
    }
    for (UINT32 i = 0u; i < DAGU_BT_SHA256_BYTES; i++) {
        out[i * 2u] = kHex[digest[i] >> 4];
        out[i * 2u + 1u] = kHex[digest[i] & 0x0fu];
    }
    out[DAGU_BT_SHA256_DIGEST_CHARS] = '\0';
    return true;
}

/* FALSE when either digest string is absent or differs. An empty pinned string (the no-firmware
 * stub) never matches, which is the point: a blob without a recorded digest must not be streamed. */
static inline BOOL daguBtDigestMatches(const CHAR8 *expected,
                                       const UINT8 digest[DAGU_BT_SHA256_BYTES])
{
    if (expected == nullptr || expected[0] == '\0' || digest == nullptr) {
        return false;
    }
    CHAR8 actual[DAGU_BT_SHA256_DIGEST_CHARS + 1u];
    if (!daguBtHexDigest(actual, sizeof(actual), digest)) {
        return false;
    }
    for (UINT32 i = 0u; i <= DAGU_BT_SHA256_DIGEST_CHARS; i++) {
        if (actual[i] != expected[i]) {
            return false;
        }
    }
    return true;
}

#endif /* DAGU_BT_PHASE_B_H */
