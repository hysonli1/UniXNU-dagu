/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit suite for core/DaguTrustCacheCore.h (package/core/SysHook/tests).
 *
 * Covers the pure half of the dynamic TrustCache feature:
 *   - strict 40-hex cdhash parsing/formatting;
 *   - TSV line + multi-line parsing (optional type column, CRLF, blanks);
 *   - rejection of static/engineering/legacy/DTRS types (0x00..0x03) and out-of-range fields;
 *   - TrustCacheModule2_t byte layout (packed 24 B header, 24 B entries, hashType=2, pad=0),
 *     128-entry cap, deterministic UUID and strictly ascending cdhash order;
 *   - dedup / idempotent add / group delete / slot reuse;
 *   - TSV list/status/query formatting;
 *   - linked-list push/unlink prev/next fixes (same template the kernel shell uses).
 *
 * -Wall -Wextra -Werror under ASan+UBSan; no kernel headers, no XNU types beyond types.h.
 */
#include <stdio.h>
#include <string.h>

#include "core/DaguTrustCacheCore.h"

namespace {

UINT32 gChecks = 0u;
UINT32 gFailures = 0u;

VOID Check(BOOL cond, const CHAR8 *msg)
{
    ++gChecks;
    if (cond == FALSE) {
        ++gFailures;
        printf("  FAIL: %s\n", msg);
    }
}

VOID CheckU(UINTN got, UINTN want, const CHAR8 *msg)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        printf("  FAIL: %s (got=%lu want=%lu)\n", msg, (unsigned long)got, (unsigned long)want);
    }
}

VOID CheckI(INT32 got, INT32 want, const CHAR8 *msg)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        printf("  FAIL: %s (got=%d want=%d)\n", msg, (int)got, (int)want);
    }
}

VOID CheckStr(const CHAR8 *got, const CHAR8 *want, const CHAR8 *msg)
{
    ++gChecks;
    if (got == nullptr || want == nullptr || strcmp(got, want) != 0) {
        ++gFailures;
        printf("  FAIL: %s (got=%s want=%s)\n", msg, got ? got : "<null>", want ? want : "<null>");
    }
}

VOID MakeSpec(DaguTcEntrySpec *s, UINT8 a, UINT8 b, UINT8 cat, UINT8 flags, UINT8 type)
{
    DaguTcZero(s, sizeof(*s));
    s->cdhash[0] = a;
    s->cdhash[19] = b;
    s->category = cat;
    s->flags = flags;
    s->type = type;
}

/* ------------------------------------------------------------------ parsing ---- */

VOID TestCdhashParsing(VOID)
{
    static const CHAR8 kHex[] = "00112233445566778899aabbccddeeff00112233";
    UINT8 out[20];
    CheckI(DaguTcParseCdhash(kHex, 40u, out), DAGU_TC_OK, "40-hex lower parses");
    CheckU(out[0], 0x00u, "cdhash byte0");
    CheckU(out[1], 0x11u, "cdhash byte1");
    CheckU(out[10], 0xaa, "cdhash byte10");
    CheckU(out[19], 0x33u, "cdhash byte19");

    static const CHAR8 kUpper[] = "00112233445566778899AABBCCDDEEFF00112233";
    UINT8 out2[20];
    CheckI(DaguTcParseCdhash(kUpper, 40u, out2), DAGU_TC_OK, "40-hex upper parses");
    Check(memcmp(out, out2, 20u) == 0 ? TRUE : FALSE, "upper/lower hex produce same bytes");

    CheckI(DaguTcParseCdhash(kHex, 39u, out), DAGU_TC_ERR_HEX, "39 chars rejected");
    CheckI(DaguTcParseCdhash(kHex, 41u, out), DAGU_TC_ERR_HEX, "41 chars rejected");
    static const CHAR8 kBad[] = "00112233445566778899aabbccddeeff0011223g";
    CheckI(DaguTcParseCdhash(kBad, 40u, out), DAGU_TC_ERR_HEX, "non-hex char rejected");
    CheckI(DaguTcParseCdhash(nullptr, 40u, out), DAGU_TC_ERR_FORMAT, "NULL hex rejected");

    CHAR8 formatted[41];
    CheckU(DaguTcFormatCdhash(out, formatted), 40u, "format returns 40 chars");
    CheckStr(formatted, kHex, "format emits lowercase 40 hex");
    CheckI(DaguTcParseCdhash(formatted, 40u, out2), DAGU_TC_OK, "formatted cdhash round-trips");
}

