// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for package/soc/Qcom/pinctrl: QcomTlmm.h's geometry and field layout, and
// QcomTlmm.cpp's read-modify-write.
//
// The three things this suite exists to make impossible:
//
//   1. Losing bits 31:10 of the ctl word. On a kona pad with egpio those bits are the egpio
//      present/enable pair, and on the rest they read back non-zero anyway; a driver that writes a
//      freshly assembled ctl word clears them, and the symptom is an input that never asserts or
//      an output that never drives. The fake page is pre-filled with 0xFFFFFC00 and every write
//      has to leave it there.
//   2. Pull-up being 2. 2 is KEEPER on this controller -- it holds the last driven level and
//      leaves an undriven pad floating -- so PULL_UP must be 3. That was bug D6-2, and the
//      encoded ctl words of this board's own pin plans are checked here against the numbers the
//      board headers spell out (0x003, 0x007, 0x201, 0x3C3).
//   3. Tile aliasing. gpio is tile-relative: 0x0F900000 + 20*0x1000 and 0x0F500000 + 20*0x1000
//      are different pads, and a page table keyed by anything but the absolute address would
//      serve one pad's registers for the other.
//
// The kernel half maps real pages (via DaguMmio); the host half binds a page per (tile, gpio)
// through qcomTlmmBindHostPage, which is the same lookup path the kernel uses.
//
// Everything is -Wall -Wextra -Werror. No IOKit, no device.

#include "types.h"
#include "mmio/DaguMmio.h"
#include "pinctrl/QcomTlmm.h"

#include <cstdio>
#include <cstring>

namespace {

UINT32 gChecks = 0u;
UINT32 gFailures = 0u;

VOID Check(bool condition, const char *what)
{
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::printf("  FAIL %s\n", what);
    }
}

VOID CheckU32(UINT32 got, UINT32 want, const char *what)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        std::printf("  FAIL %s (got 0x%08x want 0x%08x)\n", what, got, want);
    }
}

VOID CheckU64(UINT64 got, UINT64 want, const char *what)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        std::printf("  FAIL %s (got 0x%llx want 0x%llx)\n", what, (unsigned long long)got,
                    (unsigned long long)want);
    }
}

VOID Section(const char *name)
{
    std::printf("- %s\n", name);
}

/* A pad page as the module sees it: 0x1000 bytes of caller-owned memory. */
struct FakePage {
    UINT32 words[QCOM_TLMM_STRIDE / 4u];
};

FakePage gPageA;   /* NORTH 20  */
FakePage gPageB;   /* NORTH 20W */
FakePage gPageC;   /* SOUTH 20  */
FakePage gPageD;   /* WEST 20   */
FakePage gPageE;   /* NORTH 200 */

constexpr UINT32 kCtlWord = 0u;
constexpr UINT32 kIoWord = 1u; /* 0x4 / 4 */

UINT32 Ctl(const FakePage &page)
{
    return page.words[kCtlWord];
}

/* =============================================================================================
 * 1. Geometry and field layout
 * ============================================================================================= */

