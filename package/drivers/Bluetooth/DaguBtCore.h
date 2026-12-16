/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 (kona) Bluetooth Phase A core for dagu (Xiaomi Pad 5 Pro 12.4 -- "dagu").
 *
 * The Phase A goal is one honest measurement: bring up the QCA6390's host transport far enough to
 * send `HCI_Reset` (H4 `01 03 0C 00`) on the GENI UART and read back
 * `04 0E 04 01 03 0C 00` (Command Complete, HCI_Reset, status 0). If that exchange works, the
 * parts that come after it (HCI version, QCA VS commands, the 3 Mbit/s switch, the actual
 * Bluetooth stack) have a proven substrate. If it does not, the probe must say *which* of the
 * four things below is missing instead of hanging or triple-faulting:
 *
 *   1. the SE6 window is not where the SoC map says it is,
 *   2. the QUPv3 wrap0 fabric or SE6's branch/reset-generator clock is gated,
 *   3. the SE has no firmware loaded, or the firmware that is loaded is not UART (a bootloader
 *      that enabled `qupv3_se6_i2c` would leave the I2C image in the sequencer),
 *   4. the controller is not answering (no power rails, held in reset, or the wrong pins).
 *
 * Everything in this header is a pure transformation: no IOKit, no XNU, no libc, no allocation,
 * no global state. That is what lets package/Bluetooth/tests pin every constant, every frame and every
 * refusal on a host with no device attached, and it is what keeps the kernel TU
 * (DaguBtProbe.cpp) down to mapping, barriers and register pokes.
 *
 * Hardware facts and where they come from:
 *
 *   SE6            0x00998000, 0x4000 bytes  (refs/dagu/kernel_devicetree/qcom/kona-qupv3.dtsi:
 *                   reg = <0x998000 0x4000> for qupv3_se6_i2c / qupv3_se6_spi / qupv3_se6_4uart).
 *                   It is index 6 of QUPv3 wrap0, whose base is 0x00980000 and whose SE stride is
 *                   0x4000 -- the same "6" as the `qup6` pin function below. Every kona board that
 *                   carries a QCA6390 puts its BT UART on this SE (xiaomi-sm8250-common.dtsi,
 *                   j716f, and dagu's own dtsi), and because qupv3_se6_4uart is the first UART
 *                   node msm_geni_serial probes, it is the one that lands on /dev/ttyHS0 -- the
 *                   port Android's Bluetooth HAL opens.
 *   GENI registers  include/linux/qcom-geni-se.h (common SE block) plus the UART-only words at
 *                   the top of drivers/tty/serial/msm_geni_serial.c.
 *   GCC             0x00100000 window (qcom,gcc@100000), every QUP branch voted through
 *                   the QUP branch-enable vote register (gcc-kona.c: enable_reg of every
 *                   gcc_qupv3_wrapN_sM_clk) and SE6's
 *                   reset generator at 0x17730 (gcc-kona.c:720-728, gcc_qupv3_wrap0_s6_clk_src:
 *                   .cmd_rcgr = 0x17730, .mnd_width = 16, .hid_width = 5,
 *                   .parent_map = gcc_parent_map_0, .flags = HW_CLK_CTRL_MODE).
 *   TLMM            0x0F000000 window, one 0x1000-byte block per GPIO, NORTH tile at +0x00900000
 *                   (drivers/pinctrl/qcom/pinctrl-kona.c: NORTH 0x00900000 and
 *                   PINGROUP(id, base, f1..f9, wake_off, bit) with .ctl_reg = base + 0x1000*id).
 *                   GPIO 16/17/18/19 are the `qup6` group (pinctrl-kona.c:1456-1459:
 *                   PINGROUP(16..19, NORTH, qup6, NA, ...)), in the SoC's fixed role order
 *                   CTS(16) RTS(17) TX(18) RX(19) -- see §4, where the four pins are named and the
 *                   provenance is quoted. GPIO 21 is the QCA `bt-reset` line (kona-mtp.dtsi:
 *                   qca,bt-reset-gpio = <&tlmm 21 0>); GPIO 124 is `qup_l5` in the pin table and a
 *                   plain GPIO on this board (the module's SW_CTRL strap).
 *   Speed           QUPv3 2.5.0 samples the UART line at 16x, so 115200 baud asks for a 1.8432 MHz
 *                   sampling clock and the driver's root-frequency table settles on a 7.3728 MHz SE
 *                   clock with divider 4 -- S_CLK_CFG = SER_CLK_EN | 4 << 4 = 0x41 (§3).
 *
 * Language: C++11 and later (references, nullptr), no exceptions, no RTTI, no floating point, so
 * it builds under the kernel TU's -fno-exceptions -fno-rtti -mgeneral-regs-only flags.
 */
#ifndef DAGU_BT_CORE_H
#define DAGU_BT_CORE_H

#include "types.h"

/* The three shared authorities this header used to restate, and now only aliases:
 *
 *   package/_Qcom/geni/QcomGeniSe.h     the GENI serial-engine window: every generic SE register
 *                                      offset and QUP field below is *that* macro, so the BT UART,
 *                                      the SPI touch controller and the I2C engines cannot drift
 *                                      apart. Only what the UART firmware alone defines (S_CMD0
 *                                      at 0x630, the SER_S divider, IOS, M_GP_LENGTH, the H4
 *                                      framing) stays declared here.
 *   package/_Qcom/clk/KonaClkTable.h    GCC: the controller base, the QUP branch-enable vote
 *                                      register, wrap0's fabric bits, SE6's own bit, GPLL0 status.
 *   package/_Qcom/pinctrl/QcomTlmm.h    TLMM: tile offsets, the ctl-word encoder and the pull
 *                                      encoding (0 none / 1 down / 2 keeper / 3 up).
 *
 * The DAGU_BT_* names are kept so the probe, the console output and the host test keep reading the
 * same vocabulary; every one of them is an alias, never a second value. */
#include "soc/Qcom/clk/KonaClkTable.h"
#include "soc/Qcom/geni/QcomGeniSe.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

/* The shared RPMh module (package/_Qcom/rpmh/DaguRpmh.h): the AOP cmd-db parser, the leased Active
 * TCS pool of APPS RSC DRV-2 and the max-of-clients ARC aggregation. This probe votes its five
 * rails through it (dagu_qcom::QueryResource + SendActive) instead of mapping 0x18220000 and
 * 0x80860000 and claiming TCS 1 for itself. */
#include "soc/Qcom/rpmh/DaguRpmh.h"

/* ---------------------------------------------------------------------------------------------
 * 1. Windows.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SE6_BASE_PHYS   0x00998000ULL
#define DAGU_BT_SE6_WINDOW_BYTES 0x4000u
#define DAGU_BT_SE_ROUTER_BASE  0x00980000ULL /* QUPv3 wrap0 SE0; SE6 = base + 6 * stride */
#define DAGU_BT_SE_STRIDE       0x4000ULL
#define DAGU_BT_SE6_INDEX       6u

/* ---------------------------------------------------------------------------------------------
 * 2. GENI serial-engine registers (include/linux/qcom-geni-se.h, plus msm_geni_serial.c:31-41).
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_GENI_FORCE_DEFAULT_REG SE_GENI_FORCE_DEFAULT
#define DAGU_BT_GENI_OUTPUT_CTRL SE_GENI_OUTPUT_CTRL
#define DAGU_BT_GENI_CGC_CTRL SE_GENI_CGC_CTRL
#define DAGU_BT_GENI_STATUS SE_GENI_STATUS
#define DAGU_BT_GENI_SER_M_CLK_CFG SE_GENI_SER_M_CLK_CFG
#define DAGU_BT_GENI_SER_S_CLK_CFG       0x04cu
#define DAGU_BT_GENI_CLK_CTRL_RO         0x060u
#define DAGU_BT_GENI_IF_FIFO_DISABLE_RO SE_GENI_IF_DISABLE
#define DAGU_BT_GENI_FW_REVISION_RO SE_GENI_FW_REVISION
#define DAGU_BT_GENI_CLK_SEL SE_GENI_CLK_SEL
/* CLK_SEL bits 2:0 (include/linux/qcom-geni-se.h:169-170, CLK_SEL_MSK). 0 selects the SE's own
 * clock domain, which is what every proven port on this SoC writes and what the kernel leaves in
 * place for a FIFO-mode UART; a bootloader that left this SE on another domain would make the
 * divider in SER_M/S_CLK_CFG mean nothing. Written explicitly instead of assumed. */
#define DAGU_BT_GENI_CLK_SEL_SE          0x0u
#define DAGU_BT_GENI_CLK_SEL_MASK        0x7u
#define DAGU_BT_GENI_DMA_MODE_EN SE_GENI_DMA_MODE_EN
#define DAGU_BT_GENI_BYTE_GRAN SE_GENI_BYTE_GRAN
#define DAGU_BT_GENI_TX_PACKING_CFG0 SE_GENI_TX_PACKING_CFG0
#define DAGU_BT_GENI_TX_PACKING_CFG1 SE_GENI_TX_PACKING_CFG1
#define DAGU_BT_GENI_RX_PACKING_CFG0 SE_GENI_RX_PACKING_CFG0
#define DAGU_BT_GENI_RX_PACKING_CFG1 SE_GENI_RX_PACKING_CFG1
#define DAGU_BT_GENI_DMA_MODE_EN_BIT QCOM_GENI_DMA_MODE_EN
#define DAGU_BT_GENI_M_CMD0 SE_GENI_M_CMD0
#define DAGU_BT_GENI_M_CMD_CTRL_REG SE_GENI_M_CMD_CTRL_REG
#define DAGU_BT_GENI_M_IRQ_STATUS SE_GENI_M_IRQ_STATUS
#define DAGU_BT_GENI_M_IRQ_EN SE_GENI_M_IRQ_EN
#define DAGU_BT_GENI_M_IRQ_CLEAR SE_GENI_M_IRQ_CLEAR
/* The UART's slave side is private to this header: QcomGeniSe.h names 0x640 SE_GENI_S_CMD0 (the
 * name Linux's geni-se.h gives 0x630), so aliasing either of these to it would be a lie about which
 * word the UART firmware reads. */
#define DAGU_BT_GENI_S_CMD0              0x630u
#define DAGU_BT_GENI_S_CMD_CTRL_REG      0x634u
#define DAGU_BT_GENI_S_IRQ_STATUS        0x640u
#define DAGU_BT_GENI_S_IRQ_EN SE_GENI_S_IRQ_EN
#define DAGU_BT_GENI_S_IRQ_CLEAR SE_GENI_S_IRQ_CLEAR
#define DAGU_BT_GENI_TX_FIFOn SE_GENI_TX_FIFOn
#define DAGU_BT_GENI_RX_FIFOn SE_GENI_RX_FIFOn
#define DAGU_BT_GENI_TX_FIFO_STATUS SE_GENI_TX_FIFO_STATUS
#define DAGU_BT_GENI_RX_FIFO_STATUS SE_GENI_RX_FIFO_STATUS
#define DAGU_BT_GENI_TX_WATERMARK_REG SE_GENI_TX_WATERMARK_REG
#define DAGU_BT_GENI_RX_WATERMARK_REG SE_GENI_RX_WATERMARK_REG
#define DAGU_BT_GENI_RX_RFR_WATERMARK_REG SE_GENI_RX_RFR_WATERMARK_REG
#define DAGU_BT_GENI_IOS                 0x908u
#define DAGU_BT_GENI_M_GP_LENGTH          0x910u
#define DAGU_BT_GENI_GSI_EVENT_EN SE_GSI_EVENT_EN
#define DAGU_BT_GENI_SE_IRQ_EN SE_IRQ_EN
#define DAGU_BT_GENI_DMA_GENERAL_CFG SE_DMA_GENERAL_CFG
#define DAGU_BT_GENI_HW_PARAM_0 SE_GENI_HW_PARAM_0
#define DAGU_BT_GENI_HW_PARAM_1 SE_GENI_HW_PARAM_1

/* UART protocol block (msm_geni_serial.c:31-96). The I2C driver uses some of these offsets for
 * different registers -- protocol firmware decides what a word means. */
#define DAGU_BT_UART_LOOPBACK_CFG        0x22cu
#define DAGU_BT_UART_TX_TRANS_CFG        0x25cu
#define DAGU_BT_UART_TX_WORD_LEN         0x268u
#define DAGU_BT_UART_TX_STOP_BIT_LEN     0x26cu
#define DAGU_BT_UART_TX_TRANS_LEN        0x270u
#define DAGU_BT_UART_RX_TRANS_CFG        0x280u
#define DAGU_BT_UART_RX_WORD_LEN         0x28cu
#define DAGU_BT_UART_RX_STALE_CNT        0x294u
#define DAGU_BT_UART_TX_PARITY_CFG       0x2a4u
#define DAGU_BT_UART_RX_PARITY_CFG       0x2a8u
#define DAGU_BT_UART_MANUAL_RFR          0x2acu

/* SE_UART_LOOPBACK_CFG values (msm_geni_serial.c:43-47): 0 is no loopback and 1 shorts TX back
 * into RX *inside* the SE. That short is what lets `bt.probe loopback` prove the sequencer, both
 * FIFOs, the packing and the divider without a module, a pad or a rail, and it is why the probe
 * must always put the register back to 0: a loopback left enabled would make every later HCI
 * exchange read its own request as the answer. */
#define DAGU_BT_UART_LOOPBACK_OFF        0u
#define DAGU_BT_UART_LOOPBACK_TX_RX      0x1u

/* The five bytes the loopback pushes: 0x01 (one low bit), 0x55 / 0xaa (alternating, both phases),
 * 0x00 and 0xff (all low, all high). A stuck bit, a shifted byte, an inverted line and a byte that
 * never left the FIFO each change this sequence in a different position, so one capture separates
 * them. The comparison is a pure function so the host test pins both halves. */
#define DAGU_BT_LOOPBACK_BYTES 5u

static inline UINT8 daguBtLoopbackByte(UINT32 index)
{
    switch (index) {
    case 0: return 0x01u;
    case 1: return 0x55u;
    case 2: return 0xaau;
    case 3: return 0x00u;
    case 4: return 0xffu;
    default: return 0u;
    }
}

/* TRUE only when at least DAGU_BT_LOOPBACK_BYTES bytes were read and every one matches. */
static inline BOOL daguBtLoopbackMatches(const UINT8 *got, UINTN length)
{
    if (got == nullptr || length < DAGU_BT_LOOPBACK_BYTES) {
        return false;
    }
    for (UINT32 i = 0u; i < DAGU_BT_LOOPBACK_BYTES; i++) {
        if (got[i] != daguBtLoopbackByte(i)) {
            return false;
        }
    }
    return true;
}

/* GENI_STATUS */
#define DAGU_BT_M_GENI_CMD_ACTIVE        BIT(0)
#define DAGU_BT_S_GENI_CMD_ACTIVE        BIT(12)

/* GENI_FW_REVISION_RO: protocol in bits 15:8, firmware version in bits 7:0. */
#define DAGU_BT_FW_PROTOCOL_MASK         0x00ffu
#define DAGU_BT_FW_PROTOCOL_SHIFT QCOM_GENI_FW_PROTO_SHIFT
#define DAGU_BT_FW_VERSION_MASK          0x00ffu
#define DAGU_BT_FW_PROTOCOL_UART QCOM_GENI_PROTO_UART

/* GENI_IF_FIFO_DISABLE_RO */
#define DAGU_BT_FIFO_IF_DISABLE          BIT(0)

/* GENI_SER_M_CLK_CFG / GENI_SER_S_CLK_CFG */
/* SER_M_CLK_CFG bit 0 runs the serial clock; the divider is bits 15:4. QcomGeniSe.h does not own
 * this one (it is the protocol clock mux, not the SE window), so it stays a local bit. */
#define DAGU_BT_SER_CLK_EN               BIT(0)
#define DAGU_BT_SER_CLK_DIV_SHIFT        4u
#define DAGU_BT_SER_CLK_DIV_MASK         0xfffu

/* GENI_M_CMD0 / GENI_S_CMD0: opcode in bits 31:27, parameters in bits 26:0. */
#define DAGU_BT_CMD_OPCODE_SHIFT QCOM_GENI_M_OPCODE_SHIFT
#define DAGU_BT_CMD_PARAM_MASK QCOM_GENI_M_PARAMS_MASK
#define DAGU_BT_UART_START_TX            0x1u
#define DAGU_BT_UART_START_READ          0x1u
#define DAGU_BT_UART_PARAM_RFR_OPEN      BIT(7)

/* GENI_M_CMD_CTRL_REG / GENI_S_CMD_CTRL_REG */
#define DAGU_BT_GENI_CMD_DISABLE         BIT(0)
#define DAGU_BT_GENI_CMD_ABORT QCOM_GENI_M_CMD_ABORT
#define DAGU_BT_GENI_CMD_CANCEL QCOM_GENI_M_CMD_CANCEL

/* GENI_M_IRQ_STATUS / GENI_M_IRQ_EN (the UART subset this probe polls) */
#define DAGU_BT_M_CMD_DONE QCOM_GENI_M_CMD_DONE_EN
#define DAGU_BT_M_CMD_OVERRUN QCOM_GENI_M_CMD_OVERRUN_EN
#define DAGU_BT_M_ILLEGAL_CMD QCOM_GENI_M_ILLEGAL_CMD_EN
#define DAGU_BT_M_CMD_FAILURE QCOM_GENI_M_CMD_FAILURE_EN
#define DAGU_BT_M_CMD_CANCEL QCOM_GENI_M_CMD_CANCEL_EN
#define DAGU_BT_M_CMD_ABORT QCOM_GENI_M_CMD_ABORT_EN
#define DAGU_BT_M_TX_FIFO_WATERMARK QCOM_GENI_M_TX_FIFO_WATERMARK_EN

/* GENI_S_IRQ_STATUS / GENI_S_IRQ_EN: only the two bits that make the secondary sequencer keep
 * re-arming its own RX watermark / "last entry" latch while it is polled and never serviced. */
#define DAGU_BT_S_RX_FIFO_WATERMARK      BIT(26)
#define DAGU_BT_S_RX_FIFO_LAST           BIT(27)

/* GENI_S_IRQ_STATUS */
#define DAGU_BT_S_CMD_DONE QCOM_GENI_S_CMD_DONE_EN
#define DAGU_BT_S_CMD_FAILURE            BIT(3)
#define DAGU_BT_S_CMD_CANCEL             BIT(4)
#define DAGU_BT_S_CMD_ABORT              BIT(5)

/* GENI_TX_FIFO_STATUS / GENI_RX_FIFO_STATUS */
#define DAGU_BT_TX_FIFO_WC_MASK QCOM_GENI_TX_FIFO_WC_MASK
#define DAGU_BT_RX_FIFO_WC_MASK QCOM_GENI_RX_FIFO_WC_MASK
#define DAGU_BT_RX_LAST_BYTE_VALID_SHIFT QCOM_GENI_RX_FIFO_LAST_VALID_SHIFT
#define DAGU_BT_RX_LAST_BYTE_VALID_MASK QCOM_GENI_RX_FIFO_LAST_VALID_MASK
#define DAGU_BT_RX_LAST QCOM_GENI_RX_FIFO_LAST

/* UART_TRANS_CFG / parity / word length / stop bits (msm_geni_serial.c:50-68) */
#define DAGU_BT_UART_TX_PAR_EN           BIT(0)
#define DAGU_BT_UART_CTS_MASK            BIT(1) /* set = ignore CTS, i.e. no hardware flow control */
#define DAGU_BT_UART_RX_INS_STATUS       BIT(2)
#define DAGU_BT_UART_RX_PAR_EN           BIT(3)
#define DAGU_BT_UART_PAR_CALC_EN         BIT(0)
#define DAGU_BT_TX_STOP_BIT_LEN_1        0u
#define DAGU_BT_DATA_BITS_8              8u
#define DAGU_BT_TX_WATERMARK_WORDS       2u

/* TX FIFO width: SE_HW_PARAM_0 bits 29:24 hold the FIFO width in *bits* (32 on this SE), and the
 * driver packs fifo_width/8 bytes per 32-bit FIFO write (msm_geni_serial.c:1769-1834). */
#define DAGU_BT_TX_FIFO_WIDTH_SHIFT QCOM_GENI_FIFO_WIDTH_SHIFT
#define DAGU_BT_TX_FIFO_WIDTH_MASK QCOM_GENI_FIFO_WIDTH_MASK
#define DAGU_BT_TX_FIFO_WIDTH_BITS_DEF   32u
#define DAGU_BT_TX_FIFO_BYTES_DEF        4u

/* FIFO depths live in SE_HW_PARAM_n bits 21:16 (include/linux/qcom-geni-se.h: SE_HW_PARAM_0
 * TX_FIFO_DEPTH_MSK / SE_HW_PARAM_1 RX_FIFO_DEPTH_MSK). */
#define DAGU_BT_FIFO_DEPTH_SHIFT QCOM_GENI_FIFO_DEPTH_SHIFT
#define DAGU_BT_FIFO_DEPTH_MASK QCOM_GENI_FIFO_DEPTH_MASK

/* SE_UART_RX_STALE_CNT: msm_geni_serial.c:83 STALE_COUNT = 10 bits/char x 16 stale bit-times. */
#define DAGU_BT_UART_RX_STALE_BITS       160u

/* geni_se_io_init() (drivers/soc/qcom/qcom-geni-se.c:203-217): every *CGC_ON bit, every
 * DMA *CGC_ON bit, and the default output-ctrl mask. Written before the SE is programmed. */
#define DAGU_BT_GENI_CGC_DEFAULT_EN QCOM_GENI_DEFAULT_CGC_EN
#define DAGU_BT_GENI_DMA_CFG_DEFAULT                                                       \
    (QCOM_GENI_DMA_RX_CGC_ON | QCOM_GENI_DMA_TX_CGC_ON | QCOM_GENI_DMA_AHB_SLV_CGC_ON |     \
     QCOM_GENI_AHB_SEC_SLV_CGC_ON)
#define DAGU_BT_GENI_OUTPUT_CTRL_DEFAULT QCOM_GENI_DEFAULT_IO_OUTPUT_CTRL

/* ---------------------------------------------------------------------------------------------
 * 3. GCC: the QUPv3 wrap0 fabric, SE6's branch and SE6's reset generator.
 *
 * QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE is the single vote register every QUP branch of this SoC
 * routes through (gcc-kona.c: each gcc_qupv3_wrapN_sM_clk has that register as .enable_reg with
 * its own bit). The offset, wrap0's fabric bits and SE6's own bit all come from
 * package/_Qcom/clk/KonaClkTable.h, which is the one authority the touch and Wi-Fi votes read too.
 *
 * SE6's branch is bit 16 of that same register (gcc-kona.c:2815-2832: gcc_qupv3_wrap0_s6_clk has
 * .enable_mask = BIT(16), .halt_reg = 0x1772c); bit 31 of the halt register reads 1 while the
 * branch is off.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_GCC_SE6_CLK_EN_REG QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE
#define DAGU_BT_GCC_WRAP0_S6_CLK_EN QCOM_GCC_VOTE_WRAP0_S6
/* Everything SE6 needs: the two fabric branches, the core and core_2x branches, and SE6's own
 * branch. Deliberately narrower than QCOM_GCC_VOTE_WRAP0_FABRIC | every SE bit: this vote must
 * not turn on SE4 (touch) or SE1 (the backlight bus).
 * The two halves are voted at different points on purpose: the fabric first (geni_se_clks_on()
 * enables the wrapper's AHB clocks before se->clk), SE6's branch after the RCG holds its rate. */
#define DAGU_BT_GCC_WRAP0_FABRIC_VOTE QCOM_GCC_VOTE_WRAP0_FABRIC
#define DAGU_BT_GCC_WRAP0_BT_VOTE  (DAGU_BT_GCC_WRAP0_FABRIC_VOTE | DAGU_BT_GCC_WRAP0_S6_CLK_EN)

/* SE6 reset generator, gcc_qupv3_wrap0_s6_clk_src.cmd_rcgr = 0x17730 (gcc-kona.c:720-728:
 * .cmd_rcgr = 0x17730, .mnd_width = 16, .hid_width = 5, .flags = HW_CLK_CTRL_MODE,
 * .enable_safe_config = true). This kernel's clk-rcg2 lays the block out as CMD 0x0, CFG 0x4,
 * M 0x8, N 0xc, D 0x10 (drivers/clk/qcom/clk-rcg2.c:23-44: CMD_REG/CFG_REG/M_REG/N_REG/D_REG).
 *
 * The one behaviour that decides whether this RCG can be programmed at all is not a constant,
 * it is a handshake, and it is why the probe used to stop here:
 *
 *   - .enable_safe_config = true means the clock framework treats this RCG as *parkable*. Its
 *     root is off (CMD_ROOT_OFF set, i.e. nothing downstream has enabled it) whenever no SE6
 *     consumer exists -- which is exactly the state on a boot that never had Bluetooth.
 *   - An RCG whose root is off does not complete a CMD_UPDATE. The commit handshake runs on the
 *     root clock, so bit 0 stays set and the write never lands.
 *   - clk-rcg2 therefore never configures such an RCG bare: clk_rcg2_set_force_enable() (:151)
 *     writes CMD_ROOT_EN and polls CMD_ROOT_OFF to 0 first, __clk_rcg2_configure() (:507) runs,
 *     and clk_rcg2_clear_force_enable() drops CMD_ROOT_EN again (clk_rcg2_configure :547,
 *     clk_rcg2_enable :724). clk_rcg2_set_rate() even refuses to touch an unprepared RCG and
 *     stashes the rate for clk_rcg2_enable() to apply, so no path through the driver programs
 *     this row without the force enable.
 *   - The update itself is a read-modify-write of bit 0 (update_config :105, its
 *     regmap_update_bits at :112): a plain write of 0x1 would clear CMD_ROOT_EN in the same cycle
 *     that asks for the commit, undoing the force enable.
 *   - M/N/D are written as ~(n - m), ~n with a 16-bit mask, and CFG only through the fields
 *     clk-rcg2 owns (:507-546). */
#define DAGU_BT_GCC_RCG_SE6             0x17730u
#define DAGU_BT_RCG_CMD_REG             0x000u
#define DAGU_BT_RCG_CFG_REG             0x004u
#define DAGU_BT_RCG_M_REG               0x008u
#define DAGU_BT_RCG_N_REG               0x00cu
#define DAGU_BT_RCG_D_REG               0x010u

/* RCG CMD: bit 0 asks the hardware to latch a new configuration (self-clearing, and it does
 * not clear while the root is off); bit 1 is the software force-enable of the root; bit 31
 * reads back as "root off". ROOT_EN must stay set across the update, which is why the probe
 * ORs bit 0 into the word it read instead of writing 0x1. */
#define DAGU_BT_RCG_CMD_UPDATE          BIT(0)
#define DAGU_BT_RCG_CMD_ROOT_EN         BIT(1)
#define DAGU_BT_RCG_CMD_ROOT_OFF        BIT(31)
/* RCG CFG: divider bits 4:0, source select bits 10:8, mode bits 13:12, and bit 20 which this
 * QUP RCG requires because gcc_qupv3_wrap0_s6_clk_src carries HW_CLK_CTRL_MODE. */
#define DAGU_BT_RCG_CFG_DIV_MASK        0x1fu
#define DAGU_BT_RCG_CFG_SRC_SEL_SHIFT   8u
#define DAGU_BT_RCG_CFG_SRC_SEL_MASK    0x7u
#define DAGU_BT_RCG_CFG_MODE_SHIFT      12u
#define DAGU_BT_RCG_CFG_MODE_MASK       0x3u
#define DAGU_BT_RCG_CFG_MODE_DUAL_EDGE  (0x2u << DAGU_BT_RCG_CFG_MODE_SHIFT)
#define DAGU_BT_RCG_CFG_HW_CLK_CTRL     BIT(20)
#define DAGU_BT_RCG_MND_MASK            0xffffu /* mnd_width = 16 */
/* The fields clk-rcg2 owns in CFG_RCGR (divider, source select, mode, HW_CLK_CTRL_MODE). Every
 * other bit in the word belongs to somebody else and is read back and rewritten untouched, the
 * way __clk_rcg2_configure()'s regmap_update_bits() does. */
#define DAGU_BT_RCG_CFG_WRITE_MASK                                                         \
    (DAGU_BT_RCG_CFG_DIV_MASK |                                                            \
     (DAGU_BT_RCG_CFG_SRC_SEL_MASK << DAGU_BT_RCG_CFG_SRC_SEL_SHIFT) |                     \
     (DAGU_BT_RCG_CFG_MODE_MASK << DAGU_BT_RCG_CFG_MODE_SHIFT) |                           \
     DAGU_BT_RCG_CFG_HW_CLK_CTRL)

/* gcc_parent_map_0: {P_BI_TCXO, 0}, {P_GPLL0_OUT_MAIN, 1}, {P_GPLL0_OUT_EVEN, 6},
 * {P_CORE_BI_PLL_TEST_SE, 7}. GPLL0 is 600 MHz on kona (the table's F(100000000,
 * P_GPLL0_OUT_MAIN, 6, 0, 0) only works at 600 MHz), so gpll0_out_even is 300 MHz. */
#define DAGU_BT_RCG_SRC_XO              0u
#define DAGU_BT_RCG_SRC_GPLL0_MAIN      1u
#define DAGU_BT_RCG_SRC_GPLL0_EVEN      6u
#define DAGU_BT_RCG_SRC_TEST            7u
#define DAGU_BT_GCC_XO_HZ               19200000u
#define DAGU_BT_GCC_GPLL0_MAIN_HZ       600000000u
#define DAGU_BT_GCC_GPLL0_EVEN_HZ       300000000u

/* The one frequency table row 115200 baud needs, from gcc-kona.c:590:
 *   F(7372800, P_GPLL0_OUT_EVEN, 1, 384, 15625)
 * 300 MHz * 384 / 15625 = 7,372,800 Hz, with pre_div 1 (the driver's divider encoding is
 * "rate * 2 / (field + 1)", so pre_div 1 is the /1 field value 1). The MND block stores N as
 * ~(n - m), which is what daguBtRcgImage.n holds: 0xC476 for this row.
 *
 * The pre_div 1 detail is why this probe programs *this* row instead of trusting whatever rate
 * the boot loader left: it is the only encoding of a QUP RCG rate whose value is unambiguous
 * under clk-rcg2's half-integer divider formula (2 / (1 + 1) = 1), and 7.3728 MHz is exactly
 * 32 x the 3.6864 MHz sampling clock 115200 baud needs. */
#define DAGU_BT_RCG_TARGET_HZ           7372800u
#define DAGU_BT_RCG_TARGET_DIV          1u
#define DAGU_BT_RCG_TARGET_M            384u
#define DAGU_BT_RCG_TARGET_N            15625u

/* SE6 branch halt status (gcc-kona.c:2815-2816: gcc_qupv3_wrap0_s6_clk.halt_reg = 0x1772c,
 * BRANCH_HALT_VOTED); bit 31 reads 1 while the branch is off. */
#define DAGU_BT_GCC_SE6_HALT_REG        0x1772cu
#define DAGU_BT_BRANCH_CLK_OFF QCOM_CBCR_CLK_OFF

/* GPLL0, the parent SE6's RCG row divides down. The probe does not vote it (every QUP consumer on
 * this board already needs it and the USB bring-up enables it at boot), but it does check it: a
 * GPLL0 that is off or unlocked means the RCG below cannot produce a clock, and that is a
 * different fact from "the controller is silent". Offsets as the working USB code uses them
 * (package/UsbDagu/DaguUsbHw.h: GCC_GPLL0_MODE 0x0, GCC_GPLL0_ENABLE 0x52018, LOCK BIT(31)). */
#define DAGU_BT_GCC_GPLL0_MODE_REG QCOM_GCC_GPLL0_STATUS
#define DAGU_BT_GCC_GPLL0_ENABLE_REG    0x52018u
#define DAGU_BT_GCC_GPLL0_ENABLE_BIT    BIT(0)
#define DAGU_BT_GCC_GPLL0_LOCK QCOM_GCC_GPLL_LOCK_DET
/* UART oversampling. msm_geni_serial.c:80 says UART_OVERSAMPLING = 32, but that is only half of
 * the story on this SoC: QUPv3 2.5.0 (kona, SE_HW_PARAM reports the same version here) samples the
 * RX line at 16x, and Qualcomm's driver reaches that by *doubling the divider* -- see
 * `if (IS_ENABLED(CONFIG_SERIAL_MSM_GENI_HALF_SAMPLING)) clk_div *= 2;` in
 * msm_geni_serial_earlycon_setup(), and CONFIG_SERIAL_MSM_GENI_HALF_SAMPLING=y in
 * arch/arm64/configs/vendor/{kona,dagu_user}_defconfig. The net divisor for 115200 is therefore
 * 7372800 / (115200 * 16) = 4, i.e. S_CLK_CFG = 0x41, which is exactly what the two ports that
 * are proven on hardware program: Sm8250GeniUart.c ("SM8250 QUPv3 HW version is 0x20050000
 * (2.5.0), which uses 16x UART oversampling", ser_clk = baud * 16 * div) and J716fWcnProbe.cpp
 * ("7.3728 MHz / (4 * 16) = 115200 bps exact", clkCfg = (4 << 4) | 1). The previous 32x divisor
 * of 2 programmed 0x21 and made the SE transmit at 230400 baud -- the controller cannot answer a
 * frame it never framed. */
#define DAGU_BT_UART_OVERSAMPLING       16u

/* ---------------------------------------------------------------------------------------------
 * 4. TLMM: the six pins this bring-up touches.
 *
 * Every one of them is on the NORTH tile (pinctrl-kona.c:1450-1466 and :1666), so the physical
 * block is 0x0F000000 + 0x00900000 + 0x1000 * gpio. The explicit constants below are what the
 * probe hands to qcomTlmmConfig() and what the host test asserts against qcomTlmmEncodeCtl().
 * Nothing here writes a pad: the ctl word below is the *encoder's* answer, and the probe reaches
 * the hardware through package/_Qcom/pinctrl so the write is an in-lock read-modify-write of bits
 * 9:0 (the egpio/reserved bits above them survive, which a whole-word write would clear).
 *
 * Function numbers come out of the PINGROUP() macro's funcs[] initialiser, which starts with
 * msm_mux_gpio at slot 0 and then takes f1..f9 as slots 1..9:
 *   gpio16..gpio19  PINGROUP(16, NORTH, qup6, NA, ...) -> `qup6` is slot 1 (pinctrl-kona.c:1456-1459).
 *                   The four pins of the qup6 group carry a FIXED role per pad, and on this SoC that
 *                   order is CTS(16) RTS(17) TX(18) RX(19) -- *not* TX(16) RX(17) CTS(18) RTS(19),
 *                   which is what the first three boots of this probe assumed. Three independent
 *                   sources:
 *
 *                     a) kona-pinctrl.dtsi:176-213 names the qupv3_se6_4uart sub-states by role:
 *                        qupv3_se6_ctsrx = gpio16 + gpio19 (the group's two *inputs*, CTS and RX,
 *                        in that order), qupv3_se6_rts = gpio17, qupv3_se6_tx = gpio18 -- the active
 *                        states are qupv3_se6_ctsrx / qupv3_se6_rts / qupv3_se6_tx, and the
 *                        pl011-equivalent reading is "cts = 16, rts = 17, tx = 18, rx = 19".
 *                     b) kona-qupv3.dtsi:85-87 qupv3_se6_4uart's `interrupts-extended = <GIC_SPI 607>,
 *                        <&tlmm 19 0>`: the wake-up line `qcom,wakeup-byte = <0xFD>` is watched on
 *                        the UART's RX pad, so gpio19 is RX.
 *                     c) refs/.../J716fWcnBoard.h:8-9,34-37 and J716fWcnProbe.cpp:422-425, the port
 *                        that runs on this SoC family, name the same four pads: CTS 16, RTS 17,
 *                        TX 18, RX 19, all on the `qup6` function.
 *
 *                   Linux is indifferent because all four pads are muxed to `qup6` either way --
 *                   a pad's *signal* assignment is hardware -- but the per-role bias below is
 *                   not: with the roles reversed the pull-up meant for RX lands on the RTS pad and
 *                   the RX pad is left floating, which is the v63 -> v64 change in GENI_IOS bit 0
 *                   (RX_DATA_IN 1 -> 0).
 *   gpio16..19      qup6 is their *only* alternate function, so slot 1 is unambiguous
 *   gpio21          PINGROUP(21, NORTH, qup7, ...) but this board uses it as the QCA bt-reset
 *                   GPIO (kona-mtp.dtsi), i.e. function 0, driven low then high
 *   gpio124         PINGROUP(124, NORTH, qup_l5, mdp_vsync, phase_flag1, ...) but this board
 *                   reads it as the module's SW_CTRL strap: function 0, input
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_GPIO_UART_CTS    16u
#define DAGU_BT_GPIO_UART_RTS    17u
#define DAGU_BT_GPIO_UART_TX     18u
#define DAGU_BT_GPIO_UART_RX     19u
#define DAGU_BT_GPIO_RESET       21u
#define DAGU_BT_GPIO_SW_CTRL     124u

#define DAGU_BT_PIN_FUNC_GPIO    0u
#define DAGU_BT_PIN_FUNC_QUP6    1u /* gpio16..19's only alternate function (qup6, slot 1) */
#define DAGU_BT_PIN_FUNC_QUP_L5  2u /* gpio124's first non-GPIO slot (qup_l5); untouched here */

/* ctl-register block addresses (the io/intr words follow at +0x4/+0x8/+0xc). */
#define DAGU_BT_TLMM_GPIO16_PHYS 0x0F910000ULL
#define DAGU_BT_TLMM_GPIO17_PHYS 0x0F911000ULL
#define DAGU_BT_TLMM_GPIO18_PHYS 0x0F912000ULL
#define DAGU_BT_TLMM_GPIO19_PHYS 0x0F913000ULL
#define DAGU_BT_TLMM_GPIO21_PHYS 0x0F915000ULL
#define DAGU_BT_TLMM_GPIO124_PHYS 0x0F97C000ULL

/* The four qup6 roles, in the SoC's pad order (see above). `daguBtUartPin()` is the single source
 * of truth the probe builds its pad table from and the host test asserts against, so a pin-map
 * correction can never again leave the log line, the ctl writes and the test disagreeing about
 * which pad is RX -- which is exactly how the v64 run ended up pulling up the RTS pad and leaving
 * the RX pad floating. */
enum DaguBtUartRole : UINT32 {
    DAGU_BT_ROLE_CTS = 0,
    DAGU_BT_ROLE_RTS = 1,
    DAGU_BT_ROLE_TX = 2,
    DAGU_BT_ROLE_RX = 3,
    DAGU_BT_ROLE_COUNT = 4,
};

static inline UINT32 daguBtUartPin(UINT32 role)
{
    switch (role) {
    case DAGU_BT_ROLE_CTS: return DAGU_BT_GPIO_UART_CTS;
    case DAGU_BT_ROLE_RTS: return DAGU_BT_GPIO_UART_RTS;
    case DAGU_BT_ROLE_TX: return DAGU_BT_GPIO_UART_TX;
    case DAGU_BT_ROLE_RX: return DAGU_BT_GPIO_UART_RX;
    default: return 0xffffffffu;
    }
}

static inline const CHAR8 *daguBtUartRoleName(UINT32 role)
{
    switch (role) {
    case DAGU_BT_ROLE_CTS: return "cts";
    case DAGU_BT_ROLE_RTS: return "rts";
    case DAGU_BT_ROLE_TX: return "tx";
    case DAGU_BT_ROLE_RX: return "rx";
    default: return "";
    }
}

/* UART pads, all four on the qup6 function with 2 mA drive (drive code mA/2-1 = 0) and no TLMM
 * output enable (the GENI block drives OE in function mode). The *bias* is what differs, and it is
 * copied pin by pin from the port that runs on this hardware (refs/.../J716fWcnProbe.cpp:422-425,
 * which names the very same pads -- CTS 16, RTS 17, TX 18, RX 19):
 *
 *   CTS  (gpio16) pull-down  -- so an absent/quiet peer reads 0, i.e. "clear to send"
 *   RTS  (gpio17) no pull    -- GENI drives RFR on it
 *   TX   (gpio18) no pull    -- the SoC drives it
 *   RX   (gpio19) pull-up    -- so an idle line reads 1 (mark) instead of floating
 *
 * The pull on CTS is not cosmetic. SE_GENI_IOS bit 1 is IO2_DATA_IN, the CTS *input*
 * (include/linux/qcom-geni-se.h:269-270), and msm_geni_serial.c:678-681 reads
 * `if (!(geni_ios & IO2_DATA_IN)) mctrl |= TIOCM_CTS;` -- CTS is active low, so bit 1 = 1 means
 * "the peer is telling us not to send". The old code pulled all four pads *up*, which made an
 * unpowered module look like a module that was actively holding the line off and made the bit
 * useless as a diagnostic. It cannot corrupt RX either way, but it is what the reference does.
 *
 * The RX pull-up is the one that decides whether the probe can see anything at all, and it is also
 * the v64 regression: an RX pad with no pull floats, a floating line reads 0, and a UART whose RX
 * sits at 0 is looking at a permanent break (framing error) instead of the idle mark -- GENI_IOS
 * bit 0 then reports 0 even though the pad is correctly muxed. The vendor DT's *active* state for
 * this group (kona-pinctrl.dtsi:176-213) is looser than this table (TX pull-up, RTS pull-down, and
 * bias-disable on the CTS/RX pair); the roles above follow the proven reference instead, because
 * the bias on the two output pads (TX, RTS) is irrelevant once GENI drives them, and the bias on
 * the two inputs is exactly what makes `ios` readable: CTS pull-down, RX pull-up.
 *
 * Reset pad: GPIO function, no pull, 2 mA, output enable -- the level itself goes to the IO word
 * (bit 1), and the QCA bt-reset line idles low (kona-mtp.dtsi's bt_en_sleep is output-low).
 * SW_CTRL pad: GPIO function, no pull, input -- the module drives the line, the SoC only reads. */
#define DAGU_BT_UART_PIN_CFG     qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_UP, 0u, 0)
#define DAGU_BT_RESET_PIN_CFG    qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, 1)
#define DAGU_BT_SW_CTRL_PIN_CFG  qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, 0)

/* The ctl word each role asks for. These are *arguments* for qcomTlmmConfig() now, not words the
 * probe writes itself: the encoder is package/_Qcom/pinctrl's, so the field shifts and the pull
 * order cannot disagree with the unit that programs the pad. */
static inline UINT32 daguBtPinCfgUartTx(VOID)
{
    return qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_NONE, 0u, 0);
}

static inline UINT32 daguBtPinCfgUartRx(VOID)
{
    return qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_UP, 0u, 0);
}

