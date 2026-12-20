/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * audio_acdb_test.cpp -- host test for package/drivers/Audio/dsp/DaguAcdbParser.c
 *
 * Covers the pure-C Qualcomm QCMSNDDB ACDB parser:
 *   - synthetic ACFP pack headers (valid, empty, truncated, out-of-bounds)
 *   - synthetic QCMSNDDB containers and chunk scanner (device/global props,
 *     topology mapping, AMDB dynamic-module detection, param_hdr_v3 packing)
 *   - corrupt / truncated / overflowing inputs are rejected
 *   - real dagu ACDB blobs under package/drivers/Audio/firmware/acdbdata/
 *     pin the exact parsed facts (speaker 15 / 48000 / 0x11131 and 0x11130,
 *     mic 15002 / 48000 / 0x11132, global 0x12e47 == 16860 bytes)
 *
 * Build/run (from the repo root):
 *   clang -std=c11 -Wall -Wextra -Werror \
 *       -Ipackage/core/Common -Ipackage/drivers/Audio/dsp \
 *       -c package/drivers/Audio/dsp/DaguAcdbParser.c -o /tmp/DaguAcdbParser.o
 *   clang++ -std=c++20 -Wall -Wextra -Werror \
 *       -Ipackage/core/Common -Ipackage/drivers/Audio/dsp \
 *       package/drivers/Audio/tests/audio_acdb_test.cpp /tmp/DaguAcdbParser.o \
 *       -o /tmp/audio_acdb_test
 *   codesign --force --sign - /tmp/audio_acdb_test
 *   /tmp/audio_acdb_test
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "DaguAcdbParser.h"

