// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi: en0 and the Apple80211 surface, decision half.
//
// iPadOS 17.7.11's Wi-Fi is not driven through IOKit. `IO80211Interface::newUserClient` answers
// "unsupported" on the reference board, and `wifid` / `airportd` / Settings reach the driver through
// the ifnet's `ioctl` with SIOCSA80211/SIOCGA80211 and a 40-byte `apple80211req`, plus `kev_post_msg`
// for the asynchronous half. Everything in this header is the *format* half of that contract, kept out
// of the kernel translation unit so it can be unit-tested byte for byte:
//
//   - the request layout (16-byte name, type, value, length, kernel flag, pointer) and the type numbers
//     Settings actually uses (power 19, scan 10/86, results 11, associate 20/21, state 13, ...);
//   - the card capabilities bitmap and the two bits that decide whether a scan ever reaches the
//     driver at all (22 = named scans supported, 46 = scan-done is reported by an event);
//   - the named-scan body Settings fills in (`0x8` count, `0xc` entries of 40 bytes, `0x200` type) and
//     the channel list at `0x210`/`0x214` (12-byte entries, 0x8 = 2.4 GHz, 0x10 = 5 GHz);
//   - the 0x8e8-byte scan-result record: channel at 0x4, RSSI at 0xe, BSSID at 0x14, SSID at 0x32,
//     information elements at 0x8c (2048 bytes), a continuous-clock timestamp at 0x8d0;
//   - the age policy (a network not heard for 60 s leaves the list, the joined one reads 0) and the
//     "answer from the held list" policy (never scan off-channel during a join or for 15 s after, and
//     not again within 20 s for channels already visited);
//   - the registry property table that makes the interface look like a built-in Wi-Fi controller.
//
// The kernel half (DaguWifiNet.cpp) owns the ifnet, the mbufs, the kev messages and the IOKit shells.
#ifndef DAGU_WIFI_NET_H
#define DAGU_WIFI_NET_H

#include "types.h"

#include "DaguWifiCore.h"   // DaguWifiText: the bounded formatter the kernel TU has no snprintf for

// ---------------------------------------------------------------------------------------------
// The ioctl numbers and the request. `apple80211req` is exactly 40 bytes: 16 of name, five 32-bit
// fields and an 8-byte user pointer. Settings fills `req_if_name` and lets the ifnet's own identity
// decide which interface it is -- but `req_data` is a *user* address unless req_kernel says otherwise,
// which is why the kernel half has exactly one copyin/copyout pair and nothing else touches it.
#define DAGU_WIFI_NET_SIOCSA80211  ((UINT32)0x802869c8u)
#define DAGU_WIFI_NET_SIOCGA80211  ((UINT32)0xc02869c9u)
#define DAGU_WIFI_NET_IFNAME_MAX   16u

typedef struct DaguWifiAppleReq {
    CHAR8    name[DAGU_WIFI_NET_IFNAME_MAX];   // req_if_name
    INT32    type;                             // req_type
    INT32    value;                            // req_val
    UINT32   length;                           // req_len
    UINT32   kernel;                            // req_kernel: 1 = req_data is a kernel pointer
    UINT64   data;                              // req_data
} DaguWifiAppleReq;

