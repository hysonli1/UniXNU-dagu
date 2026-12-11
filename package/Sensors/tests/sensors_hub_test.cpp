/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for the M1 Sensors Hub (P0-1): builds the same DaguSensorHub.cpp the kernel
 * links, via -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED. The two weak hooks get strong defs
 * here so `sensor.lid` / `sensor.status` are observable. */
#include "DaguSensorHub.h"
#include <cstdio>

static UINT8 gOverride = 0xff;
static INT32 gMatchStatus = -1;
static int   gFailures  = 0;

extern "C" VOID dagu_hall_set_override(UINT8 mode)
{
    gOverride = mode;
}

extern "C" INT32 dagu_power_source_match_status(VOID)
{
    return gMatchStatus;
}

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++gFailures;                                                  \
        }                                                                 \
    } while (0)

struct Capture {
    int   lines;
    UINTN used;
    CHAR8 text[2048];
};

static VOID EmitLine(VOID *ctx, const CHAR8 *str)
{
    Capture *c = static_cast<Capture *>(ctx);
    if (c == nullptr || str == nullptr) {
        return;
    }
    ++c->lines;
    for (UINTN i = 0; str[i] != '\0' && (c->used + 1) < sizeof(c->text); ++i) {
        c->text[c->used++] = str[i];
    }
    if ((c->used + 1) < sizeof(c->text)) {
        c->text[c->used++] = '\n';
    }
    c->text[c->used] = '\0';
}

