// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi: en0, the Apple80211 ioctl surface and the kev events (kernel half).
//
// The format half -- the 40-byte request, the capability bits, the named-scan body, the 0x8e8-byte
// scan-result record, the age/off-channel policy and the registry property table -- is DaguWifiNet.h
// and is unit-tested byte for byte. This file is the plumbing:
//
//   ifnet        one `en0` (IFNET_FAMILY_ETHERNET, IFNET_SUBFAMILY_WIFI, IFT_ETHER) with
//                ether_demux/ether_frameout/ether_add_proto/ether_del_proto/ether_check_multi, an
//                enqueue-multi output path, bpf attached at 14 bytes, lladdr = the published MAC.
//   ioctl        SIOCSA80211/SIOCGA80211 -> one apple80211req copyin/copyout pair and the request
//                dispatch; SIOCGIFMEDIA reports IFM_IEEE80211|IFM_AUTO with IFM_ACTIVE following the
//                link, which is what Settings reads for "connected".
//   kev          class 6 / subclass 1 / KEV_VENDOR_APPLE for the Apple80211 family, and
//                KEV_NETWORK_CLASS/KEV_DL_SUBCLASS for configd's link notifications.
//   registry     the three shell classes this kernel can inherit from (IO80211Controller,
//                IONetworkInterface/IO80211Interface, IONetworkStack) plus the interface's properties;
//                without them `wifid` meets an interface it cannot classify.
//   console      `wifi.net` (counters) and the identity publication the stack's early path calls.
//
// Everything the radio does is the library's: this file never touches a register. Its receive path is
// the library's `nw_wifi_events` callbacks -- which run on the stack's worker thread -- and its
// transmit path is `nw_wifi_tx_packet`, which takes ownership of the mbuf and frees it on that worker.
#include "DaguWifiNet.h"

#if !defined(DAGU_WIFI_HOSTED)

#include "DebugUtil/DebugUtil.h"

#include "DaguWifiAbi.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
/* bsd/net/bpf.h and bsd/sys/kern_event.h are plain C headers with no __BEGIN_DECLS, so a C++ TU
 * that includes them gets bpf_attach()/bpf_tap_in()/bpf_tap_out()/kev_post_msg() with C++ linkage
 * and the kernel link fails with "declaration possibly missing extern \"C\"". They are wrapped
 * in place rather than declared by hand: the prototypes use ifnet_t/mbuf_t/kev_msg, and a hand copy
 * of those signatures is the kind of thing that drifts. Both are included before any other bsd header
 * can pull them in, and the include guards make the later duplicates no-ops. */
extern "C" {
#include <net/bpf.h>
}
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/errno.h>
extern "C" {
#include <sys/kern_event.h>
}
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/types.h>

// copyin()/copyout() arrive as macros (libkern/copyio.h, reached through sys/kpi_mbuf.h): they expand
// to the checked forms, so the only requirement on this file is that the kernel-side buffer is a real
// object (an array or a struct member), which is exactly what makes the size check meaningful.

// The stack half. Weak for the same reason it imports us weakly: either half may be linked alone.
extern "C" INT32 dagu_wifi_stack_status_lines(CHAR8 *out, UINTN cap) __attribute__((weak_import));
extern "C" VOID dagu_wifi_stack_wake(VOID) __attribute__((weak_import));

namespace {

// The library's own cap on scan frequencies; the header keeps its own copy so it stays types.h-only.
static_assert(DAGU_WIFI_SCAN_FREQUENCIES == NW_WIFI_SCAN_FREQUENCIES_MAX,
              "the named-scan frequency list must match nw_abi.h");
static_assert(sizeof(DaguWifiAppleReq) == 40u, "apple80211req is 40 bytes");
static_assert(sizeof(DaguWifiScanResultRec) == DAGU_WIFI_SCAN_RESULT_BYTES,
              "the scan-result record is 0x8e8 bytes");
static_assert(offsetof(DaguWifiScanResultRec, elements) == DAGU_WIFI_SCAN_ELEMENTS_AT,
              "the information elements must start at 0x8c");
static_assert(offsetof(DaguWifiScanResultRec, timestamp) == DAGU_WIFI_SCAN_TIMESTAMP_AT,
              "the timestamp must sit at 0x8d0");
static_assert(sizeof(DaguWifiAssocParams) == DAGU_WIFI_ASSOC_PARAMS_SIZE,
              "the association parameters are 0x88 bytes");

constexpr UINT32 kMaxRxBatch = 64u;

struct NetState {
    ifnet_t ifp;
    UINT8   mac[6];
    UINT32  power;          // the `kPower` switch
    UINT32  suppressed;     // a disconnect the user asked for: report idle until the next join
    UINT32  assocResult;    // DAGU_WIFI_ASSOC_*
    UINT32  joinPending;
    UINT32  keyed;          // the last join carried a key (for kAuthType)
    UINT32  scanning;
    UINT32  scanCursor;
    UINT32  linkUpMs;
    UINT64  assocSeq;
    DaguWifiAir air;
    DaguWifiNetRecord rec;

    mbuf_t  rxHead;
    mbuf_t  rxTail;
    UINT32  rxPendingPackets;
    UINT32  rxPendingBytes;
    UINT32  rxSpare;

    // The registry services, kept only so a stop can publish nothing twice.
    IOService *controller;
    IOService *interface;
    IOService *stack;
};

NetState gNet;

// ---------------------------------------------------------------------------------------------
// Clocks and events.

UINT64 netNowNs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);   // counts sleep: results age
    return ns;
}

UINT64 netNowMs(VOID)
{
    return netNowNs() / 1000000ULL;
}

VOID postEvent(UINT32 code, const VOID *payload, UINT32 length)
{
    struct kev_msg msg;
    CHAR8 name[IFNAMSIZ];
    memset(&msg, 0, sizeof(msg));
    memset(name, 0, sizeof(name));
    name[0] = 'e';
    name[1] = 'n';
    name[2] = '0';
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6;
    msg.kev_subclass = 1;
    msg.event_code = code;
    msg.dv[0].data_length = (UINT32)sizeof(name);
    msg.dv[0].data_ptr = name;
    msg.dv[1].data_length = length;
    msg.dv[1].data_ptr = (void *)payload;
    (void)kev_post_msg(&msg);
    gNet.rec.kevPosts++;
}

VOID postLink(BOOL up)
{
    gNet.linkUpMs = up ? (UINT32)netNowMs() : 0u;
    if (gNet.ifp == nullptr) {
        return;
    }
    ifnet_set_flags(gNet.ifp, up ? IFF_RUNNING : 0, IFF_RUNNING);
    gNet.rec.running = up ? 1u : 0u;
    struct net_event_data data;
    memset(&data, 0, sizeof(data));
    data.if_family = IFNET_FAMILY_ETHERNET;
    data.if_unit = DAGU_WIFI_IF_UNIT;
    data.if_name[0] = 'e';
    data.if_name[1] = 'n';
    struct kev_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = KEV_NETWORK_CLASS;
    msg.kev_subclass = KEV_DL_SUBCLASS;
    msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
    msg.dv[0].data_length = (UINT32)sizeof(data);
    msg.dv[0].data_ptr = &data;
    (void)kev_post_msg(&msg);
    gNet.rec.kevPosts++;
}

