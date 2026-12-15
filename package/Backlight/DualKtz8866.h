/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu panel backlight: two Kinetic KTZ8866 LED drivers on the QUP wrap1 GENI
 * I2C engines (chip A on SE3 = i2c@a8c000, chip B on SE1 = i2c@a84000, both at
 * slave 0x11), sharing the active-high HWEN pin TLMM 139. The level is the
 * 11-bit value the vendor driver's bl_level_remap table produces; both chips
 * are always given the same one.
 *
 * This header is the whole contract: DualKtz8866.cpp owns the engine windows, the
 * LOG_*(TAG_DISPLAY, DISP_BL, ...) lines and nothing else -- the GCC vote, the HWEN pad and the
 * I2C transfers are package/_Qcom/clk, package/_Qcom/pinctrl and package/_Qcom/geni. Transfers are
 * polled by QcomGeniI2cBus (no work loop, no interrupts), so a call makes the caller wait for at
 * most a few milliseconds and may be made from any kernel context. */
#pragma once
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Maps the clocks and both serial engines, raises the shared HWEN pin and reads
 * the chips' identity registers. Idempotent. True when at least one chip was
 * prepared; the other then keeps its power-on state. */
BOOL dagu_bl_init(void);
/* Clamps to 2047, remaps through the vendor table and writes both chips. 0
 * turns the LED strings off. True only if every prepared chip took its writes. */
BOOL dagu_bl_set_brightness(UINT32 level_0_to_2047);
/* The level last accepted, 0 before the first set. */
UINT32 dagu_bl_get_brightness(void);

#ifdef __cplusplus
}
#endif
