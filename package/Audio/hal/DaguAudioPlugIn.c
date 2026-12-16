// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built-in CoreAudio AudioServerPlugIn for dagu (Xiaomi Pad 6, SM8250-AC):
//   - Stereo 48 kHz output, mixed into the shared ring the kernel drains to the four
//     CS35L41 speakers over the tertiary TDM (package/Media/Audio/dsp).
// Connects to kernel IOService "DaguAudio" (shared ABI package/Media/Audio/board/DaguAudioAbi.h),
// maps the control page and the stereo output ring, patches CoreAudio's 24 MHz host-clock
// constant to SM8250's 19.2 MHz timer, and exposes:
//   1: Plug-in, 2: Device ("dagu Speakers"), 3: Output Stream, 5: Output Volume.
//
// Phase D is output only. The mono input ring is Phase E: the HAL publishes the input stream
// (object 4) only when the kernel says the ring exists (control->in_channels != 0) *and*
// clientMemoryForType(2) actually maps. A Phase D kernel therefore produces no empty
// "Microphone" object in Sound settings, and the plug-in still connects when the kernel
// simply does not implement memory type 2 yet. This is the one behavioural difference from
// the j716f reference, which hard-fails connectService() if the input ring is missing.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <TargetConditionals.h>
#include <dlfcn.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>

#include "DaguAudioAbi.h"

/* CFPlugInFactories key in hal/Info.plist; scripts/dagu/userland/build-dagu-media-audio-hal.py asserts the
 * two stay byte-for-byte in sync. */
#define DAGU_AUDIO_FACTORY_UUID "D8A6C3E4-5B27-4F19-9C8A-71F2B0E4D6A3"

enum {
    kPlugIn = kAudioObjectPlugInObject,
    kDevice = 2,
    kOutStream = 3,
    kInStream = 4,
    kVolume = 5,
};

#define kPlugInBundleID "org.unixnu.dagu.audio"
#define kDeviceUID "org.unixnu.dagu.audio.device"
#define kModelUID "org.unixnu.dagu.audio.model"
#define kDeviceName "dagu Speakers"
#define kModelName "Xiaomi Pad 5 Pro 12.4 Speakers"

static const Float64 kRate = DAGU_AUDIO_SAMPLE_RATE;
static const UINT32 kZeroPeriod = DAGU_AUDIO_RING_FRAMES;

static UINT64 gZeroOrigin, gZeroSeed;
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static io_connect_t gConnect;
static DaguAudioControl *gControl;
static INT16 *gOut, *gIn;
static BOOL gInAvailable;
static UINT32 gIoUsers;
static Float32 gVolume = 0.85f;
/* Gain actually applied by the mixer; ramped per sample towards outputGain() so a volume
 * change never steps the waveform (zipper noise). Reset to 0 on every 0->1 StartIO for a
 * pop-free fade-in. */
static Float32 gCurrentGain = 0.0f;
static Float64 gHostTicksPerFrame;

static void setHostClock(void);

static DaguAudioDiag *diagPage(void) {
    return gControl ? (DaguAudioDiag *)((UINT8 *)gControl + DAGU_AUDIO_DIAG_OFFSET) : NULL;
}

static DaguAudioTrace *tracePage(void) {
    return gControl ? (DaguAudioTrace *)((UINT8 *)gControl + DAGU_AUDIO_TRACE_OFFSET) : NULL;
}

/* IOService memory is described with mach_vm_* by the IOKit call itself (the one foreign type
 * family in this file; the D-019 UINT32/ADDRESS spellings cannot be passed to it). */
static int mapType(UINT32 type, void **out) {
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(gConnect, type, mach_task_self(), &address, &size, kIOMapAnywhere) !=
        kIOReturnSuccess) {
        return -1;
    }
    *out = (void *)(UINTPTR)address;
    return 0;
}

static void closeService(void) {
    if (gConnect) IOServiceClose(gConnect);
    gConnect = 0;
    gControl = NULL;
    gOut = NULL;
    gIn = NULL;
    gInAvailable = false;
}

