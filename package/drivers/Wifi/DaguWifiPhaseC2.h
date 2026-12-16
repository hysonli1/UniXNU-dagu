// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase C-2: the QMI handover, decision half.
//
// Phase C-1 handed the AMSS image to the BHIe and waited until BHI_EXECENV said AMSS. C-2 is the next
// conversation: the endpoint is running firmware, and everything from here on is messages. Concretely
// (phase-c-design.md §3.2, fourteen transactions in the order j716f measured on this exact chip):
//
//    1 H->D  MHI START_CHAN(18) on Ch20 (IPCR UL) and Ch21 (IPCR DL)      -> CCE code 1
//    2 H->D  QRTR HELLO  (node 1 -> broadcast)
//    3 D->H  QRTR NEW_SERVER service 0x45 (WLFW)                          -> node/port to address
//    4 H->D  QMI IND_REGISTER_REQ   0x0020                                -> result 0
//    5 H->D  QMI HOST_CAP_REQ       0x0034  (m3_support = m3.bin exists)   -> result 0
//    6 D->H  QMI IND REQUEST_MEM_IND 0x0035  {size, type, cfg_count} x N
//    7 H->D  QMI RESPOND_MEM_REQ    0x0036  {addr, size, type, restore=0} x N
//    8 D->H  QMI IND FW_MEM_READY_IND 0x0037
//    9 H->D  QMI CAP_REQ            0x0024                                -> fw_version/board/soc/macs
//   10 H->D  QMI BDF_DOWNLOAD_REQ   0x0025  bdf_type=4 REGDB, 6144 B/chunk -> result 0 each
//   11 H->D  QMI BDF_DOWNLOAD_REQ   0x0025  bdf_type=1 ELF,   6144 B/chunk -> result 0 each
//   12 H->D  QMI M3_INFO_REQ        0x003C  {arena+0x700000, 266,684}
//   13 D->H  QMI IND FW_INIT_DONE_IND 0x0038                              -> the C-2 criterion
//   14 H->D  QMI WLAN_MODE_REQ      0x0022  mode=0 MISSION                -> a bonus, not a gate
//
// This header owns the part of C-2 that is a pure transformation of its arguments -- the arena v2
// plan and its sequential Q6-heap allocator, the MHI command/transfer TREs and their events, QRTR
// v1/v2 framing, the QMI WLFW encoder/decoder, and the record with its one-line formatter -- so the
// host tests can drive every byte against a second transcription. DaguWifiPhaseC.cpp owns the order
// of the transactions and the registers in between.
//
// Three rules this header exists to make checkable:
//
//   1. **Every wire offset is a named constant, never a struct copy.** QRTR v1 puts `confirm_rx`
//      *before* `size` and the destination node/port *after* it (J716fMhiQrtr.c:41-66), and QMI's
//      header is seven bytes with no padding. A `memcpy(&hdr, pkt, sizeof hdr)` is the classic way
//      to get a packet the chip ignores; the encoders below write field by field and the decoders
//      read field by field, so the transcriptions of the offsets are the only thing to get wrong --
//      and each one is a unit test.
//   2. **The QRTR packet-type enum in the design note is wrong and is corrected here.** The note's
//      table says `HELLO` is type 4; every real source says otherwise (`HELLO` = 2, `NEW_SERVER` = 4).
//      Four independent transcriptions agree, and the wire test pins them:
//        - refs/dagu/Xiaomi_Kernel_OpenSource/include/uapi/linux/qrtr.h:19-30 (the enum itself)
//        - J716fMhiQrtr.h:70-80 (the measured SM8150 run)
//        - refs/other/SM8550_UniXNU-sheng-UniXNU/package/QcomQrtr.h:20-21 (the measured SM8550 run)
//        - upstream Linux net/qrtr/qrtr.h (QRTR_TYPE_DATA == 1 first, then HELLO)
//      The control payload's own first word repeats the packet type (qrtr_ctrl_pkt.cmd), so a wrong
//      enum value fails twice: once as an unknown packet, once as an unknown control command.
//   3. **`total_size` has two measured spellings and only one of them is the default.** cnss2 sends
//      the *remaining* byte count per chunk (cnss2/qmi.c:749), j716f sends the *file* size
//      (J716fWcnProbe.cpp:2836-2840) and got ten chunks with err=0 on this board. The default here is
//      j716f's; the remaining-length variant is one boolean away, so a `resp.result != 0` experiment
//      is a single-variable change instead of a rewrite.
//
// Header-only and C++11: no IOKit, no XNU, no libc, no global state. The only includes are the shared
// types header and this package's own pure-logic headers.
#ifndef DAGU_WIFI_PHASE_C2_H
#define DAGU_WIFI_PHASE_C2_H

// The package's own include convention (AGENTS.md §3.1): `types.h` is package/Common's, found through
// the include path every TU of this package already carries.
#include "types.h"

#include "DaguWifiCore.h"
// The sequence half (DaguWifiPhaseC2.cpp) takes both earlier records -- Phase B's arena and Phase C-1's
// handover -- so their types have to be visible here. PhaseC.h already pulls in PhaseA/PhaseB, and none
// of the three includes this header, so the order is acyclic and every TU that can reach C-2 sees the
// same declarations it uses.
#include "DaguWifiPhaseC.h"

// ---------------------------------------------------------------------------------------------
// 1. Arena v2: the 64 MiB that C-2 needs and C-1's 8 MiB could not hold (phase-c-design.md §3.1).
//
// C-1 lived inside Phase B's 8 MiB block: nine BHIe segments (4.5 MiB), the meta block and the sink.
// C-2 adds three things that do not fit there -- the firmware's own DDR/CALDB regions (6,160,384 +
// 884,736 bytes, requested by the *firmware* at run time), `m3.bin` (266,684 bytes) at +0x700000,
// and two IPCR rings with 48 buffers -- so the arena doubles to 64 MiB with this fixed layout
// (J716fWcnProbe.cpp:1602-1618 and 2593-2613 are the reference's numbers):
//
//   0x0000000  16 x 512 KiB units. C-1 uses nine; only the first ten end before the meta block, so
//              ten is the real image cap and the other six units are address reserve for a BHIe
//              variant -- *not* free space while the meta block lives where it does.
//   0x0050000  meta: vector table 4 KiB / context block 32 KiB at +0x10000 / MSI sink 4 KiB at +0x20000
//   0x0060000  IPCR: UL ring 0x0 / DL ring 0x1000 / DL buffers 0x10000 (32 x 8 KiB) /
//              UL buffers 0x50000 (16 x 8 KiB)
//   0x0070000  m3.bin (1 MiB reserved, the payload is 266,684 bytes)
//   0x0080000..0x4000000  Q6 heap, 56 MiB, sequentially allocated for the firmware's regions
//
// The design table's "IPCR 0x61000" is the two rings plus one buffer page short: the layout's own
// offsets already encode 0x10000 + 32*0x2000 + 16*0x2000, so the region spans 0x70000 bytes and the
// static assertions below hold the offsets to that arithmetic rather than to the summary number.
// The two sizes are the board's (DaguWifiBoard.h), stated there because Phase B's allocator and the
// page-table pool are sized from them; alias rather than restate, so the layout arithmetic below and
// the allocator ladder cannot drift apart.
#define DAGU_WIFI_C2_ARENA_BYTES         DAGU_WIFI_ARENA_V2_BYTES      // 64 MiB
// The reference refuses to run C-2 in anything smaller (J716fWcnProbe.cpp:2776-2779). 32 MiB is also
// what the ladder falls back to when a machine cannot serve eight 8 MiB runs, so it is the floor, not
// the target: the heap needs room for the firmware's DDR and CALDB regions plus m3.bin.
#define DAGU_WIFI_C2_ARENA_MIN_BYTES     DAGU_WIFI_ARENA_V2_MIN_BYTES  // 32 MiB

#define DAGU_WIFI_C2_IMAGE_OFF           ((UINT32)0x00000000u)
#define DAGU_WIFI_C2_IMAGE_UNITS         16u                   // units the layout reserves
#define DAGU_WIFI_C2_IMAGE_UNITS_USABLE  10u                   // units that end before the meta block
#define DAGU_WIFI_C2_SEG_BYTES           DAGU_WIFI_ARENA_SEG_BYTES  // 512 KiB: one BHI image unit

#define DAGU_WIFI_C2_META_OFF            ((UINT32)0x00500000u)  // 1 MiB aligned, the 9-segment answer
#define DAGU_WIFI_C2_META_TABLE_OFF      ((UINT32)0x00000000u)  // relative to META_OFF: 4 KiB
#define DAGU_WIFI_C2_META_TABLE_BYTES    ((UINT32)0x00001000u)
#define DAGU_WIFI_C2_META_CTX_OFF        ((UINT32)0x00010000u)  // 64 KiB in: one page past the table
#define DAGU_WIFI_C2_META_CTX_BYTES      DAGU_WIFI_MHI_CTX_BLOCK_BYTES  // 32 KiB
#define DAGU_WIFI_C2_META_SINK_OFF       ((UINT32)0x00020000u)
#define DAGU_WIFI_C2_META_SINK_BYTES     DAGU_WIFI_MSI_SINK_BYTES       // 4 KiB
#define DAGU_WIFI_C2_META_BYTES          (DAGU_WIFI_C2_META_SINK_OFF + DAGU_WIFI_C2_META_SINK_BYTES)

#define DAGU_WIFI_C2_IPCR_OFF            ((UINT32)0x00600000u)
#define DAGU_WIFI_C2_IPCR_UL_RING_OFF    ((UINT32)0x00000000u)
#define DAGU_WIFI_C2_IPCR_DL_RING_OFF    ((UINT32)0x00001000u)
#define DAGU_WIFI_C2_IPCR_RING_BYTES     ((UINT32)0x00000400u)  // 64 elements x 16 bytes
#define DAGU_WIFI_C2_IPCR_DL_BUFS_OFF    ((UINT32)0x00010000u)
#define DAGU_WIFI_C2_IPCR_UL_BUFS_OFF    ((UINT32)0x00050000u)
#define DAGU_WIFI_C2_IPCR_BUF_BYTES      ((UINT32)0x00002000u)  // 8 KiB, one packet per buffer
#define DAGU_WIFI_C2_IPCR_DL_BUFS         32u
#define DAGU_WIFI_C2_IPCR_UL_BUFS         16u
#define DAGU_WIFI_C2_IPCR_BYTES \
    (DAGU_WIFI_C2_IPCR_UL_BUFS_OFF + (DAGU_WIFI_C2_IPCR_UL_BUFS * DAGU_WIFI_C2_IPCR_BUF_BYTES))

#define DAGU_WIFI_C2_M3_OFF              ((UINT32)0x00700000u)
#define DAGU_WIFI_C2_M3_MAX_BYTES        ((UINT32)0x00100000u)  // the 1 MiB reservation
#define DAGU_WIFI_C2_HEAP_OFF            ((UINT32)0x00800000u)
#define DAGU_WIFI_C2_HEAP_BYTES          ((UINT32)0x03800000u)  // 56 MiB

// The three payload sizes this board actually loads. They are constants and not comments because the
// chunk counts below (4 for the regdb, 10 for the ELF BDF) are then arithmetic the compiler checks.
#define DAGU_WIFI_C2_M3_BYTES            ((UINT32)266684u)
#define DAGU_WIFI_C2_REGDB_BYTES         ((UINT32)19348u)
#define DAGU_WIFI_C2_BDF_ELF_BYTES       ((UINT32)57868u)

// region boundaries, in order, none overlapping: a wrong number here is a firmware write into the
// context block or a buffer over another buffer, and both are silent on the wire.
static_assert(DAGU_WIFI_C2_META_OFF ==
                  (DAGU_WIFI_C2_IMAGE_UNITS_USABLE * DAGU_WIFI_C2_SEG_BYTES),
              "ten 512 KiB units end exactly where the meta block starts");
static_assert((DAGU_WIFI_C2_META_OFF & 0x000FFFFFu) == 0u,
              "the meta block starts on the 1 MiB boundary the meta arithmetic rounds to");
static_assert((DAGU_WIFI_C2_META_OFF + DAGU_WIFI_C2_META_BYTES) <= DAGU_WIFI_C2_IPCR_OFF,
              "the meta block must not reach the IPCR rings");
static_assert((DAGU_WIFI_C2_IPCR_OFF + DAGU_WIFI_C2_IPCR_BYTES) <= DAGU_WIFI_C2_M3_OFF,
              "the IPCR buffers must not reach m3.bin");
static_assert((DAGU_WIFI_C2_M3_OFF + DAGU_WIFI_C2_M3_MAX_BYTES) <= DAGU_WIFI_C2_HEAP_OFF,
              "m3.bin's 1 MiB reservation must not reach the Q6 heap");
static_assert((DAGU_WIFI_C2_HEAP_OFF + DAGU_WIFI_C2_HEAP_BYTES) == DAGU_WIFI_C2_ARENA_BYTES,
              "the Q6 heap ends at the arena's last byte");
static_assert((DAGU_WIFI_C2_IPCR_DL_BUFS_OFF +
               (DAGU_WIFI_C2_IPCR_DL_BUFS * DAGU_WIFI_C2_IPCR_BUF_BYTES)) ==
                  DAGU_WIFI_C2_IPCR_UL_BUFS_OFF,
              "the 32 DL buffers end exactly where the 16 UL buffers start");
static_assert((DAGU_WIFI_C2_IPCR_UL_BUFS_OFF +
               (DAGU_WIFI_C2_IPCR_UL_BUFS * DAGU_WIFI_C2_IPCR_BUF_BYTES)) ==
                  DAGU_WIFI_C2_IPCR_BYTES,
              "the UL buffers end exactly at the end of the IPCR region");
