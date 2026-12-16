/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the dagu M2 audio protocol/storage cores.
 *
 * Covers SMEM (TOC, APPS<->ADSP partition, item allocation), SMP2P (layout, inbound
 * slave-kernel bits, Phase B writes), AOSS QMP (read-only probe, handshake state machine,
 * message send), the ELF32 MDT relocation math against a 37 MiB carveout, a synthetic
 * FAT32 volume (4096-byte sectors, fragmented multi-cluster chain, LFN) and a synthetic
 * FAT16 volume (512-byte sectors, fixed root, small clusters).
 *
 * When the retail NON-HLOS image is present it is mounted read-only through DaguFatFs and
 * the real image/adsp.mdt + image/adsp.b00..b18 are checked against the numbers measured
 * on the device image.
 *
 * Build (macOS): clang -std=c99 ... for the .c units, then clang++ -std=c++17 for this
 * file with the same -Wall -Wextra -Werror. No framework, no allocation in the cores. */
#include "DaguAudioBoard.h"
/* The five protocol/storage cores are package/_Qcom and package/Common/fs as of Wave 2 (the private
 * copies under Media/Audio/ipc + storage are gone), included the way the archive compiles them. */
#include "soc/Qcom/scm/QcomScm.h"
#include "soc/Qcom/scm/QcomMdt.h"
#include "soc/Qcom/ipc/QcomSmem.h"
#include "soc/Qcom/ipc/QcomSmp2p.h"
#include "soc/Qcom/ipc/QcomQmp.h"
#include "core/Common/fs/DaguFatFs.h"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

static UINT16 rd16(const UINT8 *p)
{
    return (UINT16)((UINT16)p[0] | (UINT16)p[1] << 8);
}

static UINT32 rd32(const UINT8 *p)
{
    return (UINT32)rd16(p) | (UINT32)rd16(p + 2) << 16;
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
    p[3] = (UINT8)((v >> 24) & 0xffu);
}

static UINT8 pattern(UINT64 position)
{
    return (UINT8)((position * 31u + 7u) & 0xffu);
}

/* ------------------------------------------------------------------ board */

static void test_board_constants(void)
{
    SECTION("board constants");
    CHECK(DAGU_ADSP_CARVEOUT_PHYS == 0x8bb00000ull);
    CHECK(DAGU_ADSP_CARVEOUT_SIZE == 0x2500000ull);
    CHECK(DAGU_ADSP_CARVEOUT_END == 0x8e000000ull);
    CHECK(DAGU_ADSP_PAS_ID == 1u);
    CHECK(DAGU_ADSP_SSCTL == 0x14u);
    CHECK(DAGU_ADSP_SMMU_SID == 0x1801u);
    CHECK(DAGU_ADSP_SMMU_SID_MASK == 0x0fu);
    CHECK(DAGU_IPCC_INTID == 261u);
    CHECK(DAGU_SMEM_PHYS == 0x80900000ull);
    CHECK(DAGU_SMEM_SIZE == 0x200000ull);
    CHECK(DAGU_TCSR_MUTEX_SMEM_PHYS == 0x1f43000ull);
    CHECK(DAGU_ADSP_RSC_TCS_INDEX == 1u);
    CHECK(DAGU_SMP2P_ITEM_OUT == 429u);
    CHECK(DAGU_SMP2P_ITEM_IN == 443u);
    CHECK(DAGU_SMEM_ITEM_ADSP_CRASH == 423u);
    CHECK(DAGU_GLINK_ITEM_DESC == 478u);
    CHECK(DAGU_GLINK_ITEM_TX == 479u);
    CHECK(DAGU_GLINK_ITEM_RX == 480u);
    CHECK(DAGU_TDM_TERT_RX0_DAI == 0x9020u);
    CHECK(DAGU_TDM_TERT_RX1_DAI == 0x9022u);
    CHECK(DAGU_AUDIO_MASK_ADSP_SURVEY == 1u);
    CHECK(DAGU_AUDIO_MASK_AMP_PROBE == 2u);
    CHECK(DAGU_AUDIO_MASK_ADSP_BOOT == 4u);
    CHECK(DAGU_AUDIO_MASK_HAL == 8u);

    CHECK(QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE) == 0x42000201u);
    CHECK(QcomScmFn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_RESET) == 0x42000205u);
    CHECK(QcomScmArgs(4u, QCOM_SCM_VAL, QCOM_SCM_RO, QCOM_SCM_RW) == 0x244u);
    CHECK(QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P) == 0x00030002u);
}

/* ------------------------------------------------------------------- SMEM */

static UINT8 g_smem[2u * 1024u * 1024u];

static void smem_build(UINT8 *base, UINT32 size)
{
    const UINT32 toc = size - 0x1000u;
    const UINT32 part = 0x1000u;
    const UINT32 part_size = 0x2000u;
    UINT32 entry;

    std::memset(base, 0, size);
    wr32(base + toc, 0x434f5424u);   /* "$TOC" */
    wr32(base + toc + 4u, 1u);
    wr32(base + toc + 8u, 1u);
    entry = toc + 32u;
    wr32(base + entry, part);
    wr32(base + entry + 4u, part_size);
    wr32(base + entry + 12u, 0u | 2u << 16); /* hosts 0 (APPS) and 2 (ADSP) */
    wr32(base + entry + 16u, 0u);
    wr32(base + part, 0x54525024u);  /* "$PRT" */
    wr32(base + part + 4u, 0u | 2u << 16);
    wr32(base + part + 8u, part_size);
    wr32(base + part + 12u, 32u);
    wr32(base + part + 16u, part_size);
}

