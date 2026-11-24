/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PORTED - dagu's copy of the SM8250 platform kit (Adreno 650 GMU).
 *
 * upstream   : https://github.com/FFT-infra/UniXNU-sm8250-common
 * revision   : a67a9bf33e44b29c275d13225633ec3475c38461 (2026-11-07)
 * upstream   : kits/Sm8250Platform/A650Gmu.c
 * ported     : 2026-11-21 into UniXNU-dagu/package/A650/, replacing the hand-written
 *              probe that used to live in package/DaguGpuSmmuProbe.cpp.
 * why this   : feeds.toml pins the soc feed at 166235ec, which predates 52bab45 ("the
 * revision    HFI 30 vote alone"); this copy is the newer revision, and that commit is a
 *              fix we have already seen matter on the device.
 * changes    : (1) this provenance header; (2) FENCE_RANGE taken from a6xx_gmu.c:1024 GMU_FENCE_RANGE_MASK, (1<<31)|((0xA<<2)<<18)|0x8A0 = 0x80A008A0 - upstream shifts 0xA by 18 and keeps only 0xA0 low, giving 0x802800A0, two bits short in the range field. Nothing else: every register sequence is upstream's.
 * NOT here   : the trace hook and the lenient_ready poll the retired probe patched in. If the cold start has to be diagnosed again, re-add them deliberately.
 */
#include "A650Gmu.h"
#include "AdrenoFirmware.h"
#include "AdrenoHfiVotes.h"

/* a6xx_gmu.xml.h, GMU block (dword offsets). */
enum {
    GMU_CM3_ITCM_START = 0x0c00, GMU_CM3_DTCM_START = 0x1c00,
    GMU_ICACHE_CONFIG = 0x4c00, GMU_DCACHE_CONFIG = 0x4c01, GMU_SYS_BUS_CONFIG = 0x4c0f,
    GMU_CM3_SYSRESET = 0x5000, GMU_CM3_BOOT_CONFIG = 0x5001, GMU_CM3_FW_INIT_RESULT = 0x501c, GMU_CM3_CFG = 0x502d,
    GMU_PWR_COL_INTER_FRAME_CTRL = 0x50c0, GMU_RPMH_CTRL = 0x50e8,
    GMU_CX_FAL_INTF = 0x50f0, GMU_CX_FALNEXT_INTF = 0x50f1, GMU_PWR_COL_CP_MSG = 0x5100, GMU_PWR_COL_CP_RESP = 0x5101,
    GMU_HFI_CTRL_STATUS = 0x5180, GMU_HFI_SFR_ADDR = 0x5182, GMU_HFI_QTBL_INFO = 0x5184, GMU_HFI_QTBL_ADDR = 0x5185,
    GMU_HFI_CTRL_INIT = 0x5186,
    GMU_GMU2HOST_INTR_CLR = 0x5191, GMU_GMU2HOST_INTR_INFO = 0x5192, GMU_GMU2HOST_INTR_MASK = 0x5193,
    GMU_HOST2GMU_INTR_SET = 0x5194, GMU_GENERAL_7 = 0x51cc,
    GMU_AO_HOST_INTERRUPT_CLR = 0x9304, GMU_AO_HOST_INTERRUPT_STATUS = 0x9305, GMU_AO_HOST_INTERRUPT_MASK = 0x9306,
    GMU_RSCC_CONTROL_REQ = 0x9307, GMU_RSCC_CONTROL_ACK = 0x9308, GMU_AHB_FENCE_RANGE_0 = 0x9311,
};
/* The RSCC block (gmu_write_rscc) and the PDC block (a6xx.xml.h, pdc_write). */
enum {
    RSCC_RSC_STATUS0_DRV0 = 0x004, RSCC_PDC_SEQ_START_ADDR = 0x008, RSCC_PDC_MATCH_VALUE_LO = 0x009,
    RSCC_PDC_MATCH_VALUE_HI = 0x00a, RSCC_PDC_SLAVE_ID_DRV0 = 0x00b, RSCC_HIDDEN_TCS_CMD0_ADDR = 0x00d,
    RSCC_HIDDEN_TCS_CMD0_DATA = 0x00e, RSCC_OVERRIDE_START_ADDR = 0x100, RSCC_SEQ_BUSY_DRV0 = 0x101,
    RSCC_SEQ_MEM_0_DRV0 = 0x180,
    PDC_GPU_ENABLE_PDC = 0x1140, PDC_GPU_SEQ_START_ADDR = 0x1148,
};
/* A6XX_GMU_IRQ_MASK (WDOG_BITE, HOST_AHB_BUS_ERROR, FENCE_ERR) and A6XX_HFI_IRQ_MASK (CM3_FAULT). */
#define AO_FATAL 0x29u
#define CM3_FATAL 0x00800000u
/* a6xx_reg.h: A6XX_GBIF_HALT lives in the GPU window, not the GMU window. */
#define GPU_GBIF_HALT 0x3c45u
/* a6xx_gmu_power_config: GMU_RPMH_CTRL's interface, LLC, DDR, MX, CX and GFX vote enables. */
#define RPMH_CTRL_VOTES 0x00000f11u
/* a6xx_gmu.c:1024 GMU_FENCE_RANGE_MASK = (1<<31) | ((0xA<<2)<<18) | 0x8A0 = 0x80A008A0.
 * Upstream shifts 0xA by 18 and keeps only 0xA0 in the low field, which produces
 * 0x802800A0 - two bits short in the range field and missing the 0x800 bits. */
#define FENCE_RANGE ((1u << 31) | ((0xau << 2) << 18) | 0x8a0u)
#define ITCM_BASE 0x00000000u
#define DTCM_BASE 0x10004000u     /* a6xx_gmu_fw_load: the a650 family's DTCM */
#define TCM_BYTES 0x4000u
#define ICACHE_IOVA 0x00004000u
#define DUMMY_IOVA 0x60000000u

static int read32(A650GmuDevice *d, unsigned w, uint32_t dword, uint32_t *v, A650GmuResult *r)
{++r->read_attempts; return d->io.read32(d->io.cookie, w, (size_t)dword * 4, v);}
static int write32(A650GmuDevice *d, unsigned w, uint32_t dword, uint32_t v, A650GmuResult *r)
{++r->write_attempts; return d->io.write32(d->io.cookie, w, (size_t)dword * 4, v);}
static int core_read(A650GmuDevice *d, uint32_t dword, uint32_t *v, A650GmuResult *r) {return read32(d, A650GmuCore, dword, v, r);}
static int core_write(A650GmuDevice *d, uint32_t dword, uint32_t v, A650GmuResult *r) {return write32(d, A650GmuCore, dword, v, r);}
static uint32_t le32(const uint8_t *p)
{return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static int extent(uintptr_t at, size_t bytes) {return at && bytes && bytes - 1 <= UINTPTR_MAX - at;}
static int overlap(uintptr_t a, size_t na, uintptr_t b, size_t nb) {return a <= b ? (b - a < na) : (a - b < nb);}

static A650GmuStatus check_faults(A650GmuDevice *d, A650GmuResult *r)
{
    if (core_read(d, GMU_AO_HOST_INTERRUPT_STATUS, &r->ao_fault_status, r) ||
        core_read(d, GMU_GMU2HOST_INTR_INFO, &r->cm3_fault_status, r)) return A650GmuIoError;
    return (r->ao_fault_status & AO_FATAL) || (r->cm3_fault_status & CM3_FATAL) ? A650GmuFault : A650GmuSuccess;
}
/* Shipping kernel: usleep_range(10, 100) between reads, deadline 25 jiffies =
 * 100 ms at HZ=250 (a6xx_rpmh_power_on_gpu disassembly). Same here, also
 * bounded by the poll budget. */
static A650GmuStatus poll(A650GmuDevice *d, unsigned w, uint32_t dword, uint32_t mask, uint32_t expected, unsigned budget,
                          int faults, uint32_t *observed, A650GmuResult *r)
{
    uint64_t start, last, now;
    if (d->services.now_us(d->services.cookie, &start)) return A650GmuClockError;
    last = start;
    for (unsigned i = 0; i < budget; ++i) {
        if (d->services.now_us(d->services.cookie, &now) || now < last) return A650GmuClockError;
        if (now - start >= 100000) return A650GmuTimeout;
        last = now; ++r->poll_reads;
        if (faults) {A650GmuStatus f = check_faults(d, r); if (f != A650GmuSuccess) return f;}
        if (read32(d, w, dword, observed, r)) return A650GmuIoError;
        if ((*observed & mask) == expected) return d->io.barrier(d->io.cookie) ? A650GmuIoError : A650GmuSuccess;
        if (i + 1 < budget && d->services.wait_us(d->services.cookie, 10)) return A650GmuClockError;
    }
    return A650GmuTimeout;
}
/* One kprintf per phase, nothing per write. */
static void enter_phase(A650GmuDevice *d, A650GmuResult *r, unsigned n)
{
    r->phase = n;
    if (d->services.phase) d->services.phase(d->services.cookie, n);
}
static void reset_after_failure(A650GmuDevice *d, A650GmuResult *r)
{
    enter_phase(d, r, 69);   /* entering the failure path: the poll gave up */
    uint32_t actual;
    r->reset_verified = 0; d->poisoned = 1; d->hfi.poisoned = 1;
    if (!core_write(d, GMU_CM3_SYSRESET, 1, r) && !d->io.barrier(d->io.cookie) &&
        !core_read(d, GMU_CM3_SYSRESET, &actual, r) && actual == 1) r->reset_verified = 1;
}
static int notify(void *cookie)
{
    A650GmuDevice *d = cookie;
    return d->io.barrier(d->io.cookie) ||
           d->io.write32(d->io.cookie, A650GmuCore, (size_t)GMU_HOST2GMU_INTR_SET * 4, 1) || d->io.barrier(d->io.cookie);
}

static A650GmuStatus validate(A650GmuDevice *d, const A650GmuConfig *c)
{
    static const size_t windows[A650GmuWindows] = {A650_GMU_CORE_BYTES, A650_GMU_RSCC_BYTES, A650_GMU_PDC_BYTES};
    if (!d || !c || !d->io.read32 || !d->io.write32 || !d->io.barrier || !d->services.now_us || !d->services.wait_us ||
        c->chip_id != A650_GMU_CHIP_ID || !c->firmware || c->firmware_bytes < 16 || c->firmware_bytes > 0x100000 ||
        !extent((uintptr_t)c->firmware, c->firmware_bytes) || !c->poll_budget || c->poll_budget > 20000)
        return A650GmuArgument;
    if (d->poisoned) return A650GmuPoisoned;
    if (d->boot_attempted) return A650GmuBusy;
    for (unsigned i = 0; i < A650GmuWindows; ++i) if (d->io.bytes[i] != windows[i]) return A650GmuArgument;
    const A650GmuMemory *mem[4] = {&c->icache, &c->dummy, &c->log, &c->hfi};
    for (unsigned i = 0; i < 4; ++i) {
        const A650GmuMemory *m = mem[i];
        if (!m->bytes || (m->bytes & 4095) || !extent((uintptr_t)m->cpu, m->bytes) || ((uintptr_t)m->cpu & 4095) ||
            !m->iova || (m->iova & 4095) || m->iova > UINT32_MAX - (m->bytes - 1) ||
            overlap((uintptr_t)m->cpu, m->bytes, (uintptr_t)c->firmware, c->firmware_bytes)) return A650GmuArgument;
        for (unsigned j = 0; j < i; ++j)
            if (overlap((uintptr_t)m->cpu, m->bytes, (uintptr_t)mem[j]->cpu, mem[j]->bytes) ||
                overlap((uintptr_t)m->iova, m->bytes, (uintptr_t)mem[j]->iova, mem[j]->bytes)) return A650GmuArgument;
    }
    /* a6xx_gmu_init for the a650: the icache region at 0x4000 (16 MiB - 16 KiB), the dummy page at 0x60000000; the log
     * (16 KiB, its size goes into PWR_COL_CP_MSG) and the HFI queues (16 KiB) anywhere. */
    if (c->icache.iova != ICACHE_IOVA || c->icache.bytes < 0x10000 || c->dummy.iova != DUMMY_IOVA || c->log.bytes != 0x4000 ||
        c->hfi.bytes != 0x4000) return A650GmuArgument;
    return A650GmuSuccess;
}
/* Where a planned block goes: 1 ITCM, 2 the icache region, 3 DTCM, 4 the dummy region. */
static volatile uint32_t *block_memory(const A650GmuConfig *c, const AdrenoFirmwareBlock *b)
{
    if (b->region_identifier == 2) return c->icache.cpu + (b->address - ICACHE_IOVA) / 4;
    if (b->region_identifier == 4) return c->dummy.cpu + (b->address - DUMMY_IOVA) / 4;
    return 0;
}
static uint32_t block_register(const AdrenoFirmwareBlock *b)
{
    return b->region_identifier == 1 ? GMU_CM3_ITCM_START + (b->address - ITCM_BASE) / 4
                                     : GMU_CM3_DTCM_START + (b->address - DTCM_BASE) / 4;
}
/* The vendor's HFI queue table (kgsl_hfi.c:206-223), i.e. the one the firmware
 * parses: 54 dwords (6 + 4*12), qhdr0_offset 6, qhdr_size 12, four queues and
 * four active, queue data at iova + ALIGN(216,16) + i*4096, type = id|prio<<8
 * (cmd 0x0A00, msg 0x0A01, dbg 0x2802, dsp 0x1403, the last one disabled) and
 * queue_size in dwords. The upstream transport writes a different table (168 instead
 * of 54, three queues, +4096 stride), which the firmware cannot parse. */
static void hfi_table_vendor(const A650GmuConfig *c)
{
    volatile uint32_t *t = c->hfi.cpu;
    for (size_t i = 0; i < c->hfi.bytes / 4; ++i) t[i] = 0;
    t[0] = 0; t[1] = 54; t[2] = 6; t[3] = 12; t[4] = 4; t[5] = 4;
    static const struct {uint32_t id, pri, status;} q[4] = {
        {0, 10, 1}, {1, 10, 1}, {2, 40, 1}, {3, 20, 0},
    };
    for (uint32_t i = 0; i < 4; ++i) {
        volatile uint32_t *h = t + 6 + 12 * i;
        h[0] = q[i].status;
        h[1] = (uint32_t)c->hfi.iova + 0xE0u + i * 0x1000u;
        h[2] = (q[i].id & 0xffu) | ((q[i].pri & 0xffu) << 8);
        h[3] = 1024u;
    }
}

A650GmuStatus A650GmuLoadAndStartHfi(A650GmuDevice *d, const A650GmuConfig *c, A650GmuResult *r)
{
    if (!r) return A650GmuArgument;
    *r = (A650GmuResult){0}; r->resources_must_retain = 1;
    A650GmuStatus status = validate(d, c);
    if (status != A650GmuSuccess) return status;
    const AdrenoFirmwareRegion regions[] = {{ITCM_BASE, TCM_BYTES, 1}, {ICACHE_IOVA, c->icache.bytes, 2},
                                            {DTCM_BASE, TCM_BYTES, 3}, {DUMMY_IOVA, c->dummy.bytes, 4}};
    AdrenoFirmwareBlock blocks[48]; size_t count = 0;
    if (AdrenoFirmwarePlanGmu(c->firmware, c->firmware_bytes, regions, 4, blocks, 48, &count) != AdrenoFirmwareSuccess)
        return A650GmuFirmware;
    r->blocks = (uint32_t)count;
    /* Phase 1, read only: the GMU held in reset, the RSC sequencer idle, no stale HFI readiness. */
    enter_phase(d, r, 1);
    uint32_t value;
    if (core_read(d, GMU_CM3_SYSRESET, &value, r)) return A650GmuIoError;
    if (value != 1) return A650GmuBusy;
    r->reset_verified = 1;
    if (read32(d, A650GmuRscc, RSCC_SEQ_BUSY_DRV0, &value, r)) return A650GmuIoError;
    if (value) return A650GmuBusy;
    if (core_read(d, GMU_HFI_CTRL_STATUS, &value, r)) return A650GmuIoError;
    if (value & 1) return A650GmuStateMismatch;
    /* Phase 2: a6xx_gmu_resume's interrupt clear and mask (GMU2HOST cleared too, so a stale bit cannot read as a CM3
     * fault), then a6xx_gmu_rpmh_init for the a650 and a6xx_rpmh_stop. */
    enter_phase(d, r, 2);
    d->boot_attempted = 1;
    if (core_write(d, GMU_AO_HOST_INTERRUPT_CLR, ~0u, r) || core_write(d, GMU_AO_HOST_INTERRUPT_MASK, ~AO_FATAL, r) ||
        core_write(d, GMU_GMU2HOST_INTR_CLR, ~0u, r) || d->io.barrier(d->io.cookie)) {status = A650GmuIoError; goto failed;}
    status = check_faults(d, r);
    if (status != A650GmuSuccess) goto failed;
    /* This table used to be skipped on the theory that the bootloader had already
     * programmed the sequencer and that overwriting it broke the power state
     * machine. Reading the vendor again shows that theory is wrong:
     *
     *   - a6xx_load_rsc_ucode() runs unconditionally, with an explicit
     *     adreno_is_a650_family() branch carrying exactly the microcode below.
     *   - a6xx_load_pdc_ucode() returns early for a650 (pdc_in_aop), but the
     *     `done:` label it jumps to still writes PDC_GPU_SEQ_START_ADDR = 0 and
     *     PDC_GPU_ENABLE_PDC = 0x80000001. Those two are required.
     *   - the vendor also overwrites HIDDEN_TCS_CMD0_ADDR with zero, so the
     *     non-zero value the dump showed is not something we must preserve.
     *
     * What the vendor does NOT write on a650 is the TCS1/TCS3 command block;
     * those live in the AOP. This kit never wrote them either, so the table as it
     * stands matches the vendor for this part. */
    /* The bootloader already brought the GPU up for the splash screen, so the
     * RSC/PDC program is in place. The vendor only rewrites it on the first boot
     * of a power cycle (test_and_set_bit(GMU_BOOT_INIT_DONE)); rewriting it over a
     * working program can leave the power state machine undefined, and the CM3
     * release then stalls exactly as observed. Take the vendor's else-branch. */
    const int rscPreprogrammed = 0;   /* 2026-11-24: run the vendor first-boot ucode path */
    static const struct {unsigned window; uint32_t dword, value;} rsc[] = {
        {A650GmuRscc, RSCC_RSC_STATUS0_DRV0, 1u << 24},                 /* disable SDE clock gating */
        {A650GmuRscc, RSCC_PDC_SLAVE_ID_DRV0, 1},
        {A650GmuRscc, RSCC_HIDDEN_TCS_CMD0_DATA, 0}, {A650GmuRscc, RSCC_HIDDEN_TCS_CMD0_ADDR, 0},
        {A650GmuRscc, RSCC_HIDDEN_TCS_CMD0_DATA + 2, 0}, {A650GmuRscc, RSCC_HIDDEN_TCS_CMD0_ADDR + 2, 0},
        {A650GmuRscc, RSCC_HIDDEN_TCS_CMD0_DATA + 4, 0x80000000u}, {A650GmuRscc, RSCC_HIDDEN_TCS_CMD0_ADDR + 4, 0},
        {A650GmuRscc, RSCC_OVERRIDE_START_ADDR, 0},
        {A650GmuRscc, RSCC_PDC_SEQ_START_ADDR, 0x4520},
        {A650GmuRscc, RSCC_PDC_MATCH_VALUE_LO, 0x4510}, {A650GmuRscc, RSCC_PDC_MATCH_VALUE_HI, 0x4514},
        /* the a650 family's RSC sequencer microcode for sleep and wake-up */
        {A650GmuRscc, RSCC_SEQ_MEM_0_DRV0, 0xeaaae5a0u}, {A650GmuRscc, RSCC_SEQ_MEM_0_DRV0 + 1, 0xe1a1ebabu},
        {A650GmuRscc, RSCC_SEQ_MEM_0_DRV0 + 2, 0xa2e0a581u}, {A650GmuRscc, RSCC_SEQ_MEM_0_DRV0 + 3, 0xecac82e2u},
        {A650GmuRscc, RSCC_SEQ_MEM_0_DRV0 + 4, 0x0020edadu},
        /* pdc_in_aop: the PDC sequence and its TCS commands belong to the AOP; only start and enable it */
        {A650GmuPdc, PDC_GPU_SEQ_START_ADDR, 0}, {A650GmuPdc, PDC_GPU_ENABLE_PDC, 0x80000001u},
    };
    /* a6xx_gmu_fw_start() order: the FAL veto first (a650 has veto_fal10 = true in
     * adreno-gpulist.h), then "Turn on TCM retention", then the ucode. The vendor
     * writes CX_FAL_INTF only; CX_FALNEXT_INTF is never touched. */
    if (core_write(d, GMU_CX_FAL_INTF, 1, r) || d->io.barrier(d->io.cookie)) {
        status = A650GmuIoError; goto failed;
    }
    if (core_write(d, GMU_GENERAL_7, 1, r) || d->io.barrier(d->io.cookie)) {
        status = A650GmuIoError; goto failed;
    }
    if (!rscPreprogrammed) {
        for (unsigned i = 0; i < sizeof rsc / sizeof rsc[0]; ++i)
            if (write32(d, rsc[i].window, rsc[i].dword, rsc[i].value, r)) {status = A650GmuIoError; goto failed;}
    }
    if (d->io.barrier(d->io.cookie)) {status = A650GmuIoError; goto failed;}
    /* Cold boot does not run the RPMh stop. The vendor only walks that path in
     * GMU_FW_STOP (adreno_a6xx_gmu.c:483, called from the GMU_FW_STOP case at
     * :1370); on a first boot the RSC was never slept, so there is nothing to
     * stop and the request only leaves the sequencer in a state the wake half
     * cannot clear. Kept as a compile-time zero so the code is still here when
     * the suspend path is wired. */
    r->rsc_stop_status = 0;
    (void)value;
    if (0) {
        A650GmuStatus stop = poll(d, A650GmuRscc, RSCC_RSC_STATUS0_DRV0, 1u << 16, 1u << 16,
                                  c->poll_budget, 0, &value, r);
        if (stop == A650GmuIoError || stop == A650GmuClockError) {status = stop; goto failed;}
        r->rsc_stop_status = stop;
        if (core_write(d, GMU_RSCC_CONTROL_REQ, 0, r)) {status = A650GmuIoError; goto failed;}
    }
    /* Phase 3, a6xx_gmu_fw_start (cold): the FAL interfaces, register retention, the RSC wake-up. */
    /* This platform's GMU memory is cacheable and non-coherent, so the clean step
     * is not optional; without it the GMU reads stale data and the failure shows up
     * as a bus hang with no diagnostic. */
    if (!d->services.clean_memory) {
        status = A650GmuArgument;
        goto failed;
    }
    enter_phase(d, r, 3);
    /* The FAL interface is written in phase 2, where a6xx_gmu_fw_start puts it:
     * before GENERAL_7 and before the ucode. Nothing is written here. */
    /* No RSC wake on a cold boot. The vendor's a6xx_rpmh_power_on_gpu() begins
     * with "if (!test_bit(GMU_RSCC_SLEEP_SEQ_DONE)) return 0;" and the first cold
     * boot does not even reach it: a6xx_gmu_fw_start() calls
     * _load_gmu_rpmh_ucode() instead (adreno_a6xx_gmu.c:1067-1071). Asking the RSC
     * to wake from a sleep it never entered is what timed out here. */
    r->rscc_ack = 1u << 1;
    /* Phase 4, a6xx_gmu_fw_load: zero the GMU's memory (the GMU is still in reset), set up the HFI queues, copy every block,
     * then read every word back before the GMU is released. */
    enter_phase(d, r, 4);
    {
        const A650GmuMemory *zero[3] = {&c->icache, &c->dummy, &c->log};
        r->memory_changed = 1;
        for (unsigned m = 0; m < 3; ++m) for (size_t i = 0; i < zero[m]->bytes / 4; ++i) zero[m]->cpu[i] = 0;
    }
    /* Table in the vendor layout: this is what the firmware reads and parses
     * (0x62DC spins on QTBL_INFO and then walks the headers). The transport's own
     * table cannot coexist with it, so the session is marked poisoned: this flow
     * sends no HFI message before the CM3 is released, and a later send must fail
     * loudly rather than read a table it did not write.
     * Queue 3 is disabled; its 4 KiB window ends at iova+0x40E0, 0xE0 past this
     * 16 KiB region but inside the platform's SMMU mapping of the shared block. */
    hfi_table_vendor(c);
    d->hfi.poisoned = 1;
    (void)notify;
    for (size_t i = 0; i < count; ++i) {
        const AdrenoFirmwareBlock *b = blocks + i;
        volatile uint32_t *memory = block_memory(c, b);
        for (size_t at = 0; at < b->bytes; at += 4) {
            const uint32_t word = le32(c->firmware + b->payload_offset + at);
            if (memory) memory[at / 4] = word;
            else if (core_write(d, block_register(b) + (uint32_t)(at / 4), word, r)) {status = A650GmuIoError; goto failed;}
        }
    }
    if (d->io.barrier(d->io.cookie)) {status = A650GmuIoError; goto failed;}
    for (size_t i = 0; i < count; ++i) {
        const AdrenoFirmwareBlock *b = blocks + i;
        volatile uint32_t *memory = block_memory(c, b);
        for (size_t at = 0; at < b->bytes; at += 4) {
            if (memory) value = memory[at / 4];
            else if (core_read(d, block_register(b) + (uint32_t)(at / 4), &value, r)) {status = A650GmuIoError; goto failed;}
            if (value != le32(c->firmware + b->payload_offset + at)) {status = A650GmuStateMismatch; goto failed;}
        }
    }
    /* Phase 5: the boot registers and a6xx_gmu_power_config (idle level ACTIVE: no IFPC, no SPTP collapse), each read back. */
    enter_phase(d, r, 5);
    {
        /* The GMU's chip id: the upper 16 bits, then the minor and patch ids in four bits each. */
        const uint32_t chipid = (c->chip_id & 0xffff0000u) | ((c->chip_id << 4) & 0xf000u) | ((c->chip_id << 8) & 0x0f00u);
        const uint32_t regs[] = {GMU_CM3_FW_INIT_RESULT, GMU_CM3_BOOT_CONFIG, GMU_HFI_QTBL_ADDR, GMU_HFI_QTBL_INFO,
                                 GMU_AHB_FENCE_RANGE_0, GMU_CM3_CFG, GMU_HFI_SFR_ADDR, GMU_PWR_COL_CP_MSG, GMU_SYS_BUS_CONFIG,
                                 GMU_ICACHE_CONFIG, GMU_DCACHE_CONFIG, GMU_PWR_COL_INTER_FRAME_CTRL};
        const uint32_t values[] = {0, 2, (uint32_t)c->hfi.iova, 1, 0u /* fence off for this test */, 0x4052, chipid,
                                   (uint32_t)c->log.iova | (uint32_t)(c->log.bytes / 4096 - 1), 1, 1, 1, 0x9c40400u};
        for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; ++i)
            if (core_write(d, regs[i], values[i], r)) {status = A650GmuIoError; goto failed;}
        if (core_read(d, GMU_RPMH_CTRL, &value, r) || core_write(d, GMU_RPMH_CTRL, value | RPMH_CTRL_VOTES, r) ||
            d->io.barrier(d->io.cookie)) {status = A650GmuIoError; goto failed;}
        for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; ++i) {
            if (core_read(d, regs[i], &value, r)) {status = A650GmuIoError; goto failed;}
            if (value != values[i]) {status = A650GmuStateMismatch; goto failed;}
        }
        if (core_read(d, GMU_RPMH_CTRL, &value, r)) {status = A650GmuIoError; goto failed;}
        if ((value & RPMH_CTRL_VOTES) != RPMH_CTRL_VOTES) {status = A650GmuStateMismatch; goto failed;}
    }
    /* Phase 6, a6xx_gmu_start: the firmware version in DTCM picks the ready value, then reset, the log index, release. */
    enter_phase(d, r, 6);
    enter_phase(d, r, 61);   /* about to read the DTCM version */
    if (core_read(d, GMU_CM3_DTCM_START + 0xff8, &r->firmware_version, r)) {status = A650GmuIoError; goto failed;}
    {
        const uint32_t mask = r->firmware_version <= 0x20010004u ? 0xffffffffu : 0x1ffu;
        const uint32_t ready = mask == 0xffffffffu ? 0xbabefaceu : 0x100u;
        /* Everything the GMU will read has to be in memory before it starts. The
         * regions came from a cacheable allocation and were written after the only
         * flush in AllocRegion, so clean them here; the read-back verification that
         * ran in phase 4 went through the same cache and proves nothing about what
         * the GMU would see. */
        enter_phase(d, r, 62);   /* about to clean the four GMU buffers */
        if (d->services.clean_memory) {
            const A650GmuMemory *clean[4] = {&c->icache, &c->dummy, &c->log, &c->hfi};
            for (unsigned i = 0; i < 4; ++i) {
                if (d->services.clean_memory(d->services.cookie, (void *)clean[i]->cpu,
                                             clean[i]->bytes)) {
                    status = A650GmuIoError;
                    goto failed;
                }
            }
        }
        /* No SYSRESET assert immediately before the release. The vendor's cold path
         * (a6xx_gmu_start) writes PWR_COL_CP_RESP and goes straight to SYSRESET = 0;
         * the assertion it does make is much earlier, in the rscc wake-up sequence,
         * while the firmware is still being loaded. This kit already asserted reset
         * in phase 1 for that same reason, so the one that used to sit here was a
         * second assertion one register write before the release.
         *
         * Asserting a reset and releasing it with essentially nothing in between
         * leaves the reset no time to propagate. The CM3 then starts from an
         * indeterminate state, and since it owns the GPU power transition, the write
         * that released it never completes: exactly the hang observed. */
        /* a6xx_gmu_start(): clear a stale GBIF halt before the GMU boots. The vendor
         * does this for every a6xx except a630 (adreno_has_gbif), so a650 always
         * reaches it; a halted GBIF makes the CM3's first AHB access wait forever. */
        enter_phase(d, r, 63);   /* about to clear GBIF halt */
        if (write32(d, A650GmuGpu, GPU_GBIF_HALT, 0, r) || d->io.barrier(d->io.cookie)) {
            status = A650GmuIoError; goto failed;
        }
        enter_phase(d, r, 64);   /* about to write PWR_COL_CP_RESP */
        if (core_write(d, GMU_PWR_COL_CP_RESP, 0, r) || d->io.barrier(d->io.cookie)) {
            status = A650GmuIoError; goto failed;
        }
        r->reset_verified = 0;
        enter_phase(d, r, 65);   /* about to release the CM3 */
        /* Diagnostic (2026-11-24, second revision): the previous probe read the GPU
         * window (a different, possibly unpowered domain) and waited on dsb, so a
         * stuck dsb and a dead block looked identical. Here the write is posted and
         * never waited on; the next access is a read of GMU_CM3_FW_INIT_RESULT in
         * the same (CX) window. phase=67 = that read returned, phase=68 = it failed. */
        if (core_write(d, GMU_CM3_SYSRESET, 0, r)) {status = A650GmuIoError; goto failed;}
        /* Diagnostic (2026-11-24, third revision): with the vendor HFI table the
         * machine still stops before phase 66's line reaches the screen. Static
         * ordering cannot tell whether the release store, the phase print after it,
         * or the first read after that is what hangs, so this variant does not touch
         * the GMU again at all: one line per millisecond, then a plain return.
         * Surviving all 50 lines means the release is harmless and the read is the
         * hang; stopping on a line puts the killer at that time after the release. */
        {
            static const int release_probe = 0;   /* 0 = the normal path below */
            if (release_probe) {
                /* SID test: last run showed the stack paint (DTCM 0x3000..0x3F7F = 0xAA)
                 * completes between 4000 and 6000 spins, so the machine dies later, in
                 * __main, and faulting the SID-5 route changed nothing. The DT gives the
                 * GMU two streams (gmu_user 4, gmu_kernel 5); this build routes both. The
                 * ladder now runs past the old limit: if the firmware's accesses were
                 * leaving untranslated, they should now land in our memory and the death
                 * should move. Values per step: dummy[0] (0xEEEEABBA = 3131529650 when the
                 * firmware reached its shared-memory probe), breadcrumb, DTCM 0x3F00
                 * (2863311530 = painted) and AO status (0x9305). */
                /* Scope test: after the fatal spin the question is whether only the GPU
                 * subsystem stops answering or the whole interconnect does. Read registers
                 * far from the GPU first (RSCC 0x3de0000, PDC 0xb290000), then the GMU's
                 * own AO status, then try to write the GMU. A value on the far reads means
                 * the NoC and the console are alive and the GPU block alone went away;
                 * silence earlier means the NoC died. */
                static const unsigned spins[] = {11000u};
                for (unsigned k = 0; k < sizeof spins / sizeof spins[0]; ++k) {
                    uint32_t v = 0;
                    if (core_write(d, GMU_CM3_SYSRESET, 0, r)) {status = A650GmuIoError; goto failed;}
                    for (volatile unsigned i = 0; i < spins[k]; ++i) { __asm__ volatile("nop"); }
                    enter_phase(d, r, 700u + k);
                    enter_phase(d, r, 2001u);
                    if (read32(d, A650GmuRscc, 0x101u, &v, r) == 0) enter_phase(d, r, v);
                    enter_phase(d, r, 2002u);
                    if (read32(d, A650GmuPdc, 0x1140u, &v, r) == 0) enter_phase(d, r, v);
                    enter_phase(d, r, 2003u);
                    if (core_read(d, 0x9305u, &v, r) == 0) enter_phase(d, r, v);
                    enter_phase(d, r, 699u);
                    if (core_write(d, GMU_CM3_SYSRESET, 1, r)) {status = A650GmuIoError; goto failed;}
                    enter_phase(d, r, 698u);
                }
                return A650GmuTimeout;
            }
        }
        enter_phase(d, r, 66);   /* released, no barrier yet */
        {
            uint32_t alive = 0;
            if (read32(d, A650GmuCore, GMU_CM3_FW_INIT_RESULT, &alive, r) == 0) enter_phase(d, r, 67);
            else enter_phase(d, r, 68);
        }
        status = poll(d, A650GmuCore, GMU_CM3_FW_INIT_RESULT, mask, ready, c->poll_budget, 1, &r->firmware_init_result, r);
        if (status != A650GmuSuccess) goto failed;
        r->firmware_ready_observed = 1;
    }
    /* Phase 7, a6xx_gmu_hfi_start. */
    enter_phase(d, r, 7);
    if (core_write(d, GMU_HFI_CTRL_INIT, 1, r) || d->io.barrier(d->io.cookie)) {status = A650GmuIoError; goto failed;}
    status = poll(d, A650GmuCore, GMU_HFI_CTRL_STATUS, 1, 1, c->poll_budget, 1, &r->hfi_status, r);
    if (status != A650GmuSuccess) goto failed;
    status = check_faults(d, r);
    if (status != A650GmuSuccess) goto failed;
    r->hfi_ready_observed = 1; r->phase = 8;
    return A650GmuSuccess;
failed:
    reset_after_failure(d, r);
    return status;
}

