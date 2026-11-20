/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Verbatim port of A650GpuCommandDbParse and its two helpers.
 * Source: refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650GmuPower.c:43-121.
 * The logic, the field offsets, the search order and the required/optional split are
 * unchanged; see DaguA650CmdDb.h for why only the identifiers are prefixed. */
#include "DaguA650CmdDb.h"

#include <string.h>

#define DAGU_CMD_DB_SLAVES      8u
#define DAGU_CMD_DB_SLAVE_BYTES 16u
#define DAGU_CMD_DB_ENTRY_BYTES 24u

/* The eight resources the GMU's votes need, in the order the startup builder takes them:
 * three ARC level lists, the GMU's optional gmxc list, and the four BCM addresses. */
enum {
    DaguDbGfxLvl, DaguDbMxLvl, DaguDbCxLvl, DaguDbGmxcLvl,
    DaguDbSh0, DaguDbMc0, DaguDbAcv, DaguDbCn0, DaguDbNames
};

static const char *const kDaguDbNames[DaguDbNames] = {
    "gfx.lvl", "mx.lvl", "cx.lvl", "gmxc.lvl", "SH0", "MC0", "ACV", "CN0"
};

/* A single entry from the database.  aux points into the input buffer (no allocation). */
typedef struct {
    uint32_t address;
    uint32_t slave;
    const uint8_t *aux;
    unsigned aux_bytes;
} DaguDbEntry;

static uint32_t DaguDbLe16(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t DaguDbLe32(const uint8_t *p) {
    return DaguDbLe16(p) | DaguDbLe16(p + 2) << 16;
}

/* An entry id is eight bytes, zero padded, so a name matches only when every byte agrees
 * through the name's terminator.  A prefix does not match. */
static int DaguDbIdIs(const uint8_t *id, const char *name)
{
    unsigned k;
    for (k = 0; k < 8; ++k) {
        if (id[k] != (uint8_t)name[k]) return 0;
        if (!name[k]) return 1;
    }
    return 1;
}

/* at + len must stay inside bytes, without overflow. */
static int DaguDbInBounds(size_t at, size_t len, size_t bytes)
{
    return at <= bytes && len <= bytes - at;
}

const char *DaguDbStatusName(DaguDbStatus status)
{
    switch (status) {
    case DaguDbSuccess: return "Success";
    case DaguDbMissing: return "Missing";
    case DaguDbCorrupt: break;
    }
    return "Corrupt";
}

DaguDbStatus DaguCmdDbParse(const uint8_t *db, size_t bytes, DaguDbResult *out)
{
    DaguDbEntry found[DaguDbNames];
    unsigned seen = 0, slave_index, name;

    if (!db || !out) return DaguDbCorrupt;
    if (bytes < DAGU_CMD_DB_DATA_OFFSET || DaguDbLe32(db + 4) != DAGU_CMD_DB_MAGIC)
        return DaguDbCorrupt;
    memset(found, 0, sizeof(found));

    for (slave_index = 0; slave_index < DAGU_CMD_DB_SLAVES; ++slave_index) {
        const uint8_t *record = db + 8 + DAGU_CMD_DB_SLAVE_BYTES * slave_index;
        uint32_t slave = DaguDbLe16(record);
        uint32_t headers = DaguDbLe16(record + 2);
        uint32_t data = DaguDbLe16(record + 4);
        uint32_t count = DaguDbLe16(record + 6);
        size_t entries_at = DAGU_CMD_DB_DATA_OFFSET + headers;
        uint32_t i;

        if (!slave) break;                     /* end of the slave table */
        if (!DaguDbInBounds(entries_at, (size_t)count * DAGU_CMD_DB_ENTRY_BYTES, bytes))
            return DaguDbCorrupt;
        for (i = 0; i < count; ++i) {
            const uint8_t *entry = db + entries_at + DAGU_CMD_DB_ENTRY_BYTES * i;
            uint32_t address = DaguDbLe32(entry + 16);
            size_t len = DaguDbLe16(entry + 20);
            size_t aux_at = DAGU_CMD_DB_DATA_OFFSET + data + DaguDbLe16(entry + 22);

            /* Every slave is searched for every name, as pipa's gpb_cmd_db_find does.
             * The database's own slave assignment is not re-checked here: alioth's AOP
             * database has not been read, so a rule about which slave holds which name
             * would be a guess, and a wrong guess would reject a valid database.  The
             * first match wins; a duplicate under a later slave is not an error. */
            for (name = 0; name < DaguDbNames; ++name) {
                if (seen & (1u << name)) continue;
                if (!DaguDbIdIs(entry, kDaguDbNames[name])) continue;
                if (!DaguDbInBounds(aux_at, len, bytes)) return DaguDbCorrupt;
                found[name] = (DaguDbEntry){address, slave, db + aux_at, (unsigned)len};
                seen |= 1u << name;
                break;
            }
        }
    }

    /* gfx, mx, cx and the four BCM addresses are required; gmxc is optional, exactly as
     * a6xx_gmu.c treats it. */
    {
        const unsigned required = ((1u << DaguDbNames) - 1u) & ~(1u << DaguDbGmxcLvl);
        if ((seen & required) != required) return DaguDbMissing;
    }

    out->gfx = found[DaguDbGfxLvl].aux;  out->gfx_bytes = found[DaguDbGfxLvl].aux_bytes;
    out->mx = found[DaguDbMxLvl].aux;    out->mx_bytes = found[DaguDbMxLvl].aux_bytes;
    out->cx = found[DaguDbCxLvl].aux;    out->cx_bytes = found[DaguDbCxLvl].aux_bytes;
    out->gmxc = found[DaguDbGmxcLvl].aux; out->gmxc_bytes = found[DaguDbGmxcLvl].aux_bytes;
    out->sh0 = found[DaguDbSh0].address;
    out->mc0 = found[DaguDbMc0].address;
    out->acv = found[DaguDbAcv].address;
    out->cn0 = found[DaguDbCn0].address;
    out->gmxc_present = (seen >> DaguDbGmxcLvl) & 1u;
    return DaguDbSuccess;
}
