/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the portable Qualcomm IPC layer (package/soc/Qcom/ipc): SMEM, SMP2P, GLINK and
 * the QMP mailbox. No IOKit, no hardware, no globals in the units under test.
 *
 *   1. SMEM   - the "$TOC" table, the shared partition header, the uncached item list
 *               (allocate / find / exists / no space), the cached items at the end of the
 *               partition, and every way a malformed table or item is refused;
 *   2. SMP2P  - our outbound item layout, named entries, the bit update/doorbell rule,
 *               the inbound item's validation, feature negotiation, the restart ack and
 *               the changed-bits report, plus the size/count limits;
 *   3. GLINK  - one 4-word descriptor and two FIFOs bound to both sides (loopback):
 *               VERSION/VERSION_ACK (including a feature reduction), OPEN by the generic
 *               "test_svc" name, the receive-intent exchange, messages, multi-chunk
 *               assembly (TX_DATA + TX_DATA_CONT), backpressure (QcomGlinkAgain from both
 *               an exhausted intent pool and a full FIFO), FIFO wrap-around, the counters,
 *               and a corrupt stream stopping the link;
 *   4. QMP    - the read-only descriptor probe, the link/channel handshake state machine,
 *               message send / busy / too long / abandon, adopting a channel a previous
 *               boot stage left open, and the descriptor geometry checks.
 *
 * The units are pure C11; the C++ here only drives them. Built with -Wall -Wextra -Werror
 * and ASan/UBSan. */
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "QcomGlink.h"
#include "QcomQmp.h"

#include <cstdio>
#include <cstring>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            ++g_failures;                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                  \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

static UINT16 rd16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p)
{
    return (UINT32)rd16(p) | ((UINT32)rd16(p + 2) << 16);
}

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
    p[3] = (UINT8)(v >> 24);
}

/* =============================================================== SMEM */

#define SMEM_BYTES   0x4000u
#define SMEM_TOC     (SMEM_BYTES - 0x1000u)
#define SMEM_PART    0x1000u
#define SMEM_PART_SZ 0x1000u

static UINT8 g_smem[SMEM_BYTES];

/* TOC magic "$TOC", one partition (host0/host1) with an empty uncached list and an empty
 * cached area. */
static void smem_build(UINT8 *base, UINT32 size, UINT32 part, UINT32 part_size,
                       UINT16 host0, UINT16 host1, UINT32 cacheline)
{
    const UINT32 toc = size - 0x1000u;
    const UINT32 entry = toc + 32u;
    const UINT32 hosts = (UINT32)host0 | ((UINT32)host1 << 16);

    std::memset(base, 0, size);
    wr32(base + toc, 0x434f5424u); /* "$TOC" */
    wr32(base + toc + 4u, 1u);
    wr32(base + toc + 8u, 1u); /* one entry */
    wr32(base + entry, part);
    wr32(base + entry + 4u, part_size);
    wr32(base + entry + 12u, hosts);
    wr32(base + entry + 16u, cacheline);
    wr32(base + part, 0x54525024u); /* "$PRT" */
    wr32(base + part + 4u, hosts);
    wr32(base + part + 8u, part_size);
    wr32(base + part + 12u, 32u); /* the uncached list starts after the header */
    wr32(base + part + 16u, part_size); /* the cached area is empty */
}

static void test_smem(void)
{
    QcomSmem smem;
    QcomSmemPartition part;
    UINT32 offset = 0u, size = 0u;

    SECTION("SMEM: TOC and the shared partition");
    CHECK(QCOM_SMEM_HOST_APPS == 0u);
    CHECK(QCOM_SMEM_HOST_GLOBAL == 0xfffeu);

    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    smem.base = g_smem;
    smem.size = SMEM_BYTES;

    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(part.offset == SMEM_PART);
    CHECK(part.size == SMEM_PART_SZ);
    CHECK(part.cacheline == 8u);
    CHECK(part.host0 == 0u && part.host1 == 2u);
    /* The hosts are unordered: looking the partition up from the other side works. */
    CHECK(qcom_smem_partition(&smem, 2u, 0u, &part) == QcomSmemOk);
    CHECK(qcom_smem_partition(&smem, 0u, 3u, &part) == QcomSmemNoPartition);
    /* A cacheline of 0 means 8 bytes. */
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 0u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(part.cacheline == 8u);

    /* Bad arguments and a table that cannot exist. */
    CHECK(qcom_smem_partition(0, 0u, 2u, &part) == QcomSmemNoTable);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, 0) == QcomSmemNoTable);
    smem.size = 0x1000u; /* below the minimum */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem.size = SMEM_BYTES + 4u; /* not a whole number of 4 KiB pages */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem.size = SMEM_BYTES;
    smem.base = 0;
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem.base = g_smem;

    SECTION("SMEM: malformed TOC and partition headers are refused");
    wr32(g_smem + SMEM_TOC, 0u); /* magic */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_TOC + 4u, 2u); /* version */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_TOC + 8u, 0x100u); /* more entries than fit */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_PART, 0u); /* partition magic */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemBadPartition);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_PART + 4u, 0x00070000u); /* hosts do not match the TOC */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemBadPartition);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_PART + 12u, 16u); /* free mark inside the header */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemBadPartition);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_PART + 16u, SMEM_PART_SZ + 8u); /* cached mark past the end */
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemBadPartition);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    wr32(g_smem + SMEM_TOC + 32u, SMEM_PART); /* TOC entry offset unaligned */
    {
        QcomSmemPartition bad;

        CHECK(qcom_smem_partition(&smem, 0u, 2u, &bad) == QcomSmemOk); /* 0x1000 is aligned */
        wr32(g_smem + SMEM_TOC + 32u, SMEM_PART + 4u);
        CHECK(qcom_smem_partition(&smem, 0u, 2u, &bad) == QcomSmemBadPartition);
    }

    SECTION("SMEM: uncached items (allocate, find, exists, no space)");
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &part, 100u, &offset, &size) == QcomSmemMissing);
    CHECK(qcom_smem_alloc(&smem, &part, 100u, 0x100u) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &part, 100u, &offset, &size) == QcomSmemOk);
    CHECK(offset == SMEM_PART + 32u + 16u);
    CHECK(size == 0x100u);
    CHECK(qcom_smem_alloc(&smem, &part, 100u, 0x100u) == QcomSmemExists);
    /* A second item lands right behind the first. */
    CHECK(qcom_smem_alloc(&smem, &part, 101u, 0x40u) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &part, 101u, &offset, &size) == QcomSmemOk);
    CHECK(offset == SMEM_PART + 32u + 16u + 0x110u);
    CHECK(size == 0x40u);
    /* The item data is writable and reads back (32-bit accesses only). */
    qcom_smem_write32(&smem, offset, 0xdeadbeefu);
    CHECK(qcom_smem_read32(&smem, offset) == 0xdeadbeefu);
    CHECK(qcom_smem_read32(&smem, offset + 4u) == 0u);
    /* Zero bytes, and an allocation the partition cannot hold. */
    CHECK(qcom_smem_alloc(&smem, &part, 102u, 0u) == QcomSmemNoSpace);
    CHECK(qcom_smem_alloc(&smem, &part, 102u, SMEM_PART_SZ) == QcomSmemNoSpace);
    CHECK(qcom_smem_find(&smem, &part, 102u, &offset, &size) == QcomSmemMissing);
    /* Argument checks. */
    CHECK(qcom_smem_find(0, &part, 100u, &offset, &size) == QcomSmemNoTable);
    CHECK(qcom_smem_find(&smem, 0, 100u, &offset, &size) == QcomSmemNoTable);
    CHECK(qcom_smem_find(&smem, &part, 100u, 0, &size) == QcomSmemNoTable);
    CHECK(qcom_smem_find(&smem, &part, 100u, &offset, 0) == QcomSmemNoTable);
    CHECK(qcom_smem_alloc(0, &part, 103u, 8u) == QcomSmemNoTable);
    CHECK(qcom_smem_alloc(&smem, 0, 103u, 8u) == QcomSmemNoTable);

    SECTION("SMEM: corrupt uncached list");
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(qcom_smem_alloc(&smem, &part, 100u, 0x80u) == QcomSmemOk);
    /* Bad canary on the item that is there: walking stops instead of guessing. */
    g_smem[SMEM_PART + 32u] = 0x00u;
    CHECK(qcom_smem_find(&smem, &part, 100u, &offset, &size) == QcomSmemCorrupt);
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(qcom_smem_alloc(&smem, &part, 100u, 0x80u) == QcomSmemOk);
    /* An item claiming more bytes than the list has room for. */
    wr32(g_smem + SMEM_PART + 32u + 4u, 0x8000u);
    CHECK(qcom_smem_find(&smem, &part, 100u, &offset, &size) == QcomSmemCorrupt);
    /* The tail padding cannot exceed the item. */
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(qcom_smem_alloc(&smem, &part, 100u, 0x80u) == QcomSmemOk);
    wr32(g_smem + SMEM_PART + 32u + 8u, 0x200u);
    CHECK(qcom_smem_find(&smem, &part, 100u, &offset, &size) == QcomSmemCorrupt);

    SECTION("SMEM: cached items grow down from the partition end");
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    {
        /* One cached item of 64 bytes: its 16-byte entry sits at the end of the
         * cache-line slot, its data right below, so the free mark is the data start. */
        const UINT32 entry = SMEM_PART_SZ - 16u;

        wr32(g_smem + SMEM_PART + entry, 0xa5a5u | (104u << 16));
        wr32(g_smem + SMEM_PART + entry + 4u, 64u);
        wr32(g_smem + SMEM_PART + entry + 8u, 0u);
        wr32(g_smem + SMEM_PART + 16u, entry - 64u); /* free cached */
        CHECK(qcom_smem_find(&smem, &part, 104u, &offset, &size) == QcomSmemOk);
        CHECK(offset == SMEM_PART + entry - 64u);
        CHECK(size == 64u);
        CHECK(qcom_smem_find(&smem, &part, 105u, &offset, &size) == QcomSmemMissing);
        /* A byte count that would run off the partition is refused, not followed. */
        wr32(g_smem + SMEM_PART + entry + 4u, SMEM_PART_SZ + 64u);
        CHECK(qcom_smem_find(&smem, &part, 104u, &offset, &size) == QcomSmemCorrupt);
    }
}

/* ============================================================== SMP2P */

static UINT32 g_smp_out[QCOM_SMP2P_ITEM_BYTES / 4u + 1u];
static UINT32 g_smp_in[QCOM_SMP2P_ITEM_BYTES / 4u + 1u];
static UINT32 g_smp_kicks;

