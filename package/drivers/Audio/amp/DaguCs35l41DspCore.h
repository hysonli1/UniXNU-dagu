/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cirrus Logic CS35L41 Halo DSP firmware/tuning/calibration core for dagu.
 *
 * This unit is pure C: no IOKit, no MMIO, no logging, no globals, no dynamic
 * allocation. It parses the verified on-disk firmware contracts:
 *   - CSFW pack header (wmfw + 4 tuning bins + 4 calibration records)
 *   - WMFW v3 Halo firmware (regions, XM 24-bit packing, Halo ID/algorithm table)
 *   - WMDR v1 tuning bin (20-byte block headers, per-algorithm addresses)
 * and derives the exact runtime calibration control addresses from the parsed
 * Halo algorithm table. Register constants come from the stock Xiaomi k81
 * cs35l41/wm_adsp sources (sound/soc/codecs/cs35l41_k81) and the mainline Halo
 * region mapping:
 *   XM_PACKED   0x02000000  (3 address units per 24-bit word, aligned down to 4)
 *   XM_UNPACKED 0x02800000  (4 address units per word)
 *   YM_PACKED   0x02C00000  (3 address units per 24-bit word, aligned down to 4)
 *   YM_UNPACKED 0x03400000  (4 address units per word)
 *   PM_PACKED   0x03800000  (5 address units per word)
 * Every write slice is capped at DAGU_CS35L41_DSP_MAX_CHUNK_BYTES (4080) which
 * is divisible by 12 and 20 and stays under the GENI I2C transfer limit.
 *
 * Endianness: CSFW/WMDR headers and block lengths are little-endian; WMFW
 * headers/regions and the Halo ID block are little-endian for scalar fields
 * and big-endian for the packed XM 24-bit registers (same as wm_adsp.c). */
#ifndef DAGU_CS35L41_DSP_CORE_H
#define DAGU_CS35L41_DSP_CORE_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Halo DSP register map (CS35L41 32-bit register address space)             */
/* ------------------------------------------------------------------------- */
#define DAGU_CS35L41_REG_DSP_CLK_CTRL 0x00002C08u
#define DAGU_CS35L41_DSP_CLK_CTRL_ENABLE 0x3u /* bits 1:0 = 3 enables the DSP clock */

#define DAGU_CS35L41_REG_DAC_PCM1_SRC 0x00004C00u
#define DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1 0x08u  /* ASPRX1 bypass into DAC PCM1 */
#define DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1 0x32u /* DSP1TX1 active path */
#define DAGU_CS35L41_DSP_DAC_PCM1_SRC_MASK 0x0000007Fu

/* DSP1 RX1..RX8 source select: 8 registers, stride 4. */
#define DAGU_CS35L41_REG_DSP1_RX1_SRC 0x00004C40u
#define DAGU_CS35L41_REG_DSP1_RX2_SRC 0x00004C44u
#define DAGU_CS35L41_REG_DSP1_RX3_SRC 0x00004C48u
#define DAGU_CS35L41_REG_DSP1_RX4_SRC 0x00004C4Cu
#define DAGU_CS35L41_REG_DSP1_RX5_SRC 0x00004C50u
#define DAGU_CS35L41_REG_DSP1_RX6_SRC 0x00004C54u
#define DAGU_CS35L41_REG_DSP1_RX7_SRC 0x00004C58u
#define DAGU_CS35L41_REG_DSP1_RX8_SRC 0x00004C5Cu
#define DAGU_CS35L41_DSP1_RX_SRC_COUNT 8u
#define DAGU_CS35L41_DSP1_RX_SRC_STRIDE 4u

