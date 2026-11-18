// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * DaguGpuPowerProbe.cpp - GPU P1a: the smallest WRITE-ENABLED power-on sequence for
 *                          dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC, Adreno 650).
 *
 * P0 (package/DaguGpuProbe.cpp) answered "which windows can be read, and what is the
 * cold state".  This probe answers the next question: does the staged CX power-on and
 * GMU clock bring-up from the SM8250 reference actually work on this tablet, and what
 * does the GMU look like at the P2 entry point.
 *
 * The sequence itself is NOT reimplemented here.  It is the pure-C reference from
 * refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650GmuPower.{c,h}, copied verbatim
 * into package/ (mode 2 = gcc_gpu_cfg_ahb, mode 3 = gpu_cx_gdsc + gpu_cc_ahb/vote,
 * mode 6 = GPLL0 votes + gmu_clk_src 200 MHz + cx_gmu branches).  This file only:
 *
 *   - maps the seven MMIO windows READ-WRITE (kIOMapAnywhere | kIOMapInhibitCache)
 *     and implements A650GpuIo read32/write32/barrier/delay_us;
 *   - prints, before every write, the window/offset/old/new value, and after every
 *     write the read-back plus the bit-level judgement (pwr_on, clk_off, clk_src ...);
 *   - after mode 3/6, reads the P2-entry evidence (GMU CM3/HFI registers and the GPU
 *     RBBM_STATUS word) and prints it;
 *   - optionally ("<mode>,down") collapses GX and CX again so the sequence can be
 *     retried without a reboot.
 *
 * Safety model (see plans/gpu-p1a-power.md):
 *
 *  - Off by default.  Without `dagu-gpu-power=<mode>` the entry point returns before
 *    it maps anything, so a normal image behaves exactly as before.
 *  - Failure only prints: no panic(), no retry beyond the reference's own polls, no
 *    reset.  A bus hang cannot be caught in kernel mode, so every access is announced
 *    first and the last line of the persisted log names the hanging window/register.
 *  - Polling reads of the same offset are logged on the first three iterations and
 *    then every 32nd, so a 500-poll timeout cannot flood the 1 MiB msgbuf while a
 *    hang is still attributed to the right register.
 *  - The two probes are separate entry points.  P0 stays read-only; nothing here is
 *    called from DaguGpuProbe.cpp.
 *
 * Called from NativeUfs.cpp (patches/shengufs-dagu.patch) right after boot_log_tick(0),
 * through a weak import, exactly like the P0 probe.
 */

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTypes.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "A650GmuPower.h"

/* IODelay is an exported kernel symbol (iokit/IOKit/IOLib.h).  Only the prototype is
 * taken by hand, for the same reason package/DaguGpuProbe.cpp does it: including
 * IOLib.h pulls libkern.h's C++ declarations of snprintf/ffs in with internal linkage
 * and the compile then disagrees with misc_protos.h. */
extern "C" void IODelay(unsigned microseconds);