static INT32 smp_kick(void *context)
{
    ++*(UINT32 *)context;
    return 0;
}

static void smp_set_name(UINT32 *item, UINT32 index, const CHAR8 *name, UINT32 value)
{
    const UINT32 base = 5u + 5u * index;
    UINT32 i;

    for (i = 0u; i < 4u; ++i) {
        item[base + i] = 0u;
    }
    for (i = 0u; i < QCOM_SMP2P_NAME_BYTES && name[i]; ++i) {
        item[base + i / 4u] |= (UINT32)(UINT8)name[i] << (8u * (i % 4u));
    }
    item[base + 4u] = value;
}

/* The remote's inbound item, as the remote would have written it. */
static void smp_build_in(UINT32 *in, UINT16 local, UINT16 remote, UINT32 bits, UINT32 flags)
{
    std::memset(in, 0, QCOM_SMP2P_ITEM_BYTES);
    in[0] = QCOM_SMP2P_MAGIC;
    in[1] = QCOM_SMP2P_VERSION | (QCOM_SMP2P_FEATURE_SSR_ACK << 8);
    in[2] = (UINT32)remote | ((UINT32)local << 16);
    in[3] = QCOM_SMP2P_MAX_ENTRIES | (1u << 16);
    in[4] = flags;
    smp_set_name(in, 0u, "slave-kernel", bits);
}

#define SMP_BIT_READY    1u
#define SMP_BIT_FATAL    2u
#define SMP_BIT_HANDOVER 4u
#define SMP_BIT_STOP_ACK 8u

static void test_smp2p(void)
{
    QcomSmp2p smp;
    UINT32 value = 0u, changed = 0u, bits = 0u;
    INT32 index;
    CHAR8 long_name[QCOM_SMP2P_NAME_BYTES + 1u];

    SECTION("SMP2P: outbound item layout and named entries");
    CHECK(QCOM_SMP2P_MAGIC == 0x504d5324u);
    CHECK(QCOM_SMP2P_ITEM_BYTES == 20u + 20u * 16u);
    CHECK(QCOM_SMP2P_NAME_BYTES == 16u);

    std::memset(&smp, 0, sizeof(smp));
    g_smp_kicks = 0u;
    qcom_smp2p_init_out(&smp, g_smp_out, 0u, 2u);
    CHECK(g_smp_out[0] == QCOM_SMP2P_MAGIC);
    CHECK(g_smp_out[1] == (QCOM_SMP2P_VERSION | QCOM_SMP2P_FEATURE_SSR_ACK << 8));
    CHECK(g_smp_out[2] == (0u | (2u << 16)));
    CHECK(g_smp_out[3] == QCOM_SMP2P_MAX_ENTRIES);
    CHECK(g_smp_out[4] == 0u);
    CHECK(smp.out == g_smp_out && smp.in == 0 && smp.local_pid == 0u && smp.remote_pid == 2u);
    /* Null argument: nothing is written. */
    qcom_smp2p_init_out(0, 0, 0u, 0u);

    index = qcom_smp2p_add_entry(&smp, "master-kernel");
    CHECK(index == 0);
    CHECK((g_smp_out[3] >> 16) == 1u);
    CHECK(qcom_smp2p_add_entry(&smp, "second") == 1);
    CHECK((g_smp_out[3] >> 16) == 2u);
    CHECK(qcom_smp2p_add_entry(&smp, 0) == QcomSmp2pBadArg);
    CHECK(qcom_smp2p_add_entry(0, "x") == QcomSmp2pBadArg);
    /* A name that fills all 16 bytes leaves no room for the terminator. */
    std::memset(long_name, 'n', sizeof(long_name));
    long_name[sizeof(long_name) - 1u] = 0;
    CHECK(qcom_smp2p_add_entry(&smp, long_name) == QcomSmp2pBadArg);
    long_name[QCOM_SMP2P_NAME_BYTES - 1u] = 0; /* 15 characters fit */
    CHECK(qcom_smp2p_add_entry(&smp, long_name) == 2);

    SECTION("SMP2P: bit updates ring the doorbell only on a change");
    CHECK(qcom_smp2p_update(&smp, 0, SMP_BIT_READY, SMP_BIT_READY) == 1);
    CHECK(qcom_smp2p_out_value(&smp, 0) == SMP_BIT_READY);
    CHECK(qcom_smp2p_update(&smp, 0, SMP_BIT_READY, SMP_BIT_READY) == 0);
    CHECK(qcom_smp2p_update(&smp, 0, SMP_BIT_FATAL, 0u) == 0);
    CHECK(qcom_smp2p_update(&smp, 0, SMP_BIT_FATAL, SMP_BIT_FATAL) == 1);
    CHECK(qcom_smp2p_out_value(&smp, 0) == (SMP_BIT_READY | SMP_BIT_FATAL));
    /* Bad indices and a null item are tolerated (0 changed). */
    CHECK(qcom_smp2p_update(&smp, -1, 1u, 1u) == 0);
    CHECK(qcom_smp2p_update(&smp, (INT32)QCOM_SMP2P_MAX_ENTRIES, 1u, 1u) == 0);
    CHECK(qcom_smp2p_update(0, 0, 1u, 1u) == 0);
    CHECK(qcom_smp2p_out_value(&smp, -1) == 0u);
    {
        QcomSmp2p empty;

        std::memset(&empty, 0, sizeof(empty));
        CHECK(qcom_smp2p_out_value(&empty, 0) == 0u);
        CHECK(qcom_smp2p_update(&empty, 0, 1u, 1u) == 0);
        CHECK(qcom_smp2p_add_entry(&empty, "x") == QcomSmp2pBadArg);
    }

    CHECK(qcom_smp2p_raise(&smp, 0, SMP_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 1);
    CHECK(g_smp_kicks == 1u);
    CHECK(qcom_smp2p_raise(&smp, 0, SMP_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 0);
    CHECK(g_smp_kicks == 1u);
    CHECK(qcom_smp2p_clear(&smp, 0, SMP_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 1);
    CHECK(g_smp_kicks == 2u);
    CHECK(qcom_smp2p_clear(&smp, 0, SMP_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 0);
    CHECK(g_smp_kicks == 2u);
    /* A null kick is allowed: the value still changes. */
    CHECK(qcom_smp2p_raise(&smp, 1, SMP_BIT_STOP_ACK, 0, 0) == 1);
    CHECK(qcom_smp2p_out_value(&smp, 1) == SMP_BIT_STOP_ACK);

    SECTION("SMP2P: the entry table is bounded");
    {
        QcomSmp2p full;
        UINT32 i;
        INT32 rc = 0;

        std::memset(&full, 0, sizeof(full));
        qcom_smp2p_init_out(&full, g_smp_out, 0u, 2u);
        for (i = 0u; i < QCOM_SMP2P_MAX_ENTRIES; ++i) {
            CHAR8 name[8];

            std::snprintf(name, sizeof(name), "e%u", (unsigned)i);
            rc = qcom_smp2p_add_entry(&full, name);
            CHECK(rc == (INT32)i);
        }
        CHECK(qcom_smp2p_add_entry(&full, "one-too-many") == QcomSmp2pNoSpace);
        CHECK((g_smp_out[3] >> 16) == QCOM_SMP2P_MAX_ENTRIES);
    }

    SECTION("SMP2P: inbound item validation");
    smp_build_in(g_smp_in, 0u, 2u, SMP_BIT_READY | SMP_BIT_FATAL, 0u);
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pOk);
    CHECK(qcom_smp2p_check_in(0, 0u, 2u) == QcomSmp2pBadArg);
    g_smp_in[0] = 0u;
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadMagic);
    smp_build_in(g_smp_in, 0u, 2u, 0u, 0u);
    g_smp_in[1] = 2u; /* version */
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadVersion);
    smp_build_in(g_smp_in, 0u, 2u, 0u, 0u);
    g_smp_in[2] = 5u; /* pids */
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadPid);
    smp_build_in(g_smp_in, 0u, 2u, 0u, 0u);
    g_smp_in[3] = 0x00020001u; /* valid entries > total entries */
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadCounts);
    smp_build_in(g_smp_in, 0u, 2u, 0u, 0u);
    g_smp_in[3] = QCOM_SMP2P_MAX_ENTRIES + 1u; /* more entries than the ABI allows */
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadCounts);

    SECTION("SMP2P: inbound entries, negotiation and the restart ack");
    std::memset(&smp, 0, sizeof(smp));
    g_smp_kicks = 0u;
    qcom_smp2p_init_out(&smp, g_smp_out, 0u, 2u);
    CHECK(qcom_smp2p_add_entry(&smp, "master-kernel") == 0);
    smp_build_in(g_smp_in, 0u, 2u, SMP_BIT_READY | SMP_BIT_FATAL, 0u);
    smp.in = g_smp_in;

    CHECK(qcom_smp2p_find_in(&smp, "slave-kernel") == 0);
    CHECK(qcom_smp2p_find_in(&smp, "nope") == QcomSmp2pMissing);
    CHECK(qcom_smp2p_find_in(0, "slave-kernel") == QcomSmp2pMissing);
    CHECK(qcom_smp2p_find_in(&smp, 0) == QcomSmp2pMissing);
    CHECK(qcom_smp2p_in_value(&smp, 0) == (SMP_BIT_READY | SMP_BIT_FATAL));
    CHECK(qcom_smp2p_in_value(&smp, 7) == 0u);
    CHECK(qcom_smp2p_in_bits(&smp, "slave-kernel", SMP_BIT_READY | SMP_BIT_HANDOVER,
                             &bits) == QcomSmp2pOk);
    CHECK(bits == SMP_BIT_READY);
    CHECK(qcom_smp2p_in_bits(&smp, "nope", 0xffu, &bits) == QcomSmp2pMissing);
    CHECK(qcom_smp2p_in_bits(&smp, "slave-kernel", 0u, 0) == QcomSmp2pBadArg);

    /* First service call: the features agree and the whole value counts as changed. */
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 0);
    CHECK(smp.negotiated == 1u);
    CHECK(smp.ssr_ack_enabled == 1u);
    CHECK(value == (SMP_BIT_READY | SMP_BIT_FATAL));
    CHECK(changed == value);
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 0);
    CHECK(changed == 0u);
    /* A bit flips: only that bit is reported. */
    g_smp_in[5u + 4u] = SMP_BIT_READY;
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 0);
    CHECK(changed == SMP_BIT_FATAL);
    CHECK(value == SMP_BIT_READY);
    /* The remote restarts: its RESTART_DONE asks for our RESTART_ACK, and back. */
    g_smp_in[4] = QCOM_SMP2P_FLAG_RESTART_DONE;
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 1);
    CHECK((g_smp_out[4] & QCOM_SMP2P_FLAG_RESTART_ACK) != 0u);
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 0);
    g_smp_in[4] = 0u;
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 1);
    CHECK((g_smp_out[4] & QCOM_SMP2P_FLAG_RESTART_ACK) == 0u);
    /* No inbound item yet, and bad arguments. */
    CHECK(qcom_smp2p_service(&smp, 0, &value, &changed) == 0);
    CHECK(value == 0u && changed == 0u);
    CHECK(qcom_smp2p_service(0, "slave-kernel", &value, &changed) == 0);
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", 0, &changed) == 0);
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, 0) == 0);
    smp.in = 0;
    CHECK(qcom_smp2p_service(&smp, "slave-kernel", &value, &changed) == 0);
    CHECK(qcom_smp2p_find_in(&smp, "slave-kernel") == QcomSmp2pMissing);

    SECTION("SMP2P: feature negotiation narrows our word");
    std::memset(&smp, 0, sizeof(smp));
    qcom_smp2p_init_out(&smp, g_smp_out, 0u, 2u);
    smp_build_in(g_smp_in, 0u, 2u, 0u, 0u);
    g_smp_in[1] = QCOM_SMP2P_VERSION; /* the remote supports no feature bit */
    smp.in = g_smp_in;
    CHECK(qcom_smp2p_service(&smp, 0, &value, &changed) == 1);
    CHECK((g_smp_out[1] >> 8) == 0u);
    CHECK(smp.ssr_ack_enabled == 0u);
}