VOID TestLineParsing(VOID)
{
    static const CHAR8 kHex[] = "00112233445566778899aabbccddeeff00112233";
    CHAR8 line[160];
    DaguTcEntrySpec spec;

    /* 3 columns: type defaults to 0x10 (kTCTypeGlobalDiskImage). */
    snprintf(line, sizeof(line), "%s\t0\t0", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_OK, "3-column line parses");
    CheckU(spec.type, 0x10u, "3-column default type is 0x10");
    CheckU(spec.category, 0u, "category 0");
    CheckU(spec.flags, 0u, "flags 0");

    /* 4th column: hex / decimal loadable types, plus 0/255 boundary fields. */
    snprintf(line, sizeof(line), "%s\t255\t255\t0x06", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_OK, "hex type 0x06 parses");
    CheckU(spec.type, 0x06u, "type 0x06");
    CheckU(spec.category, 255u, "category 255");
    CheckU(spec.flags, 255u, "flags 255");

    snprintf(line, sizeof(line), "%s\t7\t9\t16", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_OK, "decimal type 16 parses");
    CheckU(spec.type, 0x10u, "decimal 16 -> 0x10");
    CheckU(spec.category, 7u, "category 7");
    CheckU(spec.flags, 9u, "flags 9");

    snprintf(line, sizeof(line), "%s\t7\t9\t6", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_OK, "decimal type 6 parses");
    CheckU(spec.type, 0x06u, "decimal 6 -> 0x06");

    /* CRLF tolerance. */
    snprintf(line, sizeof(line), "%s\t1\t2\t0x04\r", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_OK, "trailing CR accepted");
    CheckU(spec.type, 0x04u, "type 0x04");

    /* Forbidden static / engineering / legacy / DTRS types. */
    static const CHAR8 *const kForbidden[] = { "0x00", "0x01", "0x02", "0x03", "0", "1", "2", "3" };
    for (UINTN i = 0u; i < sizeof(kForbidden) / sizeof(kForbidden[0]); ++i) {
        snprintf(line, sizeof(line), "%s\t0\t0\t%s", kHex, kForbidden[i]);
        CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_TYPE,
               "static/engineering/legacy/DTRS type rejected");
    }
    /* Unknown / out-of-range types. */
    static const CHAR8 *const kBadTypes[] = { "0x18", "0xff", "0x100", "256", "0x1g", "-4" };
    for (UINTN i = 0u; i < sizeof(kBadTypes) / sizeof(kBadTypes[0]); ++i) {
        snprintf(line, sizeof(line), "%s\t0\t0\t%s", kHex, kBadTypes[i]);
        Check(DaguTcParseLine(line, strlen(line), &spec) != DAGU_TC_OK,
              "out-of-range/invalid type rejected");
    }

    /* Range / format failures. */
    snprintf(line, sizeof(line), "%s\t256\t0", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_RANGE, "category 256 rejected");
    snprintf(line, sizeof(line), "%s\t0\t256", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_RANGE, "flags 256 rejected");
    snprintf(line, sizeof(line), "%s\t-1\t0", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_FORMAT, "negative category rejected");
    snprintf(line, sizeof(line), "%s\t0", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_FORMAT, "2-column line rejected");
    snprintf(line, sizeof(line), "%s\t0\t0\t0x10\textra", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_FORMAT, "5-column line rejected");
    snprintf(line, sizeof(line), "%s\t0\t0\t", kHex);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_FORMAT, "empty type column rejected");
    static const CHAR8 kHex39[] = "00112233445566778899aabbccddeeff0011223";
    snprintf(line, sizeof(line), "%s\t0\t0", kHex39);
    CheckI(DaguTcParseLine(line, strlen(line), &spec), DAGU_TC_ERR_HEX, "short cdhash column rejected");
    CheckI(DaguTcParseLine("", 0u, &spec), DAGU_TC_ERR_EMPTY, "empty line rejected");
}