static void test_smem(void)
{
    QcomSmem smem;
    QcomSmemPartition part;
    UINT32 offset = 0u, size = 0u;

    SECTION("SMEM");
    smem.base = g_smem;
    smem.size = sizeof(g_smem);
    smem_build(g_smem, sizeof(g_smem));

    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemOk);
    CHECK(part.offset == 0x1000u);
    CHECK(part.size == 0x2000u);
    CHECK(part.cacheline == 8u);
    CHECK(part.host0 == 0u && part.host1 == 2u);
    CHECK(qcom_smem_partition(&smem, 0u, 3u, &part) == QcomSmemNoPartition);
    CHECK(qcom_smem_partition(&smem, 2u, 0u, &part) == QcomSmemOk); /* both host orders */

    /* Missing item, then allocation of the ADSP SMP2P outbound item. */
    CHECK(qcom_smem_find(&smem, &part, DAGU_SMP2P_ITEM_OUT, &offset, &size) == QcomSmemMissing);
    CHECK(qcom_smem_alloc(&smem, &part, DAGU_SMP2P_ITEM_OUT, 0x100u) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &part, DAGU_SMP2P_ITEM_OUT, &offset, &size) == QcomSmemOk);
    CHECK(offset == 0x1030u);
    CHECK(size == 0x100u);
    CHECK(qcom_smem_alloc(&smem, &part, DAGU_SMP2P_ITEM_OUT, 0x100u) == QcomSmemExists);
    CHECK(qcom_smem_alloc(&smem, &part, DAGU_SMP2P_ITEM_IN, 0x40u) == QcomSmemOk);
    CHECK(qcom_smem_find(&smem, &part, DAGU_SMP2P_ITEM_IN, &offset, &size) == QcomSmemOk);
    CHECK(offset == 0x1140u);
    CHECK(size == 0x40u);
    CHECK(qcom_smem_alloc(&smem, &part, 477u, 0u) == QcomSmemNoSpace);

    /* The data area is writable and reads back. */
    qcom_smem_write32(&smem, offset, 0xdeadbeefu);
    CHECK(qcom_smem_read32(&smem, offset) == 0xdeadbeefu);

    /* Corrupt TOC and a bad table size. */
    wr32(g_smem + sizeof(g_smem) - 0x1000u, 0u);
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem_build(g_smem, sizeof(g_smem));
    smem.size = 0x1000u;
    CHECK(qcom_smem_partition(&smem, 0u, 2u, &part) == QcomSmemNoTable);
    smem.size = sizeof(g_smem);
    CHECK(qcom_smem_find(&smem, &part, 1u, &offset, &size) == QcomSmemMissing);
}

/* ------------------------------------------------------------------ SMP2P */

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

static void smp_build_in(UINT32 *in, UINT16 local, UINT16 remote, UINT32 bits)
{
    std::memset(in, 0, QCOM_SMP2P_ITEM_BYTES);
    in[0] = QCOM_SMP2P_MAGIC;
    in[1] = QCOM_SMP2P_VERSION | (QCOM_SMP2P_FEATURE_SSR_ACK << 8);
    in[2] = (UINT32)remote | (UINT32)local << 16;
    in[3] = QCOM_SMP2P_MAX_ENTRIES | 1u << 16;
    in[4] = 0u;
    smp_set_name(in, 0u, DAGU_SMP2P_ENTRY_IN, bits);
}

static void test_smp2p(void)
{
    QcomSmp2p smp;
    UINT32 value = 0u, changed = 0u, bits = 0u;
    INT32 index;

    SECTION("SMP2P");
    std::memset(&smp, 0, sizeof(smp));
    g_smp_kicks = 0u;
    qcom_smp2p_init_out(&smp, g_smp_out, 0u, 2u);
    CHECK(g_smp_out[0] == QCOM_SMP2P_MAGIC);
    CHECK(g_smp_out[1] == (QCOM_SMP2P_VERSION | QCOM_SMP2P_FEATURE_SSR_ACK << 8));
    CHECK(g_smp_out[2] == (0u | 2u << 16));
    CHECK(g_smp_out[3] == QCOM_SMP2P_MAX_ENTRIES);

    index = qcom_smp2p_add_entry(&smp, DAGU_SMP2P_ENTRY_OUT);
    CHECK(index == 0);
    CHECK((g_smp_out[3] >> 16) == 1u);
    CHECK(qcom_smp2p_update(&smp, index, DAGU_SMP2P_BIT_READY, DAGU_SMP2P_BIT_READY) == 1);
    CHECK(qcom_smp2p_update(&smp, index, DAGU_SMP2P_BIT_READY, DAGU_SMP2P_BIT_READY) == 0);
    CHECK(qcom_smp2p_out_value(&smp, index) == DAGU_SMP2P_BIT_READY);

    /* Phase B raise/clear rings the doorbell only on a change. */
    CHECK(qcom_smp2p_raise(&smp, index, DAGU_SMP2P_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 1);
    CHECK(g_smp_kicks == 1u);
    CHECK(qcom_smp2p_raise(&smp, index, DAGU_SMP2P_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 0);
    CHECK(g_smp_kicks == 1u);
    CHECK(qcom_smp2p_clear(&smp, index, DAGU_SMP2P_BIT_HANDOVER, smp_kick, &g_smp_kicks) == 1);
    CHECK(g_smp_kicks == 2u);

    /* Inbound item: validate and read the slave-kernel bits. */
    smp_build_in(g_smp_in, 0u, 2u, DAGU_SMP2P_BIT_READY | DAGU_SMP2P_BIT_FATAL);
    smp.in = g_smp_in;
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pOk);
    CHECK(qcom_smp2p_find_in(&smp, DAGU_SMP2P_ENTRY_IN) == 0);
    CHECK(qcom_smp2p_in_bits(&smp, DAGU_SMP2P_ENTRY_IN,
                             DAGU_SMP2P_BIT_READY | DAGU_SMP2P_BIT_HANDOVER, &bits) == QcomSmp2pOk);
    CHECK(bits == DAGU_SMP2P_BIT_READY);
    CHECK(qcom_smp2p_in_bits(&smp, "not-there", 0xffffffffu, &bits) == QcomSmp2pMissing);

    /* First service: negotiates and reports the whole inbound value as changed. */
    CHECK(qcom_smp2p_service(&smp, DAGU_SMP2P_ENTRY_IN, &value, &changed) == 0);
    CHECK(value == (DAGU_SMP2P_BIT_READY | DAGU_SMP2P_BIT_FATAL));
    CHECK(changed == value);
    CHECK(qcom_smp2p_service(&smp, DAGU_SMP2P_ENTRY_IN, &value, &changed) == 0);
    CHECK(changed == 0u);

    /* ADSP restart: the inbound RESTART_DONE bit asks for our RESTART_ACK. */
    g_smp_in[4] = QCOM_SMP2P_FLAG_RESTART_DONE;
    CHECK(qcom_smp2p_service(&smp, DAGU_SMP2P_ENTRY_IN, &value, &changed) == 1);
    CHECK((g_smp_out[4] & QCOM_SMP2P_FLAG_RESTART_ACK) != 0u);
    g_smp_in[4] = 0u;
    CHECK(qcom_smp2p_service(&smp, DAGU_SMP2P_ENTRY_IN, &value, &changed) == 1);
    CHECK((g_smp_out[4] & QCOM_SMP2P_FLAG_RESTART_ACK) == 0u);

    /* Negative validation. */
    g_smp_in[0] = 0u;
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadMagic);
    smp_build_in(g_smp_in, 0u, 2u, 0u);
    g_smp_in[1] = 2u;
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadVersion);
    smp_build_in(g_smp_in, 0u, 2u, 0u);
    g_smp_in[2] = 5u;
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadPid);
    smp_build_in(g_smp_in, 0u, 2u, 0u);
    g_smp_in[3] = 0x00020001u;
    CHECK(qcom_smp2p_check_in(g_smp_in, 0u, 2u) == QcomSmp2pBadCounts);
    CHECK(qcom_smp2p_check_in(0, 0u, 2u) == QcomSmp2pBadArg);
}

