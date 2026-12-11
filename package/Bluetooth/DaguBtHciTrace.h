/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Reader-lock-free HCI capture ring for the dagu Bluetooth bring-up (package/Bluetooth).
 *
 * Why a hand-rolled ring instead of a log line per frame: the Phase A probe sends one HCI_Reset
 * and reads one Command Complete, but everything after that (HCI version, QCA VS commands, the
 * 3 Mbit/s rate switch) is a stream, and a bring-up session is judged by the bytes on the wire.
 * A record per frame keeps the wire order, the direction and the timestamp, so `bt.trace` can
 * replay exactly what the controller said without a second boot.
 *
 * The design constraint is the one the SM8550 reference (refs/other/
 * SM8550_UniXNU-sheng-UniXNU/package/BluetoothHciTrace.h) settled: a diagnostic reader, or a
 * panic snapshot, must never stall the UART executor. The read side is still lock-free:
 *
 *   - the reader takes no lock, waits for no writer and writes nothing a writer reads: it copies
 *     a slot between two sequence reads and keeps the copy only when both saw the sequence it
 *     expected;
 *   - a writer bumps the slot's sequence word to 0 before it touches the payload and publishes
 *     the real sequence last, then publishes `head` last of all. A slot caught mid-write
 *     therefore reads as 0 (or as sequence+256 once reused), and the copy is discarded instead
 *     of being reported as valid.
 *
 * What changed in v85 is the *write* side. Until C-1 there was exactly one writer (the probe).
 * The transport adds two more, on two different threads -- the RX pump records every frame it
 * pops out of the ISR ring, and `skDrainTx()` records every frame the stack hands the UART -- so
 * two appends can overlap. The sequence protocol above only covers reader/writer tearing; two
 * writers claiming the same `head + 1` would publish one sequence twice and let a reader accept
 * a slot the other writer is still filling. Hence one atomic word, `trace->lock`: writers
 * serialize on it, readers never touch it. The spin is bounded
 * (DAGU_BT_HCI_TRACE_LOCK_SPINS) and a writer that cannot get the word counts a drop and returns
 * false, so a diagnostic ring can never wedge a thread.
 *
 * Nothing here allocates, calls a logger or depends on libc -- the formatter walks a small
 * bounded text sink -- so the same header is used by the kernel TU and by the host test.
 *
 * The record stores the H4 *payload* plus the packet indicator separately (`type` + `bytes`),
 * which is how the console dump can print `h4=01 data=030c00` for the HCI_Reset frame. Use
 * daguBtHciRecordFrame() to feed a complete H4 frame (indicator included) in one call.
 *
 * Sized for most of a full HCI ACL payload: 258 payload bytes cover every HCI event, every
 * 255-byte command parameter block, and an ACL frame up to 4 + 254 bytes. A taller frame -- the
 * 1029-byte ACL packets a pairing exchange and an advertising-report burst are made of -- is
 * *recorded truncated*: `bytes` keeps the first DAGU_BT_HCI_TRACE_BYTES bytes, `length` is what
 * was stored, `totalLength` is the frame's real payload length and `truncated` says so. Dropping
 * those frames, which is what this header did before v85, is exactly the runtime blind spot the
 * v84/v85 pairing failures needed to be visible in: bluetoothd's own exchange never reached
 * `bt.trace` at all.
 */
#ifndef DAGU_BT_HCI_TRACE_H
#define DAGU_BT_HCI_TRACE_H

#include "types.h"

/* 256 slots: 8 boot-seconds of a busy event stream at one frame per ~30 ms, and small enough
 * that the reader can resynchronise from the oldest retained record in one pass. */
#define DAGU_BT_HCI_TRACE_ENTRIES 256u

/* Payload capacity of one record, H4 indicator excluded. A frame with more payload than this is
 * stored truncated (see the header comment), never refused. */
#define DAGU_BT_HCI_TRACE_BYTES 258u

/* How many records a snapshot dump (cursor == UINT64_MAX) starts from. */
#define DAGU_BT_HCI_TRACE_NEWEST 16u

/* Sequence word of a slot a writer is currently filling. */
#define DAGU_BT_HCI_SEQ_IN_FLIGHT 0ULL

