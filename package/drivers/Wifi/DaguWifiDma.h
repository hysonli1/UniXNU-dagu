// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi: the DMA heap ath11k allocates from, as a pure function of the Phase B arena.
//
// The arena this sits on is Phase B's v2 window: N x 512 KiB physically contiguous runs, mapped by the
// private stage-1 context bank (CB 72) into one *contiguous* device-visible range that starts at
// DAGU_WIFI_IOVA_BASE (0xA0000000). Two different contiguities therefore meet here, and every rule
// below exists because they are not the same contiguity:
//
//   the device sees   IOVA base + off          one linear range, whatever N is
//   the CPU sees      segVa[off / segBytes] + (off % segBytes)
//   cache maintenance sees segPa[off / segBytes] + (off % segBytes), 4 KiB aligned
//
// So an allocation up to one segment has a single CPU pointer, a single physical range and a single
// `dc civac` run -- that is the shape every host-written structure needs (rings, TRBs, beacon and scan
// buffers, TX frames), and it is what dma_alloc() hands ath11k.
//
// An allocation *larger* than one segment is only ever IOVA-contiguous. ath11k does ask for those: the
// QMI memory requests are the firmware's own DDR (several MiB, in 1-8 MiB pieces), the host hands over
// {address, size} and then never writes them -- the firmware does. daguWifiDmaAlloc() therefore places
// such a block, zeroes it *per segment*, returns the first segment's pointer and records that the
// block spans (`spanSegs`), so the bring-up line can say so instead of pretending. A host write that
// crossed a segment boundary through that pointer would land in the wrong run, which is why the count
// is in the record and why nothing in this package writes through a spanning block.
//
// Alignment: ath11k's rings are page aligned and some of its structures are aligned to their own size,
// so the heap aligns the *offset*, which aligns the IOVA (the window base is 4 KiB aligned and so is
// every segment) and, when the block does not span, the physical address as well. A spanning block can
// only promise the IOVA alignment plus page alignment of each piece, since the pieces are wherever the
// allocator put them.
#ifndef DAGU_WIFI_DMA_H
#define DAGU_WIFI_DMA_H

#include "types.h"

#include "DaguWifiPhaseB.h"

// The block table. ath11k on QCA6390 posts thousands of 4 KiB DP RX / CE buffers
// (DP_RXDMA_REFILL_RING_SIZE=2048 + CE pipes + HAL rings + QMI DDR); 32768 slots matches
// J716fWifiStack.cpp (kArenaBlocks = 32768u) and sits in .bss (384 KiB, zero static ctor).
#define DAGU_WIFI_DMA_BLOCKS      32768u

// "No such block": every offset-returning function uses it instead of a separate error channel.
#define DAGU_WIFI_DMA_OFF_NONE    ((UINT32)0xFFFFFFFFu)

// The largest alignment the heap will honour. Past this the block *is* the alignment (the reference
// allocator behaves the same way: align grows with the size up to 8 MiB).
#define DAGU_WIFI_DMA_ALIGN_MAX   ((UINT32)0x00800000u)

// One `dc civac` run: a physically contiguous, 4 KiB aligned range of the arena.
typedef struct DaguWifiDmaRange {
    UINT64 pa;
    UINT32 bytes;
} DaguWifiDmaRange;

// The most physically distinct runs one allocation can have: one per segment, plus the alignment
// repair at the front of the first one.
#define DAGU_WIFI_DMA_RANGES_MAX  (DAGU_WIFI_ARENA_SEG_COUNT + 1u)

typedef struct DaguWifiDmaBlock {
    UINT32 off;      // arena byte offset
    UINT32 bytes;
    UINT32 used;
} DaguWifiDmaBlock;

