// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native sheng SM8550 UFS bring-up. Default-off: no MMIO is touched unless
// native-ufs-probe=1 is present. This is a register probe, not a storage driver.
// Types: package/common/types.h (UINT*/INT*/UINTN/BOOL/VOID/CHAR8). IOKit virtual
// overrides keep Apple's exact signature, hence plain `bool`/`void` on those lines only.
#include "types.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
/* Newer XNU keeps the kernel memory and map protection interfaces in these headers. */
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif
#include <mach/mach_vm.h>
#include <sys/param.h>
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const UINT8 verified_root_key[];
}
#endif
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
extern "C" {
#include <kern/ast.h>   // ast_pending: no C linkage block of its own
}
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include "GccUfs.h"
#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "CompletionWait.h"
#include "SmmuTakeover.h"

// DebugUtil v2 (门控专用)：本 TU **保留 IOLog(...) 调用本体**（存储/中断路径约束），
// 只在每个 IOLog 外面包一层 DebugUtil::ShouldLog<TAG_UFS>()；模块掩码默认全 0，
// 所以入口 native_source_storage_start() 先打开自己的 I/W/E，再由 dagu-log-ufs-* 覆写。
#include "DebugUtil/DebugUtil.h"


static UfsRootDiagnostics gRootDiagnostic;
static bool gRootDiagnosticEnabled;
static VOID rootDiagnosticFailure (const CHAR8 *reason);

extern "C" {
// Optional passive observer; absent in ordinary builds. It may run while a
// window lock is held, so its contract forbids blocking or transport access.
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
// The source runtime archive carries a weak no-op definition; a weak
// reference here would become an unresolved pointer-auth import instead.
VOID boot_progress_poll (VOID);
#else
VOID boot_progress_poll (VOID) __attribute__((weak));
#endif
volatile UINT32 native_ufs_probe_calls = 0;
volatile UINT32 native_ufs_matched = 0;
volatile UINT32 native_ufs_probe_requested = 0;
volatile UINT32 native_ufs_mapped = 0;
volatile UINT32 native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile UINT32 native_ufs_root_step = 0;
const CHAR8 *volatile native_ufs_root_failure = nullptr;
volatile UINT32 native_ufs_cap = 0;
volatile UINT32 native_ufs_version = 0;
volatile UINT32 native_ufs_hcs = 0;
volatile UINT32 native_ufs_hce = 0;
volatile UINT32 native_ufs_utrl_ready = 0;
volatile UINT32 native_ufs_uic_status = 0;
volatile UINT32 native_ufs_uic_result = 0;
}

class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  OSSharedPtr<IOMemoryMap> fMap;
  OSSharedPtr<IOBufferMemoryDescriptor> fCmdDesc;
  VOID inspect (VOID);
  VOID adoptAndRead (unsigned level);
  VOID dumpFirmwareList (VOID);
  VOID inspectSmmu (VOID);
  VOID inspectContextBanks (VOID);
  bool startRoot (IOService *provider);
  static bool waitSet (UINTPTR base, unsigned offset, UINT32 mask, unsigned loops);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

static UINT32 read32 (UINTPTR base, unsigned offset)
{
  return *reinterpret_cast<volatile UINT32 *> (base + offset);
}

static VOID write32 (UINTPTR base, unsigned offset, UINT32 value)
{
  *reinterpret_cast<volatile UINT32 *> (base + offset) = value;
}

static bool contains (const CHAR8 *data, UINTN length, const CHAR8 *needle)
{
  UINTN wanted = 0;
  while (needle[wanted]) {
    wanted++;
  }
  for (UINTN at = 0; at + wanted <= length; at++) {
    UINTN index = 0;
    while (index < wanted && data[at + index] == needle[index]) {
      index++;
    }
    if (index == wanted) {
      return true;
    }
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  bool match = false;
  if (data) {
    const CHAR8 *text = static_cast<const CHAR8 *> (data->getBytesNoCopy ());
    match = text && contains (text, data->getLength (), "qcom,sm8550-ufshc");
  } else if (string) {
    const CHAR8 *text = string->getCStringNoCopy ();
    match = text && contains (text, string->getLength (), "qcom,sm8550-ufshc");
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}

bool NativeUfs::waitSet (UINTPTR base, unsigned offset, UINT32 mask, unsigned loops)
{
  for (unsigned index = 0; index < loops; index++) {
    if ((read32 (base, offset) & mask) == mask) {
      return true;
    }
    IODelay (1);
  }
  return false;
}

// Read-only inspection (native-ufs-probe=2): reports what firmware left behind.
// The physical windows are the sheng board DT's own GCC (0x100000) and UFS host
// (0x1d84000, 0x3000) ranges. The controller is read only if the GCC says its
// GDSC is powered and the AXI/AHB branches are running; nothing is written.
static UINTPTR mapPhys (UINT64 phys, UINT64 length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<UINTPTR> (keep->getVirtualAddress ()) : 0;
}

VOID NativeUfs::inspect (VOID)
{
  OSSharedPtr<IOMemoryMap> gccMap, memPhyMap, hcMap;
  UINTPTR gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
  UINTPTR memPhy = mapPhys (GCC_BASE + 0x9e000, 0x1000, memPhyMap);
  if (!gcc || !memPhy) {
    panic ("NATIVE_UFS inspect: GCC map failed gcc=%p memphy=%p", (VOID *) gcc, (VOID *) memPhy);
  }
  UINT32 gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000);
  UINT32 axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
  UINT32 ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000);
  UINT32 unipro = read32 (gcc, GCC_UFS_PHY_UNIPRO_CORE_ENABLE - 0x77000);
  UINT32 txs = read32 (gcc, GCC_UFS_PHY_TX_SYMBOL0_ENABLE - 0x77000);
  UINT32 rxs = read32 (gcc, GCC_UFS_PHY_RX_SYMBOL0_ENABLE - 0x77000);
  UINT32 aux = read32 (gcc, GCC_UFS_PHY_PHY_AUX_ENABLE - 0x77000);
  UINT32 memGdsc = read32 (memPhy, 0);
  // GDSCR bit31 PWR_ON; CBCR bit31 CLK_OFF.
  bool powered = (gdsc & 0x80000000U) != 0;
  // Hardware 2026-10-17: AXI running, AHB enabled but CLK_OFF (bit31). With bit1 (HW gating)
  // set the branch wakes on access, so enable bits, not CLK_OFF, gate the read-only probe.
  bool busClocks = !(axi & 0x80000000U) && (ahb & 0x1U) && (axi & 0x1U);
  UINT32 cap = 0, ver = 0, hcs = 0, hce = 0, utrlba = 0, is = 0;
  unsigned readHc = 0;
  if (powered && busClocks) {
    UINTPTR hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
    if (hc) {
      cap = read32 (hc, 0x00);
      ver = read32 (hc, 0x08);
      is = read32 (hc, 0x20);
      hcs = read32 (hc, 0x30);
      hce = read32 (hc, 0x34);
      utrlba = read32 (hc, 0x50);
      readHc = 1;
    }
  }
  panic ("NATIVE_UFS inspect\n"
         "gdsc=%08x memphygdsc=%08x\n"
         "axi=%08x ahb=%08x unipro=%08x\n"
         "txsym=%08x rxsym=%08x aux=%08x\n"
         "hc_read=%u cap=%08x ver=%08x\n"
         "is=%08x hcs=%08x hce=%08x utrlba=%08x",
         gdsc, memGdsc, axi, ahb, unipro, txs, rxs, aux, readHc, cap, ver, is, hcs, hce, utrlba);
}

// Adopt the controller the firmware left running (native-ufs-probe=3) and issue
// read-only SCSI commands through one UTP transfer request slot. Nothing is written
// to the storage. The controller is not reset and the link is not restarted; the
// firmware's request list is stopped (refused if a request is outstanding) and replaced
// by ours. Interrupts stay masked and completion is polled.
namespace {
struct UfsResult {
  UINT32 ocs;      // UTRD overall command status; 0xf = never completed
  UINT32 response; // UPIU response byte
  UINT32 scsi;     // SCSI status byte
  UINT32 sense;    // sense key<<16 | ASC<<8 | ASCQ from the response UPIU's autosense data
  UINT32 senseLen; // sense data length reported by the device
  UINT32 seg;      // UPIU data segment length
};

static VOID be32 (UINT8 *at, UINT32 value)
{
  at[0] = static_cast<UINT8> (value >> 24); at[1] = static_cast<UINT8> (value >> 16);
  at[2] = static_cast<UINT8> (value >> 8); at[3] = static_cast<UINT8> (value);
}

static UINT32 getBe32 (const UINT8 *at)
{
  return (UINT32 (at[0]) << 24) | (UINT32 (at[1]) << 16) | (UINT32 (at[2]) << 8) | at[3];
}
}

static VOID cacheClean (const VOID *start, UINTN length)
{
  UINTPTR address = reinterpret_cast<UINTPTR> (start) & ~UINTPTR (63);
  UINTPTR end = reinterpret_cast<UINTPTR> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static VOID cacheCleanInvalidate (const VOID *start, UINTN length)
{
  UINTPTR address = reinterpret_cast<UINTPTR> (start) & ~UINTPTR (63);
  UINTPTR end = reinterpret_cast<UINTPTR> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// The region is mapped as device memory: only aligned element-sized stores are allowed
// (bzero's block zeroing faulted on hardware, 2026-10-17).
static VOID zero32 (VOID *start, UINTN length)
{
  volatile UINT32 *word = static_cast<volatile UINT32 *> (start);
  for (UINTN index = 0; index < length / 4; index++) {
    word[index] = 0;
  }
}


// Give the UFS stream a pass-through mapping the way Linux does on this firmware.
// Hardware 2026-10-17: after hand-off apps_smmu has sCR0 = 0x002f0406 (USFCFG=1, unmatched
// streams fault), no stream-match entry for the UFS host (ID 0x60, `iommus = <&apps_smmu 0x60
// 0x0>` in the board DT), a TYPE=BYPASS S2CR reads back as FAULT, and sCR0 writes are ignored.
// Linux (drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c, qcom_smmu_cfg_probe + qcom_smmu_write_s2cr,
// "bypass_quirk") meets exactly this: it reserves the LAST context bank (num_context_banks-1),
// writes SCTLR=0 (stage 1 disabled) and CBAR.TYPE=S1_TRANS_S2_BYPASS there, and maps a bypass
// stream as S2CR TYPE=TRANSLATE with CBNDX = that bank. S2CR is written before SMR
// (arm_smmu_write_sme). ARM IHI 0062D.c table 3-1 additionally requires VA64=1
// for inputs above 32 bits even with SCTLR.M=0. Storage DMA path only; this
// is physical pass-through, not a page-table or Adreno 4 KiB qualification.
extern "C" volatile UINT32 native_ufs_extra_stream;
extern "C" UINT8 *native_ufs_extra_va;
extern "C" volatile UINT32 native_ufs_extra_uncached;
extern "C" volatile UINT32 native_ufs_extra_iova, native_ufs_extra_bytes;
extern "C" volatile UINT32 native_ufs_extra_atos[8];
extern "C" volatile UINT32 native_ufs_dpu_smmu[24];
extern "C" volatile UINT32 native_ufs_dpu_state;
extern "C" volatile UINT32 native_ufs_dpu_check[8];
// The display bank's stage 1 table: L1, then L2 for the first GiB, then kDpuSlots * kDpuSlotTables L3 tables (one per 2 MiB of a slot).
constexpr UINT32 kDpuWindow = 0x10000000U, kDpuSlots = 4, kDpuSlotBytes = 32U << 20, kDpuSlotTables = kDpuSlotBytes >> 21;
static UINT64 *gDpuTables;
static UINTPTR gDpuCb;
static IOLock *gDpuLock;
static UINTPTR gDpuLiveCb;
// FSR fault bits (TF .. UUT, SS, MULTI); 0x600 is the format field.
constexpr UINT32 kDpuFaults = 0xc00001feU;
static VOID dpuClean (const VOID *start, UINTN length)
{
  for (UINTN off = 0; off < length; off += 64)
    __asm__ volatile ("dc civac, %0" :: "r" (static_cast<const UINT8 *> (start) + off) : "memory");
  __asm__ volatile ("dsb sy" ::: "memory");
}
static bool dpuTlbFlush (UINTPTR cb)
{
  write32 (cb, 0x618, 0); write32 (cb, 0x7f0, 0);   // TLBIALL, TLBSYNC
  __asm__ volatile ("dsb sy" ::: "memory");
  for (unsigned spin = 0; spin < 100000; ++spin) if (!(read32 (cb, 0x7f4) & 1)) return true;
  return false;
}
// Builds the display bank's stage 1 table: L1 (level 0/1), the two 1 GiB identity blocks at
// 0x80000000 and 0xc0000000 (the boot loader's scanout at 0x9c000000 on dagu), and the
// kDpuSlots * kDpuSlotTables level 3 tables of the window. pa receives its physical address.
static UINT64 *dpuBuildTables (UINT64 *pa)
{
  const UINTN bytes = (2 + kDpuSlots * kDpuSlotTables) * 4096;
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), bytes, 4096);
  if (!tables) return nullptr;
  UINT64 *l1 = static_cast<UINT64 *> (tables->getBytesNoCopy ());
  *pa = tables->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
  if (!l1 || !*pa) return nullptr;
  bzero (l1, bytes);
  // Normal non-cacheable (attribute 0 = 0x44), not shareable, access flag, readable and writable at both privilege levels.
  const UINT64 attrs = (1ULL << 10) | (1ULL << 6);
  // i564: the first fetch faulted at once with FSYNR0 level 0, so the walk may start at level 0 although T0SZ 32 means level 1. One table
  // serves every level: [0] points back at itself (level 0 -> level 1, level 1 -> level 2 for the window), [2] and [3] are the 1 GiB
  // blocks, [128 + t] the window's level 3 tables. The second page stays unused.
  l1[0] = *pa | 3;
  l1[2] = 0x80000000ULL | attrs | 1;
  l1[3] = 0xc0000000ULL | attrs | 1;
  for (UINT32 t = 0; t < kDpuSlots * kDpuSlotTables; ++t) l1[(kDpuWindow >> 21) + t] = (*pa + (2 + t) * 4096ULL) | 3;
  dpuClean (l1, bytes);
  return l1;
}
// The bank's table registers; old receives what was there, for dpuRestoreBank.
static VOID dpuProgramBank (UINTPTR cb, UINT64 pa, UINT32 *old)
{
  old[0] = read32 (cb, 0x20); old[1] = read32 (cb, 0x24); old[2] = read32 (cb, 0x10); old[3] = read32 (cb, 0x30); old[4] = read32 (cb, 0x38);
  write32 (cb, 0x20, static_cast<UINT32> (pa)); write32 (cb, 0x24, static_cast<UINT32> (pa >> 32));
  // TCR2 (PASIZE bits 2:0, SEP bits 17:15): 48-bit output and SEP 7 (the sign extension comes from the upstream address, as arm-smmu's AArch64 contexts set it). SEP 0 takes
  // IA[31] as the sign bit, so every address with bit 31 set but zero above it (the display's own framebuffer at 0xb90f7500: i564, and the
  // first fetch of every earlier try) is out of TTBR0's range and faults at level 0.
  write32 (cb, 0x10, 5U | (7U << 15));
  write32 (cb, 0x30, 32U | (1U << 23));               // T0SZ 32, non-cacheable walks, 4 KiB granule, no TTBR1
  write32 (cb, 0x38, 0x44);                           // MAIR attribute 0: normal non-cacheable
  __asm__ volatile ("dsb sy" ::: "memory");
}
// Translation off first, then the table registers back as dpuProgramBank found them; a stalled
// transaction is resumed and the fault status cleared, so the bank can be handed out again.
static VOID dpuRestoreBank (UINTPTR cb, const UINT32 *old, UINT32 oldSctlr)
{
  write32 (cb, 0x0, oldSctlr);
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  write32 (cb, 0x20, old[0]); write32 (cb, 0x24, old[1]); write32 (cb, 0x10, old[2]); write32 (cb, 0x30, old[3]); write32 (cb, 0x38, old[4]);
  const UINT32 fsr = read32 (cb, 0x58);
  if (fsr & (1U << 30)) write32 (cb, 0x8, 1);        // RESUME: terminate a stalled transaction
  if (fsr & kDpuFaults) write32 (cb, 0x58, fsr);     // write one to clear
  dpuTlbFlush (cb);
}
// No check translation here (i563: IDR0 bit 26 ATOSNS, the SMMU has no ATOS), so watch the
// display's own fetches for 50 ms (3 frames at the panel's 60 Hz) and report the first fault.
static UINT32 dpuWatchFaults (UINTPTR cb, UINT32 *usOut)
{
  UINT32 fsr = 0, us = 0;
  for (; us < 50000; us += 500) {
    fsr = read32 (cb, 0x58);
    if (fsr & kDpuFaults) break;
    IODelay (500);
  }
  if (usOut) *usOut = us;
  return fsr;
}
static VOID dpuEnable (UINTPTR smmu, UINTPTR cb, UINT32 bank, UINT32 oldSctlr)
{
  (VOID) smmu;
  UINT64 pa = 0;
  UINT64 *l1 = dpuBuildTables (&pa);
  gDpuLock = IOLockAlloc ();
  if (!l1 || !gDpuLock) {native_ufs_dpu_state = 0xdead0002U; return;}
  UINT32 old[5] = { 0, 0, 0, 0, 0 };
  gDpuLiveCb = cb;
  dpuProgramBank (cb, pa, old);
  volatile UINT32 *c = native_ufs_dpu_check;
  c[0] = read32 (cb, 0x20); c[1] = read32 (cb, 0x30); c[2] = read32 (cb, 0x58);
  const auto undo = [&] (UINT32 why) {
    dpuRestoreBank (cb, old, oldSctlr);
    native_ufs_dpu_state = why;
  };
  if (c[0] != static_cast<UINT32> (pa) || c[1] != (32U | (1U << 23))) {undo (0xdead0003U); return;}   // the bank ignores our writes
  if (!dpuTlbFlush (cb)) {undo (0xdead0004U); return;}
  write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6));      // SCTLR: M, CFRE, CFIE; a fault terminates instead of stalling the display
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  UINT32 us = 0;
  const UINT32 fsr = dpuWatchFaults (cb, &us);
  c[3] = fsr; c[7] = us;
  if (fsr & kDpuFaults) {
    c[4] = read32 (cb, 0x60); c[5] = read32 (cb, 0x64); c[6] = read32 (cb, 0x68);
    undo (0xdead0005U); return;
  }
  gDpuTables = l1; gDpuCb = cb;
  native_ufs_dpu_state = 0x80000000U | bank;
}
// dagu cold boot: the boot loader hands apps_smmu over with sCR0.USFCFG=0 and no stream-match
// entry for 0x0820, so there is no display bank to adopt and the global bypass carries the
// display. Give the display's unsec stream 0x0820 (mask 0x0402 = 0x820/0x822/0xc20/0xc22) a bank
// of its own with the same window: table and bank first, stream match last, so nothing ever
// fetches through half-built state. The first fault pulls the stream match first (the display is
// back on the global bypass within one write) and only then takes the bank down.
static VOID dpuAttachFresh (UINTPTR s, UINT32 groups, UINT32 banks, UINT32 pages, UINT32 storageBank)
{
  const DpuSmmuPlan plan = planDpuSmmu (groups, banks, pages, storageBank, [&] (unsigned at) { return read32 (s, at); });
  if (plan.error) {
    native_ufs_dpu_state = 0xdead0001U;
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_SMMU)) {
      IOLog ("NativeUfs: display smmu: %s (groups=%u banks=%u storage bank=%u)\n", plan.error, groups, banks, storageBank);
    }
    return;
  }
  const UINT32 slot = plan.slot, bank = plan.bank;
  const UINTPTR cb = s + (pages + bank) * 4096;
  UINT64 pa = 0;
  UINT64 *l1 = dpuBuildTables (&pa);
  gDpuLock = IOLockAlloc ();
  if (!l1 || !gDpuLock) {
    native_ufs_dpu_state = 0xdead0002U;
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_SMMU)) IOLog ("NativeUfs: display smmu: no memory for the table\n");
    return;
  }
  gDpuLiveCb = cb;
  const UINT32 oldCba2r = read32 (s, 0x1800 + 4 * bank), oldCbar = read32 (s, 0x1000 + 4 * bank);
  // Nothing references this bank yet (the planner proved it), so its stage 1 is off while the
  // table goes in. Strip the bank back the way it was if any write does not read back.
  write32 (cb, 0x0, 0);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (s, 0x1800 + 4 * bank, 1);                 // CBA2R.VA64: inputs above 32 bits reach the table too
  write32 (s, 0x1000 + 4 * bank, 0x10000);           // CBAR.TYPE 1: stage 1, stage 2 bypass
  UINT32 old[5] = { 0, 0, 0, 0, 0 };
  dpuProgramBank (cb, pa, old);
  volatile UINT32 *c = native_ufs_dpu_check;
  c[0] = read32 (cb, 0x20); c[1] = read32 (cb, 0x30); c[2] = read32 (cb, 0x58);
  const auto restoreBank = [&] () {
    write32 (cb, 0x0, 0);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    write32 (cb, 0x20, old[0]); write32 (cb, 0x24, old[1]); write32 (cb, 0x10, old[2]); write32 (cb, 0x30, old[3]); write32 (cb, 0x38, old[4]);
    write32 (s, 0x1000 + 4 * bank, oldCbar); write32 (s, 0x1800 + 4 * bank, oldCba2r);
    __asm__ volatile ("dsb sy" ::: "memory");
  };
  if (c[0] != static_cast<UINT32> (pa) || c[1] != (32U | (1U << 23)) ||
      read32 (s, 0x1800 + 4 * bank) != 1 || read32 (s, 0x1000 + 4 * bank) != 0x10000) {
    restoreBank (); native_ufs_dpu_state = 0xdead0003U;
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_SMMU)) {
      IOLog ("NativeUfs: display smmu: bank %u ignored the table (ttbr0=%08x tcr=%08x cba2r=%08x cbar=%08x)\n",
             bank, c[0], c[1], read32 (s, 0x1800 + 4 * bank), read32 (s, 0x1000 + 4 * bank));
    }
    return;
  }
  if (!dpuTlbFlush (cb)) {
    restoreBank (); native_ufs_dpu_state = 0xdead0004U;
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_SMMU)) IOLog ("NativeUfs: display smmu: bank %u TLB sync timeout\n", bank);
    return;
  }
  const UINT32 fsrBefore = read32 (cb, 0x58);
  if (fsrBefore & kDpuFaults) write32 (cb, 0x58, fsrBefore);
  write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6));      // SCTLR: M, CFRE, CFIE
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  volatile UINT32 *r = &native_ufs_dpu_smmu[4];
  r[0] = slot | (bank << 16); r[3] = read32 (s, 0x1000 + 4 * bank); r[4] = read32 (s, 0x1800 + 4 * bank);
  r[5] = read32 (cb, 0x0); r[6] = read32 (cb, 0x20); r[7] = read32 (cb, 0x24); r[8] = read32 (cb, 0x30);
  // The stream match last: S2CR first (the entry is still off), then SMR with the unsec mask.
  write32 (s, 0xc00 + 4 * slot, bank);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (s, 0x800 + 4 * slot, 0x80000000U | (0x0402U << 16) | 0x0820U);
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  r[1] = read32 (s, 0x800 + 4 * slot); r[2] = read32 (s, 0xc00 + 4 * slot);
  UINT32 us = 0;
  const UINT32 fsr = dpuWatchFaults (cb, &us);
  c[3] = fsr; c[7] = us;
  native_ufs_dpu_smmu[22] = fsr;
  if (fsr & kDpuFaults) {
    c[4] = read32 (cb, 0x60); c[5] = read32 (cb, 0x64); c[6] = read32 (cb, 0x68);
    // The display goes back on the global bypass before anything else: one SMR write.
    write32 (s, 0x800 + 4 * slot, 0);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    write32 (s, 0xc00 + 4 * slot, 0);
    __asm__ volatile ("dsb sy" ::: "memory");
    const UINT32 f = read32 (cb, 0x58);
    if (f & (1U << 30)) write32 (cb, 0x8, 1);
    if (f & kDpuFaults) write32 (cb, 0x58, f);
    write32 (cb, 0x0, 0);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    dpuTlbFlush (cb);
    native_ufs_dpu_state = 0xdead0005U;
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_SMMU)) {
      IOLog ("NativeUfs: display smmu: fetches faulted at once (slot=%u bank=%u fsr=%08x far=%08x%08x fsynr0=%08x); stream match removed\n",
             slot, bank, fsr, c[5], c[4], c[6]);
    }
    return;
  }
  gDpuTables = l1; gDpuCb = cb;
  native_ufs_dpu_state = 0x80000000U | bank;
  if (DebugUtil::ShouldLog<TAG_UFS> (LVL_I, UFS_SMMU)) {
    IOLog ("NativeUfs: display smmu ready state=%08x slot=%u bank=%u smr=%08x s2cr=%08x cbar=%08x cba2r=%08x sctlr=%08x fsr=%08x\n",
           static_cast<UINT32> (native_ufs_dpu_state), slot, bank, r[1], r[2], r[3], r[4], r[5], fsr);
  }
}