static_assert(DAGU_WIFI_C2_M3_BYTES <= DAGU_WIFI_C2_M3_MAX_BYTES,
              "m3.bin fits its 1 MiB reservation");
static_assert(DAGU_WIFI_C2_META_OFF >=
                  (DAGU_WIFI_C2_IMAGE_UNITS * DAGU_WIFI_C2_SEG_BYTES) / 2u,
              "the meta block is past the units C-1 fills (9), not overlapping them");

// Which region an arena offset belongs to, as a small enum, so a log line can name the thing a
// mis-addressed write would have hit instead of printing a bare offset.
#define DAGU_WIFI_C2_REGION_IMAGE 0u
#define DAGU_WIFI_C2_REGION_META  1u
#define DAGU_WIFI_C2_REGION_IPCR  2u
#define DAGU_WIFI_C2_REGION_M3    3u
#define DAGU_WIFI_C2_REGION_HEAP  4u
#define DAGU_WIFI_C2_REGION_NONE  5u

static inline UINT32 daguWifiC2RegionOf(UINT64 arenaOffset)
{
    // Exact ranges, not "the next base wins": the layout has real gaps (meta -> IPCR, IPCR -> m3, m3
    // -> heap is closed) and a write into one of them should be reported as "nothing lives here"
    // rather than as the region it happens to precede.
    if (arenaOffset < (UINT64)DAGU_WIFI_C2_META_OFF) {
        return DAGU_WIFI_C2_REGION_IMAGE;
    }
    if (arenaOffset < ((UINT64)DAGU_WIFI_C2_META_OFF + DAGU_WIFI_C2_META_BYTES)) {
        return DAGU_WIFI_C2_REGION_META;
    }
    if ((arenaOffset >= (UINT64)DAGU_WIFI_C2_IPCR_OFF) &&
        (arenaOffset < ((UINT64)DAGU_WIFI_C2_IPCR_OFF + DAGU_WIFI_C2_IPCR_BYTES))) {
        return DAGU_WIFI_C2_REGION_IPCR;
    }
    if ((arenaOffset >= (UINT64)DAGU_WIFI_C2_M3_OFF) &&
        (arenaOffset < ((UINT64)DAGU_WIFI_C2_M3_OFF + DAGU_WIFI_C2_M3_MAX_BYTES))) {
        return DAGU_WIFI_C2_REGION_M3;
    }
    if ((arenaOffset >= (UINT64)DAGU_WIFI_C2_HEAP_OFF) &&
        (arenaOffset < (UINT64)DAGU_WIFI_C2_ARENA_BYTES)) {
        return DAGU_WIFI_C2_REGION_HEAP;
    }
    return DAGU_WIFI_C2_REGION_NONE;
}

static inline const CHAR8 *daguWifiC2RegionName(UINT32 region)
{
    switch (region) {
    case DAGU_WIFI_C2_REGION_IMAGE: return "image";
    case DAGU_WIFI_C2_REGION_META:  return "meta";
    case DAGU_WIFI_C2_REGION_IPCR:  return "ipcr";
    case DAGU_WIFI_C2_REGION_M3:    return "m3";
    case DAGU_WIFI_C2_REGION_HEAP:  return "heap";
    default:                        return "?";
    }
}

// The meta block's base is 1 MiB aligned after the image, which is how the reference derives it
// (J716fWcnProbe.cpp:1603); C-1's nine segments make that exactly 0x500000, and DAGU_WIFI_C2_META_OFF
// is that answer frozen for the fixed v2 layout. The helper stays for a BHIe variant with another
// segment count: it is the arithmetic, not the number, that has to be reproduced.
static inline UINT32 daguWifiC2MetaBaseFor(UINT32 imageSegs)
{
    const UINT32 raw = imageSegs * DAGU_WIFI_C2_SEG_BYTES;

    return (raw + 0x000FFFFFu) & ~0x000FFFFFu;
}

static_assert(((9u * DAGU_WIFI_C2_SEG_BYTES + 0x000FFFFFu) & ~0x000FFFFFu) ==
                  DAGU_WIFI_C2_META_OFF,
              "C-1's nine segments produce exactly the v2 meta offset");

// ---------------------------------------------------------------------------------------------
// 2. The Q6 heap: one sequential allocator, because that is what the firmware's REQUEST_MEM_IND is.
//
// The firmware asks for a list of regions and the host answers each with an address. The reference
// hands them out of `arena+0x800000` in request order, aligning each start (J716fWcnProbe.cpp:2722-2734):
//
//     align = (size >= 1 MiB) ? 1 MiB : 64 KiB
//
// The design note says "4 KiB for the rest"; 64 KiB is what was measured, and it is a superset of the
// 4 KiB floor, so the allocator uses the measured value and the tests assert *both* (a 64 KiB aligned
// address is also 4 KiB aligned, so nothing that needs a page boundary is refused).
//
// The heap may hand out a region that spans arena units, and that is deliberate. The arena's units
// are separate physical runs, but nothing in the heap is host-touched: these regions are the Q6's own
// DDR, written only by the firmware, and the address the firmware is given is one contiguous 32-bit
// IOVA range (dmaBase + offset) because the SMMU context bank maps unit i at dmaBase + i*segBytes.
// The device therefore sees `0xA0800000..0xA4000000` as one run whatever the host's physical shape is
// (8 x 8 MiB or 128 x 512 KiB), and a 6,160,384-byte DDR request that crosses a unit
// boundary is answered rather than refused. What must not span a unit is the small fixed set the host
// CPU *does* fill -- the 512 KiB BHIe image segments, the 32 KiB meta block, the 448 KiB IPCR region
// and m3.bin -- and those are placed by C-1/C-2 at 512 KiB-aligned offsets, each inside one unit by
// their own layout arithmetic (every arena unit is at least 512 KiB), not by this allocator.
#define DAGU_WIFI_C2_ALLOC_BIG_THRESHOLD ((UINT32)0x00100000u)  // at or above 1 MiB
#define DAGU_WIFI_C2_ALLOC_BIG_ALIGN     ((UINT32)0x00100000u)  // 1 MiB
#define DAGU_WIFI_C2_ALLOC_SMALL_ALIGN   ((UINT32)0x00010000u)  // 64 KiB, the measured value
#define DAGU_WIFI_C2_ALLOC_MIN_ALIGN     ((UINT32)0x00001000u)  // the 4 KiB floor

static_assert((DAGU_WIFI_C2_ALLOC_BIG_ALIGN % DAGU_WIFI_C2_ALLOC_MIN_ALIGN) == 0u,
              "the 1 MiB alignment keeps the 4 KiB floor");
static_assert((DAGU_WIFI_C2_ALLOC_SMALL_ALIGN % DAGU_WIFI_C2_ALLOC_MIN_ALIGN) == 0u,
              "and so does the measured 64 KiB one");
static_assert(DAGU_WIFI_C2_ALLOC_BIG_THRESHOLD == DAGU_WIFI_C2_ALLOC_BIG_ALIGN,
              "the reference's threshold and its alignment are the same 1 MiB");

#define DAGU_WIFI_C2_ALLOC_OK       0u
#define DAGU_WIFI_C2_ALLOC_ERR_ARG  1u  // no heap, or a zero-byte request
#define DAGU_WIFI_C2_ALLOC_ERR_ROOM 2u  // the request runs past the arena

static inline const CHAR8 *daguWifiC2AllocStatusName(UINT32 status)
{
    switch (status) {
    case DAGU_WIFI_C2_ALLOC_OK:       return "ok";
    case DAGU_WIFI_C2_ALLOC_ERR_ARG:  return "arg";
    case DAGU_WIFI_C2_ALLOC_ERR_ROOM: return "room";
    default:                          return "?";
    }
}

typedef struct DaguWifiC2Q6Heap {
    BOOL   ok;          // init succeeded; `false` means every allocation answers ERR_ARG
    UINT32 segs;        // arena units, 1 .. DAGU_WIFI_ARENA_SEG_COUNT * 8 (the v2 arena is up to 128)
    UINT32 segBytes;    // bytes per unit
    UINT64 arenaBytes;  // segs * segBytes: the allocator's ceiling
    UINT64 dmaBase;     // device-visible address of arena byte 0 (Phase B's window base)
    UINT64 cursor;      // arena offset of the next free byte
    UINT64 allocated;   // sum of the sizes handed out (the record prints this against the heap size)
    UINT32 allocs;
    UINT32 refusedRoom;
    UINT32 refusedArg;
} DaguWifiC2Q6Heap;

static_assert(sizeof(DaguWifiC2Q6Heap) == ((UINT32)0x00000040u),
              "the heap record is 64 bytes: geometry, cursor and two refusal counters");

static inline UINT32 daguWifiC2Q6AlignFor(UINT32 bytes)
{
    return (bytes >= DAGU_WIFI_C2_ALLOC_BIG_THRESHOLD) ? DAGU_WIFI_C2_ALLOC_BIG_ALIGN
                                                       : DAGU_WIFI_C2_ALLOC_SMALL_ALIGN;
}

static inline VOID daguWifiC2Q6HeapReset(DaguWifiC2Q6Heap *h)
{
    if (h == nullptr) {
        return;
    }
    h->ok = false;
    h->segs = 0u;
    h->segBytes = 0u;
    h->arenaBytes = 0u;
    h->dmaBase = 0u;
    h->cursor = DAGU_WIFI_C2_HEAP_OFF;
    h->allocated = 0u;
    h->allocs = 0u;
    h->refusedRoom = 0u;
    h->refusedArg = 0u;
}

// `dmaBase` is the address the *firmware* sees; it must be non-zero because a region handed to the
// firmware at address 0 is a region the firmware will not be able to tell from "no region".
static inline BOOL daguWifiC2Q6HeapInit(DaguWifiC2Q6Heap *h, UINT32 arenaSegs, UINT32 segBytes,
                                        UINT64 dmaBase)
{
    daguWifiC2Q6HeapReset(h);
    if ((h == nullptr) || (arenaSegs == 0u) || (segBytes == 0u) || (dmaBase == 0u)) {
        return false;
    }
    // 512 KiB units in a 64 MiB arena is 128; refuse anything that would overflow the multiply.
    if ((arenaSegs > 1024u) || (segBytes > DAGU_WIFI_C2_ARENA_BYTES)) {
        return false;
    }
    const UINT64 arenaBytes = (UINT64)arenaSegs * (UINT64)segBytes;

    if ((arenaBytes < DAGU_WIFI_C2_ARENA_MIN_BYTES) ||
        (arenaBytes < ((UINT64)DAGU_WIFI_C2_HEAP_OFF + DAGU_WIFI_C2_ALLOC_MIN_ALIGN))) {
        return false;
    }
    h->ok = true;
    h->segs = arenaSegs;
    h->segBytes = segBytes;
    h->arenaBytes = arenaBytes;
    h->dmaBase = dmaBase;
    h->cursor = DAGU_WIFI_C2_HEAP_OFF;
    return true;
}

// How many arena units [off, off+bytes) touches. A device-visible range is one contiguous IOVA run
// either way (dmaBase + off); this is how the *host* view is described, so a caller that wants to walk
// the memory -- or a test that wants to prove a region really does cross a boundary -- can ask.
static inline UINT32 daguWifiC2Q6UnitsSpanned(const DaguWifiC2Q6Heap *h, UINT64 off, UINT32 bytes)
{
    if ((h == nullptr) || (h->segBytes == 0u) || (bytes == 0u)) {
        return 0u;
    }
    const UINT64 first = off / (UINT64)h->segBytes;
    const UINT64 last = (off + (UINT64)bytes - 1u) / (UINT64)h->segBytes;

    return (UINT32)(last - first) + 1u;
}

static inline BOOL daguWifiC2Q6Contains(const DaguWifiC2Q6Heap *h, UINT64 off, UINT32 bytes)
{
    if ((h == nullptr) || (bytes == 0u) || (off < DAGU_WIFI_C2_HEAP_OFF)) {
        return false;
    }
    return ((off + (UINT64)bytes) <= h->arenaBytes) && ((off + (UINT64)bytes) >= off);
}

// Hands out `bytes` (1 .. the heap's own size). On success `*outOff` is the arena offset, `*outDma`
// the address the firmware gets, and the cursor moves past it: no free(), because the firmware owns
// these regions for the rest of the boot and handing one back would be a second writer.
static inline UINT32 daguWifiC2Q6Alloc(DaguWifiC2Q6Heap *h, UINT32 bytes, UINT64 *outOff,
                                       UINT64 *outDma)
{
    if ((h == nullptr) || !h->ok || (bytes == 0u)) {
        if (h != nullptr) {
            h->refusedArg++;
        }
        return DAGU_WIFI_C2_ALLOC_ERR_ARG;
    }
    const UINT64 align = (UINT64)daguWifiC2Q6AlignFor(bytes);
    const UINT64 off = (h->cursor + align - 1u) & ~(align - 1u);

    if ((off < h->cursor) || ((off + (UINT64)bytes) < off) ||
        ((off + (UINT64)bytes) > h->arenaBytes)) {
        h->refusedRoom++;
        return DAGU_WIFI_C2_ALLOC_ERR_ROOM;
    }
    // No unit-span refusal here, on purpose. [off, off+bytes) may cross any number of units: the
    // regions this allocator hands out are the Q6's own DDR, written by the firmware and never by the
    // host CPU, and the firmware only ever sees dmaBase + off -- one contiguous 32-bit IOVA range,
    // because the SMMU context bank maps unit i at dmaBase + i*segBytes. Refusing a crossing here would
    // reject the firmware's ordinary 6,160,384-byte DDR request on a 128 x 512 KiB arena (it spans
    // twelve units) for no reason the device can observe. The host-filled fixed regions are kept
    // 512 KiB-aligned layout, not by this check.
    h->cursor = off + (UINT64)bytes;
    h->allocated += (UINT64)bytes;
    h->allocs++;
    if (outOff != nullptr) {
        *outOff = off;
    }
    if (outDma != nullptr) {
        *outDma = h->dmaBase + off;
    }
    return DAGU_WIFI_C2_ALLOC_OK;
}

