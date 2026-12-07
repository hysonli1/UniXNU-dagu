// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure wire-format helpers for the dagu USB CDC-ACM console: the USB descriptors, the
// IEEE 802.3 CRC-32 the decoders use (binascii.crc32), little-endian writers, and the GSC1
// frame header. Header-only and side-effect free so a host test can exercise it.
//
// The GSC1 layout is not invented here: it is the one UniXNU/scripts/debug_screen.py
// (HEADER = struct.Struct('<8sIIHHIIIIII'), 44 bytes) and debug_terminal.py decode, and the
// one scripts/debug_screen_viewer.html renders. Field order and the "CRC over bytes 8..39"
// rule are load-bearing.
#ifndef DAGU_USB_WIRE_H
#define DAGU_USB_WIRE_H

#include "types.h"

// USB VID/PID 0x1209:0x0001 (pid.codes test pool).
// Class 0x02 / subclass 0x02 at the *device* level is what makes Windows 10/11 bind
// usbser.sys with no INF file, and Linux bind cdc_acm with no quirks.
static const UINT8 daguUsbDeviceDesc[18] = {
    18, 0x01, 0x00, 0x02,        // bLength, DEVICE, bcdUSB 2.00
    0x02, 0x02, 0x00, 64,        // CDC class, ACM subclass, protocol 0, bMaxPacketSize0 64
    0x09, 0x12, 0x01, 0x00,      // idVendor 0x1209, idProduct 0x0001 (little-endian)
    0x00, 0x01,                  // bcdDevice 1.00
    1, 2, 3, 1,                  // iManufacturer, iProduct, iSerialNumber, bNumConfigurations
};

// Write a 67-byte CDC-ACM configuration descriptor for either High Speed (512-byte bulk
// packets) or Full Speed (64-byte). Endpoint numbers follow DWC3's physical endpoints:
//   0x82 -> dep5 (EP2 IN, interrupt, 16 bytes, FIFO 2)
//   0x01 -> dep2 (EP1 OUT, bulk, FIFO 0)
//   0x81 -> dep3 (EP1 IN,  bulk, FIFO 1)
// The CDC-ACM configuration descriptor, with the two bulk wMaxPacketSize fields left as
// placeholders (patched by daguUsbBuildConfigDesc; see DAGU_USB_CFG_EP*_MPS_OFF below for the
// offsets and the compile-time proof that they are right). It is file-scope rather than a
// function-local static because XNU's C++ dialect forbids a guard variable.
#ifdef __cplusplus
#define DAGU_USB_CFG_TABLE constexpr
#else
#define DAGU_USB_CFG_TABLE const
#endif
static DAGU_USB_CFG_TABLE UINT8 kUsbCdcConfigTpl[67] = {
    9, 0x02, 67, 0, 2, 1, 0, 0x80, 0xFA,        // config 1, 2 interfaces, bus-powered 500 mA
    9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,      // interface 0: CDC control, ACM, AT
    5, 0x24, 0x00, 0x10, 0x01,                  // CDC header, spec 1.10
    5, 0x24, 0x01, 0x00, 0x01,                  // call management -> data interface 1
    4, 0x24, 0x02, 0x02,                        // ACM: line coding + control line state
    5, 0x24, 0x06, 0x00, 0x01,                  // union: control 0, data 1
    7, 0x05, 0x82, 0x03, 16, 0, 9,              // EP2 IN interrupt 16 B, bInterval 9
    9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,      // interface 1: CDC data
    7, 0x05, 0x01, 0x02, 0, 0, 0,               // EP1 OUT bulk (dep2), mps patched below
    7, 0x05, 0x81, 0x02, 0, 0, 0                // EP1 IN  bulk (dep3), mps patched below
};
#undef DAGU_USB_CFG_TABLE

// Byte offsets of the two bulk wMaxPacketSize fields inside kUsbCdcConfigTpl, derived by
// walking the descriptor chain rather than counted by hand: the EP1 OUT descriptor starts at
// 53 (bLength 7, type 5, ep 0x01, attr 0x02) so its wMaxPacketSize is at 53+4 = 57, and the
// EP1 IN descriptor starts at 60 so its field is at 64.
#define DAGU_USB_CFG_EP_OUT_MPS_OFF 57u
#define DAGU_USB_CFG_EP_IN_MPS_OFF 64u

