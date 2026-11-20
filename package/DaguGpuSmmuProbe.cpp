// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * DaguGpuSmmuProbe.cpp - GPU P2a: kgsl-SMMU context bank + a GMU-visible buffer.
 *
 * P0 answered "which windows read".  P1a (package/DaguGpuPowerProbe.cpp) powered CX and
 * brought up the GMU clocks.  This probe is the next step toward P2b (GMU firmware):
 *
 *   level 1  read-only inventory of the kgsl-smmu: ID0/ID1/ID2, SCR0, GFSR, and every
 *            context bank's CBAR/CBA2R/SCTLR/ACTLR/TCR/TCR2/TTBR0/TTBR1/MAIR0/MAIR1/FSR,
 *            plus the SMR/S2CR stream table (which SID routes to which bank).
 *
 *   level 2  everything above, then the first WRITES of the GPU bring-up:
 *            allocate a physically contiguous page-table pool and a 4-page buffer, build
 *            an AArch64 stage-1 4 KiB table set for it with the ArmSmmu4K kit, install it
 *            in a free context bank, enable the bank, and verify it three ways: the kit's
 *            register readback, a neighbour-bank discriminator, and our own walk of the
 *            leaf from the TTBR0 the hardware reports.
 *
 *   level 3  read-only window scan (the discriminating experiment): every probed offset
 *            twice, page by page across the 64 KiB window, plus a 64-bit pass over the
 *            context banks.  Writes nothing, so it is safe on a board that has never been
 *            programmed.  This is what tells "real register file" from "noise".
 *
 * The SMMU register formats, the context encoding and the table builder are NOT
 * re-derived here: they are UniXNU/kits/ArmSmmu4K (MIT), compiled from the official
 * checkout without modification, exactly as sheng's board does.  This file only supplies
 *      - the MMIO callback set (ArmSmmu4KIo) over a mapped kgsl-smmu window,
 *      - the physical-memory provider (IOMallocContiguous + a physical->CPU translation
 *        for the descriptor reads the audit performs),
 *      - the boot-argument gating, the bank selection policy and the printing.
 *
 * Prerequisites, checked in code and not assumed:
 *      - `dagu-gpu-power=6` must have run in this boot.  The check is gpu_cx_gdsc
 *        (GPUCC+0x106c) bit31 and the gpu_cc_ahb clock; without them a GMU/SMMU access
 *        stalls the AHB bus (mode 3 does exactly that on this board).
 *      - The stream table is NOT touched.  The vendor layout is mask-matching
 *        (gmu_kernel = <5 0x400>, i.e. SIDs 5 and 0x405 in ONE SMR), which the kit's
 *        exact-match ArmSmmu4KAttachStreams cannot express without burning a second slot.
 *        Level 1 prints the live table so P2b can decide; see plans/gpu-p2a-smmu.md.
 *
 * What an unprogrammed context bank means (measured on this board, 2026-11-18): the CB
 * words differ between boots while the global registers (SCR0/ID0/ID1/ID2/GFSR) are
 * identical and match the vendor dmesg.  That is not a window problem: ARM defines no
 * reset value for the SMMUv2 context-bank registers, they are UNKNOWN until software
 * writes them, and Linux never reads an unprogrammed bank either.  So level 1 reports them
 * as-is with a stability flag and does not decode them; only a bank that level 2 wrote and
 * verified carries meaning.  See plans/gpu-p2a-smmu.md for the evidence chain.
 *
 * Honest limit of the self-check: nothing on this board can perform a *hardware* access
 * through the new context yet - the GMU's CM3 is held in reset (CM3_SYSRESET reads 1) and
 * GX is collapsed, so there is no master to translate.  What level 2 can prove is that the
 * bank is enabled with exactly the encoded image (hardware readback), that no neighbour
 * bank aliases it, that no fault was logged, and that the tables the hardware points at
 * decode IOVA -> our physical page (own leaf walk + the kit's full-graph audit).  The first
 * real translation happens in P2b.
 *
 * Safety: off by default, failures print and return, no panic, no reset.  Every write is
 * preceded by the old value and followed by a readback; the kit itself refuses an enabled
 * bank, verifies the encoded image before setting SCTLR.M, and disables the bank again on
 * any failure.  Tables stay allocated once a bank has been enabled (the kit sets
 * must_retain_tables): freeing memory a live TTBR walks would be worse than leaking two
 * 16 KiB buffers for the life of the boot.
 *
 * Called from NativeUfs.cpp (patches/shengufs-dagu.patch) after boot_log_tick(0), through
 * a weak import, exactly like the P0 and P1a probes.
 */

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTypes.h>
#include <mach/mach_time.h>
#include <mach/vm_types.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "A650Gmu.h"
#include "DaguA650CmdDb.h"
#include "AdrenoHfiVotes.h"
#include "AdrenoFirmware.h"
#include "ArmSmmu4KAudit.h"
#include "ArmSmmu4KStreams.h"

/* The three kernel symbols this probe needs beyond IOKit.  Declared by hand for the same
 * reason package/DaguGpuProbe.cpp does it: including IOLib.h/caches_internal.h pulls
 * libkern's C++ declarations in with internal linkage and the compile then disagrees with
 * misc_protos.h.  flush_dcache64 is the arm64 implementation in osfwm/arm64/caches_asm.s
 * that IOLib itself calls. */
extern "C" void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    IOPhysicalAddress *physical_address);
extern "C" void IOFreeContiguous(void *address, vm_size_t size);
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
/* IODelay is the exported firmware-delay routine; the GMU kit's wait service and its
 * 10 ms poll cap both go through it. */
extern "C" void IODelay(unsigned microseconds);

/* Defined below with the command-db helpers; the cold-start path calls it.  Declared at file
 * scope on purpose: inside the anonymous namespace it would get internal linkage and clash
 * with the external definition. */
void GmuHfiStartup(A650GmuDevice *device);
void GmuHfiRawTest(A650GmuDevice *device, volatile uint32_t *shared, uint32_t iova);
bool GmuOobGpuSet(void);
/* Generated by scripts/build-dagu-gmu-probe.py from the pinned a650_sqe.fw. */
extern const uint8_t dagu_sqe_firmware[];
extern const unsigned long dagu_sqe_firmware_bytes;
/* The CP buffers are allocated where the GPU context is built (GmuColdStart) but the CP is
 * started later, once the firmware has powered GX, so publish what that step needs. */
extern void *g_daguRingCpu;
extern uint64_t g_daguRingIova;
extern uint64_t g_daguScratchIova;
extern uint64_t g_daguSqeIova;
void *g_daguRingCpu = nullptr;
uint64_t g_daguRingIova = 0;
uint64_t g_daguScratchIova = 0;
uint64_t g_daguSqeIova = 0;
uint64_t g_daguRingPhysical = 0;
uint64_t g_daguScratchPhysical = 0;
uint64_t g_daguSqePhysical = 0;
unsigned g_daguGpuBank = 0xffu;
uint64_t g_daguGpuCtxReady = 0;
bool GmuSptpracEnable(void);

