/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests for package/drivers/Audio/amp/DaguCs35l41DspCore.{h,c}.
 *
 * Builds synthetic CSFW/WMFW/WMDR fixtures, checks malformed/truncated/
 * bad-alignment rejection, chunk splitting, the MPU table, the calibration
 * checksum, and (when present on disk) parses the real cs35l41 firmware. */
#include "DaguCs35l41DspCore.h"
#include "DaguCs35l41Core.h"

/* The stateful Halo loader is host-clean (no IOKit without KERNEL), so the same suite
 * drives coldLoad()/applyOtpUnpackOnce() through the DaguCs35l41DspIo callbacks.
 * Included before <cstdio>/<string> so the host errno macro cannot rewrite gPack.errno. */
#include "../amp/DaguCs35l41Dsp.cpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

/* ------------------------------------------------------------------------- */
/* Harness                                                                   */
/* ------------------------------------------------------------------------- */
static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        ++g_checks;                                                                    \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
        }                                                                              \
    } while (0)

#define CHECK_EQ_U32(actual, expected)                                                 \
    do {                                                                               \
        ++g_checks;                                                                    \
        const UINT32 a_ = (UINT32)(actual);                                            \
        const UINT32 e_ = (UINT32)(expected);                                          \
        if (a_ != e_) {                                                                \
            ++g_failures;                                                              \
            std::printf("FAIL %s:%d: %s = 0x%X, expected 0x%X\n", __FILE__, __LINE__,  \
                        #actual, a_, e_);                                              \
        }                                                                              \
    } while (0)

/* ------------------------------------------------------------------------- */
/* Byte helpers and fixture builders                                         */
/* ------------------------------------------------------------------------- */
static void append_bytes(std::vector<UINT8> &v, const char *s)
{
    while (*s != '\0') v.push_back(static_cast<UINT8>(*s++));
}

static void append_le16(std::vector<UINT8> &v, UINT32 x)
{
    v.push_back(static_cast<UINT8>(x & 0xFFu));
    v.push_back(static_cast<UINT8>((x >> 8) & 0xFFu));
}

static void append_le32(std::vector<UINT8> &v, UINT32 x)
{
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<UINT8>((x >> (8 * i)) & 0xFFu));
}

static void append_be32(std::vector<UINT8> &v, UINT32 x)
{
    for (int i = 3; i >= 0; --i) v.push_back(static_cast<UINT8>((x >> (8 * i)) & 0xFFu));
}

static void append_le64(std::vector<UINT8> &v, UINT64 x)
{
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<UINT8>((x >> (8 * i)) & 0xFFu));
}

static UINT32 read_le16(const std::vector<UINT8> &v, size_t off)
{
    return static_cast<UINT32>(v[off]) | (static_cast<UINT32>(v[off + 1]) << 8);
}

static UINT32 read_le32(const std::vector<UINT8> &v, size_t off)
{
    return static_cast<UINT32>(v[off]) | (static_cast<UINT32>(v[off + 1]) << 8) |
           (static_cast<UINT32>(v[off + 2]) << 16) | (static_cast<UINT32>(v[off + 3]) << 24);
}

static void poke_le32(std::vector<UINT8> &v, size_t off, UINT32 x)
{
    for (int i = 0; i < 4; ++i) v[off + static_cast<size_t>(i)] = static_cast<UINT8>((x >> (8 * i)) & 0xFFu);
}

static void poke_be32(std::vector<UINT8> &v, size_t off, UINT32 x)
{
    for (int i = 0; i < 4; ++i) v[off + static_cast<size_t>(i)] = static_cast<UINT8>((x >> (8 * (3 - i))) & 0xFFu);
}

static std::vector<UINT8> pattern(UINT32 n, UINT32 seed)
{
    std::vector<UINT8> v(n);
    for (UINT32 i = 0; i < n; ++i) {
        v[i] = static_cast<UINT8>((i * 37u + seed * 101u + 7u) & 0xFFu);
    }
    return v;
}

static std::vector<UINT8> slice(const std::vector<UINT8> &v, size_t off, size_t len)
{
    return std::vector<UINT8>(v.begin() + static_cast<std::ptrdiff_t>(off),
                              v.begin() + static_cast<std::ptrdiff_t>(off + len));
}

static void append_packed24(std::vector<UINT8> &out, const UINT32 w[4])
{
    const UINT32 r0 = (w[0] & 0x00FFFFFFu) | ((w[1] & 0x000000FFu) << 24);
    const UINT32 r1 = ((w[1] >> 8) & 0x0000FFFFu) | ((w[2] & 0x0000FFFFu) << 16);
    const UINT32 r2 = ((w[2] >> 16) & 0x000000FFu) | ((w[3] & 0x00FFFFFFu) << 8);
    append_be32(out, r0);
    append_be32(out, r1);
    append_be32(out, r2);
}

static std::vector<UINT8> pack_words(std::vector<UINT32> words)
{
    while ((words.size() % 4u) != 0u) words.push_back(0u);
    std::vector<UINT8> out;
    for (size_t i = 0; i < words.size(); i += 4) {
        const UINT32 w[4] = {words[i], words[i + 1], words[i + 2], words[i + 3]};
        append_packed24(out, w);
    }
    return out;
}

struct AlgSpec {
    UINT32 id;
    UINT32 ver;
    UINT32 xm_base;
    UINT32 xm_size;
    UINT32 ym_base;
    UINT32 ym_size;
};

static std::vector<AlgSpec> default_algs()
{
    return {
        {0x000000CDu, 0x001D3F01u, 0x94u, 0x50u, 0x0Eu, 0x7BCu},
        {0x0000F20Bu, 0x00000100u, 0x176u, 0x4Cu, 0x00u, 0x00u},
    };
}

static std::vector<UINT32> make_halo_words(UINT32 fw_xm_base, const std::vector<AlgSpec> &algs,
                                           UINT32 terminator = DAGU_CS35L41_WMFW_HALO_TERMINATOR)
{
    std::vector<UINT32> w;
    w.push_back(0x00040000u); /* core_id */
    w.push_back(0x00030000u); /* block_rev */
    w.push_back(0x00000002u); /* vendor_id */
    w.push_back(0x000400A4u); /* fw_id */
    w.push_back(0x00002B01u); /* fw_ver */
    w.push_back(fw_xm_base);
    w.push_back(0x0Eu);       /* fw_xm_size */
    w.push_back(0x00u);       /* fw_ym_base */
    w.push_back(0x00u);       /* fw_ym_size */
    w.push_back(static_cast<UINT32>(algs.size()));
    for (const AlgSpec &a : algs) {
        w.push_back(a.id);
        w.push_back(a.ver);
        w.push_back(a.xm_base);
        w.push_back(a.xm_size);
        w.push_back(a.ym_base);
        w.push_back(a.ym_size);
    }
    w.push_back(terminator);
    return w;
}

struct RegionSpec {
    UINT8 type;
    UINT32 word_off;
    std::vector<UINT8> data;
};

