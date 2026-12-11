// SPDX-License-Identifier: BSD-2-Clause-Patent
// A transcription of the three ABI headers the Wi-Fi library is compiled against, used only when the
// real ones are not on the include path (see DaguWifiAbi.h).
//
// Why a transcription is safe here and would not be anywhere else: nothing in this package *calls*
// through these declarations unless the library's own symbols resolved (daguWifiAbiLinked()), and the
// library's symbols only exist when its headers exist. So this file can only ever be read by the
// compiler, never by the chip. Its one job is to keep DaguWifiStack.cpp compiling -- and therefore
// type-checked and unit-testable -- on a checkout that has not built the library yet.
//
// The layout mirrors j716f's `package/wireless/nw_abi.h`, `nw_control.h` and `nw_control_endpoint.h`
// field for field (that board's copies are the same three files the ath11k builder publishes), and the
// fields are transcribed in their declared order so a stray `#pragma pack` or a reordered field would
// be a compile error in the one translation unit that names them all.
#ifndef DAGU_WIFI_ABI_MIRROR_H
#define DAGU_WIFI_ABI_MIRROR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------------------------
// nw_abi.h

struct lx_platform {
    uint64_t (*now_ms)(void);
    void (*sleep_ms)(unsigned int ms);
    void (*poll)(void);
    void (*log)(int level, const char *line);
    void (*halt)(void);
    void *(*alloc)(size_t n);
    void (*free)(void *p);
    void *(*dma_alloc)(size_t n, uint64_t *bus);
    void (*dma_free)(size_t n, void *p, uint64_t bus);
    uint64_t (*dma_map)(void *p, size_t n, int dir);
    void (*dma_sync)(uint64_t bus, size_t n, int dir);
    int (*fw_get)(const char *name, const uint8_t **data, size_t *size);
    uint64_t (*now_ns)(void);
    uint64_t (*boottime_ns)(void);
    void (*busy_delay_us)(unsigned int us);
    void (*preempt_disable)(void);
    void (*preempt_enable)(void);
};

struct nw_board {
    void *bar;
    size_t bar_len;
    uint16_t device_id;
    uint16_t msi_cap;
    int irq_base;
    int (*cfg_read)(int off, int size, uint32_t *v);
    int (*cfg_write)(int off, int size, uint32_t v);
    int (*msi_target)(uint32_t *lo, uint32_t *hi, uint32_t *data);
    void *(*map_phys)(uint64_t pa, size_t n);
    unsigned diagnostics;
};

struct nw_wifi_stats {
    uint32_t stage, scans, frames, beacons, bss_seen;
    int last_err;
};

struct nw_buffer_stats {
    uint64_t skb_allocations, skb_frees, dma_allocations, dma_frees;
    uint64_t live_dma, peak_dma, clones, cow, expansions, copied_bytes, allocation_failures;
    uint64_t pool_hits, pool_misses, pool_cached_bytes, pool_cached_blocks;
};

struct nw_bss_info {
    uint8_t bssid[6];
    uint8_t ssid_len;
    uint8_t ssid[32];
    uint32_t freq_mhz;
    int8_t signal_dbm;
    uint16_t caps, beacon_int;
    uint32_t age_ms;
    uint16_t ie_len;
    uint8_t ie[384];
};

enum { NW_STA_OFF, NW_STA_IDLE, NW_STA_SCANNING, NW_STA_AUTH, NW_STA_ASSOC, NW_STA_KEYS, NW_STA_UP };
enum { NW_RES_OK = 0, NW_RES_NOT_FOUND = 1, NW_RES_TIMEOUT = 2, NW_RES_REJECTED = 3,
       NW_RES_BAD_KEY = 4, NW_RES_UNSUPPORTED = 5, NW_RES_FAILED = 6 };

struct nw_wifi_status {
    uint32_t state;
    int32_t result;
    uint8_t bssid[6];
    uint8_t ssid_len;
    uint8_t ssid[32];
    uint32_t freq_mhz;
    int8_t signal_dbm;
    uint8_t mac[6];
    uint32_t channels, tx_rate_100kbps;
};