// The two regions the firmware always asks for, as the design's own numbers, so a test can size the
// heap without hard-coding a second copy of them.
#define DAGU_WIFI_C2_QMI_DDR_BYTES    ((UINT32)6160384u)  // 6016 KiB: the DDR region (F2)
#define DAGU_WIFI_C2_QMI_CALDB_BYTES  ((UINT32)884736u)   // 864 KiB: the calibration database

static_assert((DAGU_WIFI_C2_QMI_DDR_BYTES + DAGU_WIFI_C2_QMI_CALDB_BYTES) <
                  DAGU_WIFI_C2_HEAP_BYTES,
              "the two regions the firmware asked for on this board fit the 56 MiB heap");

// ---------------------------------------------------------------------------------------------
// 3. MHI: the two IPCR channels and their TREs.
//
// C-1 already built the context block; C-2 only rings the command ring and moves TREs. The layout is
// the reference's (J716fMhiQrtr.h:12-55), each field one measured bit:
//
//   command TRE   dword1 = (chid << 24) | (cmd << 16)          cmd 18 = START_CHAN
//   transfer TRE  dword0 = length (16-bit), dword1 = (type 2 << 16) | (IEOT << 9)
//   event         type = dword1[23:16], chid = dword1[31:24], code = dword0[31:24],
//                 length = dword0[15:0], ptr = the TRE the event refers to
#define DAGU_WIFI_C2_TRE_BYTES              ((UINT32)0x00000010u)
#define DAGU_WIFI_C2_MHI_CH_UL               20u  // IPCR outbound (host -> firmware)
#define DAGU_WIFI_C2_MHI_CH_DL               21u  // IPCR inbound (firmware -> host)
#define DAGU_WIFI_C2_MHI_CMD_RESET_CHAN      16u
#define DAGU_WIFI_C2_MHI_CMD_STOP_CHAN       17u
#define DAGU_WIFI_C2_MHI_CMD_START_CHAN      18u
#define DAGU_WIFI_C2_MHI_EV_CC_SUCCESS       1u   // "command completion: success"
#define DAGU_WIFI_C2_MHI_TRE_TYPE_TRANSFER   2u
#define DAGU_WIFI_C2_MHI_PKT_STATE_CHANGE    0x20u
#define DAGU_WIFI_C2_MHI_PKT_CMD_COMPLETION  0x21u
#define DAGU_WIFI_C2_MHI_PKT_TRANSFER        0x22u
#define DAGU_WIFI_C2_MHI_PKT_EE              0x40u
#define DAGU_WIFI_C2_MHI_IEOT_SHIFT          9u

typedef struct DaguWifiC2Tre {
    UINT64 ptr;     // a transfer TRE's buffer address; a command/event's TRE address
    UINT32 dword0;  // length (low 16) and, in an event, the code (high 8)
    UINT32 dword1;  // type (bits 23:16), channel (bits 31:24), IEOT (bit 9)
} DaguWifiC2Tre;

static_assert(sizeof(DaguWifiC2Tre) == DAGU_WIFI_C2_TRE_BYTES,
              "one ring element is the 16 bytes the context block promised");
static_assert(offsetof(DaguWifiC2Tre, dword0) == 8u, "dword0 lives at byte 8");
static_assert(offsetof(DaguWifiC2Tre, dword1) == 12u, "dword1 lives at byte 12");

static inline DaguWifiC2Tre daguWifiC2CmdTre(UINT32 chid, UINT32 cmd)
{
    DaguWifiC2Tre el;

    el.ptr = 0u;
    el.dword0 = 0u;
    el.dword1 = ((chid & 0xFFu) << 24) | ((cmd & 0xFFu) << 16);
    return el;
}

static inline DaguWifiC2Tre daguWifiC2StartChanTre(UINT32 chid)
{
    return daguWifiC2CmdTre(chid, DAGU_WIFI_C2_MHI_CMD_START_CHAN);
}

static inline DaguWifiC2Tre daguWifiC2XferTre(UINT64 dma, UINT32 bytes, BOOL ieot)
{
    DaguWifiC2Tre el;

    el.ptr = dma;
    el.dword0 = bytes & 0xFFFFu;
    el.dword1 = (DAGU_WIFI_C2_MHI_TRE_TYPE_TRANSFER << 16) |
                (ieot ? (1u << DAGU_WIFI_C2_MHI_IEOT_SHIFT) : 0u);
    return el;
}

static inline UINT32 daguWifiC2TreType(const DaguWifiC2Tre *el)
{
    return (el != nullptr) ? ((el->dword1 >> 16) & 0xFFu) : 0xFFFFFFFFu;
}

static inline UINT32 daguWifiC2TreChid(const DaguWifiC2Tre *el)
{
    return (el != nullptr) ? ((el->dword1 >> 24) & 0xFFu) : 0xFFFFFFFFu;
}

static inline UINT32 daguWifiC2TreCode(const DaguWifiC2Tre *el)
{
    return (el != nullptr) ? ((el->dword0 >> 24) & 0xFFu) : 0xFFFFFFFFu;
}

// The same two bits mean "transfer length" in a TRE and "bytes this event completed" in an event;
// both are the low half of dword0, and naming both uses here is what keeps a caller from inventing a
// second shift.
static inline UINT32 daguWifiC2TreLen(const DaguWifiC2Tre *el)
{
    return (el != nullptr) ? (el->dword0 & 0xFFFFu) : 0u;
}

static inline BOOL daguWifiC2TreIeot(const DaguWifiC2Tre *el)
{
    return (el != nullptr) && ((el->dword1 & (1u << DAGU_WIFI_C2_MHI_IEOT_SHIFT)) != 0u);
}

// The one event a START_CHAN is allowed to be answered by: a command-completion event that points at
// the TRE just rung and carries CC_SUCCESS. Anything else -- including a completion for an older TRE,
// which happens when a previous command's event was never consumed -- is not the answer to *this* one.
static inline BOOL daguWifiC2CmdCompleteOk(const DaguWifiC2Tre *ev, UINT64 treDma)
{
    if (ev == nullptr) {
        return false;
    }
    return (daguWifiC2TreType(ev) == DAGU_WIFI_C2_MHI_PKT_CMD_COMPLETION) &&
           (ev->ptr == treDma) && (daguWifiC2TreCode(ev) == DAGU_WIFI_C2_MHI_EV_CC_SUCCESS);
}

static inline BOOL daguWifiC2XferEventOk(const DaguWifiC2Tre *ev, UINT32 chid)
{
    if (ev == nullptr) {
        return false;
    }
    return (daguWifiC2TreType(ev) == DAGU_WIFI_C2_MHI_PKT_TRANSFER) &&
           (daguWifiC2TreChid(ev) == (chid & 0xFFu));
}

// Ring write-pointer arithmetic: one 16-byte element per step, wrapping at the ring's end. A pointer
// that is not on the ring is refused rather than silently wrapped, because the caller would go on to
// write a TRE over whatever precedes the ring.
static inline BOOL daguWifiC2RingNext(UINT64 base, UINT64 bytes, UINT64 wp, UINT64 *out)
{
    // The pointer must be on the ring *and* on an element boundary: a pointer inside the ring but
    // misaligned would make the next write straddle two elements, which the endpoint reads as two TREs
    // and the host wrote as one.
    if ((out == nullptr) || (bytes < DAGU_WIFI_C2_TRE_BYTES) || ((wp < base) || (wp >= (base + bytes))) ||
        (((wp - base) % (UINT64)DAGU_WIFI_C2_TRE_BYTES) != 0u)) {
        return false;
    }
    const UINT64 next = wp + (UINT64)DAGU_WIFI_C2_TRE_BYTES;

    *out = (next >= (base + bytes)) ? base : next;
    return true;
}

// A DL completion event points at the ring element whose buffer the firmware filled; the index is
// what selects the buffer to read and re-queue. Bounds-checked on both ends: an event whose pointer is
// outside the ring or outside the buffer pool is dropped, not divided into a wrong index.
static inline BOOL daguWifiC2DlBufIndex(UINT64 bufDma, UINT64 base, UINT32 bufBytes, UINT32 bufs,
                                        UINT32 *outIndex)
{
    if ((outIndex == nullptr) || (bufBytes == 0u) || (bufs == 0u) || (bufDma < base)) {
        return false;
    }
    const UINT64 delta = bufDma - base;
    const UINT64 limit = (UINT64)bufBytes * (UINT64)bufs;

    if (delta >= limit) {
        return false;
    }
    *outIndex = (UINT32)(delta / (UINT64)bufBytes);
    return true;
}

// ---------------------------------------------------------------------------------------------
// 4. QRTR: the framing every QMI message rides in.
//
// Header v1 is 32 bytes and its field order is *not* the order a struct would suggest (the reference's
// own encoder writes confirm_rx at 16 and size at 20, and the destination after the size). Header v2 is
// 16 bytes plus an options area whose length is its fourth byte; the node/port fields are 16-bit and
// 0xFFFF stands for the broadcast node / control port. We *send* v1 (that is what the measured runs
// use) and *accept* both, because a peer that answers v2 would otherwise read as garbage rather than
// as "the endpoint speaks version 3".
#define DAGU_WIFI_C2_QRTR_VER_1           1u
#define DAGU_WIFI_C2_QRTR_VER_2           3u
#define DAGU_WIFI_C2_QRTR_HDR_V1_BYTES    32u
#define DAGU_WIFI_C2_QRTR_HDR_V2_BYTES    16u
#define DAGU_WIFI_C2_QRTR_CTRL_BYTES      20u  // sizeof(struct qrtr_ctrl_pkt): cmd + 4 dwords
#define DAGU_WIFI_C2_QRTR_LOCAL_NODE      1u
#define DAGU_WIFI_C2_QRTR_NODE_BCAST      ((UINT32)0xFFFFFFFFu)
#define DAGU_WIFI_C2_QRTR_PORT_CTRL       ((UINT32)0xFFFFFFFEu)
// The port the host's QMI client answers on. 0x4001 is inside qrtr's ephemeral range (>= 0x4000) and
// is the reference's choice (J716fWcnProbe.cpp:2521), so a transcript of either run names the same port.
#define DAGU_WIFI_C2_QRTR_CLIENT_PORT     ((UINT32)0x00004001u)

// Packet types -- see rule 2 in the file comment: the design note's "HELLO = 4" is a typo, HELLO is 2
// and NEW_SERVER is 4 in every transcription. DEL_PROC (13) is listed because a peer that is shutting
// down sends it and the record would otherwise call it an unknown packet.
#define DAGU_WIFI_C2_QRTR_TYPE_DATA       1u
#define DAGU_WIFI_C2_QRTR_TYPE_HELLO      2u
#define DAGU_WIFI_C2_QRTR_TYPE_BYE        3u
#define DAGU_WIFI_C2_QRTR_TYPE_NEW_SERVER 4u
#define DAGU_WIFI_C2_QRTR_TYPE_DEL_SERVER 5u
#define DAGU_WIFI_C2_QRTR_TYPE_DEL_CLIENT 6u
#define DAGU_WIFI_C2_QRTR_TYPE_RESUME_TX  7u
#define DAGU_WIFI_C2_QRTR_TYPE_EXIT       8u
#define DAGU_WIFI_C2_QRTR_TYPE_PING       9u
#define DAGU_WIFI_C2_QRTR_TYPE_NEW_LOOKUP 10u
#define DAGU_WIFI_C2_QRTR_TYPE_DEL_LOOKUP 11u
#define DAGU_WIFI_C2_QRTR_TYPE_DEL_PROC   13u

// WLFW_SERVICE_ID_V01 (wlan_firmware_service_v01.h:9): the service announcement that opens C-2.
#define DAGU_WIFI_C2_QRTR_WLFW_SERVICE    ((UINT32)0x00000045u)

// The v1 wire offsets, named once so the encoders, the decoders and the tests all point at the same
// numbers. `confirm_rx` before `size` and the destination after it is the whole trap.
#define DAGU_WIFI_C2_QRTR_OFF_VERSION      0u
#define DAGU_WIFI_C2_QRTR_OFF_TYPE         4u
#define DAGU_WIFI_C2_QRTR_OFF_SRC_NODE     8u
#define DAGU_WIFI_C2_QRTR_OFF_SRC_PORT     12u
#define DAGU_WIFI_C2_QRTR_OFF_CONFIRM_RX   16u
#define DAGU_WIFI_C2_QRTR_OFF_SIZE         20u
#define DAGU_WIFI_C2_QRTR_OFF_DST_NODE     24u
#define DAGU_WIFI_C2_QRTR_OFF_DST_PORT     28u

static inline UINT16 daguWifiC2GetLe16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static inline UINT32 daguWifiC2GetLe32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static inline UINT64 daguWifiC2GetLe64(const UINT8 *p)
{
    return (UINT64)daguWifiC2GetLe32(p) | ((UINT64)daguWifiC2GetLe32(p + 4u) << 32);
}

static inline VOID daguWifiC2PutLe16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static inline VOID daguWifiC2PutLe32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
    p[2] = (UINT8)((v >> 16) & 0xFFu);
    p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static inline VOID daguWifiC2PutLe64(UINT8 *p, UINT64 v)
{
    daguWifiC2PutLe32(p, (UINT32)(v & 0xFFFFFFFFu));
    daguWifiC2PutLe32(p + 4u, (UINT32)(v >> 32));
}