typedef struct DaguWifiDmaHeap {
    DaguWifiDmaBlock block[DAGU_WIFI_DMA_BLOCKS];
    UINT32 count;
    UINT32 initialized;
    UINT32 segs;
    UINT32 segBytes;
    UINT32 arenaBytes;   // usable bytes: the map minus the MSI sink page at its tail
    UINT64 dmaBase;      // Phase B's device-visible base (IOVA of arena byte 0)
    UINT64 segPa[DAGU_WIFI_ARENA_SEG_COUNT];
    volatile UINT32 *segVa[DAGU_WIFI_ARENA_SEG_COUNT];

    // Statistics, monotone: a `dmaPeak` that equals `arenaBytes` is what "the heap is full" looks like
    // in the bring-up line, and a rising `failures` with a small `peak` is a *size* refusal instead.
    UINT32 used;
    UINT32 peak;
    UINT32 failures;
    UINT32 allocations;   // live blocks
    UINT32 spanning;      // live blocks that cross a segment boundary
    UINT32 largest;       // largest single request ever granted
} DaguWifiDmaHeap;

// ---------------------------------------------------------------------------------------------
// Alignment for a request: 64 bytes below a page (every ath11k descriptor is at least that aligned),
// then the page, then the request's own size rounded up to a power of two while it stays under the
// cap -- which is what "rings are aligned to their size" needs.
static inline UINT32 daguWifiDmaAlignFor(UINT32 bytes)
{
    UINT32 align = 64u;
    if (bytes >= DAGU_WIFI_PT_PAGE_BYTES) {
        align = DAGU_WIFI_PT_PAGE_BYTES;
        while ((align < bytes) && (align < DAGU_WIFI_DMA_ALIGN_MAX)) {
            align <<= 1;
        }
    }
    return align;
}

static inline UINT32 daguWifiDmaRoundUp(UINT32 value, UINT32 align)
{
    if (align == 0u) {
        return value;
    }
    const UINT32 rem = value % align;
    return (rem == 0u) ? value : (value + (align - rem));
}

// The segment an arena offset lives in (0 when the heap has not been initialised).
static inline UINT32 daguWifiDmaSegOf(const DaguWifiDmaHeap *heap, UINT32 off)
{
    if ((heap == nullptr) || (heap->segBytes == 0u)) {
        return 0u;
    }
    const UINT32 seg = off / heap->segBytes;
    return (seg < heap->segs) ? seg : (heap->segs - 1u);
}

// How many segments [off, off + bytes) touches. 1 for everything ath11k writes itself.
static inline UINT32 daguWifiDmaSpanOf(const DaguWifiDmaHeap *heap, UINT32 off, UINT32 bytes)
{
    if ((heap == nullptr) || (heap->segBytes == 0u) || (bytes == 0u)) {
        return 0u;
    }
    const UINT32 first = daguWifiDmaSegOf(heap, off);
    const UINT32 last = daguWifiDmaSegOf(heap, off + bytes - 1u);
    return (last >= first) ? (last - first + 1u) : 0u;
}

// The device-visible address of an arena byte. Every address handed to the chip comes from here.
static inline UINT64 daguWifiDmaIova(const DaguWifiDmaHeap *heap, UINT32 off)
{
    return (heap == nullptr) ? 0u : (heap->dmaBase + (UINT64)off);
}

// The inverse, for dma_sync()/dma_free(), which the library calls with addresses, not offsets.
static inline UINT32 daguWifiDmaOffsetOf(const DaguWifiDmaHeap *heap, UINT64 iova)
{
    if ((heap == nullptr) || (iova < heap->dmaBase)) {
        return DAGU_WIFI_DMA_OFF_NONE;
    }
    const UINT64 off = iova - heap->dmaBase;
    if (off >= (UINT64)heap->arenaBytes) {
        return DAGU_WIFI_DMA_OFF_NONE;
    }
    return (UINT32)off;
}

// The CPU alias of an arena byte. Only meaningful for a block that stays inside one segment.
static inline volatile UINT32 *daguWifiDmaVa(const DaguWifiDmaHeap *heap, UINT32 off)
{
    if ((heap == nullptr) || (heap->segBytes == 0u)) {
        return nullptr;
    }
    const UINT32 seg = daguWifiDmaSegOf(heap, off);
    volatile UINT32 *base = heap->segVa[seg];
    if (base == nullptr) {
        return nullptr;
    }
    return (volatile UINT32 *)((volatile UINT8 *)base + (off - seg * heap->segBytes));
}