static void append_wmfw_region(std::vector<UINT8> &out, UINT8 type, UINT32 word_off,
                               const std::vector<UINT8> &data)
{
    const UINT32 word = (static_cast<UINT32>(type) << 24) | (word_off & 0x00FFFFFFu);
    append_le32(out, word);
    append_le32(out, static_cast<UINT32>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
}

static std::vector<UINT8> make_wmfw(const std::vector<RegionSpec> &regions)
{
    std::vector<UINT8> out;
    append_bytes(out, "WMFW");
    append_le32(out, 0x28u);
    append_le16(out, 0x0300u);
    out.push_back(4u); /* core = HALO */
    out.push_back(3u); /* ver = 3 */
    append_le32(out, 1280u); /* xm */
    append_le32(out, 2000u); /* ym */
    append_le32(out, 4084u); /* pm */
    append_le32(out, 0u);    /* zm */
    append_le64(out, 0x1122334455667788ULL);
    append_le32(out, 0xA5A5A5A5u);
    for (const RegionSpec &r : regions) append_wmfw_region(out, r.type, r.word_off, r.data);
    return out;
}

static std::vector<UINT8> make_base_wmfw()
{
    const std::vector<UINT8> halo = pack_words(make_halo_words(0x1F4u, default_algs()));
    return make_wmfw({
        {0xFFu, 0u, pattern(14u, 9u)},
        {0x11u, 0u, halo},
        {0x11u, 52u, pattern(24u, 1u)},
        {0x12u, 0u, pattern(24u, 2u)},
        {0x12u, 100u, pattern(6000u, 3u)},
        {0x10u, 0u, pattern(4100u, 4u)},
        {0x05u, 4u, pattern(8u, 5u)},
        {0x06u, 8u, pattern(12u, 6u)},
        {0xF2u, 0u, pattern(10u, 7u)},
        {0x77u, 0u, pattern(7u, 8u)},
    });
}

struct WmfwRegionLoc {
    UINT32 pos;
    UINT8 type;
    UINT32 word_off;
    UINT32 len;
};

static std::vector<WmfwRegionLoc> locate_wmfw_regions(const std::vector<UINT8> &b)
{
    std::vector<WmfwRegionLoc> out;
    UINT32 pos = read_le32(b, 4);
    while (static_cast<size_t>(pos) + 8u <= b.size()) {
        const UINT32 word = read_le32(b, pos);
        const UINT32 len = read_le32(b, pos + 4u);
        out.push_back({pos, static_cast<UINT8>((word >> 24) & 0xFFu), word & 0x00FFFFFFu, len});
        pos += 8u + len;
    }
    return out;
}

struct BlockSpec {
    UINT16 offset;
    UINT16 type;
    UINT32 id;
    UINT32 ver;
    UINT32 sr;
    std::vector<UINT8> data;
};

static std::vector<UINT8> make_wmdr(const std::vector<BlockSpec> &blocks,
                                    UINT32 rev = 0x012B0001u, UINT32 core_ver = 0x00000304u,
                                    UINT32 header_len = 0x10u)
{
    std::vector<UINT8> out;
    append_bytes(out, "WMDR");
    append_le32(out, header_len);
    append_be32(out, rev);
    append_be32(out, core_ver);
    while (out.size() < static_cast<size_t>(header_len)) out.push_back(0u);
    for (const BlockSpec &b : blocks) {
        append_le16(out, b.offset);
        append_le16(out, b.type);
        append_le32(out, b.id);
        append_le32(out, b.ver);
        append_le32(out, b.sr);
        append_le32(out, static_cast<UINT32>(b.data.size()));
        out.insert(out.end(), b.data.begin(), b.data.end());
        const size_t pad = (4u - (b.data.size() & 3u)) & 3u;
        for (size_t i = 0; i < pad; ++i) out.push_back(0u);
    }
    return out;
}

static std::vector<UINT8> make_base_wmdr()
{
    return make_wmdr({
        {0x0000u, 0xFE00u, 0u, 0u, 0u, pattern(23u, 20u)},
        {0x0000u, 0xFF00u, 0u, 0u, 0u, pattern(4u, 21u)},
        {0x0000u, 0xFC00u, 0u, 0u, 0u, pattern(5u, 22u)},
        {0x0010u, 0x0011u, 0x000000CDu, 0x001D3F01u, 0u, pattern(24u, 23u)},
        {0x0134u, 0x0012u, 0x000000CDu, 0x001D3F01u, 0u, pattern(4800u, 24u)},
        {0x0020u, 0x0005u, 0x000000CDu, 0x001D3F01u, 0u, pattern(8u, 25u)},
        {0x17D8u, 0x0006u, 0x000000CDu, 0x001D3F01u, 0u, pattern(12u, 26u)},
        {0x0040u, 0x0010u, 0u, 0u, 0u, pattern(4100u, 27u)},
        {0x0000u, 0x0011u, 0x0000F20Bu, 0x00000100u, 0u, pattern(12u, 28u)},
        {0x0000u, 0x1234u, 0u, 0u, 0u, pattern(4u, 29u)},
    });
}

struct CalSpec {
    UINT32 valid;
    UINT32 r;
    UINT32 ambient;
    UINT32 status;
};

static std::vector<UINT8> make_csfw(UINT32 flags, const std::vector<UINT8> &wmfw,
                                    const std::vector<std::vector<UINT8>> &bins,
                                    const std::vector<CalSpec> &cals)
{
    std::vector<UINT8> out(128u, 0u);
    UINT32 off = 128u;
    UINT32 wmfw_off = 0u;
    UINT32 wmfw_len = 0u;
    UINT32 bin_off[4] = {0u, 0u, 0u, 0u};
    UINT32 bin_len[4] = {0u, 0u, 0u, 0u};

    if (!wmfw.empty()) {
        wmfw_off = off;
        wmfw_len = static_cast<UINT32>(wmfw.size());
        off += wmfw_len;
    }
    for (size_t i = 0; i < 4u; ++i) {
        if (i < bins.size() && !bins[i].empty()) {
            bin_off[i] = off;
            bin_len[i] = static_cast<UINT32>(bins[i].size());
            off += bin_len[i];
        }
    }

    out[0] = 'C'; out[1] = 'S'; out[2] = 'F'; out[3] = 'W';
    poke_le32(out, 4u, 1u);
    poke_le32(out, 8u, flags);
    poke_le32(out, 12u, off);
    poke_le32(out, 16u, wmfw_off);
    poke_le32(out, 20u, wmfw_len);
    for (size_t i = 0; i < 4u; ++i) {
        poke_le32(out, 24u + i * 8u, bin_off[i]);
        poke_le32(out, 28u + i * 8u, bin_len[i]);
        const CalSpec c = (i < cals.size()) ? cals[i] : CalSpec{0u, 0u, 0u, 0u};
        poke_le32(out, 64u + i * 16u + 0u, c.valid);
        poke_le32(out, 64u + i * 16u + 4u, c.r);
        poke_le32(out, 64u + i * 16u + 8u, c.ambient);
        poke_le32(out, 64u + i * 16u + 12u, c.status);
    }
    out.insert(out.end(), wmfw.begin(), wmfw.end());
    for (size_t i = 0; i < 4u; ++i) {
        if (i < bins.size()) out.insert(out.end(), bins[i].begin(), bins[i].end());
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* Chunk recording                                                           */
/* ------------------------------------------------------------------------- */
struct ChunkRecord {
    UINT32 addr;
    std::vector<UINT8> data;
};

struct ChunkLog {
    std::vector<ChunkRecord> chunks;
    size_t stop_after = 0u;
};

static BOOL record_chunk(VOID *context, UINT32 reg_addr, const UINT8 *data, UINT32 len)
{
    ChunkLog *log = static_cast<ChunkLog *>(context);
    ChunkRecord rec;
    rec.addr = reg_addr;
    rec.data.assign(data, data + len);
    log->chunks.push_back(rec);
    if (log->stop_after != 0u && log->chunks.size() >= log->stop_after) return 0;
    return 1;
}

struct ExpectedChunk {
    UINT32 addr;
    std::vector<UINT8> data;
};

static void expect_chunks(const ChunkLog &log, const std::vector<ExpectedChunk> &exp)
{
    CHECK(log.chunks.size() == exp.size());
    if (log.chunks.size() != exp.size()) return;
    for (size_t i = 0; i < exp.size(); ++i) {
        CHECK_EQ_U32(log.chunks[i].addr, exp[i].addr);
        CHECK(log.chunks[i].data == exp[i].data);
        CHECK(log.chunks[i].data.size() <=
              static_cast<size_t>(DAGU_CS35L41_DSP_MAX_CHUNK_BYTES));
    }
}

static std::vector<UINT8> concat_chunks(const ChunkLog &log)
{
    std::vector<UINT8> out;
    for (const ChunkRecord &c : log.chunks) out.insert(out.end(), c.data.begin(), c.data.end());
    return out;
}

/* ------------------------------------------------------------------------- */
/* Test: register map constants                                              */
/* ------------------------------------------------------------------------- */
static void test_constants()
{
    static_assert(DAGU_CS35L41_REG_DSP_CLK_CTRL == 0x00002C08u, "DSP_CLK_CTRL");
    static_assert(DAGU_CS35L41_REG_DAC_PCM1_SRC == 0x00004C00u, "DAC_PCM1_SRC");
    static_assert(DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1 == 0x08u, "ASPRX1 bypass");
    static_assert(DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1 == 0x32u, "DSP1TX1 active");
    static_assert(DAGU_CS35L41_REG_DSP1_RX1_SRC == 0x00004C40u, "RX1_SRC");
    static_assert(DAGU_CS35L41_REG_DSP1_RX8_SRC == 0x00004C5Cu, "RX8_SRC");
    static_assert(DAGU_CS35L41_DSP_SRC_ASPRX1 == 0x08u, "src ASPRX1");
    static_assert(DAGU_CS35L41_DSP_SRC_ASPRX2 == 0x09u, "src ASPRX2");
    static_assert(DAGU_CS35L41_DSP_SRC_VMON == 0x18u, "src VMON");
    static_assert(DAGU_CS35L41_DSP_SRC_IMON == 0x19u, "src IMON");
    static_assert(DAGU_CS35L41_DSP_SRC_VPMON == 0x28u, "src VPMON");
    static_assert(DAGU_CS35L41_DSP_SRC_CLASSH == 0x21u, "src CLASSH");
    static_assert(DAGU_CS35L41_DSP_SRC_TEMPMON == 0x3Au, "src TEMPMON");
    static_assert(DAGU_CS35L41_DSP_SRC_RSVD == 0x3Bu, "src RSVD");
    static_assert(DAGU_CS35L41_REG_PWR_CTRL2 == 0x00002018u, "PWR_CTRL2");
    static_assert(DAGU_CS35L41_PWR_CTRL2_MONITOR_MASK == 0x00003700u, "monitor mask");
    static_assert(DAGU_CS35L41_REG_PWR_CTRL3 == 0x0000201Cu, "PWR_CTRL3");
    static_assert(DAGU_CS35L41_PWR_CTRL3_CLASSH_EN == 0x00000010u, "CLASSH");
    static_assert(DAGU_CS35L41_PWR_CTRL3_DRE_EN == 0x00100000u, "DRE");
    static_assert(DAGU_CS35L41_REG_BSTCVRT_VCTRL2 == 0x00003804u, "VCTRL2");
    static_assert(DAGU_CS35L41_BSTCVRT_VCTRL2_CLASSH_TRACKING == 0x1u, "classh tracking");
    static_assert(DAGU_CS35L41_REG_DSP_MBOX_2 == 0x00013004u, "DSP_MBOX_2");
    static_assert(DAGU_CS35L41_DSP_MBOX_2_RUNNING == 0u, "RUNNING");
    static_assert(DAGU_CS35L41_DSP_MBOX_2_PAUSED == 1u, "PAUSED");
    static_assert(DAGU_CS35L41_DSP_MBOX_2_RDY_FOR_REINIT == 2u, "RDY_FOR_REINIT");
    static_assert(DAGU_CS35L41_DSP_MBOX_2_HIBERNATE == 3u, "HIBERNATE");
    static_assert(DAGU_CS35L41_REG_DSP_VIRT1_MBOX_1 == 0x00013020u, "MBOX_1");
    static_assert(DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_PAUSE == 1u, "cmd pause");
    static_assert(DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_RESUME == 2u, "cmd resume");
    static_assert(DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_REINIT == 3u, "cmd reinit");
    static_assert(DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_STOP_PRE_REINIT == 4u, "cmd stop pre reinit");
    static_assert(DAGU_CS35L41_REG_HALO_CORE_SOFT_RESET == 0x02B80010u, "soft reset");
    static_assert(DAGU_CS35L41_REG_DSP1_RX1_RATE == 0x02B80080u, "RX1_RATE");
    static_assert(DAGU_CS35L41_REG_DSP1_TX1_RATE == 0x02B80280u, "TX1_RATE");
    static_assert(DAGU_CS35L41_DSP1_RATE_COUNT == 8u, "rate count");
    static_assert(DAGU_CS35L41_DSP1_RATE_STRIDE == 8u, "rate stride");
    static_assert(DAGU_CS35L41_DSP_RATE_48KHZ == 1u, "48k code");
    static_assert(DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL == 0x02BC1000u, "CCM core ctrl");
    static_assert(DAGU_CS35L41_HALO_CORE_EN == 0x1u, "core en");
    static_assert(DAGU_CS35L41_HALO_CORE_RESET == 0x200u, "core reset");
    static_assert(DAGU_CS35L41_HALO_CORE_RESET_EN == 0x201u, "core reset+en");
    static_assert(DAGU_CS35L41_REG_HALO_WDT_CONTROL == 0x02BC7000u, "WDT control");
    static_assert(DAGU_CS35L41_REG_HALO_MPU_LOCK_CONFIG == 0x02BC3140u, "MPU lock config");
    static_assert(DAGU_CS35L41_HALO_MPU_UNLOCK_KEY1 == 0x5555u, "MPU key1");
    static_assert(DAGU_CS35L41_HALO_MPU_UNLOCK_KEY2 == 0xAAAAu, "MPU key2");
    static_assert(DAGU_CS35L41_MPU_BANK_BASE == 0x02BC3000u, "MPU bank base");
    static_assert(DAGU_CS35L41_MPU_BANK_STRIDE == 0x18u, "MPU bank stride");
    static_assert(DAGU_CS35L41_MPU_BANK_REGS == 20u, "20 bank regs");
    static_assert(DAGU_CS35L41_MPU_WRITE_COUNT == 23u, "23 MPU writes");
    static_assert(DAGU_CS35L41_DSP_XM_PACKED_BASE == 0x02000000u, "XM packed base");
    static_assert(DAGU_CS35L41_DSP_XM_UNPACKED24_BASE == 0x02800000u, "XM unpacked base");
    static_assert(DAGU_CS35L41_DSP_YM_PACKED_BASE == 0x02C00000u, "YM packed base");
    static_assert(DAGU_CS35L41_DSP_YM_UNPACKED24_BASE == 0x03400000u, "YM unpacked base");
    static_assert(DAGU_CS35L41_DSP_PM_PACKED_BASE == 0x03800000u, "PM packed base");
    static_assert(DAGU_CS35L41_DSP_MAX_CHUNK_BYTES == 4080u, "chunk bytes");
    static_assert(DAGU_CS35L41_CSFW_HEADER_BYTES == 128u, "CSFW header");
    static_assert(DAGU_CS35L41_WMFW_HEADER_MIN == 0x28u, "WMFW header min");
    static_assert(DAGU_CS35L41_WMDR_HEADER_MIN == 0x10u, "WMDR header min");
    static_assert(DAGU_CS35L41_DSP_ALG_CSPL == 0xCDu, "CSPL id");
    static_assert(DAGU_CS35L41_REG_OTPID == 0x00000010u, "OTPID");
    static_assert(DAGU_CS35L41_REG_OTP_MEM0 == 0x00000400u, "OTP_MEM0");
    static_assert(DAGU_CS35L41_OTP_SIZE_WORDS == 32u, "OTP words");
    static_assert(DAGU_CS35L41_REG_DEVID_OTP == 0x00002850u, "DEVID_OTP");
    static_assert(DAGU_CS35L41_REG_TRIM_OSC == 0x00002030u, "TRIM_OSC");
    static_assert(DAGU_CS35L41_REG_PLL_LDOA == 0x0000300Cu, "PLL_LDOA");
    static_assert(DAGU_CS35L41_OTP_MAX_UPDATES == 128u, "OTP update cap");
    static_assert(DAGU_CS35L41_REG_SP_TX_WL == 0x00004830u, "SP_TX_WL");
    static_assert(DAGU_CS35L41_REG_IRQ1_RAW_STATUS1 == 0x00010090u, "raw status1");
    static_assert(DAGU_CS35L41_REG_IRQ1_RAW_STATUS2 == 0x00010094u, "raw status2");
    static_assert(DAGU_CS35L41_REG_IRQ1_RAW_STATUS3 == 0x00010098u, "raw status3");
    static_assert(DAGU_CS35L41_REG_IRQ1_RAW_STATUS4 == 0x0001009Cu, "raw status4");
    static_assert(DAGU_CS35L41_IRQ1_RAW3_PLL_LOCK == BIT(1), "PLL lock");
    static_assert(DAGU_CS35L41_IRQ1_RAW3_PLL_UNLOCK == BIT(4), "PLL unlock");
    static_assert(DAGU_CS35L41_IRQ1_RAW3_OTP_BOOT_ERR == BIT(31), "OTP boot err");
    static_assert(DAGU_CS35L41_IRQ1_RAW4_OTP_BOOT_DONE == BIT(1), "OTP boot done");
    static_assert(DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN == BIT(16), "ASPRX1 enable");

    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX2_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 4u);
    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX3_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 8u);
    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX4_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 12u);
    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX5_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 16u);
    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX6_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 20u);
    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX7_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 24u);
    CHECK_EQ_U32(DAGU_CS35L41_REG_DSP1_RX8_SRC, DAGU_CS35L41_REG_DSP1_RX1_SRC + 28u);
    CHECK_EQ_U32(DAGU_CS35L41_PWR_CTRL2_MONITOR_MASK,
                 DAGU_CS35L41_PWR_CTRL2_VPMON_EN | DAGU_CS35L41_PWR_CTRL2_VBSTMON_EN |
                     DAGU_CS35L41_PWR_CTRL2_TEMPMON_EN | DAGU_CS35L41_PWR_CTRL2_VMON_EN |
                     DAGU_CS35L41_PWR_CTRL2_IMON_EN);
    CHECK_EQ_U32(DAGU_CS35L41_DSP_MAX_CHUNK_BYTES % 12u, 0u);
    CHECK_EQ_U32(DAGU_CS35L41_DSP_MAX_CHUNK_BYTES % 20u, 0u);
    CHECK(DAGU_CS35L41_DSP_MAX_CHUNK_BYTES < 4092u);
    CHECK_EQ_U32(DAGU_CS35L41_MPU_OFF_XMEM, 0x00u);
    CHECK_EQ_U32(DAGU_CS35L41_MPU_OFF_YMEM, 0x04u);
    CHECK_EQ_U32(DAGU_CS35L41_MPU_OFF_WINDOW, 0x08u);
    CHECK_EQ_U32(DAGU_CS35L41_MPU_OFF_XREG, 0x0Cu);
    CHECK_EQ_U32(DAGU_CS35L41_MPU_OFF_YREG, 0x14u);
}

