/*
 * Host unit test for package/drivers/Audio/userland/DaguAudioPlugIn.c.
 *
 * The plug-in is compiled into this translation unit so the test can drive its property
 * handlers and its realtime ReadInput path against a fake DaguAudioControl page and a fake
 * 2-ch input ring, without an IOKit service. It pins the J120 SubPortPolicy contract:
 *   - device-level 'ssrc' is a 4*N-byte array (1 or 2 mic IDs, no duplicates),
 *   - switching 1<->2 channels updates the device 'sfmt'/'slay' geometry and notifies both
 *     the kMicDevice and the kInStream format predicates,
 *   - kInStream always advertises both 1-ch and 2-ch available formats,
 *   - ReadInput writes exactly the active channel count and routes each slot from its
 *     physical ring channel (ch0='imi1', ch1='imi2').
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/CoreAudioTypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "../userland/DaguAudioPlugIn.c"

static UINT32 gChecks;
static UINT32 gFails;

#define CHECK(cond)                                                            \
    do {                                                                       \
        gChecks++;                                                             \
        if (!(cond)) {                                                         \
            gFails++;                                                          \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
        }                                                                      \
    } while (0)

#define MAX_NOTIFY_CALLS 16u
#define MAX_NOTIFY_ADDRS 16u

typedef struct {
    AudioObjectID object;
    UINT32 count;
    AudioObjectPropertyAddress addr[MAX_NOTIFY_ADDRS];
} NotifyCall;

static NotifyCall gCalls[MAX_NOTIFY_CALLS];
static UINT32 gCallCount;

static OSStatus fakePropertiesChanged(AudioServerPlugInHostRef host, AudioObjectID object, UInt32 count,
                                      const AudioObjectPropertyAddress *addrs) {
    (void)host;
    if (gCallCount < MAX_NOTIFY_CALLS) {
        NotifyCall *c = &gCalls[gCallCount];
        c->object = object;
        c->count = count < MAX_NOTIFY_ADDRS ? count : MAX_NOTIFY_ADDRS;
        for (UINT32 i = 0; i < c->count; ++i) c->addr[i] = addrs[i];
    }
    gCallCount++;
    return 0;
}

static AudioServerPlugInHostInterface gFakeHost;
static UINT8 gPage[4096] __attribute__((aligned(4096)));
static INT16 gInRing[DAGU_AUDIO_RING_FRAMES * DAGU_AUDIO_IN_CHANNELS];

static void resetNotify(void) {
    memset(gCalls, 0, sizeof gCalls);
    gCallCount = 0;
}

static const NotifyCall *findNotifyCall(AudioObjectID object) {
    for (UINT32 i = 0; i < gCallCount && i < MAX_NOTIFY_CALLS; ++i) {
        if (gCalls[i].object == object) return &gCalls[i];
    }
    return NULL;
}

static BOOL hasNotifyAddress(const NotifyCall *c, UINT32 selector, UINT32 scope) {
    for (UINT32 i = 0; i < c->count; ++i) {
        if (c->addr[i].mSelector == selector && c->addr[i].mScope == scope &&
            c->addr[i].mElement == kAudioObjectPropertyElementMain) {
            return true;
        }
    }
    return false;
}

static AudioObjectPropertyAddress makeAddr(UINT32 selector, UINT32 scope) {
    AudioObjectPropertyAddress a;
    a.mSelector = selector;
    a.mScope = scope;
    a.mElement = kAudioObjectPropertyElementMain;
    return a;
}

static OSStatus getData(AudioObjectID o, UINT32 selector, UINT32 scope, void *out, UINT32 cap, UINT32 *written) {
    AudioObjectPropertyAddress a = makeAddr(selector, scope);
    return GetPropertyData(NULL, o, 0, &a, 0, NULL, cap, written, out);
}

static OSStatus getSize(AudioObjectID o, UINT32 selector, UINT32 scope, UINT32 *size) {
    AudioObjectPropertyAddress a = makeAddr(selector, scope);
    return GetPropertyDataSize(NULL, o, 0, &a, 0, NULL, size);
}

static OSStatus setData(AudioObjectID o, UINT32 selector, UINT32 scope, const void *data, UINT32 size) {
    AudioObjectPropertyAddress a = makeAddr(selector, scope);
    return SetPropertyData(NULL, o, 0, &a, 0, NULL, size, data);
}

static OSStatus setMicSources(const UINT32 *ids, UINT32 count) {
    return setData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, ids,
                   count * (UINT32)sizeof(UINT32));
}

static void resetAll(void) {
    memset(gPage, 0, sizeof gPage);
    gControl = (DaguAudioControl *)gPage;
    gControl->in_channels = DAGU_AUDIO_IN_CHANNELS;
    gControl->state = DAGU_AUDIO_STATE_IN_RUNNING;
    gControl->in_anchor_host = UINT64_MAX;
    gControl->out_anchor_host = UINT64_MAX;
    gControl->in_written = 0;
    gIn = gInRing;
    gInAvailable = true;
    gHostTicksPerFrame = 1.0;
    gMicActiveSources[0] = kMicDataSourceID;
    gMicActiveSources[1] = 0u;
    gMicActiveCount = 1u;
    atomic_store_explicit(&gMicRoutePacked, (1u << 8) | 0u, memory_order_release);
    memset(&gFakeHost, 0, sizeof gFakeHost);
    gFakeHost.PropertiesChanged = fakePropertiesChanged;
    gHost = &gFakeHost;
    resetNotify();
}

static void checkRoutingNotification(void) {
    CHECK(gCallCount == 3u);

    const NotifyCall *dev = findNotifyCall(kMicDevice);
    CHECK(dev != NULL);
    if (dev) {
        CHECK(dev->count == 6u);
        CHECK(hasNotifyAddress(dev, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput));
        CHECK(hasNotifyAddress(dev, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeGlobal));
        CHECK(hasNotifyAddress(dev, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeGlobal));
        CHECK(hasNotifyAddress(dev, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput));
        CHECK(hasNotifyAddress(dev, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput));
        CHECK(hasNotifyAddress(dev, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeGlobal));
    }

    const NotifyCall *st = findNotifyCall(kInStream);
    CHECK(st != NULL);
    if (st) {
        CHECK(st->count == 4u);
        CHECK(hasNotifyAddress(st, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal));
        CHECK(hasNotifyAddress(st, kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal));
        CHECK(hasNotifyAddress(st, kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal));
        CHECK(hasNotifyAddress(st, kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal));
    }

    const NotifyCall *ctl = findNotifyCall(kMicDataSource);
    CHECK(ctl != NULL);
    if (ctl) {
        CHECK(ctl->count == 1u);
        CHECK(hasNotifyAddress(ctl, kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal));
    }
}

static void checkMicSources(const UINT32 *expect, UINT32 count) {
    UINT32 buf[2] = {0xaaaaaaaa, 0xbbbbbbbb};
    UINT32 written = 0;
    OSStatus r = getData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, buf,
                         (UINT32)sizeof buf, &written);
    CHECK(r == 0);
    CHECK(written == count * (UINT32)sizeof(UINT32));
    for (UINT32 i = 0; i < count; ++i) CHECK(buf[i] == expect[i]);
    if (count == 1u) CHECK(buf[1] == 0xbbbbbbbbu);

    UINT32 size = 0;
    r = getSize(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, &size);
    CHECK(r == 0 && size == count * (UINT32)sizeof(UINT32));

    /* A buffer smaller than the advertised array is rejected. */
    if (count == 2u) {
        UINT32 small = 0;
        written = 0;
        r = getData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, &small,
                    (UINT32)sizeof small, &written);
        CHECK(r == kAudioHardwareBadPropertySizeError);
    }

    UINT32 current = 0;
    written = 0;
    r = getData(kMicDataSource, kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal,
                &current, (UINT32)sizeof current, &written);
    CHECK(r == 0 && written == (UINT32)sizeof(UINT32) && current == expect[0]);
}