static inline UINT32 daguBtPinCfgUartCts(VOID)
{
    return qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_DOWN, 0u, 0);
}

static inline UINT32 daguBtPinCfgUartRts(VOID)
{
    return qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_QUP6, QCOM_TLMM_PULL_NONE, 0u, 0);
}

static inline UINT32 daguBtPinCfgReset(VOID)
{
    return qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, 1);
}

static inline UINT32 daguBtPinCfgSwCtrl(VOID)
{
    return qcomTlmmEncodeCtl(DAGU_BT_PIN_FUNC_GPIO, QCOM_TLMM_PULL_NONE, 0u, 0);
}

/* IO word for a GPIO output: bit 1 is the driven level, bit 0 reads back (QCOM_TLMM_IO_*). The
 * probe drives the latch through qcomTlmmSetOut() and reads the pad through qcomTlmmReadIn();
 * these two decode the same bits for a report or a host check. */
static inline UINT32 daguBtGpioOutWord(BOOL high)
{
    return (high != false) ? QCOM_TLMM_IO_OUT : 0u;
}

static inline UINT32 daguBtGpioLevel(UINT32 ioWord)
{
    return ((ioWord & QCOM_TLMM_IO_IN) != 0u) ? 1u : 0u;
}

static inline UINT64 daguBtGpioPhys(UINT32 gpio)
{
    return qcomTlmmPinBase(QCOM_TLMM_NORTH, gpio);
}

