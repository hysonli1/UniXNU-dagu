// Host unit test for Monitor Step 2 (DaguHud GOP scanout overlay).
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "DaguHud.h"

/* Stub dagu_monitor_sample for hosted link (force_draw test). */
static DaguMonitorSnapshot gMockSnap;
extern "C" void dagu_monitor_sample(DaguMonitorSnapshot *out)
{
    *out = gMockSnap;
}

static int gFails = 0;
#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++gFails;                                                              \
        }                                                                          \
    } while (0)

static VOID CaptureOut(VOID *ctx, const CHAR8 *str)
{
    auto *s = static_cast<std::string *>(ctx);
    s->append(str);
}

static DaguMonitorSnapshot MakeSnap(UINT64 upMs, UINT64 dispCopy, UINT64 dispUsTotal,
                                    UINT64 dispUsLast, UINT64 gpuBusy)
{
    DaguMonitorSnapshot s{};
    s.version = DAGU_MONITOR_SNAPSHOT_VERSION;
    s.size = sizeof(DaguMonitorSnapshot);
    s.uptime_ms = upMs;
    s.cpu_mhz[0] = 1517u;
    s.cpu_mhz[1] = 710u;
    s.cpu_mhz[2] = 845u;
    s.gpu_active = 1u;
    s.gpu_req_mhz = 670u;
    s.gpu_fences = 42u;
    s.gpu_busy_ticks = gpuBusy;
    s.disp_copy = dispCopy;
    s.disp_copy_us_last = dispUsLast;
    s.disp_copy_us_total = dispUsTotal;
    s.bl_val = 2047u;
    s.bl_max = 2047u;
    s.mem_free_pages = 89856ULL; /* 351 MiB at 4 KiB pages */
    s.mem_page_size = 4096u;
    return s;
}

