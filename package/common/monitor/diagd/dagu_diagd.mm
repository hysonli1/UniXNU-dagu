/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu-diagd —— Xiaomi Pad 5 Pro 12.4 (dagu) 板内诊断守护进程。
 *
 * **纯手动显式启停**：本进程不常驻。launchd 用 PathState 盯着
 * /var/mobile/Media/diag/enable，Mac 侧 `dagu-diagctl start` 通过 AFC 建出这个文件后才拉起；
 * `dagu-diagctl stop`（或 POST /api/stop，它会自己 unlink）删掉文件，进程干净退出，
 * launchd 的 PathState 变 false，不会再拉起。没有开机自启、没有定时任务。
 *
 * 只绑 127.0.0.1:8766（--port / DAGU_DIAGD_PORT 可覆写），每个响应都带 CORS + Private
 * Network Access 头，方便 Mac 侧通过 `iproxy 8766 8766` 用浏览器或 curl 直接调试。
 *
 * 路由见 kRoutes：/api/health、/api/list、/api/nodes、/api/node（写）、/api/mask、
 * /api/logs/{kernel,userspace,crashes}、/api/stop。
 * 内核侧出口（kern.dagu_mon_read / kern.dagu_mon_log）的文本转换全部在 diagd_core.c 里，
 * 那部分可以在 macOS host 上直接跑单测；本文件只做 socket / sysctl / Foundation 胶水。
 *
 * 构建：见 scripts/dagu/dagu-diag-userland.py（-target arm64-apple-ios17.0 -fobjc-arc）。
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "diagd_core.h"

namespace {

const char *const kEnablePath = "/var/mobile/Media/diag/enable";
const char *const kCrashDir = "/var/mobile/Library/Logs/CrashReporter";

constexpr int kDefaultPort = 8766;
constexpr unsigned kMaxConnections = 8;         /* 并发 pthread 上限 */
constexpr size_t kNodeBuffer = 64u * 1024u;     /* 与 DaguDiagSysctl 的 kOutCap 一致 */
constexpr size_t kNodeJson = 1024u * 1024u;     /* TSV 全转义的最坏膨胀 + 余量 */
constexpr size_t kLogBuffer = 68u * 1024u;      /* 64 KiB 正文 + 头 */
constexpr size_t kLogJson = 512u * 1024u;
constexpr size_t kMaskBuffer = 4096u;           /* kern.dagu_mon_mask 的文本很小 */
constexpr size_t kMaskJson = 8192u;
constexpr int kSocketTimeoutSeconds = 5;
constexpr size_t kCrashReadMax = 512u * 1024u;
constexpr size_t kCrashListMax = 512u;
constexpr size_t kMessageChars = 1024u;         /* 单条 os_log 消息的字符上限 */
constexpr size_t kEntryJson = 8u * 1024u;

/* 路由方法位掩码。 */
enum RouteMethod { kGet = 1, kPost = 2 };

typedef void (*Handler)(int fd, const diagd_request *req, const char *req_body,
                        size_t req_body_len);

struct Route {
    const char *path;
    Handler handler;
    int methods;
};

int g_listen = -1;
volatile sig_atomic_t g_stop = 0;
int g_active = 0;              /* 当前连接线程数（__atomic 保护） */
time_t g_started = 0;

/* ------------------------------------------------------------------ 小工具 */
const char *reason_phrase(int status)
{
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "OK";
    }
}

