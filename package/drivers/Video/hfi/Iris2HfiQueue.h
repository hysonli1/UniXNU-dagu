// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2HfiQueue.h - the IRIS2 shared-queue ring (HFI IFACE queues).
 *
 * The layout is the one hfi_common.c builds in __interface_queues_init():
 *
 *   [ HfiQueueTableHeader ][ HfiQueueHeader x 3 ][ queue 0 ][ queue 1 ][ queue 2 ]
 *     qtbl_* (288 B)          qhdr_* (56 B each)    q_size words per queue
 *
 * with the table's own qtbl_qhdr0_offset / qtbl_qhdr_size telling the firmware where
 * the headers live, so the byte layout is self-describing.  Queue ids and header
 * types come from hfi_common.h:14-24:
 *
 *   q 0  HFI_Q_ID_HOST_TO_CTRL_CMD_Q   host -> firmware commands   (CMDQ)
 *   q 1  HFI_Q_ID_CTRL_TO_HOST_MSG_Q   firmware -> host responses  (MSGQ)
 *   q 2  HFI_Q_ID_CTRL_TO_HOST_DEBUG_Q firmware -> host debug      (DBGQ)
 *
 * Ring semantics, taken from __write_queue()/__read_queue() (hfi_common.c:600-860):
 *
 *  - The queue is a word ring of qhdr_q_size u32 entries with qhdr_read_idx as the
 *    consumer cursor and qhdr_write_idx as the producer cursor; both free-run modulo
 *    qhdr_q_size.  Empty is read == write.
 *  - A packet is written whole or not at all.  A packet that does not fit before the
 *    end of the ring is split into a tail fragment and a head fragment - the kernel
 *    never emits a padding packet, and this revision of the firmware has no
 *    HFI_PACKET_TYPE_PADDING marker (grep of techpack/video and vidc_3x finds none),
 *    so none is generated here either.
 *  - Capacity is q_size - 1 words: __write_queue() refuses when empty_space is not
 *    strictly greater than the packet size, which keeps "full" distinguishable from
 *    "empty" without a sentinel.
 *  - A header `size` word of 0 means the ring is corrupt; __read_queue() logs "Zero
 *    packet size" and stops.  Same here, as an error rather than a silent stop.
 *
 * Freestanding: types.h only, no STL, no exceptions, no static ctors.
 */
#ifndef UNIXNU_VIDEO_IRIS2HFIQUEUE_H
#define UNIXNU_VIDEO_IRIS2HFIQUEUE_H

#include "types.h"

#include "Iris2HfiTypes.h"

namespace iris2 {

// Queue-specific status codes (separate from the packet kHfiErr* space so a caller
// can tell "ring full" from "packet malformed").
constexpr INT32 kHfiErrQueueFull = -7;
constexpr INT32 kHfiErrQueueEmpty = -8;
constexpr INT32 kHfiErrBadIndex = -9;
constexpr INT32 kHfiErrNotReady = -10;

// Queue memory is 4 KiB aligned in the kernel (ALIGN(QUEUE_SIZE, SZ_4K)); keeping the
// same alignment here means the device addresses this class hands to the firmware
// have the shape the firmware expects.
constexpr UINT32 kQueueAreaAlign = 4096u;

// Historical name used by the register block: the firmware is told
// SHARED_QSIZE = ALIGN(SFR + QUEUE_SIZE + QDSS, 1 MiB).  Provided for the caller that
// programs UC_REGION_SIZE.
constexpr UINT32 kUcRegionSize = kSharedQSizeBytes;

class Iris2QueueTable {
 public:
  // Trivial default state: not ready until Init() succeeds.
  Iris2QueueTable() = default;

  // Bytes of memory the caller must hand to Init() for a given per-queue capacity,
  // in 32-bit words.  The kernel's value is kQueueSizeWords (204800 words = 800 KiB
  // per queue); tests use small values.
  static UINT32 RequiredBytes(UINT32 queue_words);

  // Byte offset of queue 0 inside that memory.
  static UINT32 QueueAreaOffset();

  // Build the table and the three headers over caller-owned memory.  `device_base`
  // is the device (IOVA) address of `memory`, written into qtbl/start_addr fields.
  // Returns kHfiOk or a negative kHfiErr* constant; on failure the object stays
  // "not ready" and every other method refuses.
  INT32 Init(UINT8* memory, UINT32 memory_size, UINT32 queue_words,
             UINT64 device_base);

  BOOL ready() const { return memory_ != nullptr; }

  // --- directional helpers -------------------------------------------------
  // Host side: append one command to CMDQ (queue 0).
  INT32 WriteCommand(const VOID* packet, UINT32 length);
  // Host side: pop one response from MSGQ (queue 1) / debug message from DBGQ (2).
  INT32 ReadMessage(VOID* packet, UINT32 capacity, UINT32* length);
  INT32 ReadDebug(VOID* packet, UINT32 capacity, UINT32* length);

  // --- generic ring access (the firmware side of a unit test, too) ---------
  INT32 WriteQueue(UINT32 queue_id, const VOID* packet, UINT32 length);
  INT32 ReadQueue(UINT32 queue_id, VOID* packet, UINT32 capacity,
                  UINT32* length);

  // --- introspection -------------------------------------------------------
  const HfiQueueTableHeader* Table() const;
  const HfiQueueHeader* Header(UINT32 queue_id) const;
  UINT32 QueueWords() const { return queue_words_; }
  UINT32 ReadIndex(UINT32 queue_id) const;
  UINT32 WriteIndex(UINT32 queue_id) const;
  UINT64 QueueDeviceAddress(UINT32 queue_id) const;
  BOOL IsEmpty(UINT32 queue_id) const;
  // Free words left in the ring (0 when full, which is also what the write path
  // reports once the last word has been consumed by the guard).
  UINT32 FreeWords(UINT32 queue_id) const;
  // Rejects a corrupt cursor pair: either index outside the ring, which the kernel
  // would turn into an out-of-bounds memcpy.
  INT32 Validate(UINT32 queue_id) const;

 private:
  HfiQueueHeader* HeaderMut(UINT32 queue_id);
  UINT8* QueueBase(UINT32 queue_id);
  const UINT8* QueueBase(UINT32 queue_id) const;
  // Shared body of WriteQueue; `length` must already be sane.
  INT32 PushWords(UINT32 queue_id, const UINT8* source, UINT32 words);

  UINT8* memory_ = nullptr;
  UINT32 memory_size_ = 0;
  UINT32 queue_words_ = 0;
  UINT64 device_base_ = 0;
};

}  // namespace iris2

#endif  // UNIXNU_VIDEO_IRIS2HFIQUEUE_H