// The two offsets above are only right if they really point at the wMaxPacketSize field of a
// 7-byte endpoint descriptor for the expected endpoint. Assert it at compile time so a future
// edit to the template cannot silently patch the wrong bytes (that would produce a device that
// enumerates at the wrong bulk size and loses every long transfer).
#ifdef __cplusplus
static_assert(kUsbCdcConfigTpl[DAGU_USB_CFG_EP_OUT_MPS_OFF - 4u] == 7u &&
                  kUsbCdcConfigTpl[DAGU_USB_CFG_EP_OUT_MPS_OFF - 3u] == 0x05u &&
                  kUsbCdcConfigTpl[DAGU_USB_CFG_EP_OUT_MPS_OFF - 2u] == 0x01u,
              "DAGU_USB_CFG_EP_OUT_MPS_OFF is not the EP1 OUT wMaxPacketSize field");
static_assert(kUsbCdcConfigTpl[DAGU_USB_CFG_EP_IN_MPS_OFF - 4u] == 7u &&
                  kUsbCdcConfigTpl[DAGU_USB_CFG_EP_IN_MPS_OFF - 3u] == 0x05u &&
                  kUsbCdcConfigTpl[DAGU_USB_CFG_EP_IN_MPS_OFF - 2u] == 0x81u,
              "DAGU_USB_CFG_EP_IN_MPS_OFF is not the EP1 IN wMaxPacketSize field");
// The whole descriptor has to be exactly as long as its own wTotalLength claims.
static_assert(sizeof(kUsbCdcConfigTpl) == 67u, "CDC configuration descriptor must be 67 bytes");
#endif  // __cplusplus

static inline UINT32 daguUsbBuildConfigDesc(UINT8 *out, UINT16 bulkMps)
{
    const UINT8 mpsLo = (UINT8)(bulkMps & 0xFFu);
    const UINT8 mpsHi = (UINT8)((bulkMps >> 8) & 0xFFu);
    for (UINT32 i = 0; i < 67; ++i) out[i] = kUsbCdcConfigTpl[i];
    out[DAGU_USB_CFG_EP_OUT_MPS_OFF] = mpsLo;
    out[DAGU_USB_CFG_EP_OUT_MPS_OFF + 1u] = mpsHi;
    out[DAGU_USB_CFG_EP_IN_MPS_OFF] = mpsLo;
    out[DAGU_USB_CFG_EP_IN_MPS_OFF + 1u] = mpsHi;
    return 67;
}

// IEEE 802.3 CRC-32, bit-for-bit what Python's binascii.crc32() returns, because the host
// decoders validate every chunk and the whole frame with it.
static inline UINT32 daguUsbCrc32Update(UINT32 crc, const UINT8 *data, UINTN len)
{
    UINT32 c = ~crc;
    for (UINTN i = 0; i < len; ++i) {
        c ^= data[i];
        for (UINT32 b = 0; b < 8; ++b) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

static inline UINT32 daguUsbCrc32(const UINT8 *data, UINTN len)
{
    return daguUsbCrc32Update(0u, data, len);
}

static inline VOID daguUsbPutLe16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static inline VOID daguUsbPutLe32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
    p[2] = (UINT8)((v >> 16) & 0xFFu);
    p[3] = (UINT8)((v >> 24) & 0xFFu);
}

// GSC1 flags, from debug_screen.py. A stop packet (flags == 2 with every other field zero)
// tells the viewer the stream ended; a snapshot packet sets bit 0 on every chunk of the frame.
#define GSC1_FLAG_SNAPSHOT 1u
#define GSC1_FLAG_STOP 2u

// The GSC1 magic, spelled once: MAGIC in debug_screen.py.
static const UINT8 kGsc1Magic[8] = {0x00, 'G', 'S', 'C', '1', '\r', '\n', 0x1A};

// GSC1 header, 44 bytes: magic[8] then '<IIHHIIIIII' then the CRC of the preceding 32 bytes.
// The magic is exactly MAGIC in debug_screen.py: 0x00 'G' 'S' 'C' '1' CR LF 0x1A.
static inline VOID daguUsbGsc1Header(UINT8 out[44], UINT32 frameId, UINT32 flags,
                                     UINT16 width, UINT16 height, UINT32 total,
                                     UINT32 offset, UINT32 size, UINT32 chunkCrc,
                                     UINT32 frameCrc)
{
    for (UINT32 i = 0; i < 8; ++i) out[i] = kGsc1Magic[i];
    daguUsbPutLe32(out + 8, frameId);
    daguUsbPutLe32(out + 12, flags);
    daguUsbPutLe16(out + 16, width);
    daguUsbPutLe16(out + 18, height);
    daguUsbPutLe32(out + 20, total);
    daguUsbPutLe32(out + 24, offset);
    daguUsbPutLe32(out + 28, size);
    daguUsbPutLe32(out + 32, chunkCrc);
    daguUsbPutLe32(out + 36, frameCrc);
    daguUsbPutLe32(out + 40, daguUsbCrc32(out + 8, 32));
}

#endif  // DAGU_USB_WIRE_H