/* -------------------------------------------------------------------- QMP */

static UINT32 g_qmp[0x400u / 4u];
static UINT32 g_qmp_kicks;

static void qmp_kick(void *context)
{
    ++*(UINT32 *)context;
}

static void qmp_build(UINT32 *ram, BOOL open)
{
    std::memset(ram, 0, 0x400u);
    ram[0] = QCOM_QMP_MAGIC;
    ram[1] = QCOM_QMP_VERSION;
    ram[2] = 0u;
    ram[13] = 0x100u;  /* mailbox size */
    ram[14] = 0x40u;   /* mailbox offset */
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
    UINT32 snapshot[24];
    CHAR8 long_text[120];
    UINT32 i;

    SECTION("AOSS QMP");
    qmp_build(g_qmp, 0);
    std::memcpy(snapshot, g_qmp, sizeof(snapshot));
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == 0);
    CHECK(std::memcmp(snapshot, g_qmp, sizeof(snapshot)) == 0); /* read-only */
    CHECK(probe.box_offset == 0x40u);
    CHECK(probe.box_size == 0x100u);
    CHECK(probe.open == 0u);
    CHECK(probe.magic == QCOM_QMP_MAGIC);

    g_qmp[0] = 0u;
    CHECK(qcom_qmp_probe(g_qmp, 0x400u, &probe) == QcomQmpBadDescriptor);
    qmp_build(g_qmp, 0);

    /* Handshake: we set our link, then play the AOP side between steps. */
    g_qmp_kicks = 0u;
    qcom_qmp_init(&qmp, g_qmp, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpLinkWait);
    CHECK(g_qmp[9] == QCOM_QMP_UP);
    CHECK(g_qmp[4] == g_qmp[3]);
    CHECK(g_qmp_kicks == 1u);

    g_qmp[10] = QCOM_QMP_UP; /* AOP acknowledges the link */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpChannelWait);
    CHECK(g_qmp[11] == QCOM_QMP_UP);
    g_qmp[5] = QCOM_QMP_UP;  /* AOP channel up */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpAckWait);
    CHECK(g_qmp[6] == QCOM_QMP_UP);
    g_qmp[12] = QCOM_QMP_UP; /* AOP acknowledges our channel */
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    CHECK(qcom_qmp_is_open(&qmp));

    /* One text message, then the AOP takes it. */
    CHECK(qcom_qmp_send(&qmp, "{class: image, res: load_state, name: adsp, val: on}") ==
          QcomQmpSending);
    CHECK(g_qmp[0x40u / 4u] == QCOM_QMP_MESSAGE);
    CHECK(g_qmp[0x40u / 4u + 1u] ==
          ((UINT32)'{' | (UINT32)'c' << 8 | (UINT32)'l' << 16 | (UINT32)'a' << 24));
    CHECK(qcom_qmp_send(&qmp, "second") == QcomQmpBusy);
    g_qmp[0x40u / 4u] = 0u;
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);

    for (i = 0u; i < sizeof(long_text) - 1u; ++i) {
        long_text[i] = 'x';
    }
    long_text[sizeof(long_text) - 1u] = 0;
    CHECK(qcom_qmp_send(&qmp, long_text) == QcomQmpTooLong);

    CHECK(qcom_qmp_send(&qmp, "short") == QcomQmpSending);
    qcom_qmp_abandon(&qmp);
    CHECK(qcom_qmp_is_open(&qmp));
    CHECK(g_qmp[0x40u / 4u] == 0u);

    /* A channel left open by a boot stage is adopted without a handshake. */
    qmp_build(g_qmp, 1);
    g_qmp_kicks = 0u;
    qcom_qmp_init(&qmp, g_qmp, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpOpen);
    CHECK(g_qmp_kicks == 0u);

    /* Malformed descriptor. */
    qmp_build(g_qmp, 0);
    g_qmp[14] = 0x20u; /* mailbox overlaps the descriptor */
    qcom_qmp_init(&qmp, g_qmp, 0x400u, qmp_kick, &g_qmp_kicks);
    CHECK(qcom_qmp_step(&qmp) == QcomQmpBadDescriptor);
}

/* -------------------------------------------------------------------- MDT */

static UINT8 g_mdt[4096];

typedef struct {
    const UINT8 *base;
    UINT64 size;
} MemImage;

static INT32 mdt_mem_read(void *context, UINT64 offset, void *to, BYTES length)
{
    MemImage *image = (MemImage *)context;

    if (!image || offset > image->size || length > image->size - offset) {
        return -1;
    }
    std::memcpy(to, image->base + offset, length);
    return 0;
}

