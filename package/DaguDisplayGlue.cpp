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
// purpose, instead of by a module initializer (see build-gop-display-dagu.py).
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
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

// Bound by build-gop-display-dagu.py: __ZN25IOMobileFramebufferLegacy10gMetaClassE.
static const uintptr_t kExpectedLegacyMeta = 0xfffffff006b35940ULL;
static const unsigned kExpectedLegacySize = 0x18a0;

// The kernel's own kmod record, and the display class initializer the late staging
// deliberately moved out of __DATA,__mod_init_func.
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void dagu_legacy_display_static_init(void)
    __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);

static IOService *daguPendingDisplay;

extern "C" {

#pragma mark observation hooks

// The component calls these on every lifecycle step and every failure branch, so
// printing them is how this board finds out which line of startDisplay() refused.
// Each hook prints its first three calls and keeps a total, and the failed start
// prints all totals at once (see native_legacy_display_late_probe).
static unsigned gObsGop, gObsPm, gObsReg, gObsStage;

static void obsReport(const char *label, unsigned *count, unsigned a, unsigned b,
                      unsigned long long c)
{
	(*count)++;
	if (*count <= 3) {
		kprintf("DAGU-DISPLAY OBS: %s(a=%u b=0x%x c=0x%llx call=%u)\n",
		        label, a, b, c, *count);
	}
}

void native_legacy_swap_stage(unsigned stage)
{
	obsReport("swap_stage", &gObsStage, stage, 0, 0);
}

void native_legacy_client_enter(task_t, uint32_t) {}
void native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
	kprintf("DAGU-DISPLAY OBS: client_observed(ret=0x%x client=%p)\n", (unsigned)status, client);
}

void native_legacy_pm_observed(unsigned step, IOReturn status, unsigned long ordinal)
{
	obsReport("pm_observed(step status ordinal)", &gObsPm, step, (unsigned)status,
	          (unsigned long long)ordinal);
}
void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
void native_legacy_swap_validation_observed(bool, unsigned, const void *, const void *) {}
void native_legacy_surface_rejected(uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t) {}
void native_legacy_transfer_observed(IOReturn, const void *, uint64_t) {}
void native_legacy_copy_timing_observed(uint64_t, uint64_t) {}
void native_legacy_retirement_observed(IOService *) {}
void native_legacy_registration_observed(IOService *service)
{
	obsReport("registration_observed(registryID)", &gObsReg,
	          service ? (unsigned)service->getRegistryEntryID() : 0, 0,
	          service ? (unsigned long long)(uintptr_t)service : 0);
}
void native_legacy_gpu_fallback_observed(int) {}
void native_legacy_vsync_observed(unsigned, unsigned) {}

#pragma mark surfaces (nothing is described, so no swap validates)

IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *) { return nullptr; }
uint64_t native_legacy_surface_width(OSObject *) { return 0; }
uint64_t native_legacy_surface_height(OSObject *) { return 0; }
uint64_t native_legacy_surface_stride(OSObject *) { return 0; }
uint64_t native_legacy_surface_allocation(OSObject *) { return 0; }
uint32_t native_legacy_surface_format(OSObject *) { return 0; }
uint32_t native_legacy_surface_planes(OSObject *) { return 0; }

#pragma mark gates (all off)

bool native_legacy_prepare_scanout(void) { return false; }
bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t) { return false; }
bool native_legacy_set_refresh_properties(void *) { return false; }
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }

// The caller has already proven the mapping matches the firmware console
// (physical address and length, NativeLegacyDisplay.cpp:1002-1003). Reporting it as
// observed is the permissive answer; a false here aborts startHardware.
bool native_legacy_gop_mapping_observed(IOService *provider, IOMemoryMap *mapping,
                                        uint32_t width, uint32_t height)
{
	gObsGop++;
	if (gObsGop <= 3) {
		kprintf("DAGU-DISPLAY OBS: gop_mapping_observed(provider=%p map=%p) "
		        "phys=0x%llx len=0x%llx %ux%u call=%u\n",
		        provider, mapping,
		        mapping ? (unsigned long long)mapping->getPhysicalAddress() : 0,
		        mapping ? (unsigned long long)mapping->getLength() : 0,
		        (unsigned)width, (unsigned)height, gObsGop);
	}
	return true;
}

#pragma mark refresh notifications (no tick yet)

void native_legacy_vsync_notify(void *, uint64_t, uint64_t, uint64_t) {}

#pragma mark GPU trace ring (off)

int native_gpu_trace_enabled(void) { return 0; }
void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}

#pragma mark P1: observe the retained class, then register and instantiate it (P3)