static int connectService(void) {
    if (gControl) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(DAGU_AUDIO_CLASS));
    if (!service) return -1;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &gConnect);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) {
        gConnect = 0;
        return -1;
    }

    void *control = NULL;
    if (mapType(DAGU_AUDIO_MEM_CONTROL, &control)) {
        closeService();
        return -1;
    }
    DaguAudioControl *c = control;
    if (c->magic != DAGU_AUDIO_ABI_MAGIC || c->version != DAGU_AUDIO_ABI_VERSION) {
        closeService();
        return -1;
    }

    void *out = NULL;
    if (mapType(DAGU_AUDIO_MEM_OUT_RING, &out)) {
        closeService();
        return -1;
    }
    gControl = c;
    gOut = out;
    gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;

    /* Phase E: optional. Never fail the connection over a missing input ring. */
    void *in = NULL;
    if (c->in_channels == DAGU_AUDIO_IN_CHANNELS && mapType(DAGU_AUDIO_MEM_IN_RING, &in) == 0) {
        gIn = in;
    }
    gInAvailable = gIn != NULL;

    setHostClock();
    return 0;
}

static kern_return_t callService(UINT32 selector) {
    return gConnect ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;
}

static void setHostClock(void) {
    DaguAudioDiag *diag = diagPage();
    if (!diag) return;
#if TARGET_OS_OSX
    diag->host_clock_result = -2;
    return;
#else
    void *const signed_symbol = dlsym(RTLD_DEFAULT, "AudioGetHostClockFrequency");
#if __has_feature(ptrauth_calls)
    const UINTPTR symbol = (UINTPTR)ptrauth_strip(signed_symbol, ptrauth_key_function_pointer);
    Float64 (*frequency)(void) = (Float64 (*)(void))signed_symbol;
#else
    const UINTPTR symbol = (UINTPTR)signed_symbol & (((UINTPTR)1 << 47) - 1);
    Float64 (*frequency)(void) = (Float64 (*)(void))symbol;
#endif
    if (!symbol) {
        diag->host_clock_result = -1;
        return;
    }
    /* AudioGetHostClockFrequency() is a single adrp+ldr of a 24 MHz double in the dyld shared
     * cache; both instructions must agree or the address is not ours to patch. */
    const UINT32 *code = (const UINT32 *)symbol;
    const UINT32 adrp = code[0], ldr = code[1];
    if ((adrp & 0x9F000000u) != 0x90000000u || (ldr & 0xFFC00000u) != 0xFD400000u ||
        ((ldr >> 5) & 31u) != (adrp & 31u)) {
        diag->host_clock_result = -1;
        return;
    }
    INT64 page = (INT64)(((adrp >> 5) & 0x7FFFFu) << 2 | ((adrp >> 29) & 3u));
    if (page & (1 << 20)) page -= (1 << 21);
    const UINT64 address = (UINT64)(symbol & ~(UINTPTR)0xFFF) + (UINT64)(page << 12) +
                           ((ldr >> 10) & 0xFFFu) * 8u;
    const kern_return_t r = IOConnectCallScalarMethod(gConnect, DAGU_AUDIO_SEL_SET_HOST_CLOCK, &address, 1, NULL, NULL);
    diag->host_clock_result = r;
    diag->host_clock = (UINT32)frequency();
#endif
}

static AudioStreamBasicDescription streamFormat(UINT32 channels) {
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = kRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4u * channels;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 4u * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel = 32;
    return f;
}

#define REPLY(type, value)                                                    \
    do {                                                                      \
        if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
        *(type *)outData = (value);                                           \
        *outDataSize = sizeof(type);                                          \
        return 0;                                                             \
    } while (0)
#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))