int main()
{
    constexpr UINT32 kW = 1000u;
    constexpr UINT32 kH = 300u;
    constexpr UINT32 kStride = kW * 4u;
    constexpr UINT64 kLen = static_cast<UINT64>(kStride) * kH;
    constexpr UINT32 kSentinel = 0x11223344u;

    std::vector<UINT32> fb(kW * kH, kSentinel);
    volatile UINT8 *fbBytes = reinterpret_cast<volatile UINT8 *>(fb.data());

    /* 1. Disabled by default: 0 bytes modified. */
    dagu_hud_reset_metrics();
    dagu_hud_set_enabled(0u);
    DaguMonitorSnapshot s0 = MakeSnap(1000ULL, 100ULL, 2400000ULL, 24000ULL, 1000000ULL);
    dagu_hud_render_snapshot(&s0, fbBytes, kW, kH, kStride, kLen);
    UINT32 touched = 0u;
    for (UINT32 px : fb) {
        if (px != kSentinel) ++touched;
    }
    CHECK(touched == 0u, "disabled HUD must not touch framebuffer");

    /* 2. Enabled + two snapshots 500 ms apart -> FPS=32.0, copy=25.0ms, GPU=25%, FREE=351M, BL=100%. */
    dagu_hud_set_enabled(1u);
    dagu_hud_set_pos(DAGU_HUD_POS_TL);
    dagu_hud_render_snapshot(&s0, fbBytes, kW, kH, kStride, kLen);
    DaguMonitorSnapshot s1 = MakeSnap(1500ULL, 116ULL, 2800000ULL, 25000ULL, 3400000ULL);
    dagu_hud_render_snapshot(&s1, fbBytes, kW, kH, kStride, kLen);

    UINT32 fps10 = 0, cp10 = 0, gpuPct = 0, freeMb = 0, blPct = 0;
    dagu_hud_get_last_metrics(&fps10, &cp10, &gpuPct, &freeMb, &blPct);
    CHECK(fps10 == 320u, "expected FPS=32.0 (320)");
    CHECK(cp10 == 250u, "expected copy=25.0ms (250)");
    CHECK(gpuPct == 25u, "expected GPU busy=25%");
    CHECK(freeMb == 351u, "expected FREE=351M");
    CHECK(blPct == 100u, "expected BL=100%");

    /* 3. Verify all 4 anchors render strictly inside [ax..ax+780) x [ay..ay+76) with 0 leak outside. */
    constexpr UINT32 kHudW = 780u;
    constexpr UINT32 kHudH = 76u;
    const UINT32 expectX[4] = {28u, kW - kHudW - 28u, 28u, kW - kHudW - 28u};
    const UINT32 expectY[4] = {76u, 76u, kH - kHudH - 64u, kH - kHudH - 64u};
    for (UINT32 pos = 0u; pos < 4u; ++pos) {
        std::fill(fb.begin(), fb.end(), kSentinel);
        dagu_hud_set_pos(pos);
        dagu_hud_render_snapshot(&s1, fbBytes, kW, kH, kStride, kLen);
        UINT32 inside = 0u;
        UINT32 outside = 0u;
        for (UINT32 y = 0u; y < kH; ++y) {
            for (UINT32 x = 0u; x < kW; ++x) {
                const bool inBox = (x >= expectX[pos] && x < expectX[pos] + kHudW &&
                                    y >= expectY[pos] && y < expectY[pos] + kHudH);
                const bool changed = (fb[y * kW + x] != kSentinel);
                if (inBox && changed) ++inside;
                if (!inBox && changed) ++outside;
            }
        }
        CHECK(inside == kHudW * kHudH, "every pixel inside HUD box must be rendered");
        CHECK(outside == 0u, "zero pixels outside HUD box may be modified");
    }

    /* 4. Tiny / malformed framebuffers must never crash or write out of bounds. */
    std::vector<UINT32> tiny(64, kSentinel);
    dagu_hud_render_snapshot(&s1, nullptr, kW, kH, kStride, kLen);
    dagu_hud_render_snapshot(&s1, reinterpret_cast<volatile UINT8 *>(tiny.data()), 100u, 40u, 400u, 256ULL);
    dagu_hud_render_snapshot(&s1, reinterpret_cast<volatile UINT8 *>(tiny.data()), kW, kH, kStride, 16ULL);
    for (UINT32 px : tiny) {
        CHECK(px == kSentinel, "malformed framebuffer must remain untouched");
    }

    /* 5. Console commands: hud.on / hud.off / hud.pos / hud.status / hud.help / non-hud passthrough. */
    std::fill(fb.begin(), fb.end(), kSentinel);
    gMockSnap = s1;
    dagu_hud_register_fb(fbBytes, kW, kH, kStride, kLen);
    dagu_hud_set_enabled(0u);

    std::string out;
    CHECK(!dagu_hud_handle_command("ping", CaptureOut, &out), "non-hud command must return false");
    CHECK(!dagu_hud_handle_command("log.status", CaptureOut, &out), "log.status must return false");
    CHECK(out.empty(), "non-hud commands must produce no output");

    CHECK(dagu_hud_handle_command("hud.on", CaptureOut, &out), "hud.on must be handled");
    CHECK(dagu_hud_is_enabled() == 1u, "hud.on enables HUD");
    CHECK(out.find("enabled=1") != std::string::npos, "hud.on prints enabled=1");
    CHECK(fb[expectY[dagu_hud_get_pos()] * kW + expectX[dagu_hud_get_pos()]] != kSentinel,
          "hud.on triggers immediate force draw");

    out.clear();
    CHECK(dagu_hud_handle_command("hud.pos tr", CaptureOut, &out), "hud.pos tr handled");
    CHECK(dagu_hud_get_pos() == DAGU_HUD_POS_TR, "pos updated to TR");

    out.clear();
    CHECK(dagu_hud_handle_command("hud.status", CaptureOut, &out), "hud.status handled");
    CHECK(out.find("pos=tr") != std::string::npos && out.find("free=351M") != std::string::npos,
          "hud.status reports position and metrics");

    out.clear();
    CHECK(dagu_hud_handle_command("hud.help", CaptureOut, &out), "hud.help handled");
    CHECK(out.find("hud.pos") != std::string::npos, "hud.help lists hud.pos");

    out.clear();
    CHECK(dagu_hud_handle_command("hud.off", CaptureOut, &out), "hud.off handled");
    CHECK(dagu_hud_is_enabled() == 0u, "hud.off disables HUD");

    if (gFails != 0) {
        std::fprintf(stderr, "DaguHud host tests: %d FAILED\n", gFails);
        return 1;
    }
    std::printf("DaguHud host tests: PASS\n");
    return 0;
}
