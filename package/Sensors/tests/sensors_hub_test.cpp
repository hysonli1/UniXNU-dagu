/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for the Sensors hub: builds the same DaguSensorHub.cpp the kernel links, via
 * -DDAGU_SENSORS_HOSTED -DDEBUGUTIL_HOSTED, and links the real HWMonitor registry
 * (package/Common/hwmonitor/core/HwMonRegistry.cpp, -DHW_MONITOR_HOST_TEST) so the four value
 * slots are exercised end to end: registration, the BASIC/DETAIL split, zero-delay hall
 * publication and the `sensor.status` text.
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

extern "C" VOID dagu_hall_set_override(UINT8 mode)
{
    gOverride = mode;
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

/* The HWMonitor nodes the hub must own (DaguSensorHub.h documents the four). */
static void CheckRegisteredNodes(void)
{
    /* Exactly the four slots: this binary links the registry only, so nothing else registered. */
    CHECK(hw_mon_node_count() == 4u);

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
    CHECK(hw_mon_node_count() == 4u);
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

    std::printf("%s: %d failure(s)\n", gFailures == 0 ? "PASS" : "FAIL", gFailures);
    return gFailures == 0 ? 0 : 1;
}