/* ------------------------------------------------------------------------- */
/* Test: 24-bit unpacker and region address math                             */
/* ------------------------------------------------------------------------- */
static void test_unpack_and_region_addr()
{
    std::vector<UINT8> in;
    append_be32(in, 0x12345678u);
    append_be32(in, 0x9ABCDEF0u);
    append_be32(in, 0x13579BDFu);

    UINT32 out[8] = {0};
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in.data(), 12u, out, 4u), 4u);
    CHECK_EQ_U32(out[0], 0x00345678u);
    CHECK_EQ_U32(out[1], 0x00DEF012u);
    CHECK_EQ_U32(out[2], 0x00DF9ABCu);
    CHECK_EQ_U32(out[3], 0x0013579Bu);

    std::vector<UINT8> in2 = in;
    in2.insert(in2.end(), in.begin(), in.end());
    UINT32 out8[8] = {0};
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in2.data(), 24u, out8, 8u), 8u);
    CHECK_EQ_U32(out8[4], 0x00345678u);
    CHECK_EQ_U32(out8[7], 0x0013579Bu);

    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in2.data(), 24u, out8, 4u), 4u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in2.data(), 24u, out8, 7u), 4u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in2.data(), 24u, out8, 0u), 0u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in.data(), 11u, out, 4u), 0u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(nullptr, 12u, out, 4u), 0u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_xm24(in.data(), 12u, nullptr, 4u), 0u);

    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x11u, 0u), 0x02000000u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x11u, 1u), 0x02000000u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x11u, 52u), 0x0200009Cu);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x12u, 5u), 0x02C0000Cu);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x10u, 3u), 0x0380000Fu);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x05u, 2u), 0x02800008u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0x06u, 2u), 0x03400008u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_region_addr(0xFFu, 0u), 0u);
}

/* ------------------------------------------------------------------------- */
/* Test: CSFW pack header                                                    */
/* ------------------------------------------------------------------------- */
static void test_csfw()
{
    const std::vector<UINT8> wmfw = make_base_wmfw();
    const std::vector<std::vector<UINT8>> bins = {
        pattern(16u, 10u), pattern(20u, 11u), pattern(24u, 12u), pattern(28u, 13u)};
    const std::vector<CalSpec> cals = {
        {1u, 8392u, 30u, 1u}, {1u, 8400u, 31u, 2u}, {0u, 0u, 0u, 0u}, {1u, 9000u, 40u, 3u}};

    std::vector<UINT8> pack = make_csfw(3u, wmfw, bins, cals);
    DaguCsDspCsfwHeader h;
    CHECK(dagu_cs35l41_dsp_parse_csfw(pack.data(), static_cast<UINT32>(pack.size()), &h) ==
          DaguCsDspOk);
    CHECK_EQ_U32(h.flags, 3u);
    CHECK_EQ_U32(h.total_size, static_cast<UINT32>(pack.size()));
    CHECK_EQ_U32(h.wmfw_off, 128u);
    CHECK_EQ_U32(h.wmfw_len, static_cast<UINT32>(wmfw.size()));
    CHECK(std::equal(wmfw.begin(), wmfw.end(),
                     pack.begin() + static_cast<std::ptrdiff_t>(h.wmfw_off)));
    for (size_t i = 0; i < 4u; ++i) {
        CHECK_EQ_U32(h.bin_len[i], static_cast<UINT32>(bins[i].size()));
        CHECK(h.bin_off[i] >= 128u);
        CHECK(h.bin_off[i] + h.bin_len[i] <= h.total_size);
        CHECK(std::equal(bins[i].begin(), bins[i].end(),
                         pack.begin() + static_cast<std::ptrdiff_t>(h.bin_off[i])));
        CHECK_EQ_U32(h.cal_valid[i] != 0 ? 1u : 0u, cals[i].valid);
        CHECK_EQ_U32(h.cal_r[i], cals[i].r);
        CHECK_EQ_U32(h.cal_ambient[i], cals[i].ambient);
        CHECK_EQ_U32(h.cal_status[i], cals[i].status);
    }

    /* End-to-end: the pack slices feed the WMFW and WMDR parsers directly. */
    const std::vector<UINT8> base_bin = make_base_wmdr();
    const std::vector<std::vector<UINT8>> real_bins = {base_bin, base_bin, base_bin, base_bin};
    std::vector<UINT8> pack2 = make_csfw(3u, wmfw, real_bins, cals);
    DaguCsDspCsfwHeader h2;
    CHECK(dagu_cs35l41_dsp_parse_csfw(pack2.data(), static_cast<UINT32>(pack2.size()), &h2) ==
          DaguCsDspOk);
    DaguCsDspWmfwInfo wi;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(pack2.data() + h2.wmfw_off, h2.wmfw_len, &wi) ==
          DaguCsDspOk);
    CHECK_EQ_U32(wi.fw_id, 0x000400A4u);
    DaguCsDspWmdrInfo di;
    CHECK(dagu_cs35l41_dsp_parse_wmdr(pack2.data() + h2.bin_off[0], h2.bin_len[0], &wi, &di) ==
          DaguCsDspOk);
    CHECK_EQ_U32(di.block_count, 10u);

    /* flags == 0: clean placeholder, distinct status. */
    std::vector<UINT8> empty_pack = make_csfw(0u, {}, {}, {});
    DaguCsDspCsfwHeader he;
    he.flags = 0xDEADBEEFu;
    CHECK(dagu_cs35l41_dsp_parse_csfw(empty_pack.data(),
                                      static_cast<UINT32>(empty_pack.size()), &he) ==
          DaguCsDspEmpty);
    CHECK_EQ_U32(he.flags, 0u);
    CHECK_EQ_U32(he.total_size, 0u);
    poke_le32(empty_pack, 12u, 0u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(empty_pack.data(),
                                      static_cast<UINT32>(empty_pack.size()), &he) ==
          DaguCsDspEmpty);

    /* flags == 1 (fw+bins only) and flags == 2 (cal only). */
    std::vector<UINT8> pack_fw = make_csfw(1u, wmfw, bins, cals);
    CHECK(dagu_cs35l41_dsp_parse_csfw(pack_fw.data(), static_cast<UINT32>(pack_fw.size()), &h) ==
          DaguCsDspOk);
    CHECK_EQ_U32(h.flags, 1u);
    std::vector<UINT8> pack_cal = make_csfw(2u, {}, {}, cals);
    CHECK(dagu_cs35l41_dsp_parse_csfw(pack_cal.data(), static_cast<UINT32>(pack_cal.size()), &h) ==
          DaguCsDspOk);
    CHECK_EQ_U32(h.flags, 2u);
    CHECK_EQ_U32(h.wmfw_len, 0u);
    CHECK_EQ_U32(h.cal_r[1], 8400u);

    /* Malformed / truncated / out-of-bounds CSFW headers. */
    CHECK(dagu_cs35l41_dsp_parse_csfw(nullptr, 128u, &h) == DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_csfw(pack.data(), 128u, nullptr) == DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_csfw(pack.data(), 127u, &h) == DaguCsDspErrTooShort);

    std::vector<UINT8> p = pack;
    p[0] = 'X';
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrMagic);
    p = pack; poke_le32(p, 4u, 2u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrVersion);
    p = pack; poke_le32(p, 8u, 4u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrFlags);
    p = pack; poke_le32(p, 12u, 127u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 12u, static_cast<UINT32>(p.size()) + 1u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 16u, 64u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 20u, 0u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 24u, 64u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 28u, 0u);
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 28u, static_cast<UINT32>(p.size()));
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
    p = pack; poke_le32(p, 24u + 3u * 8u, static_cast<UINT32>(p.size()));
    CHECK(dagu_cs35l41_dsp_parse_csfw(p.data(), static_cast<UINT32>(p.size()), &h) ==
          DaguCsDspErrBounds);
}

