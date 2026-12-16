// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2HfiQueue.cpp - IRIS2 shared-queue ring implementation.
 *
 * Mirrors hfi_common.c:__interface_queues_init() (layout),
 * __set_queue_hdr_defaults() (header defaults) and
 * __write_queue()/__read_queue() (ring arithmetic), with two deliberate
 * hardenings that the kernel does not have:
 *
 *   1. the caller-supplied length is cross-checked against the packet's own `size`
 *      word before anything is copied, and both must be 4-aligned;
 *   2. qhdr_read_idx / qhdr_write_idx are validated against qhdr_q_size on every
 *      operation.  A corrupted cursor is rejected instead of being used as a memcpy
 *      offset, which is what the kernel's `write_ptr > end` check only half does.
 *
 * Freestanding: types.h + <string.h> for memcpy/memset only.
 */
#include "Iris2HfiQueue.h"

#include "types.h"

#include <string.h>

namespace iris2 {

namespace {

// hfi_common.c:1636-1637 fills qtbl_name with the driver name; the firmware only
// logs it.  Keep it descriptive and bounded.
constexpr CHAR8 kTableName[] = "unixnu-iris2-vidc";
constexpr UINT32 kTableNameBytes = 256u;

VOID CopyTableName(CHAR8* destination, UINT32 capacity) {
  volatile CHAR8* dst = destination;
  UINT32 i = 0;
  for (; i + 1u < capacity && kTableName[i] != '\0'; ++i) dst[i] = kTableName[i];
  dst[i] = '\0';
}

// Alignment-safe 32-bit MMIO/Device-nGnRnE helpers (avoids clang libc STP/Q-reg
// unaligned vector stores on kIOMapInhibitCache mappings).
VOID MmioZero32(VOID* dst, UINT32 bytes) {
  volatile UINT32* p = static_cast<volatile UINT32*>(dst);
  const UINT32 n = bytes >> 2;
  for (UINT32 i = 0; i < n; ++i) p[i] = 0u;
}

VOID MmioWriteWords(UINT8* dst, const UINT8* src, UINT32 words) {
  volatile UINT32* d = reinterpret_cast<volatile UINT32*>(dst);
  for (UINT32 i = 0; i < words; ++i) {
    UINT32 w = 0u;
    memcpy(&w, src + i * 4u, 4u);
    d[i] = w;
  }
}

VOID MmioReadWords(UINT8* dst, const UINT8* src, UINT32 words) {
  const volatile UINT32* s = reinterpret_cast<const volatile UINT32*>(src);
  for (UINT32 i = 0; i < words; ++i) {
    const UINT32 w = s[i];
    memcpy(dst + i * 4u, &w, 4u);
  }
}

// Smallest ring that can hold one minimum-size packet plus the full/empty guard word.
constexpr UINT32 kMinQueueWords = kMinPacketSize / 4u + 1u;

inline VOID HfiMb() {
#if defined(__aarch64__)
  __asm__ __volatile__("dsb sy" ::: "memory");
#else
  __asm__ __volatile__("" ::: "memory");
#endif
}

inline UINT32 LoadVolatile(const UINT32* p) {
  return *static_cast<const volatile UINT32*>(p);
}

inline VOID StoreVolatile(UINT32* p, UINT32 v) {
  *static_cast<volatile UINT32*>(p) = v;
}

inline VOID StoreVolatile64(UINT64* p, UINT64 v) {
  *static_cast<volatile UINT64*>(p) = v;
}

}  // namespace

UINT32 Iris2QueueTable::QueueAreaOffset() {
  return AlignUp(kQueueTableBytes, kQueueAreaAlign);
}

UINT32 Iris2QueueTable::RequiredBytes(UINT32 queue_words) {
  // Word counts above the kernel's own maximum cannot be represented without
  // overflowing the byte count, so they are not offered at all.
  if (queue_words > kQueueSizeWords) return 0u;
  return QueueAreaOffset() + queue_words * 4u * kNumQueues;
}

INT32 Iris2QueueTable::Init(UINT8* memory, UINT32 memory_size, UINT32 queue_words,
                            UINT64 device_base) {
  if (memory == nullptr) return kHfiErrInvalid;
  if (queue_words < kMinQueueWords || queue_words > kQueueSizeWords) return kHfiErrBadValue;
  // HfiQueueTableHeader contains a UINT64, so the region must be 8-byte aligned for
  // the struct accesses below to be well defined.
  if ((reinterpret_cast<UINTPTR>(memory) & 7u) != 0u) return kHfiErrBadValue;

  const UINT32 needed = RequiredBytes(queue_words);
  if (needed == 0u) return kHfiErrBadValue;
  if (memory_size < needed) return kHfiErrNoSpace;

  memory_ = memory;
  memory_size_ = memory_size;
  queue_words_ = queue_words;
  device_base_ = device_base;

  MmioZero32(memory_, needed);

  // Device-nGnRnE safety: every header field MUST be written via volatile scalar
  // stores so Clang -O2 cannot coalesce adjacent UINT32 fields into unaligned
  // 16-byte STP Q0, Q1 stores (sizeof(HfiQueueHeader) == 0x38, so q[0]+0x18 == 0x138
  // and q[2]+0x18 == 0x1a8 are only 8-byte aligned -> immediate ARMv8 Alignment Fault).
  static_assert(offsetof(HfiQueueTableHeader, device_addr) % 8u == 0u,
                "device_addr must be 8-byte aligned");
  HfiQueueTableHeader* table = reinterpret_cast<HfiQueueTableHeader*>(memory_);
  StoreVolatile(&table->qtbl_version, 0u);                             // hfi_common.c:1634
  StoreVolatile(&table->qtbl_size, kQueueTableBytes);                  // :1637
  StoreVolatile(&table->qtbl_qhdr0_offset,
                static_cast<UINT32>(sizeof(HfiQueueTableHeader)));   // :1638
  StoreVolatile(&table->qtbl_qhdr_size,
                static_cast<UINT32>(sizeof(HfiQueueHeader)));        // :1639
  StoreVolatile(&table->qtbl_num_q, kNumQueues);                       // :1640
  StoreVolatile(&table->qtbl_num_active_q, kNumQueues);                // :1641
  StoreVolatile64(&table->device_addr, device_base);                   // :1635
  CopyTableName(table->name, kTableNameBytes);                         // :1636

  for (UINT32 q = 0; q < kNumQueues; ++q) {
    HfiQueueHeader* header = reinterpret_cast<HfiQueueHeader*>(
        memory_ + sizeof(HfiQueueTableHeader) + q * sizeof(HfiQueueHeader));
    // __set_queue_hdr_defaults(), hfi_common.c:1525-1538, + queue id OR :1644-1676.
    StoreVolatile(&header->qhdr_status, 0x1u);
    StoreVolatile(&header->qhdr_start_addr,
                  static_cast<UINT32>(device_base + QueueAreaOffset() +
                                        q * queue_words * 4u));
    StoreVolatile(&header->qhdr_type, kQueueDefaultHdrType | q);
    StoreVolatile(&header->qhdr_q_size, queue_words);
    StoreVolatile(&header->qhdr_pkt_size, 0u);
    StoreVolatile(&header->qhdr_rx_wm, 0x1u);
    StoreVolatile(&header->qhdr_tx_wm, 0x1u);
    // The debug queue must not request an interrupt: hfi_common.c:1672-1676.
    StoreVolatile(&header->qhdr_rx_req, (q == kDbgQIndex) ? 0u : 1u);
    StoreVolatile(&header->qhdr_tx_req, 0u);
    StoreVolatile(&header->qhdr_rx_irq_status, 0u);
    StoreVolatile(&header->qhdr_tx_irq_status, 0u);
    StoreVolatile(&header->qhdr_read_idx, 0u);
    StoreVolatile(&header->qhdr_write_idx, 0u);
  }
  HfiMb();
  return kHfiOk;
}

const HfiQueueTableHeader* Iris2QueueTable::Table() const {
  if (memory_ == nullptr) return nullptr;
  return reinterpret_cast<const HfiQueueTableHeader*>(memory_);
}

HfiQueueHeader* Iris2QueueTable::HeaderMut(UINT32 queue_id) {
  if (memory_ == nullptr || queue_id >= kNumQueues) return nullptr;
  return reinterpret_cast<HfiQueueHeader*>(memory_ + sizeof(HfiQueueTableHeader) +
                                           queue_id * sizeof(HfiQueueHeader));
}

const HfiQueueHeader* Iris2QueueTable::Header(UINT32 queue_id) const {
  if (memory_ == nullptr || queue_id >= kNumQueues) return nullptr;
  return reinterpret_cast<const HfiQueueHeader*>(
      memory_ + sizeof(HfiQueueTableHeader) + queue_id * sizeof(HfiQueueHeader));
}

UINT8* Iris2QueueTable::QueueBase(UINT32 queue_id) {
  if (memory_ == nullptr || queue_id >= kNumQueues) return nullptr;
  return memory_ + QueueAreaOffset() + queue_id * queue_words_ * 4u;
}

const UINT8* Iris2QueueTable::QueueBase(UINT32 queue_id) const {
  if (memory_ == nullptr || queue_id >= kNumQueues) return nullptr;
  return memory_ + QueueAreaOffset() + queue_id * queue_words_ * 4u;
}

UINT64 Iris2QueueTable::QueueDeviceAddress(UINT32 queue_id) const {
  if (memory_ == nullptr || queue_id >= kNumQueues) return 0u;
  return device_base_ + QueueAreaOffset() + queue_id * queue_words_ * 4u;
}

INT32 Iris2QueueTable::Validate(UINT32 queue_id) const {
  if (memory_ == nullptr) return kHfiErrNotReady;
  if (queue_id >= kNumQueues) return kHfiErrBadIndex;
  // The ring must still be inside the region the caller handed over; Init() verified
  // this once, and re-checking keeps the invariant local to every access.
  const UINT32 ring_bytes = QueueAreaOffset() + kNumQueues * queue_words_ * 4u;
  if (ring_bytes > memory_size_) return kHfiErrBadIndex;
  const HfiQueueHeader* header = Header(queue_id);
  if (header == nullptr) return kHfiErrBadIndex;
  // A cursor at or beyond qhdr_q_size would index outside the ring; the kernel would
  // compute a pointer past the allocation and memcpy through it.
  if (LoadVolatile(&header->qhdr_read_idx) >= queue_words_) return kHfiErrBadIndex;
  if (LoadVolatile(&header->qhdr_write_idx) >= queue_words_) return kHfiErrBadIndex;
  return kHfiOk;
}

UINT32 Iris2QueueTable::ReadIndex(UINT32 queue_id) const {
  const HfiQueueHeader* header = Header(queue_id);
  return header == nullptr ? 0u : LoadVolatile(&header->qhdr_read_idx);
}

UINT32 Iris2QueueTable::WriteIndex(UINT32 queue_id) const {
  const HfiQueueHeader* header = Header(queue_id);
  return header == nullptr ? 0u : LoadVolatile(&header->qhdr_write_idx);
}

BOOL Iris2QueueTable::IsEmpty(UINT32 queue_id) const {
  if (Validate(queue_id) != kHfiOk) return true;
  return ReadIndex(queue_id) == WriteIndex(queue_id);
}

UINT32 Iris2QueueTable::FreeWords(UINT32 queue_id) const {
  if (Validate(queue_id) != kHfiOk) return 0u;
  const UINT32 read = ReadIndex(queue_id);
  const UINT32 write = WriteIndex(queue_id);
  // Exactly the empty_space expression from hfi_common.c:642-645.
  const UINT32 space =
      (write >= read) ? (queue_words_ - (write - read)) : (read - write);
  // One word is always kept free so "full" and "empty" stay distinguishable.
  return (space == 0u) ? 0u : space - 1u;
}

INT32 Iris2QueueTable::PushWords(UINT32 queue_id, const UINT8* source,
                                 UINT32 words) {
  HfiQueueHeader* header = HeaderMut(queue_id);
  if (header == nullptr) return kHfiErrBadIndex;
  UINT8* base = QueueBase(queue_id);
  if (base == nullptr) return kHfiErrBadIndex;

  HfiMb();
  const UINT32 read = LoadVolatile(&header->qhdr_read_idx);
  const UINT32 write = LoadVolatile(&header->qhdr_write_idx);
  const UINT32 space =
      (write >= read) ? (queue_words_ - (write - read)) : (read - write);
  // Strictly greater, as in __write_queue(): the ring keeps one word spare.
  if (space <= words) {
    StoreVolatile(&header->qhdr_tx_req, 1u);
    HfiMb();
    return kHfiErrQueueFull;
  }
  StoreVolatile(&header->qhdr_tx_req, 0u);

  UINT32 new_write = write + words;
  if (new_write < queue_words_) {
    MmioWriteWords(base + write * 4u, source, words);
  } else {
    new_write -= queue_words_;
    // Tail fragment first, then the wrapped head fragment.
    const UINT32 head_words = words - new_write;
    MmioWriteWords(base + write * 4u, source, head_words);
    MmioWriteWords(base, source + head_words * 4u, new_write);
  }
  // hfi_common.c:676,684: packet bytes visible before write_idx, write_idx visible before doorbell.
  HfiMb();
  StoreVolatile(&header->qhdr_write_idx, new_write);
  HfiMb();
  return kHfiOk;
}

INT32 Iris2QueueTable::WriteQueue(UINT32 queue_id, const VOID* packet,
                                  UINT32 length) {
  if (memory_ == nullptr) return kHfiErrNotReady;
  if (queue_id >= kNumQueues) return kHfiErrBadIndex;
  if (packet == nullptr) return kHfiErrInvalid;
  if (length < kMinPacketSize || (length & 3u) != 0u) return kHfiErrBadValue;
  if (length > queue_words_ * 4u) return kHfiErrBadValue;

  UINT32 declared = 0u;
  memcpy(&declared, packet, sizeof(declared));
  // The kernel trusts the size word and copies that many bytes; requiring the caller
  // to pass the same length removes the mismatch class entirely.
  if (declared != length) return kHfiErrBadPacket;

  const INT32 status = Validate(queue_id);
  if (status != kHfiOk) return status;

  return PushWords(queue_id, static_cast<const UINT8*>(packet), length / 4u);
}

INT32 Iris2QueueTable::ReadQueue(UINT32 queue_id, VOID* packet, UINT32 capacity,
                                 UINT32* length) {
  if (memory_ == nullptr) return kHfiErrNotReady;
  if (queue_id >= kNumQueues) return kHfiErrBadIndex;
  if (packet == nullptr || length == nullptr) return kHfiErrInvalid;
  const INT32 status = Validate(queue_id);
  if (status != kHfiOk) return status;

  HfiQueueHeader* header = HeaderMut(queue_id);
  const UINT8* base = QueueBase(queue_id);
  if (header == nullptr || base == nullptr) return kHfiErrBadIndex;

  HfiMb();
  const UINT32 read = LoadVolatile(&header->qhdr_read_idx);
  const UINT32 write = LoadVolatile(&header->qhdr_write_idx);

  if (read == write) {
    // Re-arm the receive request on the message queue only, as __read_queue() does.
    StoreVolatile(&header->qhdr_rx_req, (queue_id == kMsgQIndex) ? 1u : 0u);
    HfiMb();
    return kHfiErrQueueEmpty;
  }

  // Match hfi_common.c:814 & hfi_venus.c:290: packet_size_in_words = (*read_ptr) >> 2.
  // Real SM8250-AC Venus firmware emits non-4-aligned pkt->size (e.g. SYS_IMAGE_VERSION
  // = 145..147 B) while advancing write_idx by size >> 2 (36 words = 144 B).
  const UINT32 raw_size = LoadVolatile(reinterpret_cast<const UINT32*>(base + read * 4u));
  const UINT32 words = raw_size >> 2;
  const UINT32 size = words << 2;
  if (words == 0u) return kHfiErrBadPacket;              // "Zero packet size"
  if (size < kMinPacketSize) return kHfiErrBadPacket;
  if (size > capacity) return kHfiErrNoSpace;
  if (words > queue_words_) return kHfiErrBadPacket;

  UINT32 new_read = read + words;
  UINT8* destination = static_cast<UINT8*>(packet);
  if (new_read < queue_words_) {
    MmioReadWords(destination, base + read * 4u, words);
  } else {
    new_read -= queue_words_;
    const UINT32 head_words = words - new_read;
    MmioReadWords(destination, base + read * 4u, head_words);
    MmioReadWords(destination + head_words * 4u, base, new_read);
  }

  HfiMb();
  StoreVolatile(&header->qhdr_read_idx, new_read);
  StoreVolatile(&header->qhdr_rx_req,
                (new_read == write) ? ((queue_id == kMsgQIndex) ? 1u : 0u) : 0u);
  HfiMb();
  *length = size;
  return kHfiOk;
}

INT32 Iris2QueueTable::WriteCommand(const VOID* packet, UINT32 length) {
  return WriteQueue(kCmdQIndex, packet, length);
}

INT32 Iris2QueueTable::ReadMessage(VOID* packet, UINT32 capacity, UINT32* length) {
  return ReadQueue(kMsgQIndex, packet, capacity, length);
}

INT32 Iris2QueueTable::ReadDebug(VOID* packet, UINT32 capacity, UINT32* length) {
  return ReadQueue(kDbgQIndex, packet, capacity, length);
}

}  // namespace iris2
