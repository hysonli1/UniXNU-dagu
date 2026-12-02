/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Link adapters for the four GPU probe entry points NativeUfs.cpp calls.
 *
 * drivers/ShengUfs is a submodule and is left untouched.  Its NativeUfs.cpp declares the
 * four entries as weak imports, but ld64 still reports them as undefined when the
 * executable links, because a static kernel link does not resolve undefined weak
 * references to zero the way a dylib does.  With the old probes removed those four
 * definitions no longer exist, so this file supplies them.
 *
 * The signatures are copied from drivers/ShengUfs/NativeUfs.cpp:3130-3144, where all four
 * are called as `void f(void)`.
 *
 * Only dagu_gmu_probe_run does anything: it forwards to the vendored SM8250 platform kit's
 * entry, which is gated by `dagu-a650=<0|1|2>` and defaults to off (the kit's entry itself
 * reads the boot arg).  The other three stay empty on purpose - nothing calls them any
 * more, they exist only to satisfy the link. */

extern "C" int dagu_gpu_m1_run(void);
extern "C" int dagu_gpu_m2_run(void);
extern "C" int dagu_gpu_smr_run(void);
extern "C" int dagu_gpu_smmuctx_run(void);
extern "C" int dagu_gpu_start_run(void);
/* DAGU-CMDDB: read the AOP command database from its reserved physical range and
 * print the OPP/BCM values with the same parser the GMU cold start uses.
 * Boot arg: dagu-cmddb-dump=1. This is a bring-up probe, not product code. */
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
extern "C" {
#include "A650GmuPower.h"
extern void kprintf(const char *, ...);
}


/* DAGU-SMMU: dump the GPU SMMU (kgsl-smmu @0x3da0000) early, before the new driver
 * touches it, so the state TZ/kgsl left behind is visible. Boot arg dagu-smmu-dump=1. */
static void dagu_smmu_dump(void)
{
	int enabled = 0;
	if (!PE_parse_boot_argn("dagu-smmu-dump", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	const uint64_t base = 0x3da0000ULL;
	const size_t bytes = 0x10000;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)base, bytes, kIODirectionIn);
	if (!md) {
		kprintf("DAGU-SMMU: map failed\n");
		return;
	}
	IOMemoryMap *map = md->map();
	if (!map) {
		kprintf("DAGU-SMMU: map failed\n");
		md->release();
		return;
	}
	volatile uint32_t *r = (volatile uint32_t *)map->getVirtualAddress();
	kprintf("DAGU-SMMU: SCR0=0x%08x ID0=0x%08x ID1=0x%08x ID2=0x%08x GFSR=0x%08x\n",
	        r[0x000/4], r[0x020/4], r[0x024/4], r[0x028/4], r[0x048/4]);
	for (unsigned i = 0; i < 16; i++) {
		kprintf("DAGU-SMMU: SMR[%u]=0x%08x S2CR[%u]=0x%08x\n",
		        i, r[(0x800 + 4 * i) / 4], i, r[(0xc00 + 4 * i) / 4]);
	}
	/* GR1: context-bank attributes and the one active CB (5, from S2CR[7]). */
	for (unsigned i = 0; i < 8; i++) {
		volatile uint32_t *gr1 = r + 0x8000 / 4;
		kprintf("DAGU-SMMU: CBAR[%u]=0x%08x CBA2R[%u]=0x%08x CBFRSYNRA[%u]=0x%08x\n",
		        i, gr1[i], i, gr1[(0x800 + 4 * i) / 4], i, gr1[(0x400 + 4 * i) / 4]);
	}
	{
		volatile uint32_t *cb5 = r + (0x8000 + 5 * 0x1000) / 4;
		kprintf("DAGU-SMMU: CB5 SCTLR=0x%08x TTBR0=0x%08x TTBCR=0x%08x MAIR0=0x%08x MAIR1=0x%08x FSR=0x%08x FAR=0x%08x\n",
		        cb5[0x00 / 4], cb5[0x20 / 4], cb5[0x30 / 4], cb5[0x38 / 4], cb5[0x3c / 4],
		        cb5[0x58 / 4], cb5[0x60 / 4]);
	}
	map->release();
	md->release();
}