/* The names the board rows above and the host suite spell (DAGU_BT_* rows, tests/bt_host_tests.cpp).
 * Aliases, never values: they all point at package/_Qcom/pinctrl or package/_Qcom/clk, so a changed
 * field mask moves every user at once. */
#define DAGU_TLMM_NORTH QCOM_TLMM_NORTH
#define DAGU_TLMM_IO_IN QCOM_TLMM_IO_IN
#define DAGU_TLMM_IO_OUT QCOM_TLMM_IO_OUT
#define DAGU_TLMM_CFG_OE QCOM_TLMM_CFG_OE
#define DAGU_TLMM_CFG_DRIVE_MASK QCOM_TLMM_CFG_DRV_MASK
#define DAGU_GCC_BASE QCOM_GCC_BASE
#define DAGU_GCC_SIZE QCOM_GCC_QUP_WINDOW_BYTES
#define DAGU_GCC_QUP_VOTE QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE
#define DAGU_VOTE_WRAP0_S1 QCOM_GCC_VOTE_WRAP0_S1
#define DAGU_VOTE_WRAP0_S4 QCOM_GCC_VOTE_WRAP0_S4

/* ---------------------------------------------------------------------------------------------
 * 5. RPMh: the regulator resources the QCA6390 rail set resolves to on this board, and the vote
 *    that turns them on.
 *
 * THIS IS WHY THE FIRST TWO BOOTS ENDED IN `rx-timeout`. Up to 2026-12-10 the probe powered
 * nothing: it pulsed BT_EN and left every supply exactly where the boot chain left it (see
 * DaguBtProbe.cpp's old "no rail is touched" posture). A QCA6390 whose VDD_AON/VDD_DIG/VDDIO are
 * off cannot drive its UART, so the RX FIFO stays empty and the only thing the probe can report is
 * `outcome=rx-timeout`. Both references power first and reset second:
 *
 *   drivers/bluetooth/bluetooth-power.c:455-600   bluetooth_power(on): vdd_io -> vdd_xtal ->
 *       vdd_core -> vdd_pa -> vdd_ldo -> vdd_aon -> vdd_dig -> vdd_rfa1 -> vdd_rfa2 -> vdd_asd ->
 *       chip_pwd, *then* bt_configure_gpios() (:600-604, and the GPIO order inside
 *       bt_configure_gpios() is EN low, msleep(50), EN high, msleep(50), read SW_CTRL).
 *   refs/.../J716fWcnProbe.cpp:78-90,355-400      the same board class, 7 rails, voted over RPMh
 *       before BT_EN: smpa6 950 (aon/dig), smpf2 950 (dig on that board), smpa4 1800 (VDDIO),
 *       smpa5 1900 (rfa1), smpc8 1350 (rfa2), ldoc5 1800, ldoa16 3025 (asd).
 *
 * What *this* board's DT says (FDT .cache/device-dump-20261201/fdt.dts, vendor/bt_qca6390):
 *
 *   fdt.dts:39780  qca,bt-vdd-aon-supply  = <&pm8150_s6>   -> rpmh-resource smpa6
 *                  qcom,rpmh-regulator-smpa6, init 0x927c0 uV, DT voltage level 0xe7ef0 = 950 mV
 *   fdt.dts:39781  qca,bt-vdd-dig-supply  = <&pm8150_s6>   -> smpa6 again (same phandle 0xa9)
 *   fdt.dts:39782  qca,bt-vdd-rfa1-supply = <&pm8150_s5>   -> smpa5, level 0x1e8480 = 2000 mV
 *   fdt.dts:39783  qca,bt-vdd-rfa2-supply = <&pm8150a_s8>  -> smpc8, level 0x149970 = 1350 mV
 *   fdt.dts:39784  qca,bt-vdd-asd-supply  = <&pm8150_l16>  -> ldoa16, level 0x2e2480 = 3024 mV
 *
 * and the fifth rail the BT node does NOT name but the module needs, because the QCA6390's UART
 * I/O pads are powered from the shared WLAN/BT VDDIO:
 *
 *   fdt.dts:8130   wlan node  vdd-wlan-io-supply = <&pm8150_s4>  -> smpa4, 0x1b7740 = 1800 mV
 *
 * The pre-2026-12-10 mapping in this header had three of the four wrong (dig spelled smpc8, rfa2
 * spelled ldoa16, asd missing) and VDDIO missing entirely -- the previous values are archived in
 * the DaguBtCore.h history, the table below is what the FDT and bluetooth-power.c agree on.
 *
 * Why five and not the reference's seven (asked after the v64 run): the two rails that port votes and
 * this one does not are *not* supplies of this board's BT node, and neither is a missing vote --
 *
 *   smpf2 (pm8009_s2)  is the *generic* Xiaomi SM8250 BT node's qca,bt-vdd-dig
 *                      (refs/dagu/kernel_devicetree/qcom/xiaomi-sm8250-common.dtsi:148). dagu's own
 *                      dtsi overrides it to &pm8150_s6 (dagu-sm8250.dtsi:1230-1231), which is the
 *                      same smpa6 the AON input already resolves to -- the shipped FDT agrees
 *                      (both supplies are phandle 0xa9), so dig needs no second vote. The WLAN node
 *                      keeps `qcom,cmd_db_name = "smpf2"` only as its CPR PMIC address
 *                      (fdt.dts:8136; cnss2/power.c:938-971), which is a WLAN-only consumer.
 *   ldoc5 1800         is the reference board's wlan-ant-switch (J716fWcnProbe.cpp:86), an antenna
 *                      switch on the WLAN side; this board's bt_qca6390 node has no such supply and
 *                      the WLAN node does not name it either.
 *
 * So DAGU_BT_RAIL_COUNT = 5 covers every *-supply of fdt.dts:39777-39793 plus the shared VDDIO, and
 * the rail log line's five names are the whole set the module needs to drive its UART.
 * The vote itself is an RPMh *aggregated* active-set request, the same mechanism
 * package/UsbDagu/DaguUsbCdc.cpp:767-971 and package/Audio/dsp/DaguRpmhVote.cpp:268-331 already
 * use on this board: writing EN=1 with a voltage the resource already lists cannot brown anything
 * out (aggregation keeps the highest constraint) and it does not remove another owner's vote.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtRail : UINT32 {
    DAGU_BT_RAIL_VDDIO = 0, /* smpa4  @ 1800 mV -- bt+wlan shared VDDIO (fdt.dts:8130) */
    DAGU_BT_RAIL_AON = 1,   /* smpa6  @  950 mV -- bt-vdd-aon (fdt.dts:39780) */
    DAGU_BT_RAIL_RFA1 = 2,  /* smpa5  @ 2000 mV -- bt-vdd-rfa1 (fdt.dts:39782) */
    DAGU_BT_RAIL_RFA2 = 3,  /* smpc8  @ 1350 mV -- bt-vdd-rfa2 (fdt.dts:39783) */
    DAGU_BT_RAIL_ASD = 4,   /* ldoa16 @ 3024 mV -- bt-vdd-asd (fdt.dts:39784) */
    DAGU_BT_RAIL_COUNT = 5
};