static void checkDeviceFormat(UINT32 channels) {
    AudioStreamBasicDescription f;
    memset(&f, 0xa5, sizeof f);
    UINT32 written = 0;
    OSStatus r = getData(kMicDevice, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput, &f,
                         (UINT32)sizeof f, &written);
    CHECK(r == 0 && written == (UINT32)sizeof f);
    CHECK(f.mSampleRate == (Float64)DAGU_AUDIO_SAMPLE_RATE);
    CHECK(f.mFormatID == kAudioFormatLinearPCM);
    CHECK(f.mChannelsPerFrame == channels);
    CHECK(f.mBitsPerChannel == 32u);
    CHECK(f.mBytesPerFrame == 4u * channels);
    CHECK(f.mFramesPerPacket == 1u);

    UINT32 size = 0;
    r = getSize(kMicDevice, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput, &size);
    CHECK(r == 0 && size == (UINT32)sizeof f);

    /* Device-level 'sfmt' exists for the matching direction only. */
    memset(&f, 0, sizeof f);
    written = 0;
    r = getData(kMicDevice, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeOutput, &f,
                (UINT32)sizeof f, &written);
    CHECK(r == kAudioHardwareUnknownPropertyError);

    memset(&f, 0, sizeof f);
    written = 0;
    r = getData(kMicDevice, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeGlobal, &f,
                (UINT32)sizeof f, &written);
    CHECK(r == 0 && written == (UINT32)sizeof f && f.mChannelsPerFrame == channels);
}

