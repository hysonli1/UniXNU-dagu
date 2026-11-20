/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The AOP command database parser, ported from the SM8250 platform kit:
 *
 *   refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650GmuPower.c:9-121
 *
 * The algorithm is copied as-is (slave table walk, 24-byte entry records, an exact
 * eight-byte id match, the aux blob kept as an alias into the caller's buffer, the
 * required set = all eight names minus the optional gmxc.lvl).  Nothing about the
 * search is changed.  Only the identifiers are prefixed (A650 -> Dagu) because the same
 * kit file is also compiled into this archive by build-dagu-gpu-power-probe.py and two
 * definitions of one symbol in one archive would be a link-order accident waiting to
 * happen.
 *
 * Layout (Linux drivers/soc/qcom/cmd-db.c, restated by the kit):
 *    0   u32 version
 *    4   u32 magic 0x0c0330db          <- offset 4, not 0
 *    8   eight 16-byte slave records {u16 slv_id, u16 header_offset, u16 data_offset,
 *        u16 cnt, u16 version, 6 bytes reserved}
 *  136   u32 checksum, 140 u32 reserved
 *  144   data[]
 * A slave's entries sit at 144 + header_offset, 24 bytes each:
 *    u8 id[8], u16 priority, u32 address, u16 len, u16 offset
 * and its aux data sits at 144 + data_offset + offset.  The slave table ends at the
 * first record whose slv_id is zero.
 *
 * Pure parsing: no allocation, no I/O, no framework dependency.  Safe to call on any
 * candidate buffer a scan hands over, which is exactly why it doubles as the validator.
 */
#ifndef DAGU_A650_CMD_DB_H
#define DAGU_A650_CMD_DB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Same constants as the kit (A650GmuPower.h:105-106). */
#define DAGU_CMD_DB_MAGIC       0x0c0330dbu
#define DAGU_CMD_DB_DATA_OFFSET 144u

typedef enum {
    DaguDbSuccess = 0,
    DaguDbCorrupt,     /* bad header magic, or an extent out of bounds */
    DaguDbMissing,     /* one or more required entries not found */
} DaguDbStatus;

/* The ARC level lists (16-bit words) that A650GmuBuildStartup takes, plus the four BCM
 * register addresses the HFI bandwidth table names.  aux pointers alias `db`; no copy is
 * made and no allocation happens. */
typedef struct {
    const uint8_t *gfx;   size_t gfx_bytes;
    const uint8_t *mx;    size_t mx_bytes;
    const uint8_t *cx;    size_t cx_bytes;
    const uint8_t *gmxc;  size_t gmxc_bytes;  /* optional: not required */
    uint32_t sh0, mc0, acv, cn0;              /* BCM register addresses */
    int gmxc_present;
} DaguDbResult;

/* Parse the complete database snapshot.  Returns DaguDbSuccess only when every required
 * entry was found and every extent stayed inside `bytes`. */
DaguDbStatus DaguCmdDbParse(const uint8_t *db, size_t bytes, DaguDbResult *out);

/* "Success" / "Corrupt" / "Missing", for log lines. */
const char *DaguDbStatusName(DaguDbStatus status);

#ifdef __cplusplus
}
#endif

#endif