VOID TestMultiLineParsing(VOID)
{
    static const CHAR8 kHexA[] = "0000000000000000000000000000000000000001";
    static const CHAR8 kHexB[] = "0000000000000000000000000000000000000002";
    static const CHAR8 kHexC[] = "0000000000000000000000000000000000000003";
    CHAR8 text[1024];
    snprintf(text, sizeof(text),
             "%s\t1\t2\n\n%s\t3\t4\t0x06\r\n%s\t5\t6\t16\n", kHexA, kHexB, kHexC);
    DaguTcEntrySpec specs[8];
    UINTN count = 99u;
    CheckI(DaguTcParseInput(text, strlen(text), specs, 8u, &count), DAGU_TC_OK,
           "multi-line with blank/CRLF parses");
    CheckU(count, 3u, "three entries parsed");
    CheckU(specs[0].category, 1u, "line1 category");
    CheckU(specs[0].type, 0x10u, "line1 default type");
    CheckU(specs[1].category, 3u, "line2 category");
    CheckU(specs[1].type, 0x06u, "line2 type 0x06");
    CheckU(specs[2].category, 5u, "line3 category");
    CheckU(specs[2].type, 0x10u, "line3 type 16");

    /* One bad line aborts the batch; outCount reports lines parsed so far. */
    snprintf(text, sizeof(text), "%s\t1\t2\n%s\t3\t4\t0x00\n", kHexA, kHexB);
    CheckI(DaguTcParseInput(text, strlen(text), specs, 8u, &count), DAGU_TC_ERR_TYPE,
           "forbidden type in batch fails whole parse");
    CheckU(count, 1u, "outCount reports parsed lines before failure");

    /* Empty / whitespace-only input. */
    CheckI(DaguTcParseInput("", 0u, specs, 8u, &count), DAGU_TC_ERR_EMPTY, "empty input rejected");
    static const CHAR8 kBlank[] = "\n\n\r\n";
    CheckI(DaguTcParseInput(kBlank, strlen(kBlank), specs, 8u, &count), DAGU_TC_ERR_EMPTY,
           "blank-only input rejected");

    /* 129 valid lines > cap(128) -> FULL. */
    CHAR8 big[129u * 64u];
    DaguTcEntrySpec bigSpecs[DAGU_TC_MAX_ENTRIES];
    UINTN pos = 0u;
    for (UINTN i = 0u; i < 129u; ++i) {
        pos += (UINTN)snprintf(big + pos, sizeof(big) - pos, "%s\t0\t0\n", kHexA);
    }
    CheckI(DaguTcParseInput(big, pos, bigSpecs, DAGU_TC_MAX_ENTRIES, &count), DAGU_TC_ERR_FULL,
           "129 lines exceed cap 128");
    CheckI(DaguTcParseInput(big, pos, bigSpecs, DAGU_TC_MAX_ENTRIES - 1u, &count),
           DAGU_TC_ERR_FULL, "129 lines exceed smaller cap");
}

/* ------------------------------------------------------------------ module ---- */

VOID MakeCdhashProbe(UINT8 out[20], UINT8 a)
{
    DaguTcZero(out, 20u);
    out[0] = a;
    out[19] = 0x10u;
}