// The request types, in the numbering IO80211 uses (not ours to choose). The ones with a comment are
// the ones a complete "Settings -> Wi-Fi -> join" needs; the rest are answered so `airportd`'s probe
// loop does not log a failure every two seconds.
#define DAGU_WIFI_REQ_SSID            1
#define DAGU_WIFI_REQ_AUTH_TYPE       2
#define DAGU_WIFI_REQ_CIPHER_KEY      3
#define DAGU_WIFI_REQ_CHANNEL         4
#define DAGU_WIFI_REQ_POWERSAVE       5
#define DAGU_WIFI_REQ_TXPOWER         7
#define DAGU_WIFI_REQ_RATE            8
#define DAGU_WIFI_REQ_BSSID           9
#define DAGU_WIFI_REQ_SCAN            10   // scan, one channel list at 0x44/0x48
#define DAGU_WIFI_REQ_SCAN_RESULT     11   // iterative: one record per call, EIO at the end
#define DAGU_WIFI_REQ_CAPS            12   // the capability bitmap
#define DAGU_WIFI_REQ_STATE           13   // 0..4
#define DAGU_WIFI_REQ_PHYMODE         14
#define DAGU_WIFI_REQ_OPMODE          15
#define DAGU_WIFI_REQ_RSSI            16
#define DAGU_WIFI_REQ_NOISE           17
#define DAGU_WIFI_REQ_POWER           19   // the on/off switch (in[2] on set, 24 bytes on get)
#define DAGU_WIFI_REQ_ASSOCIATE       20   // join
#define DAGU_WIFI_REQ_ASSOC_RESULT    21   // 0 pending, 1 ok, 2 failed, 9 timeout, 21 bad key
#define DAGU_WIFI_REQ_DISASSOCIATE    22
#define DAGU_WIFI_REQ_CHANNELS        27
#define DAGU_WIFI_REQ_LOCALE          28
#define DAGU_WIFI_REQ_DEAUTH          29
#define DAGU_WIFI_REQ_DRIVER_VERSION  43
#define DAGU_WIFI_REQ_HW_VERSION      44
#define DAGU_WIFI_REQ_COUNTRY         51   // "XX" when nothing better is known
#define DAGU_WIFI_REQ_RADIO_INFO      54
#define DAGU_WIFI_REQ_SCAN_MULTIPLE   86   // named scan, 0x14e8 bytes
#define DAGU_WIFI_REQ_SCAN_CACHE_CLEAR 90
#define DAGU_WIFI_REQ_CURRENT_NETWORK 103
#define DAGU_WIFI_REQ_RSSI_BOUNDS     106
#define DAGU_WIFI_REQ_CHANNELS_INFO   207
#define DAGU_WIFI_REQ_HW_CHANNELS     254
#define DAGU_WIFI_REQ_NSS             353
#define DAGU_WIFI_REQ_ABORT_SCAN      382

// `req_type == kScanReq` with this scan type means "answer from what you already hold".
#define DAGU_WIFI_SCAN_TYPE_CACHED    3u

// The association outcomes, as `kAssociateResult` reports them.
#define DAGU_WIFI_ASSOC_PENDING       0
#define DAGU_WIFI_ASSOC_OK            1
#define DAGU_WIFI_ASSOC_FAILED        2
#define DAGU_WIFI_ASSOC_TIMEOUT       9
#define DAGU_WIFI_ASSOC_BAD_KEY       21

// The Apple80211 kev family (class 6, subclass 1, KEV_VENDOR_APPLE). Only the ones the interface
// posts are listed; the numbers are the framework's.
#define DAGU_WIFI_KEV_POWER           1
#define DAGU_WIFI_KEV_SSID            2
#define DAGU_WIFI_KEV_BSSID           3
#define DAGU_WIFI_KEV_LINK            4
#define DAGU_WIFI_KEV_ASSOC_DONE      9
#define DAGU_WIFI_KEV_SCAN_DONE       10
#define DAGU_WIFI_KEV_RSSI            39

// ---------------------------------------------------------------------------------------------
// Capabilities. `Apple80211Scan` keeps this bitmap in its own context and tests two bits before it
// even asks the driver: without 22 a scan that names a network fails immediately with -3903 and never
// reaches us; without 46 the framework will not wait for the scan-done event and reads an empty list.
#define DAGU_WIFI_CAPS_BYTES          12u
#define DAGU_WIFI_CAP_NAMED_SCAN      22u
#define DAGU_WIFI_CAP_SCAN_DONE_EVENT 46u

static inline VOID daguWifiCapsFill(UINT8 caps[DAGU_WIFI_CAPS_BYTES])
{
    // AES, AES-CCM, power management, short slot and preamble, WPA2, WME, short guard interval at
    // 20 MHz, named scans, scan-done-by-event.
    static const UINT8 kHas[] = {2u, 3u, 6u, 9u, 10u, 14u, 17u, 19u,
                                 DAGU_WIFI_CAP_NAMED_SCAN, DAGU_WIFI_CAP_SCAN_DONE_EVENT};
    for (UINT32 i = 0u; i < DAGU_WIFI_CAPS_BYTES; i++) {
        caps[i] = 0u;
    }
    for (UINT32 i = 0u; i < (UINT32)(sizeof(kHas) / sizeof(kHas[0])); i++) {
        caps[kHas[i] / 8u] = (UINT8)(caps[kHas[i] / 8u] | (UINT8)(1u << (kHas[i] % 8u)));
    }
}

static inline BOOL daguWifiCapsHas(const UINT8 caps[DAGU_WIFI_CAPS_BYTES], UINT32 bit)
{
    return ((caps[bit / 8u] >> (bit % 8u)) & 1u) != 0u;
}