/* ------------------------------------------------------------------------- */
/* Test: WMFW v3 parser and chunk emitter                                    */
/* ------------------------------------------------------------------------- */
static void test_wmfw()
{
    const std::vector<UINT8> halo = pack_words(make_halo_words(0x1F4u, default_algs()));
    const std::vector<UINT8> xm52 = pattern(24u, 1u);
    const std::vector<UINT8> ym0 = pattern(24u, 2u);
    const std::vector<UINT8> ym100 = pattern(6000u, 3u);
    const std::vector<UINT8> pm0 = pattern(4100u, 4u);
    const std::vector<UINT8> xm_u = pattern(8u, 5u);
    const std::vector<UINT8> ym_u = pattern(12u, 6u);
    const std::vector<UINT8> bytes = make_base_wmfw();

    DaguCsDspWmfwInfo info;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(bytes.data(), static_cast<UINT32>(bytes.size()), &info) ==
          DaguCsDspOk);
    CHECK_EQ_U32(info.header_len, 0x28u);
    CHECK_EQ_U32(info.rev, 0x0300u);
    CHECK_EQ_U32(info.core, 4u);
    CHECK_EQ_U32(info.ver, 3u);
    CHECK_EQ_U32(info.xm_size, 1280u);
    CHECK_EQ_U32(info.ym_size, 2000u);
    CHECK_EQ_U32(info.pm_size, 4084u);
    CHECK_EQ_U32(info.zm_size, 0u);
    CHECK(info.timestamp == 0x1122334455667788ULL);
    CHECK_EQ_U32(info.checksum, 0xA5A5A5A5u);
    CHECK_EQ_U32(info.core_id, 0x00040000u);
    CHECK_EQ_U32(info.block_rev, 0x00030000u);
    CHECK_EQ_U32(info.vendor_id, 2u);
    CHECK_EQ_U32(info.fw_id, 0x000400A4u);
    CHECK_EQ_U32(info.fw_ver, 0x00002B01u);
    CHECK_EQ_U32(info.fw_xm_base, 0x1F4u);
    CHECK_EQ_U32(info.fw_xm_size, 0x0Eu);
    CHECK_EQ_U32(info.fw_ym_base, 0u);
    CHECK_EQ_U32(info.fw_ym_size, 0u);
    CHECK_EQ_U32(info.n_algs, 2u);
    CHECK_EQ_U32(info.algs[0].id, 0xCDu);
    CHECK_EQ_U32(info.algs[0].ver, 0x1D3F01u);
    CHECK_EQ_U32(info.algs[0].xm_base, 0x94u);
    CHECK_EQ_U32(info.algs[0].xm_size, 0x50u);
    CHECK_EQ_U32(info.algs[0].ym_base, 0x0Eu);
    CHECK_EQ_U32(info.algs[0].ym_size, 0x7BCu);
    CHECK_EQ_U32(info.algs[1].id, 0xF20Bu);
    CHECK_EQ_U32(info.algs[1].ver, 0x100u);
    CHECK_EQ_U32(info.algs[1].xm_base, 0x176u);
    CHECK_EQ_U32(info.algs[1].xm_size, 0x4Cu);
    CHECK_EQ_U32(info.algs[1].ym_base, 0u);
    CHECK_EQ_U32(info.algs[1].ym_size, 0u);
    CHECK_EQ_U32(info.halo_state_addr, 0x028007D0u);
    CHECK(info.cspl_present != 0);
    CHECK_EQ_U32(info.cspl_xm_base, 0x94u);
    CHECK_EQ_U32(info.cal_r_addr, 0x02800268u);
    CHECK_EQ_U32(info.cal_ambient_addr, 0x0280026Cu);
    CHECK_EQ_U32(info.cal_status_addr, 0x02800270u);
    CHECK_EQ_U32(info.cal_checksum_addr, 0x02800274u);
    CHECK_EQ_U32(info.cal_r_selected_addr, 0x02800278u);
    CHECK_EQ_U32(info.cal_set_status_addr, 0x0280027Cu);

    /* A firmware without the CSPL algorithm has no derived cal addresses. */
    const std::vector<UINT8> no_cspl = make_wmfw(
        {{0x11u, 0u, pack_words(make_halo_words(0x1F4u, {{0x0000F20Bu, 0x100u, 0x176u, 0x4Cu, 0u, 0u}}))}});
    DaguCsDspWmfwInfo nci;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(no_cspl.data(), static_cast<UINT32>(no_cspl.size()), &nci) ==
          DaguCsDspOk);
    CHECK(nci.cspl_present == 0);
    CHECK_EQ_U32(nci.cal_r_addr, 0u);
    CHECK_EQ_U32(nci.halo_state_addr, 0x028007D0u);

    /* Chunk emitter: 9 chunks, exact addresses, split data, max 4080. */
    ChunkLog log;
    UINT32 count = 0xDEADBEEFu;
    CHECK(dagu_cs35l41_dsp_emit_wmfw_chunks(bytes.data(), static_cast<UINT32>(bytes.size()),
                                            record_chunk, &log, &count) == DaguCsDspOk);
    CHECK_EQ_U32(count, 9u);
    const std::vector<ExpectedChunk> exp = {
        {0x02000000u, halo},
        {0x0200009Cu, xm52},
        {0x02C00000u, ym0},
        {0x02C0012Cu, slice(ym100, 0u, 4080u)},
        {0x02C0111Cu, slice(ym100, 4080u, 1920u)},
        {0x03800000u, slice(pm0, 0u, 4080u)},
        {0x03800FF0u, slice(pm0, 4080u, 20u)},
        {0x02800010u, xm_u},
        {0x03400020u, ym_u},
    };
    expect_chunks(log, exp);
    CHECK_EQ_U32(concat_chunks(log).size(), 10240u);

    ChunkLog stoplog;
    stoplog.stop_after = 2u;
    UINT32 stop_count = 0u;
    CHECK(dagu_cs35l41_dsp_emit_wmfw_chunks(bytes.data(), static_cast<UINT32>(bytes.size()),
                                            record_chunk, &stoplog, &stop_count) ==
          DaguCsDspErrCallback);
    CHECK_EQ_U32(stop_count, 2u);
    CHECK_EQ_U32(stoplog.chunks.size(), 2u);

    count = 123u;
    CHECK(dagu_cs35l41_dsp_emit_wmfw_chunks(bytes.data(), static_cast<UINT32>(bytes.size()),
                                            nullptr, nullptr, &count) == DaguCsDspErrNull);
    CHECK_EQ_U32(count, 0u);

    /* Malformed / truncated / bad-alignment WMFW images. */
    DaguCsDspWmfwInfo bad;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(nullptr, 40u, &bad) == DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_wmfw(bytes.data(), static_cast<UINT32>(bytes.size()), nullptr) ==
          DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_wmfw(bytes.data(), 39u, &bad) == DaguCsDspErrTooShort);

    std::vector<UINT8> p = bytes;
    p[0] = 'X';
    CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
          DaguCsDspErrMagic);
    p = bytes; p[10] = 2u;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
          DaguCsDspErrCore);
    p = bytes; p[11] = 2u;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
          DaguCsDspErrVersion);
    p = bytes; poke_le32(p, 4u, 0x27u);
    CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
          DaguCsDspErrHeader);
    p = bytes; poke_le32(p, 4u, static_cast<UINT32>(p.size()) + 1u);
    CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
          DaguCsDspErrHeader);

    /* Region length beyond the file and a truncated region header. */
    p = bytes;
    const std::vector<WmfwRegionLoc> locs = locate_wmfw_regions(bytes);
    CHECK(!locs.empty());
    if (!locs.empty()) {
        poke_le32(p, static_cast<size_t>(locs[0].pos) + 4u, 0xFFFFu);
        CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
              DaguCsDspErrBounds);
    }
    p = bytes;
    p.push_back(0u); p.push_back(0u); p.push_back(0u); p.push_back(0u);
    CHECK(dagu_cs35l41_dsp_parse_wmfw(p.data(), static_cast<UINT32>(p.size()), &bad) ==
          DaguCsDspErrBounds);

    /* Bad alignment for each data region type. */
    std::vector<UINT8> a;
    a = make_wmfw({{0x11u, 0u, halo}, {0x11u, 1u, pattern(13u, 1u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlign);
    a = make_wmfw({{0x11u, 0u, halo}, {0x12u, 0u, pattern(10u, 1u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlign);
    a = make_wmfw({{0x11u, 0u, halo}, {0x10u, 0u, pattern(21u, 1u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlign);
    a = make_wmfw({{0x11u, 0u, halo}, {0x05u, 0u, pattern(6u, 1u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlign);
    a = make_wmfw({{0x11u, 0u, halo}, {0x06u, 0u, pattern(2u, 1u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlign);

    /* Missing XM_PACKED at word offset 0, bad terminator, bad n_algs, short table. */
    a = make_wmfw({{0x11u, 1u, halo}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlg);
    a = make_wmfw({{0x11u, 0u, pack_words(make_halo_words(0x1F4u, default_algs(), 0x123456u))}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlg);
    a = make_wmfw({{0x11u, 0u, pack_words(make_halo_words(0x1F4u, {}))}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlg);
    {
        std::vector<UINT32> hw(10u, 0u);
        hw[0] = 0x00040000u; hw[1] = 0x00030000u; hw[2] = 2u;
        hw[3] = 0x000400A4u; hw[4] = 0x2B01u; hw[5] = 0x1F4u; hw[9] = 65u;
        a = make_wmfw({{0x11u, 0u, pack_words(hw)}});
        CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
              DaguCsDspErrAlg);
    }
    {
        std::vector<UINT32> hw(10u + 6u + 1u, 0u);
        hw[0] = 0x00040000u; hw[1] = 0x00030000u; hw[2] = 2u;
        hw[3] = 0x000400A4u; hw[4] = 0x2B01u; hw[5] = 0x1F4u; hw[9] = 2u;
        hw[10] = 0xCDu; hw[11] = 0x1D3F01u; hw[12] = 0x94u;
        hw[16] = DAGU_CS35L41_WMFW_HALO_TERMINATOR;
        a = make_wmfw({{0x11u, 0u, pack_words(hw)}});
        CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
              DaguCsDspErrAlg);
    }
    a = make_wmfw({{0x11u, 0u, pattern(12u, 1u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmfw(a.data(), static_cast<UINT32>(a.size()), &bad) ==
          DaguCsDspErrAlg);
}

/* ------------------------------------------------------------------------- */
/* Test: WMDR v1 parser and chunk emitter                                    */
/* ------------------------------------------------------------------------- */
static std::vector<UINT8> wmdr_writable_stream(const std::vector<UINT8> &bin)
{
    std::vector<UINT8> out;
    UINT32 pos = read_le32(bin, 4u);
    while (static_cast<size_t>(pos) + 20u <= bin.size()) {
        const UINT32 type = read_le16(bin, pos + 2u);
        const UINT32 len = read_le32(bin, pos + 16u);
        if (type == 0x10u || type == 0x11u || type == 0x12u || type == 0x05u || type == 0x06u) {
            out.insert(out.end(), bin.begin() + static_cast<std::ptrdiff_t>(pos + 20u),
                       bin.begin() + static_cast<std::ptrdiff_t>(pos + 20u + len));
        }
        pos += 20u + len;
        pos = (pos + 3u) & ~3u;
    }
    return out;
}

static void test_wmdr()
{
    const std::vector<UINT8> wmfw_bytes = make_base_wmfw();
    DaguCsDspWmfwInfo wi;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(wmfw_bytes.data(), static_cast<UINT32>(wmfw_bytes.size()),
                                      &wi) == DaguCsDspOk);

    const std::vector<UINT8> bin = make_base_wmdr();
    DaguCsDspWmdrInfo info;
    CHECK(dagu_cs35l41_dsp_parse_wmdr(bin.data(), static_cast<UINT32>(bin.size()), &wi, &info) ==
          DaguCsDspOk);
    CHECK_EQ_U32(info.header_len, 0x10u);
    CHECK_EQ_U32(info.rev, 0x012B0001u);
    CHECK_EQ_U32(info.core_ver, 0x00000304u);
    CHECK_EQ_U32(info.block_count, 10u);
    CHECK_EQ_U32(info.writable_block_count, 6u);
    CHECK_EQ_U32(info.writable_bytes, 8956u);

    ChunkLog log;
    UINT32 count = 0u;
    CHECK(dagu_cs35l41_dsp_emit_chunks(bin.data(), static_cast<UINT32>(bin.size()), &wi,
                                       record_chunk, &log, &count) == DaguCsDspOk);
    CHECK_EQ_U32(count, 8u);
    const std::vector<UINT8> xm0 = pattern(24u, 23u);
    const std::vector<UINT8> ym0 = pattern(4800u, 24u);
    const std::vector<UINT8> xmu = pattern(8u, 25u);
    const std::vector<UINT8> ymu = pattern(12u, 26u);
    const std::vector<UINT8> pm = pattern(4100u, 27u);
    const std::vector<UINT8> xm1 = pattern(12u, 28u);
    const std::vector<ExpectedChunk> exp = {
        {0x020001CCu, xm0},
        {0x02C0015Cu, slice(ym0, 0u, 4080u)},
        {0x02C0114Cu, slice(ym0, 4080u, 720u)},
        {0x02800270u, xmu},
        {0x03401810u, ymu},
        {0x03800040u, slice(pm, 0u, 4080u)},
        {0x03801030u, slice(pm, 4080u, 20u)},
        {0x02000460u, xm1},
    };
    expect_chunks(log, exp);
    CHECK_EQ_U32(concat_chunks(log).size(), 8956u);

    ChunkLog stoplog;
    stoplog.stop_after = 2u;
    UINT32 stop_count = 0u;
    CHECK(dagu_cs35l41_dsp_emit_chunks(bin.data(), static_cast<UINT32>(bin.size()), &wi,
                                       record_chunk, &stoplog, &stop_count) ==
          DaguCsDspErrCallback);
    CHECK_EQ_U32(stop_count, 2u);

    count = 99u;
    CHECK(dagu_cs35l41_dsp_emit_chunks(bin.data(), static_cast<UINT32>(bin.size()), &wi,
                                       nullptr, nullptr, &count) == DaguCsDspErrNull);
    CHECK_EQ_U32(count, 0u);

    /* PM blocks need no algorithm table; metadata/unknown blocks are skipped. */
    const std::vector<UINT8> pm_only =
        make_wmdr({{0x0040u, 0x0010u, 0u, 0u, 0u, pattern(20u, 31u)}});
    DaguCsDspWmdrInfo pmi;
    CHECK(dagu_cs35l41_dsp_parse_wmdr(pm_only.data(), static_cast<UINT32>(pm_only.size()), &wi,
                                      &pmi) == DaguCsDspOk);
    CHECK_EQ_U32(pmi.block_count, 1u);
    CHECK_EQ_U32(pmi.writable_block_count, 1u);
    ChunkLog pmlog;
    UINT32 pmcount = 0u;
    CHECK(dagu_cs35l41_dsp_emit_chunks(pm_only.data(), static_cast<UINT32>(pm_only.size()), &wi,
                                       record_chunk, &pmlog, &pmcount) == DaguCsDspOk);
    CHECK_EQ_U32(pmcount, 1u);
    CHECK_EQ_U32(pmlog.chunks[0].addr, 0x03800040u);
    CHECK(pmlog.chunks[0].data == pattern(20u, 31u));

    const std::vector<UINT8> meta_only = make_wmdr({
        {0u, 0xFE00u, 0u, 0u, 0u, pattern(7u, 32u)},
        {0u, 0xFF00u, 0u, 0u, 0u, pattern(3u, 33u)},
        {0u, 0xFC00u, 0u, 0u, 0u, pattern(5u, 34u)},
    });
    CHECK(dagu_cs35l41_dsp_parse_wmdr(meta_only.data(), static_cast<UINT32>(meta_only.size()),
                                      &wi, &pmi) == DaguCsDspOk);
    CHECK_EQ_U32(pmi.block_count, 3u);
    CHECK_EQ_U32(pmi.writable_block_count, 0u);

    const std::vector<UINT8> unknown_only =
        make_wmdr({{0u, 0x1234u, 0u, 0u, 0u, pattern(4u, 35u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmdr(unknown_only.data(),
                                      static_cast<UINT32>(unknown_only.size()), &wi, &pmi) ==
          DaguCsDspOk);
    CHECK_EQ_U32(pmi.block_count, 1u);
    CHECK_EQ_U32(pmi.writable_block_count, 0u);

    /* Header longer than 16 bytes: blocks start at header_len. */
    const std::vector<UINT8> hdr20 = make_wmdr(
        {{0x0010u, 0x0011u, 0x000000CDu, 0u, 0u, pattern(12u, 36u)}}, 0x012B0001u, 0x304u, 0x14u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(hdr20.data(), static_cast<UINT32>(hdr20.size()), &wi,
                                      &pmi) == DaguCsDspOk);
    CHECK_EQ_U32(pmi.header_len, 0x14u);
    CHECK_EQ_U32(pmi.block_count, 1u);
    CHECK_EQ_U32(pmi.writable_block_count, 1u);

    /* Malformed / truncated WMDR. */
    const std::vector<UINT8> simple =
        make_wmdr({{0x0010u, 0x0011u, 0x000000CDu, 0u, 0u, pattern(12u, 40u)}});
    CHECK(dagu_cs35l41_dsp_parse_wmdr(nullptr, 16u, &wi, &pmi) == DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(simple.data(), static_cast<UINT32>(simple.size()), nullptr,
                                      &pmi) == DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(simple.data(), static_cast<UINT32>(simple.size()), &wi,
                                      nullptr) == DaguCsDspErrNull);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(simple.data(), 15u, &wi, &pmi) == DaguCsDspErrTooShort);

    std::vector<UINT8> p = simple;
    p[0] = 'X';
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrMagic);
    p = simple; poke_le32(p, 4u, 15u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrHeader);
    p = simple; poke_le32(p, 4u, static_cast<UINT32>(p.size()) + 1u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrBounds);
    p = simple; poke_be32(p, 8u, 0x00000002u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrVersion);
    p = simple; poke_le32(p, 16u + 16u, 1000u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrBounds);
    p = simple; poke_le32(p, 16u + 4u, 0x99u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrAlg);
    p = simple;
    p.push_back(0u); p.push_back(0u); p.push_back(0u); p.push_back(0u);
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrBounds);
    p = make_wmdr({{0x0010u, 0x0011u, 0x000000CDu, 0u, 0u, pattern(3u, 41u)}});
    p.pop_back(); /* remove the one padding byte */
    CHECK(dagu_cs35l41_dsp_parse_wmdr(p.data(), static_cast<UINT32>(p.size()), &wi, &pmi) ==
          DaguCsDspErrBounds);
}

/* ------------------------------------------------------------------------- */
/* Test: MPU writes and calibration checksum                                 */
/* ------------------------------------------------------------------------- */
static void test_mpu_and_cal()
{
    DaguCsDspRegWrite w[DAGU_CS35L41_MPU_WRITE_COUNT];
    CHECK_EQ_U32(dagu_cs35l41_dsp_mpu_writes(w, DAGU_CS35L41_MPU_WRITE_COUNT), 23u);
    CHECK_EQ_U32(w[0].reg, 0x02BC3140u);
    CHECK_EQ_U32(w[0].value, 0x5555u);
    CHECK_EQ_U32(w[1].reg, 0x02BC3140u);
    CHECK_EQ_U32(w[1].value, 0xAAAAu);
    const UINT32 offsets[5] = {0x00u, 0x04u, 0x08u, 0x0Cu, 0x14u};
    UINT32 idx = 2u;
    for (UINT32 bank = 0u; bank < 4u; ++bank) {
        for (UINT32 i = 0u; i < 5u; ++i) {
            CHECK_EQ_U32(w[idx].reg, 0x02BC3000u + bank * 0x18u + offsets[i]);
            CHECK_EQ_U32(w[idx].value, 0xFFFFFFFFu);
            ++idx;
        }
    }
    CHECK_EQ_U32(idx, 22u);
    CHECK_EQ_U32(w[22].reg, 0x02BC3140u);
    CHECK_EQ_U32(w[22].value, 0u);

    DaguCsDspRegWrite shortw[5] = {};
    CHECK_EQ_U32(dagu_cs35l41_dsp_mpu_writes(shortw, 5u), 5u);
    CHECK_EQ_U32(shortw[4].reg, 0x02BC3008u);
    CHECK_EQ_U32(shortw[4].value, 0xFFFFFFFFu);
    CHECK_EQ_U32(dagu_cs35l41_dsp_mpu_writes(shortw, 0u), 0u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_mpu_writes(nullptr, 23u), 0u);

    CHECK_EQ_U32(dagu_cs35l41_dsp_cal_checksum(8392u, 1u), 8393u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_cal_checksum(0u, 0u), 0u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_cal_checksum(0xFFFFFFFFu, 2u), 1u);
    CHECK_EQ_U32(dagu_cs35l41_dsp_cal_checksum(DAGU_CS35L41_DSP_CAL_R_DEFAULT,
                                               DAGU_CS35L41_DSP_CAL_STATUS_DEFAULT),
                 8393u);
    CHECK_EQ_U32(DAGU_CS35L41_DSP_CAL_R_DEFAULT, 8392u);
    CHECK_EQ_U32(DAGU_CS35L41_DSP_CAL_AMBIENT_DEFAULT, 30u);
    CHECK_EQ_U32(DAGU_CS35L41_DSP_CAL_STATUS_DEFAULT, 1u);
}

/* ------------------------------------------------------------------------- */
/* Test: factory OTP trim unpack (stock k81 otp_map_1 / otp_map_2)           */
/* ------------------------------------------------------------------------- */
static void fill_test_otp_mem(UINT32 mem[DAGU_CS35L41_OTP_SIZE_WORDS])
{
    for (UINT32 i = 0u; i < DAGU_CS35L41_OTP_SIZE_WORDS; ++i) mem[i] = 0u;
    /* Map cursor starts at word 2 bit 16. These words exercise plain fields, a field
     * crossing word 2 -> 3 (0x2090), a second crossing word 3 -> 4 (0x3950), and the
     * map_1/map_2 difference at OTP bit 7 of word 22 (skipped vs VMON_POL 0x4000). */
    mem[2] = 0xD5550000u;
    mem[3] = 0xD2AAAB65u;
    mem[4] = 0x00000033u;
    mem[22] = 0x33221180u;
    mem[23] = 0x12345644u;
}

static std::map<UINT32, UINT32> apply_otp_updates(const DaguCsDspRegUpdate *updates, UINT32 count,
                                                  std::map<UINT32, UINT32> regs)
{
    for (UINT32 i = 0u; i < count; ++i) {
        UINT32 cur = 0u;
        const std::map<UINT32, UINT32>::iterator it = regs.find(updates[i].reg);
        if (it != regs.end()) cur = it->second;
        regs[updates[i].reg] =
            (cur & ~updates[i].mask) | (updates[i].value & updates[i].mask);
    }
    return regs;
}

static const DaguCsDspRegUpdate *find_otp_update(const DaguCsDspRegUpdate *updates, UINT32 count,
                                                 UINT32 reg, UINT32 mask)
{
    for (UINT32 i = 0u; i < count; ++i) {
        if (updates[i].reg == reg && updates[i].mask == mask) return &updates[i];
    }
    return NULL;
}

static void test_otp_unpack()
{
    UINT32 mem[DAGU_CS35L41_OTP_SIZE_WORDS];
    fill_test_otp_mem(mem);

    DaguCsDspRegUpdate up1[DAGU_CS35L41_OTP_MAX_UPDATES];
    BOOL matched = false;
    UINT32 n1 = dagu_cs35l41_dsp_unpack_otp(0x01u, 0x00035A40u, mem, up1,
                                            DAGU_CS35L41_OTP_MAX_UPDATES, &matched);
    CHECK(matched == true);
    CHECK_EQ_U32(n1, 98u);

    /* Direct field checks, including both word-boundary crossings. */
    const DaguCsDspRegUpdate *u;
    u = find_otp_update(up1, n1, DAGU_CS35L41_REG_TRIM_OSC, 0x0000000Fu);
    CHECK(u != NULL);
    if (u != NULL) CHECK_EQ_U32(u->value, 0x00000005u);
    u = find_otp_update(up1, n1, DAGU_CS35L41_REG_TRIM_OSC, 0x00000080u);
    CHECK(u != NULL);
    if (u != NULL) CHECK_EQ_U32(u->value, 0x00000080u);
    u = find_otp_update(up1, n1, 0x00002090u, 0x00003C00u); /* crosses word 2 -> 3 */
    CHECK(u != NULL);
    if (u != NULL) CHECK_EQ_U32(u->value, 0x00002C00u);
    u = find_otp_update(up1, n1, DAGU_CS35L41_REG_PLL_LDOA, 0x00007800u);
    CHECK(u != NULL);
    if (u != NULL) CHECK_EQ_U32(u->value, 0x00006000u);
    u = find_otp_update(up1, n1, 0x00003950u, 0xFF000000u); /* crosses word 3 -> 4 */
    CHECK(u != NULL);
    if (u != NULL) CHECK_EQ_U32(u->value, 0x67000000u);

    BOOL any_zero_reg = false;
    for (UINT32 i = 0u; i < n1; ++i) {
        if (up1[i].reg == 0u) any_zero_reg = true;
    }
    CHECK(any_zero_reg == false);

    std::map<UINT32, UINT32> regs;
    regs[DAGU_CS35L41_REG_TRIM_OSC] = 0x00000100u; /* bits outside the OTP masks survive */
    regs = apply_otp_updates(up1, n1, regs);
    CHECK_EQ_U32(regs[DAGU_CS35L41_REG_TRIM_OSC], 0x00000185u);
    CHECK_EQ_U32(regs[0x0000208Cu], 0x2A000000u);
    CHECK_EQ_U32(regs[0x00002090u], 0x0002AC00u);
    CHECK_EQ_U32(regs[DAGU_CS35L41_REG_PLL_LDOA], 0x00006000u);
    CHECK_EQ_U32(regs[0x0000394Cu], 0x01000000u);
    CHECK_EQ_U32(regs[0x00003950u], 0x67A52A55u);
    CHECK_EQ_U32(regs[0x00017040u], 0x44332211u);
    CHECK_EQ_U32(regs[0x00017044u], 0x00123456u);
    CHECK(regs.find(0x00004000u) == regs.end()); /* map_1 extra bit is skipped */

    /* id=0x02 / devid=0x35a40: otp_map_2 (adds VMON_POL, no extra bit). */
    DaguCsDspRegUpdate up2[DAGU_CS35L41_OTP_MAX_UPDATES];
    matched = false;
    UINT32 n2 = dagu_cs35l41_dsp_unpack_otp(0x02u, 0x00035A40u, mem, up2,
                                            DAGU_CS35L41_OTP_MAX_UPDATES, &matched);
    CHECK(matched == true);
    CHECK_EQ_U32(n2, 99u);
    std::map<UINT32, UINT32> regs2 = apply_otp_updates(up2, n2, {});
    CHECK_EQ_U32(regs2[0x00002030u], 0x00000085u);
    CHECK_EQ_U32(regs2[0x00002090u], 0x0002AC00u);
    CHECK_EQ_U32(regs2[0x0000300Cu], 0x00006000u);
    CHECK_EQ_U32(regs2[0x00003950u], 0x67A52A55u);
    CHECK_EQ_U32(regs2[0x00004000u], 0x00000800u); /* VMON_POL */
    CHECK_EQ_U32(regs2[0x00017040u], 0x44332211u);

    /* id=0x03 / devid=0: also otp_map_2. */
    matched = false;
    UINT32 n3 = dagu_cs35l41_dsp_unpack_otp(0x03u, 0x00000000u, mem, up2,
                                            DAGU_CS35L41_OTP_MAX_UPDATES, &matched);
    CHECK(matched == true);
    CHECK_EQ_U32(n3, 99u);
    std::map<UINT32, UINT32> regs3 = apply_otp_updates(up2, n3, {});
    CHECK_EQ_U32(regs3[0x00004000u], 0x00000800u);
    CHECK_EQ_U32(regs3[0x00002030u], 0x00000085u);

    /* Unmatched (id, devid) pairs: matched=false and count=0. */
    matched = true;
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_otp(0x03u, 0x00035A40u, mem, up2,
                                             DAGU_CS35L41_OTP_MAX_UPDATES, &matched),
                 0u);
    CHECK(matched == false);
    matched = true;
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_otp(0x01u, 0x00000000u, mem, up2,
                                             DAGU_CS35L41_OTP_MAX_UPDATES, &matched),
                 0u);
    CHECK(matched == false);
    matched = true;
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_otp(0x7Fu, 0x00035A40u, mem, up2,
                                             DAGU_CS35L41_OTP_MAX_UPDATES, &matched),
                 0u);
    CHECK(matched == false);

    /* Capacity truncation and NULL/zero-capacity handling. */
    DaguCsDspRegUpdate capbuf[4] = {};
    matched = false;
    UINT32 nc = dagu_cs35l41_dsp_unpack_otp(0x01u, 0x00035A40u, mem, capbuf, 4u, &matched);
    CHECK(matched == true);
    CHECK_EQ_U32(nc, 4u);
    for (UINT32 i = 0u; i < 4u; ++i) {
        CHECK_EQ_U32(capbuf[i].reg, up1[i].reg);
        CHECK_EQ_U32(capbuf[i].mask, up1[i].mask);
        CHECK_EQ_U32(capbuf[i].value, up1[i].value);
    }
    matched = false;
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_otp(0x01u, 0x00035A40u, mem, NULL, 0u, &matched), 0u);
    CHECK(matched == true);
    matched = true;
    CHECK_EQ_U32(dagu_cs35l41_dsp_unpack_otp(0x01u, 0x00035A40u, NULL, up1,
                                             DAGU_CS35L41_OTP_MAX_UPDATES, &matched),
                 0u);
    CHECK(matched == false);
}

/* ------------------------------------------------------------------------- */
/* Test: coldLoad()/applyOtpUnpackOnce() through a fake DaguCs35l41DspIo      */
/* ------------------------------------------------------------------------- */
struct FakeDspIo {
    std::map<UINT32, UINT32> regs;
    std::vector<std::pair<UINT32, UINT32>> writes;
    std::vector<UINT32> reads;
    std::vector<std::pair<UINT32, UINT32>> blocks;
};

static BOOL fake_dsp_read(VOID *ctx, UINT32 reg, UINT32 *value)
{
    FakeDspIo *f = static_cast<FakeDspIo *>(ctx);
    f->reads.push_back(reg);
    const std::map<UINT32, UINT32>::const_iterator it = f->regs.find(reg);
    *value = (it != f->regs.end()) ? it->second : 0u;
    return true;
}

static BOOL fake_dsp_write(VOID *ctx, UINT32 reg, UINT32 value)
{
    FakeDspIo *f = static_cast<FakeDspIo *>(ctx);
    f->writes.push_back(std::make_pair(reg, value));
    f->regs[reg] = value;
    return true;
}

static BOOL fake_dsp_write_block(VOID *ctx, UINT32 reg, const UINT8 *data, UINT32 len)
{
    FakeDspIo *f = static_cast<FakeDspIo *>(ctx);
    (void)data;
    f->blocks.push_back(std::make_pair(reg, len));
    return true;
}

static VOID fake_dsp_delay_us(VOID *ctx, UINT32 us)
{
    (void)ctx;
    (void)us;
}

static VOID fake_dsp_sleep_ms(VOID *ctx, UINT32 ms)
{
    (void)ctx;
    (void)ms;
}

static DaguCs35l41DspIo make_fake_dsp_io(FakeDspIo *f)
{
    DaguCs35l41DspIo io;
    io.ctx = f;
    io.read32 = fake_dsp_read;
    io.write32 = fake_dsp_write;
    io.writeBlock = fake_dsp_write_block;
    io.delayUs = fake_dsp_delay_us;
    io.sleepMs = fake_dsp_sleep_ms;
    return io;
}

static UINT32 fake_count_writes(const FakeDspIo &f, UINT32 reg)
{
    UINT32 n = 0u;
    for (const std::pair<UINT32, UINT32> &w : f.writes) {
        if (w.first == reg) ++n;
    }
    return n;
}

static UINT32 fake_count_reads(const FakeDspIo &f, UINT32 reg)
{
    UINT32 n = 0u;
    for (const UINT32 r : f.reads) {
        if (r == reg) ++n;
    }
    return n;
}

static std::vector<UINT8> make_test_pack()
{
    const std::vector<UINT8> wmfw = make_base_wmfw();
    const std::vector<UINT8> bin = make_base_wmdr();
    const std::vector<std::vector<UINT8>> bins = {bin, bin, bin, bin};
    const std::vector<CalSpec> cals = {
        {1u, 8392u, 30u, 1u}, {1u, 8400u, 31u, 2u},
        {0u, 0u, 0u, 0u}, {1u, 9000u, 40u, 3u}};
    return make_csfw(3u, wmfw, bins, cals);
}

static void seed_fake_otp(FakeDspIo &f, UINT32 otp_id, UINT32 devid_otp,
                          const UINT32 mem[DAGU_CS35L41_OTP_SIZE_WORDS])
{
    f.regs[0x00000010u] = otp_id;
    f.regs[0x00002850u] = devid_otp;
    for (UINT32 i = 0u; i < DAGU_CS35L41_OTP_SIZE_WORDS; ++i) {
        f.regs[0x00000400u + i * 4u] = mem[i];
    }
}

static void test_dsp_coldload()
{
    const std::vector<UINT8> pack = make_test_pack();
    CHECK(dagu_cs35l41_dsp_load_image(pack.data(), static_cast<UINT32>(pack.size())) ==
          DAGU_CS35L41_DSP_OK);

    UINT32 otpMem[DAGU_CS35L41_OTP_SIZE_WORDS];
    fill_test_otp_mem(otpMem);

    gAmp[0] = AmpState{};
    gAmp[1] = AmpState{};
    gAmp[2] = AmpState{};

    /* First coldLoad: matched OTP map, errata then unpack, SP_ENABLES before core start. */
    FakeDspIo f;
    seed_fake_otp(f, 0x01u, 0x00035A40u, otpMem);
    f.regs[0x00010098u] = 0x00000002u; /* PLL_LOCK */
    f.regs[0x0001009Cu] = 0x00000002u; /* OTP_BOOT_DONE */
    f.regs[0x028007D0u] = 2u;          /* HALO_STATE RUN */
    f.regs[0x00002030u] = 0x00000100u; /* TRIM_OSC bits outside the OTP masks */
    f.regs[0x00004800u] = 0x00000001u; /* SP_ENABLES: unrelated bit preserved */
    DaguCs35l41DspIo io = make_fake_dsp_io(&f);

    CHECK(coldLoad(0u, &io) == DAGU_CS35L41_DSP_OK);
    CHECK_EQ_U32(fake_count_writes(f, DAGU_CS35L41_REG_HALO_CORE_SOFT_RESET), 0u);
    CHECK(fake_count_reads(f, 0x00000010u) == 1u);
    CHECK(fake_count_reads(f, 0x00002850u) == 1u);
    for (UINT32 i = 0u; i < DAGU_CS35L41_OTP_SIZE_WORDS; ++i) {
        CHECK_EQ_U32(fake_count_reads(f, 0x00000400u + i * 4u), 1u);
    }
    CHECK_EQ_U32(f.regs[0x00002030u], 0x00000185u);
    CHECK_EQ_U32(f.regs[0x00002090u], 0x0002AC00u);
    CHECK_EQ_U32(f.regs[0x0000300Cu], 0x00006000u);
    /* TEST_KEY: errata unlock/lock (4) + OTP unlock/lock (4). */
    CHECK_EQ_U32(fake_count_writes(f, DAGU_CS35L41_REG_TEST_KEY_CTL), 8u);
    CHECK_EQ_U32(f.regs[0x00004800u], 0x00010001u);
    size_t spIdx = static_cast<size_t>(-1);
    size_t enIdx = static_cast<size_t>(-1);
    for (size_t i = 0u; i < f.writes.size(); ++i) {
        if (f.writes[i].first == DAGU_CS35L41_REG_SP_ENABLES &&
            (f.writes[i].second & DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN) != 0u) {
            spIdx = i;
        }
        if (f.writes[i].first == DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL &&
            (f.writes[i].second & DAGU_CS35L41_HALO_CORE_EN) != 0u) {
            enIdx = i;
        }
    }
    CHECK(spIdx != static_cast<size_t>(-1) && enIdx != static_cast<size_t>(-1) && spIdx < enIdx);
    CHECK(gAmp[0].otp_unpacked == true);
    CHECK_EQ_U32(static_cast<UINT32>(gAmp[0].state), static_cast<UINT32>(DaguCsDspAmpRunning));
    /* Success log reads GLOBAL_SAMPLE_RATE_HW and IRQ1_RAW_STATUS3 after the OTP pass. */
    CHECK(fake_count_reads(f, 0x028007D0u + 7u * 4u) >= 1u);
    CHECK(fake_count_reads(f, 0x00010098u) >= 2u);

    /* Second coldLoad: the OTP map is not read or applied again. */
    f.reads.clear();
    f.writes.clear();
    CHECK(coldLoad(0u, &io) == DAGU_CS35L41_DSP_OK);
    CHECK_EQ_U32(fake_count_reads(f, 0x00000010u), 0u);
    CHECK_EQ_U32(fake_count_reads(f, 0x00002850u), 0u);
    for (UINT32 i = 0u; i < DAGU_CS35L41_OTP_SIZE_WORDS; ++i) {
        CHECK_EQ_U32(fake_count_reads(f, 0x00000400u + i * 4u), 0u);
    }
    CHECK_EQ_U32(fake_count_writes(f, DAGU_CS35L41_REG_TEST_KEY_CTL), 4u);
    CHECK_EQ_U32(f.regs[0x00002030u], 0x00000185u);
    CHECK_EQ_U32(f.regs[0x0000300Cu], 0x00006000u);

    /* Unmatched OTP map: coldLoad still completes, latches otp_unpacked, no trim writes. */
    FakeDspIo f2;
    seed_fake_otp(f2, 0x7Fu, 0x00035A40u, otpMem);
    f2.regs[0x028007D0u] = 2u;
    f2.regs[0x0001009Cu] = 0x00000002u;
    DaguCs35l41DspIo io2 = make_fake_dsp_io(&f2);
    CHECK(coldLoad(1u, &io2) == DAGU_CS35L41_DSP_OK);
    CHECK(gAmp[1].otp_unpacked == true);
    CHECK_EQ_U32(fake_count_writes(f2, DAGU_CS35L41_REG_TEST_KEY_CTL), 4u);
    CHECK_EQ_U32(f2.regs[0x00002030u], 0u);
    f2.reads.clear();
    f2.writes.clear();
    CHECK(coldLoad(1u, &io2) == DAGU_CS35L41_DSP_OK);
    CHECK_EQ_U32(fake_count_reads(f2, 0x00000010u), 0u);
    CHECK_EQ_U32(fake_count_reads(f2, 0x00002850u), 0u);

    /* OTP_BOOT_ERR only logs a warning; the unpack is still attempted. */
    gAmp[1].otp_unpacked = false;
    FakeDspIo f3;
    seed_fake_otp(f3, 0x01u, 0x00035A40u, otpMem);
    f3.regs[0x00010098u] = DAGU_CS35L41_IRQ1_RAW3_OTP_BOOT_ERR;
    f3.regs[0x0001009Cu] = DAGU_CS35L41_IRQ1_RAW4_OTP_BOOT_DONE;
    f3.regs[0x00002030u] = 0x00000100u;
    DaguCs35l41DspIo io3 = make_fake_dsp_io(&f3);
    CHECK(applyOtpUnpackOnce(1u, &io3) == true);
    CHECK_EQ_U32(f3.regs[0x00002030u], 0x00000185u);
    CHECK_EQ_U32(f3.regs[0x0000300Cu], 0x00006000u);
    CHECK(gAmp[1].otp_unpacked == true);
    /* The console reset path (stop_amp) clears the latch for the next chip init. */
    CHECK(dagu_cs35l41_dsp_stop_amp(1u, &io3) == DAGU_CS35L41_DSP_OK);
    CHECK(gAmp[1].otp_unpacked == false);

    /* Halo stuck at state 3: report TIMEOUT and record last HALO_STATE. */
    FakeDspIo f4;
    seed_fake_otp(f4, 0x01u, 0x00035A40u, otpMem);
    f4.regs[0x0001009Cu] = 0x00000002u;
    f4.regs[0x028007D0u] = 3u;
    f4.regs[0x028007D0u + 7u * 4u] = 48000u;
    DaguCs35l41DspIo io4 = make_fake_dsp_io(&f4);
    CHECK(coldLoad(2u, &io4) == DAGU_CS35L41_DSP_ERR_TIMEOUT);
    CHECK_EQ_U32(gAmp[2].halo_state, 3u);
}

/* ------------------------------------------------------------------------- */
/* Optional real-file verification                                           */
/* ------------------------------------------------------------------------- */
static bool read_file(const std::string &path, std::vector<UINT8> &out)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    const long n = std::ftell(f);
    if (n < 0) {
        std::fclose(f);
        return false;
    }
    std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    const size_t got = out.empty() ? 0u : std::fread(out.data(), 1u, out.size(), f);
    std::fclose(f);
    return got == out.size();
}

static bool file_exists(const std::string &path)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

static std::string default_firmware_dir()
{
    std::string f = __FILE__;
    const size_t slash = f.find_last_of("/\\");
    if (slash == std::string::npos) return "firmware/cs35l41";
    return f.substr(0u, slash) + "/../firmware/cs35l41";
}

static void test_real_files(const std::string &dir)
{
    const std::string wmfw_path = dir + "/cs35l41-dsp1-spk-prot.wmfw";
    if (!file_exists(wmfw_path)) {
        std::printf("real firmware not present at %s; skipping real-file checks\n", dir.c_str());
        return;
    }

    std::vector<UINT8> wmfw;
    CHECK(read_file(wmfw_path, wmfw));
    DaguCsDspWmfwInfo wi;
    CHECK(dagu_cs35l41_dsp_parse_wmfw(wmfw.data(), static_cast<UINT32>(wmfw.size()), &wi) ==
          DaguCsDspOk);
    CHECK_EQ_U32(wi.fw_id, 0x000400A4u);
    CHECK_EQ_U32(wi.core_id, 0x00040000u);
    CHECK_EQ_U32(wi.block_rev, 0x00030000u);
    CHECK_EQ_U32(wi.vendor_id, 2u);
    CHECK_EQ_U32(wi.fw_ver, 0x00002B01u);
    CHECK_EQ_U32(wi.fw_xm_base, 0x1F4u);
    CHECK_EQ_U32(wi.fw_xm_size, 0x0Eu);
    CHECK_EQ_U32(wi.fw_ym_base, 0u);
    CHECK_EQ_U32(wi.fw_ym_size, 0u);
    CHECK_EQ_U32(wi.n_algs, 2u);
    CHECK_EQ_U32(wi.algs[0].id, 0xCDu);
    CHECK_EQ_U32(wi.algs[0].xm_base, 0x94u);
    CHECK_EQ_U32(wi.algs[0].ym_base, 0x0Eu);
    CHECK_EQ_U32(wi.algs[1].id, 0xF20Bu);
    CHECK_EQ_U32(wi.algs[1].xm_base, 0x176u);
    CHECK_EQ_U32(wi.halo_state_addr, 0x028007D0u);
    CHECK(wi.cspl_present != 0);
    CHECK_EQ_U32(wi.cal_r_addr, 0x02800268u);
    CHECK_EQ_U32(wi.cal_ambient_addr, 0x0280026Cu);
    CHECK_EQ_U32(wi.cal_status_addr, 0x02800270u);
    CHECK_EQ_U32(wi.cal_checksum_addr, 0x02800274u);
    CHECK_EQ_U32(wi.cal_r_selected_addr, 0x02800278u);
    CHECK_EQ_U32(wi.cal_set_status_addr, 0x0280027Cu);

    /* Real WMFW emits 12 chunks; verify exact addresses/lengths and data. */
    ChunkLog log;
    UINT32 count = 0u;
    CHECK(dagu_cs35l41_dsp_emit_wmfw_chunks(wmfw.data(), static_cast<UINT32>(wmfw.size()),
                                            record_chunk, &log, &count) == DaguCsDspOk);
    CHECK_EQ_U32(count, 12u);
    const std::vector<std::pair<UINT32, UINT32>> exp_layout = {
        {0x02000000u, 72u},   {0x0200009Cu, 528u},  {0x020003CCu, 1596u},
        {0x02000A14u, 1260u}, {0x02C00000u, 4080u}, {0x02C00FF0u, 1920u},
        {0x03800000u, 4080u}, {0x03800FF0u, 4080u}, {0x03801FE0u, 4080u},
        {0x03802FD0u, 4080u}, {0x03803FC0u, 4080u}, {0x03804FB0u, 20u},
    };
    CHECK(log.chunks.size() == exp_layout.size());
    if (log.chunks.size() == exp_layout.size()) {
        std::vector<UINT8> stream;
        for (const WmfwRegionLoc &r : locate_wmfw_regions(wmfw)) {
            if (r.type == 0x10u || r.type == 0x11u || r.type == 0x12u || r.type == 0x05u ||
                r.type == 0x06u) {
                stream.insert(stream.end(),
                              wmfw.begin() + static_cast<std::ptrdiff_t>(r.pos + 8u),
                              wmfw.begin() + static_cast<std::ptrdiff_t>(r.pos + 8u + r.len));
            }
        }
        size_t off = 0u;
        for (size_t i = 0; i < exp_layout.size(); ++i) {
            CHECK_EQ_U32(log.chunks[i].addr, exp_layout[i].first);
            CHECK_EQ_U32(log.chunks[i].data.size(), exp_layout[i].second);
            CHECK(log.chunks[i].data.size() <=
                  static_cast<size_t>(DAGU_CS35L41_DSP_MAX_CHUNK_BYTES));
            if (off + exp_layout[i].second <= stream.size()) {
                CHECK(std::equal(log.chunks[i].data.begin(), log.chunks[i].data.end(),
                                 stream.begin() + static_cast<std::ptrdiff_t>(off)));
            }
            off += exp_layout[i].second;
        }
        CHECK_EQ_U32(off, 29876u);
    }

    /* The calibration firmware image has the same identity/address layout. */
    std::vector<UINT8> cali;
    if (read_file(dir + "/cs35l41-dsp1-spk-cali.wmfw", cali)) {
        DaguCsDspWmfwInfo ci;
        CHECK(dagu_cs35l41_dsp_parse_wmfw(cali.data(), static_cast<UINT32>(cali.size()), &ci) ==
              DaguCsDspOk);
        CHECK_EQ_U32(ci.fw_id, 0x000400A4u);
        CHECK_EQ_U32(ci.cal_r_addr, 0x02800268u);
    }

    /* All four real tuning bins: same 3-chunk layout, data matches file. */
    const char *names[4] = {"BL", "BR", "TL", "TR"};
    for (int i = 0; i < 4; ++i) {
        const std::string path =
            dir + "/" + names[i] + "-cs35l41-dsp1-spk-prot.bin";
        std::vector<UINT8> bin;
        if (!read_file(path, bin)) continue;
        DaguCsDspWmdrInfo di;
        CHECK(dagu_cs35l41_dsp_parse_wmdr(bin.data(), static_cast<UINT32>(bin.size()), &wi,
                                          &di) == DaguCsDspOk);
        CHECK_EQ_U32(di.block_count, 4u);
        CHECK_EQ_U32(di.writable_block_count, 2u);
        CHECK_EQ_U32(di.writable_bytes, 4284u);

        ChunkLog blog;
        UINT32 bcount = 0u;
        CHECK(dagu_cs35l41_dsp_emit_chunks(bin.data(), static_cast<UINT32>(bin.size()), &wi,
                                           record_chunk, &blog, &bcount) == DaguCsDspOk);
        CHECK_EQ_U32(bcount, 3u);
        CHECK(blog.chunks.size() == 3u);
        if (blog.chunks.size() == 3u) {
            CHECK_EQ_U32(blog.chunks[0].addr, 0x02C0015Cu);
            CHECK_EQ_U32(blog.chunks[0].data.size(), 4080u);
            CHECK_EQ_U32(blog.chunks[1].addr, 0x02C0114Cu);
            CHECK_EQ_U32(blog.chunks[1].data.size(), 192u);
            CHECK_EQ_U32(blog.chunks[2].addr, 0x03401810u);
            CHECK_EQ_U32(blog.chunks[2].data.size(), 12u);
            const std::vector<UINT8> stream = wmdr_writable_stream(bin);
            CHECK_EQ_U32(stream.size(), 4284u);
            CHECK(concat_chunks(blog) == stream);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Main                                                                      */
/* ------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
    test_constants();
    test_unpack_and_region_addr();
    test_csfw();
    test_wmfw();
    test_wmdr();
    test_mpu_and_cal();
    test_otp_unpack();
    test_dsp_coldload();

    if (argc > 1) {
        test_real_files(argv[1]);
    } else {
        const std::string candidates[3] = {
            default_firmware_dir(),
            "package/drivers/Audio/firmware/cs35l41",
            "../firmware/cs35l41",
        };
        for (const std::string &dir : candidates) {
            if (file_exists(dir + "/cs35l41-dsp1-spk-prot.wmfw")) {
                test_real_files(dir);
                break;
            }
        }
    }

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
