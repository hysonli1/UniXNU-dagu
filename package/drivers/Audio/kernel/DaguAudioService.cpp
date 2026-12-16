/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M2 Audio Phase D: the IOKit service ("DaguAudio") and its user client ("DaguAudioUserClient")
 * that back the CoreAudio AudioServerPlugIn half of dagu's audio stack (Xiaomi Pad 6, SM8250-AC).
 *
 * What each object does, and nothing else:
 *
 *   DaguAudio::publish    dagu_audio_stream_init() (shared 4 KiB control page + the stereo S16LE
 *                         output ring, ticks_per_frame_q32 from the real timebase), then a plain
 *                         IOService: init -> setName(DAGU_AUDIO_CLASS) ->
 *                         NativeSandboxGrantProcess = dagu_syshook_sandbox_clients(SYSHOOK_ROLE_AUDIO)
 *                         (iPadOS 17 profile: "audiomxd,mediaserverd") ->
 *                         IOUserClientClass "DaguAudioUserClient" -> attach(getPlatform()) ->
 *                         start -> registerService(). The plug-in does
 *                         IOServiceMatching("DaguAudio") + IOServiceOpen(0), and the sandbox grant is
 *                         what lets audiomxd/mediaserverd open it at all.
 *
 *   DaguAudioUserClient  clientMemoryForType hands out the shared descriptors the streaming engine
 *                         owns (0/1, DAGU_AUDIO_MEM_*: control page, output ring); externalMethod
 *                         takes selectors 0..3 (start/stop) straight to
 *                         dagu_audio_stream_request() and selector 4 (the 19.2 MHz host clock) to
 *                         setHostClock(). clientClose() stops whatever is running and terminates.
 *
 * The host-clock patch (DAGU_AUDIO_SEL_SET_HOST_CLOCK) is why the service exists at all: CoreAudio
 * assumes Apple's 24 MHz mach_absolute_time, SM8250 runs at 19.2 MHz, so an unpatched plug-in paces
 * its IO cycles 25% long and audio stutters. The caller passes the virtual address of the
 * 24000000.0 double in its dyld shared cache; this file proves that address is the real thing with
 * six independent checks and only then rewrites those 8 bytes to the kernel's true clock:
 *
 *   1. owning task is non-null                     (fTask, kept from initWithTask)
 *   2. address is 8-byte aligned                   (a double word, not a byte offset)
 *   3. address >= 0x180000000                      (bottom of the 64-bit user VA band)
 *   4. address <  0x400000000                      (top of it; nothing outside is reachable anyway)
 *   5. withAddressRange(8, kIODirectionOut, task)->prepare() succeeds and copyin() of the same 8
 *      bytes succeeds -- the page is mapped, readable and the copy is the value userland sees
 *   6. pmap_find_pa(get_task_pmap(task)) lands inside the kernel's DRAM window covered by
 *      phystokv (outside it phystokv panics), the kernel alias re-reads exactly `seen`, and `seen`
 *      is either Apple's 24000000.0 bit pattern or already the target (idempotent re-patch); only
 *      then the word is written once, followed by `dsb sy`.
 *
 * The IEEE-754 word is assembled with integer shifts only: no floating point instruction ever runs
 * in this kernel (the FP/SIMD unit is not ours on a kernel thread here), and no `double` value is
 * loaded or stored -- only its 64-bit encoding.
 *
 * Registration is the dagu early-boot contract, not the v11 staging one: both metaclasses are
 * registered from this TU's single __DATA,__mod_init_func slot (8 bytes,
 * __GLOBAL__sub_I_DaguAudioService.cpp) during XNU's single-threaded early boot, exactly like
 * package/Sensors/hub/DaguPowerSource.cpp. There is no preModLoad/postModLoad anywhere -- calling
 * that from a runtime thread is the AB-BA deadlock against OSKext::load() that killed v11.
 * scripts/dagu/dagu-audio-hal.py builds this TU into its own archive (libDaguAudioHal.a, force
 * loaded) and gates the slot size, the initializer symbol, the absent staging API and the exported
 * publish entry.
 *
 * D-019: the body uses only the types.h spellings (the UINT/INT families, UINTN, BOOL, VOID,
 * CHAR8). The only foreign types are the IOKit virtual-function signatures (`UInt32`,
 * `IOOptionBits`, `IOExternalMethodArguments`, `IOReturn`, `task_t`) and the two XNU pmap symbols,
 * each marked where it appears. All logging goes through DebugUtil v2 with TAG_AUDIO / AUDIO_HAL;
 * no kprintf,
 * no IOLog, and no `volatile ++` (every counter is a plain read-modify-write on one thread). */