void native_legacy_display_probe(void)
{
	static bool once;
	if (once) return;
	once = true;

	// --- P1: observation only -------------------------------------------------
	const OSSymbol *name = OSSymbol::withCString("IOMobileFramebufferLegacy");
	const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
	if (name) name->release();
	kprintf("DAGU-DISPLAY P1: IOMobileFramebufferLegacy metaclass %p (expected %p) match=%u\n",
	        meta, (void *)kExpectedLegacyMeta, meta == (const OSMetaClass *)kExpectedLegacyMeta);
	if (!meta) {
		kprintf("DAGU-DISPLAY P1: class not registered; offline-mobile-graphics-load missing or failed\n");
		return;
	}
	kprintf("DAGU-DISPLAY P1: name=%s classSize=0x%x (expected 0x%x) match=%u\n",
	        meta->getClassName(), meta->getClassSize(), kExpectedLegacySize,
	        meta->getClassSize() == kExpectedLegacySize);
	const OSMetaClass *parent = meta->getSuperClass();
	kprintf("DAGU-DISPLAY P1: parent=%s parentSize=0x%x\n",
	        parent ? parent->getClassName() : "(none)", parent ? parent->getClassSize() : 0);

	// --- P3: register the owned class and create the display -------------------
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	kprintf("DAGU-DISPLAY P3: preModLoad handle=%p kext=%s\n", handle, g_kernel_kmod_info.name);
	if (!handle) return;
	dagu_legacy_display_static_init();
	const bool loaded = OSMetaClass::postModLoad(handle);
	kprintf("DAGU-DISPLAY P3: own initializer run, postModLoad failed=%u\n", loaded);
	if (loaded) return;
	IOService *display = native_legacy_display_allocate();
	if (!display) {
		kprintf("DAGU-DISPLAY P3: allocate returned null\n");
		return;
	}
	const bool initialized = display->init();
	kprintf("DAGU-DISPLAY P3: display=%p class=%s size=0x%x init=%u\n",
	        display, display->getMetaClass()->getClassName(),
	        display->getMetaClass()->getClassSize(), initialized);
	if (!initialized) {
		display->release();
		return;
	}
	daguPendingDisplay = display;
}

#pragma mark P2/P3: framebuffer node, then the display on it

