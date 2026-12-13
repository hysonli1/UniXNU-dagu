/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the dagu M2 audio RPMh command-database parser (package/Audio/dsp/
 * DaguRpmhVote.cpp, the pure half: dagu_audio_cmddb_parse + dagu_audio_cmddb_level_index).
 *
 * The images are synthetic but the geometry is the board's: a 144-byte header (version, magic
 * 0x0c0330db, eight 16-byte slave records, checksum, reserved), 24-byte entries at
 * 144 + header_offset, and each entry's ARC level table at 144 + data_offset + aux_offset.
 * The expectations are the ones the ADSP proxy vote depends on: the RPMh address of lcx.lvl and
 * lmx.lvl, their level tables, and the index of TURBO (384), because an RPMh request carries the
 * index and not the level.
 *
 * Build (macOS), together with the unit under test and no IOKit at all:
 *   clang++ -std=c++17 -Wall -Wextra -Werror -Ipackage/common -Ipackage/Audio/board \
 *           -Ipackage/Audio/dsp package/Audio/tests/audio_cmddb_test.cpp \
 *           package/Audio/dsp/DaguRpmhVote.cpp -o /tmp/audio-cmddb-test
 *
 * The unit is compiled without DAGU_AUDIO_KERNEL here, which is exactly what keeps the survey,
 * the RPMh vote and the SMMU code out of this binary: if the parser ever grew an IOKit or MMIO
 * dependency, this translation unit would stop compiling and the test would stop building. */
#include "types.h"
#include "DaguRpmhVote.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                      \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

static const UINT32 kImageBytes = 4096u;

/* ---- little-endian writers over the image ---- */

static void wr16(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
}

static void wr32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
    p[2] = (UINT8)((v >> 16) & 0xffu);
    p[3] = (UINT8)((v >> 24) & 0xffu);
}

static void wrName(UINT8 *entry, const char *name)
{
    for (UINT32 i = 0; i < 8u; ++i) entry[i] = (UINT8)((i < 7u) ? name[i] : 0u);
}

/* ---- the layout of the board's command database ---- */

static const UINT32 kHeader = 144u;              /* DAGU_AUDIO_CMDDB_HEADER */
static const UINT32 kSlaveRecord = 8u;
static const UINT32 kEntryBytes = 24u;
static const UINT32 kDataArea = 0x200u;          /* data_offset of slave 0 */
static const UINT32 kLmxAux = 0x400u;            /* the second table's offset in the data area */

/* One slave record: {u16 id, u16 header_offset, u16 data_offset, u16 cnt, u16 version,
 * u16 reserved[3]}. */
static void putSlave(UINT8 *db, UINT32 index, UINT32 id, UINT32 headerOffset, UINT32 dataOffset,
                     UINT32 count)
{
    UINT8 *slave = db + kSlaveRecord + 16u * index;
    wr16(slave + 0u, id);
    wr16(slave + 2u, headerOffset);
    wr16(slave + 4u, dataOffset);
    wr16(slave + 6u, count);
    wr16(slave + 8u, 1u);
}

/* One 24-byte entry: {u8 name[8], u32 priority0, u32 priority1, u32 address, u16 aux_len,
 * u16 aux_offset}. */
static void putEntry(UINT8 *db, UINT32 headerOffset, UINT32 index, const char *name,
                     UINT32 address, UINT32 auxBytes, UINT32 auxOffset)
{
    UINT8 *entry = db + kHeader + headerOffset + kEntryBytes * index;
    wrName(entry, name);
    wr32(entry + 8u, index);
    wr32(entry + 12u, index + 1u);
    wr32(entry + 16u, address);
    wr16(entry + 20u, auxBytes);
    wr16(entry + 22u, auxOffset);
}

/* A level table at data_offset + auxOffset, as 16-bit little-endian levels. */
static void putLevels(UINT8 *db, UINT32 dataOffset, UINT32 auxOffset, const UINT16 *levels,
                      UINT32 count)
{
    UINT8 *at = db + kHeader + dataOffset + auxOffset;
    for (UINT32 i = 0; i < count; ++i) wr16(at + 2u * i, levels[i]);
}

/* Zeroes a stretch of the data area, so a test can write a shorter table than the previous one
 * left behind (the zero behind the last level is what ends a table). */
static void clearAux(UINT8 *db, UINT32 dataOffset, UINT32 auxOffset, UINT32 bytes)
{
    std::memset(db + kHeader + dataOffset + auxOffset, 0, bytes);
}

/* The header every valid image starts with. */
static void putHeader(UINT8 *db, UINT32 magic)
{
    wr32(db + 0u, 1u);       /* version */
    wr32(db + 4u, magic);    /* magic  */
    wr32(db + 136u, 0u);     /* checksum (recorded, not validated) */
    wr32(db + 140u, 0u);     /* reserved */
}

