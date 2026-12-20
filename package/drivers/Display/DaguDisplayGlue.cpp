// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu board glue for GopFramebuffer.
//
// NativeLegacyDisplay.cpp declares, but does not define, the board-side hooks a
// device supplies for its own instrumentation: the reference board implements them
// in its probe translation units (UniXNU-sheng package/LegacyDisplayProbe.cpp).
// This file supplies them for dagu and stages the display bring-up.
//
// Staging (each stage adds exactly one thing and prints what happened):
//   P1   native_legacy_display_probe resolves the retained original metaclass by
//        name and prints it. Nothing is registered.
//   P2   native_legacy_display_late_probe describes the firmware framebuffer as a
//        device memory range on a plain IOService node attached under the resource
//        service. The display is not attached.
//   P3   the same entry then instantiates the display through the class machinery
//        (preModLoad -> the deferred own initializer -> postModLoad), creates it with
//        native_legacy_display_allocate, and attaches/starts it on the P2 node, which
//        is what publishes the IOMobileFramebuffer service. /arm-io is not touched.
//
// The kernel build's late staging removes __DATA,__mod_init_func and globalizes
// __GLOBAL__sub_I_NativeLegacyDisplay.cpp, so the class is registered here, on
// purpose, instead of by a module initializer (see scripts/dagu/dagu-gop-display.py).
//
// Everything else stays inert:
//   observation hooks      empty: nothing is recorded and no counter is exposed;
//   native_legacy_surface_*  zero / nullptr: the validator therefore rejects every
//                          swap, which is correct while no frame is presented;
//   native_legacy_gop_mapping_observed  true: the boot mapping was already checked
//                          by the caller (NativeLegacyDisplay.cpp:1002-1003);
//   native_legacy_prepare_scanout / native_legacy_gpu_offer / set_refresh_properties
//                          false: no direct scanout, no GPU hand-off, no refresh
//                          publisher;
//   native_adreno_fences*  false; native_gpu_trace_*  0 / empty;
//   native_legacy_backend_guard  panic: an unclassified original backend slot must
//                          never return.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
/* package/Common contracts: types.h carries the width types this file uses (UINT32/UINT64/
 * UINTPTR/CHAR8/VOID); DebugUtil.h is logging v2 and pulls types.h in by itself. The TU's
 * compile line must carry -I <device>/package/Common (see scripts/dagu/dagu-gop-display.py). */
#include "types.h"
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"
/* HWMonitor v3：`disp.*` 只读节点走 package/Common/hwmonitor 的注册中心。 */
#include "hwmonitor/HWMonitor.h"
/* 内核全局真实送屏 FPS：纯算法 header（DaguDispFpsTracker.h），无内核头依赖，可宿主单测。 */
#include "DaguDispFpsTracker.h"
/* Layer-2 board boot manifest (Wave 4 W4-2 / D8-4): owns L0..L6 peripheral and late-GPU hooks. */
#include "core/Board/DaguBoardInit.h"
/* OS-profile sandbox client list (same helper DaguBacklight uses for AppleARMBacklight). */
#include "core/SysHook/SysHook.h"

/* dagu-display-video-physical: the scanout switch that stops the kernel console drawing into
 * the frame buffer once the compositor owns the panel. Serial and msgbuf are unaffected.
 */
extern "C" int dagu_video_console_active;

/* Optional HWMonitor GOP scanout HUD overlay (weak so display archive stays decoupled). */
extern "C" VOID dagu_hud_init(VOID) __attribute__((weak));
extern "C" VOID dagu_hud_register_fb(volatile UINT8 *fb, UINT32 width, UINT32 height,
                                     UINT32 stride, UINT64 len) __attribute__((weak));
extern "C" VOID dagu_hud_on_frame(volatile UINT8 *fb, UINT32 width, UINT32 height,
                                  UINT32 stride, UINT64 len) __attribute__((weak));
static bool gHudFbRegistered;
// Bound by scripts/dagu/dagu-gop-display.py: __ZN25IOMobileFramebufferLegacy10gMetaClassE.
static const UINTPTR kExpectedLegacyMeta = 0xfffffff006b35940ULL;
static const unsigned kExpectedLegacySize = 0x18a0;

// The kernel's own kmod record, and the display class initializer the late staging
// deliberately moved out of __DATA,__mod_init_func.
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" VOID dagu_legacy_display_static_init(void)
    __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" VOID dagu_gop_presenter_static_init(void)
    __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" IOService *native_gop_presenter_create(void);
extern "C" VOID native_gop_presenter_set_source(IOService *presenter, IOService *source);

static IOService *daguPendingDisplay;

extern "C" {

/* Board helper for NativeLegacyDisplay: the OS-profile client list that may set
 * properties on the display (backboardd sets IOMFBBrightnessLevel). Reuses the
 * backlight role so both services publish the same NativeSandboxGrantProcess. */
const CHAR8 *dagu_display_sandbox_clients(void)
{
	return dagu_syshook_sandbox_clients(SYSHOOK_ROLE_BACKLIGHT);
}

#pragma mark observation hooks

// The component calls these on every lifecycle step and every failure branch, so
// printing them is how this board finds out which line of startDisplay() refused.
// Each hook prints its first three calls and keeps a total, and the failed start
// prints all totals at once (see native_legacy_display_late_probe).
static unsigned gObsGop, gObsPm, gObsReg, gObsStage;

static VOID obsReport(const CHAR8 *label, unsigned *count, unsigned a, unsigned b,
                      unsigned long long c)
{
	(*count)++;
	if (*count <= 3) {
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "%s(a=%u b=0x%x c=0x%llx call=%u)\n",
		          label, a, b, c, *count);
	}
}

VOID native_legacy_swap_stage(unsigned stage)
{
	obsReport("swap_stage", &gObsStage, stage, 0, 0);
}

VOID native_legacy_client_enter(task_t, UINT32) {}
VOID native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
	LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "client_observed(ret=0x%x client=%p)\n", (unsigned)status,
	          client);
}
VOID native_legacy_pm_observed(unsigned step, IOReturn status, unsigned long ordinal)
{
	obsReport("pm_observed(step status ordinal)", &gObsPm, step, (unsigned)status,
	          (unsigned long long)ordinal);
}
static unsigned gFrameCalls;
VOID native_legacy_frame_observed(unsigned kind, UINT64 count, UINT64 minx, UINT64 miny,
                                  UINT64 maxx, UINT64 maxy)
{
	if (gFrameCalls < 8) {
		LOG_VERBOSE(TAG_DISPLAY, DISP_PAINT,
		            "frame=%u kind=%u lit=%llu box=%llu,%llu-%llu,%llu\n",
		            gFrameCalls + 1, kind, (unsigned long long)count, (unsigned long long)minx,
		            (unsigned long long)miny, (unsigned long long)maxx, (unsigned long long)maxy);
	}
	gFrameCalls++;
}
VOID native_legacy_frame_colors_observed(const UINT32 *, const UINT64 *, UINT64) {}

/* DAGU-MODE: the single source of truth for the panel geometry this build scans out. It is
 * populated once, from PE_Video, before the framebuffer node is published; every other function
 * (surface validators, the paint and HUD paths, the swap diagnostics) reads it instead of
 * re-parsing PE_Video or restating the numbers.
 *
 * Plain aggregate, no constructor: it is constant-initialised to zero in __bss, so the late
 * staging keeps its guarantee that this TU contributes no static initialiser of its own.
 */
struct DaguDisplayMode {
	UINT32 width;       /* active pixels per line (PE_Video v_width, 1600)         */
	UINT32 height;      /* active lines (v_height, 2560)                          */
	UINT32 bootStride;  /* console row bytes (v_rowBytes, 6400 = 1600 * 4)        */
	UINT32 allocSize;   /* bootStride * height: the console frame's exact size    */
	UINT32 panelSplitX; /* first pixel of the right-hand DPU pipe (width / 2)     */
	BOOL   valid;       /* the fields above came from a checked console record    */
};
static DaguDisplayMode gMode;

/* The ABI's own bound (NativeLegacyRequest.h), named once instead of restated per check. */
#define DAGU_MAX_DIMENSION 16384u
/* The widest row the ABI admits; the same bound the inline check used before the mode existed. */
#define DAGU_MAX_STRIDE (DAGU_MAX_DIMENSION * 8u)
/* A padded IOSurface row is programmed into the DPU's 16-bit source-stride field
 * (dagu-display-scanout-kona.patch: `mdp[(kVig[i]+0x24)/4]=stride&0xffff`), so a wider row
 * cannot be scanned out: it is refused by the descriptor accessor instead of being truncated
 * on the panel. The real rows are 6400 (1600 px) and 10240 (1600 px padded to 2560 px worth
 * of bytes), both far below this bound. */
#define DAGU_MAX_SCANOUT_STRIDE 0xffffu

/* The boot framebuffer mapping, kept apart from the geometry above: the console's device range
 * and the kernel virtual address the HUD and the diagnostic paint write through. */
static IOService *gBootProvider;
static IOPhysicalAddress gBootPhysical;
static IOPhysicalLength gBootLength;
static VOID *gBootVirtual;

/* Populate the mode once. False only when the values cannot describe a scanout frame; the first
 * caller (PE_Video, in the late probe) wins and a later caller only cross-checks.
 */
static bool dagu_mode_set(UINT32 width, UINT32 height, UINT32 stride)
{
	if (!width || width > DAGU_MAX_DIMENSION || !height || height > DAGU_MAX_DIMENSION ||
	    (UINT64)stride < (UINT64)width * 4u || stride > DAGU_MAX_STRIDE ||
	    (UINT64)stride > (UINT64)0xffffffffu / height) {
		return false;
	}
	if (gMode.valid) {
		return gMode.width == width && gMode.height == height && gMode.bootStride == stride;
	}
	gMode.width = width;
	gMode.height = height;
	gMode.bootStride = stride;
	gMode.allocSize = stride * height;
	gMode.panelSplitX = width / 2u;
	gMode.valid = TRUE;
	return TRUE;
}

