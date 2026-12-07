// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Shared production parser. Requires hostRead4k, SHA256, diagnostics and C memory primitives.
#include "types.h"
// ---- LUN 0 GPT and the root-image manifest -------------------------------------------------
struct RootWindow {
  CHAR8 name[32];
  UINT64 offset;   // bytes from the start of the userdata partition
  UINT64 size;     // bytes
  UINT8 sha256[32];
};

struct RootLayout {
  UINT64 userdataFirst, userdataLast;   // 4096-byte LBAs on LUN 0
  UINT64 imageBytes;                    // size of the flashed root image from the manifest (0 when none)
  UINT64 gptEntriesLba;                 // GPT facts recorded for the persistent store's before/after comparison
  UINT32 gptHeaderCrc, gptEntriesCrc, gptEntryCount;
  UINT32 windows;
  RootWindow window[4];
  UINT32 objects;                       // version 2: data the kernel reads itself (policy tables, firmware)
  RootWindow object[4];
  UINT32 manifestStatus;                // 0 ok, 1 no manifest magic, 2 bad version/count, 3 hash, 4 bounds, 5 names, 6 overlap, 7 attributes
  UINT32 magic0, magic1;                // first 8 bytes of the partition's first block
  UINT32 ext4Magic;                     // 16 bits at byte 1080 of the partition (0xef53 on Linux ext4)
  UINT32 ext4Blocks;                    // s_blocks_count_lo at byte 1028
};

static UINT8 gScratch[kDataMax];

static UINT32 le32 (const UINT8 *at)
{
  return UINT32 (at[0]) | (UINT32 (at[1]) << 8) | (UINT32 (at[2]) << 16) | (UINT32 (at[3]) << 24);
}

static UINT64 le64 (const UINT8 *at)
{
  return UINT64 (le32 (at)) | (UINT64 (le32 (at + 4)) << 32);
}