static inline const CHAR8 *daguBtRailName(UINT32 rail)
{
    switch (rail) {
    case DAGU_BT_RAIL_VDDIO: return "smpa4";
    case DAGU_BT_RAIL_AON: return "smpa6";
    case DAGU_BT_RAIL_RFA1: return "smpa5";
    case DAGU_BT_RAIL_RFA2: return "smpc8";
    case DAGU_BT_RAIL_ASD: return "ldoa16";
    default: return "";
    }
}

/* Voltage each rail is asked for, in mV -- the unit of RPMH_REGULATOR_REG_VRM_VOLTAGE
 * (drivers/regulator/rpmh-regulator.c:473 names the register "mv" and :996 divides uV by 1000
 * before writing it). These are the DT's qca,bt-vdd-*-voltage-level values, not new ones. */
static inline UINT32 daguBtRailMillivolts(UINT32 rail)
{
    switch (rail) {
    case DAGU_BT_RAIL_VDDIO: return 1800u;
    case DAGU_BT_RAIL_AON: return 950u;
    case DAGU_BT_RAIL_RFA1: return 2000u;
    case DAGU_BT_RAIL_RFA2: return 1350u;
    case DAGU_BT_RAIL_ASD: return 3024u;
    default: return 0u;
    }
}

/* ---- RPMh register layout (rpmh-regulator.c:87-100: VOLTAGE=0, ENABLE=1, MODE=2 words, and
 * "Register addresses are calculated as: base_addr + sizeof(u32) * reg_index").
 * RPMH_REGULATOR_MODE_HPM is 7; bluetooth-power.c never asks for a lower mode and the reference's
 * vote uses 7 as well (J716fWcnProbe.cpp:334). */