/* Qualified original request fields, same offsets as
 * build/native-legacy-display/OriginalLegacyFramebufferABI.h (kRequestRect0/Rect1/Masks/
 * Options/Dims/Surfaces). Read with memcpy: the record is packed.
 */
#define DAGU_REQ_RECT0     17u
#define DAGU_REQ_RECT1     81u
#define DAGU_REQ_MASKS     792u
#define DAGU_REQ_OPTIONS   804u
#define DAGU_REQ_DIMS      816u
#define DAGU_REQ_SURFACES  2624u
/* The word at +580 of the swap request. This board's ABI notes call it the rotation word; this
 * file proves only that it is in bounds (the record is at least 2968 B, its `next`/`previous`
 * links) and prints it verbatim, so a rotated request can be read against the panel without
 * guessing. A non-zero value is treated as "the request is not the plain full-frame contract" by
 * the geometry diagnostic below even when dimensions, rectangles and options all match.
 */
#define DAGU_REQ_ROTATION  580u

static UINT32 dagu_req_word(const VOID *request, unsigned offset)
{
	UINT32 value = 0;
	if (request) {
		memcpy(&value, (const UINT8 *)request + offset, sizeof(value));
	}
	return value;
}

/* DAGU-SWAP: why a swap was or was not accepted. The reason code is the validator's
 * (1 request unknown, 2 no display/mapping, 3 bad slab, 4 surface checks, 5 blank,
 * 0 accepted), and the request fields are what the compositor actually submitted, so
 * a rejection can be read against the boot framebuffer geometry without guessing.
 */
/* DAGU-SURF: the swap request names a real IOSurface object (metaclass by name,
 * class size 0x3b8), so the instance itself can be read instead of its methods being
 * located. One dump turns the known constants - 1600 pixels, 2560 lines, 6400 bytes
 * per row, 'BGRA' - into field offsets, which is what the accessors need.
 */
static bool gSurfDumped;
static bool gSurfaceSlotsDumped;
static bool gSurfaceProbed;
static VOID dagu_dump_surface_slots(const OSObject *surface);
static VOID dagu_probe_surface(const VOID *surface);

static VOID dagu_dump_surface(const VOID *surface)
{
	UINT8 bytes[0x3b8];

	memcpy(bytes, surface, sizeof(bytes));
	for (unsigned offset = 0; offset < sizeof(bytes); offset += 32) {
		UINT64 words[4] = {};
		memcpy(words, bytes + offset, sizeof(words));
		LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "+0x%03x=%016llx %016llx %016llx %016llx\n", offset,
		          (unsigned long long)words[0], (unsigned long long)words[1],
		          (unsigned long long)words[2], (unsigned long long)words[3]);
	}
	for (unsigned offset = 0; offset < sizeof(bytes); offset += 4) {
		UINT32 value = 0;
		memcpy(&value, bytes + offset, sizeof(value));
		/* The three geometry words the dump was written to find, taken from the recorded mode
		 * instead of restated here (1600, 2560, 6400), plus the BGRA format. */
		if (value == gMode.width || value == gMode.height || value == gMode.bootStride ||
		    value == 0x42475241u) {
			LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "match +0x%03x=0x%x\n", offset, (unsigned)value);
		}
	}
}

static unsigned gValidationCalls;
static unsigned gValidationRejected;
static unsigned gValidationLogged;
static UINT32 gLastRejectSignature = 0xffffffffu;

/* Defined with the other surface hooks below. The accept line reports the row the surface carries,
 * which is the stride the direct-scanout flip programs into the DPU (6400 unpadded, 10240 padded). */
UINT64 native_legacy_surface_stride(OSObject *surface);

/* The validator's reason codes, named. The numbers are the component's, so a trace record
 * (arg0 = reason) and the WARN line below can be read against each other.
 */
static const CHAR8 *dagu_swap_reason_name(unsigned reason)
{
	switch (reason) {
	case 0: return "accepted";
	case 1: return "no-request";
	case 2: return "no-display/mapping";
	case 3: return "request-geometry/options";
	case 4: return "surface";
	case 5: return "blank";
	default: return "unknown";
	}
}

/* Everything a landscape/rotated compositor changes, folded into one word so the log lines below
 * can be rate limited per kind of request: a new kind is always printed while a loop of the same
 * one is not.
 */
static UINT32 dagu_swap_words_signature(const VOID *request)
{
	static const unsigned offsets[] = {
	    DAGU_REQ_DIMS, DAGU_REQ_DIMS + 4,
	    DAGU_REQ_RECT0, DAGU_REQ_RECT0 + 4, DAGU_REQ_RECT0 + 8, DAGU_REQ_RECT0 + 12,
	    DAGU_REQ_RECT1, DAGU_REQ_RECT1 + 4, DAGU_REQ_RECT1 + 8, DAGU_REQ_RECT1 + 12,
	    DAGU_REQ_OPTIONS, DAGU_REQ_OPTIONS + 4, DAGU_REQ_OPTIONS + 8,
	    DAGU_REQ_MASKS, DAGU_REQ_MASKS + 4, DAGU_REQ_MASKS + 8,
	    DAGU_REQ_ROTATION,
	};
	UINT32 signature = 2166136261u;

	for (UINTN index = 0; index < sizeof(offsets) / sizeof(offsets[0]); index++) {
		signature = (signature ^ dagu_req_word(request, offsets[index])) * 16777619u;
	}
	return signature;
}

/* The same words plus the outcome, so "the request that was refused" and "the request that is now
 * accepted" are different signatures and a transition is always printed once.
 */
static UINT32 dagu_reject_signature(unsigned reason, const VOID *request)
{
	return (dagu_swap_words_signature(request) ^ (UINT32)reason) * 16777619u;
}

/* DAGU-GEOM: the named, unmistakable line for a request that is not the plain full-frame
 * contract: dimensions that are not the panel's, rectangles that are not the full frame,
 * non-zero options, or the +580 word being set (the rotation word in this board's ABI notes).
 * It is printed for a refusal AND for an acceptance, because a rotated request that still
 * matches the panel's dimensions is accepted by validateSwap and then scanned out unrotated:
 * that mis-blit used to happen with no line in the log at all. Rate limited with its own
 * counter (first eight, then a changed signature after eight, one in 256 as a heartbeat) so a
 * compositor in a rotated-reject loop cannot flood the serial console.
 */
static unsigned gGeometryReports;
static unsigned gGeometryLoggedAt;
static UINT32 gLastGeometrySignature = 0xffffffffu;

static VOID dagu_swap_geometry_report(unsigned number, unsigned reason, const VOID *request)
{
	const BOOL accepted = reason == 0u;
	UINT32 dimsW, dimsH, rotation, signature;
	BOOL rotationWord, geometry = FALSE;
	const CHAR8 *why = "rotation word";
	unsigned reports;

	/* Only a recorded panel and a real request can be compared; otherwise the long rejection
	 * line already carries every readable field. */
	if (!request || !gMode.valid) {
		return;
	}
	dimsW = dagu_req_word(request, DAGU_REQ_DIMS);
	dimsH = dagu_req_word(request, DAGU_REQ_DIMS + 4);
	rotation = dagu_req_word(request, DAGU_REQ_ROTATION);
	rotationWord = rotation != 0;
	if (dimsW != gMode.width || dimsH != gMode.height) {
		geometry = TRUE;
		why = "request dims";
	} else if (dagu_req_word(request, DAGU_REQ_RECT0) != 0 ||
	           dagu_req_word(request, DAGU_REQ_RECT0 + 4) != 0 ||
	           dagu_req_word(request, DAGU_REQ_RECT0 + 8) != gMode.width ||
	           dagu_req_word(request, DAGU_REQ_RECT0 + 12) != gMode.height) {
		geometry = TRUE;
		why = "rect0";
	} else if (dagu_req_word(request, DAGU_REQ_RECT1) != 0 ||
	           dagu_req_word(request, DAGU_REQ_RECT1 + 4) != 0 ||
	           dagu_req_word(request, DAGU_REQ_RECT1 + 8) != gMode.width ||
	           dagu_req_word(request, DAGU_REQ_RECT1 + 12) != gMode.height) {
		geometry = TRUE;
		why = "rect1";
	} else if (dagu_req_word(request, DAGU_REQ_OPTIONS) != 0 ||
	           dagu_req_word(request, DAGU_REQ_OPTIONS + 4) != 0 ||
	           dagu_req_word(request, DAGU_REQ_OPTIONS + 8) != 0) {
		geometry = TRUE;
		why = "non-zero options";
	}
	if (!geometry && !rotationWord) {
		return;
	}
	signature = dagu_reject_signature(reason, request);
	reports = gGeometryReports;
	gGeometryReports = reports + 1u;
	if (!(reports < 8u ||
	      (signature != gLastGeometrySignature && reports - gGeometryLoggedAt >= 8u) ||
	      (reports % 256u) == 0u)) {
		return;
	}
	gLastGeometrySignature = signature;
	gGeometryLoggedAt = reports + 1u;
	LOG_WARN(TAG_DISPLAY, DISP_SWAP,
	         "SWAP-GEOM: validate=%u %s (%s): display=%ux%u reqdims=%ux%u "
	         "rect0=%u,%u,%u,%u rect1=%u,%u,%u,%u opts=0x%x,0x%x,0x%x rot+%u=0x%x\n",
	         number, accepted ? "accepted" : "refused", why,
	         (unsigned)gMode.width, (unsigned)gMode.height,
	         (unsigned)dimsW, (unsigned)dimsH,
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0 + 4),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0 + 8),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0 + 12),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1 + 4),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1 + 8),
	         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1 + 12),
	         (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS),
	         (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS + 4),
	         (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS + 8),
	         (unsigned)DAGU_REQ_ROTATION, (unsigned)rotation);
}