/* ============================================================== GLINK */

static const UINT32 kFifoBytes = 4096u;

/* One 4-word descriptor shared by both sides, plus the two FIFO buffers. */
static volatile UINT32 g_desc[QCOM_GLINK_DESC_WORDS];
static UINT8 g_fifo_svc[4096];  /* our TX, the peer's RX */
static UINT8 g_fifo_peer[4096]; /* the peer's TX, our RX */

static QcomGlink g_svc;
static QcomGlink g_peer;
static UINT8 g_svc_intent[QCOM_GLINK_MAX_LOCAL_INTENTS * 256u];
static UINT8 g_peer_intent[QCOM_GLINK_MAX_LOCAL_INTENTS * 256u];
/* The FastRPC geometry (qcom,intents = <0x64 0x40>): 64 intents of 100 bytes, the pool the
 * SLPI channel really declares. Separate storage so the 256-byte fixture stays untouched. */
static UINT8 g_svc_fr_intent[64u * 100u];
static UINT8 g_peer_fr_intent[64u * 100u];

typedef struct {
    UINT32 packets;
    UINT32 bytes;
    UINT32 last_length;
    UINT8  last[512];
} RxLog;

/* One end of the link: the state flag and the receive log share the channel's single
 * context pointer, which is the shape the client interface gives. */
typedef struct {
    UINT8 up;
    RxLog log;
} LinkSide;

static LinkSide g_svc_side;
static LinkSide g_peer_side;

static UINT8 &g_svc_up = g_svc_side.up;
static RxLog &g_svc_log = g_svc_side.log;
static UINT8 &g_peer_up = g_peer_side.up;
static RxLog &g_peer_log = g_peer_side.log;

static VOID on_state(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    LinkSide *side = (LinkSide *)context;

    (void)channel;
    side->up = up;
}

static VOID on_receive(VOID *context, QcomGlinkChannel *channel, const UINT8 *data,
                       UINT32 length)
{
    RxLog *log = &((LinkSide *)context)->log;

    (void)channel;
    log->packets++;
    log->bytes += length;
    log->last_length = length;
    if (length <= sizeof(log->last)) {
        std::memcpy(log->last, data, length);
    }
}

static void fill_pattern(UINT8 *p, UINT32 n, UINT8 seed)
{
    UINT32 i;

    for (i = 0u; i < n; ++i) {
        p[i] = (UINT8)((i * 7u + seed) & 0xffu);
    }
}

static void drain_link(void)
{
    INT32 i;

    for (i = 0; i < 64; ++i) {
        const INT32 a = qcom_glink_poll(&g_svc);
        const INT32 b = qcom_glink_poll(&g_peer);

        if (a == 0 && b == 0) {
            break;
        }
    }
}

/* Writes one already-formed message into a side's TX FIFO, exactly as that side's
 * tx_write() would (8-byte padded), so a test can act as the remote for one message. */
static INT32 peer_push(QcomGlink *peer, const UINT8 *message, UINT32 length)
{
    QcomGlinkFifo *f = &peer->tx;
    UINT32 head = *f->head;
    UINT32 i;

    /* The caller guarantees the message fits in the empty FIFO. */
    for (i = 0u; i < length; ++i) {
        f->data[head] = message[i];
        if (++head == f->length) {
            head = 0u;
        }
    }
    head = (head + 7u) & ~7u;
    if (head >= f->length) {
        head -= f->length;
    }
    *f->head = head;
    return 0;
}

static void put_cmd(UINT8 *m, UINT32 cmd, UINT32 param1, UINT32 param2)
{
    wr16(m + 0, cmd);
    wr16(m + 2, param1);
    wr32(m + 4, param2);
}

/* ------------------------------------------------------------ loopback fixture */

static QcomGlinkFifo g_app_tx, g_app_rx, g_peer_tx, g_peer_rx;

/* A one-sided link for the cases where the test writes the stream itself. */
static volatile UINT32 g_raw_desc[QCOM_GLINK_DESC_WORDS];
static UINT8 g_raw_tx[512];
static UINT8 g_raw_rx[512];

static void build_loopback(void)
{
    UINT32 i;

    std::memset(g_fifo_svc, 0, sizeof(g_fifo_svc));
    std::memset(g_fifo_peer, 0, sizeof(g_fifo_peer));
    for (i = 0u; i < QCOM_GLINK_DESC_WORDS; ++i) {
        g_desc[i] = 0u;
    }
    g_svc_up = 0u;
    g_peer_up = 0u;
    std::memset(&g_svc_log, 0, sizeof(g_svc_log));
    std::memset(&g_peer_log, 0, sizeof(g_peer_log));
    qcom_glink_desc_fifos(g_desc, 0u, g_fifo_svc, kFifoBytes, g_fifo_peer, kFifoBytes,
                          &g_app_tx, &g_app_rx);
    qcom_glink_desc_fifos(g_desc, 1u, g_fifo_peer, kFifoBytes, g_fifo_svc, kFifoBytes,
                          &g_peer_tx, &g_peer_rx);
    qcom_glink_init(&g_svc, g_app_tx, g_app_rx, 0, 0);
    qcom_glink_init(&g_peer, g_peer_tx, g_peer_rx, 0, 0);
}

/* Polls both ends until both channels are up with the peer's intent pool received. */
static BOOL wait_up(QcomGlinkChannel *svc_ch, QcomGlinkChannel *peer_ch)
{
    INT32 round;

    for (round = 0; round < 400; ++round) {
        QcomGlinkStats a, b;

        (void)qcom_glink_poll(&g_svc);
        (void)qcom_glink_poll(&g_peer);
        qcom_glink_stats(&g_svc, svc_ch, &a);
        qcom_glink_stats(&g_peer, peer_ch, &b);
        if (g_svc_up && g_peer_up && a.remote_intents == 8u && b.remote_intents == 8u) {
            return 1;
        }
    }
    return 0;
}

/* S3-FastRPC v2, the field failure this section exists for: the sensor DSP broadcasts its
 * ENTIRE channel table as soon as VERSION_ACK lands, so "fastrpcglink-apps-dsp" is opened while
 * the application processor has only registered "IPCRTR". A dropped OPEN is never re-sent by
 * the peer -- Linux keeps it in its channel list (qcom_glink_native.c qcom_glink_rx_open), and
 * this engine now parks (name, rcid) until the owner claims it. */