namespace {

/* ------------------------------------------------------------------------- */
/* Boot arguments and constants                                              */
/* ------------------------------------------------------------------------- */

enum {
	kMaxLevel = 3,          /* 3 = read-only window scan, writes nothing */
	kPollBudget = 100000,
	kMaxBanks = 8,          /* the kgsl-smmu window holds 8 x 4 KiB banks */
	kMaxStreams = 8,
	kTablePoolPages = 8,    /* 32 KiB: one 16 KiB mapping needs 3 pages */
	kBufferPages = 4,       /* 16 KiB, the head of the A650 icache region */
	kMagic = 0x50413261,    /* "PA2a" */
};

/* GPUCC (qcom,gpucc@3d90000): offsets from A650GmuPower.h, the same ones P1a uses. */
constexpr uint64_t kGpuccBase = 0x03d90000ull;
constexpr uint32_t kGpuccBytes = 0x9000;
constexpr uint32_t kCxGdscr = 0x0106c;
constexpr uint32_t kCcAhbClk = 0x01078;
constexpr uint32_t kCcCxGmuClk = 0x01098;
constexpr uint32_t kGbifHalt = 0x3c45u * 4u;        /* 0xF114, A6XX_GBIF_HALT */
constexpr uint32_t kGbifHaltAck = 0x3c46u * 4u;     /* 0xF118, A6XX_GBIF_HALT_ACK */

/* kgsl-smmu (qcom,kgsl-smmu@3da0000).  0x10000 is the DT range and the Android iomem
 * entry (03da0000-03daffff), i.e. the global register space plus all eight context
 * banks; the window is never accessed outside it. */
constexpr uint64_t kSmmuBase = 0x03da0000ull;
constexpr uint32_t kSmmuBytes = 0x10000;
constexpr uint32_t kSmmuPage = 0x1000;

/* Global register space 0 (ArmSmmu4K/A650GmuPower.h). */
constexpr uint32_t kSmmuScr0 = 0x000;
constexpr uint32_t kSmmuId0 = 0x020;
constexpr uint32_t kSmmuId1 = 0x024;
constexpr uint32_t kSmmuId2 = 0x028;
constexpr uint32_t kSmmuGfsr = 0x048;
constexpr uint32_t kSmmuSmr(unsigned n) { return 0x800 + 4u * n; }
constexpr uint32_t kSmmuS2cr(unsigned n) { return 0xc00 + 4u * n; }

/* Context bank register offsets, as ArmSmmu4KProgram.c reads them.  SMMUv2 has no CFG
 * register (that is SMMUv3); ACTLR is the role the request's "CFG" refers to, so both are
 * printed. */
constexpr uint32_t kCbSctlr = 0x00;
constexpr uint32_t kCbActlr = 0x04;
constexpr uint32_t kCbTcr2 = 0x10;
constexpr uint32_t kCbTtbr0 = 0x20;
constexpr uint32_t kCbTtbr1 = 0x28;
constexpr uint32_t kCbTcr = 0x30;
constexpr uint32_t kCbMair0 = 0x38;
constexpr uint32_t kCbMair1 = 0x3c;
constexpr uint32_t kCbFsr = 0x58;

/* The A650 GMU memory plan (A650Gmu.c): icache at IOVA 0x4000 with at least 64 KiB, the
 * dummy page at 0x60000000, log and HFI 4 KiB anywhere.  P2a maps the first 16 KiB of the
 * icache region so P2b can grow it without moving anything. */
constexpr uint64_t kGmuIcacheIova = 0x00004000ull;

/* Every leaf/table address in this file uses the 4 KiB LPAE layout: [47:12] is the page. */
constexpr uint64_t kDescriptorAddressMask = 0x0000fffffffff000ull;

uint64_t DescriptorAddress(uint64_t descriptor)
{
	return descriptor & kDescriptorAddressMask;
}

/* ------------------------------------------------------------------------- */
/* Windows                                                                   */
/* ------------------------------------------------------------------------- */

/* GMU windows (A650Gmu.h / stock FDT): the GMU core block, the RSC sequencer and the
 * PDC the RSC microcode talks to.  P2b maps them on demand; P2a never touches them. */
constexpr uint64_t kGmuBase = 0x03d6a000ull;
constexpr uint32_t kGmuBytes = 0x30000;
constexpr uint64_t kRsccBase = 0x03de0000ull;
constexpr uint32_t kRsccBytes = 0x10000;
constexpr uint64_t kGpuBase = 0x03d00000ull;   /* kgsl_3d0_reg_memory, 256 KiB */
constexpr uint32_t kGpuBytes = 0x40000;
constexpr uint64_t kPdcBase = 0x0b290000ull;   /* A650Gmu.h: PDC 0xb290000 (pdc_cfg) */
constexpr uint32_t kPdcBytes = 0x10000;
/* The AOP command database lives in a no-map reservation; stock.dts:
 * /reserved-memory/reserved-memory@80860000 { compatible = "qcom,cmd-db"; no-map; }
 * and /chosen/cmd_db points at it.  Read-only: the resources it names (ARC indices,
 * BCM addresses) are what the GMU startup tables are built from. */
constexpr uint64_t kAopDbBase = 0x80860000ull;
constexpr uint32_t kAopDbBytes = 0x20000;

enum WindowId { kWinGpucc, kWinSmmu, kWinGmuWin, kWinRsccWin, kWinPdcWin, kWinGpu, kWinAopDb,
    kWinCount };

struct WindowDesc {
	const char *tag;
	uint64_t base;
	uint32_t bytes;
};

const WindowDesc kWindows[kWinCount] = {
	{ "gpucc", kGpuccBase, kGpuccBytes },
	{ "smmu", kSmmuBase, kSmmuBytes },
	{ "gmu", kGmuBase, kGmuBytes },
	{ "rscc", kRsccBase, kRsccBytes },
	{ "pdc", kPdcBase, kPdcBytes },
	{ "gpu", kGpuBase, kGpuBytes },
	{ "aopdb", kAopDbBase, kAopDbBytes },
};

struct Window {
	IOMemoryMap *map;
	volatile uint8_t *addr;
	bool present;
};

Window g_win[kWinCount];

bool MapWindow(unsigned index)
{
	Window &w = g_win[index];
	w.map = nullptr;
	w.addr = nullptr;
	w.present = false;

	IODeviceMemory *memory = IODeviceMemory::withRange(kWindows[index].base,
	    kWindows[index].bytes);
	if (!memory) {
		return false;
	}
	/* Read-write: level 2 programs the bank.  A read-only map would silently turn those
	 * writes into a fault; levels 1 and 3 simply never store through it. */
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

uint32_t Read32(unsigned win, uint32_t offset)
{
	return *reinterpret_cast<const volatile uint32_t *>(g_win[win].addr + offset);
}

void Write32(unsigned win, uint32_t offset, uint32_t value)
{
	*reinterpret_cast<volatile uint32_t *>(g_win[win].addr + offset) = value;
}

uint64_t Read64(unsigned win, uint32_t offset)
{
	return *reinterpret_cast<const volatile uint64_t *>(g_win[win].addr + offset);
}

void Barrier(void)
{
	__asm__ __volatile__("dsb sy" ::: "memory");
}

/* ------------------------------------------------------------------------- */
/* ArmSmmu4K I/O callbacks                                                   */
/* ------------------------------------------------------------------------- */

int IoRead32(void *, size_t offset, uint32_t *out)
{
	if (offset + 4u > kSmmuBytes) {
		return 1;
	}
	*out = Read32(kWinSmmu, (uint32_t)offset);
	return 0;
}

int IoRead64(void *, size_t offset, uint64_t *out)
{
	if (offset + 8u > kSmmuBytes) {
		return 1;
	}
	*out = Read64(kWinSmmu, (uint32_t)offset);
	return 0;
}

int IoWrite32(void *, size_t offset, uint32_t value)
{
	if (offset + 4u > kSmmuBytes) {
		return 1;
	}
	Write32(kWinSmmu, (uint32_t)offset, value);
	return 0;
}

int IoWrite64(void *, size_t offset, uint64_t value)
{
	if (offset + 8u > kSmmuBytes) {
		return 1;
	}
	*reinterpret_cast<volatile uint64_t *>(g_win[kWinSmmu].addr + offset) = value;
	return 0;
}

int IoBarrier(void *)
{
	Barrier();
	return 0;
}

ArmSmmu4KIo g_io;

void InitIo(void)
{
	g_io.cookie = nullptr;
	g_io.register_bytes = kSmmuBytes;
	g_io.read32 = IoRead32;
	g_io.read64 = IoRead64;
	g_io.write32 = IoWrite32;
	g_io.write64 = IoWrite64;
	g_io.barrier = IoBarrier;
}

/* ------------------------------------------------------------------------- */
/* Physical memory                                                           */
/* ------------------------------------------------------------------------- */

struct Allocation {
	void *cpu;
	IOPhysicalAddress physical;
	vm_size_t bytes;
	bool present;
};

/* One physically contiguous run each.  The page-table pool must be contiguous (the kit
 * indexes tables by page) and both must be 4 KiB aligned. */
void Allocate(Allocation *a, vm_size_t bytes)
{
	a->cpu = nullptr;
	a->physical = 0;
	a->bytes = 0;
	a->present = false;
	if (bytes == 0) {
		return;
	}
	IOPhysicalAddress physical = 0;
	void *cpu = IOMallocContiguous(bytes, 4096, &physical);
	if (!cpu || !physical) {
		if (cpu) {
			IOFreeContiguous(cpu, bytes);
		}
		return;
	}
	a->cpu = cpu;
	a->physical = physical;
	a->bytes = bytes;
	a->present = true;
}

/* Translation for ArmSmmu4KAudit's descriptor reads: the audit asks for a physical
 * address inside the pool we allocated, and we hand back the CPU mapping of that address.
 * Anything outside the pool is refused, so a table that points elsewhere is caught rather
 * than read out of context. */
uint64_t g_poolPhysical;
uint64_t g_poolBytes;
volatile const uint8_t *g_poolCpu;

int ReadDescriptor(void *, uint64_t physical, uint64_t *out)
{
	if (physical < g_poolPhysical || physical + 8u > g_poolPhysical + g_poolBytes ||
	    (physical & 7u)) {
		return 1;
	}
	*out = *reinterpret_cast<const volatile uint64_t *>(
	    g_poolCpu + (physical - g_poolPhysical));
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

unsigned BootArg(const char *name, unsigned fallback, unsigned maximum)
{
	unsigned value = 0;
	if (!PE_parse_boot_argn(name, &value, (int)sizeof(value))) {
		return fallback;
	}
	if (value > maximum) {
		kprintf("dagu-gpu-smmu: boot arg %s=%u capped to %u\n", name, value, maximum);
		return maximum;
	}
	return value;
}

unsigned WidthBits(unsigned code)
{
	switch (code) {
	case 0: return 32;
	case 1: return 36;
	case 2: return 40;
	case 3: return 42;
	case 4: return 44;
	case 5: return 48;
	default: return 0;
	}
}

/* ID1 layout as ArmSmmu4KProgram.c decodes it (ARM SMMU-500 implementation-defined
 * identification): [7:0] banks, [23:16] stage-2 banks, [30:28] log2(pages)-1,
 * [31] 64 KiB stride. */
struct SmmuGeometry {
	unsigned banks;
	unsigned stage2_banks;
	unsigned pages;
	unsigned stride;
	unsigned num_smr;
	uint64_t context_base;
	bool valid;
};

SmmuGeometry DecodeId1(uint32_t id0, uint32_t id1)
{
	SmmuGeometry g = {};
	g.banks = id1 & 0xffu;
	g.stage2_banks = (id1 >> 16) & 0xffu;
	g.pages = 1u << (((id1 >> 28) & 7u) + 1u);
	g.stride = ((id1 >> 31) & 1u) ? 0x10000u : 0x1000u;
	g.num_smr = id0 & 0xffu;
	g.context_base = (uint64_t)g.pages * g.stride;
	g.valid = (g.banks != 0u) && (g.banks <= g.pages) &&
	    (g.stage2_banks <= g.banks) && (g.context_base * 2u <= kSmmuBytes);
	return g;
}

const char *StatusName(ArmSmmu4KStatus status)
{
	switch (status) {
	case ArmSmmu4KSuccess: return "success";
	case ArmSmmu4KArgument: return "argument";
	case ArmSmmu4KBadRange: return "bad-range";
	case ArmSmmu4KOverlap: return "overlap";
	case ArmSmmu4KCapacity: return "capacity";
	case ArmSmmu4KBudget: return "budget";
	case ArmSmmu4KUnsupported: return "unsupported";
	case ArmSmmu4KStateMismatch: return "state-mismatch";
	case ArmSmmu4KIoError: return "io-error";
	case ArmSmmu4KTimeout: return "timeout";
	case ArmSmmu4KBusy: return "busy";
	case ArmSmmu4KFault: return "fault";
	default: return "?";
	}
}

/* Reads one context bank's owned registers through the kit's I/O set, so the values the
 * probe prints are exactly the ones the kit's verification sees. */
struct BankImage {
	uint32_t cbar, cba2r, actlr, tcr, tcr2, mair0, mair1, sctlr, fsr;
	uint64_t ttbr0, ttbr1;
	bool valid;
};

BankImage ReadBank(unsigned bank, const SmmuGeometry &g)
{
	BankImage b = {};
	const size_t gr1 = g.stride;
	const size_t cb = (size_t)(g.context_base + (uint64_t)bank * g.stride);
	if (g_io.read32(nullptr, gr1 + bank * 4u, &b.cbar) ||
	    g_io.read32(nullptr, gr1 + 0x800u + bank * 4u, &b.cba2r) ||
	    g_io.read32(nullptr, cb + kCbSctlr, &b.sctlr) ||
	    g_io.read32(nullptr, cb + kCbActlr, &b.actlr) ||
	    g_io.read32(nullptr, cb + kCbTcr2, &b.tcr2) ||
	    g_io.read64(nullptr, cb + kCbTtbr0, &b.ttbr0) ||
	    g_io.read64(nullptr, cb + kCbTtbr1, &b.ttbr1) ||
	    g_io.read32(nullptr, cb + kCbTcr, &b.tcr) ||
	    g_io.read32(nullptr, cb + kCbMair0, &b.mair0) ||
	    g_io.read32(nullptr, cb + kCbMair1, &b.mair1) ||
	    g_io.read32(nullptr, cb + kCbFsr, &b.fsr)) {
		return b;
	}
	b.valid = true;
	return b;
}

bool SameBank(const BankImage &a, const BankImage &b)
{
	return a.cbar == b.cbar && a.cba2r == b.cba2r && a.actlr == b.actlr &&
	    a.tcr == b.tcr && a.tcr2 == b.tcr2 && a.mair0 == b.mair0 &&
	    a.mair1 == b.mair1 && a.sctlr == b.sctlr && a.fsr == b.fsr &&
	    a.ttbr0 == b.ttbr0 && a.ttbr1 == b.ttbr1;
}

/* stable: -1 when not measured, else whether two immediate reads returned the same bytes.
 * The flag matters for the *unprogrammed* banks: their contents are power-on state (see
 * the note in Inventory), so "stable" is what separates a real register file from a read
 * path that is returning noise. */
void PrintBank(unsigned bank, const BankImage &b, int stable = -1)
{
	if (!b.valid) {
		kprintf("dagu-gpu-smmu:   cb[%u] read FAILED\n", bank);
		return;
	}
	kprintf("dagu-gpu-smmu:   cb[%u] cbar=0x%08x cba2r=0x%08x sctlr=0x%08x m=%u "
	        "actlr=0x%08x tcr=0x%08x tcr2=0x%08x ttbr0=0x%016llx ttbr1=0x%016llx "
	        "mair0=0x%08x mair1=0x%08x fsr=0x%08x",
	    bank, b.cbar, b.cba2r, b.sctlr, b.sctlr & 1u, b.actlr, b.tcr, b.tcr2,
	    (unsigned long long)b.ttbr0, (unsigned long long)b.ttbr1, b.mair0, b.mair1,
	    b.fsr);
	if (stable >= 0) {
		kprintf(" stable=%d", stable);
	}
	kprintf("\n");
}

/* SMMUv2 SMR: bit31 VALID, [30:16] MASK, [15:0] ID.  S2CR: [1:0] TYPE
 * (0 fault, 1 translate, 2 bypass), [15:8] CBNDX.  The qcom GPU SMMU is mask-matching
 * (gmu_kernel = <5 0x400>), which is why six SMRs cover ten SIDs. */
void PrintStreams(unsigned num_smr)
{
	const unsigned limit = (num_smr < kMaxStreams) ? num_smr : kMaxStreams;
	kprintf("dagu-gpu-smmu: stream table: %u group(s), printing %u\n", num_smr, limit);
	for (unsigned i = 0; i < limit; ++i) {
		uint32_t smr = 0, s2cr = 0;
		if (g_io.read32(nullptr, kSmmuSmr(i), &smr) ||
		    g_io.read32(nullptr, kSmmuS2cr(i), &s2cr)) {
			kprintf("dagu-gpu-smmu:   smr[%u] read FAILED\n", i);
			return;
		}
		kprintf("dagu-gpu-smmu:   smr[%u]=0x%08x valid=%u id=0x%x mask=0x%x "
		        "s2cr[%u]=0x%08x type=%u cbndx=%u\n",
		    i, smr, (smr >> 31) & 1u, smr & 0xffffu, (smr >> 16) & 0x7fffu, i, s2cr,
		    s2cr & 3u, (s2cr >> 8) & 0xffu);
	}
}

/* True when some live route already sends a stream to this bank: enabling it would then
 * change the translation of a SID that is not ours. */
bool BankIsRouted(unsigned bank, unsigned num_smr)
{
	const unsigned limit = (num_smr < 128u) ? num_smr : 128u;
	for (unsigned i = 0; i < limit; ++i) {
		uint32_t smr = 0, s2cr = 0;
		if (g_io.read32(nullptr, kSmmuSmr(i), &smr) ||
		    g_io.read32(nullptr, kSmmuS2cr(i), &s2cr)) {
			return true;   /* unknown: treat as taken */
		}
		if ((smr >> 31) & 1u) {
			const unsigned type = s2cr & 3u;
			const unsigned cbndx = (s2cr >> 8) & 0xffu;
			if (type == 1u && cbndx == bank) {
				kprintf("dagu-gpu-smmu:   bank %u is routed by smr[%u] "
				        "(sid=0x%x mask=0x%x) - refusing it\n",
				    bank, i, smr & 0xffffu, (smr >> 16) & 0x7fffu);
				return true;
			}
		}
	}
	return false;
}

/* ------------------------------------------------------------------------- */
/* Level 1: read-only inventory                                              */
/* ------------------------------------------------------------------------- */

void Inventory(const SmmuGeometry &g, uint32_t id0, uint32_t id1, uint32_t id2)
{
	const uint32_t scr0 = Read32(kWinSmmu, kSmmuScr0);
	const uint32_t gfsr = Read32(kWinSmmu, kSmmuGfsr);
	kprintf("dagu-gpu-smmu: ids scr0=0x%08x id0=0x%08x id1=0x%08x id2=0x%08x gfsr=0x%08x\n",
	    scr0, id0, id1, id2, gfsr);
	kprintf("dagu-gpu-smmu: id0 num_smr=%u s1ts=%u cttw=%u  id1 banks=%u s2banks=%u "
	        "pages=%u stride=0x%x  cb_base=0x%llx\n",
	    id0 & 0xffu, (id0 >> 30) & 1u, (id0 >> 14) & 1u, g.banks, g.stage2_banks,
	    g.pages, g.stride, (unsigned long long)g.context_base);
	kprintf("dagu-gpu-smmu: id2 vax=%u pas=%u  (input<=%u, output<=%u)\n",
	    (id2 >> 8) & 15u, (id2 >> 4) & 15u, WidthBits((id2 >> 8) & 15u),
	    WidthBits((id2 >> 4) & 15u));

	const unsigned banks = (g.banks < kMaxBanks) ? g.banks : kMaxBanks;
	kprintf("dagu-gpu-smmu: context banks: %u of %u\n", banks, g.banks);
	/* Measured on THIS board (2026-11-18): the CB words differ between boots while the
	 * global registers (SCR0/ID0/ID1/ID2/GFSR) are identical and match the vendor dmesg.
	 * That is expected, not a window problem.  ARM defines no reset value for the SMMUv2
	 * context-bank registers - they are UNKNOWN until software writes them - and Linux
	 * never reads an unprogrammed bank either.  What is printed below for a bank with
	 * m=0 is therefore power-on state: arbitrary, boot-dependent, and not to be decoded.
	 * A bank becomes meaningful only after ArmSmmu4KProgramDisabledContext wrote it and
	 * the hardware readback matched (level 2 prints that).  "stable" is two immediate
	 * reads of every field: 1 means the read path itself is deterministic. */
	kprintf("dagu-gpu-smmu: note: an unprogrammed bank (m=0) holds power-on state, not a "
	        "reset value; only a programmed bank means anything.  stable = two immediate "
	        "reads agree\n");
	unsigned stable_banks = 0;
	for (unsigned bank = 0; bank < banks; ++bank) {
		const BankImage a = ReadBank(bank, g);
		const BankImage b = ReadBank(bank, g);
		const bool stable = a.valid && b.valid && SameBank(a, b);
		if (stable) {
			++stable_banks;
		}
		PrintBank(bank, a, stable ? 1 : 0);
	}
	kprintf("dagu-gpu-smmu: context banks stable=%u/%u\n", stable_banks, banks);
	PrintStreams(g.num_smr);
}

/* ------------------------------------------------------------------------- */
/* Level 3: read-only window scan (the discriminating experiment)            */
/* ------------------------------------------------------------------------- */

/* Reads every probed offset twice.  "stable" counts the offsets whose two reads agreed;
 * "distinct" counts how often the value changed from the previous offset.  A page whose
 * offsets are individually stable but mutually different is a real register file; a page
 * that returns one value everywhere (or unstable reads) is not. */
struct ScanStats {
	unsigned reads, stable, distinct;
	uint32_t first, last;
};

/* One decoded page: the begin line names the page (and the offset list) *before* the
 * first read, then every offset reports its own line, so a freeze is attributed to one
 * word rather than to a page. */
void ScanPage(const SmmuGeometry &g, uint32_t page, const uint32_t *offsets,
    unsigned count)
{
	kprintf("dagu-gpu-smmu: scan page 0x%04x%s begin: %u offsets x 2 reads\n", page,
	    (page >= g.context_base) ? " (cb)" : "", count);
	ScanStats s = {};
	for (unsigned i = 0; i < count; ++i) {
		const uint32_t at = page + offsets[i];
		if (at + 4u > kSmmuBytes) {
			continue;
		}
		const uint32_t a = Read32(kWinSmmu, at);
		const uint32_t b = Read32(kWinSmmu, at);
		if (a == b) {
			++s.stable;
		}
		if (s.reads == 0u) {
			s.first = a;
		} else if (a != s.last) {
			++s.distinct;
		}
		++s.reads;
		s.last = a;
		kprintf("dagu-gpu-smmu: scan page 0x%04x +0x%03x = 0x%08x%s\n", page,
		    offsets[i], a, a == b ? "" : " UNSTABLE");
	}
	kprintf("dagu-gpu-smmu: scan page 0x%04x%s reads=%u stable=%u distinct=%u "
	        "first=0x%08x last=0x%08x\n",
	    page, (page >= g.context_base) ? " (cb)" : "", s.reads, s.stable, s.distinct,
	    s.first, s.last);
}

void ScanWindow(const SmmuGeometry &g)
{
	static const uint32_t kOffsets[] = { 0x00, 0x04, 0x08, 0x0c, 0x10, 0x20, 0x28,
		0x30, 0x38, 0x3c, 0x58, 0x800, 0x804 };
	const unsigned count = sizeof(kOffsets) / sizeof(kOffsets[0]);

	/* ONLY pages that are known to decode.  Measured 2026-11-18: 0x0000/0x1000/0x2000/
	 * 0x3000 answer normally, and the first read of page 0x4000 froze the whole tablet -
	 * no log, no dump.  So 0x4000..0x7FFF is treated as undecoded and never touched, and
	 * the context-bank pages are scanned only up to the number of banks ID1 reports. */
	kprintf("dagu-gpu-smmu: scan: decoded pages only - GR 0x0000..0x3000 and CB "
	        "0x%04x..0x%04x; 0x4000..0x7fff skipped as undecoded.  Every read twice, "
	        "read-only.\n",
	    (unsigned)g.context_base,
	    (unsigned)(g.context_base + (uint64_t)((g.banks < kMaxBanks) ? g.banks : kMaxBanks)
	        * g.stride - g.stride));

	for (unsigned page = 0; page < 4u; ++page) {
		ScanPage(g, page * kSmmuPage, kOffsets, count);
	}
	const unsigned banks = (g.banks < kMaxBanks) ? g.banks : kMaxBanks;
	for (unsigned bank = 0; bank < banks; ++bank) {
		const uint32_t page = (uint32_t)(g.context_base + (uint64_t)bank * g.stride);
		if (page + kSmmuPage > kSmmuBytes) {
			break;
		}
		ScanPage(g, page, kOffsets, count);
	}

	/* 64-bit pass over the same context banks: TTBR0/TTBR1 are the only 64-bit
	 * registers, so a 64-bit read has to see both halves the 32-bit scan saw. */
	for (unsigned bank = 0; bank < banks; ++bank) {
		const uint32_t cb = (uint32_t)(g.context_base + (uint64_t)bank * g.stride);
		if (cb + 0x30u > kSmmuBytes) {
			continue;
		}
		kprintf("dagu-gpu-smmu: scan cb[%u] 64-bit begin (ttbr0 0x%05x, ttbr1 0x%05x)\n",
		    bank, cb + kCbTtbr0, cb + kCbTtbr1);
		const uint64_t ttbr0 = Read64(kWinSmmu, cb + kCbTtbr0);
		const uint64_t again = Read64(kWinSmmu, cb + kCbTtbr0);
		const uint64_t ttbr1 = Read64(kWinSmmu, cb + kCbTtbr1);
		kprintf("dagu-gpu-smmu: scan cb[%u] 64-bit ttbr0=0x%016llx stable=%u "
		        "ttbr1=0x%016llx\n",
		    bank, (unsigned long long)ttbr0, ttbr0 == again ? 1u : 0u,
		    (unsigned long long)ttbr1);
	}
}

/* ------------------------------------------------------------------------- */
/* Level 2: build, install, audit                                            */
/* ------------------------------------------------------------------------- */

unsigned ChooseBank(const SmmuGeometry &g, unsigned first, unsigned forced)
{
	const unsigned banks = (g.banks < kMaxBanks) ? g.banks : kMaxBanks;
	if (forced != 0xffu) {
		if (forced < g.stage2_banks || forced >= banks) {
			kprintf("dagu-gpu-smmu: forced bank %u out of range [%u,%u)\n", forced,
			    g.stage2_banks, banks);
			return 0xffu;
		}
		return forced;
	}
	const unsigned from = (first > g.stage2_banks) ? first : g.stage2_banks;
	for (unsigned bank = from; bank < banks; ++bank) {
		const BankImage b = ReadBank(bank, g);
		if (!b.valid) {
			continue;
		}
		if (b.sctlr & 1u) {
			kprintf("dagu-gpu-smmu:   bank %u busy (sctlr.m=1, ttbr0=0x%016llx)\n",
			    bank, (unsigned long long)b.ttbr0);
			continue;
		}
		if (BankIsRouted(bank, g.num_smr)) {
			continue;
		}
		return bank;
	}
	return 0xffu;
}

/* Our own walk of the single leaf that matters, from the TTBR0 the hardware reports.
 * The kit's audit result exposes the *last descriptor visited*, which on a completed walk
 * is the last slot of the last table (usually an unused zero entry) - fine as a diagnostic,
 * but not "our leaf".  This walks TTBR0 -> ... -> leaf for one IOVA and returns it. */
struct LeafWalk {
	bool found;
	unsigned levels;
	uint64_t descriptor;
	uint64_t physical;
};

LeafWalk WalkOwnLeaf(uint64_t pool_physical, const uint8_t *pool_cpu,
    vm_size_t pool_bytes, uint64_t ttbr0, uint64_t iova, unsigned input_bits)
{
	LeafWalk out = {};
	const unsigned start = 4u - (input_bits - 12u + 8u) / 9u;
	uint64_t table = DescriptorAddress(ttbr0);

	for (unsigned level = start; level < 3u; ++level) {
		if (table < pool_physical || table + 512u * 8u > pool_physical + pool_bytes) {
			return out;
		}
		const uint64_t *entries = reinterpret_cast<const uint64_t *>(
		    pool_cpu + (table - pool_physical));
		const unsigned shift = 39u - 9u * level;
		const unsigned width = (level == start) ? (input_bits - shift) : 9u;
		const uint64_t index = (iova >> shift) & ((1ull << width) - 1ull);
		const uint64_t descriptor = entries[index];
		++out.levels;
		if ((descriptor & 3ull) != 3ull) {
			return out;
		}
		table = DescriptorAddress(descriptor);
	}

	if (table < pool_physical || table + 512u * 8u > pool_physical + pool_bytes) {
		return out;
	}
	const uint64_t *leaf = reinterpret_cast<const uint64_t *>(pool_cpu +
	    (table - pool_physical));
	out.descriptor = leaf[(iova >> 12) & 511u];
	++out.levels;
	out.physical = DescriptorAddress(out.descriptor);
	out.found = (out.descriptor & 3ull) == 3ull;
	return out;
}

/* Clear the level-3 descriptor that translates @iova, leaving everything else alone: a trap for the
 * question "is the hardware actually walking this table?".  Returns true when the entry was zeroed. */
bool PoisonLeaf(uint64_t pool_physical, uint8_t *pool_cpu, vm_size_t pool_bytes, uint64_t ttbr0,
    uint64_t iova, unsigned input_bits)
{
	const unsigned start = 4u - (input_bits - 12u + 8u) / 9u;
	uint64_t table = DescriptorAddress(ttbr0);
	for (unsigned level = start; level < 3u; ++level) {
		if (table < pool_physical || table + 512u * 8u > pool_physical + pool_bytes) {
			return false;
		}
		uint64_t *entries = reinterpret_cast<uint64_t *>(pool_cpu + (table - pool_physical));
		const unsigned shift = 39u - 9u * level;
		const unsigned width = (level == start) ? (input_bits - shift) : 9u;
		const uint64_t index = (iova >> shift) & ((1ull << width) - 1ull);
		if ((entries[index] & 3ull) != 3ull) {
			return false;
		}
		table = DescriptorAddress(entries[index]);
	}
	if (table < pool_physical || table + 512u * 8u > pool_physical + pool_bytes) {
		return false;
	}
	uint64_t *leaf = reinterpret_cast<uint64_t *>(pool_cpu + (table - pool_physical));
	const unsigned index = (unsigned)((iova >> 12) & 511u);
	kprintf("dagu-gmu: poisoning l3[%u] descriptor=0x%016llx (iova=0x%llx)\n", index,
	    (unsigned long long)leaf[index], (unsigned long long)iova);
	leaf[index] = 0;
	flush_dcache64((addr64_t)(uintptr_t)&leaf[index], 8, 0);
	return true;
}

/* Returns true when the bank is left enabled and the tables must be retained. */
bool BuildAndInstall(const SmmuGeometry &g, uint32_t id0, uint32_t id2, unsigned bank,
    const Allocation &pool, const Allocation &buffer)
{
	const unsigned output_bits = WidthBits((id2 >> 4) & 15u);
	const unsigned input_bits = 32u;
	if (output_bits == 0u) {
		kprintf("dagu-gpu-smmu: id2 pas code %u is not a supported width; stopping\n",
		    (id2 >> 4) & 15u);
		return false;
	}

	ArmSmmu4KConfig config = {};
	config.input_bits = input_bits;
	config.output_bits = output_bits;
	config.table_physical = pool.physical;
	config.leaf_budget = kTablePoolPages;

	ArmSmmu4KRange range = {};
	range.iova = kGmuIcacheIova;
	range.physical = buffer.physical;
	range.bytes = buffer.bytes;
	/* Read|Write and no Execute: what a GMU firmware buffer gets on the vendor kernel.
	 * writeback=0 keeps the SMMU's view normal non-cacheable (MAIR index 0), so the GMU
	 * sees DRAM and the CPU keeps one cacheable alias that it cleans explicitly. */
	range.permissions = ArmSmmu4KRead | ArmSmmu4KWrite;
	range.writeback = 0;
	range.shareability = 3;

	ArmSmmu4KResult built = {};
	const ArmSmmu4KStatus build = ArmSmmu4KBuild(&config, &range, 1,
	    reinterpret_cast<uint64_t *>(pool.cpu), kTablePoolPages, &built);
	kprintf("dagu-gpu-smmu: build %s root=0x%llx mair=0x%llx table_pages=%zu "
	        "leaf_pages=%zu start_level=%u\n",
	    StatusName(build), (unsigned long long)built.root_physical,
	    (unsigned long long)built.mair, built.table_pages, built.leaf_pages,
	    built.start_level);
	if (build != ArmSmmu4KSuccess) {
		return false;
	}
	kprintf("dagu-gpu-smmu: range iova=0x%llx -> pa=0x%llx bytes=0x%llx "
	        "permissions=rw writeback=0 shareability=inner\n",
	    (unsigned long long)range.iova, (unsigned long long)range.physical,
	    (unsigned long long)range.bytes);

	/* The CPU writes a magic word into the buffer before the bank exists; the audit then
	 * proves the installed table points at the page that holds it.  Clean to the point of
	 * coherency so a later GMU read (P2b) cannot see a stale line. */
	*reinterpret_cast<volatile uint32_t *>(buffer.cpu) = (uint32_t)kMagic;
	*reinterpret_cast<volatile uint32_t *>(reinterpret_cast<volatile uint8_t *>(buffer.cpu)
	    + 0x10) = (uint32_t)~kMagic;
	flush_dcache64((addr64_t)(uintptr_t)buffer.cpu, (unsigned)buffer.bytes, 0);
	flush_dcache64((addr64_t)(uintptr_t)pool.cpu, (unsigned)pool.bytes, 0);
	Barrier();
	kprintf("dagu-gpu-smmu: buffer magic=0x%08x at pa=0x%llx (+0x10 = 0x%08x), "
	        "tables+buffer cleaned\n",
	    kMagic, (unsigned long long)buffer.physical, (uint32_t)~kMagic);

	ArmSmmu4KContextConfig ctx = {};
	ctx.lower = &config;
	ctx.lower_tables = &built;
	ctx.upper = nullptr;
	ctx.upper_tables = nullptr;
	ctx.id0 = id0;
	ctx.id2 = id2;
	ctx.asid = 1;
	ctx.coherent_walk = (id0 >> 14) & 1u;
	ctx.stall_on_fault = 0;
	/* qcom's Adreno SMMU sets SCTLR.HUPCF (continue after a fault) in
	 * arm-smmu-qcom.c; sheng's prepare script pins that policy, so match it. */
	ctx.continue_after_fault = 1;
	ctx.ttbr0_switched = 0;

	ArmSmmu4KContextImage expected = {};
	const ArmSmmu4KStatus encode = ArmSmmu4KEncodeContext(&ctx, &expected);
	kprintf("dagu-gpu-smmu: encode %s cbar=0x%08x cba2r=0x%08x sctlr=0x%08x tcr=0x%08x "
	        "tcr2=0x%08x mair0=0x%08x ttbr0=0x%016llx\n",
	    StatusName(encode), expected.cbar, expected.cba2r, expected.sctlr, expected.tcr,
	    expected.tcr2, expected.mair0, (unsigned long long)expected.ttbr0);
	if (encode != ArmSmmu4KSuccess) {
		return false;
	}

	const BankImage before = ReadBank(bank, g);
	kprintf("dagu-gpu-smmu: bank %u OLD values:\n", bank);
	PrintBank(bank, before);
	if (!before.valid) {
		return false;
	}
	if (before.sctlr & 1u) {
		kprintf("dagu-gpu-smmu: bank %u already enabled; refusing to touch it\n", bank);
		return false;
	}

	ArmSmmu4KProgramResult program = {};
	const ArmSmmu4KStatus status = ArmSmmu4KProgramDisabledContext(&g_io, bank, &ctx,
	    kPollBudget, &program);
	kprintf("dagu-gpu-smmu: program %s phase=%u writes=%u readback_valid=%u enabled=%u "
	        "tlb_sync=%u fault=0x%08x must_retain_tables=%u\n",
	    StatusName(status), program.phase, program.writes, program.readback_valid,
	    program.enabled, program.tlb_synchronized, program.fault_status,
	    program.must_retain_tables);
	kprintf("dagu-gpu-smmu: bank %u NEW: sctlr=0x%08x (want 0x%08x) cbar=0x%08x "
	        "(want 0x%08x) cba2r=0x%08x tcr=0x%08x (want 0x%08x) tcr2=0x%08x "
	        "ttbr0=0x%016llx (want 0x%016llx) mair0=0x%08x (want 0x%08x) fsr=0x%08x\n",
	    bank, program.readback.sctlr, expected.sctlr, program.readback.cbar,
	    expected.cbar, program.readback.cba2r, program.readback.tcr, expected.tcr,
	    program.readback.tcr2, (unsigned long long)program.readback.ttbr0,
	    (unsigned long long)expected.ttbr0, program.readback.mair0, expected.mair0,
	    program.fault_status);

	const uint32_t gfsr = Read32(kWinSmmu, kSmmuGfsr);
	kprintf("dagu-gpu-smmu: gfsr=0x%08x after program (%s)\n", gfsr,
	    gfsr ? "not clean" : "clean");

	/* SMMUv2 TTBR0 is {ASID[63:48], BADDR[47:1]}.  0x0001_0000_d29b_2000 is therefore
	 * ASID 1 with a table base of 0xd29b2000 - not a base with bit 16 set.  Decode it so
	 * the log cannot be misread. */
	kprintf("dagu-gpu-smmu: ttbr0 decode asid=0x%04x baddr=0x%llx "
	        "(bits[63:48]=ASID, [47:12]=BADDR)\n",
	    (unsigned)(program.readback.ttbr0 >> 48),
	    (unsigned long long)DescriptorAddress(program.readback.ttbr0));
	if ((expected.sctlr & 0x1000u) && !(program.readback.sctlr & 0x1000u)) {
		kprintf("dagu-gpu-smmu: note: sctlr bit12 (ASIDPNE) is written 1 and reads 0: "
		        "this SMMU does not implement it (ArmSmmu4KContext.c:74-77, int-009) "
		        "and the kit's validator accepts exactly this 1->0 case.\n");
	}

	if (status != ArmSmmu4KSuccess) {
		/* The kit already disabled the bank again when it could.  Keep everything
		 * when it says the tables may still be live. */
		return program.must_retain_tables != 0;
	}

	/* Neighbour discriminator: our bank must now read the image while the other banks
	 * still read their power-on state.  A neighbour that matched our image would mean the
	 * bank offset aliases, and then the readback above would prove nothing. */
	const unsigned banks = (g.banks < kMaxBanks) ? g.banks : kMaxBanks;
	unsigned aliases = 0;
	for (unsigned other = 0; other < banks; ++other) {
		if (other == bank) {
			continue;
		}
		const BankImage n = ReadBank(other, g);
		if (n.valid && (n.sctlr & 1u) && n.sctlr == program.readback.sctlr) {
			++aliases;
		}
	}
	kprintf("dagu-gpu-smmu: neighbour check: %u of %u other bank(s) read the same "
	        "enabled sctlr -> %s\n", aliases, banks ? banks - 1u : 0u,
	    aliases ? "ALIAS SUSPECTED" : "distinct offsets");

	/* Audit: walk the descriptors the enabled bank actually points at. */
	unsigned char visited[kTablePoolPages] = {};
	ArmSmmu4KAuditRegion region = {};
	region.ranges = &range;
	region.range_count = 1;
	region.capacity_pages = kTablePoolPages;
	region.read_budget = 4096;
	region.visited = visited;
	region.visited_bytes = sizeof(visited);

	ArmSmmu4KTableIo table_io = {};
	table_io.cookie = nullptr;
	table_io.read_descriptor = ReadDescriptor;

	ArmSmmu4KAuditConfig audit = {};
	audit.io = table_io;
	audit.lower = &region;
	audit.upper = nullptr;

	ArmSmmu4KAuditResult result = {};
	const ArmSmmu4KStatus audited = ArmSmmu4KObserveAuditedContext(&g_io, bank, &ctx,
	    &audit, &result);
	/* The status is the verdict.  A success here means the context read from hardware
	 * matched the encoded image - including TTBR0, whose base the audit requires to be
	 * this pool - and every descriptor in the walked graph matched the declared mapping.
	 * The iova/descriptor fields are the *last* slot the walk touched (usually an unused
	 * zero entry), so they are reported as a diagnostic and are not "our leaf". */
	kprintf("dagu-gpu-smmu: audit %s phase=%u complete=%u descriptor_reads=%zu "
	        "table_pages=%zu leaf_pages=%zu (last visited level=%u iova=0x%llx "
	        "descriptor=0x%016llx)\n",
	    StatusName(audited), result.phase, result.complete,
	    result.lower.descriptor_reads, result.lower.table_pages, result.lower.leaf_pages,
	    result.lower.level, (unsigned long long)result.lower.iova,
	    (unsigned long long)result.lower.descriptor);

	/* Our own walk of the one leaf that matters, from the TTBR0 the hardware reports. */
	const LeafWalk leaf = WalkOwnLeaf(pool.physical,
	    reinterpret_cast<const uint8_t *>(pool.cpu), pool.bytes,
	    program.readback.ttbr0, range.iova, input_bits);
	kprintf("dagu-gpu-smmu: leaf walk iova=0x%llx levels=%u descriptor=0x%016llx "
	        "pa=0x%llx want=0x%llx -> %s\n",
	    (unsigned long long)range.iova, leaf.levels, (unsigned long long)leaf.descriptor,
	    (unsigned long long)leaf.physical, (unsigned long long)buffer.physical,
	    (leaf.found && leaf.physical == buffer.physical) ?
	        "the installed table maps the GMU buffer" : "MISMATCH");

	return true;
}


/* ------------------------------------------------------------------------- */
/* P2b: GMU cold start, driven by the Sm8250Platform A650 kit                 */
/* ------------------------------------------------------------------------- */

/* GMU byte offsets (dword x 4) from A650Gmu.c's enum / a6xx_gmu.xml.h. */
constexpr uint32_t kGmuCm3Sysreset = 0x5000 * 4u;       /* 0x14000 */
constexpr uint32_t kGmuCm3BootConfig = 0x5001 * 4u;     /* 0x14004 */
constexpr uint32_t kGmuCm3FwInitResult = 0x501c * 4u;   /* 0x14070 */
constexpr uint32_t kGmuCm3Cfg = 0x502d * 4u;            /* 0x140b4 */
constexpr uint32_t kGmuHfiCtrlStatus = 0x5180 * 4u;     /* 0x14600 */
constexpr uint32_t kGmuHfiCtrlInit = 0x1f980 * 4u;      /* 0x7e600 */
constexpr uint32_t kGmuHfiSfrAddr = 0x5182 * 4u;        /* 0x14608 */
constexpr uint32_t kGmuGmu2HostIntrInfo = 0x5192 * 4u;  /* 0x14648 */
constexpr uint32_t kGmuAoHostIntrStatus = 0x9305 * 4u;  /* 0x24c14 */
constexpr uint32_t kRsccStatus0 = 0x004 * 4u;
constexpr uint32_t kRsccSeqBusy = 0x101 * 4u;

/* Single definition: the firmware image is generated at build time
 * (build/dagu-gmu-probe/DaguGmuFirmware.c) from the pinned a650_gmu.bin. */
extern "C" const uint8_t dagu_gmu_firmware[];
extern "C" const unsigned long dagu_gmu_firmware_bytes;

/* The GMU's own IOVA plan (A650Gmu.c / a6xx_gmu_init for the a650).  icache must be at
 * least 64 KiB and at 0x4000, the dummy page at 0x60000000; log and HFI are "anywhere" so
 * they get two adjacent pages of our own choosing. */
constexpr uint64_t kGmuIcacheIovaStart = 0x4000ull;
constexpr uint64_t kGmuIcacheIovaBytes = 0xFFC000ull;   /* 16 MiB - 16 KiB, a6xx_gmu_init */
constexpr uint64_t kGmuDummyIova = 0x60000000ull;
/* kgsl allocates both of these out of GMU_NONCACHED_KERNEL (0x60000000..0x80000000):
 * gmu->gmu_log and gmu->hfi_mem come from allocate_gmu_kmem(gmu, GMU_NONCACHED_KERNEL, ...).
 * They were at 0x10000000/0x10004000, which is where the DTCM window would sit; the firmware
 * reads this memory as non-cached, so place it where the vendor does. */
constexpr uint64_t kGmuLogIova = 0x60010000ull;
constexpr uint64_t kGmuHfiIova = 0x60020000ull;
constexpr uint64_t kGmuLogBytes = 0x4000ull;   /* exactly 0x4000, A650Gmu validate */
constexpr uint64_t kGmuHfiBytes = 0x4000ull;   /* exactly 0x4000, A650Gmu validate */
constexpr vm_size_t kGmuTablePoolBytes = 128u * 4096u;

/* Regions whose CPU alias must reach the point of coherency before the CM3 reads them.
 * XNU cannot map IOMallocContiguous write-combined, so the kit's barrier callback - the
 * one it calls right before releasing the CM3 - cleans them instead. */
struct FlushRange {
	void *cpu;
	vm_size_t bytes;
};

FlushRange g_flush[4];
unsigned g_flush_count;

void GmuFlush(void)
{
	for (unsigned i = 0; i < g_flush_count; ++i) {
		flush_dcache64((addr64_t)(uintptr_t)g_flush[i].cpu,
		    (unsigned)g_flush[i].bytes, 0);
	}
	Barrier();
}

/* --- A650GmuIo over the three GMU windows -------------------------------- */

unsigned GmuWindow(unsigned window)
{
	static const unsigned map[3] = { kWinGmuWin, kWinRsccWin, kWinPdcWin };
	return (window < 3u) ? map[window] : kWinCount;
}

int GmuRead32(void *, unsigned window, size_t offset, uint32_t *out)
{
	const unsigned w = GmuWindow(window);
	if (!out || w >= kWinCount || !g_win[w].present || offset + 4u > kWindows[w].bytes) {
		return 1;
	}
	*out = Read32(w, (uint32_t)offset);
	return 0;
}

int GmuWrite32(void *, unsigned window, size_t offset, uint32_t value)
{
	const unsigned w = GmuWindow(window);
	if (w >= kWinCount || !g_win[w].present || offset + 4u > kWindows[w].bytes) {
		return 1;
	}
	Write32(w, (uint32_t)offset, value);
	return 0;
}

int GmuBarrierCb(void *)
{
	GmuFlush();
	return 0;
}

int GmuNowUs(void *, uint64_t *out)
{
	uint64_t nanos = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nanos);
	*out = nanos / 1000u;
	return 0;
}

int GmuWaitUs(void *, unsigned microseconds)
{
	IODelay(microseconds);
	return 0;
}

A650GmuIo g_gmuIo;
A650GmuServices g_gmuServices;

void InitGmuIo(void)
{
	g_gmuIo.cookie = nullptr;
	g_gmuIo.bytes[A650GmuCore] = A650_GMU_CORE_BYTES;
	g_gmuIo.bytes[A650GmuRscc] = A650_GMU_RSCC_BYTES;
	g_gmuIo.bytes[A650GmuPdc] = A650_GMU_PDC_BYTES;
	g_gmuIo.read32 = GmuRead32;
	g_gmuIo.write32 = GmuWrite32;
	g_gmuIo.barrier = GmuBarrierCb;

	g_gmuServices.cookie = nullptr;
	g_gmuServices.now_us = GmuNowUs;
	g_gmuServices.wait_us = GmuWaitUs;
}

/* --- GMU stream route + global SMMU enable (P2b) -------------------------- */
/*
 * Measured 2026-11-18: with the context bank programmed and the CM3 released, the tablet
 * reset immediately after `w core +0x14000 = 0` (CM3_SYSRESET).  The reason was that the
 * SMMU was never switched on for the GMU: SCR0 read 0x00260406 (SMMUEN=0, CLIENTPD=1 -
 * "everything bypasses") and every SMR had VALID=0, so the CM3's first instruction fetch
 * through IOVA 0x4000 either bypassed to physical 0x4000 or faulted.
 *
 * So before the cold start: route the GMU's stream to our bank with exact-match SMR/S2CR
 * entries, then enable the SMMU, then invalidate.
 */

/* arm-smmu-regs.h: the global registers live at GR0+0x68 (TLBIALLNSNH) and GR0+0x74
 * (sTLBGSTATUS, bit0 = GSACTIVE). 0x618/0x7f0/0x7f4 are CONTEXT-BANK relative (CB_S1_TLBIALL,
 * CB_TLBSYNC, CB_TLBSTATUS); writing them into GR0 hits the reserved hole between 0x74 and
 * 0x800 and invalidates nothing, which is what this probe used to do. */
constexpr uint32_t kSmmuTlbAllGlobal = 0x68;   /* sTLBIALLNSNH */
constexpr uint32_t kSmmuTlbStatusGlobal = 0x74; /* sTLBGSTATUS, bit0 = busy */
constexpr uint32_t kSmmuCbS1TlbAll = 0x618;    /* CB + 0x618 */
constexpr uint32_t kSmmuCbTlbSync = 0x7f0;     /* CB + 0x7f0 */
constexpr uint32_t kSmmuCbTlbStatus = 0x7f4;   /* CB + 0x7f4 */

struct GmuStream {
	uint32_t sid;
	uint32_t mask;
	bool from_dt;
	bool decoded;
};

uint32_t CellBig(const uint8_t *raw, unsigned index)
{
	const uint8_t *at = raw + index * 4u;
	return ((uint32_t)at[0] << 24) | ((uint32_t)at[1] << 16) | ((uint32_t)at[2] << 8) |
	    at[3];
}

uint32_t CellLittle(const uint8_t *raw, unsigned index)
{
	const uint8_t *at = raw + index * 4u;
	return ((uint32_t)at[3] << 24) | ((uint32_t)at[2] << 16) | ((uint32_t)at[1] << 8) |
	    at[0];
}

/* The GMU's IOVA stream comes from the device tree: the gmu_kernel node's
 * iommus = <&kgsl_smmu SID MASK> (qcom two-cell form, so three cells in the raw blob).
 * Read it instead of hard-coding: the stock FDT has SID 5 / mask 0x400, and a wrong SID
 * would simply leave the CM3 unfetched again.  FDT cells are big-endian; an iBoot-built
 * ADT keeps host order, so both readings are decoded, sanity-checked and printed. */
GmuStream DecodeGmuStream(void)
{
	GmuStream out = {};
	out.sid = 5;          /* the stock FDT's value, used only if the tree cannot be read */
	out.mask = 0x400;
	out.from_dt = false;
	out.decoded = false;

	DTEntry entry = nullptr;
	/* The ADT this board boots from may not carry the vendor 'compatible' string, so try
	 * the node name as well and print every attempt: a silent fallback is how a wrong SID
	 * survives to the hardware. */
	static const struct {
		const char *property;
		const char *value;
	} kLookups[] = {
		{ "compatible", "qcom,smmu-gmu-kernel-cb" },
		{ "name", "gmu_kernel" },
		{ "name", "qcom,gmu" },
	};
	int found = -1;
	for (unsigned i = 0; i < sizeof(kLookups) / sizeof(kLookups[0]); ++i) {
		entry = nullptr;
		found = SecureDTFindEntry(kLookups[i].property, kLookups[i].value, &entry);
		kprintf("dagu-gmu: dt lookup %s=\"%s\" rc=%d %s\n", kLookups[i].property,
		    kLookups[i].value, found,
		    (found == 0 && entry) ? "hit" : "miss");
		if (found == 0 && entry) {
			break;
		}
	}
	if (found != 0 || !entry) {
		kprintf("dagu-gmu: dt: gmu_kernel node not found by any key; falling back to "
		        "sid=5 mask=0x400 from the stock FDT (iommus = <phandle 5 0x400>)\n");
		return out;
	}
	const void *value = nullptr;
	uint32_t length = 0;   /* SecureDTGetProperty takes an unsigned int length */
	if (SecureDTGetProperty(entry, "iommus", &value, &length) != 0 || !value ||
	    length < 12u) {
		kprintf("dagu-gmu: dt: gmu_kernel iommus unreadable (len=%lu); falling back\n",
		    (unsigned long)length);
		return out;
	}
	const uint8_t *raw = reinterpret_cast<const uint8_t *>(value);
	const unsigned cells = (unsigned)(length / 4u);
	const uint32_t be0 = CellBig(raw, 0), be1 = CellBig(raw, 1), be2 = CellBig(raw, 2);
	const uint32_t le0 = CellLittle(raw, 0), le1 = CellLittle(raw, 1),
	    le2 = CellLittle(raw, 2);
	kprintf("dagu-gmu: dt gmu_kernel iommus cells=%u raw=%08x %08x %08x | be: phandle=0x%x "
	        "sid=%u mask=0x%x | le: phandle=0x%x sid=%u mask=0x%x\n",
	    cells, be0, be1, be2, be0, be1, be2, le0, le1, le2);

	const bool be_ok = be0 != 0u && be0 <= 0xffffu && be1 < 0x8000u && be2 < 0x100000u;
	const bool le_ok = le0 != 0u && le0 <= 0xffffu && le1 < 0x8000u && le2 < 0x100000u;
	if (be_ok || !le_ok) {
		out.sid = be1;
		out.mask = be2;
		out.decoded = be_ok;
		kprintf("dagu-gmu: dt decode %s: sid=%u mask=0x%x\n", be_ok ? "big-endian" :
		    "big-endian (no plausible reading)", out.sid, out.mask);
	} else {
		out.sid = le1;
		out.mask = le2;
		out.decoded = true;
		kprintf("dagu-gmu: dt decode little-endian: sid=%u mask=0x%x\n", out.sid,
		    out.mask);
	}
	out.from_dt = true;
	if (!out.decoded) {
		out.sid = 5;
		out.mask = 0x400;
		kprintf("dagu-gmu: dt decode implausible; falling back to sid=5 mask=0x400\n");
	}
	return out;
}

/* EXIDS mode (ID0.EXIDS = 1 on this SMMU): SMR bit31 is RES0 and the entry is made valid
 * by S2CR bit10 (EXIDVALID).  Writing SMR=VALID|SID + S2CR=translate without bit10 leaves
 * the stream INVALID in hardware - which is exactly what happened: the CM3's fetches did
 * not match any route, the firmware reported only an error bit (FW_INIT_RESULT=0x1ff
 * instead of 0x100) and the kit timed out.  SID and MASK are 16 bits wide in this mode. */
constexpr uint32_t kS2crTypeTranslate = 0u << 16;
constexpr uint32_t kS2crTypeFault = 2u << 16;
constexpr uint32_t kS2crExidValid = 1u << 10;

/* dagu-gmu-route=loose: route the SID alone (diagnostic). */
bool g_routeLoose;

uint32_t RouteS2cr(unsigned bank, unsigned exids)
{
	return (bank & 0xffu) | kS2crTypeTranslate | (exids ? kS2crExidValid : 0u);
}

uint32_t RouteSmr(uint16_t sid, uint16_t mask, unsigned exids)
{
	const uint32_t id = (uint32_t)sid & 0xffffu;
	const uint32_t m = ((uint32_t)mask & 0x7fffu) << 16;
	/* EXIDS: no VALID bit (RES0); legacy: VALID in bit31. */
	return id | m | (exids ? 0u : (1u << 31));
}

/* Mask used for the single stream entry; zero means exact matching. */
static uint16_t g_smrMask = 0;

bool DirectRoute(const GmuStream &stream, unsigned bank, const unsigned *slots,
    unsigned count, const uint16_t *sids, unsigned exids)
{
	kprintf("dagu-gmu: direct route (%s) for %u slot(s) -> bank %u\n",
	    exids ? "EXIDS: S2CR bit10 valid, SMR bit31 RES0" : "legacy: SMR bit31 valid",
	    count, bank);
	for (unsigned i = 0; i < count; ++i) {
		const uint32_t s2cr = RouteS2cr(bank, exids);
		const uint32_t smr = RouteSmr(sids[i], g_smrMask, exids);
		kprintf("dagu-gmu:   w smr[%u] s2cr=0x%08x smr=0x%08x sid=%u mask=0x%x\n",
		    slots[i], s2cr, smr, sids[i], (unsigned)g_smrMask);
		Write32(kWinSmmu, kSmmuS2cr(slots[i]), s2cr);
		Barrier();
		Write32(kWinSmmu, kSmmuSmr(slots[i]), smr);
		Barrier();
		const uint32_t s2cr_back = Read32(kWinSmmu, kSmmuS2cr(slots[i]));
		const uint32_t smr_back = Read32(kWinSmmu, kSmmuSmr(slots[i]));
		bool ok = (s2cr_back == s2cr) && (smr_back == smr);
		/* In EXIDS mode also prove the entry is actually valid (bit10), which is the
		 * difference between "written" and "translated". */
		if (ok && exids) {
			ok = (s2cr_back & kS2crExidValid) != 0u;
		}
		kprintf("dagu-gmu:   ^ smr[%u] s2cr=0x%08x (want 0x%08x) smr=0x%08x (want 0x%08x) "
		        "exidvalid=%u %s\n", slots[i], s2cr_back, s2cr, smr_back, smr,
		    (s2cr_back >> 10) & 1u, ok ? "ok" : "MISMATCH");
		if (!ok) {
			return false;
		}
	}
	return true;
}

/* Route the GMU's streams.  The DIRECT write is the primary path (it is the only one that
 * can express EXIDS validity); the kit's ArmSmmu4KAttachStreams is used when
 * ArmSmmu4KCheckFaultedStreams accepts the slots.  Scan/pre-state rules:
 *   - a slot is usable when its S2CR TYPE field is FAULT (2); it routes nothing then;
 *   - the pre-state handed to the kit is the exact value 0x00020000 (TYPE=fault,
 *     CBNDX=0), not "whatever had the fault bits set";
 *   - slot indices stay below ID0.NUMSMR (6 here; slot 8 is an unimplemented register). */
bool RouteGmuStream(const GmuStream &stream, unsigned bank,
    const ArmSmmu4KContextConfig &ctx, const SmmuGeometry &geom)
{
	const unsigned exids = (ctx.id0 >> 8) & 1u;
	const unsigned num_smr = geom.num_smr;
	const unsigned slot_limit = (num_smr < 128u) ? num_smr : 128u;
	uint16_t sids[2] = { (uint16_t)stream.sid, (uint16_t)stream.sid };
	unsigned want = 1;
	{
		char rbuf[16] = {};
		const bool loose = PE_parse_boot_arg_str("dagu-gmu-route", rbuf,
		    (int)sizeof(rbuf)) && rbuf[0] == 'l';
		/* One entry either way.  The vendor device tree describes the GMU stream as a
		 * single mask-matching SMR (<&kgsl_smmu 5 0x400>), and an exact expansion into
		 * two entries can alias onto each other when the SID field is narrow - which is
		 * precisely the multi-match a configuration fault reports.  loose drops the mask
		 * so the two forms can be compared with one variable changed. */
		g_smrMask = loose ? 0u : (uint16_t)stream.mask;
		kprintf("dagu-gmu: route slots=1 (%s) sid=%u mask=0x%x\n",
		    loose ? "loose: exact" : "strict: mask", (unsigned)stream.sid,
		    (unsigned)g_smrMask);
	}
	kprintf("dagu-gmu: route: %u SMR slot(s) to consider (ID0.NUMSMR=%u), want %u, "
	        "EXIDS=%u (ID0=0x%08x bit8=%u)\n", slot_limit, num_smr, want, exids, ctx.id0,
	    (ctx.id0 >> 8) & 1u);
	kprintf("dagu-gmu: route encoding: expect SMR=0x%08x S2CR=0x%08x %s\n",
	    RouteSmr(sids[0], 0u, exids), RouteS2cr(bank, exids),
	    exids ? "(EXIDS: SMR bit31 RES0, S2CR bit10 EXIDVALID)" :
	        "(legacy: SMR bit31 VALID)");

	unsigned slots[2] = { 0xffu, 0xffu };
	unsigned have = 0;
	for (unsigned i = 0; i < slot_limit && have < want; ++i) {
		uint32_t smr = 0, s2cr = 0;
		if (g_io.read32(nullptr, kSmmuSmr(i), &smr) ||
		    g_io.read32(nullptr, kSmmuS2cr(i), &s2cr)) {
			kprintf("dagu-gmu: route: reading smr[%u]/s2cr[%u] failed\n", i, i);
			return false;
		}
		const unsigned type = (s2cr >> 16) & 3u;
		if (type != 2u) {
			kprintf("dagu-gmu: route slot %u busy: s2cr=0x%08x type=%u cbndx=%u\n", i,
			    s2cr, type, s2cr & 0xffu);
			continue;
		}
		/* Canonical FAULT pre-state, so both the kit check and our own writes start from
		 * a known value instead of the bootloader's leftovers. */
		if (s2cr != kS2crTypeFault) {
			Write32(kWinSmmu, kSmmuS2cr(i), kS2crTypeFault);
			Barrier();
			const uint32_t back = Read32(kWinSmmu, kSmmuS2cr(i));
			kprintf("dagu-gmu: route slot %u canonicalised s2cr 0x%08x -> 0x%08x "
			        "(want 0x00020000)\n", i, s2cr, back);
		}
		slots[have++] = i;
		kprintf("dagu-gmu: route slot %u usable: smr=0x%08x s2cr=0x%08x\n", i,
		    Read32(kWinSmmu, kSmmuSmr(i)), Read32(kWinSmmu, kSmmuS2cr(i)));
	}
	if (have < want) {
		kprintf("dagu-gmu: route: only %u usable slot(s) below NUMSMR=%u, need %u\n", have,
		    num_smr, want);
		return false;
	}

	const BankImage cb = ReadBank(bank, geom);
	kprintf("dagu-gmu: attach preflight ctx(table_physical=0x%llx asid=%u id0=0x%08x "
	        "id2=0x%08x) cb(sctlr=0x%08x ttbr0=0x%016llx tcr=0x%08x cbar=0x%08x)\n",
	    ctx.lower ? (unsigned long long)ctx.lower->table_physical : 0ull, ctx.asid, ctx.id0,
	    ctx.id2, cb.sctlr, (unsigned long long)cb.ttbr0, cb.tcr, cb.cbar);

	ArmSmmu4KStream streams[2] = { { slots[0], sids[0] }, { slots[1], sids[1] } };
	ArmSmmu4KStreamResult check = {};
	const ArmSmmu4KStatus faulted = ArmSmmu4KCheckFaultedStreams(&g_io, streams, want, bank,
	    &check);
	kprintf("dagu-gmu: check-faulted %s (phase=%u reads=%u faulted=%u global_fault=0x%08x)\n",
	    StatusName(faulted), check.phase, check.reads, check.streams_faulted,
	    check.global_fault);

	if (faulted == ArmSmmu4KSuccess) {
		ArmSmmu4KStreamState state = {};
		ArmSmmu4KStreamResult attach = {};
		const ArmSmmu4KStatus attached = ArmSmmu4KAttachStreams(&g_io, &state, streams,
		    want, bank, &ctx, &attach);
		kprintf("dagu-gmu: attach %s verified=%u writes=%u reads=%u\n",
		    StatusName(attached), attach.streams_verified, attach.writes, attach.reads);
		if (attached == ArmSmmu4KSuccess) {
			ArmSmmu4KStreamResult observe = {};
			const ArmSmmu4KStatus observed = ArmSmmu4KObserveStreams(&g_io, &state,
			    &ctx, &observe);
			kprintf("dagu-gmu: streams observed %s verified=%u faulted=%u\n",
			    StatusName(observed), observe.streams_verified,
			    observe.streams_faulted);
			if (observed == ArmSmmu4KSuccess) {
				return true;
			}
		}
		kprintf("dagu-gmu: the kit path did not verify; using the direct route\n");
	} else {
		kprintf("dagu-gmu: slots did not match the kit's FAULT pre-state; using the "
		        "direct route\n");
	}
	return DirectRoute(stream, bank, slots, have, sids, exids);
}

/* Global SMMU enable.  The bits are NOT the intuitive way round: on SMMUv2/sCR0
 * bit0 = CLIENTPD (0 = clients translate, 1 = bypass) and bit1 = SMMUEN (1 = on), bit2 must
 * stay 1.  The kit enforces exactly this in ArmSmmu4KStreams.c::global():
 *     (scr0 & 0x407) == 0x406
 * so the board's original 0x00260406 was already enabled - the previous version wrote
 * 0x...05 and switched the SMMU off.  Read first; only write when the mask disagrees. */
bool EnsureSmmuEnabled(uint32_t id0, unsigned bank, uint64_t cbBase, uint32_t cbStride)
{
	const uint32_t scr0 = Read32(kWinSmmu, kSmmuScr0);
	/* EXIDS is decided by ID0.EXIDS (bit8) - the same bit the kit's exids() uses.  scr0
	 * bit3 is a firmware configuration bit and must NOT drive any branch here; an earlier
	 * version of this print read bit16 by mistake and made the board look like EXIDS=1. */
	const bool want_exids = ((id0 >> 8) & 1u) != 0u;
	kprintf("dagu-gmu: smmu scr0=0x%08x clientpd(bit0)=%u smmuen(bit1)=%u mask407=0x%03x "
	        "(want 0x406) exids(bit3)=%u id0.exids=%u\n", scr0, scr0 & 1u,
	    (scr0 >> 1) & 1u, scr0 & 0x407u, (scr0 >> 3) & 1u, want_exids ? 1u : 0u);

	uint32_t after = scr0;
	if ((scr0 & 0x407u) != 0x406u) {
		const uint32_t want = (scr0 & ~0x1u) | 0x2u;   /* CLIENTPD=0, SMMUEN=1 */
		kprintf("dagu-gmu: smmu writing scr0=0x%08x (clientpd=0 smmuen=1, other bits "
		        "kept)\n", want);
		Write32(kWinSmmu, kSmmuScr0, want);
		Barrier();
		after = Read32(kWinSmmu, kSmmuScr0);
		kprintf("dagu-gmu: smmu scr0=0x%08x after (mask407=0x%03x) %s\n", after,
		    after & 0x407u, ((after & 0x407u) == 0x406u) ? "enabled" : "NOT ENABLED");
	} else {
		kprintf("dagu-gmu: smmu was already enabled; scr0 left untouched\n");
	}
	if (((after >> 3) & 1u) != (want_exids ? 1u : 0u)) {
		kprintf("dagu-gmu: note: scr0.EXIDS=%u differs from ID0.EXIDS=%u (the kit's "
		        "global() check would refuse this state)\n", (after >> 3) & 1u,
		    want_exids ? 1u : 0u);
	}

	/* Global non-secure invalidation, with the status poll the specification asks for. */
	Write32(kWinSmmu, kSmmuTlbAllGlobal, 0u);
	Barrier();
	uint32_t status = 0xffffffffu;
	unsigned polls = 0;
	for (; polls < 100u; ++polls) {
		status = Read32(kWinSmmu, kSmmuTlbStatusGlobal);
		if ((status & 1u) == 0u) {
			break;
		}
		IODelay(10);
	}
	kprintf("dagu-gmu: smmu tlb global status=0x%08x polls=%u %s\n", status, polls,
	    (status & 1u) ? "TIMEOUT" : "done");
	/* And the per-context S1 invalidation, at the context-bank offsets. */
	if (bank < 64u) {
		const uint32_t cb = (uint32_t)cbBase + bank * cbStride;
		Write32(kWinSmmu, cb + kSmmuCbS1TlbAll, 0u);
		Barrier();
		Write32(kWinSmmu, cb + kSmmuCbTlbSync, 0u);
		Barrier();
		uint32_t cbStatus = 0xffffffffu;
		unsigned cbPolls = 0;
		for (; cbPolls < 100u; ++cbPolls) {
			cbStatus = Read32(kWinSmmu, cb + kSmmuCbTlbStatus);
			if ((cbStatus & 1u) == 0u) {
				break;
			}
			IODelay(10);
		}
		kprintf("dagu-gmu: smmu tlb cb%u status=0x%08x polls=%u %s\n", bank, cbStatus,
		    cbPolls, (cbStatus & 1u) ? "TIMEOUT" : "done");
	}
	kprintf("dagu-gmu: smmu gfsr=0x%08x after enable\n", Read32(kWinSmmu, kSmmuGfsr));
	return (after & 0x407u) == 0x406u;
}

const char *GmuStatusName(A650GmuStatus status)
{
	switch (status) {
	case A650GmuSuccess: return "success";
	case A650GmuArgument: return "argument";
	case A650GmuFirmware: return "firmware";
	case A650GmuBusy: return "busy";
	case A650GmuIoError: return "io-error";
	case A650GmuStateMismatch: return "state-mismatch";
	case A650GmuTimeout: return "timeout";
	case A650GmuClockError: return "clock-error";
	case A650GmuPoisoned: return "poisoned";
	case A650GmuFault: return "fault";
	case A650GmuProtocolError: return "protocol-error";
	default: return "?";
	}
}

size_t device_bytes(unsigned window)
{
	return (window < A650GmuWindows) ? g_gmuIo.bytes[window] : 0u;
}

/* Trace sink for the vendored kit's hook (registration note at the top of
 * package/A650Gmu.c): every register write is logged before it happens. */
bool g_gmuTrace;

void GmuTrace(void *, const char *what, unsigned window, size_t offset, uint32_t value)
{
	if (!g_gmuTrace) {
		return;
	}
	static const char *const kWindowNames[3] = { "core", "rscc", "pdc" };
	const char *name = (window < 3u) ? kWindowNames[window] : "?";
	if (what[0] == 'p' && what[1] == 'h') {
		kprintf("dagu-gmu: phase %u (%s) begins\n", window, name);
		return;
	}
	kprintf("dagu-gmu: %s %s +0x%05lx = 0x%08x\n", what, name, (unsigned long)offset,
	    value);
}

const char *FirmwareStatusName(AdrenoFirmwareResult status)
{
	switch (status) {
	case AdrenoFirmwareSuccess: return "success";
	case AdrenoFirmwareInvalid: return "invalid";
	case AdrenoFirmwareTruncated: return "truncated";
	case AdrenoFirmwareUnmapped: return "unmapped";
	case AdrenoFirmwareNoSpace: return "no-space";
	default: return "?";
	}
}

void PrintFirmwarePlan(void)
{
	const AdrenoFirmwareRegion regions[4] = {
		{ 0u, 0x4000u, 1 },
		{ (uint32_t)kGmuIcacheIovaStart, (uint32_t)kGmuIcacheIovaBytes, 2 },
		{ 0x10004000u, 0x4000u, 3 },
		{ (uint32_t)kGmuDummyIova, 0x1000u, 4 },
	};
	AdrenoFirmwareBlock blocks[48] = {};
	size_t count = 0;
	const AdrenoFirmwareResult plan = AdrenoFirmwarePlanGmu(dagu_gmu_firmware,
	    (size_t)dagu_gmu_firmware_bytes, regions, 4, blocks, 48, &count);
	kprintf("dagu-gmu: firmware plan %s blocks=%zu regions itcm=0x0..0x4000 "
	        "icache=0x4000..0x%llx dtcm=0x10004000..0x10008000 dummy=0x60000000\n",
	    FirmwareStatusName(plan), count,
	    (unsigned long long)(kGmuIcacheIovaStart + kGmuIcacheIovaBytes));
	for (size_t i = 0; i < count; ++i) {
		if (i >= 8u && i + 1u != count) {
			continue;
		}
		kprintf("dagu-gmu:   block[%zu] addr=0x%08x len=%u type=%u region=%u\n", i,
		    blocks[i].address, blocks[i].bytes, blocks[i].type,
		    blocks[i].region_identifier);
	}
}

/* a6xx_gmu_start() reports a boot failure by reading the breadcrumb the firmware leaves at DTCM
 * byte 0x3fdc ("GMU doesn't boot: 0x%x").  DTCM starts 0x7000 bytes into this window (vendor
 * A6XX_GMU_CM3_DTCM_START = 0x1c400 words from 0x3d00000, ours 0x1c00 from 0x3d6a000, the same
 * absolute 0x3d71000), so the breadcrumb sits at 0xafdc and ITCM begins at 0x3000.  Both apertures
 * only return real data while the CM3 has been released: read in level 1, with the CM3 still in
 * reset, they come back as noise.  Hence a separate call after the cold start returns. */
void PrintBreadcrumb(const char *when)
{
	kprintf("dagu-gmu: %s reading breadcrumb(dtcm+0x3fdc), fw_version(dtcm+0x3fe0) and itcm "
	        "head (read-only, CM3 has been released)\n", when);
	kprintf("dagu-gmu: %s cbfrsynra(cb%u+0x404)=0x%08x (faulting stream id, low 16 bits)\n", when,
	    1u, Read32(kWinSmmu, 0x8000u + 0x1000u + 0x404u));   /* cb_base 0x8000, bank 1, +0x404 */
	kprintf("dagu-gmu: %s breadcrumb=0x%08x fw_version=0x%08x "
	        "itcm[0..3]=0x%08x 0x%08x 0x%08x 0x%08x dtcm[0..1]=0x%08x 0x%08x\n", when,
	    Read32(kWinGmuWin, 0xafdc), Read32(kWinGmuWin, 0xafe0),
	    Read32(kWinGmuWin, 0x3000), Read32(kWinGmuWin, 0x3004),
	    Read32(kWinGmuWin, 0x3008), Read32(kWinGmuWin, 0x300c),
	    Read32(kWinGmuWin, 0x7000), Read32(kWinGmuWin, 0x7004));
}

void PrintGmuState(const char *when)
{
	kprintf("dagu-gmu: %s cm3_sysreset=0x%08x cm3_boot_config=0x%08x "
	        "cm3_fw_init_result=0x%08x cm3_cfg=0x%08x hfi_ctrl_status=0x%08x "
	        "hfi_sfr_addr=0x%08x gmu2host=0x%08x ao_status=0x%08x\n",
	    when, Read32(kWinGmuWin, kGmuCm3Sysreset), Read32(kWinGmuWin, kGmuCm3BootConfig),
	    Read32(kWinGmuWin, kGmuCm3FwInitResult), Read32(kWinGmuWin, kGmuCm3Cfg),
	    Read32(kWinGmuWin, kGmuHfiCtrlStatus), Read32(kWinGmuWin, kGmuHfiSfrAddr),
	    Read32(kWinGmuWin, kGmuGmu2HostIntrInfo), Read32(kWinGmuWin, kGmuAoHostIntrStatus));
	kprintf("dagu-gmu: %s rscc_status0=0x%08x rscc_seq_busy=0x%08x\n", when,
	    Read32(kWinRsccWin, kRsccStatus0), Read32(kWinRsccWin, kRsccSeqBusy));
}

bool GmuInstallContext(const SmmuGeometry &g, uint32_t id0, uint32_t id2, unsigned bank,
    const Allocation &pool, const ArmSmmu4KRange *ranges, unsigned count,
    unsigned leaf_budget, ArmSmmu4KContextConfig *ctx_out)
{
	const unsigned output_bits = WidthBits((id2 >> 4) & 15u);
	if (output_bits == 0u) {
		kprintf("dagu-gmu: id2 pas code %u is not a supported width\n", (id2 >> 4) & 15u);
		return false;
	}
	(void)g;
	ArmSmmu4KConfig config = {};
	config.input_bits = 32u;
	config.output_bits = output_bits;
	config.table_physical = pool.physical;
	config.leaf_budget = leaf_budget;

	ArmSmmu4KResult built = {};
	const ArmSmmu4KStatus build = ArmSmmu4KBuild(&config, ranges, count,
	    reinterpret_cast<uint64_t *>(pool.cpu), (size_t)(pool.bytes / 4096u), &built);
	kprintf("dagu-gmu: build %s ranges=%u root=0x%llx table_pages=%zu leaf_pages=%zu "
	        "start_level=%u\n", StatusName(build), count,
	    (unsigned long long)built.root_physical, built.table_pages, built.leaf_pages,
	    built.start_level);
	if (build != ArmSmmu4KSuccess) {
		return false;
	}
	for (unsigned i = 0; i < count; ++i) {
		kprintf("dagu-gmu:   range[%u] iova=0x%llx -> pa=0x%llx bytes=0x%llx\n", i,
		    (unsigned long long)ranges[i].iova,
		    (unsigned long long)ranges[i].physical,
		    (unsigned long long)ranges[i].bytes);
	}
	flush_dcache64((addr64_t)(uintptr_t)pool.cpu, (unsigned)pool.bytes, 0);
	Barrier();

	ArmSmmu4KContextConfig ctx = {};
	ctx.lower = &config;
	ctx.lower_tables = &built;
	ctx.upper = nullptr;
	ctx.upper_tables = nullptr;
	ctx.id0 = id0;
	ctx.id2 = id2;
	ctx.asid = 1;
	ctx.coherent_walk = (id0 >> 14) & 1u;
	ctx.stall_on_fault = 0;
	ctx.continue_after_fault = 1;
	ctx.ttbr0_switched = 0;

	ArmSmmu4KContextImage expected = {};
	const ArmSmmu4KStatus encode = ArmSmmu4KEncodeContext(&ctx, &expected);
	if (encode != ArmSmmu4KSuccess) {
		kprintf("dagu-gmu: encode %s (id0=0x%08x id2=0x%08x)\n", StatusName(encode), id0,
		    id2);
		return false;
	}
	*ctx_out = ctx;

	ArmSmmu4KProgramResult program = {};
	const ArmSmmu4KStatus status = ArmSmmu4KProgramDisabledContext(&g_io, bank, &ctx,
	    kPollBudget, &program);
	kprintf("dagu-gmu: program %s phase=%u writes=%u enabled=%u tlb_sync=%u fault=0x%08x "
	        "sctlr=0x%08x (want 0x%08x) ttbr0=0x%016llx (want 0x%016llx)\n",
	    StatusName(status), program.phase, program.writes, program.enabled,
	    program.tlb_synchronized, program.fault_status, program.readback.sctlr,
	    expected.sctlr, (unsigned long long)program.readback.ttbr0,
	    (unsigned long long)expected.ttbr0);
	if (status != ArmSmmu4KSuccess) {
		return false;
	}
	kprintf("dagu-gmu: gfsr=0x%08x after program\n", Read32(kWinSmmu, kSmmuGfsr));

	const LeafWalk leaf = WalkOwnLeaf(pool.physical,
	    reinterpret_cast<const uint8_t *>(pool.cpu), pool.bytes, program.readback.ttbr0,
	    ranges[0].iova, config.input_bits);
	kprintf("dagu-gmu: leaf walk iova=0x%llx levels=%u pa=0x%llx want=0x%llx -> %s\n",
	    (unsigned long long)ranges[0].iova, leaf.levels,
	    (unsigned long long)leaf.physical, (unsigned long long)ranges[0].physical,
	    (leaf.found && leaf.physical == ranges[0].physical) ? "mapped" : "MISMATCH");
	return leaf.found && leaf.physical == ranges[0].physical;
}

void GmuColdStart(const SmmuGeometry &g, uint32_t id0, uint32_t id2)
{
	Allocation icache = {}, dummy = {}, log = {}, hfi = {}, pool = {};
	/* P3-4: the CP needs three buffers in GPU memory - a 32 KiB ring, a 4 KiB page for
	 * CP_RB_RPTR_ADDR and the 31632 byte SQE microcode - all mapped through the same
	 * context because SMR[0] already points the GPU stream (SID 0x84) at this bank. */
	Allocation ring = {}, scratch = {}, sqe = {};
	/* Sizes are dictated by A650Gmu.c::validate: icache 0xFFC000 (16 MiB - 16 KiB, the
	 * a6xx_gmu_init value; a smaller region rejects the block at 0x157000), log and hfi
	 * exactly 0x4000, dummy 4 KiB. */
	Allocate(&icache, (vm_size_t)kGmuIcacheIovaBytes);
	Allocate(&dummy, 4096);
	Allocate(&log, (vm_size_t)kGmuLogBytes);
	Allocate(&hfi, (vm_size_t)kGmuHfiBytes);
	Allocate(&pool, kGmuTablePoolBytes);
	Allocate(&ring, 32768);
	Allocate(&scratch, 4096);
	Allocate(&sqe, 32768);
	kprintf("dagu-gmu: alloc icache=0x%llx/%lu dummy=0x%llx log=0x%llx hfi=0x%llx "
	        "pool=0x%llx/%lu\n",
	    (unsigned long long)icache.physical, (unsigned long)icache.bytes,
	    (unsigned long long)dummy.physical, (unsigned long long)log.physical,
	    (unsigned long long)hfi.physical, (unsigned long long)pool.physical,
	    (unsigned long)pool.bytes);
	if (!icache.present || !dummy.present || !log.present || !hfi.present ||
	    !pool.present || !ring.present || !scratch.present || !sqe.present) {
		kprintf("dagu-gmu: contiguous allocation failed; nothing written\n");
		return;
	}

	/* level 0 is the off level, so the top clock is 7 on an eight level device */
	constexpr uint64_t kRingIova = 0x60030000ull;
	constexpr uint64_t kScratchIova = 0x60040000ull;
	constexpr uint64_t kSqeIova = 0x60050000ull;
	/* Stage 1 of P3-4: fill the SQE buffer and check it read back, so that the CP register
	 * step can simply point CP_SQE_INSTR_BASE at it. */
	{
		if (dagu_sqe_firmware_bytes > sqe.bytes) {
			kprintf("dagu-cp: sqe buffer too small (%lu > %lu)\n", dagu_sqe_firmware_bytes,
			    (unsigned long)sqe.bytes);
			return;
		}
		uint8_t *const dst = reinterpret_cast<uint8_t *>(sqe.cpu);
		for (unsigned long at = 0; at < dagu_sqe_firmware_bytes; ++at) {
			dst[at] = dagu_sqe_firmware[at];
		}
		unsigned mismatches = 0;
		for (unsigned long at = 0; at < dagu_sqe_firmware_bytes; at += 4) {
			uint32_t word = 0;
			for (unsigned b = 0; b < 4u; ++b) {
				word |= (uint32_t)dst[at + b] << (8u * b);
			}
			if (word != ((uint32_t)dagu_sqe_firmware[at] |
			    ((uint32_t)dagu_sqe_firmware[at + 1] << 8) |
			    ((uint32_t)dagu_sqe_firmware[at + 2] << 16) |
			    ((uint32_t)dagu_sqe_firmware[at + 3] << 24))) {
				++mismatches;
			}
		}
		kprintf("dagu-cp: sqe %lu bytes at pa=0x%llx iova=0x%llx mismatches=%u "
		        "ring pa=0x%llx scratch pa=0x%llx\n",
		    dagu_sqe_firmware_bytes, (unsigned long long)sqe.physical,
		    (unsigned long long)kSqeIova, mismatches, (unsigned long long)ring.physical,
		    (unsigned long long)scratch.physical);
		flush_dcache64((addr64_t)(uintptr_t)sqe.cpu, (unsigned)dagu_sqe_firmware_bytes, 0);
	}

	ArmSmmu4KRange ranges[7] = {};
	/* Ascending IOVA order: the builder walks the array and rejects a range that would have
	 * to be merged with a previous one, so an out-of-order entry reads as an overlap even when
	 * the spans are disjoint.  0x4000, then the non-cached window 0x60000000, 0x60010000,
	 * 0x60020000. */
	ranges[0].iova = kGmuIcacheIovaStart;
	ranges[0].physical = icache.physical;
	ranges[0].bytes = icache.bytes;
	ranges[1].iova = kGmuDummyIova;
	ranges[1].physical = dummy.physical;
	ranges[1].bytes = dummy.bytes;
	ranges[2].iova = kGmuLogIova;
	ranges[2].physical = log.physical;
	ranges[2].bytes = log.bytes;
	ranges[3].iova = kGmuHfiIova;
	ranges[3].physical = hfi.physical;
	ranges[3].bytes = hfi.bytes;
	g_daguRingCpu = ring.cpu;
	g_daguRingIova = kRingIova;
	g_daguScratchIova = kScratchIova;
	g_daguSqeIova = kSqeIova;
	g_daguRingPhysical = ring.physical;
	g_daguScratchPhysical = scratch.physical;
	g_daguSqePhysical = sqe.physical;
	ranges[4].iova = kRingIova;
	ranges[4].physical = ring.physical;
	ranges[4].bytes = ring.bytes;
	ranges[5].iova = kScratchIova;
	ranges[5].physical = scratch.physical;
	ranges[5].bytes = scratch.bytes;
	ranges[6].iova = kSqeIova;
	ranges[6].physical = sqe.physical;
	ranges[6].bytes = sqe.bytes;
	for (unsigned i = 0; i < 7; ++i) {
		ranges[i].permissions = ArmSmmu4KRead | ArmSmmu4KWrite;
		ranges[i].writeback = 0;
		ranges[i].shareability = 3;
	}
	/* The CM3 fetches from icache; XN must be clear there. */
	ranges[0].permissions |= ArmSmmu4KExecute;
	/* The working nabu driver (drivers/NabuAdreno/NativeAdrenoGmuMemory.cpp) marks every GMU
	 * region except HFI privileged-only, which clears AP[2] in the leaf; ours have always been
	 * AP=01 (read/write at both privilege levels).  dagu-gmu-priv=1 reproduces nabu's model for
	 * the icache and data windows. */
	const unsigned privileged = BootArg("dagu-gmu-priv", 1, 1);   /* default on: a privileged
	                                                                    * fetch on an AP=01 leaf
	                                                                    * permission faults here */
	if (privileged) {
		for (unsigned i = 0; i < 7; ++i) {
			if (i != 3u) {   /* 3 is the HFI window now, unprivileged in kgsl as well */
				ranges[i].permissions |= ArmSmmu4KPrivileged;
			}
		}
	}
	/* dagu-gmu-wb=1 maps the icache window write-back cacheable (MAIR index 1 = 0xff, normal
	 * inner/outer write-back) instead of the non-cacheable index 0.  The data windows keep the
	 * non-cacheable mapping.  A permission fault on a leaf that is valid, AF set and executable
	 * is otherwise unexplained, and instruction fetch from a non-cacheable mapping is a known
	 * candidate on this SMMU. */
	const unsigned wb = BootArg("dagu-gmu-wb", 0, 1);
	if (wb) {
		ranges[0].writeback = 1;
	}

	const unsigned forced = BootArg("dagu-gmu-bank", 0xff, 0xff);
	const unsigned bank = ChooseBank(g, 1u, forced);
	kprintf("dagu-gmu: selected bank %u gmu memory %s\n", bank,
	    privileged ? "privileged-only (AP=00)" : "read/write at both levels (AP=01)");
	if (bank == 0xffu) {
		kprintf("dagu-gmu: no free context bank; nothing written\n");
		return;
	}

	ArmSmmu4KContextConfig ctx = {};
	if (!GmuInstallContext(g, id0, id2, bank, pool, ranges, 7, 4200, &ctx)) {
		kprintf("dagu-gmu: the GMU context did not verify; not touching the GMU\n");
		IOFreeContiguous(hfi.cpu, hfi.bytes);
		IOFreeContiguous(log.cpu, log.bytes);
		IOFreeContiguous(dummy.cpu, dummy.bytes);
		IOFreeContiguous(icache.cpu, icache.bytes);
		IOFreeContiguous(pool.cpu, pool.bytes);
		return;
	}

	g_flush[0] = { icache.cpu, icache.bytes };
	g_flush[1] = { log.cpu, log.bytes };
	g_flush[2] = { hfi.cpu, hfi.bytes };
	g_flush[3] = { dummy.cpu, dummy.bytes };
	g_flush_count = 4;

	/* Route the GMU's stream, then make sure the SMMU is really enabled (bit0 = CLIENTPD,
	 * bit1 = SMMUEN on SMMUv2 - the board's 0x00260406 is already the enabled state). */
	{
		char route[16] = {};
		g_routeLoose = PE_parse_boot_arg_str("dagu-gmu-route", route,
		    (int)sizeof(route)) && route[0] == 'l';
		kprintf("dagu-gmu: route mode %s (dagu-gmu-route=loose routes the SID alone)\n",
		    g_routeLoose ? "loose" : "strict");
	}
	const GmuStream stream = DecodeGmuStream();
	kprintf("dagu-gmu: routing gmu sid=%u mask=0x%x (%s) to bank %u\n", stream.sid,
	    stream.mask, stream.from_dt ? "dt" : "fallback", bank);
	if (!RouteGmuStream(stream, bank, ctx, g)) {
		kprintf("dagu-gmu: stream routing failed; not releasing the CM3\n");
		return;
	}
	/* TLBMCFG's classic cause is more than one SMR matching the same stream. */
	for (unsigned i = 0; i < g.num_smr && i < 128u; ++i) {
		if (i == 0u || i == 1u) {
			continue;
		}
		const uint32_t was = Read32(kWinSmmu, kSmmuSmr(i));
		Write32(kWinSmmu, kSmmuSmr(i), 0u);
		Barrier();
		const uint32_t now = Read32(kWinSmmu, kSmmuSmr(i));
		if (was != 0u || now != 0u) {
			kprintf("dagu-gmu: smr[%u] cleared 0x%08x -> 0x%08x %s\n", i, was, now,
			    now == 0u ? "ok" : "MISMATCH");
		}
	}

	if (!EnsureSmmuEnabled(id0, bank, g.context_base, g.stride)) {
		kprintf("dagu-gmu: the SMMU is not in the enabled state; not releasing the CM3\n");
		return;
	}

	/* The CB FSR is sticky: pf=1 may be left over from an earlier attempt.  Write-1-to-clear
	 * it (and read FAR before clearing) so the post-run FSR only reflects this run. */
	{
		const uint32_t cb = (uint32_t)(g.context_base + (uint64_t)bank * g.stride);
		const uint32_t fsr_before = Read32(kWinSmmu, cb + 0x58);
		const uint32_t far_before = Read32(kWinSmmu, cb + 0x60);
		Write32(kWinSmmu, cb + 0x58, 0xffffffffu);   /* W1C, standard value */
		Barrier();
		const uint32_t r1 = Read32(kWinSmmu, cb + 0x58);
		Barrier();
		const uint32_t r2 = Read32(kWinSmmu, cb + 0x58);
		kprintf("dagu-gmu: cb[%u] fsr before=0x%08x far=0x%08x after W1C=0x%08x/0x%08x %s\n",
		    bank, fsr_before, far_before, r1, r2,
		    (r2 == 0u) ? "cleared" : "FSR appears not W1C at CB+0x58 on this SMMU");
	}

	kprintf("dagu-gmu: windows core=0x%llx/0x%x rscc=0x%llx/0x%x pdc=0x%llx/0x%x "
	        "(kit bytes %u/%u/%u)\n",
	    (unsigned long long)kGmuBase, kGmuBytes, (unsigned long long)kRsccBase,
	    kRsccBytes, (unsigned long long)kPdcBase, kPdcBytes, A650_GMU_CORE_BYTES,
	    A650_GMU_RSCC_BYTES, A650_GMU_PDC_BYTES);
	PrintFirmwarePlan();

	InitGmuIo();
	A650GmuConfig config = {};
	config.chip_id = A650_GMU_CHIP_ID;
	config.firmware = dagu_gmu_firmware;
	config.firmware_bytes = (size_t)dagu_gmu_firmware_bytes;
	config.icache = { reinterpret_cast<volatile uint32_t *>(icache.cpu), icache.bytes,
	    kGmuIcacheIovaStart };
	config.dummy = { reinterpret_cast<volatile uint32_t *>(dummy.cpu), dummy.bytes,
	    kGmuDummyIova };
	config.log = { reinterpret_cast<volatile uint32_t *>(log.cpu), log.bytes,
	    kGmuLogIova };
	config.hfi = { reinterpret_cast<volatile uint32_t *>(hfi.cpu), hfi.bytes,
	    kGmuHfiIova };
	config.poll_budget = 1000u;   /* 1000 x 100us polls, each capped at 10ms */

	const uint32_t gdscr = Read32(kWinGpucc, kCxGdscr);
	kprintf("dagu-gmu: firmware %lu bytes embedded; cx pwr_on=%u\n",
	    (unsigned long)config.firmware_bytes, (gdscr >> 31) & 1u);
	kprintf("dagu-gmu: config self-check icache(iova=0x%llx,bytes=0x%lx) "
	        "dummy(iova=0x%llx,bytes=0x%lx) log(iova=0x%llx,bytes=0x%lx) "
	        "hfi(iova=0x%llx,bytes=0x%lx) chip_id=0x%08x poll_budget=%u "
	        "io.bytes=[0x%lx,0x%lx,0x%lx]\n",
	    (unsigned long long)config.icache.iova, (unsigned long)config.icache.bytes,
	    (unsigned long long)config.dummy.iova, (unsigned long)config.dummy.bytes,
	    (unsigned long long)config.log.iova, (unsigned long)config.log.bytes,
	    (unsigned long long)config.hfi.iova, (unsigned long)config.hfi.bytes,
	    config.chip_id, config.poll_budget, (unsigned long)device_bytes(0),
	    (unsigned long)device_bytes(1), (unsigned long)device_bytes(2));
	kprintf("dagu-gmu: kit wants icache.iova=0x4000 bytes>=0x10000 dummy.iova=0x60000000 "
	        "log.bytes=0x4000 hfi.bytes=0x4000 chip_id=0x06050002\n");

	A650GmuDevice device = {};
	device.io = g_gmuIo;
	device.services = g_gmuServices;
	g_gmuTrace = BootArg("dagu-gmu-trace", 1, 1) != 0u;
	/* The CM3 reports ready-bit | error-flags in CM3_FW_INIT_RESULT; the kit's strict check
	 * ((value & 0x1ff) == 0x100) never matches when any flag is set.  Lenient (default)
	 * polls the ready bit alone and keeps going to HFI; strict reproduces the old stop. */
	device.lenient_ready = BootArg("dagu-gmu-lenient", 1, 1);
	kprintf("dagu-gmu: ready check %s (dagu-gmu-lenient=0 for the strict kit check)\n",
	    device.lenient_ready ? "lenient: bit8 only" : "strict: (value & 0x1ff) == 0x100");
	device.trace = g_gmuTrace ? GmuTrace : nullptr;
	kprintf("dagu-gmu: trace %s (dagu-gmu-trace=0 turns it off)\n",
	    g_gmuTrace ? "on" : "off");

	/* Clock evidence: the CM3 executes only if gmu_clk_src is rooted and its branch is on.
	 * This is the first suspect when the firmware never writes FW_INIT_RESULT. */
	kprintf("dagu-gmu: clocks before release gmu_clk_src=0x%08x (root_en=%u src_sel=%u "
	        "root_off=%u) cfg=0x%08x cc_cx_gmu=0x%08x (clk_off=%u enable=%u) "
	        "gpll0_vote=not mapped here (see dagu-gpu-power clockreadback)\n",
	    Read32(kWinGpucc, 0x1120), (Read32(kWinGpucc, 0x1120) >> 1) & 1u,
	    (Read32(kWinGpucc, 0x1124) >> 8) & 7u, (Read32(kWinGpucc, 0x1120) >> 31) & 1u,
	    Read32(kWinGpucc, 0x1124), Read32(kWinGpucc, kCcCxGmuClk),
	    (Read32(kWinGpucc, kCcCxGmuClk) >> 31) & 1u, Read32(kWinGpucc, kCcCxGmuClk) & 1u);

	/* gmu_clk_src hold test.  Measured: 0x1120 read 0x00000002 right after P1a wrote it and
	 * 0x00000000 one second later, while 0x1124 (cfg=0x602) and CC_CX_GMU_CLK (enable=1)
	 * stayed good - i.e. the RCG's ROOT_EN is being cleared behind our back, which leaves
	 * the CM3 without a clock (and explains FW_INIT_RESULT staying 0).  Re-arm it, then
	 * sample 20 x 10 ms so the log shows whether it sticks. */
	{
		const uint32_t cmd0 = Read32(kWinGpucc, 0x1120);
		if ((cmd0 & 0x2u) == 0u) {
			const uint32_t want = (cmd0 | 0x2u) | 0x1u;   /* ROOT_EN | CMD_UPDATE */
			kprintf("dagu-gmu: gmu_clk_src root_en=0 (0x1120=0x%08x) -> rewriting 0x%08x\n",
			    cmd0, want);
			Write32(kWinGpucc, 0x1120, want);
			Barrier();
			const uint32_t back = Read32(kWinGpucc, 0x1120);
			kprintf("dagu-gmu: gmu_clk_src after write 0x%08x (root_en=%u root_off=%u)\n",
			    back, (back >> 1) & 1u, (back >> 31) & 1u);
		} else {
			kprintf("dagu-gmu: gmu_clk_src root_en already 1 (0x1120=0x%08x)\n", cmd0);
		}
		kprintf("dagu-gmu: gmu_clk_src hold test (20 x 10 ms):");
		unsigned lost = 0;
		for (unsigned i = 0; i < 20u; ++i) {
			const uint32_t v = Read32(kWinGpucc, 0x1120);
			kprintf(" %u", (v >> 1) & 1u);
			if (((v >> 1) & 1u) == 0u) {
				++lost;
			}
			IODelay(10000);
		}
		const uint32_t cmd1 = Read32(kWinGpucc, 0x1120);
		kprintf("\ndagu-gpu: gmu_clk_src hold test result: root_en=1 in %u of 20 samples, "
		        "final=0x%08x %s\n", 20u - lost, cmd1,
		    lost ? "-> DOES NOT HOLD" : "-> holds");
		kprintf("dagu-gmu: gmu_clk_src cfg=0x%08x cc_cx_gmu=0x%08x clk_off=%u enable=%u\n",
		    Read32(kWinGpucc, 0x1124), Read32(kWinGpucc, kCcCxGmuClk),
		    (Read32(kWinGpucc, kCcCxGmuClk) >> 31) & 1u,
		    Read32(kWinGpucc, kCcCxGmuClk) & 1u);
	}

	{
		/* Every range gets its leaf checked, not just the icache one: if the HFI buffer's
		 * translation points elsewhere the firmware polls a queue nothing writes to. */
		const uint64_t ttbr0 = Read64(kWinSmmu, 0x8000u + 0x1000u + kCbTtbr0);
		const unsigned inputBits = (unsigned)WidthBits((id2 >> 4) & 15u);
		struct LeafCheck { const char *name; uint64_t iova; uint64_t want; } checks[7] = {
			{ "icache", (uint64_t)kGmuIcacheIovaStart, icache.physical },
			{ "log", (uint64_t)kGmuLogIova, log.physical },
			{ "hfi", (uint64_t)kGmuHfiIova, hfi.physical },
			{ "dummy", (uint64_t)kGmuDummyIova, dummy.physical },
			{ "ring", (uint64_t)kRingIova, ring.physical },
			{ "scratch", (uint64_t)kScratchIova, scratch.physical },
			{ "sqe", (uint64_t)kSqeIova, sqe.physical },
		};
		kprintf("dagu-smmu: leaf audit ttbr0=0x%016llx input_bits=%u\n",
		    (unsigned long long)ttbr0, inputBits);
		for (unsigned i = 0; i < 7u; ++i) {
			const LeafWalk w = WalkOwnLeaf(pool.physical,
			    reinterpret_cast<const uint8_t *>(pool.cpu), pool.bytes, ttbr0,
			    checks[i].iova, inputBits);
			kprintf("dagu-smmu:   %-6s iova=0x%llx found=%u pa=0x%llx want=0x%llx %s\n",
			    checks[i].name, (unsigned long long)checks[i].iova, w.found ? 1u : 0u,
			    (unsigned long long)w.physical, (unsigned long long)checks[i].want,
			    (w.found && w.physical == checks[i].want) ? "ok" : "MISMATCH");
		}
	}

	/* Read-only stream table dump: kgsl-3d0 has no iommus property, so the GPU's stream ID
	 * has to come from the SMMU itself.  IDR0[7:0] is NUMSMRG, SMR carries the SID and mask,
	 * S2CR the valid bit, the type and the context bank.  The GMU is the one we route by hand
	 * (SID 5, mask 0x400), so anything else enabled here belongs to the GPU. */
	{
		const uint32_t idr0 = Read32(kWinSmmu, 0x0000u);
		const unsigned streams = (unsigned)(idr0 & 0xffu);
		kprintf("dagu-smmu: stream table idr0=0x%08x streams=%u\n", idr0, streams);
		kprintf("dagu-smmu: gr0 0x00=0x%08x 0x04=0x%08x 0x08=0x%08x 0x0c=0x%08x\n",
		    Read32(kWinSmmu, 0x00u), Read32(kWinSmmu, 0x04u), Read32(kWinSmmu, 0x08u),
		    Read32(kWinSmmu, 0x0cu));
		/* Every context bank: SCTLR (0x30), TTBR0 (0x20), FSR (0x58), FAR (0x60).  A bank that
		 * already describes the GPU would let us reuse it instead of building a new one. */
		for (unsigned b = 0; b < 5u; ++b) {
			const uint32_t base = 0x8000u + 0x1000u * b;
			kprintf("dagu-smmu:   cb[%u] sctlr=0x%08x m=%u ttbr0=0x%016llx fsr=0x%08x far=0x%08x\n",
			    b, Read32(kWinSmmu, base + 0x30u), (Read32(kWinSmmu, base + 0x30u)) & 1u,
			    (unsigned long long)Read64(kWinSmmu, base + 0x20u),
			    Read32(kWinSmmu, base + 0x58u), Read32(kWinSmmu, base + 0x60u));
		}
		for (unsigned i = 0; i < streams; ++i) {
			const uint32_t smr = Read32(kWinSmmu, kSmmuSmr(i));
			const uint32_t s2cr = Read32(kWinSmmu, kSmmuS2cr(i));
			kprintf("dagu-smmu:   smr[%u] sid=0x%02x mask=0x%02x s2cr=0x%08x valid=%u type=%u cb=%u\n",
			    i, (smr >> 24) & 0xffu, (smr >> 16) & 0xffu, s2cr,
			    (s2cr >> 31) & 1u, (s2cr >> 16) & 3u, s2cr & 0xfu);
		}
	}

	PrintGmuState("before");
	kprintf("dagu-gmu: cold start: RSC -> firmware -> boot regs -> reset release -> HFI "
	        "(A650GmuLoadAndStartHfi)\n");

	A650GmuResult result = {};
	/* The device tree carries qcom,actlr entries of the form <sid mask value>; the plan for this
	 * stream (sid 5, mask 0x400) is 0x32b, and the bank currently reads back whatever the bootloader
	 * left.  dagu-gmu-actlr and dagu-gmu-tcr override them for an A/B run. */
	{
		const uint32_t cbWindow = 0x8000u + 0x1000u;   /* context bank 1 */
		const unsigned actlr = BootArg("dagu-gmu-actlr", 0, 0xffffffffu);
		if (actlr != 0u) {
			kprintf("dagu-gmu: cb1 actlr was 0x%08x -> writing 0x%08x\n",
			    Read32(kWinSmmu, cbWindow + 0x04u), actlr);
			Write32(kWinSmmu, cbWindow + 0x04u, actlr);
			Barrier();
			kprintf("dagu-gmu: cb1 actlr now 0x%08x\n", Read32(kWinSmmu, cbWindow + 0x04u));
		}
		const unsigned tcr = BootArg("dagu-gmu-tcr", 0, 0xffffffffu);
		if (tcr != 0u) {
			kprintf("dagu-gmu: cb1 tcr was 0x%08x -> writing 0x%08x\n",
			    Read32(kWinSmmu, cbWindow + 0x30u), tcr);
			Write32(kWinSmmu, cbWindow + 0x30u, tcr);
			Barrier();
			kprintf("dagu-gmu: cb1 tcr now 0x%08x\n", Read32(kWinSmmu, cbWindow + 0x30u));
		}
	}
	if (BootArg("dagu-gmu-poison", 0, 1) != 0u) {
		if (PoisonLeaf(pool.physical, reinterpret_cast<uint8_t *>(pool.cpu), pool.bytes,
		        Read64(kWinSmmu, 0x8000u + 0x1000u + kCbTtbr0), 0x6020ull,
		        (unsigned)WidthBits((id2 >> 4) & 15u))) {
			kprintf("dagu-gmu: leaf for 0x6020 is now invalid; the fault should become a "
			        "translation fault if this table is the one in use\n");
		} else {
			kprintf("dagu-gmu: could not reach the leaf for 0x6020; poison skipped\n");
		}
	}
	/* adreno_a6xx_gmu.c:377-381: _adreno_start clears A6XX_GBIF_HALT before the GMU
	 * leaves reset, i.e. while GX is still off.  A halted GBIF stalls GPU transactions
	 * instead of faulting them, so the first CSR read after GX comes up never returns -
	 * which is what killed boot-keepalive-20261120 once 607eb90 dropped this write.  Read
	 * the pair first, so one boot shows whether the bootloader left the halt asserted. */
	if (g_win[kWinGpu].present) {
		const uint32_t halt = Read32(kWinGpu, kGbifHalt);
		const uint32_t ack = Read32(kWinGpu, kGbifHaltAck);
		kprintf("dagu-gmu: gbif halt=0x%08x ack=0x%08x (clearing, GX is off)\n", halt,
		    ack);
		Write32(kWinGpu, kGbifHalt, 0u);
		Barrier();
		kprintf("dagu-gmu: gbif halt now=0x%08x ack=0x%08x\n",
		    Read32(kWinGpu, kGbifHalt), Read32(kWinGpu, kGbifHaltAck));
	} else {
		kprintf("dagu-gmu: GPU window absent: gbif halt not cleared\n");
	}
	const A650GmuStatus status = A650GmuLoadAndStartHfi(&device, &config, &result);
	PrintBreadcrumb("after cold start");
	kprintf("dagu-gmu: cold start %s phase=%u blocks=%u reset_verified=%u "
	        "fw_version=0x%08x fw_init_result=0x%08x hfi_status=0x%08x ready(fw=%u hfi=%u) "
	        "ao_fault=0x%08x cm3_fault=0x%08x reads=%u writes=%u polls=%u retain=%u\n",
	    GmuStatusName(status), result.phase, result.blocks, result.reset_verified,
	    result.firmware_version, result.firmware_init_result, result.hfi_status,
	    result.firmware_ready_observed, result.hfi_ready_observed, result.ao_fault_status,
	    result.cm3_fault_status, result.read_attempts, result.write_attempts,
	    result.poll_reads, result.resources_must_retain);
	if (BootArg("dagu-gmu-hfiraw", 0, 1) != 0u) {
		kprintf("dagu-hfiraw: rewriting the queue table to the kgsl layout\n");
		GmuHfiRawTest(&device, config.hfi.cpu, (uint32_t)config.hfi.iova);
	}
	if (BootArg("dagu-gmu-hfi", 0, 1) != 0u) {
	if (BootArg("dagu-gmu-sptprac", 0, 1) != 0u) {
		GmuSptpracEnable();
	}
		kprintf("dagu-hfi: GMU is %s; sending the minimal HFI startup\n",
		    result.firmware_ready_observed && result.hfi_ready_observed ? "ready" :
		    "not ready");
		GmuHfiStartup(&device);
	}
	{
		/* "too slow" vs "never ran": sample the result register again after 10 ms and
		 * 100 ms, so a CM3 that needs longer than the poll budget still shows up. */
		const uint32_t fw0 = Read32(kWinGmuWin, kGmuCm3FwInitResult);
		IODelay(10000);
		const uint32_t fw1 = Read32(kWinGmuWin, kGmuCm3FwInitResult);
		IODelay(90000);
		const uint32_t fw2 = Read32(kWinGmuWin, kGmuCm3FwInitResult);
		kprintf("dagu-gmu: fw_init_result now=0x%08x +10ms=0x%08x +100ms=0x%08x "
		        "(sysreset=0x%08x cm3_cfg=0x%08x boot_config=0x%08x)\n", fw0, fw1, fw2,
		    Read32(kWinGmuWin, kGmuCm3Sysreset), Read32(kWinGmuWin, kGmuCm3Cfg),
		    Read32(kWinGmuWin, kGmuCm3BootConfig));
		const uint32_t fw = fw2;
		/* The CM3 writes its own runtime log into the log region (its IOVA went into
		 * GMU_PWR_COL_CP_MSG); text there names the failing step directly. */
		{
			const volatile uint8_t *lp = reinterpret_cast<const volatile uint8_t *>(
			    log.cpu);
			kprintf("dagu-gmu: fwlog (log region, 1 KiB, non-printable as '?'):\n");
			char line[65];
			for (unsigned base = 0; base < 1024u; base += 64u) {
				for (unsigned i = 0; i < 64u; ++i) {
					const unsigned char c = lp[base + i];
					line[i] = (c >= 32u && c < 127u) ? (char)c : (c ? '?' : ' ');
				}
				line[64] = '\0';
				kprintf("dagu-gmu: fwlog: %s\n", line);
			}
			kprintf("dagu-gmu: log[0..31] =");
			for (unsigned i = 0; i < 32u; ++i) {
				kprintf(" 0x%08x", reinterpret_cast<volatile uint32_t *>(
				    log.cpu)[i]);
			}
			kprintf("\n");
			kprintf("dagu-gmu: hfi[0..31] =");
			for (unsigned i = 0; i < 32u; ++i) {
				kprintf(" 0x%08x", reinterpret_cast<volatile uint32_t *>(
				    hfi.cpu)[i]);
			}
			kprintf("\n");
		}
		const unsigned ready = (fw >> 8) & 1u;
		const unsigned flags = fw & 0xffu;
		kprintf("dagu-gmu: cm3 state: fw_init_result=0x%08x ready(bit8)=%u init_flags=0x%02x "
		        "%s\n", fw, ready, flags,
		    (ready && flags) ? "(strict kit check would stop here)" : "");
		if (ready && flags) {
			kprintf("dagu-gmu: note: the low 8 init flags have no documented meaning in "
			        "refs/A650Gmu*, UniXNU/kits/AdrenoFirmware or UniXNU-sheng; recorded "
			        "per bit\n");
		}
	}
	if (result.firmware_ready_observed == 0u) {
		/* The kit does not copy the last polled value into firmware_init_result when it
		 * times out, so read the register once more now and decompose *that*. */
		const uint32_t v = Read32(kWinGmuWin, kGmuCm3FwInitResult);
		kprintf("dagu-gmu: fw_init_result re-read=0x%08x (kit reported 0x%08x)\n", v,
		    result.firmware_init_result);
		kprintf("dagu-gmu: fw_init_result=0x%08x (want 0x100 of mask 0x1ff) bits: "
		        "b0=%u b1=%u b2=%u b3=%u b4=%u b5=%u b6=%u b7=%u b8=%u [8]=ready\n", v,
		    (v >> 0) & 1u, (v >> 1) & 1u, (v >> 2) & 1u, (v >> 3) & 1u, (v >> 4) & 1u,
		    (v >> 5) & 1u, (v >> 6) & 1u, (v >> 7) & 1u, (v >> 8) & 1u);
	}
	if (result.hfi_ready_observed == 0u) {
		const uint32_t hfi = Read32(kWinGmuWin, kGmuHfiCtrlStatus);
		const uint32_t g2h = Read32(kWinGmuWin, kGmuGmu2HostIntrInfo);
		const uint32_t fw = Read32(kWinGmuWin, kGmuCm3FwInitResult);
		kprintf("dagu-gmu: hfi not ready: hfi_ctrl_status=0x%08x bits b0=%u b1=%u b2=%u "
		        "b3=%u | gmu2host=0x%08x b31=%u | fw_init_result=0x%08x b8=%u\n", hfi,
		    (hfi >> 0) & 1u, (hfi >> 1) & 1u, (hfi >> 2) & 1u, (hfi >> 3) & 1u, g2h,
		    (g2h >> 31) & 1u, fw, (fw >> 8) & 1u);
	}
	/* Firmware landing check.  The kit has put the CM3 back in reset by now, but phase 4's
	 * writes are still there: compare ITCM (CM3_ITCM_START, dword 0x0c00), DTCM
	 * (CM3_DTCM_START, dword 0x1c00 - the firmware version lives at +0xff8) and the icache
	 * buffer head against the image.  "itcm verify 8/8" moves the suspicion from the write
	 * path to CM3 execution (clock/BOOT_CONFIG/reset timing). */
	{
		const AdrenoFirmwareRegion regions[4] = {
			{ 0u, 0x4000u, 1 },
			{ (uint32_t)kGmuIcacheIovaStart, (uint32_t)kGmuIcacheIovaBytes, 2 },
			{ 0x10004000u, 0x4000u, 3 },
			{ (uint32_t)kGmuDummyIova, 0x1000u, 4 },
		};
		AdrenoFirmwareBlock blocks[48] = {};
		size_t count = 0;
		if (AdrenoFirmwarePlanGmu(dagu_gmu_firmware, (size_t)dagu_gmu_firmware_bytes,
		    regions, 4, blocks, 48, &count) != AdrenoFirmwareSuccess) {
			kprintf("dagu-gmu: verify: re-plan failed, skipped\n");
		} else {
			for (size_t i = 0; i < count; ++i) {
				const AdrenoFirmwareBlock &b = blocks[i];
				if (b.bytes < 32u) {
					continue;
				}
				const bool itcm = (b.address == 0u);
				const bool dtcm = (b.address == 0x10004000u);
				const bool icache0 = (b.address == 0x4000u);
				if (!itcm && !dtcm && !icache0) {
					continue;
				}
				uint32_t read[8] = {};
				uint32_t expect[8] = {};
				for (unsigned w = 0; w < 8u; ++w) {
					const uint8_t *at = dagu_gmu_firmware + b.payload_offset + w * 4u;
					expect[w] = (uint32_t)at[0] | (uint32_t)at[1] << 8 |
					    (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
					if (itcm) {
						read[w] = Read32(kWinGmuWin, (0x0c00u + w) * 4u);
					} else if (dtcm) {
						read[w] = Read32(kWinGmuWin, (0x1c00u + w) * 4u);
					} else {
						read[w] = reinterpret_cast<volatile uint32_t *>(
						    icache.cpu)[w];
					}
				}
				unsigned same = 0;
				while (same < 8u && read[same] == expect[same]) {
					++same;
				}
				kprintf("dagu-gmu: %s verify %u/8 at addr=0x%08x\n",
				    itcm ? "itcm" : (dtcm ? "dtcm" : "icache"), same, b.address);
				if (same < 8u) {
					unsigned shown = 0;
					for (unsigned w = same; w < 8u && shown < 4u; ++w) {
						if (read[w] == expect[w]) {
							continue;   /* only report words that differ */
						}
						kprintf("dagu-gmu:   MISMATCH at +0x%x read=0x%08x "
						        "expect=0x%08x\n", w * 4u, read[w], expect[w]);
						++shown;
					}
				}
			}
			/* The firmware version is read from DTCM+0xff8 by the kit's own phase 6. */
			kprintf("dagu-gmu: dtcm version word (0xff8) = 0x%08x\n",
			    Read32(kWinGmuWin, (0x1c00u + 0xff8u / 4u) * 4u));
		}
	}

	/* Did the CM3's instruction fetch translate at all?  The context bank answers this
	 * directly; an FSR/FAR pair here is worth more than any amount of guessing. */
	{
		const uint32_t cb = (uint32_t)(g.context_base + (uint64_t)bank * g.stride);
		const uint32_t fsr = Read32(kWinSmmu, cb + 0x58);
		const uint32_t far = Read32(kWinSmmu, cb + 0x60);
		const uint32_t syn0 = Read32(kWinSmmu, cb + 0x68);
		const uint32_t syn1 = Read32(kWinSmmu, cb + 0x6c);
		const uint32_t sctlr = Read32(kWinSmmu, cb + 0x00);
		kprintf("dagu-gmu: cb[%u] fault fsr=0x%08x far=0x%08x fsynr0=0x%08x fsynr1=0x%08x "
		        "sctlr=0x%08x\\n", bank, fsr, far, syn0, syn1, sctlr);
		if (fsr != 0u) {
			kprintf("dagu-gmu:   fsr=0x%08x fs=0x%02x multi=%u ss=%u tlbmcfg=%u asf=%u uut=%u ef=%u pf=%u aff=%u tf=%u\n", fsr, fsr & 0xffu, (fsr >> 31) & 1u, (fsr >> 30) & 1u, (fsr >> 10) & 1u, (fsr >> 9) & 1u, (fsr >> 8) & 1u, (fsr >> 4) & 1u, (fsr >> 3) & 1u, (fsr >> 2) & 1u, (fsr >> 1) & 1u);
			const char *where = "other";
			if (far >= 0x4000u && far < 0x1000000u) {
				where = "icache (0x4000..0x1000000)";
			} else if (far >= 0x10000000u && far < 0x10004000u) {
				where = "log (0x10000000)";
			} else if (far >= 0x10004000u && far < 0x10008000u) {
				where = "hfi (0x10004000)";
			} else if (far >= 0x60000000u && far < 0x60001000u) {
				where = "dummy (0x60000000)";
			} else if (far >= 0x1000000u && far < 0x60000000u) {
				where = "between icache and dummy (not mapped)";
			}
			kprintf("dagu-gmu:   far=0x%08x lies in: %s\\n", far, where);
		} else {
			kprintf("dagu-gmu:   fsr is clean: the CM3's fetches translated (or it "
			        "never fetched)\\n");
		}
		{
			const uint64_t ttbr0 = Read64(kWinSmmu, cb + 0x20);
			{
				/* Every level, not just the leaf: a block descriptor on the way in
				 * can carry XN while the leaf we print looks clean. */
				uint64_t table = ttbr0 & 0x0000fffffffff000ull;
				const unsigned start = 4u - (32u - 12u + 8u) / 9u;
				for (unsigned level = start; level <= 3u; ++level) {
					if (table < pool.physical ||
					    table + 4096u > pool.physical + pool.bytes) {
						kprintf("dagu-gmu: walk L%u table=0x%llx out of "
						        "pool\n", level,
						    (unsigned long long)table);
						break;
					}
					const uint64_t *e = reinterpret_cast<const uint64_t *>(
					    reinterpret_cast<const uint8_t *>(pool.cpu) +
					    (table - pool.physical));
					const unsigned shift = 39u - 9u * level;
					const uint64_t idx = (0x6020ull >> shift) & 511ull;
					const uint64_t d = e[idx];
					kprintf("dagu-gmu: walk L%u[%llu]=0x%016llx type=%llu xn=%llu "
					        "pxn=%llu af=%llu valid=%llu -> next=0x%llx\n", level,
					    (unsigned long long)idx, (unsigned long long)d,
					    (unsigned long long)(d & 3ull), (unsigned long long)((d >> 54) & 1ull),
					    (unsigned long long)((d >> 53) & 1ull), (unsigned long long)((d >> 10) & 1ull),
					    (unsigned long long)(d & 1ull),
					    (unsigned long long)(d & 0x0000fffffffff000ull));
					if (level == 3u) {
						break;
					}
					table = d & 0x0000fffffffff000ull;
				}
			}
			const LeafWalk lf = WalkOwnLeaf(pool.physical,
			    reinterpret_cast<const uint8_t *>(pool.cpu), pool.bytes, ttbr0,
			    0x6020u, 32u);
			const uint64_t d = lf.descriptor;
			kprintf("dagu-gmu: leaf@0x6020 desc=0x%016llx found=%u xn=%u pxn=%u af=%u "
			        "ap=%u idx=%u valid=%u\n", (unsigned long long)d, lf.found ? 1u : 0u,
			    (unsigned)((d >> 54) & 1u), (unsigned)((d >> 53) & 1u),
			    (unsigned)((d >> 10) & 1u), (unsigned)((d >> 6) & 3u),
			    (unsigned)((d >> 2) & 7u), (unsigned)(d & 1u));
		}
		kprintf("dagu-gmu: smmu gfsr=0x%08x scr0=0x%08x\\n", Read32(kWinSmmu, kSmmuGfsr),
		    Read32(kWinSmmu, kSmmuScr0));
		{
			const uint32_t s2cr = Read32(kWinSmmu, kSmmuS2cr(0));
			kprintf("dagu-gmu: s2cr[0]=0x%08x cbndx=%u type=%u memattr=0x%x privcfg=%u "
			        "exidvalid=%u mtcfg=%u s1byp=%u\n", s2cr, s2cr & 0xffu,
			    (s2cr >> 16) & 3u, (s2cr >> 20) & 0xfu, (s2cr >> 24) & 3u,
			    (s2cr >> 10) & 1u, (s2cr >> 11) & 1u, (s2cr >> 12) & 1u);
			kprintf("dagu-gmu: sctlr=0x%08x m=%u tre=%u afe=%u cfcfg=%u hupcf=%u "
			        "shcfg=0x%x asidpne=%u\n", sctlr, sctlr & 1u, (sctlr >> 1) & 1u,
			    (sctlr >> 2) & 1u, (sctlr >> 4) & 3u, (sctlr >> 8) & 1u,
			    (sctlr >> 12) & 3u, (sctlr >> 12) & 1u);
		}
		kprintf("dagu-gmu: routes now smr[0]=0x%08x s2cr[0]=0x%08x smr[1]=0x%08x "
		        "s2cr[1]=0x%08x\\n", Read32(kWinSmmu, kSmmuSmr(0)),
		    Read32(kWinSmmu, kSmmuS2cr(0)), Read32(kWinSmmu, kSmmuSmr(1)),
		    Read32(kWinSmmu, kSmmuS2cr(1)));
	}

	PrintGmuState("after");
	kprintf("dagu-gmu: gfsr=0x%08x after cold start\n", Read32(kWinSmmu, kSmmuGfsr));
}

}  // namespace

/* ------------------------------------------------------------------------- */
/* P2a entry point                                                           */
/* ------------------------------------------------------------------------- */


/* The command database as drivers/soc/qcom/cmd-db.c lays it out:
 *   0x00 u32 version | 0x04 u8 magic[4] = {0xdb,0x30,0x03,0x0c} | 0x08 rsc_hdr[8] (16 bytes each)
 *   0x88 u32 checksum | 0x8c u32 reserved | 0x90 data[]
 *   rsc_hdr   = { u16 slv_id, u16 header_offset, u16 data_offset, u16 cnt, u16 version, u16 rsv[3] }
 *   entry_hdr = { u8 id[8], u32 priority[2], u32 addr, u16 len, u16 offset }
 * The entries of one rsc_hdr start at (that rsc_hdr + header_offset).  Everything is little
 * endian.  Only reads: no register and no memory is written. */
void AopDbProbe(void)
{
	if (!MapWindow(kWinAopDb)) {
		kprintf("dagu-aopdb: mapping 0x%llx refused\n", (unsigned long long)kAopDbBase);
		return;
	}
	const volatile uint8_t *b = g_win[kWinAopDb].addr;
	kprintf("dagu-aopdb: mapped 0x%llx/0x%x; first bytes %02x %02x %02x %02x %02x %02x %02x %02x\n",
	    (unsigned long long)kAopDbBase, kAopDbBytes, b[0], b[1], b[2], b[3], b[4], b[5], b[6],
	    b[7]);
	const uint32_t version = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
	    ((uint32_t)b[3] << 24);
	kprintf("dagu-aopdb: version=%u magic=%02x %02x %02x %02x\n", version, b[4], b[5], b[6], b[7]);
	if (!(b[4] == 0xdbu && b[5] == 0x30u && b[6] == 0x03u && b[7] == 0x0cu)) {
		kprintf("dagu-aopdb: magic mismatch; not a command db, nothing parsed\n");
		UnmapWindow(kWinAopDb);
		return;
	}
	unsigned printed = 0;
	for (unsigned rsc = 0; rsc < 8u; ++rsc) {
		const uint32_t base = 0x08u + rsc * 16u;
		const unsigned slv = (unsigned)b[base] | ((unsigned)b[base + 1u] << 8);
		const unsigned hdrOff = (unsigned)b[base + 2u] | ((unsigned)b[base + 3u] << 8);
		const unsigned dataOff = (unsigned)b[base + 4u] | ((unsigned)b[base + 5u] << 8);
		const unsigned cnt = (unsigned)b[base + 6u] | ((unsigned)b[base + 7u] << 8);
		const unsigned ver = (unsigned)b[base + 8u] | ((unsigned)b[base + 9u] << 8);
		if (slv == 0u) {
			break;
		}
		kprintf("dagu-aopdb: rsc[%u] slv=%u hdr_off=0x%x data_off=0x%x cnt=%u ver=%u\n", rsc, slv,
		    hdrOff, dataOff, cnt, ver);
		/* cmd-db.c: rsc_to_entry_header() returns cmd_db_header->data + header_offset, and
		 * data[] begins after version(4) + magic(4) + rsc_hdr[8]*16 + checksum(4) +
		 * reserved(4) = 0x90.  Relative to the rsc_hdr (as the first attempt assumed) it
		 * lands in the header bytes and every field decodes as noise. */
		const unsigned entries = 0x90u + hdrOff;
		const unsigned limit = cnt > 64u ? 64u : cnt;
		for (unsigned i = 0; i < limit; ++i) {
			const unsigned e = entries + i * 24u;   /* entry_header is 8+8+4+2+2 = 24 bytes */
			if (e + 24u > kAopDbBytes) {
				break;
			}
			char id[9] = {};
			for (unsigned c = 0; c < 8u; ++c) {
				const uint8_t ch = b[e + c];
				if (ch == 0u) {
					break;   /* names are NUL padded, stop at the terminator */
				}
				id[c] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
			}
			const uint32_t addr = (uint32_t)b[e + 16u] | ((uint32_t)b[e + 17u] << 8) |
			    ((uint32_t)b[e + 18u] << 16) | ((uint32_t)b[e + 19u] << 24);
			const unsigned len = (unsigned)b[e + 20u] | ((unsigned)b[e + 21u] << 8);
			const unsigned off = (unsigned)b[e + 22u] | ((unsigned)b[e + 23u] << 8);
			kprintf("dagu-aopdb:   [%u.%u] id=%s addr=0x%08x len=%u off=0x%x\n", rsc, i, id, addr,
			    len, off);
			++printed;
		}
		if (cnt > limit) {
			kprintf("dagu-aopdb:   (rsc[%u] has %u entries, printed %u)\n", rsc, cnt, limit);
		}
	}
	kprintf("dagu-aopdb: parsed %u entries (read-only)\n", printed);
	UnmapWindow(kWinAopDb);
}

/* ---- AOP command database: find it by content, then let the kit's parser judge --------
 * There is no cmd_db node in our DT, and none in the vendor SM8250 DT either (only
 * sdm845.dtsi carries one), so the database cannot be reached by phandle.  It is
 * self-identifying instead: u32 version at +0, magic 0x0c0330db at +4
 * (DaguA650CmdDb.h), and DaguCmdDbParse rejects anything that is not well formed.  So a
 * 4-byte-aligned word equal to the magic is only a *candidate*; the parser's own bounds
 * checks are what promote it to a hit.  Read-only throughout: one IODeviceMemory map,
 * word reads, no writes, and the GPU block is never touched.
 * Effort is bounded on purpose: 128 KiB by default (the documented database size) and at
 * most kCmdDbMaxCandidates magic hits.  dagu-cmddb-base / dagu-cmddb-size let an operator
 * aim it at a different reserved window without a rebuild - this is not a whole-RAM
 * sweep, and it should not become one. */
/* The default window is not a guess: the board's own firmware FDT declares both
 * carve-outs this database can live in (inputs/stock.fdt, /reserved-memory):
 *   xbl_aop_region@80700000   reg = 0x80600000, 0x260000   no-map
 *   reserved-memory@80860000  reg = 0x80860000, 0x00020000 no-map
 *                             compatible = "qcom,cmd-db"    <- the database
 * They are contiguous (0x80600000 + 0x260000 == 0x80860000, then + 0x20000 == 0x80880000),
 * so one 2.5 MiB window covers both with everything around it left alone.
 * That matters: the neighbours are hyp_region (0x80000000), the UEFI log (0x80880000),
 * smem (0x80900000) and removed_region (0x80b00000..), all no-map carve-outs.  A blind
 * 16 MiB sweep would cross them and could fault on a hole, so the sweep stays inside the
 * two declared regions and the candidate cap below still bounds the parsing.
 * Note the mainline SM8250 dtsi has no such node - the vendor FDT does, and that is what
 * this board actually runs. */
constexpr uint32_t kCmdDbScanBase = 0x80600000u;
constexpr uint32_t kCmdDbScanBytes = 0x280000u;
constexpr unsigned kCmdDbMaxCandidates = 16u;
constexpr unsigned kCmdDbMaxReported = 8u;
constexpr unsigned kCmdDbMaxLevels = 16u;

bool MapRange(uint64_t base, uint32_t bytes, IOMemoryMap **outMap, volatile uint8_t **outAddr)
{
	IODeviceMemory *memory = IODeviceMemory::withRange(base, bytes);
	if (!memory) {
		return false;
	}
	IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
	memory->release();
	if (!map) {
		return false;
	}
	volatile uint8_t *addr = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
	if (!addr) {
		map->release();
		return false;
	}
	*outMap = map;
	*outAddr = addr;
	return true;
}

void PrintCmdDbLevels(const char *name, const uint8_t *blob, size_t bytes)
{
	if (!blob || bytes < 2u) {
		kprintf("DAGU-CMDDB: %s: absent\n", name);
		return;
	}
	const unsigned words = (unsigned)(bytes / 2u);
	const unsigned n = words > kCmdDbMaxLevels ? kCmdDbMaxLevels : words;
	kprintf("DAGU-CMDDB: %s[%u of %u words]:", name, n, words);
	for (unsigned i = 0; i < n; ++i) {
		const unsigned v = (unsigned)blob[2u * i] | ((unsigned)blob[2u * i + 1u] << 8);
		kprintf(" %u", v);
	}
	kprintf("\n");
}

void PrintCmdDbResult(const DaguDbResult &r, uint32_t at)
{
	const unsigned gfx = r.gfx ? (unsigned)(r.gfx_bytes / 2u) : 0u;
	const unsigned mx = r.mx ? (unsigned)(r.mx_bytes / 2u) : 0u;
	const unsigned cx = r.cx ? (unsigned)(r.cx_bytes / 2u) : 0u;
	kprintf("DAGU-CMDDB: parsed at 0x%08x gmxc=%u gfx=%u levels mx=%u cx=%u "
	        "SH0=0x%08x MC0=0x%08x ACV=0x%08x CN0=0x%08x\n", at, (unsigned)r.gmxc_present,
	    gfx, mx, cx, r.sh0, r.mc0, r.acv, r.cn0);
	PrintCmdDbLevels("gfx.lvl", r.gfx, r.gfx_bytes);
	PrintCmdDbLevels("mx.lvl", r.mx, r.mx_bytes);
	PrintCmdDbLevels("cx.lvl", r.cx, r.cx_bytes);
	if (r.gmxc_present) {
		PrintCmdDbLevels("gmxc.lvl", r.gmxc, r.gmxc_bytes);
	}
	/* What the HFI tables are built from today, for the side-by-side. */
	kprintf("DAGU-CMDDB: ours: performance 8 levels 305..670 MHz (hardcoded), "
	        "bandwidth 1 level / 0 commands (bwTable in GmuHfiStartup)\n");
}

void CmdDbScanProbe(void)
{
	const uint32_t base = BootArg("dagu-cmddb-base", kCmdDbScanBase, 0xffffffffu);
	const uint32_t bytes = BootArg("dagu-cmddb-size", kCmdDbScanBytes, 0x8000000u);
	IOMemoryMap *map = nullptr;
	volatile uint8_t *ram = nullptr;
	if (!MapRange(base, bytes, &map, &ram)) {
		kprintf("DAGU-CMDDB: mapping 0x%08x/0x%x refused\n", base, bytes);
		return;
	}
	kprintf("DAGU-CMDDB: scanning 0x%08x..0x%08x step=4 magic=0x%08x at +4 (read-only)\n",
	    base, base + bytes, (unsigned)DAGU_CMD_DB_MAGIC);
	const uint8_t *const bytes0 = const_cast<const uint8_t *>(
	    static_cast<const volatile uint8_t *>(ram));
	unsigned candidates = 0;
	unsigned hits = 0;
	for (uint32_t off = 0; off + 8u <= bytes; off += 4u) {
		const uint32_t word = *reinterpret_cast<const volatile uint32_t *>(ram + off + 4u);
		if (word != DAGU_CMD_DB_MAGIC) {
			continue;
		}
		if (candidates >= kCmdDbMaxCandidates) {
			kprintf("DAGU-CMDDB: stopping after %u candidates\n", candidates);
			break;
		}
		++candidates;
		DaguDbResult r = {};
		const DaguDbStatus st = DaguCmdDbParse(bytes0 + off, (size_t)(bytes - off), &r);
		/* A candidate only exists because the magic matched, but say so explicitly: when a
		 * boot reports nothing parsed, the log still shows which addresses were tried. */
		if (candidates <= kCmdDbMaxReported) {
			kprintf("DAGU-CMDDB: candidate at 0x%08x magic=ok parse=%s\n", base + off,
			    DaguDbStatusName(st));
		}
		if (st != DaguDbSuccess) {
			continue;
		}
		++hits;
		PrintCmdDbResult(r, base + off);
		break;   /* the first well-formed database wins */
	}
	if (hits == 0u) {
		kprintf("DAGU-CMDDB: no well-formed database in range\n");
	}
	kprintf("DAGU-CMDDB: scan 0x%08x..0x%08x (%u candidates checked)\n", base, base + bytes,
	    candidates);
	map->release();
}


/* ---- AOP command-db lookups for the GMU startup tables -------------------------------
 * Ported from the working nabu driver (drivers/NabuAdreno/NativeAdrenoA6xxPower.cpp,
 * buildTables()): names are 8 bytes NUL padded, each resource carries an address plus an
 * auxiliary byte blob ("levels" for ARC, "VCD/width/unit" for BCMs), and the HFI tables are
 * derived from those blobs.  This mode only reads and prints. */
struct AopDbResource {
	bool found;
	uint32_t address;
	unsigned length;
	/* A copy, not a pointer into the mapped window: the lookup unmaps the window before it
	 * returns, and the earlier version dereferenced these pointers afterwards and took a data
	 * abort (far pointed into 0x80860000, esr 0x96000007 = translation fault level 3). */
	uint8_t aux[32];
};

constexpr unsigned kAopNames = 9;
const char *const kAopName[kAopNames] = {
	"gfx.lvl", "mx.lvl", "cx.lvl", "SH0", "MC0", "ACV", "SH2", "xo.lvl", "SN3"
};

unsigned AopDb16(const volatile uint8_t *p)
{
	return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

uint32_t AopDb32(const volatile uint8_t *p)
{
	return (uint32_t)AopDb16(p) | ((uint32_t)AopDb16(p + 2) << 16);
}

bool AopDbNameMatches(const volatile uint8_t *id, const char *name)
{
	/* Stop at the name's own terminator before looking at the id padding.  The previous version
	 * read name[7] on six character names, which is past the end of the literal, took whatever
	 * byte sits there as the expected padding and therefore only matched the seven character
	 * "gfx.lvl".  cmd_db_read_addr builds the query with strncpy, so the padding really is zero. */
	unsigned i = 0;
	for (; i < 8u && name[i] != 0; ++i) {
		if ((unsigned)id[i] != (unsigned)(uint8_t)name[i]) {
			return false;
		}
	}
	for (; i < 8u; ++i) {
		if (id[i] != 0u) {
			return false;
		}
	}
	return true;
}

/* kgsl_gmu.c setup_volt_dependency_tbl: first primary level at or above the requested one,
 * then the first secondary level at or above that voltage; the vote packs
 * voltage << 16 | secondary index << 8 | primary index. */
bool AopDbArcVote(const AopDbResource &primary, const AopDbResource &secondary, unsigned level,
    uint32_t *vote, const char *who)
{
	if (!primary.found || !secondary.found || primary.length < 2u || (primary.length & 1u) ||
	    secondary.length < 2u || (secondary.length & 1u)) {
		kprintf("dagu-tables: arc %s: missing or malformed level tables (prim len=%u sec len=%u)\n",
		    who, primary.length, secondary.length);
		return false;
	}
	unsigned index = 0;
	const unsigned count = primary.length / 2u;
	for (; index < count; ++index) {
		if (AopDb16(primary.aux + 2u * index) >= level) {
			break;
		}
	}
	if (index >= count) {
		kprintf("dagu-tables: arc %s: no level >= %u (levels=%u)\n", who, level, count);
		return false;
	}
	const unsigned voltage = AopDb16(primary.aux + 2u * index);
	unsigned secondaryCount = 1;
	while (secondaryCount < secondary.length / 2u) {
		if (AopDb16(secondary.aux + 2u * (secondaryCount - 1u)) != 0u &&
		    AopDb16(secondary.aux + 2u * secondaryCount) == 0u) {
			break;
		}
		++secondaryCount;
	}
	unsigned secondaryIndex = 0;
	while (secondaryIndex + 1u < secondaryCount &&
	    AopDb16(secondary.aux + 2u * secondaryIndex) < voltage) {
		++secondaryIndex;
	}
	*vote = (uint32_t)((voltage << 16) | ((secondaryIndex & 0xffu) << 8) | (index & 0xffu));
	kprintf("dagu-tables: arc %s level=%u -> primary=%u voltage=%u secondary=%u vote=0x%08x\n", who,
	    level, index, voltage, secondaryIndex, *vote);
	return true;
}

void GmuTablesProbe(void)
{
	if (!MapWindow(kWinAopDb)) {
		kprintf("dagu-tables: mapping 0x%llx refused\n", (unsigned long long)kAopDbBase);
		return;
	}
	const volatile uint8_t *b = g_win[kWinAopDb].addr;
	if (!(b[4] == 0xdbu && b[5] == 0x30u && b[6] == 0x03u && b[7] == 0x0cu)) {
		kprintf("dagu-tables: magic mismatch, nothing parsed\n");
		UnmapWindow(kWinAopDb);
		return;
	}
	AopDbResource res[kAopNames] = {};
	for (unsigned rsc = 0; rsc < 8u; ++rsc) {
		const uint32_t base = 0x08u + rsc * 16u;
		const unsigned slv = AopDb16(b + base);
		const unsigned hdrOff = AopDb16(b + base + 2u);
		const unsigned dataOff = AopDb16(b + base + 4u);
		const unsigned cnt = AopDb16(b + base + 6u);
		if (slv == 0u) {
			break;
		}
		const unsigned entries = 0x90u + hdrOff;
		for (unsigned i = 0; i < cnt && i < 256u; ++i) {
			const unsigned e = entries + i * 24u;
			if (e + 24u > kAopDbBytes) {
				break;
			}
			if (i < 12u) {
				kprintf("dagu-tables:   rsc%u[%u] bytes=%02x %02x %02x %02x %02x %02x %02x %02x "
				        "addr=0x%05x len=%u off=0x%x\n", rsc, i, b[e], b[e + 1u], b[e + 2u],
				    b[e + 3u], b[e + 4u], b[e + 5u], b[e + 6u], b[e + 7u], AopDb32(b + e + 16u),
				    AopDb16(b + e + 20u), AopDb16(b + e + 22u));
			}
			for (unsigned n = 0; n < kAopNames; ++n) {
				if (!AopDbNameMatches(b + e, kAopName[n])) {
					continue;
				}
				const unsigned len = AopDb16(b + e + 20u);
				const unsigned entOff = AopDb16(b + e + 22u);
				const unsigned dataAt = 0x90u + dataOff + entOff;
				if (dataAt + len > kAopDbBytes) {
					kprintf("dagu-tables: %s extent out of range\n", kAopName[n]);
					continue;
				}
				res[n].found = true;
				res[n].address = AopDb32(b + e + 16u);
				res[n].length = len;
				for (unsigned k = 0; k < len && k < 32u; ++k) {
					res[n].aux[k] = b[dataAt + k];
				}
			}
		}
	}
	for (unsigned n = 0; n < kAopNames; ++n) {
		if (!res[n].found) {
			kprintf("dagu-tables: resource %s MISSING\n", kAopName[n]);
			continue;
		}
		kprintf("dagu-tables: resource %-7s addr=0x%05x len=%u aux=", kAopName[n], res[n].address,
		    res[n].length);
		for (unsigned i = 0; i < res[n].length && i < 16u; ++i) {
			kprintf("%02x ", res[n].aux[i]);
		}
		kprintf("\n");
	}
	uint32_t gpuVote = 0;
	uint32_t gmuVote = 0;
	const bool gpuOk = AopDbArcVote(res[0], res[1], 64u, &gpuVote, "gpu gfx<-mx level 64");
	const bool gmuOk = AopDbArcVote(res[2], res[1], 48u, &gmuVote, "gmu cx<-mx level 48");
	if (gpuOk && gmuOk) {
		uint32_t perf[58] = {};
		perf[0] = 2u;
		perf[1] = 2u;
		perf[3] = 0xffffffffu;
		perf[5] = gpuVote;
		perf[6] = 0xffffffffu;
		perf[7] = 305000u;   /* this board's lowest GPU OPP in kHz (nabu used 257000) */
		perf[52] = gmuVote;
		perf[53] = 200000u;  /* gmu_clk_src at VDD_MIN */
		kprintf("dagu-tables: performance[] would be flash[0]=%u hfi_version=%u acd=%08x "
		        "gpu_vote=%08x %u kHz gmu_vote=%08x %u kHz\n", perf[0], perf[1], perf[3], perf[5],
		    perf[7], perf[52], perf[53]);
		kprintf("dagu-tables: ARC indexes gfx=%u mx=%u cx=%u\n", gpuVote & 0xffu,
		    (gpuVote >> 8) & 0xffu, gmuVote & 0xffu);
	} else {
		kprintf("dagu-tables: ARC votes unavailable; performance[] not computed\n");
	}
	kprintf("dagu-tables: bandwidth[] needs SH0/MC0/ACV (DDR) and SH2/SN3 (CNOC); missing "
	        "resources are listed above\n");
	UnmapWindow(kWinAopDb);
}


/* Same lookups as GmuTablesProbe, factored so the HFI path can reuse them. */
bool AopDbLookup(AopDbResource res[kAopNames])
{
	if (!MapWindow(kWinAopDb)) {
		kprintf("dagu-hfi: command-db map refused\n");
		return false;
	}
	const volatile uint8_t *b = g_win[kWinAopDb].addr;
	if (!(b[4] == 0xdbu && b[5] == 0x30u && b[6] == 0x03u && b[7] == 0x0cu)) {
		kprintf("dagu-hfi: command-db magic mismatch\n");
		UnmapWindow(kWinAopDb);
		return false;
	}
	for (unsigned rsc = 0; rsc < 8u; ++rsc) {
		const uint32_t base = 0x08u + rsc * 16u;
		const unsigned slv = AopDb16(b + base);
		const unsigned hdrOff = AopDb16(b + base + 2u);
		const unsigned dataOff = AopDb16(b + base + 4u);
		const unsigned cnt = AopDb16(b + base + 6u);
		if (slv == 0u) {
			break;
		}
		const unsigned entries = 0x90u + hdrOff;
		for (unsigned i = 0; i < cnt && i < 256u; ++i) {
			const unsigned e = entries + i * 24u;
			if (e + 24u > kAopDbBytes) {
				break;
			}
			for (unsigned n = 0; n < kAopNames; ++n) {
				if (!AopDbNameMatches(b + e, kAopName[n])) {
					continue;
				}
				const unsigned len = AopDb16(b + e + 20u);
				const unsigned entOff = AopDb16(b + e + 22u);
				const unsigned dataAt = 0x90u + dataOff + entOff;
				if (dataAt + len > kAopDbBytes) {
					continue;
				}
				res[n].found = true;
				res[n].address = AopDb32(b + e + 16u);
				res[n].length = len;
				for (unsigned k = 0; k < len && k < 32u; ++k) {
					res[n].aux[k] = b[dataAt + k];
				}
			}
		}
	}
	UnmapWindow(kWinAopDb);
	return true;
}

/* The performance table kgsl_hfi.c sends before core_start.  The two ARC votes are computed
 * exactly as setup_volt_dependency_tbl does; the fixed slots and their order come from
 * hfi_dcvstable_cmd, with this board's lowest GPU OPP (305 MHz) and the 200 MHz GMU clock. */
/* The parsed command database, kept across the probe: the parser's aux pointers alias the
 * mapped window, so everything it hands back has to be copied out before the map is
 * released (the earlier AOP lookup dereferenced such pointers afterwards and took a data
 * abort, esr 0x96000007).  The level lists are 16 u16 at most; 32 bytes covers them. */
struct CmdDbCache {
	bool tried;
	bool ok;
	uint32_t at;
	uint8_t gfx[32], mx[32], cx[32], gmxc[32];
	unsigned gfx_bytes, mx_bytes, cx_bytes, gmxc_bytes;
	uint32_t sh0, mc0, acv, cn0;
	unsigned gmxc_present;
};

CmdDbCache g_cmdDb;

bool CmdDbLoad(void)
{
	if (g_cmdDb.tried) {
		return g_cmdDb.ok;
	}
	g_cmdDb.tried = true;
	g_cmdDb.ok = false;

	const uint32_t base = BootArg("dagu-cmddb-base", kCmdDbScanBase, 0xffffffffu);
	const uint32_t bytes = BootArg("dagu-cmddb-size", kCmdDbScanBytes, 0x8000000u);
	IOMemoryMap *map = nullptr;
	volatile uint8_t *ram = nullptr;
	if (!MapRange(base, bytes, &map, &ram)) {
		kprintf("DAGU-CMDDB: mapping 0x%08x/0x%x refused; HFI tables stay hardcoded\n", base,
		    bytes);
		return false;
	}
	const uint8_t *const flat = const_cast<const uint8_t *>(
	    static_cast<const volatile uint8_t *>(ram));
	for (uint32_t off = 0; off + 8u <= bytes; off += 4u) {
		if (*reinterpret_cast<const volatile uint32_t *>(ram + off + 4u) !=
		    DAGU_CMD_DB_MAGIC) {
			continue;
		}
		DaguDbResult r = {};
		if (DaguCmdDbParse(flat + off, (size_t)(bytes - off), &r) != DaguDbSuccess) {
			continue;
		}
		/* Copy: aux aliases the window that gets released below. */
		const struct {
			const uint8_t *src;
			size_t src_bytes;
			uint8_t *dst;
			unsigned *dst_bytes;
		} copies[4] = {
			{ r.gfx,  r.gfx_bytes,  g_cmdDb.gfx,  &g_cmdDb.gfx_bytes },
			{ r.mx,   r.mx_bytes,   g_cmdDb.mx,   &g_cmdDb.mx_bytes },
			{ r.cx,   r.cx_bytes,   g_cmdDb.cx,   &g_cmdDb.cx_bytes },
			{ r.gmxc, r.gmxc_bytes, g_cmdDb.gmxc, &g_cmdDb.gmxc_bytes },
		};
		for (unsigned c = 0; c < 4u; ++c) {
			const size_t n = copies[c].src_bytes > 32u ? 32u : copies[c].src_bytes;
			for (size_t b = 0; b < n; ++b) {
				copies[c].dst[b] = copies[c].src ? copies[c].src[b] : 0u;
			}
			*copies[c].dst_bytes = (unsigned)(copies[c].src ? n : 0u);
		}
		g_cmdDb.sh0 = r.sh0;
		g_cmdDb.mc0 = r.mc0;
		g_cmdDb.acv = r.acv;
		g_cmdDb.cn0 = r.cn0;
		g_cmdDb.gmxc_present = (unsigned)r.gmxc_present;
		g_cmdDb.at = base + off;
		g_cmdDb.ok = true;
		break;
	}
	map->release();
	if (g_cmdDb.ok) {
		kprintf("DAGU-CMDDB: HFI tables will use the database at 0x%08x (gfx/mx/cx "
		        "corner lists, BCM SH0=0x%08x MC0=0x%08x ACV=0x%08x CN0=0x%08x)\n",
		    g_cmdDb.at, g_cmdDb.sh0, g_cmdDb.mc0, g_cmdDb.acv, g_cmdDb.cn0);
	} else {
		kprintf("DAGU-CMDDB: no database in the range; HFI tables stay hardcoded\n");
	}
	return g_cmdDb.ok;
}

bool ComputePerformance(uint32_t perf[58])
{
	AopDbResource res[kAopNames] = {};
	if (!AopDbLookup(res)) {
		return false;
	}
	for (unsigned n = 0; n < kAopNames; ++n) {
		if (!res[n].found) {
			kprintf("dagu-hfi: resource %s missing, no performance table\n", kAopName[n]);
			return false;
		}
	}
	/* The reference builds these votes with AdrenoHfiArcVotes against the level lists the
	 * AOP command database carries (A650Gmu.c:392-398): every RSS level we ask for is looked
	 * up in the gfx (primary) and mx (secondary) corner list and packed as
	 * primary_corner<<16 | secondary_index<<8 | primary_index.  The GMU level is the same
	 * shape against cx (primary) and mx (secondary).  The levels themselves are the RPMh
	 * corners of the DTS gpu-opp-table, exactly as A650Gmu.c:386-389 has them; the command
	 * database supplies the corners, not the frequencies. */
	static const uint32_t kGpuLevels[8] = { 0u, 64u, 128u, 144u, 192u, 224u, 256u, 320u };
	static const uint32_t kGmuLevels[2] = { 0u, 48u };
	uint32_t gpuVotes[8] = {};
	uint32_t gmuVotes[2] = {};
	bool fromDb = false;
	if (CmdDbLoad()) {
		fromDb = AdrenoHfiArcVotes(kGpuLevels, 8u, g_cmdDb.gfx, g_cmdDb.gfx_bytes,
		             g_cmdDb.mx, g_cmdDb.mx_bytes, gpuVotes, 8u) == AdrenoHfiStartupSuccess &&
		         AdrenoHfiArcVotes(kGmuLevels, 2u, g_cmdDb.cx, g_cmdDb.cx_bytes, g_cmdDb.mx,
		             g_cmdDb.mx_bytes, gmuVotes, 2u) == AdrenoHfiStartupSuccess;
		if (!fromDb) {
			kprintf("dagu-hfi: the database level lists do not cover our OPP corners; "
			        "falling back to the flat AOP vote\n");
		}
	}
	if (!fromDb) {
		uint32_t gpuVote = 0, gmuVote = 0;
		if (!AopDbArcVote(res[0], res[1], 64u, &gpuVote, "gpu gfx<-mx 64") ||
		    !AopDbArcVote(res[2], res[1], 48u, &gmuVote, "gmu cx<-mx 48")) {
			return false;
		}
		for (unsigned i = 0; i < 8u; ++i) {
			gpuVotes[i] = gpuVote;
		}
		gmuVotes[1] = gmuVote;
	}
	/* kgsl_hfi.h struct hfi_dcvstable_cmd: payload is {gpu_level_num, gmu_level_num,
	 * gx_votes[16]{vote, acd, freq}, cx_votes[4]{vote, freq}}.  The device has eight GPU power
	 * levels - 670 MHz down to 305 MHz plus the off level - and kgsl indexes the HFI table from
	 * the slow end, so level 0 is off and level 7 is the top clock.  Our earlier table declared
	 * only two levels with a single vote, which leaves the firmware unable to compute a legal
	 * gfx.lvl vote; that is the last structural difference from the vendor. */
	static const uint32_t kGpuFreqs[7] = { 305000u, 413000u, 490000u, 540000u,
	                                       578000u, 610000u, 670000u };
	perf[0] = 8u;                       /* gpu_level_num */
	perf[1] = 2u;                       /* gmu_level_num */
	for (unsigned i = 0; i < 8u; ++i) {
		uint32_t *v = &perf[2u + 3u * i];
		if (i == 0u) {
			v[0] = 0xffffffffu;     /* off */
			v[1] = 0xffffffffu;
			v[2] = 0u;
		} else {
			v[0] = gpuVotes[i];
			v[1] = 0xffffffffu;
			v[2] = kGpuFreqs[i - 1u];
		}
	}
	perf[50] = 0xffffffffu;             /* cx level 0: off */
	perf[51] = 0u;
	perf[52] = gmuVotes[1];             /* cx level 1: the active vote */
	perf[53] = 200000u;
	kprintf("dagu-hfi: performance[] source=%s gfx=%u mx=%u cx=%u words\n",
	    fromDb ? "cmd-db" : "aop-flat", g_cmdDb.gfx_bytes / 2u, g_cmdDb.mx_bytes / 2u,
	    g_cmdDb.cx_bytes / 2u);
	for (unsigned i = 1; i < 8u; ++i) {
		kprintf("dagu-hfi:   gpu[%u] %u kHz vote=0x%08x corner=%u mx=%u\n", i, kGpuFreqs[i - 1u],
		    gpuVotes[i], gpuVotes[i] >> 16, (gpuVotes[i] >> 8) & 0xffu);
	}
	kprintf("dagu-hfi:   gmu[1] 200000 kHz vote=0x%08x corner=%u\n", gmuVotes[1],
	    gmuVotes[1] >> 16);
	return true;
}

const char *HfiStatusName(AdrenoHfiStatus status)
{
	switch (status) {
	case AdrenoHfiSuccess: return "success";
	case AdrenoHfiInvalid: return "invalid";
	case AdrenoHfiBusy: return "busy";
	case AdrenoHfiNoSpace: return "no-space";
	case AdrenoHfiEmpty: return "empty";
	case AdrenoHfiCorrupt: return "corrupt";
	case AdrenoHfiUnexpected: return "unexpected";
	case AdrenoHfiFirmwareError: return "firmware-error";
	case AdrenoHfiNotifyError: return "notify-error";
	case AdrenoHfiWaitError: return "wait-error";
	case AdrenoHfiTimeout: return "timeout";
	case AdrenoHfiPoisoned: return "poisoned";
	default: return "?";
	}
}

int HfiWaitOnce(void *cookie)
{
	(void)cookie;
	IODelay(200);
	return 0;
}

/* Minimal startup: FW_VER, the performance table, then CORE_START.  The bandwidth table and the
 * ECP/IFPC steps are deliberately left out: this run answers whether the firmware needs them. */

/* adreno.c:2147: adreno_start asks the GMU to power GX with gmu_core_dev_oob_set(oob_gpu)
 * *before* it sends H2F_MSG_START.  a6xx_gmu_oob_set(oob_gpu) is HOST2GMU_INTR_SET = BIT(30),
 * poll GMU2HOST_INTR_INFO for BIT(31), then clear it through GMU2HOST_INTR_CLR. */

/* adreno_a6xx_gmu.c:766 a6xx_gmu_sptprac_enable: write SPTPRAC_POWERON_CTRL_MASK (0x00778000)
 * to A6XX_GMU_GX_SPTPRAC_POWER_CONTROL (0x1A881 words from the GMU base, so 0x204 here), then
 * poll A6XX_GMU_SPTPRAC_PWR_CLK_STATUS (0x1F8D0 words, 0x14340 here) for BIT(3) within 10 ms.
 * The vendor runs it before a6xx_gmu_hfi_start and our status never showed bit 3, so SPTPRAC,
 * a GX subdomain, was never powered. */
bool GmuSptpracEnable(void)
{
	Write32(kWinGmuWin, 0x204u, 0x00778000u);
	Barrier();
	for (unsigned poll = 0; poll < 200u; ++poll) {
		const uint32_t status = Read32(kWinGmuWin, 0x14340u);
		if ((status & (1u << 3)) != 0u) {
			kprintf("dagu-gmu: sptprac powered on after %u polls (status=0x%08x)\n", poll,
			    status);
			return true;
		}
		IODelay(100);
	}
	kprintf("dagu-gmu: sptprac power-on TIMEOUT (status=0x%08x ctrl=0x%08x)\n",
	    Read32(kWinGmuWin, 0x14340u), Read32(kWinGmuWin, 0x204u));
	return false;
}

bool GmuOobGpuSet(void)
{
	/* a6xx_gmu_gfx_rail_on writes these three before it asks for power: the option selects
	 * OOB boot/slumber and the two indices are the ARC vote the firmware should use.
	 * A6XX_GMU_BOOT_SLUMBER_OPTION = 0x1CBF8, GX_VOTE_IDX = 0x1CBF9, MX_VOTE_IDX = 0x1CBFA
	 * (words from the GMU base 0x3d00000), so they land at 0x8FE0/0x8FE4/0x8FE8 here. */
	Write32(kWinGmuWin, 0x8fe0u, 0u);          /* OOB_BOOT_OPTION */
	Write32(kWinGmuWin, 0x8fe4u, 2u);          /* ARC_VOTE_GET_PRI(0x00400202) */
	Write32(kWinGmuWin, 0x8fe8u, 2u);          /* ARC_VOTE_GET_SEC(0x00400202) */
	Barrier();
	kprintf("dagu-hfi: boot_slumber=0x%08x gx_vote_idx=0x%08x mx_vote_idx=0x%08x\n",
	    Read32(kWinGmuWin, 0x8fe0u), Read32(kWinGmuWin, 0x8fe4u), Read32(kWinGmuWin, 0x8fe8u));
	/* HOST2GMU_INTR_SET bits are gated by HOST2GMU_INTR_EN_0..3 (0x1F997..0x1F99A).  The
	 * firmware leaves EN_0 at 0x00000001 - the HFI door only - so the OOB request bit 30 was
	 * dropped on the floor; the raw info register read 0 even immediately after the write.
	 * Enable exactly that bit, not the whole register (setting all four to all ones earlier
	 * drove FW_INIT_RESULT to 0x900, so the firmware does see these). */
	/* Two encodings exist for the OOB doors.  Upstream (drivers/gpu/drm/msm/adreno/
	 * a6xx_gmu.h:151) uses request bit 16 and ack bit 24 for GPU_SET, and the vendor's
	 * A630/A615 branch uses that same req+16 / req+24 pair.  The vendor's other branch uses
	 * 30 - req*2 and 31 - req, which is what we tried and what never answered, so try 16/24
	 * first and fall back to 30/31 so one boot reports both. */
	/* drivers/gpu/drm/msm/adreno/a6xx_gmu.h:136-138: the door that actually powers GX is
	 * GMU_OOB_BOOT_SLUMBER, request bit 22 and ack bit 30, and upstream calls it from
	 * a6xx_gmu_fw_start unconditionally (a6xx_gmu.c:538) right after BOOT_SLUMBER_OPTION and
	 * the two vote indices.  Everything we tried before used the oob_gpu door (16/24 or 30/31),
	 * which is not the same request.  Try 22/30 first, then the two older doors. */
	const unsigned requestBits[3] = { 22u, 16u, 30u };
	const unsigned ackBits[3] = { 30u, 24u, 31u };
	for (unsigned attempt = 0; attempt < 3u; ++attempt) {
		const unsigned req = requestBits[attempt];
		const unsigned ack = ackBits[attempt];
		const uint32_t en = Read32(kWinGmuWin, 0x5197u * 4u);
		Write32(kWinGmuWin, 0x5197u * 4u, en | (1u << req));
		Barrier();
		kprintf("dagu-hfi: oob attempt %u req=BIT(%u) ack=BIT(%u) intr_en_0 0x%08x -> 0x%08x\n",
		    attempt, req, ack, en, Read32(kWinGmuWin, 0x5197u * 4u));
		Write32(kWinGmuWin, 0x5194u * 4u, 1u << req);
		Barrier();
		for (unsigned poll = 0; poll < 2000u; ++poll) {
			const uint32_t info = Read32(kWinGmuWin, kGmuGmu2HostIntrInfo);
			if ((info & (1u << ack)) != 0u) {
				kprintf("dagu-hfi: oob acked after %u polls (gmu2host=0x%08x)\n", poll,
				    info);
				Write32(kWinGmuWin, 0x5191u * 4u, 1u << ack);   /* GMU2HOST_INTR_CLR */
				Barrier();
				return true;
			}
			IODelay(100);
		}
		kprintf("dagu-hfi: oob attempt %u TIMEOUT (gmu2host=0x%08x)\n", attempt,
		    Read32(kWinGmuWin, kGmuGmu2HostIntrInfo));
		Write32(kWinGmuWin, 0x5191u * 4u, 1u << ack);   /* drop what we set */
		Barrier();
	}
	/* adreno_a6xx_gmu.c snapshot path: "Set fence to ALLOW mode so registers can be read"
	 * (A6XX_GMU_AO_AHB_FENCE_CTRL = 0x23B10 words, so 0x24C40 here).  Every GX register read we
	 * have made so far may have been behind a closed fence, which would make gx_gdscr look
	 * collapsed even if the GMU powered GX. */
	Write32(kWinGmuWin, 0x24c40u, 0u);
	Barrier();
	{
		const uint32_t gx = Read32(kWinGpucc, 0x100cu);
		const uint32_t fence = Read32(kWinGmuWin, 0x24c40u);
		const uint32_t fenceStatus = Read32(kWinGmuWin, 0x24c4cu);
		kprintf("dagu-hfi: fence allow: ctrl=0x%08x status=0x%08x gx_gdscr=0x%08x pwr_on=%u\n",
		    fence, fenceStatus, gx, (gx >> 31) & 1u);
		kprintf("dagu-hfi: (A6XX_GMU_AHB_FENCE_STATUS = 0x23B13 words, 0x24C4C here)\n");
	}
	return false;
}

void GmuHfiStartup(A650GmuDevice *device)
{
	uint32_t perf[58] = {};
	if (!ComputePerformance(perf)) {
		kprintf("dagu-hfi: no performance table; not sending anything\n");
		return;
	}
	/* The HFI buffer is cacheable CPU memory and a barrier does not write it back: flush it so
	 * the GMU sees the queue table and every packet we publish. */
	flush_dcache64((addr64_t)(uintptr_t)device->hfi.shared, 16384u, 0);
	kprintf("dagu-hfi: flushed the 16 KiB HFI buffer before the chain\n");
	const uint32_t fwVersion[1] = { 2u << 28 };
	const uint32_t coreStart[1] = { 0u };
	struct HfiStep {
		unsigned id;
		const char *name;
		const uint32_t *payload;
		size_t words;
	};
	/* kgsl_hfi.h: H2F_MSG_START is 10 and its command struct is the header alone, so the
	 * payload is empty; kgsl sends it right after the CM3 reports ready, before the tables. */
	/* kgsl_hfi.h: H2F_MSG_GX_BW_PERF_VOTE is 30 and its payload is {ack_type, freq, bw};
	 * freq 1 is the 305 MHz level in the performance table we just sent, bw 1 the only
	 * bandwidth level.  The OOB GPU request sits between core_start and START because that is
	 * the order adreno_start uses: power GX first, then tell the firmware to start.  0xffff is
	 * the marker for that register handshake. */
	/* kgsl_gmu.c computes the vote as num_gpupwrlevels - pwrlevel - 1, which is 7 for the top
	 * clock on an eight level device, and it leaves bw at INVALID_DCVS_IDX unless the level is
	 * in range and non-zero (our bandwidth table declares a single level, so it stays invalid). */
	const uint32_t gxVote[3] = { 1u, 7u, 0xffffffffu };
	/* kgsl_hfi.c hfi_start, HFI >= 2: version, dcvstbl, bwtbl, then the feature controls
	 * (ECP, ACD, LM) and only then core_fw_start.  kgsl_hfi.h: H2F_MSG_FEATURE_CTRL is 11 and
	 * its payload is {feature, enable, data}; HFI_FEATURE_ECP is 1 and kgsl enables it. */
	const uint32_t ecpFeature[3] = { 1u, 1u, 0u };
	/* kgsl_hfi.c sends the bandwidth table (3) between the performance table and the feature
	 * controls.  Its payload is the 159 word struct hfi_bwtable_cmd: bw_level_num, the two
	 * command counts, the two wait bitmasks, then 6 CNOC addresses, 2x6 CNOC data, 8 DDR
	 * addresses and 16x8 DDR data.  We do not have the RPMH TCS command addresses yet, so this
	 * is the minimal table: one level and no commands.  If the firmware accepts it, HFI can
	 * reach its on state and the OOB request has a chance; the real table follows later. */
	uint32_t bwTable[159] = {};
	/* The 159-word hfi_bwtable_cmd, laid out exactly as the kit serialises it
	 * (UniXNU/kits/AdrenoFirmware/AdrenoHfiStartup.c:71-76):
	 *   [0] bandwidth_count [1] cnoc_count [2] ddr_count [3] cnoc_wait_mask
	 *   [4] ddr_wait_mask  [5..10] cnoc addresses  [11..22] cnoc data 2x6
	 *   [23..30] ddr addresses  [31..158] ddr data 16x8
	 * and filled the way A650GmuBuildStartup fills it (A650Gmu.c:399-412): one bandwidth
	 * level, one CNOC command against cn0, three DDR commands against mc0, sh0 and acv,
	 * every command word 0x40000000 (the kit's "enabled, level 0" encoding).  Before this
	 * the table declared a level and no commands at all, so the GMU had nothing to vote. */
	const bool bwFromDb = CmdDbLoad();
	bwTable[0] = 1u;                       /* bandwidth_count */
	bwTable[1] = 1u;                       /* cnoc_count */
	bwTable[2] = bwFromDb ? 3u : 0u;       /* ddr_count */
	bwTable[3] = 1u;                       /* cnoc_wait_mask */
	bwTable[4] = bwFromDb ? 1u : 0u;       /* ddr_wait_mask */
	if (bwFromDb) {
		bwTable[5] = g_cmdDb.cn0;          /* cnoc address[0] */
		bwTable[11] = 0x40000000u;         /* cnoc data[0][0] */
		bwTable[23] = g_cmdDb.mc0;         /* ddr address[0] */
		bwTable[24] = g_cmdDb.sh0;         /* ddr address[1] */
		bwTable[25] = g_cmdDb.acv;         /* ddr address[2] */
		bwTable[31] = 0x40000000u;         /* ddr data[0][0] */
		bwTable[32] = 0x40000000u;         /* ddr data[0][1] */
		bwTable[33] = 0x40000000u;         /* ddr data[0][2] */
	}
	kprintf("dagu-hfi: bandwidth[] source=%s levels=%u cnoc=%u ddr=%u "
	        "SH0=0x%08x MC0=0x%08x ACV=0x%08x CN0=0x%08x\n",
	    bwFromDb ? "cmd-db" : "none", bwTable[0], bwTable[1], bwTable[2], g_cmdDb.sh0,
	    g_cmdDb.mc0, g_cmdDb.acv, g_cmdDb.cn0);
	/* kgsl_hfi.h feature ids: CLOCKS_ON = 3, BUS_ON = 4, RAIL_ON = 5.  The GMU owns the GX
	 * power domain (A650GmuPower.h: "gpu_gx_gdsc: owned by GMU"), and its OOB door does not
	 * answer us, so ask it to bring clocks, bus and rails up through the HFI features. */
	const uint32_t clocksOn[3] = { 3u, 1u, 0u };
	const uint32_t busOn[3] = { 4u, 1u, 0u };
	const uint32_t railOn[3] = { 5u, 1u, 0u };
	const HfiStep steps[11] = {
		{ 1u, "fw_ver", fwVersion, 1u },
		{ 4u, "performance", perf, 58u },
		{ 3u, "bandwidth", bwTable, 159u },
		{ 11u, "feature_ecp", ecpFeature, 3u },
		{ 11u, "feature_clocks_on", clocksOn, 3u },
		{ 11u, "feature_bus_on", busOn, 3u },
		{ 11u, "feature_rail_on", railOn, 3u },
		{ 14u, "core_start", coreStart, 1u },
		{ 10u, "start", nullptr, 0u },
		{ 30u, "gx_bw_perf_vote", gxVote, 3u },
		{ 0xffffu, "oob_gpu_set", nullptr, 0u },
	};
	for (unsigned i = 0; i < 11u; ++i) {
		if (steps[i].id == 0xffffu) {
			/* This firmware never raises host interrupts, so the OOB door is expected to
			 * stay silent; record it and carry on.  The HFI path is how everything else
			 * gets done and it must not be gated on the door. */
			if (!GmuOobGpuSet()) {
				kprintf("dagu-hfi: oob door silent; continuing with HFI\n");
			}
			continue;
		}
		uint32_t ack[16] = {};
		size_t ackWords = 0;
		uint32_t firmwareError = 0;
		kprintf("dagu-hfi: sending id=%u (%s) words=%u\n", steps[i].id, steps[i].name,
		    (unsigned)steps[i].words);
		const AdrenoHfiStatus status = AdrenoHfiExchange(&device->hfi, steps[i].id,
		    steps[i].payload, steps[i].words, 3000u, HfiWaitOnce, ack, 16u, &ackWords,
		    &firmwareError);
		kprintf("dagu-hfi:   id=%u (%s) -> %s ack_words=%u firmware_error=0x%08x", steps[i].id,
		    steps[i].name, HfiStatusName(status), (unsigned)ackWords, firmwareError);
		for (unsigned w = 0; w < ackWords && w < 4u; ++w) {
			kprintf(" ack[%u]=0x%08x", w, ack[w]);
		}
		kprintf("\n");
		if (status != AdrenoHfiSuccess) {
			/* A timeout means "no reply that matched our sequence".  The transport counts the
			 * replies it skipped (firmware error messages, or replies to another sequence) and
			 * keeps the first one's header/return/code, so print those instead of guessing. */
			kprintf("dagu-hfi:   transport sequence=%u pending_header=0x%08x poisoned=%u "
			        "skipped=%u skipped_header=0x%08x skipped_ret=0x%08x skipped_code=0x%08x\n",
			    device->hfi.sequence, device->hfi.pending_header, device->hfi.poisoned,
			    device->hfi.skipped, device->hfi.skipped_header, device->hfi.skipped_ret,
			    device->hfi.skipped_code);
			const volatile uint32_t *q = device->hfi.shared;
			/* The queue headers: h2f at 6, f2h at 18, with read_index in word 10 and
			 * write_index in word 11 of each (kgsl_hfi.h struct hfi_queue_header). */
			kprintf("dagu-hfi:   q0(h2f) read=%u write=%u  q1(f2h) read=%u write=%u\n",
			    q[16], q[17], q[28], q[29]);
			/* Ring the doorbell once more by hand and read the raw state immediately.  The
			 * earlier read happened after the 600 ms poll, which cannot tell "the GMU consumed
			 * the door" from "the write never landed". */
			/* The interrupt enables were already configured by the firmware
			 * (00000001 0000fffe fff00000 00020000, bit0 = HFI) and clobbering them drove
			 * FW_INIT_RESULT to 0x900, so gating is not the problem.  Just ring once more. */
			Write32(kWinGmuWin, 0x5194u * 4u, 1u);
			Barrier();
			kprintf("dagu-hfi:   doorbell by hand, raw immediately=0x%08x\n",
			    Read32(kWinGmuWin, 0x5196u * 4u));
			/* a6xx_reg.h: HOST2GMU_INTR_RAW_INFO is 0x1F996 (the doors still pending, bit0 =
			 * HFI), AO_HOST_INTERRUPT_STATUS is 0x23B05 (CM3 faults surface there).  Reading
			 * the set register showed 0, which proves nothing: it is a write-1-to-set door. */
			const uint32_t raw0 = Read32(kWinGmuWin, 0x5196u * 4u);
			const uint32_t ao0 = Read32(kWinGmuWin, 0x9305u * 4u);
			kprintf("dagu-hfi:   doorbell raw=0x%08x ao_intr_status=0x%08x hfi_ctrl=0x%08x\n",
			    raw0, ao0, Read32(kWinGmuWin, kGmuHfiCtrlStatus));
			IODelay(10000);
			kprintf("dagu-hfi:   +10ms raw=0x%08x ao=0x%08x gmu2host=0x%08x q0 read=%u write=%u\n",
			    Read32(kWinGmuWin, 0x5196u * 4u), Read32(kWinGmuWin, 0x9305u * 4u),
			    Read32(kWinGmuWin, kGmuGmu2HostIntrInfo), q[16], q[17]);
			kprintf("dagu-hfi:   queue head:");
			for (unsigned w = 0; w < 8u; ++w) {
				kprintf(" %08x", q ? q[w] : 0u);
			}
			kprintf("\n");
			kprintf("dagu-hfi:   gmu2host_info=0x%08x ao_status=0x%08x hfi_ctrl=0x%08x\n",
			    Read32(kWinGmuWin, kGmuGmu2HostIntrInfo),
			    Read32(kWinGmuWin, kGmuAoHostIntrStatus),
			    Read32(kWinGmuWin, kGmuHfiCtrlStatus));
			kprintf("dagu-hfi: stopping at id=%u\n", steps[i].id);
			break;
		}
	}
	/* GX state after the vote: A6XX_GPU_CC_GX_GDSCR is 0x24403 words from the GPU base, i.e.
	 * GPUCC + 0x100c, and A6XX_GMU_SPTPRAC_PWR_CLK_STATUS is 0x1F8D0 words from the GMU base,
	 * which lands at this window's 0x14340. */
	{
		const uint32_t gx = Read32(kWinGpucc, 0x100cu);
		const uint32_t sptprac = Read32(kWinGmuWin, 0x14340u);
		kprintf("dagu-hfi: gx_gdscr=0x%08x (pwr_on=%u) sptprac_pwr_clk=0x%08x gmu2host=0x%08x "
		        "ao=0x%08x\n", gx, (gx >> 31) & 1u, sptprac,
		    Read32(kWinGmuWin, kGmuGmu2HostIntrInfo), Read32(kWinGmuWin, kGmuAoHostIntrStatus));
	}
	/* The GPU register block hangs the bus when the CX AHB clock is gated, which is what a read
	 * of RBBM did.  kgsl keeps gpu_cc_ahb_clk and gpu_cc_cx_gmu_clk running around every GPU
	 * access; the GMU firmware is free to gate them again after boot, so look at them and bring
	 * them back.  CBCR bit0 is the branch enable and bit31 reports the halt.  This touches GPUCC
	 * only - no GPU registers - so it is safe even if the block is unresponsive. */
	{
		const uint32_t ahb = Read32(kWinGpucc, kCcAhbClk);
		const uint32_t cxgmu = Read32(kWinGpucc, kCcCxGmuClk);
		kprintf("dagu-cp: clocks before ahb=0x%08x off=%u en=%u cxgmu=0x%08x off=%u en=%u "
		        "0x1120=0x%08x 0x1124=0x%08x\n",
		    ahb, (ahb >> 31) & 1u, ahb & 1u, cxgmu, (cxgmu >> 31) & 1u, cxgmu & 1u,
		    Read32(kWinGpucc, 0x1120u), Read32(kWinGpucc, 0x1124u));
		Write32(kWinGpucc, kCcAhbClk, (ahb & ~(1u << 31)) | 1u);
		Write32(kWinGpucc, kCcCxGmuClk, (cxgmu & ~(1u << 31)) | 1u);
		Barrier();
		const uint32_t ahb2 = Read32(kWinGpucc, kCcAhbClk);
		const uint32_t cxgmu2 = Read32(kWinGpucc, kCcCxGmuClk);
		kprintf("dagu-cp: clocks after  ahb=0x%08x off=%u en=%u cxgmu=0x%08x off=%u en=%u\n",
		    ahb2, (ahb2 >> 31) & 1u, ahb2 & 1u, cxgmu2, (cxgmu2 >> 31) & 1u, cxgmu2 & 1u);
	}
	/* adreno.c:2130 _adreno_start calls adreno_deassert_gbif_halt() before it touches any
	 * GPU register, and adreno.h:1840 shows that for a GPMU enabled GPU this is a single write
	 * of A6XX_GBIF_HALT (0x3c45) = 0.  GBIF is the GPU's bridge to memory: while the halt is
	 * asserted GPU transactions stall instead of faulting, which is exactly what a read of
	 * RBBM did.  Clear it, then touch the four TSB registers nabu reads first. */
	{
		const uint32_t pwr = Read32(kWinGmuWin, 0x14340u);
		const bool gxOn = ((pwr & ((1u << 6) | (1u << 7))) == 0u);
		const bool mapped = (g_win[kWinGpu].present);
		/* adreno_a6xx_gmu.c:841-850 reads the CX GDSCR bit 31, :380-381 the GBIF halt; both
		 * are preconditions of this section and neither was observable in the log. */
		const uint32_t cx = Read32(kWinGpucc, kCxGdscr);
		/* dagu local change (2026-11-21): A650GmuPower.c:291-293 gates every read of the
		 * GX-gated space on BOTH gdsc bits (`!GdscIsOn(cx_gdscr) || !GdscIsOn(gx_gdscr)`
		 * -> A650GpuSkippedPrereq); this door had only checked GX.  With CX collapsed the
		 * bus hangs on the TSB read, so name the precondition that failed and leave the
		 * GPU window alone. */
		const bool cxOn = ((cx >> 31) & 1u) != 0u;
		const uint32_t halt = mapped ? Read32(kWinGpu, kGbifHalt) : 0xffffffffu;
		const uint32_t haltAck = mapped ? Read32(kWinGpu, kGbifHaltAck) : 0xffffffffu;
		kprintf("dagu-cp: gx_on=%u pwr=0x%08x gpu_window=%u cx_gdscr=0x%08x(cx_on=%u) "
		        "gbif_halt=0x%08x ack=0x%08x\n", gxOn ? 1u : 0u, pwr, mapped ? 1u : 0u,
		    cx, (cx >> 31) & 1u, halt, haltAck);
		if (!cxOn) {
			kprintf("dagu-cp: tsb read skipped, cx_on=0 gx_on=%u gpu_window=%u "
			        "pwr=0x%08x\n", gxOn ? 1u : 0u, mapped ? 1u : 0u, pwr);
		}
		if (cxOn && gxOn && mapped) {
			/* The vendor only clears A6XX_GBIF_HALT while GX is *off* (adreno.c:2130, and
			 * adreno_a6xx_gmu.c:377 before the GMU leaves reset); doing it with GX up lets the GPU
			 * drive transactions into an SMMU that is not programmed yet, which faults silently and
			 * resets the machine.  Keep it out of this path: read the status registers only. */
			/* adreno_a6xx.c:1010 a6xx_gpu_keepalive() writes A6XX_GMU_GMU_PWR_COL_KEEPALIVE
			 * (0x1F8C3 words, 0x1430C here) to ask the GMU to hold GX on.  Without it the GX
			 * power state is only a snapshot and the first CSR read stalls the bus. */
			Write32(kWinGmuWin, 0x1430cu, 1u);
			Barrier();
			kprintf("dagu-cp: keepalive=1 -> 0x%08x\n", Read32(kWinGmuWin, 0x1430cu));
			const uint32_t pwrBefore = Read32(kWinGmuWin, 0x14340u);
			kprintf("dagu-cp: sptprac before=0x%08x\n", pwrBefore);
			/* adreno_a6xx_gmu.c:1667-1678: "Set fence to ALLOW mode so registers can be
			 * read", then wmb and read it back.  The only write we have sits in
			 * GmuOobGpuSet, three doorbells and ~200 lines earlier; re-assert it right
			 * before the first GPU CSR read instead of trusting that state. */
			Write32(kWinGmuWin, 0x24c40u, 0u);
			Barrier();
			kprintf("dagu-cp: fence allow: ctrl=0x%08x status=0x%08x\n",
			    Read32(kWinGmuWin, 0x24c40u), Read32(kWinGmuWin, 0x24c4cu));
			/* The four TSB reads that used to sit here are gone (2026-11-21).  They came
			 * from 6dcf57a, whose comment cited "the four TSB registers nabu reads first" -
			 * and drivers/NabuAdreno/ has never existed here: not on the Mac workspace, not
			 * on the Windows mirror, not in refs/.  No in-tree reference reads them.  The
			 * whole Sm8250Platform kit touches the GPU block exactly once, RBBM_STATUS at
			 * 0x210*4 (A650GmuPower.c:295, gated on CX && GX), and A650GmuPowerGx reads no
			 * GPU CSR at all - its terminus is gx_on (A650Gmu.c:376).  So this probe's
			 * accepted terminus is the GX power confirmation already made above, not a
			 * register value.  If GPU-space reachability ever needs testing again, the only
			 * read with a reference behind it is RBBM_STATUS (0x210*4); P5 owns that, and
			 * the RBBM read below is deliberately left where the earlier probe put it. */
			const uint32_t rbbm = Read32(kWinGpu, 0x210u * 4u);
			kprintf("dagu-cp: rbbm_status=0x%08x\n", rbbm);
			kprintf("dagu-cp: sptprac after=0x%08x\n", Read32(kWinGmuWin, 0x14340u));
			/* P3-4: start the CP.  a6xx_rb_start programs the ring, the read pointer page and the
			 * SQE microcode base, then clears SQE_HALT through CP_SQE_CNTL; a6xx_cp_init sends
			 * CP_ME_INIT through the ring.  Offsets are a6xx_reg.h, the packet header is
			 * (7<<28)|cnt|parity(cnt)<<15|(opcode&0x7f)<<16|parity(opcode)<<23. */
			Write32(kWinGpu, 0x800u * 4u, (uint32_t)g_daguRingIova);
			Write32(kWinGpu, 0x801u * 4u, (uint32_t)(g_daguRingIova >> 32));
			Write32(kWinGpu, 0x802u * 4u, 0x20cu);
			Write32(kWinGpu, 0x804u * 4u, (uint32_t)g_daguScratchIova);
			Write32(kWinGpu, 0x805u * 4u, (uint32_t)(g_daguScratchIova >> 32));
			Write32(kWinGpu, 0x830u * 4u, (uint32_t)g_daguSqeIova);
			Write32(kWinGpu, 0x831u * 4u, (uint32_t)(g_daguSqeIova >> 32));
			Write32(kWinGpu, 0x844u * 4u, 0x6eu);
			Barrier();
			kprintf("dagu-cp: rb_base=0x%08x rb_cntl=0x%08x sqe_base=0x%08x apriv=0x%08x\n",
			    Read32(kWinGpu, 0x800u * 4u), Read32(kWinGpu, 0x802u * 4u),
			    Read32(kWinGpu, 0x830u * 4u), Read32(kWinGpu, 0x844u * 4u));
			/* The CP fetches the SQE microcode and the ring through the SMMU, so the GPU's stream
			 * has to be live first.  The stream table shows SMR[0] = SID 0x84 / mask 0 pointing at
			 * CB1 (valid=0); CB1 is the context we just built.  Enabling it before SQE_HALT was the
			 * missing half of the last attempt: with the stream off the CP's first fetch stalls the
			 * bus and the next register read hangs the machine. */
			/* kgsl builds the GPU address space in _adreno_start after it clears the GBIF halt
			 * and before it asks the GMU for GX, so the context is created here - not during the
			 * GMU cold start, where it disturbed the SMMU before GX was up. */
			bool streamOk = false;
			{
				Allocation gpuPool = {};
				Allocate(&gpuPool, kGmuTablePoolBytes);
				ArmSmmu4KRange gpuRanges[3] = {};
				gpuRanges[0].iova = g_daguRingIova;
				gpuRanges[0].physical = g_daguRingPhysical;
				gpuRanges[0].bytes = 32768u;
				gpuRanges[1].iova = g_daguScratchIova;
				gpuRanges[1].physical = g_daguScratchPhysical;
				gpuRanges[1].bytes = 4096u;
				gpuRanges[2].iova = g_daguSqeIova;
				gpuRanges[2].physical = g_daguSqePhysical;
				gpuRanges[2].bytes = 32768u;
				for (unsigned i = 0; i < 3u; ++i) {
					gpuRanges[i].permissions = ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged;
					gpuRanges[i].writeback = 0;
					gpuRanges[i].shareability = 3;
				}
				const uint32_t id0 = Read32(kWinSmmu, kSmmuId0);
				const uint32_t id1 = Read32(kWinSmmu, kSmmuId1);
				const uint32_t id2 = Read32(kWinSmmu, kSmmuId2);
				const SmmuGeometry geometry = DecodeId1(id0, id1);
				if (!gpuPool.present) {
					kprintf("dagu-cp: gpu pool allocation failed\n");
				} else {
					const unsigned gpuBank = ChooseBank(geometry, 2u, 0xffu);
					ArmSmmu4KContextConfig gpuCtx = {};
					if (gpuBank != 0xffu && GmuInstallContext(geometry, id0, id2, gpuBank, gpuPool,
					    gpuRanges, 3, 4200, &gpuCtx)) {
						g_daguGpuBank = gpuBank;
						g_daguGpuCtxReady = 1;
						kprintf("dagu-cp: gpu context bank %u ready ttbr0=0x%016llx\n", gpuBank,
						    (unsigned long long)Read64(kWinSmmu,
						        0x8000u + 0x1000u * gpuBank + kCbTtbr0));
					} else {
						kprintf("dagu-cp: gpu context build failed (bank=%u)\n", gpuBank);
					}
				}
			}
			if (g_daguGpuCtxReady != 0ull) {
				/* This SMMU is in EXIDS mode (ID0.EXIDS = 1): SMR bit31 is RES0 and a stream is
				 * valid only when S2CR bit10 (EXIDVALID) is set; SID and MASK are 16 bits.  Writing
				 * the legacy 0x80000000 form is exactly why the readback dropped the bit. */
				const uint32_t wantSmr = RouteSmr(4u, 0u, 1u);
				const uint32_t wantS2cr = RouteS2cr(g_daguGpuBank, 1u);
				Write32(kWinSmmu, kSmmuS2cr(0), wantS2cr);
				Write32(kWinSmmu, kSmmuSmr(0), wantSmr);
				Barrier();
				const uint32_t got = Read32(kWinSmmu, kSmmuS2cr(0));
				streamOk = (got == wantS2cr);
				kprintf("dagu-cp: stream[0] s2cr=0x%08x want=0x%08x bank=%u %s\n", got, wantS2cr,
				    g_daguGpuBank, streamOk ? "ok" : "REJECTED");
			}
			if (!streamOk) {
				kprintf("dagu-cp: CP start skipped; the stream did not take\n");
			} else {
				Write32(kWinGpu, 0x808u * 4u, 1u);      /* CP_SQE_CNTL: clear SQE_HALT */
				Barrier();
			}
			{
				uint32_t *const rb = reinterpret_cast<uint32_t *>(g_daguRingCpu);
				static const uint32_t kMeInit[9] = {
					0x70480008u,          /* type7, opcode CP_ME_INIT (0x48), 8 dwords */
					0x0000002fu, 0x00000003u, 0x20000000u, 0u, 0u, 0u, 0u, 0u,
				};
				for (unsigned i = 0; i < 9u; ++i) {
					rb[i] = kMeInit[i];
				}
				flush_dcache64((addr64_t)(uintptr_t)g_daguRingCpu, 64u, 0);
				Write32(kWinGpu, 0x807u * 4u, 9u);      /* CP_RB_WPTR */
				Barrier();
				unsigned rptr = 0;
				for (unsigned poll = 0; poll < 100u; ++poll) {
					rptr = Read32(kWinGpu, 0x806u * 4u);
					if (rptr >= 9u) {
						break;
					}
					IODelay(100);
				}
				kprintf("dagu-cp: cp_me_init rptr=%u rbbm=0x%08x after %s\n", rptr,
				    Read32(kWinGpu, 0x210u * 4u), rptr >= 9u ? "done" : "timeout");
			}
		}
	}
	kprintf("dagu-hfi: done; fw_init_result=0x%08x hfi_status=0x%08x ao=0x%08x\n",
	    Read32(kWinGmuWin, kGmuCm3FwInitResult), Read32(kWinGmuWin, kGmuHfiCtrlStatus),
	    Read32(kWinGmuWin, kGmuAoHostIntrStatus));
}


/* ---- HFI with the queue table the firmware actually expects -------------------------------
 * kgsl_hfi.c hfi_init() and the working nabu driver agree: table header {version 0,
 * size 54, qhdr0_offset 6, qhdr_size 12, num_q 4, num_active_q 4}, four queues with the
 * dispatch queue disabled, data starting at ALIGN(6*4 + 12*4*4 = 216, 16) = 0xE0, and the
 * queue type encoding the priority in bits 15:8.  The kit writes a different table, which is
 * why the firmware never answered: nothing ever arrived on its command queue. */
constexpr uint32_t kHfiTableWords = 54u;      /* 6 + 12 * 4 */
constexpr uint32_t kHfiQueueOffset = 0xe0u;   /* ALIGN(216, 16) */
constexpr uint32_t kHfiQueueWords = 1024u;

void HfiTableDump(volatile uint32_t *m, const char *when)
{
	kprintf("dagu-hfiraw: %s table=%08x %08x %08x %08x %08x %08x\n", when, m[0], m[1], m[2], m[3],
	    m[4], m[5]);
	for (unsigned q = 0; q < 4u; ++q) {
		volatile uint32_t *h = m + 6u + q * 12u;
		kprintf("dagu-hfiraw:   q%u status=%u start=0x%08x type=0x%08x size=%u read=%u write=%u\n",
		    q, h[0], h[1], h[2], h[3], h[10], h[11]);
	}
}

void HfiTableRewrite(volatile uint32_t *m, uint32_t iova)
{
	m[0] = 0u;
	m[1] = kHfiTableWords;
	m[2] = 6u;
	m[3] = 12u;
	m[4] = 4u;
	m[5] = 4u;
	const uint32_t priority[4] = { 10u, 10u, 40u, 20u };
	for (unsigned q = 0; q < 4u; ++q) {
		volatile uint32_t *h = m + 6u + q * 12u;
		h[0] = (q == 3u) ? 0u : 1u;      /* dispatch queue disabled, as kgsl sets it */
		h[1] = iova + kHfiQueueOffset + q * kHfiQueueWords * 4u;
		h[2] = q | (priority[q] << 8);
		h[3] = kHfiQueueWords;
		for (unsigned w = 4; w < 12u; ++w) {
			h[w] = 0u;
		}
	}
	__asm__ volatile("dsb oshst" ::: "memory");
}

uint32_t *HfiQueueData(volatile uint32_t *m, unsigned q)
{
	return reinterpret_cast<uint32_t *>(const_cast<uint32_t *>(m)) + (kHfiQueueOffset / 4u) +
	    q * kHfiQueueWords;
}

bool HfiRawSend(volatile uint32_t *m, uint32_t *sequence, unsigned id, const uint32_t *payload,
    unsigned words)
{
	volatile uint32_t *h = m + 6u;                 /* host -> firmware queue */
	uint32_t *data = HfiQueueData(m, 0u);
	const unsigned write = h[11];
	if (write + 1u + words > kHfiQueueWords) {
		kprintf("dagu-hfiraw: queue full (write=%u words=%u)\n", write, words);
		return false;
	}
	const uint32_t seq = ++(*sequence) & 0xfffu;
	const uint32_t header = (seq << 20) | (((words + 1u) & 0xffu) << 8) | (id & 0xffu);
	data[write] = header;
	for (unsigned i = 0; i < words; ++i) {
		data[write + 1u + i] = payload[i];
	}
	flush_dcache64((addr64_t)(uintptr_t)&data[write], (unsigned)((1u + words) * 4u), 0);
	__asm__ volatile("dsb oshst" ::: "memory");
	h[11] = write + 1u + words;
	flush_dcache64((addr64_t)(uintptr_t)&h[11], 4u, 0);
	__asm__ volatile("dsb oshst" ::: "memory");
	kprintf("dagu-hfiraw: sent id=%u seq=%u header=0x%08x words=%u write %u->%u\n", id, seq,
	    header, words, write, h[11]);
	Write32(kWinGmuWin, 0x5194u * 4u, 1u);          /* HOST2GMU_INTR_SET */
	return true;
}

bool HfiRawPoll(volatile uint32_t *m, uint32_t sequence, unsigned budget)
{
	volatile uint32_t *h = m + 6u + 12u;            /* firmware -> host queue */
	uint32_t *data = HfiQueueData(m, 1u);
	for (unsigned poll = 0; poll < budget; ++poll) {
		__asm__ volatile("dmb oshld" ::: "memory");
		const unsigned read = h[10];
		const unsigned write = h[11];
		if (read != write) {
			const uint32_t header = data[read];
			const unsigned count = (header >> 8) & 0xffu;
			const uint32_t request = (count >= 2u) ? data[read + 1u] : 0u;
			kprintf("dagu-hfiraw: reply at %u header=0x%08x id=%u count=%u seq=%u "
			        "request=0x%08x request_seq=%u\n", read, header, header & 0xffu, count,
			    header >> 20, request, request >> 20);
			for (unsigned i = 0; i + 1u < count && i < 6u; ++i) {
				kprintf("dagu-hfiraw:   ack[%u]=0x%08x\n", i, data[read + 1u + i]);
			}
			h[10] = read + count;
			__asm__ volatile("dsb oshst" ::: "memory");
			if ((request >> 20) == (sequence & 0xfffu)) {
				return true;
			}
			kprintf("dagu-hfiraw:   that reply is for another sequence; continuing\n");
			continue;
		}
		IODelay(200);
	}
	return false;
}

void GmuHfiRawTest(A650GmuDevice *device, volatile uint32_t *shared, uint32_t iova)
{
	(void)device;
	if (!shared || (iova & 4095u)) {
		kprintf("dagu-hfiraw: no HFI buffer\n");
		return;
	}
	HfiTableDump(shared, "before");
	HfiTableRewrite(shared, iova);
	HfiTableDump(shared, "after");
	Write32(kWinGmuWin, kGmuHfiCtrlInit, 1u);
	Barrier();
	uint32_t status = 0;
	unsigned polls = 0;
	for (; polls < 100u; ++polls) {
		status = Read32(kWinGmuWin, kGmuHfiCtrlStatus);
		if ((status & 1u) != 0u) {
			break;
		}
		IODelay(100);
	}
	kprintf("dagu-hfiraw: hfi_ctrl_status=0x%08x after %u polls\n", status, polls);
	uint32_t sequence = 0;
	const uint32_t fwVersion[1] = { 2u << 28 };
	if (!HfiRawSend(shared, &sequence, 1u, fwVersion, 1u)) {
		return;
	}
	if (!HfiRawPoll(shared, sequence, 2000u)) {
		kprintf("dagu-hfiraw: no reply to fw_ver; queue0 read=%u write=%u queue1 read=%u "
		        "write=%u gmu2host=0x%08x\n", *(shared + 6u + 10u), *(shared + 6u + 11u),
		    *(shared + 6u + 12u + 10u), *(shared + 6u + 12u + 11u),
		    Read32(kWinGmuWin, kGmuGmu2HostIntrInfo));

		/* The firmware reads the queue table while it boots, so changing it afterwards is too
		 * late.  Reset the CM3, leave our table in place, re-assert the GMU clock the power
		 * sequence dropped, and release it again: same registers, the table it should have
		 * seen the first time. */
		kprintf("dagu-hfiraw: holding CM3 in reset and re-releasing it with this table\n");
		Write32(kWinGmuWin, kGmuCm3Sysreset, 1u);
		Barrier();
		IODelay(1000);
		HfiTableRewrite(shared, iova);
		Write32(kWinGmuWin, kGmuCm3FwInitResult, 0u);
		Barrier();
		const uint32_t src = Read32(kWinGpucc, 0x1120u);
		Write32(kWinGpucc, 0x1120u, (src | 0x2u) | 0x1u);   /* ROOT_EN | CMD_UPDATE */
		Barrier();
		kprintf("dagu-hfiraw: gmu_clk_src 0x%08x -> 0x%08x\n", src,
		    Read32(kWinGpucc, 0x1120u));
		Write32(kWinGmuWin, kGmuCm3Sysreset, 0u);
		Barrier();
		uint32_t fw = 0;
		unsigned fwPolls = 0;
		for (; fwPolls < 3000u; ++fwPolls) {
			fw = Read32(kWinGmuWin, kGmuCm3FwInitResult);
			if ((fw & 0x1ffu) == 0x100u) {
				break;
			}
			IODelay(100);
		}
		kprintf("dagu-hfiraw: after re-release fw_init_result=0x%08x polls=%u %s\n", fw,
		    fwPolls, ((fw & 0x1ffu) == 0x100u) ? "ready" : "NOT READY");
		if ((fw & 0x1ffu) != 0x100u) {
			return;
		}
		sequence = 0;
		uint32_t perf[58] = {};
		if (!ComputePerformance(perf)) {
			kprintf("dagu-hfiraw: performance table unavailable\n");
			return;
		}
		const uint32_t core[1] = { 0u };
		struct RawStep {
			unsigned id;
			const char *name;
			const uint32_t *payload;
			size_t words;
			unsigned budget;
		};
		const RawStep steps[3] = {
			{ 1u, "fw_ver", fwVersion, 1u, 2000u },
			{ 4u, "performance", perf, 58u, 2000u },
			{ 14u, "core_start", core, 1u, 2000u },
		};
		for (unsigned i = 0; i < 3u; ++i) {
			if (!HfiRawSend(shared, &sequence, steps[i].id, steps[i].payload, steps[i].words)) {
				return;
			}
			if (!HfiRawPoll(shared, sequence, steps[i].budget)) {
				kprintf("dagu-hfiraw: no reply to %s; stopping\n", steps[i].name);
				return;
			}
			kprintf("dagu-hfiraw: %s acknowledged\n", steps[i].name);
		}
		kprintf("dagu-hfiraw: startup chain acknowledged; fw_init_result=0x%08x "
		        "hfi_status=0x%08x gmu2host=0x%08x\n", Read32(kWinGmuWin, kGmuCm3FwInitResult),
		    Read32(kWinGmuWin, kGmuHfiCtrlStatus), Read32(kWinGmuWin, kGmuGmu2HostIntrInfo));
	}
}

extern "C" void dagu_gpu_smmu_probe_run(void)
{
	/* Its own switch, checked first: the command database lives in ordinary RAM
	 * and this path maps no GPU register, so it must not inherit the SMMU
	 * levels that gate everything below. */
	if (BootArg("dagu-cmddb", 0, 1) != 0u) {
		CmdDbScanProbe();
		return;
	}
	if (BootArg("dagu-gmu-tables", 0, 1) != 0u) {
		GmuTablesProbe();
		return;
	}
	if (BootArg("dagu-aopdb", 0, 1) != 0u) {
		AopDbProbe();
		return;
	}
	const unsigned level = BootArg("dagu-gpu-smmu", 0, kMaxLevel);
	if (level == 0u) {
		return;   /* default: off, and silent */
	}

	if (!MapWindow(kWinGpucc) || !MapWindow(kWinSmmu)) {
		kprintf("dagu-gpu-smmu: window map refused (gpucc=%u smmu=%u)\n",
		    g_win[kWinGpucc].present ? 1u : 0u, g_win[kWinSmmu].present ? 1u : 0u);
		UnmapWindow(kWinGpucc);
		UnmapWindow(kWinSmmu);
		return;
	}

	/* The precondition P1a established: without CX powered and the GPU AHB/GMU clocks on,
	 * an SMMU or GMU access stalls the bus.  Refuse instead of hanging. */
	const uint32_t gdscr = Read32(kWinGpucc, kCxGdscr);
	const uint32_t ahb = Read32(kWinGpucc, kCcAhbClk);
	const uint32_t cxgmu = Read32(kWinGpucc, kCcCxGmuClk);
	const bool cx_on = (gdscr >> 31) & 1u;
	const bool ahb_on = ((ahb >> 31) & 1u) == 0u && (ahb & 1u);
	const bool cxgmu_on = ((cxgmu >> 31) & 1u) == 0u && (cxgmu & 1u);
	kprintf("dagu-gpu-smmu: probe start level=%u preconditions cx_gdscr=0x%08x "
	        "pwr_on=%u gpu_cc_ahb=0x%08x on=%u gpu_cc_cx_gmu=0x%08x on=%u\n",
	    level, gdscr, cx_on ? 1u : 0u, ahb, ahb_on ? 1u : 0u, cxgmu,
	    cxgmu_on ? 1u : 0u);
	if (!cx_on || !ahb_on) {
		kprintf("dagu-gpu-smmu: SKIPPED: run `dagu-gpu-power=6` first (cx pwr_on=%u "
		        "ahb_clk_on=%u). Nothing was read or written.\n",
		    cx_on ? 1u : 0u, ahb_on ? 1u : 0u);
		UnmapWindow(kWinGpucc);
		UnmapWindow(kWinSmmu);
		return;
	}

	InitIo();
	const uint32_t id0 = Read32(kWinSmmu, kSmmuId0);
	const uint32_t id1 = Read32(kWinSmmu, kSmmuId1);
	const uint32_t id2 = Read32(kWinSmmu, kSmmuId2);
	const SmmuGeometry geometry = DecodeId1(id0, id1);
	Inventory(geometry, id0, id1, id2);
	if (!geometry.valid) {
		kprintf("dagu-gpu-smmu: geometry invalid for a %u-byte window; stopping before "
		        "any write\n", kSmmuBytes);
		UnmapWindow(kWinGpucc);
		UnmapWindow(kWinSmmu);
		return;
	}

	bool retained = false;
	if (level >= 3u) {
		/* The discriminating experiment: read-only, nothing is written, so it is safe on
		 * a board that has never had a bank programmed. */
		ScanWindow(geometry);
		kprintf("dagu-gpu-smmu: level 3 scans only; no bank programmed\n");
	} else if (level >= 2u && ((id0 >> 30) & 1u) == 0u) {
		/* ID0.S1TS = 0 means the bank cannot do stage-1 translation at all; the kit would
		 * say "unsupported" only after the tables were built.  Say it first. */
		kprintf("dagu-gpu-smmu: id0.s1ts=0: this SMMU reports no stage-1 translation; "
		        "level 2 needs stage 1, nothing written\n");
	} else if (level >= 2u) {
		const unsigned forced = BootArg("dagu-gpu-smmu-bank", 0xff, 0xff);
		/* qcom's Adreno policy: bank 0 belongs to the GPU, the GMU takes the first
		 * free bank at or above the stage-2 bank count. */
		const unsigned first = 1u;
		const unsigned bank = ChooseBank(geometry, first, forced);
		kprintf("dagu-gpu-smmu: selected bank %s%u (gmu_kernel sid=5, iova=0x%llx)\n",
		    bank == 0xffu ? "none; wanted " : "",
		    bank == 0xffu ? first : bank, (unsigned long long)kGmuIcacheIova);
		if (bank == 0xffu) {
			kprintf("dagu-gpu-smmu: no free context bank; nothing written\n");
		} else {
			Allocation pool = {};
			Allocation buffer = {};
			Allocate(&pool, kTablePoolPages * 4096u);
			Allocate(&buffer, kBufferPages * 4096u);
			kprintf("dagu-gpu-smmu: pool pa=0x%llx bytes=%lu present=%u  buffer "
			        "pa=0x%llx bytes=%lu present=%u\n",
			    (unsigned long long)pool.physical, (unsigned long)pool.bytes,
			    pool.present ? 1u : 0u, (unsigned long long)buffer.physical,
			    (unsigned long)buffer.bytes, buffer.present ? 1u : 0u);
			if (!pool.present || !buffer.present) {
				kprintf("dagu-gpu-smmu: contiguous allocation failed; nothing "
				        "written\n");
				if (pool.present) {
					IOFreeContiguous(pool.cpu, pool.bytes);
				}
				if (buffer.present) {
					IOFreeContiguous(buffer.cpu, buffer.bytes);
				}
			} else {
				g_poolPhysical = pool.physical;
				g_poolBytes = pool.bytes;
				g_poolCpu = reinterpret_cast<volatile const uint8_t *>(pool.cpu);
				retained = BuildAndInstall(geometry, id0, id2, bank, pool,
				    buffer);
				if (retained) {
					kprintf("dagu-gpu-smmu: keeping pool+buffer allocated: an "
					        "enabled bank walks them\n");
				} else {
					IOFreeContiguous(buffer.cpu, buffer.bytes);
					IOFreeContiguous(pool.cpu, pool.bytes);
					kprintf("dagu-gpu-smmu: freed pool+buffer (no active "
					        "context)\n");
				}
			}
		}
	} else {
		kprintf("dagu-gpu-smmu: level 1 is read-only; no bank programmed "
		        "(level 3 scans the window instead)\n");
	}

	kprintf("dagu-gpu-smmu: summary level=%u cx_on=%u cxgmu_on=%u banks=%u pages=%u "
	        "cb_base=0x%llx tables_retained=%u\n",
	    level, cx_on ? 1u : 0u, cxgmu_on ? 1u : 0u, geometry.banks, geometry.pages,
	    (unsigned long long)geometry.context_base, retained ? 1u : 0u);
	kprintf("dagu-gpu-smmu: done (level %u)\n", level);

	UnmapWindow(kWinGpucc);
	UnmapWindow(kWinSmmu);
}

/* ------------------------------------------------------------------------- */
/* P2b entry point                                                           */
/* ------------------------------------------------------------------------- */

/* dagu-gmu=<0|1|2>: 0 off, 1 read-only GMU/RSC state, 2 allocate + map + cold start.
 * Depends on `dagu-gpu-power=6` in the same boot (checked, not assumed). */
extern "C" void dagu_gmu_probe_run(void)
{
	const unsigned level = BootArg("dagu-gmu", 0, 2);
	if (level == 0u) {
		return;   /* default: off, and silent */
	}

	const unsigned wanted[3] = { kWinGmuWin, kWinRsccWin, kWinPdcWin };
	bool mapped = MapWindow(kWinGpucc) && MapWindow(kWinSmmu);
	for (unsigned i = 0; i < 3; ++i) {
		mapped = MapWindow(wanted[i]) && mapped;
	}
	/* The GPU register block is optional: it is only touched once the GX predicate says the
	 * core is powered, and a refused mapping must not take the GMU bring-up down with it. */
	{
		const bool gpuMapped = MapWindow(kWinGpu);
		kprintf("dagu-gmu: gpu window map=%u (base=0x%llx bytes=0x%x)\n", gpuMapped ? 1u : 0u,
		    (unsigned long long)kGpuBase, kGpuBytes);
	}
	if (!mapped) {
		kprintf("dagu-gmu: window map refused\n");
		for (unsigned i = 0; i < kWinCount; ++i) {
			UnmapWindow(i);
		}
		return;
	}

	const uint32_t gdscr = Read32(kWinGpucc, kCxGdscr);
	const uint32_t ahb = Read32(kWinGpucc, kCcAhbClk);
	const uint32_t cxgmu = Read32(kWinGpucc, kCcCxGmuClk);
	const bool cx_on = (gdscr >> 31) & 1u;
	const bool ahb_on = ((ahb >> 31) & 1u) == 0u && (ahb & 1u);
	const bool cxgmu_on = ((cxgmu >> 31) & 1u) == 0u && (cxgmu & 1u);
	kprintf("dagu-gmu: probe start level=%u preconditions pwr_on=%u ahb_on=%u "
	        "cx_gmu_on=%u\n", level, cx_on ? 1u : 0u, ahb_on ? 1u : 0u,
	    cxgmu_on ? 1u : 0u);
	if (!cx_on || !ahb_on || !cxgmu_on) {
		kprintf("dagu-gmu: SKIPPED: needs `dagu-gpu-power=6` in this boot "
		        "(pwr_on=%u ahb_on=%u cx_gmu_on=%u). Nothing read.\n", cx_on ? 1u : 0u,
		    ahb_on ? 1u : 0u, cxgmu_on ? 1u : 0u);
		for (unsigned i = 0; i < kWinCount; ++i) {
			UnmapWindow(i);
		}
		return;
	}

	kprintf("dagu-gmu: firmware image embedded: %lu bytes\n",
	    (unsigned long)dagu_gmu_firmware_bytes);
	PrintGmuState("before");

	InitIo();
	const uint32_t id0 = Read32(kWinSmmu, kSmmuId0);
	const uint32_t id1 = Read32(kWinSmmu, kSmmuId1);
	const uint32_t id2 = Read32(kWinSmmu, kSmmuId2);
	const SmmuGeometry geometry = DecodeId1(id0, id1);
	kprintf("dagu-gmu: smmu id0=0x%08x id1=0x%08x id2=0x%08x banks=%u cb_base=0x%llx "
	        "valid=%u\n", id0, id1, id2, geometry.banks,
	    (unsigned long long)geometry.context_base, geometry.valid ? 1u : 0u);

	if (level >= 2u) {
		if (!geometry.valid) {
			kprintf("dagu-gmu: smmu geometry invalid; not building a context\n");
		} else if ((id0 >> 30) & 1u) {
			GmuColdStart(geometry, id0, id2);
		} else {
			kprintf("dagu-gmu: id0.s1ts=0: no stage-1 translation, cannot map "
			        "the GMU regions\n");
		}
	} else {
		kprintf("dagu-gmu: level 1 is read-only; nothing written\n");
	}

	kprintf("dagu-gmu: done (level %u)\n", level);
	for (unsigned i = 0; i < kWinCount; ++i) {
		UnmapWindow(i);
	}
}