// GPT uses the reflected IEEE CRC32 polynomial. The header CRC field is zero
// during its own checksum; array CRC covers exactly count * entrySize bytes.
static UINT32 rootCrc32 (const UINT8 *data, UINTN bytes, bool header = false)
{
  UINT32 crc = 0xffffffffU;
  for (UINTN i = 0; i < bytes; ++i) {
    crc ^= header && i >= 16 && i < 20 ? 0 : data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}

static bool rootEntryUsed (const UINT8 *entry)
{
  UINT8 used = 0;
  for (unsigned i = 0; i < 16; ++i) used |= entry[i];
  return used != 0;
}

// Find the partition named "userdata" in LUN 0's primary GPT (4096-byte sectors), then read the
// manifest at its first block. Read-only. Returns false only if the GPT itself is unusable.
static bool findRootLayout (RootLayout *layout, const CHAR8 **why)
{
  gRootDiagnostic.stage = "GPT header";
  bzero (layout, sizeof (*layout));
  if (hostRead4k (0, 1, 1, gScratch) != kIOReturnSuccess) {
    *why = "GPT header read";
    return false;
  }
  if (le32 (gScratch) != 0x20494645U || le32 (gScratch + 4) != 0x54524150U || le32 (gScratch + 84) != 128) {
    *why = "GPT header";
    return false;
  }
  UINT32 headerBytes = le32 (gScratch + 12);
  if (le32 (gScratch + 8) != 0x00010000 || headerBytes < 92 || headerBytes > 4096 ||
      le32 (gScratch + 20) || le64 (gScratch + 24) != 1 ||
      rootCrc32 (gScratch, headerBytes, true) != le32 (gScratch + 16)) {
    *why = "GPT header CRC/revision";
    return false;
  }
  UINT64 backup = le64 (gScratch + 32), first = le64 (gScratch + 40), last = le64 (gScratch + 48);
  UINT32 entriesCrc = le32 (gScratch + 88);
  UINT64 entriesLba = le64 (gScratch + 72);
  UINT32 count = le32 (gScratch + 80);
  layout->gptHeaderCrc = le32 (gScratch + 16);
  layout->gptEntriesCrc = entriesCrc;
  layout->gptEntriesLba = entriesLba;
  layout->gptEntryCount = count;
  if (entriesLba < 2 || entriesLba > 64 || !count || count > 128) {
    *why = "GPT geometry";
    return false;
  }
  UINT32 blocks = (count * 128 + 4095) / 4096;
  // This path uses READ(10), so reject geometry beyond its actual LBA range.
  if (first < entriesLba + blocks || last < first || backup <= last || backup > UINT32_MAX ||
      backup - last <= blocks) {
    *why = "GPT usable range";
    return false;
  }
  gRootDiagnostic.stage = "GPT entries";
  if (hostRead4k (0, entriesLba, blocks, gScratch) != kIOReturnSuccess) {
    *why = "GPT entries read";
    return false;
  }
  if (rootCrc32 (gScratch, count * 128) != entriesCrc) {
    *why = "GPT entries CRC";
    return false;
  }
  // dagu keeps Android on userdata and puts the UniXNU root image in the unixnu partition
  // that the dual-boot split created, so this is the partition the root is read from.
  static const CHAR8 wanted[] = "unixnu";
  bool found = false;
  for (UINT32 index = 0; index < count; index++) {
    const UINT8 *entry = gScratch + index * 128;
    if (!rootEntryUsed (entry)) continue;
    UINT64 entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
    if (entryFirst < first || entryLast < entryFirst || entryLast > last) {
      *why = "GPT partition bounds";
      return false;
    }
    for (UINT32 prior = 0; prior < index; ++prior) {
      const UINT8 *other = gScratch + prior * 128;
      if (rootEntryUsed (other) && entryFirst <= le64 (other + 40) && le64 (other + 32) <= entryLast) {
        *why = "GPT partition overlap";
        return false;
      }
    }
    bool match = true;
    for (unsigned c = 0; c < sizeof (wanted); c++) {
      if (entry[56 + 2 * c] != static_cast<UINT8> (wanted[c]) || entry[57 + 2 * c] != 0) {
        match = false;
        break;
      }
    }
    if (match) {
      if (found) {
        *why = "duplicate root partition";
        return false;
      }
      layout->userdataFirst = le64 (entry + 32);
      layout->userdataLast = le64 (entry + 40);
      found = true;
    }
  }
  if (!found || layout->userdataLast < layout->userdataFirst) {
    *why = "no root partition named unixnu";
    return false;
  }
  gRootDiagnostic.first = layout->userdataFirst;
  gRootDiagnostic.last = layout->userdataLast;
  gRootDiagnostic.stage = "root manifest";
  // First block of the partition: manifest if the root image was flashed, ext4 otherwise.
  if (hostRead4k (0, layout->userdataFirst, 1, gScratch) != kIOReturnSuccess) {
    *why = "userdata first block read";
    return false;
  }
  layout->magic0 = le32 (gScratch);
  layout->magic1 = le32 (gScratch + 4);
  layout->ext4Magic = UINT32 (gScratch[1080]) | (UINT32 (gScratch[1081]) << 8);
  layout->ext4Blocks = le32 (gScratch + 1028);
  layout->manifestStatus = 1;
  if (layout->magic0 == 0x474e4853U && layout->magic1 == 0x544f4f52U) {        // "SHNGROOT"
    UINT32 version = le32 (gScratch + 8), n = le32 (gScratch + 12);
    UINT64 imageBytes = le64 (gScratch + 16);
    layout->manifestStatus = 2;
    // Version 1 holds windows only. Version 2 adds data objects (flags 3, 4096-byte blocks), which are read
    // by the kernel and never published as block devices; a version 1 parser refuses such a manifest.
    if ((version == 1 && n && n <= 4) || (version == 2 && n && n <= 8)) {
      SHA256_CTX context;
      UINT8 digest[32];
      SHA256_Init (&context);
      SHA256_Update (&context, gScratch, 4064);
      SHA256_Final (digest, &context);
      layout->manifestStatus = 3;
      if (memcmp (digest, gScratch + 4064, 32) == 0) {
        UINT64 partitionBytes = (layout->userdataLast - layout->userdataFirst + 1) * 4096ULL;
        layout->manifestStatus = 4;
        bool bounds = imageBytes >= 4096 && !(imageBytes & 4095) && imageBytes <= partitionBytes;
        for (UINT32 index = 0; index < n && bounds; index++) {
          const UINT8 *entry = gScratch + 24 + 128 * index;
          UINT64 offset = le64 (entry + 32), size = le64 (entry + 40);
          const bool isWindow = le32 (entry + 48) == 512 && le32 (entry + 52) == 1;
          const bool isObject = version == 2 && le32 (entry + 48) == 4096 && le32 (entry + 52) == 3;
          if ((offset & 4095) || offset < 4096 || (isWindow && (size & 511)) || !size || offset >= imageBytes ||
              size > imageBytes - offset || ((size + 4095) & ~4095ULL) > imageBytes - offset) {
            bounds = false;
            break;
          }
          if ((!isWindow && !isObject) || (isWindow && layout->windows == 4) || (isObject && layout->objects == 4)) {
            layout->manifestStatus = 7; bounds = false; break;
          }
          unsigned length = 0;
          while (length < 32 && entry[length] >= 0x20 && entry[length] <= 0x7e) ++length;
          if (!length || length == 32 || entry[length] != 0) {
            layout->manifestStatus = 5; bounds = false; break;
          }
          for (UINT32 prior = 0; prior < layout->windows + layout->objects; ++prior) {
            const RootWindow &other = prior < layout->windows ? layout->window[prior] : layout->object[prior - layout->windows];
            if (!strcmp (reinterpret_cast<const CHAR8 *> (entry), other.name)) {
              layout->manifestStatus = 5; bounds = false; break;
            }
            // Include the final sector padding that a physical 4K read fetches.
            if (offset < other.offset + ((other.size + 4095) & ~4095ULL) &&
                other.offset < offset + ((size + 4095) & ~4095ULL)) {
              layout->manifestStatus = 6; bounds = false; break;
            }
          }
          if (!bounds) break;
          RootWindow &slot = isWindow ? layout->window[layout->windows++] : layout->object[layout->objects++];
          memcpy (slot.name, entry, 32);
          slot.name[31] = 0;
          slot.offset = offset;
          slot.size = size;
          memcpy (slot.sha256, entry + 56, 32);
        }
        if (bounds && !layout->windows) {
          layout->manifestStatus = 7;
          bounds = false;
        }
        if (bounds) {
          layout->imageBytes = imageBytes;
          layout->manifestStatus = 0;
        } else {
          layout->windows = layout->objects = 0;
        }
      }
    }
  }
  gRootDiagnostic.magic0 = layout->magic0;
  gRootDiagnostic.magic1 = layout->magic1;
  gRootDiagnostic.manifest = layout->manifestStatus;
  gRootDiagnostic.windows = layout->windows;
  return true;
}