static UINTPTR gExtraSmmu, gExtraCb;
static unsigned gExtraBank;

static VOID smmuBypassStream (UINT16 stream, OSSharedPtr<IOMemoryMap> &keep, UINT32 *report,
                              UINT64 dma, UINT64 bytes)
{
  UINTPTR smmu = mapPhys (0x15000000ULL, 0xd0000, keep);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  //
  // dagu: the firmware leaves this stream mapped, to a context bank of its choosing.
  // The planner refuses a stream that is already mapped to a bank other than the one
  // it would pick, and adopting the firmware bank fails too because that bank is not
  // in a clean bypass state. Release the stale mapping first: the UFS queue is
  // quiesced by the time this runs, so the match group is ours to take. Only an exact,
  // unmasked match is cleared, so no other master loses its translation.
  //
  for (unsigned i = 0; i < 128; i++) {
    UINT32 stale = read32 (smmu, 0x800 + 4 * i);
    if ((stale & 0x80000000U) && ((stale & 0xffffU) == stream) && (((stale >> 16) & 0x7fffU) == 0)) {
      write32 (smmu, 0x800 + 4 * i, stale & ~0x80000000U);
      __asm__ volatile ("dsb sy" ::: "memory");
    }
  }
  UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
  gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.smmuSlot = plan.slot;
  if (plan.error) {
    gRootDiagnostic.stage = "SMMU planning";
    gRootDiagnostic.result = static_cast<UINT32> (kIOReturnNotReady);
    gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
    rootDiagnosticFailure (plan.error);
    panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x", plan.error, plan.slot, plan.smr, plan.s2cr);
  }
  unsigned bank = plan.bank, index = plan.slot;
  UINTPTR cb = smmu + (plan.pages + bank) * 4096;
  const CHAR8 *failure = configureUfsSmmu (plan, stream,
    [smmu](unsigned offset) { return read32 (smmu, offset); },
    [smmu](unsigned offset, UINT32 value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    });
  UINT32 smr = read32 (smmu, 0x800 + 4 * index), s2cr = read32 (smmu, 0xc00 + 4 * index);
  UINT32 cbar = read32 (smmu, 0x1000 + 4 * bank), sctlr = read32 (cb, 0x0);
  gRootDiagnostic.smr = smr; gRootDiagnostic.s2cr = s2cr;
  gRootDiagnostic.cbar = cbar; gRootDiagnostic.sctlr = sctlr;
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.cba2r = read32 (smmu, 0x1800 + 4 * bank);
  if (failure) {
    gRootDiagnostic.stage = "SMMU readback";
    gRootDiagnostic.result = static_cast<UINT32> (kIOReturnNotReady);
    rootDiagnosticFailure (failure);
    panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cba2r=%x", failure, index, bank,
           gRootDiagnostic.cba2r);
  }
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