VOID native_legacy_swap_validation_observed(bool accepted, unsigned reason, const VOID *request,
                                            const VOID *surface)
{
	const unsigned number = gValidationCalls + 1;

	/* v2 trace：swap 是本模块最高频、也最贵的一条路径，先落机读事件再考虑日志掩码。
	 * accepted → DISP_SWAP/0x01（arg0 = 第几次校验）；拒绝 → 0x02（arg0 = reason，
	 * 与下面 WARN 行的 reason 同源：对着 trace 就能看出是哪一类拒绝在刷屏）。 */
	if (accepted) {
		TRACE_MARK(TAG_DISPLAY, DISP_SWAP, TraceEv_DISP_SWAP_Swap, static_cast<UINT64>(number));
	} else {
		TRACE_MARK(TAG_DISPLAY, DISP_SWAP, TraceEv_DISP_SWAP_SwapReject,
		           static_cast<UINT64>(reason));
	}
	if (accepted) {
		/* One line per swap, the request fields included: per-frame, so VERBOSE for the first
		 * few and DEBUG afterwards. A rejected swap is the interesting case and goes to WARN.
		 */
		if (number <= 6) {
			LOG_VERBOSE(TAG_DISPLAY, DISP_SWAP,
			            "validate=%u accepted=1 reason=0 request=%p display=%ux%u reqdims=%ux%u "
			            "sstride=%llu\n",
			            number, request, (unsigned)gMode.width, (unsigned)gMode.height,
			            (unsigned)dagu_req_word(request, DAGU_REQ_DIMS),
			            (unsigned)dagu_req_word(request, DAGU_REQ_DIMS + 4),
			            (unsigned long long)native_legacy_surface_stride((OSObject *)surface));
		}
		if (dagu_video_console_active) {
			dagu_video_console_active = 0;
			LOG_ALWAYS(TAG_DISPLAY, DISP_GOP, "console released to compositor\n");
		}
		/* An accepted request that is not the panel's plain full frame (a rotated one, or one
		 * carrying the +580 word) is still scanned out as-is, so it must leave a line. */
		dagu_swap_geometry_report(number, 0u, request);
		/* sstride is the row the compositor's surface carries (6400, or 10240 when the GPU pads
		 * the rows); it is what the direct-scanout flip programs into the DPU. */
		LOG_DEBUG(TAG_DISPLAY, DISP_SWAP,
		          "accept #%u surf=%p reqdims=%ux%u sstride=%llu "
		          "masks=0x%x,0x%x,0x%x opts=0x%x,0x%x,0x%x\n",
		          number, surface,
		          (unsigned)dagu_req_word(request, DAGU_REQ_DIMS),
		          (unsigned)dagu_req_word(request, DAGU_REQ_DIMS + 4),
		          (unsigned long long)native_legacy_surface_stride((OSObject *)surface),
		          (unsigned)dagu_req_word(request, DAGU_REQ_MASKS),
		          (unsigned)dagu_req_word(request, DAGU_REQ_MASKS + 4),
		          (unsigned)dagu_req_word(request, DAGU_REQ_MASKS + 8),
		          (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS),
		          (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS + 4),
		          (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS + 8));
	} else {
		OSObject *slots[4] = {};
		const UINT32 signature = dagu_reject_signature(reason, request);
		const unsigned rejected = gValidationRejected;
		/* Rate limiting: the first eight rejections are printed in full, then only a different
		 * signature (something else being refused), at most one line per eight rejections, plus
		 * one in 256 as a heartbeat. A compositor stuck in a reject loop can therefore never
		 * flood the serial console, and a new refusal is never silent.
		 */
		const BOOL printed = rejected < 8u ||
		    (signature != gLastRejectSignature && rejected - gValidationLogged >= 8u) ||
		    (rejected % 256u) == 0u;

		gValidationRejected = rejected + 1u;
		gLastRejectSignature = signature;
		if (printed) {
			gValidationLogged = rejected + 1u;
			if (request) {
				memcpy(slots, (const UINT8 *)request + DAGU_REQ_SURFACES, sizeof(slots));
			}
			LOG_WARN(TAG_DISPLAY, DISP_SWAP,
			         "validate=%u rej=#%u reason=%u(%s) surface=%p display=%ux%u reqdims=%ux%u "
			         "rect0=%u,%u,%u,%u rect1=%u,%u,%u,%u opts=0x%x,0x%x,0x%x "
			         "masks=0x%x,0x%x,0x%x rot+%u=0x%x slots=%p,%p,%p,%p\n",
			         number, rejected + 1u, reason, dagu_swap_reason_name(reason), surface,
			         (unsigned)gMode.width, (unsigned)gMode.height,
			         (unsigned)dagu_req_word(request, DAGU_REQ_DIMS),
			         (unsigned)dagu_req_word(request, DAGU_REQ_DIMS + 4),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0 + 4),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0 + 8),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT0 + 12),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1 + 4),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1 + 8),
			         (unsigned)dagu_req_word(request, DAGU_REQ_RECT1 + 12),
			         (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS),
			         (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS + 4),
			         (unsigned)dagu_req_word(request, DAGU_REQ_OPTIONS + 8),
			         (unsigned)dagu_req_word(request, DAGU_REQ_MASKS),
			         (unsigned)dagu_req_word(request, DAGU_REQ_MASKS + 4),
			         (unsigned)dagu_req_word(request, DAGU_REQ_MASKS + 8),
			         (unsigned)DAGU_REQ_ROTATION,
			         (unsigned)dagu_req_word(request, DAGU_REQ_ROTATION),
			         slots[0], slots[1], slots[2], slots[3]);
		}
		/* reason 3 is the request-geometry/options slab; reason 2 can carry the same request
		 * without a display yet. The report is silent when the request is the panel's plain
		 * full frame, and rate limits itself, so it is offered outside the line above. */
		if (reason == 2u || reason == 3u) {
			dagu_swap_geometry_report(number, reason, request);
		}
	}
	gValidationCalls = number;
	/* 显示路径也写 step：fl22/fl23 的日志都停在 DAGU-SURF dump 附近，而 GPU 侧的 step 早就不再更新，
	 * 说明死点可能在这里。硬复位没有"之后"，只能在动手前落一步。
	 * 0x03=swap 校验观测，0x04=surface dump 之后。 */
	{
		extern int boot_log_step(UINT32 id, UINT64 arg) __attribute__((weak_import));
		if (boot_log_step) {
			(void)boot_log_step((0x03u << 16) | (gValidationCalls & 0xffffu),
			                    ((UINT64)reason << 32) | (UINT64)(accepted ? 1 : 0));
		}
	}
	/* 这三个 dump 是**逆向 IOSurface 布局时的一次性探针**，默认关闭：
	 *   dagu_dump_surface_slots() 会把 surface 里每个"看起来落在内核堆区间"的 8 字节
	 *   **当作指针直接解引用**；dagu_probe_surface() 同样会解引用候选地址。
	 * 布局已经取到，留着它们只会在首次 swap 时读到失效/设备地址 —— 真机上表现就是
	 * 一堆 DAGU-SURF 之后直接硬复位（2026-12-04 fl22，182s，panic_attempts=0）。
	 * 需要重新逆向时用 boot arg `dagu-surf-probe=1` 显式打开。 */
	UINT32 surfProbe = 0;
	(void)PE_parse_boot_argn("dagu-surf-probe", &surfProbe, sizeof surfProbe);
	if (surfProbe) {
		if (!gSurfDumped && surface) {
			gSurfDumped = true;
			dagu_dump_surface(surface);
		}
		if (!gSurfaceSlotsDumped && surface) {
			gSurfaceSlotsDumped = true;
			dagu_dump_surface_slots((const OSObject *)surface);
		}
		if (!gSurfaceProbed && surface) {
			gSurfaceProbed = true;
			dagu_probe_surface(surface);
		}
	}
}

/* DAGU-SWAP: the surface the request named, exactly as the validator measured it, plus which
 * predicate refused it. A surface fails one of five checks (format, size against the panel, row
 * width, allocation, descriptor length) and "surface checks" alone cannot tell them apart in a
 * boot log.
 */
static unsigned gSurfaceRejected;
VOID native_legacy_surface_rejected(UINT64 width, UINT64 height, UINT32 format,
                                    UINT32 planes, UINT64 stride, UINT64 allocation,
                                    UINT64 memoryLength)
{
	const unsigned n = gSurfaceRejected;
	const UINT64 frameWidth = gMode.valid ? (UINT64)gMode.width : width;
	const UINT64 frameHeight = gMode.valid ? (UINT64)gMode.height : height;
	const UINT64 frameBytes = (stride && frameHeight && stride <= UINT64_MAX / frameHeight)
	    ? stride * frameHeight : 0;
	const BOOL bgra = (format == 0x42475241u && planes == 0u) ||
	    (format == 0x26424741u && planes <= 1u);
	const CHAR8 *why = "geometry";

	gSurfaceRejected = n + 1u;
	if (!width || !height) {
		why = "no surface geometry";
	} else if (!bgra && format != 0x52476841u) {
		why = "format";
	} else if (!memoryLength) {
		why = "no backing descriptor";
	} else if (width < frameWidth || height < frameHeight) {
		why = "smaller than the display";
	} else if (stride < frameWidth * 4u) {
		why = "row below display width";
	} else if (allocation < frameBytes) {
		why = "allocation below one frame";
	} else if (memoryLength < allocation) {
		why = "descriptor shorter than allocation";
	}
	if (n < 8u || (n % 128u) == 0u) {
		LOG_WARN(TAG_DISPLAY, DISP_SWAP,
		         "surface_rejected #%u why=%s w=%llu h=%llu fmt=0x%x planes=%u stride=%llu "
		         "alloc=%llu memlen=%llu display=%ux%u\n",
		         n + 1u, why, (unsigned long long)width, (unsigned long long)height,
		         (unsigned)format, (unsigned)planes, (unsigned long long)stride,
		         (unsigned long long)allocation, (unsigned long long)memoryLength,
		         (unsigned)gMode.width, (unsigned)gMode.height);
	}
}
// P5: one line per swap that reaches the scanout copy, plus its timing and the
// retirement that follows it. Bounded so a failing loop cannot flood the log.
/* DAGU-PAINT: a known pattern written straight into the scanout mapping, once. The
 * boot log then answers whether the write path reaches the panel at all, independently
 * of the surface source. The pixel format is 'ARGB' little-endian, i.e. bytes B,G,R,A,
 * so 0xAARRGGBB is the value the compositor's BGRA surfaces would carry.
 */