// A byte copy with no libc behind it: this header is compiled into the kernel TU, where <string.h> is
// not a thing the package wants to grow a dependency on.
static inline VOID daguWifiC2Copy(UINT8 *dst, const VOID *src, UINTN bytes)
{
    const UINT8 *from = (const UINT8 *)src;

    if ((dst == nullptr) || (from == nullptr)) {
        return;
    }
    for (UINTN i = 0u; i < bytes; i++) {
        dst[i] = from[i];
    }
}

static inline VOID daguWifiC2Zero(UINT8 *dst, UINTN bytes)
{
    if (dst == nullptr) {
        return;
    }
    for (UINTN i = 0u; i < bytes; i++) {
        dst[i] = 0u;
    }
}

typedef struct DaguWifiC2QrtrHeader {
    UINT32 version;    // 1 (v1) or 3 (v2)
    UINT32 type;       // DAGU_WIFI_C2_QRTR_TYPE_*
    UINT32 srcNode;
    UINT32 srcPort;
    UINT32 confirmRx;
    UINT32 size;       // payload bytes, *not* including the header or its padding
    UINT32 dstNode;
    UINT32 dstPort;
} DaguWifiC2QrtrHeader;

static_assert(sizeof(DaguWifiC2QrtrHeader) == DAGU_WIFI_C2_QRTR_HDR_V1_BYTES,
              "the record is eight dwords, the same count as the v1 header");

typedef struct DaguWifiC2QrtrServer {
    UINT32 service;   // 0x45 for WLFW
    UINT32 instance;
    UINT32 node;
    UINT32 port;
} DaguWifiC2QrtrServer;

static_assert(sizeof(DaguWifiC2QrtrServer) == ((UINT32)0x00000010u),
              "a NEW_SERVER announcement is four dwords");

// Encodes one v1 packet: 32-byte header, then the payload, then zero padding to a dword. Returns the
// total bytes written (header + padded payload) or 0 when it cannot fit; the caller sends exactly that
// many bytes, padding included, because the receiver's `size` field is what it trusts for the payload.
static inline UINTN daguWifiC2QrtrEncodeV1(UINT8 *out, UINTN cap, UINT32 type, UINT32 srcNode,
                                           UINT32 srcPort, UINT32 dstNode, UINT32 dstPort,
                                           UINT32 confirmRx, const VOID *payload,
                                           UINTN payloadBytes)
{
    if ((out == nullptr) || ((payloadBytes > 0u) && (payload == nullptr))) {
        return 0u;
    }
    if (payloadBytes > 0x00FFFFFFu) {
        return 0u;
    }
    const UINTN padded = (payloadBytes + 3u) & ~(UINTN)3u;

    if (padded < payloadBytes) {
        return 0u;
    }
    const UINTN total = (UINTN)DAGU_WIFI_C2_QRTR_HDR_V1_BYTES + padded;

    if ((total < padded) || (total > cap)) {
        return 0u;
    }
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_VERSION, DAGU_WIFI_C2_QRTR_VER_1);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_TYPE, type);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_SRC_NODE, srcNode);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_SRC_PORT, srcPort);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_CONFIRM_RX, confirmRx);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_SIZE, (UINT32)payloadBytes);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_DST_NODE, dstNode);
    daguWifiC2PutLe32(out + DAGU_WIFI_C2_QRTR_OFF_DST_PORT, dstPort);
    daguWifiC2Zero(out + DAGU_WIFI_C2_QRTR_HDR_V1_BYTES, total - DAGU_WIFI_C2_QRTR_HDR_V1_BYTES);
    if (payloadBytes > 0u) {
        daguWifiC2Copy(out + DAGU_WIFI_C2_QRTR_HDR_V1_BYTES, payload, payloadBytes);
    }
    return total;
}

// HELLO is a control packet whose payload is a 20-byte qrtr_ctrl_pkt: the command word (= the packet
// type) followed by four zero dwords. Sent to the broadcast node and the control port, answered from
// the control port, and the *reply* is what lets the endpoint announce its services.
static inline UINTN daguWifiC2QrtrEncodeHello(UINT8 *out, UINTN cap, UINT32 srcNode, UINT32 dstNode)
{
    UINT8 ctrl[DAGU_WIFI_C2_QRTR_CTRL_BYTES];

    if (out == nullptr) {
        return 0u;
    }
    daguWifiC2Zero(ctrl, sizeof(ctrl));
    daguWifiC2PutLe32(ctrl, DAGU_WIFI_C2_QRTR_TYPE_HELLO);
    return daguWifiC2QrtrEncodeV1(out, cap, DAGU_WIFI_C2_QRTR_TYPE_HELLO, srcNode,
                                  DAGU_WIFI_C2_QRTR_PORT_CTRL, dstNode, DAGU_WIFI_C2_QRTR_PORT_CTRL,
                                  0u, ctrl, sizeof(ctrl));
}

// Flow control: a data packet that arrived with confirm_rx set has to be confirmed with RESUME_TX from
// the port that received it, or the endpoint stops sending after its high-water mark.
static inline UINTN daguWifiC2QrtrEncodeResumeTx(UINT8 *out, UINTN cap, UINT32 srcNode, UINT32 srcPort,
                                                 UINT32 dstNode, UINT32 dstPort)
{
    UINT8 ctrl[DAGU_WIFI_C2_QRTR_CTRL_BYTES];

    if (out == nullptr) {
        return 0u;
    }
    daguWifiC2Zero(ctrl, sizeof(ctrl));
    daguWifiC2PutLe32(ctrl + 0u, DAGU_WIFI_C2_QRTR_TYPE_RESUME_TX);
    daguWifiC2PutLe32(ctrl + 4u, srcNode);
    daguWifiC2PutLe32(ctrl + 8u, srcPort);
    return daguWifiC2QrtrEncodeV1(out, cap, DAGU_WIFI_C2_QRTR_TYPE_RESUME_TX, srcNode, srcPort,
                                  dstNode, dstPort, 0u, ctrl, sizeof(ctrl));
}

// Carries one QMI message: the payload is the QMI header and its TLVs, verbatim.
static inline UINTN daguWifiC2QrtrEncodeData(UINT8 *out, UINTN cap, UINT32 srcNode, UINT32 srcPort,
                                             UINT32 dstNode, UINT32 dstPort, const VOID *qmi,
                                             UINTN qmiBytes)
{
    return daguWifiC2QrtrEncodeV1(out, cap, DAGU_WIFI_C2_QRTR_TYPE_DATA, srcNode, srcPort, dstNode,
                                  dstPort, 0u, qmi, qmiBytes);
}

// The version byte as a number, for the log: 1 and 3 are the two this driver knows, anything else is
// "the endpoint answered a protocol we do not speak" rather than "a corrupt packet".
static inline UINT32 daguWifiC2QrtrVersionOf(const UINT8 *pkt, UINTN bytes)
{
    if ((pkt == nullptr) || (bytes == 0u)) {
        return 0u;
    }
    if (bytes >= 4u) {
        const UINT32 dword = daguWifiC2GetLe32(pkt);

        if ((dword == DAGU_WIFI_C2_QRTR_VER_1) || (dword == DAGU_WIFI_C2_QRTR_VER_2)) {
            return dword;
        }
    }
    return (UINT32)pkt[0];
}

// Decodes either header shape. `*payload` points into the caller's buffer and `*payloadBytes` is the
// size the header claims (never the padded length), so the QMI decoder below sees exactly the message.
static inline BOOL daguWifiC2QrtrDecode(const UINT8 *pkt, UINTN bytes, DaguWifiC2QrtrHeader *hdr,
                                        const UINT8 **payload, UINTN *payloadBytes)
{
    if ((pkt == nullptr) || (hdr == nullptr) || (bytes < 4u)) {
        return false;
    }
    DaguWifiC2QrtrHeader h;
    UINTN headerBytes = 0u;

    if (daguWifiC2GetLe32(pkt) == DAGU_WIFI_C2_QRTR_VER_1) {
        if (bytes < DAGU_WIFI_C2_QRTR_HDR_V1_BYTES) {
            return false;
        }
        headerBytes = DAGU_WIFI_C2_QRTR_HDR_V1_BYTES;
        h.version = DAGU_WIFI_C2_QRTR_VER_1;
        h.type = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_TYPE);
        h.srcNode = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_SRC_NODE);
        h.srcPort = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_SRC_PORT);
        h.confirmRx = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_CONFIRM_RX);
        h.size = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_SIZE);
        h.dstNode = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_DST_NODE);
        h.dstPort = daguWifiC2GetLe32(pkt + DAGU_WIFI_C2_QRTR_OFF_DST_PORT);
    } else if ((pkt[0] == (UINT8)DAGU_WIFI_C2_QRTR_VER_2) &&
               (bytes >= DAGU_WIFI_C2_QRTR_HDR_V2_BYTES)) {
        // v2: version/type/flags/opt_len, then size, then four 16-bit ids. 0xFFFF in an id field is
        // the wire's way of saying "broadcast node" / "control port".
        const UINTN optBytes = (UINTN)pkt[3];
        const UINT32 srcNode = (UINT32)daguWifiC2GetLe16(pkt + 8u);
        const UINT32 srcPort = (UINT32)daguWifiC2GetLe16(pkt + 10u);
        const UINT32 dstNode = (UINT32)daguWifiC2GetLe16(pkt + 12u);
        const UINT32 dstPort = (UINT32)daguWifiC2GetLe16(pkt + 14u);

        headerBytes = (UINTN)DAGU_WIFI_C2_QRTR_HDR_V2_BYTES + optBytes;
        h.version = DAGU_WIFI_C2_QRTR_VER_2;
        h.type = (UINT32)pkt[1];
        h.confirmRx = (UINT32)(pkt[2] & 0x01u);
        h.size = daguWifiC2GetLe32(pkt + 4u);
        h.srcNode = (srcNode == 0xFFFFu) ? DAGU_WIFI_C2_QRTR_NODE_BCAST : srcNode;
        h.srcPort = (srcPort == 0xFFFFu) ? DAGU_WIFI_C2_QRTR_PORT_CTRL : srcPort;
        h.dstNode = (dstNode == 0xFFFFu) ? DAGU_WIFI_C2_QRTR_NODE_BCAST : dstNode;
        h.dstPort = (dstPort == 0xFFFFu) ? DAGU_WIFI_C2_QRTR_PORT_CTRL : dstPort;
    } else {
        return false;
    }
    if ((headerBytes > bytes) || ((UINTN)h.size > (bytes - headerBytes))) {
        return false;
    }
    *hdr = h;
    if (payload != nullptr) {
        *payload = pkt + headerBytes;
    }
    if (payloadBytes != nullptr) {
        *payloadBytes = (UINTN)h.size;
    }
    return true;
}

// The payload of a NEW_SERVER (or DEL_SERVER) announcement: qrtr_ctrl_pkt with cmd first, then
// {service, instance, node, port} -- four dwords, the same shape as the record.
static inline BOOL daguWifiC2QrtrParseNewServer(const UINT8 *payload, UINTN bytes,
                                                DaguWifiC2QrtrServer *out)
{
    if ((payload == nullptr) || (out == nullptr) || (bytes < DAGU_WIFI_C2_QRTR_CTRL_BYTES)) {
        return false;
    }
    if (daguWifiC2GetLe32(payload) != DAGU_WIFI_C2_QRTR_TYPE_NEW_SERVER) {
        return false;
    }
    out->service = daguWifiC2GetLe32(payload + 4u);
    out->instance = daguWifiC2GetLe32(payload + 8u);
    out->node = daguWifiC2GetLe32(payload + 12u);
    out->port = daguWifiC2GetLe32(payload + 16u);
    return true;
}

static inline BOOL daguWifiC2QrtrIsWlfw(const DaguWifiC2QrtrServer *srv)
{
    return (srv != nullptr) && (srv->service == DAGU_WIFI_C2_QRTR_WLFW_SERVICE);
}

// ---------------------------------------------------------------------------------------------
// 5. QMI WLFW: one seven-byte header, then TLVs.
//
// Wire: [cntl_flag:1][txn_id:2][msg_id:2][msg_len:2] then msg_len bytes of TLVs, each
// [tag:1][len:2][value:len]. Every tag below was read out of the generated IDL in this tree
// (refs/dagu/Xiaomi_Kernel_OpenSource/drivers/net/wireless/cnss_utils/wlan_firmware_service_v01.c),
// cross-checked against the measured j716f encoder, so the two transcriptions agree on every one:
//
//   IND_REGISTER_REQ 0x0020  fw_ready 0x10 / client_id 0x15 / request_mem 0x16 / fw_mem_ready 0x17
//                            fw_init_done 0x18 / cal_done 0x1B
//   HOST_CAP_REQ     0x0034  num_clients 0x10 / bdf_support 0x14 / m3_support 0x16
//                            m3_cache_support 0x17 / cal_done 0x1A / mem_cfg_mode 0x1C
//   REQUEST_MEM_IND  0x0035  0x01 = {u8 count, count x {size:4, type:4, cfg_len:1, cfg_len x 13}}
//   RESPOND_MEM_REQ  0x0036  0x01 = {u8 count, count x {addr:8, size:4, type:4, restore:1}}
//   CAP_REQ          0x0024  no TLVs
//   CAP_RESP         0x0024  0x02 result / 0x10 chip{id,family} / 0x11 board / 0x12 soc
//                            0x13 {fw_version:4, timestamp:qmi-string} / 0x14 build id / 0x15 num_macs
//   BDF_DOWNLOAD_REQ 0x0025  valid 0x01 / file_id 0x10 / total_size 0x11 / seg_id 0x12
//                            0x13 {len:2, data} / end 0x14 / bdf_type 0x15
//   M3_INFO_REQ      0x003C  addr 0x01 (u64) / size 0x02 (u32)
//   WLAN_MODE_REQ    0x0022  0x01 mode (4-byte enum; 0 = MISSION)
//
// A "qmi-string" is a one-byte length followed by that many bytes with no NUL -- the IDL's QMI_STRING.
// The reference's fw_build_id reader copies the length byte into the string as well; the decoder here
// follows the IDL instead, which changes one field of a log line and nothing else.
#define DAGU_WIFI_C2_QMI_HEADER_BYTES     ((UINT32)0x00000007u)
#define DAGU_WIFI_C2_QMI_TLV_HDR_BYTES    ((UINT32)0x00000003u)
#define DAGU_WIFI_C2_QMI_TYPE_REQ         0x00u
#define DAGU_WIFI_C2_QMI_TYPE_RESP        0x02u
#define DAGU_WIFI_C2_QMI_TYPE_IND         0x04u

