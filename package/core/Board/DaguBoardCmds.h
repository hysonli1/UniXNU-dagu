/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 2 board console command manifest (Wave 4 W4-3 Part B).
 *
 * Centralises registration of all external non-USB console command families
 * (`log.`/`trace.`, `hud.`, `hwmon.`, `battery.`, `sensor.`, `audio.`, `cpu.`, `chg.`, `bt.`,
 * `wifi.`, `video.`, `rtc.`, `syshook.`) into the Layer 0 DaguCmdRegistry so package/drivers/Usb
 * carries zero external command-family weak imports or dispatch branches (D8-5).
 *
 * Design invariants:
 *   - Freestanding C/C++ compatible API (extern "C", package/core/Common/types.h widths only).
 *   - Zero IOKit, zero heap allocation, zero static constructors (0 __mod_init_func).
 *   - Idempotent: safe to call from USB console bring-up and defensively before dispatch.
 */
#ifndef DAGU_BOARD_CMDS_H
#define DAGU_BOARD_CMDS_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Idempotently register all linked external console command families for dagu
 * into the Layer 0 DaguCmdRegistry. Optional archives absent from the link are
 * skipped cleanly; lazy-init families (bt/wifi/video) are registered up front
 * so on-demand probe commands work even when boot-disabled. */
VOID dagu_board_cmds_register_all(VOID);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_BOARD_CMDS_H */