// ---------------------------------------------------------------------------------------------
// The named-scan body (request 86). IO80211 fills 0x14e8 bytes; the two offsets that matter are the
// entry count/array and the scan type, and the channel list is 0x210/0x214.
#define DAGU_WIFI_SCAN_MULTIPLE_BYTES  0x14e8u
#define DAGU_WIFI_SCAN_SSID_COUNT      0x8u
#define DAGU_WIFI_SCAN_SSIDS           0xcu
#define DAGU_WIFI_SCAN_SSID_ENTRY      40u
#define DAGU_WIFI_SCAN_SSID_MAX        10u    // nine names plus the zeroed wildcard
#define DAGU_WIFI_SCAN_TYPE            0x200u

typedef struct DaguWifiScanMultiple {
    UINT32 named;      // entries with a name, in ssid[0..named)
    UINT32 wildcard;   // a zero-length entry was present (asks every network to answer)
    UINT32 scanType;
    UINT8  length[DAGU_WIFI_SCAN_SSID_MAX];
    UINT8  ssid[DAGU_WIFI_SCAN_SSID_MAX][32];
} DaguWifiScanMultiple;

static inline UINT32 daguWifiScanU32(const UINT8 *at)
{
    return (UINT32)at[0] | ((UINT32)at[1] << 8) | ((UINT32)at[2] << 16) | ((UINT32)at[3] << 24);
}

// 0 and `out` filled, or -1 for a request shorter than its scan type, more entries than the array
// holds, or a name longer than 32 bytes. A malformed body is refused rather than partially believed.
static inline INT32 daguWifiScanMultipleParse(const UINT8 *req, UINTN size, DaguWifiScanMultiple *out)
{
    if ((req == nullptr) || (out == nullptr)) {
        return -1;
    }
    UINT8 *raw = (UINT8 *)out;
    for (UINTN i = 0u; i < sizeof(*out); i++) {
        raw[i] = 0u;
    }
    if (size < (DAGU_WIFI_SCAN_TYPE + 4u)) {
        return -1;
    }
    const UINT32 count = daguWifiScanU32(req + DAGU_WIFI_SCAN_SSID_COUNT);
    if (count > DAGU_WIFI_SCAN_SSID_MAX) {
        return -1;
    }
    for (UINT32 i = 0u; i < count; i++) {
        const UINT8 *entry = req + DAGU_WIFI_SCAN_SSIDS + i * DAGU_WIFI_SCAN_SSID_ENTRY;
        const UINT32 length = daguWifiScanU32(entry + 4u);
        if (length > 32u) {
            return -1;
        }
        if (length == 0u) {
            out->wildcard = 1u;
            continue;
        }
        out->length[out->named] = (UINT8)length;
        for (UINT32 k = 0u; k < length; k++) {
            out->ssid[out->named][k] = entry[8u + k];
        }
        out->named++;
    }
    out->scanType = daguWifiScanU32(req + DAGU_WIFI_SCAN_TYPE);
    return 0;
}

// What the radio is asked to probe for. The driver's scan takes one name or none: exactly one name
// without the wildcard means "just that one"; several names (or a wildcard, or none) means "every
// network", which finds everything that broadcasts. A hidden network answers only a probe carrying its
// name, which would take one scan per name -- not done, and the reason `named == 1` is a special case.
static inline VOID daguWifiScanMultipleTarget(const DaguWifiScanMultiple *s, const UINT8 **ssid,
                                              UINT32 *length)
{
    if ((s == nullptr) || (ssid == nullptr) || (length == nullptr)) {
        return;
    }
    if ((s->named == 1u) && (s->wildcard == 0u)) {
        *ssid = s->ssid[0];
        *length = s->length[0];
        return;
    }
    *ssid = nullptr;
    *length = 0u;
}

// ---------------------------------------------------------------------------------------------
// Channels. Both scans carry a 12-byte record per channel {version, channel, flags}: flags bit 3 is
// 2.4 GHz and bit 4 is 5 GHz, and the number is the IEEE channel.
#define DAGU_WIFI_SCAN_ONE_CHANNEL_COUNT      0x44u
#define DAGU_WIFI_SCAN_ONE_CHANNELS           0x48u
#define DAGU_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT 0x210u
#define DAGU_WIFI_SCAN_MULTIPLE_CHANNELS      0x214u
#define DAGU_WIFI_SCAN_CHANNEL_ENTRY          12u
#define DAGU_WIFI_SCAN_CHANNELS_READ          64u
#define DAGU_WIFI_SCAN_FREQUENCIES            NW_SCAN_FREQ_MAX_FOR_NET
#define DAGU_WIFI_CHANNEL_2GHZ                0x8u
#define DAGU_WIFI_CHANNEL_5GHZ                0x10u

// The library's own cap (`NW_WIFI_SCAN_FREQUENCIES_MAX` in nw_abi.h). Repeated here so this header
// stays types.h-only; the kernel half has a static_assert tying the two together.
#define NW_SCAN_FREQ_MAX_FOR_NET 32u

