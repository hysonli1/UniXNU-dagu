// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * DaguGpuProbe.cpp - read-only GPU / GMU / SMMU / GPUCC register inventory for dagu
 *                    (Xiaomi Pad 5 Pro 12.4, SM8250-AC, Adreno 650).
 *
 * P0 of the GPU bring-up (docs/research/gpu-a650.md section 4) answers one question:
 * which of the GPU address windows can this board read at all, and what do the read-only
 * identification registers say.  Nothing here powers, clocks, resets or programs anything:
 * every access below is a load, the maps are requested read-only, and the source contains
 * no store to a window.
 *
 * Why a kernel-side probe and not a kext: dagu has no GPU driver yet, so no I/O Kit
 * provider owns 3d00000/3d6a000/3da0000/3d90000.  The probe maps the physical ranges
 * directly (IODeviceMemory::withRange, the same call the Adreno740 service makes for the
 * AOP command DB) and prints through kprintf, which is what the persistent BootLog writer
 * (package/BootLog.cpp) copies out of msgbufp after `fastboot boot`.
 *
 * Safety model (see plans/gpu-p0-probe.md):
 *
 *  - Off by default.  Without `dagu-gpu-probe=<level>` on the command line the entry point
 *    returns before it maps anything, so a normal image behaves exactly as before.
 *  - Ordered by risk, not by address: GPUCC (always-on AHB) and the SMMU global register
 *    space (clocked by gcc_gpu_cfg_ahb) are read first; GMU/RSCC (CX) only at level 2; the
 *    GPU/X/GX block (0x3d00000) only at level 3 and only for a few words.  RBBM_STATUS is
 *    behind the GX power domain and is the one access that can stall the AHB bus while GX
 *    is collapsed.
 *  - Every window announces the offsets it is about to read *before* reading them and
 *    prints one line per completed read, so a bus hang is bisected by the last line in the
 *    log (which window, which register) instead of by guesswork.
 *  - A window is abandoned after two consecutive 0xffffffff reads (floating bus / not
 *    clocked) instead of walking the rest of its register list.
 *  - Before every read of a window the probe re-reads the SMMU ID0 word - a constant that
 *    an earlier window already returned - as a liveness witness, and checks it once more
 *    when a window ends.  A changed witness stops the probe immediately.
 *  - No panic path, no reset, no retry loop: a failure is printed and the function returns.
 *    A read that raises a bus abort cannot be caught in kernel mode (XNU has no setjmp
 *    around an AHB access); that case is the documented panic-address bisection step, and
 *    the pre-read announcement is what makes it readable.
 */

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTypes.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

/* kprintf (console + msgbuf) comes from <pexpert/pexpert.h>.  Only string.h-level helpers
 * are declared by hand, for the same reason package/BootLog.cpp does it: including
 * IOLib.h pulls libkern.h's C++ declarations of snprintf/ffs in with internal linkage and
 * the compile then disagrees with misc_protos.h. */

