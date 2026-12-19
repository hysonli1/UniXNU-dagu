// SPDX-License-Identifier: BSD-2-Clause-Patent
// Himax HX83121A touch controller: its SPI framing and the 68-byte touch event packet, as measured on this board's
// controller (Xiaomi Pad 6, dagu). The controller speaks plain 4-wire SPI mode 3 behind the QUPv3 engine driven by
// the shared GENI SPI master (package/_Qcom/geni/QcomGeniSpi.h); every exchange is one full-duplex transfer whose
// first three bytes are the address phase.
//
// Frame format (empirical):
//   write: {0xF2, cmd, ...}                          the controller samples on the trailing clock edge
//   read : {0xF3, cmd, 0x00, 0x00 * len}             full duplex; the data comes back in rx[3 .. 3+len-1]
//
// Probe (read 4 bytes at 0x900000D0, the chip-ID register):
//   {0xF2, 0x00, 0xD0, 0x00, 0x00, 0x90}  = write address 0x900000D0 (little endian)
//   {0xF2, 0x0C, 0x00}                    = read control (4 bytes, byte 2 onwards)
//   {0xF3, 0x08, 0x00, 0, 0, 0, 0}        = fetch the 4 bytes, which land in rx[3..6] -> id[0..3]
//   The ID reads id[0]=0x00 (bus/register marker), id[1]=0x1a, id[2]=0x12, id[3]=0x83 (Himax model | 0x80 part mark).
//   A controller still asleep answers 0: safe mode (F2 31 27, F2 32 95) wakes its bus, after which the ID is read again.
//
// Event loop: {F3, 0x30, 0x00} plus len zero bytes fetches one 68-byte event packet; sum of the 68 bytes & 0xFF must be 0
// (an all-zero packet is not a frame: the controller never sends one and a silent bus is not a release).
#ifndef HX83121_H
#define HX83121_H
#include "types.h"
#include "soc/Qcom/geni/QcomGeniSpi.h"
#ifdef __cplusplus
extern "C" {
#endif

#define HX83121_MAX_POINTS 10u
#define HX83121_EVENT_LEN  68u

typedef struct {
    UINT8  id;      /* active finger: 1..10 (slot index + 1); empty slot: 0 */
    UINT8  down;    /* 1 = active touch, 0 = up */
    UINT16 x;       /* raw 0..12807 (panel max 12800 plus the 7-unit edge slack) */
    UINT16 y;       /* raw 0..20487 (panel max 20480 plus the 7-unit edge slack) */
    UINT8  w;       /* width/pressure */
} HxTouchPoint;

typedef struct {
    UINT8        count;
    UINT8        rawSel;
    UINT32       overEdge;  /* active slots accepted only through the +7 slack (x>=12800 || y>=20480) */
    HxTouchPoint points[HX83121_MAX_POINTS];
} HxTouchFrame;

/* Probe: first F3 13 00 reads 1 byte to check the bus answers, then read 0x900000D0 4 bytes
 * (F2 00 D0 00 00 90 -> F2 0C 00 -> F3 08 00), verifying outId[3]==0x83 && outId[2]==0x12 && outId[1]==0x1a;
 * if the first ID read does not match, safe mode (F2 31 27, F2 32 95) is written and the ID is read once more; the
 * caller resets the controller afterwards.
 * Returns 0 on success, a negative value on failure; outId[4] always receives the last 4 bytes read (for logging). */
INT32 hx83121_probe(QcomGeniSpi *spi, UINT8 outId[4]);

/* Read one 68-byte event packet (F3 30 00 + 68B), check sum(68B)&0xFF==0 and that it is not all zero, then decode the
 * 10 point slots into frame. Active slots carry id = slot + 1 (1..10); id 0 is reserved for empty slots so a
 * controller report can never alias an active finger with an empty one.
 * A count byte of 0xFF, or whose low nibble is 0, is an all-up release frame: frame->count = 0, every slot down = 0,
 * and no residual coordinate is decoded. Otherwise an active slot is accepted when
 * x <= DAGU_TOUCH_MAX_X + 7 && y <= DAGU_TOUCH_MAX_Y + 7 (12807 / 20487, the same window as the vendor driver);
 * frame->overEdge counts slots accepted only through that slack.
 * Returns 1 = valid frame (including a 0-point release frame), 0 = invalid / all zero / checksum mismatch, negative =
 * SPI transfer error. */
INT32 hx83121_read_frame(QcomGeniSpi *spi, HxTouchFrame *frame);

#ifdef __cplusplus
}
#endif
#endif /* HX83121_H */
