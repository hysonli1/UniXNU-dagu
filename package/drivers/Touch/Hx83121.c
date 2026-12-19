/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Himax HX83121A protocol layer over the shared GENI SPI master (qcom/geni/QcomGeniSpi.h): bus framing,
 * chip probe and touch event decoding.
 *
 * The register and register-bank numbering follows the vendor hxchipset driver shipped with this board's kernel
 * (drivers/input/touchscreen/hxchipset/himax_ic_HX83121.c), reproduced here without its code:
 *   - a register read is: write the 4-byte little-endian address to register 0x00 (burst off for 1..4 bytes, on for
 *     more), write 0x00 to register 0x0C (read control), then read len bytes from register 0x08;
 *   - a register write is one 8-byte frame to register 0x00: the 4-byte address followed by up to 4 data bytes;
 *   - register 0x13 (1 byte) is the bus liveness check the vendor driver makes before touching anything else;
 *   - the 4-byte chip ID at 0x900000D0 reads {0x00, 0x1a, 0x12, 0x83} on a HX83121A;
 *   - safe mode is entered by writing 0x27 to register 0x31, then 0x95 to register 0x32;
 *   - touch data lives in register 0x30: (10 fingers + 4 width bytes + 2 report bytes + 1 extra) * 4 = 68 bytes. */
#include "Hx83121.h"
#include "DaguTouchBoard.h"

/* Bus (register-bank) interface, one byte per register. */
#define HX_REG_00              ((UINT8)0x00)   /* address latch + register write */
#define HX_REG_08              ((UINT8)0x08)   /* register read data */
#define HX_REG_0C              ((UINT8)0x0C)   /* read control */
#define HX_REG_13              ((UINT8)0x13)   /* bus liveness */
#define HX_REG_30              ((UINT8)0x30)   /* touch event stack */
#define HX_REG_31              ((UINT8)0x31)   /* safe-mode password, low byte */
#define HX_REG_32              ((UINT8)0x32)   /* safe-mode password, high byte */

#define HX_SPI_WRITE           ((UINT8)0xF2)   /* write address phase */
#define HX_SPI_READ            ((UINT8)0xF3)   /* read address phase */
#define HX_SPI_PREFIX          ((UINTN)3)      /* {F3, cmd, 00}: data starts at rx[3] */
#define HX_SPI_MAX_TX          ((UINTN)256)    /* the 4-byte address/8-byte write frames and one 68-byte read fit easily */
#define HX_READ_CTL            ((UINT8)0x00)
#define HX_ID_ADDR             ((UINT8)0xD0)   /* 0x900000D0, little endian, most significant byte first */
#define HX_ID_MODEL            ((UINT8)0x83)   /* id[3]: chip model | 0x80; id[0] is the bus marker (0), logged only */
#define HX_ID_SERIES           ((UINT8)0x12)   /* id[2]: series nibble */
#define HX_ID_VARIANT          ((UINT8)0x1a)   /* id[1]: variant */
#define HX_SAFE_MODE_LOW       ((UINT8)0x27)
#define HX_SAFE_MODE_HIGH      ((UINT8)0x95)
#define HX_ACK_ONE             ((UINT8)0x01)   /* the liveness read of register 0x13 confirms with 0x01 */

/* Event stack layout inside the 68-byte packet: 10 slots of {x, y} then 10 width bytes. */
#define HX_EVENT_POINT_BASE    ((UINTN)0)
#define HX_EVENT_WIDTH_BASE    ((UINTN)40)
#define HX_EVENT_REPORT_OFF    ((UINTN)50)     /* base - 6: report byte; the vendor reads base-5 as the interference count */
#define HX_EVENT_COUNT_OFF     ((UINTN)52)     /* base - 4: finger count in bits 3:0 */
#define HX_EVENT_COUNT_LOW     ((UINT8)0x0F)
#define HX_EVENT_RELEASE       ((UINT8)0xFF)   /* finger count byte of an all-up frame */
#define HX_EVENT_SUM_BYTES     ((UINT8)0x00)   /* sum(packet) & 0xFF == 0 */

