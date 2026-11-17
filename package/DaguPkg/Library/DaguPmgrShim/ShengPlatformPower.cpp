//
// Minimal PMGR shim for a non-Apple platform.
//
// The target AMFI waits for a service called "ApplePMGRNub" and then reads one register
// through it. On Apple silicon that service is the real power manager; on this Qualcomm
// part no such hardware exists, so the boot always ends in "AMFI: No PMGR root".
//
// Step one only: publish a service with that class name so the match can succeed and see
// what the boot does next. The provider object AMFI dereferences at nub+0x88, and the two
// register methods it dispatches through it (vtable slots 321 and 324), are not modelled yet.
//
#include <IOKit/IOService.h>

// Weak definition: ArmCpu.cpp declares this as weak_import but assigns to it,
// which requires a definition with storage. Without this the kernel link fails
// with undefined symbol on fresh UniXNU/ checkouts.
extern "C" void (*arm64_platform_sleep_hook)(int) __attribute__((weak)) = nullptr;

class ApplePMGRNub : public IOService {
    OSDeclareDefaultStructors(ApplePMGRNub)
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(ApplePMGRNub, IOService)

bool ApplePMGRNub::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    registerService();
    return true;
}

void ApplePMGRNub::stop(IOService *provider)
{
    IOService::stop(provider);
}

// Called from the patched bsd_init before AMFI runs.
extern "C" void sheng_pmgr_run(void)
{
    ApplePMGRNub *nub = new ApplePMGRNub;
    if (nub == nullptr) {
        return;
    }
    if (!nub->init()) {
        nub->release();
        return;
    }
    nub->registerService();
}