static void test_glink_pending_open(void)
{
    QcomGlinkClient client = {on_state, on_receive};
    QcomGlinkChannel *peer_ipc;
    QcomGlinkChannel *peer_fr;
    QcomGlinkChannel *svc_ipc;
    QcomGlinkChannel *svc_fr;
    QcomGlinkStats stats;
    UINT8 packet[16];

    SECTION("GLINK: a remote OPEN that beats local registration is claimed and acked");
    build_loopback();
    /* The peer opens both channels immediately, exactly like the SLPI does. */
    peer_ipc = qcom_glink_channel(&g_peer, "IPCRTR", 256u, 8u, g_peer_intent, &client,
                                  &g_peer_side, 1u);
    peer_fr = qcom_glink_channel(&g_peer, "fastrpcglink-apps-dsp", 100u, 64u, g_peer_fr_intent,
                                 &client, &g_peer_side, 1u);
    CHECK(peer_ipc != 0 && peer_fr != 0);
    /* Nobody on our side serves either name yet: both OPENs are parked, and the audit trail
     * the console prints still records them. */
    drain_link();
    drain_link();
    CHECK(g_svc.unknown_opens >= 1u);
    CHECK(std::strstr(g_svc.unknown_names, "IPCRTR") != 0);
    CHECK(std::strstr(g_svc.unknown_names, "fastrpcglink-apps-dsp") != 0);

    /* Only now do the channels exist locally. The claim has to hand back the rcid, queue the
     * OPEN_ACK the peer never received, and let progress() finish the bring-up. */
    svc_ipc = qcom_glink_channel(&g_svc, "IPCRTR", 256u, 8u, g_svc_intent, &client, &g_svc_side,
                                 1u);
    svc_fr = qcom_glink_channel(&g_svc, "fastrpcglink-apps-dsp", 100u, 64u, g_svc_fr_intent,
                                &client, &g_svc_side, 1u);
    CHECK(svc_ipc != 0 && svc_fr != 0);
    /* Claimed at registration, before a single poll. */
    CHECK(svc_ipc->remote_open == 1u && svc_fr->remote_open == 1u);
    CHECK(svc_ipc->rcid == 1u && svc_fr->rcid == 2u);
    CHECK(svc_ipc->remote_ack_pending == 1u && svc_fr->remote_ack_pending == 1u);
    {
        INT32 round;

        for (round = 0; round < 400; ++round) {
            qcom_glink_stats(&g_svc, svc_fr, &stats);
            if (g_svc_up && svc_fr->up && stats.remote_intents != 0u) {
                break;
            }
            (void)qcom_glink_poll(&g_svc);
            (void)qcom_glink_poll(&g_peer);
        }
    }
    CHECK(svc_fr->up == 1u && svc_ipc->up == 1u);
    CHECK(svc_fr->remote_ack_pending == 0u && svc_ipc->remote_ack_pending == 0u);
    qcom_glink_stats(&g_svc, svc_fr, &stats);
    CHECK(stats.remote_open == 1u && stats.up == 1u && stats.open_acked == 1u);
    /* All 64 of our intents were advertised on the 100-byte channel. */
    CHECK(stats.local_intents == 64u && stats.local_intent_bytes == 100u);
    /* And the peer can reach us on it, which is the whole point. */
    CHECK(g_svc_log.packets == 0u);
    fill_pattern(packet, sizeof(packet), 3u);
    CHECK(qcom_glink_send(&g_peer, peer_fr, packet, sizeof(packet)) == QcomGlinkOk);
    drain_link();
    CHECK(g_svc_log.packets == 1u && g_svc_log.last_length == sizeof(packet));
    CHECK(std::memcmp(g_svc_log.last, packet, sizeof(packet)) == 0);

    SECTION("GLINK: a parked OPEN the peer withdraws is never claimed afterwards");
    build_loopback();
    peer_ipc = qcom_glink_channel(&g_peer, "IPCRTR", 256u, 8u, g_peer_intent, &client,
                                  &g_peer_side, 1u);
    CHECK(peer_ipc != 0);
    drain_link();
    drain_link();
    CHECK(g_svc.unknown_opens >= 1u);
    {
        /* CLOSE for the rcid the peer announced, written straight into its TX FIFO. */
        UINT8 m[8];

        put_cmd(m, QCOM_GLINK_CLOSE, (UINT32)peer_ipc->lcid, 0u);
        CHECK(peer_push(&g_peer, m, 8u) == 0);
        CHECK(qcom_glink_poll(&g_svc) >= 0);
    }
    svc_ipc = qcom_glink_channel(&g_svc, "IPCRTR", 256u, 8u, g_svc_intent, &client, &g_svc_side,
                                 1u);
    CHECK(svc_ipc != 0);
    /* The stale rcid is gone: nothing to claim, so the channel waits for a fresh OPEN. */
    CHECK(svc_ipc->remote_open == 0u && svc_ipc->rcid == 0u);
    CHECK(svc_ipc->remote_ack_pending == 0u);
}

