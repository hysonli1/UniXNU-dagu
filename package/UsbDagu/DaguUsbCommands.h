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
    uint8_t *buf;
    uint32_t cap;
    uint32_t head;
    uint32_t tail;
    uint32_t used;

    void reset()
    {
        head = tail = used = 0;
    }

    uint32_t freeBytes() const
    {
        return cap - used;
    }

    // All-or-nothing: a partial write would leave a half command reply on the wire, so the
    // caller is expected to check freeBytes() first and either shrink the payload or wait.
    bool write(const void *src, uint32_t len)
    {
        if (len > freeBytes()) return false;
        const uint8_t *p = static_cast<const uint8_t *>(src);
        for (uint32_t i = 0; i < len; ++i) {
            buf[head] = p[i];
            head = (head + 1u == cap) ? 0u : (head + 1u);
        }
        used += len;
        return true;
    }

    void writeStr(const char *s)
    {
        if (!s) return;
        uint32_t n = 0;
        while (s[n]) ++n;
        (void)write(s, n);
    }

    uint32_t pop(uint8_t *dst, uint32_t maxLen)
    {
        uint32_t n = used < maxLen ? used : maxLen;
        for (uint32_t i = 0; i < n; ++i) {
            dst[i] = buf[tail];
            tail = (tail + 1u == cap) ? 0u : (tail + 1u);
        }
        used -= n;
        return n;
    }
};

static bool daguStrEq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool daguStrStarts(const char *s, const char *prefix)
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
static uint32_t daguParseUint(const char *&p, bool *ok)
{
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') {
        *ok = false;
        return 0;
    }
    uint32_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint32_t>(*p - '0');
        ++p;
    }
    *ok = true;
    return v;
}

// The framebuffer as GSC1 needs it: the mapped base, the *source* geometry, and the
// downscale/rate knobs a client can set with screen.configure.
struct DaguUsbScreenState {
    uint32_t frameId;
    uint32_t maxEdge;
    uint32_t maxFps;
    bool streaming;
    uint64_t nextFrameTick;
    uint8_t *rgbBuf;
    uint32_t rgbCap;
    IOMemoryMap *fbMap;
    volatile const uint32_t *fbVirt;
    uint32_t fbWidth;
    uint32_t fbHeight;
    uint32_t fbRowPixels;

    void init(uint8_t *buf, uint32_t cap)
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
        const uint64_t bytes = static_cast<uint64_t>(video.v_rowBytes) * video.v_height;
        if (!bytes) return false;
        IODeviceMemory *mem = IODeviceMemory::withRange(video.v_baseAddr, bytes);
        if (!mem) return false;
        // Write-combining, not write-back: the display pipeline is writing this same memory
        // and a write-back mapping would need clean/invalidate around every read.
        fbMap = mem->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        mem->release();
        if (!fbMap) return false;
        fbVirt = reinterpret_cast<volatile const uint32_t *>(fbMap->getVirtualAddress());
        fbWidth = static_cast<uint32_t>(video.v_width);
        fbHeight = static_cast<uint32_t>(video.v_height);
        fbRowPixels = static_cast<uint32_t>(video.v_rowBytes / 4u);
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
    const uint32_t srcW = sc.fbWidth;
    const uint32_t srcH = sc.fbHeight;
    const uint32_t rowPixels = sc.fbRowPixels;
    volatile const uint32_t *fb = sc.fbVirt;

    uint32_t edge = sc.maxEdge;
    if (edge < GSC1_MIN_EDGE) edge = GSC1_MIN_EDGE;
    if (edge > GSC1_MAX_WIDTH) edge = GSC1_MAX_WIDTH;