#define DAGU_BT_VRM_VOLTAGE_REG 0x0u
#define DAGU_BT_VRM_ENABLE_REG  0x4u
#define DAGU_BT_VRM_MODE_REG    0x8u
#define DAGU_BT_VRM_MODE_HPM    7u
#define DAGU_BT_VRM_ENABLED     1u

/* ---------------------------------------------------------------------------------------------
 * 5b. The AOP command database and the RSC transaction: one authority, not a private copy.
 *
 * A rail vote needs the RPMh register address of the resource, and that address is not a constant:
 * it is an entry in the AOP's command database ("qcom,cmd-db", reserved-memory@80860000 via this
 * board's FDT; package/UsbDagu/DaguUsbHw.h:90-91). Bluetooth used to carry a private
 * byte-for-byte copy of the cmd-db parser, a private 8 KiB mirror of 0x80860000 and a private
 * DRV-2 map of 0x18220000 with TCS 1 hard-wired as "its" slot. All three are gone: the database
 * geometry, the parse, the Active-TCS claim and the register sequence live in
 * package/_Qcom/rpmh/DaguRpmh.cpp, which UsbDagu, Media/Audio, Media/Video and this probe share --
 * one parser, one leased slot pool, one completion-latch sequence, so an offset cannot be right in
 * one driver and wrong in another. What stays here is what is genuinely Bluetooth's:
 *
 *   - the rail table (resource name + mV), §5;
 *   - the three VRM command words, in rpmh-regulator.c's order (daguBtRailVoteWords below);
 *   - the console's status vocabulary (DaguBtCmdDbStatus), which `bt.status` prints and whose
 *     meaning must not change just because the lookup moved.
 * ------------------------------------------------------------------------------------------- */

/* An 8-byte command-database name field: the longest resource name that can be looked up. */
#define DAGU_BT_CMDDB_NAME 8u

static inline UINT16 daguBtReadLe16(const UINT8 *bytes)
{
    return (UINT16)((UINT16)bytes[0] | ((UINT16)bytes[1] << 8));
}

static inline UINT32 daguBtReadLe32(const UINT8 *bytes)
{
    return (UINT32)bytes[0] | ((UINT32)bytes[1] << 8) | ((UINT32)bytes[2] << 16) |
           ((UINT32)bytes[3] << 24);
}

/* Reasons a lookup can fail, so `bt.status` can say which rather than "no rails". The values are
 * part of the console's output and are unchanged by the move to the shared parser; the mapping
 * from the shared module's kRpmh* codes is daguBtCmdDbStatusForRpmh() below. */
enum DaguBtCmdDbStatus : UINT32 {
    DAGU_BT_CMDDB_OK = 0,
    DAGU_BT_CMDDB_ARGUMENT = 1,
    DAGU_BT_CMDDB_NO_MAGIC = 2, /* the window is not a command database */
    DAGU_BT_CMDDB_CORRUPT = 3,  /* an offset/count leaves the image */
    DAGU_BT_CMDDB_NOT_FOUND = 4 /* a well-formed database without that resource name */
};

/* dagu_qcom::kRpmh* -> the console's own vocabulary. Total on purpose: every failure the shared
 * parser and the shared window path can report lands on one of the four codes above, so
 * `bt.status` never prints a number that means nothing.
 *   kRpmhNotFound   -> NOT_FOUND   the database is fine, this rail is not in it
 *   kRpmhNoMagic    -> NO_MAGIC    a short image or a bad magic
 *   kRpmhNoWindow   -> NO_MAGIC    the window itself is unavailable (nothing to parse)
 *   kRpmhCorrupt    -> CORRUPT     offsets/counts leave the image, or a zero address
 *   anything else   -> ARGUMENT    a null argument or a code this probe does not produce
 */
static inline UINT32 daguBtCmdDbStatusForRpmh(INT32 rc)
{
    switch (rc) {
    case dagu_qcom::kRpmhOk: return DAGU_BT_CMDDB_OK;
    case dagu_qcom::kRpmhNotFound: return DAGU_BT_CMDDB_NOT_FOUND;
    case dagu_qcom::kRpmhNoMagic: return DAGU_BT_CMDDB_NO_MAGIC;
    case dagu_qcom::kRpmhNoWindow: return DAGU_BT_CMDDB_NO_MAGIC;
    case dagu_qcom::kRpmhCorrupt: return DAGU_BT_CMDDB_CORRUPT;
    default: return DAGU_BT_CMDDB_ARGUMENT;
    }
}

/* Look up one resource name and return its RPMh register address in *address. The parse itself is
 * dagu_qcom::ParseCmdDbEntry (package/_Qcom/rpmh/DaguRpmh.cpp) -- the same geometry UsbDagu and the
 * audio survey use -- behind the console's status codes. The host test still feeds it a synthetic
 * image, so the fixture that pins "smpa6 -> 0x00123400" still runs; it now runs against the one
 * parser the whole tree uses. */
static inline UINT32 daguBtCmdDbLookup(const UINT8 *db, UINTN bytes, const CHAR8 *name,
                                       UINT32 *address)
{
    if (db == nullptr || name == nullptr || address == nullptr) {
        return DAGU_BT_CMDDB_ARGUMENT;
    }
    dagu_qcom::RpmhResource resource;
    const UINT32 status =
        daguBtCmdDbStatusForRpmh(dagu_qcom::ParseCmdDbEntry(db, bytes, name, &resource));
    if (status == DAGU_BT_CMDDB_OK) {
        *address = resource.addr;
    }
    return status;
}

/* The three command words one VRM vote needs, in the order rpmh-regulator.c writes them and in the
 * order dagu_qcom::SendActive() programs them into one Active TCS: MODE at +8, VOLTAGE at +0 (mV),
 * ENABLE at +4. */
static inline VOID daguBtRailVoteWords(UINT32 baseAddress, UINT32 millivolts, UINT32 *addrs,
                                       UINT32 *values)
{
    addrs[0] = baseAddress + DAGU_BT_VRM_MODE_REG; /* mode is programmed first, as the kernel does */
    values[0] = DAGU_BT_VRM_MODE_HPM;
    addrs[1] = baseAddress + DAGU_BT_VRM_VOLTAGE_REG;
    values[1] = millivolts;
    addrs[2] = baseAddress + DAGU_BT_VRM_ENABLE_REG;
    values[2] = DAGU_BT_VRM_ENABLED;
}

/* ---- The transaction itself is dagu_qcom::SendActive(): one Active TCS leased out of DRV-2's two
 * (qcom,tcs-config = <2 2 0 3 1 3 3 1>, fdt.dts:5910), claimed in the module's software ownership
 * bitmap, confirmed against CONTROL.TRIGGER / CMD_ENABLE, triggered, polled on the completion latch
 * inside the TCS region (DRV-2 + 0x0D04) and reclaimed on every path. This probe no longer names a
 * slot, a stride or a poll budget: with UsbDagu, Media/Audio and Media/Video already voting through
 * that pool there is no "Bluetooth's TCS 1" to own, and a request that arrives while both slots are
 * genuinely busy gets -EBUSY with nothing written instead of a stolen or half-programmed TCS. */

/* ---------------------------------------------------------------------------------------------
 * 6. Timings. The reset pulse is the QCA6390's BT_EN sequence: hold the line low long enough for
 * the module's own POR to complete, release it, and leave the ROM enough time to bring up its
 * crystal and its UART before the first HCI command.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_RESET_LOW_MS      100u
#define DAGU_BT_RESET_SETTLE_MS   160u
/* Longest the PMIC slew may take after the rails are voted and before BT_EN is released; the
 * reference waits 25 ms at the same point (refs/.../J716fWcnProbe.cpp:398). */
#define DAGU_BT_RAIL_SETTLE_MS    25u
#define DAGU_BT_TX_DONE_TIMEOUT_US 20000u
#define DAGU_BT_TX_WM_TIMEOUT_US   5000u
#define DAGU_BT_RX_TIMEOUT_MS     250u
/* How many FIFO-status polls collectRxTail() may take after uartStopRx() when it rescues the bytes
 * the cancel flushed. One round drains as many entries as the status word reports, so this only
 * bounds a status word that never settles. See DaguBtProbe.cpp collectRxTail(). */
#define DAGU_BT_RX_TAIL_TRIES     64u
#define DAGU_BT_RCG_UPDATE_TRIES  500u /* clk-rcg2's own 500 x 1 us update budget */
#define DAGU_BT_RCG_ROOT_TRIES    500u /* the same budget for settling CMD_ROOT_OFF */
#define DAGU_BT_BRANCH_HALT_TRIES 500u

/* ---------------------------------------------------------------------------------------------
 * 7. HCI: the frames Phase A needs and the parsers that decide whether the answer is good.
 *
 * The wire format is H:4 (Bluetooth Core v5.2 Vol 4 Part A): one indicator byte, then the packet.
 *   command  01 <opcode LE16> <plen> <params...>
 *   event    04 <event code> <plen> <params...>
 *   Command Complete (0x0E) params: <num_hci_cmd_packets> <opcode LE16> <return params...>
 * and for HCI_Reset the return parameter is a single Status byte, so a good answer is exactly
 * 04 0E 04 01 03 0C 00.
 *
 * WHY HCI_Reset IS NOT THE FIRST FRAME ON THE WIRE (the 2026-12-10 `rx-timeout`):
 * a QCA6390 just released from reset is running its ROM boot stage, and that stage does not answer
 * standard HCI commands. Every reference that talks to this part opens with the QCA vendor command
 * EDL_PATCH_VER_REQ (opcode 0xFC00, sub-command 0x19, no other parameters -- the five bytes
 * `01 00 FC 01 19`) and only sends HCI_Reset *after* the TLV patch has been downloaded:
 *
 *   drivers/bluetooth/btqca.c:40-42        cmd = EDL_PATCH_VER_REQ_CMD; __hci_cmd_sync_ev(...)
 *   drivers/bluetooth/btqca.h:21-24        EDL_PATCH_CMD_OPCODE 0xFC00, _VER_REQ_CMD 0x19
 *   drivers/bluetooth/hci_qca.c:1166-1181  "ROME setup" -> qca_set_speed() -> qca_read_soc_version()
 *   drivers/bluetooth/btqca.c:385          qca_send_reset() (HCI_OP_RESET), i.e. from inside
 *                                          qca_uart_setup(), after the patch is downloaded
 *   refs/.../J716fWcnProbe.cpp:1041-1046   kGetVerCmd = 01 00 FC 01 19, live on a QCA6390
 *
 * A probe that puts HCI_Reset first therefore sends a frame the ROM has no reason to answer, and
 * the only observable is `outcome=rx-timeout` on a completely silent RX FIFO. Both answer shapes
 * are decoded below, because the QCA firmware generations disagree and
 * refs/.../J716fWcnBoard.h:277-303 accepts both from a real capture.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_H4_COMMAND              0x01u
#define DAGU_BT_H4_ACL                  0x02u
#define DAGU_BT_H4_SCO                  0x03u
#define DAGU_BT_H4_EVENT                0x04u

#define DAGU_BT_HCI_OP_RESET            0x0C03u /* OGF 0x03 (Controller & Baseband), OCF 0x0003 */
#define DAGU_BT_HCI_OP_QCA_EDL_VER      0xFC00u /* QCA vendor: EDL_PATCH_CMD_OPCODE (btqca.h:21) */
#define DAGU_BT_HCI_EVT_COMMAND_COMPLETE 0x0Eu
#define DAGU_BT_HCI_EVT_VENDOR          0xFFu
#define DAGU_BT_QCA_SUBOP_EDL_VER       0x19u   /* EDL_PATCH_VER_REQ_CMD (btqca.h:24) */

/* struct edl_event_hdr (btqca.h:86-90) is {u8 cresp; u8 rtype;} and struct rome_version
 * (btqca.h:92-97) is {le32 product_id; le16 patch_ver; le16 rome_ver; le32 soc_id}. The vendor
 * event form is 04 FF <0x0E> <cresp> <rtype> <12 bytes>, i.e. 17 bytes; the Command Complete form
 * a QCA6390 actually returns on GENI UART (J716fWcnBoard.h:277-290, live capture) is 21 bytes:
 *   04 0E 12 01 00 FC 00 19 0C <12 bytes of rome_version>
 * i.e. status 0x00 at [6], the echoed sub-command at [7], one more firmware byte at [8], and the
 * struct at [9]. Both shapes are accepted; the raw bytes are always logged. */
#define DAGU_BT_QCA_EDL_CMD_RES         0x00u /* EDL_CMD_REQ_RES_EVT (btqca.h:29) */
#define DAGU_BT_QCA_EDL_APP_VER_RES     0x02u /* EDL_APP_VER_RES_EVT (btqca.h:31) */
#define DAGU_BT_QCA_VER_PARAMS          12u   /* sizeof(struct rome_version) */
#define DAGU_BT_QCA_VER_VENDOR_LEN      (DAGU_BT_HCI_EVT_HDR_LEN + 2u + DAGU_BT_QCA_VER_PARAMS)
#define DAGU_BT_QCA_VER_CC_LEN          21u
#define DAGU_BT_QCA_VER_CC_DATA_AT      9u    /* rome_version inside the Command Complete frame */
#define DAGU_BT_QCA_VER_VENDOR_DATA_AT  5u    /* rome_version inside the vendor event */
/* Smallest Command Complete parameter block that still carries the echoed sub-command:
 * ncmd(1) + opcode(2) + status(1) + sub-command(1). */
#define DAGU_BT_QCA_VER_CC_MIN_PARAMS   5u

