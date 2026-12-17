/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (SM8250-AC "kona") RPMh: the one authority for the AOP command database, the AP's
 * RSC DRV-2 Active TCS slots, and the per-client ARC level aggregation every driver in this
 * tree votes through.
 *
 * Where it lives. This file IS the module (package/soc/Qcom/rpmh, built into libDaguQcom.a).
 * Every caller -- drivers/Usb, Bluetooth, Media/Audio and Media/Video -- includes
 * `#include "soc/Qcom/rpmh/DaguRpmh.h"` directly via `-I package` and links this single
 * implementation with no duplicate symbols. Nothing else in the tree names a TCS or maps
 * 0x18220000 / 0x80860000.
 *
 * Why it exists. DRV-2 of APPS RSC (0x18220000) exposes exactly TWO Active TCS
 * (qcom,tcs-config = <2 2 0 3 1 3 3 1>: ACTIVE_TCS 2). Through v150 three modules each
 * hand-rolled the same code against their own pinned slot: UsbDagu on TCS 0
 * (DaguUsbCdc.cpp, DAGU_RSC_ACTIVE_TCS), Media/Audio on TCS 1 (DaguRpmhVote.cpp,
 * DAGU_ADSP_RSC_TCS_INDEX), and Media/Video (IRIS2) now needs mmcx.lvl + mx.lvl from a
 * third context. With two slots and three clients, per-driver slot ownership is over: a
 * slot is a *shared, leased* resource. This module is the only place that decides which
 * slot a request uses, and the only place that knows the register sequence.
 *
 * The pieces, deliberately separable:
 *
 *   A. ParseCmdDbEntry() / LookupLevelIndex()   pure: a byte buffer in, a resource out. No
 *      IOKit, no MMIO, no globals -- the host test feeds it synthetic images (and so does
 *      every console command that wants to print what the AOP actually published).
 *
 *   B. SendActive()   the RSC DRV-2 Active-mode transaction: claim a slot out of {0,1} in the
 *      software ownership bitmap, confirm it is not still holding a foreign request, program
 *      the commands, clear the completion latch, raise AMC + TRIGGER, poll IRQ_STATUS,
 *      reclaim, release. This is also the path a raw VRM vote (voltage/enable/mode words at
 *      `addr + {0x0,0x4,0x8}`) uses, which is what UsbDagu's LDO bring-up and Bluetooth's five
 *      rails ride on.
 *
 *   C. VoteArcLevel() / VoteArcBatch()   a *max-of-clients* aggregator over the ARC level
 *      resources (mmcx.lvl, mx.lvl, lcx.lvl, lmx.lvl, cx.lvl, ...). This is the part that
 *      makes two slots safe: a client never writes its own level straight to the AOP, it
 *      writes "at least this level", the module keeps every client's request, and the
 *      hardware only ever sees max(all clients). Client A dropping to 0 therefore cannot
 *      brown out client B, which is exactly the failure mode of the old shared-slot code.
 *
 *   D. QueryResource() / GetStats()   read-only diagnostics for the console commands.
 *
 * Hardware geometry. Every constant below is this board's, taken from the code that already
 * votes RPMh here and cross-checked against rpmh-rsc.c / rpmh-regulator.c:
 *
 *   reserved-memory@80860000 "qcom,cmd-db", 0x20000 bytes (package/drivers/Usb/DaguUsbHw.h:113)
 *   rsc@18200000 drv-2 = 0x18220000, 0x10000 bytes, qcom,tcs-offset = 0xd00 (DaguUsbHw.h:115)
 *   TCS stride 672, command stride 20, no drv-version switch (rpmh-rsc.c on this kernel)
 *   per-TCS registers CONTROL 0x14 / CMD_ENABLE 0x1C / CMD_MSGID 0x30 / CMD_ADDR 0x34 /
 *   CMD_DATA 0x38 / CMD_WAIT_FOR_CMPL 0x10; the completion IRQ latch (ENABLE 0x00 / STATUS
 *   0x04 / CLEAR 0x08) lives INSIDE the TCS region, i.e. at 0x0D00/0x0D04/0x0D08 of DRV-2
 *   -- reading DRV-2 + 0x04 returns a constant 0 and the poll times out with -110
 *   (DaguRpmhVote.cpp has the full derivation and the phase-B evidence).
 *
 * Two rules are load-bearing and are asserted in the host test rather than trusted:
 *
 *   1. A request whose level is above the resource's whole table is REJECTED, never clamped.
 *      Silently voting the highest corner is how a driver gets a rail it did not ask for.
 *   2. When both Active TCS are busy, SendActive() writes NOTHING and returns -EBUSY. The
 *      busy probe is read-only, so a refused request cannot corrupt a neighbour's vote.
 *
 * Slot ownership is a software fact first (rpmh-rsc.c's `tcs_in_use` bitmap, :537-600/:661).
 * `used[kActiveTcsCount]` is claimed while the module lock is held and BEFORE the first
 * register of the transaction is written; the hardware read-back of CONTROL.TRIGGER /
 * CMD_ENABLE is the second opinion, not the source of truth. That ordering is what closes the
 * old race -- a reclaim write whose effect has not reached the bus yet reads "free" and would
 * let a second request re-program a TCS the first one still owns -- because the bitmap cannot
 * lag behind a write this thread has not issued. The bitmap is released on every exit path,
 * success, timeout and refusal alike, under the same lock, so a leaked slot is impossible.
 *
 * Kernel/host split. The whole logic compiles on the host: the only things that touch IOKit
 * are the default backend (window mapping + IODelay), which is compiled only when the TU
 * sees KERNEL (or -DDAGU_RPMH_KERNEL=1). A host test injects a fake register file + fake
 * cmd-db through RpmhBackend and exercises every path including TCS contention and timeouts.
 *
 * Zero static constructors: every file-scope object in the .cpp is a zero-initialised POD
 * (counters, a fixed track table, a one-byte TAS lock, and the raw IOMemoryMap pointers).
 * The module lock is `__atomic_test_and_set` on a byte, so there is no IOLockAlloc() and no
 * boot-order dependency: UsbDagu can call this in its earliest probe, before any
 * IOWorkLoop exists. `nm DaguRpmh.o` must show no __GLOBAL__sub_I_* and no __mod_init_func.
 *
 * This header is C++ only (namespace, enum class); every consumer in the tree is C++.
 */
#ifndef DAGU_RPMH_H
#define DAGU_RPMH_H

#include "types.h"

/* types.h deliberately does not define TRUE/FALSE (EDK2 and IOKit both bring their own). The
 * guards keep whatever the including unit already has -- the same pattern as DaguSpmiV5.h, so
 * a kernel unit and a host test compile the same header. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* The XNU record always carries -DKERNEL; the host test does not. One derived switch keeps
 * the .cpp readable and lets a non-XNU build ask for the hardware half explicitly. */
#if defined(KERNEL) && !defined(DAGU_RPMH_HOST_TEST) && !defined(DAGU_RPMH_KERNEL)
#define DAGU_RPMH_KERNEL 1
#endif

#ifdef __cplusplus

namespace dagu_qcom {

/* ============================================================================================
 * 1. Hardware geometry (SM8250 "kona", this board's own device tree)
 * ============================================================================================ */

/* reserved-memory@80860000, compatible "qcom,cmd-db": the AOP resource database. Ordinary
 * reserved RAM, not a register block, so it is read through a plain pointer. */
constexpr UINT64 kCmdDbPhys = 0x80860000ULL;
constexpr UINT32 kCmdDbSize = 0x00020000u; /* 128 KiB */

/* rsc@18200000 drv-2: the DRV the AP drives (qcom,drv-id = 2). */
constexpr UINT64 kAppsRscDrv2Phys = 0x18220000ULL;
constexpr UINT32 kAppsRscSize = 0x00010000u; /* 64 KiB */

/* TCS geometry. qcom,tcs-offset = 0xd00, and this kernel has exactly one layout:
 * RSC_DRV_TCS_OFFSET 672, RSC_DRV_CMD_OFFSET 20. There is deliberately no drv-version
 * switch -- the reference helper's v3+ offsets land on the wrong registers here. */
constexpr UINT32 kTcsOffset = 0x0D00u;
constexpr UINT32 kTcsStride = 672u;
constexpr UINT32 kCmdStride = 20u;
constexpr UINT32 kActiveTcsCount = 2u;  /* qcom,tcs-config -> ACTIVE_TCS 2, slots 0 and 1 */
constexpr UINT32 kMaxCmdsPerTcs = 16u;  /* CMD_ENABLE is a 16-bit mask per TCS */

/* R1, as a compile-time fact instead of a comment. The leased-slot design, the ownership bitmap
 * and the per-slot statistics are all sized by this number, so a board whose tcs-config moved
 * must fail to build rather than silently fall back to two. */
static_assert(kActiveTcsCount == 2u,
              "APPS RSC DRV-2 declares ACTIVE_TCS 2 (qcom,tcs-config = <2 2 0 3 1 3 3 1>)");

/* Per-TCS register offsets, relative to one TCS's base
 * (rsc + kTcsOffset + kTcsStride * tcs). */
constexpr UINT32 kTcsCmdWaitForCmpl = 0x10u;
constexpr UINT32 kTcsControl = 0x14u;
constexpr UINT32 kTcsStatus = 0x18u;
constexpr UINT32 kTcsCmdEnable = 0x1Cu;
constexpr UINT32 kTcsCmdMsgId = 0x30u;
constexpr UINT32 kTcsCmdAddr = 0x34u;
constexpr UINT32 kTcsCmdData = 0x38u;
constexpr UINT32 kTcsCmdStatus = 0x3Cu;

/* The completion IRQ latch is DRV-wide (one bit per TCS) and lives at the TCS region base,
 * i.e. rsc + kTcsOffset + these. */
constexpr UINT32 kDrvIrqEnable = 0x00u;
constexpr UINT32 kDrvIrqStatus = 0x04u;
constexpr UINT32 kDrvIrqClear = 0x08u;

/* TCS_CONTROL bits (rpmh-rsc.c TCS_AMC_MODE_*). */
constexpr UINT32 kTcsAmcModeEnable = 1u << 16;
constexpr UINT32 kTcsAmcModeTrigger = 1u << 24;

/* CMD_MSGID fields: length 8, request a response, write. */
constexpr UINT32 kCmdMsgIdLen = 8u;
constexpr UINT32 kCmdMsgIdRespReq = 1u << 8;
constexpr UINT32 kCmdMsgIdWrite = 1u << 16;

/* CMD_STATUS bits worth naming even though the poll uses the IRQ latch (the kernel's
 * rpmh_rsc_send_data polls this one; the console polls STATUS because it is the field the
 * reference sequence verified on this board). */
constexpr UINT32 kCmdStatusIssued = 1u << 8;
constexpr UINT32 kCmdStatusComplete = 1u << 16;

/* Bounds. A rail vote is tens of microseconds; the poll budget is the reference's 50 ms. */
constexpr UINT32 kPollTries = 10000u;
constexpr UINT32 kPollDelayUs = 5u;
/* Both Active TCS busy: short waits then -EBUSY. 200 * 10 us = 2 ms. */
constexpr UINT32 kBusyRetries = 200u;
constexpr UINT32 kBusyRetryUs = 10u;
/* Module lock: bounded so a wedged holder cannot hang a probe thread for ever. The lock is
 * held across at most one TCS transaction (50 ms worst case), so 200 ms is generous. */
constexpr UINT32 kLockTries = 200000u;
constexpr UINT32 kLockSpinUs = 1u;

/* ============================================================================================
 * 2. Command database geometry
 *
 *   0     u32 version
 *   4     u32 magic 0x0c0330db
 *   8     8 * 16-byte slave records {u16 id, u16 header_offset, u16 data_offset, u16 cnt,
 *                                    u16 version, u16 reserved[3]}
 *   136   u32 checksum
 *   140   u32 reserved
 *   144   data area; header/data offsets are relative to byte 144
 *
 * An entry is 24 bytes {u8 name[8], u32 priority0, u32 priority1, u32 address,
 * u16 aux_len, u16 aux_offset}. For an ARC resource the aux data is the 16-bit level table
 * and an RPMh request carries the *index* of a level, not the level.
 * ============================================================================================ */
constexpr UINT32 kCmdDbMagic = 0x0c0330dbu;
constexpr UINT32 kCmdDbHeaderBytes = 144u;
constexpr UINT32 kCmdDbSlaveCount = 8u;
constexpr UINT32 kCmdDbSlaveBytes = 16u;
constexpr UINT32 kCmdDbEntryBytes = 24u;
constexpr UINT32 kCmdDbNameBytes = 8u;
constexpr UINT32 kCmdDbChecksumOffset = 136u;
constexpr UINT32 kCmdDbReservedOffset = 140u;
/* One ARC level table holds at most 16 entries (QCOM_RPMH_MAX_LEVELS). */
constexpr UINT32 kMaxLevels = 16u;
/* A resource name is an 8-byte field plus the trailing NUL of a C string. */
constexpr UINT32 kResourceNameBytes = 9u;

/* ============================================================================================
 * 3. Tracked ARC resources and clients
 * ============================================================================================ */

/* Fixed capacity, .bss only: no heap, no static constructor, no growth path. 16 distinct ARC
 * resources is more than this SoC's proxy-voter set (mmcx/mx/lcx/lmx/cx plus future rails). */
constexpr UINT32 kMaxArcResources = 16u;
/* Client columns of the aggregate table. kBluetooth was added in wave 1 when the BT probe gave
 * up its private 0x18220000/0x80860000 maps and its hard-coded share of TCS 1: its five rails
 * are raw VRM votes (SendActive), but the client id is still a first-class column so a future
 * ARC vote from BT aggregates instead of overwriting somebody else's.
 *
 * kSlpi was added in S3-1 for the sensor DSP (PAS 12). The ADSP path votes lcx.lvl/lmx.lvl
 * TURBO through kAudio while it boots, and the SSC needs the same two rails raised for its own
 * load. A separate column is what keeps ClearClientVotes(kSlpi) from lowering the ADSP's vote:
 * borrowing another client's column would be exactly the cross-client brown-out this module
 * exists to prevent. */
constexpr UINT32 kMaxClients = 7u;
constexpr UINT32 kInvalidTcs = 0xFFFFFFFFu;

/* ============================================================================================
 * 4. Result codes (Linux errno spellings where one exists, so callers can print them)
 * ============================================================================================ */
constexpr INT32 kRpmhOk = 0;
constexpr INT32 kRpmhNoMagic = -2;          /* not a cmd-db image (short or bad magic) */
constexpr INT32 kRpmhCorrupt = -3;          /* an offset/count/aux range leaves the image */
constexpr INT32 kRpmhNoLevels = -4;         /* the resource has no ARC level table */
constexpr INT32 kRpmhNotFound = -5;         /* no entry of that name in the database */
constexpr INT32 kRpmhLevelUnsupported = -6; /* requested level is above the whole table */
constexpr INT32 kRpmhTooMany = -7;          /* too many commands / votes / tracked rails */
constexpr INT32 kRpmhNoWindow = -12;        /* cmd-db or RSC window unavailable */
constexpr INT32 kRpmhBusy = -16;            /* both Active TCS busy, or the module lock */
constexpr INT32 kRpmhArgument = -22;        /* null/garbage argument */
constexpr INT32 kRpmhTimeout = -110;        /* the TCS never raised its completion latch */

/* ============================================================================================
 * 5. Types
 * ============================================================================================ */

/* One parsed database entry. `levels` is the ARC corner table in index order; level_count is
 * 0 for a resource with no aux table (a VRM LDO, for instance), which is legal: such a
 * resource is voted with a raw SendActive() and never through VoteArcLevel(). */
struct RpmhResource {
    char name[kResourceNameBytes]; /* NUL padded, 8 significant bytes */
    UINT32 addr;                   /* RPMh data address the request writes */
    UINT16 levels[kMaxLevels];
    UINT32 level_count;
    BOOL valid;
};

/* One command written into a TCS: the RPMh data address and the 32-bit word. wait_cmpl
 * defaults to TRUE; a command with wait_cmpl = FALSE is issued but not waited for (its bit
 * stays out of CMD_WAIT_FOR_CMPL). */
struct RpmhCmd {
    UINT32 addr;
    UINT32 data;
    BOOL wait_cmpl;

    RpmhCmd() : addr(0u), data(0u), wait_cmpl(TRUE) {}
    RpmhCmd(UINT32 a, UINT32 d, BOOL wait = TRUE) : addr(a), data(d), wait_cmpl(wait) {}
};

/* One "at least this level" request for an ARC resource. */
struct RpmhArcVote {
    const char* name;
    UINT32 vlvl;
};

/* Who is voting. The enum is the table's column index, kCount is the array bound (and must stay
 * equal to kMaxClients -- asserted in the host test). */
enum class RpmhClient : UINT32 {
    kUsb = 0,
    kAudio = 1,
    kVideo = 2,
    kDisplay = 3,
    kGpu = 4,
    kBluetooth = 5,
    kSlpi = 6,
    kCount = 7,
};

/* One tracked rail as the diagnostics see it. client_vlvl is what each client asked for;
 * applied_vlvl/applied_idx are what the module last put on the wire (0/0 before the first
 * successful transaction or after a full release). */
struct RpmhTrackInfo {
    BOOL used;
    char name[kResourceNameBytes];
    UINT32 addr;
    UINT32 level_count;
    UINT32 applied_vlvl;
    UINT32 applied_idx;
    UINT32 client_vlvl[kMaxClients];
};

struct RpmhStats {
    BOOL initialized;   /* Init() succeeded */
    BOOL cmdDbReady;    /* the cmd-db window mapped and its magic checks out */
    BOOL rscReady;      /* the RSC DRV-2 window mapped */
    BOOL backendInjected; /* a test/board backend installed instead of the kernel one */

    /* DRV-2 + 0x00 as this board's DRV reports it, which is the word the old Bluetooth probe
     * read for its TCS-layout sanity check (`(v >> 16) & 0xff`). 0 in a host test. */
    UINT32 rscDrvId;

    UINT32 sends;       /* completed Active TCS transactions */
    UINT32 failures;    /* every failed transaction (timeouts and busy refusals) */
    UINT32 timeouts;    /* -110 */
    UINT32 busy;        /* -16 because both Active TCS were busy */
    UINT32 lockTimeouts;/* -16 because the module lock did not come free */
    UINT32 tcs_used[kActiveTcsCount];
    /* The software ownership bitmap (`used[]`). Always all-clear between transactions: a
     * snapshot taken outside one can only ever show a slot owned if a transaction is in flight,
     * which the module lock makes unobservable. It is exposed so the host test can prove the
     * claim is released on the timeout path as well as the success path. */
    BOOL tcs_owned[kActiveTcsCount];
    UINT32 tracked;     /* used entries of arcs[] */
    RpmhTrackInfo arcs[kMaxArcResources];
};

/* ============================================================================================
 * 6. Platform backend
 *
 * The kernel installs a default one (window mapping, IODelay, cmd-db pointer). A host test,
 * or a board that maps its windows differently, installs its own with SetBackendForTest().
 * Offsets are relative to the RSC DRV-2 base (0x18220000), so a fake is one flat register
 * file of kAppsRscSize bytes.
 * ============================================================================================ */
struct RpmhBackend {
    void* context;
    UINT32 (*read32)(void* context, UINT32 offset);
    void (*write32)(void* context, UINT32 offset, UINT32 value);
    void (*udelay)(void* context, UINT32 microseconds);
    /* Returns the cmd-db bytes and their length, or NULL when the window is unavailable. */
    const UINT8* (*cmd_db)(void* context, UINTN* bytes);
};

/* ============================================================================================
 * 7. Public API
 * ============================================================================================ */

/* ---- A. pure cmd-db half (no state, no backend, callable from anywhere) ---- */

/* Parses one entry out of a caller-supplied database image. Fills out->name/addr/levels/
 * level_count and sets valid = TRUE on success. Returns kRpmhOk, or kRpmhArgument /
 * kRpmhNoMagic / kRpmhCorrupt / kRpmhNotFound. `res_name` longer than 8 bytes is rejected:
 * the field cannot hold it, so a 9-byte name would silently alias another resource. */
INT32 ParseCmdDbEntry(const UINT8* db, UINTN db_size, const char* res_name, RpmhResource* out);

/* The ARC level index for a request of at least vlvl, mirroring rpmh_regulator_level_index:
 *   vlvl == 0            -> index 0 (the off vote; index 0 is "no vote" for every ARC rail)
 *   vlvl >  0, covered   -> the first index whose level is >= vlvl
 *   vlvl >  whole table  -> kRpmhLevelUnsupported, and *out_idx is left alone
 * out_exact (optional) says whether that table entry equals vlvl exactly. A request that is
 * above the table is NEVER clamped: a driver asking for a corner that does not exist must
 * hear about it, not silently get the top corner. */
INT32 LookupLevelIndex(const RpmhResource& resource, UINT32 vlvl, UINT32* out_idx,
                       BOOL* out_exact);

/* ---- initialisation ---- */

/* Maps the RSC DRV-2 window (and, best effort, the cmd-db) and arms the module. Idempotent.
 * A cmd-db that cannot be mapped is reported through GetStats().cmdDbReady and does not fail
 * init: raw VRM votes (SendActive) work without it, only the ARC votes need the database. */
INT32 Init();

/* Installs a backend (host test or an alternative platform). Resets the tracked table and
 * the counters: the resources a previous database described are no longer valid. */
void SetBackendForTest(const RpmhBackend& backend);

/* Drops the tracked table, the counters and the backend. Test-only: a kernel build that
 * calls this loses its window bookkeeping (the mappings themselves stay). */
void ResetForTest();

/* Test-only: sets or clears one entry of the software ownership bitmap without touching a
 * register. A real transaction can never observe both slots owned (the module lock spans
 * claim -> reclaim), so this is the only way to exercise "the bitmap is full -> refuse,
 * write nothing, even though the hardware reads free" -- the exact state the bitmap exists
 * to make impossible. Out-of-range indices are ignored. */
void SetTcsOwnerForTest(UINT32 tcs, BOOL owned);

/* ---- B. Active TCS transactions ---- */

/* Writes `count` commands (1..kMaxCmdsPerTcs) through one free Active TCS of DRV-2.
 * The slot is claimed under the module lock from {0,1} in two steps, in this order:
 *   1. the software ownership bitmap: `used[slot]` set means somebody (this module, a moment
 *      ago) owns the slot, and no register read can argue with that;
 *   2. the hardware second opinion: CONTROL.TRIGGER clear AND CMD_ENABLE zero.
 * The claim is recorded before the first register of the transaction is written and cleared on
 * every exit path, so the bitmap never lags behind a write this thread issued.
 * When neither slot passes both checks the call waits (kBusyRetries * kBusyRetryUs) and then
 * returns kRpmhBusy having written NOTHING.
 * Returns kRpmhOk, kRpmhArgument, kRpmhBusy or kRpmhTimeout (the TCS was reclaimed anyway,
 * so the next caller sees it free). */
INT32 SendActive(const RpmhCmd* cmds, UINT32 count);

/* ---- C. ARC level aggregation ---- */

/* Records `client`'s request of `vlvl` for the named ARC rail and applies max(all clients).
 * The transaction is skipped when the aggregate index is already what the hardware holds.
 * On any error -- including a level above the table -- no register is written and no client
 * record changes. out_applied_vlvl/out_applied_idx (both optional) report the aggregate that
 * the hardware now holds. */
INT32 VoteArcLevel(RpmhClient client, const char* res_name, UINT32 vlvl,
                   UINT32* out_applied_vlvl = nullptr, UINT32* out_applied_idx = nullptr);

/* Same, for several rails of one client (mmcx.lvl + mx.lvl, lcx.lvl + lmx.lvl, ...) in ONE
 * TCS transaction. Every vote is resolved and every level index computed first: one bad
 * entry rejects the whole batch before anything is written. Duplicate names are rejected
 * (two writes to one address in one transaction is never what a caller means). On a failed
 * transaction no client record changes, so the aggregate table can never hold a value the
 * hardware was not told about. */
INT32 VoteArcBatch(RpmhClient client, const RpmhArcVote* votes, UINT32 count);

/* Drops every rail this client has a non-zero vote on, in as few transactions as the 16
 * commands-per-TCS limit allows. Other clients keep theirs (the aggregate falls back to
 * their max). */
INT32 ClearClientVotes(RpmhClient client);

/* ---- D. diagnostics (read-only: never writes a TCS) ---- */

/* Maps (once) and parses the cmd-db for one resource. Console commands print this. */
INT32 QueryResource(const char* res_name, RpmhResource* out);

/* The shared command-database image: the module's one mapping of reserved-memory@80860000, or
 * whatever image a test backend supplies. This exists so a caller that wants to walk the whole
 * database (Media/Audio's console survey reports version/checksum/slave/priority/aux geometry, not
 * just one address) reads the module's window instead of mapping and unmapping its own copy on
 * every call. The pointer stays valid for the life of the kernel; the caller must not write
 * through it.
 * Returns kRpmhOk and fills both outputs, or kRpmhArgument (no output pointer),
 * kRpmhNoWindow (no cmd-db mapping / no callback) -- it never maps anything itself. */
INT32 CmdDbImage(const UINT8** out_db, UINTN* out_bytes);

/* Snapshot of the module state: init flags, counters, the tracked rails and their
 * aggregates. Safe to call at any time; a busy module lock yields a counters-only snapshot. */
void GetStats(RpmhStats* out);

} /* namespace dagu_qcom */

#endif /* __cplusplus */

#endif /* DAGU_RPMH_H */