    uint32_t outW = srcW >= srcH ? edge : (edge * srcW) / srcH;
    uint32_t outH = srcW >= srcH ? (edge * srcH) / srcW : edge;
    if (outW < 1u) outW = 1u;
    if (outW > GSC1_MAX_WIDTH) {
        outW = GSC1_MAX_WIDTH;
        outH = (GSC1_MAX_WIDTH * srcH) / srcW;
    }
    if (outH < 1u) outH = 1u;
    if (outH > GSC1_MAX_HEIGHT) outH = GSC1_MAX_HEIGHT;

    uint32_t total = outW * outH * 2u;
    // Shrink until the frame fits the scratch buffer. Both dimensions shrink by 3/4 so the
    // aspect ratio is preserved and the PNG the host writes is not distorted.
    while (total > sc.rgbCap && outW > GSC1_MIN_EDGE && outH > 100u) {
        outW = (outW * 3u) / 4u;
        outH = (outH * 3u) / 4u;
        total = outW * outH * 2u;
    }
    // One 44-byte header per chunk plus the payload; the slack keeps a snapshot's trailing
    // status line from being dropped by a perfectly full ring.
    const uint32_t chunks = (total + GSC1_MAX_CHUNK - 1u) / GSC1_MAX_CHUNK;
    const uint32_t wireNeeded = total + chunks * 44u + 128u;
    if (total > sc.rgbCap || reply.freeBytes() < wireNeeded) return false;

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy = (y * srcH) / outH;
        volatile const uint32_t *row = fb + static_cast<size_t>(sy) * rowPixels;
        uint8_t *dst = sc.rgbBuf + static_cast<size_t>(y) * outW * 2u;
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx = (x * srcW) / outW;
            const uint32_t px = row[sx];
            // The panel is BGRA8888 (XRGB in a 32-bit word): byte 0 blue, 1 green, 2 red.
            const uint32_t b = (px >> 0) & 0xFFu;
            const uint32_t g = (px >> 8) & 0xFFu;
            const uint32_t r = (px >> 16) & 0xFFu;
            const uint16_t rgb565 = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            dst[2u * x] = static_cast<uint8_t>(rgb565 & 0xFFu);
            dst[2u * x + 1] = static_cast<uint8_t>((rgb565 >> 8) & 0xFFu);
        }
    }

    ++sc.frameId;
    if (sc.frameId == 0u) sc.frameId = 1u;
    const uint32_t frameCrc = daguUsbCrc32(sc.rgbBuf, total);
    const uint32_t flags = isSnapshot ? GSC1_FLAG_SNAPSHOT : 0u;

    for (uint32_t off = 0; off < total; off += GSC1_MAX_CHUNK) {
        const uint32_t sz = (total - off > GSC1_MAX_CHUNK) ? GSC1_MAX_CHUNK : (total - off);
        const uint32_t chunkCrc = daguUsbCrc32(sc.rgbBuf + off, sz);
        uint8_t hdr[44];
        daguUsbGsc1Header(hdr, sc.frameId, flags, static_cast<uint16_t>(outW),
                          static_cast<uint16_t>(outH), total, off, sz, chunkCrc, frameCrc);
        (void)reply.write(hdr, 44u);
        (void)reply.write(sc.rgbBuf + off, sz);
    }
    if (isSnapshot) {
        char msg[128];
        snprintf(msg, sizeof(msg), "[usb] SCREEN: snapshot id=%u %ux%u bytes=%u\r\n",
                 sc.frameId, outW, outH, total);
        reply.writeStr(msg);
    }
    return true;
}

// A stop packet is a GSC1 header with flags == 2 and every other field zero, exactly the
// shape debug_screen.py accepts as `control`.
static void daguUsbQueueGsc1Stop(DaguUsbScreenState &sc, DaguUsbReplyRing &reply)
{
    ++sc.frameId;
    if (sc.frameId == 0u) sc.frameId = 1u;
    uint8_t hdr[44];
    daguUsbGsc1Header(hdr, sc.frameId, GSC1_FLAG_STOP, 0, 0, 0, 0, 0, 0, 0);
    (void)reply.write(hdr, 44u);
}

#endif  // DAGU_USB_COMMANDS_H