/* Active RX source values used by the stock Xiaomi k81 tuning. */
#define DAGU_CS35L41_DSP_SRC_ASPRX1 0x08u
#define DAGU_CS35L41_DSP_SRC_ASPRX2 0x09u
#define DAGU_CS35L41_DSP_SRC_VMON 0x18u
#define DAGU_CS35L41_DSP_SRC_IMON 0x19u
#define DAGU_CS35L41_DSP_SRC_VPMON 0x28u
#define DAGU_CS35L41_DSP_SRC_CLASSH 0x21u
#define DAGU_CS35L41_DSP_SRC_TEMPMON 0x3Au
#define DAGU_CS35L41_DSP_SRC_RSVD 0x3Bu

#define DAGU_CS35L41_REG_PWR_CTRL2 0x00002018u
#define DAGU_CS35L41_PWR_CTRL2_VPMON_EN BIT(8)
#define DAGU_CS35L41_PWR_CTRL2_VBSTMON_EN BIT(9)
#define DAGU_CS35L41_PWR_CTRL2_TEMPMON_EN BIT(10)
#define DAGU_CS35L41_PWR_CTRL2_VMON_EN BIT(12)
#define DAGU_CS35L41_PWR_CTRL2_IMON_EN BIT(13)
#define DAGU_CS35L41_PWR_CTRL2_MONITOR_MASK 0x00003700u

#define DAGU_CS35L41_REG_PWR_CTRL3 0x0000201Cu
#define DAGU_CS35L41_PWR_CTRL3_CLASSH_EN 0x00000010u
#define DAGU_CS35L41_PWR_CTRL3_DRE_EN 0x00100000u

#define DAGU_CS35L41_REG_BSTCVRT_VCTRL2 0x00003804u
#define DAGU_CS35L41_BSTCVRT_VCTRL2_CLASSH_TRACKING 0x00000001u

#define DAGU_CS35L41_REG_DSP_MBOX_2 0x00013004u
#define DAGU_CS35L41_DSP_MBOX_2_RUNNING 0u
#define DAGU_CS35L41_DSP_MBOX_2_PAUSED 1u
#define DAGU_CS35L41_DSP_MBOX_2_RDY_FOR_REINIT 2u
#define DAGU_CS35L41_DSP_MBOX_2_HIBERNATE 3u

#define DAGU_CS35L41_REG_DSP_VIRT1_MBOX_1 0x00013020u
#define DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_PAUSE 1u
#define DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_RESUME 2u
#define DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_REINIT 3u
#define DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_STOP_PRE_REINIT 4u

/* Mailbox command/ACK sticky status and DSP mailbox interrupt mask (k81 cs35l41.h). */
#define DAGU_CS35L41_REG_IRQ1_STATUS2 0x00010014u
#define DAGU_CS35L41_REG_IRQ2_STATUS2 0x00010814u
#define DAGU_CS35L41_REG_IRQ2_MASK2 0x00010914u
#define DAGU_CS35L41_DSP_VIRT1_MBOX_BIT (1u << 20) /* DSP/DRV mailbox command */
#define DAGU_CS35L41_DSP_VIRT2_MBOX_BIT (1u << 21) /* AP/FW mailbox ACK */

#define DAGU_CS35L41_REG_HALO_CORE_SOFT_RESET 0x02B80010u
#define DAGU_CS35L41_HALO_CORE_SOFT_RESET_EN BIT(0)

/* RX/TX sample-rate blocks: 8 registers each, stride 8; value 1 = 48 kHz. */
#define DAGU_CS35L41_REG_DSP1_RX1_RATE 0x02B80080u
#define DAGU_CS35L41_REG_DSP1_TX1_RATE 0x02B80280u
#define DAGU_CS35L41_DSP1_RATE_COUNT 8u
#define DAGU_CS35L41_DSP1_RATE_STRIDE 8u
#define DAGU_CS35L41_DSP_RATE_48KHZ 1u

#define DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL 0x02BC1000u
#define DAGU_CS35L41_HALO_CORE_EN 0x1u
#define DAGU_CS35L41_HALO_CORE_RESET 0x200u
/* Legacy combined RESET|EN value (kept for the register contract). The Halo start
 * sequence writes only HALO_CORE_EN, matching wm_halo_start_core(). */
