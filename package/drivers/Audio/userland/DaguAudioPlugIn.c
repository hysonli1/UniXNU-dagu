// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built-in CoreAudio AudioServerPlugIn for dagu (Xiaomi Pad 6, SM8250-AC):
//   - 4-ch 48 kHz output (J120 native order: ch0=BL, ch1=BR, ch2=TL, ch3=TR), mixed into the
//     shared ring the kernel drains to the four CS35L41 speakers over the tertiary TDM.
//   - 1- or 2-ch 48 kHz input (selected from the fixed 2-ch kernel ring ch0=Top/AMIC5,
//     ch1=Main/AMIC1). J120's SubPortPolicy writes a 4*N-byte DataSource array and follows
//     the device-level 'sfmt'/'slay' properties when the active mic count changes.
// Connects to kernel IOService "DaguAudio" (shared ABI package/drivers/Audio/board/DaguAudioAbi.h),
// maps the control page and the 4-ch output ring (512 KiB) / 2-ch input ring (256 KiB), patches
// CoreAudio's 24 MHz host-clock constant to SM8250's 19.2 MHz timer, and exposes:
//   1: Plug-in, 2: Speaker, 3: Output Stream, 5: Output Volume, 6: Digital Mic, 7: Mic DataSource.
//
// The speaker is output-only (no fake telemetry input stream). The mic device is published only
// when the kernel says the 2-ch ring exists (control->in_channels == 2) *and* memory type 2 maps
// with the full 256 KiB; a kernel that leaves the input ring unpublished degrades to
// speaker-only instead of failing the connection.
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

/* Device-level DataSource selectors (AudioHardware.h, which is not in the iOS SDK's CoreAudio
 * headers; the iOS build only exposes AudioServerPlugIn.h/AudioHardwareBase.h). */
enum {
    kDaguDevicePropertyDataSource = 0x73737263,                  /* 'ssrc' */
    kDaguDevicePropertyDataSources = 0x73736323,                 /* 'ssc#' */
    kDaguDevicePropertyDataSourceNameForIDCFString = 0x6c73636e, /* 'lscn' */
    kDaguDevicePropertyStreamFormat = 0x73666d74,                /* 'sfmt' (device-level) */
    kDaguDevicePropertyStreamConfiguration = 0x736c6179,         /* 'slay' (device-level) */
};

enum {
    kPlugIn = kAudioObjectPlugInObject,
    kSpeakerDevice = 2,
    kOutStream = 3,
    kInStream = 4,
    kVolume = 5,
    kMicDevice = 6,
    kMicDataSource = 7,
};

/* VirtualAudio.plugin (DeviceFactory_Aspen) identifies built-in transducers strictly by
 * kAudioDevicePropertyDeviceUID ("Speaker" -> Device_Speaker_Aspen -> Port_DiscreteSpeaker_Aspen
 * 'pspk'; "Digital Mic" -> Device_DigitalMic_Aspen -> Port_MicrophoneBuiltIn_Aspen 'pmbi').
 * kAudioDeviceTransportTypeBuiltIn ('bltn') is not even in its TransportType switch. */
#define kPlugInBundleID "org.unixnu.dagu.audio"
#define kSpeakerDeviceUID "Speaker"
#define kSpeakerModelUID "org.unixnu.dagu.audio.speaker"
#define kSpeakerDeviceName "Speaker"
#define kSpeakerModelName "Xiaomi Pad 5 Pro 12.4 Speakers"
#define kMicDeviceUID "Digital Mic"
#define kMicModelUID "org.unixnu.dagu.audio.mic"
#define kMicDeviceName "Digital Mic"
#define kMicModelName "Xiaomi Pad 5 Pro 12.4 Microphone"
/* Physical/internal data source IDs exposed on the HAL devices.  VirtualAudio's
 * J120 TransducerDatabase (0x2f0198) pairs client-visible sub-port IDs with these
 * internal IDs: 'top1' <- {'imi1'}, 'beam' <- {'imi1','imi2'}, 'all ' <- {'imi1','imi2'}.
 * SubPortPolicy maps 'imi1'/'imi2' to port type 'pmbi'; advertising client IDs
 * ('top1'/'all ') causes SubPortPolicy to reject them as unknown. */
#define kSpeakerDataSourceID 0x6973706bu /* 'ispk' Internal Speaker */
#define kMicDataSourceID 0x696d6931u     /* 'imi1' Internal Microphone 1 (-> client 'top1') */
#define kMicDataSourceID2 0x696d6932u    /* 'imi2' Internal Microphone 2 (-> beam/all) */

static const Float64 kRate = DAGU_AUDIO_SAMPLE_RATE;
static const UINT32 kZeroPeriod = DAGU_AUDIO_RING_FRAMES;

#define kOutRingBytes ((UINT64)DAGU_AUDIO_RING_FRAMES * DAGU_AUDIO_OUT_CHANNELS * sizeof(INT16))
#define kInRingBytes ((UINT64)DAGU_AUDIO_RING_FRAMES * DAGU_AUDIO_IN_CHANNELS * sizeof(INT16))
_Static_assert(kOutRingBytes == 512u * 1024u, "4-ch output ring must be 512 KiB");
_Static_assert(kInRingBytes == 256u * 1024u, "2-ch input ring must be 256 KiB");