// The physical address of an arena byte. This -- never the IOVA -- is what `dc civac` gets.
static inline UINT64 daguWifiDmaPa(const DaguWifiDmaHeap *heap, UINT32 off)
{
    if ((heap == nullptr) || (heap->segBytes == 0u)) {
        return 0u;
    }
    const UINT32 seg = daguWifiDmaSegOf(heap, off);
    return heap->segPa[seg] + (UINT64)(off - seg * heap->segBytes);
}

// Is [off, off+bytes) placed at an address the *device* will see as `align`-aligned? That is the
// IOVA, because every descriptor ring the hardware walks is addressed by IOVA -- and it is the only
// promise this heap can keep for a block that spans segments (their physical bases are wherever the
// allocator put them, which is the whole reason the window is not an identity map).
//
// The physical side still has to be *page* aligned for `dc civac`, and that is automatic: every
// segment base is page aligned and every offset this heap hands out is page aligned when the caller
// asks for a page or more, so `daguWifiDmaSyncRanges()` never has to repair a sub-page start for a
// block that began at an aligned offset.
static inline BOOL daguWifiDmaAlignOk(const DaguWifiDmaHeap *heap, UINT32 off, UINT32 bytes,
                                      UINT32 align)
{
    (VOID)bytes;
    if ((heap == nullptr) || (align == 0u) || ((align & (align - 1u)) != 0u)) {
        return false;
    }
    if ((align > DAGU_WIFI_DMA_ALIGN_MAX) || (align < 2u)) {
        return false;
    }
    return (((UINT64)heap->dmaBase + (UINT64)off) % (UINT64)align) == 0u;
}

// ---------------------------------------------------------------------------------------------
// The heap itself. One free block covering the whole usable arena to start with; every allocation
// splits it, every release merges its neighbours back (the table stays sorted by offset, which is what
// makes the merge a two-comparison operation instead of a search).
static inline VOID daguWifiDmaReset(DaguWifiDmaHeap *heap)
{
    if (heap == nullptr) {
        return;
    }
    UINT8 *at = (UINT8 *)heap;
    for (UINTN i = 0u; i < sizeof(DaguWifiDmaHeap); i++) {
        at[i] = 0u;
    }
}

// `usableBytes` is the map minus whatever is reserved at its tail (the MSI sink page). `segBytes` is
// one physical run; `segs` how many there are. Returns false if the geometry cannot describe the map.
static inline BOOL daguWifiDmaInit(DaguWifiDmaHeap *heap, UINT64 dmaBase, UINT32 usableBytes,
                                   UINT32 segBytes, UINT32 segs)
{
    if ((heap == nullptr) || (dmaBase == 0u) || (usableBytes == 0u) || (segBytes == 0u) ||
        (segs == 0u) || (segs > DAGU_WIFI_ARENA_SEG_COUNT)) {
        return false;
    }
    if ((UINT64)usableBytes > (UINT64)segs * (UINT64)segBytes) {
        return false;
    }
    daguWifiDmaReset(heap);
    heap->dmaBase = dmaBase;
    heap->segBytes = segBytes;
    heap->segs = segs;
    heap->arenaBytes = usableBytes;
    heap->block[0].off = 0u;
    heap->block[0].bytes = usableBytes;
    heap->block[0].used = 0u;
    heap->count = 1u;
    heap->initialized = 1u;
    return true;
}

// The segment tables, published by the .cpp from Phase B's record (the pure half never touches memory).
static inline VOID daguWifiDmaSetSegments(DaguWifiDmaHeap *heap, UINT32 seg,
                                          UINT64 pa, volatile UINT32 *va)
{
    if ((heap == nullptr) || (seg >= DAGU_WIFI_ARENA_SEG_COUNT)) {
        return;
    }
    heap->segPa[seg] = pa;
    heap->segVa[seg] = va;
}

