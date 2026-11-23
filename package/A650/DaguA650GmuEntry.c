/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Thin entry for the ported A650 kit (package/A650).
 *
 * `dagu-a650=<level>`:
 *   0  off - nothing is read, written or mapped (default).
 *   1  print what the kit exposes.
 *   2  also print the kit's entry point addresses (address-of only, still no I/O).
 *   3  hand over to package/A650/DaguA650Platform.cpp, which maps the GMU/RSCC/PDC
 *      windows, allocates the four regions and calls A650GmuLoadAndStartHfi.
 *
 * Levels 1 and 2 never touch hardware, so the image can always be booted back to a safe
 * state by dropping to `dagu-a650=1`. */
#include <stdint.h>

#include "A650Gmu.h"

extern int PE_parse_boot_argn(const char *name, void *value, int size);
extern void kprintf(const char *format, ...);
extern int dagu_a650_load_and_start_hfi(void);
/* dagu-a650-stub=1 swaps the real GMU firmware for a 4-byte "b ." stub, so the
 * release path can be tested without the firmware touching memory at all. */
unsigned dagu_a650_stub_firmware = 0;
/* dagu-a650-bp=<phase>: spin forever when the kit enters that phase. A spin hangs
 * the machine instead of letting it reboot, so 'hung here' vs 'rebooted' tells us how
 * far execution really got when the log itself is buffered. */
unsigned dagu_a650_breakpoint = 0;

/* dagu-a650=<0|1|2|3>; anything above 3 is capped, anything missing means off. */
static unsigned BootArgU(const char *name, unsigned fallback, unsigned maximum)
{
	unsigned value = 0;
	if (!PE_parse_boot_argn(name, &value, (int)sizeof(value))) {
		return fallback;
	}
	return value > maximum ? maximum : value;
}

void dagu_a650_gmu_run(void)
{
	const unsigned level = BootArgU("dagu-a650", 0, 3);
	dagu_a650_stub_firmware = BootArgU("dagu-a650-stub", 0, 1);
	dagu_a650_breakpoint = BootArgU("dagu-a650-bp", 0, 99);
	/* M1 (2026-11-22): the IOService skeleton runs on its own switch so it can be
	 * tested with the A650 kit still off. Level 1 starts the service and nothing
	 * else; it reads no register. See plans/GPU/IMPLEMENTATION.md section 7. */
	{
		extern int dagu_adreno_run(void) __attribute__((weak_import));
		if (dagu_adreno_run) {
			(void)dagu_adreno_run();
		}
	}
	if (level == 0u) {
		return;
	}

	kprintf("dagu-a650: kit linked level=%u chip_id=0x%08x windows=%u core=0x%x rscc=0x%x "
	        "pdc=0x%x\n", level, (unsigned)A650_GMU_CHIP_ID, (unsigned)A650GmuWindows,
	    (unsigned)A650_GMU_CORE_BYTES, (unsigned)A650_GMU_RSCC_BYTES,
	    (unsigned)A650_GMU_PDC_BYTES);

	if (level == 1u) {
		return;
	}

	/* Address-of only: nothing is called, so no register and no memory is touched. */
	const void *const entries[3] = {
		(const void *)&A650GmuColdStart,
		(const void *)&A650GmuLoadAndStartHfi,
		(const void *)&A650GmuBuildStartup,
	};
	kprintf("dagu-a650: cold_start=%p load_and_start_hfi=%p build_startup=%p\n",
	    entries[0], entries[1], entries[2]);

	if (level == 2u) {
		return;
	}

	/* Level 3: the real thing.  Every failure comes back as a status, never a retry. */
	kprintf("dagu-a650: level 3, starting the GMU\n");
	const int status = dagu_a650_load_and_start_hfi();
	kprintf("dagu-a650: load_and_start_hfi returned %d\n", status);
}