namespace {

/* ------------------------------------------------------------------------- */
/* Tunables and boot arguments                                               */
/* ------------------------------------------------------------------------- */

enum {
	kProbeArgMaxLevel = 3,
	kGpuWordsDefault = 4,
	kGpuWordsMax = 16,
	kSmrPairsDefault = 8,
	kSmrPairsMax = 32,
	kMaxDistinct = 8,
	kMaxRegs = 16,
	kDeafRun = 2,
};

/* ------------------------------------------------------------------------- */
/* Windows                                                                   */
/* ------------------------------------------------------------------------- */

struct WindowDesc {
	const char *tag;
	uint64_t base;
	uint32_t bytes;
	unsigned level;   /* lowest `dagu-gpu-probe=` level that reads it */
};

enum WindowId { kWinGpucc, kWinSmmu, kWinGmu, kWinRscc, kWinAppsSmmu, kWinGpu, kWinCount };

const WindowDesc kWindows[kWinCount] = {
	/* GPUCC (qcom,gpucc@3d90000, size 0x9000): the AHB slave is on whenever the SoC is
	 * up and gpu_cc_ahb_clk is enabled by the bootloader, so these are the safest reads
	 * on the block. */
	{ "gpucc", 0x03d90000ull, 0x9000, 1 },
	/* kgsl-smmu global space 0 (qcom,kgsl-smmu@3da0000, size 0x10000).  ID0/ID1/ID2 are
	 * hard-wired identification registers - the ARM SMMU-500 static configuration. */
	{ "smmu", 0x03da0000ull, 0x10000, 1 },
	/* GMU core (qcom,gmu@3d6a000, size 0x30000): CM3 + HFI + AO registers.  CX domain. */
	{ "gmu", 0x03d6a000ull, 0x30000, 2 },
	/* RSCC (part of the kgsl-3d0 node's reg list, 0x3de0000, size 0x10000): the RSC
	 * sequencer the GMU sleep/wake microcode runs on. */
	{ "rscc", 0x03de0000ull, 0x10000, 2 },
	/* apps_smmu (iommu@15000000, the APPS SMMU-500): the control group.  It is an
	 * always-on SoC block with nothing of ours attached, so if this window reads and
	 * kgsl-smmu does not, the difference is the GPU power/clock state, not the SoC. */
	{ "apps_smmu", 0x15000000ull, 0x10000, 2 },
	/* GPU (qcom,kgsl-3d0@3d00000, size 0x40000): RBBM/CP, GX gated.  Level 3 only. */
	{ "gpu", 0x03d00000ull, 0x40000, 3 },
};

/* One register, and the value the read returned. */
struct RegDesc {
	const char *name;
	uint32_t offset;
};

struct Window {
	IOMemoryMap *map;
	volatile const uint8_t *base;
	unsigned reads;
	unsigned zeros;
	unsigned ones;
	unsigned deaf_run;
	unsigned distinct;
	uint32_t seen[kMaxDistinct];
	bool present;
	bool read_only;
	bool abandoned;
};

struct WindowReads {
	uint32_t value[kMaxRegs];
	unsigned count;
	bool got[kMaxRegs];
};

Window g_window[kWinCount];

/* Liveness witness: the ID0 word of whichever SMMU was read first.  ID0 is a hard-wired
 * identification register, so any change means the bus stopped answering, not that the
 * hardware changed. */
bool g_witness_valid;
unsigned g_witness_window;
uint32_t g_witness_offset;
uint32_t g_witness_value;
bool g_liveness_lost;

#define kSmmuId0Offset 0x020u

const char *WindowTag(unsigned index)
{
	return kWindows[index].tag;
}

void NoteDistinct(Window *w, uint32_t value)
{
	for (unsigned i = 0; i < w->distinct && i < kMaxDistinct; ++i) {
		if (w->seen[i] == value) {
			return;
		}
	}
	if (w->distinct < kMaxDistinct) {
		w->seen[w->distinct] = value;
	}
	++w->distinct;
}

bool MapWindow(const WindowDesc &desc, Window *w)
{
	w->map = nullptr;
	w->base = nullptr;
	w->present = false;
	w->read_only = false;
	w->abandoned = false;
	w->reads = 0;
	w->zeros = 0;
	w->ones = 0;
	w->deaf_run = 0;
	w->distinct = 0;

	IODeviceMemory *memory = IODeviceMemory::withRange(desc.base, desc.bytes);
	if (!memory) {
		return false;
	}
	/* Read-only first: when the page tables honour it the probe physically cannot store
	 * into the window, which is the strongest form of the "read-only P0" requirement. */
	IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
	w->read_only = (map != nullptr);
	if (!map) {
		map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
	}
	memory->release();
	if (!map) {
		return false;
	}
	w->map = map;
	w->base = reinterpret_cast<volatile const uint8_t *>(map->getVirtualAddress());
	w->present = (w->base != nullptr);
	return w->present;
}

void UnmapWindow(Window *w)
{
	if (w->map) {
		w->map->release();
		w->map = nullptr;
	}
	w->base = nullptr;
	w->present = false;
}

uint32_t LoadWord(const Window *w, uint32_t offset)
{
	return *reinterpret_cast<const volatile uint32_t *>(w->base + offset);
}

/* ------------------------------------------------------------------------- */
/* Liveness witness                                                          */
/* ------------------------------------------------------------------------- */

bool WitnessAlive(void)
{
	if (!g_witness_valid) {
		return true;
	}
	const Window *w = &g_window[g_witness_window];
	if (!w->present) {
		return true;
	}
	const uint32_t again = LoadWord(w, g_witness_offset);
	if (again != g_witness_value) {
		kprintf("dagu-gpu: LIVENESS LOST: %s ID0 0x%08x -> 0x%08x, stopping\n",
		    WindowTag(g_witness_window), g_witness_value, again);
		g_liveness_lost = true;
		g_witness_valid = false;
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------------- */
/* Reporting                                                                 */
/* ------------------------------------------------------------------------- */

const char *Classify(uint32_t value)
{
	if (value == 0xffffffffu) {
		return "all-ones";
	}
	if (value == 0u) {
		return "zero";
	}
	return "value";
}

/* One register.  The caller announced the window and its offset list first, so this line
 * is the "read completed" marker used when bisecting a hang. */
bool ReportWord(unsigned win, const RegDesc &reg, WindowReads *out, unsigned index)
{
	Window *w = &g_window[win];
	if (!w->present || w->abandoned) {
		return false;
	}
	if (!WitnessAlive()) {
		w->abandoned = true;
		return false;
	}

	const uint32_t value = LoadWord(w, reg.offset);
	++w->reads;
	NoteDistinct(w, value);
	if (value == 0u) {
		++w->zeros;
	}
	out->value[index] = value;
	out->got[index] = true;
	if (out->count < index + 1u) {
		out->count = index + 1u;
	}

	if (value == 0xffffffffu) {
		++w->ones;
		++w->deaf_run;
	} else {
		w->deaf_run = 0;
	}

	kprintf("dagu-gpu:   %-8s %-28s +0x%05x = 0x%08x %s\n", WindowTag(win), reg.name,
	    reg.offset, value, Classify(value));

	if ((win == kWinSmmu || win == kWinAppsSmmu) && reg.offset == kSmmuId0Offset &&
	    !g_witness_valid && value != 0xffffffffu) {
		g_witness_valid = true;
		g_witness_window = win;
		g_witness_offset = reg.offset;
		g_witness_value = value;
	}

	if (w->deaf_run >= kDeafRun) {
		kprintf("dagu-gpu:   %-8s abandoned: %u consecutive all-ones reads\n",
		    WindowTag(win), w->deaf_run);
		w->abandoned = true;
		return false;
	}
	return true;
}

/* Announces a whole window before any of its registers is touched: this is the line that
 * names the block when the next access is the one that hangs. */
void Announce(unsigned win, const RegDesc *list, unsigned count, unsigned limit)
{
	const WindowDesc &d = kWindows[win];
	if (limit > count) {
		limit = count;
	}
	kprintf("dagu-gpu: window %s @0x%llx bytes=0x%x level=%u reading %u of %u:",
	    d.tag, (unsigned long long)d.base, d.bytes, d.level, limit, count);
	for (unsigned i = 0; i < limit; ++i) {
		kprintf(" 0x%05x", list[i].offset);
	}
	kprintf("\n");
}

void ReportWindowFoot(unsigned win, const WindowReads &reads)
{
	const Window *w = &g_window[win];
	if (!w->present) {
		kprintf("dagu-gpu: window %s: NO-MAPPING (map refused)\n", WindowTag(win));
		return;
	}
	const char *verdict;
	if (w->abandoned && w->distinct <= 1u) {
		verdict = "DEAF";
	} else if (w->abandoned) {
		verdict = "PARTIAL-DEAF";
	} else if (w->reads == 0u) {
		verdict = "NOT-READ";
	} else if (w->distinct <= 1u) {
		verdict = (w->zeros == w->reads) ? "STATIC-ZERO" : "STATIC-ONES";
	} else {
		verdict = "ACCESSIBLE";
	}
	kprintf("dagu-gpu: window %s: ro=%u reads=%u decoded=%u distinct=%u zeros=%u ones=%u => %s\n",
	    WindowTag(win), w->read_only ? 1u : 0u, w->reads, reads.count, w->distinct,
	    w->zeros, w->ones, verdict);
}

void RunWindow(unsigned win, const RegDesc *list, unsigned count, unsigned limit,
    WindowReads *reads)
{
	Window *w = &g_window[win];

	reads->count = 0;
	for (unsigned i = 0; i < kMaxRegs; ++i) {
		reads->got[i] = false;
		reads->value[i] = 0;
	}

	if (!MapWindow(kWindows[win], w)) {
		kprintf("dagu-gpu: window %s @0x%llx: map refused\n", WindowTag(win),
		    (unsigned long long)kWindows[win].base);
		return;
	}
	if (limit > count) {
		limit = count;
	}
	Announce(win, list, count, limit);
	for (unsigned i = 0; i < limit; ++i) {
		if (!ReportWord(win, list[i], reads, i)) {
			break;
		}
	}
	/* One more witness check at the window boundary, so a hang caused by the last read
	 * is still attributed to this window. */
	if (!WitnessAlive()) {
		w->abandoned = true;
	}
	ReportWindowFoot(win, *reads);
}

/* ------------------------------------------------------------------------- */
/* Register lists                                                            */
/* ------------------------------------------------------------------------- */

/* GPUCC, byte offsets: refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650GmuPower.h
 * (gpucc-sm8250.c / gdsc.c of Linux v6.6). */
const RegDesc kGpuccRegs[] = {
	{ "CX_GDSCR (gpu_cx_gdsc)", 0x0106c },
	{ "CX_GDS_HW_CTRL", 0x01540 },
	{ "GX_GDSCR (gpu_gx_gdsc)", 0x0100c },
	{ "CC_AHB_CLK", 0x01078 },
	{ "CC_SMMU_VOTE_CLK", 0x05000 },
	{ "CC_CX_GMU_CLK", 0x01098 },
	{ "CC_CXO_CLK", 0x0109c },
	{ "GMU_RCGR (gmu_clk_src)", 0x01120 },
	{ "PLL1_MODE (gpu_cc_pll1)", 0x00100 },
};

/* SMMU-500 global register space 0, byte offsets: same header (ARM SMMU-500 layout; these
 * are the registers arm-smmu.c reads in arm_smmu_device_probe). */
const RegDesc kSmmuRegs[] = {
	{ "SCR0", 0x000 },
	{ "ID0 (NUMSMR)", 0x020 },
	{ "ID1", 0x024 },
	{ "ID2", 0x028 },
	{ "GFSR", 0x048 },
};

/* GMU core, byte offsets derived from the dword offsets in A650Gmu.c (a6xx_gmu.xml.h). */
const RegDesc kGmuRegs[] = {
	{ "CM3_SYSRESET", 0x5000 * 4u },
	{ "CM3_BOOT_CONFIG", 0x5001 * 4u },
	{ "CM3_FW_INIT_RESULT", 0x501c * 4u },
	{ "CM3_CFG", 0x502d * 4u },
	{ "HFI_CTRL_STATUS", 0x5180 * 4u },
	{ "HFI_SFR_ADDR (chip id)", 0x5182 * 4u },
	{ "HFI_QTBL_INFO", 0x5184 * 4u },
	{ "GMU2HOST_INTR_INFO", 0x5192 * 4u },
	{ "AO_HOST_INTR_STATUS", 0x9305 * 4u },
};

/* RSCC, byte offsets: A650Gmu.c's RSCC enum (dword offsets). */
const RegDesc kRsccRegs[] = {
	{ "RSC_STATUS0_DRV0", 0x004 * 4u },
	{ "SEQ_BUSY_DRV0", 0x101 * 4u },
};

/* GPU (RBBM/CP).  Dword offsets from UniXNU/drivers/Adreno740/NativeAdrenoA740HwInit.h
 * (A740_RBBM_STATUS 0x210, A740_RBBM_INT_0_STATUS 0x201, A740_RBBM_STATUS3 0x213) and
 * A650GmuPower.h, which reads the same generation's RBBM_STATUS at 0x210 dwords.  The
 * offset named in the task, 0x3d00040, is dword 0x10 and is dumped raw: that offset is
 * RBBM_STATUS only on a3xx/a4xx, not on this generation. */
const RegDesc kGpuRegs[] = {
	{ "RBBM_STATUS (dword 0x210)", 0x210 * 4u },
	{ "RBBM_INT_0_STATUS", 0x201 * 4u },
	{ "RBBM_STATUS3", 0x213 * 4u },
	{ "dword 0x010 (0x3d00040)", 0x010 * 4u },
	{ "CP_HW_FAULT", 0x821 * 4u },
	{ "CP_INTERRUPT_STATUS", 0x823 * 4u },
};

/* ------------------------------------------------------------------------- */
/* Decoders (values already read; no extra bus access)                        */
/* ------------------------------------------------------------------------- */

void DecodeGpucc(const WindowReads &r)
{
	if (!r.got[0] || !r.got[3] || !r.got[4]) {
		return;
	}
	const uint32_t cx = r.value[0];
	const uint32_t ahb = r.value[3];
	const uint32_t smmu = r.value[4];
	kprintf("dagu-gpu:   gpucc cx_gdscr pwr_on=%u sw_collapse=%u (0 = CX collapsed)\n",
	    (cx >> 31) & 1u, cx & 1u);
	kprintf("dagu-gpu:   gpucc gpu_cc_ahb_clk clk_off=%u enable=%u\n",
	    (ahb >> 31) & 1u, ahb & 1u);
	kprintf("dagu-gpu:   gpucc smmu_vote_clk clk_off=%u enable=%u\n",
	    (smmu >> 31) & 1u, smmu & 1u);
}

/* Streams: read-only, but they are extra bus accesses, so they get their own
 * announcement line and their own bounded loop. */
void DumpSmmuStreams(unsigned pairs)
{
	if (!g_window[kWinSmmu].present || g_window[kWinSmmu].abandoned) {
		return;
	}
	const unsigned num_smr = LoadWord(&g_window[kWinSmmu], kSmmuId0Offset) & 0xffu;
	if (num_smr == 0u || num_smr > 128u) {
		kprintf("dagu-gpu:   smmu num_smr out of range, SMR/S2CR dump skipped\n");
		return;
	}
	const unsigned limit = (num_smr < pairs) ? num_smr : pairs;
	kprintf("dagu-gpu:   smmu reading %u SMR/S2CR pair(s) of %u\n", limit, num_smr);
	for (unsigned i = 0; i < limit; ++i) {
		const uint32_t smr = LoadWord(&g_window[kWinSmmu], 0x800u + 4u * i);
		const uint32_t s2cr = LoadWord(&g_window[kWinSmmu], 0xc00u + 4u * i);
		kprintf("dagu-gpu:   smmu smr[%u]=0x%08x valid=%u id=0x%x mask=0x%x "
		        "s2cr[%u]=0x%08x type=%u cbndx=%u\n",
		    i, smr, (smr >> 31) & 1u, smr & 0x7fffu, (smr >> 16) & 0x7fffu, i, s2cr,
		    s2cr & 3u, (s2cr >> 8) & 0xffu);
	}
}

void DecodeSmmu(const WindowReads &r)
{
	if (!r.got[0] || !r.got[1] || !r.got[2] || !r.got[4]) {
		return;
	}
	const uint32_t scr0 = r.value[0];
	const uint32_t id0 = r.value[1];
	const uint32_t id1 = r.value[2];
	const uint32_t id2 = r.value[3];
	const uint32_t gfsr = r.value[4];
	const unsigned num_smr = id0 & 0xffu;
	kprintf("dagu-gpu:   smmu scr0=0x%08x id0=0x%08x id1=0x%08x id2=0x%08x gfsr=0x%08x\n",
	    scr0, id0, id1, id2, gfsr);
	/* arm-smmu prints this same quantity as "stream matching with N register groups";
	 * the boot dmesg recorded 6 groups for this block (HW-INVENTORY 8.8). */
	kprintf("dagu-gpu:   smmu num_smr=%u (dmesg: 6 register groups) match=%s\n", num_smr,
	    num_smr == 6u ? "yes" : "no");
}

void DecodeAppsSmmu(const WindowReads &r)
{
	if (!r.got[1] || !r.got[2] || !r.got[3]) {
		return;
	}
	const unsigned num_smr = r.value[1] & 0xffu;
	kprintf("dagu-gpu:   apps_smmu id0=0x%08x id1=0x%08x id2=0x%08x\n", r.value[1],
	    r.value[2], r.value[3]);
	/* Control group: the same SoC's APPS SMMU.  The boot dmesg recorded 87 register
	 * groups here, so a match proves the read path (and the ID0 decode) is sound even
	 * when the GPU SMMU itself is not answering. */
	kprintf("dagu-gpu:   apps_smmu num_smr=%u (dmesg: 87 register groups) match=%s\n",
	    num_smr, num_smr == 87u ? "yes" : "no");
}

void DecodeGmu(const WindowReads &r)
{
	if (!r.got[0] || !r.got[2] || !r.got[4]) {
		return;
	}
	kprintf("dagu-gpu:   gmu cm3_sysreset=%u (1 = held in reset) fw_init_result=0x%08x "
	        "hfi_ctrl_status=0x%08x\n",
	    r.value[0] & 1u, r.value[2], r.value[4]);
	kprintf("dagu-gpu:   note: a6xx_gmu.xml.h has no GMU_CORE_* version registers; the GMU\n");
	kprintf("dagu-gpu:   note: core version/state readout is CM3_FW_INIT_RESULT and the HFI\n");
	kprintf("dagu-gpu:   note: window above (see plans/gpu-p0-probe.md, register table).\n");
}

/* ------------------------------------------------------------------------- */
/* Driver                                                                    */
/* ------------------------------------------------------------------------- */

unsigned BootArg(const char *name, unsigned fallback, unsigned maximum)
{
	unsigned value = 0;
	if (!PE_parse_boot_argn(name, &value, (int)sizeof(value))) {
		return fallback;
	}
	if (value > maximum) {
		kprintf("dagu-gpu: boot arg %s=%u capped to %u\n", name, value, maximum);
		return maximum;
	}
	return value;
}

const char *WindowState(unsigned index, unsigned level)
{
	const Window *w = &g_window[index];
	if (index == kWinGpu && level < kWindows[index].level) {
		return "skipped";
	}
	if (!w->present) {
		return "nomap";
	}
	if (w->abandoned) {
		return "partial";
	}
	if (w->reads == 0u) {
		return "notread";
	}
	if (w->distinct <= 1u) {
		return "static";
	}
	return "ok";
}

}  // namespace

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

/* Called from NativeUfs.cpp (patches/shengufs-dagu.patch) right after the persistent log
 * writer starts, i.e. once I/O Kit can map device memory and kprintf has a consumer. */
extern "C" void dagu_gpu_probe_run(void)
{
	const unsigned level = BootArg("dagu-gpu-probe", 0, kProbeArgMaxLevel);
	if (level == 0u) {
		return;   /* default: off, and silent */
	}
	const unsigned gpu_words = BootArg("dagu-gpu-probe-gpu", kGpuWordsDefault,
	    kGpuWordsMax);
	const unsigned smr_pairs = BootArg("dagu-gpu-probe-smmu", kSmrPairsDefault,
	    kSmrPairsMax);

	g_witness_valid = false;
	g_witness_window = kWinSmmu;
	g_witness_offset = kSmmuId0Offset;
	g_witness_value = 0;
	g_liveness_lost = false;

	kprintf("dagu-gpu: probe start level=%u gpu_words=%u smr_pairs=%u (read-only)\n",
	    level, gpu_words, smr_pairs);
	kprintf("dagu-gpu: expected chip id 0x06050002 (a650), windows "
	        "3d00000/3d6a000/3da0000/3d90000\n");

	WindowReads gpucc_reads{}, smmu_reads{}, apps_reads{}, gmu_reads{}, rscc_reads{},
	    gpu_reads{};

	if (level >= kWindows[kWinGpucc].level) {
		RunWindow(kWinGpucc, kGpuccRegs,
		    sizeof(kGpuccRegs) / sizeof(kGpuccRegs[0]), kMaxRegs, &gpucc_reads);
		DecodeGpucc(gpucc_reads);
	}

	if (level >= kWindows[kWinSmmu].level && !g_liveness_lost) {
		RunWindow(kWinSmmu, kSmmuRegs, sizeof(kSmmuRegs) / sizeof(kSmmuRegs[0]),
		    kMaxRegs, &smmu_reads);
		DecodeSmmu(smmu_reads);
		DumpSmmuStreams(smr_pairs);
	}

	if (level >= kWindows[kWinAppsSmmu].level && !g_liveness_lost) {
		RunWindow(kWinAppsSmmu, kSmmuRegs, sizeof(kSmmuRegs) / sizeof(kSmmuRegs[0]),
		    kMaxRegs, &apps_reads);
		DecodeAppsSmmu(apps_reads);
	}

	if (level >= kWindows[kWinGmu].level && !g_liveness_lost) {
		RunWindow(kWinGmu, kGmuRegs, sizeof(kGmuRegs) / sizeof(kGmuRegs[0]),
		    kMaxRegs, &gmu_reads);
		DecodeGmu(gmu_reads);
	}

	if (level >= kWindows[kWinRscc].level && !g_liveness_lost) {
		RunWindow(kWinRscc, kRsccRegs, sizeof(kRsccRegs) / sizeof(kRsccRegs[0]),
		    2, &rscc_reads);
	}

	if (level >= kWindows[kWinGpu].level && !g_liveness_lost) {
		kprintf("dagu-gpu: gpu window sits behind the GX power domain; %u word(s)\n",
		    gpu_words);
		/* The request named RBBM_GPU_IDLE as a register to read.  This generation has
		 * no such register (a6xx_gpu.c uses a GPU_BUSY bit inside RBBM_STATUS, and
		 * NativeAdrenoRing.h:180 relies on the same bit), so the idle state has to be
		 * decoded from RBBM_STATUS below rather than from a dedicated word. */
		kprintf("dagu-gpu: rbbm_gpu_idle: no such register on a6xx; idle is a bit of "
		        "RBBM_STATUS (dword 0x210)\n");
		kprintf("dagu-gpu: rbbm_status: raw value printed below; the CPU must not decode "
		        "busy/fault bits without power\n");
		RunWindow(kWinGpu, kGpuRegs, sizeof(kGpuRegs) / sizeof(kGpuRegs[0]), gpu_words,
		    &gpu_reads);
	} else if (level < kWindows[kWinGpu].level) {
		kprintf("dagu-gpu: window gpu @0x3d00000: SKIPPED (needs level %u)\n",
		    kWindows[kWinGpu].level);
	}

	kprintf("dagu-gpu: summary");
	for (unsigned i = 0; i < kWinCount; ++i) {
		kprintf(" %s=%s", WindowTag(i), WindowState(i, level));
	}
	kprintf(" liveness=%s\n", g_liveness_lost ? "lost" : "ok");

	for (unsigned i = 0; i < kWinCount; ++i) {
		UnmapWindow(&g_window[i]);
	}
	kprintf("dagu-gpu: done (no register was written)\n");
}