#define DAGU_WIFI_C2_QMI_RESULT_TLV       0x02u  // {result:2, error:2}, the only TLV in every response
#define DAGU_WIFI_C2_QMI_RESULT_SUCCESS   0x0000u

#define DAGU_WIFI_C2_QMI_IND_REGISTER_REQ   ((UINT16)0x0020u)
#define DAGU_WIFI_C2_QMI_FW_READY_IND       ((UINT16)0x0021u)
#define DAGU_WIFI_C2_QMI_WLAN_MODE_REQ      ((UINT16)0x0022u)
#define DAGU_WIFI_C2_QMI_CAP_REQ            ((UINT16)0x0024u)
#define DAGU_WIFI_C2_QMI_BDF_DOWNLOAD_REQ   ((UINT16)0x0025u)
#define DAGU_WIFI_C2_QMI_HOST_CAP_REQ       ((UINT16)0x0034u)
#define DAGU_WIFI_C2_QMI_REQUEST_MEM_IND    ((UINT16)0x0035u)
#define DAGU_WIFI_C2_QMI_RESPOND_MEM_REQ    ((UINT16)0x0036u)
#define DAGU_WIFI_C2_QMI_FW_MEM_READY_IND   ((UINT16)0x0037u)
#define DAGU_WIFI_C2_QMI_FW_INIT_DONE_IND   ((UINT16)0x0038u)
#define DAGU_WIFI_C2_QMI_M3_INFO_REQ        ((UINT16)0x003Cu)

#define DAGU_WIFI_C2_QMI_WLFW_CLIENT_ID     ((UINT32)0x4B4E454Cu)  // "KNEL", the reference's id
#define DAGU_WIFI_C2_QMI_MEM_SEGS_MAX        16u   // what this driver's record can hold
#define DAGU_WIFI_C2_QMI_MEM_SEGS_WIRE_MAX   52u   // QMI_WLFW_MAX_NUM_MEM_SEG_V01
#define DAGU_WIFI_C2_QMI_MEM_SEG_WIRE_BYTES  ((UINT32)9u)   // size + type + cfg_len
#define DAGU_WIFI_C2_QMI_MEM_CFG_WIRE_BYTES  ((UINT32)13u)  // offset:8 + size:4 + secure:1
#define DAGU_WIFI_C2_QMI_MEM_RESP_WIRE_BYTES ((UINT32)17u)  // addr:8 + size:4 + type:4 + restore:1

// 6144 is QMI_WLFW_MAX_DATA_SIZE_V01, and it is also the largest chunk whose message still fits one
// 8 KiB IPCR buffer -- which is the constraint that matters, not the protocol's.
#define DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES    ((UINT32)6144u)
#define DAGU_WIFI_C2_QMI_BDF_TYPE_BIN        0u
#define DAGU_WIFI_C2_QMI_BDF_TYPE_ELF        1u
#define DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB      4u  // cnss_bdf_type: CNSS_BDF_REGDB = 4 (cnss2/main.h:285)
#define DAGU_WIFI_C2_QMI_BDF_TYPE_DUMMY      255u

// A REGDB is not an ELF; it starts with the regulatory database's magic. Sniffing it means the
// bdf_type field is derived from the bytes instead of from a filename, so a renamed file still loads.
#define DAGU_WIFI_C2_REGDB_MAGIC ((UINT32)0x52476442u)

#define DAGU_WIFI_C2_QMI_MODE_MISSION        0u  // QMI_WLFW_MISSION_V01
#define DAGU_WIFI_C2_QMI_MODE_OFF            4u  // QMI_WLFW_OFF_V01

// The largest single message C-2 builds: a full BDF chunk. It has to fit one IPCR buffer.
#define DAGU_WIFI_C2_QMI_BDF_MSG_BYTES \
    (DAGU_WIFI_C2_QMI_HEADER_BYTES + (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 1u) + \
     (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 4u) + (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 4u) + \
     (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 4u) + \
     (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 2u + DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES) + \
     (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 1u) + (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 1u))

static_assert(DAGU_WIFI_C2_QMI_BDF_MSG_BYTES == 6189u,
              "a 6144-byte BDF chunk plus its seven TLVs is 6189 bytes");
static_assert(DAGU_WIFI_C2_QMI_BDF_MSG_BYTES <= DAGU_WIFI_C2_IPCR_BUF_BYTES,
              "one BDF chunk message must fit one 8 KiB IPCR buffer");
static_assert((DAGU_WIFI_C2_QMI_HEADER_BYTES +
               (DAGU_WIFI_C2_QMI_TLV_HDR_BYTES + 1u + (DAGU_WIFI_C2_QMI_MEM_SEGS_MAX *
                                                       DAGU_WIFI_C2_QMI_MEM_RESP_WIRE_BYTES))) <=
                  DAGU_WIFI_C2_IPCR_BUF_BYTES,
              "a 16-segment RESPOND_MEM_REQ must fit one IPCR buffer too");

// The QMI message header, decoded. The record is eight bytes in memory because its 16-bit fields are
// 2-byte aligned; the wire is seven, which is what DAGU_WIFI_C2_QMI_HEADER_BYTES is for.
typedef struct DaguWifiC2QmiHeader {
    UINT8  cntlFlag;  // 0 request, 2 response, 4 indication
    UINT16 txnId;
    UINT16 msgId;
    UINT16 msgLen;    // TLV bytes that follow
} DaguWifiC2QmiHeader;

static_assert(sizeof(DaguWifiC2QmiHeader) == ((UINT32)0x00000008u),
              "the in-memory header is 8 bytes of padding over a 7-byte wire header");
static_assert(offsetof(DaguWifiC2QmiHeader, cntlFlag) == 0u, "cntl_flag first");
static_assert(offsetof(DaguWifiC2QmiHeader, txnId) == 2u, "then the transaction id");

// A REQUEST_MEM_IND segment as the host records it. The per-segment configuration array that follows
// each one on the wire is walked (its 13 bytes per entry are skipped) but never stored: C-2 answers the
// whole segment, and the configuration only tells the firmware how to carve it.
typedef struct DaguWifiC2MemRequest {
    UINT32 size;
    UINT32 type;
    UINT32 cfgCount;
} DaguWifiC2MemRequest;

static_assert(sizeof(DaguWifiC2MemRequest) == ((UINT32)0x0000000Cu),
              "a request segment is three dwords in the record (nine bytes on the wire)");

// One RESPOND_MEM_REQ segment: the address the firmware gets, and the host's own two views of it so a
// failure record can name all three without a second lookup.
typedef struct DaguWifiC2MemResponse {
    UINT64 dma;   // what goes on the wire
    UINT64 pa;    // the host physical address behind it
    UINT64 off;   // its arena offset
    UINT32 size;
    UINT32 type;
    UINT32 restore;
} DaguWifiC2MemResponse;

static_assert(sizeof(DaguWifiC2MemResponse) == ((UINT32)0x00000028u),
              "the record is 40 bytes; the wire is 17");

// CAP_RESP, decoded. `valid` means "the message answered result 0"; each `has*` says whether the
// firmware sent that optional TLV, because zero is a legal board id and "not sent" is not.
typedef struct DaguWifiC2CapInfo {
    BOOL   valid;
    BOOL   hasChip;
    BOOL   hasBoard;
    BOOL   hasSoc;
    BOOL   hasFwVer;
    BOOL   hasBuildId;
    BOOL   hasNumMacs;
    UINT32 chipId;
    UINT32 chipFamily;
    UINT32 boardId;
    UINT32 socId;
    UINT32 fwVersion;
    UINT32 numMacs;
    CHAR8  fwTimestamp[33];  // QMI_WLFW_MAX_TIMESTAMP_LEN_V01 + 1
    CHAR8  fwBuildId[129];   // QMI_WLFW_MAX_BUILD_ID_LEN_V01 + 1
} DaguWifiC2CapInfo;

static_assert(sizeof(DaguWifiC2CapInfo) == ((UINT32)0x000000C4u),
              "seven flags, six dwords, a 33-byte timestamp and a 129-byte build id");

// One BDF chunk, derived from the file length and the offset: the loop that sends them is this
// arithmetic repeated, so the offsets and the last-chunk shortness are one function and not a claim.
typedef struct DaguWifiC2BdfChunk {
    UINT32 off;
    UINT32 segId;
    UINT32 totalSize;
    UINT16 len;
    UINT8  bdfType;
    BOOL   isEnd;
} DaguWifiC2BdfChunk;

static_assert(sizeof(DaguWifiC2BdfChunk) == ((UINT32)0x00000010u),
              "one chunk record is 16 bytes");

static inline UINT32 daguWifiC2BdfChunkCount(UINT32 fileBytes)
{
    if (fileBytes == 0u) {
        return 0u;
    }
    return (fileBytes + DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES - 1u) / DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES;
}

// `remainingTotal` selects the *second* spelling of total_size: false is j716f's file length (the
// default, measured), true is cnss2's remaining length (the single-variable experiment).
// `off` must be chunk aligned; `segId` is derived from it and that is the only reason the requirement
// exists.
static inline BOOL daguWifiC2BdfChunkAt(UINT32 fileBytes, UINT32 off, UINT8 bdfType,
                                        BOOL remainingTotal, DaguWifiC2BdfChunk *out)
{
    if ((out == nullptr) || (fileBytes == 0u) || (off >= fileBytes)) {
        return false;
    }
    const UINT32 left = fileBytes - off;
    const UINT32 take = (left > DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES) ? DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES
                                                                  : left;

    out->off = off;
    out->segId = off / DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES;
    out->totalSize = remainingTotal ? left : fileBytes;
    out->len = (UINT16)take;
    out->bdfType = bdfType;
    out->isEnd = ((off + take) >= fileBytes);
    return true;
}

// ELF (0x7F 'E' 'L' 'F') vs REGDB (the regulatory magic) vs plain binary. The reference chose ELF vs BIN
// from the first two bytes (J716fWcnProbe.cpp:2839-2841); the regdb case is the third one the design
// adds, and it is a fourth byte pattern rather than a fourth code path.
static inline UINT8 daguWifiC2BdfTypeOf(const UINT8 *data, UINT32 bytes)
{
    if (data == nullptr) {
        return DAGU_WIFI_C2_QMI_BDF_TYPE_BIN;
    }
    if ((bytes >= 4u) && (data[0] == 0x7Fu) && (data[1] == 'E') && (data[2] == 'L') &&
        (data[3] == 'F')) {
        return DAGU_WIFI_C2_QMI_BDF_TYPE_ELF;
    }
    if ((bytes >= 4u) && (daguWifiC2GetLe32(data) == DAGU_WIFI_C2_REGDB_MAGIC)) {
        return DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB;
    }
    return DAGU_WIFI_C2_QMI_BDF_TYPE_BIN;
}

// --- TLV iteration ----------------------------------------------------------------------------
// Three outcomes, because "no more TLVs" and "a TLV that does not fit" are different bugs: the first
// ends a walk, the second means the message is truncated and the caller must not trust what it parsed.
#define DAGU_WIFI_C2_TLV_OK   0u
#define DAGU_WIFI_C2_TLV_END  1u
#define DAGU_WIFI_C2_TLV_BAD  2u

typedef struct DaguWifiC2Tlv {
    UINT8        tag;
    UINT16       len;
    const UINT8 *data;
} DaguWifiC2Tlv;

static_assert(sizeof(DaguWifiC2Tlv) == ((UINT32)0x00000010u),
              "a decoded TLV record is 16 bytes");

static inline UINT32 daguWifiC2TlvNext(const UINT8 *tlvs, UINTN tlvBytes, UINTN *cursor,
                                       DaguWifiC2Tlv *out)
{
    if ((tlvs == nullptr) || (cursor == nullptr) || (out == nullptr)) {
        return DAGU_WIFI_C2_TLV_BAD;
    }
    if (*cursor >= tlvBytes) {
        return DAGU_WIFI_C2_TLV_END;
    }
    if ((tlvBytes - *cursor) < DAGU_WIFI_C2_QMI_TLV_HDR_BYTES) {
        return DAGU_WIFI_C2_TLV_BAD;
    }
    const UINT8 tag = tlvs[*cursor];
    const UINT16 len = daguWifiC2GetLe16(tlvs + *cursor + 1u);
    const UINTN valueOff = *cursor + DAGU_WIFI_C2_QMI_TLV_HDR_BYTES;

    if ((UINTN)len > (tlvBytes - valueOff)) {
        return DAGU_WIFI_C2_TLV_BAD;
    }
    out->tag = tag;
    out->len = len;
    out->data = tlvs + valueOff;
    *cursor = valueOff + (UINTN)len;
    return DAGU_WIFI_C2_TLV_OK;
}

static inline BOOL daguWifiC2TlvFind(const UINT8 *tlvs, UINTN tlvBytes, UINT8 tag, DaguWifiC2Tlv *out)
{
    UINTN cursor = 0u;
    DaguWifiC2Tlv tlv;

    while (daguWifiC2TlvNext(tlvs, tlvBytes, &cursor, &tlv) == DAGU_WIFI_C2_TLV_OK) {
        if (tlv.tag == tag) {
            if (out != nullptr) {
                *out = tlv;
            }
            return true;
        }
    }
    return false;
}

