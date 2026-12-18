/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for DaguSlpiHexFs: the pure in-memory file system the SLPI's sns_reg talks to
 * over FastRPC's reverse apps_std. No IOKit, no device, no VFS.
 *
 * What is pinned here:
 *
 *   1. the generated read-only image: exactly 49 files / 80,077 bytes, the table sorted and
 *      the blob laid out back to back (a stale DaguSlpiHexFsData.h fails loudly);
 *   2. the bytes sns_reg actually parses: sns_reg_config (10 lines, the 8 file=/property=
 *      paths), all eight /sys/devices/soc0 identity nodes ("DAGU\n", "356\n", ...) and the
 *      three device configs that select dagu (lsm6dso, tcs3701, ak991x) plus sx932x;
 *   3. path handling: repeated '/', trailing '/', relative names, the sns_reg_config aliases
 *      and `stat("config")` / `stat("sm8250_tcs3701.json")` resolution;
 *   4. readdir over the frozen tree: 40 configs, 8 soc0 nodes, the /vendor/etc/sensors shape
 *      and the root's three mounts, including the subdirectory flag;
 *   5. fopen_with_env: the (env, dir, name) combination, ':'-separated env lists, the four
 *      default search directories, and the create-mode rule (a relative "w" must land in the
 *      registry directory, not in a bare current directory);
 *   6. the /mnt/vendor/persist/sensors/registry/registry loop: recursive mkdir, fopen("w"),
 *      fwrite, fclose, stat, fopen("r"), fread, fseek SET/CUR/END, ftell, flen;
 *   7. the deferred-truncation regression: fopen("wb") + fclose without a write must leave
 *      the previous registry bytes untouched, while the first non-empty write truncates;
 *   8. the RAM pool: 16 fds, 8 dir handles, 64 files, 128 KiB, compactor preserves the other
 *      files when one grows, and a full pool reports ENOSPC without a short write;
 *   9. error/permission paths and two independent contexts (no hidden global state).
 *
 * Build/run (the wave's verification command):
 *   clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I package/core/Common -I package/drivers/Sensors/qcom/slpi/fastrpc \
 *       package/drivers/Sensors/tests/sensors_hexfs_test.cpp -o /tmp/sensors_hexfs_test
 *   /tmp/sensors_hexfs_test
 */
#include <cstdio>
#include <cstring>

#include "DaguSlpiHexFs.h"

static int gFail;
static int gPass;

#define CHECK(x)                                                    \
    do {                                                            \
        if (x) {                                                    \
            ++gPass;                                                \
        } else {                                                    \
            ++gFail;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                           \
    } while (0)

namespace {

DaguHexFs gFs;
DaguHexFs gFs2;

/* The registry directory the DSP stats, and the longest registry group name the sensor PD
 * derives from the config JSONs (104 characters of path, 94 of file name). */
const CHAR8 kRegistryDir[] = "/mnt/vendor/persist/sensors/registry/registry";
const CHAR8 kLongGroupPath[] =
    "/mnt/vendor/persist/sensors/registry/registry/"
    "sns_tilt_to_wake.max_accel_norm_deviation_from_G_threshold";

void reset(DaguHexFs *fs = &gFs)
{
    CHECK(dagu_hexfs_init(fs) == DAGU_HEXFS_OK);
    CHECK(fs->magic == DAGU_HEXFS_MAGIC);
}

/* Read a whole file through the public API. */
UINT32 slurp(DaguHexFs *fs, const CHAR8 *path, CHAR8 *dst, UINT32 cap, INT32 *rcOut)
{
    UINT32 fd = 0;
    UINT32 got = 0;
    UINT32 total = 0;
    BOOL eof = 0;
    INT32 rc;

    dst[0] = '\0';
    rc = dagu_hexfs_fopen(fs, path, "r", &fd);
    if (rc != DAGU_HEXFS_OK) {
        *rcOut = rc;
        return 0;
    }
    for (;;) {
        rc = dagu_hexfs_fread(fs, fd, (UINT8 *)dst + total, cap - 1u - total, &got, &eof);
        if (rc != DAGU_HEXFS_OK) {
            (VOID)dagu_hexfs_fclose(fs, fd);
            *rcOut = rc;
            return total;
        }
        total += got;
        if (eof != 0 || got == 0u || total + 1u >= cap) {
            break;
        }
    }
    dst[total] = '\0';
    CHECK(dagu_hexfs_fclose(fs, fd) == DAGU_HEXFS_OK);
    *rcOut = DAGU_HEXFS_OK;
    return total;
}

struct Listing {
    CHAR8  names[80][DAGU_HEXFS_NAME_MAX];
    UINT32 isDir[80];
    UINT32 count;
};

void list_dir(DaguHexFs *fs, const CHAR8 *path, Listing *out)
{
    UINT64 dir = 0;
    out->count = 0u;
    CHECK(dagu_hexfs_opendir(fs, path, &dir) == DAGU_HEXFS_OK);
    for (;;) {
        CHAR8 name[DAGU_HEXFS_NAME_MAX];
        UINT32 isDir = 0;
        BOOL eof = 0;
        CHECK(dagu_hexfs_readdir(fs, dir, name, sizeof(name), &isDir, &eof) == DAGU_HEXFS_OK);
        if (eof != 0) {
            break;
        }
        CHECK(out->count < 80u);
        if (out->count < 80u) {
            std::snprintf(out->names[out->count], sizeof(out->names[0]), "%s", name);
            out->isDir[out->count] = isDir;
            out->count++;
        }
    }
    CHECK(dagu_hexfs_closedir(fs, dir) == DAGU_HEXFS_OK);
}

const CHAR8 *const kJsonNames[] = {
    "ak991x_dri_0.json",
    "bu27030_0_back.json",
    "lsm6dso_0.json",
    "sm8250_ak991x_0.json",
    "sm8250_bu27030_0_back.json",
    "sm8250_lsm6dso_0.json",
    "sm8250_power_0.json",
    "sm8250_sx932x_0.json",
    "sm8250_sx932x_1.json",
    "sm8250_tcs3701.json",
    "sns_amd.json",
    "sns_amd_sw_disabled.json",
    "sns_aod.json",
    "sns_ccd.json",
    "sns_ccd_v3_walk.json",
    "sns_cm.json",
    "sns_dae.json",
    "sns_dbtap.json",
    "sns_device_orient.json",
    "sns_diag_filter.json",
    "sns_dpc.json",
    "sns_fmv.json",
    "sns_geomag_rv.json",
    "sns_gyro_cal.json",
    "sns_mag_cal.json",
    "sns_nonui.json",
    "sns_oem13.json",
    "sns_pedometer.json",
    "sns_rmd.json",
    "sns_rotv.json",
    "sns_sar_algo.json",
    "sns_sar_algo_1.json",
    "sns_screen_down.json",
    "sns_smd.json",
    "sns_tilt.json",
    "sns_tilt_sw_disabled.json",
    "sns_tilt_to_wake.json",
    "sx932x_0.json",
    "sx932x_1.json",
    "tcs3701.json",
};

/* ---------------------------------------------------------------------------------------------
 * 1. generated read-only image
 * ------------------------------------------------------------------------------------------- */
void test_generated_table()
{
    UINT32 i;
    UINT32 j;
    UINT32 sum = 0u;
    UINT32 json = 0u;
    UINT32 soc0 = 0u;

    CHECK(DAGU_HEXFS_RO_FILE_COUNT == 49u);
    CHECK(DAGU_HEXFS_RO_BLOB_BYTES == 80077u);

    for (i = 0u; i < DAGU_HEXFS_RO_FILE_COUNT; i++) {
        const DaguHexFsRoFile *f = &gDaguHexFsRoFiles[i];
        CHECK(f->size > 0u);
        CHECK(f->offset == sum); /* blob is packed in table order */
        sum += f->size;
        CHECK(f->path[0] == '/');
        CHECK(f->offset + f->size <= DAGU_HEXFS_RO_BLOB_BYTES);
        if (std::strncmp(f->path, "/vendor/etc/sensors/config/", 27) == 0) {
            json++;
        } else if (std::strncmp(f->path, "/sys/devices/soc0/", 18) == 0) {
            soc0++;
        }
        if (i > 0u) {
            CHECK(std::strcmp(gDaguHexFsRoFiles[i - 1u].path, f->path) < 0); /* sorted, unique */
        }
        for (j = 0u; j < i; j++) {
            CHECK(std::strcmp(gDaguHexFsRoFiles[j].path, f->path) != 0);
        }
    }
    CHECK(sum == DAGU_HEXFS_RO_BLOB_BYTES);
    CHECK(json == 40u);
    CHECK(soc0 == 8u);
    CHECK(gDaguHexFsRoBlob[0] == (UINT8)'S'); /* family = "Snapdragon\n" sorts first */
}

/* ---------------------------------------------------------------------------------------------
 * 2. the bytes sns_reg parses
 * ------------------------------------------------------------------------------------------- */
void test_ro_files()
{
    CHAR8 buf[16384];
    UINT32 n;
    INT32 rc;

    reset();

    n = slurp(&gFs, "/vendor/etc/sensors/sns_reg_config", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK);
    CHECK(n == 553u);
    CHECK(std::strstr(buf, "version=4\n") != nullptr);
    CHECK(std::strstr(buf, "file=hw_platform=/sys/devices/soc0/hw_platform\n") != nullptr);
    CHECK(std::strstr(buf, "file=platform_subtype=/sys/devices/soc0/platform_subtype\n") != nullptr);
    CHECK(std::strstr(buf, "file=platform_subtype_id=/sys/devices/soc0/platform_subtype_id\n") !=
          nullptr);
    CHECK(std::strstr(buf, "file=platform_version=/sys/devices/soc0/platform_version\n") != nullptr);
    CHECK(std::strstr(buf, "file=soc_id=/sys/devices/soc0/soc_id\n") != nullptr);
    CHECK(std::strstr(buf, "file=revision=/sys/devices/soc0/revision\n") != nullptr);
    CHECK(std::strstr(buf,
                      "file=output=/mnt/vendor/persist/sensors/registry/registry\n") != nullptr);
    CHECK(std::strstr(buf, "property=persist.vendor.sensors.enable.property="
                           "/mnt/vendor/persist/sensors/registry/file1\n") != nullptr);
    CHECK(std::strstr(buf, "property=persist.vendor.sensors.enable.property1="
                           "/mnt/vendor/persist/sensors/registry/file2\n") != nullptr);
    {
        UINT32 lines = 0u;
        UINT32 k;
        for (k = 0u; k < n; k++) {
            if (buf[k] == '\n') {
                lines++;
            }
        }
        CHECK(lines == 10u);
    }

    n = slurp(&gFs, "/sys/devices/soc0/hw_platform", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 5u);
    CHECK(std::memcmp(buf, "DAGU\n", 5) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/soc_id", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 4u);
    CHECK(std::memcmp(buf, "356\n", 4) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/revision", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 4u);
    CHECK(std::memcmp(buf, "2.1\n", 4) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/family", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 11u);
    CHECK(std::memcmp(buf, "Snapdragon\n", 11) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/machine", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 7u);
    CHECK(std::memcmp(buf, "SM8250\n", 7) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/platform_subtype", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 8u);
    CHECK(std::memcmp(buf, "strange\n", 8) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/platform_subtype_id", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 2u);
    CHECK(std::memcmp(buf, "2\n", 2) == 0);

    n = slurp(&gFs, "/sys/devices/soc0/platform_version", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 7u);
    CHECK(std::memcmp(buf, "589824\n", 7) == 0);

    n = slurp(&gFs, "/vendor/etc/sensors/config/sm8250_lsm6dso_0.json", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 6006u);
    CHECK(buf[0] == '{');
    CHECK(std::strstr(buf, "\"lsm6dso_0_platform\"") != nullptr);
    CHECK(std::strstr(buf, "\"DAGU\"") != nullptr);

    n = slurp(&gFs, "/vendor/etc/sensors/config/sm8250_tcs3701.json", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 6254u);
    CHECK(buf[0] == '{');
    CHECK(std::strstr(buf, "\"tcs3701_platform\"") != nullptr);
    CHECK(std::strstr(buf, "\"soc_id\": [\"291\", \"246\", \"305\", \"321\", \"339\", \"356\"]") !=
          nullptr);

    n = slurp(&gFs, "/vendor/etc/sensors/config/sm8250_ak991x_0.json", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 5819u);
    CHECK(buf[0] == '{');
    CHECK(std::strstr(buf, "\"ak0991x_0_platform\"") != nullptr);

    n = slurp(&gFs, "/vendor/etc/sensors/config/sm8250_sx932x_0.json", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 7677u);
    CHECK(std::strstr(buf, "\"sx932x_0\"") != nullptr);

    n = slurp(&gFs, "/vendor/etc/sensors/config/sm8250_sx932x_1.json", buf, sizeof(buf), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 7677u);
}

/* ---------------------------------------------------------------------------------------------
 * 3. path normalization / aliases / relative resolution
 * ------------------------------------------------------------------------------------------- */
void test_paths_aliases()
{
    CHAR8 a[1024];
    CHAR8 b[8192];
    UINT32 na;
    UINT32 nb;
    INT32 rc;
    DaguHexFsStat st;

    reset();

    na = slurp(&gFs, "///sys//devices//soc0///hw_platform", a, sizeof(a), &rc);
    CHECK(rc == DAGU_HEXFS_OK && na == 5u);
    CHECK(std::memcmp(a, "DAGU\n", 5) == 0);

    na = slurp(&gFs, "/sys/devices/soc0/hw_platform/", a, sizeof(a), &rc);
    CHECK(rc == DAGU_HEXFS_OK && na == 5u);

    /* The three names sns_reg uses for the same 553-byte file. */
    na = slurp(&gFs, "/vendor/etc/sensors/sns_reg_config", a, sizeof(a), &rc);
    CHECK(rc == DAGU_HEXFS_OK && na == 553u);
    nb = slurp(&gFs, "sns_reg_config", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == na && std::memcmp(a, b, na) == 0);
    nb = slurp(&gFs, "/sns_reg_config", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == na && std::memcmp(a, b, na) == 0);
    nb = slurp(&gFs, "/vendor/etc/sensors/sns_reg.conf", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == na && std::memcmp(a, b, na) == 0);
    nb = slurp(&gFs, "sns_reg.conf", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == na && std::memcmp(a, b, na) == 0);

    /* Relative config/soc0 names resolve through the search roots. */
    nb = slurp(&gFs, "sm8250_tcs3701.json", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == 6254u);
    nb = slurp(&gFs, "config/sm8250_tcs3701.json", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == 6254u);
    nb = slurp(&gFs, "soc0/hw_platform", b, sizeof(b), &rc);
    CHECK(rc == DAGU_HEXFS_OK && nb == 5u);

    /* stat distinguishes the shapes and reports real sizes/modes. */
    CHECK(dagu_hexfs_stat(&gFs, "config", &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir != 0 && st.size == 0u);
    CHECK((st.mode & DAGU_HEXFS_S_IFDIR) != 0u && (st.mode & 0222u) == 0u);
    CHECK(dagu_hexfs_stat(&gFs, "sm8250_tcs3701.json", &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir == 0 && st.size == 6254u && st.writable == 0);
    CHECK(st.mode == DAGU_HEXFS_MODE_FILE_RO);
    CHECK(dagu_hexfs_stat(&gFs, "/vendor/etc/sensors/config", &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir != 0);
    CHECK(dagu_hexfs_stat(&gFs, "/sys", &st) == DAGU_HEXFS_OK && st.isDir != 0);
    /* dagu_hexfs_init() seeds the whole registry chain, so /mnt is already a writable
     * directory: the sensor PD stats /mnt/vendor/persist/sensors/registry/registry ten times
     * waiting for a mount that this layer has to answer on the very first try. */
    CHECK(dagu_hexfs_stat(&gFs, "/mnt", &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir != 0 && st.writable != 0 && st.mode == DAGU_HEXFS_MODE_DIR_RW);
    CHECK(dagu_hexfs_stat(&gFs, kRegistryDir, &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir != 0 && st.writable != 0 && st.mode == DAGU_HEXFS_MODE_DIR_RW);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/registry/", &st) ==
          DAGU_HEXFS_OK);
    /* A sibling that nobody created is still absent -- the seed must not invent paths. */
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/other", &st) ==
          DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/not-created-yet", &st) == DAGU_HEXFS_ENOENT);

    CHECK(dagu_hexfs_stat(&gFs, "/no/such/file", &st) == DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_stat(&gFs, "", &st) == DAGU_HEXFS_EINVAL);
}

/* ---------------------------------------------------------------------------------------------
 * 4. readdir over the frozen tree
 * ------------------------------------------------------------------------------------------- */
void test_readdir_ro()
{
    static Listing listing;
    UINT32 i;

    reset();
    list_dir(&gFs, "/vendor/etc/sensors/config", &listing);
    CHECK(listing.count == 40u);
    for (i = 0u; i < listing.count; i++) {
        CHECK(listing.isDir[i] == 0u);
        CHECK(i < (sizeof(kJsonNames) / sizeof(kJsonNames[0])));
        CHECK(std::strcmp(listing.names[i], kJsonNames[i]) == 0);
    }
    for (i = 0u; i < listing.count; i++) {
        CHAR8 path[DAGU_HEXFS_PATH_MAX];
        DaguHexFsStat st;
        std::snprintf(path, sizeof(path), "/vendor/etc/sensors/config/%s", listing.names[i]);
        CHECK(dagu_hexfs_stat(&gFs, path, &st) == DAGU_HEXFS_OK);
        CHECK(st.isDir == 0 && st.size > 0u);
    }

    list_dir(&gFs, "/sys/devices/soc0", &listing);
    CHECK(listing.count == 8u);
    for (i = 0u; i < listing.count; i++) {
        CHECK(listing.isDir[i] == 0u);
    }

    list_dir(&gFs, "/vendor/etc/sensors", &listing);
    CHECK(listing.count == 2u);
    CHECK(std::strcmp(listing.names[0], "config") == 0 && listing.isDir[0] != 0u);
    CHECK(std::strcmp(listing.names[1], "sns_reg_config") == 0 && listing.isDir[1] == 0u);

    /* "/" is the two frozen mounts plus the scratch root dagu_hexfs_init() creates; the
     * explicit directories come first, the frozen ones follow, each group sorted. */
    list_dir(&gFs, "/", &listing);
    CHECK(listing.count == 3u);
    CHECK(std::strcmp(listing.names[0], "mnt") == 0 && listing.isDir[0] != 0u);
    CHECK(std::strcmp(listing.names[1], "sys") == 0 && listing.isDir[1] != 0u);
    CHECK(std::strcmp(listing.names[2], "vendor") == 0 && listing.isDir[2] != 0u);

    list_dir(&gFs, "/sys/devices", &listing);
    CHECK(listing.count == 1u);
    CHECK(std::strcmp(listing.names[0], "soc0") == 0 && listing.isDir[0] != 0u);

    /* Reaching EOF twice stays at EOF; no phantom entries. */
    {
        UINT64 dir = 0;
        CHAR8 name[32];
        UINT32 isDir = 0;
        BOOL eof = 0;
        CHECK(dagu_hexfs_opendir(&gFs, "/vendor/etc/sensors/config", &dir) == DAGU_HEXFS_OK);
        for (i = 0u; i < 40u; i++) {
            CHECK(dagu_hexfs_readdir(&gFs, dir, name, sizeof(name), &isDir, &eof) ==
                  DAGU_HEXFS_OK);
            CHECK(eof == 0);
        }
        CHECK(dagu_hexfs_readdir(&gFs, dir, name, sizeof(name), &isDir, &eof) == DAGU_HEXFS_OK);
        CHECK(eof != 0);
        CHECK(dagu_hexfs_readdir(&gFs, dir, name, sizeof(name), &isDir, &eof) == DAGU_HEXFS_OK);
        CHECK(eof != 0);
        CHECK(dagu_hexfs_closedir(&gFs, dir) == DAGU_HEXFS_OK);
    }

    CHECK(dagu_hexfs_opendir(&gFs, "/vendor/etc/sensors/config/sm8250_tcs3701.json", NULL) ==
          DAGU_HEXFS_EINVAL);
}

/* ---------------------------------------------------------------------------------------------
 * 5. fopen_with_env
 * ------------------------------------------------------------------------------------------- */
void test_search_env()
{
    UINT32 fd = 0;
    UINT32 i;
    CHAR8 buf[8192];
    UINT32 n;
    DaguHexFsStat st;

    reset();

    CHECK(dagu_hexfs_fopen_with_env(&gFs, nullptr, nullptr, "sm8250_lsm6dso_0.json", "r", &fd) ==
          DAGU_HEXFS_OK);
    CHECK(fd >= 1u && fd <= DAGU_HEXFS_MAX_FDS);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fopen_with_env(&gFs, "/does/not/exist:/vendor/etc/sensors/config", ":",
                                    "sm8250_tcs3701.json", "r", &fd) == DAGU_HEXFS_OK);
    n = 0u;
    {
        UINT32 got = 0;
        BOOL eof = 0;
        memset(buf, 0, sizeof(buf));
        while (!eof && n + 1u < sizeof(buf)) {
            CHECK(dagu_hexfs_fread(&gFs, fd, (UINT8 *)buf + n, (UINT32)(sizeof(buf) - 1u - n),
                                   &got, &eof) == DAGU_HEXFS_OK);
            n += got;
            if (got == 0u) {
                break;
            }
        }
    }
    CHECK(n == 6254u && std::strstr(buf, "\"tcs3701_platform\"") != nullptr);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fopen_with_env(&gFs, "/vendor/etc/sensors", ":", "sns_reg_config", "r",
                                    &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fopen_with_env(&gFs, "junk", ",", "/sys/devices/soc0/hw_platform", "r",
                                    &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fopen_with_env(&gFs, nullptr, nullptr, "does-not-exist.json", "r", &fd) < 0);
    CHECK(fd == 0u);

    /* Create through env: must land at the registry path, not at "./file1". */
    CHECK(dagu_hexfs_fopen_with_env(&gFs, "/mnt/vendor/persist/sensors/registry/registry", ":",
                                    "file1", "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"registry", 8u, &i) == DAGU_HEXFS_OK);
    CHECK(i == 8u);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/registry/file1", &st) ==
          DAGU_HEXFS_OK);
    CHECK(st.isDir == 0 && st.size == 8u && st.writable != 0);
    CHECK(dagu_hexfs_stat(&gFs, "file1", &st) == DAGU_HEXFS_ENOENT);

    /* Create with no env goes through the default search list; only the registry dir is RW. */
    CHECK(dagu_hexfs_fopen_with_env(&gFs, nullptr, nullptr, "file2", "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"xy", 2u, &i) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/registry/file2", &st) ==
          DAGU_HEXFS_OK);
    CHECK(st.size == 2u);
}

/* ---------------------------------------------------------------------------------------------
 * 6. the registry round trip
 * ------------------------------------------------------------------------------------------- */
void test_registry_roundtrip()
{
    static const CHAR8 kDir[] = "/mnt/vendor/persist/sensors/registry/registry";
    static const CHAR8 kFile[] = "/mnt/vendor/persist/sensors/registry/registry/registry.bin";
    UINT8 data[300];
    UINT8 readBack[300];
    UINT32 fd = 0;
    UINT32 got = 0;
    UINT32 pos = 0;
    UINT32 len = 0;
    BOOL eof = 0;
    DaguHexFsStat st;
    UINT32 i;
    static Listing listing;

    reset();
    CHECK(dagu_hexfs_mkdir(&gFs, kDir, 0755u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_mkdir(&gFs, kDir, 0755u) == DAGU_HEXFS_OK); /* idempotent, like `mkdir -p` */
    CHECK(dagu_hexfs_stat(&gFs, kDir, &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir != 0 && st.writable != 0);
    CHECK(st.mode == DAGU_HEXFS_MODE_DIR_RW);

    for (i = 0u; i < sizeof(data); i++) {
        data[i] = (UINT8)((i * 7u + 3u) & 0xFFu);
    }

    CHECK(dagu_hexfs_fopen(&gFs, kFile, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, data, sizeof(data), &got) == DAGU_HEXFS_OK);
    CHECK(got == sizeof(data));
    CHECK(dagu_hexfs_ftell(&gFs, fd, &pos) == DAGU_HEXFS_OK && pos == sizeof(data));
    CHECK(dagu_hexfs_flen(&gFs, fd, &len) == DAGU_HEXFS_OK && len == sizeof(data));
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_stat(&gFs, kFile, &st) == DAGU_HEXFS_OK);
    CHECK(st.isDir == 0 && st.size == sizeof(data) && st.writable != 0);
    CHECK(st.mode == DAGU_HEXFS_MODE_FILE_RW);

    CHECK(dagu_hexfs_fopen(&gFs, kFile, "r", &fd) == DAGU_HEXFS_OK);
    std::memset(readBack, 0, sizeof(readBack));
    CHECK(dagu_hexfs_fread(&gFs, fd, readBack, sizeof(readBack), &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == sizeof(data) && std::memcmp(data, readBack, sizeof(data)) == 0 && eof != 0);
    CHECK(dagu_hexfs_flen(&gFs, fd, &len) == DAGU_HEXFS_OK && len == sizeof(data));

    CHECK(dagu_hexfs_fseek(&gFs, fd, 100, 0u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftell(&gFs, fd, &pos) == DAGU_HEXFS_OK && pos == 100u);
    std::memset(readBack, 0, sizeof(readBack));
    CHECK(dagu_hexfs_fread(&gFs, fd, readBack, 10u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 10u && std::memcmp(readBack, data + 100, 10) == 0 && eof == 0);

    CHECK(dagu_hexfs_fseek(&gFs, fd, -10, 1u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftell(&gFs, fd, &pos) == DAGU_HEXFS_OK && pos == 100u);
    CHECK(dagu_hexfs_fseek(&gFs, fd, -5, 2u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftell(&gFs, fd, &pos) == DAGU_HEXFS_OK && pos == 295u);
    std::memset(readBack, 0, sizeof(readBack));
    CHECK(dagu_hexfs_fread(&gFs, fd, readBack, 5u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 5u && std::memcmp(readBack, data + 295, 5) == 0 && eof != 0);
    CHECK(dagu_hexfs_fread(&gFs, fd, readBack, 5u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 0u && eof != 0);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* Directory listing sees the file (and only files, no phantom dirs). */
    list_dir(&gFs, kDir, &listing);
    CHECK(listing.count == 1u);
    CHECK(std::strcmp(listing.names[0], "registry.bin") == 0);
    CHECK(listing.isDir[0] == 0u);
}

/* ---------------------------------------------------------------------------------------------
 * 7. deferred truncation
 * ------------------------------------------------------------------------------------------- */
void test_lazy_truncate()
{
    static const CHAR8 kFile[] = "/mnt/vendor/persist/sensors/registry/registry/keep.bin";
    static const CHAR8 kText[] = "persistent-registry-bytes";
    CHAR8 back[64];
    UINT32 fd = 0;
    UINT32 got = 0;
    UINT32 written = 0;
    UINT32 n;
    BOOL eof = 0;
    DaguHexFsStat st;
    INT32 rc;

    reset();
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)kText, 23u, &written) == DAGU_HEXFS_OK);
    CHECK(written == 23u);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* The hexagonrpc lesson: open for write, write nothing, close -- data must survive. */
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "wb", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"", 0u, &written) == DAGU_HEXFS_OK);
    CHECK(written == 0u);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_stat(&gFs, kFile, &st) == DAGU_HEXFS_OK);
    CHECK(st.size == 23u);
    n = slurp(&gFs, kFile, back, sizeof(back), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 23u);
    CHECK(std::memcmp(back, kText, 23) == 0);

    /* A real write does truncate: the old 23 bytes become exactly these 3. */
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "wb", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"abc", 3u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, kFile, &st) == DAGU_HEXFS_OK && st.size == 3u);
    n = slurp(&gFs, kFile, back, sizeof(back), &rc);
    CHECK(rc == DAGU_HEXFS_OK && n == 3u && std::memcmp(back, "abc", 3) == 0);
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "r", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fread(&gFs, fd, (UINT8 *)back, 3u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 3u && eof != 0);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* "w+" can read before the first write: the old (now truncated) content is still visible
     * only until the write; after it the file is the new bytes. */
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "w+", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fread(&gFs, fd, (UINT8 *)back, 3u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 3u); /* lazy: not truncated yet */
    CHECK(dagu_hexfs_fseek(&gFs, fd, 0, 0u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"W", 1u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, kFile, &st) == DAGU_HEXFS_OK && st.size == 1u);
}

/* ---------------------------------------------------------------------------------------------
 * 8. append / read-write / sparse gap / compactor
 * ------------------------------------------------------------------------------------------- */
void test_append_rw_and_compactor()
{
    static const CHAR8 kFile[] = "/mnt/vendor/persist/sensors/registry/registry/a.bin";
    static const CHAR8 kF1[] = "/mnt/vendor/persist/sensors/registry/registry/f1.bin";
    static const CHAR8 kF2[] = "/mnt/vendor/persist/sensors/registry/registry/f2.bin";
    static const CHAR8 kF3[] = "/mnt/vendor/persist/sensors/registry/registry/f3.bin";
    UINT8 buf[6000];
    UINT8 back[8192];
    UINT32 fd = 0;
    UINT32 got = 0;
    UINT32 written = 0;
    BOOL eof = 0;
    DaguHexFsStat st;
    UINT32 i;
    INT32 rc;

    reset();
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"ABC", 3u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* "a": positioned at the end, write-only. */
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "a", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftell(&gFs, fd, &i) == DAGU_HEXFS_OK && i == 3u);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"DE", 2u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fread(&gFs, fd, back, 1u, &got, &eof) == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* "a+": still appends, and can seek back to read. */
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "a+", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftell(&gFs, fd, &i) == DAGU_HEXFS_OK && i == 5u);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"F", 1u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fseek(&gFs, fd, 0, 0u) == DAGU_HEXFS_OK);
    std::memset(back, 0, sizeof(back));
    CHECK(dagu_hexfs_fread(&gFs, fd, back, 6u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 6u && std::memcmp(back, "ABCDEF", 6) == 0 && eof != 0);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* "r+" overwrites without truncating, and a seek past EOF leaves a zero-filled gap. */
    CHECK(dagu_hexfs_fopen(&gFs, kFile, "r+", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"z", 1u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fseek(&gFs, fd, 10, 0u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"Q", 1u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, kFile, &st) == DAGU_HEXFS_OK && st.size == 11u);
    std::memset(back, 0, sizeof(back));
    CHECK(slurp(&gFs, kFile, (CHAR8 *)back, sizeof(back), &rc) == 11u);
    CHECK(rc == DAGU_HEXFS_OK);
    CHECK(back[0] == 'z');
    for (i = 6u; i < 10u; i++) {
        CHECK(back[i] == 0u);
    }
    CHECK(back[10] == 'Q');

    /* Growth in the middle must not corrupt its neighbours (exercises the compactor). */
    std::memset(buf, 'A', 100u);
    CHECK(dagu_hexfs_fopen(&gFs, kF1, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, buf, 100u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    std::memset(buf, 'B', 100u);
    CHECK(dagu_hexfs_fopen(&gFs, kF2, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, buf, 100u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    std::memset(buf, 'C', 100u);
    CHECK(dagu_hexfs_fopen(&gFs, kF3, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, buf, 100u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    std::memset(buf, '2', sizeof(buf));
    CHECK(dagu_hexfs_fopen(&gFs, kF2, "a", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, buf, sizeof(buf), &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    std::memset(back, 0, sizeof(back));
    CHECK(slurp(&gFs, kF1, (CHAR8 *)back, sizeof(back), &rc) == 100u);
    CHECK(rc == DAGU_HEXFS_OK);
    for (i = 0u; i < 100u; i++) {
        CHECK(back[i] == 'A');
    }
    std::memset(back, 0, sizeof(back));
    CHECK(slurp(&gFs, kF3, (CHAR8 *)back, sizeof(back), &rc) == 100u);
    CHECK(rc == DAGU_HEXFS_OK);
    for (i = 0u; i < 100u; i++) {
        CHECK(back[i] == 'C');
    }
    std::memset(back, 0, sizeof(back));
    CHECK(slurp(&gFs, kF2, (CHAR8 *)back, sizeof(back), &rc) == (100u + sizeof(buf)));
    CHECK(rc == DAGU_HEXFS_OK);
    for (i = 0u; i < 100u; i++) {
        CHECK(back[i] == 'B');
    }
    CHECK(back[100] == '2');
    CHECK(back[100u + sizeof(buf) - 1u] == '2');
}

/* ---------------------------------------------------------------------------------------------
 * 9. mkdir / remove streams
 * ------------------------------------------------------------------------------------------- */
void test_dir_ops()
{
    static const CHAR8 kFile[] = "/mnt/custom/a/b/data.bin";
    DaguHexFsStat st;
    UINT32 fd = 0;
    UINT32 written = 0;
    static Listing listing;

    reset();

    CHECK(dagu_hexfs_mkdir(&gFs, "/mnt/custom/a/b", 0755u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/custom", &st) == DAGU_HEXFS_OK && st.isDir != 0);
    list_dir(&gFs, "/mnt/custom", &listing);
    CHECK(listing.count == 1u && std::strcmp(listing.names[0], "a") == 0);
    CHECK(listing.isDir[0] != 0u);

    CHECK(dagu_hexfs_fopen(&gFs, kFile, "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"data", 4u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/custom/a") == DAGU_HEXFS_ENOTEMPTY);
    CHECK(dagu_hexfs_fremove(&gFs, kFile) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, kFile, &st) == DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/custom/a/b") == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/custom/a") == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/custom") == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/custom", &st) == DAGU_HEXFS_ENOENT);

    /* Frozen tree: no mkdir, no remove, no write. */
    CHECK(dagu_hexfs_mkdir(&gFs, "/vendor/etc/sensors/extra", 0755u) == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_mkdir(&gFs, "/vendor/etc/sensors/config/sm8250_tcs3701.json", 0755u) ==
          DAGU_HEXFS_EEXIST);
    CHECK(dagu_hexfs_fremove(&gFs, "/vendor/etc/sensors/sns_reg_config") == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_fremove(&gFs, "/sys/devices/soc0") == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_mkdir(&gFs, "/sys/devices/soc0/new", 0755u) == DAGU_HEXFS_EACCES);

    /* Removing an open file is refused; closing it releases the slot. */
    CHECK(dagu_hexfs_mkdir(&gFs, "/mnt/custom", 0755u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/custom/open.bin", "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/custom/open.bin") == DAGU_HEXFS_EBUSY);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/custom/open.bin") == DAGU_HEXFS_OK);

    /* A relative scratch path materialises its parent so readdir agrees with stat. */
    CHECK(dagu_hexfs_fopen(&gFs, "scratch/x.bin", "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"r", 1u, &written) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "scratch", &st) == DAGU_HEXFS_OK && st.isDir != 0);
    list_dir(&gFs, "scratch", &listing);
    CHECK(listing.count == 1u && std::strcmp(listing.names[0], "x.bin") == 0);
    CHECK(dagu_hexfs_fremove(&gFs, "scratch/x.bin") == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fremove(&gFs, "scratch") == DAGU_HEXFS_OK);
}

/* ---------------------------------------------------------------------------------------------
 * 10. capacity limits and the full pool
 * ------------------------------------------------------------------------------------------- */
void test_limits()
{
    DaguHexFsStat st;
    UINT32 fd[16];
    UINT32 i;
    UINT32 written = 0;
    UINT8 chunk[65536];
    INT32 rc;

    reset();

    /* 16 concurrent file handles. */
    for (i = 0u; i < DAGU_HEXFS_MAX_FDS; i++) {
        CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "r", &fd[i]) ==
              DAGU_HEXFS_OK);
    }
    {
        UINT32 extra = 0;
        CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "r", &extra) ==
              DAGU_HEXFS_EMFILE);
        CHECK(extra == 0u);
    }
    for (i = 0u; i < DAGU_HEXFS_MAX_FDS; i++) {
        CHECK(dagu_hexfs_fclose(&gFs, fd[i]) == DAGU_HEXFS_OK);
    }
    CHECK(dagu_hexfs_fclose(&gFs, fd[0]) == DAGU_HEXFS_EBADF);

    /* 8 concurrent directory handles. */
    {
        UINT64 dir[8];
        UINT64 extra = 0;
        for (i = 0u; i < DAGU_HEXFS_MAX_DIR_HANDLES; i++) {
            CHECK(dagu_hexfs_opendir(&gFs, "/vendor/etc/sensors/config", &dir[i]) ==
                  DAGU_HEXFS_OK);
        }
        CHECK(dagu_hexfs_opendir(&gFs, "/vendor/etc/sensors/config", &extra) == DAGU_HEXFS_EMFILE);
        CHECK(extra == 0u);
        for (i = 0u; i < DAGU_HEXFS_MAX_DIR_HANDLES; i++) {
            CHECK(dagu_hexfs_closedir(&gFs, dir[i]) == DAGU_HEXFS_OK);
        }
    }

    /* 64 scratch files. */
    for (i = 0u; i < DAGU_HEXFS_MAX_WRITE_FILES; i++) {
        CHAR8 path[DAGU_HEXFS_PATH_MAX];
        std::snprintf(path, sizeof(path), "/mnt/t/f%02u", i);
        CHECK(dagu_hexfs_fopen(&gFs, path, "w", &fd[0]) == DAGU_HEXFS_OK);
        CHECK(dagu_hexfs_fclose(&gFs, fd[0]) == DAGU_HEXFS_OK);
    }
    {
        UINT32 extra = 0;
        CHECK(dagu_hexfs_fopen(&gFs, "/mnt/t/overflow", "w", &extra) == DAGU_HEXFS_ENOSPC);
        CHECK(extra == 0u);
    }
    for (i = 0u; i < DAGU_HEXFS_MAX_WRITE_FILES; i++) {
        CHAR8 path[DAGU_HEXFS_PATH_MAX];
        std::snprintf(path, sizeof(path), "/mnt/t/f%02u", i);
        CHECK(dagu_hexfs_fremove(&gFs, path) == DAGU_HEXFS_OK);
    }
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/t/f00", &st) == DAGU_HEXFS_ENOENT);

    /* The whole pool: fill it chunk by chunk, then one more byte must fail with ENOSPC. The
     * loop is derived from DAGU_HEXFS_POOL_BYTES, so growing the pool (128 KiB -> 512 KiB for
     * the registry expansion) cannot silently turn this into a passing no-op. */
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/pool.bin", "w", &fd[0]) == DAGU_HEXFS_OK);
    std::memset(chunk, 0x5A, sizeof(chunk));
    {
        const UINT32 chunks = DAGU_HEXFS_POOL_BYTES / (UINT32)sizeof(chunk);
        UINT32 c;
        CHECK(chunks >= 2u);
        for (c = 0u; c < chunks; c++) {
            CHECK(dagu_hexfs_fwrite(&gFs, fd[0], chunk, sizeof(chunk), &written) ==
                  DAGU_HEXFS_OK);
            CHECK(written == sizeof(chunk));
        }
        rc = dagu_hexfs_fwrite(&gFs, fd[0], chunk, 1u, &written);
        CHECK(rc == DAGU_HEXFS_ENOSPC);
        CHECK(written == 0u);
        CHECK(dagu_hexfs_flen(&gFs, fd[0], &written) == DAGU_HEXFS_OK);
        CHECK(written == chunks * (UINT32)sizeof(chunk));
    }
    CHECK(dagu_hexfs_fclose(&gFs, fd[0]) == DAGU_HEXFS_OK);
    /* Removing the big file makes the pool usable again. */
    CHECK(dagu_hexfs_fremove(&gFs, "/mnt/pool.bin") == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/pool.bin", "w", &fd[0]) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd[0], chunk, 4096u, &written) == DAGU_HEXFS_OK);
    CHECK(written == 4096u);
    CHECK(dagu_hexfs_fclose(&gFs, fd[0]) == DAGU_HEXFS_OK);

    /* The longest registry group name the sensor PD really writes: 104 characters of path, 94
     * of file name. This used to fail with ENAMETOOLONG under the old 96-byte budget. */
    {
        UINT8 byte = 0u;
        UINT32 count = 0u;
        BOOL eof = 0;
        CHECK(std::strlen(kLongGroupPath) == 104u);
        CHECK(dagu_hexfs_fopen(&gFs, kLongGroupPath, "w", &fd[0]) == DAGU_HEXFS_OK);
        CHECK(dagu_hexfs_fwrite(&gFs, fd[0], (const UINT8 *)"grp", 3u, &written) ==
              DAGU_HEXFS_OK);
        CHECK(dagu_hexfs_fclose(&gFs, fd[0]) == DAGU_HEXFS_OK);
        CHECK(dagu_hexfs_stat(&gFs, kLongGroupPath, &st) == DAGU_HEXFS_OK);
        CHECK(st.size == 3u && st.writable != 0);
        CHECK(dagu_hexfs_fopen(&gFs, kLongGroupPath, "r", &fd[0]) == DAGU_HEXFS_OK);
        CHECK(dagu_hexfs_fread(&gFs, fd[0], &byte, 1u, &count, &eof) == DAGU_HEXFS_OK);
        CHECK(byte == (UINT8)'g' && count == 1u && eof == 0);
        CHECK(dagu_hexfs_fclose(&gFs, fd[0]) == DAGU_HEXFS_OK);
        CHECK(dagu_hexfs_fremove(&gFs, kLongGroupPath) == DAGU_HEXFS_OK);
    }

    /* A path over the new 192-byte RAM budget is refused instead of silently truncated. */
    {
        CHAR8 longPath[DAGU_HEXFS_PATH_MAX];
        UINT32 n = 0u;
        const CHAR8 *prefix = "/mnt/long/";
        while (prefix[n] != '\0') {
            longPath[n] = prefix[n];
            n++;
        }
        while (n < DAGU_HEXFS_NAME_MAX + 16u) {
            longPath[n++] = 'x';
        }
        longPath[n] = '\0';
        CHECK(std::strlen(longPath) == DAGU_HEXFS_NAME_MAX + 16u);
        CHECK(dagu_hexfs_fopen(&gFs, longPath, "w", &fd[0]) == DAGU_HEXFS_ENAMETOOLONG);
        CHECK(fd[0] == 0u);
        CHECK(dagu_hexfs_mkdir(&gFs, longPath, 0755u) == DAGU_HEXFS_ENAMETOOLONG);
    }

    /* A path over PATH_MAX is refused by the normalizer, never truncated. */
    {
        CHAR8 huge[DAGU_HEXFS_PATH_MAX + 32u];
        UINT32 n;
        for (n = 0u; n < sizeof(huge) - 1u; n++) {
            huge[n] = 'a';
        }
        huge[sizeof(huge) - 1u] = '\0';
        CHECK(dagu_hexfs_fopen(&gFs, huge, "r", &fd[0]) == DAGU_HEXFS_EINVAL);
    }
}

/* ---------------------------------------------------------------------------------------------
 * 11. error paths and two independent contexts
 * ------------------------------------------------------------------------------------------- */
void test_errors_and_instances()
{
    DaguHexFsStat st;
    UINT32 fd = 0xDEADBEEFu;
    UINT32 got = 0;
    BOOL eof = 0;
    UINT8 byte = 0;
    UINT32 ndx = 0;
    UINT64 dir = 0;
    CHAR8 name[32];
    CHAR8 canon[32];

    /* A zeroed context that was never initialized is rejected, not mis-parsed. */
    {
        static DaguHexFs raw;
        std::memset(&raw, 0, sizeof(raw));
        CHECK(dagu_hexfs_stat(&raw, "/sys/devices/soc0/soc_id", &st) == DAGU_HEXFS_EINVAL);
    }
    CHECK(dagu_hexfs_init(nullptr) == DAGU_HEXFS_EINVAL);

    reset();
    CHECK(dagu_hexfs_fopen(&gFs, nullptr, "r", &fd) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", nullptr, &fd) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "q", &fd) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "rw", &fd) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "r", nullptr) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fopen(&gFs, "/vendor/etc/sensors/config", "r", &fd) == DAGU_HEXFS_EISDIR);
    CHECK(dagu_hexfs_fopen(&gFs, "/vendor/etc/sensors/sns_reg_config", "w", &fd) ==
          DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_fopen(&gFs, "/vendor/etc/sensors/sns_reg_config", "r+", &fd) ==
          DAGU_HEXFS_EACCES);
    CHECK(fd == 0u);
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/nope.bin", "r", &fd) == DAGU_HEXFS_ENOENT);

    CHECK(dagu_hexfs_fread(&gFs, 0u, &byte, 1u, &got, &eof) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_fread(&gFs, 1u, &byte, 1u, &got, &eof) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_fseek(&gFs, 1u, 0, 0u) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_ftell(&gFs, 1u, &ndx) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_flen(&gFs, 1u, &ndx) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_fclose(&gFs, 0u) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_closedir(&gFs, 0u) == DAGU_HEXFS_EBADF);

    CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "r", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fread(&gFs, fd, nullptr, 1u, &got, &eof) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fread(&gFs, fd, &byte, 1u, nullptr, &eof) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fread(&gFs, fd, &byte, 1u, &got, nullptr) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, &byte, 1u, &ndx) == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_fseek(&gFs, fd, 0, 3u) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fseek(&gFs, fd, -1, 0u) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fseek(&gFs, fd, 0, 2u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fseek(&gFs, fd, -100, 2u) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_opendir(&gFs, "/vendor/etc/sensors/sns_reg_config", &dir) ==
          DAGU_HEXFS_ENOTDIR);
    CHECK(dagu_hexfs_opendir(&gFs, "/does/not/exist", &dir) == DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_readdir(&gFs, 0u, name, sizeof(name), &ndx, &eof) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_readdir(&gFs, 1u, name, sizeof(name), &ndx, &eof) == DAGU_HEXFS_EBADF);
    CHECK(dagu_hexfs_readdir(&gFs, 1u, nullptr, sizeof(name), &ndx, &eof) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_closedir(&gFs, 1u) == DAGU_HEXFS_EBADF);

    CHECK(dagu_hexfs_mkdir(&gFs, nullptr, 0755u) == DAGU_HEXFS_EINVAL);
    CHECK(dagu_hexfs_fremove(&gFs, "/no/such/file") == DAGU_HEXFS_ENOENT);

    /* Normalizer: repeated and trailing slashes collapse; "/" is root. */
    CHECK(dagu_hexfs_canon_("//mnt///t//", canon, sizeof(canon)) == DAGU_HEXFS_OK);
    CHECK(std::strcmp(canon, "/mnt/t") == 0);
    CHECK(dagu_hexfs_canon_("///", canon, sizeof(canon)) == DAGU_HEXFS_OK);
    CHECK(std::strcmp(canon, "/") == 0);

    /* Two contexts share nothing but the .rodata image. */
    CHECK(dagu_hexfs_init(&gFs2) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/shared.bin", "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"one", 3u, &ndx) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs2, "/mnt/shared.bin", &st) == DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/shared.bin", &st) == DAGU_HEXFS_OK && st.size == 3u);

    CHECK(dagu_hexfs_fopen(&gFs2, "/sys/devices/soc0/hw_platform", "r", &fd) == DAGU_HEXFS_OK);
    std::memset(name, 0, sizeof(name));
    CHECK(dagu_hexfs_fread(&gFs2, fd, (UINT8 *)name, 4u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 4u && std::memcmp(name, "DAGU", 4) == 0);
    CHECK(dagu_hexfs_fclose(&gFs2, fd) == DAGU_HEXFS_OK);
}

static void test_dotdot_rename_and_ftrunc()
{
    CHAR8 canon[DAGU_HEXFS_PATH_MAX];
    UINT32 fd = 0u, wrote = 0u, got = 0u, isDir = 0u;
    UINT64 dir = 0u;
    BOOL eof = 0;
    DaguHexFsStat st;
    UINT8 buf[32];
    CHAR8 name[DAGU_HEXFS_NAME_MAX];

    CHECK(dagu_hexfs_init(&gFs) == DAGU_HEXFS_OK);

    /* '..' and '.' path normalization, matching SLPI's real sns_reg paths. */
    CHECK(dagu_hexfs_canon_("/mnt/vendor/persist/sensors/registry/registry/../temp.json",
                            canon, sizeof(canon)) == DAGU_HEXFS_OK);
    CHECK(std::strcmp(canon, "/mnt/vendor/persist/sensors/registry/temp.json") == 0);
    CHECK(dagu_hexfs_canon_("/mnt/vendor/persist/sensors/registry/registry/./../sns_reg_version",
                            canon, sizeof(canon)) == DAGU_HEXFS_OK);
    CHECK(std::strcmp(canon, "/mnt/vendor/persist/sensors/registry/sns_reg_version") == 0);
    CHECK(dagu_hexfs_canon_("/../../a/b/../c/.", canon, sizeof(canon)) == DAGU_HEXFS_OK);
    CHECK(std::strcmp(canon, "/a/c") == 0);

    /* sns_reg atomic write pattern: write temp.json via '../temp.json', then frename into registry/. */
    CHECK(dagu_hexfs_mkdir(&gFs, "/mnt/vendor/persist/sensors/registry/registry", 0755u) ==
          DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/vendor/persist/sensors/registry/registry/../sns_reg_version",
                           "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"v1", 2u, &wrote) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/sns_reg_version", &st) ==
          DAGU_HEXFS_OK && st.size == 2u);

    /* Write temp.json and rename to registry/ak991x_0_platform. */
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/vendor/persist/sensors/registry/registry/../temp.json",
                           "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"{\"grp\":1}", 9u, &wrote) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_rename(&gFs,
                            "/mnt/vendor/persist/sensors/registry/registry/../temp.json",
                            "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform") ==
          DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/temp.json", &st) ==
          DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform",
                          &st) == DAGU_HEXFS_OK && st.size == 9u);

    /* Overwrite an existing group atomically via rename. */
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/vendor/persist/sensors/registry/registry/../temp.json",
                           "w", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"{\"grp\":22}", 10u, &wrote) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_rename(&gFs,
                            "/mnt/vendor/persist/sensors/registry/registry/../temp.json",
                            "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform") ==
          DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform",
                           "r", &fd) == DAGU_HEXFS_OK);
    std::memset(buf, 0, sizeof(buf));
    CHECK(dagu_hexfs_fread(&gFs, fd, buf, sizeof(buf), &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 10u && std::memcmp(buf, "{\"grp\":22}", 10) == 0);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    /* readdir on registry/registry sees ONLY ak991x_0_platform (no bogus '..' child). */
    CHECK(dagu_hexfs_opendir(&gFs, "/mnt/vendor/persist/sensors/registry/registry", &dir) ==
          DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_readdir(&gFs, dir, name, sizeof(name), &isDir, &eof) == DAGU_HEXFS_OK);
    CHECK(!eof && !isDir && std::strcmp(name, "ak991x_0_platform") == 0);
    CHECK(dagu_hexfs_readdir(&gFs, dir, name, sizeof(name), &isDir, &eof) == DAGU_HEXFS_OK);
    CHECK(eof);
    CHECK(dagu_hexfs_closedir(&gFs, dir) == DAGU_HEXFS_OK);

    /* Rename error edges: ENOENT, EACCES (RO), EISDIR, same-path no-op. */
    CHECK(dagu_hexfs_rename(&gFs, "/no/such", "/mnt/x") == DAGU_HEXFS_ENOENT);
    CHECK(dagu_hexfs_rename(&gFs, "/sys/devices/soc0/soc_id", "/mnt/x") == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_rename(&gFs, "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform",
                            "/sys/devices/soc0/soc_id") == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_rename(&gFs, "/mnt/vendor/persist/sensors/registry/registry", "/mnt/x") ==
          DAGU_HEXFS_EISDIR);
    CHECK(dagu_hexfs_rename(&gFs, "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform",
                            "/mnt/vendor/persist/sensors/registry/registry/ak991x_0_platform") ==
          DAGU_HEXFS_OK);

    /* ftrunc: shrink, zero-extend, and RO rejection. */
    CHECK(dagu_hexfs_fopen(&gFs, "/mnt/vendor/persist/sensors/registry/trunc.bin", "w+", &fd) ==
          DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fwrite(&gFs, fd, (const UINT8 *)"abcdef", 6u, &wrote) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftrunc(&gFs, fd, 3u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_stat(&gFs, "/mnt/vendor/persist/sensors/registry/trunc.bin", &st) ==
          DAGU_HEXFS_OK && st.size == 3u);
    CHECK(dagu_hexfs_ftrunc(&gFs, fd, 6u) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_fseek(&gFs, fd, 0, 0u) == DAGU_HEXFS_OK);
    std::memset(buf, 0xFF, sizeof(buf));
    CHECK(dagu_hexfs_fread(&gFs, fd, buf, 6u, &got, &eof) == DAGU_HEXFS_OK);
    CHECK(got == 6u && std::memcmp(buf, "abc\0\0\0", 6) == 0);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);

    CHECK(dagu_hexfs_fopen(&gFs, "/sys/devices/soc0/soc_id", "r", &fd) == DAGU_HEXFS_OK);
    CHECK(dagu_hexfs_ftrunc(&gFs, fd, 1u) == DAGU_HEXFS_EACCES);
    CHECK(dagu_hexfs_fclose(&gFs, fd) == DAGU_HEXFS_OK);
}

} /* namespace */

int main()
{
    test_generated_table();
    test_ro_files();
    test_paths_aliases();
    test_readdir_ro();
    test_search_env();
    test_registry_roundtrip();
    test_lazy_truncate();
    test_append_rw_and_compactor();
    test_dir_ops();
    test_limits();
    test_errors_and_instances();
    test_dotdot_rename_and_ftrunc();

    std::printf("sensors_hexfs_test: %d passed, %d failed\n", gPass, gFail);
    return (gFail == 0) ? 0 : 1;
}