#include "types.h"
#include "DaguAudioService.h"
#include "../board/DaguAudioAbi.h"
#include "../dsp/DaguAudioStream.h"
#include "debug/DebugUtil.h"
/* OS-coupled sandbox policy (package/_SysHook): the HAL owner list is a profile of the OS, not a
 * constant of this service. force-loaded into the kernel, so a strong reference always resolves. */
#include "core/SysHook/SysHook.h"

/* The include set of the sibling audio service on this XNU (refs/.../J716fAudioService.cpp): these
 * six are what declare IOService/IOUserClient/IOExternalMethodArguments, copyin(),
 * get_task_pmap() and clock_timebase_info(). Adding <kern/task.h> here would risk a second,
 * differently spelled pmap prototype, so it stays out. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>

/* XNU pmap/phystokv symbols: arm/pmap.h is deliberately not included (it is a kernel-internal
 * header, and this archive only needs these four). D-019 exception: the *declarations* use the
 * kernel's own ABI -- on arm64 UINTN/vm_offset_t and UINT64/paddr_t/uint64_t are the same types, so
 * each prototype below is byte-for-byte the one in arm/pmap.h. */
extern "C" UINTN phystokv(UINT64 pa);                        /* vm_offset_t phystokv(paddr_t) */
extern "C" UINT64 pmap_find_pa(void *pmap, UINT64 va);       /* uint64_t pmap_find_pa(pmap_t, va) */
extern "C" UINT64 gPhysBase;   /* start of the DRAM window phystokv is a linear alias of */
extern "C" UINT64 gPhysSize;   /* its size; a page outside it has no kernel alias (phystokv panics) */

namespace {

/* ---- selectors, as UINT32 so they compare against the uint32_t selector without sign games ---- */
constexpr UINT32 kSelStopIn = static_cast<UINT32>(DAGU_AUDIO_SEL_STOP_IN);       /* 3: last request */
constexpr UINT32 kSelSetHostClock = static_cast<UINT32>(DAGU_AUDIO_SEL_SET_HOST_CLOCK); /* 4 */

/* ---- the one address band a 24000000.0 double can live in: CoreAudio's dyld shared cache ---- */
constexpr UINT64 kHostClockVaMin = 0x180000000ULL;
constexpr UINT64 kHostClockVaMax = 0x400000000ULL;
constexpr UINT64 kHostClockBytes = 8ULL;                    /* one IEEE-754 double */
constexpr UINT64 kAppleHostClock24MhzBits = 0x4176E36000000000ULL; /* 24000000.0 */

/* ---- publish state: 0 not tried, 1 in flight, 2 published, 3 failed (final for the boot) ---- */
constexpr UINT32 kStateNotTried = 0u;
constexpr UINT32 kStateInFlight = 1u;
constexpr UINT32 kStatePublished = 2u;
constexpr UINT32 kStateFailed = 3u;

volatile UINT32 gPublishState = kStateNotTried;
volatile UINT32 gClientOpens = 0u;

/* Only this sub-module's bits, read back first: the probe and the amp collector own the other
 * TAG_AUDIO sub-bits and must keep whatever mask they set (same shape as DaguPowerSource). */
VOID OpenLogMasks(VOID)
{
    constexpr UINT64 kOwn = DEBUGUTIL_SUB_BIT(AUDIO_HAL);
    constexpr UINT32 kLevels = MASK_I | MASK_W | MASK_E;
    for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
        if ((kLevels & (1u << lvl)) == 0u) {
            continue;
        }
        const LevelIdx level = static_cast<LevelIdx>(lvl);
        DebugUtil::SetMask(TAG_AUDIO, level, DebugUtil::GetMask(TAG_AUDIO, level) | kOwn);
    }
    DebugUtil::ApplyBootArgs(TAG_AUDIO, MASK_ALL);
}