/* One address/data phase of len bytes: tx = {F3, cmd, 00, 0 * len}, data arrives in rx[3 .. 3+len-1]. */
static INT32 hx_read(QcomGeniSpi *spi, UINT8 cmd, UINT8 *buf, UINTN len)
{
    UINT8 tx[HX_SPI_MAX_TX];
    UINT8 rx[HX_SPI_MAX_TX];
    if (!spi || !buf || !len || len > HX_SPI_MAX_TX - HX_SPI_PREFIX) return GENI_ERR_PARAM;
    tx[0] = HX_SPI_READ;
    tx[1] = cmd;
    tx[2] = 0x00;
    for (UINTN i = 0; i < len; ++i) tx[HX_SPI_PREFIX + i] = 0x00;
    INT32 ret = qcom_geni_spi_transfer(spi, tx, rx, HX_SPI_PREFIX + len, 0);
    if (ret) return ret;
    for (UINTN i = 0; i < len; ++i) buf[i] = rx[HX_SPI_PREFIX + i];
    return 0;
}

/* One write phase: tx = {F2, cmd, data...}, the controller drives nothing back. */
static INT32 hx_write(QcomGeniSpi *spi, UINT8 cmd, const UINT8 *data, UINTN len)
{
    UINT8 tx[HX_SPI_MAX_TX];
    if (!spi || len > HX_SPI_MAX_TX - 2) return GENI_ERR_PARAM;
    tx[0] = HX_SPI_WRITE;
    tx[1] = cmd;
    for (UINTN i = 0; i < len; ++i) tx[2 + i] = data[i];
    return qcom_geni_spi_transfer(spi, tx, 0, 2 + len, 0);
}

/* Register read of 1..256 bytes: the controller latches an address written without data. */
static INT32 hx_reg_read(QcomGeniSpi *spi, UINT8 addr[4], UINT8 *buf, UINTN len)
{
    UINT8 ctl = HX_READ_CTL;
    if (len > HX_SPI_MAX_TX - HX_SPI_PREFIX) return GENI_ERR_PARAM;
    INT32 ret = hx_write(spi, HX_REG_00, addr, 4);
    if (ret) return ret;
    ret = hx_write(spi, HX_REG_0C, &ctl, 1);
    if (ret) return ret;
    return hx_read(spi, HX_REG_08, buf, len);
}

/* Safe mode: short bus writes F2 31 27 then F2 32 95 (himax_ic_HX83121.c:169,174). */
static INT32 hx_safe_mode(QcomGeniSpi *spi)
{
    UINT8 one = HX_SAFE_MODE_LOW, two = HX_SAFE_MODE_HIGH;
    INT32 ret = hx_write(spi, HX_REG_31, &one, 1);
    if (ret) return ret;
    return hx_write(spi, HX_REG_32, &two, 1);
}

/* Soft exit safe mode: F2 31 00 then F2 32 00 (himax_ic_HX83121.c:250-266). */
static INT32 hx_exit_safe_mode(QcomGeniSpi *spi)
{
    UINT8 zero = 0x00;
    INT32 ret = hx_write(spi, HX_REG_31, &zero, 1);
    if (ret) return ret;
    return hx_write(spi, HX_REG_32, &zero, 1);
}

/* The 4-byte chip ID at 0x900000D0. */
static INT32 hx_read_id(QcomGeniSpi *spi, UINT8 outId[4])
{
    UINT8 id[4] = {0, 0, 0, 0};
    INT32 ret = hx_reg_read(spi, (UINT8[4]){HX_ID_ADDR, 0x00, 0x00, 0x90}, id, 4);
    for (UINTN i = 0; i < 4; ++i) outId[i] = id[i];
    return ret;
}

static BOOL hx_id_ok(const UINT8 outId[4])
{
    return outId[3] == HX_ID_MODEL && outId[2] == HX_ID_SERIES && outId[1] == HX_ID_VARIANT;
}