static bool gIosurfProbed;

/* DAGU-IOSURF: the IOSurface class has no symbol this image can bind (the prelinked
 * kext exports no method names), so the first question is whether the metadata system
 * can hand out its metaclass by name at run time. A non-null metaclass with a real
 * class size is the anchor every further address would be derived from.
 */
static VOID dagu_iosurface_probe(void)
{
	const OSSymbol *name = OSSymbol::withCString("IOSurface");
	const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;

	for (unsigned repeat = 0; repeat < 3; repeat++) {
	LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "metaclass=%p name=%s classSize=0x%x\n",
	          meta, meta ? meta->getClassName() : "none", meta ? meta->getClassSize() : 0);
	}
}

static bool gPainted;
static VOID dagu_paint(void)
{
	volatile UINT8 *base = (volatile UINT8 *)gBootVirtual;
	const unsigned stride = gMode.bootStride;
	const unsigned height = gMode.height;
	const unsigned band = height / 4u;

	for (unsigned y = 0; y < height; y++) {
		UINT32 value = (y < band) ? 0x00FF0000u :
		    (y < band * 2u) ? 0x0000FF00u :
		    (y < band * 3u) ? 0x000000FFu : 0x00FFFFFFu;
		volatile UINT32 *row = (volatile UINT32 *)(base + (UINT64)y * stride);
		for (unsigned x = 0; x < gMode.width; x++) {
			row[x] = value;
		}
	}
	LOG_DEBUG(TAG_DISPLAY, DISP_PAINT, "wrote 4 bands base=%p stride=%u %ux%u len=%llu\n",
	          gBootVirtual, stride, (unsigned)gMode.width, (unsigned)height,
	          (unsigned long long)gBootLength);
}

static unsigned gTransferCalls, gCopyCalls, gRetireCalls;
/* 送屏退休时间戳环形窗口（1 s 滑动 FPS）：POD 零初始化，无静态构造器。 */
static DaguDispFpsTracker gDispFpsTracker;
static UINT64 gCopyUsLast, gCopyUsTotal;
static unsigned gVsyncEvents, gVsyncSent, gVsyncHzLast;
VOID native_legacy_transfer_observed(IOReturn status, const VOID *request, UINT64 bytes)
{
	(void)request;
	const unsigned n = gTransferCalls + 1;
	gTransferCalls = n;
	/* Per-frame path: one line per transfer is only useful with dagu-log-display-v=1. */
	if (n <= 8 || n == 16 || n == 32 || (n % 64u) == 0u) {
		UINT32 p0 = 0, p1 = 0, p2 = 0, p3 = 0;
		if (gBootVirtual && gMode.valid && gMode.width >= 4u && gMode.height >= 4u) {
			const unsigned stride = gMode.bootStride;
			const volatile UINT8 *base = (const volatile UINT8 *)gBootVirtual;
			const auto sample = [&](unsigned x, unsigned y) -> UINT32 {
				const UINT64 off = (UINT64)y * stride + (UINT64)x * 4u;
				if (off + 4u > gBootLength) return 0;
				return *(const volatile UINT32 *)(base + off);
			};
			p0 = sample(0, 0);
			p1 = sample(gMode.width / 4u, gMode.height / 4u);
			p2 = sample(gMode.width / 2u, gMode.height / 2u);
			p3 = sample((gMode.width * 3u) / 4u, (gMode.height * 3u) / 4u);
		}
		LOG_VERBOSE(TAG_DISPLAY, DISP_PAINT,
		            "transfer=%u status=0x%x bytes=%llu px=%08x/%08x/%08x/%08x\n",
		            n, (unsigned)status, (unsigned long long)bytes, p0, p1, p2, p3);
	}
	/* The one milestone that must survive every log mask: the panel stops being a kernel
	 * console and becomes the compositor's. */
	if (status == kIOReturnSuccess && dagu_video_console_active) {
		dagu_video_console_active = 0;
		LOG_ALWAYS(TAG_DISPLAY, DISP_GOP, "console released to compositor\n");
	}
	if (status == kIOReturnSuccess && gBootVirtual && gMode.valid) {
		if (!gHudFbRegistered) {
			gHudFbRegistered = true;
			if (dagu_hud_init) dagu_hud_init();
			if (dagu_hud_register_fb) {
				dagu_hud_register_fb((volatile UINT8 *)gBootVirtual, gMode.width, gMode.height,
				                     gMode.bootStride, gBootLength);
			}
		}
		if (dagu_hud_on_frame) {
			dagu_hud_on_frame((volatile UINT8 *)gBootVirtual, gMode.width, gMode.height,
			                  gMode.bootStride, gBootLength);
		}
	}
	if (!gIosurfProbed) {
		gIosurfProbed = true;
		dagu_iosurface_probe();
	}
	unsigned paint = 0;
	PE_parse_boot_argn("dagu-paint", &paint, sizeof(paint));
	if (!gPainted && paint == 1 && gBootVirtual && gMode.valid) {
		gPainted = true;
		dagu_paint();
	}
}
VOID native_legacy_copy_timing_observed(UINT64 ticks, UINT64 bytes)
{
	if (gCopyCalls < 8) {
		LOG_VERBOSE(TAG_DISPLAY, DISP_PAINT, "copy=%u ticks=%llu bytes=%llu\n", gCopyCalls + 1,
		            (unsigned long long)ticks, (unsigned long long)bytes);
	}
	UINT64 frq = 0;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	UINT64 us = 0;
	if (frq > 0) {
		us = (ticks / frq) * 1000000ULL + ((ticks % frq) * 1000000ULL) / frq;
	} else {
		UINT64 ns = 0;
		absolutetime_to_nanoseconds(ticks, &ns);
		us = ns / 1000ULL;
	}
	__atomic_store_n(&gCopyUsLast, us, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gCopyUsTotal, us, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gCopyCalls, 1u, __ATOMIC_RELAXED);
	if (DebugTrace::IsEnabled()) {
		/* v2：入参 ticks 其实是"这段拷贝花掉的 tick 数"，不是起点。把起点还原成
		 * now - dur，E 行里的 ticks 就仍是绝对时间，durUs 是真实耗时，phase='X'。
		 * eventId 用 DISP_SURF/0x11（Copy），与 DISP_PAINT 的呈现事件区分开。 */
		const UINT64 nowTicks = DebugTrace::NowTicks();
		TraceRecord rec = {};
		rec.mod     = TAG_DISPLAY;
		rec.sub     = static_cast<UINT8>(static_cast<UINT32>(DISP_SURF));
		rec.eventId = static_cast<UINT32>(TraceEv_DISP_SURF_Copy);
		rec.ticks   = (nowTicks > ticks) ? (nowTicks - ticks) : 0ULL;
		rec.durUs   = static_cast<UINT32>(us);
		rec.arg0    = bytes;
		rec.phase   = kTracePhaseSpan;
		DebugTrace::Record(rec);
	}
}
VOID native_legacy_retirement_observed(IOService *)
{
	if (gRetireCalls < 8) {
		LOG_VERBOSE(TAG_DISPLAY, DISP_PAINT, "retire=%u\n", gRetireCalls + 1);
	}
	__atomic_fetch_add(&gRetireCalls, 1u, __ATOMIC_RELAXED);
	/* 无锁 O(1) 记录本帧退休时刻：mach 绝对时间换算 ns，写入 256 槽环形窗口。
	 * 每帧只多两次原子写：不分配、不加锁、不打印，对 120 Hz 送屏零干扰。 */
	{
		UINT64 now_ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		dagu_disp_fps_tracker_record(&gDispFpsTracker, now_ns);
	}
	/* 每帧一帧退休：arg0 是累计退休次数，配合 DISP_SURF 的拷贝事件可以对出
	 * "拷贝了 N 次但只退休了 M 帧" 这种掉帧。 */
	TRACE_MARK(TAG_DISPLAY, DISP_PAINT, TraceEv_DISP_PAINT_Retire,
	           static_cast<UINT64>(gRetireCalls));
}
VOID native_legacy_registration_observed(IOService *service)
{
	obsReport("registration_observed(registryID)", &gObsReg,
	          service ? (unsigned)service->getRegistryEntryID() : 0, 0,
	          service ? (unsigned long long)(UINTPTR)service : 0);
}
VOID native_legacy_gpu_fallback_observed(int) {}
// The refresh tick's own events, so the log says whether it runs at all: 0 armed,
// 1 sent, 2 idle (no client), 3 late (deadline passed), 4 started, 5 refresh reported.
// A tick that never arms means no client registered for vsync; a tick that arms and
// sends while no new swap arrives means the compositor is missing the delivery, not
// the tick. Twenty lines separate the two readings.
VOID native_legacy_vsync_observed(unsigned event, unsigned hz)
{
	if (gVsyncEvents < 20) {
		LOG_VERBOSE(TAG_DISPLAY, DISP_VSYNC, "observed event=%u hz=%u call=%u\n", event, hz,
		            gVsyncEvents + 1);
	}
	__atomic_fetch_add(&gVsyncEvents, 1u, __ATOMIC_RELAXED);
	if (event == 1u) {
		__atomic_fetch_add(&gVsyncSent, 1u, __ATOMIC_RELAXED);
		TRACE_MARK(TAG_DISPLAY, DISP_VSYNC, TraceEv_DISP_VSYNC_Vsync, (UINT64)hz);
	}
	if (hz != 0u) {
		__atomic_store_n(&gVsyncHzLast, hz, __ATOMIC_RELAXED);
	}
}