typedef int (*nw_packet_reader)(void *context, size_t offset, void *destination, size_t length);

struct nw_wifi_events {
    void (*scan_done)(void);
    void (*connect_done)(int result);
    void (*link_lost)(int reason);
    void (*rx)(const uint8_t *eth, size_t len);
    void (*rx_flush)(void);
    void (*rx_packet)(void *context, size_t length, nw_packet_reader reader);
    void (*link_update)(const struct nw_wifi_status *status);
};

#define NW_WIFI_SCAN_FREQUENCIES_MAX 32

// ---------------------------------------------------------------------------------------------
// nw_control.h
#define NW_CONTROL_NAME "org.unixnu.wifi.control"
#define NW_CONTROL_MAGIC 0x3143574eu
#define NW_CONTROL_VERSION 1
#define NW_CONTROL_MAX_MESSAGE 65536u
#define NW_CONTROL_HEADER_SIZE 40u
#define NW_CONTROL_GET_SESSION 1

enum nw_control_kind { NW_CONTROL_REQUEST = 1, NW_CONTROL_REPLY, NW_CONTROL_EVENT };

enum nw_control_status {
    NW_CONTROL_OK, NW_CONTROL_INVALID, NW_CONTROL_BUSY, NW_CONTROL_NOT_READY,
    NW_CONTROL_AUTH_FAILED, NW_CONTROL_TIMED_OUT, NW_CONTROL_UNSUPPORTED,
    NW_CONTROL_NO_MEMORY, NW_CONTROL_NOT_FOUND, NW_CONTROL_DRIVER_FAILED,
    NW_CONTROL_STALE, NW_CONTROL_STATUS_MAX
};

enum nw_control_operation {
    NW_CONTROL_INFO = 1, NW_CONTROL_SCAN, NW_CONTROL_GET_BSS,
    NW_CONTROL_AUTHENTICATE, NW_CONTROL_ASSOCIATE, NW_CONTROL_DEAUTHENTICATE,
    NW_CONTROL_SET_KEY, NW_CONTROL_SET_PORT, NW_CONTROL_TX_EAPOL,
    NW_CONTROL_SET_OPERSTATE, NW_CONTROL_GET_CHANNELS, NW_CONTROL_REPORT_RESULT,
    NW_CONTROL_SEND_MGMT,
    NW_CONTROL_COMMAND_MAX,
    NW_CONTROL_READY = 0x100, NW_CONTROL_SCAN_STARTED, NW_CONTROL_SCAN_DONE,
    NW_CONTROL_AUTH_FRAME, NW_CONTROL_ASSOC_RESULT, NW_CONTROL_DISCONNECTED,
    NW_CONTROL_RX_EAPOL, NW_CONTROL_EAPOL_STATUS, NW_CONTROL_JOIN_REQUEST,
    NW_CONTROL_DISCONNECT_REQUEST, NW_CONTROL_POWER_REQUEST, NW_CONTROL_SCAN_REQUEST,
    NW_CONTROL_AUTH_TIMEOUT, NW_CONTROL_ASSOC_TIMEOUT, NW_CONTROL_WIRELESS_EVENT,
    NW_CONTROL_EVENT_MAX
};