// First fit over the sorted table, honouring the alignment. Returns DAGU_WIFI_DMA_OFF_NONE when the
// request does not fit -- the caller reports which size it asked for, because "arena full: want N" is
// the only form of that failure an operator can act on.
static inline UINT32 daguWifiDmaAlloc(DaguWifiDmaHeap *heap, UINT32 bytes, UINT32 align)
{
    if ((heap == nullptr) || (heap->initialized == 0u) || (bytes == 0u)) {
        return DAGU_WIFI_DMA_OFF_NONE;
    }
    if (align == 0u) {
        align = daguWifiDmaAlignFor(bytes);
    }
    for (UINT32 i = 0u; i < heap->count; i++) {
        DaguWifiDmaBlock &b = heap->block[i];
        if (b.used) {
            continue;
        }
        const UINT32 start = daguWifiDmaRoundUp(b.off, align);
        const UINT32 pad = start - b.off;
        if ((UINT64)pad + (UINT64)bytes > (UINT64)b.bytes) {
            continue;
        }
        if (!daguWifiDmaAlignOk(heap, start, bytes, align)) {
            continue;
        }
        const BOOL tail = (UINT64)b.bytes > (UINT64)pad + (UINT64)bytes;
        const UINT32 extra = ((pad != 0u) ? 1u : 0u) + (tail ? 1u : 0u);
        if ((heap->count + extra) > DAGU_WIFI_DMA_BLOCKS) {
            continue;
        }
        const DaguWifiDmaBlock whole = b;
        // Shift the tail of the table up to make room for the pad/block/tail triplet.
        for (UINT32 m = heap->count; m > i; m--) {
            heap->block[m + extra - 1u] = heap->block[m - 1u];
        }
        heap->count += extra;
        UINT32 at = i;
        if (pad != 0u) {
            heap->block[at].off = whole.off;
            heap->block[at].bytes = pad;
            heap->block[at].used = 0u;
            at++;
        }
        heap->block[at].off = start;
        heap->block[at].bytes = bytes;
        heap->block[at].used = 1u;
        if (tail) {
            heap->block[at + 1u].off = start + bytes;
            heap->block[at + 1u].bytes = whole.bytes - pad - bytes;
            heap->block[at + 1u].used = 0u;
        }
        heap->used += bytes;
        if (heap->used > heap->peak) {
            heap->peak = heap->used;
        }
        heap->allocations++;
        if (bytes > heap->largest) {
            heap->largest = bytes;
        }
        if (daguWifiDmaSpanOf(heap, start, bytes) > 1u) {
            heap->spanning++;
        }
        return start;
    }
    heap->failures++;
    return DAGU_WIFI_DMA_OFF_NONE;
}