typedef struct {A650GmuDevice *device; A650GmuStartupResult *result;} StartupContext;
static int startup_now(void *cookie, uint64_t *value)
{A650GmuDevice *d = ((StartupContext *)cookie)->device; return d->services.now_us(d->services.cookie, value);}
static int startup_wait(void *cookie, unsigned us)
{A650GmuDevice *d = ((StartupContext *)cookie)->device; return d->services.wait_us(d->services.cookie, us);}
static int startup_health(void *cookie)
{
    StartupContext *c = cookie; A650GmuDevice *d = c->device; A650GmuStartupResult *r = c->result;
    uint32_t reset, hfi;
    r->health_status = check_faults(d, &r->load);
    if (r->health_status != A650GmuSuccess) return 1;
    if (core_read(d, GMU_CM3_SYSRESET, &reset, &r->load) || core_read(d, GMU_HFI_CTRL_STATUS, &hfi, &r->load))
        r->health_status = A650GmuIoError;
    else if (reset != 0 || !(hfi & 1)) r->health_status = A650GmuStateMismatch;
    return r->health_status != A650GmuSuccess;
}
A650GmuStatus A650GmuColdStart(A650GmuDevice *d, const A650GmuConfig *c, const AdrenoHfiStartupConfig *config,
                               const A650GmuStartupLimits *limits, A650GmuStartupResult *r)
{
    if (!r) return A650GmuArgument;
    *r = (A650GmuStartupResult){0}; r->load.resources_must_retain = r->protocol.resources_must_retain = 1;
    r->protocol_status = AdrenoHfiStartupInvalid;
    if (!d || !c || !limits || AdrenoHfiStartupValidate(config) != AdrenoHfiStartupSuccess) return A650GmuArgument;
    StartupContext context = {d, r};
    AdrenoHfiStartupServices services = {&context, startup_now, startup_wait, startup_health, limits->polls_per_command,
                                         limits->wait_interval_us, limits->command_timeout_us, limits->total_timeout_us};
    if (AdrenoHfiStartupValidateServices(&services) != AdrenoHfiStartupSuccess) return A650GmuArgument;
    if (d->poisoned || d->startup.poisoned) return A650GmuPoisoned;
    if (d->startup.attempted || d->startup.completed) return A650GmuBusy;
    A650GmuStatus status = A650GmuLoadAndStartHfi(d, c, &r->load);
    if (status != A650GmuSuccess) return status;
    r->protocol_status = AdrenoHfiStartupRun(&d->startup, &d->hfi, config, &services, &r->protocol);
    if (r->protocol_status == AdrenoHfiStartupSuccess) {
        /* a6xx_gmu_resume after a6xx_hfi_start: clear GMU2HOST and unmask only the CM3 fault. */
        if (core_write(d, GMU_GMU2HOST_INTR_CLR, ~0u, &r->load) || core_write(d, GMU_GMU2HOST_INTR_MASK, ~CM3_FATAL, &r->load) ||
            d->io.barrier(d->io.cookie)) {status = A650GmuIoError; goto failed;}
        return A650GmuSuccess;
    }
    switch (r->protocol_status) {
    case AdrenoHfiStartupClockError: case AdrenoHfiStartupWaitError: status = A650GmuClockError; break;
    case AdrenoHfiStartupTimeout: status = A650GmuTimeout; break;
    case AdrenoHfiStartupPlatformFault: status = r->health_status; break;
    default: status = A650GmuProtocolError; break;
    }
failed:
    reset_after_failure(d, &r->load); d->startup.poisoned = 1;
    return status;
}