namespace {

unsigned gChecks;
unsigned gFailures;

void check(bool ok, const char *what, int line)
{
    ++gChecks;
    if (!ok) {
        ++gFailures;
        std::printf("FAIL %s:%d: %s\n", __FILE__, line, what);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

using Bytes = std::vector<UINT8>;

/* ---------------- byte helpers ---------------- */

void append_u32(Bytes &b, UINT32 v)
{
    b.push_back(static_cast<UINT8>(v & 0xFFu));
    b.push_back(static_cast<UINT8>((v >> 8) & 0xFFu));
    b.push_back(static_cast<UINT8>((v >> 16) & 0xFFu));
    b.push_back(static_cast<UINT8>((v >> 24) & 0xFFu));
}

void append_bytes(Bytes &b, const UINT8 *p, size_t n)
{
    b.insert(b.end(), p, p + n);
}

void append_bytes(Bytes &b, const Bytes &x)
{
    b.insert(b.end(), x.begin(), x.end());
}

void put_u32_at(Bytes &b, size_t off, UINT32 v)
{
    b[off + 0] = static_cast<UINT8>(v & 0xFFu);
    b[off + 1] = static_cast<UINT8>((v >> 8) & 0xFFu);
    b[off + 2] = static_cast<UINT8>((v >> 16) & 0xFFu);
    b[off + 3] = static_cast<UINT8>((v >> 24) & 0xFFu);
}

UINT16 rd16_at(const Bytes &b, size_t off)
{
    return static_cast<UINT16>(b[off] | (static_cast<UINT16>(b[off + 1]) << 8));
}

UINT32 rd32_at(const Bytes &b, size_t off)
{
    return static_cast<UINT32>(b[off])
         | (static_cast<UINT32>(b[off + 1]) << 8)
         | (static_cast<UINT32>(b[off + 2]) << 16)
         | (static_cast<UINT32>(b[off + 3]) << 24);
}

UINT32 rd32_ptr(const UINT8 *p)
{
    return static_cast<UINT32>(p[0])
         | (static_cast<UINT32>(p[1]) << 8)
         | (static_cast<UINT32>(p[2]) << 16)
         | (static_cast<UINT32>(p[3]) << 24);
}

Bytes pattern(UINT32 len, UINT8 seed)
{
    Bytes b(len);
    for (UINT32 i = 0; i < len; i++) {
        b[i] = static_cast<UINT8>(seed + i * 7u);
    }
    return b;
}

/* ---------------- QCMSNDDB fixture builders ---------------- */

void append_chunk(Bytes &body, const std::string &name, const Bytes &payload)
{
    UINT8 nm[8];
    std::memset(nm, ' ', sizeof(nm));
    for (size_t i = 0; i < name.size() && i < 8u; i++) {
        nm[i] = static_cast<UINT8>(name[i]);
    }
    append_bytes(body, nm, 8);
    append_u32(body, static_cast<UINT32>(payload.size()));
    append_bytes(body, payload);
}

Bytes make_container(const char *category,
                     const std::vector<std::pair<std::string, Bytes>> &chunks)
{
    Bytes body;
    for (const auto &c : chunks) {
        append_chunk(body, c.first, c.second);
    }
    Bytes out(DAGU_ACDB_CONTAINER_HEADER_BYTES, 0);
    std::memcpy(out.data(), "QCMSNDDB", 8);
    std::memcpy(out.data() + 16, category, 4);
    put_u32_at(out, 24, static_cast<UINT32>(body.size()));
    put_u32_at(out, 28, static_cast<UINT32>(body.size()));
    append_bytes(out, body);
    return out;
}

struct Pool {
    Bytes data;

    UINT32 add(const Bytes &payload)
    {
        UINT32 off = static_cast<UINT32>(data.size());
        append_u32(data, static_cast<UINT32>(payload.size()));
        append_bytes(data, payload);
        return off;
    }
};

struct DevProp {
    UINT32 dev;
    UINT32 prop;
    UINT32 off;
};

Bytes make_dproplut(const std::vector<DevProp> &entries)
{
    Bytes b;
    append_u32(b, static_cast<UINT32>(entries.size()));
    for (const auto &e : entries) {
        append_u32(b, e.dev);
        append_u32(b, e.prop);
        append_u32(b, e.off);
    }
    return b;
}

Bytes make_gproplut(const std::vector<std::pair<UINT32, UINT32>> &entries)
{
    Bytes b;
    append_u32(b, static_cast<UINT32>(entries.size()));
    for (const auto &e : entries) {
        append_u32(b, e.first);
        append_u32(b, e.second);
    }
    return b;
}

struct CalParam {
    UINT32 module_id;
    UINT32 instance_id;
    UINT32 param_id;
    UINT32 pool_off;
};

struct AvdbBuilder {
    Pool pool;
    Bytes cdf;
    Bytes dot;
    Bytes lut_rows;
    UINT32 row_count = 0;

    void add_row(UINT32 dev, UINT32 sr, UINT32 app,
                 const std::vector<CalParam> &params,
                 bool bad_cdf_off = false, bool bad_dot_count = false)
    {
        UINT32 cdf_off = bad_cdf_off ? 0xFFFFFF00u : static_cast<UINT32>(cdf.size());
        if (!bad_cdf_off) {
            append_u32(cdf, static_cast<UINT32>(params.size()));
            for (const auto &p : params) {
                append_u32(cdf, p.module_id);
                append_u32(cdf, p.instance_id);
                append_u32(cdf, p.param_id);
            }
        }
        UINT32 dot_off = static_cast<UINT32>(dot.size());
        append_u32(dot, static_cast<UINT32>(params.size() + (bad_dot_count ? 1u : 0u)));
        for (const auto &p : params) {
            append_u32(dot, p.pool_off);
        }
        if (bad_dot_count) {
            append_u32(dot, 0u);
        }
        append_u32(lut_rows, dev);
        append_u32(lut_rows, sr);
        append_u32(lut_rows, app);
        append_u32(lut_rows, cdf_off);
        append_u32(lut_rows, dot_off);
        ++row_count;
    }

    Bytes lut_payload() const
    {
        Bytes b;
        append_u32(b, row_count);
        append_bytes(b, lut_rows);
        return b;
    }
};

/* mode: 0 = valid, 1 = CDOT count mismatch, 2 = CDFT offset out of bounds,
 *       3 = DATAPOOL offset out of bounds, 4 = 0x113ad length not a multiple of 8 */
Bytes build_avdb(int mode)
{
    AvdbBuilder ab;

    Bytes topo_map;
    if (mode == 4) {
        topo_map.assign(6, 0xAB);
    } else {
        /* Raw {app_type, topology_id} pairs, no count prefix. */
        append_u32(topo_map, 0x11131u);
        append_u32(topo_map, 0x10010314u);
        append_u32(topo_map, 0x11130u);
        append_u32(topo_map, 0x1000a100u);
    }
    UINT32 off_topo_map = ab.pool.add(topo_map);
    Bytes base_topo;
    append_u32(base_topo, 0x1000feeeu);
    UINT32 off_base_topo = ab.pool.add(base_topo);

    UINT32 off_p68 = ab.pool.add(pattern(68, 0x11));
    UINT32 off_p176 = ab.pool.add(pattern(176, 0x22));
    UINT32 off_p5 = ab.pool.add(pattern(5, 0x33));
    UINT32 off_p4 = ab.pool.add(pattern(4, 0x44));

    std::vector<DevProp> devprops = {
        {15u, 0x113adu, off_topo_map},
        {15u, 0x113afu, off_base_topo},
        {7u, 0x1234u, off_p4},
    };

    std::vector<CalParam> row_static = {
        {0x1031fu, 0u, 0x1031cu, off_p68},
        {0x10c2au, 1u, 0x10c49u, off_p176},
        {0x1031fu, 0u, 0x1031du, off_p5},
    };
    if (mode == 3) {
        row_static[0].pool_off = 0xFFFFFF00u;
    }
    ab.add_row(15u, 48000u, 0x11131u, row_static, mode == 2, mode == 1);
    ab.add_row(15u, 48000u, 0x11130u,
               {{0x100108dbu, 0u, 0x10727u, off_p4}});
    ab.add_row(15u, 48000u, 0u,
               {{0x1031fu, 0u, 0x1031cu, off_p4}});
    ab.add_row(15u, 48000u, 0x1113cu, {});
    ab.add_row(4u, 48000u, 0x11132u,
               {{0x1000a020u, 0x8000u, 0x1000a005u, off_p68}});

    std::vector<std::pair<std::string, Bytes>> chunks;
    chunks.push_back({"DPROPLUT", make_dproplut(devprops)});
    chunks.push_back({"DATAPOOL", ab.pool.data});
    chunks.push_back({"AGIILUT0", ab.lut_payload()});
    chunks.push_back({"AGIICDFT", ab.cdf});
    chunks.push_back({"AGIICDOT", ab.dot});
    return make_container("AVDB", chunks);
}

Bytes build_global()
{
    Pool pool;
    UINT32 off_custom = pool.add(pattern(16, 0x77));
    UINT32 off_other = pool.add(pattern(4, 0x55));
    std::vector<std::pair<UINT32, UINT32>> entries = {
        {0x12e47u, off_custom},
        {0x1234u, off_other},
    };
    std::vector<std::pair<std::string, Bytes>> chunks;
    chunks.push_back({"GPROPLUT", make_gproplut(entries)});
    chunks.push_back({"DATAPOOL", pool.data});
    return make_container("GCDB", chunks);
}

/* AVCS topology table (global property 0x132ac): u32 total_topos followed by variable-length
 * entries {version, topology_id, area_bit_mask, num_modules} + module records. */
Bytes make_avcs_entry(UINT32 version, UINT32 topology_id, UINT32 area, UINT32 nmods, UINT8 seed)
{
    Bytes e;
    append_u32(e, version);
    append_u32(e, topology_id);
    append_u32(e, area);
    append_u32(e, nmods);
    const UINT32 nwords = version == 2u ? nmods * 2u : nmods;
    for (UINT32 i = 0; i < nwords; i++) {
        append_u32(e, 0x1000u + seed + i);
    }
    return e;
}

Bytes make_avcs_blob(const std::vector<Bytes> &entries)
{
    Bytes blob;
    append_u32(blob, static_cast<UINT32>(entries.size()));
    for (const auto &e : entries) {
        append_bytes(blob, e);
    }
    return blob;
}

Bytes make_global_with_avcs(const Bytes &blob)
{
    Pool pool;
    const UINT32 off = pool.add(blob);
    std::vector<std::pair<UINT32, UINT32>> entries = {
        {DAGU_ACDB_GPROP_AVCS_TOPOLOGIES, off},
    };
    std::vector<std::pair<std::string, Bytes>> chunks;
    chunks.push_back({"GPROPLUT", make_gproplut(entries)});
    chunks.push_back({"DATAPOOL", pool.data});
    return make_container("GCDB", chunks);
}

/* ---------------- AMDB fixture builders ---------------- */

void append_padded_string(Bytes &b, const std::string &s)
{
    size_t padded = (s.size() + 3u) & ~static_cast<size_t>(3u);
    append_u32(b, static_cast<UINT32>(padded));
    append_bytes(b, reinterpret_cast<const UINT8 *>(s.data()), s.size());
    for (size_t i = s.size(); i < padded; i++) {
        b.push_back(0u);
    }
}

Bytes make_amdb_block(UINT32 module_id, const char *so_name,
                      const char *capi_name, const char *display)
{
    Bytes recs;

    /* b0: tag 0x131b0, payload {u32 index, u32 module_id}. */
    append_u32(recs, 0x131b0u);
    append_u32(recs, 1u);
    append_u32(recs, 0x18u);
    append_u32(recs, 0u);
    append_u32(recs, module_id);
    append_u32(recs, 0u);

    /* b1: tag 0x131b1. */
    append_u32(recs, 0x131b1u);
    append_u32(recs, 1u);
    append_u32(recs, 0x10u);
    append_u32(recs, 0x00010001u);

    /* b2: tag 0x131b2, payload {u32 count, {u32 len, bytes}...}. */
    Bytes b2;
    append_u32(b2, 2u);
    append_padded_string(b2, so_name);
    append_padded_string(b2, capi_name);
    append_u32(recs, 0x131b2u);
    append_u32(recs, 1u);
    append_u32(recs, static_cast<UINT32>(12u + b2.size()));
    append_bytes(recs, b2);

    /* b3: tag 0x131b3, payload {u32 len, bytes}. */
    Bytes b3;
    append_padded_string(b3, display);
    append_u32(recs, 0x131b3u);
    append_u32(recs, 1u);
    append_u32(recs, static_cast<UINT32>(12u + b3.size()));
    append_bytes(recs, b3);

    Bytes block;
    append_u32(block, 1u);
    append_u32(block, 0x10u);
    append_u32(block, 1u);
    append_u32(block, static_cast<UINT32>(16u + recs.size()));
    append_bytes(block, recs);
    return block;
}

Bytes build_amdb()
{
    Bytes mreg;
    append_bytes(mreg, make_amdb_block(0x100108dbu, "capi_v2_dap_cpdp.so",
                                       "capi_v2_dap_cpdp", "DAP_CPDP"));
    append_bytes(mreg, make_amdb_block(0x10027053u, "capi_v2_cirrus_sp.so",
                                       "capi_v2_cirrus_sp", "CIRRUS_SP"));
    std::vector<std::pair<std::string, Bytes>> chunks;
    chunks.push_back({"MREGINFO", mreg});
    return make_container("AMDB", chunks);
}

/* ---------------- ACFP header builder ---------------- */

Bytes make_pack_header(UINT32 flags, UINT32 total_size,
                       UINT32 spk_off, UINT32 spk_len,
                       UINT32 hnd_off, UINT32 hnd_len,
                       UINT32 glb_off, UINT32 glb_len,
                       UINT32 amdb_off, UINT32 amdb_len)
{
    Bytes b(DAGU_ACDB_PACK_HEADER_BYTES, 0);
    std::memcpy(b.data(), "ACFP", 4);
    put_u32_at(b, 4, DAGU_ACDB_PACK_VERSION);
    put_u32_at(b, 8, flags);
    put_u32_at(b, 12, total_size);
    put_u32_at(b, 16, spk_off);
    put_u32_at(b, 20, spk_len);
    put_u32_at(b, 24, hnd_off);
    put_u32_at(b, 28, hnd_len);
    put_u32_at(b, 32, glb_off);
    put_u32_at(b, 36, glb_len);
    put_u32_at(b, 40, amdb_off);
    put_u32_at(b, 44, amdb_len);
    return b;
}

/* ---------------- tests: ACFP ---------------- */

void test_pack_header()
{
    Bytes speaker = build_avdb(0);
    Bytes global = build_global();
    UINT32 total = static_cast<UINT32>(64u + speaker.size() + global.size());
    Bytes pack = make_pack_header(DAGU_ACDB_PACK_FLAG_SPEAKER | DAGU_ACDB_PACK_FLAG_GLOBAL,
                                  total,
                                  64u, static_cast<UINT32>(speaker.size()),
                                  0u, 0u,
                                  static_cast<UINT32>(64u + speaker.size()),
                                  static_cast<UINT32>(global.size()),
                                  0u, 0u);
    append_bytes(pack, speaker);
    append_bytes(pack, global);

    DaguAcdbPackHeader hdr;
    std::memset(&hdr, 0, sizeof(hdr));
    CHECK(dagu_acdb_parse_pack_header(pack.data(), pack.size(), &hdr) == DaguAcdbOk);
    CHECK(hdr.flags == (DAGU_ACDB_PACK_FLAG_SPEAKER | DAGU_ACDB_PACK_FLAG_GLOBAL));
    CHECK(hdr.total_size == total);
    CHECK(hdr.speaker_off == 64u);
    CHECK(hdr.speaker_len == speaker.size());
    CHECK(hdr.handset_off == 0u);
    CHECK(hdr.handset_len == 0u);
    CHECK(hdr.global_off == 64u + speaker.size());
    CHECK(hdr.global_len == global.size());
    CHECK(hdr.amdb_off == 0u);
    CHECK(hdr.amdb_len == 0u);

    /* End-to-end: use the parsed segment offsets to resolve a device prop. */
    const UINT8 *ptr = nullptr;
    UINTN len = 0;
    CHECK(dagu_acdb_find_device_prop(pack.data() + hdr.speaker_off, hdr.speaker_len,
                                     15u, 0x113adu, &ptr, &len) == DaguAcdbOk);
    CHECK(len == 16u);

    /* flags == 0 -> DaguAcdbEmpty. */
    Bytes empty = make_pack_header(0u, 64u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    CHECK(dagu_acdb_parse_pack_header(empty.data(), empty.size(), &hdr) ==
          DaguAcdbEmpty);

    /* Bad magic / version / short header / NULL. */
    Bytes bad = pack;
    bad[0] = 'X';
    CHECK(dagu_acdb_parse_pack_header(bad.data(), bad.size(), &hdr) ==
          DaguAcdbInvalid);
    bad = pack;
    put_u32_at(bad, 4, 2u);
    CHECK(dagu_acdb_parse_pack_header(bad.data(), bad.size(), &hdr) ==
          DaguAcdbInvalid);
    CHECK(dagu_acdb_parse_pack_header(pack.data(), 63u, &hdr) == DaguAcdbInvalid);
    CHECK(dagu_acdb_parse_pack_header(nullptr, pack.size(), &hdr) ==
          DaguAcdbInvalid);
    CHECK(dagu_acdb_parse_pack_header(pack.data(), pack.size(), nullptr) ==
          DaguAcdbInvalid);

    /* total_size beyond the buffer. */
    bad = pack;
    put_u32_at(bad, 12, static_cast<UINT32>(pack.size() + 1u));
    CHECK(dagu_acdb_parse_pack_header(bad.data(), bad.size(), &hdr) ==
          DaguAcdbCorrupt);

    /* Segment extends past total_size. */
    bad = pack;
    put_u32_at(bad, 20, total);
    CHECK(dagu_acdb_parse_pack_header(bad.data(), bad.size(), &hdr) ==
          DaguAcdbCorrupt);

    /* Segment overlaps the 64-byte header. */
    bad = pack;
    put_u32_at(bad, 16, 32u);
    put_u32_at(bad, 20, 4u);
    CHECK(dagu_acdb_parse_pack_header(bad.data(), bad.size(), &hdr) ==
          DaguAcdbCorrupt);

    /* total_size smaller than the header. */
    bad = pack;
    put_u32_at(bad, 12, 32u);
    CHECK(dagu_acdb_parse_pack_header(bad.data(), bad.size(), &hdr) ==
          DaguAcdbCorrupt);
}

/* ---------------- tests: container, props, topology ---------------- */

void test_container_and_lookups()
{
    Bytes avdb = build_avdb(0);
    Bytes global = build_global();

    const UINT8 *ptr = nullptr;
    UINTN len = 0;

    /* Device prop 0x113ad: raw pair array. */
    CHECK(dagu_acdb_find_device_prop(avdb.data(), avdb.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbOk);
    CHECK(len == 16u);
    if (len == 16u) {
        CHECK(rd32_ptr(ptr + 0) == 0x11131u);
        CHECK(rd32_ptr(ptr + 4) == 0x10010314u);
        CHECK(rd32_ptr(ptr + 8) == 0x11130u);
        CHECK(rd32_ptr(ptr + 12) == 0x1000a100u);
    }

    /* Different device id resolves through the same DPROPLUT. */
    CHECK(dagu_acdb_find_device_prop(avdb.data(), avdb.size(), 7u, 0x1234u,
                                     &ptr, &len) == DaguAcdbOk);
    CHECK(len == 4u);
    CHECK(ptr != nullptr && ptr[0] == 0x44u && ptr[3] == 0x59u);

    /* Missing device/prop -> NotFound. */
    CHECK(dagu_acdb_find_device_prop(avdb.data(), avdb.size(), 15u, 0x9999u,
                                     &ptr, &len) == DaguAcdbNotFound);
    CHECK(dagu_acdb_find_device_prop(avdb.data(), avdb.size(), 99u, 0x113adu,
                                     &ptr, &len) == DaguAcdbNotFound);
    CHECK(len == 0u);

    /* NULL outputs -> Invalid. */
    CHECK(dagu_acdb_find_device_prop(avdb.data(), avdb.size(), 15u, 0x113adu,
                                     nullptr, &len) == DaguAcdbInvalid);
    CHECK(dagu_acdb_find_device_prop(avdb.data(), avdb.size(), 15u, 0x113adu,
                                     &ptr, nullptr) == DaguAcdbInvalid);

    /* Global props. */
    CHECK(dagu_acdb_find_global_prop(global.data(), global.size(), 0x12e47u,
                                     &ptr, &len) == DaguAcdbOk);
    CHECK(len == 16u);
    CHECK(ptr != nullptr && ptr[0] == 0x77u && ptr[1] == 0x7eu);
    const UINT8 *ptr2 = nullptr;
    UINTN len2 = 0;
    CHECK(dagu_acdb_get_adm_custom_topologies(global.data(), global.size(),
                                              &ptr2, &len2) == DaguAcdbOk);
    CHECK(ptr2 == ptr && len2 == 16u);
    CHECK(dagu_acdb_find_global_prop(global.data(), global.size(), 0x9999u,
                                     &ptr, &len) == DaguAcdbNotFound);

    /* Topology mapping and app_type == 0 fallback to 0x113af. */
    UINT32 topo = 0;
    CHECK(dagu_acdb_get_app_topology(avdb.data(), avdb.size(), 15u, 0x11131u,
                                     &topo) == DaguAcdbOk);
    CHECK(topo == 0x10010314u);
    CHECK(dagu_acdb_get_app_topology(avdb.data(), avdb.size(), 15u, 0x11130u,
                                     &topo) == DaguAcdbOk);
    CHECK(topo == 0x1000a100u);
    CHECK(dagu_acdb_get_app_topology(avdb.data(), avdb.size(), 15u, 0u,
                                     &topo) == DaguAcdbOk);
    CHECK(topo == 0x1000feeeu);
    CHECK(dagu_acdb_get_app_topology(avdb.data(), avdb.size(), 15u, 0x1113cu,
                                     &topo) == DaguAcdbNotFound);
    CHECK(dagu_acdb_get_app_topology(avdb.data(), avdb.size(), 99u, 0x11131u,
                                     &topo) == DaguAcdbNotFound);
    CHECK(dagu_acdb_get_app_topology(avdb.data(), avdb.size(), 15u, 0x11131u,
                                     nullptr) == DaguAcdbInvalid);

    /* A 0x113ad payload whose length is not a multiple of 8 is corrupt. */
    Bytes bad_topo = build_avdb(4);
    CHECK(dagu_acdb_get_app_topology(bad_topo.data(), bad_topo.size(), 15u,
                                     0x11131u, &topo) == DaguAcdbCorrupt);
}

void test_avcs_topologies()
{
    const Bytes spk = make_avcs_entry(2u, 0x10010314u, 1u, 7u, 0x10u);
    const Bytes mic = make_avcs_entry(2u, 0x10010316u, 1u, 7u, 0x20u);
    const Bytes other = make_avcs_entry(2u, 0x1000cafeu, 1u, 3u, 0x30u);
    const Bytes old = make_avcs_entry(0u, 0x1000beefu, 2u, 2u, 0x40u);
    const Bytes blob = make_avcs_blob({spk, other, mic, old});
    const Bytes global = make_global_with_avcs(blob);

    const UINT8 *ptr = nullptr;
    UINTN plen = 0;
    CHECK(dagu_acdb_find_global_prop(global.data(), global.size(),
                                     DAGU_ACDB_GPROP_AVCS_TOPOLOGIES,
                                     &ptr, &plen) == DaguAcdbOk);
    CHECK(plen == blob.size());

    const UINT32 ids[2] = {0x10010314u, 0x10010316u};
    Bytes out(512, 0);
    UINT32 outBytes = 0u;
    UINT32 found = 0u;
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbOk);
    CHECK(found == 2u);
    CHECK(outBytes == 4u + 72u + 72u);
    CHECK(rd32_at(out, 0) == 2u);
    /* Entry 0: Speaker, verbatim. */
    CHECK(rd32_at(out, 4) == 2u);
    CHECK(rd32_at(out, 8) == 0x10010314u);
    CHECK(rd32_at(out, 12) == 1u);
    CHECK(rd32_at(out, 16) == 7u);
    CHECK(std::memcmp(out.data() + 4, spk.data(), spk.size()) == 0);
    /* Entry 1: Mic, verbatim. */
    CHECK(rd32_at(out, 76) == 2u);
    CHECK(rd32_at(out, 80) == 0x10010316u);
    CHECK(rd32_at(out, 84) == 1u);
    CHECK(rd32_at(out, 88) == 7u);
    CHECK(std::memcmp(out.data() + 76, mic.data(), mic.size()) == 0);

    /* Version-0 entry: 4-byte module records. */
    const UINT32 oldId[1] = {0x1000beefu};
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), oldId, 1u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbOk);
    CHECK(found == 1u && outBytes == 4u + 24u);
    CHECK(rd32_at(out, 4) == 0u && rd32_at(out, 8) == 0x1000beefu);
    CHECK(rd32_at(out, 12) == 2u && rd32_at(out, 16) == 2u);

    /* Duplicate want id: the entry is emitted only once. */
    const UINT32 dupIds[2] = {0x10010314u, 0x10010314u};
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), dupIds, 2u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbOk);
    CHECK(found == 1u && outBytes == 76u);

