/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for the Sensors hub: builds the same DaguSensorHub.cpp the kernel links, via
 * -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED, and links the real HWMonitor registry
 * (package/Common/hwmonitor/core/HwMonRegistry.cpp, -DHW_MONITOR_HOST_TEST) so the nine value
 * slots are exercised end to end: registration, the BASIC/DETAIL split, zero-delay hall
 * publication, the S1-A AUTO/HW/SIM/OFF arbitration (`DaguSimEnv.h`) and the
 * `sensor.status` text.
 *
 * The one optional hook this test needs (`sensor.lid`) gets a strong definition here; the motion
 * hooks are deliberately left undefined, so this binary also covers the "driver not linked in"
 * branch -- no motion row in `sensor.status`, no motion nodes published. sensors_motion_test.cpp
 * is the opposite case. */
#include "DaguSensorHub.h"
#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonRegistry.h"
#include <cstdio>

static UINT8 gOverride = 0xff;
static int   gFailures = 0;
static int   gChecks = 0;

extern "C" VOID dagu_hall_set_override(UINT8 mode)
{
    gOverride = mode;
}

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++gChecks;                                                        \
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

/* The HWMonitor nodes the hub must own (DaguSensorHub.h documents the twelve). */
static void CheckRegisteredNodes(void)
{
    /* Exactly the twelve slots: this binary links the registry only, so nothing else registered. */
    CHECK(hw_mon_node_count() == 12u);

    /* Both motion nodes are DETAIL and the group default is BASIC-only: a default dump has no
     * motion row at all, which is what keeps a 25 Hz counter out of every `hwmon.read`. */
    CHECK(hw_mon_get_mask("sensor") == HW_MON_LVL_BASIC);
    CHAR8 listing[512];
    const UINTN listed = hw_mon_list("sensor.motion", listing, sizeof(listing));
    CHECK(listed > 0u);
    CHECK(Contains(listing, "sensor.motion.orient"));
    CHECK(Contains(listing, "sensor.motion.reports"));

    CHAR8 dump[256];
    CHECK(hw_mon_read("sensor.motion", dump, sizeof(dump)) == 0u);

    /* The five S1-A channel slots, the S3-3 accel/gyro vector pair and the SLPI rear ALS exist from
     * init, all DETAIL so they add nothing to a default dump. Their values only appear once a
     * sample with an effective source lands (steps 12 and 18). */
    static const CHAR8 *const kChannelNodes[] = {
        "sensor.als.lux", "sensor.mag.vec", "sensor.temp.soc", "sensor.prox.near",
        "sensor.baro.pa", "sensor.accel.vec", "sensor.gyro.vec", "sensor.als.rear_lux",
    };
    for (UINTN i = 0; i < (sizeof(kChannelNodes) / sizeof(kChannelNodes[0])); ++i) {
        CHAR8 listed2[128];
        CHECK(hw_mon_list(kChannelNodes[i], listed2, sizeof(listed2)) > 0u);
        CHECK(Contains(listed2, kChannelNodes[i]));
    }
    CHECK(hw_mon_read("sensor.als", dump, sizeof(dump)) == 0u);
    CHECK(hw_mon_read("sensor.temp", dump, sizeof(dump)) == 0u);
}

