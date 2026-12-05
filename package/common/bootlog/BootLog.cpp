// SPDX-License-Identifier: BSD-2-Clause-Patent
// BootLog: persistent kernel message log on UFS. Header v6.
// NOTE: every media read goes through read_header_slot() and a full 4 KiB buffer; a 256-byte
// destination here overwrote 3840 bytes of kernel stack and killed the boot.
//
// Why v6: the v5 writer recopied the whole linear msgbuf snapshot every round, never checked
// the return value on the panic path, and had no durable "this boot reached t=…" record, so a
// crash left nothing that could distinguish "panic while writing failed" from "no panic".
// v6 changes the writer, not the window layout:
//
//   * msg area (blocks 1..256) becomes a real ring stream (msg_mode=1): only the bytes appended
//     since the previous round are written, and the reader reconstructs the newest
//     min(head, cap) bytes ending at head%cap (supported by _work/tools/forensics/bootlog-tools/
//     decode-window.py since the v6 fields exist).
//   * a state block (block 273, right after the 16-block slot area) is written and synced every
//     second with {boot_index, uptime_ms, msg_head, msg_bufx, rounds, errors, state}. It is 4 KiB
//     and independent of the message area, so "how far did this boot get" survives even when the
//     message write keeps failing.
//   * the panic path is two-phase: first the state block with state=4 (PANIC-BEGIN) and a sync,
//     retried three times, and only then the message dump (state=5) and the text channel (state=6).
//     Every write is checked, and the number of attempts lands in the header, so the reader can
//     tell a failed flush from a panic that never happened.
//   * I/O errors back off instead of killing the writer after three misses.
//
// The header stays the same struct known to read-sheng-log.py up to offset 164; the v6 fields are
// appended after it exactly as decode-window.py expects (17 × u32 at offset 164).
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <string.h>
#include <pexpert/pexpert.h>
// Avoid IOLib.h: libkern.h's ffs/fls/ffsll lack extern "C" and conflict with
// misc_protos.h's C-linkage declarations when compiled as C++.
extern "C" {
int snprintf(char *, unsigned long, const char *, ...) __printflike(3, 4);
typedef int kern_return_t;
typedef struct thread *thread_t;
kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *);
void thread_deallocate(thread_t);
void thread_set_thread_name(thread_t, const char *);
struct _opaque_pthread_t;
void *IOMallocAligned(vm_size_t size, vm_size_t alignment);
void IOFree(void *address, vm_size_t size);
void IOSleep(unsigned milliseconds);
void IOLog(const char *format, ...) __printflike(1, 2);
}

// The UFS log window primitives (NativeUfs.cpp). Weak: the writer must link even
// without them and refuse cleanly.
extern "C" int native_ufs_log_open(uint64_t *, uint64_t *, const char **) __attribute__((weak_import));
extern "C" int native_ufs_log_write(uint64_t, uint32_t, const void *) __attribute__((weak_import));
extern "C" int native_ufs_log_read(uint64_t, uint32_t, void *) __attribute__((weak_import));
extern "C" int native_ufs_log_sync(void) __attribute__((weak_import));
extern "C" int native_ufs_log_panic(void) __attribute__((weak_import));

// package/CrashDump.cpp: arms the crash-report copier when dagu-dump-crashes=1.
// Weak: the writer must link with a kernel built without the copier.
extern "C" void crash_dump_tick(unsigned) __attribute__((weak_import));
// The kernel message buffer (bsd/sys/msgbuf.h); only these leading fields are read.
struct boot_log_msgbuf {int msg_magic, msg_size, msg_bufx, msg_bufr; char *msg_bufc;};
extern struct boot_log_msgbuf *msgbufp;

enum {
  LogBlock = 4096,
  LogMsgFirst = 1,
  LogMsgBlocks = 256,   // 1 MiB: MAX_MSG_BSIZE (bsd/sys/msgbuf.h:68) is the kernel cap; a larger
                        // msgbuf boot-arg is rejected with EINVAL and leaves the 128 KiB default.
  LogSlotBlocks = 16,   // slot area (CrashDump) right after the message area
  LogStateFirst = LogMsgFirst + LogMsgBlocks + LogSlotBlocks,   // 273: the durable state block
  LogBackupFirst = LogStateFirst + 1,                           // 274: previous committed header
  LogPeriodMs = 400,    // minimum gap between message-area commits
  LogStateMs = 1000,    // state block cadence (durable "this boot is alive" record)
  LogMaxBackoffMs = 5000,
  LogPanicRetries = 3,
};

// States written into the state block and the header (decode-window.py STATE uses these names).
enum {
  StBlank = 0, StBootStarted = 1, StRoundCommitted = 2, StWriteError = 3,
  StPanicEntering = 4, StPanicFlushed = 5, StPanicTextFlushed = 6,
};

struct boot_log_header {
  char magic[8];                 // "SHLOG001"
  uint32_t version, header_bytes;
  uint64_t boot_id;
  uint64_t first_lba;
  uint32_t window_blocks, msg_first, msg_blocks, msg_bytes, slot_first, slot_blocks, slot_count, slots_written;
  uint32_t uptime_s, rounds, write_errors, gpt_open, gpt_last, state;
  char tag[32];
  uint32_t export_first, export_blocks, export_bytes, export_generation;
  uint32_t export_below;
  uint32_t diag_first, diag_bytes;
  uint32_t msg_mode, msg_resyncs, msg_head_lo, msg_head_hi;
  // v6 fields, laid out exactly as decode-window.py's V6 struct ('<17I' at offset 164).
  uint32_t gpu_first, gpu_blocks, gpu_head_lo, gpu_head_hi;
  uint32_t gpu_bytes, gpu_lines, gpu_resyncs, gpu_generation;
  uint32_t msg_written_lo, msg_written_hi;
  uint32_t boot_index, prev_boot_lo, prev_boot_hi;
  uint32_t prev_state, prev_uptime_s, panic_attempts, sys_msg_bytes;
  // Commit protocol (after the v6 block the decoder knows, so old readers stop at 232).
  // Block 0 is the primary slot; LogBackupFirst holds the copy that was current before the
  // write that produced block 0, so a torn primary still leaves a valid record behind.
  uint32_t hdr_seq_lo, hdr_seq_hi;   // monotonic commit counter
  uint32_t hdr_crc;                  // CRC32 over the header with hdr_crc/hdr_commit zeroed
  uint32_t hdr_prev_crc;             // CRC of the backup slot this commit superseded
  uint32_t hdr_commit;               // 'COMT' once the block is fully formed
  uint32_t hdr_slot;                 // 0 = primary (block 0), 1 = backup (LogBackupFirst)
};