    /* Duplicate topology ids in the source table: only the first is copied. */
    const Bytes dupGlobal = make_global_with_avcs(make_avcs_blob({spk, spk}));
    CHECK(dagu_acdb_extract_avcs_topologies(dupGlobal.data(), dupGlobal.size(), ids, 2u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbOk);
    CHECK(found == 1u && outBytes == 76u);

    /* Unmatched id / absent property -> NotFound. */
    const UINT32 missingId[1] = {0xdeadbeefu};
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), missingId, 1u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbNotFound);
    const Bytes noAvcs = build_global();
    CHECK(dagu_acdb_extract_avcs_topologies(noAvcs.data(), noAvcs.size(), ids, 2u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbNotFound);

    /* Overflow when the output buffer is too small (even by one byte). */
    Bytes tight(148, 0);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            tight.data(), 147u, &outBytes, &found) ==
          DaguAcdbOverflow);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            tight.data(), 3u, &outBytes, &found) ==
          DaguAcdbOverflow);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            tight.data(), tight.size(), &outBytes, &found) ==
          DaguAcdbOk);
    CHECK(found == 2u && outBytes == 148u);

    /* NULL arguments -> Invalid. */
    CHECK(dagu_acdb_extract_avcs_topologies(nullptr, global.size(), ids, 2u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbInvalid);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), nullptr, 2u,
                                            out.data(), out.size(), &outBytes, &found) ==
          DaguAcdbInvalid);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            nullptr, out.size(), &outBytes, &found) ==
          DaguAcdbInvalid);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            out.data(), out.size(), nullptr, &found) ==
          DaguAcdbInvalid);
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), ids, 2u,
                                            out.data(), out.size(), &outBytes, nullptr) ==
          DaguAcdbInvalid);

    /* Corrupt tables: truncated blob/entry, out-of-range module count, unknown version. */
    auto corrupt_check = [&](const Bytes &b) {
        const Bytes g = make_global_with_avcs(b);
        return dagu_acdb_extract_avcs_topologies(g.data(), g.size(), ids, 2u,
                                                 out.data(), out.size(), &outBytes, &found) ==
               DaguAcdbCorrupt;
    };
    const Bytes tiny = {0x01u, 0x00u};
    CHECK(corrupt_check(tiny));
    Bytes truncated = blob;
    truncated.pop_back();
    CHECK(corrupt_check(truncated));
    Bytes badCount;
    append_u32(badCount, 2u);
    append_bytes(badCount, spk);
    CHECK(corrupt_check(badCount));
    Bytes hugeMods;
    const UINT32 hugeNmodsWords[5] = {1u, 2u, 0x10010314u, 1u, 0xFFFFFFFFu};
    for (UINT32 i = 0; i < 5u; i++) append_u32(hugeMods, hugeNmodsWords[i]);
    CHECK(corrupt_check(hugeMods));
    Bytes badVersion;
    const UINT32 badVersionWords[5] = {1u, 3u, 0x10010314u, 1u, 0u};
    for (UINT32 i = 0; i < 5u; i++) append_u32(badVersion, badVersionWords[i]);
    CHECK(corrupt_check(badVersion));
}