static UINT32 latencyFrames(void) {
    if (!gControl) return 2u * DAGU_AUDIO_PERIOD_FRAMES;
    return gControl->lead_frames ? gControl->lead_frames : 2u * DAGU_AUDIO_PERIOD_FRAMES;
}

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);
static ULONG AddRef(void *self) { (void)self; return atomic_fetch_add(&gRefs, 1) + 1; }
static ULONG Release(void *self) {
    (void)self;
    UINT32 r = atomic_load(&gRefs);
    if (r) r = atomic_fetch_sub(&gRefs, 1) - 1;
    return r;
}

static void keepImageResident(void) {
    Dl_info info;
    if (!dladdr((const void *)&keepImageResident, &info) || !info.dli_fbase) return;
    const struct mach_header_64 *header = info.dli_fbase;
    if (header->magic != MH_MAGIC_64) return;
    INTN slide = 0;
    const struct load_command *cmd = (const struct load_command *)(header + 1);
    const struct load_command *first = cmd;
    for (UINT32 i = 0; i < header->ncmds; ++i, cmd = (const struct load_command *)((const UINT8 *)cmd + cmd->cmdsize)) {
        const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd;
        if (cmd->cmd == LC_SEGMENT_64 && !strcmp(seg->segname, "__TEXT")) {
            slide = (INTN)header - (INTN)seg->vmaddr;
        }
    }
    cmd = first;
    for (UINT32 i = 0; i < header->ncmds; ++i, cmd = (const struct load_command *)((const UINT8 *)cmd + cmd->cmdsize)) {
        const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd;
        if (cmd->cmd != LC_SEGMENT_64 || !seg->vmsize || !strcmp(seg->segname, "__LINKEDIT")) continue;
        (void)mlock((const void *)(UINTPTR)(seg->vmaddr + (UINT64)slide), (BYTES)seg->vmsize);
    }
}

/* Perceptually uniform linear-dB curve: every hardware step (-48 dB .. 0 dB) is an exact
 * 3.0 dB step on iPadOS, and scalar/dB stay exact mathematical inverses so a Control Center
 * read-back never moves the slider. */
static const Float32 kMinDb = -48.0f;
static Float32 toDb(Float32 scalar) {
    const Float32 s = scalar < 0.0f ? 0.0f : scalar > 1.0f ? 1.0f : scalar;
    return kMinDb * (1.0f - s);
}
static Float32 toScalar(Float32 db) {
    return db <= kMinDb ? 0.0f : db >= 0.0f ? 1.0f : 1.0f - (db / kMinDb);
}
static Float32 outputGain(void) {
    return gVolume <= 0.0f ? 0.0f : powf(10.0f, toDb(gVolume) / 20.0f);
}

/* One place publishes the gain so the physical volume keys, Control Center and the diag page
 * always agree; scalar and dB are exact inverses, so a read-back never moves the slider. */
static void publishVolume(void) {
    DaguAudioDiag *diag = diagPage();
    if (!diag) return;
    const Float32 v = gVolume < 0.0f ? 0.0f : gVolume > 1.0f ? 1.0f : gVolume;
    diag->volume_milli = (UINT32)(v * 1000.0f);
    diag->volume_scalar_milli = (UINT32)(v * 1000.0f);
    diag->volume_db_milli = (INT32)(toDb(v) * 1000.0f);
}

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    keepImageResident();
    gHost = host;
    pthread_mutex_lock(&gLock);
    const int connected = connectService();
    pthread_mutex_unlock(&gLock);
    os_log_error(OS_LOG_DEFAULT, "DaguAudio: loaded, service %{public}s", connected ? "not connected" : "connected");
    DaguAudioDiag *diag = diagPage();
    if (diag) {
        diag->loads += 1;
        if (!gControl->lead_frames) gControl->lead_frames = 2u * DAGU_AUDIO_PERIOD_FRAMES;
    }
    publishVolume();
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *o) {
    (void)d; (void)desc; (void)c; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) {
    (void)d; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a);
static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UINT32 *size);
static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
                                const void *q, UINT32 inDataSize, UINT32 *outDataSize, void *outData);