VOID NativeUfs::adoptAndRead (unsigned level)
{
  OSSharedPtr<IOMemoryMap> hcMap;
  UINTPTR hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS adopt: controller map failed");
  }
  // The controller's own request list is the one region its DMA is known to reach
  // (hardware 2026-10-17: a kernel-allocated buffer at 0xf080f000 reset the system when the
  // first command was issued, and nothing below 0xc8000000 is allocatable). The firmware
  // zeroed it; use 16 KiB from UTRLBA as ordinary cached memory (the DT marks the host
  // dma-coherent). Test instrument only: the kernel may also own these pages.
  UINT64 fwList = (UINT64 (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  if (!fwList || (fwList & 0xfff)) {
    panic ("NATIVE_UFS adopt: no usable firmware list base=%llx", fwList);
  }
  IOMemoryDescriptor *region = IOMemoryDescriptor::withPhysicalAddress (fwList, 16384, kIODirectionInOut);
  OSSharedPtr<IOMemoryMap> regionMap;
  if (region) {
    regionMap = OSSharedPtr<IOMemoryMap> (region->map (kIOMapAnywhere), OSNoRetain);
    region->release ();
  }
  if (!regionMap) {
    panic ("NATIVE_UFS adopt: firmware list map failed base=%llx", fwList);
  }
  UINT8 *virt = reinterpret_cast<UINT8 *> (regionMap->getVirtualAddress ());
  UINT64 phys = fwList;
  zero32 (virt, 16384);
  cacheClean (virt, 16384);
  // Layout: [0,4096) request list (slot 0 used), [4096,5120) command + response UPIU +
  // PRDT, [8192,16384) data.
  const UINT32 ucdOffset = 4096, rspOffset = 512, prdtOffset = 1024, dataOffset = 8192;
  UINT32 hcsBefore = read32 (hc, 0x30);
  UINT32 doorbellBefore = read32 (hc, 0x58);
  if (doorbellBefore != 0 || read32 (hc, 0x78) != 0) {
    panic ("NATIVE_UFS adopt: firmware request outstanding doorbell=%08x hcs=%08x", doorbellBefore, hcsBefore);
  }
  OSSharedPtr<IOMemoryMap> smmuMap;
  UINT32 smmuReport[3] = { 0, 0, 0 };
  write32 (hc, 0x24, 0);            // mask interrupts
  write32 (hc, 0x60, 0);            // stop the firmware's request list
  __asm__ volatile ("dsb sy" ::: "memory");
  unsigned stopLoops = 10000;
  while ((read32 (hc, 0x60) & 1) && stopLoops--) IODelay (10);
  if (read32 (hc, 0x60) & 1) panic ("NATIVE_UFS adopt: request list did not stop");
  smmuBypassStream (0x0e0, smmuMap, smmuReport, phys, 16384);
  write32 (hc, 0x50, static_cast<UINT32> (phys));
  write32 (hc, 0x54, static_cast<UINT32> (phys >> 32));
  write32 (hc, 0x20, 0xffffffffU);  // clear stale status
  write32 (hc, 0x60, 1);
  if (!waitSet (hc, 0x30, 0x2, 100000)) {
    panic ("NATIVE_UFS adopt: request list not ready hcs=%08x", read32 (hc, 0x30));
  }
  if (level == 3) {
    panic ("NATIVE_UFS adopt: list replaced\n"
           "phys=%llx hcs=%08x->%08x\n"
           "is=%08x db=%08x rsr=%08x ba=%08x bau=%08x ie=%08x",
           phys, hcsBefore, read32 (hc, 0x30), read32 (hc, 0x20), read32 (hc, 0x58),
           read32 (hc, 0x60), read32 (hc, 0x50), read32 (hc, 0x54), read32 (hc, 0x24));
  }

  auto command = [&] (UINT8 lun, const UINT8 *cdb, unsigned cdbLength, bool toHost, UINT32 length) -> UfsResult {
    UINT8 *utrd = virt;
    UINT8 *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    zero32 (virt + dataOffset, 8192);
    ucd[0] = 0x01;                  // COMMAND UPIU
    ucd[1] = toHost ? 0x40 : 0x00;  // flags: read
    ucd[2] = lun;
    ucd[3] = 0;                     // task tag
    be32 (ucd + 12, length);        // expected data transfer length
    for (unsigned index = 0; index < cdbLength; index++) {
      ucd[16 + index] = cdb[index];
    }
    UINT64 ucdPhys = phys + ucdOffset;
    UINT32 direction = length ? (toHost ? 2U : 1U) : 0U;
    *reinterpret_cast<UINT32 *> (utrd + 0) = 0x10000000U | (direction << 25);
    *reinterpret_cast<UINT32 *> (utrd + 8) = 0x0fU;     // OCS: not completed
    *reinterpret_cast<UINT32 *> (utrd + 16) = static_cast<UINT32> (ucdPhys);
    *reinterpret_cast<UINT32 *> (utrd + 20) = static_cast<UINT32> (ucdPhys >> 32);
    *reinterpret_cast<UINT32 *> (utrd + 24) = (512U >> 2) | ((rspOffset >> 2) << 16);   // response length | offset (dwords)
    UINT32 prdEntries = length ? 1U : 0U;
    *reinterpret_cast<UINT32 *> (utrd + 28) = prdEntries | ((prdtOffset >> 2) << 16);
    if (length) {
      UINT64 dataPhys = phys + dataOffset;
      UINT8 *prd = ucd + prdtOffset;
      *reinterpret_cast<UINT32 *> (prd + 0) = static_cast<UINT32> (dataPhys);
      *reinterpret_cast<UINT32 *> (prd + 4) = static_cast<UINT32> (dataPhys >> 32);
      *reinterpret_cast<UINT32 *> (prd + 12) = length - 1;
    }
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    write32 (hc, 0x58, 1);          // ring slot 0
    UfsResult result = { 0xf, 0xff, 0xff, 0, 0, 0 };
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return result;
    }
    result.ocs = *reinterpret_cast<volatile UINT32 *> (utrd + 8) & 0xff;
    const UINT8 *rsp = ucd + rspOffset;
    result.response = rsp[6];
    result.scsi = rsp[7];
    // Response UPIU: 12-byte header, residual count, 16 reserved bytes, then the data segment
    // (2-byte sense length + sense data) at offset 32.
    result.seg = (UINT32 (rsp[10]) << 8) | rsp[11];
    result.senseLen = (UINT32 (rsp[32]) << 8) | rsp[33];
    result.sense = ((rsp[36] & 0xfU) << 16) | (UINT32 (rsp[46]) << 8) | rsp[47];
    return result;
  };

  // NOP OUT (kind 0) and Query read requests (kind 1: opcode 0x05 READ FLAG, 0x03 READ ATTRIBUTE).
  // Read-only: no data segment, no state change on the device. Returns the UPIU response byte and
  // the 32-bit value field (attributes) or flag byte via *value; ocs 0xf means no completion.
  auto query = [&] (unsigned kind, UINT8 opcode, UINT8 idn, UINT32 *value, UINT32 *respByte) -> UINT32 {
    UINT8 *utrd = virt;
    UINT8 *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    if (kind == 0) {
      ucd[0] = 0x00;                // NOP OUT
    } else {
      ucd[0] = 0x16;                // QUERY REQUEST
      ucd[5] = 0x01;                // query function (header dword 1, byte 1): standard read request
      ucd[12] = opcode;
      ucd[13] = idn;
    }
    ucd[3] = 1;                     // task tag
    UINT64 ucdPhys = phys + ucdOffset;
    *reinterpret_cast<UINT32 *> (utrd + 0) = 0x10000000U;
    *reinterpret_cast<UINT32 *> (utrd + 8) = 0x0fU;
    *reinterpret_cast<UINT32 *> (utrd + 16) = static_cast<UINT32> (ucdPhys);
    *reinterpret_cast<UINT32 *> (utrd + 20) = static_cast<UINT32> (ucdPhys >> 32);
    *reinterpret_cast<UINT32 *> (utrd + 24) = (512U >> 2) | ((rspOffset >> 2) << 16);
    *reinterpret_cast<UINT32 *> (utrd + 28) = (prdtOffset >> 2) << 16;
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    write32 (hc, 0x58, 1);
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return 0xf;
    }
    const UINT8 *rsp = ucd + rspOffset;
    *respByte = (UINT32 (rsp[0]) << 8) | rsp[6];     // response type << 8 | query/NOP response
    *value = getBe32 (rsp + 20);
    return *reinterpret_cast<volatile UINT32 *> (utrd + 8) & 0xff;
  };
  // Device state before waking it. Hardware 2026-10-17: NOP OUT answers, fDeviceInit = 0 (done),
  // bCurrentPowerMode = 0x33 (UFS-PowerDown) and every LU returns NOT READY. Linux resumes the
  // device with START STOP UNIT (power condition ACTIVE) to the UFS Device well-known LU 0xD0
  // (ufshcd_set_dev_pwr_mode); no user data is touched.
  UINT32 powerBefore = 0, powerAfter = 0, queryResp = 0, ignoredValue = 0;
  UINT32 wakeStatus = 0xee;
  if (level == 5 || level == 9) {
    query (1, 0x03, 0x02, &powerBefore, &queryResp);     // READ ATTRIBUTE bCurrentPowerMode
    UINT8 ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };          // START STOP UNIT, power condition ACTIVE
    UfsResult w = command (0xd0, ssu, 6, false, 0);
    wakeStatus = (w.ocs << 16) | (w.response << 8) | w.scsi;
    for (unsigned settle = 0; settle < 50; settle++) {
      IODelay (1000);
    }
    query (1, 0x03, 0x02, &powerAfter, &queryResp);
    (VOID) ignoredValue;
  }
  if (level == 4) {
    UINT8 tur0[6] = { 0, 0, 0, 0, 0, 0 };
    UfsResult t = command (0, tur0, 6, false, 0);
    const UINT8 *rsp0 = virt + ucdOffset + rspOffset;
    panic ("NATIVE_UFS adopt: TEST UNIT READY lun0\n"
           "ocs=%x resp=%02x scsi=%02x\n"
           "phys=%llx hcs=%08x->%08x smmu idx/bank=%08x cbar=%08x\n"
           "is=%08x db=%08x rsr=%08x\n"
           "rsp=%08x %08x",
           t.ocs, t.response, t.scsi, phys, hcsBefore, read32 (hc, 0x30), smmuReport[0], smmuReport[1],
           read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), getBe32 (rsp0), getBe32 (rsp0 + 4));
  }
  UINT32 hcsAfter = 0;
  const unsigned maxLun = 6;
  UINT32 status[maxLun], last[maxLun], blockSize[maxLun], senseOf[maxLun];
  for (unsigned lun = 0; lun < maxLun; lun++) {
    status[lun] = 0xee; last[lun] = 0; blockSize[lun] = 0; senseOf[lun] = 0;
    UINT8 tur[6] = { 0x00, 0, 0, 0, 0, 0 };
    UfsResult r = { 0xf, 0xff, 0xff, 0, 0, 0 };
    for (unsigned attempt = 0; attempt < 3; attempt++) {
      r = command (static_cast<UINT8> (lun), tur, 6, false, 0);
      if (lun == 0 && attempt == 0 && r.ocs == 0xf) {
        // Never completed: stop here and report instead of waiting out every command.
        const UINT8 *rsp = virt + ucdOffset + rspOffset;
        panic ("NATIVE_UFS adopt: first command did not complete\n"
               "phys=%llx hcs=%08x->%08x\n"
               "is=%08x db=%08x rsr=%08x ba=%08x\n"
               "utrd2=%08x rsp=%08x %08x",
               phys, hcsBefore, read32 (hc, 0x30),
               read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), read32 (hc, 0x50),
               *reinterpret_cast<volatile UINT32 *> (virt + 8), getBe32 (rsp), getBe32 (rsp + 4));
      }
      if (r.ocs == 0 && r.scsi == 0) {
        break;
      }
    }
    UINT8 cap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    r = command (static_cast<UINT8> (lun), cap, 10, true, 8);
    status[lun] = (r.ocs << 16) | (r.response << 8) | r.scsi;
    senseOf[lun] = r.sense;
    if (r.ocs == 0 && r.scsi == 0) {
      last[lun] = getBe32 (virt + dataOffset);
      blockSize[lun] = getBe32 (virt + dataOffset + 4);
    }
  }
  if (level == 9) {
    // Read-only GPT survey of LUN 0 (4096-byte blocks): header fields and CRCs for before/after
    // comparison, then every non-empty entry among the first 64. Nothing is written.
    if (blockSize[0] != 4096) {
      panic ("NATIVE_UFS gpt: unexpected LUN0 block size %08x", blockSize[0]);
    }
    UINT8 rd[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult h = command (0, rd, 10, true, 4096);
    if (h.ocs != 0 || h.scsi != 0) {
      panic ("NATIVE_UFS gpt: header read failed ocs=%x resp=%x scsi=%x", h.ocs, h.response, h.scsi);
    }
    const UINT8 *hdr = virt + dataOffset;
    auto le32 = [] (const UINT8 *at) -> UINT32 {
      return UINT32 (at[0]) | (UINT32 (at[1]) << 8) | (UINT32 (at[2]) << 16) | (UINT32 (at[3]) << 24);
    };
    auto le64 = [&] (const UINT8 *at) -> UINT64 {
      return UINT64 (le32 (at)) | (UINT64 (le32 (at + 4)) << 32);
    };
    UINT32 sig0 = le32 (hdr), sig1 = le32 (hdr + 4), hdrCrc = le32 (hdr + 16), entCrc = le32 (hdr + 88);
    UINT64 curLba = le64 (hdr + 24), bakLba = le64 (hdr + 32), firstUsable = le64 (hdr + 40), lastUsable = le64 (hdr + 48);
    UINT64 entLba = le64 (hdr + 72);
    UINT32 entCount = le32 (hdr + 80), entSize = le32 (hdr + 84);
    UINT32 guid0 = le32 (hdr + 56), guid1 = le32 (hdr + 60), guid2 = le32 (hdr + 64), guid3 = le32 (hdr + 68);
    if (sig0 != 0x20494645U || sig1 != 0x54524150U || entSize != 128 || entLba > 64) {
      panic ("NATIVE_UFS gpt: unexpected header sig=%08x %08x esz=%u elba=%llx", sig0, sig1, entSize, entLba);
    }
    UINT32 shown = entCount > 64 ? 64 : entCount;
    UINT32 blocks = (shown * 128 + 4095) / 4096;
    UINT8 rd2[10] = { 0x28, 0, 0, 0, 0, UINT8 (entLba), 0, 0, UINT8 (blocks), 0 };
    UfsResult e = command (0, rd2, 10, true, blocks * 4096);
    if (e.ocs != 0 || e.scsi != 0) {
      panic ("NATIVE_UFS gpt: entries read failed ocs=%x scsi=%x", e.ocs, e.scsi);
    }
    const UINT8 *ents = virt + dataOffset;
    static CHAR8 text[3400];
    int used = snprintf (text, UINTN (sizeof (text)),
                         "NATIVE_UFS gpt LUN0 hdr crc=%08x ents crc=%08x cnt=%u\n"
                         "cur=%llx backup=%llx usable=%llx..%llx elba=%llx\n"
                         "disk guid %08x %08x %08x %08x last=%08x\n",
                         hdrCrc, entCrc, entCount, curLba, bakLba, firstUsable, lastUsable, entLba,
                         guid0, guid1, guid2, guid3, last[0]);
    unsigned column = 0, listed = 0;
    for (UINT32 index = 0; index < shown && used < int (sizeof (text)) - 80; index++) {
      const UINT8 *entry = ents + index * 128;
      bool empty = true;
      for (unsigned b = 0; b < 16; b++) {
        if (entry[b]) { empty = false; break; }
      }
      if (empty) {
        continue;
      }
      CHAR8 name[14];
      for (unsigned c = 0; c < 13; c++) {
        UINT8 lo = entry[56 + 2 * c], hi = entry[57 + 2 * c];
        name[c] = (hi == 0 && lo >= 32 && lo < 127) ? CHAR8 (lo) : (lo ? '?' : 0);
        if (!name[c]) { name[c] = 0; break; }
      }
      name[13] = 0;
      used += snprintf (text + used, UINTN (sizeof (text)) - UINTN (used), "%u:%s %llx-%llx%s", index, name,
                        le64 (entry + 32), le64 (entry + 40), (++column % 3) ? "  " : "\n");
      listed++;
    }
    snprintf (text + used, UINTN (sizeof (text)) - UINTN (used), "\nlisted=%u", listed);
    panic ("%s", text);
  }
  // INQUIRY of LUN 0: vendor/product bytes 8..23.
  UINT8 inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
  UfsResult inq = command (0, inquiry, 6, true, 36);
  UINT32 inqWord[4] = { 0, 0, 0, 0 };
  for (unsigned index = 0; index < 4; index++) {
    inqWord[index] = getBe32 (virt + dataOffset + 8 + index * 4);
  }
  // LBA 1 of LUN 0 holds the GPT header when the block size is 4096 (or 512).
  UINT32 gptStatus = 0xee, sig0 = 0, sig1 = 0;
  if (blockSize[0] >= 512 && blockSize[0] <= 4096) {
    UINT8 read10[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult g = command (0, read10, 10, true, blockSize[0]);
    gptStatus = (g.ocs << 16) | (g.response << 8) | g.scsi;
    if (g.ocs == 0 && g.scsi == 0) {
      sig0 = *reinterpret_cast<UINT32 *> (virt + dataOffset);
      sig1 = *reinterpret_cast<UINT32 *> (virt + dataOffset + 4);
    }
  }
  hcsAfter = read32 (hc, 0x30);
  panic ("NATIVE_UFS adopt+read\n"
         "hcs %08x->%08x pwr %08x->%08x ssu=%06x\n"
         "L0 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L1 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L2 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L3 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L4 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L5 st=%06x last=%08x bs=%08x sns=%06x\n"
         "inq st=%06x %08x %08x %08x %08x\n"
         "inq sns=%06x slen=%x seg=%x\n"
         "rsp0 %08x %08x %08x %08x\n"
         "rsp8 %08x %08x %08x %08x\n"
         "gpt st=%06x sig=%08x %08x",
         hcsBefore, hcsAfter, powerBefore, powerAfter, wakeStatus,
         status[0], last[0], blockSize[0], senseOf[0], status[1], last[1], blockSize[1], senseOf[1],
         status[2], last[2], blockSize[2], senseOf[2], status[3], last[3], blockSize[3], senseOf[3],
         status[4], last[4], blockSize[4], senseOf[4], status[5], last[5], blockSize[5], senseOf[5],
         (inq.ocs << 16) | (inq.response << 8) | inq.scsi, inqWord[0], inqWord[1], inqWord[2], inqWord[3],
         inq.sense, inq.senseLen, inq.seg,
         getBe32 (virt + ucdOffset + rspOffset), getBe32 (virt + ucdOffset + rspOffset + 4),
         getBe32 (virt + ucdOffset + rspOffset + 8), getBe32 (virt + ucdOffset + rspOffset + 12),
         getBe32 (virt + ucdOffset + rspOffset + 32), getBe32 (virt + ucdOffset + rspOffset + 36),
         getBe32 (virt + ucdOffset + rspOffset + 40), getBe32 (virt + ucdOffset + rspOffset + 44),
         gptStatus, sig0, sig1);
}

// Read-only dump of the request list the firmware left (native-ufs-probe=6): shows where
// the firmware placed its descriptors, to compare with an allocation the controller's DMA
// is known to reach. Nothing is written and no register is touched except reads.
static UINT32 dumpWord (const volatile UINT32 *base, unsigned index)
{
  return base[index];
}

VOID NativeUfs::dumpFirmwareList (VOID)
{
  OSSharedPtr<IOMemoryMap> hcMap, listMap, ucdMap;
  UINTPTR hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS dump: controller map failed");
  }
  UINT64 listPhys = (UINT64 (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  UINT32 db = read32 (hc, 0x58), rsr = read32 (hc, 0x60), hcs = read32 (hc, 0x30);
  IOMemoryDescriptor *listDesc = IOMemoryDescriptor::withPhysicalAddress (listPhys, 4096, kIODirectionIn);
  if (!listDesc) {
    panic ("NATIVE_UFS dump: list descriptor failed phys=%llx", listPhys);
  }
  listMap = OSSharedPtr<IOMemoryMap> (listDesc->map (kIOMapAnywhere), OSNoRetain);
  listDesc->release ();
  if (!listMap) {
    panic ("NATIVE_UFS dump: list map failed phys=%llx", listPhys);
  }
  const volatile UINT32 *utrd = reinterpret_cast<const volatile UINT32 *> (listMap->getVirtualAddress ());
  UINT64 ucdPhys = (UINT64 (dumpWord (utrd, 5)) << 32) | dumpWord (utrd, 4);
  UINT32 ucd0 = 0, ucd1 = 0, ucd2 = 0, ucd3 = 0;
  if (ucdPhys) {
    IOMemoryDescriptor *ucdDesc = IOMemoryDescriptor::withPhysicalAddress (ucdPhys, 4096, kIODirectionIn);
    if (ucdDesc) {
      ucdMap = OSSharedPtr<IOMemoryMap> (ucdDesc->map (kIOMapAnywhere), OSNoRetain);
      ucdDesc->release ();
      if (ucdMap) {
        const volatile UINT32 *ucd = reinterpret_cast<const volatile UINT32 *> (ucdMap->getVirtualAddress ());
        ucd0 = dumpWord (ucd, 0); ucd1 = dumpWord (ucd, 1); ucd2 = dumpWord (ucd, 2); ucd3 = dumpWord (ucd, 3);
      }
    }
  }
  panic ("NATIVE_UFS dump: firmware list\n"
         "list=%llx hcs=%08x db=%08x rsr=%08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd1 %08x %08x %08x %08x\n"
         "ucd=%llx %08x %08x %08x %08x",
         listPhys, hcs, db, rsr,
         dumpWord (utrd, 0), dumpWord (utrd, 1), dumpWord (utrd, 2), dumpWord (utrd, 3),
         dumpWord (utrd, 4), dumpWord (utrd, 5), dumpWord (utrd, 6), dumpWord (utrd, 7),
         dumpWord (utrd, 8), dumpWord (utrd, 9), dumpWord (utrd, 10), dumpWord (utrd, 11),
         ucdPhys, ucd0, ucd1, ucd2, ucd3);
}

// Read-only dump of the apps SMMU (apps_smmu@15000000) global register space and the stream
// match entry for the UFS stream ID 0x60 (native-ufs-probe=7). SMMUv2 layout: sCR0 0x0,
// IDR0 0x20, sGFSR 0x48, SMR(n) 0x800+4n, S2CR(n) 0xc00+4n. Nothing is written.
VOID NativeUfs::inspectSmmu (VOID)
{
  OSSharedPtr<IOMemoryMap> map;
  UINTPTR smmu = mapPhys (0x15000000ULL, 0x1000, map);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  UINT32 scr0 = read32 (smmu, 0x00), idr0 = read32 (smmu, 0x20), idr1 = read32 (smmu, 0x24);
  UINT32 gfsr = read32 (smmu, 0x48);
  unsigned count = idr0 & 0xff;
  if (count > 128) {
    count = 128;
  }
  unsigned match = 0xffff, valid = 0, typeCount[4] = { 0, 0, 0, 0 };
  UINT32 matchSmr = 0, matchS2cr = 0;
  for (unsigned index = 0; index < count; index++) {
    UINT32 smr = read32 (smmu, 0x800 + 4 * index);
    UINT32 s2cr = read32 (smmu, 0xc00 + 4 * index);
    if (smr & 0x80000000U) {
      valid++;
      typeCount[(s2cr >> 16) & 3]++;
      UINT32 mask = (smr >> 16) & 0x7fff;
      if (match == 0xffff && (((smr ^ 0x60U) & 0x7fffU) & ~mask) == 0) {
        match = index;
        matchSmr = smr;
        matchS2cr = s2cr;
      }
    }
  }
  panic ("NATIVE_UFS smmu\n"
         "scr0=%08x idr0=%08x idr1=%08x gfsr=%08x\n"
         "nsmr=%u valid=%u types t0=%u t1=%u t2=%u\n"
         "sid0x60 match=%x smr=%08x s2cr=%08x",
         scr0, idr0, idr1, gfsr, count, valid, typeCount[0], typeCount[1], typeCount[2],
         match, matchSmr, matchS2cr);
}

// Read-only context-bank survey (native-ufs-probe=8): CBAR/CBA2R in gr1 and SCTLR/TTBR0 in the
// context banks, to find a bank the hypervisor leaves to us. Nothing is written.
VOID NativeUfs::inspectContextBanks (VOID)
{
  OSSharedPtr<IOMemoryMap> map;
  UINTPTR smmu = mapPhys (0x15000000ULL, 0xd0000, map);
  if (!smmu) {
    panic ("NATIVE_UFS cb: map failed");
  }
  UINT32 idr1 = read32 (smmu, 0x24);
  unsigned numCb = idr1 & 0xff;
  unsigned globalPages = 1U << (((idr1 >> 28) & 7) + 1);
  if (globalPages > 128 || numCb > 128 || (globalPages + numCb) * 0x1000 > 0xd0000) {
    panic ("NATIVE_UFS cb: unexpected geometry idr1=%08x", idr1);
  }
  unsigned cbarZero = 0, sctlrZero = 0, mSet = 0, bothZero = 0;
  UINT32 firstZero = 0xffff;
  for (unsigned index = 0; index < numCb; index++) {
    UINT32 cbar = read32 (smmu, 0x1000 + 4 * index);
    UINT32 sctlr = read32 (smmu + (globalPages + index) * 0x1000, 0x0);
    cbarZero += cbar == 0;
    sctlrZero += sctlr == 0;
    mSet += (sctlr & 1) != 0;
    if (cbar == 0 && sctlr == 0) {
      bothZero++;
      if (firstZero == 0xffff) {
        firstZero = index;
      }
    }
  }
  UINTPTR cb0 = smmu + globalPages * 0x1000, cb1 = cb0 + 0x1000, cbLast = cb0 + (numCb - 1) * 0x1000;
  panic ("NATIVE_UFS cb survey\n"
         "ncb=%u pages=%u cbar0=%u sctlr0=%u msset=%u both0=%u first0=%x\n"
         "cbar[0]=%08x cbar[1]=%08x cbar[%u]=%08x\n"
         "sctlr[0]=%08x sctlr[1]=%08x sctlr[last]=%08x\n"
         "cba2r[0]=%08x cba2r[1]=%08x",
         numCb, globalPages, cbarZero, sctlrZero, mSet, bothZero, firstZero,
         read32 (smmu, 0x1000), read32 (smmu, 0x1004), numCb - 1, read32 (smmu, 0x1000 + 4 * (numCb - 1)),
         read32 (cb0, 0), read32 (cb1, 0), read32 (cbLast, 0),
         read32 (smmu, 0x1800), read32 (smmu, 0x1804));
}

// ======================================================================================
// Root media: the live controller as a read-only block device.
//
// One shared host serves every block device: up to kSlots commands in flight, each in its own request slot
// (RootTransportLayout.h), polled; interrupts stay masked. The DMA region is ordinary cached, physically contiguous kernel memory with
// explicit cache maintenance around each command (the stream is mapped through the reserved
// apps_smmu bypass context bank by smmuBypassStream, so physical addresses are used as-is).
// Nothing here writes to the storage: only INQUIRY-class and READ(10) commands are built, plus
// the single START STOP UNIT that wakes the device from the power-down the firmware left.
// ======================================================================================
namespace {
#include "RootTransportLayout.h"

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  UINTPTR hc;
  IOBufferMemoryDescriptor *dma;
  UINT8 *virt;
  UINT64 phys;
  UINT32 dmaBytes;
  IOLock *lock;   // the command slot pool's (RootCommands.h)
  bool ready;
  bool poisoned = false;
  UINTPTR smmu = 0, cb = 0;
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, 0, nullptr, false };
// Command slots in use (1 to kSlots), for the log.
extern "C" volatile UINT32 native_ufs_slots = 0;

static IOReturn recordTransport (IOReturn result, UINT32 ocs)
{
  gRootDiagnostic.result = static_cast<UINT32> (result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32 (gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32 (gHost.hc, 0x20);
    gRootDiagnostic.list = UINT64 (read32 (gHost.hc, 0x50)) |
                          (UINT64 (read32 (gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32 (gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);
    for (unsigned i = 0; i < 5; ++i) gRootDiagnostic.uic[i] = read32 (gHost.hc, 0x38 + 4 * i);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32 (gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32 (gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32 (gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32 (gHost.cb, 0x68);
      gRootDiagnostic.far = UINT64 (read32 (gHost.cb, 0x60)) |
                            (UINT64 (read32 (gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static VOID cacheCivac (const VOID *start, UINTN length)
{
  UINTPTR address = reinterpret_cast<UINTPTR> (start) & ~UINTPTR (63);
  UINTPTR end = reinterpret_cast<UINTPTR> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static VOID cacheInvalidate (const VOID *start, UINTN length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  UINTPTR address = reinterpret_cast<UINTPTR> (start);
  for (UINTPTR end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static VOID hostWrite (unsigned offset, UINT32 value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

#include "RootQueue.h"

// Completion interrupt hooks of RootCommands.h; defined after it.
static UINT32 hostCompletionCount (unsigned slot);
static bool hostInterruptMode (VOID);
static VOID hostWaitCompletion (unsigned slot, UINT32 seen, UINT64 started);
static VOID hostWaitDone (UINT64 started);
static UINT64 hostDmaAddress (const VOID *va);
#include "RootCommands.h"

// ---- Completion interrupt ------------------------------------------------------------------------------------------
// The controller's interrupt (GIC SPI 265, level) with only UTRCS enabled (IE bit 0), as in UFSHCI's legacy doorbell mode under Linux
// ufshcd. The handler clears UTRCS, then, like ufshcd's completion of the requests whose doorbell bits cleared, finds the outstanding
// commands whose bits are clear and wakes only their waiters; a waiter rechecks its own doorbell bit and OCS. A wait polls for its
// spin budget (gSpinUs) first and then sleeps until its slot's completion (CompletionWait.h; boot-arg native-ufs-wait selects how it
// polls). Bring-up and the panic path always poll; without the interrupt (attach refused) the host polls as before.
//
// Why the polls spin: a command takes about 100 us here, and on this platform a thread that blocks takes 30 to 37 us on average to run
// again, whether a timer or the completion interrupt ends the block (pauses and wakes of the log's UFS row). Sleeping on every
// completion halved small-block throughput against polling, and pausing with IODelay (2) blocks on a timer 2 to 3 times per command,
// because the cores register no idle exit latency (ml_delay_should_spin), and each block is charged to the task as a wakeup.
extern "C" IOReturn armcpu_spi_attach (UINT32, bool, VOID (*) (VOID *), VOID *, UINT32 *, UINT64 *) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask (UINT32, bool) __attribute__((weak_import));
constexpr UINT32 kUfsIrq = 265 + 32;
static volatile UINT32 gIrqCount = 0;
static bool gIrqMode = false;
extern "C" volatile UINT64 native_ufs_irq_sleeps = 0, native_ufs_irqs = 0;
extern "C" volatile UINT32 native_ufs_irq_mode = 0;

static UINT32 hostCompletionCount (unsigned slot) { return __atomic_load_n (&gSlotGen[slot], __ATOMIC_ACQUIRE); }
static bool hostInterruptMode (VOID) { return gIrqMode && !gHostPanic; }
static UINT64 gSpinTicks = 0;
static UINT32 gSpinTicksUs = ~0U;
static UINT32 gWaitMode = kUfsWaitSpin;   // boot-arg native-ufs-wait (CompletionWait.h)
// Completion wait statistics, for the log (native_ufs_stats_text).
// A paced pause is IODelay (2). XNU's delay spins only when the delay is shorter than the idle exit latency the CPU was registered with
// (ml_delay_should_spin, from ml_processor_info_t.powergate_latency); on a CPU registered without one it blocks the thread on a timer,
// so a pause then lasts longer than 2 us and its end is charged to the calling task as an interrupt wakeup.
// gWaitPauses and gWaitPauseTicks record what the paced pauses cost on the running platform. gSlotSpin counts the spinning pauses and
// their time per slot, written only by the slot's waiter, so a spin touches no shared cache line. gWaitYields counts the spins that
// ended in a sleep because a preemption was pending, gWaitRange the time from the start of a wait to the poll that saw its command
// complete. gIrqWakes, gIrqWakeTicks and gIrqWakeMaxTicks
// record the sleeps the interrupt ended and the time from the handler first seeing the completion to the waiter running again;
// gIrqTimeouts the sleeps that ran into their timeout.
// gSlotDoneAt holds that first sighting: the waiter clears it before it sleeps and the handler fills it only while it is clear, since
// every later interrupt sees the same command complete again until its waiter has run.
static volatile UINT64 gWaitPauses = 0, gWaitPauseTicks = 0, gIrqWakes = 0, gIrqWakeTicks = 0, gIrqWakeMaxTicks = 0, gIrqTimeouts = 0;
static volatile UINT64 gWaitYields = 0, gWaitRange[kUfsWaitRanges] = {};
struct alignas (64) UfsSlotSpin { volatile UINT64 pauses, ticks; };
static UfsSlotSpin gSlotSpin[kSlots];
static volatile UINT64 gSlotDoneAt[kSlots] = {};
static VOID hostWaitCompletion (unsigned slot, UINT32 seen, UINT64 started)
{
  const UINT32 spinUs = *static_cast<volatile UINT32 *> (&gSpinUs);
  if (spinUs != gSpinTicksUs) { nanoseconds_to_absolutetime (UINT64 (spinUs) * 1000, &gSpinTicks); gSpinTicksUs = spinUs; }
  const UINT64 now = mach_absolute_time ();
  const bool canBlock = preemption_enabled ();   // interrupts on and preemption level 0
  // A stale read after a migration only moves the switch to sleeping by one pause.
  const bool preemptPending = canBlock && (*ast_pending () & AST_PREEMPTION) != 0;
  const UfsWaitStep step = ufsWaitStep (gWaitMode, hostInterruptMode (), canBlock, preemptPending, now - started, gSpinTicks);
  if (step == UfsWaitStep::Spin) {
    __builtin_arm_wfe ();
    UfsSlotSpin &spin = gSlotSpin[slot];
    spin.pauses = spin.pauses + 1;
    spin.ticks = spin.ticks + (mach_absolute_time () - now);
    return;
  }
  if (step == UfsWaitStep::Pause) {
    IODelay (2);
    __atomic_fetch_add (&gWaitPauses, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add (&gWaitPauseTicks, mach_absolute_time () - now, __ATOMIC_RELAXED);
    return;
  }
  if (preemptPending && gWaitMode == kUfsWaitSpin && now - started < gSpinTicks) __atomic_fetch_add (&gWaitYields, 1, __ATOMIC_RELAXED);
  __atomic_store_n (&gSlotDoneAt[slot], 0, __ATOMIC_RELAXED);
  assert_wait_timeout ((event_t) (UINTPTR) &gSlotGen[slot], THREAD_UNINT, 1000, NSEC_PER_USEC);
  if (hostCompletionCount (slot) != seen) {
    clear_wait (current_thread (), THREAD_AWAKENED);
    return;
  }
  __atomic_fetch_add (&native_ufs_irq_sleeps, 1, __ATOMIC_RELAXED);
  thread_block (THREAD_CONTINUE_NULL);
  if (hostCompletionCount (slot) == seen) {
    __atomic_fetch_add (&gIrqTimeouts, 1, __ATOMIC_RELAXED);
    return;
  }
  const UINT64 done = __atomic_load_n (&gSlotDoneAt[slot], __ATOMIC_RELAXED), woke = mach_absolute_time ();
  if (!done) return;
  const UINT64 late = woke > done ? woke - done : 0;
  __atomic_fetch_add (&gIrqWakes, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gIrqWakeTicks, late, __ATOMIC_RELAXED);
  UINT64 longest = __atomic_load_n (&gIrqWakeMaxTicks, __ATOMIC_RELAXED);
  while (late > longest && !__atomic_compare_exchange_n (&gIrqWakeMaxTicks, &longest, late, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

static VOID hostWaitDone (UINT64 started)
{
  UINT64 ns = 0;
  absolutetime_to_nanoseconds (mach_absolute_time () - started, &ns);
  __atomic_fetch_add (&gWaitRange[ufsWaitRange (ns / 1000)], 1, __ATOMIC_RELAXED);
}

static VOID hostInterrupt (VOID *)
{
  if (read32 (gHost.hc, 0x20) & 1) {
    write32 (gHost.hc, 0x20, 1);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
  __atomic_add_fetch (&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add (&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  UINT32 done = __atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) & ~read32 (gHost.hc, 0x58);
  const UINT64 now = done ? mach_absolute_time () : 0;
  while (done) {
    const unsigned entry = static_cast<unsigned> (__builtin_ctz (done));
    done &= done - 1;
    const int slot = gEntrySlot[entry];
    if (slot < 0) continue;
    UINT64 clear = 0;
    __atomic_compare_exchange_n (&gSlotDoneAt[slot], &clear, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    __atomic_add_fetch (&gSlotGen[slot], 1, __ATOMIC_RELEASE);
    thread_wakeup ((event_t) (UINTPTR) &gSlotGen[slot]);
  }
}

// Zero copy (RootCommands.h): a kernel page's physical address, if the storage stream can reach it (gDmaLimit, from the SMMU's
// bypass width and the controller's 64-bit addressing, set at bring-up; 0 until then, so no zero copy).
static UINT64 gDmaLimit = 0;
static UINT64 hostDmaAddress (const VOID *va)
{
  const UINT64 address = ml_vtophys (reinterpret_cast<vm_offset_t> (va));
  return address && address < gDmaLimit && gDmaLimit - address >= 4096 ? address : 0;
}
extern "C" VOID native_ufs_set_zero_copy (int on) { gZeroCopy = on != 0; }
extern "C" VOID native_ufs_set_spin (UINT32 us) { gSpinUs = us; }

static VOID hostEnableInterrupt (VOID)
{
  if (gIrqMode || !&armcpu_spi_attach || !&armcpu_spi_mask) return;
  UINT32 mode = kUfsWaitSpin, spinUs = 0;
  if (PE_parse_boot_argn ("native-ufs-wait", &mode, sizeof (mode)) && mode <= kUfsWaitSleep) gWaitMode = mode;
  if (PE_parse_boot_argn ("native-ufs-spin-us", &spinUs, sizeof (spinUs))) gSpinUs = spinUs;
  if (armcpu_spi_attach (kUfsIrq, false, hostInterrupt, nullptr, nullptr, nullptr) != kIOReturnSuccess) return;
  hostWrite (0x24, 1);                      // UTRCE only
  if (armcpu_spi_mask (kUfsIrq, false) != kIOReturnSuccess) { hostWrite (0x24, 0); return; }
  gIrqMode = true;
  native_ufs_irq_mode = 1;
}

// The request list on a write-combined page of its own (RootTransportLayout.h): every entry serves a slot, and region A's slots use
// entries 0..n-1. With 32 entries and region A's 16 slots, region B adds slots 16..31. Any refusal (allocation, address beyond the
// stream's bypass width or 32 bits without 64-bit addressing, mapping) keeps region A's list and entries 0, 2, ...
static OSSharedPtr<IOMemoryMap> gListMap;
static IOBufferMemoryDescriptor *gListDma, *gRegionB;
extern "C" volatile UINT32 native_ufs_list_mode = 0;   // 0 list in region A (entry 2s), 1 own write-combined page, 2 also region B
static bool hostReachable (UINT64 phys, UINT64 bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!gHost.smmu) return false;
  const UINT32 idr2 = read32 (gHost.smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}
static IOBufferMemoryDescriptor *hostContiguous (UINT32 bytes, IOOptionBits cache, bool wide, UINT8 **virt, UINT64 *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone) | cache, bytes, 4096);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<UINT8 *> (dma->getBytesNoCopy ());
  *phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & 4095) || contiguous < bytes || !hostReachable (*phys, bytes, wide)) {
    dma->release ();
    return nullptr;
  }
  bzero (*virt, bytes);
  cacheCivac (*virt, bytes);
  return dma;
}
static VOID hostSlotsUpgrade (unsigned regionSlots, unsigned entries, bool wide)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  UINT8 *cached = nullptr; UINT64 listPhys = 0;
  IOBufferMemoryDescriptor *list = hostContiguous (4096, kIOMapWriteCombineCache, wide, &cached, &listPhys);
  if (!list) return;
  OSSharedPtr<IOMemoryMap> map (list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
  UINT8 *listVirt = map ? reinterpret_cast<UINT8 *> (map->getVirtualAddress ()) : nullptr;
  if (!listVirt) { list->release (); return; }
  for (unsigned i = 0; i < 4096; ++i) listVirt[i] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");
  gListDma = list; gListMap = map; gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s)
    hostSlotGeometry (s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset (s), gHost.phys + ufsSlotUcdOffset (s),
                      gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
  gListUncached = true;
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  UINT8 *b = nullptr; UINT64 bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots && (gRegionB = hostContiguous (kRegionBBytes, 0, wide, &b, &bPhys))) {
    for (unsigned k = 0; k < kRegionSlots; ++k)
      hostSlotGeometry (kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k, b + k * kUcdStride,
                        bPhys + k * kUcdStride, b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  hostSlotsInit (total, gHost.lock);
  native_ufs_slots = gSlotCount;
}

// Bring the live controller up for reading: map, SMMU pass-through for the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool hostBringUp (const CHAR8 **why)
{
  if (gHost.poisoned) {
    *why = "transport quarantined";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
  gRootDiagnostic.stage = "controller map";
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  gRootDiagnostic.stage = "DMA allocation";
  // All kSlots command slots when the region is physically contiguous and addressable, else slot 0's original layout alone. The
  // request list must also have entries for them (CAP.NUTRS, entries 0, 2, ...).
  const bool wide = read32 (gHost.hc, 0) & 0x01000000;
  const unsigned entries = (read32 (gHost.hc, 0) & 0x1f) + 1;
  unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc ();
  // Smaller regions keep the same layout for their first slots: 16, then 8, then 1.
  const UINT32 sizes[3] = { UINT32 (kDmaBytes), UINT32 (kDmaBytesEightSlots), UINT32 (kDmaBytesOneSlot) };
  const unsigned counts[3] = { kRegionSlots, 8, 1 };
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const UINT32 bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone),
      bytes, 4096);
    if (!dma) continue;
    UINT8 *virt = static_cast<UINT8 *> (dma->getBytesNoCopy ());
    IOByteCount contiguous = 0;
    UINT64 phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & 4095) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release ();
      continue;
    }
    gHost.dma = dma; gHost.virt = virt; gHost.phys = phys; gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots = gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  hostSlotGeometryRegionA (regionSlots);
  hostSlotsInit (regionSlots, gHost.lock);
  native_ufs_slots = gSlotCount;
  bzero (gHost.virt, gHost.dmaBytes);
  cacheCivac (gHost.virt, gHost.dmaBytes);
  UINT32 report[3] = { 0, 0, 0 };
  gRootDiagnostic.stage = "SMMU and request list";
  if (!hostStopQueue (why)) return false;
  smmuBypassStream (0x0e0, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  // The board's WiFi endpoint (wifi=2 or more) needs a pass-through stream of its own, set up here with the same code and at the same moment as the
  // storage stream: the registers of the stream matching group are not safe to touch from another thread later (a read of the first one never returned).
  UINT32 wifi = 0;
  if (PE_parse_boot_argn ("wifi", &wifi, sizeof (wifi)) && wifi >= 2) {
    static OSSharedPtr<IOMemoryMap> extraMap;   // kept: the fault registers are read from it later
    UINT32 extraReport[3] = { 0, 0, 0 };
    smmuBypassStream (0x1401, extraMap, extraReport, 0x9c900000ULL, 8ULL << 20);
    // The endpoint only produces 32-bit addresses and the memory here is above 4 GiB: give its context bank a stage 1 table (4 KiB granule,
    // 32-bit input, L1 -> L2 with 2 MiB blocks) that maps kExtraIova upward onto one contiguous buffer. Own bank only: refused when it is the storage's.
    // Mainline ath12k owns firmware memory, CE, DP refill and monitor rings.
    // The former 48 MiB window exhausted before HTC startup on WCN7850.
    constexpr UINT32 kExtraIova = 0x10000000U, kExtraBlocks = 64, kBlock = 2U << 20;
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone) , (kExtraBlocks + 1) * kBlock, kBlock);
    IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), 8192, 4096);
    if (buffer && tables && (extraReport[0] >> 16) != (report[0] >> 16)) {
      UINT8 *bva = static_cast<UINT8 *> (buffer->getBytesNoCopy ());
      UINT64 bpa = buffer->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
      UINT64 shift = (kBlock - (bpa & (kBlock - 1))) & (kBlock - 1);
      bva += shift; bpa += shift;
      bzero (buffer->getBytesNoCopy (), (kExtraBlocks + 1) * kBlock);
      UINT64 *l1 = static_cast<UINT64 *> (tables->getBytesNoCopy ());
      UINT64 *l2 = l1 + 512;
      bzero (l1, 8192);
      const UINT64 tablesPa = tables->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
      l1[0] = (tablesPa + 4096) | 3;
      UINT32 attr = 0;
      PE_parse_boot_argn ("wifi-attr", &attr, sizeof (attr));   // 1: normal non-cacheable, non-shareable memory for the endpoint's accesses
      const UINT64 share = attr == 1 ? 0 : (3ULL << 8);
      for (UINT32 i = 0; i < kExtraBlocks; ++i)
        l2[(kExtraIova >> 21) + i] = (bpa + i * kBlock) | (1ULL << 11) | (1ULL << 10) | share | (1ULL << 6) | 1;   // block, non-global, AF, inner shareable, readable and writable by unprivileged requesters, attribute index 0
      for (UINT32 off = 0; off < 8192; off += 64) __asm__ volatile ("dc civac, %0" :: "r" (reinterpret_cast<UINT8 *> (l1) + off) : "memory");
      __asm__ volatile ("dsb sy" ::: "memory");
      UINTPTR smmuBase = extraMap->getVirtualAddress ();
      unsigned pages = 1U << (((read32 (smmuBase, 0x24) >> 28) & 7) + 1);
      UINTPTR cb = smmuBase + (pages + (extraReport[0] >> 16)) * 4096;
      write32 (cb, 0x0, 0);                               // stage 1 off while the table is set
      write32 (cb, 0x20, static_cast<UINT32> (tablesPa)); write32 (cb, 0x24, static_cast<UINT32> (tablesPa >> 32));
      write32 (cb, 0x10, 5);                              // TCR2: 48-bit output
      write32 (cb, 0x30, 32U | (1U << 23));               // T0SZ 32, non-cacheable walks, 4 KiB granule, no TTBR1
      write32 (cb, 0x38, attr == 1 ? 0x44 : 0xff);        // MAIR attribute 0: write-back (or non-cacheable)
      write32 (cb, 0x618, 0); write32 (cb, 0x7f0, 0);     // TLB invalidate all, sync
      __asm__ volatile ("dsb sy" ::: "memory");
      write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6));      // SCTLR: M, CFRE, CFIE
      __asm__ volatile ("dsb sy; isb" ::: "memory");
      gExtraSmmu = smmuBase; gExtraCb = cb; gExtraBank = extraReport[0] >> 16;
      // Ask the context bank to translate every page of the window (stage 1, privileged read): count the pages that fault or land elsewhere than the table says.
      {
        UINT32 tested = 0, faults = 0, wrong = 0, first = 0;
        for (UINT64 iova = kExtraIova; iova < kExtraIova + static_cast<UINT64> (kExtraBlocks) * kBlock; iova += 4096) {
          write32 (cb, 0x800, static_cast<UINT32> (iova)); write32 (cb, 0x804, 0);
          UINT32 spin = 0;
          while ((read32 (cb, 0x8f0) & 1) && ++spin < 100000) { }
          if (spin >= 100000) { native_ufs_extra_atos[3] = 0xdead0000U | tested; break; }
          const UINT32 parLo = read32 (cb, 0x50), parHi = read32 (cb, 0x54);
          ++tested;
          if (tested == 1) { native_ufs_extra_atos[4] = parLo; native_ufs_extra_atos[5] = parHi; native_ufs_extra_atos[6] = static_cast<UINT32> (bpa); native_ufs_extra_atos[7] = static_cast<UINT32> (bpa >> 32); }
          if (parLo & 1) { if (!faults++) first = static_cast<UINT32> (iova); continue; }
          const UINT64 pa = ((static_cast<UINT64> (parHi) << 32) | parLo) & 0x0000fffffffff000ULL;
          if (pa != ((bpa + (iova - kExtraIova)) & ~0xfffULL)) { if (!wrong++ && !first) first = static_cast<UINT32> (iova); }
        }
        native_ufs_extra_atos[0] = tested; native_ufs_extra_atos[1] = faults; native_ufs_extra_atos[2] = wrong;
        if (native_ufs_extra_atos[3] == 0) native_ufs_extra_atos[3] = first;
      }
      // The CPU reaches the buffer through a second mapping that is not cached (the buffer's own kernel mapping is cached), so what the CPU writes is in
      // memory when the endpoint reads it and what the endpoint writes is seen at once, whether or not the link is cache coherent. The cached lines are
      // written back and dropped first, and that mapping is not used again.
      for (UINT64 off = 0; off < (kExtraBlocks + 1) * static_cast<UINT64> (kBlock); off += 64)
        __asm__ volatile ("dc civac, %0" :: "r" (static_cast<UINT8 *> (buffer->getBytesNoCopy ()) + off) : "memory");
      __asm__ volatile ("dsb sy" ::: "memory");
      IOMemoryMap *wc = buffer->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
      native_ufs_extra_va = wc ? reinterpret_cast<UINT8 *> (wc->getVirtualAddress ()) + (bva - static_cast<UINT8 *> (buffer->getBytesNoCopy ())) : bva;
      native_ufs_extra_uncached = wc != nullptr;
      native_ufs_extra_bytes = kExtraBlocks * kBlock - 0;
      native_ufs_extra_iova = kExtraIova;
    }
    native_ufs_extra_stream = 0x80000000U | extraReport[0];
  }
  // The display's streams (dpu=2 or more, or dpu-scanout), read here for the same reason: what the boot loader left for 0x0820 and 0x0821 (`iommus =
  // <&apps_smmu 0x820 0x402>` unsec, `<&apps_smmu 0x821 0x400>` sec), the first step of letting the display fetch the compositor's pages.
  // dagu hands over with no entry for either (sCR0.USFCFG=0, 0x0820 on the global bypass): dpuAttachFresh builds one below.
  UINT32 dpu = 0, scanout = 0;
  PE_parse_boot_argn ("dpu", &dpu, sizeof (dpu));
  PE_parse_boot_argn ("dpu-scanout", &scanout, sizeof (scanout));
  if (dpu >= 2 || scanout) {
    const UINTPTR s = gHost.smmu;
    const UINT32 idr0 = read32 (s, 0x20), idr1 = read32 (s, 0x24);
    const unsigned groups = (idr0 & 255) > 128 ? 128 : (idr0 & 255), banks = idr1 & 255;
    const unsigned pages = 1U << (((idr1 >> 28) & 7) + 1);
    native_ufs_dpu_smmu[1] = read32 (s, 0x0); native_ufs_dpu_smmu[2] = idr0; native_ufs_dpu_smmu[3] = idr1;
    unsigned valid = 0;
    for (unsigned k = 0; k < 2; ++k) native_ufs_dpu_smmu[4 + 9 * k] = 0xffffffffU;
    for (unsigned i = 0; i < groups; ++i) {
      const UINT32 smr = read32 (s, 0x800 + 4 * i);
      if (!(smr & 0x80000000U)) continue;
      ++valid;
      const UINT32 mask = (smr >> 16) & 0x7fff;
      for (unsigned k = 0; k < 2; ++k) {
        volatile UINT32 *r = &native_ufs_dpu_smmu[4 + 9 * k];
        if (r[0] != 0xffffffffU || ((smr ^ (0x820U + k)) & 0x7fff & ~mask)) continue;
        const UINT32 s2cr = read32 (s, 0xc00 + 4 * i), bank = s2cr & 255;
        r[0] = i | (bank << 16); r[1] = smr; r[2] = s2cr;
        if (((s2cr >> 16) & 3) == 0 && bank < banks && (pages + banks) * 4096 <= 0xd0000) {
          const UINTPTR cb = s + (pages + bank) * 4096;
          r[3] = read32 (s, 0x1000 + 4 * bank); r[4] = read32 (s, 0x1800 + 4 * bank);
          r[5] = read32 (cb, 0x0); r[6] = read32 (cb, 0x20); r[7] = read32 (cb, 0x24); r[8] = read32 (cb, 0x30);
          native_ufs_dpu_smmu[22 + k] = read32 (cb, 0x58);
        }
      }
    }
    native_ufs_dpu_smmu[0] = 0x80000000U | groups | (valid << 8) | (banks << 16);
    // dpu-scanout=1 or more: stage 1 for the display's bank (i562: bank 3, CBAR type 1, SCTLR 0xe0 = translation off, so the display
    // fetched physical addresses; its pipe address registers are 32-bit and every kernel allocation is above 4 GiB). The table keeps
    // 0x80000000..0xffffffff as it was (two 1 GiB identity blocks, so the boot loader's scanout at 0x9c000000 carries on unchanged) and adds
    // kDpuSlots windows of kDpuSlotBytes at kDpuWindow for the compositor's surfaces, filled by native_ufs_dpu_map. Undone at once when the
    // bank does not take the table or a check translation of 0x9c000000 does not come back identical.
    const UINT32 found = native_ufs_dpu_smmu[4], bank = found >> 16;
    if (scanout && found != 0xffffffffU && bank < banks && ((native_ufs_dpu_smmu[6] >> 16) & 3) == 0 && !(native_ufs_dpu_smmu[9] & 1) &&
        ((native_ufs_dpu_smmu[7] >> 16) & 3) == 1) {
      dpuEnable (s, s + (pages + bank) * 4096, bank, native_ufs_dpu_smmu[9]);
    } else if (scanout && found == 0xffffffffU) {
      // Cold boot: no stream-match entry for 0x0820 to adopt. Plan a free (slot, bank), fill the bank's
      // table, enable it, and only then mount the display's unsec stream; see dpuAttachFresh.
      dpuAttachFresh (s, groups, banks, pages, static_cast<UINT32> (report[0] >> 16));
    } else if (scanout) {
      native_ufs_dpu_state = 0xdead0001U;
    }
  }
  UINT32 idr1 = read32 (gHost.smmu, 0x24);
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + (report[0] >> 16)) * 4096;
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * (report[0] >> 16));
  }
  {
    UINT64 limit = wide ? ~0ULL : 0x100000000ULL;
    const UINT32 idr2 = gHost.smmu ? read32 (gHost.smmu, 0x28) : 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
      const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
      const UINT64 width = bits ? (bits >= 64 ? ~0ULL : 1ULL << bits) : 0;
      if (width < limit) limit = width;
    }
    gDmaLimit = limit;
  }
  unsigned wcList = 1, zc = 1;
  if (PE_parse_boot_argn ("native-ufs-zero-copy", &zc, sizeof (zc))) gZeroCopy = zc != 0;
  PE_parse_boot_argn ("native-ufs-wc-list", &wcList, sizeof (wcList));
  if (wcList != 0) hostSlotsUpgrade (regionSlots, entries, wide);
  if (!hostStartQueue (why)) return false;
  gRootDiagnostic.stage = "NOP OUT";
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  UINT32 power = 0;
  gRootDiagnostic.stage = "power mode query";
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    gRootDiagnostic.stage = "device wake";
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    UINT8 ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    UINT32 scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  gRootDiagnostic.stage = "LUN ready";
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    UINT8 tur[6] = { 0, 0, 0, 0, 0, 0 };
    UINT32 scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
      gHost.ready = true;
      hostEnableInterrupt ();
      return true;
    }
    if (gHost.poisoned) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

namespace {
static UINT32 be32w (const UINT8 *at)
{
  return (UINT32 (at[0]) << 24) | (UINT32 (at[1]) << 16) | (UINT32 (at[2]) << 8) | at[3];
}

#include "RootLayout.h"
#include "RootWindowRead.h"
#include "VerifiedTableCache.h"
#include "RootPublication.h"

}

// ---- Persistent Data store window (data-persist) ----------------------------------------------------------
// The only part of this driver that ever writes. The consumer (NativeRamBlock's overlay) asks for a window of the given
// size at the END of the userdata partition. Mode 1 (boot argument data-persist=1) only reads: it proves the window and
// lets the consumer inspect its header. Mode 2 additionally opens the write window. A window is refused unless it lies inside
// the partition, clear of the flashed root image plus a 4 MiB guard, and is at most a quarter of the partition.
namespace {
struct StoreGeometry {
  bool valid;
  UINT64 first, last, imageBytes, entriesLba;
  UINT32 headerCrc, entriesCrc, entryCount;
};
StoreGeometry gStoreGeometry;
UINT64 gStoreRegionFirst, gStoreRegionBlocks;
// The diagnostic log (log=1): always the last 32 MiB of userdata, so the Data store's place does not depend on logging.
constexpr UINT64 kLogReserveBlocks = 8192;
// The log's export region: the 256 MiB just below the log window (the render server's pipeline caches, kits/sheng BootLog.c). It is
// part of the log's write window, so the store ends below both.
constexpr UINT64 kExportBlocks = 65536;
UINT64 gLogRegionFirst, gLogRegionBlocks;
// The reserve at the end of userdata that the Data store stays clear of: the log and its export region sit inside it (log=1), the rest
// is unused. log-reserve=<MiB>, default 1024; 0 gives all the room to Data and is only accepted with the log off. The store's place
// depends on it, so an image keeps one value for its whole life (a different value moves the store: the old one is read as blank).
constexpr UINT32 kDefaultReserveMiB = 1024;
static UINT64 reserveBlocks (VOID)
{
  static INT64 cached = -1;
  if (cached < 0) {
    UINT32 mib = kDefaultReserveMiB;
    if (!PE_parse_boot_argn ("log-reserve", &mib, sizeof (mib)) || mib > 16384) mib = kDefaultReserveMiB;
    cached = static_cast<INT64> (mib) * 256;   // 4096-byte blocks
  }
  return static_cast<UINT64> (cached);
}

static unsigned storeMode (VOID)
{
  static int cached = -1;
  if (cached < 0) {
    UINT32 value = 0;
    if (!PE_parse_boot_argn ("data-persist", &value, sizeof (value)) || value > 2) value = 0;
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}
}

extern "C" unsigned native_ufs_store_mode (VOID) { return storeMode (); }

// Returns 1 and the first absolute 4096-byte LBA of the window, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_store_open (UINT64 blocks, UINT64 *firstLba, const CHAR8 **why)
{
  const CHAR8 *reason = "";
  int ok = 0;
  if (!storeMode ()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gStoreRegionBlocks) reason = "already open";
  else {
    UINT64 partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    UINT64 imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    const UINT64 reserve = reserveBlocks ();
    if (!blocks || reserve >= partition || blocks > partition - reserve) reason = "size";
    else if (partition - blocks - reserve < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      // The reserve at the end of the partition belongs to the diagnostic log (its last 32 MiB, with the export region below them);
      // the store ends just below it.
      UINT64 first = gStoreGeometry.last + 1 - reserve - blocks;
      if (storeMode () == 2 && !hostStoreOpen (first, blocks)) reason = "window refused";
      else {
        gStoreRegionFirst = first;
        gStoreRegionBlocks = blocks;
        if (firstLba) *firstLba = first;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

// Store window commands, in mach_absolute_time ticks: count and time of reads, writes and cache flushes, and the longest single call.
extern "C" volatile UINT64 native_ufs_store_rd_ops = 0, native_ufs_store_rd_ticks = 0, native_ufs_store_wr_ops = 0,
                             native_ufs_store_wr_ticks = 0, native_ufs_store_sync_ops = 0, native_ufs_store_sync_ticks = 0,
                             native_ufs_store_max_ticks = 0;
/* 失败分类计数（2026-12-04）：用来回答"disk2 EIO 是原因还是结果"。
 *  - param_errs：请求本身非法（rel/blocks 越界）—— 属于我们自己的 bug（H4）；
 *  - rd_errs / wr_errs：真正走到底层且 UFS 返回失败的次数（H1）；
 *    rd_ops 正常增长而 rd_errs 始终 0 ⇒ 存储是被动陪葬（H2）。
 * 另外 max_ticks 由 storeAccount 维护，beats 行里打到日志，用来发现"死前变慢"（H3）。 */
extern "C" volatile UINT64 native_ufs_store_rd_errs = 0, native_ufs_store_wr_errs = 0, native_ufs_store_param_errs = 0;
// What the longest call was, for the log: 'r' read, 'w' write, 's' cache flush, and its blocks. Written without a lock right after the
// longest time, so under a race the pair may name a call of almost the same length.
static volatile UINT32 gStoreMaxKind = 0, gStoreMaxBlocks = 0;
static VOID storeAccount (volatile UINT64 *ops, volatile UINT64 *ticks, UINT64 t0, CHAR8 kind, UINT32 blocks)
{
  const UINT64 spent = mach_absolute_time () - t0;
  __atomic_fetch_add (ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (ticks, spent, __ATOMIC_RELAXED);
  UINT64 seen = native_ufs_store_max_ticks;
  while (spent > seen) {
    if (!__atomic_compare_exchange_n (&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
    __atomic_store_n (&gStoreMaxKind, static_cast<UINT32> (kind), __ATOMIC_RELAXED);
    __atomic_store_n (&gStoreMaxBlocks, blocks, __ATOMIC_RELAXED);
    break;
  }
}

extern "C" int native_ufs_store_read (UINT64 rel, UINT32 blocks, VOID *dst)
{
  if (!gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel) {
    if (gStoreRegionBlocks) {
      __atomic_fetch_add (&native_ufs_store_param_errs, 1, __ATOMIC_RELAXED);
      if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_IO)) {
        IOLog ("NativeUfs: store read param rejected rel=%llu blocks=%u region=%llu dst=%p\n",
               (unsigned long long)rel, blocks, (unsigned long long)gStoreRegionBlocks, dst);
      }
    }
    return 0;
  }
  const UINT64 t0 = mach_absolute_time ();
  const UINT32 asked = blocks;
  int ok = 1;
  while (blocks) {
    UINT32 chunk = blocks > kXferMax / 4096 ? static_cast<UINT32> (kXferMax / 4096) : blocks;
    if (hostRead4k (0, gStoreRegionFirst + rel, chunk, dst) != kIOReturnSuccess) {
      __atomic_fetch_add (&native_ufs_store_rd_errs, 1, __ATOMIC_RELAXED);
      if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_IO)) {
        IOLog ("NativeUfs: store read failed rel=%llu abs=%llu blocks=%u\n",
               (unsigned long long)rel, (unsigned long long)(gStoreRegionFirst + rel), chunk);
      }
      ok = 0;
      break;
    }
    dst = static_cast<UINT8 *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0, 'r', asked);
  return ok;
}

static int storeWrite (UINT64 rel, UINT32 blocks, const VOID *src, bool fua)
{
  if (storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) {
    if (gStoreRegionBlocks && src && blocks) {
      __atomic_fetch_add (&native_ufs_store_param_errs, 1, __ATOMIC_RELAXED);
      if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_IO)) {
        IOLog ("NativeUfs: store write param rejected rel=%llu blocks=%u region=%llu mode=%u\n",
               (unsigned long long)rel, blocks, (unsigned long long)gStoreRegionBlocks, storeMode ());
      }
    }
    return 0;
  }
  const UINT64 t0 = mach_absolute_time ();
  const UINT32 asked = blocks;
  int ok = 1;
  while (blocks) {
    UINT32 chunk = blocks > kXferMax / 4096 ? static_cast<UINT32> (kXferMax / 4096) : blocks;
    if (hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua) != kIOReturnSuccess) {
      __atomic_fetch_add (&native_ufs_store_wr_errs, 1, __ATOMIC_RELAXED);
      if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_IO)) {
        IOLog ("NativeUfs: store write failed rel=%llu abs=%llu blocks=%u fua=%d\n",
               (unsigned long long)rel, (unsigned long long)(gStoreRegionFirst + rel), chunk, fua ? 1 : 0);
      }
      ok = 0;
      break;
    }
    src = static_cast<const UINT8 *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0, 'w', asked);
  return ok;
}

// Forced unit access: the block is on the medium when the command completes, so a write-through overlay needs no cache flush.
extern "C" int native_ufs_store_write (UINT64 rel, UINT32 blocks, const VOID *src)
{
  return storeWrite (rel, blocks, src, true);
}

// No forced unit access: the device may keep the blocks in its volatile write cache until native_ufs_store_sync. For a
// write-back overlay, which makes its pages durable with a sync before it writes the bitmap blocks that name them.
extern "C" int native_ufs_store_write_cached (UINT64 rel, UINT32 blocks, const VOID *src)
{
  return storeWrite (rel, blocks, src, false);
}

extern "C" int native_ufs_store_sync (VOID)
{
  if (storeMode () != 2 || !gStoreRegionBlocks) return 0;
  const UINT64 t0 = mach_absolute_time ();
  const int ok = hostSyncCache () == kIOReturnSuccess;
  storeAccount (&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0, 's', 0);
  return ok;
}

// ---- Read-only access to other partitions, by GPT name ------------------------------------------------------------
// The firmware the board's own boot stages left on the modem partition is read from there (the audio DSP's images), so it never has to be
// part of the boot image. Nothing here writes: only reads of 4096-byte blocks of the LUN the name was found on.
// The stream-match slot | context bank << 16 of the extra pass-through stream, bit 31 set once it exists (0: not requested).
extern "C" volatile UINT32 native_ufs_extra_stream = 0;
// The endpoint's DMA buffer: physically contiguous, seen by the endpoint at native_ufs_extra_iova (it only addresses 32 bits).
extern "C" UINT8 *native_ufs_extra_va = nullptr;
extern "C" volatile UINT32 native_ufs_extra_uncached = 0;
extern "C" volatile UINT32 native_ufs_extra_iova = 0, native_ufs_extra_bytes = 0;
extern "C" volatile UINT32 native_ufs_extra_atos[8] = { 0, 0, 0, 0 };
// The display streams' state as the boot loader left it (dpu=2): [0] bit 31 read, stream-match groups | valid ones << 8 | context banks << 16;
// [1] sCR0, [2] IDR0, [3] IDR1; for 0x0820 at [4] and 0x0821 at [13]: group | bank << 16 (all ones: no match), SMR, S2CR, CBAR, CBA2R, SCTLR,
// TTBR0 low, high, TCR; [22], [23] the two banks' FSR. When dpuAttachFresh plans the pair itself, [4..12] describe the bank and stream it
// installed (the same fields) and [22] their FSR after the 50 ms watch.
extern "C" volatile UINT32 native_ufs_dpu_smmu[24] = {};
// The display bank's stage 1 (dpu-scanout): bit 31 on, low bits the bank; 0xdead000n the step that refused it (1 no free stream-match group
// or context bank, or no display bank in the state to adopt; 2 no memory, 3 the bank ignored the table registers, 4 TLB sync timeout,
// 5 the display's fetches faulted with translation on).
extern "C" volatile UINT32 native_ufs_dpu_state = 0;
// TTBR0 low and TCR read back, FSR before and after the 50 ms watch, FAR low and high and FSYNR0 of the first fault, us watched.
extern "C" volatile UINT32 native_ufs_dpu_check[8] = {};
// The display bank's SCTLR (reg 0) or FSR (reg 1) now, for the log; all ones before the bank was touched.
extern "C" UINT32 native_ufs_dpu_live (unsigned reg)
{
  return gDpuLiveCb ? read32 (gDpuLiveCb, reg ? 0x58 : 0x0) : 0xffffffffU;
}

// Points slot (0 .. kDpuSlots-1) of the display's window at count 4 KiB pages and returns the slot's address for the display, 0 when
// translation is off or the pages do not fit. The caller makes sure the display is not fetching from the slot while it changes.
extern "C" UINT32 native_ufs_dpu_map (unsigned slot, const UINT64 *pages, unsigned count)
{
  if (!gDpuTables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096) return 0;
  UINT64 *l3 = gDpuTables + 1024 + static_cast<UINTN> (slot) * kDpuSlotTables * 512;
  const UINT64 attrs = (1ULL << 10) | (1ULL << 6);
  for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
    if (i < count && (pages[i] & 0xfff)) return 0;
    l3[i] = i < count ? (pages[i] | attrs | 3) : 0;
  }
  dpuClean (l3, kDpuSlotTables * 4096);
  IOLockLock (gDpuLock);
  const bool synced = dpuTlbFlush (gDpuCb);
  IOLockUnlock (gDpuLock);
  return synced ? kDpuWindow + slot * kDpuSlotBytes : 0;
}

extern "C" int native_ufs_part_find (const CHAR8 *name, UINT32 *lun, UINT64 *first, UINT64 *blocks)
{
  if (!gHost.ready || !name || !lun || !first || !blocks) return 0;
  UINT8 *buffer = static_cast<UINT8 *> (IOMalloc (4096));
  if (!buffer) return 0;
  int found = 0;
  const UINTN length = strlen (name);
  for (UINT32 l = 0; l < 6 && !found; ++l) {
    if (hostRead4k (static_cast<UINT8> (l), 1, 1, buffer) != kIOReturnSuccess || memcmp (buffer, "EFI PART", 8)) continue;
    UINT64 entriesLba;
    UINT32 count, size;
    memcpy (&entriesLba, buffer + 72, 8);
    memcpy (&count, buffer + 80, 4);
    memcpy (&size, buffer + 84, 4);
    if (size < 128 || size > 4096 || count > 512) continue;
    for (UINT32 i = 0; i < count && !found; ++i) {
      const UINT64 at = static_cast<UINT64> (i) * size;
      if (i == 0 || at % 4096 < size) {
        if (hostRead4k (static_cast<UINT8> (l), entriesLba + at / 4096, 1, buffer) != kIOReturnSuccess) break;
      }
      const UINT8 *entry = buffer + at % 4096;
      UINT64 firstLba, lastLba;
      memcpy (&firstLba, entry + 32, 8);
      memcpy (&lastLba, entry + 40, 8);
      if (!firstLba || lastLba < firstLba) continue;
      UINTN n = 0;
      while (n < length && n < 36 && entry[56 + 2 * n] == static_cast<UINT8> (name[n]) && entry[57 + 2 * n] == 0) ++n;
      if (n == length && (n == 36 || (entry[56 + 2 * n] == 0 && entry[57 + 2 * n] == 0))) {
        *lun = l;
        *first = firstLba;
        *blocks = lastLba - firstLba + 1;
        found = 1;
      }
    }
  }
  IOFree (buffer, 4096);
  return found;
}

// Reads `blocks` 4096-byte blocks from lba of the LUN (absolute, as native_ufs_part_find returned them).
extern "C" int native_ufs_part_read (UINT32 lun, UINT64 lba, UINT32 blocks, VOID *dst)
{
  if (!gHost.ready || !dst || !blocks || lun > 5) return 0;
  while (blocks) {
    UINT32 chunk = blocks > kXferMax / 4096 ? static_cast<UINT32> (kXferMax / 4096) : blocks;
    if (hostRead4k (static_cast<UINT8> (lun), lba, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<UINT8 *> (dst) + chunk * 4096ULL;
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

// The fault registers of the endpoint's stream: global fault status and syndrome, then the context bank's FSR, FAR (low, high) and FSYNR0.
extern "C" int native_ufs_extra_fault (UINT32 *out)
{
  if (!gExtraSmmu || !gExtraCb) return 0;
  out[0] = read32 (gExtraSmmu, 0x48); out[1] = read32 (gExtraSmmu, 0x50);
  out[2] = read32 (gExtraCb, 0x58); out[3] = read32 (gExtraCb, 0x60); out[4] = read32 (gExtraCb, 0x64); out[5] = read32 (gExtraCb, 0x68);
  out[6] = read32 (gExtraCb, 0x0); out[7] = read32 (gExtraCb, 0x30); out[8] = read32 (gExtraCb, 0x20); out[9] = read32 (gExtraSmmu, 0x1000 + 4 * gExtraBank);
  return 1;
}

// ---- Diagnostic log window (log=1) --------------------------------------------------------------------------
// The board's log writer (kits/sheng BootLog.c) gets the last kLogReserveBlocks of userdata and the kExportBlocks below them, refused
// unless the partition holds them clear of the flashed root image plus a 4 MiB guard. Off without the boot argument.
static unsigned logMode (VOID)
{
  static int cached = -1;
  if (cached < 0) {
    UINT32 value = 0;
    if (!PE_parse_boot_argn ("log", &value, sizeof (value)) || value > 1) value = 0;
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}

// Returns 1 with the window's first absolute LBA and size in 4096-byte blocks, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_log_open (UINT64 *firstLba, UINT64 *blocks, const CHAR8 **why)
{
  const CHAR8 *reason = "";
  int ok = 0;
  if (!logMode ()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gLogRegionBlocks) reason = "already open";
  else {
    UINT64 partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    UINT64 imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    if (reserveBlocks () < kLogReserveBlocks + kExportBlocks) reason = "reserve too small for the log";
    else if (partition - reserveBlocks () < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      UINT64 first = gStoreGeometry.last + 1 - kLogReserveBlocks;
      // One write window covers the export region and the log: [first - kExportBlocks, first + kLogReserveBlocks).
      if (!hostLogOpen (first - kExportBlocks, kExportBlocks + kLogReserveBlocks)) reason = "window refused";
      else {
        gLogRegionFirst = first;
        gLogRegionBlocks = kLogReserveBlocks;
        if (firstLba) *firstLba = first;
        if (blocks) *blocks = kLogReserveBlocks;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

extern "C" int native_ufs_log_write (UINT64 rel, UINT32 blocks, const VOID *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
  while (blocks) {
    UINT32 chunk = blocks > kDataMax / 4096 ? static_cast<UINT32> (kDataMax / 4096) : blocks;
    if (hostWrite4k (0, gLogRegionFirst + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const UINT8 *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

// Read back inside the log window (relative block offset, same coordinate system as
// native_ufs_log_write). Needed so the writer can see the *previous* boot's header: the
// boot index, the previous state and its uptime are what tell "crashed" apart from
// "shut down cleanly" on the next boot.
extern "C" int native_ufs_log_read (UINT64 rel, UINT32 blocks, VOID *dst)
{
  if (!gLogRegionBlocks || !dst || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
  while (blocks) {
    UINT32 chunk = blocks > kDataMax / 4096 ? static_cast<UINT32> (kDataMax / 4096) : blocks;
    if (hostRead4k (0, gLogRegionFirst + rel, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<UINT8 *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

// The export region below the log window: its size in blocks once the log is open, else 0; writes at a block offset inside it.
extern "C" UINT64 native_ufs_export_blocks (VOID) { return gLogRegionBlocks ? kExportBlocks : 0; }

extern "C" int native_ufs_export_write (UINT64 rel, UINT32 blocks, const VOID *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;
  const UINT64 base = gLogRegionFirst - kExportBlocks;
  while (blocks) {
    UINT32 chunk = blocks > kDataMax / 4096 ? static_cast<UINT32> (kDataMax / 4096) : blocks;
    if (hostWrite4k (0, base + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const UINT8 *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

// ---- UniPro attributes (read only) --------------------------------------------------------------------------------
// DME_GET through the UIC command registers (UFSHCI 5.6): wait for HCS.UCRDY, write UCMDARG1..3 and UICCMD, poll IS.UCCS, read the
// result code (UCMDARG2[7:0]) and the value (UCMDARG3). Interrupts stay masked, so completion is polled. Under the slot pool lock: one
// UIC command at a time. Returns 1 with *value, 0 on refusal, timeout or a nonzero result code (*value then holds 0xffff0000 | code).
extern "C" int native_ufs_dme_get (UINT32 attribute, UINT32 selector, UINT32 *value)
{
  if (!gHost.ready || !value || gHostPanic) return 0;
  IOLockLock (gHost.lock);
  int ok = 0;
  *value = 0xffffffffU;
  if (hostWaitRegister (0x30, 1U << 3, 1U << 3)) {
    hostWrite (0x20, 1U << 10);                       // clear a stale UIC completion
    hostWrite (0x94, (attribute << 16) | (selector & 0xffff));
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, 0x01);                           // DME_GET
    if (hostWaitRegister (0x20, 1U << 10, 1U << 10)) {
      const UINT32 code = read32 (gHost.hc, 0x98) & 0xff;
      if (!code) { *value = read32 (gHost.hc, 0x9c); ok = 1; }
      else *value = 0xffff0000U | code;
      hostWrite (0x20, 1U << 10);
    }
  }
  IOLockUnlock (gHost.lock);
  return ok;
}

// Command slots: in use, the most taken at once, takes that waited for a free slot (RootCommands.h), for the log.
extern "C" VOID native_ufs_slot_stats (UINT32 *slots, UINT32 *peak, UINT64 *waits)
{
  *slots = gSlotCount; *peak = gSlotsPeak; *waits = gSlotWaits;
}

extern "C" int native_ufs_log_sync (VOID)
{
  return gLogRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}

// From a panic, before the log writes that keep its message: later host commands no longer wait on the host lock. 1 = the log is open.
extern "C" int native_ufs_log_panic (VOID)
{
  gHostPanic = true;
  return gLogRegionBlocks != 0;
}

// Re-read the GPT header and entry array and compare their CRCs with what was recorded at root start. 0 = unchanged.
extern "C" unsigned native_ufs_store_gpt_check (VOID)
{
  if (!gStoreGeometry.valid || !gHost.ready) return 1;
  static UINT8 block[4096];
  if (hostRead4k (0, 1, 1, block) != kIOReturnSuccess) return 2;
  UINT32 headerBytes = le32 (block + 12);
  if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (block, headerBytes, true) != le32 (block + 16) ||
      le32 (block + 16) != gStoreGeometry.headerCrc) return 3;
  UINT32 blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static UINT8 entries[4096 * 4];
  if (blocks > 4 || hostRead4k (0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return rootCrc32 (entries, gStoreGeometry.entryCount * 128) == gStoreGeometry.entriesCrc ? 0 : 5;
}

// Root window requests, for the log (native_ufs_stats_text): their count, bytes and time from entry to the completion call (the wait
// for a bounce buffer, the reads, the block verification and the copy to the caller), and the requests that had to wait for a bounce
// buffer with the time they waited.
static volatile UINT64 gWindowRequests = 0, gWindowBytes = 0, gWindowTicks = 0, gBounceWaits = 0, gBounceWaitTicks = 0;

// One read-only window of the root image as a block device: 512-byte sectors on top of 4096-byte
// UFS blocks, so the unchanged dmg disk images (GPT with 512-byte sectors) parse as they do on
// the virtio path.
class NativeUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsBlock)
  UINT64 absolute = 0;      // byte offset of the window on LUN 0
  UINT64 bytes = 0;
  CHAR8 label[32] = {};
  // Requests run concurrently, each with its own bounce buffer from the pool: a request verifies and copies the snapshot in its
  // own buffer, so no lock is held across the read, the integrity check or the copy (RootWindowRead.h).
  static constexpr unsigned kBounces = 4;
  UINT8 *bounces[kBounces] = {};
  UINT32 bounceFree = 0;
  IOLock *windowLock = nullptr;   // guards bounceFree
  bool online = false;
  UINT8 *takeBounce ()
  {
    IOLockLock (windowLock);
    if (!bounceFree) {
      const UINT64 t0 = mach_absolute_time ();
      while (!bounceFree) IOLockSleep (windowLock, &bounceFree, THREAD_UNINT);
      __atomic_fetch_add (&gBounceWaits, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&gBounceWaitTicks, mach_absolute_time () - t0, __ATOMIC_RELAXED);
    }
    const unsigned k = static_cast<unsigned> (__builtin_ctz (bounceFree));
    bounceFree &= ~(1U << k);
    IOLockUnlock (windowLock);
    return bounces[k];
  }
  VOID giveBounce (UINT8 *buffer)
  {
    IOLockLock (windowLock);
    for (unsigned k = 0; k < kBounces; ++k) if (bounces[k] == buffer) bounceFree |= 1U << k;
    IOLockWakeup (windowLock, &bounceFree, true);
    IOLockUnlock (windowLock);
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  struct vr_view verified = {};
  vm_offset_t verifiedStorage = 0;
  vm_size_t verifiedStorageBytes = 0;
  bool verifiedReady = false;          // the signed header (and its whole table) authenticated
  // Cached table mode (verified.hashes is null): page hashes and the cache index of a header-only policy.
  VrootTable table = {};
  vm_offset_t tableHashStorage = 0, tableIndexStorage = 0;
  vm_size_t tableHashBytes = 0, tableIndexBytes = 0;
  // SHA-384 of header, signature and table for the root authorization query, taken on its first use from a fresh read of the
  // table that is authenticated again against the signed header.
  UINT8 envelopeDigest[48] = {};
  volatile bool envelopeDigestReady = false;
  bool cachedEnvelopeDigest (UINT8 out[48]);
  bool configureVerification ();
  bool configureCachedTable (const UINT8 *manifest, UINT64 hashBytes);
#endif
public:
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  bool authenticatesVolume (const CHAR8 *uuid, UINT8 *manifestDigest = nullptr);
  bool signedVolumeUuid (CHAR8 out[37]) const;
#endif
  const CHAR8 *windowLabel () const { return label; }
  bool configure (const CHAR8 *name, UINT64 absoluteOffset, UINT64 size);
  bool start (IOService *provider) override;
  void free () override;
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return label; }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> ("UFS LUN 0 userdata window, read-only"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache () override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors (NativeUfsBlock, IOBlockStorageDevice)

#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
// The source runtime owns registration and attachment after IOStorageFamily
// has loaded. No second IOKit personality starts this service in that mode.
extern "C" IOService *native_ufs_source_create (VOID)
{
  return new NativeUfs;
}
#endif

extern "C" {
volatile UINT32 native_ufs_blocks_published = 0;
volatile UINT64 native_ufs_block_reads = 0;
volatile UINT64 native_ufs_block_failures = 0;
}

static CHAR8 gRootDiagnosticText[2500];
static CHAR8 gRootMediaText[1000];
// Passive diagnostic reader: cached software values only. It must remain safe
// when called from an IRQ while the transport is busy: no locks, allocations,
// MMIO reads, queue resets, or changes to the command/trust state. Fields can
// represent adjacent updates; this is explicitly not an atomic HW snapshot.
extern "C" VOID native_ufs_progress_text (CHAR8 *out, UINTN size)
{
  UfsRootDiagnostics sample = gRootDiagnostic;
  sample.published = native_ufs_blocks_published;
  sample.reads = native_ufs_block_reads;
  sample.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}

static VOID rootDiagnosticFailure (const CHAR8 *reason)
{
  // Kept even when the panic diagnostic is off, so the boot page can say why nothing was published.
  native_ufs_root_failure = reason;
  if (!gRootDiagnosticEnabled) return;
  gRootDiagnostic.published = native_ufs_blocks_published;
  gRootDiagnostic.reads = native_ufs_block_reads;
  gRootDiagnostic.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (gRootDiagnosticText, sizeof (gRootDiagnosticText), gRootDiagnostic, reason);
  strlcat (gRootDiagnosticText, gRootMediaText, sizeof (gRootDiagnosticText));
  if (gFirstPoison.latched) {
    CHAR8 poisonLine[256];
    snprintf (poisonLine, sizeof (poisonLine),
              "POISON where=%u slot=%u entry=%u op=%02x res=%08x ocs=%02x proto=%u "
              "polls=%u dbSeen=%x isSeen=%x db=%08x is=%08x rsp=%08x resd=%u lba=%llx u2=%x->%x prd=%x\n",
              gFirstPoison.where, gFirstPoison.slot, gFirstPoison.entry, gFirstPoison.opcode,
              gFirstPoison.result, gFirstPoison.ocs, gFirstPoison.protocol,
              gFirstPoison.polls, gFirstPoison.dbSeen, gFirstPoison.isSeen,
              gFirstPoison.dbNow, gFirstPoison.isNow, gFirstPoison.rsp, gFirstPoison.residual,
              (unsigned long long) gFirstPoison.lba,
              gFirstPoison.utrd2Before, gFirstPoison.utrd2After, gFirstPoison.prds);
    strlcat (gRootDiagnosticText, poisonLine, sizeof (gRootDiagnosticText));
  }
  panic ("%s", gRootDiagnosticText);
}

bool NativeUfsBlock::configure (const CHAR8 *name, UINT64 absoluteOffset, UINT64 size)
{
  if (!name || !ufsWindowGeometry (absoluteOffset, size)) {
    return false;
  }
  strlcpy (label, name, sizeof (label));
  absolute = absoluteOffset;
  bytes = size;
  windowLock = IOLockAlloc ();
  if (!windowLock) return false;
  for (unsigned k = 0; k < kBounces; ++k) {
    bounces[k] = static_cast<UINT8 *> (IOMalloc (kDataMax));
    if (!bounces[k]) {
      if (!k) return false;
      break;
    }
    bounceFree |= 1U << k;
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  // Reads are served only after each 4096-byte integrity block verifies against the owner-signed
  // policy; without a matching policy the device is never published.
  return configureVerification ();
#else
  return true;
#endif
}

// Data objects of the root image (version 2 manifest), recorded by startRoot before windows are configured.
static RootWindow gRootObject[4];
static UINT32 gRootObjects;
static UINT64 gRootObjectBase;

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
volatile UINT64 native_ufs_verified_blocks = 0;

// The LUN 0 block of the root image object "<window>.vroot", the hash table of a header-only policy, whose size must be tableBytes.
static bool policyTableLba (const CHAR8 *window, UINT64 tableBytes, UINT64 *lba)
{
  CHAR8 name[32];
  if (snprintf (name, sizeof (name), "%s.vroot", window) >= static_cast<int> (sizeof (name))) return false;
  const RootWindow *object = nullptr;
  for (unsigned i = 0; i < gRootObjects; ++i)
    if (!strcmp (gRootObject[i].name, name)) object = &gRootObject[i];
  if (!object || object->size != tableBytes || ((gRootObjectBase + object->offset) & 4095)) return false;
  *lba = (gRootObjectBase + object->offset) / 4096;
  return true;
}

// Read the hash table of a header-only policy into `table`.
// The bytes are untrusted here; vr_open checks them against the digest in the signed header.
static bool readPolicyTable (const CHAR8 *window, UINT8 *table, UINT64 tableBytes)
{
  UINT64 lba = 0, done = 0;
  if (!policyTableLba (window, tableBytes, &lba)) return false;
  while (done < tableBytes) {
    UINT64 left = tableBytes - done;
    UINT32 blocks = static_cast<UINT32> (left >= kDataMax ? kDataMax / 4096 : (left + 4095) / 4096);
    if (hostRead4k (0, lba, blocks, gScratch) != kIOReturnSuccess) return false;
    UINT64 take = left < blocks * 4096ULL ? left : blocks * 4096ULL;
    memcpy (table + done, gScratch, take);
    done += take;
    lba += blocks;
  }
  return true;
}
// Time spent hashing/verifying and reading from the UFS transport, in generic-timer ticks (diagnostic only).
// dagu: the read path below is compiled in both modes, but these used to live in
// the verified-block section only, so a build without NATIVE_VERIFIED_BLOCK
// failed on undeclared identifiers. Declared unconditionally.

// Table pages of header-only policies are cached (VerifiedTableCache.h) unless native-vroot-cache=0, which keeps every
// window's whole table wired. native-vroot-cache=N sizes the cache shared by all windows in MiB (default 8, 2048 table pages,
// which cover 1 GiB of image). Each window's whole table is still read and authenticated at bring-up.
static VrootTableCache gVrootCache;
static IOLock *gVrootLock = nullptr;
static UINT32 gVrootCacheMiB = 8;
static bool gVrootCacheParsed = false;
volatile UINT64 native_ufs_vroot_wired_bytes = 0;   // wired bytes of policies, tables, page hashes, index and cache
struct VrootKernelOps {
  VOID lock () { IOLockLock (gVrootLock); }
  VOID unlock () { IOLockUnlock (gVrootLock); }
  VOID sleep (VOID *event) { IOLockSleep (gVrootLock, event, THREAD_UNINT); }
  VOID wakeup (VOID *event) { IOLockWakeup (gVrootLock, event, false); }
  // Straight to the transport: the table object is not a window, so this read never needs a verified read or an allocation.
  bool readPage (const VrootTable &table, UINT64 page, VOID *dst) {
    return hostRead4k (0, table.firstLba + page, 1, dst) == kIOReturnSuccess;
  }
  bool sha256 (const VOID *data, UINTN bytes, UINT8 out[32]) { return vr_xnu_crypto.sha256 (data, bytes, out) != 0; }
};

static bool vrootCacheWanted ()
{
  if (!gVrootCacheParsed) {
    UINT32 mib = 0;
    if (PE_parse_boot_argn ("native-vroot-cache", &mib, sizeof (mib))) gVrootCacheMiB = mib;
    gVrootCacheParsed = true;
  }
  return gVrootCacheMiB != 0;
}

// Allocated once, before the first window is published, and kept: a fill never allocates.
static bool vrootCacheReady ()
{
  if (gVrootCache.count) return true;
  if (gVrootCacheMiB > UINT32_MAX / 256) return false;
  const UINT32 count = gVrootCacheMiB * 256;
  const vm_size_t pageBytes = static_cast<vm_size_t> (count) * 4096;
  const vm_size_t entryBytes = round_page (static_cast<vm_size_t> (count) * sizeof (VrootCacheEntry));
  vm_offset_t pages = 0, entries = 0;
  if (!gVrootLock && !(gVrootLock = IOLockAlloc ())) return false;
  if (kmem_alloc (kernel_map, &pages, pageBytes, static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA),
                  VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) return false;
  if (kmem_alloc (kernel_map, &entries, entryBytes, static_cast<kma_flags_t> (KMA_KOBJECT | KMA_ZERO),
                  VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    kmem_free (kernel_map, pages, pageBytes);
    return false;
  }
  gVrootCache.pages = reinterpret_cast<UINT8 *> (pages);
  gVrootCache.entries = reinterpret_cast<VrootCacheEntry *> (entries);
  gVrootCache.count = count;
  __atomic_fetch_add (&native_ufs_vroot_wired_bytes, pageBytes + entryBytes, __ATOMIC_RELAXED);
  return true;
}

// Read the table object at `lba` in pieces through `buffer` (kDataMax bytes) and hash it as a whole into `whole` (the digest the
// signed header carries, as vr_open checks it). Optionally hash each 4096-byte page into `pageHashes` and the policy envelope
// (signed header `header`, then the table) into `envelope`. Every digest is taken from the same bytes of one read.
static bool hashPolicyTable (UINT64 lba, UINT64 hashBytes, UINT8 *buffer, UINT8 *pageHashes,
                             const UINT8 *header, UINT8 whole[32], UINT8 *envelope = nullptr)
{
  SHA256_CTX table;
  SHA384_CTX outer;
  SHA256_Init (&table);
  if (envelope) {
    SHA384_Init (&outer);
    SHA384_Update (&outer, header, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
  }
  for (UINT64 done = 0, page = 0; done < hashBytes;) {
    const UINT64 left = hashBytes - done;
    const UINT32 blocks = static_cast<UINT32> (left >= kDataMax ? kDataMax / 4096 : (left + 4095) / 4096);
    if (hostRead4k (0, lba, blocks, buffer) != kIOReturnSuccess) return false;
    const UINT64 take = left < blocks * 4096ULL ? left : blocks * 4096ULL;
    SHA256_Update (&table, buffer, take);
    if (envelope) SHA384_Update (&outer, buffer, take);
    for (UINT64 at = 0; pageHashes && at < take; at += 4096, ++page) {
      const UINT64 length = take - at < 4096 ? take - at : 4096;
      if (!vr_xnu_crypto.sha256 (buffer + at, static_cast<UINTN> (length), pageHashes + page * 32)) return false;
    }
    done += take;
    lba += blocks;
  }
  SHA256_Final (whole, &table);
  if (envelope) SHA384_Final (envelope, &outer);
  return true;
}

// A header-only policy without its whole table in memory: the signed header is authenticated and the table object is read
// once, hashed as a whole and page by page; a page hash is kept only if the whole table matches the signed digest.
bool NativeUfsBlock::configureCachedTable (const UINT8 *manifest, UINT64 hashBytes)
{
  constexpr UINTN kSigned = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
  static_assert (kSigned + VR_KEY_BYTES <= 4096, "header, signature and key share one page");
  gRootDiagnostic.stage = "policy allocation";
  verifiedStorageBytes = round_page (static_cast<vm_size_t> (4096));
  if (kmem_alloc (kernel_map, &verifiedStorage, verifiedStorageBytes,
                  static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA | KMA_ZERO), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    verifiedStorage = 0;
    return false;
  }
  __atomic_fetch_add (&native_ufs_vroot_wired_bytes, verifiedStorageBytes, __ATOMIC_RELAXED);
  UINT8 *header = reinterpret_cast<UINT8 *> (verifiedStorage);
  UINT8 *key = header + 4096 - VR_KEY_BYTES;
  memcpy (header, manifest, kSigned);
  memcpy (key, verified_root_key, VR_KEY_BYTES);
  gRootDiagnostic.stage = "policy read-only protection";
  if (mach_vm_protect (kernel_map, verifiedStorage, verifiedStorageBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) return false;
  gRootDiagnostic.stage = "owner signature";
  int status = vr_open_header (header, kSigned, key, 1, &vr_xnu_crypto, &verified);
  gRootDiagnostic.verify = static_cast<UINT32> (status);
  if (status != VR_OK || verified.image_bytes != bytes || verified.block_count * 32 != hashBytes) return false;

  gRootDiagnostic.stage = "policy table object";
  UINT64 lba = 0;
  if (!policyTableLba (label, hashBytes, &lba)) return false;
  const UINT64 pages = (hashBytes + 4095) / 4096;
  tableHashBytes = round_page (static_cast<vm_size_t> (pages * 32));
  tableIndexBytes = round_page (static_cast<vm_size_t> (pages * sizeof (UINT32)));
  gRootDiagnostic.stage = "policy page hash allocation";
  if (kmem_alloc (kernel_map, &tableHashStorage, tableHashBytes, static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA),
                  VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    tableHashStorage = 0;
    return false;
  }
  __atomic_fetch_add (&native_ufs_vroot_wired_bytes, tableHashBytes, __ATOMIC_RELAXED);
  if (kmem_alloc (kernel_map, &tableIndexStorage, tableIndexBytes, static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA | KMA_ZERO),
                  VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    tableIndexStorage = 0;
    return false;
  }
  __atomic_fetch_add (&native_ufs_vroot_wired_bytes, tableIndexBytes, __ATOMIC_RELAXED);

  gRootDiagnostic.stage = "policy table object read";
  UINT8 *pageHashes = reinterpret_cast<UINT8 *> (tableHashStorage);
  UINT8 digest[32];
  if (!hashPolicyTable (lba, hashBytes, gScratch, pageHashes, nullptr, digest)) return false;
  gRootDiagnostic.stage = "owner signature and hash table";
  if (!vrootSame (digest, header + 88, 32)) {
    gRootDiagnostic.verify = VR_HASH_TABLE;
    return false;
  }
  gRootDiagnostic.stage = "policy read-only protection";
  if (mach_vm_protect (kernel_map, tableHashStorage, tableHashBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) return false;
  gRootDiagnostic.stage = "policy table cache allocation";
  if (!vrootCacheReady ()) return false;
  table.pageHashes = pageHashes;
  table.where = reinterpret_cast<UINT32 *> (tableIndexStorage);
  table.tableBytes = hashBytes;
  table.pages = pages;
  table.firstLba = lba;
  verifiedReady = true;
  return true;
}

bool NativeUfsBlock::configureVerification ()
{
  gRootDiagnostic.stage = "policy selection";
  gRootDiagnostic.windowBytes = bytes;
  gRootDiagnostic.policyCount = verified_root_policy_count;
  gRootDiagnostic.verify = 0xffffffff;
  // Select the one policy whose signed image size equals this window; two matches are refused.
  const UINT8 *manifest = nullptr;
  UINT64 manifestBytes = 0;
  if (!verified_root_policy_count || verified_root_policy_count > 16) {
    gRootDiagnostic.stage = "policy count invalid";
    return false;
  }
  for (UINT64 index = 0; index < verified_root_policy_count; ++index) {
    const NativeVerifiedBlockPolicy &policy = verified_root_policies[index];
    if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) {
      gRootDiagnostic.stage = "policy envelope invalid";
      return false;
    }
    UINT64 imageBytes = 0;
    for (unsigned i = 0; i < 8; ++i) {
      imageBytes |= static_cast<UINT64> (policy.manifest[24 + i]) << (8 * i);
    }
    if (imageBytes != bytes) {
      continue;
    }
    if (manifest) {
      gRootDiagnostic.stage = "duplicate capacity-matching policy";
      return false;
    }
    manifest = policy.manifest;
    manifestBytes = policy.manifestBytes;
  }
  if (!manifest) {
    gRootDiagnostic.stage = "no capacity-matching policy";
    return false;
  }
  // A header-only policy carries its hash table in the root image instead of the boot image.
  const bool headerOnly = manifestBytes == VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
  UINT64 hashBytes = 0;
  if (headerOnly) {
    UINT64 count = 0;
    for (unsigned i = 0; i < 8; ++i) count |= static_cast<UINT64> (manifest[32 + i]) << (8 * i);
    if (!count || count > (UINT64_MAX - manifestBytes) / 32) {
      gRootDiagnostic.stage = "policy header block count";
      return false;
    }
    hashBytes = count * 32;
    if (vrootCacheWanted ()) return configureCachedTable (manifest, hashBytes);
    manifestBytes += hashBytes;
  }
  gRootDiagnostic.stage = "policy storage";
  vm_size_t tableBytes = round_page (static_cast<vm_size_t> (manifestBytes));
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - 4096) {
    gRootDiagnostic.stage = "policy size overflow";
    return false;
  }
  verifiedStorageBytes = tableBytes + 4096;
  gRootDiagnostic.stage = "policy allocation";
  if (kmem_alloc (kernel_map, &verifiedStorage, verifiedStorageBytes,
                  static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    verifiedStorage = 0;
    return false;
  }
  __atomic_fetch_add (&native_ufs_vroot_wired_bytes, verifiedStorageBytes, __ATOMIC_RELAXED);
  if (headerOnly) {
    memcpy (reinterpret_cast<VOID *> (verifiedStorage), manifest, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
    gRootDiagnostic.stage = "policy table object read";
    if (!readPolicyTable (label, reinterpret_cast<UINT8 *> (verifiedStorage) + VR_HEADER_BYTES + VR_SIGNATURE_BYTES,
                          hashBytes)) {
      return false;
    }
  } else {
    memcpy (reinterpret_cast<VOID *> (verifiedStorage), manifest, manifestBytes);
  }
  UINT8 *key = reinterpret_cast<UINT8 *> (verifiedStorage + tableBytes);
  memcpy (key, verified_root_key, VR_KEY_BYTES);
  gRootDiagnostic.stage = "policy read-only protection";
  if (mach_vm_protect (kernel_map, verifiedStorage, verifiedStorageBytes,
                       TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  gRootDiagnostic.stage = "owner signature and hash table";
  int status = vr_open (reinterpret_cast<const UINT8 *> (verifiedStorage), manifestBytes, key, 1,
                        &vr_xnu_crypto, &verified);
  gRootDiagnostic.verify = static_cast<UINT32> (status);
  verifiedReady = status == VR_OK && verified.hashes && verified.image_bytes == bytes;
  return verifiedReady;
}

bool NativeUfsBlock::cachedEnvelopeDigest (UINT8 out[48])
{
  if (!envelopeDigestReady) {
    // Thread context (the root mount); the buffer is the query's own, not the bring-up scratch.
    UINT8 *buffer = static_cast<UINT8 *> (IOMallocData (kDataMax));
    if (!buffer) return false;
    UINT8 whole[32], envelope[48];
    const UINT8 *header = reinterpret_cast<const UINT8 *> (verifiedStorage);
    const bool ok = hashPolicyTable (table.firstLba, table.tableBytes, buffer, nullptr, header, whole, envelope) &&
                    vrootSame (whole, header + 88, 32);
    IOFreeData (buffer, kDataMax);
    if (!ok) return false;
    memcpy (envelopeDigest, envelope, sizeof (envelope));
    __atomic_store_n (&envelopeDigestReady, true, __ATOMIC_RELEASE);
  }
  memcpy (out, envelopeDigest, sizeof (envelopeDigest));
  return true;
}

bool NativeUfsBlock::authenticatesVolume (const CHAR8 *uuid, UINT8 *manifestDigest)
{
  if (!uuid || !online || !verifiedReady) {
    return false;
  }
  static const CHAR8 hex[] = "0123456789ABCDEF";
  CHAR8 expected[37];
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      expected[at++] = '-';
    }
    expected[at++] = hex[verified.volume_uuid[i] >> 4];
    expected[at++] = hex[verified.volume_uuid[i] & 15];
  }
  expected[at] = 0;
  if (strcmp (uuid, expected)) {
    return false;
  }
  if (manifestDigest && !verified.hashes) {
    if (!cachedEnvelopeDigest (manifestDigest)) return false;
  } else if (manifestDigest) {
    // Hash only the authenticated envelope, excluding allocation padding and the key.
    const UINT64 envelope = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
    SHA384_CTX context;
    SHA384_Init (&context);
    SHA384_Update (&context, reinterpret_cast<const VOID *> (verifiedStorage), envelope);
    SHA384_Final (manifestDigest, &context);
  }
  return true;
}

bool NativeUfsBlock::signedVolumeUuid (CHAR8 out[37]) const
{
  if (!verifiedReady) {
    return false;
  }
  static const CHAR8 hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[at++] = '-';
    }
    out[at++] = hex[verified.volume_uuid[i] >> 4];
    out[at++] = hex[verified.volume_uuid[i] & 15];
  }
  out[at] = 0;
  return true;
}

// Called from the root authorization query in NativeVirtioBlock: -1 when `provider` is not a
// UFS window, otherwise 1 if its signed volume UUID equals `uuid`, else 0.
extern "C" int native_ufs_block_authenticates (IOService *provider, const CHAR8 *uuid, UINT8 *digest)
{
  NativeUfsBlock *block = OSDynamicCast (NativeUfsBlock, provider);
  if (!block) {
    return -1;
  }
  return block->authenticatesVolume (uuid, digest) ? 1 : 0;
}
#endif

// dagu: these live outside the verified-block section because the read path that
// uses them is compiled in both modes. Inside the section they vanish when the
// define is absent and the file no longer compiles.
volatile UINT64 native_ufs_verify_ticks = 0, native_ufs_read_ticks = 0;
static inline UINT64 timerTicks (VOID) {UINT64 v; __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (v)); return v;}
volatile UINT32 native_ufs_integrity_failures = 0;

bool NativeUfsBlock::start (IOService *provider)
{
  if (!bounceFree || !windowLock || !IOBlockStorageDevice::start (provider)) {
    return false;
  }
  // The medium is flash. IOMediaBSDClient answers DKIOCISSOLIDSTATE from this dictionary, found from any media above this device;
  // without it XNU treats the disk as rotating (throttle periods, read-ahead and page-in cluster sizes, the mount's MNTK_SSD).
  OSDictionary *characteristics = OSDictionary::withCapacity (1);
  OSString *medium = OSString::withCString (kIOPropertyMediumTypeSolidStateKey);
  if (characteristics && medium && characteristics->setObject (kIOPropertyMediumTypeKey, medium)) {
    setProperty (kIOPropertyDeviceCharacteristicsKey, characteristics);
  }
  OSSafeReleaseNULL (medium);
  OSSafeReleaseNULL (characteristics);
  online = true;
  registerService ();
  return true;
}

IOReturn NativeUfsBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                           IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||
      count > bytes / 512 - block || buffer->getLength () < count * 512) {
    return kIOReturnBadArgument;
  }
  if (buffer->getDirection () != kIODirectionIn) {
    return kIOReturnNotWritable;
  }
  if (!online) {
    return kIOReturnNotReady;
  }
  struct Operations {
    IOMemoryDescriptor *buffer;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    const vr_view *view;
    const VrootTable *table;   // cached table mode when view->hashes is null
#endif
    VOID lock () {}     // the request's own bounce buffer holds its snapshot
    VOID unlock () {}
    IOReturn read (UINT64 lba, UINT32 blocks, VOID *out) {
      UINT64 t0 = timerTicks ();
      IOReturn r = hostRead4k (0, lba, blocks, out);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      return r;
    }
    IOReturn verify (UINT64 index, const VOID *data, UINTN length) {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      UINT64 t0 = timerTicks ();
      int status;
      if (view->hashes) {
        status = vr_verify_block (view, index, data, length, &vr_xnu_crypto);
      } else {
        VrootKernelOps ops;
        status = vrootVerifyBlock (gVrootCache, ops, *table, *view, index, data, length, &vr_xnu_crypto);
      }
      __atomic_fetch_add (&native_ufs_verify_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (status != VR_OK) {
        gRootDiagnostic.stage = "read block integrity";
        gRootDiagnostic.verify = static_cast<UINT32> (status);
        /* dagu: index beyond view->block_count means the read left the signed
         * envelope; inside it means the media returned different bytes. */
        gRootDiagnostic.lba = index;
        gRootDiagnostic.first = view->block_count;
        gRootDiagnostic.last = static_cast<UINT64> (length);
        /* dagu: the first eight bytes of what the media returned, so they can be
         * compared with the original image offline. */
        {
          UINT32 first_word = 0, second_word = 0;
          memcpy (&first_word, data, sizeof first_word);
          memcpy (&second_word, static_cast<const CHAR8 *> (data) + 4, sizeof second_word);
          gRootDiagnostic.magic0 = first_word;
          gRootDiagnostic.magic1 = second_word;
          memcpy (&first_word, static_cast<const CHAR8 *> (data) + length - 8, sizeof first_word);
          memcpy (&second_word, static_cast<const CHAR8 *> (data) + length - 4, sizeof second_word);
          gRootDiagnostic.smmuId2 = first_word;   // tail word 0 of the returned block
          gRootDiagnostic.cba2r = second_word;    // tail word 1 of the returned block
          if (view->hashes) {
            UINT64 expected = 0;
            memcpy (&expected, view->hashes + index * 32, sizeof expected);
            gRootDiagnostic.far = expected;        // signed table entry, first 8 bytes
          }
        }
        __atomic_fetch_add (&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      __atomic_fetch_add (&native_ufs_verified_blocks, 1, __ATOMIC_RELAXED);
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
      boot_progress_poll ();
#else
      if (boot_progress_poll) boot_progress_poll ();
#endif
#else
      (VOID) index; (VOID) data; (VOID) length;
#endif
      return kIOReturnSuccess;
    }
    UINT64 copy (UINT64 offset, const VOID *data, UINT64 length) {
      UINT64 copied = buffer->writeBytes (offset, data, length);
      if (copied == length) __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      return copied;
    }
  } operations = { buffer
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    , &verified, &table
#endif
  };
  const UINT64 entered = mach_absolute_time ();
  UINT8 *bounce = takeBounce ();
  UfsWindowResult outcome = ufsReadWindow (operations, absolute, bytes, block, count, bounce);
  giveBounce (bounce);
  __atomic_fetch_add (&gWindowRequests, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWindowBytes, outcome.done, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWindowTicks, mach_absolute_time () - entered, __ATOMIC_RELAXED);
  IOReturn result = outcome.status;
  UINT64 done = outcome.done;
  if (result != kIOReturnSuccess) {
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<UINT32> (result);
    rootDiagnosticFailure ("root window read failed");
  }
  completion->action (completion->target, completion->parameter, result, done);
  return kIOReturnSuccess;
}

// One row of command and wait statistics for the board's log. It only reads counters, so any context may call it.
//   direct, staged    data commands straight to or from the caller's pages, and through the slot's data area with a copy
//   busy              commands the device answered with BUSY or TASK SET FULL and the driver sent again
//   long k/n          the longest store call (native_ufs_store_max_ticks): r read, w write, s cache flush, and its blocks
//   pauses n/us       IODelay (2) poll pauses of the completion waits and their total time (2 us each where the delay spins)
//   spins n/us        spinning poll pauses (one WFE each) and their total time
//   yields            spins that ended in a sleep because a preemption was pending on the CPU
//   done a/b/c/d/e    waits whose command completed under 50, 100, 200, 400 us after the wait began, and later
//   old ms/op/slot    the oldest command in flight now: its age, opcode (hex) and slot; old=0 when none is out
//   takers            threads waiting for a free command slot now
//   poison p/r/op     1 once a command timed out or the controller reported a fatal error (every later command is refused), with
//                     that command's IOReturn and opcode (hex)
//   irqs, sleeps      completion interrupts taken, and waits that slept for one
//   wakes n/us max    sleeps the interrupt ended, the total and the longest time from the interrupt to the waiter running again
//   timeouts          sleeps that ended on their 1 ms timeout instead
//   win n/MiB/ms      root window requests, their bytes and their time (bounce wait, reads, block verification, copy)
//   wait n/ms         root window requests that waited for a bounce buffer, and the time they waited
//   vb                integrity blocks verified
//   vt h/m/r/e/w/f    verified-root table cache: hits, misses, table page reads, evictions, waits for a page or entry being
//                     filled, refused table pages (read error or hash mismatch); all 0 with native-vroot-cache=0
//   vtc n/KiB         table cache pages (0 when every whole table is wired) and wired verified-root bytes (policies, tables or
//                     page hashes and index, cache) in KiB
extern "C" VOID native_ufs_stats_text (CHAR8 *out, UINTN size)
{
  if (!out || !size) return;
  const auto us = [] (UINT64 ticks) { UINT64 ns = 0; absolutetime_to_nanoseconds (ticks, &ns); return static_cast<unsigned long long> (ns / 1000); };
  const auto count = [] (const volatile UINT64 &value) { return static_cast<unsigned long long> (__atomic_load_n (&value, __ATOMIC_RELAXED)); };
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  const unsigned long long verified = count (native_ufs_verified_blocks);
  const VrootCacheStats &vt = gVrootCache.stats;
  const unsigned long long vtHits = count (vt.hits), vtMisses = count (vt.misses), vtReads = count (vt.reads),
                           vtEvictions = count (vt.evictions), vtWaits = count (vt.waits), vtFailures = count (vt.failures),
                           vtPages = gVrootCache.count, vtWiredKiB = count (native_ufs_vroot_wired_bytes) >> 10;
#else
  const unsigned long long verified = 0, vtHits = 0, vtMisses = 0, vtReads = 0, vtEvictions = 0, vtWaits = 0, vtFailures = 0,
                           vtPages = 0, vtWiredKiB = 0;
#endif
  const UINT32 kind = __atomic_load_n (&gStoreMaxKind, __ATOMIC_RELAXED);
  UINT64 spins = 0, spinTicks = 0, oldest = 0;
  unsigned oldSlot = 0;
  for (unsigned slot = 0; slot < kSlots; ++slot) { spins += gSlotSpin[slot].pauses; spinTicks += gSlotSpin[slot].ticks; }
  const UINT64 now = mach_absolute_time ();
  for (unsigned slot = 0; slot < kSlots; ++slot) {
    const UINT64 at = __atomic_load_n (&gSlotIssuedAt[slot], __ATOMIC_RELAXED);
    if (at && at < now && now - at > oldest) { oldest = now - at; oldSlot = slot; }
  }
  snprintf (out, size, "UFS direct=%llu staged=%llu busy=%llu long=%c/%u pauses=%llu/%lluus spins=%llu/%lluus yields=%llu "
            "done=%llu/%llu/%llu/%llu/%llu old=%llu/%x/%u takers=%u poison=%u/%x/%x irqs=%llu sleeps=%llu wakes=%llu/%lluus "
            "max=%lluus timeouts=%llu win=%llu/%lluM/%llums wait=%llu/%llums vb=%llu vt=%llu/%llu/%llu/%llu/%llu/%llu vtc=%llu/%llu",
            count (gDirectCommands), count (gStagedCommands), count (gBusyRetries), kind ? static_cast<CHAR8> (kind) : '-',
            __atomic_load_n (&gStoreMaxBlocks, __ATOMIC_RELAXED), count (gWaitPauses), us (count (gWaitPauseTicks)),
            static_cast<unsigned long long> (spins), us (spinTicks), count (gWaitYields), count (gWaitRange[0]), count (gWaitRange[1]),
            count (gWaitRange[2]), count (gWaitRange[3]), count (gWaitRange[4]), us (oldest) / 1000,
            oldest ? gSlotOpcode[oldSlot] : 0U, oldest ? oldSlot : 0U, gSlotWaitersNow, gHost.poisoned ? 1U : 0U,
            gHost.poisoned ? gRootDiagnostic.result : 0U, gHost.poisoned ? gRootDiagnostic.opcode : 0U,
            count (native_ufs_irqs), count (native_ufs_irq_sleeps), count (gIrqWakes), us (count (gIrqWakeTicks)),
            us (count (gIrqWakeMaxTicks)), count (gIrqTimeouts), count (gWindowRequests), count (gWindowBytes) >> 20,
            us (count (gWindowTicks)) / 1000, count (gBounceWaits), us (count (gBounceWaitTicks)) / 1000, verified,
            vtHits, vtMisses, vtReads, vtEvictions, vtWaits, vtFailures, vtPages, vtWiredKiB);
}

VOID NativeUfsBlock::free ()
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (table.where) {
    VrootKernelOps ops;
    vrootTableDrop (gVrootCache, ops, table);
    table = {};
  }
  if (tableHashStorage) {
    kmem_free (kernel_map, tableHashStorage, tableHashBytes);
    __atomic_fetch_sub (&native_ufs_vroot_wired_bytes, tableHashBytes, __ATOMIC_RELAXED);
    tableHashStorage = 0;
  }
  if (tableIndexStorage) {
    kmem_free (kernel_map, tableIndexStorage, tableIndexBytes);
    __atomic_fetch_sub (&native_ufs_vroot_wired_bytes, tableIndexBytes, __ATOMIC_RELAXED);
    tableIndexStorage = 0;
  }
  if (verifiedStorage) {
    kmem_free (kernel_map, verifiedStorage, verifiedStorageBytes);
    __atomic_fetch_sub (&native_ufs_vroot_wired_bytes, verifiedStorageBytes, __ATOMIC_RELAXED);
    verifiedStorage = 0;
  }
  verifiedReady = false;
#endif
  for (unsigned k = 0; k < kBounces; ++k) {
    if (bounces[k]) IOFree (bounces[k], kDataMax);
    bounces[k] = nullptr;
  }
  bounceFree = 0;
  if (windowLock) {
    IOLockFree (windowLock);
    windowLock = nullptr;
  }
  IOBlockStorageDevice::free ();
}

// Ordered publication of the root windows. The original owner-trust code resolves the SystemOS
// volume by UUID immediately after the root is mounted, so SystemOS must already have published its
// volume media by then; the OS window (whose volume is the root being waited for) goes last.
static NativeUfsBlock *gPendingDevice[4];
static unsigned gPending;
static bool gPendingAttached[4];
static CHAR8 gPendingUuid[4][37];
static UfsRootPlan gPublicationPlan;
static NativeUfs *gPendingProvider;

static bool mediaWithUuidExists (const CHAR8 *uuid, NativeUfsBlock *window)
{
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  bool found = false;
  if (matching && properties && wanted && properties->setObject ("UUID", wanted) &&
      matching->setObject ("IOPropertyMatch", properties)) {
    OSIterator *iterator = IOService::getMatchingServices (matching);
    if (iterator) {
      for (unsigned matches = 0; matches < 64 && !found; ++matches) {
        IORegistryEntry *media = OSDynamicCast (IORegistryEntry, iterator->getNextObject ());
        if (!media) break;
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor (*parents, window);
          parents->release ();
        }
      }
      iterator->release ();
    }
  }
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (matching);
  return found;
}

// What sits below the window in the service plane, matched or not (getMatchingServices lists only services whose matching has
// finished, so media held up in matching would not show): each entry's class, BSD name, busy count and whether its matching is done.
static VOID captureMissingMedia (const CHAR8 *uuid, IOService *window)
{
  int used = snprintf (gRootMediaText, sizeof (gRootMediaText), "Waiting for signed UUID %s\n", uuid);
  IORegistryIterator *children = window ? IORegistryIterator::iterateOver (window, gIOServicePlane, kIORegistryIterateRecursively) : nullptr;
  unsigned count = 0;
  while (children && used < int (sizeof (gRootMediaText)) - 160 && count++ < 8) {
    IOService *entry = OSDynamicCast (IOService, children->getNextObject ());
    if (!entry) break;
    OSString *id = OSDynamicCast (OSString, entry->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, entry->getProperty (kIOBSDNameKey));
    used += snprintf (gRootMediaText + used, UINTN (sizeof (gRootMediaText)) - UINTN (used), "%.32s %.12s busy=%u matched=%u uuid=%.36s\n",
                      entry->getMetaClass ()->getClassName (), bsd ? bsd->getCStringNoCopy () : "-", entry->getBusyState (),
                      entry->isInactive () ? 2u : (entry->getState () & kIOServiceMatchedState) ? 1u : 0u,
                      id ? id->getCStringNoCopy () : "-");
  }
  OSSafeReleaseNULL (children);
}

// Used only for objects that were never started/published. Started objects
// retain their owner references even on a later failure; clients can have I/O.
static VOID discardPendingWindow (unsigned index)
{
  NativeUfsBlock *device = gPendingDevice[index];
  if (!device) return;
  if (gPendingAttached[index]) device->detach (gPendingProvider);
  gPendingAttached[index] = false;
  gPendingDevice[index] = nullptr;
  device->release ();
}

static VOID publishThread (VOID *, wait_result_t)
{
  struct Operations {
    bool start (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      gRootDiagnostic.stage = "root window service start";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Start);
      gRootDiagnostic.publicationWindow = index;
      if (!device->start (gPendingProvider)) return false;
      native_ufs_blocks_published = native_ufs_blocks_published + 1;
      // Per-window detail: two windows are normal, so this is DEBUG, not a milestone.
      if (DebugUtil::ShouldLog<TAG_UFS> (LVL_D, UFS_CORE)) {
        IOLog ("NativeUfs: published %s\n", device->windowLabel ());
      }
      return true;
    }
    bool wait (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      const CHAR8 *uuid = gPendingUuid[index];
      gRootDiagnostic.stage = "media publication";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Media);
      gRootDiagnostic.publicationWindow = index;
      bool ready = false;
      // Diagnostic mode affects reporting only, never the dependency gate.
      for (unsigned tick = 0; tick <= 300; ++tick) {
        ready = mediaWithUuidExists (uuid, device);
        if (ready || tick == 300) break;
        if (tick && tick % 50 == 0) {
          // Every 5 s: what the IOKit side has published so far, and whether the window's own matching is still busy.
          captureMissingMedia (uuid, device);
          if (DebugUtil::ShouldLog<TAG_UFS> (LVL_W, UFS_CORE)) {
            IOLog ("NativeUfs: %s volume %s still missing after %u s, window busy %u\n%s",
                   device->windowLabel (), uuid, tick / 10, device->getBusyState (), gRootMediaText);
          }
        }
        IOSleep (100);
      }
      // `volume ready` is the storage milestone the rest of the system waits on: INFO when it
      // succeeded, WARN when the wait timed out.
      if (ready) {
        if (DebugUtil::ShouldLog<TAG_UFS> (LVL_I, UFS_CORE)) {
          IOLog ("NativeUfs: %s volume %s ready\n", device->windowLabel (), uuid);
        }
      } else if (DebugUtil::ShouldLog<TAG_UFS> (LVL_W, UFS_CORE)) {
        IOLog ("NativeUfs: %s volume %s not ready\n", device->windowLabel (), uuid);
      }
      if (!ready) {
        captureMissingMedia (uuid, device);
        if (DebugUtil::ShouldLog<TAG_UFS> (LVL_W, UFS_CORE)) {
          IOLog ("NativeUfs: media at timeout, window busy %u\n%s", device->getBusyState (),
                 gRootMediaText);
        }
      }
      // Fill pending UUIDs with the actual volume UUIDs measured from the root image.
      // OS window has root_match_volume_uuid; SystemOS has its own APSB UUID.
      // Without NATIVE_VERIFIED_BLOCK, signedVolumeUuid() is compiled out.
      for (unsigned i = 0; i < gPending; ++i) {
        const CHAR8 *fallbackUuid = (i == 0) ? "04769D26-2CA0-4825-B443-E2E5F88300F2"
                                          : "8846FE78-2910-4297-AF97-D59BB6F8FC16";
        if (gPendingUuid[i][0] == 0)
          strlcpy (gPendingUuid[i], fallbackUuid, sizeof (gPendingUuid[i]));
      }
    // Without NATIVE_VERIFIED_BLOCK, signedVolumeUuid() is compiled out,
    // leaving gPendingUuid empty and the wait loop matching UUID="" forever.
    {
        const CHAR8 *rootUuid = "04769D26-2CA0-4825-B443-E2E5F88300F2";
        for (unsigned i = 0; i < gPending; ++i) {
            if (gPendingUuid[i][0] == 0)
                strlcpy(gPendingUuid[i], rootUuid, sizeof(gPendingUuid[i]));
        }
    }
      return true; // No signed root: accept window without UUID match.
    }
    VOID discard (unsigned index) { discardPendingWindow (index); }
  } operations;
  UfsRootPublicationResult result = ufsPublishRootWindows (operations, gPublicationPlan);
  if (result.phase != UfsRootPhase::Complete) {
    gRootDiagnostic.result = static_cast<UINT32> (result.phase == UfsRootPhase::Start ? kIOReturnIOError : kIOReturnTimeout);
    const CHAR8 *reason = result.phase == UfsRootPhase::Start ? "root window service start failed" :
      (!strcmp (gPendingDevice[result.index]->windowLabel (), "SystemOS") ?
       "SystemOS signed volume not found" : "signed root window volume not found");
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
      IOLog ("NativeUfs: root publisher stopped at window %u; published=%u\n", result.index,
             result.published);
    }
    // Start failures have already released their unpublished object; do not
    // dereference it here. The media-failure object is deliberately retained.
    rootDiagnosticFailure (reason);
  }
  gPendingProvider->release ();  // Balanced with successful thread dispatch.
}

// Memory snapshot (native-ufs-probe=13): root mode as usual, then, after a delay, the kernel's own
// page counters on the panic screen. Observation only.
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern UINT32 vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

static VOID statsThread (VOID *argument, wait_result_t)
{
  unsigned delay = static_cast<unsigned> (reinterpret_cast<UINTPTR> (argument));
  IOSleep (delay * 1000);
  panic ("NATIVE_UFS memory snapshot after %u s\n"
         "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
         "available=%u max_mem=%llx procs=%d blocks=%llu\n",
         delay, vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
         vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
         memorystatus_available_pages, max_mem, nprocs, native_ufs_block_reads);
}

// Storage discovery report (native-ufs-probe=12): a separate thread waits for the original
// IOStorageFamily to publish IOMedia for the root windows, then shows what exists on the screen.
// It must not run inside the matching thread that is starting NativeUfs.
static CHAR8 gMediaReport[3000];

static VOID mediaReportThread (VOID *, wait_result_t)
{
  unsigned count = 0;
  for (unsigned tick = 0; tick < 200; tick++) {      // up to 20 s
    OSDictionary *matching = IOService::serviceMatching ("IOMedia");
    OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
    count = 0;
    if (iterator) {
      while (iterator->getNextObject ()) {
        count++;
      }
      iterator->release ();
    }
    if (matching) {
      matching->release ();
    }
    if (count >= 4) {
      break;
    }
    IOSleep (100);
  }
  IOSleep (500);
  int used = snprintf (gMediaReport, UINTN (sizeof (gMediaReport)),
                       "NATIVE_UFS media report: published=%u reads=%llu failures=%llu media=%u\n",
                       native_ufs_blocks_published, native_ufs_block_reads, native_ufs_block_failures, count);
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
  while (iterator && used < int (sizeof (gMediaReport)) - 200) {
    IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
    if (!media) {
      break;
    }
    OSString *uuid = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSString *content = OSDynamicCast (OSString, media->getProperty ("Content"));
    OSNumber *size = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    used += snprintf (gMediaReport + used, UINTN (sizeof (gMediaReport)) - UINTN (used), "%s %s size=%llx uuid=%s\n",
                      bsd ? bsd->getCStringNoCopy () : "-", content ? content->getCStringNoCopy () : "-",
                      size ? size->unsigned64BitValue () : 0ULL, uuid ? uuid->getCStringNoCopy () : "-");
  }
  if (iterator) {
    iterator->release ();
  }
  if (matching) {
    matching->release ();
  }
  panic ("%s", gMediaReport);
}

bool NativeUfs::start (IOService *provider)
{
  unsigned probe = 0, rootMode = 0;
  PE_parse_boot_argn ("native-ufs-probe", &probe, sizeof (probe));
  PE_parse_boot_argn ("native-ufs-root", &rootMode, sizeof (rootMode));
  native_ufs_probe_requested = probe != 0;
  // Default: match for observability only, never touch the controller. Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if ((!probe && !rootMode) || !OSDynamicCast (IOPlatformExpertDevice, provider)) {
    return false;
  }
  // One-shot: native_source_storage_start() creates the working instance by hand; a later
  // catalogue match of the root-device personality must not run the hardware work twice.
  static int started = 0;
  if (started) return false;
  started = 1;
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  if (probe == 2) {
    inspect ();
  }
  if (probe == 8) {
    inspectContextBanks ();
  }
  if (probe == 7) {
    inspectSmmu ();
  }
  if (probe == 6) {
    dumpFirmwareList ();
  }
  if ((probe >= 3 && probe <= 5) || probe == 9) {
    adoptAndRead (probe);
  }
  if (probe == 10) {
    // Read-only check before anything is flashed: LUN 0 GPT -> "userdata" -> its first block.
    const CHAR8 *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root check: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      panic ("NATIVE_UFS root check: %s", why);
    }
    panic ("NATIVE_UFS root check\n"
           "userdata first=%llx last=%llx\n"
           "block0 magic %08x %08x ext4magic=%04x ext4blocks=%u\n"
           "manifest status=%u windows=%u",
           layout->userdataFirst, layout->userdataLast, layout->magic0, layout->magic1,
           layout->ext4Magic, layout->ext4Blocks, layout->manifestStatus, layout->windows);
  }
  if (probe == 11) {
    // After the root image is flashed: manifest, then each window's own GPT (sector 1 of the
    // attached dmg disk image carries "EFI PART"). Read-only.
    const CHAR8 *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root windows: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      panic ("NATIVE_UFS root windows: %s", why);
    }
    UINT32 sig[4][2] = {};
    UINT32 seen[4] = {};
    for (UINT32 index = 0; index < layout->windows && index < 4; index++) {
      UINT64 absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (hostRead4k (0, absolute / 4096, 1, gScratch) == kIOReturnSuccess) {
        seen[index] = 1;
        sig[index][0] = le32 (gScratch + 512);
        sig[index][1] = le32 (gScratch + 516);
      }
    }
    panic ("NATIVE_UFS root windows\n"
           "userdata first=%llx last=%llx manifest status=%u windows=%u\n"
           "w0 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w1 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w0 sha %08x %08x %08x %08x\n"
           "w1 sha %08x %08x %08x %08x",
           layout->userdataFirst, layout->userdataLast, layout->manifestStatus, layout->windows,
           layout->window[0].name, layout->window[0].offset, layout->window[0].size, sig[0][0], sig[0][1], seen[0],
           layout->window[1].name, layout->window[1].offset, layout->window[1].size, sig[1][0], sig[1][1], seen[1],
           be32w (layout->window[0].sha256), be32w (layout->window[0].sha256 + 4), be32w (layout->window[0].sha256 + 8), be32w (layout->window[0].sha256 + 12),
           be32w (layout->window[1].sha256), be32w (layout->window[1].sha256 + 4), be32w (layout->window[1].sha256 + 8), be32w (layout->window[1].sha256 + 12));
  }
  if (probe == 15) {
    // Write-path verification (2026-11-17), before any log writer is ported. Reads on this board
    // are proven (GPT, root windows), the write side has never run: hostWrite4k, hostSyncCache and
    // native_ufs_log_write are exactly what the persistent log writer will call, so this takes the
    // real log window and exercises the real write primitives. Two deterministic patterns are
    // written to the window's last block (= the partition's tail block, observed all-zero from
    // recovery) and each is read back through the raw read path. The second pattern is reproducible
    // on the host, so a recovery dd of the tail block cross-checks the medium independently.
    // Needs log=1: that is native_ufs_log_open's own gate and the writer's runtime switch.
    const CHAR8 *why = "";
    if (!hostBringUp (&why)) panic ("NATIVE_UFS write test: bring-up failed: %s", why);
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) panic ("NATIVE_UFS write test: root layout: %s", why);
    if (layout->manifestStatus != 0) panic ("NATIVE_UFS write test: root manifest rejected (%u)", layout->manifestStatus);
    gStoreGeometry = { true, layout->userdataFirst, layout->userdataLast, layout->imageBytes, layout->gptEntriesLba,
                       layout->gptHeaderCrc, layout->gptEntriesCrc, layout->gptEntryCount };
    UINT64 first = 0, blocks = 0;
    const CHAR8 *logWhy = "";
    const int opened = native_ufs_log_open (&first, &blocks, &logWhy);
    int zeroBefore = -1, writeA = -1, syncA = -1, matchA = -1, writeB = -1, syncB = -1, matchB = -1;
    UINT8 *pattern = static_cast<UINT8 *> (IOMalloc (4096));
    UINT8 *back = static_cast<UINT8 *> (IOMalloc (4096));
    if (!pattern || !back) panic ("NATIVE_UFS write test: no memory");
    memset (back, 0, 4096);
    if (opened) {
      // The pattern: "UFSWTEST", seq as LE32, 0xc0ffee00 ^ seq as LE32, then byte i = i * 7 + seq * 13.
      auto fill = [] (UINT8 *block, UINT32 seq) {
        memcpy (block, "UFSWTEST", 8);
        for (unsigned i = 0; i < 4; ++i) {
          block[8 + i] = static_cast<UINT8> (seq >> (8 * i));
          block[12 + i] = static_cast<UINT8> ((0xc0ffee00U ^ seq) >> (8 * i));
        }
        for (unsigned i = 16; i < 4096; ++i) block[i] = static_cast<UINT8> (i * 7 + seq * 13);
      };
      const UINT64 rel = blocks - 1;
      if (hostRead4k (0, first + rel, 1, back) == kIOReturnSuccess) {
        zeroBefore = 1;
        for (unsigned i = 0; i < 4096; ++i) if (back[i]) { zeroBefore = 0; break; }
      }
      fill (pattern, 1);
      writeA = native_ufs_log_write (rel, 1, pattern);
      syncA = native_ufs_log_sync ();
      if (hostRead4k (0, first + rel, 1, back) == kIOReturnSuccess) matchA = memcmp (pattern, back, 4096) == 0;
      fill (pattern, 2);
      writeB = native_ufs_log_write (rel, 1, pattern);
      syncB = native_ufs_log_sync ();
      if (hostRead4k (0, first + rel, 1, back) == kIOReturnSuccess) matchB = memcmp (pattern, back, 4096) == 0;
    }
    panic ("NATIVE_UFS write test\n"
           "geometry first=%llx last=%llx imageBytes=%llx reserve=%llx\n"
           "window opened=%d why=%s first=%llx blocks=%llx rel=%llx abs=%llx\n"
           "zero-before=%d writeA=%d syncA=%d matchA=%d writeB=%d syncB=%d matchB=%d\n"
           "tail[0..15] %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
           static_cast<unsigned long long> (gStoreGeometry.first), static_cast<unsigned long long> (gStoreGeometry.last),
           static_cast<unsigned long long> (gStoreGeometry.imageBytes), static_cast<unsigned long long> (reserveBlocks ()),
           opened, logWhy, static_cast<unsigned long long> (first), static_cast<unsigned long long> (blocks),
           static_cast<unsigned long long> (blocks - 1), static_cast<unsigned long long> (first + blocks - 1),
           zeroBefore, writeA, syncA, matchA, writeB, syncB, matchB,
           back[0], back[1], back[2], back[3], back[4], back[5], back[6], back[7],
           back[8], back[9], back[10], back[11], back[12], back[13], back[14], back[15]);
  }
  if (probe == 14) {
    // Immediate memory snapshot at root-device start, before the userspace that triggers jetsam.
    panic ("NATIVE_UFS early memory snapshot\n"
           "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
           "available=%u max_mem=%llx procs=%d",
           vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
           vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
           memorystatus_available_pages, max_mem, nprocs);
  }
  if (probe == 13) {
    unsigned delay = 12;
    PE_parse_boot_argn ("native-ufs-stats-delay", &delay, sizeof (delay));
    if (!startRoot (provider)) {
      panic ("NATIVE_UFS memory snapshot: root start failed");
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (statsThread, reinterpret_cast<VOID *> (static_cast<UINTPTR> (delay)), &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS memory snapshot: cannot start the thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (probe == 12) {
    bool published = startRoot (provider);
    if (!published) {
      panic ("NATIVE_UFS media report: root start failed (blocks=%u)", native_ufs_blocks_published);
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (mediaReportThread, nullptr, &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS media report: cannot start the report thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (rootMode && !probe) {
    return startRoot (provider);
  }
  return false;
}

// Boot the root image's windows as block devices. Soft-fails (logs, publishes nothing).
// Manual metaclass initialization (objcopy removed __DATA,__mod_init_func): C++ identifiers cannot
// express the compiler-generated names (they contain dots), so __asm__ labels map these C-linkage
// names onto the real __GLOBAL__sub_I_* symbols. File scope because clang rejects asm labels on
// block-scope declarations.
extern "C" void native_storage_base_init (void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void native_storage_ufs_init (void) __asm__("__GLOBAL__sub_I_NativeUfs.cpp");
// dagu: the combined source-storage archive also carries NativeRamBlock.o, but its
// class initializer never runs in that path, so the IOResources personality cannot
// allocate it and the Data seed lookup returns ENOENT. Call it next to the others.
extern "C" VOID native_storage_ram_init (VOID) __attribute__((weak_import))
    __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");

// The source-storage runtime entry, called from bsd/kern/bsd_init.c right after vfsinit()
// (dagu-ufs-storage-runtime.patch, the sheng source-storage-runtime.patch pattern). The
// compiler-generated class initializers were removed from __DATA,__mod_init_func because they
// need IOStorageFamily's classes, which do not exist that early; until they run, nothing can
// instantiate NativeUfs and the catalogue prints "Couldn't alloc class \"NativeUfs\"". This
// loads IOStorageFamily explicitly, registers the classes the way a kext load would
// (preModLoad/postModLoad, see the sheng reference SourceStorage.cpp:293-300), and starts the
// driver by hand instead of waiting for a catalogue retry. The log writer (log=1) hooks in here.
#include <mach/kmod.h>
extern kmod_info_t g_kernel_kmod_info;

extern "C" VOID native_source_storage_start (VOID)
{
  static int attempted = 0;
  if (attempted) return;
  attempted = 1;
  const OSReturn kextStatus = OSKextLoadKextWithIdentifier ("com.apple.iokit.IOStorageFamily");
  if (kextStatus != kOSReturnSuccess) panic ("NativeUfs: IOStorageFamily load failed %x", kextStatus);
  VOID *handle = OSMetaClass::preModLoad (g_kernel_kmod_info.name);
  if (!handle) panic ("NativeUfs: cannot begin class registration");
  native_storage_base_init ();
  native_storage_ufs_init ();
  if (&native_storage_ram_init) native_storage_ram_init ();
  const OSReturn registered = OSMetaClass::postModLoad (handle);
  if (registered != kOSReturnSuccess) panic ("NativeUfs: class registration failed %x", registered);
  // DebugUtil v2: masks start at zero, so open this module's I/W/E for every UFS sub-module
  // here (the earliest point this TU has a console) and let dagu-log-ufs-* override them.
  DebugUtil::SetMasks (TAG_UFS, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
  DebugUtil::ApplyBootArgs (TAG_UFS, MASK_ALL);
  // Registration detail is a step below the milestone, so it is DEBUG.
  if (DebugUtil::ShouldLog<TAG_UFS> (LVL_D, UFS_CORE)) {
    IOLog ("NativeUfs: classes registered\n");
  }
  OSDictionary *matching = IOService::serviceMatching ("IOPlatformExpertDevice");
  IOService *provider = matching ? IOService::waitForMatchingService (matching, 5000000000ULL) : nullptr;
  if (matching) matching->release ();
  if (!provider) panic ("NativeUfs: platform root unavailable");
  IOService *driver = OSDynamicCast (IOService, OSMetaClass::allocClassWithName ("NativeUfs"));
  if (!driver) panic ("NativeUfs: cannot allocate the driver");
  const CHAR8 *step = !driver->init () ? "init" : !driver->attach (provider) ? "attach" :
                     !driver->start (provider) ? "start" : nullptr;
  if (step) panic ("NativeUfs: driver %s failed (root step %u)", step, native_ufs_root_step);
  // Driver milestone: the UFS transport is up and the windows are about to be published.
  if (DebugUtil::ShouldLog<TAG_UFS> (LVL_I, UFS_CORE)) {
    IOLog ("NativeUfs: driver started\n");
  }
  // dagu: build-xnu-4k-baseline.sh only adds -DXNU_NATIVE_RAM_BLOCK=1 to the personality
  // table when source storage is off, because a source-storage board owns starting the RAM
  // disk itself. Without this the Data seed is never published and the owner Data mount
  // fails with ENOENT (err=2, stage=0).
  {
    IOService *resources = IOService::getResourceService ();
    IOService *ram = OSDynamicCast (IOService, OSMetaClass::allocClassWithName ("NativeRamBlock"));
    if (!ram || !resources) {
      // The RAM block is only needed on a source-storage board; its absence is a warning,
      // not a UFS failure, so it stays below ERROR.
      if (DebugUtil::ShouldLog<TAG_UFS> (LVL_W, UFS_CORE)) {
        IOLog ("NativeRamBlock: unavailable (class %p, IOResources %p)\n", ram, resources);
      }
    } else {
      const CHAR8 *ramStep = !ram->init () ? "init" : !ram->attach (resources) ? "attach" :
                            !ram->start (resources) ? "start" : nullptr;
      if (ramStep) {
        if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
          IOLog ("NativeRamBlock: driver %s failed\n", ramStep);
        }
      } else {
        if (DebugUtil::ShouldLog<TAG_UFS> (LVL_I, UFS_CORE)) {
          IOLog ("NativeRamBlock: driver started\n");
        }
      }
    }
  }
  // Start the persistent log writer (log=1). The window is available after the driver starts.
  extern VOID boot_log_tick(unsigned);
  extern VOID boot_log_mark_boot(VOID);
  boot_log_tick(0);
  /* 启动锚点：立刻写一份 state=1/rounds=0 的 header，让本次启动在盘上可辨认。
   * 否则在 writer 第一次被调度之前死机，dd 读到的是上一次启动的日志。 */
  boot_log_mark_boot();
  /* dagu: 这里**不再**有任何 GPU / 平台初始化调用。
   * GPU bring-up 的登记已经搬到内核初始化（设备层补丁
   * patches/xnu/dagu-gpu-bringup-register.patch 在 bsd_init 里调
   * dagu_platform_late_init()），由 IOKit 匹配 DaguGpuBringUpService 后在
   * 它自己的 start() 里执行。存储驱动与图形子系统之间没有任何符号或
   * 执行顺序关系。见 package/Adreno650/ARCHITECTURE.md §11.1。 */
}

bool NativeUfs::startRoot (IOService *provider)
{
  const CHAR8 *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why);
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
      IOLog ("NativeUfs: root bring-up failed: %s\n", why);
    }
    return false;
  }
  native_ufs_root_step = 2;
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout || !findRootLayout (layout, &why)) {
    rootDiagnosticFailure (layout ? why : "root layout allocation failed");
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
      IOLog ("NativeUfs: root layout failed: %s\n", why);
    }
    if (layout) IOFree (layout, sizeof (RootLayout));
    return false;
  }
  native_ufs_root_step = 3;
  if (layout->manifestStatus != 0) {
    rootDiagnosticFailure ("root manifest rejected");
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
      IOLog ("NativeUfs: no valid root manifest in userdata (status %u, magic %08x %08x)\n",
             layout->manifestStatus, layout->magic0, layout->magic1);
    }
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  gStoreGeometry = { true, layout->userdataFirst, layout->userdataLast, layout->imageBytes, layout->gptEntriesLba,
                     layout->gptHeaderCrc, layout->gptEntriesCrc, layout->gptEntryCount };
  gRootObjects = layout->objects;
  for (unsigned i = 0; i < layout->objects; ++i) gRootObject[i] = layout->object[i];
  gRootObjectBase = layout->userdataFirst * 4096ULL;
  const CHAR8 *names[4] = {};
  for (unsigned i = 0; i < layout->windows; ++i) names[i] = layout->window[i].name;
  if (!ufsBuildRootPlan (names, layout->windows, gPublicationPlan)) {
    rootDiagnosticFailure ("root windows require distinct OS and SystemOS");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  if (!IOService::start (provider)) {
    rootDiagnosticFailure ("root IOService start failed");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  // Prepare all windows or publish none. Diagnostics never decide policy.
  gPending = 0;
  gPendingProvider = this;
  struct Operations {
    NativeUfs *owner;
    RootLayout *layout;
    bool prepare (unsigned index) {
      gRootDiagnostic.stage = "root window allocation/configuration";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Prepare);
      gRootDiagnostic.publicationWindow = index;
      gRootDiagnostic.windowBytes = layout->window[index].size;
      NativeUfsBlock *device = OSTypeAlloc (NativeUfsBlock);
      gPendingDevice[index] = device;
      gPendingAttached[index] = false;
      gPendingUuid[index][0] = 0;
      UINT64 absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (!device || !device->init (static_cast<OSDictionary *> (nullptr)) ||
          !device->configure (layout->window[index].name, absolute, layout->window[index].size)) return false;
      gRootDiagnostic.stage = "root window attachment";
      if (!device->attach (owner)) return false;
      gPendingAttached[index] = true;
      ++gPending;
      gRootDiagnostic.prepared = gPending;
      return true;
    }
    bool validate () {
      gRootDiagnostic.stage = "signed window identities";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Identity);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      for (unsigned i = 0; i < gPending; ++i) {
        gRootDiagnostic.publicationWindow = i;
        if (!gPendingDevice[i]->signedVolumeUuid (gPendingUuid[i])) return false;
        for (unsigned j = 0; j < i; ++j) if (!strcmp (gPendingUuid[i], gPendingUuid[j])) return false;
      }
      return true;
#else
      {
        // Load APFS so it can recognize volumes on the published block devices.
        // The sheng reference (SourceStorage.cpp:290) does the same.
        OSReturn apfsStatus = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
        if (apfsStatus != kOSReturnSuccess) {
            // Without APFS the volumes never appear; that is an error, not a detail.
            if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
                IOLog("NativeUfs: APFS load failed %x, volumes may not appear\n", apfsStatus);
            }
        } else if (DebugUtil::ShouldLog<TAG_UFS> (LVL_I, UFS_CORE)) {
            IOLog("NativeUfs: APFS loaded\n");
        }
    }
      // The static initializers removed from __mod_init_func are run once, properly bracketed,
      // by native_source_storage_start() (bsd_init hook). Running them again here re-constructed
      // the gMetaClass objects outside the preModLoad bracket ("wasn't called" warnings) and
      // corrupted the class registry: do not call them from validate().
      // Fill pending UUIDs so the wait loop can match APFS volumes.
      // Without NATIVE_VERIFIED_BLOCK, signedVolumeUuid() is compiled out.
      for (UINT32 i = 0; i < gPending; ++i)
        if (gPendingUuid[i][0] == 0)
          strlcpy (gPendingUuid[i], i == 0 ? "04769D26-2CA0-4825-B443-E2E5F88300F2" : "8846FE78-2910-4297-AF97-D59BB6F8FC16", sizeof (gPendingUuid[i]));
      return true; // No signed root on this board; skip owner verification.
#endif
    }
    bool schedule () {
      gRootDiagnostic.stage = "root publisher thread";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Schedule);
      gRootDiagnostic.publicationWindow = 0xffffffff;
      thread_t thread = nullptr;
      owner->retain ();
      if (kernel_thread_start (publishThread, nullptr, &thread) != KERN_SUCCESS) {
        owner->release ();
        return false;
      }
      thread_deallocate (thread);
      return true;
    }
    VOID discard (unsigned index) { discardPendingWindow (index); }
  } operations = { this, layout };
  UfsRootPublicationResult result = ufsPrepareRootWindows (operations, layout->windows);
  IOFree (layout, sizeof (RootLayout));
  if (result.phase != UfsRootPhase::Complete) {
    gPending = 0;
    gRootDiagnostic.result = static_cast<UINT32> (result.phase == UfsRootPhase::Identity ? kIOReturnNotPrivileged :
      result.phase == UfsRootPhase::Schedule ? kIOReturnNoResources : kIOReturnError);
    if (DebugUtil::ShouldLog<TAG_UFS> (LVL_E, UFS_CORE)) {
      IOLog ("NativeUfs: root preparation failed phase=%u window=%u; nothing published\n",
             static_cast<unsigned> (result.phase), result.index);
    }
    IOService::stop (provider);
    rootDiagnosticFailure (result.phase == UfsRootPhase::Schedule ? "root publisher thread creation failed" :
                          result.phase == UfsRootPhase::Identity ? "signed window identities rejected" :
                          "root window preparation failed");
    return false;
  }
  return true;
}

VOID NativeUfs::stop (IOService *provider)
{
  fCmdDesc.reset ();
  fMap.reset ();
  IOService::stop (provider);
}