// The durable state block (block 273). Independent of the message area so it survives even when
// the message write keeps failing; read it with a plain `dd` of that one block.
struct boot_log_state_block {
  char magic[8];                 // "SHLOGST1"
  uint32_t version;              // 2
  uint32_t boot_index;
  uint32_t state;
  uint32_t rounds;
  uint32_t write_errors;
  uint32_t panic_attempts;
  uint64_t uptime_ms;
  uint64_t msg_head;
  uint64_t msg_bufx;
  uint32_t msg_size;
  uint32_t reserved;
  /* v2: "最后一步"。硬复位没有"之后"，所以危险动作**之前**就把步骤写成这一块。
   * 它独立于消息区与 header，单块写入，是死后唯一还能读到的东西。 */
  uint32_t step_seq;
  uint32_t step_id;              // 高 16 位=类别，低 16 位=编号
  uint32_t step_arg_lo;
  uint32_t step_arg_hi;
  uint32_t sum;                  // 覆盖 sum 之前的所有字节
};

static uint32_t boot_log_step_seq;
static uint32_t boot_log_step_id;
static uint64_t boot_log_step_arg;

static int boot_log_started;
static uint8_t *boot_log_buffer;          // 1 MiB shadow of the message area (the ring mirror)
static uint8_t *boot_log_panic_buffer;    // 1 MiB scratch for the linear panic dump
static struct boot_log_header *volatile boot_log_live;
static volatile int boot_log_panicked;
/* The header is written last in every round ("Header last so the reader never trusts an
 * incomplete round"), so it doubles as the round's commit record. It lives at file scope
 * because boot_log_prepare/flush_now/mark_boot must be able to commit a round from any
 * thread context (see below). */
static struct boot_log_header boot_log_header_store;
static struct boot_log_state_block boot_log_state_store;
static volatile int boot_log_prepared;
volatile uint32_t boot_log_state, boot_log_rounds, boot_log_errors;
const char *volatile boot_log_open_refusal;
volatile uint64_t boot_log_first_lba;

/* Ring bookkeeping. msg_head counts the bytes this boot appended to the stream area, which is
 * what the v6 reader needs to unwrap it (newest min(head, cap) bytes ending at head % cap). */
static uint64_t msg_head;
static int last_bufx = -1, last_size = -1;
static uint32_t boot_index = 1;
static uint32_t panic_attempts;
static uint64_t commitSeq;   // monotonic over the life of the window, carried across boots
static uint32_t boot_log_slot_used;   // 0 = primary was valid, 1 = recovered from the backup slot
static int boot_log_prev_loaded;       // the previous header was looked at (once per boot)

static uint64_t log_ticks(void) {
  uint64_t t = 0;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
  return t;
}

static uint32_t ticks_per_sec(void) {
  uint64_t f = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return (uint32_t)(f ? f : 19200000);
}

// The message buffer, oldest byte first, NUL-padded to LogMsgBlocks blocks; returns bytes copied.
// Only the panic path uses this: it wants one linear transcript, and it is allowed to be slower
// than the incremental path the writer uses while running.
static uint32_t copy_msgbuf(uint8_t *out) {
  memset(out, 0, LogMsgBlocks * LogBlock);
  struct boot_log_msgbuf *m = msgbufp;
  if (!m || !m->msg_bufc || m->msg_size <= 0) return 0;
  int size = m->msg_size, x = m->msg_bufx;
  if (x < 0 || x >= size) x = 0;
  uint32_t n = 0;
  int i = size > (int)(LogMsgBlocks * LogBlock) ? size - (int)(LogMsgBlocks * LogBlock) : 0;
  for (; i < size && n < LogMsgBlocks * LogBlock; ++i) {
    char c = m->msg_bufc[(x + i) % size];
    if (c) out[n++] = (uint8_t)c;
  }
  return n;
}

// ---------------------------------------------------------------------------------------------
// Header reads: ALWAYS through a full 4 KiB buffer.
//
// native_ufs_log_read() copies blocks*4096 bytes into the caller's buffer and cannot know how big
// that buffer is. The first v6 cut passed a 256-byte struct boot_log_header: the transfer wrote
// 3840 bytes past it, on the writer thread's kernel stack, and the machine panicked right after
// "NativeRamBlock: driver started" (fl07). The write path never showed this because it copies out
// of the caller's buffer instead of into it.
// The mirror image of the read bug: native_ufs_log_write() copies a full block *from* the caller's
// buffer, so passing a 256-byte header (or a 72-byte state block) makes it read 3840 bytes past
// the object. That is only benign while the object happens to be far from a page boundary, so
// every single-block write goes through a zero-filled 4 KiB staging block here.
static int write_block_from(uint64_t rel, const void *src, uint32_t bytes) {
  if (!native_ufs_log_write || !src) return 0;
  static uint8_t block[LogBlock];
  memset(block, 0, sizeof block);
  if (bytes > sizeof block) bytes = sizeof block;
  memcpy(block, src, bytes);
  return native_ufs_log_write(rel, 1, block);
}