static void test_glink(void)
{
    QcomGlinkClient client = {on_state, on_receive};
    QcomGlinkChannel *svc_ch;
    QcomGlinkChannel *peer_ch;
    QcomGlinkStats stats;

    SECTION("GLINK: descriptor binding and FIFO primitives");
    CHECK(QCOM_GLINK_DESC_WORDS == 4u);
    CHECK(QCOM_GLINK_DESC_BYTES == 16u);
    build_loopback();

    /* We own words 1/2 of the shared descriptor, the peer owns 3/0. */
    CHECK(g_app_tx.head == &g_desc[1] && g_app_tx.tail == &g_desc[0]);
    CHECK(g_app_rx.head == &g_desc[3] && g_app_rx.tail == &g_desc[2]);
    CHECK(g_peer_tx.head == &g_desc[3] && g_peer_tx.tail == &g_desc[2]);
    CHECK(g_peer_rx.head == &g_desc[1] && g_peer_rx.tail == &g_desc[0]);
    CHECK(g_svc.features == QCOM_GLINK_FEATURE_INTENT_REUSE);
    CHECK(g_desc[0] == 0u && g_desc[1] == 0u && g_desc[2] == 0u && g_desc[3] == 0u);
    CHECK(qcom_glink_rx_avail(&g_app_rx) == 0u);
    CHECK(qcom_glink_tx_avail(&g_app_tx) == kFifoBytes - 24u);
    {
        /* A FIFO whose indices are outside its buffer reads as empty/full rather than
         * running away, and a null FIFO reports nothing. */
        QcomGlinkFifo bad = g_app_tx;

        CHECK(qcom_glink_rx_avail(0) == 0u);
        CHECK(qcom_glink_tx_avail(0) == 0u);
        *bad.head = kFifoBytes;
        CHECK(qcom_glink_rx_avail(&bad) == 0u);
        CHECK(qcom_glink_tx_avail(&bad) == 0u);
        *bad.head = 0u;
    }
    /* Wrapped index arithmetic: head behind tail is a full ring. */
    {
        QcomGlinkFifo ring = g_app_tx;

        *ring.head = 100u;
        *ring.tail = 300u;
        CHECK(qcom_glink_rx_avail(&ring) == 3896u);
        CHECK(qcom_glink_tx_avail(&ring) == 200u - 24u);
        *ring.head = 0u;
        *ring.tail = 0u;
    }
    /* A link with no RX FIFO yet polls as "nothing to do" instead of failing. */
    {
        QcomGlink late;
        QcomGlinkFifo none;

        none.head = 0;
        none.tail = 0;
        none.data = 0;
        none.length = 0u;
        qcom_glink_init(&late, g_app_tx, none, 0, 0);
        CHECK(qcom_glink_poll(&late) == 0);
        qcom_glink_set_rx(&late, g_fifo_peer, kFifoBytes);
        CHECK(late.rx.data == g_fifo_peer && late.rx.length == kFifoBytes);
        qcom_glink_set_rx(0, g_fifo_peer, kFifoBytes);
        qcom_glink_init(0, none, none, 0, 0);
        CHECK(qcom_glink_poll(0) == QcomGlinkArgument);
        qcom_glink_stats(0, 0, &stats);
        CHECK(stats.up == 0u);
    }

    SECTION("GLINK: VERSION handshake and OPEN by a generic channel name");
    build_loopback();
    svc_ch = qcom_glink_channel(&g_svc, "test_svc", 256u, 8u, g_svc_intent, &client,
                                &g_svc_side, 1u);
    peer_ch = qcom_glink_channel(&g_peer, "test_svc", 256u, 8u, g_peer_intent, &client,
                                 &g_peer_side, 0u);
    CHECK(svc_ch != 0 && peer_ch != 0);
    CHECK(std::strcmp(svc_ch->name, "test_svc") == 0);
    CHECK(svc_ch->intent_size == 256u && svc_ch->intent_count == 8u);
    CHECK(svc_ch->lcid == 1u && peer_ch->lcid == 1u);
    CHECK(svc_ch->initiator == 1u && peer_ch->initiator == 0u);

    CHECK(wait_up(svc_ch, peer_ch));
    CHECK(g_svc_up == 1u && g_peer_up == 1u);
    CHECK(g_desc[0] == g_desc[1]); /* our TX drained by the peer */
    CHECK(g_desc[2] == g_desc[3]); /* the peer's TX drained by us */
    qcom_glink_stats(&g_svc, svc_ch, &stats);
    CHECK(stats.version_sent == 1u);
    CHECK(stats.version_acked == 1u);
    CHECK(stats.local_open == 1u);
    CHECK(stats.open_acked == 1u);
    CHECK(stats.remote_open == 1u);
    CHECK(stats.up == 1u);
    CHECK(stats.local_intents == 8u);
    CHECK(stats.local_intent_bytes == 256u);
    CHECK(stats.remote_intents == 8u);
    CHECK(stats.tx_packets == 0u && stats.rx_packets == 0u);
    CHECK(svc_ch->client.receive == on_receive && svc_ch->context == (VOID *)&g_svc_side);
    qcom_glink_stats(&g_svc, 0, &stats);
    CHECK(stats.up == 0u && stats.link_tx_messages != 0u);

    SECTION("GLINK: one message each way and the counters");
    {
        UINT8 packet[64];

        fill_pattern(packet, sizeof(packet), 0x11u);
        CHECK(qcom_glink_send(&g_svc, svc_ch, packet, sizeof(packet)) == QcomGlinkOk);
        CHECK(qcom_glink_send(&g_svc, svc_ch, 0, 4u) == QcomGlinkArgument);
        CHECK(qcom_glink_send(0, svc_ch, packet, 4u) == QcomGlinkArgument);
        CHECK(qcom_glink_send(&g_svc, 0, packet, 4u) == QcomGlinkArgument);
        drain_link();
        CHECK(g_peer_log.packets == 1u);
        CHECK(g_peer_log.last_length == 64u);
        CHECK(std::memcmp(g_peer_log.last, packet, sizeof(packet)) == 0);
        qcom_glink_stats(&g_svc, svc_ch, &stats);
        CHECK(stats.tx_packets == 1u && stats.tx_bytes == 64u);
        qcom_glink_stats(&g_peer, peer_ch, &stats);
        CHECK(stats.rx_packets == 1u && stats.rx_bytes == 64u);

        /* The other direction uses the peer's own intent pool. */
        fill_pattern(packet, sizeof(packet), 0x5Cu);
        CHECK(qcom_glink_send(&g_peer, peer_ch, packet, sizeof(packet)) == QcomGlinkOk);
        drain_link();
        CHECK(g_svc_log.packets == 1u && g_svc_log.last_length == 64u);
        CHECK(std::memcmp(g_svc_log.last, packet, sizeof(packet)) == 0);
        CHECK(g_desc[0] == g_desc[1] && g_desc[2] == g_desc[3]);
    }

    SECTION("GLINK: a message larger than any remote intent is deferred");
    {
        UINT8 big[320];
        UINT8 huge[2100];

        fill_pattern(big, sizeof(big), 0x33u);
        fill_pattern(huge, sizeof(huge), 0x44u);
        /* More than half the FIFO: refused up front, not at the wrap. */
        CHECK(qcom_glink_send(&g_svc, svc_ch, huge, 2100u) == QcomGlinkTooBig);
        /* Each intents are 256 bytes: 300 cannot go out until a bigger one is granted, so
         * the owner is told to retry and the request is sent only once. */
        CHECK(qcom_glink_send(&g_svc, svc_ch, big, sizeof(big)) == QcomGlinkAgain);
        CHECK(svc_ch->intent_asked == 1u);
        CHECK(qcom_glink_send(&g_svc, svc_ch, big, sizeof(big)) == QcomGlinkAgain);
        CHECK(svc_ch->intent_asked == 1u);
        drain_link();
        /* The refusal lands on the *receiver*: 8 x 256-byte intents cannot hold 320 bytes, so
         * the peer answers RX_INTENT_REQ_ACK with 0. Before this counter existed that "no" was
         * invisible, which is how a starved channel read as a silent one. */
        qcom_glink_stats(&g_peer, peer_ch, &stats);
        CHECK(stats.intent_req_refused >= 1u);
        CHECK(stats.last_intent_req_size == (UINT32)sizeof(big));
        CHECK(g_peer.intent_req_refused >= 1u);
        CHECK(g_peer.last_intent_req_size == (UINT32)sizeof(big));
        /* A link-only view reports it too (the counters live on the link, not the channel). */
        qcom_glink_stats(&g_peer, 0, &stats);
        CHECK(stats.intent_req_refused >= 1u);
        CHECK(stats.last_intent_req_size == (UINT32)sizeof(big));
        /* The sender was told "no", so it keeps asking on its next attempt, not once forever. */
        CHECK(svc_ch->intent_asked == 0u);
        /* No bigger intent is coming, so it keeps being deferred, not lost. */
        CHECK(qcom_glink_send(&g_svc, svc_ch, big, sizeof(big)) == QcomGlinkAgain);
        drain_link();
        CHECK(qcom_glink_send(&g_svc, svc_ch, big, 200u) == QcomGlinkOk);
        drain_link();
    }

    SECTION("GLINK: multi-chunk assembly (TX_DATA then TX_DATA_CONT)");
    {
        UINT8 m[16];
        UINT8 payload[120];
        UINT32 i;

        drain_link();
        g_svc_log.packets = 0;
        fill_pattern(payload, sizeof(payload), 0x7Bu);
        /* The peer writes the two chunks of one message straight into our RX FIFO, the way
         * a remote DSP that split a larger payload would. */
        put_cmd(m, (UINT32)QCOM_GLINK_TX_DATA, peer_ch->lcid, 1u);
        wr32(m + 8, 100u);
        wr32(m + 12, 20u); /* 20 bytes still to come */
        CHECK(peer_push(&g_peer, m, 16u) == 0);
        CHECK(peer_push(&g_peer, payload, 100u) == 0);
        CHECK(qcom_glink_poll(&g_svc) == 1);
        CHECK(g_svc_log.packets == 0u); /* the message is not complete yet */
        put_cmd(m, (UINT32)QCOM_GLINK_TX_DATA_CONT, peer_ch->lcid, 1u);
        wr32(m + 8, 20u);
        wr32(m + 12, 0u);
        CHECK(peer_push(&g_peer, m, 16u) == 0);
        CHECK(peer_push(&g_peer, payload + 100, 20u) == 0);
        CHECK(qcom_glink_poll(&g_svc) == 1);
        CHECK(g_svc_log.packets == 1u);
        CHECK(g_svc_log.last_length == 120u);
        for (i = 0u; i < sizeof(payload); ++i) {
            if (g_svc_log.last[i] != payload[i]) {
                break;
            }
        }
        CHECK(i == sizeof(payload));
        drain_link();
    }

    SECTION("GLINK: backpressure from a full TX FIFO (QcomGlinkAgain)");
    {
        UINT8 payload[64];
        UINT32 i;

        drain_link();
        /* The FIFO geometry is a plain field, so the test shrinks one drained pipe to reach
         * the no-room path instead of building a second fixture. */
        g_svc.tx.length = 256u;
        g_peer.rx.length = 256u;
        g_desc[0] = 0u;
        g_desc[1] = 0u;
        fill_pattern(payload, sizeof(payload), 0x21u);
        CHECK(qcom_glink_send(&g_svc, svc_ch, payload, sizeof(payload)) == QcomGlinkOk);
        CHECK(qcom_glink_send(&g_svc, svc_ch, payload, sizeof(payload)) == QcomGlinkOk);
        CHECK(qcom_glink_send(&g_svc, svc_ch, payload, sizeof(payload)) == QcomGlinkAgain);
        CHECK(g_svc.notify_sent == 1u);
        /* Draining the pipe makes room again; nothing was lost. */
        for (i = 0u; i < 16u; ++i) {
            (void)qcom_glink_poll(&g_peer);
            (void)qcom_glink_poll(&g_svc);
        }
        g_svc.tx.length = kFifoBytes;
        g_peer.rx.length = kFifoBytes;
        CHECK(qcom_glink_send(&g_svc, svc_ch, payload, sizeof(payload)) == QcomGlinkOk);
        drain_link();
    }

    SECTION("GLINK: FIFO wrap-around at the end of the descriptor buffer");
    {
        UINT8 packet[32];
        UINT32 previous;

        drain_link();
        fill_pattern(packet, sizeof(packet), 0x77u);
        /* Empty pipe positioned 8 bytes before the end: the next message must wrap. */
        g_desc[0] = kFifoBytes - 8u;
        g_desc[1] = kFifoBytes - 8u;
        previous = *g_app_tx.head;
        CHECK(qcom_glink_send(&g_svc, svc_ch, packet, sizeof(packet)) == QcomGlinkOk);
        CHECK(*g_app_tx.head < previous);
        CHECK(*g_app_tx.head == 40u); /* 8 bytes to the end, then 40 from the start */
        g_peer_log.packets = 0;
        drain_link();
        CHECK(g_peer_log.packets == 1u && g_peer_log.last_length == 32u);
        CHECK(std::memcmp(g_peer_log.last, packet, sizeof(packet)) == 0);
        CHECK(g_desc[0] == g_desc[1]);
    }

    SECTION("GLINK: the remote's VERSION narrows the agreed features");
    {
        QcomGlink raw;
        QcomGlinkFifo tx, rx;
        UINT8 m[8];

        g_raw_desc[0] = 0u;
        g_raw_desc[1] = 0u;
        g_raw_desc[2] = 0u;
        g_raw_desc[3] = 0u;
        tx.head = &g_raw_desc[1];
        tx.tail = &g_raw_desc[0];
        tx.data = g_raw_tx;
        tx.length = sizeof(g_raw_tx);
        rx.head = &g_raw_desc[3];
        rx.tail = &g_raw_desc[2];
        rx.data = g_raw_rx;
        rx.length = sizeof(g_raw_rx);
        qcom_glink_init(&raw, tx, rx, 0, 0);
        /* The peer announces version 1 with no features: ours narrows to none, we ack, and
         * the OPEN path that follows has no intent reuse. */
        put_cmd(m, (UINT32)QCOM_GLINK_VERSION, QCOM_GLINK_VERSION_1, 0u);
        std::memset(g_raw_rx, 0, sizeof(g_raw_rx));
        std::memcpy(g_raw_rx, m, 8u);
        g_raw_desc[3] = 8u;
        CHECK(qcom_glink_poll(&raw) == 1);
        CHECK(raw.features == 0u);
        CHECK(raw.version_acked == 1u);
        /* Our own VERSION went out first (8 bytes), then the ack with the narrowed
         * feature word (8 more). */
        CHECK(g_raw_desc[1] == 16u);
        CHECK(rd16(g_raw_tx) == QCOM_GLINK_VERSION);
        CHECK(rd16(g_raw_tx + 8u) == QCOM_GLINK_VERSION_ACK);
        CHECK(rd16(g_raw_tx + 10u) == QCOM_GLINK_VERSION_1);
        CHECK(rd32(g_raw_tx + 12u) == 0u);
    }

    SECTION("GLINK: an unserve OPEN is recorded, not crashed on");
    {
        QcomGlink raw;
        QcomGlinkFifo tx, rx;
        UINT8 m[32];

        g_raw_desc[0] = 0u;
        g_raw_desc[1] = 0u;
        g_raw_desc[2] = 0u;
        g_raw_desc[3] = 0u;
        tx.head = &g_raw_desc[1];
        tx.tail = &g_raw_desc[0];
        tx.data = g_raw_tx;
        tx.length = sizeof(g_raw_tx);
        rx.head = &g_raw_desc[3];
        rx.tail = &g_raw_desc[2];
        rx.data = g_raw_rx;
        rx.length = sizeof(g_raw_rx);
        qcom_glink_init(&raw, tx, rx, 0, 0);
        put_cmd(m, (UINT32)QCOM_GLINK_OPEN, 4u, 6u /* "ghost" plus its terminator */);
        std::memcpy(m + 8, "ghost", 5u);
        std::memset(m + 13, 0, 3u);
        std::memset(g_raw_rx, 0, sizeof(g_raw_rx));
        std::memcpy(g_raw_rx, m, 16u);
        g_raw_desc[3] = 16u;
        CHECK(qcom_glink_poll(&raw) == 1);
        CHECK(raw.unknown_opens == 1u);
        CHECK(std::strcmp(raw.last_unknown, "ghost") == 0);
        CHECK(std::strcmp(raw.unknown_names, "ghost") == 0);
        /* The same name again is not duplicated in the list. */
        std::memcpy(g_raw_rx, m, 16u);
        g_raw_desc[2] = 0u;
        g_raw_desc[3] = 16u;
        CHECK(qcom_glink_poll(&raw) == 1);
        CHECK(raw.unknown_opens == 2u);
        CHECK(std::strcmp(raw.unknown_names, "ghost") == 0);
    }

    SECTION("GLINK: a corrupt stream stops the link");
    {
        QcomGlink raw;
        QcomGlinkFifo tx, rx;
        UINT8 m[8];

        g_raw_desc[0] = 0u;
        g_raw_desc[1] = 0u;
        g_raw_desc[2] = 0u;
        g_raw_desc[3] = 0u;
        tx.head = &g_raw_desc[1];
        tx.tail = &g_raw_desc[0];
        tx.data = g_raw_tx;
        tx.length = sizeof(g_raw_tx);
        rx.head = &g_raw_desc[3];
        rx.tail = &g_raw_desc[2];
        rx.data = g_raw_rx;
        rx.length = sizeof(g_raw_rx);
        qcom_glink_init(&raw, tx, rx, 0, 0);
        put_cmd(m, 0x3Fu, 0u, 0u); /* not a GLINK command */
        std::memset(g_raw_rx, 0, sizeof(g_raw_rx));
        std::memcpy(g_raw_rx, m, 8u);
        g_raw_desc[3] = 8u;
        CHECK(qcom_glink_poll(&raw) == QcomGlinkCorrupt);
        CHECK(raw.broken == 1u);
        CHECK(qcom_glink_poll(&raw) == QcomGlinkCorrupt); /* sticky */
    }

    SECTION("GLINK: channel table limits and argument checks");
    {
        QcomGlink many;
        QcomGlinkFifo tx, rx;
        QcomGlinkChannel *chans[QCOM_GLINK_MAX_CHANNELS + 1u];
        UINT32 i;
        CHAR8 long_name[64];

        g_raw_desc[0] = 0u;
        g_raw_desc[1] = 0u;
        g_raw_desc[2] = 0u;
        g_raw_desc[3] = 0u;
        tx.head = &g_raw_desc[1];
        tx.tail = &g_raw_desc[0];
        tx.data = g_raw_tx;
        tx.length = sizeof(g_raw_tx);
        rx.head = &g_raw_desc[3];
        rx.tail = &g_raw_desc[2];
        rx.data = g_raw_rx;
        rx.length = sizeof(g_raw_rx);
        qcom_glink_init(&many, tx, rx, 0, 0);
        for (i = 0u; i < QCOM_GLINK_MAX_CHANNELS; ++i) {
            CHAR8 name[8];

            std::snprintf(name, sizeof(name), "c%u", (unsigned)i);
            chans[i] = qcom_glink_channel(&many, name, 0u, 0u, 0, &client, 0, 0u);
            CHECK(chans[i] != 0);
        }
        chans[QCOM_GLINK_MAX_CHANNELS] =
            qcom_glink_channel(&many, "overflow", 0u, 0u, 0, &client, 0, 0u);
        CHECK(chans[QCOM_GLINK_MAX_CHANNELS] == 0);
        /* A channel that was never opened refuses to send. */
        CHECK(qcom_glink_send(&many, chans[0], "x", 1u) == QcomGlinkNotOpen);

        CHECK(qcom_glink_channel(&many, 0, 0u, 0u, 0, &client, 0, 0u) == 0);
        CHECK(qcom_glink_channel(&many, "x", 0u, 0u, &g_svc_intent[0], 0, 0, 0u) == 0);
        CHECK(qcom_glink_channel(0, "x", 0u, 0u, 0, &client, 0, 0u) == 0);
        /* An intent pool without storage, and more intents than the ABI allows. */
        {
            QcomGlink one;
            QcomGlinkChannel *c;

            qcom_glink_init(&one, tx, rx, 0, 0);
            CHECK(qcom_glink_channel(&one, "nostore", 64u, 2u, 0, &client, 0, 0u) == 0);
            CHECK(qcom_glink_channel(&one, "toomany", 64u, QCOM_GLINK_MAX_LOCAL_INTENTS + 1u,
                                     g_svc_intent, &client, 0, 0u) == 0);
            c = qcom_glink_channel(&one, "zero", 0u, 0u, 0, &client, 0, 0u);
            CHECK(c != 0 && c->intent_count == 0u);
        }
        /* The stored name is bounded by QCOM_GLINK_NAME. */
        std::memset(long_name, 'n', sizeof(long_name));
        long_name[sizeof(long_name) - 1u] = 0;
        {
            QcomGlink one;
            QcomGlinkChannel *c;

            qcom_glink_init(&one, tx, rx, 0, 0);
            c = qcom_glink_channel(&one, long_name, 0u, 0u, 0, &client, 0, 0u);
            CHECK(c != 0);
            CHECK(std::strlen(c->name) == QCOM_GLINK_NAME - 1u);
        }
    }
}