/* The real mach_absolute_time rate in Hz. On arm64 iOS that is the timebase clock (24 MHz on Apple
 * silicon, 19.2 MHz on SM8250): ns = ticks * numer / denom, so ticks per second = 1e9 * denom /
 * numer. FALSE when the timebase is not usable, and the patch then refuses to run. */
BOOL HostClockHz(UINT64 *hz)
{
    if (hz == nullptr) {
        return FALSE;
    }
    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    if (tb.numer == 0u || tb.denom == 0u) {
        return FALSE;
    }
    *hz = (1000000000ULL * static_cast<UINT64>(tb.denom)) / static_cast<UINT64>(tb.numer);
    return (*hz != 0ULL) ? TRUE : FALSE;
}

/* The 64-bit IEEE-754 encoding of the integer `hz`, assembled with shifts only (no FPU).
 * hz is an exact integer: 19.2 MHz = 0x124F800, 24 MHz = 0x16E3600, both < 2^53, so the encoding is
 * exact -- exponent 1023 + floor(log2 hz) and a 52-bit fraction. Bit 52 of hz << (52 - top) is the
 * implicit leading one and must be masked off; 0 means "not representable" and stops the patch. */
UINT64 HostClockBits(UINT64 hz)
{
    if (hz == 0ULL) {
        return 0ULL;
    }
    const UINT32 top = 63u - static_cast<UINT32>(__builtin_clzll(hz));
    if (top > 52u) {
        return 0ULL;
    }
    const UINT64 significand = hz << (52u - top);
    return ((static_cast<UINT64>(1023u + top) << 52) | (significand & ((1ULL << 52) - 1ULL)));
}

/* One failed publish, logged once: the state machine treats it as final for the boot, because a
 * missing metaclass or a missing streaming engine does not appear later. */
VOID PublishFailed(const CHAR8 *reason, INT32 rc)
{
    gPublishState = kStateFailed;
    LOG_ERROR(TAG_AUDIO, AUDIO_HAL,
              "DaguAudio publish failed: %s (rc=%d); no HAL service this boot\n", reason, rc);
}

} // namespace

/* ------------------------------------------------------------------------------------------- */
/* DaguAudioUserClient                                                                          */
/* ------------------------------------------------------------------------------------------- */

class DaguAudio final : public IOService {
    OSDeclareDefaultStructors(DaguAudio)
public:
    bool start(IOService *provider) override;
};

class DaguAudioUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(DaguAudioUserClient)
public:
    /* IOKit virtual-function signature exception (D-019): `bool`, `task_t`, `UInt32`,
     * `OSDictionary`, `IOOptionBits`, `IOReturn` and `uint32_t` are the vtable's own types and
     * cannot be respelled without changing the override; `bool` appears only as those two
     * vtable return types. Everything else uses the types.h spellings. */
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    using IOUserClient::clientMemoryForType;   /* the base class also has an OSSharedPtr overload */
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
private:
    /* Selector 4: patch the caller's 24000000.0 constant to the real 19.2 MHz, with the six checks
     * documented at the top of this file. Always records the outcome in DaguAudioDiag. */
    IOReturn setHostClock(task_t task, UINT64 address);

    task_t fTask = nullptr;   /* borrowed: valid for the lifetime of this client (no retain) */
};

OSDefineMetaClassAndStructors(DaguAudio, IOService)
OSDefineMetaClassAndStructors(DaguAudioUserClient, IOUserClient)

bool DaguAudio::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    LOG_INFO(TAG_AUDIO, AUDIO_HAL, "%s started, user client class DaguAudioUserClient\n",
             DAGU_AUDIO_CLASS);
    return true;
}

bool DaguAudioUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    fTask = owningTask;
    gClientOpens = gClientOpens + 1u;
    LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "client open (task=%p, type=0x%x), opens=%u\n",
              reinterpret_cast<void *>(owningTask), static_cast<UINT32>(type),
              static_cast<UINT32>(gClientOpens));
    return true;
}

