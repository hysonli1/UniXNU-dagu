/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Thin entry for the vendored SM8250 platform kit (socs/sm8250/kits/Sm8250Platform).
 *
 * This file exists so the kit's objects have something of ours in the same archive and a
 * single named door: scripts/build-dagu-a650-gmu.py compiles A650Gmu.c, A650GmuPower.c,
 * A650GmuRegions.c together with this file and carries the objects into libShengUfs.a,
 * the one board archive the kernel already force-loads.
 *
 * It touches no hardware.  `dagu-a650=<level>` only prints what the kit exposes and takes
 * the address of its three entry points, which is enough to prove the archive was linked
 * and to keep the symbols from being dropped as unused.  Wiring real I/O (the A650GmuIo
 * callbacks) is a later step and belongs next to the board driver, not here. */
#include <stdint.h>

#include "A650Gmu.h"

extern int PE_parse_boot_argn(const char *name, void *value, int size);
extern void kprintf(const char *format, ...);

/* dagu-a650=<0|1|2>: 0 off (default), 1 print the kit's shape, 2 also print the entry
 * point addresses. Nothing is written to any register at either level. */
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
	const unsigned level = BootArgU("dagu-a650", 0, 2);
	if (level == 0u) {
		return;
	}

	kprintf("dagu-a650: kit linked chip_id=0x%08x windows=%u core=0x%x rscc=0x%x "
	        "pdc=0x%x\n", (unsigned)A650_GMU_CHIP_ID, (unsigned)A650GmuWindows,
	    (unsigned)A650_GMU_CORE_BYTES, (unsigned)A650_GMU_RSCC_BYTES,
	    (unsigned)A650_GMU_PDC_BYTES);

	if (level >= 2u) {
		/* Address-of only: nothing is called, so no register and no memory is touched. */
		const void *const entries[3] = {
			(const void *)&A650GmuColdStart,
			(const void *)&A650GmuLoadAndStartHfi,
			(const void *)&A650GmuBuildStartup,
		};
		kprintf("dagu-a650: cold_start=%p load_and_start_hfi=%p build_startup=%p\n",
		    entries[0], entries[1], entries[2]);
	}
}