static void mdt_put_phdr(UINT8 *p, UINT32 type, UINT32 offset, UINT32 vaddr, UINT32 paddr,
                         UINT32 filesz, UINT32 memsz, UINT32 flags)
{
    wr32(p + 0u, type);
    wr32(p + 4u, offset);
    wr32(p + 8u, vaddr);
    wr32(p + 12u, paddr);
    wr32(p + 16u, filesz);
    wr32(p + 20u, memsz);
    wr32(p + 24u, flags);
    wr32(p + 28u, 0x1000u);
}

static void mdt_build(UINT8 *image, UINT32 phnum)
{
    UINT32 i;

    std::memset(image, 0, 4096u);
    image[0] = 0x7fu;
    image[1] = 'E';
    image[2] = 'L';
    image[3] = 'F';
    image[4] = 1u;   /* ELFCLASS32 */
    image[5] = 1u;   /* little endian */
    image[6] = 1u;   /* version */
    wr16(image + 16u, 2u);   /* ET_EXEC */
    wr16(image + 18u, 0xa4u);/* EM_HEXAGON */
    wr32(image + 20u, 1u);
    wr32(image + 28u, 52u);  /* e_phoff */
    wr16(image + 40u, 52u);  /* e_ehsize */
    wr16(image + 42u, 32u);  /* e_phentsize */
    wr16(image + 44u, (UINT32)phnum);
    mdt_put_phdr(image + 52u, 0u, 0u, 0u, 0u, 52u + 32u * phnum, 0u, 0x07000000u);
    for (i = 1u; i < phnum; ++i) {
        mdt_put_phdr(image + 52u + i * 32u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    }
}

static void mdt_build_37m(UINT8 *image)
{
    mdt_build(image, 4u);
    /* hash segment behind the headers */
    mdt_put_phdr(image + 52u + 32u, 0u, 0u, 0x8ba00000u, 0x8ba00000u, 0x100u, 0u,
                 0x02000000u);
    /* two loadable relocatable segments spanning exactly 37 MiB */
    mdt_put_phdr(image + 52u + 64u, 1u, 0x1000u, 0xf0100000u, 0x89500000u, 0x800u, 0x1000u,
                 0x08000005u);
    mdt_put_phdr(image + 52u + 96u, 1u, 0x2000u, 0xf0000000u, 0x8b9ff000u, 0x1000u, 0x1000u,
                 0x08000006u);
}

static void test_mdt(void)
{
    QcomMdtImage mdt;
    QcomMdtPiece piece;
    MemImage mem;
    UINT8 metadata[0x400];
    UINT32 i;

    SECTION("MDT / relocation");
    mdt_build_37m(g_mdt);
    mem.base = g_mdt;
    mem.size = sizeof(g_mdt);
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtOk);
    CHECK(mdt.count == 4u);
    CHECK(mdt.min_paddr == 0x89500000ull);
    CHECK(mdt.max_end == 0x8ba00000ull);
    CHECK(mdt.reloc_span == 0x2500000ull);
    CHECK(mdt.relocatable == 1u);
    CHECK(mdt.header_size == 52u + 32u * 4u);
    CHECK(mdt.hash_index == 1u);
    CHECK(mdt.hash_size == 0x100u);
    CHECK(qcom_mdt_piece_count(&mdt) == 4u);

    CHECK(qcom_mdt_check_carveout(&mdt, DAGU_ADSP_CARVEOUT_PHYS,
                                  DAGU_ADSP_CARVEOUT_SIZE) == QcomMdtOk);
    CHECK(qcom_mdt_check_carveout(&mdt, DAGU_ADSP_CARVEOUT_PHYS, 0x24fffffull) ==
          QcomMdtNoSpace);

    CHECK(qcom_mdt_piece_layout(&mdt, 0u, &piece) == QcomMdtOk);
    CHECK(piece.loadable == 0u && piece.offset == 0u && piece.file_size == 180u);
    CHECK(qcom_mdt_piece_layout(&mdt, 1u, &piece) == QcomMdtOk);
    CHECK(piece.hash == 1u && piece.offset == 0u && piece.file_size == 0x100u);
    CHECK(qcom_mdt_piece_layout(&mdt, 2u, &piece) == QcomMdtOk);
    CHECK(piece.loadable == 1u && piece.offset == 0u && piece.memory_size == 0x1000u);
    CHECK(qcom_mdt_piece_layout(&mdt, 3u, &piece) == QcomMdtOk);
    CHECK(piece.loadable == 1u && piece.offset == 0x24ff000ull);
    CHECK(qcom_mdt_piece_layout(&mdt, 4u, &piece) == QcomMdtOutside);
    for (i = 0u; i < mdt.count; ++i) {
        QcomMdtPiece each;

        CHECK(qcom_mdt_piece_layout(&mdt, i, &each) == QcomMdtOk);
        if (each.loadable) {
            CHECK(each.offset == (UINT64)each.address - mdt.min_paddr);
        }
    }

    CHECK(qcom_mdt_metadata_size(&mdt) == 180u + 0x100u);
    CHECK(qcom_mdt_metadata(&mdt, mdt_mem_read, &mem, metadata, sizeof(metadata)) ==
          QcomMdtOk);
    CHECK(rd32(metadata) == 0x464c457fu);
    CHECK(qcom_mdt_metadata(&mdt, mdt_mem_read, &mem, metadata, 16u) == QcomMdtNoSpace);

    /* Negative cases. */
    mem.size = 16u;
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtTooSmall);
    mem.size = sizeof(g_mdt);
    mdt_build(g_mdt, 4u);
    g_mdt[1] = 'X';
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtNotElf);
    mdt_build(g_mdt, 4u);
    wr16(g_mdt + 44u, 0u);
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtBadHeaders);
    mdt_build(g_mdt, 4u);
    wr16(g_mdt + 42u, 56u);
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtBadHeaders);
    mdt_build(g_mdt, 4u);
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtNoSegments);
    CHECK(qcom_mdt_parse(0, mem.size, mdt_mem_read, &mem) == QcomMdtReadError);
}

/* ------------------------------------------------------- synthetic FAT32 */