VOID TestModuleLayoutAndTable(VOID)
{
    DaguTcTable table;
    DaguTcAddPlan plan;
    DaguTcEntrySpec in[3];
    DaguTcTableReset(&table);
    CheckU(table.active, 0u, "reset active=0");
    CheckU(table.used, 0u, "reset used=0");
    CheckU(table.nextGroup, 1u, "reset nextGroup=1");

    /* Insert unsorted (a=3,1,2) to prove ascending sort in the module. */
    MakeSpec(&in[0], 3u, 0x10u, 30u, 3u, 0x10u);
    MakeSpec(&in[1], 1u, 0x10u, 10u, 1u, 0x10u);
    MakeSpec(&in[2], 2u, 0x10u, 20u, 2u, 0x10u);
    CheckI(DaguTcPlanAdd(&table, in, 3u, &plan), DAGU_TC_OK, "plan add unsorted batch");
    CheckU(plan.count, 3u, "plan keeps 3 unique entries");
    CheckU(plan.group, 1u, "first plan group is 1");
    CheckU(plan.entries[0].cdhash[0], 1u, "plan sorted entry0");
    CheckU(plan.entries[1].cdhash[0], 2u, "plan sorted entry1");
    CheckU(plan.entries[2].cdhash[0], 3u, "plan sorted entry2");

    UINT8 module[256];
    const UINTN wantBytes = DAGU_TC_HEADER_BYTES + 3u * DAGU_TC_ENTRY_BYTES;
    CheckU(DaguTcBuildModule(&plan, module, 10u), 0u, "module build rejects small buffer");
    CheckU(DaguTcBuildModule(&plan, module, sizeof(module)), wantBytes, "module build size");
    CheckU(module[0], 2u, "module version=2");
    CheckU(module[1], 0u, "version byte1 zero");
    CheckU(module[20], 3u, "numEntries low byte=3");
    CheckU(module[21], 0u, "numEntries byte1 zero");
    CheckU(module[22], 0u, "numEntries byte2 zero");
    CheckU(module[23], 0u, "numEntries byte3 zero");

    /* Deterministic, non-zero UUID; repeated builds are byte-identical. */
    BOOL uuidNonZero = FALSE;
    for (UINTN i = 4u; i < 20u; ++i) {
        if (module[i] != 0u) {
            uuidNonZero = TRUE;
            break;
        }
    }
    Check(uuidNonZero, "module uuid is non-zero");
    UINT8 module2[256];
    CheckU(DaguTcBuildModule(&plan, module2, sizeof(module2)), wantBytes, "second build");
    Check(memcmp(module, module2, wantBytes) == 0 ? TRUE : FALSE,
          "module build is deterministic byte-for-byte");

    /* Entry layout: sorted cdhash, hashType=2, flags, category, pad=0. */
    for (UINTN i = 0u; i < 3u; ++i) {
        const UINT8 *e = module + DAGU_TC_HEADER_BYTES + i * DAGU_TC_ENTRY_BYTES;
        CheckU(e[0], (UINT8)(i + 1u), "module entry sorted cdhash[0]");
        CheckU(e[19], 0x10u, "module entry cdhash[19]");
        CheckU(e[20], 2u, "entry hashType=2 (SHA256)");
        CheckU(e[21], (UINT8)(i + 1u), "entry flags");
        CheckU(e[22], (UINT8)((i + 1u) * 10u), "entry constraintCategory");
        CheckU(e[23], 0u, "entry reserved0=0");
    }
    UINT8 probe[20];
    MakeCdhashProbe(probe, 2u);
    Check(DaguTcModuleContains(module, wantBytes, probe), "module_contains finds entry 2");
    MakeCdhashProbe(probe, 9u);
    Check(DaguTcModuleContains(module, wantBytes, probe) == FALSE, "module_contains rejects absent");
    Check(DaguTcModuleContains(module, 10u, probe) == FALSE, "module_contains rejects short buffer");

    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "commit batch");
    CheckU(table.active, 3u, "commit active=3");
    CheckU(table.used, 3u, "commit used=3");
    CheckU(table.nextGroup, 2u, "commit advances nextGroup");

    /* Idempotent duplicate batch: plan succeeds with count 0. */
    CheckI(DaguTcPlanAdd(&table, in, 3u, &plan), DAGU_TC_OK, "duplicate batch plans OK");
    CheckU(plan.count, 0u, "duplicate batch adds nothing");
    CheckU(plan.duplicates, 3u, "duplicate batch counts 3 skipped");
    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "commit empty plan is no-op");
    CheckU(table.active, 3u, "duplicate add leaves active=3");

    /* Batch with one existing + one new keeps only the new entry. */
    DaguTcEntrySpec mixed[2];
    MakeSpec(&mixed[0], 2u, 0x10u, 0u, 0u, 0x10u);
    MakeSpec(&mixed[1], 4u, 0x10u, 40u, 4u, 0x10u);
    CheckI(DaguTcPlanAdd(&table, mixed, 2u, &plan), DAGU_TC_OK, "partial duplicate plans OK");
    CheckU(plan.count, 1u, "partial duplicate adds only new");
    CheckU(plan.duplicates, 1u, "partial duplicate skips one");
    CheckU(plan.entries[0].cdhash[0], 4u, "new entry is the one kept");
    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "commit partial batch");
    CheckU(table.active, 4u, "active=4 after partial add");
    CheckU(table.used, 4u, "used=4 after partial add");
    CheckU(table.nextGroup, 3u, "nextGroup=3 after second batch");

    /* Within-batch duplicate dedup. */
    DaguTcEntrySpec twice[2];
    MakeSpec(&twice[0], 5u, 0x10u, 0u, 0u, 0x10u);
    MakeSpec(&twice[1], 5u, 0x10u, 9u, 9u, 0x10u);
    CheckI(DaguTcPlanAdd(&table, twice, 2u, &plan), DAGU_TC_OK, "within-batch dup plans OK");
    CheckU(plan.count, 1u, "within-batch dup collapses to one");
    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "commit within-batch dup");

    /* Mixed types in one batch and forbidden type are rejected. */
    DaguTcEntrySpec mixedType[2];
    MakeSpec(&mixedType[0], 6u, 0x10u, 0u, 0u, 0x10u);
    MakeSpec(&mixedType[1], 7u, 0x10u, 0u, 0u, 0x06u);
    CheckI(DaguTcPlanAdd(&table, mixedType, 2u, &plan), DAGU_TC_ERR_TYPE, "mixed types rejected");
    DaguTcEntrySpec badType;
    MakeSpec(&badType, 8u, 0x10u, 0u, 0u, 0x01u);
    CheckI(DaguTcPlanAdd(&table, &badType, 1u, &plan), DAGU_TC_ERR_TYPE, "forbidden type rejected");
    DaguTcEntrySpec emptyBatch;
    DaguTcZero(&emptyBatch, sizeof(emptyBatch));
    CheckI(DaguTcPlanAdd(&table, &emptyBatch, 0u, &plan), DAGU_TC_ERR_EMPTY, "empty batch rejected");
}