// --- header ------------------------------------------------------------------------------------
static inline BOOL daguWifiC2QmiDecodeHeader(const UINT8 *buf, UINTN bytes, DaguWifiC2QmiHeader *hdr,
                                             const UINT8 **tlvs, UINTN *tlvBytes)
{
    if ((buf == nullptr) || (hdr == nullptr) || (bytes < DAGU_WIFI_C2_QMI_HEADER_BYTES)) {
        return false;
    }
    const UINT16 msgLen = daguWifiC2GetLe16(buf + 5u);

    if ((UINTN)msgLen > (bytes - DAGU_WIFI_C2_QMI_HEADER_BYTES)) {
        return false;
    }
    hdr->cntlFlag = buf[0];
    hdr->txnId = daguWifiC2GetLe16(buf + 1u);
    hdr->msgId = daguWifiC2GetLe16(buf + 3u);
    hdr->msgLen = msgLen;
    if (tlvs != nullptr) {
        *tlvs = buf + DAGU_WIFI_C2_QMI_HEADER_BYTES;
    }
    if (tlvBytes != nullptr) {
        *tlvBytes = (UINTN)msgLen;
    }
    return true;
}

// --- writer ------------------------------------------------------------------------------------
typedef struct DaguWifiC2QmiWriter {
    UINT8 *buf;
    UINTN  cap;
    UINTN  pos;
    BOOL   overflow;
} DaguWifiC2QmiWriter;

static_assert(sizeof(DaguWifiC2QmiWriter) == ((UINT32)0x00000020u),
              "the writer is a buffer, a capacity, a cursor and an overflow flag");

static inline VOID daguWifiC2QmiBegin(DaguWifiC2QmiWriter *w, UINT8 *buf, UINTN cap, UINT8 type,
                                      UINT16 txnId, UINT16 msgId)
{
    if (w == nullptr) {
        return;
    }
    w->buf = buf;
    w->cap = cap;
    w->pos = DAGU_WIFI_C2_QMI_HEADER_BYTES;
    w->overflow = (buf == nullptr) || (cap < DAGU_WIFI_C2_QMI_HEADER_BYTES);
    if (!w->overflow) {
        buf[0] = type;
        daguWifiC2PutLe16(buf + 1u, txnId);
        daguWifiC2PutLe16(buf + 3u, msgId);
        daguWifiC2PutLe16(buf + 5u, 0u);
    }
}

static inline VOID daguWifiC2QmiPutTlv(DaguWifiC2QmiWriter *w, UINT8 tag, const VOID *data, UINT16 len)
{
    if ((w == nullptr) || w->overflow || (w->pos > w->cap)) {
        if (w != nullptr) {
            w->overflow = true;
        }
        return;
    }
    if (((UINTN)len + DAGU_WIFI_C2_QMI_TLV_HDR_BYTES) > (w->cap - w->pos)) {
        w->overflow = true;
        return;
    }
    w->buf[w->pos++] = tag;
    daguWifiC2PutLe16(w->buf + w->pos, len);
    w->pos += 2u;
    if (len > 0u) {
        daguWifiC2Copy(w->buf + w->pos, data, (UINTN)len);
        w->pos += (UINTN)len;
    }
}

static inline VOID daguWifiC2QmiPutU8(DaguWifiC2QmiWriter *w, UINT8 tag, UINT8 value)
{
    daguWifiC2QmiPutTlv(w, tag, &value, 1u);
}

static inline VOID daguWifiC2QmiPutU32(DaguWifiC2QmiWriter *w, UINT8 tag, UINT32 value)
{
    UINT8 raw[4];

    daguWifiC2PutLe32(raw, value);
    daguWifiC2QmiPutTlv(w, tag, raw, sizeof(raw));
}

static inline VOID daguWifiC2QmiPutU64(DaguWifiC2QmiWriter *w, UINT8 tag, UINT64 value)
{
    UINT8 raw[8];

    daguWifiC2PutLe64(raw, value);
    daguWifiC2QmiPutTlv(w, tag, raw, sizeof(raw));
}

// Settles msg_len from what was written and returns the total length (0 on overflow).
static inline UINTN daguWifiC2QmiFinish(DaguWifiC2QmiWriter *w)
{
    if ((w == nullptr) || w->overflow || (w->pos < DAGU_WIFI_C2_QMI_HEADER_BYTES) ||
        ((w->pos - DAGU_WIFI_C2_QMI_HEADER_BYTES) > 0xFFFFu)) {
        return 0u;
    }
    daguWifiC2PutLe16(w->buf + 5u, (UINT16)(w->pos - DAGU_WIFI_C2_QMI_HEADER_BYTES));
    return w->pos;
}

// --- builders ----------------------------------------------------------------------------------
// Every request the host sends. Each returns the message length or 0 when the buffer is too small --
// never a truncated message, because a QMI request with a cut TLV is a firmware that waits forever.
static inline UINTN daguWifiC2QmiBuildIndRegisterReq(UINT8 *out, UINTN cap, UINT16 txnId)
{
    DaguWifiC2QmiWriter w;

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId,
                      DAGU_WIFI_C2_QMI_IND_REGISTER_REQ);
    daguWifiC2QmiPutU8(&w, 0x10u, 1u);                        // fw_ready_enable
    daguWifiC2QmiPutU32(&w, 0x15u, DAGU_WIFI_C2_QMI_WLFW_CLIENT_ID);
    daguWifiC2QmiPutU8(&w, 0x16u, 1u);                        // request_mem_enable
    daguWifiC2QmiPutU8(&w, 0x17u, 1u);                        // fw_mem_ready_enable
    daguWifiC2QmiPutU8(&w, 0x18u, 1u);                        // fw_init_done_enable
    daguWifiC2QmiPutU8(&w, 0x1Bu, 1u);                        // cal_done_enable
    return daguWifiC2QmiFinish(&w);
}

// `m3Support` must be "(m3.bin exists)" and it gates two TLVs, not one: a host that claims m3 support
// without a cache is asked to send the image twice on some firmware builds.
static inline UINTN daguWifiC2QmiBuildHostCapReq(UINT8 *out, UINTN cap, UINT16 txnId, BOOL m3Support)
{
    DaguWifiC2QmiWriter w;

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId,
                      DAGU_WIFI_C2_QMI_HOST_CAP_REQ);
    daguWifiC2QmiPutU32(&w, 0x10u, 1u);  // num_clients
    daguWifiC2QmiPutU8(&w, 0x14u, 1u);   // bdf_support
    if (m3Support) {
        daguWifiC2QmiPutU8(&w, 0x16u, 1u);  // m3_support
        daguWifiC2QmiPutU8(&w, 0x17u, 1u);  // m3_cache_support
    }
    daguWifiC2QmiPutU8(&w, 0x1Au, 0u);   // cal_done
    daguWifiC2QmiPutU8(&w, 0x1Cu, 0u);   // mem_cfg_mode
    return daguWifiC2QmiFinish(&w);
}

static inline BOOL daguWifiC2QmiParseResult(const UINT8 *tlvs, UINTN tlvBytes, UINT16 *outResult,
                                            UINT16 *outError)
{
    DaguWifiC2Tlv tlv;

    if ((tlvs == nullptr) || !daguWifiC2TlvFind(tlvs, tlvBytes, DAGU_WIFI_C2_QMI_RESULT_TLV, &tlv)) {
        return false;
    }
    if (tlv.len < 4u) {
        return false;
    }
    if (outResult != nullptr) {
        *outResult = daguWifiC2GetLe16(tlv.data);
    }
    if (outError != nullptr) {
        *outError = daguWifiC2GetLe16(tlv.data + 2u);
    }
    return true;
}

// Parses REQUEST_MEM_IND. `*outCount` is how many segments were stored (at most `maxSegs`) and
// `*outTruncated` says the wire announced more than the record could hold -- 16 is this driver's cap
// while the protocol's own is 52, so a firmware asking for 17 is a real message and not corrupt data.
static inline BOOL daguWifiC2QmiParseRequestMem(const UINT8 *tlvs, UINTN tlvBytes,
                                                DaguWifiC2MemRequest *segs, UINT32 maxSegs,
                                                UINT32 *outCount, BOOL *outTruncated)
{
    DaguWifiC2Tlv tlv;

    if (outCount != nullptr) {
        *outCount = 0u;
    }
    if (outTruncated != nullptr) {
        *outTruncated = false;
    }
    if ((tlvs == nullptr) || (segs == nullptr) || (maxSegs == 0u) ||
        !daguWifiC2TlvFind(tlvs, tlvBytes, 0x01u, &tlv)) {
        return false;
    }
    if (tlv.len < 1u) {
        return false;
    }
    const UINT8 count = tlv.data[0];
    UINTN pos = 1u;
    UINT32 stored = 0u;
    UINT32 parsed = 0u;

    for (UINT32 i = 0u; i < (UINT32)count; i++) {
        if ((pos + DAGU_WIFI_C2_QMI_MEM_SEG_WIRE_BYTES) > (UINTN)tlv.len) {
            return false;
        }
        const UINT32 size = daguWifiC2GetLe32(tlv.data + pos);
        const UINT32 type = daguWifiC2GetLe32(tlv.data + pos + 4u);
        const UINT8 cfgCount = tlv.data[pos + 8u];
        const UINTN cfgBytes = (UINTN)cfgCount * (UINTN)DAGU_WIFI_C2_QMI_MEM_CFG_WIRE_BYTES;

        pos += DAGU_WIFI_C2_QMI_MEM_SEG_WIRE_BYTES;
        if ((pos + cfgBytes) > (UINTN)tlv.len) {
            return false;
        }
        pos += cfgBytes;
        parsed++;
        if (stored < maxSegs) {
            segs[stored].size = size;
            segs[stored].type = type;
            segs[stored].cfgCount = (UINT32)cfgCount;
            stored++;
        }
    }
    if (outCount != nullptr) {
        *outCount = stored;
    }
    if (outTruncated != nullptr) {
        *outTruncated = (parsed > stored);
    }
    return true;
}

// One TLV (0x01) carrying a count and then 17 bytes per segment -- the layout the IDL's
// QMI_DATA_LEN + VAR_LEN_ARRAY combination produces, which is *not* one TLV per segment.
static inline UINTN daguWifiC2QmiBuildRespondMemReq(UINT8 *out, UINTN cap, UINT16 txnId,
                                                    const DaguWifiC2MemResponse *segs, UINT32 count)
{
    if ((segs == nullptr) || (count == 0u) || (count > DAGU_WIFI_C2_QMI_MEM_SEGS_WIRE_MAX)) {
        return 0u;
    }
    DaguWifiC2QmiWriter w;
    const UINT16 tlvLen = (UINT16)(1u + (count * DAGU_WIFI_C2_QMI_MEM_RESP_WIRE_BYTES));

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId,
                      DAGU_WIFI_C2_QMI_RESPOND_MEM_REQ);
    if (!w.overflow && (((UINTN)tlvLen + DAGU_WIFI_C2_QMI_TLV_HDR_BYTES) > (w.cap - w.pos))) {
        w.overflow = true;
    }
    if (w.overflow) {
        return 0u;
    }
    w.buf[w.pos++] = 0x01u;
    daguWifiC2PutLe16(w.buf + w.pos, tlvLen);
    w.pos += 2u;
    w.buf[w.pos++] = (UINT8)count;
    for (UINT32 i = 0u; i < count; i++) {
        daguWifiC2PutLe64(w.buf + w.pos, segs[i].dma);
        w.pos += 8u;
        daguWifiC2PutLe32(w.buf + w.pos, segs[i].size);
        w.pos += 4u;
        daguWifiC2PutLe32(w.buf + w.pos, segs[i].type);
        w.pos += 4u;
        w.buf[w.pos++] = (UINT8)(segs[i].restore & 0xFFu);
    }
    return daguWifiC2QmiFinish(&w);
}

static inline UINTN daguWifiC2QmiBuildCapReq(UINT8 *out, UINTN cap, UINT16 txnId)
{
    DaguWifiC2QmiWriter w;

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId, DAGU_WIFI_C2_QMI_CAP_REQ);
    return daguWifiC2QmiFinish(&w);
}

// CAP_RESP: the numbers the design's step 9 records. The fw_version is the one field with an expected
// value on this board (0x1016846E, the same one the Android dmesg shows), and it is *not* a gate here --
// the gate is FW_INIT_DONE -- so a firmware that answers a different version is recorded, not refused.
#define DAGU_WIFI_C2_FW_VERSION_EXPECTED ((UINT32)0x1016846Eu)