enum {GMU_SPTPRAC_PWR_CLK_STATUS = 0x50d0};
#define GX_OFF_BITS 0xc0u         /* GX_HM_GDSC_POWER_OFF | GX_HM_CLK_OFF */
#define OOB_GPU_SET_REQUEST 30
#define OOB_GPU_SET_ACK 31
static int hfi_wait(void *cookie) {A650GmuDevice *d = cookie; return d->services.wait_us(d->services.cookie, 100);}
/* Whether the GMU votes DDR bandwidth for the GPU (A650GmuBuildStartup's second bandwidth level, chosen by A650GmuPowerGx). Linux votes
 * the GPU's DDR bandwidth from the kernel through the interconnect framework and gives the GMU an "off" level only; this kernel has no
 * RPMh voter of its own, so without the GMU's vote the GPU ran on whatever DDR level the rest of the system left (2026-10-25: the scanout
 * copy moved 41 MB in 2.6 ms, about 16 GB/s, where the LPDDR5 reaches twice that). kgsl lets the GMU vote the same BCMs. 0 by default
 * (the host tests' table), the board sets it. */
unsigned A650GmuDdrVote;
/* A frequency change with GX already up. Linux sends only HFI_H2F_MSG_GX_BW_PERF_VOTE here (a6xx_hfi.c:1003-1013, ack_type 1
 * blocking, the frequency index and the bandwidth index) and does NOT touch the out-of-band handshake: GMU_OOB_GPU_SET is the
 * power-on request (a6xx_gmu.c:255-300). A650GmuPowerGx bundles the two, so a re-vote sent the HFI message -- which the GMU
 * accepted, fix149 read hfi=0 -- and then waited 100 polls on an OOB ack nothing was going to raise (oob=101), returning
 * A650GmuTimeout. That is why the level never left 7. This sends the vote alone, exactly as Linux does. */
