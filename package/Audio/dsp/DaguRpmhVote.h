/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) M2 Audio Phase B: the AOP command database, the RPMh proxy
 * vote of the two ARC level resources, and the apps-SMMU bypass for the ADSP stream.
 *
 * Two halves with very different requirements, in one unit so the offset math and the address
 * it produces can never drift apart:
 *
 *   pure    dagu_audio_cmddb_parse() reads the SM8250 cmd-db (drivers/soc/qcom/cmd-db.c) out
 *           of a caller-supplied byte buffer. No IOKit, no MMIO, no globals: the host test
 *           (package/Audio/tests/audio_cmddb_test.cpp) compiles this unit and feeds it
 *           synthetic images. The layout is *this board's*, taken from the code that already
 *           votes RPMh here (package/UsbDagu/DaguUsbCdc.cpp:382-418) and confirmed by the
 *           same-SoC reference (refs/other/SM8250_UniXNU-tb371fc/package/Tb371fcGpu/
 *           GpuPowerBoard.h:342-372):
 *
 *             0     u32 version
 *             4     u32 magic   0x0c0330db
 *             8     8 * 16-byte slave records
 *                   {u16 id, u16 header_offset, u16 data_offset, u16 cnt,
 *                    u16 version, u16 reserved[3]}
 *             136   u32 checksum
 *             140   u32 reserved
 *             144   data area; a header offset is relative to byte 144
 *
 *           An entry is 24 bytes: {u8 name[8], u32 priority0, u32 priority1, u32 address,
 *           u16 aux_len, u16 aux_offset}. The aux data of an ARC level resource is the 16-bit
 *           level table, zero padded; the index of a level in that table is what an RPMh
 *           request carries, not the level itself.
 *
 *   kernel  dagu_audio_cmddb_survey() maps the reserved cmd-db window read-only and runs the
 *           parser; dagu_audio_rpmh_vote_adsp() casts the two votes through Active TCS 1 of
 *           DRV-2; dagu_audio_smmu_bypass_adsp() puts stream 0x1801 (mask 0x0f) into the shared
 *           bypass bank of apps_smmu without touching a stream that belongs to another device.
 *           Gated on DAGU_AUDIO_KERNEL (derived from KERNEL below) so the pure half compiles
 *           on the host.
 *
 * Nothing here defines an OSMetaClass, a non-trivial file-scope object or a static
 * constructor: every global in the .cpp is a zero-initialised POD (scripts/dagu/dagu-audio.py
 * asserts 0 __DATA,__mod_init_func entries and 0 __GLOBAL__sub_I_* symbols). */
#ifndef DAGU_RPMH_VOTE_H
#define DAGU_RPMH_VOTE_H

#include "types.h"
#include "../board/DaguAudioBoard.h"

/* The XNU record always carries -DKERNEL (makedefs/MakeInc.kernel); the host test does not.
 * One derived switch keeps the .cpp readable and lets a build outside XNU ask for the hardware
 * half explicitly with -DDAGU_AUDIO_KERNEL=1. */
#if defined(KERNEL) && !defined(DAGU_AUDIO_KERNEL)
#define DAGU_AUDIO_KERNEL 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SM8250 command database geometry (cmd-db.c; byte 144 is the data area) ---- */
#define DAGU_AUDIO_CMDDB_MAGIC       0x0c0330dbu
#define DAGU_AUDIO_CMDDB_HEADER      144u
#define DAGU_AUDIO_CMDDB_SLAVES      8u
#define DAGU_AUDIO_CMDDB_SLAVE_BYTES 16u
#define DAGU_AUDIO_CMDDB_ENTRY       24u
#define DAGU_AUDIO_CMDDB_NAME        8u
#define DAGU_AUDIO_CMDDB_CHECKSUM    136u
#define DAGU_AUDIO_CMDDB_RESERVED    140u
/* rpmh-regulator.c: RPMH_REGULATOR_LEVEL_TURBO is 384; it is the level the ADSP proxy vote
 * asks for (j716f's J716F_ADSP_PROXY_CORNER, J716fAudioBoard.h:50). */
#define DAGU_AUDIO_TURBO_LEVEL       384u
/* One ARC level table is 16 entries at most (Mdt/QcomRpmh's QCOM_RPMH_MAX_LEVELS). */
#define DAGU_AUDIO_MAX_LEVELS        16u

enum {
    DaguAudioCmdDbOk = 0,
    DaguAudioCmdDbArgument = -1,   /* a null buffer or a null output */
    DaguAudioCmdDbNoMagic = -2,    /* shorter than the header, or the magic is not there */
    DaguAudioCmdDbCorrupt = -3,    /* an offset, a count or the aux data leaves the image */
    DaguAudioCmdDbNoLevels = -4,   /* the resource has no ARC level table to index */
};

/* One resource of the database: the RPMh register address a vote writes, and the ARC level
 * table (16-bit levels, in the order the index counts them). */
typedef struct {
    UINT32 address;                           /* RPMh data address (entry + 16) */
    UINT16 levels[DAGU_AUDIO_MAX_LEVELS];
    UINT32 levelCount;
    UINT32 slave;                             /* slave id that carries the entry */
    UINT32 priority0, priority1;
    UINT32 auxOffset;                         /* absolute offset of the table in the image */
    UINT32 auxBytes;
} DaguAudioCmdDbResource;

/* What the survey found. `ready` is the one flag the vote needs: both resources present with a
 * usable TURBO index. A partial parse still fills whatever it read, so a console can print it. */
