// SPDX-License-Identifier: BSD-2-Clause-Patent
// BootLog minimal: persistent kernel message log on UFS.
// Writes msgbufp (the kernel message buffer dmesg reads) to the log window every 2 s;
// the panic path flushes the buffer with the panic text appended. The format matches
// sheng's read-sheng-log.py --decode (header v5, message area at blocks 1..32).
// Only the writer and the message stream are kept; text slots, export and diagnostics
// are not in this minimal version.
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
extern "C" int native_ufs_log_sync(void) __attribute__((weak_import));
extern "C" int native_ufs_log_panic(void) __attribute__((weak_import));

// The kernel message buffer (bsd/sys/msgbuf.h); only these leading fields are read.
struct boot_log_msgbuf {int msg_magic, msg_size, msg_bufx, msg_bufr; char *msg_bufc;};
extern struct boot_log_msgbuf *msgbufp;

enum {
  LogBlock = 4096,
  LogMsgFirst = 1,
  LogMsgBlocks = 256,   // 1 MiB: MAX_MSG_BSIZE (bsd/sys/msgbuf.h:68) is the kernel cap;
                        // a larger msgbuf boot-arg is rejected with EINVAL and leaves the
                        // 128 KiB static default in place.

  LogPeriodMs = 400,    // 1 MiB every round at 50 ms would be 20 MB/s of forced-unit writes;
                        // 400 ms keeps the media traffic the 32-block version had.
  LogMaxErrors = 3,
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
};

static int boot_log_started;
static uint8_t *boot_log_buffer;
static uint8_t *boot_log_panic_buffer;
static struct boot_log_header *volatile boot_log_live;
static volatile int boot_log_panicked;
volatile uint32_t boot_log_state, boot_log_rounds, boot_log_errors;
const char *volatile boot_log_open_refusal;
volatile uint64_t boot_log_first_lba;

static uint64_t log_ticks(void) {
  uint64_t t = 0;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
  return t;
}

// The message buffer, oldest byte first, NUL-padded to LogMsgBlocks blocks; returns bytes copied.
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

static void writer(void *arg, wait_result_t result) {
  (void)arg; (void)result;
  thread_set_thread_name(current_thread(), "boot_log");
  uint64_t first = 0, blocks = 0;
  const char *why = "";
  boot_log_state = 1;
  // The window exists once NativeUfs has read the root layout.
  while (!native_ufs_log_open(&first, &blocks, &why)) {
    if (strcmp(why, "no root layout")) {boot_log_open_refusal = why; boot_log_state = 3; return;}
    IOSleep(1000);
  }
  boot_log_first_lba = first;
  static struct boot_log_header h;
  memset(&h, 0, sizeof h);
  memcpy(h.magic, "SHLOG001", 8);
  h.version = 5;
  h.header_bytes = sizeof h;
  h.boot_id = log_ticks();
  h.first_lba = first;
  h.window_blocks = (uint32_t)blocks;
  h.msg_first = LogMsgFirst;
  h.msg_blocks = LogMsgBlocks;
  h.slot_first = LogMsgFirst + LogMsgBlocks;
  h.slot_blocks = 16;
  h.slot_count = 0;
  h.msg_mode = 0;  // linear: the whole message area is written each round
  boot_log_live = &h;
  boot_log_state = 2;
  uint32_t errors = 0;
  uint64_t f = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
  if (!f) f = 19200000;
  const uint64_t start = log_ticks();
  int lastBufx = -1, lastSize = -1;
  // dagu-watch=1: a heartbeat every five seconds. The writer only flushes when the ring changed,
  // so without one a boot that stops printing leaves the window frozen at its last line and there
  // is no way to tell a quiet kernel from a hung one.
  uint32_t watch = 0;
  (void)PE_parse_boot_argn("dagu-watch", &watch, sizeof watch);
  uint64_t nextBeat = 0;
  for (;;) {
    if (boot_log_panicked) return;
    const uint64_t began = log_ticks();
    h.uptime_s = (uint32_t)((began - start) / f);
    h.rounds++;
    if (watch) {
      const uint64_t seconds = (began - start) / f;
      if (seconds >= nextBeat) {
        nextBeat = seconds + 5;
        IOLog("[dagu] beat t=%llu rounds=%u\n", (unsigned long long)seconds, h.rounds);
      }
    }
    // Nothing was added to the ring since the last round, so the linear copy would be byte for byte
    // the same: skip the writes and the cache flush (the whole transcript shifts whenever a byte is
    // appended, so a changed buffer is always rewritten in full).
    const int bufx = msgbufp ? msgbufp->msg_bufx : -1;
    const int msize = msgbufp ? msgbufp->msg_size : -1;
    if (bufx == lastBufx && msize == lastSize) {IOSleep(LogPeriodMs); continue;}
    lastBufx = bufx;
    lastSize = msize;
    int ok = 1;
    // Message buffer: copy and write the blocks that carry bytes. 32 blocks (128 KiB) per call keeps
    // one transfer at the size the store has always handled; the round ends with one cache flush.
    uint32_t n = copy_msgbuf(boot_log_buffer);
    h.msg_bytes = n;
    const uint32_t msgBlocks = n ? (n + LogBlock - 1) / LogBlock : 0;
    for (uint32_t at = 0; ok && at < msgBlocks;) {
      uint32_t chunk = msgBlocks - at;
      if (chunk > 32) chunk = 32;
      if (chunk > LogMsgBlocks - at) chunk = LogMsgBlocks - at;
      if (!native_ufs_log_write(LogMsgFirst + at, chunk, boot_log_buffer + (uint64_t)at * LogBlock)) ok = 0;
      at += chunk;
    }
    // Header last so the reader never trusts an incomplete round.
    h.state = ok ? 2 : 3;
    h.write_errors = errors;
    if (ok && !native_ufs_log_write(0, 1, &h)) ok = 0;
    if (ok && !native_ufs_log_sync()) ok = 0;
    if (!ok) {
      if (++errors >= LogMaxErrors) {boot_log_errors = errors; boot_log_state = 3; return;}
    } else {
      errors = 0;
    }
    IOSleep(LogPeriodMs);
  }
}