/* How many exchanges a writer attempts on the append lock before it gives up and counts a drop.
 * The critical section is one <=258-byte copy, so this bound is never reached on a live ring; it
 * exists so a writer that was descheduled inside the section cannot wedge the RX pump. */
#define DAGU_BT_HCI_TRACE_LOCK_SPINS 1000000u

/* One captured frame. Plain aggregate on purpose: a DaguBtHciTrace can therefore live in .bss
 * with no initialiser, which is what keeps this module free of a __mod_init_func entry. */
struct DaguBtHciRecord {
    UINT64 sequence;      /* 1-based publish stamp; 0 = slot in flux */
    UINT64 timeNs;        /* absolutetime_to_nanoseconds() at capture */
    UINT32 length;        /* payload bytes actually stored in `bytes`, 0..TRACE_BYTES */
    UINT32 totalLength;   /* payload bytes the frame had; > length exactly when truncated */
    UINT8  type;          /* H4 indicator: 0x01 command, 0x04 event, ... */
    UINT8  tx;            /* 1 = SoC -> controller, 0 = controller -> SoC */
    UINT8  truncated;     /* 1 = `bytes` holds only the first TRACE_BYTES of a taller frame */
    UINT8  bytes[DAGU_BT_HCI_TRACE_BYTES]; /* payload after the H4 indicator */
};

/* The ring. `head` is the sequence of the newest *published* record (0 = empty). */
struct DaguBtHciTrace {
    UINT64          head;
    UINT64          dropped;   /* frames refused: null payload, a wrap guard, or no append lock */
    UINT32          lock;      /* writers serialise on this; the reader never touches it */
    DaguBtHciRecord records[DAGU_BT_HCI_TRACE_ENTRIES];
};

/* ---------------------------------------------------------------------------------------------
 * The append lock. Writers only (see the header comment for why it exists).
 *
 * A spin word and not a kernel lock on purpose: this header is compiled by the host test, so it
 * cannot name `lck_spin_t`, and the ring must stay an aggregate with no constructor (a
 * `__mod_init_func` slot in a force-loaded archive runs before early-boot memory exists).
 * ------------------------------------------------------------------------------------------- */
static inline BOOL daguBtHciTraceLock(DaguBtHciTrace *trace)
{
    for (UINT32 spin = 0u; spin < DAGU_BT_HCI_TRACE_LOCK_SPINS; spin++) {
        if (__atomic_exchange_n(&trace->lock, 1u, __ATOMIC_ACQUIRE) == 0u) {
            return true;
        }
    }
    return false;
}

static inline VOID daguBtHciTraceUnlock(DaguBtHciTrace *trace)
{
    __atomic_store_n(&trace->lock, 0u, __ATOMIC_RELEASE);
}

/* ---------------------------------------------------------------------------------------------
 * Bounded text sink: no snprintf, no libc, no allocation. `full` is set the first time a byte
 * does not fit, and every later Put() is a no-op, so a caller can format a whole line and then
 * ask whether it fit before publishing any of it.
 * ------------------------------------------------------------------------------------------- */
struct DaguBtTextSink {
    CHAR8 *out;
    UINTN  capacity;
    UINTN  used;
    BOOL   full;
};

static inline VOID daguBtTextInit(DaguBtTextSink *sink, CHAR8 *out, UINTN capacity)
{
    sink->out = out;
    sink->capacity = capacity;
    sink->used = 0u;
    sink->full = (out == nullptr || capacity < 2u);
}

static inline BOOL daguBtTextPut(DaguBtTextSink *sink, CHAR8 c)
{
    if (sink->full || sink->used + 2u > sink->capacity) {
        sink->full = true;
        return false;
    }
    sink->out[sink->used++] = c;
    sink->out[sink->used] = '\0';
    return true;
}

static inline BOOL daguBtTextStr(DaguBtTextSink *sink, const CHAR8 *text)
{
    if (text == nullptr) {
        return false;
    }
    for (UINTN i = 0u; text[i] != '\0'; i++) {
        if (!daguBtTextPut(sink, text[i])) {
            return false;
        }
    }
    return true;
}