/* The two ARC level tables this test votes with: TURBO (384) sits at a different index in each,
 * which is the whole point of carrying an index instead of a level. */
static const UINT16 kLcxLevels[] = {0u, 32u, 64u, 96u, 128u, 192u, 256u, 384u};
static const UINT16 kLmxLevels[] = {0u, 48u, 96u, 192u, 288u, 384u};

static const UINT32 kLcxAddress = 0x00A0C040u;   /* synthetic: the parser only carries it */
static const UINT32 kLmxAddress = 0x00A0C0C0u;

/* Builds the happy-path image: one ARC slave with lcx.lvl and lmx.lvl, two full level tables. */
static void buildValidImage(UINT8 *db)
{
    std::memset(db, 0, kImageBytes);
    putHeader(db, DAGU_AUDIO_CMDDB_MAGIC);
    putSlave(db, 0u, 3u, 0u, kDataArea, 2u);
    putEntry(db, 0u, 0u, "lcx.lvl", kLcxAddress, sizeof(kLcxLevels), 0u);
    putEntry(db, 0u, 1u, "lmx.lvl", kLmxAddress, sizeof(kLmxLevels), kLmxAux);
    putLevels(db, kDataArea, 0u, kLcxLevels, (UINT32)ARRAY_SIZE(kLcxLevels));
    putLevels(db, kDataArea, kLmxAux, kLmxLevels, (UINT32)ARRAY_SIZE(kLmxLevels));
}

/* ---- the happy path: everything the RPMh proxy vote needs ---- */

static void testValidImage(void)
{
    SECTION("valid 144-byte header: lcx.lvl / lmx.lvl addresses, level tables, TURBO index");

    static UINT8 db[kImageBytes];
    buildValidImage(db);

    DaguAudioCmdDbInfo info;
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.headerOk);
    CHECK(info.magic == DAGU_AUDIO_CMDDB_MAGIC);
    CHECK(info.version == 1u);
    CHECK(info.slavesSeen == 1u);
    CHECK(info.entriesSeen == 2u);

    CHECK(info.lcxFound);
    CHECK(info.lmxFound);
    CHECK(info.lcx.address == kLcxAddress);
    CHECK(info.lmx.address == kLmxAddress);
    CHECK(info.lcx.slave == 3u);
    CHECK(info.lmx.slave == 3u);

    /* The tables are read as 16-bit levels, in index order, and the zero padding is not a level. */
    CHECK(info.lcx.levelCount == ARRAY_SIZE(kLcxLevels));
    CHECK(info.lmx.levelCount == ARRAY_SIZE(kLmxLevels));
    CHECK(info.lcx.levels[0] == 0u);
    CHECK(info.lcx.levels[7] == 384u);
    CHECK(info.lmx.levels[5] == 384u);

    /* TURBO is 384 and its index differs per resource: 7 for lcx, 5 for lmx. */
    CHECK(info.turboLevel == 384u);
    CHECK(info.turboLcx);
    CHECK(info.turboLmx);
    CHECK(info.turboLcxIndex == 7u);
    CHECK(info.turboLmxIndex == 5u);
    CHECK(info.turboLcxLevel == 384u);
    CHECK(info.turboLmxLevel == 384u);
    CHECK(info.turboExact);
    CHECK(info.ready);

    /* The aux table offsets are absolute in the image: they are what a console prints when a
     * table looks wrong. */
    CHECK(info.lcx.auxOffset == kHeader + kDataArea);
    CHECK(info.lmx.auxOffset == kHeader + kDataArea + kLmxAux);
}

/* ---- a database without a magic, or shorter than the header ---- */

static void testRejectedImages(void)
{
    SECTION("bad magic / truncated header");

    static UINT8 db[kImageBytes];
    buildValidImage(db);

    DaguAudioCmdDbInfo info;

    /* Wrong magic: the survey must not read a single entry. */
    putHeader(db, 0x0c4f4d5au); /* another SoC's / another layout's magic */
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbNoMagic);
    CHECK(!info.headerOk);
    CHECK(info.rc == DaguAudioCmdDbNoMagic);
    CHECK(!info.lcxFound && !info.lmxFound && !info.ready);

    /* Exactly the header with an empty slave list: legal, nothing to find. */
    buildValidImage(db);
    std::memset(db + kSlaveRecord, 0, 8u * 16u);
    CHECK(dagu_audio_cmddb_parse(db, kHeader, &info) == DaguAudioCmdDbOk);
    CHECK(info.headerOk);
    CHECK(info.slavesSeen == 0u);
    CHECK(!info.ready);

    /* Exactly the header but the slave claims entries: the table is outside, so it is corrupt
     * rather than an empty database. */
    buildValidImage(db);
    CHECK(dagu_audio_cmddb_parse(db, kHeader, &info) == DaguAudioCmdDbCorrupt);

    /* One byte short of the header is not a database. */
    CHECK(dagu_audio_cmddb_parse(db, kHeader - 1u, &info) == DaguAudioCmdDbNoMagic);
    /* Zero length, and a null buffer. */
    CHECK(dagu_audio_cmddb_parse(db, 0u, &info) == DaguAudioCmdDbNoMagic);
    CHECK(dagu_audio_cmddb_parse(nullptr, kImageBytes, &info) == DaguAudioCmdDbArgument);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, nullptr) == DaguAudioCmdDbArgument);
}