#define DAGU_BT_HCI_CMD_HDR_LEN         4u /* indicator + opcode LE16 + plen */
#define DAGU_BT_HCI_EVT_HDR_LEN         3u /* indicator + event code + plen */
#define DAGU_BT_HCI_CC_MIN_PARAMS       4u /* ncmd + opcode + status */
#define DAGU_BT_HCI_RESET_FRAME_LEN     4u /* 01 03 0c 00 */
#define DAGU_BT_HCI_RESET_EVENT_LEN     7u /* 04 0e 04 01 03 0c 00 */
#define DAGU_BT_QCA_VER_FRAME_LEN       5u /* 01 00 fc 01 19 */
#define DAGU_BT_HCI_MAX_FRAME           260u /* a 255-byte parameter block plus its 4-byte header */

enum DaguBtParseStatus : UINT32 {
    DAGU_BT_PARSE_OK = 0,
    DAGU_BT_PARSE_SHORT = 1, /* fewer bytes than the H4 header itself */
    DAGU_BT_PARSE_NOT_EVENT = 2, /* the H4 indicator is not 0x04 */
    DAGU_BT_PARSE_TRUNCATED = 3, /* the declared parameter length exceeds the buffer */
    DAGU_BT_PARSE_WRONG_EVENT = 4, /* the event code is not the one being parsed */
    DAGU_BT_PARSE_BAD_PAYLOAD = 5, /* too few parameters for the fields that must be there */
    DAGU_BT_PARSE_WRONG_OPCODE = 6, /* Command Complete / vendor event for another command */
    DAGU_BT_PARSE_WRONG_SUBOP = 7, /* vendor event for another sub-command */
    DAGU_BT_PARSE_STATUS = 8, /* the frame is well formed; the controller reported a failure */
    DAGU_BT_PARSE_BAD_LENGTH = 9, /* a frame whose length is not the one its shape requires */
};

/* Decoded Command Complete (0x0E) event. `result` points into the caller's buffer. */
struct DaguBtHciEventView {
    UINT8       numCommands;
    UINT16      opcode;
    UINT8       status;
    UINT8       paramLen;
    UINT32      resultLen;
    const UINT8 *result;
};

/* Decoded vendor (0xFF) event: <struct edl_event_hdr{cresp, rtype}> <result...>. The two bytes are
 * NOT a sub-opcode and a status: btqca.h:86-90 names them cresp (0x00 = EDL_CMD_REQ_RES_EVT) and
 * rtype (which response this is -- 0x02 = EDL_APP_VER_RES_EVT for the version query, 0x19 for the
 * ROM-patch version, 0x04 for a TLV download segment). The earlier spelling compared rtype against
 * zero, so a perfectly good answer read as "status non-zero". */
struct DaguBtVendorEvent {
    UINT8       cresp;
    UINT8       rtype;
    UINT32      resultLen;
    const UINT8 *result;
};

/* QCA EDL_PATCH_VER_REQ answer, i.e. struct rome_version (btqca.h:92-97) decoded: product id, the
 * ROM patch version, the ROM version and the SoC id. A live QCA6390 returns
 *   product_id 0x00000010, patch_ver 0x0D2B, rome_ver 0x0200, soc_id 0x400A0200
 * (refs/.../J716fWcnBoardTest.c:12-33). `eventCode` records which of the two accepted shapes the
 * answer arrived in, so a console reader can tell a ROM (0x0E) from a patched (0xFF) controller. */
struct DaguBtQcaVersion {
    UINT32 productId;
    UINT16 patchVer;
    UINT16 romVersion;
    UINT32 socId;
    UINT8  eventCode;
};

/* Build any HCI command as H4: indicator, opcode (little endian), parameter length, parameters.
 * Returns the frame length, or 0 when the buffer cannot hold it. */
static inline UINTN daguBtBuildCommand(UINT8 *out, UINTN capacity, UINT16 opcode,
                                       const UINT8 *params, UINT8 paramLen)
{
    if (out == nullptr || capacity < DAGU_BT_HCI_CMD_HDR_LEN + (UINTN)paramLen) {
        return 0u;
    }
    if (paramLen != 0u && params == nullptr) {
        return 0u;
    }
    out[0] = DAGU_BT_H4_COMMAND;
    out[1] = (UINT8)(opcode & 0xffu);
    out[2] = (UINT8)(opcode >> 8);
    out[3] = paramLen;
    for (UINT8 i = 0u; i < paramLen; i++) {
        out[4u + i] = params[i];
    }
    return DAGU_BT_HCI_CMD_HDR_LEN + (UINTN)paramLen;
}

/* 01 03 0C 00 */
static inline UINTN daguBtBuildHciReset(UINT8 *out, UINTN capacity)
{
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_RESET, nullptr, 0u);
}

/* 01 00 FC 01 19 */
static inline UINTN daguBtBuildQcaEdlGetVersion(UINT8 *out, UINTN capacity)
{
    const UINT8 param = DAGU_BT_QCA_SUBOP_EDL_VER;
    return daguBtBuildCommand(out, capacity, DAGU_BT_HCI_OP_QCA_EDL_VER, &param, 1u);
}

/* Command Complete. Strict about the H4 header and the declared length, permissive about trailing
 * bytes (a UART read can carry the next event's first bytes; the caller re-frames from `paramLen`). */
static inline DaguBtParseStatus daguBtParseCommandComplete(const UINT8 *frame, UINTN length,
                                                           DaguBtHciEventView *view)
{
    if (frame == nullptr || view == nullptr || length < DAGU_BT_HCI_EVT_HDR_LEN) {
        return DAGU_BT_PARSE_SHORT;
    }
    if (frame[0] != DAGU_BT_H4_EVENT) {
        return DAGU_BT_PARSE_NOT_EVENT;
    }
    const UINT32 paramLen = frame[2];
    if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen > length) {
        return DAGU_BT_PARSE_TRUNCATED;
    }
    if (frame[1] != DAGU_BT_HCI_EVT_COMMAND_COMPLETE) {
        return DAGU_BT_PARSE_WRONG_EVENT;
    }
    if (paramLen < DAGU_BT_HCI_CC_MIN_PARAMS) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    view->numCommands = frame[3];
    view->opcode = daguBtReadLe16(frame + 4);
    view->status = frame[6];
    view->paramLen = (UINT8)paramLen;
    view->result = frame + 7;
    view->resultLen = paramLen - DAGU_BT_HCI_CC_MIN_PARAMS;
    return DAGU_BT_PARSE_OK;
}

/* True only for the exact Phase A answer: a Command Complete for HCI_Reset with status 0 and no
 * return parameters. Anything else (a different opcode, a non-zero status, extra bytes) is a
 * different fact and the caller reports which. */
static inline BOOL daguBtIsHciResetComplete(const UINT8 *frame, UINTN length)
{
    DaguBtHciEventView view;
    if (daguBtParseCommandComplete(frame, length, &view) != DAGU_BT_PARSE_OK) {
        return false;
    }
    return view.opcode == DAGU_BT_HCI_OP_RESET && view.status == 0u && view.resultLen == 0u &&
           view.paramLen == DAGU_BT_HCI_CC_MIN_PARAMS;
}

/* Command Complete for a specific opcode: OK only when the controller answered that command and
 * reported status 0. Used by the probe so a stray event can never read as success. */
static inline DaguBtParseStatus daguBtMatchCommandComplete(const UINT8 *frame, UINTN length,
                                                           UINT16 opcode, UINT8 *status)
{
    DaguBtHciEventView view;
    const DaguBtParseStatus parsed = daguBtParseCommandComplete(frame, length, &view);
    if (parsed != DAGU_BT_PARSE_OK) {
        return parsed;
    }
    if (view.opcode != opcode) {
        return DAGU_BT_PARSE_WRONG_OPCODE;
    }
    if (status != nullptr) {
        *status = view.status;
    }
    return (view.status == 0u) ? DAGU_BT_PARSE_OK : DAGU_BT_PARSE_STATUS;
}

/* Vendor event: 04 FF <plen> <sub-opcode> <status> <result...>. */
static inline DaguBtParseStatus daguBtParseVendorEvent(const UINT8 *frame, UINTN length,
                                                       DaguBtVendorEvent *view)
{
    if (frame == nullptr || view == nullptr || length < DAGU_BT_HCI_EVT_HDR_LEN) {
        return DAGU_BT_PARSE_SHORT;
    }
    if (frame[0] != DAGU_BT_H4_EVENT) {
        return DAGU_BT_PARSE_NOT_EVENT;
    }
    const UINT32 paramLen = frame[2];
    if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen > length) {
        return DAGU_BT_PARSE_TRUNCATED;
    }
    if (frame[1] != DAGU_BT_HCI_EVT_VENDOR) {
        return DAGU_BT_PARSE_WRONG_EVENT;
    }
    if (paramLen < 2u) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
    view->cresp = frame[3];
    view->rtype = frame[4];
    view->result = frame + DAGU_BT_QCA_VER_VENDOR_DATA_AT;
    view->resultLen = paramLen - 2u;
    return DAGU_BT_PARSE_OK;
}

/* The 12 bytes of struct rome_version, decoded from wherever the accepted shape put them. */
static inline VOID daguBtDecodeRomeVersion(const UINT8 *p, UINT8 eventCode,
                                           DaguBtQcaVersion *version)
{
    version->productId = daguBtReadLe32(p);
    version->patchVer = daguBtReadLe16(p + 4);
    version->romVersion = daguBtReadLe16(p + 6);
    version->socId = daguBtReadLe32(p + 8);
    version->eventCode = eventCode;
}

/* QCA EDL_PATCH_VER_REQ (0xFC00 / 0x19) answer, in either of the two shapes a QCA part uses.
 *
 *   0x0E Command Complete, 21 bytes (what a QCA6390 ROM actually returns -- live capture in
 *        refs/.../J716fWcnBoardTest.c:12-33):
 *          04 0E 12 01 00 FC 00 19 0C <product:4> <patch:2> <rom:2> <soc:4>
 *        The Command Complete header is checked strictly (ncmd ignored, opcode must be 0xFC00,
 *        status must be 0, the echoed sub-command at [7] must be 0x19) and then the struct is
 *        read from [9]. [8] is one firmware byte no reference names, so it is skipped, not
 *        interpreted.
 *   0xFF vendor event, 17 bytes (btqca.c:41-42's HCI_EV_VENDOR path):
 *          04 FF 0E 00 02 <product:4> <patch:2> <rom:2> <soc:4>
 *
 * A frame that is neither is reported as the specific reason instead of being read past. */