VOID TestDeleteAndSlotReuse(VOID)
{
    DaguTcTable table;
    DaguTcAddPlan plan;
    DaguTcTableReset(&table);
    DaguTcEntrySpec in[3];
    MakeSpec(&in[0], 1u, 0x20u, 1u, 0u, 0x10u);
    MakeSpec(&in[1], 2u, 0x20u, 2u, 0u, 0x10u);
    MakeSpec(&in[2], 3u, 0x20u, 3u, 0u, 0x10u);
    CheckI(DaguTcPlanAdd(&table, in, 3u, &plan), DAGU_TC_OK, "plan 3");
    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "commit 3");

    UINT32 group = 0u;
    CheckI(DaguTcFindActive(&table, in[1].cdhash, &group), DAGU_TC_OK, "find active entry");
    CheckU(group, 1u, "found group=1");

    CHAR8 list[512];
    UINTN listLen = DaguTcFormatList(&table, list, sizeof(list));
    CheckU(listLen, 3u * (40u + 1u + 1u + 1u + 1u + 1u + 4u + 1u), "list length for 3 entries");
    Check(strstr(list, "\t2\t0\t0x10\n") != nullptr ? TRUE : FALSE, "list contains TSV row");
    CHAR8 status[64];
    DaguTcFormatStatus(&table, status, sizeof(status));
    CheckStr(status, "ok entries=3 used=3\n", "status formatting");

    /* Delete the whole group (one TrustCache_t node may carry all 3 entries). */
    CheckU(DaguTcMarkGroupDeleted(&table, group), 3u, "mark group deleted marks 3");
    CheckU(table.active, 0u, "active=0 after delete");
    CheckU(table.used, 3u, "used stays 3 after delete (records kept)");
    CheckI(DaguTcFindActive(&table, in[1].cdhash, &group), DAGU_TC_ERR_NOT_FOUND,
           "deleted entry no longer active");
    CheckU(DaguTcFormatList(&table, list, sizeof(list)), 0u, "list empty after delete");
    CheckStr(list, "", "list is empty string after delete");

    /* Re-add the same cdhash reuses its DELETED slot, without consuming extra capacity. */
    DaguTcEntrySpec readd;
    MakeSpec(&readd, 2u, 0x20u, 7u, 8u, 0x06u);
    CheckI(DaguTcPlanAdd(&table, &readd, 1u, &plan), DAGU_TC_OK, "re-add plans OK");
    CheckU(plan.count, 1u, "re-add adds one");
    CheckU(plan.group, 2u, "re-add gets next group");
    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "re-add commits");
    CheckU(table.active, 1u, "active=1 after re-add");
    CheckU(table.used, 3u, "used remains 3 after slot reuse");
    UINT32 group2 = 0u;
    CheckI(DaguTcFindActive(&table, readd.cdhash, &group2), DAGU_TC_OK, "re-added entry active");
    CheckU(group2, 2u, "re-added entry group=2");
    listLen = DaguTcFormatList(&table, list, sizeof(list));
    Check(listLen > 0u, "list non-empty after re-add");
    Check(strstr(list, "\t7\t8\t0x06\n") != nullptr ? TRUE : FALSE,
          "re-added entry reported with type 0x06");
}