/* ================================================================ QMP */

static UINT32 g_qmp[0x400u / 4u];
static UINT32 g_qmp_kicks;

static void qmp_kick(void *context)
{
    ++*(UINT32 *)context;
}

/* Descriptor: magic, version, features at words 0..2; the peer's link/ack/channel/ack at
 * 3..6; ours at 9..12; our mailbox size and offset at 13/14. */
static void qmp_build(UINT32 *ram, BOOL open)
{
    std::memset(ram, 0, 0x400u);
    ram[0] = QCOM_QMP_MAGIC;
    ram[1] = QCOM_QMP_VERSION;
    ram[2] = 0u;
    ram[13] = 0x100u; /* mailbox size */
    ram[14] = 0x40u;  /* mailbox offset */
    if (open) {
        ram[9] = QCOM_QMP_UP;
        ram[10] = QCOM_QMP_UP;
        ram[11] = QCOM_QMP_UP;
        ram[5] = QCOM_QMP_UP;
        ram[12] = QCOM_QMP_UP;
    }
}

static void test_qmp(void)
{
    QcomQmp qmp;
    QcomQmpProbe probe;
    UINT32 snapshot[32];
    CHAR8 long_text[120];
    UINT32 i;

    SECTION("QMP: the descriptor probe writes nothing");
    CHECK(QCOM_QMP_MAGIC == 0x4d41494cu);
    CHECK(QCOM_QMP_MESSAGE == 0x64u);
    qmp_build(g_qmp, 0);
    std::memcpy(snapshot, g_qmp, sizeof(snapshot));
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == 0);
    CHECK(std::memcmp(snapshot, g_qmp, sizeof(snapshot)) == 0);
    CHECK(probe.magic == QCOM_QMP_MAGIC);
    CHECK(probe.version == QCOM_QMP_VERSION);
    CHECK(probe.box_offset == 0x40u);
    CHECK(probe.box_size == 0x100u);
    CHECK(probe.open == 0u);
    CHECK(probe.link_up == 0u && probe.channel_up == 0u);
    qmp_build(g_qmp, 1);
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == 0);
    CHECK(probe.open == 1u);

    /* Malformed descriptors. */
    CHECK(qcom_qmp_probe(0, 0x400u, &probe) == QcomQmpBadDescriptor);
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, 0) == QcomQmpBadDescriptor);
    CHECK(qcom_qmp_probe(g_qmp, 0x40u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);
    g_qmp[0] = 0u;
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);
    g_qmp[1] = 2u;
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);
    g_qmp[14] = 0x41u; /* mailbox not word aligned */
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);
    g_qmp[14] = 0x20u; /* mailbox overlaps the descriptor */
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);
    g_qmp[13] = 0x40u; /* mailbox smaller than one message */
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);
    g_qmp[13] = 0x400u; /* mailbox runs past the RAM */
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);

    SECTION("QMP: the link and channel handshake");
    qmp_build(g_qmp, 0);
    g_qmp_kicks = 0u;
    qcom_qmp_init(&qmp, g_qmp, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_is_open(&qmp) == 0);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpLinkWait);
    CHECK(g_qmp[9] == QCOM_QMP_UP);
    CHECK(g_qmp[4] == g_qmp[3]); /* we ack the peer's link state */
    CHECK(g_qmp_kicks == 1u);

    g_qmp[10] = QCOM_QMP_UP; /* the peer acknowledges the link */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpChannelWait);
    CHECK(g_qmp[11] == QCOM_QMP_UP);
    CHECK(g_qmp_kicks == 2u);
    g_qmp[5] = QCOM_QMP_UP; /* the peer's channel */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpAckWait);
    CHECK(g_qmp[6] == QCOM_QMP_UP);
    g_qmp[12] = QCOM_QMP_UP; /* the peer acknowledges ours */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    CHECK(qcom_qmp_is_open(&qmp) == 1);
    CHECK(qcom_qmp_is_open(0) == 0);
    /* Stepping an open link is a no-op. */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    CHECK(g_qmp_kicks == 3u);

    SECTION("QMP: one text message at a time");
    CHECK(qcom_qmp_send(&qmp, "{class: image, res: load_state, name: peer, val: on}") ==
          QcomQmpSending);
    CHECK(g_qmp[0x40u / 4u] == QCOM_QMP_MESSAGE);
    CHECK(g_qmp[0x40u / 4u + 1u] ==
          ((UINT32)'{' | (UINT32)'c' << 8 | (UINT32)'l' << 16 | (UINT32)'a' << 24));
    CHECK(qcom_qmp_is_open(&qmp) == 0);
    /* The mailbox is still busy: a second message is refused, and the state machine waits
     * for the peer to take the first one (the owner's timeout decides to abandon). */
    CHECK(qcom_qmp_send(&qmp, "second") == QcomQmpBusy);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpSending);
    g_qmp[0x40u / 4u] = 0u; /* the peer took it */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    CHECK(qcom_qmp_is_open(&qmp) == 1);

    /* Over-long messages are refused before anything is written. */
    for (i = 0u; i < sizeof(long_text) - 1u; ++i) {
        long_text[i] = 'x';
    }
    long_text[sizeof(long_text) - 1u] = 0;
    CHECK(qcom_qmp_send(&qmp, long_text) == QcomQmpTooLong);
    CHECK(g_qmp[0x40u / 4u] == 0u);
    /* Exactly the limit minus the terminator fits. */
    long_text[QCOM_QMP_MESSAGE - 1u] = 0;
    CHECK(qcom_qmp_send(&qmp, long_text) == QcomQmpSending);
    g_qmp[0x40u / 4u] = 0u;
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    /* Abandoning a send clears the mailbox and reopens the channel. */
    CHECK(qcom_qmp_send(&qmp, "short") == QcomQmpSending);
    qcom_qmp_abandon(&qmp);
    CHECK(qcom_qmp_is_open(&qmp) == 1);
    CHECK(g_qmp[0x40u / 4u] == 0u);
    qcom_qmp_abandon(&qmp); /* nothing pending: no effect */
    CHECK(qcom_qmp_is_open(&qmp) == 1);

    /* Argument checks. */
    CHECK(qcom_qmp_send(0, "x") == QcomQmpBusy);
    CHECK(qcom_qmp_send(&qmp, 0) == QcomQmpBusy);
    qcom_qmp_init(&qmp, 0, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpBadDescriptor);
    CHECK(qcom_qmp_send(&qmp, "x") == QcomQmpBusy);
    qcom_qmp_init(0, g_qmp, 0x400u, 0, 0);
    qcom_qmp_abandon(0);

    SECTION("QMP: a channel a previous boot stage left open is adopted");
    qmp_build(g_qmp, 1);
    g_qmp_kicks = 0u;
    qcom_qmp_init(&qmp, g_qmp, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    CHECK(g_qmp_kicks == 0u); /* nothing written, nothing rung */

    /* A descriptor that cannot be used stops in QcomQmpBadDescriptor and stays there. */
    qmp_build(g_qmp, 0);
    g_qmp[14] = 0x20u;
    qcom_qmp_init(&qmp, g_qmp, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpBadDescriptor);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpBadDescriptor);
}

/* ================================================== SMEM hardware mutex (TCSR) */

/* One TCSR block, with the SMEM lock at base + 0x1000 * 3. The fake delay callback is how the
 * "another processor releases it a few spins later" and "the owner never releases it" cases are
 * driven without sleeping.
 */