static int read_header_slot(uint32_t slot, struct boot_log_header *out) {
  if (!native_ufs_log_read || !out) return 0;
  static uint8_t block[LogBlock];          // 4 KiB, static: never on a kernel stack
  if (!native_ufs_log_read(slot, 1, block)) return 0;
  memset(out, 0, sizeof *out);
  memcpy(out, block, sizeof *out);         // the object is 256 B; keep only what we own
  return 1;
}

// ---------------------------------------------------------------------------------------------
// Header commit protocol (borrowed from tb371fc/package/RootLog: exact predecessor + verify)

#define BOOT_LOG_COMT 0x434f4d54u   // 'COMT'

static uint32_t crc32(const void *data, uint32_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t c = ~0u;
  for (uint32_t i = 0; i < len; ++i) {
    c ^= p[i];
    for (int b = 0; b < 8; ++b) c = (c >> 1) ^ ((c & 1u) ? 0xedb88320u : 0u);
  }
  return ~c;
}

/* CRC over a header with the two fields that are written last forced to zero, so the value can be
 * computed before they are set and re-checked after the block lands. */
static uint32_t header_crc(struct boot_log_header &h) {
  const uint32_t keepCrc = h.hdr_crc, keepComt = h.hdr_commit;
  h.hdr_crc = 0;
  h.hdr_commit = 0;
  const uint32_t c = crc32(&h, (uint32_t)sizeof h);
  h.hdr_crc = keepCrc;
  h.hdr_commit = keepComt;
  return c;
}

/* A slot is usable only if the magic, the commit marker and the CRC all agree. A torn write of a
 * single 4 KiB block therefore reads as "not committed" rather than as plausible garbage. */
static int header_valid(struct boot_log_header &h) {
  if (memcmp(h.magic, "SHLOG001", 8) != 0) return 0;
  if (h.hdr_commit != BOOT_LOG_COMT) return 0;
  if (h.hdr_crc == 0) return 0;
  const uint32_t keep = h.hdr_crc;
  h.hdr_crc = 0;
  const uint32_t c = header_crc(h);
  h.hdr_crc = keep;
  return c == keep;
}

// ---------------------------------------------------------------------------------------------
// State block

static uint32_t state_sum(const struct boot_log_state_block &b) {
  const uint8_t *p = (const uint8_t *)&b;
  uint32_t s = 0;
  for (uint32_t i = 0; i + sizeof(uint32_t) <= (uint32_t)(sizeof b - sizeof b.sum); i += 4) {
    uint32_t v; memcpy(&v, p + i, sizeof v); s += v;
  }
  return s;
}

/* Write and sync the state block. `retries` only matters for the panic path, where the media may
 * still be reeling from whatever killed the box. Returns 1 on a committed block. */
static int boot_log_write_state(uint32_t state, uint32_t retries) {
  if (!boot_log_prepared || !boot_log_live) return 0;
  if (!native_ufs_log_write || !native_ufs_log_sync) return 0;
  struct boot_log_state_block &b = boot_log_state_store;
  memset(&b, 0, sizeof b);
  memcpy(b.magic, "SHLOGST1", 8);
  b.version = 2;
  b.boot_index = boot_index;
  b.state = state;
  b.rounds = boot_log_live->rounds;
  b.write_errors = boot_log_live->write_errors;
  b.panic_attempts = panic_attempts;
  b.uptime_ms = (uint64_t)boot_log_live->uptime_s * 1000u;
  b.msg_head = msg_head;
  b.msg_bufx = msgbufp && msgbufp->msg_bufx > 0 ? (uint64_t)msgbufp->msg_bufx : 0;
  b.msg_size = msgbufp && msgbufp->msg_size > 0 ? (uint32_t)msgbufp->msg_size : 0;
  b.step_seq = boot_log_step_seq;
  b.step_id = boot_log_step_id;
  b.step_arg_lo = (uint32_t)(boot_log_step_arg & 0xffffffffu);
  b.step_arg_hi = (uint32_t)(boot_log_step_arg >> 32);
  b.sum = state_sum(b);
  for (uint32_t attempt = 0; attempt <= retries; ++attempt) {
    if (write_block_from(LogStateFirst, &b, sizeof b) && native_ufs_log_sync()) return 1;
    if (attempt < retries) IOSleep(2);
  }
  boot_log_live->write_errors++;
  return 0;
}

// ---------------------------------------------------------------------------------------------
// Ring message stream

/* Write the whole blocks that carry bytes appended at `from` (stream offset before the append).
 * Every touched block is written once and in full from the shadow buffer, so a wrap in the middle
 * of a block cannot leave half of it stale. */
static int ring_commit(uint64_t from, uint32_t n) {
  const uint32_t cap = LogMsgBlocks * LogBlock;
  if (!n) return 1;
  if (n > cap) { from += n - cap; n = cap; }
  uint32_t blk = (uint32_t)((from % cap) / LogBlock);
  const uint32_t tail = (uint32_t)((from % cap) % LogBlock);
  const uint32_t span = tail + n;
  uint32_t blocks = (span + LogBlock - 1) / LogBlock;
  static uint32_t commits;
  const uint32_t seq = commits++;
  int ok = 1;
  for (uint32_t i = 0; ok && i < blocks; ++i) {
    const uint32_t b = (blk + i) % LogMsgBlocks;
    if (!native_ufs_log_write(LogMsgFirst + b, 1, boot_log_buffer + (uint64_t)b * LogBlock)) ok = 0;
  }
  if (seq < 3) {
    IOLog("[dagu] log commit#%u from=%llu n=%u blk=%u blocks=%u ok=%d\n",
          seq, (unsigned long long)from, n, blk, blocks, ok);
  }
  return ok;
}