static void checkMicSlay(UINT32 channels) {
    UINT8 buf[64];
    UINT32 written = 0;
    OSStatus r = getData(kMicDevice, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput,
                         buf, (UINT32)sizeof buf, &written);
    CHECK(r == 0);
    CHECK(written == (UINT32)(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer)));
    const AudioBufferList *bl = (const AudioBufferList *)buf;
    CHECK(bl->mNumberBuffers == 1u);
    CHECK(bl->mBuffers[0].mNumberChannels == channels);
    CHECK(bl->mBuffers[0].mDataByteSize == 0u);
    CHECK(bl->mBuffers[0].mData == NULL);

    UINT32 size = 0;
    r = getSize(kMicDevice, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput, &size);
    CHECK(r == 0 && size == written);

    /* Opposite direction: one valid empty AudioBufferList, no error. */
    memset(buf, 0x5a, sizeof buf);
    written = 0;
    r = getData(kMicDevice, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput, buf,
                (UINT32)sizeof buf, &written);
    CHECK(r == 0);
    CHECK(written == (UINT32)offsetof(AudioBufferList, mBuffers));
    CHECK(((const AudioBufferList *)buf)->mNumberBuffers == 0u);
}

static void checkSpeakerGeometry(void) {
    AudioStreamBasicDescription f;
    UINT32 written = 0;
    OSStatus r = getData(kSpeakerDevice, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeOutput,
                         &f, (UINT32)sizeof f, &written);
    CHECK(r == 0 && written == (UINT32)sizeof f);
    CHECK(f.mChannelsPerFrame == DAGU_AUDIO_OUT_CHANNELS);
    CHECK(f.mBytesPerFrame == 4u * DAGU_AUDIO_OUT_CHANNELS);

    memset(&f, 0, sizeof f);
    written = 0;
    r = getData(kSpeakerDevice, kDaguDevicePropertyStreamFormat, kAudioObjectPropertyScopeInput, &f,
                (UINT32)sizeof f, &written);
    CHECK(r == kAudioHardwareUnknownPropertyError);

    UINT8 buf[64];
    written = 0;
    r = getData(kSpeakerDevice, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput,
                buf, (UINT32)sizeof buf, &written);
    CHECK(r == 0);
    CHECK(written == (UINT32)(offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer)));
    const AudioBufferList *bl = (const AudioBufferList *)buf;
    CHECK(bl->mNumberBuffers == 1u);
    CHECK(bl->mBuffers[0].mNumberChannels == DAGU_AUDIO_OUT_CHANNELS);

    memset(buf, 0x5a, sizeof buf);
    written = 0;
    r = getData(kSpeakerDevice, kDaguDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput,
                buf, (UINT32)sizeof buf, &written);
    CHECK(r == 0);
    CHECK(written == (UINT32)offsetof(AudioBufferList, mBuffers));
    CHECK(((const AudioBufferList *)buf)->mNumberBuffers == 0u);

    /* The speaker DataSource stays a scalar 4-byte property. */
    UINT32 speaker = 0;
    written = 0;
    r = getData(kSpeakerDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, &speaker,
                (UINT32)sizeof speaker, &written);
    CHECK(r == 0 && written == (UINT32)sizeof(UINT32) && speaker == kSpeakerDataSourceID);
}