static inline BOOL daguWifiC2QmiParseCapResp(const UINT8 *tlvs, UINTN tlvBytes,
                                             DaguWifiC2CapInfo *out)
{
    if ((tlvs == nullptr) || (out == nullptr)) {
        return false;
    }
    daguWifiC2Zero((UINT8 *)out, sizeof(*out));
    out->valid = false;
    out->hasChip = false;
    out->hasBoard = false;
    out->hasSoc = false;
    out->hasFwVer = false;
    out->hasBuildId = false;
    out->hasNumMacs = false;

    UINT16 result = 0xFFFFu;
    UINT16 error = 0xFFFFu;

    if (!daguWifiC2QmiParseResult(tlvs, tlvBytes, &result, &error)) {
        return false;
    }
    if (result != DAGU_WIFI_C2_QMI_RESULT_SUCCESS) {
        return false;
    }
    UINTN cursor = 0u;
    DaguWifiC2Tlv tlv;
    // A walk that ends on a malformed TLV is a truncated answer, not a short one: the fields parsed so
    // far are real but incomplete, and "fw_version present, board_id silently missing" is exactly the
    // record C-2 must not hand to the gate as a pass.
    UINT32 tlvStatus = DAGU_WIFI_C2_TLV_BAD;

    while ((tlvStatus = daguWifiC2TlvNext(tlvs, tlvBytes, &cursor, &tlv)) == DAGU_WIFI_C2_TLV_OK) {
        switch (tlv.tag) {
        case 0x10u:  // chip_info { chip_id, chip_family }
            if (tlv.len >= 8u) {
                out->hasChip = true;
                out->chipId = daguWifiC2GetLe32(tlv.data);
                out->chipFamily = daguWifiC2GetLe32(tlv.data + 4u);
            }
            break;
        case 0x11u:  // board_info { board_id }
            if (tlv.len >= 4u) {
                out->hasBoard = true;
                out->boardId = daguWifiC2GetLe32(tlv.data);
            }
            break;
        case 0x12u:  // soc_info { soc_id }
            if (tlv.len >= 4u) {
                out->hasSoc = true;
                out->socId = daguWifiC2GetLe32(tlv.data);
            }
            break;
        case 0x13u:  // fw_version_info { fw_version, qmi-string timestamp }
            if (tlv.len >= 5u) {
                UINTN slen = (UINTN)tlv.data[4];

                out->hasFwVer = true;
                out->fwVersion = daguWifiC2GetLe32(tlv.data);
                if (slen > ((UINTN)tlv.len - 5u)) {
                    slen = (UINTN)tlv.len - 5u;
                }
                if (slen > (sizeof(out->fwTimestamp) - 1u)) {
                    slen = sizeof(out->fwTimestamp) - 1u;
                }
                daguWifiC2Copy((UINT8 *)out->fwTimestamp, tlv.data + 5u, slen);
                out->fwTimestamp[slen] = '\0';
            }
            break;
        case 0x14u:  // fw_build_id: a qmi-string on the wire, raw bytes on the reference's table
            if (tlv.len >= 1u) {
                // The IDL declares this member `char[]`, so qmi_encdec writes a 1-byte length prefix the
                // same way it does for 0x13's timestamp, and the firmware this board runs does exactly
                // that. J716fMhiQrtr.c:245-249 reads the same TLV without the prefix -- its 0x13 and
                // 0x14 handlers disagree with each other -- so a build id can arrive either way and the
                // record is not allowed to silently disagree with the firmware. Take the prefixed form
                // when the first byte is a length that describes the rest of the TLV, the raw form
                // otherwise, and keep this a diagnostic field either way: it is never a gate.
                const UINTN body = (UINTN)tlv.len;
                const UINTN prefixed = (UINTN)tlv.data[0];
                UINTN slen = 0u;
                const UINT8 *text = nullptr;

                if ((prefixed > 0u) && (prefixed == (body - 1u))) {
                    slen = prefixed;
                    text = tlv.data + 1u;
                } else {
                    slen = body;
                    text = tlv.data;
                }
                out->hasBuildId = true;
                if (slen > (sizeof(out->fwBuildId) - 1u)) {
                    slen = sizeof(out->fwBuildId) - 1u;
                }
                daguWifiC2Copy((UINT8 *)out->fwBuildId, text, slen);
                out->fwBuildId[slen] = '\0';
            }
            break;
        case 0x15u:  // num_macs
            if (tlv.len >= 1u) {
                out->hasNumMacs = true;
                out->numMacs = (UINT32)tlv.data[0];
            }
            break;
        default:
            break;
        }
    }
    if (tlvStatus == DAGU_WIFI_C2_TLV_BAD) {
        return false;
    }
    out->valid = true;
    return true;
}

static inline BOOL daguWifiC2CapFwVersionIsBoard(const DaguWifiC2CapInfo *cap)
{
    return (cap != nullptr) && cap->hasFwVer &&
           (cap->fwVersion == DAGU_WIFI_C2_FW_VERSION_EXPECTED);
}

// BDF_DOWNLOAD_REQ. `fileId` is the one field the two reference stacks disagree about: j716f sends 0
// (measured, ELF), cnss2 sends the board id from CAP_RESP (cnss2/qmi.c:747, the REGDB path). Keeping it
// an argument means the difference is one number in the record instead of a code path.
static inline UINTN daguWifiC2QmiBuildBdfDownloadReq(UINT8 *out, UINTN cap, UINT16 txnId,
                                                     UINT32 fileId, UINT32 segId, UINT32 totalSize,
                                                     const UINT8 *chunk, UINT16 chunkBytes,
                                                     BOOL isEnd, UINT8 bdfType)
{
    if ((chunkBytes > DAGU_WIFI_C2_QMI_BDF_CHUNK_BYTES) || ((chunkBytes > 0u) && (chunk == nullptr))) {
        return 0u;
    }
    DaguWifiC2QmiWriter w;

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId,
                      DAGU_WIFI_C2_QMI_BDF_DOWNLOAD_REQ);
    daguWifiC2QmiPutU8(&w, 0x01u, 1u);           // valid
    daguWifiC2QmiPutU32(&w, 0x10u, fileId);
    daguWifiC2QmiPutU32(&w, 0x11u, totalSize);
    daguWifiC2QmiPutU32(&w, 0x12u, segId);
    // 0x13 is DATA_LEN + VAR_LEN_ARRAY: a 16-bit length inside the TLV, then the bytes.
    const UINT16 dataLen = (UINT16)(2u + chunkBytes);

    if (!w.overflow && (((UINTN)dataLen + DAGU_WIFI_C2_QMI_TLV_HDR_BYTES) > (w.cap - w.pos))) {
        w.overflow = true;
    }
    if (w.overflow) {
        return 0u;
    }
    w.buf[w.pos++] = 0x13u;
    daguWifiC2PutLe16(w.buf + w.pos, dataLen);
    w.pos += 2u;
    daguWifiC2PutLe16(w.buf + w.pos, chunkBytes);
    w.pos += 2u;
    if (chunkBytes > 0u) {
        daguWifiC2Copy(w.buf + w.pos, chunk, (UINTN)chunkBytes);
        w.pos += (UINTN)chunkBytes;
    }
    daguWifiC2QmiPutU8(&w, 0x14u, isEnd ? 1u : 0u);
    daguWifiC2QmiPutU8(&w, 0x15u, bdfType);
    return daguWifiC2QmiFinish(&w);
}

static inline UINTN daguWifiC2QmiBuildM3InfoReq(UINT8 *out, UINTN cap, UINT16 txnId, UINT64 m3Dma,
                                                UINT32 m3Bytes)
{
    DaguWifiC2QmiWriter w;

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId,
                      DAGU_WIFI_C2_QMI_M3_INFO_REQ);
    daguWifiC2QmiPutU64(&w, 0x01u, m3Dma);
    daguWifiC2QmiPutU32(&w, 0x02u, m3Bytes);
    return daguWifiC2QmiFinish(&w);
}

// WLAN_MODE_REQ: mode is a 4-byte enum on the wire (QMI_SIGNED_4_BYTE_ENUM), not a byte, and MISSION is
// 0 -- which is why the design's "mode=0 MISSION" and the TLV's four bytes are both checked.
static inline UINTN daguWifiC2QmiBuildWlanModeReq(UINT8 *out, UINTN cap, UINT16 txnId, UINT32 mode)
{
    DaguWifiC2QmiWriter w;

    daguWifiC2QmiBegin(&w, out, cap, DAGU_WIFI_C2_QMI_TYPE_REQ, txnId,
                      DAGU_WIFI_C2_QMI_WLAN_MODE_REQ);
    daguWifiC2QmiPutU32(&w, 0x01u, mode);
    return daguWifiC2QmiFinish(&w);
}

// ---------------------------------------------------------------------------------------------
// 6. The fourteen steps, as numbers a record can carry.
//
// The stage is the step that was running when the phase stopped, so `c2stg=7` with `c2err=-86` says
// "the firmware asked for memory and the allocator could not answer" without a second field.
#define DAGU_WIFI_C2_STEP_IDLE        0u
#define DAGU_WIFI_C2_STEP_START_CHANS 1u   // #1  MHI START_CHAN on Ch20 and Ch21
#define DAGU_WIFI_C2_STEP_HELLO       2u   // #2  QRTR HELLO out, the reply answered
#define DAGU_WIFI_C2_STEP_SERVER      3u   // #3  NEW_SERVER 0x45 -> node/port
#define DAGU_WIFI_C2_STEP_IND_REG     4u   // #4  IND_REGISTER_REQ
#define DAGU_WIFI_C2_STEP_HOST_CAP    5u   // #5  HOST_CAP_REQ
#define DAGU_WIFI_C2_STEP_REQ_MEM     6u   // #6  REQUEST_MEM_IND parsed
#define DAGU_WIFI_C2_STEP_RESP_MEM    7u   // #7  RESPOND_MEM_REQ sent
#define DAGU_WIFI_C2_STEP_MEM_READY   8u   // #8  FW_MEM_READY_IND
#define DAGU_WIFI_C2_STEP_CAP         9u   // #9  CAP_REQ / CAP_RESP
#define DAGU_WIFI_C2_STEP_REGDB       10u  // #10 REGDB chunks
#define DAGU_WIFI_C2_STEP_BDF         11u  // #11 ELF BDF chunks
#define DAGU_WIFI_C2_STEP_M3          12u  // #12 M3_INFO_REQ
#define DAGU_WIFI_C2_STEP_FW_INIT     13u  // #13 FW_INIT_DONE_IND
#define DAGU_WIFI_C2_STEP_MISSION     14u  // #14 WLAN_MODE_REQ (mission)
#define DAGU_WIFI_C2_STEP_DONE        15u

static inline const CHAR8 *daguWifiC2StepName(UINT32 step)
{
    switch (step) {
    case DAGU_WIFI_C2_STEP_IDLE:        return "idle";
    case DAGU_WIFI_C2_STEP_START_CHANS: return "start_chan";
    case DAGU_WIFI_C2_STEP_HELLO:       return "hello";
    case DAGU_WIFI_C2_STEP_SERVER:      return "new_server";
    case DAGU_WIFI_C2_STEP_IND_REG:     return "ind_register";
    case DAGU_WIFI_C2_STEP_HOST_CAP:    return "host_cap";
    case DAGU_WIFI_C2_STEP_REQ_MEM:     return "request_mem";
    case DAGU_WIFI_C2_STEP_RESP_MEM:    return "respond_mem";
    case DAGU_WIFI_C2_STEP_MEM_READY:   return "mem_ready";
    case DAGU_WIFI_C2_STEP_CAP:         return "cap";
    case DAGU_WIFI_C2_STEP_REGDB:       return "regdb";
    case DAGU_WIFI_C2_STEP_BDF:         return "bdf";
    case DAGU_WIFI_C2_STEP_M3:          return "m3";
    case DAGU_WIFI_C2_STEP_FW_INIT:     return "fw_init";
    case DAGU_WIFI_C2_STEP_MISSION:     return "mission";
    case DAGU_WIFI_C2_STEP_DONE:        return "done";
    default:                            return "?";
    }
}

// C-2's own error range, clear of Phase B's and Phase C-1's (-60..-70).
#define DAGU_WIFI_C2_ERR_NONE      (0)
#define DAGU_WIFI_C2_ERR_ARG       (-80)  // no record, or no HAL
#define DAGU_WIFI_C2_ERR_GATE      (-81)  // C-1 did not end at AMSS with cerr=0
#define DAGU_WIFI_C2_ERR_ARENA     (-82)  // the arena is smaller than 32 MiB, or not the v2 shape
#define DAGU_WIFI_C2_ERR_MHI       (-83)  // START_CHAN never completed with CC_SUCCESS
#define DAGU_WIFI_C2_ERR_QRTR      (-84)  // no HELLO answer, or no NEW_SERVER for service 0x45
#define DAGU_WIFI_C2_ERR_QMI       (-85)  // a request went unanswered, or answered result != 0
#define DAGU_WIFI_C2_ERR_MEM       (-86)  // REQUEST_MEM_IND could not be satisfied by the heap
#define DAGU_WIFI_C2_ERR_CAP       (-87)  // CAP_RESP was missing or malformed
#define DAGU_WIFI_C2_ERR_BDF       (-88)  // a BDF chunk was refused
#define DAGU_WIFI_C2_ERR_M3        (-89)  // M3_INFO_REQ was refused, or m3.bin is larger than 1 MiB
#define DAGU_WIFI_C2_ERR_TIMEOUT   (-90)  // the phase ran out of its 15 s budget