static inline UINT32 daguWifiChannelMhz(UINT32 channel, UINT32 flags)
{
    if ((flags & DAGU_WIFI_CHANNEL_2GHZ) != 0u) {
        if (channel == 14u) {
            return 2484u;
        }
        if ((channel >= 1u) && (channel <= 13u)) {
            return 2407u + 5u * channel;
        }
        return 0u;
    }
    if ((flags & DAGU_WIFI_CHANNEL_5GHZ) != 0u) {
        if ((channel >= 1u) && (channel <= 196u)) {
            return 5000u + 5u * channel;
        }
        return 0u;
    }
    return 0u;
}

static inline VOID daguWifiChannelFromMhz(UINT32 mhz, UINT32 *channel, UINT32 *flags)
{
    UINT32 ch = 0u;
    UINT32 fl = 0u;
    if (mhz >= 4900u) {
        ch = (mhz - 5000u) / 5u;
        fl = 0x2u | DAGU_WIFI_CHANNEL_5GHZ;
    } else if (mhz == 2484u) {
        ch = 14u;
        fl = 0x2u | DAGU_WIFI_CHANNEL_2GHZ;
    } else if (mhz >= 2412u) {
        ch = (mhz - 2407u) / 5u;
        fl = 0x2u | DAGU_WIFI_CHANNEL_2GHZ;
    }
    if (channel != nullptr) {
        *channel = ch;
    }
    if (flags != nullptr) {
        *flags = fl;
    }
}

// The distinct frequencies a request asks for, in order; 0 means "every band" (no list, nothing this
// driver reports, too many entries, or a list that runs past the bytes copied). Taking the list
// seriously is what keeps a Settings join prompt from turning into a full-band scan: airportd names
// two to eighteen channels, and a full-band scan took ~15 s on the reference board -- past the 12 s
// the framework waits, so every such scan came back empty.
static inline UINT32 daguWifiScanFrequencies(const UINT8 *req, UINTN size, UINT32 countAt,
                                             UINT32 listAt, UINT32 mhz[DAGU_WIFI_SCAN_FREQUENCIES])
{
    if ((req == nullptr) || (size < (UINTN)countAt + 4u)) {
        return 0u;
    }
    const UINT32 count = daguWifiScanU32(req + countAt);
    if ((count == 0u) || (count > DAGU_WIFI_SCAN_CHANNELS_READ) ||
        (size < (UINTN)listAt + (UINTN)count * DAGU_WIFI_SCAN_CHANNEL_ENTRY)) {
        return 0u;
    }
    UINT32 n = 0u;
    for (UINT32 i = 0u; i < count; i++) {
        const UINT8 *entry = req + listAt + i * DAGU_WIFI_SCAN_CHANNEL_ENTRY;
        const UINT32 f = daguWifiChannelMhz(daguWifiScanU32(entry + 4u), daguWifiScanU32(entry + 8u));
        if (f == 0u) {
            continue;
        }
        BOOL seen = false;
        for (UINT32 k = 0u; k < n; k++) {
            seen = seen || (mhz[k] == f);
        }
        if (seen) {
            continue;
        }
        if (n == DAGU_WIFI_SCAN_FREQUENCIES) {
            return 0u;
        }
        mhz[n] = f;
        n++;
    }
    return n;
}

// ---------------------------------------------------------------------------------------------
// The scan-result record IO80211 reads (0x8e8 bytes) and its per-hand-out fields.
#define DAGU_WIFI_SCAN_RESULT_BYTES   0x8e8u
#define DAGU_WIFI_SCAN_ELEMENTS_AT    0x8cu
#define DAGU_WIFI_SCAN_ELEMENTS_BYTES 2048u
#define DAGU_WIFI_SCAN_TIMESTAMP_AT   0x8d0u
// The field offsets follow from the record above (and are asserted in the kernel half): the channel
// block ends at 0x10, so the noise/snr/rssi words start at 0x10/0x12/0x14 and the RSSI itself lands at
// 0x16.
#define DAGU_WIFI_SCAN_RSSI_AT        0x16u
#define DAGU_WIFI_SCAN_BSSID_AT       0x1cu
#define DAGU_WIFI_SCAN_SSIDLEN_AT     0x60u
#define DAGU_WIFI_SCAN_SSID_AT        0x61u

typedef struct DaguWifiChannelRec {
    UINT32 version;
    UINT32 channel;
    UINT32 flags;
} DaguWifiChannelRec;