void native_legacy_display_late_probe(void)
{
	static bool once;
	if (once) return;
	once = true;

	PE_Video video = {};
	if (PE_current_console(&video)) {
		kprintf("DAGU-DISPLAY P2: no firmware console\n");
		return;
	}
	const uint64_t bytes = (uint64_t)video.v_rowBytes * video.v_height;
	// v_display is what startHardware turns into `primary` (NativeLegacyDisplay.cpp:1009),
	// and startDisplay's power block refuses to run unless the display is primary
	// (:534), so it has to be on the record.
	kprintf("DAGU-DISPLAY P2: video base=0x%llx %ux%u stride=%u depth=%u rotate=%u "
	        "v_display=%u bytes=0x%llx\n",
	        (unsigned long long)video.v_baseAddr, (unsigned)video.v_width, (unsigned)video.v_height,
	        (unsigned)video.v_rowBytes, (unsigned)video.v_depth, (unsigned)video.v_rotate,
	        (unsigned)video.v_display, (unsigned long long)bytes);
	if (!video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth != 32 ||
	    video.v_rotate || video.v_width > 16384 || video.v_height > 16384 ||
	    video.v_rowBytes < video.v_width * 4 || bytes == 0) {
		kprintf("DAGU-DISPLAY P2: firmware console geometry rejected\n");
		return;
	}

	IOService *parent = IOService::getResourceService();
	IOService *nub = new IOService;
	IODeviceMemory *memory = IODeviceMemory::withRange((IOPhysicalAddress)video.v_baseAddr,
	                                                   (IOByteCount)bytes);
	OSArray *ranges = OSArray::withCapacity(1);
	kprintf("DAGU-DISPLAY P2: parent=%p nub=%p memory=%p ranges=%p\n", parent, nub, memory, ranges);
	if (!parent || !nub || !memory || !ranges || !nub->init()) {
		kprintf("DAGU-DISPLAY P2: allocation or init failed\n");
		goto fail;
	}
	{
		ranges->setObject(memory);
		nub->setDeviceMemory(ranges);
		nub->setName("NativeGOPFramebuffer");
		const bool attached = nub->attach(parent);
		const bool started = attached && nub->start(parent);
		kprintf("DAGU-DISPLAY P2: nub attach=%u start=%u\n", attached, started);
		if (!started) {
			if (attached) nub->detach(parent);
			goto fail;
		}
	}
	OSSafeReleaseNULL(ranges);
	OSSafeReleaseNULL(memory);

	// --- P3: put the display on the framebuffer node and let it publish --------
	{
		IOService *display = daguPendingDisplay;
		if (!display) {
			kprintf("DAGU-DISPLAY P3: no display object (P1 registration did not run)\n");
			return;
		}
		SInt32 score = 0;
		IOService *probed = display->probe(nub, &score);
		kprintf("DAGU-DISPLAY P3: probe=%p self=%p score=%d\n", probed, display, (int)score);
		if (probed != display) {
			kprintf("DAGU-DISPLAY P3: probe refused the node; nothing attached\n");
			return;
		}
		const bool attached = display->attach(nub);
		kprintf("DAGU-DISPLAY P3: attach=%u provider=%p(%s)\n", attached,
		        nub, nub->getMetaClass()->getClassName());
		if (!attached) {
			kprintf("DAGU-DISPLAY P3: attach failed; display kept unreferenced\n");
			return;
		}
		daguPendingDisplay = nullptr;
		// Diagnostic: the parent start's only provider gate is this->open(provider)
		// (IOMobileFramebufferLegacy::start, 0xfffffff005787380), and IOService::open
		// fails when the service already has an owner, is inactive, or the arbitration
		// lock refuses. __owner is the IOService field at +64 (IOService::handleOpen,
		// 0xfffffff00bed6da4 `ldr x2,[x0,#64]`), so it can be read without symbols.
		const uint64_t ownerBefore = *(const uint64_t *)((const char *)display + 64);
		kprintf("DAGU-DISPLAY P3: before start isOpen=%u isInactive=%u providerOpen=%u owner=0x%llx\n",
		        display->isOpen(nullptr), display->isInactive(), nub->isOpen(nullptr),
		        (unsigned long long)ownerBefore);
		const bool selfopen = display->open(nub);
		kprintf("DAGU-DISPLAY P3: selfopen=%u owner-after-open=0x%llx\n", selfopen,
		        (unsigned long long)*(const uint64_t *)((const char *)display + 64));
		if (selfopen) display->close(nub);
		kprintf("DAGU-DISPLAY P3: after self close isOpen=%u owner=0x%llx (start follows)\n",
		        display->isOpen(nullptr),
		        (unsigned long long)*(const uint64_t *)((const char *)display + 64));
		// Reproduce the parent's call shape: it never writes x2/x3, so options/arg are
		// whatever the caller's log veneer left there. If a dirty options value still
		// opens, options are not what refuses the parent (IOService::handleOpen only
		// looks at options in its `__owner != NULL` branch).
		const unsigned dirtyOptions[] = {0x1u, 0xdeadbeefu, 0xffffffffu};
		for (unsigned index = 0; index < 3; index++) {
			const bool dirty = display->open(nub, dirtyOptions[index], (void *)0x1);
			kprintf("DAGU-DISPLAY P3: open(options=0x%x)=%u\n", dirtyOptions[index], dirty);
			if (dirty) display->close(nub);
		}
		// The base start writes its progress into the object: this+6288 (counter
		// incremented right after the open gate, 0xfffffff0057873ec) and this+6088
		// (first gate result, 0xfffffff005787434). Comparing before/after tells how far
		// it got even though it returns only false.
		const unsigned progressBefore = *(const uint32_t *)((const char *)display + 6288);
		const bool started = display->start(nub);
		const unsigned progressAfter = *(const uint32_t *)((const char *)display + 6288);
		const unsigned modeCount = *(const uint32_t *)((const char *)display + 6088);
		kprintf("DAGU-DISPLAY P3: base start progress %u -> %u (passed open gate=%u) "
		        "modeCount=%u flag6298=%u\n",
		        progressBefore, progressAfter, progressAfter != progressBefore, modeCount,
		        (unsigned)*(const unsigned char *)((const char *)display + 6298));
		const uint64_t entry = display->getRegistryEntryID();
		IOService *up = display->getProvider();
		IOService *root = nub->getProvider();
		kprintf("DAGU-DISPLAY P3: start=%u publish=%u entryID=0x%llx class=%s\n",
		        started, entry != 0, (unsigned long long)entry,
		        display->getMetaClass()->getClassName());
		kprintf("DAGU-DISPLAY P3: provider=%p(%s) nubProvider=%p(%s) name=%s\n",
		        up, up ? up->getMetaClass()->getClassName() : "-",
		        root, root ? root->getMetaClass()->getClassName() : "-",
		        display->getName() ? display->getName() : "-");
		if (!started) {
			kprintf("DAGU-DISPLAY P3: start refused; detaching so the node stays clean\n");
			// Which hook fired tells the branch: no gop/pm at all means the original
			// start failed before its first observer; gop without pm means it stopped
			// right after startHardware; pm means startDisplay's power block decided.
			kprintf("DAGU-DISPLAY P3: totals gop=%u pm=%u registration=%u swap_stage=%u\n",
			        gObsGop, gObsPm, gObsReg, gObsStage);
			display->detach(nub);
		}
	}
	return;

fail:
	OSSafeReleaseNULL(ranges);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(nub);
	kprintf("DAGU-DISPLAY P2: no framebuffer node published\n");
}

#pragma mark guarded backend leaves

__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *display, void *caller)
{
	panic("NativeLegacyDisplay: unclassified backend slot %u (display %p, caller %p)",
	      slot, display, caller);
	__builtin_unreachable();
}

}  // extern "C"
