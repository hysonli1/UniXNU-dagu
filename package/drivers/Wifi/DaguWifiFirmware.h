// SPDX-License-Identifier: BSD-2-Clause-Patent
// The four QCA6390 firmware images, as symbols rather than files.
//
// Nothing here is checked in. `scripts/dagu/dagu-wifi.py` reads package/Wifi/firmware/, verifies every
// size and SHA-256 against the constants in that script, and generates
// build/dagu-wifi/DaguWifiFirmwareBlob.S -- four `.incbin` blobs in __DATA_CONST,__const plus the
// size words and a presence mask below. Carrying them as a generated *assembler* file is what keeps
// the cost to one `clang -c` (under a second); a generated C array of 4.35 MiB would be ~27 MB of
// text for the compiler to parse and would produce the same section anyway. The precedent in this
// repository is DaguA650ZapFirmware.cpp, which uses a C array because its blob is 13 KiB.
//
// A build that never extracted the blobs gets the same symbols with `.space 16` and size 0, so the
// archive always links and `wifi.phasec` says "firmware not compiled in" instead of the kernel build
// failing on a machine that has no vendor partition mounted. A half-extracted set is *not* an error:
// C-1 only needs amss20.bin, and the presence mask reports exactly which of the four are there.
//
// The symbol names are plain C so the archive links without C++ mangling, and every one of them lands
// in a read-only section: no __DATA,__mod_init_func entry, no static constructor, nothing for
// dagu-wifi.py's staging gates to reject.
#ifndef DAGU_WIFI_FIRMWARE_H
#define DAGU_WIFI_FIRMWARE_H

#include "types.h"

#include "DaguWifiPhaseC.h"

// Presence mask bits (dagu_wifi_fw_present). One bit per image, because "which one is missing" is the
// only question the generated object can answer at runtime.
#define DAGU_WIFI_FW_PRESENT_AMSS  BIT(0)   // amss20.bin   (SBL + AMSS, 4,352,144 B)
#define DAGU_WIFI_FW_PRESENT_M3    BIT(1)   // m3.bin       (the M3 sensor image, 266,684 B)
#define DAGU_WIFI_FW_PRESENT_BDF   BIT(2)   // bd_l81a.elf  (the board data file, 57,868 B)
#define DAGU_WIFI_FW_PRESENT_REGDB BIT(3)   // regdb.bin    (the regulatory database, 19,348 B)

extern "C" {
// The bytes start at a 4 KiB boundary (the .S says `.p2align 12`), so a segment copy starts aligned
// even though nothing in C-1 depends on it.
extern const UINT8 dagu_wifi_fw_amss[];
extern const UINT8 dagu_wifi_fw_m3[];
extern const UINT8 dagu_wifi_fw_bdf[];
extern const UINT8 dagu_wifi_fw_regdb[];

// The lengths as *data*: the label sits on a `.long`, so reading the symbol reads the number. The
// generated file writes 0 for a missing image, which is what makes "present but empty" impossible.
extern const UINT32 dagu_wifi_fw_amss_size;
extern const UINT32 dagu_wifi_fw_m3_size;
extern const UINT32 dagu_wifi_fw_bdf_size;
extern const UINT32 dagu_wifi_fw_regdb_size;

// DAGU_WIFI_FW_PRESENT_*. A build with no blobs at all gets 0.
extern const UINT32 dagu_wifi_fw_present;
}

// The firmware set Phase C-1 expects, filled from those symbols. Kept as a function so the sequence
// never references a linker symbol: on the host the same `DaguWifiFirmwareSet` comes from a test
// buffer and the identical code runs.
static inline DaguWifiFirmwareSet daguWifiFirmwareFromImage(VOID)
{
    DaguWifiFirmwareSet set;

    set.amss = dagu_wifi_fw_amss;
    set.amssBytes = dagu_wifi_fw_amss_size;
    set.m3 = dagu_wifi_fw_m3;
    set.m3Bytes = dagu_wifi_fw_m3_size;
    set.bdf = dagu_wifi_fw_bdf;
    set.bdfBytes = dagu_wifi_fw_bdf_size;
    set.regdb = dagu_wifi_fw_regdb;
    set.regdbBytes = dagu_wifi_fw_regdb_size;
    return set;
}

#endif /* DAGU_WIFI_FIRMWARE_H */