IOReturn DaguAudioUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                  IOMemoryDescriptor **memory)
{
    if (memory == nullptr) {
        return kIOReturnBadArgument;
    }
    *memory = nullptr;

    IOMemoryDescriptor *descriptor = dagu_audio_stream_memory(static_cast<UINT32>(type));
    if (descriptor == nullptr) {
        /* Memory type 2 (input ring) is legitimately absent in Phase D; anything else is a client
         * asking for a page that does not exist. */
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "clientMemoryForType type=%u: not published\n",
                  static_cast<UINT32>(type));
        return kIOReturnUnsupported;
    }

    /* The control page and both rings are normal memory written by both sides, so the mapping must
     * keep the default cached attributes: a client-chosen write-combine/uncached view of the same
     * physical page would be a mismatched-attribute alias (undefined on arm64) and could hand the
     * kernel a stale anchor that the HAL just wrote. Only the cache bits are cleared; the client
     * keeps kIOMapAnywhere and friends. */
    if (options != nullptr) {
        *options &= ~static_cast<IOOptionBits>(kIOMapCacheMask);
    }
    descriptor->retain();   /* IOUserClient consumes the reference we hand back */
    *memory = descriptor;
    LOG_VERBOSE(TAG_AUDIO, AUDIO_HAL, "clientMemoryForType type=%u bytes=%llu\n",
                static_cast<UINT32>(type),
                static_cast<unsigned long long>(descriptor->getLength()));
    return kIOReturnSuccess;
}

IOReturn DaguAudioUserClient::clientClose()
{
    /* Whatever the plug-in left running stops here before the connection goes away; the streaming
     * engine owns the thread and the shared page, so it outlives this client. */
    dagu_audio_stream_client_closed();
    LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "client close (task=%p)\n",
              reinterpret_cast<void *>(fTask));
    fTask = nullptr;
    terminate();
    return kIOReturnSuccess;
}

IOReturn DaguAudioUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *dispatch,
                                             OSObject *target, void *reference)
{
    (void)dispatch;
    (void)target;
    (void)reference;
    if (args == nullptr) {
        return kIOReturnBadArgument;
    }

    if (static_cast<UINT32>(selector) == kSelSetHostClock) {
        /* Exactly one scalar in, no structure: anything else is not the ABI the plug-in sends. */
        if (args->scalarInputCount != 1u || args->structureInputSize != 0u ||
            args->scalarInput == nullptr) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL,
                     "selector %u: expected 1 scalar and no structure (scalars=%u struct=%llu)\n",
                     static_cast<UINT32>(selector),
                     static_cast<UINT32>(args->scalarInputCount),
                     static_cast<unsigned long long>(args->structureInputSize));
            return kIOReturnBadArgument;
        }
        const UINT64 address = static_cast<UINT64>(args->scalarInput[0]);
        const IOReturn result = setHostClock(fTask, address);
        if (result != kIOReturnSuccess) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx -> 0x%x (host clock unchanged)\n",
                     static_cast<unsigned long long>(address), static_cast<UINT32>(result));
        } else {
            LOG_INFO(TAG_AUDIO, AUDIO_HAL,
                     "host clock patched at 0x%llx: CoreAudio now paces at the real timebase\n",
                     static_cast<unsigned long long>(address));
        }
        return result;
    }

    if (static_cast<UINT32>(selector) <= kSelStopIn) {
        /* 0..3 are argument-free: start/stop out/in. */
        if (args->scalarInputCount != 0u || args->structureInputSize != 0u) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "selector %u: expected no arguments\n",
                     static_cast<UINT32>(selector));
            return kIOReturnBadArgument;
        }
        const INT32 rc = dagu_audio_stream_request(static_cast<UINT32>(selector));
        if (rc != 0) {
            LOG_WARN(TAG_AUDIO, AUDIO_HAL, "selector %u: stream refused (rc=%d)\n",
                     static_cast<UINT32>(selector), rc);
            return kIOReturnNotReady;
        }
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "selector %u accepted\n", static_cast<UINT32>(selector));
        return kIOReturnSuccess;
    }

    LOG_WARN(TAG_AUDIO, AUDIO_HAL, "selector %u not supported\n", static_cast<UINT32>(selector));
    return kIOReturnBadArgument;
}