#define DAGU_CS35L41_HALO_CORE_RESET_EN \
    (DAGU_CS35L41_HALO_CORE_EN | DAGU_CS35L41_HALO_CORE_RESET)

#define DAGU_CS35L41_REG_HALO_SCRATCH1 0x02B805C0u
#define DAGU_CS35L41_REG_HALO_SCRATCH2 0x02B805C8u
#define DAGU_CS35L41_REG_HALO_SCRATCH3 0x02B805D0u
#define DAGU_CS35L41_REG_HALO_SCRATCH4 0x02B805D8u

/* Rev B2 errata & 6.144 MHz FS monitor window (stock cs35l41_k81 probe + dai_set_sysclk). */
#define DAGU_CS35L41_REG_TST_FS_MON0 0x00002D10u
#define DAGU_CS35L41_TST_FS_MON0_6144K 0x00024010u /* fs1=16, fs2=36<<12 (sclk > 6 MHz) */
#define DAGU_CS35L41_REG_BSTCVRT_DCM_CTRL 0x0000381Cu
#define DAGU_CS35L41_BSTCVRT_DCM_CTRL_REVB2 0x00000051u
#define DAGU_CS35L41_REG_VIMON_SPKMON_RESYNC 0x00004100u
#define DAGU_CS35L41_REG_REVB2_ERRATA_4310 0x00004310u
#define DAGU_CS35L41_REG_VPVBST_FS_SEL 0x00004400u
#define DAGU_CS35L41_REG_DSP1_XM_ACCEL_PL0_PRI 0x02BC2020u
#define DAGU_CS35L41_REG_DSP1_YM_ACCEL_PL0_PRI 0x02BC20E0u

/* Halo MPU/AHB fault diagnostic registers (read-only telemetry on boot timeout). */
#define DAGU_CS35L41_REG_HALO_AHBM_WINDOW_DEBUG_1 0x025E2044u
#define DAGU_CS35L41_REG_HALO_MPU_XM_VIO_STATUS 0x02BC3104u
#define DAGU_CS35L41_REG_HALO_MPU_YM_VIO_STATUS 0x02BC310Cu
#define DAGU_CS35L41_REG_HALO_MPU_PM_VIO_STATUS 0x02BC3114u

#define DAGU_CS35L41_REG_HALO_WDT_CONTROL 0x02BC7000u
#define DAGU_CS35L41_HALO_WDT_EN 0x00000001u

#define DAGU_CS35L41_REG_HALO_MPU_LOCK_CONFIG 0x02BC3140u
#define DAGU_CS35L41_HALO_MPU_UNLOCK_KEY1 0x5555u
#define DAGU_CS35L41_HALO_MPU_UNLOCK_KEY2 0xAAAAu
#define DAGU_CS35L41_HALO_MPU_LOCK_KEY 0u

/* 4 MPU banks x 5 registers = 20 registers; bank b base 0x02BC3000 + b*0x18.
 * Offsets within a bank: +0x00 XMEM, +0x04 YMEM, +0x08 WINDOW, +0x0C XREG,
 * +0x14 YREG (note the 0x10 gap). */
#define DAGU_CS35L41_MPU_BANK_BASE 0x02BC3000u
#define DAGU_CS35L41_MPU_BANK_STRIDE 0x18u
#define DAGU_CS35L41_MPU_BANKS 4u
#define DAGU_CS35L41_MPU_REGS_PER_BANK 5u
#define DAGU_CS35L41_MPU_BANK_REGS \
    (DAGU_CS35L41_MPU_BANKS * DAGU_CS35L41_MPU_REGS_PER_BANK) /* 20 */