alignas(8) static UINT8 g_tcsr[0x5000u]; /* five lock words, index 3 = SMEM */
static UINT32 g_tcsr_delays;
static UINT32 g_tcsr_release_on_delay; /* 0 = never */

static volatile UINT32 *tcsr_word(UINT32 index)
{
    return reinterpret_cast<volatile UINT32 *>(g_tcsr +
                                               (UINTN)QCOM_TCSR_MUTEX_STRIDE * (UINTN)index);
}

static void tcsr_delay(UINT32 usec)
{
    (VOID)usec;
    ++g_tcsr_delays;
    if (g_tcsr_release_on_delay != 0u && g_tcsr_delays == g_tcsr_release_on_delay) {
        *tcsr_word(QCOM_TCSR_MUTEX_SMEM) &= ~QCOM_TCSR_MUTEX_BIT;
    }
}

static void test_smem_hw_lock(void)
{
    volatile UINT8 *const base = g_tcsr;
    UINT32 waits;

    SECTION("SMEM: the TCSR hardware mutex");
    CHECK(QCOM_TCSR_MUTEX_STRIDE == 0x1000u);
    CHECK(QCOM_TCSR_MUTEX_SMEM == 3u);
    CHECK(QCOM_TCSR_MUTEX_BIT == 1u);
    CHECK(QCOM_TCSR_MUTEX_TRIES == 1000u);
    CHECK(QCOM_TCSR_MUTEX_DELAY_US == 20u);

    std::memset(g_tcsr, 0, sizeof(g_tcsr));
    g_tcsr_delays = 0u;
    g_tcsr_release_on_delay = 0u;

    /* Immediate acquire: the bit is free, so no delay is issued and the first spin wins. */
    waits = 0xffffffffu;
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 4u,
                            QCOM_TCSR_MUTEX_DELAY_US, tcsr_delay, &waits) == 1);
    CHECK((*tcsr_word(QCOM_TCSR_MUTEX_SMEM) & QCOM_TCSR_MUTEX_BIT) != 0u);
    CHECK(waits == 0u);
    CHECK(g_tcsr_delays == 0u);
    /* Stride * index addressing: only the SMEM register changed, no other lock word was touched. */
    CHECK(*tcsr_word(0u) == 0u);
    CHECK(*tcsr_word(1u) == 0u);
    CHECK(*tcsr_word(2u) == 0u);
    CHECK(*tcsr_word(4u) == 0u);
    qcom_smem_hw_unlock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM);
    CHECK((*tcsr_word(QCOM_TCSR_MUTEX_SMEM) & QCOM_TCSR_MUTEX_BIT) == 0u);

    /* Unlock clears only the mutex bit; the other 31 bits of the register are the other locks. */
    *tcsr_word(QCOM_TCSR_MUTEX_SMEM) = 0xAAAAAAu;
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 1u, 0u, 0, 0) ==
          1);
    CHECK(*tcsr_word(QCOM_TCSR_MUTEX_SMEM) == (0xAAAAAAu | QCOM_TCSR_MUTEX_BIT));
    qcom_smem_hw_unlock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM);
    CHECK(*tcsr_word(QCOM_TCSR_MUTEX_SMEM) == 0xAAAAAAu);

    /* Delayed acquire: somebody holds it for two spins. The delay counter is the proof that the
     * wait really happened, and *waits_out reports which spin succeeded. */
    *tcsr_word(QCOM_TCSR_MUTEX_SMEM) = QCOM_TCSR_MUTEX_BIT;
    g_tcsr_delays = 0u;
    g_tcsr_release_on_delay = 3u;
    waits = 0xffffffffu;
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 8u, 20u,
                            tcsr_delay, &waits) == 1);
    CHECK(g_tcsr_delays == 3u);
    CHECK(waits == 3u); /* the fourth read found it free */
    qcom_smem_hw_unlock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM);

    /* Timeout: the bit stays taken, so every try misses and the call reports failure without
     * writing *waits_out. The register still belongs to the other owner. */
    *tcsr_word(QCOM_TCSR_MUTEX_SMEM) = QCOM_TCSR_MUTEX_BIT;
    g_tcsr_delays = 0u;
    g_tcsr_release_on_delay = 0u;
    waits = 0xdeadbeefu;
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 4u, 20u,
                            tcsr_delay, &waits) == 0);
    CHECK(g_tcsr_delays == 4u);
    CHECK(waits == 0xdeadbeefu);
    CHECK(*tcsr_word(QCOM_TCSR_MUTEX_SMEM) == QCOM_TCSR_MUTEX_BIT);

    /* Arguments: no base, no tries, and a NULL delay callback are all refused/no-ops rather than
     * a fault. A NULL delay with a free lock still acquires on the first read. */
    CHECK(qcom_smem_hw_lock(0, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 4u, 20u, tcsr_delay,
                            0) == 0);
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 0u, 20u,
                            tcsr_delay, 0) == 0);
    *tcsr_word(QCOM_TCSR_MUTEX_SMEM) = 0u;
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 1u, 0u, 0, 0) ==
          1);
    qcom_smem_hw_unlock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM);
    CHECK(qcom_smem_hw_lock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM, 1u, 0u, tcsr_delay,
                            0) == 1);
    qcom_smem_hw_unlock(0, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM); /* inert */
    qcom_smem_hw_unlock(base, QCOM_TCSR_MUTEX_STRIDE, QCOM_TCSR_MUTEX_SMEM);
    CHECK(*tcsr_word(QCOM_TCSR_MUTEX_SMEM) == 0u);
}

/* ==================================================== SMEM crash reason (global) */

/* The crash reason lives in the GLOBAL partition (host0 == host1 == 0xfffe) as item 423; the
 * strings are what the ADSP firmware leaves behind after a fatal fault.
 */
static void test_smem_crash_reason(void)
{
    QcomSmem smem;
    QcomSmemPartition global;
    UINT32 offset = 0u;
    UINT32 size = 0u;
    UINT32 raw = 0xffffffffu;
    CHAR8 out[48];

    SECTION("SMEM: crash reason from the global partition");
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, QCOM_SMEM_HOST_GLOBAL,
               QCOM_SMEM_HOST_GLOBAL, 8u);
    smem.base = g_smem;
    smem.size = SMEM_BYTES;
    CHECK(qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ==
          QcomSmemOk);
    CHECK(qcom_smem_alloc(&smem, &global, 423u, 32u) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &global, 423u, &offset, &size) == QcomSmemOk);
    CHECK(size == 32u);

    /* Present, NUL-terminated, 32-byte item. */
    std::memset(out, 0x7f, sizeof(out));
    std::memset(g_smem + offset, 0, size);
    std::memcpy(g_smem + offset, "SIGSEGV at 0x1234", 17u);
    raw = 0xffffffffu;
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, sizeof(out), &raw) == 1);
    CHECK(std::strcmp(out, "SIGSEGV at 0x1234") == 0);
    CHECK(raw == 32u); /* the item's byte length, not the string length */

    /* Non-printable bytes are folded to '.', so an unknown build cannot put control sequences on
     * the console; every other byte is preserved. */
    std::memset(g_smem + offset, 0, size);
    g_smem[offset + 0u] = 'A';
    g_smem[offset + 1u] = 0x01u;
    g_smem[offset + 2u] = 'B';
    g_smem[offset + 3u] = 0x7fu;
    g_smem[offset + 4u] = 0x80u;
    g_smem[offset + 5u] = 'C';
    g_smem[offset + 6u] = 0u;
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, sizeof(out), &raw) == 1);
    CHECK(std::strcmp(out, "A.B..C") == 0);

    /* A string longer than the caller's buffer is truncated to cap - 1 and still NUL-terminated;
     * the raw size keeps saying how much the item holds. */
    std::memset(g_smem + offset, 'Z', size);
    raw = 0u;
    std::memset(out, 0x7f, sizeof(out));
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, 8u, &raw) == 1);
    CHECK(std::strcmp(out, "ZZZZZZZ") == 0);
    CHECK(raw == 32u);

    /* An item that exists but starts with NUL is not a crash reason; the length is still known. */
    std::memset(g_smem + offset, 0, size);
    raw = 0xffffffffu;
    out[0] = 'x';
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, sizeof(out), &raw) == 0);
    CHECK(out[0] == 0);
    CHECK(raw == 32u);

    /* Absent item: no string, raw size 0, output cleared. */
    raw = 0xffffffffu;
    out[0] = 'x';
    CHECK(qcom_smem_crash_reason(&smem, 424u, out, sizeof(out), &raw) == 0);
    CHECK(out[0] == 0);
    CHECK(raw == 0u);

    /* Argument checks: null smem/out/cap and a NULL raw pointer are tolerated. */
    raw = 0xffffffffu;
    CHECK(qcom_smem_crash_reason(0, 423u, out, sizeof(out), &raw) == 0);
    CHECK(raw == 0u);
    CHECK(qcom_smem_crash_reason(&smem, 423u, 0, sizeof(out), 0) == 0);
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, 0u, 0) == 0);
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, sizeof(out), 0) == 0);

    /* It reads the GLOBAL partition only: the same item id in the APPS<->ADSP partition is not a
     * crash reason. */
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &global) == QcomSmemOk);
    CHECK(qcom_smem_alloc(&smem, &global, 423u, 32u) == QcomSmemOk);
    raw = 0xffffffffu;
    CHECK(qcom_smem_crash_reason(&smem, 423u, out, sizeof(out), &raw) == 0);
    CHECK(raw == 0u);
}

/* ============================================= SMP2P inbound item in SMEM */

/* qcom_smp2p_read_smem_entry() is the survey's whole "read slave-kernel without owning the
 * item" path: locate the item, validate its magic/version/pids, then read one named entry.
 */