static inline DaguBtParseStatus daguBtParseQcaVersion(const UINT8 *frame, UINTN length,
                                                      DaguBtQcaVersion *version)
{
    if (version == nullptr) {
        return DAGU_BT_PARSE_BAD_PAYLOAD;
    }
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

    if (frame[1] == DAGU_BT_HCI_EVT_COMMAND_COMPLETE) {
        if (paramLen < DAGU_BT_HCI_CC_MIN_PARAMS) {
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        if (daguBtReadLe16(frame + 4) != DAGU_BT_HCI_OP_QCA_EDL_VER) {
            return DAGU_BT_PARSE_WRONG_OPCODE;
        }
        if (frame[6] != 0u) {
            return DAGU_BT_PARSE_STATUS;
        }
        /* [7] is the echoed sub-command. Absent (paramLen 4) means the controller answered the
         * opcode but carried no version block at all. */
        if (paramLen < DAGU_BT_QCA_VER_CC_MIN_PARAMS) {
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        if (frame[7] != DAGU_BT_QCA_SUBOP_EDL_VER) {
            return DAGU_BT_PARSE_WRONG_SUBOP;
        }
        if (DAGU_BT_HCI_EVT_HDR_LEN + paramLen <
            DAGU_BT_QCA_VER_CC_DATA_AT + DAGU_BT_QCA_VER_PARAMS) {
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        daguBtDecodeRomeVersion(frame + DAGU_BT_QCA_VER_CC_DATA_AT, DAGU_BT_HCI_EVT_COMMAND_COMPLETE,
                                version);
        return DAGU_BT_PARSE_OK;
    }

    if (frame[1] == DAGU_BT_HCI_EVT_VENDOR) {
        DaguBtVendorEvent view;
        const DaguBtParseStatus parsed = daguBtParseVendorEvent(frame, length, &view);
        if (parsed != DAGU_BT_PARSE_OK) {
            return parsed;
        }
        if (view.cresp != DAGU_BT_QCA_EDL_CMD_RES) {
            return DAGU_BT_PARSE_STATUS;
        }
        if (view.rtype != DAGU_BT_QCA_EDL_APP_VER_RES) {
            return DAGU_BT_PARSE_WRONG_SUBOP;
        }
        if (view.resultLen < DAGU_BT_QCA_VER_PARAMS) {
            return DAGU_BT_PARSE_BAD_PAYLOAD;
        }
        daguBtDecodeRomeVersion(view.result, DAGU_BT_HCI_EVT_VENDOR, version);
        return DAGU_BT_PARSE_OK;
    }

    return DAGU_BT_PARSE_WRONG_EVENT;
}

/* ---------------------------------------------------------------------------------------------
 * 8. Clock arithmetic: the same two operations the RCG hardware and the UART divider implement,
 * so the probe can verify a readback instead of trusting it and the host test can pin the numbers
 * the FTBL row implies.
 * ------------------------------------------------------------------------------------------- */

/* Raw RCG words, exactly as read back: CFG_RCGR, M_REG, N_REG, D_REG. `d` is carried so the probe
 * writes the same four words __clk_rcg2_configure() writes (~n into D_REG) and `bt.status` can show
 * what was there; the rate decoder, like clk_rcg2_recalc_rate(), reads only cfg/m/n. */
struct DaguBtRcgImage {
    UINT32 cfg;
    UINT32 m;
    UINT32 n;
    UINT32 d;
};

static inline UINT32 daguBtRcgParentHz(UINT32 srcSel)
{
    switch (srcSel) {
    case DAGU_BT_RCG_SRC_XO: return DAGU_BT_GCC_XO_HZ;
    case DAGU_BT_RCG_SRC_GPLL0_MAIN: return DAGU_BT_GCC_GPLL0_MAIN_HZ;
    case DAGU_BT_RCG_SRC_GPLL0_EVEN: return DAGU_BT_GCC_GPLL0_EVEN_HZ;
    default: return 0u; /* test clock: not a rate this probe can reason about */
    }
}

/* clk-rcg2's calc_rate(), verbatim: if the divider field is non-zero the parent is scaled by
 * 2/(field+1); if the mode field is non-zero the MND ratio applies with n reconstructed from
 * ~N_REG + M_REG. The probe uses this to (a) confirm its own 7.3728 MHz row read back, where the
 * formula is exact because pre_div is 1, and (b) derive a divider from whatever rate a previous
 * owner left behind. A row whose divider field is neither 0 nor 1 is reported at the value this
 * formula gives, which is the value the kernel's own clock framework would report for it. */
static inline UINT32 daguBtRcgDecodeHz(const DaguBtRcgImage &image)
{
    const UINT32 parent = daguBtRcgParentHz((image.cfg >> DAGU_BT_RCG_CFG_SRC_SEL_SHIFT) &
                                            DAGU_BT_RCG_CFG_SRC_SEL_MASK);
    if (parent == 0u) {
        return 0u;
    }

    UINT64 hz = parent;
    const UINT32 div = image.cfg & DAGU_BT_RCG_CFG_DIV_MASK;
    if (div != 0u) {
        hz = (hz * 2u) / ((UINT64)div + 1u);
    }
    const UINT32 mode = (image.cfg >> DAGU_BT_RCG_CFG_MODE_SHIFT) & DAGU_BT_RCG_CFG_MODE_MASK;
    if (mode != 0u) {
        const UINT64 m = image.m & DAGU_BT_RCG_MND_MASK;
        const UINT64 n = ((~image.n) & DAGU_BT_RCG_MND_MASK) + m;
        if (n == 0u) {
            return 0u;
        }
        hz = (hz * m) / n;
    }
    return (hz > 0xffffffffULL) ? 0xffffffffu : (UINT32)hz;
}

/* M_REG: the numerator, plain. */
static inline UINT32 daguBtRcgMWord(UINT32 m)
{
    return m & DAGU_BT_RCG_MND_MASK;
}

/* N_REG: the hardware keeps ~(n - m) here (__clk_rcg2_configure writes ~(f->n - f->m)). */
static inline UINT32 daguBtRcgNWord(UINT32 m, UINT32 n)
{
    return (~(n - m)) & DAGU_BT_RCG_MND_MASK;
}

/* D_REG: the hardware keeps ~n here (__clk_rcg2_configure writes ~f->n), which is a different
 * value from N_REG's ~(n - m) whenever m != 0 -- the probe used to leave D holding its reset word. */
static inline UINT32 daguBtRcgDWord(UINT32 n)
{
    return (~n) & DAGU_BT_RCG_MND_MASK;
}

/* CFG_RCGR as a read-modify-write: only the fields clk-rcg2 owns move, every other bit keeps the
 * value that was read. Equivalent to the driver's regmap_update_bits(cmd_rcgr + CFG_REG, mask,
 * cfg), and it is what keeps bit 20 (HW_CLK_CTRL_MODE) set without the probe having to guess. */
static inline UINT32 daguBtRcgMergeCfg(UINT32 current, UINT32 wanted)
{
    return (current & ~DAGU_BT_RCG_CFG_WRITE_MASK) |
           (wanted & DAGU_BT_RCG_CFG_WRITE_MASK);
}

/* CMD_RCGR transitions, one per named step so the caller cannot write a bare 0x1 that would drop
 * CMD_ROOT_EN in the same cycle it asks for the commit. */
static inline UINT32 daguBtRcgCmdForceEnable(UINT32 cmd)
{
    return cmd | DAGU_BT_RCG_CMD_ROOT_EN;
}

static inline UINT32 daguBtRcgCmdWithUpdate(UINT32 cmd)
{
    return cmd | DAGU_BT_RCG_CMD_UPDATE;
}

static inline UINT32 daguBtRcgCmdClearForceEnable(UINT32 cmd)
{
    return cmd & ~DAGU_BT_RCG_CMD_ROOT_EN;
}

/* True while the RCG's root is off -- the state in which CMD_UPDATE never self-clears. */
static inline BOOL daguBtRcgRootOff(UINT32 cmd)
{
    return (cmd & DAGU_BT_RCG_CMD_ROOT_OFF) != 0u;
}

/* The CFG_RCGR/M/N/D words for the 7.3728 MHz FTBL row this probe programs. */
static inline DaguBtRcgImage daguBtRcgTargetImage(VOID)
{
    DaguBtRcgImage image;
    image.cfg = (DAGU_BT_RCG_TARGET_DIV & DAGU_BT_RCG_CFG_DIV_MASK) |
                ((DAGU_BT_RCG_SRC_GPLL0_EVEN & DAGU_BT_RCG_CFG_SRC_SEL_MASK)
                 << DAGU_BT_RCG_CFG_SRC_SEL_SHIFT) |
                DAGU_BT_RCG_CFG_MODE_DUAL_EDGE | DAGU_BT_RCG_CFG_HW_CLK_CTRL;
    image.m = daguBtRcgMWord(DAGU_BT_RCG_TARGET_M);
    image.n = daguBtRcgNWord(DAGU_BT_RCG_TARGET_M, DAGU_BT_RCG_TARGET_N);
    image.d = daguBtRcgDWord(DAGU_BT_RCG_TARGET_N);
    return image;
}

/* S_CLK_CFG for a wanted baud: SER_CLK_EN plus round(clock / (baud * 16)) in the divider field.
 * Returns 0 when no legal divider exists (the caller then reports the clock as unusable). */
static inline UINT32 daguBtSerClkCfg(UINT32 serHz, UINT32 baud)
{
    if (serHz == 0u || baud == 0u) {
        return 0u;
    }
    const UINT64 want = (UINT64)baud * DAGU_BT_UART_OVERSAMPLING;
    UINT64 div = ((UINT64)serHz + want / 2u) / want;
    if (div == 0u) {
        div = 1u; /* a clock slower than the sampling rate still gets the slowest legal divider */
    }
    if (div > DAGU_BT_SER_CLK_DIV_MASK) {
        return 0u;
    }
    return DAGU_BT_SER_CLK_EN | ((UINT32)div << DAGU_BT_SER_CLK_DIV_SHIFT);
}

/* Divider field of an S_CLK_CFG word (0 when the enable bit is missing). */
static inline UINT32 daguBtSerClkDiv(UINT32 serClkCfg)
{
    if ((serClkCfg & DAGU_BT_SER_CLK_EN) == 0u) {
        return 0u;
    }
    return (serClkCfg >> DAGU_BT_SER_CLK_DIV_SHIFT) & DAGU_BT_SER_CLK_DIV_MASK;
}

/* The baud a (clock, S_CLK_CFG) pair actually produces, for the probe's log line. */
static inline UINT32 daguBtSerBaud(UINT32 serHz, UINT32 serClkCfg)
{
    const UINT32 div = daguBtSerClkDiv(serClkCfg);
    if (div == 0u || serHz == 0u) {
        return 0u;
    }
    return serHz / (div * DAGU_BT_UART_OVERSAMPLING);
}

/* ---------------------------------------------------------------------------------------------
 * 8b. FIFO packing and the RX watermarks: what a GENI UART needs before its FIFOs mean what the
 * driver thinks they mean.
 *
 * GENI packs up to four protocol words into one FIFO entry, and the vector pairs in
 * TX/RX_PACKING_CFG0/1 say how. `se_get_packing_config()` (drivers/platform/msm/qcom-geni-se.c
 * :605-638) is the reference, and the words it produces are the ones both proven ports write:
 * TX 4 x 8 bits = cfg0 0x0004380e / cfg1 0x000c3e0e (J716fWcnProbe.cpp initUart6Common(), and the
 * kernel's own se_get_packing_config(8, 4, false) for every non-console port), RX 1 x 8 bits =
 * cfg0 0x0000000f / cfg1 0 (the FIFO console and J716fWcnProbe's FIFO polling mode, so that one
 * received byte is one FIFO entry and no stale timeout has to expire first).
 *
 * This is what stage 7 was missing: the writer pushed four bytes per FIFO entry while both packing
 * registers still held whatever the bootloader left behind, so the entry it handed the sequencer
 * and the byte count in UART_TX_TRANS_LEN disagreed. The TX command then never completes --
 * `stage=7 outcome=tx-fail`.
 * ------------------------------------------------------------------------------------------- */
struct DaguBtPackingImage {
    UINT32 cfg0;
    UINT32 cfg1;
};

/* se_get_packing_config(): bitsPerWord bits per protocol word, wordsPerEntry words per FIFO entry,
 * msbToLsb selects the bit order inside a word. Returns {0, 0} for an unsupported shape. */
static inline DaguBtPackingImage daguBtPackingConfig(UINT32 bitsPerWord, UINT32 wordsPerEntry,
                                                     BOOL msbToLsb)
{
    DaguBtPackingImage image = {0u, 0u};
    if (bitsPerWord == 0u || bitsPerWord > 32u || wordsPerEntry == 0u) {
        return image;
    }

    const UINT32 bpw = bitsPerWord;
    const UINT32 ceilBpw = ((bpw & 7u) != 0u) ? ((bpw & ~7u) + 8u) : bpw;
    const UINT32 iter = (ceilBpw * wordsPerEntry) >> 3;
    if (iter == 0u || iter > 4u) {
        return image;
    }

    const BOOL msbFirst = (msbToLsb != false);
    const UINT32 idxStart = msbFirst ? (bpw - 1u) : 0u;
    const INT32 idxDelta = msbFirst ? -8 : 8;
    UINT32 vec[4] = {0u, 0u, 0u, 0u};
    UINT32 tempBpw = bpw;
    UINT32 idx = idxStart;

    for (UINT32 i = 0u; i < iter; i++) {
        const UINT32 len = (tempBpw < 8u) ? (tempBpw - 1u) : 7u;
        vec[i] = (idx << 5) | ((msbFirst ? 1u : 0u) << 4) | (len << 1);
        if ((INT32)tempBpw - 8 <= 0) {
            idx = ((i + 1u) * 8u) + idxStart;
            tempBpw = bpw;
        } else {
            idx = (UINT32)((INT32)idx + idxDelta);
            tempBpw -= 8u;
        }
    }
    /* The stop bit: without it the sequencer never ends the FIFO entry. */
    vec[iter - 1u] |= 1u;

    image.cfg0 = vec[0] | (vec[1] << 10);
    image.cfg1 = vec[2] | (vec[3] << 10);
    return image;
}

/* FIFO depth in words, from SE_HW_PARAM_0 (TX) or SE_HW_PARAM_1 (RX). */
static inline UINT32 daguBtFifoDepth(UINT32 hwParam)
{
    return (hwParam >> DAGU_BT_FIFO_DEPTH_SHIFT) & DAGU_BT_FIFO_DEPTH_MASK;
}

/* The level at which the SE de-asserts RFR, i.e. the point where it tells the controller to stop.
 * msm_geni_serial.c:2289 set_rfr_wm() uses rx_fifo_depth - 2; the FIFO-polled port clamps that to
 * 2 for a FIFO of four words or less (J716fWcnProbe.cpp initUart6Common()). Without this register
 * the SE never opens RFR and START_READ's UART_PARAM_RFR_OPEN has nothing to open, so every byte
 * the controller sends stays in the controller: `outcome=rx-timeout` with a silent RX FIFO. */
static inline UINT32 daguBtRxRfrWatermark(UINT32 rxFifoDepthWords)
{
    return (rxFifoDepthWords > 4u) ? (rxFifoDepthWords - 2u) : 2u;
}

/* The two GENI sequencer command words this probe writes, as words rather than as literals at the
 * call site so the host test can pin them:
 *   START_TX    M_CMD0 = 01 <opcode 1> | 0 params
 *   START_READ  S_CMD0 = 01 <opcode 1> | UART_PARAM_RFR_OPEN (BIT(7))
 * Both opcodes are 1 (msm_geni_serial.c:90 UART_START_TX, :94 UART_START_READ) broadcast into
 * bits 31:27 (M_OPCODE_SHFT). The RFR_OPEN parameter is what tells the SE to drive RFR itself,
 * which is only meaningful once RX_RFR_WATERMARK_REG holds a level -- and it is the difference
 * between "the module may send" and "the module is told to hold everything". */
static inline UINT32 daguBtStartTxWord(VOID)
{
    return (DAGU_BT_UART_START_TX << DAGU_BT_CMD_OPCODE_SHIFT);
}

static inline UINT32 daguBtStartReadWord(VOID)
{
    return (DAGU_BT_UART_START_READ << DAGU_BT_CMD_OPCODE_SHIFT) | DAGU_BT_UART_PARAM_RFR_OPEN;
}

/* SE_GENI_IOS decode. Only the two bits the kernel names exist (qcom-geni-se.h:269-270): bit 0 is
 * RX_DATA_IN (the line level, 1 = idle/mark) and bit 1 is IO2_DATA_IN (CTS, 0 = asserted/ready).
 * Everything above bit 1 is undocumented here and is reported raw. */
static inline UINT32 daguBtIosRxDataIn(UINT32 ios)
{
    return ios & 1u;
}

static inline UINT32 daguBtIosCtsAsserted(UINT32 ios)
{
    return ((ios & 2u) == 0u) ? 1u : 0u;
}

/* ---------------------------------------------------------------------------------------------
 * 9. Probe outcome: one code per way Phase A can stop, so `bt.status` answers "where" instead of
 * "no". DAGU_BT_PROBE_OK is the only value that claims the controller answered HCI_Reset.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtProbeOutcome : UINT32 {
    DAGU_BT_PROBE_IDLE = 0, /* not attempted: `dagu-bt` absent or 0 */
    DAGU_BT_PROBE_OK = 1, /* the handshake was answered *and* HCI_Reset completed, status 0 */
    DAGU_BT_PROBE_NO_WINDOW = 2, /* a register window could not be mapped */
    DAGU_BT_PROBE_CLK_FAIL = 3, /* the SE6 clock did not come up / did not decode to its target */
    DAGU_BT_PROBE_NO_FW = 4, /* GENI readable but no firmware, or firmware is not UART */
    DAGU_BT_PROBE_TX_FAIL = 5, /* the TX sequencer never completed the command */
    DAGU_BT_PROBE_RX_TIMEOUT = 6, /* nothing (or an incomplete H4 event) came back */
    DAGU_BT_PROBE_BAD_EVENT = 7, /* bytes came back, but not the Command Complete for HCI_Reset */
    DAGU_BT_PROBE_STATUS_NONZERO = 8, /* the Command Complete carried a non-zero status */
    DAGU_BT_PROBE_BUSY = 9, /* another run is in progress */
    /* The transport works and the controller answered, but it answered the QCA EDL_PATCH_VER_REQ
     * rather than HCI_Reset -- i.e. the module is alive in its ROM boot stage, which is the honest
     * end of Phase A on this part (btqca.c:40-42, hci_qca.c:1166-1181, J716fWcnProbe.cpp:1042).
     * Distinct from OK so a reader never mistakes "ROM answered" for "HCI is up", and distinct
     * from RX_TIMEOUT so a silent RX FIFO is never reported when the wire actually carried bytes. */
    DAGU_BT_PROBE_ROM_ALIVE = 10,
    DAGU_BT_PROBE_NO_POWER = 11, /* an RPMh rail vote for the module did not complete */
    DAGU_BT_PROBE_OUTCOME_MAX = 11,
};

static inline const CHAR8 *daguBtProbeOutcomeName(UINT32 outcome)
{
    switch (outcome) {
    case DAGU_BT_PROBE_IDLE: return "idle";
    case DAGU_BT_PROBE_OK: return "ok";
    case DAGU_BT_PROBE_NO_WINDOW: return "no-window";
    case DAGU_BT_PROBE_CLK_FAIL: return "clk-fail";
    case DAGU_BT_PROBE_NO_FW: return "no-fw";
    case DAGU_BT_PROBE_TX_FAIL: return "tx-fail";
    case DAGU_BT_PROBE_RX_TIMEOUT: return "rx-timeout";
    case DAGU_BT_PROBE_BAD_EVENT: return "bad-event";
    case DAGU_BT_PROBE_STATUS_NONZERO: return "status-nonzero";
    case DAGU_BT_PROBE_BUSY: return "busy";
    case DAGU_BT_PROBE_ROM_ALIVE: return "rom-alive";
    case DAGU_BT_PROBE_NO_POWER: return "no-power";
    default: return "unknown";
    }
}

/* ---------------------------------------------------------------------------------------------
 * 9b. `bt.probe loopback`: a self-test of the SE itself, not a Phase A stage.
 *
 * The loopback shorts TX back into RX inside the sequencer (SE_UART_LOOPBACK_CFG = 1), so it needs
 * no module, no rail and no pad -- which is exactly why it is the right first command on a board
 * whose UART never produced a byte: it separates "the SE, its FIFOs, its packing and its divider
 * work" from "the module does not answer". It deliberately does NOT reuse DaguBtProbeOutcome,
 * whose values mean "where Phase A stopped", so a passing loopback can never be misread as an HCI
 * success.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtLoopbackStatus : UINT32 {
    DAGU_BT_LOOPBACK_NOT_RUN = 0, /* `bt.probe loopback` was never asked for on this boot */
    DAGU_BT_LOOPBACK_OK = 1, /* all five bytes came back byte-for-byte */
    DAGU_BT_LOOPBACK_NO_WINDOW = 2, /* the SE6 and/or GCC window could not be mapped */
    DAGU_BT_LOOPBACK_CLK_FAIL = 3, /* the SE6 clock did not come up */
    DAGU_BT_LOOPBACK_NO_FW = 4, /* the SE has no UART firmware (nothing to loop back through) */
    DAGU_BT_LOOPBACK_TX_FAIL = 5, /* the TX sequencer never completed */
    DAGU_BT_LOOPBACK_RX_TIMEOUT = 6, /* the short is enabled but nothing came back */
    DAGU_BT_LOOPBACK_MISMATCH = 7, /* bytes came back and they are not the pattern */
};

static inline const CHAR8 *daguBtLoopbackStatusName(UINT32 status)
{
    switch (status) {
    case DAGU_BT_LOOPBACK_NOT_RUN: return "not-run";
    case DAGU_BT_LOOPBACK_OK: return "ok";
    case DAGU_BT_LOOPBACK_NO_WINDOW: return "no-window";
    case DAGU_BT_LOOPBACK_CLK_FAIL: return "clk-fail";
    case DAGU_BT_LOOPBACK_NO_FW: return "no-fw";
    case DAGU_BT_LOOPBACK_TX_FAIL: return "tx-fail";
    case DAGU_BT_LOOPBACK_RX_TIMEOUT: return "rx-timeout";
    case DAGU_BT_LOOPBACK_MISMATCH: return "mismatch";
    default: return "unknown";
    }
}

static inline const CHAR8 *daguBtParseStatusName(UINT32 status)
{
    switch (status) {
    case DAGU_BT_PARSE_OK: return "ok";
    case DAGU_BT_PARSE_SHORT: return "short";
    case DAGU_BT_PARSE_NOT_EVENT: return "not-event";
    case DAGU_BT_PARSE_TRUNCATED: return "truncated";
    case DAGU_BT_PARSE_WRONG_EVENT: return "wrong-event";
    case DAGU_BT_PARSE_BAD_PAYLOAD: return "bad-payload";
    case DAGU_BT_PARSE_WRONG_OPCODE: return "wrong-opcode";
    case DAGU_BT_PARSE_WRONG_SUBOP: return "wrong-subop";
    case DAGU_BT_PARSE_STATUS: return "status";
    case DAGU_BT_PARSE_BAD_LENGTH: return "bad-length";
    default: return "unknown";
    }
}

/* ---------------------------------------------------------------------------------------------
 * 10. The `bt.*` console family: which line is ours and which verb it names.
 *
 * This lived in the probe TU as `cursor[4] == 'p'` and friends, on a cursor pointing at the 'b'
 * of "bt." -- so the code compared the character *after* the verb's first letter ('t', 'r', 'h')
 * and no bt.* command ever matched: the device answered `unknown bt command` to all five. The
 * matching lives here instead, length-checked and exact, so the host test can pin every spelling
 * and so a future verb cannot reintroduce the off-by-one.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtCommand : UINT32 {
    DAGU_BT_COMMAND_NONE = 0,    /* not a bt.* line: the console keeps it */
    DAGU_BT_COMMAND_STATUS = 1,  /* bt.status                  */
    DAGU_BT_COMMAND_PROBE = 2,   /* bt.probe [noreset|loopback] */
    DAGU_BT_COMMAND_TRACE = 3,   /* bt.trace [all|clear]       */
    DAGU_BT_COMMAND_HELP = 4,    /* bt.help                    */
    DAGU_BT_COMMAND_PHASEB = 5,  /* bt.phaseb [slow]           */
    DAGU_BT_COMMAND_IRQTEST = 6, /* bt.irqtest [slow]          */
    DAGU_BT_COMMAND_SK = 7,      /* bt.sk [status|start|stop]  */
    DAGU_BT_COMMAND_UNKNOWN = 8  /* bt.<something else>: ours, so answer with bt.help */
};