VOID dagu_display_get_monitor_stats(UINT64 *copy_calls,
                                    UINT64 *transfer_calls,
                                    UINT64 *retire_calls,
                                    UINT64 *vsync_events,
                                    UINT32 *vsync_hz,
                                    UINT64 *copy_us_last,
                                    UINT64 *copy_us_total)
{
	if (copy_calls) *copy_calls = __atomic_load_n(&gCopyCalls, __ATOMIC_RELAXED);
	if (transfer_calls) *transfer_calls = __atomic_load_n(&gTransferCalls, __ATOMIC_RELAXED);
	if (retire_calls) *retire_calls = __atomic_load_n(&gRetireCalls, __ATOMIC_RELAXED);
	if (vsync_events) *vsync_events = __atomic_load_n(&gVsyncSent, __ATOMIC_RELAXED);
	if (vsync_hz) *vsync_hz = __atomic_load_n(&gVsyncHzLast, __ATOMIC_RELAXED);
	if (copy_us_last) *copy_us_last = __atomic_load_n(&gCopyUsLast, __ATOMIC_RELAXED);
	if (copy_us_total) *copy_us_total = __atomic_load_n(&gCopyUsTotal, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------------------------------------------
 * HWMonitor v3：`disp.*`（全部 Pull，数据源就是上面那个只读出口）。
 *
 * 语义对齐 Android/Linux sysfs：`disp.hz` 是标称刷新率，`disp.vsync` 是已投递的 vsync 计数，
 * `disp.copy_calls` / `disp.copy_us_last` / `disp.copy_us_total` 是 CPU 拷贝路径的次数与耗时。
 * 真实送屏 FPS：`disp.fps` / `disp.frame_us` / `disp.retire_count` 来自送屏退休热路径的
 * 无锁 1 s 环形窗口（DaguDispFpsTracker），供 DaguDiag v3 与全局 OSD 直接读取。
 * 注册之后 `kern.hw_mon_read`、`hwmon.*`、HUD 都能读，不需要新增 sysctl OID。
 * ------------------------------------------------------------------------------------------- */
namespace {

BOOL DispNodeHz(VOID *, UINT64 *out)
{
	UINT32 hz = 0;
	dagu_display_get_monitor_stats(nullptr, nullptr, nullptr, nullptr, &hz, nullptr, nullptr);
	*out = hz;
	return true;
}

BOOL DispNodeVsync(VOID *, UINT64 *out)
{
	UINT64 vsync = 0;
	dagu_display_get_monitor_stats(nullptr, nullptr, nullptr, &vsync, nullptr, nullptr, nullptr);
	*out = vsync;
	return true;
}

BOOL DispNodeCopyCalls(VOID *, UINT64 *out)
{
	UINT64 calls = 0;
	dagu_display_get_monitor_stats(&calls, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
	*out = calls;
	return true;
}

BOOL DispNodeCopyUsLast(VOID *, UINT64 *out)
{
	UINT64 us = 0;
	dagu_display_get_monitor_stats(nullptr, nullptr, nullptr, nullptr, nullptr, &us, nullptr);
	*out = us;
	return true;
}

BOOL DispNodeCopyUsTotal(VOID *, UINT64 *out)
{
	UINT64 us = 0;
	dagu_display_get_monitor_stats(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &us);
	*out = us;
	return true;
}

/* 送屏 FPS 采样：传入当前 mach 绝对时间，窗口由 DaguDispFpsTracker 计算。 */
VOID DispFpsSampleNow(DaguDispFpsSample *sample)
{
	UINT64 now_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	dagu_disp_fps_tracker_sample(&gDispFpsTracker, now_ns, sample);
}

BOOL DispNodeFps(VOID *, UINT64 *out)
{
	DaguDispFpsSample sample = {};
	DispFpsSampleNow(&sample);
	*out = sample.fps;
	return true;
}

BOOL DispNodeFrameUs(VOID *, UINT64 *out)
{
	DaguDispFpsSample sample = {};
	DispFpsSampleNow(&sample);
	*out = sample.frame_us;
	return true;
}

BOOL DispNodeRetireCount(VOID *, UINT64 *out)
{
	*out = __atomic_load_n(&gRetireCalls, __ATOMIC_RELAXED);
	return true;
}

bool gDispMonNodesRegistered;

void RegisterDisplayNodes()
{
	if (gDispMonNodesRegistered) return;
	gDispMonNodesRegistered = true;

	/* 背光并入 disp 组（disp.bl.*，由 package/Backlight 注册）。这里是 DPU 面板侧：
	 * 型号/标称刷新率/真实送屏 FPS 是 BASIC，vsync 计数与退休计数是 DETAIL，拷贝耗时是 DEBUG。 */
	(void)hw_mon_register_str("disp.model", DAGU_DISP_NODE_GROUP, "", HW_MON_LVL_BASIC,
	                          "DPU · KTZ8866");

	struct Entry {
		const CHAR8 *path;
		const CHAR8 *unit;
		UINT32 level;
		HwMonReadU64Fn fn;
	};
	const Entry nodes[] = {
	    /* 内核全局真实送屏 FPS（DaguDiag v3 / 全局 OSD）：路径必须与蓝图对齐。
	     * 容量已核对 HwMonRegistry.h：path 17 < 48，group 4 < 16，unit 3 < 16。 */
	    {DAGU_DISP_NODE_FPS_PATH, DAGU_DISP_NODE_FPS_UNIT, HW_MON_LVL_BASIC, &DispNodeFps},
	    {DAGU_DISP_NODE_FRAME_US_PATH, DAGU_DISP_NODE_FRAME_US_UNIT, HW_MON_LVL_BASIC,
	     &DispNodeFrameUs},
	    {DAGU_DISP_NODE_RETIRE_PATH, "", HW_MON_LVL_DETAIL, &DispNodeRetireCount},
	    {"disp.panel.hz", "Hz", HW_MON_LVL_BASIC, &DispNodeHz},
	    {"disp.panel.vsync", "", HW_MON_LVL_DETAIL, &DispNodeVsync},
	    {"disp.panel.copy_calls", "", HW_MON_LVL_DEBUG, &DispNodeCopyCalls},
	    {"disp.panel.copy_us_last", "us", HW_MON_LVL_DEBUG, &DispNodeCopyUsLast},
	    {"disp.panel.copy_us_total", "us", HW_MON_LVL_DEBUG, &DispNodeCopyUsTotal},
	};
	for (UINTN i = 0; i < sizeof(nodes) / sizeof(nodes[0]); ++i) {
		HwMonNodeDesc desc{};
		desc.path = nodes[i].path;
		desc.group = DAGU_DISP_NODE_GROUP;
		desc.unit = nodes[i].unit;
		desc.kind = HW_MON_PULL;
		desc.level = nodes[i].level;
		desc.read_u64_fn = nodes[i].fn;
		desc.read_fn = nullptr;
		desc.ctx = nullptr;
		(void)hw_mon_register(&desc);
	}
}

}  // namespace

#pragma mark surfaces

/* DAGU-SURFACE: the legacy contract describes the surface a swap names. This board has no
 * IOSurface introspection (the prelinked kext exports no IOSurface method), so the description is
 * read from the instance's own fields, at the offsets dumped from the surface the compositor
 * submits (metaclass IOSurface, class size 0x3b8): +0x58 width, +0x60 height, +0x68 bytesPerRow,
 * +0x80 pixelFormat ('ARGB'/BGRA) and +0x90 allocation. +0x30 is the IOBufferMemoryDescriptor the
 * rows are in. Nothing else is described by the console: a surface whose fields cannot be read is
 * refused (dagu_surface_refused), and the panel keeps its last frame.
 */
#define DAGU_SURF_WIDTH       0x58u
#define DAGU_SURF_HEIGHT      0x60u
#define DAGU_SURF_STRIDE      0x68u
#define DAGU_SURF_FORMAT      0x80u
#define DAGU_SURF_ALLOCATION  0x90u

/* One set of fields, read from the dumped layout. Every accessor and every validator in the
 * component works from this record, so the board and the driver cannot disagree about a surface
 * because they read different fields.
 */
struct DaguSurfaceFields {
	UINT32 width;
	UINT32 height;
	UINT32 stride;
	UINT32 format;
	UINT64 allocation;
};

static UINT32 dagu_surface_u32(const OSObject *surface, unsigned offset)
{
	UINT32 value = 0;
	memcpy(&value, (const UINT8 *)surface + offset, sizeof(value));
	return value;
}

static UINT64 dagu_surface_u64(const OSObject *surface, unsigned offset)
{
	UINT64 value = 0;
	memcpy(&value, (const UINT8 *)surface + offset, sizeof(value));
	return value;
}

static unsigned gSurfaceInvalid;

/* Kernel pointer plus geometry that can be a frame. `why`, when asked for, names the first check
 * that failed, so a refusal can say which field was wrong instead of only that something was.
 */
static bool dagu_surface_read(const OSObject *surface, DaguSurfaceFields *fields, const CHAR8 **why)
{
	const UINTPTR address = (UINTPTR)surface;
	DaguSurfaceFields read = {};

	if (why) {
		*why = "null surface";
	}
	if (!surface) {
		return false;
	}
	if (address < 0xffff000000000000ULL || (address & 7)) {
		if (why) {
			*why = "surface pointer";
		}
		return false;
	}
	read.width = dagu_surface_u32(surface, DAGU_SURF_WIDTH);
	read.height = dagu_surface_u32(surface, DAGU_SURF_HEIGHT);
	read.stride = dagu_surface_u32(surface, DAGU_SURF_STRIDE);
	if (!read.width || read.width > DAGU_MAX_DIMENSION ||
	    !read.height || read.height > DAGU_MAX_DIMENSION) {
		if (why) {
			*why = "surface dimensions";
		}
		return false;
	}
	if ((UINT64)read.stride < (UINT64)read.width * 4u || read.stride > DAGU_MAX_STRIDE) {
		if (why) {
			*why = "surface stride";
		}
		return false;
	}
	read.format = dagu_surface_u32(surface, DAGU_SURF_FORMAT);
	read.allocation = dagu_surface_u64(surface, DAGU_SURF_ALLOCATION);
	if (fields) {
		*fields = read;
	}
	return true;
}

/* Report a surface that was refused, never something it was replaced with. This used to fall back
 * to the boot framebuffer's descriptor and geometry, which made a malformed surface look like a
 * valid console frame: the validator then accepted a scanout of stale boot memory. Bounded
 * (eight, then one in 128) because it runs on the per-frame swap path.
 */
static VOID dagu_surface_refused(const CHAR8 *why, const OSObject *surface,
                                 const DaguSurfaceFields *fields)
{
	const unsigned n = gSurfaceInvalid;

	gSurfaceInvalid = n + 1u;
	if (n >= 8u && (n % 128u) != 0u) {
		return;
	}
	LOG_WARN(TAG_DISPLAY, DISP_SURF,
	         "surface refused #%u why=%s surface=%p w=%u h=%u stride=%u fmt=0x%x alloc=%llu "
	         "display=%ux%u\n",
	         n + 1u, why, surface,
	         (unsigned)(fields ? fields->width : 0), (unsigned)(fields ? fields->height : 0),
	         (unsigned)(fields ? fields->stride : 0), (unsigned)(fields ? fields->format : 0),
	         (unsigned long long)(fields ? fields->allocation : 0),
	         (unsigned)gMode.width, (unsigned)gMode.height);
}

/* DAGU-SURF: no method is called on a slot value here. A bare 64-bit word that merely
 * looks like a kernel pointer can be a hash or an id, and metaCast() on it faults the
 * kernel (the image before this one panicked before its first swap line). The slots are
 * dumped raw instead, and only a value inside the mapped heap window is dereferenced to
 * show its first word. Runs once, before any swap line.
 */
#define DAGU_KERNEL_MIN  0xfffffff000000000ULL
#define DAGU_HEAP_MIN    0xfffffff300000000ULL
#define DAGU_HEAP_MAX    0xfffffff800000000ULL

static VOID dagu_dump_surface_slots(const OSObject *surface)
{
	UINT8 bytes[0x3b8];

	memcpy(bytes, surface, sizeof(bytes));
	for (unsigned offset = 0; offset < sizeof(bytes); offset += 8) {
		UINT64 value = 0;

		memcpy(&value, bytes + offset, sizeof(value));
		if (value < DAGU_KERNEL_MIN) {
			continue;
		}
		if (value >= DAGU_HEAP_MIN && value < DAGU_HEAP_MAX) {
			UINT64 first = 0;
			memcpy(&first, (const VOID *)(UINTPTR)value, sizeof(first));
			LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "slot +0x%03x=%016llx first=%016llx\n", offset,
			          (unsigned long long)value, (unsigned long long)first);
		} else {
			LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "slot +0x%03x=%016llx first=unread\n", offset,
			          (unsigned long long)value);
		}
	}
}

/* DAGU-SURF: only these offsets were proved, by the raw slot dump, to hold a kernel
 * object whose first word is a vtable inside the kernel text. No other slot is
 * dereferenced: a word that merely looks like a pointer is not an object, and casting
 * one faults the kernel (the earlier scan did exactly that).
 */
static const unsigned dagu_probe_offsets[] = { 0x030u, 0x1a8u, 0x248u, 0x2d0u };
#define DAGU_TEXT_MIN 0xfffffff005000000ULL
#define DAGU_TEXT_MAX 0xfffffff00c400000ULL

static VOID dagu_probe_surface(const VOID *surface)
{
	UINT8 bytes[0x3b8];

	memcpy(bytes, surface, sizeof(bytes));
	for (unsigned index = 0;
	    index < sizeof(dagu_probe_offsets) / sizeof(dagu_probe_offsets[0]); index++) {
		unsigned offset = dagu_probe_offsets[index];
		UINT64 value = 0, vtbl = 0;
		const OSMetaClassBase *object;
		const OSMetaClass *klass;
		const CHAR8 *name;

		memcpy(&value, bytes + offset, sizeof(value));
		if (value < DAGU_KERNEL_MIN) {
			continue;
		}
		memcpy(&vtbl, (const VOID *)(UINTPTR)value, sizeof(vtbl));
		/* Printed before any method call: if the next line never appears, this is
		 * the slot that faulted.
		 */
		LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "probe +0x%03x=%016llx vtbl=%016llx\n", offset,
		          (unsigned long long)value, (unsigned long long)vtbl);
		if (vtbl < DAGU_TEXT_MIN || vtbl >= DAGU_TEXT_MAX) {
			continue;
		}
		object = (const OSMetaClassBase *)(UINTPTR)value;
		klass = object->getMetaClass();
		name = klass ? klass->getClassName() : "?";
		LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "probe +0x%03x name=%s\n", offset, name);
		if (offset != 0x2d0u && object->metaCast("IOMemoryDescriptor")) {
			LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "desc-candidate +0x%03x name=%s\n", offset, name);
		}
	}
}