VOID GeometryFacts()
{
    Section("geometry");

    CheckU64(QCOM_TLMM_BASE, 0x0F000000ull, "the controller window is pinctrl@f000000");
    CheckU32(QCOM_TLMM_SIZE, 0x01000000u, "16 MiB controller window");
    CheckU32(QCOM_TLMM_WEST, 0x00100000u, "WEST tile");
    CheckU32(QCOM_TLMM_SOUTH, 0x00500000u, "SOUTH tile");
    CheckU32(QCOM_TLMM_NORTH, 0x00900000u, "NORTH tile");
    CheckU32(QCOM_TLMM_STRIDE, 0x00001000u, "one 4 KiB block per pad");
    CheckU32(QCOM_TLMM_GPIOS_PER_TILE, 0x00000100u, "256 pads per tile");
    CheckU32(QCOM_TLMM_CTL, 0x0u, "ctl is the block's first word");
    CheckU32(QCOM_TLMM_IO, 0x4u, "io is the second");
    CheckU32(QCOM_TLMM_INTR_CFG, 0x8u, "interrupt config is the third");
    CheckU32(QCOM_TLMM_INTR_STATUS, 0xCu, "interrupt status is the fourth");

    /* The three addresses this board's drivers already use, spelled out: a wrong tile or stride
       would silently address a neighbouring pad, so these are checked literally. */
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_NORTH, 20u), 0x0F914000ull, "WLAN_EN pad (NORTH 20)");
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_NORTH, 110u), 0x0F96E000ull, "hall lid pad (NORTH 110)");
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_NORTH, 121u), 0x0F979000ull, "hall tablet pad (NORTH 121)");
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_SOUTH, 39u), 0x0F527000ull, "touch IRQ pad (SOUTH 39)");
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_NORTH, 100u), 0x0F964000ull, "touch RST pad (NORTH 100)");
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_NORTH, 8u), 0x0F908000ull, "touch SPI MISO (NORTH 8)");
    CheckU64(qcomTlmmPinBase(QCOM_TLMM_WEST, 0u), 0x0F100000ull, "WEST pad 0");
    /* Same gpio, different tile: different pad. This is the aliasing the page table must not do. */
    Check(qcomTlmmPinBase(QCOM_TLMM_NORTH, 20u) != qcomTlmmPinBase(QCOM_TLMM_SOUTH, 20u),
          "the same gpio on two tiles is two pads");

    Check(qcomTlmmTileValid(QCOM_TLMM_NORTH) != FALSE, "NORTH is a tile");
    Check(qcomTlmmTileValid(QCOM_TLMM_SOUTH) != FALSE, "SOUTH is a tile");
    Check(qcomTlmmTileValid(QCOM_TLMM_WEST) != FALSE, "WEST is a tile");
    Check(qcomTlmmTileValid(0u) == FALSE, "no tile at offset 0");
    Check(qcomTlmmTileValid(0x00D00000u) == FALSE, "EAST is not wired on this board");

    Section("fields");
    /* The pull encoding, in the order the hardware defines it. 3 is the real pull-up. */
    CheckU32(QCOM_TLMM_PULL_NONE, 0u, "PULL_NONE = 0");
    CheckU32(QCOM_TLMM_PULL_DOWN, 1u, "PULL_DOWN = 1");
    CheckU32(QCOM_TLMM_PULL_KEEPER, 2u, "PULL_KEEPER = 2 (NOT pull-up)");
    CheckU32(QCOM_TLMM_PULL_UP, 3u, "PULL_UP = 3 (D6-2: this is the one a board row wants)");
    CheckU32(QCOM_TLMM_DRV_2MA, 0u, "2 mA is code 0");
    CheckU32(QCOM_TLMM_DRV_6MA, 2u, "6 mA is code 2");
    CheckU32(QCOM_TLMM_DRV_16MA, 7u, "16 mA is code 7 (mA/2 - 1)");
    CheckU32(QCOM_TLMM_CFG_MASK, 0x3FFu, "the writable surface is bits 9:0");
    CheckU32(QCOM_TLMM_CTL_PRESERVED_MASK, 0xFFFFFC00u, "bits 31:10 are not ours");
    CheckU32(QCOM_TLMM_CFG_OE, 0x200u, "OE is bit 9");
    CheckU32(QCOM_TLMM_IO_IN, 1u, "IO bit 0 is the input level");
    CheckU32(QCOM_TLMM_IO_OUT, 2u, "IO bit 1 is the output latch");
    /* The masks must not overlap and must add up to MASK. */
    CheckU32(QCOM_TLMM_CFG_PULL_MASK | QCOM_TLMM_CFG_FUNC_MASK | QCOM_TLMM_CFG_DRV_MASK |
                 QCOM_TLMM_CFG_OE,
             QCOM_TLMM_CFG_MASK, "the four fields tile bits 9:0 exactly");
}

VOID EncodeFacts()
{
    Section("encode");

    /* This board's own pin plans, which the board headers spell out as literals:
         pcie0_perst  pull-down(1) | func 0 | 2 mA | OE   = 0x201
         pcie0_clkreq pull-up(3)   | func 1 | 2 mA       = 0x007
         pcie0_wake   pull-up(3)   | func 0 | 2 mA       = 0x003
         wlan_en      pull-up(3)   | func 0 | 16 mA | OE = 0x3C3 */
    CheckU32(qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_DOWN, QCOM_TLMM_DRV_2MA, TRUE), 0x201u,
             "pcie0_perst ctl");
    CheckU32(qcomTlmmEncodeCtl(1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE), 0x007u,
             "pcie0_clkreq ctl");
    CheckU32(qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE), 0x003u,
             "pcie0_wake ctl");
    CheckU32(qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_16MA, TRUE), 0x3C3u,
             "wlan_en ctl");
    /* The hall pads: gpio function, pull-up, 2 mA, input. */
    CheckU32(qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE), 0x003u,
             "hall pad ctl");

    /* The encoder masks to the field width instead of trapping: it has to be usable in a static
       table, which a C++11 constexpr body with a branch cannot be. */
    CheckU32(qcomTlmmEncodeCtl(16u, 0u, 0u, FALSE), 0x000u, "func is 4 bits (16 wraps to 0)");
    CheckU32(qcomTlmmEncodeCtl(0u, 4u, 0u, FALSE), 0x000u, "pull is 2 bits (4 wraps to 0)");
    CheckU32(qcomTlmmEncodeCtl(0u, 0u, 8u, FALSE), 0x000u, "drive is 3 bits (8 wraps to 0)");

    /* CtlApply is "what qcomTlmmConfig would leave": the high bits of the current word survive. */
    CheckU32(qcomTlmmCtlApply(0xFFFFFC00u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE),
             0xFFFFFC03u, "apply keeps bits 31:10");
    CheckU32(qcomTlmmCtlApply(0x00000400u, 1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_6MA, TRUE),
             0x00000687u, "apply replaces bits 9:0 and keeps bit 10");
}