INT32 hx83121_probe(QcomGeniSpi *spi, UINT8 outId[4])
{
    if (!spi || !outId) return GENI_ERR_PARAM;
    /* Vendor liveness check: read reg 0x13 (1 byte); only checks bus status, not value. */
    UINT8 alive = 0;
    INT32 ret = hx_read(spi, HX_REG_13, &alive, 1);
    if (ret) return ret;

    /* Try reading chip ID directly first, then enter safe mode (F2 31 27 / F2 32 95) if needed. */
    ret = hx_read_id(spi, outId);
    if (ret == 0 && hx_id_ok(outId)) return 0;

    ret = hx_safe_mode(spi);
    if (ret) return ret;
    ret = hx_read_id(spi, outId);
    (void)hx_exit_safe_mode(spi);
    if (ret) return ret;
    return hx_id_ok(outId) ? 0 : GENI_ERR_NODEV;
}

INT32 hx83121_read_frame(QcomGeniSpi *spi, HxTouchFrame *frame)
{
    UINT8 buf[HX83121_EVENT_LEN];
    UINTN i;
    if (!spi || !frame) return GENI_ERR_PARAM;
    INT32 ret = hx_read(spi, HX_REG_30, buf, HX83121_EVENT_LEN);
    if (ret) return ret;

    frame->count = 0;
    frame->rawSel = (UINT8)((buf[HX_EVENT_COUNT_OFF] >> 4) & 0x0Fu);
    frame->overEdge = 0;
    for (i = 0; i < HX83121_MAX_POINTS; ++i) {
        frame->points[i].id = 0;                      /* 0 is reserved for an empty slot */
        frame->points[i].down = 0;
        frame->points[i].x = 0;
        frame->points[i].y = 0;
        frame->points[i].w = 0;
    }

    /* The checksum covers all 68 bytes; the report byte at HX_EVENT_REPORT_OFF is what rawSel logs below. */
    UINT8 sum = 0;
    BOOL any = 0;
    for (i = 0; i < HX83121_EVENT_LEN; ++i) {
        sum = (UINT8)(sum + buf[i]);
        if (buf[i]) any = 1;
    }
    if (!any) return 0;                              /* a silent bus is not an empty frame */
    if (sum != HX_EVENT_SUM_BYTES) return 0;

    /* Byte 52 holds the finger count; 0xFF, or a zero low nibble, is the all-up (release) packet. Both are
     * taken before any coordinate is looked at, so a release carrying stale slot bytes still lifts every finger. */
    UINT8 count = buf[HX_EVENT_COUNT_OFF];
    if (count == HX_EVENT_RELEASE || (count & HX_EVENT_COUNT_LOW) == 0u) return 1;
    frame->count = (UINT8)(count & HX_EVENT_COUNT_LOW);

    for (i = 0; i < HX83121_MAX_POINTS; ++i) {
        UINT16 x = (UINT16)(((UINT16)buf[HX_EVENT_POINT_BASE + 4u * i] << 8) | buf[HX_EVENT_POINT_BASE + 4u * i + 1u]);
        UINT16 y = (UINT16)(((UINT16)buf[HX_EVENT_POINT_BASE + 4u * i + 2u] << 8) | buf[HX_EVENT_POINT_BASE + 4u * i + 3u]);
        /* The vendor driver (himax_common.c:2581-2584) accepts up to panel_max + 7: a finger at the very bottom
         * edge can read 12800..12807 / 20480..20487 for a frame and must not be mistaken for a lift. */
        if (x <= (UINT16)(DAGU_TOUCH_MAX_X + 7u) && y <= (UINT16)(DAGU_TOUCH_MAX_Y + 7u)) {
            if (x >= (UINT16)DAGU_TOUCH_MAX_X || y >= (UINT16)DAGU_TOUCH_MAX_Y) frame->overEdge++;
            frame->points[i].id = (UINT8)(i + 1u);    /* 1..10, never 0 */
            frame->points[i].down = 1;
            frame->points[i].x = x;
            frame->points[i].y = y;
            frame->points[i].w = buf[HX_EVENT_WIDTH_BASE + i];
        }
    }
    return 1;
}