// The station as Settings may see it: a disconnect the user asked for reports idle even while the
// library is still tearing the link down, because otherwise the switch flickers back on for a second.
VOID visibleStatus(nw_wifi_status *st)
{
    memset(st, 0, sizeof(*st));
    if (&nw_wifi_status_get) {
        nw_wifi_status_get(st);
    }
    if ((gNet.power == 0u) || (gNet.suppressed != 0u)) {
        st->state = NW_STA_IDLE;
        st->ssid_len = 0u;
        memset(st->ssid, 0, sizeof(st->ssid));
        memset(st->bssid, 0, sizeof(st->bssid));
        st->freq_mhz = 0u;
    }
    if ((st->mac[0] | st->mac[1] | st->mac[2] | st->mac[3] | st->mac[4] | st->mac[5]) == 0u) {
        memcpy(st->mac, gNet.mac, 6);
    }
}

// ---------------------------------------------------------------------------------------------
// The library's events. Called on the stack's worker thread, never from an interrupt, so the mbuf
// work below runs on a normal thread with the interface's lock discipline intact.

VOID freeRxList(mbuf_t list)
{
    while (list != nullptr) {
        mbuf_t next = mbuf_nextpkt(list);
        mbuf_setnextpkt(list, nullptr);
        mbuf_freem(list);
        list = next;
    }
}

VOID flushRx(VOID)
{
    if (gNet.rxHead != nullptr) {
        mbuf_t packets = gNet.rxHead;
        const UINT32 count = gNet.rxPendingPackets;
        const UINT32 bytes = gNet.rxPendingBytes;
        gNet.rxHead = nullptr;
        gNet.rxTail = nullptr;
        gNet.rxPendingPackets = 0u;
        gNet.rxPendingBytes = 0u;
        struct ifnet_stat_increment_param inc;
        memset(&inc, 0, sizeof(inc));
        inc.packets_in = count;
        inc.bytes_in = bytes;
        if (ifnet_input(gNet.ifp, packets, &inc) != 0) {
            gNet.rec.rxErrors += count;
        } else {
            gNet.rec.rxPackets += count;
        }
    }
}

// One mbuf per frame with two bytes of alignment in front of the Ethernet header: the IP stack wants a
// 2-byte-aligned payload, and the driver delivers the frame at whatever offset the mbuf happens to
// have.
mbuf_t allocateRx(size_t length)
{
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length + 2u, nullptr, &m) != 0) {
        return nullptr;
    }
    return m;
}

VOID onRxPacket(VOID *context, size_t length, nw_packet_reader reader)
{
    if ((gNet.ifp == nullptr) || (length < 14u)) {
        return;
    }
    mbuf_t m = allocateRx(length);
    if ((m == nullptr) && (gNet.rxHead != nullptr)) {
        flushRx();
        m = allocateRx(length);
    }
    if (m == nullptr) {
        gNet.rec.rxErrors++;
        return;
    }
    // Copy the frame through the reader, one mbuf segment at a time (the reader is the library's).
    size_t done = 0u;
    BOOL first = true;
    for (mbuf_t n = m; n != nullptr; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < 2u + 14u) {
                break;
            }
            mbuf_setdata(n, (UINT8 *)mbuf_datastart(n) + mbuf_leadingspace(n) + 2u, 0u);
            room -= 2u;
        }
        const size_t take = ((length - done) < room) ? (length - done) : room;
        if ((take == 0u) || (reader(context, done, mbuf_data(n), take) != 0)) {
            done = 0u;
            break;
        }
        mbuf_setlen(n, take);
        done += take;
        first = false;
    }
    if (done != length) {
        mbuf_freem(m);
        gNet.rec.rxErrors++;
        return;
    }
    mbuf_pkthdr_setlen(m, length);
    mbuf_pkthdr_setrcvif(m, gNet.ifp);
    void *ethHeader = mbuf_data(m);
    mbuf_pkthdr_setheader(m, ethHeader);
    mbuf_adj(m, 14);
    bpf_tap_in(gNet.ifp, DLT_EN10MB, m, ethHeader, 14);
    mbuf_setnextpkt(m, nullptr);
    if (gNet.rxTail != nullptr) {
        mbuf_setnextpkt(gNet.rxTail, m);
    } else {
        gNet.rxHead = m;
    }
    gNet.rxTail = m;
    gNet.rxPendingPackets++;
    gNet.rxPendingBytes += (UINT32)length;
    if (gNet.rxPendingPackets >= kMaxRxBatch) {
        flushRx();
    }
}

int flatRead(VOID *context, size_t offset, VOID *destination, size_t length)
{
    memcpy(destination, (const UINT8 *)context + offset, length);
    return 0;
}

VOID onRx(const UINT8 *eth, size_t length)
{
    onRxPacket((VOID *)eth, length, flatRead);
}

VOID onScanDone(VOID)
{
    gNet.scanning = 0u;
    gNet.scanCursor = 0u;
    postEvent(DAGU_WIFI_KEV_SCAN_DONE, nullptr, 0u);
}

VOID onConnectDone(int result)
{
    switch (result) {
    case NW_RES_OK:
        gNet.assocResult = DAGU_WIFI_ASSOC_OK;
        gNet.joinPending = 0u;
        gNet.suppressed = 0u;
        break;
    case NW_RES_BAD_KEY:
        gNet.assocResult = DAGU_WIFI_ASSOC_BAD_KEY;
        gNet.joinPending = 0u;
        break;
    case NW_RES_TIMEOUT:
        gNet.assocResult = DAGU_WIFI_ASSOC_TIMEOUT;
        gNet.joinPending = 0u;
        break;
    default:
        gNet.assocResult = DAGU_WIFI_ASSOC_FAILED;
        gNet.joinPending = 0u;
        break;
    }
    if (gNet.assocResult == DAGU_WIFI_ASSOC_OK) {
        postLink(true);
        postEvent(DAGU_WIFI_KEV_SSID, nullptr, 0u);
        postEvent(DAGU_WIFI_KEV_BSSID, nullptr, 0u);
        nw_wifi_status st;
        memset(&st, 0, sizeof(st));
        if (&nw_wifi_status_get) {
            nw_wifi_status_get(&st);
        }
        const INT32 rssi = (st.signal_dbm < 0) ? (INT32)st.signal_dbm : -55;
        struct {
            UINT8  down;
            UINT8  unused0[3];
            INT32  rssi;
            UINT16 snr;
            UINT16 noise;
            UINT8  unused1[4];
            UINT8  involuntary;
            UINT8  unused2[3];
            UINT32 reason;
            UINT32 subreason;
            UINT8  unused3[4];
        } ev;
        static_assert(sizeof(ev) == 32u, "apple80211_link_changed_event_data is 32 bytes");
        memset(&ev, 0, sizeof(ev));
        ev.rssi  = rssi;
        ev.noise = (UINT16)(-95);
        ev.snr   = (rssi > -95) ? (UINT16)(rssi + 95) : 0u;
        postEvent(DAGU_WIFI_KEV_LINK, &ev, sizeof(ev));
    }
    postEvent(DAGU_WIFI_KEV_ASSOC_DONE, nullptr, 0u);
}