static const UINT32 FAT32_BPS = 4096u;
static const UINT32 FAT32_RSVD = 32u;
static const UINT32 FAT32_NFATS = 2u;
static const UINT32 FAT32_FATSZ = 4u;
static const UINT32 FAT32_SECTORS = 512u;
static const UINT32 FAT32_FAT_OFF = 32u * 4096u;
static const UINT32 FAT32_DATA_OFF = (32u + 2u * 4u) * 4096u;
static const UINT32 FAT32_CLUSTER = 4096u;

static UINT8 g_fat32[512u * 4096u];

static UINT8 *fat32_cluster(UINT32 cluster)
{
    return g_fat32 + FAT32_DATA_OFF + (UINT64)(cluster - 2u) * FAT32_CLUSTER;
}

static void fat32_set_fat(UINT32 cluster, UINT32 value)
{
    UINT32 i;

    for (i = 0u; i < FAT32_NFATS; ++i) {
        wr32(g_fat32 + FAT32_FAT_OFF + (UINT64)i * FAT32_FATSZ * FAT32_BPS + cluster * 4u,
             value);
    }
}

static UINT32 dir_add_lfn(UINT8 *dir, UINT32 at, const CHAR8 *name)
{
    static const UINT32 offsets[13] = {1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u,
                                       20u, 22u, 24u, 28u, 30u};
    UINT32 length = (UINT32)std::strlen(name);
    UINT32 chunks = (length + 12u) / 13u;
    UINT32 chunk;

    for (chunk = chunks; chunk > 0u; --chunk) {
        UINT8 *entry = dir + at;
        UINT32 i;

        std::memset(entry, 0, 32u);
        entry[0] = (UINT8)(chunk | ((chunk == chunks) ? 0x40u : 0u));
        entry[11] = 0x0fu;
        for (i = 0u; i < 13u; ++i) {
            const UINT32 position = (chunk - 1u) * 13u + i;
            UINT32 unit;

            if (position < length) {
                unit = (UINT32)(UINT8)name[position];
            } else if (position == length) {
                unit = 0u;
            } else {
                unit = 0xffffu;
            }
            wr16(entry + offsets[i], unit);
        }
        at += 32u;
    }
    return at;
}

static UINT32 dir_add_sfn(UINT8 *dir, UINT32 at, const CHAR8 *name11, UINT8 attr,
                          UINT32 cluster, UINT32 size, BOOL fat32)
{
    UINT8 *entry = dir + at;
    UINT32 i;

    std::memset(entry, ' ', 11u);
    for (i = 0u; i < 11u && name11[i]; ++i) {
        entry[i] = (UINT8)name11[i];
    }
    entry[11] = attr;
    wr16(entry + 20u, fat32 ? (UINT32)(cluster >> 16) : 0u);
    wr16(entry + 26u, (UINT32)(cluster & 0xffffu));
    wr32(entry + 28u, size);
    return at + 32u;
}

static void fat32_build(void)
{
    UINT8 *root;
    UINT8 *image;
    UINT32 at;
    UINT32 i;
    UINT8 data[9000];

    std::memset(g_fat32, 0, sizeof(g_fat32));
    /* BPB */
    g_fat32[0] = 0xebu;
    g_fat32[1] = 0x3cu;
    g_fat32[2] = 0x90u;
    std::memcpy(g_fat32 + 3u, "MSDOS5.0", 8u);
    wr16(g_fat32 + 11u, FAT32_BPS);
    g_fat32[13] = 1u;               /* sectors per cluster */
    wr16(g_fat32 + 14u, FAT32_RSVD);
    g_fat32[16] = (UINT8)FAT32_NFATS;
    wr16(g_fat32 + 17u, 0u);        /* root entries (FAT32) */
    wr16(g_fat32 + 19u, 0u);
    g_fat32[21] = 0xf8u;
    wr16(g_fat32 + 22u, 0u);        /* FAT16 size (FAT32) */
    wr32(g_fat32 + 32u, FAT32_SECTORS);
    wr32(g_fat32 + 36u, FAT32_FATSZ);
    wr32(g_fat32 + 44u, 2u);        /* root cluster */
    wr16(g_fat32 + 48u, 1u);        /* FSInfo sector */
    g_fat32[66] = 0x29u;            /* FAT32 extended boot signature */
    wr32(g_fat32 + 67u, 0x12345678u);
    std::memcpy(g_fat32 + 71u, "DAGU FAT32 ", 11u);
    std::memcpy(g_fat32 + 82u, "FAT32   ", 8u);
    g_fat32[510] = 0x55u;
    g_fat32[511] = 0xaau;

    /* FSInfo */
    wr32(g_fat32 + 4096u, 0x41615252u);
    wr32(g_fat32 + 4096u + 484u, 0x61417272u);
    wr32(g_fat32 + 4096u + 508u, 0xaa550000u);

    fat32_set_fat(0u, 0x0ffffff8u);
    fat32_set_fat(1u, 0x0fffffffu);
    fat32_set_fat(2u, 0x0fffffffu);  /* root */
    fat32_set_fat(3u, 0x0fffffffu);  /* image directory */
    fat32_set_fat(4u, 7u);           /* adsp.mdt: 4 -> 7 -> 5 */
    fat32_set_fat(5u, 0x0fffffffu);
    fat32_set_fat(6u, 0x0fffffffu);  /* hello world sample.txt */
    fat32_set_fat(7u, 5u);
    fat32_set_fat(8u, 0x0fffffffu);  /* adsp.b00 */

    /* Root: image directory and a two-chunk long name. */
    root = fat32_cluster(2u);
    at = 0u;
    at = dir_add_lfn(root, at, "image");
    at = dir_add_sfn(root, at, "IMAGE", 0x10u, 3u, 0u, 1);
    at = dir_add_lfn(root, at, "hello world sample.txt");
    (void)dir_add_sfn(root, at, "HELLOW~1TXT", 0x20u, 6u, 100u, 1);

    image = fat32_cluster(3u);
    at = 0u;
    at = dir_add_sfn(image, at, ".", 0x10u, 3u, 0u, 1);
    at = dir_add_sfn(image, at, "..", 0x10u, 0u, 0u, 1);
    at = dir_add_lfn(image, at, "adsp.mdt");
    at = dir_add_sfn(image, at, "ADSP    MDT", 0x20u, 4u, 9000u, 1);
    (void)dir_add_sfn(image, at, "ADSP    B00", 0x20u, 8u, 256u, 1);

    for (i = 0u; i < sizeof(data); ++i) {
        data[i] = pattern(i);
    }
    std::memcpy(fat32_cluster(4u), data, 4096u);
    std::memcpy(fat32_cluster(7u), data + 4096u, 4096u);
    std::memcpy(fat32_cluster(5u), data + 8192u, 808u);
    for (i = 0u; i < 100u; ++i) {
        fat32_cluster(6u)[i] = pattern(10000u + i);
    }
    for (i = 0u; i < 256u; ++i) {
        fat32_cluster(8u)[i] = pattern(20000u + i);
    }
}