/* =============================================================================================
 * 2. The register operations over bound pages
 * ============================================================================================= */

VOID BindPages()
{
    Section("bind");

    std::memset(&gPageA, 0, sizeof(gPageA));
    std::memset(&gPageB, 0, sizeof(gPageB));
    std::memset(&gPageC, 0, sizeof(gPageC));
    std::memset(&gPageD, 0, sizeof(gPageD));
    std::memset(&gPageE, 0, sizeof(gPageE));

    /* Every page starts with the "reserved bits read back set" residue this SoC shows. */
    for (UINT32 i = 0u; i < QCOM_TLMM_STRIDE / 4u; i++) {
        gPageA.words[i] = QCOM_TLMM_CTL_PRESERVED_MASK;
        gPageB.words[i] = QCOM_TLMM_CTL_PRESERVED_MASK;
        gPageC.words[i] = QCOM_TLMM_CTL_PRESERVED_MASK;
        gPageD.words[i] = QCOM_TLMM_CTL_PRESERVED_MASK;
        gPageE.words[i] = QCOM_TLMM_CTL_PRESERVED_MASK;
    }
    gPageA.words[kIoWord] = QCOM_TLMM_IO_IN;
    gPageB.words[kIoWord] = QCOM_TLMM_IO_IN;
    gPageC.words[kIoWord] = QCOM_TLMM_IO_IN;
    gPageD.words[kIoWord] = QCOM_TLMM_IO_IN;

    Check(qcomTlmmBindHostPage(QCOM_TLMM_NORTH, 20u, gPageA.words) != FALSE, "NORTH 20 bound");
    Check(qcomTlmmBindHostPage(QCOM_TLMM_NORTH, 21u, gPageB.words) != FALSE, "NORTH 21 bound");
    Check(qcomTlmmBindHostPage(QCOM_TLMM_SOUTH, 20u, gPageC.words) != FALSE, "SOUTH 20 bound");
    Check(qcomTlmmBindHostPage(QCOM_TLMM_WEST, 20u, gPageD.words) != FALSE, "WEST 20 bound");
    Check(qcomTlmmBindHostPage(QCOM_TLMM_NORTH, 200u, gPageE.words) != FALSE, "NORTH 200 bound");
}

VOID ConfigPreservesHighBits()
{
    Section("config: preserved bits");

    /* NORTH 20 starts at 0xFFFFFC00 | (io word separately). Configure it as wlan_en. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_16MA, TRUE) !=
              FALSE,
          "configure NORTH 20 as wlan_en");
    CheckU32(Ctl(gPageA), 0xFFFFFC00u | 0x3C3u, "bits 31:10 survived and bits 9:0 are the plan");
    CheckU32(Ctl(gPageA) & QCOM_TLMM_CTL_PRESERVED_MASK, QCOM_TLMM_CTL_PRESERVED_MASK,
             "the high half is untouched");

    /* Re-configuring the same pad must not disturb them either -- this is the second write, the
       one that a "write the whole word" implementation would get wrong even if the first passed. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 0u, QCOM_TLMM_PULL_DOWN, QCOM_TLMM_DRV_2MA, FALSE) !=
              FALSE,
          "re-configure NORTH 20 as an input with a pull-down");
    CheckU32(Ctl(gPageA), 0xFFFFFC01u, "the high half survived the second write too");

    /* The IO word was never touched by config: a pad that is switched to an output must not have
       its output level changed behind the caller's back. */
    CheckU32(gPageA.words[kIoWord], QCOM_TLMM_IO_IN, "config left IO alone");

    /* A high-bit residue of a different shape (an egpio enable in bit 12, say) also survives. */
    gPageA.words[kCtlWord] = 0x00001C00u;
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) !=
              FALSE,
          "configure a muxed pin");
    CheckU32(Ctl(gPageA), 0x00001C07u, "an egpio bit at 12 survived a mux change");
}