VOID onLinkLost(int reason)
{
    (VOID)reason;
    gNet.assocResult = DAGU_WIFI_ASSOC_FAILED;
    postLink(false);
    struct {
        UINT8  down;
        UINT8  unused0[3];
        INT32  rssi;
        UINT16 snr;
        UINT16 noise;
        UINT8  unused1[4];
        UINT8  involuntary;
        UINT8  unused2[3];
        UINT32 reason;
        UINT32 subreason;
        UINT8  unused3[4];
    } ev;
    memset(&ev, 0, sizeof(ev));
    ev.down = 1u;
    postEvent(DAGU_WIFI_KEV_LINK, &ev, sizeof(ev));
}

VOID onLinkUpdate(const nw_wifi_status *status)
{
    if ((gNet.power == 0u) || (status == nullptr) || (status->state != NW_STA_UP) ||
        (status->signal_dbm >= 0)) {
        return;
    }
    const INT32 rssi = status->signal_dbm;
    struct {
        UINT8  down;
        UINT8  unused0[3];
        INT32  rssi;
        UINT16 snr;
        UINT16 noise;
        UINT8  unused1[4];
        UINT8  involuntary;
        UINT8  unused2[3];
        UINT32 reason;
        UINT32 subreason;
        UINT8  unused3[4];
    } ev;
    memset(&ev, 0, sizeof(ev));
    ev.rssi  = rssi;
    ev.noise = (UINT16)(-95);
    ev.snr   = (rssi > -95) ? (UINT16)(rssi + 95) : 0u;
    postEvent(DAGU_WIFI_KEV_LINK, &ev, sizeof(ev));
}

VOID onRxFlush(VOID)
{
    flushRx();
}

const nw_wifi_events kEvents = {
    onScanDone,
    onConnectDone,
    onLinkLost,
    onRx,
    onRxFlush,
    onRxPacket,
    onLinkUpdate,
};

// ---------------------------------------------------------------------------------------------
// The transmit path. The library takes ownership of the mbuf and frees it on its worker; a refused
// queue leaves ownership here, so this function is the only place a frame can be dropped without a
// double free.

int mbufRead(VOID *context, size_t offset, VOID *destination, size_t length)
{
    return mbuf_copydata((mbuf_t)context, offset, length, destination);
}

VOID mbufRelease(VOID *context)
{
    mbuf_freem((mbuf_t)context);
}

errno_t ifOutput(ifnet_t, mbuf_t m)
{
    if (m == nullptr) {
        return 0;
    }
    const size_t length = mbuf_pkthdr_len(m);
    if ((length >= 14u) && (length <= 2048u) && (gNet.ifp != nullptr)) {
        bpf_tap_out(gNet.ifp, DLT_EN10MB, m, nullptr, 0);
        if (&nw_wifi_tx_packet) {
            if (nw_wifi_tx_packet(m, length, mbufRead, mbufRelease) == 0) {
                gNet.rec.txPackets++;
                ifnet_stat_increment_out(gNet.ifp, 1, (UINT32)length, 0);
                if (&dagu_wifi_stack_wake) {
                    dagu_wifi_stack_wake();
                }
                return 0;
            }
            gNet.rec.txRefused++;
        }
    }
    mbuf_freem(m);
    return 0;
}

VOID ifEventStub(ifnet_t, const struct kev_msg *)
{
}

// ---------------------------------------------------------------------------------------------
// apple80211. Exactly one copyin and one copyout live here, plus the two kernel-pointer forms the
// framework uses when it calls from inside the kernel.

INT32 copyOut(const DaguWifiAppleReq &rq, const VOID *src, size_t size)
{
    if ((rq.length == 0u) || (rq.data == 0u)) {
        return EINVAL;
    }
    const size_t n = (rq.length < size) ? rq.length : size;
    if (rq.kernel != 0u) {
        memcpy((VOID *)(UINTN)rq.data, src, n);
        return 0;
    }
    return copyout(src, (user_addr_t)rq.data, n);
}

INT32 copyIn(const DaguWifiAppleReq &rq, VOID *dst, size_t size)
{
    if (rq.data == 0u) {
        return EINVAL;
    }
    memset(dst, 0, size);
    const size_t n = (rq.length < size) ? rq.length : size;
    if (rq.kernel != 0u) {
        memcpy(dst, (const VOID *)(UINTN)rq.data, n);
        return 0;
    }
    return copyin((user_addr_t)rq.data, dst, n);
}

INT32 answerValue(DaguWifiAppleReq &rq, UINT32 value)
{
    if ((rq.length == 0u) || (rq.data == 0u)) {
        rq.value = (INT32)value;
        return 0;
    }
    const UINT32 words[2] = {1u, value};
    return copyOut(rq, words, sizeof(words));
}

INT32 answerBytes(DaguWifiAppleReq &rq, const VOID *src, UINT32 size)
{
    rq.length = size;
    return copyOut(rq, src, size);
}

VOID fillChannel(DaguWifiChannelRec &ch, UINT32 mhz)
{
    UINT32 channel = 0u;
    UINT32 flags = 0u;
    daguWifiChannelFromMhz(mhz, &channel, &flags);
    ch.version = 1u;
    ch.channel = channel;
    ch.flags = flags;
}

// One scan-result record for one held network. The elements the request has room for are copied and
// the rest of the block stays zero: a short request gets a short record, which is what the framework
// expects (it sizes its buffer from the record it asked for).
VOID fillResult(DaguWifiScanResultRec *r, const nw_bss_info &b, UINT32 requestBytes)
{
    memset(r, 0, sizeof(*r));
    r->version = 1u;
    fillChannel(r->ch, b.freq_mhz);
    r->noiseKnown = 1u;
    r->noise = -95;
    r->rssi = b.signal_dbm;
    r->snr = (INT16)(b.signal_dbm + 95);
    r->beaconInterval = b.beacon_int;
    r->capability = b.caps;
    memcpy(r->bssid, b.bssid, 6u);
    r->ssidLength = b.ssid_len;
    memcpy(r->ssid, b.ssid, 32u);
    r->ageMs = b.age_ms;
    r->timestamp = daguWifiScanStamp(netNowNs(), b.age_ms);
    const UINTN room = daguWifiScanElementsRoom(requestBytes);
    UINT32 copy = b.ie_len;
    if ((UINTN)copy > room) {
        copy = (UINT32)room;
    }
    r->elementsLength = (UINT16)copy;
    if (copy != 0u) {
        memcpy(r->elements, b.ie, copy);
    }
}

// A network heard long ago is not handed out; the joined one reads an age of 0 and always is.
BOOL heldUsable(const nw_bss_info &b)
{
    return !daguWifiHeldStale(b.age_ms);
}

BOOL hasFresh(const UINT8 *ssid, UINT32 ssidLen)
{
    nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; i++) {
        if ((nw_wifi_bss_get(i, &b) != 0) || heldUsable(b) == false) {
            continue;
        }
        if ((ssid == nullptr) || (ssidLen == 0u)) {
            return true;
        }
        if ((b.ssid_len == ssidLen) && (memcmp(b.ssid, ssid, ssidLen) == 0)) {
            return true;
        }
    }
    return false;
}