static BOOL Contains(const CHAR8 *hay, const CHAR8 *needle)
{
    for (UINTN i = 0; hay[i] != '\0'; ++i) {
        UINTN j = 0;
        while (needle[j] != '\0' && hay[i + j] != '\0') {
            CHAR8 a = hay[i + j];
            CHAR8 b = needle[j];
            if (a >= 'A' && a <= 'Z') { a = static_cast<CHAR8>(a - 'A' + 'a'); }
            if (b >= 'A' && b <= 'Z') { b = static_cast<CHAR8>(b - 'A' + 'a'); }
            if (a != b) { break; }
            ++j;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

int main(void)
{
    /* 1. init / update / snapshot round trip. */
    dagu_sensor_hub_init(DAGU_SENS_P0_DEFAULT);
    DaguSensorSnapshot snap;
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.activeMask == DAGU_SENS_P0_DEFAULT && snap.pollCount == 0);
    CHECK(snap.fuelErrors == 0 && snap.pmicErrors == 0);

    DaguHallSample hall = {};
    hall.valid = true; hall.lidClosed = true; hall.tabletMode = false;
    hall.overrideMode = 0; hall.rawLid = 0; hall.rawTablet = 1;

    DaguFuelSample fuel = {};
    fuel.valid = true; fuel.gaugesOnline = 1; fuel.rsocPct = 57;
    fuel.voltageMv = 4012; fuel.currentMa = -450; fuel.tempDeciC = 312; fuel.cycleCount = 33;

    DaguPmicSample pmic = {};
    pmic.valid = true; pmic.usbinPresent = true; pmic.isCharging = true;
    pmic.chgrStatus = 0x3; pmic.powerPath = 0x1; pmic.apsdResult = 0x2;
    /* Step 1 control mirror: a distinct value per field so the chg line can be pinned exactly. */
    pmic.ccMode = 3; pmic.iclCfgMa = 1500; pmic.iclMaxMa = 3000; pmic.iclNowMa = 1000;
    pmic.aiclMa = 500; pmic.fccCfgMa = 2000;
    pmic.usbinCmdIl = 0x01; pmic.usbinIclOvr = 0x00; pmic.usbinLoadCfg = 0x10;
    pmic.usbinIclOpt = 0x05; pmic.usbinAiclOpt = 0x0c; pmic.chgrJeitaCfg = 0x0f;
    pmic.ownerChgr = 0; pmic.ownerDcdc = 0; pmic.ownerUsbin = 0; pmic.ownerTypec = 7;

    dagu_sensor_hub_update_hall(&hall);
    dagu_sensor_hub_update_fuel(&fuel, true);
    dagu_sensor_hub_update_pmic(&pmic, true);
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.pollCount == 1 && snap.fuelErrors == 0 && snap.pmicErrors == 0);
    CHECK(snap.hall.valid && snap.hall.lidClosed && snap.hall.rawTablet == 1);
    CHECK(snap.fuel.valid && snap.fuel.rsocPct == 57 && snap.fuel.voltageMv == 4012 && snap.fuel.currentMa == -450);
    CHECK(snap.fuel.tempDeciC == 312 && snap.fuel.cycleCount == 33 && snap.pmic.valid && snap.pmic.isCharging);
    CHECK(snap.pmic.chgrStatus == 0x3 && snap.pmic.powerPath == 0x1);

    /* 2. ok=false bumps the error counter and keeps the last good sample. */
    DaguFuelSample badFuel = {};
    DaguPmicSample badPmic = {};
    dagu_sensor_hub_update_fuel(&badFuel, false);
    dagu_sensor_hub_update_pmic(&badPmic, false);
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.fuelErrors == 1 && snap.pmicErrors == 1);
    CHECK(snap.fuel.rsocPct == 57 && snap.fuel.voltageMv == 4012 && snap.fuel.currentMa == -450);
    CHECK(snap.pmic.chgrStatus == 0x3 && snap.pmic.isCharging && snap.pollCount == 1);
    dagu_sensor_hub_init(DAGU_SENS_MOTION); /* later init only ORs mask bits */
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.activeMask == (DAGU_SENS_P0_DEFAULT | DAGU_SENS_MOTION));
    CHECK(snap.pollCount == 1 && snap.fuel.valid && snap.fuelErrors == 1);

    /* 2b. M5 charging hook (package/Power/charging weak-imports this exact contract): the battery
     * temperature out of the current valid fuel snapshot, -1 whenever there is no reading. */
    INT32 tempDc = 0;
    CHECK(dagu_sensor_get_battery_temp_dc(&tempDc) == 0 && tempDc == 312);
    fuel.tempDeciC = -25; /* signed: -25 must not arrive as 65511 */
    dagu_sensor_hub_update_fuel(&fuel, true);
    CHECK(dagu_sensor_get_battery_temp_dc(&tempDc) == 0 && tempDc == -25);
    DaguFuelSample lostGauge = {};
    dagu_sensor_hub_update_fuel(&lostGauge, true); /* valid=false: "no gauge", not 0.0 C */
    CHECK(dagu_sensor_get_battery_temp_dc(&tempDc) == -1);
    CHECK(tempDc == -25); /* -1 is signalled by the return, the output is never half-written */
    CHECK(dagu_sensor_get_battery_temp_dc(nullptr) == -1);
    fuel.tempDeciC = 312; /* restore the good sample the console checks below expect */
    dagu_sensor_hub_update_fuel(&fuel, true);
    CHECK(dagu_sensor_get_battery_temp_dc(&tempDc) == 0 && tempDc == 312);

    /* 3. Console command handler: sensor.status emits exactly 5 lines (hub, hall, fuel, pmic, chg). */
    Capture st = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &st) != false);
    CHECK(st.lines == 5);
    CHECK(Contains(st.text, "hall") && Contains(st.text, "fuel") && Contains(st.text, "pmic"));
    CHECK(Contains(st.text, "ps"));
    /* The Step 1 line: 4 ownership EEs, the CC class string, the 50 mA/LSB limits and raw bytes. */
    CHECK(Contains(st.text, "chg  own=0/0/0/7 cc=3.0A icl=1500/3000/1000/500 mA fcc=2000 mA"));
    CHECK(Contains(st.text, "cmd=0x01 ovr=0x00 opt=0x05 aicl=0x0c jeita=0x0f"));

    /* 4. sensor.lid <open|close|auto> drives the (overridden) hall hook. */
    CHECK(dagu_sensors_handle_command("sensor.lid open", EmitLine, &st) != false);
    CHECK(gOverride == 1);
    CHECK(dagu_sensors_handle_command("sensor.lid close", EmitLine, &st) != false);
    CHECK(gOverride == 2);
    CHECK(dagu_sensors_handle_command("sensor.lid auto", EmitLine, &st) != false);
    CHECK(gOverride == 0);
    CHECK(dagu_sensors_handle_command("sensor.help", EmitLine, &st) != false);

    /* 5. Foreign / unknown / empty commands stay with the caller's dispatcher. */
    CHECK(dagu_sensors_handle_command("log.list", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command("hud.status", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command("sensor.bogus", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command("", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command(nullptr, EmitLine, &st) == false);

    std::printf("%s: %d failure(s)\n", gFailures == 0 ? "PASS" : "FAIL", gFailures);
    return gFailures == 0 ? 0 : 1;
}