VOID ConfigReadsAndWrites()
{
    Section("config: readback and IO");

    UINT32 ctl = 0u;
    Check(qcomTlmmReadCtl(QCOM_TLMM_NORTH, 21u, &ctl) != FALSE, "read NORTH 21's ctl");
    CheckU32(ctl, 0xFFFFFC00u, "and it is the untouched residue");

    /* SetOut is the IO word only: bit 1 on, everything else preserved. */
    Check(qcomTlmmSetOut(QCOM_TLMM_NORTH, 21u, TRUE) != FALSE, "drive NORTH 21 high");
    CheckU32(gPageB.words[kIoWord], QCOM_TLMM_IO_IN | QCOM_TLMM_IO_OUT, "IO bit 1 set, bit 0 kept");
    Check(qcomTlmmSetOut(QCOM_TLMM_NORTH, 21u, FALSE) != FALSE, "drive NORTH 21 low");
    CheckU32(gPageB.words[kIoWord], QCOM_TLMM_IO_IN, "IO bit 1 cleared, bit 0 kept");

    /* ReadIn is IO bit 0 and nothing else. */
    BOOL high = TRUE;
    Check(qcomTlmmReadIn(QCOM_TLMM_NORTH, 21u, &high) != FALSE, "read NORTH 21");
    Check(high != FALSE, "bit 0 set reads high");
    gPageB.words[kIoWord] = 0u;
    Check(qcomTlmmReadIn(QCOM_TLMM_NORTH, 21u, &high) != FALSE, "read NORTH 21 again");
    Check(high == FALSE, "bit 0 clear reads low");
    /* A high bit in IO must not be mistaken for the input level. */
    gPageB.words[kIoWord] = 0xFFFFFFFEu;
    Check(qcomTlmmReadIn(QCOM_TLMM_NORTH, 21u, &high) != FALSE, "read with the high bits set");
    Check(high == FALSE, "only bit 0 is the level");
}