static void traceProp(AudioObjectID o, const AudioObjectPropertyAddress *a, UINT32 kind, OSStatus r) {
    DaguAudioTrace *tr = tracePage();
    if (!tr) return;
    const UINT32 info = ((UINT32)o << 24) | ((a->mScope >> 24) << 16) | kind | (r ? 2u : 0u);
    const UINT32 n = tr->count < DAGU_AUDIO_TRACE_SLOTS ? tr->count : DAGU_AUDIO_TRACE_SLOTS;
    for (UINT32 i = 0; i < n; ++i) {
        if (tr->entry[i][0] == a->mSelector && tr->entry[i][1] == info) return;
    }
    if (n < DAGU_AUDIO_TRACE_SLOTS) {
        tr->entry[n][0] = a->mSelector;
        tr->entry[n][1] = info;
        tr->count = n + 1;
    }
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)d; (void)pid;
    *out = (o == kVolume && (a->mSelector == kAudioLevelControlPropertyScalarValue ||
                             a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           ((o == kOutStream || (o == kInStream && gInAvailable)) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat ||
             a->mSelector == kAudioStreamPropertyPhysicalFormat ||
             a->mSelector == kAudioStreamPropertyIsActive)) ||
           (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus setProperty(AudioObjectID o, const AudioObjectPropertyAddress *a, UINT32 size, const void *data) {
    if (o == kVolume && size >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)data;
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) v = toScalar(v);
        else if (a->mSelector != kAudioLevelControlPropertyScalarValue) return kAudioHardwareUnknownPropertyError;
        gVolume = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        DaguAudioDiag *diag = diagPage();
        if (diag) {
            diag->volume_sets += 1;
            publishVolume();
        }
        if (gHost) {
            AudioObjectPropertyAddress changed[2] = {
                {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
            };
            gHost->PropertiesChanged(gHost, kVolume, 2, changed);
        }
        return 0;
    }
    if ((o == kOutStream || (o == kInStream && gInAvailable)) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = data;
        const UINT32 wantCh = (o == kOutStream) ? DAGU_AUDIO_OUT_CHANNELS : DAGU_AUDIO_IN_CHANNELS;
        return (size >= sizeof(*f) && f->mSampleRate == kRate && f->mChannelsPerFrame == wantCh)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (size >= sizeof(Float64) && *(const Float64 *)data == kRate)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kOutStream || (o == kInStream && gInAvailable)) && a->mSelector == kAudioStreamPropertyIsActive) {
        return size >= sizeof(UINT32) ? 0 : kAudioHardwareBadPropertySizeError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UINT32 qs, const void *q,
                                UINT32 size, const void *data) {
    (void)d; (void)pid; (void)qs; (void)q;
    const OSStatus r = setProperty(o, a, size, data);
    traceProp(o, a, 1, r);
    return r;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a) {
    UINT32 size = 0;
    return GetPropertyDataSize(d, o, pid, a, 0, NULL, &size) == 0;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UINT32 qs, const void *q, UINT32 *size) {
    UINT8 scratch[1024];
    UINT32 written = 0;
    OSStatus r = GetPropertyData(d, o, pid, a, qs, q, sizeof(scratch), &written, scratch);
    if (r == 0) *size = written;
    return r;
}

static UINT32 ownedObjects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *list) {
    UINT32 n = 0;
    if (o == kPlugIn) {
        list[n++] = kDevice;
    } else if (o == kDevice) {
        if (scope != kAudioObjectPropertyScopeInput) list[n++] = kOutStream;
        if (gInAvailable && scope != kAudioObjectPropertyScopeOutput) list[n++] = kInStream;
        if (scope != kAudioObjectPropertyScopeInput) list[n++] = kVolume;
    }
    return n;
}