int main(void)
{
    hw_mon_registry_reset();

    /* 1. init / snapshot round trip; a second init only ORs mask bits and keeps the handles. */
    dagu_sensor_hub_init(DAGU_SENS_DEFAULT);
    DaguSensorSnapshot snap;
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.activeMask == DAGU_SENS_DEFAULT && snap.pollCount == 0);
    CheckRegisteredNodes();

    /* 2. Nothing has been sampled yet: the nodes exist but carry no trusted value, so a read
     * answers "no data" instead of inventing 0. */
    UINT64 value = 0xdeadbeefull;
    CHECK(hw_mon_read_u64("sensor.hall.lid", &value) == false && value == 0xdeadbeefull);
    CHECK(hw_mon_read_u64("sensor.hall.tablet", &value) == false);

    /* 3. First sample publishes the boot state immediately (BASIC nodes are always on). */
    DaguHallSample hall = {};
    hall.valid = true;
    hall.lidClosed = true;
    hall.tabletMode = false;
    hall.overrideMode = 0;
    hall.rawLid = 0;
    hall.rawTablet = 1;
    dagu_sensor_hub_update_hall(&hall);
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.pollCount == 1 && snap.hall.valid && snap.hall.lidClosed);
    CHECK(hw_mon_read_u64("sensor.hall.lid", &value) == true && value == 1u);
    CHECK(hw_mon_read_u64("sensor.hall.tablet", &value) == true && value == 0u);

    /* 4. A settled transition is visible in HWMonitor at once -- no extra poll, no status call. */
    hall.lidClosed = false;
    dagu_sensor_hub_update_hall(&hall);
    CHECK(hw_mon_read_u64("sensor.hall.lid", &value) == true && value == 0u);
    hall.tabletMode = true;
    dagu_sensor_hub_update_hall(&hall);
    CHECK(hw_mon_read_u64("sensor.hall.tablet", &value) == true && value == 1u);
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.pollCount == 3 && !snap.hall.lidClosed && snap.hall.tabletMode);
    CHECK(snap.hall.rawLid == 0 && snap.hall.rawTablet == 1);

    /* 5. Null sample dropped, not published. */
    dagu_sensor_hub_update_hall(nullptr);
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.pollCount == 3);

    /* 6. Motion is DETAIL-gated: publish is a no-op until the group mask opens the level. */
    DaguMotionStatus motion = {};
    motion.enabled = true;
    motion.orient = DAGU_ORIENT_LANDSCAPE_LEFT;
    motion.reports = 42u;
    dagu_sensor_hub_update_motion(&motion);
    CHECK(hw_mon_read_u64("sensor.motion.reports", &value) == false);
    CHAR8 motionDump[256];
    CHECK(hw_mon_read("sensor.motion", motionDump, sizeof(motionDump)) == 0u);

    CHECK(hw_mon_set_mask("sensor", HW_MON_LVL_BASIC | HW_MON_LVL_DETAIL) == true);
    dagu_sensor_hub_update_motion(&motion);
    CHECK(hw_mon_read_u64("sensor.motion.reports", &value) == true && value == 42u);
    CHAR8 orientDump[256];
    CHECK(hw_mon_read("sensor.motion.orient", orientDump, sizeof(orientDump)) > 0u);
    CHECK(Contains(orientDump, "ll"));

    /* A later state lands in the same node (the handle, not a path lookup, moves the value). */
    motion.reports = 43u;
    motion.orient = DAGU_ORIENT_UPSIDE_DOWN;
    dagu_sensor_hub_update_motion(&motion);
    CHECK(hw_mon_read_u64("sensor.motion.reports", &value) == true && value == 43u);
    CHECK(hw_mon_read("sensor.motion.orient", orientDump, sizeof(orientDump)) > 0u);
    CHECK(Contains(orientDump, "ud"));

    /* 7. Later init calls are additive and must not re-register (that would invalidate the
     * handles the collectors publish through). */
    dagu_sensor_hub_init(DAGU_SENS_MOTION);
    dagu_sensor_hub_snapshot(&snap);
    CHECK(snap.activeMask == DAGU_SENS_DEFAULT);
    CHECK(hw_mon_node_count() == 12u);
    hall.lidClosed = true;
    dagu_sensor_hub_update_hall(&hall);
    CHECK(hw_mon_read_u64("sensor.hall.lid", &value) == true && value == 1u);

    /* 8. Console command handler: sensor.status = hub + hall + the battery pointer line, and no
     * motion line while the driver is not linked in. */
    Capture st = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &st) != false);
    CHECK(st.lines == 3);
    CHECK(Contains(st.text, "hub mask=0x9"));
    CHECK(Contains(st.text, "hall v="));
    CHECK(Contains(st.text, "battery.status"));
    CHECK(!Contains(st.text, "motion on="));
    CHECK(!Contains(st.text, "fuel v="));
    CHECK(!Contains(st.text, "pmic v="));
    CHECK(!Contains(st.text, "chg  own="));

    /* 9. sensor.lid <open|close|auto> drives the (overridden) hall hook. */
    CHECK(dagu_sensors_handle_command("sensor.lid open", EmitLine, &st) != false);
    CHECK(gOverride == 1);
    CHECK(dagu_sensors_handle_command("sensor.lid close", EmitLine, &st) != false);
    CHECK(gOverride == 2);
    CHECK(dagu_sensors_handle_command("sensor.lid auto", EmitLine, &st) != false);
    CHECK(gOverride == 0);
    CHECK(dagu_sensors_handle_command("sensor.lid sideway", EmitLine, &st) != false);
    CHECK(Contains(st.text, "invalid lid state"));
    CHECK(dagu_sensors_handle_command("sensor.help", EmitLine, &st) != false);
    CHECK(Contains(st.text, "battery.status"));

    /* 10. Foreign / unknown / empty commands stay with the caller's dispatcher. */
    CHECK(dagu_sensors_handle_command("log.list", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command("hud.status", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command("sensor.bogus", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command("", EmitLine, &st) == false);
    CHECK(dagu_sensors_handle_command(nullptr, EmitLine, &st) == false);

    /* 11. S1-A: five arbitrated channels, seeded from DaguSimEnv.h. With no physical collector
     * the default AUTO resolves to the simulated slot -- a boot with no SLPI/TSENS driver must
     * report the bench value, not "no data". */
    DaguAlsSample als = {};
    DaguSensorActiveSource src = DAGU_ACTIVE_NONE;
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == true);
    CHECK(src == DAGU_ACTIVE_SIM && als.valid && als.lux == 300u && als.cctKelvin == 6500u);

    DaguSensorSnapshot snap2 = {};
    dagu_sensor_hub_snapshot(&snap2);
    CHECK(snap2.als.mode == DAGU_SRC_AUTO && snap2.als.active == DAGU_ACTIVE_SIM);
    CHECK(!snap2.als.hw.valid && snap2.als.sim.valid);

    DaguCompassSample mag = {};
    CHECK(dagu_sensor_hub_get_effective_compass(&mag, &src) == true);
    CHECK(src == DAGU_ACTIVE_SIM && mag.xMilliUT == 0 && mag.yMilliUT == 25000 &&
          mag.zMilliUT == -40000);
    DaguTempSample temp = {};
    CHECK(dagu_sensor_hub_get_effective_temp(&temp, &src) == true);
    CHECK(src == DAGU_ACTIVE_SIM && temp.milliC == 32000);
    DaguProxSample prox = {};
    CHECK(dagu_sensor_hub_get_effective_prox(&prox, &src) == true);
    CHECK(src == DAGU_ACTIVE_SIM && !prox.near && prox.distMm == 50);
    DaguBaroSample baro = {};
    CHECK(dagu_sensor_hub_get_effective_baro(&baro, &src) == true);
    CHECK(src == DAGU_ACTIVE_SIM && baro.pascal == 101325u && baro.tempMilliC == 32000);

    /* 12. A physical sample wins AUTO immediately, and the DETAIL node carries the effective
     * value; the hub owns `seq` (the seeded sim slot starts at 1, so the first hw sample is 1
     * as well -- each slot counts its own updates). */
    DaguAlsSample alsHw = {};
    alsHw.valid = true;
    alsHw.lux = 777u;
    alsHw.cctKelvin = 4000u;
    dagu_sensor_hub_update_als_hw(&alsHw);
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == true);
    CHECK(src == DAGU_ACTIVE_HW && als.lux == 777u && als.seq == 1u);
    CHECK(hw_mon_read_u64("sensor.als.lux", &value) == true && value == 777u);

    DaguCompassSample magHw = {};
    magHw.valid = true;
    magHw.xMilliUT = 1000;
    magHw.yMilliUT = -2000;
    magHw.zMilliUT = 3000;
    dagu_sensor_hub_update_compass_hw(&magHw);
    CHAR8 vecDump[256];
    CHECK(hw_mon_read("sensor.mag.vec", vecDump, sizeof(vecDump)) > 0u);
    CHECK(Contains(vecDump, "1000,-2000,3000"));

    DaguTempSample tempHw = {};
    tempHw.valid = true;
    tempHw.milliC = -12345;
    dagu_sensor_hub_update_temp_hw(&tempHw);
    INT64 ivalue = 0;
    CHECK(hw_mon_read_i64("sensor.temp.soc", &ivalue) == true && ivalue == -12345);

    DaguProxSample proxHw = {};
    proxHw.valid = true;
    proxHw.near = true;
    proxHw.distMm = 12u;
    dagu_sensor_hub_update_prox_hw(&proxHw);
    CHECK(hw_mon_read_u64("sensor.prox.near", &value) == true && value == 1u);

    DaguBaroSample baroHw = {};
    baroHw.valid = true;
    baroHw.pascal = 99000u;
    baroHw.tempMilliC = 25000;
    dagu_sensor_hub_update_baro_hw(&baroHw);
    CHECK(hw_mon_read_u64("sensor.baro.pa", &value) == true && value == 99000u);

    /* 13. HW-only mode with no physical sample means "no output" -- never a silent sim
     * fallback -- and OFF is the same answer for a different reason. `*out` is zeroed so a
     * caller cannot mistake a stale local for a fresh reading. */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_HW);
    alsHw.valid = false;
    dagu_sensor_hub_update_als_hw(&alsHw);
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == false);
    CHECK(src == DAGU_ACTIVE_NONE && !als.valid && als.lux == 0u);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_OFF);
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == false);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_ALS, DAGU_SRC_AUTO);
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == true && src == DAGU_ACTIVE_SIM);
    CHECK(als.lux == 300u);

    /* Null arguments are ignored, not crashed on (a collector losing its bus passes null). */
    CHECK(dagu_sensor_hub_get_effective_als(nullptr, &src) == false);
    dagu_sensor_hub_update_als_hw(nullptr);
    dagu_sensor_hub_update_baro_sim(nullptr);

    /* 14. Console injection writes the sim slot, forces SIM and echoes the clamped value. */
    Capture inj = {};
    CHECK(dagu_sensors_handle_command("sensor.als 10 2700", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == true);
    CHECK(src == DAGU_ACTIVE_SIM && als.lux == 10u && als.cctKelvin == 2700u);
    CHECK(Contains(inj.text, "als lux=10 cct=2700"));

    CHECK(dagu_sensors_handle_command("sensor.als 999999", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_als(&als, &src) == true && als.lux == 100000u);

    CHECK(dagu_sensors_handle_command("sensor.mag 50 -20 30", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_compass(&mag, &src) == true);
    CHECK(mag.xMilliUT == 50000 && mag.yMilliUT == -20000 && mag.zMilliUT == 30000);

    CHECK(dagu_sensors_handle_command("sensor.temp 999999", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_temp(&temp, &src) == true && temp.milliC == 125000);
    CHECK(dagu_sensors_handle_command("sensor.temp -999999", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_temp(&temp, &src) == true && temp.milliC == -40000);

    CHECK(dagu_sensors_handle_command("sensor.prox 1 9999", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_prox(&prox, &src) == true);
    CHECK(prox.near && prox.distMm == 1000u);

    CHECK(dagu_sensors_handle_command("sensor.baro 1000", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_baro(&baro, &src) == true && baro.pascal == 30000u);
    CHECK(dagu_sensors_handle_command("sensor.baro 200000", EmitLine, &inj) != false);
    CHECK(dagu_sensor_hub_get_effective_baro(&baro, &src) == true && baro.pascal == 120000u);

    /* `sensor.src` drives the mode; a channel name it does not know is a usage error, not a
     * silently ignored command. */
    CHECK(dagu_sensors_handle_command("sensor.src temp hw", EmitLine, &inj) != false);
    dagu_sensor_hub_snapshot(&snap2);
    CHECK(snap2.temp.mode == DAGU_SRC_HW);
    /* HW mode serves the physical sample -- the sim injection from step 14 is ignored even
     * though it is newer, because the operator asked for the hardware. */
    CHECK(dagu_sensor_hub_get_effective_temp(&temp, &src) == true);
    CHECK(src == DAGU_ACTIVE_HW && temp.milliC == -12345);
    CHECK(dagu_sensors_handle_command("sensor.src temp auto", EmitLine, &inj) != false);

    Capture bad = {};
    CHECK(dagu_sensors_handle_command("sensor.src bogus auto", EmitLine, &bad) != false);
    CHECK(Contains(bad.text, "usage: sensor.src"));
    CHECK(dagu_sensors_handle_command("sensor.temp oops", EmitLine, &bad) != false);
    CHECK(Contains(bad.text, "usage: sensor.temp"));
    CHECK(dagu_sensors_handle_command("sensor.mag 1 2", EmitLine, &bad) != false);
    CHECK(Contains(bad.text, "usage: sensor.mag"));
    CHECK(dagu_sensors_handle_command("sensor.help", EmitLine, &bad) != false);
    CHECK(Contains(bad.text, "sensor.src <als|mag|temp|prox|baro|motion>"));
    CHECK(Contains(bad.text, "sensor.baro <pa>"));

    /* 15. Plain `sensor.status` lists a channel once it has reported: steps 12-14 touched all
     * five, so the five channel lines are there even though the boot mask is still
     * hall+motion. The untouched case (the exact pre-S1-A three lines) is step 8 above, before
     * any channel sample; `sensor.status all` is the bench form and agrees here. */
    Capture base = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &base) != false);
    CHECK(base.lines == 8);
    CHECK(Contains(base.text, "als v="));
    CHECK(Contains(base.text, "hub mask=0x9"));
    /* Exact line shapes, so the console text is pinned: value, mode and resolved source must
     * agree with the S1-A calls above -- including the clamped lux and the AUTO channel that
     * is being served by a physical temp sample. */
    CHECK(Contains(base.text, "als v=1 src=sim act=sim lux=100000 cct=2700"));
    CHECK(Contains(base.text, "mag v=1 src=sim act=sim x=50000 y=-20000 z=30000"));
    CHECK(Contains(base.text, "temp v=1 src=auto act=hw mC=-12345"));
    CHECK(Contains(base.text, "prox v=1 src=sim act=sim near=1 dist=1000mm"));
    CHECK(Contains(base.text, "baro v=1 src=sim act=sim pa=120000 t=32000mC"));

    Capture everything = {};
    CHECK(dagu_sensors_handle_command("sensor.status all", EmitLine, &everything) != false);
    CHECK(everything.lines == 8);
    CHECK(Contains(everything.text, "als v="));
    CHECK(Contains(everything.text, "act=sim"));
    CHECK(Contains(everything.text, "mag v="));
    CHECK(Contains(everything.text, "temp v="));
    CHECK(Contains(everything.text, "prox v="));
    CHECK(Contains(everything.text, "baro v="));

    /* 16. Enabling the five mask bits is what makes plain `sensor.status` list them, and the
     * earlier init did not re-register anything (the handles still publish). */
    dagu_sensor_hub_init(DAGU_SENS_ALS | DAGU_SENS_COMPASS | DAGU_SENS_TEMP | DAGU_SENS_PROX |
                         DAGU_SENS_BARO);
    dagu_sensor_hub_snapshot(&snap2);
    CHECK(snap2.activeMask == (DAGU_SENS_DEFAULT | DAGU_SENS_ALS | DAGU_SENS_COMPASS |
                               DAGU_SENS_TEMP | DAGU_SENS_PROX | DAGU_SENS_BARO));
    CHECK(hw_mon_node_count() == 12u);

    Capture masked = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &masked) != false);
    CHECK(masked.lines == 8);
    CHECK(Contains(masked.text, "hub mask=0x1f9"));
    CHECK(Contains(masked.text, "als v="));
    CHECK(Contains(masked.text, "baro v="));

    /* 17. S3-2 Wave 1B: the hardware motion channel. AUTO is the default and the synthetic side
     * is always available (it is the HID driver's orient table, not a sample slot), so before a
     * collector publishes the answer is "SIM, no sample" -- which is why the sink keeps using its
     * synthetic vector and why a committed `dagu-sensors=15` boot is unaffected. */
    DaguMotionHwSample mhw = {};
    DaguSensorActiveSource msrc = DAGU_ACTIVE_NONE;
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == false);
    CHECK(msrc == DAGU_ACTIVE_SIM && !mhw.valid && mhw.seq == 0u);
    dagu_sensor_hub_snapshot(&snap2);
    CHECK(snap2.motionHw.mode == DAGU_SRC_AUTO && snap2.motionHw.active == DAGU_ACTIVE_SIM);
    CHECK(!snap2.motionHw.hw.valid);

    /* The default status text is unchanged: no motion-source line while hw is invalid and the mode
     * is AUTO. That is the exact text the pre-S3-2 hub printed. */
    Capture defstat = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &defstat) != false);
    CHECK(!Contains(defstat.text, "motion src="));

    /* HW forced with no physical sample means "no output", never a silent synthetic fallback. */
    CHECK(dagu_sensors_handle_command("sensor.src motion hw", EmitLine, &defstat) != false);
    CHECK(Contains(defstat.text, "src motion=hw"));
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == false);
    CHECK(msrc == DAGU_ACTIVE_NONE && !mhw.valid);

    /* A physical sample then wins forced HW: the hub stamps the slot's own `seq` and copies every
     * field, including `hasGyro` and the milli-rad/s rate. */
    DaguMotionHwSample sample = {};
    sample.valid = true;
    sample.hasGyro = true;
    sample.accelX = 120;
    sample.accelY = -980;
    sample.accelZ = 40;
    sample.gyroX = 11;
    sample.gyroY = -22;
    sample.gyroZ = 33;
    dagu_sensor_hub_update_motion_hw(&sample);
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == true);
    CHECK(msrc == DAGU_ACTIVE_HW && mhw.seq == 1u && mhw.valid && mhw.hasGyro);
    CHECK(mhw.accelX == 120 && mhw.accelY == -980 && mhw.accelZ == 40);
    CHECK(mhw.gyroX == 11 && mhw.gyroY == -22 && mhw.gyroZ == 33);

    /* The one status line appears only now, and it agrees with the getter: mode, resolved source,
     * whether a sample is being served, and the gyro triple. */
    Capture mstat = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &mstat) != false);
    CHECK(Contains(mstat.text, "motion src=hw act=hw hw=1 gyro=(11,-22,33)"));

    /* AUTO picks the physical sample, SIM forces the synthetic side (no sample to hand back) and
     * OFF answers nothing -- the three non-default modes, each with its own resolved source. */
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_MOTION, DAGU_SRC_AUTO);
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == true && msrc == DAGU_ACTIVE_HW);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_MOTION, DAGU_SRC_SIM);
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == false && msrc == DAGU_ACTIVE_SIM);
    CHECK(!mhw.valid && mhw.accelX == 0);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_MOTION, DAGU_SRC_OFF);
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == false && msrc == DAGU_ACTIVE_NONE);

    /* Non-default mode is worth a status line even with no sample -- `hw=0` and `gyro=none` is the
     * honest answer, and the sink will send no axis report at all in this state. */
    Capture offstat = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &offstat) != false);
    CHECK(Contains(offstat.text, "motion src=off act=none hw=0 gyro=none"));

    /* Null arguments and a sample with no gyro half: both are handled, and a second sample keeps
     * the slot's own counter moving (the hub, not the collector, owns `seq`). */
    CHECK(dagu_sensor_hub_get_effective_motion_hw(nullptr, &msrc) == false);
    CHECK(msrc == DAGU_ACTIVE_NONE);
    dagu_sensor_hub_update_motion_hw(nullptr);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_MOTION, DAGU_SRC_AUTO);
    sample.hasGyro = false;
    dagu_sensor_hub_update_motion_hw(&sample);
    CHECK(dagu_sensor_hub_get_effective_motion_hw(&mhw, &msrc) == true);
    CHECK(msrc == DAGU_ACTIVE_HW && mhw.seq == 2u && !mhw.hasGyro);
    Capture autorev = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &autorev) != false);
    CHECK(Contains(autorev.text, "motion src=auto act=hw hw=1 gyro=none"));

    /* 18. S3-3: the accel/gyro vector pair and the rear (BU27030) ALS.
     *
     * First the default-boot rule: with the group back at BASIC the three new nodes must publish
     * nothing at all, even though the samples below are perfectly valid. That is the "0 overhead
     * in BASIC mode" half of the contract -- the publish sites are gated on the handle mask, not
     * on the sample. */
    CHECK(hw_mon_set_mask("sensor", HW_MON_LVL_BASIC) == true);

    /* The pre-S3-3 `als` line: no rear sample has ever landed, so the suffix must be absent and
     * the text is exactly the eight-line pre-S3-3 output. */
    Capture prear = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &prear) != false);
    CHECK(!Contains(prear.text, "rear="));

    DaguMotionHwSample mvec = {};
    mvec.valid = true;
    mvec.hasGyro = true;
    mvec.accelX = 75;
    mvec.accelY = 49;
    mvec.accelZ = -1001;
    mvec.gyroX = -2;
    mvec.gyroY = -12;
    mvec.gyroZ = 1;
    dagu_sensor_hub_update_motion_hw(&mvec);
    CHAR8 mvecDump[128];
    CHECK(hw_mon_read("sensor.accel.vec", mvecDump, sizeof(mvecDump)) == 0u);
    CHECK(hw_mon_read("sensor.gyro.vec", mvecDump, sizeof(mvecDump)) == 0u);

    DaguAlsSample rear = {};
    rear.valid = true;
    rear.lux = 4321u;
    dagu_sensor_hub_update_rear_als_hw(&rear);
    CHECK(hw_mon_read_u64("sensor.als.rear_lux", &value) == false);

    /* Then the DETAIL half: the same two sample paths, now with the level open, publish the
     * integer triples and the whole-lux value. */
    CHECK(hw_mon_set_mask("sensor", HW_MON_LVL_BASIC | HW_MON_LVL_DETAIL) == true);
    dagu_sensor_hub_update_motion_hw(&mvec);
    CHECK(hw_mon_read("sensor.accel.vec", mvecDump, sizeof(mvecDump)) > 0u);
    CHECK(Contains(mvecDump, "75,49,-1001"));
    CHECK(hw_mon_read("sensor.gyro.vec", mvecDump, sizeof(mvecDump)) > 0u);
    CHECK(Contains(mvecDump, "-2,-12,1"));
    dagu_sensor_hub_update_rear_als_hw(&rear);
    CHECK(hw_mon_read_u64("sensor.als.rear_lux", &value) == true && value == 4321u);

    /* The rear sample is in the snapshot with a hub-stamped `seq` (the collector's own 0 is
     * never what a reader sees), and `sensor.status` appends it to the als line. */
    dagu_sensor_hub_snapshot(&snap2);
    CHECK(snap2.rearAls.hw.valid && snap2.rearAls.hw.lux == 4321u && snap2.rearAls.hw.seq == 2u);
    CHECK(snap2.rearAls.active == DAGU_ACTIVE_HW);
    Capture rearstat = {};
    CHECK(dagu_sensors_handle_command("sensor.status", EmitLine, &rearstat) != false);
    CHECK(Contains(rearstat.text, " rear=4321"));

    /* A sample with no rate half must refresh the accel triple and leave the gyro one alone:
     * `hasGyro == false` means "this report carried no rate", and republishing the previous
     * rate would invent a measurement. */
    mvec.hasGyro = false;
    mvec.accelX = -1;
    mvec.accelY = 2;
    mvec.accelZ = 3;
    dagu_sensor_hub_update_motion_hw(&mvec);
    CHECK(hw_mon_read("sensor.accel.vec", mvecDump, sizeof(mvecDump)) > 0u);
    CHECK(Contains(mvecDump, "-1,2,3"));
    CHECK(hw_mon_read("sensor.gyro.vec", mvecDump, sizeof(mvecDump)) > 0u);
    CHECK(Contains(mvecDump, "-2,-12,1"));

    /* Null doors are ignored (a collector that loses its link must not publish anything), and a
     * rear sample that is not `valid` publishes nothing rather than a fabricated 0 lux. */
    dagu_sensor_hub_update_rear_als_hw(nullptr);
    DaguAlsSample rearDead = {};
    rearDead.valid = false;
    rearDead.lux = 0u;
    dagu_sensor_hub_update_rear_als_hw(&rearDead);
    CHECK(hw_mon_read_u64("sensor.als.rear_lux", &value) == true && value == 4321u);
    dagu_sensor_hub_snapshot(&snap2);
    CHECK(!snap2.rearAls.hw.valid && snap2.rearAls.hw.lux == 0u && snap2.rearAls.hw.seq == 3u);
    CHECK(snap2.rearAls.active == DAGU_ACTIVE_NONE);

    /* Rear ALS channel arbitration: AUTO/HW resolve to HW when valid, OFF suppresses output. */
    rear.valid = true;
    rear.lux = 1234u;
    dagu_sensor_hub_update_rear_als_hw(&rear);
    DaguAlsSample effRear = {};
    DaguSensorActiveSource rearSrc = DAGU_ACTIVE_NONE;
    CHECK(dagu_sensor_hub_get_effective_rear_als(&effRear, &rearSrc) &&
          rearSrc == DAGU_ACTIVE_HW && effRear.lux == 1234u);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_REAR_ALS, DAGU_SRC_OFF);
    CHECK(!dagu_sensor_hub_get_effective_rear_als(&effRear, &rearSrc) &&
          rearSrc == DAGU_ACTIVE_NONE);
    dagu_sensor_hub_set_source(DAGU_SENSOR_KIND_REAR_ALS, DAGU_SRC_AUTO);
    CHECK(dagu_sensor_hub_get_effective_rear_als(&effRear, &rearSrc) &&
          rearSrc == DAGU_ACTIVE_HW && effRear.lux == 1234u);

    std::printf("%s: %d check(s), %d failure(s)\n", gFailures == 0 ? "PASS" : "FAIL", gChecks,
                gFailures);
    return gFailures == 0 ? 0 : 1;
}