VOID TestCap128(VOID)
{
    DaguTcTable table;
    DaguTcAddPlan plan;
    DaguTcEntrySpec specs[DAGU_TC_MAX_ENTRIES];
    DaguTcTableReset(&table);
    for (UINTN i = 0u; i < (UINTN)DAGU_TC_MAX_ENTRIES; ++i) {
        DaguTcZero(&specs[i], sizeof(specs[i]));
        specs[i].cdhash[0] = (UINT8)(i >> 8);
        specs[i].cdhash[1] = (UINT8)(i & 0xFFu);
        specs[i].cdhash[19] = 0x5Au;
        specs[i].category = (UINT8)(i & 0x7Fu);
        specs[i].flags = 0u;
        specs[i].type = 0x10u;
    }
    CheckI(DaguTcPlanAdd(&table, specs, DAGU_TC_MAX_ENTRIES, &plan), DAGU_TC_OK,
           "plan exactly 128 entries");
    CheckU(plan.count, 128u, "plan count 128");
    CheckU(DaguTcBuildModule(&plan, nullptr, 0u), 0u, "NULL module buffer rejected");

    UINT8 module[DAGU_TC_HEADER_BYTES + DAGU_TC_ENTRY_BYTES * 128u];
    CheckU(DaguTcBuildModule(&plan, module, sizeof(module)),
           DAGU_TC_HEADER_BYTES + DAGU_TC_ENTRY_BYTES * 128u, "128-entry module size");
    CheckU(module[20], 128u, "numEntries low byte 128");
    CheckU(module[21], 0u, "numEntries high byte 0");
    CheckI(DaguTcCommitAdd(&table, &plan), DAGU_TC_OK, "commit 128 entries");
    CheckU(table.active, 128u, "active=128");
    CheckU(table.used, 128u, "used=128");

    /* 129th distinct entry rejected by plan (batch and single). */
    DaguTcEntrySpec extra;
    MakeSpec(&extra, 0xFEu, 0xFFu, 0u, 0u, 0x10u);
    CheckI(DaguTcPlanAdd(&table, &extra, 1u, &plan), DAGU_TC_ERR_FULL, "129th entry rejected");
    DaguTcEntrySpec batch129[129];
    DaguTcZero(batch129, sizeof(batch129));
    for (UINTN i = 0u; i < 129u; ++i) {
        MakeSpec(&batch129[i], (UINT8)(i & 0xFFu), (UINT8)(i >> 8), 0u, 0u, 0x10u);
    }
    CheckI(DaguTcPlanAdd(&table, batch129, 129u, &plan), DAGU_TC_ERR_FULL,
           "129-entry batch rejected");
}

VOID TestFormatters(VOID)
{
    CHAR8 out[128];
    CheckU(DaguTcFormatQuery(out, sizeof(out), FALSE, 0u, 0u, 0u, 0u), 6u, "miss length");
    CheckStr(out, "hit=0\n", "miss format");
    CheckU(DaguTcFormatQuery(out, sizeof(out), TRUE, 0x10u, 0x05u, 2u, 7u), 49u, "hit length");
    CheckStr(out, "hit=1 type=0x10 flags=0x05 hashType=2 category=7\n", "hit format");
    CheckU(DaguTcFormatQuery(out, 8u, TRUE, 0x10u, 0x05u, 2u, 7u), 0u, "small buffer rejected");
    CheckStr(out, "", "small buffer leaves empty string");

    DaguTcTable table;
    DaguTcTableReset(&table);
    CheckU(DaguTcFormatStatus(&table, out, sizeof(out)), 20u, "status zero length");
    CheckStr(out, "ok entries=0 used=0\n", "status zero format");
    CheckU(DaguTcFormatList(&table, out, sizeof(out)), 0u, "empty list length 0");
    CheckStr(out, "", "empty list format");
    CheckU(DaguTcFormatList(&table, out, 2u), 0u, "list small buffer returns 0 for empty");
}