/* Copy the bytes appended to the kernel message ring since the previous call into the shadow
 * buffer at msg_head (wrapping as needed), then commit the blocks they landed in.
 * Returns the number of new bytes, or 0 when the ring did not move. */
static uint32_t ring_append(void) {
  struct boot_log_msgbuf *m = msgbufp;
  if (!m || !m->msg_bufc || m->msg_size <= 0) return 0;
  const uint32_t size = (uint32_t)m->msg_size;
  const int bufx = m->msg_bufx;
  if (bufx < 0 || (uint32_t)bufx >= size + 1u) return 0;
  if (bufx == last_bufx && (int)size == last_size) return 0;

  uint32_t n;
  const int firstRound = (last_bufx < 0);
  if (firstRound) {
    /* First round of this boot: take whatever the ring already holds, oldest first. */
    n = (uint32_t)bufx;
    if (n > size) n = size;
    if (n > LogMsgBlocks * LogBlock) n = LogMsgBlocks * LogBlock;
  } else {
    const int delta = (int)bufx - last_bufx;
    n = (uint32_t)((delta >= 0) ? delta : (delta + (int)size));
    if (n > size) n = size;
    /* Lost more than half a ring since the last round: the writer was starved, so record it —
     * a nonzero msg_resyncs is the honest signal that the stream has a hole. */
    if (n > size / 2) boot_log_live->msg_resyncs++;
    if (n > LogMsgBlocks * LogBlock) n = LogMsgBlocks * LogBlock;
  }
  if (!n) { last_bufx = bufx; last_size = (int)size; return 0; }

  /* The newest n bytes end at bufx, so they start here. */
  uint32_t start = (uint32_t)((bufx + size - n) % size);
  /* 首轮跳过 msgbuf 开头的零洞：内核 log_setsize() 把缓冲从默认大小（128 KiB）扩到 1 MiB 时，
   * 会把"旧的空尾"整体旋到前面，于是 [0, old_size-old_bufx) 全是零（实测 126,861 字节）。
   * 那不是日志、也不是我们的错，但照抄会白占 ring 的 12% 空间。 */
  if (firstRound) {
    uint32_t skip = 0;
    while (skip < n && m->msg_bufc[(start + skip) % size] == 0) ++skip;
    if (skip && skip < n) {
      start = (uint32_t)((start + skip) % size);
      n -= skip;
      IOLog("[dagu] log first: skipped %u leading zero bytes from msgbuf\n", skip);
    }
  }
  const uint32_t cap = LogMsgBlocks * LogBlock;
  /* The ring offset and the stream offset must agree on the first round, otherwise the head of
   * the window is never written and reads back as zero padding (the first fl10 window showed
   * 126,861 zero bytes before the transcript). */
  uint64_t head = firstRound ? 0 : msg_head;
  uint32_t written = 0;
  while (written < n) {
    const uint32_t pos = (uint32_t)((start + written) % size);
    uint32_t run = n - written;
    uint32_t to_end = size - pos;
    if (run > to_end) run = to_end;
    uint32_t at = (uint32_t)((head + written) % cap);
    uint32_t to_wrap = cap - at;
    if (run > to_wrap) run = to_wrap;
    memcpy(boot_log_buffer + at, m->msg_bufc + pos, run);
    written += run;
  }
  if (firstRound) {
    IOLog("[dagu] log first: bufx=%d n=%u start=%u head=%llu cap=%u\n",
          bufx, n, start, (unsigned long long)head, cap);
  }
  /* Only advance the bookkeeping once the blocks are really on the media. Before this, a failed
   * commit still moved last_bufx, so the bytes were skipped for good while msg_head kept
   * counting: the first fl10 window had 126,861 never-written bytes at the head of the ring. */
  if (!ring_commit(head, n)) return 0;
  last_bufx = bufx;
  last_size = (int)size;
  msg_head = head + n;
  return n;
}

/* Commit the header through the two-slot protocol.
 *
 *  1. copy the *currently committed* primary header to the backup slot and sync it, so the record
 *     that is about to be superseded survives even if step 2 is torn;
 *  2. form the new header (fields, then CRC, then the COMT marker), write block 0, sync and read
 *     it back for a byte compare.
 *
 * A power cut in 1 leaves the old primary intact; a power cut in 2 leaves the backup intact and
 * the primary failing header_valid(), which boot_log_prepare() falls back from. That is the same
 * guarantee tb371fc/package/RootLog gets from its A/B journal, without moving the reader off
 * block 0. */