static void checkPreferred(UINT32 channels) {
    UINT32 stereo[2] = {0u, 0u};
    UINT32 written = 0;
    OSStatus r = getData(kMicDevice, kAudioDevicePropertyPreferredChannelsForStereo,
                         kAudioObjectPropertyScopeInput, stereo, (UINT32)sizeof stereo, &written);
    CHECK(r == 0 && written == (UINT32)sizeof stereo);
    CHECK(stereo[0] == 1u);
    CHECK(stereo[1] == (channels == 1u ? 1u : 2u));

    UINT8 layoutBuf[160];
    written = 0;
    r = getData(kMicDevice, kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeInput,
                layoutBuf, (UINT32)sizeof layoutBuf, &written);
    CHECK(r == 0);
    const UINT32 expectBytes =
        (UINT32)(offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription));
    CHECK(written == expectBytes);
    const AudioChannelLayout *l = (const AudioChannelLayout *)layoutBuf;
    CHECK(l->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions);
    CHECK(l->mNumberChannelDescriptions == channels);
    if (channels == 1u) {
        CHECK(l->mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Mono);
    } else {
        CHECK(l->mChannelDescriptions[0].mChannelLabel == kAudioChannelLabel_Left);
        CHECK(l->mChannelDescriptions[1].mChannelLabel == kAudioChannelLabel_Right);
    }
}

static void checkStreamFormats(UINT32 active) {
    AudioStreamBasicDescription f;
    UINT32 written = 0;
    OSStatus r = getData(kInStream, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, &f,
                         (UINT32)sizeof f, &written);
    CHECK(r == 0 && written == (UINT32)sizeof f);
    CHECK(f.mSampleRate == (Float64)DAGU_AUDIO_SAMPLE_RATE && f.mChannelsPerFrame == active);
    memset(&f, 0, sizeof f);
    written = 0;
    r = getData(kInStream, kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, &f,
                (UINT32)sizeof f, &written);
    CHECK(r == 0 && written == (UINT32)sizeof f);
    CHECK(f.mSampleRate == (Float64)DAGU_AUDIO_SAMPLE_RATE && f.mChannelsPerFrame == active);

    AudioStreamRangedDescription avail[2];
    memset(avail, 0, sizeof avail);
    written = 0;
    r = getData(kInStream, kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal,
                avail, (UINT32)sizeof avail, &written);
    CHECK(r == 0 && written == (UINT32)sizeof avail);
    CHECK(avail[0].mFormat.mChannelsPerFrame == 1u);
    CHECK(avail[1].mFormat.mChannelsPerFrame == 2u);
    CHECK(avail[0].mFormat.mSampleRate == (Float64)DAGU_AUDIO_SAMPLE_RATE);
    CHECK(avail[1].mFormat.mSampleRate == (Float64)DAGU_AUDIO_SAMPLE_RATE);
    CHECK(avail[0].mSampleRateRange.mMinimum == (Float64)DAGU_AUDIO_SAMPLE_RATE);
    CHECK(avail[0].mSampleRateRange.mMaximum == (Float64)DAGU_AUDIO_SAMPLE_RATE);

    /* A one-entry buffer must be rejected for the 2-entry mic list. */
    AudioStreamRangedDescription tiny;
    written = 0;
    r = getData(kInStream, kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal, &tiny,
                (UINT32)sizeof tiny, &written);
    CHECK(r == kAudioHardwareBadPropertySizeError);

    memset(avail, 0, sizeof avail);
    written = 0;
    r = getData(kInStream, kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal,
                avail, (UINT32)sizeof avail, &written);
    CHECK(r == 0 && written == (UINT32)sizeof avail);
    CHECK(avail[0].mFormat.mChannelsPerFrame == 1u && avail[1].mFormat.mChannelsPerFrame == 2u);

    UINT32 size = 0;
    r = getSize(kInStream, kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal, &size);
    CHECK(r == 0 && size == (UINT32)sizeof(AudioStreamRangedDescription) * 2u);

    /* kOutStream keeps one 4-ch entry. */
    AudioStreamRangedDescription outAvail[2];
    memset(outAvail, 0, sizeof outAvail);
    written = 0;
    r = getData(kOutStream, kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal,
                outAvail, (UINT32)sizeof outAvail, &written);
    CHECK(r == 0 && written == (UINT32)sizeof(AudioStreamRangedDescription));
    CHECK(outAvail[0].mFormat.mChannelsPerFrame == DAGU_AUDIO_OUT_CHANNELS);

    /* Format negotiation accepts the current active channel count and rejects the other. */
    const AudioStreamBasicDescription activeFmt = streamFormat(active);
    r = setData(kInStream, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, &activeFmt,
                (UINT32)sizeof activeFmt);
    CHECK(r == 0);
    r = setData(kInStream, kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, &activeFmt,
                (UINT32)sizeof activeFmt);
    CHECK(r == 0);
    const AudioStreamBasicDescription otherFmt = streamFormat(active == 1u ? 2u : 1u);
    r = setData(kInStream, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, &otherFmt,
                (UINT32)sizeof otherFmt);
    CHECK(r == kAudioDeviceUnsupportedFormatError);
}