static UINT64 gOutZeroOrigin, gOutZeroSeed;
static UINT64 gInZeroOrigin, gInZeroSeed;
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static io_connect_t gConnect;
static DaguAudioControl *gControl;
static INT16 *gOut, *gIn;
static BOOL gInAvailable;
static UINT32 gOutIoUsers;
static UINT32 gInIoUsers;
static UINT32 gSpeakerDataSourceID = kSpeakerDataSourceID;
/* Active mic data-source set, in the order the device-level 'ssrc' array presents them.
 * gLock protects the array and count; DoIOOperation only reads the atomic packed view. */
static UINT32 gMicActiveSources[2] = { kMicDataSourceID, 0u };
static UINT32 gMicActiveCount = 1u;
/* Lock-free IO view: bits 8..15 = active count (1|2), bits 0..3 = slot0 physical ring
 * channel, bits 4..7 = slot1 physical ring channel. A single {'imi1'} is the default. */
static _Atomic UINT32 gMicRoutePacked = (1u << 8) | 0u;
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
static int mapType(UINT32 type, UINT64 expectedBytes, void **out) {
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(gConnect, type, mach_task_self(), &address, &size, kIOMapAnywhere) !=
        kIOReturnSuccess) {
        return -1;
    }
    if ((UINT64)size < expectedBytes) {
        (void)IOConnectUnmapMemory64(gConnect, type, mach_task_self(), address);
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
    if (mapType(DAGU_AUDIO_MEM_CONTROL, DAGU_AUDIO_CONTROL_BYTES, &control)) {
        closeService();
        return -1;
    }
    DaguAudioControl *c = control;
    /* ABI v2: 4-ch output is mandatory; reject a v1 or non-4-ch kernel instead of
     * misinterpreting its ring. The 2-ch input ring stays optional (Phase D kernels). */
    if (c->magic != DAGU_AUDIO_ABI_MAGIC || c->version != DAGU_AUDIO_ABI_VERSION ||
        c->out_channels != DAGU_AUDIO_OUT_CHANNELS) {
        closeService();
        return -1;
    }

    void *out = NULL;
    if (mapType(DAGU_AUDIO_MEM_OUT_RING, kOutRingBytes, &out)) {
        closeService();
        return -1;
    }
    gControl = c;
    gOut = out;
    gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;

    /* Optional 2-ch input ring: only publish the mic when the mapping has the full 256 KiB. */
    void *in = NULL;
    if (c->in_channels == DAGU_AUDIO_IN_CHANNELS &&
        mapType(DAGU_AUDIO_MEM_IN_RING, kInRingBytes, &in) == 0) {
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
    int bargeIn = -1;
    Boolean (*mgBool)(CFStringRef) = (Boolean (*)(CFStringRef))dlsym(RTLD_DEFAULT, "MGGetBoolAnswer");
    if (mgBool) bargeIn = mgBool(CFSTR("DeviceSupportsSiriBargeIn")) ? 1 : 0;
    os_log_error(OS_LOG_DEFAULT, "DaguAudio: loaded, service %{public}s in=%u bargeIn=%d",
                 connected ? "not connected" : "connected", gInAvailable ? 1u : 0u, bargeIn);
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
    /* DaguAudioTrace is the "first 128 unsupported properties" log: only failures are kept so a
     * real-device run shows exactly which selectors VirtualAudio asked for and we do not know. */
    if (r != kAudioHardwareUnknownPropertyError) return;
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

/* Device-level DataSource sources. The speaker is output-only; the native Device_Speaker_Aspen
 * also has a telemetry input data source, which we deliberately do NOT publish (no fake
 * Telemetry Input stream / Aggregate Device). */
typedef struct {
    UINT32 id;
    const char *name;
} DaguDataSourceInfo;

static const DaguDataSourceInfo kSpeakerDataSources[] = {
    {kSpeakerDataSourceID, "Internal Speaker"},
};
static const DaguDataSourceInfo kMicDataSources[] = {
    {kMicDataSourceID, "Internal Microphone 1"},
    {kMicDataSourceID2, "Internal Microphone 2"},
};

static BOOL scopeMatches(AudioObjectPropertyScope scope, AudioObjectPropertyScope direction) {
    return scope == direction || scope == kAudioObjectPropertyScopeGlobal;
}

static const DaguDataSourceInfo *deviceDataSources(AudioObjectID o, AudioObjectPropertyScope scope, UINT32 *count) {
    *count = 0;
    if (o == kSpeakerDevice && scopeMatches(scope, kAudioObjectPropertyScopeOutput)) {
        *count = (UINT32)(sizeof(kSpeakerDataSources) / sizeof(kSpeakerDataSources[0]));
        return kSpeakerDataSources;
    }
    if (o == kMicDevice && gInAvailable && scopeMatches(scope, kAudioObjectPropertyScopeInput)) {
        *count = (UINT32)(sizeof(kMicDataSources) / sizeof(kMicDataSources[0]));
        return kMicDataSources;
    }
    return NULL;
}

static const DaguDataSourceInfo *findDataSource(const DaguDataSourceInfo *srcs, UINT32 count, UINT32 id) {
    for (UINT32 i = 0; i < count; ++i) {
        if (srcs[i].id == id) return &srcs[i];
    }
    return NULL;
}

static CFStringRef dataSourceCFName(UINT32 id) {
    switch (id) {
    case kSpeakerDataSourceID: return CFSTR("Internal Speaker");
    case kMicDataSourceID: return CFSTR("Internal Microphone 1");
    case kMicDataSourceID2: return CFSTR("Internal Microphone 2");
    default: return NULL;
    }
}

/* Map a physical data-source ID to its slot in the fixed 2-ch kernel input ring
 * (ch0=Top/AMIC5/'imi1', ch1=Main/AMIC1/'imi2'). */
static UINT32 micPhysChannelForSource(UINT32 id) {
    return (id == kMicDataSourceID2) ? 1u : 0u;
}

/* Lock-free view for the realtime IO thread: clamp the packed count to 1..2. */
static UINT32 activeMicChannels(void) {
    const UINT32 packed = atomic_load_explicit(&gMicRoutePacked, memory_order_acquire);
    UINT32 channels = (packed >> 8) & 0xFFu;
    if (channels < 1u) channels = 1u;
    if (channels > DAGU_AUDIO_IN_CHANNELS) channels = DAGU_AUDIO_IN_CHANNELS;
    return channels;
}

static UINT32 micRoutePackedValue(UINT32 count, const UINT32 *ids) {
    UINT32 packed = ((count & 0xFFu) << 8) | (micPhysChannelForSource(ids[0]) & 0xFu);
    if (count >= 2u) packed |= (micPhysChannelForSource(ids[1]) & 0xFu) << 4;
    return packed;
}

static void snapshotMicSources(UINT32 *ids, UINT32 *count) {
    pthread_mutex_lock(&gLock);
    *count = gMicActiveCount;
    ids[0] = gMicActiveSources[0];
    ids[1] = gMicActiveSources[1];
    pthread_mutex_unlock(&gLock);
}

static UINT32 selectedDataSource(AudioObjectID o) {
    if (o != kMicDevice) return gSpeakerDataSourceID;
    UINT32 ids[2] = {0u, 0u}, count = 0u;
    snapshotMicSources(ids, &count);
    return ids[0];
}

static void notifyDataSourceChanged(AudioObjectID o, AudioObjectPropertyScope scope) {
    if (!gHost) return;
    AudioObjectPropertyAddress changed[2] = {
        {kDaguDevicePropertyDataSource, scope, kAudioObjectPropertyElementMain},
        {kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    gHost->PropertiesChanged(gHost, o, (scope == kAudioObjectPropertyScopeGlobal) ? 1u : 2u, changed);
}

static void notifyMicControlChanged(void) {
    if (!gHost) return;
    AudioObjectPropertyAddress a = {
        kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    gHost->PropertiesChanged(gHost, kMicDataSource, 1, &a);
}

/* A mic data-source change alters the stream's channel count, so J120's SubPortPolicy is told
 * about the device-level 'ssrc' array, the device-level 'sfmt'/'slay' geometry, and the
 * kInStream format list it polls through VirtualStream. */
static void notifyMicRoutingChanged(void) {
    if (!gHost) return;
    AudioObjectPropertyAddress device[6] = {
        {kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain},
        {kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain},
        {kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain},
        {kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    AudioObjectPropertyAddress stream[4] = {
        {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    gHost->PropertiesChanged(gHost, kMicDevice, 6, device);
    gHost->PropertiesChanged(gHost, kInStream, 4, stream);
    notifyMicControlChanged();
}

/* Validates a 1- or 2-element mic DataSource selection, then atomically publishes the new
 * route. A no-op write (same length and same IDs in the same order) sends no notification. */
static BOOL updateMicSources(const UINT32 *ids, UINT32 count) {
    if (!ids || count < 1u || count > 2u) return false;
    for (UINT32 i = 0; i < count; ++i) {
        if (!findDataSource(kMicDataSources,
                            (UINT32)(sizeof(kMicDataSources) / sizeof(kMicDataSources[0])), ids[i])) {
            return false;
        }
        for (UINT32 j = 0; j < i; ++j) {
            if (ids[j] == ids[i]) return false;
        }
    }
    pthread_mutex_lock(&gLock);
    const BOOL changed = count != gMicActiveCount || gMicActiveSources[0] != ids[0] ||
                         (count == 2u && gMicActiveSources[1] != ids[1]);
    if (changed) {
        gMicActiveSources[0] = ids[0];
        gMicActiveSources[1] = (count == 2u) ? ids[1] : 0u;
        gMicActiveCount = count;
        atomic_store_explicit(&gMicRoutePacked, micRoutePackedValue(count, ids), memory_order_release);
    }
    pthread_mutex_unlock(&gLock);
    if (changed) notifyMicRoutingChanged();
    return true;
}

/* Validates id against the device's source list and, when it is one of them, makes it the
 * device's selected source (and keeps the kMicDataSource control in sync). */
static BOOL selectDataSource(AudioObjectID o, UINT32 id) {
    if (o == kSpeakerDevice) {
        if (!findDataSource(kSpeakerDataSources,
                            (UINT32)(sizeof(kSpeakerDataSources) / sizeof(kSpeakerDataSources[0])), id)) {
            return false;
        }
        const BOOL changed = gSpeakerDataSourceID != id;
        gSpeakerDataSourceID = id;
        if (changed) notifyDataSourceChanged(o, kAudioObjectPropertyScopeOutput);
        return true;
    }
    if (o == kMicDevice && gInAvailable) {
        return updateMicSources(&id, 1u);
    }
    return false;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)d; (void)pid;
    *out = (o == kVolume && (a->mSelector == kAudioLevelControlPropertyScalarValue ||
                             a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           (o == kSpeakerDevice && a->mSelector == kDaguDevicePropertyDataSource &&
            scopeMatches(a->mScope, kAudioObjectPropertyScopeOutput)) ||
           (o == kMicDevice && gInAvailable && a->mSelector == kDaguDevicePropertyDataSource &&
            scopeMatches(a->mScope, kAudioObjectPropertyScopeInput)) ||
           (o == kMicDataSource && gInAvailable &&
            a->mSelector == kAudioSelectorControlPropertyCurrentItem) ||
           ((o == kOutStream || (o == kInStream && gInAvailable)) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat ||
             a->mSelector == kAudioStreamPropertyPhysicalFormat ||
             a->mSelector == kAudioStreamPropertyIsActive)) ||
           ((o == kSpeakerDevice || (o == kMicDevice && gInAvailable)) &&
            a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus setProperty(AudioObjectID o, const AudioObjectPropertyAddress *a, UINT32 size, const void *data) {
    if ((o == kMicDevice || o == kInStream || o == kMicDataSource) && !gInAvailable) {
        return kAudioHardwareBadObjectError;
    }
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
    if (o == kSpeakerDevice && a->mSelector == kDaguDevicePropertyDataSource) {
        if (!scopeMatches(a->mScope, kAudioObjectPropertyScopeOutput)) return kAudioHardwareUnknownPropertyError;
        if (size < sizeof(UINT32)) return kAudioHardwareBadPropertySizeError;
        return selectDataSource(o, *(const UINT32 *)data) ? 0 : kAudioHardwareIllegalOperationError;
    }
    if (o == kMicDevice && a->mSelector == kDaguDevicePropertyDataSource) {
        if (!scopeMatches(a->mScope, kAudioObjectPropertyScopeInput)) return kAudioHardwareUnknownPropertyError;
        /* J120's SubPortPolicy writes a 4*N-byte array: 4 B for {'imi1'}, 8 B for
         * {'imi1','imi2'} (and {'imi2','imi1'} keeps the requested slot order). */
        if (size < sizeof(UINT32) || (size % sizeof(UINT32)) != 0) return kAudioHardwareBadPropertySizeError;
        const UINT32 count = size / (UINT32)sizeof(UINT32);
        if (count < 1u || count > 2u) return kAudioHardwareIllegalOperationError;
        UINT32 ids[2] = {0u, 0u};
        memcpy(ids, data, (size_t)count * sizeof(UINT32));
        return updateMicSources(ids, count) ? 0 : kAudioHardwareIllegalOperationError;
    }
    if (o == kMicDataSource && gInAvailable && a->mSelector == kAudioSelectorControlPropertyCurrentItem) {
        if (size < sizeof(UINT32)) return kAudioHardwareBadPropertySizeError;
        /* A single-item selection is the same state as a 4-byte device-level 'ssrc' write,
         * so the control and the device array can never disagree. */
        const UINT32 id = *(const UINT32 *)data;
        return updateMicSources(&id, 1u) ? 0 : kAudioHardwareIllegalOperationError;
    }
    if ((o == kOutStream || (o == kInStream && gInAvailable)) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = data;
        const UINT32 wantCh = (o == kOutStream) ? DAGU_AUDIO_OUT_CHANNELS : activeMicChannels();
        return (size >= sizeof(*f) && f->mSampleRate == kRate && f->mChannelsPerFrame == wantCh)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kSpeakerDevice || (o == kMicDevice && gInAvailable)) &&
        a->mSelector == kAudioDevicePropertyNominalSampleRate) {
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
    UINT8 scratch[1024] = {0};
    UINT32 written = 0;
    OSStatus r = GetPropertyData(d, o, pid, a, qs, q, sizeof(scratch), &written, scratch);
    if (r == 0) *size = written;
    return r;
}

static UINT32 ownedObjects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *list) {
    UINT32 n = 0;
    if (o == kPlugIn) {
        list[n++] = kSpeakerDevice;
        if (gInAvailable) list[n++] = kMicDevice;
    } else if (o == kSpeakerDevice) {
        if (scope != kAudioObjectPropertyScopeInput) {
            list[n++] = kOutStream;
            list[n++] = kVolume;
        }
    } else if (o == kMicDevice && gInAvailable) {
        if (scope != kAudioObjectPropertyScopeOutput) {
            list[n++] = kInStream;
            list[n++] = kMicDataSource;
        }
    }
    return n;
}

static BOOL isControlObject(AudioObjectID o) {
    return o == kVolume || o == kMicDataSource;
}

static OSStatus propertyData(AudioObjectID o, const AudioObjectPropertyAddress *a, UINT32 qs, const void *q,
                             UINT32 inDataSize, UINT32 *outDataSize, void *outData) {
    const AudioObjectPropertySelector s = a->mSelector;
    if ((o == kMicDevice || o == kInStream || o == kMicDataSource) && !gInAvailable) {
        return kAudioHardwareBadObjectError;
    }
    if (o <= kMicDataSource &&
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
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID list[2];
            const UINT32 n = ownedObjects(kPlugIn, kAudioObjectPropertyScopeGlobal, list);
            UINT32 out = 0;
            for (UINT32 i = 0; i < n; ++i) {
                if ((out + 1) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UINT32)sizeof(AudioObjectID);
            return 0;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = qs >= sizeof(CFStringRef) ? *(const CFStringRef *)q : NULL;
            AudioObjectID found = kAudioObjectUnknown;
            if (uid && CFStringCompare(uid, CFSTR(kSpeakerDeviceUID), 0) == kCFCompareEqualTo) {
                found = kSpeakerDevice;
            } else if (uid && gInAvailable &&
                       CFStringCompare(uid, CFSTR(kMicDeviceUID), 0) == kCFCompareEqualTo) {
                found = kMicDevice;
            }
            REPLY(AudioObjectID, found);
        }
        case kAudioPlugInPropertyResourceBundle: REPLY_STR("");
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kSpeakerDevice:
    case kMicDevice: {
        const BOOL isMic = (o == kMicDevice);
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName:
            if (isMic) REPLY_STR(kMicDeviceName);
            REPLY_STR(kSpeakerDeviceName);
        case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
        case kAudioDevicePropertyDeviceUID:
            if (isMic) REPLY_STR(kMicDeviceUID);
            REPLY_STR(kSpeakerDeviceUID);
        case kAudioDevicePropertyModelUID:
            if (isMic) REPLY_STR(kMicModelUID);
            REPLY_STR(kSpeakerModelUID);
        case kAudioObjectPropertyModelName:
            if (isMic) REPLY_STR(kMicModelName);
            REPLY_STR(kSpeakerModelName);
        case kAudioObjectPropertySerialNumber: REPLY_STR("0001");
        case kAudioObjectPropertyFirmwareVersion: REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify: REPLY(UINT32, 0);
        case 'accs': REPLY(UINT32, 0);
        case 'auto': REPLY(UINT32, 0);
        case kAudioObjectPropertyElementName: REPLY_STR("");
        case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
        case kAudioDevicePropertyTransportType: REPLY(UINT32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, o);
        case kAudioDevicePropertyClockDomain: REPLY(UINT32, 0);
        case kAudioDevicePropertyDeviceIsAlive: REPLY(UINT32, 1);
        case kAudioDevicePropertyDeviceIsRunning: REPLY(UINT32, isMic ? (gInIoUsers > 0) : (gOutIoUsers > 0));
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            REPLY(UINT32, isMic ? (a->mScope != kAudioObjectPropertyScopeOutput ? 1u : 0u)
                                : (a->mScope != kAudioObjectPropertyScopeInput ? 1u : 0u));
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            REPLY(UINT32, (!isMic && a->mScope != kAudioObjectPropertyScopeInput) ? 1u : 0u);
        case kAudioDevicePropertyLatency: REPLY(UINT32, latencyFrames());
        case kAudioDevicePropertySafetyOffset: REPLY(UINT32, latencyFrames() + 2u * DAGU_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
        case kAudioDevicePropertyIsHidden: REPLY(UINT32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UINT32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable: REPLY(UINT32, 1);
        case kAudioDevicePropertyClockAlgorithm: REPLY(UINT32, kAudioDeviceClockAlgorithmRaw);
        case kDaguDevicePropertyDataSource: {
            if (isMic) {
                if (!scopeMatches(a->mScope, kAudioObjectPropertyScopeInput)) {
                    return kAudioHardwareUnknownPropertyError;
                }
                UINT32 ids[2] = {0u, 0u}, count = 0u;
                snapshotMicSources(ids, &count);
                const UINT32 bytes = count * (UINT32)sizeof(UINT32);
                if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
                for (UINT32 i = 0; i < count; ++i) ((UINT32 *)outData)[i] = ids[i];
                *outDataSize = bytes;
                return 0;
            }
            UINT32 count = 0;
            if (!deviceDataSources(o, a->mScope, &count)) return kAudioHardwareUnknownPropertyError;
            REPLY(UINT32, selectedDataSource(o));
        }
        case kDaguDevicePropertyStreamFormat: {
            if (isMic) {
                if (!scopeMatches(a->mScope, kAudioObjectPropertyScopeInput)) {
                    return kAudioHardwareUnknownPropertyError;
                }
                REPLY(AudioStreamBasicDescription, streamFormat(activeMicChannels()));
            }
            if (!scopeMatches(a->mScope, kAudioObjectPropertyScopeOutput)) {
                return kAudioHardwareUnknownPropertyError;
            }
            REPLY(AudioStreamBasicDescription, streamFormat(DAGU_AUDIO_OUT_CHANNELS));
        }
        case kDaguDevicePropertyStreamConfiguration: {
            const BOOL matches = isMic ? scopeMatches(a->mScope, kAudioObjectPropertyScopeInput)
                                       : scopeMatches(a->mScope, kAudioObjectPropertyScopeOutput);
            const UINT32 base = (UINT32)offsetof(AudioBufferList, mBuffers);
            if (!matches) {
                /* Opposite direction: a valid AudioBufferList with zero buffers. */
                if (inDataSize < base) return kAudioHardwareBadPropertySizeError;
                memset(outData, 0, base);
                ((AudioBufferList *)outData)->mNumberBuffers = 0;
                *outDataSize = base;
                return 0;
            }
            const UINT32 bytes = base + (UINT32)sizeof(AudioBuffer);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            memset(outData, 0, bytes);
            AudioBufferList *list = (AudioBufferList *)outData;
            list->mNumberBuffers = 1;
            list->mBuffers[0].mNumberChannels = isMic ? activeMicChannels() : DAGU_AUDIO_OUT_CHANNELS;
            list->mBuffers[0].mDataByteSize = 0;
            list->mBuffers[0].mData = NULL;
            *outDataSize = bytes;
            return 0;
        }
        case kDaguDevicePropertyDataSources: {
            UINT32 count = 0;
            const DaguDataSourceInfo *srcs = deviceDataSources(o, a->mScope, &count);
            if (!srcs) return kAudioHardwareUnknownPropertyError;
            const UINT32 bytes = count * (UINT32)sizeof(UINT32);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            for (UINT32 i = 0; i < count; ++i) ((UINT32 *)outData)[i] = srcs[i].id;
            *outDataSize = bytes;
            return 0;
        }
        case kDaguDevicePropertyDataSourceNameForIDCFString: {
            UINT32 count = 0;
            const DaguDataSourceInfo *srcs = deviceDataSources(o, a->mScope, &count);
            if (!srcs) return kAudioHardwareUnknownPropertyError;
            if (inDataSize < sizeof(AudioValueTranslation)) return kAudioHardwareBadPropertySizeError;
            AudioValueTranslation *vt = (AudioValueTranslation *)outData;
            *outDataSize = sizeof(AudioValueTranslation);
            /* CoreAudio passes an AudioValueTranslation as the property data: mInputData points
             * at the UInt32 item ID, mOutputData receives the CFStringRef. GetPropertyDataSize's
             * zeroed scratch has no payload, so it only needs the fixed translation size. */
            if (!vt->mInputData || vt->mInputDataSize < sizeof(UINT32) ||
                !vt->mOutputData || vt->mOutputDataSize < sizeof(CFStringRef)) {
                return 0;
            }
            const UINT32 id = *(const UINT32 *)vt->mInputData;
            if (!findDataSource(srcs, count, id)) return kAudioHardwareIllegalOperationError;
            CFStringRef name = dataSourceCFName(id);
            if (!name) return kAudioHardwareIllegalOperationError;
            *(CFStringRef *)vt->mOutputData = name;
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (!isMic && a->mScope == kAudioObjectPropertyScopeInput) return kAudioHardwareUnknownPropertyError;
            if (isMic && a->mScope == kAudioObjectPropertyScopeOutput) return kAudioHardwareUnknownPropertyError;
            if (inDataSize < 2 * sizeof(UINT32)) return kAudioHardwareBadPropertySizeError;
            ((UINT32 *)outData)[0] = 1;
            ((UINT32 *)outData)[1] = (isMic && activeMicChannels() == 1u) ? 1u : 2u;
            *outDataSize = 2 * sizeof(UINT32);
            return 0;
        case kAudioDevicePropertyPreferredChannelLayout: {
            if (!isMic && a->mScope == kAudioObjectPropertyScopeInput) return kAudioHardwareUnknownPropertyError;
            if (isMic && a->mScope == kAudioObjectPropertyScopeOutput) return kAudioHardwareUnknownPropertyError;
            const UINT32 channels = isMic ? activeMicChannels() : DAGU_AUDIO_OUT_CHANNELS;
            const UINT32 bytes = (UINT32)(offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = channels;
            if (isMic) {
                if (channels == 1u) {
                    l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
                } else {
                    /* 2-ch input: ch0=Top/AMIC5, ch1=Main/AMIC1, matching the {1,2} stereo pair. */
                    l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                    l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
                }
            } else {
                /* 4-ch output: J120 native order ch0=BL, ch1=BR, ch2=TL, ch3=TR, labelled
                 * L/R/LS/RS: the bottom pair (BL,BR) carries Left/Right and the top pair
                 * (TL,TR) carries LeftSurround/RightSurround, so every left-side channel is
                 * L or LS and every right-side channel is R or RS. */
                static const AudioChannelLabel kSpeakerLabels[DAGU_AUDIO_OUT_CHANNELS] = {
                    kAudioChannelLabel_Left,
                    kAudioChannelLabel_Right,
                    kAudioChannelLabel_LeftSurround,
                    kAudioChannelLabel_RightSurround,
                };
                for (UINT32 i = 0; i < DAGU_AUDIO_OUT_CHANNELS; ++i) {
                    l->mChannelDescriptions[i].mChannelLabel = kSpeakerLabels[i];
                }
            }
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[4];
            UINT32 n = ownedObjects(o, a->mScope, list), out = 0;
            for (UINT32 i = 0; i < n; ++i) {
                if (s == kAudioDevicePropertyStreams && isControlObject(list[i])) continue;
                if (s == kAudioObjectPropertyControlList && !isControlObject(list[i])) continue;
                if ((out + 1) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UINT32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }
    case kOutStream:
    case kInStream: {
        const UINT32 channels = (o == kOutStream) ? DAGU_AUDIO_OUT_CHANNELS : activeMicChannels();
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, o == kOutStream ? kSpeakerDevice : kMicDevice);
        case kAudioObjectPropertyName:
            if (o == kOutStream) REPLY_STR("Speaker");
            REPLY_STR("Digital Mic");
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
            if (o == kInStream) {
                /* VirtualStream matches its preferred channel count against this list, so both
                 * the 1-ch and the 2-ch rate ranges must be advertised at all times. */
                AudioStreamRangedDescription both[2] = {
                    {streamFormat(1u), {kRate, kRate}},
                    {streamFormat(DAGU_AUDIO_IN_CHANNELS), {kRate, kRate}},
                };
                if (inDataSize < (UINT32)sizeof(both)) return kAudioHardwareBadPropertySizeError;
                memcpy(outData, both, sizeof(both));
                *outDataSize = (UINT32)sizeof(both);
                return 0;
            }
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
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kSpeakerDevice);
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
    case kMicDataSource:
        switch (s) {
        case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioSelectorControlClassID);
        case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDataSourceControlClassID);
        case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kMicDevice);
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
        case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeInput);
        case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioSelectorControlPropertyCurrentItem: REPLY(UINT32, selectedDataSource(kMicDevice));
        case kAudioSelectorControlPropertyAvailableItems: {
            const UINT32 count = (UINT32)(sizeof(kMicDataSources) / sizeof(kMicDataSources[0]));
            const UINT32 bytes = count * (UINT32)sizeof(UINT32);
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            for (UINT32 i = 0; i < count; ++i) ((UINT32 *)outData)[i] = kMicDataSources[i].id;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioSelectorControlPropertyItemName: {
            const UINT32 id = (qs >= sizeof(UINT32)) ? *(const UINT32 *)q : selectedDataSource(kMicDevice);
            if (!findDataSource(kMicDataSources,
                                (UINT32)(sizeof(kMicDataSources) / sizeof(kMicDataSources[0])), id)) {
                return kAudioHardwareIllegalOperationError;
            }
            CFStringRef name = dataSourceCFName(id);
            if (!name) return kAudioHardwareIllegalOperationError;
            REPLY(CFStringRef, name);
        }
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
    const BOOL isMic = (o == kMicDevice);
    if (o != kSpeakerDevice && !(isMic && gInAvailable)) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (connectService() || !gControl) {
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNotRunningError;
    }
    UINT32 *users = isMic ? &gInIoUsers : &gOutIoUsers;
    if (*users > 0) {
        (*users)++;
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    DaguAudioDiag *diag = diagPage();
    pthread_mutex_unlock(&gLock);

    /* IOKit round-trips must never run under gLock: the kernel's START waits on the
     * audio DSP, and a client blocked here would otherwise stall StopIO on another client. */
    if (!diag || diag->host_clock_result != 0) setHostClock();
    const BOOL started =
        callService(isMic ? DAGU_AUDIO_SEL_START_IN : DAGU_AUDIO_SEL_START_OUT) == KERN_SUCCESS;

    pthread_mutex_lock(&gLock);
    if (!started) {
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNotRunningError;
    }
    if (*users == 0) {
        const UINT64 host = mach_absolute_time();
        const UINT64 anchor = isMic ? gControl->in_anchor_host : gControl->out_anchor_host;
        const UINT64 zOrigin = host > anchor ? (UINT64)((Float64)(host - anchor) / gHostTicksPerFrame) : 0;
        if (isMic) {
            gInZeroOrigin = zOrigin;
            gInZeroSeed++;
            if (diag) diag->in_starts += 1;
        } else {
            gOutZeroOrigin = zOrigin;
            gOutZeroSeed++;
            /* 0->1: fade in from silence so a ring full of stale samples cannot click. */
            gCurrentGain = 0.0f;
            if (diag) diag->out_starts += 1;
        }
    }
    (*users)++;
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client) {
    (void)d; (void)client;
    const BOOL isMic = (o == kMicDevice);
    if (o != kSpeakerDevice && !(isMic && gInAvailable)) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    UINT32 *users = isMic ? &gInIoUsers : &gOutIoUsers;
    if (*users == 0) {
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    --(*users);
    const BOOL needStop = (*users == 0);
    DaguAudioDiag *diag = diagPage();
    if (needStop && diag) {
        if (isMic) diag->in_stops += 1;
        else diag->out_stops += 1;
    }
    pthread_mutex_unlock(&gLock);

    /* The kernel STOP selectors are synchronous; keep them out of the gLock critical section. */
    if (needStop) {
        (void)callService(isMic ? DAGU_AUDIO_SEL_STOP_IN : DAGU_AUDIO_SEL_STOP_OUT);
    }
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)client;
    if (!gControl) return kAudioHardwareNotRunningError;
    if (o != kSpeakerDevice && !(o == kMicDevice && gInAvailable)) {
        return kAudioHardwareBadObjectError;
    }
    const BOOL isMic = (o == kMicDevice);
    UINT32 seq;
    UINT64 anchor;
    if (isMic) {
        do {
            seq = gControl->in_seq;
            anchor = gControl->in_anchor_host;
        } while ((seq & 1u) || seq != gControl->in_seq);
    } else {
        do {
            seq = gControl->out_seq;
            anchor = gControl->out_anchor_host;
        } while ((seq & 1u) || seq != gControl->out_seq);
    }
    const UINT64 zOrigin = isMic ? gInZeroOrigin : gOutZeroOrigin;
    const UINT64 zSeed = isMic ? gInZeroSeed : gOutZeroSeed;
    const UINT64 now = mach_absolute_time();
    const Float64 period = gHostTicksPerFrame * kZeroPeriod;
    const UINT64 origin = anchor + (UINT64)((Float64)zOrigin * gHostTicksPerFrame);
    const UINT64 wraps = now > origin ? (UINT64)((Float64)(now - origin) / period) : 0;
    *sampleTime = (Float64)(zOrigin + wraps * kZeroPeriod);
    *hostTime = origin + (UINT64)((Float64)wraps * period);
    *seed = 1 + seq / 2 + zSeed;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UINT32 client,
                                  UINT32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)client;
    if (o == kMicDevice) {
        *will = (op == kAudioServerPlugInIOOperationReadInput && gInAvailable);
    } else if (o == kSpeakerDevice) {
        *will = (op == kAudioServerPlugInIOOperationWriteMix);
    } else {
        *will = false;
    }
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
    if (!info || !mainBuf) return 0;

    const UINT64 host = mach_absolute_time();
    const UINT64 anchor = (stream == kInStream) ? gControl->in_anchor_host : gControl->out_anchor_host;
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
        if (!gOut) return kAudioHardwareNotRunningError;
        Float32 peak = 0.0f;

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

        const UINT64 written = __atomic_load_n(&gControl->out_written, __ATOMIC_ACQUIRE);
        if (t < written) {
            diag->overlaps += 1;
            if (written - t > diag->overlap_max) diag->overlap_max = (UINT32)(written - t);
        }
        for (UINT32 i = 0; i < frames; ++i, ++t) {
            if (step != 0.0f) g += step;
            INT16 *dst = gOut + (size_t)DAGU_AUDIO_OUT_CHANNELS * (size_t)(t % DAGU_AUDIO_RING_FRAMES);
            const Float32 *frameSrc = src + (size_t)DAGU_AUDIO_OUT_CHANNELS * (size_t)i;
            for (UINT32 ch = 0; ch < DAGU_AUDIO_OUT_CHANNELS; ++ch) {
                const INT16 mixed = toS16((Float32)dst[ch] / 32767.0f + frameSrc[ch] * g);
                dst[ch] = mixed;
                const Float32 a = fabsf((Float32)mixed / 32767.0f);
                if (a > peak) peak = a;
            }
        }
        const UINT32 p = (UINT32)(fminf(peak, 1.0f) * 32767.0f);
        if (p > diag->mix_peak) diag->mix_peak = p;
        gCurrentGain = targetGain;
        if (t > __atomic_load_n(&gControl->out_written, __ATOMIC_RELAXED)) {
            __atomic_store_n(&gControl->out_written, t, __ATOMIC_RELEASE);
        }
        gControl->out_written_host = host;
    } else if (op == kAudioServerPlugInIOOperationReadInput && stream == kInStream && gInAvailable) {
        if (!gIn) return kAudioHardwareNotRunningError;
        Float32 *dst = mainBuf;
        /* Lock-free route snapshot for the realtime thread: the selected channel count and the
         * physical ring channel feeding each output slot. */
        const UINT32 packed = atomic_load_explicit(&gMicRoutePacked, memory_order_acquire);
        UINT32 outCh = (packed >> 8) & 0xFFu;
        if (outCh < 1u || outCh > DAGU_AUDIO_IN_CHANNELS) outCh = 1u;
        UINT32 physMap[2] = { packed & 0xFu, (packed >> 4) & 0xFu };
        for (UINT32 ch = 0; ch < 2u; ++ch) {
            if (physMap[ch] >= DAGU_AUDIO_IN_CHANNELS) physMap[ch] = 0u;
        }
        /* The kernel clears IN_RUNNING before it stops publishing in_written; hand CoreAudio
         * silence instead of stale/in-flight capture data once capture has stopped. */
        if ((__atomic_load_n(&gControl->state, __ATOMIC_ACQUIRE) & DAGU_AUDIO_STATE_IN_RUNNING) == 0u) {
            memset(dst, 0, (size_t)frames * (size_t)outCh * sizeof(Float32));
            return 0;
        }
        const INT32 behind = (INT32)(nowFrames - (INT64)info->mInputTime.mSampleTime);
        if (!diag->io_reads || behind < diag->behind_min) diag->behind_min = behind;
        if (!diag->io_reads || behind > diag->behind_max) diag->behind_max = behind;
        diag->io_reads += 1;
        UINT64 t = (UINT64)info->mInputTime.mSampleTime;
        const UINT64 written = __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE);
        if (t + (UINT64)frames > written) diag->in_misses += 1;
        for (UINT32 i = 0; i < frames; ++i, ++t) {
            Float32 *frameDst = dst + (size_t)outCh * (size_t)i;
            if (t < written) {
                const INT16 *frameSrc =
                    gIn + (size_t)DAGU_AUDIO_IN_CHANNELS * (size_t)(t % DAGU_AUDIO_RING_FRAMES);
                for (UINT32 ch = 0; ch < outCh; ++ch) {
                    frameDst[ch] = (Float32)frameSrc[physMap[ch]] / 32768.0f;
                }
            } else {
                for (UINT32 ch = 0; ch < outCh; ++ch) frameDst[ch] = 0.0f;
            }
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