/* Unsigned decimal, most significant digit first. 18446744073709551615 is 20 digits. */
static inline BOOL daguBtTextDec(DaguBtTextSink *sink, UINT64 value)
{
    CHAR8 digits[21];
    UINTN count = 0u;
    do {
        digits[count++] = (CHAR8)('0' + (CHAR8)(value % 10u));
        value /= 10u;
    } while (value != 0u && count < sizeof(digits));

    while (count > 0u) {
        if (!daguBtTextPut(sink, digits[--count])) {
            return false;
        }
    }
    return true;
}

/* Lower-case hex, no prefix, `nibbles` digits (1..16). */
static inline BOOL daguBtTextHex(DaguBtTextSink *sink, UINT64 value, UINT32 nibbles)
{
    static const CHAR8 kHex[] = "0123456789abcdef";

    if (nibbles == 0u || nibbles > 16u) {
        return false;
    }
    for (UINT32 i = nibbles; i > 0u; i--) {
        const UINT32 shift = (i - 1u) * 4u;
        if (!daguBtTextPut(sink, kHex[(value >> shift) & 0xFu])) {
            return false;
        }
    }
    return true;
}

/* One H4 frame as the console prints it, e.g. `01030c00`. */
static inline BOOL daguBtTextHexBytes(DaguBtTextSink *sink, const UINT8 *bytes, UINT32 length)
{
    for (UINT32 i = 0u; i < length; i++) {
        if (!daguBtTextHex(sink, bytes[i], 2u)) {
            return false;
        }
    }
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * Writer side.
 * ------------------------------------------------------------------------------------------- */

/* Empty the ring. Only legal when no other thread can be appending (boot, or `bt.trace clear`). */
static inline VOID daguBtHciReset(DaguBtHciTrace *trace)
{
    if (trace == nullptr) {
        return;
    }
    if (!daguBtHciTraceLock(trace)) {
        return; /* a reset that cannot take the word is dropped, never a half-cleared ring */
    }
    __atomic_store_n(&trace->head, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&trace->dropped, 0ULL, __ATOMIC_RELAXED);
    for (UINT32 i = 0u; i < DAGU_BT_HCI_TRACE_ENTRIES; i++) {
        DaguBtHciRecord *record = &trace->records[i];
        __atomic_store_n(&record->sequence, DAGU_BT_HCI_SEQ_IN_FLIGHT, __ATOMIC_RELAXED);
        record->timeNs = 0u;
        record->length = 0u;
        record->totalLength = 0u;
        record->type = 0u;
        record->tx = 0u;
        record->truncated = 0u;
        for (UINT32 b = 0u; b < DAGU_BT_HCI_TRACE_BYTES; b++) {
            record->bytes[b] = 0u;
        }
    }
    daguBtHciTraceUnlock(trace);
}

/* Append one frame. `payload` excludes the H4 indicator; `type` is that indicator. Returns false
 * only when the frame was refused (null trace, null payload, wrapped head, or the append lock never
 * came free) and counts it; a payload taller than the slot is stored truncated, not refused. */
static inline BOOL daguBtHciRecord(DaguBtHciTrace *trace, UINT64 timeNs, UINT8 tx, UINT8 type,
                                   const UINT8 *payload, UINT32 length)
{
    if (trace == nullptr) {
        return false;
    }
    if (payload == nullptr) {
        __atomic_fetch_add(&trace->dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    /* `length` is what the wire carried; `stored` is what the slot can keep. An ACL frame that
     * answers a pairing exchange is 1029 bytes, i.e. 1024 payload bytes, four times the slot. */
    const UINT32 stored = (length > DAGU_BT_HCI_TRACE_BYTES) ? DAGU_BT_HCI_TRACE_BYTES : length;
    const UINT8 truncated = (stored == length) ? 0u : 1u;

    if (!daguBtHciTraceLock(trace)) {
        __atomic_fetch_add(&trace->dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }

    const UINT64 next = __atomic_load_n(&trace->head, __ATOMIC_RELAXED) + 1ULL;
    if (next == DAGU_BT_HCI_SEQ_IN_FLIGHT) {
        /* 2^64 frames: refuse rather than collide with the in-flight marker. */
        daguBtHciTraceUnlock(trace);
        __atomic_fetch_add(&trace->dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }

    DaguBtHciRecord *record = &trace->records[(next - 1ULL) % DAGU_BT_HCI_TRACE_ENTRIES];
    /* Unpublish the slot, fill it, publish the slot, then publish `head`. A reader that copies
     * the slot between the two sequence stores sees a sequence it did not ask for. */
    __atomic_store_n(&record->sequence, DAGU_BT_HCI_SEQ_IN_FLIGHT, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    record->timeNs = timeNs;
    record->length = stored;
    record->totalLength = length;
    record->type = type;
    record->tx = (tx != 0u) ? 1u : 0u;
    record->truncated = truncated;
    for (UINT32 i = 0u; i < stored; i++) {
        record->bytes[i] = payload[i];
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&record->sequence, next, __ATOMIC_RELEASE);
    __atomic_store_n(&trace->head, next, __ATOMIC_RELEASE);
    daguBtHciTraceUnlock(trace);
    return true;
}

/* Convenience for the real wire format: `frame` is a complete H4 frame, indicator first. */
static inline BOOL daguBtHciRecordFrame(DaguBtHciTrace *trace, UINT64 timeNs, UINT8 tx,
                                        const UINT8 *frame, UINT32 frameLength)
{
    if (frame == nullptr || frameLength == 0u) {
        if (trace != nullptr) {
            __atomic_fetch_add(&trace->dropped, 1ULL, __ATOMIC_RELAXED);
        }
        return false;
    }
    return daguBtHciRecord(trace, timeNs, tx, frame[0], frame + 1, frameLength - 1u);
}

/* ---------------------------------------------------------------------------------------------
 * Reader side.
 * ------------------------------------------------------------------------------------------- */

/* Copy one published slot into `out`, or false when it is not (or no longer) the record that was
 * asked for. The double sequence read is the whole torn-read defence. */
static inline BOOL daguBtHciCopyRecord(DaguBtHciTrace *trace, UINT64 sequence, DaguBtHciRecord *out)
{
    if (trace == nullptr || out == nullptr || sequence == DAGU_BT_HCI_SEQ_IN_FLIGHT) {
        return false;
    }

    DaguBtHciRecord *record = &trace->records[(sequence - 1ULL) % DAGU_BT_HCI_TRACE_ENTRIES];
    if (__atomic_load_n(&record->sequence, __ATOMIC_ACQUIRE) != sequence) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    out->timeNs = record->timeNs;
    out->length = record->length;
    out->totalLength = record->totalLength;
    out->truncated = record->truncated;
    out->type = record->type;
    out->tx = record->tx;
    for (UINT32 i = 0u; i < DAGU_BT_HCI_TRACE_BYTES; i++) {
        out->bytes[i] = record->bytes[i];
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&record->sequence, __ATOMIC_ACQUIRE) != sequence) {
        return false; /* overwritten while copying: this copy is a mix, throw it away */
    }
    out->sequence = sequence;
    return true;
}

/* Newest published sequence (0 when empty). */
static inline UINT64 daguBtHciHead(DaguBtHciTrace *trace)
{
    if (trace == nullptr) {
        return 0u;
    }
    return __atomic_load_n(&trace->head, __ATOMIC_ACQUIRE);
}

/* Oldest sequence still retained (0 when empty). */
static inline UINT64 daguBtHciOldest(DaguBtHciTrace *trace)
{
    const UINT64 head = daguBtHciHead(trace);
    if (head == 0u) {
        return 0u;
    }
    return (head > DAGU_BT_HCI_TRACE_ENTRIES) ? (head - DAGU_BT_HCI_TRACE_ENTRIES + 1u) : 1u;
}

/* ---------------------------------------------------------------------------------------------
 * Formatting.
 *
 * `cursor` semantics, chosen so a console can follow the stream without a second command:
 *   0            start from the oldest record still retained
 *   UINT64_MAX   snapshot: start from the newest DAGU_BT_HCI_TRACE_NEWEST records
 *   otherwise    resume after *cursor
 * The cursor only advances for records that were written into `out` in full, so a truncated dump
 * loses nothing: the next call continues at the first record that did not fit.
 * Returns the number of bytes written (0 when there was nothing to print), NUL-terminates.
 * ------------------------------------------------------------------------------------------- */
static inline UINTN daguBtHciFormatRecord(CHAR8 *line, UINTN capacity, const DaguBtHciRecord &record)
{
    DaguBtTextSink sink;
    daguBtTextInit(&sink, line, capacity);

    if (!daguBtTextStr(&sink, "[bt hci] seq=") || !daguBtTextDec(&sink, record.sequence) ||
        !daguBtTextStr(&sink, " ns=") || !daguBtTextDec(&sink, record.timeNs) ||
        !daguBtTextStr(&sink, record.tx != 0u ? " tx=1 h4=" : " rx=0 h4=") ||
        !daguBtTextHex(&sink, record.type, 2u) || !daguBtTextStr(&sink, " len=") ||
        !daguBtTextDec(&sink, record.length) ||
        /* `flen=` appears only on a record that had more payload than the slot holds, so the
         * common line stays short and a truncated one still reports the frame's real length. */
        /* (The failure term is `false` -- "nothing went wrong" -- when there is no truncation,
         * so the `||` chain keeps evaluating the rest of the line. `true` here would make the
         * whole condition true and throw the line away.) */
        (record.truncated == 0u
             ? false
             : (!daguBtTextStr(&sink, " flen=") || !daguBtTextDec(&sink, record.totalLength))) ||
        !daguBtTextStr(&sink, " data=") ||
        !daguBtTextHexBytes(&sink, record.bytes, record.length) ||
        !daguBtTextStr(&sink, "\r\n")) {
        if (capacity > 0u) {
            line[0] = '\0';
        }
        return 0u;
    }
    return sink.used;
}

static inline UINTN daguBtHciDump(DaguBtHciTrace *trace, CHAR8 *out, UINTN capacity, UINT64 *cursor)
{
    if (trace == nullptr || out == nullptr || cursor == nullptr || capacity < 2u) {
        return 0u;
    }
    out[0] = '\0';

    const UINT64 head = daguBtHciHead(trace);
    const UINT64 oldest = daguBtHciOldest(trace);
    const UINT64 dropped = __atomic_load_n(&trace->dropped, __ATOMIC_RELAXED);
    const UINT64 wanted = *cursor;

    UINT64 next = 1u;
    if (wanted == 0u || wanted == UINT64_MAX) {
        if (wanted == UINT64_MAX && head > DAGU_BT_HCI_TRACE_NEWEST) {
            next = head - DAGU_BT_HCI_TRACE_NEWEST + 1u;
        }
    } else {
        next = wanted + 1u;
    }
    UINT64 missed = 0u;
    if (next < oldest) {
        missed = oldest - next;
        next = oldest;
    }

    CHAR8 header[96];
    DaguBtTextSink sink;
    daguBtTextInit(&sink, header, sizeof(header));
    if (!daguBtTextStr(&sink, "[bt hci] head=") || !daguBtTextDec(&sink, head) ||
        !daguBtTextStr(&sink, " next=") || !daguBtTextDec(&sink, next) ||
        !daguBtTextStr(&sink, " missed=") || !daguBtTextDec(&sink, missed) ||
        !daguBtTextStr(&sink, " dropped=") || !daguBtTextDec(&sink, dropped) ||
        !daguBtTextStr(&sink, "\r\n")) {
        return 0u;
    }
    if (sink.used >= capacity) {
        return 0u;
    }
    for (UINTN i = 0u; i < sink.used; i++) {
        out[i] = header[i];
    }
    UINTN used = sink.used;
    out[used] = '\0';

    /* A snapshot loses nothing already retained, so it starts from a non-zero cursor. */
    if (wanted == UINT64_MAX && missed == 0u && next > 1u) {
        *cursor = next - 1u;
    }
    if (missed != 0u) {
        *cursor = next - 1u;
    }

    CHAR8 line[768];
    for (; next <= head; next++) {
        DaguBtHciRecord record;
        if (!daguBtHciCopyRecord(trace, next, &record)) {
            break; /* overwritten between head and this slot: report what we have */
        }
        if (record.length > DAGU_BT_HCI_TRACE_BYTES) {
            break;
        }
        const UINTN length = daguBtHciFormatRecord(line, sizeof(line), record);
        if (length == 0u || used + length + 1u >= capacity) {
            break;
        }
        for (UINTN i = 0u; i < length; i++) {
            out[used + i] = line[i];
        }
        used += length;
        out[used] = '\0';
        *cursor = next;
    }

    return used;
}

#endif /* DAGU_BT_HCI_TRACE_H */
