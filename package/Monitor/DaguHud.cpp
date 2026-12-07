// SPDX-License-Identifier: BSD-2-Clause-Patent
// Monitor Step 2: Kernel-composited GOP scanout HUD overlay for dagu (SM8250-AC).
//
// Constraints enforced by scripts/dagu/dagu-usb.py:
//   - -Wall -Wextra -Werror -mgeneral-regs-only (strictly NO float/double!)
//   - __DATA,__mod_init_func is stripped (strictly NO non-trivial static constructors!)
//   - D-019: package/common/types.h + DebugUtil v2 (unified board types & structured logs)

#include "DaguHud.h"
#include "DebugUtil/DebugUtil.h"

#if defined(DAGU_HUD_HOSTED)
#include <cstdio>
#else
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern "C" int snprintf(char *str, UINTN size, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
#endif

namespace {

static constexpr UINT32 kHudScale     = 3u;
static constexpr UINT32 kGlyphW       = 5u;
static constexpr UINT32 kGlyphH       = 7u;
static constexpr UINT32 kCharH        = kGlyphH * kHudScale;        /* 21 px */
static constexpr UINT32 kCharPitch    = (kGlyphW + 1u) * kHudScale; /* 18 px */
static constexpr UINT32 kLineGap      = 10u;
static constexpr UINT32 kPadX         = 12u;
static constexpr UINT32 kPadY         = 12u;
static constexpr UINT32 kBorderPx     = 2u;
static constexpr UINT32 kMaxCols      = 42u;
static constexpr UINT32 kHudW         = kPadX * 2u + kMaxCols * kCharPitch;          /* 780 px */
static constexpr UINT32 kHudH         = kPadY * 2u + kCharH * 2u + kLineGap;         /* 76 px  */
static constexpr UINT32 kMarginX      = 28u;
static constexpr UINT32 kMarginTop    = 76u; /* safely below iPadOS status bar */
static constexpr UINT32 kMarginBottom = 64u; /* safely above home indicator */
static constexpr UINT64 kSampleMs     = 500ULL;

/* BGRA8888 little-endian (UINT32 = 0xAARRGGBB) */
static constexpr UINT32 kColBg        = 0xFF141820u;
static constexpr UINT32 kColBorder    = 0xFF38BDF8u;
static constexpr UINT32 kColTextHi    = 0xFFF1F5F9u;
static constexpr UINT32 kColTextSub   = 0xFFCBD5E1u;
static constexpr UINT32 kColFpsGood   = 0xFF4ADE80u;
static constexpr UINT32 kColFpsWarn   = 0xFFFBBF24u;
static constexpr UINT32 kColFpsBad    = 0xFFF87171u;

/* 5x7 uppercase ASCII bitmap font (0x20..0x5F), 7 rows per glyph, bits 4..0 = left..right. */
static const UINT8 kFont5x7[64][7] = {
    /* 0x20 ' ' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 0x21 '!' */ {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    /* 0x22 '"' */ {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 0x23 '#' */ {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00},
    /* 0x24 '$' */ {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04},
    /* 0x25 '%' */ {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13},
    /* 0x26 '&' */ {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D},
    /* 0x27 ''' */ {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 0x28 '(' */ {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},
    /* 0x29 ')' */ {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    /* 0x2A '*' */ {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00},
    /* 0x2B '+' */ {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    /* 0x2C ',' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08},
    /* 0x2D '-' */ {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    /* 0x2E '.' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},
    /* 0x2F '/' */ {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    /* 0x30 '0' */ {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
    /* 0x31 '1' */ {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 0x32 '2' */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
    /* 0x33 '3' */ {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    /* 0x34 '4' */ {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
    /* 0x35 '5' */ {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    /* 0x36 '6' */ {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
    /* 0x37 '7' */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    /* 0x38 '8' */ {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
    /* 0x39 '9' */ {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    /* 0x3A ':' */ {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},
    /* 0x3B ';' */ {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x08},
    /* 0x3C '<' */ {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02},
    /* 0x3D '=' */ {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    /* 0x3E '>' */ {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
    /* 0x3F '?' */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    /* 0x40 '@' */ {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E},
    /* 0x41 'A' */ {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* 0x42 'B' */ {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    /* 0x43 'C' */ {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    /* 0x44 'D' */ {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
    /* 0x45 'E' */ {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    /* 0x46 'F' */ {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    /* 0x47 'G' */ {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
    /* 0x48 'H' */ {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* 0x49 'I' */ {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 0x4A 'J' */ {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    /* 0x4B 'K' */ {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    /* 0x4C 'L' */ {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    /* 0x4D 'M' */ {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    /* 0x4E 'N' */ {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},
    /* 0x4F 'O' */ {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* 0x50 'P' */ {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    /* 0x51 'Q' */ {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    /* 0x52 'R' */ {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    /* 0x53 'S' */ {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
    /* 0x54 'T' */ {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    /* 0x55 'U' */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* 0x56 'V' */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    /* 0x57 'W' */ {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11},
    /* 0x58 'X' */ {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    /* 0x59 'Y' */ {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
    /* 0x5A 'Z' */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    /* 0x5B '[' */ {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
    /* 0x5C '\' */ {0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01},
    /* 0x5D ']' */ {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
    /* 0x5E '^' */ {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00},
    /* 0x5F '_' */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
};

/* Zero-initialized POD BSS state (no static constructors). */
static UINT32 gHudEnabled;
static UINT32 gHudPos;
static UINT32 gHudDirty;
static UINT32 gHudInited;
static UINT32 gHudCacheReady;

static volatile UINT8 *gFbBase;
static UINT32 gFbWidth;
static UINT32 gFbHeight;
static UINT32 gFbStride;
static UINT64 gFbLen;

static UINT32 gHasBaseline;
static UINT64 gPrevUptimeMs;
static UINT64 gPrevDispCopy;
static UINT64 gPrevDispCopyUsTotal;
static UINT64 gPrevGpuBusyTicks;
static UINT64 gLastRenderMs;

static UINT32 gLastFps10;
static UINT32 gLastCopyMs10;
static UINT32 gLastGpuBusyPct;
static UINT32 gLastFreeMb;
static UINT32 gLastBlPct;

static UINT32 gHudPixels[kHudW * kHudH];

static CHAR8 ToUpperAscii(CHAR8 c)
{
    if (c >= 'a' && c <= 'z') {
        return static_cast<CHAR8>(c - 'a' + 'A');
    }
    return c;
}

static bool IsSpace(CHAR8 c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool StrEqNoCase(const CHAR8 *a, const CHAR8 *b)
{
    if (a == nullptr || b == nullptr) return false;
    while (*a != '\0' && *b != '\0') {
        if (ToUpperAscii(*a) != ToUpperAscii(*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool NextToken(const CHAR8 **cursor, CHAR8 *dst, UINTN cap)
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

static const CHAR8 *PosName(UINT32 pos)
{
    switch (pos) {
        case DAGU_HUD_POS_TL: return "tl";
        case DAGU_HUD_POS_TR: return "tr";
        case DAGU_HUD_POS_BL: return "bl";
        case DAGU_HUD_POS_BR: return "br";
        default:              return "tl";
    }
}

static VOID ClearHudSurface(VOID)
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

static VOID DrawGlyph(UINT32 ox, UINT32 oy, CHAR8 ch, UINT32 color)
{
    const CHAR8 u = ToUpperAscii(ch);
    const UINT32 idx = (u >= 0x20 && u <= 0x5F) ? static_cast<UINT32>(u - 0x20) : 0u;
    const UINT8 *rows = kFont5x7[idx];

    for (UINT32 gy = 0; gy < kGlyphH; ++gy) {
        const UINT8 bits = rows[gy];
        for (UINT32 gx = 0; gx < kGlyphW; ++gx) {
            if ((bits & static_cast<UINT8>(1u << (kGlyphW - 1u - gx))) == 0u) {
                continue;
            }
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

static VOID DrawLineText(UINT32 oy, const CHAR8 *text, UINT32 firstSpanLen,
                         UINT32 firstColor, UINT32 restColor)
{
    UINT32 col = 0;
    for (const CHAR8 *p = text; *p != '\0' && col < kMaxCols; ++p, ++col) {
        const UINT32 ox = kPadX + col * kCharPitch;
        const UINT32 colRgb = (col < firstSpanLen) ? firstColor : restColor;
        DrawGlyph(ox, oy, *p, colRgb);
    }
}

static VOID UpdateMetricsAndCache(const DaguMonitorSnapshot *snap)
{
    UINT32 fps10 = gLastFps10;
    UINT32 copyMs10 = gLastCopyMs10;
    UINT32 gpuBusyPct = gLastGpuBusyPct;

    if (gHasBaseline != 0u && snap->uptime_ms > gPrevUptimeMs) {
        const UINT64 dtMs = snap->uptime_ms - gPrevUptimeMs;
        if (snap->disp_copy >= gPrevDispCopy) {
            const UINT64 dCopy = snap->disp_copy - gPrevDispCopy;
            const UINT64 scaled = (dCopy * 10000ULL + (dtMs / 2ULL)) / dtMs;
            fps10 = (scaled > 9999ULL) ? 9999u : static_cast<UINT32>(scaled);

            UINT64 avgCopyUs = snap->disp_copy_us_last;
            if (dCopy > 0ULL && snap->disp_copy_us_total >= gPrevDispCopyUsTotal) {
                const UINT64 dUs = snap->disp_copy_us_total - gPrevDispCopyUsTotal;
                if (dUs > 0ULL) avgCopyUs = dUs / dCopy;
            }
            const UINT64 ms10 = (avgCopyUs + 50ULL) / 100ULL;
            copyMs10 = (ms10 > 9999ULL) ? 9999u : static_cast<UINT32>(ms10);
        } else {
            fps10 = 0u;
        }

        if (snap->gpu_active != 0u && snap->gpu_busy_ticks >= gPrevGpuBusyTicks) {
            const UINT64 dBusy = snap->gpu_busy_ticks - gPrevGpuBusyTicks;
            const UINT64 ticksPerMs = static_cast<UINT64>(DAGU_MONITOR_GPU_XO_HZ / 1000u);
            const UINT64 denom = dtMs * ticksPerMs;
            if (denom > 0ULL) {
                const UINT64 pct = (dBusy * 100ULL + (denom / 2ULL)) / denom;
                gpuBusyPct = (pct > 100ULL) ? 100u : static_cast<UINT32>(pct);
            }
        } else {
            gpuBusyPct = 0u;
        }
    } else {
        fps10 = 0u;
        const UINT64 ms10 = (snap->disp_copy_us_last + 50ULL) / 100ULL;
        copyMs10 = (ms10 > 9999ULL) ? 9999u : static_cast<UINT32>(ms10);
        gpuBusyPct = 0u;
    }

    gPrevUptimeMs = snap->uptime_ms;
    gPrevDispCopy = snap->disp_copy;
    gPrevDispCopyUsTotal = snap->disp_copy_us_total;
    gPrevGpuBusyTicks = snap->gpu_busy_ticks;
    gHasBaseline = 1u;
    gLastRenderMs = snap->uptime_ms;

    const UINT64 freeBytes = snap->mem_free_pages * static_cast<UINT64>(snap->mem_page_size);
    const UINT32 freeMb = static_cast<UINT32>(freeBytes >> 20);
    const UINT32 blPct = (snap->bl_max != 0u)
                             ? static_cast<UINT32>((static_cast<UINT64>(snap->bl_val) * 100ULL +
                                                    static_cast<UINT64>(snap->bl_max / 2u)) /
                                                   static_cast<UINT64>(snap->bl_max))
                             : 0u;

    gLastFps10 = fps10;
    gLastCopyMs10 = copyMs10;
    gLastGpuBusyPct = gpuBusyPct;
    gLastFreeMb = freeMb;
    gLastBlPct = (blPct > 100u) ? 100u : blPct;

    CHAR8 line1[64];
    CHAR8 line2[64];
    if (snap->gpu_active != 0u) {
        snprintf(line1, sizeof(line1), "FPS %2u.%u CP %2u.%uMS GPU %3uM %3u%%",
                 fps10 / 10u, fps10 % 10u,
                 copyMs10 / 10u, copyMs10 % 10u,
                 snap->gpu_req_mhz, gpuBusyPct);
    } else {
        snprintf(line1, sizeof(line1), "FPS %2u.%u CP %2u.%uMS GPU OFF",
                 fps10 / 10u, fps10 % 10u,
                 copyMs10 / 10u, copyMs10 % 10u);
    }
    snprintf(line2, sizeof(line2), "CPU %u/%u/%uM FREE %uM BL %u%%",
             snap->cpu_mhz[0], snap->cpu_mhz[1], snap->cpu_mhz[2],
             freeMb, gLastBlPct);

    UINT32 fpsCol = kColFpsGood;
    if (fps10 < 200u) {
        fpsCol = kColFpsBad;
    } else if (fps10 < 450u) {
        fpsCol = kColFpsWarn;
    }

    ClearHudSurface();
    DrawLineText(kPadY, line1, 9u, fpsCol, kColTextHi);
    DrawLineText(kPadY + kCharH + kLineGap, line2, 0u, kColTextSub, kColTextSub);
    gHudCacheReady = 1u;
}

static bool ComputeAnchor(UINT32 pos, UINT32 width, UINT32 height, UINT32 *outX, UINT32 *outY)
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

static VOID BlitHudToFb(volatile UINT8 *fb, UINT32 width, UINT32 height,
                        UINT32 stride, UINT64 len)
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
        for (UINT32 x = 0; x < kHudW; ++x) {
            dst[x] = src[x];
        }
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb st" ::: "memory");
#endif
}

} /* anonymous namespace */

extern "C" {

VOID dagu_hud_init(VOID)
{
    if (__atomic_exchange_n(&gHudInited, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    const UINT64 bit = DEBUGUTIL_SUB_BIT(CORE_MONITOR);
    DebugUtil::SetMask(TAG_CORE, LVL_I, DebugUtil::GetMask(TAG_CORE, LVL_I) | bit);
    DebugUtil::SetMask(TAG_CORE, LVL_W, DebugUtil::GetMask(TAG_CORE, LVL_W) | bit);
    DebugUtil::SetMask(TAG_CORE, LVL_E, DebugUtil::GetMask(TAG_CORE, LVL_E) | bit);
    DebugUtil::ApplyBootArgs(TAG_CORE, MASK_ALL);

    UINT32 en = 0u;
    UINT32 pos = DAGU_HUD_POS_TL;
#if !defined(DAGU_HUD_HOSTED)
    unsigned argEn = 0u;
    if (PE_parse_boot_argn("dagu-hud", &argEn, sizeof(argEn))) {
        en = (argEn != 0u) ? 1u : 0u;
    }
    unsigned argPos = 0u;
    if (PE_parse_boot_argn("dagu-hud-pos", &argPos, sizeof(argPos)) && argPos <= DAGU_HUD_POS_BR) {
        pos = static_cast<UINT32>(argPos);
    }
#endif
    __atomic_store_n(&gHudPos, pos, __ATOMIC_RELAXED);
    __atomic_store_n(&gHudEnabled, en, __ATOMIC_RELEASE);
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);

    LOG_INFO(TAG_CORE, CORE_MONITOR, "DaguHud initialized: enabled=%u pos=%s (%ux%u)\n",
             en, PosName(pos), kHudW, kHudH);
}

VOID dagu_hud_set_enabled(UINT32 enabled)
{
    const UINT32 val = (enabled != 0u) ? 1u : 0u;
    __atomic_store_n(&gHudEnabled, val, __ATOMIC_RELEASE);
    if (val != 0u) {
        __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
    }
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

VOID dagu_hud_register_fb(volatile UINT8 *fb, UINT32 width, UINT32 height,
                          UINT32 stride, UINT64 len)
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
    gPrevDispCopy = 0ULL;
    gPrevDispCopyUsTotal = 0ULL;
    gPrevGpuBusyTicks = 0ULL;
    gLastRenderMs = 0ULL;
    gLastFps10 = 0u;
    gLastCopyMs10 = 0u;
    gLastGpuBusyPct = 0u;
    gLastFreeMb = 0u;
    gLastBlPct = 0u;
    gHudCacheReady = 0u;
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
}

VOID dagu_hud_render_snapshot(const DaguMonitorSnapshot *snap, volatile UINT8 *fb,
                              UINT32 width, UINT32 height, UINT32 stride, UINT64 len)
{
    if (__atomic_load_n(&gHudEnabled, __ATOMIC_RELAXED) == 0u) return;
    if (snap == nullptr) return;

    const bool dirty = (__atomic_exchange_n(&gHudDirty, 0u, __ATOMIC_ACQ_REL) != 0u);
    const bool due = (gHudCacheReady == 0u) || (snap->uptime_ms < gLastRenderMs) ||
                     ((snap->uptime_ms - gLastRenderMs) >= kSampleMs);
    if (dirty || due) {
        UpdateMetricsAndCache(snap);
    }
    BlitHudToFb(fb, width, height, stride, len);
}

VOID dagu_hud_on_frame(volatile UINT8 *fb, UINT32 width, UINT32 height,
                       UINT32 stride, UINT64 len)
{
    if (__atomic_load_n(&gHudEnabled, __ATOMIC_RELAXED) == 0u) return;

    DaguMonitorSnapshot snap;
    dagu_monitor_sample(&snap);
    dagu_hud_render_snapshot(&snap, fb, width, height, stride, len);
}

VOID dagu_hud_force_draw(VOID)
{
    if (__atomic_load_n(&gHudEnabled, __ATOMIC_RELAXED) == 0u) return;
    if (gFbBase == nullptr || gFbWidth == 0u || gFbHeight == 0u) return;
    __atomic_store_n(&gHudDirty, 1u, __ATOMIC_RELEASE);
    dagu_hud_on_frame(gFbBase, gFbWidth, gFbHeight, gFbStride, gFbLen);
}

bool dagu_hud_handle_command(const CHAR8 *raw, DaguHudOutFn out, VOID *ctx)
{
    if (raw == nullptr || out == nullptr) return false;

    const CHAR8 *cursor = raw;
    CHAR8 cmd[32];
    if (!NextToken(&cursor, cmd, sizeof(cmd))) return false;

    /* Fast check: only claim `hud.*` commands. */
    if (ToUpperAscii(cmd[0]) != 'H' || ToUpperAscii(cmd[1]) != 'U' ||
        ToUpperAscii(cmd[2]) != 'D' || cmd[3] != '.') {
        return false;
    }

    CHAR8 buf[192];
    if (StrEqNoCase(cmd, "hud.on")) {
        dagu_hud_set_enabled(1u);
        dagu_hud_force_draw();
        snprintf(buf, sizeof(buf), "[hud] enabled=1 pos=%s (%ux%u)\r\n",
                 PosName(dagu_hud_get_pos()), kHudW, kHudH);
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
        snprintf(buf, sizeof(buf), "[hud] pos=%s enabled=%u\r\n",
                 PosName(pos), dagu_hud_is_enabled());
        out(ctx, buf);
        return true;
    }
    if (StrEqNoCase(cmd, "hud.status")) {
        snprintf(buf, sizeof(buf),
                 "[hud] enabled=%u pos=%s box=%ux%u fb=%ux%u fps=%u.%u cp=%u.%ums gpu=%u%% free=%uM bl=%u%%\r\n",
                 dagu_hud_is_enabled(), PosName(dagu_hud_get_pos()), kHudW, kHudH,
                 gFbWidth, gFbHeight,
                 gLastFps10 / 10u, gLastFps10 % 10u,
                 gLastCopyMs10 / 10u, gLastCopyMs10 % 10u,
                 gLastGpuBusyPct, gLastFreeMb, gLastBlPct);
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

VOID dagu_hud_get_last_metrics(UINT32 *fps10, UINT32 *copyMs10, UINT32 *gpuBusyPct,
                               UINT32 *freeMb, UINT32 *blPct)
{
    if (fps10) *fps10 = gLastFps10;
    if (copyMs10) *copyMs10 = gLastCopyMs10;
    if (gpuBusyPct) *gpuBusyPct = gLastGpuBusyPct;
    if (freeMb) *freeMb = gLastFreeMb;
    if (blPct) *blPct = gLastBlPct;
}

} /* extern "C" */