/* ------------------------------------------------------------------ chain ---- */

struct FakeNode {
    FakeNode *next;
    FakeNode *prev;
    UINT32 id;
};

VOID TestChainPushUnlink(VOID)
{
    FakeNode a, b, c;
    DaguTcZero(&a, sizeof(a));
    DaguTcZero(&b, sizeof(b));
    DaguTcZero(&c, sizeof(c));
    a.id = 1u; b.id = 2u; c.id = 3u;
    FakeNode *head = nullptr;

    DaguTcChainPush(&head, &a);
    Check(head == &a ? TRUE : FALSE, "push first sets head");
    Check(a.prev == nullptr ? TRUE : FALSE, "first prev null");
    Check(a.next == nullptr ? TRUE : FALSE, "first next null");
    DaguTcChainPush(&head, &b);
    Check(head == &b ? TRUE : FALSE, "push second moves head");
    Check(b.next == &a ? TRUE : FALSE, "second next points old head");
    Check(a.prev == &b ? TRUE : FALSE, "old head prev fixed to new node");
    DaguTcChainPush(&head, &c);
    Check(head == &c ? TRUE : FALSE, "push third moves head");
    Check(c.next == &b ? TRUE : FALSE, "third next is second");
    Check(b.prev == &c ? TRUE : FALSE, "second prev is third");
    Check(b.next == &a ? TRUE : FALSE, "second next is first");
    Check(a.prev == &b ? TRUE : FALSE, "first prev is second");

    /* Unlink middle. */
    Check(DaguTcChainUnlink(&head, &b), "unlink middle returns true");
    Check(head == &c ? TRUE : FALSE, "head unchanged after middle unlink");
    Check(c.next == &a ? TRUE : FALSE, "prev node next skips unlinked");
    Check(a.prev == &c ? TRUE : FALSE, "next node prev skips unlinked");
    Check(b.next == nullptr && b.prev == nullptr ? TRUE : FALSE, "unlinked middle cleared");

    /* Unlink head. */
    Check(DaguTcChainUnlink(&head, &c), "unlink head returns true");
    Check(head == &a ? TRUE : FALSE, "head becomes next");
    Check(a.prev == nullptr ? TRUE : FALSE, "new head prev cleared");
    Check(c.next == nullptr && c.prev == nullptr ? TRUE : FALSE, "unlinked head cleared");

    /* Unlink tail / last node. */
    Check(DaguTcChainUnlink(&head, &a), "unlink last returns true");
    Check(head == nullptr ? TRUE : FALSE, "head null after last unlink");
    Check(DaguTcChainUnlink(&head, &a) == FALSE ? TRUE : FALSE,
          "unlinking node not in list returns false");

    /* Node with prev==null that is not head is rejected without corrupting head. */
    DaguTcChainPush(&head, &a);
    Check(DaguTcChainUnlink(&head, &c) == FALSE ? TRUE : FALSE,
          "unlink non-member with null prev returns false");
    Check(head == &a ? TRUE : FALSE, "head uncorrupted after rejected unlink");
    Check(c.next == nullptr && c.prev == nullptr ? TRUE : FALSE, "non-member untouched");
    DaguTcChainPush(&head, &b);
    Check(head == &b && b.next == &a && a.prev == &b ? TRUE : FALSE, "push after unlink works");
    FakeNode **nullHead = nullptr;
    FakeNode *nullNode = nullptr;
    Check(DaguTcChainUnlink(nullHead, &a) == FALSE ? TRUE : FALSE, "null head handled");
    Check(DaguTcChainUnlink(&head, nullNode) == FALSE ? TRUE : FALSE, "null node handled");
}

} /* namespace */

int main(void)
{
    TestCdhashParsing();
    TestLineParsing();
    TestMultiLineParsing();
    TestModuleLayoutAndTable();
    TestDeleteAndSlotReuse();
    TestCap128();
    TestFormatters();
    TestChainPushUnlink();

    if (gFailures != 0u) {
        printf("test_trust_cache: FAILED (%u failure(s) in %u checks)\n",
               (unsigned)gFailures, (unsigned)gChecks);
        return 1;
    }
    printf("test_trust_cache: PASS (%u checks)\n", (unsigned)gChecks);
    return 0;
}