static INT32 fat32_read(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    (void)context;
    if (lba4k + count4k > sizeof(g_fat32) / 4096u) {
        return -1;
    }
    std::memcpy(dst, g_fat32 + lba4k * 4096u, (BYTES)count4k * 4096u);
    return 0;
}

static INT32 count_visit(void *context, const CHAR8 *name, const DaguFatFile *file)
{
    (void)name;
    (void)file;
    ++*(UINT32 *)context;
    return 0;
}

static void test_fat32(void)
{
    DaguFatVolume vol;
    DaguFatFile file;
    UINT8 buffer[9000];
    UINT8 tail[128];
    UINT32 index;
    UINT32 entries = 0u;

    SECTION("synthetic FAT32 (4096-byte sectors)");
    fat32_build();
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / 4096u) == DaguFatOk);
    CHECK(vol.fat_type == 32u);
    CHECK(vol.bytes_per_sector == 4096u);
    CHECK(vol.sectors_per_cluster == 1u);
    CHECK(vol.cluster_bytes == 4096u);
    CHECK(vol.root_cluster == 2u);
    CHECK(vol.data_offset_bytes == FAT32_DATA_OFF);
    CHECK(vol.cluster_limit == 474u);

    CHECK(dagu_fat_find_path(&vol, "image/adsp.mdt", &file) == DaguFatOk);
    CHECK(file.size == 9000u);
    CHECK(file.first_cluster == 4u);
    CHECK((file.attr & 0x10u) == 0u);
    CHECK(dagu_fat_find_path(&vol, "/IMAGE/ADSP.MDT", &file) == DaguFatOk);
    CHECK(file.first_cluster == 4u);

    std::memset(buffer, 0, sizeof(buffer));
    CHECK(dagu_fat_read_file(&vol, &file, 0u, buffer, sizeof(buffer)) == DaguFatOk);
    for (index = 0u; index < sizeof(buffer); ++index) {
        if (buffer[index] != pattern(index)) {
            break;
        }
    }
    CHECK(index == sizeof(buffer));

    /* Range crossing the 4 -> 7 cluster boundary. */
    CHECK(dagu_fat_read_file(&vol, &file, 4090u, tail, 20u) == DaguFatOk);
    for (index = 0u; index < 20u; ++index) {
        if (tail[index] != pattern(4090u + index)) {
            break;
        }
    }
    CHECK(index == 20u);
    CHECK(dagu_fat_read_file(&vol, &file, 8999u, tail, 2u) == DaguFatRange);

    CHECK(dagu_fat_find_path(&vol, "hello world sample.txt", &file) == DaguFatOk);
    CHECK(file.size == 100u);
    CHECK(dagu_fat_read_file(&vol, &file, 0u, tail, 100u) == DaguFatOk);
    CHECK(tail[0] == pattern(10000u));
    CHECK(tail[99] == pattern(10099u));
    CHECK(dagu_fat_find_path(&vol, "HELLOW~1.TXT", &file) == DaguFatOk);
    CHECK(file.size == 100u);

    CHECK(dagu_fat_find_path(&vol, "image/adsp.b00", &file) == DaguFatOk);
    CHECK(file.size == 256u);
    CHECK(file.first_cluster == 8u);
    CHECK(dagu_fat_find_path(&vol, "image/missing.bin", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "image", &file) == DaguFatOk);
    CHECK((file.attr & 0x10u) != 0u);

    CHECK(dagu_fat_list_dir(&vol, "image", count_visit, &entries) == DaguFatOk);
    CHECK(entries == 2u);
    entries = 0u;
    CHECK(dagu_fat_list_dir(&vol, "/", count_visit, &entries) == DaguFatOk);
    CHECK(entries == 2u);

    CHECK(dagu_fat_mount(0, fat32_read, 0, 0u, 1u) == DaguFatBadArg);
    g_fat32[510] = 0u;
    CHECK(dagu_fat_mount(&vol, fat32_read, 0, 0u, sizeof(g_fat32) / 4096u) ==
          DaguFatBadFormat);
}

/* ------------------------------------------------------- synthetic FAT16 */

static const UINT32 FAT16_BPS = 512u;
static const UINT32 FAT16_TOTAL = 128u;
static const UINT32 FAT16_DATA_OFF = 2048u;

static UINT8 g_fat16[FAT16_TOTAL * 512u];

static UINT8 *fat16_cluster(UINT32 cluster)
{
    return g_fat16 + FAT16_DATA_OFF + (UINT64)(cluster - 2u) * FAT16_BPS;
}

static void fat16_set_fat(UINT32 cluster, UINT32 value)
{
    UINT32 i;

    for (i = 0u; i < 2u; ++i) {
        wr16(g_fat16 + (1u + i) * FAT16_BPS + cluster * 2u, value);
    }
}