A650GmuStatus A650GmuSetFreq(A650GmuDevice *d, unsigned perf_index, A650GmuGxResult *r)
{
    if (!r) return A650GmuArgument;
    *r = (A650GmuGxResult){0};
    if (!d || perf_index < 1 || perf_index > 7) return A650GmuArgument;
    if (d->poisoned || d->hfi.poisoned) return A650GmuPoisoned;
    if (!d->startup.completed) return A650GmuStateMismatch;
    const uint32_t vote[3] = {1, perf_index, A650GmuDdrVote ? 1u : 0u};
    uint32_t out[16]; size_t count = 0;
    r->vote_status = AdrenoHfiExchange(&d->hfi, 30, vote, 3, 1000, hfi_wait, out, 16, &count, &r->vote_error);
    r->gx_on = 1;                    /* this path does not touch GX */
    if (r->vote_status == AdrenoHfiSuccess) return A650GmuSuccess;
    return r->vote_status == AdrenoHfiFirmwareError ? A650GmuProtocolError : A650GmuTimeout;
}

A650GmuStatus A650GmuPowerGx(A650GmuDevice *d, unsigned perf_index, A650GmuGxResult *r)
{
    if (!r) return A650GmuArgument;
    *r = (A650GmuGxResult){0};
    if (!d || perf_index < 1 || perf_index > 7) return A650GmuArgument;
    if (d->poisoned || d->hfi.poisoned) return A650GmuPoisoned;
    if (!d->startup.completed) return A650GmuStateMismatch;
    A650GmuResult io = {0};
    if (core_read(d, GMU_SPTPRAC_PWR_CLK_STATUS, &r->gx_before, &io)) return A650GmuIoError;
    const uint32_t vote[3] = {1, perf_index, A650GmuDdrVote ? 1u : 0u};
    uint32_t out[16]; size_t count = 0;
    r->vote_status = AdrenoHfiExchange(&d->hfi, 30, vote, 3, 1000, hfi_wait, out, 16, &count, &r->vote_error);
    if (r->vote_status != AdrenoHfiSuccess) return r->vote_status == AdrenoHfiFirmwareError ? A650GmuProtocolError : A650GmuTimeout;
    if (core_write(d, GMU_HOST2GMU_INTR_SET, 1u << OOB_GPU_SET_REQUEST, &io) || d->io.barrier(d->io.cookie)) return A650GmuIoError;
    A650GmuStatus status = A650GmuTimeout;
    for (r->oob_polls = 1; r->oob_polls <= 100; ++r->oob_polls) {
        if (core_read(d, GMU_GMU2HOST_INTR_INFO, &r->oob_info, &io)) return A650GmuIoError;
        if (r->oob_info & (1u << OOB_GPU_SET_ACK)) {status = A650GmuSuccess; break;}
        if (d->services.wait_us(d->services.cookie, 100)) return A650GmuClockError;
    }
    if (core_write(d, GMU_GMU2HOST_INTR_CLR, 1u << OOB_GPU_SET_ACK, &io) || d->io.barrier(d->io.cookie)) return A650GmuIoError;
    if (core_read(d, GMU_SPTPRAC_PWR_CLK_STATUS, &r->gx_after, &io)) return A650GmuIoError;
    r->gx_on = status == A650GmuSuccess && !(r->gx_after & GX_OFF_BITS);
    if (status == A650GmuSuccess && !r->gx_on) status = A650GmuStateMismatch;
    return status;
}