#define DAGU_CS35L41_MPU_WRITE_COUNT (2u + DAGU_CS35L41_MPU_BANK_REGS + 1u) /* 23 */
#define DAGU_CS35L41_MPU_OFF_XMEM 0x00u
#define DAGU_CS35L41_MPU_OFF_YMEM 0x04u
#define DAGU_CS35L41_MPU_OFF_WINDOW 0x08u
#define DAGU_CS35L41_MPU_OFF_XREG 0x0Cu
#define DAGU_CS35L41_MPU_OFF_YREG 0x14u

/* Halo DSP memory windows (32-bit register address space). */
#define DAGU_CS35L41_DSP_XM_PACKED_BASE 0x02000000u
#define DAGU_CS35L41_DSP_XM_UNPACKED24_BASE 0x02800000u
#define DAGU_CS35L41_DSP_YM_PACKED_BASE 0x02C00000u
#define DAGU_CS35L41_DSP_YM_UNPACKED24_BASE 0x03400000u
#define DAGU_CS35L41_DSP_PM_PACKED_BASE 0x03800000u
/* Short aliases used by the firmware contract text. */
#define DAGU_CS35L41_XM_PACKED_BASE DAGU_CS35L41_DSP_XM_PACKED_BASE
#define DAGU_CS35L41_XM_UNPACKED24_BASE DAGU_CS35L41_DSP_XM_UNPACKED24_BASE
#define DAGU_CS35L41_YM_PACKED_BASE DAGU_CS35L41_DSP_YM_PACKED_BASE
#define DAGU_CS35L41_YM_UNPACKED24_BASE DAGU_CS35L41_DSP_YM_UNPACKED24_BASE
#define DAGU_CS35L41_PM_PACKED_BASE DAGU_CS35L41_DSP_PM_PACKED_BASE

/* Max data bytes per I2C transfer slice (divisible by 12 and 20; < 4092). */
#define DAGU_CS35L41_DSP_MAX_CHUNK_BYTES 4080u

/* ------------------------------------------------------------------------- */
/* CSFW pack header (128 bytes, little-endian)                               */
/*   [0..4]   "CSFW"                                                         */
/*   [4..8]   version == 1                                                   */
/*   [8..12]  flags (bit0 = wmfw + 4 bins present, bit1 = calibration)       */
/*   [12..16] total_size                                                     */
/*   [16..24] {wmfw_off, wmfw_len}                                           */
/*   [24..56] 4 x {bin_off, bin_len} (amp order BR, BL, TL, TR)              */
/*   [64..128] 4 x {valid, cal_r, ambient, status} (16 bytes each)           */
/* ------------------------------------------------------------------------- */
#define DAGU_CS35L41_CSFW_HEADER_BYTES 128u
#define DAGU_CS35L41_CSFW_VERSION 1u
#define DAGU_CS35L41_CSFW_FLAG_FW_BINS 0x00000001u
#define DAGU_CS35L41_CSFW_FLAG_CAL 0x00000002u
#define DAGU_CS35L41_CSFW_FLAG_MASK \
    (DAGU_CS35L41_CSFW_FLAG_FW_BINS | DAGU_CS35L41_CSFW_FLAG_CAL)
#define DAGU_CS35L41_CSFW_AMP_COUNT 4u

typedef enum {
    DaguCsDspOk = 0,
    DaguCsDspEmpty, /* valid CSFW placeholder with flags == 0 */
    DaguCsDspErrNull,
    DaguCsDspErrTooShort,
    DaguCsDspErrMagic,
    DaguCsDspErrVersion,
    DaguCsDspErrFlags,
    DaguCsDspErrBounds,
    DaguCsDspErrAlign,
    DaguCsDspErrHeader,
    DaguCsDspErrCore,
    DaguCsDspErrAlg,
    DaguCsDspErrUnsupported,
    DaguCsDspErrCallback
} DaguCsDspStatus;

