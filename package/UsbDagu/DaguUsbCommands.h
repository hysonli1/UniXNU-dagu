// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded reply ring, tiny text helpers, the framebuffer capture state and the GSC1
// encoder. Included by DaguUsbCdc.cpp *inside* its anonymous namespace, so everything here
// is private to that translation unit (the reference board split it the same way).
//
// The capture path reads the firmware framebuffer through PE_current_console() rather than
// through the display pipeline: this console has to work at a stage where no compositor
// exists yet, and the GOP mapping it gets is the same physical window UEFI left behind.
#ifndef DAGU_USB_COMMANDS_H
#define DAGU_USB_COMMANDS_H

// A single-producer/single-consumer ring of bytes waiting to go out on Bulk IN.
// The producer is the USB thread itself (a command handler or the log pump), so no lock is
// needed: nothing else ever touches it.
struct DaguUsbReplyRing {
    UINT8 *buf;
    UINT32 cap;
    UINT32 head;
    UINT32 tail;
    UINT32 used;

    VOID reset()
    {
        head = tail = used = 0;
    }

    UINT32 freeBytes() const
    {
        return cap - used;
    }

    // All-or-nothing: a partial write would leave a half command reply on the wire, so the
    // caller is expected to check freeBytes() first and either shrink the payload or wait.
    bool write(const VOID *src, UINT32 len)
    {
        if (len > freeBytes()) return false;
        const UINT8 *p = static_cast<const UINT8 *>(src);
        for (UINT32 i = 0; i < len; ++i) {
            buf[head] = p[i];
            head = (head + 1u == cap) ? 0u : (head + 1u);
        }
        used += len;
        return true;
    }

    VOID writeStr(const CHAR8 *s)
    {
        if (!s) return;
        UINT32 n = 0;
        while (s[n]) ++n;
        (void)write(s, n);
    }

    UINT32 pop(UINT8 *dst, UINT32 maxLen)
    {
        UINT32 n = used < maxLen ? used : maxLen;
        for (UINT32 i = 0; i < n; ++i) {
            dst[i] = buf[tail];
            tail = (tail + 1u == cap) ? 0u : (tail + 1u);
        }
        used -= n;
        return n;
    }
};

static bool daguStrEq(const CHAR8 *a, const CHAR8 *b)
{
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool daguStrStarts(const CHAR8 *s, const CHAR8 *prefix)
{
    while (*prefix) {
        if (*s != *prefix) return false;
        ++s;
        ++prefix;
    }
    return true;
}

// Parse one unsigned decimal run and advance the cursor past it. `ok` is false when the
// cursor is not on a digit; a command that needs two numbers checks both.
static UINT32 daguParseUint(const CHAR8 *&p, bool *ok)
{
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') {
        *ok = false;
        return 0;
    }
    UINT32 v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<UINT32>(*p - '0');
        ++p;
    }
    *ok = true;
    return v;
}

// The framebuffer as GSC1 needs it: the mapped base, the *source* geometry, and the
// downscale/rate knobs a client can set with screen.configure.
struct DaguUsbScreenState {
    UINT32 frameId;
    UINT32 maxEdge;
    UINT32 maxFps;
    bool streaming;
    UINT64 nextFrameTick;
    UINT8 *rgbBuf;
    UINT32 rgbCap;
    IOMemoryMap *fbMap;
    volatile const UINT32 *fbVirt;
    UINT32 fbWidth;
    UINT32 fbHeight;
    UINT32 fbRowPixels;

    VOID init(UINT8 *buf, UINT32 cap)
    {
        frameId = 0;
        // 1600x2560 is this panel; an 800-pixel long edge keeps one frame near 1 MiB of
        // RGB565 and still reads on a phone-sized viewer.
        maxEdge = 800;
        maxFps = 2;
        streaming = false;
        nextFrameTick = 0;
        rgbBuf = buf;
        rgbCap = cap;
        fbMap = nullptr;
        fbVirt = nullptr;
        fbWidth = 0;
        fbHeight = 0;
        fbRowPixels = 0;
    }