// Release by offset. Idempotent on an unknown/already-free offset (a double free from a library
// cleanup path must not corrupt the table).
static inline BOOL daguWifiDmaFree(DaguWifiDmaHeap *heap, UINT32 off)
{
    if ((heap == nullptr) || (heap->initialized == 0u)) {
        return false;
    }
    for (UINT32 i = 0u; i < heap->count; i++) {
        DaguWifiDmaBlock &b = heap->block[i];
        if ((b.off != off) || !b.used) {
            continue;
        }
        heap->used -= b.bytes;
        if (heap->allocations != 0u) {
            heap->allocations--;
        }
        if (daguWifiDmaSpanOf(heap, b.off, b.bytes) > 1u) {
            if (heap->spanning != 0u) {
                heap->spanning--;
            }
        }
        b.used = 0u;
        // Merge the following free block, then the preceding one.
        if (((i + 1u) < heap->count) && !heap->block[i + 1u].used) {
            b.bytes += heap->block[i + 1u].bytes;
            for (UINT32 m = (i + 1u); (m + 1u) < heap->count; m++) {
                heap->block[m] = heap->block[m + 1u];
            }
            heap->count--;
        }
        if ((i > 0u) && !heap->block[i - 1u].used) {
            heap->block[i - 1u].bytes += heap->block[i].bytes;
            for (UINT32 m = i; (m + 1u) < heap->count; m++) {
                heap->block[m] = heap->block[m + 1u];
            }
            heap->count--;
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Cache maintenance geometry: split [off, off+bytes) into the physically contiguous 4 KiB aligned runs
// `dc civac` must sweep. A block inside one segment yields one run; a spanning one yields one per
// segment it touches. Each run is widened to whole pages (the operation is per cache line anyway) and
// clipped to the map, so a length that ends mid-page still cleans its last page -- which is the rule
// kernelFlush() in DaguWifiPhaseB.cpp documents.
static inline UINT32 daguWifiDmaSyncRanges(const DaguWifiDmaHeap *heap, UINT32 off, UINT32 bytes,
                                           DaguWifiDmaRange *out, UINT32 maxRanges)
{
    if ((heap == nullptr) || (out == nullptr) || (bytes == 0u) || (maxRanges == 0u) ||
        (heap->segBytes == 0u) || (off >= heap->arenaBytes)) {
        return 0u;
    }
    const UINT64 firstPa = daguWifiDmaPa(heap, off) & ~(UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u);
    UINT64 end = (UINT64)off + (UINT64)bytes;
    if (end > (UINT64)heap->arenaBytes) {
        end = heap->arenaBytes;
    }
    const UINT64 clipped = end - off;
    // Walk segment by segment so a spanning block yields one run per physical piece.
    UINT32 n = 0u;
    UINT32 seg = daguWifiDmaSegOf(heap, off);
    UINT64 at = off;
    while ((at < end) && (n < maxRanges) && (seg < heap->segs)) {
        const UINT64 segStart = (UINT64)seg * (UINT64)heap->segBytes;
        const UINT64 segEnd = segStart + (UINT64)heap->segBytes;
        UINT64 pieceEnd = (end < segEnd) ? end : segEnd;
        if (pieceEnd > (UINT64)heap->arenaBytes) {
            pieceEnd = heap->arenaBytes;
        }
        if (pieceEnd <= at) {
            break;
        }
        const UINT64 pieceOff = at - segStart;
        const UINT64 pieceBytes = pieceEnd - at;
        out[n].pa = heap->segPa[seg] + pieceOff;
        out[n].bytes = (UINT32)pieceBytes;
        n++;
        at = pieceEnd;
        seg++;
    }
    // Widen the first run down to its page boundary; the caller's range is now page-aligned at both
    // ends because every piece boundary is a segment boundary and every segment base is page aligned.
    if ((n > 0u) && ((out[0].pa & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u)) != 0u)) {
        const UINT64 drop = out[0].pa & (UINT64)(DAGU_WIFI_PT_PAGE_BYTES - 1u);
        out[0].pa -= drop;
        out[0].bytes += (UINT32)drop;
    }
    (VOID)clipped;
    (VOID)firstPa;
    return n;
}

// One offset's worth of geometry, for the console line and for dma_map(): the IOVA the library must
// hand the chip, the physical address `dc civac` must sweep, and how many pieces the block has.
typedef struct DaguWifiDmaView {
    UINT64 iova;
    UINT64 pa;
    UINT32 bytes;
    UINT32 span;
} DaguWifiDmaView;

static inline BOOL daguWifiDmaViewOf(const DaguWifiDmaHeap *heap, UINT32 off, UINT32 bytes,
                                     DaguWifiDmaView *out)
{
    if ((heap == nullptr) || (out == nullptr) || (bytes == 0u) ||
        (daguWifiDmaOffsetOf(heap, daguWifiDmaIova(heap, off)) == DAGU_WIFI_DMA_OFF_NONE)) {
        return false;
    }
    if ((UINT64)off + (UINT64)bytes > (UINT64)heap->arenaBytes) {
        return false;
    }
    out->iova = daguWifiDmaIova(heap, off);
    out->pa = daguWifiDmaPa(heap, off);
    out->bytes = bytes;
    out->span = daguWifiDmaSpanOf(heap, off, bytes);
    return true;
}

#endif /* DAGU_WIFI_DMA_H */