static void fillRing(void) {
    for (UINT32 i = 0; i < DAGU_AUDIO_RING_FRAMES; ++i) {
        gInRing[2u * i] = 16384;   /* +0.5 in ch0 ('imi1') */
        gInRing[2u * i + 1u] = -16384; /* -0.5 in ch1 ('imi2') */
    }
}

static void readInput(UINT32 frames, Float32 *out) {
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof info);
    info.mInputTime.mSampleTime = 0;
    const OSStatus r = DoIOOperation(NULL, kMicDevice, kInStream, 0,
                                     kAudioServerPlugInIOOperationReadInput, frames, &info, out, NULL);
    CHECK(r == 0);
}

static void fillSentinel(Float32 *buf, UINT32 count) {
    for (UINT32 i = 0; i < count; ++i) buf[i] = -99.0f;
}

int main(void) {
    resetAll();

    /* ---- default: single {'imi1'} = 1 channel ---- */
    CHECK(activeMicChannels() == 1u);
    CHECK(gMicActiveCount == 1u);
    CHECK(gMicActiveSources[0] == kMicDataSourceID);
    CHECK(gMicActiveSources[1] == 0u);
    CHECK(atomic_load_explicit(&gMicRoutePacked, memory_order_acquire) == ((1u << 8) | 0u));

    UINT32 oneI1[1] = {kMicDataSourceID};
    UINT32 oneI2[1] = {kMicDataSourceID2};
    UINT32 both[2] = {kMicDataSourceID, kMicDataSourceID2};
    UINT32 reversed[2] = {kMicDataSourceID2, kMicDataSourceID};

    checkMicSources(oneI1, 1u);
    checkDeviceFormat(1u);
    checkMicSlay(1u);
    checkPreferred(1u);
    checkStreamFormats(1u);
    checkSpeakerGeometry();

    /* A single-element write for the already-active source is a no-op (no notification). */
    resetNotify();
    CHECK(setMicSources(oneI1, 1u) == 0);
    CHECK(gCallCount == 0u);

    /* ---- 8-byte {'imi1','imi2'} -> 2 channels + notifications ---- */
    resetNotify();
    CHECK(setMicSources(both, 2u) == 0);
    CHECK(activeMicChannels() == 2u);
    CHECK(gMicActiveCount == 2u);
    CHECK(gMicActiveSources[0] == kMicDataSourceID);
    CHECK(gMicActiveSources[1] == kMicDataSourceID2);
    CHECK(atomic_load_explicit(&gMicRoutePacked, memory_order_acquire) == ((2u << 8) | 0u | (1u << 4)));
    checkRoutingNotification();
    checkMicSources(both, 2u);
    checkDeviceFormat(2u);
    checkMicSlay(2u);
    checkPreferred(2u);
    checkStreamFormats(2u);

    /* ---- 4-byte {'imi2'} -> 1 channel sourced from physical ring ch1 ---- */
    resetNotify();
    CHECK(setMicSources(oneI2, 1u) == 0);
    CHECK(activeMicChannels() == 1u);
    CHECK(gMicActiveCount == 1u);
    CHECK(gMicActiveSources[0] == kMicDataSourceID2);
    CHECK(gMicActiveSources[1] == 0u);
    CHECK(atomic_load_explicit(&gMicRoutePacked, memory_order_acquire) == ((1u << 8) | 1u));
    checkRoutingNotification();
    checkMicSources(oneI2, 1u);
    checkDeviceFormat(1u);
    checkMicSlay(1u);
    checkPreferred(1u);
    checkStreamFormats(1u);

    /* ---- slot order is preserved: {'imi2','imi1'} ---- */
    resetNotify();
    CHECK(setMicSources(reversed, 2u) == 0);
    CHECK(activeMicChannels() == 2u);
    CHECK(atomic_load_explicit(&gMicRoutePacked, memory_order_acquire) == ((2u << 8) | 1u | (0u << 4)));
    checkRoutingNotification();
    checkMicSources(reversed, 2u);

    /* ---- invalid writes are rejected without touching state ---- */
    resetNotify();
    const UINT32 dup[2] = {kMicDataSourceID, kMicDataSourceID};
    const UINT32 dup2[2] = {kMicDataSourceID2, kMicDataSourceID2};
    const UINT32 unknown[1] = {0x12345678u};
    const UINT32 three[3] = {kMicDataSourceID, kMicDataSourceID2, kMicDataSourceID};
    CHECK(setMicSources(dup, 2u) == kAudioHardwareIllegalOperationError);
    CHECK(setMicSources(dup2, 2u) == kAudioHardwareIllegalOperationError);
    CHECK(setMicSources(unknown, 1u) == kAudioHardwareIllegalOperationError);
    CHECK(setMicSources(three, 3u) == kAudioHardwareIllegalOperationError);
    CHECK(setData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, NULL, 0u) ==
          kAudioHardwareBadPropertySizeError);
    CHECK(setData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, NULL, 2u) ==
          kAudioHardwareBadPropertySizeError);
    CHECK(setData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeInput, NULL, 6u) ==
          kAudioHardwareBadPropertySizeError);
    CHECK(setData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, both,
                  (UINT32)sizeof both) == kAudioHardwareUnknownPropertyError);
    CHECK(gCallCount == 0u);
    CHECK(activeMicChannels() == 2u);
    CHECK(gMicActiveCount == 2u);
    CHECK(gMicActiveSources[0] == kMicDataSourceID2);
    CHECK(gMicActiveSources[1] == kMicDataSourceID);

    /* Wrong-direction read of the mic 'ssrc' is unknown, not a bogus array. */
    UINT32 tmp[2];
    UINT32 written = 0;
    CHECK(getData(kMicDevice, kDaguDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, tmp,
                  (UINT32)sizeof tmp, &written) == kAudioHardwareUnknownPropertyError);

    /* ---- the control's CurrentItem is a single-element view of the same state ---- */
    resetNotify();
    CHECK(setData(kMicDataSource, kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal,
                  oneI1, (UINT32)sizeof oneI1) == 0);
    CHECK(activeMicChannels() == 1u);
    CHECK(gMicActiveCount == 1u && gMicActiveSources[0] == kMicDataSourceID && gMicActiveSources[1] == 0u);
    CHECK(atomic_load_explicit(&gMicRoutePacked, memory_order_acquire) == ((1u << 8) | 0u));
    checkRoutingNotification();
    checkMicSources(oneI1, 1u);

    resetNotify();
    CHECK(setData(kMicDataSource, kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal,
                  &unknown[0], (UINT32)sizeof(UINT32)) == kAudioHardwareIllegalOperationError);
    CHECK(gCallCount == 0u);
    CHECK(activeMicChannels() == 1u);
    CHECK(setData(kMicDataSource, kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal,
                  NULL, 0u) == kAudioHardwareBadPropertySizeError);

    /* ---- ReadInput: sample routing follows the selected slot order ---- */
    fillRing();
    gControl->state = DAGU_AUDIO_STATE_IN_RUNNING;
    gControl->in_written = 8u;

    Float32 out[16];
    CHECK(setMicSources(oneI1, 1u) == 0);
    fillSentinel(out, 16u);
    readInput(4u, out);
    CHECK(out[0] == 0.5f && out[1] == 0.5f && out[2] == 0.5f && out[3] == 0.5f);
    CHECK(out[4] == -99.0f);

    CHECK(setMicSources(oneI2, 1u) == 0);
    fillSentinel(out, 16u);
    readInput(4u, out);
    CHECK(out[0] == -0.5f && out[1] == -0.5f && out[2] == -0.5f && out[3] == -0.5f);
    CHECK(out[4] == -99.0f);

    CHECK(setMicSources(both, 2u) == 0);
    fillSentinel(out, 16u);
    readInput(2u, out);
    CHECK(out[0] == 0.5f && out[1] == -0.5f && out[2] == 0.5f && out[3] == -0.5f);
    CHECK(out[4] == -99.0f);

    CHECK(setMicSources(reversed, 2u) == 0);
    fillSentinel(out, 16u);
    readInput(2u, out);
    CHECK(out[0] == -0.5f && out[1] == 0.5f && out[2] == -0.5f && out[3] == 0.5f);
    CHECK(out[4] == -99.0f);

    /* Frames past in_written are zeroed, not stale data. */
    gControl->in_written = 1u;
    CHECK(setMicSources(both, 2u) == 0);
    fillSentinel(out, 16u);
    readInput(2u, out);
    CHECK(out[0] == 0.5f && out[1] == -0.5f && out[2] == 0.0f && out[3] == 0.0f);

    /* IN_RUNNING cleared: the plug-in hands out silence for exactly outCh frames. */
    gControl->state = 0u;
    gControl->in_written = 8u;
    CHECK(setMicSources(oneI1, 1u) == 0);
    fillSentinel(out, 16u);
    readInput(3u, out);
    CHECK(out[0] == 0.0f && out[1] == 0.0f && out[2] == 0.0f);
    CHECK(out[3] == -99.0f);

    /* Packed count clamps to 1..2 and a corrupt physical map clamps to ch0/ch1. */
    gControl->state = DAGU_AUDIO_STATE_IN_RUNNING;
    atomic_store_explicit(&gMicRoutePacked, 0u, memory_order_release);
    CHECK(activeMicChannels() == 1u);
    fillSentinel(out, 16u);
    readInput(2u, out);
    CHECK(out[0] == 0.5f && out[1] == 0.5f);

    atomic_store_explicit(&gMicRoutePacked, (3u << 8) | 0u, memory_order_release);
    CHECK(activeMicChannels() == 2u);
    fillSentinel(out, 16u);
    readInput(2u, out);
    CHECK(out[0] == 0.5f && out[1] == 0.5f);

    atomic_store_explicit(&gMicRoutePacked, (2u << 8) | 1u | (0u << 4), memory_order_release);
    fillSentinel(out, 16u);
    readInput(1u, out);
    CHECK(out[0] == -0.5f && out[1] == 0.5f);

    resetAll();

    if (gFails) {
        printf("audio plugin: %u checks, %u FAILED\n", gChecks, gFails);
        return 1;
    }
    printf("audio plugin: %u checks\n", gChecks);
    return 0;
}