/* What a console line resolved to. `rest` is the first character after the verb token (the
 * whitespace or the terminator, never null), i.e. the verb's own argument list. */
struct DaguBtCommandLine {
    UINT32       command;
    const CHAR8 *rest;
};

#define DAGU_BT_COMMAND_PREFIX     "bt."
#define DAGU_BT_COMMAND_PREFIX_LEN 3u

/* Exact, length-checked word match: "prob" is not "probe" and "probe" is not "probex". */
static inline BOOL daguBtTokenIs(const CHAR8 *token, UINTN length, const CHAR8 *word)
{
    UINTN i = 0u;

    for (; i < length && word[i] != '\0'; i++) {
        if (token[i] != word[i]) {
            return false;
        }
    }
    return (i == length) && (word[i] == '\0');
}

/* Skip the console's leading blanks, then match `bt.` and one verb token. */
static inline DaguBtCommandLine daguBtParseCommandLine(const CHAR8 *cmd)
{
    DaguBtCommandLine parsed;

    parsed.command = DAGU_BT_COMMAND_NONE;
    parsed.rest = cmd;
    if (cmd == nullptr) {
        return parsed;
    }

    UINTN at = 0u;
    while (cmd[at] == ' ' || cmd[at] == '\t') {
        at++;
    }
    if (!(cmd[at] == 'b' && cmd[at + 1] == 't' && cmd[at + 2] == '.')) {
        return parsed;
    }

    const CHAR8 *verb = cmd + at + DAGU_BT_COMMAND_PREFIX_LEN;
    UINTN length = 0u;
    while (verb[length] != '\0' && verb[length] != ' ' && verb[length] != '\t' &&
           verb[length] != '\r' && verb[length] != '\n') {
        length++;
    }
    parsed.rest = verb + length;

    if (daguBtTokenIs(verb, length, "status")) {
        parsed.command = DAGU_BT_COMMAND_STATUS;
    } else if (daguBtTokenIs(verb, length, "probe")) {
        parsed.command = DAGU_BT_COMMAND_PROBE;
    } else if (daguBtTokenIs(verb, length, "trace")) {
        parsed.command = DAGU_BT_COMMAND_TRACE;
    } else if (daguBtTokenIs(verb, length, "help")) {
        parsed.command = DAGU_BT_COMMAND_HELP;
    } else if (daguBtTokenIs(verb, length, "phaseb")) {
        parsed.command = DAGU_BT_COMMAND_PHASEB;
    } else if (daguBtTokenIs(verb, length, "irqtest")) {
        /* Phase C-1's single step: SE6's GIC SPI 607 (INTID 639) as a real interrupt, proved by
         * two HCI answers that arrive only because the line fired. Manual like `bt.phaseb`; the
         * boot call site never starts it, so an attached line is never left behind by a boot. */
        parsed.command = DAGU_BT_COMMAND_IRQTEST;
    } else if (daguBtTokenIs(verb, length, "sk")) {
        /* Phase C-1's console mouth: the Skywalk transport is registered and powered only when
         * `dagu-bt-sk=1` or `bt.sk start` asks for it. `sk` (not `skywalk`) because the ABI it
         * fronts -- `com.apple.uart.sk.bluetooth` -- is spelled that way everywhere else. */
        parsed.command = DAGU_BT_COMMAND_SK;
    } else {
        parsed.command = DAGU_BT_COMMAND_UNKNOWN;
    }
    return parsed;
}

/* The argument of `bt.probe`, resolved by exact word so "loop" is not "loopback" and "nore" is
 * not "noreset". A bare `bt.probe` (or any word this probe does not know) means a full Phase A run,
 * which is what the console user expects from the verb alone. */
enum DaguBtProbeArgKind : UINT32 {
    DAGU_BT_PROBE_ARG_RUN = 0,      /* `bt.probe`                 -- full Phase A */
    DAGU_BT_PROBE_ARG_NORESET = 1,  /* `bt.probe noreset`         -- Phase A without the BT_EN pulse */
    DAGU_BT_PROBE_ARG_LOOPBACK = 2, /* `bt.probe loopback`        -- SE TX->RX self-test only */
};

static inline UINT32 daguBtProbeArg(const CHAR8 *rest)
{
    if (rest == nullptr) {
        return DAGU_BT_PROBE_ARG_RUN;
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
    if (daguBtTokenIs(token, length, "loopback")) {
        return DAGU_BT_PROBE_ARG_LOOPBACK;
    }
    if (daguBtTokenIs(token, length, "noreset")) {
        return DAGU_BT_PROBE_ARG_NORESET;
    }
    return DAGU_BT_PROBE_ARG_RUN;
}

#endif /* DAGU_BT_CORE_H */