// ---------------------------------------------------------------------------------------------
// 7. The record and its single line.
//
// Field names follow the design note's ("c2stg", "c2err", the qrtr pair, the segment list, fwVer,
// chipFamily, boardId, socId, numMacs, the chunk counts, m3Done, fwInitDone, missionAck, ms) so a line
// from this driver and a line from the design can be compared field by field.
typedef struct DaguWifiC2Result {
    UINT32 stage;        // DAGU_WIFI_C2_STEP_*
    INT32  error;        // DAGU_WIFI_C2_ERR_*
    BOOL   attempted;
    BOOL   arenaOk;      // the arena is the v2 shape and big enough
    BOOL   heapOk;       // the Q6 heap was initialised
    UINT32 arenaSegs;    // Phase B's shape: 1 (contiguous) or the unit count
    UINT32 arenaSegBytes;
    UINT32 cmd20;        // START_CHAN(18) completion code for Ch20 (1 = CC_SUCCESS, 0xFF = no answer)
    UINT32 cmd21;
    UINT32 qrtrNode;     // the WLFW server's node ...
    UINT32 qrtrPort;     // ... and port: both non-zero means step 3 happened
    UINT32 qrtrInstance;
    UINT32 qrtrHello;    // 1 once the endpoint's HELLO was answered (step 2)
    // The two counters are the reference's own pair (J716fWcnProbe.cpp:2861,2709) and they are *packet*
    // counts, not message counts: every element taken off Ch21 bumps `qrtrRx` before it is decoded, and
    // every packet handed to the UL channel (HELLO, HELLO reply, QMI, RESUME_TX) bumps `qrtrTx`. That
    // distinction is what a stall diagnosis turns on: `qmiRx` counts only what decoded as QMI, so a run
    // with rx=5 and qmiRx=5 says "five QMI messages and nothing else arrived", while a `qrtrRx` that
    // runs ahead of `qmiRx + 2` is a firmware sending traffic this driver does not decode.
    UINT32 qrtrRx;       // every QRTR packet received on Ch21 (the reference's wifiQmiQrtrRx)
    UINT32 qrtrTx;       // every QRTR packet sent on Ch20 (the reference's wifiQmiQrtrTx)
    UINT32 qmiRx;        // ... of which this many decoded as a QMI message
    UINT32 qmiTx;        // ... of which this many were QMI messages (HELLO/RESUME_TX excluded)
    // Flow control: `confirmRx` counts the DATA packets that arrived with the header's confirm_rx set --
    // each one *must* be answered with a RESUME_TX or the endpoint's TX credit is spent for good -- and
    // `resumeTx` counts the RESUME_TX actually put on the wire. confirmRx > resumeTx is a stall in the
    // making, and it is the one failure a plain timeout cannot tell from a dead firmware.
    UINT32 confirmRx;
    UINT32 resumeTx;
    UINT16 respMsg;      // msg_id of the last response/indication decoded (0 = none)
    UINT32 memZeroed;    // bytes of Q6 DDR/CALDB zeroed and cleaned at hand-out (step 7)
    UINT32 memSegCount;  // segments the firmware asked for
    UINT64 memTotalBytes;
    DaguWifiC2MemResponse memSegs[DAGU_WIFI_C2_QMI_MEM_SEGS_MAX];
    BOOL   capOk;
    BOOL   fwMemReady;   // FW_MEM_READY_IND (step 8)
    BOOL   fwReady;      // FW_READY_IND 0x0021 -- not a C-2 gate, but the firmware sends it
    BOOL   fwInitDone;   // FW_INIT_DONE_IND (step 13): the C-2 criterion
    BOOL   missionAck;   // WLAN_MODE_REQ's result was 0 (step 14): the design's bonus
    UINT32 fwVer;
    UINT32 chipId;
    UINT32 chipFamily;
    UINT32 boardId;
    UINT32 socId;
    UINT32 numMacs;
    CHAR8  fwBuild[129];
    UINT32 regdbChunks;
    UINT32 bdfChunks;
    UINT32 bdfErr;       // (result << 16) | error from the first refused chunk, 0 if none
    BOOL   m3Done;
    UINT32 m3Err;
    UINT32 missionErr;
    UINT32 ms;           // elapsed milliseconds, from the HAL's own 5 ms tick
} DaguWifiC2Result;

// The record is a POD a kernel global can hold in .bss: fixed-size members only, no pointer, no
// constructor, and one destructor-free layout that the host test can also memcmp after a reset.
static_assert((sizeof(DaguWifiC2Result) % 8u) == 0u,
              "the record stays 64-bit aligned so it can live in .bss");
static_assert(sizeof(DaguWifiC2Result) < 2048u, "the record stays a record, not a transcript");

static inline VOID daguWifiC2ResultReset(DaguWifiC2Result *out)
{
    if (out == nullptr) {
        return;
    }
    out->stage = DAGU_WIFI_C2_STEP_IDLE;
    out->error = DAGU_WIFI_C2_ERR_NONE;
    out->attempted = false;
    out->arenaOk = false;
    out->heapOk = false;
    out->arenaSegs = 0u;
    out->arenaSegBytes = 0u;
    out->cmd20 = 0u;
    out->cmd21 = 0u;
    out->qrtrNode = 0u;
    out->qrtrPort = 0u;
    out->qrtrInstance = 0u;
    out->qrtrHello = 0u;
    out->qrtrRx = 0u;
    out->qrtrTx = 0u;
    out->qmiRx = 0u;
    out->qmiTx = 0u;
    out->confirmRx = 0u;
    out->resumeTx = 0u;
    out->respMsg = 0u;
    out->memZeroed = 0u;
    out->memSegCount = 0u;
    out->memTotalBytes = 0u;
    for (UINT32 i = 0u; i < DAGU_WIFI_C2_QMI_MEM_SEGS_MAX; i++) {
        out->memSegs[i].dma = 0u;
        out->memSegs[i].pa = 0u;
        out->memSegs[i].off = 0u;
        out->memSegs[i].size = 0u;
        out->memSegs[i].type = 0u;
        out->memSegs[i].restore = 0u;
    }
    out->capOk = false;
    out->fwMemReady = false;
    out->fwReady = false;
    out->fwInitDone = false;
    out->missionAck = false;
    out->fwVer = 0u;
    out->chipId = 0u;
    out->chipFamily = 0u;
    out->boardId = 0u;
    out->socId = 0u;
    out->numMacs = 0u;
    daguWifiC2Zero((UINT8 *)out->fwBuild, sizeof(out->fwBuild));
    out->regdbChunks = 0u;
    out->bdfChunks = 0u;
    out->bdfErr = 0u;
    out->m3Done = false;
    out->m3Err = 0u;
    out->missionErr = 0u;
    out->ms = 0u;
}

// The one judgement that matters: FW_INIT_DONE with no error. The mission-mode ack is deliberately not
// part of it -- j716f never sent it and the firmware reached AMSS anyway, so it is the design's "bonus"
// and becomes required only if C-3 drives WMI from this driver.
static inline BOOL daguWifiC2Succeeded(const DaguWifiC2Result *r)
{
    return (r != nullptr) && (r->error == DAGU_WIFI_C2_ERR_NONE) && r->fwInitDone;
}
// The line is ~250 bytes worst case. The console buffer that will carry it lives in DaguWifiPhaseB.h;
// the check is conditional so this header still compiles on its own, and fires in every TU that also
// includes Phase B/C -- which is every TU that can reach the console.
#define DAGU_WIFI_C2_LINE_MAX 384u
#if defined(DAGU_WIFI_STATUS_CONSOLE_MAX) && (DAGU_WIFI_C2_LINE_MAX > DAGU_WIFI_STATUS_CONSOLE_MAX)
#error "the wifi.status buffer must fit the Phase C-2 record too"
#endif

// One line, fixed order:
//
//   c2stg=<n> c2err=<n> arena=<units>x<KiB>K qrtr=<node>:<port> hello=<n> rx=<n> tx=<n>
//   qrx=<n> qtx=<n> cres=<n>/<n> rmsg=0x<a> mem=<count>/<bytes>B mz=<bytes> cap=<n>
//   fw=0x<a> chip=0x<a>/0x<a> board=0x<a> soc=0x<a> macs=<n> rgdb=<n> bdf=<n> berr=0x<a>
//   m3=<n> init=<n> mode=<n> ms=<n>
//
// `rx`/`tx` are the *QMI message* counts and `qrx`/`qtx` the *QRTR packet* counts, and both pairs are
// printed because that is the difference between the two stalls that look identical on the console:
// a firmware that answered five QMI messages and then went quiet (rx=qrx-2) is not the same fault as a
// firmware this driver keeps decoding nothing from (qrx much greater than rx). `cres=<confirm>/<resume>`
// is the flow-control pair -- unequal means the endpoint asked for a RESUME_TX this driver never sent,
// which is a TX-credit stall, not a timeout -- and `rmsg` is the msg_id the firmware last answered with,
// so a failure line names the last thing it said instead of only the request that went unanswered.
//
// `init=1` is the phase's success criterion and `mode=1` is the mission ack; printing them as two
// numbers rather than one boolean is what keeps "FW_INIT_DONE without a mission ack" (j716f's own
// outcome) from reading as a failure.
static inline VOID daguWifiFormatPhaseC2Result(const DaguWifiC2Result *r, CHAR8 *buf, UINTN cap)
{
    DaguWifiText t;

    daguWifiTextReset(&t, buf, cap);
    if (r == nullptr) {
        return;
    }
    daguWifiTextAppend(&t, "c2stg=");
    daguWifiTextAppendUint(&t, r->stage, 1u);
    daguWifiTextAppend(&t, " c2err=");
    daguWifiTextAppendInt(&t, r->error);
    daguWifiTextAppend(&t, " arena=");
    daguWifiTextAppendUint(&t, r->arenaSegs, 1u);
    daguWifiTextAppendChar(&t, 'x');
    daguWifiTextAppendUint(&t, r->arenaSegBytes >> 10, 1u);
    daguWifiTextAppend(&t, "K qrtr=");
    daguWifiTextAppendUint(&t, r->qrtrNode, 1u);
    daguWifiTextAppendChar(&t, ':');
    daguWifiTextAppendUint(&t, r->qrtrPort, 1u);
    daguWifiTextAppend(&t, " hello=");
    daguWifiTextAppendUint(&t, r->qrtrHello, 1u);
    daguWifiTextAppend(&t, " rx=");
    daguWifiTextAppendUint(&t, r->qmiRx, 1u);
    daguWifiTextAppend(&t, " tx=");
    daguWifiTextAppendUint(&t, r->qmiTx, 1u);
    daguWifiTextAppend(&t, " qrx=");
    daguWifiTextAppendUint(&t, r->qrtrRx, 1u);
    daguWifiTextAppend(&t, " qtx=");
    daguWifiTextAppendUint(&t, r->qrtrTx, 1u);
    daguWifiTextAppend(&t, " cres=");
    daguWifiTextAppendUint(&t, r->confirmRx, 1u);
    daguWifiTextAppendChar(&t, '/');
    daguWifiTextAppendUint(&t, r->resumeTx, 1u);
    daguWifiTextAppend(&t, " rmsg=0x");
    daguWifiTextAppendHex(&t, r->respMsg, 4u);
    daguWifiTextAppend(&t, " mem=");
    daguWifiTextAppendUint(&t, r->memSegCount, 1u);
    daguWifiTextAppendChar(&t, '/');
    daguWifiTextAppendUint(&t, (UINT32)r->memTotalBytes, 1u);
    daguWifiTextAppend(&t, "B mz=");
    daguWifiTextAppendUint(&t, r->memZeroed, 1u);
    daguWifiTextAppend(&t, " cap=");
    daguWifiTextAppendUint(&t, r->capOk ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " fw=0x");
    daguWifiTextAppendHex(&t, r->fwVer, 8u);
    daguWifiTextAppend(&t, " chip=0x");
    daguWifiTextAppendHex(&t, r->chipId, 1u);
    daguWifiTextAppendChar(&t, '/');
    daguWifiTextAppend(&t, "0x");
    daguWifiTextAppendHex(&t, r->chipFamily, 1u);
    daguWifiTextAppend(&t, " board=0x");
    daguWifiTextAppendHex(&t, r->boardId, 1u);
    daguWifiTextAppend(&t, " soc=0x");
    daguWifiTextAppendHex(&t, r->socId, 1u);
    daguWifiTextAppend(&t, " macs=");
    daguWifiTextAppendUint(&t, r->numMacs, 1u);
    daguWifiTextAppend(&t, " rgdb=");
    daguWifiTextAppendUint(&t, r->regdbChunks, 1u);
    daguWifiTextAppend(&t, " bdf=");
    daguWifiTextAppendUint(&t, r->bdfChunks, 1u);
    daguWifiTextAppend(&t, " berr=0x");
    daguWifiTextAppendHex(&t, r->bdfErr, 1u);
    daguWifiTextAppend(&t, " m3=");
    daguWifiTextAppendUint(&t, r->m3Done ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " init=");
    daguWifiTextAppendUint(&t, r->fwInitDone ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " mode=");
    daguWifiTextAppendUint(&t, r->missionAck ? 1u : 0u, 1u);
    daguWifiTextAppend(&t, " ms=");
    daguWifiTextAppendUint(&t, r->ms, 1u);
}

// ---------------------------------------------------------------------------------------------
// 8. The sequence half (DaguWifiPhaseC2.cpp).
//
// Everything above is a pure transformation; this is the part that writes registers and waits, so it
// takes the two records it depends on instead of re-deriving them:
//
//   phaseB  the arena (its shape, its base and its CPU views) and the MHI register offsets Phase B
//           read live from the chip (CHDB/ERDB/BHIOFF/BHIEOFF) -- a re-read would be a second source
//           of truth for addresses the firmware has already been given.
//   phaseC  the handover's outcome. C-2 only runs when that record says EE == 2 (AMSS) with cerr == 0;
//           anything else is DAGU_WIFI_C2_ERR_GATE and no register is touched, because QMI against a
//           chip that is not running firmware is a timeout that reads like a protocol bug.
//
// `firmware` supplies m3.bin / bd_l81a.elf / regdb.bin; `out` is filled in every path, including the
// ones that never mapped a window. Returns 0 or a DAGU_WIFI_C2_ERR_* value.
INT32 daguWifiPhaseC2Run(const DaguWifiHal *hal, const DaguWifiPhaseBResult *phaseB,
                         const DaguWifiPhaseCResult *phaseC, const DaguWifiFirmwareSet *firmware,
                         DaguWifiC2Result *out);

// Kernel-side entry points (DaguWifiPhaseC2.cpp, #if !DAGU_WIFI_HOSTED only): `execute` runs C-2 at
// most once per boot off the console, `status` hands the record to `wifi.status`.
extern "C" VOID dagu_wifi_phase_c2_execute(const DaguWifiPhaseAResult *phaseA,
                                           const DaguWifiPhaseBResult *phaseB,
                                           const DaguWifiPhaseCResult *phaseC,
                                           VOID (*emit)(VOID *ctx, const CHAR8 *str), VOID *ctx);
extern "C" const DaguWifiC2Result *dagu_wifi_phase_c2_status(VOID);

#endif /* DAGU_WIFI_PHASE_C2_H */