VOID countryCode(CHAR8 cc[3])
{
    CHAR8 best[3] = {'X', 'X', '\0'};
    INT32 bestRssi = -200;
    nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; i++) {
        if (nw_wifi_bss_get(i, &b) != 0) {
            continue;
        }
        daguWifiCountryFromIe(b.ie, b.ie_len, b.signal_dbm, best, &bestRssi);
    }
    cc[0] = best[0];
    cc[1] = best[1];
    cc[2] = best[2];
}

// The join. `kAssociate` carries a 0x250/0x358/0x360-byte body whose first 0x88 bytes are the same in
// all three; a 32-byte PSK becomes 64 hex characters because that is what the supplicant takes.
INT32 associate(DaguWifiAppleReq &rq)
{
    if (daguWifiAssocBodyBytes(rq.length) == 0u) {
        LOG_WARN(TAG_WIFI, WIFI_CORE, "wifi-net: join with body=%u refused\n", rq.length);
        return EINVAL;
    }
    UINT8 body[0x90];
    memset(body, 0, sizeof(body));
    // Copy the full prefix through key[64] (0x0c + 0x7c = 0x88 for legacy/ios17, 0x10 + 0x7c = 0x8c
    // for modern 0x290). A 0x60 buffer previously truncated key[24..63] to zeros!
    if (copyIn(rq, body, sizeof(body)) != 0) {
        return EFAULT;
    }
    const UINT32 version = daguWifiScanU32(body);
    if (version != 1u) {
        LOG_WARN(TAG_WIFI, WIFI_CORE, "wifi-net: join body version=%u refused\n", version);
        return EINVAL;
    }
    DaguWifiAssocParams p;
    memset(&p, 0, sizeof(p));
    {
        const UINTN paramsOff = (rq.length == DAGU_WIFI_ASSOC_BODY_MODERN) ? 0x10u : 0x0cu;
        const UINTN paramsBytes = sizeof(p);
        const UINTN available = sizeof(body) - paramsOff;
        memcpy(&p, body + paramsOff, (paramsBytes < available) ? paramsBytes : available);
    }
    if ((p.ssidLength == 0u) || (p.ssidLength > 32u) || (p.keyLength > 64u)) {
        LOG_WARN(TAG_WIFI, WIFI_CORE, "wifi-net: join ssid_len=%u key_len=%u refused\n", p.ssidLength,
                 p.keyLength);
        return EINVAL;
    }
    if (daguWifiAssocKeyCheck(p.keyCipher, p.keyLength) != 0) {
        LOG_WARN(TAG_WIFI, WIFI_CORE, "wifi-net: join cipher=%u key_len=%u unsupported\n", p.keyCipher,
                 p.keyLength);
        return EINVAL;
    }
    if ((gNet.power == 0u) || !&nw_wifi_connect) {
        return ENETDOWN;
    }
    const BOOL hasBssid = (p.bssid[0] | p.bssid[1] | p.bssid[2] | p.bssid[3] | p.bssid[4] |
                           p.bssid[5]) != 0u;
    gNet.rec.assocRequests++;

    CHAR8 pass[65];
    memset(pass, 0, sizeof(pass));
    UINTN passLen = 0u;
    if (p.keyLength != 0u) {
        if (p.keyCipher == DAGU_WIFI_CIPHER_PSK) {
            static const CHAR8 kHex[] = "0123456789abcdef";
            for (UINT32 i = 0u; i < 32u; i++) {
                pass[2u * i] = kHex[(p.key[i] >> 4) & 0xFu];
                pass[2u * i + 1u] = kHex[p.key[i] & 0xFu];
            }
            passLen = 64u;
        } else {
            memcpy(pass, p.key, p.keyLength);
            passLen = p.keyLength;
        }
    }
    gNet.assocResult = DAGU_WIFI_ASSOC_PENDING;
    gNet.joinPending = 1u;
    gNet.suppressed = 0u;
    gNet.keyed = (p.keyLength != 0u) ? 1u : 0u;
    const int rc = nw_wifi_connect(p.ssid, p.ssidLength, hasBssid ? p.bssid : nullptr,
                                   passLen != 0u ? pass : nullptr, passLen);
    memset(pass, 0, sizeof(pass));
    memset(&p, 0, sizeof(p));
    if (rc != 0) {
        gNet.assocResult = DAGU_WIFI_ASSOC_FAILED;
        gNet.joinPending = 0u;
        LOG_WARN(TAG_WIFI, WIFI_CORE, "wifi-net: nw_wifi_connect -> %d\n", rc);
        return EINVAL;
    }
    if (&dagu_wifi_stack_wake) {
        dagu_wifi_stack_wake();
    }
    return 0;
}

VOID disconnectUser(VOID)
{
    const BOOL wasPending = (__atomic_exchange_n(&gNet.joinPending, 0u, __ATOMIC_ACQ_REL) != 0u);
    nw_wifi_status st;
    visibleStatus(&st);
    const BOOL active = (st.state >= NW_STA_AUTH) || wasPending;
    gNet.suppressed = 1u;
    gNet.assocResult = DAGU_WIFI_ASSOC_FAILED;
    if (active && &nw_wifi_disconnect) {
        nw_wifi_disconnect();
    }
    if (active) {
        postLink(false);
        postEvent(DAGU_WIFI_KEV_SSID, nullptr, 0u);
        postEvent(DAGU_WIFI_KEV_BSSID, nullptr, 0u);
    }
}