/* ---- an entry table or an aux table that leaves the image ---- */

static void testCorruptImages(void)
{
    SECTION("entry table / aux data outside the image, or a zero RPMh address");

    static UINT8 db[kImageBytes];
    DaguAudioCmdDbInfo info;

    /* The entry count runs past the end of the buffer. */
    buildValidImage(db);
    putSlave(db, 0u, 3u, 0u, kDataArea, 0x400u); /* 1024 * 24 bytes from byte 144 */
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbCorrupt);
    CHECK(info.headerOk); /* the header itself was fine; the table is not */

    /* The header offset itself is far outside. */
    buildValidImage(db);
    putSlave(db, 0u, 3u, 0xfff0u, kDataArea, 1u);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbCorrupt);

    /* The level table runs past the end of the buffer. */
    buildValidImage(db);
    putEntry(db, 0u, 0u, "lcx.lvl", kLcxAddress, 0x40u, 0xf000u);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbCorrupt);

    /* An entry with address 0 is not a resource: nothing to vote on. */
    buildValidImage(db);
    putEntry(db, 0u, 0u, "lcx.lvl", 0u, sizeof(kLcxLevels), 0u);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbCorrupt);
}

/* ---- slave and entry selection rules ---- */

static void testSelection(void)
{
    SECTION("slave walk ends at id 0; names are 8 bytes NUL padded; partial images");

    static UINT8 db[kImageBytes];
    DaguAudioCmdDbInfo info;

    /* A zero slave id ends the walk, so entries behind it are never reached. */
    buildValidImage(db);
    putSlave(db, 0u, 0u, 0u, kDataArea, 2u);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.slavesSeen == 0u);
    CHECK(!info.lcxFound && !info.lmxFound && !info.ready);

    /* Only lcx.lvl: parsed, but the vote needs both rails. */
    buildValidImage(db);
    putEntry(db, 0u, 1u, "xxx.lvl", kLmxAddress, sizeof(kLmxLevels), kLmxAux);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.lcxFound);
    CHECK(!info.lmxFound);
    CHECK(!info.ready);

    /* A name with a non-NUL trailing byte is a different resource ("lcx.lvlX"). */
    buildValidImage(db);
    wrName(db + kHeader, "lcx.lvl");
    db[kHeader + 7u] = 'X';
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(!info.lcxFound);
    CHECK(info.lmxFound);
    CHECK(!info.ready);

    /* The resources live in slave 1; with slave 0 present and non-empty the walk reaches them.
     * slave 1 header_offset 0x100 and data_offset 0x800 are relative to byte 144. */
    std::memset(db, 0, kImageBytes);
    putHeader(db, DAGU_AUDIO_CMDDB_MAGIC);
    putSlave(db, 0u, 1u, 0u, 0u, 0u);          /* an empty slave: legal, skipped */
    putSlave(db, 1u, 3u, 0x100u, 0x800u, 2u);
    putEntry(db, 0x100u, 0u, "lcx.lvl", kLcxAddress, sizeof(kLcxLevels), 0u);
    putEntry(db, 0x100u, 1u, "lmx.lvl", kLmxAddress, sizeof(kLmxLevels), kLmxAux);
    putLevels(db, 0x800u, 0u, kLcxLevels, (UINT32)ARRAY_SIZE(kLcxLevels));
    putLevels(db, 0x800u, kLmxAux, kLmxLevels, (UINT32)ARRAY_SIZE(kLmxLevels));
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.slavesSeen == 2u);
    CHECK(info.lcx.address == kLcxAddress);
    CHECK(info.lmx.address == kLmxAddress);
    CHECK(info.turboLcxIndex == 7u);
    CHECK(info.turboLmxIndex == 5u);
    CHECK(info.ready);
}

/* ---- the zero-padded table and a full 16-entry table ---- */