/* ---------------- tests: AMDB ---------------- */

void test_amdb()
{
    Bytes amdb = build_amdb();
    CHECK(dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0x100108dbu));
    CHECK(dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0x10027053u));
    CHECK(!dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0x1031fu));
    CHECK(!dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0u));
    CHECK(!dagu_acdb_amdb_has_dynamic_module(nullptr, 0u, 0x100108dbu));

    Bytes truncated(amdb.begin(), amdb.end() - 8);
    CHECK(!dagu_acdb_amdb_has_dynamic_module(truncated.data(), truncated.size(),
                                             0x100108dbu));

    Bytes bad_magic = amdb;
    bad_magic[0] = 'X';
    CHECK(!dagu_acdb_amdb_has_dynamic_module(bad_magic.data(), bad_magic.size(),
                                             0x100108dbu));
}

/* ---------------- tests: param_hdr_v3 packing ---------------- */

void test_pack_v3()
{
    Bytes avdb = build_avdb(0);
    Bytes amdb = build_amdb();
    DaguAcdbAdmCalInfo info;
    Bytes out(512, 0xAA);

    /* Static row: 3 params, 68 + 176 + 5 (padded to 8) bytes.
     * packed = 3 * 16 + 68 + 176 + 8 = 300. */
    std::memset(&info, 0xCC, sizeof(info));
    DaguAcdbStatus st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.param_count == 3u);
    CHECK(info.packed_bytes == 300u);
    CHECK(info.max_param_bytes == 176u);
    CHECK(info.topology_id == 0x10010314u);
    CHECK(info.has_dynamic_module == false);
    CHECK(info.first_dynamic_module_id == 0u);

    /* First record: module 0x1031f, instance 0, reserved 0, param 0x1031c, size 68. */
    CHECK(rd32_at(out, 0) == 0x1031fu);
    CHECK(rd16_at(out, 4) == 0u);
    CHECK(rd16_at(out, 6) == 0u);
    CHECK(rd32_at(out, 8) == 0x1031cu);
    CHECK(rd32_at(out, 12) == 68u);
    CHECK(out[16] == 0x11u);
    /* Second record at 16 + 68 = 84: instance 1, param 0x10c49, size 176. */
    CHECK(rd32_at(out, 84) == 0x10c2au);
    CHECK(rd16_at(out, 88) == 1u);
    CHECK(rd16_at(out, 90) == 0u);
    CHECK(rd32_at(out, 92) == 0x10c49u);
    CHECK(rd32_at(out, 96) == 176u);
    /* Third record at 84 + 16 + 176 = 276: size 5, payload padded with zeros. */
    CHECK(rd32_at(out, 276) == 0x1031fu);
    CHECK(rd32_at(out, 284) == 0x1031du);
    CHECK(rd32_at(out, 288) == 5u);
    CHECK(out[292] == 0x33u);
    CHECK(out[293] == 0x3au);
    CHECK(out[294] == 0x41u);
    CHECK(out[295] == 0x48u);
    CHECK(out[296] == 0x4fu);
    CHECK(out[297] == 0u);
    CHECK(out[298] == 0u);
    CHECK(out[299] == 0u);

    /* Dynamic row: module 0x100108db is flagged via AMDB. */
    std::memset(&info, 0, sizeof(info));
    Bytes out2(64, 0);
    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11130u,
        amdb.data(), amdb.size(), out2.data(), out2.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.param_count == 1u);
    CHECK(info.packed_bytes == 20u);
    CHECK(info.max_param_bytes == 4u);
    CHECK(info.topology_id == 0x1000a100u);
    CHECK(info.has_dynamic_module == true);
    CHECK(info.first_dynamic_module_id == 0x100108dbu);
    CHECK(rd32_at(out2, 0) == 0x100108dbu);
    CHECK(rd16_at(out2, 4) == 0u);
    CHECK(rd32_at(out2, 8) == 0x10727u);
    CHECK(rd32_at(out2, 12) == 4u);
    CHECK(out2[16] == 0x44u);

    /* Same row without an AMDB image -> no dynamic module reported. */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11130u,
        nullptr, 0u, out2.data(), out2.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.has_dynamic_module == false);
    CHECK(info.first_dynamic_module_id == 0u);
    CHECK(info.packed_bytes == 20u);

    /* app_type == 0 uses the base topology 0x113af. */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.topology_id == 0x1000feeeu);
    CHECK(info.param_count == 1u);
    CHECK(info.packed_bytes == 20u);

    /* Empty row: zero params, zero bytes, NULL output buffer is fine. */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x1113cu,
        amdb.data(), amdb.size(), nullptr, 0u, &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.param_count == 0u);
    CHECK(info.packed_bytes == 0u);
    CHECK(info.max_param_bytes == 0u);
    CHECK(info.topology_id == 0u);

    /* Unknown row -> NotFound. */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 44100u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbNotFound);

    /* Overflow and argument validation. */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), 299u, &info);
    CHECK(st == DaguAcdbOverflow);
    CHECK(info.packed_bytes == 300u);

    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), 300u, &info);
    CHECK(st == DaguAcdbOk);

    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), nullptr, 300u, &info);
    CHECK(st == DaguAcdbInvalid);

    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), 0u, &info);
    CHECK(st == DaguAcdbOverflow);

    st = dagu_acdb_pack_adm_cal_v3(
        avdb.data(), avdb.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), nullptr);
    CHECK(st == DaguAcdbInvalid);

    /* CDOT count mismatch / CDFT offset out of bounds / DATAPOOL offset out of bounds. */
    Bytes bad_dot = build_avdb(1);
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        bad_dot.data(), bad_dot.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbCorrupt);

    Bytes bad_cdf = build_avdb(2);
    st = dagu_acdb_pack_adm_cal_v3(
        bad_cdf.data(), bad_cdf.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbCorrupt);

    Bytes bad_pool = build_avdb(3);
    st = dagu_acdb_pack_adm_cal_v3(
        bad_pool.data(), bad_pool.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbCorrupt);
}