static OSStatus propertyData(AudioObjectID o, const AudioObjectPropertyAddress *a, UINT32 qs, const void *q,
                             UINT32 inDataSize, UINT32 *outDataSize, void *outData) {
    const AudioObjectPropertySelector s = a->mSelector;
    if (o == kInStream && !gInAvailable) return kAudioHardwareBadObjectError;
    if (o <= kVolume &&
        (s == kAudioObjectPropertyCustomPropertyInfoList ||
         ((s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList) && o == kPlugIn) ||
         (s == 'taps' && (o == kOutStream || o == kInStream)))) {
        *outDataSize = 0;
        return 0;
    }
    switch (o) {
    case kPlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            if (inDataSize < sizeof(AudioObjectID)) { *outDataSize = 0; return 0; }
            ((AudioObjectID *)outData)[0] = kDevice;
            *outDataSize = sizeof(AudioObjectID);
            return 0;
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = qs >= sizeof(CFStringRef) ? *(const CFStringRef *)q : NULL;
            REPLY(AudioObjectID, uid && CFStringCompare(uid, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo ? kDevice : kAudioObjectUnknown);
        }
        case kAudioPlugInPropertyResourceBundle: REPLY_STR("");
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName: REPLY_STR(kDeviceName);
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioDevicePropertyDeviceUID: REPLY_STR(kDeviceUID);
        case kAudioDevicePropertyModelUID: REPLY_STR(kModelUID);
        case kAudioObjectPropertyModelName: REPLY_STR(kModelName);
        case kAudioObjectPropertySerialNumber: REPLY_STR("0001");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify: REPLY(UINT32, 0);
        case 'accs': REPLY(UINT32, 0);
        case 'auto': REPLY(UINT32, 0);
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        // iPadOS 21H461 enforces the DataSource ('dSrc'/'dSNA'/'dSID') family on BuiltIn devices, which this
        // plug-in does not implement, so audiosessiond refuses to build the route. Thunderbolt takes the
        // generic external-device default route, matching the j716f reference.
        case kAudioDevicePropertyTransportType: REPLY(UINT32, kAudioDeviceTransportTypeThunderbolt);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, kDevice);
        case kAudioDevicePropertyClockDomain: REPLY(UINT32, 0);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UINT32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UINT32, gIoUsers > 0);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: REPLY(UINT32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UINT32, 1);
        case kAudioDevicePropertyLatency: REPLY(UINT32, latencyFrames());
        case kAudioDevicePropertySafetyOffset: REPLY(UINT32, latencyFrames() + 2u * DAGU_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UINT32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UINT32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UINT32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UINT32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (inDataSize < 2 * sizeof(UINT32)) return kAudioHardwareBadPropertySizeError;
            ((UINT32 *)outData)[0] = 1;
            ((UINT32 *)outData)[1] = (a->mScope == kAudioObjectPropertyScopeInput) ? 1u : 2u;
            *outDataSize = 2 * sizeof(UINT32);
            return 0;
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UINT32 channels = (a->mScope == kAudioObjectPropertyScopeInput) ? 1u : 2u;
            const UINT32 bytes = (UINT32)(offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = channels;
            l->mChannelDescriptions[0].mChannelLabel = (channels == 1u) ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (channels == 2u) l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[3];
            UINT32 n = ownedObjects(kDevice, a->mScope, list), out = 0;
            for (UINT32 i = 0; i < n; ++i) {
                if (s == kAudioDevicePropertyStreams && list[i] == kVolume) continue;
                if (s == kAudioObjectPropertyControlList && list[i] != kVolume) continue;
                if ((out + 1) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UINT32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kOutStream:
    case kInStream: {
        const UINT32 channels = (o == kOutStream) ? DAGU_AUDIO_OUT_CHANNELS : DAGU_AUDIO_IN_CHANNELS;
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyName:
            if (o == kOutStream) REPLY_STR("Speakers");
            REPLY_STR("Microphone");
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive: REPLY(UINT32, 1);
        case kAudioStreamPropertyDirection: REPLY(UINT32, o == kInStream ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            REPLY(UINT32, o == kOutStream ? kAudioStreamTerminalTypeSpeaker : kAudioStreamTerminalTypeMicrophone);
        case kAudioStreamPropertyStartingChannel: REPLY(UINT32, 1);
        case kAudioStreamPropertyLatency: REPLY(UINT32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: REPLY(AudioStreamBasicDescription, streamFormat(channels));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r = {streamFormat(channels), {kRate, kRate}};
            REPLY(AudioStreamRangedDescription, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    case kVolume:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: REPLY(Float32, gVolume);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(gVolume));
        case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, ((AudioValueRange){kMinDb, 0.0}));
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData);
            *outDataSize = sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData);
            *outDataSize = sizeof(Float32);
            return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    default:
        return kAudioHardwareBadObjectError;
    }
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UINT32 qs, const void *q,
                                UINT32 inDataSize, UINT32 *outDataSize, void *outData) {
    (void)d;
    const OSStatus r = propertyData(o, a, qs, q, inDataSize, outDataSize, outData);
    traceProp(o, a, 0, r);
    if (r == kAudioHardwareUnknownPropertyError) {
        static UINT64 seen[128];
        static atomic_uint count;
        const UINT64 key = ((UINT64)o << 56) ^ ((UINT64)a->mSelector << 24) ^ a->mScope;
        unsigned n = atomic_load(&count);
        for (unsigned i = 0; i < n && i < 128; ++i) {
            if (seen[i] == key) return r;
        }
        n = atomic_fetch_add(&count, 1);
        if (n < 128) seen[n] = key;
        const UINT32 v = a->mSelector, sc = a->mScope;
        DaguAudioDiag *diag = diagPage();
        if (diag && n < DAGU_AUDIO_DIAG_SLOTS) {
            diag->selector[n] = v;
            diag->where[n] = ((UINT32)o << 24) | (sc >> 24);
            diag->count = n + 1;
        }
        os_log_error(OS_LOG_DEFAULT, "DaguAudio: unknown prop obj=%u sel='%c%c%c%c' scope='%c%c%c%c' elem=%u pid=%d",
                     o, (char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v,
                     (char)(sc >> 24), (char)(sc >> 16), (char)(sc >> 8), (char)sc, a->mElement, pid);
    }
    return r;
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client) {
    (void)d; (void)client;
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (connectService() || !gControl) {
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNotRunningError;
    }
    if (gIoUsers > 0) {
        gIoUsers++;
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    DaguAudioDiag *diag = diagPage();
    pthread_mutex_unlock(&gLock);

    /* IOKit round-trips must never run under gLock: the kernel's START_OUT waits on the
     * audio DSP, and a client blocked here would otherwise stall StopIO on another client. */
    if (!diag || diag->host_clock_result != 0) setHostClock();
    const BOOL startOut = callService(DAGU_AUDIO_SEL_START_OUT) == KERN_SUCCESS;
    if (gInAvailable) (void)callService(DAGU_AUDIO_SEL_START_IN);

    pthread_mutex_lock(&gLock);
    if (!startOut) {
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNotRunningError;
    }
    if (gIoUsers == 0) {
        const UINT64 host = mach_absolute_time();
        const UINT64 anchor = gControl->out_anchor_host;
        gZeroOrigin = host > anchor ? (UINT64)((Float64)(host - anchor) / gHostTicksPerFrame) : 0;
        gZeroSeed++;
        /* 0->1: fade in from silence so a ring full of stale samples cannot click. */
        gCurrentGain = 0.0f;
        if (diag) {
            diag->out_starts += 1;
            if (gInAvailable) diag->in_starts += 1;
        }
    }
    gIoUsers++;
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client) {
    (void)d; (void)client;
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIoUsers == 0) {
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    --gIoUsers;
    const BOOL needStop = (gIoUsers == 0);
    const BOOL stopIn = needStop && gInAvailable;
    DaguAudioDiag *diag = diagPage();
    if (needStop && diag) {
        diag->out_stops += 1;
        if (stopIn) diag->in_stops += 1;
    }
    pthread_mutex_unlock(&gLock);

    /* The kernel STOP selectors are synchronous; keep them out of the gLock critical section. */
    if (needStop) {
        (void)callService(DAGU_AUDIO_SEL_STOP_OUT);
        if (stopIn) (void)callService(DAGU_AUDIO_SEL_STOP_IN);
    }
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)o; (void)client;
    if (!gControl) return kAudioHardwareNotRunningError;
    UINT32 seq;
    UINT64 anchor;
    do {
        seq = gControl->out_seq;
        anchor = gControl->out_anchor_host;
    } while ((seq & 1u) || seq != gControl->out_seq);
    const UINT64 now = mach_absolute_time();
    const Float64 period = gHostTicksPerFrame * kZeroPeriod;
    const UINT64 origin = anchor + (UINT64)((Float64)gZeroOrigin * gHostTicksPerFrame);
    const UINT64 wraps = now > origin ? (UINT64)((Float64)(now - origin) / period) : 0;
    *sampleTime = (Float64)(gZeroOrigin + wraps * kZeroPeriod);
    *hostTime = origin + (UINT64)((Float64)wraps * period);
    *seed = 1 + seq / 2 + gZeroSeed;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client,
                                  UINT32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)o; (void)client;
    *will = (op == kAudioServerPlugInIOOperationWriteMix) ||
            (op == kAudioServerPlugInIOOperationReadInput && gInAvailable);
    *inPlace = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client,
                                 UINT32 op, UINT32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static void noteThread(DaguAudioDiag *diag) {
    const thread_act_t self = mach_thread_self();
    thread_extended_info_data_t info;
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(self, THREAD_EXTENDED_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
        diag->io_pri = info.pth_curpri;
        diag->io_base = info.pth_priority;
        diag->io_policy = info.pth_policy;
        if (!diag->io_pri_min || info.pth_curpri < diag->io_pri_min) diag->io_pri_min = info.pth_curpri;
    }
    thread_time_constraint_policy_data_t tc;
    count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t def = false;
    if (thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc, &count, &def) == KERN_SUCCESS) {
        diag->io_tc = def ? 0 : 1;
        diag->io_period = tc.period;
        diag->io_computation = tc.computation;
        diag->io_constraint = tc.constraint;
    } else {
        diag->io_tc = -1;
    }
    mach_port_deallocate(mach_task_self(), self);
}

static inline INT16 toS16(Float32 v) {
    v *= 32767.0f;
    return (INT16)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream,
                              UINT32 client, UINT32 op, UINT32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *mainBuf, void *secondary) {
    (void)d; (void)o; (void)client; (void)secondary;
    if (!gControl) return 0;

    const UINT64 host = mach_absolute_time();
    const UINT64 anchor = gControl->out_anchor_host;
    const INT64 nowFrames = host > anchor ? (INT64)((Float64)(host - anchor) / gHostTicksPerFrame) : 0;
    DaguAudioDiag *diag = diagPage();

    if (op == kAudioServerPlugInIOOperationWriteMix && stream == kOutStream) {
        const INT32 ahead = (INT32)((INT64)info->mOutputTime.mSampleTime - nowFrames);
        const INT32 skew = (INT32)((INT64)info->mCurrentTime.mSampleTime - nowFrames);
        if (!diag->io_writes || skew < diag->skew_min) diag->skew_min = skew;
        if (!diag->io_writes || skew > diag->skew_max) diag->skew_max = skew;
        if (!diag->io_writes || ahead < diag->ahead_min) diag->ahead_min = ahead;
        if (!diag->io_writes || ahead > diag->ahead_max) diag->ahead_max = ahead;
        diag->io_frames = frames;
        if ((diag->io_writes & 255u) == 0u) noteThread(diag);
        diag->io_writes += 1;

        const Float32 *src = mainBuf;
        UINT64 t = (UINT64)info->mOutputTime.mSampleTime;
        /* Per-sample ramp towards the published gain: a slider move becomes a linear
         * interpolation over this buffer instead of one step per callback (zipper noise). */
        const Float32 targetGain = outputGain();
        Float32 g = gCurrentGain;
        const Float32 step = (frames > 0u && fabsf(targetGain - g) > 1e-6f)
                                 ? (targetGain - g) / (Float32)frames
                                 : 0.0f;
        if (step == 0.0f) g = targetGain;
        Float32 peak = 0.0f;
        for (UINT32 i = 0; i < DAGU_AUDIO_OUT_CHANNELS * frames; ++i) {
            const Float32 v = fabsf(src[i]);
            if (v > peak) peak = v;
        }
        const UINT32 p = (UINT32)(fminf(peak, 1.0f) * 32767.0f);
        if (p > diag->mix_peak) diag->mix_peak = p;

        if (diag->last_host) {
            const Float64 ms = (Float64)(host - diag->last_host) / gHostTicksPerFrame / (kRate / 1000.0);
            diag->interval[ms < 15 ? 0 : ms < 25 ? 1 : ms < 40 ? 2 : ms < 80 ? 3 : ms < 160 ? 4 : 5] += 1;
            if (ms < 160 && t > diag->last_end) {
                diag->gaps += 1;
                diag->gap_frames += (UINT32)(t - diag->last_end);
            }
        }
        diag->last_host = host;
        diag->last_end = t + frames;
        diag->frames_total += frames;

        const UINT64 written = gControl->out_written;
        if (t < written) {
            diag->overlaps += 1;
            if (written - t > diag->overlap_max) diag->overlap_max = (UINT32)(written - t);
        }
        for (UINT32 i = 0; i < frames; ++i, ++t) {
            if (step != 0.0f) g += step;
            INT16 *dst = gOut + DAGU_AUDIO_OUT_CHANNELS * (t % DAGU_AUDIO_RING_FRAMES);
            dst[0] = toS16(dst[0] / 32767.0f + src[DAGU_AUDIO_OUT_CHANNELS * i] * g);
            dst[1] = toS16(dst[1] / 32767.0f + src[DAGU_AUDIO_OUT_CHANNELS * i + 1u] * g);
        }
        gCurrentGain = targetGain;
        if (t > gControl->out_written) gControl->out_written = t;
        gControl->out_written_host = host;
    } else if (op == kAudioServerPlugInIOOperationReadInput && stream == kInStream && gInAvailable) {
        const INT32 behind = (INT32)(nowFrames - (INT64)info->mInputTime.mSampleTime);
        if (!diag->io_reads || behind < diag->behind_min) diag->behind_min = behind;
        if (!diag->io_reads || behind > diag->behind_max) diag->behind_max = behind;
        diag->io_reads += 1;
        Float32 *dst = mainBuf;
        UINT64 t = (UINT64)info->mInputTime.mSampleTime;
        const UINT64 written = gControl->in_written;
        if (t + frames > written) diag->in_misses += 1;
        for (UINT32 i = 0; i < frames; ++i, ++t) {
            dst[i] = (t < written) ? ((Float32)gIn[t % DAGU_AUDIO_RING_FRAMES] / 32768.0f) : 0.0f;
        }
    }
    return 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client,
                               UINT32 op, UINT32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice,
    AddDeviceClient, RemoveDeviceClient, PerformDeviceConfigurationChange, AbortDeviceConfigurationChange,
    HasProperty, IsPropertySettable, GetPropertyDataSize, GetPropertyData, SetPropertyData,
    StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIOOperation, DoIOOperation, EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out) {
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        AddRef(self);
        *out = &gInterfacePtr;
        r = S_OK;
    }
    CFRelease(requested);
    return r;
}

__attribute__((visibility("default"))) void *DaguAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (!gHostTicksPerFrame) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = 1e9 / kRate * tb.denom / tb.numer;
    }
    return &gInterfacePtr;
}