static void dagu_cmd_db_dump(void)
{
	int enabled = 0;
	if (!PE_parse_boot_argn("dagu-cmddb-dump", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	const uint64_t base = 0x80860000ULL;
	const size_t bytes = 0x20000;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)base, bytes, kIODirectionIn);
	if (!md) {
		kprintf("DAGU-CMDDB: withPhysicalAddress(%llx) failed\n", (unsigned long long)base);
		return;
	}
	IOMemoryMap *map = md->map();
	if (!map) {
		kprintf("DAGU-CMDDB: map failed\n");
		md->release();
		return;
	}
	const uint8_t *p = (const uint8_t *)map->getVirtualAddress();
	kprintf("DAGU-CMDDB: magic@0x%x version=0x%x first16=%02x%02x%02x%02x %02x%02x%02x%02x\n",
	        (unsigned)((const uint32_t *)p)[1], (unsigned)((const uint16_t *)p)[4],
	        p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
	/* Print every entry id and the aux bytes of the level / VRM entries, so the
	 * HFI startup inputs (xo.lvl, vrm.soc) are captured without another probe. */
	{
		for (unsigned s = 0; s < 8; ++s) {
			const uint8_t *rec = p + 8 + 16u * s;
			unsigned slave = (unsigned)rec[0] | ((unsigned)rec[1] << 8);
			unsigned headers = (unsigned)rec[2] | ((unsigned)rec[3] << 8);
			unsigned data = (unsigned)rec[4] | ((unsigned)rec[5] << 8);
			unsigned count = (unsigned)rec[6] | ((unsigned)rec[7] << 8);
			if (!slave) break;
			for (unsigned i = 0; i < count; ++i) {
				const uint8_t *e = p + 144 + headers + 24u * i;
				char id[9] = {};
				for (unsigned k = 0; k < 8; ++k) id[k] = (char)e[k];
				unsigned addr = (unsigned)e[16] | ((unsigned)e[17] << 8) | ((unsigned)e[18] << 16) | ((unsigned)e[19] << 24);
				unsigned len = (unsigned)e[20] | ((unsigned)e[21] << 8);
				unsigned off = (unsigned)e[22] | ((unsigned)e[23] << 8);
				size_t aux_at = 144 + data + off;
				if (aux_at + len > bytes) continue;
				const uint8_t *aux = p + aux_at;
				kprintf("DAGU-CMDDB: e s=%u id=%s addr=0x%x len=%u off=0x%x\n",
				        slave, id, addr, len, off);
				if (len <= 32 && (id[3] == '.' || id[0] == 'v')) {
					for (unsigned j = 0; j + 16 <= len; j += 16) {
						kprintf("DAGU-CMDDB:   aux[%u..] %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
						        j, aux[j], aux[j+1], aux[j+2], aux[j+3], aux[j+4], aux[j+5], aux[j+6], aux[j+7],
						        aux[j+8], aux[j+9], aux[j+10], aux[j+11], aux[j+12], aux[j+13], aux[j+14], aux[j+15]);
					}
				}
			}
		}
	}
	A650GpuDbResult r = {};
	A650GpuDbStatus st = A650GpuCommandDbParse(p, bytes, &r);
	kprintf("DAGU-CMDDB: parse=%d gfx=%u mx=%u cx=%u gmxc=present:%d bytes:%u/%u/%u/%u "
	        "SH0=0x%x MC0=0x%x ACV=0x%x CN0=0x%x\n",
	        (int)st, (unsigned)r.gfx_bytes, (unsigned)r.mx_bytes, (unsigned)r.cx_bytes,
	        r.gmxc_present, (unsigned)r.gfx_bytes, (unsigned)r.mx_bytes, (unsigned)r.cx_bytes,
	        (unsigned)r.gmxc_bytes, r.sh0, r.mc0, r.acv, r.cn0);
	if (st == A650GpuDbSuccess) {
		for (unsigned i = 0; i + 1 < r.gfx_bytes; i += 2) {
			kprintf("DAGU-CMDDB: gfx[%u]=%u mx[%u]=%u cx[%u]=%u\n", i / 2,
			        (unsigned)r.gfx[i] | ((unsigned)r.gfx[i + 1] << 8), i / 2,
			        (unsigned)r.mx[i] | ((unsigned)r.mx[i + 1] << 8), i / 2,
			        (unsigned)r.cx[i] | ((unsigned)r.cx[i + 1] << 8));
		}
	}
	map->release();
	md->release();
}


extern "C" void dagu_gpu_probe_run(void)
{
	/* M1 of the GPU rewrite: Load + MapWindows only. Boot arg dagu-gpu-m1=1. */
	int enabled = 0;
	if (PE_parse_boot_argn("dagu-gpu-m1", &enabled, sizeof(enabled)) && enabled == 1) {
		dagu_gpu_m1_run();
	}
	enabled = 0;
	if (PE_parse_boot_argn("dagu-gpu-m2", &enabled, sizeof(enabled)) && enabled == 1) {
		dagu_gpu_m2_run();
	}
	enabled = 0;
	enabled = 0;
	if (PE_parse_boot_argn("dagu-gpu-smr", &enabled, sizeof(enabled)) && enabled == 1) {
		dagu_gpu_smr_run();
	}
	enabled = 0;
	if (PE_parse_boot_argn("dagu-gpu-smmuctx", &enabled, sizeof(enabled)) && enabled == 1) {
		dagu_gpu_smmuctx_run();
	}
	enabled = 0;
	if (PE_parse_boot_argn("dagu-gpu-start", &enabled, sizeof(enabled)) && enabled == 1) {
		dagu_gpu_start_run();
	}
}

extern "C" void dagu_gmu_probe_run(void)
{
	/* 旧 kit 入口 dagu_a650_gmu_run() 已停用；cmd-db / SMMU dump 仍按 boot arg 手动开。 */
	dagu_cmd_db_dump();
	dagu_smmu_dump();
}
