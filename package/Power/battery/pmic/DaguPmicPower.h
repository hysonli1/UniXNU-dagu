/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* qpnp-smb5 charger reader for dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona").
 *
 * PM8150B SID 2 is not a driver here: the kernel never writes a charger register, it only reads the
 * SPMI arbiter's per-APID observer channels. That is the same read-only path package/Buttons uses for
 * the PON keys, and it is what makes it safe to look at a live charger from a poll loop -- the PMIC's
 * own charge control, the boot loader's power-path setup and the fuel gauge are all untouched.
 *
 * The register map and the decode live in DaguPmicPowerCore.h (host-testable, no IOKit). This header
 * is the two entry points DaguBatteryHub calls, and it is pure C so the hub can include it from any
 * translation unit. */
#ifndef DAGU_PMIC_POWER_H
#define DAGU_PMIC_POWER_H

#include "types.h"
#include "DaguBatteryTypes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maps the arbiter's core/cnfg/obsrvr windows, verifies the v5 version, and resolves PPIDs 0x210
 * (CHGR), 0x211 (DCDC), 0x213 (USBIN) and 0x215 (TYPEC) to observer APIDs, preferring the one this
 * EE owns. It also records which EE the cnfg ownership table names for each of the four APIDs -- 0
 * means the AP's own EE0 holds write ownership, 0xff means unknown -- because that read-only fact is
 * what charging Step 1 is about. Reads one sample and logs the APIDs, the ownership quad and the
 * first USBIN/CHGR/CC state in a single INFO line, so a boot log shows whether the charger block
 * answered at all.
 *
 * Idempotent and cheap after the first success; safe to call from the hub thread every cycle.
 * FALSE if the arbiter is missing or not v5, or any of CHGR/DCDC/USBIN did not resolve. TYPEC is not
 * fatal: without it the sample simply keeps cc = 0 and the boot log says the class is unknown. */
BOOL dagu_pmic_power_init(VOID);

/* One arbiter pass: the eight status bytes plus the twelve control-mirror bytes, then
 * dagu_smb5_decode() and dagu_smb5_decode_ctrl(). *out is fully written on success. On failure *out
 * is left zeroed (valid = FALSE) and FALSE is returned -- a bus glitch must never look like "charger
 * unplugged", the hub keeps the last good sample and counts the error instead. */
BOOL dagu_pmic_power_poll(DaguPmicSample *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_PMIC_POWER_H */