static void fat16_build(void)
{
    UINT8 *root;
    UINT8 *image;
    UINT8 data[1500];
    UINT32 at;
    UINT32 i;

    std::memset(g_fat16, 0, sizeof(g_fat16));
    g_fat16[0] = 0xebu;
    g_fat16[1] = 0x3cu;
    g_fat16[2] = 0x90u;
    std::memcpy(g_fat16 + 3u, "MSDOS5.0", 8u);
    wr16(g_fat16 + 11u, FAT16_BPS);
    g_fat16[13] = 1u;                /* one 512-byte sector per cluster */
    wr16(g_fat16 + 14u, 1u);
    g_fat16[16] = 2u;
    wr16(g_fat16 + 17u, 16u);        /* root entries */
    wr16(g_fat16 + 19u, FAT16_TOTAL);
    g_fat16[21] = 0xf8u;
    wr16(g_fat16 + 22u, 1u);         /* one FAT sector */
    g_fat16[38] = 0x29u;
    std::memcpy(g_fat16 + 43u, "DAGU FAT16 ", 11u);
    std::memcpy(g_fat16 + 54u, "FAT16   ", 8u);
    g_fat16[510] = 0x55u;
    g_fat16[511] = 0xaau;

    fat16_set_fat(0u, 0xfff8u);
    fat16_set_fat(1u, 0xffffu);
    fat16_set_fat(2u, 0xffffu); /* image */
    fat16_set_fat(3u, 4u);      /* adsp.b00: 3 -> 4 -> 5 */
    fat16_set_fat(4u, 5u);
    fat16_set_fat(5u, 0xffffu);
    fat16_set_fat(6u, 7u);      /* adsp.mdt: 6 -> 7 */
    fat16_set_fat(7u, 0xffffu);

    root = g_fat16 + 3u * FAT16_BPS;
    at = 0u;
    at = dir_add_lfn(root, at, "image");
    at = dir_add_sfn(root, at, "IMAGE", 0x10u, 2u, 0u, 0);
    at = dir_add_lfn(root, at, "empty.txt");
    at = dir_add_sfn(root, at, "EMPTY   TXT", 0x20u, 0u, 0u, 0);

    image = fat16_cluster(2u);
    at = 0u;
    at = dir_add_sfn(image, at, ".", 0x10u, 2u, 0u, 0);
    at = dir_add_sfn(image, at, "..", 0x10u, 0u, 0u, 0);
    at = dir_add_lfn(image, at, "adsp.b00");
    at = dir_add_sfn(image, at, "ADSP    B00", 0x20u, 3u, 1500u, 0);
    (void)dir_add_lfn(image, at, "adsp.mdt");
    (void)dir_add_sfn(image, at, "ADSP    MDT", 0x20u, 6u, 700u, 0);

    for (i = 0u; i < sizeof(data); ++i) {
        data[i] = pattern(i);
    }
    std::memcpy(fat16_cluster(3u), data, 512u);
    std::memcpy(fat16_cluster(4u), data + 512u, 512u);
    std::memcpy(fat16_cluster(5u), data + 1024u, 476u);
    for (i = 0u; i < 700u; ++i) {
        if (i < 512u) {
            fat16_cluster(6u)[i] = pattern(3000u + i);
        } else {
            fat16_cluster(7u)[i - 512u] = pattern(3000u + i);
        }
    }
}

static INT32 fat16_read(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    (void)context;
    if (lba4k + count4k > sizeof(g_fat16) / 4096u) {
        return -1;
    }
    std::memcpy(dst, g_fat16 + lba4k * 4096u, (BYTES)count4k * 4096u);
    return 0;
}

static void test_fat16(void)
{
    DaguFatVolume vol;
    DaguFatFile file;
    UINT8 buffer[1500];
    UINT32 index;

    SECTION("synthetic FAT16 (512-byte sectors)");
    fat16_build();
    CHECK(dagu_fat_mount(&vol, fat16_read, 0, 0u, 0u) == DaguFatBadArg);
    CHECK(dagu_fat_mount(&vol, fat16_read, 0, 0u, sizeof(g_fat16) / 4096u) == DaguFatOk);
    CHECK(vol.fat_type == 16u);
    CHECK(vol.bytes_per_sector == 512u);
    CHECK(vol.cluster_bytes == 512u);
    CHECK(vol.data_offset_bytes == FAT16_DATA_OFF);
    CHECK(vol.root_size_bytes == 512u);

    CHECK(dagu_fat_find_path(&vol, "image/adsp.b00", &file) == DaguFatOk);
    CHECK(file.size == 1500u);
    CHECK(file.first_cluster == 3u);
    CHECK(dagu_fat_read_file(&vol, &file, 0u, buffer, sizeof(buffer)) == DaguFatOk);
    for (index = 0u; index < sizeof(buffer); ++index) {
        if (buffer[index] != pattern(index)) {
            break;
        }
    }
    CHECK(index == sizeof(buffer));

    /* Read spanning all three clusters, unaligned start. */
    CHECK(dagu_fat_read_file(&vol, &file, 400u, buffer, 700u) == DaguFatOk);
    for (index = 0u; index < 700u; ++index) {
        if (buffer[index] != pattern(400u + index)) {
            break;
        }
    }
    CHECK(index == 700u);

    CHECK(dagu_fat_find_path(&vol, "IMAGE/ADSP.B00", &file) == DaguFatOk);
    CHECK(dagu_fat_find_path(&vol, "/image/adsp.mdt", &file) == DaguFatOk);
    CHECK(file.size == 700u);
    CHECK(dagu_fat_read_file(&vol, &file, 512u, buffer, 188u) == DaguFatOk);
    CHECK(buffer[0] == pattern(3000u + 512u));
    CHECK(buffer[187] == pattern(3000u + 699u));

    CHECK(dagu_fat_find_path(&vol, "empty.txt", &file) == DaguFatOk);
    CHECK(file.size == 0u);
    CHECK(dagu_fat_read_file(&vol, &file, 0u, buffer, 0u) == DaguFatOk);
    CHECK(dagu_fat_read_file(&vol, &file, 1u, buffer, 1u) == DaguFatRange);
    g_fat16[510] = 0u;
    CHECK(dagu_fat_mount(&vol, fat16_read, 0, 0u, sizeof(g_fat16) / 4096u) == DaguFatBadFormat);
    fat16_build();
    CHECK(dagu_fat_mount(&vol, fat16_read, 0, 0u, sizeof(g_fat16) / 4096u) == DaguFatOk);
    CHECK(dagu_fat_find_path(&vol, "image/adsp.b00/x", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "nope", &file) == DaguFatNotFound);
    CHECK(dagu_fat_find_path(&vol, "", &file) == DaguFatBadArg);
    CHECK(dagu_fat_find_path(&vol, "/", &file) == DaguFatBadArg);
}

