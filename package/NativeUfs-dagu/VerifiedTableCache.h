// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Bounded cache of verified-root hash table pages.
//
// A window's hash table (one SHA-256 per 4096-byte image block, 128 entries per 4096-byte table page) is authenticated once
// against the owner-signed header while its pages are hashed; only those page hashes stay in memory (read-only). A block
// verification takes its table entry from a cached table page, or reads that page from the table object on LUN 0, checks it
// against the kept page hash and caches it. A table page that does not match is never cached and its blocks are refused.
#include "types.h"
//
// The cache is preallocated and wired: a fill allocates nothing and reads through the transport directly, never through a
// window device, so a page-in under memory pressure cannot wait on pageout or on a verified read of itself. The cache lock is
// not held across the read; a request that needs a page another request is filling sleeps until that fill ends.
//
// Ops supplies lock (), unlock (), sleep (event) (drops and retakes the lock), wakeup (event),
// readPage (table, page, dst) (one 4096-byte read, true on success) and sha256 (data, bytes, out) (true on success).
struct VrootTable {
  const UINT8 *pageHashes;   // SHA-256 of each table page (its table bytes only for the last one); read-only
  UINT32 *where;             // cache entry + 1 that holds each table page, 0 for none; guarded by the cache lock
  UINT64 tableBytes;         // block count * 32
  UINT64 pages;              // table pages
  UINT64 firstLba;           // LUN 0 block of the first table page
};

enum : UINT32 { kVrootEmpty = 0, kVrootFilling = 1, kVrootValid = 2 };
struct VrootCacheEntry {
  const VrootTable *table;
  UINT64 page;
  UINT64 used;               // LRU stamp; 0 while empty
  UINT32 state;
};
// Counters change under the cache lock; the board's log reads them without it.
struct VrootCacheStats {
  UINT64 hits;               // entries served from a cached table page
  UINT64 misses;             // lookups that found no cached page and started a fill
  UINT64 reads;              // table page reads that completed
  UINT64 evictions;          // cached pages replaced by another
  UINT64 waits;              // sleeps for a page another request was filling, or for a free entry
  UINT64 failures;           // fills refused: read error or a page that does not match its kept hash
};
struct VrootTableCache {
  UINT8 *pages;              // count * 4096 bytes
  VrootCacheEntry *entries;
  UINT32 count;
  UINT64 clock;
  VrootCacheStats stats;
};

static inline bool vrootSame (const UINT8 *a, const UINT8 *b, UINTN n)
{
  UINT8 diff = 0;
  for (UINTN i = 0; i < n; ++i) diff |= a[i] ^ b[i];
  return diff == 0;
}

// Copies the table entry of `block` to `hash`. False when the block is outside the table or its table page cannot be read or
// does not match its kept hash; the caller then refuses the block.
template <class Ops>
static bool vrootTableEntry (VrootTableCache &cache, Ops &ops, const VrootTable &table, UINT64 block, UINT8 hash[32])
{
  if (!cache.count || block >= table.tableBytes / 32) return false;
  const UINT64 page = block / 128, at = (block % 128) * 32;
  if (page >= table.pages) return false;
  ops.lock ();
  for (;;) {
    const UINT32 held = table.where[page];
    if (held) {
      VrootCacheEntry &entry = cache.entries[held - 1];
      if (entry.state == kVrootValid) {
        entry.used = ++cache.clock;
        memcpy (hash, cache.pages + UINT64 (held - 1) * 4096 + at, 32);
        ++cache.stats.hits;
        ops.unlock ();
        return true;
      }
      ++cache.stats.waits;
      ops.sleep (&entry);
      continue;
    }
    // The least recently used entry that is not being filled; empty entries (stamp 0) go first.
    UINT32 victim = UINT32_MAX;
    UINT64 oldest = UINT64_MAX;
    for (UINT32 i = 0; i < cache.count; ++i) {
      const VrootCacheEntry &entry = cache.entries[i];
      if (entry.state != kVrootFilling && entry.used < oldest) { oldest = entry.used; victim = i; if (!oldest) break; }
    }
    if (victim == UINT32_MAX) {
      ++cache.stats.waits;
      ops.sleep (&cache);
      continue;
    }
    VrootCacheEntry &entry = cache.entries[victim];
    if (entry.state == kVrootValid) {
      entry.table->where[entry.page] = 0;
      ++cache.stats.evictions;
    }
    entry.table = &table;
    entry.page = page;
    entry.used = 0;
    entry.state = kVrootFilling;
    table.where[page] = victim + 1;
    ++cache.stats.misses;
    ops.unlock ();

    UINT8 *data = cache.pages + UINT64 (victim) * 4096;
    const UINT64 left = table.tableBytes - page * 4096;
    const UINTN bytes = left < 4096 ? static_cast<UINTN> (left) : 4096;
    UINT8 digest[32];
    const bool read = ops.readPage (table, page, data);
    const bool ok = read && ops.sha256 (data, bytes, digest) && vrootSame (digest, table.pageHashes + page * 32, 32);

    ops.lock ();
    if (read) ++cache.stats.reads;
    if (ok) {
      entry.state = kVrootValid;
      entry.used = ++cache.clock;
      memcpy (hash, data + at, 32);
    } else {
      table.where[page] = 0;
      entry.table = nullptr;
      entry.used = 0;
      entry.state = kVrootEmpty;
      ++cache.stats.failures;
    }
    ops.wakeup (&entry);
    ops.wakeup (&cache);
    ops.unlock ();
    return ok;
  }
}

// Forgets every page of `table` before its storage is released. No request may use the table any more.
template <class Ops>
static VOID vrootTableDrop (VrootTableCache &cache, Ops &ops, const VrootTable &table)
{
  ops.lock ();
  for (UINT32 i = 0; i < cache.count; ++i) {
    VrootCacheEntry &entry = cache.entries[i];
    while (entry.table == &table && entry.state == kVrootFilling) ops.sleep (&entry);
    if (entry.table == &table) {
      table.where[entry.page] = 0;
      entry.table = nullptr;
      entry.used = 0;
      entry.state = kVrootEmpty;
    }
  }
  ops.wakeup (&cache);
  ops.unlock ();
}

#ifdef VERIFIED_ROOT_H
// vr_verify_block for a view without its whole table (view.hashes null): the same length and digest check on the block's entry
// from its authenticated table page. VR_HASH_TABLE when that page is refused.
template <class Ops>
static int vrootVerifyBlock (VrootTableCache &cache, Ops &ops, const VrootTable &table, const struct vr_view &view,
                             UINT64 index, const VOID *data, UINTN length, const struct vr_crypto *crypto)
{
  UINT8 entry[32];
  if (view.hashes || index >= view.block_count) return VR_BLOCK;
  if (!vrootTableEntry (cache, ops, table, index, entry)) return VR_HASH_TABLE;
  struct vr_view one = view;
  one.hashes = entry;
  one.image_bytes = view.image_bytes - index * VR_BLOCK_BYTES;
  one.block_count = 1;
  return vr_verify_block (&one, 0, data, length, crypto);
}
#endif