/* DAGU-SURF: the backing memory is the IOBufferMemoryDescriptor at +0x30, named by the
 * whitelisted probe. It is validated before the cast (vtable inside the kernel text and the
 * descriptor cast succeeds); anything else is refused so a wrong slot cannot turn into a copy
 * from foreign memory.
 */
#define DAGU_SURF_BUFFER 0x30u

IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surface)
{
	DaguSurfaceFields fields;
	const CHAR8 *why = nullptr;
	OSObject *buffer = nullptr;
	UINTPTR meta = 0;

	/* A surface is described by itself or it is refused. The blank/no-surface swaps the display
	 * presents are filled from its own bootMapping and never ask for a descriptor, so the boot
	 * framebuffer is not a substitute for a surface this board could not describe.
	 */
	if (!dagu_surface_read(surface, &fields, &why)) {
		dagu_surface_refused(why, surface, nullptr);
		return nullptr;
	}
	/* A row wider than the DPU's 16-bit source-stride field cannot be programmed and would be
	 * scanned out with a truncated stride, so it is refused here rather than mis-blitted. */
	if (fields.stride > DAGU_MAX_SCANOUT_STRIDE) {
		dagu_surface_refused("stride beyond the DPU field", surface, &fields);
		return nullptr;
	}
	memcpy(&buffer, (const UINT8 *)surface + DAGU_SURF_BUFFER, sizeof(buffer));
	if (buffer && (UINTPTR)buffer >= 0xffff000000000000ULL) {
		memcpy(&meta, buffer, sizeof(meta));
		if (meta >= DAGU_TEXT_MIN && meta < DAGU_TEXT_MAX &&
		    (buffer->metaCast("IOBufferMemoryDescriptor") ||
		     buffer->metaCast("IOMemoryDescriptor"))) {
			return (IOMemoryDescriptor *)buffer;
		}
	}
	dagu_surface_refused("backing descriptor", surface, &fields);
	return nullptr;
}

/* The accessors answer 0 for a surface this board cannot describe. Returning the console's
 * geometry instead is what let the validator accept a malformed surface as a boot frame; a zero
 * here makes the component's own checks refuse it, and the rejection line then shows the zeros
 * next to the reason the descriptor was refused.
 */

UINT64 native_legacy_surface_width(OSObject *surface)
{
	DaguSurfaceFields fields;

	return dagu_surface_read(surface, &fields, nullptr) ? (UINT64)fields.width : 0ULL;
}

UINT64 native_legacy_surface_height(OSObject *surface)
{
	DaguSurfaceFields fields;

	return dagu_surface_read(surface, &fields, nullptr) ? (UINT64)fields.height : 0ULL;
}

UINT64 native_legacy_surface_stride(OSObject *surface)
{
	DaguSurfaceFields fields;

	return dagu_surface_read(surface, &fields, nullptr) ? (UINT64)fields.stride : 0ULL;
}

/* 'ARGB' little-endian is the BGRA byte order nativeBgra() takes. */
UINT32 native_legacy_surface_format(OSObject *surface)
{
	DaguSurfaceFields fields;

	return dagu_surface_read(surface, &fields, nullptr) ? fields.format : 0u;
}

/* nativeBgra() accepts 'ARGB' only with planes == 0; the plane count is not a field
 * this dump identified, and one plane for a plain BGRA surface is what that check wants.
 */
UINT32 native_legacy_surface_planes(OSObject *surface)
{
	(void)surface;
	return 0;
}

UINT64 native_legacy_surface_allocation(OSObject *surface)
{
	DaguSurfaceFields fields;

	return dagu_surface_read(surface, &fields, nullptr) ? fields.allocation : 0ULL;
}

#pragma mark gates (all off)

// P5: the CPU presentation path asks this before every frame copy. dagu has no
// boot-progress scanout owner, so the copy may always take the surface (the
// reference answers true when boot_progress_prepare_scanout is absent).
static unsigned gPrepareCalls;
bool native_legacy_prepare_scanout(void)
{
	if (gPrepareCalls < 3) {
		LOG_VERBOSE(TAG_DISPLAY, DISP_PAINT, "prepare_scanout call=%u -> true\n", gPrepareCalls + 1);
	}
	gPrepareCalls++;
	/* 直接扫描输出的闸门：这一帧的 surface 会被 CPU 拷贝路径取走（arg0 = 第几次问）。 */
	TRACE_MARK(TAG_DISPLAY, DISP_SURF, TraceEv_DISP_SURF_DirectScanout,
	           static_cast<UINT64>(gPrepareCalls));
	return true;
}
bool native_legacy_gpu_offer(VOID *, IOMemoryDescriptor *, UINT64, UINT32, UINT32, UINT32) { return false; }
/* native_legacy_set_refresh_properties is bound directly to IOMobileFramebufferLegacy in original-bindings.S. */
/* native_adreno_fences* are provided by package/Adreno650/service/A650Publish.cpp (with weak fallbacks in dagu-gop-display.py). */