INT32 scanRequest(DaguWifiAppleReq &rq, BOOL multiple)
{
    gNet.rec.scanRequests++;
    if (gNet.power == 0u) {
        return ENETDOWN;
    }
    // The request body is copied into one heap buffer: 0x14e8 for the named scan, and the same for
    // the single one so one buffer size covers both.
    const UINT32 bodyBytes = DAGU_WIFI_SCAN_MULTIPLE_BYTES;
    UINT8 *body = (UINT8 *)IOMallocData(bodyBytes);
    if (body == nullptr) {
        return ENOMEM;
    }
    memset(body, 0, bodyBytes);
    INT32 result = 0;
    const UINT32 copied = (rq.length < bodyBytes) ? rq.length : bodyBytes;
    const UINT8 *wantSsid = nullptr;
    UINT32 wantSsidLen = 0u;
    UINT32 mhz[DAGU_WIFI_SCAN_FREQUENCIES];
    UINT32 frequencies = 0u;
    UINT32 scanType = 0u;

    if (copyIn(rq, body, copied) != 0) {
        IOFreeData(body, bodyBytes);
        return EFAULT;
    }
    if (multiple) {
        DaguWifiScanMultiple names;
        if (daguWifiScanMultipleParse(body, copied, &names) != 0) {
            IOFreeData(body, bodyBytes);
            return EINVAL;
        }
        frequencies = daguWifiScanFrequencies(body, copied, DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT,
                                              DAGU_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
        scanType = names.scanType;
        daguWifiScanMultipleTarget(&names, &wantSsid, &wantSsidLen);
    } else {
        UINT32 ssidLen = 0u;
        if (copied >= 0x38u) {
            ssidLen = daguWifiScanU32(body + 0x10u);
            if ((ssidLen != 0u) && (ssidLen <= 32u)) {
                wantSsid = body + 0x14u;
                wantSsidLen = ssidLen;
            }
            scanType = daguWifiScanU32(body + 0x34u);
        }
        frequencies = daguWifiScanFrequencies(body, copied, DAGU_WIFI_SCAN_ONE_CHANNEL_COUNT,
                                              DAGU_WIFI_SCAN_ONE_CHANNELS, mhz);
    }

    if (scanType == DAGU_WIFI_SCAN_TYPE_CACHED) {
        gNet.scanCursor = 0u;
        IOFreeData(body, bodyBytes);
        return 0;
    }

    nw_wifi_status st;
    visibleStatus(&st);
    const UINT32 link = (st.state == NW_STA_UP) ? DAGU_WIFI_LINK_UP
                        : (st.state >= NW_STA_AUTH) ? DAGU_WIFI_LINK_JOINING
                                                    : DAGU_WIFI_LINK_NONE;
    const UINT64 now = netNowMs();
    const UINT64 linkMs = (link == DAGU_WIFI_LINK_UP)
                              ? ((gNet.linkUpMs != 0u) ? (now - gNet.linkUpMs) : 0u)
                              : 0u;
    const BOOL held = hasFresh(wantSsid, wantSsidLen);
    if (!daguWifiScanOnAir(&gNet.air, link, linkMs, held, frequencies != 0u ? mhz : nullptr,
                           frequencies, now)) {
        // Answer from what is held: the radio stays on the access point's channel, so the join's own
        // frames and the DHCP answers are not missed. The scan-done event is still posted, because
        // that is what the framework waits for.
        gNet.scanning = 1u;
        gNet.scanCursor = 0u;
        onScanDone();
        IOFreeData(body, bodyBytes);
        return 0;
    }

    const BOOL merged = (gNet.scanning != 0u);
    gNet.scanning = 1u;
    gNet.scanCursor = 0u;
    const int rc = nw_wifi_scan_frequencies(wantSsid, wantSsidLen, (frequencies != 0u) ? mhz : nullptr,
                                            frequencies);
    if (rc != 0) {
        gNet.scanning = 0u;
        result = ENETDOWN;
    } else if (!merged) {
        daguWifiAirMark(&gNet.air, mhz, frequencies, now);
    }
    IOFreeData(body, bodyBytes);
    return result;
}

// The whole request surface. `set` is SIOCSA80211 and `get` is SIOCGA80211; the two share the dispatch
// because several types answer on both.
INT32 apple80211(BOOL set, DaguWifiAppleReq &rq)
{
    nw_wifi_status st;
    visibleStatus(&st);
    gNet.rec.power = gNet.power;
    gNet.rec.state = daguWifiStateCode(st.state, gNet.power);

    if (set) {
        switch (rq.type) {
        case DAGU_WIFI_REQ_POWER: {
            UINT32 in[6];
            if (copyIn(rq, in, sizeof(in)) != 0) {
                return EFAULT;
            }
            gNet.power = (in[2] != 0u) ? 1u : 0u;
            if (gNet.power == 0u) {
                disconnectUser();
            }
            if (&nw_wifi_power) {
                nw_wifi_power((int)gNet.power);
            }
            postEvent(DAGU_WIFI_KEV_POWER, nullptr, 0u);
            return 0;
        }
        case DAGU_WIFI_REQ_SCAN:
            return scanRequest(rq, false);
        case DAGU_WIFI_REQ_SCAN_MULTIPLE:
            return scanRequest(rq, true);
        case DAGU_WIFI_REQ_ASSOCIATE:
            return associate(rq);
        case DAGU_WIFI_REQ_DISASSOCIATE:
        case DAGU_WIFI_REQ_DEAUTH:
            disconnectUser();
            return 0;
        case DAGU_WIFI_REQ_SCAN_CACHE_CLEAR:
        case DAGU_WIFI_REQ_LOCALE:
        case DAGU_WIFI_REQ_COUNTRY:
        case DAGU_WIFI_REQ_POWERSAVE:
        case DAGU_WIFI_REQ_AUTH_TYPE:
        case DAGU_WIFI_REQ_CIPHER_KEY:
        case DAGU_WIFI_REQ_ABORT_SCAN:
            // Accepted and ignored: the framework sets these before a join and refuses to continue if
            // the driver answers "unsupported".
            return 0;
        default:
            return EOPNOTSUPP;
        }
    }

    switch (rq.type) {
    case DAGU_WIFI_REQ_POWER: {
        UINT32 out[6];
        memset(out, 0, sizeof(out));
        out[0] = 1u;
        out[1] = 1u;
        out[2] = ((gNet.power != 0u) && (st.state != NW_STA_OFF)) ? 1u : 0u;
        return copyOut(rq, out, 24u);
    }
    case DAGU_WIFI_REQ_STATE:
        return answerValue(rq, daguWifiStateCode(st.state, gNet.power));
    case DAGU_WIFI_REQ_OPMODE:
        return answerValue(rq, 1u);
    case DAGU_WIFI_REQ_AUTH_TYPE: {
        UINT32 out[4];
        memset(out, 0, sizeof(out));
        out[0] = 1u;
        out[1] = 1u;
        out[2] = (gNet.keyed != 0u) ? 0x10u : 0u;
        return copyOut(rq, out, sizeof(out));
    }
    case DAGU_WIFI_REQ_POWERSAVE:
        return answerValue(rq, 0u);
    case DAGU_WIFI_REQ_CAPS: {
        UINT8 caps[DAGU_WIFI_CAPS_BYTES];
        daguWifiCapsFill(caps);
        return answerBytes(rq, caps, DAGU_WIFI_CAPS_BYTES);
    }
    case DAGU_WIFI_REQ_PHYMODE: {
        UINT32 out[3];
        memset(out, 0, sizeof(out));
        out[0] = 1u;
        out[1] = 0x7Fu;
        out[2] = (st.state == NW_STA_UP) ? 0x8u : 0u;
        return copyOut(rq, out, sizeof(out));
    }
    case DAGU_WIFI_REQ_SSID:
        if (st.state < NW_STA_ASSOC) {
            return ENOENT;
        }
        return answerBytes(rq, st.ssid, st.ssid_len);
    case DAGU_WIFI_REQ_BSSID:
        if (st.state < NW_STA_ASSOC) {
            return ENOENT;
        }
        return answerBytes(rq, st.bssid, 6u);
    case DAGU_WIFI_REQ_CHANNEL: {
        if (st.state < NW_STA_AUTH) {
            return ENOENT;
        }
        UINT32 out[4];
        memset(out, 0, sizeof(out));
        out[0] = 1u;
        DaguWifiChannelRec ch;
        fillChannel(ch, st.freq_mhz);
        memcpy(&out[1], &ch, sizeof(ch));
        return copyOut(rq, out, sizeof(out));
    }
    case DAGU_WIFI_REQ_RSSI:
    case DAGU_WIFI_REQ_NOISE: {
        if ((rq.type == DAGU_WIFI_REQ_RSSI) && (st.state != NW_STA_UP)) {
            return ENOENT;
        }
        const INT32 rssi  = (st.signal_dbm < 0) ? (INT32)st.signal_dbm : -55;
        const INT32 value = (rq.type == DAGU_WIFI_REQ_RSSI) ? rssi : -95;
        UINT32 out[13];
        memset(out, 0, sizeof(out));
        out[0] = 1u;
        out[1] = 1u;
        out[3] = out[7] = out[8] = out[12] = (UINT32)value;
        return copyOut(rq, out, sizeof(out));
    }
    case DAGU_WIFI_REQ_NSS:
        return answerValue(rq, (st.state == NW_STA_UP) ? 2u : 0u);
    case DAGU_WIFI_REQ_RATE: {
        if (st.state != NW_STA_UP) {
            return answerValue(rq, 0u);
        }
        const UINT32 mbps = (st.tx_rate_100kbps >= 10u) ? (st.tx_rate_100kbps / 10u)
                                                       : ((st.freq_mhz >= 4900u) ? 433u : 144u);
        return answerValue(rq, mbps);
    }
    case DAGU_WIFI_REQ_TXPOWER:
        return answerValue(rq, 15u);
    case DAGU_WIFI_REQ_DRIVER_VERSION:
    case DAGU_WIFI_REQ_HW_VERSION: {
        CHAR8 name[64];
        const CHAR8 *text = (rq.type == DAGU_WIFI_REQ_DRIVER_VERSION) ? "ath11k-dagu 1" : "QCA6390";
        UINTN at = 0u;
        while ((text[at] != '\0') && (at + 1u < sizeof(name))) {
            name[at] = text[at];
            at++;
        }
        name[at] = '\0';
        return answerBytes(rq, name, 256u);
    }
    case DAGU_WIFI_REQ_COUNTRY: {
        CHAR8 cc[3];
        countryCode(cc);
        return answerBytes(rq, cc, 3u);
    }
    case DAGU_WIFI_REQ_ASSOC_RESULT:
        return answerValue(rq, gNet.assocResult);
    case DAGU_WIFI_REQ_CHANNELS:
    case DAGU_WIFI_REQ_HW_CHANNELS: {
        static const UINT16 kKnown[] = {2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u, 2447u,
                                        2452u, 2457u, 2462u, 5180u, 5200u, 5220u, 5240u, 5745u,
                                        5765u, 5785u, 5805u, 5825u};
        UINT8 out[8u + sizeof(kKnown) / sizeof(kKnown[0]) * sizeof(DaguWifiChannelRec) + 8u];
        memset(out, 0, sizeof(out));
        const UINT32 version = 1u;
        memcpy(out, &version, sizeof(version));
        UINT32 count = 0u;
        for (UINTN i = 0u; i < sizeof(kKnown) / sizeof(kKnown[0]); i++) {
            DaguWifiChannelRec ch;
            fillChannel(ch, kKnown[i]);
            ch.flags |= 0x80u;
            memcpy(out + 8u + count * sizeof(ch), &ch, sizeof(ch));
            count++;
        }
        memcpy(out + 4u, &count, sizeof(count));
        return copyOut(rq, out, 8u + count * sizeof(DaguWifiChannelRec));
    }
    case DAGU_WIFI_REQ_SCAN_RESULT: {
        const int count = nw_wifi_bss_count();
        nw_bss_info b;
        do {
            if ((gNet.scanCursor >= (UINT32)count) ||
                (nw_wifi_bss_get((int)gNet.scanCursor, &b) != 0)) {
                gNet.scanCursor = 0u;
                return EIO;
            }
            gNet.scanCursor++;
        } while (!heldUsable(b));
        gNet.rec.scanResults++;
        DaguWifiScanResultRec *rec = (DaguWifiScanResultRec *)IOMallocData(sizeof(DaguWifiScanResultRec));
        if (rec == nullptr) {
            return ENOMEM;
        }
        fillResult(rec, b, rq.length);
        const INT32 rc = copyOut(rq, rec, sizeof(DaguWifiScanResultRec));
        IOFreeData(rec, sizeof(DaguWifiScanResultRec));
        return rc;
    }
    case DAGU_WIFI_REQ_RSSI_BOUNDS: {
        const INT32 bounds[4] = {1, -95, -30, -75};
        return copyOut(rq, bounds, sizeof(bounds));
    }
    case DAGU_WIFI_REQ_CURRENT_NETWORK: {
        if (st.state < NW_STA_ASSOC) {
            return ENOENT;
        }
        nw_bss_info b;
        for (int i = 0, n = nw_wifi_bss_count(); i < n; i++) {
            if ((nw_wifi_bss_get(i, &b) != 0) || (memcmp(b.bssid, st.bssid, 6u) != 0)) {
                continue;
            }
            DaguWifiScanResultRec *rec =
                (DaguWifiScanResultRec *)IOMallocData(sizeof(DaguWifiScanResultRec));
            if (rec == nullptr) {
                return ENOMEM;
            }
            fillResult(rec, b, rq.length);
            rec->rssi = (INT16)st.signal_dbm;
            rec->snr = (INT16)((st.signal_dbm > -95 && st.signal_dbm < 0) ? (st.signal_dbm + 95) : 0);
            const INT32 rc = copyOut(rq, rec, sizeof(DaguWifiScanResultRec));
            IOFreeData(rec, sizeof(DaguWifiScanResultRec));
            return rc;
        }
        return ENOENT;
    }
    default:
        return EOPNOTSUPP;
    }
}

errno_t ifIoctl(ifnet_t, unsigned long cmd, void *data)
{
    switch (cmd) {
    case DAGU_WIFI_NET_SIOCSA80211:
    case DAGU_WIFI_NET_SIOCGA80211: {
        if (data == nullptr) {
            return EINVAL;
        }
        DaguWifiAppleReq *rq = (DaguWifiAppleReq *)data;
        rq->kernel = 0u;   // the framework passes a kernel pointer only when it says so
        gNet.rec.ioctls++;
        const INT32 rc = apple80211((cmd == DAGU_WIFI_NET_SIOCSA80211), *rq);
        if ((rq->type == DAGU_WIFI_REQ_POWER) || (rq->type == DAGU_WIFI_REQ_ASSOCIATE) ||
            (rq->type == DAGU_WIFI_REQ_ASSOC_RESULT) || (rq->type == DAGU_WIFI_REQ_STATE)) {
            LOG_DEBUG(TAG_WIFI, WIFI_CORE, "wifi-net: ioctl %s t=%d len=%u -> %d\n",
                      (cmd == DAGU_WIFI_NET_SIOCSA80211) ? "S" : "G", rq->type, rq->length, rc);
        }
        return rc;
    }
    case SIOCGIFMEDIA: {
        struct ifmediareq *mr = (struct ifmediareq *)data;
        nw_wifi_status st;
        visibleStatus(&st);
        if (mr == nullptr) {
            return EINVAL;
        }
        mr->ifm_current = IFM_IEEE80211 | IFM_AUTO;
        mr->ifm_mask = 0;
        mr->ifm_status = IFM_AVALID | ((st.state == NW_STA_UP) ? IFM_ACTIVE : 0);
        mr->ifm_active = IFM_IEEE80211 | IFM_AUTO;
        mr->ifm_count = 1;
        return 0;
    }
    case SIOCSIFFLAGS:
    case SIOCSIFMTU:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
    case SIOCSIFMEDIA:
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

// ---------------------------------------------------------------------------------------------
// The IOKit shells. This kernel's component list has no IO80211Family and no IONetworkFamily, so
// these classes are declared here with the framework's own names: `wifid` matches on the class name
// of the interface's provider, and the properties below are what makes the interface a built-in
// Wi-Fi controller rather than a generic one.

// The registry nodes are published as *plain* IOService instances and not as the framework's shell
// classes, and that is a deliberate deviation from the reference board with one hard reason:
//
//   `OSDefineMetaClassAndStructors` -- the only way to declare an IOService subclass -- creates a
//   `MetaClass` object whose constructor registers it with OSMetaClass's registry. A dynamic global
//   constructor is exactly what this package forbids in every archive member (the archive is
//   *force-loaded* into the kernel, so its initialisers land in `__DATA,__mod_init_func` of the kernel
//   image and run at a point nothing here can vouch for). Both build gates enforce that red line, and
//   the right response to "the framework's class names need a constructor" is not to weaken the gate
//   for one file.
//
// What the nodes still carry is everything Settings and `configd` read *by property and by name*: the
// interface's name/unit/type, IOBuiltin/IOPrimaryInterface, the MAC, and the role string. What they do
// not carry is the meta-class identity `IO80211Controller` / `IO80211Interface`, which is precisely
// what the settings-interface audit flagged as unproven (`_work/modules/wifi/settings-interface-audit.md`
// §3/U1: the ifnet + ioctl path is what `wifid` drives; the shells were never isolated).
//
// So the sequence to try on the next boot is already written down: if Settings shows no Wi-Fi row
// while `wifi.net` shows en0 up and `wifid` is issuing SIOCGA80211, the shells *are* load-bearing and
// the fix is to move these three nodes into a kext-loaded translation unit, where OSMetaClass's
// constructor is invoked by the kext loader (late, in the only context where it is safe) instead of by
// the kernel's own static-initialiser sweep.

IOService *publishService(IOService *service, IOService *provider, const CHAR8 *name)
{
    if ((service == nullptr) || !service->attach(provider)) {
        OSSafeReleaseNULL(service);
        return nullptr;
    }
    service->setName(name);
    if (!service->start(provider)) {
        service->detach(provider);
        service->release();
        return nullptr;
    }
    service->registerService();
    return service;
}

// The property table from DaguWifiNet.h, applied to one node. Keeping the table in the header means a
// missing property is a unit-test failure instead of a Settings window with no Wi-Fi row.
VOID applyProps(IOService *service, const DaguWifiProp *props, UINT32 count, const UINT8 mac[6])
{
    if ((service == nullptr) || (props == nullptr)) {
        return;
    }
    for (UINT32 i = 0u; i < count; i++) {
        switch (props[i].kind) {
        case DAGU_WIFI_PROP_DATA: {
            if (mac != nullptr) {
                OSData *data = OSData::withBytes(mac, 6u);
                if (data != nullptr) {
                    service->setProperty(props[i].key, data);
                    data->release();
                }
            }
            break;
        }
        case DAGU_WIFI_PROP_TRUE:
            service->setProperty(props[i].key, true);
            break;
        case DAGU_WIFI_PROP_NUMBER: {
            OSNumber *number = OSNumber::withNumber(props[i].number, 32u);
            if (number != nullptr) {
                service->setProperty(props[i].key, number);
                number->release();
            }
            break;
        }
        case DAGU_WIFI_PROP_STRING:
            service->setProperty(props[i].key, props[i].text);
            break;
        }
    }
}

}  // namespace

// IOKit meta-class shells required by iPadOS 17.7.11 wifid / configd (this kernel has no
// IO80211Family / IONetworkFamily; plain IOService nodes cannot match IOServiceMatching
// for IO80211Controller / IO80211Interface / IONetworkStack — proven on v92 where en0=1 &
// wifi.scan found 7 real BSSes but Settings could not open Wi-Fi without these meta-classes).
class IO80211Controller : public IOService {
    OSDeclareDefaultStructors(IO80211Controller);
};
OSDefineMetaClassAndStructors(IO80211Controller, IOService);

class IONetworkInterface : public IOService {
    OSDeclareDefaultStructors(IONetworkInterface);
};
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class IO80211Interface : public IONetworkInterface {
    OSDeclareDefaultStructors(IO80211Interface);
  public:
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *,
                           IOUserClient **) APPLE_KEXT_OVERRIDE
    {
        return kIOReturnUnsupported;
    }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

class IONetworkStackUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IONetworkStackUserClient);
  public:
    IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
    IOReturn clientClose() APPLE_KEXT_OVERRIDE
    {
        terminate();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

class IONetworkStack : public IOService {
    OSDeclareDefaultStructors(IONetworkStack);
  public:
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE
    {
        IONetworkStackUserClient *client = OSTypeAlloc(IONetworkStackUserClient);
        if ((client == nullptr) || !client->initWithTask(task, security, type)) {
            OSSafeReleaseNULL(client);
            return kIOReturnNoMemory;
        }
        if (!client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

namespace {

VOID publishRegistry(const CHAR8 *ifname)
{
    IOService *platform = IOService::getPlatform();
    if (platform == nullptr) {
        return;
    }
    if (gNet.stack == nullptr) {
        IONetworkStack *stack = OSTypeAlloc(IONetworkStack);
        if ((stack != nullptr) && stack->init()) {
            gNet.stack = publishService(stack, platform, "IONetworkStack");
        }
        if (gNet.stack == nullptr) {
            OSSafeReleaseNULL(stack);
        } else {
            gNet.stack->release();
        }
    }
    if (gNet.controller == nullptr) {
        IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
        if ((controller != nullptr) && controller->init()) {
            UINT32 count = 0u;
            const DaguWifiProp *props = daguWifiControllerProps(&count);
            applyProps(controller, props, count, gNet.mac);
            gNet.controller = publishService(controller, platform, "DaguWLANController");
        }
        if (gNet.controller == nullptr) {
            OSSafeReleaseNULL(controller);
            return;
        }
        gNet.controller->release();
    }
    if (gNet.interface == nullptr) {
        IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
        if ((wlan != nullptr) && wlan->init()) {
            UINT32 count = 0u;
            const DaguWifiProp *props = daguWifiInterfaceProps(&count);
            applyProps(wlan, props, count, nullptr);
            wlan->setProperty("IO80211InterfaceRole", DAGU_WIFI_INTERFACE_ROLE);
            wlan->setProperty("IOInterfaceName", ifname);
            wlan->setProperty("BSD Name", ifname);
            wlan->setProperty("IOBuiltin", true);
            gNet.interface = publishService(wlan, gNet.controller, "DaguWLAN");
        }
        if (gNet.interface == nullptr) {
            OSSafeReleaseNULL(wlan);
            return;
        }
        gNet.interface->release();
    }
}

// ---------------------------------------------------------------------------------------------
// ifnet.

errno_t ifnetAttach(VOID)
{
    if (gNet.ifp != nullptr) {
        return 0;
    }
    struct ifnet_init_eparams params;
    memset(&params, 0, sizeof(params));
    params.ver = IFNET_INIT_CURRENT_VERSION;
    params.len = sizeof(params);
    params.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    params.name = "en";
    params.unit = DAGU_WIFI_IF_UNIT;
    params.family = IFNET_FAMILY_ETHERNET;
    params.subfamily = IFNET_SUBFAMILY_WIFI;
    params.type = IFT_ETHER;
    params.output = ifOutput;
    params.demux = ether_demux;
    params.add_proto = ether_add_proto;
    params.del_proto = ether_del_proto;
    params.check_multi = ether_check_multi;
    params.framer = ether_frameout;
    params.ioctl = ifIoctl;
    params.event = ifEventStub;
    static const UINT8 kBroadcast[6] = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    params.broadcast_addr = kBroadcast;
    params.broadcast_len = 6u;

    ifnet_t ifp = nullptr;
    errno_t error = ifnet_allocate_extended(&params, &ifp);
    if ((error != 0) || (ifp == nullptr)) {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi-net: ifnet_allocate_extended failed %d\n", (int)error);
        return error;
    }
    ifnet_set_mtu(ifp, 1500u);
    ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xFFFFu);
    ifnet_set_baudrate(ifp, 54000000ULL);
    ifnet_set_hdrlen(ifp, 14u);
    ifnet_set_addrlen(ifp, 6u);
    ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
    error = ifnet_attach(ifp, nullptr);
    if (error != 0) {
        LOG_ERROR(TAG_WIFI, WIFI_CORE, "wifi-net: ifnet_attach failed %d\n", (int)error);
        ifnet_release(ifp);
        return error;
    }
    ifnet_set_lladdr(ifp, gNet.mac, 6u);
    (void)bpf_attach(ifp, DLT_EN10MB, 14u, nullptr, nullptr);
    gNet.ifp = ifp;
    ifnet_set_flags(ifp, IFF_UP, IFF_UP);
    gNet.rec.en0 = 1u;
    gNet.rec.up = 1u;
    if (&nw_wifi_set_events) {
        nw_wifi_set_events(&kEvents);
    }
    publishRegistry("en0");
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Identity. The stack's early path calls this before anything can read MobileGestalt, and the stack
// itself owns the same two properties; writing them twice is harmless because neither overwrites an
// existing value.

VOID publishIdentity(VOID)
{
    if ((gNet.mac[0] | gNet.mac[1] | gNet.mac[2] | gNet.mac[3] | gNet.mac[4] | gNet.mac[5]) == 0u) {
        return;
    }
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen != nullptr) {
        if (chosen->getProperty("mac-address-wifi0") == nullptr) {
            (void)chosen->setProperty("mac-address-wifi0", gNet.mac, 6u);
        }
        chosen->release();
    }
    IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane);
    if (wlan != nullptr) {
        if (wlan->getProperty("local-mac-address") == nullptr) {
            (void)wlan->setProperty("local-mac-address", gNet.mac, 6u);
        }
        wlan->release();
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Exports.

extern "C" VOID dagu_wifi_net_publish_identity(VOID)
{
    publishIdentity();
}

extern "C" VOID dagu_wifi_net_start(const UINT8 mac[6])
{
    if (mac == nullptr) {
        return;
    }
    if (gNet.ifp != nullptr) {
        // A second start (a retried `wifi.stack start`) only refreshes the address.
        memcpy(gNet.mac, mac, 6u);
        ifnet_set_lladdr(gNet.ifp, gNet.mac, 6u);
        return;
    }
    memcpy(gNet.mac, mac, 6u);
    for (UINT32 i = 0u; i < 6u; i++) {
        gNet.rec.mac[i] = gNet.mac[i];
    }
    publishIdentity();
    gNet.power = 1u;
    gNet.assocResult = DAGU_WIFI_ASSOC_PENDING;
    if (ifnetAttach() != 0) {
        return;
    }
    LOG_INFO(TAG_WIFI, WIFI_CORE, "wifi-net: en0 up mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
             gNet.mac[0], gNet.mac[1], gNet.mac[2], gNet.mac[3], gNet.mac[4], gNet.mac[5]);
}

extern "C" VOID dagu_wifi_net_stop(VOID)
{
    if (gNet.ifp == nullptr) {
        return;
    }
    flushRx();
    freeRxList(gNet.rxHead);
    gNet.rxHead = nullptr;
    gNet.rxTail = nullptr;
    ifnet_set_flags(gNet.ifp, 0, IFF_UP | IFF_RUNNING);
    gNet.rec.up = 0u;
    gNet.rec.running = 0u;
    // The ifnet itself stays attached: `ifnet_detach` from a console thread would race the socket
    // layer's own teardown, and a stopped stack is reported through `netRegistered` instead.
    gNet.power = 0u;
}

extern "C" INT32 dagu_wifi_net_status_lines(CHAR8 *out, UINTN cap)
{
    if ((out == nullptr) || (cap == 0u)) {
        return 0;
    }
    nw_wifi_status st;
    visibleStatus(&st);
    DaguWifiNetRecord rec = gNet.rec;
    rec.en0 = (gNet.ifp != nullptr) ? 1u : 0u;
    rec.up = (gNet.ifp != nullptr) ? 1u : 0u;
    rec.running = ((gNet.ifp != nullptr) && ((ifnet_flags(gNet.ifp) & IFF_RUNNING) != 0u)) ? 1u : 0u;
    rec.power = gNet.power;
    rec.state = daguWifiStateCode(st.state, gNet.power);
    rec.ioctls = gNet.rec.ioctls;
    rec.bssCount = (UINT32)nw_wifi_bss_count();
    rec.ssidLength = st.ssid_len;
    for (UINT32 i = 0u; (i < st.ssid_len) && (i < 32u); i++) {
        rec.ssid[i] = (CHAR8)st.ssid[i];
    }
    rec.ssid[32] = '\0';
    rec.freqMhz = st.freq_mhz;
    rec.rssi = st.signal_dbm;
    rec.rateKbps = st.tx_rate_100kbps;
    for (UINT32 i = 0u; i < 6u; i++) {
        rec.mac[i] = st.mac[i];
    }
    daguWifiFormatNet(&rec, out, cap);
    return 1;
}

extern "C" BOOL dagu_wifi_net_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *, const CHAR8 *),
                                             VOID *ctx)
{
    if ((cmd == nullptr) || (emit == nullptr)) {
        return false;
    }
    const CHAR8 *p = cmd;
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    const CHAR8 *end = p;
    while ((*end != '\0') && (*end != ' ') && (*end != '\t') && (*end != '\r') && (*end != '\n')) {
        end++;
    }
    if ((UINTN)(end - p) != 8u) {
        return false;
    }
    static const CHAR8 kName[] = "wifi.net";
    for (UINT32 i = 0u; i < 8u; i++) {
        if (p[i] != kName[i]) {
            return false;
        }
    }
    if (daguWifiNetHasArgument(cmd)) {
        emit(ctx, "[wifi] usage: wifi.net   (no argument: it only reports)\r\n");
        return true;
    }
    CHAR8 line[DAGU_WIFI_NET_LINE_MAX];
    if (dagu_wifi_net_status_lines(line, sizeof(line)) != 0) {
        emit(ctx, line);
        emit(ctx, "\r\n");
    }
    if (&dagu_wifi_stack_status_lines) {
        CHAR8 stackLine[DAGU_WIFI_NET_LINE_MAX];
        if (dagu_wifi_stack_status_lines(stackLine, sizeof(stackLine)) != 0) {
            emit(ctx, stackLine);
            emit(ctx, "\r\n");
        }
    }
    return true;
}

#endif /* !DAGU_WIFI_HOSTED */