enum nw_control_attribute {
    NW_CONTROL_ATTR_IFNAME = 1, NW_CONTROL_ATTR_MAC, NW_CONTROL_ATTR_BSSID,
    NW_CONTROL_ATTR_SSID, NW_CONTROL_ATTR_FREQUENCY, NW_CONTROL_ATTR_IE,
    NW_CONTROL_ATTR_AUTH_TYPE, NW_CONTROL_ATTR_REASON, NW_CONTROL_ATTR_CIPHER,
    NW_CONTROL_ATTR_KEY_INDEX, NW_CONTROL_ATTR_KEY_FLAGS, NW_CONTROL_ATTR_KEY,
    NW_CONTROL_ATTR_KEY_SEQUENCE, NW_CONTROL_ATTR_AUTHORIZED, NW_CONTROL_ATTR_EAPOL,
    NW_CONTROL_ATTR_NO_ENCRYPT, NW_CONTROL_ATTR_COOKIE, NW_CONTROL_ATTR_STATUS_CODE,
    NW_CONTROL_ATTR_SCAN_SSIDS, NW_CONTROL_ATTR_SCAN_FREQUENCIES,
    NW_CONTROL_ATTR_BSS_INDEX, NW_CONTROL_ATTR_SIGNAL, NW_CONTROL_ATTR_CAPABILITY,
    NW_CONTROL_ATTR_BEACON_INTERVAL, NW_CONTROL_ATTR_AGE, NW_CONTROL_ATTR_FRAME,
    NW_CONTROL_ATTR_CIPHERS, NW_CONTROL_ATTR_FEATURES, NW_CONTROL_ATTR_MAX_SCAN_SSIDS,
    NW_CONTROL_ATTR_MAX_SCAN_IE, NW_CONTROL_ATTR_CHANNELS, NW_CONTROL_ATTR_OPERSTATE,
    NW_CONTROL_ATTR_PASSWORD, NW_CONTROL_ATTR_PAIRWISE_CIPHER,
    NW_CONTROL_ATTR_GROUP_CIPHER, NW_CONTROL_ATTR_AKM, NW_CONTROL_ATTR_MFP,
    NW_CONTROL_ATTR_PREVIOUS_BSSID, NW_CONTROL_ATTR_LOCAL_ONLY,
    NW_CONTROL_ATTR_ETHERTYPE, NW_CONTROL_ATTR_ACKED, NW_CONTROL_ATTR_REQUEST_IE,
    NW_CONTROL_ATTR_NO_ACK, NW_CONTROL_ATTR_WAIT, NW_CONTROL_ATTR_NO_CCK,
    NW_CONTROL_ATTR_AUTH_DATA, NW_CONTROL_ATTR_WPA_VERSIONS,
    NW_CONTROL_ATTR_COUNT
};

enum nw_control_key_flags {
    NW_CONTROL_KEY_PAIRWISE = 1, NW_CONTROL_KEY_DEFAULT_TX = 2,
    NW_CONTROL_KEY_DEFAULT_MGMT = 4, NW_CONTROL_KEY_DELETE = 8
};

struct nw_control_header {
    uint32_t magic;
    uint16_t version, kind, operation, reserved;
    uint32_t sequence, length;
    int32_t status;
    uint64_t session, generation;
};

struct nw_control_builder {
    uint8_t *bytes;
    size_t length, capacity;
    uint64_t attributes;
};

struct nw_control_view {
    struct nw_control_header header;
    const uint8_t *bytes;
    uint64_t attributes;
};

enum nw_control_codec_result {
    NW_CONTROL_CODEC_INVALID = -1, NW_CONTROL_CODEC_FULL = -2,
    NW_CONTROL_CODEC_VERSION = -3, NW_CONTROL_CODEC_DUPLICATE = -4
};

// ---------------------------------------------------------------------------------------------
// nw_control_endpoint.h
enum nw_control_send_result { NW_CONTROL_SEND_OK, NW_CONTROL_SEND_AGAIN, NW_CONTROL_SEND_CLOSED };

struct nw_control_transport {
    void *context;
    int (*send)(void *context, uint64_t session, const void *bytes, size_t length);
    void (*wake)(void *context);
};

struct nw_control_dispatch {
    void *context;
    void (*opened)(void *context, uint64_t session);
    void (*closed)(void *context, uint64_t session);
    int (*request)(void *context, uint64_t session, const struct nw_control_view *request,
                   struct nw_control_builder *reply);
};

struct nw_control_stats {
    uint64_t accepted, dispatched, replies, events, malformed, stale_sessions, rx_full, tx_full, send_retries;
    size_t rx_bytes, tx_bytes;
    unsigned rx_items, tx_items;
    uint64_t connections, disconnections, active_session;
    unsigned last_operation, last_status;
};

#ifdef __cplusplus
}  // extern "C"
#endif

#endif /* DAGU_WIFI_ABI_MIRROR_H */