void note(const char *format, ...) __attribute__((format(printf, 1, 2)));
void note(const char *format, ...)
{
    va_list args;
    char stamp[32];
    const time_t now = time(nullptr);
    struct tm tm;

    gmtime_r(&now, &tm);
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
    fprintf(stderr, "[diagd %s] ", stamp);
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

bool write_all(int fd, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

/* 所有响应都走这里：CORS + Private Network Access + no-store。 */
void send_response(int fd, int status, const char *body, size_t len, const char *extra_headers)
{
    char header[1024];
    const int n = snprintf(header, sizeof(header),
                           "HTTP/1.1 %d %s\r\n"
                           "Access-Control-Allow-Origin: *\r\n"
                           "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                           "Access-Control-Allow-Headers: Content-Type\r\n"
                           "Access-Control-Allow-Private-Network: true\r\n"
                           "Cache-Control: no-store\r\n"
                           "Content-Type: application/json; charset=utf-8\r\n"
                           "Content-Length: %zu\r\n"
                           "Connection: close\r\n"
                           "%s"
                           "\r\n",
                           status, reason_phrase(status), len, extra_headers != nullptr ? extra_headers : "");
    if (n <= 0 || (size_t)n >= sizeof(header)) return;
    if (!write_all(fd, header, (size_t)n)) return;
    if (len != 0) (void)write_all(fd, body, len);
}

void send_json(int fd, int status, const char *body, size_t len)
{
    send_response(fd, status, body, len, nullptr);
}

void send_error(int fd, int status, const char *message)
{
    char body[1024];
    const size_t len = diagd_error_json(message, nullptr, body, sizeof(body));
    send_json(fd, status, body, len);
}

bool method_allowed(int methods, const char *method)
{
    if (strcmp(method, "GET") == 0) return (methods & kGet) != 0;
    if (strcmp(method, "POST") == 0) return (methods & kPost) != 0;
    return false;
}

/* ------------------------------------------------------------------ sysctl 出口 */
/* 一次 kern.dagu_mon_* 读取；成功返回 0，失败返回 errno 并把错误写进 err。 */
int sysctl_read(const char *name, void *buf, size_t *len, const char *newp, size_t newlen,
                char *err, size_t err_cap)
{
    const int rc = sysctlbyname(name, buf, len, (void *)newp, newlen);
    if (rc == 0) return 0;
    {
        const int saved = errno;
        snprintf(err, err_cap, "sysctl %s: %s", name, strerror(saved));
        return saved != 0 ? saved : EIO;
    }
}

/* 只写：newp 是控制参数，oldp/newlenp 都是 NULL。 */
int sysctl_write(const char *name, const char *newp, size_t newlen, char *err, size_t err_cap)
{
    const int rc = sysctlbyname(name, nullptr, nullptr, (void *)newp, newlen);
    if (rc == 0) return 0;
    {
        const int saved = errno;
        snprintf(err, err_cap, "sysctl %s: %s", name, strerror(saved));
        return saved != 0 ? saved : EIO;
    }
}

/* ------------------------------------------------------------------ /api/health */
void handle_health(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    char body[256];
    diagd_sb sb;
    (void)req;
    (void)req_body;
    (void)req_body_len;

    diagd_sb_init(&sb, body, sizeof(body));
    diagd_sb_puts(&sb, "{\"ok\":true,\"pid\":");
    diagd_sb_u64(&sb, (uint64_t)getpid());
    diagd_sb_puts(&sb, ",\"uptime_s\":");
    diagd_sb_u64(&sb, (uint64_t)(time(nullptr) - g_started));
    diagd_sb_puts(&sb, ",\"version\":\"" DIAGD_VERSION "\",\"platform\":\"" DIAGD_PLATFORM "\"}");
    send_json(fd, 200, body, sb.len);
}

/* ------------------------------------------------------------------ /api/nodes */
void handle_nodes(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    char prefix[256];
    char err[256];
    (void)req_body;
    (void)req_body_len;
    const int found = diagd_query_get(req->query, "prefix", prefix, sizeof(prefix));
    char *raw = static_cast<char *>(malloc(kNodeBuffer));
    char *json = static_cast<char *>(malloc(kNodeJson));

    if (found < 0) {
        free(raw);
        free(json);
        send_error(fd, 400, "query parameter prefix is not decodable or too long");
        return;
    }
    if (raw == nullptr || json == nullptr) {
        free(raw);
        free(json);
        send_error(fd, 500, "out of memory");
        return;
    }
    /* 无 prefix 时 newptr=NULL/newlen=0：内核走全量。 */
    const char *query = found == 1 && prefix[0] != '\0' ? prefix : nullptr;
    size_t len = kNodeBuffer;
    const int rc = sysctl_read("kern.dagu_mon_read", raw, &len, query,
                               query != nullptr ? strlen(query) + 1u : 0u, err, sizeof(err));
    if (rc != 0) {
        size_t n = diagd_error_json(err, "\"nodes\":[],\"map\":{}", json, kNodeJson);
        note("nodes: %s", err);
        send_json(fd, 200, json, n);     /* HTTP 200 + ok:false：不把"没有节点"当传输错误 */
        free(raw);
        free(json);
        return;
    }
    const size_t n = diagd_nodes_json(raw, len, (uint64_t)time(nullptr), json, kNodeJson);
    send_json(fd, 200, json, n);
    free(raw);
    free(json);
}

/* ------------------------------------------------------------------ /api/logs/kernel */
bool source_is_valid(const char *source)
{
    size_t i;
    if (source[0] == '\0') return false;
    for (i = 0; source[i] != '\0'; ++i) {
        const char c = source[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok || i >= 15u) return false;
    }
    return true;
}

void handle_logs_kernel(int fd, const diagd_request *req, const char *req_body,
                        size_t req_body_len)
{
    (void)req_body;
    (void)req_body_len;
    char source[32] = "klog";
    char cursor[32] = "tail";
    char max_text[32] = "16384";
    char err[256];
    char query[96];
    uint64_t cursor_value = 0;
    uint64_t max_value = 0;

    if (diagd_query_get(req->query, "source", source, sizeof(source)) < 0 ||
        diagd_query_get(req->query, "cursor", cursor, sizeof(cursor)) < 0 ||
        diagd_query_get(req->query, "max", max_text, sizeof(max_text)) < 0) {
        send_error(fd, 400, "query parameter is not decodable or too long");
        return;
    }
    if (!source_is_valid(source)) {
        send_error(fd, 400, "source must be 1..15 chars of [A-Za-z0-9._-]");
        return;
    }
    if (strcmp(cursor, "tail") != 0 &&
        !diagd_parse_u64(cursor, strlen(cursor), &cursor_value)) {
        send_error(fd, 400, "cursor must be 'tail' or a decimal u64");
        return;
    }
    if (!diagd_parse_u64(max_text, strlen(max_text), &max_value) ||
        max_value < 1u || max_value > 65536u) {
        send_error(fd, 400, "max must be 1..65536");
        return;
    }
    snprintf(query, sizeof(query), "%s %s %llu", source, cursor, (unsigned long long)max_value);

    char *raw = static_cast<char *>(malloc(kLogBuffer));
    char *json = static_cast<char *>(malloc(kLogJson));
    if (raw == nullptr || json == nullptr) {
        free(raw);
        free(json);
        send_error(fd, 500, "out of memory");
        return;
    }
    size_t len = kLogBuffer;
    const int rc = sysctl_read("kern.dagu_mon_log", raw, &len, query, strlen(query) + 1u,
                               err, sizeof(err));
    if (rc != 0) {
        size_t n = diagd_error_json(err, "\"source\":\"\",\"next\":0,\"lost\":0,\"len\":0,"
                                         "\"text\":\"\"", json, kLogJson);
        note("logs/kernel: %s", err);
        send_json(fd, 200, json, n);
        free(raw);
        free(json);
        return;
    }
    const size_t n = diagd_log_json(raw, len, json, kLogJson);
    send_json(fd, 200, json, n);
    free(raw);
    free(json);
}

/* ------------------------------------------------------------------ /api/logs/userspace
 * 严格照 UniXNU/drivers/AdrenoMetal/NativeOsLogExport.mm 的已验证写法：运行时拿
 * OSLogStore（iOS SDK 头里没有 OSLogStoreSystem 这个 scope，运行时答 0），先
 * storeWithScope:error:，再 positionWithDate: / positionWithTimeIntervalSinceLatestBoot:，
 * entriesEnumeratorWithOptions:position:predicate:error: 枚举，逐条 @autoreleasepool。
 */
void append_json_string(diagd_sb *sb, NSString *text)
{
    diagd_sb_addc(sb, '"');
    if (text != nil) {
        const char *utf8 = [text UTF8String];
        if (utf8 != nullptr) diagd_sb_escaped(sb, utf8, strlen(utf8));
    }
    diagd_sb_addc(sb, '"');
}

void format_iso8601(NSDate *date, char *out, size_t cap)
{
    struct tm tm;
    time_t seconds;

    out[0] = '\0';
    if (date == nil || cap < 24u) return;
    seconds = (time_t)[date timeIntervalSince1970];
    if (gmtime_r(&seconds, &tm) == nullptr) return;
    strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ------------------------------------------------------------------ live os_log ring
 * iPadOS 17 上 `OSLogEventStore` 读磁盘 `.tracev3` 会把 100+ 历史文件索引进内存（触碰 128 MiB
 * Jetsam 上限且易受时钟偏差影响）。改用 `LoggingSupport.framework` 的 `OSLogEventLiveStore`
 * + `OSLogEventLiveStream` 直连 `diagnosticd` 实时流，在守护进程内维护固定 2000 条环形缓冲
 * （约 400 KiB RAM），`/api/logs/userspace` 查询毫秒级返回且零内存峰值。
 */
struct LiveLogEntry {
    int64_t epoch_s;
    int pid;
    uint8_t level;
    char ts[32];
    NSString *process;
    NSString *subsystem;
    NSString *category;
    NSString *message;
    bool truncated;
};

constexpr size_t kLiveRingCap = 2000u;
NSObject *g_live_lock = nil;
LiveLogEntry g_live_ring[kLiveRingCap];
size_t g_live_head = 0u;  /* next write slot */
size_t g_live_count = 0u; /* valid entries <= kLiveRingCap */
id g_live_store = nil;
id g_live_stream = nil;
NSString *g_live_error = nil;
NSString *g_live_state = @"init";
uint64_t g_live_total = 0u;
bool g_live_started = false;

void live_log_start(void)
{
    if (g_live_started) return;
    g_live_started = true;
    g_live_lock = [[NSObject alloc] init];

    @try {
        @autoreleasepool {
            Class store_cls = NSClassFromString(@"OSLogEventLiveStore");
            Class stream_cls = NSClassFromString(@"OSLogEventLiveStream");
            const char *dl_err = nullptr;
            if (store_cls == nil || stream_cls == nil) {
                if (dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport",
                           RTLD_LAZY) == nullptr) {
                    dl_err = dlerror();
                }
                store_cls = NSClassFromString(@"OSLogEventLiveStore");
                stream_cls = NSClassFromString(@"OSLogEventLiveStream");
            }
            if (store_cls == nil || stream_cls == nil) {
                @synchronized(g_live_lock) {
                    g_live_error = dl_err != nullptr
                        ? [NSString stringWithFormat:@"LoggingSupport unavailable (dlopen: %s)", dl_err]
                        : @"OSLogEventLiveStore / OSLogEventLiveStream not found";
                }
                note("oslog live: %s", g_live_error.UTF8String);
                return;
            }
            id store = ((id (*)(Class, SEL))objc_msgSend)(store_cls, @selector(liveLocalStore));
            g_live_store = store;
            @synchronized(g_live_lock) { g_live_state = @"preparing"; }
            if (store == nil) {
                @synchronized(g_live_lock) {
                    g_live_error = @"OSLogEventLiveStore liveLocalStore returned nil";
                }
                return;
            }
            void (^prep_block)(id, NSError *) = ^(id source, NSError *err) {
                if (source == nil) {
                    @synchronized(g_live_lock) {
                        g_live_error = [NSString stringWithFormat:@"liveLocalStore prepare: %@",
                                        err != nil ? err.localizedDescription : @"nil source"];
                    }
                    note("oslog live prepare failed: %s", g_live_error.UTF8String);
                    return;
                }
                id stream = ((id (*)(id, SEL, id))objc_msgSend)(
                    [stream_cls alloc], @selector(initWithLiveSource:), source);
                if (stream == nil) {
                    @synchronized(g_live_lock) {
                        g_live_error = @"OSLogEventLiveStream initWithLiveSource: returned nil";
                    }
                    return;
                }
                void (^evt_block)(id) = ^(id proxy) {
                    @autoreleasepool {
                        NSString *msg =
                            [proxy respondsToSelector:@selector(composedMessage)]
                                ? ((id (*)(id, SEL))objc_msgSend)(proxy, @selector(composedMessage))
                                : nil;
                        if (msg == nil || msg.length == 0) return;

                        NSString *proc =
                            [proxy respondsToSelector:@selector(process)]
                                ? ((id (*)(id, SEL))objc_msgSend)(proxy, @selector(process))
                                : @"";
                        NSString *sub =
                            [proxy respondsToSelector:@selector(subsystem)]
                                ? ((id (*)(id, SEL))objc_msgSend)(proxy, @selector(subsystem))
                                : @"";
                        NSString *cat =
                            [proxy respondsToSelector:@selector(category)]
                                ? ((id (*)(id, SEL))objc_msgSend)(proxy, @selector(category))
                                : @"";
                        const int pid =
                            [proxy respondsToSelector:@selector(processIdentifier)]
                                ? ((int (*)(id, SEL))objc_msgSend)(proxy, @selector(processIdentifier))
                                : 0;
                        uint8_t level = 3u;
                        if ([proxy respondsToSelector:@selector(logType)]) {
                            const NSUInteger lt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                                proxy, @selector(logType));
                            if (lt == 0x02u) level = 1u;
                            else if (lt == 0x01u) level = 2u;
                            else if (lt == 0x00u) level = 3u;
                            else if (lt == 0x10u) level = 4u;
                            else if (lt == 0x11u) level = 5u;
                        }
                        NSDate *dt =
                            [proxy respondsToSelector:@selector(date)]
                                ? ((id (*)(id, SEL))objc_msgSend)(proxy, @selector(date))
                                : nil;
                        const int64_t epoch_s = dt != nil ? (int64_t)[dt timeIntervalSince1970] : (int64_t)time(nullptr);
                        bool truncated = false;
                        if (msg.length > kMessageChars) {
                            msg = [msg substringToIndex:kMessageChars];
                            truncated = true;
                        }
                        char stamp[32];
                        format_iso8601(dt != nil ? dt : [NSDate date], stamp, sizeof(stamp));

                        @synchronized(g_live_lock) {
                            /* static ring always valid */
                            LiveLogEntry &slot = g_live_ring[g_live_head];
                            slot.epoch_s = epoch_s;
                            slot.pid = pid < 0 ? 0 : pid;
                            slot.level = level;
                            memcpy(slot.ts, stamp, sizeof(slot.ts));
                            slot.process = proc != nil ? [proc copy] : @"";
                            slot.subsystem = sub != nil ? [sub copy] : @"";
                            slot.category = cat != nil ? [cat copy] : @"";
                            slot.message = [msg copy];
                            slot.truncated = truncated;
                            g_live_head = (g_live_head + 1u) % kLiveRingCap;
                            if (g_live_count < kLiveRingCap) ++g_live_count;
                            ++g_live_total;
                        }
                    }
                };
                void (^inv_block)(NSUInteger, id) = ^(NSUInteger reason, id pos) {
                    (void)pos;
                    note("oslog live invalidated (reason=%lu)", (unsigned long)reason);
                    @synchronized(g_live_lock) {
                        g_live_stream = nil;
                        g_live_state = [NSString stringWithFormat:@"invalidated(reason=%lu)",
                                        (unsigned long)reason];
                        if (g_live_count == 0u && g_live_error == nil) {
                            g_live_error = [NSString stringWithFormat:
                                            @"OSLogEventLiveStream invalidated (reason=%lu)",
                                            (unsigned long)reason];
                        }
                    }
                };
                ((void (*)(id, SEL, id))objc_msgSend)(stream, @selector(setEventHandler:), evt_block);
                ((void (*)(id, SEL, id))objc_msgSend)(stream, @selector(setInvalidationHandler:), inv_block);
                @synchronized(g_live_lock) {
                    g_live_stream = stream;
                    g_live_error = nil;
                    g_live_state = @"active";
                }
                ((void (*)(id, SEL))objc_msgSend)(stream, @selector(activate));
                note("oslog live stream activated (ring=%zu)", kLiveRingCap);
            };
            ((void (*)(id, SEL, id))objc_msgSend)(store, @selector(prepareWithCompletionHandler:), prep_block);
        }
    } @catch (NSException *exception) {
        @synchronized(g_live_lock) {
            g_live_error = [NSString stringWithFormat:@"OSLogEventLiveStore raised %@: %@",
                            exception.name, exception.reason != nil ? exception.reason : @""];
        }
        note("oslog live exception: %s", g_live_error.UTF8String);
    }
}

void live_log_stop(void)
{
    if (!g_live_started || g_live_lock == nil) return;
    id st = nil;
    @synchronized(g_live_lock) {
        st = g_live_stream;
        g_live_stream = nil;
    }
    if (st != nil) {
        ((void (*)(id, SEL))objc_msgSend)(st, @selector(invalidate));
    }
}

void handle_logs_userspace(int fd, const diagd_request *req, const char *req_body,
                           size_t req_body_len)
{
    (void)req_body;
    (void)req_body_len;
    long since_s = 60;
    long limit = 300;
    int boot_relative = 0;
    char text[256];
    char process[128] = "";
    char subsystem[128] = "";

    if (diagd_query_get(req->query, "since_s", text, sizeof(text)) > 0) since_s = strtol(text, nullptr, 10);
    if (diagd_query_get(req->query, "limit", text, sizeof(text)) > 0) limit = strtol(text, nullptr, 10);
    if (diagd_query_get(req->query, "process", process, sizeof(process)) < 0 ||
        diagd_query_get(req->query, "subsystem", subsystem, sizeof(subsystem)) < 0) {
        send_error(fd, 400, "query parameter is not decodable or too long");
        return;
    }
    boot_relative = diagd_query_get(req->query, "since_boot", text, sizeof(text)) > 0;
    if (since_s < 0) since_s = 0;
    if (since_s > 7 * 86400) since_s = 7 * 86400;
    if (limit < 1) limit = 1;
    if (limit > 2000) limit = 2000;

    if (!g_live_started) live_log_start();

    NSString *process_filter = process[0] != '\0' ? @(process) : nil;
    NSString *subsystem_filter = subsystem[0] != '\0' ? @(subsystem) : nil;
    NSMutableData *entries_data = [NSMutableData dataWithCapacity:8192];
    NSUInteger count = 0;
    NSString *failure = nil;
    NSString *live_state = @"init";
    uint64_t live_total = 0u;
    size_t live_ring = 0u;
    char *fragment = static_cast<char *>(malloc(kEntryJson));
    if (fragment == nullptr) {
        send_error(fd, 500, "out of memory");
        return;
    }

    const int64_t cutoff_s = (boot_relative != 0 || since_s <= 0)
        ? 0 : ((int64_t)time(nullptr) - (int64_t)since_s);

    @autoreleasepool {
        @synchronized(g_live_lock) {
            live_state = g_live_state != nil ? g_live_state : @"unknown";
            live_total = g_live_total;
            live_ring = g_live_count;
            if (g_live_error != nil && g_live_count == 0u) {
                failure = g_live_error;
            } else if (g_live_count > 0u) {
                /* 收集满足条件的最新 limit 条（先正向收集全部匹配索引，再取尾部 limit 条保持时间升序）。 */
                const size_t oldest = (g_live_head + kLiveRingCap - g_live_count) % kLiveRingCap;
                size_t matched[kLiveRingCap];
                size_t mcount = 0u;
                for (size_t i = 0u; i < g_live_count; ++i) {
                    const size_t idx = (oldest + i) % kLiveRingCap;
                    const LiveLogEntry &e = g_live_ring[idx];
                    if (cutoff_s > 0 && e.epoch_s > 0 && e.epoch_s < cutoff_s) continue;
                    if (process_filter != nil &&
                        [e.process rangeOfString:process_filter
                                         options:NSCaseInsensitiveSearch].location == NSNotFound) {
                        continue;
                    }
                    if (subsystem_filter != nil &&
                        [e.subsystem rangeOfString:subsystem_filter
                                           options:NSCaseInsensitiveSearch].location == NSNotFound) {
                        continue;
                    }
                    matched[mcount++] = idx;
                }
                const size_t start_m = (mcount > (size_t)limit) ? (mcount - (size_t)limit) : 0u;
                for (size_t k = start_m; k < mcount; ++k) {
                    const LiveLogEntry &e = g_live_ring[matched[k]];
                    diagd_sb esb;
                    diagd_sb_init(&esb, fragment, kEntryJson);
                    diagd_sb_puts(&esb, "{\"ts\":");
                    append_json_string(&esb, @(e.ts));
                    diagd_sb_puts(&esb, ",\"pid\":");
                    diagd_sb_u64(&esb, (uint64_t)e.pid);
                    diagd_sb_puts(&esb, ",\"process\":");
                    append_json_string(&esb, e.process);
                    diagd_sb_puts(&esb, ",\"subsystem\":");
                    append_json_string(&esb, e.subsystem);
                    diagd_sb_puts(&esb, ",\"category\":");
                    append_json_string(&esb, e.category);
                    diagd_sb_puts(&esb, ",\"level\":");
                    diagd_sb_u64(&esb, (uint64_t)e.level);
                    diagd_sb_puts(&esb, ",\"message\":");
                    append_json_string(&esb, e.message);
                    if (e.truncated) diagd_sb_puts(&esb, ",\"truncated\":true");
                    diagd_sb_addc(&esb, '}');
                    if (count != 0) [entries_data appendBytes:"," length:1];
                    [entries_data appendBytes:fragment length:esb.len];
                    ++count;
                }
            }
        }
    }
    free(fragment);

    const size_t cap = 256u * 1024u + (size_t)limit * kEntryJson;
    char *body = static_cast<char *>(malloc(cap));
    if (body == nullptr) {
        send_error(fd, 500, "out of memory");
        return;
    }
    diagd_sb sb;
    diagd_sb_init(&sb, body, cap);
    if (failure != nil) {
        char message[512];
        const char *utf8 = [failure UTF8String];
        snprintf(message, sizeof(message), "%s", utf8 != nullptr ? utf8 : "OSLogEventLiveStore failed");
        const size_t n = diagd_error_json(message, "\"count\":0,\"entries\":[]", body, cap);
        note("logs/userspace: %s", message);
        send_json(fd, 200, body, n);
        free(body);
        return;
    }
    diagd_sb_puts(&sb, "{\"ok\":true,\"state\":");
    append_json_string(&sb, live_state);
    diagd_sb_puts(&sb, ",\"ring\":");
    diagd_sb_u64(&sb, (uint64_t)live_ring);
    diagd_sb_puts(&sb, ",\"total\":");
    diagd_sb_u64(&sb, live_total);
    diagd_sb_puts(&sb, ",\"count\":");
    diagd_sb_u64(&sb, (uint64_t)count);
    diagd_sb_puts(&sb, ",\"entries\":[");
    diagd_sb_putmem(&sb, static_cast<const char *>(entries_data.bytes), entries_data.length);
    diagd_sb_puts(&sb, "]}");
    send_json(fd, 200, body, sb.len);
    free(body);
}

/* ------------------------------------------------------------------ /api/logs/crashes */
struct CrashEntry {
    char name[256];
    long long size;
    long long mtime;
};

int compare_crash(const void *lhs, const void *rhs)
{
    const CrashEntry *a = static_cast<const CrashEntry *>(lhs);
    const CrashEntry *b = static_cast<const CrashEntry *>(rhs);
    if (a->mtime != b->mtime) return a->mtime > b->mtime ? -1 : 1;
    return strcmp(a->name, b->name);
}

void handle_logs_crashes(int fd, const diagd_request *req, const char *req_body,
                         size_t req_body_len)
{
    (void)req_body;
    (void)req_body_len;
    char text[32];
    long limit = 30;
    CrashEntry *entries = static_cast<CrashEntry *>(calloc(kCrashListMax, sizeof(CrashEntry)));
    DIR *dir = nullptr;
    struct dirent *entry = nullptr;
    size_t used = 0;

    if (diagd_query_get(req->query, "limit", text, sizeof(text)) > 0) limit = strtol(text, nullptr, 10);
    if (limit < 1) limit = 1;
    if (limit > 500) limit = 500;
    if (entries == nullptr) {
        send_error(fd, 500, "out of memory");
        return;
    }

    dir = opendir(kCrashDir);
    if (dir == nullptr) {
        char message[256];
        snprintf(message, sizeof(message), "opendir %s: %s", kCrashDir, strerror(errno));
        send_error(fd, 200, message);
        free(entries);
        return;
    }
    while ((entry = readdir(dir)) != nullptr && used < kCrashListMax) {
        char path[512];
        struct stat st;
        if (!diagd_safe_ips_name(entry->d_name)) continue;
        snprintf(path, sizeof(path), "%s/%s", kCrashDir, entry->d_name);
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(entries[used].name, sizeof(entries[used].name), "%s", entry->d_name);
        entries[used].size = (long long)st.st_size;
        entries[used].mtime = (long long)st.st_mtime;
        ++used;
    }
    closedir(dir);
    qsort(entries, used, sizeof(CrashEntry), compare_crash);
    if (used > (size_t)limit) used = (size_t)limit;

    char *body = static_cast<char *>(malloc(64u * 1024u + used * 512u));
    if (body == nullptr) {
        free(entries);
        send_error(fd, 500, "out of memory");
        return;
    }
    diagd_sb sb;
    diagd_sb_init(&sb, body, 64u * 1024u + used * 512u);
    diagd_sb_puts(&sb, "{\"ok\":true,\"dir\":");
    append_json_string(&sb, @(kCrashDir));
    diagd_sb_puts(&sb, ",\"count\":");
    diagd_sb_u64(&sb, (uint64_t)used);
    diagd_sb_puts(&sb, ",\"files\":[");
    for (size_t i = 0; i < used; ++i) {
        if (i != 0) diagd_sb_addc(&sb, ',');
        diagd_sb_puts(&sb, "{\"name\":");
        append_json_string(&sb, @(entries[i].name));
        diagd_sb_puts(&sb, ",\"size\":");
        diagd_sb_u64(&sb, (uint64_t)(entries[i].size < 0 ? 0 : entries[i].size));
        diagd_sb_puts(&sb, ",\"mtime\":");
        diagd_sb_u64(&sb, (uint64_t)(entries[i].mtime < 0 ? 0 : entries[i].mtime));
        diagd_sb_addc(&sb, '}');
    }
    diagd_sb_puts(&sb, "]}");
    send_json(fd, 200, body, sb.len);
    free(body);
    free(entries);
}

/* GET /api/logs/crashes/<name>：校验过的文件名才落到 open()。 */
void handle_crash_file(int fd, const char *name, const diagd_request *req,
                       const char *req_body, size_t req_body_len)
{
    (void)req_body;
    (void)req_body_len;
    char path[512];
    char err[256];
    struct stat st;
    (void)req;

    if (!diagd_safe_ips_name(name)) {
        send_error(fd, 400, "refusing crash report name (need a plain .ips / .ips.synced file)");
        return;
    }
    snprintf(path, sizeof(path), "%s/%s", kCrashDir, name);
    const int handle = open(path, O_RDONLY | O_NOFOLLOW);
    if (handle < 0) {
        snprintf(err, sizeof(err), "open %s: %s", path, strerror(errno));
        send_error(fd, 404, err);
        return;
    }
    if (fstat(handle, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(handle);
        send_error(fd, 400, "not a regular file");
        return;
    }
    const size_t want = (size_t)st.st_size < kCrashReadMax ? (size_t)st.st_size : kCrashReadMax;
    char *content = static_cast<char *>(malloc(want + 1u));
    char *body = static_cast<char *>(malloc(want * 6u + 1024u));
    if (content == nullptr || body == nullptr) {
        free(content);
        free(body);
        close(handle);
        send_error(fd, 500, "out of memory");
        return;
    }
    size_t got = 0;
    while (got < want) {
        const ssize_t n = read(handle, content + got, want - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(handle);

    diagd_sb sb;
    diagd_sb_init(&sb, body, want * 6u + 1024u);
    diagd_sb_puts(&sb, "{\"ok\":true,\"name\":");
    append_json_string(&sb, @(name));
    diagd_sb_puts(&sb, ",\"size\":");
    diagd_sb_u64(&sb, (uint64_t)st.st_size);
    diagd_sb_puts(&sb, ",\"truncated\":");
    diagd_sb_puts(&sb, got < (size_t)st.st_size ? "true" : "false");
    diagd_sb_puts(&sb, ",\"read\":");
    diagd_sb_u64(&sb, (uint64_t)got);
    diagd_sb_puts(&sb, ",\"text\":\"");
    diagd_sb_escaped(&sb, content, got);
    diagd_sb_puts(&sb, "\"}");
    send_json(fd, 200, body, sb.len);
    free(content);
    free(body);
}

/* ------------------------------------------------------------------ /api/stop */
void handle_stop(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    static const char kBody[] = "{\"ok\":true,\"stopping\":true}";
    (void)req;
    (void)req_body;
    (void)req_body_len;

    send_json(fd, 200, kBody, sizeof(kBody) - 1u);
    /* 先删 PathState 的观察对象，再让主循环退出：launchd 看到路径消失就不再拉起。 */
    if (unlink(kEnablePath) == 0) {
        note("stop: removed %s", kEnablePath);
    } else {
        note("stop: unlink %s: %s", kEnablePath, strerror(errno));
    }
    g_stop = 1;
    if (g_listen >= 0) shutdown(g_listen, SHUT_RDWR);
}

/* ------------------------------------------------------------------ /api/list */
void handle_list(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    char err[256];
    char *raw;
    char *json;
    size_t len = kNodeBuffer;
    int rc;
    (void)req;
    (void)req_body;
    (void)req_body_len;

    raw = static_cast<char *>(malloc(kNodeBuffer));
    json = static_cast<char *>(malloc(kNodeJson));
    if (raw == nullptr || json == nullptr) {
        free(raw);
        free(json);
        send_error(fd, 500, "out of memory");
        return;
    }
    rc = sysctl_read("kern.dagu_mon_list", raw, &len, nullptr, 0u, err, sizeof(err));
    if (rc != 0) {
        const size_t n = diagd_error_json(err, "\"nodes\":[]", json, kNodeJson);
        note("list: %s", err);
        send_json(fd, 200, json, n);
    } else {
        const size_t n = diagd_list_json(raw, len, json, kNodeJson);
        send_json(fd, 200, json, n);
    }
    free(raw);
    free(json);
}

/* ------------------------------------------------------------------ /api/node（写） */
void handle_node_write(int fd, const diagd_request *req, const char *req_body,
                       size_t req_body_len)
{
    char path[64];
    char value[64];
    char request[160];
    char err[256];
    char json[512];
    int found;
    (void)req;

    if (req_body == nullptr || req_body_len == 0u) {
        send_error(fd, 400, "POST /api/node needs a JSON body like "
                            "{\"path\":\"disp.bl.level\",\"value\":\"1024\"}");
        return;
    }
    found = diagd_json_get(req_body, req_body_len, "path", 0, path, sizeof(path));
    if (found != 1) {
        send_error(fd, 400, found == 0 ? "body has no \"path\""
                                       : "body \"path\" is invalid (needs a JSON string without "
                                         "control characters or bad escapes)");
        return;
    }
    found = diagd_json_get(req_body, req_body_len, "value", 1, value, sizeof(value));
    if (found != 1) {
        send_error(fd, 400, found == 0 ? "body has no \"value\""
                                       : "body \"value\" is invalid (needs a string or bare number "
                                         "without control characters or bad escapes)");
        return;
    }
    if (!diagd_write_field_ok(path) || !diagd_write_field_ok(value)) {
        send_error(fd, 400, "path/value must be non-empty, free of whitespace and control "
                            "characters, and at most 48 bytes");
        return;
    }
    snprintf(request, sizeof(request), "%s %s", path, value);
    {
        const int rc = sysctl_write("kern.dagu_mon_write", request, strlen(request) + 1u, err,
                                    sizeof(err));
        if (rc != 0) {
            const size_t n = diagd_errno_json(rc, err, json, sizeof(json));
            note("node: %s", err);
            send_json(fd, 200, json, n);
            return;
        }
    }
    {
        const size_t n = diagd_write_ok_json(path, value, json, sizeof(json));
        send_json(fd, 200, json, n);
    }
}

/* ------------------------------------------------------------------ /api/mask */
/* 读一次掩码；成功时 json 里是 masks JSON 并返回长度，失败返回 0 且 *rc_out 是 errno。 */
size_t masks_snapshot(char *json, size_t cap, char *err, size_t err_cap, int *rc_out)
{
    char *raw = static_cast<char *>(malloc(kMaskBuffer));
    size_t len = kMaskBuffer;
    size_t n = 0;
    int rc;

    if (raw == nullptr) {
        snprintf(err, err_cap, "out of memory");
        *rc_out = ENOMEM;
        return 0;
    }
    rc = sysctl_read("kern.dagu_mon_mask", raw, &len, nullptr, 0u, err, err_cap);
    if (rc == 0) n = diagd_masks_json(raw, len, json, cap);
    free(raw);
    *rc_out = rc;
    return n;
}

void handle_mask(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    char json[kMaskJson];
    char err[256];
    int rc = 0;

    if (strcmp(req->method, "GET") == 0) {
        const size_t n = masks_snapshot(json, sizeof(json), err, sizeof(err), &rc);
        if (rc != 0) {
            const size_t m = diagd_error_json(err, "\"masks\":{}", json, sizeof(json));
            note("mask: %s", err);
            send_json(fd, 200, json, m);
            return;
        }
        send_json(fd, 200, json, n);
        return;
    }
    {
        char group[64];
        char request[96];
        uint64_t mask = 0;
        int found;

        if (req_body == nullptr || req_body_len == 0u) {
            send_error(fd, 400, "POST /api/mask needs a JSON body like "
                                "{\"group\":\"vpu\",\"mask\":3}");
            return;
        }
        found = diagd_json_get(req_body, req_body_len, "group", 0, group, sizeof(group));
        if (found != 1 || strlen(group) > 31u || !diagd_write_field_ok(group)) {
            send_error(fd, 400, "body \"group\" must be a JSON string like \"vpu\", \"all\" or \"*\"");
            return;
        }
        found = diagd_json_get_uint(req_body, req_body_len, "mask", &mask);
        if (found != 1) {
            send_error(fd, 400, "body \"mask\" must be a JSON non-negative integer");
            return;
        }
        if (mask > 255u) {
            send_error(fd, 400, "mask must be 0..255");
            return;
        }
        snprintf(request, sizeof(request), "%s 0x%llx", group, (unsigned long long)mask);
        rc = sysctl_write("kern.dagu_mon_mask", request, strlen(request) + 1u, err, sizeof(err));
        if (rc != 0) {
            const size_t m = diagd_errno_json(rc, err, json, sizeof(json));
            note("mask: %s", err);
            send_json(fd, 200, json, m);
            return;
        }
        {
            const size_t n = masks_snapshot(json, sizeof(json), err, sizeof(err), &rc);
            if (rc != 0) {
                const size_t m = diagd_error_json(err, "\"masks\":{}", json, sizeof(json));
                note("mask: %s", err);
                send_json(fd, 200, json, m);
                return;
            }
            send_json(fd, 200, json, n);
        }
    }
}

/* ------------------------------------------------------------------ 路由表 */
const Route kRoutes[] = {
    { "/api/health", handle_health, kGet },
    { "/api/nodes", handle_nodes, kGet },
    { "/api/list", handle_list, kGet },
    { "/api/node", handle_node_write, kPost },
    { "/api/mask", handle_mask, kGet | kPost },
    { "/api/logs/kernel", handle_logs_kernel, kGet },
    { "/api/logs/userspace", handle_logs_userspace, kGet },
    { "/api/logs/crashes", handle_logs_crashes, kGet },
    { "/api/stop", handle_stop, kPost },
};
constexpr size_t kRouteCount = sizeof(kRoutes) / sizeof(kRoutes[0]);
const char *const kCrashPrefix = "/api/logs/crashes/";
constexpr size_t kCrashPrefixLen = 18u; /* strlen("/api/logs/crashes/") */

void dispatch(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    /* 预检：任何路径都先答 204，头与其他响应完全一致。 */
    if (strcmp(req->method, "OPTIONS") == 0) {
        send_response(fd, 204, "", 0u, "Access-Control-Max-Age: 600\r\n");
        return;
    }
    for (size_t i = 0; i < kRouteCount; ++i) {
        if (strcmp(req->path, kRoutes[i].path) != 0) continue;
        if (!method_allowed(kRoutes[i].methods, req->method)) {
            send_error(fd, 405, "method not allowed");
            return;
        }
        kRoutes[i].handler(fd, req, req_body, req_body_len);
        return;
    }
    if (strncmp(req->path, kCrashPrefix, kCrashPrefixLen) == 0) {
        if (!method_allowed(kGet, req->method)) {
            send_error(fd, 405, "method not allowed");
            return;
        }
        handle_crash_file(fd, req->path + kCrashPrefixLen, req, req_body, req_body_len);
        return;
    }
    send_error(fd, 404, "no such endpoint");
}

/* ------------------------------------------------------------------ 连接 */
/* >0 = 收到的字节数；0 = 头超过 8 KiB；-1 = 对端关闭/出错；-2 = 读超时。 */
ssize_t read_request(int fd, char *buf, size_t cap)
{
    size_t used = 0;
    while (used < cap) {
        const ssize_t n = recv(fd, buf + used, cap - used, 0);
        if (n > 0) {
            used += (size_t)n;
            if (diagd_headers_end(buf, used) >= 0) return (ssize_t)used;
            continue;
        }
        if (n == 0) return -1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -2;
        return -1;
    }
    return 0;
}

/*
 * 读 POST body：buf[offset..] 是请求头之后已经收到的字节（have），按 Content-Length 续读，
 * 上限 DIAGD_MAX_BODY，末尾补 NUL。客户端给的 Content-Length 再大也只收 2 KiB。
 */
size_t read_body(int fd, char *buf, size_t offset, size_t cap, size_t have)
{
    char length_text[24];
    /* 没有 Content-Length（也不支持 chunked）就按"body 长度 0"处理：已经随头一起到的字节
     * 就是全部，绝不为一个不存在的 body 把线程按在 recv 上等 5 秒。 */
    size_t want = have;
    size_t body = have;

    if (diagd_header_get(buf, offset + have, "Content-Length", length_text,
                         sizeof(length_text)) == 1) {
        uint64_t declared = 0;
        if (diagd_parse_u64(length_text, strlen(length_text), &declared)) {
            const size_t declared_size =
                declared > DIAGD_MAX_BODY ? DIAGD_MAX_BODY : (size_t)declared;
            want = declared_size > have ? declared_size : have;
        }
    }
    while (body < want && offset + body + 1u < cap) {
        const ssize_t n = recv(fd, buf + offset + body, cap - 1u - (offset + body), 0);
        if (n > 0) {
            body += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    if (body > DIAGD_MAX_BODY) body = DIAGD_MAX_BODY;
    buf[offset + body] = '\0';
    return body;
}

void apply_timeouts(int fd)
{
    struct timeval tv;
    tv.tv_sec = kSocketTimeoutSeconds;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

struct Connection {
    int fd;
};

void *connection_main(void *arg)
{
    Connection *connection = static_cast<Connection *>(arg);
    const int fd = connection->fd;
    free(connection);

    const size_t cap = DIAGD_MAX_HEADERS + DIAGD_MAX_BODY + 1u;
    char *buf = static_cast<char *>(malloc(cap));
    if (buf != nullptr) {
        const ssize_t got = read_request(fd, buf, DIAGD_MAX_HEADERS + 1u);
        if (got > 0) {
            diagd_request req;
            const int rc = diagd_parse_request(buf, (size_t)got, &req);
            if (rc == 0) {
                const int header_end = diagd_headers_end(buf, (size_t)got);
                const char *request_body = "";
                size_t request_body_len = 0;
                if (header_end >= 0 && strcmp(req.method, "POST") == 0) {
                    request_body_len = read_body(fd, buf, (size_t)header_end, cap,
                                                 (size_t)got - (size_t)header_end);
                    request_body = buf + header_end;
                }
                dispatch(fd, &req, request_body, request_body_len);
            } else {
                send_error(fd, rc == -2 ? 431 : 400,
                           rc == -2 ? "request header exceeds 8192 bytes"
                                    : "malformed request (want GET|POST|OPTIONS <path> HTTP/1.x)");
            }
        } else if (got == 0) {
            send_error(fd, 431, "request header exceeds 8192 bytes");
        }
        free(buf);
    }
    /*
     * 先把写端关掉，再把对端还压在接收队列里的字节读掉，最后才 close：
     * 接收队列非空时 close() 会让内核发 RST，把刚写出去的 431/400 响应直接丢掉。
     * 每轮最多等 50 ms、总共最多 64 KiB，坏客户端不会把线程按在这里。
     */
    (void)shutdown(fd, SHUT_WR);
    {
        char sink[8192];
        int round;
        for (round = 0; round < 8; ++round) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, 50) <= 0) break;
            if (recv(fd, sink, sizeof(sink), 0) <= 0) break;
        }
    }
    close(fd);
    __atomic_fetch_sub(&g_active, 1, __ATOMIC_ACQ_REL);
    return nullptr;
}

void reject_overload(int fd)
{
    static const char kBody[] = "{\"ok\":false,\"error\":\"too many connections (max 8)\"}";
    send_json(fd, 503, kBody, sizeof(kBody) - 1u);
    close(fd);
}

void on_signal(int signo)
{
    (void)signo;
    g_stop = 1;
}

/* ------------------------------------------------------------------ 参数 */
bool parse_port(const char *text, int *port)
{
    char *end = nullptr;
    long value;

    if (text == nullptr || text[0] == '\0') return false;
    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < 1 || value > 65535) return false;
    *port = (int)value;
    return true;
}

void usage(const char *argv0)
{
    printf("usage: %s [--port N] [--help]\n"
           "\n"
           "  --port N   listen port on 127.0.0.1 (default 8766, also DAGU_DIAGD_PORT)\n"
           "\n"
           "Start/stop is manual only: this daemon runs while\n"
           "  /var/mobile/Media/diag/enable\n"
           "exists. Use _work/tools/monitor/dagu-diagctl start|stop on the Mac.\n",
           argv0);
}

int parse_args(int argc, char **argv, int *port)
{
    const char *env = getenv("DAGU_DIAGD_PORT");
    int i;

    if (env != nullptr && env[0] != '\0' && !parse_port(env, port)) {
        note("ignoring bad DAGU_DIAGD_PORT=%s", env);
    }
    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            usage(argv[0]);
            return 1;
        }
        if (strncmp(arg, "--port=", 7) == 0) {
            if (!parse_port(arg + 7, port)) {
                note("bad --port value: %s", arg + 7);
                return -1;
            }
            continue;
        }
        if (strcmp(arg, "--port") == 0) {
            if (i + 1 >= argc || !parse_port(argv[i + 1], port)) {
                note("--port needs a value in 1..65535");
                return -1;
            }
            ++i;
            continue;
        }
        note("unknown argument: %s", arg);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ main */
int listen_on(int port)
{
    struct sockaddr_in addr;
    const int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) {
        note("socket: %s", strerror(errno));
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* 只绑 127.0.0.1 */
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        note("bind 127.0.0.1:%d: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 16) != 0) {
        note("listen: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

void serve_loop(void)
{
    while (g_stop == 0) {
        struct pollfd pfd;
        int ready;
        int fd;

        pfd.fd = g_listen;
        pfd.events = POLLIN;
        pfd.revents = 0;
        ready = poll(&pfd, 1, 200);
        if (ready < 0) {
            if (errno == EINTR) continue;
            note("poll: %s", strerror(errno));
            break;
        }
        if (ready == 0) continue;

        fd = accept(g_listen, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (g_stop != 0) break;
            note("accept: %s", strerror(errno));
            continue;
        }
        apply_timeouts(fd);
        if (__atomic_add_fetch(&g_active, 1, __ATOMIC_ACQ_REL) > (int)kMaxConnections) {
            __atomic_fetch_sub(&g_active, 1, __ATOMIC_ACQ_REL);
            note("rejecting connection: %d already active", (int)kMaxConnections);
            reject_overload(fd);
            continue;
        }
        Connection *connection = static_cast<Connection *>(malloc(sizeof(Connection)));
        pthread_attr_t attr;
        pthread_t thread;
        if (connection == nullptr) {
            __atomic_fetch_sub(&g_active, 1, __ATOMIC_ACQ_REL);
            close(fd);
            continue;
        }
        connection->fd = fd;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&thread, &attr, connection_main, connection) != 0) {
            __atomic_fetch_sub(&g_active, 1, __ATOMIC_ACQ_REL);
            free(connection);
            reject_overload(fd);
        }
        pthread_attr_destroy(&attr);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    int port = kDefaultPort;
    struct sigaction action;

    signal(SIGPIPE, SIG_IGN);
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGTERM, &action, nullptr);
    (void)sigaction(SIGINT, &action, nullptr);

    {
        const int parsed = parse_args(argc, argv, &port);
        if (parsed == 1) return 0;
        if (parsed < 0) return 2;
    }

    g_started = time(nullptr);
    /* iPadOS launchd 默认给未知 daemon 仅 ~6 MiB Jetsam 上限，LoggingSupport 打开统一日志时
     * 会立刻触碰 per-process-limit 被 SIGKILL；本守护进程以 root 运行，用 XNU
     * MEMORYSTATUS_CMD_SET_JETSAM_TASK_LIMIT (6) 将自身上限提到 128 MiB。 */
    {
        using MemStatusFn = int (*)(uint32_t, int32_t, uint32_t, void *, size_t);
        auto fn = reinterpret_cast<MemStatusFn>(dlsym(RTLD_DEFAULT, "memorystatus_control"));
        if (fn != nullptr) {
            const int rc = fn(6u, (int32_t)getpid(), 128u, nullptr, 0u);
            note("jetsam limit -> 128 MiB (rc=%d, errno=%d)", rc, rc == 0 ? 0 : errno);
        }
    }
    g_listen = listen_on(port);
    if (g_listen < 0) return 1;
    live_log_start();
    note("listening on 127.0.0.1:%d (pid %d, version %s, enable flag %s)", port, (int)getpid(),
         DIAGD_VERSION, kEnablePath);

    serve_loop();

    live_log_stop();
    const int last = g_listen;
    g_listen = -1;
    if (last >= 0) close(last);
    note("stopped");
    return 0;
}