// The record itself, field for field in the framework's order. The information-element block is the
// largest member; `unused*` are the gaps the framework skips, kept so the offsets stay checkable.
typedef struct DaguWifiScanResultRec {
    UINT32 version;
    DaguWifiChannelRec ch;
    UINT16 noiseKnown;
    INT16  noise;
    INT16  snr;
    INT16  rssi;
    UINT16 beaconInterval;
    UINT16 capability;
    UINT8  bssid[6];
    UINT8  rateCount;
    UINT8  unused0;
    UINT32 rates[15];
    UINT8  ssidLength;
    UINT8  ssid[32];
    UINT8  unused1[3];
    UINT32 ageMs;
    UINT8  flags;
    UINT8  unused2;
    UINT16 elementsLength;
    UINT8  elements[DAGU_WIFI_SCAN_ELEMENTS_BYTES];
    UINT8  unused3[68];
    UINT64 timestamp;
    UINT8  unused4[16];
} DaguWifiScanResultRec;

static inline UINTN daguWifiScanElementsRoom(UINT32 requestBytes)
{
    if (requestBytes <= DAGU_WIFI_SCAN_ELEMENTS_AT) {
        return 0u;
    }
    const UINT32 room = requestBytes - DAGU_WIFI_SCAN_ELEMENTS_AT;
    return (room < DAGU_WIFI_SCAN_ELEMENTS_BYTES) ? (UINTN)room : (UINTN)DAGU_WIFI_SCAN_ELEMENTS_BYTES;
}

// When a network heard `ageMs` ago was heard, on the clock that counts sleep (the framework uses the
// timestamp to age its list, so a wrong clock base makes every network look ancient or brand new).
static inline UINT64 daguWifiScanStamp(UINT64 nowNs, UINT32 ageMs)
{
    const UINT64 age = (UINT64)ageMs * 1000000ULL;
    return (nowNs > age) ? (nowNs - age) : 0u;
}

// ---------------------------------------------------------------------------------------------
// Policy: which networks are worth handing out, and when a scan has to go on the air.
#define DAGU_WIFI_HELD_MS              60000u
#define DAGU_WIFI_LINK_SETTLE_MS       15000u
#define DAGU_WIFI_RESCAN_MS            20000u
#define DAGU_WIFI_AIR_CHANNELS         64u

#define DAGU_WIFI_LINK_NONE            0u
#define DAGU_WIFI_LINK_JOINING         1u
#define DAGU_WIFI_LINK_UP              2u

typedef struct DaguWifiAir {
    UINT64 everyMs;                              // a scan that named no channel: every band
    UINT32 mhz[DAGU_WIFI_AIR_CHANNELS];
    UINT64 atMs[DAGU_WIFI_AIR_CHANNELS];
} DaguWifiAir;

static inline BOOL daguWifiHeldStale(UINT32 ageMs)
{
    return ageMs > DAGU_WIFI_HELD_MS;
}

static inline VOID daguWifiAirMark(DaguWifiAir *air, const UINT32 *mhz, UINTN count, UINT64 nowMs)
{
    if (air == nullptr) {
        return;
    }
    if (count == 0u) {
        air->everyMs = nowMs;
        return;
    }
    for (UINTN i = 0u; i < count; i++) {
        UINTN place = 0u;
        for (UINTN slot = 0u; slot < DAGU_WIFI_AIR_CHANNELS; slot++) {
            if (air->mhz[slot] == mhz[i]) {
                place = slot;
                break;
            }
            if (air->atMs[slot] < air->atMs[place]) {
                place = slot;   // an empty slot is the oldest
            }
        }
        air->mhz[place] = mhz[i];
        air->atMs[place] = nowMs;
    }
}

static inline BOOL daguWifiAirRecent(UINT64 atMs, UINT64 nowMs)
{
    return (atMs != 0u) && (nowMs >= atMs) && ((nowMs - atMs) < DAGU_WIFI_RESCAN_MS);
}