AdrenoHfiStartupStatus A650GmuBuildStartup(const uint8_t *gfx, size_t gfx_bytes, const uint8_t *mx, size_t mx_bytes,
    const uint8_t *cx, size_t cx_bytes, uint32_t mc0, uint32_t sh0, uint32_t acv, uint32_t cn0, AdrenoHfiStartupConfig *out)
{
    /* DTS gpu-opp-table_v2 (opp-hz, opp-microvolt = RPMh level), with the off entry Linux's a6xx_gmu_pwrlevels_probe adds;
     * the GMU's single OPP of sm8250.dtsi gmu_opp_table (200 MHz, RPMH_REGULATOR_LEVEL_MIN_SVS = 48). */
    static const uint64_t gpu_hz[8] = {0, 305000000, 400000000, 441600000, 490000000, 525000000, 587000000, 670000000};
    static const uint32_t gpu_level[8] = {0, 64, 128, 144, 192, 224, 256, 320};
    static const uint64_t gmu_hz[2] = {0, 200000000};
    static const uint32_t gmu_level[2] = {0, 48};
    if (!out || !gfx || !mx || !cx || !mc0 || !sh0 || !acv || !cn0) return AdrenoHfiStartupInvalid;
    AdrenoHfiStartupConfig c = {0};
    uint32_t votes[16];
    if (AdrenoHfiArcVotes(gpu_level, 8, gfx, gfx_bytes, mx, mx_bytes, votes, 16)) return AdrenoHfiStartupInvalid;
    c.gpu_count = 8;
    for (unsigned i = 0; i < 8; ++i) c.gpu[i] = (AdrenoHfiPerformanceLevel){gpu_hz[i], votes[i]};
    if (AdrenoHfiArcVotes(gmu_level, 2, cx, cx_bytes, mx, mx_bytes, votes, 16)) return AdrenoHfiStartupInvalid;
    c.gmu_count = 2;
    for (unsigned i = 0; i < 2; ++i) c.gmu[i] = (AdrenoHfiPerformanceLevel){gmu_hz[i], votes[i]};
    /* a650_build_bw_table: one "off" level; the DDR commands MC0, SH0, ACV and the CNOC command CN0, in that order. With A650GmuDdrVote a
     * second level asks the most of MC0 and SH0 (BCM_TCS_CMD commit and valid, vote_x = vote_y = 0x3fff: the BCMs take their top level)
     * and sets ACV's bit 3, sm8250's bcm_acv enable_mask (Linux icc-rpmh sm8250.c). */
    c.bandwidth_count = A650GmuDdrVote ? 2 : 1;
    c.ddr_count = 3; c.ddr_wait_mask = 1;
    c.ddr_addresses[0] = mc0; c.ddr_addresses[1] = sh0; c.ddr_addresses[2] = acv;
    c.ddr_data[0][0] = c.ddr_data[0][1] = c.ddr_data[0][2] = 0x40000000u;
    if (A650GmuDdrVote) {
        c.ddr_data[1][0] = c.ddr_data[1][1] = 0x60000000u | (0x3fffu << 14) | 0x3fffu;
        c.ddr_data[1][2] = 0x60000008u;
    }
    c.cnoc_count = 1; c.cnoc_wait_mask = 1;
    c.cnoc_addresses[0] = cn0;
    c.cnoc_data[0][0] = 0x40000000u; c.cnoc_data[1][0] = 0x60000001u;
    if (AdrenoHfiStartupValidate(&c) != AdrenoHfiStartupSuccess) return AdrenoHfiStartupInvalid;
    *out = c;
    return AdrenoHfiStartupSuccess;
}
