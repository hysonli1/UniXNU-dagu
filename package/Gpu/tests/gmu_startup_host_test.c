/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test: feed the real cmd-db level tables read from the tablet into the kit's
 * A650GmuBuildStartup and print the resulting HFI performance tables. */
#include "A650Gmu.h"
#include "AdrenoFirmware.h"
#include "AdrenoHfi.h"
#include <stdio.h>

/* Host build: the firmware/HFI transport is AArch64-only (#error in AdrenoHfi.c).
 * BuildStartup does not use them; provide link stubs so the kit object links. */
AdrenoFirmwareResult AdrenoFirmwarePlanGmu(const uint8_t *firmware, size_t bytes,
    const AdrenoFirmwareRegion *regions, size_t region_count,
    AdrenoFirmwareBlock *blocks, size_t capacity, size_t *count)
{
    (void)firmware; (void)bytes; (void)regions; (void)region_count;
    (void)blocks; (void)capacity; if (count) *count = 0;
    return (AdrenoFirmwareResult)1;
}
AdrenoHfiStatus AdrenoHfiSend(AdrenoHfi *hfi, unsigned id, const uint32_t *payload,
    size_t payload_words, uint32_t *wire_header)
{
    (void)hfi; (void)id; (void)payload; (void)payload_words; (void)wire_header;
    return (AdrenoHfiStatus)1;
}
AdrenoHfiStatus AdrenoHfiPoll(AdrenoHfi *hfi, uint32_t *payload, size_t capacity,
    size_t *payload_words, uint32_t *firmware_error)
{
    (void)hfi; (void)payload; (void)capacity; (void)payload_words; (void)firmware_error;
    return (AdrenoHfiStatus)1;
}
AdrenoHfiStatus AdrenoHfiExchange(AdrenoHfi *hfi, unsigned id, const uint32_t *payload,
    size_t payload_words, unsigned poll_budget, int (*wait_once)(void *), uint32_t *reply,
    size_t reply_capacity, size_t *reply_words, uint32_t *firmware_error)
{
    (void)hfi; (void)id; (void)payload; (void)payload_words; (void)poll_budget;
    (void)wait_once; (void)reply; (void)reply_capacity; (void)reply_words; (void)firmware_error;
    return (AdrenoHfiStatus)1;
}

static void dump_startup(const AdrenoHfiStartupConfig *c)
{
    printf("gpu_count=%u gmu_count=%u bandwidth_count=%u ddr_count=%u cnoc_count=%u\n",
           c->gpu_count, c->gmu_count, c->bandwidth_count, c->ddr_count, c->cnoc_count);
    for (unsigned i = 0; i < c->gpu_count; i++) {
        printf("  gpu[%u] hz=%llu votes=0x%x\n", i, (unsigned long long)c->gpu[i].hz, c->gpu[i].vote);
    }
    for (unsigned i = 0; i < c->gmu_count; i++) {
        printf("  gmu[%u] hz=%llu votes=0x%x\n", i, (unsigned long long)c->gmu[i].hz, c->gmu[i].vote);
    }
    printf("  ddr: mc0=0x%x sh0=0x%x acv=0x%x data0=0x%x/0x%x/0x%x\n",
           c->ddr_addresses[0], c->ddr_addresses[1], c->ddr_addresses[2],
           c->ddr_data[0][0], c->ddr_data[0][1], c->ddr_data[0][2]);
    printf("  cnoc: cn0=0x%x data=0x%x\n", c->cnoc_addresses[0], c->cnoc_data[0][0]);
}

int main(void)
{
    static const unsigned short gfx[] = {0, 48, 64, 128, 144, 192, 224, 256, 320, 384, 416};
    static const unsigned short mx[]  = {0, 16, 128, 192, 224, 256, 320, 384, 416};
    static const unsigned short cx[]  = {0, 16, 64, 128, 192, 256, 320, 384, 416};
    AdrenoHfiStartupConfig c = {0};
    AdrenoHfiStartupStatus st = A650GmuBuildStartup(
        (const uint8_t *)gfx, sizeof(gfx), (const uint8_t *)mx, sizeof(mx),
        (const uint8_t *)cx, sizeof(cx), 0x50000, 0x50004, 0x5007c, 0x50074, &c);
    printf("A650GmuBuildStartup -> %d\n", (int)st);
    if (st != AdrenoHfiStartupSuccess) {
        printf("FAIL\n");
        return 1;
    }
    dump_startup(&c);
    printf("PASS\n");
    return 0;
}