VOID TilesDoNotAlias()
{
    Section("tiles");

    /* Same gpio on two tiles: two pages, two independent ctl words. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) !=
              FALSE,
          "configure NORTH 20");
    Check(qcomTlmmConfig(QCOM_TLMM_SOUTH, 20u, 0u, QCOM_TLMM_PULL_DOWN, QCOM_TLMM_DRV_2MA, FALSE) !=
              FALSE,
          "configure SOUTH 20");
    Check(qcomTlmmConfig(QCOM_TLMM_WEST, 20u, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA, FALSE) !=
              FALSE,
          "configure WEST 20");
    CheckU32(Ctl(gPageA) & QCOM_TLMM_CFG_PULL_MASK, QCOM_TLMM_PULL_UP, "NORTH 20 holds pull-up");
    CheckU32(Ctl(gPageC) & QCOM_TLMM_CFG_PULL_MASK, QCOM_TLMM_PULL_DOWN, "SOUTH 20 holds pull-down");
    CheckU32(Ctl(gPageD) & QCOM_TLMM_CFG_PULL_MASK, QCOM_TLMM_PULL_NONE, "WEST 20 holds no pull");
    CheckU32(Ctl(gPageB), 0xFFFFFC00u, "NORTH 21 was not touched by any of them");

    /* And a tile's own pad numbering is bounded: 256 is the next tile's pad 0, so it is refused. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, QCOM_TLMM_GPIOS_PER_TILE, 0u, QCOM_TLMM_PULL_UP,
                         QCOM_TLMM_DRV_2MA, FALSE) == FALSE,
          "gpio 256 is refused (it would be the next tile)");
}

VOID Guards()
{
    Section("guards");

    /* Invalid tiles. */
    Check(qcomTlmmConfig(0u, 0u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) == FALSE,
          "tile 0 refused");
    Check(qcomTlmmConfig(0x00D00000u, 0u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) == FALSE,
          "an unwired tile refused");
    /* Out-of-range fields. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, QCOM_TLMM_FUNC_MAX + 1u, QCOM_TLMM_PULL_UP,
                         QCOM_TLMM_DRV_2MA, FALSE) == FALSE,
          "func 16 refused");
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 0u, 4u, QCOM_TLMM_DRV_2MA, FALSE) == FALSE,
          "pull 4 refused");
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, 0u, QCOM_TLMM_PULL_UP, 8u, FALSE) == FALSE,
          "drive 8 refused");
    /* Bound function max is accepted. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 20u, QCOM_TLMM_FUNC_MAX, QCOM_TLMM_PULL_UP,
                         QCOM_TLMM_DRV_CODE_MAX, TRUE) != FALSE,
          "func 15 / drive 7 accepted");
    /* NULL outputs. */
    Check(qcomTlmmReadIn(QCOM_TLMM_NORTH, 20u, nullptr) == FALSE, "ReadIn with NULL out refused");
    Check(qcomTlmmReadCtl(QCOM_TLMM_NORTH, 20u, nullptr) == FALSE, "ReadCtl with NULL out refused");
    /* A page that was never bound and cannot be mapped on the host: the call fails, it does not
       pretend the pad is configured. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 250u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) ==
              FALSE,
          "an unmapped page is refused");
    Check(qcomTlmmSetOut(QCOM_TLMM_NORTH, 250u, TRUE) == FALSE, "and so is a write to it");
    BOOL high = TRUE;
    Check(qcomTlmmReadIn(QCOM_TLMM_NORTH, 250u, &high) == FALSE, "and a read from it");
}

VOID HallPadSequence()
{
    Section("hall pads");

    /* The hall driver's own sequence, as it runs on the device: bare GPIO input, pull-up, 2 mA,
       OE off (the pads are shared with the NFC reader, so the output driver must never come on),
       then two reads. */
    Check(qcomTlmmConfig(QCOM_TLMM_NORTH, 200u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, FALSE) !=
              FALSE,
          "configure the lid pad");
    CheckU32(Ctl(gPageE) & QCOM_TLMM_CFG_OE, 0u, "OE is off (the pad is an input)");
    CheckU32(Ctl(gPageE) & QCOM_TLMM_CFG_PULL_MASK, QCOM_TLMM_PULL_UP, "pull-up is 3, not 2");

    BOOL high = FALSE;
    Check(qcomTlmmReadIn(QCOM_TLMM_NORTH, 200u, &high) != FALSE, "read the lid pad");
    Check(high == FALSE, "IO bit 0 clear reads low (a magnet, ACTIVE_LOW)");
}

/* Regression for Wave 1/2 real-device bringup: Backlight + Touch + Hall + FuelGauge + Audio amps
   + Bluetooth touch ~30 distinct pad pages. A 16-slot table starved Audio BL/TL/TR and Bluetooth. */
FakePage gManyPages[40];

VOID BoardWidePadCapacity()
{
    Section("board-wide pad capacity (> 16 distinct pads across all 3 tiles)");

    const UINT32 tiles[3] = {QCOM_TLMM_NORTH, QCOM_TLMM_SOUTH, QCOM_TLMM_WEST};
    for (UINT32 i = 0u; i < 40u; ++i) {
        const UINT32 tile = tiles[i % 3u];
        const UINT32 gpio = 120u + i; /* disjoint from earlier test GPIOs */
        std::memset(&gManyPages[i], 0, sizeof(gManyPages[i]));
        gManyPages[i].words[QCOM_TLMM_CTL / 4u] = 0xAA000000u;
        Check(qcomTlmmBindHostPage(tile, gpio, &gManyPages[i]) != FALSE,
              "bind pad beyond old 16-slot cap");
        Check(qcomTlmmConfig(tile, gpio, 1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, TRUE) != FALSE,
              "configure pad beyond old 16-slot cap");
        UINT32 ctl = 0u;
        Check(qcomTlmmReadCtl(tile, gpio, &ctl) != FALSE, "read back pad beyond old 16-slot cap");
        CheckU32(ctl & 0xFFFFFC00u, 0xAA000000u, "high bits preserved on >16th pad");
    }
}

} /* namespace */

int main()
{
    std::printf("tlmm: package/soc/Qcom/pinctrl host tests\n");

    GeometryFacts();
    EncodeFacts();
    BindPages();
    ConfigPreservesHighBits();
    ConfigReadsAndWrites();
    TilesDoNotAlias();
    Guards();
    HallPadSequence();
    BoardWidePadCapacity();

    if (gFailures != 0u) {
        std::printf("tlmm: %u checks, %u FAILED\n", gChecks, gFailures);
        return 1;
    }
    std::printf("tlmm: %u checks, 0 failures\n", gChecks);
    return 0;
}
