// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public entry point and the buffer geometry shared by the dagu USB console's translation
// units. Everything else in package/UsbDagu is private to DaguUsbCdc.cpp.
//
// The console is opt-in: dagu_usb_debug_probe() returns immediately unless the boot
// arguments contain "dagu-usb=1". When it does start, it owns USB0's DWC3 controller in
// device mode and runs one polled kernel thread — no interrupts, no IOKit subclass, no
// driver match, and it never draws on the framebuffer.
#ifndef DAGU_USB_CDC_H
#define DAGU_USB_CDC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Called once during display bring-up (the same place the reference board calls its own
// probe). Gated by "dagu-usb=1"; idempotent; returns after the thread is started, never
// blocks the caller.
void dagu_usb_debug_probe(void);

#ifdef __cplusplus
}
#endif

// ---------------------------------------------------------------------------------------------
// DMA layout: one physically-contiguous, cacheable 64 KiB block, hand-managed with explicit
// ARM64 cache maintenance (the controller and the AP do not share coherency for this range).
//
//   0x0000..0x0FFF  event ring (4 KiB, the controller writes it)
//   0x1000..0x11FF  EP0 TRBs (32 x 16 B, 64 B aligned)
//   0x1200..0x1FFF  EP0 control buffer (64 B aligned)
//   0x2000..0x203F  EP1 OUT (dep2) TRB
//   0x2100..0x28FF  EP1 OUT RX buffer (2 KiB)
//   0x3000..0x303F  EP1 IN (dep3) TRB
//   0x4000..0xFFFF  EP1 IN TX staging (48 KiB, 4096 B aligned)
//
// It has to be physically contiguous: DWC3 programs the event ring address once and every
// TRB carries a 64-bit physical buffer address.
#define DAGU_USB_DMA_TOTAL 0x10000u
#define DAGU_USB_DMA_EVT_OFF 0x0000u
#define DAGU_USB_DMA_EVT_BYTES 0x1000u
#define DAGU_USB_DMA_EP0_TRB_OFF 0x1000u
#define DAGU_USB_DMA_EP0_BUF_OFF 0x1200u
#define DAGU_USB_DMA_EP0_BUF_BYTES 0x0040u
#define DAGU_USB_DMA_EP2_TRB_OFF 0x2000u
#define DAGU_USB_DMA_EP2_BUF_OFF 0x2100u
#define DAGU_USB_DMA_EP2_BUF_BYTES 0x0800u
#define DAGU_USB_DMA_EP3_TRB_OFF 0x3000u
#define DAGU_USB_DMA_EP3_BUF_OFF 0x4000u
// One Bulk IN transfer. The xHCI host splits it into max-packet-size packets anyway; 16 KiB
// keeps a log burst to one STARTTRANSFER while staying well inside the 48 KiB staging area.
#define DAGU_USB_TX_CHUNK 0x4000u

// EP0 must always be able to answer a SETUP packet, so its TRB array has room for a
// SETUP + DATA + STATUS chain (the reference board used eight slots for the same reason).
#define DAGU_USB_EP0_TRBS 8u

// The reply ring holds text the command handlers produced but the wire has not drained;
// the RGB scratch holds one GSC1 frame's RGB565 pixels before it is chunked onto the wire.
#define DAGU_USB_REPLY_BYTES (3u * 1024u * 1024u)
#define DAGU_USB_RGB_BYTES (2u * 1024u * 1024u)

// GSC1 frame limits, from UniXNU/scripts/debug_screen.py (MAX_WIDTH/MAX_HEIGHT/MAX_CHUNK).
// They are the decoder's bounds, so the encoder must respect them exactly.
#define GSC1_MAX_WIDTH 1264u
#define GSC1_MAX_HEIGHT 2780u
#define GSC1_MAX_CHUNK 1024u
#define GSC1_MIN_EDGE 160u

#endif  // DAGU_USB_CDC_H