static void test_smp2p_read_smem_entry(void)
{
    QcomSmem smem;
    QcomSmemPartition part;
    UINT32 offset = 0u;
    UINT32 size = 0u;
    UINT32 bits = 0u;
    UINT32 out_offset = 0u;
    UINT32 out_size = 0u;

    SECTION("SMP2P: read slave-kernel from a published SMEM item");
    smem_build(g_smem, SMEM_BYTES, SMEM_PART, SMEM_PART_SZ, 0u, 2u, 8u);
    smem.base = g_smem;
    smem.size = SMEM_BYTES;
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(qcom_smem_alloc(&smem, &part, 443u, QCOM_SMP2P_ITEM_BYTES) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &part, 443u, &offset, &size) == QcomSmemOk);
    CHECK(offset % 4u == 0u); /* the item layout is 32-bit words */
    CHECK(size == QCOM_SMP2P_ITEM_BYTES);
    smp_build_in(reinterpret_cast<UINT32 *>(g_smem + offset), 0u, 2u,
                 SMP_BIT_READY | SMP_BIT_FATAL, 0u);

    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 0u, 2u, "slave-kernel", &bits,
                                     &out_offset, &out_size) == 1);
    CHECK(bits == (SMP_BIT_READY | SMP_BIT_FATAL));
    CHECK(out_offset == offset);
    CHECK(out_size == QCOM_SMP2P_ITEM_BYTES);

    /* The offset/size outputs are optional; bits is not. */
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 0u, 2u, "slave-kernel", &bits, 0, 0) ==
          1);
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 0u, 2u, "slave-kernel", 0, 0, 0) == 0);

    /* The pids must be the pair the remote wrote (its own as local, ours as remote). */
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 0u, 3u, "slave-kernel", &bits, 0, 0) ==
          0);
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 1u, 2u, "slave-kernel", &bits, 0, 0) ==
          0);

    /* Unknown entry name, unknown item, and a NULL argument anywhere in the contract. */
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 0u, 2u, "master-kernel", &bits, 0, 0) ==
          0);
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 444u, 0u, 2u, "slave-kernel", &bits, 0, 0) ==
          0);
    CHECK(qcom_smp2p_read_smem_entry(0, &part, 443u, 0u, 2u, "slave-kernel", &bits, 0, 0) == 0);
    CHECK(qcom_smp2p_read_smem_entry(&smem, 0, 443u, 0u, 2u, "slave-kernel", &bits, 0, 0) == 0);
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 443u, 0u, 2u, 0, &bits, 0, 0) == 0);

    /* An item too short for the SMP2P layout is refused before the header is read. */
    CHECK(qcom_smem_alloc(&smem, &part, 444u, 16u) == QcomSmemOk);
    CHECK(qcom_smp2p_read_smem_entry(&smem, &part, 444u, 0u, 2u, "slave-kernel", &bits, 0, 0) ==
          0);
}

/* ================================================ QMP blocking sender */

static UINT32 g_qmp_now;
static UINT32 g_qmp_sleeps;
static UINT32 g_qmp_poll_calls;
static UINT32 g_qmp_peer_takes;

static UINT32 qmp_now_ms(void *context)
{
    (VOID)context;
    return g_qmp_now++;
}

static void qmp_sleep_ms(void *context, UINT32 ms)
{
    (VOID)context;
    ++g_qmp_sleeps;
    g_qmp_now += ms;
}

/* Emulates the AOP at the other end: acknowledge each handshake word once we have published it,
 * and (when g_qmp_peer_takes) consume the message by clearing the mailbox length word.
 */
static void qmp_peer_poll(void *context)
{
    (VOID)context;
    ++g_qmp_poll_calls;
    if (g_qmp[9] == QCOM_QMP_UP) g_qmp[10] = QCOM_QMP_UP;
    if (g_qmp[11] == QCOM_QMP_UP) g_qmp[5] = QCOM_QMP_UP;
    if (g_qmp[6] == QCOM_QMP_UP) g_qmp[12] = QCOM_QMP_UP;
    if (g_qmp_peer_takes != 0u && g_qmp[0x40u / 4u] == QCOM_QMP_MESSAGE) {
        g_qmp[0x40u / 4u] = 0u;
    }
}

static void qmp_opts_init(QcomQmpSendOpts *opts, UINT32 open_timeout, UINT32 send_timeout,
                          BOOL skip_if_open)
{
    std::memset(opts, 0, sizeof(*opts));
    opts->kick = qmp_kick;
    opts->poll = qmp_peer_poll;
    opts->now_ms = qmp_now_ms;
    opts->sleep_ms = qmp_sleep_ms;
    opts->context = &g_qmp_kicks;
    opts->open_timeout_ms = open_timeout;
    opts->send_timeout_ms = send_timeout;
    opts->skip_if_open = skip_if_open;
}

static void qmp_reset_counters(void)
{
    g_qmp_now = 0u;
    g_qmp_sleeps = 0u;
    g_qmp_poll_calls = 0u;
    g_qmp_kicks = 0u;
}

static void test_qmp_send_blocking(void)
{
    QcomQmpSendOpts opts;
    BOOL was_open = 1;
    UINT32 magic = 0u;
    UINT32 snapshot[32];

    SECTION("QMP: blocking send on a fresh mailbox");
    qmp_build(g_qmp, 0);
    qmp_reset_counters();
    g_qmp_peer_takes = 1u;
    qmp_opts_init(&opts, 1000u, 1000u, 0);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "hello", &opts, &was_open, &magic) == 0);
    CHECK(was_open == 0);
    CHECK(magic == QCOM_QMP_MAGIC);
    /* The handshake really ran (kicks) and the message went into the mailbox and was taken. */
    CHECK(g_qmp_kicks >= 4u);
    CHECK(g_qmp_poll_calls != 0u);
    CHECK(g_qmp[0x40u / 4u] == 0u);
    CHECK(g_qmp[0x40u / 4u + 1u] ==
          ((UINT32)'h' | (UINT32)'e' << 8 | (UINT32)'l' << 16 | (UINT32)'l' << 24));
    CHECK(g_qmp[0x40u / 4u + 2u] == (UINT32)'o');

    SECTION("QMP: skip_if_open adopts an open channel without touching it");
    qmp_build(g_qmp, 1);
    std::memcpy(snapshot, g_qmp, sizeof(snapshot));
    qmp_reset_counters();
    g_qmp_peer_takes = 1u;
    was_open = 0;
    magic = 0u;
    qmp_opts_init(&opts, 1000u, 1000u, 1);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "hello", &opts, &was_open, &magic) == 0);
    CHECK(was_open == 1);
    CHECK(magic == QCOM_QMP_MAGIC);
    /* Nothing written, nothing rung, and the clock never consulted: read-only adoption. */
    CHECK(std::memcmp(snapshot, g_qmp, sizeof(snapshot)) == 0);
    CHECK(g_qmp_kicks == 0u);
    CHECK(g_qmp_now == 0u);
    CHECK(g_qmp_poll_calls == 0u);

    /* skip_if_open only skips when the channel is ALREADY open: a fresh mailbox still completes
     * the handshake and sends, reporting was_open = 0. */
    qmp_build(g_qmp, 0);
    qmp_reset_counters();
    g_qmp_peer_takes = 1u;
    was_open = 1;
    qmp_opts_init(&opts, 1000u, 1000u, 1);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "x", &opts, &was_open, &magic) == 0);
    CHECK(was_open == 0);
    CHECK(g_qmp_kicks >= 4u);

    /* With skip_if_open = FALSE an already-open channel is adopted and the message is written. */
    qmp_build(g_qmp, 1);
    qmp_reset_counters();
    g_qmp_peer_takes = 1u;
    was_open = 0;
    qmp_opts_init(&opts, 1000u, 1000u, 0);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "adopt", &opts, &was_open, &magic) == 0);
    CHECK(was_open == 1);
    CHECK(g_qmp[0x40u / 4u + 1u] ==
          ((UINT32)'a' | (UINT32)'d' << 8 | (UINT32)'o' << 16 | (UINT32)'p' << 24));

    SECTION("QMP: a send the peer never takes times out and abandons");
    qmp_build(g_qmp, 0);
    qmp_reset_counters();
    g_qmp_peer_takes = 0u; /* the handshake is answered, the message is never consumed */
    qmp_opts_init(&opts, 1000u, 4u, 0);
    was_open = 1;
    magic = 0u;
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "stuck", &opts, &was_open, &magic) ==
          QCOM_QMP_TIMEOUT);
    CHECK(was_open == 0);
    CHECK(magic == QCOM_QMP_MAGIC); /* the handshake did open */
    CHECK(g_qmp[0x40u / 4u] == 0u); /* abandoned: the mailbox is clear again */
    CHECK(g_qmp_sleeps != 0u);

    /* A handshake the peer never answers times out too, with no magic and no mailbox write. */
    qmp_build(g_qmp, 0);
    qmp_reset_counters();
    g_qmp_peer_takes = 1u;
    qmp_opts_init(&opts, 4u, 1000u, 0);
    opts.poll = 0; /* nobody answers */
    was_open = 1;
    magic = 0xffffffffu;
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "x", &opts, &was_open, &magic) ==
          QCOM_QMP_TIMEOUT);
    CHECK(was_open == 0);
    CHECK(magic == 0u);
    CHECK(g_qmp[0x40u / 4u] == 0u);

    /* Argument checks: missing RAM, text, opts or the mandatory clock fail before any write. */
    qmp_reset_counters();
    qmp_opts_init(&opts, 1000u, 1000u, 0);
    CHECK(qcom_qmp_send_blocking(0, 0x400u, "x", &opts, &was_open, &magic) ==
          QcomQmpBadDescriptor);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, 0, &opts, &was_open, &magic) ==
          QcomQmpBadDescriptor);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "x", 0, &was_open, &magic) ==
          QcomQmpBadDescriptor);
    opts.now_ms = 0;
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "x", &opts, &was_open, &magic) ==
          QcomQmpBadDescriptor);
    /* was_open_out and magic_out are optional. */
    qmp_build(g_qmp, 1);
    g_qmp_peer_takes = 1u;
    qmp_opts_init(&opts, 1000u, 1000u, 1);
    CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, "x", &opts, 0, 0) == 0);

    /* A message that cannot fit is refused with QcomQmpTooLong after the channel opens. */
    {
        CHAR8 too_long[QCOM_QMP_MESSAGE + 4u];

        std::memset(too_long, 'x', sizeof(too_long));
        too_long[sizeof(too_long) - 1u] = 0;
        /* A closed mailbox is opened first, so the length check is the one that refuses. */
        qmp_build(g_qmp, 0);
        g_qmp_peer_takes = 1u;
        qmp_opts_init(&opts, 1000u, 1000u, 0);
        CHECK(qcom_qmp_send_blocking(g_qmp, 0x400u, too_long, &opts, 0, 0) ==
              QcomQmpTooLong);
        CHECK(g_qmp[0x40u / 4u] == 0u);
    }
}

int main(void)
{
    test_smem();
    test_smp2p();
    test_glink();
    test_glink_pending_open();
    test_qmp();
    test_smem_hw_lock();
    test_smem_crash_reason();
    test_smp2p_read_smem_entry();
    test_qmp_send_blocking();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