static void testLevelTables(void)
{
    SECTION("zero-padded level table, a full 16-entry table, and the level-to-index rule");

    static UINT8 db[kImageBytes];
    DaguAudioCmdDbInfo info;

    /* aux_len says 16 entries but only 5 are real: the first zero behind entry 0 ends the list
     * (entry 0 itself may be 0 - the RET level - which is why the rule looks past it). */
    static const UINT16 kFew[] = {0u, 192u, 256u, 320u, 384u};
    buildValidImage(db);
    clearAux(db, kDataArea, 0u, 16u * 2u);
    putEntry(db, 0u, 0u, "lcx.lvl", kLcxAddress, 16u * 2u, 0u);
    putLevels(db, kDataArea, 0u, kFew, (UINT32)ARRAY_SIZE(kFew));
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.lcx.levelCount == 5u);
    CHECK(info.turboLcxIndex == 4u);
    CHECK(info.turboLcxLevel == 384u);

    /* A table with no 384 at all: the vote still has a legal index (the highest corner), and
     * turboExact says the level there is not the TURBO corner. rpmh_regulator_level_index has the
     * same behaviour, which is why the index and not the level is what a request carries. */
    static const UINT16 kNoTurbo[] = {0u, 100u, 200u, 300u};
    buildValidImage(db);
    putEntry(db, 0u, 0u, "lcx.lvl", kLcxAddress, sizeof(kNoTurbo), 0u);
    putLevels(db, kDataArea, 0u, kNoTurbo, (UINT32)ARRAY_SIZE(kNoTurbo));
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.turboLcx);
    CHECK(info.turboLcxIndex == 3u);
    CHECK(info.turboLcxLevel == 300u);
    CHECK(!info.turboExact);
    CHECK(info.ready); /* the vote is possible: index 3 is the highest corner */

    /* A full 16-entry table must not run past the resource's array. */
    static const UINT16 kFull[16] = {0u,   16u,  32u,  48u,  64u,  80u,  96u,  112u,
                                     128u, 144u, 160u, 176u, 192u, 256u, 320u, 384u};
    buildValidImage(db);
    putEntry(db, 0u, 0u, "lcx.lvl", kLcxAddress, sizeof(kFull), 0u);
    putLevels(db, kDataArea, 0u, kFull, 16u);
    CHECK(dagu_audio_cmddb_parse(db, kImageBytes, &info) == DaguAudioCmdDbOk);
    CHECK(info.lcx.levelCount == 16u);
    CHECK(info.turboLcxIndex == 15u);
    CHECK(info.turboLcxLevel == 384u);

    /* The index rule itself: 0 turns the vote off, a level between two corners takes the corner
     * that covers it, and a level above the table takes the last index. */
    DaguAudioCmdDbResource res;
    std::memset(&res, 0, sizeof(res));
    UINT32 index = 0xFFFFFFFFu;
    CHECK(dagu_audio_cmddb_level_index(&res, 384u, &index) == DaguAudioCmdDbNoLevels);
    CHECK(dagu_audio_cmddb_level_index(nullptr, 384u, &index) == DaguAudioCmdDbArgument);
    CHECK(dagu_audio_cmddb_level_index(&res, 384u, nullptr) == DaguAudioCmdDbArgument);

    res.levelCount = ARRAY_SIZE(kLcxLevels);
    for (UINT32 i = 0; i < res.levelCount; ++i) res.levels[i] = kLcxLevels[i];
    CHECK(dagu_audio_cmddb_level_index(&res, 0u, &index) == DaguAudioCmdDbOk);
    CHECK(index == 0u);
    CHECK(dagu_audio_cmddb_level_index(&res, 1u, &index) == DaguAudioCmdDbOk);
    CHECK(index == 1u);   /* 32 covers 1 */
    CHECK(dagu_audio_cmddb_level_index(&res, 33u, &index) == DaguAudioCmdDbOk);
    CHECK(index == 2u);
    CHECK(dagu_audio_cmddb_level_index(&res, 192u, &index) == DaguAudioCmdDbOk);
    CHECK(index == 5u);   /* exactly a corner keeps that corner */
    CHECK(dagu_audio_cmddb_level_index(&res, 384u, &index) == DaguAudioCmdDbOk);
    CHECK(index == 7u);
    CHECK(dagu_audio_cmddb_level_index(&res, 100000u, &index) == DaguAudioCmdDbOk);
    CHECK(index == 7u);   /* above the table: the highest corner */
}

int main(void)
{
    SECTION("dagu audio cmd-db parser (SM8250 144-byte header, 24-byte entries)");
    testValidImage();
    testRejectedImages();
    testCorruptImages();
    testSelection();
    testLevelTables();

    std::printf("== %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::printf("== audio cmd-db test FAIL\n");
        return 1;
    }
    std::printf("== audio cmd-db test PASS\n");
    return 0;
}