// Whether a scan request has to go on the air. linkMs is how long the link has been up; held says
// there is something to answer with. A scan off the access point's channel during a join (or just
// after) misses the handshake and the DHCP answer, which is the failure this policy exists to avoid.
static inline BOOL daguWifiScanOnAir(const DaguWifiAir *air, UINT32 link, UINT64 linkMs, BOOL held,
                                     const UINT32 *mhz, UINTN count, UINT64 nowMs)
{
    if ((link == DAGU_WIFI_LINK_NONE) || !held) {
        return true;
    }
    if ((link == DAGU_WIFI_LINK_JOINING) || (linkMs < DAGU_WIFI_LINK_SETTLE_MS)) {
        return false;
    }
    if (daguWifiAirRecent(air->everyMs, nowMs)) {
        return false;
    }
    if (count == 0u) {
        return true;
    }
    for (UINTN i = 0u; i < count; i++) {
        UINTN slot = 0u;
        while ((slot < DAGU_WIFI_AIR_CHANNELS) && (air->mhz[slot] != mhz[i])) {
            slot++;
        }
        if ((slot == DAGU_WIFI_AIR_CHANNELS) || !daguWifiAirRecent(air->atMs[slot], nowMs)) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// The association request Settings sends (`kAssociate`). Three body sizes exist on this OS family
// (0x250, 0x358 for iOS 17, 0x360 for the newer one); the fields this driver needs are at the same
// offsets in all three, which is why one struct with the shortest body is enough -- but the *length*
// still has to be one of the three, because that is how the framework says which it sent.
typedef struct DaguWifiAssocParams {
    UINT32 ssidLength;
    UINT8  ssid[32];
    UINT8  bssid[6];
    UINT8  unused[2];
    UINT32 keyVersion;
    UINT32 keyLength;
    UINT32 keyCipher;
    UINT16 keyFlags;
    UINT16 keyIndex;
    UINT8  key[64];
} DaguWifiAssocParams;

#define DAGU_WIFI_ASSOC_BODY_LEGACY  0x250u
#define DAGU_WIFI_ASSOC_BODY_IOS17   0x358u
#define DAGU_WIFI_ASSOC_BODY_CURRENT 0x360u
#define DAGU_WIFI_ASSOC_BODY_MODERN  0x290u
// The parameters are 0x7c bytes: ssid_length(4) + ssid(32) + bssid(6) + pad(2) + key_version/
// key_length/key_cipher(12) + key_flags/key_index(4) + key(64). They start at 0x0c in legacy/ios17
// (0x0c + 0x7c = 0x88) and at 0x10 in modern 0x290 bodies (0x10 + 0x7c = 0x8c).
#define DAGU_WIFI_ASSOC_PARAMS_SIZE  0x7cu

// Cipher selectors Settings uses for `key_cipher`: 6 is a 32-byte raw PSK (which becomes 64 hex
// characters for the supplicant) and 10 is a passphrase.
#define DAGU_WIFI_CIPHER_PSK         6u
#define DAGU_WIFI_CIPHER_PASSPHRASE  10u

static inline UINT32 daguWifiAssocBodyBytes(UINT32 requestBytes)
{
    if ((requestBytes == DAGU_WIFI_ASSOC_BODY_LEGACY) || (requestBytes == DAGU_WIFI_ASSOC_BODY_IOS17) ||
        (requestBytes == DAGU_WIFI_ASSOC_BODY_CURRENT) || (requestBytes == DAGU_WIFI_ASSOC_BODY_MODERN)) {
        return requestBytes;
    }
    return 0u;
}

// 0 when the key is one this driver can hand to the supplicant, a negative value otherwise. An open
// network is `keyLength == 0` and always accepted.
static inline INT32 daguWifiAssocKeyCheck(UINT32 keyCipher, UINT32 keyLength)
{
    if (keyLength == 0u) {
        return 0;
    }
    if ((keyCipher == DAGU_WIFI_CIPHER_PSK) && (keyLength == 32u)) {
        return 0;
    }
    if ((keyCipher == DAGU_WIFI_CIPHER_PASSPHRASE) && (keyLength >= 8u) && (keyLength <= 63u)) {
        return 0;
    }
    return -1;
}

// The state `kState` reports: 0 off/idle, 1 scanning, 2 authenticating, 3 associating (keys
// included), 4 up.
static inline UINT32 daguWifiStateCode(UINT32 staState, UINT32 powered)
{
    if (powered == 0u) {
        return 0u;
    }
    // The library's ladder: OFF, IDLE, SCANNING, AUTH, ASSOC, KEYS, UP.
    switch (staState) {
    case 2u: return 1u;   // scanning
    case 3u: return 2u;   // auth
    case 4u:
    case 5u: return 3u;   // assoc / keys
    case 6u: return 4u;   // up
    default: return 0u;
    }
}

// ---------------------------------------------------------------------------------------------
// The registry nodes. `publish_registry` builds an IO80211Controller, an IO80211Interface and an
// IONetworkStack, because this kernel's component list has no IO80211Family to inherit from -- the
// classes have to be declared here, and the properties below are what makes the system treat the
// interface as a built-in Wi-Fi device. The table is data so the kernel half cannot drift from it.
typedef enum DaguWifiPropKind {
    DAGU_WIFI_PROP_DATA = 0,     // raw bytes (a MAC address)
    DAGU_WIFI_PROP_TRUE,         // OSDictionary-free boolean, i.e. an OSBoolean true
    DAGU_WIFI_PROP_NUMBER,       // OSNumber of `number` bits
    DAGU_WIFI_PROP_STRING        // a C string property
} DaguWifiPropKind;

typedef struct DaguWifiProp {
    const CHAR8      *key;
    DaguWifiPropKind  kind;
    const CHAR8      *text;   // DAGU_WIFI_PROP_STRING
    UINT64            number; // DAGU_WIFI_PROP_NUMBER
} DaguWifiProp;

// `BSD Name` and `IOInterfaceName` are both "en0": the first is what ifconfig and the socket layer
// read, the second is what the framework matches on. IOInterfaceType is IFT_ETHER (6).
#define DAGU_WIFI_IFT_ETHER 6u
#define DAGU_WIFI_IF_UNIT   0u

#define DAGU_WIFI_CONTROLLER_PROPS 2u
#define DAGU_WIFI_INTERFACE_PROPS  7u

static inline const DaguWifiProp *daguWifiControllerProps(UINT32 *count)
{
    static const DaguWifiProp kProps[DAGU_WIFI_CONTROLLER_PROPS] = {
        {"IOMACAddress", DAGU_WIFI_PROP_DATA, nullptr, 0u},
        {"IOBuiltin", DAGU_WIFI_PROP_TRUE, nullptr, 0u},
    };
    if (count != nullptr) {
        *count = DAGU_WIFI_CONTROLLER_PROPS;
    }
    return kProps;
}

static inline const DaguWifiProp *daguWifiInterfaceProps(UINT32 *count)
{
    static const DaguWifiProp kProps[DAGU_WIFI_INTERFACE_PROPS] = {
        {"IOInterfaceName", DAGU_WIFI_PROP_STRING, "en0", 0u},
        {"BSD Name", DAGU_WIFI_PROP_STRING, "en0", 0u},
        {"IOInterfaceNamePrefix", DAGU_WIFI_PROP_STRING, "en", 0u},
        {"IOInterfaceType", DAGU_WIFI_PROP_NUMBER, nullptr, DAGU_WIFI_IFT_ETHER},
        {"IOInterfaceUnit", DAGU_WIFI_PROP_NUMBER, nullptr, DAGU_WIFI_IF_UNIT},
        {"IOBuiltin", DAGU_WIFI_PROP_TRUE, nullptr, 0u},
        {"IOPrimaryInterface", DAGU_WIFI_PROP_TRUE, nullptr, 0u},
    };
    if (count != nullptr) {
        *count = DAGU_WIFI_INTERFACE_PROPS;
    }
    return kProps;
}

// `IO80211InterfaceRole` is published as a string too, but it is not in the table above because it is
// the one property whose spelling the framework compares against rather than storing.
#define DAGU_WIFI_INTERFACE_ROLE "Infrastructure"

// ---------------------------------------------------------------------------------------------
// Counters and the `wifi.net` line.
typedef struct DaguWifiNetRecord {
    UINT32 en0;          // the ifnet exists
    UINT32 up;           // IFF_UP
    UINT32 running;      // IFF_RUNNING (the link, as Settings reads it)
    UINT32 power;
    UINT32 state;
    UINT32 ioctls;
    UINT32 scanRequests;
    UINT32 scanResults;
    UINT32 assocRequests;
    UINT32 rxPackets;
    UINT32 rxErrors;
    UINT32 txPackets;
    UINT32 txRefused;
    UINT32 kevPosts;
    UINT32 bssCount;
    UINT32 mac[6];
    UINT32 ssidLength;
    CHAR8  ssid[33];
    UINT32 freqMhz;
    INT32  rssi;
    UINT32 rateKbps;
} DaguWifiNetRecord;

#define DAGU_WIFI_NET_LINE_MAX 320u

static inline VOID daguWifiFormatNet(const DaguWifiNetRecord *r, CHAR8 *out, UINTN cap)
{
    DaguWifiText t;
    if ((r == nullptr) || (out == nullptr) || (cap == 0u)) {
        return;
    }
    daguWifiTextReset(&t, out, cap);
    daguWifiTextAppend(&t, "[wifi.net] en0=");
    daguWifiTextAppendUint(&t, r->en0, 1u);
    daguWifiTextAppend(&t, " up=");
    daguWifiTextAppendUint(&t, r->up, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->running, 1u);
    daguWifiTextAppend(&t, " pwr=");
    daguWifiTextAppendUint(&t, r->power, 1u);
    daguWifiTextAppend(&t, " sta=");
    daguWifiTextAppendUint(&t, r->state, 1u);
    daguWifiTextAppend(&t, " io=");
    daguWifiTextAppendUint(&t, r->ioctls, 1u);
    daguWifiTextAppend(&t, " scan=");
    daguWifiTextAppendUint(&t, r->scanRequests, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->scanResults, 1u);
    daguWifiTextAppend(&t, " bss=");
    daguWifiTextAppendUint(&t, r->bssCount, 1u);
    daguWifiTextAppend(&t, " join=");
    daguWifiTextAppendUint(&t, r->assocRequests, 1u);
    daguWifiTextAppend(&t, " rx=");
    daguWifiTextAppendUint(&t, r->rxPackets, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->rxErrors, 1u);
    daguWifiTextAppend(&t, " tx=");
    daguWifiTextAppendUint(&t, r->txPackets, 1u);
    daguWifiTextAppend(&t, "/");
    daguWifiTextAppendUint(&t, r->txRefused, 1u);
    daguWifiTextAppend(&t, " kev=");
    daguWifiTextAppendUint(&t, r->kevPosts, 1u);
    daguWifiTextAppend(&t, " freq=");
    daguWifiTextAppendUint(&t, r->freqMhz, 1u);
    daguWifiTextAppend(&t, " rssi=");
    daguWifiTextAppendInt(&t, r->rssi);
    daguWifiTextAppend(&t, " rate=");
    daguWifiTextAppendUint(&t, r->rateKbps / 1000u, 1u);
    daguWifiTextAppend(&t, ".");
    daguWifiTextAppendUint(&t, (r->rateKbps % 1000u) / 100u, 1u);
    daguWifiTextAppend(&t, "M ssid=\"");
    for (UINT32 i = 0u; (i < r->ssidLength) && (i < 32u); i++) {
        const UINT8 c = (UINT8)r->ssid[i];
        daguWifiTextAppendChar(&t, ((c >= 0x20u) && (c < 0x7Fu)) ? (CHAR8)c : '?');
    }
    daguWifiTextAppend(&t, "\" mac=");
    for (UINT32 i = 0u; i < 6u; i++) {
        if (i != 0u) {
            daguWifiTextAppendChar(&t, ':');
        }
        daguWifiTextAppendHex(&t, r->mac[i], 2u);
    }
}

// ---------------------------------------------------------------------------------------------
// The console token rules live with the transport half, but the *argument* of `wifi.net` is fixed:
// no argument. `wifi.net` on its own reports; anything else is a usage error rather than a silent
// report, because an operator who typed `wifi.net reset` believes they reset something.
static inline BOOL daguWifiNetHasArgument(const CHAR8 *cmd)
{
    if (cmd == nullptr) {
        return false;
    }
    const CHAR8 *p = cmd;
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    while ((*p != '\0') && (*p != ' ') && (*p != '\t') && (*p != '\r') && (*p != '\n')) {
        p++;
    }
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    return (*p != '\0') && (*p != '\r') && (*p != '\n');
}

// The country code a scan result set implies: the strongest beacon's IE 7 (two uppercase letters),
// or "XX" when nobody said. Settings asks for this (request 51) and there is no country property to
// read it from -- the reference board answers it exactly this way.
static inline VOID daguWifiCountryFromIe(const UINT8 *ie, UINT32 ieLen, INT32 rssi, CHAR8 cc[3],
                                         INT32 *bestRssi)
{
    if ((cc == nullptr) || (bestRssi == nullptr)) {
        return;
    }
    if (*bestRssi <= -200) {
        // The caller's sentinel (-200) means "nothing heard yet": the answer starts as XX and only a
        // real beacon with a real IE 7 replaces it.
        cc[0] = 'X';
        cc[1] = 'X';
        cc[2] = '\0';
    }
    if ((ie == nullptr) || (rssi <= *bestRssi)) {
        return;
    }
    UINT32 o = 0u;
    while ((o + 2u <= ieLen) && (o + 2u + ie[o + 1u] <= ieLen)) {
        if ((ie[o] == 7u) && (ie[o + 1u] >= 2u) && (ie[o + 2u] >= 'A') && (ie[o + 2u] <= 'Z') &&
            (ie[o + 3u] >= 'A') && (ie[o + 3u] <= 'Z')) {
            cc[0] = (CHAR8)ie[o + 2u];
            cc[1] = (CHAR8)ie[o + 3u];
            cc[2] = '\0';
            *bestRssi = rssi;
            return;
        }
        o += 2u + ie[o + 1u];
    }
}

#endif /* DAGU_WIFI_NET_H */