typedef struct {
    UINT32 flags;
    UINT32 total_size;
    UINT32 wmfw_off;
    UINT32 wmfw_len;
    UINT32 bin_off[DAGU_CS35L41_CSFW_AMP_COUNT];
    UINT32 bin_len[DAGU_CS35L41_CSFW_AMP_COUNT];
    BOOL cal_valid[DAGU_CS35L41_CSFW_AMP_COUNT];
    UINT32 cal_r[DAGU_CS35L41_CSFW_AMP_COUNT];
    UINT32 cal_ambient[DAGU_CS35L41_CSFW_AMP_COUNT];
    UINT32 cal_status[DAGU_CS35L41_CSFW_AMP_COUNT];
} DaguCsDspCsfwHeader;

/* ------------------------------------------------------------------------- */
/* WMFW v3 Halo firmware                                                     */
/* ------------------------------------------------------------------------- */
#define DAGU_CS35L41_WMFW_HEADER_MIN 0x28u
#define DAGU_CS35L41_WMFW_CORE_HALO 4u
#define DAGU_CS35L41_WMFW_VERSION 3u
#define DAGU_CS35L41_WMFW_FOOTER_BYTES 12u
#define DAGU_CS35L41_WMFW_MAX_ALGS 64u
#define DAGU_CS35L41_WMFW_HALO_TERMINATOR 0xBEDEADu

/* WMFW region type byte (bits 24..31 of the little-endian region word). */
#define DAGU_CS35L41_WMFW_REGION_XM_UNPACKED24 0x05u
#define DAGU_CS35L41_WMFW_REGION_YM_UNPACKED24 0x06u
#define DAGU_CS35L41_WMFW_REGION_PM_PACKED 0x10u
#define DAGU_CS35L41_WMFW_REGION_XM_PACKED 0x11u
#define DAGU_CS35L41_WMFW_REGION_YM_PACKED 0x12u
#define DAGU_CS35L41_WMFW_REGION_ALGORITHM_DATA 0xF2u
#define DAGU_CS35L41_WMFW_REGION_METADATA 0xFCu
#define DAGU_CS35L41_WMFW_REGION_NAME_TEXT 0xFEu
#define DAGU_CS35L41_WMFW_REGION_INFO_TEXT 0xFFu

/* Algorithm id of the speaker-protection/calibration algorithm (CSPL). */
#define DAGU_CS35L41_DSP_ALG_CSPL 0x000000CDu

typedef struct {
    UINT32 id;
    UINT32 ver;
    UINT32 xm_base;
    UINT32 xm_size;
    UINT32 ym_base;
    UINT32 ym_size;
} DaguCsDspAlg;

typedef struct {
    /* WMFW header */
    UINT32 header_len;
    UINT16 rev;
    UINT8 core;
    UINT8 ver;
    UINT64 timestamp;
    UINT32 checksum;
    UINT32 xm_size; /* size fields from wmfw_adsp2_sizes (DSP words) */
    UINT32 ym_size;
    UINT32 pm_size;
    UINT32 zm_size;
    /* Halo ID header read from the first XM_PACKED region at word offset 0 */
    UINT32 core_id;
    UINT32 block_rev;
    UINT32 vendor_id;
    UINT32 fw_id;
    UINT32 fw_ver;
    UINT32 fw_xm_base;
    UINT32 fw_xm_size;
    UINT32 fw_ym_base;
    UINT32 fw_ym_size;
    UINT32 n_algs;
    DaguCsDspAlg algs[DAGU_CS35L41_WMFW_MAX_ALGS];
    /* Runtime control addresses derived from the parsed algorithm table. */
    UINT32 halo_state_addr; /* 0x02800000 + fw_xm_base * 4 */
    BOOL cspl_present;
    UINT32 cspl_xm_base;
    UINT32 cal_r_addr;
    UINT32 cal_ambient_addr;
    UINT32 cal_status_addr;
    UINT32 cal_checksum_addr;
    UINT32 cal_r_selected_addr;
    UINT32 cal_set_status_addr;
} DaguCsDspWmfwInfo;

