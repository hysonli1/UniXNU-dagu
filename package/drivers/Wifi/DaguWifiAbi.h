// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Wi-Fi library's ABI boundary, as this package sees it.
//
// `libDaguAth11kWifi.a` is built by scripts/dagu/dagu-wifi.py's sibling (the ath11k builder), which
// publishes three byte-identical copies of the authoritative headers into the build tree at
// `build/dagu-wifi/include/`:
//
//     nw_abi.h              the platform callbacks, the board description, the station interface
//     nw_control.h          org.unixnu.wifi.control's framing (40-byte header, 13 operations)
//     nw_control_endpoint.h the native-socket transport/dispatch structs
//
// Those are the definitions the library itself is compiled against, so when the include directory is
// on the path this header includes them and this package sees exactly what the library does.
//
// When it is *not* on the path (a checkout that has not run the ath11k builder yet, or the host test
// gate), DaguWifiAbiMirror.h supplies the same declarations. That is not a second source of truth for
// the build: it exists so this translation unit still compiles and still exports its entry points, and
// every library *call* in DaguWifiStack.cpp is guarded by a weak-import address check that is null in
// that configuration -- nothing is ever called through the mirror.
//
// Every symbol below is a weak import for one reason: the kernel must link and boot on a tree that has
// not built the library. A missing library is then `abi=0` in `wifi.stack`, not an undefined symbol.
#ifndef DAGU_WIFI_ABI_H
#define DAGU_WIFI_ABI_H

#include "types.h"

#if defined(__has_include)
#if __has_include(<nw_abi.h>) && __has_include(<nw_control.h>) && __has_include(<nw_control_endpoint.h>)
#define DAGU_WIFI_ABI_FROM_LIBRARY 1
#endif
#endif
#if defined(DAGU_WIFI_ABI_FROM_LIBRARY)
// The library's own headers. All three, because the endpoint structs name the codec's views and the
// station interface names `nw_packet_reader`: taking one of the three would be a half-ABI.
#include <nw_abi.h>
#include <nw_control.h>
#include <nw_control_endpoint.h>
#else
#define DAGU_WIFI_ABI_FROM_LIBRARY 0
#include "DaguWifiAbiMirror.h"
#endif

#include <stdint.h>
#include <stddef.h>

// ---------------------------------------------------------------------------------------------
// The handful of entry points this package calls, declared weak. A redeclaration of a function the
// real header already declared is legal as long as the type matches, which is what makes this block
// work in both configurations.
extern "C" {
int  nw_wifi_start(const struct lx_platform *p, const struct nw_board *b) __attribute__((weak_import));
void nw_wifi_set_platform(const struct lx_platform *p) __attribute__((weak_import));
int  nw_wifi_step(void) __attribute__((weak_import));
void nw_wifi_stop(void) __attribute__((weak_import));
unsigned nw_wifi_wait_ms(unsigned maximum) __attribute__((weak_import));
void nw_wifi_poll(void) __attribute__((weak_import));
void nw_wifi_irq_mode(int delivered) __attribute__((weak_import));
void nw_wifi_irq_pending(uint32_t vectors) __attribute__((weak_import));
void nw_wifi_status_get(struct nw_wifi_status *st) __attribute__((weak_import));
void nw_wifi_set_events(const struct nw_wifi_events *ev) __attribute__((weak_import));
int  nw_wifi_scan(const uint8_t *ssid, size_t len) __attribute__((weak_import));
int  nw_wifi_scan_frequencies(const uint8_t *ssid, size_t len, const uint32_t *mhz,
                              size_t count) __attribute__((weak_import));
int  nw_wifi_bss_count(void) __attribute__((weak_import));
int  nw_wifi_bss_get(int i, struct nw_bss_info *out) __attribute__((weak_import));
void nw_wifi_power(int enabled) __attribute__((weak_import));
int  nw_wifi_connect(const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass,
                     size_t plen) __attribute__((weak_import));
void nw_wifi_disconnect(void) __attribute__((weak_import));
int  nw_wifi_tx_packet(void *context, size_t length, nw_packet_reader reader,
                       void (*release)(void *)) __attribute__((weak_import));
int  nw_wifi_control_transport_set(const struct nw_control_transport *t) __attribute__((weak_import));
int  nw_wifi_control_bind(const struct nw_control_dispatch *d) __attribute__((weak_import));
void nw_wifi_control_shutdown(void) __attribute__((weak_import));
int  nw_wifi_control_attach(uint64_t *session) __attribute__((weak_import));
void nw_wifi_control_detach(uint64_t session) __attribute__((weak_import));
int  nw_wifi_control_receive(uint64_t session, size_t length,
                             int (*reader)(void *, void *, size_t), void *context) __attribute__((weak_import));
void nw_wifi_control_writable(uint64_t session) __attribute__((weak_import));
void nw_wifi_control_poll(void) __attribute__((weak_import));
void nw_wifi_control_stats_get(struct nw_control_stats *stats) __attribute__((weak_import));
void nw_wifi_buffer_stats_get(struct nw_buffer_stats *out) __attribute__((weak_import));
void nw_wifi_buffer_pool_configure(size_t maximum_bytes) __attribute__((weak_import));
void nw_wifi_link_state(char *text, int size) __attribute__((weak_import));
extern struct nw_wifi_stats nw_wifi_stats __attribute__((weak_import));
}

// True when the library is in this kernel. `nw_wifi_start` is the one symbol every build of the
// library defines (it is on the KEEP_SYMBOLS list), so its address is the presence test.
static inline BOOL daguWifiAbiLinked(void)
{
    return (&nw_wifi_start != 0) && (&nw_wifi_step != 0) && (&nw_wifi_stop != 0);
}

#endif /* DAGU_WIFI_ABI_H */
