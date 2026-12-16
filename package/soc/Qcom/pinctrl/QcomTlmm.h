/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 ("kona"; dagu = Xiaomi Pad 6) TLMM pin controller: the ONE authority for the pin
 * register geometry, the ctl word's bit fields, and every read-modify-write of a pad.
 *
 * Why this file exists. Before Wave 1 four modules each carried their own copy of the same
 * arithmetic: the legacy QUP/TLMM header (tile offsets + a ctl encoder), and three drivers
 * that opened their own IOMemoryMap per pad (Touch, Wifi, Sensors/DaguHall), plus a dozen call
 * sites that wrote a *whole* ctl word. The copies agreed on the easy part (pull 1:0, func 5:2,
 * drive 8:6, OE 9) and disagreed on the one part that matters: pull-up is 3, not 2 (see below),
 * and a whole-word write clears bits the caller never looked at. Both classes of bug are silent:
 * a keeper reads back exactly like a pull-up until the pad is left floating, and an egpio bit
 * cleared by a blind write shows up as an input that never asserts.
 *
 * The three facts this unit pins down, each with its own source:
 *
 *   1. Geometry. pinctrl-kona.c:20-25 -- NORTH 0x00900000, SOUTH 0x00500000, WEST 0x00100000,
 *      REG_SIZE 0x1000; pinctrl-kona.c PINGROUP macro -- ctl_reg = base + REG_SIZE*id,
 *      io_reg = base + 0x4, intr_cfg = base + 0x8, intr_status = base + 0xc. This board's DT
 *      puts the controller at pinctrl@f000000, reg <0xf000000 0x1000000> (fdt.dts), i.e. the
 *      tiles are offsets inside one 16 MiB window.
 *
 *   2. The ctl word. pinctrl-msm.c:174-189 (msm_pinmux_set_mux) is the shape every write here
 *      copies: read the word, mask ONLY the field being changed, write it back -- and, because
 *      the egpio bit can be live in the same word, never write a value assembled from scratch.
 *      Fields: pull 1:0, mux 5:2, drive 8:6 (mA/2 - 1), OE 9. Bits 31:10 are NOT ours: on pads
 *      with egpio they carry the egpio present/enable pair, and on the rest they are reserved
 *      and read back non-zero on this SoC. QCOM_TLMM_CFG_MASK (0x3FF) is therefore the only
 *      write mask this unit ever uses, and the host test proves a 0xFFFFFC00 residue survives.
 *
 *   3. Pull encoding, the D6-2 trap. pinctrl-msm.c's msm_pinconf_pull and pinctrl-kona.c both
 *      encode 0 = NO_PULL, 1 = PULL_DOWN, 2 = KEEPER, 3 = PULL_UP. 2 is a *keeper* -- it holds
 *      whatever level was last driven and floats a pad that has no driver -- so a board row that
 *      wants a real pull-up must say 3. Touch/DaguTouchBoard.h said 2 through Wave 0 (D6-2).
 *
 * Mapping policy. One 4 KiB DaguMmioWindow per pad page, mapped lazily on first use and kept
 * for the lifetime of the kext (a pad's page is 4 KiB of uncached VA; a driver that pins two
 * pads holds two). A fixed table under a one-byte TAS lock decides who maps, so two probe
 * threads racing on one page produce one mapping -- the same contract DaguMmio's daguMmioMapOnce
 * already implements, reused rather than re-invented. Register RMWs take a second lock, so a
 * concurrent config of two pads on the same page cannot lose a field.
 *
 * Host tests bind pages by hand with qcomTlmmBindHostPage() (host builds only, same switch as
 * DaguMmio's host binding), which is how the suite exercises the RMW, the preserved high bits
 * and the three tile offsets without a device.
 *
 * Zero static constructors: every file-scope object in the .cpp is a zero-initialised POD (a
 * fixed window table and two one-byte locks). `nm QcomTlmm.o` shows no __GLOBAL__sub_I_* and
 * otool shows no __DATA,__mod_init_func slot.
 *
 * The surface is extern "C" with plain structs and macros, so the C units in this tree
 * (Touch/GeniSpi.c) and the kernel C++ units compile against exactly the same declarations.
 */
#ifndef QCOM_TLMM_H
#define QCOM_TLMM_H

#include "types.h"
/* DaguMmio owns the mapping primitive (daguMmioMapOnce) and the host-binding switch this
 * header's qcomTlmmBindHostPage() is gated on, so it travels with the pads. The path is written
 * relative to package/core/Common because that directory is on every module's include path (types.h
 * already needs it); package/core/Common/mmio on its own is not. */
#include "mmio/DaguMmio.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* A C++11 constexpr function has to be expressible as a single return, which qcomTlmmEncodeCtl
 * is -- so it is declared constexpr there and plain inline in C. That matters beyond elegance:
 * package/Wifi's pin-plan table is a file-scope `static const` array initialised with encoded ctl
 * words, and a non-constant initialiser would turn it into a static constructor, i.e. a
 * __mod_init_func slot in the kext. */
#if defined(__cplusplus)
#define QCOM_TLMM_CONSTEXPR constexpr
#else
#define QCOM_TLMM_CONSTEXPR
#endif

/* ============================================================================================
 * 1. Geometry: one 16 MiB window, three live tiles
 * ============================================================================================ */

#define QCOM_TLMM_BASE ((UINT64)0x0F000000ull)
#define QCOM_TLMM_SIZE ((UINT32)0x01000000u)
#define QCOM_TLMM_WEST ((UINT32)0x00100000u)
#define QCOM_TLMM_SOUTH ((UINT32)0x00500000u)
#define QCOM_TLMM_NORTH ((UINT32)0x00900000u)
/* One register block per GPIO, tile-relative. */
#define QCOM_TLMM_STRIDE ((UINT32)0x00001000u)
/* 1 MiB of stride-0x1000 blocks per tile. A gpio >= this is a typo, not a pad. */
#define QCOM_TLMM_GPIOS_PER_TILE ((UINT32)0x00000100u)

/* Per-pad register block (pinctrl-kona.c PINGROUP): ctl, io, interrupt config, interrupt status. */
#define QCOM_TLMM_CTL ((UINT32)0x00000000u)
#define QCOM_TLMM_IO ((UINT32)0x00000004u)
#define QCOM_TLMM_INTR_CFG ((UINT32)0x00000008u)
#define QCOM_TLMM_INTR_STATUS ((UINT32)0x0000000Cu)

/* ============================================================================================
 * 2. The ctl word
 *
 * QCOM_TLMM_CFG_MASK is the whole writable surface: every field below, nothing above bit 9.
 * ============================================================================================ */

/* Pull field, bits 1:0. NOT an arbitrary enum: the hardware order is none/down/keeper/up. */
#define QCOM_TLMM_PULL_NONE ((UINT32)0u)
#define QCOM_TLMM_PULL_DOWN ((UINT32)1u)
#define QCOM_TLMM_PULL_KEEPER ((UINT32)2u) /* holds the last driven level; a floating input */
#define QCOM_TLMM_PULL_UP ((UINT32)3u)     /* the real pull-up */

/* Drive field, bits 8:6, encoded as mA/2 - 1 (pinctrl-msm.c msm_pinconf_drive). */
#define QCOM_TLMM_DRV_2MA ((UINT32)0u)
#define QCOM_TLMM_DRV_4MA ((UINT32)1u)
#define QCOM_TLMM_DRV_6MA ((UINT32)2u)
#define QCOM_TLMM_DRV_8MA ((UINT32)3u)
#define QCOM_TLMM_DRV_10MA ((UINT32)4u)
#define QCOM_TLMM_DRV_12MA ((UINT32)5u)
#define QCOM_TLMM_DRV_14MA ((UINT32)6u)
#define QCOM_TLMM_DRV_16MA ((UINT32)7u)
#define QCOM_TLMM_DRV_CODE_MAX ((UINT32)7u)

/* Field layout and masks. */
#define QCOM_TLMM_CFG_PULL_SHIFT 0u
#define QCOM_TLMM_CFG_PULL_MASK ((UINT32)0x00000003u)
#define QCOM_TLMM_CFG_FUNC_SHIFT 2u
#define QCOM_TLMM_CFG_FUNC_MASK ((UINT32)0x0000003Cu)
#define QCOM_TLMM_CFG_DRV_SHIFT 6u
#define QCOM_TLMM_CFG_DRV_MASK ((UINT32)0x000001C0u)
#define QCOM_TLMM_CFG_OE_SHIFT 9u
#define QCOM_TLMM_CFG_OE ((UINT32)0x00000200u)
/* bits 9:0 -- the only bits this unit ever writes. */
#define QCOM_TLMM_CFG_MASK ((UINT32)0x000003FFu)
/* bits 31:10 -- egpio present/enable and reserved state. Read back, never written. */
#define QCOM_TLMM_CTL_PRESERVED_MASK ((UINT32)0xFFFFFC00u)

/* The mux slot count (pinctrl-kona.c PINGROUP: nfuncs = 10 today, 4 bits of room). */
#define QCOM_TLMM_FUNC_MAX ((UINT32)15u)

/* IO word: bit 0 is the pad's input level, bit 1 the output latch. */
#define QCOM_TLMM_IO_IN ((UINT32)0x00000001u)
#define QCOM_TLMM_IO_OUT ((UINT32)0x00000002u)

/* ============================================================================================
 * 3. Pure helpers (no mapping, no lock -- what the host tests pin down first)
 * ============================================================================================ */

/* True when `tile` is one of the three tiles this board wires up. */
static inline BOOL qcomTlmmTileValid(UINT32 tile)
{
    return (tile == QCOM_TLMM_WEST || tile == QCOM_TLMM_SOUTH || tile == QCOM_TLMM_NORTH) ? TRUE
                                                                                           : FALSE;
}

/* Absolute physical address of one pad's register block. Pure arithmetic: no bounds check on
 * `gpio` (that is qcomTlmmPinBase's callers' job through qcomTlmmConfig). */
static inline UINT64 qcomTlmmPinBase(UINT32 tile, UINT32 gpio)
{
    return QCOM_TLMM_BASE + (UINT64)tile + (UINT64)gpio * (UINT64)QCOM_TLMM_STRIDE;
}

/* The ctl word for a fresh configuration: func/pull/drive/OE only, bits 31:10 zero.
 *
 * This is the *encoder*, not a writer. qcomTlmmConfig() takes the existing word, masks
 * QCOM_TLMM_CFG_MASK out of it and ORs this value in, which is why a caller can use this
 * function for a table (a board pin plan) without ever being able to clobber egpio.
 *
 * Out-of-range inputs are masked to their field width rather than trapped: this must stay
 * constexpr-compatible for static tables in C++11, where a branch would need a second return. */
static inline QCOM_TLMM_CONSTEXPR UINT32 qcomTlmmEncodeCtl(UINT32 func, UINT32 pull, UINT32 drvCode,
                                                           BOOL oe)
{
    return ((func & 0xFu) << QCOM_TLMM_CFG_FUNC_SHIFT) | ((pull & 0x3u) << QCOM_TLMM_CFG_PULL_SHIFT) |
           ((drvCode & 0x7u) << QCOM_TLMM_CFG_DRV_SHIFT) | (oe ? QCOM_TLMM_CFG_OE : (UINT32)0u);
}

/* The value qcomTlmmConfig() would leave in the ctl word, given what is there now. Exposed so a
 * caller can log or assert the transition without a second RMW. */
static inline UINT32 qcomTlmmCtlApply(UINT32 current, UINT32 func, UINT32 pull, UINT32 drvCode,
                                      BOOL oe)
{
    return (current & ~QCOM_TLMM_CFG_MASK) | qcomTlmmEncodeCtl(func, pull, drvCode, oe);
}

/* ============================================================================================
 * 4. Register operations (implemented in QcomTlmm.cpp)
 *
 * All four return FALSE -- and touch nothing -- when the tile is not one of the three above, the
 * gpio is out of range, an output pointer is NULL, or the pad's page could not be mapped.
 * "Touched nothing" is load-bearing: a probe that fails here must be able to say so instead of
 * leaving a half-configured pad behind.
 * ============================================================================================ */

/* Program one pad: function slot, pull, drive, output enable. Only ctl[9:0] is written; every
 * other bit in the word (egpio included) is read back and preserved. The IO word is NOT touched:
 * a caller that wants a defined level first calls qcomTlmmSetOut() while the pad is still an
 * input (the output latch is preloaded and the pad does not glitch when OE comes on). */
BOOL qcomTlmmConfig(UINT32 tile, UINT32 gpio, UINT32 func, UINT32 pull, UINT32 drvCode, BOOL oe);

/* Drive the output latch (IO bit 1) high or low, preserving the rest of the IO word. */
BOOL qcomTlmmSetOut(UINT32 tile, UINT32 gpio, BOOL high);

/* Read the pad's input level (IO bit 0). */
BOOL qcomTlmmReadIn(UINT32 tile, UINT32 gpio, BOOL *outHigh);

/* Read the whole ctl word, for a report or a test. */
BOOL qcomTlmmReadCtl(UINT32 tile, UINT32 gpio, UINT32 *outCtl);

#if defined(DAGU_MMIO_HOST)
/* Host-test binding: point one (tile, gpio) at caller-owned memory instead of mapping hardware.
 * `page` must be at least one 4 KiB stride and must outlive every access. NULL unbinds. Not
 * available in a kernel build -- binding an arbitrary kernel VA to a pad is not a thing a driver
 * may do. */
BOOL qcomTlmmBindHostPage(UINT32 tile, UINT32 gpio, VOID *page);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* QCOM_TLMM_H */