static int commit_header(uint32_t state) {
  struct boot_log_header *live = boot_log_live;
  if (!live) return 0;
  live->state = state;
  /* The panic path dumps ONE linear transcript into the same blocks and sets msg_mode=0 with
   * msg_bytes=n. Forcing the ring fields here used to overwrite that: the header then claimed
   * "ring stream" while the blocks held a linear copy, and the decoder printed the transcript
   * twice (2026-12-04, untagged-093840: vfsinit at 57,124 and again at 183,985). */
  if (!boot_log_panicked) {
    live->msg_mode = 1;
    live->msg_head_lo = (uint32_t)(msg_head & 0xffffffffu);
    live->msg_head_hi = (uint32_t)(msg_head >> 32);
    live->msg_written_lo = (uint32_t)(msg_head & 0xffffffffu);
    live->msg_written_hi = (uint32_t)(msg_head >> 32);
    live->msg_bytes = (uint32_t)(msg_head > (uint64_t)LogMsgBlocks * LogBlock
                                     ? (uint64_t)LogMsgBlocks * LogBlock : msg_head);
  }
  live->sys_msg_bytes = msgbufp && msgbufp->msg_size > 0 ? (uint32_t)msgbufp->msg_size : 0;
  live->boot_index = boot_index;
  live->panic_attempts = panic_attempts;

  /* Reads are only safe once the writer thread owns the media (boot_log_prev_loaded). Before
   * that — notably the boot_log_mark_boot() call inside NativeUfs::startRoot — only writes are
   * allowed: the first v6 cut read here and the machine panicked right after
   * "NativeRamBlock: driver started". */
  const int canRead = boot_log_prev_loaded && native_ufs_log_read;

  // 1. Preserve whatever is committed right now into the backup slot.
  static struct boot_log_header backup;
  static uint32_t backupCrc;
  int havePrimary = 0;
  if (canRead && read_header_slot(0, &backup)) {
    havePrimary = header_valid(backup);
  }
  if (havePrimary) {
    backupCrc = backup.hdr_crc;
    if (write_block_from(LogBackupFirst, &backup, sizeof backup) && native_ufs_log_sync()) {
      // Backup is durable; a later failure of the primary still leaves a readable record.
    }
  }

  // 2. Form and write the new primary: fields, CRC, then the COMT marker.
  live->hdr_slot = 0;
  live->hdr_seq_lo = (uint32_t)(commitSeq & 0xffffffffu);
  live->hdr_seq_hi = (uint32_t)(commitSeq >> 32);
  live->hdr_prev_crc = backupCrc;
  live->hdr_commit = BOOT_LOG_COMT;
  live->hdr_crc = header_crc(*live);
  if (!write_block_from(0, live, sizeof *live)) return 0;
  if (!native_ufs_log_sync()) return 0;
  if (canRead) {
    static struct boot_log_header verify;
    if (read_header_slot(0, &verify)) {
      if (memcmp(&verify, live, sizeof verify) != 0 || !header_valid(verify)) return 0;
    }
  }
  backupCrc = live->hdr_crc;
  commitSeq++;
  return 1;
}

// ---------------------------------------------------------------------------------------------
// Window open

/* Open the window and initialise the header. Idempotent, safe from any thread context.
 * Split out of writer() so a stuck thread can commit a round itself: with smp=0 and a
 * `while(1) spins++` breakpoint there is no scheduling point, so the boot_log thread never
 * runs and nothing this boot reaches the window. */
extern "C" int boot_log_prepare(void) {
  if (boot_log_prepared && boot_log_live) return 1;
  if (!boot_log_buffer) boot_log_buffer = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
  if (!boot_log_buffer) return 0;
  uint64_t first = 0, blocks = 0;
  const char *why = "";
  if (!native_ufs_log_open || !native_ufs_log_open(&first, &blocks, &why)) return 0;
  boot_log_first_lba = first;

  struct boot_log_header &h = boot_log_header_store;
  /* NOTE: nothing here may touch the media beyond the window open. boot_log_prepare() runs
   * synchronously inside NativeUfs::startRoot(), and a block *read* from that context (added in
   * the first v6 cut) brought the machine down right after "NativeRamBlock: driver started":
   * the media path is not safe to read until the driver is fully up. The previous header is
   * loaded later, from the writer thread, by boot_log_load_prev(). */
  memset(&h, 0, sizeof h);
  memcpy(h.magic, "SHLOG001", 8);
  h.version = 6;
  h.header_bytes = sizeof h;
  h.boot_id = log_ticks();
  h.first_lba = first;
  h.window_blocks = (uint32_t)blocks;
  h.msg_first = LogMsgFirst;
  h.msg_blocks = LogMsgBlocks;
  h.slot_first = LogMsgFirst + LogMsgBlocks;
  h.slot_blocks = LogSlotBlocks;
  h.slot_count = 0;
  h.msg_mode = 1;
  h.state = StBlank;
  /* Unknown until boot_log_load_prev() runs; 0 means "no index yet for this boot". */
  h.boot_index = 0;
  boot_log_live = &h;
  boot_log_prepared = 1;
  msg_head = 0;
  last_bufx = -1;
  last_size = -1;
  return 1;
}

/* Load the previous boot's committed header. Called from the writer thread only: the read must
 * not happen inside NativeUfs::startRoot (see the note in boot_log_prepare). Picks the primary
 * slot, falls back to the backup when the primary is torn, and inherits the commit sequence so
 * hdr_prev_crc stays a real chain. */
static void boot_log_load_prev(void) {
  if (boot_log_prev_loaded) return;
  boot_log_prev_loaded = 1;
  if (!native_ufs_log_read || !boot_log_live) { boot_index = 1; return; }
  struct boot_log_header prev;
  memset(&prev, 0, sizeof prev);
  int have = 0, used = 0;
  if (read_header_slot(0, &prev) && header_valid(prev)) have = 1;
  if (!have && read_header_slot(LogBackupFirst, &prev) && header_valid(prev)) { have = 1; used = 1; }
  boot_log_slot_used = (uint32_t)used;
  if (!have) { boot_index = 1; return; }
  commitSeq = ((uint64_t)prev.hdr_seq_hi << 32) | prev.hdr_seq_lo;
  boot_index = prev.boot_index + 1;
  struct boot_log_header *live = boot_log_live;
  live->boot_index = boot_index;
  live->prev_boot_lo = (uint32_t)(prev.boot_id & 0xffffffffu);
  live->prev_boot_hi = (uint32_t)(prev.boot_id >> 32);
  live->prev_state = prev.state;
  live->prev_uptime_s = prev.uptime_s;
}

// ---------------------------------------------------------------------------------------------
// Slot area (CrashDump)

/* Copy one caller-supplied record into the unused slot area and commit the header that
 * describes it, then sync. Called by package/CrashDump.cpp with a userspace crash report:
 * the report becomes part of the same plaintext window the message log already uses, so a
 * TWRP `dd` of the window carries it out of a boot loop the network cannot reach.
 * The message area is never touched here (slot_first = LogMsgFirst + LogMsgBlocks = 257,
 * slot_blocks = 16), and the header is written last so a reader never trusts a half write. */