namespace {

/* ------------------------------------------------------------------------- */
/* Log throttling                                                            */
/* ------------------------------------------------------------------------- */

/* A polling loop may read the same offset hundreds of times.  Log the first three
 * accesses to an offset, then every 32nd.  A hang inside a poll is still located by
 * the offset: the last logged line says which register was being polled. */
constexpr unsigned kLogFirst = 3;
constexpr unsigned kLogEvery = 32;
constexpr unsigned kLogSlots = 64;

struct LogCount {
	unsigned win;
	uint32_t offset;
	unsigned count;
};

LogCount g_log[kLogSlots];
unsigned g_log_used;

bool ShouldLog(unsigned win, uint32_t offset)
{
	for (unsigned i = 0; i < g_log_used; ++i) {
		if (g_log[i].win == win && g_log[i].offset == offset) {
			const unsigned n = ++g_log[i].count;
			return n <= kLogFirst || (n % kLogEvery) == 0;
		}
	}
	if (g_log_used < kLogSlots) {
		g_log[g_log_used++] = { win, offset, 1 };
		return true;
	}
	return true;
}

/* ------------------------------------------------------------------------- */
/* Windows                                                                   */
/* ------------------------------------------------------------------------- */

struct WindowDesc {
	const char *tag;
	uint64_t base;
	uint32_t bytes;
};

/* Order and numbering match A650GpuWin* in A650GmuPower.h, which is also pipa's
 * GPB_WIN_* order.  Sizes are the DTS ranges (A650GmuPower.h comments). */
const WindowDesc kWindows[A650GpuWindows] = {
	{ "gcc_gpu", A650_GPU_BASE_GCC_GPU, 0x1000 },   /* GCC 0x171000 + 0x154 max */
	{ "gcc_vote", A650_GPU_BASE_GCC_VOTE, 0x1000 }, /* GPLL0 vote at +0x000 */
	{ "gpucc", A650_GPU_BASE_GPUCC, 0x9000 },
	{ "smmu", A650_GPU_BASE_SMMU_GR0, 0x10000 },
	{ "gpu", A650_GPU_BASE_GPU, 0x40000 },
	{ "gmu", A650_GPU_BASE_GMU, 0x30000 },
	{ "rscc", A650_GPU_BASE_RSCC, 0x10000 },
};

struct Window {
	IOMemoryMap *map;
	volatile uint8_t *addr;
	bool present;
};

Window g_win[A650GpuWindows];

/* GMU byte offsets used by the P2-entry evidence (dword offsets from A650Gmu.c /
 * a6xx_gmu.xml.h; the P0 probe reads the same registers). */
constexpr uint32_t kGmuCm3Sysreset = 0x5000 * 4u;     /* 0x14000 */
constexpr uint32_t kGmuCm3BootConfig = 0x5001 * 4u;   /* 0x14004 */
constexpr uint32_t kGmuCm3FwInitResult = 0x501c * 4u; /* 0x14070 */
constexpr uint32_t kGmuCm3Cfg = 0x502d * 4u;          /* 0x140b4 */
constexpr uint32_t kGmuHfiCtrlStatus = 0x5180 * 4u;   /* 0x14600 */
constexpr uint32_t kGmuHfiSfrAddr = 0x5182 * 4u;      /* 0x14608 */
constexpr uint32_t kGmuHfiQtblInfo = 0x5184 * 4u;     /* 0x14610 */
constexpr uint32_t kGmuGmu2HostIntrInfo = 0x5192 * 4u;/* 0x14648 */
constexpr uint32_t kGpuRbbmStatus = 0x210 * 4u;       /* 0x3d00840 */
constexpr uint32_t kA650ChipId = 0x06050002u;

bool MapWindow(unsigned index)
{
	const WindowDesc &desc = kWindows[index];
	Window &w = g_win[index];

	w.map = nullptr;
	w.addr = nullptr;
	w.present = false;

	IODeviceMemory *memory = IODeviceMemory::withRange(desc.base, desc.bytes);
	if (!memory) {
		return false;
	}
	/* Writable mapping: this probe is the write-enabled stage.  No read-only
	 * attempt: a fallback to a read-only map would silently turn every write
	 * into a fault, and the sequence cannot do its job that way. */
	IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
	memory->release();
	if (!map) {
		return false;
	}
	w.map = map;
	w.addr = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
	w.present = (w.addr != nullptr);
	return w.present;
}

void UnmapWindow(unsigned index)
{
	Window &w = g_win[index];
	if (w.map) {
		w.map->release();
		w.map = nullptr;
	}
	w.addr = nullptr;
	w.present = false;
}

uint32_t RawLoad(unsigned win, uint32_t offset)
{
	return *reinterpret_cast<const volatile uint32_t *>(g_win[win].addr + offset);
}

void RawStore(unsigned win, uint32_t offset, uint32_t value)
{
	*reinterpret_cast<volatile uint32_t *>(g_win[win].addr + offset) = value;
}

void Barrier(void)
{
	__asm__ __volatile__("dsb sy" ::: "memory");
}

/* ------------------------------------------------------------------------- */
/* Value judgement                                                           */
/* ------------------------------------------------------------------------- */

unsigned Bit(uint32_t value, unsigned index)
{
	return (value >> index) & 1u;
}

/* Prints "0x%08x" and then the bit-level judgement for the register, newline last.
 * The caller prints the line prefix ("= " for a read, "^ ... = " for a write
 * read-back), so the value and its meaning always sit on one line. */
void PrintSemantics(unsigned win, uint32_t offset, uint32_t value)
{
	kprintf("0x%08x", value);

	switch (win) {
	case A650GpuWinGccGpu:
		if (offset == A650_GCC_GPU_CFG_AHB) {
			kprintf(" gcc_gpu_cfg_ahb clk_off=%u enable=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_GCC_GPU_MEMNOC_GFX) {
			kprintf(" gcc_gpu_memnoc_gfx clk_off=%u enable=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_GCC_GPU_SNOC_DVM_GFX) {
			kprintf(" gcc_gpu_snoc_dvm_gfx clk_off=%u enable=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_GCC_GPU_MISC) {
			kprintf(" gcc_gpu_misc gpll0_active_input=%u", value & 3u);
		} else if (offset == A650_GCC_DDRSS_GPU_AXI) {
			kprintf(" gcc_ddrss_gpu_axi clk_off=%u enable=%u", Bit(value, 31), Bit(value, 0));
		}
		break;
	case A650GpuWinGccVote:
		if (offset == A650_GCC_PLL_VOTE) {
			kprintf(" gpll0_gpu_vote bit15=%u bit16=%u", Bit(value, 15), Bit(value, 16));
		}
		break;
	case A650GpuWinGpucc:
		if (offset == A650_CC_CX_GDSCR) {
			kprintf(" gpu_cx_gdsc pwr_on=%u sw_collapse=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_CC_GX_GDSCR) {
			kprintf(" gpu_gx_gdsc pwr_on=%u sw_collapse=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_CC_CX_GDS_HW_CTRL) {
			kprintf(" gpu_cx_gds_hw_ctrl pwr_on=%u", Bit(value, 31));
		} else if (offset == A650_CC_AHB_CLK) {
			kprintf(" gpu_cc_ahb_clk clk_off=%u enable=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_CC_SMMU_VOTE_CLK) {
			kprintf(" gpu_cc_hlos1_vote_gpu_smmu_clk clk_off=%u enable=%u",
			    Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_CC_CX_GMU_CLK) {
			kprintf(" gpu_cc_cx_gmu_clk clk_off=%u enable=%u wake=0x%x sleep=0x%x",
			    Bit(value, 31), Bit(value, 0), (value >> 4) & 0xfu,
			    (value >> 8) & 0xfu);
		} else if (offset == A650_CC_CXO_CLK) {
			kprintf(" gpu_cc_cxo_clk clk_off=%u enable=%u", Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_CC_GMU_RCGR) {
			kprintf(" gmu_clk_src root_en=%u root_off=%u cmd_update=%u",
			    Bit(value, 1), Bit(value, 31), Bit(value, 0));
		} else if (offset == A650_CC_GMU_RCGR + 4) {
			kprintf(" gmu_clk_src_cfg src_sel=%u hid_field=0x%x (want src_sel=6, hid=2)",
			    (value >> 8) & 7u, value & 0x1fu);
		} else if (offset == A650_CC_PLL1_MODE) {
			kprintf(" gpu_cc_pll1 mode");
		}
		break;
	case A650GpuWinSmmu:
		if (offset == A650_SMMU_ID0) {
			kprintf(" kgsl-smmu id0 num_smr=%u", value & 0xffu);
		} else if (offset == A650_SMMU_GFSR) {
			kprintf(" kgsl-smmu gfsr");
		} else if (offset >= A650_SMMU_SMR(0) && offset < A650_SMMU_SMR(A650_SMMU_MAX_SMR)) {
			kprintf(" smr[%u] valid=%u", (offset - A650_SMMU_SMR(0)) / 4u,
			    Bit(value, 31));
		} else if (offset >= A650_SMMU_S2CR(0) && offset < A650_SMMU_S2CR(A650_SMMU_MAX_SMR)) {
			kprintf(" s2cr[%u] type=%u", (offset - A650_SMMU_S2CR(0)) / 4u,
			    value & 3u);
		}
		break;
	case A650GpuWinGpu:
		if (offset == kGpuRbbmStatus) {
			kprintf(" RBBM_STATUS (GX domain)");
		}
		break;
	case A650GpuWinGmu:
		if (offset == kGmuCm3Sysreset) {
			kprintf(" CM3_SYSRESET cm3_reset=%u (1 = held in reset)", Bit(value, 0));
		} else if (offset == kGmuCm3BootConfig) {
			kprintf(" CM3_BOOT_CONFIG");
		} else if (offset == kGmuCm3FwInitResult) {
			kprintf(" CM3_FW_INIT_RESULT");
		} else if (offset == kGmuCm3Cfg) {
			kprintf(" CM3_CFG");
		} else if (offset == kGmuHfiCtrlStatus) {
			kprintf(" HFI_CTRL_STATUS");
		} else if (offset == kGmuHfiSfrAddr) {
			kprintf(" HFI_SFR_ADDR chip_id=0x%08x %s", value,
			    value == kA650ChipId ? "MATCH a650" : "expected 0x06050002");
		} else if (offset == kGmuHfiQtblInfo) {
			kprintf(" HFI_QTBL_INFO");
		} else if (offset == kGmuGmu2HostIntrInfo) {
			kprintf(" GMU2HOST_INTR_INFO");
		}
		break;
	default:
		break;
	}

	kprintf("\n");
}

/* ------------------------------------------------------------------------- */
/* A650GpuIo callbacks                                                       */
/* ------------------------------------------------------------------------- */

A650GpuIo g_io;

bool ValidAccess(unsigned win, size_t offset)
{
	if (win >= A650GpuWindows || !g_win[win].present) {
		return false;
	}
	if (offset + 4u > kWindows[win].bytes) {
		return false;
	}
	return true;
}

int IoRead32(void *, unsigned win, size_t offset, uint32_t *out)
{
	if (!out || !ValidAccess(win, offset)) {
		return -1;
	}
	const uint32_t off = (uint32_t)offset;
	const bool log = ShouldLog(win, off);
	if (log) {
		kprintf("dagu-gpu-power: r %-8s +0x%05x = ", kWindows[win].tag, off);
	}
	const uint32_t value = RawLoad(win, off);
	*out = value;
	if (log) {
		PrintSemantics(win, off, value);
	}
	return 0;
}

int IoWrite32(void *, unsigned win, size_t offset, uint32_t value)
{
	if (!ValidAccess(win, offset)) {
		return -1;
	}
	const uint32_t off = (uint32_t)offset;
	const uint32_t old = RawLoad(win, off);

	/* Before the store: target, old value, new value.  This is the line that
	 * locates a hang if the store itself never retires. */
	kprintf("dagu-gpu-power: W %-8s +0x%05x old=0x%08x new=0x%08x\n",
	    kWindows[win].tag, off, old, value);
	RawStore(win, off, value);
	Barrier();

	/* After the store: read back and judge the resulting bit pattern. */
	const uint32_t now = RawLoad(win, off);
	kprintf("dagu-gpu-power:   ^ %-8s +0x%05x = ", kWindows[win].tag, off);
	PrintSemantics(win, off, now);
	return 0;
}

int IoBarrier(void *)
{
	Barrier();
	return 0;
}

void IoDelay(void *, unsigned microseconds)
{
	IODelay(microseconds);
}

/* ------------------------------------------------------------------------- */
/* P2-entry evidence (read-only, mode 3/6 only)                              */
/* ------------------------------------------------------------------------- */

void ReadEvidence(unsigned win, uint32_t offset)
{
	uint32_t value = 0;
	if (g_io.read32(g_io.cookie, win, offset, &value)) {
		kprintf("dagu-gpu-power: evidence %s +0x%05x: access refused\n",
		    kWindows[win].tag, offset);
	}
}

void P2Evidence(unsigned mode)
{
	kprintf("dagu-gpu-power: P2 entry evidence (read-only, no writes)\n");
	if (mode < 6) {
		/* mode 3 powers CX but leaves gpu_cc_cx_gmu_clk off (mode 6 owns it).
		 * The GMU register block sits behind that clock question, so this is the
		 * one read path that may stall the AHB bus in mode 3. */
		kprintf("dagu-gpu-power:   WARNING: mode 3 leaves gpu_cc_cx_gmu_clk off; "
		        "the GMU reads below may stall the bus\n");
	}
	ReadEvidence(A650GpuWinGmu, kGmuCm3Sysreset);
	ReadEvidence(A650GpuWinGmu, kGmuCm3BootConfig);
	ReadEvidence(A650GpuWinGmu, kGmuCm3FwInitResult);
	ReadEvidence(A650GpuWinGmu, kGmuCm3Cfg);
	ReadEvidence(A650GpuWinGmu, kGmuHfiCtrlStatus);
	ReadEvidence(A650GpuWinGmu, kGmuHfiSfrAddr);
	ReadEvidence(A650GpuWinGmu, kGmuHfiQtblInfo);
	ReadEvidence(A650GpuWinGmu, kGmuGmu2HostIntrInfo);
	/* Last on purpose: RBBM_STATUS is in the GX-gated space and GX is collapsed
	 * (the GMU owns it; mode 3/6 never power it), so this is the most likely
	 * single access to hang.  Being last means the log still carries the whole
	 * GMU evidence above it. */
	kprintf("dagu-gpu-power:   WARNING: RBBM_STATUS is GX-gated and GX is collapsed; "
	        "this is the last read on purpose\n");
	ReadEvidence(A650GpuWinGpu, kGpuRbbmStatus);
}

/* ------------------------------------------------------------------------- */
/* Down path: collapse GX and CX again                                       */
/* ------------------------------------------------------------------------- */

void CollapseGdsc(const char *name, uint32_t gdscr)
{
	uint32_t before = RawLoad(A650GpuWinGpucc, gdscr);
	if (!(before & A650_GDSC_PWR_ON)) {
		kprintf("dagu-gpu-power: down %s pwr_on=0 (already collapsed, no write)\n", name);
		return;
	}
	kprintf("dagu-gpu-power: down %s pwr_on=1 -> SW_COLLAPSE\n", name);
	if (IoWrite32(nullptr, A650GpuWinGpucc, gdscr, before | A650_GDSC_SW_COLLAPSE)) {
		kprintf("dagu-gpu-power: down %s write failed\n", name);
		return;
	}
	uint32_t after = before;
	unsigned polls = 0;
	for (; polls < 200; ++polls) {
		after = RawLoad(A650GpuWinGpucc, gdscr);
		if (!(after & A650_GDSC_PWR_ON)) {
			break;
		}
		IoDelay(nullptr, 10);
	}
	kprintf("dagu-gpu-power: down %s after=0x%08x pwr_on=%u polls=%u\n",
	    name, after, Bit(after, 31), polls);
}

void PowerDown(void)
{
	kprintf("dagu-gpu-power: down: collapsing GX then CX (GDSC SW_COLLAPSE)\n");
	/* GX first, as Linux powers the GPU down.  A GX that is already off is not
	 * written: the GMU owns that GDSC, and there is nothing to collapse. */
	CollapseGdsc("gx_gdsc", A650_CC_GX_GDSCR);
	CollapseGdsc("cx_gdsc", A650_CC_CX_GDSCR);
}

/* ------------------------------------------------------------------------- */
/* Boot argument parsing                                                     */
/* ------------------------------------------------------------------------- */

bool MatchDown(const char *p)
{
	const char word[] = "down";
	for (unsigned i = 0; i < 4; ++i) {
		char c = p[i];
		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if (c != word[i]) {
			return false;
		}
	}
	return p[4] == '\0' || p[4] == ' ' || p[4] == ',';
}

const char *StageName(A650GpuStageState state)
{
	switch (state) {
	case A650GpuDone: return "done";
	case A650GpuSkippedPrereq: return "skipped-prereq";
	case A650GpuSkippedMode: return "skipped-mode";
	case A650GpuNoMap: return "nomap";
	case A650GpuNotRun:
	default: return "not-run";
	}
}

}  // namespace

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

extern "C" void dagu_gpu_power_probe_run(void)
{
	char arg[64];
	unsigned mode = 0;
	bool down = false;

	for (unsigned i = 0; i < sizeof(arg); ++i) {
		arg[i] = '\0';
	}
	if (PE_parse_boot_arg_str("dagu-gpu-power", arg, (int)sizeof(arg))) {
		const char *p = arg;
		while (*p == ' ' || *p == '\t') {
			++p;
		}
		unsigned digits = 0;
		while (*p >= '0' && *p <= '9' && digits < 3) {
			mode = mode * 10u + (unsigned)(*p - '0');
			++p;
			++digits;
		}
		while (*p == ' ' || *p == '\t') {
			++p;
		}
		if (*p == ',') {
			++p;
			while (*p == ' ' || *p == '\t') {
				++p;
			}
			down = MatchDown(p);
		}
	}

	if (mode == 0u) {
		return;   /* default: off, and silent */
	}
	if (mode != 2u && mode != 3u && mode != 6u) {
		kprintf("dagu-gpu-power: unsupported mode=%u; expected 2, 3 or 6. Not running\n",
		    mode);
		return;
	}

	kprintf("dagu-gpu-power: probe start mode=%u down=%u (WRITE ENABLED)\n", mode,
	    down ? 1u : 0u);
	kprintf("dagu-gpu-power: sequence: m2 gcc_gpu_cfg_ahb; m3 gpu_cx_gdsc + "
	        "gpu_cc_ahb/smmu_vote; m6 GPLL0 votes + gmu_clk_src 200MHz + cx_gmu\n");

	unsigned have = 0;
	for (unsigned i = 0; i < A650GpuWindows; ++i) {
		Window &w = g_win[i];
		w.map = nullptr;
		w.addr = nullptr;
		w.present = false;
		if (MapWindow(i)) {
			have |= 1u << i;
			kprintf("dagu-gpu-power: map %-8s @0x%llx bytes=0x%05x ok (rw, cache-inhibited)\n",
			    kWindows[i].tag, (unsigned long long)kWindows[i].base,
			    kWindows[i].bytes);
		} else {
			kprintf("dagu-gpu-power: map %-8s @0x%llx bytes=0x%05x REFUSED\n",
			    kWindows[i].tag, (unsigned long long)kWindows[i].base,
			    kWindows[i].bytes);
		}
	}

	g_io.cookie = nullptr;
	g_io.read32 = IoRead32;
	g_io.write32 = IoWrite32;
	g_io.barrier = IoBarrier;
	g_io.delay_us = IoDelay;

	A650GpuResult result = {};
	A650GpuBringup(&g_io, mode, have, &result);

	bool clocks_ok = false;
	A650GmuClocksResult clocks = {};
	if (mode >= 6u) {
		kprintf("dagu-gpu-power: mode 6: GMU clock bring-up (GPLL0 votes, "
		        "gmu_clk_src 200MHz, cx_gmu)\n");
		const int rc = A650GmuClocksEnable(&g_io, &result, &clocks);
		clocks_ok = (rc == 0);
		kprintf("dagu-gpu-power: clocks rc=%d step=%u failed=%u rcg_polls=%u "
		        "branch_polls=%u\n", rc, clocks.step, clocks.failed,
		    clocks.rcg_polls, clocks.branch_polls);
		kprintf("dagu-gpu-power: clocks readback vote=0x%08x gmu_cmd=0x%08x "
		        "gmu_cfg=0x%08x cx_gmu=0x%08x ahb=0x%08x cxo=0x%08x axi=0x%08x "
		        "memnoc=0x%08x pll1=0x%08x\n",
		    clocks.vote, clocks.gmu_cmd, clocks.gmu_cfg, clocks.cx_gmu,
		    clocks.ahb, clocks.cxo, clocks.axi, clocks.memnoc, clocks.pll1_mode);
	} else {
		kprintf("dagu-gpu-power: GMU clocks not requested (mode %u < 6)\n", mode);
	}

	kprintf("dagu-gpu-power: summary mode=%u gcc=%s cc=%s smmu=%s gpu=%s "
	        "enabled_ahb=%u powered_cx=%u powered_clocks=%u io_error=%u clocks_ok=%u\n",
	    mode, StageName(result.gcc), StageName(result.cc), StageName(result.smmu),
	    StageName(result.gpu), result.enabled_ahb, result.powered_cx,
	    result.powered_clocks, result.io_error, clocks_ok ? 1u : 0u);
	kprintf("dagu-gpu-power: values cfg_ahb=0x%08x cfg_ahb_after=0x%08x "
	        "cx_gdscr=0x%08x gx_gdscr=0x%08x cc_ahb=0x%08x cc_smmu=0x%08x "
	        "cc_gmu=0x%08x pll_vote=0x%08x\n",
	    result.cfg_ahb, result.cfg_ahb_after, result.cx_gdscr, result.gx_gdscr,
	    result.cc_ahb, result.cc_smmu, result.cc_gmu, result.pll_vote);
	kprintf("dagu-gpu-power: values smmu scr0=0x%08x id0=0x%08x gfsr=0x%08x "
	        "smr_valid=%u rbbm_status=0x%08x\n",
	    result.scr0, result.id0, result.gfsr, result.smr_valid, result.rbbm_status);

	/* The evidence needs CX powered; if the GDSC never came up, the GMU read
	 * would be a guaranteed bus stall with nothing to learn from it. */
	if (mode >= 3u) {
		if (A650GpuGdscIsOn(result.cx_gdscr)) {
			P2Evidence(mode);
		} else {
			kprintf("dagu-gpu-power: P2 evidence SKIPPED: gpu_cx_gdsc pwr_on=0\n");
		}
	} else {
		kprintf("dagu-gpu-power: P2 evidence skipped (mode 2)\n");
	}

	if (down) {
		PowerDown();
	}

	for (unsigned i = 0; i < A650GpuWindows; ++i) {
		UnmapWindow(i);
	}
	kprintf("dagu-gpu-power: done (mode %u%s)\n", mode, down ? ", down" : "");
}