IOReturn DaguAudioUserClient::setHostClock(task_t task, UINT64 address)
{
    UINT64 hz = 0ULL;
    const BOOL haveHz = HostClockHz(&hz);
    const UINT64 bits = haveHz ? HostClockBits(hz) : 0ULL;
    IOReturn result = kIOReturnBadArgument;

    /* Check 1: there is an owning task to map the address in. */
    if (task == nullptr) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: no owning task\n",
                  static_cast<unsigned long long>(address));
        dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(kIOReturnBadArgument), hz);
        return kIOReturnBadArgument;
    }
    /* Check 2: an 8-byte aligned double, not a byte in the middle of one. */
    if ((address & (kHostClockBytes - 1ULL)) != 0ULL) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: not 8-byte aligned\n",
                  static_cast<unsigned long long>(address));
        dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(kIOReturnBadArgument), hz);
        return kIOReturnBadArgument;
    }
    /* Checks 3 and 4: the 64-bit user VA band a shared-cache constant can come from. Both ends are
     * inclusive/exclusive exactly as in the reference: [0x180000000, 0x400000000). */
    if (address < kHostClockVaMin || address >= kHostClockVaMax) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL,
                  "setHostClock 0x%llx: outside [0x%llx,0x%llx)\n",
                  static_cast<unsigned long long>(address),
                  static_cast<unsigned long long>(kHostClockVaMin),
                  static_cast<unsigned long long>(kHostClockVaMax));
        dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(kIOReturnBadArgument), hz);
        return kIOReturnBadArgument;
    }
    /* Check 5a: a descriptor for exactly those 8 bytes of that task's address space. prepare() is
     * what makes the page resident and the pmap lookup below meaningful. */
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(address), static_cast<mach_vm_size_t>(kHostClockBytes),
        kIODirectionOut, task);
    if (memory == nullptr) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: no memory descriptor\n",
                  static_cast<unsigned long long>(address));
        dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(kIOReturnNoMemory), hz);
        return kIOReturnNoMemory;
    }
    result = memory->prepare();
    if (result != kIOReturnSuccess) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: prepare 0x%x\n",
                  static_cast<unsigned long long>(address), static_cast<UINT32>(result));
        memory->release();
        dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(result), hz);
        return result;
    }
    /* Check 5b: the 8 bytes are readable *in the caller's map*. `seen` becomes the value the
     * patched page has to still hold at check 6, so a page that changed under us is refused. */
    UINT64 seen = 0ULL;
    if (copyin(static_cast<user_addr_t>(address), &seen, kHostClockBytes) != 0) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: copyin refused\n",
                  static_cast<unsigned long long>(address));
        memory->complete();
        memory->release();
        dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(kIOReturnNotReadable), hz);
        return kIOReturnNotReadable;
    }
    /* Check 6: physical page inside the DRAM window phystokv aliases, kernel alias re-reads exactly
     * what userland sees, and the value is 24000000.0 or already the target (a re-patch is a no-op).
     * Only then is the word rewritten, followed by dsb sy -- and there is no cache maintenance to do
     * because both mappings are normal, cacheable memory of the same physical page. */
    const UINT64 pa = pmap_find_pa(get_task_pmap(task), address);
    result = kIOReturnUnsupported;
    if (pa == 0ULL || pa < gPhysBase || (pa - gPhysBase) >= gPhysSize ||
        (pa & (kHostClockBytes - 1ULL)) != 0ULL) {
        LOG_ERROR(TAG_AUDIO, AUDIO_HAL,
                  "setHostClock 0x%llx: pa 0x%llx has no DRAM alias (base 0x%llx size 0x%llx)\n",
                  static_cast<unsigned long long>(address),
                  static_cast<unsigned long long>(pa),
                  static_cast<unsigned long long>(gPhysBase),
                  static_cast<unsigned long long>(gPhysSize));
    } else {
        volatile UINT64 *const value = reinterpret_cast<volatile UINT64 *>(phystokv(pa));
        if (value == nullptr) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: phystokv(0x%llx) = null\n",
                      static_cast<unsigned long long>(address),
                      static_cast<unsigned long long>(pa));
        } else if (bits == 0ULL) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL,
                      "setHostClock 0x%llx: timebase unusable (hz=%llu)\n",
                      static_cast<unsigned long long>(address),
                      static_cast<unsigned long long>(hz));
        } else if (*value != seen) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL,
                      "setHostClock 0x%llx: alias 0x%llx != userland 0x%llx\n",
                      static_cast<unsigned long long>(address),
                      static_cast<unsigned long long>(*value),
                      static_cast<unsigned long long>(seen));
        } else if (seen != kAppleHostClock24MhzBits && seen != bits) {
            LOG_ERROR(TAG_AUDIO, AUDIO_HAL,
                      "setHostClock 0x%llx: 0x%llx is neither 24 MHz nor %llu Hz\n",
                      static_cast<unsigned long long>(address),
                      static_cast<unsigned long long>(seen),
                      static_cast<unsigned long long>(hz));
        } else {
            *value = bits;
            __asm__ volatile("dsb sy" ::: "memory");
            result = kIOReturnSuccess;
            LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "setHostClock 0x%llx: 0x%llx -> 0x%llx (%llu Hz)\n",
                      static_cast<unsigned long long>(address),
                      static_cast<unsigned long long>(seen),
                      static_cast<unsigned long long>(bits),
                      static_cast<unsigned long long>(hz));
        }
    }
    memory->complete();
    memory->release();
    dagu_audio_stream_set_host_clock_diag(static_cast<INT32>(result), hz);
    return result;
}