/* ------------------------------------------------------- retail image */

#define NON_HLOS_PATH \
    "/Users/lihaisong/Desktop/data/miui/dagu_images_OS2.0.10.0.ULZCNXM_14.0/images/NON-HLOS.bin"

typedef struct {
    INT32 fd;
    UINT64 size;
} ImageFile;

static INT32 image_read(void *context, UINT64 lba4k, UINT32 count4k, UINT8 *dst)
{
    ImageFile *image = (ImageFile *)context;
    UINT32 i;

    for (i = 0u; i < count4k; ++i) {
        const UINT64 offset = (lba4k + i) * 4096u;
        INT64 n;

        if (offset > image->size || image->size - offset < 4096u) {
            return -1;
        }
        n = (INT64)pread(image->fd, dst + (UINT64)i * 4096u, 4096u, (off_t)offset);
        if (n != 4096) {
            return -1;
        }
    }
    return 0;
}

static void test_retail_image(void)
{
    ImageFile image;
    DaguFatVolume vol;
    DaguFatFile mdt_file;
    DaguFatFile file;
    QcomMdtImage mdt;
    QcomMdtPiece piece;
    MemImage mem;
    static UINT8 mdt_bytes[16384];
    static UINT8 probe[64];
    UINT64 total = 0u;
    UINT32 index;
    BOOL found;

    SECTION("retail NON-HLOS.bin (read-only)");
    image.fd = open(NON_HLOS_PATH, O_RDONLY);
    if (image.fd < 0) {
        std::printf("SKIP: %s not present\n", NON_HLOS_PATH);
        return;
    }
    {
        struct stat st;

        if (fstat(image.fd, &st) != 0 || st.st_size < 8 * 1024 * 1024) {
            std::printf("SKIP: image truncated\n");
            close(image.fd);
            return;
        }
        image.size = (UINT64)st.st_size;
    }
    std::printf("image bytes %llu (%llu 4K blocks)\n",
                (unsigned long long)image.size,
                (unsigned long long)(image.size / 4096u));
    CHECK(dagu_fat_mount(&vol, image_read, &image, 0u, image.size / 4096u) == DaguFatOk);
    CHECK(vol.fat_type == 16u);
    CHECK(vol.bytes_per_sector == 4096u);
    CHECK(vol.sectors_per_cluster == 4u);
    CHECK(vol.cluster_bytes == 16384u);

    CHECK(dagu_fat_find_path(&vol, "image/adsp.mdt", &mdt_file) == DaguFatOk);
    CHECK(mdt_file.size == 8220u);
    CHECK(dagu_fat_find_path(&vol, "image/adsp.b19", &file) == DaguFatNotFound);

    total = mdt_file.size;
    for (index = 0u; index < 19u; ++index) {
        CHAR8 name[32];

        std::snprintf(name, sizeof(name), "image/adsp.b%02u", index);
        CHECK(dagu_fat_find_path(&vol, name, &file) == DaguFatOk);
        total += file.size;
    }
    CHECK(total == 19376536ull);
    std::printf("adsp.* files: 20, total %llu bytes\n", (unsigned long long)total);

    CHECK(dagu_fat_read_file(&vol, &mdt_file, 0u, mdt_bytes, 8220u) == DaguFatOk);
    mem.base = mdt_bytes;
    mem.size = 8220u;
    CHECK(qcom_mdt_parse(&mdt, mem.size, mdt_mem_read, &mem) == QcomMdtOk);
    CHECK(mdt.count == 20u);
    CHECK(mdt.min_paddr == 0x89500000ull);
    CHECK(mdt.max_end == 0x8ba00000ull);
    CHECK(mdt.reloc_span == 0x2500000ull);
    CHECK(mdt.relocatable == 1u);
    CHECK(mdt.header_size == 692u);
    CHECK(mdt.hash_index == 1u);
    CHECK(mdt.hash_size == 7528u);
    CHECK(qcom_mdt_metadata_size(&mdt) == 8220u);
    CHECK(qcom_mdt_check_carveout(&mdt, DAGU_ADSP_CARVEOUT_PHYS,
                                  DAGU_ADSP_CARVEOUT_SIZE) == QcomMdtOk);

    /* Every .bNN piece must match the FAT size and the recorded relocation offset. */
    found = 0;
    for (index = 0u; index < mdt.count; ++index) {
        CHAR8 name[32];

        CHECK(qcom_mdt_piece_layout(&mdt, index, &piece) == QcomMdtOk);
        if (piece.offset == 0x20e3000ull && piece.loadable) {
            found = 1;
        }
        if (index >= 19u) {
            continue; /* piece 19 is pure .bss, it has no file */
        }
        std::snprintf(name, sizeof(name), "image/adsp.b%02u", index);
        CHECK(dagu_fat_find_path(&vol, name, &file) == DaguFatOk);
        CHECK(file.size == piece.file_size);
        if (piece.loadable) {
            CHECK(piece.offset == (UINT64)piece.address - mdt.min_paddr);
        }
    }
    CHECK(found == 1);
    CHECK(mdt.segment[19].file_size == 0u);
    CHECK(mdt.segment[19].memory_size == 0x41d000u);

    /* Last byte of the 10 MiB b11 walks its whole 647-cluster chain. */
    CHECK(dagu_fat_find_path(&vol, "image/adsp.b11", &file) == DaguFatOk);
    CHECK(file.size == 10598440u);
    CHECK(dagu_fat_read_file(&vol, &file, file.size - 1u, probe, 1u) == DaguFatOk);
    close(image.fd);
}

int main(void)
{
    std::printf("dagu audio ipc/fat host test\n");
    test_board_constants();
    test_smem();
    test_smp2p();
    test_qmp();
    test_mdt();
    test_fat32();
    test_fat16();
    test_retail_image();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