extern "C" int boot_log_slot_publish(const void *buf, uint32_t bytes, uint32_t payload_bytes,
                                     const char *tag, uint32_t *blocks_out) {
  if (!buf || !bytes) return 0;
  if (!boot_log_prepare()) return 0;
  struct boot_log_header *live = boot_log_live;
  if (!live || !native_ufs_log_write || !native_ufs_log_sync) return 0;
  const uint32_t slotFirst = (uint32_t)live->slot_first;
  const uint32_t slotBlocks = live->slot_blocks ? live->slot_blocks : LogSlotBlocks;
  uint32_t blocks = (bytes + LogBlock - 1) / LogBlock;
  if (blocks > slotBlocks) blocks = slotBlocks;
  const uint8_t *src = (const uint8_t *)buf;
  int ok = 1;
  for (uint32_t at = 0; ok && at < blocks; ++at) {
    const uint32_t done = at * LogBlock;
    const uint32_t left = (done < bytes) ? bytes - done : 0;
    if (!write_block_from(slotFirst + at, src + done, left < LogBlock ? left : LogBlock)) ok = 0;
  }
  if (!ok) { live->write_errors++; return 0; }
  live->slot_count = 1;
  live->slots_written = blocks;
  live->diag_first = slotFirst;   // the slot area is the diagnostic area for this boot
  live->diag_bytes = payload_bytes;
  if (tag) {
    uint32_t at = 0;
    for (; tag[at] && at + 1 < sizeof live->tag; ++at) live->tag[at] = tag[at];
    live->tag[at] = 0;
  }
  if (!native_ufs_log_write(0, 1, live)) { live->write_errors++; return 0; }
  if (!native_ufs_log_sync()) { live->write_errors++; return 0; }
  if (blocks_out) *blocks_out = blocks;
  return 1;
}

/* Commit one round from the calling thread: the pending message delta, then the header, then a
 * sync. Used by the writer and by anything that has to make progress while the writer is stuck. */
/* 记录"即将做什么"，并立刻把状态块写到盘上（单块 + sync）。
 *
 * 为什么需要它：硬复位（总线挂死/看门狗）没有"之后"，任何"事后 flush"都追不上。
 * 唯一可靠的做法是在**动手之前**把步骤落到一块独立的介质上；消息区丢了、header 没提交，
 * 这一块仍然读得到，于是死后再去看 state 就能知道"最后一步是什么"。
 *
 * 由 GPU user client 在每个入口/方法前调用；未 prepare 时立即返回 0（不阻塞任何人）。 */
extern "C" int boot_log_step(uint32_t id, uint64_t arg) {
  if (!boot_log_prepared && !boot_log_prepare()) return 0;
  boot_log_step_id = id;
  boot_log_step_arg = arg;
  ++boot_log_step_seq;
  return boot_log_write_state(boot_log_live ? boot_log_live->state : 2, 0);
}

/* 存储遥测（NativeUfs.cpp 导出）。weak：host/无 UFS 构建里不存在时跳过。 */
extern "C" volatile uint64_t native_ufs_store_rd_ops __attribute__((weak));
extern "C" volatile uint64_t native_ufs_store_wr_ops __attribute__((weak));
extern "C" volatile uint64_t native_ufs_store_rd_errs __attribute__((weak));
extern "C" volatile uint64_t native_ufs_store_wr_errs __attribute__((weak));
extern "C" volatile uint64_t native_ufs_store_param_errs __attribute__((weak));
extern "C" volatile uint64_t native_ufs_store_max_ticks __attribute__((weak));

extern "C" int boot_log_flush_now(void) {
  if (!boot_log_prepare()) return 0;
  struct boot_log_header *live = boot_log_live;
  if (!live || !native_ufs_log_write || !native_ufs_log_sync) return 0;
  const uint32_t n = ring_append();
  live->rounds++;
  if (!n && !live->rounds) return 0;
  if (!commit_header(StRoundCommitted)) { live->write_errors++; return 0; }
  return native_ufs_log_sync() ? 1 : 0;
}

/* Startup anchor: make this boot's window distinguishable the moment the kernel starts,
 * instead of only when the writer first gets scheduled. state=1 / rounds=0 means "boot
 * started, no round committed yet", which the reader can report honestly. */
extern "C" void boot_log_mark_boot(void) {
  if (!boot_log_prepare() || !native_ufs_log_write) return;
  struct boot_log_header *live = boot_log_live;
  if (!live) return;
  live->state = StBootStarted;
  live->rounds = 0;
  live->msg_bytes = 0;
  (void)commit_header(StBootStarted);
  (void)native_ufs_log_sync();
  (void)boot_log_write_state(StBootStarted, 0);
}

// ---------------------------------------------------------------------------------------------
// Writer