/* ------------------------------------------------------------------------------------------- */
/* publish                                                                                      */
/* ------------------------------------------------------------------------------------------- */

extern "C" VOID dagu_audio_service_publish(VOID)
{
    OpenLogMasks();

    /* Idempotent: only the first caller moves the state off kStateNotTried. The entry points are the
     * board glue at boot and the `audio.hal` console command, both on a normal kernel thread, so a
     * plain flag is enough (same contract DaguPowerSource uses). */
    if (gPublishState != kStateNotTried) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_HAL, "publish: state %u, nothing to do\n",
                  static_cast<UINT32>(gPublishState));
        return;
    }
    gPublishState = kStateInFlight;

    /* The streaming engine first: the user client hands out its descriptors, and the HAL maps them
     * as soon as it opens the service. */
    const INT32 streamRc = dagu_audio_stream_init();
    if (streamRc != 0) {
        PublishFailed("dagu_audio_stream_init", streamRc);
        return;
    }

    IOService *const platform = IOService::getPlatform();
    if (platform == nullptr) {
        PublishFailed("IOService::getPlatform() is null", 0);
        return;
    }

    DaguAudio *const service = OSTypeAlloc(DaguAudio);
    if (service == nullptr) {
        PublishFailed("OSTypeAlloc(DaguAudio)", 0);
        return;
    }
    if (!service->init()) {
        service->release();
        PublishFailed("init()", 0);
        return;
    }

    /* The properties must be in place before registerService(): the plug-in reads IOUserClientClass
     * when it calls IOServiceOpen, and the sandbox grant is checked by the user-client machinery. */
    service->setName(DAGU_AUDIO_CLASS);
    const CHAR8 *sandboxClients = dagu_syshook_sandbox_clients(SYSHOOK_ROLE_AUDIO);
    if (sandboxClients != nullptr) {
        service->setProperty("NativeSandboxGrantProcess", sandboxClients);
    }
    service->setProperty("IOUserClientClass", "DaguAudioUserClient");

    if (!service->attach(platform)) {
        service->release();
        PublishFailed("attach(getPlatform())", 0);
        return;
    }
    if (!service->start(platform)) {
        service->detach(platform);
        service->release();
        PublishFailed("start(getPlatform())", 0);
        return;
    }
    service->registerService();

    gPublishState = kStatePublished;
    LOG_INFO(TAG_AUDIO, AUDIO_HAL,
             "DaguAudio published (stream_rc=%d, client=DaguAudioUserClient, sandbox=audiomxd,"
             "mediaserverd)\n", streamRc);
    /* The platform attachment holds the reference from here on; freeing on a failed path above is
     * what keeps this a single-instance publish. */
    service->release();
}

extern "C" BOOL dagu_audio_service_published(VOID)
{
    return (gPublishState == kStatePublished) ? TRUE : FALSE;
}

extern "C" UINT32 dagu_audio_service_client_opens(VOID)
{
    return static_cast<UINT32>(gClientOpens);
}
