/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Monitor HUD 实现（见 DaguHud.h）。 */
#include "DaguHud.h"

#include "monitor/DaguMonitor.h"
#include "monitor/core/DaguMonText.h"

#if defined(DAGU_MONITOR_HOST_TEST)
#include <cstdio>
#else
#include "DebugUtil/DebugUtil.h"
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern "C" int snprintf(char *str, UINTN size, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
#endif

namespace {

static constexpr UINT32 kHudScale = 3u;
static constexpr UINT32 kGlyphW = 5u;
static constexpr UINT32 kGlyphH = 7u;
static constexpr UINT32 kCharH = kGlyphH * kHudScale;        /* 21 px */
static constexpr UINT32 kCharPitch = (kGlyphW + 1u) * kHudScale; /* 18 px */
static constexpr UINT32 kLineGap = 10u;
static constexpr UINT32 kPadX = 12u;
static constexpr UINT32 kPadY = 12u;
static constexpr UINT32 kBorderPx = 2u;
static constexpr UINT32 kMaxCols = 42u;
static constexpr UINT32 kHudW = kPadX * 2u + kMaxCols * kCharPitch;  /* 780 px */
static constexpr UINT32 kHudH = kPadY * 2u + kCharH * 2u + kLineGap; /* 76 px  */
static constexpr UINT32 kMarginX = 28u;
static constexpr UINT32 kMarginTop = 76u;
static constexpr UINT32 kMarginBottom = 64u;
static constexpr UINT64 kSampleMs = 500ULL;
static constexpr UINT64 kGpuXoHz = 19200000ULL; /* GMU 忙计数用的 XO 时钟 */

/* BGRA8888 little-endian (UINT32 = 0xAARRGGBB) */
static constexpr UINT32 kColBg = 0xFF141820u;
static constexpr UINT32 kColBorder = 0xFF38BDF8u;
static constexpr UINT32 kColTextHi = 0xFFF1F5F9u;
static constexpr UINT32 kColTextSub = 0xFFCBD5E1u;
static constexpr UINT32 kColFpsGood = 0xFF4ADE80u;
static constexpr UINT32 kColFpsWarn = 0xFFFBBF24u;
static constexpr UINT32 kColFpsBad = 0xFFF87171u;

/* 5x7 大写 ASCII 位图（0x20..0x5F），bit4..0 = 左..右。 */
static const UINT8 kFont5x7[64][7] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00},
    {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04}, {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13},
    {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D}, {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00}, {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08}, {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}, {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x08},
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}, {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E}, {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11},
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
    {0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01}, {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
    {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
};

/* 全零 POD（.bss）：0 静态构造器。 */
UINT32 gHudEnabled;
UINT32 gHudPos;
UINT32 gHudDirty;
UINT32 gHudInited;
UINT32 gHudCacheReady;

volatile UINT8 *gFbBase;
UINT32 gFbWidth;
UINT32 gFbHeight;
UINT32 gFbStride;
UINT64 gFbLen;

UINT32 gHasBaseline;
UINT64 gPrevUptimeMs;
UINT64 gPrevVsync;
UINT64 gPrevGpuBusyTicks;
UINT64 gLastRenderMs;

UINT32 gLastFps10;
UINT32 gLastCopyMs10;
UINT32 gLastGpuBusyPct;
UINT32 gLastFreeMb;
UINT32 gLastBlPct;
/* 1 = 本帧有真实读数。DETAIL/DEBUG 节点被掩码关闭时保持 0，界面显示 "--" 而不是撒谎的 0。 */
UINT32 gLastValidFps;
UINT32 gLastValidCopy;
UINT32 gLastValidBusy;

constexpr UINT64 kDefaultBlMax = 2047ULL; /* disp.bl.max 是 DETAIL：关掉时用面板固定上限 */

UINT32 gHudPixels[kHudW * kHudH];

/* 一次采样：只读注册中心，缺哪个节点哪个字段就是 0 + has_*=0。 */
struct HudSample {
    UINT64 uptime_ms;
    UINT64 vsync;
    UINT64 copy_us_last;
    UINT64 gpu_busy_ticks;
    UINT64 gpu_active;
    UINT64 gpu_mhz;
    UINT64 cpu[3];
    UINT64 mem_free_kb;
    UINT64 mem_wired_kb;
    UINT64 bl_level;
    UINT64 bl_max;
    UINT32 has_vsync;
    UINT32 has_copy_us;
    UINT32 has_busy;
    UINT32 has_bl_max;
};

CHAR8 ToUpperAscii(CHAR8 c)
{
    if (c >= 'a' && c <= 'z') return static_cast<CHAR8>(c - 'a' + 'A');
    return c;
}

bool IsSpace(CHAR8 c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool StrEqNoCase(const CHAR8 *a, const CHAR8 *b)
{
    if (a == nullptr || b == nullptr) return false;
    while (*a != '\0' && *b != '\0') {
        if (ToUpperAscii(*a) != ToUpperAscii(*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool NextToken(const CHAR8 **cursor, CHAR8 *dst, UINTN cap)
{
    const CHAR8 *p = *cursor;
    while (*p != '\0' && IsSpace(*p)) ++p;
    if (*p == '\0') {
        *cursor = p;
        return false;
    }
    UINTN n = 0;
    while (*p != '\0' && !IsSpace(*p)) {
        if (n + 1 < cap) dst[n++] = *p;
        ++p;
    }
    if (cap > 0) dst[n] = '\0';
    *cursor = p;
    return true;
}

const CHAR8 *PosName(UINT32 pos)
{
    switch (pos) {
        case DAGU_HUD_POS_TR: return "tr";
        case DAGU_HUD_POS_BL: return "bl";
        case DAGU_HUD_POS_BR: return "br";
        case DAGU_HUD_POS_TL:
        default: return "tl";
    }
}

/* 读一个节点；被掩码关闭时 dagu_mon_read_u64 返回 false，这里如实报告"没有"。 */
UINT64 ReadNode(const CHAR8 *path, UINT32 *present)
{
    UINT64 value = 0u;
    const BOOL ok = dagu_mon_read_u64(path, &value);
    if (present != nullptr) *present = (ok != false) ? 1u : 0u;
    return (ok != false) ? value : 0u;
}

VOID SampleMonitor(HudSample *s)
{
    s->uptime_ms = ReadNode("sys.uptime_ms", nullptr);
    s->vsync = ReadNode("disp.panel.vsync", &s->has_vsync);
    s->copy_us_last = ReadNode("disp.panel.copy_us_last", &s->has_copy_us);
    s->gpu_busy_ticks = ReadNode("gpu.busy_ticks", &s->has_busy);
    s->gpu_active = ReadNode("gpu.active", nullptr);
    s->gpu_mhz = ReadNode("gpu.freq_mhz", nullptr);
    /* per-core 契约：只显示三个代表核（小核 0 / 大核 4 / 超大核 7），不假设簇数。 */
    s->cpu[0] = ReadNode("cpu.0.freq_mhz", nullptr);
    s->cpu[1] = ReadNode("cpu.4.freq_mhz", nullptr);
    s->cpu[2] = ReadNode("cpu.7.freq_mhz", nullptr);
    s->mem_free_kb = ReadNode("mem.free_kb", nullptr);
    s->mem_wired_kb = ReadNode("mem.wired_kb", nullptr);
    s->bl_level = ReadNode("disp.bl.level", nullptr);
    s->bl_max = ReadNode("disp.bl.max", &s->has_bl_max);
}

/* ---------------------------------------------------------------------------------------------
 * `hud.enable`（v2.1 的第一个 RW 样板）：读 0/1，写 "0"/"1"。
 * 写路径在注册中心锁外执行，所以这里可以直接 set + force_draw。
 * ------------------------------------------------------------------------------------------- */
INT32 HudWriteEnable(VOID *ctx, const CHAR8 *val, UINTN len)
{
    (VOID)ctx;
    if (val == nullptr || len != 1u) return DAGU_MON_EINVAL;
    if (val[0] == '0') {
        dagu_hud_set_enabled(0u);
        return DAGU_MON_OK;
    }
    if (val[0] == '1') {
        dagu_hud_set_enabled(1u);
        dagu_hud_force_draw();
        return DAGU_MON_OK;
    }
    return DAGU_MON_EINVAL;
}

BOOL HudReadEnable(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    if (out == nullptr) return false;
    *out = dagu_hud_is_enabled();
    return true;
}

VOID RegisterHudNodes(VOID)
{
    DaguMonNodeDesc desc{};
    desc.path = "hud.enable";
    desc.group = "hud";
    desc.unit = "";
    desc.kind = DAGU_MON_PULL;
    desc.perms = DAGU_MON_PERM_RW;
    desc.level = DAGU_MON_LVL_BASIC;
    desc.read_u64_fn = &HudReadEnable;
    desc.write_fn = &HudWriteEnable;
    (VOID)dagu_mon_register(&desc);
}

VOID ClearHudSurface(VOID)
{
    for (UINT32 y = 0; y < kHudH; ++y) {
        const bool isBorderRow = (y < kBorderPx) || (y + kBorderPx >= kHudH);
        UINT32 *row = &gHudPixels[y * kHudW];
        for (UINT32 x = 0; x < kHudW; ++x) {
            const bool isBorder = isBorderRow || (x < kBorderPx) || (x + kBorderPx >= kHudW);
            row[x] = isBorder ? kColBorder : kColBg;
        }
    }
}

VOID DrawGlyph(UINT32 ox, UINT32 oy, CHAR8 ch, UINT32 color)
{
    const CHAR8 u = ToUpperAscii(ch);
    const UINT32 idx = (u >= 0x20 && u <= 0x5F) ? static_cast<UINT32>(u - 0x20) : 0u;
    const UINT8 *rows = kFont5x7[idx];

    for (UINT32 gy = 0; gy < kGlyphH; ++gy) {
        const UINT8 bits = rows[gy];
        for (UINT32 gx = 0; gx < kGlyphW; ++gx) {
            if ((bits & static_cast<UINT8>(1u << (kGlyphW - 1u - gx))) == 0u) continue;
            const UINT32 px0 = ox + gx * kHudScale;
            const UINT32 py0 = oy + gy * kHudScale;
            for (UINT32 sy = 0; sy < kHudScale; ++sy) {
                const UINT32 py = py0 + sy;
                if (py >= kHudH) break;
                UINT32 *dst = &gHudPixels[py * kHudW];
                for (UINT32 sx = 0; sx < kHudScale; ++sx) {
                    const UINT32 px = px0 + sx;
                    if (px < kHudW) dst[px] = color;
                }
            }
        }
    }
}

VOID DrawLineText(UINT32 oy, const CHAR8 *text, UINT32 firstSpanLen, UINT32 firstColor,
                  UINT32 restColor)
{
    UINT32 col = 0;
    for (const CHAR8 *p = text; *p != '\0' && col < kMaxCols; ++p, ++col) {
        const UINT32 ox = kPadX + col * kCharPitch;
        const UINT32 colRgb = (col < firstSpanLen) ? firstColor : restColor;
        DrawGlyph(ox, oy, *p, colRgb);
    }
}

VOID UpdateMetricsAndCache(const HudSample *s)
{
    UINT32 fps10 = gLastFps10;
    UINT32 copyMs10 = gLastCopyMs10;
    UINT32 gpuBusyPct = gLastGpuBusyPct;
    UINT32 validFps = 0u;
    UINT32 validCopy = 0u;
    UINT32 validBusy = 0u;

    /* 拷贝耗时是绝对量（不需要差分），有节点就是有效读数。 */
    if (s->has_copy_us != 0u) {
        const UINT64 ms10 = (s->copy_us_last + 50ULL) / 100ULL;
        copyMs10 = (ms10 > 9999ULL) ? 9999u : static_cast<UINT32>(ms10);
        validCopy = 1u;
    }

    if (gHasBaseline != 0u && s->uptime_ms > gPrevUptimeMs) {
        const UINT64 dtMs = s->uptime_ms - gPrevUptimeMs;
        if (s->has_vsync != 0u) {
            if (s->vsync >= gPrevVsync) {
                const UINT64 scaled = ((s->vsync - gPrevVsync) * 10000ULL + (dtMs / 2ULL)) / dtMs;
                fps10 = (scaled > 9999ULL) ? 9999u : static_cast<UINT32>(scaled);
            } else {
                fps10 = 0u; /* 计数器倒退（重置/换显示管线）：0 是有效读数 */
            }
            validFps = 1u;
        }
        if (s->gpu_active == 0u) {
            gpuBusyPct = 0u;
            validBusy = 1u; /* GPU 关着是有效读数 */
        } else if (s->has_busy != 0u && s->gpu_busy_ticks >= gPrevGpuBusyTicks) {
            const UINT64 dBusy = s->gpu_busy_ticks - gPrevGpuBusyTicks;
            const UINT64 ticksPerMs = kGpuXoHz / 1000ULL;
            const UINT64 denom = dtMs * ticksPerMs;
            if (denom > 0ULL) {
                const UINT64 pct = (dBusy * 100ULL + (denom / 2ULL)) / denom;
                gpuBusyPct = (pct > 100ULL) ? 100u : static_cast<UINT32>(pct);
                validBusy = 1u;
            }
        }
    } else if (gHasBaseline != 0u && s->uptime_ms == gPrevUptimeMs) {
        /* 同一毫秒内的强制重绘（hud.on / hud.pos）：沿用上次结果，不要把 fps 归零。 */
        validFps = gLastValidFps;
        validBusy = gLastValidBusy;
        validCopy = (s->has_copy_us != 0u) ? 1u : gLastValidCopy;
    }

    gPrevUptimeMs = s->uptime_ms;
    gPrevVsync = s->vsync;
    gPrevGpuBusyTicks = s->gpu_busy_ticks;
    gHasBaseline = 1u;
    gLastRenderMs = s->uptime_ms;

    const UINT32 freeMb = static_cast<UINT32>(s->mem_free_kb / 1024ULL);
    const UINT32 wireMb = static_cast<UINT32>(s->mem_wired_kb / 1024ULL);
    const UINT64 blMax = (s->has_bl_max != 0u) ? s->bl_max : kDefaultBlMax;
    const UINT32 blPct =
        (blMax != 0ULL)
            ? static_cast<UINT32>(((s->bl_level * 100ULL) + (blMax / 2ULL)) / blMax)
            : 0u;

    gLastFps10 = fps10;
    gLastCopyMs10 = copyMs10;
    gLastGpuBusyPct = gpuBusyPct;
    gLastFreeMb = freeMb;
    gLastBlPct = (blPct > 100u) ? 100u : blPct;
    gLastValidFps = validFps;
    gLastValidCopy = validCopy;
    gLastValidBusy = validBusy;

    CHAR8 fpsTxt[8];
    CHAR8 cpTxt[8];
    CHAR8 busyTxt[8];
    (VOID)DaguMonCopyText(fpsTxt, sizeof(fpsTxt), "--");
    (VOID)DaguMonCopyText(cpTxt, sizeof(cpTxt), "--");
    (VOID)DaguMonCopyText(busyTxt, sizeof(busyTxt), "--");
    if (validFps != 0u) snprintf(fpsTxt, sizeof(fpsTxt), "%u.%u", fps10 / 10u, fps10 % 10u);
    if (validCopy != 0u) snprintf(cpTxt, sizeof(cpTxt), "%u.%u", copyMs10 / 10u, copyMs10 % 10u);
    if (validBusy != 0u) snprintf(busyTxt, sizeof(busyTxt), "%u", gLastGpuBusyPct);

    CHAR8 line1[64];
    CHAR8 line2[64];
    if (s->gpu_active != 0u) {
        snprintf(line1, sizeof(line1), "FPS %s CP %sMS GPU %3uM %s%%", fpsTxt, cpTxt,
                 static_cast<UINT32>(s->gpu_mhz), busyTxt);
    } else {
        snprintf(line1, sizeof(line1), "FPS %s CP %sMS GPU OFF", fpsTxt, cpTxt);
    }
    snprintf(line2, sizeof(line2), "CPU %u/%u/%uM MEM %u/%uM BL %u%%",
             static_cast<UINT32>(s->cpu[0]), static_cast<UINT32>(s->cpu[1]),
             static_cast<UINT32>(s->cpu[2]), freeMb, wireMb, gLastBlPct);

    UINT32 fpsCol = kColFpsGood;
    if (validFps == 0u) {
        fpsCol = kColTextSub;
    } else if (fps10 < 200u) {
        fpsCol = kColFpsBad;
    } else if (fps10 < 450u) {
        fpsCol = kColFpsWarn;
    }

    ClearHudSurface();
    DrawLineText(kPadY, line1, 9u, fpsCol, kColTextHi);
    DrawLineText(kPadY + kCharH + kLineGap, line2, 0u, kColTextSub, kColTextSub);
    gHudCacheReady = 1u;
}

bool ComputeAnchor(UINT32 pos, UINT32 width, UINT32 height, UINT32 *outX, UINT32 *outY)
{
    if (width < kHudW + kMarginX * 2u) return false;
    if (height < kHudH + kMarginTop + kMarginBottom) return false;

    UINT32 x = kMarginX;
    UINT32 y = kMarginTop;
    switch (pos) {
        case DAGU_HUD_POS_TR:
            x = width - kHudW - kMarginX;
            y = kMarginTop;
            break;
        case DAGU_HUD_POS_BL:
            x = kMarginX;
            y = height - kHudH - kMarginBottom;
            break;
        case DAGU_HUD_POS_BR:
            x = width - kHudW - kMarginX;
            y = height - kHudH - kMarginBottom;
            break;
        case DAGU_HUD_POS_TL:
        default:
            x = kMarginX;
            y = kMarginTop;
            break;
    }
    *outX = x;
    *outY = y;
    return true;
}

VOID BlitHudToFb(volatile UINT8 *fb, UINT32 width, UINT32 height, UINT32 stride, UINT64 len)
{
    if (fb == nullptr || gHudCacheReady == 0u) return;
    const UINT32 effStride = (stride != 0u) ? stride : (width * 4u);
    if (effStride < width * 4u) return;

    const UINT32 pos = __atomic_load_n(&gHudPos, __ATOMIC_RELAXED);
    UINT32 ax = 0;
    UINT32 ay = 0;
    if (!ComputeAnchor(pos, width, height, &ax, &ay)) return;

    const UINT64 lastRowEnd =
        static_cast<UINT64>(ay + kHudH - 1u) * effStride + static_cast<UINT64>(ax + kHudW) * 4ULL;
    if (lastRowEnd > len) return;

    for (UINT32 y = 0; y < kHudH; ++y) {
        const UINT32 *src = &gHudPixels[y * kHudW];
        volatile UINT32 *dst = reinterpret_cast<volatile UINT32 *>(
            fb + static_cast<UINT64>(ay + y) * effStride + static_cast<UINT64>(ax) * 4ULL);
        for (UINT32 x = 0; x < kHudW; ++x) dst[x] = src[x];
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb st" ::: "memory");
#endif
}

/* 采样 → 更新缓存 → 贴图。只在 dirty / 到期时重新采样（uptime 一次读即可判断）。 */
VOID RenderToFb(volatile UINT8 *fb, UINT32 width, UINT32 height, UINT32 stride, UINT64 len)
{
    if (__atomic_load_n(&gHudEnabled, __ATOMIC_RELAXED) == 0u) return;

    const UINT64 uptime = ReadNode("sys.uptime_ms", nullptr);
    const bool dirty = (__atomic_exchange_n(&gHudDirty, 0u, __ATOMIC_ACQ_REL) != 0u);
    const bool due = (gHudCacheReady == 0u) || (uptime < gLastRenderMs) ||
                     ((uptime - gLastRenderMs) >= kSampleMs);
    if (dirty || due) {
        HudSample sample{};
        SampleMonitor(&sample);
        sample.uptime_ms = uptime;
        UpdateMetricsAndCache(&sample);
    }
    BlitHudToFb(fb, width, height, stride, len);
}

} /* namespace */

extern "C" {

VOID dagu_hud_init(VOID)
{
    if (__atomic_exchange_n(&gHudInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;

#if !defined(DAGU_MONITOR_HOST_TEST)
    const UINT64 bit = DEBUGUTIL_SUB_BIT(CORE_MONITOR);
    DebugUtil::SetMask(TAG_CORE, LVL_I, DebugUtil::GetMask(TAG_CORE, LVL_I) | bit);
    DebugUtil::SetMask(TAG_CORE, LVL_W, DebugUtil::GetMask(TAG_CORE, LVL_W) | bit);
    DebugUtil::SetMask(TAG_CORE, LVL_E, DebugUtil::GetMask(TAG_CORE, LVL_E) | bit);
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);
#endif

    UINT32 en = 0u;
    UINT32 pos = DAGU_HUD_POS_TL;
#if !defined(DAGU_MONITOR_HOST_TEST)
    unsigned argEn = 0u;
    if (PE_parse_boot_argn("dagu-hud", &argEn, sizeof(argEn))) en = (argEn != 0u) ? 1u : 0u;
    unsigned argPos = 0u;
    if (PE_parse_boot_argn("dagu-hud-pos", &argPos, sizeof(argPos)) && argPos <= DAGU_HUD_POS_BR) {
        pos = static_cast<UINT32>(argPos);
    }
#endif
    __atomic_store_n(&gHudPos, pos, __ATOMIC_RELAXED);
    __atomic_store_n(&gHudEnabled, en, __ATOMIC_RELEASE);
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);

    /* `hud.enable` 是 v2.1 的 RW 样板：HUD 自己就是它的 owner，不需要别人的胶水。 */
    RegisterHudNodes();

#if !defined(DAGU_MONITOR_HOST_TEST)
    LOG_INFO(TAG_CORE, CORE_MONITOR, "DaguHud initialized: enabled=%u pos=%s (%ux%u)\n", en,
             PosName(pos), kHudW, kHudH);
#endif
}

VOID dagu_hud_set_enabled(UINT32 enabled)
{
    const UINT32 val = (enabled != 0u) ? 1u : 0u;
    __atomic_store_n(&gHudEnabled, val, __ATOMIC_RELEASE);
    if (val != 0u) __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
}

UINT32 dagu_hud_is_enabled(VOID)
{
    return __atomic_load_n(&gHudEnabled, __ATOMIC_RELAXED);
}

VOID dagu_hud_set_pos(UINT32 pos)
{
    if (pos > DAGU_HUD_POS_BR) pos = DAGU_HUD_POS_TL;
    __atomic_store_n(&gHudPos, pos, __ATOMIC_RELEASE);
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
}

UINT32 dagu_hud_get_pos(VOID)
{
    return __atomic_load_n(&gHudPos, __ATOMIC_RELAXED);
}

VOID dagu_hud_register_fb(volatile UINT8 *fb, UINT32 width, UINT32 height, UINT32 stride, UINT64 len)
{
    gFbBase = fb;
    gFbWidth = width;
    gFbHeight = height;
    gFbStride = stride;
    gFbLen = len;
}

VOID dagu_hud_reset_metrics(VOID)
{
    gHasBaseline = 0u;
    gPrevUptimeMs = 0ULL;
    gPrevVsync = 0ULL;
    gPrevGpuBusyTicks = 0ULL;
    gLastRenderMs = 0ULL;
    gLastFps10 = 0u;
    gLastCopyMs10 = 0u;
    gLastGpuBusyPct = 0u;
    gLastFreeMb = 0u;
    gLastBlPct = 0u;
    gLastValidFps = 0u;
    gLastValidCopy = 0u;
    gLastValidBusy = 0u;
    gHudCacheReady = 0u;
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
}

VOID dagu_hud_on_frame(volatile UINT8 *fb, UINT32 width, UINT32 height, UINT32 stride, UINT64 len)
{
    RenderToFb(fb, width, height, stride, len);
}

VOID dagu_hud_render(VOID)
{
    if (gFbBase == nullptr || gFbWidth == 0u || gFbHeight == 0u) return;
    RenderToFb(gFbBase, gFbWidth, gFbHeight, gFbStride, gFbLen);
}

VOID dagu_hud_force_draw(VOID)
{
    if (__atomic_load_n(&gHudEnabled, __ATOMIC_RELAXED) == 0u) return;
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
    dagu_hud_render();
}

BOOL dagu_hud_handle_command(const CHAR8 *raw, DaguHudOutFn out, VOID *ctx)
{
    if (raw == nullptr || out == nullptr) return false;

    const CHAR8 *cursor = raw;
    CHAR8 cmd[32];
    if (!NextToken(&cursor, cmd, sizeof(cmd))) return false;

    /* 只认领 `hud.*`。 */
    if (ToUpperAscii(cmd[0]) != 'H' || ToUpperAscii(cmd[1]) != 'U' || ToUpperAscii(cmd[2]) != 'D' ||
        cmd[3] != '.') {
        return false;
    }

    CHAR8 buf[192];
    if (StrEqNoCase(cmd, "hud.on")) {
        dagu_hud_set_enabled(1u);
        dagu_hud_force_draw();
        snprintf(buf, sizeof(buf), "[hud] enabled=1 pos=%s (%ux%u)\r\n", PosName(dagu_hud_get_pos()),
                 kHudW, kHudH);
        out(ctx, buf);
        return true;
    }
    if (StrEqNoCase(cmd, "hud.off")) {
        dagu_hud_set_enabled(0u);
        out(ctx, "[hud] enabled=0 (clears on next display frame)\r\n");
        return true;
    }
    if (StrEqNoCase(cmd, "hud.pos")) {
        CHAR8 arg[16];
        if (!NextToken(&cursor, arg, sizeof(arg))) {
            out(ctx, "[hud] usage: hud.pos <tl|tr|bl|br>\r\n");
            return true;
        }
        UINT32 pos = DAGU_HUD_POS_TL;
        if (StrEqNoCase(arg, "tl") || StrEqNoCase(arg, "0")) {
            pos = DAGU_HUD_POS_TL;
        } else if (StrEqNoCase(arg, "tr") || StrEqNoCase(arg, "1")) {
            pos = DAGU_HUD_POS_TR;
        } else if (StrEqNoCase(arg, "bl") || StrEqNoCase(arg, "2")) {
            pos = DAGU_HUD_POS_BL;
        } else if (StrEqNoCase(arg, "br") || StrEqNoCase(arg, "3")) {
            pos = DAGU_HUD_POS_BR;
        } else {
            out(ctx, "[hud] invalid pos (expected tl|tr|bl|br)\r\n");
            return true;
        }
        dagu_hud_set_pos(pos);
        dagu_hud_force_draw();
        snprintf(buf, sizeof(buf), "[hud] pos=%s enabled=%u\r\n", PosName(pos),
                 dagu_hud_is_enabled());
        out(ctx, buf);
        return true;
    }
    if (StrEqNoCase(cmd, "hud.status")) {
        snprintf(buf, sizeof(buf),
                 "[hud] enabled=%u pos=%s box=%ux%u fb=%ux%u fps=%u.%u cp=%u.%ums gpu=%u%% "
                 "free=%uM bl=%u%%\r\n",
                 dagu_hud_is_enabled(), PosName(dagu_hud_get_pos()), kHudW, kHudH, gFbWidth,
                 gFbHeight, gLastFps10 / 10u, gLastFps10 % 10u, gLastCopyMs10 / 10u,
                 gLastCopyMs10 % 10u, gLastGpuBusyPct, gLastFreeMb, gLastBlPct);
        out(ctx, buf);
        return true;
    }
    if (StrEqNoCase(cmd, "hud.help")) {
        out(ctx,
            "[hud] commands: hud.on | hud.off | hud.pos <tl|tr|bl|br> | hud.status | hud.help\r\n");
        return true;
    }

    snprintf(buf, sizeof(buf), "[hud] unknown command '%s' (try hud.help)\r\n", cmd);
    out(ctx, buf);
    return true;
}

VOID dagu_hud_get_last_metrics(UINT32 *fps10, UINT32 *copyMs10, UINT32 *gpuBusyPct, UINT32 *freeMb,
                               UINT32 *blPct)
{
    if (fps10) *fps10 = gLastFps10;
    if (copyMs10) *copyMs10 = gLastCopyMs10;
    if (gpuBusyPct) *gpuBusyPct = gLastGpuBusyPct;
    if (freeMb) *freeMb = gLastFreeMb;
    if (blPct) *blPct = gLastBlPct;
}

} /* extern "C" */