static void writer(void *arg, wait_result_t result) {
  (void)arg; (void)result;
  thread_set_thread_name(current_thread(), "boot_log");
  boot_log_state = 1;
  while (!boot_log_prepare()) {
    if (boot_log_prepared) {boot_log_state = 3; return;}
    IOSleep(1000);
  }
  struct boot_log_header &h = boot_log_header_store;
  boot_log_state = 2;
  /* Now it is safe to read the media: the driver is up and this is our own thread. */
  IOSleep(200);
  boot_log_load_prev();
  uint32_t errors = 0;
  uint32_t backoff = LogPeriodMs;
  const uint32_t f = ticks_per_sec();
  const uint64_t start = log_ticks();
  uint64_t nextState = 0, nextBeat = 0;
  // dagu-watch=1: a heartbeat every five seconds. The writer only commits when the ring changed,
  // so without one a boot that stops printing leaves the window frozen at its last line and there
  // is no way to tell a quiet kernel from a hung one.
  uint32_t watch = 0;
  (void)PE_parse_boot_argn("dagu-watch", &watch, sizeof watch);
  /* dagu-log-period-ms: writer 周期（默认 400ms）。硬复位时最多丢这���段；
   * 定位死机点时可调到 100ms，代价是后台 I/O 变多。 */
  uint32_t periodMs = LogPeriodMs;
  {
    uint32_t arg = 0;
    if (PE_parse_boot_argn("dagu-log-period-ms", &arg, sizeof arg) && arg >= 50 && arg <= 5000) {
      periodMs = arg;
    }
  }
  for (;;) {
    if (boot_log_panicked) return;
    const uint64_t began = log_ticks();
    const uint64_t ms = (began - start) * 1000ull / f;
    h.uptime_s = (uint32_t)(ms / 1000ull);
    h.boot_index = boot_index;
    h.panic_attempts = panic_attempts;
    h.write_errors = errors;

    /* The durable state block, once a second: cheap, independent of the message area, and the
     * only thing that proves how far a boot that later died actually got. */
    if (ms >= nextState) {
      nextState = ms + LogStateMs;
      (void)boot_log_write_state(h.state ? h.state : StRoundCommitted, 0);
    }
    if (watch) {
      const uint64_t seconds = ms / 1000ull;
      if (seconds >= nextBeat) {
        nextBeat = seconds + 5;
        /* 带上存储遥测：ops 正常增长而 errs 恒为 0 ⇒ 存储健康（死机时 EIO 只是陪葬）；
         * errs 增长或 max 明显变大 ⇒ 存储先坏（或死前已经变慢）。 */
        if (&native_ufs_store_rd_ops) {
          uint64_t max_ns = 0;
          absolutetime_to_nanoseconds((uint64_t)native_ufs_store_max_ticks, &max_ns);
          IOLog("[dagu] beat t=%llu rounds=%u head=%llu store: rd=%llu wr=%llu err=%llu/%llu/%llu max=%lluus\n",
                (unsigned long long)seconds, h.rounds, (unsigned long long)msg_head,
                (unsigned long long)native_ufs_store_rd_ops,
                (unsigned long long)native_ufs_store_wr_ops,
                (unsigned long long)native_ufs_store_rd_errs,
                (unsigned long long)native_ufs_store_wr_errs,
                (unsigned long long)native_ufs_store_param_errs,
                (unsigned long long)(max_ns / 1000ull));
        } else {
          IOLog("[dagu] beat t=%llu rounds=%u head=%llu\n", (unsigned long long)seconds,
                h.rounds, (unsigned long long)msg_head);
        }
      }
    }

    const uint32_t n = ring_append();
    if (!n) { IOSleep(periodMs); continue; }
    if (watch && h.rounds == 0) {
      IOLog("[dagu] log first round: n=%u head=%llu bufx=%d size=%d\n", n,
            (unsigned long long)msg_head, msgbufp ? msgbufp->msg_bufx : -1,
            msgbufp ? msgbufp->msg_size : -1);
    }
    h.rounds++;
    int ok = commit_header(StRoundCommitted);
    if (ok) ok = native_ufs_log_sync() ? 1 : 0;
    if (!ok) {
      errors++;
      boot_log_errors = errors;
      h.write_errors = errors;
      boot_log_state = 3;
      /* Back off instead of giving up: one flaky write must not stop logging for the rest of
       * the boot (v5 returned after LogMaxErrors and left state=3 forever). */
      if (backoff < LogMaxBackoffMs) backoff *= 2;
      if (backoff > LogMaxBackoffMs) backoff = LogMaxBackoffMs;
      IOSleep(backoff);
      continue;
    }
    errors = 0;
    backoff = LogPeriodMs;
    boot_log_state = 2;
    IOSleep(periodMs);
  }
}

// ---------------------------------------------------------------------------------------------
// Panic path: two-phase, every write checked.

/* Phase A: put "panic entered" on disk in a single 4 KiB block, retried. This is the only step
 * that must succeed for the reader to know a panic happened at all; it does not depend on the
 * message area, which may be exactly what is failing. */
static void panic_record_enter(void) {
  for (uint32_t attempt = 1; attempt <= LogPanicRetries; ++attempt) {
    panic_attempts = attempt;
    if (boot_log_write_state(StPanicEntering, 0)) return;
    IOSleep(5);
  }
}