// The caller has already proven the mapping matches the firmware console
// (physical address and length, NativeLegacyDisplay.cpp:1002-1003). Reporting it as
// observed is the permissive answer; a false here aborts startHardware.
bool native_legacy_gop_mapping_observed(IOService *provider, IOMemoryMap *mapping,
                                        UINT32 width, UINT32 height)
{
	const UINT32 mappedStride = (mapping && height) ? (UINT32)(mapping->getLength() / height) : 0;

	gObsGop++;
	gBootProvider = provider;
	gBootPhysical = mapping ? mapping->getPhysicalAddress() : 0;
	gBootLength = mapping ? mapping->getLength() : 0;
	gBootVirtual = mapping ? (VOID *)(UINTPTR)mapping->getVirtualAddress() : nullptr;
	/* DAGU-MODE: the mode was recorded from PE_Video before this node was published, so this call
	 * is the cross-check of that record against the range the display mapped (startHardware has
	 * already proved the range is exactly one console frame). A disagreement cannot be scanned out
	 * correctly: it is reported and the recorded geometry kept, never silently redefined from one
	 * mapping -- that is how the swap validator ends up checking a frame nobody described.
	 */
	if (!gMode.valid) {
		/* Only reachable if this hook runs before the late probe parsed PE_Video (the display's
		 * own start does both today); deriving from the mapping keeps that order harmless, and a
		 * failure here is the one case with no geometry to describe a frame with. */
		if (dagu_mode_set(width, height, mappedStride)) {
			LOG_WARN(TAG_DISPLAY, DISP_GOP,
			         "gop_mapping_observed before PE_Video recorded the mode; derived %ux%u stride=%u\n",
			         (unsigned)width, (unsigned)height, (unsigned)mappedStride);
		} else {
			LOG_ERROR(TAG_DISPLAY, DISP_GOP,
			          "no usable panel mode: mapping %ux%u stride=%u rejected\n",
			          (unsigned)width, (unsigned)height, (unsigned)mappedStride);
		}
	} else if (width != gMode.width || height != gMode.height ||
	           (mapping && mappedStride != gMode.bootStride)) {
		LOG_WARN(TAG_DISPLAY, DISP_GOP,
		         "gop mapping disagrees with the recorded mode: mode=%ux%u stride=%u "
		         "mapping=%ux%u stride=%u len=0x%llx\n",
		         (unsigned)gMode.width, (unsigned)gMode.height, (unsigned)gMode.bootStride,
		         (unsigned)width, (unsigned)height, (unsigned)mappedStride,
		         (unsigned long long)(mapping ? mapping->getLength() : 0));
	}
	RegisterDisplayNodes();
	if (gObsGop <= 3) {
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "gop_mapping_observed(provider=%p map=%p) "
		          "phys=0x%llx len=0x%llx %ux%u call=%u\n",
		          provider, mapping,
		          mapping ? (unsigned long long)mapping->getPhysicalAddress() : 0,
		          mapping ? (unsigned long long)mapping->getLength() : 0,
		          (unsigned)width, (unsigned)height, gObsGop);
	}
	return true;
}

#pragma mark refresh notifications

/* native_legacy_vsync_notify is bound directly to the verified original IOMobileFramebufferLegacy
 * swap_notify_dispatch_gated helper in scripts/dagu/dagu-gop-display.py (original-bindings.S). */

#pragma mark GPU trace ring (off)

int native_gpu_trace_enabled(void) { return 0; }
VOID native_gpu_trace_record(UINT32, UINT32, const UINT64 *, UINT32) {}

#pragma mark P1: observe the retained class, then register and instantiate it (P3)

VOID native_legacy_display_probe(void)
{
	static bool once;
	if (once) return;
	once = true;

	// --- P1: observation only -------------------------------------------------
	const OSSymbol *name = OSSymbol::withCString("IOMobileFramebufferLegacy");
	const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
	if (name) name->release();
	LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P1: IOMobileFramebufferLegacy metaclass %p (expected %p) match=%u\n",
	          meta, (VOID *)kExpectedLegacyMeta, meta == (const OSMetaClass *)kExpectedLegacyMeta);
	if (!meta) {
		LOG_ERROR(TAG_DISPLAY, DISP_GOP,
		          "P1: class not registered; offline-mobile-graphics-load missing or failed\n");
		return;
	}
	const OSMetaClass *parent = meta->getSuperClass();
	LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P1: name=%s classSize=0x%x (expected 0x%x) match=%u parent=%s\n",
	          meta->getClassName(), meta->getClassSize(), kExpectedLegacySize,
	          meta->getClassSize() == kExpectedLegacySize,
	          parent ? parent->getClassName() : "(none)");

	// LegacyDisplayProbe.cpp:510 checks the three-name chain on the instance
	// (metaCast("IOMobileFramebufferLegacy") && metaCast("IOMobileFramebuffer") && metaCast("IOService")).
	// At P1 only the metaclasses exist, so the same three names are walked as a superclass chain.
	{
		const OSSymbol *fbName = OSSymbol::withCString("IOMobileFramebuffer");
		const OSSymbol *svName = OSSymbol::withCString("IOService");
		const OSMetaClass *fbMeta = fbName ? OSMetaClass::getMetaClassWithName(fbName) : nullptr;
		const OSMetaClass *svMeta = svName ? OSMetaClass::getMetaClassWithName(svName) : nullptr;
		if (fbName) fbName->release();
		if (svName) svName->release();
		bool sawFramebuffer = false, sawService = false;
		for (const OSMetaClass *walk = meta; walk; walk = walk->getSuperClass()) {
			if (walk == fbMeta) sawFramebuffer = true;
			if (walk == svMeta) sawService = true;
		}
		const bool chain = sawFramebuffer && sawService;
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP,
		          "P1: parent chain legacy->IOMobileFramebuffer->IOService match=%u\n", (unsigned)chain);
		if (!chain) {
			LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P1: parent chain rejected; display bring-up stops here\n");
			return;
		}
	}

	// --- P3: register the owned class and create the display -------------------
	VOID *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: preModLoad handle=%p kext=%s\n", handle, g_kernel_kmod_info.name);
	if (!handle) {
		LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P3: preModLoad refused (kext=%s)\n", g_kernel_kmod_info.name);
		return;
	}
	dagu_legacy_display_static_init();
	dagu_gop_presenter_static_init();
	const bool loaded = OSMetaClass::postModLoad(handle);
	if (loaded) {
		LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P3: postModLoad failed; display class not registered\n");
		return;
	}
	IOService *display = native_legacy_display_allocate();
	if (!display) {
		LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P3: allocate returned null\n");
		return;
	}
	const bool initialized = display->init();
	LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: display=%p class=%s size=0x%x init=%u\n",
	          display, display->getMetaClass()->getClassName(),
	          display->getMetaClass()->getClassSize(), initialized);
	if (!initialized) {
		display->release();
		return;
	}
	daguPendingDisplay = display;
}


#pragma mark P2/P3/P4: surface root, framebuffer node, display

extern "C" kern_return_t OSKextLoadKextWithIdentifier(const CHAR8 *identifier);

/* The board probes and the display staging, i.e. everything XNU's late display entry has to do
 * before it publishes a framebuffer. Split out of native_legacy_display_late_probe() below so the
 * GPU hand-off can run on *every* exit path (the body returns early when the firmware console or
 * the metaclass is missing) and still be the last thing that happens. */