// Called by the panic screen: the message buffer with the panic text appended, then a
// state-5 header. Only the first call writes; a panic before the writer opened its
// window writes nothing.
extern "C" void boot_log_panic_flush(void) {
  static volatile int done;
  struct boot_log_header *live = boot_log_live;
  if (done || !live || !boot_log_panic_buffer || !&native_ufs_log_panic || !native_ufs_log_panic()) return;
  done = 1;
  boot_log_panicked = 1;
  uint32_t n = copy_msgbuf(boot_log_panic_buffer);
  const uint32_t cap = LogMsgBlocks * LogBlock;
  // Append the panic state line so the decoder shows when the writer died.
  {
    uint64_t f = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f) f = 19200000;
    char line[200];
    int len = snprintf(line, sizeof line, "\n[boot_log] panic flush: round %u, uptime %us\n",
                       live->rounds, live->uptime_s);
    if (len > 0) {
      uint32_t l = (uint32_t)len;
      if (n > cap - l - 64) {uint32_t drop = n - (cap - l - 64); memmove(boot_log_panic_buffer, boot_log_panic_buffer + drop, n - drop); n -= drop;}
      memcpy(boot_log_panic_buffer + n, line, l);
      n += l;
    }
  }
  // Write the message area and the state-5 header.
  const uint32_t msgBlocks = n ? (n + LogBlock - 1) / LogBlock : 0;
  for (uint32_t at = 0; at < msgBlocks;) {
    uint32_t chunk = msgBlocks - at;
    if (chunk > LogMsgBlocks - at) chunk = LogMsgBlocks - at;
    native_ufs_log_write(LogMsgFirst + at, chunk, boot_log_panic_buffer + (uint64_t)at * LogBlock);
    at += chunk;
  }
  live->msg_bytes = n;
  live->state = 5;
  native_ufs_log_write(0, 1, live);
  native_ufs_log_sync();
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
  int ml = snprintf(mark, sizeof mark, "\n[boot_log] panic flush: phase %d, round %u, uptime %us\n",
                    phase, live->rounds, live->uptime_s);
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
  for (uint32_t at = 0; at < msgBlocks;) {
    uint32_t chunk = msgBlocks - at;
    if (chunk > LogMsgBlocks - at) chunk = LogMsgBlocks - at;
    native_ufs_log_write(LogMsgFirst + at, chunk, boot_log_panic_buffer + (uint64_t)at * LogBlock);
    at += chunk;
  }
  live->msg_bytes = n;
  live->state = 6;
  live->slots_written = (uint32_t)phase;
  native_ufs_log_write(0, 1, live);
  native_ufs_log_sync();
}

// Called by the board page's monitor once a second; starts the writer when log=1.
extern "C" void boot_log_tick(unsigned now) {
  (void)now;
  if (boot_log_started) return;
  boot_log_started = 1;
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