/* ------------------------------------------------------------------------- */
/* WMDR v1 tuning .bin                                                       */
/* 16-byte header: "WMDR", header_len (LE32), rev (BE32, low byte == 1),     */
/* core_ver (BE32). Then 20-byte blocks: offset LE16, type LE16, id LE32,    */
/* ver LE32, sr LE32, len LE32, data[len] padded to a 4-byte boundary.       */
/* ------------------------------------------------------------------------- */
#define DAGU_CS35L41_WMDR_HEADER_MIN 0x10u
#define DAGU_CS35L41_WMDR_VERSION 1u
#define DAGU_CS35L41_WMDR_BLOCK_HEADER_BYTES 20u
#define DAGU_CS35L41_WMDR_TYPE_XM_UNPACKED24 0x0005u
#define DAGU_CS35L41_WMDR_TYPE_YM_UNPACKED24 0x0006u
#define DAGU_CS35L41_WMDR_TYPE_PM_PACKED 0x0010u
#define DAGU_CS35L41_WMDR_TYPE_XM_PACKED 0x0011u
#define DAGU_CS35L41_WMDR_TYPE_YM_PACKED 0x0012u
#define DAGU_CS35L41_WMDR_BLOCK_META 0xFC00u
#define DAGU_CS35L41_WMDR_BLOCK_NAME 0xFE00u
#define DAGU_CS35L41_WMDR_BLOCK_INFO 0xFF00u

typedef struct {
    UINT32 header_len;
    UINT32 rev;
    UINT32 core_ver;
    UINT32 block_count;
    UINT32 writable_block_count;
    UINT32 writable_bytes;
} DaguCsDspWmdrInfo;

/* ------------------------------------------------------------------------- */
/* Calibration defaults / writes                                              */
/* ------------------------------------------------------------------------- */
#define DAGU_CS35L41_DSP_CAL_R_DEFAULT 8392u
#define DAGU_CS35L41_DSP_CAL_AMBIENT_DEFAULT 30u
#define DAGU_CS35L41_DSP_CAL_STATUS_DEFAULT 1u

typedef struct {
    UINT32 reg;
    UINT32 value;
} DaguCsDspRegWrite;

/* Chunk callback: return nonzero to continue, zero to stop (DaguCsDspErrCallback). */
typedef BOOL (*DaguCsDspChunkCallback)(VOID *context, UINT32 reg_addr, const UINT8 *data,
                                       UINT32 len);

/* ------------------------------------------------------------------------- */
/* Functions                                                                 */
/* ------------------------------------------------------------------------- */

/* Unpack 24-bit XM packed data: every 12 input bytes become four 32-bit DSP
 * words (three big-endian 32-bit registers per group). len must be a multiple
 * of 12; returns the number of words written (capped by out_capacity, rounded
 * down to a whole group), or 0 on invalid arguments / misaligned length. */
UINT32 dagu_cs35l41_dsp_unpack_xm24(const UINT8 *in, UINT32 len, UINT32 *out,
                                    UINT32 out_capacity);

/* Exact Halo register address for a WMFW/WMDR data region given its type byte
 * and word offset. Returns 0 for a non-data/unknown type. */
UINT32 dagu_cs35l41_dsp_region_addr(UINT8 region_type, UINT32 word_off);

/* Parse and validate a CSFW pack header. Flags == 0 is a valid empty
 * placeholder and returns DaguCsDspEmpty. */
DaguCsDspStatus dagu_cs35l41_dsp_parse_csfw(const UINT8 *data, UINT32 len,
                                            DaguCsDspCsfwHeader *out);

/* Parse and validate a WMFW v3 Halo firmware image, including the first
 * XM_PACKED region at word offset 0 (Halo ID + algorithm table + terminator)
 * and the derived calibration control addresses. */
DaguCsDspStatus dagu_cs35l41_dsp_parse_wmfw(const UINT8 *data, UINT32 len,
                                            DaguCsDspWmfwInfo *out);

/* Parse and validate a WMDR v1 tuning bin against the parsed WMFW algorithm
 * table. All writable blocks must resolve (XM/YM need a matching alg id; PM
 * uses the global PM base). */