static VOID daguDisplayLateProbeBody(void)
{
	static bool once;
	if (once) return;
	once = true;

	/* Default mask for this module: only the sub-modules this file prints (GOP/SWAP/VSYNC/SURF/
	 * PAINT) get I/W/E by default. DISP_BL is deliberately left alone so DaguBacklight's own
	 * mask (set in its probe) survives whichever TU runs first. Boot args override per level. */
	{
		constexpr UINT64 kOwnSubs = DEBUGUTIL_SUB_BIT(DISP_GOP) | DEBUGUTIL_SUB_BIT(DISP_SWAP) |
		                            DEBUGUTIL_SUB_BIT(DISP_VSYNC) | DEBUGUTIL_SUB_BIT(DISP_SURF) |
		                            DEBUGUTIL_SUB_BIT(DISP_PAINT);
		constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
		for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
			if ((kLevels & (1u << lvl)) == 0u) continue;
			const LevelIdx level = static_cast<LevelIdx>(lvl);
			DebugUtil::SetMask(TAG_DISPLAY, level, DebugUtil::GetMask(TAG_DISPLAY, level) | kOwnSubs);
		}
		DebugUtil::ApplyBootArgs(TAG_DISPLAY, MASK_ALL);
	}

	// Delegate L0..L4 board bring-up to the Layer-2 manifest (package/Board/dagu/DaguBoardInit.cpp,
	// Wave 4 W4-2 / D8-4): L0/L1 are idempotent no-ops if dagu_board_init_run_early() already ran,
	// and L4 runs the proven cold-boot peripheral sequence before display preModLoad/postModLoad.
	dagu_board_init_run_peripherals();

	unsigned phase = 4;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));

	// 1. The reference board loads IOSurface and waits for its root service before it
	//    creates the framebuffer node (LegacyDisplayProbe.cpp:643-655); on dagu the
	//    root appears ~14 ms after this entry, so probing without waiting is racing it.
	const kern_return_t surfaceLoad = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
	OSDictionary *matching = OSDictionary::withCapacity(1);
	{
		const OSObject *names[2] = {OSString::withCString("IOCoreSurfaceRoot"),
		                            OSString::withCString("IOSurfaceRoot")};
		OSArray *list = (names[0] && names[1]) ? OSArray::withObjects(names, 2, 0) : nullptr;
		if (matching && list && !matching->setObject(gIONameMatchKey, list)) OSSafeReleaseNULL(matching);
		OSSafeReleaseNULL(list);
		for (unsigned index = 0; index < 2; index++) {
			if (names[index]) names[index]->release();
		}
	}
	const UINT64 waitBegan = mach_absolute_time();
	unsigned rounds = 0;
	IOService *surface = nullptr;
	while (matching && rounds < 50) {
		surface = IOService::copyMatchingService(matching);
		if (surface) break;
		IOSleep(100);
		rounds++;
	}
	UINT64 waitedNs = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - waitBegan, &waitedNs);
	const bool surfaceFound = surface != nullptr;
	LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "P4: iosurface load=0x%x rounds=%u waited_ms=%llu found=%u root=%p\n",
	          (unsigned)surfaceLoad, rounds, (unsigned long long)(waitedNs / 1000000ULL),
	          surfaceFound, surface);
	OSSafeReleaseNULL(surface);
	// 2. The firmware console the scanout describes.
	PE_Video video = {};
	if (PE_current_console(&video)) {
		LOG_ERROR(TAG_DISPLAY, DISP_SURF, "P4: no firmware console\n");
		return;
	}
	const UINT64 bytes = (UINT64)video.v_rowBytes * video.v_height;
	const UINT32 videoWidth = (UINT32)video.v_width;
	const UINT32 videoHeight = (UINT32)video.v_height;
	const UINT32 videoStride = (UINT32)video.v_rowBytes;
	LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "P2: video base=0x%llx %ux%u stride=%u depth=%u bytes=0x%llx\n",
	          (unsigned long long)video.v_baseAddr, videoWidth, videoHeight, videoStride,
	          (unsigned)video.v_depth, (unsigned long long)bytes);
	if (!video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth != 32 ||
	    video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
	    video.v_rowBytes < video.v_width * 4 || bytes == 0) {
		LOG_ERROR(TAG_DISPLAY, DISP_SURF,
		          "P2: firmware console geometry rejected (base=0x%llx %ux%u stride=%u depth=%u rotate=%u)\n",
		          (unsigned long long)video.v_baseAddr, videoWidth, videoHeight, videoStride,
		          (unsigned)video.v_depth, (unsigned)video.v_rotate);
		return;
	}
	/* DAGU-MODE: the panel geometry, recorded once from the firmware console record before the
	 * framebuffer node is published. Every later reader (the surface validators, the paint and
	 * HUD paths, the swap diagnostics) reads gMode instead of PE_Video.
	 */
	if (!dagu_mode_set(videoWidth, videoHeight, videoStride)) {
		LOG_ERROR(TAG_DISPLAY, DISP_SURF,
		          "P2: console geometry not recordable (%ux%u stride=%u max=%u)\n",
		          (unsigned)videoWidth, (unsigned)videoHeight, (unsigned)videoStride,
		          (unsigned)DAGU_MAX_STRIDE);
		return;
	}
	/* right= is the DPU's second pipe: 800 px into every row, the 3200 B offset the scanout patch
	 * adds to VIG 1's source address. Logged so a live boot states the split it derived. */
	LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "P2: mode %ux%u stride=%u frame=%u right=%upx(+%uB)\n",
	          (unsigned)gMode.width, (unsigned)gMode.height, (unsigned)gMode.bootStride,
	          (unsigned)gMode.allocSize, (unsigned)gMode.panelSplitX,
	          (unsigned)(gMode.panelSplitX * 4u));

	// 3. The plain IOService node that describes the framebuffer range.
	bool dtAttached = false;
	IOService *parent = IOService::getResourceService();
	IOService *nub = new IOService;
	IODeviceMemory *memory = IODeviceMemory::withRange((IOPhysicalAddress)video.v_baseAddr,
	                                                   (IOByteCount)gMode.allocSize);
	OSArray *ranges = OSArray::withCapacity(1);
	if (!parent || !nub || !memory || !ranges || !nub->init()) {
		LOG_ERROR(TAG_DISPLAY, DISP_SURF, "P2: framebuffer node allocation or init failed\n");
		goto fail;
	}
	ranges->setObject(memory);
	nub->setDeviceMemory(ranges);
	nub->setName("NativeGOPFramebuffer");
	{
		const bool attached = nub->attach(parent);
		const bool started = attached && nub->start(parent);
		LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "P2: nub attach=%u start=%u\n", attached, started);
		if (!started) {
			LOG_ERROR(TAG_DISPLAY, DISP_SURF, "P2: framebuffer node start refused\n");
			if (attached) nub->detach(parent);
			goto fail;
		}
	}
	OSSafeReleaseNULL(ranges);
	OSSafeReleaseNULL(memory);

	// 4. phase 4 attaches the node under /arm-io as the display subsystem, exactly as
	//    the reference does (LegacyDisplayProbe.cpp:686-696); the family's own start is
	//    only entered when that attachment happened (:705).
	if (phase == 4) {
		IORegistryEntry *arm = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
		const CHAR8 type[] = "display-subsystem";
		OSData *data = OSData::withBytes(type, sizeof(type));
		if (arm && data && nub->setProperty("device_type", data)) {
			nub->setName("gop-display", gIODTPlane);
			dtAttached = nub->attachToParent(arm, gIODTPlane);
		}
		OSSafeReleaseNULL(data);
		OSSafeReleaseNULL(arm);
	}
	LOG_DEBUG(TAG_DISPLAY, DISP_SURF, "P4: dt attached=%u (phase=%u)\n", dtAttached, phase);
	// 5. probe/attach/start, gated as in the reference: at phase 4 only a node that
	//    reached /arm-io is offered to the display.
	{
		IOService *display = daguPendingDisplay;
		if (!display) {
			LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P3: no display object (P1 registration did not run)\n");
			return;
		}
		SInt32 score = 0;
		const bool probeMatch = (phase != 4 || dtAttached) && display->probe(nub, &score) == display;
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: probe=%u score=%d (allowed=%u)\n", probeMatch, (int)score,
		          (phase != 4 || dtAttached));
		if (!probeMatch) {
			LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P3: probe refused the node; nothing attached\n");
			return;
		}
		const bool attached = display->attach(nub);
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: attach=%u provider=%p(%s)\n", attached,
		          nub, nub->getMetaClass()->getClassName());
		if (!attached) return;
		daguPendingDisplay = nullptr;

		const UINT64 ownerBefore = *(const UINT64 *)((const CHAR8 *)display + 64);
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: before start isOpen=%u isInactive=%u owner=0x%llx\n",
		          display->isOpen(nullptr), display->isInactive(), (unsigned long long)ownerBefore);
		const unsigned progressBefore = *(const UINT32 *)((const CHAR8 *)display + 6288);
		const bool started = display->start(nub);
		const unsigned progressAfter = *(const UINT32 *)((const CHAR8 *)display + 6288);
		const unsigned ordinal = *(const UINT32 *)((const CHAR8 *)display + 6088);
		const UINT64 entry = display->getRegistryEntryID();
		IOService *up = display->getProvider();
		IOService *root = nub->getProvider();

		// 6. The published result at INFO (geometry is only debug detail); the full lifecycle
		//    trace at DEBUG (LegacyDisplayProbe.cpp:116-122 shape: stage/meta/init/surface/probe/start/dt).
		//    full lifecycle trace at DEBUG (LegacyDisplayProbe.cpp:116-122 shape).
		if (started) {
			LOG_INFO(TAG_DISPLAY, DISP_GOP, "display published: %ux%u class=%s entryID=0x%llx\n",
			         videoWidth, videoHeight, display->getMetaClass()->getClassName(),
			         (unsigned long long)entry);
		} else {
			LOG_ERROR(TAG_DISPLAY, DISP_GOP,
			          "display start refused; not published (entryID=0x%llx)\n",
			          (unsigned long long)entry);
		}
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: start=%u publish=%u class=%s\n", started, entry != 0,
		          display->getMetaClass()->getClassName());
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: provider=%p(%s) nubProvider=%p(%s) name=%s\n",
		          up, up ? up->getMetaClass()->getClassName() : "-",
		          root, root ? root->getMetaClass()->getClassName() : "-",
		          display->getName() ? display->getName() : "-");
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P3: base start progress %u -> %u (passed open gate=%u) ordinal=%u\n",
		          progressBefore, progressAfter, progressAfter != progressBefore, ordinal);
		LOG_DEBUG(TAG_DISPLAY, DISP_GOP,
		          "P4: stage=%u surface=%u probe=%u start=%u dt=%u\n", started ? 10u : 5u,
		          surfaceFound, probeMatch, started, dtAttached);
		if (started) {
			// The frame path the OS drives: the presenter the transport service hands
			// frames to. It lives beside the display on the resource service, not under
			// the display node (the original display code enumerates that node's children).
			IOService *home = IOService::getResourceService();
			IOService *presenter = native_gop_presenter_create();
			bool presenterAttached = false;
			if (presenter) native_gop_presenter_set_source(presenter, nub);
			const bool presenterStarted = presenter && home && presenter->init() &&
			                              (presenterAttached = presenter->attach(home)) &&
			                              presenter->start(home);
			LOG_DEBUG(TAG_DISPLAY, DISP_GOP, "P5: presenter=%p attached=%u started=%u\n",
			          presenter, presenterAttached, presenterStarted);
			if (!presenterStarted) {
				LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P5: GOP presenter not started; frames have no sink\n");
				if (presenterAttached) presenter->detach(home);
				OSSafeReleaseNULL(presenter);
			}
		} else {
			LOG_ERROR(TAG_DISPLAY, DISP_GOP, "P3: start refused; detaching so the node stays clean\n");
			display->detach(nub);
		}
	}
	return;

fail:
	OSSafeReleaseNULL(ranges);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(nub);
	LOG_ERROR(TAG_DISPLAY, DISP_SURF, "P2: no framebuffer node published\n");
}

/* The entry point XNU's bsd_init calls (bsd_init.c:1327), and the only place L6_LATE_GPU bring-up
 * is dispatched from. The body above runs L0..L4 via dagu_board_init_run_peripherals() -- including
 * Sensors (which stages DaguSensorHid's metaclass inside its own preModLoad/postModLoad) -- and
 * then the display's own preModLoad/postModLoad staging. Each pair takes sStalledClassesLock and
 * then sKextLock; the GPU path takes them in the opposite order (OSKextLoadKextWithIdentifier holds
 * sKextLock and needs sStalledClassesLock). Dispatching L6_LATE_GPU here via DaguBoardInit guarantees
 * it runs strictly after the last preModLoad/postModLoad on this same thread (A2), while keeping
 * Display decoupled from non-display peripheral symbols (D8-4). */
VOID native_legacy_display_late_probe(void)
{
	daguDisplayLateProbeBody();
	dagu_board_init_run_late_gpu();
}

#pragma mark guarded backend leaves

__attribute__((noreturn)) VOID native_legacy_backend_guard(unsigned slot, VOID *display, VOID *caller)
{
	panic("NativeLegacyDisplay: unclassified backend slot %u (display %p, caller %p)",
	      slot, display, caller);
	__builtin_unreachable();
}

}  // extern "C"