// Called by the panic screen: the message buffer with the panic text appended, then a state-5
// header. Only the first call writes; a panic before the writer opened its window writes nothing.
extern "C" void boot_log_panic_flush(void) {
  static volatile int done;
  if (done) return;
  /* The writer may never have been scheduled (smp=0, no scheduling point in the failing thread),
   * in which case boot_log_live is still NULL and a panic before this point used to write nothing
   * at all. Open the window here instead. */
  if (!boot_log_live && !boot_log_prepare()) return;
  struct boot_log_header *live = boot_log_live;
  if (!live || !boot_log_panic_buffer || !&native_ufs_log_panic || !native_ufs_log_panic()) return;
  done = 1;
  boot_log_panicked = 1;

  /* Phase A must land before anything else touches the media. */
  panic_record_enter();

  uint32_t n = copy_msgbuf(boot_log_panic_buffer);
  const uint32_t cap = LogMsgBlocks * LogBlock;
  // Append the panic state line so the decoder shows when the writer died.
  {
    char line[200];
    int len = snprintf(line, sizeof line, "\n[boot_log] panic flush: round %u, uptime %us, attempts %u\n",
                       live->rounds, live->uptime_s, panic_attempts);
    if (len > 0) {
      uint32_t l = (uint32_t)len;
      if (n > cap - l - 64) {uint32_t drop = n - (cap - l - 64); memmove(boot_log_panic_buffer, boot_log_panic_buffer + drop, n - drop); n -= drop;}
      memcpy(boot_log_panic_buffer + n, line, l);
      n += l;
    }
  }
  // Write the message area linearly and flip the header back to linear mode: the reader then
  // shows exactly the transcript that includes the panic tail.
  const uint32_t msgBlocks = n ? (n + LogBlock - 1) / LogBlock : 0;
  int ok = 1;
  for (uint32_t at = 0; ok && at < msgBlocks;) {
    uint32_t chunk = msgBlocks - at;
    if (chunk > 32) chunk = 32;
    if (chunk > LogMsgBlocks - at) chunk = LogMsgBlocks - at;
    if (!native_ufs_log_write(LogMsgFirst + at, chunk, boot_log_panic_buffer + (uint64_t)at * LogBlock)) ok = 0;
    at += chunk;
  }
  live->msg_mode = 0;
  live->msg_bytes = n;
  live->panic_attempts = panic_attempts;
  if (ok) ok = commit_header(StPanicFlushed);
  if (ok) ok = native_ufs_log_sync() ? 1 : 0;
  if (!ok) { live->write_errors++; live->state = StPanicEntering; (void)commit_header(StPanicEntering); }
  (void)boot_log_write_state(ok ? StPanicFlushed : StPanicEntering, LogPanicRetries);
}

// dagu: second flush, after the panic header, reason and backtrace have been written
// into debug_buf (osfmk/kern/debug.c keeps that buffer alive without a DT pram region).
extern "C" char *debug_buf_base;
extern "C" char *debug_buf_ptr;

extern "C" void boot_log_panic_flush_text(int phase) {
  static volatile int flushed;
  struct boot_log_header *live = boot_log_live;
  if (!live || !boot_log_panic_buffer || !&native_ufs_log_panic) return;
  if (flushed && phase <= flushed) return;   // later phases overwrite earlier ones
  if (!native_ufs_log_panic()) return;
  flushed = phase;
  boot_log_panicked = 1;
  const uint32_t cap = LogMsgBlocks * LogBlock;
  uint32_t n = copy_msgbuf(boot_log_panic_buffer);
  // The panic text channel: panic header, reason and the frame-pointer backtrace.
  const char *text = nullptr;
  uint32_t textLen = 0;
  if (debug_buf_base && debug_buf_ptr && debug_buf_ptr > debug_buf_base) {
    uint32_t len = (uint32_t)(debug_buf_ptr - debug_buf_base);
    const uint32_t keep = 16 * 1024;
    text = debug_buf_base;
    if (len > keep) {
      text += len - keep;   // newest text wins
      len = keep;
    }
    textLen = len;
  }
  char head[80], mark[200];
  int hl = snprintf(head, sizeof head, "\n[boot_log] panic text (%u bytes):\n", textLen);
  if (hl < 0) hl = 0;
  int ml = snprintf(mark, sizeof mark, "\n[boot_log] panic flush: phase %d, round %u, uptime %us, attempts %u\n",
                    phase, live->rounds, live->uptime_s, panic_attempts);
  if (ml < 0) ml = 0;
  uint32_t extra = (uint32_t)hl + textLen + (uint32_t)ml;
  if (n + extra > cap) {
    uint32_t drop = n + extra - cap;
    if (drop > n) drop = n;
    memmove(boot_log_panic_buffer, boot_log_panic_buffer + drop, n - drop);
    n -= drop;
  }
  memcpy(boot_log_panic_buffer + n, head, (uint32_t)hl);
  n += (uint32_t)hl;
  if (textLen) {
    memcpy(boot_log_panic_buffer + n, text, textLen);
    n += textLen;
  }
  memcpy(boot_log_panic_buffer + n, mark, (uint32_t)ml);
  n += (uint32_t)ml;
  const uint32_t msgBlocks = n ? (n + LogBlock - 1) / LogBlock : 0;
  int ok = 1;
  for (uint32_t at = 0; ok && at < msgBlocks;) {
    uint32_t chunk = msgBlocks - at;
    if (chunk > 32) chunk = 32;
    if (chunk > LogMsgBlocks - at) chunk = LogMsgBlocks - at;
    if (!native_ufs_log_write(LogMsgFirst + at, chunk, boot_log_panic_buffer + (uint64_t)at * LogBlock)) ok = 0;
    at += chunk;
  }
  live->msg_mode = 0;
  live->msg_bytes = n;
  live->panic_attempts = panic_attempts;
  if (ok) ok = commit_header(StPanicTextFlushed);
  if (ok) ok = native_ufs_log_sync() ? 1 : 0;
  if (!ok) { live->write_errors++; live->state = StPanicFlushed; (void)commit_header(StPanicFlushed); }
  (void)boot_log_write_state(ok ? StPanicTextFlushed : StPanicFlushed, LogPanicRetries);
}

// Called by the board page's monitor once a second; starts the writer when log=1.
extern "C" void boot_log_tick(unsigned now) {
  (void)now;
  if (boot_log_started) return;
  boot_log_started = 1;
  // dagu-dump-crashes=1: arm the crash-report copier before the log=1 test, because it
  // writes the slot area (and opens the window itself) whether or not the message writer
  // runs. package/CrashDump.cpp waits for uptime 60 s and runs once.
  if (&crash_dump_tick && crash_dump_tick) crash_dump_tick(0);
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("log", &mode, sizeof mode) || mode != 1) return;
  if (!&native_ufs_log_open || !&native_ufs_log_write || !&native_ufs_log_sync) return;
  boot_log_buffer = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
  if (!boot_log_buffer) return;
  boot_log_panic_buffer = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
  if (!boot_log_panic_buffer) return;
  thread_t thread;
  if (kernel_thread_start(writer, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