DaguCsDspStatus dagu_cs35l41_dsp_parse_wmdr(const UINT8 *bin, UINT32 bin_len,
                                            const DaguCsDspWmfwInfo *wmfw,
                                            DaguCsDspWmdrInfo *out);

/* Emit WMFW writable data regions (0x10/0x11/0x12/0x05/0x06) as chunks of at
 * most DAGU_CS35L41_DSP_MAX_CHUNK_BYTES bytes, in file order. The image is
 * fully validated first. */
DaguCsDspStatus dagu_cs35l41_dsp_emit_wmfw_chunks(const UINT8 *wmfw, UINT32 wmfw_len,
                                                  DaguCsDspChunkCallback emit, VOID *context,
                                                  UINT32 *chunk_count);

/* Emit WMDR writable tuning blocks as chunks of at most
 * DAGU_CS35L41_DSP_MAX_CHUNK_BYTES bytes. Halo packed memory addresses advance
 * by chunk_len per chunk (addr_div == 1 in wm_adsp.c). */
DaguCsDspStatus dagu_cs35l41_dsp_emit_chunks(const UINT8 *bin, UINT32 bin_len,
                                             const DaguCsDspWmfwInfo *wmfw,
                                             DaguCsDspChunkCallback emit, VOID *context,
                                             UINT32 *chunk_count);

/* Calibration checksum written to CAL_CHECKSUM: cal_r + status. */
UINT32 dagu_cs35l41_dsp_cal_checksum(UINT32 cal_r, UINT32 status);

/* Build the exact 23 MPU writes: unlock (0x5555, 0xAAAA), 4 banks x 5 allow
 * registers all 0xFFFFFFFF, then lock (0). At most capacity writes are stored;
 * the number actually stored is returned. */
UINT32 dagu_cs35l41_dsp_mpu_writes(DaguCsDspRegWrite *out, UINT32 capacity);

/* ------------------------------------------------------------------------- */
/* Factory OTP trim unpack (stock k81 otp_map_1 / otp_map_2)                 */
/* ------------------------------------------------------------------------- */
#define DAGU_CS35L41_REG_OTPID 0x00000010u
#define DAGU_CS35L41_REG_OTP_MEM0 0x00000400u
#define DAGU_CS35L41_OTP_SIZE_WORDS 32u
#define DAGU_CS35L41_REG_DEVID_OTP 0x00002850u
#define DAGU_CS35L41_REG_TRIM_OSC 0x00002030u
#define DAGU_CS35L41_REG_PLL_LDOA 0x0000300Cu
#define DAGU_CS35L41_REG_DSP1_TIMESTAMP_COUNT 0x025C0800u
#define DAGU_CS35L41_CHIP_ID_OTP 0x00035A40u
#define DAGU_CS35L41LV_CHIP_ID_OTP 0x00035A41u
#define DAGU_CS35L41_OTP_MAX_UPDATES 128u

typedef struct {
    UINT32 reg;
    UINT32 mask;
    UINT32 value; /* already shifted to match mask, i.e. (otp_val << shift) */
} DaguCsDspRegUpdate;

/* Unpacks CS35L41 factory OTP trims from otp_mem[32] using the stock k81
 * otp_map_1 / otp_map_2 tables. Sets *matched to TRUE when (otp_id, devid_otp)
 * matches an entry, and returns the number of non-zero-reg updates written
 * (up to cap; skipped entries with reg == 0 still advance the bit cursor). */
UINT32 dagu_cs35l41_dsp_unpack_otp(UINT32 otp_id, UINT32 devid_otp,
                                   const UINT32 otp_mem[DAGU_CS35L41_OTP_SIZE_WORDS],
                                   DaguCsDspRegUpdate *out, UINT32 cap, BOOL *matched);

#ifdef __cplusplus
}
#endif
#endif /* DAGU_CS35L41_DSP_CORE_H */