/* ---------------- tests: corrupt containers ---------------- */

void test_corrupt_containers()
{
    Bytes avdb = build_avdb(0);
    const UINT8 *ptr = nullptr;
    UINTN len = 0;

    /* Truncated by one byte -> filesize mismatch. */
    Bytes t1(avdb.begin(), avdb.end() - 1);
    CHECK(dagu_acdb_find_device_prop(t1.data(), t1.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbCorrupt);

    /* Wrong filesize field. */
    Bytes t2 = avdb;
    put_u32_at(t2, 24, static_cast<UINT32>(t2.size() - 32u + 1u));
    CHECK(dagu_acdb_find_device_prop(t2.data(), t2.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbCorrupt);

    /* Bad container magic. */
    Bytes t3 = avdb;
    t3[0] = 'X';
    CHECK(dagu_acdb_find_device_prop(t3.data(), t3.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbInvalid);

    /* Short buffer. */
    CHECK(dagu_acdb_find_device_prop(avdb.data(), 10u, 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbInvalid);

    /* First chunk's payload length overruns the buffer. */
    Bytes t4 = avdb;
    put_u32_at(t4, 32u + 8u, 0xFFFFFFFFu);
    CHECK(dagu_acdb_find_device_prop(t4.data(), t4.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbCorrupt);

    /* Trailing garbage after the chunk list (sizes updated). */
    Bytes t5 = avdb;
    t5.push_back(0u);
    t5.push_back(0u);
    t5.push_back(0u);
    put_u32_at(t5, 24, static_cast<UINT32>(t5.size() - 32u));
    put_u32_at(t5, 28, static_cast<UINT32>(t5.size() - 32u));
    CHECK(dagu_acdb_find_device_prop(t5.data(), t5.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbCorrupt);

    /* DPROPLUT count larger than the payload allows. */
    Bytes t6 = avdb;
    put_u32_at(t6, 32u + 12u, 0xFFFFFFFFu);
    CHECK(dagu_acdb_find_device_prop(t6.data(), t6.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbCorrupt);

    /* Unsupported container category. */
    Bytes t7 = avdb;
    std::memcpy(t7.data() + 16, "XXXX", 4);
    CHECK(dagu_acdb_find_device_prop(t7.data(), t7.size(), 15u, 0x113adu,
                                     &ptr, &len) == DaguAcdbInvalid);
}

/* ---------------- tests: real dagu blobs ---------------- */

bool read_file(const std::string &path, Bytes &out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return false;
    }
    f.seekg(0, std::ios::end);
    std::streamoff n = f.tellg();
    if (n < 0) {
        return false;
    }
    f.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(n));
    if (n > 0) {
        f.read(reinterpret_cast<char *>(out.data()), n);
    }
    return static_cast<bool>(f);
}

bool file_exists(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    return static_cast<bool>(f);
}

std::string find_data_dir(int argc, char **argv)
{
    std::vector<std::string> candidates;
    if (argc > 1 && argv[1] != nullptr && argv[1][0] != '\0') {
        candidates.push_back(argv[1]);
    }
    const char *env = std::getenv("DAGU_ACDB_DATA_DIR");
    if (env != nullptr && env[0] != '\0') {
        candidates.push_back(env);
    }
    std::string file = __FILE__;
    std::string::size_type pos = file.rfind("/tests/");
    if (pos != std::string::npos) {
        candidates.push_back(file.substr(0, pos) + "/firmware/acdbdata");
    }
    candidates.push_back("package/drivers/Audio/firmware/acdbdata");

    for (const auto &dir : candidates) {
        if (file_exists(dir + "/Forte/Forte_Speaker_cal.acdb")) {
            return dir;
        }
    }
    return std::string();
}

void test_real_files(int argc, char **argv)
{
    std::string dir = find_data_dir(argc, argv);
    Bytes speaker, handset, global, amdb;
    if (dir.empty() ||
        !read_file(dir + "/Forte/Forte_Speaker_cal.acdb", speaker) ||
        !read_file(dir + "/Forte/Forte_Handset_cal.acdb", handset) ||
        !read_file(dir + "/Forte/Forte_Global_cal.acdb", global) ||
        !read_file(dir + "/adsp_avs_config.acdb", amdb)) {
        std::printf("SKIP real-file tests: acdbdata not found (looked under '%s')\n",
                    dir.c_str());
        return;
    }

    /* Container header offsets on the real blobs. */
    CHECK(speaker.size() > 32u);
    CHECK(std::memcmp(speaker.data(), "QCMSNDDB", 8) == 0);
    CHECK(std::memcmp(speaker.data() + 16, "AVDB", 4) == 0);
    CHECK(rd32_at(speaker, 24) == static_cast<UINT32>(speaker.size() - 32u));
    CHECK(rd32_at(speaker, 28) == static_cast<UINT32>(speaker.size() - 32u));
    CHECK(std::memcmp(global.data(), "QCMSNDDB", 8) == 0);
    CHECK(std::memcmp(global.data() + 16, "GCDB", 4) == 0);
    CHECK(std::memcmp(amdb.data(), "QCMSNDDB", 8) == 0);
    CHECK(std::memcmp(amdb.data() + 16, "AMDB", 4) == 0);

    DaguAcdbAdmCalInfo info;
    Bytes out(16384, 0);

    /* Speaker 15 / 48000 / 0x11131 -> topology 0x10010314, 13 params,
     * 1012 B packed v3, max_param 176, no dynamic module. */
    std::memset(&info, 0, sizeof(info));
    DaguAcdbStatus st = dagu_acdb_pack_adm_cal_v3(
        speaker.data(), speaker.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.topology_id == 0x10010314u);
    CHECK(info.param_count == 13u);
    CHECK(info.packed_bytes == 1012u);
    CHECK(info.max_param_bytes == 176u);
    CHECK(info.has_dynamic_module == false);
    CHECK(info.first_dynamic_module_id == 0u);
    CHECK(rd32_at(out, 0) == 0x1031fu);
    CHECK(rd32_at(out, 8) == 0x1031cu);
    CHECK(rd32_at(out, 12) == 68u);

    /* Speaker 15 / 48000 / 0x11130 -> topology 0x1000a100, 95 params,
     * dynamic module 0x100108db (DAP_CPDP). */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        speaker.data(), speaker.size(), 15u, 48000u, 0x11130u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.topology_id == 0x1000a100u);
    CHECK(info.param_count == 95u);
    CHECK(info.packed_bytes == 4592u);
    CHECK(info.max_param_bytes == 1248u);
    CHECK(info.has_dynamic_module == true);
    CHECK(info.first_dynamic_module_id == 0x100108dbu);

    /* Mic 15002 (RECORDER_DMIC_DXO, 2ch stereo) / 48000 / 0x11132 -> topology 0x10010316,
     * 21 params, 3416 B packed v3, max_param 2064, no dynamic module. */
    std::memset(&info, 0, sizeof(info));
    st = dagu_acdb_pack_adm_cal_v3(
        handset.data(), handset.size(), 15002u, 48000u, 0x11132u,
        amdb.data(), amdb.size(), out.data(), out.size(), &info);
    CHECK(st == DaguAcdbOk);
    CHECK(info.topology_id == 0x10010316u);
    CHECK(info.param_count == 21u);
    CHECK(info.packed_bytes == 3416u);
    CHECK(info.max_param_bytes == 2064u);
    CHECK(info.has_dynamic_module == false);
    CHECK(info.first_dynamic_module_id == 0u);

    /* Overflow check against the real 1012 B blob. */
    st = dagu_acdb_pack_adm_cal_v3(
        speaker.data(), speaker.size(), 15u, 48000u, 0x11131u,
        amdb.data(), amdb.size(), out.data(), 1011u, &info);
    CHECK(st == DaguAcdbOverflow);

    /* Global property 0x12e47 == 16,860 bytes (both APIs). */
    const UINT8 *ptr = nullptr;
    UINTN len = 0;
    CHECK(dagu_acdb_find_global_prop(global.data(), global.size(), 0x12e47u,
                                     &ptr, &len) == DaguAcdbOk);
    CHECK(len == 16860u);
    const UINT8 *ptr2 = nullptr;
    UINTN len2 = 0;
    CHECK(dagu_acdb_get_adm_custom_topologies(global.data(), global.size(),
                                              &ptr2, &len2) == DaguAcdbOk);
    CHECK(len2 == 16860u);
    CHECK(ptr == ptr2);

    /* Global property 0x132ac: 5,444 B AVCS/Q6CORE table; {Speaker, Mic} extracts to
     * 148 B (4 + 72 + 72), both version 2 / ADM area 1 / 7 static modules. */
    CHECK(dagu_acdb_find_global_prop(global.data(), global.size(), 0x132acu,
                                     &ptr, &len) == DaguAcdbOk);
    CHECK(len == 5444u);
    const UINT32 avcsIds[2] = {0x10010314u, 0x10010316u};
    Bytes avcsOut(256, 0);
    UINT32 avcsBytes = 0u;
    UINT32 avcsFound = 0u;
    CHECK(dagu_acdb_extract_avcs_topologies(global.data(), global.size(), avcsIds, 2u,
                                            avcsOut.data(), avcsOut.size(), &avcsBytes,
                                            &avcsFound) == DaguAcdbOk);
    CHECK(avcsFound == 2u);
    CHECK(avcsBytes == 148u);
    CHECK(rd32_at(avcsOut, 0) == 2u);
    CHECK(rd32_at(avcsOut, 4) == 2u && rd32_at(avcsOut, 8) == 0x10010314u);
    CHECK(rd32_at(avcsOut, 12) == 1u && rd32_at(avcsOut, 16) == 7u);
    CHECK(rd32_at(avcsOut, 20) == 0x10c2au); /* first static ADSP module */
    CHECK(rd32_at(avcsOut, 76) == 2u && rd32_at(avcsOut, 80) == 0x10010316u);
    CHECK(rd32_at(avcsOut, 84) == 1u && rd32_at(avcsOut, 88) == 7u);
    CHECK(rd32_at(avcsOut, 92) == 0x1000a020u); /* first mic-path module */

    /* Real topology maps and base fallback. */
    UINT32 topo = 0;
    CHECK(dagu_acdb_get_app_topology(speaker.data(), speaker.size(), 15u, 0x11131u,
                                     &topo) == DaguAcdbOk);
    CHECK(topo == 0x10010314u);
    CHECK(dagu_acdb_get_app_topology(speaker.data(), speaker.size(), 15u, 0u,
                                     &topo) == DaguAcdbOk);
    CHECK(topo == 0x1000feeeu);
    CHECK(dagu_acdb_get_app_topology(handset.data(), handset.size(), 15002u, 0x11132u,
                                     &topo) == DaguAcdbOk);
    CHECK(topo == 0x10010316u);

    /* Real AMDB dynamic registrations. */
    CHECK(dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0x100108dbu));
    CHECK(dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0x10027053u));
    CHECK(!dagu_acdb_amdb_has_dynamic_module(amdb.data(), amdb.size(), 0x1031fu));
}

} // namespace

int main(int argc, char **argv)
{
    test_pack_header();
    test_container_and_lookups();
    test_avcs_topologies();
    test_amdb();
    test_pack_v3();
    test_corrupt_containers();
    test_real_files(argc, argv);

    std::printf("audio_acdb_test: %u checks, %u failures\n", gChecks, gFailures);
    return gFailures == 0u ? 0 : 1;
}