    // Map the firmware console lazily: it only exists once the display glue has published
    // it, and a client asking for screen.snapshot before that must get "unavailable", not a
    // stale pointer. v_depth is checked because the pixel unpacking below assumes BGRA8888;
    // v_rowBytes is checked so the row stride arithmetic cannot walk off the mapping.
    bool ensureFbMapped()
    {
        if (fbVirt) return true;
        PE_Video video = {};
        if (PE_current_console(&video) != 0 || !video.v_baseAddr ||
            video.v_width < 64 || video.v_height < 64 || video.v_depth != 32 ||
            video.v_rotate != 0 ||
            video.v_rowBytes < video.v_width * 4u) {
            return false;
        }
        const UINT64 bytes = static_cast<UINT64>(video.v_rowBytes) * video.v_height;
        if (!bytes) return false;
        IODeviceMemory *mem = IODeviceMemory::withRange(video.v_baseAddr, bytes);
        if (!mem) return false;
        // Write-combining, not write-back: the display pipeline is writing this same memory
        // and a write-back mapping would need clean/invalidate around every read.
        fbMap = mem->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        mem->release();
        if (!fbMap) return false;
        fbVirt = reinterpret_cast<volatile const UINT32 *>(fbMap->getVirtualAddress());
        fbWidth = static_cast<UINT32>(video.v_width);
        fbHeight = static_cast<UINT32>(video.v_height);
        fbRowPixels = static_cast<UINT32>(video.v_rowBytes / 4u);
        return fbVirt != nullptr;
    }
};

// Downscale the framebuffer (nearest neighbour: no filter state, no allocation, and a
// screenshot does not need resampling quality) into RGB565 and queue it as GSC1 chunks.
//
// Every limit below mirrors the decoder's own validation, so a frame this function emits is
// one debug_screen.py's ScreenWire accepts: total == w*h*2, 1 <= size <= MAX_CHUNK,
// width <= MAX_WIDTH, height <= MAX_HEIGHT, and offset+size <= total.
static bool daguUsbCaptureAndQueueGsc1(DaguUsbScreenState &sc, DaguUsbReplyRing &reply,
                                       bool isSnapshot)
{
    if (!sc.rgbBuf || !sc.ensureFbMapped()) {
        if (isSnapshot) reply.writeStr("[usb] SCREEN: unavailable (framebuffer not mapped)\r\n");
        return false;
    }
    // dpu-scanout=2: the DPU scans the compositor's surface, not this framebuffer, so ask the
    // display driver to copy the surface it is showing back into the framebuffer before reading it.
    // The copy runs on the display workloop; with a build that has no direct scanout the weak
    // import is empty and the framebuffer already holds the picture. Without this, a snapshot (or
    // the screen.start stream) would show the stale boot pixels forever.
    if (&native_legacy_direct_snapshot) native_legacy_direct_snapshot();
    const UINT32 srcW = sc.fbWidth;
    const UINT32 srcH = sc.fbHeight;
    const UINT32 rowPixels = sc.fbRowPixels;
    volatile const UINT32 *fb = sc.fbVirt;

    UINT32 edge = sc.maxEdge;
    if (edge < GSC1_MIN_EDGE) edge = GSC1_MIN_EDGE;
    if (edge > GSC1_MAX_WIDTH) edge = GSC1_MAX_WIDTH;

    UINT32 outW = srcW >= srcH ? edge : (edge * srcW) / srcH;
    UINT32 outH = srcW >= srcH ? (edge * srcH) / srcW : edge;
    if (outW < 1u) outW = 1u;
    if (outW > GSC1_MAX_WIDTH) {
        outW = GSC1_MAX_WIDTH;
        outH = (GSC1_MAX_WIDTH * srcH) / srcW;
    }
    if (outH < 1u) outH = 1u;
    if (outH > GSC1_MAX_HEIGHT) outH = GSC1_MAX_HEIGHT;

    UINT32 total = outW * outH * 2u;
    // Shrink until the frame fits the scratch buffer. Both dimensions shrink by 3/4 so the
    // aspect ratio is preserved and the PNG the host writes is not distorted.
    while (total > sc.rgbCap && outW > GSC1_MIN_EDGE && outH > 100u) {
        outW = (outW * 3u) / 4u;
        outH = (outH * 3u) / 4u;
        total = outW * outH * 2u;
    }
    // One 44-byte header per chunk plus the payload; the slack keeps a snapshot's trailing
    // status line from being dropped by a perfectly full ring.
    const UINT32 chunks = (total + GSC1_MAX_CHUNK - 1u) / GSC1_MAX_CHUNK;
    const UINT32 wireNeeded = total + chunks * 44u + 128u;
    if (total > sc.rgbCap || reply.freeBytes() < wireNeeded) return false;

    for (UINT32 y = 0; y < outH; ++y) {
        const UINT32 sy = (y * srcH) / outH;
        volatile const UINT32 *row = fb + static_cast<UINTN>(sy) * rowPixels;
        UINT8 *dst = sc.rgbBuf + static_cast<UINTN>(y) * outW * 2u;
        for (UINT32 x = 0; x < outW; ++x) {
            const UINT32 sx = (x * srcW) / outW;
            const UINT32 px = row[sx];
            // The panel is BGRA8888 (XRGB in a 32-bit word): byte 0 blue, 1 green, 2 red.
            const UINT32 b = (px >> 0) & 0xFFu;
            const UINT32 g = (px >> 8) & 0xFFu;
            const UINT32 r = (px >> 16) & 0xFFu;
            const UINT16 rgb565 = static_cast<UINT16>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            dst[2u * x] = static_cast<UINT8>(rgb565 & 0xFFu);
            dst[2u * x + 1] = static_cast<UINT8>((rgb565 >> 8) & 0xFFu);
        }
    }

    ++sc.frameId;
    if (sc.frameId == 0u) sc.frameId = 1u;
    const UINT32 frameCrc = daguUsbCrc32(sc.rgbBuf, total);
    const UINT32 flags = isSnapshot ? GSC1_FLAG_SNAPSHOT : 0u;

    for (UINT32 off = 0; off < total; off += GSC1_MAX_CHUNK) {
        const UINT32 sz = (total - off > GSC1_MAX_CHUNK) ? GSC1_MAX_CHUNK : (total - off);
        const UINT32 chunkCrc = daguUsbCrc32(sc.rgbBuf + off, sz);
        UINT8 hdr[44];
        daguUsbGsc1Header(hdr, sc.frameId, flags, static_cast<UINT16>(outW),
                          static_cast<UINT16>(outH), total, off, sz, chunkCrc, frameCrc);
        (void)reply.write(hdr, 44u);
        (void)reply.write(sc.rgbBuf + off, sz);
    }
    if (isSnapshot) {
        CHAR8 msg[128];
        snprintf(msg, sizeof(msg), "[usb] SCREEN: snapshot id=%u %ux%u bytes=%u\r\n",
                 sc.frameId, outW, outH, total);
        reply.writeStr(msg);
    }
    return true;
}