typedef struct {
    INT32 rc;        /* DaguAudioCmdDb* of the parse; -12 when the window cannot be mapped */
    BOOL headerOk;
    UINT32 magic;
    UINT32 version;
    UINT32 checksum;
    UINT32 slavesSeen;
    UINT32 entriesSeen;

    BOOL lcxFound;
    BOOL lmxFound;
    DaguAudioCmdDbResource lcx;
    DaguAudioCmdDbResource lmx;

    UINT32 turboLevel;                        /* DAGU_AUDIO_TURBO_LEVEL */
    BOOL turboLcx;                            /* lcx has an index for 384 */
    BOOL turboLmx;
    UINT32 turboLcxIndex;
    UINT32 turboLmxIndex;
    UINT32 turboLcxLevel;                     /* the level at that index (384 when exact) */
    UINT32 turboLmxLevel;
    BOOL turboExact;                          /* both indices hold exactly 384 */

    BOOL ready;                               /* the vote can run */
} DaguAudioCmdDbInfo;

/* Parses a command database image. Zero hardware, zero IOKit: the caller owns the bytes. */
INT32 dagu_audio_cmddb_parse(const UINT8 *db, UINTN bytes, DaguAudioCmdDbInfo *out);

/* The ARC level index for a request of at least `level`: the first index whose level covers it
 * (the highest index when the request is above the whole table), 0 when the level is 0, which
 * is how a vote is dropped. Mirrors rpmh_regulator_level_index. */
INT32 dagu_audio_cmddb_level_index(const DaguAudioCmdDbResource *resource, UINT32 level,
                                   UINT32 *index);

/* ---- apps-SMMU bypass (the stream the ADSP's DMA uses) ----
 *
 * The same model package/UsbDagu/DaguUsbCdc.cpp:637-770 and the UFS driver use: the last
 * context bank is the one every bypass stream shares (SCTLR = 0, CBAR.TYPE =
 * S1_TRANS_S2_BYPASS, CBA2R.VA64 = 1) and a stream selects it with S2CR (TYPE = translate,
 * because a TYPE = BYPASS S2CR reads back as FAULT on this firmware). S2CR is always written
 * before SMR: the reverse order briefly points a live stream at a context bank it does not own.
 *
 * SMR.SID is written pre-masked (SID & ~mask = 0x1800 for SID 0x1801 / mask 0x0f) because the
 * hardware clears the SID bits the mask field declares don't-care. The read-back check requires
 * the slot to be enabled and every significant SID bit to match (either spelling), which is why
 * Phase B's "rc=-6" on a written S2CR is gone. DaguRpmhVote.cpp step 5 has the register view.
 *
 * The rules that are not stylistic: never write a stream-match slot that belongs to another
 * device (the protected list is this board's: UFS, SDC, the QUP/touch group incl. 0x05a3, and
 * the display/MDP group), skip slots 2/3/4 by number as well (their SMRs carry masks that make
 * the SID comparison unreliable in a partial boot), and never enable a context bank that is
 * translating for someone else. */
typedef struct {
    INT32 rc;        /* DaguAudioSmmu* of the last attempt */
    BOOL mapped;     /* the apps_smmu window was mapped */
    BOOL bypassed;   /* a stream-match slot maps the ADSP stream to the bypass bank */
    BOOL reused;     /* it already did; nothing was written */
    BOOL foreign;    /* the stream translates through another bank; left exactly as found */
    BOOL bankReady;  /* the shared bank was already in bypass state */
    UINT32 sid;      /* DAGU_ADSP_SMMU_SID */
    UINT32 sidMask;  /* DAGU_ADSP_SMMU_SID_MASK */
    UINT32 streams;  /* stream-match groups (IDR0) */
    UINT32 banks;    /* context banks (IDR1) */
    UINT32 pages;    /* 4 KiB pages before the context banks */
    UINT32 bank;     /* the shared bypass bank */
    UINT32 slot;     /* stream-match slot used (0xffffffff = none) */
    UINT32 smr;
    UINT32 s2cr;
    UINT32 protectedStreams; /* stream-match slots skipped because they belong to another device */
} DaguAudioSmmuInfo;

enum {
    DaguAudioSmmuOk = 0,
    DaguAudioSmmuArgument = -1,
    DaguAudioSmmuNoWindow = -2,
    DaguAudioSmmuGeometry = -3,   /* the register geometry is not one this code understands */
    DaguAudioSmmuNoSlot = -4,     /* every stream-match slot is taken */
    DaguAudioSmmuBusyBank = -5,   /* the shared bank is translating; refuse to steal it */
    DaguAudioSmmuReadback = -6,   /* a write did not read back */
};

/* ---- hardware half ---- */

#if defined(DAGU_AUDIO_KERNEL) || defined(__DOXYGEN__)

/* Maps DAGU_CMD_DB_PHYS read-only, parses it and unmaps. Nothing is written to the window. */
INT32 dagu_audio_cmddb_survey(DaguAudioCmdDbInfo *out);

/* Casts (enable) or drops (!enable) the lcx.lvl and lmx.lvl proxy votes of the ADSP through
 * Active TCS 1 of RSC DRV-2. TCS 0 is the console's/USB's and is never touched here: sharing it
 * with the audio stack shows up as a random -EBUSY later, not as an audio error. enable = TRUE
 * votes the TURBO (384) index of both resources, enable = FALSE votes index 0 (off). */
INT32 dagu_audio_rpmh_vote_adsp(const DaguAudioCmdDbInfo *db, BOOL enable);

/* Puts the ADSP's stream (SID 0x1801, mask 0x0f) into the shared bypass bank of apps_smmu,
 * reusing an existing bypass mapping when the firmware already made one. `out` may be null. */
INT32 dagu_audio_smmu_bypass_adsp(DaguAudioSmmuInfo *out);

#endif /* DAGU_AUDIO_KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* DAGU_RPMH_VOTE_H */