// A stop packet is a GSC1 header with flags == 2 and every other field zero, exactly the
// shape debug_screen.py accepts as `control`.
static VOID daguUsbQueueGsc1Stop(DaguUsbScreenState &sc, DaguUsbReplyRing &reply)
{
    ++sc.frameId;
    if (sc.frameId == 0u) sc.frameId = 1u;
    UINT8 hdr[44];
    daguUsbGsc1Header(hdr, sc.frameId, GSC1_FLAG_STOP, 0, 0, 0, 0, 0, 0, 0);
    (void)reply.write(hdr, 44u);
}

// Periodic kernel telemetry streaming state (`stats` / `stats.on [ms]` / `stats.off`).
struct DaguUsbStatsState {
    static constexpr UINT32 kMinIntervalMs     = 200u;
    static constexpr UINT32 kDefaultIntervalMs = 1000u;
    static constexpr UINT32 kMaxIntervalMs     = 60000u;

    bool streaming = false;
    UINT32 intervalMs = kDefaultIntervalMs;
    UINT64 nextTick = 0;

    static UINT32 clampInterval(UINT32 ms)
    {
        if (ms < kMinIntervalMs) return kMinIntervalMs;
        if (ms > kMaxIntervalMs) return kMaxIntervalMs;
        return ms;
    }
};

// `stats` / `stats.on`: one line built by the monitor registry from every node a driver
// registered (sys.*, cpu.*, mem.*, gpu.*, disp.*, bl.*, vpu.*). A new driver shows up here by
// registering a node -- no change to this file, which is the whole point of DaguMonitor v2.
// `withSummary` used to add a second human line; the KV line now carries the same fields, so both
// commands emit identical content and `stats.on` stays a stable stream.
static VOID daguUsbQueueStats(DaguUsbReplyRing &reply, bool withSummary)
{
    (VOID)withSummary;
    CHAR8 line[1024];
    const UINTN kv = dagu_mon_format_kv(line, sizeof(line));
    if (kv > 0u) (void)reply.write(line, static_cast<UINT32>(kv));
}

#endif  // DAGU_USB_COMMANDS_H
